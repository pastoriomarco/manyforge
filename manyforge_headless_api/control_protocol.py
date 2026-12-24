"""Strict execution-control protocol and freshness authority.

The DTOs in this module are ROS-free and transport-neutral.  HTTP, WebSocket,
and in-process adapters decode into the same request and call the same ingress;
none of them owns Program or robot lifecycle semantics.
"""

from __future__ import annotations

from dataclasses import dataclass
import base64
import hashlib
import hmac
import json
import re
import secrets
from threading import Lock
import time
from typing import Annotated, Any, Callable, Literal, Mapping, Optional
import unicodedata

from .identity import parse_application_start_id

from pydantic import (
    AfterValidator,
    BaseModel,
    ConfigDict,
    Field,
    field_validator,
    model_serializer,
    model_validator,
)


CONTROL_PROTOCOL_VERSION = "manyforge.execution_control.v7"
# The version of the operator routes' committed OpenAPI contract
# (docs/reference/client_contract/). A breaking change to those routes needs
# a new version here and a CHANGELOG "API changes" entry.
OPERATOR_API_SCHEMA_VERSION = "manyforge.operator_api.v1"
EXECUTION_COMMAND_SCHEMA = "manyforge.execution_command.v2"
EXECUTION_COMMAND_RECEIPT_SCHEMA = "manyforge.execution_command_receipt.v3"
EXECUTION_CONTROL_PROJECTION_SCHEMA = "manyforge.execution_control_projection.v3"

# One product profile, deliberately not runtime-tunable.
CONTROL_HEARTBEAT_PERIOD_NS = 250_000_000
CONTROL_HEARTBEAT_DELAYED_NS = 500_000_000
CONTROL_HEARTBEAT_STALE_NS = 1_000_000_000
CONTROL_FRESHNESS_VALID_FOR_NS = 750_000_000
# Composer's receipt time of a forwarded command, on the monotonic clock it
# shares with Headless (same host): the freshness age is measured there.
CONTROL_RECEIVED_MONOTONIC_NS_HEADER = "X-ManyForge-Received-Monotonic-Ns"
CONTROL_NODE_PROGRESS_PERIOD_NS = 50_000_000
CONTROL_COLD_COMBINE_NS = 50_000_000
CONTROL_MAXIMUM_CLIENTS = 16
CONTROL_MAXIMUM_MESSAGE_BYTES = 64 * 1024
CONTROL_MAXIMUM_SNAPSHOT_BYTES = 16 * 1024 * 1024
CONTROL_MAXIMUM_MESSAGES_PER_SECOND = 64

MAXIMUM_U64 = 18_446_744_073_709_551_615
MAXIMUM_SAFE_INTEGER = 9_007_199_254_740_991
MAXIMUM_IDENTITY_BYTES = 256
MAXIMUM_SOURCE_LABEL_BYTES = 128

# A control session number: a counter on Headless's event loop, from 1 per
# start (contract 1.4 class 0 origin; JSON integer within the safe bound).
ControlSessionNumber = Annotated[int, Field(ge=1, le=MAXIMUM_SAFE_INTEGER)]

ExecutionCommandKind = Literal[
    "program_run",
    "program_motion_start",
    "program_motion_stop",
    "program_motion_resume",
    "program_reset",
    "program_resume_halt",
    "program_discard_halt",
    "program_runtime_blackboard_write",
    "program_manual_result_stage",
    "program_manual_handover",
    "operation_start",
    "operation_stop",
    "operation_reset",
    "stop_all",
    "halt",
    "execution_recovery",
    "runtime_scale",
]
ExecutionCommandDisposition = Literal[
    "received",
    "rejected",
    "joined",
    "already_current",
    "no_effect",
]
ProgramCycleState = Literal[
    "idle_after_reset",
    "starting",
    "running",
    "resetting",
    "terminal_awaiting_reset",
]
ControlSemanticStatus = Literal["current", "synchronizing", "unavailable"]
ControlClientIncidentKind = Literal[
    "browser_render_delayed",
    "command_delivery_unconfirmed",
    "control_disconnected",
    "control_projection_invalid",
    "history_detail_request_failed",
    "history_request_failed",
    "viewer_model_unavailable",
    "viewer_scene_unverified",
    "viewer_observation_stale",
    "viewer_geometry_unavailable",
]

