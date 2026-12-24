"""The Program model request contract shared by Headless and the model receiver.

The model request and response, their transport and snapshot-source
protocols, the snapshot attachment and model-output checks, and the read-only
scene source over the logical-scene owner. The C++ Program engine runs the
model nodes; the model receiver (``manyforge_model_receiver``) serves them with
these pieces.
"""

from __future__ import annotations

import base64
import binascii
from collections.abc import Mapping, Sequence
from copy import deepcopy
from dataclasses import dataclass
from hashlib import sha256
import json
import math
from threading import Event
import unicodedata
from types import MappingProxyType
from typing import Any, Callable, Final, Protocol

from manyforge_behavior.model_output import ModelOutputValidationError
from manyforge_behavior.program import ProgramValidationError, _program_direct_reference


_SCENE_SOURCE_API: Final = "manyforge.logical_scene_source.v1"
_SCENE_POSE_QUERY_API: Final = "manyforge.scene_resource_pose_query.v1"
_SCENE_POSE_RESPONSE_API: Final = "manyforge.scene_resource_pose_response.v1"
_MAX_TIMEOUT_S: Final = 3_600.0
_MAX_MODEL_TEXT_BYTES: Final = 4 * 1024 * 1024
_MAX_MODEL_VERSION_BYTES: Final = 4_096
_MAX_MODEL_USAGE_BYTES: Final = 64 * 1024
_MAX_MODEL_AUDIT_RECORD_BYTES: Final = 256 * 1024
_MAX_MODEL_AUDIT_CANDIDATE_BYTES: Final = _MAX_MODEL_TEXT_BYTES + 512 * 1024
_MAX_INLINE_IMAGE_BYTES: Final = 2 * 1024 * 1024
_MAX_SCENE_POSE_QUERY_RESOURCES: Final = 128
_MAX_SAFE_INTEGER: Final = 9_007_199_254_740_991
_PARSE_RETRY_SUFFIX: Final = (
    "\n\nThe previous response did not satisfy the required structured output "
    "contract. Return ONLY valid structured output for this request. Do not "
    "include markdown fences, prose, or any extra text."
)
_DIGEST_PREFIX: Final = "sha256:"


def _bounded_nfc_text(value: str, *, maximum_bytes: int) -> str:
    normalized = unicodedata.normalize("NFC", value)
    encoded = normalized.encode("utf-8")
    if len(encoded) <= maximum_bytes:
        return normalized
    return encoded[:maximum_bytes].decode("utf-8", errors="ignore")


def _thaw(value: Any) -> Any:
    """Copy one recursively frozen JSON value into ordinary containers."""

    if isinstance(value, Mapping):
        return {key: _thaw(nested) for key, nested in value.items()}
    if isinstance(value, (list, tuple)):
        return [_thaw(nested) for nested in value]
    return deepcopy(value)


def _bounded_json_copy(
    value: Any,
    *,
    field: str,
    maximum_bytes: int = _MAX_MODEL_TEXT_BYTES,
) -> Any:
    """Copy transport-owned JSON after enforcing one fixed byte bound."""

    try:
        encoded = json.dumps(
            value,
            allow_nan=False,
            ensure_ascii=False,
            separators=(",", ":"),
            sort_keys=True,
        ).encode("utf-8")
    except (RecursionError, TypeError, UnicodeError, ValueError) as exc:
        raise ValueError(f"{field} must be finite acyclic JSON data") from exc
    if len(encoded) > maximum_bytes:
        raise ValueError(f"{field} exceeds its fixed byte bound")
    return json.loads(encoded)


class ProgramAssistantPortError(RuntimeError):
    """An assistant contract, scene projection, or task request is invalid."""


class ProgramModelTransportError(RuntimeError):
    """A bounded model transport failed before returning a valid response.

    ``reason_code`` types a failure the transport classifies itself (e.g.
    ``ai_model_token_unavailable``); otherwise the port classifies it.
    """

    def __init__(self, message: str, reason_code: str | None = None) -> None:
        super().__init__(message)
        self.reason_code = reason_code


