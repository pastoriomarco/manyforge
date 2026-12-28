"""Per-instance jaw meshes for packaged grippers with named slots.

The card owns the linkage and names the replaceable links. Only the captured
URDF/SRDF change. No authored file is rewritten and no TCP is repositioned.
"""

from __future__ import annotations

from dataclasses import dataclass
import json
from pathlib import Path
from typing import Any, Mapping
import xml.etree.ElementTree as ET

import yaml

from . import parametric_tool as tool


_ROOT = Path(__file__).resolve().parents[2]
_REGISTRY = "manyforge_deployment/resources/maintained/maintained_deployment_sources.v1.json"
_FIELD = "model_source.jaw_geometry"


@dataclass(frozen=True)
class JawProfile:
    slots: dict[str, dict[str, str]]
    package_prefix: str
    group: str


def jaw_profile(profile_id: str) -> JawProfile | None:
    """Resolve the opt-in from the maintained card, never from project paths."""

    source = _REGISTRY
    try:
        families = json.loads((_ROOT / source).read_bytes())["model_families"]
        for family in families:
            if "component_descriptor" not in family:
                continue
            source = family["component_descriptor"]
            card = yaml.safe_load((_ROOT / source).read_bytes())
            if card["id"] != profile_id:
                continue
            slots = card.get("gripper", {}).get("jaw_slots")
            if not slots:
                return None
            group = card["roles"]["groups"]["gripper"]
            source = _REGISTRY
            return JawProfile(slots, family["source"]["accepted_package_uri_prefix"], group)
    except (OSError, ValueError, yaml.YAMLError, KeyError, TypeError) as error:
        raise tool.ParametricToolError(
            "parametric_tool_invalid", f"Could not load {source}: {error}"
        ) from error
    return None


def validate_jaw_geometry(
    value: Any, slots: Mapping[str, Mapping[str, str]],
) -> dict[str, dict[str, tool.Part | None]]:
    """Read the mesh-only subset of the generated tool's part syntax."""

    selected = tool.require_mapping(value, _FIELD, (), tuple(slots))
    if not selected:
        raise tool.bad_field(_FIELD, "select at least one jaw slot")
    result: dict[str, dict[str, tool.Part | None]] = {}
    for slot in sorted(selected):
        where = f"{_FIELD}.{slot}"
        row = tool.require_mapping(selected[slot], where, (), ("finger", "pad"))
        if not row:
            raise tool.bad_field(where, "select a finger or a pad")
        result[slot] = {}
        for kind in sorted(row):
            at = f"{where}.{kind}"
            if kind == "pad" and isinstance(row[kind], dict) and row[kind].get("removed") is True:
                tool.require_mapping(row[kind], at, ("removed",))
                result[slot][kind] = None
                continue
            fields = tool.require_mapping(
                row[kind], at, ("visual", "collision"), ("pose",) if kind == "pad" else (),
            )
            for name in ("visual", "collision"):
                tool.require_mapping(fields[name], f"{at}.{name}", ("mesh",))
            if "pose" in fields:
                pose = tool.require_mapping(
                    fields["pose"], f"{at}.pose", (), ("position_m", "orientation"),
                )
                if "orientation" in pose:
                    tool.require_mapping(pose["orientation"], f"{at}.pose.orientation", ("rpy_deg",))
            result[slot][kind] = tool.parse_part({"name": kind, **fields}, at, collision_required=True)
    return result


def _pad_pairs(srdf: ET.Element, pads: Mapping[str, str]) -> None:
    """A fixed pad inherits its own jaw's disabled pairs, including pad to
    pad when the corresponding jaws have a disabled pair."""

    def exclude(first: str, second: str, reason: str) -> None:
        ET.SubElement(srdf, "disable_collisions", link1=first, link2=second, reason=reason)

    for pair in srdf.findall("disable_collisions"):
        first, second = pair.get("link1", ""), pair.get("link2", "")
        reason = pair.get("reason", "Default")
        if first in pads:
            exclude(pads[first], second, reason)
        if second in pads:
            exclude(first, pads[second], reason)
        if first in pads and second in pads:
            exclude(pads[first], pads[second], reason)
    for jaw, pad in pads.items():
        exclude(jaw, pad, "Adjacent")


def materialize(
    urdf: bytes, srdf: bytes, profile: JawProfile,
    selected: Mapping[str, Mapping[str, tool.Part | None]], mesh_files: Mapping[str, str],
) -> tuple[bytes, bytes]:
    """Apply validated parts to the bounded, already scanned source XML."""

    robot, semantic = ET.fromstring(urdf), ET.fromstring(srdf)
    group = semantic.find(f"./group[@name='{profile.group}']")
    if group is None:
        raise tool.bad_field(_FIELD, f"missing gripper group {profile.group!r} in the SRDF")
    pads: dict[str, str] = {}
    for slot, parts in selected.items():
        names = profile.slots[slot]
        jaw = names["finger"]
        link = robot.find(f"./link[@name='{jaw}']")
        if link is None:
            raise tool.bad_field(_FIELD, f"missing finger link {jaw!r} in the URDF")
        for kind, part in parts.items():
            name = names[kind]
            existing = robot.find(f"./link[@name='{name}']")
            joint = f"{name}_joint"
            mount = robot.find(f"./joint[@name='{joint}']")
            if part is None:
                if existing is None or mount is None or mount.get("type") != "fixed" or (
                    mount.find(f"parent[@link='{jaw}']") is None
                    or mount.find(f"child[@link='{name}']") is None
                ):
                    raise tool.bad_field(_FIELD, f"missing fixed stock pad {name!r}")
                robot.remove(mount)
                robot.remove(existing)
                for entry in group.findall(f"link[@name='{name}']"):
                    group.remove(entry)
                for pair in semantic.findall("disable_collisions"):
                    if name in (pair.get("link1"), pair.get("link2")):
                        semantic.remove(pair)
                continue
            geometry = ET.fromstring("\n".join(
                tool.link_xml(name, [(part, tool.Pose())], [], mesh_files)
            ))
            if existing is not None:
                if kind == "pad":
                    if (mount is None or mount.get("type") != "fixed"
                            or mount.find(f"parent[@link='{jaw}']") is None
                            or mount.find(f"child[@link='{name}']") is None):
                        raise tool.bad_field(_FIELD, f"invalid pad mount {joint!r}")
                    robot.remove(mount)
                    robot.append(ET.fromstring("\n".join(tool.fixed_joint_xml(joint, jaw, name, part.pose))))
                material = existing.find("visual/material")
                if material is not None:
                    geometry.find("visual").append(material)
                for child in list(existing):
                    if child.tag in ("visual", "collision"):
                        existing.remove(child)
                existing.extend(geometry)
                continue
            if mount is not None:
                raise tool.bad_field(_FIELD, f"pad {name!r} conflicts with the URDF")
            robot.append(geometry)
            robot.append(ET.fromstring("\n".join(tool.fixed_joint_xml(joint, jaw, name, part.pose))))
            ET.SubElement(group, "link", name=name)
            pads[jaw] = name
    _pad_pairs(semantic, pads)
    return ET.tostring(robot, encoding="utf-8"), ET.tostring(semantic, encoding="utf-8")