_STOP_KINDS = frozenset(
    {
        "program_motion_stop",
        "operation_stop",
        "stop_all",
        "halt",
    }
)
# A WebSocket command frame naming a Stop kind (PD-6): recognized on the raw
# frame so it reaches the Stop lane before the session's size, rate and
# sequence checks; the strict DTO still decides whether it is a command.
STOP_COMMAND_FRAME = re.compile(
    r'"command_kind"\s*:\s*"(?:'
    + "|".join(sorted(_STOP_KINDS))
    + r')"'
)


def _bounded_nfc(value: str, *, label: str, maximum_bytes: int) -> str:
    if not value or unicodedata.normalize("NFC", value) != value:
        raise ValueError(f"{label} must be non-empty NFC text")
    if len(value.encode("utf-8")) > maximum_bytes:
        raise ValueError(f"{label} exceeds {maximum_bytes} UTF-8 bytes")
    return value


def _u64_text(value: str, *, label: str) -> str:
    if not value.isascii() or not value.isdigit() or value.startswith("0"):
        raise ValueError(f"{label} must be canonical positive uint64 text")
    parsed = int(value)
    if not 1 <= parsed <= MAXIMUM_U64 or str(parsed) != value:
        raise ValueError(f"{label} is outside uint64")
    return value


class _StrictDTO(BaseModel):
    model_config = ConfigDict(extra="forbid", strict=True, frozen=True)


class ControlFreshnessContextDTO(_StrictDTO):
    context_id: str
    execution_control_revision: Annotated[int, Field(ge=1, le=MAXIMUM_SAFE_INTEGER)]
    issued_server_sequence: str
    valid_for_ns: Literal[CONTROL_FRESHNESS_VALID_FOR_NS]

    @field_validator("context_id")
    @classmethod
    def validate_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAXIMUM_IDENTITY_BYTES,
        )

    @field_validator("issued_server_sequence")
    @classmethod
    def validate_sequence(cls, value: str) -> str:
        return _u64_text(value, label="issued_server_sequence")


class ExecutionCommandEnvelopeDTO(_StrictDTO):
    schema_version: Literal["manyforge.execution_command.v2"]
    command_kind: ExecutionCommandKind
    source_label: str
    control_session_number: ControlSessionNumber | None = None
    client_sequence: str | None = None
    freshness: ControlFreshnessContextDTO
    expected_execution_control_revision: Annotated[
        int, Field(ge=1, le=MAXIMUM_SAFE_INTEGER)
    ]

    @field_validator("source_label")
    @classmethod
    def validate_source_label(cls, value: str) -> str:
        return _bounded_nfc(
            value,
            label="source_label",
            maximum_bytes=MAXIMUM_SOURCE_LABEL_BYTES,
        )

    @field_validator("client_sequence")
    @classmethod
    def validate_client_sequence(cls, value: str | None) -> str | None:
        if value is None:
            return None
        return _u64_text(value, label="client_sequence")

    @model_validator(mode="after")
    def paired_session_sequence(self) -> "ExecutionCommandEnvelopeDTO":
        if (self.control_session_number is None) != (self.client_sequence is None):
            raise ValueError(
                "control_session_number and client_sequence must be paired"
            )
        if (
            self.freshness.execution_control_revision
            != self.expected_execution_control_revision
        ):
            raise ValueError("freshness revision does not match expected revision")
        return self


class ExecutionCommandRequestDTO(_StrictDTO):
    """One strict metadata envelope plus one command-specific strict payload."""

    command_envelope: ExecutionCommandEnvelopeDTO
    payload: dict[str, Any]

    @model_validator(mode="after")
    def bounded_payload(self) -> "ExecutionCommandRequestDTO":
        encoded = json.dumps(
            self.payload,
            allow_nan=False,
            ensure_ascii=False,
            separators=(",", ":"),
            sort_keys=True,
        ).encode("utf-8")
        if len(encoded) > CONTROL_MAXIMUM_MESSAGE_BYTES:
            raise ValueError("execution command payload exceeds its byte bound")
        return self


