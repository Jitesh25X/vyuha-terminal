"""Inputs, rate rows and errors of the cost model.

Units: prices and amounts in ₹ (`Decimal`, never float). A `pct_*` rate is a fraction (0.1 % = 0.001), a
`per_crore` rate is ₹ per ₹1,00,00,000 of turnover, and a `flat_*` rate is ₹. Turnover is price x quantity, which
for options is the premium.
"""

from __future__ import annotations

from collections.abc import Iterable
from datetime import date
from decimal import Decimal
from typing import Annotated, Literal, Self

from pydantic import AwareDatetime, BaseModel, BeforeValidator, ConfigDict, Field, model_validator

from ..config import IST

Broker = Literal["zerodha", "upstox"]
Exchange = Literal["NSE", "BSE", "NFO", "BFO"]
Segment = Literal["EQ", "FUT", "OPT"]
Product = Literal["CNC", "MIS", "NRML"]
Side = Literal["BUY", "SELL"]
Component = Literal["brokerage", "stt", "exchange_txn", "sebi_fee", "stamp_duty", "gst", "ipft", "dp_charge"]
Basis = Literal[
    "pct_turnover",
    "pct_premium",
    "pct_intrinsic",
    "flat_per_order",
    "flat_per_scrip_day",
    "pct_of_components",
    "per_crore",
]

STOCK = "STOCK"
"""The `underlying` of every single-stock future and option; an index contract carries its index name. BSE charges
stock options and each index differently, so an underlying with no row is an error, not another one's rate."""

CASH_SETTLED_INDICES = {
    "NFO": frozenset({"NIFTY", "BANKNIFTY", "FINNIFTY", "MIDCPNIFTY", "NIFTYNXT50"}),
    "BFO": frozenset({"SENSEX", "BANKEX", "SENSEX50"}),
}
"""The underlyings whose options are known to settle in cash, by `instrument.symbol`. Any other exercise is refused:
a single-stock option settles in shares, whether it comes as STOCK or under its own symbol."""

_EXCHANGES = {"EQ": ("NSE", "BSE"), "FUT": ("NFO", "BFO"), "OPT": ("NFO", "BFO")}
_PRODUCTS = {"EQ": ("CNC", "MIS"), "FUT": ("NRML", "MIS"), "OPT": ("NRML", "MIS")}
_GST_BASE: tuple[Component, ...] = (
    "brokerage",
    "stt",
    "exchange_txn",
    "sebi_fee",
    "stamp_duty",
    "ipft",
    "dp_charge",
)


class CostError(ValueError):
    """A cost that can't be worked out. Never answered with a guess."""


class MissingRateError(CostError):
    """No row covers a charge on that date. A charge that is really nil is a row with rate 0."""


class AmbiguousRateError(CostError):
    """Two rows fit equally well."""


class UnverifiedRateError(CostError):
    """`require_verified` was asked for and a row used is not signed off."""


class SettlementError(CostError):
    """An exercise that isn't known to settle in cash."""


class ScheduleError(CostError):
    """The rate table itself is wrong."""


def _no_float(v: object) -> object:
    if isinstance(v, float):
        raise ValueError("must be a Decimal, not a float")
    return v


def _name(v: object) -> object:
    if isinstance(v, str) and (not v or v != v.strip().upper()):
        raise ValueError(f"{v!r} must be upper case, not empty and not padded")
    return v


Money = Annotated[Decimal, BeforeValidator(_no_float)]
Name = Annotated[str, BeforeValidator(_name)]


def _check_market(segment: str, exchange: str, product: str | None) -> None:
    if exchange not in _EXCHANGES[segment]:
        raise ValueError(f"{segment} is not traded on {exchange}")
    if product is not None and product not in _PRODUCTS[segment]:
        raise ValueError(f"product {product} is not used in {segment}")


