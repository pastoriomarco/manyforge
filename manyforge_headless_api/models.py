"""Strict public request DTOs for the headless HTTP projection."""

from __future__ import annotations

import json
import re
import unicodedata
from typing import Annotated, Any, Literal

import rfc8785
from pydantic import (
    AfterValidator,
    BaseModel,
    BeforeValidator,
    ConfigDict,
    Field,
    PlainSerializer,
    WithJsonSchema,
    field_validator,
    field_serializer,
    model_validator,
    model_serializer,
)

from manyforge_behavior.failure_details import (
    FAILURE_ORIGIN_KINDS,
    MAX_FAILURE_DETAILS_BYTES,
    MAX_FAILURE_ORIGIN_TEXT_BYTES,
    require_failure_details,
)
from manyforge_behavior.project_paths import SCENARIO_NAME_MAX, SCENARIO_NAME_PATTERN
from manyforge_behavior.json_scalars import (
    MAXIMUM_INT64,
    MAXIMUM_SAFE_INTEGER,
    nonnegative_int64,
    nonnegative_int64_value,
)

from .program_binding_projection import validate_project_path


MAX_IDENTITY_BYTES = 256
# Contract 1.4: source_label is 1-128 bytes NFC with no control characters.
MAX_SOURCE_LABEL_BYTES = 128
MAXIMUM_SAFE_INTEGER_ID = 9_007_199_254_740_991
# Integer ids (contract 1.5): the member names stay, their type is a JSON
# integer within the Kernel JSON integer bound.
ProgramRunNumber = Annotated[int, Field(ge=1, le=MAXIMUM_SAFE_INTEGER_ID)]
OperationNumber = Annotated[int, Field(ge=1, le=MAXIMUM_SAFE_INTEGER_ID)]
NodeAttemptNumber = Annotated[int, Field(ge=1, le=MAXIMUM_SAFE_INTEGER_ID)]
MAX_ACTIVATION_ID_BYTES = 2_048
MAX_REASON_BYTES = 4096
MAX_BULK_MEMBERS = 256
# The Scenario project folder, resolved by the file-owning sender (Composer):
# absolute, lexically normalized, at most 4096 bytes, no NUL.
ProjectPath = Annotated[str, AfterValidator(validate_project_path)]
MAX_SCENE_POSE_QUERY_RESOURCES = 128
MAX_PROGRAM_RUN_REASON_BYTES = 4096
MAX_STOP_IDENTITY_BYTES = 128
MAX_STOP_REASON_BYTES = 1024
MAX_STOP_SELECTOR_TARGETS = 4096
MAX_OPERATION_PARTICIPANTS = 4096
MAX_RUNTIME_SCALE_SELECTOR_JSON_BYTES = 2 * 1024 * 1024
SHA256_PATTERN = r"^sha256:[0-9a-f]{64}$"
# A formed request key as carried downstream: 32 lowercase hex characters.
REQUEST_KEY_PATTERN = r"^[0-9a-f]{32}$"
_SHA256_RE = re.compile(SHA256_PATTERN)


def validate_failure_details_and_origin(details: Any, origin: Any) -> None:
    """Reject run-record failure fields outside their closed bounded shape.

    The registered keys and bounds are the Program runtime's own constants.
    Values pass through unchanged; nothing here derives or selects recovery.
    """
    if details is not None:
        require_failure_details(details)
        try:
            encoded = rfc8785.dumps(details)
        except (rfc8785.CanonicalizationError, UnicodeError, ValueError) as exc:
            raise ValueError("failure details are not canonical JSON") from exc
        if len(encoded) > MAX_FAILURE_DETAILS_BYTES:
            raise ValueError("failure details exceed their byte bound")
    if origin is None:
        if details is not None:
            raise ValueError("failure details require a failure origin")
        return
    if not isinstance(origin, dict) or set(origin) != {
        "kind",
        "node_instance_id",
        "owner_api",
    }:
        raise ValueError("failure origin fields are invalid")
    kind = origin["kind"]
    node = origin["node_instance_id"]
    owner_api = origin["owner_api"]
    for value in (node, owner_api):
        if value is not None and not (
            isinstance(value, str)
            and value
            and len(value.encode("utf-8")) <= MAX_FAILURE_ORIGIN_TEXT_BYTES
        ):
            raise ValueError("failure origin identity is invalid")
    if not isinstance(kind, str) or kind not in FAILURE_ORIGIN_KINDS:
        raise ValueError("failure origin kind is unsupported")
    if not (
        (kind == "program_node" and node is not None and owner_api is None)
        or (kind == "owner" and node is not None)
        or (kind == "program_runner" and owner_api is None)
    ):
        raise ValueError("failure origin kind is invalid")


def _bounded_nfc(value: str, *, label: str, maximum_bytes: int) -> str:
    if not value or unicodedata.normalize("NFC", value) != value:
        raise ValueError(f"{label} must be non-empty NFC text")
    if len(value.encode("utf-8")) > maximum_bytes:
        raise ValueError(f"{label} exceeds {maximum_bytes} UTF-8 bytes")
    return value


def decode_runtime_scale_selector_query(value: str) -> Any:
    """Decode the grouped selector query using the public JSON strictness rules."""
    if len(value.encode("utf-8")) > MAX_RUNTIME_SCALE_SELECTOR_JSON_BYTES:
        raise ValueError(
            "group_targets exceeds the runtime-scale selector byte bound"
        )

    def reject_constant(token: str) -> None:
        raise ValueError(f"non-finite JSON number {token} is forbidden")

    def reject_duplicate_keys(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
        result: dict[str, Any] = {}
        for key, item in pairs:
            if key in result:
                raise ValueError(f"duplicate JSON key {key!r}")
            result[key] = item
        return result

    try:
        return json.loads(
            value,
            parse_constant=reject_constant,
            object_pairs_hook=reject_duplicate_keys,
        )
    except RecursionError as exc:
        raise ValueError("group_targets JSON nesting is too deep") from exc


class StrictRequest(BaseModel):
    """Forbid coercion and caller-invented fields at public mutation ingress."""

    model_config = ConfigDict(extra="forbid", strict=True, frozen=True)


class ProgramTargetReferenceRequest(StrictRequest):
    component_id: str
    command_target_id: str

    @field_validator(
        "component_id",
        "command_target_id",
    )
    @classmethod
    def validate_identity(cls, value: str, info) -> str:
        return _bounded_nfc(value, label=info.field_name, maximum_bytes=MAX_IDENTITY_BYTES)


class ProgramFrameReferenceRequest(StrictRequest):
    component_id: str
    frame_id: str

    @field_validator(
        "component_id",
        "frame_id",
    )
    @classmethod
    def validate_identity(cls, value: str, info) -> str:
        return _bounded_nfc(value, label=info.field_name, maximum_bytes=MAX_IDENTITY_BYTES)


class ProgramCollisionBodyReferenceRequest(StrictRequest):
    component_id: str
    collision_body_id: str

    @field_validator(
        "component_id",
        "collision_body_id",
    )
    @classmethod
    def validate_identity(cls, value: str, info) -> str:
        return _bounded_nfc(value, label=info.field_name, maximum_bytes=MAX_IDENTITY_BYTES)


class ProgramSignalReferenceRequest(StrictRequest):
    component_id: str
    signal_name: str

    @field_validator(
        "component_id",
        "signal_name",
    )
    @classmethod
    def validate_identity(cls, value: str, info) -> str:
        return _bounded_nfc(value, label=info.field_name, maximum_bytes=MAX_IDENTITY_BYTES)


class TargetObservationQuery(StrictRequest):
    """One exact, effect-free read of a captured Program target.

    `frame_transform` names no target: it expresses `pose`, given in
    `source_frame`, in `target_frame` through the cell frame resolver.
    `io_signal` reads one component-owned boolean signal.
    """

    schema_version: Literal["manyforge.target_observation_query.v3"]
    program_binding_id: Annotated[str, Field(pattern=SHA256_PATTERN)]
    target: ProgramTargetReferenceRequest | None = None
    kind: Literal["frame_pose", "gripper_status", "frame_transform", "io_signal"]
    frame: ProgramFrameReferenceRequest | None = None
    signal: ProgramSignalReferenceRequest | None = None
    relative_to_frame: ProgramFrameReferenceRequest | None = None
    pose: Pose3Request | None = None
    source_frame: FrameReferenceRequest | None = None
    target_frame: FrameReferenceRequest | None = None

    @model_validator(mode="after")
    def exact_query(self) -> "TargetObservationQuery":
        transform = self.kind == "frame_transform"
        if transform != (self.pose is not None) or any(
            (frame is not None) != transform
            for frame in (self.source_frame, self.target_frame)
        ):
            raise ValueError("only a frame-transform query names a pose and two frames")
        needs_target = self.kind in ("frame_pose", "gripper_status")
        if needs_target != (self.target is not None):
            raise ValueError("only frame-pose and gripper-status queries name a target")
        frame_query = self.kind == "frame_pose"
        if frame_query != (self.frame is not None):
            raise ValueError("only a frame-pose query names a frame")
        if not frame_query and self.relative_to_frame is not None:
            raise ValueError("only a frame-pose query names a relative frame")
        if (self.kind == "io_signal") != (self.signal is not None):
            raise ValueError("only an I/O signal query names a signal")
        return self


class SkillExpansionRequest(StrictRequest):
    """Effect-free authoring expansion against one selected build environment."""

    schema_version: Literal["manyforge.skill_expansion_request.v2"]
    expected_environment_digest: Annotated[str, Field(pattern=SHA256_PATTERN)]
    skill_id: str = Field(pattern=r"^[a-z][a-z0-9_.-]{0,127}$")
    instance_prefix: str = Field(pattern=r"^[a-z][a-z0-9_.-]{0,127}$")
    arguments: dict[str, Any] = Field(max_length=32)
    program_context: dict[str, Any] = Field(
        description="Portable Program declarations without tree/revision or Composer forest/layout fields."
    )


class ProgramOperationQuery(StrictRequest):
    """Select one resident operation from exact backend-owned Program scope."""

    schema_version: Literal["manyforge.program_operation_query.v3"]
    program_binding_id: Annotated[str, Field(pattern=SHA256_PATTERN)]
    program_run_id: ProgramRunNumber
    target: ProgramTargetReferenceRequest


class RequestContext(StrictRequest):
    """The request context of one request: ``{request_key, source_label}``.

    At HTTP ingress ``request_key`` is the client's 32-hex key, unchecked
    here: Headless forms the key (class 3, or a Headless key for a Stop) and
    refuses a missing or invalid one with its own typed code. Downstream
    every request context carries the formed key.
    """

    request_key: str | None = None
    source_label: str

    @field_validator("source_label")
    @classmethod
    def validate_source_label(cls, value: str) -> str:
        if any(unicodedata.category(character) == "Cc" for character in value):
            raise ValueError("source_label must not contain control characters")
        return _bounded_nfc(
            value,
            label="source_label",
            maximum_bytes=MAX_SOURCE_LABEL_BYTES,
        )


class CallerAttributionRequest(RequestContext):
    """A request with its context at the top level.

    ``application_start_id`` is the ``A`` the caller built the request
    against; Headless checks it once where the request names a value minted
    inside one start (contract 1.6).
    """

    # Checked once at the Headless edge and never serialized downstream.
    application_start_id: str | None = Field(default=None, exclude=True)


class StartIdentityRequest(StrictRequest):
    """The ``A`` of a request whose context is nested."""

    # Checked once at the Headless edge and never serialized downstream.
    application_start_id: str | None = Field(default=None, exclude=True)


class ManagerApplyAcknowledgementContext(RequestContext):
    """Bounded audit context for one operator acknowledgement attempt.

    The Apply identity is carried separately in the URL/private command.
    """


class ManagerApplyAcknowledgementRequest(StartIdentityRequest):
    request_context: ManagerApplyAcknowledgementContext


class AuthoringMutationContext(CallerAttributionRequest):
    """Exact owner-issued context carried by one authoring transaction."""

    expected_admission_generation: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]


class AuthoringMutationSettlementRequest(StartIdentityRequest):
    """Settle exactly one previously issued authoring claim.

    ``request_key`` is the key of the request that causes the release
    (contract 1.15.2); Headless forms it like every HTTP key. The claim is
    named by its own identity, not by this key.
    """

    request_key: str | None = None
    claim: dict[str, Any]
    settlement_kind: Literal["owner_commit", "proven_no_effect"]
    evidence_digest: Annotated[str, Field(pattern=SHA256_PATTERN)]


class AcknowledgeAlarmRequest(CallerAttributionRequest):
    activation_id: str
    expected_record_revision: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]
    reason: str | None = None
    confirmed: bool

    @field_validator("activation_id")
    @classmethod
    def validate_activation_id(cls, value: str) -> str:
        return _bounded_nfc(
            value,
            label="activation_id",
            maximum_bytes=MAX_ACTIVATION_ID_BYTES,
        )

    @field_validator("reason")
    @classmethod
    def validate_reason(cls, value: str | None) -> str | None:
        if value is None:
            return None
        return _bounded_nfc(value, label="reason", maximum_bytes=MAX_REASON_BYTES)


class AlarmMemberRequest(StrictRequest):
    condition_id: str
    activation_id: str
    record_revision: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]

    @field_validator("condition_id")
    @classmethod
    def validate_member_condition_id(cls, value: str) -> str:
        return _bounded_nfc(
            value,
            label="condition_id",
            maximum_bytes=MAX_IDENTITY_BYTES,
        )

    @field_validator("activation_id")
    @classmethod
    def validate_member_activation_id(cls, value: str) -> str:
        return _bounded_nfc(
            value,
            label="activation_id",
            maximum_bytes=MAX_ACTIVATION_ID_BYTES,
        )


class AcknowledgeAllAlarmsRequest(CallerAttributionRequest):
    members: Annotated[list[AlarmMemberRequest], Field(max_length=MAX_BULK_MEMBERS)]
    expected_generation: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]
    reason: str | None = None
    confirmed: bool

    @field_validator("reason")
    @classmethod
    def validate_reason(cls, value: str | None) -> str | None:
        if value is None:
            return None
        return _bounded_nfc(value, label="reason", maximum_bytes=MAX_REASON_BYTES)

    @model_validator(mode="after")
    def validate_exact_membership(self) -> "AcknowledgeAllAlarmsRequest":
        keys = [
            (item.condition_id, item.activation_id, item.record_revision)
            for item in self.members
        ]
        if keys != sorted(keys) or len(keys) != len(set(keys)):
            raise ValueError("members must be strictly sorted and unique")
        return self


class ExpectedCurrentRequest(StrictRequest):
    graph_revision: str
    retained_bundle_id: str

    @field_validator(
        "graph_revision",
        "retained_bundle_id",
    )
    @classmethod
    def validate_revision(cls, value: str, info) -> str:
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAX_IDENTITY_BYTES,
        )


class ManagerDeploymentCandidateReceipt(StrictRequest):
    schema_version: Literal["manyforge.manager_deployment_candidate_receipt.v3"]
    deployment_revision: Annotated[str, Field(pattern=SHA256_PATTERN)]
    prepared_activation_id: Annotated[str, Field(pattern=SHA256_PATTERN)]
    candidate_retained_bundle_id: str
    candidate_graph_revision: str
    expected_current: ExpectedCurrentRequest
    expected_admission_generation: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]
    # Digest of the Manager's authoritative preview impact; a
    # destructive impact must be accepted via ``accepted_impact_digest``.
    impact_digest: Annotated[str, Field(pattern=SHA256_PATTERN)]
    destructive_impact: bool
    receipt_digest: Annotated[str, Field(pattern=SHA256_PATTERN)]

    @field_validator(
        "candidate_retained_bundle_id",
        "candidate_graph_revision",
    )
    @classmethod
    def validate_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAX_IDENTITY_BYTES,
        )


class ManagerDeploymentCandidatePreviewRequest(StrictRequest):
    deployment_revision: Annotated[str, Field(pattern=SHA256_PATTERN)]
    candidate_retained_bundle_id: str
    candidate_graph_revision: str
    prepared_activation_id: Annotated[str, Field(pattern=SHA256_PATTERN)]
    expected_current: ExpectedCurrentRequest
    expected_admission_generation: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]
    # Checked once at the Headless edge and never serialized downstream.
    application_start_id: str | None = Field(default=None, exclude=True)

    @field_validator(
        "candidate_retained_bundle_id",
        "candidate_graph_revision",
    )
    @classmethod
    def validate_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAX_IDENTITY_BYTES,
        )


class ReferenceValidationGeneration(StrictRequest):
    workspace_epoch: str
    workspace_revision: Annotated[int, Field(ge=1, le=MAXIMUM_SAFE_INTEGER)]
    program_draft_id: str
    program_draft_revision: Annotated[int, Field(ge=0, le=MAXIMUM_SAFE_INTEGER)]
    deployment_draft_id: str
    deployment_draft_revision: Annotated[int, Field(ge=0, le=MAXIMUM_SAFE_INTEGER)]

    @field_validator(
        "workspace_epoch",
        "program_draft_id",
        "deployment_draft_id",
    )
    @classmethod
    def validate_identity(cls, value: str, info) -> str:
        return _bounded_nfc(value, label=info.field_name, maximum_bytes=MAX_IDENTITY_BYTES)