class ExecutionCommandReceiptDTO(_StrictDTO):
    schema_version: Literal["manyforge.execution_command_receipt.v3"]
    control_session_number: ControlSessionNumber | None
    client_sequence: str | None
    received_server_sequence: str
    received_monotonic_ns: str
    disposition: ExecutionCommandDisposition
    code: str
    execution_control_revision: Annotated[int, Field(ge=1, le=MAXIMUM_SAFE_INTEGER)]
    current_identity: dict[str, Any] | None = None
    # The key Headless formed for a command it forwarded to an owner (HTTP:
    # from the client's key; WebSocket: from its session and client
    # sequence), so every client finds the command's row (OD-214). Null for
    # a command refused before it was forwarded.
    request_key: Annotated[str, Field(pattern=r"^[0-9a-f]{32}$")] | None = None
    # A runner command's row as the runner answered it at acceptance (or a
    # replay); its step and end are then read from the cycle status
    # (`runner_commands`). Null for every other command.
    command: dict[str, Any] | None = None

    @field_validator("code")
    @classmethod
    def validate_identity(cls, value: str | None, info) -> str | None:
        if value is None:
            return None
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAXIMUM_IDENTITY_BYTES,
        )

    @field_validator(
        "client_sequence", "received_server_sequence", "received_monotonic_ns"
    )
    @classmethod
    def validate_sequence(cls, value: str | None, info) -> str | None:
        if value is None:
            return None
        return _u64_text(value, label=info.field_name)

    @model_validator(mode="after")
    def paired_session_sequence(self) -> "ExecutionCommandReceiptDTO":
        if (self.control_session_number is None) != (self.client_sequence is None):
            raise ValueError("receipt session and client sequence must be paired")
        return self


class ControlClientHelloDTO(_StrictDTO):
    schema_version: str
    message_kind: Literal["client_hello"]
    supported_versions: tuple[str, ...]
    client_incarnation: str
    source_label: str

    @field_validator("client_incarnation")
    @classmethod
    def validate_client_incarnation(cls, value: str) -> str:
        return _bounded_nfc(
            value,
            label="client_incarnation",
            maximum_bytes=MAXIMUM_IDENTITY_BYTES,
        )

    @field_validator("source_label")
    @classmethod
    def validate_hello_source_label(cls, value: str) -> str:
        return _bounded_nfc(
            value,
            label="source_label",
            maximum_bytes=MAXIMUM_SOURCE_LABEL_BYTES,
        )


class ControlHeartbeatEchoDTO(_StrictDTO):
    message_kind: Literal["heartbeat_echo"]
    control_session_number: ControlSessionNumber
    client_sequence: str
    challenge_sequence: str

    @field_validator("client_sequence", "challenge_sequence")
    @classmethod
    def validate_heartbeat_sequence(cls, value: str, info) -> str:
        return _u64_text(value, label=info.field_name)


class ControlStateAppliedDTO(_StrictDTO):
    """Browser credit for one consumed replaceable state value."""

    message_kind: Literal["state_applied"]
    control_session_number: ControlSessionNumber
    state_sequence: str

    @field_validator("state_sequence")
    @classmethod
    def validate_state_sequence(cls, value: str) -> str:
        return _u64_text(value, label="state_sequence")


class ControlClientIncidentDTO(_StrictDTO):
    """Strict non-authoritative browser-only incident transition."""

    message_kind: Literal["client_incident"]
    control_session_number: ControlSessionNumber
    client_sequence: str
    incident_id: str
    incident_kind: ControlClientIncidentKind
    phase: Literal["activated", "resolved"]
    occurrence_count: Annotated[int, Field(ge=1, le=1_000_000)]
    maximum_delay_ns: Annotated[int, Field(ge=0, le=MAXIMUM_SAFE_INTEGER)] | None
    reason_code: str

    @field_validator("incident_id")
    @classmethod
    def validate_incident_identity(cls, value: str, info) -> str:
        return _bounded_nfc(
            value,
            label=info.field_name,
            maximum_bytes=MAXIMUM_IDENTITY_BYTES,
        )

    @field_validator("client_sequence")
    @classmethod
    def validate_incident_sequence(cls, value: str) -> str:
        return _u64_text(value, label="client_sequence")

    @field_validator("reason_code")
    @classmethod
    def validate_incident_reason(cls, value: str) -> str:
        return _bounded_nfc(value, label="reason_code", maximum_bytes=256)


