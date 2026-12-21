"""Upgrade and load (OD-391): a Scenario saved in an older file format is
upgraded in place by the converters' own code, with one backup kept."""

from __future__ import annotations

from copy import deepcopy
import errno
import json
import os
from pathlib import Path
import uuid

import pytest
from fastapi import FastAPI
from fastapi.testclient import TestClient

from manyforge_behavior.catalog import EXPECTED_CONTENT_VERSION
from manyforge_behavior.node_environment import build_node_environment
from manyforge_behavior.program import Program
from manyforge_composer.backend import scenario_upgrade
from manyforge_composer.backend.authoring_forest import (
    adopt_active_catalog,
    derive_candidate,
    from_program,
    validate_invariants,
)
from manyforge_composer.backend.deployment_intent import validate_deployment_intent
from manyforge_composer.backend.routes_scenario_documents import (
    create_scenario_document_router,
)
from manyforge_composer.backend.scenario_artifacts import (
    ScenarioArtifactError,
    build_scenario_document,
    capture_scenario_artifact,
    discover_scenario_artifacts,
    save_scenario_artifact,
)
from manyforge_composer.backend.state import ComposerState


_ROOT = Path(__file__).resolve().parents[2]
_PROGRAM = from_program(
    Program(_ROOT / "examples/pick_and_place_minimal.program.yaml",
            build_node_environment().catalog)
)
_ALL = ["collision_rules", "scenario_identity", "program_profile", "compatibility_labels",
        "execution_timing", "lane_blocks"]
# Scenarios as 0.3.1 saved them (examples/<name>.scenario at v0.3.1).
_V031_ROOT = Path(__file__).resolve().parent / "fixtures/scenario_v0_3_1"
# Frame prefixes the current example holds that its 0.3.1 fixture (and so the
# upgrade) leaves empty, by example then robot component.
_POST_0_3_1_FRAME_PREFIXES = {
    "mock_dual_arm_workbench": {"lite6_robot": "lite6/", "ur5e_robot": "ur5e/"},
}
_V031 = _V031_ROOT / "mock_ur5_pick_and_place_minimal"


def _deployment() -> dict:
    return {
        "api_version": "manyforge.deployment_intent.v4",
        "collision_rules": [{"rule_id": "everything", "clearance_m": 0.001}],
        "components": [{
            "component_id": "fixture_robot",
            "component_profile_id": "fixture_native_v1",
            "model_source": {"urdf": {"project_path": "../model.urdf"}, "package_roots": {}},
            "root_pose_in_cell": {"position_m": [0.0, 0.0, 0.0],
                                  "orientation_xyzw": [0.0, 0.0, 0.0, 1.0]},
            "target_settings": {},
            "configuration": {},
        }],
        "attachments": [],
        "policies": {},
    }


def _current(tmp_path: Path, name: str = "cell") -> Path:
    """A Scenario saved in the current format, with an extra asset file."""

    tmp_path.mkdir(parents=True, exist_ok=True)
    (tmp_path / "model.urdf").write_text('<robot name="fixture"/>\n', encoding="utf-8")
    document = build_scenario_document(
        scenario_id=name, name=name, description="Upgrade fixture",
        program_draft=deepcopy(_PROGRAM), deployment_draft=_deployment(),
        manyforge_version="0.4.0", last_known_status="ready",
    )
    project = Path(save_scenario_artifact(
        document, str(tmp_path / f"{name}.scenario"),
        allowed_roots=[str(tmp_path)], overwrite=False,
    ))
    (project / "assets").mkdir()
    (project / "assets" / "part.stl").write_bytes(b"solid part\nendsolid part\n")
    return project


def _edit(project: Path, member: str, change) -> None:
    path = project / member
    value = json.loads(path.read_text(encoding="utf-8"))
    change(value)
    path.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")


