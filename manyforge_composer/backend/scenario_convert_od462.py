"""Give a 0.3.x Scenario's robots their robot controllers (OD-462).

The conversion of the Load dialog's Upgrade and load
(:mod:`.scenario_upgrade`), before the OD-46 conversion: it reads a
Deployment intent v2 (0.3.x) only, which that conversion then turns into v3.
A Deployment in any other format is left alone.

What changes in a v2 Deployment:

- the machine models are the robot controller models now:
  ``ufactory.lite6_machine`` becomes ``ufactory.lite6_controller`` and
  ``ufactory.uf850_machine`` becomes ``ufactory.uf850_controller``; the rows
  are otherwise unchanged;
- a UR arm (``universal_robots.ur10e`` or ``universal_robots.ur5e``) without
  an owner becomes the arm member of a new robot controller owner, with its
  control-box and tool I/O members, as a Lite 6 is written:

      {component_id: <owner>, component_profile_id: universal_robots.ur10e_controller,
       configuration: {}, lane: <the arm's lane>}
      {component_id: <arm>, ..., owner: <owner>, role: arm}          (its lane removed)
      {active: false, component_id: <arm>_controller_io,
       component_profile_id: universal_robots.ur10e_controller_io,
       owner: <owner>, role: controller_io}
      {active: false, component_id: <arm>_tool_io,
       component_profile_id: universal_robots.ur10e_tool_io, owner: <owner>, role: tool_io}

  The arm keeps its component id, so the Program's references hold. The owner
  is the arm's id without its ``_robot`` suffix (``<arm>_controller`` when it
  has none); ``_2`` and so on are appended to any id already taken. The I/O
  members are inactive: the 0.3.x Scenario had no I/O of the robot, so it
  behaves as before. The owner takes the arm's lane; every member runs on it.

The rows keep the file's key order and the components the file's order, with
the new rows after their arm (sorted by id when the file was). The member
digests in ``scenario.yaml`` are renewed by the OD-46 conversion, which
always rewrites a v2 Deployment.
"""

from __future__ import annotations

from pathlib import Path
from typing import Any

from . import scenario_convert_od46 as od46

RENAMED_PROFILES = {
    "ufactory.lite6_machine": "ufactory.lite6_controller",
    "ufactory.uf850_machine": "ufactory.uf850_controller",
}
# A UR arm model -> its robot controller model; its I/O members' models are
# `<arm model>_<role>`.
UR_CONTROLLERS = {
    "universal_robots.ur10e": "universal_robots.ur10e_controller",
    "universal_robots.ur5e": "universal_robots.ur5e_controller",
}
_IO_ROLES = ("controller_io", "tool_io")


def _free(candidate: str, taken: set[str]) -> str:
    component_id = candidate
    suffix = 2
    while component_id in taken:
        component_id = f"{candidate}_{suffix}"
        suffix += 1
    taken.add(component_id)
    return component_id


def convert_deployment(document: od46._Document) -> list[str]:
    """Convert one v2 Deployment document in place. Returns what was done;
    ``[]`` when nothing applies."""

    value = document.value
    if value.get("api_version") != od46.DEPLOYMENT_V2:
        return []
    components = value.get("components")
    if not isinstance(components, list):
        return []
    notes: list[str] = []
    rows = [row for row in components if isinstance(row, dict)]
    for row in rows:
        profile = row.get("component_profile_id")
        if profile in RENAMED_PROFILES:
            row["component_profile_id"] = RENAMED_PROFILES[profile]
            notes.append(f"{row.get('component_id')}: component_profile_id {profile} "
                         f"is now {RENAMED_PROFILES[profile]}")
    ids = [str(row.get("component_id")) for row in rows]
    taken = set(ids)
    was_sorted = ids == sorted(ids)
    converted: list[Any] = []
    for row in components:
        converted.append(row)
        if (not isinstance(row, dict) or "owner" in row
                or row.get("component_profile_id") not in UR_CONTROLLERS):
            continue
        arm = str(row["component_id"])
        if "lane" not in row:
            raise ValueError(f"{document.path}: {arm} has no lane")
        arm_model = row["component_profile_id"]
        controller = UR_CONTROLLERS[arm_model]
        owner = _free(arm.removesuffix("_robot") if arm.endswith("_robot")
                      else f"{arm}_controller", taken)
        lane, position = od46._pop(row, "lane")
        od46._insert(row, "owner", owner, position)
        od46._insert(row, "role", "arm", None if position is None else position + 1)
        converted.append(od46._styled({
            "component_id": owner,
            "component_profile_id": controller,
            "configuration": {},
            "lane": lane,
        }, document.sorted_keys))
        members = []
        for role in _IO_ROLES:
            member = _free(f"{arm}_{role}", taken)
            members.append(member)
            converted.append(od46._styled({
                "active": False,
                "component_id": member,
                "component_profile_id": f"{arm_model}_{role}",
                "owner": owner,
                "role": role,
            }, document.sorted_keys))
        notes.append(f"{arm}: arm of the new robot controller {owner} ({controller}, lane "
                     f"{lane}), with the inactive I/O members {', '.join(members)}")
    if was_sorted:
        converted.sort(key=lambda row: str(row.get("component_id", "")).encode("utf-8")
                       if isinstance(row, dict) else b"")
    value["components"] = converted
    return notes


def convert_scenario_files(
    project: Path, files: dict[str, bytes]
) -> tuple[list[str], dict[str, bytes]]:
    """Convert the Deployment of one Scenario folder, given by name
    (``project`` only names it in messages). Returns what was done and the new
    content of ``deployment.yaml``, or ``([], {})`` when nothing applies.
    Writes nothing."""

    raw = files.get("deployment.yaml")
    if raw is None or raw.strip() in (b"null", b"~", b""):
        return [], {}
    document = od46._Document(project / "deployment.yaml", raw)
    changes = [f"deployment.yaml: {change}" for change in convert_deployment(document)]
    if not document.changed():
        return [], {}
    return changes, {"deployment.yaml": document.output()[0]}


__all__ = [
    "RENAMED_PROFILES",
    "UR_CONTROLLERS",
    "convert_deployment",
    "convert_scenario_files",
]
