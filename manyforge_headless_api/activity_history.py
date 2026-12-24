"""History records of component actions, Apply and Program Reset terminals,
Program node attempts, scene changes, operator commands and manual output
writes.

One event per finished component action (whoever asked for it), one per
Scenario Load / New, Deployment Apply / Revert and Program Apply / Revert
terminal, one per Program Reset terminal (OD-305), one per finished Program
node attempt, one per scene change made outside a Program node
(OD-375, OD-378), one per operator command at its answer (a run of identical
refusals is its first and one closing row with the count) and one per manual
output write. Each record
carries the typed outcome and the typed error (code, reason, typed details,
typed cause, external text; no text: the History list renders its line from
the typed members at presentation, OD-516 (3.7)). A record built while a
request is served may name its caller (request id, transport, request key,
source label, principal). The native historian validates the record and
stores it in the existing bounded History (no store of its own).
"""

from __future__ import annotations

from collections.abc import Iterator, Mapping
from contextlib import contextmanager
from contextvars import ContextVar, Token
import ipaddress
import json
import logging
import math
from threading import Condition, Lock, Timer
import time
from typing import Any, Callable, Final
import unicodedata

from .control_protocol import is_stop_command
from .error_render import cut_to_ceiling
from .execution_control import ExecutionControlBusyError
from .identity import format_request_key, http_request_key, websocket_request_key

# The version the native History check accepts (history_records.hpp
# kActivityEventSchemaVersion, OD-510 (5): one bump for all 0.5.0 rows).
SCHEMA_VERSION: Final = "manyforge.activity_event.v5"
APPLY_KINDS: Final = frozenset({
    "scenario_load", "scenario_new", "deployment_apply", "deployment_revert",
    "program_apply", "program_revert",
})
PROGRAM_RESET_OUTCOMES: Final = frozenset({"succeeded", "refused", "failed", "unknown"})
SCENE_CHANGE_OUTCOMES: Final = frozenset({"succeeded", "refused", "failed", "unknown"})
SCENE_CHANGE_FIELDS: Final = (
    "scene_resource_id", "source_label", "principal_id", "duration_ms",
    "scene_revision_id", "manager_start_id", "sequence",
)
# The host's `component_action_interrupted_by_stop` failure reads as interrupted.
INTERRUPTED_CODE: Final = "component_action_interrupted_by_stop"
# The one History caller (OD-591 Q-10): the request's id and key, its source
# label, transport (http, ws or mcp; mcp is an AI assistant or other MCP
# client), assurance, principal and client address, each when known.
CALLER_FIELDS: Final = (
    "request_id", "request_key", "source_label", "transport", "assurance",
    "principal_id", "client_address",
)
COMMAND_OUTCOMES: Final = frozenset({"succeeded", "accepted", "refused", "failed", "unknown"})
IO_OUTPUT_OUTCOMES: Final = frozenset({"succeeded", "refused", "failed", "unknown"})
# A run: the identical refusals (same command, code and caller) of a command,
# or the accepted runtime scale changes of one caller, each within this time
# of the one before. Its first is written at once, the others are counted and
# written as one row when the run ends.
COMMAND_REPEAT_WINDOW_NS: Final = 10_000_000_000
# At most this many runs are open at once (memory only); the oldest is ended
# first.
MAXIMUM_COUNTED_REFUSALS: Final = 128
# The History name of each control command kind.
CONTROL_COMMAND_NAMES: Final = {
    "program_run": "execute",
    "program_motion_start": "motion_start",
    "program_motion_stop": "motion_stop",
    "program_motion_resume": "resume",
    "program_reset": "program_reset",
    "program_resume_halt": "resume_halt",
    "program_discard_halt": "discard_halt",
    "program_runtime_blackboard_write": "blackboard_write",
    "program_manual_result_stage": "manual_result_stage",
    "program_manual_handover": "manual_handover",
    "operation_start": "operation_start",
    "operation_stop": "stop",
    "operation_reset": "operation_reset",
    "stop_all": "stop_all",
    "halt": "halt",
    "execution_recovery": "recovery_action",
    "runtime_scale": "runtime_scale",
}
# The command name of each recognized Stop route.
STOP_ROUTE_COMMANDS: Final = {
    "/api/execution/stops": "stop",
    "/api/execution/stop-all": "stop_all",
    "/api/execution/halt": "halt",
}
# The typed error's members a record keeps (history_records.cpp, the v5
# error): strings, then objects (the code's details, the cause, the outside
# text, the reference to the record that keeps the error whole).
_ERROR_STRINGS: Final = ("code", "reason", "producer", "vendor_code")
_ERROR_OBJECTS: Final = ("details", "cause", "external_text", "reference")
_SAFE_INTEGER: Final = 9_007_199_254_740_991
_LOGGER = logging.getLogger(__name__)
# The request being served (Headless's HTTP middleware or control session):
# its id, transport and client address. Background threads run without it, so
# what they record names no request; the execution-control lanes carry it.
_REQUEST_CALLER: ContextVar[dict[str, str] | None] = ContextVar(
    "manyforge_activity_request_caller", default=None
)


