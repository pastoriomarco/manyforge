"""`POST /api/scenario-documents/derive` (OD-473): a new Scenario from the Applied
Deployment and a given Program, the workspace untouched."""

from __future__ import annotations

from copy import deepcopy
from pathlib import Path

import pytest
from fastapi import FastAPI
from fastapi.testclient import TestClient

from manyforge_composer.backend import routes_scenario_documents
from manyforge_composer.backend.application_identity import new_request_key
from manyforge_composer.backend.routes_scenario_documents import create_scenario_document_router
from manyforge_composer.backend.scenario_artifacts import load_scenario_artifact, save_scenario_artifact
from manyforge_composer.backend.state import ComposerState

from manyforge_composer.tests.test_scenario_artifacts import _PROGRAM_FIXTURE, _deployment_intent, _document


def _without_program_parameters(node: dict) -> dict:
    """The fixture tree in the calibration Program's shape (manyforge_handeye
    planning.program_subtree): no value source of a Program parameter of its
    own, so its unset motion defaults inherit the derived Program's."""
    node.pop("value_sources", None)
    for child in node.get("children", []):
        _without_program_parameters(child)
    return node


# The fixture's first move and a dwell (no scene resource, no blackboard key),
# as the calibration subtree is: moves and timers.
ROOT = _without_program_parameters(deepcopy(_PROGRAM_FIXTURE["forest"][0]))
ROOT["children"] = [ROOT["children"][0], {"instance_id": "handeye_dwell_00", "node_id": "timer",
                                          "parameters": {"duration_s": 1.0}, "children": []}]


@pytest.fixture()
def cell(tmp_path: Path, monkeypatch: pytest.MonkeyPatch):
    (tmp_path / "model.urdf").write_text('<robot name="fixture"/>\n', encoding="utf-8")
    original = Path(save_scenario_artifact(
        _document("operator_cell"), str(tmp_path / "operator_cell.scenario"),
        allowed_roots=[str(tmp_path)], overwrite=False,
    ))
    applied = _deployment_intent()
    monkeypatch.setattr(routes_scenario_documents, "read_applied_deployment",
                        lambda _state: (deepcopy(applied), str(original), "sha256:" + "a" * 64))
    state = ComposerState(application_start_id=0x3F9A0000000000A1, allowed_fs_roots=[str(tmp_path)])
    app = FastAPI()
    app.include_router(create_scenario_document_router(state))
    return TestClient(app), state, tmp_path, applied


def _derive(client: TestClient, destination: Path, program: dict = ROOT):
    return client.post("/api/scenario-documents/derive", json={
        "destination": str(destination), "program": program, "request_key": new_request_key().hex(),
    })


def test_the_derived_scenario_loads_like_a_saved_one_and_the_workspace_is_untouched(cell):
    client, state, root, applied = cell
    before = state.authoring_workspace.identity().as_dict()
    before_program = state.draft_session.snapshot()
    answer = _derive(client, root / "handeye_camera.scenario")
    assert answer.status_code == 200, answer.json()
    assert answer.json()["status"] == "derived"
    document, path = load_scenario_artifact(answer.json()["path"], allowed_roots=[str(root)])
    assert path == str((root / "handeye_camera.scenario").resolve())
    assert document["scenario_id"] == document["name"] == "handeye_camera"
    assert document["program_draft"]["forest"][0]["instance_id"] == ROOT["instance_id"]
    assert [c["component_id"] for c in document["deployment_draft"]["components"]] == \
        [c["component_id"] for c in applied["components"]]
    model_path = document["deployment_draft"]["components"][0]["model_source"]["urdf"]["project_path"]
    assert (Path(path) / model_path).read_bytes() == (root / "model.urdf").read_bytes()
    assert state.authoring_workspace.identity().as_dict() == before
    assert state.draft_session.snapshot() == before_program


def test_the_same_request_again_answers_without_writing_and_another_content_is_refused(cell):
    client, _state, root, _applied = cell
    target = root / "handeye_camera.scenario"
    first = _derive(client, target)
    assert first.status_code == 200, first.json()
    manifest = target / "scenario.yaml"
    original_timestamp = manifest.stat().st_mtime_ns
    assert _derive(client, target).json() == first.json()
    assert manifest.stat().st_mtime_ns == original_timestamp
    changed = deepcopy(ROOT)
    changed["instance_id"] = "renamed_root"
    refused = _derive(client, target, changed)
    assert refused.status_code == 409
    assert refused.json()["detail"]["code"] == "scenario_artifact_overwrite_confirmation_required"


def test_changed_applied_model_bytes_are_not_an_identical_repeat(cell):
    client, _state, root, _applied = cell
    target = root / "handeye_camera.scenario"
    assert _derive(client, target).status_code == 200
    (root / "model.urdf").write_text('<robot name="changed"/>\n', encoding="utf-8")
    refused = _derive(client, target)
    assert refused.status_code == 409
    assert refused.json()["detail"]["code"] == "scenario_artifact_overwrite_confirmation_required"


def test_an_incomplete_program_and_a_bad_name_are_refused_before_any_write(cell):
    client, _state, root, _applied = cell
    empty = {"instance_id": "calibration", "node_id": "sequence", "parameters": {}, "children": []}
    refused = _derive(client, root / "handeye_camera.scenario", empty)
    assert refused.status_code == 409
    assert refused.json()["detail"]["code"] == "composer_authoring_draft_incomplete"
    refused = _derive(client, root / "bad name!.scenario")
    assert refused.status_code in (400, 422)
    assert not (root / "handeye_camera.scenario").exists()


def test_an_unknown_node_returns_a_typed_error_without_writing(cell):
    client, _state, root, _applied = cell
    target = root / "handeye_camera.scenario"
    unknown = {**ROOT, "node_id": "unknown_calibration_node"}
    refused = _derive(client, target, unknown)
    assert refused.status_code == 400
    assert refused.json()["detail"]["code"] == "composer_authoring_node_unknown"
    assert not target.exists()


def test_a_destination_outside_the_allowed_roots_is_refused(cell, tmp_path_factory):
    client, _state, _root, _applied = cell
    elsewhere = tmp_path_factory.mktemp("elsewhere")
    refused = _derive(client, elsewhere / "handeye_camera.scenario")
    assert refused.status_code >= 400
    assert not (elsewhere / "handeye_camera.scenario").exists()
