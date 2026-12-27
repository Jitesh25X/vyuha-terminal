"""Upstox V3 historical candles and V2 expired option contracts, over the account's own source IP (invariant 4).

Source and limits: see `limits.py`. The access token stays in this object's headers; it never reaches a
log line, an exception message or the job row.
"""

from __future__ import annotations

import asyncio
import json
import logging
import re
import socket
from collections.abc import Awaitable, Callable
from datetime import date
from decimal import Decimal
from ipaddress import ip_address
from typing import Any
from urllib.parse import quote

import httpx
from aiolimiter import AsyncLimiter

from .limits import IntervalLimit

log = logging.getLogger("vyuha.download.upstox")

API_BASE = "https://api.upstox.com"
MAX_TRIES = 5
BACKOFF_BASE_S = 1.0
WAIT_SLICE_S = 1.0
PLAN_REQUIRED = "UDAPI1149"  # error code: the account isn't on the Upstox Plus plan
_CODE = re.compile(r"[A-Za-z0-9_-]{1,32}")  # an error code fit for a log line and a job row
MAX_TOKEN = 4096  # Upstox's are JWTs of a few hundred


class DownloadError(Exception):
    """A job failure with a stable code. The message is safe to store and print."""

    code = "DOWNLOAD_FAILED"

    def __str__(self) -> str:
        return f"{self.code}: {super().__str__()}"


class TokenExpired(DownloadError):
    code = "BROKER_TOKEN_EXPIRED"


class StaticIPNotOnHost(DownloadError):
    code = "STATIC_IP_NOT_ON_HOST"


class BrokerRejected(DownloadError):
    code = "BROKER_REJECTED"


class RetriesExhausted(DownloadError):
    code = "BROKER_RETRIES_EXHAUSTED"


class BrokerPlanRequired(DownloadError):
    code = "BROKER_PLAN_REQUIRED"


def preflight_source_ip(ip: str) -> None:
    """Refuses to start when the account's address is not on this host (invariant 4). A wildcard would
    bind successfully but pin nothing: the OS would choose the source address."""
    addr = ip_address(ip)
    if addr.is_unspecified or addr.is_multicast:
        raise StaticIPNotOnHost(f"{ip} does not name one address of this host")
    family = socket.AF_INET6 if addr.version == 6 else socket.AF_INET
    with socket.socket(family, socket.SOCK_STREAM) as s:
        try:
            s.bind((ip, 0))
        except OSError:
            raise StaticIPNotOnHost(f"{ip} is not an address of this host") from None


def check_token(token: str) -> str:
    """Refuses what can't be a token before it reaches an HTTP header. The error never contains it."""
    if not 0 < len(token) <= MAX_TOKEN:
        raise ValueError("the access token is empty or too long")
    if not all("!" <= c <= "~" for c in token):
        raise ValueError("the access token has whitespace, control or non-ASCII characters")
    return token


