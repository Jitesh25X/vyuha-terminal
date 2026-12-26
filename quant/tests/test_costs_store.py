"""M4.2: `costs seed` and `costs verify` against a throwaway database (conftest.dsn)."""

from __future__ import annotations

import asyncio
import json
from datetime import UTC, date, datetime
from decimal import Decimal
from typing import Any

import pytest
from test_sync_integration import add_admin, q, run

from vyuha_quant import cli, db
from vyuha_quant.costs import (
    CostError,
    Fill,
    RateRow,
    Schedule,
    ScheduleError,
    UnverifiedRateError,
    contract_note,
    read_csv,
    store,
)

ROWS = read_csv()
STT = next(i for i, r in enumerate(ROWS) if r.component == "stt" and r.rate == Decimal("0.0005"))


def table(dsn: str) -> list[tuple[Any, ...]]:
    return [tuple(r) for r in q(dsn, "SELECT * FROM cost_schedule ORDER BY id")]


def audits(dsn: str) -> list[tuple[str, Any]]:
    rows = q(dsn, "SELECT action, payload FROM audit_event WHERE entity = 'cost_schedule' ORDER BY id")
    return [(r["action"], json.loads(r["payload"])) for r in rows]


def changed(**over: Any) -> list[RateRow]:
    """The schedule with one STT row changed."""
    rows = list(ROWS)
    rows[STT] = RateRow.model_validate({**rows[STT].model_dump(), **over})
    return rows


def add_row(dsn: str, **over: Any) -> None:
    values = {
        "broker": "zerodha",
        "exchange": "NSE",
        "segment": "EQ",
        "component": "ipft",
        "basis": "per_crore",
        "side": "both",
        "rate": Decimal(1),
        "effective_from": date(2015, 1, 1),
        "effective_to": date(2015, 12, 31),
        "source_url": "https://example.test/",
        **over,
    }
    marks = ", ".join(f"${n}" for n in range(1, len(values) + 1))
    q(dsn, f"INSERT INTO cost_schedule ({', '.join(values)}) VALUES ({marks})", *values.values())


def load(dsn: str) -> Schedule:
    async def go() -> Schedule:
        conn = await db.connect(dsn)
        try:
            return await store.load(conn)
        finally:
            await conn.close()

    schedule: Schedule = run(go())
    return schedule


def test_seed_inserts_every_row_unverified_and_once(dsn: str) -> None:
    report = run(store.seed(dsn))
    assert report == {
        "rows": len(ROWS),
        "inserted": len(ROWS),
        "updated": 0,
        "closed": 0,
        "deleted": 0,
        "verified_not_in_schedule": [],
    }
    assert q(dsn, "SELECT count(*) AS n FROM cost_schedule WHERE verified_by IS NULL")[0]["n"] == len(ROWS)
    before = table(dsn)
    assert [a for a, _ in audits(dsn)] == ["cost_schedule.seed"]
    assert len(audits(dsn)[0][1]["added"]) == len(ROWS)

    again = run(store.seed(dsn))
    assert (again["inserted"], again["updated"], again["deleted"]) == (0, 0, 0)
    assert table(dsn) == before
    assert len(audits(dsn)) == 1  # nothing changed, nothing audited


def contents(r: RateRow) -> dict[str, Any]:
    """A row as the audit log holds it: every column, and text for every value, so no rate passes through a float."""
    return {
        c: list(v) if isinstance(v, tuple) else None if v is None else str(v)
        for c, v in r.model_dump(exclude={"verified"}).items()
    }


def test_the_seeds_audit_entry_holds_every_column_of_each_new_row(dsn: str) -> None:
    capped = next(r for r in ROWS if r.cap is not None)
    gst = next(r for r in ROWS if r.component == "gst" and "sebi_fee" in (r.applies_to or ()))
    run(store.seed(dsn, [capped, gst]))
    ((action, payload),) = audits(dsn)
    assert action == "cost_schedule.seed"
    assert payload["added"] == [contents(capped), contents(gst)]
    assert (payload["added"][0]["cap"], payload["added"][0]["rate"]) == ("20", "0.0003")
    assert payload["added"][1]["applies_to"] == ["brokerage", "exchange_txn", "sebi_fee", "ipft", "dp_charge"]


