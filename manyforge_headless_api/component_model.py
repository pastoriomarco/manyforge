"""Component model v2 mirrors and Headless's RunReadiness read.

Plain Python mirrors of the core types with
the contract's field names, the parse of the execution host's
``read_component_model`` reply, and :func:`run_readiness`, Headless's call of
the one C++ RunReadiness rule (``run_readiness.hpp``), which the Manager runs
for its run-start read (S1.10). Everything here is derived from the host's
published state; nothing is stored.
"""

from __future__ import annotations

from collections.abc import Callable, Iterable, Iterator, Mapping
from dataclasses import dataclass, field
import time
from typing import Any, Final, Literal, NotRequired, TypedDict

from pydantic import BaseModel, ConfigDict

from .control_protocol import ProgramCycleState
from .error_codes import COMPONENT_OWNER_STALLED
from .error_render import TypedError, render_error, typed_error
from .native import HeadlessApiError

Lifecycle = Literal["offline", "not_prepared", "prepared", "enabled", "fault"]
Activity = Literal["idle", "busy", "unknown"]
Action = Literal[
    "prepare", "enable", "disable", "recover", "reset_position", "power_off", "reboot", "sim_reset",
    "start_handeye_calibration", "end_handeye_calibration",
]
Outcome = Literal["succeeded", "failed", "unknown"]

COMPONENT_ACTIONS: frozenset[str] = frozenset(
    {"prepare", "enable", "disable", "recover", "reset_position", "power_off", "reboot", "sim_reset",
     "start_handeye_calibration", "end_handeye_calibration"}
)
LIFECYCLE_ACTIONS: frozenset[str] = frozenset({"prepare", "enable", "disable", "recover"})
# Group actions that stop or remove run members before
# their owner; `prepare` runs each owner before its members.
STOPPING_ACTIONS: frozenset[str] = frozenset({"disable", "power_off", "reboot"})
# A component's lifecycle timeout when its Deployment row sets none
# (`configuration.lifecycle_command_timeout_s`, default 10 s).
DEFAULT_LIFECYCLE_TIMEOUT_S = 10.0


class StateReason(TypedDict):
    """Why a component is offline / not prepared, or its activity unknown:
    a catalog code only (the host's ComponentStateValue)."""

    code: str


class ExternalTextValue(TypedDict):
    """Outside text (controller text, a process output tail), bounded and
    marked (C19)."""

    text: str
    cut: bool


# Fault and Stop carry no text of ManyForge's own (OD-518 D-C4): their code
# (and the fault's reason and typed details) render from the catalog at
# presentation; the controller's or process's own text is `external_text`.
class Fault(TypedDict):
    code: str
    clearable: bool
    operator_action: Literal["enable", "recover", "none"]
    reason: NotRequired[str]
    vendor_code: NotRequired[str]
    external_text: NotRequired[ExternalTextValue]
    # On an owner's fault, the members it concerns.
    concerns: NotRequired[list[str]]
    # Steady-clock ns: an int, or its decimal text above 2^53 - 1.
    since_ns: int | str
    # The UTC time of `since_ns`: an int, or its decimal text above 2^53 - 1.
    since_utc_ns: int | str
    # The code's typed details arm (`fault_process_exited`: component_fault).
    details: NotRequired[dict[str, Any]]
    # The ManyForge typed error behind the fault, one level (C18; shared.fbs
    # ComponentFault.cause, an ErrorCause): e.g. fault_ros_transport_failed's
    # executor callback threw ros_graph_watch_failed.
    cause: NotRequired[dict[str, Any]]


class ComponentStop(TypedDict):
    code: Literal["estop"]
    # Steady-clock ns: an int, or its decimal text above 2^53 - 1.
    since_ns: int | str
    since_utc_ns: int | str
    vendor_code: NotRequired[str]
    external_text: NotRequired[ExternalTextValue]


class ComponentStream(TypedDict):
    stream_id: str
    freshness: Literal["fresh", "stale", "none"]
    age_ns: NotRequired[int]


class ActionError(TypedDict):
    code: str
    reason: NotRequired[str]
    vendor_code: NotRequired[str]
    external_text: NotRequired[ExternalTextValue]
    # The inner typed error the action failed on (C18), LinkError form.
    cause: NotRequired[dict[str, Any]]


class ActionPhase(TypedDict):
    component_id: str
    action: Literal["recover", "enable"]
    outcome: Outcome
    error: NotRequired[ActionError]