_TEXT_BYTES: Final = 2048


def _bounded(value: Any, limit: int = _TEXT_BYTES) -> str:
    return str(value).encode("utf-8")[:limit].decode("utf-8", errors="ignore")


def _error(error: Any) -> dict[str, Any] | None:
    """A typed error as History keeps it, whole (OD-547 (1)): code, reason,
    producer, vendor code, details, cause, external text and, when a writer
    already keeps it, its reference. An error without a reference gets
    Headless's own when the record is written (HeadlessApiCore::RecordActivity)."""

    if not isinstance(error, Mapping) or not error.get("code"):
        return None
    kept: dict[str, Any] = {
        name: _bounded(error[name], 256) for name in _ERROR_STRINGS if error.get(name)
    }
    for name in _ERROR_OBJECTS:
        if isinstance(error.get(name), Mapping) and error[name]:
            kept[name] = dict(error[name])
    return kept


def component_action_record(
    component_id: str, action: str, outcome: str, error: Any = None
) -> dict[str, Any]:
    """One finished (or refused) component action."""

    typed = _error(error)
    if outcome == "failed" and typed is not None and typed["code"] == INTERRUPTED_CODE:
        outcome = "interrupted"
    return {
        "schema_version": SCHEMA_VERSION,
        "kind": "component_action",
        "subject": component_id,
        "action": action,
        "outcome": outcome,
        "error": typed,
        "components": [],
    }


def scene_change_record(
    operation_kind: str, outcome: str, error: Any, scene_change: Mapping[str, Any]
) -> dict[str, Any]:
    """One scene change outside a Program node (GUI, assistant, MCP, any HTTP
    caller, the Program runner, the execution host): the object, the caller,
    the time it took, the scene revision it committed and, from the
    Manager's stream, the Manager start and the change's sequence in it
    (OD-400)."""

    typed = _error(error) if outcome != "succeeded" else None
    facts = {name: scene_change.get(name) for name in SCENE_CHANGE_FIELDS}
    return {
        "schema_version": SCHEMA_VERSION,
        "kind": "scene_change",
        "subject": operation_kind,
        "action": None,
        "outcome": outcome,
        "error": typed,
        "components": [],
        "scene_change": facts,
    }


def scene_change_stream_record(
    manager_start_id: str, change: Mapping[str, Any]
) -> dict[str, Any]:
    """One record of the Manager's ``scene_change`` events (OD-400) as its
    History event: the event its caller's scene commit recorded before,
    with the caller the commit carried (request id and transport for an HTTP
    caller), the Manager's commit time, the Manager start and the
    sequence."""

    return with_caller(scene_change_record(
        change["operation_kind"], change["outcome"], change["error"], {
            "scene_resource_id": change["scene_resource_id"],
            "source_label": change["source_label"],
            "principal_id": change["principal_id"],
            "duration_ms": change["duration_ms"],
            "scene_revision_id": change["scene_revision_id"],
            "manager_start_id": manager_start_id,
            "sequence": change["sequence"],
        },
    ), request_id=change["request_id"], transport=change["transport"],
        client_address=change["client_address"],
        source_label=change["source_label"], principal_id=change["principal_id"])


