"""History times at the REST/MCP edge: integer UTC nanoseconds in, the same
``*_wall`` ISO members out (names, nesting and null unchanged)."""

from __future__ import annotations

import re
from typing import Any

import pytest

from manyforge_headless_api.history_export import utc_ns_text, utc_text_ns
from manyforge_headless_api.history_time import (
    UNKNOWN_WALL,
    published_history_detail,
    published_history_page,
)
from manyforge_headless_api.service import HeadlessService

ISO = re.compile(r"^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]{9}Z$")
EXACT = 1_700_000_000_000_000_001
EXACT_TEXT = "2023-11-14T22:13:20.000000001Z"


@pytest.mark.parametrize(("value", "text"), [
    (EXACT, EXACT_TEXT),
    (str(EXACT), EXACT_TEXT),
    (0, "1970-01-01T00:00:00.000000000Z"),
    (999_999_999, "1970-01-01T00:00:00.999999999Z"),
    (2**63 - 1, "2262-04-11T23:47:16.854775807Z"),
])
def test_the_helper_renders_exact_nanoseconds_and_they_round_trip(value: Any, text: str) -> None:
    assert utc_ns_text(value) == text
    assert ISO.fullmatch(text)
    assert utc_text_ns(text) == int(value)


def test_a_null_time_stays_null_and_a_negative_one_is_refused() -> None:
    assert utc_ns_text(None) is None
    with pytest.raises(ValueError):
        utc_ns_text(-1)


def _event(payload: Any, *, event_type: str = "program_node_counts", utc: str | None = str(EXACT)) -> dict[str, Any]:
    return {
        "component": "manyforge.program", "event_id": "event-" + "0" * 32, "event_type": event_type,
        "occurred_at_ns": "5", "occurred_at_utc_ns": utc, "payload": payload,
        "schema_version": "manyforge.historian_event.v3", "severity": "INFO",
    }


COUNTS = {
    "schema_version": "manyforge.program_node_counts.v1",
    "window": {"from_utc_ns": str(EXACT), "to_utc_ns": str(EXACT + 1)},
    "nodes": [{"node_id": "n", "succeeded": 1, "failed": 0,
               "first_finished_utc_ns": str(EXACT), "last_finished_utc_ns": str(EXACT + 2)}],
    "totals": {"succeeded": 1, "failed": 0},
}
FLIGHT_RECORDER = {
    "schema_version": "manyforge.program_flight_recorder.v1", "program_run_id": 3,
    "trigger": {"kind": "stop", "at_utc_ns": str(EXACT), "code": None},
    "attempts": [{"node_attempt_id": 1, "started_at_utc_ns": str(EXACT),
                  "finished_at_utc_ns": str(EXACT + 5), "error": None}],
    "counts": {"window": {"from_utc_ns": str(EXACT), "to_utc_ns": str(EXACT + 1)},
               "totals": {"succeeded": 1, "failed": 0}, "parts": 1},
}
PREVIOUS_SESSION = {
    "schema_version": "manyforge.workbench_previous_session.v5",
    "report": {"shutdown": "unknown"},
    "application_end": {"ended_by": "process_exit", "ended_at_utc_ns": str(EXACT)},
    "started_at_utc_ns": None, "reported_at_utc_ns": str(EXACT + 9),
}


def _page(*events: dict[str, Any]) -> dict[str, Any]:
    return {"schema_version": "manyforge.historian_export_page.v1", "truncated": False,
            "next_before_sequence": None,
            "events": [{"sequence": index, "event": event, "occurred_at_utc_ns": event["occurred_at_utc_ns"]}
                       for index, event in enumerate(events, 1)]}


def test_an_event_keeps_its_rest_shape_with_the_time_rendered_from_nanoseconds() -> None:
    published = published_history_page(_page(_event(COUNTS)))
    event = published["events"][0]["event"]
    assert event["occurred_at_wall"] == EXACT_TEXT
    assert "occurred_at_utc_ns" not in event  # a full event never carried it on REST
    assert set(event) == {"component", "event_id", "event_type", "occurred_at_ns", "occurred_at_wall",
                          "payload", "schema_version", "severity"}
    # The stored row's own decimal text, as before.
    assert published["events"][0]["occurred_at_utc_ns"] == str(EXACT)


def test_program_node_counts_keep_their_wall_members() -> None:
    payload = published_history_page(_page(_event(COUNTS)))["events"][0]["event"]["payload"]
    assert payload["window"] == {"from_wall": EXACT_TEXT, "to_wall": "2023-11-14T22:13:20.000000002Z"}
    assert payload["nodes"][0]["first_finished_wall"] == EXACT_TEXT
    assert payload["nodes"][0]["last_finished_wall"] == "2023-11-14T22:13:20.000000003Z"
    assert payload["totals"] == {"succeeded": 1, "failed": 0}
    assert "_utc_ns" not in str(payload)