def test_what_is_loaded_is_what_was_seeded(dsn: str) -> None:
    run(store.seed(dsn))

    async def rows() -> list[RateRow]:
        conn = await db.connect(dsn)
        try:
            return [store._parse(r) for r in await store._records(conn)]
        finally:
            await conn.close()

    assert sorted(map(repr, run(rows()))) == sorted(repr(r) for r in _stored(ROWS))


def _stored(rows: list[RateRow]) -> list[RateRow]:
    """As numeric(18,10) and numeric(18,4) give them back."""
    return [
        r.model_copy(
            update={
                "rate": r.rate.quantize(Decimal("1e-10")),
                "cap": r.cap and r.cap.quantize(Decimal("1e-4")),
            }
        )
        for r in rows
    ]


LAST_DAY, NEXT_DAY = date(2027, 3, 31), date(2027, 4, 1)


def ended(last_day: date | None = LAST_DAY, **over: Any) -> list[RateRow]:
    """The schedule with the open futures STT row ended, and a successor from 1 April 2027."""
    rows = changed(effective_to=last_day, **over)
    new = {"rate": Decimal("0.0006"), "effective_from": NEXT_DAY}
    return [*rows, RateRow.model_validate({**ROWS[STT].model_dump(), **new})]


def futures_sell(day: date) -> Fill:
    return Fill(
        order_id="o1",
        exchange=ROWS[STT].exchange,
        segment="FUT",
        product="NRML",
        side="SELL",
        instrument_id=1,
        underlying="NIFTY",
        qty=10,
        price=Decimal(10_000),
        ts=datetime(day.year, day.month, day.day, 5, 0, tzinfo=UTC),
    )


def test_seed_ends_a_verified_open_row_and_adds_its_successor(dsn: str) -> None:
    add_admin(dsn)
    run(store.seed(dsn))
    run(store.verify(dsn, "ops"))
    where = "component = 'stt' AND broker = 'zerodha' AND segment = 'FUT' AND effective_from = '2026-04-01' " \
            f"AND exchange = '{ROWS[STT].exchange}'"  # fmt: skip
    before = dict(q(dsn, f"SELECT * FROM cost_schedule WHERE {where}")[0])
    assert before["effective_to"] is None

    report = run(store.seed(dsn, ended()))
    counts = {k: report[k] for k in ("inserted", "updated", "closed", "deleted")}
    assert counts == {"inserted": 1, "updated": 0, "closed": 1, "deleted": 0}
    after = dict(q(dsn, f"SELECT * FROM cost_schedule WHERE {where}")[0])
    assert after == {**before, "effective_to": LAST_DAY}  # verified_by and verified_at are kept
    unverified = q(dsn, "SELECT effective_from FROM cost_schedule WHERE verified_by IS NULL")
    assert [r["effective_from"] for r in unverified] == [NEXT_DAY]

    closes = [p for a, p in audits(dsn) if a == "cost_schedule.close"]
    assert closes == [
        {
            "key": {
                "broker": "zerodha",
                "exchange": ROWS[STT].exchange,
                "segment": "FUT",
                "product": None,
                "component": "stt",
                "basis": "pct_turnover",
                "side": "sell",
                "share_group": None,
                "underlying": None,
                "effective_from": "2026-04-01",
            },
            "effective_to": {"from": None, "to": "2027-03-31"},
        }
    ]

    state, events = table(dsn), audits(dsn)
    again = run(store.seed(dsn, ended()))
    assert [again[k] for k in ("inserted", "updated", "closed", "deleted")] == [0, 0, 0, 0]
    assert (table(dsn), audits(dsn)) == (state, events)

    # A verified run still works up to the last day, and stops at the unverified successor.
    note = contract_note(load(dsn), "zerodha", LAST_DAY, [futures_sell(LAST_DAY)], require_verified=True)
    assert note.total.stt == 50  # 0.05 % of ₹1,00,000
    with pytest.raises(UnverifiedRateError, match="stt"):
        contract_note(load(dsn), "zerodha", NEXT_DAY, [futures_sell(NEXT_DAY)], require_verified=True)


@pytest.mark.parametrize(
    "over",
    [
        {"rate": Decimal("0.0007")},
        {"note": "x"},
        {"source_url": "https://x.test/"},
    ],
)
def test_ending_a_verified_row_with_any_other_change_is_refused(dsn: str, over: dict[str, Any]) -> None:
    add_admin(dsn)
    run(store.seed(dsn))
    run(store.verify(dsn, "ops"))
    before, events = table(dsn), audits(dsn)
    with pytest.raises(ScheduleError, match=r"verified row .* differs"):
        run(store.seed(dsn, ended(**over)))
    assert (table(dsn), audits(dsn)) == (before, events)