class ActionResult(TypedDict):
    action: Action
    outcome: Outcome
    error: NotRequired[ActionError]
    started_at_ns: int
    finished_at_ns: int
    phases: NotRequired[list[ActionPhase]]


class ActionInProgress(TypedDict):
    action: Action
    started_at_ns: int


class ComponentDetail(TypedDict):
    """One read-only diagnostic row (e.g. xArm mode, state, error code)."""

    name: str
    value: str


class ComponentEndpoint(TypedDict):
    """One endpoint the component's adapter publishes (e.g. `assistant_request`)."""

    role_id: str
    url: str


class ComponentState(TypedDict):
    component_id: str
    launch_restart_required: NotRequired[bool]
    # The robot controller this component is a member of, and its member slot.
    owner_id: NotRequired[str]
    role: NotRequired[str]
    lifecycle: Lifecycle
    fault: NotRequired[Fault]
    stop: NotRequired[ComponentStop]
    # Why it's offline / not_prepared; a member shown offline through its
    # owner carries `owner_unavailable`; activity `unknown` after a Stop that
    # ended uncontained carries `stop_unconfirmed`.
    reason: NotRequired[StateReason]
    activity: Activity
    streams: list[ComponentStream]
    capabilities: list[str]
    action: NotRequired[ActionInProgress]
    last_action: NotRequired[ActionResult]
    # The adapter's read-only diagnostics, display only.
    details: NotRequired[list[ComponentDetail]]
    # Adapter-published endpoints, present only while enabled; unlike
    # `details`, logic may read it.
    endpoints: NotRequired[list[ComponentEndpoint]]
    observed_at_ns: int


class CellLatchCause(TypedDict):
    component_id: str
    kind: Literal["fault", "offline", "activity_unknown", "stop"]
    fault: NotRequired[Fault]
    stop: NotRequired[ComponentStop]
    # Why the activity is unknown: `stop_unconfirmed` while the component's
    # last Stop ended uncontained (until its controller reports idle).
    reason: NotRequired[StateReason | None]


class CellLatch(TypedDict):
    latched: bool
    causes: list[CellLatchCause]


class SignalSample(TypedDict):
    signal_id: str
    value: bool | float | int | None
    source: Literal["device", "manyforge_write", "outside", "not_readable"]
    age_ns: int
    fresh: bool
    # Present on outputs only.
    controller_owned: NotRequired[bool]


class SetOutputResult(TypedDict):
    outcome: Outcome
    # The output write's typed error whole (shared.fbs IoOutputWriteResult: LinkError).
    error: NotRequired[dict[str, Any]]
    details: NotRequired[list[Literal["superseded", "effect_not_observed"]]]


class BlockedReason(TypedDict):
    """One typed reason (l2.fbs ReadinessReason) and, at REST/MCP and the
    control stream, its `message` rendered from the catalog."""

    code: str
    message: str
    # `component_unhealthy`, `cell_latched` (the leading cause): the
    # component's fault (`component_fault`) or Stop (`stopped_by_estop`) as a
    # typed cause (C18), LinkError form.
    cause: NotRequired[dict[str, Any]]
    component_id: NotRequired[str]
    rule_id: NotRequired[str]
    # `rule_holds` only: the hold's scope and, for execution groups, the
    # components it holds; the GUI disables the groups it meets.
    scope: NotRequired[str]
    component_ids: NotRequired[list[str]]
    signal_id: NotRequired[str]


class RunReadiness(TypedDict):
    can_execute: bool
    can_resume: bool
    # Motion may start or continue (Motion panel Run/Resume of a group): no
    # latch, component or input reason, whatever the run state; a rule hold
    # is refused by the kernel in its own scope only.
    motion_clear: bool
    blocked_reasons: list[BlockedReason]


@dataclass(frozen=True, slots=True)
class ComponentModel:
    """One read of the execution host's published component model."""

    component_states: list[ComponentState]
    cell_latch: CellLatch
    signal_samples: list[SignalSample]
    # The kernel's `ReadRuleHolds()` rows: `{code: rule_holds, message,
    # details: {rule_id, scope: everything | all_motion | execution_groups,
    # component_ids?}}` (`component_ids` a list, groups only).
    rule_holds: list[dict[str, Any]]
    # Signals the applied Program and the active rules read (the host knows
    # its installed bindings); a stale or missing one blocks Execute.
    required_signal_ids: list[str]
    # The applied Program's motion components; a rule hold blocks
    # Execute/Resume only when its scope meets them.
    program_motion_component_ids: list[str]
    # The kernel's `ReadExecutionBlocks()` rows `{code, message, details}`:
    # blocks of no component (`execution_host_internal_fault`); each blocks
    # Execute and Resume.
    execution_blocks: list[dict[str, Any]] = field(default_factory=list)


