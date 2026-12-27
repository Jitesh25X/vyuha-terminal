"""Parquet lake for downloaded bars (DATA_MODEL §5). Raw prices are never changed once written; an
adjusted series is computed on read from separately stored corporate-action factors."""

from __future__ import annotations

import errno
import fcntl
import hashlib
import logging
import os
import sys
from collections.abc import Iterable
from dataclasses import dataclass
from datetime import date, datetime
from decimal import ROUND_HALF_EVEN, Decimal
from pathlib import Path

import polars as pl

from .upstox_history import DownloadError

log = logging.getLogger("vyuha.lake")

IST_NAME = "Asia/Kolkata"
PRICE_UNITS = Decimal(10_000)  # engine `Price`: ₹1 = 10,000 units

SCHEMA: dict[str, pl.DataType | type[pl.DataType]] = {
    "ts": pl.Datetime("us", "UTC"),
    "open": pl.Int64,
    "high": pl.Int64,
    "low": pl.Int64,
    "close": pl.Int64,
    "volume": pl.Int64,
    "oi": pl.Int64,
}

EXPIRED_SCHEMA: dict[str, pl.DataType | type[pl.DataType]] = {
    "contract_id": pl.Int64,  # expired_contract.id
    "strike": pl.Int64,  # price units, like the prices
    "option_type": pl.String,  # CE | PE
    **SCHEMA,
}


def to_price_units(rupees: Decimal | int) -> int:
    """Rupees → int64 price units, exact for anything on a 1/100 paise grid (invariant 8)."""
    return int((Decimal(rupees) * PRICE_UNITS).to_integral_value(rounding=ROUND_HALF_EVEN))


def empty_bars() -> pl.DataFrame:
    return pl.DataFrame(schema=SCHEMA)


@dataclass(frozen=True, slots=True)
class CorporateAction:
    ex_date: date
    price_factor: float  # multiply prices before ex_date
    volume_factor: float  # multiply volumes before ex_date


@dataclass(frozen=True, slots=True)
class PartitionWrite:
    path: str  # relative to the lake root
    new_rows: int
    row_count: int
    sha256: str
    from_ts: datetime
    to_ts: datetime


def _dir(source: str, interval: str, instrument_id: int) -> Path:
    return Path("bars") / f"source={source}" / f"interval={interval}" / f"instrument_id={instrument_id}"


def write_bars(
    root: Path, source: str, interval: str, instrument_id: int, bars: pl.DataFrame
) -> list[PartitionWrite]:
    """Merges bars into one file per IST calendar year. A timestamp already stored keeps its stored row.

    Each file is replaced atomically, so a kill at any moment leaves the old file or the new one. A file
    with nothing new is not rewritten, but is still reported: it may be the work of a run killed before
    it could update the catalogue.
    """
    if bars.is_empty():
        return []
    year = pl.col("ts").dt.convert_time_zone(IST_NAME).dt.year().alias("_year")
    out: list[PartitionWrite] = []
    for (y,), part in bars.with_columns(year).partition_by("_year", as_dict=True, include_key=False).items():
        rel = _dir(source, interval, instrument_id) / f"year={y}" / "part-0.parquet"
        path = root / rel
        existing = pl.read_parquet(path) if path.exists() else empty_bars()
        out.append(_merge(root, rel, existing, part, ["ts"]))
    return out


def _merge(
    root: Path, rel: Path, existing: pl.DataFrame, part: pl.DataFrame, key: list[str]
) -> PartitionWrite:
    """Adds to one file, which holds `existing`, the rows of `part` whose key it doesn't have yet, and keeps it
    sorted by key."""
    path = root / rel
    fresh = part.unique(key, keep="first").join(existing.select(key), on=key, how="anti")
    merged = existing
    if not fresh.is_empty():
        merged = pl.concat([existing, fresh.select(existing.columns)]).sort(key)
        _make_dirs(path.parent)
        for stale in path.parent.glob(".part-0.*.tmp"):  # left by a killed run
            stale.unlink()
        tmp = path.parent / f".part-0.{os.getpid()}.tmp"
        merged.write_parquet(tmp, compression="zstd", statistics=True)
        _replace(tmp, path)
    else:  # a killed or failed run may have left this file's rename unflushed
        _flush(path)
        _flush(path.parent)
    return PartitionWrite(
        path=rel.as_posix(),
        new_rows=fresh.height,
        row_count=merged.height,
        sha256=hashlib.sha256(path.read_bytes()).hexdigest(),
        from_ts=merged.select(pl.col("ts").min()).item(),
        to_ts=merged.select(pl.col("ts").max()).item(),
    )


class LakeMismatch(DownloadError):
    """The lake and the database disagree about what a file holds, as after restoring only one of them."""

    code = "LAKE_MISMATCH"


def expired_path(source: str, underlying: str, expiry: date, interval: str) -> Path:
    """One file per expiry and interval, relative to the lake root. `underlying` becomes a directory name: the
    caller has checked it."""
    return (
        Path("options_expired")
        / f"source={source}"
        / f"underlying={underlying}"
        / f"expiry={expiry}"
        / f"interval={interval}"
        / "part-0.parquet"
    )