class ExecutionControlCommandDTO(_StrictDTO):
    message_kind: Literal["command"]
    control_session_number: ControlSessionNumber
    client_sequence: str
    command: ExecutionCommandRequestDTO

    @field_validator("client_sequence")
    @classmethod
    def validate_command_sequence(cls, value: str) -> str:
        return _u64_text(value, label="client_sequence")

    @model_validator(mode="after")
    def exact_command_session(self) -> "ExecutionControlCommandDTO":
        envelope = self.command.command_envelope
        if (
            envelope.control_session_number != self.control_session_number
            or envelope.client_sequence != self.client_sequence
        ):
            raise ValueError("command envelope does not match its control session")
        return self


class ControlServerHelloDTO(_StrictDTO):
    schema_version: Literal["manyforge.execution_control.v7"]
    message_kind: Literal["server_hello"]
    application_start_id: str
    control_session_number: ControlSessionNumber
    heartbeat_period_ns: Literal[250_000_000]
    heartbeat_delayed_ns: Literal[500_000_000]
    heartbeat_stale_ns: Literal[1_000_000_000]
    maximum_message_bytes: Literal[65_536]
    maximum_messages_per_second: Literal[64]


class ControlErrorDTO(_StrictDTO):
    # OD-548 (1), (2), C21.
    """The one typed error frame sent before a close for a peer defect or
    capacity: the error object of the control link (`control_link_closed`,
    reason `protocol_violation`)."""

    message_kind: Literal["error"]
    error: dict[str, Any]


class ControlHeartbeatChallengeDTO(_StrictDTO):
    message_kind: Literal["heartbeat_challenge"]
    control_session_number: ControlSessionNumber
    server_sequence: str
    challenge_sequence: str
    received_client_sequence: str | None
    semantic_status: ControlSemanticStatus
    semantic_reason: str | None
    freshness: ControlFreshnessContextDTO | None

    @model_validator(mode="after")
    def paired_semantic_context(self) -> "ControlHeartbeatChallengeDTO":
        if self.semantic_status == "current":
            if self.semantic_reason is not None or self.freshness is None:
                raise ValueError("current heartbeat requires only freshness")
        elif self.semantic_reason is None or self.freshness is not None:
            raise ValueError("non-current heartbeat requires a reason and no freshness")
        if self.semantic_reason is not None:
            _bounded_nfc(
                self.semantic_reason,
                label="semantic_reason",
                maximum_bytes=1024,
            )
        return self


class HistoryWatermarkDTO(_StrictDTO):
    application_start_id: str = Field(min_length=1)
    last_sequence: int = Field(ge=0, le=MAXIMUM_SAFE_INTEGER)


def _validate_shell_history(shell: dict[str, Any]) -> dict[str, Any]:
    if shell.get("history") is not None:
        HistoryWatermarkDTO.model_validate(shell["history"])
    return shell


ControlShell = Annotated[
    dict[str, Any],
    AfterValidator(_validate_shell_history),
    Field(json_schema_extra={
        "properties": {"history": {"anyOf": [
            HistoryWatermarkDTO.model_json_schema(), {"type": "null"},
        ]}},
    }),
]


class ExecutionControlSnapshotDTO(_StrictDTO):
    message_kind: Literal["snapshot"]
    control_session_number: ControlSessionNumber
    server_sequence: str
    state_sequence: str
    received_client_sequence: str | None
    control: "ExecutionControlProjectionDTO"
    shell: ControlShell
    complete: Literal[True]


