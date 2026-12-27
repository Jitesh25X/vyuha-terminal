"""Download jobs over the internal API (F-RS-1): `prepare` queues a job, `start` brings its access token.

The token arrives in a loopback request body and leaves on the stdin of the one child process that runs the
job. It is never logged, stored, echoed in an error, or put in argv or the environment. The gateway has
already authenticated the user and checked RBAC; the checks here are the second line.
"""

from __future__ import annotations

import asyncio
import contextlib
import logging
import os
import sys
from asyncio.subprocess import PIPE, Process
from collections.abc import AsyncIterator, Awaitable, Callable, Mapping
from contextlib import AbstractAsyncContextManager
from datetime import date
from typing import Annotated, Any, Literal
from urllib.parse import urlsplit
from uuid import UUID

from fastapi import FastAPI, Request
from fastapi.encoders import jsonable_encoder
from fastapi.exception_handlers import http_exception_handler
from fastapi.exceptions import RequestValidationError
from fastapi.responses import JSONResponse, Response
from pydantic import AfterValidator, BaseModel, ConfigDict, Field, SecretStr
from starlette.exceptions import HTTPException
from starlette.types import ASGIApp, Receive, Scope, Send

from ..config import Settings, is_loopback
from ..data import download, expired
from ..data.expired import ExpiredSpec
from ..data.upstox_history import MAX_TOKEN, DownloadError, check_token

log = logging.getLogger("vyuha.api.downloads")

PREFIX = "/internal/download"

# What the child sees of this process's environment: the same list as jobEnvPrefixes in
# gateway/cmd/vyuhactl/download.go. Never VYUHA_MASTER_KEY or another service's secrets.
JOB_ENV = frozenset(
    {
        "PATH", "HOME", "USER", "TMPDIR", "LANG", "TZ", "VIRTUAL_ENV", "UV_CACHE_DIR", "UV_PROJECT_ENVIRONMENT",
        "UV_PYTHON", "UV_FROZEN", "UV_LOCKED", "UV_NO_SYNC", "UV_OFFLINE", "VYUHA_ENV", "POSTGRES_URL",
        "DATA_LAKE_DIR", "UPSTOX_API_BASE", "DOWNLOAD_PACE_S",
    }
)  # fmt: skip
JOB_ENV_PREFIXES = ("LC_", "RISK_FREE_", "IV_")

# The gateway waits 10 s for prepare and 15 s for start; these end first, even with the database frozen.
PREPARE_LIMIT_S = 9.0  # all of it, including the wait for its turn
START_LIMIT_S = 8.0  # everything before the child is started
SWEEP_TIMEOUT_S = 5.0  # at startup; option chains must not wait for a database they don't use
EXIT_WAIT_S = 3.0  # for a child whose job has ended
LEAVE_QUEUED_WAIT_S = 5.0  # for a new child to claim its row, on top of START_LIMIT_S
STOP_WAIT_S = 15.0  # at shutdown: the child to die and its row to be marked
REAP_RETRY_S = (1.0, 2.0, 4.0, 8.0, 15.0)  # between tries to record a dead child: a database restart
REAP_TRY_S = 20.0  # one such try, including its wait for the lock


def job_env(environ: Mapping[str, str]) -> dict[str, str]:
    return {k: v for k, v in environ.items() if k in JOB_ENV or k.startswith(JOB_ENV_PREFIXES)}


def _unique(ids: list[int]) -> list[int]:
    if len(set(ids)) != len(ids):
        raise ValueError("instrument_ids repeats an id")
    return ids


def _token(token: SecretStr) -> SecretStr:
    check_token(token.get_secret_value())
    return token


Username = Annotated[str, Field(max_length=256, pattern=r"^[^\x00-\x1f\x7f]+$")]


class PrepareRequest(BaseModel):
    model_config = ConfigDict(extra="forbid", frozen=True)

    account_id: UUID
    username: Username
    instrument_ids: Annotated[
        list[Annotated[int, Field(strict=True, gt=0, lt=2**63)]],
        Field(min_length=1, max_length=500),
        AfterValidator(_unique),
    ]
    interval: Literal["1minute", "day"]
    from_: date = Field(alias="from")
    to: date | None = None


class ExpiredPrepareRequest(ExpiredSpec):
    account_id: UUID
    username: Username


class StartRequest(BaseModel):
    model_config = ConfigDict(extra="forbid", frozen=True)

    token: Annotated[SecretStr, Field(max_length=MAX_TOKEN), AfterValidator(_token)]


