"""`cost_schedule` in Postgres: load it, seed it from `schedule.csv`, and record an admin's sign-off."""

from __future__ import annotations

from collections.abc import Mapping, Sequence
from typing import Any

from ..db import Conn, audit, connect
from .model import Broker, Component, CostError, RateRow, ScheduleError
from .schedule import CSV_COLUMNS, Schedule, check_overlaps, parse_row, read_csv

# The columns of the table's unique key (cost_schedule_key, migration 000016), and the rest.
_KEY = (
    "broker",
    "exchange",
    "segment",
    "product",
    "component",
    "basis",
    "side",
    "share_group",
    "underlying",
    "effective_from",
)
_VALUES = tuple(c for c in CSV_COLUMNS if c not in _KEY)


def _key(row: RateRow) -> tuple[object, ...]:
    return tuple(getattr(row, k) for k in _KEY)


async def _records(conn: Conn) -> list[Any]:
    """Every stored row but broker 'sim', which has no cost profile."""
    records: list[Any] = await conn.fetch("SELECT * FROM cost_schedule WHERE broker <> 'sim' ORDER BY id")
    return records


def _parse(record: Any) -> RateRow:
    values = {c: record[c] for c in CSV_COLUMNS}
    return parse_row(
        {**values, "verified": record["verified_by"] is not None}, f"cost_schedule row {record['id']}"
    )


async def load(conn: Conn) -> Schedule:
    """The rates the engine runs on."""
    return Schedule([_parse(r) for r in await _records(conn)])


async def _lock(conn: Conn) -> None:
    """Seeding and signing off take turns, and no one else changes a rate meanwhile. Reads go on."""
    await conn.execute("LOCK TABLE cost_schedule IN SHARE ROW EXCLUSIVE MODE")


def _text(v: object) -> str | None:
    return None if v is None else ";".join(v) if isinstance(v, tuple) else str(v)


def _contents(row: Mapping[str, Any]) -> dict[str, Any]:
    """A whole row for the audit log: every value as text, so that no rate passes through a float."""
    return {k: list(v) if isinstance(v, list | tuple) else _text(v) for k, v in row.items()}


def _changes(old: RateRow, new: RateRow) -> dict[str, dict[str, str | None]]:
    return {
        c: {"from": _text(getattr(old, c)), "to": _text(getattr(new, c))}
        for c in _VALUES
        if getattr(old, c) != getattr(new, c)
    }


def _in_schedule(record: Any, wanted_keys: set[tuple[object, ...]]) -> bool:
    """Has the key of a row in the file, and is a row the engine could read."""
    if tuple(record[k] for k in _KEY) not in wanted_keys:
        return False
    try:
        _parse(record)
    except ScheduleError:
        return False
    return True


