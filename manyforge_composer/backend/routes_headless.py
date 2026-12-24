"""Explicit thin Composer routes over the independent headless HTTP API."""

from __future__ import annotations

from contextlib import asynccontextmanager
import time
from typing import Annotated, Any, Literal
from urllib.parse import quote

from fastapi import APIRouter, HTTPException, Path, Query, Request
from fastapi.exceptions import RequestValidationError
from fastapi.responses import JSONResponse, Response
from pydantic import BaseModel, ConfigDict, Field, ValidationError, model_validator

from manyforge_headless_api.client import HeadlessClientError, HeadlessHttpClient
from manyforge_headless_api.execution import (
    MOTION_PATH_PREVIEW_MAX_BYTES,
    _canonical_json,
    _motion_path_preview_valid,
)
from manyforge_headless_api.identity import (
    HISTORY_EVENT_ID_PATTERN,
    format_request_key,
    http_request_key,
)
from manyforge_headless_api.native import HeadlessApiError, strict_json_object
from manyforge_headless_api.execution_control import (
    ExecutionControlBusyError,
    ExecutionControlClient,
)
from manyforge_headless_api.control_protocol import (
    ExecutionCommandRequestDTO,
    is_stop_command,
)
from manyforge_headless_api.models import (
    ManagerApplyAcknowledgementRequest,
    ComponentActionRequest,
    ComponentGroupActionRequest,
    RecoveryGroupRequest,
    RecoveryPreflightConfirmation,
    SetOutputRequest,
    AcknowledgeAlarmRequest,
    AcknowledgeAllAlarmsRequest,
    FramePoseReadRequest,
    IoSignalReadRequest,
    MockIoInputRequest,
    SignalRecordingMarkRequest,
    OperationResetRequest,
    OperationIntentRequest,
    PickSequencePlanningRequest,
    PlaceSequencePlanningRequest,
    RuntimeScaleControlRequest,
    RuntimeScaleControlSelectorRequest,
    MAX_RUNTIME_SCALE_SELECTOR_JSON_BYTES,
    decode_runtime_scale_selector_query,
    SceneTransactionRequest,
    StopIntentRequest,
    FullStopIntentRequest,
    ProgramRunStartRequest,
    ProgramScenePreparationRequest,
    ProgramSelectionStartRequest,
    ProgramSelectionResumeRequest,
    ProgramHaltDiscardRequest,
    ProgramHaltResumeRequest,
    ProgramCycleResetRequest,
    ProgramNodeCorrectionPreviewRequest,
    CycleRecoveryActionRequest,
    ManualResultStageRequest,
    PersistentKeyValueResetRequest,
    PersistentKeyValueSetRequest,
    PersistentKeyValuesClearRequest,
    RuntimeBlackboardWriteRequest,
    SkillExpansionRequest,
)
from manyforge_headless_api.history_query import (
    HistorianCaptureRequest,
    HistorianQueryRequest,
    HistorianReadQuery,
    HistorianDiscoveryRequest,
    HistorianDebugRequest,
)

from .node_environment_client import (
    ActiveNodeEnvironmentProjectionError,
)
from .authoring_admission import headless_client_http_exception
from .deployment_defaults import with_defaults
from .draft_session import DraftSessionError
from .authoring_workspace import AuthoringWorkspaceIdentity, AuthoringWorkspaceError
from .source_model_client import (
    ActiveSourceModelProjectionError,
    read_active_source_model_context,
)
from .routes_assistant import (
    require_no_assistant_turn as _require_no_assistant_turn,
)
from .state import ComposerState


_MAXIMUM_SAFE_INTEGER = 9_007_199_254_740_991
_MAXIMUM_ALARM_PAGE = 128
_MAXIMUM_HISTORY_PAGE = 32
_SCENE_RESULT_FIELDS = {
    "api_version",
    "committed_projection_revision",
    "error",
    "ok",
    "projection_status",
    "replay_status",
    "request_key",
    "transaction_sequence",
    "update_status",
}


class _SceneWorkspaceIdentity(BaseModel):
    """The existing composite identity, carried only by Close's carried-object detach."""
    model_config = ConfigDict(extra="forbid", strict=True)
    workspace_epoch: str = Field(alias="workspaceEpoch", min_length=1, max_length=256)
    workspace_revision: int = Field(alias="workspaceRevision", ge=1, le=_MAXIMUM_SAFE_INTEGER)
    program_draft_id: str = Field(alias="programDraftId", min_length=1, max_length=256)
    program_draft_revision: int = Field(alias="programDraftRevision", ge=0, le=_MAXIMUM_SAFE_INTEGER)
    deployment_draft_id: str = Field(alias="deploymentDraftId", min_length=1, max_length=256)
    deployment_draft_revision: int = Field(alias="deploymentDraftRevision", ge=0, le=_MAXIMUM_SAFE_INTEGER)

    def identity(self) -> AuthoringWorkspaceIdentity:
        return AuthoringWorkspaceIdentity(**self.model_dump())


class ComposerSceneTransactionRequest(SceneTransactionRequest):
    """Scene-owner request with a Draft fence only for authored mutations."""

    model_config = ConfigDict(extra="forbid")

    expected_authoring_workspace: _SceneWorkspaceIdentity | None = None
    expected_draft_id: str | None = Field(default=None, min_length=1, max_length=256)
    expected_draft_revision: int | None = Field(
        default=None,
        ge=0,
        le=_MAXIMUM_SAFE_INTEGER,
    )

    @model_validator(mode="after")
    def validate_authority_scope(self) -> "ComposerSceneTransactionRequest":
        if self.expected_authoring_workspace is not None and self.operation.kind != "detach_carried_object_at_current_pose":
            raise ValueError("the composite Close fence is only valid for Close's carried-object detach")
        authored = self.operation.kind in {
            "add_object",
            "upsert_object",
            "remove_object",
            "update_object_pose",
            "set_collision_policy",
        }
        draft_fenced = (
            self.expected_draft_id is not None
            and self.expected_draft_revision is not None
        )
        if authored and (
            self.expected_admission_generation is None or not draft_fenced
        ):
            raise ValueError(
                "authored scene mutation requires admission and Program Draft fences"
            )
        if not authored and (
            self.expected_admission_generation is not None
            or self.expected_draft_id is not None
            or self.expected_draft_revision is not None
        ):
            raise ValueError(
                "runtime-owned scene mutation cannot carry authoring fences"
            )
        return self


