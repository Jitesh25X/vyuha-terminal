"""Charges per fill (unrounded), and the daily contract note that rounds them.

For a fill with turnover T = price x qty (₹; the premium for options), on the rates in force on its IST trade date:

    pct_turnover, pct_premium   rate x T                 (rate is a fraction)
    per_crore                   rate x T / 1,00,00,000   (rate in ₹)
    brokerage                   B(order turnover so far) - B(order turnover before this fill), where B(T) is the flat
                                fee, or min(rate x T, cap); so an order's fills always add up to the order's brokerage
    gst                         rate x the sum of the components its row lists
    pct_intrinsic               rate x intrinsic value x qty, on exercise only

All arithmetic is exact: a result that would need rounding raises instead.

Not modelled: a CNC buy and sell of one share on the same day is charged as delivery; the lower DP charge for women
first holders; Zerodha's extra ₹20 on F&O cash shortfall; physical settlement of stock futures; Upstox Plus and
Upstox's API-order price; the NSE FPI 150 waiver; call-and-trade and auto square-off fees.
"""

from __future__ import annotations

from collections.abc import Iterable, Sequence
from dataclasses import dataclass, fields
from datetime import date
from decimal import (
    ROUND_HALF_UP,
    Context,
    Decimal,
    DivisionByZero,
    Inexact,
    InvalidOperation,
    Overflow,
    localcontext,
)

from .model import (
    CASH_SETTLED_INDICES,
    Broker,
    Component,
    CostError,
    Exercise,
    Fill,
    RateRow,
    SettlementError,
    UnverifiedRateError,
)
from .schedule import Schedule

_ZERO = Decimal(0)
_RUPEE = Decimal(1)
_PAISA = Decimal("0.01")
_CRORE_DIGITS = 7
_EXACT = Context(prec=200, traps=[Inexact, InvalidOperation, DivisionByZero, Overflow])
_ROUNDING = Context(prec=200, rounding=ROUND_HALF_UP, traps=[InvalidOperation, DivisionByZero, Overflow])
_RUPEE_ROUNDED = ("stt", "stamp_duty")


@dataclass(frozen=True, slots=True)
class Charges:
    """₹ by component."""

    brokerage: Decimal = _ZERO
    stt: Decimal = _ZERO
    exchange_txn: Decimal = _ZERO
    sebi_fee: Decimal = _ZERO
    stamp_duty: Decimal = _ZERO
    ipft: Decimal = _ZERO
    gst: Decimal = _ZERO

    @property
    def total(self) -> Decimal:
        with localcontext(_EXACT):
            return sum((getattr(self, n) for n in _NAMES), _ZERO)


_NAMES = tuple(f.name for f in fields(Charges))


def _sum(items: Iterable[Charges]) -> Charges:
    amounts = dict.fromkeys(_NAMES, _ZERO)
    with localcontext(_EXACT):
        for c in items:
            for n in _NAMES:
                amounts[n] += getattr(c, n)
    return Charges(**amounts)


def _checked(row: RateRow, require_verified: bool) -> RateRow:
    if require_verified and not row.verified:
        raise UnverifiedRateError(f"rate not verified: [{row}]; an admin signs it off with `costs verify`")
    return row


def _amount(row: RateRow, value: Decimal) -> Decimal:
    """The row's charge on `value` (₹ of turnover, premium or intrinsic value). Runs in the exact context."""
    if value == 0:
        return _ZERO
    if row.basis == "flat_per_order":
        return row.rate
    amount = row.rate * value
    if row.basis == "per_crore":
        amount = amount.scaleb(-_CRORE_DIGITS)
    return amount if row.cap is None else min(amount, row.cap)


