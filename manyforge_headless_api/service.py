"""Owner-neutral projections shared by FastAPI routes and tests."""

from __future__ import annotations

from contextvars import copy_context
from copy import deepcopy
from dataclasses import dataclass
from functools import lru_cache
import hashlib
import json
import logging
import math
from threading import Condition, Event, Lock, Thread
import time
from typing import Any, Callable, Final, Iterable, Iterator, Mapping, Sequence

import rfc8785
from starlette.responses import JSONResponse

from manyforge_behavior.json_scalars import nonnegative_int64
from manyforge_behavior.node_environment import build_node_environment
from manyforge_behavior.model_source_capture import SceneMeshPathError, read_scene_mesh
from manyforge_behavior.project_paths import ProjectPathRule
from manyforge_behavior.skill_loader import default_skills_dir, load_skill_catalog

from .assistant_instruments import (
    INDEX_VERSION as ASSISTANT_MODE_INDEX_VERSION,
    MODE_PROJECTION_VERSION as ASSISTANT_MODE_PROJECTION_VERSION,
    AssistantInstruments,
)
from .activity_history import (
    INTERRUPTED_CODE,
    CommandHistory,
    ComponentActionCallers,
    caller,
    component_action_record,
    io_output_record,
    record_activity,
    record_history_export,
    recorded_by_runner,
    runner_reply_outcome,
    scene_change_record,
    typed_members,
    value_text,
    with_caller,
)
from .client import MAX_HTTP_RESPONSE_BYTES
from .execution import ExecutionPort
from .manager import ManagerPort
from .history_query import HistorianCaptureRequest, HistorianQueryRequest, HistorianReadQuery
from .history_time import published_history_detail, published_history_page
from .models import (
    AcknowledgeAlarmRequest,
    AcknowledgeAllAlarmsRequest,
    ActivationPreparationRequest,
    ProgramReferenceValidationRequest,
    CallerAttributionRequest,
    ProgramNodeAttemptBatchRequest,
    ProgramResetOutcomeRequest,
    CommandOutcomeRequest,
    RequestRejectionsRequest,
    FramePoseReadRequest,
    IoSignalReadRequest,
    ManagerApplyRequest,
    ManagerApplyAcknowledgementContext,
    MockIoInputRequest,
    SignalRecordingMarkRequest,
    ManagerDeploymentCandidatePreviewRequest,
    AuthoringMutationContext,
    AuthoringMutationSettlementRequest,
    ProgramModelAttemptRequest,
    ProgramNodeCorrectionPreviewRequest,
    ProgramRunStartRequest,
    ProgramSelectionStopRequest,
    ProgramSelectionStartRequest,
    ProgramSelectionResumeRequest,
    ProgramManualHandoverRequest,
    ProgramHaltDiscardRequest,
    ProgramHaltResumeRequest,
    ProgramScenePreparationRequest,
    ProgramCycleResetRequest,
    CycleRecoveryActionRequest,
    ManualResultStageRequest,
    RuntimeBlackboardWriteRequest,
    FullStopIntentRequest,
    OperationControlRequest,
    OperationIntentRequest,
    ProgramTargetReferenceRequest,
    PickSequencePlanningRequest,
    PlaceSequencePlanningRequest,
    RuntimeScaleControlRequest,
    RuntimeScaleControlSelectorRequest,
    SceneResourcePoseQuery,
    SceneTransactionRequest,
    SkillExpansionRequest,
    StopIntentRequest,
    validate_failure_details_and_origin,
)
from .cell_admission import CellAdmissionError
from .component_model import (
    ComponentModel,
    ComponentState,
    CycleUnknown,
    RunCycleFacts,
    SignalSample,
    group_action_order,
    owner_stall,
    parse_component_model,
    manual_operation_resident,
    run_readiness,
    wait_for_action,
)
from .component_overview import ComponentOverviewFacts
from .identity import RequestAdmission, parse_application_start_id
from .native import HeadlessApiError, HeadlessCorePort, ViewerModelAsset, native_rule
from .activation_preparer import _program_catalog
from .apply_follower import CommittedApplyFollower
from .program_runner_client import ProgramRunnerClientError, ProgramRunnerPort
from .program_cycle import MAXIMUM_ENDED_COMMAND_ROWS, is_typed_error, program_operation_failures
from .command_rows import CommandRowTable
from .error_render import TypedError, error_members, link_error_json, render_error, typed_error
from .program_binding_transport import ProgramBindingTransportError
from .program_binding_projection import (
    validate_applied_program_selection,
    validate_committed_scenario_activation,
    validate_prepared_activation_origin,
)


RUNTIME_SNAPSHOT_VERSION = "manyforge.headless_runtime_snapshot.v3"
PROGRAM_RUN_INDEX_VERSION = "manyforge.program_run_index.v4"
PROGRAM_NODE_PREVIEW_INTENT_VERSION = (
    "manyforge.program_node_correction_preview_intent.v3"
)
PROGRAM_NODE_PREVIEW_VERSION = "manyforge.program_node_correction_preview.v3"
# What the native motion preview evaluates: it plans a trajectory from the
# current observed start state and collision-validates it against the named
# scene revision. It is not IK-only, not a reservation, and execution always
# plans and validates again.
PROGRAM_NODE_PREVIEW_CHECK = "trajectory_planned_and_collision_validated"
_PROGRAM_NODE_PREVIEW_IDENTITY_KEYS = (
    "request_key",
    "program_run_id",
    "program_revision",
    "program_binding_id",
    "node_instance_id",
    "node_attempt_id",
)
# Optional debug-export member carrying the native volatile motion trace.
VOLATILE_MOTION_TRACE_MEMBER = "volatile_motion_trace"
# Exact bytes the member adds to the rendered bundle, before its value.
_VOLATILE_MOTION_TRACE_MEMBER_TEXT = f',"{VOLATILE_MOTION_TRACE_MEMBER}":'
# Fixed slack for the {"available":true,"trace":...} wrapper around the native
# trace object; the final render is checked against the limit regardless.
VOLATILE_MOTION_TRACE_MARGIN_BYTES = 1024
# Native trace object cap (SignalRecorder::kMaximumTraceBytes).
VOLATILE_MOTION_TRACE_MAX_BYTES = 5 * 1024 * 1024
# Below this remaining budget no useful trace fits; skip the native read.
VOLATILE_MOTION_TRACE_MIN_ALLOWANCE_BYTES = 4096
PROGRAM_RUN_STATUS_VERSION = "manyforge.program_run_status.v11"
PROGRAM_RUN_CAPTURE_VERSION = "manyforge.program_run_capture.v3"
SOURCE_MODEL_CONTEXT_VERSION = "manyforge.source_model_context.v1"
ASSISTANT_MODE_CONTEXT_VERSION = "manyforge.assistant_mode_context.v1"
_PROGRAM_RUN_STATES = frozenset(
    {
        "running",
        "intervention_required",
        "halting",
        "halted",
        "stopping",
        "stopped",
        "succeeded",
        "failed",
    }
)
_ACTIVE_PROGRAM_RUN_STATES = frozenset(
    {
        "running",
        "intervention_required",
        "halting",
        "halted",
        "stopping",
    }
)

_HISTORY_SUMMARY_PAGE_VERSION = "manyforge.historian_summary_page.v3"


def _rendered_response_bytes(content: dict[str, Any]) -> int:
    """Byte length of ``content`` exactly as the route's JSONResponse renders it."""
    return len(JSONResponse(content=content).body)


def _trace_unavailable(reason: str) -> dict[str, Any]:
    return {"available": False, "reason": reason}


def _history_page(
    page: dict[str, Any], schema: str, *, after_sequence: int | None = None, limit: int = 32
) -> dict[str, Any]:
    events = page.get("events")
    if (
        page.get("schema_version") != schema
        or not isinstance(events, list)
        or len(events) > limit
        or type(page.get("truncated")) is not bool
    ):
        raise HeadlessApiError(
            "historian_response_invalid",
            "native historian returned an invalid page",
        )
    maximum = 9_007_199_254_740_991
    forward = after_sequence is not None
    previous = after_sequence if forward else maximum + 1
    for stored in events:
        sequence = stored.get("sequence") if isinstance(stored, dict) else None
        if type(sequence) is not int or not (
            previous < sequence <= maximum if forward else 0 < sequence < previous
        ):
            raise HeadlessApiError(
                "historian_response_invalid", "historian page sequence is invalid"
            )
        previous = sequence
    if forward:
        oldest = page.get("oldest_kept_sequence")
        cursor = page.get("next_after_sequence")
        if (
            "oldest_kept_sequence" not in page
            or (oldest is not None and (type(oldest) is not int or not 0 < oldest <= maximum))
            or "gap" not in page
            or page["gap"] != (
                "history_cursor_expired" if after_sequence and oldest and after_sequence < oldest
                else None
            )
            or page.get("next_before_sequence") is not None
            or "next_after_sequence" not in page
            or (page["truncated"] != (cursor is not None))
            or (cursor is not None and (
                type(cursor) is not int or not after_sequence < cursor <= maximum
                or cursor < previous
            ))
        ):
            raise HeadlessApiError(
                "historian_response_invalid", "native historian returned an invalid forward page"
            )
        return page
    # A page that ends at the store's scan bound may be short or empty; its
    # cursor then lies at or below its last event.
    cursor = page.get("next_before_sequence")
    if (
        (page["truncated"] and cursor is None)
        or (not page["truncated"] and cursor is not None)
        or (cursor is not None and type(cursor) is not int)
        or (cursor is not None and events and cursor > events[-1]["sequence"])
    ):
        raise HeadlessApiError(
            "historian_response_invalid", "historian page cursor does not advance"
        )
    return page


_ADMITTED_SPEED_HISTORY_PAGES = 4


def _prepared_motion_admitted_speeds(
    stored: Any, program_run_id: int
) -> list[dict[str, Any]]:
    """Copy one ``operation_prepared`` record's Kernel speed diagnostics.

    Rows are matched to their exact participant target. Anything malformed or
    from another run yields no row rather than a guessed value.
    """

    event = stored.get("event") if isinstance(stored, dict) else None
    payload = event.get("payload") if isinstance(event, dict) else None
    journal = payload.get("journal_payload") if isinstance(payload, dict) else None
    if not isinstance(journal, dict) or journal.get("record_kind") != "operation_prepared":
        return []
    state = journal.get("operation_state")
    intent = journal.get("intent")
    if (
        not isinstance(state, dict)
        or state.get("program_run_id") != program_run_id
        or not isinstance(intent, dict)
    ):
        return []
    def participant_key(value: Any) -> tuple[Any, Any] | None:
        # A participant id is the object {operation_id, ordinal} (contract 1.5).
        if not isinstance(value, dict):
            return None
        return (value.get("operation_id"), value.get("ordinal"))

    participants = {
        participant_key(participant.get("participant_id")): participant
        for participant in state.get("participants") or ()
        if isinstance(participant, dict)
    }
    rows: list[dict[str, Any]] = []
    for diagnostic in intent.get("prepared_motion_diagnostics") or ():
        if not isinstance(diagnostic, dict):
            continue
        participant = participants.get(participant_key(diagnostic.get("participant_id")))
        admitted = diagnostic.get("admitted_tcp_linear_speed_mps")
        if (
            participant is None
            or not _bounded_text(participant.get("controllable_component_id"), maximum_bytes=1024)
            or not _bounded_text(participant.get("command_target_id"), maximum_bytes=1024)
            or type(admitted) not in (int, float)
            or not math.isfinite(admitted)
            or admitted <= 0
        ):
            continue
        rows.append(
            {
                "controllable_component_id": participant["controllable_component_id"],
                "command_target_id": participant["command_target_id"],
                "operation_id": state.get("operation_id"),
                "occurred_at_wall": event.get("occurred_at_wall"),
                "requested_tcp_linear_speed_mps": diagnostic.get(
                    "requested_tcp_linear_speed_mps"
                ),
                "deployment_maximum_tcp_linear_speed_mps": diagnostic.get(
                    "deployment_maximum_tcp_linear_speed_mps"
                ),
                "admitted_tcp_linear_speed_mps": admitted,
            }
        )
    return rows


def _bounded_text(value: object, *, maximum_bytes: int) -> bool:
    return (
        isinstance(value, str)
        and bool(value)
        and len(value.encode("utf-8")) <= maximum_bytes
    )


def _start_identity_text(value: object) -> bool:
    """An ``application_start_id``: exactly 16 lowercase hex characters."""

    try:
        parse_application_start_id(value)  # type: ignore[arg-type]
    except ValueError:
        return False
    return True


_RUN_END_REASONS = frozenset({"completed", "failed", "stopped", "cell_fault"})
_RUN_END_DETAIL_FIELDS = frozenset(
    {"node_instance_id", "error", "stopped_by", "rule_id", "component_id"}
)


def _valid_run_end(value: object) -> bool:
    """`{end_reason, details}`; absent while the run goes on."""

    if value is None:
        return True
    if (
        not isinstance(value, dict)
        or set(value) != {"end_reason", "details"}
        or value["end_reason"] not in _RUN_END_REASONS
        or not isinstance(value["details"], dict)
        or not set(value["details"]) <= _RUN_END_DETAIL_FIELDS
    ):
        return False
    details = value["details"]
    error = details.get("error")
    return (
        details.get("stopped_by") in (None, "operator", "rule")
        and (error is None or is_typed_error(error))
        and all(
            details.get(name) is None or _bounded_text(details[name], maximum_bytes=512)
            for name in ("node_instance_id", "rule_id", "component_id")
        )
    )


def _valid_run_halt(value: object) -> bool:
    """`{kind, source_label}` while the run is halting or halted, else null."""

    return value is None or (
        isinstance(value, dict)
        and set(value) == {"kind", "source_label"}
        and _bounded_text(value["kind"], maximum_bytes=256)
        and (value["source_label"] is None or isinstance(value["source_label"], str))
    )


def _utc_ns(value: object) -> bool:
    try:
        nonnegative_int64(value)
    except ValueError:
        return False
    return True


def _valid_wait_value(value: object) -> bool:
    """Validate a running node's observed wait or outstanding device exchange."""

    if not isinstance(value, dict):
        return False
    if value.get("kind") == "data_exchange":
        return (
            set(value) == {"kind", "component_id", "operation", "observed_at_utc_ns"}
            and _bounded_text(value["component_id"], maximum_bytes=256)
            and _bounded_text(value["operation"], maximum_bytes=256)
            and _utc_ns(value["observed_at_utc_ns"])
        )
    if value.get("kind") not in {"key", "gripper"}:
        return False
    if not set(value) <= {"kind", "key", "value", "component_id", "state", "observed_at_utc_ns"}:
        return False
    shown = value.get("value")
    return (
        all(
            _bounded_text(value[name], maximum_bytes=256)
            for name in ("key", "component_id", "state")
            if name in value
        )
        and (
            shown is None
            or isinstance(shown, (bool, int, float))
            or (isinstance(shown, str) and len(shown.encode("utf-8")) <= 256)
        )
        and ("observed_at_utc_ns" not in value or _utc_ns(value["observed_at_utc_ns"]))
    )


def _valid_running_node_facts(projection: dict[str, Any]) -> bool:
    """The run status's running nodes: since when each runs (at most 64)
    and what each running wait last read (at most 32)."""

    since = projection.get("node_running_since_utc_ns")
    waits = projection.get("node_wait_values")
    return (
        isinstance(since, dict)
        and len(since) <= 64
        and all(
            _bounded_text(instance_id, maximum_bytes=512) and _utc_ns(stamp)
            for instance_id, stamp in since.items()
        )
        and isinstance(waits, dict)
        and len(waits) <= 32
        and all(
            _bounded_text(instance_id, maximum_bytes=512) and _valid_wait_value(value)
            for instance_id, value in waits.items()
        )
    )


_LOOK_AHEAD_STOP_CODES = frozenset(
    {
        "blocking_node",
        "later_motion_depends",
        "parallel_boundary",
        "reaction_scope",
        "window_full",
        "end_of_branch",
    }
)
_NODE_TIMINGS = frozenset(
    {"stop_here", "blocking", "in_flow", "decide_ahead", "confirm_at_blend"}
)
_LOOK_AHEAD_DEPENDS_ON = frozenset({"tool_or_scene", "end_position", "value"})
_BLEND_REASON_CODES = frozenset(
    {
        "look_ahead_stopped",
        "tree_not_there_yet",
        "not_prepared_in_time",
        "joined_path_in_collision",
        "value_changed_too_late",
        "speed_changed_before_commit",
        "joined_path_unavailable",
        "controller_rejected",
        "scene_changed_before_send",
        "collision_monitoring_changed_before_send",
        "send_window_missed",
        "controller_state_unconfirmed",
        "motion_changed_before_send",
        "send_refused",
        "preparation_not_started",
        "goal_moved_before_send",
        "preparation_failed",
    }
)


def _optional_id(value: object) -> bool:
    return value is None or _bounded_text(value, maximum_bytes=512)


def _valid_look_ahead_entry(value: object) -> bool:
    """`{robot: {component_id, command_target_id}, branch, stops_at, reason}`."""

    if not isinstance(value, dict) or set(value) != {"robot", "branch", "stops_at", "reason"}:
        return False
    robot = value["robot"]
    reason = value["reason"]
    timings = reason.get("other_timings") if isinstance(reason, dict) else None
    return (
        isinstance(robot, dict)
        and set(robot) == {"component_id", "command_target_id"}
        and all(_bounded_text(robot[name], maximum_bytes=512) for name in robot)
        and _bounded_text(value["branch"], maximum_bytes=512)
        and _bounded_text(value["stops_at"], maximum_bytes=512)
        and isinstance(reason, dict)
        and set(reason) == {"code", "node_kind", "other_timings", "depends_on"}
        and reason["code"] in _LOOK_AHEAD_STOP_CODES
        and _optional_id(reason["node_kind"])
        and (
            timings is None
            or (
                isinstance(timings, list)
                and len(timings) <= len(_NODE_TIMINGS)
                and all(isinstance(t, str) and t in _NODE_TIMINGS for t in timings)
            )
        )
        and (reason["depends_on"] is None or reason["depends_on"] in _LOOK_AHEAD_DEPENDS_ON)
    )


def _valid_blend_reason(value: object) -> bool:
    """`{code, node_instance_id}` of a blend that will not happen."""

    return (
        isinstance(value, dict)
        and set(value) == {"code", "node_instance_id"}
        and isinstance(value["code"], str)
        and value["code"] in _BLEND_REASON_CODES
        and _optional_id(value["node_instance_id"])
    )


def _valid_error_reason_token(value: object) -> bool:
    """An ErrorReason token (lowercase snake case), as the link writes it."""

    return (
        isinstance(value, str)
        and 0 < len(value) <= 64
        and value.isascii()
        and value.replace("_", "").isalnum()
        and value == value.lower()
    )


def _valid_blend_result(value: object) -> bool:
    """`{joined, reason, prepared, misses, error_reason, error}`: a motion's
    last blend result (OD-652): joined without a reason or a refusal, or not
    joined with one after a miss; `error_reason`: the original typed refusal
    behind the reason, or null; `error`: the joined path's typed refusal
    whole (code, reason, details with the failing check's numbers), or null."""

    if not isinstance(value, dict) or set(value) != {
        "joined", "reason", "prepared", "misses", "error_reason", "error"
    }:
        return False
    misses = value["misses"]
    error_reason = value["error_reason"]
    error = value["error"]
    if error is not None and not (
        isinstance(error, dict) and _valid_error_reason_token(error.get("code"))
    ):
        return False
    if (
        not isinstance(value["joined"], bool)
        or not isinstance(value["prepared"], bool)
        or isinstance(misses, bool)
        or not isinstance(misses, int)
        or not 0 <= misses <= 9_007_199_254_740_991
        or not (error_reason is None or _valid_error_reason_token(error_reason))
    ):
        return False
    if value["joined"]:
        return value["reason"] is None and error_reason is None and error is None
    return misses > 0 and _valid_blend_reason(value["reason"])