def _invalid(message: str) -> HeadlessApiError:
    return HeadlessApiError("execution_command_response_invalid", message)


def _rows(value: object, label: str) -> list[dict[str, Any]]:
    if not isinstance(value, list) or not all(isinstance(row, dict) for row in value):
        raise _invalid(f"component model {label} must be a list of objects")
    return value


def _ns_value(value: object) -> bool:
    """A nanosecond value (monotonic or UTC): a nonnegative int, or its
    decimal text above 2^53 - 1 (the host's JSON encoding)."""

    if type(value) is int:
        return value >= 0
    return isinstance(value, str) and value.isascii() and value.isdigit() and (
        value == "0" or not value.startswith("0"))


def _validate_stop(value: object) -> None:
    external = value.get("external_text") if isinstance(value, dict) else None
    if (
        not isinstance(value, dict)
        or not {"code", "since_ns", "since_utc_ns"} <= value.keys()
        or not value.keys()
        <= {"code", "since_ns", "since_utc_ns", "vendor_code", "external_text"}
        or value["code"] != "estop"
        or not _ns_value(value["since_ns"])
        or not _ns_value(value["since_utc_ns"])
        or ("vendor_code" in value and not isinstance(value["vendor_code"], str))
        or (
            "external_text" in value
            and not (
                isinstance(external, dict)
                and isinstance(external.get("text"), str)
                and type(external.get("cut")) is bool
            )
        )
    ):
        raise _invalid("component stop is invalid")


def parse_component_model(response: Mapping[str, Any]) -> ComponentModel:
    """Parse the host's ``read_component_model`` reply (shape checks only)."""

    latch = response.get("cell_latch")
    if not isinstance(latch, dict) or type(latch.get("latched")) is not bool:
        raise _invalid("component model cell_latch is invalid")
    causes = _rows(latch.get("causes"), "cell_latch.causes")
    for cause in causes:
        if cause.get("kind") == "stop":
            _validate_stop(cause.get("stop"))
    states = _rows(response.get("component_states"), "component_states")
    for state in states:
        if "launch_restart_required" in state and type(state["launch_restart_required"]) is not bool:
            raise _invalid("component state launch_restart_required is not boolean")
        if "stop" in state:
            _validate_stop(state["stop"])
        if not isinstance(state.get("component_id"), str) or state.get(
            "lifecycle"
        ) not in ("offline", "not_prepared", "prepared", "enabled", "fault"):
            raise _invalid("component state has no id or an unknown lifecycle")
        if any(
            key in state and not isinstance(state[key], str) for key in ("owner_id", "role")
        ):
            raise _invalid("component state owner_id or role is not text")
        details = state.get("details", [])
        if not isinstance(details, list) or not all(
            isinstance(row, dict)
            and isinstance(row.get("name"), str)
            and isinstance(row.get("value"), str)
            for row in details
        ):
            raise _invalid("component state details must be name/value text pairs")
        endpoints = state.get("endpoints", [])
        if not isinstance(endpoints, list) or not all(
            isinstance(row, dict)
            and isinstance(row.get("role_id"), str)
            and isinstance(row.get("url"), str)
            for row in endpoints
        ):
            raise _invalid("component state endpoints must be role_id/url text pairs")
    required = response.get("required_signal_ids", [])
    if not isinstance(required, list) or not all(isinstance(v, str) for v in required):
        raise _invalid("component model required_signal_ids is invalid")
    motion = response.get("program_motion_component_ids", [])
    if not isinstance(motion, list) or not all(isinstance(v, str) for v in motion):
        raise _invalid("component model program_motion_component_ids is invalid")
    return ComponentModel(
        component_states=states,  # type: ignore[arg-type]
        cell_latch=latch,  # type: ignore[arg-type]
        signal_samples=_rows(response.get("signal_samples"), "signal_samples"),  # type: ignore[arg-type]
        rule_holds=_rows(response.get("rule_holds"), "rule_holds"),
        required_signal_ids=list(required),
        program_motion_component_ids=list(motion),
        execution_blocks=_rows(response.get("execution_blocks", []), "execution_blocks"),
    )


