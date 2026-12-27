"""F-RS-1, M4.1b phase 2: expired index options, against a local fake of Upstox's three expired-instruments
endpoints that enforces the pace, and throwaway databases. No broker is touched."""

from __future__ import annotations

import asyncio
import hashlib
import json
import os
import re
import signal
import threading
import time
from collections.abc import Iterator
from datetime import UTC, date, datetime, timedelta
from decimal import Decimal
from pathlib import Path
from typing import Any
from urllib.parse import parse_qs, unquote, urlsplit

import asyncpg
import httpx
import polars as pl
import pytest
import test_download as unit
import test_download_api as api
import test_download_integration as base
from conftest import MIGRATIONS
from pydantic import ValidationError
from test_cost_schedule_migration import shape
from test_sync_integration import q

from vyuha_quant.data import candles, download, expired, lake, upstox_history
from vyuha_quant.data.candles import Dropped, normalise
from vyuha_quant.data.limits import UPSTOX_EXPIRED_MAX_MONTHS

NIFTY = "NSE_INDEX|Nifty 50"
INDEX_ID = 51  # after base._seed's 50 equities
JOBS = "/internal/download/expired-jobs"
E1, E2, E3 = "2024-02-01", "2024-02-08", "2024-02-15"  # Thursdays
STRIKES = [21000 + 50 * i for i in range(30)]
server = api.server  # the fixture; it uses this module's `fake`


def contract(expiry: str, strike: Any, option_type: str = "CE", **over: Any) -> dict[str, Any]:
    d, m, y = expiry[8:], expiry[5:7], expiry[:4]
    return {
        "instrument_key": f"NSE_FO|{int(strike * 100)}{option_type}|{d}-{m}-{y}",
        "trading_symbol": f"NIFTY {strike} {option_type} {expiry}",
        "expiry": expiry,
        "strike_price": strike,
        "instrument_type": option_type,
        "lot_size": 50,
        "tick_size": 5.0,
        "freeze_quantity": 1800.0,
        "underlying_key": NIFTY,
        "underlying_symbol": "NIFTY",
        "weekly": True,
        **over,
    }


class FakeExpired(base.FakeUpstox):
    def __init__(self) -> None:
        super().__init__()
        self.RequestHandlerClass = _Handler
        self.chains = {e: [contract(e, s, t) for s in STRIKES for t in ("CE", "PE")] for e in (E1, E2, E3)}
        self.untraded: set[str] = set()  # keys without a single bar
        self.corrupt_keys: set[str] = set()  # their first row is corrupt_row
        self.plan_status: int | None = None  # answers plan_code with this status
        self.plan_code = "UDAPI1149"
        self.first_days: dict[str, date] = {}  # by key; other contracts start on no_bars_before
        self.only_on: dict[date, set[str]] = {}  # the keys that trade on a day; every key on any other day
        self.price = 100.05

    @property
    def candles(self) -> list[str]:
        return [r for r in self.requests if "/historical-candle/" in r]


class _Handler(base._Handler):
    server: FakeExpired

    def do_GET(self) -> None:
        s = self.server
        if not self.path.startswith("/v2/expired-instruments/"):
            return super().do_GET()
        assert self.headers["Authorization"] == f"Bearer {base.TOKEN}"
        with s.lock:
            s.requests.append(self.path)
            limited = s.over_limit(time.monotonic())
            s.http_429 += limited
            expired_token = s.expire_after is not None and len(s.requests) > s.expire_after
        if s.on_request:
            s.on_request()
        if expired_token:
            return self._reply(401, {"status": "error"})
        if limited:
            return self._reply(429, {"status": "error"})
        if s.plan_status:
            return self._reply(s.plan_status, {"status": "error", "errors": [{"errorCode": s.plan_code}]})
        url = urlsplit(self.path)
        rest, args = url.path.split("/")[3:], parse_qs(url.query)
        if rest == ["expiries"]:
            assert args == {"instrument_key": [NIFTY]}
            data: Any = list(s.chains)
        elif rest == ["option", "contract"]:
            assert args["instrument_key"] == [NIFTY]
            data = s.chains[args["expiry_date"][0]]
        else:
            _, key, interval, to, frm = rest
            data = {"candles": self._bars(unquote(key), interval, frm, to)}
        self._reply(200, {"status": "success", "data": data})

    def _bars(self, key: str, interval: str, frm: str, to: str) -> list[list[Any]]:
        s = self.server
        assert key in {r["instrument_key"] for rows in s.chains.values() for r in rows}
        if key in s.untraded:
            return [s.corrupt_row] if key in s.corrupt_keys else []
        unit_ = {"day": "days", "1minute": "minutes"}[interval]
        rows = base._candles(
            unit_, date.fromisoformat(frm), date.fromisoformat(to), frozenset(s.weekend_sessions)
        )
        first = s.first_days.get(key, s.no_bars_before or date.min)
        rows = [
            [r[0], s.price, *r[2:]]
            for r in rows
            if (d := date.fromisoformat(r[0][:10])) not in s.no_bars_on
            and d >= first
            and key in s.only_on.get(d, {key})
        ]
        return [*([s.corrupt_row] if key in s.corrupt_keys else []), *rows]


@pytest.fixture
def fake() -> Iterator[FakeExpired]:
    f = FakeExpired()
    threading.Thread(target=f.serve_forever, daemon=True).start()
    try:
        yield f
    finally:
        f.shutdown()
        f.server_close()


def seed(dsn: str) -> str:
    account = api._account(dsn)
    q(
        dsn,
        """INSERT INTO instrument (exchange, segment, symbol, tradingsymbol, tick_size, upstox_key, valid_from)
           VALUES ('NSE', 'IDX', 'NIFTY 50', 'NIFTY 50', 0.05, $1, '2020-01-01')""",
        NIFTY,
    )
    assert q(dsn, "SELECT id FROM instrument WHERE segment = 'IDX'")[0]["id"] == INDEX_ID
    return account


def spec(**over: Any) -> dict[str, Any]:
    return {
        "underlying_id": INDEX_ID,
        "interval": "1minute",
        "expiry_from": E1,
        "expiry_to": E3,
        **over,
    }


def body(account: str, **over: Any) -> dict[str, Any]:
    return {"account_id": account, "username": "owner", **spec(**over)}


def prepare(dsn: str, account: str, **over: Any) -> dict[str, Any]:
    s = expired.ExpiredSpec.model_validate(spec(**over))
    return asyncio.run(expired.prepare(dsn, s, account=account, username="owner"))


def in_process(fake: FakeExpired, tmp: Path) -> dict[str, Any]:
    return {**api._in_process(fake, tmp), "pace": base.PACE}  # at the real pace the fake never answers 429


def run(
    dsn: str, fake: FakeExpired, tmp: Path, account: str, **over: Any
) -> tuple[dict[str, Any], dict[str, Any]]:
    """Prepares and runs a job in this process. Returns its report and its row."""
    job = prepare(dsn, account, **over)["job_id"]
    report = asyncio.run(download.run_job(dsn, job, **in_process(fake, tmp)))
    return report, api._row(dsn, job)


def fails(dsn: str, fake: FakeExpired, tmp: Path, account: str, match: str, **over: Any) -> dict[str, Any]:
    job = prepare(dsn, account, **over)["job_id"]
    with pytest.raises(download.DownloadError, match=match):
        asyncio.run(download.run_job(dsn, job, **in_process(fake, tmp)))
    row = api._row(dsn, job)
    assert row["status"] == "failed"
    return row


def count(dsn: str, table: str) -> int:
    return api._count(dsn, f"SELECT count(*) FROM {table}")


def files(tmp: Path) -> dict[str, Path]:
    root = tmp / "lake"
    return {f.relative_to(root).as_posix(): f for f in sorted(root.glob("options_expired/**/*.parquet"))}


def bars(tmp: Path) -> pl.DataFrame:
    return pl.concat([pl.read_parquet(f, hive_partitioning=False) for f in files(tmp).values()])


def path_of(expiry: str, interval: str = "1minute") -> str:
    return (
        f"options_expired/source=upstox/underlying=NIFTY/expiry={expiry}/interval={interval}/part-0.parquet"
    )


def covered(dsn: str) -> list[tuple[int, date]]:
    """Every (contract, day) recorded as finished, once."""
    rows = q(
        dsn,
        """SELECT DISTINCT contract_id, d::date AS day
           FROM expired_coverage, generate_series(from_date, to_date, interval '1 day') d""",
    )
    return [(r["contract_id"], r["day"]) for r in rows]


def recorded(dsn: str) -> int:
    """Contracts with something recorded."""
    return len({c for c, _ in covered(dsn)})


def contracts_covering(dsn: str, day: date) -> int:
    return sum(d == day for _, d in covered(dsn))


def catalogue_matches(dsn: str, tmp: Path) -> None:
    on_disk = {
        rel: (hashlib.sha256(f.read_bytes()).hexdigest(), pl.read_parquet(f).height)
        for rel, f in files(tmp).items()
    }
    assert asyncio.run(base._catalogue(dsn)) == on_disk


# ───────────── the whole path, through `serve` and its child


def test_a_job_downloads_everything_once(dsn: str, fake: FakeExpired, server: api.Server) -> None:
    account, tmp = seed(dsn), server.log_path.parent
    r = server.http.post(JOBS, json=body(account))
    assert r.status_code == 200, r.text
    job = r.json()
    assert job == {
        "job_id": job["job_id"],
        "chunks": 0,
        "total": 0,
        "done": 0,
        "estimated_minutes": None,
        "from": E1,
        "to": E3,
    }
    assert fake.requests == []

    totals: list[int] = []
    fake.on_request = lambda: totals.append(api._row(dsn, job["job_id"])["total"])
    assert server.start(job["job_id"]).status_code == 202
    row = api._ended(dsn, job["job_id"])
    fake.on_request = None
    assert (row["status"], row["done"], row["total"], row["error"]) == ("done", 180, 180, None)
    assert row["earliest_expiry_listed"] is None
    # Unknown while listing (1 + 3 requests), then known before the first candle request.
    assert (set(totals[:4]), set(totals[4:])) == ({0}, {180})
    assert fake.http_429 == 0
    assert len(fake.candles) == len(set(fake.candles)) == 180 + 60  # E1's window reaches into two months
    assert not any("|" in r for r in fake.requests)

    # Six trading days in each window (Thursday to Thursday), three bars a day.
    all_bars = bars(tmp)
    assert all_bars.schema == pl.Schema(lake.EXPIRED_SCHEMA)
    assert list(files(tmp)) == [path_of(e) for e in (E1, E2, E3)]
    assert all_bars.height == 180 * 6 * 3 == row["new_bars"]
    assert set(all_bars["open"]) == {1_000_500}
    assert set(all_bars["strike"]) == {s * 10_000 for s in STRIKES}
    for f in files(tmp).values():
        one = pl.read_parquet(f)
        assert one.equals(one.sort("contract_id", "ts"))
        assert one.select("contract_id", "ts").is_unique().all()
    catalogue_matches(dsn, tmp)
    sets = q(dsn, "SELECT DISTINCT kind, instrument_id, interval, source::text FROM dataset")
    assert [tuple(r) for r in sets] == [("options_expired", INDEX_ID, "1minute", "upstox")]
    c = q(dsn, "SELECT * FROM expired_contract WHERE strike = 21050 AND expiry = '2024-02-01' ORDER BY id")[0]
    assert (c["option_type"], c["lot_size"], c["weekly"]) == ("CE", 50, True)
    assert json.loads(c["raw"])["tick_size"] == "5.0"  # the broker's number, not a float
    assert api.TOKEN not in server.log + api._all_text(dsn)

    # The same again: lists only, no candles, no bars, not one byte changed.
    before = {rel: f.read_bytes() for rel, f in files(tmp).items()}
    seen = len(fake.candles)
    again = server.http.post(JOBS, json=body(account)).json()
    assert again["job_id"] != job["job_id"]
    assert server.start(again["job_id"]).status_code == 202
    row = api._ended(dsn, again["job_id"])
    assert (row["status"], row["done"], row["total"], row["new_bars"]) == ("done", 180, 180, 0)
    assert len(fake.candles) == seen
    assert {rel: f.read_bytes() for rel, f in files(tmp).items()} == before
    assert count(dsn, "expired_contract") == 180