class ProgramReferenceValidationRequest(StrictRequest):
    schema_version: Literal["manyforge.program_reference_validation_request.v3"]
    workspace_generation: ReferenceValidationGeneration
    program_content_digest: Annotated[str, Field(pattern=SHA256_PATTERN)]
    program: dict[str, Any]
    draft: bool
    deployment: dict[str, Any]
    # Exactly one: the full closure, or the sha256 of its RFC 8785 bytes when
    # Headless already holds the prepared candidate for it.
    model_source_closure: dict[str, Any] | None = None
    model_source_closure_digest: Annotated[str, Field(pattern=SHA256_PATTERN)] | None = None

    @model_validator(mode="after")
    def require_one_model_source_form(self) -> "ProgramReferenceValidationRequest":
        if (self.model_source_closure is None) == (self.model_source_closure_digest is None):
            raise ValueError("exactly one of model_source_closure and model_source_closure_digest is required")
        return self


class ComponentFrameLookupRequest(StrictRequest):
    schema_version: Literal["manyforge.component_frame_lookup.v1"]
    retained_bundle_id: Annotated[str, Field(pattern=SHA256_PATTERN)]
    graph_revision: Annotated[str, Field(pattern=SHA256_PATTERN)]
    frame: ProgramFrameReferenceRequest

    @model_validator(mode="after")
    def validate_frame_ids(self) -> "ComponentFrameLookupRequest":
        if (len(self.frame.component_id.encode("utf-8")) > 128
                or re.fullmatch(r"[a-z][a-z0-9_.-]*", self.frame.component_id) is None
                or len(self.frame.frame_id.encode("utf-8")) > 128
                or re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_.-]*", self.frame.frame_id) is None):
            raise ValueError("frame must be an exact bounded component/frame reference")
        return self


class ActivationPreparationRequest(StartIdentityRequest):
    # The command's identity (OD-214): a resend with the same key gets the
    # same row back and prepares nothing again.
    request_key: Annotated[str, Field(pattern=REQUEST_KEY_PATTERN)]
    source_document_digest: Annotated[str, Field(pattern=SHA256_PATTERN)]
    scenario_id: str
    project_path: ProjectPath
    captured_input_digest: Annotated[str, Field(pattern=SHA256_PATTERN)]
    deployment: dict[str, Any]
    model_source_closure: dict[str, Any]
    # The Program's and the perception workpiece scene meshes captured once
    # (OD-335, OD-460); the preparer checks their URI set and bytes.
    scene_mesh_closure: dict[str, Any]
    program: dict[str, Any] | None
    expected_admission_generation: Annotated[
        int, Field(ge=1, le=9_007_199_254_740_991)
    ]

    @model_validator(mode="before")
    @classmethod
    def refuse_removed_parameter_overrides(cls, value: Any) -> Any:
        if isinstance(value, dict) and "typed_parameter_overrides" in value:
            raise ValueError(
                "typed_parameter_overrides was removed: Program parameters "
                "always take their Program defaults"
            )
        return value

    @field_validator("scenario_id")
    @classmethod
    def validate_scenario_id(cls, value: str) -> str:
        return _bounded_nfc(
            value, label="scenario_id", maximum_bytes=MAX_IDENTITY_BYTES
        )

    @model_validator(mode="after")
    def require_complete_input(self) -> "ActivationPreparationRequest":
        if (
            not self.deployment
            or not self.model_source_closure
            or not self.scene_mesh_closure
            or (self.program is not None and not self.program)
        ):
            raise ValueError(
                "deployment, model_source_closure and scene_mesh_closure must be "
                "non-empty objects; "
                "program must be null or a non-empty object"
            )
        return self


class PreparedScenarioOrigin(StrictRequest):
    kind: Literal["scenario"]
    scenario_id: str
    source_document_digest: Annotated[str, Field(pattern=SHA256_PATTERN)]
    project_path: ProjectPath

    @field_validator("scenario_id")
    @classmethod
    def validate_scenario_id(cls, value: str) -> str:
        return _bounded_nfc(
            value, label="scenario_id", maximum_bytes=MAX_IDENTITY_BYTES
        )


PreparedActivationOrigin = Annotated[
    PreparedScenarioOrigin, Field(discriminator="kind")
]


class PreparedSceneMeshRow(StrictRequest):
    """One captured Program scene mesh of a prepared activation (OD-335)."""

    byte_size: Annotated[int, Field(ge=1, le=256 * 1024 * 1024)]
    content_digest: Annotated[str, Field(pattern=SHA256_PATTERN)]
    resource_uri: str

    @field_validator("resource_uri")
    @classmethod
    def validate_uri(cls, value: str) -> str:
        return _bounded_nfc(
            value, label="resource_uri", maximum_bytes=MAX_ACTIVATION_ID_BYTES
        )


class ManagerApplyPreparedActivation(StrictRequest):
    """Exact prepared activation accepted by one named Apply.

    Every member is captured once before acceptance. The Manager records these
    facts in its durable Apply intent and never reopens a mutable
    Scenario/catalog selection, draft or current-selection fact to reconstruct
    the operation input. The bounded prepared runtime input itself stays with
    its existing owner: ``prepared_activation_id`` is that owner's exact
    transfer handle and binds the whole prepared value.
    """

    captured_input_digest: Annotated[str, Field(pattern=SHA256_PATTERN)]
    schema_version: Literal["manyforge.prepared_activation_input.v8"]
    origin: PreparedActivationOrigin
    deployment_revision: Annotated[str, Field(pattern=SHA256_PATTERN)]
    retained_bundle_id: Annotated[str, Field(pattern=SHA256_PATTERN)]
    graph_revision: Annotated[str, Field(pattern=SHA256_PATTERN)]
    program_revision: Annotated[str, Field(pattern=SHA256_PATTERN)] | None
    # Exactly one typed outcome: {"kind": "bound", "program_binding_id"}
    # or {"kind": "non_executable", "outcome"}, or {"kind": "no_program"}.
    # The Manager verifies it against the immutable stored activation.
    program_outcome: dict[str, Any]
    node_environment_digest: Annotated[str, Field(pattern=SHA256_PATTERN)]
    assistant_mode: Literal["required", "optional"]
    prepared_activation_id: Annotated[str, Field(pattern=SHA256_PATTERN)]
    # Sorted by resource_uri, unique; empty when the Program has no mesh.
    scene_meshes: Annotated[list[PreparedSceneMeshRow], Field(max_length=4096)]

    @field_validator("scene_meshes")
    @classmethod
    def validate_scene_meshes(
        cls, value: list[PreparedSceneMeshRow]
    ) -> list[PreparedSceneMeshRow]:
        uris = [row.resource_uri for row in value]
        if any(left >= right for left, right in zip(uris, uris[1:])):
            raise ValueError("scene_meshes must be sorted by resource_uri and unique")
        return value

    @field_validator("program_outcome")
    @classmethod
    def validate_program_outcome(cls, value: dict[str, Any]) -> dict[str, Any]:
        kind = value.get("kind")
        if kind == "no_program":
            if set(value) != {"kind"}:
                raise ValueError("no_program must not carry Program facts")
        elif kind == "bound":
            binding_id = value.get("program_binding_id")
            if set(value) != {"kind", "program_binding_id"} or not (
                isinstance(binding_id, str) and _SHA256_RE.fullmatch(binding_id)
            ):
                raise ValueError("bound Program outcome must name one binding")
        elif kind == "non_executable":
            outcome = value.get("outcome")
            if (
                set(value) != {"kind", "outcome"}
                or not isinstance(outcome, dict)
                or outcome.get("api_version")
                != "manyforge.program-binding-outcome.v2"
                or not outcome.get("unresolved_targets")
            ):
                raise ValueError(
                    "non-executable Program outcome must name its references"
                )
        else:
            raise ValueError("Program outcome kind is unsupported")
        return value

    @model_validator(mode="after")
    def require_program_identity(self) -> "ManagerApplyPreparedActivation":
        if self.program_outcome["kind"] == "no_program":
            # Its scene meshes are the perception workpiece meshes only
            # (OD-460); the deployment verifier checks the URI set.
            if (
                self.program_revision is not None
                or self.assistant_mode != "optional"
            ):
                raise ValueError("no_program requires no Program identity")
        elif self.program_revision is None:
            raise ValueError("selected Program requires its revision")
        return self


class ManagerApplyRequest(CallerAttributionRequest):
    # What the caller asked (OD-591 Q-6, a closed set): the Manager keeps it
    # in the Apply's intent and History record.
    apply_kind: Literal["load", "new", "apply", "revert"]
    scene_initialization: Literal["preserve", "initialize"] = "preserve"
    deployment_revision: Annotated[str, Field(pattern=SHA256_PATTERN)]
    expected_current: ExpectedCurrentRequest
    reject_if_affected_busy: bool
    prepared_activation: ManagerApplyPreparedActivation
    expected_admission_generation: Annotated[
        int | None, Field(ge=1, le=9_007_199_254_740_991)
    ] = None
    parent_authoring_claim: dict[str, Any] | None = None
    candidate_receipt: ManagerDeploymentCandidateReceipt
    # Explicit acceptance of the receipt's exact destructive impact. The
    # Manager revalidates the impact and refuses a stale or missing acceptance
    # for every caller, so this is not a GUI-only guard.
    accepted_impact_digest: Annotated[
        str | None, Field(pattern=SHA256_PATTERN)
    ] = None

    @model_validator(mode="after")
    def require_busy_rejection(self) -> "ManagerApplyRequest":
        if not self.reject_if_affected_busy:
            raise ValueError("reject_if_affected_busy must be true")
        if (self.expected_admission_generation is None) == (
            self.parent_authoring_claim is None
        ):
            raise ValueError(
                "exactly one direct admission generation or parent authoring "
                "claim is required"
            )
        expected_generation = self.expected_admission_generation
        if expected_generation is not None and (
            self.candidate_receipt.expected_admission_generation != expected_generation
        ):
            raise ValueError("candidate receipt admission generation differs")
        if (
            self.candidate_receipt.deployment_revision != self.deployment_revision
            or self.candidate_receipt.expected_current != self.expected_current
        ):
            raise ValueError("candidate receipt does not match Apply selection")
        if (
            self.prepared_activation.deployment_revision
            != self.deployment_revision
            or self.candidate_receipt.prepared_activation_id
            != self.prepared_activation.prepared_activation_id
        ):
            raise ValueError(
                "prepared activation does not match the Apply deployment selection"
            )
        return self


class ProgramRunStartRequest(CallerAttributionRequest):
    """Start exactly the Applied Program selected by these immutable facts."""

    scenario_id: Annotated[
        str, Field(min_length=1, max_length=SCENARIO_NAME_MAX, pattern=SCENARIO_NAME_PATTERN)
    ]
    source_document_digest: Annotated[str, Field(pattern=SHA256_PATTERN)]
    expected_applied_record_digest: Annotated[
        str,
        Field(pattern=SHA256_PATTERN),
    ]
    draft_program_revision: Annotated[str, Field(pattern=SHA256_PATTERN)]


class ProgramScenePreparationRequest(CallerAttributionRequest):
    """Prepare the exact current Applied Program scene while the cycle is Idle."""

    clear_empty_scene: bool = False

    expected_applied_record_digest: Annotated[
        str | None,
        Field(pattern=SHA256_PATTERN),
    ]
    expected_admission_generation: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]
    expected_publication_generation: Annotated[int | None, Field(ge=1, le=9_007_199_254_740_991)] = None

    @model_validator(mode="after")
    def exact_scene_preparation_target(self) -> "ProgramScenePreparationRequest":
        direct = self.clear_empty_scene and self.expected_applied_record_digest is None
        if direct != (self.expected_publication_generation is not None):
            raise ValueError("direct empty Scene clear requires the current publication generation")
        if self.expected_applied_record_digest is None and not direct:
            raise ValueError("Program scene preparation requires an Applied record")
        return self


def _program_run_reason(value: str | None) -> str | None:
    if value is None:
        return None
    return _bounded_nfc(
        value,
        label="reason",
        maximum_bytes=MAX_PROGRAM_RUN_REASON_BYTES,
    )


class ProgramSelectionStopRequest(CallerAttributionRequest):
    """Stop immutable Program membership, never caller-selected operations.

    Headless only: sent to the Kernel, never to the runner (1.15.1).
    """

    program_run_id: ProgramRunNumber
    reason: str | None = None
    group_ids: Annotated[
        list[
            Annotated[
                str, Field(pattern=r"^[a-z][a-z0-9_.-]*$", min_length=1, max_length=128)
            ]
        ],
        Field(min_length=1, max_length=4096),
    ] = Field(default_factory=lambda: ["all"])

    @field_validator("reason")
    @classmethod
    def validate_selection_reason(cls, value: str | None) -> str | None:
        return _program_run_reason(value)


class ProgramSelectionResumeRequest(ProgramSelectionStopRequest):
    """Reassess and release one selection of the exact current Program run.

    Fenced on run id and hold revision only: tree ticks
    raise the run revision without changing what Run/Resume releases.
    """

    expected_hold_revision: Annotated[int, Field(ge=0, le=9_007_199_254_740_991)]


class ProgramSelectionStartRequest(ProgramSelectionResumeRequest):
    """Release one initially Ready selection of the current Program run."""


class ProgramCycleResetRequest(CallerAttributionRequest):
    reload_initial_scene: bool = False
    reset_robot_position: bool = False
    # OD-393: every persistent key returns to `initial:` (or empty).
    reset_stored_values: bool = False
    program_run_id: ProgramRunNumber | None
    expected_cycle_generation: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]
    expected_claim_generation: (
        Annotated[int, Field(ge=1, le=9_007_199_254_740_991)] | None
    ) = None
    terminal_reference: Annotated[str, Field(pattern=SHA256_PATTERN)] | None = None
    settlement_evidence_digest: Annotated[str, Field(pattern=SHA256_PATTERN)] | None = (
        None
    )


class ProgramRunControlRequest(CallerAttributionRequest):
    """Common exact fence for one current-run-only control."""

    program_run_id: ProgramRunNumber
    expected_run_revision: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]


class ProgramHaltResumeRequest(ProgramRunControlRequest):
    """Execute after Halt: resume one exact tree the Halt froze."""

    reason: str | None = None

    @field_validator("reason")
    @classmethod
    def validate_resume_reason(cls, value: str | None) -> str | None:
        if value is None:
            return None
        return _bounded_nfc(
            value,
            label="reason",
            maximum_bytes=MAX_PROGRAM_RUN_REASON_BYTES,
        )


class ProgramHaltDiscardRequest(ProgramHaltResumeRequest):
    """Discard one exact halted tree and reset its Program cycle."""

    expected_cycle_generation: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]
    expected_claim_generation: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]


class RuntimeBlackboardWriteRequest(ProgramRunControlRequest):
    key: str
    value: Any

    @field_validator("key")
    @classmethod
    def validate_key(cls, value: str) -> str:
        return _bounded_nfc(value, label="key", maximum_bytes=MAX_IDENTITY_BYTES)


class PersistentKeyValuesClearRequest(CallerAttributionRequest):
    """Reset every writable persistent key of the Applied Scenario at once.

    Exactly one Reset per key the Applied Program declares writable (access
    write or read_write): each starts again from `initial:`, or empty; read
    keys keep their stored values. Clearing is refused while a run holds the
    values. Without a run the last admitted edit wins; a request already
    applied is refused by its identity, never applied again.
    `project_path` names the Applied Scenario project the operator saw.
    """

    project_path: ProjectPath


class PersistentKeyValueResetRequest(CallerAttributionRequest):
    """Forget one stored value so the key starts again from `initial:`.

    The expected Applied Program revision fences the declaration the operator
    saw. While a run holds the values the edit names it and the revision the
    operator saw (`program_run_id` with `expected_run_revision`); without a
    run the last admitted edit wins. The Program runner refuses a changed
    Program or run, and a request already applied, by its identity.
    `project_path` names the Applied Scenario project the operator saw.
    """

    project_path: ProjectPath
    key: str
    expected_program_revision: Annotated[str, Field(pattern=SHA256_PATTERN)]
    program_run_id: ProgramRunNumber | None = None
    expected_run_revision: (
        Annotated[int, Field(ge=1, le=9_007_199_254_740_991)] | None
    ) = None

    @field_validator("key")
    @classmethod
    def validate_key(cls, value: str) -> str:
        return _bounded_nfc(value, label="key", maximum_bytes=MAX_IDENTITY_BYTES)

    @model_validator(mode="after")
    def exact_fence(self) -> "PersistentKeyValueResetRequest":
        if (self.program_run_id is None) != (self.expected_run_revision is None):
            raise ValueError("program_run_id and expected_run_revision are paired")
        return self


class PersistentKeyValueSetRequest(PersistentKeyValueResetRequest):
    """Store one persistent blackboard value, validated against its declaration."""

    value: Any


class ManualResultStageRequest(ProgramRunControlRequest):
    node_instance_id: str
    node_attempt_id: NodeAttemptNumber
    outcome: Literal["succeeded", "failed"]
    output: Any = None

    @field_validator("node_instance_id")
    @classmethod
    def validate_attempt_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value, label=info.field_name, maximum_bytes=MAX_IDENTITY_BYTES
        )