def _age(project: Path, conversions: list[str]) -> None:
    """Write the older formats the named conversions convert back."""

    if "lane_blocks" in conversions:
        _edit(project, "deployment.yaml", lambda value: value.update(
            api_version="manyforge.deployment_intent.v3"))
    if "collision_rules" in conversions:
        def old_deployment(value: dict) -> None:
            value["api_version"] = "manyforge.deployment_intent.v2"
            del value["collision_rules"]

        def old_program(value: dict) -> None:
            value["api_version"] = "manyforge.program.v3"
            value["catalog"] = {"api_version": "manyforge.node_catalog.v3",
                                "content_version": "3.0.0"}

        _edit(project, "deployment.yaml", old_deployment)
        _edit(project, "program.yaml", old_program)
    if "scenario_identity" in conversions:
        _edit(project, "program.yaml", lambda value: value.update(
            program_id="cell", name="Cell", description="An older Program"))
        _edit(project, "deployment.yaml", lambda value: value.update(
            deployment_artifact_id="cell", name="Cell"))
    if "program_profile" in conversions:
        _edit(project, "program.yaml", lambda value: value.update(
            program_profile="composable-cell-v1"))
    if "execution_timing" in conversions and "collision_rules" not in conversions:
        _edit(project, "program.yaml", _program_v4)
    if "compatibility_labels" in conversions:
        _edit(project, "program.yaml", lambda value: value.update(
            compatibility={"assistant": "optional", "lanes": ["manyforge-only"]}))
        _edit(project, "deployment.yaml", lambda value: value.update(
            compatibility={"lane": "manyforge-only", "provides": [], "tags": ["cell"]}))


def _program_v4(value: dict) -> None:
    value["api_version"] = "manyforge.program.v4"
    value["catalog"] = {"api_version": "manyforge.node_catalog.v3", "content_version": "4.0.0"}


def _expected(conversion: str) -> list[str]:
    """A Program older than v4 also takes the v4 to v5 conversion."""

    return (
        [conversion, "execution_timing", "lane_blocks"]
        if conversion == "collision_rules" else [conversion]
    )


def _files(folder: Path) -> dict[str, bytes]:
    return {str(path.relative_to(folder)): path.read_bytes()
            for path in sorted(folder.rglob("*")) if path.is_file()}


def _client(tmp_path: Path) -> TestClient:
    app = FastAPI()
    app.include_router(create_scenario_document_router(
        ComposerState(application_start_id=0x3F9A0000000000B1,
                      allowed_fs_roots=[str(tmp_path)])))
    return TestClient(app)


def _upgrade(client: TestClient, project: Path, key: str | None = None):
    return client.post("/api/scenario-documents/upgrade",
                       json={"path": str(project), "request_key": key or uuid.uuid4().hex})


def _check(client: TestClient, project: Path):
    return client.get("/api/scenario-documents/upgrade", params={"path": str(project)})


def _siblings(project: Path) -> list[str]:
    return sorted(path.name for path in project.parent.iterdir() if path.is_dir())


def test_check_names_every_conversion_and_writes_nothing(tmp_path: Path) -> None:
    project = _current(tmp_path)
    _age(project, _ALL)
    before = _files(project)

    reply = _check(_client(tmp_path), project)

    assert reply.status_code == 200
    body = reply.json()
    assert body["api_version"] == "manyforge.scenario_upgrade.v1"
    assert body["status"] == "available"
    assert [row["conversion"] for row in body["conversions"]] == _ALL
    assert body["backup_path"] is None
    assert body["backup_pattern"] == f"{project}.before-0.5.0-YYYYMMDDTHHMMSSZ"
    assert _files(project) == before
    assert _siblings(project) == ["cell.scenario"]