class UpstoxHistory:
    def __init__(
        self,
        token: str,
        source_ip: str,
        limiter: AsyncLimiter,
        *,
        base_url: str = API_BASE,
        sleep: Callable[[float], Awaitable[None]] = asyncio.sleep,
        before_request: Callable[[], Awaitable[None]] | None = None,
    ) -> None:
        self._before_request = before_request  # runs ahead of every try and while waiting; raises to stop
        self._limiter = limiter
        self._sleep = sleep
        self.requests = 0
        self.rate_limited = 0  # HTTP 429s seen; the pace should keep this at zero
        self._client = httpx.AsyncClient(
            base_url=base_url,
            headers={"Authorization": f"Bearer {token}", "Accept": "application/json"},
            transport=httpx.AsyncHTTPTransport(local_address=source_ip, retries=0),
            trust_env=False,  # environment proxies would leave from another IP
            timeout=30.0,
        )

    async def aclose(self) -> None:
        await self._client.aclose()

    async def candles(self, key: str, limit: IntervalLimit, start: date, end: date) -> list[list[Any]]:
        """Raw candle arrays for [start, end], in whatever order the broker sends them."""
        path = f"/v3/historical-candle/{quote(key, safe='')}/{limit.unit}/{limit.value}/{end}/{start}"
        return await self._get(path, f"{key} {start}..{end}", "candles")

    async def expired_expiries(self, key: str) -> list[Any]:
        """Past expiry dates of an underlying, as the broker sends them."""
        path = f"/v2/expired-instruments/expiries?instrument_key={quote(key, safe='')}"
        return await self._get(path, f"the expiries of {key}")

    async def expired_contracts(self, key: str, expiry: date) -> list[Any]:
        """Raw option contract rows of one past expiry."""
        path = f"/v2/expired-instruments/option/contract?instrument_key={quote(key, safe='')}&expiry_date={expiry}"
        return await self._get(path, f"the contracts of {key} {expiry}")

    async def expired_candles(
        self, key: str, interval: str, start: date, end: date, label: str
    ) -> list[list[Any]]:
        """Raw candle arrays for [start, end]. `label` names the contract in errors: the key is the broker's text."""
        path = f"/v2/expired-instruments/historical-candle/{quote(key, safe='')}/{interval}/{end}/{start}"
        return await self._get(path, f"{label} {start}..{end}", "candles")

    async def _get(self, path: str, what: str, *fields: str) -> list[Any]:
        """The list under `data` and then `fields` of the reply, with the pace, the cancel check and the retries
        every request gets. `what` names the request in errors."""
        for attempt in range(MAX_TRIES):
            await self._limiter.acquire()
            if self._before_request is not None:
                await self._before_request()
            self.requests += 1
            try:
                r = await self._client.get(path)
            except httpx.TransportError as e:
                log.warning("upstox request failed: %s (try %d)", type(e).__name__, attempt + 1)
                await self._backoff(attempt, None)
                continue
            if r.status_code != 200 and _error_code(r.text) == PLAN_REQUIRED:
                raise BrokerPlanRequired("expired contracts need the Upstox Plus plan")
            if r.status_code == 401:
                raise TokenExpired("the Upstox session has expired: log in again, then re-run this job")
            if r.status_code == 429 or r.status_code >= 500:
                self.rate_limited += r.status_code == 429
                log.warning("upstox HTTP %d (try %d)", r.status_code, attempt + 1)
                await self._backoff(attempt, r.headers.get("retry-after"))
                continue
            if r.status_code != 200:
                raise BrokerRejected(f"HTTP {r.status_code} {_error_code(r.text)} for {what}")
            # Decimal, not float: prices are money until they are int64 units (invariant 8).
            try:
                found = json.loads(r.text, parse_float=Decimal)["data"]
                for f in fields:
                    found = found[f]
                if not isinstance(found, list):
                    raise TypeError
            except (ValueError, KeyError, TypeError):
                raise BrokerRejected(f"unreadable response for {what}") from None
            return found
        raise RetriesExhausted(f"{MAX_TRIES} tries failed for {what}")

    async def _backoff(self, attempt: int, retry_after: str | None) -> None:
        delay = BACKOFF_BASE_S * 2**attempt
        if retry_after and retry_after.isdigit():
            delay = max(delay, float(retry_after))
        if self._before_request is None:
            await self._sleep(delay)
            return
        while delay > 0:  # Retry-After can be long: notice a cancel within a second or so
            await self._sleep(min(delay, WAIT_SLICE_S))
            delay -= WAIT_SLICE_S
            await self._before_request()


def _error_code(text: str) -> str:
    """The broker's error code only, and only if it looks like one: a response body is not ours to copy into logs."""
    try:
        code = json.loads(text)["errors"][0]["errorCode"]
    except (ValueError, KeyError, IndexError, TypeError):
        code = None
    return code if isinstance(code, str) and _CODE.fullmatch(code) else "(no error code)"
