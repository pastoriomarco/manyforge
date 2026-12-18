#!/usr/bin/env python3
"""Refuse any error code the program uses that the error catalog lacks.

The catalog is `manyforge_core/resources/error_catalog.tsv`: one line per error,
five tab-separated columns `code`, `compact text`, `full text`, `retired`
(empty while live, else the release that retired the code) and `kind`
(`code`, `reason` or `event`). The area is the code prefix; there is no
severity column.

Besides the used codes, the check refuses:

- an `event` row (OD-561: an informational code, never an error) used by
  literal at an error-construction site or listed under `codes:` of the
  details model; an error code or reason named by literal at an event site
  (`event_problems`). In C++ the generated `event_codes::k<Name>` constants are of the
  distinct type `EventCode`, which no error parameter accepts (the compiler
  checks that);
- a used code that is retired (OD-501 (a): a retired code is never reused);
- a token of a C++ one-line JSON stderr diagnostic (`"{\"code\":\"token\"...`)
  without a live catalog row (`stderr_code_problems`); such a token may be a
  code or an event;
- an `ErrorReason` token (manyforge_link_schema/data/error_details.yaml
  `reasons`) or a code that file types (`codes`) without a catalog row: reason
  values are catalog rows with their own text (OD-516 (3.3));
- a change against the release baseline `ERROR_BASELINE` (OD-501 (a), (b);
  OD-510 (8)): a baseline code deleted or brought back from retired; the
  `ErrorReason` order changed (append-only: a new token goes at the end); a
  reason taken from a code's allowed set; a code's details member removed or
  changed, or a new member that is not omittable. The baseline is the
  released catalog with the details model, written at release by
  `--write-baseline <release>`; while none is committed the check compares
  the tree against itself.

A code is "used" when a snake_case string literal (two or more segments) appears
at one of these error-construction sites in non-test sources:

- C++: the first literal argument of a call (template arguments allowed)
  whose name ends in `Error`, `Failure`, `Refusal`, `Rejection` or
  `Exception`, or is one of the helpers in `_CALLS` or `_CPP_CALLS`; an
  `ErrorDTO{...}` initializer; a `kError*`/`k*ReasonCode` constant; a
  `{"code", ...}` canonical member; a closed `{"reason", "..."}` or
  `{"reason_code", "..."}` pair; a generated catalog constant named through
  its namespace (`codes::k<CamelCode>`, `error_codes::k<CamelCode>`). Per file: the listed argument of a
  `_MESSAGE_FIRST` helper (`reject<T>("message", "code")`) and a literal
  assigned to a `_REASON_VARS` variable.
- Python: the first literal argument of a call whose name ends in `Error`,
  `Failure`, `Refusal`, `Rejection` or `Exception`, or a `_CALLS` helper with
  an optional leading underscore, or a `_PY_CALLS` name; a `"code": "..."`,
  `"reason_code": "..."` or `"error_code": "..."` member; a `code=`,
  `reason_code=` or `error_code=` keyword or assignment. Per file: the
  `_PY_REASONS` forms.
- A `_CODE_VOCABULARIES` entry whose constant or quoted code a non-test,
  non-generated source references.
- TypeScript: a code compared in a branch (`code === '...'`, `code !== '...'`).
- C++, any file: the argument of a function whose string parameter is named
  `code`, `reason_code` or `error_code` (declared in the file or a same-name
  header; for example `Require(cond, "code", "message")`); the literal arms
  of a conditional code argument (`Error(c ? "a" : "b", ...)`); a literal
  returned by a code-returning `..._error` function; `Err({"code", ...})`.
- Python, by syntax: the forms above also as a conditional or an `or`
  default (`"a" if c else "b"`, `reason or "a"`), a `..._CODE` constant or
  `code` class attribute, and a same-file helper or class with a `code`
  parameter.

Codes built at runtime are enumerated in `_RUNTIME_FAMILIES` from the closed
set their variable part ranges over; they count as used while the producer
still contains the template. A few operator-facing codes are produced where no
pattern can see them (a reason assignment, a projection reason, a reason-code
constant); `_INDIRECT_CODES` names each with its producer file, and the code
counts as used while that file still contains it quoted or as
`ErrorReason::<code>`. `--list` prints every used code; `--seed` prints the
missing ones as catalog rows with a humanized compact text and an empty
full text, for a human to complete.
"""

from __future__ import annotations

import argparse
import ast
import json
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[2]
CATALOG = ROOT / "manyforge_core/resources/error_catalog.tsv"
ERROR_DETAILS = ROOT / "manyforge_link_schema/data/error_details.yaml"
ERROR_BASELINE = ROOT / "manyforge_core/resources/error_catalog.baseline.json"
_KINDS = ("code", "reason", "event")
_RELEASE = r"\d+\.\d+\.\d+"

_CODE = r"[a-z][a-z0-9]*(?:_[a-z0-9]+)+"
# A reason row may be one word (the perception result reason `preempted`, OD-518 D4).
_REASON_TOKEN = r"[a-z][a-z0-9]*(?:_[a-z0-9]+)*"
_ERROR_NAME = r"[A-Za-z_]\w*(?:Error|Failure|Refusal|Rejection|Exception)"
# Helpers whose literal argument is an error code (C++ and Python).
_CALLS = (
    "fail",
    "invalid",
    "reject",
    "refuse",
    "refused",
    "failure",
    "coordinator_error",
    "stage_error",
    "ErrorResponse",
    "DetailedErrorResponse",
    "ApplyErrorResponse",
    "ApplyKnownNoEffectErrorResponse",
    "ApplyErrorResponseFromJournalEvidence",
    "RetainTerminalFailure",
    "retain_pre_effect_failure",
    "TypedError",
    "RequestInvalid",
)
# Python-only helpers and error classes, matched by exact name (a bare `error`
# would match logger calls).
_PY_CALLS = (
    "_error",
    "_fault_class",
    "_diagnostic",
    "_reason",
    "_trace_unavailable",
    "_record_node_failure",
    "_record_owner_failure",
    "_record_owner_error",
    "mark_malformed",
    "ApplyRefused",
    "ApplyStepFailed",
    "_NodeRefused",
)
# C++-only helpers whose literal argument is an error code, with an optional
# leading underscore.
_CPP_CALLS = (
    "error",
    "Error",
    "err",
    "err_structured",
    "rejected",
    "Reject",
    "Rejected",
    "reject_owned",
    "reject_state",
    "failed",
    "Fail",
    "CoreFail",
    "AlarmFail",
    "StoreFail",
    "HistorianFail",
    "FailNative",
    "fail_physical",
    "failure_profile",
    "unknown",
    "stale",
    "not_sent",
    "Invalid",
    "InvalidConfiguration",
    "invalid_profile",
    "invalid_publication",
    "mark_invalid",
    "ErrorValue",
    "PublishUnavailable",
    "source_unavailable",
    "RefusedBeforeEffect",
    "RefuseKernel",
    "LatchAndThrow",
    "emit",
    "bb_error",
    "channel_error",
    "digest_input_error",
    "global_rule_error",
    "gripper_runtime_error",
    "projection_error",
    "rule_error",
    "snapshot_error",
    "source_error",
    "state_error",
    "state_view_error",
    "stop_error",
    "stop_acceptance_input_error",
    "switch_error",
    "terminal_input_error",
    "ambiguous_resolution_error",
    "candidate_error",
    "planning_error",
    "readiness_error",
    "resolution_error",
    "route_publication_error",
    "AuthoringNotReady",
    "carrier_frame_unresolved",
    "invalid_value",
    "measured_source_unavailable",
)


