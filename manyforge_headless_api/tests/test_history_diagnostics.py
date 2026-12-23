"""On-demand diagnostics never infer missing effects or compare foreign clocks."""

from copy import deepcopy

import pytest
from pydantic import ValidationError

from manyforge_headless_api.history_diagnostics import (
    causal_references,
    forensic_bundle,
)
from manyforge_headless_api.history_query import (
    HistorianDebugRequest,
    HistorianDiscoveryRequest,
    HistorianQueryRequest,
)
from manyforge_headless_api.service import _history_page
from manyforge_headless_api.native import HeadlessApiError


def record(
    sequence,
    *,
    state="executing",
    kind="operation_state_updated",
    clock="kernel.1",
    time_ns=100,
    operation=1,
    revision=1,
):
    return {
        "sequence": sequence,
        "clock_owner": clock,
        "occurred_at_utc_ns": "1790000000000000000",
        "wall_clock_regressed": False,
        "condition_severity": "INFO",
        "persistence_digest": "sha256:" + "a" * 64,
        "event": {
            "schema_version": "manyforge.historian_event.v3",
            "event_id": f"event.{sequence}",
            "component": "manyforge.runtime",
            "event_type": kind,
            "severity": "INFO",
            "occurred_at_ns": str(time_ns),
            "occurred_at_wall": "2026-09-06T12:00:00Z",
            "payload": {
                "schema_version": "manyforge.operation_history_event.v3",
                "operation_id": operation,
                "native_sequence": sequence,
                "operation_revision": revision,
                "record_kind": kind,
                "journal_payload": {"operation_state": {"state": state, "program_run_id": 1}},
            },
        },
    }


def test_run_latency_pairs_exact_owner_clocks_and_retains_full_causal_facts():
    base = 31 * 365 * 86400 * 1_000_000_000
    events = [
        record(1, kind="operation_accepted", state="queued", time_ns=base),
        record(2, time_ns=base + 3),
        record(3, time_ns=base + 11, state="completed"),
        record(4, clock="kernel.restarted", state="completed", time_ns=2),
    ]
    payload = events[2]["event"]["payload"]
    payload["journal_payload"]["blackboard"] = {
        "grasp_confirmed": {"value": True, "attempt_id": "attempt.1"}
    }
    payload["references"] = {
        "scene_id": "scene.at.incident",
        "parent_program_run_id": "parent.1",
    }
    # Minted ids are integers (contract 1.5); references show their text.
    payload["nested"] = [{"operation_id": 1}, {"operation_id": 2}]
    events[2]["condition_severity"] = "ERROR"
    original = deepcopy(events)
    bundle = forensic_bundle(
        {
            "events": events[::-1],
            "truncated": True,
            "next_before_sequence": 1,
            "retention": {"pruned": True},
        },
        program_run_id="run.1",
        exported_at_ns=base,
    )
    assert events == original
    assert bundle["latency"]["acceptance_to_execution"]["p99"] == "3"
    assert bundle["latency"]["acceptance_to_terminal"]["p99"] == "11"
    assert bundle["execution_digest"]["incomplete_operation_count"] == 1
    assert bundle["execution_digest"]["operations"][0]["latest_state"]["state"] == "completed"
    incident = bundle["incidents"][0]
    assert incident["causal_references"]["operation_id"] == ["1", "2"]
    assert incident["causal_references"]["scene_id"] == ["scene.at.incident"]
    assert bundle["blackboard"]["samples"][0]["values"]["grasp_confirmed"]["value"] is True
    trace = bundle["normalized_trace"]
    assert trace["schema_version"] == "manyforge.ros2_medkit_trace.v2"
    assert trace["parent_run_ids"] == ["parent.1"]
    assert (
        trace["records"][2]["operation_id"] is None
    )  # ambiguity is not a fabricated unique identity
    assert trace["coverage"]["truncated"] is True
    assert trace["records"][0]["monotonic_ns"] == str(base)


