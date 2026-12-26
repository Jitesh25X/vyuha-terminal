"""M4.1b download jobs through the internal API: a real `vyuha-quant serve` with a real child process,
against the local fake Upstox server and a throwaway database. No broker is touched."""

from __future__ import annotations

import asyncio
import contextlib
import io
import json
import logging
import os
import re
import signal
import socket
import subprocess
import sys
import threading
import time
from collections.abc import AsyncIterator, Callable, Iterator
from concurrent.futures import ThreadPoolExecutor
from datetime import date
from pathlib import Path
from typing import Any
from urllib.parse import urlsplit, urlunsplit

import asyncpg
import httpx
import pytest
import test_download_integration as base
from aiolimiter import AsyncLimiter
from fastapi.testclient import TestClient

from vyuha_quant import cli, config
from vyuha_quant.api import downloads
from vyuha_quant.api.app import create_app
from vyuha_quant.data import download, upstox_history
from vyuha_quant.data.limits import UPSTOX_INTERVALS

TOKEN = base.TOKEN
MASTER_KEY = "dummy-the-child-must-never-see"
HEADERS = {"X-Vyuha-Internal": "1"}
JOBS = "/internal/download/jobs"
NO_ID = "00000000-0000-0000-0000-000000000000"
fake = base.fake  # the fixture


class Server:
    """A running `serve` process and its stderr."""

    def __init__(self, dsn: str, fake: base.FakeUpstox | None, tmp: Path, cwd: Path | None = None) -> None:
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            port = s.getsockname()[1]
        self.log_path = tmp / "serve.log"
        env = {
            **os.environ,
            "VYUHA_ENV": "dev",
            "POSTGRES_URL": dsn,
            "DATA_LAKE_DIR": str(tmp / "lake"),
            "QUANT_HTTP_ADDR": f"127.0.0.1:{port}",
            "VYUHA_MASTER_KEY": MASTER_KEY,
        }
        if fake is not None:
            env |= {
                "UPSTOX_API_BASE": f"http://127.0.0.1:{fake.server_address[1]}",
                "DOWNLOAD_PACE_S": str(base.PACE),
            }
        with self.log_path.open("w") as log:
            self.proc = subprocess.Popen(
                # -P: like the installed script, `serve` itself never imports from its working directory
                [sys.executable, "-P", "-m", "vyuha_quant.cli", "serve"],
                env=env,
                cwd=cwd,
                stdout=log,
                stderr=log,
            )
        self.http = httpx.Client(base_url=f"http://127.0.0.1:{port}", headers=HEADERS, timeout=30)
        wait_for(self._up)

    def _up(self) -> bool:
        assert self.proc.poll() is None, self.log
        try:
            return self.http.get("/health").status_code == 200
        except httpx.TransportError:
            return False

    @property
    def log(self) -> str:
        return self.log_path.read_text()

    def child_pid(self) -> int:
        return int(re.findall(r"download job \S+ started, pid (\d+)", self.log)[-1])

    def prepare(self, account: str, ids: list[int], **over: Any) -> httpx.Response:
        return self.http.post(JOBS, json=_body(account, ids, **over))

    def start(self, job_id: str, token: str = TOKEN) -> httpx.Response:
        return self.http.post(f"{JOBS}/{job_id}/start", json={"token": token})

    def stop(self) -> None:
        self.http.close()
        if self.proc.poll() is None:
            self.proc.terminate()
        self.proc.wait(timeout=40)


@pytest.fixture
def server(dsn: str, fake: base.FakeUpstox, tmp_path: Path) -> Iterator[Server]:
    s = Server(dsn, fake, tmp_path)
    try:
        yield s
    finally:
        s.stop()


def wait_for(check: Callable[[], Any], timeout: float = 30) -> None:
    deadline = time.monotonic() + timeout
    while not check():
        assert time.monotonic() < deadline, "timed out"
        time.sleep(0.02)


def _account(dsn: str, **seed: Any) -> str:
    """The seeded account, with the user mapped to it: the API path needs that of every role."""
    account = asyncio.run(base._seed(dsn, **seed))
    asyncio.run(
        base._sql(
            dsn,
            """INSERT INTO account_user_map (account_id, user_id, can_view)
               SELECT a.id, u.id, true FROM broker_account a, app_user u""",
        )
    )
    return account


def _body(account: str, ids: list[int], **over: Any) -> dict[str, Any]:
    return {
        "account_id": account,
        "username": "owner",
        "instrument_ids": ids,
        "interval": "1minute",
        "from": "2024-01-01",
        "to": "2024-12-31",
        **over,
    }


def _row(dsn: str, job_id: str) -> dict[str, Any]:
    r = asyncio.run(
        base._one(
            dsn, f"SELECT status::text AS status, error, progress FROM download_job WHERE id='{job_id}'"
        )
    )
    return {"status": r["status"], "error": r["error"], **json.loads(r["progress"])}


def _ended(dsn: str, job_id: str) -> dict[str, Any]:
    wait_for(lambda: _row(dsn, job_id)["status"] not in ("queued", "running"), 60)
    return _row(dsn, job_id)


def _count(dsn: str, sql: str) -> int:
    return int(asyncio.run(base._one(dsn, sql))[0])


def _set(dsn: str, *statements: str) -> None:
    asyncio.run(base._sql(dsn, *statements))


def _actions(dsn: str) -> list[str]:
    return [e["action"] for e in asyncio.run(base._audit_actions(dsn))]


def _all_text(dsn: str) -> str:
    """Every job and audit row, as text."""

    async def read() -> str:
        conn = await asyncpg.connect(dsn)
        try:
            jobs = await conn.fetch("SELECT row_to_json(t)::text FROM download_job t")
            audits = await conn.fetch("SELECT row_to_json(t)::text FROM audit_event t")
            assert jobs
            assert audits
            return "\n".join(r[0] for r in [*jobs, *audits])
        finally:
            await conn.close()

    return asyncio.run(read())


def _spec_file(tmp: Path, symbols: list[str]) -> Path:
    return base._spec(tmp, to="2024-12-31", constituents_csv=None, symbols=symbols)


def _in_process(fake: base.FakeUpstox, tmp: Path) -> dict[str, Any]:
    return {
        "token": TOKEN,
        "lake_dir": tmp / "lake",
        "pace": 0.001,
        "base_url": f"http://127.0.0.1:{fake.server_address[1]}",
    }


def _prepare(dsn: str, account: str, ids: list[int], *, to: str = "2024-12-31", user: str = "owner") -> str:
    spec = download.JobSpec.model_validate({"interval": "1minute", "from": "2024-01-01", "to": to})
    out = asyncio.run(download.prepare(dsn, spec, ids, account=account, username=user))
    return str(out["job_id"])


async def _hold_lock(dsn: str) -> Any:
    conn = await asyncpg.connect(dsn)
    assert await conn.fetchval(
        "SELECT pg_try_advisory_lock($1, $2)", download._LOCK_NAMESPACE, download._LOCK_UPSTOX
    )
    return conn


