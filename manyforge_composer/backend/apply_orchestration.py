"""Server-side Apply orchestration: the one path for Apply,
Load, New and Close, used alike by the GUI, REST and MCP.

For each ``replace``/``remove`` component: ``disable`` → Apply → (``replace``
and ``add``) ``prepare``. Deployment Apply also prepares retained components
whose host launch was rebuilt after exit or an ended controller load.
Load disables enabled or partially active retained components too. A kept Disable failure
prevents installation. Load tries Prepare on faulted rows without Recover.
Affected components are prepared, never enabled. Robot controllers: owners are
prepared before their members, and members are disabled first. Each step
waits for the component's ``last_action`` (its adapter bounds the action; the
wait has no limit of its own) or its owner-stall fault, which ends the step
``component_owner_stalled``. One Apply at a time. Refused
while a Program run's motion is executing or stopping; a finished run awaiting
Reset, or a run with all its motion held, is reset first; allowed
during a cell latch. Each step's failure is reported on its row.
The Apply then ends ``failed`` without retry or rollback.
"""

from __future__ import annotations

from collections.abc import Callable, Iterator
from contextlib import contextmanager
from contextvars import ContextVar, copy_context
from copy import deepcopy
from dataclasses import dataclass, field
import json
import threading
from collections.abc import Mapping
from typing import Any, Protocol

from manyforge_headless_api.component_model import (
    ActionResult,
    ComponentState,
    wait_for_action,
)
from manyforge_headless_api.command_rows import CommandRowTable
from manyforge_headless_api.error_render import render_error, typed_error

from .command_records import CommandRecords
from .deployment_intent import effective_machine_lanes

# The Runner cycle state in which no Program run is in progress.
_IDLE_CYCLE_STATE = "idle_after_reset"
# A finished run awaiting Reset: the Apply resets it itself.
_FINISHED_CYCLE_STATE = "terminal_awaiting_reset"
# A run whose motion is all held (``run_held``) is reset alike.
_RUNNING_CYCLE_STATE = "running"
_APPLY_SLOT = threading.Lock()


class ApplyRefused(Exception):
    """Refused before any effect (HTTP 409)."""

    def __init__(
        self, code: str, message: str, details: dict[str, str] | None = None
    ) -> None:
        super().__init__(message)
        self.code = code
        # The refusal's structured details (e.g. the busy component), if any.
        self.details = details


class ApplyStepFailed(Exception):
    """A step failed after the Apply started; the Apply ends `failed`."""

    def __init__(
        self,
        code: str,
        message: str,
        component_id: str | None = None,
        *,
        before_effect: bool = False,
        error: Mapping[str, Any] | None = None,
    ) -> None:
        super().__init__(message)
        self.code = code
        # The owner's typed error whole (code, reason, details, producer,
        # cause, external_text) the failure was made from, if it has one: the
        # row's end carries it as it is.
        self.error = None if error is None else deepcopy(dict(error))
        # The component the failure names, if any: reported on its row.
        self.component_id = component_id
        # The owner stated that this failure made no configuration, runtime,
        # component or Scene change (a Manager ``failed`` terminal whose
        # failure has ``effect_boundary: before_effect``).
        self.before_effect = before_effect


@contextmanager
def one_apply_at_a_time() -> Iterator[None]:
    """Hold the one Apply slot (Apply, Revert, Load, New, Close)."""

    if not _APPLY_SLOT.acquire(blocking=False):
        raise ApplyRefused(
            "apply_in_progress", "Another Apply, Load or New is in progress"
        )
    try:
        yield
    finally:
        _APPLY_SLOT.release()


@dataclass(frozen=True, slots=True)
class ComponentImpact:
    component_id: str
    disposition: str  # add | remove | replace | retain
    reasons: tuple[str, ...]
    lane: dict[str, str] | None = None