def test_same_revision_source_order_survives_late_feedback_and_later_terminal_ack():
    accepted = record(1, state="queued", kind="operation_accepted", time_ns=100)
    executing = record(4, time_ns=103)  # arrived after terminal/acknowledgement
    executing["event"]["payload"]["native_sequence"] = 2
    completed = record(2, state="completed", time_ns=111)
    completed["event"]["payload"]["native_sequence"] = 3
    ack = record(
        3,
        state="completed",
        kind="operation_acknowledge_completed_accepted",
        time_ns=10_000,
    )
    ack["event"]["payload"]["native_sequence"] = 4
    page = {
        "events": [accepted, executing, completed, ack],
        "truncated": False,
        "next_before_sequence": None,
    }
    bundle = forensic_bundle(page, program_run_id="run.1", exported_at_ns=10_001)
    operation = bundle["execution_digest"]["operations"][0]
    assert operation["latest_state"]["state"] == "completed"
    assert operation["latest_native_sequence"] == 4
    assert operation["latest_revision"] == 1
    assert bundle["latency"]["acceptance_to_execution"]["p99"] == "3"
    assert bundle["latency"]["acceptance_to_terminal"]["p99"] == "11"


@pytest.mark.parametrize("late_order", [None, str(2**53 + 1)])
def test_private_capture_order_prevents_delayed_storage_rebound(late_order):
    current = record(1, state="stopped", time_ns=100)
    current["event"]["payload"]["journal_payload"]["operation_state"]["journal_capture_order"] = (
        str(2**63 - 1)
    )
    delayed = record(2, state="stopping", time_ns=100)
    if late_order is not None:
        delayed["event"]["payload"]["journal_payload"]["operation_state"][
            "journal_capture_order"
        ] = late_order
    bundle = forensic_bundle(
        {
            "events": [current, delayed],
            "truncated": False,
            "next_before_sequence": None,
        },
        program_run_id="run.1",
        exported_at_ns=101,
    )
    operation = bundle["execution_digest"]["operations"][0]
    assert operation["latest_state"]["state"] == "stopped"
    assert operation["latest_native_sequence"] == 1
    assert len(bundle["normalized_trace"]["records"]) == 2


def test_latency_uses_first_captured_terminal_not_first_stored_terminal():
    accepted = record(1, kind="operation_accepted", state="queued", time_ns=100)
    acknowledgement = record(
        2,
        kind="operation_acknowledge_completed_accepted",
        state="completed",
        time_ns=10_000,
    )
    completed = record(3, state="completed", time_ns=110)
    for event, order in ((accepted, 1), (acknowledgement, 3), (completed, 2)):
        event["event"]["payload"]["journal_payload"]["operation_state"]["journal_capture_order"] = (
            str(order)
        )
    bundle = forensic_bundle(
        {
            "events": [accepted, acknowledgement, completed],
            "truncated": False,
            "next_before_sequence": None,
        },
        program_run_id="run.1",
        exported_at_ns=10_001,
    )
    assert bundle["execution_digest"]["operations"][0]["latest_native_sequence"] == 2
    assert bundle["latency"]["acceptance_to_terminal"]["p99"] == "10"


@pytest.mark.parametrize(
    "payload", [None, "historical text", 12, [1, {"operation_id": "op.array"}]]
)
def test_export_preserves_every_valid_historical_json_root(payload):
    event = record(1)
    event["event"]["payload"] = payload
    bundle = forensic_bundle(
        {"events": [event], "truncated": False, "next_before_sequence": None},
        program_run_id=None,
        exported_at_ns=1,
    )
    assert bundle["normalized_trace"]["records"][0]["attributes"] == payload
    assert not bundle["execution_digest"]["operations"]


