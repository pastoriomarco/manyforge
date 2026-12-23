"""Editable Scenario Save/Load routes over existing authoring owners."""

from __future__ import annotations

from collections.abc import Callable
from copy import deepcopy
from dataclasses import dataclass
import logging
from pathlib import Path
from typing import Any, NoReturn
import uuid

from fastapi import APIRouter, HTTPException, Query
from fastapi.responses import JSONResponse
from fastapi.routing import APIRoute
from manyforge_behavior.program import (
    Program, ProgramFormatUnsupported,
    require_program_format,
)
from manyforge_behavior.canonical_artifact import canonical_json_bytes, raw_sha256_digest
from manyforge_behavior.model_source_capture import (
    ModelSourceCaptureError,
    capture_deployment_model_sources,
)
from manyforge_behavior.model_source_capture import SceneMeshPathError
from manyforge_headless_api.client import HeadlessClientError
from pydantic import BaseModel, ConfigDict, Field

from .application_identity import (
    ApplicationStartIdText,
    RequestKeyText,
    format_application_start_id,
    new_request_key,
    parse_application_start_id,
)
from .authoring_admission import (
    AuthoringMutationEnvelope,
    OperationEffects,
    draft_session_http_exception,
    headless_client_http_exception,
    raise_operation_failure,
    raise_save_failure,
    refused_before_effect,
    scenario_artifact_http_exception,
)
from .authoring_forest import (
    AuthoringForestError,
    derive_candidate,
    empty_authoring,
    validate_invariants,
)
from .authoring_identity import canonical_digest
from .authoring_admission import AuthoringOperationError
from .authoring_forest import adopt_active_catalog
from .authoring_workspace import (
    AuthoringWorkspaceError,
    AuthoringWorkspaceIdentity,
    scenario_project_facts,
)
from .authoring_workspace_fence import (
    commit_draft_edit,
    commit_local_authoring,
    require_captured_workspace_identity,
)
from .deployment_draft import DeploymentDraftError
from .deployment_intent import DeploymentIntentError, rebase_deployment_intent_sources
from manyforge_behavior.model_source_capture import rebase_program_scene_mesh_paths
from .draft_session import ComposerDraftSession, DraftSessionError, is_empty_program
from .apply_orchestration import (
    ApplyRefused,
    Preview,
    apply_accepted,
    candidate_preview,
    require_no_motion,
)
from .deployment_defaults import with_defaults
from .routes_deployment_draft import (
    HeadlessApplyPorts,
    _workspace as deployment_workspace,
    apply_slot,
    deployment_unapplied,
    orchestrated_apply,
    prepare_deployment_discard,
    prepare_deployment_saved_baseline,
    read_applied_deployment,
    server_admission_generation,
)
from .routes_draft import (
    _workspace as program_workspace,
    applied_program_authoring,
    prepare_program_discard,
    prepare_program_saved_baseline,
)
from .scenario_artifacts import (
    SCENARIO_NAME_PATTERN,
    SCENARIO_PROJECT_MEMBERS,
    UNTITLED_SCENARIO_PATH,
    ScenarioArtifactError,
    build_scenario_document,
    capture_scenario_artifact,
    capture_scenario_artifact_with_diagnostics,
    discover_scenario_artifacts,
    export_scenario_artifact,
    require_unapplied_edits_excluded,
    save_scenario_artifact,
    scenario_project_path,
    scenario_project_stem,
)
from .scenario_upgrade import check_scenario_upgrade, upgrade_scenario
from .state import ComposerState, canonical_project_path

_LOGGER = logging.getLogger(__name__)

_DTO = ConfigDict(populate_by_name=True, extra="forbid", allow_inf_nan=False)


class _ScenarioFence(BaseModel):
    model_config = _DTO

    draft_id: str = Field(alias="draftId", min_length=1, max_length=256)
    expected_draft_revision: int = Field(
        alias="expectedDraftRevision", ge=0, le=9_007_199_254_740_991
    )
    deployment_draft_id: str = Field(
        alias="deploymentDraftId", min_length=1, max_length=256
    )
    expected_deployment_draft_revision: int = Field(
        alias="expectedDeploymentDraftRevision", ge=0, le=9_007_199_254_740_991
    )
    expected_workspace_epoch: str = Field(
        alias="expectedWorkspaceEpoch", min_length=1, max_length=256
    )
    expected_workspace_revision: int = Field(
        alias="expectedWorkspaceRevision", ge=1, le=9_007_199_254_740_991
    )
    expected_admission_generation: int = Field(
        alias="expectedAdmissionGeneration", ge=1, le=9_007_199_254_740_991
    )
    application_start_id: ApplicationStartIdText = Field(alias="applicationStartId")
    request_key: RequestKeyText = Field(alias="requestKey")

    def admission_envelope(self) -> AuthoringMutationEnvelope:
        return AuthoringMutationEnvelope(
            expected_admission_generation=self.expected_admission_generation,
            application_start_id=parse_application_start_id(self.application_start_id),
            request_key=bytes.fromhex(self.request_key),
        )

    def require_workspace_fence(
        self, identity: AuthoringWorkspaceIdentity
    ) -> None:
        require_captured_workspace_identity(
            self.expected_workspace_epoch,
            self.expected_workspace_revision,
            identity,
        )


class SaveScenarioDocumentRequest(_ScenarioFence):
    """Save the Scenario as ``<directory>/<name>.scenario``.

    The one Scenario name is also written as its scenario_id and manifest name;
    the description stays free text.
    """

    directory: str = Field(min_length=1, max_length=4096)
    name: str = Field(pattern=SCENARIO_NAME_PATTERN)
    description: str = Field(default="", max_length=4096)
    confirm_overwrite: bool = Field(default=False, alias="confirmOverwrite")
    # Save writes only what is applied (OD-365): with unapplied Draft edits
    # it writes the Applied state only on this confirmation.
    confirm_unapplied_excluded: bool = Field(
        default=False, alias="confirmUnappliedExcluded"
    )


class LoadScenarioDocumentRequest(_ScenarioFence):
    """The fence of one server-run Load, built by :func:`_server_load_request`."""

    path: str = Field(min_length=1, max_length=4096)


class ScenarioLoadRequest(BaseModel):
    """`POST /api/scenario/load` body. With an unsaved Draft the
    Load is refused unless the caller confirms `discard_unsaved`."""

    model_config = _DTO

    path: str = Field(min_length=1, max_length=4096)
    discard_unsaved: bool = False
    # The command's identity (OD-214): the same key again returns its row.
    request_key: RequestKeyText


class ScenarioUpgradeRequest(BaseModel):
    """`POST /api/scenario-documents/upgrade` body: upgrade the Scenario
    folder at `path` in place, keeping the original as its backup."""

    model_config = _DTO

    path: str = Field(min_length=1, max_length=4096)
    # The command's identity: the same key again finds the Scenario current
    # and changes nothing.
    request_key: RequestKeyText


class ScenarioEmptyRequest(BaseModel):
    """`POST /api/scenario/new` body: refused with
    an unsaved Draft unless the caller confirms `discard_unsaved`."""

    model_config = _DTO

    discard_unsaved: bool = False
    # The command's identity (OD-214): the same key again returns its row.
    request_key: RequestKeyText