class JobRunner:
    """Prepares jobs and owns the one child process that runs them."""

    def __init__(self, settings: Settings) -> None:
        self._dsn = settings.postgres_url
        self._gate = asyncio.Lock()  # one prepare or start at a time: both look at, and one sets, the child
        self._job_id: str | None = None  # the live child's
        self._proc: Process | None = None
        self._reaper: asyncio.Task[None] | None = None
        self._closing = asyncio.Event()

    async def startup(self) -> None:
        """Best effort: with the database down, `serve` still starts and answers option chains."""
        try:
            swept = await download.sweep_stale(self._dsn, SWEEP_TIMEOUT_S)
            if swept:
                log.warning("marked %d interrupted download job(s) as failed", swept)
        except Exception as e:
            log.warning("could not look for interrupted download jobs: %s", type(e).__name__)

    async def shutdown(self) -> None:
        self._closing.set()
        async with self._gate:  # a start already under way finishes first; whoever has it is on a deadline
            reaper, proc = self._reaper, self._proc
        if reaper is None or proc is None:
            return
        for stop in (proc.terminate, proc.kill):
            if proc.returncode is None:
                with contextlib.suppress(ProcessLookupError):
                    stop()
            await asyncio.wait({reaper}, timeout=STOP_WAIT_S)
            if reaper.done():
                return
            if proc.returncode is not None:  # only the database is slow; the next sweep has the row
                break
        log.error("download job %s did not stop cleanly", self._job_id)

    @contextlib.asynccontextmanager
    async def _turn(self, limit_s: float) -> AsyncIterator[Callable[[], float]]:
        """Holds the gate; yields a function that says how much of `limit_s` is left. TimeoutError if the
        turn doesn't come in time."""
        loop = asyncio.get_running_loop()
        deadline = loop.time() + limit_s
        async with asyncio.timeout_at(deadline):
            await self._gate.acquire()
        try:
            yield lambda: deadline - loop.time()
        finally:
            self._gate.release()

    async def prepare(self, req: PrepareRequest | ExpiredPrepareRequest) -> dict[str, Any]:
        async with self._turn(PREPARE_LIMIT_S) as left:
            if (live := await self._live_job(left)) is not None:
                raise _busy(live)
            account = str(req.account_id)
            if isinstance(req, ExpiredPrepareRequest):
                return await expired.prepare(
                    self._dsn, req, account=account, username=req.username, limit_s=left()
                )
            spec = download.JobSpec.model_validate(
                {"interval": req.interval, "from": req.from_, "to": req.to}
            )
            return await download.prepare(
                self._dsn,
                spec,
                req.instrument_ids,
                account=account,
                username=req.username,
                limit_s=left(),
            )

    async def start(self, job_id: str, token: SecretStr) -> None:
        """Starting the child is the last step and needs no database, so any failure before it leaves no child.
        Once this job has one, no failure is reported, only that it is busy."""
        try:
            async with self._turn(START_LIMIT_S) as left:
                if self._closing.is_set():
                    raise download.JobBusy("the service is shutting down")
                live = await self._live_job(left)
                if live is None:
                    status = await download.job_status(self._dsn, job_id, left())
                    if status is None:
                        raise download.NoSuchJob("no such download job")
                    if status != "queued":
                        raise download.JobNotQueued("the job is not waiting to start")
                    await self._spawn(job_id, token)
                    return
        except Exception:
            if self._job_id != job_id:
                raise
            live = job_id
        if live == job_id:
            # The gateway fails a job whose start was refused, if it is still `queued`. This one is starting
            # already: refuse only once its child has claimed it.
            await self._until_claimed(job_id)
        raise _busy(live)

    async def _live_job(self, left: Callable[[], float]) -> str | None:
        """The live child's job. A child whose job has ended is only exiting, and gets a moment to do so."""
        if self._job_id is None or self._reaper is None:
            return None
        if await download.job_status(self._dsn, self._job_id, left()) not in ("queued", "running"):
            await asyncio.wait({self._reaper}, timeout=min(EXIT_WAIT_S, left()))
        return self._job_id

    async def _until_claimed(self, job_id: str) -> None:
        loop = asyncio.get_running_loop()
        deadline = loop.time() + LEAVE_QUEUED_WAIT_S
        with contextlib.suppress(Exception):  # the answer is `busy` whatever the database says, or doesn't
            while (left := deadline - loop.time()) > 0:
                if await download.job_status(self._dsn, job_id, left) != "queued":
                    return
                await asyncio.sleep(0.1)

    async def _spawn(self, job_id: str, token: SecretStr) -> None:
        # -P: without it `-m` puts the working directory first on sys.path, and a stray httpx.py there
        # would run in the process that reads the token.
        argv = (sys.executable, "-P", "-m", "vyuha_quant.cli", "download", "run-job", "--job", job_id)
        proc = await asyncio.create_subprocess_exec(
            *argv,
            stdin=PIPE,
            stdout=2,  # its report joins its logs on our stderr
            env=job_env(os.environ),
            start_new_session=True,  # Ctrl-C reaches it through shutdown(), once
        )
        self._job_id, self._proc = job_id, proc
        self._reaper = asyncio.create_task(self._reap(job_id, proc))
        log.info("download job %s started, pid %d", job_id, proc.pid)
        assert proc.stdin is not None
        with contextlib.suppress(BrokenPipeError, ConnectionResetError):  # it has died: _reap records that
            proc.stdin.write(token.get_secret_value().encode() + b"\n")
            await proc.stdin.drain()
        proc.stdin.close()

    async def _reap(self, job_id: str, proc: Process) -> None:
        try:
            code = await proc.wait()
            log.info("download job %s exited with %d", job_id, code)
            for delay in (*REAP_RETRY_S, None):
                if await self._record_end(job_id) or delay is None:
                    return
                with contextlib.suppress(TimeoutError):
                    await asyncio.wait_for(self._closing.wait(), delay)
                if self._closing.is_set():
                    return  # the next prepare, CLI run or `serve` start sweeps the row
        finally:  # only now: until then a new prepare could queue the row this is about to fail
            self._job_id = self._proc = None

    async def _record_end(self, job_id: str) -> bool:
        try:
            await download.mark_interrupted(self._dsn, job_id, REAP_TRY_S)
        except Exception as e:
            log.error("could not check how download job %s ended: %s", job_id, type(e).__name__)
            return False
        return True