class ProgramSnapshotSourceError(RuntimeError):
    """A snapshot source failed with one safe Program-facing reason."""

    def __init__(
        self,
        reason_code: str,
        message: str,
        cause: Mapping[str, Any] | None = None,
    ) -> None:
        if (
            not isinstance(reason_code, str)
            or not reason_code
            or len(reason_code.encode("utf-8")) > 256
        ):
            raise ValueError("snapshot source reason code must be bounded text")
        super().__init__(_bounded_nfc_text(str(message), maximum_bytes=4_096))
        self.reason_code = reason_code
        # The peer's typed error (C18): its ErrorCause members.
        self.cause = None if cause is None else dict(cause)


@dataclass(frozen=True, slots=True)
class ProgramModelRequest:
    """One exact compiler-qualified request passed to a site-owned transport."""

    model_endpoint_alias: str
    external_resource_alias: str
    model_id: str
    # The Deployment's AI model component serving every model alias.
    base_url: str
    api_key_env: str | None
    prompt_template_id: str
    prompt_template_version: str
    prompt_template_digest: str
    prompt: str
    timeout_s: float
    max_output_tokens: int
    response_mode: str
    tool_call_family: str
    response_tool: Mapping[str, Any] | None
    attachment: Mapping[str, Any] | None = None

    def __post_init__(self) -> None:
        for field_name in (
            "model_endpoint_alias",
            "external_resource_alias",
            "model_id",
            "base_url",
            "prompt_template_id",
            "prompt_template_version",
        ):
            value = getattr(self, field_name)
            if not isinstance(value, str) or not value:
                raise ValueError(f"{field_name} must be non-empty text")
        if self.api_key_env is not None and (
            not isinstance(self.api_key_env, str) or not self.api_key_env
        ):
            raise ValueError("api_key_env must be absent or non-empty text")
        _digest(self.prompt_template_digest, field="prompt_template_digest")
        if (
            not isinstance(self.prompt, str)
            or not self.prompt
            or len(self.prompt.encode("utf-8")) > _MAX_MODEL_TEXT_BYTES
        ):
            raise ValueError("model prompt is empty or oversized")
        if (
            isinstance(self.timeout_s, bool)
            or not isinstance(self.timeout_s, (int, float))
            or not math.isfinite(float(self.timeout_s))
            or not 0.0 < float(self.timeout_s) <= _MAX_TIMEOUT_S
        ):
            raise ValueError("model timeout is outside its fixed bound")
        if (
            type(self.max_output_tokens) is not int
            or not 1 <= self.max_output_tokens <= 1_048_576
        ):
            raise ValueError("model output-token bound is invalid")
        if self.response_mode not in {"json_object", "tool_call"}:
            raise ValueError("model response mode is invalid")
        if self.tool_call_family not in {
            "openai_chat_tools",
            "qwen3_coder",
            "qwen3_xml",
        }:
            raise ValueError("model tool-call family is invalid")
        if self.response_mode == "tool_call" and not isinstance(
            self.response_tool, Mapping
        ):
            raise ValueError("tool-call response requires one exact tool")
        if self.response_mode == "json_object" and self.response_tool is not None:
            raise ValueError("JSON-object response cannot carry a tool")
        object.__setattr__(
            self,
            "response_tool",
            (
                None
                if self.response_tool is None
                else MappingProxyType(
                    _bounded_json_copy(
                        self.response_tool,
                        field="model response tool",
                    )
                )
            ),
        )
        attachment = (
            None
            if self.attachment is None
            else _bounded_json_copy(
                self.attachment,
                field="model attachment",
            )
        )
        if isinstance(attachment, Mapping) and attachment.get("kind") == (
            "snapshot_image"
        ):
            attachment = validate_program_snapshot_attachment(attachment)
        object.__setattr__(
            self,
            "attachment",
            None if attachment is None else MappingProxyType(attachment),
        )


