"""Packaged jaw selections survive the complete editable project lifecycle."""
from copy import deepcopy
from pathlib import Path

import pytest

from manyforge_composer.backend.component_catalog import profile_facts
from manyforge_composer.backend.deployment_intent import (
    DeploymentIntentError, jaw_meshes, rebase_deployment_intent_sources,
    validate_deployment_intent,
)
from manyforge_composer.backend.routes_deployment_draft import _tool_declarations
from manyforge_composer.backend.scenario_artifacts import (
    capture_scenario_artifact_with_diagnostics, export_scenario_artifact,
    load_scenario_artifact,
)

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "examples/mock_lite6_pincopen_bin_picking.scenario"


def _tool(deployment):
    return next(row for row in deployment["components"] if row["component_id"] == "pincopen")


def _selection():
    return {"left": {"pad": {
        "pose": {"position_m": [0.001, 0, 0], "orientation": {"rpy_deg": [0, 15, 0]}},
        **{kind: {"mesh": {"path": "../../manyforge_example_models/models/pincopen/"
                                    f"meshes/po_left_jaw_{kind}.stl"}}
           for kind in ("visual", "collision")},
    }}}


def test_editable_jaws_and_contact_choices(tmp_path):
    roots = [str(ROOT), str(tmp_path)]
    document, _ = load_scenario_artifact(str(SOURCE), allowed_roots=roots)
    deployment = document["deployment_draft"]
    row = _tool(deployment)
    assert profile_facts()[row["component_profile_id"]]["jawSlots"]["left"]["pad"] == "po_left_pad"
    assert "gripper_pads" in _tool_declarations(None, row)["collisionBodies"]
    selection = _selection()
    selection["left"]["finger"] = deepcopy(selection["left"]["pad"])
    del selection["left"]["finger"]["pose"]
    row["model_source"]["jaw_geometry"] = selection
    assert "gripper_pads" in _tool_declarations(None, row)["collisionBodies"]
    destination = tmp_path / SOURCE.name
    rebased = rebase_deployment_intent_sources(
        deployment, source_project_root=SOURCE, destination_project_root=destination
    )
    for before, after in zip(jaw_meshes(deployment), jaw_meshes(rebased), strict=True):
        assert (SOURCE / before["path"]).resolve() == (destination / after["path"]).resolve()
    for _ in range(2):
        export_scenario_artifact(document, str(destination), source_project_path=str(SOURCE),
                                 allowed_roots=roots)
    copied, _, _, diagnostics = capture_scenario_artifact_with_diagnostics(
        str(destination), allowed_roots=[str(destination)]
    )
    assert not diagnostics
    intent = copied["deployment_draft"]
    model = _tool(intent)["model_source"]
    assert model["jaw_geometry"]["left"]["pad"]["pose"] == selection["left"]["pad"]["pose"]
    for mesh in jaw_meshes(intent):
        assert (destination / mesh["path"]).resolve().is_relative_to(destination)
    stock = ROOT / "manyforge_example_models/models/pincopen"
    for kind in ("urdf", "srdf"):
        assert (destination / model[kind]["project_path"]).read_bytes() == (
            stock / f"pincopen.{kind}"
        ).read_bytes()


@pytest.mark.parametrize("invalid", ["unknown_slot", "missing_collision", "other_profile"])
def test_invalid_jaw_selection(invalid):
    document, _ = load_scenario_artifact(str(SOURCE), allowed_roots=[str(ROOT)])
    intent = document["deployment_draft"]
    row = _tool(intent)
    selection = _selection()
    row["model_source"]["jaw_geometry"] = selection
    if invalid == "unknown_slot":
        selection["other"] = selection.pop("left")
    elif invalid == "missing_collision":
        del selection["left"]["pad"]["collision"]
    else:
        row["component_profile_id"] = "other.tool"
    with pytest.raises(DeploymentIntentError, match="jaw_geometry"):
        validate_deployment_intent(intent, source="fixture")


def test_jaw_pad_removal_only_hides_unbound_role(tmp_path):
    document, _ = load_scenario_artifact(str(SOURCE), allowed_roots=[str(ROOT)])
    deployment = document["deployment_draft"]
    row = _tool(deployment)
    removed = {"pad": {"removed": True}}
    row["model_source"]["jaw_geometry"] = {"left": removed}
    assert "gripper_pads" in _tool_declarations(None, row)["collisionBodies"]
    row["model_source"]["jaw_geometry"]["right"] = deepcopy(removed)
    bodies = _tool_declarations(None, row)["collisionBodies"]
    assert "gripper_pads" not in bodies
    assert "gripper_fingers" in bodies
    assert not list(jaw_meshes(deployment))
