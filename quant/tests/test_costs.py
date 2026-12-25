"""M4.2: rate lookup, per-fill charges, the contract-note step and schedule.csv. No database."""

from __future__ import annotations

import ast
import random
from collections import defaultdict
from datetime import UTC, date, datetime, timedelta
from decimal import Decimal
from itertools import pairwise
from pathlib import Path
from typing import Any

import pytest
from pydantic import ValidationError

from vyuha_quant import costs
from vyuha_quant.costs import (
    STOCK,
    AmbiguousRateError,
    Charges,
    CostError,
    Exercise,
    Fill,
    MissingRateError,
    RateRow,
    Schedule,
    ScheduleError,
    UnverifiedRateError,
    check_overlaps,
    contract_note,
    exercise_charges,
    fill_charges,
    read_csv,
)
from vyuha_quant.costs.schedule import CSV_COLUMNS, parse_csv

ROWS = read_csv()
SCHEDULE = Schedule(ROWS)
DAY = date(2026, 10, 15)
D = Decimal

BASE: dict[str, Any] = {
    "broker": "zerodha",
    "exchange": "NSE",
    "segment": "EQ",
    "component": "exchange_txn",
    "basis": "pct_turnover",
    "side": "both",
    "rate": D("0.001"),
    "effective_from": date(2022, 1, 1),
    "source_url": "https://example.test/charges",
}
OPT: dict[str, Any] = {"exchange": "BFO", "segment": "OPT", "basis": "pct_premium"}
BSE: dict[str, Any] = {"exchange": "BSE", "segment": "EQ"}


def row(**over: Any) -> RateRow:
    return RateRow(**{**BASE, **over})


def fill(day: date = DAY, **over: Any) -> Fill:
    base: dict[str, Any] = {
        "order_id": "o1",
        "exchange": "NSE",
        "segment": "EQ",
        "product": "MIS",
        "side": "BUY",
        "instrument_id": 1,
        "qty": 100,
        "price": D("2500.00"),
        "ts": datetime(day.year, day.month, day.day, 5, 0, tzinfo=UTC),
    }
    return Fill(**{**base, **over})


def rate(component: str, on: date, exchange: str, segment: str, side: str = "SELL", **kw: Any) -> str:
    """The rate in force as the page writes it: '0.1%' or '₹375/cr' or '₹20'."""
    broker = kw.pop("broker", "zerodha")
    product = kw.pop("product", "NRML" if segment != "EQ" else "MIS")
    found = SCHEDULE.find(broker, exchange, segment, component, on, product=product, side=side, **kw)  # type: ignore[arg-type]
    if found.basis.startswith("pct_"):
        return f"{(found.rate * 100).normalize():f}%"
    return f"₹{found.rate.normalize():f}" + ("/cr" if found.basis == "per_crore" else "")