@dataclass(frozen=True, slots=True)
class Preview:
    """The Manager's impact of one candidate, as the Preview shows it."""

    components: tuple[ComponentImpact, ...]
    program: dict[str, Any] = field(
        default_factory=lambda: {
            "executable": True,
            "unresolved_references": [],
            "affected_nodes": [],
            "affected_execution_groups": [],
        }
    )
    attachment_changed_components: tuple[str, ...] = ()
    detached_components: tuple[str, ...] = ()
    # The cell collision rules the Apply adds, removes or changes (their
    # authored row or their resolved members), as the Manager lists them:
    # ``{rule_id, change, now, was}``.
    collision_rules: tuple[dict[str, Any], ...] = ()
    # Depth rules and trip depths that select a mesh that is not closed
    # (OD-363), as the Manager reports them; a report, not a confirmation:
    # ``{code, collision_rule_id | signal_id, member, mesh_uri}``.
    mesh_depth_reports: tuple[dict[str, Any], ...] = ()

    def collision_rule_ids(self) -> list[str]:
        """The ids of the rules the Apply changes, which it must confirm."""

        return [str(row["rule_id"]) for row in self.collision_rules]


COLLISION_RULE_CONFIRMATION_REQUIRED = "collision_rule_confirmation_required"


def unconfirmed_collision_rules(
    preview: Preview, confirmed: list[str] | None
) -> list[str]:
    """The changed rules of ``preview`` that ``confirmed`` leaves out.

    ``None`` is a caller that is itself the confirmation (a Scenario Load):
    nothing is left out.
    """

    if confirmed is None:
        return []
    return [rule_id for rule_id in preview.collision_rule_ids() if rule_id not in confirmed]


class ApplyPorts(Protocol):
    def cycle_state(self) -> str | None: ...

    def run_held(self) -> bool:
        """The running run has all its motion stopped and held, nothing can
        start (the published held-run rule)."""

    def manual_operations_settled(self) -> bool:
        """Every manual operation is affirmatively settled (the held-run
        rule's manual part): no manual move executes or is being stopped."""

    def reset_cycle(self) -> None:
        """Reset the finished or held run and return once the cycle is idle
        (raise :class:`ApplyStepFailed` otherwise)."""

    def preview(self) -> Preview: ...

    def components(self) -> list[ComponentState]: ...

    def component_action(self, component_id: str, action: str) -> None: ...

    def apply(self) -> None:
        """Submit the Manager Apply and return once it is terminal and
        succeeded (raise :class:`ApplyStepFailed` otherwise)."""


def candidate_preview(
    response: dict[str, Any] | None,
    *,
    draft: dict[str, Any] | None = None,
    applied: dict[str, Any] | None = None,
) -> Preview:
    """The Preview of a Manager candidate preview (its ``impact``)."""

    impact = response.get("impact") if isinstance(response, dict) else None
    impact = impact if isinstance(impact, dict) else {}
    rows = impact.get("components")
    program = impact.get("program") if isinstance(impact.get("program"), dict) else {}
    outcome = program.get("non_executable")
    outcome = outcome if isinstance(outcome, dict) else {}

    before = effective_machine_lanes(applied)
    after = effective_machine_lanes(draft)
    lane_changes = {
        component_id: {"from": before[component_id], "to": lane}
        for component_id, lane in after.items()
        if component_id in before and before[component_id] != lane
    }
    return Preview(
        components=tuple(
            ComponentImpact(
                component_id=str(row["controllable_component_id"]),
                disposition=str(row["disposition"]),
                reasons=tuple(str(reason) for reason in row.get("replacement_reasons") or ()),
                lane=lane_changes.get(str(row["controllable_component_id"])),
            )
            for row in rows or ()
            if isinstance(row, dict)
        ),
        program={
            "executable": program.get("executable") is not False,
            "unresolved_references": [
                deepcopy(row)
                for row in outcome.get("unresolved_targets") or ()
                if isinstance(row, dict)
            ],
            "affected_nodes": list(outcome.get("affected_nodes") or ()),
            "affected_execution_groups": list(
                outcome.get("affected_execution_groups") or ()
            ),
        },
        attachment_changed_components=tuple(
            impact.get("attachment_changed_components") or ()
        ),
        detached_components=tuple(impact.get("detached_components") or ()),
        collision_rules=tuple(
            deepcopy(row)
            for row in impact.get("collision_rules") or ()
            if isinstance(row, dict)
        ),
        mesh_depth_reports=tuple(
            deepcopy(row)
            for row in impact.get("mesh_depth_reports") or ()
            if isinstance(row, dict)
        ),
    )