def request_caller() -> dict[str, str]:
    """The request this context serves (``request_id``, ``transport``,
    ``client_address``), for a command to carry to its owner; empty outside
    a request."""

    return dict(_REQUEST_CALLER.get() or {})


def client_address_text(value: str | None) -> str | None:
    """The canonical text of a client address, or None when ``value`` is no
    IPv4 or IPv6 address (a zone suffix is dropped)."""

    if not value:
        return None
    try:
        return ipaddress.ip_address(value.partition("%")[0]).compressed
    except ValueError:
        return None


def bind_request_caller(
    request_id: str | None, transport: str, client_address: str | None = None
) -> Token:
    """Name the request this context serves (``transport``: http, ws or mcp;
    ``client_address``: the client's address, when it has one)."""

    named = {"request_id": request_id, "transport": transport,
             "client_address": client_address_text(client_address)}
    return _REQUEST_CALLER.set({name: value for name, value in named.items() if value})


def unbind_request_caller(token: Token) -> None:
    _REQUEST_CALLER.reset(token)


def caller(**known: Any) -> dict[str, str] | None:
    """The ``caller`` member: the request being served, with what the body
    or the session names (request key, source label, principal, transport).
    None when nothing is known."""

    named = {**(_REQUEST_CALLER.get() or {}), **known}
    kept = {
        name: _bounded(named[name], 256)
        for name in CALLER_FIELDS
        if isinstance(named.get(name), str) and named[name]
    }
    if not kept:
        return None
    # A principal names an authenticated caller, nobody else does.
    kept["assurance"] = "externally_authenticated" if "principal_id" in kept else "unverified"
    return kept


def with_caller(record: dict[str, Any], **known: Any) -> dict[str, Any]:
    """``record`` with its caller, when one is known (any kind)."""

    if (named := caller(**known)) is not None:
        record["caller"] = named
    return record


def _scalar_facts(facts: Mapping[str, Any]) -> dict[str, Any]:
    """The set facts of a command or output write: bounded text, numbers,
    booleans."""

    return {
        name: _bounded(value) if isinstance(value, str) else value
        for name, value in facts.items()
        if value is not None
    }


def command_finished_record(
    command: str, outcome: str, error: Any, facts: Mapping[str, Any]
) -> dict[str, Any]:
    """One operator command at its answer: accepted, done at once, or
    refused; ``facts`` carry ``repeat_count`` (the answers this row stands
    for: more than one only in the row that ends a run, which also carries
    the ``duration_ms`` from the run's first answer to its last)."""

    typed = _error(error) if outcome not in {"succeeded", "accepted"} else None
    kept = _scalar_facts(facts)
    return {
        "schema_version": SCHEMA_VERSION,
        "kind": "command_finished",
        "subject": command,
        "action": None,
        "outcome": outcome,
        "error": typed,
        "components": [],
        "command": kept,
    }


def io_output_record(
    signal_id: str, outcome: str, error: Any, io_output: Mapping[str, Any]
) -> dict[str, Any]:
    """One manual output write: the output, the value asked for, where it
    came from and the time it took."""

    typed = _error(error) if outcome != "succeeded" else None
    facts = _scalar_facts(io_output)
    return {
        "schema_version": SCHEMA_VERSION,
        "kind": "io_output_written",
        "subject": _bounded(signal_id, 256),
        "action": None,
        "outcome": outcome,
        "error": typed,
        "components": [],
        "io_output": facts,
    }


