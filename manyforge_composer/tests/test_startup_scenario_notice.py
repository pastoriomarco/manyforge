"""A refused startup project leaves Composer serving an empty workspace."""

from __future__ import annotations

from typing import Any

import pytest
from fastapi.testclient import TestClient

from manyforge_composer import __main__ as composer_main
from manyforge_composer.backend import routes_scenario_documents
from manyforge_composer.backend.app import create_app
from manyforge_composer.backend.authoring_admission import scenario_artifact_http_exception
from manyforge_composer.backend.authoring_workspace import scenario_project_facts
from manyforge_composer.backend.scenario_artifacts import (
    ScenarioArtifactError,
    build_scenario_document,
)
from manyforge_composer.backend.security import UNTITLED_SCENARIO_PATH, SecurityConfig
from manyforge_composer.backend.state import ComposerState
from manyforge_headless_api.client import HeadlessClientError


class _Headless:
    def authoring_admission(self) -> dict[str, Any]:
        return {"authoring_allowed": True, "admission_generation": 1}

    def health(self) -> dict[str, Any]:
        return {"status": "ok", "headless_projection_ready": True}


class _Admission:
    application_start_id = 0x3F9A0000000000A1

    def settle_before_preparation(self) -> None:
        """No local claim is pending in these route-unit tests."""

    def manager_submission_sent(self, _claim) -> None:
        """The parent claim's hand-over is the real coordinator's concern."""


@pytest.mark.parametrize(
    ("refusal", "code"),
    [
        (
            scenario_artifact_http_exception(ScenarioArtifactError(
                "scenario_activation_incomplete",
                "only a complete v2 Scenario document can be loaded",
                status_code=409,
            )),
            "scenario_activation_incomplete",
        ),
        (RuntimeError("Manager unreachable"), "startup_scenario_load_failed"),
    ],
)
def test_refused_startup_project_starts_empty_with_a_visible_notice(
    monkeypatch: pytest.MonkeyPatch, refusal: Exception, code: str,
) -> None:
    state = ComposerState(application_start_id=0x3F9A0000000000A1, headless_client=_Headless())  # type: ignore[arg-type]
    state.authoring_admission = _Admission()  # type: ignore[assignment]
    calls: list[str] = []

    def refuse(_state: ComposerState, path: str) -> dict[str, Any]:
        calls.append(path)
        raise refusal

    monkeypatch.setattr(routes_scenario_documents, "load_exact_scenario_document", refuse)
    before = state.authoring_workspace.snapshot().as_dict()

    composer_main._open_startup_scenario_document(state, state.headless_client, "/p/cell.scenario")

    assert calls == ["/p/cell.scenario"]  # One attempt, no retry.
    assert state.authoring_workspace.snapshot().as_dict() == before
    assert state.authoring_workspace.snapshot().as_dict()["project"]["document_path"] is None
    # A code and typed fields; never the exception's sentence.
    notice = {"path": "/p/cell.scenario", "code": code, "reason": None}
    assert state.startup_scenario_notice == notice
    health = TestClient(create_app(state)).get("/api/health")
    assert health.status_code == 200
    assert health.json()["startup_scenario_notice"] == notice