def _while_locked(dsn: str, work: Callable[[], Any]) -> Any:
    """Awaits work() while another connection holds the download lock."""

    async def go() -> Any:
        conn = await _hold_lock(dsn)
        try:
            return await work()
        finally:
            await conn.close()

    return asyncio.run(go())


def _app(dsn: str = "postgres://unused", addr: str = "127.0.0.1:8090") -> Any:
    return create_app(config.load({"VYUHA_ENV": "dev", "POSTGRES_URL": dsn, "QUANT_HTTP_ADDR": addr}))


def _client(dsn: str = "postgres://unused") -> TestClient:
    return TestClient(_app(dsn), base_url="http://127.0.0.1", headers=HEADERS)


# ───────────── end to end


def test_prepare_start_finish_and_a_rerun_fetches_nothing(
    dsn: str, fake: base.FakeUpstox, server: Server
) -> None:
    account = _account(dsn)
    exposed: list[str] = []

    r = server.prepare(account, [2, 1])
    assert r.status_code == 200, r.text
    job = r.json()
    assert (job["chunks"], job["total"], job["done"]) == (24, 24, 0)
    assert (job["from"], job["to"]) == ("2024-01-01", "2024-12-31")
    assert job["estimated_minutes"] == pytest.approx(0.5, abs=0.1)  # 24 requests at the documented pace
    assert _row(dsn, job["job_id"])["status"] == "queued"
    assert fake.requests == []

    fake.on_request = lambda: exposed.append(base._exposed(server.child_pid()))
    r = server.start(job["job_id"])
    assert (r.status_code, r.json()) == (202, {"job_id": job["job_id"]})
    row = _ended(dsn, job["job_id"])
    assert (row["status"], row["done"], row["total"], row["error"]) == ("done", 24, 24, None)
    assert len(fake.requests) == 24
    assert fake.http_429 == 0

    # The token and the master key: nowhere another process, a log or the database shows them.
    assert exposed
    assert all("run-job" in e for e in exposed)
    if sys.platform == "linux":
        assert all("POSTGRES_URL=" in e for e in exposed)  # the check can see the environment
    text = "\n".join([*exposed, server.log, _all_text(dsn)])
    assert TOKEN not in text
    assert MASTER_KEY not in text
    assert _actions(dsn) == ["data.download.queued", "data.download.start", "data.download.done"]

    fake.on_request = None
    r = server.prepare(account, [1, 2])  # straight away: the old child may still be exiting
    assert r.status_code == 200, r.text
    again = r.json()
    assert again["job_id"] != job["job_id"]
    assert (again["chunks"], again["total"], again["estimated_minutes"]) == (0, 0, 0)
    assert server.start(again["job_id"]).status_code == 202
    assert _ended(dsn, again["job_id"])["status"] == "done"
    assert len(fake.requests) == 24


def test_kill_9_of_the_child_is_recorded_and_the_resume_refetches_nothing_recorded(
    dsn: str, fake: base.FakeUpstox, server: Server
) -> None:
    account = _account(dsn)
    ids = list(range(1, 21))
    job = server.prepare(account, ids).json()["job_id"]
    assert server.start(job).status_code == 202
    wait_for(lambda: len(fake.requests) >= 60)
    os.kill(server.child_pid(), signal.SIGKILL)
    row = _ended(dsn, job)
    assert row["status"] == "failed"
    assert row["error"].startswith("DOWNLOAD_INTERRUPTED")
    assert 0 < row["done"] < 240
    assert _count(dsn, "SELECT count(*) FROM download_coverage") == row["done"]

    r = server.prepare(account, ids)
    assert (r.status_code, r.json()["job_id"]) == (200, job)  # the same row, queued again
    assert server.start(job).status_code == 202
    row = _ended(dsn, job)
    assert (row["status"], row["done"], row["total"], row["error"]) == ("done", 240, 240, None)
    assert len(fake.requests) - len(set(fake.requests)) <= 1  # at most the chunk in flight
    assert fake.http_429 == 0
    assert _count(dsn, "SELECT count(*) FROM download_job") == 1


def test_cancel_stops_the_child_and_keeps_what_it_recorded(
    dsn: str, fake: base.FakeUpstox, server: Server
) -> None:
    account = _account(dsn)
    job = server.prepare(account, [1]).json()["job_id"]
    cancel = f"UPDATE download_job SET status='cancelled' WHERE id='{job}'"
    fake.on_request = lambda: _set(dsn, cancel) if len(fake.requests) == 5 else None
    assert server.start(job).status_code == 202
    wait_for(lambda: '"cancelled": true' in server.log)  # the child's report
    row = _row(dsn, job)
    assert (row["status"], row["error"]) == ("cancelled", None)
    assert len(fake.requests) == 6  # the sixth was in flight when the job was cancelled
    assert _count(dsn, "SELECT count(*) FROM download_coverage") == row["done"] == 6
    assert _actions(dsn)[-1] == "data.download.stopped"

    fake.on_request = None
    r = server.prepare(account, [1])  # a cancelled job is never reused
    assert r.status_code == 200, r.text
    new = r.json()
    assert new["job_id"] != job
    assert new["chunks"] == 6
    assert server.start(new["job_id"]).status_code == 202
    assert _ended(dsn, new["job_id"])["status"] == "done"
    assert len(fake.requests) == len(set(fake.requests)) == 12
    assert _row(dsn, job)["status"] == "cancelled"


def test_two_starts_run_one_child_and_the_loser_cannot_fail_the_winner(
    dsn: str, fake: base.FakeUpstox, server: Server
) -> None:
    account = _account(dsn)
    job = server.prepare(account, [1]).json()["job_id"]
    hold = threading.Event()
    fake.on_request = lambda: hold.wait(20) and None

    def start_as_the_gateway(_: int) -> int:
        r = server.start(job)
        if r.status_code != 202:  # what the gateway does when a start fails
            assert (r.json()["code"], r.json()["job_id"]) == ("DOWNLOAD_ALREADY_RUNNING", job)
            _set(dsn, f"UPDATE download_job SET status='failed' WHERE id='{job}' AND status='queued'")
        return r.status_code

    with ThreadPoolExecutor(2) as pool:
        assert sorted(pool.map(start_as_the_gateway, range(2))) == [202, 409]
    hold.set()
    assert _ended(dsn, job)["status"] == "done"
    assert len(fake.requests) == 12
    r = server.start(job)
    assert (r.status_code, r.json()["code"]) == (409, "DOWNLOAD_JOB_NOT_QUEUED")
    assert "job_id" not in r.json()