def typed_members(error: BaseException) -> dict[str, Any]:
    """A carrier's typed error members, for a record: its code, reason,
    producer, details, cause, outside text and reference (no text: the line
    renders at presentation)."""

    return {
        name: getattr(error, name, None)
        for name in ("code", "reason", "producer", "details", "cause", "external_text", "reference")
    }


def exception_error(error: BaseException) -> dict[str, Any]:
    """A command's raised failure as the typed error its answer carries
    (the control WebSocket's receipt result) and its record keeps."""

    return _exception_error(error)[1]


def _exception_error(error: BaseException) -> tuple[str, dict[str, Any]]:
    """A command's raised refusal as an outcome and a typed error."""

    code = (
        "execution_control_ingress_busy"
        if isinstance(error, ExecutionControlBusyError)
        else getattr(error, "code", None)
    )
    if not isinstance(code, str) or not code:
        # As the control session answers it: the effect is not known. The
        # exception's text is outside text (an unexpected failure).
        text = cut_to_ceiling(str(error) or type(error).__name__)
        return "unknown", {
            "code": "execution_control_delivery_uncertain",
            "external_text": {"text": text.text, "cut": text.cut},
        }
    return "refused", {**typed_members(error), "code": code}


def _end_outcome(end: Mapping[str, Any]) -> tuple[str, dict[str, Any] | None]:
    """A runner command row's end, as a command's outcome."""

    if end["outcome"] == "succeeded":
        return "succeeded", None
    outcome = "failed" if end["outcome"] == "interrupted" else end["outcome"]
    return outcome, end["error"]


def recorded_by_runner(row: Any) -> bool:
    """Whether the Program runner recorded this command row's end itself: it
    does for a command it accepted that later did not succeed."""

    return (
        isinstance(row, Mapping)
        and row.get("accepted_at_ns") is not None
        and isinstance(row.get("end"), Mapping)
        and row["end"].get("outcome") != "succeeded"
    )


def runner_reply_outcome(reply: Mapping[str, Any]) -> tuple[str, dict[str, Any] | None]:
    """A runner command's answer (``program_command_reply.v1``): accepted,
    or the end its row already has."""

    end = reply["command"]["end"]
    return ("accepted", None) if end is None else _end_outcome(end)


def _safe_integer(value: Any) -> int | None:
    return value if type(value) is int and 0 <= value <= _SAFE_INTEGER else None


def _finite_number(value: Any) -> float | int | None:
    return value if type(value) in {int, float} and math.isfinite(value) else None


def value_text(value: Any) -> str:
    """A value an operator or client asked for, as History keeps it: its JSON
    text, bounded (a cut text ends with an ellipsis)."""

    text = json.dumps(value, ensure_ascii=False, sort_keys=True, separators=(",", ":"),
                      default=str)
    if len(text.encode("utf-8")) > _TEXT_BYTES:
        text = _bounded(text, _TEXT_BYTES - 3) + "\u2026"
    return unicodedata.normalize("NFC", text)


def _command_target(kind: str, payload: Mapping[str, Any]) -> dict[str, Any]:
    """What a command was for: the variable and value of a Program variable
    write, the component and kind of a manual operation."""

    if kind == "program_runtime_blackboard_write" and "value" in payload:
        return {"key": payload.get("key"), "value": value_text(payload["value"])}
    if kind == "operation_start":
        participants = payload.get("participants")
        first = participants[0] if isinstance(participants, list) and participants else None
        if isinstance(first, Mapping):
            target = first.get("target")
            operation = first.get("payload")
            return {
                "component_id": (
                    target.get("component_id") if isinstance(target, Mapping) else None
                ),
                "operation_kind": (
                    operation.get("kind") if isinstance(operation, Mapping) else None
                ),
            }
    return {}


