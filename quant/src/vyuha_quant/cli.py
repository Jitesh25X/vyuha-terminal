"""`vyuha-quant` command line. Jobs log JSON lines to stderr and print a JSON report to stdout."""

from __future__ import annotations

import argparse
import asyncio
import json
import logging
import sys
from datetime import date
from pathlib import Path
from typing import Any, get_args

from . import config
from .costs import store as cost_store
from .costs.model import Broker, Component
from .data import banlist, download, holidays
from .data.instruments import sync
from .data.upstox_history import check_token

EXIT_INCOMPLETE = 3  # a download finished with chunks it couldn't record: partial, never a success
EXIT_CANCELLED = 4  # a download was cancelled; what it recorded is kept


class _JsonFormatter(logging.Formatter):
    def format(self, record: logging.LogRecord) -> str:
        out: dict[str, Any] = {
            "level": record.levelname.lower(),
            "logger": record.name,
            "msg": record.getMessage(),
        }
        if hasattr(record, "report"):
            out["report"] = record.report
        if record.exc_info:
            out["error"] = self.formatException(record.exc_info).splitlines()[-1]
        return json.dumps(out, default=str)


def _parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(prog="vyuha-quant")
    sub = p.add_subparsers(dest="cmd", required=True)

    ins = sub.add_parser("instruments", help="instrument master").add_subparsers(dest="action", required=True)
    s = ins.add_parser("sync", help="download Kite + Upstox files and update the master (F-MD-1)")
    s.add_argument("--date", type=date.fromisoformat, help="sync date (default: today IST)")
    s.add_argument("--from-dir", type=Path, help="use saved files (kite_<EX>.csv, upstox_<F>.json[.gz])")
    s.add_argument(
        "--allow-large-change", action="store_true", help="skip the mass-close guard (after review)"
    )

    ban = sub.add_parser("ban", help="NSE F&O ban list (manual import, ADR-019)").add_subparsers(
        dest="action", required=True
    )
    bi = ban.add_parser("import", help="apply a downloaded fo_secban.csv")
    bi.add_argument("file", type=Path)
    bi.add_argument(
        "--date", type=date.fromisoformat, help="trade date the file must carry (default: today IST)"
    )
    bc = ban.add_parser("check", help="alert admins if today's list is missing")
    bc.add_argument("--date", type=date.fromisoformat)

    hol = sub.add_parser("holidays", help="exchange holidays").add_subparsers(dest="action", required=True)
    hol.add_parser("seed", help="seed exchange_holiday from exchange_calendars (XBOM)")

    costs = sub.add_parser("costs", help="cost_schedule: tax, exchange and brokerage rates").add_subparsers(
        dest="action", required=True
    )
    costs.add_parser("seed", help="load costs/schedule.csv; new and changed rows are left unverified")
    cv = costs.add_parser(
        "verify", help="sign off unverified rates after checking them against their sources (admin, audited)"
    )
    cv.add_argument("--user", required=True, help="the admin signing off")
    cv.add_argument("--component", choices=get_args(Component), help="only this component")
    cv.add_argument("--broker", choices=get_args(Broker), help="only this broker")

    dl = sub.add_parser("download", help="historical data jobs (F-RS-1)").add_subparsers(
        dest="action", required=True
    )
    pl = dl.add_parser("plan", help="what a job would fetch; no token, no broker request")
    pl.add_argument("--spec", type=Path, required=True)
    dr = dl.add_parser("run", help="run or resume a job; started by `vyuhactl download run`, token on stdin")
    dr.add_argument("--spec", type=Path, required=True)
    dr.add_argument("--account", required=True, help="broker account id")
    dr.add_argument("--user", required=True, help="username requesting the job")
    rj = dl.add_parser("run-job", help="internal: `serve` starts this for a queued job, token on stdin")
    rj.add_argument("--job", required=True, help="download job id")
    kg = dl.add_parser(
        "known-gap", help="record that one instrument really has no bars on one day (admin, audited)"
    )
    kg.add_argument("--symbol", required=True, help="e.g. NSE:RELIANCE")
    kg.add_argument("--day", type=date.fromisoformat, required=True)
    kg.add_argument("--reason", required=True)
    kg.add_argument("--user", required=True, help="the admin recording it")

    sub.add_parser(
        "serve", help="internal HTTP API for the gateway (QUANT_HTTP_ADDR, default 127.0.0.1:8090)"
    )
    return p