# Typed refusals of Execute, Resume and a group's Run/Resume before any
# effect: every RunReadiness reason and execution block, and the
# runner's own run refusals. Headless and runner map them to 409, never 5xx.
RUN_REFUSAL_CODES: frozenset[str] = frozenset(
    {
        "cell_latched",
        "component_not_enabled",
        "component_unhealthy",
        "rule_holds",
        "rule_unknown",
        "input_not_fresh",
        "run_in_progress",
        "program_motion_running",
        "manual_operation_in_progress",
        "program_not_executable",
        "cell_admission_pending",
        "execution_host_internal_fault",
        "program_scene_preparation_failed",
        "program_cycle_reset_required",
        "program_end_effector_tcp_unavailable",
        "program_motion_resume_incomplete",
        "io_manual_write_motion_executing",
    }
)

RUN_READINESS_REQUEST_SCHEMA: Final = "manyforge.run_readiness_request.v1"


class RunCycleFacts(TypedDict):
    """What readiness needs from the Program runner's cycle."""

    state: ProgramCycleState
    resume_halt_allowed: bool


@dataclass(frozen=True, slots=True)
class CycleUnknown:
    """No current cycle facts, and the typed reason why."""

    code: Literal[
        "program_control_state_synchronizing",
        "program_control_source_unavailable",
    ]


class RunCycleFactsDTO(BaseModel):
    model_config = ConfigDict(extra="forbid", strict=True)

    state: ProgramCycleState
    resume_halt_allowed: bool


class RunReadinessRequest(BaseModel):
    """The runner's readiness question, with its own current cycle facts."""

    model_config = ConfigDict(extra="forbid", strict=True)

    schema_version: Literal["manyforge.run_readiness_request.v1"]
    program_cycle: RunCycleFactsDTO


def owner_ids(states: Iterable[ComponentState]) -> set[str]:
    """Owners: every component that is some state's `owner_id`."""

    return {state["owner_id"] for state in states if "owner_id" in state}


def manual_operation_resident(execution_control: Mapping[str, Any] | None) -> bool:
    """A manual operation the execution host still holds (``resident``): the
    one C++ read the Manager's readiness also makes (S1.10)."""

    from .native import native_rule

    return native_rule("manual_operation_resident", execution_control)


def run_cycle_facts(cycle: Mapping[str, Any]) -> RunCycleFacts:
    """Readiness's facts from one Program cycle status: the one C++ read the
    Manager's readiness also makes (S1.10)."""

    from .native import native_rule

    # Only what the rule reads crosses (a cycle status carries the whole run).
    return native_rule(
        "run_cycle_facts",
        {"allowed_commands": cycle.get("allowed_commands"), "state": cycle.get("state")},
    )


def run_readiness(
    model: ComponentModel,
    cycle: RunCycleFacts | CycleUnknown,
    *,
    manual_operation_in_progress: bool,
    authoring_allowed: bool,
    program_status: Mapping[str, Any] | None = None,
) -> RunReadiness:
    """Execute/Resume readiness through the one C++ rule the Manager also
    runs (``run_readiness.hpp``, S1.10, OD-416 D3).

    ``cycle`` is the Program runner's cycle facts: supplied by the runner when
    it asks, otherwise taken from the held Program control state (or why
    they are unknown); ``program_status`` the applied-Program status (None:
    unknown). ``authoring_allowed`` is the Kernel's cell admission: while it
    is False and nothing else blocks Execute, the one reason is
    ``cell_admission_pending``; Resume does not depend on it."""

    from .native import native_rule

    return rendered_readiness(native_rule(
        "run_readiness",
        {
            "cell_latch": model.cell_latch,
            "component_states": model.component_states,
            "execution_blocks": model.execution_blocks,
            "program_motion_component_ids": model.program_motion_component_ids,
            "required_signal_ids": model.required_signal_ids,
            "rule_holds": model.rule_holds,
            "signal_samples": model.signal_samples,
        },
        {"unknown": cycle.code} if isinstance(cycle, CycleUnknown) else dict(cycle),
        program_status,
        manual_operation_in_progress,
        authoring_allowed,
    ))


# The ids a readiness reason names (l2.fbs ReadinessReason), rendered as its
# details.
_REASON_IDS: Final = ("component_id", "rule_id", "scope", "component_ids", "signal_id")


