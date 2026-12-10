"""Payload-neutral bounded viewer fanout (the point-cloud stream's).

No versioned viewer schema, manifest/frame encoder, runtime sampler, or route is
defined here.
"""
from __future__ import annotations

import asyncio
import math
import threading
from dataclasses import dataclass, field
from typing import Any

from fastapi import WebSocket


@dataclass(frozen=True)
class ViewerTransportItem:
    """One opaque already-built payload generation."""

    sequence: int
    payload: str | bytes


@dataclass
class _FanoutClient:
    client_id: str
    websocket: WebSocket
    event: asyncio.Event = field(default_factory=asyncio.Event)
    pending: ViewerTransportItem | None = None
    sent: int = 0
    replaced: int = 0
    send_errors: int = 0
    send_timeouts: int = 0
    closed: bool = False


class BoundedViewerFanout:
    """Capacity-one payload-neutral fanout with independent client writers.

    Producers perform no socket I/O.  Each client owns exactly one replaceable
    latest slot, and the cross-thread ingress is itself capacity one.
    """

    def __init__(self, *, send_timeout_s: float = 2.0) -> None:
        if not math.isfinite(send_timeout_s) or send_timeout_s <= 0.0:
            raise ValueError("send_timeout_s must be finite and positive")
        self._send_timeout_s = float(send_timeout_s)
        self._clients: dict[str, _FanoutClient] = {}
        self._lock = asyncio.Lock()
        self._loop: asyncio.AbstractEventLoop | None = None
        self._published = 0
        self._retired_sent = 0
        self._retired_replaced = 0
        self._retired_send_errors = 0
        self._retired_send_timeouts = 0
        self._ingress_lock = threading.Lock()
        self._ingress_pending: ViewerTransportItem | None = None
        self._ingress_drain_scheduled = False
        self._ingress_replacements = 0
        self._ingress_schedule_failures = 0

    async def attach(self, websocket: WebSocket, *, client_id: str) -> None:
        client = str(client_id).strip()
        if not client:
            raise ValueError("client_id must not be empty")
        loop = asyncio.get_running_loop()
        async with self._lock:
            if self._loop is not None and self._loop is not loop:
                raise RuntimeError("viewer fanout cannot span event loops")
            if client in self._clients:
                raise ValueError(f"viewer client already attached: {client}")
            self._loop = loop
            self._clients[client] = _FanoutClient(
                client_id=client,
                websocket=websocket,
            )

    async def detach(self, client_id: str) -> None:
        async with self._lock:
            client = self._clients.pop(client_id, None)
            if client is None:
                return
            self._retired_sent += client.sent
            self._retired_replaced += client.replaced
            self._retired_send_errors += client.send_errors
            self._retired_send_timeouts += client.send_timeouts
            client.closed = True
            client.event.set()

    async def publish(self, item: ViewerTransportItem) -> None:
        async with self._lock:
            self._published += 1
            for client in self._clients.values():
                self._offer_locked(client, item)

    async def offer_to_client(
        self,
        client_id: str,
        item: ViewerTransportItem,
    ) -> None:
        async with self._lock:
            client = self._clients.get(client_id)
            if client is not None:
                self._offer_locked(client, item)

    @staticmethod
    def _offer_locked(
        client: _FanoutClient,
        item: ViewerTransportItem,
    ) -> None:
        if client.closed:
            return
        if client.pending is not None:
            client.replaced += 1
        client.pending = item
        client.event.set()

    def publish_threadsafe(self, item: ViewerTransportItem) -> bool:
        loop = self._loop
        if loop is None or loop.is_closed():
            return False
        schedule = False
        with self._ingress_lock:
            if self._ingress_pending is not None:
                self._ingress_replacements += 1
            self._ingress_pending = item
            if not self._ingress_drain_scheduled:
                self._ingress_drain_scheduled = True
                schedule = True
        if not schedule:
            return True
        try:
            loop.call_soon_threadsafe(self._start_ingress_drain)
        except RuntimeError:
            with self._ingress_lock:
                self._ingress_pending = None
                self._ingress_drain_scheduled = False
                self._ingress_schedule_failures += 1
            return False
        return True

    def _start_ingress_drain(self) -> None:
        asyncio.create_task(self._drain_threadsafe_ingress())

    async def _drain_threadsafe_ingress(self) -> None:
        while True:
            with self._ingress_lock:
                item = self._ingress_pending
                self._ingress_pending = None
                if item is None:
                    self._ingress_drain_scheduled = False
                    return
            await self.publish(item)

    async def send_loop(self, client_id: str) -> None:
        while True:
            async with self._lock:
                client = self._clients.get(client_id)
                if client is None or client.closed:
                    return
                event = client.event
            await event.wait()
            async with self._lock:
                current = self._clients.get(client_id)
                if current is not client or client.closed:
                    return
                item = client.pending
                client.pending = None
                client.event.clear()
            if item is None:
                continue
            try:
                if isinstance(item.payload, bytes):
                    operation = client.websocket.send_bytes(item.payload)
                else:
                    operation = client.websocket.send_text(item.payload)
                await asyncio.wait_for(operation, timeout=self._send_timeout_s)
                async with self._lock:
                    current = self._clients.get(client_id)
                    if current is client:
                        client.sent += 1
            except asyncio.TimeoutError:
                async with self._lock:
                    current = self._clients.get(client_id)
                    if current is client:
                        client.send_timeouts += 1
                raise
            except Exception:
                async with self._lock:
                    current = self._clients.get(client_id)
                    if current is client:
                        client.send_errors += 1
                raise

    async def status(self) -> dict[str, Any]:
        async with self._lock:
            clients = {
                client_id: {
                    "pending": client.pending is not None,
                    "sent": client.sent,
                    "replaced": client.replaced,
                    "send_errors": client.send_errors,
                    "send_timeouts": client.send_timeouts,
                }
                for client_id, client in self._clients.items()
            }
            with self._ingress_lock:
                ingress_pending = self._ingress_pending is not None
                ingress_replacements = self._ingress_replacements
                ingress_schedule_failures = self._ingress_schedule_failures
            return {
                "client_count": len(clients),
                "published": self._published,
                "sent_total": (
                    self._retired_sent
                    + sum(client.sent for client in self._clients.values())
                ),
                "replaced_total": (
                    self._retired_replaced
                    + sum(client.replaced for client in self._clients.values())
                ),
                "send_errors_total": (
                    self._retired_send_errors
                    + sum(client.send_errors for client in self._clients.values())
                ),
                "send_timeouts_total": (
                    self._retired_send_timeouts
                    + sum(client.send_timeouts for client in self._clients.values())
                ),
                "ingress_pending": ingress_pending,
                "ingress_replacements": ingress_replacements,
                "ingress_schedule_failures": ingress_schedule_failures,
                "clients": clients,
            }


__all__ = [
    "BoundedViewerFanout",
    "ViewerTransportItem",
]
