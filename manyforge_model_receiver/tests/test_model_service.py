"""The model nodes at the receiver (S2.6).

Ported from ``manyforge_behavior/tests/test_assistant_program_port.py`` (the
24 kept tests of the phase 0 inventory). Each keeps its name; a test whose
expectation changed says why in its docstring:

- per-run ``bind`` checks become per-request refusals here; the run-start
  check is the engine's (S2.7, Describe);
- the task table, its slot reuse and ``unbind`` are gone; the receiver's only
  state between requests is the current run's scene-selection manifests;
- an audit commit that fails is the node's typed failure and is not
  retried (OD-425 (4)).
"""

from __future__ import annotations

import base64
from copy import deepcopy
from hashlib import sha256
from pathlib import Path
from threading import Event, Thread
import json
import time
from typing import Any, Mapping

import pytest
import rfc8785

from manyforge_behavior.assistant_program_port import (
    HeadlessProgramSceneSource,
    ProgramAssistantPortError,
    ProgramModelRequest,
    ProgramModelResponse,
    ProgramModelTransportError,
    ProgramSnapshotSourceError,
)
from manyforge_behavior.assistant_program_port import _MAX_MODEL_AUDIT_RECORD_BYTES
from manyforge_behavior.catalog import NodeCatalog
from manyforge_behavior.scene_selection import (
    SceneSelectionError,
    build_scene_selection_context,
    validate_scene_selection,
)
from manyforge_behavior.program import Program, ProgramTreeNode
from manyforge_behavior.text_capacities import PROGRAM_VALUE_BYTES
from manyforge_model_receiver.audit import ModelAttemptAuditCommitError, cause_of
from manyforge_model_receiver.receiver import ModelReceiver
from manyforge_model_receiver.service import (
    SCENE_SELECTION_BUILD_SCHEMA,
    CapturedDeployment,
    ModelCall,
    ModelNodeFailure,
    ModelNodeService,
    _SceneSelectionManifests,
    _record_error,
    authored_failure_policy,
)


_ROOT = Path(__file__).resolve().parents[2]
_APPLICATION_START_ID = "3f9a00000000002a"
_DIGEST_A = "sha256:" + "a" * 64
_DIGEST_B = "sha256:" + "b" * 64
_DIGEST_C = "sha256:" + "c" * 64
_DIGEST_D = "sha256:" + "d" * 64
_DIGEST_E = "sha256:" + "e" * 64
_JPEG = b"\xff\xd8\xff\xe0manyforge-snapshot"


def _catalog() -> NodeCatalog:
    return NodeCatalog(_ROOT / "manyforge_behavior/resources/node_catalog.yaml")


def _program(filename: str = "semantic_shape_pick.program.yaml") -> Program:
    return Program(_ROOT / "examples" / filename, _catalog())


def _walk(node: ProgramTreeNode) -> tuple[ProgramTreeNode, ...]:
    return (node, *(nested for child in node.children for nested in _walk(child)))


def _node(program: Program, instance_id: str) -> ProgramTreeNode:
    return next(node for node in _walk(program.tree) if node.instance_id == instance_id)


def _assistant_projection() -> dict[str, Any]:
    return {
        "ai_models": [
            {
                "api_key_env": None,
                "base_url": "http://chat.test/v1",
                "controllable_component_id": "chat_model",
                "model": "chat-model-v1",
            },
            {
                "api_key_env": "MANYFORGE_AI_TEST_TOKEN",
                "base_url": "http://models.test/v1",
                "controllable_component_id": "selection_model",
                "model": "selection-model-v1",
            },
            {
                "api_key_env": None,
                "base_url": "http://vision.test/v1",
                "controllable_component_id": "vision_model",
                "model": "vision-model-v1",
            },
        ],
        "api_version": "manyforge.retained_assistant.v3",
        "projection_digest": _DIGEST_D,
        "audit_policy": {
            "redact_argument_values": True,
            "store_full_prompts": False,
            "store_full_responses": False,
        },
        "model_endpoint_aliases": [
            {
                "model_endpoint_alias": "selection_model",
                "external_resource_alias": "selection_model",
                "model_id": "selection-model-v1",
                "request_contract": {
                    "default_timeout_s": 30.0,
                    "max_output_tokens": 384,
                    "supported_image_transports": [],
                    "supports_image_input": False,
                    "supports_json_object": True,
                    "supports_response_tools": True,
                    "tool_call_family": "openai_chat_tools",
                },
            }
        ],
        "modes": [],
        "prompt_templates": [
            {
                "content_digest": _DIGEST_E,
                "prompt_template_id": "select_scene_object_v1",
                "response_contract": {
                    "response_mode": "tool_call",
                    "tool_description": "Choose one candidate scene object.",
                    "tool_name": "select_scene_object",
                },
                "template_text": (
                    "Select for {{selection_request_text}} from "
                    "{{candidate_object_ids}} using {{scene_context}}"
                ),
                "variables": {
                    "candidate_object_ids": "string_list",
                    "scene_context": "scene_context",
                    "selection_request_text": "string",
                },
                "version": "1",
            }
        ],
        "instruments": {
            "api_version": "manyforge.assistant_instrument_registry.v1",
            "registry_digest": _DIGEST_A,
            "skills": [],
            "tools": [],
            "nodes": [],
        },
    }


def _vision_assistant_projection(template_id: str) -> dict[str, Any]:
    projection = _assistant_projection()
    projection["model_endpoint_aliases"] = [
        {
            "model_endpoint_alias": "vision_model",
            "external_resource_alias": "vision_model",
            "model_id": "vision-model-v1",
            "request_contract": {
                "default_timeout_s": 90.0,
                "max_output_tokens": 384,
                "supported_image_transports": ["inline_data_url"],
                "supports_image_input": True,
                "supports_json_object": True,
                "supports_response_tools": False,
                "tool_call_family": "openai_chat_tools",
            },
        }
    ]
    projection["prompt_templates"] = [
        {
            "content_digest": _DIGEST_E,
            "prompt_template_id": template_id,
            "response_contract": {"response_mode": "json_object"},
            "template_text": "Return one bounded vision result.",
            "variables": {},
            "version": "1",
        }
    ]
    return projection


def _row(rows: list[dict[str, Any]], key: str, wanted: Any) -> dict[str, Any] | None:
    return next((row for row in rows if row.get(key) == wanted), None)


def _context(
    program: Program,
    parameters: Mapping[str, Any],
    *,
    assistant_projection: Mapping[str, Any] | None = None,
) -> dict[str, Any]:
    """The request's `context` as the engine builds it (model_requests.cpp)."""

    root = program.to_dict()
    assistant = None
    if assistant_projection is not None:
        endpoint = _row(
            assistant_projection["model_endpoint_aliases"],
            "model_endpoint_alias",
            parameters.get("model_endpoint_alias"),
        )
        assistant = {
            "audit_policy": deepcopy(assistant_projection["audit_policy"]),
            "projection_digest": assistant_projection["projection_digest"],
            "endpoint": deepcopy(endpoint),
            "ai_model": (
                None
                if endpoint is None
                else deepcopy(
                    _row(
                        assistant_projection["ai_models"],
                        "controllable_component_id",
                        endpoint["external_resource_alias"],
                    )
                )
            ),
            "template": deepcopy(
                _row(
                    assistant_projection["prompt_templates"],
                    "prompt_template_id",
                    parameters.get("prompt_template_id"),
                )
            ),
        }
    declarations = {
        row["key"]: row for row in (root.get("blackboard") or {}).get("keys", ())
    }
    return {
        "assistant": assistant,
        "graph_revision": _DIGEST_D,
        "output_declaration": deepcopy(declarations.get(parameters.get("output_key"))),
        "retained_bundle_id": _DIGEST_C,
        "scene_resource_ids": sorted(row["scene_resource_id"] for row in root.get("scene", ())),
    }


_ATTEMPTS: dict[str, int] = {}


def _call(
    node_id: str,
    parameters: Mapping[str, Any],
    *,
    program: Program | None = None,
    assistant_projection: Mapping[str, Any] | None = None,
    blackboard: Mapping[str, Any] | None = None,
    attempt: str = "attempt-1",
) -> ModelCall:
    number = _ATTEMPTS.setdefault(attempt, len(_ATTEMPTS) + 1)
    context = _context(program or _program(), parameters, assistant_projection=assistant_projection)
    if node_id != "assistant.query_model" and context["assistant"] is not None:
        # The selection nodes' `context.assistant` carries the projection's
        # audit policy and digest only (l3.fbs ModelAssistantContext,
        # model_requests.cpp AssistantContext; C13).
        context["assistant"] = {
            key: context["assistant"][key] for key in ("audit_policy", "projection_digest")
        }
    return ModelCall(
        node_id=node_id,
        program_run_id=1,
        node_instance_id="node-1",
        node_attempt_id=number,
        parameters=dict(parameters),
        blackboard=dict(blackboard or {}),
        context=context,
    )


