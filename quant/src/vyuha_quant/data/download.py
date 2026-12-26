"""Historical download jobs (F-RS-1, STRATEGY_SDK_AND_BACKTEST §1): plan, fetch, validate, store.

`download_coverage` is the resume point. A chunk is written to the lake first and then recorded in one
transaction with its catalogue rows and the job's progress, so after a kill the chunk is either recorded
or fetched again: its bars merge away as duplicates and the catalogue catches up with the files. A re-run
plans only the dates nobody has finished. A chunk with rejected rows (unreadable, invalid, or a whole day outside any
known session) or a trading day with no bars isn't recorded, so a re-run retries it. Days before an
instrument's first bar aren't gaps: it wasn't listed yet.

Two ways in, one implementation: `run` (the CLI: checks and runs in one process) and `prepare` + `run_job`
(the API: `serve` checks and queues, a child process runs). Both store the same `spec`, so either resumes
the other's job. One download runs at a time, held by an advisory lock. `cancelled` is written by the gateway
and never overwritten here: every status change names the state it expects.
"""

from __future__ import annotations

import asyncio
import csv
import io
import logging
from collections.abc import Sequence
from dataclasses import asdict, dataclass, field
from datetime import UTC, date, datetime, time, timedelta
from pathlib import Path
from time import monotonic
from typing import Any, Literal
from urllib.parse import urlsplit

import polars as pl
from aiolimiter import AsyncLimiter
from pydantic import BaseModel, ConfigDict, Field

from .. import config, db
from .lake import SCHEMA, PartitionWrite, empty_bars, to_price_units, write_bars
from .limits import UPSTOX_INTERVALS, UPSTOX_RATE, IntervalLimit, pace_seconds
from .upstox_history import API_BASE, DownloadError, StaticIPNotOnHost, UpstoxHistory, preflight_source_ip

log = logging.getLogger("vyuha.download")

SOURCE = "upstox"
SESSION_OPEN = time(9, 15)
SESSION_CLOSE = time(15, 30)
_LOCK_NAMESPACE = (
    0x76796468  # pg advisory lock: one running job per source, which shares one set of lake files
)
_LOCK_UPSTOX = 1

Range = tuple[date, date]  # both ends inclusive


class SpecError(DownloadError):
    code = "DOWNLOAD_SPEC_INVALID"


class JobBusy(DownloadError):
    code = "DOWNLOAD_ALREADY_RUNNING"

    def __init__(self, message: str, job_id: str | None = None) -> None:
        super().__init__(message)
        self.job_id = job_id  # the job that is running, when this service's own child runs it


class JobNotQueued(DownloadError):
    code = "DOWNLOAD_JOB_NOT_QUEUED"


class NoSuchJob(DownloadError):
    code = "DOWNLOAD_JOB_NOT_FOUND"


class _Cancelled(Exception):
    """The job's row is no longer `running`: stop, keep what is recorded."""


class AccountNotUsable(DownloadError):
    code = "DOWNLOAD_ACCOUNT_NOT_USABLE"


class JobSpec(BaseModel):
    """A job file: what to fetch. `to` defaults to the last finished day; later dates are clamped to it."""

    model_config = ConfigDict(extra="forbid", frozen=True, populate_by_name=True)

    interval: Literal["1minute", "day"]
    from_: date = Field(alias="from")
    to: date | None = None
    symbols: tuple[str, ...] = ()  # "NSE:NIFTY 50"
    constituents_csv: str | None = (
        None  # NSE's index list, downloaded by hand (ADR-019); relative to the job file
    )
    include_expired: Literal[False] = False  # expired F&O is M4.1b


@dataclass(frozen=True, slots=True)
class Instrument:
    id: int
    upstox_key: str
    label: str


@dataclass(frozen=True, slots=True)
class Chunk:
    instrument: Instrument
    start: date
    end: date


@dataclass(slots=True)
class Dropped:
    outside_session: int = 0
    bad_ohlc: int = 0
    duplicates: int = 0
    malformed: int = 0
    session_days_unplaced: int = 0  # days with bars but none inside a known session: a special session?

    @property
    def rejected(self) -> int:
        """Drops that leave a hole in the chunk. Routine ones (a 15:30 candle, a duplicate) don't."""
        return self.malformed + self.bad_ohlc + self.session_days_unplaced


@dataclass(slots=True)
class Totals:
    requests: int = 0
    http_429: int = 0
    new_bars: int = 0
    chunks_incomplete: int = 0  # rejected rows or a gap, so not recorded; a re-run fetches them again
    days_without_bars: int = 0  # trading days after the first bar with none: gaps, never filled
    days_known_gap: int = 0  # recorded by a person (`download known-gap`): no bars there, and that's true
    days_before_first_bar: int = 0  # not listed yet, or a broker hole at the very start: can't be told apart
    dropped: Dropped = field(default_factory=Dropped)


