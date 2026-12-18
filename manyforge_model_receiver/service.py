"""The model nodes' behaviour, one stateless request at a time (S2.6).

This is the former Python Program model port (``ProgramAssistantPort``,
deleted with the Python runner, S2.9) without its per-run state: what the port bound
once per run (the retained assistant contract, the Program's declarations
and scene, the captured deployment) arrives with every request, so nothing
is kept between requests (contract §1, OD-416 D1). The behaviour is the
port's (OD-411 R22): the parse retry, the confidence gate, the authored
failure policy, the scene snapshot image, the audit of every external model
attempt committed before the answer (OD-425 (4)) and the author's
``timeout_s`` of up to 3600 s, counted from the request (contract §5.10).

Off the timing path (model §8.1): it runs on the receiver's own workers and
never on the engine.
"""

from __future__ import annotations

from collections.abc import Mapping
from dataclasses import dataclass, field
from hashlib import sha256
import math
from threading import Event, Lock, RLock
import time
import unicodedata
from types import MappingProxyType
from typing import Any, Callable, Final

from manyforge_behavior.assistant_program_port import (
    _DIGEST_PREFIX,
    _MAX_MODEL_AUDIT_CANDIDATE_BYTES,
    _MAX_MODEL_AUDIT_RECORD_BYTES,
    _MAX_MODEL_TEXT_BYTES,
    _MAX_MODEL_VERSION_BYTES,
    _MAX_TIMEOUT_S,
    _PARSE_RETRY_SUFFIX,
    HeadlessProgramSceneSource,
    ProgramAssistantPortError,
    ProgramModelRequest,
    ProgramModelResponse,
    ProgramModelTransport,
    ProgramModelTransportError,
    ProgramSnapshotSource,
    ProgramSnapshotSourceError,
    _bounded_json_copy,
    _bounded_nfc_text,
    _json_schema,
    _raw_response_bytes,
    _sha256_json,
    _stringify_template_value,
    _template_value_matches,
    _thaw,
    _validate_program_model_outputs,
    validate_program_snapshot_attachment,
)
from manyforge_behavior.json_scalars import nonnegative_int64_value
from manyforge_behavior.model_output import (
    ModelOutputValidationError,
    _parse_json_text,
    _render_prompt_template,
    _resolve_output_schema_template,
    _resolve_response_tool_template,
    _validate_model_output,
)
from manyforge_behavior.scene_selection import (
    SceneSelectionError,
    build_scene_selection_context,
    validate_scene_selection,
)
from manyforge_behavior.request_keys import (
    Phase,
    format_request_key,
    model_attempt_phase,
    program_key,
)
from manyforge_behavior.text_capacities import PROGRAM_VALUE_BYTES

from manyforge_model_receiver.audit import ModelAttemptAuditCommitError


MODEL_NODE_IDS: Final = frozenset(
    {
        "assistant.build_scene_selection",
        "assistant.query_model",
        "assistant.validate_scene_selection",
    }
)
_ATTEMPT_OUTCOMES: Final = frozenset(
    {
        "success",
        "timeout",
        "parse_error",
        "schema_error",
        "confidence_below_threshold",
        "cancelled",
        "transport_error",
        "invalid_response",
    }
)


@dataclass(frozen=True, slots=True)
class FailureCause:
    """The typed failure underneath a node's failure (C18): its catalog
    ``code`` and the outside text it came with (a library's own text,
    ``external_text``). The refusal carries it as its one ``cause``."""

    code: str
    text: str | None = None


def problem(path: str, kind: str, actual: str | float | None = None) -> dict[str, Any]:
    """One typed validation finding (``ValidationProblem``, OD-516 (3.1)): where
    (``path``), what (``kind``, a ProblemKind) and, when it is one, the
    offending value (``actual``: identifier text or a number, OD-549 (2))."""

    found: dict[str, Any] = {"path": path, "problem": kind}
    if isinstance(actual, str):
        found["actual"] = {"kind": "text", "value": actual}
    elif actual is not None:
        found["actual"] = {"kind": "number", "value": float(actual)}
    return found


class ModelNodeFailure(RuntimeError):
    """The node's typed failure: its code (``reason_code``) and the code's typed
    ``details`` members; ``message`` is the local text of the failure (the
    audit record's ``error.external_text`` when it is outside text), never
    sent on the link.

    ``cause``: the peer's typed error (its ErrorCause members, C18) when the
    failure is a peer's refusal; the refusal and the attempt record carry it.

    ``outside_text``: the message is text from outside ManyForge (a library's
    or the model transport's own text); the refusal carries it as its one
    ``external_text`` (C19).
    """

    def __init__(
        self,
        reason_code: str,
        message: str,
        details: Mapping[str, Any] | None = None,
        *,
        outside_text: bool = False,
        history_event_id: str | None = None,
        problem: Mapping[str, Any] | None = None,
        cause: Mapping[str, Any] | FailureCause | None = None,
    ) -> None:
        super().__init__(message)
        self.reason_code = reason_code
        self.details = dict(details or {})
        if problem is not None:
            self.details["problem"] = dict(problem)
        self.cause: dict[str, Any] | None
        if isinstance(cause, FailureCause):
            self.cause = {"code": cause.code, "producer": "model_receiver"}
            if cause.text is not None:
                text = unicodedata.normalize("NFC", cause.text)
                kept = _bounded_nfc_text(text, maximum_bytes=1024)
                self.cause["external_text"] = {"text": kept, "cut": kept != text}
        else:
            self.cause = None if cause is None else dict(cause)
        self.outside_text = outside_text
        self.history_event_id = history_event_id


def _record_error(failure: ModelNodeFailure) -> dict[str, Any]:
    """The failure as the attempt record's one typed error (v3): its code,
    typed details and producer; the text only when it entered from outside
    ManyForge (C19), whole up to History's record ceiling (OD-547)."""

    error: dict[str, Any] = {
        "code": failure.reason_code,
        "details": dict(failure.details),
        "producer": "model_receiver",
    }
    if failure.outside_text:
        text = unicodedata.normalize("NFC", str(failure))
        kept = _bounded_nfc_text(text, maximum_bytes=_MAX_MODEL_TEXT_BYTES)
        error["external_text"] = {"text": kept, "cut": kept != text}
    if failure.cause is not None:
        error["cause"] = dict(failure.cause)
    return error