class CycleRecoveryActionRequest(CallerAttributionRequest):
    """Consume exactly one current owner-issued cycle recovery offer."""

    offer_id: Annotated[str, Field(pattern=SHA256_PATTERN)]
    offer_revision: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]
    # One action of the offer: a recovery action, or the option id that
    # answers an operator question. The Program runner checks it against
    # the current offer.
    action_id: Annotated[
        str, Field(pattern=r"^[a-z][a-z0-9_.-]*$", max_length=128)
    ]
    reason: str | None = None

    @field_validator("reason")
    @classmethod
    def validate_recovery_reason(cls, value: str | None) -> str | None:
        if value is None:
            return None
        return _bounded_nfc(value, label="reason", maximum_bytes=MAX_STOP_REASON_BYTES)


# A UTC time as integer nanoseconds since the epoch: a number up to 2**53-1 or
# its canonical decimal text on the wire, an int in process.
UtcNanoseconds = Annotated[
    int,
    BeforeValidator(nonnegative_int64),
    Field(ge=0, le=MAXIMUM_INT64),
    PlainSerializer(nonnegative_int64_value),
    WithJsonSchema(
        {
            "anyOf": [
                {"type": "integer", "minimum": 0, "maximum": MAXIMUM_SAFE_INTEGER},
                {
                    "type": "string",
                    "pattern": r"^(0|[1-9][0-9]{0,18})$",
                    "maxLength": 19,
                    "format": "nonnegative-int64-decimal",
                    "description": "Canonical decimal int64 in [0, 9223372036854775807].",
                },
            ],
        }
    ),
]


class ProgramModelAuditPolicy(StrictRequest):
    """Exact retained-data policy captured before the model attempt."""

    redact_argument_values: bool
    store_full_prompts: bool
    store_full_responses: bool


class ProgramModelAttemptRequest(StrictRequest):
    """Closed durable audit record emitted by the isolated Program runner.

    Like the diagnostic, the record carries its start's
    ``application_start_id`` inside (checked once at the route, 1.6).
    """

    schema_version: Literal["manyforge.program_model_attempt.v2"]
    # Kept in the record; the route refuses a missing or other value (1.6).
    application_start_id: str | None = None
    # A class 2 request key (run, attempt, phase), 32 hex (1.15.12).
    model_attempt_id: Annotated[str, Field(pattern=r"^[0-9a-f]{32}$")]
    program_run_id: ProgramRunNumber
    node_instance_id: str
    node_attempt_id: NodeAttemptNumber
    external_attempt_index: Annotated[int, Field(ge=1, le=2)]
    assistant_projection_digest: Annotated[str, Field(pattern=SHA256_PATTERN)]
    model_endpoint_alias: str
    external_resource_alias: str
    model_id: str
    prompt_template_id: str
    prompt_template_version: str
    prompt_template_digest: Annotated[str, Field(pattern=SHA256_PATTERN)]
    prompt_digest: Annotated[str, Field(pattern=SHA256_PATTERN)]
    argument_digests: Annotated[
        dict[str, Annotated[str, Field(pattern=SHA256_PATTERN)]],
        Field(max_length=256),
    ]
    attachment_digest: Annotated[
        str | None,
        Field(pattern=SHA256_PATTERN),
    ]
    audit_policy: ProgramModelAuditPolicy
    prompt_text: str | None
    argument_values: dict[str, Any] | None
    outcome: Literal[
        "success",
        "timeout",
        "parse_error",
        "schema_error",
        "confidence_below_threshold",
        "cancelled",
        "transport_error",
        "invalid_response",
    ]
    error_code: str | None
    error_message: str
    response_digest: Annotated[
        str | None,
        Field(pattern=SHA256_PATTERN),
    ]
    validated_output_digest: Annotated[
        str | None,
        Field(pattern=SHA256_PATTERN),
    ]
    model_version: str
    occurred_at_ns: Annotated[
        int,
        Field(ge=0, le=MAXIMUM_INT64),
        WithJsonSchema(
            {
                "anyOf": [
                    {"type": "integer", "minimum": 0, "maximum": MAXIMUM_SAFE_INTEGER},
                    {
                        "type": "string",
                        "pattern": r"^(0|[1-9][0-9]{0,18})$",
                        "maxLength": 19,
                        "format": "nonnegative-int64-decimal",
                        "description": "Canonical decimal int64 in [0, 9223372036854775807].",
                    },
                ],
            }
        ),
    ]
    occurred_at_utc_ns: UtcNanoseconds
    latency_ms: Annotated[
        float,
        Field(ge=0, le=3_600_000, allow_inf_nan=False),
    ]
    usage: dict[str, Any] | None
    response_value: Any | None

    @field_validator("occurred_at_ns", mode="before")
    @classmethod
    def exact_occurrence_time(cls, value: Any) -> int:
        return nonnegative_int64(value)

    @field_serializer("occurred_at_ns")
    def encode_occurrence_time(self, value: int) -> int | str:
        return nonnegative_int64_value(value)

    @field_validator(
        "node_instance_id",
        "model_endpoint_alias",
        "external_resource_alias",
        "model_id",
        "prompt_template_id",
        "prompt_template_version",
    )
    @classmethod
    def validate_model_attempt_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAX_IDENTITY_BYTES,
        )

    @field_validator("error_code")
    @classmethod
    def validate_model_attempt_error_code(cls, value: str | None) -> str | None:
        if value is None:
            return None
        return _bounded_nfc(
            value,
            label="error_code",
            maximum_bytes=MAX_IDENTITY_BYTES,
        )

    @field_validator(
        "prompt_text",
        "error_message",
        "model_version",
    )
    @classmethod
    def validate_model_attempt_text(cls, value: str | None, info) -> str | None:
        if value is None:
            return None
        maximum = {
            "prompt_text": 8 * 1024 * 1024,
        }.get(info.field_name, 4096)
        if unicodedata.normalize("NFC", value) != value:
            raise ValueError(f"{info.field_name} must be NFC text")
        if len(value.encode("utf-8")) > maximum:
            raise ValueError(f"{info.field_name} exceeds its UTF-8 byte bound")
        return value


class SceneRevisionRequest(StrictRequest):
    scene_id: Annotated[str, Field(pattern=SHA256_PATTERN)]
    revision_id: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]
    content_hash: Annotated[str, Field(pattern=SHA256_PATTERN)]

    @field_validator("scene_id")
    @classmethod
    def validate_scene_id(cls, value: str) -> str:
        return _bounded_nfc(
            value,
            label="scene_id",
            maximum_bytes=MAX_IDENTITY_BYTES,
        )


class ProjectionRevisionRequest(StrictRequest):
    retained_bundle_id: Annotated[str, Field(pattern=SHA256_PATTERN)]
    graph_revision: Annotated[str, Field(pattern=SHA256_PATTERN)]
    scene_revision: SceneRevisionRequest

    @field_validator(
        "retained_bundle_id",
        "graph_revision",
    )
    @classmethod
    def validate_projection_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAX_IDENTITY_BYTES,
        )


ManagerApplyPhase = Literal[
    "accepted",
    "fence_acquired",
    "fence_accepted",
    "runtime_converged",
    "scene_staged",
    "scene_activated",
    "composed",
    "published",
    "settled",
]


class ManagerApplyProgress(StrictRequest):
    """Last real progress: the deepest durably reached milestone and its exact
    evidence digest. Never a heartbeat or socket responsiveness."""

    phase: ManagerApplyPhase
    record_digest: Annotated[str, Field(pattern=SHA256_PATTERN)]


MAX_APPLY_FAILURE_CODE_BYTES = 128
MAX_APPLY_FAILURE_PRODUCER_BYTES = 64

ManagerApplyTerminalState = Literal[
    "pending",
    "succeeded",
    "failed",
    "unknown_effect",
]


class ManagerApplyError(StrictRequest):
    """The failure's typed error (LinkError: code, reason, typed details,
    producer, typed cause, outside text and the reference to the Manager's
    record that keeps it whole; OD-516 (3.2), OD-547 (1)). No text: it renders
    from the catalog at presentation."""

    code: str
    # Omittable: absent when the code names no reason.
    reason: str | None = None
    details: dict[str, Any]
    producer: str
    cause: dict[str, Any] | None = None
    external_text: dict[str, Any] | None = None
    # The Manager records a terminal Apply failure whole once and carries its
    # reference (manager_daemon.cpp named_apply_ failure recorder).
    reference: dict[str, Any] | None = None

    @field_validator("code")
    @classmethod
    def validate_code(cls, value: str) -> str:
        return _bounded_nfc(
            value,
            label="code",
            maximum_bytes=MAX_APPLY_FAILURE_CODE_BYTES,
        )

    @field_validator("producer")
    @classmethod
    def validate_producer(cls, value: str) -> str:
        return _bounded_nfc(
            value,
            label="producer",
            maximum_bytes=MAX_APPLY_FAILURE_PRODUCER_BYTES,
        )


class ManagerApplyFailure(StrictRequest):
    """The first meaningful failure retained by one terminal Apply operation
    (manager_command_reply.fbs ApplyFailure; manager_daemon.cpp
    ApplyStatusResponse).

    It is reported once and is never repaired, retried, rolled back or assumed
    to have had no effect. The effect disposition states whether every effect of
    the operation is exactly established; an unknown disposition is never
    presented as if the failed work left nothing behind.
    """

    error: ManagerApplyError
    phase: ManagerApplyPhase
    effect_disposition: Literal["known", "unknown"]
    # Stated by the failure's source, never inferred from the code.
    # "before_effect": the Apply made no configuration, runtime, component or
    # Scene change. An admission claim, a Kernel fence and fail-closed
    # readiness may still exist; whoever releases them checks those directly.
    effect_boundary: Literal["before_effect", "unknown"]

    @model_validator(mode="after")
    def require_known_effects_before_effect(self) -> "ManagerApplyFailure":
        if self.effect_boundary == "before_effect" and self.effect_disposition != "known":
            raise ValueError("a failure before any effect has known effects")
        return self


class ManagerApplyStatusPreparedActivation(StrictRequest):
    """The compact immutable activation identity published by Manager status."""

    captured_input_digest: Annotated[str, Field(pattern=SHA256_PATTERN)]
    deployment_revision: Annotated[str, Field(pattern=SHA256_PATTERN)]
    # Null exactly when the preserved Program is non-executable in the
    # candidate; a succeeded Apply may still report null here.
    program_binding_id: Annotated[str | None, Field(pattern=SHA256_PATTERN)]
    prepared_activation_id: Annotated[str, Field(pattern=SHA256_PATTERN)]


class ManagerApplyStatus(StrictRequest):
    """One bounded lifecycle status for one durable Manager Apply operation.

    Shared by Apply, Revert and activating a loaded Scenario, because all three
    submit the same operation owner. Every member is a durable fact: the
    operation identity (Apply ID/generation plus the caller request owner/id),
    the accepted prepared activation, the deepest durably reached phase
    with its evidence digest, and exactly one terminal outcome: pending while
    the operation remains resumable, otherwise succeeded, failed or
    unknown_effect.
    """

    # The Manager's Apply number (contract 1.16.1).
    apply_id: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]
    scene_initialization: Literal["preserve", "initialize"]
    apply_generation: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]
    request_key: Annotated[str, Field(pattern=REQUEST_KEY_PATTERN)]
    prepared_activation: ManagerApplyStatusPreparedActivation
    phase: ManagerApplyPhase
    last_progress: ManagerApplyProgress
    state: ManagerApplyTerminalState
    failure_acknowledgement: Literal["available", "acknowledged", "unavailable"]
    candidate_projection_revision: ProjectionRevisionRequest | None = None
    failure: ManagerApplyFailure | None = None

    @model_validator(mode="after")
    def require_one_consistent_lifecycle(self) -> "ManagerApplyStatus":
        if self.last_progress.phase != self.phase:
            raise ValueError(
                "last progress must describe the reported operation phase"
            )
        if (self.state == "succeeded") != (
            self.candidate_projection_revision is not None
        ):
            raise ValueError(
                "only a terminal success carries its candidate projection "
                "revision"
            )
        if (self.state in ("failed", "unknown_effect")) != (
            self.failure is not None
        ):
            raise ValueError(
                "a terminal failure, and only a terminal failure, carries its "
                "retained first failure"
            )
        if self.state == "succeeded" and self.phase != "settled":
            raise ValueError("a successful operation must be settled")
        if self.failure is not None:
            if self.failure.phase != self.phase:
                raise ValueError(
                    "the retained failure must describe the reported operation "
                    "phase"
                )
            # A known failure and an unknown effect are distinct dispositions:
            # neither may be presented as the other, and a failure never implies
            # that the failed work left nothing behind.
            required_disposition = (
                "known" if self.state == "failed" else "unknown"
            )
            if self.failure.effect_disposition != required_disposition:
                raise ValueError(
                    "the retained failure disposition must match the terminal "
                    "state"
                )
        if self.failure_acknowledgement != "unavailable" and (
            self.state != "failed"
            or self.failure is None
            or self.failure.effect_boundary != "before_effect"
        ):
            raise ValueError(
                "failure acknowledgement is available or acknowledged only "
                "for a failed operation with a retained before-effect failure"
            )
        return self


class SceneResourcePoseQuery(StrictRequest):
    api_version: Literal["manyforge.scene_resource_pose_query.v1"]
    expected_projection_revision: ProjectionRevisionRequest
    scene_resource_ids: Annotated[
        list[str],
        Field(min_length=1, max_length=MAX_SCENE_POSE_QUERY_RESOURCES),
    ]

    @field_validator("scene_resource_ids")
    @classmethod
    def validate_scene_resource_ids(cls, values: list[str]) -> list[str]:
        normalized = [
            _bounded_nfc(
                value,
                label="scene_resource_id",
                maximum_bytes=MAX_IDENTITY_BYTES,
            )
            for value in values
        ]
        if normalized != sorted(set(normalized)):
            raise ValueError("scene_resource_ids must be strictly sorted and unique")
        return normalized


class Vector3Request(StrictRequest):
    x_m: Annotated[float, Field(allow_inf_nan=False)]
    y_m: Annotated[float, Field(allow_inf_nan=False)]
    z_m: Annotated[float, Field(allow_inf_nan=False)]


class QuaternionRequest(StrictRequest):
    x: Annotated[float, Field(allow_inf_nan=False)]
    y: Annotated[float, Field(allow_inf_nan=False)]
    z: Annotated[float, Field(allow_inf_nan=False)]
    w: Annotated[float, Field(allow_inf_nan=False)]


class Pose3Request(StrictRequest):
    position_m: Vector3Request
    orientation: QuaternionRequest


class BoxShapeRequest(StrictRequest):
    type: Literal["box"]
    box_dimensions_m: Vector3Request

    @model_validator(mode="after")
    def require_positive_dimensions(self) -> "BoxShapeRequest":
        dimensions = self.box_dimensions_m
        if min(dimensions.x_m, dimensions.y_m, dimensions.z_m) <= 0:
            raise ValueError("box dimensions must be positive")
        return self


class SphereShapeRequest(StrictRequest):
    type: Literal["sphere"]
    sphere_radius_m: Annotated[float, Field(gt=0, allow_inf_nan=False)]


class CylinderShapeRequest(StrictRequest):
    type: Literal["cylinder"]
    cylinder_radius_m: Annotated[float, Field(gt=0, allow_inf_nan=False)]
    cylinder_height_m: Annotated[float, Field(gt=0, allow_inf_nan=False)]


class MeshShapeRequest(StrictRequest):
    type: Literal["mesh"]
    mesh_resource_uri: str
    mesh_scale: Vector3Request

    @field_validator("mesh_resource_uri")
    @classmethod
    def validate_mesh_uri(cls, value: str) -> str:
        return _bounded_nfc(
            value,
            label="mesh_resource_uri",
            maximum_bytes=MAX_ACTIVATION_ID_BYTES,
        )

    @model_validator(mode="after")
    def require_positive_scale(self) -> "MeshShapeRequest":
        if min(self.mesh_scale.x_m, self.mesh_scale.y_m, self.mesh_scale.z_m) <= 0:
            raise ValueError("mesh scale must be positive")
        return self


CollisionShapeRequest = Annotated[
    BoxShapeRequest | SphereShapeRequest | CylinderShapeRequest | MeshShapeRequest,
    Field(discriminator="type"),
]


class CellSceneFrameRequest(StrictRequest):
    kind: Literal["cell_frame"]
    cell_id: str

    @field_validator("cell_id")
    @classmethod
    def validate_cell_id(cls, value: str) -> str:
        return _bounded_nfc(
            value,
            label="cell_id",
            maximum_bytes=MAX_IDENTITY_BYTES,
        )


class ComponentSceneFrameRequest(StrictRequest):
    kind: Literal["component_frame"]
    controllable_component_id: str
    model_instance_id: str
    frame_role_id: str

    @field_validator(
        "controllable_component_id",
        "model_instance_id",
        "frame_role_id",
    )
    @classmethod
    def validate_frame_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAX_IDENTITY_BYTES,
        )


class PassiveModelSceneFrameRequest(StrictRequest):
    kind: Literal["passive_model_frame"]
    model_instance_id: str
    frame_role_id: str

    @field_validator(
        "model_instance_id",
        "frame_role_id",
    )
    @classmethod
    def validate_frame_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAX_IDENTITY_BYTES,
        )