def preview_view(
    preview: Preview, scope: dict[str, Any], states: list[ComponentState] | None = None
) -> dict[str, Any]:
    """`POST /api/deployment/preview` response.

    ``scope`` is the activation input the Preview was computed from; the GUI
    sends it back with the Apply, which is refused when the input changed.
    """

    restarting = _restart_candidates(states or [])
    return {
        "components": [
            {
                "component_id": row.component_id,
                "disposition": row.disposition,
                "reasons": list(row.reasons),
                "restarts": row.disposition == "replace"
                or (row.disposition == "retain" and row.component_id in restarting),
                **({"lane": row.lane} if row.lane is not None else {}),
            }
            for row in preview.components
        ],
        "scope": scope,
        "program": dict(preview.program),
        "attachment_changed_components": list(preview.attachment_changed_components),
        "detached_components": list(preview.detached_components),
        # The Apply sends these rule ids back in ``confirmed_collision_rule_ids``.
        "collision_rules": [deepcopy(row) for row in preview.collision_rules],
        "mesh_depth_reports": [deepcopy(row) for row in preview.mesh_depth_reports],
    }


def require_no_run(ports: ApplyPorts) -> bool:
    """Refuse while a run's motion is executing or stopping; True when a
    finished or held run is to be Reset first."""

    state = ports.cycle_state()
    if state == _FINISHED_CYCLE_STATE or (
        state == _RUNNING_CYCLE_STATE and ports.run_held()
    ):
        return True
    if state != _IDLE_CYCLE_STATE:
        raise ApplyRefused(
            "apply_refused_run_in_progress",
            "A Program run is in progress; Reset it before Apply",
        )
    return False


def require_no_motion(ports: ApplyPorts) -> None:
    """New's own check, before it releases or changes anything: refused while
    a Program run's motion is executing or stopping (:func:`require_no_run`)
    or a manual move is executing or being stopped. The operator stops motion
    first (maintainer, 2026-11-13). Then no component action may be running
    (:func:`require_no_component_action`)."""

    require_no_run(ports)
    if not ports.manual_operations_settled():
        raise ApplyRefused(
            "authoring_not_ready",
            "A manual move is still in progress, or ended on a fault and needs Reset operation "
            "in Robot control",
        )
    require_no_component_action(ports)


def require_no_component_action(ports: ApplyPorts) -> None:
    """New (and Load's New step) is refused, before it releases or disables
    anything, while any component has an action running (OD-194): with the
    host's own code and details, naming the first busy component."""

    for row in ports.components():
        running = row.get("action")
        if running is not None:
            raise ApplyRefused(
                "component_action_in_progress",
                "Another action of this component is still running",
                {"component_id": row["component_id"], "action": running["action"]},
            )


def _run_action(
    ports: ApplyPorts,
    states: list[ComponentState],
    component_id: str,
    action: str,
) -> None:
    previous: ActionResult | None = next(
        (row.get("last_action") for row in states if row["component_id"] == component_id),
        None,
    )
    ports.component_action(component_id, action)
    result = wait_for_action(
        ports.components,
        component_id,
        action,  # type: ignore[arg-type]
        previous,
    )
    if result["outcome"] != "succeeded":
        error = result.get("error")
        # The action's typed error (ActionError: no text of its own, OD-518
        # D-C4), its text rendered from the catalog here.
        raise ApplyStepFailed(
            error["code"] if error else "component_action_outcome_unknown",
            render_error(typed_error(error))
            if error
            else f"{action} of {component_id} ended {result['outcome']}",
            error=error,
        )


def _restart_candidates(states: list[ComponentState]) -> set[str]:
    """Runtime restart is independent of the Manager's identity delta.

    An arm and its robot controller share a launch. An owner fault can
    mask the member's exit as owner_unavailable. Other members have their
    own lifetimes. Only the host knows which launches it replaces. The
    same exit fault on an adapter-managed process does not imply a restart.
    """
    restarting = {
        row["component_id"]
        for row in states
        if row.get("launch_restart_required")
    }
    for row in states:
        if row.get("role") == "arm" and "owner_id" in row:
            owner, member = row["owner_id"], row["component_id"]
            if owner in restarting or member in restarting:
                restarting.update((owner, member))
    return restarting


def _simulator(state: ComponentState) -> bool:
    """A simulator (`sim_reset`, OD-427): the operator and the Program's
    simulation nodes control it, never an Apply (OD-413: an unreachable one
    never blocks Load)."""

    return "sim_reset" in state.get("capabilities", ())