def _server_load_request(
    state: ComposerState, path: str, identity: AuthoringWorkspaceIdentity
) -> LoadScenarioDocumentRequest:
    """The captured Drafts and workspace and the current admission, as the
    fence of a Load."""

    return LoadScenarioDocumentRequest(
        path=path,
        draft_id=identity.program_draft_id,
        expected_draft_revision=identity.program_draft_revision,
        deployment_draft_id=identity.deployment_draft_id,
        expected_deployment_draft_revision=identity.deployment_draft_revision,
        expected_workspace_epoch=identity.workspace_epoch,
        expected_workspace_revision=identity.workspace_revision,
        expected_admission_generation=server_admission_generation(state),
        # A server-originated request: Composer's own `A` and a fresh key.
        application_start_id=format_application_start_id(state.application_start_id),
        request_key=new_request_key().hex(),
    )


class DiscardScenarioRequest(_ScenarioFence):
    """Return every Draft with unapplied changes to its Applied state."""


class ExportScenarioDocumentRequest(_ScenarioFence):
    destination_path: str = Field(
        alias="destinationPath", min_length=1, max_length=4096
    )


class DeriveScenarioDocumentRequest(BaseModel):
    """`POST /api/scenario-documents/derive` body (OD-473): a new Scenario
    project at ``destination`` (``<directory>/<name>.scenario``) from the
    Applied Deployment and ``program``, the root node of its Program (the node
    shape ``tree_draft_insert_node`` takes). The workspace never changes, so
    no Draft fence; Loading the result is an ordinary Load."""

    model_config = _DTO

    destination: str = Field(min_length=1, max_length=4096)
    program: dict[str, Any]
    description: str = Field(default="", max_length=4096)
    # The command's identity: the same content again at the same destination
    # answers `derived` without writing.
    request_key: RequestKeyText = Field(alias="requestKey")


def _raise(error: Exception) -> NoReturn:
    if isinstance(error, ModelSourceCaptureError):
        raise scenario_artifact_http_exception(ScenarioArtifactError(
            error.code or "scenario_model_source_unavailable", str(error),
            status_code=409,
        )) from error
    if isinstance(error, SceneMeshPathError):
        raise scenario_artifact_http_exception(ScenarioArtifactError(
            error.code, str(error), status_code=409,
        )) from error
    if isinstance(error, HeadlessClientError):
        raise headless_client_http_exception(error) from error
    if isinstance(error, ScenarioArtifactError):
        raise scenario_artifact_http_exception(error) from error
    if isinstance(error, DeploymentDraftError):
        raise HTTPException(
            status_code=error.status_code,
            detail={"code": error.code, "message": str(error)},
        ) from error
    if isinstance(error, DraftSessionError):
        raise draft_session_http_exception(error) from error
    if isinstance(error, AuthoringForestError):
        raise HTTPException(
            status_code=400,
            detail={"code": error.code, "message": str(error)},
        ) from error
    if isinstance(error, AuthoringOperationError):
        raise HTTPException(
            status_code=409,
            detail={"code": error.code, "message": str(error)},
        ) from error
    if isinstance(error, AuthoringWorkspaceError):
        detail: dict[str, Any] = {"code": error.code, "message": str(error)}
        if isinstance(error.detail, dict) and "workspace" in error.detail:
            detail["workspace"] = error.detail["workspace"]
        raise HTTPException(status_code=error.status_code, detail=detail) from error
    raise error


def _version() -> str:
    path = Path(__file__).resolve().parents[2] / "VERSION"
    try:
        value = path.read_text(encoding="utf-8").strip()
    except OSError:
        return "development"
    return value or "development"


def _default_directory(state: ComposerState) -> str | None:
    for root_value in state.allowed_fs_roots:
        root = Path(root_value)
        examples = root / "examples"
        if examples.is_dir() and not examples.is_symlink():
            return str(examples.resolve())
    return state.allowed_fs_roots[0] if state.allowed_fs_roots else None


def _program_post_state(
    state: ComposerState,
    authoring: dict[str, Any] | None,
    program: Program | None,
    diagnostics: list[dict[str, str]],
) -> dict[str, Any]:
    current = state.draft_session.retained_state()
    return {
        "schema_version": current["schema_version"],
        "draft_id": f"draft-scenario-{uuid.uuid4().hex}",
        "draft_revision": 0 if authoring is None else 1,
        "authoring": deepcopy(authoring),
        "program": None if program is None else program.to_dict(),
        "diagnostics": deepcopy(diagnostics),
        "saved_path": None,
        "saved_program_revision": None,
        "saved_document": None,
    }


def _deployment_post_state(
    state: ComposerState,
    deployment: dict[str, Any] | None,
) -> dict[str, Any]:
    current = state.deployment_draft_session.retained_state()
    return {
        "schema_version": current["schema_version"],
        "draft_id": f"deployment-draft-scenario-{uuid.uuid4().hex}",
        "draft_revision": 0 if deployment is None else 1,
        "document": deepcopy(deployment),
        "saved_path": None,
        "saved_document": None,
    }


def _workspace_post_state(
    state: ComposerState,
    authoring: dict[str, Any] | None,
    program: Program | None,
    diagnostics: list[dict[str, str]],
    deployment: dict[str, Any] | None,
) -> dict[str, Any]:
    return {
        "schema_version": "manyforge.composer_authoring_workspace.v2",
        "program": _program_post_state(state, authoring, program, diagnostics),
        "deployment": _deployment_post_state(state, deployment),
    }


@dataclass(frozen=True, slots=True)
class _OpenedScenario:
    """One Scenario document read, checked and derived for the Drafts; no
    owner state was changed."""

    document: dict[str, Any]
    source_path: str
    source_digest: str
    source_diagnostics: list[dict[str, str]]
    program: Program | None
    diagnostics: list[dict[str, str]]
    # The Program and Deployment Draft states that open it, with the captured
    # files as their Saved baselines.
    post_state: dict[str, Any]

    def project_facts(self) -> dict[str, Any]:
        return scenario_project_facts(
            self.document,
            document_path=self.source_path,
            source_document_digest=self.source_digest,
            source_diagnostics=self.source_diagnostics,
        )