@dataclass(frozen=True, slots=True)
class ProgramModelResponse:
    """Transport-neutral response before Program schema validation."""

    text: str | None = None
    tool_name: str | None = None
    tool_arguments: str | Mapping[str, Any] | None = None
    model_version: str = ""
    usage: Mapping[str, Any] | None = None

    def __post_init__(self) -> None:
        if self.text is not None and (
            not isinstance(self.text, str)
            or len(self.text.encode("utf-8")) > _MAX_MODEL_TEXT_BYTES
        ):
            raise ValueError("model response text is invalid or oversized")
        if self.tool_name is not None and (
            not isinstance(self.tool_name, str) or not self.tool_name
        ):
            raise ValueError("model tool name must be absent or non-empty text")
        if self.tool_arguments is not None and not isinstance(
            self.tool_arguments, (str, Mapping)
        ):
            raise TypeError("model tool arguments must be JSON text or a mapping")
        if isinstance(self.tool_arguments, str) and len(
            self.tool_arguments.encode("utf-8")
        ) > _MAX_MODEL_TEXT_BYTES:
            raise ValueError("model tool arguments exceed their fixed byte bound")
        if (
            not isinstance(self.model_version, str)
            or len(self.model_version.encode("utf-8")) > _MAX_MODEL_VERSION_BYTES
        ):
            raise ValueError("model_version must be bounded text")
        if self.usage is not None and not isinstance(self.usage, Mapping):
            raise TypeError("model usage must be absent or a mapping")
        object.__setattr__(
            self,
            "tool_arguments",
            (
                _bounded_json_copy(
                    self.tool_arguments,
                    field="model tool arguments",
                )
                if isinstance(self.tool_arguments, Mapping)
                else self.tool_arguments
            ),
        )
        object.__setattr__(
            self,
            "usage",
            (
                None
                if self.usage is None
                else MappingProxyType(
                    _bounded_json_copy(
                        self.usage,
                        field="model usage",
                        maximum_bytes=_MAX_MODEL_USAGE_BYTES,
                    )
                )
            ),
        )


class ProgramModelTransport(Protocol):
    """Transport that sends each request to its AI model component."""

    def validate_endpoint(
        self,
        *,
        model_endpoint_alias: str,
        external_resource_alias: str,
        model_id: str,
        request_contract: Mapping[str, Any],
    ) -> None: ...

    def complete(
        self,
        request: ProgramModelRequest,
        cancel_event: Event,
    ) -> ProgramModelResponse: ...


class ProgramSnapshotSource(Protocol):
    """Transport-neutral bounded source for one owner-attributed image."""

    def capture_snapshot(
        self,
        *,
        width: int,
        height: int,
        image_format: str,
        transport: str,
        timeout_s: float,
        cancel_event: Event,
    ) -> Mapping[str, Any]: ...


class _CapturedDeployment(Protocol):
    """The captured identity the scene reads check."""

    retained_bundle_id: str
    graph_revision: str


class _SceneTransport(Protocol):
    def scene(self) -> dict[str, Any]: ...

    def lookup_component_frame(self, body: Mapping[str, Any]) -> dict[str, Any]: ...


def _digest(value: object, *, field: str) -> str:
    if (
        not isinstance(value, str)
        or len(value) != 71
        or not value.startswith(_DIGEST_PREFIX)
        or any(character not in "0123456789abcdef" for character in value[7:])
    ):
        raise ProgramAssistantPortError(f"{field} must be an exact SHA-256 identity")
    return value


def _mapping(value: object, *, field: str) -> Mapping[str, Any]:
    if not isinstance(value, Mapping):
        raise ProgramAssistantPortError(f"{field} must be an object")
    return value


def _sequence(value: object, *, field: str) -> Sequence[Any]:
    if isinstance(value, (str, bytes)) or not isinstance(value, Sequence):
        raise ProgramAssistantPortError(f"{field} must be an array")
    return value


def _text(value: object, *, field: str, maximum_bytes: int = 512) -> str:
    if (
        not isinstance(value, str)
        or not value
        or len(value.encode("utf-8")) > maximum_bytes
    ):
        raise ProgramAssistantPortError(f"{field} must be bounded non-empty text")
    return value