def test_missing_native_order_is_not_inferred_from_ingest_sequence_or_revision():
    event = record(1, state="completed")
    del event["event"]["payload"]["native_sequence"]
    bundle = forensic_bundle(
        {"events": [event], "truncated": False, "next_before_sequence": None},
        program_run_id="run.1",
        exported_at_ns=1,
    )
    operation = bundle["execution_digest"]["operations"][0]
    assert operation["latest_state"] is None
    assert operation["source_order_unknown_count"] == 1
    assert bundle["latency"]["acceptance_to_terminal"]["sample_count"] == 0


def test_clipped_reference_scan_never_claims_a_unique_identity():
    event = record(1)
    event["event"]["payload"] = [
        {"operation_id": "op.first"},
        *([0] * 8192),
        {"operation_id": "op.last"},
    ]
    bundle = forensic_bundle(
        {"events": [event], "truncated": False, "next_before_sequence": None},
        program_run_id=None,
        exported_at_ns=1,
    )
    row = bundle["normalized_trace"]["records"][0]
    assert row["references_truncated"] is True
    assert row["causal_references"]["operation_id"] == ["op.first"]
    assert row["operation_id"] is None


def test_unknown_clock_missing_blackboard_and_empty_latency_stay_explicit():
    bundle = forensic_bundle(
        {
            "events": [record(1, clock=None)],
            "truncated": False,
            "next_before_sequence": None,
        },
        program_run_id=None,
        exported_at_ns=10,
    )
    assert not bundle["blackboard"]["available"]
    assert bundle["latency"]["acceptance_to_terminal"]["sample_count"] == 0
    assert bundle["latency"]["acceptance_to_terminal"]["p99"] is None
    assert bundle["execution_digest"]["operations"] == []
    _, clipped = causal_references({"dense": [0] * 100_000})
    assert clipped
    with pytest.raises(ValueError, match="budget"):
        forensic_bundle({"events": [record(1)] * 257}, program_run_id=None, exported_at_ns=0)


def test_history_queries_pin_server_time_and_validate_identifiers_before_work():
    query = HistorianQueryRequest(
        recent_seconds=60, minimum_severity="ERROR", parent_node_attempt_id="2"
    )
    native = query.native_arguments(now_utc_ns=100_000_000_000)
    assert (native["start_utc_ns"], native["end_utc_ns"]) == (
        40_000_000_000,
        100_000_000_000,
    )
    assert native["severities"] == ["ERROR", "CRITICAL"]
    assert native["correlations"] == {"parent_node_attempt_id": "2"}
    assert HistorianDebugRequest(run_id="1").history_query().program_run_id == "1"
    for factory, values in (
        (HistorianQueryRequest, {"start_ns": 1}),
        (HistorianDebugRequest, {"run_id": "1", "program_run_id": "2"}),
        (HistorianDebugRequest, {"run_id": "run.1"}),
        (HistorianQueryRequest, {"operation_id": "op.1"}),
        (HistorianQueryRequest, {"stop_event_id": "3f9a/op1"}),
        # The Stop filter is the event id; the old name is gone.
        (HistorianQueryRequest, {"stop_id": "3f9a/stop1"}),
        (HistorianDiscoveryRequest, {"kind": "component", "after": "e\u0301"}),
        (HistorianQueryRequest, {"minimum_severity": "ERROR", "severities": ["INFO"]}),
        (HistorianQueryRequest, {"search": "xy"}),
    ):
        with pytest.raises(ValidationError):
            factory(**values)


@pytest.mark.parametrize(
    "events,cursor,truncated",
    [
        ([], None, True),
        ([record(2)], None, True),
        ([record(2), record(2)], 2, True),
        ([record(2)], 3, True),
        ([record(2)], 2, False),
        ([record(True)], None, False),
    ],
)
def test_invalid_native_cursor_never_drives_a_debug_export_loop(events, cursor, truncated):
    with pytest.raises(HeadlessApiError):
        _history_page(
            {
                "schema_version": "page",
                "events": events,
                "next_before_sequence": cursor,
                "truncated": truncated,
            },
            "page",
        )