def test_kill_9_loses_at_most_one_batch(dsn: str, fake: FakeExpired, server: api.Server) -> None:
    account = seed(dsn)
    job = server.http.post(JOBS, json=body(account, expiry_from=E2)).json()["job_id"]
    assert server.start(job).status_code == 202
    api.wait_for(lambda: len(fake.candles) >= 40)  # the first batch is recorded, the second is not full
    os.kill(server.child_pid(), signal.SIGKILL)
    row = api._ended(dsn, job)
    assert row["error"].startswith("DOWNLOAD_INTERRUPTED")
    assert row["done"] == recorded(dsn) >= expired.BATCH
    catalogue_matches(dsn, server.log_path.parent)
    fetched = len(fake.candles)

    r = server.http.post(JOBS, json=body(account, expiry_from=E2)).json()
    assert (r["job_id"], r["done"], r["total"]) == (job, row["done"], 0)  # resumed; its size unknown again
    assert server.start(job).status_code == 202
    row = api._ended(dsn, job)
    assert (row["status"], row["done"], row["total"]) == ("done", 120, 120)
    assert fetched > expired.BATCH
    assert len(fake.candles) - len(set(fake.candles)) <= expired.BATCH + 1  # and the one in flight
    assert fake.http_429 == 0
    assert bars(server.log_path.parent).height == 120 * 6 * 3
    catalogue_matches(dsn, server.log_path.parent)


# ───────────── stopping and resuming


def test_a_cancel_mid_batch_keeps_what_was_finished(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    account = seed(dsn)
    cancel = "UPDATE download_job SET status = 'cancelled'"
    fake.on_request = lambda: api._set(dsn, cancel) if len(fake.candles) == 30 else None
    report, row = run(dsn, fake, tmp_path, account, expiry_from=E2)
    assert (report["cancelled"], row["status"]) == (True, "cancelled")
    assert len(fake.candles) == 30  # none after the cancel; the one in flight is finished
    assert row["done"] == recorded(dsn) == 30
    assert bars(tmp_path)["contract_id"].n_unique() == 30
    catalogue_matches(dsn, tmp_path)

    fake.on_request = None
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E2)
    assert row["status"] == "done"
    assert len(fake.candles) == len(set(fake.candles)) == 120


def test_an_expired_token_keeps_what_was_finished_and_resumes(
    dsn: str, fake: FakeExpired, tmp_path: Path
) -> None:
    account = seed(dsn)
    fake.expire_after = 3 + 30  # the expiries, two contract lists, then candles
    row = fails(dsn, fake, tmp_path, account, "BROKER_TOKEN_EXPIRED", expiry_from=E2)
    assert row["done"] == recorded(dsn) == 30
    fake.expire_after = None
    report, row = run(dsn, fake, tmp_path, account, expiry_from=E2)
    assert (row["status"], row["done"], row["total"]) == ("done", 120, 120)
    assert report["requests"] == 3 + 90


def crash_after_file(
    monkeypatch: pytest.MonkeyPatch,
    dsn: str,
    fake: FakeExpired,
    tmp: Path,
    account: str,
    nth: int,
    **over: Any,
) -> None:
    """Runs a job that dies between writing its `nth` batch and recording it."""
    real, written = lake._replace, []

    def crashing(src: Path, dst: Path) -> None:
        real(src, dst)
        written.append(dst)
        if len(written) == nth:
            raise base._Crash

    job = prepare(dsn, account, **over)["job_id"]
    with monkeypatch.context() as m:
        m.setattr(lake, "_replace", crashing)
        with pytest.raises(base._Crash):
            asyncio.run(download.run_job(dsn, job, **in_process(fake, tmp)))


@pytest.mark.parametrize("nth", [1, 2])
def test_a_crash_between_the_file_and_its_record_leaves_no_stale_catalogue(
    dsn: str, fake: FakeExpired, tmp_path: Path, monkeypatch: pytest.MonkeyPatch, nth: int
) -> None:
    """The file then holds more than the catalogue knows, or isn't in it at all. Neither is a mismatch."""
    account = seed(dsn)
    crash_after_file(monkeypatch, dsn, fake, tmp_path, account, nth, expiry_from=E3)
    assert bars(tmp_path)["contract_id"].n_unique() == nth * expired.BATCH
    assert (count(dsn, "dataset"), recorded(dsn)) == (nth - 1, (nth - 1) * expired.BATCH)
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert row["status"] == "done"
    catalogue_matches(dsn, tmp_path)