def _same_scene_or_forward(candidate: Any, floor: Mapping[str, Any]) -> bool:
    """Whether ``candidate`` is ``floor`` or a newer revision of its Scene."""
    if not isinstance(candidate, Mapping) or set(candidate) != set(floor):
        return False
    scene = candidate.get("scene_revision")
    floor_scene = floor["scene_revision"]
    if not isinstance(scene, Mapping) or set(scene) != set(floor_scene):
        return False
    revision = scene.get("revision_id")
    return (
        candidate.get("retained_bundle_id") == floor["retained_bundle_id"]
        and candidate.get("graph_revision") == floor["graph_revision"]
        and scene.get("scene_id") == floor_scene["scene_id"]
        and type(revision) is int
        and revision >= floor_scene["revision_id"]
        and (
            revision != floor_scene["revision_id"]
            or scene.get("content_hash") == floor_scene["content_hash"]
        )
    )


def _exact(value: Mapping[str, Any], fields: set[str], *, path: str) -> None:
    if set(value) != fields:
        raise ProgramAssistantPortError(f"{path} has wrong fields")


def validate_program_snapshot_attachment(
    value: Mapping[str, Any],
) -> dict[str, Any]:
    """Validate and copy one exact inline snapshot attachment."""

    attachment = dict(_mapping(value, field="snapshot attachment"))
    _exact(
        attachment,
        {"data_url", "kind", "media_type", "source", "transport"},
        path="snapshot attachment",
    )
    media_type = attachment.get("media_type")
    if (
        attachment.get("kind") != "snapshot_image"
        or attachment.get("transport") != "inline_data_url"
        or media_type not in {"image/jpeg", "image/png"}
    ):
        raise ProgramAssistantPortError("snapshot attachment contract is invalid")
    data_url = attachment.get("data_url")
    prefix = f"data:{media_type};base64,"
    if (
        not isinstance(data_url, str)
        or not data_url.startswith(prefix)
        or len(data_url.encode("ascii", errors="ignore")) != len(data_url)
        or len(data_url) > len(prefix) + 4 * ((_MAX_INLINE_IMAGE_BYTES + 2) // 3)
    ):
        raise ProgramAssistantPortError("snapshot data URL is invalid or oversized")
    encoded_image = data_url[len(prefix) :]
    try:
        image = base64.b64decode(encoded_image, validate=True)
    except (binascii.Error, ValueError) as exc:
        raise ProgramAssistantPortError("snapshot data URL is not canonical base64") from exc
    if (
        not image
        or len(image) > _MAX_INLINE_IMAGE_BYTES
        or base64.b64encode(image).decode("ascii") != encoded_image
        or (media_type == "image/jpeg" and not image.startswith(b"\xff\xd8\xff"))
        or (
            media_type == "image/png"
            and not image.startswith(b"\x89PNG\r\n\x1a\n")
        )
    ):
        raise ProgramAssistantPortError("snapshot image payload is invalid")
    source = dict(_mapping(attachment.get("source"), field="snapshot source"))
    _exact(
        source,
        {
            "height",
            "image_sha256",
            "schema_version",
            "viewer_generation",
            "width",
        },
        path="snapshot source",
    )
    if (
        source.get("schema_version") != "manyforge.program_snapshot_source.v2"
        or type(source.get("viewer_generation")) is not int
        or not 0 <= source["viewer_generation"] <= _MAX_SAFE_INTEGER
        or type(source.get("width")) is not int
        or not 64 <= source["width"] <= 1_920
        or type(source.get("height")) is not int
        or not 64 <= source["height"] <= 1_080
        or source["image_sha256"]
        != _DIGEST_PREFIX + sha256(image).hexdigest()
    ):
        raise ProgramAssistantPortError("snapshot source identity is invalid")
    return {
        "data_url": data_url,
        "kind": "snapshot_image",
        "media_type": media_type,
        "source": source,
        "transport": "inline_data_url",
    }


def _template_value_matches(variable_type: str, value: Any) -> bool:
    if variable_type == "bool":
        return type(value) is bool
    if variable_type == "int64":
        return type(value) is int and -(1 << 63) <= value < 1 << 63
    if variable_type == "float64":
        return type(value) in {int, float} and math.isfinite(value)
    if variable_type in {"string", "scene_context"}:
        # scene_context: the id of a manifest the model receiver keeps.
        return type(value) is str
    return isinstance(value, (list, tuple)) and all(type(item) is str for item in value)


def _json_schema(
    declaration: Mapping[str, Any],
    template_variables: Mapping[str, Any],
) -> dict[str, Any]:
    fields = _sequence(declaration.get("fields"), field="output declaration fields")
    properties: dict[str, Any] = {}
    required: list[str] = []
    for index, raw in enumerate(fields):
        field = _mapping(raw, field=f"output declaration fields[{index}]")
        name = _text(field.get("field"), field="output field")
        declared_type = field.get("type")
        if declared_type == "bool":
            schema: dict[str, Any] = {"type": "boolean"}
        elif declared_type == "float64":
            schema = {"type": "number"}
        elif declared_type == "int64":
            schema = {"type": "integer"}
        elif declared_type in {"scene_resource", "string"}:
            schema = {"type": "string"}
        elif declared_type == "string_list":
            schema = {
                "type": "array",
                "items": {"type": "string"},
                "maxItems": 4_096,
            }
        elif declared_type == "stored_pose":
            schema = {
                "type": "object",
                "properties": {
                    "frame_ref": {
                        "type": "object",
                        "properties": {
                            "kind": {
                                "type": "string",
                                "enum": [
                                    "cell_frame",
                                    "target_frame",
                                    "scene_resource",
                                ],
                            },
                            "frame": {
                                "type": "object",
                                "properties": {
                                    "component_id": {"type": "string"},
                                    "frame_id": {"type": "string"},
                                },
                                "required": ["component_id", "frame_id"],
                                "additionalProperties": False,
                            },
                            "scene_resource_id": {"type": "string"},
                        },
                        "required": ["kind"],
                        "additionalProperties": False,
                    },
                    "position_m": {
                        "type": "array",
                        "items": {"type": "number"},
                        "minItems": 3,
                        "maxItems": 3,
                    },
                    "orientation": {
                        "type": "object",
                        "properties": {
                            "xyzw": {
                                "type": "array",
                                "items": {"type": "number"},
                                "minItems": 4,
                                "maxItems": 4,
                            },
                            "rpy_deg": {
                                "type": "array",
                                "items": {"type": "number"},
                                "minItems": 3,
                                "maxItems": 3,
                            },
                        },
                        "required": [],
                        "additionalProperties": False,
                    },
                },
                "required": ["frame_ref", "position_m", "orientation"],
                "additionalProperties": False,
            }
        else:
            raise ProgramAssistantPortError(
                f"model response field {name!r} has unsupported type {declared_type!r}"
            )
        if (
            declared_type == "scene_resource"
            and name == "selected_object_id"
            and isinstance(template_variables.get("candidate_object_ids"), list)
        ):
            schema["x-manyforge-enum-template-variable"] = "candidate_object_ids"
            schema["x-manyforge-enum-allow-empty-string"] = True
        properties[name] = schema
        required.append(name)
    return {
        "type": "object",
        "properties": properties,
        "required": required,
        "additionalProperties": False,
    }


def _validate_program_model_outputs(
    parsed: Any,
    declaration: Mapping[str, Any],
    program: Mapping[str, Any],
    frame_lookup: Callable[[Mapping[str, Any]], None],
) -> None:
    """Close Program-identity semantics outside the JSON-schema subset."""

    if not isinstance(parsed, Mapping):
        return
    scene_ids = {
        _text(
            _mapping(row, field="Program scene row").get("scene_resource_id"),
            field="scene_resource_id",
        )
        for row in _sequence(program.get("scene", ()), field="Program scene")
    }
    fields = _sequence(declaration.get("fields"), field="output declaration fields")
    for index, raw in enumerate(fields):
        field = _mapping(raw, field=f"output declaration fields[{index}]")
        name = _text(field.get("field"), field="output field")
        if field.get("type") == "scene_resource":
            value = parsed.get(name)
            empty_selection = (
                value == ""
                and parsed.get("outcome") in {"no_match", "ambiguous"}
            )
            if not empty_selection and value not in scene_ids:
                raise ModelOutputValidationError(
                    f"$.{name}: undeclared scene resource"
                )
        if field.get("type") != "stored_pose":
            continue
        pose = _mapping(parsed.get(name), field=f"model output {name}")
        frame = _mapping(pose.get("frame_ref"), field=f"model output {name}.frame_ref")
        kind = frame.get("kind")
        if kind == "cell_frame":
            expected_frame_fields = {"kind"}
        elif kind == "target_frame":
            expected_frame_fields = {"kind", "frame"}
            reference = _mapping(frame.get("frame"), field=f"model output {name}.frame_ref.frame")
            try:
                _program_direct_reference(dict(reference), path=f"$.{name}.frame_ref.frame", member="frame_id")
            except ProgramValidationError as exc:
                raise ModelOutputValidationError(str(exc)) from exc
            frame_lookup(reference)
        elif kind == "scene_resource":
            expected_frame_fields = {"kind", "scene_resource_id"}
            scene_resource_id = _text(
                frame.get("scene_resource_id"),
                field=f"model output {name}.frame_ref.scene_resource_id",
            )
            if scene_resource_id not in scene_ids:
                raise ModelOutputValidationError(
                    f"$.{name}.frame_ref.scene_resource_id: undeclared scene resource"
                )
        else:
            raise ModelOutputValidationError(
                f"$.{name}.frame_ref.kind: unsupported pose frame"
            )
        if set(frame) != expected_frame_fields:
            raise ModelOutputValidationError(
                f"$.{name}.frame_ref: fields disagree with frame kind"
            )
        orientation = _mapping(
            pose.get("orientation"),
            field=f"model output {name}.orientation",
        )
        if set(orientation) not in ({"xyzw"}, {"rpy_deg"}):
            raise ModelOutputValidationError(
                f"$.{name}.orientation: exactly one representation is required"
            )
        if "xyzw" in orientation:
            quaternion = _sequence(
                orientation["xyzw"],
                field=f"model output {name}.orientation.xyzw",
            )
            try:
                normalized_quaternion = [float(value) for value in quaternion]
                squared_norm = sum(
                    value * value for value in normalized_quaternion
                )
            except OverflowError as exc:
                raise ModelOutputValidationError(
                    f"$.{name}.orientation.xyzw: must be finite"
                ) from exc
            if not math.isfinite(squared_norm) or abs(squared_norm - 1.0) > 1e-6:
                raise ModelOutputValidationError(
                    f"$.{name}.orientation.xyzw: must be a unit quaternion"
                )


def _stringify_template_value(value: Any) -> str:
    if isinstance(value, str):
        return value
    try:
        return json.dumps(
            value,
            allow_nan=False,
            ensure_ascii=False,
            separators=(",", ":"),
            sort_keys=True,
        )
    except (TypeError, ValueError) as exc:
        raise ProgramAssistantPortError(
            "template variable is not bounded JSON data"
        ) from exc


def _json_bytes(value: Any, *, field: str) -> bytes:
    try:
        return json.dumps(
            value,
            allow_nan=False,
            ensure_ascii=False,
            separators=(",", ":"),
            sort_keys=True,
        ).encode("utf-8")
    except (TypeError, ValueError) as exc:
        raise ProgramAssistantPortError(f"{field} is not bounded JSON data") from exc


def _sha256_json(value: Any, *, field: str) -> str:
    return _DIGEST_PREFIX + sha256(_json_bytes(value, field=field)).hexdigest()


def _raw_response_bytes(value: Any) -> bytes:
    if isinstance(value, str):
        result = value.encode("utf-8")
    else:
        result = _json_bytes(value, field="raw model response")
    if len(result) > _MAX_MODEL_TEXT_BYTES:
        raise ProgramAssistantPortError("raw model response exceeds its fixed bound")
    return result


class HeadlessProgramSceneSource:
    """Read-only adapter over fresh logical-scene owner projection.

    Fixed-object poses are already cell-frame owner truth.  A carried object
    requires the optional native ``resolve_scene_resources`` transport method;
    this adapter never composes a carrier transform in Python.
    """

    def __init__(self, transport: _SceneTransport) -> None:
        if not callable(getattr(transport, "scene", None)):
            raise TypeError("scene transport has no callable scene")
        self._transport = transport

    def validate_component_frame(
        self, context: _CapturedDeployment, frame: Mapping[str, Any]
    ) -> None:
        """Check a model-supplied frame in the exact captured retained model."""
        lookup = getattr(self._transport, "lookup_component_frame", None)
        if not callable(lookup):
            raise RuntimeError("static component-frame lookup is unavailable")
        request = {
            "schema_version": "manyforge.component_frame_lookup.v1",
            "retained_bundle_id": context.retained_bundle_id,
            "graph_revision": context.graph_revision,
            "frame": dict(frame),
        }
        try:
            response = lookup(request)
        except Exception as exc:
            if getattr(exc, "code", None) in {"component_reference_missing", "frame_missing"}:
                raise ModelOutputValidationError(f"component frame is absent: {dict(frame)!r}") from exc
            raise
        expected = {**request, "schema_version": "manyforge.component_frame_lookup_result.v1", "exists": True}
        if not isinstance(response, Mapping) or dict(response) != expected:
            raise RuntimeError("static component-frame lookup crossed its captured identity")

    def _snapshot(
        self, context: _CapturedDeployment
    ) -> tuple[str, Mapping[str, Any], Mapping[str, Any]]:
        projection = self._transport.scene()
        if (
            not isinstance(projection, dict)
            or projection.get("schema_version")
            != "manyforge.scene_projection.v2"
        ):
            raise ProgramAssistantPortError(
                "headless scene read returned an unsupported projection"
            )
        logical = _mapping(projection.get("logical_scene"), field="logical_scene")
        if (
            logical.get("available") is not True
            or logical.get("freshness") != "fresh"
            or list(_sequence(logical.get("known_gaps"), field="known_gaps"))
        ):
            raise ProgramAssistantPortError("logical-scene owner truth is not fresh")
        payload = _mapping(logical.get("payload"), field="logical_scene.payload")
        if payload.get("api_version") != _SCENE_SOURCE_API:
            raise ProgramAssistantPortError(
                "logical-scene payload version is unsupported"
            )
        access = _mapping(payload.get("access"), field="logical_scene.access")
        active = _mapping(access.get("active_projection"), field="active_projection")
        if (
            active.get("retained_bundle_id") != context.retained_bundle_id
            or active.get("graph_revision") != context.graph_revision
            or access.get("projection_leases_open") is not True
        ):
            raise ProgramAssistantPortError(
                "logical scene differs from the captured Program deployment"
            )
        snapshot = _mapping(payload.get("snapshot"), field="logical_scene.snapshot")
        if dict(_mapping(snapshot.get("revision"), field="scene revision")) != dict(
            _mapping(active.get("scene_revision"), field="active scene revision")
        ):
            raise ProgramAssistantPortError(
                "logical scene snapshot and active projection disagree"
            )
        cell_id = _text(snapshot.get("cell_id"), field="cell_id")
        return cell_id, active, snapshot

    def state_json(self, context: _CapturedDeployment) -> str:
        _cell_id, active, snapshot = self._snapshot(context)
        return json.dumps(
            {
                "projection_revision": _thaw(active),
                "snapshot": _thaw(snapshot),
            },
            allow_nan=False,
            ensure_ascii=False,
            separators=(",", ":"),
            sort_keys=True,
        )

    def _resolve_carried_poses(
        self,
        active: Mapping[str, Any],
        carried: Sequence[str],
    ) -> dict[str, Any]:
        resolver = getattr(self._transport, "resolve_scene_resources", None)
        if not callable(resolver):
            raise ProgramAssistantPortError(
                "native carried-object pose projection is unavailable"
            )
        expected_revision = _thaw(active)
        ordered = sorted(carried)
        pose_by_id: dict[str, Any] = {}
        for start in range(0, len(ordered), _MAX_SCENE_POSE_QUERY_RESOURCES):
            batch = ordered[start : start + _MAX_SCENE_POSE_QUERY_RESOURCES]
            query = {
                "api_version": _SCENE_POSE_QUERY_API,
                "expected_projection_revision": expected_revision,
                "scene_resource_ids": batch,
            }
            response = resolver(query)
            if not isinstance(response, Mapping):
                raise ProgramAssistantPortError(
                    "native scene pose projection is not an object"
                )
            _exact(
                response,
                {
                    "api_version",
                    "poses",
                    "projection_revision",
                },
                path="native scene pose projection",
            )
            # Each batch resolves against the owner's current projection; a
            # newer revision of the same Scene is the latest truth.
            if (
                response["api_version"] != _SCENE_POSE_RESPONSE_API
                or not _same_scene_or_forward(
                    response["projection_revision"], expected_revision
                )
            ):
                raise ProgramAssistantPortError(
                    "native scene pose projection changed owner revision"
                )
            rows = _sequence(response.get("poses"), field="resolved scene poses")
            batch_poses: dict[str, Any] = {}
            previous = ""
            for index, raw_pose in enumerate(rows):
                pose = _mapping(raw_pose, field=f"resolved scene poses[{index}]")
                _exact(
                    pose,
                    {"pose_in_cell", "scene_resource_id"},
                    path=f"resolved scene poses[{index}]",
                )
                resource_id = _text(
                    pose.get("scene_resource_id"),
                    field="resolved scene_resource_id",
                )
                if resource_id <= previous:
                    raise ProgramAssistantPortError(
                        "native scene pose projection is not canonical"
                    )
                previous = resource_id
                batch_poses[resource_id] = _thaw(pose.get("pose_in_cell"))
            if set(batch_poses) != set(batch):
                raise ProgramAssistantPortError(
                    "native scene pose projection is incomplete"
                )
            pose_by_id.update(batch_poses)
        return pose_by_id

    def selection_objects(
        self,
        context: _CapturedDeployment,
        requested_ids: Sequence[str],
    ) -> tuple[str, list[dict[str, Any]], dict[str, Any]]:
        """The cell frame, the requested scene objects and the scene revision
        they were read at ({scene_id, revision_id, content_hash})."""

        cell_id, active, snapshot = self._snapshot(context)
        raw_requested = _sequence(requested_ids, field="requested scene resources")
        if len(raw_requested) > 4_096:
            raise ProgramAssistantPortError(
                "requested scene-resource set exceeds its fixed bound"
            )
        requested_rows = [
            _text(value, field=f"requested scene resources[{index}]")
            for index, value in enumerate(raw_requested)
        ]
        if len(requested_rows) != len(set(requested_rows)):
            raise ProgramAssistantPortError(
                "requested scene resources contain duplicates"
            )
        requested = set(requested_rows)
        objects: list[dict[str, Any]] = []
        carried: list[str] = []
        seen_resources: set[str] = set()
        for raw in _sequence(snapshot.get("objects"), field="scene objects"):
            row = dict(_mapping(raw, field="scene object"))
            resource_id = _text(row.get("scene_resource_id"), field="scene_resource_id")
            if resource_id in seen_resources:
                raise ProgramAssistantPortError(
                    "logical-scene projection repeats a scene resource"
                )
            seen_resources.add(resource_id)
            if requested and resource_id not in requested:
                continue
            placement = _mapping(row.get("placement"), field="scene object placement")
            kind = placement.get("kind")
            if kind == "cell_fixed":
                if placement.get("cell_id") != cell_id:
                    raise ProgramAssistantPortError(
                        "scene resource is fixed in another cell"
                    )
                row["pose_in_cell"] = _thaw(placement.get("pose_in_cell"))
                row["attached"] = False
            elif kind == "carried":
                carried.append(resource_id)
                row["attached"] = True
            else:
                raise ProgramAssistantPortError("scene resource placement is invalid")
            objects.append(row)

        if carried:
            pose_by_id = self._resolve_carried_poses(active, carried)
            for row in objects:
                resource_id = row["scene_resource_id"]
                if resource_id in pose_by_id:
                    row["pose_in_cell"] = pose_by_id[resource_id]
        return cell_id, objects, dict(_thaw(snapshot["revision"]))




__all__ = [
    "HeadlessProgramSceneSource",
    "ProgramAssistantPortError",
    "ProgramModelRequest",
    "ProgramModelResponse",
    "ProgramModelTransport",
    "ProgramModelTransportError",
    "ProgramSnapshotSource",
    "ProgramSnapshotSourceError",
    "validate_program_snapshot_attachment",
]