def _command_request_key(request: Any, receipt: Any) -> str | None:
    """The key the command was (or would have been) forwarded with."""

    if receipt is not None and receipt.request_key is not None:
        return receipt.request_key
    envelope = request.command_envelope
    try:
        if envelope.control_session_number is not None:
            return format_request_key(websocket_request_key(
                envelope.control_session_number, int(envelope.client_sequence)
            ))
        raw = request.payload.get("request_key")
        nested = request.payload.get("request_context")
        if raw is None and isinstance(nested, Mapping):
            raw = nested.get("request_key")
        return format_request_key(http_request_key(raw)) if raw is not None else None
    except (TypeError, ValueError):
        return None


class _AskedAction:
    __slots__ = ("component_id", "action", "caller", "started_at_ns")

    def __init__(self, component_id: str, action: str, named: dict[str, str]) -> None:
        self.component_id = component_id
        self.action = action
        self.caller = named
        self.started_at_ns: int | None = None


class ComponentActionCallers:
    """Who asked for each component action the host accepted, until its end is
    recorded (the host publishes the end without them). Memory only, bounded:
    the oldest is forgotten first."""

    MAXIMUM = 256

    def __init__(self) -> None:
        self._lock = Lock()
        self._asked: list[_AskedAction] = []

    @contextmanager
    def asking(self, component_id: str, action: str) -> Iterator[_AskedAction]:
        """Around the dispatch: a refused one (the block raises) is forgotten,
        an accepted one is known by the start the host gave it."""

        asked = _AskedAction(component_id, action, caller() or {})
        with self._lock:
            self._asked.append(asked)
            del self._asked[: -self.MAXIMUM]
        try:
            yield asked
        except BaseException:
            with self._lock:
                if asked in self._asked:
                    self._asked.remove(asked)
            raise

    def take(self, component_id: str, last_action: Mapping[str, Any]) -> dict[str, str] | None:
        """The caller of a finished action. Its end may arrive before the
        answer that names its start: then the one just asked for."""

        started = last_action.get("started_at_ns")
        with self._lock:
            of_component = [row for row in self._asked if row.component_id == component_id]
            found = next(
                (row for row in of_component
                 if row.started_at_ns is not None and row.started_at_ns == started), None,
            ) or next(
                (row for row in of_component
                 if row.started_at_ns is None and row.action == last_action.get("action")), None,
            )
            if found is not None:
                self._asked = [
                    row for row in self._asked
                    if row is not found and not (
                        row.component_id == component_id and row.started_at_ns is not None
                        and type(started) is int and row.started_at_ns < started
                    )
                ]
        return found.caller or None if found is not None else None


# The facts that say what a command was for: with its name and caller, whose
# run an answer belongs to. The others (a value, a sequence) vary per answer.
_SUBJECT_FACTS: Final = (
    "action", "activation_id", "apply_generation", "apply_id", "component_id",
    "condition_id", "key", "method", "operation_id", "operation_kind", "path",
    "program_run_id", "reason", "scenario_id", "session_id", "signal_id",
)
_CALLER_IDENTITY: Final = ("transport", "source_label", "client_address", "principal_id")


def _answer_identity(record: Mapping[str, Any]) -> tuple[tuple[Any, ...], tuple[Any, ...]]:
    """Who asked what (command, caller, subject) and which refusal answered it
    (code, reason, the cause's code and reason, step)."""

    facts, named = record["command"], record.get("caller") or {}
    error = record["error"] or {}
    cause = error.get("cause") or {}
    asked = (
        record["subject"],
        *(named.get(name) for name in _CALLER_IDENTITY),
        *(facts.get(name) for name in _SUBJECT_FACTS),
    )
    return asked, (
        error.get("code"), error.get("reason"), cause.get("code"), cause.get("reason"),
        facts.get("step"),
    )