def write_expired(root: Path, rel: Path, bars: pl.DataFrame, expected_rows: int) -> PartitionWrite | None:
    """Merges the bars of any number of contracts into their expiry's file, with the guarantees of
    `write_bars`. A (contract, timestamp) already stored keeps its stored row. Without new bars it still reports
    the file, if there is one: a killed run may have left it out of the catalogue. Refuses a file with fewer than
    `expected_rows`: a new one in its place would hold only these bars, with all before them recorded."""
    existing = _read_expired(root, rel, list(EXPIRED_SCHEMA))
    _refuse_lost_rows(rel, existing.height, expected_rows)
    if bars.is_empty() and existing.is_empty():
        return None
    return _merge(root, rel, existing, bars, ["contract_id", "ts"])


def check_expired(root: Path, rel: Path, expected_rows: int) -> None:
    """Refuses a file with fewer rows than the run last saw in it."""
    _refuse_lost_rows(rel, _read_expired(root, rel, ["contract_id"]).height, expected_rows)


def _refuse_lost_rows(rel: Path, rows: int, expected: int) -> None:
    if rows < expected:
        log.error("%s: %d of %d rows, lost during this run", rel, rows, expected)
        raise LakeMismatch(
            f"stored bars of {rel.parts[-3]} went missing during the download: restore the data lake"
        )


@dataclass(frozen=True, slots=True)
class StoredExpiry:
    """What an expiry's file holds. No file is the same as an empty one."""

    row_count: int
    contracts: set[tuple[int, int, str]]  # every distinct (contract_id, strike, option_type)
    days: dict[int, set[date]]  # by contract id: the IST dates with a bar


def _read_expired(root: Path, rel: Path, columns: list[str]) -> pl.DataFrame:
    path = root / rel
    if not path.exists():
        return pl.DataFrame(schema={c: EXPIRED_SCHEMA[c] for c in columns})
    try:
        return pl.read_parquet(path, columns=columns)
    except (pl.exceptions.PolarsError, pl.exceptions.PanicException, OSError) as e:  # a panic is no Exception
        log.error("%s can't be read: %s", rel, type(e).__name__)  # users see the error, but never a path
        raise LakeMismatch(
            f"the stored bars of {rel.parts[-3]} can't be read: restore the data lake"
        ) from None


def stored_expired(root: Path, rel: Path) -> StoredExpiry:
    what = ["contract_id", "strike", "option_type"]
    bars = _read_expired(root, rel, ["ts", *what])
    days: dict[int, set[date]] = {}
    day = pl.col("ts").dt.convert_time_zone(IST_NAME).dt.date()
    for cid, d in bars.select("contract_id", day).unique().iter_rows():
        days.setdefault(cid, set()).add(d)
    return StoredExpiry(bars.height, set(bars.select(what).unique().iter_rows()), days)


def ist_days(bars: pl.DataFrame) -> set[date]:
    """The IST dates that have at least one bar."""
    return set(bars["ts"].dt.convert_time_zone(IST_NAME).dt.date().unique().to_list())


_FULLFSYNC_UNSUPPORTED = (errno.ENOTSUP, errno.EINVAL, errno.ENOTTY)


def _make_dirs(path: Path) -> None:
    """Creates path and flushes each new entry: a recorded chunk's file must survive power loss."""
    new: list[Path] = []
    p = path
    while not p.exists():
        new.append(p)
        p = p.parent
    path.mkdir(parents=True, exist_ok=True)
    for d in new:
        _flush(d.parent)


def _flush(path: Path) -> None:
    fd = os.open(path, os.O_RDONLY)
    try:
        if sys.platform == "darwin":  # plain fsync leaves data in the drive's cache
            try:
                fcntl.fcntl(fd, fcntl.F_FULLFSYNC)
                return
            except OSError as e:
                if e.errno not in _FULLFSYNC_UNSUPPORTED:  # a real write failure: never record this chunk
                    raise
                log.warning("F_FULLFSYNC unsupported on this disk, using fsync")
        os.fsync(fd)
    finally:
        os.close(fd)


def _replace(tmp: Path, path: Path) -> None:
    _flush(tmp)
    os.replace(tmp, path)
    _flush(path.parent)


def read_bars(
    root: Path,
    source: str,
    interval: str,
    instrument_id: int,
    *,
    adjusted: bool = False,
    actions: Iterable[CorporateAction] = (),
) -> pl.DataFrame:
    """All stored bars for an instrument, oldest first. With `adjusted`, each bar is multiplied by the
    factors of every action whose ex_date is after the bar's IST date (analytics; rounded to units)."""
    files = sorted((root / _dir(source, interval, instrument_id)).glob("year=*/part-0.parquet"))
    bars = (
        pl.concat([pl.read_parquet(f, hive_partitioning=False) for f in files]).sort("ts")
        if files
        else empty_bars()
    )
    if not adjusted:
        return bars
    day = pl.col("ts").dt.convert_time_zone(IST_NAME).dt.date()
    price = pl.lit(1.0)
    volume = pl.lit(1.0)
    for a in actions:
        price = price * pl.when(day < a.ex_date).then(a.price_factor).otherwise(1.0)
        volume = volume * pl.when(day < a.ex_date).then(a.volume_factor).otherwise(1.0)
    return bars.with_columns(
        *[(pl.col(c) * price).round().cast(pl.Int64) for c in ("open", "high", "low", "close")],
        (pl.col("volume") * volume).round().cast(pl.Int64),
    )
