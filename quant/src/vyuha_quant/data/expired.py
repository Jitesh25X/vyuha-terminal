"""Expired index options (F-RS-1, M4.1b phase 2): what Upstox lists for past expiries, and their candles.

A job names an underlying index, a range of expiries, a window of days before each expiry and maybe a range of
strikes. `prepare` has no token, so it can't list contracts: the size of the job is known only once `execute` has
listed them. Every contract list is checked whole before any of it is stored, because a partial list would be
survivorship bias. Lock, sweep, job row, pace, cancel and ending are the ones in `download.py`.

`expired_coverage` is the resume point, and holds only proven days. A trading day is proven for an expiry once any
of its contracts has an in-session bar on it, stored bars included. A contract without a bar on a proven day didn't
trade, which is normal. An unproven day is never recorded, so every later run asks for it again, whichever job left
it open. Nor is a day the calendar has closed, but that is never a reason to ask: if it becomes a session, every
contract is asked for it. Bars are written first, one batch of contracts at a time, then recorded in one transaction
with the catalogue row and the job's progress; a day proven by a later batch is recorded for the contracts fetched
before it too. Contracts are fetched from the middle strike outwards: those trade every day, so the first batch
normally proves every day.

Coverage is worth only as much as the file behind it. Before the first candle request each expiry's file is compared
with its catalogue row and its contracts, and a job that finds a file lost, older or of another database ends
LAKE_MISMATCH. So does one whose file loses rows while it runs. Nothing is repaired: an operator restores the files and the database that belong together.

A day that only bars from earlier runs prove says nothing about this run's empty replies: the broker may have lost
the day since. So one contract with stored bars there is asked for them again before the empty replies count.

What an unproven day means is judged once every contract of the expiry is fetched:
- before the expiry's first bar: it may not have been listed yet. Counted, since a broker hole looks the same.
- later: a hole. The job ends incomplete if it asked for 10 or more contracts of the expiry, else it is counted.
- all of them, and none before the window either: the expiry has no proven bar, and the job ends incomplete.
- with candles, but only outside the session: a special session the calendar lacks. The job ends incomplete.
  If the calendar has the day as closed, the next run no longer asks for it, until the calendar is corrected.

What Upstox's pages (`limits.py`) don't say, and what this does about it:
- Key format: two samples differ. The key is an opaque string from the contract list, percent-encoded in URLs.
- Longest range of a candle request: one calendar month per 1-minute request, one request for `day`.
- Order of candles: `normalise` sorts.
- Rate group: the standard one, shared by all three endpoints, so one limiter paces them all.
- Unit of `tick_size` (paise in the instrument file): the broker's number is kept in `raw`, never read as rupees.
- Expiries older than about six months aren't listed and can't be fetched. The job says so.
"""

from __future__ import annotations

import json
import logging
import re
from collections.abc import Sequence
from dataclasses import asdict, dataclass, field
from datetime import date, datetime, timedelta
from decimal import Decimal
from pathlib import Path
from typing import Annotated, Any, ClassVar, Final, Literal, Self

import polars as pl
from pydantic import BaseModel, BeforeValidator, ConfigDict, Field, model_validator

from .. import db
from . import download, lake
from .candles import Dropped, Range, Sessions, normalise, split_range, trading_days
from .limits import UPSTOX_EXPIRED_MAX_MONTHS
from .upstox_history import BrokerRejected, DownloadError, UpstoxHistory

log = logging.getLogger("vyuha.download.expired")

KIND: Final = "options_expired"
EARLIEST_EXPIRY = date(2000, 1, 1)  # Upstox lists six months; this only keeps date arithmetic in range
MAX_EXPIRY_SPAN_DAYS = 200
BATCH = 25  # finished contracts held in memory between two writes of an expiry's file
MIN_JUDGED = 10  # with fewer contracts of an expiry, a day without a bar may just be a day without a trade

_STRIKE = re.compile(r"[0-9]{1,14}(\.[0-9]{1,4})?")  # numeric(18,4)
_STRIKE_STEP = Decimal("0.0001")
_SYMBOL = re.compile(r"[A-Z0-9]{1,32}")  # it becomes a directory name


class ExpiriesNotAvailable(DownloadError):
    code = "EXPIRIES_NOT_AVAILABLE"


