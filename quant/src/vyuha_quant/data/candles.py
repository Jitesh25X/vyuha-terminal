"""Date ranges, trading sessions and the validation of raw candles, for every kind of download job."""

from __future__ import annotations

from collections.abc import Sequence
from dataclasses import dataclass
from datetime import UTC, date, datetime, time, timedelta
from decimal import Decimal
from typing import Any

import polars as pl

from .. import config
from .lake import SCHEMA, empty_bars, to_price_units

SESSION_OPEN = time(9, 15)
SESSION_CLOSE = time(15, 30)

Range = tuple[date, date]  # both ends inclusive
Sessions = dict[date, list[tuple[time, time]]]  # holidays → their special-session windows, or none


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


def sessions(day_rows: Any) -> Sessions:
    """Holidays → their special-session windows (`[{"open": "18:15", "close": "19:15"}]`), or none."""
    out: Sessions = {}
    for r in day_rows:
        windows = r["special_session"] or []
        out[r["day"]] = [(time.fromisoformat(w["open"]), time.fromisoformat(w["close"])) for w in windows]
    return out


def _bounded(v: Any) -> Any:
    """`v`, if it fits int64. Checked before it becomes an int: 1e999999999 is a short text and an endless int."""
    if not abs(Decimal(v)) < 2**63:
        raise ValueError("beyond int64")
    return v


def normalise(
    candles: Sequence[Sequence[Any]],
    interval: str,
    holidays: Sessions,
    dropped: Dropped,
    *,
    within: Range | None = None,
    unplaced: set[date] | None = None,
) -> pl.DataFrame:
    """Validates one chunk: sorted, deduplicated, inside the session, sane OHLC. Bad rows are counted. A candle
    dated outside `within`, if given, is malformed. `unplaced`, if given, gets the days that have candles but
    none inside a session."""
    rows: dict[datetime, tuple[Any, ...]] = {}
    outside_days: set[date] = set()
    for c in candles:
        try:
            if not isinstance(c, list | tuple):
                raise TypeError("not a candle")
            parsed = datetime.fromisoformat(c[0])
            if parsed.tzinfo is None:  # never guess a zone (invariant 9)
                raise ValueError("naive timestamp")
            ts = parsed.astimezone(config.IST)
            if within is not None and not within[0] <= ts.date() <= within[1]:
                raise ValueError("not a day asked for")
            o, hi, lo, cl = (_bounded(to_price_units(_bounded(c[i]))) for i in (1, 2, 3, 4))
            volume, oi = int(_bounded(c[5])), int(_bounded(c[6]))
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
    outside_days -= {k.date() for k in rows}
    dropped.session_days_unplaced += len(outside_days)
    if unplaced is not None:
        unplaced |= outside_days
    if not rows:
        return empty_bars()
    ordered = [rows[k] for k in sorted(rows)]
    return pl.DataFrame(ordered, schema=SCHEMA, orient="row")


def _in_session(ts: datetime, holidays: Sessions) -> bool:
    t = ts.time()
    windows = holidays.get(ts.date())
    if windows is None:
        return SESSION_OPEN <= t < SESSION_CLOSE
    return any(a <= t < b for a, b in windows)


def trading_days(start: date, end: date, holidays: Sessions) -> list[date]:
    """Days in [start, end] the exchange calendar says traded: a weekday that isn't a holiday, or a special session."""
    days = (start + timedelta(days=i) for i in range((end - start).days + 1))
    return [d for d in days if (bool(holidays[d]) if d in holidays else d.weekday() < 5)]