def test_a_live_child_refuses_another_job_and_names_its_own(
    dsn: str, fake: base.FakeUpstox, server: Server
) -> None:
    account = _account(dsn)
    hold = threading.Event()
    fake.on_request = lambda: hold.wait(20) and None
    other = server.prepare(account, [2]).json()["job_id"]
    job = server.prepare(account, [1]).json()["job_id"]
    assert server.start(job).status_code == 202
    busy = (409, "DOWNLOAD_ALREADY_RUNNING", job)
    for r in (server.prepare(account, [3]), server.start(other)):
        assert (r.status_code, r.json()["code"], r.json()["job_id"]) == busy
    assert _count(dsn, "SELECT count(*) FROM download_job") == 2
    hold.set()
    assert _ended(dsn, job)["status"] == "done"


def test_stopping_serve_stops_the_child_and_records_it(
    dsn: str, fake: base.FakeUpstox, server: Server
) -> None:
    account = _account(dsn)
    job = server.prepare(account, list(range(1, 51))).json()["job_id"]
    assert server.start(job).status_code == 202
    wait_for(lambda: len(fake.requests) >= 5)
    pid = server.child_pid()
    server.stop()
    with pytest.raises(ProcessLookupError):
        os.kill(pid, 0)
    row = _row(dsn, job)
    assert row["status"] == "failed"
    assert row["error"].startswith("DOWNLOAD_INTERRUPTED")


def test_a_job_begun_by_one_path_is_resumed_by_the_other(
    dsn: str, fake: base.FakeUpstox, server: Server, tmp_path: Path
) -> None:
    account = _account(dsn)
    # CLI, then API.
    fake.expire_after = 3
    base._finish(base._start(dsn, fake, tmp_path, _spec_file(tmp_path, ["NSE:SYM1", "NSE:SYM0"]), account))
    fake.expire_after = None
    r = server.prepare(account, [1, 2]).json()
    assert (r["done"], r["total"], r["chunks"]) == (3, 24, 21)
    assert _count(dsn, "SELECT count(*) FROM download_job") == 1
    # API, then CLI: it takes over the queued job, whose start is then refused.
    spec = _spec_file(tmp_path, ["NSE:SYM0", "NSE:SYM1"])
    report, _ = base._finish(base._start(dsn, fake, tmp_path, spec, account))
    assert (report["job_id"], report["chunks"], report["ok"]) == (r["job_id"], 21, True)
    assert server.start(r["job_id"]).json()["code"] == "DOWNLOAD_JOB_NOT_QUEUED"
    assert _count(dsn, "SELECT count(*) FROM download_job") == 1


@pytest.mark.parametrize(
    ("change", "code"),
    [
        ("UPDATE broker_account SET status='disabled'", "DOWNLOAD_ACCOUNT_NOT_USABLE"),
        ("UPDATE broker_account SET data_entitled=false", "DOWNLOAD_ACCOUNT_NOT_USABLE"),
        ("UPDATE account_user_map SET can_view=false", "DOWNLOAD_ACCOUNT_NOT_USABLE"),
        ("UPDATE app_user SET is_active=false", "DOWNLOAD_ACCOUNT_NOT_USABLE"),
        ("UPDATE broker_account SET static_ip='203.0.113.7'", "STATIC_IP_NOT_ON_HOST"),
    ],
)
def test_the_child_checks_again_and_fails_before_any_request(
    dsn: str, fake: base.FakeUpstox, tmp_path: Path, change: str, code: str
) -> None:
    job = _prepare(dsn, _account(dsn), [1])
    _set(dsn, change)
    with pytest.raises(download.DownloadError, match=code):
        asyncio.run(download.run_job(dsn, job, **_in_process(fake, tmp_path)))
    row = _row(dsn, job)
    assert row["status"] == "failed"
    assert row["error"].startswith(code)
    assert "203.0.113.7" not in _all_text(dsn)
    assert fake.requests == []


def test_serve_starts_and_answers_with_the_database_down(tmp_path: Path) -> None:
    with socket.socket() as s:  # bound but not listening: connections are refused
        s.bind(("127.0.0.1", 0))
        server = Server(f"postgres://x:pw-never-shown@127.0.0.1:{s.getsockname()[1]}/x", None, tmp_path)
        try:
            r = server.prepare(NO_ID, [1])
            assert (r.status_code, r.json()) == (500, {"code": "INTERNAL", "detail": "internal error"})
            assert "pw-never-shown" not in server.log
        finally:
            server.stop()


def test_serve_startup_sweeps_an_interrupted_job(dsn: str, tmp_path: Path) -> None:
    job = _prepare(dsn, _account(dsn), [1])
    _set(dsn, "UPDATE download_job SET status='running'")
    server = Server(dsn, None, tmp_path)
    try:
        assert _row(dsn, job)["status"] == "failed"
    finally:
        server.stop()


def test_an_unknown_job_is_404(dsn: str, server: Server) -> None:
    r = server.start(NO_ID)
    assert (r.status_code, r.json()["code"]) == (404, "DOWNLOAD_JOB_NOT_FOUND")
    assert TOKEN not in r.text + server.log


# ───────────── prepare


@pytest.mark.parametrize(
    ("seed", "sql", "over", "code"),
    [
        ({"status": "disabled"}, None, {}, "DOWNLOAD_ACCOUNT_NOT_USABLE"),
        ({"entitled": False}, None, {}, "DOWNLOAD_ACCOUNT_NOT_USABLE"),
        ({}, "UPDATE broker_account SET broker='zerodha'", {}, "DOWNLOAD_ACCOUNT_NOT_USABLE"),
        ({}, "UPDATE app_user SET is_active=false", {}, "DOWNLOAD_ACCOUNT_NOT_USABLE"),
        ({}, "DELETE FROM account_user_map", {}, "DOWNLOAD_ACCOUNT_NOT_USABLE"),  # an admin, but unmapped
        ({}, "UPDATE account_user_map SET can_view=false", {}, "DOWNLOAD_ACCOUNT_NOT_USABLE"),
        ({}, None, {"account_id": NO_ID}, "DOWNLOAD_ACCOUNT_NOT_USABLE"),
        ({"static_ip": "203.0.113.7"}, None, {}, "STATIC_IP_NOT_ON_HOST"),
        ({}, None, {"instrument_ids": [1, 999]}, "DOWNLOAD_SPEC_INVALID"),
        ({}, "UPDATE instrument SET valid_to='2024-01-01' WHERE id=1", {}, "DOWNLOAD_SPEC_INVALID"),
        ({}, "UPDATE instrument SET upstox_key=NULL WHERE id=1", {}, "DOWNLOAD_SPEC_INVALID"),
        ({}, None, {"from": "2021-12-31"}, "DOWNLOAD_SPEC_INVALID"),  # before Upstox's first 1-minute day
        ({}, None, {"from": "2025-01-01"}, "DOWNLOAD_SPEC_INVALID"),  # after `to`
        ({}, "DELETE FROM exchange_holiday", {}, "DOWNLOAD_SPEC_INVALID"),
    ],
)
def test_prepare_refuses_and_stores_nothing(
    dsn: str, seed: dict[str, Any], sql: str | None, over: dict[str, Any], code: str
) -> None:
    account = _account(dsn, **seed)
    if sql:
        _set(dsn, sql)
    r = _client(dsn).post(JOBS, json=_body(account, [1]) | over)
    assert (r.status_code, r.json()["code"]) == (422, code), r.text
    assert "203.0.113.7" not in r.text
    assert _count(dsn, "SELECT count(*) FROM download_job") == 0