def _strike(v: Any) -> Decimal:
    if not isinstance(v, str) or not _STRIKE.fullmatch(v):
        raise ValueError("a strike is a decimal string with at most 4 decimals")
    return Decimal(v)


Strike = Annotated[Decimal, BeforeValidator(_strike), Field(gt=0)]


class ExpiredSpec(BaseModel):
    """An expired-options job. `expiry_to` defaults to the last finished day; later dates are clamped to it."""

    model_config = ConfigDict(extra="forbid", frozen=True)

    kind: Literal["options_expired"] = KIND
    underlying_id: Annotated[int, Field(strict=True, gt=0, lt=2**63)]
    interval: Literal["1minute", "day"]
    expiry_from: date
    expiry_to: date | None = None
    # Candles run from expiry minus this many calendar days to the expiry, both inclusive.
    days_before_expiry: Annotated[int, Field(strict=True, ge=0, le=90)] = 7
    strike_min: Strike | None = None  # ₹, inclusive
    strike_max: Strike | None = None

    @model_validator(mode="after")
    def _strikes_in_order(self) -> Self:
        if self.strike_min is not None and self.strike_max is not None and self.strike_min > self.strike_max:
            raise ValueError("strike_min is above strike_max")
        return self


@dataclass(frozen=True, slots=True)
class Work:
    """A checked job. Its contracts are unknown until they are listed, so it has no size."""

    size: ClassVar[None] = None

    spec: ExpiredSpec
    expiry_to: date
    ids: list[
        int
    ]  # the index's instrument ids, the current one first: it gets a new one when it is listed again
    key: str  # the underlying's Upstox key
    label: str
    holidays: Sessions

    @property
    def stored(self) -> dict[str, Any]:
        """The canonical spec: the same request always gives the same row, and so resumes the same job."""
        s = self.spec
        return {
            "kind": KIND,
            "underlying_id": s.underlying_id,
            "interval": s.interval,
            "expiry_from": s.expiry_from.isoformat(),
            "expiry_to": self.expiry_to.isoformat(),
            "days_before_expiry": s.days_before_expiry,
            "strike_min": _canonical(s.strike_min),
            "strike_max": _canonical(s.strike_max),
        }


@dataclass(slots=True)
class ExpiredTotals(download.BaseTotals):
    unit: ClassVar[str] = "contract"

    expiries: int = 0  # with a contract inside the strike range
    contracts: int = 0  # listed and inside the strike range, whether fetched now or before
    contracts_without_bars: int = 0  # of those, without one stored bar: untraded strikes, which is normal
    days_only_outside_session: list[str] = field(
        default_factory=list
    )  # a special session the calendar lacks?
    # Trading days of all the job's expiries before their first bar: not listed yet, or a broker hole at the start.
    days_before_first_bar: int = 0
    earliest_expiry_listed: str | None = None  # set when the job asked for expiries before it

    def problem(self) -> str:
        days = ", ".join(sorted(set(self.days_only_outside_session)))
        # Not super(): slots make the dataclass a new class, which breaks its zero-argument form.
        return download.BaseTotals.problem(self) + (
            f"; candles only outside the session on {days}" if days else ""
        )


@dataclass(frozen=True, slots=True)
class Listed:
    """One checked row of a contract list."""

    key: str
    tradingsymbol: str
    underlying_symbol: str
    strike: Decimal
    option_type: str
    lot_size: int
    weekly: bool
    raw: dict[str, Any]


@dataclass(frozen=True, slots=True)
class Contract:
    id: int
    key: str
    strike: Decimal
    option_type: str


@dataclass(slots=True)
class _Chain:
    """The contracts of one expiry that a job asks for, and what is known about the days of its window."""

    expiry: date
    underlying_id: int  # the id its contracts and its file are stored under
    path: Path
    registered: list[Contract]  # all of the expiry's
    contracts: list[Contract]  # those asked for
    trading: set[date]  # by the calendar
    stored: lake.StoredExpiry  # before this run
    row_count: int  # of the file, when this run last read or wrote it
    fresh: set[date] = field(default_factory=set)  # with an in-session bar in this run's replies, so far
    traded: set[int] = field(default_factory=set)  # contracts with a bar in this run's replies, so far
    unplaced: set[date] = field(
        default_factory=set
    )  # with candles only outside the session from some contract
    todo: list[tuple[Contract, Range]] = field(default_factory=list)

    @property
    def days(self) -> set[date]:
        """With a bar from any contract, closed days included."""
        return self.fresh.union(*self.stored.days.values())

    def unproven(self) -> set[date]:
        return (self.trading | self.unplaced) - self.days

    def only_stored(self) -> set[date]:
        """Trading days that none of this run's replies has proven so far, only bars from before it."""
        return (self.trading & self.days) - self.fresh