class ExecutionControlDeltaDTO(_StrictDTO):
    message_kind: Literal["delta"]
    control_session_number: ControlSessionNumber
    server_sequence: str
    state_sequence: str | None = None
    received_client_sequence: str | None = None
    event_class: Literal["critical", "node_progress", "cold"]
    control: Optional["ExecutionControlProjectionDTO"]
    # Every current producer carries a shell: owner deltas carry at least the
    # Program fact and Composer-local deltas carry the Draft identity. Keeping
    # an unused control-only variant would make the generated and browser
    # contracts disagree for no operational benefit.
    shell: ControlShell

    @model_validator(mode="after")
    def paired_owner_state(self) -> "ExecutionControlDeltaDTO":
        if self.control is None:
            if {"state_sequence", "received_client_sequence"} & self.model_fields_set:
                raise ValueError(
                    "local Draft delta cannot claim owner state or receipt"
                )
            if self.event_class != "cold":
                raise ValueError("local Draft delta must be cold")
        else:
            if self.state_sequence is None:
                raise ValueError("owner delta requires its state sequence")
            _u64_text(self.state_sequence, label="state_sequence")
            if "received_client_sequence" not in self.model_fields_set:
                raise ValueError("owner delta requires its receive watermark")
            if self.received_client_sequence is not None:
                _u64_text(
                    self.received_client_sequence, label="received_client_sequence"
                )
        if self.shell.get("complete") is not False:
            raise ValueError("delta shell must be explicitly incomplete")
        return self

    @model_serializer(mode="wrap")
    def serialize_delta(self, handler: Any) -> dict[str, Any]:
        value = handler(self)
        if self.control is None:
            value.pop("state_sequence", None)
            value.pop("received_client_sequence", None)
        return value


class ExecutionCommandReceiptMessageDTO(_StrictDTO):
    message_kind: Literal["command_receipt"]
    control_session_number: ControlSessionNumber
    server_sequence: str
    received_client_sequence: str
    emitted_monotonic_ns: str
    receipt: ExecutionCommandReceiptDTO
    result: dict[str, Any] | None

    @model_validator(mode="after")
    def cumulative_receive_watermark(self) -> "ExecutionCommandReceiptMessageDTO":
        _u64_text(self.received_client_sequence, label="received_client_sequence")
        if self.control_session_number != self.receipt.control_session_number or int(
            self.received_client_sequence
        ) < int(self.receipt.client_sequence):
            raise ValueError("receipt must name its session and a covered command")
        return self

    @field_validator("emitted_monotonic_ns")
    @classmethod
    def validate_emitted_time(cls, value: str) -> str:
        return _u64_text(value, label="emitted_monotonic_ns")


class AllowedExecutionCommandDTO(_StrictDTO):
    command_kind: ExecutionCommandKind
    semantic_target: dict[str, Any]
    allowed: bool
    disabled_reason: str | None

    @model_validator(mode="after")
    def exact_disabled_reason(self) -> "AllowedExecutionCommandDTO":
        if self.allowed == (self.disabled_reason is not None):
            raise ValueError(
                "allowed commands omit a disabled reason only when allowed"
            )
        if self.disabled_reason is not None:
            _bounded_nfc(
                self.disabled_reason,
                label="disabled_reason",
                maximum_bytes=1024,
            )
        return self


class ExecutionControlProjectionDTO(_StrictDTO):
    schema_version: Literal["manyforge.execution_control_projection.v3"]
    application_start_id: str
    execution_control_revision: Annotated[int, Field(ge=1, le=MAXIMUM_SAFE_INTEGER)]
    cycle_state: ProgramCycleState
    cycle_generation: Annotated[int, Field(ge=1, le=MAXIMUM_SAFE_INTEGER)]
    program_run_id: Annotated[int, Field(ge=1, le=MAXIMUM_SAFE_INTEGER)] | None
    run_revision: Annotated[int, Field(ge=1, le=MAXIMUM_SAFE_INTEGER)] | None
    allowed_commands: list[AllowedExecutionCommandDTO]
    causal_request_key: Annotated[str, Field(pattern=r"^[0-9a-f]{32}$")] | None
    causal_display: str | None
    current_rejection: dict[str, Any] | None
    current_failure: dict[str, Any] | None
    freshness: ControlFreshnessContextDTO

    @field_validator("application_start_id")
    @classmethod
    def validate_application_start_id(cls, value: str) -> str:
        parse_application_start_id(value)
        return value

    @model_validator(mode="after")
    def exact_shape(self) -> "ExecutionControlProjectionDTO":
        if self.freshness.execution_control_revision != self.execution_control_revision:
            raise ValueError("projection freshness revision differs")
        kinds = [item.command_kind for item in self.allowed_commands]
        if kinds != sorted(kinds) or len(kinds) != len(set(kinds)):
            raise ValueError("allowed_commands must be sorted and unique")
        return self