def test_failed_startup_load_reports_its_failed_step(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    """The orchestrated Load's row ended `failed` after the workspace
    commit: the project stays open, nothing is rolled back or retried."""

    state = ComposerState(application_start_id=0x3F9A0000000000A1, headless_client=_Headless())  # type: ignore[arg-type]
    state.authoring_admission = _Admission()  # type: ignore[assignment]

    def commit_then_fail(_state: ComposerState, path: str) -> dict[str, Any]:
        document = build_scenario_document(
            scenario_id="cell", name="cell", description="", program_draft=None,
            deployment_draft=None,
            manyforge_version="1.0.0", last_known_status="incomplete",
        )
        state.authoring_workspace.commit_project(facts=scenario_project_facts(
            document, document_path=path,
            source_document_digest="sha256:" + "0" * 64,
        ))
        # The Load's ended row (OD-214): a typed code, no text.
        return {"kind": "scenario_load", "request_key": "a" * 32,
                "step": "applying", "accepted_at_ns": "1", "step_source": None,
                "components": [],
                "end": {"outcome": "failed", "finished_at_ns": "2", "error": {
                    "code": "manager_apply_rejected", "reason": "manager_unreachable",
                    "details": {}, "producer": "composer"}}}

    monkeypatch.setattr(routes_scenario_documents, "load_exact_scenario_document", commit_then_fail)

    composer_main._open_startup_scenario_document(state, state.headless_client, "/p/cell.scenario")

    project = state.authoring_workspace.snapshot().as_dict()["project"]
    assert project["document_path"] == "/p/cell.scenario"  # Committed and kept.
    assert state.startup_scenario_notice == {
        "path": "/p/cell.scenario", "code": "manager_apply_rejected",
        "reason": "manager_unreachable",
    }


@pytest.mark.parametrize(
    ("graph", "code"),
    [
        (
            {"model_instances": [{"id": "lite6"}], "controllable_components": [{"id": "arm"}]},
            "scenario_new_required",
        ),
        (None, "scenario_load_current_configuration_unavailable"),
    ],
)
def test_restart_with_a_startup_project_keeps_an_applied_scenario(
    graph: dict[str, Any] | None, code: str,
) -> None:
    """A Composer restart never replaces the Scenario still applied in
    the Manager; the startup Load is refused before any effect."""

    class _AppliedHeadless(_Headless):
        def manager_status(self) -> dict[str, Any]:
            active: dict[str, Any] = {"retained_bundle_id": "b", "graph_revision": "g"}
            if graph is not None:
                active["cell_graph"] = graph
            return {"status": {"manager_ready": True, "active": active}}

    state = ComposerState(application_start_id=0x3F9A0000000000A1, headless_client=_AppliedHeadless())  # type: ignore[arg-type]
    state.authoring_admission = _Admission()  # type: ignore[assignment]
    before = state.authoring_workspace.snapshot().as_dict()

    composer_main._open_startup_scenario_document(state, state.headless_client, "/p/cell.scenario")

    assert state.authoring_workspace.snapshot().as_dict() == before
    assert state.startup_scenario_notice is not None
    assert state.startup_scenario_notice["code"] == code


def test_startup_load_proceeds_over_an_empty_cell() -> None:
    class _EmptyHeadless(_Headless):
        def manager_status(self) -> dict[str, Any]:
            return {"status": {"active": {"cell_graph": {
                "model_instances": [], "controllable_components": [],
            }}}}

    state = ComposerState(application_start_id=0x3F9A0000000000A1, headless_client=_EmptyHeadless())  # type: ignore[arg-type]
    routes_scenario_documents.require_empty_cell(state)  # no refusal


def test_composer_waits_for_the_headless_api_to_listen(monkeypatch) -> None:
    """OD-332: a refused connection is repeated; any answer ends the wait."""
    from manyforge_headless_api.client import HeadlessClientError

    replies: list[Any] = [
        HeadlessClientError("headless_http_unavailable", "connection refused"),
        HeadlessClientError("headless_http_unavailable", "connection refused"),
        HeadlessClientError("headless_http_error", "HTTP 503", 503),
        {"status": "ok"},
    ]

    class _Starting:
        def health(self) -> dict[str, Any]:
            reply = replies.pop(0)
            if isinstance(reply, Exception):
                raise reply
            return reply

    sleeps: list[float] = []
    monkeypatch.setattr(composer_main.time, "sleep", sleeps.append)
    composer_main._wait_for_headless_listening(_Starting())
    # The answered HTTP 503 ends the wait: the API listens.
    assert sleeps == [0.1, 0.1]
    assert replies == [{"status": "ok"}]


class _StartHeadless(_Headless):
    """Reads only: any other call, an Apply or a claim included, fails the
    test."""

    def __init__(self, applied: dict[str, Any] | str) -> None:
        self.applied = applied

    def program_applied_status(self) -> dict[str, Any]:
        if isinstance(self.applied, str):
            raise HeadlessClientError(self.applied, "refused", status_code=404)
        return self.applied

    program_applied = program_applied_status


_NOTHING_APPLIED = "program_applied_selection_not_found"
_OTHER_APPLIED = {"program_revision": None, "origin": {
    "kind": "scenario", "scenario_id": "cell", "project_path": "/p/cell.scenario",
}}


def _started(applied: dict[str, Any] | str, project: str | None = None) -> ComposerState:
    state = ComposerState(
        application_start_id=0x3F9A0000000000A1,
        allowed_fs_roots=SecurityConfig().allowed_fs_roots,
        headless_client=_StartHeadless(applied),  # type: ignore[arg-type]
    )
    composer_main._open_start_workspace(state, state.headless_client, project)
    return state


def test_start_opens_untitled_as_unchanged_editable_drafts() -> None:
    state = _started(_NOTHING_APPLIED)

    workspace = state.authoring_workspace.snapshot().as_dict()
    project = workspace["project"]
    assert (project["document_id"], project["document_path"], project["read_only"]) == (
        "Untitled", str(UNTITLED_SCENARIO_PATH), True)
    assert workspace["program"]["programLoaded"] is True
    assert workspace["program"]["authoring"]["forest"] == []
    assert workspace["deployment"]["document"]["components"] == []
    # Untouched: nothing to discard, so Load and New do not ask.
    assert workspace["program"]["saved"]["matchesDraft"] is True
    assert workspace["deployment"]["differsFromSaved"] is False
    assert state.current_drafts_match_remembered_scenario() is True
    # One commit; no Apply, Load or New was started.
    assert workspace["workspaceRevision"] == 2
    assert state.apply_commands.snapshot() == ComposerState(
        application_start_id=0x3F9A0000000000A1).apply_commands.snapshot()
    assert state.startup_scenario_notice is None


def test_the_untitled_drafts_are_not_shown_as_applied() -> None:
    client = TestClient(create_app(_started(_NOTHING_APPLIED)))
    program = client.get("/api/program/workspace").json()
    assert program["applied"]["available"] is False
    assert program["applied"]["matchesDraft"] is None
    assert (program["hasUnsavedChanges"], program["hasUnappliedChanges"]) == (False, None)
    deployment = client.get("/api/deployment/workspace").json()
    assert deployment["managerApplied"]["deploymentRevision"] is None
    assert deployment["runAdmission"]["ready"] is False
    assert deployment["draft"]["differsFromSaved"] is False


def test_a_browser_reload_reads_the_edited_untitled_draft() -> None:
    state = _started(_NOTHING_APPLIED)
    session = state.draft_session
    prepared = session.prepare_mutation(
        tool_id="tree_draft_insert_node",
        arguments={"parent_instance_id": None, "node": {
            "node_id": "sequence", "instance_id": "root", "parameters": {}, "children": []}},
        expected_revision=session.revision, catalog=state.node_catalog,
        draft_id=session.draft_id,
    )
    state.authoring_workspace.commit_program(
        draft_id=session.draft_id,
        install=lambda: session.install_prepared_mutation(prepared),
    )
    client = TestClient(create_app(state))
    first = client.get("/api/authoring/workspace").json()
    assert [node["instance_id"] for node in first["program"]["authoring"]["forest"]] == ["root"]
    assert first["program"]["saved"]["matchesDraft"] is False
    assert client.get("/api/authoring/workspace").json() == first


@pytest.mark.parametrize(
    "applied",
    # A Scenario with neither robot nor Program is applied as well; a read that
    # does not answer proves nothing.
    [_OTHER_APPLIED, "program_applied_selection_not_active", "headless_http_timeout"],
)
def test_restart_beside_an_applied_scenario_opens_nothing(applied: Any) -> None:
    workspace = _started(applied).authoring_workspace.snapshot().as_dict()
    assert workspace["workspaceRevision"] == 1
    assert workspace["program"]["programLoaded"] is False
    assert workspace["deployment"]["document"] is None
    assert workspace["project"]["document_path"] is None


def test_restart_after_the_whole_application_opens_a_fresh_untitled() -> None:
    before, after = _started(_NOTHING_APPLIED), _started(_NOTHING_APPLIED)
    old, new = before.authoring_workspace.identity(), after.authoring_workspace.identity()
    assert old.workspace_epoch != new.workspace_epoch
    assert old.program_draft_id != new.program_draft_id
    assert old.deployment_draft_id != new.deployment_draft_id


def test_an_open_draft_is_kept_at_start() -> None:
    state = _started(_NOTHING_APPLIED)
    before = state.authoring_workspace.snapshot().as_dict()
    routes_scenario_documents.open_untitled_drafts(state)
    assert state.authoring_workspace.snapshot().as_dict() == before


def test_a_startup_project_is_not_replaced_by_untitled(monkeypatch: pytest.MonkeyPatch) -> None:
    def load(state: ComposerState, _path: str) -> dict[str, Any]:
        opened = routes_scenario_documents._capture_scenario_drafts(state, str(UNTITLED_SCENARIO_PATH))
        state.authoring_workspace.replace(
            install=routes_scenario_documents._prepare_scenario_drafts(state, opened),
            project={**opened.project_facts(), "document_path": "/p/cell.scenario"},
        )
        return {"end": {"outcome": "succeeded"}}

    monkeypatch.setattr(routes_scenario_documents, "load_exact_scenario_document", load)
    state = _started(_NOTHING_APPLIED, "/p/cell.scenario")
    assert state.scenario_document_path == "/p/cell.scenario"
    assert state.authoring_workspace.revision == 2


def test_a_refused_startup_project_leaves_untitled_and_its_notice(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    def refuse(_state: ComposerState, _path: str) -> dict[str, Any]:
        raise scenario_artifact_http_exception(ScenarioArtifactError(
            "scenario_activation_incomplete", "incomplete", status_code=409))

    monkeypatch.setattr(routes_scenario_documents, "load_exact_scenario_document", refuse)
    state = _started(_NOTHING_APPLIED, "/p/cell.scenario")
    assert state.scenario_document_id == "Untitled"
    assert state.startup_scenario_notice is not None
    assert state.startup_scenario_notice["code"] == "scenario_activation_incomplete"
