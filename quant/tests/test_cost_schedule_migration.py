"""M4.2: migration 000016 scopes cost_schedule rows and constrains what a rate row may hold.

One test per constraint, each against a throwaway database. The rates are arbitrary: only the shape is tested.
"""

from __future__ import annotations

import re
from collections.abc import Sequence
from datetime import UTC, date, datetime
from decimal import Decimal
from typing import Any

import asyncpg
import pytest
from conftest import MIGRATIONS
from test_sync_integration import add_admin, q, run

NEW_COLUMNS = ["share_group", "underlying", "applies_to", "note"]
COMPONENTS = ["brokerage", "stt", "exchange_txn", "sebi_fee", "stamp_duty", "ipft", "dp_charge"]
BASE: dict[str, Any] = {
    "broker": "zerodha",
    "exchange": "NSE",
    "segment": "EQ",
    "product": "CNC",
    "component": "stt",
    "basis": "pct_turnover",
    "side": "both",
    "rate": Decimal("0.001"),
    "effective_from": date(2022, 1, 1),
    "source_url": "https://example.test/charges",
}
BSE_EQ = {"exchange": "BSE", "segment": "EQ", "component": "exchange_txn"}
NFO_OPT = {"exchange": "NFO", "segment": "OPT", "product": None, "component": "exchange_txn"}
GST = {"component": "gst", "basis": "pct_of_components", "applies_to": ["brokerage", "exchange_txn"]}


def add(dsn: str, **over: Any) -> None:
    row = {**BASE, **over}
    marks = ", ".join(f"${n}" for n in range(1, len(row) + 1))
    q(dsn, f"INSERT INTO cost_schedule ({', '.join(row)}) VALUES ({marks})", *row.values())


def refused(dsn: str, constraint: str, **over: Any) -> None:
    with pytest.raises(asyncpg.CheckViolationError) as e:
        add(dsn, **over)
    assert e.value.constraint_name == constraint


def count(dsn: str) -> int:
    n: int = q(dsn, "SELECT count(*) AS n FROM cost_schedule")[0]["n"]
    return n


def apply(dsn: str, direction: str) -> None:
    async def go() -> None:
        conn = await asyncpg.connect(dsn)
        try:
            await conn.execute((MIGRATIONS / f"000016_cost_schedule_scope.{direction}.sql").read_text())
        finally:
            await conn.close()

    run(go())


def test_share_group_only_on_bse_equity(dsn: str) -> None:
    add(dsn, **BSE_EQ, share_group="A")
    add(dsn, **BSE_EQ)  # NULL = any group
    name = "cost_schedule_share_group_scope"
    refused(dsn, name, share_group="A")  # NSE EQ
    refused(dsn, name, **{**BSE_EQ, "segment": "FUT"}, share_group="A")
    refused(dsn, name, **{**NFO_OPT, "exchange": "BFO"}, share_group="A")


def test_underlying_only_on_futures_and_options(dsn: str) -> None:
    add(dsn, **NFO_OPT, underlying="NIFTY")
    add(dsn, **{**NFO_OPT, "exchange": "BFO", "segment": "FUT"}, underlying="SENSEX")
    add(dsn, **NFO_OPT)  # NULL = any underlying
    for segment in ("EQ", "IDX"):
        refused(dsn, "cost_schedule_underlying_scope", segment=segment, underlying="NIFTY")


@pytest.mark.parametrize("applies_to", [None, []])
def test_pct_of_components_needs_applies_to(dsn: str, applies_to: list[str] | None) -> None:
    refused(dsn, "cost_schedule_applies_to_basis", **{**GST, "applies_to": applies_to})


@pytest.mark.parametrize("applies_to", [["brokerage"], []])
def test_other_bases_refuse_applies_to(dsn: str, applies_to: list[str]) -> None:
    refused(dsn, "cost_schedule_applies_to_basis", applies_to=applies_to)


def test_applies_to_holds_only_components_other_than_gst(dsn: str) -> None:
    add(dsn, **{**GST, "applies_to": COMPONENTS})
    for bad in (["gst"], ["brokerage", "gst"], ["vat"], ["brokerage", None]):
        refused(dsn, "cost_schedule_applies_to_known", **{**GST, "applies_to": bad})


def test_basis_allows_pct_intrinsic_and_the_original_ones(dsn: str) -> None:
    others = ["pct_turnover", "pct_premium", "flat_per_order", "flat_per_scrip_day", "per_crore"]
    for basis in ["pct_intrinsic", *others]:
        add(dsn, basis=basis)
    add(dsn, **GST)
    refused(dsn, "cost_schedule_basis_check", basis="pct_magic")


def test_rate_is_not_negative(dsn: str) -> None:
    add(dsn, rate=Decimal(0))  # a charge that is really nil
    refused(dsn, "cost_schedule_rate_not_negative", rate=Decimal("-0.0000000001"))
    refused(dsn, "cost_schedule_rate_not_negative", rate=Decimal("NaN"))  # sorts above all numbers


def test_cap_is_null_or_positive(dsn: str) -> None:
    add(dsn, cap=None)
    add(dsn, component="brokerage", cap=Decimal("0.0001"))
    for bad in ("0", "-20", "NaN"):
        refused(dsn, "cost_schedule_cap_positive", cap=Decimal(bad))


def test_effective_to_is_not_before_effective_from(dsn: str) -> None:
    add(dsn, effective_to=None)
    add(dsn, side="buy", effective_to=date(2022, 1, 1))  # inclusive: one day
    refused(dsn, "cost_schedule_effective_range", side="sell", effective_to=date(2021, 12, 31))