def test_a_flight_recorder_keeps_its_wall_members_at_every_depth() -> None:
    payload = published_history_page(
        _page(_event(FLIGHT_RECORDER, event_type="program_flight_recorder"))
    )["events"][0]["event"]["payload"]
    assert payload["trigger"] == {"kind": "stop", "at_wall": EXACT_TEXT, "code": None}
    assert payload["attempts"][0]["started_at_wall"] == EXACT_TEXT
    assert payload["attempts"][0]["finished_at_wall"] == "2023-11-14T22:13:20.000000006Z"
    assert payload["counts"]["window"]["from_wall"] == EXACT_TEXT
    assert all(ISO.fullmatch(value) for value in (
        payload["trigger"]["at_wall"], payload["attempts"][0]["started_at_wall"]))


def test_a_previous_session_report_keeps_its_wall_members_and_its_null() -> None:
    payload = published_history_page(
        _page(_event(PREVIOUS_SESSION, event_type="previous_session_report", utc=None))
    )["events"][0]["event"]
    assert payload["occurred_at_wall"] == UNKNOWN_WALL  # an unknown time has always shown so
    assert payload["payload"]["started_at_wall"] is None
    assert payload["payload"]["reported_at_wall"] == "2023-11-14T22:13:20.000000010Z"
    assert payload["payload"]["application_end"] == {
        "ended_by": "process_exit", "ended_at_wall": EXACT_TEXT}
    assert payload["payload"]["report"] == {"shutdown": "unknown"}


def test_the_clock_anchor_and_the_losses_publish_their_old_members() -> None:
    anchor = {"clock_owner": "headless:x", "code": "history_clock_anchor", "owner_monotonic_ns": "1",
              "raw_monotonic_ns": "2", "utc_ns": str(EXACT)}
    published = published_history_page(_page(
        _event(anchor, event_type="clock_anchor"),
        _event({"lost_count": 2, "first_lost_utc_ns": str(EXACT), "last_lost_utc_ns": EXACT + 1},
               event_type="records_lost")))
    assert published["events"][0]["event"]["payload"] == {
        "clock_owner": "headless:x", "code": "history_clock_anchor", "owner_monotonic_ns": "1",
        "raw_monotonic_ns": "2", "utc_wall": EXACT_TEXT}
    assert published["events"][1]["event"]["payload"] == {
        "lost_count": 2, "first_lost_wall": EXACT_TEXT, "last_lost_wall": "2023-11-14T22:13:20.000000002Z"}


def test_a_summary_keeps_both_its_wall_text_and_its_decimal_utc_member() -> None:
    summary = {"component": "c", "event_id": "event-" + "0" * 32, "event_type": "t", "occurred_at_ns": "5",
               "occurred_at_utc_ns": str(EXACT), "schema_version": "manyforge.historian_event_summary.v4"}
    published = published_history_page(
        {"events": [{"sequence": 1, "application_start_id": "a", "event": summary}], "truncated": False})
    assert published["events"][0]["event"] == {**summary, "occurred_at_wall": EXACT_TEXT}


def test_a_detail_publishes_its_event_and_its_sections() -> None:
    detail = {"schema_version": "manyforge.historian_detail.v1", "sequence": 1,
              "event": _event(FLIGHT_RECORDER, event_type="program_flight_recorder"),
              "sections": {"incident": {"available": True, "value": {"recorded_facts": FLIGHT_RECORDER}}}}
    published = published_history_detail(detail)
    assert published["event"]["occurred_at_wall"] == EXACT_TEXT
    assert published["event"]["payload"]["trigger"]["at_wall"] == EXACT_TEXT
    assert published["sections"]["incident"]["value"]["recorded_facts"]["trigger"]["at_wall"] == EXACT_TEXT


class _Core:
    def __init__(self, page: dict[str, Any], detail: dict[str, Any]) -> None:
        self.page, self.detail = page, detail

    def history(self, **_arguments: Any) -> dict[str, Any]:
        return self.page

    history_export = history

    def history_detail(self, _sequence: int) -> dict[str, Any]:
        return self.detail

    history_event = history_detail


def test_the_service_routes_publish_the_old_shape() -> None:
    page = _page(_event(COUNTS))
    detail = {"event": _event(COUNTS), "sections": {}, "sequence": 1}
    service = object.__new__(HeadlessService)
    service.core = _Core(page, detail)  # type: ignore[attr-defined]
    from manyforge_headless_api.history_query import HistorianQueryRequest

    query = HistorianQueryRequest()
    for read in (service.history_export,):
        assert read(query)["events"][0]["event"]["occurred_at_wall"] == EXACT_TEXT
    assert service.history_detail(1)["event"]["payload"]["window"]["from_wall"] == EXACT_TEXT
    assert service.history_event("event-" + "0" * 32)["event"]["occurred_at_wall"] == EXACT_TEXT


@pytest.mark.parametrize(("today", "published"), [
    ("2026-11-24T10:00:00.125+00:00", "2026-11-24T10:00:00.125000000Z"),
    ("2026-11-24T10:15:30.123Z", "2026-11-24T10:15:30.123000000Z"),
    ("2026-09-06T12:00:00.000000001Z", "2026-09-06T12:00:00.000000001Z"),
    ("2026-11-24T10:00:01+00:00", "2026-11-24T10:00:01.000000000Z"),
])
def test_the_text_of_today_round_trips_to_the_same_instant_at_full_precision(today: str, published: str) -> None:
    assert utc_ns_text(utc_text_ns(today)) == published
    assert utc_text_ns(published) == utc_text_ns(today)
