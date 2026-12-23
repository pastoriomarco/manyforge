"""What ended differently than asked is in History once, with its cause and
who asked; repeats are counted."""

from __future__ import annotations

from types import SimpleNamespace
from typing import Any

from fastapi.testclient import TestClient
import pytest

from manyforge_headless_api.activity_history import bind_request_caller, unbind_request_caller
from manyforge_headless_api.app import create_app
from manyforge_headless_api.models import ManagerApplyAcknowledgementContext
from manyforge_headless_api.native import HeadlessApiError
from manyforge_headless_api.tests.test_app import FakeExecution, FakeManager, _service
from manyforge_headless_api.tests.test_command_history import _commands, _Core


class _RejectionCore(_Core):
    def __init__(self) -> None:
        super().__init__()
        self.rejections: list[dict[str, Any]] = []

    def record_request_rejections(self, **window: Any) -> dict[str, Any]:
        self.rejections.append(window)
        return {"recorded": True}


@pytest.fixture
def mcp_caller():
    token = bind_request_caller("req.9", "mcp")
    yield {"request_id": "req.9", "transport": "mcp", "assurance": "unverified"}
    unbind_request_caller(token)


def _mock_input(value: Any) -> Any:
    return SimpleNamespace(
        signal=SimpleNamespace(component_id="arm", signal_name="DI3"), value=value)


def test_a_refused_mock_input_names_signal_value_and_caller_once(mcp_caller) -> None:
    core = _Core()
    refusal = {"code": "mock_io_input_unavailable", "producer": "kernel"}
    service = _service(core, FakeManager(), SimpleNamespace(
        set_mock_io_input=lambda _request: {"ok": False, "error": refusal}))
    for _ in range(20):
        assert service.execution_set_mock_io_input(_mock_input(True))["ok"] is False
    [row] = _commands(core)
    assert (row["subject"], row["outcome"], row["error"]) == ("mock_input_set", "refused", refusal)
    assert row["caller"] == mcp_caller
    assert {name: row["command"][name] for name in ("component_id", "signal_id", "value")} == {
        "component_id": "arm", "signal_id": "DI3", "value": "true"}
    service.command_history.close()
    assert _commands(core)[1]["command"]["repeat_count"] == 19


def test_an_apply_acknowledgement_names_who_acknowledged(mcp_caller) -> None:
    core = _Core()
    service = _service(core, FakeManager(), FakeExecution())
    context = ManagerApplyAcknowledgementContext(request_key="a1" * 16, source_label="operator_ui")
    service.manager_apply_acknowledge(4, 1, context)
    [row] = _commands(core)
    assert (row["subject"], row["outcome"]) == ("apply_acknowledge", "succeeded")
    assert (row["command"]["apply_id"], row["command"]["apply_generation"]) == (4, 1)
    assert row["caller"] == {**mcp_caller, "source_label": "operator_ui", "request_key": "a1" * 16}


def test_a_release_for_new_that_released_nothing_records_nothing() -> None:
    core = _Core()
    service = _service(core, FakeManager(), FakeExecution())
    released: list[Any] = [None, {"apply_id": 7, "apply_generation": 2}]
    service.manager = SimpleNamespace(  # type: ignore[assignment]
        release_failed_apply_for_new=lambda _context: {"ok": True, "released": released.pop(0)})
    context = ManagerApplyAcknowledgementContext(request_key="a1" * 16, source_label="operator_ui")
    service.manager_apply_release_for_new(context)
    assert _commands(core) == []
    service.manager_apply_release_for_new(context)
    [row] = _commands(core)
    assert (row["subject"], row["command"]["apply_id"]) == ("apply_release_for_new", 7)


def test_a_scene_failure_names_its_apply_and_none_held_reads_nothing() -> None:
    core = _Core()
    service = _service(core, FakeManager(), FakeExecution())
    service.program_applied_status = lambda: pytest.fail("read on every refresh")  # type: ignore
    assert service.initial_scene_status() == {"initial_scene_failure": None}
    error = {"code": "scene_clear_failed", "cause": {"code": "scene_owner_unavailable",
                                                      "producer": "headless_api"}}
    service._record_scene_preparation("failed", error, (3, 1, "digest"))
    [row] = _commands(core)
    assert row["error"] == error
    assert (row["subject"], row["command"]["apply_id"]) == ("scene_preparation", 3)


def _group(monkeypatch, core: _Core, first_end: dict[str, Any], *, stop: bool = False):
    class ImmediateThread:
        def __init__(self, *, target, args=(), **_kwargs):
            self.target, self.args = target, args

        def start(self):
            self.target(*self.args)

    monkeypatch.setattr("manyforge_headless_api.service.Thread", ImmediateThread)
    service = _service(core, FakeManager(), FakeExecution())
    states = [{"component_id": name, "lifecycle": "prepared", "capabilities": []}
              for name in ("arm1", "arm2", "arm3")]
    service.component_model = lambda: SimpleNamespace(component_states=states)  # type: ignore
    service.manager_graph = lambda: {"cell_graph": {"components": []}}  # type: ignore
    stops = [None]
    service._last_stop_event_id = lambda: stops[-1]  # type: ignore
    row = {"cause_code": None, "vendor_code": None, "stop_code": None, "stop_vendor_code": None,
           "eligibility": "ready"}
    service.component_recovery_preflight = lambda component_id: {  # type: ignore
        "snapshot_id": component_id,
        "components": [{"component_id": component_id, "cause": None, "eligibility": "ready"}]}

    def dispatch(component_id, _confirmation):
        states[0]["last_action"] = {"action": "enable", "started_at_ns": 123, **first_end}
        if stop:
            stops.append(8)
        return 123

    service._dispatch_recover_enable = dispatch  # type: ignore
    targets = [{"component_id": name, "recovery_preflight": {
        "snapshot_id": name, "confirmed": [{"component_id": name, **row}]}}
        for name in ("arm1", "arm2", "arm3")]
    service.component_recover_enable_group(targets)
    return [record for record in core.activity if record["kind"] == "component_action"]