class RateRow(BaseModel):
    """One `cost_schedule` row. Dates are inclusive IST trade dates; `effective_to` None = open.

    Stricter than the table: it also refuses what the engine could only misread (a turnover % on options, a cap on
    anything but brokerage, a % above 100) and names that would never match (lower case, padded, empty).
    """

    model_config = ConfigDict(frozen=True, extra="forbid")

    broker: Broker
    exchange: Exchange
    segment: Segment
    product: Product | None = None
    component: Component
    basis: Basis
    side: Literal["buy", "sell", "both"]
    share_group: Name | None = None
    underlying: Name | None = None
    rate: Annotated[Money, Field(ge=0, max_digits=18, decimal_places=10)]  # numeric(18,10): never rounded
    cap: Annotated[Money, Field(gt=0, max_digits=18, decimal_places=4)] | None = None  # ₹ per order
    effective_from: date
    effective_to: date | None = None
    applies_to: tuple[Component, ...] | None = None
    source_url: Annotated[str, Field(pattern=r"^https?://\S+$")]
    note: str | None = None
    verified: bool = False

    @model_validator(mode="after")
    def _check(self) -> Self:
        _check_market(self.segment, self.exchange, self.product)
        if self.share_group is not None and self.exchange != "BSE":
            raise ValueError("share_group is for BSE equity only")
        if self.underlying is not None and self.segment == "EQ":
            raise ValueError("underlying is for futures and options only")
        if self.effective_to is not None and self.effective_to < self.effective_from:
            raise ValueError("effective_to is before effective_from")
        if self.basis.startswith("pct_") and self.rate > 1:
            raise ValueError(f"a {self.basis} rate is a fraction: 0.1 % is 0.001, got {self.rate}")
        if (self.basis == "pct_of_components") != (self.component == "gst"):
            raise ValueError("gst, and only gst, is a pct_of_components")
        if (self.basis == "flat_per_scrip_day") != (self.component == "dp_charge"):
            raise ValueError("dp_charge, and only dp_charge, is a flat_per_scrip_day")
        if self.component == "dp_charge" and (self.product, self.side) != ("CNC", "sell"):
            raise ValueError("dp_charge is charged on CNC sells")
        if self.basis == "flat_per_order" and self.component != "brokerage":
            raise ValueError("only brokerage is flat_per_order")
        if self.basis == "pct_premium" and self.segment != "OPT":
            raise ValueError("pct_premium is for options")
        if self.basis == "pct_turnover" and self.segment == "OPT":
            raise ValueError("options are charged on premium: use pct_premium")
        if self.is_exercise and (self.segment, self.component, self.side) != ("OPT", "stt", "buy"):
            raise ValueError("pct_intrinsic is STT on exercised options, paid by the long holder (side buy)")
        if self.cap is not None and (self.component != "brokerage" or self.basis == "flat_per_order"):
            raise ValueError("only a brokerage that grows with turnover has a cap")
        self._check_applies_to()
        return self

    def _check_applies_to(self) -> None:
        names = self.applies_to
        if (self.component == "gst") != bool(names):
            raise ValueError("gst names the components it is charged on in applies_to; nothing else does")
        if names is None:
            return
        if len(set(names)) != len(names):
            raise ValueError(f"duplicate names in applies_to: {', '.join(names)}")
        if "gst" in names:
            raise ValueError("gst is not charged on itself")
        # One order, so that rows listing the same components compare equal.
        object.__setattr__(self, "applies_to", tuple(c for c in _GST_BASE if c in names))

    @property
    def is_exercise(self) -> bool:
        """Charged when an option is exercised, not on a fill."""
        return self.basis == "pct_intrinsic"

    def covers(self, day: date) -> bool:
        return self.effective_from <= day and (self.effective_to is None or day <= self.effective_to)

    def __str__(self) -> str:
        parts: Iterable[str | None] = (
            self.broker,
            self.exchange,
            self.segment,
            self.product,
            self.component,
            self.basis,
            self.side,
            self.share_group and f"group {self.share_group}",
            self.underlying,
            f"{self.effective_from}..{self.effective_to or 'open'}",
        )
        return " ".join(p for p in parts if p)


class _Trade(BaseModel):
    # Strict: no float, string or bool is turned into a price or a quantity.
    model_config = ConfigDict(frozen=True, extra="forbid", strict=True)


class Fill(_Trade):
    """One execution. `order_id` is the executed order it belongs to: each freeze-quantity slice is its own order."""

    order_id: str
    exchange: Exchange
    segment: Segment
    product: Product
    side: Side
    instrument_id: int
    qty: Annotated[int, Field(gt=0)]  # shares or units, not lots
    price: Annotated[Decimal, Field(gt=0)]  # ₹ per unit; the premium for options
    ts: AwareDatetime
    share_group: Name | None = None  # required on BSE equity, as of the trade date
    underlying: Name | None = None  # required on futures and options: the index name, or STOCK
    scrip: Annotated[str, Field(min_length=1)] | None = None  # required on CNC sells: the ISIN (DP charge)

    @model_validator(mode="after")
    def _check(self) -> Self:
        _check_market(self.segment, self.exchange, self.product)
        if (self.share_group is not None) != (self.exchange == "BSE"):
            raise ValueError("share_group is required on BSE equity and only there")
        if (self.underlying is not None) != (self.segment != "EQ"):
            raise ValueError("underlying is required on futures and options and only there")
        if self.is_delivery_sell and self.scrip is None:
            raise ValueError("a CNC sell needs its scrip (ISIN) for the DP charge")
        return self

    @property
    def is_delivery_sell(self) -> bool:
        return self.product == "CNC" and self.side == "SELL"

    @property
    def trade_date(self) -> date:
        return self.ts.astimezone(IST).date()


class Exercise(_Trade):
    """A long, cash-settled option exercised at expiry. Not a sell fill: it has no order, premium or brokerage.
    The engine raises `SettlementError` unless `underlying` is in `CASH_SETTLED_INDICES` for the exchange."""

    exchange: Literal["NFO", "BFO"]
    product: Literal["NRML", "MIS"]
    instrument_id: int
    underlying: Name
    qty: Annotated[int, Field(gt=0)]  # units, not lots
    intrinsic: Annotated[Decimal, Field(gt=0)]  # ₹ per unit: |settlement price - strike|, in the money only
    trade_date: date  # the expiry day, IST
