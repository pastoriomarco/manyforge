#!/usr/bin/env python3
"""History queue load gate Scenarios (ENGINE-REBUILD-REVIEW §8.5, OD-494 (14)).

Each Scenario keeps ``examples/mock_lite6_io_nodes.scenario``'s Deployment
byte for byte (Mock Lite 6 arm and gripper, the Mock I/O device
``station_io``) and replaces only the Program's forest and blackboard,
keeping every other Program member (api_version, catalog, profile, scene),
as tests/latency/latency_scenarios.py does. Nodes and parameters are the
example's own (io.set_output on ``station_io.clamp``; io.get_input with a
Mock start value and io.wait_for_input on ``station_io.part_present``).

  history_io_write_loop  repeat (no limit): Set output clamp true -> Set
                         output clamp false. No timer: every write is one
                         Kernel command and its History records, back to
                         back.
  history_wait_loop      Get input part_present with the Mock start value
                         true (the value stays: the Mock input keeps its
                         published value), then repeat (no limit): Wait for
                         input part_present true (timeout 5 s). Every wait
                         is satisfied at once.

Neither Program names an execution group or moves the arm.

The member digests and the checked content digest are computed with the
tree's own canonical_artifact.py (loaded by file; it needs rfc8785 and
PyYAML, so run this in a container of the image under test), as a Save
writes them; they are advisory at Load.

Usage (writes <tree>/scripts/soak/history_load/history_*.scenario, replacing
them; the folders are generated, not committed):

  python3 scripts/soak/history_load/build_scenarios.py [<tree>]
"""

from __future__ import annotations

import copy
import importlib.util
import json
import shutil
import sys
from pathlib import Path
from typing import Any

BASE = "mock_lite6_io_nodes"
CLAMP = {"component_id": "station_io", "signal_name": "clamp"}
PART = {"component_id": "station_io", "signal_name": "part_present"}
WAIT_TIMEOUT_S = 5.0
SCENARIOS = ("history_io_write_loop", "history_wait_loop")
HERE_IN_TREE = Path("scripts/soak/history_load")


def node(instance_id: str, node_id: str, parameters: dict[str, Any] | None = None,
         children: list[dict[str, Any]] | None = None) -> dict[str, Any]:
    return {"children": children or [], "instance_id": instance_id, "node_id": node_id,
            "parameters": parameters or {}}


def set_output(instance_id: str, value: bool) -> dict[str, Any]:
    return node(instance_id, "io.set_output", {"signal": dict(CLAMP), "value": value})


def forests() -> dict[str, list[dict[str, Any]]]:
    write = node("io_write_loop", "repeat", {"num_cycles": -1}, [
        node("io_write_cycle", "sequence", {}, [set_output("clamp_on", True), set_output("clamp_off", False)])])
    wait = node("wait_root", "sequence", {}, [
        node("part_true", "io.get_input", {
            "mock_simulation": [{"signal": dict(PART), "start_value": True}],
            "output_key": "hist.part_initial", "signal": dict(PART)}),
        node("wait_loop", "repeat", {"num_cycles": -1}, [
            node("wait_part", "io.wait_for_input", {
                "expected_value": True, "signal": dict(PART), "timeout_s": WAIT_TIMEOUT_S})])])
    return {"history_io_write_loop": [write], "history_wait_loop": [wait]}


def blackboard() -> dict[str, Any]:
    return {"keys": [{"access": "read_write", "key": "hist.part_initial", "persistence": "run", "type": "bool"}],
            "namespaces": [{"namespace_id": "hist", "owner": "program"}]}


def load_canonical(tree: Path) -> Any:
    path = tree / "manyforge_behavior" / "manyforge_behavior" / "canonical_artifact.py"
    spec = importlib.util.spec_from_file_location("mf_history_canonical_artifact", path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load {path}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def _json_bytes(value: Any) -> bytes:
    # The byte form a Save writes (scenario_artifacts._json_bytes).
    return (json.dumps(value, indent=2, ensure_ascii=False, sort_keys=True) + "\n").encode()


def _relocated(value: Any, tree: Path) -> Any:
    if isinstance(value, dict):
        return {key: (_relocate_path(item, tree) if key == "project_path" else _relocated(item, tree))
                for key, item in value.items()}
    if isinstance(value, list):
        return [_relocated(item, tree) for item in value]
    return value


def _relocate_path(path: str, tree: Path) -> str:
    absolute = (tree / "examples" / "x.scenario" / path).resolve()
    depth = len(HERE_IN_TREE.parts) + 1
    return "/".join([".."] * depth + [str(absolute.relative_to(tree.resolve()))])


def generate(tree: Path, canonical: Any = None) -> list[Path]:
    canonical = canonical or load_canonical(tree)
    base = tree / "examples" / f"{BASE}.scenario"
    # Model paths are relative to the Scenario folder: rebase them from
    # examples/<name>.scenario to this folder (as stop_matrix/build_scenario.py).
    deployment = _relocated(json.loads((base / "deployment.yaml").read_bytes()), tree)
    deployment_raw = _json_bytes(deployment)
    base_program = json.loads((base / "program.yaml").read_bytes())
    manifest = json.loads((base / "scenario.yaml").read_bytes())
    version = (tree / "VERSION").read_text().strip()
    written = []
    for name, forest in forests().items():
        program = copy.deepcopy(base_program)
        program["forest"] = forest
        program["blackboard"] = blackboard()
        program_raw = _json_bytes(program)
        document = copy.deepcopy(manifest)
        document.update(scenario_id=name, name=name,
                        description=f"History queue load gate Scenario {name}, generated from {BASE} "
                                    "(scripts/soak/history_load/build_scenarios.py).")
        document["members"] = {"deployment.yaml": canonical.raw_sha256_digest(deployment_raw),
                               "program.yaml": canonical.raw_sha256_digest(program_raw)}
        document["saved_status"] = {
            **manifest["saved_status"], "last_known_status": "unknown", "manyforge_version": version,
            "checked_content_digest": canonical.raw_sha256_digest(canonical.canonical_json_bytes(
                {"program_draft": program, "deployment_draft": deployment}))}
        folder = tree / HERE_IN_TREE / f"{name}.scenario"
        if folder.exists():
            shutil.rmtree(folder)
        folder.mkdir(parents=True)
        (folder / "deployment.yaml").write_bytes(deployment_raw)
        (folder / "program.yaml").write_bytes(program_raw)
        (folder / "scenario.yaml").write_bytes(_json_bytes(document))
        written.append(folder)
    return written


if __name__ == "__main__":
    if len(sys.argv) > 2 or (len(sys.argv) == 2 and sys.argv[1] in ("-h", "--help")):
        sys.exit(__doc__)
    root = Path(sys.argv[1]).resolve() if len(sys.argv) == 2 else Path(__file__).resolve().parents[3]
    for folder in generate(root):
        print(folder)