def test_verified_by_and_at_are_set_together(dsn: str) -> None:
    add_admin(dsn)
    user = q(dsn, "SELECT id FROM app_user WHERE username = 'ops'")[0]["id"]
    now = datetime(2026, 12, 26, tzinfo=UTC)
    add(dsn)
    add(dsn, side="buy", verified_by=user, verified_at=now)
    refused(dsn, "cost_schedule_verified_pair", side="sell", verified_by=user)
    refused(dsn, "cost_schedule_verified_pair", side="sell", verified_at=now)


@pytest.mark.parametrize(
    "row",
    [BASE, {"product": None}, {**BSE_EQ, "share_group": "A"}, {**NFO_OPT, "underlying": "NIFTY"}],
    ids=["product set", "all scopes null", "share group", "underlying"],
)
def test_key_is_unique_and_null_equals_null(dsn: str, row: dict[str, Any]) -> None:
    add(dsn, **row)
    with pytest.raises(asyncpg.UniqueViolationError) as e:
        add(dsn, **{**row, "rate": Decimal("0.5"), "note": "same key, another rate"})
    assert e.value.constraint_name == "cost_schedule_key"


@pytest.mark.parametrize(
    ("row", "change"),
    [
        ({}, {"broker": "upstox"}),
        ({}, {"exchange": "BSE"}),
        (NFO_OPT, {"segment": "FUT"}),
        ({}, {"product": None}),
        ({}, {"component": "stamp_duty"}),
        ({}, {"basis": "per_crore"}),
        ({}, {"side": "sell"}),
        ({**BSE_EQ, "share_group": "A"}, {"share_group": "B"}),
        (BSE_EQ, {"share_group": "A"}),
        ({**NFO_OPT, "underlying": "NIFTY"}, {"underlying": "BANKNIFTY"}),
        (NFO_OPT, {"underlying": "NIFTY"}),
        ({}, {"effective_from": date(2022, 1, 2)}),
    ],
)
def test_each_key_column_tells_rows_apart(dsn: str, row: dict[str, Any], change: dict[str, Any]) -> None:
    add(dsn, **row)
    add(dsn, **{**row, **change})
    assert count(dsn) == 2


def shape(dsn: str, table: str) -> tuple[Sequence[Any], ...]:
    """Columns, constraints and indexes of a table, without its schema name."""
    columns = q(
        dsn,
        "SELECT attname, format_type(atttypid, atttypmod), attnotnull, pg_get_expr(adbin, adrelid) "
        "FROM pg_attribute LEFT JOIN pg_attrdef ON adrelid = attrelid AND adnum = attnum "
        "WHERE attrelid = $1::text::regclass AND attnum > 0 AND NOT attisdropped ORDER BY attnum",
        table,
    )
    constraints = q(
        dsn,
        "SELECT conname, pg_get_constraintdef(oid) FROM pg_constraint "
        "WHERE conrelid = $1::text::regclass ORDER BY conname",
        table,
    )
    indexes = q(
        dsn,
        "SELECT replace(pg_get_indexdef(indexrelid), 'original.', 'public.') "
        "FROM pg_index WHERE indrelid = $1::text::regclass ORDER BY 1",
        table,
    )
    return [tuple(r) for r in columns], [tuple(r) for r in constraints], [tuple(r) for r in indexes]


def test_migration_000016_up_down_up(dsn: str) -> None:
    """The fixture database is already fully migrated. Down must give back exactly the table 000001 creates."""
    ddl = re.search(
        r"CREATE TABLE cost_schedule \(.*?\n\);", (MIGRATIONS / "000001_init.up.sql").read_text(), re.S
    )
    assert ddl is not None
    q(dsn, "CREATE SCHEMA original")
    q(dsn, ddl[0].replace("CREATE TABLE ", "CREATE TABLE original."))
    original, full = shape(dsn, "original.cost_schedule"), shape(dsn, "public.cost_schedule")
    assert [c[0] for c in full[0]] == [c[0] for c in original[0]] + NEW_COLUMNS
    for direction, want in [("down", original), ("up", full), ("down", original), ("up", full)]:
        apply(dsn, direction)
        assert shape(dsn, "public.cost_schedule") == want


def test_down_deletes_only_rows_the_old_table_cannot_hold(dsn: str) -> None:
    add(dsn, note="kept, without its note")
    add(dsn, basis="pct_intrinsic")
    add(dsn, **BSE_EQ, share_group="A")
    add(dsn, **NFO_OPT, underlying="NIFTY")
    add(dsn, **GST)
    apply(dsn, "down")
    assert [(r["component"], r["basis"]) for r in q(dsn, "SELECT * FROM cost_schedule")] == [
        ("stt", "pct_turnover")
    ]
    apply(dsn, "up")  # what is left satisfies the new constraints
    assert count(dsn) == 1


def test_grants_still_fit(dsn: str) -> None:
    """000001 grants on the whole table, so the new columns are covered, also after a down and up."""
    sql = "SELECT has_column_privilege($1::text::name, 'cost_schedule', $2::text, $3::text) AS ok"
    for direction in (None, "down", "up"):
        if direction:
            apply(dsn, direction)
        if direction == "down":
            continue
        for column in ["rate", *NEW_COLUMNS]:
            for privilege in ("SELECT", "INSERT", "UPDATE"):
                assert q(dsn, sql, "vyuha_app", column, privilege)[0]["ok"]
                assert q(dsn, sql, "vyuha_readonly", column, privilege)[0]["ok"] == (privilege == "SELECT")
