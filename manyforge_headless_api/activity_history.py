"""History records of component actions, Apply and Program Reset terminals,
Program node attempts, scene changes, operator commands and manual output
writes.

One event per finished component action (whoever asked for it), one per
Scenario Load / New, Deployment Apply / Revert and Program Apply / Revert
terminal, one per Program Reset terminal (OD-305), one per finished Program
node attempt, one per scene change made outside a Program node
(OD-375, OD-378), one per operator command at its answer (identical
refusals counted into one row) and one per manual output write. Each record
carries the typed outcome and the typed error (code, reason, typed details,
typed cause, external text; no text: the History list renders its line from
the typed members at presentation, OD-516 (3.7)). A record built while a
request is served may name its caller (request id, transport, request key,
source label, principal). The native historian validates the record and
stores it in the existing bounded History (no store of its own).
"""

from __future__ import annotations

from collections.abc import Mapping
from contextvars import ContextVar, Token
import ipaddress
import logging
import math
from threading import Lock
import time
from typing import Any, Callable, Final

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
# An identical refusal (same command, code, transport and source label), or
# an accepted runtime scale change from the same source label and transport,
# within this time of the last row written for it is counted, not written;
# the next row written for it carries the count.
COMMAND_REPEAT_WINDOW_NS: Final = 10_000_000_000
# At most this many counted runs (refusals and accepted runtime scale
# changes) are kept at once (memory only); the oldest is forgotten first.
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
    refused; ``facts`` carry ``repeat_count`` (identical refusals counted
    into this row)."""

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


def runner_reply_outcome(reply: Mapping[str, Any]) -> tuple[str, dict[str, Any] | None]:
    """A runner command's answer (``program_command_reply.v1``): accepted,
    or the end its row already has."""

    end = reply["command"]["end"]
    return ("accepted", None) if end is None else _end_outcome(end)


def _safe_integer(value: Any) -> int | None:
    return value if type(value) is int and 0 <= value <= _SAFE_INTEGER else None


def _finite_number(value: Any) -> float | int | None:
    return value if type(value) in {int, float} and math.isfinite(value) else None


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


class CommandHistory:
    """The ``command_finished`` records of one Headless.

    An identical refusal within ``COMMAND_REPEAT_WINDOW_NS`` of the last row
    written for it is counted, not written; the next row written for it
    carries ``repeat_count`` (the refusals since that row). Any other answer
    to the command, except an accepted runtime scale change, ends the run of
    identical refusals. Accepted runtime scale changes are counted the same
    way per source label and transport (a slider sends one per step); each
    written row carries its own, so the latest, ``scale``. Memory only, at
    most ``MAXIMUM_COUNTED_REFUSALS`` runs; ``record_activity`` never waits.
    """

    def __init__(self, core: Any, *, clock_ns: Callable[[], int] = time.monotonic_ns) -> None:
        self._core = core
        self._clock_ns = clock_ns
        # Leaf lock over the counted runs:
        # (command, code, transport, source label) -> [written at ns, counted];
        # code None for accepted runtime scale changes.
        self._lock = Lock()
        self._refusals: dict[tuple[str, str | None, str | None, str | None, str | None], list[int]] = {}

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
        of the row that keeps its error (``record_activity``); a counted
        refusal has no row of its own and gets none."""

        named_caller = dict(named_caller or {})
        with self._lock:
            now = self._clock_ns()
            counted = outcome == "refused" or (
                outcome == "accepted" and command == "runtime_scale"
            )
            if counted:
                key = (
                    command,
                    None if outcome == "accepted" else str(
                        error.get("code") if isinstance(error, Mapping) else None
                    ),
                    named_caller.get("transport"), named_caller.get("source_label"),
                    named_caller.get("client_address"),
                )
                run = self._refusals.pop(key, None)
                if run is not None and now - run[0] < COMMAND_REPEAT_WINDOW_NS:
                    run[1] += 1
                    self._refusals[key] = run
                    return False
                repeat_count = 1 + (run[1] if run is not None else 0)
                if len(self._refusals) >= MAXIMUM_COUNTED_REFUSALS:
                    del self._refusals[next(iter(self._refusals))]
                self._refusals[key] = [now, 0]
            else:
                repeat_count = 1
                for key, run in self._refusals.items():
                    if key[0] == command:
                        # The next identical refusal is written at once.
                        run[0] = now - COMMAND_REPEAT_WINDOW_NS
        record = command_finished_record(
            command, outcome, error, {**(facts or {}), "repeat_count": repeat_count}
        )
        if named_caller:
            record["caller"] = named_caller
        return record_activity(self._core, record, carrier)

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


def record_activity(core: Any, record: dict[str, Any], carrier: Any = None) -> bool:
    """Hand one record to the historian; History is never the action's result.
    True when the historian took it. When the record's error had no reference,
    Headless's writer gives it one (OD-547 (1), OD-549 (4)): it is set on
    ``carrier`` (the raised failure the answer carries), when given."""

    try:
        receipt = core.record_activity(record)
        recorded = receipt.get("recorded") is True
        if recorded and carrier is not None and receipt.get("reference") is not None:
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
    "runner_reply_outcome",
    "scene_change_record",
    "scene_change_stream_record",
    "unbind_request_caller",
    "with_caller",
]