def test_the_members_a_group_did_not_get_to_name_why_and_who(monkeypatch, mcp_caller) -> None:
    core = _Core()
    rows = _group(monkeypatch, core, {"outcome": "failed", "error": {
        "code": "component_enable_failed", "producer": "kernel", "details": {"x": 1}}})
    # arm1's own end is the host's record.
    assert [(row["subject"], row["outcome"]) for row in rows] == [
        ("arm2", "refused"), ("arm3", "refused")]
    assert rows[0]["error"] == {
        "code": "component_group_action_ended",
        "details": {"component_id": "arm1", "action": "enable"},
        "cause": {"code": "component_enable_failed", "producer": "kernel"},
    }
    assert rows[0]["caller"] == mcp_caller


def test_the_members_a_stop_kept_from_a_group_are_interrupted(monkeypatch) -> None:
    rows = _group(monkeypatch, _Core(), {"outcome": "succeeded"}, stop=True)
    assert [(row["subject"], row["outcome"], row["error"]["code"]) for row in rows] == [
        (name, "interrupted", "component_action_interrupted_by_stop") for name in ("arm2", "arm3")]


def test_a_group_refused_as_a_whole_is_one_command(monkeypatch) -> None:
    core = _Core()
    service = _service(core, FakeManager(), FakeExecution())
    service.component_model = lambda: SimpleNamespace(component_states=[])  # type: ignore
    service.manager_graph = lambda: {"cell_graph": {"components": []}}  # type: ignore
    with pytest.raises(HeadlessApiError):
        service.component_recover_enable_group([{"component_id": "gone", "recovery_preflight": {}}])
    [row] = _commands(core)
    assert (row["subject"], row["outcome"]) == ("component_recover_enable", "refused")
    assert row["error"]["code"] == "component_not_found"
    assert (row["command"]["action"], row["command"]["members"]) == ("enable", 1)


def test_malformed_requests_are_one_record_per_window_not_one_each() -> None:
    core = _RejectionCore()
    service = _service(core, FakeManager(), FakeExecution())
    with TestClient(create_app(service=service), client=("192.168.1.9", 50123)) as client:
        for index in range(30):
            assert client.post("/api/program/runs", json={"unknown": index}).status_code == 422
        assert core.rejections == []
    # Closed at shutdown: one record with the count and the first one whole.
    [window] = core.rejections
    assert window["count"] == 30
    assert window["source"] == "192.168.1.9"
    assert window["first_rejection"]["producer"]
    assert window["first_rejection"]["code"]


def test_composers_command_ends_and_rejections_are_recorded_through_headless() -> None:
    core = _RejectionCore()
    service = _service(core, FakeManager(), FakeExecution())
    error = {"code": "scenario_document_invalid", "producer": "composer",
             "external_text": {"text": "line 3", "cut": False}}
    with TestClient(create_app(service=service)) as client:
        for _ in range(3):
            answer = client.post("/api/execution/history/command-outcomes", json={
                "command": "scenario_load", "outcome": "refused", "error": error,
                "facts": {"scenario_id": "cell-pick", "step": "prepare"},
            }, headers={"X-Request-ID": "composer.7"})
            assert answer.status_code == 200, answer.text
        assert client.post("/api/execution/history/request-rejections", json={
            "source": "192.168.1.7", "window_start_ns": "1", "window_end_ns": "10", "count": 4,
            "first_rejection": {"code": "composer_request_body_oversized", "producer": "composer"},
        }).status_code == 200
    first, closing = _commands(core)
    assert (first["subject"], first["outcome"], first["error"]) == ("scenario_load", "refused", error)
    assert (first["command"]["scenario_id"], first["command"]["step"]) == ("cell-pick", "prepare")
    assert first["caller"]["request_id"] == "composer.7"
    assert closing["command"]["repeat_count"] == 2
    [window] = core.rejections
    assert (window["source"], window["count"]) == ("192.168.1.7", 4)


@pytest.mark.parametrize("cause", [
    {}, {"code": ["x"]}, {"code": {"a": 1}}, {"code": ""}, {"code": "x", "reason": {"a": 1}}])
def test_a_cause_without_a_text_code_or_reason_is_refused(cause) -> None:
    core = _RejectionCore()
    service = _service(core, FakeManager(), FakeExecution())
    with TestClient(create_app(service=service)) as client:
        answer = client.post("/api/execution/history/command-outcomes", json={
            "command": "scenario_load", "outcome": "refused",
            "error": {"code": "scenario_document_invalid", "cause": cause}})
        assert answer.status_code == 422, answer.text
        assert answer.json()["detail"]["code"] == "invalid_request"
    assert _commands(core) == []


def test_a_cause_keeps_its_other_members() -> None:
    core = _RejectionCore()
    service = _service(core, FakeManager(), FakeExecution())
    cause = {"code": "link_lost", "reason": "closed", "producer": "manager",
             "details": {"path": "a"}}
    with TestClient(create_app(service=service)) as client:
        assert client.post("/api/execution/history/command-outcomes", json={
            "command": "scenario_load", "outcome": "refused",
            "error": {"code": "scenario_document_invalid", "cause": cause}}).status_code == 200
    assert _commands(core)[0]["error"]["cause"] == cause