def test_upgrade_keeps_the_original_as_backup_and_the_scenario_loads(tmp_path: Path) -> None:
    project = _current(tmp_path)
    current_program = json.loads((project / "program.yaml").read_text(encoding="utf-8"))
    _age(project, _ALL)
    with pytest.raises(ScenarioArtifactError):
        capture_scenario_artifact(str(project), allowed_roots=[str(tmp_path)])
    before = _files(project)

    reply = _upgrade(_client(tmp_path), project)

    assert reply.status_code == 200, reply.text
    body = reply.json()
    assert body["status"] == "upgraded"
    assert [row["conversion"] for row in body["conversions"]] == _ALL
    backup = Path(body["backup_path"])
    assert backup.parent == project.parent
    assert backup.name.startswith("cell.scenario.before-0.5.0-")
    # One backup, exactly the original; no copy left behind.
    assert _files(backup) == before
    assert _siblings(project) == sorted(["cell.scenario", backup.name])
    # The upgraded Scenario loads, as current as a Save writes it.
    document, _source, _digest = capture_scenario_artifact(
        str(project), allowed_roots=[str(tmp_path)])
    assert document["program_draft"] == current_program
    assert document["deployment_draft"]["collision_rules"] == [
        {"rule_id": "everything", "clearance_m": 0.001}]
    assert "compatibility" not in document["deployment_draft"]
    assert (project / "assets" / "part.stl").read_bytes() == before["assets/part.stl"]


@pytest.mark.parametrize("conversion", _ALL)
def test_each_conversion_alone_is_offered_and_applied(tmp_path: Path, conversion: str) -> None:
    project = _current(tmp_path)
    _age(project, [conversion])
    client = _client(tmp_path)

    assert [row["conversion"] for row in _check(client, project).json()["conversions"]] == (
        _expected(conversion))
    reply = _upgrade(client, project)

    assert reply.status_code == 200, reply.text
    assert [row["conversion"] for row in reply.json()["conversions"]] == _expected(conversion)
    capture_scenario_artifact(str(project), allowed_roots=[str(tmp_path)])


def test_a_current_scenario_is_left_alone_without_a_backup(tmp_path: Path) -> None:
    project = _current(tmp_path)
    before = _files(project)
    client = _client(tmp_path)

    checked = _check(client, project).json()
    upgraded = _upgrade(client, project).json()

    assert checked["status"] == "current" and checked["conversions"] == []
    assert upgraded["status"] == "current" and upgraded["backup_path"] is None
    assert _files(project) == before
    assert _siblings(project) == ["cell.scenario"]


def test_the_same_request_again_keeps_one_backup(tmp_path: Path) -> None:
    project = _current(tmp_path)
    _age(project, _ALL)
    client = _client(tmp_path)
    key = uuid.uuid4().hex

    first = _upgrade(client, project, key).json()
    upgraded = _files(project)
    again = _upgrade(client, project, key).json()

    assert first["status"] == "upgraded"
    assert again["status"] == "current"
    assert _files(project) == upgraded
    assert len(_siblings(project)) == 2


def test_a_part_without_a_counterpart_is_refused_and_nothing_changes(tmp_path: Path) -> None:
    project = _current(tmp_path)
    _age(project, _ALL)

    def undeclared_policy(value: dict) -> None:
        value["forest"][0]["children"][0].setdefault("parameters", {})[
            "contact_policy_id"] = "missing_policy"

    _edit(project, "program.yaml", undeclared_policy)
    before = _files(project)
    client = _client(tmp_path)

    for reply in (_check(client, project), _upgrade(client, project)):
        assert reply.status_code == 409
        detail = reply.json()["detail"]
        assert detail["code"] == "scenario_upgrade_conversion_failed"
        assert detail["context"] == {"conversion": "collision_rules"}
        assert "missing_policy" in detail["message"]
        assert str(project / "program.yaml") in detail["message"]
    assert _files(project) == before
    assert _siblings(project) == ["cell.scenario"]
    # Hidden staging copies are gone too.
    assert sorted(os.listdir(tmp_path)) == ["cell.scenario", "model.urdf"]


def test_a_failed_exchange_is_refused_and_nothing_changes(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
) -> None:
    """Where renameat2(RENAME_EXCHANGE) is unavailable (old kernel, file
    system without it), the upgrade is refused; there is no two-step swap."""

    project = _current(tmp_path)
    _age(project, _ALL)
    before = _files(project)

    def unsupported(_first, _second) -> None:
        raise OSError(errno.EINVAL, "Invalid argument")

    monkeypatch.setattr(scenario_upgrade, "_exchange", unsupported)
    reply = _upgrade(_client(tmp_path), project)

    assert reply.status_code == 400
    detail = reply.json()["detail"]
    assert detail["code"] == "scenario_artifact_write_failed"
    assert "the Scenario is unchanged" in detail["message"]
    assert _files(project) == before
    assert sorted(os.listdir(tmp_path)) == ["cell.scenario", "model.urdf"]