@pytest.mark.parametrize(
    "new_end", [date(2027, 3, 30), date(2027, 4, 1), None], ids=["earlier", "later", "cleared"]
)
def test_an_end_date_already_set_on_a_verified_row_is_final(dsn: str, new_end: date | None) -> None:
    add_admin(dsn)
    run(store.seed(dsn, changed(effective_to=LAST_DAY)))
    sign(dsn)
    before, events = table(dsn), audits(dsn)
    with pytest.raises(ScheduleError, match=r"verified row .* differs"):
        run(store.seed(dsn, changed(effective_to=new_end)))
    assert (table(dsn), audits(dsn)) == (before, events)


def test_a_verified_row_ended_too_late_for_its_successor_is_refused(dsn: str) -> None:
    add_admin(dsn)
    run(store.seed(dsn))
    run(store.verify(dsn, "ops"))
    before, events = table(dsn), audits(dsn)
    with pytest.raises(ScheduleError, match="overlapping rows"):
        run(store.seed(dsn, ended(NEXT_DAY)))
    assert (table(dsn), audits(dsn)) == (before, events)


def test_two_seeds_at_once_take_turns(dsn: str) -> None:
    async def both() -> list[dict[str, Any]]:
        return list(await asyncio.gather(store.seed(dsn), store.seed(dsn)))

    assert sorted(r["inserted"] for r in run(both())) == [0, len(ROWS)]
    assert len(table(dsn)) == len(ROWS)


def test_the_app_role_may_take_the_seeds_lock(dsn: str) -> None:
    async def go() -> None:
        conn = await db.connect(dsn)
        try:
            async with conn.transaction():
                await conn.execute("SET LOCAL ROLE vyuha_app")
                await store._lock(conn)
        finally:
            await conn.close()

    run(go())


def test_seed_updates_an_unverified_row_that_differs(dsn: str) -> None:
    run(store.seed(dsn))
    report = run(store.seed(dsn, changed(rate=Decimal("0.0006"), note="corrected")))
    assert (report["inserted"], report["updated"]) == (0, 1)
    action, payload = audits(dsn)[-1]
    assert action == "cost_schedule.update"
    assert payload["changes"] == {
        "rate": {"from": "0.0005000000", "to": "0.0006"},
        "note": {"from": ROWS[STT].note, "to": "corrected"},
    }
    assert len(q(dsn, "SELECT 1 FROM cost_schedule WHERE rate = 0.0006")) == 1


@pytest.mark.parametrize(
    "over", [{"rate": Decimal("0.0006")}, {"note": "x"}, {"source_url": "https://x.test/"}]
)
def test_a_verified_row_that_differs_stops_the_whole_seed(dsn: str, over: dict[str, Any]) -> None:
    add_admin(dsn)
    run(store.seed(dsn, ROWS[:-1]))  # the last row is still to come
    run(store.verify(dsn, "ops", component="stt"))
    before, events = table(dsn), audits(dsn)
    with pytest.raises(ScheduleError, match=r"verified row .* differs"):
        run(store.seed(dsn, changed(**over)))
    assert (table(dsn), audits(dsn)) == (before, events)
    assert run(store.seed(dsn))["inserted"] == 1  # an unchanged verified row is no obstacle


BAD_ROWS = pytest.mark.parametrize(
    ("over", "message"),
    [
        # The table takes all of these; the seed and the sign-off must not.
        ({"effective_to": date(2022, 1, 1)}, "overlapping rows"),
        (
            {"effective_from": date(2022, 1, 1), "effective_to": None, "basis": "pct_turnover"},
            "overlapping rows",
        ),
        ({"exchange": "BSE", "share_group": "a"}, "'a' must be upper case"),
        ({"exchange": "BSE", "share_group": ""}, "'' must be upper case"),
        ({"exchange": "NFO", "segment": "FUT", "underlying": " NIFTY"}, "' NIFTY' must be upper case"),
        (
            {"component": "gst", "basis": "pct_of_components", "applies_to": ["ipft", "ipft"]},
            "duplicate names in applies_to",
        ),
    ],
    ids=["dates", "only the basis", "lower case", "empty", "padded", "applies_to"],
)