def _translate(error: HeadlessClientError) -> HTTPException:
    return HTTPException(
        status_code=error.status_code or 503,
        detail={
            "code": error.code,
            "details": error.details,
            "message": str(error),
            "producer": error.producer,
            # The typed error's other members, as the owner sent them.
            **{
                name: value
                for name, value in (
                    ("reason", error.reason),
                    ("cause", error.cause),
                    ("external_text", error.external_text),
                    ("reference", error.reference),
                )
                if value is not None
            },
        },
    )


def _call(callback):
    try:
        return callback()
    except HeadlessClientError as error:
        raise _translate(error) from error


def _start_params(application_start_id: str | None) -> tuple[tuple[str, str], ...]:
    """The browser's `A` query parameter, forwarded unchanged (Headless checks it)."""

    return () if application_start_id is None else (
        ("application_start_id", application_start_id),
    )


def _forwarded(body: BaseModel, **dump: Any) -> dict[str, Any]:
    """A validated Headless request body as JSON, with the browser's `A`.

    The Headless request models never serialize `application_start_id`
    (Headless checks it once at its edge, contract 1.6), so a plain
    `model_dump` would drop it; Composer forwards to that edge and carries
    the value the browser sent, unchanged.
    """

    payload = body.model_dump(mode="json", **dump)
    start = getattr(body, "application_start_id", None)
    if start is not None:
        payload["application_start_id"] = start
    return payload


def _json_object_or_empty(raw: bytes) -> dict[str, Any]:
    """The request body as one JSON object, or `{}` when it is not one.

    A Stop body is forwarded as this unchanged: Composer never validates or
    refuses a Stop, Headless promotes an invalid one (OD-120 (6)).
    """

    try:
        return strict_json_object(
            raw.decode("utf-8"), label="Composer forwarded request"
        )
    except (RuntimeError, UnicodeError):
        return {}


def _documented_body(model: type[BaseModel]) -> dict[str, Any]:
    """The OpenAPI body of a forwarded route: documented, never validated here.

    The schema is one self-contained resource (its own ``$id``), so its local
    ``#/$defs/...`` references resolve inside it.
    """

    schema = model.model_json_schema()
    schema["$id"] = f"urn:manyforge:composer:body:{model.__name__}"
    return {
        "requestBody": {
            "required": True,
            "content": {"application/json": {"schema": schema}},
        }
    }


def _run_path(program_run_id: str | int, suffix: str = "") -> str:
    return f"/api/program/runs/{quote(str(program_run_id), safe='')}{suffix}"


# Every recovery action except Reset resumes the run (Retry, continue).
_RESETTING_RECOVERY_ACTIONS = frozenset({"reset_cycle"})


def _resumes_execution(command_kind: str, payload: Any) -> bool:
    """Commands that start or resume Program progression or motion."""

    if command_kind == "execution_recovery":
        action = payload.get("action_id") if isinstance(payload, dict) else None
        return action not in _RESETTING_RECOVERY_ACTIONS
    return command_kind.startswith("program_")


def _require_applied_authoring_drafts(state: ComposerState) -> None:
    """Refuse Execute, Run, Resume and Retry while Draft edits are unapplied.

    Composer owns the Draft, so it admits these commands only when the Draft
    is exactly what is Applied; the edits must be Applied (which Resets a
    held run first) or Discarded.
    """

    draft = state.deployment_draft_session.snapshot()["draft"]["document"]
    program_snapshot = state.draft_session.snapshot()
    program_revision = program_snapshot["program_revision"]
    if program_snapshot.get("program_loaded") is True and program_revision is None:
        raise HTTPException(
            status_code=409,
            detail={
                "code": "execution_program_draft_unapplied",
                "message": (
                    "Apply or Discard first: the Program Draft has unapplied "
                    "changes"
                ),
            },
        )
    if draft is None and program_revision is None:
        return
    try:
        projection = state.published_scenario()
    except HeadlessClientError as error:
        raise _translate(error) from error
    published = projection.get("published_scenario")
    if program_revision is not None and (
        projection.get("ready") is not True
        or not isinstance(published, dict)
        or published.get("program_revision") != program_revision
    ):
        raise HTTPException(
            status_code=409,
            detail={
                "code": "execution_program_draft_unapplied",
                "message": (
                    "Apply or Discard first: the Program Draft has unapplied "
                    "changes"
                ),
            },
        )
    if draft is None:
        return
    applied = (
        state.applied_deployment_for_publication(published)
        if projection.get("ready") is True and isinstance(published, dict)
        else None
    )
    # Applied holds the compiled input (required defaults filled at Apply).
    if applied != with_defaults(draft):
        raise HTTPException(
            status_code=409,
            detail={
                "code": "execution_deployment_draft_unapplied",
                "message": (
                    "Apply or Discard first: the Deployment Draft has unapplied "
                    "changes"
                ),
            },
        )


