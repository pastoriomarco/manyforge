"""Convert a Program saved in format v4 to v5 (OD-411, OD-426).

The conversion of the Load dialog's Upgrade and load
(:mod:`.scenario_upgrade`), after the OD-46 and OD-369 conversions, which
leave a Program in format v4.

Format v5 adds the node `timing`, the motion parameters `blend_zone_m`,
`triggers` and `stop_pose_key`, and the Program settings
`look_ahead_motions` and `min_background_cycle_s` (spec 420 §9.2). The
conversion writes none of them: an omitted value is the kind's default
(D29), so every node still runs with the robot stopped at the target of the
motion before it, and the converted Program behaves as before. What changes:

- `api_version`: `manyforge.program.v4` becomes `manyforge.program.v5`;
- the catalog selector: `manyforge.node_catalog.v3` content `4.0.0` becomes
  `manyforge.node_catalog.v4` with the active catalog's content version (the
  one `NodeCatalog.content_version` reports, OD-502 (69) R1);
- a motion group's `execution_policy: independent` is dropped (a group is
  `{}`, OD-426). Any other policy is refused with
  `program_execution_policy_unsupported`: the synchronized group policies
  were never supported.

A Scenario folder is rewritten the way Save writes it (member digests and the
checked-content digest recomputed by the Composer's own functions). A
Scenario already in format v5 is left alone.
"""

from __future__ import annotations

from pathlib import Path
from typing import Any

from manyforge_behavior.canonical_artifact import load_strict_json_yaml_bytes
from manyforge_behavior.catalog import EXPECTED_CONTENT_VERSION

from . import scenario_artifacts as sa

PROGRAM_V4 = "manyforge.program.v4"
PROGRAM_V5 = "manyforge.program.v5"
CATALOG_V3 = "manyforge.node_catalog.v3"
CATALOG_V4 = "manyforge.node_catalog.v4"
CONTENT_OLD = "4.0.0"
CONTENT_NEW = EXPECTED_CONTENT_VERSION
INDEPENDENT = "independent"
POLICY_UNSUPPORTED = "program_execution_policy_unsupported"


def _policy_unsupported(group_id: str, policy: Any) -> sa.ScenarioArtifactError:
    return sa.ScenarioArtifactError(
        POLICY_UNSUPPORTED,
        f"program.yaml: motion group {group_id!r} names the synchronized group policy "
        f"{policy!r}, which ManyForge never supported; remove the policy (or the group) "
        "and load the Scenario again",
        status_code=409,
        details={"group_id": group_id, "execution_policy": policy},
    )


def convert_program(program: dict[str, Any]) -> list[str]:
    """Convert one Program document (a strict Program or a Composer authoring
    forest) from v4 to v5 in place. Returns what was done; ``[]`` when it is
    already v5. Raises :class:`ValueError` for a format it does not convert
    and ``program_execution_policy_unsupported`` for a synchronized policy."""

    version = program.get("api_version")
    if version == PROGRAM_V5:
        return []
    if version != PROGRAM_V4:
        raise ValueError(f"program.yaml: api_version {version!r} is not {PROGRAM_V4}")
    changes = [f"api_version {PROGRAM_V4} -> {PROGRAM_V5}"]
    catalog = program.get("catalog")
    if (
        not isinstance(catalog, dict)
        or catalog.get("api_version") != CATALOG_V3
        or catalog.get("content_version") != CONTENT_OLD
    ):
        raise ValueError(
            f"program.yaml: catalog {catalog!r} is not {CATALOG_V3} content {CONTENT_OLD}"
        )
    program["api_version"] = PROGRAM_V5
    catalog["api_version"] = CATALOG_V4
    catalog["content_version"] = CONTENT_NEW
    changes.append(f"catalog {CATALOG_V3} {CONTENT_OLD} -> {CATALOG_V4} {CONTENT_NEW}")
    groups = program.get("execution_groups")
    if isinstance(groups, dict):
        for group_id, definition in groups.items():
            if not isinstance(definition, dict) or "execution_policy" not in definition:
                continue
            policy = definition["execution_policy"]
            if policy != INDEPENDENT or set(definition) != {"execution_policy"}:
                raise _policy_unsupported(str(group_id), policy)
            groups[group_id] = {}
            changes.append(f"execution_groups.{group_id}: execution_policy {INDEPENDENT} removed")
    return changes


def convert_scenario_files(
    project: Path, files: dict[str, bytes]
) -> tuple[list[str], dict[str, bytes]]:
    """Convert the files of one Scenario folder, given by name (``project``
    only names them in messages). Returns what was done and the new content of
    every file Save writes, or ``([], {})`` when the Program is current or the
    Scenario has none. Writes nothing."""

    manifest = load_strict_json_yaml_bytes(
        files[sa.SCENARIO_MANIFEST], source=str(project / sa.SCENARIO_MANIFEST)
    )
    values = {
        member: sa._load_project_member(
            files[filename], source=str(project / filename), nullable=True
        )
        for member, filename in sa.SCENARIO_PROJECT_MEMBERS.items()
    }
    program = values["program_draft"]
    if not isinstance(program, dict):
        return [], {}
    changes = [f"program.yaml: {change}" for change in convert_program(program)]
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
    "POLICY_UNSUPPORTED",
    "convert_program",
    "convert_scenario_files",
]