def _capture_scenario_drafts(state: ComposerState, path: str) -> _OpenedScenario:
    """Read the Scenario at ``path`` and prepare the Drafts that open it."""

    authoring_catalog = state.node_catalog
    (document, source_path, source_digest, source_diagnostics) = (
        capture_scenario_artifact_with_diagnostics(
            path, allowed_roots=state.allowed_fs_roots
        )
    )
    authoring = document["program_draft"]
    deployment = document["deployment_draft"]
    program: Program | None = None
    diagnostics: list[dict[str, str]] = []
    if authoring is not None:
        try:
            require_program_format(authoring, supported_api_version="manyforge.program.v5")
            adopt_active_catalog(authoring, authoring_catalog)
            validate_invariants(authoring, authoring_catalog)
            program, diagnostics = derive_candidate(authoring, authoring_catalog)
        except ProgramFormatUnsupported as error:
            raise ScenarioArtifactError(
                error.code, str(error), details=error.details
            ) from error
        except AuthoringForestError as error:
            raise ScenarioArtifactError(
                "scenario_program_draft_invalid",
                f"{source_path}: program_draft: {error}",
            ) from error
    program_missing = program is None and not is_empty_program(authoring)
    if program_missing or deployment is None:
        # The missing member and the first typed diagnostic of a
        # Program that cannot be built, sent under ``details`` where
        # the panel reads them.
        incomplete_details: dict[str, Any] = {
            "member": SCENARIO_PROJECT_MEMBERS[
                "program_draft" if program_missing else "deployment_draft"
            ],
            "diagnostic_count": len(diagnostics) if program_missing else 0,
        }
        if program_missing and diagnostics:
            incomplete_details["cause_code"] = diagnostics[0]["code"]
            incomplete_details["path"] = diagnostics[0]["path"]
        raise refused_before_effect(409, {
            "code": "scenario_activation_incomplete",
            "message": "only a complete v2 Scenario document can be loaded",
            "details": incomplete_details,
        })
    post_state = _workspace_post_state(
        state, authoring, program, diagnostics, deployment
    )
    # Load establishes Saved from the exact captured source, independently
    # of whether the subsequent Apply succeeds.
    post_state["program"].update(
        saved_path=str(Path(source_path) / SCENARIO_PROJECT_MEMBERS["program_draft"]),
        saved_program_revision=program.program_revision if program is not None else None,
        saved_document=program.to_dict() if program is not None else deepcopy(authoring),
    )
    post_state["deployment"].update(
        saved_path=str(Path(source_path) / SCENARIO_PROJECT_MEMBERS["deployment_draft"]),
        saved_document=deepcopy(deployment),
    )
    return _OpenedScenario(
        document=document,
        source_path=source_path,
        source_digest=source_digest,
        source_diagnostics=source_diagnostics,
        program=program,
        diagnostics=diagnostics,
        post_state=post_state,
    )


def _prepare_scenario_drafts(
    state: ComposerState, opened: _OpenedScenario
) -> Callable[[], bool]:
    """The no-I/O install that opens the captured Scenario's Drafts.

    Both retained Draft replacements are validated here, outside every owner
    lock; the caller commits them with the project facts as one workspace
    replacement: the successor Program and Deployment identities and the
    Scenario project facts land in a single fenced commit.
    """

    program_replacement = state.draft_session.prepare_load_replacement(
        opened.post_state["program"], state.node_catalog
    )
    deployment_replacement = state.deployment_draft_session.prepare_load_replacement(
        opened.post_state["deployment"],
        source_project_root=opened.source_path,
    )

    def install() -> bool:
        program_changed = state.draft_session.install_prepared_replacement(
            program_replacement
        )
        deployment_changed = (
            state.deployment_draft_session.install_prepared_replacement(
                deployment_replacement
            )
        )
        return program_changed or deployment_changed

    return install


def _document_content_digest(document: dict[str, Any]) -> str:
    """Return the exact identity of the complete persisted Scenario document."""

    return canonical_digest(document)


def _published_content_digest(state: ComposerState, target: str) -> str | None:
    """Return the content identity already published at one exact target.

    A lost response is resolved by rereading the exact target and comparing this
    identity with the content captured for that request; a missing or different
    target returns ``None``, so the ordinary overwrite rules still apply.
    """

    try:
        document, _source, _digest = capture_scenario_artifact(
            target, allowed_roots=state.allowed_fs_roots
        )
    except (ScenarioArtifactError, OSError):
        return None
    try:
        return _document_content_digest(document)
    except (ScenarioArtifactError, OSError, TypeError, ValueError):
        return None


def _require_captured_workspace_fence(
    body: _ScenarioFence, identity: AuthoringWorkspaceIdentity
) -> None:
    """Require the captured composite identity to match the client's fence.

    ``_require_fence`` gives the established typed stale errors; this closes the
    window between that check and the capture, so the bytes written and the
    saved baseline adopted always come from the revision the client fenced.
    """

    require_captured_workspace_identity(
        body.expected_workspace_epoch,
        body.expected_workspace_revision,
        identity,
    )
    if (
        identity.program_draft_id != body.draft_id
        or identity.program_draft_revision != body.expected_draft_revision
        or identity.deployment_draft_id != body.deployment_draft_id
        or identity.deployment_draft_revision
        != body.expected_deployment_draft_revision
    ):
        raise HTTPException(
            status_code=409,
            detail={
                "code": "scenario_workspace_stale",
                "message": (
                    "the authoring workspace advanced while this request was "
                    "captured; refresh the workspace identity and retry"
                ),
                "workspace": identity.as_dict(),
            },
        )


def _require_fence(state: ComposerState, body: _ScenarioFence) -> None:
    state.draft_session.require_identity(
        body.draft_id, body.expected_draft_revision
    )
    state.deployment_draft_session.require_current(
        body.deployment_draft_id,
        body.expected_deployment_draft_revision,
    )