@dataclass(frozen=True, slots=True)
class ExecutionIngressStamp:
    transport_kind: Literal["rest", "websocket", "ros2", "local"]
    received_server_sequence: int
    received_monotonic_ns: int
    trusted_principal_id: str | None = None
    # Authenticated issue-time expiry in this receiver's monotonic domain.
    # It is never renewed by queue admission or forwarded public timestamps.
    valid_until_monotonic_ns: int | None = None


@dataclass(frozen=True, slots=True)
class ExecutionIngressResult:
    disposition: ExecutionCommandDisposition
    code: str
    execution_control_revision: int
    current_identity: Mapping[str, Any] | None = None
    # The key Headless formed for a command it forwarded to an owner.
    request_key: str | None = None
    # A runner command's row from the runner's reply (OD-214).
    command: Mapping[str, Any] | None = None


def _json_integer(value: int) -> int | str:
    """A JSON integer within the exactly representable range, else text."""

    return value if abs(value) <= MAXIMUM_SAFE_INTEGER else str(value)


class ControlProtocolError(RuntimeError):
    """A typed refusal; ``details`` are its typed facts (JSON-ready)."""

    def __init__(
        self,
        code: str,
        message: str,
        details: Mapping[str, int | str] | None = None,
    ) -> None:
        super().__init__(message)
        self.code = code
        self.details: dict[str, int | str] = dict(details or {})


class ControlFreshnessAuthority:
    """Issue stateless signed contexts against one injected monotonic clock."""

    def __init__(
        self,
        *,
        clock_ns: Callable[[], int] = time.monotonic_ns,
        secret: bytes | None = None,
    ) -> None:
        self._clock_ns = clock_ns
        self._secret = secret or secrets.token_bytes(32)
        if len(self._secret) < 32:
            raise ValueError("freshness signing secret must contain at least 32 bytes")
        self._sequence = 0
        self._lock = Lock()

    @property
    def sequence(self) -> int:
        return self._sequence

    @staticmethod
    def _canonical_claims(
        *,
        execution_control_revision: int,
        issued_server_sequence: int,
        issued_at_ns: int,
        valid_for_ns: int,
    ) -> bytes:
        return json.dumps(
            {
                "execution_control_revision": execution_control_revision,
                "issued_at_ns": str(issued_at_ns),
                "issued_server_sequence": str(issued_server_sequence),
                "valid_for_ns": valid_for_ns,
            },
            ensure_ascii=False,
            separators=(",", ":"),
            sort_keys=True,
        ).encode("utf-8")

    def issue(
        self,
        *,
        execution_control_revision: int,
        valid_for_ns: int = CONTROL_FRESHNESS_VALID_FOR_NS,
    ) -> ControlFreshnessContextDTO:
        if not 1 <= execution_control_revision <= MAXIMUM_SAFE_INTEGER:
            raise ValueError("execution_control_revision is outside its bound")
        if not 1 <= valid_for_ns <= CONTROL_FRESHNESS_VALID_FOR_NS:
            raise ValueError("valid_for_ns exceeds the frozen product profile")
        with self._lock:
            self._sequence += 1
            issued_server_sequence = self._sequence
            issued_at_ns = self._clock_ns()
        if not 0 <= issued_at_ns <= MAXIMUM_U64:
            raise ControlProtocolError(
                "control_monotonic_clock_invalid",
                "backend monotonic clock is outside uint64",
            )
        claims = self._canonical_claims(
            execution_control_revision=execution_control_revision,
            issued_server_sequence=issued_server_sequence,
            issued_at_ns=issued_at_ns,
            valid_for_ns=valid_for_ns,
        )
        signature = hmac.new(self._secret, claims, hashlib.sha256).digest()
        context_id = (
            base64.urlsafe_b64encode(issued_at_ns.to_bytes(8, "big") + signature)
            .decode("ascii")
            .rstrip("=")
        )
        return ControlFreshnessContextDTO(
            context_id=context_id,
            execution_control_revision=execution_control_revision,
            issued_server_sequence=str(issued_server_sequence),
            valid_for_ns=valid_for_ns,
        )

    def validate(
        self,
        context: ControlFreshnessContextDTO,
        *,
        current_control_revision: int,
        received_at_ns: int,
    ) -> int:
        """Admit a context no older than its lifetime when the command arrived.

        ``received_at_ns`` is the moment the backend received the command, on
        this authority's clock: time the backend spends before validating
        never ages the context (OD-240).
        """

        try:
            sequence = int(context.issued_server_sequence)
            token = base64.urlsafe_b64decode(context.context_id + "===")
            issued_at_ns = int.from_bytes(token[:8], "big")
        except (ValueError, TypeError) as error:
            raise ControlProtocolError(
                "control_freshness_invalid",
                "freshness context is malformed",
            ) from error
        claims = self._canonical_claims(
            execution_control_revision=context.execution_control_revision,
            issued_server_sequence=sequence,
            issued_at_ns=issued_at_ns,
            valid_for_ns=context.valid_for_ns,
        )
        expected = hmac.new(self._secret, claims, hashlib.sha256).digest()
        if (
            len(token) != 40
            or int.from_bytes(token[:8], "big") != issued_at_ns
            or not hmac.compare_digest(token[8:], expected)
        ):
            raise ControlProtocolError(
                "control_freshness_invalid",
                "freshness context signature is invalid",
            )
        if context.execution_control_revision != current_control_revision:
            raise ControlProtocolError(
                "control_projection_stale",
                "control revision changed",
                {
                    "expected_execution_control_revision": _json_integer(
                        context.execution_control_revision
                    ),
                    "current_execution_control_revision": _json_integer(
                        current_control_revision
                    ),
                },
            )
        elapsed = received_at_ns - issued_at_ns
        if elapsed < 0 or elapsed > context.valid_for_ns:
            raise ControlProtocolError(
                "control_freshness_expired",
                "freshness context had expired when the command was received",
                {
                    "elapsed_ns": _json_integer(elapsed),
                    "valid_for_ns": _json_integer(context.valid_for_ns),
                },
            )
        return issued_at_ns + context.valid_for_ns


