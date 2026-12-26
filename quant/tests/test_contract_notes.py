"""M4.2: five contract notes worked by hand from the published rates (not from the engine's output).

Conventions: 1 crore = 1,00,00,000 (1e7). STT and stamp duty round to the rupee per contract, half up; every
other component rounds to the paisa (owner, 2026-12-26 (M4.2), provisional until checked against a real note).
GST is 18 % of the unrounded brokerage + exchange charge + SEBI fee + IPFT.
"""

from __future__ import annotations

from datetime import UTC, date, datetime, timedelta
from decimal import Decimal
from typing import Any

import pytest

from vyuha_quant.costs import Broker, Charges, Fill, Schedule, contract_note, read_csv

SCHEDULE = Schedule(read_csv())


def fill(day: date, qty: int, price: str, side: str, **over: Any) -> Fill:
    base: dict[str, Any] = {
        "order_id": f"order-{side}",
        "exchange": "NSE",
        "segment": "EQ",
        "product": "CNC",
        "side": side,
        "instrument_id": 1,
        "scrip": "INE000000001",
        "qty": qty,
        "price": Decimal(price),
        "ts": datetime(day.year, day.month, day.day, 5, 0, tzinfo=UTC),  # 10:30 IST
    }
    return Fill(**{**base, **over})


def charges(**amounts: str) -> Charges:
    return Charges(**{k: Decimal(v) for k, v in amounts.items()})


def check(broker: Broker, day: date, fills: list[Fill], expected: Charges, total: str) -> None:
    note = contract_note(SCHEDULE, broker, day, fills, require_verified=False)
    assert note.total == expected
    assert note.total.total == Decimal(total)
    # One contract, so its line is the whole note.
    assert [line.rounded for line in note.contracts] == [expected]


def test_note_1_equity_delivery_nse_zerodha() -> None:
    """Buy 100 at 2,500.00 on 2026-10-15. Turnover 2,50,000.

    brokerage  delivery is free                                       0.00
    STT        0.1 %      x 2,50,000             = 250.00          250
    exchange   306.99/cr  x 2,50,000             =   7.67475         7.67
    SEBI       10/cr      x 2,50,000             =   0.25            0.25
    stamp      0.015 %    x 2,50,000 (buy)       =  37.50           38       (half up)
    IPFT       0.01/cr    x 2,50,000             =   0.00025         0.00
    GST        18 % x (0 + 7.67475 + 0.25 + 0.00025 = 7.925) = 1.4265   1.43
    total      250 + 7.67 + 0.25 + 38 + 0.00 + 1.43                297.35
    """
    day = date(2026, 10, 15)
    expected = charges(stt="250", exchange_txn="7.67", sebi_fee="0.25", stamp_duty="38", gst="1.43")
    check("zerodha", day, [fill(day, 100, "2500.00", "BUY")], expected, "297.35")


def test_note_2_equity_intraday_bse_zerodha_with_three_fills_in_the_sell_order() -> None:
    """Group A share on 2026-10-15. Buy 200 at 1,500.50 = 3,00,100.
    Sell 50 at 1,510.00 + 100 at 1,510.25 + 50 at 1,511.00 = 75,500 + 1,51,025 + 75,550 = 3,02,075.
    Turnover 6,02,175.

    brokerage  buy: 0.03 % = 90.03, capped at 20; sell: 0.03 % = 90.6225, capped at 20 (one order)   40.00
    STT        0.025 %   x 3,02,075 (sell)       =  75.51875        76
    exchange   375/cr    x 6,02,175              =  22.5815625      22.58
    SEBI       10/cr     x 6,02,175              =   0.602175        0.60
    stamp      0.003 %   x 3,00,100 (buy)        =   9.003           9
    IPFT       nil on BSE                                             0.00
    GST        18 % x (40 + 22.5815625 + 0.602175 = 63.1837375) = 11.37307275   11.37
    total      40 + 76 + 22.58 + 0.60 + 9 + 11.37                  159.55
    """
    day = date(2026, 10, 15)
    bse: dict[str, Any] = {"exchange": "BSE", "product": "MIS", "share_group": "A"}
    fills = [
        fill(day, 200, "1500.50", "BUY", **bse),
        fill(day, 50, "1510.00", "SELL", **bse),
        fill(day, 100, "1510.25", "SELL", **bse),
        fill(day, 50, "1511.00", "SELL", **bse),
    ]
    expected = charges(
        brokerage="40", stt="76", exchange_txn="22.58", sebi_fee="0.60", stamp_duty="9", gst="11.37"
    )
    check("zerodha", day, fills, expected, "159.55")