# C++ template arguments, one nesting level (`reject<std::unique_ptr<T>>(`).
_TEMPLATE = r"(?:<(?:[^;(){}<>]|<[^;(){}<>]*>)*>\s*)?"


def _call(names: str) -> re.Pattern[str]:
    # The literal may follow C++ template arguments and up to three non-literal
    # arguments (for example `RetainTerminalFailure(journal, intent, "code", ...)`).
    return re.compile(
        r"\b(?:" + names + r")\s*" + _TEMPLATE + r"\(\s*"
        r"(?:[A-Za-z_][\w:.\->*&]*\s*,\s*){0,3}"
        r"(?:std::string\s*\(\s*)?[\"'](" + _CODE + r")[\"']"
    )


# A typed block row built in place: `blocks.push_back({"code", ...})` (OD-517 H-1).
_PUSH_BACK_CODE = re.compile(r"\bblocks\.push_back\(\s*\{\s*\"(" + _CODE + r")\"")
# A documented fault log line: `manyforge_fault code=<code>` (OD-517 H-2; OBSERVABILITY.md).
_FAULT_LINE_CODE = re.compile(r"manyforge_fault code=(" + _CODE + r")\b")
_CALL = _call(_ERROR_NAME + r"|_?(?:" + "|".join(_CALLS + ("unavailable",)) + r")")
_PATTERNS = {
    ".cpp": (
        _CALL,
        _PUSH_BACK_CODE,
        _FAULT_LINE_CODE,
        _call(r"_?(?:" + "|".join(_CPP_CALLS) + r")"),
        re.compile(r"ErrorDTO(?:\s+\w+)?\s*\{\s*(?:std::string\s*\(\s*)?\"(" + _CODE + r")\""),
        re.compile(r"\bk\w*(?:Error|ReasonCode|Code)\w*\s*=\s*\"(" + _CODE + r")\""),
        re.compile(r"\{\s*\"code\"\s*,\s*(?:CanonicalValue\s*\(\s*)?\"(" + _CODE + r")\""),
        # An ErrorDTO braced into a result: `Result<T>::Err({"code", ...})`.
        re.compile(r"\bErr\s*\(\s*\{\s*\"(" + _CODE + r")\""),
        re.compile(r"\bSegmentLimitFailure\s*\{\s*\"(" + _CODE + r")\""),
    ),
    ".py": (
        _CALL,
        _call("|".join(_PY_CALLS)),
        re.compile(r"[\"'](?:reason_|error_)?code[\"']\s*:\s*[\"'](" + _CODE + r")[\"']"),
        re.compile(r"\b(?:reason_|error_)?code\s*=\s*[\"'](" + _CODE + r")[\"']"),
    ),
    ".ts": (
        re.compile(r"\b[cC]ode\s*[!=]==\s*'(" + _CODE + r")'"),
        re.compile(r"'(" + _CODE + r")'\s*[!=]==\s*[\w.?]*[cC]ode\b"),
    ),
}
_PATTERNS[".hpp"] = _PATTERNS[".cpp"]
# C++ `{"reason", "..."}` / `{"reason_code", "..."}` pair in an ErrorDTO or
# detail initializer; the closing brace keeps out field lists such as
# `shape(v, {"reason", "last_accepted_source_sequence", ...})`, and a pair
# that is a later argument closing a call keeps out a two-name list such as
# `closed(fact, {"reason_code", "later_count"})` (a sole argument such as
# `details.insert({"reason_code", ...})` still counts).
_CPP_REASON_MEMBER = re.compile(
    r"(,\s*)?\{\s*\"reason(?:_code)?\"\s*,\s*(?:std::string\s*\(\s*)?\"(" + _CODE + r")\""
    r"\s*\)?\s*\}(\s*\))?"
)
# File -> {helper: zero-based argument index} for local C++ helpers whose code
# is not the first literal argument (for example `reject<T>("message", "code")`
# or `error(code, "message", "reason")`). The argument counts when it is a
# literal or a conditional between two literals.
_RESOURCE_KERNEL = {"reject": 1, "refuse": 1, "error": 2}
_MESSAGE_FIRST = {
    **{
        f"manyforge_core/src/{name}": _RESOURCE_KERNEL
        for name in (
            "resource_addressed_execution_kernel.cpp",
            "resource_addressed_execution_kernel_internal.hpp",
            "resource_addressed_kernel_admission.cpp",
            "resource_addressed_kernel_cell_latch.cpp",
            "resource_addressed_kernel_events.cpp",
            "resource_addressed_kernel_global_io_rules.cpp",
            "resource_addressed_kernel_immediate_step.cpp",
            "resource_addressed_kernel_io_rules.cpp",
            "resource_addressed_kernel_operations.cpp",
            "resource_addressed_kernel_program_blackboard.cpp",
            "resource_addressed_kernel_runtime.cpp",
            "resource_addressed_kernel_status.cpp",
            "resource_addressed_kernel_stop.cpp",
            "resource_addressed_kernel_takeover.cpp",
            "resource_addressed_kernel_takeover_fallback.cpp",
        )
    },
    "manyforge_core/src/resource_addressed_kernel_io_rules.cpp": {
        **_RESOURCE_KERNEL, "rule_error": 1},
    "manyforge_core/src/resource_addressed_kernel_operations.cpp": {
        **_RESOURCE_KERNEL, "mark_failed": 2},
    "manyforge_core/src/collision_validation_coordinator.cpp": {"record_violation": 3},
    "manyforge_core/src/execution_kernel.cpp": {
        "reject": 2,
        "settle_local_failure": 5,
        "finalize_prepared_motion_cancellation_if_requested": 4,
    },
    "manyforge_core/src/kernel_cell_admission_owner.cpp": {"Reject": 1},
    "manyforge_core/src/motion_target_resolution.cpp": {"invalid_target_shape": 1},
    "manyforge_core/src/operation_intent.cpp": {"invalid": 1},
    "manyforge_core/src/ordered_contact_validation.cpp": {"make_release_violation": 3},
    "manyforge_core/src/prepared_motion_evidence_codec.cpp": {"require_digest": 1},
    "manyforge_core/src/prepared_operation_participant_codec.cpp": {"embedded": 1},
    "manyforge_core/src/execution_port_participant.cpp": {"fault": 2},
    "manyforge_core/src/participant_stop_stage_helper.cpp": {"stage_error": 1},
    "manyforge_core/src/parallel_collision_validation_worker_pool.cpp": {"exception_bundle": 1},
    "manyforge_core/src/resource_slot_table.cpp": {
        "reject": 1, "reject_value": 1, "refuse": 1},
    "manyforge_core/src/runtime_contract_manifest_codec.cpp": {
        "reject": 2, "canonical_failure": 1},
    "manyforge_core/src/runtime_participant_binding.cpp": {"invalid": 1},
    "manyforge_core/src/runtime_participant_policy.cpp": {"invalid": 1},
    "manyforge_core/src/runtime_participant_registry.cpp": {"reject": 1},
    "manyforge_collision/src/manyforge_collision_engine.cpp": {"refusal": 1},
    "manyforge_component_manager/src/manager_runtime_convergence_coordinator.cpp": {
        "reject": 2},
    "manyforge_perception_provider/src/provider_model.cpp": {"Finish": 1},
    "manyforge_roboplan/src/cartesian_planning_contract.cpp": {
        "fail": 1, "cartesian_incomplete_error": 1, "set_path_parameterization_error": 1},
    "manyforge_roboplan/src/managed_projection_registry.cpp": {"WorkerFailure": 2},
    "manyforge_roboplan/src/process_contained_candidate_client.cpp": {"error": 2},
    "manyforge_roboplan/src/product_backed_runtime_participant_resolver.cpp": {"Reject": 1},
    "manyforge_roboplan/src/retained_focused_adapters.cpp": {
        "adapter_error": 2, "validation_error": 2},
    "manyforge_roboplan/src/retained_planner_scene_projection.cpp": {
        "projection_error": 1, "invalid": 1, "error": 2},
    "manyforge_roboplan/src/roboplan_candidate_computer.cpp": {"fail": 2, "make_error": 2},
    "manyforge_roboplan/src/roboplan_planner_backend.cpp": {"error": 2},
    "manyforge_roboplan/src/sealed_program_execution_capture.cpp": {"CaptureError": 1},
    "manyforge_xarm_control/src/xarm_arm_adapter.cpp": {"unconfirmed": 1},
}
# File -> C++ reason variables whose literal assignments are codes
# (`result.reason = "..."`). Status reasons (resource_addressed_kernel_status.cpp,
# scene_runtime_state_owner.cpp) are deliberately absent.
_REASON_VARS = {
    "manyforge_core/src/ordered_contact_validation.cpp": (
        "*error_reason", "summary.invalid_reason"),
    "manyforge_core/src/runtime_collision_lookahead_session.cpp": (
        "result.reason", "error_reason", "out.error_reason"),
    "manyforge_roboplan/src/cartesian_planning_contract.cpp": ("reason",),
    "manyforge_xarm_control/src/xarm_driver_services.cpp": ("result.reason",),
}
# File -> Python reason forms that reach an operator, API client or the
# assistant: "assignment" (`reason = "..."`, `reason="..."`) and/or "member"
# (`"reason": "..."`).
_PY_REASONS = {
    "manyforge_assistant_bridge/bridge.py": ("member",),
    "manyforge_headless_api/control_state.py": ("assignment",),
    "manyforge_operator/isaac.py": ("assignment",),
}
_PY_REASON_FORMS = {
    "assignment": re.compile(r"(?<![\w.])reason\s*=\s*[\"'](" + _CODE + r")[\"']"),
    "member": re.compile(r"[\"']reason[\"']\s*:\s*[\"'](" + _CODE + r")[\"']"),
}
# Producer file -> codes it produces at a site no pattern above can see.
_INDIRECT_CODES = {
    "manyforge_core/include/manyforge_core/types/carried_object_lost.hpp": (
        "carried_object_lost",
    ),
    # The other arm of a conditional whose first arm a pattern sees.
    "manyforge_model_receiver/service.py": (
        "model_request_failed",
        "model_response_schema_invalid",
        "model_confidence_below_threshold",
    ),
    "manyforge_core/src/execution_collision_support.cpp": (
        "grasp_contact_before_terminal_window",
    ),
    "manyforge_core/src/resource_addressed_kernel_events.cpp": (
        "motion_admission_closed",
        "runtime_scale_reconcile_unavailable",
    ),
    "manyforge_core/src/resource_addressed_kernel_io_rules.cpp": (
        "motion_interrupt_signal_trip",
    ),
    "manyforge_core/src/resource_addressed_kernel_status.cpp": (
        "operation_recovery_invalid",
    ),
    "manyforge_core/src/sqlite_operation_journal.cpp": (
        "operation_journal_busy",
        "operation_journal_start_invalid",
    ),
    "manyforge_headless_api/identity.py": ("start_identity_required",),
    "manyforge_deployment/src/io_signal_catalog.cpp": (
        "ai_model_configuration_invalid",
    ),
    "manyforge_deployment/src/program_reference_validator.cpp": (
        "collision_body_missing",
    ),
    "manyforge_headless/src/sqlite_event_history_store.cpp": (
        "historian_storage_busy",
    ),
    "manyforge_headless_api/control_state.py": (
        "source_recovered",
        "control_projection_source_unavailable",
    ),
    "manyforge_roboplan/src/geometric_contact_input_provider.cpp": (
        "contact_bodies_static",
        "mesh_depth_vertex_cap_reached",
        "mesh_not_closed",
        "active_tcp_contact_bodies_unavailable",
    ),
    "manyforge_roboplan/src/retained_gripper_route_publication_owner.cpp": (
        "route_predecessor_gripper_rollback_failed",
    ),
    "manyforge_roboplan/src/retained_kinematic_state_projector.cpp": (
        "retained_state_projection_failed",
    ),
    "manyforge_roboplan/src/retained_ros2_control_runtime_handle.cpp": (
        "ros2_control_hardware_state_timeout",
    ),
    "manyforge_roboplan/src/ros_boolean_output_provider.cpp": (
        "io_output_acceptance_unknown",
    ),
    "manyforge_scene/src/logical_scene_owner_store.cpp": (
        "active_bundle_publication_not_current",
    ),
    "manyforge_headless_api/component_overview.py": (
        "applied_program_unavailable",
        "execution_target_unavailable",
        "controlled_stop_capability_unavailable",
        "admission_unavailable",
        "alarm_owner_unavailable",
        "component_model_unavailable",
        "owner_response_rejected",
        "source_model_unavailable",
        "stop_state_unavailable",
        "source_stale",
    ),
    "manyforge_core/src/execution_kernel.cpp": (
    ),
    "manyforge_core/src/participant_stop_stage_helper.cpp": (
        "controlled_hard_stop_brake_invalid",
        "controlled_hard_stop_elapsed_invalid",
        "controlled_hard_stop_limits_unavailable",
        "controlled_hard_stop_rejected",
        "controlled_hard_stop_not_installed",
    ),
    "manyforge_component_manager/src/runtime_observation.cpp": (
        "critical_progress_stale",
        "process_presence_stale",
        "source_report_stale",
    ),
    "manyforge_composer/backend/execution_observation_stream.py": (
        "execution_observation_projection_invalid",
    ),
    "manyforge_deployment/src/retained_io_policy_compiler.cpp": (
        "global_interrupt_group_invalid",
        "global_interrupt_key_type_conflict",
        "global_interrupt_scope_invalid",
        "retained_global_rule_invalid",
    ),
    "manyforge_deployment/src/activation_pose_source_internal.cpp": (
        "ai_model_api_key_env_invalid",
        "scene_pose_source_relative_reference_gripper_link_invalid",
        "scene_pose_source_relative_references_conflict",
    ),
    "manyforge_ros2_control_execution/src/ros2_gripper_command_backend.cpp": (
        "gripper_command_subscriber_unavailable",
        "gripper_state_feedback_stale",
        "gripper_state_feedback_unavailable",
        "gripper_state_publisher_unavailable",
        "gripper_transport_kind_invalid",
        "ros_gripper_command_goal_rejected",
        "scene_projection_unavailable",
        "scene_projection_worker_unavailable",
    ),
    "manyforge_headless_api/cli.py": (
        "headless_cli_invalid",
    ),
    "manyforge_core/src/io_rule_outcome_codec.cpp": (
        "io_rule_outcome_invalid",
    ),
    "manyforge_headless/src/node_environment_projection.cpp": (
        "manager_runtime_unavailable",
    ),
    "manyforge_headless_api/control_dispatch.py": (
        "manual_handover_required",
        "manual_operation_scope_stale",
    ),
    "manyforge_core/include/manyforge_core/types/operator_alarm_attention.hpp": (
        "operator_alarm_state_unavailable",
    ),
    "manyforge_roboplan/src/roboplan_cartesian_trajectory_dynamics.cpp": (
        "cartesian_trajectory_interpolant_joint_mapping_invalid",
    ),
    "manyforge_core/src/runtime_collision_query_session.cpp": (
        "runtime_contact_release_policy_invalid",
        "runtime_query_snapshot_invalid",
    ),
    "manyforge_core/include/manyforge_core/types/program_execution_control.hpp": (
        "selection_release_unavailable",
    ),
    "manyforge_headless/src/program_link.cpp": (
        "program_runner_socket_unavailable",
    ),
    "manyforge_roboplan/src/ros_managed_runtime_host.cpp": (
        "program_reset_position_unavailable",
    ),
}
# Reason-code vocabularies: a listed code counts as used only while a non-test
# source references its constant (`reason_codes::kName`, `ReasonCode.NAME`) or
# quotes the code itself outside the vocabularies.
# Closed sets that runtime-built codes vary over, each copied from its source
# (tests/test_error_catalog.py checks the enum-backed ones still match).
# runtime_snapshot.cpp kRoles (the status sections a snapshot carries).
_SNAPSHOT_ROLES = ("manager", "logical_scene", "scene_runtime", "viewer_pose_sessions")
_PROGRAM_CYCLE_STATES = (  # control state v6 (control_protocol.py ProgramCycleState)
    "idle_after_reset", "starting", "running", "resetting",
    "terminal_awaiting_reset")