@pytest.mark.parametrize("role", ["admin", "risk_manager", "trader", "analyst"])
def test_any_role_mapped_with_can_view_may_prepare(dsn: str, role: str) -> None:
    assert _row(dsn, _prepare(dsn, _account(dsn, role=role), [1]))["status"] == "queued"


def test_prepare_clamps_to_and_is_busy_while_the_lock_is_held(dsn: str) -> None:
    client = _client(dsn)
    body = _body(_account(dsn), [1], interval="day", to=None)
    last = download.last_finished_day().isoformat()
    r = client.post(JOBS, json=body)
    assert r.json()["to"] == last
    spec = json.loads(asyncio.run(base._one(dsn, "SELECT spec FROM download_job"))["spec"])
    assert (spec["from"], spec["to"]) == ("2024-01-01", last)  # never null

    r = _while_locked(dsn, lambda: asyncio.to_thread(client.post, JOBS, json=body))
    assert (r.status_code, r.json()["code"]) == (409, "DOWNLOAD_ALREADY_RUNNING")
    assert "job_id" not in r.json()  # not this service's child: a CLI run


def test_a_reused_job_belongs_to_who_asked_last(dsn: str, fake: base.FakeUpstox, tmp_path: Path) -> None:
    account = _account(dsn)
    job = _prepare(dsn, account, [1])
    _set(
        dsn,
        "UPDATE download_job SET status='failed', error='x'",
        "INSERT INTO app_user (username, display_name, role, password_hash) VALUES ('two','T','admin','x')",
        "INSERT INTO account_user_map (account_id, user_id) SELECT a.id, u.id FROM broker_account a, app_user u WHERE u.username='two'",
    )
    who = "SELECT u.username, j.error, j.status::text FROM download_job j JOIN app_user u ON u.id = j.requested_by"
    assert _prepare(dsn, account, [1], user="two") == job
    assert tuple(asyncio.run(base._one(dsn, who))) == ("two", None, "queued")
    report, _ = base._finish(
        base._start(dsn, fake, tmp_path, _spec_file(tmp_path, ["NSE:SYM0"]), account)  # the CLI, as owner
    )
    assert report["job_id"] == job
    assert tuple(asyncio.run(base._one(dsn, who))) == ("owner", None, "done")


# ───────────── state transitions and locking


@pytest.mark.parametrize(
    ("status", "age", "swept"),
    [
        ("running", "0 s", True),
        ("queued", "4 min", False),
        ("queued", "6 min", True),
        ("done", "1 day", False),
        ("cancelled", "1 day", False),
    ],
)
def test_stale_sweep(dsn: str, status: str, age: str, swept: bool) -> None:
    job = _prepare(dsn, _account(dsn), [1])
    _set(dsn, f"UPDATE download_job SET status='{status}', updated_at = now() - interval '{age}'")
    # Whoever holds the lock may be running that job.
    assert _while_locked(dsn, lambda: download.sweep_stale(dsn)) == 0
    assert _row(dsn, job)["status"] == status

    assert asyncio.run(download.sweep_stale(dsn)) == int(swept)
    row = _row(dsn, job)
    last = asyncio.run(base._audit_actions(dsn))[-1]
    if swept:
        assert row["status"] == "failed"
        assert row["error"].startswith("DOWNLOAD_INTERRUPTED")
        assert (last["action"], last["error"]) == ("data.download.failed", row["error"])
    else:
        assert (row["status"], last["action"]) == (status, "data.download.queued")


def test_sweep_leaves_other_brokers_jobs_alone(dsn: str) -> None:
    job = _prepare(dsn, _account(dsn), [1])
    _set(dsn, "UPDATE download_job SET status='running'", "UPDATE broker_account SET broker='sim'")
    assert asyncio.run(download.sweep_stale(dsn)) == 0
    assert _row(dsn, job)["status"] == "running"


@pytest.mark.parametrize("status", ["queued", "running"])
def test_a_child_that_finds_the_lock_busy_fails_only_its_own_queued_row(
    dsn: str, fake: base.FakeUpstox, tmp_path: Path, monkeypatch: pytest.MonkeyPatch, status: str
) -> None:
    monkeypatch.setattr(download, "_LOCK_WAIT_S", 0.1)
    job = _prepare(dsn, _account(dsn), [1])
    _set(dsn, f"UPDATE download_job SET status='{status}'")
    with pytest.raises(download.JobBusy):
        _while_locked(dsn, lambda: download.run_job(dsn, job, **_in_process(fake, tmp_path)))
    assert _row(dsn, job)["status"] == ("failed" if status == "queued" else "running")
    assert fake.requests == []


def test_a_child_waits_out_a_brief_hold_of_the_lock(dsn: str, fake: base.FakeUpstox, tmp_path: Path) -> None:
    job = _prepare(dsn, _account(dsn), [1], to="2024-01-31")

    async def go() -> None:
        conn = await _hold_lock(dsn)
        run = asyncio.create_task(download.run_job(dsn, job, **_in_process(fake, tmp_path)))
        await asyncio.sleep(0.5)
        await conn.close()
        await run

    asyncio.run(go())
    assert _row(dsn, job)["status"] == "done"


@pytest.mark.parametrize("status", ["running", "done", "failed", "cancelled"])
def test_run_job_takes_only_a_queued_row(
    dsn: str, fake: base.FakeUpstox, tmp_path: Path, status: str
) -> None:
    job = _prepare(dsn, _account(dsn), [1])
    _set(dsn, f"UPDATE download_job SET status='{status}'")
    with pytest.raises(download.JobNotQueued):
        asyncio.run(download.run_job(dsn, job, **_in_process(fake, tmp_path)))
    assert _row(dsn, job)["status"] == status
    assert fake.requests == []


@pytest.mark.parametrize("outcome", ["done", "incomplete", "error"])
def test_a_cancel_that_beats_the_last_status_write_wins(
    dsn: str, fake: base.FakeUpstox, tmp_path: Path, monkeypatch: pytest.MonkeyPatch, outcome: str
) -> None:
    job = _prepare(dsn, _account(dsn), [1], to="2024-01-31")
    real = download._settle

    async def cancelled_first(*args: Any, **kwargs: Any) -> bool:
        await base._sql(dsn, "UPDATE download_job SET status='cancelled'")
        return await real(*args, **kwargs)

    monkeypatch.setattr(download, "_settle", cancelled_first)
    if outcome == "error":
        fake.expire_after = 0
        with pytest.raises(download.DownloadError, match="BROKER_TOKEN_EXPIRED"):
            asyncio.run(download.run_job(dsn, job, **_in_process(fake, tmp_path)))
    else:
        fake.corrupt_first = int(outcome == "incomplete")
        report = asyncio.run(download.run_job(dsn, job, **_in_process(fake, tmp_path)))
        assert report["cancelled"] is True
    row = _row(dsn, job)
    assert (row["status"], row["error"]) == ("cancelled", None)
    assert not {"data.download.done", "data.download.failed"} & set(_actions(dsn))