NONE = "none"  # no row: the engine must raise
Q: dict[str, Any] = {"underlying": "NIFTY"}
SX: dict[str, Any] = {"underlying": "SENSEX"}
FUT_NSE, OPT_NSE, OPT_BSE = ("NFO", "FUT"), ("NFO", "OPT"), ("BFO", "OPT")
CHANGES: list[tuple[str, tuple[str, str], dict[str, Any], date, str, str]] = [
    # component, market, key, first day of the new rate, rate the day before, rate from that day
    ("stt", FUT_NSE, Q, date(2023, 4, 1), "0.01%", "0.0125%"),
    ("stt", FUT_NSE, Q, date(2024, 10, 1), "0.0125%", "0.02%"),
    ("stt", FUT_NSE, Q, date(2026, 4, 1), "0.02%", "0.05%"),
    ("stt", OPT_NSE, Q, date(2023, 4, 1), "0.05%", "0.0625%"),
    ("stt", OPT_NSE, Q, date(2024, 10, 1), "0.0625%", "0.1%"),
    ("stt", OPT_BSE, SX, date(2026, 4, 1), "0.1%", "0.15%"),
    ("stt", OPT_NSE, {**Q, "exercise": True, "side": "BUY"}, date(2026, 4, 1), "0.125%", "0.15%"),
    ("exchange_txn", ("NSE", "EQ"), {}, date(2023, 4, 1), "0.00345%", "0.00325%"),
    ("exchange_txn", ("NSE", "EQ"), {}, date(2024, 4, 1), "0.00325%", "0.00322%"),
    ("exchange_txn", ("NSE", "EQ"), {}, date(2024, 10, 1), "0.00322%", "0.00297%"),
    ("exchange_txn", ("NSE", "EQ"), {}, date(2026, 3, 1), "0.00297%", "₹306.99/cr"),
    ("exchange_txn", FUT_NSE, Q, date(2023, 4, 1), "0.002%", "0.0019%"),
    ("exchange_txn", FUT_NSE, Q, date(2024, 4, 1), "0.0019%", "0.00188%"),
    ("exchange_txn", FUT_NSE, Q, date(2024, 10, 1), "0.00188%", "0.00173%"),
    ("exchange_txn", FUT_NSE, Q, date(2026, 3, 1), "0.00173%", "₹182.99/cr"),
    ("exchange_txn", OPT_NSE, Q, date(2023, 4, 1), "0.053%", "0.05%"),
    ("exchange_txn", OPT_NSE, Q, date(2024, 4, 1), "0.05%", "0.0495%"),
    ("exchange_txn", OPT_NSE, Q, date(2024, 10, 1), "0.0495%", "0.03503%"),
    ("exchange_txn", OPT_NSE, Q, date(2026, 3, 1), "0.03503%", "₹3552.99/cr"),
    ("ipft", ("NSE", "EQ"), {}, date(2023, 4, 1), "₹0.01/cr", "₹10/cr"),
    ("ipft", ("NSE", "EQ"), {}, date(2026, 3, 1), "₹10/cr", "₹0.01/cr"),
    ("ipft", FUT_NSE, Q, date(2023, 4, 1), "₹0.01/cr", "₹10/cr"),
    ("ipft", FUT_NSE, Q, date(2026, 3, 1), "₹10/cr", "₹0.01/cr"),
    ("ipft", OPT_NSE, Q, date(2023, 4, 1), "₹0.01/cr", "₹50/cr"),
    ("ipft", OPT_NSE, Q, date(2026, 3, 1), "₹50/cr", "₹0.01/cr"),
    ("exchange_txn", ("BSE", "EQ"), {"share_group": "A"}, date(2022, 12, 1), NONE, "₹375/cr"),
    ("exchange_txn", ("BSE", "EQ"), {"share_group": "T"}, date(2027, 1, 1), "₹375/cr", "₹300/cr"),
    ("exchange_txn", ("BSE", "EQ"), {"share_group": "NS"}, date(2027, 1, 1), NONE, "₹300/cr"),
    ("exchange_txn", ("BFO", "FUT"), SX, date(2023, 5, 24), NONE, "₹0/cr"),
    ("exchange_txn", OPT_BSE, SX, date(2023, 5, 24), NONE, "₹500/cr"),
    ("exchange_txn", OPT_BSE, SX, date(2023, 11, 1), "₹500/cr", NONE),
    ("exchange_txn", OPT_BSE, SX, date(2024, 5, 13), NONE, "0.0495%"),
    ("exchange_txn", OPT_BSE, SX, date(2024, 10, 1), "0.0495%", "₹3250/cr"),
    ("exchange_txn", OPT_BSE, SX, date(2027, 1, 1), "₹3250/cr", "₹3550/cr"),
    ("exchange_txn", OPT_BSE, {"underlying": "SENSEX50"}, date(2024, 10, 1), NONE, "₹500/cr"),
    ("exchange_txn", OPT_BSE, {"underlying": STOCK}, date(2024, 10, 1), NONE, "₹500/cr"),
    ("dp_charge", ("NSE", "EQ"), {"product": "CNC"}, date(2024, 6, 1), "₹13.5", "₹13"),
    ("dp_charge", ("NSE", "EQ"), {"product": "CNC", "broker": "upstox"}, date(2024, 11, 1), NONE, "₹18.5"),
    ("dp_charge", ("BSE", "EQ"), {"product": "CNC", "broker": "upstox"}, date(2025, 3, 15), "₹18.5", "₹20"),
    ("brokerage", ("NSE", "EQ"), {"product": "CNC", "broker": "upstox"}, date(2025, 3, 15), NONE, "₹20"),
    ("brokerage", ("BSE", "EQ"), {"broker": "upstox"}, date(2025, 3, 15), NONE, "0.1%"),
]


@pytest.mark.parametrize(
    ("component", "market", "key", "first", "before", "after"),
    CHANGES,
    ids=[f"{c[0]}-{'-'.join(c[1])}-{'-'.join(map(str, c[2].values()))}-{c[3]}" for c in CHANGES],
)
def test_rates_change_on_the_effective_date(
    component: str, market: tuple[str, str], key: dict[str, Any], first: date, before: str, after: str
) -> None:
    for day, want in ((first - timedelta(1), before), (first, after), (first + timedelta(1), after)):
        if want == NONE:
            with pytest.raises(MissingRateError):
                rate(component, day, *market, **key)
        else:
            assert rate(component, day, *market, **key) == want, day


def test_every_change_in_the_schedule_is_in_the_list_above() -> None:
    """Every start date after the first day of history, per component and market, is a tested boundary."""
    tested = {(c[0], *c[1], c[3]) for c in CHANGES}
    in_file = {
        (r.component, r.exchange, r.segment, r.effective_from)
        for r in ROWS
        if r.effective_from != date(2022, 1, 1) and r.component != "gst"
    }
    # BSE derivatives share the statutory STT dates with NSE; both DP and Upstox rates are the same on NSE and BSE.
    same = {"NFO": "BFO", "BFO": "NFO", "NSE": "BSE", "BSE": "NSE"}
    missing = {k for k in in_file if k not in tested and (k[0], same[k[1]], *k[2:]) not in tested}
    assert missing == set()


def test_rates_that_did_not_change() -> None:
    for day in (date(2022, 1, 1), date(2024, 10, 1), DAY):
        assert rate("stt", day, "NSE", "EQ", "BUY", product="CNC") == "0.1%"
        assert rate("stt", day, "BSE", "EQ", "SELL", product="CNC") == "0.1%"
        assert rate("stt", day, "NSE", "EQ", "SELL") == "0.025%"
        assert rate("stt", day, "NSE", "EQ", "BUY") == "0%"
        assert rate("stt", day, "NFO", "OPT", "BUY", **Q) == "0%"
        assert rate("sebi_fee", day, "NFO", "OPT", **Q) == "₹10/cr"
        assert rate("stamp_duty", day, "NSE", "EQ", "BUY", product="CNC") == "0.015%"
        assert rate("stamp_duty", day, "NSE", "EQ", "BUY") == "0.003%"
        assert rate("stamp_duty", day, "NFO", "FUT", "BUY", **Q) == "0.002%"
        assert rate("stamp_duty", day, "NFO", "OPT", "BUY", **Q) == "0.003%"
        assert rate("stamp_duty", day, "NFO", "OPT", "SELL", **Q) == "0%"
        assert rate("ipft", day, "BSE", "EQ") == "₹0/cr"
        assert rate("ipft", day, "BFO", "FUT", **SX) == "₹0/cr"
        assert rate("ipft", day, "BFO", "OPT", **SX) == "₹0/cr"
        assert rate("brokerage", day, "NSE", "EQ", product="CNC") == "0%"
        assert rate("brokerage", day, "NSE", "EQ") == "0.03%"
        assert rate("brokerage", day, "NFO", "FUT", broker="upstox", **Q) == "0.05%"
        assert rate("brokerage", day, "NFO", "OPT", broker="upstox", **Q) == "₹20"
        for group in ("X", "XT", "Z", "ZP"):
            assert rate("exchange_txn", day, "BSE", "EQ", share_group=group) == "₹10000/cr"
        for group in ("SS", "ST"):
            assert rate("exchange_txn", day, "BSE", "EQ", share_group=group) == "₹100000/cr"
        for group in ("M", "MT", "TS", "MS"):
            assert rate("exchange_txn", day, "BSE", "EQ", share_group=group) == "₹275/cr"


