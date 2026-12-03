"""Give a Scenario whose Program uses the simulation nodes its simulator
component (OD-427).

The conversion of the Load dialog's Upgrade and load
(:mod:`.scenario_upgrade`), after the OD-411 conversion. The `simulation.*`
nodes reach the simulator through the Scenario's simulator component; a
Scenario saved before had none (the Program runner's site file configured
the simulator). When the Program has a `simulation.*` node and the
Deployment no simulator component, the Isaac Sim component is added:

    {component_id: isaac_sim, component_profile_id: nvidia.isaac_sim,
     lane: isaac, configuration: {runtime_kind: simulator,
     runtime_configuration: {}}, target_settings: {}}

(``isaac_sim_2`` and so on when the id is taken). Nothing else changes; the
nodes keep their results. A Scenario that needs no simulator, or has one, is
left alone.

A Scenario folder is rewritten the way Save writes it (member digests and the
checked-content digest recomputed by the Composer's own functions).
"""

from __future__ import annotations

from copy import deepcopy
from pathlib import Path
from typing import Any

from manyforge_behavior.canonical_artifact import load_strict_json_yaml_bytes

from . import scenario_artifacts as sa

SIMULATOR_RUNTIME_KIND = "simulator"
SIMULATOR_COMPONENT: dict[str, Any] = {
    "component_id": "isaac_sim",
    "component_profile_id": "nvidia.isaac_sim",
    "configuration": {"runtime_configuration": {}, "runtime_kind": SIMULATOR_RUNTIME_KIND},
    "lane": "isaac",
    "target_settings": {},
}


def _uses_simulation_nodes(value: Any) -> bool:
    """Whether a Program document (strict or a Composer authoring forest)
    holds a `simulation.*` node."""

    if isinstance(value, dict):
        node_id = value.get("node_id")
        if isinstance(node_id, str) and node_id.startswith("simulation."):
            return True
        return any(_uses_simulation_nodes(member) for member in value.values())
    if isinstance(value, list):
        return any(_uses_simulation_nodes(item) for item in value)
    return False


def convert_deployment(program: Any, deployment: Any) -> list[str]:
    """Add the simulator component to one Deployment document in place when
    the Program needs it. Returns what was done; ``[]`` when nothing applies."""

    if not isinstance(deployment, dict) or not _uses_simulation_nodes(program):
        return []
    components = deployment.get("components")
    if not isinstance(components, list):
        return []
    if any(
        isinstance(row, dict)
        and isinstance(row.get("configuration"), dict)
        and row["configuration"].get("runtime_kind") == SIMULATOR_RUNTIME_KIND
        for row in components
    ):
        return []
    taken = {row.get("component_id") for row in components if isinstance(row, dict)}
    component = deepcopy(SIMULATOR_COMPONENT)
    suffix = 2
    while component["component_id"] in taken:
        component["component_id"] = f"isaac_sim_{suffix}"
        suffix += 1
    components.append(component)
    components.sort(key=lambda row: str(row.get("component_id", "")).encode("utf-8")
                    if isinstance(row, dict) else b"")
    return [
        f"components: simulator component {component['component_id']} "
        f"({component['component_profile_id']}, lane {component['lane']}) added for "
        "the Program's simulation nodes"
    ]


def convert_scenario_files(
    project: Path, files: dict[str, bytes]
) -> tuple[list[str], dict[str, bytes]]:
    """Convert the files of one Scenario folder, given by name (``project``
    only names them in messages). Returns what was done and the new content of
    every file Save writes, or ``([], {})`` when nothing applies. Writes
    nothing."""

    manifest = load_strict_json_yaml_bytes(
        files[sa.SCENARIO_MANIFEST], source=str(project / sa.SCENARIO_MANIFEST)
    )
    values = {
        member: sa._load_project_member(
            files[filename], source=str(project / filename), nullable=True
        )
        for member, filename in sa.SCENARIO_PROJECT_MEMBERS.items()
    }
    changes = [
        f"deployment.yaml: {change}"
        for change in convert_deployment(values["program_draft"], values["deployment_draft"])
    ]
    if not changes:
        return [], {}
    document = {
        "api_version": sa.SCENARIO_API_VERSION,
        "scenario_id": manifest["scenario_id"],
        "name": manifest["name"],
        "description": manifest["description"],
        **values,
        "saved_status": {
            **manifest["saved_status"],
            "checked_content_digest": sa.scenario_content_digest(
                values["program_draft"], values["deployment_draft"]
            ),
        },
    }
    # The same encoding, member digests and manifest as Save.
    member_bytes, manifest_raw = sa._project_payload(
        document, source_snapshot=manifest["source_snapshot"]
    )
    return changes, {**member_bytes, sa.SCENARIO_MANIFEST: manifest_raw}


__all__ = [
    "SIMULATOR_COMPONENT",
    "convert_deployment",
    "convert_scenario_files",
]