@dataclass(frozen=True, slots=True)
class _Finished:
    contract: Contract
    span: Range
    bars: pl.DataFrame
    rejected: bool


@dataclass(slots=True)
class _Waiting:
    """A contract that was fetched, and the days asked for that aren't settled yet."""

    days: set[date]
    empty: bool  # it returned no bar at all


def _ranges(days: set[date]) -> list[Range]:
    out: list[Range] = []
    for d in sorted(days):
        if out and d - out[-1][1] == timedelta(days=1):
            out[-1] = (out[-1][0], d)
        else:
            out.append((d, d))
    return out


def _canonical(strike: Decimal | None) -> str | None:
    return None if strike is None else format(strike.normalize(), "f")


async def check(conn: db.Conn, spec: ExpiredSpec, now: datetime | None) -> Work:
    row = await conn.fetchrow(
        """SELECT upstox_key, exchange::text || ':' || tradingsymbol AS label FROM instrument
           WHERE id = $1 AND valid_to IS NULL AND segment = 'IDX' AND upstox_key IS NOT NULL""",
        spec.underlying_id,
    )
    if row is None:
        raise download.SpecError(
            f"{spec.underlying_id} is not a current index in the instrument master with an Upstox key"
        )
    if spec.expiry_from < EARLIEST_EXPIRY:
        raise download.SpecError(f"expiry_from can't be before {EARLIEST_EXPIRY}")
    to = min(spec.expiry_to or date.max, download.last_finished_day(now))
    if spec.expiry_from > to:
        raise download.SpecError(f"nothing to fetch: expiry_from {spec.expiry_from} is after {to}")
    if (to - spec.expiry_from).days > MAX_EXPIRY_SPAN_DAYS:
        raise download.SpecError(f"the expiries may span at most {MAX_EXPIRY_SPAN_DAYS} days")
    holidays = await download.calendar(conn, spec.expiry_from - timedelta(days=spec.days_before_expiry))
    ids = [
        r["id"]
        for r in await conn.fetch(
            """SELECT o.id FROM instrument i JOIN instrument o USING (exchange, tradingsymbol, segment)
           WHERE i.id = $1 ORDER BY o.id = i.id DESC, o.id""",
            spec.underlying_id,
        )
    ]
    return Work(spec, to, ids, row["upstox_key"], row["label"], holidays)


async def prepare(
    dsn: str,
    spec: ExpiredSpec,
    *,
    account: str,
    username: str,
    now: datetime | None = None,
    limit_s: float = 20.0,
) -> dict[str, Any]:
    """Checks a job and leaves its row `queued` for `download.run_job`. `total` 0 and `estimated_minutes` None
    mean "not known yet"."""
    job_id, done, work = await download.queue(
        dsn, lambda conn: check(conn, spec, now), account=account, username=username, limit_s=limit_s
    )
    return {
        "job_id": job_id,
        "chunks": 0,
        "total": 0,
        "done": done,
        "estimated_minutes": None,
        "from": spec.expiry_from,
        "to": work.expiry_to,
    }


async def execute(run: download.JobRun, work: Work) -> dict[str, Any]:
    """Lists, then fetches, a `running` job's contracts and ends it."""
    totals = ExpiredTotals()

    async def fetch(client: UpstoxHistory) -> None:
        await _Fetch(run, work, client, totals).run()

    cancelled = await download.drive(run, totals, fetch)
    return {"job_id": str(run.job_id), "to": work.expiry_to, "cancelled": cancelled, **asdict(totals)}


def check_expiries(rows: list[Any]) -> list[date]:
    try:
        out = {date.fromisoformat(r) for r in rows}
    except (TypeError, ValueError):
        raise BrokerRejected("unreadable date in the list of expiries") from None
    return sorted(out)