def _scene_object(
    resource_id: str,
    *,
    position: tuple[float, float, float],
    shape: str = "box",
    carried: bool = False,
) -> dict[str, Any]:
    collision_shape: dict[str, Any]
    if shape == "sphere":
        collision_shape = {"type": "sphere", "radius_m": 0.01}
    else:
        collision_shape = {"type": "box", "dimensions_m": {"x": 0.02, "y": 0.02, "z": 0.02}}
    placement = (
        {
            "kind": "carried",
            "carried_object_attachment_id": f"attachment.{resource_id}",
            "carried_object_attachment_revision": _DIGEST_A,
        }
        if carried
        else {
            "kind": "cell_fixed",
            "cell_id": "cell-a",
            "pose_in_cell": {
                "position_m": {"x": position[0], "y": position[1], "z": position[2]},
                "orientation_xyzw": [0.0, 0.0, 0.0, 1.0],
            },
        }
    )
    return {
        "scene_resource_id": resource_id,
        "collision_shapes": [collision_shape],
        "placement": placement,
        "provider_evidence": None,
    }


def _posed(resource_id: str, y: float, shape: str = "box") -> dict[str, Any]:
    return {
        **_scene_object(resource_id, position=(0.4, y, 0.009), shape=shape),
        "pose_in_cell": {
            "position_m": {"x": 0.4, "y": y, "z": 0.009},
            "orientation_xyzw": [0.0, 0.0, 0.0, 1.0],
        },
        "attached": False,
    }


def _sphere_selection(with_cube: bool = False) -> tuple[dict[str, Any], str]:
    """The pure build: the record's own fields and the manifest text."""

    objects = [_posed("sphere_part", -0.14, "sphere")]
    candidates = ["sphere_part"]
    if with_cube:
        objects.append(_posed("cube_part", 0.14))
        candidates.append("cube_part")
    return build_scene_selection_context(
        selection_request_text="Select the sphere object.",
        scene_objects=objects,
        candidate_object_ids=candidates,
        frame_id="cell-a",
    )


# The build node attempts that published the two sphere manifests in run 1.
_SPHERE_BUILD_ATTEMPTS = {False: 900_001, True: 900_002}


def _sphere_build(with_cube: bool) -> ModelCall:
    attempt = _SPHERE_BUILD_ATTEMPTS[with_cube]
    return ModelCall(
        node_id="assistant.build_scene_selection",
        program_run_id=1,
        node_instance_id=f"sphere-build-{attempt}",
        node_attempt_id=attempt,
        parameters={},
        blackboard={},
        context=None,
    )


def _keep_sphere_manifests(service: ModelNodeService) -> ModelNodeService:
    """Admits and publishes both sphere manifests in ``service`` as its build
    node does, so a query or validation of run 1 finds them."""

    for with_cube in _SPHERE_BUILD_ATTEMPTS:
        build = _sphere_build(with_cube)
        service._manifests.admit(build)
        published = service._manifests.publish(build, _sphere_selection(with_cube)[1])
        assert published == _sphere_context(with_cube)["scene_context_id"]
    return service


def _sphere_context(with_cube: bool = False) -> dict[str, Any]:
    """The build node's record whose manifest ``_keep_sphere_manifests`` publishes."""

    record, _manifest = _sphere_selection(with_cube)
    return {
        **record,
        "scene_context_id": _SceneSelectionManifests.context_id(_sphere_build(with_cube)),
    }


class _SceneTransport:
    def __init__(self, objects: list[dict[str, Any]] | None = None) -> None:
        self.objects = objects or []
        self.resolved_poses: dict[str, dict[str, Any]] = {}
        self.pose_queries: list[dict[str, Any]] = []
        self.mutate_pose_response = False
        self.advance_pose_response = 0
        self.revision = {
            "retained_bundle_id": _DIGEST_C,
            "graph_revision": _DIGEST_D,
            "scene_revision": {"scene_id": _DIGEST_A, "revision_id": 7, "content_hash": _DIGEST_B},
        }

    def scene(self) -> dict[str, Any]:
        return {
            "schema_version": "manyforge.scene_projection.v2",
            "projection_generation": 7,
            "logical_scene": {
                "available": True,
                "freshness": "fresh",
                "known_gaps": [],
                "payload": {
                    "api_version": "manyforge.logical_scene_source.v1",
                    "access": {
                        "active_projection": deepcopy(self.revision),
                        "phase": "active",
                        "projection_leases_open": True,
                        "scene_writes_open": True,
                    },
                    "snapshot": {
                        "cell_id": "cell-a",
                        "revision": deepcopy(self.revision["scene_revision"]),
                        "transaction_sequence": 1,
                        "topology_epoch": 1,
                        "policy_epoch": 1,
                        "configured_collision_policy": {},
                        "objects": deepcopy(self.objects),
                        "carried_object_attachments": [],
                    },
                },
            },
            "scene_runtime": {},
        }

    def resolve_scene_resources(self, query: Mapping[str, Any]) -> dict[str, Any]:
        self.pose_queries.append(deepcopy(dict(query)))
        response = {
            "api_version": "manyforge.scene_resource_pose_response.v1",
            "poses": [
                {
                    "scene_resource_id": resource_id,
                    "pose_in_cell": deepcopy(self.resolved_poses[resource_id]),
                }
                for resource_id in query["scene_resource_ids"]
            ],
            "projection_revision": deepcopy(query["expected_projection_revision"]),
        }
        if self.mutate_pose_response:
            response["projection_revision"]["graph_revision"] = _DIGEST_A
        if self.advance_pose_response:
            revision = response["projection_revision"]["scene_revision"]
            response["projection_revision"]["scene_revision"] = {
                **revision,
                "revision_id": revision["revision_id"] + self.advance_pose_response,
                "content_hash": _DIGEST_E,
            }
        return response

    def lookup_component_frame(self, request: Mapping[str, Any]) -> dict[str, Any]:
        return {
            **request,
            "schema_version": "manyforge.component_frame_lookup_result.v1",
            "exists": True,
        }


class _ModelTransport:
    def __init__(self, responses: list[ProgramModelResponse] | None = None) -> None:
        self.responses = responses or []
        self.validated: list[dict[str, Any]] = []
        self.requests: list[ProgramModelRequest] = []
        self.reject_validation = False

    def validate_endpoint(self, **endpoint: Any) -> None:
        if self.reject_validation:
            raise RuntimeError("site endpoint is absent")
        self.validated.append(deepcopy(endpoint))

    def complete(self, request: ProgramModelRequest, _cancel_event: Event) -> ProgramModelResponse:
        self.requests.append(request)
        return self.responses.pop(0)


class _LateModelTransport(_ModelTransport):
    def __init__(self, response: ProgramModelResponse) -> None:
        super().__init__([response])
        self.started = Event()
        self.release = Event()

    def complete(self, request: ProgramModelRequest, _cancel_event: Event) -> ProgramModelResponse:
        self.requests.append(request)
        self.started.set()
        assert self.release.wait(timeout=1.0)
        return self.responses.pop(0)


class _SnapshotSource:
    def __init__(self, *, failure: ProgramSnapshotSourceError | None = None) -> None:
        self.failure = failure
        self.requests: list[dict[str, Any]] = []

    def capture_snapshot(self, **parameters: Any) -> Mapping[str, Any]:
        self.requests.append(dict(parameters))
        if self.failure is not None:
            raise self.failure
        return {
            "data_url": "data:image/jpeg;base64," + base64.b64encode(_JPEG).decode("ascii"),
            "kind": "snapshot_image",
            "media_type": "image/jpeg",
            "source": {
                "height": parameters["height"],
                "image_sha256": "sha256:" + sha256(_JPEG).hexdigest(),
                "schema_version": "manyforge.program_snapshot_source.v2",
                "viewer_generation": 19,
                "width": parameters["width"],
            },
            "transport": "inline_data_url",
        }


class _AuditSink:
    def __init__(self, *, failures: int = 0, refusal: dict[str, Any] | None = None) -> None:
        self.records: list[dict[str, Any]] = []
        self.attempted_records: list[dict[str, Any]] = []
        self.failures = failures
        # The History owner's typed refusal the commit raises instead.
        self.refusal = refusal

    def commit(self, record: Mapping[str, Any]) -> str:
        self.attempted_records.append(deepcopy(dict(record)))
        if self.failures:
            self.failures -= 1
            if self.refusal is not None:
                raise ModelAttemptAuditCommitError(
                    "historian_owner_unavailable", cause_of(self.refusal)
                )
            raise RuntimeError("historian unavailable")
        self.records.append(deepcopy(dict(record)))
        # The History record's event id, as the receipt names it.
        return f"event-{len(self.records):032x}"


class _Link:
    """The C++ link as the receiver sees it: answers recorded by request."""

    def __init__(self) -> None:
        self.answers: dict[int, tuple[str, Any]] = {}
        # The request command each result names (its L3Result value, B14).
        self.commands: dict[int, str] = {}
        # The outside text and typed cause each refusal carries.
        self.external_texts: dict[int, dict[str, Any] | None] = {}
        self.causes: dict[int, dict[str, Any] | None] = {}
        self.answered = Event()

    def next_request(self, timeout_s: float) -> None:
        return None

    def send_result(self, request_id: int, command: str, value: dict[str, Any]) -> bool:
        self.commands.setdefault(request_id, command)
        self.answers.setdefault(request_id, ("result", deepcopy(value)))
        self.answered.set()
        return True

    def send_refusal(
        self,
        request_id: int,
        command: str,
        code: str,
        reason: str | None,
        details: dict[str, Any],
        external_text: dict[str, Any] | None = None,
        cause: dict[str, Any] | None = None,
    ) -> bool:
        self.commands.setdefault(request_id, command)
        self.external_texts.setdefault(request_id, deepcopy(external_text))
        self.causes.setdefault(request_id, deepcopy(cause))
        self.answers.setdefault(request_id, ("refusal", (code, reason, deepcopy(details))))
        self.answered.set()
        return True

    def close(self) -> None:
        pass

    def wait(self, request_id: int) -> tuple[str, Any]:
        for _ in range(1_000):
            if request_id in self.answers:
                return self.answers[request_id]
            time.sleep(0.001)
        raise AssertionError("the receiver did not answer")