def test_note_3_futures_nse_upstox() -> None:
    """Index futures on 2025-06-10. Buy 75 at 25,000.00 = 18,75,000; sell 75 at 25,120.40 = 18,84,030.
    Turnover 37,59,030.

    brokerage  0.05 % is 937.50 and 942.015, each capped at 20                                       40.00
    STT        0.02 %    x 18,84,030 (sell)      = 376.806         377
    exchange   0.00173 % x 37,59,030             =  65.031219       65.03
    SEBI       10/cr     x 37,59,030             =   3.75903         3.76
    stamp      0.002 %   x 18,75,000 (buy)       =  37.50           38       (half up)
    IPFT       10/cr     x 37,59,030             =   3.75903         3.76
    GST        18 % x (40 + 65.031219 + 3.75903 + 3.75903 = 112.549279) = 20.25887022   20.26
    total      40 + 377 + 65.03 + 3.76 + 38 + 3.76 + 20.26         547.81
    """
    day = date(2025, 6, 10)
    fut: dict[str, Any] = {"exchange": "NFO", "segment": "FUT", "product": "NRML", "underlying": "NIFTY"}
    fills = [fill(day, 75, "25000.00", "BUY", **fut), fill(day, 75, "25120.40", "SELL", **fut)]
    expected = charges(
        brokerage="40",
        stt="377",
        exchange_txn="65.03",
        sebi_fee="3.76",
        stamp_duty="38",
        ipft="3.76",
        gst="20.26",
    )
    check("upstox", day, fills, expected, "547.81")


def test_note_4_options_buy_bse_zerodha() -> None:
    """SENSEX option on 2026-12-15. Buy 40 at 312.35. Premium 12,494.

    brokerage  flat per order                                         20.00
    STT        buyers pay none                                         0
    exchange   3,250/cr  x 12,494                =   4.06055          4.06
    SEBI       10/cr     x 12,494                =   0.012494         0.01
    stamp      0.003 %   x 12,494 (buy)          =   0.37482          0
    IPFT       nil on BSE                                              0.00
    GST        18 % x (20 + 4.06055 + 0.012494 = 24.073044) = 4.33314792   4.33
    total      20 + 4.06 + 0.01 + 4.33                                28.40
    """
    day = date(2026, 12, 15)
    opt: dict[str, Any] = {"exchange": "BFO", "segment": "OPT", "product": "NRML", "underlying": "SENSEX"}
    expected = charges(brokerage="20", exchange_txn="4.06", sebi_fee="0.01", gst="4.33")
    check("zerodha", day, [fill(day, 40, "312.35", "BUY", **opt)], expected, "28.40")


def test_note_5_options_sell_nse_zerodha_with_three_fills_in_one_order() -> None:
    """Index option on 2023-06-15. Sell 50 at 120.50 + 50 at 120.45 + 50 at 120.40
    = 6,025 + 6,022.50 + 6,020. Premium 18,067.50.

    brokerage  flat per order, not per fill                           20.00
    STT        0.0625 %  x 18,067.50 (sell)      =  11.2921875       11
    exchange   0.05 %    x 18,067.50             =   9.03375          9.03
    SEBI       10/cr     x 18,067.50             =   0.0180675        0.02
    stamp      sellers pay none                                        0
    IPFT       50/cr     x 18,067.50             =   0.0903375        0.09
    GST        18 % x (20 + 9.03375 + 0.0180675 + 0.0903375 = 29.142155) = 5.2455879   5.25
    total      20 + 11 + 9.03 + 0.02 + 0.09 + 5.25                    45.39
    """
    day = date(2023, 6, 15)
    opt: dict[str, Any] = {"exchange": "NFO", "segment": "OPT", "product": "MIS", "underlying": "NIFTY"}
    fills = [fill(day, 50, p, "SELL", **opt) for p in ("120.50", "120.45", "120.40")]
    fills = [f.model_copy(update={"ts": f.ts + timedelta(seconds=n)}) for n, f in enumerate(fills)]
    expected = charges(
        brokerage="20", stt="11", exchange_txn="9.03", sebi_fee="0.02", ipft="0.09", gst="5.25"
    )
    check("zerodha", day, fills, expected, "45.39")
    note = contract_note(SCHEDULE, "zerodha", day, fills, require_verified=False)
    assert [c.brokerage for c in note.fills] == [Decimal(20), Decimal(0), Decimal(0)]


def test_the_notes_need_the_real_engine() -> None:
    """A note for another day's fills is refused, so none of the above can pass on the wrong rates."""
    with pytest.raises(ValueError, match="2026-10-15"):
        contract_note(
            SCHEDULE,
            "zerodha",
            date(2026, 10, 16),
            [fill(date(2026, 10, 15), 1, "1", "BUY")],
            require_verified=False,
        )
