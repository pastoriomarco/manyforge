"""Independent FastAPI projection over the C++ owner process."""

from __future__ import annotations

import asyncio
from contextlib import asynccontextmanager, suppress
from dataclasses import dataclass
from functools import partial
from typing import Annotated, Any, Callable, Literal, Protocol
import hashlib
import json
import re
import threading
import time
import uuid

from fastapi import (
    BackgroundTasks,
    FastAPI,
    Header,
    HTTPException,
    Path,
    Query,
    Request,
    WebSocket,
    WebSocketDisconnect,
)
from fastapi.exceptions import RequestValidationError
from fastapi.responses import JSONResponse, Response
from starlette.types import ASGIApp, Message, Receive, Scope, Send

from .activity_history import (
    STOP_ROUTE_COMMANDS,
    bind_request_caller,
    caller,
    client_address_text,
    request_caller,
    typed_members,
    unbind_request_caller,
)
from .client import CLIENT_ADDRESS_HEADER, TRANSPORT_HEADER
from .component_model import RunReadinessRequest, rendered_readiness
from .edge_rejections import (
    EdgeRefusal,
    EdgeRejectionWindows,
    record_windows,
    invalid_request_rejection,
    refusal_rejection,
)
from .error_codes import ERROR_TEXT
from .error_http_status import DEFAULT_HTTP_STATUS, HTTP_STATUS
from .error_render import error_members, typed_error
from .execution import ExecutionCommandClient, ExecutionEventPump
from .manager_status_stream import ManagerStatusChanges, ManagerStatusFollower
from .control_dispatch import HeadlessExecutionControlDispatch
from .identity import (
    HISTORY_EVENT_ID_PATTERN,
    RequestKeyInvalid,
    RequestKeyRequired,
    StartIdentityMismatch,
    causal_display,
    identified,
)
from .control_protocol import (
    CONTROL_RECEIVED_MONOTONIC_NS_HEADER,
    ControlProtocolError,
    ExecutionCommandEnvelopeDTO,
    ExecutionCommandRequestDTO,
    is_stop_command,
)
from .control_session import serve_execution_control
from .control_state import (
    ControlStateUnavailableError,
    HeadlessControlStateSource,
    build_control_projection,
)
from .connection_admission import (
    HeadlessConnectionAdmission,
    admitted_connection,
    headless_connection_capacity,
)
from .execution_control import (
    CommandFormer,
    ExecutionControlBusyError,
    ExecutionControlClient,
    ExecutionControlIngress,
    ExecutionStopRunner,
)
from .urgent_link import open_urgent_link
from .versions import software_version, versions
from .manager import ManagerCommandClient
from .request_validation import request_validation_detail
from .scene_change_history import (
    SCENE_CHANGE_EVENT_TYPE,
    ManagerSceneChangeRecorder,
    last_recorded_scene_change,
)
from .history_query import (
    HistorianCaptureRequest,
    HistorianQueryRequest,
    HistorianReadQuery,
    HistorianDiscoveryRequest,
    HistorianDebugRequest,
)
from .models import (
    AcknowledgeAlarmRequest,
    ProgramNodeAttemptBatchRequest,
    ProgramResetOutcomeRequest,
    CommandOutcomeRequest,
    RequestRejectionsRequest,
    ComponentActionRequest,
    ComponentGroupActionRequest,
    RecoveryPreflightConfirmation,
    RecoveryGroupRequest,
    SetOutputRequest,
    SignalRecordingMarkRequest,
    AcknowledgeAllAlarmsRequest,
    ActivationPreparationRequest,
    ProgramReferenceValidationRequest,
    ComponentFrameLookupRequest,
    FullStopIntentRequest,
    RequestContext,
    FramePoseReadRequest,
    IoSignalReadRequest,
    ManagerApplyRequest,
    ManagerApplyAcknowledgementRequest,
    MockIoInputRequest,
    ManagerDeploymentCandidatePreviewRequest,
    AuthoringMutationContext,
    AuthoringMutationSettlementRequest,
    ProgramModelAttemptRequest,
    SkillExpansionRequest,
    ProgramRunStartRequest,
    ProgramSelectionStopRequest,
    ProgramSelectionStartRequest,
    ProgramSelectionResumeRequest,
    ProgramManualHandoverRequest,
    ProgramNodeCorrectionPreviewRequest,
    ProgramHaltDiscardRequest,
    ProgramHaltResumeRequest,
    ProgramScenePreparationRequest,
    ProgramCycleResetRequest,
    CycleRecoveryActionRequest,
    ManualResultStageRequest,
    PersistentKeyValueResetRequest,
    PersistentKeyValueSetRequest,
    PersistentKeyValuesClearRequest,
    RuntimeBlackboardWriteRequest,
    OperationResetRequest,
    OperationIntentRequest,
    PickSequencePlanningRequest,
    PlaceSequencePlanningRequest,
    RuntimeScaleControlRequest,
    RuntimeScaleControlSelectorRequest,
    MAX_RUNTIME_SCALE_SELECTOR_JSON_BYTES,
    decode_runtime_scale_selector_query,
    SceneResourcePoseQuery,
    SceneTransactionRequest,
    StopIntentRequest,
)
from .native import (
    HeadlessApiConfig,
    HeadlessApiError,
    MAX_ACTIVATION_PREPARATION_REQUEST_BYTES,
    MAX_PROGRAM_MODEL_ATTEMPT_BYTES,
    NativeHeadlessCore,
    ViewerModelAsset,
    program_run_details,
    strict_json_object,
)
from .service import HeadlessService, TrustedAttribution, warm_builtin_node_environment
from .program_runner_client import ProgramRunnerClient
from .cell_admission import CellAdmissionClient
from .alarm_attention import OperatorAlarmAttentionPublisher
from .activation_preparer import ActivationPreparer
from .disk_check import (
    EVENT_HISTORY,
    HALT_SOURCE_LABEL as DISK_HALT_SOURCE_LABEL,
    OPERATION_JOURNAL,
    DiskRecordsCheck,
    RecordFolder,
)


_REQUEST_ID_PATTERN = re.compile(r"[^A-Za-z0-9._-]")
# The execution Stop routes: an invalid body on any of them is still a Stop,
# widened by the Kernel from its route (PD-1: Halt stays Halt, the others
# become Stop all).
_EXECUTION_STOP_ROUTES = frozenset(
    {"/api/execution/stops", "/api/execution/stop-all", "/api/execution/halt"}
)
# A Program group Stop whose body is invalid is recognized on the execution
# Stop route of its kind.
_PROGRAM_STOP_ROUTES = {
    "/api/program/runs/{program_run_id}/motion-stop": "/api/execution/stops",
}
_MAXIMUM_SAFE_INTEGER = 9_007_199_254_740_991
_MAXIMUM_SIGNED_64 = 9_223_372_036_854_775_807
_MAXIMUM_ALARM_PAGE = 128
_MAXIMUM_HISTORY_PAGE = 32
ERROR_CATALOG_SCHEMA = "manyforge.error_catalog.v1"
_OBSERVATION_CREDIT_SCHEMA = "manyforge.execution_observation_credit.v2"
SOURCE_MODEL_REFERENCE_NOTE = (
    "The applied cell's source-local model facts, schema "
    "`manyforge.source_model_projection.v4`: `occurrences` (each model "
    "occurrence with its owning `component_id`, coordinates, links and SRDF "
    "facts), `targets` (each component command target with its frames, model "
    "groups and collision bodies) and `components`, one row per component of "
    "the applied Deployment, sorted by `component_id`. A row's `mounted_on` "
    "names the parent `{component_id, interface_id}` the component is mounted "
    "on, or is null. `source.source_content_digest` covers every field except "
    "`source`, so it changes with any of them. A reader that expects an older "
    "schema version refuses this one: reload an open Composer tab after an "
    "upgrade, and retry an assistant draft that was refused as stale. "
    "`GET /api/source-model-context` carries the same projection."
)
_MAXIMUM_OBSERVATION_CREDIT_BYTES = 4_096


def _execution_observation_cursor(message: str) -> dict[str, Any] | None:
    if len(message.encode("utf-8")) > _MAXIMUM_OBSERVATION_CREDIT_BYTES:
        raise ValueError("execution observation credit is oversized")
    value = strict_json_object(
        message,
        label="execution observation credit",
        maximum_bytes=_MAXIMUM_OBSERVATION_CREDIT_BYTES,
    )
    if set(value) != {"last_applied", "schema_version"} or (
        value.get("schema_version") != _OBSERVATION_CREDIT_SCHEMA
    ):
        raise ValueError("execution observation credit has an invalid shape")
    cursor = value.get("last_applied")
    if cursor is None:
        return None
    if (
        not isinstance(cursor, dict)
        or set(cursor) != {"application_start_id", "source_epoch", "source_sequence"}
        or not isinstance(cursor.get("application_start_id"), str)
        or not cursor["application_start_id"]
        or len(cursor["application_start_id"].encode("utf-8")) > 2_048
        or not isinstance(cursor.get("source_epoch"), str)
        or not cursor["source_epoch"]
        or len(cursor["source_epoch"].encode("utf-8")) > 2_048
        or type(cursor.get("source_sequence")) is not int
        or not 0 <= cursor["source_sequence"] <= _MAXIMUM_SAFE_INTEGER
    ):
        raise ValueError("execution observation credit cursor is invalid")
    return dict(cursor)


@dataclass(frozen=True, slots=True)
class TrustedPrincipal:
    principal_id: str
    assurance: str


class TrustedPrincipalAdapter(Protocol):
    """Configured external authentication boundary, never a body-field parser."""

    def resolve(self, request: Request) -> TrustedPrincipal | None: ...