def _service(
    transport: _ModelTransport | None = None,
    scene: _SceneTransport | None = None,
    *,
    audit: _AuditSink | None = None,
    snapshot: _SnapshotSource | None = None,
    clock_ns: Any = time.monotonic_ns,
    wall_clock: Any = time.time_ns,
) -> ModelNodeService:
    return _keep_sphere_manifests(
        ModelNodeService(
            transport or _ModelTransport(),
            HeadlessProgramSceneSource(scene or _SceneTransport()),
            audit if audit is not None else _AuditSink(),
            application_start_id=_APPLICATION_START_ID,
            snapshot_source=snapshot,
            clock_ns=clock_ns,
            wall_clock=wall_clock,
        )
    )


def _run(service: ModelNodeService, call: ModelCall) -> dict[str, Any]:
    service.open(call)
    return service.run(call)


def _failure(service: ModelNodeService, call: ModelCall) -> ModelNodeFailure:
    with pytest.raises(ModelNodeFailure) as captured:
        _run(service, call)
    return captured.value


def _request(call: ModelCall, request_id: int) -> dict[str, Any]:
    return {
        "request_id": request_id,
        "program_run_id": call.program_run_id,
        "node": {
            "node_instance_id": call.node_instance_id,
            "node_attempt_id": call.node_attempt_id,
        },
        "command": call.node_id,
        "members": {
            "parameters": dict(call.parameters),
            "blackboard": dict(call.blackboard),
            "context": call.context,
        },
    }


def _selection_parameters() -> dict[str, Any]:
    return {
        "selection_request_text": "Select the sphere object.",
        "output_key": "selection.context",
        "object_source": "backend_scene",
        "candidate_object_ids": ["sphere_part", "cube_part"],
        "image_source": "none",
    }


def _query_parameters(
    selection_context: Mapping[str, Any],
    *,
    retry_on_parse_failure: bool = False,
    timeout_s: float = 20.0,
) -> dict[str, Any]:
    return {
        "model_endpoint_alias": "selection_model",
        "prompt_template_id": "select_scene_object_v1",
        "template_variables": {
            "candidate_object_ids": selection_context["candidate_object_ids"],
            "scene_context": selection_context["scene_context_id"],
            "selection_request_text": selection_context["selection_request_text"],
        },
        "scene_attachment": "none",
        "output_key": "selection.response",
        "timeout_s": timeout_s,
        "min_confidence": 0.7,
        "retry_on_parse_failure": retry_on_parse_failure,
    }


def _query(parameters: Mapping[str, Any], *, projection: Any = None, attempt: str = "q") -> ModelCall:
    return _call(
        "assistant.query_model",
        parameters,
        assistant_projection=_assistant_projection() if projection is None else projection,
        attempt=attempt,
    )


def _selected_response() -> ProgramModelResponse:
    return ProgramModelResponse(
        tool_name="select_scene_object",
        tool_arguments={
            "confidence": 0.92,
            "matched_attributes": ["shape=sphere"],
            "outcome": "selected",
            "reason": "sphere requested",
            "selected_object_id": "sphere_part",
        },
        model_version="selection-model-v1.2",
        usage={"input_tokens": 50, "output_tokens": 12},
    )


def _vision(attempt: str, parameters: Mapping[str, Any] | None = None) -> ModelCall:
    program = _program("vision_guided_pose_pick.program.yaml")
    query = _node(program, "infer_grasp_pose")
    return _call(
        "assistant.query_model",
        {**query.parameters, **(parameters or {})},
        program=program,
        assistant_projection=_vision_assistant_projection("infer_grasp_pose_v1"),
        attempt=attempt,
    )


# --- Selection (pure) -------------------------------------------------------


def test_pure_selection_restores_deterministic_context_and_closed_validation() -> None:
    fields, encoded = build_scene_selection_context(
        selection_request_text="Select the sphere object.",
        scene_objects=[_posed("sphere_part", -0.14, "sphere"), _posed("cube_part", 0.14)],
        candidate_object_ids=["sphere_part", "cube_part"],
        frame_id="cell-a",
    )
    context = {**fields, "scene_context_id": "scene-selection-1"}

    assert context["candidate_object_ids"] == ["cube_part", "sphere_part"]
    manifest = json.loads(encoded)
    assert manifest["spatial_semantics"]["rankings"]["left_to_right_by_base_y_desc"] == [
        "cube_part",
        "sphere_part",
    ]
    selected = {
        "confidence": 0.92,
        "matched_attributes": ["shape=sphere"],
        "outcome": "selected",
        "reason": "sphere requested",
        "selected_object_id": "sphere_part",
    }
    assert validate_scene_selection(
        selection_context=context, scene_context_json=encoded, selection_response=selected
    )["selected_object_id"] == "sphere_part"

    tampered = {**context, "candidate_object_ids": ["sphere_part"]}
    with pytest.raises(SceneSelectionError, match="manifest disagrees"):
        validate_scene_selection(
            selection_context=tampered,
            scene_context_json=encoded,
            selection_response={**selected, "matched_attributes": [], "reason": ""},
        )


def test_no_match_and_ambiguous_remain_values_for_the_authored_policy() -> None:
    """CHANGED: the receiver's Validate answers the no-match value itself.

    The port's test wrote it to the runner's value store; the engine writes
    the answer's output (S2.2).
    """

    no_match = {
        "confidence": 0.2,
        "matched_attributes": [],
        "outcome": "no_match",
        "reason": "",
        "selected_object_id": "",
    }
    call = _call(
        "assistant.validate_scene_selection",
        {"allow_no_match": True, "output_key": "selection.validated"},
        blackboard={"selection_context_key": _sphere_context(), "selection_response_key": no_match},
    )
    assert _run(_service(), call)["output"]["outcome"] == "no_match"


@pytest.mark.parametrize(
    ("response", "reason_code"),
    [
        (
            {
                "confidence": 0.92,
                "matched_attributes": [],
                "outcome": "selected",
                "reason": "not in the candidate set",
                "selected_object_id": "table",
            },
            "selected_object_not_in_context",
        ),
        (
            {
                "confidence": 0.2,
                "matched_attributes": [],
                "outcome": "no_match",
                "reason": "",
                "selected_object_id": "",
            },
            "selection_no_match",
        ),
    ],
)
def test_selection_validation_preserves_authored_failure_policy(
    response: dict[str, Any],
    reason_code: str,
) -> None:
    context = _sphere_context()
    manifest = _sphere_selection()[1]
    with pytest.raises(SceneSelectionError) as captured:
        validate_scene_selection(
            selection_context=context, scene_context_json=manifest, selection_response=response
        )
    assert captured.value.reason_code == reason_code

    if response["outcome"] == "no_match":
        assert validate_scene_selection(
            selection_context=context,
            scene_context_json=manifest,
            selection_response=response,
            allow_no_match=True,
        )["outcome"] == "no_match"


# --- The captured contract (was `bind`) ------------------------------------


def test_bind_requires_model_contract_only_for_programs_that_query_models() -> None:
    """CHANGED: the port's bind checks are per request (stateless).

    A selection node needs no contract; a query without the retained
    contract, or whose endpoint the transport refuses, fails typed. The
    refusal at run start is the engine's Describe (S2.7).
    """

    transport = _ModelTransport()
    service = _service(transport)
    selection = _call(
        "assistant.validate_scene_selection",
        {},
        blackboard={
            "selection_context_key": _sphere_context(),
            "selection_response_key": _selected_response().tool_arguments,
        },
    )
    assert _run(service, selection)["output"]["selected_object_id"] == "sphere_part"

    without = _call("assistant.query_model", _query_parameters(_sphere_context()), attempt="nc")
    assert _failure(service, without).reason_code == "model_contract_unavailable"

    transport.reject_validation = True
    refused = _failure(service, _query(_query_parameters(_sphere_context()), attempt="site"))
    assert refused.reason_code == "assistant_task_invalid"
    assert "site transport" in str(refused)


@pytest.mark.parametrize(
    ("variables", "message"),
    [
        (
            {"candidate_object_ids": "string_list", "scene_context": "scene_context"},
            "differ from the retained template",
        ),
        (
            {
                "candidate_object_ids": "string_list",
                "scene_context": "scene_context",
                "selection_request_text": "int64",
            },
            "'selection_request_text' is not a int64 value",
        ),
    ],
)
def test_bind_matches_query_template_variables_to_the_template_types(variables, message) -> None:
    """CHANGED: the template variables are checked against the template per
    request (`model_template_variables_mismatched`), not at bind."""

    projection = _assistant_projection()
    projection["prompt_templates"][0]["variables"] = variables
    transport = _ModelTransport()
    failure = _failure(
        _service(transport),
        _query(_query_parameters(_sphere_context()), projection=projection, attempt=str(variables)),
    )
    assert failure.reason_code == "model_template_variables_mismatched"
    assert message in str(failure)
    assert transport.requests == []


def test_query_program_requires_a_durable_model_attempt_sink() -> None:
    """CHANGED: the service cannot be built without its M5 audit sink."""

    with pytest.raises(TypeError, match="durable"):
        ModelNodeService(
            _ModelTransport(),
            HeadlessProgramSceneSource(_SceneTransport()),
            object(),  # type: ignore[arg-type]
            application_start_id=_APPLICATION_START_ID,
        )