def test_a_file_a_crash_left_is_catalogued_by_the_first_record_that_counts_on_it(
    dsn: str, fake: FakeExpired, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """Otherwise coverage would exist without a dataset row, which every later job refuses."""
    account = seed(dsn)
    fake.untraded = {contract(E3, 21000, t)["instrument_key"] for t in ("CE", "PE")}
    crash_after_file(monkeypatch, dsn, fake, tmp_path, account, 1, expiry_from=E3)
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21000")
    assert (row["status"], recorded(dsn)) == ("done", 2)
    catalogue_matches(dsn, tmp_path)
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert row["status"] == "done"


# ───────────── the lake and the database disagree


def refused(dsn: str, fake: FakeExpired, tmp: Path, account: str, **over: Any) -> None:
    """The job ends LAKE_MISMATCH without a candle request, and changes neither the files nor the records."""

    def state() -> Any:
        records = "expired_contract", "expired_coverage", "dataset"
        return (
            {rel: f.read_bytes() for rel, f in files(tmp).items()},
            [[tuple(r) for r in q(dsn, f"SELECT * FROM {table} ORDER BY 1, 2, 3")] for table in records],
        )

    before = state()
    fake.requests.clear()
    row = fails(dsn, fake, tmp, account, "LAKE_MISMATCH", **over)
    assert (len(fake.candles), row["total"]) == (0, 0)
    assert "options_expired/" not in row["error"]
    assert state() == before


def test_a_lost_file_is_refused_until_it_is_back(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_from=E3)
    path = files(tmp_path)[path_of(E3)]
    kept = path.read_bytes()
    path.unlink()
    refused(dsn, fake, tmp_path, account, expiry_from=E3)
    fake.on_request = lambda: api._set(dsn, "UPDATE download_job SET status = 'cancelled'")
    report, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert (report["cancelled"], row["status"]) == (True, "cancelled")
    fake.on_request = None
    refused(dsn, fake, tmp_path, account, expiry_from=E3)
    refused(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21000")
    refused(dsn, fake, tmp_path, account, expiry_from=E2)  # one bad file refuses the whole job
    path.write_bytes(kept)
    fake.requests.clear()
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert (row["status"], row["done"], len(fake.candles)) == ("done", 60, 0)


def test_a_file_older_than_the_catalogue_is_refused(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21000")
    path = files(tmp_path)[path_of(E3)]
    older = path.read_bytes()
    run(dsn, fake, tmp_path, account, expiry_from=E3)
    path.write_bytes(older)
    refused(dsn, fake, tmp_path, account, expiry_from=E3)


@pytest.mark.parametrize("content", [b"", b"garbage", b"PAR1 garbage PAR1", None])
def test_an_unreadable_file_is_refused(
    dsn: str, fake: FakeExpired, tmp_path: Path, content: bytes | None, caplog: pytest.LogCaptureFixture
) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21000")
    path = files(tmp_path)[path_of(E3)]
    path.write_bytes(path.read_bytes()[:-20] if content is None else content)
    refused(dsn, fake, tmp_path, account, expiry_from=E3)
    assert any(path_of(E3) in m for m in caplog.messages)


def rows_catalogued(dsn: str) -> int:
    return int(q(dsn, "SELECT row_count FROM dataset")[0]["row_count"])


@pytest.mark.parametrize("older", [False, True])
def test_a_file_lost_while_the_job_runs_ends_it(
    dsn: str, fake: FakeExpired, tmp_path: Path, older: bool
) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21000")
    path = files(tmp_path)[path_of(E3)]
    before = path.read_bytes()
    catalogued: list[int] = []

    def lose() -> None:
        if len(fake.candles) == 40:  # after the first batch of this run was recorded
            catalogued.append(rows_catalogued(dsn))
            path.write_bytes(before) if older else path.unlink()

    fake.requests.clear()
    fake.on_request = lose
    row = fails(dsn, fake, tmp_path, account, "LAKE_MISMATCH", expiry_from=E3)
    assert len(fake.candles) == 50  # the second batch is never written
    assert catalogued == [(2 + 25) * 6 * 3] == [rows_catalogued(dsn)]
    assert recorded(dsn) == row["done"] == 2 + 25
    assert (path.read_bytes() if path.exists() else None) == (before if older else None)
    assert "options_expired/" not in row["error"]
    fake.on_request = None
    refused(dsn, fake, tmp_path, account, expiry_from=E3)


def test_a_file_lost_right_before_a_write_is_not_started_anew(
    dsn: str, fake: FakeExpired, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    account = seed(dsn)
    real, calls = lake.write_expired, []

    def lost(root: Path, rel: Path, *args: Any) -> Any:
        calls.append(rel)
        if len(calls) == 2:
            (root / rel).unlink()
        return real(root, rel, *args)

    with monkeypatch.context() as m:
        m.setattr(lake, "write_expired", lost)
        fails(dsn, fake, tmp_path, account, "LAKE_MISMATCH", expiry_from=E3)
    assert (files(tmp_path), rows_catalogued(dsn), recorded(dsn)) == ({}, 25 * 6 * 3, 25)


def test_damage_in_a_column_the_plan_does_not_read_is_a_mismatch(
    dsn: str, fake: FakeExpired, tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21000")
    path = files(tmp_path)[path_of(E3)]
    good = path.read_bytes()

    def damaged(at: int) -> bool:
        """Overwrites a few bytes, and says if that made `oi` unreadable."""
        raw = good[:at] + b"\xff" * 60 + good[at + 60 :]
        path.write_bytes(raw)
        try:
            pl.read_parquet(path, columns=["oi"])
        except pl.exceptions.PolarsError:
            return True
        return False

    # Backwards from the footer: `oi` is the last column, so its data is hit before any other's.
    footer = len(good) - 8 - int.from_bytes(good[-8:-4], "little")
    assert any(damaged(at) for at in range(footer - 200, 0, -60))
    raw = path.read_bytes()
    assert lake.stored_expired(tmp_path / "lake", Path(path_of(E3))).row_count == 2 * 6 * 3
    row = fails(dsn, fake, tmp_path, account, "LAKE_MISMATCH", expiry_from=E3)
    assert "options_expired/" not in row["error"]
    assert any(path_of(E3) in m for m in caplog.messages)
    assert (path.read_bytes(), recorded(dsn)) == (raw, 2)


def test_a_panic_in_the_reader_is_a_mismatch(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """Polars' PanicException is not an Exception, so nothing else would catch it."""
    rel = Path(path_of(E3))
    (tmp_path / rel).parent.mkdir(parents=True)
    (tmp_path / rel).write_bytes(b"")

    def panic(*_: Any, **__: Any) -> pl.DataFrame:
        raise pl.exceptions.PanicException("index out of bounds")

    monkeypatch.setattr(pl, "read_parquet", panic)
    with pytest.raises(lake.LakeMismatch):
        lake.stored_expired(tmp_path, rel)


def test_a_file_lost_before_the_last_record_ends_the_job(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    """During the check request, when there is nothing left to write but coverage."""
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21000")
    fake.untraded = {r["instrument_key"] for r in fake.chains[E3][2:]}
    fake.requests.clear()
    path = files(tmp_path)[path_of(E3)]
    fake.on_request = lambda: path.unlink() if len(fake.candles) == 58 + 1 else None
    fails(dsn, fake, tmp_path, account, "LAKE_MISMATCH", expiry_from=E3)
    assert recorded(dsn) == 2


def test_a_file_a_crash_left_and_lost_while_the_job_runs_ends_it(
    dsn: str, fake: FakeExpired, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """The catalogue never knew it, but this run has counted on what it held."""
    account = seed(dsn)
    crash_after_file(monkeypatch, dsn, fake, tmp_path, account, 1, expiry_from=E3)
    path = files(tmp_path)[path_of(E3)]
    fake.requests.clear()
    fake.on_request = lambda: path.unlink() if len(fake.candles) == 10 else None
    fails(dsn, fake, tmp_path, account, "LAKE_MISMATCH", expiry_from=E3)
    assert (count(dsn, "dataset"), recorded(dsn), files(tmp_path)) == (0, 0, {})


def test_coverage_without_a_dataset_row_is_refused(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21000")
    api._set(dsn, "DELETE FROM dataset")
    refused(dsn, fake, tmp_path, account, expiry_from=E3, strike_min="22000")  # none of its own is recorded
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3, interval="day", strike_max="21000")
    assert row["status"] == "done"  # another file


@pytest.mark.parametrize(
    "change",
    [{"contract_id": 999}, {"strike": 1}, {"option_type": "CE"}],
)
def test_a_stored_contract_the_database_does_not_know_is_refused(
    dsn: str, fake: FakeExpired, tmp_path: Path, change: dict[str, Any]
) -> None:
    """The bad contract isn't one the job asks for."""
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21000")
    path = files(tmp_path)[path_of(E3)]
    bad = q(dsn, "SELECT id FROM expired_contract WHERE strike = 21000 AND option_type = 'PE'")[0]["id"]
    ((column, value),) = change.items()
    stored = pl.read_parquet(path)
    changed = pl.when(pl.col("contract_id") == bad).then(pl.lit(value)).otherwise(pl.col(column))
    stored.with_columns(changed.cast(stored.schema[column]).alias(column)).write_parquet(path)
    refused(dsn, fake, tmp_path, account, expiry_from=E3, strike_min="22000")


# ───────────── stored rows


def test_a_stored_row_wins_over_a_changed_reply(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_from=E3)
    before = {rel: f.read_bytes() for rel, f in files(tmp_path).items()}
    api._set(dsn, "DELETE FROM expired_coverage")
    fake.price = 100.5
    report, _ = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert (len(fake.candles), report["new_bars"]) == (120, 0)
    assert {rel: f.read_bytes() for rel, f in files(tmp_path).items()} == before


def test_stored_rows_stay_when_their_file_gains_new_ones(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    account, late = seed(dsn), date(2024, 2, 13)
    fake.no_bars_on = {late}  # a gap, so the next run asks for everything again
    run(dsn, fake, tmp_path, account, expiry_from=E3)
    fake.no_bars_on, fake.price = set(), 100.5
    report, _ = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert report["new_bars"] == 60 * 3
    day = pl.col("ts").dt.convert_time_zone("Asia/Kolkata").dt.date()
    opens = bars(tmp_path).group_by((day == late).alias("late")).agg(pl.col("open").unique()).sort("late")
    assert opens.rows() == [(False, [1_000_500]), (True, [1_005_000])]


def test_a_wider_window_fetches_only_the_days_not_recorded(
    dsn: str, fake: FakeExpired, tmp_path: Path
) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21000")
    run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21000", days_before_expiry=20)
    assert [r.split("/")[-2:] for r in fake.candles[2:]] == [
        ["2024-01-31", "2024-01-26"],
        ["2024-02-07", "2024-02-01"],
    ] * 2
    assert bars(tmp_path).height == 2 * 15 * 3


# ───────────── the gap rule


def test_an_untraded_strike_is_not_a_gap(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    account = seed(dsn)
    fake.untraded = {r["instrument_key"] for r in fake.chains[E3][:7]}
    report, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert (row["status"], report["contracts_without_bars"], row["done"]) == ("done", 7, 60)
    seen = len(fake.candles)
    report, _ = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert (len(fake.candles), report["contracts_without_bars"]) == (seen, 7)  # still counted
    assert recorded(dsn) == 60


HOLE = date(2024, 2, 13)  # a Tuesday, in E3's window only


def test_a_day_without_bars_across_an_expiry_is_a_gap(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    account = seed(dsn)
    fake.no_bars_on = {HOLE}
    report, row = run(dsn, fake, tmp_path, account, expiry_from=E2)
    assert (row["status"], row["done"], row["total"]) == ("failed", 60, 120)
    assert row["error"] == "DOWNLOAD_INCOMPLETE: 60 contract(s) had rejected rows or gaps, run again"
    assert (report["chunks_incomplete"], report["days_without_bars"], row["days_without_bars"]) == (60, 1, 1)
    assert asyncio.run(base._audit_actions(dsn))[-1]["days_without_bars"] == 1
    # Every other day is recorded, for every contract.
    assert contracts_covering(dsn, HOLE) == 0
    assert len(covered(dsn)) == 120 * 6 - 60
    assert bars(tmp_path).height == 60 * 6 * 3 + 60 * 5 * 3
    catalogue_matches(dsn, tmp_path)

    fake.no_bars_on = set()
    fake.requests.clear()
    report, row = run(dsn, fake, tmp_path, account, expiry_from=E2)
    assert (row["status"], row["done"], row["total"]) == ("done", 120, 120)
    assert report["new_bars"] == 60 * 3
    assert {tuple(r.split("/")[-2:]) for r in fake.candles} == {("2024-02-13", "2024-02-13")}
    assert len(fake.candles) == 60


def test_a_gap_is_never_recorded_not_even_by_a_run_cut_short(
    dsn: str, fake: FakeExpired, tmp_path: Path
) -> None:
    account = seed(dsn)
    fake.no_bars_on = {HOLE}
    fake.on_request = lambda: (
        api._set(dsn, "UPDATE download_job SET status = 'cancelled'") if len(fake.candles) == 55 else None
    )
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert (row["status"], row["done"]) == ("cancelled", 0)
    assert (contracts_covering(dsn, HOLE), contracts_covering(dsn, date(2024, 2, 14))) == (0, 55)
    catalogue_matches(dsn, tmp_path)


def test_a_day_proven_by_a_later_batch_is_recorded_for_the_earlier_ones(
    dsn: str, fake: FakeExpired, tmp_path: Path
) -> None:
    account = seed(dsn)
    fake.no_bars_before = HOLE + timedelta(days=1)
    fake.first_days = {contract(E3, 21000, "PE")["instrument_key"]: date(2024, 2, 1)}  # the last one fetched
    report, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert (row["status"], report["days_without_bars"], report["days_before_first_bar"]) == ("done", 0, 0)
    assert len(covered(dsn)) == 60 * 6


def test_a_later_wider_job_fills_what_a_small_one_left_open(
    dsn: str, fake: FakeExpired, tmp_path: Path
) -> None:
    account = seed(dsn)
    fake.no_bars_on = {HOLE}
    report, row = run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21150")  # 8 contracts
    assert (row["status"], report["days_without_bars"], contracts_covering(dsn, HOLE)) == ("done", 1, 0)
    fake.no_bars_on = set()
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert (row["status"], row["done"], row["total"]) == ("done", 60, 60)
    assert bars(tmp_path).height == 60 * 6 * 3


def test_leading_days_left_open_are_filled_by_a_wider_window(
    dsn: str, fake: FakeExpired, tmp_path: Path
) -> None:
    account = seed(dsn)
    fake.no_bars_on = {date(2024, 2, 1), date(2024, 2, 2)}
    over = {"expiry_from": E2, "expiry_to": E2}
    report, row = run(dsn, fake, tmp_path, account, **over)
    assert (row["status"], report["days_before_first_bar"]) == ("done", 2)
    fake.no_bars_on = set()
    report, row = run(dsn, fake, tmp_path, account, **over, days_before_expiry=14)
    assert (row["status"], report["days_before_first_bar"], report["days_without_bars"]) == ("done", 0, 0)
    assert bars(tmp_path).height == 60 * 11 * 3
    seen = len(fake.candles)
    run(dsn, fake, tmp_path, account, **over, days_before_expiry=14)
    assert len(fake.candles) == seen


SATURDAY = date(2024, 2, 10)  # in E3's window


def saturday_session(dsn: str, fake: FakeExpired) -> None:
    fake.weekend_sessions = {SATURDAY}
    api._set(
        dsn,
        """INSERT INTO exchange_holiday (exchange, day, special_session)
           VALUES ('NSE', '2024-02-10', '[{"open": "09:15", "close": "15:30"}]')""",
    )


def test_a_day_that_becomes_a_session_is_asked_of_every_contract(
    dsn: str, fake: FakeExpired, tmp_path: Path
) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert {d.weekday() for _, d in covered(dsn)} <= {0, 1, 2, 3, 4}
    saturday_session(dsn, fake)
    fake.weekend_sessions = set()
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert (row["status"], row["days_without_bars"]) == ("failed", 1)
    fake.weekend_sessions = {SATURDAY}
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21150")  # proves the day
    assert row["status"] == "done"
    fake.requests.clear()
    report, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert (row["status"], report["new_bars"], len(fake.candles)) == ("done", 52 * 3, 52)
    assert bars(tmp_path).height == 60 * 7 * 3


def test_a_run_cut_short_after_a_day_became_a_session_leaves_no_contract_out(
    dsn: str, fake: FakeExpired, tmp_path: Path
) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_from=E3)
    saturday_session(dsn, fake)
    fake.requests.clear()
    fake.expire_after = 2 + 30
    fails(dsn, fake, tmp_path, account, "BROKER_TOKEN_EXPIRED", expiry_from=E3)
    fake.expire_after = None
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert (row["status"], bars(tmp_path).height) == ("done", 60 * 7 * 3)


def test_bars_on_a_day_the_calendar_has_closed_are_kept_but_prove_nothing(
    dsn: str, fake: FakeExpired, tmp_path: Path
) -> None:
    account = seed(dsn)
    fake.weekend_sessions = {SATURDAY}
    fake.corrupt_row = [
        "2024-02-10T18:15:00+05:30",
        100,
        101,
        99,
        100,
        1,
        0,
    ]  # and one with an evening candle
    fake.untraded = fake.corrupt_keys = {contract(E3, 21000)["instrument_key"]}
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21150")
    assert (row["status"], bars(tmp_path).height) == ("done", 7 * 7 * 3)
    assert contracts_covering(dsn, SATURDAY) == 0
    saturday_session(dsn, fake)
    fake.requests.clear()
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert (row["status"], len(fake.candles)) == ("done", 60)
    assert contracts_covering(dsn, SATURDAY) == 60

    # An expiry whose only bar is on a closed day has no proven bar.
    fake.weekend_sessions = {date(2024, 2, 3)}
    fake.no_bars_on = {date(2024, 2, d) for d in range(1, 9)} - fake.weekend_sessions
    over = {"expiry_from": E2, "expiry_to": E2, "strike_max": "21000"}
    report, row = run(dsn, fake, tmp_path, account, **over)
    assert (row["status"], report["new_bars"]) == ("failed", 2 * 3)
    assert (report["days_without_bars"], report["days_before_first_bar"]) == (6, 0)


def test_a_closed_day_alone_is_never_asked_for(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_from=E3, days_before_expiry=3)  # from Monday
    fake.requests.clear()
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3, days_before_expiry=5)  # from Saturday
    assert (row["status"], row["done"], len(fake.candles)) == ("done", 60, 0)


def test_an_expiry_on_a_day_the_calendar_has_closed_is_not_a_success(
    dsn: str, fake: FakeExpired, tmp_path: Path
) -> None:
    """The window has no trading day, so there is nothing to ask for, and no proven bar either."""
    account = seed(dsn)
    api._set(dsn, "INSERT INTO exchange_holiday (exchange, day) VALUES ('NSE', '2024-02-15')")
    over = {"expiry_from": E2, "days_before_expiry": 0, "strike_max": "21000"}
    report, row = run(dsn, fake, tmp_path, account, **over)
    assert (row["status"], row["done"], row["total"], len(fake.candles)) == ("failed", 2, 4, 2)
    assert report["chunks_incomplete"] == 2
    api._set(dsn, "DELETE FROM exchange_holiday WHERE day = '2024-02-15'")
    _, row = run(dsn, fake, tmp_path, account, **over)
    assert (row["status"], row["done"]) == ("done", 4)


# ───────────── empty replies on a resumed job


SMALL = {"expiry_from": E3, "strike_max": "21150"}  # 8 contracts
NEVER = date(2030, 1, 1)


def test_empty_replies_are_not_believed_while_stored_bars_come_back_empty_too(
    dsn: str, fake: FakeExpired, tmp_path: Path
) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, **SMALL)
    before = covered(dsn)
    fake.requests.clear()
    fake.no_bars_before = NEVER
    report, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert len(fake.candles) == 52 + 1
    assert (row["status"], row["done"], row["total"], report["chunks_incomplete"]) == ("failed", 8, 60, 52)
    assert row["error"].startswith("DOWNLOAD_INCOMPLETE")
    assert sorted(covered(dsn)) == sorted(before)

    fake.requests.clear()
    fake.no_bars_before = None
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert (row["status"], len(fake.candles), bars(tmp_path).height) == ("done", 52, 60 * 6 * 3)


@pytest.mark.parametrize("interval", ["1minute", "day"])
def test_one_request_confirms_the_empty_replies_of_any_number_of_contracts(
    dsn: str, fake: FakeExpired, tmp_path: Path, interval: str
) -> None:
    account = seed(dsn)
    over = {"expiry_from": E1, "expiry_to": E1, "interval": interval}  # a window in two months
    run(dsn, fake, tmp_path, account, **over, strike_max="21150")
    fake.untraded = {r["instrument_key"] for r in fake.chains[E1][8:]}
    # A bad row in the check's reply says nothing about the contracts this run downloads.
    fake.corrupt_row, fake.corrupt_keys = (
        ["garbage"],
        {r["instrument_key"] for r in fake.chains[E1][:8]},
    )
    fake.requests.clear()
    report, row = run(dsn, fake, tmp_path, account, **over)
    assert len(fake.candles) == 52 * (2 if interval == "1minute" else 1) + 1
    if interval == "1minute":  # one calendar month per request, the check included
        assert all(to[:7] == frm[:7] for to, frm in (r.split("/")[-2:] for r in fake.candles))
    assert (row["status"], row["done"], report["contracts_without_bars"]) == ("done", 60, 52)
    assert (report["new_bars"], set(report["dropped"].values())) == (0, {0})
    fake.requests.clear()
    run(dsn, fake, tmp_path, account, **over)
    assert len(fake.candles) == 0


def test_a_small_job_checks_its_empty_replies_too(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21000")
    fake.no_bars_before = NEVER
    over = {"expiry_from": E3, "strike_min": "21050", "strike_max": "21050"}
    report, row = run(dsn, fake, tmp_path, account, **over)
    assert (row["status"], report["chunks_incomplete"], recorded(dsn)) == ("failed", 2, 2)


def test_a_day_only_stored_bars_prove_is_checked_even_if_other_days_came_back(
    dsn: str, fake: FakeExpired, tmp_path: Path
) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, **SMALL)
    fake.no_bars_on = {HOLE}
    report, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert (row["status"], row["done"], report["days_without_bars"]) == ("failed", 8, 0)
    assert (contracts_covering(dsn, HOLE), contracts_covering(dsn, date(2024, 2, 14))) == (8, 60)
    fake.no_bars_on = set()
    fake.requests.clear()
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert {tuple(r.split("/")[-2:]) for r in fake.candles} == {("2024-02-13", "2024-02-13")}
    assert (row["status"], len(fake.candles), bars(tmp_path).height) == ("done", 52, 60 * 6 * 3)


def test_the_check_fails_if_any_stored_day_is_gone(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, **SMALL)
    fake.untraded = {r["instrument_key"] for r in fake.chains[E3][8:]}
    fake.no_bars_on = {HOLE}
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert (row["status"], recorded(dsn)) == ("failed", 8)


def test_the_check_asks_for_the_contract_with_the_most_stored_days(
    dsn: str, fake: FakeExpired, tmp_path: Path
) -> None:
    account = seed(dsn)
    few, most = (contract(E3, 21000, t)["instrument_key"] for t in ("CE", "PE"))
    days = [date(2024, 2, d) for d in (8, 9, 12, 13, 14, 15)]
    fake.only_on = {d: {most} for d in days if d != date(2024, 2, 14)}
    run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21000")
    ids = {r["broker_key"]: r["id"] for r in q(dsn, "SELECT id, broker_key FROM expired_contract")}
    assert ids[few] < ids[most]
    assert bars(tmp_path).group_by("contract_id").len().sort("contract_id").rows() == [
        (ids[few], 3),
        (ids[most], 18),
    ]
    fake.untraded = {r["instrument_key"] for r in fake.chains[E3][2:]}
    fake.no_bars_on = {HOLE}  # which only `most` holds
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert row["status"] == "failed"
    assert row["error"].startswith("DOWNLOAD_INCOMPLETE")
    assert recorded(dsn) == 2


def test_stored_bars_count_for_the_gap_rule(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21000")
    # Only the two stored contracts traded on that day: it was a trading day like any other.
    fake.only_on = {HOLE: {contract(E3, 21000, t)["instrument_key"] for t in ("CE", "PE")}}
    fake.requests.clear()
    report, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert (row["status"], row["done"], report["days_without_bars"]) == ("done", 60, 0)
    assert (len(fake.candles), contracts_covering(dsn, HOLE)) == (58 + 1, 60)


def test_a_contract_that_returned_nothing_is_recorded_whole_or_not_at_all(
    dsn: str, fake: FakeExpired, tmp_path: Path
) -> None:
    """One contract still answers, from the 14th on. That proves the 14th, but a broker that has lost stored
    bars isn't believed about the empty contracts on that day either."""
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, **SMALL)
    fake.no_bars_before = NEVER
    fake.first_days = {contract(E3, 21750, "CE")["instrument_key"]: date(2024, 2, 14)}  # in the first batch
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert (row["status"], row["done"]) == ("failed", 8)
    assert contracts_covering(dsn, date(2024, 2, 14)) == 8 + 1
    fake.no_bars_before, fake.first_days = None, {}
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert (row["status"], bars(tmp_path).height) == ("done", 60 * 6 * 3)


@pytest.mark.parametrize("stop", ["cancel", "token"])
def test_a_run_cut_short_before_the_check_does_not_record_empty_replies(
    dsn: str, fake: FakeExpired, tmp_path: Path, stop: str
) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, **SMALL)
    fake.no_bars_before = NEVER
    fake.requests.clear()
    if stop == "token":  # on the check itself
        fake.expire_after = 2 + 52
        fails(dsn, fake, tmp_path, account, "BROKER_TOKEN_EXPIRED", expiry_from=E3)
    else:
        cancel = "UPDATE download_job SET status = 'cancelled'"
        fake.on_request = lambda: api._set(dsn, cancel) if len(fake.candles) == 40 else None
        run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert recorded(dsn) == 8
    fake.no_bars_before = fake.expire_after = fake.on_request = None
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert (row["status"], bars(tmp_path).height) == ("done", 60 * 6 * 3)


# ───────────── how many contracts it takes to show a gap


@pytest.mark.parametrize(
    ("strike_max", "contracts", "status"),
    [("21150", 8, "done"), ("21200", 9, "done"), ("21200", 10, "failed")],
)
def test_too_few_contracts_cannot_show_a_gap(
    dsn: str, fake: FakeExpired, tmp_path: Path, strike_max: str, contracts: int, status: str
) -> None:
    account = seed(dsn)
    if contracts == 9:
        fake.chains[E3].remove(contract(E3, 21200, "PE"))
    fake.no_bars_on = {date(2024, 2, 13)}
    report, row = run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max=strike_max)
    assert (report["contracts"], row["status"], report["days_without_bars"]) == (contracts, status, 1)
    assert contracts_covering(dsn, date(2024, 2, 13)) == 0


def test_contracts_fetched_before_count_towards_the_gap_rule(
    dsn: str, fake: FakeExpired, tmp_path: Path
) -> None:
    account = seed(dsn)
    fake.no_bars_on = {date(2024, 2, 13)}
    run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21150")  # 8: done
    report, row = run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21200")  # 2 more: 10 in all
    assert (row["status"], report["chunks_incomplete"]) == ("failed", 10)


# Listed on Thursday 1 February; a 14-day window for E2 starts on Thursday 25 January, five trading days earlier.
LISTED, BEFORE_LISTING = date(2024, 2, 1), {"expiry_from": E2, "expiry_to": E2, "days_before_expiry": 14}


def test_days_before_the_first_bar_are_counted_not_a_gap(
    dsn: str, fake: FakeExpired, tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    account = seed(dsn)
    fake.no_bars_before = LISTED
    report, row = run(dsn, fake, tmp_path, account, **BEFORE_LISTING)
    assert (row["status"], row["done"], row["total"]) == ("done", 60, 60)
    assert (report["days_without_bars"], report["days_before_first_bar"]) == (0, 5)
    assert row["days_before_first_bar"] == 5
    assert asyncio.run(base._audit_actions(dsn))[-1]["days_before_first_bar"] == 5
    assert [m for m in caplog.messages if "first bar is on 2024-02-01" in m and E2 in m] != []
    assert sum("first bar" in m for m in caplog.messages) == 1
    leading = [date(2024, 1, d) for d in (25, 26, 29, 30, 31)]
    assert sum(contracts_covering(dsn, d) for d in leading) == 0
    assert contracts_covering(dsn, LISTED) == 60

    seen = len(fake.candles)
    report, row = run(dsn, fake, tmp_path, account, **BEFORE_LISTING)
    assert (row["status"], len(fake.candles) - seen, report["new_bars"]) == ("done", 60, 0)  # asked again
    assert {tuple(r.split("/")[-2:]) for r in fake.candles[seen:]} == {("2024-01-31", "2024-01-25")}
    assert row["days_before_first_bar"] == 5


def test_a_hole_after_the_first_bar_is_still_a_gap(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    account = seed(dsn)
    fake.no_bars_before, fake.no_bars_on = LISTED, {date(2024, 2, 6)}
    report, row = run(dsn, fake, tmp_path, account, **BEFORE_LISTING)
    assert (row["status"], row["done"]) == ("failed", 0)
    assert (report["days_without_bars"], report["days_before_first_bar"]) == (1, 5)
    assert row["days_before_first_bar"] == 5


def test_the_first_bar_may_come_from_the_last_contract(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    account = seed(dsn)
    last = contract(E2, 21000, "PE")["instrument_key"]  # furthest from the middle strike
    fake.no_bars_before = LISTED
    fake.first_days = {last: date(2024, 1, 29)}
    fake.no_bars_on = {date(2024, 1, 30)}  # so this is a hole, which only the last contract shows
    report, row = run(dsn, fake, tmp_path, account, **BEFORE_LISTING)
    assert "2100000PE" in fake.candles[-1]
    assert (row["status"], row["done"]) == ("failed", 0)
    assert (report["days_without_bars"], report["days_before_first_bar"]) == (1, 2)

    fake.no_bars_on = set()
    report, row = run(dsn, fake, tmp_path, account, **BEFORE_LISTING)
    assert (row["status"], report["days_before_first_bar"]) == ("done", 2)


@pytest.mark.parametrize(("over", "contracts"), [({}, 60), ({"strike_max": "21150"}, 8)])
def test_an_expiry_without_a_single_bar_is_never_excused(
    dsn: str, fake: FakeExpired, tmp_path: Path, over: dict[str, Any], contracts: int
) -> None:
    account = seed(dsn)
    fake.no_bars_before = date(2030, 1, 1)
    report, row = run(dsn, fake, tmp_path, account, **BEFORE_LISTING, **over)
    assert (row["status"], report["chunks_incomplete"]) == ("failed", contracts)
    assert (report["days_without_bars"], report["days_before_first_bar"]) == (11, 0)
    assert covered(dsn) == []
    fake.no_bars_before = None
    _, row = run(dsn, fake, tmp_path, account, **BEFORE_LISTING, **over)
    assert (row["status"], row["done"]) == ("done", contracts)
    assert bars(tmp_path).height == contracts * 11 * 3


def test_kill_9_while_leading_days_are_unresolved_does_not_record_them(
    dsn: str, fake: FakeExpired, server: api.Server
) -> None:
    account = seed(dsn)
    fake.no_bars_before = LISTED
    job = server.http.post(JOBS, json=body(account, **BEFORE_LISTING)).json()["job_id"]
    assert server.start(job).status_code == 202
    api.wait_for(lambda: count(dsn, "dataset") == 1)  # a batch is stored
    os.kill(server.child_pid(), signal.SIGKILL)
    row = api._ended(dsn, job)
    assert row["error"].startswith("DOWNLOAD_INTERRUPTED")
    assert len(set(fake.candles)) < 120  # two months, 60 contracts: not all fetched
    assert row["done"] == 0
    assert {contracts_covering(dsn, date(2024, 1, d)) for d in (25, 31)} == {0}

    assert server.http.post(JOBS, json=body(account, **BEFORE_LISTING)).json()["job_id"] == job
    assert server.start(job).status_code == 202
    row = api._ended(dsn, job)
    assert (row["status"], row["done"], row["total"], row["days_before_first_bar"]) == ("done", 60, 60, 5)
    assert bars(server.log_path.parent).height == 60 * 6 * 3
    catalogue_matches(dsn, server.log_path.parent)


def test_a_holiday_in_the_window_is_not_a_gap(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    account = seed(dsn)
    api._set(dsn, "INSERT INTO exchange_holiday (exchange, day) VALUES ('NSE', '2024-02-13')")
    fake.no_bars_on = {date(2024, 2, 13)}
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert row["status"] == "done"


@pytest.mark.parametrize(
    "bad",
    [
        ["garbage"],
        ["2024-02-13T09:15:00+05:30", 100, 90, 110, 100, 1, 0],
        ["2024-02-20T10:00:00+05:30", 100, 101, 99, 100, 1, 0],  # after the window
        ["2024-02-07T10:00:00+05:30", 100, 101, 99, 100, 1, 0],  # before it
        ["2024-02-13T10:00:00+05:30", 100, 101, 99, 100, 2**63, 0],
        ["2024-02-13T10:00:00+05:30", 100, 101, 99, 100, 1, 10**400],
        ["2024-02-13T10:00:00+05:30", 100, 10**15, 99, 100, 1, 0],  # int64 in rupees, not in price units
        {"ts": "2024-02-13T10:00:00+05:30"},
        "2024-02-13T10:00:00+05:30",
        7,
        None,
    ],
)
def test_rejected_rows_block_only_their_contract(
    dsn: str, fake: FakeExpired, tmp_path: Path, bad: Any
) -> None:
    account = seed(dsn)
    fake.corrupt_row = bad
    fake.corrupt_keys = {fake.chains[E3][5]["instrument_key"]}
    report, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert (row["status"], row["done"], report["chunks_incomplete"]) == ("failed", 59, 1)
    assert report["dropped"]["malformed"] + report["dropped"]["bad_ohlc"] == 1
    assert bars(tmp_path)["ts"].max() < datetime(2024, 2, 16, tzinfo=UTC)
    assert bars(tmp_path)["ts"].min() > datetime(2024, 2, 8, tzinfo=UTC)
    fake.corrupt_keys = set()
    fake.requests.clear()
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert (row["status"], len(fake.candles)) == ("done", 1)


@pytest.mark.parametrize(
    "huge", [2**63, -(2**63), Decimal("1e999999999"), Decimal("Infinity"), Decimal("NaN")]
)
@pytest.mark.parametrize("field", [1, 2, 3, 4, 5, 6])
def test_a_number_beyond_int64_is_malformed(huge: int | Decimal, field: int) -> None:
    good: list[Any] = ["2024-02-13T10:00:00+05:30", 100, 101, 99, 100, 1, 0]
    dropped = Dropped()
    out = normalise([[*good[:field], huge, *good[field + 1 :]], good], "1minute", {}, dropped)
    assert (out.height, dropped) == (1, Dropped(malformed=1))


def test_a_price_is_measured_before_it_is_converted(monkeypatch: pytest.MonkeyPatch) -> None:
    """1e900000 fits a Decimal, and takes seconds to become an int."""
    converted: list[Any] = []

    def spy(v: Any) -> int:
        converted.append(v)
        return lake.to_price_units(v) if abs(v) < 2**63 else 0

    monkeypatch.setattr(candles, "to_price_units", spy)
    dropped = Dropped()
    normalise(
        [["2024-02-13T10:00:00+05:30", Decimal("1e900000"), 101, 99, 100, 1, 0]], "1minute", {}, dropped
    )
    assert (converted, dropped) == ([], Dropped(malformed=1))


def test_the_largest_volume_is_stored() -> None:
    row = ["2024-02-13T10:00:00+05:30", 100, 101, 99, 100, 2**63 - 1, Decimal("5.0")]
    assert normalise([row], "1minute", {}, Dropped())["volume"].to_list() == [2**63 - 1]


def test_a_contract_with_only_a_closing_candle_does_not_block_the_job(
    dsn: str, fake: FakeExpired, tmp_path: Path
) -> None:
    account, key = seed(dsn), fake.chains[E3][5]["instrument_key"]
    fake.corrupt_row = ["2024-02-13T15:30:00+05:30", 100, 101, 99, 100, 1, 0]
    fake.corrupt_keys = fake.untraded = {key}
    report, row = run(dsn, fake, tmp_path, account, expiry_from=E3)
    assert (row["status"], row["done"], report["contracts_without_bars"]) == ("done", 60, 1)
    assert (report["days_only_outside_session"], report["days_without_bars"]) == ([], 0)


@pytest.mark.parametrize("over", [{}, {"strike_max": "21000"}])
@pytest.mark.parametrize(("day", "clock"), [("2024-02-10", "18:15"), ("2024-02-13", "18:15")])
def test_a_session_missing_from_the_calendar_ends_the_job_incomplete(
    dsn: str, fake: FakeExpired, tmp_path: Path, over: dict[str, Any], day: str, clock: str
) -> None:
    """A Saturday, and a weekday whose only candles are in the evening."""
    account = seed(dsn)
    fake.corrupt_row = [f"{day}T{clock}:00+05:30", 100, 101, 99, 100, 1, 0]
    fake.corrupt_keys = {r["instrument_key"] for r in fake.chains[E3]}
    fake.no_bars_on = {date.fromisoformat(day)}
    report, row = run(dsn, fake, tmp_path, account, expiry_from=E3, **over)
    assert row["status"] == "failed"
    assert f"candles only outside the session on {day}" in row["error"]
    assert (report["days_only_outside_session"], report["days_without_bars"]) == ([day], 1)
    assert contracts_covering(dsn, date.fromisoformat(day)) == 0
    assert row["done"] + report["chunks_incomplete"] == row["total"]
    fake.requests.clear()
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3, **over)
    if day == "2024-02-10":  # closed as far as the calendar knows: never asked for on its own
        assert (row["status"], len(fake.candles)) == ("done", 0)
    else:
        assert (row["status"], len(fake.candles)) == ("failed", row["total"])

    api._set(
        dsn,
        f"""INSERT INTO exchange_holiday (exchange, day, special_session)
            VALUES ('NSE', '{day}', '[{{"open": "18:15", "close": "19:15"}}]')""",
    )
    report, row = run(dsn, fake, tmp_path, account, expiry_from=E3, **over)
    assert (row["status"], report["new_bars"]) == ("done", report["contracts"])


# ───────────── contract lists


def test_a_good_contract_list() -> None:
    e = date.fromisoformat(E1)
    rows = [contract(E1, Decimal("21000.05")), contract(E1, 21000, "PE")]
    out = expired.check_contracts(rows, NIFTY, e)
    assert [(c.strike, c.option_type) for c in out] == [(Decimal("21000.05"), "CE"), (Decimal(21000), "PE")]
    rows[0]["lot_size"] = Decimal("50.0")
    lot = expired.check_contracts(rows, NIFTY, e)[0].lot_size
    assert (lot, type(lot)) == (50, int)


@pytest.mark.parametrize(
    "over",
    [
        {"tick_size": float("nan")},
        {"tick_size": float("inf")},
        {"note": "a\x00b"},
        {"note": {"deep": ["\x00"]}},
        {"note\x00": 1},
        {"note": "\ud800"},
    ],
)
def test_a_value_postgres_cannot_hold_is_the_brokers_fault(over: dict[str, Any]) -> None:
    with pytest.raises(upstox_history.BrokerRejected, match="can't be stored at row 2"):
        expired.check_contracts(
            [contract(E1, 21000), contract(E1, 21050) | over], NIFTY, date.fromisoformat(E1)
        )


@pytest.mark.parametrize(
    ("field", "value"),
    [
        ("instrument_key", None),
        ("instrument_key", ""),
        ("instrument_key", 5),
        ("trading_symbol", None),
        ("expiry", E2),
        ("expiry", None),
        ("underlying_key", "NSE_INDEX|Nifty Bank"),
        ("instrument_type", "FUT"),
        ("instrument_type", ["CE"]),
        ("strike_price", 0),
        ("strike_price", -5),
        ("strike_price", "21000"),
        ("strike_price", True),
        ("strike_price", None),
        ("strike_price", float("nan")),
        ("strike_price", Decimal("0.00001")),
        ("strike_price", 10**14),
        ("lot_size", 0),
        ("lot_size", True),
        ("lot_size", Decimal("50.5")),
        ("lot_size", "50"),
        ("lot_size", 2**31),
        ("weekly", None),
        ("weekly", 1),
        ("underlying_symbol", "../../etc"),
        ("underlying_symbol", ".."),
        ("underlying_symbol", "NIFTY\n"),
        ("underlying_symbol", "nifty"),
        ("underlying_symbol", ""),
        ("underlying_symbol", "N" * 33),
        ("underlying_symbol", None),
    ],
)
def test_one_bad_row_refuses_the_whole_list(field: str, value: Any) -> None:
    rows = [contract(E1, 21000), {**contract(E1, 21050), field: value}]
    with pytest.raises(upstox_history.BrokerRejected, match=f"bad {field} at row 2"):
        expired.check_contracts(rows, NIFTY, date.fromisoformat(E1))


@pytest.mark.parametrize(
    "rows",
    [
        [],
        ["x"],
        [contract(E1, 21000), contract(E1, 21000, instrument_key="other")],  # the same strike and type
        [
            contract(E1, 21000),
            contract(E1, 21000, "PE", instrument_key=contract(E1, 21000)["instrument_key"]),
        ],
    ],
)
def test_an_empty_unreadable_or_repeating_list_is_refused(rows: list[Any]) -> None:
    with pytest.raises(upstox_history.BrokerRejected):
        expired.check_contracts(rows, NIFTY, date.fromisoformat(E1))


@pytest.mark.parametrize(
    "over", [{"strike_price": -1}, {"underlying_symbol": "../../x"}, {"underlying_symbol": "BANKNIFTY"}]
)
def test_a_bad_row_in_any_list_stores_nothing(
    dsn: str, fake: FakeExpired, tmp_path: Path, over: dict[str, Any]
) -> None:
    account = seed(dsn)
    fake.chains[E3][4] |= over
    row = fails(dsn, fake, tmp_path, account, "BROKER_REJECTED")
    assert (row["total"], count(dsn, "expired_contract"), len(fake.candles)) == (0, 0, 0)
    assert not (tmp_path / "lake").exists()


@pytest.mark.parametrize(
    "over",
    [
        {"lot_size": 75},
        {"strike_price": 99999},
        {"instrument_type": "PE", "strike_price": 99999},
        {"underlying_symbol": "NIFTY2"},
        {"instrument_key": "NSE_FO|other"},
    ],
)
def test_a_stored_contract_that_changed_fails_the_job(
    dsn: str, fake: FakeExpired, tmp_path: Path, over: dict[str, Any]
) -> None:
    account = seed(dsn)
    fake.chains = {E3: [contract(E3, 21000)]}
    run(dsn, fake, tmp_path, account, expiry_from=E3)
    before = [tuple(r) for r in q(dsn, "SELECT * FROM expired_contract")]
    fake.chains[E3][0] |= over
    fails(dsn, fake, tmp_path, account, "differs from the one stored before", expiry_from=E3)
    assert [tuple(r) for r in q(dsn, "SELECT * FROM expired_contract")] == before


def test_the_contracts_of_all_expiries_are_stored_together_or_not_at_all(
    dsn: str, fake: FakeExpired, tmp_path: Path
) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21000")
    fake.chains[E3][0]["lot_size"] = 75
    fails(dsn, fake, tmp_path, account, "differs from the one stored before")
    assert [r["expiry"] for r in q(dsn, "SELECT DISTINCT expiry FROM expired_contract")] == [
        date.fromisoformat(E3)
    ]


def test_a_list_that_lost_stored_contracts_fails_the_job(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21000")
    fake.chains[E3] = [*fake.chains[E3][20:40], contract(E3, 30000)]
    fails(dsn, fake, tmp_path, account, "BROKER_REJECTED.*lacks 40 contract", expiry_from=E3)
    assert count(dsn, "expired_contract") == 60


def relist(dsn: str) -> int:
    api._set(dsn, "UPDATE instrument SET valid_to = '2024-03-01' WHERE id = 51")
    new = q(
        dsn,
        """INSERT INTO instrument (exchange, segment, symbol, tradingsymbol, tick_size, upstox_key, valid_from)
           VALUES ('NSE', 'IDX', 'NIFTY 50', 'NIFTY 50', 0.05, $1, '2024-03-02') RETURNING id""",
        NIFTY,
    )
    return int(new[0]["id"])


def test_an_index_listed_again_keeps_its_stored_expiries(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21000")
    new = relist(dsn)
    fake.chains[E3].append(contract(E3, 30000))
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E2, underlying_id=new)
    assert (row["status"], row["done"], len(fake.candles)) == ("done", 121, 121)
    owners = "SELECT DISTINCT expiry, underlying_id FROM expired_contract ORDER BY expiry"
    assert [r["underlying_id"] for r in q(dsn, owners)] == [new, INDEX_ID]
    sets = q(dsn, "SELECT instrument_id FROM dataset ORDER BY path")
    assert [r["instrument_id"] for r in sets] == [new, INDEX_ID]
    over = {"expiry_from": E3, "interval": "day", "strike_max": "21000"}  # a new file for the stored expiry
    run(dsn, fake, tmp_path, account, **over, underlying_id=new)
    daily = q(dsn, "SELECT instrument_id FROM dataset WHERE interval = 'day'")
    assert [r["instrument_id"] for r in daily] == [INDEX_ID]
    catalogue_matches(dsn, tmp_path)


def another_index(dsn: str) -> int:
    """The broker now uses NIFTY's key for another index."""
    q(dsn, "UPDATE instrument SET upstox_key = 'OTHER|X' WHERE id = 51")
    new = q(
        dsn,
        """INSERT INTO instrument (exchange, segment, symbol, tradingsymbol, tick_size, upstox_key, valid_from)
           VALUES ('BSE', 'IDX', 'X', 'X', 0.05, $1, '2020-01-01') RETURNING id""",
        NIFTY,
    )
    return int(new[0]["id"])


@pytest.mark.parametrize("recorded_", [True, False])
def test_two_indices_never_share_a_file(
    dsn: str, fake: FakeExpired, tmp_path: Path, recorded_: bool, monkeypatch: pytest.MonkeyPatch
) -> None:
    account = seed(dsn)
    if recorded_:
        run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21000")
    else:
        crash_after_file(monkeypatch, dsn, fake, tmp_path, account, 1, expiry_from=E3)
    other = another_index(dsn)
    fake.chains[E3] = [contract(E3, s + 7) for s in STRIKES]
    refused(dsn, fake, tmp_path, account, expiry_from=E3, underlying_id=other)


def test_a_broker_key_stored_under_another_index_is_refused(
    dsn: str, fake: FakeExpired, tmp_path: Path
) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_from=E3, strike_max="21000")
    other = another_index(dsn)
    over = {"expiry_from": E3, "underlying_id": other}
    fails(dsn, fake, tmp_path, account, "BROKER_REJECTED.*differs from the one stored before", **over)
    assert count(dsn, "expired_contract") == 60


def test_a_file_whose_ids_mean_other_contracts_is_left_alone(
    dsn: str, fake: FakeExpired, tmp_path: Path
) -> None:
    """A database older than the lake hands the same ids out again."""
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_from=E3)
    for table in ("expired_coverage", "dataset", "expired_contract"):
        api._set(dsn, f"DELETE FROM {table}")
    api._set(dsn, "ALTER SEQUENCE expired_contract_id_seq RESTART")
    fake.chains[E3].reverse()
    refused(dsn, fake, tmp_path, account, expiry_from=E3)


def test_middle_out() -> None:
    def c(strike: int, option_type: str) -> expired.Contract:
        return expired.Contract(1, "k", Decimal(strike), option_type)

    order = expired.middle_out([c(s, t) for t in ("PE", "CE") for s in (100, 200, 300, 400, 500)])
    assert [(int(x.strike), x.option_type) for x in order[:4]] == [
        (300, "CE"),
        (300, "PE"),
        (200, "CE"),
        (200, "PE"),
    ]
    assert len(order) == 10


# ───────────── expiries


def test_no_expiry_in_range_names_the_earliest_listed(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    account = seed(dsn)
    over = {"expiry_from": "2024-01-01", "expiry_to": "2024-01-31"}
    row = fails(dsn, fake, tmp_path, account, "EXPIRIES_NOT_AVAILABLE", **over)
    assert "the earliest it lists is 2024-02-01" in row["error"]
    assert len(fake.requests) == 1


def test_no_expiries_at_all(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    fake.chains = {}
    fails(dsn, fake, tmp_path, seed(dsn), "EXPIRIES_NOT_AVAILABLE")


@pytest.mark.parametrize("asked", [{}, {"expiry_from": E2, "expiry_to": E2}])
def test_a_stored_expiry_missing_from_the_list_is_refused(
    dsn: str, fake: FakeExpired, tmp_path: Path, asked: dict[str, Any]
) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, strike_max="21000")
    new = relist(dsn)  # the stored expiries stay with the index's old id
    del fake.chains[E2]
    fake.requests.clear()
    row = fails(dsn, fake, tmp_path, account, "BROKER_REJECTED", underlying_id=new, **asked)
    assert E2 in row["error"]
    assert E1 not in row["error"]
    assert len(fake.requests) == 1
    over = {"underlying_id": new, "strike_max": "21000"}
    _, row = run(dsn, fake, tmp_path, account, **over, expiry_from=E3)  # E2 isn't in the range
    assert row["status"] == "done"
    del fake.chains[E1]  # nor is it listed any more: too old
    report, row = run(dsn, fake, tmp_path, account, **over)
    assert (row["status"], report["earliest_expiry_listed"]) == ("done", E3)


def test_a_range_older_than_listed_goes_on_and_says_so(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    account = seed(dsn)
    report, row = run(dsn, fake, tmp_path, account, expiry_from="2024-01-01", strike_max="21000")
    assert (row["status"], report["expiries"], report["earliest_expiry_listed"]) == ("done", 3, E1)
    assert row["earliest_expiry_listed"] == E1
    last = asyncio.run(base._audit_actions(dsn))[-1]
    assert (last["action"], last["earliest_expiry_listed"]) == ("data.download.done", E1)


def test_an_expiry_not_before_today_is_never_fetched(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    account = seed(dsn)
    today = datetime(2024, 2, 8, 6, 0, tzinfo=UTC)  # E2, at 11:30 IST
    s = expired.ExpiredSpec.model_validate(spec(expiry_to=None, strike_max="21000"))
    job = asyncio.run(expired.prepare(dsn, s, account=account, username="owner", now=today))
    assert job["to"] == date(2024, 2, 7)
    report = asyncio.run(download.run_job(dsn, job["job_id"], now=today, **in_process(fake, tmp_path)))
    assert report["expiries"] == 1
    assert {r["expiry"] for r in q(dsn, "SELECT expiry FROM expired_contract")} == {date(2024, 2, 1)}


@pytest.mark.parametrize("rows", [["2024-13-01"], [20240201], [None], [E1, "soon"]])
def test_an_unreadable_expiry_is_refused(rows: list[Any]) -> None:
    with pytest.raises(upstox_history.BrokerRejected):
        expired.check_expiries(rows)


# ───────────── the spec and prepare


def test_the_strike_range_is_inclusive_and_must_match_something(
    dsn: str, fake: FakeExpired, tmp_path: Path
) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_from=E3, strike_min="21050", strike_max="21150.0000")
    assert sorted(set(bars(tmp_path)["strike"])) == [210_500_000, 211_000_000, 211_500_000]
    over = {"expiry_from": E3, "strike_min": "21050.0001", "strike_max": "21099.9999"}
    fails(dsn, fake, tmp_path, account, "no contract of these expiries has a strike", **over)
    assert count(dsn, "expired_contract") == 60  # everything listed is known, whatever was asked for


def test_the_same_request_resumes_the_same_job_however_it_is_written(dsn: str) -> None:
    account = seed(dsn)
    a = prepare(dsn, account, strike_min="21000", strike_max="22000.50")
    b = prepare(dsn, account, strike_min="21000.0000", strike_max="22000.5", days_before_expiry=7)
    assert a["job_id"] == b["job_id"]
    stored = json.loads(q(dsn, "SELECT spec FROM download_job")[0]["spec"])
    assert stored == {
        "kind": "options_expired",
        "underlying_id": INDEX_ID,
        "interval": "1minute",
        "expiry_from": E1,
        "expiry_to": E3,
        "days_before_expiry": 7,
        "strike_min": "21000",
        "strike_max": "22000.5",
    }
    assert prepare(dsn, account, strike_min="21000")["job_id"] != a["job_id"]


@pytest.mark.parametrize(
    "over",
    [
        {"strike_min": 21000},
        {"strike_min": 21000.5},
        {"strike_min": "0"},
        {"strike_min": "-1"},
        {"strike_min": "NaN"},
        {"strike_min": "1e5"},
        {"strike_min": "21000.00001"},
        {"strike_min": "٣"},
        {"strike_min": "21001", "strike_max": "21000"},
        {"days_before_expiry": -1},
        {"days_before_expiry": 91},
        {"days_before_expiry": "7"},
        {"underlying_id": 0},
        {"underlying_id": "51"},
        {"interval": "5minute"},
        {"expiry_from": "soon"},
        {"kind": "bars"},
        {"instrument_ids": [1]},
    ],
)
def test_a_malformed_spec_is_refused(over: dict[str, Any]) -> None:
    with pytest.raises(ValidationError):
        expired.ExpiredSpec.model_validate(spec(**over))
    r = api._client().post(JOBS, json=body(api.NO_ID, **over))
    assert (r.status_code, r.json()["code"]) == (422, "DOWNLOAD_SPEC_INVALID")
    assert set(r.json()) == {"code", "detail"}


@pytest.mark.parametrize(
    ("sql", "over", "code"),
    [
        (None, {"underlying_id": 1}, "DOWNLOAD_SPEC_INVALID"),  # a stock
        (None, {"underlying_id": 999}, "DOWNLOAD_SPEC_INVALID"),
        ("UPDATE instrument SET valid_to = '2024-01-01' WHERE id = 51", {}, "DOWNLOAD_SPEC_INVALID"),
        ("UPDATE instrument SET upstox_key = NULL WHERE id = 51", {}, "DOWNLOAD_SPEC_INVALID"),
        (None, {"expiry_from": "2024-02-16"}, "DOWNLOAD_SPEC_INVALID"),
        (None, {"expiry_from": "2024-01-01", "expiry_to": "2024-07-20"}, "DOWNLOAD_SPEC_INVALID"),  # 201 days
        (None, {"expiry_from": "0001-01-01", "expiry_to": "0001-02-01"}, "DOWNLOAD_SPEC_INVALID"),
        ("DELETE FROM exchange_holiday", {}, "DOWNLOAD_SPEC_INVALID"),
        ("DELETE FROM account_user_map", {}, "DOWNLOAD_ACCOUNT_NOT_USABLE"),
        ("UPDATE broker_account SET data_entitled = false", {}, "DOWNLOAD_ACCOUNT_NOT_USABLE"),
        ("UPDATE broker_account SET static_ip = '203.0.113.7'", {}, "STATIC_IP_NOT_ON_HOST"),
    ],
)
def test_prepare_refuses_and_stores_nothing(
    dsn: str, sql: str | None, over: dict[str, Any], code: str
) -> None:
    account = seed(dsn)
    if sql:
        api._set(dsn, sql)
    r = api._client(dsn).post(JOBS, json=body(account, **over))
    assert (r.status_code, r.json()["code"]) == (422, code), r.text
    assert count(dsn, "download_job") == 0


def test_200_days_are_allowed_and_the_window_needs_the_calendar(dsn: str) -> None:
    account = seed(dsn)
    prepare(dsn, account, expiry_from="2024-01-01", expiry_to="2024-07-19")
    api._set(dsn, "UPDATE exchange_holiday SET day = '2024-01-26'")
    prepare(dsn, account, expiry_from="2024-01-08")
    with pytest.raises(download.SpecError, match="holiday calendar"):
        prepare(dsn, account, expiry_from="2024-01-07")  # its window starts in 2023


def test_expiries_start_in_2000(dsn: str) -> None:
    account = seed(dsn)
    api._set(dsn, "UPDATE exchange_holiday SET day = '1999-01-26'")
    prepare(dsn, account, expiry_from="2000-01-01", expiry_to="2000-01-31")
    with pytest.raises(download.SpecError, match="2000-01-01"):
        prepare(dsn, account, expiry_from="1999-12-31", expiry_to="2000-01-31")


def test_prepare_is_busy_while_the_lock_is_held(dsn: str) -> None:
    client, account = api._client(dsn), seed(dsn)
    r = api._while_locked(dsn, lambda: asyncio.to_thread(client.post, JOBS, json=body(account)))
    assert (r.status_code, r.json()["code"]) == (409, "DOWNLOAD_ALREADY_RUNNING")


@pytest.mark.parametrize("headers", [{}, {**api.HEADERS, "Host": "evil.example"}])
def test_the_route_refuses_browsers(headers: dict[str, str]) -> None:
    client = api.TestClient(api._app(), base_url="http://127.0.0.1:8090")
    assert client.post(JOBS, content=b"x", headers=headers).status_code == 403


# ───────────── the two kinds side by side


def test_a_row_without_a_kind_holds_bars_and_an_unknown_kind_is_refused(
    dsn: str, fake: FakeExpired, tmp_path: Path
) -> None:
    account = seed(dsn)
    job = api._prepare(dsn, account, [1], to="2024-01-31")
    assert "kind" not in json.loads(q(dsn, "SELECT spec FROM download_job")[0]["spec"])
    asyncio.run(download.run_job(dsn, job, **in_process(fake, tmp_path)))
    assert api._row(dsn, job)["status"] == "done"

    job = api._prepare(dsn, account, [2], to="2024-01-31")
    api._set(dsn, f"""UPDATE download_job SET spec = spec || '{{"kind": "x"}}' WHERE id = '{job}'""")
    with pytest.raises(download.SpecError):
        asyncio.run(download.run_job(dsn, job, **in_process(fake, tmp_path)))
    assert len(fake.requests) == 1


def test_option_rows_do_not_date_the_index_bars(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    """Both kinds carry the index's instrument_id. Its own first bar still decides what is a gap in its bars."""
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_to=E1, strike_max="21000")
    fake.no_bars_before = date(2024, 2, 20)
    job = api._prepare(dsn, account, [INDEX_ID], to="2024-02-29")
    report = asyncio.run(download.run_job(dsn, job, **in_process(fake, tmp_path)))
    assert (report["chunks_incomplete"], api._row(dsn, job)["status"]) == (0, "done")


# ───────────── the client


@pytest.mark.parametrize("status", [400, 401, 403])
def test_a_missing_plan_has_its_own_code(dsn: str, fake: FakeExpired, tmp_path: Path, status: int) -> None:
    fake.plan_status = status
    row = fails(dsn, fake, tmp_path, seed(dsn), "BROKER_PLAN_REQUIRED")
    assert row["error"] == "BROKER_PLAN_REQUIRED: expired contracts need the Upstox Plus plan"
    assert len(fake.requests) == 1


@pytest.mark.parametrize(
    ("code", "shown"),
    [
        ("UDAPI1148", "UDAPI1148"),
        ("a-b_C" + "x" * 27, "a-b_C" + "x" * 27),
        ("x" * 33, "(no error code)"),
        ("UDAPI1\nforged line", "(no error code)"),
        ("UDAPI1148\n", "(no error code)"),
        ("UDAPI\x00", "(no error code)"),
        ("UDÄPI", "(no error code)"),
        ("", "(no error code)"),
        (None, "(no error code)"),
        ({"a": 1}, "(no error code)"),
    ],
)
def test_only_a_plain_broker_code_is_quoted(code: Any, shown: str) -> None:
    text = json.dumps({"errors": [{"errorCode": code}]})
    client = unit._client(lambda _: httpx.Response(400, text=text), [])
    with pytest.raises(upstox_history.BrokerRejected) as e:
        asyncio.run(client.candles("K", unit.LIMIT, date(2024, 1, 1), date(2024, 1, 31)))
    assert str(e.value) == f"BROKER_REJECTED: HTTP 400 {shown} for K 2024-01-01..2024-01-31"


def test_a_hostile_broker_code_never_reaches_the_row(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    fake.plan_status, fake.plan_code = 400, "X\x00\nY"
    row = fails(dsn, fake, tmp_path, seed(dsn), "BROKER_REJECTED")
    assert "HTTP 400 (no error code) for the expiries of" in row["error"]


def test_keys_are_encoded_and_errors_do_not_quote_them() -> None:
    seen: list[str] = []

    def handler(r: httpx.Request) -> httpx.Response:
        seen.append(r.url.raw_path.decode())
        return httpx.Response(200, text='{"data": {"candles": []}}')

    def client() -> upstox_history.UpstoxHistory:  # one per event loop
        return unit._client(handler, [])

    a, b = date(2024, 2, 1), date(2024, 2, 8)
    assert asyncio.run(client().expired_candles("NSE_FO|1|08-02-2024/..?x=1", "day", a, b, "NIFTY")) == []
    for call in (
        client().expired_expiries(NIFTY),
        client().expired_contracts(NIFTY, b),
    ):  # an object, not a list
        with pytest.raises(upstox_history.BrokerRejected, match="unreadable"):
            asyncio.run(call)
    prefix = "/v2/expired-instruments"
    assert seen == [
        f"{prefix}/historical-candle/NSE_FO%7C1%7C08-02-2024%2F..%3Fx%3D1/day/2024-02-08/2024-02-01",
        f"{prefix}/expiries?instrument_key=NSE_INDEX%7CNifty%2050",
        f"{prefix}/option/contract?instrument_key=NSE_INDEX%7CNifty%2050&expiry_date=2024-02-08",
    ]
    bad = unit._client(lambda _: httpx.Response(400, text="{}"), [])
    with pytest.raises(upstox_history.BrokerRejected) as e:
        asyncio.run(bad.expired_candles("BROKER-TEXT", "day", a, b, "NIFTY 2024-02-08 21000 CE"))
    assert "BROKER-TEXT" not in str(e.value)


def test_a_day_job_makes_one_request_per_contract(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    over = {"interval": "day", "expiry_from": E3, "days_before_expiry": 90, "strike_max": "21000"}
    report, _ = run(dsn, fake, tmp_path, seed(dsn), **over)
    assert (len(fake.candles), report["contracts"]) == (2, 2)
    assert list(files(tmp_path)) == [path_of(E3, "day")]
    for d in (date(2026, 10, 1), date(2026, 11, 30)):  # the longest window there is, over a year's end too
        assert len(download.split_range((d, d + timedelta(days=90)), UPSTOX_EXPIRED_MAX_MONTHS["day"])) == 1


def test_each_interval_has_its_own_coverage(dsn: str, fake: FakeExpired, tmp_path: Path) -> None:
    account = seed(dsn)
    run(dsn, fake, tmp_path, account, expiry_from=E3)
    run(dsn, fake, tmp_path, account, expiry_from=E3, interval="day", strike_max="21000")
    fake.requests.clear()
    _, row = run(dsn, fake, tmp_path, account, expiry_from=E3, interval="day")
    assert (row["status"], len(fake.candles)) == ("done", 58)
    assert pl.read_parquet(files(tmp_path)[path_of(E3, "day")])["contract_id"].n_unique() == 60


# ───────────── migration 000017


def apply(dsn: str, direction: str) -> None:
    api._set(dsn, (MIGRATIONS / f"000017_expired_options.{direction}.sql").read_text())


def tables(dsn: str) -> set[str]:
    rows = q(dsn, "SELECT table_name FROM information_schema.tables WHERE table_name LIKE 'expired_%'")
    return {r["table_name"] for r in rows}


def add_contract(dsn: str, **over: Any) -> None:
    row = {
        "source": "upstox", "underlying_id": INDEX_ID, "expiry": date(2024, 2, 1), "strike": Decimal(21000),
        "option_type": "CE", "broker_key": "k", "tradingsymbol": "t", "lot_size": 50, "weekly": True,
        "raw": "{}", **over,
    }  # fmt: skip
    marks = ", ".join(f"${n}" for n in range(1, len(row) + 1))
    q(dsn, f"INSERT INTO expired_contract ({', '.join(row)}) VALUES ({marks})", *row.values())


def add_dataset(dsn: str, kind: str) -> None:
    q(
        dsn,
        """INSERT INTO dataset (kind, interval, source, instrument_id, from_ts, to_ts, path, row_count, sha256)
           VALUES ($1, '1minute', 'upstox', 51, now(), now(), $1, 1, 'x')""",
        kind,
    )


def test_migration_000017_up_down_up(dsn: str) -> None:
    seed(dsn)
    full = shape(dsn, "dataset"), shape(dsn, "expired_contract"), shape(dsn, "expired_coverage")
    add_dataset(dsn, "bars")
    apply(dsn, "down")
    assert tables(dsn) == set()
    ddl = re.search(
        r"CREATE TABLE dataset \(.*?\n\);", (MIGRATIONS / "000001_init.up.sql").read_text(), re.DOTALL
    )
    assert ddl is not None
    q(dsn, "CREATE SCHEMA original")
    q(dsn, ddl[0].replace("CREATE TABLE ", "CREATE TABLE original."))
    checks = "SELECT conname, pg_get_constraintdef(oid) FROM pg_constraint WHERE contype = 'c' AND conrelid = $1::text::regclass"
    assert [tuple(r) for r in q(dsn, checks, "dataset")] == [
        tuple(r) for r in q(dsn, checks, "original.dataset")
    ]
    with pytest.raises(asyncpg.CheckViolationError):
        add_dataset(dsn, "options_expired")
    apply(dsn, "up")
    assert (shape(dsn, "dataset"), shape(dsn, "expired_contract"), shape(dsn, "expired_coverage")) == full
    assert count(dsn, "dataset") == 1


@pytest.mark.parametrize("stored", ["expired_contract", "dataset"])
def test_down_is_refused_while_expired_data_exists(dsn: str, stored: str) -> None:
    seed(dsn)
    if stored == "dataset":
        add_dataset(dsn, "options_expired")
    else:
        add_contract(dsn)
    with pytest.raises(asyncpg.RaiseError, match="cannot be reversed"):
        apply(dsn, "down")
    assert tables(dsn) == {"expired_contract", "expired_coverage"}
    assert count(dsn, stored) == 1


def test_the_tables_refuse_bad_and_repeated_rows(dsn: str) -> None:
    seed(dsn)
    add_contract(dsn)
    for bad in ({"strike": Decimal(0)}, {"strike": Decimal("NaN")}, {"lot_size": 0}):
        with pytest.raises(asyncpg.CheckViolationError):
            add_contract(dsn, broker_key="other", **bad)
    for same in ({"strike": Decimal(1)}, {"broker_key": "other"}):  # the key, then the strike and type
        with pytest.raises(asyncpg.UniqueViolationError):
            add_contract(dsn, **same)
    add_contract(dsn, option_type="PE", broker_key="other")
    add_contract(dsn, expiry=date(2024, 2, 8))  # a broker may use a key again for another expiry
    api._prepare(dsn, str(q(dsn, "SELECT id FROM broker_account")[0]["id"]), [1])
    coverage = """INSERT INTO expired_coverage (contract_id, interval, from_date, to_date, job_id)
                  SELECT 1, 'day', $1, $2, id FROM download_job"""
    q(dsn, coverage, date(2024, 2, 1), date(2024, 2, 1))
    with pytest.raises(asyncpg.CheckViolationError):
        q(dsn, coverage, date(2024, 2, 2), date(2024, 2, 1))


def test_the_app_can_add_contracts_but_never_change_them(dsn: str) -> None:
    seed(dsn)
    insert = """INSERT INTO expired_contract (source, underlying_id, expiry, strike, option_type, broker_key,
                  tradingsymbol, lot_size, weekly, raw)
                VALUES ('upstox', 51, '2024-02-01', 1, 'CE', 'k', 't', 1, true, '{}')"""

    async def go() -> None:
        conn = await asyncpg.connect(dsn)
        try:
            await conn.execute("SET ROLE vyuha_app")
            await conn.execute(insert)  # needs the id's sequence too
            for sql in ("UPDATE expired_contract SET lot_size = 2", "DELETE FROM expired_contract",
                        "UPDATE expired_coverage SET to_date = to_date", "DELETE FROM expired_coverage"):  # fmt: skip
                with pytest.raises(asyncpg.InsufficientPrivilegeError):
                    await conn.execute(sql)
            await conn.execute("SET ROLE vyuha_readonly")
            assert await conn.fetchval("SELECT count(*) FROM expired_contract") == 1
            assert await conn.fetchval("SELECT count(*) FROM expired_coverage") == 0
            with pytest.raises(asyncpg.InsufficientPrivilegeError):
                await conn.execute(insert)
        finally:
            await conn.close()

    asyncio.run(go())