@pytest.mark.parametrize(
    ("day", "gst"),
    [
        # Intraday buy of ₹2,50,000 at 0.00345 % = 8.625; brokerage 20; IPFT 0.01/cr = 0.00025; SEBI fee 0.25.
        (date(2022, 7, 17), "5.152545"),  # 18 % x (20 + 8.625 + 0.00025)
        (date(2022, 7, 18), "5.197545"),  # 18 % x (20 + 8.625 + 0.00025 + 0.25)
        (date(2022, 7, 19), "5.197545"),
    ],
)
@pytest.mark.parametrize("fut_broker", ["zerodha", "upstox"])
def test_gst_covers_the_sebi_fee_from_2022_07_18(day: date, gst: str, fut_broker: str) -> None:
    got = fill_charges(SCHEDULE, "zerodha", fill(day), order_turnover_before=D(0), require_verified=False)
    assert got.gst == D(gst)
    found = SCHEDULE.find(fut_broker, "NFO", "FUT", "gst", day, product="NRML", side="BUY")  # type: ignore[arg-type]
    assert ("sebi_fee" in (found.applies_to or ())) == (day >= date(2022, 7, 18))


def test_the_trade_date_is_the_ist_date() -> None:
    before = fill(ts=datetime(2024, 9, 30, 18, 29, tzinfo=UTC))  # 23:59 IST
    after = fill(ts=datetime(2024, 9, 30, 18, 30, tzinfo=UTC))  # 00:00 IST, 1 October
    assert (before.trade_date, after.trade_date) == (date(2024, 9, 30), date(2024, 10, 1))
    amounts = [
        fill_charges(SCHEDULE, "zerodha", f, order_turnover_before=D(0), require_verified=False).exchange_txn
        for f in (before, after)
    ]
    assert amounts == [D("8.05"), D("7.425")]  # 0.00322 % and 0.00297 % of ₹2,50,000


# ---------------------------------------------------------------- lookup


def find(rows: list[RateRow], **over: Any) -> RateRow:
    args: dict[str, Any] = {"exchange": "NSE", "segment": "EQ", "product": "CNC", "side": "BUY", **over}
    return Schedule(rows).find(
        args.pop("broker", "zerodha"),
        args.pop("exchange"),
        args.pop("segment"),
        "exchange_txn",
        args.pop("on", DAY),
        **args,
    )


def test_the_most_specific_row_wins() -> None:
    anything, product = row(), row(product="CNC")
    assert find([anything, product]) is product
    assert find([product, anything], product="MIS") is anything
    group = row(**BSE, share_group="A")
    assert find([row(**BSE), group], exchange="BSE", share_group="A") is group
    assert find([row(**BSE), group], exchange="BSE", share_group="B").share_group is None
    sensex = row(**OPT, underlying="SENSEX")
    both = row(**OPT, underlying="SENSEX", product="NRML")
    option = {"exchange": "BFO", "segment": "OPT", "product": "NRML", "underlying": "SENSEX"}
    assert find([row(**OPT), sensex], **option) is sensex
    assert find([row(**OPT), sensex, row(**OPT, product="NRML"), both], **option) is both


@pytest.mark.parametrize(
    "rows",
    [
        [row(rate=D("0.1")), row(rate=D("0.2"), effective_from=date(2023, 1, 1))],
        [row(), row(side="buy")],
        [row(), row(basis="per_crore")],
        [row(**BSE, share_group="A"), row(**BSE, product="CNC")],  # neither is more specific than the other
    ],
    ids=["overlapping dates", "side both and buy", "two bases", "group against product"],
)
def test_equally_specific_rows_are_an_error(rows: list[RateRow]) -> None:
    exchange = rows[0].exchange
    with pytest.raises(AmbiguousRateError, match=f"zerodha {exchange} EQ .*on 2026-10-15"):
        find(rows, exchange=exchange, share_group="A" if exchange == "BSE" else None)


def test_a_missing_rate_names_the_key_and_the_date() -> None:
    with pytest.raises(
        MissingRateError,
        match=r"^no rate for exchange_txn zerodha BFO OPT SELL product=NRML underlying=SENSEX on 2024-01-15$",
    ):
        rate("exchange_txn", date(2024, 1, 15), "BFO", "OPT", **SX)