def _busy(job_id: str) -> download.JobBusy:
    return download.JobBusy("another Upstox download is running", job_id)


_STATUS = {
    download.JobBusy.code: 409,
    download.JobNotQueued.code: 409,
    download.NoSuchJob.code: 404,
}  # any other refusal is 422


def _error(status: int, code: str, detail: str, **extra: str) -> JSONResponse:
    return JSONResponse({"code": code, "detail": detail, **extra}, status)


async def _answer(work: Awaitable[dict[str, Any]], status: int) -> Response:
    try:
        return JSONResponse(jsonable_encoder(await work), status)
    except DownloadError as e:
        extra = {"job_id": e.job_id} if isinstance(e, download.JobBusy) and e.job_id else {}
        return _error(_STATUS.get(e.code, 422), e.code, download.public_text(e), **extra)
    except Exception as e:
        log.error("download request failed: %s", type(e).__name__)
        return _error(500, "INTERNAL", "internal error")


class LoopbackOnly:
    """Refuses download calls that a web page could make, before their body is read. The custom header forces
    a CORS preflight, which nothing answers; the Host check stops DNS rebinding."""

    def __init__(self, app: ASGIApp, bound_to_loopback: bool) -> None:
        self._app = app
        self._bound_to_loopback = bound_to_loopback

    async def __call__(self, scope: Scope, receive: Receive, send: Send) -> None:
        if scope["type"] == "http" and scope["path"].startswith(PREFIX) and not self._allowed(scope):
            refusal = _error(403, "FORBIDDEN", "download calls come from the gateway, over loopback")
            await refusal(scope, receive, send)
            return
        await self._app(scope, receive, send)

    def _allowed(self, scope: Scope) -> bool:
        headers: dict[bytes, bytes] = dict(scope["headers"])
        return (
            self._bound_to_loopback
            and headers.get(b"x-vyuha-internal") == b"1"
            and _loopback_host(headers.get(b"host", b"").decode("latin-1"))
        )


def _loopback_host(header: str) -> bool:
    if any(c in header for c in "@/?#"):
        return False
    try:
        return is_loopback(urlsplit(f"//{header}").hostname or "")
    except ValueError:
        return False


def lifespan(runner: JobRunner) -> Callable[[FastAPI], AbstractAsyncContextManager[None]]:
    @contextlib.asynccontextmanager
    async def run(_app: FastAPI) -> AsyncIterator[None]:
        await runner.startup()
        try:
            yield
        finally:
            await runner.shutdown()

    return run


def install(app: FastAPI, runner: JobRunner, settings: Settings) -> None:
    app.add_middleware(LoopbackOnly, bound_to_loopback=is_loopback(settings.http_host))

    @app.exception_handler(RequestValidationError)
    async def invalid(request: Request, exc: RequestValidationError) -> Response:
        # FastAPI's own handler echoes the input, which may hold a token. Error types are pydantic's fixed
        # names; locations and messages are left out, because a location can be a key from the body.
        kinds = ", ".join(sorted({str(e["type"]) for e in exc.errors()}))
        download_call = request.url.path.startswith(PREFIX)
        code = download.SpecError.code if download_call else "REQUEST_INVALID"
        return _error(422, code, f"the request is not valid: {kinds}")

    @app.exception_handler(HTTPException)
    async def http_error(request: Request, exc: HTTPException) -> Response:
        if not request.url.path.startswith(PREFIX):
            return await http_exception_handler(request, exc)
        if exc.status_code == 400:  # FastAPI's answer to a body that isn't text
            return _error(422, download.SpecError.code, "the request is not valid: body")
        return _error(
            exc.status_code, "NOT_FOUND" if exc.status_code == 404 else "HTTP_ERROR", "no such call"
        )

    @app.post(PREFIX + "/jobs")
    async def prepare(req: PrepareRequest) -> Response:
        return await _answer(runner.prepare(req), 200)

    @app.post(PREFIX + "/expired-jobs")
    async def prepare_expired(req: ExpiredPrepareRequest) -> Response:
        return await _answer(runner.prepare(req), 200)

    @app.post(PREFIX + "/jobs/{job_id}/start")
    async def start(job_id: UUID, req: StartRequest) -> Response:
        async def work() -> dict[str, Any]:
            await runner.start(str(job_id), req.token)
            return {"job_id": str(job_id)}

        return await _answer(work(), 202)