_PROGRAM_RUN_STATES = (  # run_owner.cpp RunStateName
    "running", "intervention_required", "halting", "halted", "stopping",
    "stopped", "succeeded", "failed")
_STOP_STAGE_MODES = ("soft_on_path", "spring_back")  # participant_stop_stage_helper `mode`
# ComponentOverviewFacts capture names (service.py) and the shell's required
# sections (control_state.py).
_OVERVIEW_CAPTURES = (
    "runtime", "alarms", "authoring_admission", "program_cycle", "applied_program",
    "applied_program_status", "source_model", "execution_identity",
    "execution_targets", "execution_control")
_SHELL_SECTIONS = ("runtime", "alarms", "authoring_admission", "program_cycle")
# Producer file -> {the template it builds a code from, exactly as written:
# every code it builds}. The codes count as used while the producer still
# contains the template.
_RUNTIME_FAMILIES = {
    # A status section's known gaps (OD-518 M3: status tokens, not errors):
    # `<role>_source_invalid` / `<role>_source_absent` over the snapshot roles.
    "manyforge_headless/src/runtime_snapshot.cpp": {
        'name + "_source_invalid"': tuple(f"{role}_source_invalid" for role in _SNAPSHOT_ROLES),
        'name + "_source_absent"': tuple(f"{role}_source_absent" for role in _SNAPSHOT_ROLES),
    },
    "manyforge_program_engine/src/cycle_owner.cpp": {
        '"program_cycle_state_" + std::string(CycleStateName(': tuple(
            f"program_cycle_state_{state}" for state in _PROGRAM_CYCLE_STATES),
        '"program_run_state_" + (run_state.empty() ? std::string("unavailable") : run_state)': tuple(
            f"program_run_state_{state}" for state in (*_PROGRAM_RUN_STATES, "unavailable")),
    },
    "manyforge_headless_api/service.py": {
        'f"{name}_projection_invalid"': tuple(
            f"{name}_projection_invalid" for name in _OVERVIEW_CAPTURES),
        'f"{name}_source_unavailable"': ("manager_source_unavailable",),
    },
    "manyforge_headless_api/control_state.py": {
        'f"{missing}_projection_unavailable"': tuple(
            f"{name}_projection_unavailable" for name in _SHELL_SECTIONS),
    },
    "manyforge_headless_api/component_overview.py": {
        'f"{tile_id}_unavailable"': (
            "observe_render_unavailable", "plan_preview_unavailable",
            "execute_control_unavailable"),
    },
    "manyforge_composer/backend/routes_pointcloud.py": {
        'f"pointcloud_{disposition}"': tuple(f"pointcloud_{disposition}" for disposition in (
            "source_owner_mismatch", "scene_owner_unavailable", "cell_identity_mismatch",
            "stream_generation_regressed", "sequence_regressed", "sequence_conflict")),
    },
}
_CODE_VOCABULARIES = {
    "manyforge_core/include/manyforge_core/types/reason_codes.hpp": re.compile(
        r"\b(k\w+)\s*\[\]\s*=\s*\"(" + _CODE + r")\""),
    "manyforge_behavior/manyforge_behavior/reason_codes.py": re.compile(
        r"^\s*([A-Z][A-Z0-9_]*)\s*=\s*\(?\s*\"(" + _CODE + r")\"", re.M),
}
# Files generated from the catalog: they quote every code, so they never prove
# a vocabulary entry used.
_GENERATED = (
    "manyforge_core/include/manyforge_core/types/error_catalog.generated.hpp",
    "manyforge_headless_api/error_codes.py",
    "manyforge_composer/frontend/src/api/errorCatalog.generated.ts",
)
# A generated catalog constant (error_catalog.generated.hpp) named through
# its namespace or an alias of it: `codes::kProgramRunAdmissionFailed`.
_CATALOG_CONSTANT = re.compile(r"(?<![\w:])(?:\w+::)*(?:error_)?codes::(k[A-Z]\w*)")
_VOCABULARY_REFERENCE = re.compile(r"\b(?:reason_codes::|ReasonCode\.)(\w+)")
_QUOTED = re.compile(r"[\"'](" + _CODE + r")[\"']")
_PATTERNS[".tsx"] = _PATTERNS[".ts"]

