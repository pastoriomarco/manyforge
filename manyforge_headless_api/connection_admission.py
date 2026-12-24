"""One admission at the single Headless listener (OD-541 (2), 2026-12-10).

REST, MCP over HTTP and the control WebSocket arrive on Headless's one
listener and cannot be told apart before a request is parsed, so the Stop
slots they hold on Headless's urgent link are bounded by one limit on the
connections the listener admits:

- The limit is a process ceiling derived from Headless's file-descriptor
  budget at serve start (C16), never a site setting: :func:`connection_capacity`.
- A connection over it is refused at connect: one typed answer
  (``headless_connection_limit_reached``, C21) written without waiting, then
  the connection is closed. An admitted connection's valid Stop is never
  refused.
- An admitted connection's slot is freed when the connection has closed and
  no Stop of it awaits the host's acceptance: never on a client disconnect
  alone, so a Stop sent before the disconnect keeps its slot until the host
  accepted it or the urgent link ended (OD-214).
- One Stop per admitted connection at a time: HTTP/1.1 answers a connection's
  requests in order, and the control WebSocket reads its next frame only after
  its Stop was accepted (control_session.py).

Everything here runs on the server's event loop (protocol callbacks, request
handlers and their futures' callbacks); nothing is locked.
"""

from __future__ import annotations

import json
import logging
import os
import resource
import time
from collections.abc import Callable, Mapping
from typing import Any

from .error_http_status import DEFAULT_HTTP_STATUS, HTTP_STATUS
from .native import HeadlessApiError

_LOGGER = logging.getLogger(__name__)

CONNECTION_LIMIT_CODE = "headless_connection_limit_reached"
# Headless's own descriptor ceiling: its RLIMIT_NOFILE soft limit, never more
# than this (a container's limit can be a million), as the Manager's
# (manager_command_clients.hpp, OD-529).
HEADLESS_DESCRIPTOR_CEILING = 4096
# The key of an admitted connection in its requests' ``scope["state"]``.
_SCOPE_KEY = "manyforge_admitted_connection"
# Refusals are counted per window; one log record per window (C25).
_REFUSAL_WINDOW_SECONDS = 60.0