# --- Snapshot image ---------------------------------------------------------


def test_snapshot_image_program_query_carries_owner_attributed_inline_image() -> None:
    pose = {
        "frame_ref": {"kind": "target_frame", "frame": {"component_id": "ur5_robot", "frame_id": "base"}},
        "position_m": [0.4, -0.14, 0.2],
        "orientation": {"xyzw": [0.0, 0.0, 0.0, 1.0]},
    }
    transport = _ModelTransport(
        [
            ProgramModelResponse(
                text=json.dumps(
                    {
                        "approach_pose": pose,
                        "confidence": 0.95,
                        "grasp_pose": {**pose, "position_m": [0.4, -0.14, 0.05]},
                        "reason": "fixture grasp",
                        "selected_object_id": "left_part",
                    }
                )
            )
        ]
    )
    snapshot = _SnapshotSource()
    audit = _AuditSink()
    answer = _run(_service(transport, audit=audit, snapshot=snapshot), _vision("snapshot-image"))

    assert answer["output"]["selected_object_id"] == "left_part"
    assert answer["metadata"]["snapshot_source"] == {
        "height": 480,
        "image_sha256": "sha256:" + sha256(_JPEG).hexdigest(),
        "schema_version": "manyforge.program_snapshot_source.v2",
        "viewer_generation": 19,
        "width": 640,
    }
    assert snapshot.requests[0]["transport"] == "inline_data_url"
    assert 0.0 < snapshot.requests[0]["timeout_s"] <= 90.0
    request = transport.requests[0]
    assert request.attachment is not None
    assert request.attachment["data_url"].startswith("data:image/jpeg;base64,")
    assert len(audit.records) == 1
    assert audit.records[0]["attachment_digest"].startswith("sha256:")


def test_snapshot_image_program_query_fails_typed_without_a_snapshot_source() -> None:
    transport = _ModelTransport()
    audit = _AuditSink()
    call = _vision("snapshot-image-missing")
    failure = _failure(_service(transport, audit=audit), call)

    assert failure.reason_code == "model_snapshot_image_source_unavailable"
    assert authored_failure_policy(call, failure.reason_code)["authored_failure_policy"] == (
        "pause_for_operator"
    )
    assert transport.requests == []
    assert audit.records == []


def test_snapshot_source_failure_stays_typed_and_never_calls_the_model() -> None:
    transport = _ModelTransport()
    audit = _AuditSink()
    source = _SnapshotSource(
        failure=ProgramSnapshotSourceError(
            "model_snapshot_observer_unavailable",
            "no generation-matched viewer snapshot is available",
        )
    )
    failure = _failure(_service(transport, audit=audit, snapshot=source), _vision("observer"))

    assert failure.reason_code == "model_snapshot_observer_unavailable"
    assert transport.requests == []
    assert audit.records == []


def test_snapshot_source_failure_carries_the_peers_typed_cause() -> None:
    cause = {"code": "snapshot_observer_unavailable", "producer": "composer"}
    source = _SnapshotSource(
        failure=ProgramSnapshotSourceError(
            "model_snapshot_observer_unavailable", "no snapshot", cause
        )
    )
    failure = _failure(_service(_ModelTransport(), audit=_AuditSink(), snapshot=source), _vision("observer-cause"))

    assert failure.reason_code == "model_snapshot_observer_unavailable"
    assert failure.cause == cause
    assert not failure.outside_text


def test_attempt_record_error_carries_the_cause_whole() -> None:
    cause = {"code": "historian_owner_unavailable", "producer": "historian"}
    error = _record_error(ModelNodeFailure("model_audit_commit_failed", "x", cause=cause))
    assert error["cause"] == cause
    assert "external_text" not in error
    assert "cause" not in _record_error(ModelNodeFailure("model_timeout_invalid", "x"))


def test_audit_commit_refusal_is_the_cause_not_text() -> None:
    refusal = {
        "code": "historian_owner_unavailable",
        "details": {},
        "producer": "historian",
        "reason": "history_unavailable",
        "reference": {"writer_epoch": 1, "sequence": 2},
    }
    audit = _AuditSink(failures=1, refusal=refusal)
    failure = _failure(
        _service(_ModelTransport([_selected_response()]), audit=audit),
        _query(_query_parameters(_sphere_context()), attempt="audit-cause"),
    )
    assert failure.reason_code == "model_audit_commit_failed"
    assert not failure.outside_text
    assert failure.cause == {k: v for k, v in refusal.items() if k != "details"}


def test_model_pose_output_rejects_a_non_unit_quaternion_before_blackboard() -> None:
    def pose(quaternion: list[float]) -> dict[str, Any]:
        return {
            "frame_ref": {"kind": "target_frame", "frame": {"component_id": "ur5_robot", "frame_id": "base"}},
            "position_m": [0.4, 0.0, 0.2],
            "orientation": {"xyzw": quaternion},
        }

    transport = _ModelTransport(
        [
            ProgramModelResponse(
                text=json.dumps(
                    {
                        "approach_pose": pose([0.0, 0.0, 0.0, 2.0]),
                        "confidence": 0.95,
                        "grasp_pose": pose([0.0, 0.0, 0.0, 1.0]),
                        "reason": "fixture grasp",
                        "selected_object_id": "left_part",
                    }
                )
            )
        ]
    )
    audit = _AuditSink()
    failure = _failure(
        _service(transport, audit=audit),
        _vision("invalid-quaternion", {"scene_attachment": "none"}),
    )

    assert failure.reason_code == "model_response_schema_invalid"
    assert "unit quaternion" in str(failure)
    assert [record["outcome"] for record in audit.records] == ["schema_error"]


# --- Scene reads ------------------------------------------------------------


def test_scene_selection_reads_fixed_and_native_resolved_carried_owner_poses() -> None:
    carried = _scene_object("sphere_part", position=(0.4, -0.14, 0.009), shape="sphere", carried=True)
    fixed = _scene_object("cube_part", position=(0.4, 0.14, 0.009))
    transport = _SceneTransport([carried, fixed])
    transport.resolved_poses["sphere_part"] = {
        "position_m": {"x": 0.6, "y": -0.1, "z": 0.5},
        "orientation_xyzw": [0.0, 0.0, 0.0, 1.0],
    }
    source = HeadlessProgramSceneSource(transport)
    deployment = CapturedDeployment(_DIGEST_C, _DIGEST_D)
    frame_id, objects, revision = source.selection_objects(
        deployment, ["sphere_part", "cube_part"]
    )

    assert frame_id == "cell-a"
    assert revision == transport.revision["scene_revision"]
    by_id = {row["scene_resource_id"]: row for row in objects}
    assert by_id["sphere_part"]["pose_in_cell"] == transport.resolved_poses["sphere_part"]
    assert by_id["sphere_part"]["attached"] is True
    assert by_id["cube_part"]["attached"] is False

    transport.advance_pose_response = 1
    _frame_id, newer, _revision = source.selection_objects(deployment, ["sphere_part"])
    assert newer[0]["pose_in_cell"] == transport.resolved_poses["sphere_part"]

    for advance, mutate in ((-1, False), (0, True)):
        transport.advance_pose_response = advance
        transport.mutate_pose_response = mutate
        with pytest.raises(ProgramAssistantPortError, match="changed owner revision"):
            source.selection_objects(deployment, ["sphere_part"])


def test_carried_scene_poses_use_bounded_queries_without_reducing_selection() -> None:
    carried = [
        _scene_object(f"part-{index:03d}", position=(0.0, 0.0, 0.0), carried=True)
        for index in range(129)
    ]
    transport = _SceneTransport(carried)
    for row in carried:
        transport.resolved_poses[row["scene_resource_id"]] = {
            "position_m": {"x": 0.0, "y": 0.0, "z": 0.0},
            "orientation_xyzw": [0.0, 0.0, 0.0, 1.0],
        }

    _frame_id, objects, _revision = HeadlessProgramSceneSource(transport).selection_objects(
        CapturedDeployment(_DIGEST_C, _DIGEST_D), []
    )

    assert len(objects) == 129
    assert [len(query["scene_resource_ids"]) for query in transport.pose_queries] == [128, 1]


# --- Query model --------------------------------------------------------------