class _Crash(BaseException):
    """The process dying between the exchange and the backup rename."""


def test_a_crash_after_the_exchange_leaves_the_upgraded_scenario_in_place(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
) -> None:
    project = _current(tmp_path)
    current_program = json.loads((project / "program.yaml").read_text(encoding="utf-8"))
    _age(project, _ALL)
    before = _files(project)

    def crash(_source, _destination) -> None:
        raise _Crash

    monkeypatch.setattr(scenario_upgrade.os, "rename", crash)
    with pytest.raises(_Crash):
        scenario_upgrade.upgrade_scenario(
            str(project), allowed_roots=[str(tmp_path)], version="0.4.0",
            request_key=uuid.uuid4().hex)

    # The Scenario's folder is the converted one ...
    document, _source, _digest = capture_scenario_artifact(
        str(project), allowed_roots=[str(tmp_path)])
    assert document["program_draft"] == current_program
    # ... and the original is whole at the copy's hidden name.
    stages = [path for path in tmp_path.iterdir()
              if path.name.startswith(".cell.scenario.upgrade-")]
    assert len(stages) == 1
    assert _files(stages[0]) == before
    assert sorted(path.name for path in tmp_path.iterdir()) == sorted(
        ["cell.scenario", "model.urdf", stages[0].name])


def test_an_upgrade_outside_the_allowed_folders_is_refused(tmp_path: Path) -> None:
    project = _current(tmp_path / "elsewhere")
    _age(project, _ALL)
    allowed = tmp_path / "allowed"
    allowed.mkdir()

    reply = _upgrade(_client(allowed), project)

    assert reply.status_code == 403
    assert reply.json()["detail"]["code"] == "scenario_artifact_path_invalid"


def test_an_upgraded_0_3_1_scenario_builds(tmp_path: Path) -> None:
    project = tmp_path / "mock_ur5_pick_and_place_minimal.scenario"
    project.mkdir()
    for member in ("scenario.yaml", "program.yaml", "deployment.yaml"):
        (project / member).write_bytes((_V031 / member).read_bytes())

    reply = _upgrade(_client(tmp_path), project)

    assert reply.status_code == 200, reply.text
    assert [row["conversion"] for row in reply.json()["conversions"]] == [
        "robot_controllers", *_ALL]
    program = json.loads((project / "program.yaml").read_text(encoding="utf-8"))
    assert "compatibility" not in program
    label_changes = next(row["changes"] for row in reply.json()["conversions"]
                         if row["conversion"] == "compatibility_labels")
    assert label_changes == ["program.yaml: compatibility removed",
                             "deployment.yaml: compatibility removed"]
    catalog = build_node_environment().catalog
    adopt_active_catalog(program, catalog)
    validate_invariants(program, catalog)
    built, diagnostics = derive_candidate(program, catalog)
    assert built is not None, diagnostics
    validate_deployment_intent(
        json.loads((project / "deployment.yaml").read_text(encoding="utf-8")),
        source="deployment.yaml")


def _upgraded_0_3_1(tmp_path: Path, name: str) -> tuple[dict, list[dict]]:
    """Upgrade a 0.3.1 Scenario fixture; its valid upgraded Deployment and
    the conversion rows. (Its model sources name the repository's models by
    a relative path, so the Scenario isn't loaded from the test folder.)"""

    project = tmp_path / f"{name}.scenario"
    project.mkdir()
    for member in ("scenario.yaml", "program.yaml", "deployment.yaml"):
        (project / member).write_bytes((_V031_ROOT / name / member).read_bytes())
    reply = _upgrade(_client(tmp_path), project)
    assert reply.status_code == 200, reply.text
    deployment = json.loads((project / "deployment.yaml").read_text(encoding="utf-8"))
    validate_deployment_intent(deployment, source="deployment.yaml")
    return deployment, reply.json()["conversions"]