_SKIP_PARTS = {
    "node_modules",
    "build",
    "install",
    "log",
    "third_party",
    "test",
    "tests",
    "process_tests",
    "__pycache__",
    ".manyforge-dev",
    "qualification",
    "verification",
    "examples",
}


def _is_test(path: Path) -> bool:
    name = path.name
    return (
        name.startswith("test_")
        or name.endswith(("_test.py", ".test.ts", ".test.tsx", "_test.cpp"))
        or name == "conftest.py"
    )


def source_files(root: Path = ROOT):
    for suffix in _PATTERNS:
        for path in root.rglob(f"*{suffix}"):
            relative = path.relative_to(root)
            if _SKIP_PARTS.intersection(relative.parts) or _is_test(path):
                continue
            # scripts/components/ is product code (the component descriptor
            # checks, OD-518: `component_role_unknown_link`); other scripts are tooling.
            if relative.parts[0] in {"scripts", "docs", "tools"} and relative.parts[:2] != ("scripts", "components"):
                continue
            yield path


def _arguments(text: str, start: int) -> list[str]:
    """The top-level arguments of the call whose `(` ends just before `start`."""
    arguments: list[str] = []
    depth = 0
    begin = index = start
    while index < len(text):
        character = text[index]
        if character in "\"'":
            index += 1
            while index < len(text) and text[index] != character:
                index += 2 if text[index] == "\\" else 1
        elif character in "([{":
            depth += 1
        elif character in ")]}":
            if depth == 0:
                arguments.append(text[begin:index])
                return arguments
            depth -= 1
        elif character == "," and depth == 0:
            arguments.append(text[begin:index])
            begin = index + 1
        elif character == ";":
            break
        index += 1
    return arguments