def sign(dsn: str, where: str = "true") -> None:
    """Signs rows off behind the tool's back."""
    q(
        dsn,
        "UPDATE cost_schedule SET verified_at = now(), verified_by = (SELECT id FROM app_user WHERE username = 'ops') "
        f"WHERE {where}",
    )


@BAD_ROWS
def test_verify_refuses_a_table_with_a_bad_row(dsn: str, over: dict[str, Any], message: str) -> None:
    add_admin(dsn)
    run(store.seed(dsn))
    add_row(dsn, **over)
    before, events = table(dsn), audits(dsn)
    with pytest.raises(ScheduleError, match=message):
        run(store.verify(dsn, "ops"))
    assert (table(dsn), audits(dsn)) == (before, events)


@BAD_ROWS
def test_seed_refuses_a_table_with_a_bad_verified_row(dsn: str, over: dict[str, Any], message: str) -> None:
    add_admin(dsn)
    add_row(dsn, **over)
    sign(dsn)
    before = table(dsn)
    with pytest.raises(ScheduleError, match=message):
        run(store.seed(dsn))
    assert (table(dsn), audits(dsn)) == (before, [])


@BAD_ROWS
def test_seed_deletes_a_bad_unverified_row(dsn: str, over: dict[str, Any], message: str) -> None:
    add_row(dsn, **over)
    assert run(store.seed(dsn))["deleted"] == 1
    assert len(table(dsn)) == len(ROWS)
    assert [a for a, _ in audits(dsn)] == ["cost_schedule.delete", "cost_schedule.seed"]


def test_seed_replaces_an_unreadable_row(dsn: str) -> None:
    """The row has the key of one in the file, but the engine couldn't read it."""
    run(store.seed(dsn))
    broken = q(
        dsn,
        "UPDATE cost_schedule SET source_url = 'nowhere' WHERE id = "
        "(SELECT id FROM cost_schedule WHERE component = 'stt' LIMIT 1) RETURNING id",
    )[0]["id"]
    report = run(store.seed(dsn))
    assert (report["inserted"], report["updated"], report["deleted"]) == (1, 0, 1)
    assert q(dsn, "SELECT 1 FROM cost_schedule WHERE id = $1 OR source_url = 'nowhere'", broken) == []
    assert len(table(dsn)) == len(ROWS)
    (deleted,) = [p["row"] for a, p in audits(dsn) if a == "cost_schedule.delete"]
    assert (deleted["id"], deleted["source_url"]) == (str(broken), "nowhere")
    assert run(store.seed(dsn))["inserted"] == 0


def test_seed_corrects_a_start_date(dsn: str) -> None:
    """The start date is part of the key, so the old row goes and the new one comes."""
    run(store.seed(dsn))
    old = dict(q(dsn, "SELECT * FROM cost_schedule WHERE rate = 0.0005 AND component = 'stt' AND broker = 'zerodha' "
                      "AND exchange = $1::text::exchange_code AND segment = $2::text::segment_code",
                 ROWS[STT].exchange, ROWS[STT].segment)[0])  # fmt: skip
    start = date(2026, 4, 2)
    assert old["effective_from"] == ROWS[STT].effective_from != start
    report = run(store.seed(dsn, changed(effective_from=start)))
    assert (report["inserted"], report["updated"], report["deleted"]) == (1, 0, 1)
    assert len(table(dsn)) == len(ROWS)
    assert q(dsn, "SELECT 1 FROM cost_schedule WHERE id = $1", old["id"]) == []

    deleted = [(p["reason"], p["row"]) for a, p in audits(dsn) if a == "cost_schedule.delete"]
    assert deleted == [
        ("not in schedule.csv", {k: None if v is None else str(v) for k, v in old.items()})  # every column
    ]
    assert run(store.seed(dsn, changed(effective_from=start)))["deleted"] == 0


def test_seed_never_deletes_or_changes_a_verified_row(dsn: str) -> None:
    add_admin(dsn)
    add_row(dsn)  # 2015: not in the file, and in nobody's way
    sign(dsn)
    kept = table(dsn)
    report = run(store.seed(dsn))
    assert report["deleted"] == 0
    assert len(report["verified_not_in_schedule"]) == 1
    assert "2015-01-01..2015-12-31" in report["verified_not_in_schedule"][0]
    assert [r for r in table(dsn) if r in kept] == kept

    # A new start date for a verified row would leave two rates for one day: nothing is deleted, nothing written.
    sign(dsn, "component = 'stt'")
    before, events = table(dsn), audits(dsn)
    with pytest.raises(ScheduleError, match="overlapping rows"):
        run(store.seed(dsn, changed(effective_from=date(2026, 4, 2))))
    assert (table(dsn), audits(dsn)) == (before, events)