def _needs_disable(state: ComponentState) -> bool:
    reason = state.get("reason")
    return not _simulator(state) and (
        state["lifecycle"] == "enabled"
        or (reason is not None and reason["code"] == "ros2_control_partial_activation")
    )


def _members_last(states: list[ComponentState]) -> list[ComponentState]:
    """Cell order with every robot controller member (`owner_id`) after the rest."""

    return sorted(states, key=lambda state: bool(state.get("owner_id")))


def run_apply(
    ports: ApplyPorts,
    *,
    error_code: Callable[[Exception], tuple[str, str] | None] = lambda _e: None,
    confirmed_collision_rule_ids: list[str] | None = None,
    load: bool = False,
) -> dict[str, Any]:
    """Run one orchestrated Apply and return its ApplyResult.

    Every step is tried and each failure is reported on its component's row:
    no rollback, no retry. A component that must leave but is still
    ``enabled`` after the disable phase without a failed Disable in this Apply
    would be refused by the host, so the Apply isn't submitted; one whose
    Disable failed is stopped by the host's Apply (the failure stays on
    its row). Once installed, the Apply stays; every arriving
    component (added, replaced, or retained whose failed launch the Apply
    started again) is prepared, owners before members, and a member whose owner's
    prepare failed is reported ``owner_not_prepared`` without being tried. A
    simulator (``sim_reset``) is neither disabled nor prepared: its state is
    the simulator's own (OD-427, OD-413).
    ``error`` is the first failure. ``error_code`` maps a port's own exception
    to ``(code, message)``; an exception it doesn't map propagates. Removed
    components carry no ``lifecycle_after``. A finished or held run is Reset
    before the Preview; a failed Reset ends the Apply with no component rows.
    ``load`` (Scenario Load, one Apply of the differences, OD-488 (28)):
    every enabled or partially active component is disabled first,
    and every component that stays is prepared. A kept component's failed
    Disable or remaining enabled prevents installation (OD-599).
    A Preview that changes collision rules ``confirmed_collision_rule_ids``
    does not name ends the Apply ``collision_rule_confirmation_required``
    before any component step (``None``: the caller is the confirmation).
    """

    def failed(failure: Exception) -> dict[str, str]:
        if isinstance(failure, ApplyStepFailed):
            return {"code": failure.code, "message": str(failure)}
        mapped = error_code(failure)
        if mapped is None:
            raise failure
        return {"code": mapped[0], "message": mapped[1]}

    # The Preview prepares the candidate, which the authoring admission
    # allows only once the cycle is idle again: a finished or held run is
    # Reset first. A momentarily closed admission (it reopens a moment after
    # a Reset) is waited for by the preparation itself (Headless).
    try:
        reset_first = require_no_run(ports)
        # Every check that refuses before any effect has passed (OD-214).
        apply_accepted()
        if reset_first:
            apply_step("resetting_cycle")
            ports.reset_cycle()
    except ApplyRefused:
        raise
    except Exception as failure:  # noqa: BLE001 - the Apply's result
        error = failed(failure)
        command = apply_command()
        if command is not None and isinstance(failure, ApplyStepFailed):
            command.error = failure.error
        return {"outcome": "failed", "components": [], "error": error}
    apply_step("previewing")
    preview = ports.preview()
    unconfirmed = unconfirmed_collision_rules(preview, confirmed_collision_rule_ids)
    if unconfirmed:
        return {
            "outcome": "failed",
            "components": [],
            "error": {
                "code": COLLISION_RULE_CONFIRMATION_REQUIRED,
                "message": "Confirm the collision rule changes of the Preview first: "
                + ", ".join(unconfirmed),
            },
        }
    rows = preview.components
    disposition = {row.component_id: row.disposition for row in rows}
    errors: dict[str, dict[str, str]] = {}
    first: list[dict[str, str]] = []

    def record(
        component_id: str | None, error: dict[str, str], failure: Exception | None = None
    ) -> None:
        if component_id is not None:
            errors[component_id] = error
        if not first:
            first.append(error)
            command = apply_command()
            if command is not None and isinstance(failure, ApplyStepFailed):
                # The first failure's owner error, whole, for the row's end.
                command.error = failure.error

    def step(states: list[ComponentState], component_id: str, action: str) -> bool:
        apply_step(
            "disabling" if action == "disable" else "preparing_components",
            {"status": "component_action", "component_id": component_id},
        )
        try:
            _run_action(ports, states, component_id, action)
            return True
        except Exception as failure:  # noqa: BLE001 - reported on the row
            record(component_id, failed(failure), failure)
            return False

    installed = False
    try:
        states = ports.components()
        leaving = {
            row.component_id for row in rows if row.disposition in ("replace", "remove")
        }
        attempted: set[str] = set()
        kept_disable_failed = False
        for state in reversed(_members_last(states)):
            if ((load or state["component_id"] in leaving)
                    and _needs_disable(state)):
                attempted.add(state["component_id"])
                if not step(states, state["component_id"], "disable"):
                    if load and disposition.get(state["component_id"]) == "retain":
                        kept_disable_failed = True
                states = ports.components()

        def disable_failed(state: ComponentState) -> bool:
            # This Apply's Disable ended `failed`, nothing runs and it isn't
            # moving: the host stops that component like a dead one
            # (host_detail::LeavingComponentRefusesApply).
            last = state.get("last_action") or {}
            return (
                state["component_id"] in attempted
                and not state.get("action")
                and state.get("activity") != "busy"
                and last.get("action") == "disable"
                and last.get("outcome") == "failed"
            )

        still_active = [
            state
            for state in states
            if _needs_disable(state)
            and (
                (state["component_id"] in leaving and not disable_failed(state))
                or (load and disposition.get(state["component_id"]) == "retain")
            )
        ]
        if still_active or kept_disable_failed:
            for state in still_active:
                component_id = state["component_id"]
                if component_id not in errors:
                    status = "enabled" if state["lifecycle"] == "enabled" else "partially active"
                    record(component_id, {
                        "code": "apply_requires_inactive_component",
                        "message": f"{component_id} is still {status}",
                    })
        else:
            # Compare the live observations on either side of Apply. Only
            # a cleared launch failure indicates a retained row was rebuilt.
            restarting = _restart_candidates(states)
            apply_step("applying")
            ports.apply()
            installed = True
            states = ports.components()
            arriving = {
                row.component_id for row in rows
                if row.disposition in (("replace", "add", "retain") if load else ("replace", "add"))
            } | {
                component_id
                for component_id in restarting - _restart_candidates(states)
                if disposition.get(component_id) == "retain"
            }
            unprepared_owners: set[str] = set()
            for state in _members_last(states):
                component_id = state["component_id"]
                if component_id not in arriving or _simulator(state) or state["lifecycle"] in (
                    "prepared",
                    "enabled",
                ):
                    continue
                owner = state.get("owner_id")
                if owner in unprepared_owners:
                    record(component_id, {
                        "code": "owner_not_prepared",
                        "message": f"{component_id} wasn't prepared: its robot controller "
                        f"{owner} didn't prepare",
                    })
                    continue
                if not step(states, component_id, "prepare"):
                    unprepared_owners.add(component_id)
                states = ports.components()
    except Exception as failure:  # noqa: BLE001 - Manager step
        named = getattr(failure, "component_id", None)
        record(named if named in disposition else None, failed(failure), failure)
    lifecycle = {state["component_id"]: state["lifecycle"] for state in ports.components()}
    components: list[dict[str, Any]] = []
    for impact in rows:
        component_id, kind = impact.component_id, impact.disposition
        row: dict[str, Any] = {"component_id": component_id, "disposition": kind}
        if installed and impact.lane is not None:
            row["lane"] = impact.lane
        if kind != "remove" and component_id in lifecycle:
            row["lifecycle_after"] = lifecycle[component_id]
        if component_id in errors:
            row["error"] = errors[component_id]
        components.append(row)
    result: dict[str, Any] = {
        "outcome": "failed" if first else "succeeded",
        "components": components,
    }
    if first:
        result["error"] = first[0]
    return result