_LITERAL = r"(?:std::string\s*\(\s*)?\"(" + _CODE + r")\"\s*\)?"
_WRAPPED = re.compile(r"\s*(?:std::string\s*)?\((.*)\)\s*", re.S)


def _conditional_parts(argument: str) -> tuple[list[str], list[str]]:
    """`argument` split at its top-level `?` and `:` (never `::`)."""
    parts: list[str] = []
    separators: list[str] = []
    depth = 0
    begin = index = 0
    while index < len(argument):
        character = argument[index]
        if character in "\"'":
            index += 1
            while index < len(argument) and argument[index] != character:
                index += 2 if argument[index] == "\\" else 1
        elif character in "([{":
            depth += 1
        elif character in ")]}":
            depth -= 1
        elif character == ":" and argument[index + 1:index + 2] == ":":
            index += 1
        elif depth == 0 and character in "?:":
            parts.append(argument[begin:index])
            separators.append(character)
            begin = index + 1
        index += 1
    parts.append(argument[begin:])
    return parts, separators


def _argument_literals(argument: str):
    """The codes a C++ argument evaluates to: a literal, or each literal arm
    of a conditional (`c ? "a" : "b"`, chains, parentheses; a non-literal arm
    and every condition are skipped)."""
    literal = re.fullmatch(r"\s*" + _LITERAL + r"\s*", argument)
    if literal:
        yield literal.group(1)
        return
    parts, separators = _conditional_parts(argument)
    if not separators:
        wrapped = _WRAPPED.fullmatch(argument)
        if wrapped:
            yield from _argument_literals(wrapped.group(1))
        return
    for position, part in enumerate(parts[1:], 1):
        before = separators[position - 1]
        after = separators[position] if position < len(separators) else None
        if before == "?" or after != "?":
            yield from _argument_literals(part)


def _message_first_codes(text: str, helpers: dict[str, int]):
    for helper, position in helpers.items():
        call = re.compile(r"\b" + helper + r"\s*" + _TEMPLATE + r"\(")
        for match in call.finditer(text):
            arguments = _arguments(text, match.end())
            if position < len(arguments):
                yield from _argument_literals(arguments[position])


# A C++ function declaration or definition: its name and parameter list.
_CPP_FUNCTION = re.compile(
    r"\b([A-Za-z_]\w*)\s*\(([^;{}()]*(?:\([^()]*\)[^;{}()]*)*)\)\s*"
    r"(?:const\s*)?(?:noexcept\s*)?(?:override\s*)?[{;]"
)
_CPP_CODE_PARAMETER = re.compile(
    r"(?:std::string(?:_view)?|char\s*\*)\s*&?\s*(?:code|reason_code|error_code)\s*$")
_CPP_KEYWORDS = {"if", "while", "for", "switch", "return", "catch", "sizeof"}


def _cpp_code_helpers(text: str) -> dict[str, int]:
    """Functions with a string parameter named `code`, `reason_code` or
    `error_code`: name -> that parameter's zero-based position."""
    helpers: dict[str, int] = {}
    for match in _CPP_FUNCTION.finditer(text):
        if match.group(1) in _CPP_KEYWORDS:
            continue
        for position, parameter in enumerate(_arguments(match.group(2) + ")", 0)):
            if _CPP_CODE_PARAMETER.search(parameter.split("=")[0].strip()):
                helpers.setdefault(match.group(1), position)
                break
    return helpers


# A C++ function named `..._error` that returns a code (`std::optional<
# std::string_view>`, `std::string`, ...): every literal it returns is one;
# except `motion_interrupt_stop_profile_field_error`, which returns the name
# of the invalid field.
_CPP_CODE_RETURNING = re.compile(
    r"(?:std::)?(?:optional<\s*(?:std::)?string(?:_view)?\s*>|string_view|string)"
    r"\s+(?!motion_interrupt_stop_profile_field_error\b)\w*_error\s*\([^;{}]*\)\s*(?:const\s*)?(?:noexcept\s*)?\{"
)
_CPP_RETURNED_LITERAL = re.compile(
    r"\breturn\s+(?:std::(?:optional<[^>]*>|string(?:_view)?)\s*\(\s*)?\"(" + _CODE + r")\"")


def _cpp_returned_codes(text: str):
    for match in _CPP_CODE_RETURNING.finditer(text):
        depth, end = 0, len(text)
        for index in range(match.end() - 1, len(text)):
            depth += {"{": 1, "}": -1}.get(text[index], 0)
            if depth == 0:
                end = index
                break
        yield from _CPP_RETURNED_LITERAL.findall(text, match.end(), end)


_CPP_CALL_NAMES = re.compile(
    r"\b(?:" + _ERROR_NAME + r"|_?(?:"
    + "|".join(_CALLS + ("unavailable",) + _CPP_CALLS) + r"))\s*" + _TEMPLATE + r"\("
)
_CPP_LEADING_NAME = re.compile(r"\s*[A-Za-z_][\w:.\->*&]*\s*")