def _is_text(v: Any) -> bool:
    return isinstance(v, str) and 0 < len(v) <= 128 and v.isprintable()


def _is_strike(v: Any) -> bool:
    return (
        isinstance(v, int | Decimal)
        and not isinstance(v, bool)
        and 0 < v < 10**14
        and Decimal(v) % _STRIKE_STEP == 0
    )


def _is_whole(v: Any) -> bool:
    """A positive int, or a decimal equal to one (50.0), in Postgres `int` range."""
    return isinstance(v, int | Decimal) and not isinstance(v, bool) and 0 < v < 2**31 and v % 1 == 0


def check_contracts(rows: list[Any], underlying_key: str, expiry: date) -> list[Listed]:
    """Every row or none: the first bad one fails the job. Errors name the row and field, not the content."""
    if not rows:
        raise BrokerRejected(f"the contract list for {expiry} is empty")
    out: list[Listed] = []
    strikes: set[tuple[Decimal, str]] = set()
    keys: set[str] = set()
    for n, r in enumerate(rows, 1):
        if not isinstance(r, dict):
            raise BrokerRejected(f"the contract list for {expiry} is unreadable at row {n}")
        symbol = r.get("underlying_symbol")
        checks = {
            "instrument_key": _is_text(r.get("instrument_key")),
            "trading_symbol": _is_text(r.get("trading_symbol")),
            "expiry": r.get("expiry") == expiry.isoformat(),
            "underlying_key": r.get("underlying_key") == underlying_key,
            "underlying_symbol": isinstance(symbol, str) and _SYMBOL.fullmatch(symbol) is not None,
            "instrument_type": r.get("instrument_type") in ("CE", "PE"),
            "strike_price": _is_strike(r.get("strike_price")),
            "lot_size": _is_whole(r.get("lot_size")),
            "weekly": isinstance(r.get("weekly"), bool),
        }
        if bad := [field for field, ok in checks.items() if not ok]:
            raise BrokerRejected(f"the contract list for {expiry} has a bad {', '.join(bad)} at row {n}")
        try:  # as jsonb can hold it: decimals as strings, never through a float
            text = json.dumps(r, default=str, allow_nan=False, ensure_ascii=False)
            text.encode()  # refuses half a surrogate pair
            raw = json.loads(text)
        except ValueError:
            raw = None
        if raw is None or "\\u0000" in text:
            raise BrokerRejected(
                f"the contract list for {expiry} has a value that can't be stored at row {n}"
            )
        c = Listed(
            key=r["instrument_key"],
            tradingsymbol=r["trading_symbol"],
            underlying_symbol=r["underlying_symbol"],
            strike=Decimal(r["strike_price"]),
            option_type=r["instrument_type"],
            lot_size=int(r["lot_size"]),
            weekly=r["weekly"],
            raw=raw,
        )
        if c.key in keys or (c.strike, c.option_type) in strikes:
            raise BrokerRejected(f"the contract list for {expiry} repeats a contract at row {n}")
        keys.add(c.key)
        strikes.add((c.strike, c.option_type))
        out.append(c)
    return out