class ModelAuditSink:
    """The synchronous durable boundary of one external model attempt."""

    def commit(self, record: Mapping[str, Any]) -> str | None:
        """Commits ``record``; the History record's ``event_id``."""
        ...


@dataclass(frozen=True, slots=True)
class CapturedDeployment:
    """What the scene reads check (the port's ProgramRunPortContext fields)."""

    retained_bundle_id: str
    graph_revision: str


@dataclass(slots=True)
class _ExternalAttempt:
    ordinal: int
    started_at_s: float
    record: Mapping[str, Any]
    store_full_response: bool
    pending_terminal_record: Mapping[str, Any] | None = None
    terminal_outcome: str | None = None
    history_event_id: str | None = None


@dataclass(slots=True)
class ModelCall:
    """One request from the engine: its identity, inputs and captured context.

    Lives only while the request is open; its attempts are the audit of its
    external model calls.
    """

    node_id: str
    program_run_id: int
    node_instance_id: str
    node_attempt_id: int
    parameters: Mapping[str, Any]
    blackboard: Mapping[str, Any]
    context: Mapping[str, Any] | None
    cancel_event: Event = field(default_factory=Event)
    started_at_s: float | None = None
    deadline_s: float | None = None
    external_attempts: dict[int, _ExternalAttempt] = field(default_factory=dict)
    audit_lock: RLock = field(default_factory=RLock, repr=False)


SCENE_SELECTION_BUILD_SCHEMA: Final = "manyforge.program_scene_selection_build.v1"


def _check_program_value_texts(key: str, value: Mapping[str, Any]) -> None:
    """The engine's text bound of a Program value (program_values.cpp
    FirstExcess, OD-642) on a scene-selection context: the candidate ids
    together, then each text, at most PROGRAM_VALUE_BYTES UTF-8 bytes. A
    larger value fails as the engine's write would:
    ``program_value_capacity_exceeded`` with the same details."""

    for name in sorted(value):
        member = value[name]
        if isinstance(member, str):
            size = len(member.encode("utf-8"))
        elif isinstance(member, (list, tuple)) and member and all(
            isinstance(item, str) for item in member
        ):
            size = sum(len(item.encode("utf-8")) for item in member)
        else:
            continue
        if size > PROGRAM_VALUE_BYTES:
            raise ModelNodeFailure(
                "program_value_capacity_exceeded",
                f"Program value {key!r} holds {size} text bytes",
                {
                    "key": key,
                    "limit": "text_bytes",
                    "capacity": PROGRAM_VALUE_BYTES,
                    "size": size,
                },
            )


class _SceneSelectionManifests:
    """The scene-selection manifests of the current Program run.

    ``assistant.build_scene_selection`` publishes its manifest here under the
    id it issues; ``assistant.query_model`` (a ``scene_context`` template
    variable) and ``assistant.validate_scene_selection`` read it by that id.

    Only admission (``ModelNodeService.open``, on the receiver's one
    dispatcher thread, in request order) changes state ahead of a result: a
    request of another run makes that run current and drops the previous
    run's manifests (one Program run is active at a time), and a build
    request records itself as its node's newest admitted attempt. A finished
    build publishes only while its run is current, it is still its node's
    newest admitted attempt and it was not cancelled; a published manifest
    replaces the node's older one, so a Program value still holding the
    older id no longer resolves. ``find`` only reads. The id names the run,
    the attempt and the node, so a handle of another run never resolves.
    The run holds at most one manifest per build node, each within the
    manifest's byte bound; the last run's stay until the next run's first
    request or the receiver's end.
    """

    def __init__(self) -> None:
        self._lock = Lock()
        self._program_run_id: int | None = None
        self._newest: dict[str, int] = {}
        self._by_id: dict[str, str] = {}
        self._id_by_node: dict[str, str] = {}

    @staticmethod
    def context_id(call: ModelCall) -> str:
        return (
            f"scene-selection-{call.program_run_id}-{call.node_attempt_id}-"
            f"{call.node_instance_id}"
        )

    def admit(self, call: ModelCall) -> None:
        dropped: tuple[dict[str, str], dict[str, str]] | None = None
        with self._lock:
            if self._program_run_id != call.program_run_id:
                dropped = (self._by_id, self._id_by_node)
                self._program_run_id = call.program_run_id
                self._newest = {}
                self._by_id = {}
                self._id_by_node = {}
            if call.node_id == "assistant.build_scene_selection":
                self._newest[call.node_instance_id] = call.node_attempt_id
        del dropped  # The previous run's manifests are released outside the lock.

    def publish(self, call: ModelCall, manifest: str) -> str | None:
        context_id = self.context_id(call)
        replaced: str | None = None
        with self._lock:
            if (
                call.cancel_event.is_set()
                or self._program_run_id != call.program_run_id
                or self._newest.get(call.node_instance_id) != call.node_attempt_id
            ):
                return None
            older = self._id_by_node.get(call.node_instance_id)
            if older is not None:
                replaced = self._by_id.pop(older, None)
            self._by_id[context_id] = manifest
            self._id_by_node[call.node_instance_id] = context_id
        del replaced
        return context_id

    def find(self, context_id: Any, *, at: str) -> str:
        with self._lock:
            manifest = self._by_id.get(context_id) if isinstance(context_id, str) else None
        if manifest is None:
            raise ModelNodeFailure(
                "selection_context_unavailable",
                "the scene-selection list of this context is not held by the model receiver",
                problem=problem(at, "unavailable"),
            )
        return manifest


def _context_member(call: ModelCall, name: str) -> Any:
    return None if call.context is None else call.context.get(name)


def _assistant(call: ModelCall) -> Mapping[str, Any] | None:
    assistant = _context_member(call, "assistant")
    return assistant if isinstance(assistant, Mapping) else None