def test_seed_refuses_overlapping_and_verified_input(dsn: str) -> None:
    with pytest.raises(ScheduleError, match="overlapping rows"):
        run(store.seed(dsn, [*ROWS, ROWS[0]]))
    with pytest.raises(ScheduleError, match="never writes a verified row"):
        run(store.seed(dsn, [ROWS[0].model_copy(update={"verified": True})]))
    assert table(dsn) == []


def test_seed_leaves_sim_rows_alone(dsn: str) -> None:
    add_row(dsn, broker="sim")  # no cost profile: the engine never reads it
    assert run(store.seed(dsn))["deleted"] == 0
    assert len(table(dsn)) == len(ROWS) + 1


@pytest.mark.parametrize("stale", ["not in the file", "another rate", "another note"])
def test_verify_signs_only_rows_that_match_the_packaged_schedule(dsn: str, stale: str) -> None:
    add_admin(dsn)
    run(store.seed(dsn))
    if stale == "not in the file":
        add_row(dsn)
        named = "ipft per_crore both 2015-01-01"
    else:
        q(dsn, "UPDATE cost_schedule SET " + ("rate = 7" if stale == "another rate" else "note = 'x'")
               + " WHERE component = 'ipft' AND exchange = 'NSE' AND broker = 'zerodha' "
                 "AND effective_from = '2026-03-01'")  # fmt: skip
        named = "ipft per_crore both 2026-03-01"
    before, events = table(dsn), audits(dsn)
    for scope in ({}, {"component": "ipft"}, {"broker": "zerodha"}):
        with pytest.raises(ScheduleError, match=f"1 unverified row.*{named}"):
            run(store.verify(dsn, "ops", **scope))
    assert (table(dsn), audits(dsn)) == (before, events)
    assert run(store.verify(dsn, "ops", broker="upstox"))["verified"] > 0  # out of the bad row's scope


def test_verify_reports_and_audits_the_rows_it_signed(dsn: str) -> None:
    add_admin(dsn)
    run(store.seed(dsn))
    report = run(store.verify(dsn, "ops", component="gst", broker="upstox"))
    want = {
        str(r["id"]): r
        for r in q(dsn, "SELECT * FROM cost_schedule WHERE component = 'gst' AND broker = 'upstox'")
    }
    assert report["verified"] == len(report["rows"]) == len(want) == 12
    for got in report["rows"]:
        stored = want.pop(got["id"])
        assert got["applies_to"] == stored["applies_to"]
        assert got["source_url"] == stored["source_url"]
        assert got["rate"] == "0.1800000000"
        assert (got["exchange"], got["effective_from"]) == (stored["exchange"], str(stored["effective_from"]))
    assert want == {}
    assert audits(dsn)[-1] == ("cost_schedule.verify", {**report, "requested_by": "ops"})
    assert run(store.verify(dsn, "ops", component="gst", broker="upstox"))["rows"] == []


def test_verify_never_signs_a_rate_that_a_seed_changed_after_it_was_checked(
    dsn: str, monkeypatch: pytest.MonkeyPatch
) -> None:
    """The seed tries to change a rate between the sign-off's read and its write: it has to wait its turn."""
    add_admin(dsn)
    run(store.seed(dsn))
    read = store._records
    seeds: list[asyncio.Task[dict[str, Any]]] = []

    async def read_then_pause(conn: Any) -> list[Any]:
        records = await read(conn)
        if not seeds:  # the sign-off's read; the seed's own passes straight through
            seeds.append(asyncio.create_task(store.seed(dsn, changed(rate=Decimal("0.0006")))))
            await asyncio.wait(seeds, timeout=2)  # long enough for the seed to finish, if nothing holds it
        return records

    monkeypatch.setattr(store, "_records", read_then_pause)

    async def both() -> list[Any]:
        signed = await store.verify(dsn, "ops")
        return [signed, *await asyncio.gather(*seeds, return_exceptions=True)]

    signed, seeded = run(asyncio.wait_for(both(), timeout=30))
    assert q(dsn, "SELECT 1 FROM cost_schedule WHERE rate = 0.0006 AND verified_by IS NOT NULL") == []
    assert signed["verified"] == len(ROWS)
    assert isinstance(seeded, ScheduleError)  # by its turn the row is verified, so it may not change it