def _apply_terminal(result: Any) -> dict[str, Any]:
    """The History view of a route's result: an ApplyResult, or a Program
    Apply/Revert response (``applied`` now, or ``accepted`` by the Manager)."""

    body = result
    if hasattr(result, "body") and hasattr(result, "status_code"):
        body = json.loads(bytes(result.body))
    body = body if isinstance(body, dict) else {}
    if "outcome" in body:
        return {key: body[key] for key in ("outcome", "error", "components") if key in body}
    status = body.get("status")
    return {"outcome": "succeeded" if status == "applied" else "accepted"}


_TYPED_ERROR_MEMBERS = ("reason", "producer", "details", "cause", "external_text", "reference")


def _typed_members(error: dict[str, Any]) -> dict[str, Any]:
    """The typed members of an error (History records no message: its text
    is rendered from the catalog where it is shown). Composer has no writer:
    the Apply's record (Headless) keeps the error whole, under the reference
    a writer already gave it or Headless's own (OD-549 (4))."""

    return {key: error[key] for key in _TYPED_ERROR_MEMBERS if key in error}


def _apply_failure(error: Exception) -> dict[str, Any]:
    detail = getattr(error, "detail", None)
    if not isinstance(detail, dict):
        # A typed carrier (HeadlessClientError, HeadlessApiError ...): its members.
        detail = {
            name: getattr(error, name)
            for name in _TYPED_ERROR_MEMBERS
            if getattr(error, name, None) is not None
        }
    code = detail.get("code") or getattr(error, "code", None) or "composer_internal_failure"
    status = getattr(error, "status_code", 500)
    return {
        # Refused before any effect (4xx) or failed while running (5xx).
        "outcome": "refused" if isinstance(status, int) and status < 500 else "failed",
        "error": {"code": str(code), **_typed_members(detail)},
    }