def authored_failure_policy(call: ModelCall, reason_code: str) -> dict[str, Any]:
    """The authored failure policy of a failed model node (R22).

    PENDING the maintainer's decision: no model_* code has an error-details
    arm member for it, so the receiver no longer sends it with a refusal; the
    function is kept (tests use it) until that decision (add a member to the
    arms, or delete the function)."""

    parameter: str | None = None
    if call.node_id == "assistant.query_model":
        parameter = (
            "model_low_confidence_policy"
            if reason_code == "model_confidence_below_threshold"
            else "model_runtime_failure_policy"
        )
    elif call.node_id == "assistant.build_scene_selection" and reason_code in {
        "selection_candidates_unavailable",
        "selection_object_pose_unavailable",
        "selection_scene_unavailable",
    }:
        parameter = "unavailable_policy"
    if parameter is None:
        return {}
    policy = call.parameters.get(parameter, "pause_for_operator")
    if policy not in {"pause_for_operator", "condition_failure"}:
        return {}
    return {
        "authored_failure_policy": policy,
        "authored_failure_policy_parameter": parameter,
    }


class ModelNodeService:
    """Runs one model node request. Its only state between requests is the
    current run's scene-selection manifests (``_SceneSelectionManifests``)."""

    def __init__(
        self,
        model_transport: ProgramModelTransport,
        scene_source: HeadlessProgramSceneSource,
        audit_sink: ModelAuditSink,
        *,
        application_start_id: str,
        snapshot_source: ProgramSnapshotSource | None = None,
        clock_ns: Callable[[], int] = time.monotonic_ns,
        wall_clock: Callable[[], int] = time.time_ns,
    ) -> None:
        for method in ("validate_endpoint", "complete"):
            if not callable(getattr(model_transport, method, None)):
                raise TypeError(f"model transport has no callable {method}")
        if not isinstance(scene_source, HeadlessProgramSceneSource):
            raise TypeError("scene_source must be one headless Program scene source")
        if not callable(getattr(audit_sink, "commit", None)):
            raise TypeError("audit_sink must commit durable model attempts")
        if not isinstance(application_start_id, str) or not application_start_id:
            raise ValueError("application_start_id must be non-empty text")
        self._model_transport = model_transport
        self._scene_source = scene_source
        self._audit_sink = audit_sink
        self._application_start_id = application_start_id
        self._snapshot_source = snapshot_source
        self._clock_ns = clock_ns
        self._wall_clock = wall_clock
        self._manifests = _SceneSelectionManifests()

    def clock(self) -> float:
        return self._clock_ns() / 1_000_000_000

    # -- Entry --------------------------------------------------------------

    def open(self, call: ModelCall) -> None:
        """Fixes the call's deadline at its receipt (the port's ``start``) and
        admits it to the scene-selection manifests (the receiver calls it on
        its one dispatcher thread, in request order).

        Raises ModelNodeFailure for a query whose contract or timeout is
        invalid.
        """

        if call.node_id not in MODEL_NODE_IDS:
            raise ModelNodeFailure(
                "assistant_task_invalid",
                f"unsupported assistant node {call.node_id!r}",
                {"node_id": call.node_id},
                problem=problem("node_id", "unsupported"),
            )
        call.started_at_s = self.clock()
        self._manifests.admit(call)
        if call.node_id != "assistant.query_model":
            return
        assistant = _assistant(call)
        endpoint = None if assistant is None else assistant.get("endpoint")
        if not isinstance(endpoint, Mapping):
            raise ModelNodeFailure(
                "model_contract_unavailable",
                "query_model endpoint is absent from the captured contract"
                if assistant is not None
                else "query_model has no retained assistant contract",
                problem=problem("assistant.endpoint" if assistant is not None else "assistant", "missing"),
            )
        try:
            default_timeout = endpoint["request_contract"]["default_timeout_s"]
        except (KeyError, TypeError) as exc:
            raise ModelNodeFailure(
                "model_contract_unavailable",
                "query_model endpoint is absent from the captured contract",
                problem=problem("assistant.endpoint.request_contract.default_timeout_s", "missing"),
            ) from exc
        timeout = call.parameters.get("timeout_s", default_timeout)
        if (
            isinstance(timeout, bool)
            or not isinstance(timeout, (int, float))
            or not math.isfinite(float(timeout))
            or not 0.0 < float(timeout) <= _MAX_TIMEOUT_S
        ):
            raise ModelNodeFailure(
                "model_timeout_invalid",
                "model timeout is outside its bound",
                problem=problem(
                    "parameters.timeout_s",
                    "wrong_type"
                    if isinstance(timeout, bool) or not isinstance(timeout, (int, float))
                    else "not_finite"
                    if not math.isfinite(float(timeout))
                    else "out_of_range",
                    None
                    if isinstance(timeout, bool)
                    or not isinstance(timeout, (int, float))
                    or not math.isfinite(float(timeout))
                    else timeout,
                ),
            )
        call.deadline_s = call.started_at_s + float(timeout)

    def run(self, call: ModelCall) -> dict[str, Any]:
        """The node's answer {output, metadata}; raises ModelNodeFailure."""

        try:
            if call.node_id == "assistant.build_scene_selection":
                return self._build_selection(call)
            if call.node_id == "assistant.validate_scene_selection":
                return self._validate_selection(call)
            return self._query_model(call)
        except ModelNodeFailure:
            raise
        except (ProgramAssistantPortError, SceneSelectionError) as exc:
            raise ModelNodeFailure(
                "assistant_task_invalid", str(exc), outside_text=True
            ) from exc
        except Exception as exc:
            raise ModelNodeFailure("assistant_task_failed", str(exc), outside_text=True) from exc

    # -- Selection nodes ----------------------------------------------------

    def _deployment(self, call: ModelCall) -> CapturedDeployment:
        return CapturedDeployment(
            str(_context_member(call, "retained_bundle_id")),
            str(_context_member(call, "graph_revision")),
        )

    def _build_selection(self, call: ModelCall) -> dict[str, Any]:
        parameters = call.parameters
        if parameters.get("object_source", "backend_scene") != "backend_scene":
            raise ModelNodeFailure(
                "selection_object_source_unsupported",
                "only the authoritative backend scene is supported",
                problem=problem("parameters.object_source", "unsupported"),
            )
        if parameters.get("image_source", "none") != "none":
            raise ModelNodeFailure(
                "selection_image_source_unavailable",
                "scene-selection context accepts authoritative scene data only",
                problem=problem("parameters.image_source", "unsupported"),
            )
        candidates = parameters.get("candidate_object_ids", ())
        if isinstance(candidates, (str, bytes)) or not isinstance(candidates, (list, tuple)):
            raise ProgramAssistantPortError("candidate_object_ids must be an array")
        candidate_ids = list(candidates)
        try:
            frame_id, scene_objects, scene_revision = self._scene_source.selection_objects(
                self._deployment(call), candidate_ids
            )
        except ProgramAssistantPortError as exc:
            raise ModelNodeFailure(
                "selection_scene_unavailable",
                str(exc),
                cause=FailureCause("assistant_task_invalid", str(exc)),
            ) from exc
        try:
            output, manifest = build_scene_selection_context(
                selection_request_text=parameters.get("selection_request_text"),
                scene_objects=scene_objects,
                candidate_object_ids=candidate_ids,
                frame_id=frame_id,
            )
        except SceneSelectionError as exc:
            raise ModelNodeFailure(exc.reason_code, str(exc), outside_text=True) from exc
        # The context is a Program value: refuse as the engine's write would
        # (program_values.cpp CheckValueCapacity), before keeping or
        # recording anything.
        _check_program_value_texts(str(parameters.get("output_key", "")), output)
        context_id = self._manifests.publish(call, manifest)
        if context_id is None:
            # Cancelled, or superseded by a newer attempt or run: discarded.
            raise ModelNodeFailure(
                "selection_context_unavailable",
                "a newer scene-selection build or run superseded this one",
                problem=problem("node_attempt_id", "stale"),
            )
        output["scene_context_id"] = context_id
        self._record_selection_build(call, output, manifest, frame_id, scene_revision)
        assistant = _assistant(call)
        metadata: dict[str, Any] = {"scene_frame_id": frame_id}
        if assistant is not None:
            metadata["assistant_projection_digest"] = assistant.get("projection_digest")
        return {"output": output, "metadata": metadata}

    def _record_selection_build(
        self,
        call: ModelCall,
        output: Mapping[str, Any],
        manifest: str,
        frame_id: str,
        scene_revision: Mapping[str, Any],
    ) -> None:
        """Commits the build's summary to History before the node answers,
        whatever the assistant's audit policy (OD-642): the request, the
        candidate ids, the scene revision the list was read at and the
        list's digest. The full list reaches History only through a query's
        audited arguments or prompt."""

        try:
            occurred_at_ns = nonnegative_int64_value(self._clock_ns())
            occurred_at_utc_ns = nonnegative_int64_value(self._wall_clock())
        except (TypeError, ValueError) as exc:
            raise ModelNodeFailure(
                "model_audit_record_invalid",
                "scene-selection build time is invalid",
                problem=problem("occurred_at_ns", "out_of_range"),
            ) from exc
        record = {
            "schema_version": SCENE_SELECTION_BUILD_SCHEMA,
            "selection_build_id": format_request_key(
                program_key(call.program_run_id, call.node_attempt_id, Phase.ASSISTANT_TASK)
            ),
            "application_start_id": self._application_start_id,
            "program_run_id": call.program_run_id,
            "node_instance_id": call.node_instance_id,
            "node_attempt_id": call.node_attempt_id,
            "scene_context_id": output["scene_context_id"],
            "selection_request_text": output["selection_request_text"],
            "candidate_object_ids": list(output["candidate_object_ids"]),
            "candidate_count": len(output["candidate_object_ids"]),
            "scene_frame_id": frame_id,
            "scene_revision": dict(scene_revision),
            "manifest_digest": _DIGEST_PREFIX + sha256(manifest.encode("utf-8")).hexdigest(),
            "occurred_at_ns": occurred_at_ns,
            "occurred_at_utc_ns": occurred_at_utc_ns,
        }
        self._commit_to_history(record)

    def _commit_to_history(self, record: Mapping[str, Any]) -> str | None:
        """Commits one model-receiver record (a model attempt or a build
        summary); the History record's ``event_id``. Any failure is the
        node's ``model_audit_commit_failed``."""

        try:
            return self._audit_sink.commit(record)
        except ModelAttemptAuditCommitError as exc:
            # The History owner's typed refusal is the cause (C18); a
            # receiver-local invariant has none.
            raise ModelNodeFailure(
                "model_audit_commit_failed", str(exc), cause=exc.cause
            ) from exc
        except Exception as exc:
            raise ModelNodeFailure(
                "model_audit_commit_failed",
                str(exc) or type(exc).__name__,
                outside_text=True,
            ) from exc

    def _validate_selection(self, call: ModelCall) -> dict[str, Any]:
        context = call.blackboard.get("selection_context_key")
        response = call.blackboard.get("selection_response_key")
        if not isinstance(context, Mapping):
            raise ProgramAssistantPortError("selection context must be an object")
        if not isinstance(response, Mapping):
            raise ProgramAssistantPortError("selection response must be an object")
        manifest = self._manifests.find(
            context.get("scene_context_id"), at="blackboard.selection_context_key"
        )
        try:
            output = validate_scene_selection(
                selection_context=context,
                scene_context_json=manifest,
                selection_response=response,
                allow_no_match=call.parameters.get("allow_no_match", False),
                allow_ambiguous=call.parameters.get("allow_ambiguous", False),
            )
        except SceneSelectionError as exc:
            raise ModelNodeFailure(exc.reason_code, str(exc), outside_text=True) from exc
        return {"output": output, "metadata": {}}

    # -- Query model --------------------------------------------------------

    def _template_variables(
        self, call: ModelCall, declared: Mapping[str, str]
    ) -> tuple[dict[str, Any], dict[str, str]]:
        captured = call.parameters.get("template_variables", {})
        if not isinstance(captured, Mapping) or sorted(captured) != sorted(declared):
            raise ModelNodeFailure(
                "model_template_variables_mismatched",
                "captured template variables differ from the retained template",
                problem=problem("parameters.template_variables", "mismatch"),
            )
        raw_values: dict[str, Any] = {}
        prompt_values: dict[str, str] = {}
        for variable_id, variable_type in sorted(declared.items()):
            value = _thaw(captured[variable_id])
            if isinstance(value, tuple):
                value = list(value)
            if not _template_value_matches(variable_type, value):
                raise ModelNodeFailure(
                    "model_template_variables_mismatched",
                    f"template variable {variable_id!r} is not a {variable_type} value",
                    {"variable_id": variable_id, "variable_type": variable_type},
                    problem=problem(
                        f"parameters.template_variables[{variable_id}]", "wrong_type"
                    ),
                )
            if variable_type == "scene_context":
                # The kept manifest enters the prompt and, as before, the
                # attempt's audited argument values.
                value = self._manifests.find(
                    value, at=f"parameters.template_variables[{variable_id}]"
                )
            raw_values[variable_id] = value
            prompt_values[variable_id] = _stringify_template_value(value)
        return raw_values, prompt_values

    def _attachment(self, call: ModelCall) -> Mapping[str, Any] | None:
        kind = call.parameters.get("scene_attachment", "none")
        if kind == "none":
            return None
        if kind == "state_json":
            return {
                "kind": "state_json",
                "state_json": self._scene_source.state_json(self._deployment(call)),
            }
        if kind == "snapshot_image":
            if self._snapshot_source is None:
                raise ModelNodeFailure(
                    "model_snapshot_image_source_unavailable",
                    "no Program snapshot source is configured",
                )
            if call.cancel_event.is_set():
                raise ModelNodeFailure("model_request_cancelled", "model request was cancelled")
            assert call.deadline_s is not None
            remaining_s = call.deadline_s - self.clock()
            if remaining_s <= 0.0:
                raise ModelNodeFailure(
                    "model_request_timeout", "model request timed out before snapshot capture"
                )
            try:
                attachment = self._snapshot_source.capture_snapshot(
                    width=call.parameters.get("scene_snapshot_width", 640),
                    height=call.parameters.get("scene_snapshot_height", 480),
                    image_format=call.parameters.get("scene_snapshot_format", "jpeg"),
                    transport=call.parameters.get("scene_snapshot_transport", "inline_data_url"),
                    timeout_s=remaining_s,
                    cancel_event=call.cancel_event,
                )
            except ProgramSnapshotSourceError as exc:
                raise ModelNodeFailure(
                    exc.reason_code, str(exc), outside_text=exc.cause is None, cause=exc.cause
                ) from exc
            except Exception as exc:
                raise ModelNodeFailure(
                    "model_snapshot_capture_failed",
                    "Program snapshot capture failed",
                    cause=FailureCause("assistant_task_failed", str(exc)),
                ) from exc
            if call.cancel_event.is_set():
                raise ModelNodeFailure("model_request_cancelled", "model request was cancelled")
            try:
                return validate_program_snapshot_attachment(attachment)
            except ProgramAssistantPortError as exc:
                raise ModelNodeFailure(
                    "model_snapshot_capture_invalid",
                    str(exc),
                    problem=problem("scene_attachment", "invalid_value"),
                    cause=FailureCause("assistant_task_invalid", str(exc)),
                ) from exc
        raise ProgramAssistantPortError("model scene_attachment is invalid")

    @staticmethod
    def _parse_model_response(
        response: ProgramModelResponse,
        *,
        response_mode: str,
        response_tool: Mapping[str, Any] | None,
    ) -> Any:
        if response_mode == "tool_call":
            assert response_tool is not None
            expected_name = response_tool["name"]
            if response.tool_name != expected_name:
                raise ModelNodeFailure(
                    "model_tool_call_mismatched",
                    f"expected model tool {expected_name!r}",
                    {"expected_name": expected_name},
                    problem=problem("response.tool_name", "mismatch"),
                )
            if isinstance(response.tool_arguments, Mapping):
                return _thaw(response.tool_arguments)
            parsed = _parse_json_text(response.tool_arguments)
        else:
            parsed = _parse_json_text(response.text)
        if parsed is None:
            raise ModelNodeFailure(
                "model_response_parse_failed",
                "model response is not valid bounded JSON",
                problem=problem("response", "syntax"),
            )
        return parsed

    def _begin_model_attempt(
        self,
        call: ModelCall,
        *,
        ordinal: int,
        assistant: Mapping[str, Any],
        endpoint: Mapping[str, Any],
        template: Mapping[str, Any],
        prompt: str,
        raw_variables: Mapping[str, Any],
        attachment: Mapping[str, Any] | None,
    ) -> None:
        # One model call per (run, node attempt, ordinal): a class 2 key
        # whose phase is the model-attempt base plus the ordinal (P-22 (a)).
        attempt_id = format_request_key(
            program_key(call.program_run_id, call.node_attempt_id, model_attempt_phase(ordinal))
        )
        audit_policy = assistant["audit_policy"]
        record = {
            "schema_version": "manyforge.program_model_attempt.v3",
            "model_attempt_id": attempt_id,
            "application_start_id": self._application_start_id,
            "program_run_id": call.program_run_id,
            "node_instance_id": call.node_instance_id,
            "node_attempt_id": call.node_attempt_id,
            "external_attempt_index": ordinal,
            "assistant_projection_digest": assistant.get("projection_digest"),
            "model_endpoint_alias": endpoint["model_endpoint_alias"],
            "external_resource_alias": endpoint["external_resource_alias"],
            "model_id": endpoint["model_id"],
            "prompt_template_id": template["prompt_template_id"],
            "prompt_template_version": template["version"],
            "prompt_template_digest": template["content_digest"],
            "prompt_digest": _DIGEST_PREFIX + sha256(prompt.encode("utf-8")).hexdigest(),
            "argument_digests": {
                variable_id: _sha256_json(value, field=f"template variable {variable_id!r}")
                for variable_id, value in raw_variables.items()
            },
            "attachment_digest": (
                None if attachment is None else _sha256_json(attachment, field="model attachment")
            ),
            "audit_policy": dict(audit_policy),
            "prompt_text": prompt if audit_policy["store_full_prompts"] else None,
            "argument_values": (
                None if audit_policy["redact_argument_values"] else _thaw(raw_variables)
            ),
        }
        try:
            frozen_record = MappingProxyType(
                _bounded_json_copy(
                    record,
                    field="Program model-attempt initial record",
                    maximum_bytes=_MAX_MODEL_AUDIT_RECORD_BYTES,
                )
            )
        except ValueError as exc:
            raise ModelNodeFailure(
                "model_audit_record_invalid",
                str(exc),
                problem=problem("audit_record", "too_large"),
                outside_text=True,
            ) from exc
        with call.audit_lock:
            if ordinal in call.external_attempts:
                raise ModelNodeFailure(
                    "model_audit_identity_conflict", "external model attempt ordinal was reused"
                )
            call.external_attempts[ordinal] = _ExternalAttempt(
                ordinal,
                self.clock(),
                frozen_record,
                audit_policy["store_full_responses"],
            )

    def commit_model_attempt(
        self,
        call: ModelCall,
        ordinal: int,
        *,
        outcome: str,
        failure: ModelNodeFailure | None = None,
        response: ProgramModelResponse | None = None,
        raw_response: Any = None,
        validated_output: Any = None,
    ) -> bool:
        """Commits the attempt's terminal record on M5 before returning.

        False when it was already terminal. A refused or failed commit is
        the node's typed failure ``model_audit_commit_failed`` (OD-425 (4)).
        """

        if outcome not in _ATTEMPT_OUTCOMES:
            raise ModelNodeFailure(
                "model_audit_outcome_invalid", "external model attempt outcome is unsupported"
            )
        with call.audit_lock:
            try:
                attempt = call.external_attempts[ordinal]
            except KeyError as exc:
                raise ModelNodeFailure(
                    "model_audit_identity_missing", "external model attempt was not registered"
                ) from exc
            if attempt.terminal_outcome is not None:
                return False
            if attempt.pending_terminal_record is None:
                completed_at_ns = self._clock_ns()
                try:
                    occurred_at_ns = nonnegative_int64_value(completed_at_ns)
                except ValueError as exc:
                    raise ModelNodeFailure(
                        "model_audit_record_invalid",
                        "model-attempt terminal time is outside its bound",
                        problem=problem("occurred_at_ns", "out_of_range"),
                    ) from exc
                completed_at_s = completed_at_ns / 1_000_000_000
                try:
                    occurred_at_utc_ns = nonnegative_int64_value(self._wall_clock())
                except (TypeError, ValueError) as exc:
                    raise ModelNodeFailure(
                        "model_audit_record_invalid",
                        "model-attempt UTC time is invalid",
                        problem=problem("occurred_at_utc_ns", "invalid_value"),
                    ) from exc
                response_digest = None
                if raw_response is not None:
                    response_digest = (
                        _DIGEST_PREFIX + sha256(_raw_response_bytes(raw_response)).hexdigest()
                    )
                attempt.pending_terminal_record = MappingProxyType(
                    _bounded_json_copy(
                        {
                            **dict(attempt.record),
                            "outcome": outcome,
                            "error_code": None if failure is None else failure.reason_code,
                            # v3: null on success, else the typed error; its
                            # outside text is kept whole up to History's
                            # record ceiling (OD-506 (77) S2, OD-501 (3)).
                            "error": None if failure is None else _record_error(failure),
                            "response_digest": response_digest,
                            "validated_output_digest": (
                                None
                                if validated_output is None
                                else _sha256_json(validated_output, field="validated model output")
                            ),
                            "model_version": _bounded_nfc_text(
                                "" if response is None else response.model_version,
                                maximum_bytes=_MAX_MODEL_VERSION_BYTES,
                            ),
                            "occurred_at_ns": occurred_at_ns,
                            "occurred_at_utc_ns": occurred_at_utc_ns,
                            "latency_ms": min(
                                _MAX_TIMEOUT_S * 1_000.0,
                                max(0.0, (completed_at_s - attempt.started_at_s) * 1_000.0),
                            ),
                            "usage": (
                                None
                                if response is None or response.usage is None
                                else dict(response.usage)
                            ),
                            "response_value": (
                                _thaw(raw_response)
                                if attempt.store_full_response and raw_response is not None
                                else None
                            ),
                        },
                        field="Program model-attempt terminal record",
                        maximum_bytes=_MAX_MODEL_AUDIT_CANDIDATE_BYTES,
                    )
                )
            record = attempt.pending_terminal_record
            attempt.history_event_id = self._commit_to_history(record)
            attempt.terminal_outcome = record["outcome"]
            return True

    def attempt_history_event_id(self, call: ModelCall, ordinal: int) -> str | None:
        """The History record of the call's attempt ``ordinal`` (it keeps the
        attempt's whole failure text), once committed."""

        with call.audit_lock:
            attempt = call.external_attempts.get(ordinal)
            return None if attempt is None else attempt.history_event_id

    def commit_active_model_attempt(
        self, call: ModelCall, *, outcome: str, failure: ModelNodeFailure
    ) -> bool | None:
        """Ends the call's open external attempt (a cancel or the timeout).

        None: the call made no external attempt; False: its last attempt was
        already terminal (its own result settles the call).
        """

        with call.audit_lock:
            active = [
                ordinal
                for ordinal, attempt in call.external_attempts.items()
                if attempt.terminal_outcome is None
            ]
            has_attempts = bool(call.external_attempts)
            if active:
                ordinal = max(active)
                # A pending terminal record (an earlier refused commit) is
                # re-sent as it is; outcome and failure apply only without one.
                return self.commit_model_attempt(call, ordinal, outcome=outcome, failure=failure)
        return False if has_attempts else None

    def _query_model(self, call: ModelCall) -> dict[str, Any]:
        assistant = _assistant(call)
        if assistant is None:
            raise ModelNodeFailure(
                "model_contract_unavailable",
                "query_model has no retained assistant contract",
                problem=problem("assistant", "missing"),
            )
        assert call.started_at_s is not None and call.deadline_s is not None
        started_at_s, deadline_s = call.started_at_s, call.deadline_s
        parameters = call.parameters
        endpoint = assistant.get("endpoint")
        template = assistant.get("template")
        if not isinstance(endpoint, Mapping) or not isinstance(template, Mapping):
            raise ModelNodeFailure(
                "model_contract_unavailable",
                "query_model endpoint or template is absent from the captured contract",
                problem=problem(
                    "assistant.endpoint"
                    if not isinstance(endpoint, Mapping)
                    else "assistant.template",
                    "missing",
                ),
            )
        endpoint_alias = endpoint["model_endpoint_alias"]
        ai_model = assistant.get("ai_model")
        if not isinstance(ai_model, Mapping):
            raise ModelNodeFailure(
                "assistant_ai_model_absent",
                f"model endpoint {endpoint_alias!r} has no AI model component "
                "in the active Deployment",
                {"endpoint_alias": endpoint_alias},
                problem=problem("assistant.ai_model", "missing"),
            )
        try:
            self._model_transport.validate_endpoint(
                model_endpoint_alias=endpoint_alias,
                external_resource_alias=endpoint["external_resource_alias"],
                model_id=endpoint["model_id"],
                request_contract=endpoint["request_contract"],
            )
        except Exception as exc:
            raise ModelNodeFailure(
                "assistant_task_invalid",
                f"model endpoint {endpoint_alias!r} is not available to the selected site "
                "transport",
                {"endpoint_alias": endpoint_alias},
                problem=problem("assistant.endpoint", "unavailable"),
                cause=FailureCause("assistant_task_failed", str(exc)),
            ) from exc
        raw_variables, prompt_variables = self._template_variables(call, template["variables"])
        declaration = _context_member(call, "output_declaration")
        if not isinstance(declaration, Mapping):
            raise ProgramAssistantPortError("query_model output key is not one declared model_response")
        schema_template = _json_schema(declaration, raw_variables)
        try:
            output_schema = _resolve_output_schema_template(schema_template, raw_variables)
            prompt = _render_prompt_template(template["template_text"], prompt_variables)
        except (ModelOutputValidationError, TypeError, ValueError) as exc:
            raise ModelNodeFailure(
                "model_output_contract_invalid",
                str(exc),
                problem=problem("output_declaration", "invalid_value"),
                outside_text=True,
            ) from exc
        response_contract = template["response_contract"]
        response_mode = response_contract["response_mode"]
        response_tool = None
        if response_mode == "tool_call":
            try:
                response_tool = _resolve_response_tool_template(
                    {
                        "name": response_contract["tool_name"],
                        "description": response_contract["tool_description"],
                        "parameters": schema_template,
                    },
                    raw_variables,
                )
            except (ModelOutputValidationError, TypeError, ValueError) as exc:
                raise ModelNodeFailure(
                    "model_output_contract_invalid",
                    str(exc),
                    problem=problem("response_contract", "invalid_value"),
                    outside_text=True,
                ) from exc
        attachment = self._attachment(call)
        timeout_s = deadline_s - started_at_s
        minimum_confidence = (
            parameters.get("min_confidence", 0.0)
            if "confidence" in output_schema["properties"] else None
        )
        retry = parameters.get("retry_on_parse_failure", False) is True
        prompt_attempt = prompt
        response: ProgramModelResponse | None = None
        parsed: Any = None
        raw_response: Any = None
        attempt = 0
        for attempt in range(2 if retry else 1):
            if call.cancel_event.is_set():
                raise ModelNodeFailure("model_request_cancelled", "model request was cancelled")
            remaining_s = min(timeout_s, deadline_s - self.clock())
            if remaining_s <= 0.0:
                raise ModelNodeFailure("model_request_timeout", "model request timed out")
            request = ProgramModelRequest(
                model_endpoint_alias=endpoint_alias,
                external_resource_alias=endpoint["external_resource_alias"],
                model_id=endpoint["model_id"],
                base_url=ai_model["base_url"],
                api_key_env=ai_model["api_key_env"],
                prompt_template_id=template["prompt_template_id"],
                prompt_template_version=template["version"],
                prompt_template_digest=template["content_digest"],
                prompt=prompt_attempt,
                timeout_s=remaining_s,
                max_output_tokens=endpoint["request_contract"]["max_output_tokens"],
                response_mode=response_mode,
                tool_call_family=endpoint["request_contract"]["tool_call_family"],
                response_tool=response_tool,
                attachment=attachment,
            )
            ordinal = attempt + 1
            self._begin_model_attempt(
                call,
                ordinal=ordinal,
                assistant=assistant,
                endpoint=endpoint,
                template=template,
                prompt=prompt_attempt,
                raw_variables=raw_variables,
                attachment=attachment,
            )
            try:
                response = self._model_transport.complete(request, call.cancel_event)
            except Exception as exc:
                if call.cancel_event.is_set():
                    cancelled = ModelNodeFailure(
                        "model_request_cancelled", "model request was cancelled"
                    )
                    self.commit_model_attempt(
                        call, ordinal, outcome="cancelled", failure=cancelled
                    )
                    raise cancelled from exc
                timed_out = self.clock() >= deadline_s or isinstance(exc, TimeoutError)
                reason = (
                    exc.reason_code
                    if isinstance(exc, ProgramModelTransportError) and exc.reason_code is not None
                    else "model_request_timeout"
                    if timed_out
                    else "model_request_failed"
                )
                failed = ModelNodeFailure(reason, str(exc), outside_text=True)
                self.commit_model_attempt(
                    call,
                    ordinal,
                    outcome="timeout" if reason == "model_request_timeout" else "transport_error",
                    failure=failed,
                )
                failed.history_event_id = self.attempt_history_event_id(call, ordinal)
                raise failed from exc
            if not isinstance(response, ProgramModelResponse):
                invalid = ModelNodeFailure(
                    "model_transport_response_invalid",
                    "model transport returned an invalid response type",
                )
                self.commit_model_attempt(call, ordinal, outcome="invalid_response", failure=invalid)
                raise invalid
            raw_response = response.tool_arguments if response_mode == "tool_call" else response.text
            if isinstance(raw_response, Mapping):
                raw_response = _thaw(raw_response)
            if call.cancel_event.is_set():
                cancelled = ModelNodeFailure("model_request_cancelled", "model request was cancelled")
                self.commit_model_attempt(
                    call,
                    ordinal,
                    outcome="cancelled",
                    failure=cancelled,
                    response=response,
                    raw_response=raw_response,
                )
                raise cancelled
            try:
                parsed = self._parse_model_response(
                    response, response_mode=response_mode, response_tool=response_tool
                )
            except ModelNodeFailure as exc:
                self.commit_model_attempt(
                    call,
                    ordinal,
                    outcome="parse_error",
                    failure=exc,
                    response=response,
                    raw_response=raw_response,
                )
                if exc.reason_code != "model_response_parse_failed" or attempt != 0 or not retry:
                    raise
                prompt_attempt = prompt + _PARSE_RETRY_SUFFIX
                continue
            break
        assert response is not None
        scene_program = {
            "scene": [
                {"scene_resource_id": resource_id}
                for resource_id in _context_member(call, "scene_resource_ids") or ()
            ]
        }
        failure: ModelNodeFailure | None = None
        confidence: float | None = None
        try:
            # The confidence gate is applied here, typed: a reply below the
            # step's minimum is its own failure, not a schema finding.
            confidence = _validate_model_output(parsed, output_schema, min_confidence=None)
            if minimum_confidence is not None:
                if not isinstance(minimum_confidence, (int, float)) or isinstance(minimum_confidence, bool):
                    raise ModelOutputValidationError("min_confidence: expected a finite number")
                try:
                    minimum = float(minimum_confidence)
                except OverflowError as exc:
                    raise ModelOutputValidationError("min_confidence: expected a finite number") from exc
                if not math.isfinite(minimum):
                    raise ModelOutputValidationError("min_confidence: expected a finite number")
                if confidence is None:
                    raise ModelOutputValidationError(
                        "min_confidence requires a declared numeric confidence output"
                    )
                if confidence < minimum:
                    failure = ModelNodeFailure(
                        "model_confidence_below_threshold",
                        f"$.confidence: {confidence} is below minimum {minimum}",
                        problem=problem("confidence", "out_of_range", confidence),
                    )
            if failure is None:
                _validate_program_model_outputs(
                    parsed,
                    declaration,
                    scene_program,
                    lambda frame: self._scene_source.validate_component_frame(
                        self._deployment(call), frame
                    ),
                )
        except (ModelOutputValidationError, ProgramAssistantPortError) as exc:
            failure = ModelNodeFailure(
                "model_response_schema_invalid",
                str(exc),
                problem=problem("response", "mismatch"),
                outside_text=True,
            )
            failure.__cause__ = exc
        if failure is not None:
            below = failure.reason_code == "model_confidence_below_threshold"
            self.commit_model_attempt(
                call,
                attempt + 1,
                outcome="confidence_below_threshold" if below else "schema_error",
                failure=failure,
                response=response,
                raw_response=raw_response,
            )
            failure.history_event_id = self.attempt_history_event_id(call, attempt + 1)
            raise failure
        completed_at = self.clock()
        if completed_at > deadline_s:
            timed_out_failure = ModelNodeFailure("model_request_timeout", "model request timed out")
            self.commit_model_attempt(
                call,
                attempt + 1,
                outcome="timeout",
                failure=timed_out_failure,
                response=response,
                raw_response=raw_response,
            )
            raise timed_out_failure
        self.commit_model_attempt(
            call,
            attempt + 1,
            outcome="success",
            response=response,
            raw_response=raw_response,
            validated_output=parsed,
        )
        response_bytes = _raw_response_bytes(raw_response)
        audit = assistant["audit_policy"]
        metadata: dict[str, Any] = {
            "assistant_projection_digest": assistant.get("projection_digest"),
            "argument_digests": {
                variable_id: _sha256_json(value, field=f"template variable {variable_id!r}")
                for variable_id, value in raw_variables.items()
            },
            "confidence": confidence,
            "latency_ms": max(0.0, (completed_at - started_at_s) * 1_000.0),
            "model_call_attempt_count": attempt + 1,
            "model_endpoint_alias": endpoint_alias,
            "model_response_digest": _DIGEST_PREFIX + sha256(response_bytes).hexdigest(),
            "model_version": response.model_version,
            "prompt_digest": _DIGEST_PREFIX + sha256(prompt_attempt.encode("utf-8")).hexdigest(),
            "prompt_template_digest": template["content_digest"],
            "prompt_template_id": template["prompt_template_id"],
            "prompt_template_version": template["version"],
        }
        if attempt > 0:
            metadata["initial_prompt_digest"] = (
                _DIGEST_PREFIX + sha256(prompt.encode("utf-8")).hexdigest()
            )
        if attachment is not None:
            metadata["attachment_digest"] = _sha256_json(attachment, field="model attachment")
            if attachment.get("kind") == "snapshot_image":
                metadata["snapshot_source"] = _thaw(attachment["source"])
        if audit["redact_argument_values"] is not True:
            metadata["template_variables"] = _thaw(raw_variables)
        if audit["store_full_prompts"] is True:
            metadata["prompt"] = prompt_attempt
            if attempt > 0:
                metadata["initial_prompt"] = prompt
        if audit["store_full_responses"] is True:
            metadata["raw_response"] = _thaw(raw_response)
        if response.usage is not None:
            metadata["usage"] = dict(response.usage)
        return {"output": parsed, "metadata": metadata, "completed_at_s": completed_at}


__all__ = [
    "MODEL_NODE_IDS",
    "CapturedDeployment",
    "ModelAuditSink",
    "ModelCall",
    "ModelNodeFailure",
    "ModelNodeService",
    "authored_failure_policy",
]