def _call_scene(callback, body: SceneTransactionRequest):
    try:
        return callback()
    except HeadlessClientError as error:
        response = error.response
        context = body.request_context
        if (
            error.status_code is not None
            and isinstance(response, dict)
            and set(response) == _SCENE_RESULT_FIELDS
            and response.get("api_version") == "manyforge.manager_command_response.v3"
            and response.get("ok") is False
            # Headless forms a class 3 key for every HTTP request; the
            # owner's refusal names that key.
            and response.get("request_key")
            == format_request_key(http_request_key(context.request_key))
            and isinstance(response.get("error"), dict)
            and response["error"].get("code") == error.code
        ):
            return JSONResponse(status_code=error.status_code, content=response)
        raise _translate(error) from error


def create_headless_router(
    client: HeadlessHttpClient,
    state: ComposerState,
    execution_controls: ExecutionControlClient | None = None,
) -> APIRouter:
    """Expose only bounded reads and attributed intents; own no reducer."""

    owns_execution_controls = execution_controls is None
    execution_controls = execution_controls or ExecutionControlClient(
        thread_name_prefix="manyforge_composer_control",
    )

    @asynccontextmanager
    async def lifespan(_app):
        try:
            yield
        finally:
            if owns_execution_controls:
                execution_controls.close()

    router = APIRouter(lifespan=lifespan)

    async def control_call(callback):
        try:
            # Encode in the same bounded worker as the synchronous owner call.
            # A plain mapping would be walked and encoded on the shared ASGI
            # loop, where a large read response could delay an accepted Stop.
            return await execution_controls.ordinary(
                lambda: JSONResponse(content=callback())
            )
        except HeadlessClientError as error:
            raise _translate(error) from error
        except ExecutionControlBusyError as error:
            raise HTTPException(
                status_code=503,
                detail={
                    "code": "execution_control_ingress_busy",
                    "message": str(error),
                    "details": {
                        "lane": error.lane.value,
                        "maximum_admitted": error.maximum_admitted,
                    },
                },
            ) from error

    async def stop_call(request: Request, path: str) -> JSONResponse:
        """Forward one Stop body unchanged on the Stop lane; never busy, never 4xx.

        The Stop lane has no admission limit (contract 1.10): a Stop waits
        only behind Stops. A refusal from Headless is relayed as it is.
        """

        body = _json_object_or_empty(await request.body())
        try:
            response = await execution_controls.stop(
                lambda: JSONResponse(content=client.request("POST", path, body=body))
            )
        except HeadlessClientError as error:
            raise _translate(error) from error
        if getattr(request.state, "recognized_stop_close_connection", False):
            response.headers["Connection"] = "close"
        return response

    @router.get("/api/runtime")
    def runtime() -> dict[str, Any]:
        return _call(client.runtime)

    @router.get("/api/manager/status")
    def manager_status() -> dict[str, Any]:
        return _call(client.manager_status)

    # Component model v2: pass-through.

    @router.get("/api/components")
    def components() -> list[Any]:
        return _call(client.components)

    @router.post("/api/components/actions", status_code=202)
    def component_group_action(body: ComponentGroupActionRequest) -> dict[str, Any]:
        return _call(
            lambda: client.component_actions(body.action, body.component_ids)
        )

    @router.post("/api/components/{component_id}/actions", status_code=202)
    def component_action(
        component_id: Annotated[str, Path(min_length=1, max_length=256)],
        body: ComponentActionRequest,
    ) -> dict[str, Any]:
        return _call(lambda: client.component_action(component_id, body.action))

    @router.get("/api/components/{component_id}/recover-enable/preflight")
    def component_recovery_preflight(
        component_id: Annotated[str, Path(min_length=1, max_length=256)],
    ) -> dict[str, Any]:
        return _call(lambda: client.component_recovery_preflight(component_id))

    @router.post("/api/components/{component_id}/recover-enable", status_code=202)
    def component_recover_enable(
        component_id: Annotated[str, Path(min_length=1, max_length=256)],
        body: RecoveryPreflightConfirmation,
    ) -> dict[str, Any]:
        return _call(lambda: client.component_recover_enable(
            component_id, _forwarded(body)
        ))

    @router.post("/api/components/recover-enable", status_code=202)
    def component_recover_enable_group(body: RecoveryGroupRequest) -> dict[str, Any]:
        return _call(lambda: client.request(
            "POST", "/api/components/recover-enable", body=_forwarded(body)
        ))

    @router.get("/api/cell/latch")
    def cell_latch() -> dict[str, Any]:
        return _call(client.cell_latch)

    @router.get("/api/io")
    def io_signals() -> list[Any]:
        return _call(client.io_signals)

    @router.get("/api/execution/global-rules")
    def global_rules() -> dict[str, Any]:
        return _call(client.global_rules)

    @router.get("/api/execution/operation-progress")
    def operation_progress() -> dict[str, Any]:
        return _call(client.operation_progress)

    @router.get("/api/versions")
    def running_versions() -> dict[str, Any]:
        return _call(client.versions)

    @router.get("/api/error-catalog")
    def error_catalog() -> dict[str, Any]:
        return _call(client.error_catalog)

    @router.get("/api/cell/authoring-admission")
    def authoring_admission() -> dict[str, Any]:
        return _call(client.authoring_admission)

    @router.post("/api/io/{signal_id:path}/set")
    def set_io_output(
        signal_id: Annotated[str, Path(min_length=1, max_length=256)],
        body: SetOutputRequest,
    ) -> dict[str, Any]:
        return _call(lambda: client.set_io_output(signal_id, body.value))

    @router.get("/api/program/readiness")
    def program_readiness() -> dict[str, Any]:
        return _call(client.program_readiness)

    @router.get("/api/manager/graph")
    def manager_graph() -> dict[str, Any]:
        return _call(client.manager_graph)

    @router.get("/api/manager/diff")
    def manager_diff() -> dict[str, Any]:
        return _call(client.manager_diff)

    @router.get("/api/node-environment")
    def node_environment() -> dict[str, Any]:
        return _call(client.node_environment)

    @router.get("/api/source-model")
    def source_model() -> dict[str, Any]:
        try:
            return read_active_source_model_context(state).payload
        except (
            ActiveNodeEnvironmentProjectionError,
            ActiveSourceModelProjectionError,
        ) as error:
            raise HTTPException(
                status_code=error.status_code,
                detail={"code": error.code, "message": str(error)},
            ) from error

    @router.get("/api/scenarios/current")
    def current_scenario() -> dict[str, Any]:
        try:
            return state.current_scenario()
        except HeadlessClientError as error:
            raise _translate(error) from error

    @router.get("/api/site-settings")
    def site_settings() -> dict[str, Any]:
        return _call(client.site_settings)

    @router.get("/api/program/applied")
    def program_applied() -> dict[str, Any]:
        return _call(client.program_applied)

    @router.get("/api/program/applied/status")
    def program_applied_status() -> dict[str, Any]:
        # Derived executable/non-executable status of the Applied Program.
        return _call(client.program_applied_status)

    @router.post("/api/program/scene-preparations")
    async def program_scene_prepare(body: ProgramScenePreparationRequest) -> JSONResponse:
        return await control_call(lambda: client.program_scene_prepare(_forwarded(body)))

    @router.get("/api/program/runs")
    def program_runs(
        active_only: bool = False,
        limit: Annotated[int, Query(ge=1, le=4_096)] = 128,
    ) -> dict[str, Any]:
        return _call(
            lambda: client.program_runs(
                active_only=active_only,
                limit=limit,
            )
        )

    @router.post("/api/program/runs")
    async def program_run_start(body: ProgramRunStartRequest) -> dict[str, Any]:
        def submit():
            draft = state.draft_session.snapshot()
            if draft.get("program_revision") != body.draft_program_revision:
                raise HTTPException(
                    status_code=409,
                    detail={
                        "code": "program_run_draft_applied_mismatch",
                        "message": "Run does not identify the current authoritative Draft",
                    },
                )
            _require_applied_authoring_drafts(state)
            _require_no_assistant_turn(state)
            return client.program_run_start(_forwarded(body))

        assert state.authoring_admission is not None
        return await control_call(
            lambda: state.authoring_admission.submit_workspace_fenced(submit)
        )

    @router.get("/api/cycle/status")
    def program_cycle_status() -> dict[str, Any]:
        return _call(client.program_cycle_status)

    @router.post("/api/program/cycle/reset")
    async def program_cycle_reset(
        body: ProgramCycleResetRequest,
    ) -> dict[str, Any]:
        return await control_call(
            lambda: client.program_cycle_reset(_forwarded(body))
        )

    @router.get("/api/program/runs/{program_run_id}/runtime-controls")
    def program_runtime_controls(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        application_start_id: str | None = None,
    ) -> dict[str, Any]:
        return _call(lambda: client.request(
            "GET",
            _run_path(program_run_id, "/runtime-controls"),
            params=_start_params(application_start_id),
        ))

    @router.get("/api/program/runs/{program_run_id}/blackboard-values")
    def program_runtime_blackboard_values(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        application_start_id: str | None = None,
    ) -> dict[str, Any]:
        """Read-only: the run's declared keys with their current values."""
        return _call(lambda: client.request(
            "GET",
            _run_path(program_run_id, "/blackboard-values"),
            params=_start_params(application_start_id),
        ))

    def require_control_path(program_run_id: int, body: Any) -> None:
        if body.program_run_id != program_run_id:
            raise HTTPException(
                status_code=400,
                detail={
                    "code": "program_run_path_invalid",
                    "message": "Program-run identity in path and body must match",
                },
            )

    @router.post("/api/program/runs/{program_run_id}/node-correction-previews")
    def program_node_correction_preview(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        body: ProgramNodeCorrectionPreviewRequest,
    ) -> dict[str, Any]:
        """Advisory preview only: not an execution command or Draft change."""
        require_control_path(program_run_id, body)
        return _call(
            lambda: client.request(
                "POST",
                _run_path(program_run_id, "/node-correction-previews"),
                body=_forwarded(body),
            )
        )

    @router.post("/api/program/runs/{program_run_id}/blackboard-values")
    async def write_runtime_blackboard(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        body: RuntimeBlackboardWriteRequest,
    ) -> dict[str, Any]:
        require_control_path(program_run_id, body)
        return await control_call(
            lambda: client.request(
                "POST",
                _run_path(program_run_id, "/blackboard-values"),
                body=_forwarded(body),
            )
        )

    # Values of the Applied Scenario project; an edit names the project
    # folder the operator saw and the Program runner refuses another.
    @router.get("/api/program/persistent-values")
    def program_persistent_values() -> dict[str, Any]:
        return _call(client.program_persistent_values)

    @router.post("/api/program/persistent-values")
    def set_program_persistent_value(
        body: PersistentKeyValueSetRequest,
    ) -> dict[str, Any]:
        return _call(lambda: client.program_persistent_value_action(
            "set", _forwarded(body)
        ))

    @router.post("/api/program/persistent-values/reset")
    def reset_program_persistent_value(
        body: PersistentKeyValueResetRequest,
    ) -> dict[str, Any]:
        return _call(lambda: client.program_persistent_value_action(
            "reset", _forwarded(body)
        ))

    @router.post("/api/program/persistent-values/clear")
    def clear_program_persistent_values(
        body: PersistentKeyValuesClearRequest,
    ) -> dict[str, Any]:
        return _call(lambda: client.program_persistent_value_action(
            "clear", _forwarded(body)
        ))

    @router.post("/api/program/runs/{program_run_id}/manual-result")
    async def stage_manual_result(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        body: ManualResultStageRequest,
    ) -> dict[str, Any]:
        require_control_path(program_run_id, body)
        return await control_call(
            lambda: client.request(
                "POST",
                _run_path(program_run_id, "/manual-result"),
                body=_forwarded(body),
            )
        )

    @router.post("/api/cycle/recovery-actions")
    async def cycle_recovery_action(
        body: CycleRecoveryActionRequest,
    ) -> dict[str, Any]:
        payload = _forwarded(body)

        def submit():
            if _resumes_execution("execution_recovery", payload):
                _require_applied_authoring_drafts(state)
                _require_no_assistant_turn(state)
            return client.cycle_recovery_action(payload)

        assert state.authoring_admission is not None
        return await control_call(
            lambda: state.authoring_admission.submit_workspace_fenced(submit)
        )

    @router.get("/api/program/runs/{program_run_id}/node-attempts/{node_attempt_id}/inputs")
    def node_attempt_inputs(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        node_attempt_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        application_start_id: Annotated[
            str | None,
            Query(min_length=16, max_length=16, pattern=r"^[0-9a-f]*[1-9a-f][0-9a-f]*$"),
        ] = None,
    ) -> dict[str, Any]:
        return _call(lambda: client.request(
            "GET",
            _run_path(program_run_id, f"/node-attempts/{node_attempt_id}/inputs"),
            params=_start_params(application_start_id),
        ))

    @router.get("/api/program/runs/{program_run_id}")
    def program_run_read(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        application_start_id: str | None = None,
    ) -> dict[str, Any]:
        return _call(lambda: client.request(
            "GET",
            _run_path(program_run_id),
            params=_start_params(application_start_id),
        ))

    # Stop routes: the path segment and the body are forwarded unchanged.
    @router.post("/api/program/runs/{program_run_id}/motion-stop")
    async def program_run_motion_stop(
        program_run_id: str, request: Request
    ) -> JSONResponse:
        return await stop_call(request, _run_path(program_run_id, "/motion-stop"))

    @router.post("/api/program/runs/{program_run_id}/motion-start")
    async def program_run_motion_start(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        body: ProgramSelectionStartRequest,
    ) -> dict[str, Any]:
        if body.program_run_id != program_run_id:
            raise HTTPException(
                status_code=400,
                detail={
                    "code": "program_run_path_invalid",
                    "message": "Program-run identity in path and body must match",
                },
            )
        def submit():
            _require_applied_authoring_drafts(state)
            _require_no_assistant_turn(state)
            return client.request(
                "POST",
                _run_path(program_run_id, "/motion-start"),
                body=_forwarded(body),
            )

        assert state.authoring_admission is not None
        return await control_call(
            lambda: state.authoring_admission.submit_workspace_fenced(submit)
        )

    @router.post("/api/program/runs/{program_run_id}/resume-motion")
    async def program_run_motion_resume(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        body: ProgramSelectionResumeRequest,
    ) -> dict[str, Any]:
        if body.program_run_id != program_run_id:
            raise HTTPException(
                status_code=400,
                detail={
                    "code": "program_run_path_invalid",
                    "message": "Program-run identity in path and body must match",
                },
            )
        def submit():
            _require_applied_authoring_drafts(state)
            _require_no_assistant_turn(state)
            return client.request(
                "POST",
                _run_path(program_run_id, "/resume-motion"),
                body=_forwarded(body),
            )

        assert state.authoring_admission is not None
        return await control_call(
            lambda: state.authoring_admission.submit_workspace_fenced(submit)
        )

    @router.post("/api/program/runs/{program_run_id}/resume-halt")
    async def program_run_resume_halt(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        body: ProgramHaltResumeRequest,
    ) -> dict[str, Any]:
        if body.program_run_id != program_run_id:
            raise HTTPException(
                status_code=400,
                detail={
                    "code": "program_run_path_invalid",
                    "message": ("Program-run identity in path and body must match"),
                },
            )
        def submit():
            _require_applied_authoring_drafts(state)
            _require_no_assistant_turn(state)
            return client.request(
                "POST",
                _run_path(program_run_id, "/resume-halt"),
                body=_forwarded(body),
            )

        assert state.authoring_admission is not None
        return await control_call(
            lambda: state.authoring_admission.submit_workspace_fenced(submit)
        )

    @router.post("/api/program/runs/{program_run_id}/reset")
    async def program_run_discard_halt(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        body: ProgramHaltDiscardRequest,
    ) -> dict[str, Any]:
        if body.program_run_id != program_run_id:
            raise HTTPException(
                status_code=400,
                detail={
                    "code": "program_run_path_invalid",
                    "message": ("Program-run identity in path and body must match"),
                },
            )
        return await control_call(
            lambda: client.request(
                "POST",
                _run_path(program_run_id, "/reset"),
                body=_forwarded(body),
            )
        )

    @router.get("/api/assistant/modes")
    def assistant_modes() -> dict[str, Any]:
        return _call(client.assistant_modes)

    @router.get("/api/assistant/modes/{mode_id}")
    def assistant_mode(
        mode_id: Annotated[
            str,
            Path(min_length=1, max_length=256, pattern=r"^[a-z][a-z0-9.-]*$"),
        ],
    ) -> dict[str, Any]:
        return _call(lambda: client.assistant_mode(mode_id))

    @router.get("/api/manager/apply/status")
    def manager_apply_status(
        apply_id: Annotated[int, Query(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        apply_generation: Annotated[int, Query(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        application_start_id: str | None = None,
    ) -> dict[str, Any]:
        return _call(lambda: client.request(
            "GET",
            "/api/manager/apply/status",
            params=(
                ("apply_id", apply_id),
                ("apply_generation", apply_generation),
                *_start_params(application_start_id),
            ),
        ))

    @router.post("/api/manager/apply/acknowledge")
    def manager_apply_acknowledge(
        apply_id: Annotated[int, Query(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        apply_generation: Annotated[int, Query(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        body: ManagerApplyAcknowledgementRequest,
    ) -> dict[str, Any]:
        # The validated body (its request context and `A`) is forwarded as it is.
        return _call(lambda: client.request(
            "POST",
            "/api/manager/apply/acknowledge",
            params=(("apply_id", apply_id), ("apply_generation", apply_generation)),
            body=_forwarded(body, exclude_none=True),
        ))

    @router.get("/api/execution/diagnostics")
    def execution_diagnostics() -> dict[str, Any]:
        return _call(client.execution_diagnostics)

    @router.get("/api/execution/identity")
    def execution_identity() -> dict[str, Any]:
        return _call(client.execution_identity)

    @router.get("/api/execution/targets")
    def execution_targets() -> dict[str, Any]:
        return _call(client.execution_targets)

    @router.get("/api/execution/control-state")
    def execution_control_state() -> dict[str, Any]:
        return _call(client.execution_control_state)

    @router.post("/api/execution/io-signals/read")
    def execution_read_io_signal(body: IoSignalReadRequest) -> dict[str, Any]:
        return _call(lambda: client.read_io_signal(_forwarded(body)))

    @router.post("/api/execution/frame-pose")
    def execution_read_frame_pose(body: FramePoseReadRequest) -> dict[str, Any]:
        try:
            return client.read_frame_pose(_forwarded(body, exclude_none=True))
        except HeadlessClientError as error:
            raise headless_client_http_exception(error) from error

    @router.post("/api/execution/io-signals/mock-input")
    def execution_set_mock_io_input(body: MockIoInputRequest) -> dict[str, Any]:
        # Simulation of a Mock source: no Draft fence, no motion admission.
        return _call(lambda: client.set_mock_io_input(_forwarded(body)))

    @router.post("/api/execution/signal-recordings/marks")
    def execution_mark_signal_recording(body: SignalRecordingMarkRequest) -> dict[str, Any]:
        # An operator mark, not a motion command: no Draft fence.
        return _call(lambda: client.mark_signal_recording(_forwarded(body)))

    @router.get("/api/control/state")
    def control_projection() -> dict[str, Any]:
        return _call(client.control_projection)

    @router.post(
        "/api/control/commands",
        openapi_extra=_documented_body(ExecutionCommandRequestDTO),
    )
    async def submit_control_command(request: Request) -> JSONResponse:
        # Headless ages the command's freshness to this receipt, so Composer's
        # own work below (lock, Draft check, forwarding) never expires it.
        received_monotonic_ns = time.monotonic_ns()
        received = _json_object_or_empty(await request.body())
        envelope = received.get("command_envelope")
        kind = envelope.get("command_kind") if isinstance(envelope, dict) else None
        if isinstance(kind, str) and is_stop_command(kind):
            # A Stop kind is forwarded unchanged, valid or not (D11).
            return await stop_call(request, "/api/control/commands")
        try:
            body = ExecutionCommandRequestDTO.model_validate(received)
        except ValidationError as error:
            raise RequestValidationError(error.errors(include_url=False)) from error
        kind = body.command_envelope.command_kind
        start = kind in {
            "program_run", "program_motion_start", "program_motion_resume",
            "program_resume_halt", "operation_start", "execution_recovery",
        }
        command = _forwarded(body)

        def submit():
            if start and _resumes_execution(kind, command.get("payload")):
                _require_applied_authoring_drafts(state)
                _require_no_assistant_turn(state)
            return client.submit_control_command(
                command, received_monotonic_ns=received_monotonic_ns
            )

        assert state.authoring_admission is not None
        return await control_call(
            lambda: (
                state.authoring_admission.submit_workspace_fenced(submit)
                if start else submit()
            ),
        )

    @router.post("/api/execution/operations")
    async def execution_submit(body: OperationIntentRequest) -> dict[str, Any]:
        def submit():
            # Manual requests address the active runtime, never the Draft.
            # Keep the shared admission serialization and Kernel checks below.
            return client.execute(_forwarded(body))

        assert state.authoring_admission is not None
        return await control_call(
            lambda: state.authoring_admission.submit_workspace_fenced(submit)
        )

    @router.post("/api/execution/motion-previews")
    def execution_preview_motion(
        body: OperationIntentRequest,
    ) -> dict[str, Any]:
        operation = _forwarded(body)
        try:
            return client.preview_motion(operation)
        except HeadlessClientError as error:
            translated = _translate(error)
            response = error.response
            if isinstance(response, dict) and response.get("ok") is False:
                diagnostic = response.get("diagnostic_preview")
                forbidden = {"preview_receipt", "receipt_digest", "token", "approval_token", "commit_eligible"}
                motion = operation["participants"][0]["payload"].get("motion")
                expected = motion.get("joint_names") if isinstance(motion, dict) and motion.get("kind") == "joint_goal" else None
                try:
                    valid = (not forbidden.intersection(response)
                             and _motion_path_preview_valid(diagnostic, expected, diagnostic=True)
                             and len(_canonical_json(response)) <= MOTION_PATH_PREVIEW_MAX_BYTES
                             and len(JSONResponse(content={"detail": {
                                 **translated.detail, "diagnostic_preview": diagnostic,
                             }}).body) <= MOTION_PATH_PREVIEW_MAX_BYTES)
                except (ValueError, TypeError, UnicodeError, HeadlessApiError):
                    valid = False
                if valid:
                    translated.detail["diagnostic_preview"] = diagnostic
            raise translated from error

    @router.post("/api/execution/manual-handover")
    def execution_read_manual_handover(
        body: OperationIntentRequest,
    ) -> dict[str, Any]:
        return _call(lambda: client.read_manual_handover(_forwarded(body)))

    @router.post("/api/execution/capability-command-previews")
    def execution_preview_capability_command(
        body: OperationIntentRequest,
    ) -> dict[str, Any]:
        return _call(
            lambda: client.preview_capability_command(_forwarded(body))
        )

    @router.get("/api/execution/operations/{operation_id}")
    def execution_read(
        operation_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        application_start_id: str | None = None,
    ) -> dict[str, Any]:
        return _call(lambda: client.request(
            "GET",
            f"/api/execution/operations/{operation_id}",
            params=_start_params(application_start_id),
        ))

    @router.post("/api/execution/pick-place/plans/pick")
    def execution_plan_pick(
        body: PickSequencePlanningRequest,
    ) -> dict[str, Any]:
        return _call(lambda: client.plan_pick(_forwarded(body)))

    @router.post("/api/execution/pick-place/plans/place")
    def execution_plan_place(
        body: PlaceSequencePlanningRequest,
    ) -> dict[str, Any]:
        return _call(lambda: client.plan_place(_forwarded(body)))

    # Pick/place planning jobs (OD-213 (1)): state, result once done, cancel,
    # release; each answered at once.
    @router.get("/api/execution/pick-place/plans/{job_id}")
    def execution_read_planning_job(
        job_id: Annotated[str, Path(min_length=1, max_length=96)],
    ) -> dict[str, Any]:
        return _call(lambda: client.read_planning_job(job_id))

    @router.post("/api/execution/pick-place/plans/{job_id}/cancel")
    def execution_cancel_planning_job(
        job_id: Annotated[str, Path(min_length=1, max_length=96)],
    ) -> dict[str, Any]:
        return _call(lambda: client.cancel_planning_job(job_id))

    @router.post("/api/execution/pick-place/plans/{job_id}/release")
    def execution_release_planning_job(
        job_id: Annotated[str, Path(min_length=1, max_length=96)],
    ) -> dict[str, Any]:
        return _call(lambda: client.release_planning_job(job_id))

    def require_matching_operation(
        path_operation_id: int,
        body_operation_id: int,
    ) -> None:
        if path_operation_id != body_operation_id:
            raise HTTPException(
                status_code=400,
                detail={
                    "code": "execution_operation_path_invalid",
                    "message": (
                        "operation identity in the path and request body must match"
                    ),
                },
            )

    @router.post("/api/execution/operations/{operation_id}/reset")
    async def execution_reset(
        operation_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        body: OperationResetRequest,
    ) -> dict[str, Any]:
        require_matching_operation(operation_id, body.operation_id)
        return await control_call(
            lambda: client.request(
                "POST",
                f"/api/execution/operations/{operation_id}/reset",
                body=_forwarded(body),
            )
        )

    @router.post(
        "/api/execution/stops", openapi_extra=_documented_body(StopIntentRequest)
    )
    async def execution_stop(request: Request) -> JSONResponse:
        return await stop_call(request, "/api/execution/stops")

    @router.post(
        "/api/execution/stop-all",
        openapi_extra=_documented_body(FullStopIntentRequest),
    )
    async def execution_stop_all(request: Request) -> JSONResponse:
        return await stop_call(request, "/api/execution/stop-all")

    @router.post(
        "/api/execution/halt",
        openapi_extra=_documented_body(FullStopIntentRequest),
    )
    async def execution_halt(request: Request) -> JSONResponse:
        return await stop_call(request, "/api/execution/halt")

    @router.post("/api/execution/runtime-scale-control")
    async def execution_set_runtime_scale_control(
        body: RuntimeScaleControlRequest,
    ) -> dict[str, Any]:
        return await control_call(
            lambda: client.set_runtime_scale_control(_forwarded(body))
        )

    @router.get("/api/execution/runtime-scale-control")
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
    ) -> dict[str, Any]:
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
        return _call(
            lambda: client.runtime_scale_control(selector.model_dump(mode="json"))
        )

    @router.get("/api/scene")
    def scene() -> dict[str, Any]:
        return _call(client.scene)

    @router.post("/api/scene/transactions")
    def scene_commit(body: ComposerSceneTransactionRequest):
        owner_request = SceneTransactionRequest.model_validate(
            _forwarded(
                body,
                exclude={"expected_draft_id", "expected_draft_revision", "expected_authoring_workspace"},
            )
        )

        def commit_owner_scene():
            return _call_scene(
                lambda: client.commit_scene_transaction(
                    _forwarded(
                        owner_request,
                        exclude={"program_reset_scene_authorization"},
                    )
                ),
                owner_request,
            )

        if body.expected_authoring_workspace is not None:
            if state.authoring_admission is None:
                raise HTTPException(503, detail={"code": "authoring_not_ready", "message": "Authoring admission is unavailable"})

            def submit_closed_scene():
                state.authoring_workspace.require_identity(body.expected_authoring_workspace.identity())
                return commit_owner_scene()

            try:
                return state.authoring_admission.submit_workspace_fenced(submit_closed_scene)
            except AuthoringWorkspaceError as error:
                raise HTTPException(error.status_code, detail={"code": error.code, "message": str(error)}) from error
        if body.expected_draft_id is None:
            return commit_owner_scene()
        try:
            return state.draft_session.execute_if_current(
                draft_id=body.expected_draft_id,
                expected_revision=body.expected_draft_revision,
                effect=commit_owner_scene,
            )
        except DraftSessionError as error:
            raise HTTPException(
                status_code=error.status_code,
                detail={
                    "code": "scene_transaction_draft_stale",
                    "message": (
                        "Scene edit does not identify the current authoritative Draft"
                    ),
                },
            ) from error

    @router.get("/api/execution/alarms")
    def alarms(
        limit: Annotated[int, Query(ge=0, le=_MAXIMUM_ALARM_PAGE)] = 32,
        states: Annotated[list[str] | None, Query(max_length=4)] = None,
        ordering: Literal["default", "attention_newest"] = "default",
    ) -> dict[str, Any]:
        return _call(
            lambda: client.alarms(
                limit=limit,
                states=states or (),
                ordering=ordering,
            )
        )

    @router.get("/api/execution/alarms/metrics")
    def alarm_metrics() -> dict[str, Any]:
        return _call(client.alarm_metrics)

    @router.post("/api/execution/alarms/{condition_id}/acknowledge")
    def acknowledge_alarm(
        condition_id: Annotated[str, Path(pattern=r"^condition-[0-9a-f]{24}$")],
        body: AcknowledgeAlarmRequest,
    ) -> dict[str, Any]:
        return _call(lambda: client.acknowledge_alarm(condition_id, _forwarded(body)))

    @router.post("/api/execution/alarms/acknowledge-all")
    def acknowledge_all(body: AcknowledgeAllAlarmsRequest) -> dict[str, Any]:
        return _call(lambda: client.acknowledge_all(_forwarded(body)))

    @router.get("/api/execution/history")
    def history(
        query: Annotated[HistorianReadQuery, Query()],
    ) -> dict[str, Any]:
        """Read committed History summaries.

        To follow finished node attempts, request event_types=program_node_attempt_finished
        with after_sequence and continue with next_after_sequence when present. Read a
        summary's sequence through the History detail route for the full record.
        """
        # The bounded history page can still be large. This synchronous route
        # already runs in a read worker; encode there so history pressure does
        # not stall the event loop used by execution controls.
        return Response(
            content=_call(
                lambda: client.history_payload(params=query.query_parameters())
            ),
            media_type="application/json",
        )

    @router.get("/api/execution/history/export")
    def history_export(query: Annotated[HistorianQueryRequest, Query()]) -> Response:
        return Response(
            content=_call(
                lambda: client.get_json_payload(
                    "/api/execution/history/export", params=query.query_parameters()
                )
            ),
            media_type="application/json",
            headers={
                "Content-Disposition": 'attachment; filename="manyforge-events.json"'
            },
        )

    @router.get("/api/execution/history/captures")
    def history_captures(
        query: Annotated[HistorianCaptureRequest, Query()]
    ) -> dict[str, Any]:
        return _call(
            lambda: client.history_captures(
                params=[(key, value) for key, value in query.model_dump(exclude_none=True).items()]
            )
        )

    @router.get("/api/execution/history/discovery")
    def history_discovery(
        query: Annotated[HistorianDiscoveryRequest, Query()]
    ) -> Response:
        return Response(
            content=_call(
                lambda: client.get_json_payload(
                    "/api/execution/history/discovery",
                    params=query.model_dump(exclude_none=True),
                )
            ),
            media_type="application/json",
        )

    @router.get("/api/debug/export")
    def debug_export(query: Annotated[HistorianDebugRequest, Query()]) -> Response:
        return Response(
            content=_call(
                lambda: client.get_json_payload(
                    "/api/debug/export",
                    params=query.history_query().query_parameters()
                    + ([("trace_cursor", query.trace_cursor)] if query.trace_cursor else []),
                )
            ),
            media_type="application/json",
            headers={
                "Content-Disposition": 'attachment; filename="manyforge-debug.json"'
            },
        )

    @router.get("/api/debug/export/ros2-medkit")
    def normalized_trace_export(
        query: Annotated[HistorianDebugRequest, Query()]
    ) -> Response:
        return Response(
            content=_call(
                lambda: client.get_json_payload(
                    "/api/debug/export/ros2-medkit",
                    params=query.history_query().query_parameters(),
                )
            ),
            media_type="application/json",
            headers={
                "Content-Disposition": 'attachment; filename="manyforge-trace.json"'
            },
        )

    @router.get("/api/execution/history/health")
    def historian_health() -> dict[str, Any]:
        return _call(client.historian_health)

    @router.get("/api/execution/program-runs/{program_run_id}/admitted-speeds")
    def program_run_admitted_speeds(
        program_run_id: Annotated[int, Path(ge=1, le=_MAXIMUM_SAFE_INTEGER)],
        application_start_id: str | None = None,
    ) -> dict[str, Any]:
        return _call(lambda: client.request(
            "GET",
            f"/api/execution/program-runs/{program_run_id}/admitted-speeds",
            params=_start_params(application_start_id),
        ))

    @router.get("/api/skills")
    def skills() -> dict[str, Any]:
        return _call(lambda: client.request("GET", "/api/skills"))

    @router.post("/api/skills/expand")
    def expand_skill(body: SkillExpansionRequest) -> dict[str, Any]:
        return _call(
            lambda: client.request("POST", "/api/skills/expand", body=body.model_dump())
        )

    @router.get("/api/program/diagnostics/health")
    def program_diagnostic_health() -> dict[str, Any]:
        return _call(lambda: client.request("GET", "/api/program/diagnostics/health"))

    @router.get("/api/execution/history/{sequence}")
    def historian_detail(
        sequence: Annotated[int, Path(ge=1, le=9_007_199_254_740_991)],
    ) -> dict[str, Any]:
        return _call(lambda: client.history_detail(sequence))

    @router.get("/api/execution/history/events/{event_id}")
    def historian_event(
        event_id: Annotated[str, Path(pattern=HISTORY_EVENT_ID_PATTERN)],
    ) -> dict[str, Any]:
        return _call(lambda: client.history_event(event_id))

    return router


__all__ = ["create_headless_router"]