class RequestBodyLimitMiddleware:
    """Bound and replay one request body before downstream JSON decoding."""

    def __init__(
        self,
        app: ASGIApp,
        *,
        maximum_bytes: int,
        path_maximum_bytes: dict[str, int] | None = None,
        error_code: str = "headless_request_body_oversized",
        error_message: str = "request body exceeds the configured byte bound",
        recognized_stop_paths: frozenset[str] = frozenset(),
        on_rejected: Callable[[dict[str, Any]], None] | None = None,
    ) -> None:
        self.app = app
        # Counts a refused body (on the event loop).
        self.on_rejected = on_rejected
        self.maximum_bytes = maximum_bytes
        self.path_maximum_bytes = path_maximum_bytes or {}
        self.error_code = error_code
        self.error_message = error_message
        self.recognized_stop_paths = recognized_stop_paths

    async def __call__(self, scope: Scope, receive: Receive, send: Send) -> None:
        if scope["type"] != "http":
            await self.app(scope, receive, send)
            return
        maximum_bytes = self.path_maximum_bytes.get(
            str(scope.get("path", "")), self.maximum_bytes
        )
        recognized_stop = (
            scope.get("method") == "POST"
            and scope.get("path") in self.recognized_stop_paths
        )

        def mark_malformed(reason: str, *, close_connection: bool) -> None:
            state = scope.setdefault("state", {})
            state["recognized_stop_malformed_reason"] = reason
            if close_connection:
                state["recognized_stop_close_connection"] = True

        headers = dict(scope.get("headers", ()))
        raw_length = headers.get(b"content-length")
        declared_oversized = False
        if raw_length is not None:
            try:
                declared = int(raw_length)
            except ValueError:
                await self._reject(scope, receive, send)
                return
            if declared < 0:
                await self._reject(scope, receive, send)
                return
            if declared > maximum_bytes:
                if not recognized_stop:
                    await self._reject(scope, receive, send)
                    return
                mark_malformed("recognized_stop_body_oversized", close_connection=True)
                declared_oversized = True

        body = bytearray()
        disconnected = False
        if declared_oversized:
            body.extend(b"{}")
        else:
            while True:
                message = await receive()
                if message["type"] == "http.disconnect":
                    disconnected = True
                    break
                if message["type"] != "http.request":
                    continue
                body.extend(message.get("body", b""))
                if len(body) > maximum_bytes:
                    if not recognized_stop:
                        await self._reject(scope, receive, send)
                        return
                    mark_malformed(
                        "recognized_stop_body_oversized", close_connection=True
                    )
                    body.clear()
                    body.extend(b"{}")
                    break
                if not message.get("more_body", False):
                    break

        if recognized_stop and not declared_oversized and not disconnected:
            try:
                strict_json_object(
                    bytes(body).decode("utf-8"), label="recognized Stop request"
                )
            except (HeadlessApiError, UnicodeError):
                mark_malformed(
                    "recognized_stop_payload_invalid", close_connection=False
                )
                body.clear()
                body.extend(b"{}")

        delivered = False

        async def replay_receive() -> Message:
            nonlocal delivered
            if not delivered:
                delivered = True
                if disconnected:
                    return {"type": "http.disconnect"}
                return {
                    "type": "http.request",
                    "body": bytes(body),
                    "more_body": False,
                }
            return await receive()

        await self.app(scope, replay_receive, send)

    async def _reject(self, scope: Scope, receive: Receive, send: Send) -> None:
        if self.on_rejected is not None:
            self.on_rejected({"code": self.error_code, "producer": "headless_api"})
        response = JSONResponse(
            status_code=413,
            content={
                "detail": {
                    "code": self.error_code,
                    "message": self.error_message,
                }
            },
        )
        await response(scope, receive, send)


def _error_status(code: str) -> int:
    """The HTTP status of an error answer carrying `code` (the catalog's
    generated table)."""

    return HTTP_STATUS.get(code, DEFAULT_HTTP_STATUS)


def _conditional_projection(
    request: Request,
    payload: dict[str, Any],
    sources: tuple[dict[str, Any], ...],
    identity: list[Any],
) -> dict[str, Any] | Response:
    """Answer a projection read with a strong ETag and honour If-None-Match.

    ``identity`` holds content digests only (no owner epoch or generation), so
    a restarted Headless serving the same content keeps the same tag and a 304
    stays correct. A source that is not fresh and complete gets no tag: the
    reader then sees the full body and fails closed as before.
    """

    if not all(
        source.get("available") is True
        and source.get("freshness") == "fresh"
        and source.get("known_gaps") == []
        for source in sources
    ):
        return payload
    etag = (
        '"'
        + hashlib.sha256(
            json.dumps(identity, sort_keys=True, separators=(",", ":")).encode()
        ).hexdigest()
        + '"'
    )
    if request.headers.get("if-none-match") == etag:
        return Response(status_code=304, headers={"ETag": etag})
    return JSONResponse(payload, headers={"ETag": etag})


def _trusted_attribution(
    request: Request,
    adapter: TrustedPrincipalAdapter | None,
) -> TrustedAttribution:
    if adapter is None:
        return TrustedAttribution()
    principal = adapter.resolve(request)
    if principal is None:
        return TrustedAttribution()
    if not principal.principal_id or not principal.assurance:
        raise HeadlessApiError(
            "trusted_authentication_adapter_invalid",
            "trusted authentication adapter returned incomplete attribution",
        )
    return TrustedAttribution(principal.principal_id)