def _valid_motion_mark(value: object) -> bool:
    """The preparation and blend indications of one motion."""

    if not isinstance(value, dict) or set(value) != {"prepared", "blend", "last_blend"}:
        return False
    blend = value["blend"]
    last = value["last_blend"]
    return (
        isinstance(value["prepared"], bool)
        and (value["prepared"] or blend is not None or last is not None)
        and (
            blend is None
            or (
                isinstance(blend, dict)
                and set(blend) == {"status", "reason"}
                and (
                    (blend["status"] == "ready" and blend["reason"] is None)
                    or (
                        blend["status"] == "will_stop_exactly"
                        and _valid_blend_reason(blend["reason"])
                    )
                )
            )
        )
        and (last is None or _valid_blend_result(last))
    )


def _valid_look_ahead_facts(projection: dict[str, Any]) -> bool:
    """The run status's look-ahead window and motion marks (display state)."""

    look_ahead = projection.get("look_ahead")
    marks = projection.get("motion_marks")
    return (
        isinstance(look_ahead, list)
        and len(look_ahead) <= 4_096
        and all(_valid_look_ahead_entry(entry) for entry in look_ahead)
        and isinstance(marks, dict)
        and len(marks) <= 100_000
        and all(
            _bounded_text(instance_id, maximum_bytes=512) and _valid_motion_mark(mark)
            for instance_id, mark in marks.items()
        )
    )


def _sha256_identity(value: object) -> bool:
    return (
        isinstance(value, str)
        and len(value) == 71
        and value.startswith("sha256:")
        and all(character in "0123456789abcdef" for character in value[7:])
    )


@lru_cache(maxsize=1)
def _build_skills():
    """One installed build input, never a mutable runtime skill registry."""
    environment = _palette_environment()
    return environment, load_skill_catalog(
        default_skills_dir(), catalog=environment.catalog
    )


@lru_cache(maxsize=1)
def _palette_environment():
    return build_node_environment()


@lru_cache(maxsize=1)
def _assistant_instruments() -> AssistantInstruments:
    """Assistant node and tool descriptors, built once from the loaded catalog."""
    return AssistantInstruments(_palette_environment().catalog)


def _assistant_mode(
    native: dict[str, Any], offers: Any
) -> dict[str, Any]:
    """Join the catalog part: the stable nodes this Deployment can run."""
    instruments = _assistant_instruments()
    offer_set = set(offers)
    return instruments.compose_mode(
        native,
        (
            entry.id
            for entry in instruments.entries()
            if _palette_missing_capability(entry, offer_set) is None
        ),
        offer_set,
    )


@dataclass(frozen=True, slots=True)
class _BuiltAssistantMode:
    """One mode's joined projection (without ``source``) and its digest.

    ``key`` is what the join reads that can change while Headless runs: the
    native mode projection without its source envelope and the offer set that
    chooses the node set. Never mutated once stored.
    """

    key: tuple[str, tuple[str, ...]]
    projection: dict[str, Any]
    source_content_digest: str


def warm_builtin_node_environment() -> None:
    """Build the immutable built-in node environment once, before serving.

    Building it parses and validates the node catalog in pure Python (about
    a CPU-second). Built lazily, it ran right after the first Apply on
    request threads, once per concurrent request (``lru_cache`` doesn't make
    concurrent first callers wait), holding the GIL for seconds while the
    robot controllers were prepared: the alarm-attention publisher and the
    execution-socket clients then missed their deadlines. A build that fails
    here stays uncached, and the requests that need it report it as before.
    """

    try:
        _build_skills()
        _program_catalog()
        _assistant_instruments()
    except (OSError, ValueError) as error:  # unreadable or invalid build inputs
        logging.getLogger(__name__).warning(
            "built-in node environment is unavailable: %s", error
        )


def _palette_missing_capability(entry: Any, offers: set[str]) -> str | None:
    """Evaluate unconditional requirements and each parameter's alternatives."""
    conditional: dict[str, dict[object, list[str]]] = {}
    for requirement in entry.required_capabilities:
        if requirement.when_parameter is None:
            if requirement.capability_id not in offers:
                return requirement.capability_id
        else:
            conditional.setdefault(requirement.when_parameter, {}).setdefault(
                requirement.when_equals, []
            ).append(requirement.capability_id)
    for alternatives in conditional.values():
        if not any(
            all(capability in offers for capability in required)
            for required in alternatives.values()
        ):
            return next(
                capability
                for required in alternatives.values()
                for capability in required
                if capability not in offers
            )
    return None


def _strip_palette_offers(projection: dict[str, Any]) -> Any:
    offers = projection.pop("capability_offers", None)
    availability = projection.get("availability")
    if isinstance(availability, dict):
        for row in availability.get("implementations", []):
            row["reasons"] = []
    return offers


@dataclass(frozen=True, slots=True)
class TrustedAttribution:
    principal_id: str | None = None


def _alarm_caller(
    request: AcknowledgeAlarmRequest | AcknowledgeAllAlarmsRequest,
    attribution: TrustedAttribution,
) -> dict[str, str | None]:
    """The History caller of an alarm acknowledgement: the request being
    served (http when none is bound), its principal and client address."""

    named = caller(
        request_key=request.request_key,
        source_label=request.source_label,
        principal_id=attribution.principal_id,
    ) or {}
    return {
        "transport": named.get("transport", "http"),
        "assurance": named["assurance"],
        "principal_id": named.get("principal_id"),
        "client_address": named.get("client_address"),
        "request_id": named.get("request_id"),
    }


# The refusals of the core's scene-commit cross-field rules (sent nothing).
_SCENE_COMMIT_RULE_REFUSALS: Final = frozenset({"invalid_request", "authoring_not_ready"})

# The end of an accepted empty Apply that a later one replaced before its
# Scene clear began (OD-239).
_EMPTY_APPLY_SUPERSEDED: Final = {"state": "superseded", "remaining": None, "reason": None}


# The normal answers of every applied-selection read while nothing is applied
# or an Apply runs.
_NO_APPLIED_PROGRAM: Final = frozenset({
    "program_applied_selection_not_found", "program_applied_selection_not_active",
})


# The runner's refusals of a scene preparation that precede any effect.
_SCENE_REFUSED_BEFORE_EFFECT: Final = frozenset({
    "authoring_not_ready", "execution_control_ingress_busy", "program_run_applied_selection_stale",
})


class _GroupStopped(Exception):
    """A Stop ended the group action while one of its steps ran."""


def _manager_refused_unread(response: Mapping[str, Any]) -> bool:
    """The Manager's refusal of a scene command it could not read (its
    request-validation refusal of the command itself): it decided no outcome
    of the change, so none reaches its status stream (OD-400)."""

    error = response.get("error")
    return (
        response.get("ok") is False
        and "projection_status" not in response
        and isinstance(error, Mapping)
        and error.get("code") == "invalid_request"
        and error.get("details") == {"command": "invalid"}
    )