def _cpp_conditional_codes(text: str):
    """The literal arms of a conditional that is the code argument (the
    first argument after up to three names) of an error-construction call."""
    for match in _CPP_CALL_NAMES.finditer(text):
        arguments = _arguments(text, match.end())
        for argument in arguments[:4]:
            if _CPP_LEADING_NAME.fullmatch(argument):
                continue
            if _conditional_parts(argument)[1]:
                yield from _argument_literals(argument)
            break


_PY_CODE_NAMES = frozenset({"code", "reason_code", "error_code"})
# An upper-case constant named `..._CODE` holds a code; `LOG_CODE` is a log tag.
_PY_CODE_CONSTANT = re.compile(r"(?!LOG_CODE$)_?[A-Z][A-Z0-9_]*_CODE")
_PY_ERROR_CALL = re.compile(
    r"(?:" + _ERROR_NAME + r"|_?(?:" + "|".join(_CALLS) + r")|"
    + "|".join(_PY_CALLS) + r")"
)


def _py_literals(node: ast.AST):
    """The codes a Python expression evaluates to: a literal, each literal arm
    of a conditional, each literal of an `or` chain (a default)."""
    if isinstance(node, ast.Constant) and isinstance(node.value, str):
        if re.fullmatch(_CODE, node.value):
            yield node.value
    elif isinstance(node, ast.IfExp):
        yield from _py_literals(node.body)
        yield from _py_literals(node.orelse)
    elif isinstance(node, ast.BoolOp) and isinstance(node.op, ast.Or):
        for value in node.values:
            yield from _py_literals(value)


def _py_name(node: ast.AST) -> str | None:
    if isinstance(node, ast.Name):
        return node.id
    return node.attr if isinstance(node, ast.Attribute) else None


def _py_code_helpers(tree: ast.AST) -> dict[str, int]:
    """Functions (and classes by their `__init__`) with a parameter named
    `code`, `reason_code` or `error_code`: name -> its positional index."""
    helpers: dict[str, int] = {}
    for node in ast.walk(tree):
        function, name = node, getattr(node, "name", None)
        if isinstance(node, ast.ClassDef):
            function = next((item for item in node.body if isinstance(
                item, ast.FunctionDef) and item.name == "__init__"), None)
        if not isinstance(function, (ast.FunctionDef, ast.AsyncFunctionDef)):
            continue
        parameters = [a.arg for a in function.args.posonlyargs + function.args.args]
        if parameters[:1] in (["self"], ["cls"]):
            parameters = parameters[1:]
        for position, parameter in enumerate(parameters):
            if parameter in _PY_CODE_NAMES:
                helpers.setdefault(name, position)
                break
    return helpers


def _py_ast_codes(relative: str, text: str):
    """Python code sites by syntax: the forms of `_PATTERNS[".py"]` also with
    a conditional or an `or` default, a `code` class attribute, and a call of
    a same-file helper or class with a `code` parameter. A same-file helper
    whose first parameter is no code (`def fail(self, path, ...)`) is skipped."""
    try:
        tree = ast.parse(text)
    except SyntaxError:
        return
    names = set(_PY_CODE_NAMES)
    members = set(_PY_CODE_NAMES)
    forms = _PY_REASONS.get(relative, ())
    if "assignment" in forms:
        names.add("reason")
    if "member" in forms:
        members.add("reason")
    helpers = _py_code_helpers(tree)
    path_first = {name for name, parameter in (
        (m.group(1), m.group(2)) for m in _PY_HELPER_DEFINITION.finditer(text))
        if parameter not in _CODE_PARAMETERS}
    for node in ast.walk(tree):
        if isinstance(node, ast.Call):
            name = _py_name(node.func)
            if name in helpers and helpers[name] < len(node.args):
                yield from _py_literals(node.args[helpers[name]])
            if name and name not in path_first and _PY_ERROR_CALL.fullmatch(name):
                for argument in node.args[:4]:
                    if not isinstance(argument, (ast.Name, ast.Attribute)):
                        yield from _py_literals(argument)
                        break
            for keyword in node.keywords:
                if keyword.arg in names:
                    yield from _py_literals(keyword.value)
        elif isinstance(node, ast.Dict):
            for key, value in zip(node.keys, node.values):
                if isinstance(key, ast.Constant) and key.value in members:
                    yield from _py_literals(value)
        elif isinstance(node, (ast.Assign, ast.AnnAssign)) and node.value is not None:
            targets = node.targets if isinstance(node, ast.Assign) else [node.target]
            if any(isinstance(target, ast.Name) and (
                    target.id in names or _PY_CODE_CONSTANT.fullmatch(target.id))
                   for target in targets):
                yield from _py_literals(node.value)


def _file_codes(relative: str, suffix: str, text: str,
                header_helpers: dict[str, int] | None = None):
    """Codes at the error-construction sites of one non-test source file;
    `header_helpers` are the code helpers its same-name headers declare."""
    if suffix in {".cpp", ".hpp"}:
        text = _without_path_calls(text)
    pattern_text = text if suffix in {".cpp", ".hpp"} else (
        _without_py_path_calls(text) if suffix == ".py" else text)
    for pattern in _PATTERNS[suffix]:
        for match in pattern.finditer(pattern_text):
            yield match.group(1)
    if suffix in {".cpp", ".hpp"}:
        for match in _CPP_REASON_MEMBER.finditer(text):
            # A `for (... : {"reason", "x"})` key list is no pair.
            if text[:match.start()].rstrip().endswith(":"):
                continue
            if not (match.group(1) and match.group(3)):
                yield match.group(2)
        yield from _message_first_codes(text, _MESSAGE_FIRST.get(relative, {}))
        yield from _message_first_codes(
            text, {**(header_helpers or {}), **_cpp_code_helpers(text)})
        yield from _cpp_conditional_codes(text)
        yield from _cpp_returned_codes(text)
        for name in _REASON_VARS.get(relative, ()):
            assignment = re.compile(r"(?<![\w.>])" + re.escape(name) + r"\s*=(?!=)([^;]*);")
            for match in assignment.finditer(text):
                yield from _argument_literals(match.group(1))
    if suffix == ".py":
        for form in _PY_REASONS.get(relative, ()):
            yield from (match.group(1) for match in _PY_REASON_FORMS[form].finditer(text))
        yield from _py_ast_codes(relative, text)


# A typed problem's first argument is its path, not a code (OD-516 (3.1),
# OD-518 D1): `ProblemError("path", ProblemKind::...)`.
_PROBLEM_CALL = re.compile(r"\bProblemError\s*\(")
_PATH_THEN_KIND = re.compile(r"\"[^\"]*\"(?=\s*,\s*(?:\w+::)*ProblemKind::)")
# A `_CALLS` helper this file defines with a first parameter that is no code
# (`fail(std::string_view path, ...)`): its literal is a path or a projection
# name, not a code (OD-518 D3).
_HELPER_DEFINITION = re.compile(
    r"\b(?:void|auto|NodeFailure)\s+(" + "|".join(_CALLS + _CPP_CALLS) + r")\s*\(\s*(?:const\s+)?[\w:<>]+\s*&?\s*(\w+)\s*[,)=]")