def test_selection_and_model_query_use_exact_captured_contracts() -> None:
    scene = _SceneTransport(
        [
            _scene_object("sphere_part", position=(0.4, -0.14, 0.009), shape="sphere"),
            _scene_object("cube_part", position=(0.4, 0.14, 0.009)),
        ]
    )
    model_transport = _ModelTransport([_selected_response()])
    audit = _AuditSink()
    service = _service(model_transport, scene, audit=audit)
    built = _run(
        service,
        _call(
            "assistant.build_scene_selection",
            _selection_parameters(),
            assistant_projection=_assistant_projection(),
            attempt="build-1",
        ),
    )
    assert built["metadata"]["assistant_projection_digest"] == _DIGEST_D
    assert set(built["output"]) == {
        "candidate_object_ids",
        "scene_context_id",
        "selection_request_text",
    }

    completed = _run(service, _query(_query_parameters(built["output"]), attempt="query-1"))

    assert completed["output"]["selected_object_id"] == "sphere_part"
    assert completed["metadata"]["model_endpoint_alias"] == "selection_model"
    assert completed["metadata"]["prompt_template_digest"] == _DIGEST_E
    assert completed["metadata"]["confidence"] == 0.92
    assert set(completed["metadata"]["argument_digests"]) == {
        "candidate_object_ids",
        "scene_context",
        "selection_request_text",
    }
    assert len(model_transport.validated) == 1
    request = model_transport.requests[0]
    # The prompt carries the kept manifest, not its id.
    assert '"candidate_count": 2' in request.prompt
    assert built["output"]["scene_context_id"] not in request.prompt
    assert request.external_resource_alias == "selection_model"
    assert request.base_url == "http://models.test/v1"
    assert request.api_key_env == "MANYFORGE_AI_TEST_TOKEN"
    assert request.tool_call_family == "openai_chat_tools"
    assert request.response_tool is not None
    assert request.response_tool["name"] == "select_scene_object"
    assert request.timeout_s <= 20.0
    # The build's summary, then the query's attempt.
    assert [record["schema_version"] for record in audit.records] == [
        SCENE_SELECTION_BUILD_SCHEMA,
        "manyforge.program_model_attempt.v3",
    ]
    attempt = audit.records[1]
    assert attempt["outcome"] == "success"
    assert attempt["application_start_id"] == _APPLICATION_START_ID
    assert attempt["program_run_id"] == 1
    assert attempt["external_attempt_index"] == 1
    assert attempt["validated_output_digest"].startswith("sha256:")


def test_opt_in_model_audit_content_is_committed_with_the_terminal_attempt() -> None:
    projection = _assistant_projection()
    projection["audit_policy"] = {
        "redact_argument_values": False,
        "store_full_prompts": True,
        "store_full_responses": True,
    }
    audit = _AuditSink()
    _run(
        _service(_ModelTransport([_selected_response()]), audit=audit),
        _query(_query_parameters(_sphere_context()), projection=projection, attempt="full-audit"),
    )

    assert len(audit.records) == 1
    record = audit.records[0]
    assert record["audit_policy"] == projection["audit_policy"]
    assert record["prompt_text"].startswith("Select for")
    assert set(record["argument_values"]) == {
        "candidate_object_ids",
        "scene_context",
        "selection_request_text",
    }
    # The evidence keeps the manifest the prompt used.
    assert record["argument_values"]["scene_context"] == _sphere_selection()[1]
    assert record["response_value"]["selected_object_id"] == "sphere_part"


def _build(*, run: int, attempt: int) -> ModelCall:
    return ModelCall(
        node_id="assistant.build_scene_selection",
        program_run_id=run,
        node_instance_id="build_selection_context",
        node_attempt_id=attempt,
        parameters=_selection_parameters(),
        blackboard={},
        context=_context(_program(), _selection_parameters()),
    )


def _built(service: ModelNodeService, *, run: int, attempt: int) -> dict[str, Any]:
    return _run(service, _build(run=run, attempt=attempt))["output"]


def _validation(context: Mapping[str, Any], *, run: int, attempt: str) -> ModelCall:
    call = _call(
        "assistant.validate_scene_selection",
        {"allow_no_match": False, "output_key": "selection.validated"},
        blackboard={
            "selection_context_key": dict(context),
            "selection_response_key": _selected_response().tool_arguments,
        },
        attempt=attempt,
    )
    call.program_run_id = run
    return call


def _sphere_scene() -> _SceneTransport:
    return _SceneTransport(
        [
            _scene_object("sphere_part", position=(0.4, -0.14, 0.009), shape="sphere"),
            _scene_object("cube_part", position=(0.4, 0.14, 0.009)),
        ]
    )


def test_validation_reads_the_manifest_the_build_node_kept() -> None:
    service = _service(scene=_sphere_scene())
    built = _built(service, run=1, attempt=41)

    validated = _run(service, _validation(built, run=1, attempt="kept-1"))

    assert validated["output"]["selected_object_id"] == "sphere_part"


def test_an_unknown_selection_context_fails_typed() -> None:
    """A context id the receiver does not hold (receiver restarted mid-run,
    or an id it never issued) is ``selection_context_unavailable``."""

    service = _service()
    unknown = {**_sphere_context(), "scene_context_id": "scene-selection-404"}

    validation = _failure(service, _validation(unknown, run=1, attempt="unknown-1"))
    query = _failure(service, _query(_query_parameters(unknown), attempt="unknown-2"))

    assert validation.reason_code == "selection_context_unavailable"
    assert validation.details["problem"] == {
        "path": "blackboard.selection_context_key",
        "problem": "unavailable",
    }
    assert query.reason_code == "selection_context_unavailable"
    assert query.details["problem"]["path"] == "parameters.template_variables[scene_context]"


def test_a_new_run_drops_the_previous_runs_manifests() -> None:
    """The attempt ordinal restarts per run: a stale handle of run 1 with the
    same node and ordinal never resolves to run 2's manifest."""

    service = _service(scene=_sphere_scene())
    first = _built(service, run=1, attempt=51)
    second = _built(service, run=2, attempt=51)

    assert first["scene_context_id"] != second["scene_context_id"]
    assert _run(service, _validation(second, run=2, attempt="run-2"))["output"]["outcome"] == "selected"
    assert (
        _failure(service, _validation(first, run=2, attempt="run-2-old")).reason_code
        == "selection_context_unavailable"
    )


def test_a_newer_build_of_the_same_node_replaces_its_manifest() -> None:
    service = _service(scene=_sphere_scene())
    older = _built(service, run=1, attempt=61)
    newer = _built(service, run=1, attempt=62)

    assert older["scene_context_id"] != newer["scene_context_id"]
    assert _run(service, _validation(newer, run=1, attempt="newer"))["output"]["outcome"] == "selected"
    assert (
        _failure(service, _validation(older, run=1, attempt="older")).reason_code
        == "selection_context_unavailable"
    )


def test_a_build_records_its_summary_whatever_the_audit_policy() -> None:
    """OD-642: the redacted profile keeps neither arguments nor prompts, yet
    History receives the build's summary: request, candidate ids, scene
    revision and the digest of the list (not the list)."""

    audit = _AuditSink()
    scene = _sphere_scene()
    service = _service(scene=scene, audit=audit)
    call = _call(
        "assistant.build_scene_selection",
        _selection_parameters(),
        assistant_projection=_assistant_projection(),  # redacted policy
        attempt="summary-1",
    )
    built = _run(service, call)["output"]

    (summary,) = audit.records
    manifest = service._manifests.find(built["scene_context_id"], at="test")
    assert summary == {
        "schema_version": SCENE_SELECTION_BUILD_SCHEMA,
        "selection_build_id": summary["selection_build_id"],
        "application_start_id": _APPLICATION_START_ID,
        "program_run_id": 1,
        "node_instance_id": "node-1",
        "node_attempt_id": call.node_attempt_id,
        "scene_context_id": built["scene_context_id"],
        "selection_request_text": "Select the sphere object.",
        "candidate_object_ids": ["cube_part", "sphere_part"],
        "candidate_count": 2,
        "scene_frame_id": "cell-a",
        "scene_revision": scene.revision["scene_revision"],
        "manifest_digest": "sha256:" + sha256(manifest.encode("utf-8")).hexdigest(),
        "occurred_at_ns": summary["occurred_at_ns"],
        "occurred_at_utc_ns": summary["occurred_at_utc_ns"],
    }
    assert len(summary["selection_build_id"]) == 32


def test_a_build_over_the_program_value_bound_is_refused_before_keeping() -> None:
    """The candidate ids together are one Program value text list: over
    PROGRAM_VALUE_BYTES the build fails as the engine's write would, and
    nothing is kept or recorded."""

    long_ids = [f"{index:03d}" + "p" * 497 for index in range(33)]  # 33 x 500 B
    scene = _SceneTransport(
        [_scene_object(name, position=(0.4, 0.01 * index, 0.009)) for index, name in enumerate(long_ids)]
    )
    audit = _AuditSink()
    service = _service(scene=scene, audit=audit)
    parameters = {**_selection_parameters(), "candidate_object_ids": []}
    failure = _failure(service, _call("assistant.build_scene_selection", parameters, attempt="over-1"))

    assert failure.reason_code == "program_value_capacity_exceeded"
    assert failure.details == {
        "key": "selection.context",
        "limit": "text_bytes",
        "capacity": PROGRAM_VALUE_BYTES,
        "size": 33 * 500,
    }
    assert audit.records == []


def test_the_worst_case_build_summary_fits_the_history_record() -> None:
    """Every legal input at its bound, every text byte escaped by canonical
    JSON (a control character with no short escape takes six bytes): the
    summary stays below History's record ceiling (about 220 KB of 256 KiB)."""

    audit = _AuditSink()
    # Clocks at their largest value: the longest timestamps (quoted decimals).
    service = _service(
        audit=audit, clock_ns=lambda: (1 << 63) - 1, wall_clock=lambda: (1 << 63) - 1
    )
    node = "\x01" * 512
    call = ModelCall(
        node_id="assistant.build_scene_selection",
        program_run_id=(1 << 53) - 1,
        node_instance_id=node,
        node_attempt_id=(1 << 48) - 1,  # the class 2 key's largest attempt
        parameters={},
        blackboard={},
        context=None,
    )
    # 4096 distinct ids of four control characters each, 16,384 bytes
    # together; 16 characters whose canonical escape is six bytes (no \b \t
    # \n \f \r).
    control = "".join(chr(code) for code in (*range(1, 8), *range(14, 23)))
    ids = sorted(
        "".join(control[int(digit, 16)] for digit in f"{index:04x}") for index in range(4096)
    )
    assert len(set(ids)) == 4096
    assert sum(len(item.encode("utf-8")) for item in ids) == PROGRAM_VALUE_BYTES
    output = {
        "candidate_object_ids": ids,
        "selection_request_text": "\x01" * PROGRAM_VALUE_BYTES,
        "scene_context_id": _SceneSelectionManifests.context_id(call),
    }
    service._record_selection_build(
        call,
        output,
        "{}",
        "\x01" * 512,
        {"scene_id": "\x01" * 128, "revision_id": (1 << 53) - 1, "content_hash": "\x01" * 128},
    )

    (summary,) = audit.records
    # Class 2: run 2^53-1, attempt 2^48-1, phase 18 (the build's reserved phase).
    assert summary["selection_build_id"] == "801fffffffffffffffffffffffff0012"
    size = len(rfc8785.dumps(summary))
    assert size < _MAX_MODEL_AUDIT_RECORD_BYTES  # 262,144
    assert size < 222_000


