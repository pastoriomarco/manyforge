"""Component model v2: mirrors,
readiness, group-action order, the REST surface and the `/ws/control`
events."""

from __future__ import annotations

import threading
from typing import Any

import pytest
from fastapi.testclient import TestClient

from manyforge_headless_api.app import create_app
from manyforge_headless_api.component_model import (
    ComponentModel,
    enable_all_targets,
    group_action_order,
    manual_operation_resident,
    prepare_all_targets,
    parse_component_model,
    CycleUnknown,
    run_cycle_facts,
    run_readiness,
    wait_for_action,
)
from manyforge_headless_api.component_overview import build_component_overview
from manyforge_headless_api.error_render import render_error, typed_error
from manyforge_headless_api.control_state import (
    _component_model_events,
    control_shell_fact_key,
)
from manyforge_headless_api.native import HeadlessApiError
from manyforge_headless_api.program_runner_client import ProgramRunnerClient
from manyforge_headless_api.tests.test_app import (
    FakeCore,
    FakeExecution,
    FakeManager,
    FakeProgramRunner,
    _service,
)


def _state(component_id: str, lifecycle: str = "enabled", **extra: Any) -> dict[str, Any]:
    return {
        "component_id": component_id,
        "lifecycle": lifecycle,
        "activity": "idle",
        "streams": [{"stream_id": "joints", "freshness": "fresh", "age_ns": 5}],
        "capabilities": ["reset_position"],
        "observed_at_ns": 10,
        **extra,
    }


# The host's FaultValue / ComponentStopValue (execution_host_responses.cpp):
# no text of ManyForge's own (OD-518 D-C4), the controller's text marked.
_FAULT = {
    "code": "fault_protective_stop",
    "external_text": {"text": "Robot stopped itself", "cut": False},
    "clearable": True,
    "operator_action": "enable",
    "since_ns": 3,
    "since_utc_ns": 4,
}


def _stop(**extra: Any) -> dict[str, Any]:
    return {"code": "estop", "since_ns": 1, "since_utc_ns": 2, **extra}