@pytest.mark.parametrize(
    "events,cursor",
    [
        # The page ended at the store's scan bound: short, or empty.
        ([], 1),
        ([record(5)], 3),
        ([record(5)], 5),
    ],
)
def test_a_page_the_scan_bound_ended_continues_at_its_cursor(events, cursor):
    page = {
        "schema_version": "page",
        "events": events,
        "next_before_sequence": cursor,
        "truncated": True,
    }
    assert _history_page(page, "page") == page


# --- volatile motion trace debug-export member -------------------------------

from starlette.responses import JSONResponse

from manyforge_headless_api import service as service_module
from manyforge_headless_api.execution import ExecutionCommandClient
from manyforge_headless_api.tests.fake_gateway import FakeGateway
from manyforge_headless_api.service import (
    VOLATILE_MOTION_TRACE_MARGIN_BYTES,
    VOLATILE_MOTION_TRACE_MAX_BYTES,
    HeadlessService,
)

_MEMBER_OVERHEAD = len(',"volatile_motion_trace":') + VOLATILE_MOTION_TRACE_MARGIN_BYTES
_TRACE = {
    "schema_version": "manyforge.volatile_motion_trace.v3",
    "volatile": True,
    "coverage": {"truncated": False, "exported_bytes": 1},
    "goals": [{"goal_key": "g.1", "points": [{"sec": -1, "nanosec": 5}]}],
}


class _TraceExecution:
    def __init__(self, result):
        self.result = result
        self.allowances = []
        self.cursors = []

    def read_volatile_motion_trace(self, allowance_bytes, cursor=None):
        self.allowances.append(allowance_bytes)
        self.cursors.append(cursor)
        if isinstance(self.result, Exception):
            raise self.result
        return deepcopy(self.result)


def _export_service(monkeypatch, execution):
    monkeypatch.setattr(service_module.time, "time_ns", lambda: 1_000)
    service = HeadlessService(object(), object(), execution=execution, application_start_id="3f9a0000000000a1")
    service.history_export = lambda _query: {
        "schema_version": "manyforge.historian_export_page.v1",
        "events": [record(1)],
        "truncated": False,
        "next_before_sequence": None,
        "time_window": {"start_utc_ns": None, "end_utc_ns": None},
    }
    return service


def _body(content):
    return JSONResponse(content=content).body


def _baseline(monkeypatch):
    service = _export_service(monkeypatch, None)
    return _body(
        service.debug_export(HistorianQueryRequest(), include_volatile_motion_trace=False)
    )


def test_debug_export_includes_native_trace_unchanged_with_capped_allowance(monkeypatch):
    execution = _TraceExecution(_TRACE)
    bundle = _export_service(monkeypatch, execution).debug_export(HistorianQueryRequest())
    assert bundle["volatile_motion_trace"] == {"available": True, "trace": _TRACE}
    assert execution.allowances == [VOLATILE_MOTION_TRACE_MAX_BYTES]
    baseline = _baseline(monkeypatch)
    rendered = _body(bundle)
    # The member is appended after the unchanged historian bundle.
    assert rendered.startswith(baseline[:-1] + b',"volatile_motion_trace":')


def test_debug_export_allowance_is_exact_remaining_http_budget(monkeypatch):
    baseline = len(_baseline(monkeypatch))
    monkeypatch.setattr(service_module, "MAX_HTTP_RESPONSE_BYTES", baseline + 100_000)
    execution = _TraceExecution(_TRACE)
    _export_service(monkeypatch, execution).debug_export(HistorianQueryRequest())
    assert execution.allowances == [
        min(VOLATILE_MOTION_TRACE_MAX_BYTES, 100_000 - _MEMBER_OVERHEAD)
    ]


