"""Latency-suite Scenarios, generated from the release under test (OD-441).

Each Scenario keeps the release's own `examples/mock_lite6_io_nodes.scenario`
deployment byte for byte (Mock Lite6 arm, Mock Lite gripper, the Mock I/O
device `station_io`) and replaces only the Program's forest and blackboard,
keeping every other Program member of that release (api_version, catalog,
profile, scene). The forest uses only nodes and parameters that are the same
at 0.3.1 and 0.4.0 (checked against both trees: io.wait_for_input with a
level wait, gripper.command_position, motion.move_to_joint_target, timer,
logic.set_value, sequence, parallel, repeat). The edge is the Mock input
`station_io.edge_sensor`, which no interrupt rule reads.

  latency_edge    repeat: wait edge true -> gripper close -> wait edge false
                  -> gripper open (edge_reaction)
  latency_motion  parallel: the motion branch (repeat: wait edge true ->
                  move B -> wait edge false -> move A) beside four background
                  loops (repeat: a timer of 10/20/30/40 ms, then four value
                  writes) (motion_reaction, motion_jitter)
  latency_chain   repeat: parallel [chain: wait edge true -> 50 value writes;
                  react: wait edge true -> gripper close] -> wait edge false
                  -> gripper open; the chain branch is first in child order
                  (chain_first_request, D37)
  latency_stop    repeat: two long joint moves at velocity scale 0.1
                  (stop, scale)

The member digests and the checked content digest are computed with the
release's own canonical_artifact.py (loaded by file, so its package is not
imported), as a Save would write them; they are advisory at Load.

Usage: python3 latency_scenarios.py <release tree>   (writes <tree>/examples/latency_*.scenario)
"""

from __future__ import annotations

import copy
import importlib.util
import json
import sys
from pathlib import Path
from typing import Any

BASE = "mock_lite6_io_nodes"
EDGE = {"component_id": "station_io", "signal_name": "edge_sensor"}
ARM = {"command_target_id": "arm", "component_id": "lite6_robot"}
GRIPPER = {"command_target_id": "gripper", "component_id": "lite_gripper"}
CHAIN_LENGTH = 50
BACKGROUND_LOOPS = 4
SCENARIOS = ("latency_edge", "latency_motion", "latency_chain", "latency_stop")


def node(instance_id: str, node_id: str, parameters: dict[str, Any] | None = None,
         children: list[dict[str, Any]] | None = None) -> dict[str, Any]:
    return {"children": children or [], "instance_id": instance_id, "node_id": node_id,
            "parameters": parameters or {}}


def wait(instance_id: str, value: bool) -> dict[str, Any]:
    return node(instance_id, "io.wait_for_input",
                {"expected_value": value, "signal": dict(EDGE), "timeout_s": 3600.0})


def gripper(instance_id: str, position_m: float) -> dict[str, Any]:
    return node(instance_id, "gripper.command_position", {
        "command_duration_s": 0.8,
        "max_effort": {"kind": "linear_newton", "value_n": 10.0},
        "position": {"kind": "linear_m", "value_m": position_m},
        "target": dict(GRIPPER)})


def joint_move(instance_id: str, joint1_rad: float, velocity_scale: float) -> dict[str, Any]:
    positions = [joint1_rad, -0.785, 0.785, 0.0, 1.57, 0.0]
    return node(instance_id, "motion.move_to_joint_target", {
        "base_frame": {"component_id": "lite6_robot", "frame_id": "base"},
        "execution_timeout_s": 60.0,
        "goal": [{"joint_name": f"joint{i + 1}", "position_rad": p} for i, p in enumerate(positions)],
        "planning_timeout_s": 10.0,
        "target": dict(ARM),
        "tcp_endpoint": {"kind": "current"},
        "velocity_scale": velocity_scale})


def set_value(instance_id: str, key: str, value: bool) -> dict[str, Any]:
    return node(instance_id, "logic.set_value", {"key": key, "value": value})


def repeat(instance_id: str, child: dict[str, Any]) -> dict[str, Any]:
    return node(instance_id, "repeat", {"num_cycles": -1}, [child])


def sequence(instance_id: str, children: list[dict[str, Any]]) -> dict[str, Any]:
    return node(instance_id, "sequence", {}, children)


def parallel(instance_id: str, children: list[dict[str, Any]]) -> dict[str, Any]:
    return node(instance_id, "parallel", {"success_policy": "all"}, children)


