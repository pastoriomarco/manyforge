"""Edge rejections counted per source in one-minute windows (C25, OD-549 (9))."""

from __future__ import annotations

from typing import Any

import pytest

from manyforge_headless_api.edge_rejections import (
    WINDOW_NS,
    EdgeRejectionWindows,
    record_windows,
    request_source,
)


class _Core:
    def __init__(self) -> None:
        self.records: list[dict[str, Any]] = []

    def record_request_rejections(self, **record: Any) -> dict[str, Any]:
        self.records.append(record)
        return {"recorded": True}


class _Clock:
    def __init__(self, now: int) -> None:
        self.now = now

    def __call__(self) -> int:
        return self.now


def _windows(capacity: int = 2, start: int = 5 * WINDOW_NS + 1_000):
    core, clock, timers = _Core(), _Clock(start), []
    windows = EdgeRejectionWindows(
        capacity,
        lambda records: record_windows(core, records),
        monotonic_ns=clock,
        wall_ns=lambda: clock.now + 1_000_000_000_000,
        timer=lambda delay, callback: timers.append((delay, callback)),
    )
    return windows, core, clock, timers


def _rejection(path: str) -> dict[str, Any]:
    return {"code": "invalid_request", "details": {path: "missing"}, "producer": "headless_api"}


def test_one_record_per_source_per_window_with_first_rejection_whole() -> None:
    windows, core, clock, timers = _windows()
    windows.rejected("10.0.0.1", _rejection("body.a"))
    windows.rejected("10.0.0.1", _rejection("body.b"))
    windows.rejected("10.0.0.2", _rejection("body.c"))
    windows.rejected("10.0.0.1", _rejection("body.d"))
    assert core.records == []
    # One timer, armed at the first rejection, for the window's end.
    assert len(timers) == 1
    assert timers[0][0] == pytest.approx((WINDOW_NS - 1_000) / 1e9)
    clock.now += WINDOW_NS
    timers[0][1]()
    by_source = {record["source"]: record for record in core.records}
    assert set(by_source) == {"10.0.0.1", "10.0.0.2"}
    first = by_source["10.0.0.1"]
    assert first["count"] == 3
    assert first["first_rejection"] == _rejection("body.a")
    assert first["window_end_ns"] - first["window_start_ns"] == WINDOW_NS
    # The fixed window: aligned to the minute on the monotonic clock.
    assert first["window_start_ns"] == 5 * WINDOW_NS + 1_000_000_000_000
    assert by_source["10.0.0.2"]["count"] == 1


def test_sources_beyond_capacity_count_in_other_sources() -> None:
    windows, core, clock, timers = _windows(capacity=1)
    windows.rejected("10.0.0.1", _rejection("a"))
    windows.rejected("10.0.0.2", _rejection("b"))
    windows.rejected("10.0.0.3", _rejection("c"))
    windows.rejected(None, _rejection("d"))
    windows.rejected("10.0.0.1", _rejection("e"))
    timers[0][1]()
    by_source = {record["source"]: record for record in core.records}
    assert by_source["10.0.0.1"]["count"] == 2
    # Never dropped (C3): one "other sources" entry, its first rejection.
    assert by_source[None]["count"] == 3
    assert by_source[None]["first_rejection"] == _rejection("b")
    assert sum(record["count"] for record in core.records) == 5


def test_no_record_for_an_empty_window() -> None:
    windows, core, clock, timers = _windows()
    windows.close()
    assert core.records == [] and timers == []
    windows.rejected("10.0.0.1", _rejection("a"))
    timers[0][1]()
    assert len(core.records) == 1
    # The next window saw nothing: no timer, no record.
    clock.now += 3 * WINDOW_NS
    windows.close()
    assert len(core.records) == 1 and len(timers) == 1


def test_a_late_rejection_closes_the_ended_window_first() -> None:
    windows, core, clock, timers = _windows()
    windows.rejected("10.0.0.1", _rejection("a"))
    clock.now += WINDOW_NS
    windows.rejected("10.0.0.1", _rejection("b"))
    assert [record["count"] for record in core.records] == [1]
    # The first window's own timer no longer closes the new one.
    timers[0][1]()
    assert len(core.records) == 1
    timers[1][1]()
    assert [record["first_rejection"] for record in core.records] == [
        _rejection("a"), _rejection("b"),
    ]


def test_capacity_is_refused_at_configuration() -> None:
    with pytest.raises(ValueError):
        EdgeRejectionWindows(0, lambda _records: None)


def test_request_source_is_the_client_address() -> None:
    assert request_source({"client": ("192.168.1.5", 50123)}) == "192.168.1.5"
    assert request_source({}) is None
