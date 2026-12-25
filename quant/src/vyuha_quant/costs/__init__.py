"""Indian cost model: effective-dated rates (`cost_schedule`), per-fill charges and the daily contract note.

STRATEGY_SDK_AND_BACKTEST.md §5. Every rate comes from the table; none is written in code.
"""

from .engine import (
    Charges,
    ContractLine,
    ContractNote,
    DpCharge,
    contract_note,
    exercise_charges,
    fill_charges,
)
from .model import (
    STOCK,
    AmbiguousRateError,
    Broker,
    CostError,
    Exercise,
    Fill,
    MissingRateError,
    RateRow,
    ScheduleError,
    SettlementError,
    UnverifiedRateError,
)
from .schedule import Schedule, check_overlaps, read_csv

__all__ = [
    "STOCK",
    "AmbiguousRateError",
    "Broker",
    "Charges",
    "ContractLine",
    "ContractNote",
    "CostError",
    "DpCharge",
    "Exercise",
    "Fill",
    "MissingRateError",
    "RateRow",
    "Schedule",
    "ScheduleError",
    "SettlementError",
    "UnverifiedRateError",
    "check_overlaps",
    "contract_note",
    "exercise_charges",
    "fill_charges",
    "read_csv",
]