@pytest.mark.parametrize("underlying", [STOCK, "SENSEX", "BANKEX", "SENSEX50"])
def test_a_bse_option_never_takes_another_underlyings_rate(underlying: str) -> None:
    others = [r for r in ROWS if r.underlying != underlying]
    with pytest.raises(MissingRateError):
        Schedule(others).find(
            "zerodha",
            "BFO",
            "OPT",
            "exchange_txn",
            DAY,
            product="NRML",
            side="BUY",
            underlying=underlying,
        )
    with pytest.raises(MissingRateError):  # nor does an index or a share the table doesn't know
        rate("exchange_txn", DAY, "BFO", "OPT", underlying="RELIANCE")


@pytest.mark.parametrize(
    ("trade", "component"),
    [
        (fill(date(2022, 11, 30), exchange="BSE", share_group="A"), "exchange_txn"),
        (fill(date(2022, 11, 30), exchange="BSE", share_group="IF"), "exchange_txn"),
        (fill(date(2021, 12, 31)), "brokerage"),
    ],
)
def test_a_fill_with_a_missing_rate_is_refused(trade: Fill, component: str) -> None:
    with pytest.raises(MissingRateError, match=f"no rate for {component}"):
        fill_charges(SCHEDULE, "zerodha", trade, order_turnover_before=D(0), require_verified=False)


@pytest.mark.parametrize(
    "component", ["brokerage", "stt", "exchange_txn", "sebi_fee", "stamp_duty", "gst", "ipft"]
)
def test_every_component_is_required(component: str) -> None:
    without = Schedule([r for r in ROWS if r.component != component])
    with pytest.raises(MissingRateError, match=f"no rate for {component}"):
        fill_charges(without, "zerodha", fill(), order_turnover_before=D(0), require_verified=False)


def test_sim_has_no_cost_profile() -> None:
    with pytest.raises(CostError, match="broker 'sim'"):
        fill_charges(SCHEDULE, "sim", fill(), order_turnover_before=D(0), require_verified=False)  # type: ignore[arg-type]


# ---------------------------------------------------------------- brokerage per order


def brokerage(f: Fill, before: str, broker: Any = "zerodha") -> Decimal:
    return fill_charges(
        SCHEDULE, broker, f, order_turnover_before=D(before), require_verified=False
    ).brokerage


def test_brokerage_cap() -> None:
    """0.03 % reaches ₹20 at a turnover of ₹66,666.67."""
    assert brokerage(fill(qty=1, price=D("66666.00")), "0") == D("19.9998")
    assert brokerage(fill(qty=1, price=D("66667.00")), "0") == D(20)
    assert brokerage(fill(qty=1, price=D("1000.00")), "66000") == D("0.2")  # 19.80 is already charged
    assert brokerage(fill(qty=1, price=D("1000.00")), "66667") == 0  # the cap is already reached


@pytest.mark.parametrize(
    ("broker", "over"),
    [
        ("zerodha", {}),
        ("upstox", {}),
        ("zerodha", {"exchange": "NFO", "segment": "OPT", "underlying": "NIFTY"}),
        ("upstox", {"exchange": "NFO", "segment": "FUT", "underlying": "NIFTY"}),
        ("upstox", {"product": "CNC"}),
    ],
)
def test_an_orders_charges_do_not_depend_on_how_it_was_filled(broker: Any, over: dict[str, Any]) -> None:
    """Property: any split of an order's quantity into fills costs exactly what one fill costs."""
    rng = random.Random(42)
    for _ in range(200):
        qty, price = rng.randint(1, 5000), D(rng.randint(5, 500_000)) / 100
        cuts = sorted(rng.sample(range(1, qty), min(qty - 1, rng.randint(0, 9))))
        parts = [b - a for a, b in zip([0, *cuts], [*cuts, qty], strict=True)]
        whole = [fill(qty=qty, price=price, **over)]
        split = [fill(qty=n, price=price, **over) for n in parts]
        one, many = (contract_note(SCHEDULE, broker, DAY, f, require_verified=False) for f in (whole, split))
        assert one.contracts == many.contracts
        assert one.total == many.total
        assert all(amount >= 0 for c in many.fills for amount in (c.brokerage, c.gst))


def test_order_turnover_before_must_be_a_decimal_of_zero_or_more() -> None:
    for bad in (D(-1), D("Infinity"), D("-Infinity"), D("NaN"), D("sNaN"), 0.0, 0):
        with pytest.raises(CostError, match="order_turnover_before"):
            fill_charges(SCHEDULE, "zerodha", fill(), order_turnover_before=bad, require_verified=False)  # type: ignore[arg-type]


# ---------------------------------------------------------------- verified gate, exercise, DP charge


def signed_off(rows: list[RateRow], but: str | None = None) -> Schedule:
    return Schedule([r.model_copy(update={"verified": r.component != but}) for r in rows])


SELL: dict[str, Any] = {"product": "CNC", "side": "SELL", "scrip": "INE1"}


@pytest.mark.parametrize(
    "component",
    ["brokerage", "stt", "exchange_txn", "sebi_fee", "stamp_duty", "gst", "ipft", "dp_charge"],
)
def test_one_unverified_rate_stops_a_verified_run(component: str) -> None:
    trades = [fill(**SELL)]
    assert contract_note(signed_off(ROWS), "zerodha", DAY, trades, require_verified=True)
    partly = signed_off(ROWS, but=component)
    with pytest.raises(UnverifiedRateError, match=component):
        contract_note(partly, "zerodha", DAY, trades, require_verified=True)
    assert contract_note(partly, "zerodha", DAY, trades, require_verified=False)


def test_require_verified_has_no_default() -> None:
    with pytest.raises(TypeError, match="require_verified"):
        fill_charges(SCHEDULE, "zerodha", fill(), order_turnover_before=D(0))  # type: ignore[call-arg]
    with pytest.raises(TypeError, match="require_verified"):
        contract_note(SCHEDULE, "zerodha", DAY, [])  # type: ignore[call-arg]
    with pytest.raises(TypeError, match="require_verified"):
        exercise_charges(SCHEDULE, "zerodha", exercise(DAY))  # type: ignore[call-arg]


