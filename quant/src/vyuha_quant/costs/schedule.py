"""The rate table in memory: reading `schedule.csv`, refusing overlaps, and finding the row for a charge."""

from __future__ import annotations

import csv
import io
from collections import defaultdict
from collections.abc import Iterable, Sequence
from datetime import date
from importlib import resources
from itertools import combinations
from typing import get_args

from pydantic import ValidationError

from .model import AmbiguousRateError, Broker, Component, CostError, MissingRateError, RateRow, ScheduleError

CSV_COLUMNS = [name for name in RateRow.model_fields if name != "verified"]
_SCOPES = ("product", "share_group", "underlying")


def parse_csv(text: str) -> list[RateRow]:
    """Rows of a schedule file, in file order. An empty cell is NULL; applies_to is separated by ';'."""
    reader = csv.DictReader(io.StringIO(text), strict=True)
    if sorted(reader.fieldnames or []) != sorted(CSV_COLUMNS):
        raise ScheduleError(f"the schedule must have exactly the columns {', '.join(CSV_COLUMNS)}")
    rows = []
    for record in reader:
        if None in record or None in record.values():
            raise ScheduleError(f"line {reader.line_num}: wrong number of cells")
        cells: dict[str, object] = {k: v for k, v in record.items() if v != ""}
        if "applies_to" in cells:
            cells["applies_to"] = tuple(record["applies_to"].split(";"))
        rows.append(parse_row(cells, f"line {reader.line_num}"))
    return rows


def parse_row(values: dict[str, object], where: str) -> RateRow:
    try:
        return RateRow.model_validate(values)
    except ValidationError as e:
        problems = "; ".join(
            ": ".join([*map(str, err["loc"]), err["msg"].removeprefix("Value error, ")]) for err in e.errors()
        )
        raise ScheduleError(f"{where}: {problems}") from None


def read_csv() -> list[RateRow]:
    """The packaged `schedule.csv`: the seed's input, and the only place the rates are written down."""
    rows = parse_csv((resources.files(__package__) / "schedule.csv").read_text(encoding="utf-8"))
    check_overlaps(rows)
    return rows


def check_overlaps(rows: Iterable[RateRow]) -> None:
    """Refuses two rows that would both apply to the same charge on the same day.

    The key leaves out the basis, so rows that differ only in basis are refused too, and side 'both' overlaps
    'buy' and 'sell'. STT on exercise (pct_intrinsic) is a different event from STT on a fill, so it has its own key.
    """
    groups: dict[tuple[object, ...], list[RateRow]] = defaultdict(list)
    for r in rows:
        key = (r.broker, r.exchange, r.segment, r.product, r.component, r.share_group, r.underlying)
        groups[(*key, r.is_exercise)].append(r)
    for group in groups.values():
        for a, b in combinations(group, 2):
            same_side = a.side == b.side or "both" in (a.side, b.side)
            if same_side and (a.covers(b.effective_from) or b.covers(a.effective_from)):
                raise ScheduleError(f"overlapping rows for one key: [{a}] and [{b}]")


class Schedule:
    """Finds the row for a charge. Build it from the database (`store.load`), or from `read_csv` in tests."""

    def __init__(self, rows: Sequence[RateRow]) -> None:
        self._rows: dict[tuple[object, ...], list[RateRow]] = defaultdict(list)
        for r in rows:
            self._rows[(r.broker, r.exchange, r.segment, r.component, r.is_exercise)].append(r)

    def find(
        self,
        broker: Broker,
        exchange: str,
        segment: str,
        component: Component,
        on: date,
        *,
        product: str,
        side: str,
        share_group: str | None = None,
        underlying: str | None = None,
        exercise: bool = False,
    ) -> RateRow:
        """The most specific row in force on the IST trade date `on`.

        A row that sets product, share_group or underlying beats one that leaves it NULL (any). A row must be at
        least as specific as every other match on all three: two that each set something the other doesn't are
        ambiguous. Raises `MissingRateError` or `AmbiguousRateError`; it never falls back to another key or date.
        """
        if broker not in get_args(Broker):
            raise CostError(f"no cost profile for broker {broker!r}: pass zerodha or upstox")
        wanted = {"product": product, "share_group": share_group, "underlying": underlying}
        matches = [
            r
            for r in self._rows.get((broker, exchange, segment, component, exercise), [])
            if r.covers(on)
            and r.side in ("both", side.lower())
            and all(getattr(r, s) in (None, wanted[s]) for s in _SCOPES)
        ]
        scope = "".join(f" {k}={v}" for k, v in wanted.items() if v is not None)
        key = f"{component} {broker} {exchange} {segment} {side}{scope}{' exercise' if exercise else ''} on {on}"
        if not matches:
            raise MissingRateError(f"no rate for {key}")
        set_by = [{s for s in _SCOPES if getattr(r, s) is not None} for r in matches]
        best = [r for r, mine in zip(matches, set_by, strict=True) if all(mine >= other for other in set_by)]
        if len(best) != 1:
            raise AmbiguousRateError(
                f"{len(matches)} rows fit {key}: " + ", ".join(f"[{r}]" for r in matches)
            )
        return best[0]