class _Run:
    """One open run of identical answers: its first row's time, error and
    error reference, and the answers counted since."""

    __slots__ = ("started_ns", "last_ns", "counted", "record", "error", "reference")

    def __init__(self, error: dict[str, Any] | None, now_ns: int) -> None:
        # The first row's error, as asked for (the writer adds its reference).
        self.error = None if error is None else dict(error)
        self.started_ns = now_ns
        self.last_ns = now_ns
        self.counted = 0
        # The last counted answer's record and the first row's reference.
        self.record: dict[str, Any] | None = None
        self.reference: dict[str, Any] | None = None

    def reference_of(self, error: dict[str, Any] | None) -> dict[str, Any] | None:
        """The first row's reference, when that row keeps exactly ``error``
        (another one, e.g. with other details, never gets it)."""

        same = self.reference is not None and error == self.error
        return dict(self.reference) if same else None  # type: ignore[arg-type]

    def closing_record(self) -> dict[str, Any]:
        record = self.record
        assert record is not None
        record["command"]["repeat_count"] = self.counted
        record["command"]["duration_ms"] = (self.last_ns - self.started_ns) / 1e6
        error = record["error"]
        if (reference := self.reference_of(error)) is not None:
            error["reference"] = reference
        return record


def _daemon_timer(delay_s: float, callback: Callable[[], None]) -> None:
    timer = Timer(delay_s, callback)
    timer.daemon = True
    timer.start()