def _controller_rows(deployment: dict) -> dict[str, dict]:
    """The robot controller rows (owner and members), without the arm's
    model, settings and configuration."""

    rows = {row["component_id"]: row for row in deployment["components"]}
    owners = {row["owner"] for row in rows.values() if "owner" in row}
    return {
        component_id: {key: value for key, value in row.items()
                       if key not in ("model_source", "target_settings", "configuration", "lanes",
                                      "root_pose_in_cell", "frame_prefix")}
        for component_id, row in rows.items() if "owner" in row or component_id in owners
    }


def test_an_upgraded_0_3_1_lite6_scenario_names_the_robot_controller_model(
    tmp_path: Path,
) -> None:
    """OD-462: `ufactory.lite6_machine` is `ufactory.lite6_controller`; the
    rows are otherwise unchanged."""

    deployment, conversions = _upgraded_0_3_1(tmp_path, "real_lite6_arm_observation")

    assert conversions[0] == {"conversion": "robot_controllers", "changes": [
        "deployment.yaml: lite6: component_profile_id ufactory.lite6_machine is now "
        "ufactory.lite6_controller"]}
    assert [row["conversion"] for row in conversions[1:]] == _ALL
    assert _controller_rows(deployment) == {
        "lite6": {"component_id": "lite6", "component_profile_id": "ufactory.lite6_controller",
                  "lane": "real"},
        "lite6_robot": {"component_id": "lite6_robot", "component_profile_id": "ufactory.lite6",
                        "owner": "lite6", "role": "arm"},
        "lite6_robot_controller_io": {
            "active": False, "component_id": "lite6_robot_controller_io",
            "component_profile_id": "ufactory.lite6_controller_io",
            "owner": "lite6", "role": "controller_io"},
        "lite6_robot_tool_io": {
            "active": False, "component_id": "lite6_robot_tool_io",
            "component_profile_id": "ufactory.lite6_tool_io",
            "owner": "lite6", "role": "tool_io"},
    }


def test_an_upgraded_0_3_1_ur10e_scenario_gains_its_robot_controller(tmp_path: Path) -> None:
    """OD-462: a UR arm without an owner becomes the arm member of a new UR
    robot controller on its lane, with inactive I/O members; it keeps its id."""

    deployment, conversions = _upgraded_0_3_1(tmp_path, "mock_ur10e_pick_and_place")

    assert conversions[0] == {"conversion": "robot_controllers", "changes": [
        "deployment.yaml: ur10e_robot: arm of the new robot controller ur10e "
        "(universal_robots.ur10e_controller, lane mock), with the inactive I/O members "
        "ur10e_robot_controller_io, ur10e_robot_tool_io"]}
    assert [row["conversion"] for row in conversions[1:]] == _ALL
    assert _controller_rows(deployment) == {
        "ur10e": {"component_id": "ur10e",
                  "component_profile_id": "universal_robots.ur10e_controller",
                  "lane": "mock"},
        "ur10e_robot": {"component_id": "ur10e_robot",
                        "component_profile_id": "universal_robots.ur10e",
                        "owner": "ur10e", "role": "arm"},
        "ur10e_robot_controller_io": {
            "active": False, "component_id": "ur10e_robot_controller_io",
            "component_profile_id": "universal_robots.ur10e_controller_io",
            "owner": "ur10e", "role": "controller_io"},
        "ur10e_robot_tool_io": {
            "active": False, "component_id": "ur10e_robot_tool_io",
            "component_profile_id": "universal_robots.ur10e_tool_io",
            "owner": "ur10e", "role": "tool_io"},
    }
    ids = [row["component_id"] for row in deployment["components"]]
    assert ids == sorted(ids)


