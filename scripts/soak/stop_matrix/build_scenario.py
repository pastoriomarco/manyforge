#!/usr/bin/env python3
"""Compose the live Stop matrix's Mock cell from the bundled examples.

The Scenario ``mock_stop_matrix_cell`` (next to this file) is the two-robot
Mock bench of ``mock_dual_arm_separate_groups`` (UR5e and Lite 6 behind a
wall, one motion group per robot) with every node kind the Stop matrix stops
(plan INDUSTRIAL_EXECUTION_PLAN §5, OD-401), each taken unchanged from the
example that already runs it, except where noted:

- station I/O before the robots (``mock_lite6_io_nodes``): Get input, Wait for
  input (its Mock change comes after 3 s instead of 250 ms, timeout 10 s, so
  a Stop can land while it waits), Check input, Set output; then a 3 s Timer
  (``mock_lite6_motion_retry``'s timer, longer);
- in Parallel, group ``lite6_arm``: the pneumatic pick and place of
  ``mock_lite6_pneumatic_pick_and_place`` (joint and Cartesian moves, the
  pneumatic gripper with its grasp input, scene attach and detach, Set value);
  group ``ur5e_arm``: the two UR5e joint moves of ``mock_dual_arm_workbench``
  with the Robotiq 2F-85 servo gripper commands of ``mock_ur5_pick_and_place``
  and a 3 s Timer between them;
- a failure hold (``mock_lite6_intervention_hold``'s unreachable move, no
  automatic retry, the Program's speed parameters) in a Fallback whose
  alternative sets a key;
- Set output (clamp off).

The Deployment is ``mock_dual_arm_separate_groups``' with the pneumatic
``lite_gripper`` and its ``gripper_io`` of the pneumatic example and the
``station_io`` of ``mock_lite6_io_nodes``. The pneumatic example's interrupt
rule is left out (a rule's Stop is not a cell of this matrix).

Run in the development container (it uses the Composer's own Scenario
writer, which pins the digests and the source snapshot)::

    python3 scripts/soak/stop_matrix/build_scenario.py

It replaces the Scenario folder.
"""

from __future__ import annotations

import argparse
from copy import deepcopy
import json
from pathlib import Path
import shutil
import sys
from typing import Any

ROOT = Path(__file__).resolve().parents[3]
EXAMPLES = ROOT / "examples"
HERE = Path(__file__).resolve().parent
SCENARIO_ID = "mock_stop_matrix_cell"
TARGET = HERE / f"{SCENARIO_ID}.scenario"
DESCRIPTION = (
    "Live Stop matrix cell (OD-401): Mock UR5e and Lite 6 on a wall-separated bench, one motion group "
    "per robot. Station I/O (get, wait 3 s for part_present, check, set clamp) and a 3 s timer; then in "
    "parallel the Lite 6 pneumatic pick and place (joint and Cartesian moves, pneumatic gripper, scene "
    "attach and detach) and the UR5e joint moves with the Robotiq servo gripper and a 3 s timer; then "
    "an unreachable move that holds for intervention (Continue takes the alternative); clamp off. "
    "Composed from the bundled examples by scripts/soak/stop_matrix/build_scenario.py."
)
GROUPS = {"lite6_arm": {}, "ur5e_arm": {}}


def _document(name: str, member: str) -> dict[str, Any]:
    return json.loads((EXAMPLES / f"{name}.scenario" / member).read_text())


def _nodes(program: dict[str, Any]) -> dict[str, dict[str, Any]]:
    found: dict[str, dict[str, Any]] = {}

    def walk(nodes: list[dict[str, Any]]) -> None:
        for node in nodes:
            found[node["instance_id"]] = node
            walk(node["children"])

    walk(program["forest"])
    return found


def _node(nodes: dict[str, dict[str, Any]], instance_id: str, rename: str | None = None) -> dict[str, Any]:
    node = deepcopy(nodes[instance_id])
    node.pop("execution_groups", None)  # inherited from the branch
    if rename is not None:
        node["instance_id"] = rename
    return node