def rendered_readiness(readiness: Mapping[str, Any]) -> RunReadiness:
    """RunReadiness as REST, MCP and the control stream carry it: each typed
    reason (code, ids, cause) with its ``message`` rendered from the catalog
    (C19; the one C++ rule renders no text, OD-516 (3.2))."""

    reasons = [
        {
            **reason,
            "message": render_error(
                TypedError(
                    reason["code"],
                    details={key: reason[key] for key in _REASON_IDS if key in reason},
                    cause=typed_error(reason["cause"]) if "cause" in reason else None,
                )
            ),
        }
        for reason in readiness["blocked_reasons"]
    ]
    return {**readiness, "blocked_reasons": reasons}  # type: ignore[typeddict-item]


def enable_all_targets(states: Iterable[ComponentState]) -> list[str]:
    """Enable every prepared non-simulator member and owner-less component.

    Simulators expose `sim_reset` and are controlled explicitly, never by
    Activate-and-execute.
    """

    states = list(states)
    owners = owner_ids(states)
    return [
        state["component_id"]
        for state in states
        if state["lifecycle"] == "prepared"
        and state["component_id"] not in owners
        and "sim_reset" not in state["capabilities"]
    ]


def prepare_all_targets(states: Iterable[ComponentState]) -> list[str]:
    """Prepare all not-prepared or offline non-simulator components.

    Simulators expose `sim_reset` and are controlled explicitly, never by
    Activate-and-execute.
    """

    return [
        state["component_id"]
        for state in states
        if state["lifecycle"] in ("not_prepared", "offline")
        and "sim_reset" not in state["capabilities"]
    ]


def group_action_order(states: Iterable[ComponentState], action: str) -> list[str]:
    """The order of a group action over the cell.

    `prepare` runs each owner before its members, and anything that stops or
    removes (`STOPPING_ACTIONS`) runs the members before their owner; a
    robot controller takes its owner's place in cell order. Other actions, and
    owner-less components, keep cell order.
    """

    states = list(states)
    order = [state["component_id"] for state in states]
    if action != "prepare" and action not in STOPPING_ACTIONS:
        return order
    present = set(order)
    members: dict[str, list[str]] = {}
    for state in states:
        if state.get("owner_id") in present:
            members.setdefault(state["owner_id"], []).append(state["component_id"])
    result: list[str] = []
    for state in states:
        component_id = state["component_id"]
        if state.get("owner_id") in present:
            continue  # placed with its owner
        owned = members.get(component_id, [])
        result.extend(
            [component_id, *owned] if action == "prepare" else [*owned, component_id]
        )
    return result


def owner_stall(state: ComponentState) -> Fault | None:
    """The component's owner-stall fault (``component_owner_stalled``), if it
    reports one. It lasts while the component's owner has not finished an
    internal task, which may be the waited action itself, and no action has it
    as a precondition, so a caller waiting for an action of this component
    ends on it."""

    fault = state.get("fault")
    return fault if fault is not None and fault.get("code") == COMPONENT_OWNER_STALLED else None


def wait_for_action(
    read_states: Callable[[], list[ComponentState]],
    component_id: str,
    action: Action,
    previous: ActionResult | None,
    *,
    poll_seconds: float = 0.1,
    updates: Iterator[None] | None = None,
) -> ActionResult:
    """Wait until the component's action started after ``previous`` finished.

    The coordinator publishes the finished action as ``last_action``; the
    component's adapter bounds the action itself (its lifecycle command
    time), so the wait has no limit of its own. It also ends, ``unknown`` with
    the fault's code, when the component reports the owner-stall fault, whose
    action never finishes. A read that fails (the host is lost) raises.
    """

    started_ns = time.time_ns()
    while True:
        if updates is not None:
            next(updates)
        state = next(
            (row for row in read_states() if row["component_id"] == component_id), None
        )
        if state is None:
            raise HeadlessApiError(
                "component_not_found", f"component {component_id} is not in the cell"
            )
        last = state.get("last_action")
        if "action" not in state and last is not None and last != previous:
            return last
        stalled = owner_stall(state)
        if stalled is not None:
            # The fault as the action's error (ActionError: code, reason,
            # outside text), as the host's ActionErrorValue writes it.
            error: ActionError = {"code": stalled["code"]}
            if "reason" in stalled:
                error["reason"] = stalled["reason"]
            if "external_text" in stalled:
                error["external_text"] = stalled["external_text"]
            return {
                "action": action,
                "outcome": "unknown",
                "error": error,
                "started_at_ns": started_ns,
                "finished_at_ns": time.time_ns(),
            }
        if updates is None:
            # Composer ApplyPorts exposes reads only, without an execution pump.
            time.sleep(poll_seconds)