def last_finished_day(now: datetime | None = None) -> date:
    """Yesterday IST. Today's candles are incomplete, and a chunk once recorded is never fetched again."""
    return config.today_ist(now) - timedelta(days=1)


def read_constituents(text: str) -> list[str]:
    """Symbols from NSE's index constituents CSV (columns include Symbol and Series)."""
    rows = list(csv.DictReader(io.StringIO(text.lstrip("﻿"))))
    if not rows or "Symbol" not in rows[0]:
        raise SpecError("constituents CSV has no Symbol column")
    return [f"NSE:{r['Symbol'].strip()}" for r in rows if r["Symbol"].strip()]


def load_symbols(spec: JobSpec, spec_dir: Path) -> list[str]:
    symbols = list(spec.symbols)
    if spec.constituents_csv:
        path = spec_dir / spec.constituents_csv
        try:
            symbols += read_constituents(path.read_text())
        except OSError:
            raise SpecError(f"cannot read {path}: download it from NSE by hand (docs/RUN_LOCAL.md)") from None
    if not symbols:
        raise SpecError("the job names no instruments")
    return list(dict.fromkeys(symbols))


def missing_ranges(want: Range, covered: Sequence[Range]) -> list[Range]:
    """The parts of `want` that no covered range includes."""
    out: list[Range] = []
    cursor = want[0]
    for start, end in sorted(covered):
        if end < cursor:
            continue
        if start > want[1]:
            break
        if start > cursor:
            out.append((cursor, start - timedelta(days=1)))
        cursor = max(cursor, end + timedelta(days=1))
    if cursor <= want[1]:
        out.append((cursor, want[1]))
    return out