class _HeldSceneTransport(_SceneTransport):
    """Holds the first scene read until released (a build still working)."""

    def __init__(self, objects: list[dict[str, Any]]) -> None:
        super().__init__(objects)
        self.started = Event()
        self.release = Event()
        self._held = False

    def scene(self) -> dict[str, Any]:
        if not self._held:
            self._held = True
            self.started.set()
            assert self.release.wait(timeout=5.0)
        return super().scene()


def _held_build(service: ModelNodeService, call: ModelCall) -> tuple[Thread, list[Any]]:
    service.open(call)
    outcome: list[Any] = []

    def work() -> None:
        try:
            outcome.append(service.run(call))
        except ModelNodeFailure as failure:
            outcome.append(failure)

    thread = Thread(target=work)
    thread.start()
    return thread, outcome


def test_a_cancelled_build_finishing_late_leaves_the_next_runs_manifest() -> None:
    scene = _HeldSceneTransport(_sphere_scene().objects)
    service = _service(scene=scene)
    run_a = _build(run=1, attempt=71)
    thread, outcome = _held_build(service, run_a)
    assert scene.started.wait(timeout=5.0)
    run_a.cancel_event.set()  # The receiver's cancel of run A's build.

    run_b = _built(service, run=2, attempt=71)
    scene.release.set()
    thread.join(timeout=5.0)

    assert isinstance(outcome[0], ModelNodeFailure)
    assert outcome[0].reason_code == "selection_context_unavailable"
    assert _run(service, _validation(run_b, run=2, attempt="after-a"))["output"]["outcome"] == "selected"
    stale_a = {**run_b, "scene_context_id": _SceneSelectionManifests.context_id(run_a)}
    assert (
        _failure(service, _validation(stale_a, run=2, attempt="stale-a")).reason_code
        == "selection_context_unavailable"
    )


def test_an_older_build_finishing_last_keeps_the_newer_manifest() -> None:
    scene = _HeldSceneTransport(_sphere_scene().objects)
    service = _service(scene=scene)
    older = _build(run=1, attempt=91)
    thread, outcome = _held_build(service, older)
    assert scene.started.wait(timeout=5.0)

    newer = _built(service, run=1, attempt=92)
    scene.release.set()
    thread.join(timeout=5.0)

    assert isinstance(outcome[0], ModelNodeFailure)
    assert outcome[0].reason_code == "selection_context_unavailable"
    assert outcome[0].details["problem"] == {"path": "node_attempt_id", "problem": "stale"}
    assert _run(service, _validation(newer, run=1, attempt="newer-kept"))["output"]["outcome"] == "selected"


def test_query_model_performs_at_most_one_parse_repair_retry() -> None:
    raw_response = json.dumps(
        _selected_response().tool_arguments, ensure_ascii=False, separators=(",", ":"), sort_keys=True
    )
    transport = _ModelTransport(
        [
            ProgramModelResponse(tool_name="select_scene_object", tool_arguments="not-json"),
            ProgramModelResponse(tool_name="select_scene_object", tool_arguments=raw_response),
        ]
    )
    audit = _AuditSink()
    completed = _run(
        _service(transport, audit=audit),
        _query(
            _query_parameters(_sphere_context(with_cube=True), retry_on_parse_failure=True),
            attempt="retry-1",
        ),
    )

    assert len(transport.requests) == 2
    assert "previous response did not satisfy" in transport.requests[1].prompt
    assert completed["metadata"]["model_call_attempt_count"] == 2
    assert completed["metadata"]["initial_prompt_digest"] != completed["metadata"]["prompt_digest"]
    assert completed["metadata"]["model_response_digest"] == (
        "sha256:" + sha256(raw_response.encode("utf-8")).hexdigest()
    )
    assert [record["outcome"] for record in audit.records] == ["parse_error", "success"]
    assert [record["external_attempt_index"] for record in audit.records] == [1, 2]


def test_model_transport_response_rejects_unbounded_or_non_json_metadata() -> None:
    with pytest.raises(ValueError, match="model_version"):
        ProgramModelResponse(model_version="x" * 4_097)

    cyclic_usage: dict[str, Any] = {}
    cyclic_usage["cycle"] = cyclic_usage
    with pytest.raises(ValueError, match="finite acyclic JSON"):
        ProgramModelResponse(usage=cyclic_usage)

    with pytest.raises(ValueError, match="fixed byte bound"):
        ProgramModelResponse(usage={"detail": "x" * (64 * 1024)})


@pytest.mark.parametrize(
    ("response", "reason_code"),
    [
        (
            ProgramModelResponse(
                tool_name="select_scene_object",
                tool_arguments={
                    "confidence": 0.92,
                    "matched_attributes": [],
                    "outcome": "selected",
                    "reason": "outside candidates",
                    "selected_object_id": "table",
                },
            ),
            "model_response_schema_invalid",
        ),
        (
            ProgramModelResponse(
                tool_name="select_scene_object",
                tool_arguments={
                    "confidence": 0.5,
                    "matched_attributes": ["shape=sphere"],
                    "outcome": "selected",
                    "reason": "low confidence",
                    "selected_object_id": "sphere_part",
                },
            ),
            "model_confidence_below_threshold",
        ),
    ],
)
def test_query_model_rejects_untrusted_identity_or_low_confidence(
    response: ProgramModelResponse,
    reason_code: str,
) -> None:
    call = _query(_query_parameters(_sphere_context()), attempt=f"reject-{reason_code}")
    failure = _failure(_service(_ModelTransport([response])), call)

    assert failure.reason_code == reason_code
    if reason_code == "model_confidence_below_threshold":
        # Typed, not classified from text: the offending value is `actual`.
        assert failure.details["problem"] == {
            "path": "confidence",
            "problem": "out_of_range",
            "actual": {"kind": "number", "value": 0.5},
        }
    else:
        assert failure.details["problem"]["problem"] == "mismatch"
    policy = authored_failure_policy(call, failure.reason_code)
    assert policy["authored_failure_policy"] == "pause_for_operator"
    assert policy["authored_failure_policy_parameter"] == (
        "model_low_confidence_policy"
        if reason_code == "model_confidence_below_threshold"
        else "model_runtime_failure_policy"
    )


# --- The receiver: one answer per request, nothing kept -----------------------


def test_settled_selection_failures_can_reuse_one_task_slot() -> None:
    """CHANGED: no task table. Each failed request is answered once, typed,
    and leaves nothing open in the receiver."""

    link = _Link()
    receiver = ModelReceiver(link, _service())
    try:
        for attempt in range(3):
            call = _call("assistant.validate_scene_selection", {}, attempt=f"invalid-{attempt}")
            receiver.dispatch(_request(call, attempt + 1))
            kind, (code, _message, _details) = link.wait(attempt + 1)
            assert kind == "refusal"
            assert code == "assistant_task_invalid"
            # The validator's text is text from outside the link: it travels as
            # the refusal's external text.
            assert link.external_texts[attempt + 1]["text"]
        assert receiver._open == {}
    finally:
        receiver.close()


def test_unbind_cancels_and_releases_unacknowledged_run_tasks() -> None:
    """CHANGED: there is no unbind; an answered request is released at its
    answer, and a cancel of it afterwards completes with nothing to do."""

    link = _Link()
    receiver = ModelReceiver(link, _service())
    try:
        call = _call(
            "assistant.validate_scene_selection",
            {},
            blackboard={"selection_context_key": {}, "selection_response_key": {}},
            attempt="retained-until-unbind",
        )
        receiver.dispatch(_request(call, 1))
        assert link.wait(1)[0] == "refusal"
        receiver.dispatch({"request_id": 2, "command": "cancel", "members": {"target_request_id": 1}})
        assert link.wait(2) == ("result", {})
        assert receiver._open == {}
    finally:
        receiver.close()