@pytest.mark.parametrize(
    "error,reason",
    [
        (HeadlessApiError("unknown_command", "unsupported"), "unknown_command"),
        (HeadlessApiError("execution_owner_unavailable", "timeout"), "execution_owner_unavailable"),
        (RuntimeError("boom"), "read_failed"),
    ],
)
def test_debug_export_survives_failed_trace_read_with_marker(monkeypatch, error, reason):
    bundle = _export_service(monkeypatch, _TraceExecution(error)).debug_export(
        HistorianQueryRequest()
    )
    assert bundle["volatile_motion_trace"] == {"available": False, "reason": reason}
    assert bundle["schema_version"] == "manyforge.debug_export.v1"
    without = _export_service(monkeypatch, None).debug_export(HistorianQueryRequest())
    assert without["volatile_motion_trace"] == {
        "available": False,
        "reason": "execution_unavailable",
    }


def test_debug_export_near_limit_uses_marker_or_leaves_baseline_identical(monkeypatch):
    baseline = _baseline(monkeypatch)
    marker = b',"volatile_motion_trace":{"available":false,"reason":"export_limit"}'
    monkeypatch.setattr(service_module, "MAX_HTTP_RESPONSE_BYTES", len(baseline) + 2_000)
    execution = _TraceExecution(_TRACE)
    bundle = _export_service(monkeypatch, execution).debug_export(HistorianQueryRequest())
    assert execution.allowances == []
    assert _body(bundle) == baseline[:-1] + marker + b"}"
    for room in (0, len(marker) - 1):
        monkeypatch.setattr(service_module, "MAX_HTTP_RESPONSE_BYTES", len(baseline) + room)
        bundle = _export_service(monkeypatch, execution).debug_export(HistorianQueryRequest())
        assert "volatile_motion_trace" not in bundle
        assert _body(bundle) == baseline
    assert execution.allowances == []


def test_debug_export_replaces_whole_inflated_trace_by_marker(monkeypatch):
    baseline = len(_baseline(monkeypatch))
    limit = baseline + 20_000
    monkeypatch.setattr(service_module, "MAX_HTTP_RESPONSE_BYTES", limit)
    inflated = {**_TRACE, "goals": [{"goal_key": "é" * 4_000}] * 4}
    execution = _TraceExecution(inflated)
    bundle = _export_service(monkeypatch, execution).debug_export(HistorianQueryRequest())
    assert execution.allowances == [20_000 - _MEMBER_OVERHEAD]
    assert bundle["volatile_motion_trace"] == {"available": False, "reason": "export_limit"}
    assert len(_body(bundle)) <= limit


def _trace_client(response):
    sent = []
    client = ExecutionCommandClient(FakeGateway(lambda command: sent.append(command) or response))
    return client, sent


def test_execution_client_reads_volatile_trace_with_attributed_allowance():
    ok = {
        "api_version": "manyforge.execution_command_response.v8",
        "ok": True,
        "command": "read_volatile_motion_trace",
        "trace": _TRACE,
    }
    client, sent = _trace_client(ok)
    assert client.read_volatile_motion_trace(4096) is _TRACE
    assert sent == [
        {
            "api_version": "manyforge.execution_command.v6",
            "command": "read_volatile_motion_trace",
            "allowance_bytes": 4096,
        }
    ]
    for bad in (
        {"api_version": ok["api_version"], "ok": False,
         "error": {"code": "unknown_command", "message": "unsupported"}},
    ):
        with pytest.raises(HeadlessApiError):
            _trace_client(bad)[0].read_volatile_motion_trace(4096)
    with pytest.raises(ValueError):
        client.read_volatile_motion_trace(0)


def test_execution_client_sends_the_trace_page_cursor_only_when_given():
    ok = {
        "api_version": "manyforge.execution_command_response.v8",
        "ok": True,
        "command": "read_volatile_motion_trace",
        "trace": _TRACE,
    }
    client, sent = _trace_client(ok)
    client.read_volatile_motion_trace(4096, "g.12")
    client.read_volatile_motion_trace(4096)
    assert [command.get("cursor") for command in sent] == ["g.12", None]
    assert "cursor" not in sent[1]


