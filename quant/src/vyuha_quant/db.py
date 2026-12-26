"""Postgres access via asyncpg. Every write job runs in one READ COMMITTED transaction
(audit inserts require it, see migration 000005)."""

from __future__ import annotations

import asyncio
import json
from collections.abc import AsyncIterator
from contextlib import asynccontextmanager, suppress
from typing import Any

import asyncpg

Conn = Any  # asyncpg.Connection (asyncpg ships no type hints)
_CLOSE_WAIT_S = 2.0  # for a polite goodbye; then asyncpg aborts the connection


async def connect(dsn: str) -> Conn:
    conn = await asyncpg.connect(dsn, server_settings={"timezone": "UTC", "application_name": "vyuha-quant"})
    try:
        await conn.set_type_codec("jsonb", encoder=json.dumps, decoder=json.loads, schema="pg_catalog")
    except (
        BaseException
    ):  # nobody else can close it: guards a failed setup, and asyncpg versions that query here
        conn.terminate()
        raise
    return conn


@asynccontextmanager
async def session(dsn: str, limit_s: float) -> AsyncIterator[Conn]:
    """A connection that is gone after `limit_s`, even if the server accepted it and then stopped answering.

    Cancelling the work isn't enough for that: the rollback, the unlock and the close that follow would each
    wait for the server too. Dropping the connection fails whichever of them is waiting, and an uncommitted
    transaction can't take effect after a thaw. A COMMIT already sent may."""
    loop = asyncio.get_running_loop()
    deadline = loop.time() + limit_s
    async with asyncio.timeout_at(deadline):
        conn = await connect(dsn)
    drop = loop.call_at(deadline, conn.terminate)
    try:
        yield conn
    finally:
        try:
            with suppress(Exception):  # the work is over: a goodbye that fails doesn't change how it went
                await conn.close(timeout=_CLOSE_WAIT_S)
        finally:
            drop.cancel()


async def audit(conn: Conn, action: str, entity: str, entity_id: str | None, payload: dict[str, Any]) -> None:
    """Append a system audit event in the caller's transaction (hash chain is computed by the DB trigger)."""
    await conn.execute(
        "INSERT INTO audit_event (actor_kind, action, entity, entity_id, payload) VALUES ('system', $1, $2, $3, $4)",
        action,
        entity,
        entity_id,
        payload,
    )


async def alert_admins(conn: Conn, severity: str, title: str, body: dict[str, Any]) -> int:
    """Raise an alert to every active admin. Returns how many were notified."""
    status: str = await conn.execute(
        """INSERT INTO alert_event (user_id, severity, title, body)
           SELECT id, $1, $2, $3 FROM app_user WHERE role = 'admin' AND is_active""",
        severity,
        title,
        body,
    )
    return int(status.split()[-1])