SceneFrameRequest = Annotated[
    CellSceneFrameRequest | ComponentSceneFrameRequest | PassiveModelSceneFrameRequest,
    Field(discriminator="kind"),
]


class SceneResourceSceneFrameRequest(StrictRequest):
    kind: Literal["scene_resource"]
    scene_resource_id: str

    @field_validator("scene_resource_id")
    @classmethod
    def validate_scene_resource_id(cls, value: str) -> str:
        return _bounded_nfc(
            value,
            label="scene_resource_id",
            maximum_bytes=MAX_IDENTITY_BYTES,
        )


SceneTransactionFrameRequest = Annotated[
    CellSceneFrameRequest
    | ComponentSceneFrameRequest
    | PassiveModelSceneFrameRequest
    | SceneResourceSceneFrameRequest,
    Field(discriminator="kind"),
]


class CollisionPairRequest(StrictRequest):
    body_a: str
    body_b: str

    @field_validator(
        "body_a",
        "body_b",
    )
    @classmethod
    def validate_body(cls, value: str, info) -> str:
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAX_IDENTITY_BYTES,
        )

    @model_validator(mode="after")
    def require_canonical_pair(self) -> "CollisionPairRequest":
        if self.body_a >= self.body_b:
            raise ValueError("collision pair must use canonical distinct body order")
        return self


class CollisionPolicyRevisionRequest(StrictRequest):
    revision_id: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]
    content_hash: Annotated[str, Field(pattern=SHA256_PATTERN)]


class CollisionPolicyRequest(StrictRequest):
    policy_id: str
    revision: CollisionPolicyRevisionRequest
    static_body_ids: Annotated[list[str], Field(max_length=4096)]
    allowed_touch_link_pairs: Annotated[
        list[CollisionPairRequest], Field(max_length=4096)
    ]
    require_full_diagnostics: bool

    @field_validator("policy_id")
    @classmethod
    def validate_policy_id(cls, value: str) -> str:
        return _bounded_nfc(
            value,
            label="policy_id",
            maximum_bytes=MAX_IDENTITY_BYTES,
        )

    @field_validator("static_body_ids")
    @classmethod
    def validate_static_body_ids(cls, values: list[str]) -> list[str]:
        values = [
            _bounded_nfc(
                value,
                label="static_body_ids",
                maximum_bytes=MAX_IDENTITY_BYTES,
            )
            for value in values
        ]
        if values != sorted(set(values)):
            raise ValueError("static_body_ids must be sorted and unique")
        return values

    @model_validator(mode="after")
    def require_canonical_collections(self) -> "CollisionPolicyRequest":
        keys = [(item.body_a, item.body_b) for item in self.allowed_touch_link_pairs]
        if keys != sorted(set(keys)):
            raise ValueError("allowed_touch_link_pairs must be sorted and unique")
        return self


class AddSceneObjectRequest(StrictRequest):
    kind: Literal["add_object"]
    scene_resource_id: str
    shape: CollisionShapeRequest
    pose: Pose3Request
    frame_ref: SceneTransactionFrameRequest
    # Object mass (kg); absent means 0, so a present mass is positive.
    mass_kg: Annotated[float, Field(gt=0, allow_inf_nan=False)] | None = None

    @field_validator("scene_resource_id")
    @classmethod
    def validate_scene_resource_id(cls, value: str) -> str:
        return _bounded_nfc(
            value,
            label="scene_resource_id",
            maximum_bytes=MAX_IDENTITY_BYTES,
        )


class UpsertSceneObjectRequest(AddSceneObjectRequest):
    kind: Literal["upsert_object"]


class RemoveSceneObjectRequest(StrictRequest):
    kind: Literal["remove_object"]
    scene_resource_id: str

    @field_validator("scene_resource_id")
    @classmethod
    def validate_scene_resource_id(cls, value: str) -> str:
        return _bounded_nfc(
            value,
            label="scene_resource_id",
            maximum_bytes=MAX_IDENTITY_BYTES,
        )


class UpdateSceneObjectPoseRequest(StrictRequest):
    kind: Literal["update_object_pose"]
    scene_resource_id: str
    pose: Pose3Request
    frame_ref: SceneTransactionFrameRequest
    # Provider-backed ingress requires a separately configured trusted
    # provider adapter so provider evidence cannot be forged by an open caller.
    provider_evidence: None = None
    expected_attached: bool | None = None

    @field_validator("scene_resource_id")
    @classmethod
    def validate_scene_resource_id(cls, value: str) -> str:
        return _bounded_nfc(
            value,
            label="scene_resource_id",
            maximum_bytes=MAX_IDENTITY_BYTES,
        )


class CarriedObjectGraspLostBound(StrictRequest):
    """Attach-node bound around the attach-time carried offset."""

    translation_m: Annotated[float, Field(gt=0, allow_inf_nan=False)]
    rotation_rad: Annotated[float, Field(gt=0, allow_inf_nan=False)]


class CarriedObjectGraspLostResponse(StrictRequest):
    """Attach-node loss response (grasp-lost contract section 6).

    Sent only when it differs from the defaults; all four keys are present.
    The scene owner refuses a default-equal member and an alarm without Stop.
    """

    raise_alarm: bool
    stop_motion: bool
    set_key: str | None
    detach: bool


class AttachCarriedObjectRequest(StrictRequest):
    kind: Literal["attach_carried_object"]
    carried_object_attachment_id: str
    scene_resource_id: str
    controllable_component_id: str
    command_target_id: str
    frame_role_id: str
    touch_body_roles: Annotated[list[str], Field(max_length=4096)]
    expected_component_attachment_revisions: Annotated[
        list[Annotated[str, Field(pattern=SHA256_PATTERN)]],
        Field(max_length=4096),
    ]
    grasp_lost_bound: CarriedObjectGraspLostBound | None = None
    on_grasp_lost: CarriedObjectGraspLostResponse | None = None
    # OD-372: the component mounted on the target's robot that owns the
    # carrier frame and touch bodies; absent means the target's own.
    carrier_component_id: str | None = None

    @field_validator(
        "carried_object_attachment_id",
        "scene_resource_id",
        "controllable_component_id",
        "command_target_id",
        "frame_role_id",
        "carrier_component_id",
    )
    @classmethod
    def validate_attachment_identity(cls, value: str | None, info) -> str | None:
        if value is None:
            return None
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAX_IDENTITY_BYTES,
        )

    @field_validator(
        "touch_body_roles",
        "expected_component_attachment_revisions",
    )
    @classmethod
    def validate_sorted_identities(cls, values: list[str], info) -> list[str]:
        normalized = [
            _bounded_nfc(
                value,
                label=info.field_name,
                maximum_bytes=MAX_IDENTITY_BYTES,
            )
            for value in values
        ]
        if normalized != sorted(set(normalized)):
            raise ValueError(f"{info.field_name} must be sorted and unique")
        return normalized


class DetachCarriedObjectRequest(StrictRequest):
    kind: Literal["detach_carried_object"]
    carried_object_attachment_id: str
    expected_carried_object_attachment_revision: Annotated[
        str, Field(pattern=SHA256_PATTERN)
    ]
    pose: Pose3Request
    frame_ref: SceneTransactionFrameRequest

    @field_validator(
        "carried_object_attachment_id",
        "expected_carried_object_attachment_revision",
    )
    @classmethod
    def validate_attachment_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAX_IDENTITY_BYTES,
        )


class DetachCarriedObjectAtCurrentPoseRequest(StrictRequest):
    kind: Literal["detach_carried_object_at_current_pose"]
    carried_object_attachment_id: str
    expected_carried_object_attachment_revision: Annotated[
        str, Field(pattern=SHA256_PATTERN)
    ]
    expected_scene_resource_id: str
    expected_controllable_component_id: str
    expected_command_target_id: str

    @field_validator(
        "carried_object_attachment_id",
        "expected_carried_object_attachment_revision",
        "expected_scene_resource_id",
        "expected_controllable_component_id",
        "expected_command_target_id",
    )
    @classmethod
    def validate_attachment_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAX_IDENTITY_BYTES,
        )


class SetCollisionPolicyRequest(StrictRequest):
    kind: Literal["set_collision_policy"]
    configured_policy: CollisionPolicyRequest
    expected_configured_policy_revision: CollisionPolicyRevisionRequest


SceneOperationRequest = Annotated[
    AddSceneObjectRequest
    | UpsertSceneObjectRequest
    | RemoveSceneObjectRequest
    | UpdateSceneObjectPoseRequest
    | AttachCarriedObjectRequest
    | DetachCarriedObjectRequest
    | DetachCarriedObjectAtCurrentPoseRequest
    | SetCollisionPolicyRequest,
    Field(discriminator="kind"),
]


class ProgramResetAcceptedResetRequest(StrictRequest):
    """The accepted Reset occurrence named by the runner's cycle status."""

    request_key: Annotated[str, Field(pattern=REQUEST_KEY_PATTERN)]
    request_payload_digest: Annotated[str, Field(pattern=SHA256_PATTERN)]
    reload_initial_scene: bool
    reset_robot_position: bool
    reset_claim_generation: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)] | None


class ProgramResetCycleStatusRequest(StrictRequest):
    """The Program runner's current cycle status, carried by a Reset proof so
    the Kernel validates it in memory. The same six facts the runner publishes
    to its liveness probe."""

    cycle_generation: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]
    state: Literal[
        "idle_after_reset",
        "starting",
        "running",
        "terminal_awaiting_reset",
        "intervention_or_recovery",
        "resetting",
        "recovery_required",
    ]
    program_run_id: ProgramRunNumber | None
    cycle_claim_generation: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)] | None
    terminal_or_settlement_reference: Annotated[str, Field(pattern=SHA256_PATTERN)] | None
    accepted_reset: ProgramResetAcceptedResetRequest | None


class ProgramResetSceneAuthorizationRequest(StrictRequest):
    """Internal exact scope for one backend-owned Reset scene mutation."""

    program_run_id: ProgramRunNumber
    cycle_claim_generation: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]
    terminal_or_settlement_reference: Annotated[str, Field(pattern=SHA256_PATTERN)]
    program_cycle_status: ProgramResetCycleStatusRequest


class ProgramResetClaimSceneContextRequest(StrictRequest):
    request_key: Annotated[str, Field(pattern=REQUEST_KEY_PATTERN)]
    request_payload_digest: Annotated[str, Field(pattern=SHA256_PATTERN)]
    reset_claim_generation: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]



class ProgramResetClaimSceneAuthorizationRequest(StrictRequest):
    cycle_generation: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]
    reset_claim: ProgramResetClaimSceneContextRequest
    program_cycle_status: ProgramResetCycleStatusRequest


class ProgramNodeAdmissionEvidenceRequest(StrictRequest):
    """Exact runtime-node attribution; the Kernel checks the sealed owner API."""

    program_run_id: ProgramRunNumber
    parent_program_cycle_claim_generation: Annotated[
        int, Field(ge=1, le=9_007_199_254_740_991)
    ]
    node_instance_id: str
    node_attempt_id: NodeAttemptNumber
    owner_api: Literal[
        "scene.transaction",
        "scene.carried_attachment",
    ]

    @field_validator("node_instance_id")
    @classmethod
    def validate_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value, label=info.field_name, maximum_bytes=MAX_IDENTITY_BYTES
        )


class SceneTransactionRequest(StartIdentityRequest):
    request_context: RequestContext
    expected_projection_revision: ProjectionRevisionRequest
    operation: SceneOperationRequest
    expected_admission_generation: Annotated[
        int | None, Field(ge=1, le=9_007_199_254_740_991)
    ] = None
    program_reset_scene_authorization: (
        ProgramResetSceneAuthorizationRequest | ProgramResetClaimSceneAuthorizationRequest | None
    ) = (
        None
    )
    program_node_evidence: ProgramNodeAdmissionEvidenceRequest | None = None


class ActionSpanRequest(StrictRequest):
    action_source: Literal[
        "program_node", "direct_control", "robot_control", "mcp", "system"
    ]
    action_span_id: str
    program_run_id: ProgramRunNumber | None = None
    node_instance_id: str | None = None
    # Span attempt ids are decimal text on this wire, as the behaviour layer
    # sends them and the execution host reads them (contract 1.15.9, P-21 (a)).
    node_attempt_id: str | None = None
    parent_node_attempt_id: str | None = None

    @field_validator(
        "action_span_id",
        "node_instance_id",
        "node_attempt_id",
        "parent_node_attempt_id",
    )
    @classmethod
    def validate_span_identity(cls, value: str | None, info) -> str | None:
        if value is None:
            return None
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAX_IDENTITY_BYTES,
        )

    @model_validator(mode="after")
    def validate_program_span(self) -> "ActionSpanRequest":
        if self.action_source == "program_node" and (
            self.node_instance_id is None
            or self.node_attempt_id is None
            # The span id is the decimal attempt number (1.15.9).
            or self.action_span_id != self.node_attempt_id
        ):
            raise ValueError(
                "program_node spans require a node instance and an equal "
                "action-span/node-attempt id"
            )
        return self


class MotionTolerancesRequest(StrictRequest):
    joint_position_tol_rad: Annotated[float, Field(ge=0, allow_inf_nan=False)]
    translation_tol_m: Annotated[float, Field(ge=0, allow_inf_nan=False)]
    rotation_tol_rad: Annotated[float, Field(ge=0, allow_inf_nan=False)]


class MotionSpeedProfileRequest(StrictRequest):
    velocity_scale: Annotated[float, Field(gt=0, le=1, allow_inf_nan=False)]
    acceleration_scale: Annotated[float, Field(gt=0, le=1, allow_inf_nan=False)]
    max_tcp_linear_speed_mps: Annotated[
        float | None, Field(gt=0, allow_inf_nan=False)
    ] = None


class MotionTimeoutsRequest(StrictRequest):
    planning_timeout_s: Annotated[float, Field(gt=0, allow_inf_nan=False)]
    execution_timeout_s: Annotated[float, Field(gt=0, allow_inf_nan=False)]


class MotionPlannerRequest(StrictRequest):
    """A motion's planner override; unset members take the Deployment's."""

    search: Literal["rrt", "rrt_connect"] | None = None
    optimize: Literal["first", "rrt_star", "best_of_n"] | None = None
    n: Annotated[int | None, Field(ge=2, le=32)] = None
    collision_check_step_rad: Annotated[
        float | None, Field(gt=0, le=0.2, allow_inf_nan=False)
    ] = None
    max_nodes: Annotated[int | None, Field(ge=100, le=1_000_000)] = None

    # Unset members are omitted, never null (OD-499 (55), C20; shared.fbs PlannerOverride).
    @model_serializer(mode="wrap")
    def serialize_planner(self, handler) -> dict[str, Any]:
        result = handler(self)
        for key in ("search", "optimize", "n", "collision_check_step_rad", "max_nodes"):
            if result.get(key) is None:
                result.pop(key, None)
        return result


class JointDynamicsLimitRequest(StrictRequest):
    max_velocity_rad_s: Annotated[float | None, Field(gt=0, allow_inf_nan=False)] = None
    max_acceleration_rad_s2: Annotated[
        float | None, Field(gt=0, allow_inf_nan=False)
    ] = None
    max_jerk_rad_s3: Annotated[float | None, Field(gt=0, allow_inf_nan=False)] = None


class JointGoalRequest(StrictRequest):
    kind: Literal["joint_goal"]
    joint_names: Annotated[list[str], Field(min_length=1, max_length=4096)]
    positions_rad: Annotated[
        list[Annotated[float, Field(allow_inf_nan=False)]],
        Field(min_length=1, max_length=4096),
    ]

    @field_validator("joint_names")
    @classmethod
    def validate_joint_names(cls, values: list[str]) -> list[str]:
        normalized = [
            _bounded_nfc(
                value,
                label="joint_name",
                maximum_bytes=MAX_IDENTITY_BYTES,
            )
            for value in values
        ]
        if len(normalized) != len(set(normalized)):
            raise ValueError("joint_names must be unique")
        return normalized

    @model_validator(mode="after")
    def validate_joint_coordinates(self) -> "JointGoalRequest":
        if len(self.joint_names) != len(self.positions_rad):
            raise ValueError("joint_names and positions_rad must have equal length")
        return self


_LINEAR_POSE_FIELDS = (
    "max_translation_step_m",
    "max_rotation_step_rad",
    "max_angular_speed_rad_s",
    "max_linear_acceleration_mps2",
    "max_angular_acceleration_rad_s2",
)