class CommandHistory:
    """The ``command_finished`` records of one Headless.

    A run of identical refusals is two rows: its first at once, and, when it
    ends, one with the refusals since (``repeat_count``) and the time from
    the first to the last (``duration_ms``). A run ends when the same caller's
    same command succeeds (an accepted runtime scale change does not end one),
    after ``COMMAND_REPEAT_WINDOW_NS`` without one more, or at ``close``; one
    refusal alone stays one row. Accepted runtime scale changes run the same
    way per caller (a slider sends one per step): the closing row carries the
    last ``scale``. Memory only, at most ``MAXIMUM_COUNTED_REFUSALS`` runs;
    ``record_activity`` never waits.
    """

    def __init__(
        self,
        core: Any,
        *,
        clock_ns: Callable[[], int] = time.monotonic_ns,
        timer: Callable[[float, Callable[[], None]], None] = _daemon_timer,
    ) -> None:
        self._core = core
        self._clock_ns = clock_ns
        self._timer = timer
        # Leaf lock over the open runs, by ``_answer_identity``. Rows are
        # written outside it; only ``close`` waits for those being written.
        self._lock = Condition(Lock())
        self._runs: dict[tuple[tuple[Any, ...], tuple[Any, ...]], _Run] = {}
        self._writing = 0
        self._closed = False
        # A timer is pending: only while an open run has counted answers.
        self._armed = False

    def finished(
        self,
        command: str,
        outcome: str,
        error: Any = None,
        facts: Mapping[str, Any] | None = None,
        named_caller: Mapping[str, str] | None = None,
        carrier: Any = None,
    ) -> bool:
        """Record one command's answer; True when a row was handed to History.
        ``carrier``: the raised failure that answers it, given the reference
        of the row that keeps its error (``record_activity``): for a counted
        refusal the first row of its run."""

        named_caller = dict(named_caller or {})
        record = command_finished_record(
            command, outcome, error, {**(facts or {}), "repeat_count": 1}
        )
        if named_caller:
            record["caller"] = named_caller
        key = _answer_identity(record)
        run: _Run | None = None
        ended: list[_Run] = []
        arm = False
        with self._lock:
            now = self._clock_ns()
            if outcome == "refused" or (
                outcome == "accepted" and command == "runtime_scale"
            ):
                run = self._runs.get(key)
                if run is not None and now - run.last_ns < COMMAND_REPEAT_WINDOW_NS:
                    run.counted += 1
                    run.last_ns = now
                    run.record = record
                    if carrier is not None and (
                        reference := run.reference_of(record["error"])
                    ) is not None:
                        carrier.reference = reference
                    if self._armed:
                        return False
                    arm = self._armed = True
                else:
                    if run is not None:
                        ended.append(self._runs.pop(key))
                    elif len(self._runs) >= MAXIMUM_COUNTED_REFUSALS:
                        ended.append(self._runs.pop(next(iter(self._runs))))
                    run = _Run(record["error"], now)
                    if not self._closed:
                        self._runs[key] = run
            else:
                ended = self._take(lambda open_key, _run: open_key[0] == key[0])
            if not arm:
                self._writing += 1
        if arm:
            self._timer(COMMAND_REPEAT_WINDOW_NS / 1e9, self._quiet)
            return False
        try:
            self._write_ends(ended)
            return record_activity(self._core, record, carrier, run)
        finally:
            self._written()

    def close(self) -> None:
        """End every open run (Headless stops), after the rows other threads
        are writing: History has every row when this returns."""

        with self._lock:
            self._closed = True
            self._lock.wait_for(lambda: self._writing == 0)
            ended = self._take(lambda _key, _run: True)
        self._write_ends(ended)

    def _take(self, ends: Callable[[Any, _Run], bool]) -> list[_Run]:
        taken = [key for key, run in self._runs.items() if ends(key, run)]
        return [self._runs.pop(key) for key in taken]

    def _written(self) -> None:
        with self._lock:
            self._writing -= 1
            self._lock.notify_all()

    def _quiet(self) -> None:
        """End the runs that had no further answer for the window."""

        with self._lock:
            now = self._clock_ns()
            ended = self._take(
                lambda _key, run: now - run.last_ns >= COMMAND_REPEAT_WINDOW_NS
            )
            waiting = [run.last_ns for run in self._runs.values() if run.counted]
            self._armed = bool(waiting)
            self._writing += 1
        try:
            if waiting:
                left_ns = min(waiting) + COMMAND_REPEAT_WINDOW_NS - now
                self._timer(left_ns / 1e9, self._quiet)
            self._write_ends(ended)
        finally:
            self._written()

    def _write_ends(self, ended: list[_Run]) -> None:
        for run in ended:
            if run.counted:
                record_activity(self._core, run.closing_record())

    def control_command(
        self,
        request: Any,
        *,
        receipt: Any = None,
        result: Any = None,
        error: BaseException | None = None,
        **known: Any,
    ) -> bool:
        """Record one control command (``ExecutionCommandRequestDTO``) at its
        receipt, or at the refusal it raised. An accepted Stop or Halt has its
        own stop event: for those only a refusal is recorded. A Program Reset
        the runner answered is recorded by the runner."""

        envelope = request.command_envelope
        kind = envelope.command_kind
        if error is not None:
            outcome, typed = _exception_error(error)
        elif receipt.disposition == "rejected":
            owner = result.get("error") if isinstance(result, Mapping) else None
            outcome, typed = "refused", (
                owner if isinstance(owner, Mapping) and owner.get("code") == receipt.code
                else {"code": receipt.code}
            )
        elif isinstance(receipt.command, Mapping) and receipt.command.get("end") is not None:
            outcome, typed = _end_outcome(receipt.command["end"])
        else:
            outcome, typed = "accepted", None
        if (outcome in {"accepted", "succeeded"} and is_stop_command(kind)) or (
            outcome == "succeeded" and kind == "runtime_scale"
        ):
            return False
        if kind == "program_reset" and (
            (receipt is not None and receipt.command is not None)
            or getattr(error, "producer", None) == "program_runner"
        ):
            return False
        if receipt is not None and recorded_by_runner(receipt.command):
            return False
        payload = request.payload
        facts = {
            "command_kind": kind,
            "disposition": "rejected" if receipt is None else receipt.disposition,
            "receipt_code": (
                receipt.code
                if receipt is not None and outcome in {"accepted", "succeeded"}
                else None
            ),
            "control_session_number": envelope.control_session_number,
            "client_sequence": envelope.client_sequence,
            "program_run_id": _safe_integer(payload.get("program_run_id")),
            "operation_id": _safe_integer(payload.get("operation_id")),
            "scale": (
                _finite_number(payload.get("scale")) if kind == "runtime_scale" else None
            ),
            **_command_target(kind, payload),
        }
        return self.finished(
            CONTROL_COMMAND_NAMES[kind], outcome, typed, facts,
            caller(
                request_key=_command_request_key(request, receipt),
                source_label=envelope.source_label,
                **known,
            ),
            error if isinstance(getattr(error, "code", None), str) else None,
        )