def _composite(node_id: str, instance_id: str, children: list[dict[str, Any]], **extra: Any) -> dict[str, Any]:
    return {"children": children, "instance_id": instance_id, "node_id": node_id,
            "parameters": extra.pop("parameters", {}), **extra}


def _program() -> dict[str, Any]:
    io = _document("mock_lite6_io_nodes", "program.yaml")
    pneumatic = _document("mock_lite6_pneumatic_pick_and_place", "program.yaml")
    workbench = _document("mock_dual_arm_workbench", "program.yaml")
    ur5 = _document("mock_ur5_pick_and_place", "program.yaml")
    hold = _document("mock_lite6_intervention_hold", "program.yaml")
    retry = _document("mock_lite6_motion_retry", "program.yaml")
    io_nodes, pick, bench, robotiq = _nodes(io), _nodes(pneumatic), _nodes(workbench), _nodes(ur5)
    hold_nodes, retry_nodes = _nodes(hold), _nodes(retry)

    wait_part = _node(io_nodes, "wait_part")
    wait_part["parameters"]["timeout_s"] = 10.0
    wait_part["parameters"]["mock_simulation"][0]["change"]["after_ms"] = 3000

    def timer(instance_id: str) -> dict[str, Any]:
        node = _node(retry_nodes, "wait_before_fix", instance_id)
        node["parameters"] = {"duration_s": 3.0, "duration_while_held": "pause"}
        return node

    station = _composite("sequence", "station_prepare", [
        _node(io_nodes, "read_part_initial"), wait_part, _node(io_nodes, "check_part"),
        _node(io_nodes, "clamp_on"), timer("settle_timer"),
    ])
    lite6 = _composite("sequence", "lite6_cycle", [
        _node(pick, instance_id) for instance_id in (
            "open_gripper_start", "move_to_rest", "move_to_pick_approach", "move_to_pick", "close_gripper",
            "attach_graspable", "begin_carrying", "pick_retreat", "move_to_drop_approach", "move_to_drop",
            "end_carrying", "open_gripper_release", "detach_graspable", "drop_retreat", "return_rest")
    ], execution_groups=["lite6_arm"])
    ur5e = _composite("sequence", "ur5e_cycle", [
        _node(robotiq, "open_gripper", "ur5e_open_gripper"),
        _node(bench, "ur5e_joint_motion"),
        _node(robotiq, "close_gripper", "ur5e_close_gripper"),
        timer("ur5e_dwell"),
        _node(bench, "ur5e_joint_motion_2"),
        _node(robotiq, "open_gripper", "ur5e_open_gripper_end"),
    ], execution_groups=["ur5e_arm"])
    unreachable = _node(hold_nodes, "unreachable_hold")
    unreachable["parameters"]["automatic_retries"] = 0
    # The Program's shared speed parameters, as every other move here.
    del unreachable["parameters"]["velocity_scale"]
    unreachable["value_sources"] = deepcopy(pick["move_to_pick"]["value_sources"])
    failure_hold = _composite("fallback", "failure_hold_or_skip", [
        unreachable,
        {"children": [], "instance_id": "hold_skipped", "node_id": "logic.set_value",
         "parameters": {"key": "matrix.hold_skipped", "value": True}},
    ], execution_groups=["lite6_arm"])
    root = _composite("sequence", "stop_matrix_cycle", [
        station,
        _composite("parallel", "robots", [lite6, ur5e], parameters={"success_policy": "all"}),
        failure_hold,
        _node(io_nodes, "clamp_off"),
    ])

    part_initial = next(key for key in io["blackboard"]["keys"] if key["key"] == "trial.part_initial")
    keys = [*pneumatic["blackboard"]["keys"], part_initial,
            {"access": "read_write", "initial": False, "key": "matrix.hold_skipped",
             "persistence": "run", "type": "bool"}]
    namespaces = [*pneumatic["blackboard"]["namespaces"],
                  *(n for n in io["blackboard"]["namespaces"] if n["namespace_id"] == "trial"),
                  {"namespace_id": "matrix", "owner": "program"}]
    blackboard = {"keys": sorted(keys, key=lambda row: row["key"]),
                  "namespaces": sorted(namespaces, key=lambda row: row["namespace_id"])}
    scene = {row["scene_resource_id"]: row for row in workbench["scene"]}
    scene.update({row["scene_resource_id"]: row for row in pneumatic["scene"] if row["scene_resource_id"] != "ground"})
    return {
        "api_version": workbench["api_version"],
        "blackboard": blackboard,
        "catalog": workbench["catalog"],
        "compatibility": {"assistant": "forbidden", "requires": [],
                          "tags": ["dual-robot", "lite6", "stop-matrix", "ur5e"]},
        "execution_groups": GROUPS,
        "forest": [root],
        "parameters": workbench["parameters"],
        "positions": {},
        "program_profile": workbench["program_profile"],
        "scene": [scene[key] for key in sorted(scene)],
        "schema_version": workbench["schema_version"],
    }