class PoseGoalRequest(StrictRequest):
    kind: Literal["pose_goal"]
    goal: Pose3Request
    # Absent: a joint move. linear: the TCP moves on the straight line from
    # the planning start state's TCP pose to the goal (OD-341), with the line
    # settings below (the Cartesian path's) and optional speed_mode.
    motion_type: Literal["linear"] | None = None
    max_translation_step_m: Annotated[float, Field(gt=0, allow_inf_nan=False)] | None = None
    max_rotation_step_rad: Annotated[float, Field(gt=0, allow_inf_nan=False)] | None = None
    max_angular_speed_rad_s: Annotated[float, Field(gt=0, allow_inf_nan=False)] | None = None
    max_linear_acceleration_mps2: Annotated[
        float, Field(gt=0, allow_inf_nan=False)
    ] | None = None
    max_angular_acceleration_rad_s2: Annotated[
        float, Field(gt=0, allow_inf_nan=False)
    ] | None = None
    # Absent means the Deployment's cartesian_timing.
    speed_mode: Literal["constant_speed", "time_optimal"] | None = None

    @model_validator(mode="after")
    def validate_motion_type(self) -> "PoseGoalRequest":
        given = [getattr(self, name) is not None for name in _LINEAR_POSE_FIELDS]
        if self.motion_type is None and (any(given) or self.speed_mode is not None):
            raise ValueError("line settings require motion_type linear")
        if self.motion_type == "linear" and not all(given):
            raise ValueError("a linear pose goal requires every line setting")
        return self

    @model_serializer(mode="wrap")
    def serialize_pose_goal(self, handler) -> dict[str, Any]:
        result = handler(self)
        for name in ("motion_type", *_LINEAR_POSE_FIELDS, "speed_mode"):
            if result.get(name) is None:
                result.pop(name, None)
        return result


class CartesianPathRequest(StrictRequest):
    kind: Literal["cartesian_path"]
    waypoints: Annotated[list[Pose3Request], Field(min_length=1, max_length=4096)]
    max_translation_step_m: Annotated[float, Field(gt=0, allow_inf_nan=False)]
    max_rotation_step_rad: Annotated[float, Field(gt=0, allow_inf_nan=False)]
    # Absent means the Deployment's cartesian_timing.
    speed_mode: Literal["constant_speed", "time_optimal"] | None = None
    max_angular_speed_rad_s: Annotated[float, Field(gt=0, allow_inf_nan=False)]
    max_linear_acceleration_mps2: Annotated[float, Field(gt=0, allow_inf_nan=False)]
    max_angular_acceleration_rad_s2: Annotated[float, Field(gt=0, allow_inf_nan=False)]
    fallback_policy: Literal["fail_closed", "allow_joint_space_fallback"]
    # Corner blend radius (m) per waypoint; 0 keeps an exact corner. The
    # first and last entries are unused by the planner.
    blend_radii_m: Annotated[
        list[Annotated[float, Field(ge=0, allow_inf_nan=False)]],
        Field(min_length=1, max_length=4096),
    ]

    @model_validator(mode="after")
    def validate_blend_radii(self) -> "CartesianPathRequest":
        if len(self.blend_radii_m) != len(self.waypoints):
            raise ValueError("blend_radii_m needs exactly one entry per waypoint")
        return self

    @model_serializer(mode="wrap")
    def serialize_cartesian_path(self, handler) -> dict[str, Any]:
        result = handler(self)
        if self.speed_mode is None:
            result.pop("speed_mode", None)
        return result


MotionSpecRequest = Annotated[
    JointGoalRequest | PoseGoalRequest | CartesianPathRequest,
    Field(discriminator="kind"),
]


class AngularPositionRequest(StrictRequest):
    kind: Literal["angular_rad"]
    value_rad: Annotated[float, Field(allow_inf_nan=False)]


class LinearPositionRequest(StrictRequest):
    kind: Literal["linear_m"]
    value_m: Annotated[float, Field(allow_inf_nan=False)]


CoordinatePositionRequest = Annotated[
    AngularPositionRequest | LinearPositionRequest,
    Field(discriminator="kind"),
]


class GripperCommandObservation(StrictRequest):
    state: Literal["idle", "executing", "completed", "failed"]
    command_id: Annotated[int, Field(ge=0, le=9_007_199_254_740_991)]
    generation: Annotated[int, Field(ge=0, le=9_007_199_254_740_991)]
    revision: Annotated[int, Field(ge=0, le=9_007_199_254_740_991)]
    active_control_configuration_id: str
    active_control_configuration_generation: Annotated[
        int, Field(ge=1, le=9_007_199_254_740_991)
    ]
    source_id: str
    source_revision: Annotated[str, Field(pattern=SHA256_PATTERN)]
    source_epoch: str

    @field_validator(
        "active_control_configuration_id",
        "source_id",
        "source_epoch",
    )
    @classmethod
    def bounded_identity(cls, value: str, info) -> str:
        return _bounded_nfc(value, label=info.field_name, maximum_bytes=256)


class GripperFeedbackObservation(GripperCommandObservation):
    # None for a pneumatic gripper: its finger coordinates are display-only.
    observed_position: CoordinatePositionRequest | None
    grasp_confirmed: bool | None


_MAXIMUM_UINT64 = 18_446_744_073_709_551_615


def _uint64_text(value: Any, *, label: str, minimum: int) -> str:
    """One full-width I/O counter as canonical decimal text."""

    if (
        not isinstance(value, str)
        or not value.isascii()
        or not value.isdigit()
        or str(int(value)) != value
        or not minimum <= int(value) <= _MAXIMUM_UINT64
    ):
        raise ValueError(f"{label} must be canonical uint64 decimal text")
    return value


class IoSignalLiveness(StrictRequest):
    """An input's declared liveness from its canonical descriptor.

    `liveness_unproven` is the warning exactly of a change-only source.
    """

    mode: Literal["in_process", "periodic", "change_only"]
    warning: Literal["liveness_unproven"] | None

    @model_validator(mode="after")
    def warning_matches_mode(self) -> "IoSignalLiveness":
        if (self.warning is not None) != (self.mode == "change_only"):
            raise ValueError("only a change-only input carries liveness_unproven")
        return self


class IoSignalObservation(StrictRequest):
    """The `value` of one `io_signal` target observation (receiver clock).

    Only `fresh` authorizes a read; any other quality keeps the last reported
    value for diagnosis and never means `false`. `liveness` is null for an
    output.
    """

    liveness: IoSignalLiveness | None
    signal_name: str
    value_type: Literal["bool"]
    value: bool | None
    quality: Literal["missing", "fresh", "stale", "invalid", "unavailable"]
    source_id: str | None
    source_epoch: str | None
    source_sequence: str | None
    receipt_age_ns: int | str | None
    continuity_loss_generation: str
    error: dict[str, Any] | None

    @field_validator(
        "signal_name",
        "source_id",
        "source_epoch",
    )
    @classmethod
    def bounded_identity(cls, value: str | None, info) -> str | None:
        # `source_epoch` is the opaque source incarnation.
        if value is None:
            return None
        return _bounded_nfc(value, label=info.field_name, maximum_bytes=256)

    @field_validator("source_sequence")
    @classmethod
    def counter(cls, value: str | None, info) -> str | None:
        if value is None:
            return None
        return _uint64_text(value, label=info.field_name, minimum=1)

    @field_validator("continuity_loss_generation")
    @classmethod
    def loss_generation(cls, value: str) -> str:
        return _uint64_text(value, label="continuity_loss_generation", minimum=0)

    @field_validator("receipt_age_ns")
    @classmethod
    def receipt_age(cls, value: int | str | None) -> int | str | None:
        if value is not None:
            nonnegative_int64(value)
        return value

    @model_validator(mode="after")
    def fresh_is_complete(self) -> "IoSignalObservation":
        if self.quality == "fresh" and (
            self.value is None
            or self.source_epoch is None
            or self.source_sequence is None
            or self.receipt_age_ns is None
        ):
            raise ValueError("a fresh I/O observation carries its value and sample")
        return self


class IoSourceCursor(StrictRequest):
    """The existing source cursor of one published I/O record.

    Counters are canonical decimal text; `record_sequence` never resets on
    source replacement, so a published record has one of at least 1.
    """

    catalog_generation: str
    source_id: str
    record_sequence: str

    @field_validator("source_id")
    @classmethod
    def bounded_identity(cls, value: str, info) -> str:
        return _bounded_nfc(value, label=info.field_name, maximum_bytes=MAX_IDENTITY_BYTES)

    @field_validator("catalog_generation")
    @classmethod
    def generation(cls, value: str) -> str:
        return _uint64_text(value, label="catalog_generation", minimum=1)

    @field_validator("record_sequence")
    @classmethod
    def sequence(cls, value: str) -> str:
        return _uint64_text(value, label="record_sequence", minimum=1)


class MockIoPublicationError(BaseModel):
    """The model accepted the value but ingress failed to publish it: the
    host's typed error (LinkError, execution_host_surface.cpp
    set_mock_io_input); REST adds its catalog-rendered ``message``."""

    model_config = ConfigDict(extra="allow", strict=True, frozen=True)

    code: Annotated[str, Field(min_length=1)]
    reason: str | None
    details: dict[str, Any]
    producer: str
    cause: dict[str, Any] | None = None
    external_text: dict[str, Any] | None = None


class IoSignalReadRequest(StrictRequest):
    """One effect-free GUI read of one bound boolean signal.

    Exactly the `io_signal` kind of `manyforge.target_observation_query.v3`:
    the host resolves it through the current Program Binding and installed
    descriptor before reading.
    """

    schema_version: Literal["manyforge.target_observation_query.v3"]
    program_binding_id: Annotated[str, Field(pattern=SHA256_PATTERN)]
    kind: Literal["io_signal"]
    signal: ProgramSignalReferenceRequest

    def target_query(self) -> TargetObservationQuery:
        return TargetObservationQuery.model_validate(self.model_dump(mode="json"))


class FramePoseReadRequest(StrictRequest):
    """Read one target's current observed frame pose, with an optional base."""

    schema_version: Literal["manyforge.target_observation_query.v3"]
    program_binding_id: Annotated[str, Field(pattern=SHA256_PATTERN)]
    kind: Literal["frame_pose"]
    target: ProgramTargetReferenceRequest
    frame: ProgramFrameReferenceRequest
    relative_to_frame: ProgramFrameReferenceRequest | None = None

    def target_query(self) -> TargetObservationQuery:
        return TargetObservationQuery.model_validate(self.model_dump(mode="json", exclude_none=True))


class MockIoInputRequest(StrictRequest):
    """Set one installed Mock input (simulation, never a hardware command).

    `expected_source_epoch` is the installed `source_epoch` of the read this
    action is based on; it fences a stale click after Apply or restart. The
    requested value is explicit, never an implicit inversion.
    """

    schema_version: Literal["manyforge.mock_io_input_request.v3"]
    program_binding_id: Annotated[str, Field(pattern=SHA256_PATTERN)]
    signal: ProgramSignalReferenceRequest
    expected_source_epoch: str
    value: bool

    @field_validator("expected_source_epoch")
    @classmethod
    def source_epoch(cls, value: str) -> str:
        return _bounded_nfc(value, label="expected_source_epoch", maximum_bytes=256)


class IoWatchMatchedSample(StrictRequest):
    """The matched sample's signal identity is `{controllable_component_id, signal_name}`."""

    controllable_component_id: str
    signal_name: str
    source_id: str
    source_epoch: str
    source_sequence: str
    value: bool
    received_at_ns: int | str

    @field_validator(
        "controllable_component_id",
        "signal_name",
        "source_id",
        "source_epoch",
    )
    @classmethod
    def bounded_identity(cls, value: str, info) -> str:
        return _bounded_nfc(value, label=info.field_name, maximum_bytes=256)

    @field_validator("source_sequence")
    @classmethod
    def counter(cls, value: str, info) -> str:
        return _uint64_text(value, label=info.field_name, minimum=1)

    @field_validator("received_at_ns")
    @classmethod
    def received_at(cls, value: int | str) -> int | str:
        nonnegative_int64(value)
        return value


class IoWatchResult(StrictRequest):
    """One current ReadWatch result; `released` and `matched` are final.

    Core erases a released watch, so `released` carries neither an
    observation nor a matched sample; pending/matched carry the observation.
    """

    state: Literal["pending", "matched", "released"]
    observation: IoSignalObservation | None
    matched_sample: IoWatchMatchedSample | None

    @model_validator(mode="after")
    def matched_carries_sample(self) -> "IoWatchResult":
        if self.state == "released":
            if self.observation is not None or self.matched_sample is not None:
                raise ValueError("a released watch carries no observation or sample")
            return self
        if self.observation is None:
            raise ValueError("a pending or matched watch carries its observation")
        if (self.state == "matched") != (self.matched_sample is not None):
            raise ValueError("a matched watch carries its sample; a pending one none")
        return self


class AngularEffortRequest(StrictRequest):
    kind: Literal["angular_newton_meter"]
    value_nm: Annotated[float, Field(ge=0, allow_inf_nan=False)]


class LinearEffortRequest(StrictRequest):
    kind: Literal["linear_newton"]
    value_n: Annotated[float, Field(ge=0, allow_inf_nan=False)]


CoordinateEffortRequest = Annotated[
    AngularEffortRequest | LinearEffortRequest,
    Field(discriminator="kind"),
]


class GripperPositionCommandValueRequest(StrictRequest):
    kind: Literal["gripper_position"]
    position: CoordinatePositionRequest
    max_effort: CoordinateEffortRequest | None

    @model_validator(mode="after")
    def require_matching_effort_kind(self) -> "GripperPositionCommandValueRequest":
        if self.max_effort is None:
            return self
        angular_position = isinstance(self.position, AngularPositionRequest)
        angular_effort = isinstance(self.max_effort, AngularEffortRequest)
        if angular_position != angular_effort:
            raise ValueError("max_effort must match the gripper position kind")
        return self


class CommandDurationOptionRequest(StrictRequest):
    option_id: str
    value_s: Annotated[float, Field(ge=0, allow_inf_nan=False)]

    @field_validator("option_id")
    @classmethod
    def validate_option_id(cls, value: str) -> str:
        return _bounded_nfc(
            value,
            label="option_id",
            maximum_bytes=MAX_IDENTITY_BYTES,
        )


class CommandFlagOptionRequest(StrictRequest):
    option_id: str
    value_bool: bool

    @field_validator("option_id")
    @classmethod
    def validate_option_id(cls, value: str) -> str:
        return _bounded_nfc(
            value,
            label="option_id",
            maximum_bytes=MAX_IDENTITY_BYTES,
        )


class CapabilityCommandParticipantRequest(StrictRequest):
    kind: Literal["capability_command"]
    command_schema_id: str
    command_schema_revision: str
    command_value: GripperPositionCommandValueRequest
    # The caller's positive deadline.
    completion_timeout_s: Annotated[float, Field(gt=0, allow_inf_nan=False)]
    caller_options: Annotated[
        list[CommandDurationOptionRequest | CommandFlagOptionRequest],
        Field(max_length=64),
    ]

    @field_validator(
        "command_schema_id",
        "command_schema_revision",
    )
    @classmethod
    def validate_command_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAX_IDENTITY_BYTES,
        )

    @model_validator(mode="after")
    def require_unique_options(self) -> "CapabilityCommandParticipantRequest":
        option_ids = [option.option_id for option in self.caller_options]
        if len(option_ids) != len(set(option_ids)):
            raise ValueError("caller_options must have unique option_id values")
        return self


class VerticalAlignmentRequest(StrictRequest):
    axis: Literal["x", "y"]
    mode: Literal["slope_matched", "straight_down"]
    roll_deg: float = Field(default=0.0, allow_inf_nan=False)

    @model_serializer(mode="wrap")
    def serialize_alignment(self, handler) -> dict[str, Any]:
        result = handler(self)
        if "roll_deg" not in self.model_fields_set:
            result.pop("roll_deg", None)
        return result


class MotionBasisRequest(StrictRequest):
    vertical_alignment: VerticalAlignmentRequest | None = None

    @field_validator("vertical_alignment", mode="before")
    @classmethod
    def require_alignment_object(cls, value: Any) -> Any:
        if value is None:
            raise ValueError("omit vertical_alignment to use the original basis")
        return value

    @model_serializer(mode="wrap")
    def serialize_basis(self, handler) -> dict[str, Any]:
        result = handler(self)
        if self.vertical_alignment is None:
            result.pop("vertical_alignment", None)
        return result


class ComponentFrameReferenceRequest(StrictRequest):
    type: Literal["component_frame"]
    frame: ProgramFrameReferenceRequest


class CellFrameReferenceRequest(StrictRequest):
    type: Literal["cell_frame"]


class ComponentBodyReferenceRequest(MotionBasisRequest):
    type: Literal["component_body"]
    body: ProgramCollisionBodyReferenceRequest


class SceneResourceReferenceRequest(StrictRequest):
    type: Literal["scene_resource"]
    scene_resource_id: str

    @field_validator("scene_resource_id")
    @classmethod
    def validate_scene_resource_id(cls, value: str) -> str:
        return _bounded_nfc(
            value,
            label="scene_resource_id",
            maximum_bytes=MAX_IDENTITY_BYTES,
        )


class RuntimeObjectReferenceRequest(MotionBasisRequest):
    type: Literal["runtime_object"]
    runtime_object_id: str

    @field_validator("runtime_object_id")
    @classmethod
    def validate_runtime_object_id(cls, value: str) -> str:
        return _bounded_nfc(
            value,
            label="runtime_object_id",
            maximum_bytes=MAX_IDENTITY_BYTES,
        )


class InlinePoseReferenceRequest(MotionBasisRequest):
    type: Literal["pose"]
    pose: Pose3Request


class MotionCellFrameReferenceRequest(CellFrameReferenceRequest, MotionBasisRequest):
    pass


class MotionComponentFrameReferenceRequest(ComponentFrameReferenceRequest, MotionBasisRequest):
    pass


class MotionSceneResourceReferenceRequest(SceneResourceReferenceRequest, MotionBasisRequest):
    pass