def fill_charges(
    schedule: Schedule, broker: Broker, fill: Fill, *, order_turnover_before: Decimal, require_verified: bool
) -> Charges:
    """One fill's charges in ₹, unrounded (owner, 2026-12-26 (M4.2)).

    `order_turnover_before` is the turnover of the same order's earlier fills (0 for the first): brokerage is per
    executed order. With `require_verified`, a rate that isn't signed off raises; live P&L must pass True.
    The DP charge is not here: it is per scrip per day, see `contract_note`.
    """
    before = order_turnover_before
    if not isinstance(before, Decimal) or not before.is_finite() or before < 0:
        raise CostError("order_turnover_before must be a finite Decimal, zero or more")

    def row(component: Component) -> RateRow:
        found = schedule.find(
            broker,
            fill.exchange,
            fill.segment,
            component,
            fill.trade_date,
            product=fill.product,
            side=fill.side,
            share_group=fill.share_group,
            underlying=fill.underlying,
        )
        return _checked(found, require_verified)

    with localcontext(_EXACT):
        turnover = fill.price * fill.qty
        brokerage, gst = row("brokerage"), row("gst")
        amounts: dict[str, Decimal] = {
            "brokerage": _amount(brokerage, before + turnover) - _amount(brokerage, before),
            "stt": _amount(row("stt"), turnover),
            "exchange_txn": _amount(row("exchange_txn"), turnover),
            "sebi_fee": _amount(row("sebi_fee"), turnover),
            "stamp_duty": _amount(row("stamp_duty"), turnover),
            "ipft": _amount(row("ipft"), turnover),
        }
        base = sum((amounts[c] for c in gst.applies_to or () if c != "dp_charge"), _ZERO)
        return Charges(**amounts, gst=gst.rate * base)


def exercise_charges(
    schedule: Schedule, broker: Broker, exercise: Exercise, *, require_verified: bool
) -> Charges:
    """STT on an exercised option, unrounded: rate x intrinsic value x qty, paid by the long holder.
    Exercise is not a trade, so it carries no other charge. Raises `SettlementError` for anything but a known
    cash-settled index option: a stock option settles in shares and costs something else."""
    if exercise.underlying not in CASH_SETTLED_INDICES[exercise.exchange]:
        raise SettlementError(
            f"{exercise.exchange} {exercise.underlying} is not a known cash-settled index: "
            "physical settlement is not modelled"
        )
    found = schedule.find(
        broker,
        exercise.exchange,
        "OPT",
        "stt",
        exercise.trade_date,
        product=exercise.product,
        side="BUY",
        underlying=exercise.underlying,
        exercise=True,
    )
    with localcontext(_EXACT):
        value = exercise.intrinsic * exercise.qty
        return Charges(stt=_amount(_checked(found, require_verified), value))


@dataclass(frozen=True, slots=True)
class ContractLine:
    exchange: str
    instrument_id: int
    product: str
    unrounded: Charges
    rounded: Charges


@dataclass(frozen=True, slots=True)
class DpCharge:
    """One scrip's DP charge for the day, in ₹ to the paisa."""

    scrip: str
    charge: Decimal
    gst: Decimal

    @property
    def total(self) -> Decimal:
        return self.charge + self.gst


@dataclass(frozen=True, slots=True)
class ContractNote:
    trade_date: date
    fills: tuple[Charges, ...]  # unrounded, in the order the fills were given
    contracts: tuple[ContractLine, ...]
    total: Charges  # rounded; without the DP charge
    dp_charges: tuple[DpCharge, ...]  # debited from the funds ledger, not printed on the note


def _round(c: Charges) -> Charges:
    return Charges(**{n: _quantize(getattr(c, n), _RUPEE if n in _RUPEE_ROUNDED else _PAISA) for n in _NAMES})


def _quantize(amount: Decimal, unit: Decimal) -> Decimal:
    return amount.quantize(unit, context=_ROUNDING)