def forests() -> dict[str, list[dict[str, Any]]]:
    edge = repeat("edge_loop", sequence("edge_cycle", [
        wait("edge_wait_on", True), gripper("edge_close", 0.0),
        wait("edge_wait_off", False), gripper("edge_open", 0.0081)]))
    background = [
        repeat(f"bg{k}_loop", sequence(f"bg{k}_cycle", [
            node(f"bg{k}_timer", "timer", {"duration_s": 0.01 * k}),
            *[set_value(f"bg{k}_write{i}", f"lat.bg{k}", i % 2 == 0) for i in range(4)]]))
        for k in range(1, BACKGROUND_LOOPS + 1)]
    motion = parallel("motion_root", [
        repeat("motion_loop", sequence("motion_cycle", [
            wait("motion_wait_on", True), joint_move("motion_to_b", 0.4, 0.5),
            wait("motion_wait_off", False), joint_move("motion_to_a", 0.0, 0.5)])),
        *background])
    chain = repeat("chain_loop", sequence("chain_cycle", [
        parallel("chain_parallel", [
            sequence("chain_branch", [wait("chain_wait_on", True),
                                      *[set_value(f"chain_write{i}", "lat.chain", i % 2 == 0)
                                        for i in range(CHAIN_LENGTH)]]),
            sequence("react_branch", [wait("react_wait_on", True), gripper("react_close", 0.0)])]),
        wait("chain_wait_off", False), gripper("chain_open", 0.0081)]))
    stop = repeat("stop_loop", sequence("stop_cycle", [
        joint_move("stop_far", 1.2, 0.1), joint_move("stop_back", -0.2, 0.1)]))
    return {"latency_edge": [edge], "latency_motion": [motion], "latency_chain": [chain],
            "latency_stop": [stop]}


def blackboard() -> dict[str, Any]:
    keys = [f"lat.bg{k}" for k in range(1, BACKGROUND_LOOPS + 1)] + ["lat.chain"]
    return {"keys": [{"access": "read_write", "initial": False, "key": key, "persistence": "run",
                      "type": "bool"} for key in keys],
            "namespaces": [{"namespace_id": "lat", "owner": "program"}]}


def _canonical_module(tree: Path):
    path = tree / "manyforge_behavior" / "manyforge_behavior" / "canonical_artifact.py"
    spec = importlib.util.spec_from_file_location("mf_latency_canonical_artifact", path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load {path}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def _json_bytes(value: Any) -> bytes:
    # The byte form a Save writes (scenario_artifacts._json_bytes, both releases).
    return (json.dumps(value, indent=2, ensure_ascii=False, sort_keys=True) + "\n").encode()


def generate(tree: Path) -> list[Path]:
    canonical = _canonical_module(tree)
    base = tree / "examples" / f"{BASE}.scenario"
    deployment_raw = (base / "deployment.yaml").read_bytes()
    deployment = json.loads(deployment_raw)
    base_program = json.loads((base / "program.yaml").read_bytes())
    manifest = json.loads((base / "scenario.yaml").read_bytes())
    written = []
    for name, forest in forests().items():
        program = copy.deepcopy(base_program)
        program["forest"] = forest
        program["blackboard"] = blackboard()
        for key in ("name", "program_id"):  # 0.3.1's Program carries both
            if key in program:
                program[key] = name
        if "description" in program:
            program["description"] = f"Latency suite Program {name} (tests/latency)."
        program_raw = _json_bytes(program)
        document = copy.deepcopy(manifest)
        document.update(scenario_id=name, name=name,
                        description=f"Latency suite Scenario {name}, generated from {BASE} "
                                    "(tests/latency/latency_scenarios.py).")
        document["members"] = {"deployment.yaml": canonical.raw_sha256_digest(deployment_raw),
                               "program.yaml": canonical.raw_sha256_digest(program_raw)}
        document["saved_status"] = {
            **manifest["saved_status"], "last_known_status": "unknown",
            "checked_content_digest": canonical.raw_sha256_digest(canonical.canonical_json_bytes(
                {"program_draft": program, "deployment_draft": deployment}))}
        folder = tree / "examples" / f"{name}.scenario"
        folder.mkdir(exist_ok=True)
        (folder / "deployment.yaml").write_bytes(deployment_raw)
        (folder / "program.yaml").write_bytes(program_raw)
        (folder / "scenario.yaml").write_bytes(_json_bytes(document))
        written.append(folder)
    return written


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    for folder in generate(Path(sys.argv[1]).resolve()):
        print(folder)