# OD-214: Apply, Load, New and Revert answer at acceptance; their row
# carries the step and the end.
APPLY_COMMAND_REPLY_SCHEMA = "manyforge.apply_command_reply.v1"
# Bound of the component rows an ended row carries (as History).
_MAXIMUM_ROW_COMPONENTS = 256
_INTERRUPTED_CODE = "component_action_interrupted_by_stop"


class ApplyCommand:
    """The progress of the one Apply command run in this thread.

    It is accepted once its before-effect checks passed (:func:`apply_accepted`,
    called where the first effect follows); until then it has no row in
    progress. Steps and their sources are published on its row.
    """

    def __init__(self, rows: CommandRowTable, kind: str, request_key: str) -> None:
        self._rows = rows
        self.kind = kind
        self.request_key = request_key
        self.accepted = False
        # Set at acceptance, or at the end of a command never accepted.
        self.decided = threading.Event()
        self.effect_unknown = False
        # The Manager's own record of this Apply keeps the failure.
        self.manager_recorded = False
        # The first failure's typed error whole, when its owner sent one.
        self.error: dict[str, Any] | None = None
        self._step: str | None = None
        # The step it was at, for its record.
        self.last_step: str | None = None

    def accept(self) -> None:
        if self.accepted:
            return
        self._rows.accept(
            self.kind, self.request_key, step=None, step_source=None,
            components=None,
        )
        self._step = None
        self.accepted = True
        self.decided.set()

    def step(self, token: str, source: dict[str, Any] | None = None) -> None:
        if not self.accepted:
            return
        self._step = self.last_step = token
        self._rows.step(self.request_key, token, step_source=deepcopy(source))

    def step_source(self, token: str, source: dict[str, Any]) -> None:
        if self.accepted and self._step == token:
            self._rows.update(self.request_key, step_source=deepcopy(source))


_COMMAND: ContextVar[ApplyCommand | None] = ContextVar(
    "manyforge_apply_command", default=None
)


def apply_command() -> ApplyCommand | None:
    """The Apply command of this thread, if one runs (none in a Preview)."""

    return _COMMAND.get()


def apply_accepted() -> None:
    """The command's before-effect checks passed: answer its caller now."""

    command = _COMMAND.get()
    if command is not None:
        command.accept()


def apply_step(token: str, source: dict[str, Any] | None = None) -> None:
    command = _COMMAND.get()
    if command is not None:
        command.step(token, source)


def apply_step_source(token: str, source: dict[str, Any]) -> None:
    """Name the status of the current step ``token`` once it is known."""

    command = _COMMAND.get()
    if command is not None:
        command.step_source(token, source)


def apply_recorded_by_manager() -> None:
    """The failure that ends this command is the Manager's Apply's own end:
    its History record has the error, the caller and the documents."""

    command = _COMMAND.get()
    if command is not None:
        command.manager_recorded = True