class HeadlessService:
    """Select fields from immutable owner snapshots; own no runtime state."""

    def __init__(
        self,
        core: HeadlessCorePort,
        manager: ManagerPort,
        execution: ExecutionPort | None = None,
        program_runner: ProgramRunnerPort | None = None,
        cell_admission: Any | None = None,
        activation_preparer: Any | None = None,
        *,
        application_start_id: str,
        scene_mesh_allowed_roots: Sequence[str] = (),
    ) -> None:
        # The one ``A`` check and the one Headless key minter (minter 5).
        self.admission = RequestAdmission(application_start_id)
        self.core = core
        # One History row per operator command at its answer.
        self.command_history = CommandHistory(core)
        self.component_action_callers = ComponentActionCallers()
        # The code of the last persistent-value reconciliation failure logged.
        self._reconcile_failure_code: str | None = None
        # The last Program scene preparation failure logged, whole.
        self._scene_preparation_failure: dict[str, Any] | None = None
        self.manager = manager
        self.execution = execution
        self.program_runner = program_runner
        # The node-availability refusal codes already logged (one line each).
        self._node_availability_refusals: set[str] = set()
        self.cell_admission = cell_admission
        self.activation_preparer = activation_preparer
        # The allowed folders of API scene-call meshes (MANYFORGE_FS_ROOTS).
        # The project path rule over the allowed folders (OD-335).
        self.project_paths = ProjectPathRule(scene_mesh_allowed_roots)
        # The motion-attention projection the Kernel acknowledged holding
        # (OperatorAlarmAttentionPublisher.kernel_held_attention); None in a
        # composition without the publisher.
        self.kernel_attention_source: Callable[[], dict[str, Any] | None] | None = None
        # Admission bound only: exact node attempts whose advisory native
        # preview is in flight (see program_node_correction_preview).
        self._apply_scene_stop = Event()
        self._execution_status = Condition(Lock())
        self._execution_changes = 0
        self._execution_disconnected = False
        # OD-293: a leaf lock; the Manager status follower bumps the counter
        # on each change it applies to the mirror (and on liveness changes),
        # waking scene commits that wait for their publication and the Apply
        # follower's next read (W2), and counts
        # the ends of its subscription (the Manager gone).
        self._manager_status = Condition(Lock())
        self._manager_status_changes = 0
        self._manager_status_disconnects = 0
        self._apply_scene_completion_lock = Lock()
        self._empty_scene_execution_lock = Lock()
        self._apply_scene_attempted: tuple[int, int, str] | None = None
        self._empty_scene_applies: set[tuple[int, int]] = set()
        self._direct_scene_clears: set[str] = set()
        self._scene_clear: dict[str, Any] | None = None
        self._initial_scene_failure: dict[str, Any] | None = None
        # Accepted Resets that reload the initial Scene, by request key, until
        # their row ends (at most the runner's kept rows; OD-214).
        self._scene_reloading_resets: dict[str, tuple[int, int, str]] = {}
        self.initial_scene_observer: Callable[[], None] | None = None
        # Activation preparation (OD-214): answered at acceptance, its row
        # published beside `scene_clear`; one at a time, the slot held by
        # the preparing thread. The prepared activations of the kept
        # succeeded rows, by captured input digest.
        self.activation_preparations = CommandRowTable()
        self._activation_preparation_slot = Lock()
        self._prepared_activations: dict[str, dict[str, Any]] = {}
        self._prepared_activations_lock = Lock()
        self._node_previews_lock = Lock()
        self._node_previews_in_flight: set[tuple[str, str]] = set()
        # The last joined projection of each assistant mode (OD-93): joined
        # and hashed again only when its inputs change, so an unchanged read
        # is an identity read. A leaf lock around the swap only.
        self._assistant_modes: dict[str, _BuiltAssistantMode] = {}
        self._assistant_modes_lock = Lock()
        # One group action runs at a time; held by its thread.
        self._group_action_lock = Lock()
        # Each Apply Headless forwards is followed to its committed outcome,
        # which wakes the Program runner (see apply_follower).
        self.apply_follower: CommittedApplyFollower | None = (
            None
            if program_runner is None
            else CommittedApplyFollower(
                observe_apply=lambda apply_id, generation: self.manager.observe_apply(
                    apply_id, generation
                ),
                committed_activation=lambda: self.committed_scenario_activation(),
                wake=lambda: self.notify_committed_apply(),
                status_changed=self._manager_status,
                status_changes=lambda: self._manager_status_changes,
            )
        )

    def close(self) -> None:
        """Stop following forwarded Applies; owners are untouched."""

        self._apply_scene_stop.set()
        # The counts of open runs of refusals, while History still takes them.
        self.command_history.close()
        self.execution_status_changed(disconnected=True)
        # Ends scene commits waiting for their publication (OD-293).
        self.manager_status_changed()
        if self.apply_follower is not None:
            self.apply_follower.close()

    def execution_status_changed(self, *, disconnected: bool = False) -> None:
        """Execution pump callback. Only publish a wake and stream health."""
        with self._execution_status:
            self._execution_changes += 1
            self._execution_disconnected = disconnected
            self._execution_status.notify_all()

    def _execution_updates(self) -> Iterator[None]:
        """Arm before each worker read, including the first, outside owner calls."""
        with self._execution_status:
            seen = self._execution_changes
        while not self._apply_scene_stop.is_set():
            yield None
            with self._execution_status:
                # A disconnect wakes one final authoritative read. Identical
                # errors are coalesced by the pump, so never park while down.
                self._execution_status.wait_for(
                    lambda: self._execution_changes != seen or self._execution_disconnected
                )
                if self._execution_changes == seen:
                    break
                seen = self._execution_changes
        raise HeadlessApiError("execution_owner_unavailable", "Execution status stream unavailable")

    def manager_status_changed(self) -> None:
        """The mirror of the Manager's status changed, or whether the Manager
        answers did (follower thread; never blocks beyond the leaf lock)."""

        with self._manager_status:
            self._manager_status_changes += 1
            self._manager_status.notify_all()

    def manager_status_disconnected(self) -> None:
        """The Manager status subscription ended (follower thread; never
        blocks beyond the leaf lock)."""

        with self._manager_status:
            self._manager_status_disconnects += 1
            self._manager_status_changes += 1
            self._manager_status.notify_all()

    def _cell_admission(self) -> Any:
        if self.cell_admission is None:
            raise HeadlessApiError(
                "authoring_not_ready",
                "Kernel cell-admission owner is not configured",
            )
        return self.cell_admission

    @staticmethod
    def _admission_error(error: CellAdmissionError) -> HeadlessApiError:
        return HeadlessApiError(
            error.code, error.message, reason=error.reason, details=error.details,
            producer=error.producer or "headless_api", cause=error.cause,
            external_text=error.external_text,
        )

    def authoring_admission(self) -> dict[str, Any]:
        try:
            return self._cell_admission().get()
        except CellAdmissionError as error:
            raise self._admission_error(error) from error

    def acquire_authoring_mutation(
        self, request: AuthoringMutationContext
    ) -> dict[str, Any]:
        intent = {
            "claim_kind": "authoring_mutation",
            "owner_role": "authoring_owner",
            # An authoring transaction has no owner transaction number.
            "owner_transaction_id": None,
            "request_key": request.request_key,
            "expected_admission_generation": request.expected_admission_generation,
            "scope": {"resources": [], "configurations": []},
            "program_cycle_evidence": None,
            "intervention_evidence": None,
        }
        try:
            return self._cell_admission().acquire(intent)
        except CellAdmissionError as error:
            failure = self._admission_error(error)
            if error.outcome_unknown:
                # The Kernel's answer to this claim request was lost: the
                # caller keeps its exact request and replays it.
                failure.details["outcome_unknown"] = True
            raise failure from error

    def settle_authoring_mutation(
        self, request: AuthoringMutationSettlementRequest
    ) -> dict[str, Any]:
        claim = request.claim
        intent = claim.get("intent") if isinstance(claim, dict) else None
        if (
            not isinstance(intent, dict)
            or intent.get("claim_kind") != "authoring_mutation"
            or intent.get("owner_role") != "authoring_owner"
        ):
            raise HeadlessApiError(
                "authoring_claim_invalid",
                "settlement does not identify an authoring claim",
            )
        release = {
            "owner_role": intent["owner_role"],
            "owner_transaction_id": intent["owner_transaction_id"],
            # The key of the request that causes the release (1.15.2).
            "request_key": request.request_key,
            "acquired_admission_generation": claim.get("acquired_admission_generation"),
            "claim_generation": claim.get("claim_generation"),
            "settlement": {
                "settlement_kind": request.settlement_kind,
                "evidence_digest": request.evidence_digest,
            },
        }
        try:
            return self._cell_admission().release(release)
        except CellAdmissionError as error:
            raise self._admission_error(error) from error

    def _execution(self) -> ExecutionPort:
        if self.execution is None:
            raise HeadlessApiError(
                "execution_owner_unavailable",
                "native execution owner is not configured",
            )
        return self.execution

    def execution_diagnostics(self) -> dict[str, Any]:
        """Return the explicit, cold-path aggregate owner projection."""
        return self._execution().diagnostics()

    def execution_identity(self) -> dict[str, Any]:
        return self._execution().identity()

    def execution_targets(self) -> dict[str, Any]:
        return self._execution().targets()

    def execution_control_state(self) -> dict[str, Any]:
        return self._execution().control_state()

    def execution_observation(self) -> dict[str, Any]:
        return self._execution().observation()

    def execution_read_io_signal(self, request: IoSignalReadRequest) -> dict[str, Any]:
        """One effect-free `query_target(kind=io_signal)` read."""
        return self._execution().query_target(request.target_query())

    def execution_read_frame_pose(self, request: FramePoseReadRequest) -> dict[str, Any]:
        """One effect-free read through the installed target observation owner."""
        return self._execution().query_target(request.target_query())

    def execution_set_mock_io_input(self, request: MockIoInputRequest) -> dict[str, Any]:
        """Set one installed Mock input; the host refuses every other source."""
        named = caller()
        facts = {
            "component_id": request.signal.component_id,
            "signal_id": request.signal.signal_name,
            "value": value_text(request.value),
        }
        try:
            response = self._execution().set_mock_io_input(request)
        except HeadlessApiError as error:
            self.command_history.finished(
                "mock_input_set", "unknown", typed_members(error), facts, named, error
            )
            raise
        ok = response.get("ok") is True
        self.command_history.finished(
            "mock_input_set", "succeeded" if ok else "refused",
            None if ok else response.get("error"), facts, named,
        )
        return response

    def open_execution_observation_session(self) -> Any:
        return self._execution().open_observation_session()

    def execution_submit(
        self,
        request: OperationIntentRequest,
        attribution: TrustedAttribution,
    ) -> dict[str, Any]:
        return self._execution().submit(
            request, trusted_principal_id=attribution.principal_id
        )

    def execution_preview_motion(
        self,
        request: OperationIntentRequest,
        attribution: TrustedAttribution,
    ) -> dict[str, Any]:
        return self._execution().preview_motion(
            request, trusted_principal_id=attribution.principal_id
        )

    def execution_read_manual_handover(
        self,
        request: OperationIntentRequest,
        attribution: TrustedAttribution,
    ) -> dict[str, Any]:
        response = self._execution().read_manual_handover(
            request, trusted_principal_id=attribution.principal_id
        )
        if response.get("ok") is not True:
            return response
        # Captured producer indices are private Runner cleanup input. The
        # browser needs only eligibility and the opaque current precondition,
        # not a potentially 100,000-node list on each control-state change.
        handover = response["handover"]
        return {
            **{key: value for key, value in response.items() if key != "handover"},
            "manual_handover": None if handover is None else handover["context"],
        }

    def execution_preview_capability_command(
        self,
        request: OperationIntentRequest,
        attribution: TrustedAttribution,
    ) -> dict[str, Any]:
        return self._execution().preview_capability_command(
            request, trusted_principal_id=attribution.principal_id
        )

    def execution_read(self, operation_id: int) -> dict[str, Any]:
        return self._execution().read(operation_id)

    def execution_plan_pick(
        self,
        request: PickSequencePlanningRequest,
        attribution: TrustedAttribution,
    ) -> dict[str, Any]:
        return self._execution().plan_pick(
            request, trusted_principal_id=attribution.principal_id
        )

    def execution_plan_place(
        self,
        request: PlaceSequencePlanningRequest,
        attribution: TrustedAttribution,
    ) -> dict[str, Any]:
        return self._execution().plan_place(
            request, trusted_principal_id=attribution.principal_id
        )

    def execution_read_planning_job(self, job_id: str) -> dict[str, Any]:
        return self._execution().read_planning_job(job_id)

    def execution_cancel_planning_job(self, job_id: str) -> dict[str, Any]:
        return self._execution().cancel_planning_job(job_id)

    def execution_release_planning_job(self, job_id: str) -> dict[str, Any]:
        return self._execution().release_planning_job(job_id)

    def execution_reset(
        self,
        request: OperationControlRequest,
        attribution: TrustedAttribution,
    ) -> dict[str, Any]:
        return self._execution().reset(
            request, trusted_principal_id=attribution.principal_id
        )

    def execution_stop(
        self,
        request: StopIntentRequest,
        attribution: TrustedAttribution,
    ) -> dict[str, Any]:
        return self._execution().stop(
            request, trusted_principal_id=attribution.principal_id
        )

    def execution_stop_all(
        self,
        request: FullStopIntentRequest,
        attribution: TrustedAttribution,
    ) -> dict[str, Any]:
        return self._execution().stop_all(
            request, trusted_principal_id=attribution.principal_id
        )

    def execution_halt(
        self,
        request: FullStopIntentRequest,
        attribution: TrustedAttribution,
    ) -> dict[str, Any]:
        return self._execution().halt(
            request, trusted_principal_id=attribution.principal_id
        )

    def execution_recognized_stop(
        self,
        *,
        request_key: str,
        recognized_route: str,
        reason: str,
        source_label: str | None,
        attribution: TrustedAttribution,
    ) -> dict[str, Any]:
        return self._execution().recognized_stop(
            request_key=request_key,
            recognized_route=recognized_route,
            reason=reason,
            source_label=source_label,
            trusted_principal_id=attribution.principal_id,
        )

    # Component model v2 ------------------

    def component_model(self) -> ComponentModel:
        response = self._execution().component_model()
        if response.get("ok") is not True:
            error = response.get("error") if isinstance(response.get("error"), dict) else {}
            if not error.get("code"):
                raise HeadlessApiError(
                    "execution_command_response_invalid", "component model is unavailable"
                )
            raise HeadlessApiError.from_typed({**error, "producer": None})
        return parse_component_model(response)

    def components(self) -> list[ComponentState]:
        return self.component_model().component_states

    def cell_latch(self) -> dict[str, Any]:
        return dict(self.component_model().cell_latch)

    def io_signals(self) -> list[SignalSample]:
        return self.component_model().signal_samples

    def run_readiness(self, cycle: RunCycleFacts | CycleUnknown) -> dict[str, Any]:
        """The one owner of RunReadiness, given the runner's cycle facts.

        The cell admission is not a reason here: the run's own claim decides
        it, and that claim itself closes the admission."""

        model = self.component_model()
        try:
            status: dict[str, Any] | None = self.program_applied_status()
        except HeadlessApiError:
            status = None
        return dict(
            run_readiness(
                model,
                cycle,
                program_status=status,
                manual_operation_in_progress=manual_operation_resident(
                    self.execution_control_state()
                ),
                authoring_allowed=True,
            )
        )

    def _action_refusal(self, response: dict[str, Any]) -> HeadlessApiError:
        error = response.get("error") if isinstance(response.get("error"), dict) else {}
        if not error.get("code"):
            return HeadlessApiError(
                "execution_command_response_invalid", "component action was refused"
            )
        return HeadlessApiError.from_typed({**error, "producer": None})

    def component_action(self, component_id: str, action: str) -> dict[str, Any]:
        """Hand one action to the coordinator; its result is `last_action`."""

        try:
            with self.component_action_callers.asking(component_id, action) as asked:
                response = self._execution().component_action(component_id, action)
                if response.get("ok") is not True:
                    raise self._action_refusal(response)
                asked.started_at_ns = (response.get("accepted") or {}).get("started_at_ns")
        except HeadlessApiError as refusal:
            # Never dispatched, so the host publishes no `last_action` for it.
            record_activity(self.core, with_caller(component_action_record(
                component_id, action, "refused",
                typed_members(refusal),
            )), refusal)
            raise
        return {"action": action}

    def component_recovery_preflight(self, component_id: str) -> dict[str, Any]:
        response = self._execution().component_recovery_preflight(component_id)
        if response.get("ok") is not True:
            raise self._action_refusal(response)
        return response["preflight"]

    def component_recover_enable(self, component_id: str, confirmation: dict[str, Any]) -> dict[str, Any]:
        self._dispatch_recover_enable(component_id, confirmation)
        return {"action": "enable"}

    def _dispatch_recover_enable(self, component_id: str, confirmation: dict[str, Any]) -> int:
        def not_accepted(outcome: str, error: HeadlessApiError) -> HeadlessApiError:
            record_activity(self.core, with_caller(component_action_record(
                component_id, "enable", outcome, typed_members(error),
            )), error)
            return error

        with self.component_action_callers.asking(component_id, "enable") as asked:
            try:
                response = self._execution().component_recover_enable(component_id, confirmation)
            except HeadlessApiError as error:
                raise not_accepted("unknown", error)
            if response.get("ok") is not True:
                raise not_accepted("refused", self._action_refusal(response))
            accepted = response.get("accepted")
            if (not isinstance(accepted, dict) or accepted.get("component_id") != component_id
                    or accepted.get("action") != "enable"
                    or type(accepted.get("started_at_ns")) is not int
                    or accepted["started_at_ns"] < 0):
                raise not_accepted("unknown", HeadlessApiError(
                    "execution_command_response_invalid", "recovery acceptance is malformed"))
            asked.started_at_ns = accepted["started_at_ns"]
        return accepted["started_at_ns"]

    def _group_refused(self, command: str, action: str, component_ids: Sequence[str],
                       error: HeadlessApiError) -> HeadlessApiError:
        """A group action refused before its first step: one refused command."""

        self.command_history.finished(
            command, "refused", typed_members(error),
            {"action": action, "members": len(component_ids)}, caller(), error,
        )
        return error

    def _group_members_not_done(
        self, action: str, component_ids: Iterable[str], *,
        stopped: bool = False, ended_by: str | None = None, cause: Any = None,
    ) -> None:
        """The components a group action ended before: one record each, with
        why (a Stop, or the component whose step ended the group)."""

        for component_id in component_ids:
            error: dict[str, Any] = {"code": INTERRUPTED_CODE} if stopped else {
                "code": "component_group_action_ended",
                "details": {"component_id": ended_by, "action": action},
            }
            if not stopped and isinstance(cause, Mapping) and cause.get("code"):
                error["cause"] = {"producer": "headless_api", **{
                    name: cause[name] for name in ("code", "reason", "producer")
                    if cause.get(name)
                }}
            record_activity(self.core, with_caller(component_action_record(
                component_id, action, "failed" if stopped else "refused", error,
            )))

    def component_recover_enable_group(self, targets: list[dict[str, Any]]) -> dict[str, Any]:
        """Use the native composite for each confirmed member; stop on uncertainty."""
        states = self.component_model().component_states
        order = group_action_order(states, "enable")
        by_id = {target["component_id"]: target for target in targets}
        missing = set(by_id) - set(order)
        if missing:
            component_id = sorted(missing)[0]
            raise self._group_refused("component_recover_enable", "enable", list(by_id), HeadlessApiError(
                "component_not_found", f"component {component_id} is not in the cell",
                details={"component_id": component_id}))
        selected = [component_id for component_id in order if component_id in by_id]
        owner_of = {s["component_id"]: s.get("owner_id") for s in states}
        last_stop_event_id = self._last_stop_event_id()
        logger = logging.getLogger(__name__)

        def run() -> None:
            recovered_owners: set[str] = set()
            index = 0
            try:
                for index, component_id in enumerate(selected):
                    later = selected[index + 1:]
                    if self._apply_scene_stop.is_set():
                        return
                    if self._last_stop_event_id() != last_stop_event_id:
                        self._group_members_not_done("enable", selected[index:], stopped=True)
                        return
                    try:
                        cause = recover_one(component_id, recovered_owners)
                    except _GroupStopped:
                        self._group_members_not_done("enable", later, stopped=True)
                        return
                    if cause is not None:
                        self._group_members_not_done(
                            "enable", later, ended_by=component_id, cause=cause
                        )
                        return
            except HeadlessApiError as error:
                # The execution host can't be read.
                if not self._apply_scene_stop.is_set():
                    self._group_members_not_done(
                        "enable", selected[index:], ended_by=selected[index],
                        cause=typed_members(error),
                    )
            finally:
                self._group_action_lock.release()

        def not_done(component_id: str, outcome: str, error: dict[str, Any]) -> dict[str, Any]:
            record_activity(self.core, with_caller(component_action_record(
                component_id, "enable", outcome, error,
            )))
            return error

        def recover_one(
            component_id: str, recovered_owners: set[str]
        ) -> dict[str, Any] | None:
            """Recover and enable one member to its end: None when it
            succeeded, else the error it ended with, recorded here or by the
            host's finished action."""

            confirmed = by_id[component_id]["recovery_preflight"]
            try:
                current = self.component_recovery_preflight(component_id)
            except HeadlessApiError as error:
                return not_done(component_id, "refused", typed_members(error))
            actual = [{"component_id": row["component_id"],
                       "cause_code": (row["cause"] or {}).get("code"),
                       "vendor_code": (row["cause"] or {}).get("vendor_code"),
                       "stop_code": (row.get("stop") or {}).get("code"),
                       "stop_vendor_code": (row.get("stop") or {}).get("vendor_code"),
                       "eligibility": row["eligibility"]} for row in current["components"]]
            original = confirmed["confirmed"]
            owner_id = owner_of.get(component_id)
            owner_recovered = owner_id in recovered_owners if owner_id else False
            fact_keys = ("cause_code", "vendor_code", "stop_code", "stop_vendor_code")
            cleared_owner = (
                len(original) == 2 and len(actual) == 2 and owner_recovered
                and original[0]["component_id"] == owner_id
                and actual[0] == {"component_id": owner_id, "cause_code": None,
                                  "vendor_code": None, "stop_code": None,
                                  "stop_vendor_code": None, "eligibility": "ready"}
                and original[1]["component_id"] == actual[1]["component_id"]
                and actual[1]["eligibility"] in ("ready", "recover")
                and (all(actual[1][key] == original[1][key] for key in fact_keys)
                     or all(actual[1][key] is None for key in fact_keys))
            )
            if (owner_recovered and not cleared_owner) or (not owner_recovered and actual != original):
                return not_done(component_id, "refused", {
                    "code": "component_recovery_confirmation_changed",
                    "details": {"component_id": component_id, "action": "enable"},
                })
            dispatched = {"snapshot_id": current["snapshot_id"], "confirmed": actual}
            gone = {"code": "component_not_found", "details": {"component_id": component_id}}
            before = next((s for s in self.component_model().component_states
                           if s["component_id"] == component_id), None)
            if before is None:
                return not_done(component_id, "refused", gone)
            previous = before.get("last_action")
            try:
                started = self._dispatch_recover_enable(component_id, dispatched)
            except HeadlessApiError as error:  # recorded at the dispatch
                return typed_members(error)
            if previous is not None and previous.get("started_at_ns") == started:
                return not_done(component_id, "unknown", {"code": "component_action_outcome_unknown"})
            # No limit of its own: the adapters bound the composite;
            # it ends at its `last_action`, a Stop, the component
            # leaving, the owner-stall fault or a failed read.
            updates = self._execution_updates()
            while True:
                try:
                    next(updates)
                    state = next((s for s in self.component_model().component_states
                                  if s["component_id"] == component_id), None)
                    stopped = self._last_stop_event_id() != last_stop_event_id
                except HeadlessApiError as error:
                    if self._apply_scene_stop.is_set():
                        raise
                    return not_done(component_id, "unknown", typed_members(error))
                if stopped:
                    # Its own end is the host's: interrupted by the Stop.
                    raise _GroupStopped
                if state is None:
                    return not_done(component_id, "unknown", gone)
                result = state.get("last_action")
                if result and result.get("started_at_ns") == started and "action" not in state:
                    if result.get("action") != "enable" or result.get("outcome") != "succeeded":
                        return result.get("error") or {"code": "component_action_outcome_unknown"}
                    expected_phases = [
                        (row["component_id"], "recover") for row in actual
                        if row["eligibility"] == "recover"
                    ] + [(component_id, "enable")]
                    phases = result.get("phases")
                    if (not isinstance(phases, list) or
                            [(p.get("component_id"), p.get("action")) for p in phases if isinstance(p, dict)] != expected_phases or
                            any(not isinstance(p, dict) or p.get("outcome") != "succeeded" for p in phases)):
                        logger.warning("component_recovery_phases_invalid", extra={"component_id": component_id})
                        return {"code": "component_action_outcome_unknown"}
                    if (owner_id and actual[0]["component_id"] == owner_id
                            and actual[0]["eligibility"] == "recover"):
                        recovered_owners.add(owner_id)
                    return None
                stalled = owner_stall(state)
                if stalled is not None:  # its alarm says so
                    return dict(stalled)

        if not self._group_action_lock.acquire(blocking=False):
            raise self._group_refused("component_recover_enable", "enable", selected, HeadlessApiError(
                "component_action_in_progress",
                "A group action is still running; wait for it to finish"))
        # The thread records for the request that asked (its caller).
        Thread(target=copy_context().run, args=(run,),
               name="component-recover-enable-group", daemon=True).start()
        return {"action": "enable"}

    def _last_stop_event_id(self) -> Any:
        """The cell's last Stop event id; it changes with every new Stop."""

        control = self.execution_control_state().get("control_state")
        stop = control.get("cell_stop_action") if isinstance(control, dict) else None
        return stop.get("last_event_id") if isinstance(stop, dict) else None

    def component_actions(self, action: str, component_ids: list[str]) -> dict[str, Any]:
        """One action on the named components, one at a time.

        Order: `prepare` runs owners before their members, `disable`,
        `power_off` and `reboot` run members before their owner, anything
        else keeps cell order (`group_action_order`). `enable` first prepares
        a target that isn't prepared (its robot controller first, when that isn't
        prepared either) and recovers a target's robot controller that reports an
        e-stop (the explicit clear), and a robot controller's `recover` then prepares its members
        that aren't prepared, so Enable all after an e-stop or a failed Load
        brings every component up. Each action is
        dispatched after the previous one finished (its `last_action`; the
        component's adapter bounds it, the wait has no limit of its own); one
        whose component reports the owner-stall fault ends `unknown` with
        that code (`wait_for_action`). A
        refusal or failure of one doesn't stop the rest (each result is that
        component's `last_action`), except: a Stop ends the group, and the
        members of an owner whose `prepare` failed are skipped. History keeps
        one record per component the group didn't get to, with why
        (`owner_not_prepared`, `component_action_interrupted_by_stop`).
        A group request while another group runs is refused
        (`component_action_in_progress`).
        """

        states = self.component_model().component_states
        order = group_action_order(states, action)
        unknown = sorted(set(component_ids) - set(order))
        if unknown:
            raise self._group_refused("component_group_action", action, component_ids, HeadlessApiError(
                "component_not_found",
                f"component {unknown[0]} is not in the cell",
                details={"component_id": unknown[0]},
            ))
        selected = [component_id for component_id in order if component_id in component_ids]
        owner_of = {
            state["component_id"]: state["owner_id"] for state in states if "owner_id" in state
        }
        previous = {
            state["component_id"]: state.get("last_action") for state in states
        }
        lifecycle = {state["component_id"]: state.get("lifecycle") for state in states}
        stopped = {state["component_id"] for state in states if state.get("stop") is not None}

        def unprepared(component_id: str) -> bool:
            return lifecycle.get(component_id) in ("not_prepared", "offline")

        steps: list[tuple[str, str]] = []
        for component_id in selected:
            owner = owner_of.get(component_id)
            if action == "enable" and owner is not None and owner in stopped \
                    and (owner, "recover") not in steps:
                # Enable all is the explicit clear of a robot controller's latched
                # e-stop error: its Recover first (refused typed while the
                # e-stop stays, and then its members aren't tried).
                steps.append((owner, "recover"))
            if action == "enable" and unprepared(component_id):
                if owner is not None and unprepared(owner) and (owner, "prepare") not in steps \
                        and (owner, "recover") not in steps:
                    steps.append((owner, "prepare"))
                steps.append((component_id, "prepare"))
            steps.append((component_id, action))
            if action == "recover":
                steps.extend(
                    (member, "prepare") for member in order
                    if owner_of.get(member) == component_id and unprepared(member)
                    and member not in selected
                )
        last_stop_event_id = self._last_stop_event_id()

        def read_states() -> list[ComponentState]:
            return self.component_model().component_states

        def run() -> None:
            try:
                run_group()
            finally:
                self._group_action_lock.release()

        def run_group() -> None:
            failed_owners: set[str] = set()

            def stopped_before(index: int) -> None:
                self._group_members_not_done(action, dict.fromkeys(
                    component_id for component_id, step_action in steps[index:]
                    if step_action == action and component_id in selected
                ), stopped=True)

            for index, (component_id, step_action) in enumerate(steps):
                if self._apply_scene_stop.is_set():
                    return
                if self._last_stop_event_id() != last_stop_event_id:
                    stopped_before(index)
                    return
                # A target whose own prepare failed isn't enabled either.
                if component_id in failed_owners and step_action == action:
                    continue
                if owner_of.get(component_id) in failed_owners:
                    record_activity(self.core, with_caller(component_action_record(
                        component_id, step_action, "refused",
                        {"code": "owner_not_prepared",
                         "details": {"component_id": component_id,
                                     "owner_id": owner_of[component_id],
                                     "action": step_action}},
                    )))
                    continue
                result = None
                try:
                    self.component_action(component_id, step_action)
                except HeadlessApiError:
                    pass  # recorded there
                else:
                    try:
                        result = wait_for_action(
                            read_states,
                            component_id,
                            step_action,  # type: ignore[arg-type]
                            previous[component_id],
                            updates=self._execution_updates(),
                        )
                    except HeadlessApiError as error:
                        if self._apply_scene_stop.is_set():
                            return
                        record_activity(self.core, with_caller(component_action_record(
                            component_id, step_action, "unknown", typed_members(error),
                        )))
                if result is not None:
                    previous[component_id] = result
                if result is not None and result.get("outcome") == "succeeded":
                    continue
                if step_action in ("prepare", "recover"):
                    failed_owners.add(component_id)
                error_code = (result or {}).get("error", {}).get("code")
                if error_code == INTERRUPTED_CODE:
                    stopped_before(index + 1)
                    return

        if not self._group_action_lock.acquire(blocking=False):
            raise self._group_refused("component_group_action", action, selected, HeadlessApiError(
                "component_action_in_progress",
                "A group action is still running; wait for it to finish",
            ))
        # The thread records for the request that asked (its caller).
        Thread(target=copy_context().run, args=(run,),
               name="component-group-action", daemon=True).start()
        return {"action": action}

    def set_io_output(self, signal_id: str, value: bool | float) -> dict[str, Any]:
        started_ns = time.monotonic_ns()
        try:
            response = self._execution().set_io_output(signal_id, value, origin="manual")
        except HeadlessApiError as error:
            self._record_io_output(signal_id, value, started_ns, "unknown", error)
            raise
        if response.get("ok") is not True:
            refusal = self._action_refusal(response)
            self._record_io_output(signal_id, value, started_ns, "refused", refusal)
            raise refusal
        result = dict(response["result"])
        self._record_io_output(
            signal_id, value, started_ns, result["outcome"], result.get("error")
        )
        return result

    def execution_mark_signal_recording(self, request: SignalRecordingMarkRequest) -> dict[str, Any]:
        """One operator mark; the host's reply as it answered, the command's
        answer in History with its caller."""
        named = caller()
        facts = {"reason": request.reason}
        try:
            response = self._execution().mark_signal_recording(request.reason)
        except HeadlessApiError as error:
            self.command_history.finished(
                "signal_recording_mark", "refused", typed_members(error), facts, named, error
            )
            raise
        if response.get("ok") is True:
            self.command_history.finished("signal_recording_mark", "succeeded", None, facts, named)
        else:
            self.command_history.finished(
                "signal_recording_mark", "refused", response.get("error"), facts, named
            )
        return response

    def _record_io_output(
        self,
        signal_id: str,
        value: bool | float,
        started_ns: int,
        outcome: str,
        error: HeadlessApiError | dict[str, Any] | None,
    ) -> None:
        """One manual output write into History, once it is answered."""

        carrier = error if isinstance(error, HeadlessApiError) else None
        if carrier is not None:
            error = typed_members(carrier)
        record_activity(self.core, with_caller(io_output_record(signal_id, outcome, error, {
            "value": value,
            "origin": "manual",
            "duration_ms": (time.monotonic_ns() - started_ns) / 1e6,
        })), carrier)

    def execution_set_runtime_scale_control(
        self,
        request: RuntimeScaleControlRequest,
        attribution: TrustedAttribution,
    ) -> dict[str, Any]:
        return self._execution().set_runtime_scale_control(
            request, trusted_principal_id=attribution.principal_id
        )

    def execution_get_runtime_scale_control(
        self, selector: RuntimeScaleControlSelectorRequest
    ) -> dict[str, Any]:
        return self._execution().get_runtime_scale_control(selector)

    def _runtime_snapshot(self) -> dict[str, Any]:
        snapshot = self.core.runtime_snapshot()
        if snapshot.get("schema_version") != RUNTIME_SNAPSHOT_VERSION:
            raise HeadlessApiError(
                "headless_runtime_projection_invalid",
                "runtime snapshot version is unsupported",
            )
        return snapshot

    def runtime(self) -> dict[str, Any]:
        # Headless-owned condition: available without querying Program Runner.
        return {**self._runtime_snapshot(), **self.initial_scene_status()}

    def component_overview_facts(
        self,
        *,
        program_cycle: dict[str, Any] | None = None,
        cancelled: Callable[[], bool] | None = None,
    ) -> ComponentOverviewFacts:
        """Capture each owner exactly once for one Component Overview reduction."""

        projections: dict[str, dict[str, Any] | None] = {}
        errors: dict[str, dict[str, Any]] = {}

        def capture(name: str, callback) -> None:
            if cancelled is not None and cancelled():
                raise InterruptedError("control owner capture cancelled")
            try:
                value = callback()
                if not isinstance(value, dict):
                    raise HeadlessApiError(
                        f"{name}_projection_invalid",
                        f"{name.replace('_', ' ')} projection is not an object",
                    )
                projections[name] = value
            except HeadlessApiError as error:
                projections[name] = None
                errors[name] = {
                    "code": error.code,
                    "message": str(error),
                }

        capture("runtime", self.runtime)
        capture(
            "alarms",
            lambda: self.alarms(limit=32, ordering="attention_newest"),
        )
        capture("authoring_admission", self.authoring_admission)
        if program_cycle is None:
            capture("program_cycle", self.program_cycle_status)
        else:
            projections["program_cycle"] = program_cycle
        capture("applied_program", self.program_applied)
        no_program = errors.get("applied_program")
        if no_program is not None and no_program["code"] in _NO_APPLIED_PROGRAM:
            # The same selection answers both: not asked twice per refresh.
            projections["applied_program_status"] = None
            errors["applied_program_status"] = dict(no_program)
        else:
            capture("applied_program_status", self.program_applied_status)
        capture("source_model", self.source_model)
        capture("execution_identity", self.execution_identity)
        capture("execution_targets", self.execution_targets)
        capture("execution_control", self.execution_control_state)
        component_model: ComponentModel | None = None
        try:
            component_model = self.component_model()
        except HeadlessApiError as error:
            errors["component_model"] = {"code": error.code, "message": str(error)}
        return ComponentOverviewFacts(
            runtime=projections["runtime"],
            alarms=projections["alarms"],
            authoring_admission=projections["authoring_admission"],
            program_cycle=projections["program_cycle"],
            applied_program=projections["applied_program"],
            source_model=projections["source_model"],
            execution_identity_response=projections["execution_identity"],
            execution_targets_response=projections["execution_targets"],
            execution_control_response=projections["execution_control"],
            component_model=component_model,
            errors=errors,
            applied_program_status=projections["applied_program_status"],
        )

    def scene_resource_poses(
        self,
        request: SceneResourcePoseQuery,
    ) -> dict[str, Any]:
        return self.manager.resolve_scene_resources(request)

    def manager_status(self) -> dict[str, Any]:
        """The Manager's `manyforge.manager_status_projection.v2`, composed by
        the Manager itself (S1.10, M3; its `manager_status` read)."""

        return self.manager.run_start_read("manager_status")

    def manager_graph(self) -> dict[str, Any]:
        """The Manager's `manyforge.manager_graph_projection.v2` (S1.10, M3;
        its `manager_graph` read)."""

        return self.manager.run_start_read("manager_graph")

    def manager_diff(self) -> dict[str, Any]:
        status = self.manager_status()
        runtime = status["status"].get("runtime")
        if not isinstance(runtime, dict):
            raise HeadlessApiError(
                "manager_source_invalid",
                "Manager source has no runtime convergence projection",
            )
        return {
            "schema_version": "manyforge.manager_diff_projection.v2",
            "source": status["source"],
            "converged": runtime.get("converged"),
            "desired_units": runtime.get("desired_units"),
            "observed_units": runtime.get("observed_units"),
        }

    def skills(self) -> dict[str, Any]:
        environment, skills = _build_skills()
        selected = self.core.node_environment_projection()
        if (
            selected.get("schema_version") != "manyforge.node_environment_projection.v4"
            or selected.get("environment_digest") != environment.environment_digest
        ):
            raise HeadlessApiError(
                "skill_environment_unavailable",
                "Installed skills do not match the selected retained environment",
            )
        return {
            "schema_version": "manyforge.skill_catalog.v1",
            "environment_digest": environment.environment_digest,
            "retained_bundle_id": selected["retained_bundle_id"],
            "graph_revision": selected["graph_revision"],
            "source": deepcopy(selected["source"]),
            "skills": skills.artifacts(),
        }

    def expand_skill(self, request: SkillExpansionRequest) -> dict[str, Any]:
        selection = self.skills()
        if request.expected_environment_digest != selection["environment_digest"]:
            raise HeadlessApiError(
                "skill_environment_stale", "Skill expansion selected an old environment"
            )
        try:
            result = _build_skills()[1].expand(
                **request.model_dump(
                    exclude={
                        "schema_version",
                        "expected_environment_digest",
                    }
                )
            )
        except ValueError as error:
            raise HeadlessApiError("skill_expansion_invalid", str(error)) from error
        return {
            **result,
            "environment_digest": selection["environment_digest"],
            "retained_bundle_id": selection["retained_bundle_id"],
        }

    def node_environment(self) -> dict[str, Any]:
        projection = self.core.node_environment_projection()
        source = projection.get("source")
        if projection.get(
            "schema_version"
        ) != "manyforge.node_environment_projection.v4" or not isinstance(source, dict):
            raise HeadlessApiError(
                "node_environment_projection_invalid",
                "native core returned an unsupported node environment projection",
            )
        offers = _strip_palette_offers(projection)
        if (
            not isinstance(offers, list)
            or any(not isinstance(value, str) for value in offers)
            or offers != sorted(set(offers))
        ):
            raise HeadlessApiError(
                "node_environment_projection_invalid",
                "native core returned invalid Deployment capability offers",
            )
        if self.program_runner is None:
            return projection
        try:
            applied = self.program_applied()
            scenario_id = applied.get("scenario_id")
            if not isinstance(scenario_id, str):
                raise HeadlessApiError(
                    "program_applied_selection_invalid",
                    "Applied Program omitted its Scenario identity",
                )
        except HeadlessApiError as error:
            # Catalog authoring is independent of an Applied Program. Never
            # join a Runner offer when the local Applied identity is absent.
            # A non-executable Applied Program is not a Runner source
            # either; authoring stays available and joins no Runner offer.
            if error.code in {
                "program_applied_selection_not_found",
                "program_applied_non_executable",
                "program_not_selected",
            }:
                return projection
            raise
        try:
            # The applied selection's identities only (S1.10): the owner
            # resolves the selection itself (node_availability_join.hpp).
            runner_projection = self.program_runner.node_availability(
                native_rule("node_availability_request", applied)
            )
        except ProgramRunnerClientError as error:
            # The immutable catalog stays authorable without the Runner's
            # answer; the unselected projection is fail-closed. Its reasons
            # name the Runner's typed code: `program_runner_unavailable` when
            # the Runner is unreachable, its refusal otherwise. A refusal is
            # not an expected state: logged once per distinct code.
            if error.code != "program_runner_unavailable":
                self._log_node_availability_refusal(error)
            availability = projection["availability"]
            availability["reason_codes"] = sorted(
                set(availability["reason_codes"]) | {error.code}
            )
            return projection
        # The join is the Manager's run-start check too: one C++
        # implementation (node_availability_join.hpp, S1.10). The palette
        # rows below are this read's own.
        environment = _palette_environment()
        try:
            projected_rows = native_rule(
                "join_node_availability",
                projection,
                runner_projection,
                applied,
                environment.environment_digest,
            )
        except (rfc8785.CanonicalizationError, TypeError, ValueError) as error:
            raise HeadlessApiError(
                "program_runner_response_invalid",
                "Program node availability does not identify the active environment",
            ) from error
        runner_availability = runner_projection["availability"]
        core_availability = projection.get("availability")
        catalog = environment.catalog
        offer_set = set(offers)
        required_nodes = set(runner_availability["required_node_ids"])
        palette_reasons: set[str] = set()
        for row in projected_rows:
            entry = catalog.get(row["node_id"])
            missing = _palette_missing_capability(entry, offer_set)
            reasons = []
            if missing is not None:
                reasons.append({
                    "code": "capability_not_offered",
                    "message": f"No component offers {missing}",
                    "details": {"capability": missing},
                })
            row["reasons"] = reasons
            if reasons:
                row["binding_available"] = False
                row["execution_available"] = False
                row["reason_codes"] = sorted(
                    set(row["reason_codes"]) | {reason["code"] for reason in reasons}
                )
                if row["node_id"] in required_nodes:
                    palette_reasons.update(reason["code"] for reason in reasons)
        projection["availability"] = {
            "binding_context": "applied",
            "execution_available": (
                runner_availability.get("execution_available") and not palette_reasons
            ),
            "implementations": projected_rows,
            "manager_runtime_converged": core_availability.get(
                "manager_runtime_converged"
            ),
            "portable_authoring_available": runner_availability.get(
                "portable_authoring_available"
            ),
            "reason_codes": sorted(
                set(runner_availability.get("reason_codes", [])) | palette_reasons
            ),
        }
        return projection

    def _log_node_availability_refusal(self, error: ProgramRunnerClientError) -> None:
        if error.code in self._node_availability_refusals:
            return
        self._node_availability_refusals.add(error.code)
        logging.getLogger(__name__).warning(
            "Program runner refused node availability for the Applied Program: "
            "%s (reason %s, producer %s)",
            error.code,
            error.reason,
            error.producer,
        )

    def source_model(self) -> dict[str, Any]:
        projection = self.core.source_model_projection()
        source = projection.get("source")
        if projection.get(
            "schema_version"
        ) != "manyforge.source_model_projection.v4" or not isinstance(source, dict):
            raise HeadlessApiError(
                "source_model_projection_invalid",
                "native core returned an unsupported source model projection",
            )
        return projection

    def source_model_context(self) -> dict[str, Any]:
        context = self.core.source_model_context()
        if (
            not isinstance(context, dict)
            or set(context) != {"node_environment", "schema_version", "source_model"}
            or context.get("schema_version") != SOURCE_MODEL_CONTEXT_VERSION
            or not isinstance(context.get("node_environment"), dict)
            or not isinstance(context.get("source_model"), dict)
            or context["node_environment"].get("schema_version")
            != "manyforge.node_environment_projection.v4"
            or context["source_model"].get("schema_version")
            != "manyforge.source_model_projection.v4"
        ):
            raise HeadlessApiError(
                "source_model_context_invalid",
                "native core returned an unsupported source-model context",
            )
        _strip_palette_offers(context["node_environment"])
        return context

    def assistant_mode_context(self, mode_id: str) -> dict[str, Any]:
        context = self.core.assistant_mode_context(mode_id)
        if (
            not isinstance(context, dict)
            or set(context)
            != {
                "assistant_mode",
                "node_environment",
                "schema_version",
                "source_model",
            }
            or context.get("schema_version") != ASSISTANT_MODE_CONTEXT_VERSION
            or not isinstance(context.get("assistant_mode"), dict)
            or not isinstance(context.get("node_environment"), dict)
            or not isinstance(context.get("source_model"), dict)
            or context["assistant_mode"].get("schema_version")
            != ASSISTANT_MODE_PROJECTION_VERSION
            or context["assistant_mode"].get("mode") != mode_id
            or context["node_environment"].get("schema_version")
            != "manyforge.node_environment_projection.v4"
            or context["source_model"].get("schema_version")
            != "manyforge.source_model_projection.v4"
        ):
            raise HeadlessApiError(
                "assistant_mode_context_invalid",
                "native core returned an unsupported assistant-mode context",
            )
        offers = _strip_palette_offers(context["node_environment"])
        context["assistant_mode"] = self._joined_assistant_mode(
            context["assistant_mode"], offers
        )
        return context

    def _joined_assistant_mode(
        self,
        native: dict[str, Any],
        offers: Any,
    ) -> dict[str, Any]:
        """The catalog join of ``native``, built once per change of its inputs.

        Racing rebuilds build the same value; the last one is kept.
        """

        # The key is exactly what the join and its digests read that can
        # change while Headless runs: the native projection without its source
        # envelope (that envelope carries the Manager section digest, which
        # moves with every report and is not part of the digest) and the offer
        # set. The catalog is built once per process.
        source = native["source"]
        key = (
            json.dumps(
                {name: value for name, value in native.items() if name != "source"},
                sort_keys=True,
                separators=(",", ":"),
            ),
            tuple(sorted(set(offers))),
        )
        mode_id = native["mode"]
        with self._assistant_modes_lock:
            built = self._assistant_modes.get(mode_id)
        if built is None or built.key != key:
            projection = _assistant_mode(native, offers)
            built = _BuiltAssistantMode(
                key, projection, projection.pop("source")["source_content_digest"]
            )
            with self._assistant_modes_lock:
                self._assistant_modes[mode_id] = built
        return {
            **built.projection,
            "source": {**source, "source_content_digest": built.source_content_digest},
        }

    def _applied_read(self, kind: str) -> dict[str, Any]:
        """One of the Manager's applied reads with its artifacts put back
        (S1.10): the Manager names the Program and its binding by identity;
        each is read once by that identity from the content-addressed store
        (within its declared artifact bound), and the frame facts are the
        Manager's ``program_frame_facts`` read of the identities they name:
        answered from the Manager's current publication (OD-640), never from
        a capture another publication made."""

        value = self.manager.run_start_read(kind)
        for member, read, identity in (
            ("program", "applied_program", "program_revision"),
            ("program_binding", "applied_binding", "program_binding_id"),
        ):
            if isinstance(value.get(member), str):
                value[member] = self.manager.run_start_read(
                    read, {identity: value[member]}
                )[member]
        facts = value.get("program_frame_facts")
        if isinstance(facts, dict) and set(facts) == {"identities"}:
            value["program_frame_facts"] = self.manager.run_start_read(
                "program_frame_facts", facts["identities"]
            )
        return value

    def site_settings(self) -> dict[str, Any]:
        return self.manager.run_start_read("site_settings")

    def program_applied(self) -> dict[str, Any]:
        # The Manager's own value (S1.10, M3): the one run start checks.
        projection = self._applied_read("applied_selection")
        if not isinstance(projection, dict):
            raise HeadlessApiError(
                "program_applied_selection_invalid",
                "native core returned an invalid Applied Program projection",
            )
        try:
            validate_applied_program_selection(projection)
        except (ProgramBindingTransportError, TypeError, ValueError) as error:
            raise HeadlessApiError(
                "program_applied_selection_invalid",
                "native core returned an unsupported Applied Program selection",
            ) from error
        return projection

    def program_applied_status(self) -> dict[str, Any]:
        """Derived executable/non-executable status of the Applied Program.

        Read on demand from the durable active Apply; for a non-executable
        Program it carries the preserved authored Program and the named
        unresolved references, and never a binding.
        """

        projection = self._applied_read("applied_status")
        if not isinstance(projection, dict):
            raise HeadlessApiError(
                "program_applied_selection_invalid",
                "native core returned an unsupported Applied Program status",
            )
        executable = projection.get("executable")
        try:
            validate_prepared_activation_origin(projection.get("origin"))
        except ProgramBindingTransportError as error:
            raise HeadlessApiError("program_applied_selection_invalid", "native core returned an invalid Applied origin") from error
        expected_fields = {
            "deployment_revision",
            "executable",
            "graph_revision",
            "message",
            "non_executable",
            "program",
            "program_binding_id",
            "program_revision",
            "record_digest",
            "retained_bundle_id",
            "origin",
            "schema_version",
        }
        if (
            set(projection) != expected_fields
            or projection.get("schema_version") != "manyforge.applied_program_status.v2"
            or type(executable) is not bool
            or (projection.get("program_binding_id") is None) is executable
            or (
                projection.get("program_revision") is None
                and (
                    executable
                    or projection.get("non_executable") is not None
                    or projection.get("program") is not None
                )
            )
            or (
                projection.get("program_revision") is not None
                and (
                    (projection.get("non_executable") is None) is not executable
                    or (projection.get("program") is None) is not executable
                )
            )
            or not isinstance(projection.get("deployment_revision"), str)
            or not _sha256_identity(projection["deployment_revision"])
        ):
            raise HeadlessApiError(
                "program_applied_selection_invalid",
                "native core returned an unsupported Applied Program status",
            )
        return projection

    def committed_scenario_activation(self) -> dict[str, Any]:
        """Manager's current committed Scenario activation and its history.

        The Program runner reconciles its persistent-key register against it;
        Draft edits and Applies that never published are never part of it.
        """

        projection = self._applied_read("committed_activation")
        try:
            return validate_committed_scenario_activation(projection)
        except (ProgramBindingTransportError, TypeError, ValueError) as error:
            raise HeadlessApiError(
                "program_activation_invalid",
                "native core returned an unsupported committed Scenario activation",
            ) from error

    def notify_committed_apply(self) -> None:
        """Reconcile values and initialize Scene only for an explicit Apply purpose.

        Repeated status reads do not repeat placement. The preparation waits
        for the authoring admission to open, and a typed Runner
        authoring-readiness or busy refusal is tried again, with no time limit
        (OD-214): the wait ends when it is sent, when another Apply supersedes
        this one, at shutdown, or when a read fails (a lost runner or execution
        host). Other failures remain terminal, and idle Reset with reload
        remains the explicit retry path.
        The attempt latch is memory-only: a replacement Headless instance may
        attempt the current initializing Apply again on its next notification.
        """

        try:
            self._program_runner().reconcile_persistent_values()
        except (HeadlessApiError, ProgramRunnerClientError) as error:
            # An Apply without a Program, or before the first Load, leaves
            # nothing to reconcile: normal states, no line (OD-305).
            if error.code in ("program_not_selected", "program_applied_selection_not_found"):
                self._reconcile_failure_code = None
            # Each status read of a committed Apply wakes this again: one
            # line per run of the same failure.
            elif error.code != self._reconcile_failure_code:
                self._reconcile_failure_code = error.code
                logging.getLogger(__name__).warning(
                    "Program runner did not reconcile persistent values after a "
                    "committed Apply: %s: %s",
                    error.code,
                    error,
                )
        else:
            self._reconcile_failure_code = None
        identity = None
        committed_key: tuple[int, int] | None = None
        dispatched = False
        failure: dict[str, Any] | None = None
        def mark_dispatched() -> None:
            nonlocal dispatched
            dispatched = True
        try:
            committed = self.committed_scenario_activation()
            committed_key = (committed["apply_id"], committed["apply_generation"])
            self._end_unstarted_empty_applies(committed_key)
            if committed["scene_initialization"] != "initialize":
                return
            identity = (committed["apply_id"], committed["apply_generation"],
                        committed["record_digest"])
            applied = self.program_applied_status()
            if (committed["scene_initialization"] == "initialize"
                and applied["program_revision"] is None
                and applied["record_digest"] == identity[2]):
                self._clear_empty_applied(identity)
                return
            if (
                committed["scene_initialization"] != "initialize"
                or applied["program_revision"] is None
                or applied["record_digest"] != committed["record_digest"]
            ):
                # A committed empty Apply whose Applied Program does not
                # match: its clear cannot begin (OD-239).
                self._end_unstarted_empty_applies(committed_key, HeadlessApiError(
                    "program_run_applied_selection_stale",
                    "The Applied Program does not match the committed Apply",
                ))
                return
            with self._apply_scene_completion_lock:
                current = self.committed_scenario_activation()
                if (current["apply_id"], current["apply_generation"],
                    current["record_digest"]) != identity:
                    return
                if self._initial_scene_failure is not None and self._initial_scene_failure["identity"] != identity:
                    self._initial_scene_failure = None
                if self._apply_scene_attempted == identity:
                    return
                self._apply_scene_attempted = identity
            while not self._apply_scene_stop.is_set():
                admission = self.authoring_admission()
                current = self.committed_scenario_activation()
                if (current["apply_id"], current["apply_generation"],
                    current["record_digest"]) != identity:
                    return
                with self._apply_scene_completion_lock:
                    if self._apply_scene_attempted != identity:
                        return
                if self._apply_scene_stop.is_set():
                    return
                if admission.get("authoring_allowed") is not True:
                    # Not sent while the admission is closed: a refusal of it
                    # would only add an ended row to the runner's commands.
                    if self._apply_scene_stop.wait(0.25):
                        return
                    continue
                # Each attempt is its own request with its own Headless key
                # (BS 11.6): the admission generation is re-read each time.
                request = ProgramScenePreparationRequest(
                    request_key=self.admission.mint_key(),
                    source_label="headless_apply_completion",
                    expected_applied_record_digest=identity[2],
                    expected_admission_generation=admission["admission_generation"],
                )
                try:
                    # Runner rechecks selection and admission before effects.
                    self.program_scene_prepare(request, on_dispatch=mark_dispatched)
                    return
                except HeadlessApiError as error:
                    # Only the typed Runner refusals are known to precede
                    # effects: not ready, and busy with another command (OD-144).
                    if (error.code not in {"authoring_not_ready", "execution_control_ingress_busy"}
                        or not isinstance(error.__cause__, ProgramRunnerClientError)):
                        raise
                    dispatched = False  # Runner explicitly refused before effects.
                    if self._apply_scene_stop.wait(0.25):
                        return
        except (HeadlessApiError, ProgramRunnerClientError) as error:
            # OD-239: an accepted empty Apply this failure leaves unstarted ends.
            self._end_unstarted_empty_applies(committed_key, error)
            if identity is not None:
                self._record_initial_scene_failure(identity, error, dispatched=dispatched)
            # Each status read of a committed Apply wakes this again: one
            # line per run of the same failure. History has it where the
            # Apply is known.
            failure = link_error_json(error)
            if identity is None and failure != self._scene_preparation_failure:
                logging.getLogger(__name__).warning(
                    "Program scene preparation after committed Apply failed: %s: %s",
                    error.code,
                    error,
                )
        finally:
            self._scene_preparation_failure = failure

    def _notify_initial_scene(self) -> None:
        if self.initial_scene_observer is not None:
            try:
                self.initial_scene_observer()
            except Exception:
                logging.getLogger(__name__).exception("Initial scene status wake failed")

    def _current_apply_identity(self) -> tuple[int, int, str]:
        committed = self.committed_scenario_activation()
        return (committed["apply_id"], committed["apply_generation"], committed["record_digest"])

    def _record_initial_scene_failure(self, identity: tuple[int, int, str], error: HeadlessApiError | ProgramRunnerClientError, *, dispatched: bool) -> None:
        # Unconfirmed or superseded identity must not modify the condition.
        try:
            with self._apply_scene_completion_lock:
                if self._current_apply_identity() != identity:
                    return
                # After submission, even a typed failure may follow partial Scene effects.
                unknown = dispatched
                # Last confirmed arrival wins. Rare reordered RPC
                # replies can temporarily report an older outcome for this Apply.
                previous = self._initial_scene_failure
                condition = self._initial_scene_failure = {
                    "identity": identity, "state": "unknown" if unknown else "failed",
                    # The typed error as carriers pass it: its cause one level deep.
                    "reason": error_members(typed_error(error)),
                }
            if previous != condition:
                self._record_scene_preparation(condition["state"], condition["reason"], identity)
            self._notify_initial_scene()
        except (HeadlessApiError, ProgramRunnerClientError):
            return

    def _record_scene_preparation(
        self, outcome: str, error: Mapping[str, Any], apply: tuple[Any, ...] | None,
        *, named: dict[str, str] | None = None, carrier: Any = None,
    ) -> None:
        """An Applied Program's scene that was not placed, or a Scene that was
        not cleared: the Apply itself succeeded."""

        self.command_history.finished("scene_preparation", outcome, error, {} if apply is None else {
            "apply_id": apply[0], "apply_generation": apply[1],
        }, named, carrier)

    def _record_scene_clear(
        self, result: Mapping[str, Any], apply: tuple[Any, ...] | None,
        named: dict[str, str] | None = None,
    ) -> None:
        """A Scene clear's end, when objects may be left (`_scene_clear`'s
        shape): its code, with the reason behind it as the cause."""

        if result["state"] not in {"failed", "unknown", "partial"}:
            return
        reason = result["reason"]
        details = reason["details"]
        cause = details.get("cause") or {
            "code": details.get("reason") or "scene_owner_unavailable", "producer": "headless_api",
        }
        self._record_scene_preparation(
            "unknown" if result["state"] == "unknown" else "failed",
            {"code": reason["code"], "cause": {
                name: cause[name] for name in ("code", "reason", "producer", "external_text", "reference")
                if cause.get(name) is not None
            }}, apply, named=named,
        )

    def _clear_initial_scene_failure(self, identity: tuple[int, int, str]) -> None:
        try:
            with self._apply_scene_completion_lock:
                if self._current_apply_identity() == identity and self._initial_scene_failure is not None and self._initial_scene_failure["identity"] == identity:
                    self._initial_scene_failure = None
            self._notify_initial_scene()
        except (HeadlessApiError, ProgramRunnerClientError):
            pass

    def initial_scene_status(self) -> dict[str, Any]:
        # Independent of Runner availability. A new confirmed Apply supersedes the old condition.
        with self._apply_scene_completion_lock:
            if self._initial_scene_failure is None:
                # Nothing held: no read (this runs on every status refresh).
                return {"initial_scene_failure": None}
            try:
                identity = self._current_apply_identity()
            except (HeadlessApiError, ProgramRunnerClientError):
                identity = None
            if identity is not None and self._initial_scene_failure["identity"] != identity:
                self._initial_scene_failure = None
            condition = deepcopy(self._initial_scene_failure)
        if condition is not None:
            apply_id, generation, digest = condition.pop("identity")
            condition.update(apply_id=apply_id, apply_generation=generation, record_digest=digest)
        return {"initial_scene_failure": condition}

    @staticmethod
    def _empty_apply_failed(error: Exception) -> dict[str, Any]:
        """A Scene clear that failed before any effect, in the clear's own shape."""

        return {"state": "failed", "remaining": None,
                "reason": {"code": "scene_clear_failed",
                           "message": str(error) or type(error).__name__,
                           "details": {"reason": getattr(error, "code", "scene_owner_unavailable")}}}

    def _end_empty_apply(self, key: tuple[int, int], result: dict[str, Any]) -> None:
        """Publish the end of an accepted empty Apply whose clear does not run
        (OD-239) and forget it. The caller holds `_empty_scene_execution_lock`
        (so no clear is pending) and `_apply_scene_completion_lock`. A status
        naming a later Apply is kept: the Manager numbers Applies in
        increasing order, and a waiter ends on a later Apply's status too."""

        self._empty_scene_applies.discard(key)
        current = self._scene_clear
        later_id = None if current is None else current.get("apply_id")
        if type(later_id) is int and later_id > key[0]:
            return
        self._scene_clear = {"apply_id": key[0], "apply_generation": key[1], **result}

    def _end_unstarted_empty_applies(
        self, committed: tuple[int, int] | None, error: Exception | None = None
    ) -> None:
        """OD-239: accepted empty Applies older than the committed one end
        `superseded`; with ``error`` (the committed Apply or its Applied
        Program could not be read, or does not match), those up to the
        committed one (all, when it is unknown) end `failed`."""

        def ends(key: tuple[int, int]) -> bool:
            if error is not None:
                return committed is None or key[0] <= committed[0]
            return committed is not None and key[0] < committed[0]

        with self._apply_scene_completion_lock:
            if not any(ends(key) for key in self._empty_scene_applies):
                return  # Nothing to end: never waits for a clear in progress.
        result = _EMPTY_APPLY_SUPERSEDED if error is None else self._empty_apply_failed(error)
        with self._empty_scene_execution_lock, self._apply_scene_completion_lock:
            ended = [key for key in sorted(self._empty_scene_applies) if ends(key)]
            for key in ended:
                self._end_empty_apply(key, result)
        for key in ended:
            self._record_scene_clear(result, key)

    def _clear_empty_applied(self, identity: tuple[int, int, str]) -> None:
        with self._empty_scene_execution_lock:
            result = self._clear_empty_applied_once(identity)
        if result is not None:
            self._record_scene_clear(result, identity)

    def _clear_empty_applied_once(self, identity: tuple[int, int, str]) -> dict[str, Any] | None:
        """The clear's end; None when this Apply has none to run."""

        with self._apply_scene_completion_lock:
            if identity[:2] not in self._empty_scene_applies or self._apply_scene_attempted == identity:
                return None
            try:
                current = self.committed_scenario_activation()
                current_identity = (current["apply_id"], current["apply_generation"],
                                    current["record_digest"])
            except Exception as error:
                result = self._empty_apply_failed(error)
                self._end_empty_apply(identity[:2], result)
                return result
            self._empty_scene_applies.discard(identity[:2])
            if current_identity != identity:
                self._end_empty_apply(identity[:2], _EMPTY_APPLY_SUPERSEDED)
                return None
            self._apply_scene_attempted = identity
            self._scene_clear = {"apply_id": identity[0], "apply_generation": identity[1],
                                 "state": "pending", "remaining": None, "reason": None}

        sent = False
        try:
            admission = self.authoring_admission()
            current = self.committed_scenario_activation()
            if (current["apply_id"], current["apply_generation"], current["record_digest"]) != identity:
                result = {"state": "superseded", "remaining": None, "reason": None}
            else:
                request = ProgramScenePreparationRequest(
                    request_key=self.admission.mint_key(),
                    source_label="headless_apply_completion",
                    expected_applied_record_digest=identity[2],
                    expected_admission_generation=admission["admission_generation"],
                    clear_empty_scene=True,
                )
                runner = self._program_runner()  # no runner: nothing was sent
                sent = True
                disconnects = self._manager_status_disconnects_now()
                response = runner.prepare_applied_scene(request.model_dump(mode="json"))
                self._await_runner_scene_publication(disconnects)
                result = self._scene_clear_result(response, identity[2])
        except Exception as error:
            refused_before_effect = (isinstance(error, ProgramRunnerClientError)
                                     and error.code in _SCENE_REFUSED_BEFORE_EFFECT)
            unknown = sent and not refused_before_effect
            result = {"state": "unknown" if unknown else "failed", "remaining": None,
                      "reason": {"code": "scene_clear_unknown" if unknown else "scene_clear_failed",
                                 "message": str(error) or type(error).__name__,
                                 "details": {"reason": getattr(error, "code", "scene_owner_unavailable")}}}
        with self._apply_scene_completion_lock:
            if (self._scene_clear is not None
                and (self._scene_clear["apply_id"], self._scene_clear["apply_generation"]) == identity[:2]
                and self._scene_clear["state"] == "pending"):
                self._scene_clear.update(result)
        return result

    @staticmethod
    def _scene_clear_result(response: dict[str, Any], expected_digest: str | None) -> dict[str, Any]:
        proof = response.get("prepared_scene")
        if (not isinstance(proof, dict)
            or response.get("schema_version") != "manyforge.program_scene_preparation.v1"
            or response.get("status") != "prepared"
            or response.get("applied_record_digest") != expected_digest
            or response.get("program_revision") is not None
            or proof.get("schema_version") != "manyforge.empty_scene_clear.v1"
            or proof.get("state") not in {"succeeded", "partial", "failed", "unknown", "superseded"}
            or (proof.get("last_observed_remaining") is not None
                and (not isinstance(proof["last_observed_remaining"], list)
                     or not all(isinstance(item, str) and item for item in proof["last_observed_remaining"])))
            or (proof.get("state") == "succeeded" and
                (proof.get("last_observed_remaining") != [] or proof.get("refused") != []))
            or (proof.get("state") == "partial" and
                (not proof.get("last_observed_remaining") or not proof.get("refused")))
            or not isinstance(proof.get("refused", []), list)
            # P1SceneClearRefusal: {resource_id, error: LinkError} (p1_reply.fbs).
            or not all(isinstance(item, dict)
                       and isinstance(item.get("resource_id"), str) and item["resource_id"]
                       and is_typed_error(item.get("error"))
                       for item in proof.get("refused", []))
            or (proof.get("state") in {"failed", "unknown"}
                and not isinstance(proof.get("reason"), str))
            or (proof.get("cause") is not None and not is_typed_error(proof["cause"]))):
            raise ValueError("Program runner returned invalid Scene clear evidence")
        reason = None
        if proof["state"] in {"partial", "failed", "unknown"}:
            # The runner sends no text (C19): the headline is rendered from the
            # catalog, its typed reason and typed cause.
            cause = proof.get("cause")
            code = "scene_clear_" + proof["state"]
            reason = {"code": code,
                      "message": render_error(TypedError(
                          code, reason=proof.get("reason"),
                          cause=None if cause is None else typed_error(cause))),
                      "details": {"reason": proof.get("reason"),
                          "resource_id": proof.get("resource_id"),
                          "refused": proof.get("refused", [])}}
            if cause is not None:
                reason["details"]["cause"] = cause
        return {"state": proof["state"], "remaining": proof["last_observed_remaining"],
                "reason": reason}

    def _clear_current_empty_scene(self, request: ProgramScenePreparationRequest) -> dict[str, Any]:
        key = request.request_key
        with self._empty_scene_execution_lock:
            with self._apply_scene_completion_lock:
                if key in self._direct_scene_clears:
                    raise HeadlessApiError("scene_clear_failed", "This Scene clear request was already attempted")
                self._direct_scene_clears.add(key)
                self._scene_clear = {"request_key": request.request_key, "state": "pending",
                                     "remaining": None, "reason": None}
            sent = False
            try:
                manager = self.manager_status()
                source, status = manager["source"], manager["status"]
                active = status.get("active", {})
                publication = active.get("publication", {})
                if (source.get("available") is not True or source.get("freshness") != "fresh"
                    or status.get("manager_ready") is not True
                    or not isinstance(status.get("runtime"), dict)
                    or status["runtime"].get("converged") is not True
                    or active.get("canonical_empty") is not True
                    or publication.get("publication_generation") != request.expected_publication_generation):
                    raise HeadlessApiError("program_run_applied_selection_stale", "Canonical empty Scene changed before clearing")
                sent = True
                disconnects = self._manager_status_disconnects_now()
                response = self._program_runner().prepare_applied_scene(request.model_dump(mode="json"))
                self._await_runner_scene_publication(disconnects)
                result = self._scene_clear_result(response, None)
            except Exception as error:
                refused_before_effect = (isinstance(error, ProgramRunnerClientError)
                                         and error.code in _SCENE_REFUSED_BEFORE_EFFECT)
                unknown = sent and not refused_before_effect
                result = {"state": "unknown" if unknown else "failed", "remaining": None,
                          "reason": {"code": "scene_clear_unknown" if unknown else "scene_clear_failed",
                                     "message": str(error) or type(error).__name__,
                                     "details": {"reason": getattr(error, "code", "scene_owner_unavailable")}}}
            with self._apply_scene_completion_lock:
                self._scene_clear.update(result)
                answer = {"scene_clear": deepcopy(self._scene_clear)}
        self._record_scene_clear(result, None, caller(
            request_key=request.request_key, source_label=request.source_label,
        ))
        return answer

    def follow_committed_apply(self, apply_id: int, apply_generation: int) -> None:
        """Wake the Program runner for an Apply observed committed through a
        status read, once Manager's published source names it.

        Manager answers Apply status from its journal and publishes its source
        just after, so a reader of the source can briefly still see the Apply
        in progress. The follower waits that out instead of waking
        the runner into a refusal; a repeated identity is followed once.
        """

        if self.apply_follower is not None:
            self.apply_follower.follow(apply_id, apply_generation)

    def program_model_attempt(
        self,
        request: ProgramModelAttemptRequest,
    ) -> dict[str, Any]:
        return self.core.commit_program_model_attempt(request.model_dump(mode="json"))

    def _program_runner(self) -> ProgramRunnerPort:
        if self.program_runner is None:
            raise HeadlessApiError(
                "program_runner_unavailable",
                "independent Program runner is not configured",
            )
        return self.program_runner

    def program_diagnostic_health(self) -> dict[str, Any]:
        try:
            return self._program_runner().diagnostic_health()
        except ProgramRunnerClientError as error:
            raise self._runner_error(error) from error

    @staticmethod
    def _runner_error(error: ProgramRunnerClientError) -> HeadlessApiError:
        return HeadlessApiError(
            error.code,
            error.message,
            reason=error.reason,
            details=error.details,
            producer=error.producer,
            cause=error.cause,
            external_text=error.external_text,
            reference=error.reference,
        )

    @staticmethod
    def _validate_program_run_snapshot(
        projection: dict[str, Any],
        *,
        expected_program_run_id: int | None = None,
        node_policy_digest: str | None = None,
    ) -> dict[str, Any]:
        """``node_policy_digest``: the digest of these exact node policies,
        computed by an earlier validation of an identical value (the run's
        capture does not change while it runs); else it is computed here."""

        expected_fields = {
            "active_operation_count",
            "capture",
            # The node's or the owner's failure, its typed error whole.
            "error",
            # The Halt that froze the run (null unless halting or halted).
            "halt",
            # Display state only: the look-ahead window and motion marks.
            "look_ahead",
            "motion_marks",
            # Memory only: since when each running node runs, what each
            # running wait last read.
            "node_running_since_utc_ns",
            "node_status_revision",
            "node_statuses",
            "node_io_write_details",
            "node_wait_values",
            "origin",
            "owner_id",
            "reason_code",
            "run_revision",
            "schema_version",
            "state",
            "tree_status",
            # The run's Program values revision (OD-470 (ao), W13).
            "values_revision",
        }
        capture_fields = {
            "applied_record_digest",
            "graph_revision",
            "node_environment_digest",
            "node_policies",
            "node_policy_digest",
            "owner_identities",
            "program_binding_id",
            "program_revision",
            "program_run_id",
            "retained_bundle_id",
            "source_document_digest",
            "scenario_id",
            "schema_version",
        }
        capture = projection.get("capture")
        owner_id = projection.get("owner_id")
        state = projection.get("state")
        active_count = projection.get("active_operation_count")
        reason = projection.get("reason_code")
        node_statuses = projection.get("node_statuses")
        node_io_write_details = projection.get("node_io_write_details")
        owner_identities = (
            capture.get("owner_identities") if isinstance(capture, dict) else None
        )
        node_policies = (
            capture.get("node_policies") if isinstance(capture, dict) else None
        )
        try:
            calculated_policy_digest = (
                node_policy_digest
                if node_policy_digest is not None
                else "sha256:" + hashlib.sha256(rfc8785.dumps(node_policies)).hexdigest()
                if isinstance(node_policies, list)
                else None
            )
        except (rfc8785.CanonicalizationError, TypeError, ValueError):
            calculated_policy_digest = None
        if (
            # `operation_failures` is always present (empty when none);
            # `run_end` (ProgramRunEnd) once the run has ended.
            set(projection) - {"run_end"} != expected_fields | {"operation_failures"}
            or not _valid_run_end(projection.get("run_end"))
            or not _valid_run_halt(projection["halt"])
            or not _valid_running_node_facts(projection)
            or not _valid_look_ahead_facts(projection)
            or projection.get("schema_version") != PROGRAM_RUN_STATUS_VERSION
            or not _bounded_text(owner_id, maximum_bytes=512)
            or type(projection.get("run_revision")) is not int
            or not 1 <= projection["run_revision"] <= 9_007_199_254_740_991
            or not isinstance(state, str)
            or state not in _PROGRAM_RUN_STATES
            or not isinstance(projection.get("tree_status"), str)
            or projection.get("tree_status")
            not in {"invalid", "running", "success", "failure"}
            or type(projection.get("node_status_revision")) is not int
            or not 1 <= projection["node_status_revision"] <= 9_007_199_254_740_991
            or type(projection.get("values_revision")) is not int
            or not 0 <= projection["values_revision"] <= 9_007_199_254_740_991
            or not isinstance(node_statuses, dict)
            or len(node_statuses) > 100_000
            or any(
                not _bounded_text(instance_id, maximum_bytes=512)
                or not isinstance(status, str)
                or status
                not in {"idle", "running", "stopping", "held", "success", "failure", "interrupted", "suspended"}
                for instance_id, status in node_statuses.items()
            )
            or not isinstance(node_io_write_details, dict)
            or len(node_io_write_details) > len(node_statuses)
            or any(
                node_statuses.get(instance_id) != "success"
                or details not in (
                    ["superseded"], ["effect_not_observed"], ["superseded", "effect_not_observed"]
                )
                for instance_id, details in node_io_write_details.items()
            )
            or (
                active_count is not None
                and (type(active_count) is not int or not 0 <= active_count <= 4_096)
            )
            or (reason is not None and not _bounded_text(reason, maximum_bytes=256))
            or (reason is not None and projection["error"] is not None)
            or (projection["error"] is not None and not is_typed_error(projection["error"]))
            or not isinstance(capture, dict)
            or set(capture) != capture_fields
            or capture.get("schema_version") != PROGRAM_RUN_CAPTURE_VERSION
            or type(capture.get("program_run_id")) is not int
            or not 1 <= capture["program_run_id"] <= 9_007_199_254_740_991
            or not _bounded_text(capture.get("scenario_id"), maximum_bytes=128)
            or any(
                not _sha256_identity(capture.get(field_name))
                for field_name in (
                    "applied_record_digest",
                    "source_document_digest",
                    "program_revision",
                    "program_binding_id",
                    "retained_bundle_id",
                    "graph_revision",
                    "node_environment_digest",
                    "node_policy_digest",
                )
            )
            or not isinstance(node_policies, list)
            or len(node_policies) > 100_000
            or calculated_policy_digest != capture.get("node_policy_digest")
            or not isinstance(owner_identities, list)
            or not 1 <= len(owner_identities) <= 4_096
        ):
            raise HeadlessApiError(
                "program_runner_response_invalid",
                "Program runner returned an invalid run status",
            )
        try:
            validate_failure_details_and_origin(None, projection["origin"])
            if state == "succeeded" and projection["origin"] is not None:
                raise ValueError("a succeeded run carries no failure origin")
            program_operation_failures(projection)
        except ValueError as exc:
            raise HeadlessApiError(
                "program_runner_response_invalid",
                "Program runner returned invalid run failure details or origin",
            ) from exc
        # Each captured owner is ``{role, application_start_id}`` (contract
        # 1.16.4 rule 3); nothing here compares the start identity.
        roles: list[str] = []
        for identity in owner_identities:
            if (
                not isinstance(identity, dict)
                or set(identity) != {"application_start_id", "role"}
                or not _bounded_text(identity.get("role"), maximum_bytes=128)
                or not _start_identity_text(identity.get("application_start_id"))
            ):
                raise HeadlessApiError(
                    "program_runner_response_invalid",
                    "Program runner returned an invalid owner identity",
                )
            roles.append(identity["role"])
        if roles != sorted(set(roles)) or "program_runner" not in roles:
            raise HeadlessApiError(
                "program_runner_response_invalid",
                "Program-run status and captured owner identities disagree",
            )
        if (
            expected_program_run_id is not None
            and capture["program_run_id"] != expected_program_run_id
        ):
            raise HeadlessApiError(
                "program_runner_response_invalid",
                "Program runner returned a divergent run identity",
            )
        return projection

    def program_runs(self, *, active_only: bool, limit: int) -> dict[str, Any]:
        if type(active_only) is not bool or type(limit) is not int:
            raise HeadlessApiError(
                "program_run_index_request_invalid",
                "Program-run index filter is invalid",
            )
        if not 1 <= limit <= 4_096:
            raise HeadlessApiError(
                "program_run_index_request_invalid",
                "Program-run index limit is outside its bound",
            )
        try:
            projection = self._program_runner().runs(
                active_only=active_only,
                limit=limit,
            )
        except ProgramRunnerClientError as error:
            raise self._runner_error(error) from error
        runs = projection.get("runs")
        owner_id = projection.get("owner_id")
        if (
            set(projection)
            != {
                "active_only",
                "application_start_id",
                "owner_id",
                "runs",
                "schema_version",
                "truncated",
            }
            or projection.get("schema_version") != PROGRAM_RUN_INDEX_VERSION
            or projection.get("active_only") is not active_only
            or not _bounded_text(owner_id, maximum_bytes=512)
            or not _start_identity_text(projection.get("application_start_id"))
            or not isinstance(runs, list)
            or len(runs) > limit
            or type(projection.get("truncated")) is not bool
        ):
            raise HeadlessApiError(
                "program_runner_response_invalid",
                "Program runner returned an invalid run index",
            )
        program_run_ids: list[int] = []
        for row in runs:
            if not isinstance(row, dict):
                raise HeadlessApiError(
                    "program_runner_response_invalid",
                    "Program runner returned an invalid run index member",
                )
            self._validate_program_run_snapshot(row)
            program_run_ids.append(row["capture"]["program_run_id"])
            if row["owner_id"] != owner_id or (
                active_only and row["state"] not in _ACTIVE_PROGRAM_RUN_STATES
            ):
                raise HeadlessApiError(
                    "program_runner_response_invalid",
                    "Program-run index and member identities disagree",
                )
        if program_run_ids != sorted(set(program_run_ids)):
            raise HeadlessApiError(
                "program_runner_response_invalid",
                "Program-run index must be strictly identity-sorted and unique",
            )
        return projection

    def program_run_start(
        self,
        request: ProgramRunStartRequest,
    ) -> dict[str, Any]:
        # The Manager, the run owner (OD-416), checks the applied selection,
        # the engine's node availability and their join before it relays
        # the run start (S1.10); a refusal comes back with its code. The
        # runner answers at acceptance (OD-214): the run it starts is read
        # from the cycle status (`run`, `program_run_id`), and the command's
        # end from its row (`runner_commands`).
        return self._runner_command(
            lambda runner: runner.start_run(request.model_dump(mode="json"))
        )

    def program_scene_prepare(
        self, request: ProgramScenePreparationRequest, *, on_dispatch: Callable[[], None] | None = None
    ) -> dict[str, Any]:
        if request.clear_empty_scene and request.expected_applied_record_digest is None:
            return self._clear_current_empty_scene(request)
        if on_dispatch is not None:
            return self._prepare_applied_scene(request, on_dispatch)
        try:
            return self._prepare_applied_scene(request, None)
        except HeadlessApiError as error:
            # Asked for by a caller; the placement after an Apply is recorded
            # where it ends (`_record_initial_scene_failure`).
            self._record_scene_preparation(
                "refused" if error.code in _SCENE_REFUSED_BEFORE_EFFECT else "failed",
                typed_members(error), None, carrier=error,
                named=caller(request_key=request.request_key, source_label=request.source_label),
            )
            raise

    def _prepare_applied_scene(
        self, request: ProgramScenePreparationRequest, on_dispatch: Callable[[], None] | None
    ) -> dict[str, Any]:
        applied = self.program_applied()
        source = applied.get("source")
        if (
            not isinstance(source, dict)
            or source.get("record_digest") != request.expected_applied_record_digest
        ):
            raise HeadlessApiError(
                "program_run_applied_selection_stale",
                "Applied Program changed before scene preparation",
            )
        try:
            preparation_identity = self._current_apply_identity()
        except (HeadlessApiError, ProgramRunnerClientError):
            preparation_identity = None
        disconnects = self._manager_status_disconnects_now()
        try:
            runner = self._program_runner()
            body = request.model_dump(mode="json")
            if on_dispatch is not None:
                on_dispatch()
            result = runner.prepare_applied_scene(body)
        except ProgramRunnerClientError as error:
            raise self._runner_error(error) from error
        proof = result.get("prepared_scene")
        generation = result.get("admission_generation")
        if (
            set(result)
            != {
                "admission_generation",
                "applied_record_digest",
                "prepared_scene",
                "program_revision",
                "schema_version",
                "status",
            }
            or result.get("schema_version") != "manyforge.program_scene_preparation.v1"
            or result.get("status") != "prepared"
            or result.get("applied_record_digest")
            != request.expected_applied_record_digest
            or result.get("program_revision") != applied.get("program_revision")
            or type(generation) is not int
            or not 1 <= generation <= 9_007_199_254_740_991
            or not isinstance(proof, dict)
            or proof.get("schema_version") != "manyforge.prepared_program_scene.v1"
        ):
            raise HeadlessApiError(
                "program_runner_response_invalid",
                "Program runner returned an invalid scene-preparation result",
            )
        self._await_runner_scene_publication(disconnects)
        if (preparation_identity is not None
            and preparation_identity[2] == request.expected_applied_record_digest):
            self._clear_initial_scene_failure(preparation_identity)
        return result

    def program_run_read(self, program_run_id: int) -> dict[str, Any]:
        try:
            projection = self._program_runner().read_run(program_run_id)
        except ProgramRunnerClientError as error:
            raise self._runner_error(error) from error
        return self._validate_program_run_snapshot(
            projection,
            expected_program_run_id=program_run_id,
        )

    def program_run_motion_stop(
        self,
        request: ProgramSelectionStopRequest,
        attribution: TrustedAttribution,
    ) -> dict[str, Any]:
        """Stop (level 1): the selection Stop goes straight to the Kernel.

        Headless never calls the Program runner for a Stop (contract 1.8);
        the runner learns the fence from the event stream.
        """

        return self._execution().stop_program_selection(
            request, trusted_principal_id=attribution.principal_id
        )

    def program_run_motion_resume(
        self,
        program_run_id: int,
        request: ProgramSelectionResumeRequest,
    ) -> dict[str, Any]:
        return self._runner_command(
            lambda runner: runner.resume_motion(
                program_run_id, request.model_dump(mode="json")
            )
        )

    def program_run_motion_start(
        self,
        program_run_id: int,
        request: ProgramSelectionStartRequest,
    ) -> dict[str, Any]:
        return self._runner_command(
            lambda runner: runner.start_motion(
                program_run_id, request.model_dump(mode="json")
            )
        )

    def program_run_manual_handover(
        self,
        program_run_id: int,
        request: ProgramManualHandoverRequest,
    ) -> dict[str, Any]:
        return self._runner_command(
            lambda runner: runner.prepare_manual_handover(
                program_run_id, request.model_dump(mode="json")
            )
        )

    def program_run_resume_halt(
        self,
        program_run_id: int,
        request: ProgramHaltResumeRequest,
    ) -> dict[str, Any]:
        return self._runner_command(
            lambda runner: runner.resume_halt(
                program_run_id, request.model_dump(mode="json")
            )
        )

    def program_run_discard_halt(
        self,
        program_run_id: int,
        request: ProgramHaltDiscardRequest,
    ) -> dict[str, Any]:
        """Adapt the retained REST shape to one owner-managed Reset command."""

        if request.program_run_id != program_run_id:
            raise HeadlessApiError(
                "program_run_path_invalid",
                "Program-run identity in path and body must match",
            )
        reset = ProgramCycleResetRequest.model_validate(
            {
                "request_key": request.request_key,
                "source_label": request.source_label,
                "program_run_id": program_run_id,
                "expected_cycle_generation": request.expected_cycle_generation,
                "expected_claim_generation": request.expected_claim_generation,
                "terminal_reference": None,
                "settlement_evidence_digest": None,
            }
        )
        return self.program_cycle_reset(reset)

    def program_cycle_status(
        self, *, include_scene_clear: bool = False, before_command: bool = False
    ) -> dict[str, Any]:
        """The runner's cycle status; with ``include_scene_clear``, Headless's
        own statuses beside it: `scene_clear` and `activation_preparation`
        (OD-214), which a runner read failure carries in its details.
        ``before_command``: the read before a command is forwarded waits for
        the runner's answer (OD-214)."""

        try:
            result = self._program_runner().cycle_status(
                before_command=before_command
            )
            if include_scene_clear:
                with self._apply_scene_completion_lock:
                    result["scene_clear"] = deepcopy(self._scene_clear)
                result["activation_preparation"] = self.activation_preparations.snapshot()
            return result
        except ProgramRunnerClientError as error:
            if include_scene_clear:
                with self._apply_scene_completion_lock:
                    clear = deepcopy(self._scene_clear)
                own = {"activation_preparation": self.activation_preparations.snapshot()}
                if clear is not None:
                    own["scene_clear"] = clear
                raise HeadlessApiError(error.code, str(error),
                                       details={**error.details, **own},
                                       producer=error.producer) from error
            raise self._runner_error(error) from error

    def program_cycle_reset(self, request: ProgramCycleResetRequest) -> dict[str, Any]:
        """Forward one Reset; Program Runner owns every lifecycle phase.

        The runner answers at acceptance (OD-214). A Reset that reloads the
        initial Scene clears the initial-scene failure of the Apply current
        when it was sent once its row ends ``succeeded``: at once when the
        reply already carries that end, else when the followed cycle status
        shows it (:meth:`observe_runner_commands`).
        """

        identity = None
        if request.reload_initial_scene:
            try:
                identity = self._current_apply_identity()
            except (HeadlessApiError, ProgramRunnerClientError):
                pass
        reply = self._runner_command(
            lambda runner: runner.reset_cycle(request.model_dump(mode="json"))
        )
        if identity is not None:
            row = reply["command"]
            if row["end"] is None:
                with self._apply_scene_completion_lock:
                    self._scene_reloading_resets[row["request_key"]] = identity
                    while len(self._scene_reloading_resets) > MAXIMUM_ENDED_COMMAND_ROWS:
                        del self._scene_reloading_resets[next(iter(self._scene_reloading_resets))]
            elif row["end"]["outcome"] == "succeeded":
                self._clear_initial_scene_failure(identity)
        return reply

    def observe_runner_commands(self, runner_commands: dict[str, Any]) -> None:
        """Act on the runner command rows of one accepted cycle status.

        Called by the one Program reader (control state) for every cycle it
        accepts: a followed Reset that reloads the initial Scene and ended
        ``succeeded`` clears that Apply's initial-scene failure.
        """

        with self._apply_scene_completion_lock:
            if not self._scene_reloading_resets:
                return
            ended = []
            for row in runner_commands["ended"]:
                identity = self._scene_reloading_resets.pop(row["request_key"], None)
                if identity is not None:
                    ended.append((row["end"]["outcome"], identity))
        for outcome, identity in ended:
            if outcome == "succeeded":
                self._clear_initial_scene_failure(identity)

    def _runner_command(
        self, send: Callable[[ProgramRunnerPort], dict[str, Any]]
    ) -> dict[str, Any]:
        """Send one runner command; its ``program_command_reply.v1`` at acceptance."""

        try:
            return send(self._program_runner())
        except ProgramRunnerClientError as error:
            raise self._runner_error(error) from error

    def program_runtime_controls(self, program_run_id: int) -> dict[str, Any]:
        try:
            return self._program_runner().runtime_controls(program_run_id)
        except ProgramRunnerClientError as error:
            raise self._runner_error(error) from error

    def program_runtime_blackboard_values(self, program_run_id: int) -> dict[str, Any]:
        try:
            return self._program_runner().runtime_blackboard_values(program_run_id)
        except ProgramRunnerClientError as error:
            raise self._runner_error(error) from error

    def program_node_correction_preview(
        self,
        program_run_id: int,
        request: ProgramNodeCorrectionPreviewRequest,
        attribution: TrustedAttribution,
    ) -> dict[str, Any]:
        """Preview one held motion node with proposed inputs; no effect.

        The Program runner builds the request with the node's own execution
        builder; the native owner previews it through the same path as a
        manual move. The result is advisory: it grants no dispatch, Retry,
        Reset or Apply authority.

        Native preview planning is synchronous and uncancellable. At most one
        preview per exact (Program run, node attempt) is in flight; a
        concurrent duplicate is refused before any owner read, never queued.
        """

        attempt = (program_run_id, request.node_attempt_id)
        with self._node_previews_lock:
            if attempt in self._node_previews_in_flight:
                raise HeadlessApiError(
                    "program_node_preview_busy",
                    "A correction preview for this node attempt is already "
                    "running; retry after it completes",
                )
            self._node_previews_in_flight.add(attempt)
        try:
            return self._preview_node_correction(program_run_id, request, attribution)
        finally:
            with self._node_previews_lock:
                self._node_previews_in_flight.discard(attempt)

    def _preview_node_correction(
        self,
        program_run_id: int,
        request: ProgramNodeCorrectionPreviewRequest,
        attribution: TrustedAttribution,
    ) -> dict[str, Any]:
        try:
            built = self._program_runner().preview_node_correction(
                program_run_id, request.model_dump(mode="json")
            )
        except ProgramRunnerClientError as error:
            raise self._runner_error(error) from error
        expected_keys = {
            "schema_version",
            *_PROGRAM_NODE_PREVIEW_IDENTITY_KEYS,
            "run_revision",
            "retained_bundle_id",
            "graph_revision",
            "node_id",
            "proposed_paths",
            "parameters_digest",
            "target",
            "unavailable_reason",
            "operation",
        }
        operation = built.get("operation")
        unavailable = built.get("unavailable_reason")
        if (
            set(built) != expected_keys
            or built.get("schema_version") != PROGRAM_NODE_PREVIEW_INTENT_VERSION
            or any(
                built.get(key) != getattr(request, key)
                for key in _PROGRAM_NODE_PREVIEW_IDENTITY_KEYS
            )
            or built.get("proposed_paths")
            != [proposal.path for proposal in request.proposed_inputs]
            or (operation is None) == (unavailable is None)
            or (
                unavailable is not None
                and (
                    not isinstance(unavailable, dict)
                    or set(unavailable) != {"error"}
                    or not is_typed_error(unavailable["error"])
                )
            )
        ):
            raise HeadlessApiError(
                "program_runner_response_invalid",
                "Program runner returned an invalid node-correction preview",
            )
        target = built.get("target")
        if target is not None:
            try:
                ProgramTargetReferenceRequest.model_validate(target)
            except ValueError as error:
                raise HeadlessApiError(
                    "program_runner_response_invalid",
                    "Program runner returned an invalid preview target",
                ) from error
        result = {
            **{key: value for key, value in built.items() if key != "operation"},
            "schema_version": PROGRAM_NODE_PREVIEW_VERSION,
            "preview_check": None,
            "preview": None,
        }
        if operation is None:
            return result
        target = built.get("target")
        try:
            intent = OperationIntentRequest.model_validate(operation)
        except ValueError as error:
            raise HeadlessApiError(
                "program_runner_response_invalid",
                "Program runner returned an invalid preview intent",
            ) from error
        participant = intent.participants[0] if len(intent.participants) == 1 else None
        if (
            participant is None
            or not isinstance(target, dict)
            or intent.request_context.request_key != request.request_key
            or intent.program_run_id != program_run_id
            or intent.program_revision != request.program_revision
            or intent.program_binding_id != request.program_binding_id
            or intent.expected_retained_bundle_id != built["retained_bundle_id"]
            or intent.expected_graph_revision != built["graph_revision"]
            or intent.manual_handover is not None
            or participant.action_span is not None
            or participant.payload.kind != "motion"
            or participant.target.component_id != target.get("component_id")
            or participant.target.command_target_id != target.get("command_target_id")
            or participant.required_capability_id != "execution.trajectory.execute"
        ):
            raise HeadlessApiError(
                "program_runner_response_invalid",
                "Program runner preview intent differs from the named node",
            )
        result["preview_check"] = PROGRAM_NODE_PREVIEW_CHECK
        result["preview"] = self._execution().preview_motion(
            intent, trusted_principal_id=attribution.principal_id
        )
        return result

    def program_runtime_control_action(
        self,
        program_run_id: int,
        suffix: str,
        request: Any,
    ) -> dict[str, Any]:
        return self._runner_command(
            lambda runner: runner.runtime_control_action(
                program_run_id, suffix, request.model_dump(mode="json")
            )
        )

    def program_persistent_values(self) -> dict[str, Any]:
        try:
            return self._program_runner().persistent_values()
        except ProgramRunnerClientError as error:
            raise self._runner_error(error) from error

    def program_persistent_value_action(
        self, action: str, request: Any
    ) -> dict[str, Any]:
        named = caller(request_key=request.request_key, source_label=request.source_label)
        facts = {
            "action": action,
            "key": getattr(request, "key", None),
            "value": value_text(request.value) if action == "set" else None,
            "program_run_id": getattr(request, "program_run_id", None),
        }
        try:
            reply = self._runner_command(
                lambda runner: runner.persistent_value_action(
                    action, request.model_dump(mode="json")
                )
            )
        except HeadlessApiError as error:
            self.command_history.finished(
                "persistent_value_write", "refused", typed_members(error), facts, named, error
            )
            raise
        if recorded_by_runner(reply.get("command")):
            return reply
        outcome, error = runner_reply_outcome(reply)
        self.command_history.finished("persistent_value_write", outcome, error, facts, named)
        return reply

    def cycle_recovery_action(
        self, request: CycleRecoveryActionRequest
    ) -> dict[str, Any]:
        return self._runner_command(
            lambda runner: runner.apply_recovery_action(request.model_dump(mode="json"))
        )

    @staticmethod
    def _verified_viewer_asset(
        asset: ViewerModelAsset,
        *,
        expected_kind: str,
        expected_retained_bundle_id: str | None = None,
        expected_logical_uri: str | None = None,
    ) -> ViewerModelAsset:
        if (
            asset.asset_kind != expected_kind
            or asset.product_id != "cell_viewer_model"
            or asset.product_contract_id != "manyforge.viewer_model"
            or not asset.cell_id
            or not asset.graph_revision
            or not asset.viewer_model_revision
            or not asset.content_digest
            or asset.byte_size != len(asset.bytes)
        ):
            raise HeadlessApiError(
                "viewer_model_asset_invalid",
                "native core returned an incoherent viewer-model asset",
            )
        if expected_kind == "urdf":
            if asset.logical_uri is not None or asset.media_type != "application/xml":
                raise HeadlessApiError(
                    "viewer_model_asset_invalid",
                    "native core returned an invalid viewer URDF asset",
                )
        elif (
            asset.logical_uri != expected_logical_uri
            or asset.retained_bundle_id != expected_retained_bundle_id
        ):
            raise HeadlessApiError(
                "viewer_model_asset_invalid",
                "native core returned a different viewer resource",
            )
        return asset

    def viewer_model_urdf(self) -> ViewerModelAsset:
        return self._verified_viewer_asset(
            self.core.viewer_model_urdf(),
            expected_kind="urdf",
        )

    def viewer_model_resource(
        self,
        retained_bundle_id: str,
        logical_uri: str,
    ) -> ViewerModelAsset:
        return self._verified_viewer_asset(
            self.core.viewer_model_resource(retained_bundle_id, logical_uri),
            expected_kind="resource",
            expected_retained_bundle_id=retained_bundle_id,
            expected_logical_uri=logical_uri,
        )

    def assistant_mode(self, mode_id: str) -> dict[str, Any]:
        projection = self.core.assistant_mode_projection(mode_id)
        source = projection.get("source")
        if (
            projection.get("schema_version") != ASSISTANT_MODE_PROJECTION_VERSION
            or projection.get("mode") != mode_id
            or not isinstance(source, dict)
        ):
            raise HeadlessApiError(
                "assistant_mode_projection_invalid",
                "native core returned an unsupported assistant mode projection",
            )
        offers = self.core.node_environment_projection().get("capability_offers")
        return self._joined_assistant_mode(projection, offers)

    def assistant_modes(self) -> dict[str, Any]:
        projection = self.core.assistant_mode_index()
        source = projection.get("source")
        if (
            projection.get("schema_version") != ASSISTANT_MODE_INDEX_VERSION
            or not isinstance(projection.get("modes"), list)
            or not isinstance(source, dict)
        ):
            raise HeadlessApiError(
                "assistant_mode_projection_invalid",
                "native core returned an unsupported assistant mode index",
            )
        return _assistant_instruments().compose_index(projection)

    def scene(self) -> dict[str, Any]:
        # One native snapshot: the Scene read needs neither the initial-Scene
        # condition nor the committed activation `runtime()` adds.
        runtime = self._runtime_snapshot()
        sections = runtime["sections"]
        return {
            "schema_version": "manyforge.scene_projection.v2",
            "projection_generation": runtime["projection_generation"],
            "logical_scene": sections["logical_scene"],
            "scene_runtime": sections["scene_runtime"],
        }

    def alarms(
        self,
        *,
        limit: int | None = 32,
        states: Sequence[str] = (),
        ordering: str = "default",
    ) -> dict[str, Any]:
        snapshot = self.core.alarm_snapshot(
            limit=limit,
            states=states,
            ordering=ordering,
        )
        return self._with_kernel_attention(snapshot)

    def _with_kernel_attention(self, snapshot: dict[str, Any]) -> dict[str, Any]:
        """Add the Kernel-held attention copy to an owner snapshot.

        The owner's `reconciled` reaches the Kernel only up to `P + D` later,
        and the Kernel admits by its held copy alone. The
        `kernel_attention` member names that copy (generation,
        `reconciled`, `active_configuration`) as the Kernel last acknowledged
        it, or null when none is known to be current, so a client can wait
        for the Kernel's admission state instead of retrying refusals.
        """
        source = self.kernel_attention_source
        held = None
        if source is not None:
            try:
                held = source()
            except Exception:  # noqa: BLE001 - presentation only; fail closed
                held = None
        return {**snapshot, "kernel_attention": held}

    def _record_acknowledge_refusal(
        self,
        command: str,
        request: AcknowledgeAlarmRequest | AcknowledgeAllAlarmsRequest,
        attribution: TrustedAttribution,
        refusal: HeadlessApiError,
        facts: dict[str, Any],
    ) -> None:
        """A refused acknowledgement into History (an accepted one is in the
        alarm journal)."""

        self.command_history.finished(command, "refused", typed_members(refusal), facts, caller(
            request_key=request.request_key,
            source_label=request.source_label,
            principal_id=attribution.principal_id,
        ), refusal)

    def acknowledge_alarm(
        self,
        condition_id: str,
        request: AcknowledgeAlarmRequest,
        attribution: TrustedAttribution,
    ) -> dict[str, Any]:
        try:
            return self.core.acknowledge_alarm(
                condition_id=condition_id,
                activation_id=request.activation_id,
                expected_record_revision=request.expected_record_revision,
                request_key=request.request_key,
                source_label=request.source_label,
                **_alarm_caller(request, attribution),
                reason=request.reason,
                confirmed=request.confirmed,
            )
        except HeadlessApiError as refusal:
            self._record_acknowledge_refusal(
                "alarm_acknowledge", request, attribution, refusal,
                {"condition_id": condition_id, "activation_id": request.activation_id},
            )
            raise

    def acknowledge_all(
        self,
        request: AcknowledgeAllAlarmsRequest,
        attribution: TrustedAttribution,
    ) -> dict[str, Any]:
        try:
            return self.core.acknowledge_all(
                members=[
                    (item.condition_id, item.activation_id, item.record_revision)
                    for item in request.members
                ],
                expected_generation=request.expected_generation,
                request_key=request.request_key,
                source_label=request.source_label,
                **_alarm_caller(request, attribution),
                reason=request.reason,
                confirmed=request.confirmed,
            )
        except HeadlessApiError as refusal:
            self._record_acknowledge_refusal(
                "alarm_acknowledge_all", request, attribution, refusal,
                {"members": len(request.members)},
            )
            raise

    def history(
        self,
        query: HistorianReadQuery,
    ) -> dict[str, Any]:
        arguments = query.native_arguments(now_utc_ns=time.time_ns())
        page = published_history_page(_history_page(
            self.core.history(**arguments), _HISTORY_SUMMARY_PAGE_VERSION,
            after_sequence=arguments.get("after_sequence"), limit=query.limit,
        ))
        # Keep a relative window fixed across Older/Newer navigation. These
        # are the query's actual server UTC bounds, not another source clock.
        return {
            **page,
            "time_window": {
                key: None if arguments[key] is None else str(arguments[key])
                for key in ("start_utc_ns", "end_utc_ns")
            },
        }

    def node_attempt_inputs(
        self, program_run_id: int, node_attempt_id: int, application_start_id: str
    ) -> dict[str, Any]:
        """Read a finished attempt's exact recorded values from History."""
        event_type = "program_node_attempt_finished"
        query = HistorianQueryRequest(
            program_run_id=str(program_run_id), node_attempt_id=str(node_attempt_id),
            application_start_id=application_start_id, event_types=[event_type],
        )
        while True:
            page = _history_page(
                self.core.history(**query.native_arguments(now_utc_ns=0)),
                _HISTORY_SUMMARY_PAGE_VERSION,
            )
            for row in page["events"]:
                if row["application_start_id"] != application_start_id:
                    raise HeadlessApiError("historian_response_invalid")
                try:
                    event = self.core.history_detail(row["sequence"])["event"]
                except HeadlessApiError as error:
                    if error.code == "historian_event_not_found":
                        continue  # The writer pruned this candidate between reads.
                    raise
                if event["event_type"] != event_type:
                    continue
                attempt = event["payload"]["attempt"]
                if (attempt["program_run_id"], attempt["node_attempt_id"]) != (
                    program_run_id, node_attempt_id
                ):
                    continue
                if "resolved_inputs" not in attempt:
                    raise HeadlessApiError("node_attempt_inputs_not_recorded")
                return {
                    "application_start_id": application_start_id,
                    "program_run_id": program_run_id,
                    "node_attempt_id": node_attempt_id,
                    "resolved_inputs": attempt["resolved_inputs"],
                }
            cursor = page["next_before_sequence"]
            if cursor is None:
                raise HeadlessApiError("node_attempt_inputs_not_recorded")
            if cursor < 1 or (
                query.before_sequence is not None and cursor >= query.before_sequence
            ):
                raise HeadlessApiError("historian_response_invalid")
            query = query.model_copy(update={"before_sequence": cursor})

    def history_detail(self, sequence: int) -> dict[str, Any]:
        return published_history_detail(self.core.history_detail(sequence))

    def history_event(self, event_id: str) -> dict[str, Any]:
        return published_history_detail(self.core.history_event(event_id))

    def history_captures(self, query: HistorianCaptureRequest) -> dict[str, Any]:
        page = self.core.history_captures(
            before_capture_id=query.before_capture_id, limit=query.limit
        )
        captures = page.get("captures")
        if (
            page.get("schema_version") != "manyforge.historian_capture_page.v1"
            or not isinstance(captures, list)
            or len(captures) > query.limit
            or type(page.get("truncated")) is not bool
        ):
            raise HeadlessApiError(
                "historian_response_invalid",
                "native historian returned an invalid capture page",
            )
        return page

    def history_export(self, query: HistorianQueryRequest) -> dict[str, Any]:
        arguments = query.native_arguments(now_utc_ns=time.time_ns())
        page = published_history_page(_history_page(
            self.core.history_export(**arguments), "manyforge.historian_export_page.v1"
        ))
        return {
            **page,
            "time_window": {
                key: None if arguments[key] is None else str(arguments[key])
                for key in ("start_utc_ns", "end_utc_ns")
            },
        }

    def record_history_export(self, query: HistorianQueryRequest) -> bool:
        """One export run, recorded once (OD-591 Q-13, OD-598 (5)): the export
        route's first page (no ``before_sequence``) and every debug export."""

        return record_history_export(self.core, query.model_dump())

    def program_run_admitted_speeds(self, program_run_id: int) -> dict[str, Any]:
        """Return the owner-admitted TCP speed of each robot's latest prepared motion.

        Execution evidence only: each row copies, unchanged, the Kernel's
        ``prepared_motion_diagnostics`` row journaled when the motion was
        prepared (requested, Deployment maximum and admitted speed). Nothing
        is computed here. The scan reads at most
        ``_ADMITTED_SPEED_HISTORY_PAGES`` newest history pages of this run
        (every page counts, one the store's scan bound ended without a row
        too), so a robot whose last prepared motion is older (or pruned) has
        no row. ``truncated`` and ``next_before_sequence`` say that the scan
        stopped at the limit and where History continues.
        """

        rows: dict[tuple[str, str], dict[str, Any]] = {}
        before_sequence: int | None = None
        truncated = False
        for _ in range(_ADMITTED_SPEED_HISTORY_PAGES):
            page = self.history_export(
                HistorianQueryRequest(
                    program_run_id=str(program_run_id),
                    event_types=["operation_prepared"],
                    before_sequence=before_sequence,
                )
            )
            for stored in page["events"]:  # newest first: the first row wins
                for row in _prepared_motion_admitted_speeds(stored, program_run_id):
                    key = (row["controllable_component_id"], row["command_target_id"])
                    rows.setdefault(key, row)
            truncated = page["truncated"]
            before_sequence = page["next_before_sequence"]
            if not truncated:
                break
        return {
            "schema_version": "manyforge.program_run_admitted_speeds.v3",
            "program_run_id": program_run_id,
            "targets": [rows[key] for key in sorted(rows)],
            "truncated": truncated,
            "next_before_sequence": before_sequence if truncated else None,
        }

    def debug_export(
        self,
        query: HistorianQueryRequest,
        *,
        include_volatile_motion_trace: bool = True,
        trace_cursor: str | None = None,
    ) -> dict[str, Any]:
        """Return the forensic bundle, optionally with the volatile motion trace.

        The historian bundle is unchanged. When requested, an optional
        ``volatile_motion_trace`` member is appended (see
        ``_attach_volatile_motion_trace``): the trace page at ``trace_cursor``
        (absent: its first page).
        """
        from .history_diagnostics import forensic_bundle

        page = self.history_export(query)
        events = list(page["events"])
        current = query.model_copy(
            update={
                "recent_seconds": None,
                **{
                    key: int(value) if value is not None else None
                    for key, value in page["time_window"].items()
                },
            }
        )
        cursor: int | None = query.before_sequence
        # At most 7 further pages, every page counting, one the store's scan
        # bound ended without an event too; the bundle's coverage then says
        # truncated, with the cursor.
        for _ in range(7):
            if not page["truncated"] or page["next_before_sequence"] is None:
                break
            before = page["next_before_sequence"]
            if type(before) is not int or (cursor is not None and before >= cursor):
                raise HeadlessApiError(
                    "historian_response_invalid", "export cursor does not advance"
                )
            cursor = before
            current = current.model_copy(update={"before_sequence": before})
            page = self.history_export(current)
            if page["events"] and page["events"][0]["sequence"] >= before:
                raise HeadlessApiError(
                    "historian_response_invalid",
                    "export cursor repeated a previous page",
                )
            events.extend(page["events"])
        bundle = forensic_bundle(
            {**page, "events": events},
            program_run_id=current.program_run_id,
            exported_at_ns=time.time_ns(),
        )
        if include_volatile_motion_trace:
            self._attach_volatile_motion_trace(bundle, trace_cursor)
        # Every export is recorded (OD-598 (5)): this one serves
        # GET /api/debug/export, its ros2-medkit form and the MCP tool
        # built on them; recorded once the bundle is made.
        self.record_history_export(query)
        return bundle

    def _attach_volatile_motion_trace(
        self, bundle: dict[str, Any], cursor: str | None = None
    ) -> None:
        """Append the optional diagnostic ``volatile_motion_trace`` member.

        Member shape:
        - ``{"available": true, "trace": <native trace page, unchanged>}``:
          the page at ``cursor`` (absent: the first); its ``next_cursor``
          reads the next page (the route's ``trace_cursor``), null when the
          trace ends. Rows are whole; a page holds as many as fit; or
        - ``{"available": false, "reason": <stable code>}`` where reason is
          ``export_limit``, ``execution_unavailable``, the native/adapter
          ``HeadlessApiError`` code, or ``read_failed``.

        The trace receives only the HTTP budget the unchanged bundle leaves:
        ``min(5 MiB, MAX_HTTP_RESPONSE_BYTES - baseline - member overhead)``.
        If the final render still exceeds the limit the member becomes the
        ``export_limit`` marker; if even that does not fit, the member is
        omitted so the response equals the baseline. Trace goals are never
        pruned, and a failed diagnostic read never fails the export.
        """
        limit = MAX_HTTP_RESPONSE_BYTES
        baseline = _rendered_response_bytes(bundle)
        allowance = min(
            VOLATILE_MOTION_TRACE_MAX_BYTES,
            limit
            - baseline
            - len(_VOLATILE_MOTION_TRACE_MEMBER_TEXT.encode("utf-8"))
            - VOLATILE_MOTION_TRACE_MARGIN_BYTES,
        )
        if allowance < VOLATILE_MOTION_TRACE_MIN_ALLOWANCE_BYTES:
            member = _trace_unavailable("export_limit")
        elif self.execution is None:
            member = _trace_unavailable("execution_unavailable")
        else:
            try:
                member = {
                    "available": True,
                    "trace": self.execution.read_volatile_motion_trace(
                        allowance, cursor
                    ),
                }
            except HeadlessApiError as error:
                code = error.code
                member = _trace_unavailable(
                    code
                    if isinstance(code, str) and 0 < len(code) <= 128
                    else "read_failed"
                )
            except Exception:  # Diagnostics never fail the export.
                logging.getLogger(__name__).warning(
                    "volatile motion trace read failed", exc_info=True
                )
                member = _trace_unavailable("read_failed")
        for candidate in (member, _trace_unavailable("export_limit")):
            bundle[VOLATILE_MOTION_TRACE_MEMBER] = candidate
            if _rendered_response_bytes(bundle) <= limit:
                return
        del bundle[VOLATILE_MOTION_TRACE_MEMBER]

    def record_client_incident(self, **kwargs: Any) -> dict[str, Any]:
        """Non-blockingly enqueue one strict client-incident transition."""

        return self.core.record_client_incident(**kwargs)

    def record_command_outcome(self, request: CommandOutcomeRequest) -> dict[str, Any]:
        return {"recorded": self.command_history.finished(
            request.command, request.outcome,
            None if request.error is None else request.error.model_dump(
                mode="json", exclude_none=True),
            request.facts.model_dump(mode="json", exclude_none=True),
            caller(),
        )}

    def record_request_rejections(self, request: RequestRejectionsRequest) -> dict[str, Any]:
        return self.core.record_request_rejections(
            source=request.source,
            window_start_ns=int(request.window_start_ns),
            window_end_ns=int(request.window_end_ns),
            count=request.count,
            first_rejection={"producer": "composer", **request.first_rejection.model_dump(
                mode="json", exclude_none=True)},
        )

    def record_program_reset_outcome(
        self, request: ProgramResetOutcomeRequest
    ) -> dict[str, Any]:
        """One Program Reset terminal into History (``activity_history``)."""

        body = request.model_dump(mode="json")
        # The record is built by the one C++ builder (history_records.hpp),
        # the Manager's historian's for the engine's records (S1.10b).
        return self.core.record_activity(native_rule(
            "program_reset_activity_record",
            {"error": body["error"], "outcome": body["outcome"], "reset": body["reset"]},
        ))

    def record_program_node_attempts(
        self, request: ProgramNodeAttemptBatchRequest
    ) -> dict[str, Any]:
        """Finished Program node attempts and Program run events into History,
        one event each (the C++ builders of history_records.hpp), and
        the Runner's losses since its last delivered batch as one
        ``records_lost`` event."""

        body = request.model_dump(mode="json")
        # The records are built by the one C++ builders (history_records.hpp),
        # the Manager's historian's for the engine's records (S1.10b).
        recorded = sum(
            record_activity(self.core, native_rule("node_attempt_activity_record", attempt))
            for attempt in body["attempts"]
        ) + sum(
            record_activity(self.core, native_rule("run_event_activity_record", event))
            for event in body["run_events"]
        )
        if body["lost_since_last_batch"] is not None:
            record_activity(self.core, native_rule(
                "records_lost_activity_record", body["lost_since_last_batch"]))
        return {
            "schema_version": "manyforge.program_node_attempt_record.v1",
            "recorded": recorded,
        }

    def manager_deployment_candidate_preview(
        self, request: ManagerDeploymentCandidatePreviewRequest
    ) -> dict[str, Any]:
        if self.activation_preparer is None:
            raise HeadlessApiError(
                "activation_preparer_unavailable",
                "Deployment preview requires an exact prepared activation",
            )
        prepared = self.activation_preparer.prepared_value(
            request.prepared_activation_id
        )
        if (
            prepared is None
            or prepared.get("deployment_revision") != request.deployment_revision
            or prepared.get("retained_bundle_id")
            != request.candidate_retained_bundle_id
            or prepared.get("graph_revision") != request.candidate_graph_revision
        ):
            raise HeadlessApiError(
                "prepared_activation_mismatch",
                "Deployment preview does not match the retained prepared activation",
            )
        return self.manager.preview_deployment_candidate(request)

    def validate_program_references(self, request: ProgramReferenceValidationRequest) -> dict[str, Any]:
        if self.activation_preparer is None:
            raise HeadlessApiError("activation_preparer_unavailable", "Reference validation is not configured")
        diagnostics = self.activation_preparer.validate_program_references(
            deployment=request.deployment, model_source_closure=request.model_source_closure,
            model_source_closure_digest=request.model_source_closure_digest,
            program=request.program, program_content_digest=request.program_content_digest,
            draft=request.draft,
        )
        result = {"schema_version": "manyforge.program_reference_validation_response.v3",
                  "workspace_generation": request.workspace_generation.model_dump(mode="json"),
                  "program_content_digest": request.program_content_digest, **diagnostics}
        actual_bytes = len(rfc8785.dumps(result))
        bound_bytes = 16 * 1024 * 1024
        if actual_bytes > bound_bytes:
            raise HeadlessApiError("draft_candidate_response_too_large", "Draft candidate response exceeds its bound",
                                   details={"bound_bytes": bound_bytes, "actual_bytes": actual_bytes})
        return result

    def prepare_activation(
        self,
        request: ActivationPreparationRequest,
        *,
        refused: Callable[[str], bool],
    ) -> dict[str, Any]:
        """Accept one activation preparation; its row carries its end (OD-214).

        One preparation at a time: a request waits for the slot (as it
        waited for the preparer before), and is accepted when it takes it.
        A request whose key names a kept row gets that row back and nothing
        runs again. The preparation runs on in a thread of its own that
        holds the slot until the row's end; the prepared activation is then
        read by its captured input digest (:meth:`prepared_activation`).
        ``refused`` tells the preparer's definite refusals (no effect) from
        its failures.
        """

        if self.activation_preparer is None:
            raise HeadlessApiError(
                "activation_preparer_unavailable",
                "Activation preparation is not configured",
            )
        kept = self.activation_preparations.find(request.request_key)
        if kept is not None:
            return self._activation_preparation_reply(kept)
        self._activation_preparation_slot.acquire()
        kept = self.activation_preparations.find(request.request_key)
        if kept is not None:
            # The same key was accepted while this request waited.
            self._activation_preparation_slot.release()
            return self._activation_preparation_reply(kept)
        row = self.activation_preparations.accept(
            "activation_preparation",
            request.request_key,
            step="awaiting_admission",
            captured_input_digest=request.captured_input_digest,
        )
        Thread(
            target=self._run_activation_preparation,
            args=(request, refused),
            name="manyforge_activation_preparation",
            daemon=True,
        ).start()
        return self._activation_preparation_reply(row)

    @staticmethod
    def _activation_preparation_reply(row: dict[str, Any]) -> dict[str, Any]:
        return {
            "schema_version": "manyforge.activation_preparation_reply.v1",
            "command": row,
        }

    def _run_activation_preparation(
        self,
        request: ActivationPreparationRequest,
        refused: Callable[[str], bool],
    ) -> None:
        key = request.request_key
        try:
            # The request's admission generation is evidence only:
            # preparation follows the current admission facts. A momentarily
            # closed admission (a Reset's Idle reaching the Kernel, the
            # committed Apply's initial Scene placement, a readiness
            # transition) is waited for on the execution status stream.
            self._await_idle_admission()
            self.activation_preparations.step(key, "preparing")
            prepared = self.activation_preparer.prepare(
                source_document_digest=request.source_document_digest,
                scenario_id=request.scenario_id,
                project_path=request.project_path,
                captured_input_digest=request.captured_input_digest,
                deployment=request.deployment,
                model_source_closure=request.model_source_closure,
                scene_mesh_closure=request.scene_mesh_closure,
                program=request.program,
            )
        except HeadlessApiError as error:
            self.activation_preparations.end(
                key,
                "refused" if refused(error.code) else "failed",
                link_error_json(error),
            )
        except Exception as error:
            # An untyped failure: its effect is not established (OD-214).
            logging.getLogger(__name__).exception("Activation preparation failed")
            self.activation_preparations.end(
                key,
                "unknown",
                link_error_json({
                    "code": "program_runtime_control_outcome_unknown",
                    "details": {
                        "command_kind": "activation_preparation",
                        "cause_code": type(error).__name__,
                    },
                    "producer": "headless_api",
                }),
            )
        else:
            digest = request.captured_input_digest
            with self._prepared_activations_lock:
                self._prepared_activations.pop(digest, None)
                self._prepared_activations[digest] = prepared
                while len(self._prepared_activations) > MAXIMUM_ENDED_COMMAND_ROWS:
                    del self._prepared_activations[next(iter(self._prepared_activations))]
            self.activation_preparations.end(key, "succeeded")
        finally:
            self._activation_preparation_slot.release()

    def prepared_activation(self, captured_input_digest: str) -> dict[str, Any]:
        """The prepared activation of a preparation that ended ``succeeded``."""

        with self._prepared_activations_lock:
            prepared = self._prepared_activations.get(captured_input_digest)
        if prepared is None:
            raise HeadlessApiError(
                "activation_preparation_result_not_found",
                "No succeeded activation preparation of this input is kept",
            )
        return {"prepared_activation": deepcopy(prepared)}

    def _await_idle_admission(self) -> None:
        for _ in self._execution_updates():
            if self.authoring_admission().get("authoring_allowed") is True:
                return

    def manager_apply(
        self, request: ManagerApplyRequest, attribution: TrustedAttribution
    ) -> dict[str, Any]:
        response = self.manager.apply(
            request, trusted_principal_id=attribution.principal_id
        )
        apply_id = response.get("apply_id")
        apply_generation = response.get("apply_generation")
        if (
            response.get("ok") is True
            and type(apply_id) is int
            and type(apply_generation) is int
        ):
            empty = (response.get("replay_status") == "accepted_new"
                     and request.scene_initialization == "initialize"
                     and request.prepared_activation.program_outcome["kind"] == "no_program")
            if self.apply_follower is None:
                if empty:
                    # OD-239: without a Program runner nothing clears the
                    # Scene; the Apply's clear ends `failed` at once.
                    try:
                        self._program_runner()
                    except HeadlessApiError as error:
                        result = self._empty_apply_failed(error)
                        with self._empty_scene_execution_lock, self._apply_scene_completion_lock:
                            self._end_empty_apply((apply_id, apply_generation), result)
                        self._record_scene_clear(result, (apply_id, apply_generation))
            else:
                if empty:
                    with self._apply_scene_completion_lock:
                        self._empty_scene_applies.add((apply_id, apply_generation))
                self.apply_follower.follow(apply_id, apply_generation)
        return response

    def manager_apply_status(
        self, apply_id: int, apply_generation: int
    ) -> dict[str, Any]:
        return self.manager.observe_apply(apply_id, apply_generation)

    def manager_apply_acknowledge(
        self,
        apply_id: int,
        apply_generation: int,
        request_context: ManagerApplyAcknowledgementContext,
    ) -> dict[str, Any]:
        return self._recorded_manager_command(
            "apply_acknowledge",
            lambda: self.manager.acknowledge_apply(apply_id, apply_generation, request_context),
            request_context, apply_id, apply_generation,
        )

    def manager_apply_release_for_new(
        self, request_context: ManagerApplyAcknowledgementContext
    ) -> dict[str, Any]:
        return self._recorded_manager_command(
            "apply_release_for_new",
            lambda: self.manager.release_failed_apply_for_new(request_context),
            request_context,
        )

    def _recorded_manager_command(
        self, command: str, call: Callable[[], dict[str, Any]],
        request_context: ManagerApplyAcknowledgementContext,
        apply_id: int | None = None, apply_generation: int | None = None,
    ) -> dict[str, Any]:
        """One operator decision about a failed Apply, with its answer. A New
        that found no Apply to release decided nothing."""

        named = caller(request_key=request_context.request_key,
                       source_label=request_context.source_label)
        facts = {"apply_id": apply_id, "apply_generation": apply_generation}
        try:
            response = call()
        except HeadlessApiError as error:
            self.command_history.finished(
                command, "refused", typed_members(error), facts, named, error)
            raise
        if response.get("ok") is not True:
            self.command_history.finished(command, "refused", response.get("error"), facts, named)
        elif command != "apply_release_for_new":
            self.command_history.finished(command, "succeeded", None, facts, named)
        elif isinstance(released := response.get("released"), dict):
            self.command_history.finished(command, "succeeded", None, {
                "apply_id": released.get("apply_id"),
                "apply_generation": released.get("apply_generation"),
            }, named)
        return response

    def scene_commit(
        self,
        request: SceneTransactionRequest,
        attribution: TrustedAttribution,
    ) -> dict[str, Any]:
        # The core's scene commit refuses a transaction that breaks its
        # cross-field rules before anything is sent or captured (an API add
        # without its ordinary authorization captures no mesh); such a
        # refusal changed nothing and records nothing.
        started_ns = time.monotonic_ns()
        try:
            captured = self._api_scene_mesh_capture(request)
            disconnects = self._manager_status_disconnects_now()
            if captured is None:
                response = self.manager.commit_scene_transaction(
                    request,
                    trusted_principal_id=attribution.principal_id,
                    mesh_content_digest=None,
                )
            else:
                # Store and commit are one step for content collection: the
                # shared content writer hold spans both, so the stored mesh
                # cannot be collected before the committed Scene names it.
                value, uri = captured
                assert self.activation_preparer is not None
                with self.activation_preparer.content_writer_hold():
                    response = self.manager.commit_scene_transaction(
                        request,
                        trusted_principal_id=attribution.principal_id,
                        mesh_content_digest=self.activation_preparer.store_scene_mesh(
                            value, resource_uri=uri
                        ),
                    )
        except HeadlessApiError as error:
            if error.code not in _SCENE_COMMIT_RULE_REFUSALS:
                self._record_scene_change_failure(
                    request, attribution, started_ns, "failed", typed_members(error)
                )
            raise
        if _manager_refused_unread(response):
            self._record_scene_change_failure(
                request, attribution, started_ns, "refused", response["error"]
            )
        if response.get("ok") is True:
            self._await_scene_publication(
                response["committed_projection_revision"], disconnects
            )
        return response

    def _record_scene_change_failure(
        self,
        request: SceneTransactionRequest,
        attribution: TrustedAttribution,
        started_ns: int,
        outcome: str,
        error: Mapping[str, Any],
    ) -> None:
        """A scene change without a Manager outcome into History, outside a
        Program node attempt: ``failed`` (its mesh capture, the exchange, an
        unreadable reply) or ``refused`` by the Manager before it could read
        the command. Every outcome the Manager decided reaches History from
        its status stream (OD-400); after a reply lost in transit both may
        name one change."""

        if request.program_node_evidence is not None:
            return
        operation = request.operation
        context = request.request_context
        record_activity(self.core, with_caller(scene_change_record(
            operation.kind, outcome, error,
            {
                "scene_resource_id": getattr(operation, "scene_resource_id", None)
                or getattr(operation, "expected_scene_resource_id", None),
                "source_label": context.source_label,
                "principal_id": attribution.principal_id,
                "duration_ms": (time.monotonic_ns() - started_ns) / 1e6,
                "scene_revision_id": None,
                "manager_start_id": None,
                "sequence": None,
            },
        ), source_label=context.source_label, principal_id=attribution.principal_id))

    def _api_scene_mesh_capture(
        self, request: SceneTransactionRequest
    ) -> tuple[bytes, str] | None:
        """Capture the mesh of an object an API scene call adds (OD-335).

        A Program node commit or a Program Reset re-commit sends no digest:
        the Manager fills it from the active Apply's captured meshes; an add
        without its ordinary authorization is refused by the commit's rules
        before any capture. Any other add/upsert of a mesh object reads the
        mesh once under the
        scene-mesh path rule (relative to the active Apply's Scenario project
        folder); the caller stores it content-addressed in the activation
        store and commits it under one content writer hold. Returns the bytes
        and the URI, or None when nothing is captured.
        """

        operation = request.operation
        if (
            request.program_node_evidence is not None
            or request.program_reset_scene_authorization is not None
            or request.expected_admission_generation is None
            or operation.kind not in {"add_object", "upsert_object"}
            or operation.shape.type != "mesh"
        ):
            return None
        uri = operation.shape.mesh_resource_uri
        if self.activation_preparer is None:
            raise HeadlessApiError(
                "scene_mesh_unavailable",
                f"Scene mesh {uri!r} cannot be captured: activation "
                "preparation is not configured",
            )
        try:
            project_path = self.program_applied_status()["origin"]["project_path"]
        except HeadlessApiError as error:
            raise HeadlessApiError(
                "scene_mesh_unavailable",
                f"Scene mesh {uri!r} cannot be captured: no active Apply names "
                "a Scenario project folder",
            ) from error
        try:
            _path, value = read_scene_mesh(
                uri,
                project_folder=project_path,
                paths=self.project_paths,
            )
        except SceneMeshPathError as error:
            raise HeadlessApiError(error.code, str(error)) from error
        return value, uri

    def _manager_status_disconnects_now(self) -> int:
        with self._manager_status:
            return self._manager_status_disconnects

    def _await_runner_scene_publication(self, disconnects: int) -> None:
        """Read-your-writes for the Program Runner's scene preparation or
        clear (OD-293). The runner commits at the Manager and its reply names
        no revision: the Manager's current revision, read after the reply,
        covers what it committed, and the answer waits until the mirror shows
        it (the exits of ``_await_scene_publication``). A refused or failed
        read leaves no revision to wait for."""

        try:
            current = self.manager.scene_projection_revision()
        except HeadlessApiError:
            return
        self._await_scene_publication(current, disconnects)

    def _await_scene_publication(self, committed: dict[str, Any], disconnects: int) -> None:
        """Read-your-writes for a committed scene (OD-293): return once the
        Manager status mirror shows the committed revision, a newer one or a
        different lineage; or once the status subscription ended after the
        commit was sent (``disconnects`` read before it: the Manager is gone);
        or on shutdown. Tick silence does not end it: a commit that held the
        Manager's loop leaves the mirror "not answering" when its reply
        arrives, while the section frames, sent before the reply, still come.
        No time limit: each mirror change wakes the check. The counter is read
        before the mirror, so a change after the read wakes the wait. The
        mirror is read lock-free (OD-378): its logical scene's last valid
        value, whatever its freshness."""

        lineage = (
            committed["retained_bundle_id"],
            committed["graph_revision"],
            committed["scene_revision"]["scene_id"],
        )
        revision = committed["scene_revision"]["revision_id"]
        while True:
            with self._manager_status:
                seen = self._manager_status_changes
                gone = self._manager_status_disconnects != disconnects
            # None before the Manager's bootstrap publication, or with no
            # value yet: not yet shown.
            shown = self.core.logical_scene_active_projection()
            if shown is not None:
                if (
                    shown["retained_bundle_id"],
                    shown["graph_revision"],
                    shown["scene_revision"]["scene_id"],
                ) != lineage or shown["scene_revision"]["revision_id"] >= revision:
                    return
            if gone or self._apply_scene_stop.is_set():
                return
            with self._manager_status:
                self._manager_status.wait_for(
                    lambda: self._manager_status_changes != seen
                )

    def health(self) -> dict[str, Any]:
        # `complete` and `reasons` only: one native snapshot.
        runtime = self._runtime_snapshot()
        alarms = self.core.alarm_snapshot(limit=0, states=())
        historian = self.core.historian_health()
        try:
            node_environment = self.node_environment()
            node_environment_source = node_environment.get("source")
            node_environment_available = bool(
                isinstance(node_environment_source, dict)
                and node_environment_source.get("available") is True
                and node_environment_source.get("freshness") == "fresh"
                and node_environment_source.get("known_gaps") == []
            )
            node_environment_health: dict[str, Any] = {
                "available": node_environment_available,
                "source": node_environment_source,
            }
        except HeadlessApiError as error:
            node_environment_available = False
            node_environment_health = {
                "available": False,
                "reason_code": error.code,
            }
        alarm_health = alarms.get("health")
        alarm_available = (
            isinstance(alarm_health, dict) and alarm_health.get("state") == "available"
        )
        projection_ready = bool(
            runtime.get("complete")
            and alarms.get("reconciled")
            and alarm_available
            and historian.get("available")
            and node_environment_available
        )
        return {
            "schema_version": "manyforge.headless_health.v1",
            # This application start (OD-516 (1)): the launcher's and
            # dev-workbench's Program-runner probes name it in their Hello.
            "application_start_id": self.admission.application_start_id,
            "status_scope": "headless_projection",
            "status": "ready" if projection_ready else "degraded",
            "headless_projection_ready": projection_ready,
            "components": {
                "runtime_projection": {
                    "complete": runtime.get("complete"),
                    "reasons": runtime.get("reasons"),
                },
                "alarm_owner": {
                    "reconciled": alarms.get("reconciled"),
                    "health": alarm_health,
                },
                "historian": historian,
                "node_environment": node_environment_health,
            },
        }