def test_a_cancel_during_retries_stops_before_the_next_request(
    dsn: str, fake: base.FakeUpstox, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    job = _prepare(dsn, _account(dsn), [1])
    monkeypatch.setattr(fake, "over_limit", lambda now: True)  # every reply is a 429
    fake.on_request = lambda: _set(dsn, "UPDATE download_job SET status='cancelled'")
    report = asyncio.run(download.run_job(dsn, job, **_in_process(fake, tmp_path)))
    assert (report["cancelled"], report["requests"]) == (True, 1)
    assert len(fake.requests) == 1


def test_a_cancelled_cli_run_says_so_and_exits_non_zero(
    dsn: str, fake: base.FakeUpstox, tmp_path: Path
) -> None:
    account = _account(dsn)
    fake.on_request = lambda: _set(dsn, "UPDATE download_job SET status='cancelled'")
    p = base._start(dsn, fake, tmp_path, _spec_file(tmp_path, ["NSE:SYM0"]), account)
    report, _ = base._finish(p)
    assert (report["ok"], report["cancelled"]) == (False, True)
    assert p.returncode == cli.EXIT_CANCELLED != 0


@pytest.mark.parametrize("status", ["queued", "running", "done", "cancelled", "failed"])
def test_a_dead_child_is_recorded_only_if_its_job_never_ended(dsn: str, status: str) -> None:
    job = _prepare(dsn, _account(dsn), [1])
    _set(dsn, f"UPDATE download_job SET status='{status}'")
    asyncio.run(download.mark_interrupted(dsn, job))
    row = _row(dsn, job)
    if status in ("queued", "running"):
        assert row["status"] == "failed"
        assert row["error"].startswith("DOWNLOAD_INTERRUPTED")
    else:
        assert (row["status"], row["error"]) == (status, None)


def test_a_dead_childs_job_taken_over_by_another_run_is_left_alone(
    dsn: str, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setattr(download, "_REAP_WAIT_S", 0.3)
    job = _prepare(dsn, _account(dsn), [1])
    _set(dsn, "UPDATE download_job SET status='running'")
    _while_locked(dsn, lambda: download.mark_interrupted(dsn, job))
    assert _row(dsn, job)["status"] == "running"


def test_prepare_sweeps_and_requeues_an_interrupted_job(dsn: str) -> None:
    account = _account(dsn)
    job = _prepare(dsn, account, [1])
    _set(dsn, "UPDATE download_job SET status='running'")  # its process is gone: nobody holds the lock
    assert _prepare(dsn, account, [1]) == job
    row = _row(dsn, job)
    assert (row["status"], row["error"]) == ("queued", None)
    assert _actions(dsn) == ["data.download.queued", "data.download.failed", "data.download.queued"]


def test_a_reused_row_starts_new_bars_again(dsn: str) -> None:
    account = _account(dsn)
    job = _prepare(dsn, account, [1])
    _set(
        dsn,
        """UPDATE download_job SET status='failed', progress = progress || '{"done": 3, "new_bars": 700}'""",
    )
    assert _prepare(dsn, account, [1]) == job
    row = _row(dsn, job)
    assert (row["new_bars"], row["done"]) == (0, 3)


def test_a_cancel_being_committed_during_prepare_is_never_undone(dsn: str) -> None:
    account = _account(dsn)
    old = _prepare(dsn, account, [1])
    blocked = """SELECT count(*) FROM pg_stat_activity
                 WHERE datname = current_database() AND wait_event_type = 'Lock'"""

    async def go() -> str:
        gateway = await asyncpg.connect(dsn)
        watcher = await asyncpg.connect(dsn)
        try:
            cancel = gateway.transaction()
            await cancel.start()
            await gateway.execute("UPDATE download_job SET status='cancelled'")
            prepare = asyncio.create_task(asyncio.to_thread(_prepare, dsn, account, [1]))
            async with asyncio.timeout(20):
                while not await watcher.fetchval(blocked):
                    assert not prepare.done(), "prepare didn't wait for the row"
                    await asyncio.sleep(0.02)
            await cancel.commit()
            return await prepare
        finally:
            await gateway.close()
            await watcher.close()

    new = asyncio.run(go())
    assert new != old
    assert _row(dsn, old)["status"] == "cancelled"
    assert _row(dsn, new)["status"] == "queued"


# ───────────── waiting: Retry-After, the pace between jobs


def test_a_cancel_during_a_long_retry_after_frees_the_service(
    dsn: str, fake: base.FakeUpstox, server: Server, monkeypatch: pytest.MonkeyPatch
) -> None:
    account = _account(dsn)
    monkeypatch.setattr(fake, "over_limit", lambda now: True)
    fake.retry_after = 600
    job = server.prepare(account, [1]).json()["job_id"]
    assert server.start(job).status_code == 202
    wait_for(lambda: "upstox HTTP 429" in server.log)
    _set(dsn, f"UPDATE download_job SET status='cancelled' WHERE id='{job}'")
    wait_for(lambda: server.prepare(account, [1]).status_code == 200, 20)
    assert len(fake.requests) == 1
    assert _row(dsn, job)["status"] == "cancelled"


def test_retry_after_is_waited_out_in_full_when_nobody_cancels(
    fake: base.FakeUpstox, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setattr(fake, "over_limit", lambda now: len(fake.requests) == 1)  # only the first
    fake.retry_after = 30
    sleeps: list[float] = []
    checks: list[int] = []

    async def sleep(s: float) -> None:
        sleeps.append(s)

    async def check() -> None:
        checks.append(len(fake.requests))

    async def go() -> None:
        c = upstox_history.UpstoxHistory(
            TOKEN,
            "127.0.0.1",
            AsyncLimiter(100, 1),
            base_url=f"http://127.0.0.1:{fake.server_address[1]}",
            sleep=sleep,
            before_request=check,
        )
        await c.candles("K", UPSTOX_INTERVALS["day"], date(2024, 1, 1), date(2024, 1, 31))
        await c.aclose()

    asyncio.run(go())
    assert (sum(sleeps), max(sleeps)) == (30, 1)
    assert len(fake.requests) == 2
    assert checks == [0] + [1] * 31  # before each request, and after every slice


def test_the_pace_holds_from_one_job_to_the_next(dsn: str, fake: base.FakeUpstox, tmp_path: Path) -> None:
    """Only a lower bound on time, so a slow machine can't fail it."""
    account = _account(dsn)
    pace, sent = 1.0, list[float]()
    fake.on_request = lambda: sent.append(time.monotonic())
    first = _prepare(dsn, account, [1], to="2024-01-31")
    asyncio.run(download.run_job(dsn, first, **{**_in_process(fake, tmp_path), "pace": pace}))
    second = _prepare(dsn, account, [2], to="2024-01-31")
    asyncio.run(download.run_job(dsn, second, **{**_in_process(fake, tmp_path), "pace": pace}))
    assert len(sent) == 2
    assert sent[1] - sent[0] >= 0.95 * pace


# ───────────── the child's end, and where its code comes from


class _DeadChild:
    returncode = -9

    async def wait(self) -> int:
        return -9

    def terminate(self) -> None:
        raise ProcessLookupError

    kill = terminate


def _reaping(dsn: str, job: str) -> tuple[Any, Any]:
    runner = downloads.JobRunner(config.load({"VYUHA_ENV": "dev", "POSTGRES_URL": dsn}))
    runner._job_id, runner._proc = job, _DeadChild()  # type: ignore[assignment]
    return runner, runner._reap(job, _DeadChild())  # type: ignore[arg-type]


@pytest.mark.parametrize("status", ["queued", "running"])
def test_a_database_error_while_recording_a_dead_child_is_retried(
    dsn: str, monkeypatch: pytest.MonkeyPatch, status: str
) -> None:
    job = _prepare(dsn, _account(dsn), [1])
    _set(dsn, f"UPDATE download_job SET status='{status}'")
    monkeypatch.setattr(downloads, "REAP_RETRY_S", (0.01, 0.01, 0.01))
    real, tries = download.db.audit, [0]

    async def failing_twice(*args: Any) -> None:
        tries[0] += 1
        if tries[0] <= 2:
            raise ConnectionResetError("database restarting")
        await real(*args)

    monkeypatch.setattr(download.db, "audit", failing_twice)
    runner, reap = _reaping(dsn, job)
    asyncio.run(reap)
    row = _row(dsn, job)
    assert (row["status"], tries[0]) == ("failed", 3)
    assert row["error"].startswith("DOWNLOAD_INTERRUPTED")
    assert runner._job_id is None


def test_recording_a_dead_child_gives_up_and_never_holds_up_shutdown(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    held: list[str | None] = []

    async def down(*_: Any) -> None:
        held.append(runner._job_id)
        raise ConnectionRefusedError

    monkeypatch.setattr(download, "mark_interrupted", down)
    monkeypatch.setattr(downloads, "REAP_RETRY_S", (0.01, 0.01))
    runner, reap = _reaping("postgres://unused", "j")
    asyncio.run(reap)
    assert held == ["j"] * 3  # bounded, and no other job may start until it has given up
    assert runner._job_id is None

    held.clear()
    monkeypatch.setattr(downloads, "REAP_RETRY_S", (600.0, 600.0))
    runner, reap = _reaping("postgres://unused", "j")

    async def go() -> None:
        runner._reaper = asyncio.create_task(reap)
        while not held:
            await asyncio.sleep(0.01)  # the loop still runs
        async with asyncio.timeout(10):
            await runner.shutdown()
        assert runner._reaper.done()

    asyncio.run(go())
    assert held == ["j"]


@contextlib.asynccontextmanager
async def _freezing_proxy(
    dsn: str, monkeypatch: pytest.MonkeyPatch, freeze_at: str
) -> AsyncIterator[tuple[str, asyncio.Event]]:
    """The database behind a proxy that keeps accepting connections but, from the first call of `freeze_at`
    on, passes nothing. Yields its DSN and the event that thaws it, which is also set on the way out."""
    parts = urlsplit(dsn)
    flowing = asyncio.Event()
    if freeze_at != "connect":
        flowing.set()
        owner: Any = {"audit": download.db, "close": asyncpg.Connection}.get(freeze_at, download)
        real, frozen = getattr(owner, freeze_at), [False]

        async def freezing(*args: Any, **kwargs: Any) -> Any:
            if not frozen[0]:
                frozen[0] = True
                flowing.clear()
            return await real(*args, **kwargs)

        monkeypatch.setattr(owner, freeze_at, freezing)

    async def pump(r: asyncio.StreamReader, w: asyncio.StreamWriter) -> None:
        with contextlib.suppress(OSError):
            while data := await r.read(65536):
                await flowing.wait()
                w.write(data)
                await w.drain()
        w.close()

    async def through(r: asyncio.StreamReader, w: asyncio.StreamWriter) -> None:
        db_r, db_w = await asyncio.open_connection(parts.hostname, parts.port or 5432)
        await asyncio.gather(pump(r, db_w), pump(db_r, w))

    proxy = await asyncio.start_server(through, "127.0.0.1", 0)
    port = proxy.sockets[0].getsockname()[1]
    try:
        yield (
            urlunsplit(parts._replace(netloc=f"{parts.netloc.rpartition('@')[0]}@127.0.0.1:{port}")),
            flowing,
        )
    finally:
        flowing.set()
        await asyncio.sleep(0.3)  # whatever was held back arrives now
        proxy.close()


async def _all_done(*work: Any, within: float = 15) -> list[Any]:
    """Results, or a failure rather than a hang: cancelling wouldn't end work stuck on a frozen database."""
    tasks = [asyncio.ensure_future(w) for w in work]
    await asyncio.wait(tasks, timeout=within)
    assert all(t.done() for t in tasks), "stuck"
    return [t.result() for t in tasks]


def _short_limits(monkeypatch: pytest.MonkeyPatch) -> None:
    for name in ("REAP_TRY_S", "SWEEP_TIMEOUT_S", "PREPARE_LIMIT_S", "START_LIMIT_S", "LEAVE_QUEUED_WAIT_S"):
        monkeypatch.setattr(downloads, name, 1.0)
    monkeypatch.setattr(downloads, "REAP_RETRY_S", (0.1,))


def _served(dsn: str, monkeypatch: pytest.MonkeyPatch) -> tuple[httpx.AsyncClient, Any, list[str]]:
    """The app in this event loop, its runner, and the jobs it would have started a child for."""
    runner = downloads.JobRunner(config.load({"VYUHA_ENV": "dev", "POSTGRES_URL": dsn}))
    spawned: list[str] = []

    async def spawn(job_id: str, _token: Any) -> None:
        spawned.append(job_id)

    monkeypatch.setattr(runner, "_spawn", spawn)
    monkeypatch.setattr(downloads, "JobRunner", lambda _settings: runner)
    http = httpx.AsyncClient(
        transport=httpx.ASGITransport(_app(dsn)), base_url="http://127.0.0.1", headers=HEADERS, timeout=None
    )
    return http, runner, spawned


INTERNAL = (500, {"code": "INTERNAL", "detail": "internal error"})


def _said(r: httpx.Response) -> tuple[int, Any]:
    return r.status_code, r.json()


@pytest.mark.parametrize(
    ("freeze_at", "status"),
    [("connect", "running"), ("_settle", "running"), ("audit", "running"), ("_unlock", "failed")],
)
def test_a_frozen_database_cannot_hold_the_download_slot(
    dsn: str, monkeypatch: pytest.MonkeyPatch, freeze_at: str, status: str
) -> None:
    job = _prepare(dsn, _account(dsn), [1])
    _set(dsn, "UPDATE download_job SET status='running'")
    _short_limits(monkeypatch)

    async def go() -> None:
        async with _freezing_proxy(dsn, monkeypatch, freeze_at) as (proxied, _):
            runner, reap = _reaping(proxied, job)
            await _all_done(reap)  # two tries of 1 s
            assert runner._job_id is None

    asyncio.run(go())
    assert _row(dsn, job)["status"] == status  # a late write doesn't land


@pytest.mark.parametrize(
    ("freeze_at", "rows"),
    [("connect", 0), ("_viewer", 0), ("_sweep", 0), ("audit", 0), ("_unlock", 1)],  # _unlock: committed
)
def test_a_frozen_database_fails_prepare_and_nothing_waits_for_it(
    dsn: str, monkeypatch: pytest.MonkeyPatch, freeze_at: str, rows: int
) -> None:
    body = _body(_account(dsn), [1])
    _short_limits(monkeypatch)

    async def go() -> None:
        async with _freezing_proxy(dsn, monkeypatch, freeze_at) as (proxied, thaw):
            http, runner, _ = _served(proxied, monkeypatch)
            first = asyncio.create_task(http.post(JOBS, json=body))
            await asyncio.sleep(0)
            answers = await _all_done(first, http.post(JOBS, json=body), runner.shutdown())
            assert [_said(r) for r in answers[:2]] == [INTERNAL, INTERNAL]
            assert not runner._gate.locked()

            thaw.set()
            await asyncio.sleep(0.3)
            assert (await base._one(dsn, "SELECT count(*) FROM download_job"))[0] == rows
            async with asyncio.timeout(15):  # Postgres frees the dropped connection's lock in its own time
                while (await http.post(JOBS, json=body)).status_code != 200:
                    await asyncio.sleep(0.1)

    asyncio.run(go())
    assert _count(dsn, "SELECT count(*) FROM download_job WHERE status = 'queued'") == 1


@pytest.mark.parametrize(
    ("freeze_at", "status"),
    [("connect", 500), ("close", 202)],  # close: `queued` was read, and nothing more is needed
)
def test_a_start_on_a_frozen_database_has_a_child_exactly_when_it_says_so(
    dsn: str, monkeypatch: pytest.MonkeyPatch, freeze_at: str, status: int
) -> None:
    job = _prepare(dsn, _account(dsn), [1])
    _short_limits(monkeypatch)

    async def go() -> None:
        async with _freezing_proxy(dsn, monkeypatch, freeze_at) as (proxied, thaw):
            http, runner, spawned = _served(proxied, monkeypatch)
            url, token = f"{JOBS}/{job}/start", {"token": TOKEN}
            (answer,) = await _all_done(http.post(url, json=token))
            assert _said(answer) == (INTERNAL if status == 500 else (202, {"job_id": job}))
            started = [job] if status == 202 else []
            assert spawned == started
            assert not runner._gate.locked()
            thaw.set()
            await asyncio.sleep(0.3)
            assert spawned == started  # and none later
            assert (await http.post(url, json=token)).status_code == 202

    asyncio.run(go())


@pytest.mark.parametrize("same_job", [True, False])
def test_a_frozen_database_never_reports_a_live_childs_job_as_failed(
    dsn: str, monkeypatch: pytest.MonkeyPatch, same_job: bool
) -> None:
    """The gateway fails a `queued` job whose start failed, except when told its own job is the busy one."""
    job = _prepare(dsn, _account(dsn), [1])
    _short_limits(monkeypatch)

    async def go() -> None:
        async with _freezing_proxy(dsn, monkeypatch, "connect") as (proxied, _):
            http, runner, spawned = _served(proxied, monkeypatch)
            live = job if same_job else NO_ID
            runner._job_id, runner._reaper = live, asyncio.create_task(asyncio.Event().wait())
            (answer,) = await _all_done(http.post(f"{JOBS}/{job}/start", json={"token": TOKEN}))
            if same_job:
                assert answer.status_code == 409
                assert (answer.json()["code"], answer.json()["job_id"]) == ("DOWNLOAD_ALREADY_RUNNING", job)
            else:
                assert _said(answer) == INTERNAL
            assert (spawned, runner._job_id) == ([], live)

    asyncio.run(go())


@pytest.mark.parametrize("freeze_at", ["connect", "_sweep"])
def test_a_frozen_database_does_not_stop_serve_starting(
    dsn: str, monkeypatch: pytest.MonkeyPatch, freeze_at: str
) -> None:
    _short_limits(monkeypatch)

    async def go() -> None:
        async with _freezing_proxy(dsn, monkeypatch, freeze_at) as (proxied, _):
            _, runner, _ = _served(proxied, monkeypatch)
            await _all_done(runner.startup())

    asyncio.run(go())


def test_a_goodbye_that_freezes_does_not_fail_finished_work(
    dsn: str, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setattr(download.db, "_CLOSE_WAIT_S", 0.2)  # long before the session's own limit

    async def go() -> None:
        async with _freezing_proxy(dsn, monkeypatch, "close") as (proxied, _):
            assert await _all_done(download.job_status(proxied, NO_ID, 60.0)) == [None]

    asyncio.run(go())


def test_waiting_for_an_old_child_to_exit_stays_inside_the_limit(
    dsn: str, monkeypatch: pytest.MonkeyPatch
) -> None:
    account = _account(dsn)
    old = _prepare(dsn, account, [1])
    _set(dsn, "UPDATE download_job SET status='done'")
    _short_limits(monkeypatch)
    monkeypatch.setattr(downloads, "EXIT_WAIT_S", 60.0)

    async def go() -> None:
        http, runner, _ = _served(dsn, monkeypatch)
        runner._job_id, runner._reaper = old, asyncio.create_task(asyncio.Event().wait())
        (answer,) = await _all_done(http.post(JOBS, json=_body(account, [2])))
        assert (answer.status_code, answer.json()["job_id"]) == (409, old)

    asyncio.run(go())


def test_the_limits_fit_inside_the_gateways() -> None:
    go = (Path(__file__).parents[2] / "gateway" / "internal" / "quantc" / "download.go").read_text()
    limits = {k: int(v) for k, v in re.findall(r"(\w+Timeout) = (\d+) \* time\.Second", go)}
    assert limits["PrepareTimeout"] > downloads.PREPARE_LIMIT_S
    assert limits["StartTimeout"] > downloads.START_LIMIT_S + downloads.LEAVE_QUEUED_WAIT_S


def test_the_child_imports_nothing_from_its_working_directory(
    dsn: str, fake: base.FakeUpstox, tmp_path: Path
) -> None:
    cwd = tmp_path / "cwd"
    cwd.mkdir()
    for name in ("httpx", "polars"):
        (cwd / f"{name}.py").write_text(f"open({str(tmp_path / 'loaded')!r}, 'a').write({name!r})\n")
    server = Server(dsn, fake, tmp_path, cwd=cwd)
    try:
        job = server.prepare(_account(dsn), [1]).json()["job_id"]
        assert server.start(job).status_code == 202
        assert _ended(dsn, job)["status"] == "done"
        assert not (tmp_path / "loaded").exists()
    finally:
        server.stop()


# ───────────── the token, and who may call


START = f"{JOBS}/{NO_ID}/start"
SECRET = "s3cret-token"


@pytest.mark.parametrize(
    "content",
    [
        json.dumps({"tokn": SECRET}),
        json.dumps({"token": "ok", SECRET: 1}),  # as a key
        json.dumps({"token": "ok", "x": SECRET}),
        json.dumps({"token": [SECRET]}),
        json.dumps({"token": f"{SECRET} with space"}),
        json.dumps({"token": f"{SECRET}\n"}),
        json.dumps({"token": f"{SECRET}\x00"}),
        json.dumps({"token": f"{SECRET}é"}),
        json.dumps({"token": SECRET * 1000}),
        json.dumps({"token": ""}),
        json.dumps(SECRET),
        f'{{"token": "{SECRET}"',  # cut short
        f'{{"token": "{SECRET}"}}'.encode() + b"\xff",
    ],
)
def test_a_malformed_start_never_echoes_or_logs_its_body(content: str | bytes) -> None:
    logged = io.StringIO()
    handler = logging.StreamHandler(logged)
    root = logging.getLogger()
    level = root.level
    root.addHandler(handler)
    root.setLevel(logging.DEBUG)
    try:
        r = _client().post(START, content=content, headers={"Content-Type": "application/json"})
    finally:
        root.removeHandler(handler)
        root.setLevel(level)
    assert (r.status_code, r.json()["code"]) == (422, "DOWNLOAD_SPEC_INVALID")
    assert set(r.json()) == {"code", "detail"}
    assert SECRET not in r.text + str(r.headers) + logged.getvalue()


def test_optionchain_errors_do_not_echo_input_either() -> None:
    r = _client().post("/internal/optionchain", json={"kind": SECRET})
    assert r.status_code == 422
    assert SECRET not in r.text


@pytest.mark.parametrize("path", [JOBS, START, f"{JOBS}/", "/internal/download/anything"])
@pytest.mark.parametrize(
    ("addr", "headers"),
    [
        ("127.0.0.1:8090", {}),
        ("127.0.0.1:8090", {"X-Vyuha-Internal": "0"}),
        ("127.0.0.1:8090", {**HEADERS, "Host": "evil.example"}),  # DNS rebinding
        ("127.0.0.1:8090", {**HEADERS, "Host": "127.0.0.1.evil.example:8090"}),
        ("127.0.0.1:8090", {**HEADERS, "Host": "evil.example@127.0.0.1"}),
        ("127.0.0.1:8090", {**HEADERS, "Host": "192.168.1.5:8090"}),
        ("127.0.0.1:8090", {**HEADERS, "Host": "[::1"}),
        ("0.0.0.0:8090", HEADERS),
        ("192.168.1.5:8090", HEADERS),
        ("[::]:8090", HEADERS),
        (":8090", HEADERS),
    ],
)
def test_download_routes_refuse_browsers_and_non_loopback(
    addr: str, headers: dict[str, str], path: str
) -> None:
    client = TestClient(_app(addr=addr), base_url="http://127.0.0.1:8090")
    r = client.post(path, content=b"not even json", headers=headers)  # refused before the body is read
    assert (r.status_code, r.json()["code"]) == (403, "FORBIDDEN")
    assert client.get("/health").status_code == 200


@pytest.mark.parametrize("host", ["127.0.0.1:8090", "127.8.0.1", "localhost:8090", "[::1]:8090"])
def test_loopback_hosts_are_accepted(host: str) -> None:
    client = TestClient(_app(addr="[::1]:8090"), base_url="http://127.0.0.1")
    assert client.post(JOBS, json={}, headers={**HEADERS, "Host": host}).status_code == 422


@pytest.mark.parametrize(
    "over",
    [
        {"instrument_ids": []},
        {"instrument_ids": [1, 1]},
        {"instrument_ids": list(range(1, 502))},
        {"instrument_ids": [2**63]},
        {"instrument_ids": ["1"]},
        {"interval": "5minute"},
        {"from": "yesterday"},
        {"account_id": "nope"},
        {"username": ""},
        {"username": "a\x00b"},
        {"include_expired": True},
    ],
)
def test_a_malformed_prepare_is_422(over: dict[str, Any]) -> None:
    r = _client().post(JOBS, json=_body(NO_ID, [1]) | over)
    assert (r.status_code, r.json()["code"]) == (422, "DOWNLOAD_SPEC_INVALID")


def test_the_childs_environment_is_an_allow_list() -> None:
    allowed = {
        "PATH": "/bin",
        "LC_ALL": "C",
        "VYUHA_ENV": "dev",
        "DATA_LAKE_DIR": "d",
        "IV_LTP_MAX_AGE_S": "9",
    }
    refused = {
        "VYUHA_MASTER_KEY": "dummy",
        "UV_PUBLISH_TOKEN": "dummy",
        "JWT_SIGNING_KEY_PATH": "dummy",
        "PATHOLOGY": "dummy",
    }
    assert downloads.job_env({**allowed, **refused}) == allowed


def test_the_childs_allow_list_matches_vyuhactl() -> None:
    go = (Path(__file__).parents[2] / "gateway" / "cmd" / "vyuhactl" / "download.go").read_text()
    block = go.split("var jobEnvPrefixes = []string{")[1].split("\n}")[0]
    entries = re.findall(r'"([A-Z_]+=?)"', block)
    assert {e[:-1] for e in entries if e.endswith("=")} == downloads.JOB_ENV
    assert {e for e in entries if not e.endswith("=")} == set(downloads.JOB_ENV_PREFIXES)


@pytest.mark.parametrize("bad", ["", "\n", f"{SECRET} x\n", f"{SECRET}\x01\n"])
def test_run_job_needs_a_well_formed_token(
    bad: str, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    monkeypatch.setattr(sys, "stdin", io.StringIO(bad))
    assert cli.main(["download", "run-job", "--job", NO_ID]) == 1
    out = capsys.readouterr()
    assert "token" in out.out
    assert SECRET not in out.out + out.err