async def seed(dsn: str, rows: Sequence[RateRow] | None = None) -> dict[str, Any]:
    """Makes the unverified rows of the table those of `schedule.csv`, in one transaction.

    A new row is inserted unverified. An unverified row that differs is updated, and one that isn't in the file is
    deleted, with its full contents in the audit log.

    A verified row keeps its sign-off and changes in one way only: an open row gets the end date the file gives it,
    if nothing else differs (owner, 2026-12-26 (M4.2)). Any other difference, or an overlap once all changes are
    made, stops the whole seed. A verified row the file doesn't have is left alone and reported.
    Running it again changes nothing and audits nothing.
    """
    wanted = read_csv() if rows is None else list(rows)
    if any(r.verified for r in wanted):
        raise ScheduleError("the seed never writes a verified row")
    wanted_keys = {_key(r) for r in wanted}
    conn = await connect(dsn)
    try:
        async with conn.transaction():
            await _lock(conn)
            stale: list[Any] = []
            existing: dict[tuple[object, ...], tuple[Any, RateRow]] = {}
            for record in await _records(conn):
                if record["verified_by"] is None and not _in_schedule(record, wanted_keys):
                    stale.append(record)
                else:
                    row = _parse(record)
                    existing[_key(row)] = (record["id"], row)
            others = [r for key, (_, r) in existing.items() if key not in wanted_keys]  # all verified
            check_overlaps([*wanted, *others])
            inserts: list[RateRow] = []
            updates: list[tuple[Any, RateRow, dict[str, Any]]] = []
            closes: list[tuple[Any, RateRow]] = []
            for row in wanted:
                if _key(row) not in existing:
                    inserts.append(row)
                    continue
                row_id, old = existing[_key(row)]
                changes = _changes(old, row)
                if old.verified and old.effective_to is None and changes.keys() == {"effective_to"}:
                    closes.append((row_id, row))
                    continue
                if changes and old.verified:
                    raise ScheduleError(f"verified row [{old}] differs from the schedule: {changes}")
                if changes:
                    updates.append((row_id, row, changes))

            for record in stale:
                await conn.execute("DELETE FROM cost_schedule WHERE id = $1", record["id"])
                await audit(
                    conn,
                    "cost_schedule.delete",
                    "cost_schedule",
                    str(record["id"]),
                    {"reason": "not in schedule.csv", "row": _contents(record)},
                )
            for row_id, row in closes:
                await conn.execute(
                    "UPDATE cost_schedule SET effective_to = $2 WHERE id = $1", row_id, row.effective_to
                )
                await audit(
                    conn,
                    "cost_schedule.close",
                    "cost_schedule",
                    str(row_id),
                    {
                        "key": {k: _text(getattr(row, k)) for k in _KEY},
                        "effective_to": {"from": None, "to": _text(row.effective_to)},
                    },
                )

            columns = (*_KEY, *_VALUES)
            marks = ", ".join(f"${n}" for n in range(1, len(columns) + 1))
            await conn.executemany(
                f"INSERT INTO cost_schedule ({', '.join(columns)}) VALUES ({marks})",  # noqa: S608 (constants)
                [[getattr(r, c) for c in columns] for r in inserts],
            )
            sets = ", ".join(f"{c} = ${n}" for n, c in enumerate(_VALUES, start=2))
            for row_id, row, changes in updates:
                await conn.execute(
                    f"UPDATE cost_schedule SET {sets} WHERE id = $1",  # noqa: S608 (constants)
                    row_id,
                    *(getattr(row, c) for c in _VALUES),
                )
                await audit(
                    conn,
                    "cost_schedule.update",
                    "cost_schedule",
                    str(row_id),
                    {"row": str(row), "changes": changes},
                )
            report = {
                "rows": len(wanted),
                "inserted": len(inserts),
                "updated": len(updates),
                "closed": len(closes),
                "deleted": len(stale),
                "verified_not_in_schedule": [str(r) for r in others],
            }
            if inserts:
                added = [_contents({c: getattr(r, c) for c in CSV_COLUMNS}) for r in inserts]
                await audit(conn, "cost_schedule.seed", "cost_schedule", None, {**report, "added": added})
    finally:
        await conn.close()
    return report


async def verify(
    dsn: str, username: str, *, component: Component | None = None, broker: Broker | None = None
) -> dict[str, Any]:
    """An active admin signs off every unverified row, or those of one component and/or broker. Audited.

    Only rows that are exactly those of the packaged schedule: if any unverified row asked for differs from it or
    isn't in it, nothing is signed and the error lists them. The report and the audit entry hold every row signed.
    This says a person checked the rates against their sources; live P&L uses verified rows only.
    """
    conn = await connect(dsn)
    try:
        async with conn.transaction():
            await _lock(conn)
            user_id = await conn.fetchval(
                "SELECT id FROM app_user WHERE username = $1 AND is_active AND role = 'admin'", username
            )
            if user_id is None:
                raise CostError(f"{username} is not an active admin")
            rows = [(r, _parse(r)) for r in await _records(conn)]
            check_overlaps(r for _, r in rows)
            chosen = [
                (record, r)
                for record, r in rows
                if not r.verified and component in (None, r.component) and broker in (None, r.broker)
            ]
            packaged = {_key(r): r for r in read_csv()}
            stale = [r for _, r in chosen if _key(r) not in packaged or _changes(r, packaged[_key(r)])]
            if stale:
                raise ScheduleError(
                    f"{len(stale)} unverified row(s) don't match the packaged schedule, run `costs seed` first: "
                    + ", ".join(f"[{r}]" for r in stale)
                )
            report = {
                "verified": len(chosen),
                "component": component,
                "broker": broker,
                "rows": [
                    _contents({"id": record["id"], **r.model_dump(exclude={"verified"})})
                    for record, r in chosen
                ],
            }
            if chosen:
                await conn.execute(
                    "UPDATE cost_schedule SET verified_by = $1, verified_at = now() WHERE id = ANY($2::uuid[])",
                    user_id,
                    [record["id"] for record, _ in chosen],
                )
                await audit(
                    conn,
                    "cost_schedule.verify",
                    "cost_schedule",
                    None,
                    {**report, "requested_by": username},
                )
    finally:
        await conn.close()
    return report