def _typed(reasons: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """The typed reasons without the REST-rendered `message`."""

    return [{key: value for key, value in reason.items() if key != "message"}
            for reason in reasons]


def _fault_cause(fault: dict[str, Any] = _FAULT) -> dict[str, Any]:
    """The readiness ErrorCause. Fault details stay on the component state."""

    cause: dict[str, Any] = {
        "code": "component_fault", "reason": "component_fault",
        "producer": "component_manager"}
    if "external_text" in fault:
        cause["external_text"] = fault["external_text"]
    return cause


def _reply(**overrides: Any) -> dict[str, Any]:
    return {
        "ok": True,
        "command": "read_component_model",
        "component_states": [_state("robot"), _state("gripper")],
        "cell_latch": {"latched": False, "causes": []},
        "signal_samples": [
            {"signal_id": "door", "value": True, "source": "device", "age_ns": 7, "fresh": True},
            {"signal_id": "CO0", "value": False, "source": "manyforge_write", "age_ns": 2,
             "fresh": True, "controller_owned": False},
        ],
        "rule_holds": [],
        "required_signal_ids": ["door"],
        **overrides,
    }


def _model(**overrides: Any) -> ComponentModel:
    return parse_component_model(_reply(**overrides))


# Mirrors and parse ---------------------------------------------------------


def test_parse_keeps_the_contract_field_names() -> None:
    model = _model()
    assert [row["component_id"] for row in model.component_states] == ["robot", "gripper"]
    assert model.cell_latch == {"latched": False, "causes": []}
    assert model.signal_samples[1]["controller_owned"] is False
    assert model.required_signal_ids == ["door"]


def test_estop_state_and_latch_cause_block_readiness_without_a_fault() -> None:
    stop = _stop(vendor_code="C2", external_text={"text": "Emergency input", "cut": False})
    owner = _state("controller", "prepared", stop=stop)
    member = _state("robot", "prepared", owner_id="controller",
                    reason={"code": "stopped_by_estop"})
    model = _model(component_states=[owner, member], cell_latch={
        "latched": True, "causes": [{"component_id": "controller", "kind": "stop", "stop": stop}],
    })
    assert model.component_states[0]["stop"] == stop
    readiness = _ready(model)
    # C20: an omittable member is absent, never null.
    stop_cause = {"code": "stopped_by_estop",
                  "producer": "component_manager", "external_text": stop["external_text"]}
    assert not readiness["can_execute"]
    typed = _typed(readiness["blocked_reasons"])
    assert {"code": "cell_latched", "component_id": "controller", "cause": stop_cause} in typed
    assert {"code": "component_unhealthy", "component_id": "controller",
            "cause": stop_cause} in typed


def test_estop_precedes_simulation_paused_readiness_exemption() -> None:
    stop = _stop()
    state = _state("robot", "prepared", stop=stop,
                   reason={"code": "simulation_paused"})
    readiness = _ready(_model(component_states=[state]))
    assert not readiness["can_execute"]
    assert any(row["code"] == "component_unhealthy" and row.get("component_id") == "robot"
               for row in readiness["blocked_reasons"])


def test_stop_change_is_visible_to_component_event_deduplication() -> None:
    before = {"component_state": [_state("controller", "prepared")]}
    after = {"component_state": [_state("controller", "prepared", stop=_stop(vendor_code="C2"))]}
    assert control_shell_fact_key(before, "component_state") != control_shell_fact_key(after, "component_state")


def test_component_stop_and_fault_carry_their_utc_time() -> None:
    stop = _stop(since_utc_ns="1795122990477663500")
    # An exited launch: its typed facts and its output tail as outside text.
    fault = {"code": "fault_process_exited", "clearable": True,
             "operator_action": "recover", "since_ns": 3, "since_utc_ns": 7,
             "external_text": {"text": "last line", "cut": False},
             "details": {"pid": 42, "core_dumped": False}}
    model = _model(component_states=[_state("robot", "fault", stop=stop, fault=fault)])
    assert model.component_states[0]["stop"] == stop
    assert model.component_states[0]["fault"] == fault


@pytest.mark.parametrize("stop", [None, {}, _stop(since_ns=True), _stop(code="other"),
                                   _stop(extra=1), _stop(since_utc_ns="01"),
                                   _stop(since_utc_ns=-1), {"code": "estop", "since_ns": 1},
                                   _stop(message="E-stop"),
                                   _stop(external_text="C2"),
                                   _stop(external_text={"text": "C2"}),
                                   _stop(vendor_code=2)])
def test_malformed_component_stop_is_refused(stop: object) -> None:
    with pytest.raises(HeadlessApiError):
        _model(component_states=[_state("robot", stop=stop)])


@pytest.mark.parametrize(
    "override",
    [
        {"cell_latch": {"causes": []}},
        {"cell_latch": {"latched": "no", "causes": []}},
        {"component_states": [{"component_id": "robot", "lifecycle": "active"}]},
        {"component_states": [{"lifecycle": "enabled"}]},
        {"signal_samples": None},
        {"rule_holds": [1]},
        {"execution_blocks": [1]},
        {"required_signal_ids": [3]},
        {"program_motion_component_ids": "robot"},
    ],
)
def test_parse_refuses_a_malformed_reply(override: dict[str, Any]) -> None:
    with pytest.raises(HeadlessApiError) as refused:
        parse_component_model(_reply(**override))
    assert refused.value.code == "execution_command_response_invalid"


def _robot_controller() -> list[dict[str, Any]]:
    """Cell order: an owner-less tool, a member listed before its owner, the
    owner, its second member."""

    return [
        _state("gripper", "prepared"),
        _state("lite6_arm", "prepared", owner_id="lite6", role="arm"),
        _state("lite6", "prepared", capabilities=["power_off", "reboot"]),
        _state("lite6_controller_io", "prepared", owner_id="lite6", role="controller_io"),
    ]


def test_parse_keeps_the_adapters_details_and_refuses_non_text_pairs() -> None:
    details = [{"name": "mode", "value": "position"}, {"name": "state", "value": "ready"}]
    (robot,) = _model(component_states=[_state("robot", details=details)]).component_states
    assert robot["details"] == details
    for bad in ({"name": "mode"}, [{"name": "mode", "value": 1}], ["mode"]):
        with pytest.raises(HeadlessApiError):
            _model(component_states=[_state("robot", details=bad)])


def test_parse_keeps_the_adapters_endpoints_and_refuses_non_text_pairs() -> None:
    endpoints = [{"role_id": "assistant_request", "url": "http://127.0.0.1:40123"}]
    (assistant,) = _model(
        component_states=[_state("assistant", "enabled", endpoints=endpoints)]
    ).component_states
    assert assistant["endpoints"] == endpoints
    for bad in ({"role_id": "a"}, [{"role_id": "a", "url": 1}], ["http://x"]):
        with pytest.raises(HeadlessApiError):
            _model(component_states=[_state("assistant", endpoints=bad)])


def test_parse_keeps_owner_role_concerns_and_owner_unavailable() -> None:
    owner_fault = {**_FAULT, "concerns": ["lite6_arm", "lite6_controller_io"]}
    member = _state(
        "lite6_arm", "offline", owner_id="lite6", role="arm",
        reason={"code": "owner_unavailable"},
    )
    model = _model(component_states=[_state("lite6", "fault", fault=owner_fault), member,
                                     _state("gripper")])
    owner, arm, gripper = model.component_states
    assert owner["fault"] == owner_fault
    assert "owner_id" not in owner and "role" not in owner
    assert (arm["owner_id"], arm["role"]) == ("lite6", "arm")
    assert arm["reason"] == {"code": "owner_unavailable"}
    assert "owner_id" not in gripper
    # The offline member is unhealthy on its own; its owner names its fault.
    blocked = _typed(_ready(model)["blocked_reasons"])
    assert {"code": "component_unhealthy", "component_id": "lite6_arm"} in blocked
    assert {"code": "component_unhealthy", "component_id": "lite6",
            "cause": _fault_cause(owner_fault)} in blocked


@pytest.mark.parametrize("extra", [{"owner_id": 3}, {"role": None}])
def test_parse_refuses_owner_fields_that_are_not_text(extra: dict[str, Any]) -> None:
    with pytest.raises(HeadlessApiError) as refused:
        _model(component_states=[_state("lite6_arm", **extra)])
    assert refused.value.code == "execution_command_response_invalid"


def test_details_pass_through_as_read_only_text_rows() -> None:
    details = [{"name": "mode", "value": "1"}, {"name": "error code", "value": "C0"}]
    model = _model(component_states=[_state("lite6", "prepared", details=details)])
    assert model.component_states[0]["details"] == details
    events = _component_model_events(_Facts(model))  # type: ignore[arg-type]
    assert events["component_state"][0]["details"] == details


@pytest.mark.parametrize("details", [{"mode": "1"}, [{"name": "mode", "value": 1}]])
def test_parse_refuses_details_that_are_not_text_rows(details: Any) -> None:
    with pytest.raises(HeadlessApiError) as refused:
        _model(component_states=[_state("lite6", details=details)])
    assert refused.value.code == "execution_command_response_invalid"


def test_required_signal_ids_default_to_none() -> None:
    reply = _reply()
    del reply["required_signal_ids"]
    assert parse_component_model(reply).required_signal_ids == []


# Readiness -------------------------------------------------


def _codes(readiness: dict[str, Any]) -> list[str]:
    return [reason["code"] for reason in readiness["blocked_reasons"]]


def _cycle(state: str = "idle_after_reset", *, resume: bool = False) -> dict[str, Any]:
    return run_cycle_facts({"state": state, "allowed_commands": [
        {"command_kind": "program_resume_halt", "allowed": resume}]})


def _ready(model: ComponentModel, state: str = "idle_after_reset", *,
           resume: bool = False, manual: bool = False,
           admission: bool = True) -> dict[str, Any]:
    return run_readiness(model, _cycle(state, resume=resume),
                         manual_operation_in_progress=manual, authoring_allowed=admission)


def test_all_enabled_and_idle_cycle_can_execute() -> None:
    readiness = _ready(_model())
    assert readiness == {"can_execute": True, "can_resume": False, "motion_clear": True, "blocked_reasons": []}


def test_a_latched_cell_blocks_with_its_summary() -> None:
    latch = {"latched": True, "causes": [{"component_id": "robot", "kind": "fault", "fault": _FAULT}]}
    readiness = _ready(_model(cell_latch=latch))
    assert _typed(readiness["blocked_reasons"]) == [
        {"component_id": "robot", "cause": _fault_cause(), "code": "cell_latched"}]


def test_a_prepared_component_is_not_enabled_with_its_id() -> None:
    readiness = _ready(
        _model(component_states=[_state("robot", "prepared"), _state("gripper")])
    )
    assert readiness["can_execute"] is False
    assert _typed(readiness["blocked_reasons"]) == [
        {"code": "component_not_enabled", "component_id": "robot"}
    ]


def test_a_simulation_that_is_not_playing_never_blocks_execute() -> None:
    """A simulated robot stays enabled with the reason, and the
    simulator itself (`prepared`, paused or stopped) doesn't block, so the
    Program's own nodes can play it."""

    not_playing = {"code": "simulation_not_playing"}
    readiness = _ready(
        _model(
            component_states=[
                _state("isaac_robot", reason=not_playing,
                       streams=[{"stream_id": "measured_joints", "freshness": "stale"}]),
                _state("isaac_sim", "prepared",
                       reason={"code": "simulation_paused"},
                       capabilities=["sim_reset"]),
                _state("isaac_sim_2", "prepared",
                       reason={"code": "simulation_stopped"},
                       capabilities=["sim_reset"]),
            ]
        )
    )
    assert readiness["can_execute"] is True
    assert readiness["blocked_reasons"] == []
    # Another prepared component still needs Enable.
    readiness = _ready(_model(component_states=[_state("robot", "prepared", reason=not_playing)]))
    assert _codes(readiness) == ["component_not_enabled"]


@pytest.mark.parametrize(
    ("lifecycle", "state_fields"),
    [
        ("offline", {"reason": {"code": "simulator_unreachable"}}),
        ("fault", {"fault": {**_FAULT, "code": "fault_process_exited"}}),
    ],
)
def test_an_unavailable_simulator_does_not_block_execute_but_stays_visible(
    lifecycle: str, state_fields: dict[str, Any],
) -> None:
    simulator = _state("isaac_sim", lifecycle, capabilities=["sim_reset"], **state_fields)
    readiness = _ready(_model(component_states=[simulator]))

    assert readiness["can_execute"] is True
    assert readiness["blocked_reasons"] == []
    assert simulator["lifecycle"] == lifecycle
    assert simulator["capabilities"] == ["sim_reset"]


def test_an_unanswered_simulator_action_result_does_not_block_execute() -> None:
    simulator = _state(
        "isaac_sim", "offline", capabilities=["sim_reset"],
        reason={"code": "simulator_unreachable"},
        last_action={
            "action": "sim_reset", "outcome": "unknown",
            "error": {"code": "simulation_no_response"},
            "started_at_ns": 1, "finished_at_ns": 2,
        },
    )
    model = _model(component_states=[simulator])

    assert _ready(model)["can_execute"] is True
    assert model.component_states[0]["last_action"]["outcome"] == "unknown"


@pytest.mark.parametrize(
    ("owner_lifecycle", "owner_fields", "latch_cause"),
    [
        (
            "fault",
            {"fault": _FAULT},
            {"component_id": "robot_owner", "kind": "fault", "fault": _FAULT},
        ),
        (
            "offline",
            {"reason": {"code": "process_exited"}},
            {"component_id": "robot_owner", "kind": "offline"},
        ),
    ],
)
def test_simulator_exemption_does_not_hide_other_shared_owner_members(
    owner_lifecycle: str,
    owner_fields: dict[str, Any],
    latch_cause: dict[str, Any],
) -> None:
    simulator = _state(
        "isaac_sim", "offline", owner_id="robot_owner", role="simulator",
        capabilities=["sim_reset"],
        reason={"code": "owner_unavailable"},
    )
    arm = _state(
        "isaac_arm", "offline", owner_id="robot_owner", role="arm",
        reason={"code": "owner_unavailable"},
    )
    owner = _state("robot_owner", owner_lifecycle, **owner_fields)
    model = _model(
        component_states=[simulator, arm, owner],
        cell_latch={"latched": True, "causes": [latch_cause]},
    )

    readiness = _ready(model)

    assert readiness["can_execute"] is False
    assert "cell_latched" in _codes(readiness)
    unhealthy = {
        reason["component_id"]
        for reason in readiness["blocked_reasons"]
        if reason["code"] == "component_unhealthy"
    }
    assert unhealthy == {"isaac_arm", "robot_owner"}
    assert model.component_states[0]["lifecycle"] == "offline"
    assert model.component_states[0]["reason"]["code"] == "owner_unavailable"


@pytest.mark.parametrize("lifecycle", ["fault", "offline"])
def test_an_unhealthy_component_names_itself(lifecycle: str) -> None:
    extra = {"fault": _FAULT} if lifecycle == "fault" else {
        "reason": {"code": "shutdown_by_operator"}}
    readiness = _ready(_model(component_states=[_state("robot", lifecycle, **extra)]))
    (reason,) = _typed(readiness["blocked_reasons"])
    assert reason == ({"code": "component_unhealthy", "component_id": "robot",
                       "cause": _fault_cause()} if lifecycle == "fault"
                      else {"code": "component_unhealthy", "component_id": "robot"})


def _hold(details: dict[str, Any]) -> dict[str, Any]:
    """The kernel's ReadRuleHolds row (LinkError form, no text)."""

    return {"code": "rule_holds", "reason": None, "details": details, "producer": "kernel"}


def test_a_rule_hold_names_its_rule() -> None:
    hold = _hold({"rule_id": "door_open"})
    readiness = _ready(_model(rule_holds=[hold]))
    assert _typed(readiness["blocked_reasons"]) == [
        {"code": "rule_holds", "rule_id": "door_open", "scope": "everything"}
    ]


def test_a_rule_hold_leaves_motion_clear_to_the_kernels_scoped_refusal() -> None:
    # A hold gates only its own scope, so other groups may still Run/Resume.
    hold = _hold({"rule_id": "door_open"})
    readiness = _ready(_model(rule_holds=[hold]), "running", resume=True)
    assert readiness["can_execute"] is False
    assert readiness["can_resume"] is False
    assert readiness["motion_clear"] is True
    latch = {"latched": True, "causes": [{"component_id": "robot", "kind": "fault", "fault": _FAULT}]}
    assert _ready(_model(rule_holds=[hold], cell_latch=latch))["motion_clear"] is False


@pytest.mark.parametrize(
    ("details", "motion", "blocks"),
    [
        ({"scope": "everything"}, [], True),
        ({"scope": "all_motion"}, ["robot"], True),
        ({"scope": "all_motion"}, [], False),
        ({"scope": "execution_groups", "component_ids": ["other", "robot"]}, ["robot"], True),
        ({"scope": "execution_groups", "component_ids": ["other"]}, ["robot"], False),
    ],
)
def test_a_rule_hold_blocks_only_when_its_scope_meets_the_program(
    details: dict[str, Any], motion: list[str], blocks: bool
) -> None:
    hold = _hold({"rule_id": "door", **details})
    model = _model(rule_holds=[hold], program_motion_component_ids=motion)
    for cycle_state, key in (("idle_after_reset", "can_execute"), ("running", "can_resume")):
        readiness = _ready(model, cycle_state, resume=True)
        assert readiness[key] is not blocks
    # Every hold is shown (the GUI disables the groups it meets), with its scope.
    (reason,) = _ready(model)["blocked_reasons"]
    assert reason["code"] == "rule_holds"
    assert reason["scope"] == details["scope"]
    if details["scope"] == "execution_groups":
        assert reason["component_ids"] == details["component_ids"]
    else:
        assert "component_ids" not in reason


@pytest.mark.parametrize("samples", [[], [{"signal_id": "door", "value": None,
                                          "source": "device", "age_ns": 9, "fresh": False}]])
def test_a_stale_or_missing_required_input_names_its_signal(samples: list[dict[str, Any]]) -> None:
    readiness = _ready(_model(signal_samples=samples))
    assert _typed(readiness["blocked_reasons"]) == [{"code": "input_not_fresh", "signal_id": "door"}]


@pytest.mark.parametrize("cycle", ["starting", "resetting",
                                   "terminal_awaiting_reset"])
def test_any_run_blocks_execute(cycle: str) -> None:
    readiness = _ready(_model(), cycle)
    assert _codes(readiness) == ["run_in_progress"]
    assert readiness["can_execute"] is False


@pytest.mark.parametrize("code", ["execution_host_internal_fault", "manager_command_unavailable"])
def test_an_execution_block_blocks_execute_and_resume_with_its_code(code: str) -> None:
    block = {"code": code, "reason": None, "details": {}, "producer": "kernel"}
    model = _model(execution_blocks=[block])
    assert model.execution_blocks == [block]
    assert _codes(_ready(model)) == [code]
    assert _ready(model, "running", resume=True)["can_resume"] is False
    # Lifts by itself once the host no longer reports it.
    assert _ready(_model(execution_blocks=[]))["can_execute"] is True


def test_resume_needs_the_runners_resume_and_no_other_reason() -> None:
    assert _ready(_model(), "running", resume=True)["can_resume"] is True
    blocked = _ready(_model(component_states=[_state("robot", "prepared")]), "running",
                     resume=True)
    assert blocked["can_resume"] is False
    assert _ready(_model(), "terminal_awaiting_reset")["can_resume"] is False


def test_program_motion_running_blocks_resume_with_its_reason() -> None:
    readiness = _ready(_model(), "running")
    assert readiness["can_resume"] is False
    assert _codes(readiness) == ["run_in_progress", "program_motion_running"]


@pytest.mark.parametrize(
    "code", ["program_control_state_synchronizing", "program_control_source_unavailable"]
)
def test_unknown_cycle_facts_block_execute_and_resume_with_their_reason(code: str) -> None:
    readiness = run_readiness(_model(), CycleUnknown(code), manual_operation_in_progress=False,
                              authoring_allowed=False)
    assert readiness["can_execute"] is False and readiness["can_resume"] is False
    assert _codes(readiness) == [code]


def test_a_resident_manual_operation_blocks_execute_and_resume() -> None:
    assert _codes(_ready(_model(), manual=True)) == ["manual_operation_in_progress"]
    assert _ready(_model(), "running", resume=True, manual=True)["can_resume"] is False


def test_manual_operation_resident_reads_the_control_state_rows() -> None:
    def control(*rows: dict[str, Any]) -> dict[str, Any]:
        return {"control_state": {"manual_operations": list(rows)}}

    assert manual_operation_resident(control({"resident": True})) is True
    assert manual_operation_resident(control({"resident": False})) is False
    assert manual_operation_resident(None) is False


def test_a_program_bound_to_a_component_outside_the_cell_blocks_execute() -> None:
    status = {
        "program_revision": "sha256:" + "a" * 64, "executable": False,
        "message": "The Program can't run in this Deployment",
        "non_executable": {"unresolved_targets": [
            {"target": {"component_id": "ur5e_robot", "command_target_id": "arm"}}]},
    }
    readiness = run_readiness(_model(), _cycle(), manual_operation_in_progress=False,
                              authoring_allowed=False, program_status=status)
    assert readiness["can_execute"] is False
    assert _typed(readiness["blocked_reasons"]) == [{"code": "program_not_executable"}]
    executable = {"program_revision": "sha256:" + "a" * 64, "executable": True}
    assert _ready(_model())["can_execute"] is True
    assert run_readiness(_model(), _cycle(), manual_operation_in_progress=False,
                         authoring_allowed=True, program_status=executable)["can_execute"] is True


def test_a_closed_cell_admission_alone_blocks_execute_with_its_reason() -> None:
    readiness = _ready(_model(), admission=False)
    assert _typed(readiness["blocked_reasons"]) == [{"code": "cell_admission_pending"}]
    assert readiness["blocked_reasons"][0]["message"]
    assert readiness["can_execute"] is False and readiness["can_resume"] is False
    assert readiness["motion_clear"] is True


def test_a_closed_cell_admission_is_not_named_beside_another_reason() -> None:
    prepared = _model(component_states=[_state("robot", "prepared")])
    assert _codes(_ready(prepared, admission=False)) == ["component_not_enabled"]
    assert _codes(_ready(_model(), manual=True, admission=False)) == [
        "manual_operation_in_progress"]


@pytest.mark.parametrize("resume", [False, True])
@pytest.mark.parametrize("state", ["starting", "running", "resetting", "terminal_awaiting_reset"])
def test_a_run_and_its_resume_do_not_depend_on_the_cell_admission(
    state: str, resume: bool
) -> None:
    # The run's own claim closes the admission.
    closed = _ready(_model(), state, resume=resume, admission=False)
    assert closed == _ready(_model(), state, resume=resume)
    assert closed["can_resume"] is resume
    assert "cell_admission_pending" not in _codes(closed)


def test_the_latch_reason_names_its_leading_cause() -> None:
    def latched(latch: dict[str, Any]) -> dict[str, Any]:
        (reason,) = _typed(_ready(_model(cell_latch=latch))["blocked_reasons"])
        return reason

    latch = {"latched": True, "causes": [
        {"component_id": "robot", "kind": "fault", "fault": _FAULT},
        {"component_id": "io", "kind": "offline"},
    ]}
    assert latched(latch) == {"component_id": "robot", "cause": _fault_cause(),
                              "code": "cell_latched"}
    assert latched({"latched": True, "causes": [
        {"component_id": "io", "kind": "activity_unknown"}]}) == {
        "component_id": "io", "code": "cell_latched"}


def test_rest_readiness_renders_each_reasons_message_from_the_catalog() -> None:
    # REST/MCP and the control stream keep `message`, rendered at
    # presentation from the typed reason (C19).
    from manyforge_headless_api.component_model import rendered_readiness
    from manyforge_headless_api.error_render import TypedError, render_error, typed_error

    cause = _fault_cause()
    readiness = rendered_readiness({
        "can_execute": False, "can_resume": False, "motion_clear": False,
        "blocked_reasons": [
            {"code": "component_unhealthy", "component_id": "robot", "cause": cause},
            {"code": "run_in_progress"}]})
    assert readiness["blocked_reasons"] == [
        {"code": "component_unhealthy", "component_id": "robot", "cause": cause,
         "message": render_error(TypedError("component_unhealthy",
                                            details={"component_id": "robot"},
                                            cause=typed_error(cause)))},
        {"code": "run_in_progress", "message": render_error(TypedError("run_in_progress"))}]
    # The native rule's reasons reach REST rendered.
    for reason in _ready(_model(component_states=[_state("robot", "prepared")]))["blocked_reasons"]:
        assert reason["message"] == render_error(TypedError(
            reason["code"], details={"component_id": reason["component_id"]}))


def test_enable_all_targets_prepared_components_in_cell_order() -> None:
    states = [_state("a", "prepared"), _state("b"), _state("c", "prepared"), _state("d", "fault")]
    assert enable_all_targets(states) == ["a", "c"]


def test_enable_all_skips_owners_which_have_no_enable() -> None:
    assert enable_all_targets(_robot_controller()) == ["gripper", "lite6_arm", "lite6_controller_io"]


@pytest.mark.parametrize("action,expected", [
    ("prepare", ["gripper", "lite6", "lite6_arm", "lite6_controller_io"]),
    ("disable", ["gripper", "lite6_arm", "lite6_controller_io", "lite6"]),
    ("power_off", ["gripper", "lite6_arm", "lite6_controller_io", "lite6"]),
    ("reboot", ["gripper", "lite6_arm", "lite6_controller_io", "lite6"]),
    ("recover", ["gripper", "lite6_arm", "lite6", "lite6_controller_io"]),
    ("enable", ["gripper", "lite6_arm", "lite6", "lite6_controller_io"]),
])
def test_group_action_order_follows_owners_and_members(action: str, expected: list[str]) -> None:
    assert group_action_order(_robot_controller(), action) == expected


def test_a_prepared_owner_does_not_block_execute_but_its_prepared_member_does() -> None:
    states = _robot_controller()
    for row in states:
        row["lifecycle"] = "enabled" if row["component_id"] != "lite6" else "prepared"
    assert _ready(_model(component_states=states))["can_execute"]
    states[1]["lifecycle"] = "prepared"
    readiness = _ready(_model(component_states=states))
    assert [(r["code"], r.get("component_id")) for r in readiness["blocked_reasons"]] == [
        ("component_not_enabled", "lite6_arm")]


def test_wait_for_action_returns_the_new_last_action() -> None:
    old = {"action": "enable", "outcome": "succeeded", "started_at_ns": 1, "finished_at_ns": 2}
    new = {"action": "disable", "outcome": "succeeded", "started_at_ns": 3, "finished_at_ns": 4}
    reads = iter([
        [_state("robot", last_action=old)],
        [_state("robot", action={"action": "disable", "started_at_ns": 3}, last_action=old)],
        [_state("robot", "prepared", last_action=new)],
    ])
    service = _service(FakeCore(), FakeManager(), FakeExecution())

    def read():
        row = next(reads)
        service.execution_status_changed()  # publication during the read
        return row

    assert wait_for_action(read, "robot", "disable", old, updates=service._execution_updates()) == new


_OWNER_STALL = {
    "code": "component_owner_stalled",
    "clearable": False,
    "operator_action": "recover",
    "since_ns": 4,
    "since_utc_ns": 5,
}


def test_wait_for_action_ends_unknown_on_the_owner_stall_fault() -> None:
    # OD-214 (T26, T34): no limit of its own; an action whose owner stalled
    # never finishes, and the wait ends with the stall's own code.
    busy = {"action": "prepare", "started_at_ns": 3}
    reads = iter([
        [_state("robot", "not_prepared", action=busy)],
        [_state("robot", "fault", action=busy, fault=_OWNER_STALL)],
    ])
    result = wait_for_action(lambda: next(reads), "robot", "prepare", None, poll_seconds=0.0)
    assert result["outcome"] == "unknown"
    assert result["action"] == "prepare"
    # The fault as the action's typed error (ActionError: no text).
    assert result["error"] == {"code": "component_owner_stalled"}


def test_wait_for_action_keeps_waiting_through_any_other_fault() -> None:
    # A fault is often what the action is for (a Recover of an exited
    # process): only the owner-stall fault ends the wait.
    busy = {"action": "recover", "started_at_ns": 3}
    exited = dict(_FAULT, code="fault_process_exited", operator_action="recover")
    done = {"action": "recover", "outcome": "succeeded", "started_at_ns": 3, "finished_at_ns": 5}
    reads = iter([
        [_state("robot", "fault", action=busy, fault=exited)],
        [_state("robot", "fault", action=busy, fault=exited)],
        [_state("robot", "prepared", last_action=done)],
    ])
    assert wait_for_action(lambda: next(reads), "robot", "recover", None, poll_seconds=0.0) == done


def test_wait_for_action_ends_when_the_host_read_fails() -> None:
    service = _service(FakeCore(), FakeManager(), FakeExecution())
    reads = []

    def lost() -> list[Any]:
        if not reads:
            reads.append(1)
            service.execution_status_changed(disconnected=True)
            return [_state("robot")]
        raise HeadlessApiError("execution_owner_unavailable", "native execution transport failed")

    with pytest.raises(HeadlessApiError) as failed:
        wait_for_action(lost, "robot", "enable", None, updates=service._execution_updates())
    assert failed.value.code == "execution_owner_unavailable"


def test_wait_for_action_refuses_a_component_that_left_the_cell() -> None:
    with pytest.raises(HeadlessApiError) as missing:
        wait_for_action(lambda: [], "robot", "enable", None, poll_seconds=0.0)
    assert missing.value.code == "component_not_found"


# REST surface --------------------------------------------------------------


class _ModelExecution(FakeExecution):
    def __init__(self, reply: dict[str, Any]) -> None:
        super().__init__()
        self.reply = reply
        self.actions: list[tuple[str, str]] = []
        self.writes: list[tuple[str, Any]] = []
        self.write_details: list[str] | None = None
        self.refusal: str | None = None
        self.done = threading.Event()
        self.outcome: dict[str, str] = {}
        self.stop_after_first = False

    def control_state(self) -> dict[str, Any]:
        # A new Stop event id: "a Stop happened" (H3).
        last_event_id = 2 if self.stop_after_first and self.actions else None
        return {"ok": True, "command": "control_state",
                "control_state": {"cell_stop_action": {"last_event_id": last_event_id}}}

    def component_model(self) -> dict[str, Any]:
        return self.reply

    def component_action(self, component_id: str, action: str) -> dict[str, Any]:
        if self.refusal is not None:
            return {"ok": False, "error": {"code": self.refusal, "message": "refused"}}
        self.actions.append((component_id, action))
        # The coordinator finishes at once: the state carries the result.
        for row in self.reply["component_states"]:
            if row["component_id"] == component_id:
                row["last_action"] = {"action": action,
                                      "outcome": self.outcome.get(component_id, "succeeded"),
                                      "started_at_ns": len(self.actions), "finished_at_ns": 99}
                row["lifecycle"] = "enabled" if action == "enable" else row["lifecycle"]
        if len(self.actions) == 2:
            self.done.set()
        return {"ok": True, "command": "component_action",
                "accepted": {"component_id": component_id, "action": action}}

    def set_io_output(self, signal_id: str, value: Any, *, origin: str) -> dict[str, Any]:
        assert origin == "manual"
        if self.refusal is not None:
            return {"ok": False, "error": {"code": self.refusal, "message": "refused"}}
        self.writes.append((signal_id, value))
        result: dict[str, Any] = {"outcome": "succeeded"}
        if self.write_details is not None:
            result["details"] = self.write_details
        return {"ok": True, "command": "set_io_output", "result": result}


def _rest(reply: dict[str, Any] | None = None) -> tuple[TestClient, _ModelExecution]:
    execution = _ModelExecution(reply or _reply())
    service = _service(FakeCore(), FakeManager(), execution,
                       program_runner=FakeProgramRunner(active=False))
    return TestClient(create_app(service=service)), execution


_RUNNER_READINESS = {
    "schema_version": "manyforge.run_readiness_request.v1",
    "program_cycle": {"state": "idle_after_reset", "resume_halt_allowed": False},
}


def test_component_reads_have_the_contract_shapes() -> None:
    client, _execution = _rest()
    with client:
        components = client.get("/api/components").json()
        latch = client.get("/api/cell/latch").json()
        signals = client.get("/api/io").json()
        readiness = client.post("/api/program/readiness", json=_RUNNER_READINESS).json()
    assert [row["component_id"] for row in components] == ["robot", "gripper"]
    assert latch == {"latched": False, "causes": []}
    assert [row["signal_id"] for row in signals] == ["door", "CO0"]
    assert set(readiness) == {"can_execute", "can_resume", "motion_clear", "blocked_reasons"}
    assert readiness == {"can_execute": True, "can_resume": False,
                         "motion_clear": True, "blocked_reasons": []}


def test_shell_facts_and_versions_are_served_over_rest(monkeypatch) -> None:
    from manyforge_headless_api.versions import software_version, versions

    monkeypatch.setenv("MANYFORGE_IMAGE_VERSION", "0.5.0")
    monkeypatch.delenv("MANYFORGE_IMAGE_REVISION", raising=False)
    monkeypatch.delenv("MANYFORGE_IMAGE_BASE", raising=False)
    versions.cache_clear()
    client, _execution = _rest()
    with client:
        rules = client.get("/api/execution/global-rules").json()
        progress = client.get("/api/execution/operation-progress").json()
        running = client.get("/api/versions").json()
        openapi = client.get("/openapi.json").json()
    versions.cache_clear()
    assert rules == {"schema_version": "manyforge.global_rules.v1", "global_rules": None}
    assert progress == {
        "schema_version": "manyforge.operation_progress.v1", "operation_progress": [],
    }
    assert running == {
        "schema_version": "manyforge.versions.v1",
        "software_version": software_version(),
        "image": {"version": "0.5.0", "revision": None, "base_image": None},
    }
    # The running release, never a fixed literal.
    from pathlib import Path

    version_file = Path(__file__).resolve().parents[2] / "VERSION"
    assert software_version() == version_file.read_text(encoding="utf-8").strip()
    assert openapi["info"]["version"] == software_version()


def test_versions_without_image_facts_have_no_image(monkeypatch) -> None:
    from manyforge_headless_api.versions import versions

    for name in ("MANYFORGE_IMAGE_VERSION", "MANYFORGE_IMAGE_REVISION", "MANYFORGE_IMAGE_BASE"):
        monkeypatch.setenv(name, "")
    versions.cache_clear()
    try:
        assert versions()["image"] is None
    finally:
        versions.cache_clear()


def test_the_runners_readiness_is_answered_without_calling_the_runner() -> None:
    import manyforge_headless_py as core

    requests: list[str] = []

    class UnreachableLink:
        def call(self, command, _request):
            requests.append(command)
            raise core.GatewayError(
                "program_runner_unavailable", "connection refused", {}, "program_runner"
            )

        def subscribe_status(self):
            raise core.GatewayError(
                "program_runner_unavailable", "connection refused", {}, "program_runner"
            )

    service = _service(
        FakeCore(), FakeManager(), _ModelExecution(_reply()),
        program_runner=ProgramRunnerClient("/unused", link=UnreachableLink()),
    )
    with TestClient(create_app(service=service)) as client:
        execute = client.post("/api/program/readiness", json=_RUNNER_READINESS)
        resume = client.post("/api/program/readiness", json={
            **_RUNNER_READINESS,
            "program_cycle": {"state": "running", "resume_halt_allowed": True},
        })
    assert execute.status_code == 200 and execute.json()["can_execute"] is True
    assert resume.status_code == 200 and resume.json()["can_resume"] is True
    assert requests == []


def test_the_runners_readiness_ignores_the_cell_admission() -> None:
    # The run's claim decides the admission itself.
    service = _service(FakeCore(), FakeManager(), _ModelExecution(_reply()),
                       program_runner=FakeProgramRunner(active=False))
    service.authoring_admission = lambda: {  # type: ignore[method-assign]
        "admission_generation": 8, "authoring_allowed": False}
    with TestClient(create_app(service=service)) as client:
        readiness = client.post("/api/program/readiness", json=_RUNNER_READINESS).json()
    assert readiness == {"can_execute": True, "can_resume": False,
                         "motion_clear": True, "blocked_reasons": []}


def test_a_readiness_request_must_carry_exactly_the_cycle_facts() -> None:
    client, _execution = _rest()
    with client:
        extra = client.post("/api/program/readiness", json={
            **_RUNNER_READINESS,
            "program_cycle": {**_RUNNER_READINESS["program_cycle"], "allowed_commands": []},
        })
        unversioned = client.post("/api/program/readiness", json={
            "program_cycle": _RUNNER_READINESS["program_cycle"]})
    assert extra.status_code == 422 and unversioned.status_code == 422


def test_readiness_before_any_cycle_facts_is_synchronizing() -> None:
    client, _execution = _rest()
    with client:
        readiness = client.get("/api/program/readiness").json()
    assert readiness["can_execute"] is False and readiness["can_resume"] is False
    assert _codes(readiness) == ["program_control_state_synchronizing"]


def test_one_action_is_accepted_with_202() -> None:
    client, execution = _rest()
    with client:
        response = client.post("/api/components/robot/actions", json={"action": "disable"})
    assert response.status_code == 202
    assert response.json() == {"action": "disable"}
    assert execution.actions == [("robot", "disable")]


@pytest.mark.parametrize("action", ["start_handeye_calibration", "end_handeye_calibration"])
def test_handeye_uses_the_component_action_route(action: str) -> None:
    client, execution = _rest(_reply(component_states=[
        _state("camera", lifecycle="prepared", capabilities=[
            "start_handeye_calibration", "end_handeye_calibration",
        ]),
    ]))
    with client:
        response = client.post("/api/components/camera/actions", json={"action": action})
        model = client.get("/api/components").json()
    assert response.status_code == 202
    assert response.json() == {"action": action}
    assert execution.actions == [("camera", action)]
    camera, = model
    assert camera["last_action"]["action"] == action
    assert camera["lifecycle"] == "prepared"


@pytest.mark.parametrize("code,status", [
    ("component_action_in_progress", 409),
    ("component_action_unsupported", 409),
    ("simulation_not_playing", 409),
    ("component_not_found", 404),
])
def test_action_refusals_keep_their_codes(code: str, status: int) -> None:
    client, execution = _rest()
    execution.refusal = code
    with client:
        response = client.post("/api/components/robot/actions", json={"action": "reboot"})
    assert response.status_code == status
    assert response.json()["detail"]["code"] == code


def test_an_unknown_action_is_refused_before_dispatch() -> None:
    client, execution = _rest()
    with client:
        response = client.post("/api/components/robot/actions", json={"action": "home"})
    assert response.status_code == 422
    assert execution.actions == []


def test_a_group_action_runs_the_named_components_one_at_a_time_in_cell_order() -> None:
    reply = _reply(component_states=[_state("robot", "prepared"), _state("io"),
                                     _state("gripper", "prepared")])
    client, execution = _rest(reply)
    with client:
        response = client.post("/api/components/actions",
                               json={"action": "enable", "component_ids": ["gripper", "robot"]})
        assert execution.done.wait(5.0)
    assert response.status_code == 202
    assert response.json() == {"action": "enable"}
    assert execution.actions == [("robot", "enable"), ("gripper", "enable")]


@pytest.mark.parametrize("body", [{"action": "enable"},
                                  {"action": "enable", "component_ids": []}])
def test_a_group_action_requires_component_ids(body: dict[str, Any]) -> None:
    client, execution = _rest()
    with client:
        response = client.post("/api/components/actions", json=body)
    assert response.status_code == 422
    assert execution.actions == []


@pytest.mark.parametrize("action,expected", [
    ("prepare", [("lite6", "prepare"), ("lite6_arm", "prepare")]),
    ("disable", [("lite6_arm", "disable"), ("lite6", "disable")]),
])
def test_group_actions_run_owners_and_members_in_contract_order(action, expected) -> None:
    reply = _reply(component_states=[_state("lite6_arm", "prepared", owner_id="lite6", role="arm"),
                                     _state("lite6", "prepared")])
    client, execution = _rest(reply)
    with client:
        response = client.post("/api/components/actions",
                               json={"action": action, "component_ids": ["lite6_arm", "lite6"]})
        assert execution.done.wait(5.0)
    assert response.status_code == 202
    assert execution.actions == expected


def _run_group(execution: _ModelExecution, action: str, component_ids: list[str]) -> None:
    service = _service(FakeCore(), FakeManager(), execution,
                       program_runner=FakeProgramRunner(active=False))
    service.component_actions(action, component_ids)
    for thread in threading.enumerate():
        if thread.name == "component-group-action":
            thread.join(5.0)


def test_a_group_prepare_skips_the_members_of_an_owner_whose_prepare_failed() -> None:
    reply = _reply(component_states=[
        _state("lite6", "not_prepared"),
        _state("lite6_arm", "not_prepared", owner_id="lite6", role="arm"),
        _state("gripper", "not_prepared"),
    ])
    execution = _ModelExecution(reply)
    execution.outcome = {"lite6": "failed"}
    _run_group(execution, "prepare", ["lite6", "lite6_arm", "gripper"])
    assert execution.actions == [("lite6", "prepare"), ("gripper", "prepare")]


def test_a_group_enable_prepares_an_unprepared_target_and_its_robot_controller_first() -> None:
    # 2026-11-08: Enable all after a failed Load (e-stop) brings every member up.
    reply = _reply(component_states=[
        _state("lite6", "not_prepared"),
        _state("lite6_arm", "not_prepared", owner_id="lite6", role="arm"),
        _state("lite6_io", "not_prepared", owner_id="lite6", role="controller_io"),
        _state("gripper", "prepared"),
    ])
    execution = _ModelExecution(reply)
    _run_group(execution, "enable", ["lite6_arm", "lite6_io", "gripper"])
    assert execution.actions == [
        ("lite6", "prepare"), ("lite6_arm", "prepare"), ("lite6_arm", "enable"),
        ("lite6_io", "prepare"), ("lite6_io", "enable"), ("gripper", "enable"),
    ]


def test_a_group_enable_does_not_enable_a_target_whose_prepare_failed() -> None:
    reply = _reply(component_states=[
        _state("lite6", "prepared"),
        _state("lite6_arm", "not_prepared", owner_id="lite6", role="arm"),
        _state("gripper", "prepared"),
    ])
    execution = _ModelExecution(reply)
    execution.outcome = {"lite6_arm": "failed"}
    _run_group(execution, "enable", ["lite6_arm", "gripper"])
    assert execution.actions == [("lite6_arm", "prepare"), ("gripper", "enable")]


def test_a_group_enable_recovers_a_stopped_robot_controller_first_and_skips_its_members_if_that_fails() -> None:
    estop = _stop(vendor_code="C2", since_ns=0)
    reply = _reply(component_states=[
        _state("lite6", "prepared", stop=estop),
        _state("lite6_arm", "prepared", owner_id="lite6", role="arm"),
        _state("gripper", "prepared"),
    ])
    execution = _ModelExecution(reply)
    _run_group(execution, "enable", ["lite6_arm", "gripper"])
    assert execution.actions == [("lite6", "recover"), ("lite6_arm", "enable"), ("gripper", "enable")]

    pressed = _ModelExecution(_reply(component_states=[
        _state("lite6", "prepared", stop=estop),
        _state("lite6_arm", "prepared", owner_id="lite6", role="arm"),
        _state("gripper", "prepared"),
    ]))
    pressed.outcome = {"lite6": "failed"}
    _run_group(pressed, "enable", ["lite6_arm", "gripper"])
    assert pressed.actions == [("lite6", "recover"), ("gripper", "enable")]


def test_a_robot_controller_recover_prepares_its_unprepared_members_after_it() -> None:
    reply = _reply(component_states=[
        _state("lite6", "prepared"),
        _state("lite6_arm", "not_prepared", owner_id="lite6", role="arm"),
        _state("lite6_io", "enabled", owner_id="lite6", role="controller_io"),
    ])
    execution = _ModelExecution(reply)
    _run_group(execution, "recover", ["lite6"])
    assert execution.actions == [("lite6", "recover"), ("lite6_arm", "prepare")]


def test_a_group_action_waits_for_each_result_with_no_limit_of_its_own(monkeypatch) -> None:
    # OD-214 (T26): each step waits for its `last_action`; nothing reads a
    # lifecycle timeout or the cell graph for it.
    import manyforge_headless_api.service as service_module

    waits: list[tuple[str, dict[str, Any]]] = []
    real_wait = service_module.wait_for_action

    def record(read_states, component_id, action, previous, **options):  # type: ignore[no-untyped-def]
        waits.append((component_id, options))
        return real_wait(read_states, component_id, action, previous, **options)

    monkeypatch.setattr(service_module, "wait_for_action", record)
    settled = {"action": "disable", "outcome": "succeeded", "started_at_ns": 0, "finished_at_ns": 1}
    reply = _reply(component_states=[
        _state("robot", "not_prepared"),  # just launched: no action yet
        _state("gripper", "not_prepared", last_action=settled),
    ])
    execution = _ModelExecution(reply)
    service = _service(FakeCore(), FakeManager(), execution,
                       program_runner=FakeProgramRunner(active=False))

    def no_graph() -> dict[str, Any]:
        raise AssertionError("a group action reads no cell graph")

    service.manager_graph = no_graph  # type: ignore[method-assign]
    service.component_actions("prepare", ["robot", "gripper"])
    for thread in threading.enumerate():
        if thread.name == "component-group-action":
            thread.join(5.0)
    assert [(component, list(options)) for component, options in waits] == [
        ("robot", ["updates"]), ("gripper", ["updates"])]
    assert [row["last_action"]["outcome"] for row in reply["component_states"]] == [
        "succeeded", "succeeded"]


class _StallingExecution(_ModelExecution):
    """`robot`'s action never finishes: its owner stalled (U5)."""

    def component_action(self, component_id: str, action: str) -> dict[str, Any]:
        if component_id != "robot":
            return super().component_action(component_id, action)
        self.actions.append((component_id, action))
        for row in self.reply["component_states"]:
            if row["component_id"] == component_id:
                row["action"] = {"action": action, "started_at_ns": 1}
                row["lifecycle"] = "fault"
                row["fault"] = dict(_OWNER_STALL)
        return {"ok": True, "command": "component_action",
                "accepted": {"component_id": component_id, "action": action}}


def test_a_group_step_ends_on_the_owner_stall_and_the_group_goes_on() -> None:
    # OD-214 (T26): the stalled step ends unknown with the stall's code; as
    # any failed step, it doesn't stop the rest, and the group lock is freed.
    reply = _reply(component_states=[_state("robot", "prepared"), _state("gripper", "prepared")])
    execution = _StallingExecution(reply)
    service = _service(FakeCore(), FakeManager(), execution,
                       program_runner=FakeProgramRunner(active=False))
    service.component_actions("enable", ["robot", "gripper"])
    for thread in threading.enumerate():
        if thread.name == "component-group-action":
            thread.join(5.0)
    assert execution.actions == [("robot", "enable"), ("gripper", "enable")]
    assert "last_action" not in reply["component_states"][0]  # the host's row is untouched
    assert service._group_action_lock.acquire(blocking=False)
    service._group_action_lock.release()


def test_a_group_step_ends_when_the_host_read_fails() -> None:
    # OD-214 (T26): a lost host ends the wait with the read's error; the
    # group ends and frees its lock.
    reply = _reply(component_states=[_state("robot", "prepared")])
    execution = _ModelExecution(reply)
    dispatch = execution.component_action

    def dispatch_then_lose(component_id: str, action: str) -> dict[str, Any]:
        answer = dispatch(component_id, action)
        execution.reply = {"ok": False, "error": {
            "code": "execution_owner_unavailable", "message": "native execution transport failed"}}
        return answer

    execution.component_action = dispatch_then_lose  # type: ignore[method-assign]
    service = _service(FakeCore(), FakeManager(), execution,
                       program_runner=FakeProgramRunner(active=False))
    service.component_actions("enable", ["robot"])
    for thread in threading.enumerate():
        if thread.name == "component-group-action":
            thread.join(5.0)
    assert execution.actions == [("robot", "enable")]
    assert service._group_action_lock.acquire(blocking=False)
    service._group_action_lock.release()


def test_a_stop_ends_the_group_action() -> None:
    reply = _reply(component_states=[_state("robot", "prepared"), _state("gripper", "prepared")])
    execution = _ModelExecution(reply)
    execution.stop_after_first = True
    _run_group(execution, "enable", ["robot", "gripper"])
    assert execution.actions == [("robot", "enable")]


def test_a_second_group_action_while_one_runs_is_refused() -> None:
    reply = _reply(component_states=[_state("robot", "prepared"), _state("gripper", "prepared")])
    execution = _ModelExecution(reply)
    release = threading.Event()
    dispatch = execution.component_action

    def held(component_id: str, action: str) -> dict[str, Any]:
        release.wait(5.0)
        return dispatch(component_id, action)

    execution.component_action = held  # type: ignore[method-assign]
    service = _service(FakeCore(), FakeManager(), execution,
                       program_runner=FakeProgramRunner(active=False))
    client = TestClient(create_app(service=service))
    with client:
        first = client.post("/api/components/actions",
                            json={"action": "enable", "component_ids": ["robot", "gripper"]})
        second = client.post("/api/components/actions",
                             json={"action": "enable", "component_ids": ["robot"]})
        release.set()
        assert execution.done.wait(5.0)
    assert first.status_code == 202
    assert second.status_code == 409
    assert second.json()["detail"]["code"] == "component_action_in_progress"
    assert execution.actions == [("robot", "enable"), ("gripper", "enable")]


def test_owner_not_prepared_refusal_passes_through() -> None:
    client, execution = _rest()
    execution.refusal = "owner_not_prepared"
    with client:
        response = client.post("/api/components/robot/actions", json={"action": "enable"})
    assert response.status_code == 409
    assert response.json()["detail"]["code"] == "owner_not_prepared"


def test_a_group_naming_an_unknown_component_is_refused() -> None:
    client, execution = _rest()
    with client:
        response = client.post(
            "/api/components/actions", json={"action": "disable", "component_ids": ["ghost"]})
    assert response.status_code == 404
    assert response.json()["detail"]["code"] == "component_not_found"
    assert execution.actions == []


def test_an_output_write_returns_its_result_and_refusals_keep_their_code() -> None:
    client, execution = _rest()
    with client:
        written = client.post("/api/io/robot%2FCO0/set", json={"value": True})
        execution.refusal = "cell_latched"
        refused = client.post("/api/io/robot/CO0/set", json={"value": False})
    assert written.json() == {"outcome": "succeeded"}
    assert execution.writes == [("robot/CO0", True)]
    assert refused.status_code == 409
    assert refused.json()["detail"]["code"] == "cell_latched"

def test_an_output_response_preserves_the_host_write_detail() -> None:
    client, execution = _rest()
    execution.write_details = ["effect_not_observed"]
    with client:
        written = client.post("/api/io/robot%2FCO0/set", json={"value": True})
    assert written.json() == {"outcome": "succeeded", "details": ["effect_not_observed"]}


# /ws/control events and Overview tiles --------------------------------------


class _Facts:
    def __init__(self, model: ComponentModel | None, cycle_state: str = "idle_after_reset",
                 *, authoring_allowed: bool = True) -> None:
        self.component_model = model
        self.authoring_admission = {
            "admission_generation": 7, "authoring_allowed": authoring_allowed}
        self.program_cycle = {"state": cycle_state}
        self.execution_control_response = None
        self.applied_program_status = None


def test_shell_events_carry_the_current_values() -> None:
    events = _component_model_events(_Facts(_model()))  # type: ignore[arg-type]
    assert set(events) == {"component_state", "cell_latch", "io_signals", "run_readiness"}
    assert [row["component_id"] for row in events["component_state"]] == ["robot", "gripper"]
    assert events["run_readiness"]["can_execute"] is True


def test_only_the_readiness_event_follows_the_cell_admission() -> None:
    closed = _component_model_events(  # type: ignore[arg-type]
        _Facts(_model(), authoring_allowed=False))
    opened = _component_model_events(_Facts(_model()))  # type: ignore[arg-type]
    assert _codes(closed["run_readiness"]) == ["cell_admission_pending"]
    assert [name for name in opened if control_shell_fact_key(closed, name)
            != control_shell_fact_key(opened, name)] == ["run_readiness"]


def test_shell_events_are_null_while_the_model_cannot_be_read() -> None:
    # The GUI shows "unavailable", never the last values.
    assert _component_model_events(_Facts(None)) == {  # type: ignore[arg-type]
        "component_state": None, "cell_latch": None, "io_signals": None, "run_readiness": None}


def test_age_only_changes_publish_no_event() -> None:
    first = _component_model_events(_Facts(_model()))  # type: ignore[arg-type]
    aged = _reply()
    aged["component_states"][0]["observed_at_ns"] = 999
    aged["signal_samples"][0]["age_ns"] = 999
    second = _component_model_events(_Facts(parse_component_model(aged)))  # type: ignore[arg-type]
    for name in ("component_state", "io_signals"):
        assert control_shell_fact_key(first, name) == control_shell_fact_key(second, name)
    changed = _reply()
    changed["component_states"][0]["lifecycle"] = "prepared"
    third = _component_model_events(_Facts(parse_component_model(changed)))  # type: ignore[arg-type]
    assert control_shell_fact_key(first, "component_state") != control_shell_fact_key(
        third, "component_state")


def _overview(model: ComponentModel | None, errors: dict[str, Any] | None = None) -> dict[str, Any]:
    return build_component_overview(
        runtime=None, alarms=None, authoring_admission=None, program_cycle=None,
        applied_program=None, source_model=None, execution_identity_response=None,
        execution_targets_response=None, execution_control_response=None,
        component_model=model, errors=errors or {},
    )


def test_overview_has_one_tile_per_component_from_its_state() -> None:
    model = _model(component_states=[
        _state("robot"),
        _state("gripper", "prepared"),
        _state("io", "fault", fault=_FAULT),
        _state("plc", "offline", reason={"code": "shutdown_by_operator"}),
    ])
    tiles = {row["id"]: row for row in _overview(model)["components"]}
    assert tiles["component:robot"]["status"] == "healthy"
    assert tiles["component:gripper"]["status"] == "waiting"
    assert tiles["component:io"]["status"] == "fault"
    assert tiles["component:io"]["reason_code"] == "fault_protective_stop"
    assert tiles["component:plc"]["status"] == "offline"
    assert tiles["component:plc"]["reason_code"] == "shutdown_by_operator"
    # Typed state text renders from the catalog at presentation (OD-518 D-C4).
    assert tiles["component:io"]["detail"] == render_error(typed_error(_FAULT))
    assert tiles["component:plc"]["detail"] == render_error(typed_error({"code": "shutdown_by_operator"}))
    assert not any(tile_id.startswith("runtime_unit:") for tile_id in tiles)
    assert "component:io" in tiles["execute_control"]["contributor_ids"]


def test_overview_without_the_model_shows_one_offline_components_tile() -> None:
    tiles = {row["id"]: row for row in _overview(
        None, {"component_model": {"code": "execution_owner_unavailable", "message": "x"}}
    )["components"]}
    assert tiles["components"]["status"] == "offline"
    assert tiles["components"]["reason_code"] == "execution_owner_unavailable"


def test_run_end_shape_is_the_contract_one() -> None:
    from manyforge_headless_api.service import _valid_run_end

    assert _valid_run_end(None)
    assert _valid_run_end({"end_reason": "completed", "details": {}})
    assert _valid_run_end(
        {"end_reason": "stopped", "details": {"stopped_by": "rule", "rule_id": "door"}}
    )
    assert _valid_run_end(
        {"end_reason": "cell_fault", "details": {"component_id": "robot",
                                                  "error": {"code": "fault_protective_stop", "details": {},
                                                            "producer": "robot"}}}
    )
    # The error is the typed error whole (LinkError, C19): no free message.
    assert not _valid_run_end(
        {"end_reason": "cell_fault", "details": {"component_id": "robot",
                                                  "error": {"code": "fault_protective_stop", "message": "protective stop"}}}
    )
    assert not _valid_run_end({"end_reason": "finished", "details": {}})
    assert not _valid_run_end({"end_reason": "stopped", "details": {"stopped_by": "nobody"}})
    assert not _valid_run_end({"end_reason": "failed", "details": {"operation_id": 7}})


def test_simulator_only_latch_cause_does_not_block_execute() -> None:
    readiness = _ready(_model(
        component_states=[_state("isaac_sim", "offline", capabilities=["sim_reset"])],
        cell_latch={"latched": True, "causes": [{"component_id": "isaac_sim", "kind": "offline"}]},
    ))
    assert readiness["can_execute"] is True
    assert readiness["blocked_reasons"] == []


def test_activation_targets_skip_simulator_but_keep_ordinary_inactive_components() -> None:
    states = [
        _state("offline_robot", "offline", capabilities=[]),
        _state("offline_sim", "offline", capabilities=["sim_reset"]),
        _state("unprepared_sim", "not_prepared", capabilities=["sim_reset"]),
        _state("prepared_robot", "prepared", capabilities=[]),
        _state("paused_sim", "prepared", capabilities=["sim_reset"]),
    ]

    assert prepare_all_targets(states) == ["offline_robot"]
    assert enable_all_targets(states) == ["prepared_robot"]


def test_latch_cause_carries_the_stop_unconfirmed_reason_unchanged() -> None:
    reason = {"code": "stop_unconfirmed"}
    model = parse_component_model({
        "component_states": [{
            "component_id": "robot", "lifecycle": "enabled", "activity": "unknown",
            "reason": reason, "streams": [], "capabilities": [], "observed_at_ns": 1,
        }],
        "cell_latch": {"latched": True, "causes": [
            {"component_id": "robot", "kind": "activity_unknown", "reason": reason},
            {"component_id": "gripper", "kind": "offline", "reason": None},
        ]},
        "signal_samples": [],
        "rule_holds": [],
    })
    assert model.component_states[0]["reason"] == reason
    assert model.cell_latch["causes"][0]["reason"] == reason
    assert model.cell_latch["causes"][1]["reason"] is None


def test_a_stop_since_beyond_2_53_arrives_as_decimal_text() -> None:
    from manyforge_headless_api.component_model import _validate_stop

    _validate_stop(_stop(since_ns="9007199254740993", since_utc_ns="1795514400000000000"))
    for since in ("01", "-1", "1.5", -1, 1.5):
        with pytest.raises(Exception):
            _validate_stop(_stop(since_ns=since))


def test_recovery_stop_accepts_since_beyond_2_53_as_decimal_text() -> None:
    from manyforge_headless_api.models import RecoveryStop

    assert RecoveryStop(code="estop", since_ns="9007199254740993").since_ns == (
        "9007199254740993")
    with pytest.raises(Exception):
        RecoveryStop(code="estop", since_ns="01")
    # No text of ManyForge's own (OD-518 D-C4): only the marked outside text.
    with pytest.raises(Exception):
        RecoveryStop(code="estop", message="E-stop", since_ns=1)
    stop = RecoveryStop(code="estop", since_ns=1, external_text={"text": "C2", "cut": False})
    assert stop.external_text is not None and stop.external_text.text == "C2"