def test_unbind_retries_durable_cancellation_before_releasing_a_model_task() -> None:
    """CHANGED by OD-425 (4): a cancel whose audit commit fails is the
    node's typed failure `model_audit_commit_failed`; it is not retried."""

    transport = _LateModelTransport(_selected_response())
    refusal = {
        "code": "historian_owner_unavailable",
        "details": {},
        "producer": "historian",
    }
    audit = _AuditSink(failures=1, refusal=refusal)
    link = _Link()
    receiver = ModelReceiver(link, _service(transport, audit=audit))
    try:
        call = _query(_query_parameters(_sphere_context()), attempt="unbind-audit")
        receiver.dispatch(_request(call, 1))
        assert transport.started.wait(timeout=1.0)
        receiver.dispatch({"request_id": 2, "command": "cancel", "members": {"target_request_id": 1}})
        kind, (code, _message, details) = link.wait(1)
        assert kind == "refusal"
        assert code == "model_audit_commit_failed"
        # The History owner's typed refusal is the cause (C18), not text.
        assert link.external_texts[1] is None
        assert link.causes[1] == {
            "code": "historian_owner_unavailable",
            "producer": "historian",
        }
        assert link.wait(2) == ("result", {})
        assert [record["outcome"] for record in audit.attempted_records] == ["cancelled"]
        assert audit.records == []
    finally:
        transport.release.set()
        receiver.close()


@pytest.mark.parametrize(
    "timestamp_ns",
    [
        9_007_199_254_740_991,
        9_007_199_254_740_992,
        9_007_199_254_740_993,
        105 * 86400 * 10**9,
        31 * 366 * 86400 * 10**9,
    ],
)
def test_unbind_retries_the_exact_completed_outcome_after_audit_failure(timestamp_ns) -> None:
    """CHANGED by OD-425 (4): the completed attempt whose commit fails is the
    node's failure `model_audit_commit_failed`, not retried; the record it
    tried to commit is exact (time beyond 2^53 as text)."""

    audit = _AuditSink(failures=1)
    failure = _failure(
        _service(
            _ModelTransport([_selected_response()]),
            audit=audit,
            clock_ns=lambda: timestamp_ns,
            wall_clock=lambda: 1_700_000_000_000_000_001,
        ),
        _query(_query_parameters(_sphere_context()), attempt=f"completed-{timestamp_ns}"),
    )
    assert failure.reason_code == "model_audit_commit_failed"
    assert audit.records == []
    record = audit.attempted_records[0]
    assert record["outcome"] == "success"
    expected_time = timestamp_ns if timestamp_ns <= 9_007_199_254_740_991 else str(timestamp_ns)
    assert record["occurred_at_ns"] == expected_time
    # The UTC time is exact integer nanoseconds (text beyond 2**53-1), not text.
    assert record["occurred_at_utc_ns"] == str(1_700_000_000_000_000_001)
    assert "occurred_at_wall" not in record
    assert record["response_digest"] is not None
    assert record["validated_output_digest"] is not None


class _TokenlessModelTransport(_ModelTransport):
    def complete(self, request: ProgramModelRequest, _cancel_event: Event) -> ProgramModelResponse:
        self.requests.append(request)
        raise ProgramModelTransportError("token unset", reason_code="ai_model_token_unavailable")


@pytest.mark.parametrize(
    ("ai_model", "transport", "reason_code", "audited"),
    [
        (None, _ModelTransport(), "assistant_ai_model_absent", []),
        ("keep", _TokenlessModelTransport(), "ai_model_token_unavailable", ["transport_error"]),
    ],
)
def test_query_model_ai_model_failures_are_typed(
    ai_model: Any,
    transport: _ModelTransport,
    reason_code: str,
    audited: list[str],
) -> None:
    projection = _assistant_projection()
    if ai_model is None:
        projection["ai_models"] = [
            row for row in projection["ai_models"] if row["controllable_component_id"] != "selection_model"
        ]
    audit = _AuditSink()
    failure = _failure(
        _service(transport, audit=audit),
        _query(_query_parameters(_sphere_context()), projection=projection, attempt=f"typed-{reason_code}"),
    )

    assert failure.reason_code == reason_code
    assert [record["outcome"] for record in audit.records] == audited
    if audited:
        assert audit.records[0]["error_code"] == reason_code


class _LongFailureModelTransport(_ModelTransport):
    def complete(self, request: ProgramModelRequest, _cancel_event: Event) -> ProgramModelResponse:
        self.requests.append(request)
        raise ProgramModelTransportError("x" * 6_000, reason_code="model_request_failed")


def test_an_attempt_failure_refusal_carries_its_outside_text() -> None:
    # OD-501 (3), OD-506 (77) S2: the attempt's record keeps the whole text
    # (no longer cut at 4 KiB); the link records the refusal whole and cuts
    # the carried copy (OD-547 (1)).
    audit = _AuditSink()
    link = _Link()
    receiver = ModelReceiver(link, _service(_LongFailureModelTransport(), audit=audit))
    try:
        call = _query(_query_parameters(_sphere_context()), attempt="long-failure-1")
        receiver.dispatch(_request(call, 1))
        kind, (code, _reason, _details) = link.wait(1)
        assert (kind, code) == ("refusal", "model_request_failed")
        assert link.external_texts[1]["text"] == "x" * 6_000
        assert [record["error"] for record in audit.records] == [
            {
                "code": "model_request_failed",
                "details": {},
                "producer": "model_receiver",
                "external_text": {"text": "x" * 6_000, "cut": False},
            }
        ]
        assert [record["error_code"] for record in audit.records] == ["model_request_failed"]
        assert link.commands[1] == "assistant.query_model"
    finally:
        receiver.close()


def test_a_request_refusal_carries_no_text_and_no_cause() -> None:
    link = _Link()
    receiver = ModelReceiver(link, _service(_ModelTransport(), audit=_AuditSink()))
    try:
        receiver.dispatch({"request_id": 4, "command": "bogus", "members": {}})
        kind, (code, _message, _details) = link.wait(4)
        assert (kind, code) == ("refusal", "model_receiver_request_invalid")
        assert link.commands[4] == "bogus"
        assert link.external_texts[4] is None
        assert link.causes[4] is None
    finally:
        receiver.close()


def test_timed_out_task_suppresses_a_transport_that_returns_late() -> None:
    transport = _LateModelTransport(_selected_response())
    audit = _AuditSink()
    link = _Link()
    receiver = ModelReceiver(link, _service(transport, audit=audit))
    try:
        call = _query(_query_parameters(_sphere_context(), timeout_s=0.05), attempt="timeout-1")
        receiver.dispatch(_request(call, 1))
        assert transport.started.wait(timeout=1.0)
        kind, (code, _message, _details) = link.wait(1)
        assert (kind, code) == ("refusal", "model_request_timeout")
        transport.release.set()
        time.sleep(0.01)
        assert link.answers[1][1][0] == "model_request_timeout"
        assert [record["outcome"] for record in audit.records] == ["timeout"]
    finally:
        transport.release.set()
        receiver.close()


def test_cancelled_task_suppresses_a_transport_that_returns_late() -> None:
    transport = _LateModelTransport(_selected_response())
    audit = _AuditSink()
    link = _Link()
    receiver = ModelReceiver(link, _service(transport, audit=audit))
    try:
        call = _query(_query_parameters(_sphere_context(with_cube=True)), attempt="cancel-1")
        receiver.dispatch(_request(call, 1))
        assert transport.started.wait(timeout=1.0)
        receiver.dispatch({"request_id": 2, "command": "cancel", "members": {"target_request_id": 1}})
        assert link.wait(1) == (
            "result",
            {"outcome": "interrupted", "reason_code": "assistant_task_cancelled"},
        )
        transport.release.set()
        time.sleep(0.01)
        assert link.answers[1][1]["outcome"] == "interrupted"
        assert [record["outcome"] for record in audit.records] == ["cancelled"]
    finally:
        transport.release.set()
        receiver.close()


# --- The scene at the Manager (S2.6: no Headless on the run path) ------------


def _logical_scene_codec_snapshot(snapshot: Mapping[str, Any]) -> dict[str, Any]:
    """Encode a Headless-shaped test snapshot in logical_scene_codec_internal.cpp's format."""
    encoded = deepcopy(dict(snapshot))
    for obj in encoded["objects"]:
        encoded_shapes = []
        for shape in obj["collision_shapes"]:
            kind = shape["type"]
            if kind == "box":
                dims = shape["dimensions_m"]
                encoded_shapes.append(
                    {
                        "type": "box",
                        "box_dimensions_m": {"x_m": dims["x"], "y_m": dims["y"], "z_m": dims["z"]},
                    }
                )
            elif kind == "sphere":
                encoded_shapes.append({"type": "sphere", "sphere_radius_m": shape["radius_m"]})
            elif kind == "cylinder":
                encoded_shapes.append(
                    {
                        "type": "cylinder",
                        "cylinder_height_m": shape["height_m"],
                        "cylinder_radius_m": shape["radius_m"],
                    }
                )
            else:
                scale = shape["scale"]
                encoded_shapes.append(
                    {
                        "type": "mesh",
                        "mesh_resource_uri": shape["resource_uri"],
                        "mesh_scale": {"x_m": scale["x"], "y_m": scale["y"], "z_m": scale["z"]},
                        "mesh_content_digest": _DIGEST_A,
                    }
                )
        obj["collision_shapes"] = encoded_shapes
        placement = obj["placement"]
        if placement["kind"] == "cell_fixed":
            pose = placement["pose_in_cell"]
            pos = pose["position_m"]
            qx, qy, qz, qw = pose["orientation_xyzw"]
            placement["pose_in_cell"] = {
                "position_m": {"x_m": pos["x"], "y_m": pos["y"], "z_m": pos["z"]},
                "orientation": {"x": qx, "y": qy, "z": qz, "w": qw},
            }
    return encoded


