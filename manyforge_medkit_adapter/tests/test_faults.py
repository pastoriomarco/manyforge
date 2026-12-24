"""Hermetic tests of the stateless fault mapper and its reconciliation."""

from __future__ import annotations

from pathlib import Path
from types import SimpleNamespace

from manyforge_medkit_adapter.faults import (
    EVENT_FAILED,
    EVENT_PASSED,
    SEVERITY_CRITICAL,
    SEVERITY_ERROR,
    SEVERITY_WARN,
    ErrorCatalog,
    FaultMapper,
    FaultReport,
    open_manyforge_faults,
)
from manyforge_medkit_adapter.ids import SYSTEM_ENTITY_ID, entity_id, fault_code, topic_token

CATALOG = ErrorCatalog(
    {
        "fault_process_exited": "Process exited",
        "controller_lost": "Controller lost",
        "connection_refused": "Connection refused",
        "fault_ros_transport_failed": "Component ROS connection failed",
        "ros_graph_watch_failed": "Component ROS graph watch failed",
    }
)


def _component(component_id: str, code: str | None = None, **fault: object) -> dict:
    state = {"component_id": component_id, "lifecycle": "enabled", "observed_at_ns": 1}
    if code is not None:
        state["lifecycle"] = "fault"
        state["fault"] = {"code": code, "since_ns": 1, "since_utc_ns": 1, **fault}
    return state


def _alarm(
    definition: str,
    subject_kind: str,
    subject_id: str,
    *,
    active: bool = True,
    priority: str = "high",
    activation: str = "activation-1",
    condition: str = "condition-aaaa",
) -> dict:
    return {
        "condition_id": condition,
        "activation_id": activation,
        "definition_id": definition,
        "active": active,
        "priority": priority,
        "title": "Title",
        "message": f"Message on {subject_id}",
        "subject": {"subject_kind": subject_kind, "subject_id": subject_id, "resource_ids": []},
    }


def _shell(components: list | None = (), alarms: list = (), *, truncated: bool = False) -> dict:
    return {
        "component_state": None if components is None else list(components),
        "alarms": {"alarms": list(alarms), "truncated": truncated},
    }


def _codes(reports: list[FaultReport], event: int) -> set[str]:
    return {report.fault_code for report in reports if report.event_type == event}


def test_component_fault_raised_is_failed_critical_and_cleared_is_one_passed():
    mapper = FaultMapper(CATALOG)
    assert mapper.reconcile(_shell([_component("arm")]), []) == []

    raised = mapper.update(_shell([_component("arm", "controller_lost", reason="connection_refused")]))
    assert raised == [
        FaultReport(
            "manyforge.arm.controller_lost",
            EVENT_FAILED,
            SEVERITY_CRITICAL,
            "Controller lost (Connection refused)",
            "arm",
        )
    ]
    # An unchanged stream value reports nothing (no repeated FAILED).
    assert mapper.update(_shell([_component("arm", "controller_lost", reason="connection_refused")])) == []

    cleared = mapper.update(_shell([_component("arm")]))
    assert cleared == [FaultReport("manyforge.arm.controller_lost", EVENT_PASSED, 0, "", "arm")]
    assert mapper.update(_shell([_component("arm")])) == []


def test_component_fault_description_carries_its_history_record():
    mapper = FaultMapper(CATALOG)
    mapper.reconcile(_shell(), [])
    reports = mapper.update(
        _shell(
            [_component("arm", "fault_process_exited")],
            [_alarm("manyforge.runtime.component_fault", "component", "arm", activation="activation-7")],
        )
    )
    # The component-fault alarm is the same condition: one medkit fault.
    assert [report.fault_code for report in reports] == ["manyforge.arm.fault_process_exited"]
    assert reports[0].description == "Process exited [History: activation-7]"


def test_component_fault_description_renders_its_typed_cause():
    mapper = FaultMapper(CATALOG)
    mapper.reconcile(_shell(), [])
    cause = {"code": "ros_graph_watch_failed", "producer": "kernel"}
    reports = mapper.update(_shell([_component("arm", "fault_ros_transport_failed", cause=cause)]))
    assert [report.description for report in reports] == [
        "Component ROS connection failed: Component ROS graph watch failed"
    ]


def test_two_components_with_one_code_stay_two_faults():
    mapper = FaultMapper(CATALOG)
    mapper.reconcile(_shell(), [])
    reports = mapper.update(
        _shell([_component("left", "controller_lost"), _component("right", "controller_lost")])
    )
    assert {(r.fault_code, r.source_id) for r in reports} == {
        ("manyforge.left.controller_lost", "left"),
        ("manyforge.right.controller_lost", "right"),
    }
    cleared = mapper.update(_shell([_component("left"), _component("right", "controller_lost")]))
    assert cleared == [FaultReport("manyforge.left.controller_lost", EVENT_PASSED, 0, "", "left")]