def record_activity(
    core: Any, record: dict[str, Any], *carriers: Any
) -> bool:
    """Hand one record to the historian; History is never the action's result.
    True when the historian took it. When the record's error had no reference,
    Headless's writer gives it one (OD-547 (1), OD-549 (4)): it is set on
    each of ``carriers`` (the raised failure the answer carries), when given."""

    try:
        receipt = core.record_activity(record)
        recorded = receipt.get("recorded") is True
        if recorded and receipt.get("reference") is not None:
            for carrier in carriers:
                if carrier is not None:
                    carrier.reference = dict(receipt["reference"])
        return recorded
    except Exception:  # noqa: BLE001 - a lost History line never fails the action
        _LOGGER.warning(
            "activity_history_record_failed",
            extra={"kind": record.get("kind"), "subject": record.get("subject")},
            exc_info=True,
        )
        return False


# The export request's fields that page rather than filter.
_EXPORT_PAGING_FIELDS: Final = frozenset({"before_sequence", "limit"})
# History times (nanoseconds) travel as decimal text: they may pass 2^53.
_EXPORT_TIME_FIELDS: Final = frozenset({"start_ns", "end_ns", "start_utc_ns", "end_utc_ns"})


def history_export_record(fields: Mapping[str, Any]) -> dict[str, Any]:
    """The ``history_exported`` record's input: the export run's filters, one
    typed member per filter field the request set (``fields``: the History
    query's fields; paging, unset and empty ones are left out; times as
    decimal text), and the request's caller (OD-550 (7), OD-591 Q-13,
    OD-598 (5))."""

    filters: dict[str, Any] = {}
    for name, value in fields.items():
        if name in _EXPORT_PAGING_FIELDS or value is None or value == "" or value == []:
            continue
        filters[name] = str(value) if name in _EXPORT_TIME_FIELDS else value
    record: dict[str, Any] = {"filters": filters}
    if (named := caller()) is not None:
        record["caller"] = named
    return record


def record_history_export(core: Any, fields: Mapping[str, Any]) -> bool:
    """Record one export run; History is never the export's result."""

    try:
        return core.record_history_export(history_export_record(fields)).get("recorded") is True
    except Exception:  # noqa: BLE001 - a lost History line never fails the export
        _LOGGER.warning("history_export_record_failed", exc_info=True)
        return False


__all__ = [
    "APPLY_KINDS",
    "CALLER_FIELDS",
    "COMMAND_OUTCOMES",
    "COMMAND_REPEAT_WINDOW_NS",
    "CONTROL_COMMAND_NAMES",
    "CommandHistory",
    "ComponentActionCallers",
    "IO_OUTPUT_OUTCOMES",
    "MAXIMUM_COUNTED_REFUSALS",
    "STOP_ROUTE_COMMANDS",
    "PROGRAM_RESET_OUTCOMES",
    "SCENE_CHANGE_FIELDS",
    "SCENE_CHANGE_OUTCOMES",
    "SCHEMA_VERSION",
    "bind_request_caller",
    "caller",
    "client_address_text",
    "command_finished_record",
    "component_action_record",
    "exception_error",
    "history_export_record",
    "io_output_record",
    "record_activity",
    "record_history_export",
    "request_caller",
    "recorded_by_runner",
    "runner_reply_outcome",
    "scene_change_record",
    "scene_change_stream_record",
    "unbind_request_caller",
    "value_text",
    "with_caller",
]