@pytest.mark.parametrize("name", [
    "mock_ur10e_pick_and_place", "mock_ur5_pick_and_place_minimal",
    "real_lite6_arm_observation", "mock_dual_arm_workbench",
])
def test_an_upgraded_0_3_1_example_is_the_current_example(tmp_path: Path, name: str) -> None:
    """The 0.3.1 example upgrades to exactly the Deployment the current
    example holds (OD-462 robot controllers included), apart from the
    authored changes the example gained after 0.3.1 and the upgrade does not
    make: the dual-arm example's two arms got distinct frame prefixes."""

    upgraded, _conversions = _upgraded_0_3_1(tmp_path, name)
    for component_id, prefix in _POST_0_3_1_FRAME_PREFIXES.get(name, {}).items():
        row = next(row for row in upgraded["components"] if row["component_id"] == component_id)
        assert row["frame_prefix"] == ""
        row["frame_prefix"] = prefix
    example = json.loads((_ROOT / f"examples/{name}.scenario/deployment.yaml").read_text(
        encoding="utf-8"))
    assert upgraded == example


def test_a_v3_deployment_is_not_converted_by_robot_controllers(tmp_path: Path) -> None:
    """The lane-block step leaves the old v3 component ids intact."""

    project = _current(tmp_path)
    _edit(project, "deployment.yaml", lambda value: value["components"][0].update(
        component_profile_id="universal_robots.ur10e", lane="mock"))
    _age(project, ["lane_blocks"])
    client = _client(tmp_path)
    checked = _check(client, project).json()

    assert [row["conversion"] for row in checked["conversions"]] == ["lane_blocks"]
    reply = _upgrade(client, project)
    assert reply.status_code == 200, reply.text
    upgraded = json.loads((project / "deployment.yaml").read_text(encoding="utf-8"))
    assert upgraded["components"][0]["component_profile_id"] == "universal_robots.ur10e"


def test_saved_0_4_2_lane_settings_move_without_changing_the_selection(tmp_path: Path) -> None:
    project = _current(tmp_path)
    _age(project, ["lane_blocks"])
    inputs = [{
        "signal_name": "TI0",
        "spring_slider": {"component_id": "holder", "element_id": "rod"},
        "b": [{"kind": "scene_object", "scene_resource_id": "endplate"}],
    }]
    positions = [0.0, 0.1, 0.2, 0.3, 0.4, 0.5]

    def old_rows(value: dict) -> None:
        arm = value["components"][0]
        arm.update(component_profile_id="ufactory.lite6", owner="lite6", role="arm")
        arm["configuration"] = {
            "runtime_kind": "ros2_control",
            "runtime_configuration": {
                "initial_joint_positions_rad": positions, "execution_tick_hz": 100,
                "stop_lead_in_anchor": "measured", "controller_tcp_offset_sync": False,
            },
        }
        value["components"].extend([
            {"component_id": "lite6", "component_profile_id": "ufactory.lite6_controller",
             "lane": "real", "configuration": {"device_address_ref": "lite6_main"}},
            {"component_id": "tool_io", "component_profile_id": "ufactory.lite6_tool_io",
             "owner": "lite6", "role": "tool_io", "mock_inputs": inputs},
        ])

    _edit(project, "deployment.yaml", old_rows)
    with pytest.raises(ScenarioArtifactError) as error:
        capture_scenario_artifact(str(project), allowed_roots=[str(tmp_path)])
    assert error.value.code == "scenario_deployment_intent_invalid"
    before = _files(project)
    reply = _upgrade(_client(tmp_path), project)
    assert reply.status_code == 200, reply.text
    assert _files(Path(reply.json()["backup_path"])) == before
    document, _source, _digest = capture_scenario_artifact(
        str(project), allowed_roots=[str(tmp_path)])
    rows = {row["component_id"]: row for row in document["deployment_draft"]["components"]}
    assert rows["lite6"]["lane"] == "real"
    assert rows["lite6"]["configuration"] == {}
    assert rows["lite6"]["lanes"] == {"real": {"device_address_ref": "lite6_main"}}
    arm = rows["fixture_robot"]
    assert arm["configuration"]["runtime_configuration"] == {"execution_tick_hz": 100}
    assert arm["lanes"] == {
        "mock": {"initial_joint_positions_rad": positions},
        "isaac": {"initial_joint_positions_rad": positions},
        "real": {"stop_lead_in_anchor": "measured", "controller_tcp_offset_sync": False},
    }
    assert rows["tool_io"]["lanes"] == {
        "mock": {"mock_inputs": inputs}, "isaac": {"mock_inputs": inputs},
    }