def exercise(day: date, **over: Any) -> Exercise:
    base: dict[str, Any] = {
        "exchange": "NFO",
        "product": "NRML",
        "instrument_id": 9,
        "underlying": "NIFTY",
        "qty": 50,
        "intrinsic": D("50.00"),
        "trade_date": day,
    }
    return Exercise(**{**base, **over})


def test_exercise_pays_stt_on_intrinsic_value_only() -> None:
    """Zerodha's own example: 50 units, ₹50 in the money, 0.15 % of ₹2,500 = ₹3.75, printed as ₹4."""
    got = exercise_charges(SCHEDULE, "zerodha", exercise(DAY), require_verified=False)
    assert got == Charges(stt=D("3.75"))
    old = exercise_charges(SCHEDULE, "upstox", exercise(date(2026, 3, 31)), require_verified=False)
    assert old.stt == D("3.125")  # 0.125 %
    note = contract_note(SCHEDULE, "zerodha", DAY, [], [exercise(DAY)], require_verified=False)
    assert note.total == Charges(stt=D(4))
    with pytest.raises(UnverifiedRateError):
        exercise_charges(SCHEDULE, "zerodha", exercise(DAY), require_verified=True)


@pytest.mark.parametrize(
    ("exchange", "underlying"),
    [
        ("NFO", STOCK),
        ("NFO", "RELIANCE"),
        ("BFO", STOCK),
        ("BFO", "RELIANCE"),
        ("NFO", "SENSEX"),  # an index, but not on this exchange
        ("NFO", "NIFTYNEW"),  # an index nobody has confirmed
    ],
)
def test_exercise_is_refused_unless_it_is_a_known_cash_settled_index(exchange: str, underlying: str) -> None:
    trade = exercise(date(2026, 10, 27), exchange=exchange, underlying=underlying, qty=500, intrinsic=D(10))
    for broker in ("zerodha", "upstox"):
        with pytest.raises(costs.SettlementError, match="physical settlement is not modelled"):
            exercise_charges(SCHEDULE, broker, trade, require_verified=False)  # type: ignore[arg-type]
        with pytest.raises(costs.SettlementError, match=underlying):
            contract_note(SCHEDULE, broker, trade.trade_date, [], [trade], require_verified=False)  # type: ignore[arg-type]


@pytest.mark.parametrize(
    ("exchange", "underlying"),
    [("NFO", u) for u in ("NIFTY", "BANKNIFTY", "FINNIFTY", "MIDCPNIFTY", "NIFTYNXT50")]
    + [("BFO", u) for u in ("SENSEX", "BANKEX", "SENSEX50")],
)
def test_index_options_can_be_exercised(exchange: str, underlying: str) -> None:
    trade = exercise(DAY, exchange=exchange, underlying=underlying)
    assert exercise_charges(SCHEDULE, "zerodha", trade, require_verified=False).stt == D("3.75")


def test_dp_charge_carries_gst_only_if_the_gst_row_lists_it() -> None:
    rows = [
        r.model_copy(update={"applies_to": tuple(c for c in r.applies_to if c != "dp_charge")})
        if r.applies_to
        else r
        for r in ROWS
    ]
    note = contract_note(Schedule(rows), "zerodha", DAY, [fill(**SELL)], require_verified=False)
    assert [(d.charge, d.gst, d.total) for d in note.dp_charges] == [(D(13), D(0), D(13))]


def test_dp_charge_is_once_per_scrip_per_day_and_apart_from_the_total() -> None:
    trades = [
        fill(**SELL, order_id="a"),
        fill(**SELL, order_id="b"),
        fill(**SELL, order_id="c", exchange="BSE", share_group="A", instrument_id=2),
        fill(product="CNC", side="SELL", scrip="INE2", order_id="d", instrument_id=3),
        fill(product="CNC", side="BUY", order_id="e", instrument_id=4),
        fill(side="SELL", order_id="f", instrument_id=5),
    ]
    note = contract_note(SCHEDULE, "zerodha", DAY, trades, require_verified=False)
    assert [(d.scrip, d.charge, d.gst) for d in note.dp_charges] == [
        ("INE1", D(13), D("2.34")),
        ("INE2", D(13), D("2.34")),
    ]
    assert note.dp_charges[0].total == D("15.34")  # the figure on Zerodha's charges page
    free = Schedule([r.model_copy(update={"rate": D(0)}) if r.component == "dp_charge" else r for r in ROWS])
    assert contract_note(free, "zerodha", DAY, trades, require_verified=False).total == note.total


def test_dp_charge_that_differs_between_exchanges_is_an_error() -> None:
    rows = [
        r.model_copy(update={"rate": D(99)}) if (r.component, r.exchange) == ("dp_charge", "BSE") else r
        for r in ROWS
    ]
    trades = [fill(**SELL), fill(**SELL, order_id="b", exchange="BSE", share_group="A", instrument_id=2)]
    with pytest.raises(CostError, match="differs between NSE and BSE"):
        contract_note(Schedule(rows), "zerodha", DAY, trades, require_verified=False)


# ---------------------------------------------------------------- contract-note step