class _ManagerGateway:
    """The Manager's scene owner reads, as the gateway binding returns them."""

    def __init__(self, scene: _SceneTransport) -> None:
        self.scene = scene
        self.calls: list[tuple[str, dict[str, Any]]] = []

    def manager(self, command: str, members: dict[str, Any] | None = None) -> dict[str, Any]:
        self.calls.append((command, deepcopy(members or {})))
        if command == "scene_owner_read":
            payload = self.scene.scene()["logical_scene"]["payload"]
            return {
                "api_version": "manyforge.manager_command_response.v3",
                "ok": True,
                "logical_scene": _logical_scene_codec_snapshot(payload["snapshot"]),
                "projection_revision": payload["access"]["active_projection"],
            }
        if command == "scene_pose_query":
            response = self.scene.resolve_scene_resources(
                {"api_version": "manyforge.scene_resource_pose_query.v1", **(members or {})}
            )
            return {
                "api_version": "manyforge.manager_command_response.v3",
                "ok": True,
                "poses": response["poses"],
                "projection_revision": response["projection_revision"],
            }
        if command == "component_frame_lookup":
            # RunStartReadResponse (manager_daemon.cpp): the result is `value`.
            return {
                "api_version": "manyforge.manager_command_response.v3",
                "ok": True,
                "read": "component_frame_lookup",
                "value": self.scene.lookup_component_frame(members or {}),
            }
        return {"ok": False, "error": {"code": "manager_command_invalid", "details": {}, "producer": "component_manager"}}


def test_selection_reads_the_scene_owner_at_the_manager_with_the_ports_checks() -> None:
    from manyforge_model_receiver.scene import ManagerProgramSceneSource

    carried = _scene_object("sphere_part", position=(0.4, -0.14, 0.009), shape="sphere", carried=True)
    scene = _SceneTransport([carried, _scene_object("cube_part", position=(0.4, 0.14, 0.009))])
    scene.resolved_poses["sphere_part"] = {
        "position_m": {"x": 0.6, "y": -0.1, "z": 0.5},
        "orientation_xyzw": [0.0, 0.0, 0.0, 1.0],
    }
    gateway = _ManagerGateway(scene)
    source = ManagerProgramSceneSource(gateway)
    frame_id, objects, _revision = source.selection_objects(
        CapturedDeployment(_DIGEST_C, _DIGEST_D), ["sphere_part", "cube_part"]
    )
    assert frame_id == "cell-a"
    by_id = {row["scene_resource_id"]: row for row in objects}
    assert by_id["sphere_part"]["pose_in_cell"] == scene.resolved_poses["sphere_part"]
    assert [command for command, _ in gateway.calls] == ["scene_owner_read", "scene_pose_query"]

    with pytest.raises(ProgramAssistantPortError, match="captured Program deployment"):
        source.selection_objects(CapturedDeployment(_DIGEST_A, _DIGEST_D), [])

    scene.mutate_pose_response = True
    with pytest.raises(ProgramAssistantPortError, match="changed owner revision"):
        source.selection_objects(CapturedDeployment(_DIGEST_C, _DIGEST_D), ["sphere_part"])


def test_scene_owner_read_logical_scene_shapes_project_into_selection_context() -> None:
    """DX-4310 item 1: real logical_scene_codec_internal.cpp shapes & poses -> build_scene_selection_context."""
    from manyforge_behavior.scene_selection import build_scene_selection_context
    from manyforge_model_receiver.scene import ManagerProgramSceneSource

    class _RawManagerGateway:
        def manager(self, command: str, members: dict[str, Any] | None = None) -> dict[str, Any]:
            assert command == "scene_owner_read"
            scene_rev = {"scene_id": "scene-1", "revision_id": 1, "content_hash": _DIGEST_A}
            return {
                "api_version": "manyforge.manager_command_response.v3",
                "ok": True,
                "projection_revision": {
                    "retained_bundle_id": _DIGEST_C,
                    "graph_revision": _DIGEST_D,
                    "scene_revision": scene_rev,
                },
                "logical_scene": {
                    "cell_id": "cell-a",
                    "revision": scene_rev,
                    "objects": [
                        {
                            "scene_resource_id": "red_box",
                            "collision_shapes": [
                                {
                                    "type": "box",
                                    "box_dimensions_m": {"x_m": 0.04, "y_m": 0.06, "z_m": 0.08},
                                }
                            ],
                            "placement": {
                                "kind": "cell_fixed",
                                "cell_id": "cell-a",
                                "pose_in_cell": {
                                    "position_m": {"x_m": 0.4, "y_m": 0.1, "z_m": 0.04},
                                    "orientation": {"x": 0.0, "y": 0.0, "z": 0.0, "w": 1.0},
                                },
                            },
                        },
                        {
                            "scene_resource_id": "blue_sphere",
                            "collision_shapes": [{"type": "sphere", "sphere_radius_m": 0.025}],
                            "placement": {
                                "kind": "cell_fixed",
                                "cell_id": "cell-a",
                                "pose_in_cell": {
                                    "position_m": {"x_m": 0.3, "y_m": -0.1, "z_m": 0.025},
                                    "orientation": {"x": 0.0, "y": 0.0, "z": 0.0, "w": 1.0},
                                },
                            },
                        },
                        {
                            "scene_resource_id": "green_peg",
                            "collision_shapes": [
                                {
                                    "type": "cylinder",
                                    "cylinder_height_m": 0.12,
                                    "cylinder_radius_m": 0.015,
                                }
                            ],
                            "placement": {
                                "kind": "cell_fixed",
                                "cell_id": "cell-a",
                                "pose_in_cell": {
                                    "position_m": {"x_m": 0.5, "y_m": 0.0, "z_m": 0.06},
                                    "orientation": {"x": 0.0, "y": 0.0, "z": 0.0, "w": 1.0},
                                },
                            },
                        },
                    ],
                },
            }

    source = ManagerProgramSceneSource(_RawManagerGateway())
    frame_id, objects, _revision = source.selection_objects(
        CapturedDeployment(_DIGEST_C, _DIGEST_D),
        ["red_box", "blue_sphere", "green_peg"],
    )
    assert frame_id == "cell-a"
    context, encoded = build_scene_selection_context(
        selection_request_text="pick the tallest part",
        scene_objects=objects,
        candidate_object_ids=["red_box", "blue_sphere", "green_peg"],
        frame_id=frame_id,
    )
    assert context["candidate_object_ids"] == ["blue_sphere", "green_peg", "red_box"]
    manifest = json.loads(encoded)
    assert manifest["candidate_count"] == 3
    by_id = {item["object_id"]: item for item in manifest["candidates"]}
    assert by_id["red_box"]["shape"]["box_dimensions_m"] == [0.04, 0.06, 0.08]
    assert by_id["blue_sphere"]["shape"]["sphere_radius_m"] == 0.025
    assert by_id["green_peg"]["shape"]["cylinder_height_m"] == 0.12
    assert by_id["green_peg"]["shape"]["cylinder_radius_m"] == 0.015
    assert by_id["red_box"]["pose"]["position_m"] == [0.4, 0.1, 0.04]
    assert by_id["red_box"]["pose"]["orientation_xyzw"] == [0.0, 0.0, 0.0, 1.0]


# --- Typed classification and the typed cause (OD-560 (2)) -------------------


class _FailingModelTransport(_ModelTransport):
    def __init__(self, failure: Exception) -> None:
        super().__init__()
        self.failure = failure

    def complete(self, request: ProgramModelRequest, _cancel_event: Event) -> ProgramModelResponse:
        self.requests.append(request)
        raise self.failure


@pytest.mark.parametrize(
    ("failure", "reason_code"),
    [
        (ProgramModelTransportError("slow", reason_code="model_request_timeout"), "model_request_timeout"),
        (TimeoutError("slow"), "model_request_timeout"),
        # The text decides nothing: a message saying "timed out" is a failure.
        (RuntimeError("the proxy timed out"), "model_request_failed"),
    ],
)
def test_a_transport_timeout_is_classified_from_its_type_not_its_text(
    failure: Exception, reason_code: str
) -> None:
    thrown = _failure(
        _service(_FailingModelTransport(failure), audit=_AuditSink()),
        _query(_query_parameters(_sphere_context()), attempt=f"timeout-{reason_code}-{failure!r}"),
    )
    assert thrown.reason_code == reason_code


def test_the_scene_read_failure_carries_its_typed_cause_on_the_link() -> None:
    class _BrokenScene(_SceneTransport):
        def scene(self) -> dict[str, Any]:
            return {"schema_version": "unsupported"}

    link = _Link()
    receiver = ModelReceiver(link, _service(scene=_BrokenScene()))
    try:
        call = _call(
            "assistant.build_scene_selection",
            {"selection_request_text": "the sphere", "candidate_object_ids": ["sphere_part"]},
            attempt="scene-cause",
        )
        receiver.dispatch(_request(call, 7))
        kind, (code, _reason, _details) = link.wait(7)
        assert (kind, code) == ("refusal", "selection_scene_unavailable")
        assert link.causes[7] == {
            "code": "assistant_task_invalid",
            "producer": "model_receiver",
            "external_text": {
                "text": "headless scene read returned an unsupported projection",
                "cut": False,
            },
        }
    finally:
        receiver.close()


def test_a_failure_with_a_validation_finding_carries_it_as_typed_details() -> None:
    failure = _failure(
        _service(_ModelTransport()),
        _call("assistant.query_model", _query_parameters(_sphere_context()), attempt="nc2"),
    )
    assert failure.reason_code == "model_contract_unavailable"
    assert failure.details == {"problem": {"path": "assistant", "problem": "missing"}}