def test_debug_export_reads_the_trace_page_at_the_route_cursor(monkeypatch):
    execution = _TraceExecution(_TRACE)
    service = _export_service(monkeypatch, execution)
    service.debug_export(HistorianQueryRequest())
    service.debug_export(HistorianQueryRequest(), trace_cursor="s.1500.1.880")
    assert execution.cursors == [None, "s.1500.1.880"]


@pytest.mark.parametrize("cursor", ["g", "g.0", "g.12", "s", "s.1.2.3", "e", "e.1.0.2.3",
                                    "e." + ".".join(["18446744073709551615"] * 4)])
def test_debug_route_accepts_trace_cursors(cursor):
    request = HistorianDebugRequest.model_validate({"trace_cursor": cursor})
    assert request.trace_cursor == cursor
    # The History query never carries the trace cursor.
    assert "trace_cursor" not in request.history_query().model_dump()


@pytest.mark.parametrize("cursor", ["", "x", "g.", "g.1.2", "s.1", "s.1.2", "e.1.2.3",
                                    "g.-1", "g.1a", "G.1", "g.123456789012345678901"])
def test_debug_route_refuses_malformed_trace_cursors(cursor):
    with pytest.raises(ValidationError):
        HistorianDebugRequest.model_validate({"trace_cursor": cursor})


def _stop_row(sequence, kind, journal_payload):
    stored = record(sequence, kind=kind, operation=None, revision=None)
    payload = stored["event"]["payload"]
    payload["journal_payload"] = journal_payload
    payload["stop_event_id"] = journal_payload["event_id"]
    return stored


def test_stop_latency_comes_from_the_stop_event_completion_row():
    """H4: one sample per completed Stop event, completion minus acceptance on
    the Kernel's clock; acceptance rows and stage rows add none."""

    events = [
        _stop_row(1, "stop_event_accepted", {
            "schema_version": "manyforge.stop_event.v1", "row": "accepted",
            "event_id": 3, "accepted_at_ns": 1_000,
        }),
        _stop_row(2, "stop_event_completed", {
            "schema_version": "manyforge.stop_event.v1", "row": "completed",
            "event_id": 3, "applied": "stop_all", "result": "stopped",
            "accepted_at_ns": 1_000, "completed_at_ns": 251_000, "covered": [],
        }),
        # A completion earlier than its acceptance is no sample.
        _stop_row(3, "stop_event_completed", {
            "schema_version": "manyforge.stop_event.v1", "row": "completed",
            "event_id": 4, "applied": "halt", "result": "some_failed",
            "accepted_at_ns": 9_000, "completed_at_ns": 8_000, "covered": [],
        }),
    ]
    bundle = forensic_bundle(
        {"events": events, "truncated": False, "next_before_sequence": None},
        program_run_id=None,
        exported_at_ns=1,
    )
    latency = bundle["latency"]["stop_to_terminal"]
    assert latency["sample_count"] == 1
    assert latency["minimum"] == latency["maximum"] == "250000"
    # The Stop event id is a causal reference of each row.
    references = bundle["normalized_trace"]["records"][1]["causal_references"]
    assert references["stop_event_id"] == ["3"]


def test_debug_export_keeps_why_a_stop_ran_differently_than_asked():
    deviation = {
        "executed_mode": None,
        "failed_stages": [{
            "error": {
                "cause": {
                    "code": "motion_interrupt_backend_stop_failed", "producer": "kernel",
                    "reason": "soft_on_path_retimer_not_dispatchable",
                },
                "code": "motion_interrupt_backend_stop_failed",
                "details": {"joint": "joint2", "limit": 10.0, "peak_value": 12.5},
                "producer": "kernel",
                "reason": "controlled_stop_planner_failed",
            },
            "stage_index": 0, "stage_kind": "nominal",
        }],
        "hard_stop_fallback_reason": None,
        "hard_stop_level": None,
        "refused_modes": [],
    }
    row = _stop_row(1, "stop_event_completed", {
        "schema_version": "manyforge.stop_event.v1", "row": "completed",
        "event_id": 3, "applied": "stop_all", "result": "stopped",
        "accepted_at_ns": 1_000, "completed_at_ns": 251_000,
        "covered": [{"operation_id": 4, "participant_ordinal": 1, "deviation": deviation}],
    })
    bundle = forensic_bundle(
        {"events": [row], "truncated": False, "next_before_sequence": None},
        program_run_id=None,
        exported_at_ns=1,
    )
    exported = bundle["normalized_trace"]["records"][0]["attributes"]
    assert exported["journal_payload"]["covered"][0]["deviation"] == deviation