def test_verify_signs_off_only_what_was_asked_for(dsn: str) -> None:
    add_admin(dsn)
    run(store.seed(dsn))
    want = [r for r in ROWS if r.component == "stt" and r.broker == "zerodha"]
    assert run(store.verify(dsn, "ops", component="stt", broker="zerodha"))["verified"] == len(want)
    signed = q(
        dsn,
        "SELECT DISTINCT c.component, c.broker::text, u.username, c.verified_at IS NOT NULL AS dated "
        "FROM cost_schedule c JOIN app_user u ON u.id = c.verified_by",
    )
    assert [tuple(r) for r in signed] == [("stt", "zerodha", "ops", True)]
    action, payload = audits(dsn)[-1]
    assert (action, payload["requested_by"], len(payload["rows"])) == (
        "cost_schedule.verify",
        "ops",
        len(want),
    )

    stamps = q(dsn, "SELECT id, verified_at FROM cost_schedule WHERE verified_by IS NOT NULL ORDER BY id")
    assert run(store.verify(dsn, "ops"))["verified"] == len(ROWS) - len(want)
    kept = q(
        dsn,
        "SELECT id, verified_at FROM cost_schedule WHERE id = ANY($1) ORDER BY id",
        [r["id"] for r in stamps],
    )
    assert kept == stamps  # an earlier sign-off keeps its date
    events = len(audits(dsn))
    assert run(store.verify(dsn, "ops"))["verified"] == 0
    assert len(audits(dsn)) == events


@pytest.mark.parametrize("user", ["nobody", "trader", "gone"])
def test_only_an_active_admin_can_verify(dsn: str, user: str) -> None:
    for name, role, active in (("trader", "trader", True), ("gone", "admin", False)):
        q(
            dsn,
            "INSERT INTO app_user (username, display_name, role, password_hash, is_active) "
            "VALUES ($1::text, $1::text, $2::text::user_role, 'x', $3)",
            name,
            role,
            active,
        )
    run(store.seed(dsn))
    with pytest.raises(CostError, match=f"{user} is not an active admin"):
        run(store.verify(dsn, user))
    assert q(dsn, "SELECT count(*) AS n FROM cost_schedule WHERE verified_by IS NOT NULL")[0]["n"] == 0


def test_the_engine_on_the_database_needs_the_sign_off(dsn: str) -> None:
    """Contract note 1 again, from the stored rates."""
    add_admin(dsn)
    run(store.seed(dsn))
    day = date(2026, 10, 15)
    buy = Fill(
        order_id="o1",
        exchange="NSE",
        segment="EQ",
        product="CNC",
        side="BUY",
        instrument_id=1,
        qty=100,
        price=Decimal("2500.00"),
        ts=datetime(2026, 10, 15, 5, 0, tzinfo=UTC),
    )
    with pytest.raises(UnverifiedRateError):
        contract_note(load(dsn), "zerodha", day, [buy], require_verified=True)
    run(store.verify(dsn, "ops", broker="zerodha"))
    note = contract_note(load(dsn), "zerodha", day, [buy], require_verified=True)
    assert note.total.total == Decimal("297.35")
    with pytest.raises(UnverifiedRateError):  # the other broker isn't signed off
        contract_note(load(dsn), "upstox", day, [buy], require_verified=True)


def test_cli(dsn: str, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]) -> None:
    add_admin(dsn)
    monkeypatch.setenv("VYUHA_ENV", "dev")
    monkeypatch.setenv("POSTGRES_URL", dsn)  # the throwaway database

    def call(*args: str) -> tuple[int, dict[str, Any]]:
        code = cli.main(["costs", *args])
        return code, json.loads(capsys.readouterr().out)

    code, report = call("seed")
    assert (code, report["ok"], report["inserted"]) == (0, True, len(ROWS))
    code, report = call("verify", "--user", "ops", "--component", "gst", "--broker", "upstox")
    assert (code, report["verified"]) == (0, 12)
    code, report = call("verify", "--user", "nobody")
    assert (code, report["ok"]) == (1, False)
    assert "nobody is not an active admin" in report["error"]
    for bad in (["verify"], ["verify", "--user", "ops", "--broker", "sim"]):
        with pytest.raises(SystemExit):
            cli.main(["costs", *bad])
