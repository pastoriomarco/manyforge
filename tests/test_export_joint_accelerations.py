"""The exporter reproduces the checked-in joint acceleration limits from its recorded data."""
from __future__ import annotations

import importlib.util
import json
import xml.etree.ElementTree as ET
from pathlib import Path

import pytest

ROOT = Path(__file__).parents[1]
MODELS = ROOT / "manyforge_example_models/models"
spec = importlib.util.spec_from_file_location(
    "export_supported_robot_model", ROOT / "scripts/models/export_supported_robot_model.py")
assert spec and spec.loader
exporter = importlib.util.module_from_spec(spec)
spec.loader.exec_module(exporter)
RECORDED = json.loads((ROOT / "scripts/models/joint_acceleration_limits.json").read_text())


def _limits(root: ET.Element) -> dict[str, dict[str, str]]:
    return {joint.get("name"): dict(joint.find("limit").attrib) for joint in root.findall("joint") if joint.find("limit") is not None}


@pytest.mark.parametrize("bundle", sorted(RECORDED))
def test_the_exporter_step_reproduces_the_checked_in_urdf(bundle: str) -> None:
    checked_in = ET.parse(MODELS / bundle / f"{bundle}.urdf").getroot()
    stripped = ET.fromstring(ET.tostring(checked_in))
    stripped.attrib.pop("version")
    for limit in stripped.iter("limit"):
        limit.attrib.pop("acceleration", None)
    exporter.apply_joint_accelerations(stripped, bundle)
    assert ET.tostring(stripped) == ET.tostring(checked_in)
    assert {n for n, a in _limits(checked_in).items() if "acceleration" in a} == set(
        RECORDED[bundle]["joints"])


@pytest.mark.parametrize(("bare", "bundle"), (("ur5e", "ur5e_robotiq_2f_85"), ("uf850", "uf850_xarm_gripper")))
def test_the_bare_arm_carries_the_recorded_values(bare: str, bundle: str) -> None:
    limits = _limits(ET.parse(MODELS / bare / f"{bare}.urdf").getroot())
    for name, value in RECORDED[bundle]["joints"].items():
        assert float(limits[name]["acceleration"]) == value