_CODE_PARAMETERS = {"code", "reason", "reason_code", "error_code", "token"}


def _without_path_calls(text: str) -> str:
    """`text` with the calls whose first literal is no code renamed, so the
    code patterns skip them: typed problems and same-file helpers whose first
    parameter is not a code."""
    text = _PROBLEM_CALL.sub("Problem_(", text)
    # Any `"literal", [ns::]ProblemKind::...`: the literal is the problem's path (OD-516 (3.1)).
    text = _PATH_THEN_KIND.sub('""', text)
    for name, parameter in {m.group(1): m.group(2) for m in _HELPER_DEFINITION.finditer(text)}.items():
        if parameter not in _CODE_PARAMETERS:
            text = re.sub(r"\b" + name + r"\s*\(", name + "_path_(", text)
    return text


_PY_HELPER_DEFINITION = re.compile(
    r"\bdef\s+(" + "|".join(_CALLS) + r")\s*\(\s*(?:self\s*,\s*)?(\w+)")


def _without_py_path_calls(text: str) -> str:
    """As _without_path_calls, for a Python file's own helpers (`def fail(self,
    path, message, code=...)`: its first literal is a path)."""
    for name, parameter in {m.group(1): m.group(2) for m in _PY_HELPER_DEFINITION.finditer(text)}.items():
        if parameter not in _CODE_PARAMETERS:
            text = re.sub(r"\b" + name + r"\s*\(", name + "_path_(", text)
    return text


def _camel(code: str) -> str:
    """The C++ constant name generate_error_catalog.py gives `code`."""
    return "k" + "".join(part[:1].upper() + part[1:] for part in code.split("_"))


def used_codes(root: Path = ROOT, catalog: Path | None = None) -> dict[str, str]:
    """Every used code with the first file that uses it; `catalog` (default:
    the repository's, when `root` holds it) names the codes behind the
    generated `k<CamelCode>` constants."""
    catalog = catalog or root / CATALOG.relative_to(ROOT)
    constants = ({_camel(code): code for code, row in catalog_codes(catalog).items() if row[3] == "code"}
                 if catalog.is_file() else {})
    found: dict[str, str] = {}
    quoted: set[str] = set()
    references: set[str] = set()
    paths = sorted(source_files(root))
    header_helpers: dict[str, dict[str, int]] = {}
    for path in paths:
        if path.suffix == ".hpp":
            header_helpers.setdefault(path.stem, {}).update(
                _cpp_code_helpers(path.read_text(encoding="utf-8", errors="replace")))
    for path in paths:
        relative = path.relative_to(root).as_posix()
        text = path.read_text(encoding="utf-8", errors="replace")
        for code in _file_codes(relative, path.suffix, text, header_helpers.get(path.stem)):
            found.setdefault(code, relative)
        if path.suffix in {".cpp", ".hpp"} and relative not in _GENERATED:
            for name in _CATALOG_CONSTANT.findall(text):
                if name in constants:
                    found.setdefault(constants[name], relative)
        if relative not in _CODE_VOCABULARIES and relative not in _GENERATED:
            quoted.update(_QUOTED.findall(text))
            references.update(_VOCABULARY_REFERENCE.findall(text))
    for relative, codes in _INDIRECT_CODES.items():
        path = root / relative
        if not path.is_file():
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        for code in codes:
            if f'"{code}"' in text or f"ErrorReason::{code}" in text:
                found.setdefault(code, relative)
    for relative, families in _RUNTIME_FAMILIES.items():
        path = root / relative
        if not path.is_file():
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        for template, codes in families.items():
            if template in text:
                for code in codes:
                    found.setdefault(code, relative)
    for relative, entry in _CODE_VOCABULARIES.items():
        path = root / relative
        if not path.is_file():
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        for name, code in entry.findall(text):
            if name in references or code in quoted:
                found.setdefault(code, relative)
    return found


# Where a History event names its token (OD-561), by literal: the event type of
# a `MakeHistorianEvent(component, "type", ...)` call, the kind of a
# `Record("kind", ...)` activity record (C++), and the `"kind": "..."` of an
# activity record (Python). The payload `code` of an event is written through a
# generated `event_codes::k<Name>` constant, whose type is no error code.
_EVENT_SITES = {
    ".cpp": (re.compile(r"\bMakeHistorianEvent\(\s*[^,()]+,\s*\"(" + _REASON_TOKEN + r")\""),
             re.compile(r"\bRecord\(\s*\"(" + _REASON_TOKEN + r")\"")),
    ".py": (re.compile(r"[\"']kind[\"']\s*:\s*[\"'](" + _REASON_TOKEN + r")[\"']"),),
}
_EVENT_SITES[".hpp"] = _EVENT_SITES[".cpp"]


def event_problems(used: dict[str, str], root: Path = ROOT, catalog: Path | None = None) -> list[str]:
    """The kinds kept apart (OD-561). In C++ the compiler keeps an event
    constant (`EventCode`) out of every error parameter; here: an `event` row
    named by literal at an error-construction site (any language), an
    error code or reason named by literal at an event site."""
    catalog = catalog or root / CATALOG.relative_to(ROOT)
    rows = catalog_codes(catalog) if catalog.is_file() else {}
    problems = [f"event {code!r} (used in {used[code]}) is used as an error code"
                for code in sorted(set(used) & set(rows)) if rows[code][3] == "event"]
    for path in sorted(source_files(root)):
        relative = path.relative_to(root).as_posix()
        if relative in _GENERATED:
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        for pattern in _EVENT_SITES.get(path.suffix, ()):
            for token in pattern.findall(text):
                if token in rows and rows[token][3] != "event":
                    problems.append(f"{rows[token][3]} {token!r} (used in {relative}) is used as an event")
    return problems


# A C++ one-line JSON diagnostic printed to stderr names its token first, as a
# literal: `"{\"code\":\"token\", ...}"` (std::cerr, fprintf or fputs). The
# token is a code or an event; either way it needs a live catalog row. A format
# substitution (`\"%s\"`) is no literal and is not matched.
_STDERR_CODE = re.compile(r'"\{\\"code\\":\\"(' + _CODE + r')\\"')


def stderr_code_problems(root: Path = ROOT, catalog: Path | None = None) -> list[str]:
    """Tokens of the C++ JSON stderr lines without a live catalog row."""
    catalog = catalog or root / CATALOG.relative_to(ROOT)
    rows = catalog_codes(catalog) if catalog.is_file() else {}
    problems = []
    for path in sorted(source_files(root)):
        if path.suffix not in {".cpp", ".hpp"}:
            continue
        relative = path.relative_to(root).as_posix()
        text = path.read_text(encoding="utf-8", errors="replace")
        for token in sorted(set(_STDERR_CODE.findall(text))):
            if token not in rows:
                problems.append(f"stderr code {token!r} (used in {relative}) is missing from "
                                f"{CATALOG.relative_to(ROOT)}")
            elif rows[token][2]:
                problems.append(f"stderr code {token!r} (used in {relative}) is retired in {rows[token][2]}")
    return problems