def apply_effect_unknown() -> None:
    """The Manager's Apply ended ``unknown_effect``: a failed end is unknown."""

    command = _COMMAND.get()
    if command is not None:
        command.effect_unknown = True


def apply_command_reply(row: dict[str, Any]) -> dict[str, Any]:
    return {"schema_version": APPLY_COMMAND_REPLY_SCHEMA, "command": row}


_ROW_ERROR_MEMBERS = ("reason", "cause", "external_text", "reference")


def _row_error(source: Any, code: str | None = None) -> dict[str, Any]:
    """One typed error whole as a row's end carries it (LinkError: ``code``,
    ``details``, ``producer`` and, when set, ``reason``, ``cause``,
    ``external_text``; no text). ``source`` is the error's members as a
    mapping; the producer is the raising owner's, else Composer's."""

    def member(name: str) -> Any:
        return source.get(name) if isinstance(source, dict) else None

    # The details are the error's own; an HTTP refusal of a Draft session or a
    # Scenario artifact names them `context`.
    details = member("details")
    if not isinstance(details, dict):
        details = member("context")
    error: dict[str, Any] = {
        "code": code or str(member("code") or "composer_internal_failure"),
        "details": deepcopy(details) if isinstance(details, dict) else {},
        "producer": member("producer") or _ROW_PRODUCER,
    }
    for name in _ROW_ERROR_MEMBERS:
        if member(name) is not None:
            error[name] = deepcopy(member(name))
    return error


def _exception_members(error: BaseException) -> dict[str, Any]:
    """The typed members of a raised error: its ``detail`` object (an HTTP
    error) or its own attributes (a typed carrier)."""

    if isinstance(error, ApplyStepFailed) and error.error is not None:
        return error.error
    detail = getattr(error, "detail", None)
    if isinstance(detail, dict):
        return detail
    return {
        name: getattr(error, name, None)
        for name in ("code", "details", "producer", *_ROW_ERROR_MEMBERS)
    }


def _row_end(
    terminal: dict[str, Any], error: Any, effect_unknown: bool
) -> tuple[str, dict[str, Any] | None, list[Any] | None]:
    """A History terminal as a row's ``(outcome, error, components)`` (§3.1).
    ``error`` holds the typed members of the failure when it was raised; a
    route's own result carries them in its terminal."""

    outcome = terminal.get("outcome")
    components = terminal.get("components")
    kept = deepcopy(components[:_MAXIMUM_ROW_COMPONENTS]) if isinstance(components, list) else None
    if outcome in ("succeeded", "accepted"):
        # A Program Apply/Revert ends once the Manager accepted its Apply
        # (History: `accepted`); the ended row's `step_source` names that
        # Manager Apply.
        return "succeeded", None, kept
    members = error if isinstance(error, dict) else terminal.get("error")
    whole = _row_error(members)
    code = str((terminal.get("error") or {}).get("code") or whole["code"])
    if outcome == "refused":
        return "refused", whole, kept
    if code == _INTERRUPTED_CODE:
        return "interrupted", whole, kept
    if effect_unknown:
        return "unknown", whole, kept
    return "failed", whole, kept


_UNTYPED_CODE = "program_runtime_control_outcome_unknown"
_ROW_PRODUCER = "composer"


def _typed(error: BaseException) -> bool:
    """Whether a failure carries its typed code (else its effect is unknown)."""

    detail = getattr(error, "detail", None)
    code = detail.get("code") if isinstance(detail, dict) else getattr(error, "code", None)
    return isinstance(code, str) and bool(code)


def _untyped_error(kind: str, error: BaseException) -> dict[str, Any]:
    return _row_error({
        "code": _UNTYPED_CODE,
        "details": {"command_kind": kind, "cause_code": type(error).__name__},
    })