def create_scenario_document_router(state: ComposerState) -> APIRouter:
    router = APIRouter()

    @router.get("/api/scenario-documents")
    def list_documents(
        directory: str | None = Query(default=None, max_length=4096),
    ) -> dict[str, Any]:
        try:
            selected = directory or _default_directory(state)
            current_directory, saved = discover_scenario_artifacts(
                selected,
                allowed_roots=state.allowed_fs_roots,
                manyforge_version=_version(),
            )
            return {
                "api_version": "manyforge.scenario_document_index.v1",
                "directory": current_directory,
                "entries": saved,
            }
        except Exception as error:
            _raise(error)

    @router.get("/api/scenario-documents/upgrade")
    def check_upgrade(
        path: str = Query(min_length=1, max_length=4096),
    ) -> dict[str, Any]:
        """Whether a Scenario saved in an older file format can be upgraded,
        and which conversions apply (``manyforge.scenario_upgrade.v1``,
        ``status`` ``available`` or ``current``). Writes nothing; a part that
        cannot be converted is refused with
        ``scenario_upgrade_conversion_failed``."""

        try:
            return check_scenario_upgrade(
                path, allowed_roots=state.allowed_fs_roots, version=_version()
            )
        except Exception as error:
            _raise(error)

    @router.post("/api/scenario-documents/upgrade")
    def upgrade_document(body: ScenarioUpgradeRequest) -> dict[str, Any]:
        """Upgrade a Scenario saved in an older file format in place, for the
        Load dialog's Upgrade and load (OD-391): the folder is converted as a
        copy, then swapped in; the original stays next to it as the backup
        ``backup_path`` (``status`` ``upgraded``). A current Scenario is left
        alone (``current``). Neither the workspace nor the cell changes; the
        Load that follows is the ordinary one."""

        try:
            return upgrade_scenario(
                body.path,
                allowed_roots=state.allowed_fs_roots,
                version=_version(),
                request_key=body.request_key,
            )
        except Exception as error:
            _raise(error)

    @router.post("/api/scenario-documents/save")
    def save_document(body: SaveScenarioDocumentRequest) -> dict[str, Any]:
        with state.command_records.recording(
            "scenario_save", scenario_id=body.name, path=body.directory
        ):
            return save_scenario(body)

    def save_scenario(body: SaveScenarioDocumentRequest) -> dict[str, Any]:
        saved_path: str | None = None
        # The one effect record of this Save: the HTTP outcome and the claim
        # settlement both come from it, never from an error code.
        effects = OperationEffects()
        try:
            _require_fence(state, body)
            # One immutable composite capture: the project written and the saved
            # baseline adopted come from the same consistent revision, and the
            # identity is rechecked atomically when that baseline is adopted.
            snapshot = state.authoring_workspace.snapshot()
            _require_captured_workspace_fence(body, snapshot.identity)
            # ``as_dict`` is the detached plain-JSON projection; the snapshot's
            # own members are recursively read-only.
            captured_workspace = snapshot.as_dict()
            project = captured_workspace["project"]
            authoring = captured_workspace["program"]["authoring"]
            deployment = captured_workspace["deployment"]["document"]
            target = scenario_project_path(body.directory, body.name)
            saved_folder = Path(target).expanduser().resolve()
            current_target = project["document_path"]
            source_project_root = (
                state.deployment_draft_session.source_project_root
                or current_target
            )
            # Save writes only what is applied, so every saved Scenario
            # reopens (OD-365). A Draft with unapplied edits keeps them, and
            # its Applied document is written and becomes Saved, on the
            # caller's confirmation.
            program_view = program_workspace(state)
            deployment_view = deployment_workspace(state)
            program_unapplied = program_view.get("hasUnappliedChanges") is True
            deployment_differs = deployment_unapplied(deployment_view)
            # Before the first Apply the cell is empty: what is applied is the
            # empty Untitled Scenario, as after New.
            empty_cell = None
            unavailable = program_view["applied"]["unavailableReason"] or {}
            if unavailable.get("code") == "program_applied_selection_not_found":
                empty_cell = _capture_scenario_drafts(
                    state, str(UNTITLED_SCENARIO_PATH)
                ).document
                program_unapplied = authoring != empty_cell["program_draft"]
                deployment_differs = deployment != empty_cell["deployment_draft"]
            require_unapplied_edits_excluded(
                program_unapplied or deployment_differs,
                body.confirm_unapplied_excluded,
            )
            draft_authoring, draft_deployment = authoring, deployment
            if program_unapplied:
                authoring = (
                    applied_program_authoring(state) if empty_cell is None
                    else empty_cell["program_draft"]
                )
            written_source_root = source_project_root
            if deployment_differs and empty_cell is None:
                deployment, applied_root, _identity = read_applied_deployment(state)
                written_source_root = applied_root or source_project_root
            elif deployment_differs:
                deployment = empty_cell["deployment_draft"]
                written_source_root = str(UNTITLED_SCENARIO_PATH)
            complete = (
                isinstance(authoring, dict)
                and isinstance(deployment, dict)
            )
            # Ready when the saved content is exactly what is Applied: both
            # Applied views read at this captured identity, and each written
            # document is the Applied one or a Draft that matches it.
            ready = (
                complete
                and program_view["authoringWorkspace"] == snapshot.identity.as_dict()
                and deployment_view["authoringWorkspace"] == snapshot.identity.as_dict()
                and program_view.get("hasUnappliedChanges") is not None
                and deployment_view["managerApplied"]["deploymentRevision"] is not None
            )
            moved = (
                current_target is not None
                and Path(current_target).resolve() != saved_folder
            )

            def rebased_program(value: Any) -> Any:
                # Saved into another project folder, relative Program scene
                # mesh paths are rebased to it (as model sources are), so they
                # name the same files from the saved project (OD-335).
                if not moved or not isinstance(value, dict):
                    return value
                return rebase_program_scene_mesh_paths(
                    value,
                    source_project_folder=current_target,
                    destination_project_folder=saved_folder,
                )

            rebased_authoring = rebased_program(authoring)
            if rebased_authoring == authoring:
                rebased_authoring = None
            if rebased_authoring is not None:
                authoring = rebased_authoring
                # The saved Program now differs from the Applied one.
                ready = False
            document = build_scenario_document(
                scenario_id=body.name,
                name=body.name,
                description=body.description.strip(),
                program_draft=authoring,
                deployment_draft=deployment,
                manyforge_version=_version(),
                last_known_status=(
                    "ready" if ready else "unknown" if complete else "incomplete"
                ),
            )
            overwrite = body.confirm_overwrite or (
                current_target is not None
                and str(saved_folder) == current_target
            )
            program_save = (
                state.draft_session.prepare_save(
                    draft_id=body.draft_id,
                    expected_revision=body.expected_draft_revision,
                    target_path=str(Path(target) / SCENARIO_PROJECT_MEMBERS["program_draft"]),
                    confirm_overwrite=True,
                )
                if captured_workspace["program"]["candidateAvailable"]
                and not program_unapplied else None
            )
            program_replacement = None
            if program_unapplied:
                # The Draft keeps its edits (rebased with the project); the
                # written Applied Program becomes Saved.
                program_replacement = prepare_program_saved_baseline(
                    state, authoring,
                    str(saved_folder / SCENARIO_PROJECT_MEMBERS["program_draft"]),
                    draft_authoring=rebased_program(draft_authoring),
                )
            elif rebased_authoring is not None:
                # The Program Draft adopts the rebased authoring it saves,
                # with the saved baseline of that content.
                retained = state.draft_session.retained_state()
                rebased_draft, rebased_diagnostics = derive_candidate(
                    deepcopy(rebased_authoring), state.node_catalog
                )
                retained.update(
                    draft_revision=retained["draft_revision"] + 1,
                    authoring=deepcopy(rebased_authoring),
                    program=(
                        rebased_draft.to_dict()
                        if rebased_draft is not None else None
                    ),
                    diagnostics=rebased_diagnostics,
                )
                if program_save is not None and rebased_draft is not None:
                    retained.update(
                        saved_path=str(
                            saved_folder / SCENARIO_PROJECT_MEMBERS["program_draft"]
                        ),
                        saved_program_revision=rebased_draft.program_revision,
                        saved_document=rebased_draft.to_dict(),
                    )
                program_save = None
                program_replacement = state.draft_session.prepare_load_replacement(
                    retained, state.node_catalog
                )
            elif is_empty_program(authoring):
                retained = state.draft_session.retained_state()
                retained.update(
                    saved_path=str(Path(target) / SCENARIO_PROJECT_MEMBERS["program_draft"]),
                    saved_program_revision=None, saved_document=deepcopy(authoring),
                )
                program_replacement = state.draft_session.prepare_load_replacement(retained, state.node_catalog)
            deployment_save = (
                state.deployment_draft_session.prepare_save(
                    draft_id=body.deployment_draft_id,
                    expected_revision=body.expected_deployment_draft_revision,
                    target_path=str(Path(target) / SCENARIO_PROJECT_MEMBERS["deployment_draft"]),
                    confirm_overwrite=True,
                )
                if deployment is not None and not deployment_differs else None
            )
            deployment_replacement = None
            if deployment_differs:
                # The Draft keeps its edits (its sources rebased with the
                # project); the written Applied Deployment becomes Saved.
                def rebased_deployment(value: Any, root: str | None) -> Any:
                    if root is None or Path(root).resolve() == saved_folder:
                        return value
                    return rebase_deployment_intent_sources(
                        value,
                        source_project_root=Path(root),
                        destination_project_root=saved_folder,
                    )

                try:
                    deployment_replacement = prepare_deployment_saved_baseline(
                        state,
                        saved_document=rebased_deployment(deployment, written_source_root),
                        saved_path=str(
                            saved_folder / SCENARIO_PROJECT_MEMBERS["deployment_draft"]
                        ),
                        source_project_root=str(saved_folder),
                        draft_document=(
                            None if draft_deployment is None
                            else rebased_deployment(draft_deployment, source_project_root)
                        ),
                    )
                except DeploymentIntentError as error:
                    raise ScenarioArtifactError(
                        "scenario_deployment_intent_invalid", str(error)
                    ) from error

            def install_saved_baselines() -> bool:
                assert saved_path is not None
                program_changed = (
                    state.draft_session.install_prepared_save(
                        program_save,
                        saved_path=str(Path(saved_path) / SCENARIO_PROJECT_MEMBERS["program_draft"]),
                    ) if program_save is not None else False
                )
                if program_replacement is not None:
                    program_changed = state.draft_session.install_prepared_replacement(program_replacement)
                if deployment_replacement is not None:
                    return state.deployment_draft_session.install_prepared_replacement(
                        deployment_replacement
                    ) or program_changed
                # Saved into another project folder, the written Deployment
                # has its project-relative sources rebased to it; the Draft
                # adopts that content and folder, so paths authored afterwards
                # resolve against the saved project, as the file does.
                rebased = (
                    None
                    if deployment_save is None
                    or source_project_root is None
                    or Path(source_project_root).resolve() == Path(saved_path).resolve()
                    else rebase_deployment_intent_sources(
                        deployment,
                        source_project_root=Path(source_project_root),
                        destination_project_root=Path(saved_path),
                    )
                )
                deployment_changed = (
                    state.deployment_draft_session.install_prepared_save(
                        deployment_save,
                        saved_path=str(Path(saved_path) / SCENARIO_PROJECT_MEMBERS["deployment_draft"]),
                        saved_document=rebased,
                        source_project_root=None if rebased is None else saved_path,
                    ) if deployment_save is not None else False
                )
                return program_changed or deployment_changed

            def prepare_saved_project() -> dict[str, Any]:
                nonlocal saved_path
                if _published_content_digest(state, target) == _document_content_digest(
                    document
                ):
                    # Resolve a prior completed write without repeating its
                    # filesystem effect. This check runs after admission is
                    # acquired, so stale requests cannot create a Save As file.
                    saved_path = str(Path(target).expanduser().resolve())
                else:
                    saved_path = save_scenario_artifact(
                        document,
                        target,
                        allowed_roots=state.allowed_fs_roots,
                        overwrite=overwrite,
                        source_project_path=written_source_root,
                        effects=effects,
                    )
                # Readback of the published project; its failure is a
                # definite "written but not adopted" outcome.
                captured, _, source_digest = capture_scenario_artifact(
                    saved_path, allowed_roots=state.allowed_fs_roots
                )
                return scenario_project_facts(
                    captured,
                    document_path=saved_path,
                    source_document_digest=source_digest,
                )

            # Acquire the local authoring claim before publishing the file. An
            # admission refusal must not leave a new Scenario behind while
            # reporting that Save was refused. The owner installs the
            # resulting project facts in the same composite commit.
            commit = commit_local_authoring(
                state,
                body,
                operation_kind="save_scenario_document",
                captured_identity=snapshot.identity,
                session="whole-workspace",
                install=install_saved_baselines,
                prepare_project_under_claim=prepare_saved_project,
                effects=effects,
            )
        except Exception as error:
            # Not saved: the marker. Saved but not read back or adopted: the
            # definite outcome naming the written project, so newer in-memory
            # content is never labelled Saved. Otherwise unverified.
            raise_save_failure(
                error,
                effects,
                _raise,
                code="scenario_saved_baseline_not_adopted",
                document="Scenario project",
            )
        # The project is written and adopted as Saved from here on.
        try:
            if saved_path is None:
                raise ScenarioArtifactError(
                    "scenario_saved_path_unavailable",
                    "Scenario Save committed without a published path",
                    status_code=503,
                )
            workspace = program_workspace(state)
        except Exception as error:
            _raise(error)
        return {
            "status": "saved",
            "path": saved_path,
            "scenario_id": body.name,
            "last_known_status": document["saved_status"]["last_known_status"],
            "workspace": workspace,
        }

    @router.post("/api/scenario/load", response_model=None)
    def load_document(body: ScenarioLoadRequest) -> dict[str, Any]:
        """One Apply of the file's differences from the current cell
        (OD-488 (28)). Answers at acceptance with its row
        (``manyforge.apply_command_reply.v1``): once the document is read
        and checked and the before-effect checks passed; the row's end
        carries the ApplyResult's outcome.

        Unchanged components are kept (a kept Mock robot keeps its joint
        positions, as a real one does); every enabled component is disabled
        first and every component ends ``prepared``. Like New, it is refused
        while motion executes, a Stop is in progress or a component action
        runs. A failure before any effect leaves the cell as it is, and a
        Manager Apply that fails before any effect restores the Drafts its
        commit replaced.

        A Load whose workspace install failed contains the workspace: its
        row ends ``failed`` with ``composer_workspace_failed_closed``.
        """
        def run() -> dict[str, Any] | JSONResponse:
            try:
                with apply_slot():
                    refuse_new_during_motion()
                    return activate_document(
                        body.path,
                        discard_unsaved=body.discard_unsaved,
                        apply_kind="load",
                        load=True,
                    )
            except (AuthoringWorkspaceError, HTTPException) as error:
                detail = getattr(error, "detail", None)
                code = getattr(error, "code", None) or (
                    detail.get("code") if isinstance(detail, dict) else None)
                if code != "composer_workspace_failed_closed":
                    raise
                message = (detail.get("message") if isinstance(detail, dict)
                           and isinstance(detail.get("message"), str) else str(error))
                return JSONResponse(status_code=503, content={
                    "outcome": "failed",
                    "components": [],
                    "error": {"code": code, "message": message},
                })

        return state.apply_commands.run(
            "scenario_load", body.request_key, run, lambda: {"path": body.path}
        )

    @router.post("/api/scenario/new")
    def new_document(body: ScenarioEmptyRequest) -> dict[str, Any]:
        """Apply of the empty cell (the built-in Untitled Scenario); the
        Scene is initialized. New always works. Answers at acceptance with
        its row (``manyforge.apply_command_reply.v1``)."""

        def run() -> dict[str, Any]:
            with apply_slot():
                refuse_new_during_motion()
                return activate_document(
                    str(UNTITLED_SCENARIO_PATH),
                    discard_unsaved=body.discard_unsaved,
                    apply_kind="new",
                )

        return state.apply_commands.run(
            "scenario_new", body.request_key, run
        )

    def refuse_new_during_motion() -> None:
        """New and Load wait while motion executes, a Stop is in progress or
        a component action runs: refused before anything is released or
        changed (:func:`require_no_motion`)."""

        if state.headless_client is None:
            return
        try:
            require_no_motion(HeadlessApplyPorts(state))
        except ApplyRefused as refusal:
            detail: dict[str, Any] = {"code": refusal.code, "message": str(refusal)}
            if refusal.details:
                detail["details"] = refusal.details
            raise refused_before_effect(409, detail) from refusal
        except Exception as error:  # noqa: BLE001 - a read failure, before any effect
            raise_operation_failure(error, OperationEffects(), _raise)

    def activate_document(
        path: str,
        *,
        discard_unsaved: bool,
        apply_kind: str,
        load: bool = False,
    ) -> dict[str, Any]:
        """One orchestrated Apply of a Scenario document (apply_orchestration).
        The caller holds the Apply slot. With ``load``, Apply uses the
        Scenario Load lifecycle rules. ``apply_kind`` identifies the Apply
        in History.

        Every Apply initializes the Scene. The workspace (Program and
        Deployment Drafts, Saved baselines, project facts) is replaced in one
        fenced commit right before the Manager submission.
        """
        committed_snapshot = None
        effects = OperationEffects()
        try:
            opened = _capture_scenario_drafts(state, path)
            scenario_document = opened.document
            source_path = opened.source_path
            source_digest = opened.source_digest
            source_diagnostics = opened.source_diagnostics
            authoring = scenario_document["program_draft"]
            program = opened.program
            diagnostics = opened.diagnostics
            if state.headless_client is None:
                raise ScenarioArtifactError(
                    "scenario_activation_unavailable",
                    "Scenario Load requires the configured Manager",
                    status_code=503,
                )
            captured_workspace = state.authoring_workspace.snapshot()
            body = _server_load_request(state, path, captured_workspace.identity)
            # Absent defaulted fields are filled only in what is compiled; the
            # Drafts keep the document as authored.
            deployment = with_defaults(scenario_document["deployment_draft"])
            source_closure = capture_deployment_model_sources(
                deployment, project_root=Path(source_path),
                paths=state.project_paths,
            )
            # The project folder scopes the Scenario's persistent values.
            project_path = canonical_project_path(source_path)
            program_document = program.to_dict() if program is not None else None
            scene_mesh_closure = state.capture_scene_mesh_closure(
                program_document, deployment, project_path=project_path
            )
            captured_digest = raw_sha256_digest(
                canonical_json_bytes(
                    {
                        "scenario_id": scenario_document["scenario_id"],
                        "project_path": project_path,
                        "source_document_digest": source_digest,
                        "deployment": deployment,
                        "model_source_closure": source_closure,
                        "program": program_document,
                        "scene_mesh_closure": scene_mesh_closure,
                    }
                )
            )
            client = state.headless_client

            def activation_intent(generation: int) -> dict[str, Any]:
                bundle, graph = state._manager_current(
                    client.manager_status(), phase="scenario_load.preview"
                )
                return {
                    "scene_initialization": "initialize",
                    "scenario_id": scenario_document["scenario_id"],
                    "project_path": project_path,
                    "source_document_digest": source_digest,
                    "captured_input_digest": captured_digest,
                    "deployment": deepcopy(deployment),
                    "model_source_closure": source_closure,
                    "scene_mesh_closure": scene_mesh_closure,
                    "program": deepcopy(program_document),
                    "program_authoring": deepcopy(authoring),
                    "expected_manager_current": {
                        "retained_bundle_id": bundle,
                        "graph_revision": graph,
                    },
                    "expected_admission_generation": generation,
                    "application_start_id": body.application_start_id,
                    "request_key": new_request_key().hex(),
                    "confirmation_token": None,
                    "draft_id": body.draft_id,
                    "draft_revision": body.expected_draft_revision,
                }

            def prepare(intent: dict[str, Any]) -> dict[str, Any]:
                # The request is the operator's confirmation to replace the
                # current Scenario with this exact candidate.
                return state.execute_authored_deployment_candidate(
                    intent, None, apply=True, prepare_only=True, confirmed=True,
                )

            install_load = _prepare_scenario_drafts(state, opened)

            coordinator = state.authoring_admission
            if coordinator is None:
                raise ScenarioArtifactError(
                    "scenario_activation_unavailable",
                    "Scenario Load requires authoring admission",
                    status_code=503,
                )
            current: dict[str, Any] = {}

            def require_discard_confirmed() -> None:
                current_program = state.draft_session.retained_state()
                current_deployment = state.deployment_draft_session.retained_state()
                has_unsaved_drafts = (
                    (
                        current_program.get("program") is not None
                        and current_program.get("program")
                        != current_program.get("saved_document")
                    )
                    or (
                        current_deployment.get("document") is not None
                        and current_deployment.get("document")
                        != current_deployment.get("saved_document")
                    )
                )
                if (
                    has_unsaved_drafts
                    and not state.current_drafts_match_remembered_scenario()
                    and not discard_unsaved
                ):
                    raise ScenarioArtifactError(
                        "scenario_discard_confirmation_required",
                        "Loading would replace unsaved Program or Deployment Draft changes",
                        status_code=409,
                    )

            def validate_load(claim: dict[str, Any]) -> None:
                acquired_generation = claim.get("acquired_admission_generation")
                if type(acquired_generation) is not int or acquired_generation < 1:
                    raise ScenarioArtifactError(
                        "scenario_activation_claim_invalid",
                        "Authoring claim omitted its acquired admission generation",
                        status_code=503,
                    )
                _require_captured_workspace_fence(
                    body, state.authoring_workspace.identity()
                )
                require_discard_confirmed()
                # Preparation and Manager preview are effect-free and belong
                # to the idle generation in the claim intent. Re-preparing
                # after acquisition is invalid: the claim deliberately closes
                # idle admission. Manager rechecks the exact preview receipt
                # and current publication when it accepts the operation.
                current_bundle, current_graph = state._manager_current(
                    state.headless_client.manager_status(), phase="scenario_load.claim"
                )
                if current["intent"]["expected_manager_current"] != {
                    "retained_bundle_id": current_bundle,
                    "graph_revision": current_graph,
                }:
                    raise ScenarioArtifactError(
                        "scenario_activation_preview_changed",
                        "Deployment preview changed before the workspace commit",
                        status_code=409,
                    )

            # The workspace this Load replaces, captured under the claim right
            # before the commit: a Manager Apply that then fails with no effect
            # restores it (OD-87), so a failed Load keeps the operator's Drafts.
            previous: dict[str, Any] = {}

            def commit_load() -> None:
                nonlocal committed_snapshot
                previous.update(
                    program=state.draft_session.retained_state(),
                    deployment=state.deployment_draft_session.retained_state(),
                    source_root=state.deployment_draft_session.source_project_root,
                    project=state.authoring_workspace.project_facts(),
                    notice=state.startup_scenario_notice,
                )
                committed_snapshot = state.authoring_workspace.replace(
                    expected_identity=captured_workspace.identity,
                    install=install_load,
                    project=opened.project_facts(),
                    notify=False,
                )
                # An opened Scenario supersedes a refused startup project.
                state.startup_scenario_notice = None

            def restore_previous_workspace() -> None:
                """Reinstall the captured workspace in one fenced commit, under
                fresh Draft ids so no stale client fence matches it again."""
                nonlocal committed_snapshot
                assert committed_snapshot is not None
                program_restore = state.draft_session.prepare_load_replacement(
                    {**previous["program"], "draft_id": f"draft-scenario-{uuid.uuid4().hex}"},
                    state.node_catalog,
                )
                deployment_restore = state.deployment_draft_session.prepare_load_replacement(
                    {
                        **previous["deployment"],
                        "draft_id": f"deployment-draft-scenario-{uuid.uuid4().hex}",
                    },
                    source_project_root=previous["source_root"],
                )

                def install() -> bool:
                    program_changed = state.draft_session.install_prepared_replacement(
                        program_restore
                    )
                    deployment_changed = (
                        state.deployment_draft_session.install_prepared_replacement(
                            deployment_restore
                        )
                    )
                    return program_changed or deployment_changed

                expected = committed_snapshot.identity
                try:
                    committed_snapshot = coordinator.submit_workspace_fenced(
                        lambda: state.authoring_workspace.replace(
                            expected_identity=expected,
                            install=install,
                            project=previous["project"],
                        )
                    )
                except AuthoringWorkspaceError as error:
                    # A Draft edit after the Load's commit is newer than the
                    # captured workspace: keep it.
                    state.command_records.command(
                        "workspace_restore", "refused", error, path=path)
                    return
                state.startup_scenario_notice = previous["notice"]

            def submit_load(claim: dict[str, Any]) -> dict[str, Any]:
                return state.execute_authored_deployment_candidate(
                    current["intent"],
                    claim,
                    apply=True,
                    prepared=current["prepared"],
                    apply_kind=apply_kind,
                )

            class _LoadPorts(HeadlessApplyPorts):
                def preview(self) -> Preview:
                    intent = activation_intent(body.expected_admission_generation)
                    return candidate_preview(prepare(intent).get("candidate_preview"))

                def apply(self) -> None:
                    # Disabling components may advance the admission
                    # generation: prepare and claim under the current one.
                    generation = client.authoring_admission().get(
                        "admission_generation"
                    )
                    current["intent"] = activation_intent(generation)
                    current["prepared"] = prepare(current["intent"])
                    try:
                        activation = coordinator.execute_external_submission(
                            AuthoringMutationEnvelope(
                                expected_admission_generation=generation,
                                application_start_id=parse_application_start_id(
                                    body.application_start_id
                                ),
                                request_key=bytes.fromhex(body.request_key),
                            ),
                            operation_kind="load_scenario_document",
                            draft_id=body.draft_id,
                            draft_revision=body.expected_draft_revision,
                            payload={
                                "path": source_path,
                                "source_document_digest": source_digest,
                                "captured_input_digest": captured_digest,
                                "scenario_content_digest": _document_content_digest(
                                    scenario_document
                                ),
                            },
                            validate_under_claim=validate_load,
                            submit=submit_load,
                            commit_before_submit=commit_load,
                            workspace=state.authoring_workspace,
                            after_release=state.authoring_workspace.publish_commit_wake,
                            effects=effects,
                        )
                        self.wait_for_manager_apply(activation)
                    except Exception as error:
                        # Only an owner-stated no-effect failure restores: the
                        # cell still runs the previous Scenario.
                        if committed_snapshot is not None and (
                            getattr(error, "before_effect", False) is True
                            or getattr(error, "code", None) == "manager_apply_rejected"
                        ):
                            restore_previous_workspace()
                        raise
                    if program is None:
                        self.wait_for_scene_clear(activation)

            # Unsaved Drafts are refused before any component is touched.
            require_discard_confirmed()
            # Every check that refuses before any effect has passed (OD-214).
            apply_accepted()
            if path == str(UNTITLED_SCENARIO_PATH):
                # New always works: a failed Apply that still holds
                # the cell, whatever it changed, is released; this New then
                # stops and removes everything the host has.
                try:
                    release = client.manager_apply_release_for_new({
                        "request_key": new_request_key().hex(),
                        "source_label": "manyforge_composer",
                    })
                except HeadlessClientError as error:
                    if error.details.get("effect") != "none":
                        effects.submitted()
                    raise
                if release.get("released") is not None:
                    effects.submitted()
            result = orchestrated_apply(_LoadPorts(state), load=load)
            return {
                **result,
                "diagnostics": diagnostics,
                "source_diagnostics": source_diagnostics,
                "path": source_path,
                "scenario_id": scenario_document["scenario_id"],
                "workspace": program_workspace(state),
                # The composite post-image this Load committed, or the current
                # one when the Apply failed before the workspace commit.
                "authoringWorkspace": (
                    committed_snapshot.as_dict()
                    if committed_snapshot is not None
                    else state.authoring_workspace.snapshot().as_dict()
                ),
            }
        except Exception as error:
            raise_operation_failure(error, effects, _raise)

    @router.post("/api/scenario-documents/export")
    def export_document(body: ExportScenarioDocumentRequest) -> dict[str, Any]:
        effects = OperationEffects()
        try:
            _require_fence(state, body)
            # Export reads one immutable composite capture and never changes the
            # workspace, so it takes no local commit and no saved baseline.
            snapshot = state.authoring_workspace.snapshot()
            _require_captured_workspace_fence(body, snapshot.identity)
            captured_workspace = snapshot.as_dict()
            project = captured_workspace["project"]
            source_path = project["document_path"]
            if not isinstance(source_path, str):
                raise ScenarioArtifactError(
                    "scenario_export_source_unavailable",
                    "Save the Scenario project before exporting it",
                    status_code=409,
                )
            document = build_scenario_document(
                scenario_id=(
                    project["document_id"]
                    if isinstance(project["document_id"], str)
                    else scenario_project_stem(source_path)
                ),
                name=(
                    project["document_name"]
                    if isinstance(project["document_name"], str)
                    else scenario_project_stem(source_path)
                ),
                description=(
                    project["document_description"]
                    if isinstance(project["document_description"], str)
                    else ""
                ),
                program_draft=captured_workspace["program"]["authoring"],
                deployment_draft=captured_workspace["deployment"]["document"],
                manyforge_version=_version(),
                last_known_status="unknown",
            )
            # A repeated request (a lost response) whose published form is
            # already at the destination is answered by the Export itself.
            exported_path = export_scenario_artifact(
                document,
                body.destination_path,
                source_project_path=(
                    state.deployment_draft_session.source_project_root or source_path
                ),
                allowed_roots=state.allowed_fs_roots,
                effects=effects,
            )
            return {"status": "exported", "path": exported_path}
        except Exception as error:
            raise_operation_failure(error, effects, _raise)

    @router.post("/api/scenario-documents/derive")
    def derive_document(body: DeriveScenarioDocumentRequest) -> dict[str, Any]:
        """Write a self-contained Scenario from the Applied Deployment and the
        given Program, as Export writes one (same path rules, source capture,
        pins and digests), without touching the workspace."""
        effects = OperationEffects()
        try:
            destination = Path(body.destination)
            name = scenario_project_stem(destination)
            # The project path rule: <directory>/<name>.scenario, valid name.
            try:
                directory = destination.parent.expanduser()
            except RuntimeError as error:
                raise ScenarioArtifactError(
                    "scenario_artifact_path_invalid", str(error)
                ) from error
            target = scenario_project_path(str(directory), name)
            deployment, applied_root, _identity = read_applied_deployment(state)
            catalog = state.node_catalog
            authoring = empty_authoring(catalog)
            authoring["forest"] = [deepcopy(body.program)]
            validate_invariants(authoring, catalog)
            # As inserting the subtree would: unset motion defaults inherit
            # the Program parameter of the same name.
            ComposerDraftSession._inherit_program_motion_defaults(
                authoring, authoring["forest"], catalog
            )
            program, _diagnostics = derive_candidate(authoring, catalog)
            if program is None:
                raise DraftSessionError(
                    "composer_authoring_draft_incomplete",
                    "the derived Scenario's Program is not a complete Program",
                    status_code=409,
                )
            if not isinstance(applied_root, str):
                raise ScenarioArtifactError(
                    "scenario_export_source_unavailable",
                    "Save the Scenario project before deriving one from it",
                    status_code=409,
                )
            document = build_scenario_document(
                scenario_id=name,
                name=name,
                description=body.description.strip(),
                program_draft=authoring,
                deployment_draft=deployment,
                manyforge_version=_version(),
                last_known_status="unknown",
            )
            # The Export answers a repeated request itself (its published form).
            derived_path = export_scenario_artifact(
                document,
                target,
                source_project_path=applied_root,
                allowed_roots=state.allowed_fs_roots,
                effects=effects,
            )
            return {"status": "derived", "path": derived_path}
        except Exception as error:
            raise_operation_failure(error, effects, _raise)

    @router.post("/api/scenario-documents/discard")
    def discard_scenario(body: DiscardScenarioRequest) -> dict[str, Any]:
        """Discard the unapplied Draft changes of the whole Scenario.

        Each document with unapplied changes is returned to its Applied state,
        in one Draft-only whole-workspace commit fenced on the client's
        workspace identity: one publication, or a failed install contains the
        workspace. Nothing reaches the Manager.
        """

        try:
            # Every Draft fence too: a stale one inside the install would
            # contain the workspace instead of refusing.
            _require_captured_workspace_fence(body, state.authoring_workspace.identity())
            steps = []
            if deployment_unapplied(deployment_workspace(state)):
                steps.append(prepare_deployment_discard(
                    state, body.deployment_draft_id, body.expected_deployment_draft_revision
                ))
            if program_workspace(state).get("hasUnappliedChanges") is True:
                steps.append(prepare_program_discard(
                    state, body.draft_id, body.expected_draft_revision
                ))
            if not steps:
                raise DraftSessionError(
                    "scenario_discard_nothing_to_discard",
                    "Nothing to discard: every Draft matches Applied",
                    status_code=409,
                )

            def validate() -> None:
                for step_validate, _install in steps:
                    step_validate()

            def install() -> bool:
                changed = False
                for _validate, step_install in steps:
                    changed = step_install() or changed
                return changed

            commit_draft_edit(
                state,
                body,
                operation_kind="discard_scenario",
                session="scenario",
                validate=validate,
                install=install,
            )
            # The Deployment workspace follows the shared publication; the
            # Program workspace carries its own Draft-matched identity.
            return program_workspace(state)
        except Exception as error:
            _raise(error)

    return router