async def register(
    conn: db.Conn, ids: Sequence[int], expiry: date, listed: Sequence[Listed]
) -> tuple[int, list[Contract]]:
    """Stores the contracts not stored yet. Returns the instrument id this expiry is stored under, and its
    contracts. `ids` are the index's instrument ids, the current one first: a re-listed index has more than one, and
    an expiry stays with the one it was first stored under.

    A stored contract that now differs or is missing fails the job: bars already downloaded belong to the contract
    as it was, its row is never updated, and a shrunken list is survivorship bias."""
    stored = await conn.fetch(
        """SELECT id, broker_key, underlying_id, strike, option_type::text AS option_type, lot_size,
             raw ->> 'underlying_symbol' AS symbol
           FROM expired_contract
           WHERE source = $1 AND expiry = $2 AND (underlying_id = ANY($3::bigint[]) OR broker_key = ANY($4::text[]))""",
        download.SOURCE,
        expiry,
        list(ids),
        [c.key for c in listed],
    )
    by_key = {r["broker_key"]: r for r in stored}
    ours = [r for r in stored if r["underlying_id"] in ids]
    strikes = {(r["strike"], r["option_type"]) for r in ours}
    owner: int = ours[0]["underlying_id"] if ours else ids[0]
    new = []
    for c in listed:
        old = by_key.get(c.key)
        if old is None and (c.strike, c.option_type) not in strikes:
            new.append(c)
        elif (
            old is None
            or old["underlying_id"] not in ids
            or tuple(old)[3:] != (c.strike, c.option_type, c.lot_size, c.underlying_symbol)
        ):
            raise BrokerRejected(
                f"the contract {expiry} {_canonical(c.strike)} {c.option_type} differs from the one stored before"
            )
    if missing := {r["broker_key"] for r in ours} - {c.key for c in listed}:
        raise BrokerRejected(f"the contract list for {expiry} lacks {len(missing)} contract(s) stored before")
    await conn.executemany(
        """INSERT INTO expired_contract
             (source, underlying_id, expiry, strike, option_type, broker_key, tradingsymbol, lot_size, weekly, raw)
           VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10)""",
        [
            (
                download.SOURCE,
                owner,
                expiry,
                c.strike,
                c.option_type,
                c.key,
                c.tradingsymbol,
                c.lot_size,
                c.weekly,
                c.raw,
            )
            for c in new
        ],
    )
    rows = await conn.fetch(  # all of them: the list has every one stored
        """SELECT id, broker_key, strike, option_type::text AS option_type FROM expired_contract
           WHERE source = $1 AND underlying_id = $2 AND expiry = $3""",
        download.SOURCE,
        owner,
        expiry,
    )
    return owner, [Contract(*r) for r in rows]