class ApplyCommands:
    """The Apply-level rows (OD-214) of the one Apply slot, in memory.

    Each Apply, Revert, Load and New is run by :meth:`run` in a thread of its
    own; its caller is answered once it is accepted (or refused) with
    ``manyforge.apply_command_reply.v1``. The row ends when the run ends; one
    that did not succeed is recorded in History then (``records``), unless
    the Manager's own Apply record has the failure. A success is that record.
    """

    def __init__(self, records: CommandRecords | None = None) -> None:
        self._records = records
        self.rows = CommandRowTable()
        self._lock = threading.Lock()
        # The refusal replied for each kept refused row (replayed as is).
        self._refusals: dict[str, BaseException] = {}
        # The thread of the command run last (one Apply slot).
        self._worker: tuple[str, threading.Thread] | None = None

    def set_observer(self, observer: Callable[[], None] | None) -> None:
        self.rows.set_observer(observer)

    def snapshot(self) -> dict[str, Any]:
        return self.rows.snapshot()

    def _record(
        self, command: ApplyCommand, outcome: str, error: dict[str, Any] | None,
        facts: Callable[[], dict[str, Any]] | None,
    ) -> None:
        if self._records is None or outcome == "succeeded" or command.manager_recorded:
            return
        about: dict[str, Any] = {}
        if facts is not None:
            try:
                about = facts()
            except Exception:  # noqa: BLE001 - the record is kept without them
                pass
        self._records.command(
            command.kind, "failed" if outcome == "interrupted" else outcome, error,
            step=command.last_step, **about,
        )

    def _refused(self, command: ApplyCommand, error: BaseException) -> None:
        if _typed(error):
            self.rows.refuse(
                command.kind,
                command.request_key,
                _row_error(_exception_members(error)),
                step_source=None,
                components=None,
            )
        else:
            # An untyped failure before acceptance: unknown, with no step.
            self.rows.refuse(
                command.kind,
                command.request_key,
                _untyped_error(command.kind, error),
                outcome="unknown",
                step_source=None,
                components=None,
            )
        kept = {
            row["request_key"] for row in self.rows.snapshot()["ended"]
        }
        with self._lock:
            self._refusals[command.request_key] = error
            for key in tuple(self._refusals):
                if key not in kept:
                    del self._refusals[key]

    def run(
        self, apply_kind: str, request_key: str, run: Callable[[], Any],
        facts: Callable[[], dict[str, Any]] | None = None,
    ) -> dict[str, Any]:
        """``facts``: what the command is about (scenario, path), for its record."""

        kept = self.rows.find(request_key)
        if kept is not None:
            # The same request again: its row as it now stands, nothing runs;
            # a request refused at once gets its refusal again.
            with self._lock:
                refusal = self._refusals.get(request_key)
            if kept["accepted_at_ns"] is None and refusal is not None:
                raise refusal
            return apply_command_reply(kept)
        command = ApplyCommand(self.rows, apply_kind, request_key)
        failure: list[BaseException] = []

        def end(
            outcome: str, error: dict[str, Any] | None, components: list[Any] | None
        ) -> None:
            self.rows.end(
                request_key, outcome, error,  # type: ignore[arg-type]
                components=components,
            )
            self._record(command, outcome, error, facts)

        def worker() -> None:
            _COMMAND.set(command)
            try:
                result = run()
            except BaseException as error:  # noqa: BLE001 - the row's end
                if command.accepted and not _typed(error):
                    end("unknown", _untyped_error(apply_kind, error), None)
                elif command.accepted:
                    end(*_row_end(
                        _apply_failure(error), _exception_members(error),
                        command.effect_unknown,
                    ))
                else:
                    failure.append(error)
                    self._refused(command, error)
                    if _typed(error):
                        self._record(
                            command, "refused", _row_error(_exception_members(error)), facts)
                    else:
                        self._record(
                            command, "unknown", _untyped_error(apply_kind, error), facts)
                if not isinstance(error, Exception):
                    raise
            else:
                command.accept()
                end(*_row_end(
                    _apply_terminal(result), command.error, command.effect_unknown
                ))
            finally:
                command.decided.set()

        # The worker runs in the request's context: its outbound headers name
        # the caller (transport, client address) the Manager records.
        context = copy_context()
        thread = threading.Thread(
            target=context.run, args=(worker,), name=f"manyforge_{apply_kind}",
            daemon=True,
        )
        with self._lock:
            self._worker = (request_key, thread)
        thread.start()
        command.decided.wait()
        if failure:
            raise failure[0]
        row = self.rows.find(request_key)
        assert row is not None
        return apply_command_reply(row)

    def ended_row(self, request_key: str) -> dict[str, Any] | None:
        """The row of this key once its command ended (an in-process caller
        that acts on the end, the startup Load)."""

        with self._lock:
            worker = self._worker
        if worker is not None and worker[0] == request_key:
            worker[1].join()
        return self.rows.find(request_key)