MotionReferenceRequest = Annotated[
    MotionCellFrameReferenceRequest
    | MotionComponentFrameReferenceRequest
    | ComponentBodyReferenceRequest
    | MotionSceneResourceReferenceRequest
    | RuntimeObjectReferenceRequest
    | InlinePoseReferenceRequest,
    Field(discriminator="type"),
]

# A named frame an absolute goal or a frame transform is expressed in.
FrameReferenceRequest = Annotated[
    CellFrameReferenceRequest | ComponentFrameReferenceRequest | SceneResourceReferenceRequest,
    Field(discriminator="type"),
]


class RuntimeObjectReferenceBindingRequest(StrictRequest):
    runtime_object_id: str
    scene_resource_id: str

    @field_validator(
        "runtime_object_id",
        "scene_resource_id",
    )
    @classmethod
    def validate_runtime_object_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAX_IDENTITY_BYTES,
        )


class TcpEntryRequest(StrictRequest):
    """One owner-qualified TCP in the retained Deployment."""
    target: ProgramTargetReferenceRequest
    frame: ProgramFrameReferenceRequest


class ResolvedPreviewTcp(StrictRequest):
    entry: TcpEntryRequest
    source: Literal["active_tcp", "explicit_entry", "joint_flange_fallback"]
    registration_generation: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]
    sequence: Annotated[int, Field(ge=0, le=9_007_199_254_740_991)]


class CurrentTcpSelectorRequest(StrictRequest):
    kind: Literal["current"]


class DefaultTcpOfTargetSelectorRequest(StrictRequest):
    kind: Literal["default_of_target"]
    target: ProgramTargetReferenceRequest


class TcpEntrySelectorRequest(StrictRequest):
    kind: Literal["entry"]
    target: ProgramTargetReferenceRequest
    frame: ProgramFrameReferenceRequest


TcpSelectorRequest = Annotated[
    CurrentTcpSelectorRequest | DefaultTcpOfTargetSelectorRequest | TcpEntrySelectorRequest,
    Field(discriminator="kind"),
]


class SetTcpParticipantRequest(StrictRequest):
    kind: Literal["set_tcp"]
    tcp: TcpSelectorRequest


class CollisionRuleComponentSelectionRequest(StrictRequest):
    kind: Literal["component"]
    component_id: str

    @field_validator("component_id")
    @classmethod
    def validate_identity(cls, value: str, info) -> str:
        return _bounded_nfc(value, label=info.field_name, maximum_bytes=MAX_IDENTITY_BYTES)


class CollisionRuleCollisionBodySelectionRequest(StrictRequest):
    kind: Literal["collision_body"]
    component_id: str
    collision_body_id: str

    @field_validator("component_id", "collision_body_id")
    @classmethod
    def validate_identity(cls, value: str, info) -> str:
        return _bounded_nfc(value, label=info.field_name, maximum_bytes=MAX_IDENTITY_BYTES)


class CollisionRuleLinkSelectionRequest(StrictRequest):
    kind: Literal["link"]
    component_id: str
    link: str

    @field_validator("component_id", "link")
    @classmethod
    def validate_identity(cls, value: str, info) -> str:
        return _bounded_nfc(value, label=info.field_name, maximum_bytes=MAX_IDENTITY_BYTES)


class CollisionRuleAttachedObjectSelectionRequest(StrictRequest):
    """The Scene objects a component carries; with `collision_body_role_id`
    only those carried by that collision body."""

    kind: Literal["attached_object"]
    component_id: str
    collision_body_role_id: str | None = None

    @field_validator("component_id", "collision_body_role_id")
    @classmethod
    def validate_identity(cls, value: str | None, info) -> str | None:
        if value is None:
            return None
        return _bounded_nfc(value, label=info.field_name, maximum_bytes=MAX_IDENTITY_BYTES)

    @model_serializer(mode="wrap")
    def serialize_selection(self, handler) -> dict[str, Any]:
        result = handler(self)
        if result.get("collision_body_role_id") is None:
            result.pop("collision_body_role_id", None)
        return result


class CollisionRuleSceneObjectsSelectionRequest(StrictRequest):
    kind: Literal["scene_objects"]


class CollisionRuleSceneObjectSelectionRequest(StrictRequest):
    """One Scene object; a blackboard key is resolved before the motion is sent."""

    kind: Literal["scene_object"]
    scene_resource_id: str

    @field_validator("scene_resource_id")
    @classmethod
    def validate_identity(cls, value: str, info) -> str:
        return _bounded_nfc(value, label=info.field_name, maximum_bytes=MAX_IDENTITY_BYTES)


class CollisionRuleActiveTcpContactBodiesSelectionRequest(StrictRequest):
    kind: Literal["active_tcp_contact_bodies"]


CollisionRuleSelectionRequest = Annotated[
    CollisionRuleComponentSelectionRequest
    | CollisionRuleCollisionBodySelectionRequest
    | CollisionRuleLinkSelectionRequest
    | CollisionRuleAttachedObjectSelectionRequest
    | CollisionRuleSceneObjectsSelectionRequest
    | CollisionRuleSceneObjectSelectionRequest
    | CollisionRuleActiveTcpContactBodiesSelectionRequest,
    Field(discriminator="kind"),
]


class CollisionSpringGroupRequest(StrictRequest):
    """The spring slider a contact rule switches on: the rule's pairs
    are one spring, compressed along `axis` (slider link frame)."""

    component_id: str
    element_id: str
    axis: Annotated[list[Annotated[float, Field(allow_inf_nan=False)]],
                    Field(min_length=3, max_length=3)]

    @field_validator("component_id", "element_id")
    @classmethod
    def validate_identity(cls, value: str, info) -> str:
        return _bounded_nfc(value, label=info.field_name, maximum_bytes=MAX_IDENTITY_BYTES)


class CollisionRuleContactRequest(StrictRequest):
    """The pair may touch. Without a depth limit the depth is not checked.
    Without `end_from_fraction` the pair may touch from 0.8 of the move on;
    0 means during the whole move, from its first sample."""

    max_penetration_m: Annotated[
        float | None, Field(ge=0, allow_inf_nan=False)
    ] = None
    end_from_fraction: Annotated[
        float | None, Field(ge=0, le=1, allow_inf_nan=False)
    ] = None
    # A spring (OD-356): the deepest penetration increase between two
    # samples; needs max_penetration_m (the stroke).
    max_compression_step_m: Annotated[
        float | None, Field(gt=0, allow_inf_nan=False)
    ] = None
    # Set when the rule switches a spring slider on: its pairs are one spring.
    spring_group: CollisionSpringGroupRequest | None = None

    @model_validator(mode="after")
    def spring_needs_stroke(self) -> "CollisionRuleContactRequest":
        if self.max_compression_step_m is not None and self.max_penetration_m is None:
            raise ValueError("max_compression_step_m needs max_penetration_m")
        return self

    @model_serializer(mode="wrap")
    def serialize_contact(self, handler) -> dict[str, Any]:
        result = handler(self)
        for key in ("max_penetration_m", "end_from_fraction", "max_compression_step_m",
                    "spring_group"):
            if result.get(key) is None:
                result.pop(key, None)
        return result


class CollisionRuleReleaseRequest(StrictRequest):
    """A pair in contact at the start of the move must separate. Every key is
    sent with the motion."""

    release_evidence_mode: Literal["signed_penetration", "binary_contact"]
    enforce_max_start_penetration: bool
    max_start_penetration_m: Annotated[float, Field(ge=0, allow_inf_nan=False)]
    release_tolerance_m: Annotated[float, Field(ge=0, allow_inf_nan=False)]
    min_release_progress_m: Annotated[float, Field(ge=0, allow_inf_nan=False)]
    require_separation_by_end: bool
    require_strictly_decreasing_penetration: bool
    allow_recontact: bool

    @model_validator(mode="after")
    def validate_evidence_scoped_fields(self) -> "CollisionRuleReleaseRequest":
        if self.release_evidence_mode == "binary_contact" and (
            self.enforce_max_start_penetration
            or self.max_start_penetration_m != 0.0
            or self.release_tolerance_m != 0.0
            or self.min_release_progress_m != 0.0
            or self.require_strictly_decreasing_penetration
        ):
            raise ValueError(
                "signed-distance metric fields must be neutral for "
                "binary_contact"
            )
        return self


MAX_COLLISION_RULES = 64
MAX_COLLISION_RULE_SELECTIONS = 16
MAX_COLLISION_RULE_ID_BYTES = 128


class CollisionRuleRequest(StrictRequest):
    """One collision rule of a motion: every pair of one member of `a` and one
    member of `b` gets the value. The row without `a` and `b` carries a
    clearance for the pairs of the Deployment's first rule."""

    rule_id: str
    a: Annotated[
        list[CollisionRuleSelectionRequest] | None,
        Field(min_length=1, max_length=MAX_COLLISION_RULE_SELECTIONS),
    ] = None
    b: Annotated[
        list[CollisionRuleSelectionRequest] | None,
        Field(min_length=1, max_length=MAX_COLLISION_RULE_SELECTIONS),
    ] = None
    clearance_m: Annotated[
        float | None, Field(ge=0, le=0.05, allow_inf_nan=False)
    ] = None
    contact: CollisionRuleContactRequest | None = None
    release: CollisionRuleReleaseRequest | None = None

    @field_validator("rule_id")
    @classmethod
    def validate_rule_id(cls, value: str) -> str:
        return _bounded_nfc(
            value, label="rule_id", maximum_bytes=MAX_COLLISION_RULE_ID_BYTES
        )

    @model_validator(mode="after")
    def validate_row(self) -> "CollisionRuleRequest":
        if (self.a is None) != (self.b is None):
            raise ValueError("a collision rule gives both a and b or neither")
        values = [
            value
            for value in (self.clearance_m, self.contact, self.release)
            if value is not None
        ]
        if len(values) != 1:
            raise ValueError(
                "a collision rule has exactly one of clearance_m, contact, release"
            )
        if self.a is None and self.clearance_m is None:
            raise ValueError(
                "the collision rule without selections carries a clearance only"
            )
        return self

    @model_serializer(mode="wrap")
    def serialize_rule(self, handler) -> dict[str, Any]:
        result = handler(self)
        for key in ("a", "b", "clearance_m", "contact", "release"):
            if result.get(key) is None:
                result.pop(key, None)
        return result


class MotionParticipantRequest(StrictRequest):
    kind: Literal["motion"]
    move_id: str
    base_frame: ProgramFrameReferenceRequest
    tcp_endpoint: TcpSelectorRequest
    tolerances: MotionTolerancesRequest
    speed_profile: MotionSpeedProfileRequest
    timeouts: MotionTimeoutsRequest
    cache_mode: Literal["default", "disable"]
    target_mode: Literal["absolute", "relative"]
    target_reference: MotionReferenceRequest | None = None
    offset_reference: MotionReferenceRequest | None = None
    motion: MotionSpecRequest
    # Collision rules of this move. The row without selections replaces the
    # clearance of the Deployment's first rule for the move.
    collision_rules: Annotated[
        list[CollisionRuleRequest], Field(max_length=MAX_COLLISION_RULES)
    ]
    per_joint_dynamics_limits: dict[str, JointDynamicsLimitRequest]
    motion_interrupt_scopes: Annotated[list[None], Field(max_length=0)]
    runtime_object_bindings: list[RuntimeObjectReferenceBindingRequest] = Field(
        default_factory=list, max_length=4096
    )
    # Frame of an absolute pose/Cartesian goal; absent means the base frame.
    goal_frame_reference: FrameReferenceRequest | None = None
    # Planner override for this move; absent means the Deployment planner.
    planner: MotionPlannerRequest | None = None

    @model_serializer(mode="wrap")
    def serialize_motion(self, handler) -> dict[str, Any]:
        result = handler(self)
        # Omittable members are omitted when absent, never null (OD-499 (55), C20).
        if self.goal_frame_reference is None:
            result.pop("goal_frame_reference", None)
        if self.planner is None:
            result.pop("planner", None)
        return result

    @field_validator("move_id")
    @classmethod
    def validate_motion_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAX_IDENTITY_BYTES,
        )

    @field_validator("per_joint_dynamics_limits")
    @classmethod
    def validate_dynamics_keys(
        cls, values: dict[str, JointDynamicsLimitRequest]
    ) -> dict[str, JointDynamicsLimitRequest]:
        if len(values) > 4096:
            raise ValueError("per_joint_dynamics_limits exceeds 4096 entries")
        for key in values:
            _bounded_nfc(
                key,
                label="per_joint_dynamics_limits key",
                maximum_bytes=MAX_IDENTITY_BYTES,
            )
        return values

    @model_validator(mode="after")
    def validate_motion_scoped_fields(self) -> "MotionParticipantRequest":
        runtime_objects = [
            value.runtime_object_id for value in self.runtime_object_bindings
        ]
        if len(runtime_objects) != len(set(runtime_objects)):
            raise ValueError(
                "runtime_object_bindings must have unique runtime_object_id values"
            )
        referenced_runtime_objects = {
            reference.runtime_object_id
            for reference in (self.target_reference, self.offset_reference)
            if isinstance(reference, RuntimeObjectReferenceRequest)
        }
        bound_runtime_objects = set(runtime_objects)
        # A pick's descend leg also binds the selected object for its planner,
        # without a motion reference to it (PickSequencePlanningRequest).
        if not referenced_runtime_objects.issubset(bound_runtime_objects):
            raise ValueError(
                "runtime_object_bindings must cover motion references"
            )
        rule_ids = [rule.rule_id for rule in self.collision_rules]
        if len(rule_ids) != len(set(rule_ids)):
            raise ValueError("collision_rules must have unique rule_id values")
        if sum(1 for rule in self.collision_rules if rule.a is None) > 1:
            raise ValueError(
                "collision_rules has at most one row without selections"
            )
        is_joint = isinstance(self.motion, JointGoalRequest)
        if is_joint and (
            self.target_reference is not None or self.offset_reference is not None
        ):
            raise ValueError("joint_goal cannot carry spatial references")
        if self.target_mode == "absolute" and (
            self.target_reference is not None or self.offset_reference is not None
        ):
            raise ValueError("absolute motion cannot carry references")
        if self.target_mode == "relative" and not is_joint:
            if self.target_reference is None:
                raise ValueError(
                    "relative pose and Cartesian motion require target_reference"
                )
        if self.goal_frame_reference is not None and (
            self.target_mode != "absolute" or is_joint
        ):
            raise ValueError(
                "goal_frame_reference requires an absolute pose or Cartesian goal"
            )
        return self


class OperationParticipantRequest(StrictRequest):
    target: ProgramTargetReferenceRequest
    required_capability_id: str
    action_span: ActionSpanRequest | None
    payload: Annotated[
        MotionParticipantRequest | CapabilityCommandParticipantRequest | SetTcpParticipantRequest,
        Field(discriminator="kind"),
    ]

    @field_validator("required_capability_id")
    @classmethod
    def validate_participant_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAX_IDENTITY_BYTES,
        )


class ManualProgramHandoverContext(StrictRequest):
    """Kernel-held Program coordinates, not a client-issued permission."""

    program_run_id: ProgramRunNumber
    claim_generation: Annotated[int, Field(ge=1, le=MAXIMUM_SAFE_INTEGER)]
    hold_revision: Annotated[int, Field(ge=0, le=MAXIMUM_SAFE_INTEGER)]


class ManualControlAvailability(StrictRequest):
    """Current target eligibility; execution still performs atomic admission."""

    available: bool
    unavailable_reason: str | None
    cleanup_required: bool

    @model_validator(mode="after")
    def exact_reason(self) -> "ManualControlAvailability":
        if self.available == (self.unavailable_reason is not None):
            raise ValueError("manual availability must have an exact disabled reason")
        if self.unavailable_reason is not None:
            _bounded_nfc(
                self.unavailable_reason, label="unavailable_reason", maximum_bytes=1024
            )
        if self.cleanup_required and not self.available:
            raise ValueError(
                "unavailable manual target cannot request ordinary cleanup"
            )
        return self


class ManualProgramHandover(StrictRequest):
    """Read-only cleanup input derived from the exact Kernel capture."""

    context: ManualProgramHandoverContext
    producer_node_indices: Annotated[
        list[Annotated[int, Field(ge=0, lt=100_000)]], Field(max_length=100_000)
    ]

    @field_validator("producer_node_indices")
    @classmethod
    def canonical_indices(cls, values: list[int]) -> list[int]:
        if any(left >= right for left, right in zip(values, values[1:])):
            raise ValueError("manual producer indices must be sorted and unique")
        return values


