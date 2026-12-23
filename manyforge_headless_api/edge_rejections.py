"""Requests rejected at Headless's edge, counted per source (C25, OD-549 (9)).

A request rejected before it reaches any component (a malformed or
oversized body, a missing member, an unknown id), a connection over the
limit and a control session closed for a broken link rule are answered with
their error whole and no reference, and are not recorded one by one. Headless counts
these rejections per source (the client address) in fixed one-minute
windows; when a window closes with a nonzero count it writes one History
record per source (``requests_rejected``): the window's start and end, the
count and the window's first rejection whole.

The per-source table holds at most ``capacity`` sources, derived from the
Headless admission limit (OD-541): a new source beyond it in a window is
counted in one "other sources" entry, never dropped (C3).

Everything runs on the server's event loop (the exception handlers and the
body-size refusal count, the loop's own timer closes the window): memory
only, nothing locked, no thread of its own.
"""

from __future__ import annotations

import asyncio
from collections.abc import Callable, Mapping
from copy import deepcopy
import logging
import time
from typing import Any, Final

from .error_render import cut_to_ceiling
from .native import HeadlessApiError

_LOGGER = logging.getLogger(__name__)

#: The window's length: fixed one-minute windows on the monotonic clock.
WINDOW_NS: Final = 60_000_000_000


def _loop_timer(delay_s: float, callback: Callable[[], None]) -> None:
    asyncio.get_running_loop().call_later(delay_s, callback)


class EdgeRejectionWindows:
    """The current window's rejections per source, and its close."""

    def __init__(
        self,
        capacity: int,
        write: Callable[[list[dict[str, Any]]], None],
        *,
        monotonic_ns: Callable[[], int] = time.monotonic_ns,
        wall_ns: Callable[[], int] = time.time_ns,
        timer: Callable[[float, Callable[[], None]], None] = _loop_timer,
    ) -> None:
        if capacity < 1:
            # C16: a capacity is refused at configuration.
            raise ValueError("the edge-rejection source capacity must be at least 1")
        self._capacity = capacity
        # Takes one closed window's records, together.
        self._write = write
        self._monotonic_ns = monotonic_ns
        self._wall_ns = wall_ns
        self._timer = timer
        # The open window: its monotonic start and its wall-clock start; None
        # while no rejection arrived since the last close.
        self._start_ns: int | None = None
        self._start_wall_ns = 0
        # source -> [count, first rejection]; at most `capacity` entries.
        self._sources: dict[str, list[Any]] = {}
        # The "other sources" entry: [count, first rejection] or None.
        self._other: list[Any] | None = None

    def rejected(self, source: str | None, rejection: Mapping[str, Any]) -> None:
        """Count one rejection of ``source`` (its client address; None when
        the server names none: counted with the other sources)."""

        now = self._monotonic_ns()
        if self._start_ns is not None and now >= self._start_ns + WINDOW_NS:
            self.close()
        if self._start_ns is None:
            start = now - now % WINDOW_NS
            self._start_ns = start
            self._start_wall_ns = self._wall_ns() - (now - start)
            window = start
            self._timer(
                (start + WINDOW_NS - now) / 1e9, lambda: self._close_window(window)
            )
        if source is not None and source in self._sources:
            self._sources[source][0] += 1
        elif source is not None and len(self._sources) < self._capacity:
            self._sources[source] = [1, deepcopy(dict(rejection))]
        elif self._other is None:
            self._other = [1, deepcopy(dict(rejection))]
        else:
            self._other[0] += 1

    def _close_window(self, window: int) -> None:
        # A window already closed by a later rejection is not closed twice.
        if self._start_ns == window:
            self.close()

    def close(self) -> None:
        """Close the open window: one record per source with a count."""

        if self._start_ns is None:
            return
        start_wall = self._start_wall_ns
        entries = [(source, count, first) for source, (count, first) in self._sources.items()]
        if self._other is not None:
            entries.append((None, self._other[0], self._other[1]))
        self._start_ns = None
        self._sources = {}
        self._other = None
        self._write([{
            "source": source,
            "window_start_ns": start_wall,
            "window_end_ns": start_wall + WINDOW_NS,
            "count": count,
            "first_rejection": first,
        } for source, count, first in entries])


def record_windows(core: Any, records: list[dict[str, Any]]) -> None:
    """Hand one closed window's records to the core's History."""

    for record in records:
        try:
            core.record_request_rejections(**record)
        except Exception:  # noqa: BLE001 - a lost History line never fails a request
            _LOGGER.warning(
                "request_rejections_record_failed",
                extra={"source": record["source"], "lost_requests": record["count"]},
                exc_info=True,
            )


class EdgeRefusal(HeadlessApiError):
    """A request refused before it reached any owner (a missing or malformed
    key, a value of another application start): counted per source, unless a
    command's own record keeps it (its ``reference`` is set)."""


def invalid_request_rejection(code: str, producer: str, message: str) -> dict[str, Any]:
    """A request-validation refusal as the window keeps it: its message names
    each refused field and why (the field paths are the caller's, so the text
    is outside text)."""

    text = cut_to_ceiling(message)
    return {
        "code": code,
        "producer": producer,
        "external_text": {"text": text.text, "cut": text.cut},
    }


def refusal_rejection(error: HeadlessApiError) -> dict[str, Any]:
    """An ``EdgeRefusal`` as the window keeps it, whole."""

    kept = {"code": error.code, "producer": error.producer}
    for name in ("reason", "details", "cause", "external_text"):
        if value := getattr(error, name, None):
            kept[name] = value
    return kept


def request_source(scope: Mapping[str, Any]) -> str | None:
    """The client address of a request's ASGI scope (no port), or None."""

    client = scope.get("client")
    return str(client[0]) if client else None


__all__ = [
    "EdgeRefusal",
    "EdgeRejectionWindows",
    "WINDOW_NS",
    "invalid_request_rejection",
    "record_windows",
    "refusal_rejection",
    "request_source",
]
