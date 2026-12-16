"""Move a v3 Deployment's machine settings into the v4 lane blocks."""

from __future__ import annotations

from copy import deepcopy
from typing import Any

from .component_catalog import profile_lanes
from .deployment_intent import DEPLOYMENT_INTENT_API_VERSION, DeploymentIntentError
from .scenario_convert_od46 import DEPLOYMENT_V3


def convert_deployment(deployment: Any) -> list[str]:
    """Convert one v3 Deployment in place, returning the changes made."""

    if not isinstance(deployment, dict) or deployment.get("api_version") != DEPLOYMENT_V3:
        return []
    components = deployment.get("components")
    if not isinstance(components, list) or any(not isinstance(row, dict) for row in components):
        raise DeploymentIntentError("deployment.yaml: components must be a list of objects")
    if any("lanes" in row for row in components):
        raise DeploymentIntentError("deployment.yaml: a v3 component already has lanes")

    model_lanes = profile_lanes()
    selections = {row["component_id"]: row.get("lane") for row in components}
    owner_lanes = {
        row["owner"]: model_lanes.get(row["component_profile_id"], ())
        for row in components if row.get("role") == "arm"
    }

    changes = ["deployment.yaml: Deployment intent v3 to v4"]
    for row in components:
        configuration = row.get("configuration")
        configuration = configuration if isinstance(configuration, dict) else {}
        runtime_kind = configuration.get("runtime_kind")
        model = row.get("component_profile_id")
        owner = row.get("owner")
        selected = selections.get(owner) if owner is not None else row.get("lane")
        offered = owner_lanes.get(owner, ()) if "mock_inputs" in row else (
            model_lanes.get(model, ())
        )
        simulated = ("mock", "isaac") if "isaac" in offered or selected == "isaac" else ("mock",)
        blocks: dict[str, dict[str, Any]] = {}
        if "mock_inputs" in row:
            inputs = row.pop("mock_inputs")
            for lane in simulated:
                blocks.setdefault(lane, {})["mock_inputs"] = deepcopy(inputs)
        if runtime_kind == "ros2_control":
            settings = configuration.get("runtime_configuration")
        elif "owner" not in row and "model_source" not in row and runtime_kind is None:
            settings = configuration
        else:
            settings = None
        if isinstance(settings, dict):
            if "initial_joint_positions_rad" in settings:
                positions = settings.pop("initial_joint_positions_rad")
                for lane in simulated:
                    blocks.setdefault(lane, {})["initial_joint_positions_rad"] = deepcopy(positions)
            for key in ("device_address_ref", "stop_lead_in_anchor", "controller_tcp_offset_sync"):
                if key in settings:
                    blocks.setdefault("real", {})[key] = settings.pop(key)
        if blocks:
            row["lanes"] = blocks
            changes.append(f"deployment.yaml: {row['component_id']} moved settings into lane blocks")
    deployment["api_version"] = DEPLOYMENT_INTENT_API_VERSION
    return changes