class OperationIntentRequest(StartIdentityRequest):
    request_context: RequestContext
    program_revision: str
    program_binding_id: str
    # Present for Program work; None for manual work, including a manual
    # handover (its parent run is in ``manual_handover``).
    program_run_id: ProgramRunNumber | None = None
    expected_graph_revision: str
    expected_retained_bundle_id: str
    expected_scene_revision: SceneRevisionRequest | None
    # Exactly one participant.
    participants: Annotated[
        list[OperationParticipantRequest],
        Field(min_length=1, max_length=1),
    ]
    manual_handover: ManualProgramHandoverContext | None = None

    @model_serializer(mode="wrap")
    def serialize_operation(self, handler) -> dict[str, Any]:
        result = handler(self)
        if self.manual_handover is None:
            result.pop("manual_handover", None)
        return result

    @field_validator(
        "program_revision",
        "program_binding_id",
        "expected_graph_revision",
        "expected_retained_bundle_id",
    )
    @classmethod
    def validate_operation_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAX_IDENTITY_BYTES,
        )

    @model_validator(mode="after")
    def validate_operation_scope(self) -> "OperationIntentRequest":
        if self.manual_handover is not None and (
            self.program_run_id is not None
            or any(
                getattr(row, "execution_scope", None) is not None
                for row in self.participants
            )
        ):
            raise ValueError("manual handover requires non-node work without a Run")
        for participant in self.participants:
            span = participant.action_span
            if (
                span is not None
                and span.program_run_id is not None
                and span.program_run_id != self.program_run_id
            ):
                raise ValueError("action span program_run_id must match the operation")
        return self


class ProgramManualHandoverRequest(CallerAttributionRequest):
    """Retire Kernel-selected held tasks, without releasing their holds."""

    program_run_id: ProgramRunNumber
    reason: str | None = None
    expected_run_revision: Annotated[int, Field(ge=1, le=MAXIMUM_SAFE_INTEGER)]
    operation: OperationIntentRequest

    @field_validator("reason")
    @classmethod
    def validate_handover_reason(cls, value: str | None) -> str | None:
        return _program_run_reason(value)

    @model_validator(mode="after")
    def exact_parent(self) -> "ProgramManualHandoverRequest":
        context = self.operation.manual_handover
        if context is None or context.program_run_id != self.program_run_id:
            raise ValueError(
                "manual cleanup must name the operation's exact held Program"
            )
        return self


MAX_PROPOSED_NODE_INPUTS = 64


class ProposedNodeInputRequest(StrictRequest):
    """One proposed value at one parameter value path of the named node."""

    path: Annotated[str, Field(min_length=1, max_length=512)]
    value: Any


class ProgramNodeCorrectionPreviewRequest(StrictRequest):
    """Effect-free native preview of one held motion node with proposed inputs.

    The Program runner resolves the node's inputs exactly as a fresh attempt
    would and replaces the proposed paths. Binding, robot, capability and
    lifecycle come from the captured run; this request cannot select them.
    """

    schema_version: Literal["manyforge.program_node_correction_preview_request.v2"]
    request_key: str | None = None
    # Checked once at the Headless edge and never serialized downstream.
    application_start_id: str | None = Field(default=None, exclude=True)
    program_run_id: ProgramRunNumber
    program_revision: Annotated[str, Field(pattern=SHA256_PATTERN)]
    program_binding_id: Annotated[str, Field(pattern=SHA256_PATTERN)]
    node_instance_id: str
    node_attempt_id: NodeAttemptNumber
    proposed_inputs: Annotated[
        list[ProposedNodeInputRequest], Field(max_length=MAX_PROPOSED_NODE_INPUTS)
    ] = Field(default_factory=list)

    @field_validator("node_instance_id")
    @classmethod
    def validate_preview_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value, label=info.field_name, maximum_bytes=MAX_IDENTITY_BYTES
        )

    @model_validator(mode="after")
    def unique_paths(self) -> "ProgramNodeCorrectionPreviewRequest":
        paths = [proposal.path for proposal in self.proposed_inputs]
        if len(paths) != len(set(paths)):
            raise ValueError("proposed input paths must be unique")
        return self


class PickOffsetEnvelopeRequest(StrictRequest):
    position_min_m: Annotated[
        list[Annotated[float, Field(allow_inf_nan=False)]],
        Field(min_length=3, max_length=3),
    ]
    position_max_m: Annotated[
        list[Annotated[float, Field(allow_inf_nan=False)]],
        Field(min_length=3, max_length=3),
    ]
    orientation_rpy_min_deg: Annotated[
        list[Annotated[float, Field(allow_inf_nan=False)]],
        Field(min_length=3, max_length=3),
    ]
    orientation_rpy_max_deg: Annotated[
        list[Annotated[float, Field(allow_inf_nan=False)]],
        Field(min_length=3, max_length=3),
    ]

    @model_validator(mode="after")
    def validate_ordered_envelope(self) -> "PickOffsetEnvelopeRequest":
        if any(
            minimum > maximum
            for minimum, maximum in zip(
                self.position_min_m, self.position_max_m, strict=True
            )
        ) or any(
            minimum > maximum
            for minimum, maximum in zip(
                self.orientation_rpy_min_deg,
                self.orientation_rpy_max_deg,
                strict=True,
            )
        ):
            raise ValueError("pick envelope minima cannot exceed maxima")
        return self


PickComponentFrameReferenceRequest = MotionComponentFrameReferenceRequest
PickComponentBodyReferenceRequest = ComponentBodyReferenceRequest
PickSceneResourceReferenceRequest = MotionSceneResourceReferenceRequest
PickRuntimeObjectReferenceRequest = RuntimeObjectReferenceRequest
PickInlinePoseReferenceRequest = InlinePoseReferenceRequest
# Pick and approach offsets accept every motion-reference form, including the
# cell frame and another robot's frame; the native owner verifies a robot
# qualifier against the Program Binding exactly like a motion reference.
PickOffsetReferenceRequest = MotionReferenceRequest


class VerticalPlaneRequest(StrictRequest):
    include_straight_down: bool
    max_roll_deg: Annotated[float, Field(ge=0, le=180, allow_inf_nan=False)]
    roll_step_deg: Annotated[float, Field(gt=0, allow_inf_nan=False)]


class PickCandidateSynthesisRequest(StrictRequest):
    pick_offset_envelope: PickOffsetEnvelopeRequest = Field(
        default_factory=lambda: PickOffsetEnvelopeRequest(
            position_min_m=[0.0, 0.0, 0.0],
            position_max_m=[0.0, 0.0, 0.0],
            orientation_rpy_min_deg=[0.0, 0.0, 0.0],
            orientation_rpy_max_deg=[0.0, 0.0, 0.0],
        )
    )
    approach_offset_envelope: PickOffsetEnvelopeRequest = Field(
        default_factory=lambda: PickOffsetEnvelopeRequest(
            position_min_m=[0.0, 0.0, 0.05],
            position_max_m=[0.0, 0.0, 0.1],
            orientation_rpy_min_deg=[0.0, 0.0, 0.0],
            orientation_rpy_max_deg=[0.0, 0.0, 0.0],
        )
    )
    pick_offset_reference: PickOffsetReferenceRequest | None = None
    approach_offset_reference: PickOffsetReferenceRequest | None = None
    base_tool_orientation_rpy_deg: Annotated[
        list[Annotated[float, Field(allow_inf_nan=False)]],
        Field(min_length=3, max_length=3),
    ] = Field(default_factory=lambda: [180.0, 0.0, 0.0])
    translation_step_m: Annotated[float, Field(gt=0, allow_inf_nan=False)] = 0.01
    rotation_step_deg: Annotated[float, Field(gt=0, allow_inf_nan=False)] = 15.0
    force_vertical_pick: bool = False
    vertical_plane: VerticalPlaneRequest | None = None
    min_tcp_z_m: Annotated[float | None, Field(ge=0, allow_inf_nan=False)] = None
    maximum_candidate_count: Annotated[int, Field(ge=1, le=4096)] = 4096
    search_strategy: Literal["first_feasible", "best_cost"] = "first_feasible"


def _validate_pick_place_operations(
    approach: OperationIntentRequest,
    descend: OperationIntentRequest,
    tool: OperationIntentRequest,
    retreat: OperationIntentRequest,
) -> None:
    operations = (approach, descend, tool, retreat)
    request_keys = [operation.request_context.request_key for operation in operations]
    if len(request_keys) != len(set(request_keys)):
        raise ValueError("pick/place phase request_key values must be distinct")
    contexts = {
        (
            operation.program_revision,
            operation.program_binding_id,
            operation.program_run_id,
            operation.expected_graph_revision,
            operation.expected_retained_bundle_id,
            operation.expected_scene_revision,
        )
        for operation in operations
    }
    if len(contexts) != 1:
        raise ValueError("pick/place phases must share one Program and owner context")
    if not isinstance(approach.participants[0].payload, MotionParticipantRequest):
        raise ValueError("pick/place approach must be a motion operation")
    if not isinstance(descend.participants[0].payload, MotionParticipantRequest):
        raise ValueError("pick/place descend must be a motion operation")
    if not isinstance(tool.participants[0].payload, CapabilityCommandParticipantRequest):
        raise ValueError("pick/place tool phase must be a gripper capability command")
    if not isinstance(retreat.participants[0].payload, MotionParticipantRequest):
        raise ValueError("pick/place retreat must be a motion operation")
    motion_participants = (
        approach.participants[0],
        descend.participants[0],
        retreat.participants[0],
    )
    motion_targets = {
        (
            participant.target.component_id,
            participant.target.command_target_id,
            participant.required_capability_id,
            participant.payload.base_frame.model_dump_json(),
            participant.payload.tcp_endpoint.model_dump_json(),
        )
        for participant in motion_participants
        if isinstance(participant.payload, MotionParticipantRequest)
    }
    if len(motion_targets) != 1:
        raise ValueError("pick/place motion phases must share one target and frame set")


class PickSequencePlanningRequest(StrictRequest):
    sequence_id: str
    selected_object_id: str
    # Blackboard key of the selected object; present only when a synthesis
    # offset reference names the object by that key.
    selected_runtime_object_id: str | None = None
    carrier_frame: ProgramFrameReferenceRequest
    synthesis: PickCandidateSynthesisRequest = Field(
        default_factory=PickCandidateSynthesisRequest
    )
    approach_operation: OperationIntentRequest
    descend_operation: OperationIntentRequest
    tool_operation: OperationIntentRequest
    retreat_operation: OperationIntentRequest

    @field_validator("sequence_id")
    @classmethod
    def validate_sequence_id(cls, value: str) -> str:
        return _bounded_nfc(value, label="sequence_id", maximum_bytes=96)

    @field_validator(
        "selected_object_id",
        "selected_runtime_object_id",
    )
    @classmethod
    def validate_pick_identity(cls, value: str | None, info) -> str | None:
        if value is None:
            return None
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAX_IDENTITY_BYTES,
        )

    @model_serializer(mode="wrap")
    def serialize_pick(self, handler) -> dict[str, Any]:
        result = handler(self)
        if self.selected_runtime_object_id is None:
            result.pop("selected_runtime_object_id", None)
        return result

    @model_validator(mode="after")
    def validate_pick_phases(self) -> "PickSequencePlanningRequest":
        _validate_pick_place_operations(
            self.approach_operation,
            self.descend_operation,
            self.tool_operation,
            self.retreat_operation,
        )
        approach = self.approach_operation.participants[0].payload
        descend = self.descend_operation.participants[0].payload
        retreat = self.retreat_operation.participants[0].payload
        if not all(
            isinstance(value, MotionParticipantRequest)
            for value in (approach, descend, retreat)
        ):
            return self
        if approach.runtime_object_bindings:
            raise ValueError("pick approach cannot carry runtime-object bindings")
        expected = (
            []
            if self.selected_runtime_object_id is None
            else [(self.selected_runtime_object_id, self.selected_object_id)]
        )
        if [
            (binding.runtime_object_id, binding.scene_resource_id)
            for binding in descend.runtime_object_bindings
        ] != expected:
            raise ValueError(
                "pick descend binds exactly the selected object when the "
                "request names its runtime object, and nothing otherwise"
            )
        if retreat.runtime_object_bindings:
            raise ValueError("pick retreat cannot carry runtime-object bindings")
        return self


class PlaceSequencePlanningRequest(StrictRequest):
    sequence_id: str
    selected_object_id: str
    carrier_frame: ProgramFrameReferenceRequest
    approach_operation: OperationIntentRequest
    descend_operation: OperationIntentRequest
    tool_operation: OperationIntentRequest
    retreat_operation: OperationIntentRequest

    @field_validator("sequence_id")
    @classmethod
    def validate_sequence_id(cls, value: str) -> str:
        return _bounded_nfc(value, label="sequence_id", maximum_bytes=96)

    @field_validator("selected_object_id")
    @classmethod
    def validate_place_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAX_IDENTITY_BYTES,
        )

    @model_validator(mode="after")
    def validate_place_phases(self) -> "PlaceSequencePlanningRequest":
        _validate_pick_place_operations(
            self.approach_operation,
            self.descend_operation,
            self.tool_operation,
            self.retreat_operation,
        )
        motions = (
            self.approach_operation.participants[0].payload,
            self.descend_operation.participants[0].payload,
            self.retreat_operation.participants[0].payload,
        )
        if any(
            not isinstance(value, MotionParticipantRequest)
            or bool(value.runtime_object_bindings)
            for value in motions
        ):
            raise ValueError(
                "place motion phases cannot carry runtime-object bindings"
            )
        return self


class OperationControlRequest(StartIdentityRequest):
    request_context: RequestContext
    operation_id: OperationNumber
    expected_operation_revision: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]
    reason: str | None = None


    @field_validator("reason")
    @classmethod
    def validate_reason(cls, value: str | None) -> str | None:
        if value is None:
            return None
        return _bounded_nfc(value, label="reason", maximum_bytes=MAX_REASON_BYTES)


class OperationResetRequest(OperationControlRequest):
    """Targeted operation Reset."""


class OperationRecoveryActionRequest(StrictRequest):
    """Private Program-Runner request to one exact native operation owner."""

    request_key: Annotated[str, Field(pattern=REQUEST_KEY_PATTERN)]
    action: Literal[
        "retry_motion_from_current_state",
        "acknowledge_and_continue",
        "retry_after_scene_repair",
        "replan_from_stopped_state",
        "reset_cycle",
    ]
    principal_id: str = ""
    expected_assessment_revision: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]
    expected_control_command_epoch: Annotated[
        int, Field(ge=0, le=9_007_199_254_740_991)
    ]
    expected_execution_id: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]
    reason: str = ""

    @field_validator(
        "principal_id",
        "reason",
    )
    @classmethod
    def validate_text(cls, value: str, info) -> str:
        if not value:
            return value
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=(
                MAX_REASON_BYTES if info.field_name == "reason" else MAX_IDENTITY_BYTES
            ),
        )


class StopOperationTargetRequest(StrictRequest):
    operation_id: OperationNumber
    expected_operation_revision: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]


class StopComponentTargetRequest(StrictRequest):
    controllable_component_id: str
    expected_graph_revision: str
    expected_component_lifecycle_generation: Annotated[
        int, Field(ge=1, le=9_007_199_254_740_991)
    ]

    @field_validator(
        "controllable_component_id",
        "expected_graph_revision",
    )
    @classmethod
    def validate_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAX_STOP_IDENTITY_BYTES,
        )


class StopResourceTargetRequest(StrictRequest):
    resource_id: str
    expected_graph_revision: str
    expected_operation_resource_generation: Annotated[
        int, Field(ge=0, le=9_007_199_254_740_991)
    ]

    @field_validator(
        "resource_id",
        "expected_graph_revision",
    )
    @classmethod
    def validate_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAX_STOP_IDENTITY_BYTES,
        )


class StopIntentRequest(StartIdentityRequest):
    request_context: RequestContext
    operations: (
        Annotated[
            list[StopOperationTargetRequest],
            Field(min_length=1, max_length=MAX_STOP_SELECTOR_TARGETS),
        ]
        | None
    ) = None
    components: (
        Annotated[
            list[StopComponentTargetRequest],
            Field(min_length=1, max_length=MAX_STOP_SELECTOR_TARGETS),
        ]
        | None
    ) = None
    resources: (
        Annotated[
            list[StopResourceTargetRequest],
            Field(min_length=1, max_length=MAX_STOP_SELECTOR_TARGETS),
        ]
        | None
    ) = None
    reason: str | None = None

    @field_validator("reason", mode="before")
    @classmethod
    def normalize_reason(cls, value: object) -> str | None:
        if value is None:
            return None
        if (
            not isinstance(value, str)
            or not value
            or unicodedata.normalize("NFC", value) != value
            or len(value.encode("utf-8")) > MAX_STOP_REASON_BYTES
        ):
            return None
        return value

    @model_validator(mode="after")
    def validate_selector(self) -> StopIntentRequest:
        selected = [
            rows
            for rows in (self.operations, self.components, self.resources)
            if rows is not None
        ]
        if len(selected) != 1:
            raise ValueError("Stop request must contain exactly one selector kind")
        rows = selected[0]
        identities = [
            getattr(row, "operation_id", None)
            or getattr(row, "controllable_component_id", None)
            or getattr(row, "resource_id", None)
            for row in rows
        ]
        if identities != sorted(identities) or len(set(identities)) != len(identities):
            raise ValueError("Stop selector rows must be sorted and unique")
        return self


class ProgramRunStopIntentRequest(StrictRequest):
    """Private Forced Program End of one run (host ``stop_program_run``)."""

    request_context: RequestContext
    program_run_id: ProgramRunNumber


class FullStopIntentRequest(StrictRequest):
    """Body of Stop all and Halt: names no run and no operation, so it
    carries no ``A``."""

    request_context: RequestContext


class RuntimeScaleControlTargetRequest(StrictRequest):
    component_id: str
    command_target_id: str

    @field_validator(
        "component_id",
        "command_target_id",
    )
    @classmethod
    def validate_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value, label=info.field_name, maximum_bytes=MAX_IDENTITY_BYTES
        )