def test_debug_export_stops_after_eight_pages_empty_ones_counting(monkeypatch):
    monkeypatch.setattr(service_module.time, "time_ns", lambda: 1_000)
    service = HeadlessService(object(), object(), execution=None, application_start_id="3f9a0000000000a1")
    asked = []

    def export(query):
        asked.append(query.before_sequence)
        cursor = 1000 - len(asked)
        return {
            "schema_version": "manyforge.historian_export_page.v1",
            "events": [],
            "truncated": True,
            "next_before_sequence": cursor,
            "time_window": {"start_utc_ns": None, "end_utc_ns": None},
        }

    service.history_export = export
    bundle = service.debug_export(HistorianQueryRequest(), include_volatile_motion_trace=False)
    assert len(asked) == 8
    assert bundle["coverage"]["truncated"] is True
    assert bundle["coverage"]["next_before_sequence"] == 992


def test_debug_export_follows_pages_the_scan_bound_ended_without_events(monkeypatch):
    monkeypatch.setattr(service_module.time, "time_ns", lambda: 1_000)
    service = HeadlessService(object(), object(), execution=None, application_start_id="3f9a0000000000a1")
    window = {"start_utc_ns": None, "end_utc_ns": None}
    pages = {
        None: {"events": [], "truncated": True, "next_before_sequence": 900},
        900: {"events": [], "truncated": True, "next_before_sequence": 400},
        400: {"events": [record(300)], "truncated": True, "next_before_sequence": 300},
        300: {"events": [record(100)], "truncated": False, "next_before_sequence": None},
    }
    asked = []

    def export(query):
        asked.append(query.before_sequence)
        return {
            "schema_version": "manyforge.historian_export_page.v1",
            **pages[query.before_sequence],
            "time_window": window,
        }

    service.history_export = export
    bundle = service.debug_export(HistorianQueryRequest(), include_volatile_motion_trace=False)
    assert asked == [None, 900, 400, 300]
    assert bundle["coverage"]["truncated"] is False

    # A cursor that does not go below the one before it ends the export.
    stuck = {
        None: {"events": [], "truncated": True, "next_before_sequence": 900},
        900: {"events": [], "truncated": True, "next_before_sequence": 900},
    }
    pages = stuck
    with pytest.raises(HeadlessApiError):
        service.debug_export(HistorianQueryRequest(), include_volatile_motion_trace=False)


def test_every_debug_export_is_recorded_with_its_typed_filters(monkeypatch):
    # OD-598 (5): the debug export (and the MCP tool built on it) is a
    # History export, recorded once as `history_exported`.
    monkeypatch.setattr(service_module.time, "time_ns", lambda: 1_000)
    recorded = []

    class _Core:
        def record_history_export(self, record):
            recorded.append(record)
            return {"recorded": True}

    service = HeadlessService(_Core(), object(), execution=None, application_start_id="3f9a0000000000a1")
    service.history_export = lambda _query: {
        "schema_version": "manyforge.historian_export_page.v1",
        "events": [record(1)],
        "truncated": False,
        "next_before_sequence": None,
        "time_window": {"start_utc_ns": None, "end_utc_ns": None},
    }
    service.debug_export(
        HistorianQueryRequest(components=["manyforge.headless"], start_utc_ns=9_007_199_254_740_993,
                              before_sequence=5),
        include_volatile_motion_trace=False,
    )
    assert recorded == [{"filters": {"start_utc_ns": "9007199254740993",
                                     "components": ["manyforge.headless"]}}]