def catalog_codes(path: Path = CATALOG) -> dict[str, tuple[str, str, str, str]]:
    """token -> (compact, full, retired release or "", kind `code` | `reason` | `event`)."""
    rows: dict[str, tuple[str, str, str, str]] = {}
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        if not line or line.startswith("#"):
            continue
        columns = line.split("\t")
        token = _CODE if columns[4:5] != ["reason"] else _REASON_TOKEN
        if len(columns) != 5 or not re.fullmatch(token, columns[0]) or not columns[1] or (
                columns[3] and not re.fullmatch(_RELEASE, columns[3])) or columns[4] not in _KINDS:
            raise SystemExit(
                f"{path}:{number}: expected code<TAB>compact<TAB>full<TAB>retired release or empty"
                "<TAB>code|reason|event")
        if columns[0] in rows:
            raise SystemExit(f"{path}:{number}: duplicate code {columns[0]}")
        rows[columns[0]] = (columns[1], columns[2], columns[3], columns[4])
    return rows


def _member_signature(spec: dict) -> dict:
    """A details member as the baseline compares it: everything but its notes."""
    spec = spec or {}
    out = {}
    for key, value in sorted(spec.items()):
        if key in {"note", "producers"}:
            continue
        out[key] = _member_signature(value) if isinstance(value, dict) and key in {"items", "values"} \
            else ({name: _member_signature(member) for name, member in sorted(value.items())}
                  if key == "members" and isinstance(value, dict) else value)
    return out


def details_model(path: Path = ERROR_DETAILS) -> dict:
    """The parts of the details model the baseline freezes: the ordered
    `ErrorReason` tokens, each code's allowed reasons and each code's details
    members (its arm's members)."""
    import yaml  # the CI image pins PyYAML (generated-checks.yml)

    data = yaml.safe_load(path.read_text(encoding="utf-8")) if path.is_file() else {}
    data = data or {}
    arms = data.get("arms") or {}
    codes = data.get("codes") or {}
    model = {"reasons": list(data.get("reasons") or []), "allowed_reasons": {}, "members": {}}
    for code, spec in sorted(codes.items()):
        spec = spec or {}
        model["allowed_reasons"][code] = sorted(spec.get("reasons") or [])
        arm = spec.get("arm")
        members = ((arms.get(arm) or {}).get("members") or {}) if arm else {}
        model["members"][code] = {name: _member_signature(member)
                                  for name, member in sorted(members.items())}
    return model


def baseline_of(catalog: dict[str, tuple[str, str, str]], model: dict, release: str) -> dict:
    return {
        "release": release,
        "codes": {code: row[2] for code, row in sorted(catalog.items())},
        **model,
    }


def model_problems(catalog: dict[str, tuple[str, str, str]], model: dict) -> list[str]:
    """Reason tokens and typed codes without a catalog row."""
    problems = []
    reasons = model["reasons"]
    for token in sorted({t for t in reasons if reasons.count(t) > 1}):
        problems.append(f"reason {token!r} is listed twice in ErrorReason")
    for token in reasons:
        if token not in catalog:
            problems.append(f"reason {token!r} has no catalog row")
    for code, allowed in model["allowed_reasons"].items():
        if code not in catalog:
            problems.append(f"code {code!r} of the details model has no catalog row")
        elif catalog[code][3] == "event":
            problems.append(f"event {code!r} is listed under `codes:` of the details model")
        for token in allowed:
            if token not in reasons:
                problems.append(f"code {code!r} allows reason {token!r}, which ErrorReason lacks")
    return problems


def baseline_problems(baseline: dict, current: dict) -> list[str]:
    """What `current` changed against `baseline` that the append-only and
    additive rules forbid (OD-501 (a), (b))."""
    problems = []
    release = baseline.get("release", "baseline")
    for code, retired in baseline["codes"].items():
        if code not in current["codes"]:
            problems.append(f"code {code!r} of {release} was deleted; mark it retired instead")
        elif retired and not current["codes"][code]:
            problems.append(f"code {code!r} was retired in {retired} and is never reused")
    old_reasons = baseline["reasons"]
    if current["reasons"][:len(old_reasons)] != old_reasons:
        problems.append(f"ErrorReason changed the order of {release}'s tokens; "
                        "new tokens go at the end only")
    for code, allowed in baseline["allowed_reasons"].items():
        lost = set(allowed) - set(current["allowed_reasons"].get(code, []))
        if lost:
            problems.append(f"code {code!r} no longer allows reasons {sorted(lost)}")
    for code, members in baseline["members"].items():
        now = current["members"].get(code, {})
        for name, signature in members.items():
            if name not in now:
                problems.append(f"code {code!r}: details member {name!r} was removed")
            elif now[name] != signature:
                problems.append(f"code {code!r}: details member {name!r} changed; "
                                "a changed meaning is a new code")
        for name in now.keys() - members.keys():
            if now[name].get("presence") != "omittable":
                problems.append(f"code {code!r}: new details member {name!r} must be omittable")
    return problems


def humanized(code: str) -> str:
    text = code.replace("_", " ")
    return text[:1].upper() + text[1:]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--list", action="store_true", help="print every used code")
    mode.add_argument("--seed", action="store_true", help="print missing codes as rows")
    mode.add_argument("--write-baseline", metavar="RELEASE",
                      help="at release: write the catalog and details model as the baseline")
    args = parser.parse_args()
    catalog = catalog_codes()
    model = details_model()
    if args.write_baseline:
        if not re.fullmatch(_RELEASE, args.write_baseline):
            raise SystemExit(f"--write-baseline {args.write_baseline!r}: expected a release X.Y.Z")
        ERROR_BASELINE.write_text(json.dumps(
            baseline_of(catalog, model, args.write_baseline), indent=1, sort_keys=True) + "\n",
            encoding="utf-8")
        return 0
    used = used_codes()
    if args.list:
        for code in sorted(used):
            print(f"{code}\t{used[code]}")
        return 0
    missing = sorted(set(used) - set(catalog))
    if args.seed:
        for code in missing:
            print(f"{code}\t{humanized(code)}\t\t")
        return 0
    problems = [f"error code {code!r} (used in {used[code]}) is missing from "
                f"{CATALOG.relative_to(ROOT)}" for code in missing]
    problems += [f"error code {code!r} (used in {used[code]}) is retired in {catalog[code][2]}"
                 for code in sorted(set(used) & set(catalog)) if catalog[code][2]]
    problems += event_problems(used)
    problems += stderr_code_problems()
    problems += model_problems(catalog, model)
    current = baseline_of(catalog, model, "tree")
    baseline = (json.loads(ERROR_BASELINE.read_text(encoding="utf-8"))
                if ERROR_BASELINE.is_file() else current)
    problems += baseline_problems(baseline, current)
    if problems:
        for problem in problems:
            print(problem, file=sys.stderr)
        return 1
    against = (f"the {baseline['release']} baseline" if baseline is not current
               else "itself (no release baseline yet)")
    print(f"error catalog covers all {len(used)} used codes; checked against {against}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