class RuntimeScaleControlSelectorRequest(StrictRequest):
    program_binding_id: str
    component_id: str | None = None
    command_target_id: str | None = None
    group_targets: Annotated[
        list[RuntimeScaleControlTargetRequest] | None,
        Field(min_length=2, max_length=MAX_OPERATION_PARTICIPANTS),
    ] = None

    @field_validator(
        "program_binding_id",
        "component_id",
        "command_target_id",
    )
    @classmethod
    def validate_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAX_IDENTITY_BYTES,
        )

    @model_validator(mode="after")
    def validate_form(self) -> "RuntimeScaleControlSelectorRequest":
        singular = self.component_id is not None or self.command_target_id is not None
        group = self.group_targets is not None
        if singular == group or (
            singular and (self.component_id is None or self.command_target_id is None)
        ):
            raise ValueError(
                "runtime-scale selector must contain exactly one selector form"
            )
        if group:
            targets = [
                (x.component_id, x.command_target_id)
                for x in self.group_targets or []
            ]
            if len(set(targets)) != len(targets):
                raise ValueError("group runtime-scale targets must be unique")
        return self

    @model_serializer(mode="wrap")
    def serialize_form(self, handler) -> dict[str, Any]:
        result = handler(self)
        if self.group_targets is None:
            result.pop("group_targets", None)
        else:
            result.pop("component_id", None)
            result.pop("command_target_id", None)
        if self.component_id is None:
            result.pop("component_id", None)
        if self.command_target_id is None:
            result.pop("command_target_id", None)
        return result


class RuntimeScaleControlRequest(StartIdentityRequest):
    request_context: RequestContext
    selector: RuntimeScaleControlSelectorRequest
    expected_control_generation: Annotated[int, Field(ge=0, le=9_007_199_254_740_991)]
    scale: Annotated[float, Field(ge=0, le=1, allow_inf_nan=False)]


ComponentActionName = Literal[
    "prepare", "enable", "disable", "recover", "reset_position", "power_off", "reboot", "sim_reset",
    "start_handeye_calibration", "end_handeye_calibration",
]


class ComponentActionRequest(StrictRequest):
    """`POST /api/components/{component_id}/actions` body."""

    action: ComponentActionName


class ConfirmedRecoveryComponent(StrictRequest):
    component_id: Annotated[str, Field(min_length=1, max_length=256)]
    cause_code: str | None
    vendor_code: str | None
    stop_code: str | None
    stop_vendor_code: str | None
    eligibility: Literal["ready", "recover", "blocked", "unknown", "excluded"]


class RecoveryPreflightConfirmation(StartIdentityRequest):
    snapshot_id: Annotated[str, Field(min_length=1, max_length=2048)]
    confirmed: Annotated[list[ConfirmedRecoveryComponent], Field(min_length=1, max_length=2)]

    @model_validator(mode="after")
    def validate_confirmation(self) -> "RecoveryPreflightConfirmation":
        if len({row.component_id for row in self.confirmed}) != len(self.confirmed):
            raise ValueError("confirmed components must be unique")
        if any(row.eligibility in ("blocked", "excluded") for row in self.confirmed):
            raise ValueError("blocked or excluded components cannot be enabled")
        if any(row.eligibility == "unknown" for row in self.confirmed):
            if not (len(self.confirmed) == 2 and self.confirmed[0].eligibility == "recover"
                    and self.confirmed[1].eligibility == "unknown"):
                raise ValueError("an unknown member requires a recoverable owner")
        return self


class ExternalTextModel(StrictRequest):
    """Outside text (controller text, a process output tail; C19)."""

    text: str
    cut: bool


# RecoveryCause / RecoveryStop: execution_reply.fbs RecoveryCause and
# shared.fbs ComponentStop; no text of ManyForge's own (OD-518 D-C4).
class RecoveryCause(StrictRequest):
    code: str
    vendor_code: str | None = None
    external_text: ExternalTextModel | None = None
    clearable: bool
    operator_action: Literal["enable", "recover", "none"]
    concerns: list[str]


class RecoveryStop(StrictRequest):
    code: Literal["estop"]
    # Steady-clock ns: an integer, or its decimal text above 2^53 - 1.
    since_ns: (
        Annotated[int, Field(ge=0)]
        | Annotated[str, Field(pattern=r"^(0|[1-9][0-9]*)$")]
    )
    # The UTC time of `since_ns`, encoded the same way.
    since_utc_ns: (
        Annotated[int, Field(ge=0)]
        | Annotated[str, Field(pattern=r"^(0|[1-9][0-9]*)$")]
        | None
    ) = None
    vendor_code: str | None = None
    external_text: ExternalTextModel | None = None


class RecoveryComponent(StrictRequest):
    component_id: Annotated[str, Field(min_length=1, max_length=256)]
    owner_id: str | None = None
    cause: RecoveryCause | None
    stop: RecoveryStop | None = None
    eligibility: Literal["ready", "recover", "blocked", "unknown", "excluded"]

    @model_validator(mode="after")
    def stop_cause_has_stop_evidence(self) -> "RecoveryComponent":
        if self.cause is not None and self.cause.code == "estop":
            if self.stop is None or self.stop.vendor_code != self.cause.vendor_code:
                raise ValueError("stop cause must include matching stop evidence")
        return self


class RecoveryPreflightProjection(StrictRequest):
    snapshot_id: Annotated[str, Field(min_length=1, max_length=2048)]
    components: Annotated[list[RecoveryComponent], Field(min_length=1, max_length=2)]

    @model_validator(mode="after")
    def unique_components(self) -> "RecoveryPreflightProjection":
        if len({row.component_id for row in self.components}) != len(self.components):
            raise ValueError("preflight components must be unique")
        return self


class RecoveryGroupTarget(StrictRequest):
    component_id: Annotated[str, Field(min_length=1, max_length=256)]
    recovery_preflight: RecoveryPreflightConfirmation

    @model_validator(mode="after")
    def matches_target(self) -> "RecoveryGroupTarget":
        if self.recovery_preflight.confirmed[-1].component_id != self.component_id:
            raise ValueError("confirmation must end with the selected component")
        return self


class RecoveryGroupRequest(StartIdentityRequest):
    targets: Annotated[list[RecoveryGroupTarget], Field(min_length=1, max_length=256)]

    @model_validator(mode="after")
    def unique_targets(self) -> "RecoveryGroupRequest":
        if len({target.component_id for target in self.targets}) != len(self.targets):
            raise ValueError("recovery targets must be unique")
        return self


class ComponentGroupActionRequest(StrictRequest):
    """`POST /api/components/actions` body (Enable all and groups):
    the caller names the components (Enable all = every `prepared` member and
    owner-less component; owners have no Enable)."""

    action: ComponentActionName
    component_ids: list[Annotated[str, Field(min_length=1, max_length=256)]] = Field(
        min_length=1, max_length=256
    )


# History keeps the first 2 KiB of each text (``activity_history``).
_ActivityText = Annotated[str, Field(max_length=16384)]


class ActivityErrorRequest(StrictRequest):
    """A typed error of an Apply or one of its component rows: its code,
    reason, producer, typed details, typed cause, outside text and, when a
    writer already keeps it whole, its reference (the one error form,
    OD-516 (3.2), OD-547). The Apply's record keeps it whole; an error
    without a reference gets Headless's (OD-549 (4)). History checks the
    members against the code."""

    code: Annotated[str, Field(min_length=1, max_length=256)]
    reason: Annotated[str, Field(min_length=1, max_length=256)] | None = None
    producer: Annotated[str, Field(min_length=1, max_length=256)] | None = None
    details: dict[str, Any] | None = None
    cause: dict[str, Any] | None = None
    external_text: dict[str, Any] | None = None
    reference: dict[str, Any] | None = None
    vendor_code: _ActivityText | None = None

    @field_validator("cause")
    @classmethod
    def cause_is_named(cls, value: dict[str, Any] | None) -> dict[str, Any] | None:
        """The cause's code, and its reason when it has one, are texts."""

        if value is not None:
            for name in ("code", "reason") if value.get("reason") is not None else ("code",):
                if not isinstance(value.get(name), str) or not 0 < len(value[name]) <= 256:
                    raise ValueError(f"cause.{name} must be a text of 1 to 256 characters")
        return value


_ResetText = Annotated[str, Field(min_length=1, max_length=256)]
_ResetNumber = Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]


class ProgramResetFactsRequest(StrictRequest):
    """What one Program Reset did (OD-305): its options, the run it reset,
    the Applied Program it used for the scene and the logical-scene revision
    its verified readback left (null when this Reset reloaded no scene)."""

    reload_initial_scene: bool
    reset_robot_position: bool
    reset_stored_values: bool
    program_run_id: _ResetNumber | None = None
    program_revision: _ResetText | None = None
    applied_record_digest: _ResetText | None = None
    scene_revision_id: _ResetNumber | None = None
    scene_content_hash: _ResetText | None = None
    # The typed cause of a `program_cycle_recovery_required` failure.
    cause_code: _ResetText | None = None


class ProgramResetOutcomeRequest(StrictRequest):
    """`POST /api/execution/history/program-reset-outcomes`: one Program Reset
    terminal, recorded once in History by the Program Runner that ran it."""

    outcome: Literal["succeeded", "refused", "failed", "unknown"]
    error: ActivityErrorRequest | None = None
    reset: ProgramResetFactsRequest


class CommandFactsRequest(StrictRequest):
    """What a command of another surface was about, each when known."""

    scenario_id: _ActivityText | None = None
    path: Annotated[str, Field(min_length=1, max_length=4096)] | None = None
    step: _ActivityText | None = None
    apply_id: _ResetNumber | None = None
    apply_generation: _ResetNumber | None = None
    session_id: _ActivityText | None = None
    method: _ActivityText | None = None
    reason: _ActivityText | None = None


class CommandOutcomeRequest(StrictRequest):
    """`POST /api/execution/history/command-outcomes`: how one command that
    Composer ran itself ended (`command_finished`). The error is there exactly
    when it did not succeed."""

    command: Annotated[str, Field(pattern=r"^[a-z][a-z0-9_]{0,63}$")]
    outcome: Literal["succeeded", "refused", "failed", "unknown"]
    error: ActivityErrorRequest | None = None
    facts: CommandFactsRequest = Field(default_factory=CommandFactsRequest)

    @model_validator(mode="after")
    def error_matches_outcome(self) -> "CommandOutcomeRequest":
        if (self.error is None) != (self.outcome == "succeeded"):
            raise ValueError("a command carries its error exactly when it did not succeed")
        return self


class RequestRejectionsRequest(StrictRequest):
    """`POST /api/execution/history/request-rejections`: the requests of one
    client that Composer refused before any owner in one closed window."""

    source: _ActivityText | None = None
    # UTC nanoseconds as decimal text (above 2^53 - 1).
    window_start_ns: Annotated[str, Field(pattern=r"^[1-9][0-9]{0,18}$")]
    window_end_ns: Annotated[str, Field(pattern=r"^[1-9][0-9]{0,18}$")]
    count: Annotated[int, Field(ge=1, le=4_294_967_295)]
    first_rejection: ActivityErrorRequest


class ProgramNodeAttemptErrorRequest(StrictRequest):
    """The typed error of a failed or interrupted node attempt."""

    code: str
    reason: Annotated[str, Field(min_length=1, max_length=256)] | None = None
    # The node's bounded failure details (`failure_details`), as in run records.
    details: dict[str, Any] | None = None
    # The typed error behind it (C18) and the outside text it carries (C19).
    cause: dict[str, Any] | None = None
    external_text: dict[str, Any] | None = None

    @field_validator("code")
    @classmethod
    def bounded_code(cls, value: str) -> str:
        return _bounded_nfc(value, label="code", maximum_bytes=MAX_IDENTITY_BYTES)

    @field_validator("details")
    @classmethod
    def bounded_details(cls, value: dict[str, Any] | None) -> dict[str, Any] | None:
        if value is not None:
            require_failure_details(value)
            if len(rfc8785.dumps(value)) > MAX_FAILURE_DETAILS_BYTES:
                raise ValueError("failure details exceed their byte bound")
        return value


class ProgramNodeAttemptFacts(StrictRequest):
    """One finished Program node attempt (OD-375): its run, node instance,
    node type, attempt, start, duration and result; for a scene node also the
    scene operation and the scene object it named."""

    program_run_id: ProgramRunNumber
    node_instance_id: str
    node_id: str
    node_attempt_id: NodeAttemptNumber
    started_at_utc_ns: UtcNanoseconds
    # Stamped by the Runner at the attempt's end (its CLOCK_MONOTONIC and UTC).
    finished_at_ns: Annotated[str, Field(pattern=r"^(0|[1-9][0-9]{0,18})$")]
    finished_at_utc_ns: UtcNanoseconds
    duration_ms: Annotated[float, Field(ge=0, allow_inf_nan=False)]
    outcome: Literal["succeeded", "failed", "interrupted", "stopped", "preempted"]
    error: ProgramNodeAttemptErrorRequest | None = None
    scene_operation: str | None = None
    scene_resource_id: str | None = None

    @field_validator(
        "node_instance_id", "node_id", "scene_operation", "scene_resource_id"
    )
    @classmethod
    def bounded_identity(cls, value: str | None, info) -> str | None:
        if value is None:
            return None
        return _bounded_nfc(
            value, label=info.field_name, maximum_bytes=MAX_IDENTITY_BYTES
        )

    @field_validator("finished_at_ns")
    @classmethod
    def exact_clock(cls, value: str) -> str:
        nonnegative_int64(value)
        return value

    @model_validator(mode="after")
    def error_matches_outcome(self) -> "ProgramNodeAttemptFacts":
        if (self.error is not None) != (self.outcome in {"failed", "interrupted"}):
            raise ValueError(
                "a node attempt carries its error exactly when it failed or "
                "was interrupted"
            )
        return self


class ProgramRunEventFacts(StrictRequest):
    """One Program run event: its start, its end or one of the Runner's
    audit events (a recovery action, an operator answer, ...), stamped by the
    Runner at production (its CLOCK_MONOTONIC and UTC)."""

    program_run_id: ProgramRunNumber
    event: Annotated[str, Field(pattern=r"^[a-z0-9_]{1,64}$")]
    outcome: Annotated[str, Field(pattern=r"^[a-z_]{1,64}$")]
    occurred_at_ns: Annotated[str, Field(pattern=r"^(0|[1-9][0-9]{0,18})$")]
    occurred_at_utc_ns: UtcNanoseconds
    error: ProgramNodeAttemptErrorRequest | None = None
    # The event's own facts; History keeps them as bounded scalars.
    facts: Annotated[dict[str, Any], Field(max_length=29)]

    @field_validator("occurred_at_ns")
    @classmethod
    def exact_clock(cls, value: str) -> str:
        nonnegative_int64(value)
        return value

    @field_validator("facts")
    @classmethod
    def bounded_fact_names(cls, value: dict[str, Any]) -> dict[str, Any]:
        for name in value:
            _bounded_nfc(name, label="fact name", maximum_bytes=64)
        return value

    @model_validator(mode="after")
    def error_matches_outcome(self) -> "ProgramRunEventFacts":
        if (self.error is not None) != (self.outcome == "failed"):
            raise ValueError("a run event carries its error exactly when it failed")
        return self


class ProgramNodeAttemptLossFacts(StrictRequest):
    """The node attempts and run events the Program Runner dropped (queue
    full or closed, delivery failed) since its last delivered batch."""

    count: Annotated[int, Field(strict=True, ge=1, le=9_007_199_254_740_991)]
    first_lost_utc_ns: UtcNanoseconds
    last_lost_utc_ns: UtcNanoseconds


class ProgramNodeAttemptBatchRequest(StrictRequest):
    """`POST /api/program/node-attempts`: finished node attempts and Program
    run events, recorded once each in History by the Program Runner that
    produced them (OD-375). At most 64 entries in all."""

    schema_version: Literal["manyforge.program_node_attempt_batch.v2"]
    # Checked once at the route (contract 1.6).
    application_start_id: str | None = Field(default=None, exclude=True)
    attempts: Annotated[
        list[ProgramNodeAttemptFacts], Field(max_length=64)
    ] = Field(default_factory=list)
    run_events: Annotated[
        list[ProgramRunEventFacts], Field(max_length=64)
    ] = Field(default_factory=list)
    # The Runner's entries lost since its last delivered batch.
    lost_since_last_batch: ProgramNodeAttemptLossFacts | None = None

    @model_validator(mode="after")
    def bounded_batch(self) -> "ProgramNodeAttemptBatchRequest":
        if not 1 <= len(self.attempts) + len(self.run_events) <= 64:
            raise ValueError("a batch carries 1 to 64 entries")
        return self


class SignalRecordingMarkRequest(StrictRequest):
    """`POST /api/execution/signal-recordings/marks` body: the operator's
    reason, 1..256 UTF-8 bytes of NFC text."""

    reason: str

    @field_validator("reason")
    @classmethod
    def validate_mark_reason(cls, value: str) -> str:
        return _bounded_nfc(value, label="reason", maximum_bytes=256)


class SetOutputRequest(StrictRequest):
    """`POST /api/io/{signal_id}/set` body."""

    value: bool | int | float