def middle_out(contracts: Sequence[Contract]) -> list[Contract]:
    """From the middle strike outwards. The exchange lists strikes around the index, so the ones that trade
    every day come first."""
    if not contracts:
        return []
    middle = sorted(c.strike for c in contracts)[len(contracts) // 2]
    return sorted(contracts, key=lambda c: (abs(c.strike - middle), c.strike, c.option_type))


class _Fetch:
    """One run of a job, once it has a client."""

    def __init__(
        self, run: download.JobRun, work: Work, client: UpstoxHistory, totals: ExpiredTotals
    ) -> None:
        self.conn = run.conn
        self.job_id = run.job_id
        self.done = run.done
        self.lake_dir = run.lake_dir
        self.work = work
        self.client = client
        self.totals = totals

    async def run(self) -> None:
        spec, listed = self.work.spec, {}
        for expiry in await self._expiries():
            rows = await self.client.expired_contracts(self.work.key, expiry)
            listed[expiry] = check_contracts(rows, self.work.key, expiry)
        symbols = {c.underlying_symbol for rows in listed.values() for c in rows}
        if len(symbols) != 1:
            raise BrokerRejected("the contract lists name more than one underlying symbol")
        symbol = symbols.pop()

        chains: list[_Chain] = []
        async with self.conn.transaction():
            for expiry, rows in listed.items():
                owner, contracts = await register(self.conn, self.work.ids, expiry, rows)
                wanted = [
                    c
                    for c in contracts
                    if (spec.strike_min is None or c.strike >= spec.strike_min)
                    and (spec.strike_max is None or c.strike <= spec.strike_max)
                ]
                if wanted:
                    chains.append(self._chain(symbol, expiry, owner, contracts, middle_out(wanted)))
            await self._check_lake(chains)
        self.totals.expiries = len(chains)
        self.totals.contracts = sum(len(c.contracts) for c in chains)
        if not self.totals.contracts:
            raise download.SpecError("no contract of these expiries has a strike in the range asked for")

        for chain in chains:
            await self._plan(chain)
        self.done = self.totals.contracts - sum(
            len(c.contracts) if self._hopeless(c) else len(c.todo) for c in chains
        )
        await self.conn.execute(
            "UPDATE download_job SET progress = progress || $2, updated_at = now() WHERE id = $1",
            self.job_id,
            {
                "total": self.totals.contracts,
                "earliest_expiry_listed": self.totals.earliest_expiry_listed,
                **self._progress(),
            },
        )
        for chain in chains:  # also those with nothing left to fetch: their days are counted
            await self._fetch_chain(symbol, chain)

    async def _expiries(self) -> list[date]:
        first, last = self.work.spec.expiry_from, self.work.expiry_to  # last is before today
        listed = check_expiries(await self.client.expired_expiries(self.work.key))
        if not listed:
            raise ExpiriesNotAvailable(f"Upstox lists no expired contracts for {self.work.label}")
        gone = await self.conn.fetch(
            """SELECT DISTINCT expiry FROM expired_contract
               WHERE source = $1 AND underlying_id = ANY($2::bigint[]) AND expiry BETWEEN $3 AND $4
                 AND expiry <> ALL($5::date[]) ORDER BY expiry""",
            download.SOURCE,
            self.work.ids,
            max(first, listed[0]),  # older ones are dropped from the list in time
            last,
            listed,
        )
        if gone:
            names = ", ".join(str(r["expiry"]) for r in gone)
            raise BrokerRejected(f"the list of expiries lacks {names}, stored before")
        wanted = [d for d in listed if first <= d <= last]
        if not wanted:
            raise ExpiriesNotAvailable(
                f"Upstox lists no expiry from {first} to {last}; the earliest it lists is {listed[0]}"
            )
        if first < listed[0]:
            self.totals.earliest_expiry_listed = listed[0].isoformat()
            log.warning("expiries from %s were asked for, but Upstox lists none before %s", first, listed[0])
        return wanted

    def _window(self, expiry: date) -> Range:
        return expiry - timedelta(days=self.work.spec.days_before_expiry), expiry

    def _chain(
        self, symbol: str, expiry: date, owner: int, registered: list[Contract], wanted: list[Contract]
    ) -> _Chain:
        path = lake.expired_path(download.SOURCE, symbol, expiry, self.work.spec.interval)
        trading = set(trading_days(*self._window(expiry), self.work.holidays))
        stored = lake.stored_expired(self.lake_dir, path)
        return _Chain(expiry, owner, path, registered, wanted, trading, stored, stored.row_count)

    async def _check_lake(self, chains: list[_Chain]) -> None:
        """Refuses the job if a file isn't the one the database knows. More rows than catalogued are fine: a run
        was killed between the file and its record. The path names the index by the broker's symbol, so another
        index's file could be in the way: its contracts give it away. Users see these errors, but never a path."""
        rows = await self.conn.fetch(
            "SELECT path, row_count FROM dataset WHERE path = ANY($1::text[])",
            [c.path.as_posix() for c in chains],
        )
        catalogue = {r["path"]: r["row_count"] for r in rows}
        for chain in chains:
            row_count = catalogue.get(chain.path.as_posix())
            name = f"{self.work.label} {chain.expiry} {self.work.spec.interval}"
            if row_count is not None and chain.stored.row_count < row_count:
                log.error("%s: %d of %d rows", chain.path, chain.stored.row_count, row_count)
                raise lake.LakeMismatch(f"stored bars of {name} are missing: restore the data lake")
            if row_count is None and await self._has_coverage(chain):
                log.error("%s has coverage, but no dataset row", chain.path)
                raise lake.LakeMismatch(f"{name} is recorded as downloaded, but isn't in the catalogue")
            known = {(c.id, lake.to_price_units(c.strike), c.option_type) for c in chain.registered}
            if chain.stored.contracts - known:
                log.error("%s holds contracts the database doesn't know", chain.path)
                raise lake.LakeMismatch(f"the stored bars of {name} belong to contracts the database lacks")

    async def _has_coverage(self, chain: _Chain) -> bool:
        found: bool = await self.conn.fetchval(
            "SELECT EXISTS (SELECT 1 FROM expired_coverage WHERE interval = $1 AND contract_id = ANY($2::bigint[]))",
            self.work.spec.interval,
            [c.id for c in chain.registered],
        )
        return found

    async def _plan(self, chain: _Chain) -> None:
        """What is left to fetch: the trading days not recorded. A recorded day needs no second look at the file:
        `_check_lake` has refused one that lost rows since."""
        covered: dict[int, set[date]] = {}
        for r in await self.conn.fetch(
            """SELECT contract_id, from_date, to_date FROM expired_coverage
               WHERE interval = $1 AND contract_id = ANY($2::bigint[])""",
            self.work.spec.interval,
            [c.id for c in chain.contracts],
        ):
            days = {d for d in chain.trading if r["from_date"] <= d <= r["to_date"]}
            covered.setdefault(r["contract_id"], set()).update(days)
        for c in chain.contracts:
            if left := chain.trading - covered.get(c.id, set()):
                # From the first day left to the last: scattered days would cost a request each.
                chain.todo.append((c, (min(left), max(left))))

    def _proven(self, chain: _Chain) -> set[date]:
        """The proven days of the expiry, also those before the window. A bar on a closed day proves nothing."""
        return {d for d in chain.days if trading_days(d, d, self.work.holidays)}

    def _hopeless(self, chain: _Chain) -> bool:
        """Without a trading day in the window or a proven one before it: nothing to ask for, but no success."""
        return not chain.trading and not self._proven(chain)

    async def _fetch_chain(self, symbol: str, chain: _Chain) -> None:
        batch: list[_Finished] = []
        waiting: dict[int, _Waiting] = {}  # by contract id

        async def flush() -> None:
            nonlocal batch
            if not batch:
                return
            bars = pl.concat([f.bars for f in batch])
            if write := lake.write_expired(self.lake_dir, chain.path, bars, chain.row_count):
                self.totals.new_bars += write.new_rows
                chain.row_count = write.row_count
            chain.fresh |= lake.ist_days(bars)
            chain.traded |= set(bars["contract_id"].unique())
            for f in batch:
                if not f.rejected:
                    asked = {d for d in chain.trading | chain.unplaced if f.span[0] <= d <= f.span[1]}
                    waiting[f.contract.id] = _Waiting(asked, f.bars.is_empty())
            batch = []
            await self._record(chain, write, self._settle(chain, waiting, chain.only_stored()))

        try:
            for contract, span in chain.todo:
                batch.append(await self._contract(symbol, chain, contract, span))
                if len(batch) >= BATCH:
                    await flush()
        except (download.Cancelled, DownloadError):
            await flush()  # what is finished is kept
            raise
        await flush()

        believed, rows = True, []
        if doubtful := chain.only_stored() & {d for w in waiting.values() for d in w.days}:
            believed = await self._still_served(symbol, chain, doubtful)
            if believed:
                rows = self._settle(chain, waiting, set())
        if self._judge(symbol, chain) and believed:
            self.done += len(waiting)
        else:
            self.totals.chunks_incomplete += len(chain.contracts) if self._hopeless(chain) else len(waiting)
        traded = chain.traded | set(chain.stored.days)
        self.totals.contracts_without_bars += sum(c.id not in traded for c in chain.contracts)
        lake.check_expired(self.lake_dir, chain.path, chain.row_count)
        await self._record(chain, None, rows)

    def _settle(
        self, chain: _Chain, waiting: dict[int, _Waiting], doubtful: set[date]
    ) -> list[tuple[int, date, date]]:
        """Takes the proven days out of `waiting` and returns what to record of them, but leaves the `doubtful`
        ones. A contract that returned nothing at all is left whole while one of its days is doubtful: if the
        broker turns out to have lost bars, none of its reply counts."""
        rows, open_days = [], chain.unproven() | doubtful
        for cid, w in list(waiting.items()):
            if w.empty and w.days & doubtful:
                continue
            rows += [(cid, a, b) for a, b in _ranges((w.days - open_days) & chain.trading)]
            w.days &= open_days
            if not w.days:
                del waiting[cid]
                self.done += 1
        return rows

    async def _still_served(self, symbol: str, chain: _Chain, days: set[date]) -> bool:
        """Asks again for stored bars on `days`, in one request: of the contract, and the part of the days that
        fits one request, with the most of them stored. False if a day it has bars on comes back without one."""
        interval = self.work.spec.interval
        asked: set[date] = set()
        for cid, held in sorted(chain.stored.days.items()):
            for a, b in split_range((min(days), max(days)), UPSTOX_EXPIRED_MAX_MONTHS[interval]):
                part = {d for d in held & days if a <= d <= b}
                if len(part) > len(asked):
                    asked, contract_id = part, cid
        contract = next(c for c in chain.registered if c.id == contract_id)
        span, label = (min(asked), max(asked)), self._label(symbol, chain, contract)
        raw = await self.client.expired_candles(contract.key, interval, *span, label)
        # Its bars are stored already: only the days count, and nothing of it in the totals.
        lost = asked - lake.ist_days(normalise(raw, interval, self.work.holidays, Dropped(), within=span))
        if lost:
            log.error(
                "%s: stored bars on %d day(s) from %s, but Upstox now returns none: empty replies not recorded",
                label, len(lost), min(lost),
            )  # fmt: skip
        return not lost

    def _label(self, symbol: str, chain: _Chain, contract: Contract) -> str:
        return f"{symbol} {chain.expiry} {_canonical(contract.strike)} {contract.option_type}"

    def _judge(self, symbol: str, chain: _Chain) -> bool:
        """Counts the unproven days of a fetched expiry. False if they leave the job incomplete."""
        name = f"{symbol} {chain.expiry} {self.work.spec.interval}"
        unplaced, proven = chain.unplaced - chain.days, self._proven(chain)
        unproven = chain.unproven() - unplaced
        leading = {d for d in unproven if proven and d < min(proven)}
        holes = unproven - leading
        self.totals.days_before_first_bar += len(leading)
        self.totals.days_without_bars += len(holes) + len(unplaced)
        if leading:
            log.warning(
                "%s: the first bar is on %s, %d trading day(s) into the window. Not listed yet, or missing at "
                "Upstox: can't be told apart",
                name, min(proven), len(leading),
            )  # fmt: skip
        if unplaced:
            self.totals.days_only_outside_session += sorted(f"{d}" for d in unplaced)
            log.error(
                "%s: candles only outside the session on %s", name, ", ".join(map(str, sorted(unplaced)))
            )
        if holes:
            log.error(
                "no bars from any of %d contract(s): %s, %d trading day(s) from %s, not recorded",
                len(chain.contracts), name, len(holes), min(holes),
            )  # fmt: skip
        return bool(proven) and not unplaced and not (holes and len(chain.contracts) >= MIN_JUDGED)

    async def _contract(self, symbol: str, chain: _Chain, contract: Contract, span: Range) -> _Finished:
        interval, dropped = self.work.spec.interval, self.totals.dropped
        label = self._label(symbol, chain, contract)
        rejected_before = dropped.malformed + dropped.bad_ohlc
        parts = []
        for part in split_range(span, UPSTOX_EXPIRED_MAX_MONTHS[interval]):
            raw = await self.client.expired_candles(contract.key, interval, *part, label)
            parts.append(
                normalise(raw, interval, self.work.holidays, dropped, within=part, unplaced=chain.unplaced)
            )
        bars = pl.concat(parts).select(
            pl.lit(contract.id, pl.Int64).alias("contract_id"),
            pl.lit(lake.to_price_units(contract.strike), pl.Int64).alias("strike"),
            pl.lit(contract.option_type, pl.String).alias("option_type"),
            pl.all(),
        )
        rejected = dropped.malformed + dropped.bad_ohlc != rejected_before
        if rejected:
            self.totals.chunks_incomplete += 1
            log.error("rejected rows: %s not recorded", label)
        return _Finished(contract, span, bars, rejected)

    def _progress(self) -> dict[str, Any]:
        return {
            "done": self.done,
            "new_bars": self.totals.new_bars,
            "days_before_first_bar": self.totals.days_before_first_bar,
            "days_without_bars": self.totals.days_without_bars,
        }

    async def _record(
        self, chain: _Chain, write: lake.PartitionWrite | None, covered: list[tuple[int, date, date]]
    ) -> None:
        """One transaction for what a batch changed. Done even if the job was cancelled meanwhile: the bars are
        in the lake, and dropping them would leave the catalogue behind the files."""
        interval = self.work.spec.interval
        async with self.conn.transaction():
            status = await self.conn.fetchval(
                """UPDATE download_job SET updated_at = now(), progress = progress || $2
                   WHERE id = $1 RETURNING status::text""",
                self.job_id,
                {"last_cursor": chain.expiry.isoformat(), **self._progress()},
            )
            if write is not None:
                await download.upsert_dataset(self.conn, KIND, interval, chain.underlying_id, write)
            await self.conn.executemany(
                """INSERT INTO expired_coverage (contract_id, interval, from_date, to_date, job_id)
                   VALUES ($1, $2, $3, $4, $5) ON CONFLICT DO NOTHING""",
                [(cid, interval, a, b, self.job_id) for cid, a, b in covered],
            )
        if status != "running":
            raise download.Cancelled