def is_stop_command(kind: ExecutionCommandKind) -> bool:
    return kind in _STOP_KINDS


__all__ = [
    "AllowedExecutionCommandDTO",
    "CONTROL_COLD_COMBINE_NS",
    "CONTROL_FRESHNESS_VALID_FOR_NS",
    "CONTROL_HEARTBEAT_DELAYED_NS",
    "CONTROL_HEARTBEAT_PERIOD_NS",
    "CONTROL_HEARTBEAT_STALE_NS",
    "CONTROL_MAXIMUM_CLIENTS",
    "CONTROL_MAXIMUM_MESSAGES_PER_SECOND",
    "CONTROL_MAXIMUM_MESSAGE_BYTES",
    "CONTROL_MAXIMUM_SNAPSHOT_BYTES",
    "CONTROL_NODE_PROGRESS_PERIOD_NS",
    "CONTROL_PROTOCOL_VERSION",
    "CONTROL_RECEIVED_MONOTONIC_NS_HEADER",
    "ControlClientHelloDTO",
    "ControlClientIncidentDTO",
    "ControlClientIncidentKind",
    "ControlFreshnessAuthority",
    "ControlFreshnessContextDTO",
    "ControlHeartbeatChallengeDTO",
    "ControlHeartbeatEchoDTO",
    "ControlProtocolError",
    "ControlServerHelloDTO",
    "ControlStateAppliedDTO",
    "ControlSemanticStatus",
    "EXECUTION_COMMAND_RECEIPT_SCHEMA",
    "EXECUTION_COMMAND_SCHEMA",
    "EXECUTION_CONTROL_PROJECTION_SCHEMA",
    "ExecutionCommandEnvelopeDTO",
    "ExecutionCommandReceiptDTO",
    "ExecutionCommandRequestDTO",
    "ExecutionCommandReceiptMessageDTO",
    "ExecutionControlProjectionDTO",
    "ExecutionControlCommandDTO",
    "ExecutionControlDeltaDTO",
    "ExecutionControlSnapshotDTO",
    "ExecutionIngressResult",
    "ExecutionIngressStamp",
    "MAXIMUM_U64",
    "ProgramCycleState",
    "STOP_COMMAND_FRAME",
    "is_stop_command",
]