def connection_capacity(ceiling: int, open_descriptors: int) -> int:
    """C16: the connections admitted at once. The descriptors left under the
    process ceiling once Headless's standing ones (``open_descriptors``) are
    counted, halved: each admitted connection holds its own descriptor and
    one for the owner exchange its request makes. 0: none, refused at
    configuration."""

    bounded = min(ceiling, HEADLESS_DESCRIPTOR_CEILING)
    return max(0, (bounded - open_descriptors) // 2)


def headless_connection_capacity() -> int:
    """:func:`connection_capacity` of this process now (its RLIMIT_NOFILE soft
    limit and its open descriptors), read once at serve start."""

    soft, _hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    ceiling = HEADLESS_DESCRIPTOR_CEILING if soft == resource.RLIM_INFINITY else soft
    # listdir's own directory descriptor is not a standing one.
    return connection_capacity(ceiling, len(os.listdir("/proc/self/fd")) - 1)


class AdmittedConnection:
    """One admitted connection's slot."""

    __slots__ = ("_admission", "_stops", "_closed", "_released")

    def __init__(self, admission: "HeadlessConnectionAdmission") -> None:
        self._admission = admission
        self._stops = 0
        self._closed = False
        self._released = False

    def stop_started(self) -> None:
        """A Stop of this connection is on its way to the host."""

        self._stops += 1

    def stop_settled(self) -> None:
        """That Stop's acceptance (or refusal, or the link's end) returned."""

        self._stops -= 1
        self._release_if_done()

    def closed(self) -> None:
        """The connection closed (the client, the server, or a refusal)."""

        self._closed = True
        self._release_if_done()

    def _release_if_done(self) -> None:
        if self._closed and self._stops == 0 and not self._released:
            self._released = True
            self._admission._release()


class HeadlessConnectionAdmission:
    """The listener's one connection limit and its admitted connections."""

    def __init__(self, *, clock: Callable[[], float] = time.monotonic) -> None:
        # Nothing is admitted before :meth:`configure` (the listener opens
        # after the application started).
        self._limit = 0
        self._admitted = 0
        self._refused = 0
        self._clock = clock
        self._window_start: float | None = None
        self._window_refused = 0
        # Counts a refused connection by its client address (on the event
        # loop); None before the application started and after it stopped.
        self.refused_observer: Callable[[str | None, Mapping[str, Any]], None] | None = None

    def configure(self, limit: int) -> None:
        """Sets the limit at serve start; none left refuses the start."""

        if limit < 1:
            raise HeadlessApiError(
                CONNECTION_LIMIT_CODE, details={"maximum_admitted": limit}
            )
        self._limit = limit

    @property
    def limit(self) -> int:
        return self._limit

    def admit(self, client_address: str | None = None) -> AdmittedConnection | None:
        """A new connection's slot, or None: over the limit."""

        if self._admitted >= self._limit:
            self._refused += 1
            if self.refused_observer is not None:
                self.refused_observer(client_address, {
                    "code": CONNECTION_LIMIT_CODE,
                    "details": {"maximum_admitted": self._limit},
                    "producer": "headless_api",
                })
            else:
                self._log_refusal()
            return None
        self._admitted += 1
        return AdmittedConnection(self)

    def _release(self) -> None:
        self._admitted -= 1

    def _log_refusal(self) -> None:
        now = self._clock()
        if self._window_start is None or now - self._window_start >= _REFUSAL_WINDOW_SECONDS:
            if self._window_refused:
                _LOGGER.warning(
                    "Headless refused %d connections at its connection limit %d "
                    "in the last window",
                    self._window_refused, self._limit,
                )
            self._window_start = now
            self._window_refused = 0
            _LOGGER.warning(
                "Headless refused a connection: %s (maximum_admitted=%d)",
                CONNECTION_LIMIT_CODE, self._limit,
            )
        self._window_refused += 1

    def refusal(self) -> bytes:
        """The one typed answer of a refused connection (C21): Headless's
        error answer of ``headless_connection_limit_reached``, then close."""

        error = HeadlessApiError(
            CONNECTION_LIMIT_CODE, details={"maximum_admitted": self._limit}
        )
        body = json.dumps(
            {
                "detail": {
                    "code": error.code,
                    "details": error.details,
                    "message": str(error),
                    "producer": error.producer,
                    "request_id": None,
                }
            },
            separators=(",", ":"),
        ).encode("utf-8")
        status = HTTP_STATUS.get(CONNECTION_LIMIT_CODE, DEFAULT_HTTP_STATUS)
        head = (
            f"HTTP/1.1 {status} Service Unavailable\r\n"
            "content-type: application/json\r\n"
            f"content-length: {len(body)}\r\n"
            "connection: close\r\n\r\n"
        ).encode("ascii")
        return head + body

    def status(self) -> dict[str, Any]:
        return {
            "maximum_admitted": self._limit,
            "admitted": self._admitted,
            "refused": self._refused,
        }


def admitted_connection(scope: Mapping[str, Any]) -> AdmittedConnection | None:
    """The admitted connection a request or WebSocket arrived on; None for an
    in-process ASGI caller (no listener)."""

    state = scope.get("state")
    return None if state is None else state.get(_SCOPE_KEY)


def admitted_protocols(
    admission: HeadlessConnectionAdmission,
) -> tuple[type, type | None]:
    """The listener's HTTP and WebSocket protocol classes (uvicorn's own,
    as it picks them) with the admission at connect.

    The HTTP protocol admits each new connection; the WebSocket protocol
    takes over an upgraded connection (and its slot) from it, so the slot is
    closed by whichever protocol holds the connection when it ends. The slot
    reaches each request through ``scope["state"]``.
    """

    from uvicorn.protocols.http.auto import AutoHTTPProtocol
    from uvicorn.protocols.websockets.auto import AutoWebSocketsProtocol

    class AdmittedHttpProtocol(AutoHTTPProtocol):  # type: ignore[misc, valid-type]
        _admitted: AdmittedConnection | None = None

        def connection_made(self, transport: Any) -> None:  # type: ignore[override]
            peer = transport.get_extra_info("peername")
            admitted = admission.admit(str(peer[0]) if peer else None)
            if admitted is None:
                # C21: one typed answer, written without waiting, then closed.
                transport.write(admission.refusal())
                transport.close()
                return
            self._admitted = admitted
            # Each request's scope["state"] is a copy of this; an upgraded
            # WebSocket protocol is made with it too.
            self.app_state = {**self.app_state, _SCOPE_KEY: admitted}
            super().connection_made(transport)

        def connection_lost(self, exc: Exception | None) -> None:
            if self._admitted is None:
                return
            try:
                super().connection_lost(exc)
            finally:
                self._admitted.closed()

    if AutoWebSocketsProtocol is None:
        return AdmittedHttpProtocol, None

    class AdmittedWebSocketProtocol(AutoWebSocketsProtocol):  # type: ignore[misc, valid-type]
        def connection_lost(self, exc: Exception | None) -> None:
            try:
                super().connection_lost(exc)
            finally:
                admitted = self.app_state.get(_SCOPE_KEY)
                if admitted is not None:
                    admitted.closed()

    return AdmittedHttpProtocol, AdmittedWebSocketProtocol


__all__ = [
    "CONNECTION_LIMIT_CODE",
    "HEADLESS_DESCRIPTOR_CEILING",
    "AdmittedConnection",
    "HeadlessConnectionAdmission",
    "admitted_connection",
    "admitted_protocols",
    "connection_capacity",
    "headless_connection_capacity",
]