def create_app(
    config: HeadlessApiConfig | None = None,
    *,
    service: HeadlessService | None = None,
    trusted_principal_adapter: TrustedPrincipalAdapter | None = None,
) -> FastAPI:
    """Create the headless API without importing or starting Composer."""

    if (config is None) == (service is None):
        raise ValueError("provide exactly one of config or service")
    owns_core = service is None
    event_pump: ExecutionEventPump | None = None
    manager_status_follower: ManagerStatusFollower | None = None
    manager_status_changes = ManagerStatusChanges()
    viewer_pose_sources: Callable[[], tuple[str, str] | None] | None = None
    alarm_attention: OperatorAlarmAttentionPublisher | None = None
    disk_check: DiskRecordsCheck | None = None
    program_runner_client: ProgramRunnerClient | None = None
    if service is None:
        assert config is not None
        # Before serving: never on request threads while robot controllers prepare.
        warm_builtin_node_environment()
        core = NativeHeadlessCore(config)
        # Headless's gateway core: its owner commands, HTTP attribution.
        import manyforge_headless_py

        # The process's one urgent-control link (OD-541): every Stop, the
        # speed override and the disk Halt go on it, through the gateways
        # that share it.
        urgent_link = open_urgent_link(manyforge_headless_py)
        # Two gateways for base's two connect limits: the Manager client's
        # and the execution client's.
        manager = ManagerCommandClient(
            manyforge_headless_py.Gateway(
                str(config.execution_run_root),
                str(config.manager_run_root),
                attribution="http",
                connect_limit_s=config.manager_timeout_seconds,
            )
        )
        execution = ExecutionCommandClient(
            manyforge_headless_py.Gateway(
                str(config.execution_run_root),
                str(config.manager_run_root),
                attribution="http",
                connect_limit_s=config.execution_timeout_seconds,
                urgent=urgent_link,
            ),
            observation_run_root=config.execution_run_root,
        )
        if config.program_runner_socket_root is not None:
            program_runner_client = ProgramRunnerClient(
                config.program_runner_socket_root,
                application_start_id=config.application_start_id,
                timeout_seconds=config.program_runner_timeout_seconds,
            )
        activation_preparer = None
        if config.activation_preparer_path is not None:
            assert config.activation_preparer_capability_root is not None
            assert config.activation_preparer_activation_root is not None
            activation_preparer = ActivationPreparer(
                executable=config.activation_preparer_path,
                capability_root=config.activation_preparer_capability_root,
                activation_root=config.activation_preparer_activation_root,
                runtime_cell_id=config.cell_id,
                timeout_seconds=config.activation_preparer_timeout_seconds,
            )
        service = HeadlessService(
            core,
            manager,
            execution,
            program_runner=program_runner_client,
            cell_admission=CellAdmissionClient(
                config.execution_run_root,
                timeout_seconds=config.execution_timeout_seconds,
            ),
            activation_preparer=activation_preparer,
            application_start_id=config.application_start_id,
            scene_mesh_allowed_roots=config.scene_mesh_allowed_roots,
        )
        # OD-216: the Manager's state from its status stream, followed for the
        # application's lifetime; each change or liveness change wakes the
        # control state, the scene commits waiting for their publication
        # (OD-293) and the viewer pose streams.
        scene_commits_wake = service.manager_status_changed

        def manager_control_changed() -> None:
            control_state_source.notify_cold()
            scene_commits_wake()

        # OD-400: every scene change outside a Program node reaches History
        # from the Manager's stream, on the follower thread; after a restart
        # it goes on after the last change History holds (read once here).
        scene_change_recorder = ManagerSceneChangeRecorder(
            core,
            last_recorded=last_recorded_scene_change(
                lambda before: service.history_export(HistorianQueryRequest(
                    event_types=[SCENE_CHANGE_EVENT_TYPE], limit=32,
                    before_sequence=before,
                ))
            ),
        )
        manager_status_follower = ManagerStatusFollower(
            core,
            config.manager_run_root,
            silence_seconds=config.freshness_milliseconds / 1_000.0,
            on_control_change=manager_control_changed,
            on_history_change=lambda: control_state_source.notify_history(),
            on_viewer_change=manager_status_changes.notify,
            on_disconnect=service.manager_status_disconnected,
            on_scene_change=scene_change_recorder.observe,
        )
        viewer_pose_sources = core.viewer_pose_sources
        event_pump = ExecutionEventPump(
            core,
            # The core's one event follower of this process.
            manyforge_headless_py.ExecutionEvents(
                str(config.execution_run_root), config.application_start_id
            ),
            application_start_id=config.application_start_id,
            poll_seconds=config.execution_event_poll_milliseconds / 1_000.0,
            set_history_room_subscription=core.set_operation_room_subscription,
            action_callers=service.component_action_callers,
        )
        # Its own thread, reading the owner's published projection without the
        # core lock: neither event-pump work nor any core call can delay the
        # Kernel heartbeat. Each publication waits for the Kernel's answer;
        # the Kernel's freshness bound alone judges staleness (OD-307).
        alarm_attention = OperatorAlarmAttentionPublisher(
            core,
            CellAdmissionClient(
                config.execution_run_root,
                timeout_seconds=config.execution_timeout_seconds,
            ),
        )
        if config.disk_free_floor_bytes is not None:
            assert config.disk_free_margin_bytes is not None
            # OD-215: its own thread, Headless's one disk-Halt slot. The Halt
            # goes on the urgent link with the internal transport, as the
            # Manager's Halt for a late execution host; the journal's level
            # comes from the pump.
            disk_halt = ExecutionCommandClient(
                manyforge_headless_py.Gateway(
                    str(config.execution_run_root),
                    None,
                    attribution="internal",
                    connect_limit_s=min(config.execution_timeout_seconds, 1.0),
                    urgent=urgent_link,
                )
            )
            pump = event_pump
            disk_admission = service.admission
            disk_commands = service.command_history
            disk_check = DiskRecordsCheck(
                folders=(
                    RecordFolder(OPERATION_JOURNAL, config.execution_run_root.parent),
                    RecordFolder(EVENT_HISTORY, config.historian_directory),
                ),
                floor_bytes=config.disk_free_floor_bytes,
                margin_bytes=config.disk_free_margin_bytes,
                history_signals=core.history_disk_signals,
                journal_signals=lambda: pump.journal_disk_signals,
                halt=lambda: disk_halt.halt(
                    FullStopIntentRequest(
                        request_context=RequestContext(
                            request_key=disk_admission.mint_key(),
                            source_label=DISK_HALT_SOURCE_LABEL,
                        )
                    ),
                    trusted_principal_id=None,
                ),
                observe_condition=core.observe_disk_records_condition,
                record_halt_failure=lambda outcome, error: disk_commands.finished(
                    "halt", outcome, error, None, {"source_label": DISK_HALT_SOURCE_LABEL}
                ),
            )
    assert service is not None
    # One ``A`` check and one Headless key minter, shared with the service.
    admission = service.admission
    execution_controls = ExecutionControlClient(
        stop=None,
        thread_name_prefix="manyforge_headless_control",
    )
    # The listener's one connection admission (OD-541 (2)) and the Stop
    # workers it sizes (one per admitted connection), both at serve start.
    connection_admission = HeadlessConnectionAdmission()
    stop_workers = ExecutionStopRunner(thread_name_prefix="manyforge_headless_control")
    control_dispatch = HeadlessExecutionControlDispatch(service, admission)
    control_ingress = ExecutionControlIngress(
        projection=control_dispatch.control_cycle,
        dispatch=control_dispatch,
        application_start_id=admission.application_start_id,
        lanes=execution_controls,
        stops=stop_workers,
    )
    program_status = getattr(
        getattr(service, "program_runner", None),
        "subscribe_status",
        None,
    )
    if not callable(program_status):
        program_status = None
    control_state_source = HeadlessControlStateSource(
        service,
        control_ingress,
        program_status=program_status,
        history_watermark=service.core.history_watermark if owns_core else None,
        incident_recorder=getattr(service, "record_client_incident", None),
        # The owned native core raises the ordinary Program-failure alarm from
        # the accepted Run; an injected service keeps the demand-only reader.
        program_failure_observer=(
            service.core.observe_program_failure_condition if owns_core else None
        ),
        # A Reset's end (its row) clears the initial-scene failure (OD-214).
        runner_command_observer=(
            service.observe_runner_commands
            if isinstance(service, HeadlessService)
            else None
        ),
        # OD-457: a released hold's alarm is acknowledged by its releaser.
        release_caller=control_dispatch.release_caller,
    )
    if isinstance(service, HeadlessService):
        service.initial_scene_observer = control_state_source.notify_cold
    if alarm_attention is not None:
        # Alarm projections carry the Kernel-held attention copy; a change of
        # it republishes them (Composer enables Run only once the Kernel
        # holds a reconciled projection of the active configuration).
        service.kernel_attention_source = alarm_attention.kernel_held_attention
        alarm_attention.set_kernel_held_observer(control_state_source.notify_cold)
    if event_pump is not None:
        def execution_changed() -> None:
            service.execution_status_changed(disconnected=event_pump.last_error is not None)
            control_state_source.notify_cold()

        event_pump.set_change_observer(execution_changed)
        event_pump.set_settled_observer(control_state_source.notify_motion_settled)
        event_pump.set_progress_observer(control_state_source.notify_operation_progress)
        event_pump.set_global_rules_observer(control_state_source.notify_global_rules)
    def ingress_busy(error: ExecutionControlBusyError) -> HeadlessApiError:
        return HeadlessApiError(
            "execution_control_ingress_busy",
            str(error),
            details={
                "lane": error.lane.value,
                "maximum_admitted": error.maximum_admitted,
            },
        )

    async def control_call(callback, *, stop_on: Request | None = None):
        """``stop_on``: the request of a Stop, run on the Stop workers with its
        connection's slot; otherwise the ordinary lane."""

        if stop_on is not None:
            return await stop_workers.run(
                callback, connection=admitted_connection(stop_on.scope)
            )
        try:
            return await execution_controls.ordinary(callback)
        except ExecutionControlBusyError as error:
            raise ingress_busy(error) from error

    async def json_control_call(callback) -> JSONResponse:
        """Run and encode one JSON-native result inside its bounded lane."""

        return await control_call(lambda: JSONResponse(content=callback()))

    def start_identity(value: str | None) -> None:
        """The one ``A`` check of a request naming a start-minted value."""

        try:
            admission.start_identity(value)
        except StartIdentityMismatch as mismatch:
            raise EdgeRefusal(
                mismatch.code,
                "the request names a value of another application start",
            ) from mismatch

    def read_start_identity(value: str | None, unknown: Exception) -> None:
        """A read naming a value of another start answers as an unknown id."""

        if value is None:
            start_identity(value)
        if value != admission.application_start_id:
            raise unknown

    def history_start_identity(query: Any) -> None:
        """A History query naming no start means the current one for its
        numbers, so a display form's 4-hex prefix must be the current start's;
        an earlier start is named by ``application_start_id`` or a full form.
        """

        full, prefixes = query.start_identities()
        current = admission.application_start_id
        if not full and any(prefix != current[:4] for prefix in prefixes):
            raise HeadlessApiError(
                "historian_query_invalid",
                "a display form names another application start; name that start "
                "with application_start_id or use the full form",
            )

    def shown(reply: dict[str, Any]) -> dict[str, Any]:
        """A reply naming an id carries ``A`` and its display (1.5)."""

        return identified(reply, admission.application_start_id)

    def http_key(raw: str | None) -> str:
        try:
            return admission.http_key(raw, stop=False)
        except RequestKeyRequired as error:
            raise EdgeRefusal(
                "request_key_required",
                "an effectful request must carry its request_key",
            ) from error
        except RequestKeyInvalid as error:
            raise EdgeRefusal(
                "request_key_invalid",
                "request_key must be exactly 32 hex characters",
            ) from error

    def admitted(body: Any, *, start_value: bool = True) -> Any:
        """Check ``A`` and form the key of one effectful HTTP request.

        The returned copy carries the formed key; ``A`` is never
        serialized downstream: nothing there compares it (contract 1.6).
        """

        if start_value:
            start_identity(body.application_start_id)
        context = getattr(body, "request_context", None)
        if context is not None:
            return body.model_copy(
                update={
                    "request_context": context.model_copy(
                        update={"request_key": http_key(context.request_key)}
                    ),
                }
            )
        return body.model_copy(
            update={
                "request_key": http_key(body.request_key),
            }
        )

    def command_payload(body: Any) -> dict[str, Any]:
        """The command payload of a REST route, with the ``A`` it carries.

        ``application_start_id`` is never serialized by the models; the
        dispatch checks it once and drops it.
        """

        return {
            **body.model_dump(mode="json"),
            "application_start_id": body.application_start_id,
        }

    def preview_admitted(body: Any) -> Any:
        """Check ``A`` of an effect-free request; a client key is used when
        given, otherwise Headless gives the request its own key."""

        start_identity(body.application_start_id)
        raw = body.request_context.request_key
        key = admission.mint_key() if raw is None else http_key(raw)
        return body.model_copy(
            update={
                "request_context": body.request_context.model_copy(
                    update={"request_key": key}
                ),
            }
        )

    def plan_admitted(body: Any) -> Any:
        """Each phase of a pick/place plan is checked and keyed as its own request."""

        return body.model_copy(
            update={
                name: admitted(getattr(body, name))
                for name in (
                    "approach_operation",
                    "descend_operation",
                    "tool_operation",
                    "retreat_operation",
                )
            }
        )

    async def submit_rest_command(
        command: ExecutionCommandRequestDTO | CommandFormer,
        transport_request: Request,
        received_monotonic_ns: int | None = None,
        *,
        recorded: Callable[[], ExecutionCommandRequestDTO] | None = None,
    ):
        """Submit one REST command; its History row once it is answered
        (``record_activity`` never waits). A named route's ordinary command
        is a former (decision 129) and ``recorded`` names its History
        request."""

        formed = not isinstance(command, ExecutionCommandRequestDTO)
        attribution = _trusted_attribution(transport_request, trusted_principal_adapter)
        try:
            submission = await control_ingress.submit(
                command,
                transport_kind="rest",
                trusted_principal_id=attribution.principal_id,
                received_monotonic_ns=received_monotonic_ns,
                connection=admitted_connection(transport_request.scope),
            )
        except Exception as error:
            refusal = (
                ingress_busy(error)
                if formed and isinstance(error, ExecutionControlBusyError) else error
            )
            service.command_history.control_command(
                recorded() if recorded else command,
                error=refusal,
                principal_id=attribution.principal_id,
            )
            if refusal is not error:
                raise refusal from error
            raise
        service.command_history.control_command(
            recorded() if recorded else command,
            receipt=submission.receipt,
            result=submission.result,
            principal_id=attribution.principal_id,
        )
        return submission

    async def rest_execution_command(
        *,
        command_kind: str,
        payload: dict[str, Any],
        request_context: Any,
        transport_request: Request,
        rejection_as_result: bool = False,
    ) -> dict[str, Any]:
        """Adapt a named REST route to the one semantic command ingress.

        ``rejection_as_result`` returns an ingress rejection (refused before
        the owner was called) as an ``ok: false`` reply instead of raising.
        """

        envelope = {
            "schema_version": "manyforge.execution_command.v2",
            "command_kind": command_kind,
            "source_label": request_context.source_label,
            "control_session_number": None,
            "client_sequence": None,
        }

        def request_with(freshness: Any) -> ExecutionCommandRequestDTO:
            # The payload keeps the client's key and ``A``: the dispatch
            # checks ``A`` and forms the key once, for every session-less
            # command.
            return ExecutionCommandRequestDTO.model_validate(
                {
                    "command_envelope": {
                        **envelope,
                        "freshness": freshness.model_dump(mode="json"),
                        "expected_execution_control_revision": (
                            freshness.execution_control_revision
                        ),
                    },
                    "payload": dict(payload),
                }
            )

        if is_stop_command(command_kind):
            # Stop must reach its reserved lane without waiting on an owner
            # projection. Its freshness is never validated; these envelope
            # fields grant no authority.
            submission = await submit_rest_command(
                request_with(control_ingress.freshness_for(1)), transport_request
            )
        else:
            # Formed in its lane job from the command's one Program status
            # read and the one freshness context issued from it (W5, decision
            # 129).
            requests: list[ExecutionCommandRequestDTO] = []

            def form(freshness: Any) -> ExecutionCommandRequestDTO:
                requests.append(request_with(freshness))
                return requests[0]

            def recorded() -> ExecutionCommandRequestDTO:
                # Before it was formed (its read failed), History gets a
                # stand-in without a freshness stamp: History reads only the
                # kind, source label, session, sequence and payload.
                return requests[0] if requests else ExecutionCommandRequestDTO.model_construct(
                    command_envelope=ExecutionCommandEnvelopeDTO.model_construct(**envelope),
                    payload=dict(payload),
                )

            submission = await submit_rest_command(
                form, transport_request, recorded=recorded
            )
        control_state_source.notify_control()
        if submission.receipt.disposition == "rejected" and not (
            isinstance(submission.result, dict) and submission.result.get("ok") is False
        ):
            if rejection_as_result:
                return {
                    "ok": False,
                    "error": {"code": submission.receipt.code},
                    "ingress_rejected": True,
                }
            raise HeadlessApiError(
                submission.receipt.code,
                "execution command was rejected by its current owner",
            )
        return {} if submission.result is None else shown(dict(submission.result))

    # The requests refused before any owner, counted per client in one-minute
    # windows while the application runs (event loop only).
    edge_windows: EdgeRejectionWindows | None = None

    def edge_rejected(source: str | None, rejection: Any) -> None:
        if edge_windows is not None:
            edge_windows.rejected(source, rejection)

    def request_rejected(rejection: dict[str, Any]) -> None:
        """One rejection of the request being served."""

        edge_rejected(request_caller().get("client_address"), rejection)

    @asynccontextmanager
    async def lifespan(_app: FastAPI):
        nonlocal edge_windows
        # OD-541 (2), C16: the connection limit from the descriptor budget
        # once every standing descriptor is open (the listener opens after
        # this); none left refuses the start.
        # W2-STOP-3: the urgent link's send capacity is not checked against
        # (limit + 2) largest urgent frames (C17); see the lane report.
        connection_admission.configure(headless_connection_capacity())
        stop_workers.configure(connection_admission.limit)
        edge_windows = EdgeRejectionWindows(
            connection_admission.limit, partial(record_windows, service.core)
        )
        connection_admission.refused_observer = lambda address, rejection: edge_rejected(
            client_address_text(address), rejection
        )
        if manager_status_follower is not None:
            manager_status_follower.start()
        if event_pump is not None:
            event_pump.start()
        if alarm_attention is not None:
            alarm_attention.start()
        if disk_check is not None:
            disk_check.start()
        try:
            if owns_core:
                # Application-lifetime demand on the one Program reader, so the
                # Program-failure condition is followed with no browser connected.
                await control_state_source.start_program_demand()
            yield
        finally:
            try:
                # The open window's counts, while History still takes them.
                connection_admission.refused_observer = None
                edge_windows.close()
                edge_windows = None
                # Stop following Applies before their owners' clients close.
                service.close()
                await control_state_source.close()
                if owns_core:
                    try:
                        try:
                            if disk_check is not None:
                                disk_check.shutdown()
                            if alarm_attention is not None:
                                alarm_attention.shutdown()
                        finally:
                            try:
                                if event_pump is not None:
                                    event_pump.shutdown()
                            finally:
                                if manager_status_follower is not None:
                                    manager_status_follower.shutdown()
                    finally:
                        try:
                            if program_runner_client is not None:
                                program_runner_client.close()
                        finally:
                            service.core.shutdown()
            finally:
                control_ingress.close()
                execution_controls.close()
                stop_workers.close()

    app = FastAPI(
        title="ManyForge Headless Runtime API",
        version=software_version(),
        lifespan=lifespan,
    )
    # The listener admits connections through it (cli.py, admitted_protocols).
    app.state.connection_admission = connection_admission
    maximum_body = (
        config.maximum_request_body_bytes if config is not None else 1024 * 1024
    )
    app.add_middleware(
        RequestBodyLimitMiddleware,
        maximum_bytes=maximum_body,
        path_maximum_bytes={
            "/api/activation-preparations": (
                MAX_ACTIVATION_PREPARATION_REQUEST_BYTES
            ),
            # The same candidate inputs (Deployment, model sources, Program);
            # the preparer applies this bound to them again.
            "/api/program/reference-validation": (
                MAX_ACTIVATION_PREPARATION_REQUEST_BYTES
            ),
            "/api/program/model-attempts": MAX_PROGRAM_MODEL_ATTEMPT_BYTES,
        },
        recognized_stop_paths=_EXECUTION_STOP_ROUTES,
        on_rejected=request_rejected,
    )

    @app.middleware("http")
    async def request_identity(request: Request, call_next):
        raw_id = request.headers.get("x-request-id", "")
        request_id = _REQUEST_ID_PATTERN.sub("", raw_id)[:64]
        request.state.request_id = request_id or uuid.uuid4().hex[:16]
        # The caller History records and owner commands built while serving
        # it name; the Composer MCP adapter marks its in-process requests,
        # and Composer forwards the client's address (else the peer is it).
        token = bind_request_caller(
            request.state.request_id,
            "mcp" if request.headers.get(TRANSPORT_HEADER) == "mcp" else "http",
            request.headers.get(CLIENT_ADDRESS_HEADER)
            or (request.client.host if request.client else None),
        )
        try:
            response = await call_next(request)
        finally:
            unbind_request_caller(token)
        response.headers["X-Request-ID"] = request.state.request_id
        return response

    @app.exception_handler(HeadlessApiError)
    async def headless_error_handler(
        request: Request,
        error: HeadlessApiError,
    ) -> JSONResponse:
        # The typed error as carriers pass it (code, reason, details,
        # producer, cause, external text, reference; OD-547) and the text
        # REST keeps (C19).
        if isinstance(error, EdgeRefusal) and error.reference is None:
            request_rejected(refusal_rejection(error))
        detail = {
            **error_members(typed_error(error)),
            "message": str(error),
            "request_id": getattr(request.state, "request_id", None),
        }
        return JSONResponse(status_code=_error_status(error.code), content={"detail": detail})

    @app.exception_handler(Exception)
    async def internal_error_handler(
        request: Request,
        error: Exception,
    ) -> JSONResponse:
        # An uncaught failure still answers with the typed carrier, never an
        # anonymous 500 body.
        return JSONResponse(
            status_code=500,
            content={
                "detail": {
                    "code": "headless_api_internal_failure",
                    "details": {},
                    "message": str(error) or type(error).__name__,
                    "producer": "headless_api",
                    "request_id": getattr(request.state, "request_id", None),
                }
            },
        )

    @app.exception_handler(ControlProtocolError)
    async def control_protocol_error_handler(
        request: Request,
        error: ControlProtocolError,
    ) -> JSONResponse:
        return JSONResponse(
            status_code=409,
            content={
                "detail": {
                    "code": error.code,
                    "details": error.details,
                    "message": str(error),
                    "producer": "headless_api",
                    "request_id": getattr(request.state, "request_id", None),
                }
            },
        )

    async def recognized_malformed_stop(
        request: Request,
        recognized_route: str,
        source_label: str | None = None,
    ) -> Response:
        """An invalid Stop request is still a Stop, recognized on its route.

        ``source_label`` is the caller's label where the body was validated.
        """

        reason = getattr(
            request.state,
            "recognized_stop_malformed_reason",
            "recognized_stop_payload_invalid",
        )
        request_key = admission.mint_key()
        attribution = _trusted_attribution(
            request,
            trusted_principal_adapter,
        )
        try:
            response = execution_response(
                await control_call(
                    lambda: service.execution_recognized_stop(
                        request_key=request_key,
                        recognized_route=recognized_route,
                        reason=reason,
                        source_label=source_label,
                        attribution=attribution,
                    ),
                    stop_on=request,
                )
            )
        except HeadlessApiError as execution_error:
            response = await headless_error_handler(
                request,
                execution_error,
            )
            # A refused Stop's row, once its answer is formed: its typed
            # error whole (OD-547 (1)).
            service.command_history.finished(
                STOP_ROUTE_COMMANDS[recognized_route],
                "refused",
                typed_members(execution_error),
                {"recognized_route": recognized_route, "reason": reason},
                caller(
                    request_key=request_key,
                    source_label=source_label,
                    principal_id=attribution.principal_id,
                ),
            )
        if getattr(request.state, "recognized_stop_close_connection", False):
            response.headers["Connection"] = "close"
        return response

    @app.exception_handler(RequestValidationError)
    async def request_validation_handler(
        request: Request,
        error: RequestValidationError,
    ) -> Response:
        route = getattr(request.scope.get("route"), "path", None)
        recognized_route = (
            request.url.path
            if request.url.path in _EXECUTION_STOP_ROUTES
            else _PROGRAM_STOP_ROUTES.get(route)
        )
        if request.method == "POST" and recognized_route is not None:
            return await recognized_malformed_stop(request, recognized_route)
        detail = request_validation_detail(
            error.errors(),
            producer="headless_api",
            request_id=getattr(request.state, "request_id", None),
        )
        request_rejected(invalid_request_rejection(
            detail["code"], detail["producer"], detail["message"]
        ))
        return JSONResponse(status_code=422, content={"detail": detail})

    @app.get("/api/health")
    def health() -> dict[str, Any]:
        return service.health()

    @app.get("/api/runtime")
    def runtime() -> dict[str, Any]:
        return service.runtime()

    # Component model v2. ------------------

    @app.get("/api/components")
    def components() -> list[Any]:
        """Every ComponentState, in cell order."""
        return service.components()

    @app.post("/api/components/actions", status_code=202)
    def component_group_action(body: ComponentGroupActionRequest) -> dict[str, Any]:
        """One action on several components, one at a time in cell order."""
        return service.component_actions(body.action, body.component_ids)

    @app.post("/api/components/{component_id}/actions", status_code=202)
    def component_action(
        component_id: Annotated[str, Path(min_length=1, max_length=256)],
        body: ComponentActionRequest,
    ) -> dict[str, Any]:
        """Accepted action; its result arrives in `last_action`."""
        return service.component_action(component_id, body.action)

    @app.get("/api/components/{component_id}/recover-enable/preflight")
    def component_recovery_preflight(component_id: Annotated[str, Path(min_length=1, max_length=256)]) -> dict[str, Any]:
        return service.component_recovery_preflight(component_id)

    @app.post("/api/components/{component_id}/recover-enable", status_code=202)
    def component_recover_enable(
        component_id: Annotated[str, Path(min_length=1, max_length=256)], body: RecoveryPreflightConfirmation,
    ) -> dict[str, Any]:
        start_identity(body.application_start_id)
        return service.component_recover_enable(
            component_id,
            body.model_dump(mode="json"),
        )

    @app.post("/api/components/recover-enable", status_code=202)
    def component_recover_enable_group(body: RecoveryGroupRequest) -> dict[str, Any]:
        start_identity(body.application_start_id)
        return service.component_recover_enable_group(body.model_dump(mode="json")["targets"])

    @app.get("/api/cell/latch")
    def cell_latch() -> dict[str, Any]:
        return service.cell_latch()

    @app.get("/api/execution/global-rules")
    def global_rules() -> dict[str, Any]:
        """Every global interrupt rule's state: the control shell's
        `global_rules` (null until the rule catalogue is known)."""
        return {
            "schema_version": "manyforge.global_rules.v1",
            "global_rules": control_state_source.pump_fact("global_rules"),
        }

    @app.get("/api/execution/operation-progress")
    def operation_progress() -> dict[str, Any]:
        """The executing manual operations' progress: the control shell's
        `operation_progress` (latest only; empty when none executes)."""
        return {
            "schema_version": "manyforge.operation_progress.v1",
            "operation_progress": control_state_source.pump_fact("operation_progress"),
        }

    @app.get("/api/versions")
    def running_versions() -> dict[str, Any]:
        """The running software version and the image's build facts."""
        return versions()

    @app.get("/api/error-catalog")
    def error_catalog() -> dict[str, Any]:
        """Every catalog text (code, reason or event token) with its compact
        and full text: what Composer renders, for any other client."""
        return {
            "schema_version": ERROR_CATALOG_SCHEMA,
            "rows": [
                {"code": code, "compact": compact, "full": full}
                for code, (compact, full) in sorted(ERROR_TEXT.items())
            ],
        }

    @app.get("/api/io")
    def io_signals() -> list[Any]:
        """Every SignalSample."""
        return service.io_signals()

    @app.post("/api/io/{signal_id:path}/set")
    def set_io_output(
        signal_id: Annotated[str, Path(min_length=1, max_length=256)],
        body: SetOutputRequest,
    ) -> dict[str, Any]:
        """One output write; returns SetOutputResult."""
        return service.set_io_output(signal_id, body.value)

    @app.get("/api/program/readiness")
    def program_readiness() -> dict[str, Any]:
        """RunReadiness: can_execute, can_resume, blocked_reasons; the
        Manager's, from its own inputs (S1.10, M3)."""
        return rendered_readiness(service.manager.run_start_read("run_readiness"))

    @app.post("/api/program/readiness")
    def program_runner_readiness(body: RunReadinessRequest) -> dict[str, Any]:
        """RunReadiness for the Program runner, from its own cycle facts."""
        return service.run_readiness(body.program_cycle.model_dump())

    @app.get("/api/cell/authoring-admission")
    def authoring_admission() -> dict[str, Any]:
        return service.authoring_admission()

    @app.post("/api/program/authoring-transactions")
    def acquire_authoring_transaction(
        body: AuthoringMutationContext,
    ) -> dict[str, Any]:
        claim = service.acquire_authoring_mutation(admitted(body))
        control_state_source.notify_cold()
        return {"claim": claim}

    @app.post("/api/program/authoring-transactions/settle")
    def settle_authoring_transaction(
        body: AuthoringMutationSettlementRequest,
    ) -> dict[str, Any]:
        admission = service.settle_authoring_mutation(admitted(body))
        control_state_source.notify_cold()
        return {"admission": admission}

    @app.get("/api/manager/status")
    def manager_status() -> dict[str, Any]:
        return service.manager_status()

    @app.get("/api/manager/graph")
    def manager_graph() -> dict[str, Any]:
        return service.manager_graph()

    @app.get("/api/manager/diff")
    def manager_diff() -> dict[str, Any]:
        return service.manager_diff()

    @app.get("/api/node-environment")
    def node_environment(request: Request) -> dict[str, Any]:
        projection = service.node_environment()
        # The Runner join rewrites ``availability`` outside the core digest.
        return _conditional_projection(
            request,
            projection,
            (projection["source"],),
            [projection["source"]["source_content_digest"], projection["availability"]],
        )

    @app.get("/api/skills")
    def skills() -> dict[str, Any]:
        return service.skills()

    @app.post("/api/skills/expand")
    def expand_skill(body: SkillExpansionRequest) -> dict[str, Any]:
        return service.expand_skill(body)

    @app.get(
        "/api/source-model",
        openapi_extra={"x-manyforge-reference-note": SOURCE_MODEL_REFERENCE_NOTE},
    )
    def source_model() -> dict[str, Any]:
        return service.source_model()

    @app.get("/api/source-model-context")
    def source_model_context() -> dict[str, Any]:
        return service.source_model_context()

    @app.get("/api/site-settings")
    def site_settings() -> dict[str, Any]:
        return service.site_settings()

    @app.get("/api/program/applied")
    def program_applied() -> dict[str, Any]:
        return service.program_applied()

    @app.get("/api/program/applied/status")
    def program_applied_status() -> dict[str, Any]:
        return service.program_applied_status()

    @app.get("/api/program/committed-activation")
    def program_committed_activation() -> dict[str, Any]:
        return service.committed_scenario_activation()

    @app.post("/api/program/model-attempts")
    def program_model_attempt(
        request: ProgramModelAttemptRequest,
    ) -> dict[str, Any]:
        start_identity(request.application_start_id)
        return service.program_model_attempt(request)

    @app.post("/api/program/node-attempts")
    def program_node_attempts(request: ProgramNodeAttemptBatchRequest) -> dict[str, Any]:
        """Finished Program node attempts from the Program Runner, recorded
        in History as `program_node_attempt_finished` (OD-375)."""
        start_identity(request.application_start_id)
        return service.record_program_node_attempts(request)

    @app.get("/api/program/diagnostics/health")
    def program_diagnostic_health() -> dict[str, Any]:
        return service.program_diagnostic_health()

    @app.get("/api/program/runs")
    def program_runs(
        active_only: bool = False,
        limit: Annotated[int, Query(ge=1, le=4_096)] = 128,
    ) -> dict[str, Any]:
        return service.program_runs(active_only=active_only, limit=limit)

    @app.post("/api/program/runs")
    async def program_run_start(
        body: ProgramRunStartRequest,
        request: Request,
    ) -> dict[str, Any]:
        return await rest_execution_command(
            command_kind="program_run",
            payload=command_payload(body),
            request_context=body,
            transport_request=request,
        )

    @app.post("/api/program/scene-preparations")
    async def program_scene_prepare(
        request: ProgramScenePreparationRequest,
    ) -> dict[str, Any]:
        # The client's key is required (Q8) but each forwarded attempt gets
        # its own Headless key (BS 11.6), so the formed key is not passed on.
        request = admitted(request)
        return await json_control_call(lambda: service.program_scene_prepare(request))

    @app.get("/api/program/runs/{program_run_id}/node-attempts/{node_attempt_id}/inputs")
    def node_attempt_inputs(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        node_attempt_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        application_start_id: Annotated[
            str | None,
            Query(min_length=16, max_length=16, pattern=r"^[0-9a-f]*[1-9a-f][0-9a-f]*$"),
        ] = None,
    ) -> dict[str, Any]:
        return service.node_attempt_inputs(
            program_run_id, node_attempt_id, application_start_id or admission.application_start_id
        )

    @app.get("/api/program/runs/{program_run_id}")
    def program_run_read(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        application_start_id: Annotated[str | None, Query(max_length=16)] = None,
    ) -> dict[str, Any]:
        read_start_identity(
            application_start_id,
            HeadlessApiError(
                "program_run_not_found", "Program run is not known", details=program_run_details(),
            ),
        )
        return shown(service.program_run_read(program_run_id))

    @app.post("/api/program/runs/{program_run_id}/motion-stop")
    async def program_run_motion_stop(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        body: ProgramSelectionStopRequest,
        request: Request,
    ) -> dict[str, Any]:
        if body.program_run_id != program_run_id:
            # Path and body name different runs: an invalid Stop, so Stop all.
            return await recognized_malformed_stop(  # type: ignore[return-value]
                request,
                _PROGRAM_STOP_ROUTES["/api/program/runs/{program_run_id}/motion-stop"],
                body.source_label,
            )
        # The gateway takes the Stop on the urgent link and answers with the
        # full ProgramSelectionAccepted read from the ordinary lane (OD-541
        # amendment (a)).
        return await rest_execution_command(
            command_kind="program_motion_stop",
            payload=command_payload(body),
            request_context=body,
            transport_request=request,
        )

    @app.post("/api/program/runs/{program_run_id}/resume-motion")
    async def program_run_motion_resume(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        body: ProgramSelectionResumeRequest,
        request: Request,
    ) -> dict[str, Any]:
        if body.program_run_id != program_run_id:
            raise HeadlessApiError(
                "program_run_path_invalid",
                "Program-run identity in path and body must match",
            )
        return await rest_execution_command(
            command_kind="program_motion_resume",
            payload=command_payload(body),
            request_context=body,
            transport_request=request,
        )

    @app.post("/api/program/runs/{program_run_id}/motion-start")
    async def program_run_motion_start(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        body: ProgramSelectionStartRequest,
        request: Request,
    ) -> dict[str, Any]:
        if body.program_run_id != program_run_id:
            raise HeadlessApiError(
                "program_run_path_invalid",
                "Program-run identity in path and body must match",
            )
        return await rest_execution_command(
            command_kind="program_motion_start",
            payload=command_payload(body),
            request_context=body,
            transport_request=request,
        )

    @app.post("/api/program/runs/{program_run_id}/manual-handover")
    async def program_run_manual_handover(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        body: ProgramManualHandoverRequest,
        request: Request,
    ) -> dict[str, Any]:
        """Retire exact held tasks through the Program owner, without releasing holds."""
        if body.program_run_id != program_run_id:
            raise HeadlessApiError(
                "program_run_path_invalid",
                "Program-run identity in path and body must match",
            )
        return await rest_execution_command(
            command_kind="program_manual_handover",
            payload=command_payload(body),
            request_context=body,
            transport_request=request,
        )

    @app.post("/api/program/runs/{program_run_id}/resume-halt")
    async def program_run_resume_halt(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        body: ProgramHaltResumeRequest,
        request: Request,
    ) -> dict[str, Any]:
        if body.program_run_id != program_run_id:
            raise HeadlessApiError(
                "program_run_path_invalid",
                "Program-run identity in path and body must match",
            )
        return await rest_execution_command(
            command_kind="program_resume_halt",
            payload=command_payload(body),
            request_context=body,
            transport_request=request,
        )

    @app.post("/api/program/runs/{program_run_id}/reset")
    async def program_run_discard_halt(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        body: ProgramHaltDiscardRequest,
        request: Request,
    ) -> dict[str, Any]:
        if body.program_run_id != program_run_id:
            raise HeadlessApiError(
                "program_run_path_invalid",
                "Program-run identity in path and body must match",
            )
        return await rest_execution_command(
            command_kind="program_discard_halt",
            payload=command_payload(body),
            request_context=body,
            transport_request=request,
        )

    @app.get("/api/cycle/status")
    def program_cycle_status() -> dict[str, Any]:
        status = service.program_cycle_status(include_scene_clear=True)
        # Headless adds the display of the causal key (1.16.2).
        return {
            **status,
            "causal_display": causal_display(
                admission.application_start_id, status.get("causal_request_key")
            ),
        }

    @app.get("/api/control/state")
    def execution_control_projection() -> dict[str, Any]:
        cycle = service.program_cycle_status()
        return build_control_projection(cycle, control_ingress).model_dump(mode="json")

    @app.post("/api/control/commands")
    async def execution_control_command(
        body: ExecutionCommandRequestDTO,
        request: Request,
        # Set by Composer only: an internal hop, not part of the public API.
        received_monotonic_ns: Annotated[
            int | None,
            Header(
                alias=CONTROL_RECEIVED_MONOTONIC_NS_HEADER,
                ge=0,
                include_in_schema=False,
            ),
        ] = None,
    ) -> JSONResponse:
        submission = await submit_rest_command(body, request, received_monotonic_ns)
        control_state_source.notify_control()
        return JSONResponse(
            content={
                "receipt": submission.receipt.model_dump(mode="json"),
                "result": submission.result,
            }
        )

    @app.websocket("/ws/control")
    async def execution_control_websocket(websocket: WebSocket) -> None:
        await serve_execution_control(
            websocket,
            control_state_source,
            control_ingress,
            command_history=service.command_history,
            rejected=edge_rejected,
        )

    @app.get("/api/control/diagnostics")
    async def execution_control_diagnostics() -> dict[str, Any]:
        return control_state_source.diagnostics()

    @app.post("/api/program/cycle/reset")
    async def program_cycle_reset(
        body: ProgramCycleResetRequest,
        request: Request,
    ) -> dict[str, Any]:
        return await rest_execution_command(
            command_kind="program_reset",
            payload=command_payload(body),
            request_context=body,
            transport_request=request,
        )

    @app.get("/api/program/runs/{program_run_id}/runtime-controls")
    def program_runtime_controls(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        application_start_id: Annotated[str | None, Query(max_length=16)] = None,
    ) -> dict[str, Any]:
        read_start_identity(
            application_start_id,
            HeadlessApiError(
                "program_run_not_found", "Program run is not known", details=program_run_details(),
            ),
        )
        return shown(service.program_runtime_controls(program_run_id))

    @app.post("/api/program/runs/{program_run_id}/node-correction-previews")
    def program_node_correction_preview(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        body: ProgramNodeCorrectionPreviewRequest,
        request: Request,
    ) -> dict[str, Any]:
        """Advisory native preview of one held motion node; not a command."""
        if body.program_run_id != program_run_id:
            raise HeadlessApiError(
                "program_run_path_invalid",
                "Program-run identity in path and body must match",
            )
        start_identity(body.application_start_id)
        # A preview has no effect: a client key is used when given, else
        # Headless gives the preview its own key.
        key = admission.mint_key() if body.request_key is None else http_key(body.request_key)
        return shown(
            service.program_node_correction_preview(
                program_run_id,
                body.model_copy(update={"request_key": key}),
                _trusted_attribution(request, trusted_principal_adapter),
            )
        )

    def require_control_path(program_run_id: int, request: Any) -> None:
        if request.program_run_id != program_run_id:
            raise HeadlessApiError(
                "program_run_path_invalid",
                "Program-run identity in path and body must match",
            )

    @app.get("/api/program/runs/{program_run_id}/blackboard-values")
    def program_runtime_blackboard_values(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        application_start_id: Annotated[str | None, Query(max_length=16)] = None,
    ) -> dict[str, Any]:
        """Read-only: the run's declared keys with their current values."""
        read_start_identity(
            application_start_id,
            HeadlessApiError(
                "program_run_not_found", "Program run is not known", details=program_run_details(),
            ),
        )
        return shown(service.program_runtime_blackboard_values(program_run_id))

    @app.post("/api/program/runs/{program_run_id}/blackboard-values")
    async def write_runtime_blackboard(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        body: RuntimeBlackboardWriteRequest,
        request: Request,
    ) -> dict[str, Any]:
        require_control_path(program_run_id, body)
        return await rest_execution_command(
            command_kind="program_runtime_blackboard_write",
            payload=command_payload(body),
            request_context=body,
            transport_request=request,
        )

    # Persistent blackboard values are state of the Applied Scenario project,
    # kept by the Program runner; editing them is a value edit, not an
    # execution command. An edit names the project folder the operator saw.
    @app.get("/api/program/persistent-values")
    def program_persistent_values() -> dict[str, Any]:
        return service.program_persistent_values()

    @app.post("/api/program/persistent-values")
    def set_program_persistent_value(
        body: PersistentKeyValueSetRequest,
    ) -> dict[str, Any]:
        return service.program_persistent_value_action(
            "set", admitted(body, start_value=body.program_run_id is not None)
        )

    @app.post("/api/program/persistent-values/reset")
    def reset_program_persistent_value(
        body: PersistentKeyValueResetRequest,
    ) -> dict[str, Any]:
        return service.program_persistent_value_action(
            "reset", admitted(body, start_value=body.program_run_id is not None)
        )

    @app.post("/api/program/persistent-values/clear")
    def clear_program_persistent_values(
        body: PersistentKeyValuesClearRequest,
    ) -> dict[str, Any]:
        return service.program_persistent_value_action(
            "clear", admitted(body, start_value=False)
        )

    @app.post("/api/program/runs/{program_run_id}/manual-result")
    async def stage_manual_result(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        body: ManualResultStageRequest,
        request: Request,
    ) -> dict[str, Any]:
        require_control_path(program_run_id, body)
        return await rest_execution_command(
            command_kind="program_manual_result_stage",
            payload=command_payload(body),
            request_context=body,
            transport_request=request,
        )

    @app.post("/api/cycle/recovery-actions")
    async def cycle_recovery_action(
        body: CycleRecoveryActionRequest,
        request: Request,
    ) -> dict[str, Any]:
        return await rest_execution_command(
            command_kind="execution_recovery",
            payload=command_payload(body),
            request_context=body,
            transport_request=request,
        )

    def viewer_asset_response(asset: ViewerModelAsset) -> Response:
        cache_control = (
            "public, max-age=31536000, immutable"
            if asset.asset_kind == "resource"
            else "no-store"
        )
        return Response(
            content=asset.bytes,
            media_type=asset.media_type,
            headers={
                # The resource route is addressed by bundle + logical URI.
                # The URDF route selects the current active bundle and must
                # never be frozen by an intermediary across a later Apply.
                "Cache-Control": cache_control,
                "ETag": f'"{asset.content_digest}"',
                "X-ManyForge-Asset-Kind": asset.asset_kind,
                "X-ManyForge-Cell-ID": asset.cell_id,
                "X-ManyForge-Content-Digest": asset.content_digest,
                "X-ManyForge-Graph-Revision": asset.graph_revision,
                "X-ManyForge-Product-Contract-ID": asset.product_contract_id,
                "X-ManyForge-Product-Contract-Revision": (
                    asset.product_contract_revision
                ),
                "X-ManyForge-Product-ID": asset.product_id,
                "X-ManyForge-Retained-Bundle-ID": asset.retained_bundle_id,
                "X-ManyForge-Viewer-Model-Revision": (asset.viewer_model_revision),
            },
        )

    @app.get("/api/viewer-model/urdf")
    def viewer_model_urdf() -> Response:
        return viewer_asset_response(service.viewer_model_urdf())

    @app.get("/api/viewer-model/resource")
    def viewer_model_resource(
        retained_bundle_id: Annotated[
            str,
            Query(pattern=r"^sha256:[0-9a-f]{64}$"),
        ],
        logical_uri: Annotated[
            str,
            Query(min_length=1, max_length=4096),
        ],
    ) -> Response:
        return viewer_asset_response(
            service.viewer_model_resource(retained_bundle_id, logical_uri)
        )

    @app.get("/api/assistant/modes")
    def assistant_modes() -> dict[str, Any]:
        return service.assistant_modes()

    @app.get("/api/assistant/modes/{mode_id}")
    def assistant_mode(
        request: Request,
        mode_id: Annotated[
            str,
            Path(min_length=1, max_length=256, pattern=r"^[a-z][a-z0-9.-]*$"),
        ],
    ) -> dict[str, Any]:
        projection = service.assistant_mode(mode_id)
        source = projection["source"]
        return _conditional_projection(
            request, projection, (source,), [source["source_content_digest"]]
        )

    @app.get("/api/assistant/modes/{mode_id}/context")
    def assistant_mode_context(
        request: Request,
        mode_id: Annotated[
            str,
            Path(min_length=1, max_length=256, pattern=r"^[a-z][a-z0-9.-]*$"),
        ],
    ) -> dict[str, Any]:
        context = service.assistant_mode_context(mode_id)
        sources = tuple(
            context[part]["source"]
            for part in ("assistant_mode", "node_environment", "source_model")
        )
        return _conditional_projection(
            request,
            context,
            sources,
            [source["source_content_digest"] for source in sources],
        )

    def manager_reply(response: dict[str, Any], label: str) -> JSONResponse:
        """A Manager reply as the route's answer: 200 when it succeeded, else
        the status of its refusal's code."""

        if response.get("ok") is True:
            return JSONResponse(status_code=200, content=response)
        error = response.get("error")
        code = error.get("code") if isinstance(error, dict) else None
        if not isinstance(code, str) or not code:
            raise HeadlessApiError(
                "manager_command_response_invalid",
                f"{label} has no stable error code",
            )
        return JSONResponse(status_code=_error_status(code), content=response)

    @app.post("/api/manager/deployment-candidates/preview")
    def manager_deployment_candidate_preview(
        request: ManagerDeploymentCandidatePreviewRequest,
    ) -> JSONResponse:
        start_identity(request.application_start_id)
        return manager_reply(
            service.manager_deployment_candidate_preview(request),
            "Manager candidate rejection",
        )

    @app.post("/api/program/reference-validation")
    def validate_program_references(request: ProgramReferenceValidationRequest) -> dict[str, Any]:
        return service.validate_program_references(request)

    @app.post("/api/program/component-frame-lookup")
    def lookup_component_frame(request: ComponentFrameLookupRequest) -> dict[str, Any]:
        payload = request.model_dump(mode="json")
        result = service.core.lookup_component_frame(payload)
        expected = {**payload, "schema_version": "manyforge.component_frame_lookup_result.v1", "exists": True}
        if result != expected:
            raise HeadlessApiError("headless_projection_response_invalid", "Component frame lookup returned an invalid result")
        return result

    @app.post("/api/activation-preparations")
    def prepare_activation(request: ActivationPreparationRequest) -> dict[str, Any]:
        """Answered at acceptance (OD-214); the preparation's row is published
        in `GET /api/cycle/status` (`activation_preparation`)."""

        return service.prepare_activation(
            admitted(request),
            # The preparer's definite refusals (no effect) end the row
            # `refused`, as their HTTP status said before.
            refused=lambda code: 400 <= _error_status(code) < 500,
        )

    @app.get("/api/activation-preparations/{captured_input_digest}")
    def prepared_activation(
        captured_input_digest: Annotated[str, Path(pattern=r"^sha256:[0-9a-f]{64}$")],
    ) -> dict[str, Any]:
        """The prepared activation once its preparation ended ``succeeded``."""

        return service.prepared_activation(captured_input_digest)

    @app.post("/api/manager/apply")
    def manager_apply(body: ManagerApplyRequest, request: Request) -> JSONResponse:
        return manager_reply(
            service.manager_apply(
                admitted(body), _trusted_attribution(request, trusted_principal_adapter)
            ),
            "Manager rejection",
        )

    @app.get("/api/manager/apply/status")
    def manager_apply_status(
        apply_id: Annotated[int, Query(ge=1, le=9_007_199_254_740_991)],
        apply_generation: Annotated[int, Query(ge=1, le=9_007_199_254_740_991)],
        background: BackgroundTasks,
        application_start_id: Annotated[str | None, Query(max_length=16)] = None,
    ) -> JSONResponse:
        read_start_identity(
            application_start_id,
            HeadlessApiError("apply_status_not_found", "Apply status is not known"),
        )
        response = service.manager_apply_status(apply_id, apply_generation)
        if response.get("ok") is True and response.get("state") == "succeeded":
            # Carry Manager's committed publication to the Program runner
            # after this response: the Apply outcome is already final and
            # nothing the runner does can change or delay it. Manager's
            # published source follows its journal, so the runner is woken
            # only once that source names this Apply (see apply_follower).
            background.add_task(
                service.follow_committed_apply, apply_id, apply_generation
            )
        return manager_reply(response, "Manager Apply status rejection")

    @app.post("/api/manager/apply/acknowledge")
    def manager_apply_acknowledge(
        apply_id: Annotated[int, Query(ge=1, le=9_007_199_254_740_991)],
        apply_generation: Annotated[int, Query(ge=1, le=9_007_199_254_740_991)],
        request: ManagerApplyAcknowledgementRequest,
    ) -> JSONResponse:
        return manager_reply(
            service.manager_apply_acknowledge(
                apply_id, apply_generation, admitted(request).request_context
            ),
            "Manager Apply acknowledgement rejection",
        )

    @app.post("/api/manager/apply/release-for-new")
    def manager_apply_release_for_new(
        request: ManagerApplyAcknowledgementRequest,
    ) -> JSONResponse:
        """New: release the fence and claim a failed Apply still holds,
        whatever it changed; New's Apply then empties the cell."""

        return manager_reply(
            service.manager_apply_release_for_new(
                admitted(request, start_value=False).request_context
            ),
            "Manager Apply release for New rejection",
        )

    def execution_response(response: dict[str, Any]) -> JSONResponse:
        response = shown(response)
        if response.get("ok") is True:
            return JSONResponse(status_code=200, content=response)
        error = response.get("error")
        code = error.get("code") if isinstance(error, dict) else None
        if not isinstance(code, str) or not code:
            raise HeadlessApiError(
                "execution_command_response_invalid",
                "execution rejection has no stable error code",
            )
        return JSONResponse(status_code=_error_status(code), content=response)

    @app.get("/api/execution/diagnostics")
    def execution_diagnostics() -> JSONResponse:
        return execution_response(service.execution_diagnostics())

    @app.get("/api/execution/identity")
    def execution_identity() -> JSONResponse:
        return execution_response(service.execution_identity())

    @app.get("/api/execution/targets")
    def execution_targets() -> JSONResponse:
        return execution_response(service.execution_targets())

    @app.post("/api/execution/io-signals/read")
    def execution_read_io_signal(body: IoSignalReadRequest) -> JSONResponse:
        """Read one bound boolean signal; no claim, no effect."""
        return execution_response(service.execution_read_io_signal(body))

    @app.post("/api/execution/frame-pose")
    def execution_read_frame_pose(body: FramePoseReadRequest) -> JSONResponse:
        """Read a frame pose from the current measured state of one bound target."""
        return execution_response(service.execution_read_frame_pose(body))

    @app.post("/api/execution/io-signals/mock-input")
    def execution_set_mock_io_input(body: MockIoInputRequest) -> JSONResponse:
        """Set one Mock input (simulation; never a hardware command)."""
        return execution_response(service.execution_set_mock_io_input(body))

    @app.post("/api/execution/signal-recordings/marks")
    def execution_mark_signal_recording(body: SignalRecordingMarkRequest) -> JSONResponse:
        """One operator mark: a signal recording follows."""
        return execution_response(service.execution_mark_signal_recording(body))

    @app.get("/api/execution/control-state")
    def execution_control_state() -> JSONResponse:
        return execution_response(service.execution_control_state())

    @app.websocket("/ws/scene/viewer-poses")
    async def viewer_pose_stream(websocket: WebSocket) -> None:
        from .viewer_pose_stream import serve_viewer_pose_stream

        await serve_viewer_pose_stream(
            websocket,
            viewer_pose_sources,
            None if viewer_pose_sources is None else manager_status_changes,
            None if config is None else config.cell_id,
            None if config is None else service.manager.scene_runtime_owner,
        )

    @app.websocket("/ws/execution/observations")
    async def execution_observation_stream(websocket: WebSocket) -> None:
        """Proxy one credited, change-driven native observation session."""

        await websocket.accept()
        cancelled = threading.Event()
        credit_ready = asyncio.Event()
        pending_cursor: dict[str, Any] | None = None
        has_pending_credit = False
        request_in_flight = False
        session: Any | None = None

        async def receive_credit() -> None:
            nonlocal pending_cursor, has_pending_credit
            while True:
                text = await websocket.receive_text()
                if has_pending_credit or request_in_flight:
                    raise ValueError(
                        "only one execution observation credit may be outstanding"
                    )
                pending_cursor = _execution_observation_cursor(text)
                has_pending_credit = True
                credit_ready.set()

        async def send_observation() -> None:
            nonlocal pending_cursor, has_pending_credit, request_in_flight, session
            while True:
                await credit_ready.wait()
                credit_ready.clear()
                cursor = pending_cursor
                pending_cursor = None
                has_pending_credit = False
                request_in_flight = True
                if session is None:
                    context = service.open_execution_observation_session()
                    session = await asyncio.to_thread(context.__enter__)
                response = await asyncio.to_thread(
                    session.next,
                    cursor,
                    cancelled,
                )
                await websocket.send_text(
                    json.dumps(
                        response,
                        allow_nan=False,
                        ensure_ascii=False,
                        separators=(",", ":"),
                        sort_keys=True,
                    )
                )
                request_in_flight = False

        receiver = asyncio.create_task(receive_credit())
        sender = asyncio.create_task(send_observation())
        try:
            await asyncio.wait(
                {receiver, sender},
                return_when=asyncio.FIRST_COMPLETED,
            )
            for task in (receiver, sender):
                if task.done():
                    task.result()
        except (WebSocketDisconnect, asyncio.CancelledError):
            pass
        except (HeadlessApiError, RuntimeError, ValueError):
            with suppress(RuntimeError, WebSocketDisconnect):
                await websocket.close(
                    code=1002,
                    reason="invalid execution observation stream",
                )
        finally:
            cancelled.set()
            for task in (receiver, sender):
                task.cancel()
            if session is not None:
                with suppress(Exception):
                    session.close()
            for task in (receiver, sender):
                with suppress(
                    asyncio.CancelledError,
                    HeadlessApiError,
                    RuntimeError,
                    ValueError,
                    WebSocketDisconnect,
                ):
                    await task

    @app.post("/api/execution/operations")
    async def execution_submit(
        body: OperationIntentRequest,
        request: Request,
    ) -> JSONResponse:
        return execution_response(
            await rest_execution_command(
                command_kind="operation_start",
                payload=command_payload(body),
                request_context=body.request_context,
                transport_request=request,
            )
        )

    @app.post("/api/execution/manual-handover")
    def execution_read_manual_handover(
        body: OperationIntentRequest,
        request: Request,
    ) -> JSONResponse:
        """Read compact target eligibility/context; no cleanup or motion admission."""
        return execution_response(
            service.execution_read_manual_handover(
                preview_admitted(body), _trusted_attribution(request, trusted_principal_adapter)
            )
        )

    @app.post("/api/execution/motion-previews")
    def execution_preview_motion(
        body: OperationIntentRequest,
        request: Request,
    ) -> JSONResponse:
        return execution_response(
            service.execution_preview_motion(
                preview_admitted(body), _trusted_attribution(request, trusted_principal_adapter)
            )
        )

    @app.post("/api/execution/capability-command-previews")
    def execution_preview_capability_command(
        body: OperationIntentRequest,
        request: Request,
    ) -> JSONResponse:
        return execution_response(
            service.execution_preview_capability_command(
                preview_admitted(body), _trusted_attribution(request, trusted_principal_adapter)
            )
        )

    @app.get("/api/execution/operations/{operation_id}")
    def execution_read(
        operation_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        application_start_id: Annotated[str | None, Query(max_length=16)] = None,
    ) -> JSONResponse:
        if application_start_id is None:
            start_identity(application_start_id)
        if application_start_id != admission.application_start_id:
            # The reply of an unknown operation (contract 1.6).
            return execution_response(
                {
                    "ok": False,
                    "error": {
                        "code": "operation_not_resident",
                        "message": "operation is not resident or retained",
                    },
                }
            )
        return execution_response(service.execution_read(operation_id))

    @app.post("/api/execution/pick-place/plans/pick")
    def execution_plan_pick(
        body: PickSequencePlanningRequest,
        request: Request,
    ) -> JSONResponse:
        return execution_response(
            service.execution_plan_pick(
                plan_admitted(body), _trusted_attribution(request, trusted_principal_adapter)
            )
        )

    @app.post("/api/execution/pick-place/plans/place")
    def execution_plan_place(
        body: PlaceSequencePlanningRequest,
        request: Request,
    ) -> JSONResponse:
        return execution_response(
            service.execution_plan_place(
                plan_admitted(body), _trusted_attribution(request, trusted_principal_adapter)
            )
        )

    # A pick/place plan is answered at acceptance with its job (OD-213 (1));
    # its state, and its result once done, are read here. Memory only on the
    # execution host: no wait and no time limit in any of these.
    @app.get("/api/execution/pick-place/plans/{job_id}")
    def execution_read_planning_job(
        job_id: Annotated[str, Path(min_length=1, max_length=96)],
    ) -> JSONResponse:
        return execution_response(service.execution_read_planning_job(job_id))

    @app.post("/api/execution/pick-place/plans/{job_id}/cancel")
    def execution_cancel_planning_job(
        job_id: Annotated[str, Path(min_length=1, max_length=96)],
    ) -> JSONResponse:
        return execution_response(service.execution_cancel_planning_job(job_id))

    @app.post("/api/execution/pick-place/plans/{job_id}/release")
    def execution_release_planning_job(
        job_id: Annotated[str, Path(min_length=1, max_length=96)],
    ) -> JSONResponse:
        return execution_response(service.execution_release_planning_job(job_id))

    def require_matching_operation(
        path_operation_id: int,
        body_operation_id: int,
    ) -> None:
        if path_operation_id != body_operation_id:
            raise HeadlessApiError(
                "execution_operation_path_invalid",
                "operation identity in the path and request body must match",
            )

    @app.post("/api/execution/operations/{operation_id}/reset")
    async def execution_reset(
        operation_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        body: OperationResetRequest,
        request: Request,
    ) -> JSONResponse:
        require_matching_operation(operation_id, body.operation_id)
        return execution_response(
            await rest_execution_command(
                command_kind="operation_reset",
                payload=command_payload(body),
                request_context=body.request_context,
                transport_request=request,
            )
        )

    @app.post("/api/execution/stops")
    async def execution_stop(
        body: StopIntentRequest,
        request: Request,
    ) -> JSONResponse:
        return execution_response(
            await rest_execution_command(
                command_kind="operation_stop",
                payload=command_payload(body),
                request_context=body.request_context,
                transport_request=request,
            )
        )

    @app.post("/api/execution/stop-all")
    async def execution_stop_all(
        body: FullStopIntentRequest,
        request: Request,
    ) -> JSONResponse:
        """Stop all: every operation in the cell; every group held."""
        return execution_response(
            await rest_execution_command(
                command_kind="stop_all",
                payload=body.model_dump(mode="json"),
                request_context=body.request_context,
                transport_request=request,
            )
        )

    @app.post("/api/execution/halt")
    async def execution_halt(
        body: FullStopIntentRequest,
        request: Request,
    ) -> JSONResponse:
        """Halt: Stop all and the Program frozen; works with no Program."""
        return execution_response(
            await rest_execution_command(
                command_kind="halt",
                payload=body.model_dump(mode="json"),
                request_context=body.request_context,
                transport_request=request,
            )
        )

    @app.post("/api/execution/runtime-scale-control")
    async def execution_set_runtime_scale_control(
        body: RuntimeScaleControlRequest,
        request: Request,
    ) -> JSONResponse:
        return execution_response(
            await rest_execution_command(
                command_kind="runtime_scale",
                payload=command_payload(body),
                request_context=body.request_context,
                transport_request=request,
            )
        )

    @app.get("/api/execution/runtime-scale-control")
    def execution_get_runtime_scale_control(
        request: Request,
        program_binding_id: Annotated[str, Query(min_length=1, max_length=256)],
        component_id: Annotated[
            str | None, Query(min_length=1, max_length=256)
        ] = None,
        command_target_id: Annotated[
            str | None, Query(min_length=1, max_length=256)
        ] = None,
        group_targets: Annotated[
            str | None, Query(max_length=MAX_RUNTIME_SCALE_SELECTOR_JSON_BYTES)
        ] = None,
    ) -> JSONResponse:
        selector_keys = (
            "program_binding_id",
            "component_id",
            "command_target_id",
            "group_targets",
        )
        if any(len(request.query_params.getlist(key)) > 1 for key in selector_keys):
            raise HTTPException(
                422, "runtime-scale selector query keys must be singular"
            )
        if group_targets is None:
            payload = {
                "program_binding_id": program_binding_id,
                "component_id": component_id,
                "command_target_id": command_target_id,
            }
        else:
            if component_id is not None or command_target_id is not None:
                raise HTTPException(422, "runtime-scale selector has mixed forms")
            try:
                payload = {
                    "program_binding_id": program_binding_id,
                    "group_targets": decode_runtime_scale_selector_query(
                        group_targets
                    ),
                }
            except ValueError:
                raise HTTPException(422, "group_targets must be strict JSON")
        try:
            selector = RuntimeScaleControlSelectorRequest.model_validate(payload)
        except ValueError as exc:
            raise HTTPException(422, str(exc))
        return execution_response(service.execution_get_runtime_scale_control(selector))

    @app.get("/api/scene")
    def scene() -> dict[str, Any]:
        return service.scene()

    @app.post("/api/scene/resource-poses/query")
    def scene_resource_poses(
        body: SceneResourcePoseQuery,
    ) -> dict[str, Any]:
        return service.scene_resource_poses(body)

    @app.post("/api/scene/transactions")
    def scene_commit(
        body: SceneTransactionRequest,
        request: Request,
    ) -> JSONResponse:
        return manager_reply(
            service.scene_commit(
                admitted(body), _trusted_attribution(request, trusted_principal_adapter)
            ),
            "scene rejection",
        )

    @app.get("/api/execution/alarms")
    def alarms(
        limit: Annotated[int, Query(ge=0, le=_MAXIMUM_ALARM_PAGE)] = 32,
        states: Annotated[list[str] | None, Query(max_length=4)] = None,
        ordering: Literal["default", "attention_newest"] = "default",
    ) -> dict[str, Any]:
        return service.alarms(
            limit=limit,
            states=states or (),
            ordering=ordering,
        )

    @app.get("/api/execution/alarms/metrics")
    def alarm_metrics() -> dict[str, Any]:
        return service.core.alarm_metrics()

    @app.post("/api/execution/alarms/{condition_id}/acknowledge")
    def acknowledge_alarm(
        condition_id: Annotated[str, Path(pattern=r"^condition-[0-9a-f]{24}$")],
        body: AcknowledgeAlarmRequest,
        request: Request,
    ) -> dict[str, Any]:
        result = service.acknowledge_alarm(
            condition_id,
            admitted(body),
            _trusted_attribution(request, trusted_principal_adapter),
        )
        control_state_source.notify_cold()
        return result

    @app.post("/api/execution/alarms/acknowledge-all")
    def acknowledge_all(
        body: AcknowledgeAllAlarmsRequest,
        request: Request,
    ) -> dict[str, Any]:
        result = service.acknowledge_all(
            admitted(body),
            _trusted_attribution(request, trusted_principal_adapter),
        )
        control_state_source.notify_cold()
        return result

    @app.get("/api/execution/history")
    def history(
        query: Annotated[HistorianReadQuery, Query()],
    ) -> JSONResponse:
        """Read committed History summaries.

        To follow finished node attempts, request event_types=program_node_attempt_finished
        with after_sequence and continue with next_after_sequence when present. Read a
        summary's sequence through the History detail route for the full record.
        """
        history_start_identity(query)
        # Encode this potentially large bounded page in the synchronous route
        # worker instead of blocking the shared ASGI event loop.
        return JSONResponse(content=service.history(query))

    @app.get("/api/execution/history/export")
    def history_export(
        query: Annotated[HistorianQueryRequest, Query()]
    ) -> JSONResponse:
        history_start_identity(query)
        page = service.history_export(query)
        if query.before_sequence is None:
            service.record_history_export(query)
        return JSONResponse(
            content=page,
            headers={
                "Content-Disposition": 'attachment; filename="manyforge-events.json"'
            },
        )

    @app.get("/api/execution/history/captures")
    def history_captures(
        query: Annotated[HistorianCaptureRequest, Query()]
    ) -> JSONResponse:
        return JSONResponse(content=service.history_captures(query))

    @app.get("/api/execution/history/discovery")
    def history_discovery(
        query: Annotated[HistorianDiscoveryRequest, Query()]
    ) -> JSONResponse:
        return JSONResponse(
            content=service.core.history_discovery(**query.model_dump())
        )

    @app.get("/api/debug/export")
    def debug_export(query: Annotated[HistorianDebugRequest, Query()]) -> JSONResponse:
        history_start_identity(query.history_query())
        return JSONResponse(
            content=service.debug_export(
                query.history_query(), trace_cursor=query.trace_cursor
            ),
            headers={
                "Content-Disposition": 'attachment; filename="manyforge-debug.json"'
            },
        )

    @app.get("/api/debug/export/ros2-medkit")
    def normalized_trace_export(
        query: Annotated[HistorianDebugRequest, Query()]
    ) -> JSONResponse:
        history_start_identity(query.history_query())
        return JSONResponse(
            content=service.debug_export(
                query.history_query(), include_volatile_motion_trace=False
            )["normalized_trace"],
            headers={
                "Content-Disposition": 'attachment; filename="manyforge-trace.json"'
            },
        )

    @app.get("/api/execution/program-runs/{program_run_id}/admitted-speeds")
    def program_run_admitted_speeds(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        application_start_id: Annotated[str | None, Query(max_length=16)] = None,
    ) -> JSONResponse:
        read_start_identity(
            application_start_id,
            HeadlessApiError(
                "program_run_not_found", "Program run is not known", details=program_run_details(),
            ),
        )
        return JSONResponse(
            content=shown(service.program_run_admitted_speeds(program_run_id))
        )

    @app.get("/api/execution/history/health")
    def historian_health() -> dict[str, Any]:
        return service.core.historian_health()

    @app.get("/api/execution/history/{sequence}")
    def history_detail(
        sequence: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
    ) -> dict[str, Any]:
        return service.history_detail(sequence)

    @app.get("/api/execution/history/events/{event_id}")
    def history_event(
        event_id: Annotated[str, Path(pattern=HISTORY_EVENT_ID_PATTERN)],
    ) -> dict[str, Any]:
        """One record by its `event_id` (OD-547 (1)): the record an error's
        History id names, whole."""
        return service.history_event(event_id)

    @app.post("/api/execution/history/program-reset-outcomes")
    def history_program_reset_outcome(
        body: ProgramResetOutcomeRequest,
    ) -> dict[str, Any]:
        """One Program Reset terminal (outcome, typed error, options, run,
        Applied Program and reloaded scene revision), recorded by the Program
        Runner as `program_reset_finished` (OD-305)."""
        return service.record_program_reset_outcome(body)

    @app.post("/api/execution/history/command-outcomes")
    def history_command_outcome(body: CommandOutcomeRequest) -> dict[str, Any]:
        """How one command Composer ran itself ended (a Load, New, Apply,
        Revert or Save, a setting, a calibration), recorded as
        `command_finished` with the request's caller."""
        return service.record_command_outcome(body)

    @app.post("/api/execution/history/request-rejections")
    def history_request_rejections(body: RequestRejectionsRequest) -> dict[str, Any]:
        """One client's requests Composer refused in one closed window
        (`requests_rejected`)."""
        return service.record_request_rejections(body)

    from .read_schemas import describe_reads

    describe_reads(app, {})
    return app


__all__ = ["TrustedPrincipal", "TrustedPrincipalAdapter", "create_app"]