def split_range(r: Range, max_months: int) -> list[Range]:
    """Splits a range on calendar-month boundaries, at most `max_months` calendar months per piece."""
    out: list[Range] = []
    start = r[0]
    while start <= r[1]:
        month = start.year * 12 + (start.month - 1) + max_months
        first_after = date(month // 12, month % 12 + 1, 1)
        end = min(r[1], first_after - timedelta(days=1))
        out.append((start, end))
        start = end + timedelta(days=1)
    return out


def _sessions(day_rows: Any) -> dict[date, list[tuple[time, time]]]:
    """Holidays → their special-session windows (`[{"open": "18:15", "close": "19:15"}]`), or none."""
    out: dict[date, list[tuple[time, time]]] = {}
    for r in day_rows:
        windows = r["special_session"] or []
        out[r["day"]] = [(time.fromisoformat(w["open"]), time.fromisoformat(w["close"])) for w in windows]
    return out


def normalise(
    candles: Sequence[Sequence[Any]],
    interval: str,
    holidays: dict[date, list[tuple[time, time]]],
    dropped: Dropped,
) -> pl.DataFrame:
    """Validates one chunk: sorted, deduplicated, inside the session, sane OHLC. Bad rows are counted."""
    rows: dict[datetime, tuple[Any, ...]] = {}
    outside_days: set[date] = set()
    for c in candles:
        try:
            parsed = datetime.fromisoformat(c[0])
            if parsed.tzinfo is None:  # never guess a zone (invariant 9)
                raise ValueError("naive timestamp")
            ts = parsed.astimezone(config.IST)
            o, hi, lo, cl = (to_price_units(c[i]) for i in (1, 2, 3, 4))
            volume, oi = int(c[5]), int(c[6])
        except (ValueError, TypeError, IndexError, ArithmeticError):
            dropped.malformed += 1
            continue
        if not 0 < lo <= min(o, cl) <= max(o, cl) <= hi or volume < 0 or oi < 0:
            dropped.bad_ohlc += 1
            continue
        if interval != "day" and not _in_session(ts, holidays):
            dropped.outside_session += 1
            outside_days.add(ts.date())
            continue
        if ts in rows:
            dropped.duplicates += 1
            continue
        rows[ts] = (ts.astimezone(UTC), o, hi, lo, cl, volume, oi)
    dropped.session_days_unplaced += len(outside_days - {k.date() for k in rows})
    if not rows:
        return empty_bars()
    ordered = [rows[k] for k in sorted(rows)]
    return pl.DataFrame(ordered, schema=SCHEMA, orient="row")


def _in_session(ts: datetime, holidays: dict[date, list[tuple[time, time]]]) -> bool:
    t = ts.time()
    windows = holidays.get(ts.date())
    if windows is None:
        return SESSION_OPEN <= t < SESSION_CLOSE
    return any(a <= t < b for a, b in windows)


def _trading_days_without_bars(
    bars: pl.DataFrame, chunk: Chunk, holidays: dict[date, list[tuple[time, time]]]
) -> list[date]:
    """Days the exchange calendar says traded, with no bars: a weekday that isn't a holiday, or a special session."""
    have = (
        set(bars["ts"].dt.convert_time_zone("Asia/Kolkata").dt.date().unique().to_list())
        if not bars.is_empty()
        else set()
    )
    days = (chunk.start + timedelta(days=i) for i in range((chunk.end - chunk.start).days + 1))
    return [d for d in days if d not in have and (bool(holidays[d]) if d in holidays else d.weekday() < 5)]


async def _first_stored_day(conn: db.Conn, interval: str, instrument_id: int) -> date | None:
    first = await conn.fetchval(
        "SELECT min(from_ts) FROM dataset WHERE source = $1 AND interval = $2 AND instrument_id = $3",
        SOURCE,
        interval,
        instrument_id,
    )
    return first.astimezone(config.IST).date() if first is not None else None


async def _record_coverage(conn: db.Conn, interval: str, chunk: Chunk, job_id: Any) -> None:
    await conn.execute(
        """INSERT INTO download_coverage (source, interval, instrument_id, from_date, to_date, job_id)
           VALUES ($1, $2, $3, $4, $5, $6) ON CONFLICT DO NOTHING""",
        SOURCE,
        interval,
        chunk.instrument.id,
        chunk.start,
        chunk.end,
        job_id,
    )


async def _instruments(conn: db.Conn, symbols: list[str]) -> list[Instrument]:
    out: list[Instrument] = []
    bad: list[str] = []
    for s in symbols:
        exchange, _, tradingsymbol = s.partition(":")
        row = await conn.fetchrow(
            """SELECT id, upstox_key FROM instrument
               WHERE exchange::text = $1 AND tradingsymbol = $2 AND valid_to IS NULL AND upstox_key IS NOT NULL""",
            exchange,
            tradingsymbol,
        )
        if row is None:
            bad.append(s)
        else:
            out.append(Instrument(row["id"], row["upstox_key"], s))
    if bad:
        raise SpecError(f"not in the instrument master with an Upstox key: {', '.join(bad)}")
    return out


async def _instruments_by_id(conn: db.Conn, ids: Sequence[int]) -> list[Instrument]:
    rows = await conn.fetch(
        """SELECT id, upstox_key, exchange::text || ':' || tradingsymbol AS label FROM instrument
           WHERE id = ANY($1::bigint[]) AND valid_to IS NULL AND upstox_key IS NOT NULL ORDER BY id""",
        list(ids),
    )
    if missing := sorted(set(ids) - {r["id"] for r in rows}):
        raise SpecError(
            f"not current in the instrument master with an Upstox key: {', '.join(map(str, missing))}"
        )
    return [Instrument(r["id"], r["upstox_key"], r["label"]) for r in rows]


async def _plan(
    conn: db.Conn, spec: JobSpec, limit: IntervalLimit, items: list[Instrument], to: date
) -> list[Chunk]:
    if spec.from_ < limit.earliest:
        raise SpecError(f"Upstox has {spec.interval} data only from {limit.earliest}")
    if spec.from_ > to:
        raise SpecError(f"nothing to fetch: from {spec.from_} is after {to}")
    chunks: list[Chunk] = []
    for inst in items:
        rows = await conn.fetch(
            """SELECT from_date, to_date FROM download_coverage
               WHERE source = $1 AND interval = $2 AND instrument_id = $3""",
            SOURCE,
            spec.interval,
            inst.id,
        )
        covered = [(r["from_date"], r["to_date"]) for r in rows]
        for gap in missing_ranges((spec.from_, to), covered):
            chunks += [Chunk(inst, a, b) for a, b in split_range(gap, limit.max_months)]
    return chunks


async def plan_report(dsn: str, spec: JobSpec, spec_dir: Path, now: datetime | None = None) -> dict[str, Any]:
    """What a run would fetch, without a token or a single broker request."""
    conn = await db.connect(dsn)
    try:
        items = await _instruments(conn, load_symbols(spec, spec_dir))
        to = min(spec.to or date.max, last_finished_day(now))
        chunks = await _plan(conn, spec, UPSTOX_INTERVALS[spec.interval], items, to)
    finally:
        await conn.close()
    pace = pace_seconds(UPSTOX_RATE)
    return {
        "interval": spec.interval,
        "from": spec.from_,
        "to": to,
        "instruments": len(items),
        "requests": len(chunks),
        "pace_seconds": pace,
        "estimated_minutes": round(len(chunks) * pace / 60, 1),
    }


async def _known_gaps(conn: db.Conn, instruments: list[int]) -> set[tuple[int, date]]:
    rows = await conn.fetch(
        "SELECT instrument_id, day FROM download_known_gap WHERE instrument_id = ANY($1::bigint[])",
        instruments,
    )
    return {(r["instrument_id"], r["day"]) for r in rows}


async def add_known_gap(dsn: str, symbol: str, day: date, reason: str, username: str) -> dict[str, Any]:
    """A person records that an instrument has no bars on a day. One instrument, one day, audited, and only an
    admin: a wrong entry would hide a real hole in the data for good."""
    if not reason.strip():
        raise SpecError("a known gap needs a reason")
    conn = await db.connect(dsn)
    try:
        user_id = await conn.fetchval(
            "SELECT id FROM app_user WHERE username = $1 AND is_active AND role = 'admin'", username
        )
        if user_id is None:
            raise SpecError(f"{username} is not an active admin")
        instrument = (await _instruments(conn, [symbol]))[0]
        async with conn.transaction():
            status: str = await conn.execute(
                """INSERT INTO download_known_gap (instrument_id, day, reason, recorded_by)
                   VALUES ($1, $2, $3, $4) ON CONFLICT DO NOTHING""",
                instrument.id,
                day,
                reason,
                user_id,
            )
            added = status.split()[-1] == "1"
            if added:
                await db.audit(
                    conn,
                    "data.known_gap.add",
                    "download_known_gap",
                    f"{instrument.id}:{day}",
                    {"symbol": symbol, "day": day.isoformat(), "reason": reason, "requested_by": username},
                )
    finally:
        await conn.close()
    return {"symbol": symbol, "day": day.isoformat(), "added": added}


async def _upsert_dataset(tx: db.Conn, interval: str, instrument_id: int, w: PartitionWrite) -> None:
    await tx.execute(
        """INSERT INTO dataset (kind, interval, source, instrument_id, from_ts, to_ts, path, row_count, sha256)
           VALUES ('bars', $1, $2, $3, $4, $5, $6, $7, $8)
           ON CONFLICT (path) DO UPDATE SET from_ts = EXCLUDED.from_ts, to_ts = EXCLUDED.to_ts,
             row_count = EXCLUDED.row_count, sha256 = EXCLUDED.sha256""",
        interval,
        SOURCE,
        instrument_id,
        w.from_ts,
        w.to_ts,
        w.path,
        w.row_count,
        w.sha256,
    )


_INTERRUPTED = "DOWNLOAD_INTERRUPTED: the job stopped before it finished, run it again to resume"
_LOCK_WAIT_S = 5.0  # how long a child waits for the lock: a `prepare` or a sweep holds it only briefly
_REAP_WAIT_S = 10.0  # Postgres may notice a killed child, and free its lock, only after a moment


@dataclass(frozen=True, slots=True)
class _Account:
    id: Any
    source_ip: str


@dataclass(frozen=True, slots=True)
class _Work:
    """A checked job: what is left to fetch, and the spec as stored (the same for every way in)."""

    spec: JobSpec
    items: list[Instrument]
    to: date
    chunks: list[Chunk]
    holidays: dict[date, list[tuple[time, time]]]

    @property
    def stored(self) -> dict[str, Any]:
        return {
            "interval": self.spec.interval,
            "from": self.spec.from_.isoformat(),
            "to": self.to.isoformat(),
            "instruments": sorted(i.id for i in self.items),
            "include_expired": False,
        }


def public_text(e: DownloadError) -> str:
    """The message without its code, safe for the job row and for users: never an IP address."""
    if isinstance(e, StaticIPNotOnHost):
        return "the account's static IP is not an address of this host"
    return str(e.args[0]) if e.args else "the download failed"


def _stored_error(e: Exception) -> str:
    # DownloadError text is written to be safe to store; anything else gets only its type.
    return f"{e.code}: {public_text(e)}" if isinstance(e, DownloadError) else f"INTERNAL: {type(e).__name__}"


async def _account(conn: db.Conn, account: str) -> _Account:
    row = await conn.fetchrow(
        """SELECT id, broker::text AS broker, host(static_ip) AS static_ip, data_entitled, status::text AS status
           FROM broker_account WHERE id = $1::uuid""",
        account,
    )
    if row is None:
        raise AccountNotUsable("no such broker account")
    if row["broker"] != SOURCE:
        raise AccountNotUsable(f"M4.1 downloads through Upstox accounts only, not {row['broker']}")
    if row["status"] == "disabled":
        raise AccountNotUsable("the account is disabled")
    if not row["data_entitled"]:
        raise AccountNotUsable("the account is not data-entitled")
    return _Account(row["id"], row["static_ip"])


async def _user(conn: db.Conn, username: str, account_id: Any) -> Any:
    """The CLI's rule: the operator names an active user, and admins and risk managers need no mapping."""
    user_id = await conn.fetchval(
        """SELECT u.id FROM app_user u
           WHERE u.username = $1 AND u.is_active AND (u.role IN ('admin', 'risk_manager') OR EXISTS
             (SELECT 1 FROM account_user_map m WHERE m.user_id = u.id AND m.account_id = $2))""",
        username,
        account_id,
    )
    if user_id is None:
        raise AccountNotUsable(f"{username} is not an active user mapped to this account")
    return user_id


async def _viewer(conn: db.Conn, username: str, account_id: Any) -> Any:
    """The API's rule (ADR-009): mapped to the account with can_view, whatever the role."""
    user_id = await conn.fetchval(
        """SELECT u.id FROM app_user u JOIN account_user_map m ON m.user_id = u.id
           WHERE u.username = $1 AND u.is_active AND m.account_id = $2 AND m.can_view""",
        username,
        account_id,
    )
    if user_id is None:
        raise AccountNotUsable("the user is not active and mapped to this account with view access")
    return user_id


async def _work(conn: db.Conn, spec: JobSpec, items: list[Instrument], now: datetime | None) -> _Work:
    to = min(spec.to or date.max, last_finished_day(now))
    chunks = await _plan(conn, spec, UPSTOX_INTERVALS[spec.interval], items, to)
    holidays = _sessions(
        await conn.fetch("SELECT day, special_session FROM exchange_holiday WHERE exchange = 'NSE'")
    )
    if not holidays or min(holidays).year > spec.from_.year:
        raise SpecError(
            "the holiday calendar doesn't reach back to this job: every holiday would look like a gap. "
            "Run `vyuha-quant holidays seed`"
        )
    return _Work(spec, items, to, chunks, holidays)


async def _lock(conn: db.Conn, wait_s: float = 0) -> bool:
    """Takes the one-download-at-a-time lock, which lasts until this connection ends or `_unlock`."""
    deadline = monotonic() + wait_s
    while not await conn.fetchval("SELECT pg_try_advisory_lock($1, $2)", _LOCK_NAMESPACE, _LOCK_UPSTOX):
        if monotonic() >= deadline:
            return False
        await asyncio.sleep(0.1)
    return True


async def _unlock(conn: db.Conn) -> None:
    await conn.execute("SELECT pg_advisory_unlock($1, $2)", _LOCK_NAMESPACE, _LOCK_UPSTOX)


# Every transaction here and in the gateway takes the job row first and the audit chain second.


async def _settle(
    conn: db.Conn,
    job_id: Any,
    status: Literal["done", "failed"],
    payload: dict[str, Any],
    *,
    error: str | None = None,
    was: Sequence[str] = ("running",),
) -> bool:
    """Ends a job, with its audit row. False if it isn't in one of the `was` states any more: somebody
    cancelled it, and that stands."""
    async with conn.transaction():
        moved = await conn.fetchval(
            """UPDATE download_job SET status = $2::text::job_status, error = $3, updated_at = now()
               WHERE id = $1 AND status::text = ANY($4::text[]) RETURNING id""",
            job_id,
            status,
            error,
            list(was),
        )
        if moved is None:
            return False
        if error is not None:
            payload = {**payload, "error": error}
        await db.audit(conn, f"data.download.{status}", "download_job", str(job_id), payload)
    return True


async def _fail(
    conn: db.Conn, job_id: Any, who: dict[str, Any], error: str, was: Sequence[str] = ("running",)
) -> bool:
    """Best effort: the failure may be the database itself, and then a re-run resumes the job anyway.
    False only if the job had already ended."""
    try:
        return await _settle(conn, job_id, "failed", who, error=error, was=was)
    except Exception:
        log.exception("could not record the failure of job %s", job_id)
        return True


async def _sweep(conn: db.Conn) -> int:
    """Fails jobs whose process is gone. The caller holds the lock, so no `running` row has a live one.
    `queued` rows get five minutes, for the gateway to send their token."""
    async with conn.transaction():
        rows = await conn.fetch(
            """UPDATE download_job j SET status = 'failed', error = $1, updated_at = now()
               FROM broker_account a, app_user u
               WHERE a.id = j.account_id AND u.id = j.requested_by AND a.broker::text = $2
                 AND (j.status = 'running' OR (j.status = 'queued' AND j.updated_at < now() - interval '5 min'))
               RETURNING j.id, j.account_id, u.username""",
            _INTERRUPTED,
            SOURCE,
        )
        for r in rows:
            who = {"account_id": str(r["account_id"]), "requested_by": r["username"], "error": _INTERRUPTED}
            await db.audit(conn, "data.download.failed", "download_job", str(r["id"]), who)
    return len(rows)


async def sweep_stale(dsn: str, limit_s: float = 20.0) -> int:
    """Fails interrupted jobs, unless a download is running (it did this itself when it began)."""
    async with db.session(dsn, limit_s) as conn:
        if not await _lock(conn):
            return 0
        try:
            return await _sweep(conn)
        finally:
            await _unlock(conn)


async def job_status(dsn: str, job_id: str, limit_s: float = 20.0) -> str | None:
    async with db.session(dsn, limit_s) as conn:
        status: str | None = await conn.fetchval(
            "SELECT status::text FROM download_job WHERE id = $1::uuid", job_id
        )
        return status


async def mark_interrupted(dsn: str, job_id: str, limit_s: float = 20.0) -> None:
    """Records that a job's process died without ending it. A `running` row is touched only under the lock:
    if another run holds that, it has already dealt with this row and may be running the job itself."""
    async with db.session(dsn, limit_s) as conn:
        row = await conn.fetchrow(
            """SELECT j.account_id, u.username FROM download_job j JOIN app_user u ON u.id = j.requested_by
               WHERE j.id = $1::uuid AND j.status IN ('queued', 'running')""",
            job_id,
        )
        if row is None:
            return
        who = {"account_id": str(row["account_id"]), "requested_by": row["username"]}
        # _settle, not _fail: the caller retries a database error, so it must see one.
        if await _settle(conn, job_id, "failed", who, error=_INTERRUPTED, was=("queued",)):
            return
        if not await _lock(conn, _REAP_WAIT_S):
            log.warning("job %s: another download holds the lock, leaving its row alone", job_id)
            return
        try:
            await _settle(conn, job_id, "failed", who, error=_INTERRUPTED)
        finally:
            await _unlock(conn)


async def _open_job(
    conn: db.Conn,
    account_id: Any,
    user_id: Any,
    stored: dict[str, Any],
    total: int,
    status: Literal["queued", "running"],
) -> tuple[Any, int]:
    """Continues this account's unfinished job for the same spec, or starts one. Returns (id, chunks done).
    The caller holds the lock and has swept, so no row is `running`. The row is locked before it is changed:
    one cancelled meanwhile no longer matches, and a cancelled job is never reused."""
    row = await conn.fetchrow(
        """SELECT id, progress FROM download_job
           WHERE account_id = $1 AND spec = $2 AND status IN ('queued', 'failed')
           ORDER BY created_at DESC LIMIT 1 FOR UPDATE""",
        account_id,
        stored,
    )
    if row is None:
        job_id = await conn.fetchval(
            """INSERT INTO download_job (requested_by, account_id, spec, status, progress)
               VALUES ($1, $2, $3, $4::text::job_status, $5) RETURNING id""",
            user_id,
            account_id,
            stored,
            status,
            {"done": 0, "total": total, "last_cursor": None, "new_bars": 0},
        )
        return job_id, 0
    done = int(row["progress"].get("done", 0))
    await conn.execute(
        """UPDATE download_job SET status = $2::text::job_status, requested_by = $3, error = NULL,
           updated_at = now(), progress = progress || $4 WHERE id = $1""",
        row["id"],
        status,
        user_id,
        {"total": done + total, "new_bars": 0},  # new_bars counts the latest run only
    )
    return row["id"], done


def _check_pace(pace: float | None, base_url: str) -> None:
    if pace is not None and urlsplit(base_url).hostname not in ("127.0.0.1", "localhost"):
        raise ValueError("a pace override is for a loopback API only: the real one gets the documented pace")


async def run(
    dsn: str,
    spec: JobSpec,
    spec_dir: Path,
    *,
    account: str,
    username: str,
    token: str,
    lake_dir: Path,
    base_url: str = API_BASE,
    pace: float | None = None,
    now: datetime | None = None,
) -> dict[str, Any]:
    """`download run`: checks, opens and runs a job in one go."""
    _check_pace(pace, base_url)
    conn = await db.connect(dsn)
    try:
        acct = await _account(conn, account)
        if not await _lock(conn):
            raise JobBusy("another Upstox download is running")
        await _sweep(conn)
        preflight_source_ip(acct.source_ip)
        user_id = await _user(conn, username, acct.id)
        work = await _work(conn, spec, await _instruments(conn, load_symbols(spec, spec_dir)), now)
        who = {"account_id": str(acct.id), "requested_by": username}
        async with conn.transaction():
            job_id, done = await _open_job(conn, acct.id, user_id, work.stored, len(work.chunks), "running")
            await _audit_open(conn, "data.download.start", job_id, work, who, done)
        return await _execute(
            conn,
            job_id,
            done,
            work,
            who,
            acct.source_ip,
            token,
            lake_dir=lake_dir,
            base_url=base_url,
            pace=pace,
        )
    finally:
        await conn.close()


async def _audit_open(
    conn: db.Conn, action: str, job_id: Any, work: _Work, who: dict[str, Any], done: int
) -> None:
    payload = {**work.stored, **who, "chunks": len(work.chunks), "resumed_at_chunk": done}
    await db.audit(conn, action, "download_job", str(job_id), payload)


async def prepare(
    dsn: str,
    spec: JobSpec,
    instrument_ids: Sequence[int],
    *,
    account: str,
    username: str,
    now: datetime | None = None,
    limit_s: float = 20.0,
) -> dict[str, Any]:
    """First half of an API job: checks it and leaves its row `queued` for `run_job`. No token yet."""
    async with db.session(dsn, limit_s) as conn:
        acct = await _account(conn, account)
        user_id = await _viewer(conn, username, acct.id)
        preflight_source_ip(acct.source_ip)
        work = await _work(conn, spec, await _instruments_by_id(conn, instrument_ids), now)
        if not await _lock(conn):
            raise JobBusy("another Upstox download is running")
        try:
            await _sweep(conn)
            who = {"account_id": str(acct.id), "requested_by": username}
            async with conn.transaction():
                job_id, done = await _open_job(
                    conn, acct.id, user_id, work.stored, len(work.chunks), "queued"
                )
                await _audit_open(conn, "data.download.queued", job_id, work, who, done)
        finally:
            await _unlock(conn)
    return {
        "job_id": str(job_id),
        "chunks": len(work.chunks),
        "total": done + len(work.chunks),
        "done": done,
        "estimated_minutes": round(len(work.chunks) * pace_seconds(UPSTOX_RATE) / 60, 1),
        "from": spec.from_,
        "to": work.to,
    }


async def run_job(
    dsn: str,
    job_id: str,
    *,
    token: str,
    lake_dir: Path,
    base_url: str = API_BASE,
    pace: float | None = None,
    now: datetime | None = None,
) -> dict[str, Any]:
    """Second half of an API job, in its own process: takes a `queued` row and runs its stored spec. What
    `prepare` checked is checked again: minutes may have passed."""
    _check_pace(pace, base_url)
    conn = await db.connect(dsn)
    try:
        job = await conn.fetchrow(
            """SELECT j.id, j.account_id, j.spec, u.username FROM download_job j
               JOIN app_user u ON u.id = j.requested_by WHERE j.id = $1::uuid""",
            job_id,
        )
        if job is None:
            raise NoSuchJob("no such download job")
        who = {"account_id": str(job["account_id"]), "requested_by": job["username"]}
        if not await _lock(conn, _LOCK_WAIT_S):
            busy = JobBusy("another Upstox download is running")
            await _fail(conn, job["id"], who, _stored_error(busy), was=("queued",))
            raise busy
        claimed = await conn.fetchrow(
            """UPDATE download_job SET status = 'running', error = NULL, updated_at = now()
               WHERE id = $1 AND status = 'queued' RETURNING progress""",
            job["id"],
        )
        if claimed is None:
            raise JobNotQueued("the job is not waiting to start")
        done = int(claimed["progress"].get("done", 0))
        try:
            acct = await _account(conn, who["account_id"])
            await _viewer(conn, job["username"], acct.id)
            preflight_source_ip(acct.source_ip)
            spec = JobSpec.model_validate({k: job["spec"][k] for k in ("interval", "from", "to")})
            work = await _work(conn, spec, await _instruments_by_id(conn, job["spec"]["instruments"]), now)
            async with conn.transaction():
                await conn.execute(
                    "UPDATE download_job SET progress = progress || $2, updated_at = now() WHERE id = $1",
                    job["id"],
                    {"total": done + len(work.chunks)},
                )
                await _audit_open(conn, "data.download.start", job["id"], work, who, done)
        except Exception as e:
            await _fail(conn, job["id"], who, _stored_error(e))
            raise
        return await _execute(
            conn,
            job["id"],
            done,
            work,
            who,
            acct.source_ip,
            token,
            lake_dir=lake_dir,
            base_url=base_url,
            pace=pace,
        )
    finally:
        await conn.close()


async def _execute(
    conn: db.Conn,
    job_id: Any,
    done: int,
    work: _Work,
    who: dict[str, Any],
    source_ip: str,
    token: str,
    *,
    lake_dir: Path,
    base_url: str,
    pace: float | None,
) -> dict[str, Any]:
    """Fetches a `running` job's chunks and ends it. The caller's connection holds the lock throughout."""
    interval, limit, holidays = work.spec.interval, UPSTOX_INTERVALS[work.spec.interval], work.holidays

    async def still_running() -> None:
        if await conn.fetchval("SELECT status::text FROM download_job WHERE id = $1", job_id) != "running":
            raise _Cancelled

    step = pace if pace is not None else pace_seconds(UPSTOX_RATE)
    client: UpstoxHistory | None = None
    totals = Totals()
    cancelled = False
    try:
        limiter = AsyncLimiter(1, step)
        if work.chunks:
            # The job before this one may have sent its last request just before it let go of the lock. A new
            # limiter knows nothing of that: use up its free slot, so the first request waits a full step.
            await limiter.acquire()
        client = UpstoxHistory(token, source_ip, limiter, base_url=base_url, before_request=still_running)
        known_gaps = await _known_gaps(conn, [i.id for i in work.items])
        first_days: dict[int, date | None] = {}
        waiting: dict[int, list[Chunk]] = {}  # empty, with no bar yet to say whether it was listed
        for c in work.chunks:
            iid = c.instrument.id
            raw = await client.candles(c.instrument.upstox_key, limit, c.start, c.end)
            rejected_before = totals.dropped.rejected
            bars = normalise(raw, interval, holidays, totals.dropped)
            rejected = totals.dropped.rejected != rejected_before
            writes = write_bars(lake_dir, SOURCE, interval, iid, bars)
            totals.new_bars += sum(w.new_rows for w in writes)

            if iid not in first_days:
                first_days[iid] = await _first_stored_day(conn, interval, iid)
            if not bars.is_empty():
                day = bars["ts"][0].astimezone(config.IST).date()
                first_days[iid] = min(day, first_days[iid] or day)
            first = first_days[iid]
            all_empty = _trading_days_without_bars(bars, c, holidays)
            empty_days = [d for d in all_empty if (iid, d) not in known_gaps]
            totals.days_known_gap += len(all_empty) - len(empty_days)
            gaps = [d for d in empty_days if first is not None and d >= first]
            totals.days_without_bars += len(gaps)
            totals.days_before_first_bar += len(empty_days) - len(gaps)
            if gaps:
                log.error(
                    "no bars: %s %s %d trading day(s) from %s, not recorded",
                    c.instrument.label,
                    interval,
                    len(gaps),
                    gaps[0],
                )
            if rejected:
                log.error("rejected rows: %s %s..%s not recorded", c.instrument.label, c.start, c.end)

            wait = first is None and bool(empty_days) and not rejected
            complete = not rejected and not gaps and not wait
            settled = waiting.pop(iid, []) if first is not None else []
            if wait:
                waiting.setdefault(iid, []).append(c)
            elif not complete:
                totals.chunks_incomplete += 1
            done += len(settled) + (1 if complete else 0)
            # The bars are in the lake by now, so they are recorded even if the job was cancelled meanwhile:
            # dropping them would leave the catalogue behind the files. The status is only read.
            async with conn.transaction():
                status = await conn.fetchval(
                    """UPDATE download_job SET updated_at = now(), progress = progress || $2
                       WHERE id = $1 RETURNING status::text""",
                    job_id,
                    {
                        "done": done,
                        "last_cursor": f"{iid}:{c.end}",
                        "new_bars": totals.new_bars,
                    },
                )
                for w in writes:
                    await _upsert_dataset(conn, interval, iid, w)
                for ready in [*settled, *([c] if complete else [])]:
                    await _record_coverage(conn, interval, ready, job_id)
            if status != "running":
                raise _Cancelled
        for held in waiting.values():  # no bar at all: a wrong key or a broker hole, never a success
            totals.chunks_incomplete += len(held)
            log.error("no bars at all: %s %s, not recorded", held[0].instrument.label, interval)
    except _Cancelled:
        cancelled = True
    except Exception as e:
        await _fail(conn, job_id, who, _stored_error(e))
        raise
    finally:
        if client is not None:
            totals.requests, totals.http_429 = client.requests, client.rate_limited
            await client.aclose()
        log.info("download totals: %s", asdict(totals))
    ending = {**who, **asdict(totals)}
    if not cancelled:
        if totals.chunks_incomplete:  # not done: stays resumable, and the CLI exits non-zero
            error = f"DOWNLOAD_INCOMPLETE: {totals.chunks_incomplete} chunk(s) had rejected rows or gaps, run again"
            cancelled = not await _fail(conn, job_id, ending, error)
        else:
            cancelled = not await _settle(conn, job_id, "done", ending)
    if cancelled:
        log.warning("job %s was cancelled; what it recorded is kept", job_id)
        async with conn.transaction():
            await db.audit(conn, "data.download.stopped", "download_job", str(job_id), ending)
    return {
        "job_id": str(job_id),
        "to": work.to,
        "chunks": len(work.chunks),
        "cancelled": cancelled,
        **asdict(totals),
    }