def test_the_load_list_skips_upgrade_backups_and_staging_copies(tmp_path: Path) -> None:
    project = _current(tmp_path)
    _age(project, _ALL)
    backup = Path(_upgrade(_client(tmp_path), project).json()["backup_path"])
    staging = tmp_path / ".cell.scenario.upgrade-0123456789abcdef"
    staging.mkdir()
    (staging / "scenario.yaml").write_bytes((backup / "scenario.yaml").read_bytes())

    _directory, entries = discover_scenario_artifacts(
        str(tmp_path), allowed_roots=[str(tmp_path)], manyforge_version="0.4.0")

    assert [entry["path"] for entry in entries] == [str(project)]


def test_a_compatibility_only_scenario_is_refused_as_older_and_upgrades_to_load(
    tmp_path: Path,
) -> None:
    """The removed compatibility labels are refused like the other removed
    fields, so the Load dialog's upgrade check runs and offers the one
    conversion."""

    project = _current(tmp_path)
    _edit(project, "program.yaml", lambda value: value.update(
        compatibility={"assistant": "optional", "requires": [], "tags": ["pick"]}))
    with pytest.raises(ScenarioArtifactError) as refused:
        capture_scenario_artifact(str(project), allowed_roots=[str(tmp_path)])
    assert refused.value.code == "scenario_document_dropped_fields"
    assert "program.yaml: compatibility" in str(refused.value)
    client = _client(tmp_path)

    checked = _check(client, project).json()
    upgraded = _upgrade(client, project).json()

    assert checked["status"] == "available"
    assert [row["conversion"] for row in checked["conversions"]] == ["compatibility_labels"]
    assert upgraded["status"] == "upgraded"
    document, _source, _digest = capture_scenario_artifact(
        str(project), allowed_roots=[str(tmp_path)])
    assert "compatibility" not in document["program_draft"]


def test_a_v4_program_is_refused_at_load_and_converts_with_its_behaviour(tmp_path: Path) -> None:
    """OD-411: a v4 Program is refused with guidance; Upgrade and load writes
    v5 with no new setting (every default, D29) and drops the motion group's
    `independent` policy (OD-426)."""

    project = _current(tmp_path)
    _age(project, ["execution_timing"])

    def grouped(value: dict) -> None:
        value["execution_groups"] = {"robot_group": {"execution_policy": "independent"}}
        value["forest"][0]["execution_groups"] = ["robot_group"]

    _edit(project, "program.yaml", grouped)
    before = json.loads((project / "program.yaml").read_text(encoding="utf-8"))
    client = _client(tmp_path)

    checked = _check(client, project).json()
    upgraded = _upgrade(client, project)

    assert checked["status"] == "available"
    assert [row["conversion"] for row in checked["conversions"]] == ["execution_timing"]
    assert upgraded.status_code == 200, upgraded.text
    changes = upgraded.json()["conversions"][0]["changes"]
    assert "program.yaml: execution_groups.robot_group: execution_policy independent removed" in (
        changes)
    after = json.loads((project / "program.yaml").read_text(encoding="utf-8"))
    assert after["api_version"] == "manyforge.program.v5"
    assert after["catalog"] == {"api_version": "manyforge.node_catalog.v4",
                                "content_version": EXPECTED_CONTENT_VERSION}
    assert after["execution_groups"] == {"robot_group": {}}
    # Nothing else changed: no timing, zone, trigger or Program setting.
    for value in (before, after):
        value.pop("api_version")
        value.pop("catalog")
        value.pop("execution_groups")
    assert after == before
    capture_scenario_artifact(str(project), allowed_roots=[str(tmp_path)])