def open_untitled_drafts(state: ComposerState) -> None:
    """Open the built-in Untitled Scenario as the Drafts Composer starts with.

    Only the Drafts are opened, through the capture and the workspace commit of
    Load and New; nothing is applied and no component or Scene is touched. A
    Draft that is already open is kept, and so is the workspace while the
    Manager runs an applied Scenario, which Untitled would misname.
    """

    if state.draft_session.program_loaded or state.deployment_draft_session.loaded:
        return
    try:
        applied = state.headless_client.program_applied_status()
    except HeadlessClientError as error:
        if error.code != "program_applied_selection_not_found":
            _LOGGER.warning(
                "Untitled Scenario not opened at start: the applied Scenario "
                "could not be read: %s: %s", error.code, error,
            )
            return
    else:
        _LOGGER.info(
            "Untitled Scenario not opened at start: Scenario %s is applied",
            applied["origin"]["scenario_id"],
        )
        return
    identity = state.authoring_workspace.identity()
    opened = _capture_scenario_drafts(state, str(UNTITLED_SCENARIO_PATH))
    state.authoring_workspace.replace(
        expected_identity=identity,
        install=_prepare_scenario_drafts(state, opened),
        project=opened.project_facts(),
    )


def require_empty_cell(state: ComposerState) -> None:
    """Startup never replaces an applied Scenario: the Manager's
    current cell must be empty (no model instances, no components)."""

    status = state.headless_client.manager_status() if state.headless_client else {}
    payload = status.get("status") if isinstance(status, dict) else None
    active = payload.get("active") if isinstance(payload, dict) else None
    graph = active.get("cell_graph") if isinstance(active, dict) else None
    if not isinstance(graph, dict):
        raise scenario_artifact_http_exception(ScenarioArtifactError(
            "scenario_load_current_configuration_unavailable",
            "Scenario Load requires the Manager's current configuration",
            status_code=409,
        ))
    if graph.get("model_instances") or graph.get("controllable_components"):
        raise scenario_artifact_http_exception(ScenarioArtifactError(
            "scenario_new_required",
            "A Scenario is still applied. Start a New Scenario, then Load.",
            status_code=409,
        ))


def load_exact_scenario_document(state: ComposerState, path: str) -> dict[str, Any]:
    """Use the one Scenario-document Open/activate implementation at startup;
    returns the Load's ended row (OD-214).

    Startup is intentionally not a second loader. Constructing the bounded
    router only binds its handlers; invoking this exact handler performs the
    same validation, workspace CAS, admission claim and Manager submission as
    the public API without starting an HTTP client against ourselves. A
    Scenario still applied in the Manager (Composer restarted) is kept:
    the startup Load is refused with ``scenario_new_required``.
    """

    require_empty_cell(state)

    router = create_scenario_document_router(state)
    route = next(
        route
        for route in router.routes
        if isinstance(route, APIRoute)
        and route.path == "/api/scenario/load"
    )
    request_key = new_request_key().hex()
    route.endpoint(ScenarioLoadRequest(path=path, request_key=request_key))
    row = state.apply_commands.ended_row(request_key)
    assert row is not None and row["end"] is not None
    return row


__all__ = [
    "create_scenario_document_router",
    "load_exact_scenario_document",
    "open_untitled_drafts",
]