def test_rounding_per_contract_and_in_the_total() -> None:
    """Three futures contracts, each a sell of ₹5,000 on 2026-10-15.

    STT 0.05 % = 2.50 -> 3 each, so 9 in the total (not 7.50 -> 8).
    SEBI fee 10/cr = 0.005 -> 0.01 each, but the day's 0.015 -> 0.02 (not 0.03).
    """
    fut: dict[str, Any] = {"exchange": "NFO", "segment": "FUT", "product": "NRML", "underlying": "NIFTY"}
    trades = [
        fill(**fut, side="SELL", instrument_id=n, order_id=str(n), qty=1, price=D(5000)) for n in (3, 1, 2)
    ]
    note = contract_note(SCHEDULE, "zerodha", DAY, trades, require_verified=False)
    assert [c.instrument_id for c in note.contracts] == [1, 2, 3]
    assert [(c.rounded.stt, c.rounded.sebi_fee) for c in note.contracts] == [(D(3), D("0.01"))] * 3
    assert (note.total.stt, note.total.sebi_fee) == (D(9), D("0.02"))


def test_two_products_in_one_share_are_two_contracts() -> None:
    trades = [fill(order_id="a"), fill(order_id="b", product="CNC")]
    note = contract_note(SCHEDULE, "zerodha", DAY, trades, require_verified=False)
    assert [(c.product, c.rounded.stt) for c in note.contracts] == [("CNC", D(250)), ("MIS", D(0))]


def test_brokerage_goes_to_an_orders_fills_in_time_order() -> None:
    late = fill(ts=datetime(2026, 10, 15, 6, 0, tzinfo=UTC))
    note = contract_note(SCHEDULE, "zerodha", DAY, [late, fill()], require_verified=False)
    assert [c.brokerage for c in note.fills] == [D(0), D(20)]  # in the order given


@pytest.mark.parametrize("over", [{"side": "SELL"}, {"instrument_id": 2}, {"product": "CNC"}])
def test_an_order_is_one_contract_product_and_side(over: dict[str, Any]) -> None:
    with pytest.raises(CostError, match="order o1"):
        contract_note(
            SCHEDULE, "zerodha", DAY, [fill(), fill(**{"scrip": "INE1", **over})], require_verified=False
        )


def test_an_empty_day_costs_nothing() -> None:
    note = contract_note(SCHEDULE, "zerodha", DAY, [], require_verified=True)
    assert (note.total, note.contracts, note.dp_charges) == (Charges(), (), ())


def test_large_amounts_stay_exact() -> None:
    f = fill(product="CNC", qty=987_654_321, price=D("12345678.9123"))
    got = fill_charges(SCHEDULE, "zerodha", f, order_turnover_before=D(0), require_verified=False)
    paise = 123_456_789_123 * 987_654_321  # integers: turnover in 1/10,000 ₹
    assert int(got.stt.scaleb(7)) == paise
    assert got.stt.scaleb(7) == paise


@pytest.mark.parametrize(
    "over",
    [
        {"price": 2500.0},
        {"price": "2500"},
        {"price": D("NaN")},
        {"price": D(0)},
        {"qty": 0},
        {"qty": True},
        {"ts": datetime(2026, 10, 15, 10, 0)},  # noqa: DTZ001 (a naive time is what's refused)
        {"exchange": "NFO"},
        {"product": "NRML"},
        {"exchange": "BSE"},  # no share group
        {"share_group": "A"},
        {"underlying": "NIFTY"},
        {"exchange": "NFO", "segment": "FUT"},  # no underlying
        {"product": "CNC", "side": "SELL"},  # no scrip
        {"exchange": "BSE", "share_group": "a"},
    ],
)
def test_bad_fills_are_refused(over: dict[str, Any]) -> None:
    with pytest.raises(ValidationError):
        fill(**over)


# ---------------------------------------------------------------- rate rows and schedule.csv


@pytest.mark.parametrize(
    ("over", "problem"),
    [
        ({**BSE, "share_group": ""}, "'' must be upper case"),
        ({**BSE, "share_group": "a"}, "'a' must be upper case"),
        ({**BSE, "share_group": " A"}, "' A' must be upper case"),
        ({**OPT, "underlying": ""}, "'' must be upper case"),
        ({**OPT, "underlying": "Sensex"}, "'Sensex' must be upper case"),
        ({**OPT, "underlying": "SENSEX\t"}, "'SENSEX\\\\t' must be upper case"),
        (
            {"component": "gst", "basis": "pct_of_components", "applies_to": ("ipft", "ipft")},
            "duplicate names",
        ),
        ({"component": "gst", "basis": "pct_of_components", "applies_to": ("gst",)}, "not charged on itself"),
        ({"component": "gst", "basis": "pct_of_components"}, "names the components"),
        ({"applies_to": ("ipft",)}, "names the components"),
        ({"component": "gst"}, "only gst"),
        ({"share_group": "A"}, "BSE equity only"),
        ({"underlying": "NIFTY"}, "futures and options only"),
        ({"exchange": "NFO"}, "not traded on NFO"),
        ({"product": "NRML"}, "not used in EQ"),
        ({**OPT, "basis": "pct_turnover"}, "use pct_premium"),
        ({"basis": "pct_premium"}, "for options"),
        ({**OPT, "basis": "pct_intrinsic"}, "exercised options"),
        ({"basis": "flat_per_order"}, "only brokerage"),
        ({"component": "dp_charge", "basis": "flat_per_scrip_day"}, "CNC sells"),
        ({"cap": D(20)}, "has a cap"),
        ({"component": "brokerage", "cap": D(0)}, "greater than 0"),
        ({"rate": D("-0.1")}, "greater than or equal to 0"),
        ({"rate": D("NaN")}, "finite"),
        ({"rate": 0.001}, "not a float"),
        ({"rate": D("0.00000000001")}, "10 decimal places"),
        ({"rate": D("1.5")}, "is a fraction"),
        ({"effective_to": date(2021, 12, 31)}, "before effective_from"),
        ({"source_url": ""}, "source_url"),
        ({"broker": "sim"}, "broker"),
    ],
)
def test_bad_rate_rows_are_refused(over: dict[str, Any], problem: str) -> None:
    with pytest.raises(ValidationError, match=problem):
        row(**over)