def test_alarms_carry_their_catalog_priority_and_history_record():
    mapper = FaultMapper(CATALOG)
    mapper.reconcile(_shell(), [])
    reports = mapper.update(
        _shell(
            alarms=[
                _alarm("manyforge.motion.runtime_collision", "component", "arm", priority="critical"),
                _alarm("manyforge.runtime.previous_session_unclean", "cell", "cell-a", priority="medium"),
                _alarm("manyforge.motion.execution_fault", "operation", "7", condition="condition-1"),
                _alarm("manyforge.motion.execution_fault", "operation", "8", condition="condition-2"),
            ]
        )
    )
    by_code = {report.fault_code: report for report in reports}
    assert by_code["manyforge.arm.manyforge.motion.runtime_collision"].severity == SEVERITY_CRITICAL
    cell = by_code[f"manyforge.{SYSTEM_ENTITY_ID}.manyforge.runtime.previous_session_unclean"]
    assert (cell.severity, cell.source_id) == (SEVERITY_WARN, SYSTEM_ENTITY_ID)
    assert cell.description == "Title: Message on cell-a [History: activation-1]"
    # Two operations' conditions of one definition stay two faults.
    assert {
        f"manyforge.{SYSTEM_ENTITY_ID}.manyforge.motion.execution_fault.condition-1",
        f"manyforge.{SYSTEM_ENTITY_ID}.manyforge.motion.execution_fault.condition-2",
    } <= set(by_code)
    assert by_code[
        f"manyforge.{SYSTEM_ENTITY_ID}.manyforge.motion.execution_fault.condition-1"
    ].severity == SEVERITY_ERROR

    # A returned (inactive) alarm is cleared.
    cleared = mapper.update(
        _shell(alarms=[_alarm("manyforge.motion.runtime_collision", "component", "arm", active=False)])
    )
    assert _codes(cleared, EVENT_PASSED) == set(by_code)


def test_unavailable_component_model_and_truncated_alarm_page_clear_nothing():
    mapper = FaultMapper(CATALOG)
    mapper.reconcile(
        _shell(
            [_component("arm", "controller_lost")],
            [_alarm("manyforge.runtime.previous_session_unclean", "cell", "cell-a")],
        ),
        [],
    )
    assert mapper.update(_shell(None, [], truncated=True)) == []
    cleared = mapper.update(_shell([], []))
    assert len(_codes(cleared, EVENT_PASSED)) == 2


def test_reconcile_on_connect_fails_active_and_passes_stale_manyforge_faults():
    mapper = FaultMapper(CATALOG)
    reports = mapper.reconcile(
        _shell([_component("arm", "controller_lost")]),
        [
            ("manyforge.arm.controller_lost", "arm"),
            ("manyforge.gone.controller_lost", "gone"),
            ("MOTOR_OVERHEAT", "/motor"),  # another reporter's fault: untouched
        ],
    )
    assert reports == [
        FaultReport("manyforge.arm.controller_lost", EVENT_FAILED, SEVERITY_CRITICAL, "Controller lost", "arm"),
        FaultReport("manyforge.gone.controller_lost", EVENT_PASSED, 0, "", "gone"),
    ]


def test_reconcile_keeps_alarm_faults_unknown_on_a_truncated_page():
    mapper = FaultMapper(CATALOG)
    reports = mapper.reconcile(
        _shell([], [], truncated=True),
        [
            (f"manyforge.{SYSTEM_ENTITY_ID}.manyforge.runtime.previous_session_unclean", SYSTEM_ENTITY_ID),
            ("manyforge.arm.controller_lost", "arm"),
        ],
    )
    assert reports == [FaultReport("manyforge.arm.controller_lost", EVENT_PASSED, 0, "", "arm")]


def test_open_manyforge_faults_reads_list_faults_answer():
    faults = [
        SimpleNamespace(fault_code="manyforge.arm.controller_lost", reporting_sources=["arm"]),
        SimpleNamespace(fault_code="MOTOR_OVERHEAT", reporting_sources=["/motor"]),
    ]
    assert open_manyforge_faults(faults) == [("manyforge.arm.controller_lost", "arm")]


def test_names_are_one_to_one_and_valid_for_medkit_and_ros():
    assert entity_id("arm_left") == "arm_left"
    assert entity_id("arm-left") == "arm-left"
    assert entity_id("arm.left") == "_" + b"arm.left".hex()
    assert topic_token("arm-left") == "_" + b"arm-left".hex()
    assert entity_id("arm.left") != entity_id("arm_left")
    assert fault_code(entity_id("arm.left"), "x").count(".") == 2


def test_error_catalog_loads_the_repository_catalog():
    root = Path(__file__).resolve().parents[2]
    catalog = ErrorCatalog.load(root / "manyforge_core/resources/error_catalog.tsv")
    assert catalog.text("fault_process_exited") != "fault_process_exited"
    assert catalog.text("no_such_code_anywhere") == "no_such_code_anywhere"