async def _run(a: argparse.Namespace, settings: config.Settings) -> dict[str, Any]:
    day: date = getattr(a, "date", None) or config.today_ist()
    dsn = settings.postgres_url
    match (a.cmd, a.action):
        case ("instruments", "sync"):
            src: Path | None = a.from_dir

            async def fetch() -> sync.Files:
                return sync.load_dir(src) if src else await sync.download()

            return await sync.run(dsn, day, fetch, allow_large_change=a.allow_large_change)
        case ("ban", "import"):
            return await banlist.import_file(dsn, a.file.read_bytes(), day)
        case ("ban", "check"):
            latest = await banlist.check(dsn, day)
            return {"trade_date": day.isoformat(), "applied_list": latest.isoformat() if latest else None,
                    "up_to_date": latest == day}  # fmt: skip
        case ("holidays", "seed"):
            return await holidays.seed(dsn, day)
        case ("costs", "seed"):
            return await cost_store.seed(dsn)
        case ("costs", "verify"):
            return await cost_store.verify(dsn, a.user, component=a.component, broker=a.broker)
        case ("download", "plan"):
            spec = download.JobSpec.model_validate_json(a.spec.read_text())
            return await download.plan_report(dsn, spec, a.spec.resolve().parent)
        case ("download", "known-gap"):
            return await download.add_known_gap(dsn, a.symbol, a.day, a.reason, a.user)
        case ("download", "run"):
            spec = download.JobSpec.model_validate_json(a.spec.read_text())
            token = _read_token()
            return await download.run(
                dsn,
                spec,
                a.spec.resolve().parent,
                account=a.account,
                username=a.user,
                token=token,
                lake_dir=settings.data_lake_dir,
                base_url=settings.upstox_api_base,
                pace=settings.download_pace_s,
            )
        case ("download", "run-job"):
            return await download.run_job(
                dsn,
                a.job,
                token=_read_token(),
                lake_dir=settings.data_lake_dir,
                base_url=settings.upstox_api_base,
                pace=settings.download_pace_s,
            )
    raise AssertionError(a)


def _read_token() -> str:
    """The access token from stdin: argv and the environment are visible to other processes."""
    token = sys.stdin.readline().strip()
    if not token:
        raise ValueError("no access token on stdin: start jobs with `vyuhactl download run`")
    logging.getLogger("httpx").setLevel(logging.WARNING)  # one INFO line per request
    return check_token(token)


def _serve(settings: config.Settings) -> int:
    """Runs the internal API until interrupted (a long-running service, not a job: no JSON report)."""
    import uvicorn

    from .api.app import create_app

    uvicorn.run(
        create_app(settings),
        host=settings.http_host,
        port=int(settings.http_addr.rpartition(":")[2]),
        log_config=None,
        access_log=False,
    )
    return 0


def main(argv: list[str] | None = None) -> int:
    handler = logging.StreamHandler(sys.stderr)
    handler.setFormatter(_JsonFormatter())
    logging.basicConfig(level=logging.INFO, handlers=[handler])
    a = _parser().parse_args(argv)
    if a.cmd == "serve":
        return _serve(config.load())
    try:
        report = asyncio.run(_run(a, config.load()))
    except Exception as e:
        print(json.dumps({"ok": False, "error": f"{type(e).__name__}: {e}"}))
        return 1
    if report.get("cancelled"):
        print(json.dumps({"ok": False, **report}, default=str))
        return EXIT_CANCELLED
    if report.get("chunks_incomplete"):
        print(json.dumps({"ok": False, **report}, default=str))
        return EXIT_INCOMPLETE
    print(json.dumps({"ok": True, **report}, default=str))
    return 0


if __name__ == "__main__":
    sys.exit(main())