def _relocated(value: Any) -> Any:
    """Model paths relative to examples/<name>.scenario, relative to this folder."""
    if isinstance(value, dict):
        return {key: (_relocate_path(item) if key == "project_path" else _relocated(item))
                for key, item in value.items()}
    if isinstance(value, list):
        return [_relocated(item) for item in value]
    return value


def _relocate_path(path: str) -> str:
    absolute = (EXAMPLES / "x.scenario" / path).resolve()
    depth = len(TARGET.relative_to(ROOT).parts)
    return "/".join([".."] * depth + [str(absolute.relative_to(ROOT))])


def _deployment() -> dict[str, Any]:
    bench = _document("mock_dual_arm_separate_groups", "deployment.yaml")
    pneumatic = _document("mock_lite6_pneumatic_pick_and_place", "deployment.yaml")
    io = _document("mock_lite6_io_nodes", "deployment.yaml")
    rows = {row["component_id"]: row for row in bench["components"]}
    pneumatic_rows = {row["component_id"]: row for row in pneumatic["components"]}
    gripper = deepcopy(pneumatic_rows["lite_gripper"])
    rows["lite_gripper"] = gripper
    rows["gripper_io"] = deepcopy(pneumatic_rows["gripper_io"])
    rows["station_io"] = deepcopy(next(row for row in io["components"] if row["component_id"] == "station_io"))
    document = deepcopy(bench)
    document["components"] = [rows[key] for key in sorted(rows)]
    document["compatibility"] = {"provides": [], "tags": ["dual-robot", "mock", "stop-matrix"]}
    return _relocated(document)


def _write(destination: Path) -> None:
    sys.path.insert(0, str(ROOT))
    sys.path.insert(0, str(ROOT / "manyforge_behavior"))
    from manyforge_behavior.authoring_forest import derive_candidate  # noqa: PLC0415
    from manyforge_behavior.catalog import NodeCatalog  # noqa: PLC0415
    from manyforge_composer.backend.scenario_artifacts import (  # noqa: PLC0415
        build_scenario_document, save_scenario_artifact)

    program = _program()
    catalog = NodeCatalog(ROOT / "manyforge_behavior/resources/node_catalog.yaml")
    candidate, diagnostics = derive_candidate(program, catalog)
    if candidate is None or diagnostics:
        raise SystemExit(f"the composed Program does not validate: {diagnostics}")
    version = (ROOT / "VERSION").read_text().strip()
    document = build_scenario_document(
        scenario_id=SCENARIO_ID, name=SCENARIO_ID, description=DESCRIPTION,
        program_draft=program, deployment_draft=_deployment(),
        manyforge_version=version, last_known_status="unknown")
    save_scenario_artifact(document, str(destination), allowed_roots=[str(ROOT), str(destination.parent)],
                           overwrite=False)


def main() -> int:
    argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter).parse_args()
    if TARGET.exists():
        shutil.rmtree(TARGET)
    _write(TARGET)
    print(f"wrote {TARGET.relative_to(ROOT)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