def test_a_synchronized_group_policy_is_refused_and_nothing_changes(tmp_path: Path) -> None:
    project = _current(tmp_path)
    _age(project, ["execution_timing"])
    _edit(project, "program.yaml", lambda value: value.update(
        execution_groups={"robot_group": {"execution_policy": "common_start"}}))
    before = _files(project)
    client = _client(tmp_path)

    for reply in (_check(client, project), _upgrade(client, project)):
        assert reply.status_code == 409
        detail = reply.json()["detail"]
        assert detail["code"] == "program_execution_policy_unsupported"
        assert "never supported" in detail["message"]
    assert _files(project) == before
    assert _siblings(project) == ["cell.scenario"]


def _with_simulation_reset(value: dict) -> None:
    value["forest"][0]["children"].append({
        "children": [], "instance_id": "reset_simulation", "node_id": "simulation.reset",
        "parameters": {}})


def test_simulation_nodes_without_a_simulator_component_gain_it(tmp_path: Path) -> None:
    """OD-427: the simulation nodes reach the simulator through the
    Scenario's simulator component; the upgrade adds Isaac Sim's, shown in its
    check, and changes nothing else."""

    project = _current(tmp_path)
    _edit(project, "program.yaml", _with_simulation_reset)
    program = json.loads((project / "program.yaml").read_text(encoding="utf-8"))
    deployment = json.loads((project / "deployment.yaml").read_text(encoding="utf-8"))
    client = _client(tmp_path)

    checked = _check(client, project).json()
    upgraded = _upgrade(client, project)

    assert checked["status"] == "available"
    assert checked["conversions"] == [{
        "conversion": "simulator_component",
        "changes": ["deployment.yaml: components: simulator component isaac_sim "
                    "(nvidia.isaac_sim, lane isaac) added for the Program's simulation nodes"],
    }]
    assert upgraded.status_code == 200, upgraded.text
    assert upgraded.json()["conversions"] == checked["conversions"]
    document, _source, _digest = capture_scenario_artifact(
        str(project), allowed_roots=[str(tmp_path)])
    assert document["program_draft"] == program
    components = document["deployment_draft"]["components"]
    assert [row["component_id"] for row in components] == ["fixture_robot", "isaac_sim"]
    assert components[1] == {
        "component_id": "isaac_sim",
        "component_profile_id": "nvidia.isaac_sim",
        "configuration": {"runtime_configuration": {}, "runtime_kind": "simulator"},
        "lane": "isaac",
        "target_settings": {},
    }
    assert components[0] == deployment["components"][0]
    validate_deployment_intent(document["deployment_draft"], source="deployment.yaml")
    # Upgraded once: the Scenario is current now.
    assert _check(client, project).json()["status"] == "current"


def test_a_scenario_with_a_simulator_or_without_simulation_nodes_is_left_alone(
    tmp_path: Path,
) -> None:
    without_nodes = _current(tmp_path, "plain")
    with_simulator = _current(tmp_path, "simulated")
    _edit(with_simulator, "program.yaml", _with_simulation_reset)
    _edit(with_simulator, "deployment.yaml", lambda value: value["components"].append({
        "component_id": "sim", "component_profile_id": "nvidia.isaac_sim", "lane": "isaac",
        "configuration": {"runtime_configuration": {}, "runtime_kind": "simulator"},
        "target_settings": {}}))
    client = _client(tmp_path)

    assert _check(client, without_nodes).json()["status"] == "current"
    assert _check(client, with_simulator).json()["status"] == "current"


def test_an_older_scenario_with_simulation_nodes_takes_every_conversion(tmp_path: Path) -> None:
    project = _current(tmp_path)
    _edit(project, "program.yaml", _with_simulation_reset)
    _age(project, _ALL)

    reply = _upgrade(_client(tmp_path), project)

    assert reply.status_code == 200, reply.text
    assert [row["conversion"] for row in reply.json()["conversions"]] == [
        *_ALL[:-1], "simulator_component", "lane_blocks"]
    document, _source, _digest = capture_scenario_artifact(
        str(project), allowed_roots=[str(tmp_path)])
    assert [row["component_id"] for row in document["deployment_draft"]["components"]] == [
        "fixture_robot", "isaac_sim"]