@pytest.mark.parametrize(
    "pair",
    [
        [row(effective_to=date(2023, 1, 1)), row(effective_from=date(2023, 1, 1))],  # both cover one day
        [row(), row(effective_from=date(2024, 1, 1), effective_to=date(2024, 1, 1))],
        [row(), row(basis="per_crore", rate=D(10))],  # only the basis differs
        [row(side="sell"), row()],
        [row(), row()],
    ],
    ids=["last day", "inside", "basis", "side both", "duplicate"],
)
def test_overlapping_rows_are_refused(pair: list[RateRow]) -> None:
    for rows in (pair, pair[::-1]):
        with pytest.raises(ScheduleError, match="overlapping rows for one key"):
            check_overlaps(rows)


def test_rows_that_do_not_overlap() -> None:
    check_overlaps([row(effective_to=date(2022, 12, 31)), row(effective_from=date(2023, 1, 1))])
    check_overlaps([row(side="buy"), row(side="sell")])
    check_overlaps([row(), row(product="CNC"), row(broker="upstox"), row(component="ipft")])
    stt = {**OPT, "component": "stt", "side": "buy"}
    check_overlaps([row(**stt), row(**{**stt, "basis": "pct_intrinsic"})])  # a fill and an exercise
    with pytest.raises(ScheduleError):
        check_overlaps([row(**{**stt, "basis": "pct_intrinsic"})] * 2)


def test_schedule_csv() -> None:
    check_overlaps(ROWS)
    assert not any(r.verified for r in ROWS)
    # No broker's page dates its brokerage, and every such row says so.
    assert {r.effective_from for r in ROWS if r.component == "brokerage" and not r.note} == set()
    hosts = {str(r.source_url).split("/")[2] for r in ROWS}
    assert not any("nseindia" in h or "bseindia" in h for h in hosts)


def terms(*ignore: str, **where: Any) -> list[tuple[str, ...]]:
    """What the matching rows charge, sorted: every field but the source, the note and `ignore`."""
    names = [n for n in CSV_COLUMNS if n not in {"source_url", "note", *ignore}]
    return sorted(
        tuple(str(getattr(r, n)) for n in names)
        for r in ROWS
        if all(getattr(r, k) in (v if isinstance(v, tuple) else (v,)) for k, v in where.items())
    )


@pytest.mark.parametrize("component", ["stt", "exchange_txn", "sebi_fee", "stamp_duty", "gst", "ipft"])
def test_taxes_and_exchange_charges_are_the_same_at_both_brokers(component: str) -> None:
    zerodha = terms("broker", component=component, broker="zerodha")
    assert zerodha
    assert zerodha == terms("broker", component=component, broker="upstox")


@pytest.mark.parametrize("component", ["stt", "stamp_duty", "sebi_fee", "gst", "brokerage", "dp_charge"])
@pytest.mark.parametrize(("nse", "bse"), [("NSE", "BSE"), ("NFO", "BFO")])
def test_all_but_the_exchanges_own_charges_are_the_same_on_nse_and_bse(
    component: str, nse: str, bse: str
) -> None:
    on_nse = terms("exchange", component=component, exchange=nse)
    assert on_nse or (component, nse) == ("dp_charge", "NFO")
    assert on_nse == terms("exchange", component=component, exchange=bse)


@pytest.mark.parametrize("component", ["sebi_fee", "gst"])
def test_the_sebi_fee_and_gst_are_the_same_in_every_segment(component: str) -> None:
    per_segment = [terms("exchange", "segment", component=component, segment=s) for s in ("EQ", "FUT", "OPT")]
    assert per_segment[0]
    assert per_segment[0] == per_segment[1] == per_segment[2]


def test_bankex_options_cost_what_sensex_options_cost() -> None:
    sensex = terms("underlying", underlying="SENSEX")
    assert sensex
    assert sensex == terms("underlying", underlying="BANKEX")


@pytest.mark.parametrize(
    "family",
    [
        ("A", "B", "E", "F", "FC", "G", "GC", "W", "T"),
        ("NS", "NT"),
        ("X", "XT", "Z", "ZP"),
        ("SS", "ST"),
        ("M", "MT", "TS", "MS"),
    ],
    ids=lambda f: f[0],
)
def test_each_bse_share_group_family_has_one_set_of_rates(family: tuple[str, ...]) -> None:
    first = terms("share_group", share_group=family[0])
    assert first
    for group in family[1:]:
        assert terms("share_group", share_group=group) == first, group


def test_ns_and_nt_join_the_main_groups_in_2027() -> None:
    new = {"effective_from": date(2027, 1, 1)}
    assert terms("share_group", share_group="NS") == terms("share_group", share_group="A", **new)


def test_weak_sources_carry_a_note() -> None:
    teamlease = [r for r in ROWS if "teamleaseregtech" in r.source_url]
    assert teamlease
    for r in teamlease:
        assert "secondary source" in (r.note or ""), r
    old_groups = [r for r in ROWS if r.share_group in ("X", "XT", "Z", "ZP")]
    assert old_groups
    for r in old_groups:
        assert "start date" in (r.note or ""), r