def contract_note(
    schedule: Schedule,
    broker: Broker,
    trade_date: date,
    fills: Sequence[Fill],
    exercises: Sequence[Exercise] = (),
    *,
    require_verified: bool,
) -> ContractNote:
    """One account's charges for one IST trade date, rounded as a contract note rounds them.

    Rounding is `ROUND_HALF_UP`: STT and stamp duty to the nearest rupee per contract (exchange, instrument and
    product), every other component to the paisa. This is **provisional** (owner, 2026-12-26 (M4.2)) until it is
    checked against a real contract note, as is charging intraday STT on the sell price. The total adds up the
    rounded STT and stamp duty; the other components are summed unrounded and rounded once, so with several
    contracts they can differ from the printed lines by a few paise. GST is worked out on unrounded components.

    Every fill must be from `trade_date`, and an order's fills must agree on instrument, product and side. Brokerage
    is split over an order's fills in time order. The DP charge is per scrip sold from delivery, once a day.
    """
    trades: list[Fill | Exercise] = [*fills, *exercises]
    for t in trades:
        if t.trade_date != trade_date:
            raise CostError(f"a trade of {t.trade_date} is not on the contract note of {trade_date}")

    orders: dict[str, tuple[tuple[object, ...], Decimal]] = {}
    per_fill: dict[int, Charges] = {}
    lines: dict[tuple[str, int, str], list[Charges]] = {}
    for i, f in sorted(enumerate(fills), key=lambda item: item[1].ts):
        contract = (f.exchange, f.instrument_id, f.product)
        identity, before = orders.get(f.order_id, ((*contract, f.side), _ZERO))
        if identity != (*contract, f.side):
            raise CostError(f"order {f.order_id} has fills in different contracts, products or sides")
        per_fill[i] = fill_charges(
            schedule, broker, f, order_turnover_before=before, require_verified=require_verified
        )
        with localcontext(_EXACT):
            orders[f.order_id] = (identity, before + f.price * f.qty)
        lines.setdefault(contract, []).append(per_fill[i])
    for e in exercises:
        charged = exercise_charges(schedule, broker, e, require_verified=require_verified)
        lines.setdefault((e.exchange, e.instrument_id, e.product), []).append(charged)

    contracts = []
    for (exchange, instrument_id, product), items in sorted(lines.items()):
        raw = _sum(items)
        contracts.append(ContractLine(exchange, instrument_id, product, raw, _round(raw)))
    printed = _sum(c.rounded for c in contracts)
    day = _round(_sum(c.unrounded for c in contracts))
    total = Charges(**{n: getattr(printed if n in _RUPEE_ROUNDED else day, n) for n in _NAMES})
    return ContractNote(
        trade_date=trade_date,
        fills=tuple(per_fill[i] for i in range(len(fills))),
        contracts=tuple(contracts),
        total=total,
        dp_charges=_dp_charges(schedule, broker, fills, require_verified),
    )


def _dp_charges(
    schedule: Schedule, broker: Broker, fills: Sequence[Fill], require_verified: bool
) -> tuple[DpCharge, ...]:
    """One charge per scrip sold from delivery, plus its GST, to the paisa. NSE and BSE sells of one scrip share it."""
    found: dict[str, DpCharge] = {}
    for f in fills:
        if not f.is_delivery_sell or f.scrip is None:
            continue
        rates: dict[str, RateRow] = {}
        for component in ("dp_charge", "gst"):
            row = schedule.find(
                broker,
                f.exchange,
                f.segment,
                component,
                f.trade_date,
                product=f.product,
                side=f.side,
                share_group=f.share_group,
            )
            rates[component] = _checked(row, require_verified)
        charge, gst = rates["dp_charge"].rate, rates["gst"]
        with localcontext(_EXACT):
            tax = gst.rate * charge if "dp_charge" in (gst.applies_to or ()) else _ZERO
        dp = DpCharge(f.scrip, _quantize(charge, _PAISA), _quantize(tax, _PAISA))
        if found.setdefault(f.scrip, dp) != dp:
            raise CostError(f"the DP charge for {f.scrip} differs between NSE and BSE on {f.trade_date}")
    return tuple(found[s] for s in sorted(found))