def test_upstox_dp_charge_is_a_gap_in_october_2024() -> None:
    """Upstox's notice starts its own charges on 1 November 2024 (owner, 2026-12-26 (M4.2))."""
    for exchange in ("NSE", "BSE"):
        for day in (date(2024, 10, 1), date(2024, 10, 31)):
            with pytest.raises(MissingRateError, match=f"dp_charge upstox {exchange} EQ .* on {day}"):
                rate("dp_charge", day, exchange, "EQ", product="CNC", broker="upstox")
    dp = [r for r in ROWS if r.component == "dp_charge" and r.rate == D("18.50")]
    assert len(dp) == 2
    assert all("2024-11-01" in (r.note or "") for r in dp)


def test_rows_that_overreach_their_notice_say_so() -> None:
    """₹375 is charged on BSE-exclusive scrips too, though the notice leaves them out (owner, 2026-12-26 (M4.2))."""
    rows = [r for r in ROWS if r.rate == 375 and r.share_group not in ("A", "B")]
    assert {r.share_group for r in rows} == {"E", "F", "FC", "G", "GC", "W", "T"}
    assert all("BSE-exclusive scrips are charged this too" in (r.note or "") for r in rows)


def test_the_only_gaps_between_two_rates_are_the_known_ones() -> None:
    groups: dict[tuple[object, ...], list[RateRow]] = defaultdict(list)
    for r in ROWS:
        groups[
            (
                r.broker,
                r.exchange,
                r.segment,
                r.product,
                r.component,
                r.side,
                r.share_group,
                r.underlying,
                r.is_exercise,
            )
        ].append(r)
    gaps, ended = set(), []
    for group in groups.values():
        group.sort(key=lambda r: r.effective_from)
        for a, b in pairwise(group):
            assert a.effective_to is not None
            if b.effective_from != a.effective_to + timedelta(1):
                gaps.add((a.underlying, a.effective_to, b.effective_from))
        if group[-1].effective_to is not None:
            ended.append(group[-1])
    assert gaps == {(u, date(2023, 10, 31), date(2024, 5, 13)) for u in ("SENSEX", "BANKEX")}
    assert ended == []


@pytest.mark.parametrize("day", [date(2025, 3, 15), date(2026, 2, 28), DAY, date(2027, 1, 1)])
def test_every_market_can_be_costed_since_march_2025(day: date) -> None:
    markets: list[dict[str, Any]] = [{"product": p, "scrip": "INE1"} for p in ("CNC", "MIS")]
    markets += [
        {**m, "exchange": "BSE", "share_group": g}
        for m in markets
        for g in (
            "A",
            "B",
            "E",
            "F",
            "FC",
            "G",
            "GC",
            "W",
            "T",
            "X",
            "XT",
            "Z",
            "ZP",
            "SS",
            "ST",
            "M",
            "MT",
            "TS",
            "MS",
        )
    ]
    for product in ("NRML", "MIS"):
        for segment in ("FUT", "OPT"):
            markets += [
                {"product": product, "segment": segment, "exchange": ex, "underlying": u}
                for ex, u in [("NFO", "NIFTY"), ("NFO", STOCK)]
                + [("BFO", u) for u in ("SENSEX", "BANKEX", "SENSEX50", STOCK)]
            ]
    for market in markets:
        for side in ("BUY", "SELL"):
            for broker in ("zerodha", "upstox"):
                note = contract_note(
                    SCHEDULE,
                    broker,  # type: ignore[arg-type]
                    day,
                    [fill(day, **market, side=side)],
                    require_verified=False,
                )
                assert note.total.total > 0


def as_csv(*rows: str, header: str = ",".join(CSV_COLUMNS)) -> str:
    return "\n".join([header, *rows]) + "\n"


def cells(**over: str) -> str:
    base = {
        "broker": "zerodha",
        "exchange": "NSE",
        "segment": "EQ",
        "component": "ipft",
        "basis": "per_crore",
        "side": "both",
        "rate": "10",
        "effective_from": "2022-01-01",
        "source_url": "https://example.test/",
    }
    return ",".join({**base, **over}.get(c, "") for c in CSV_COLUMNS)


def test_csv_parsing() -> None:
    assert parse_csv(as_csv(cells()))[0].product is None
    with pytest.raises(ScheduleError, match="line 3: rate"):
        parse_csv(as_csv(cells(), cells(rate="0.1%")))
    with pytest.raises(ScheduleError, match=r"line 2: .*duplicate names in applies_to"):
        parse_csv(
            as_csv(cells(component="gst", basis="pct_of_components", rate="0.18", applies_to="ipft;ipft"))
        )
    with pytest.raises(ScheduleError, match="line 2: share_group: ' ' must be upper case"):
        parse_csv(as_csv(cells(exchange="BSE", share_group=" ")))
    with pytest.raises(ScheduleError, match="line 2: wrong number of cells"):
        parse_csv(as_csv(cells() + ",extra"))
    with pytest.raises(ScheduleError, match="exactly the columns"):
        parse_csv(as_csv(header="broker,rate"))


def test_no_rate_is_written_in_code() -> None:
    """Rates live in schedule.csv. The only numbers in the package are structure and the rounding rule."""
    allowed = {0, 1, -1, 2, 7, 200, 10, 4, 18, "0.01"}  # digits, precision, field sizes, one paisa
    for path in Path(costs.__file__).parent.glob("*.py"):
        for node in ast.walk(ast.parse(path.read_text())):
            if isinstance(node, ast.Constant) and not isinstance(node.value, bool):
                v = node.value
                numeric = isinstance(v, int | float) or (isinstance(v, str) and v.replace(".", "").isdigit())
                assert not numeric or v in allowed, f"{path.name}:{node.lineno}: {v!r}"
