"""A packaged tool keeps its kinematics when an instance selects meshes."""

from __future__ import annotations

from copy import deepcopy
import math
from pathlib import Path
import xml.etree.ElementTree as ET

import pytest

from manyforge_behavior import jaw_geometry
from manyforge_behavior.jaw_geometry import jaw_profile, validate_jaw_geometry
from manyforge_behavior.model_source_capture import (
    MAX_XML_BYTES,
    ModelSourceCaptureError,
    capture_deployment_model_sources,
    decode_model_source_artifact,
)
from manyforge_behavior.model_source_preparation import prepare_captured_model_source
from manyforge_behavior.parametric_tool import ParametricToolError, captured_mesh_uri
from manyforge_behavior.project_paths import ProjectPathRule


_PACKAGE = Path(__file__).resolve().parents[2] / "manyforge_example_models"
_MODEL = _PACKAGE / "models/pincopen"
_PREFIX = "package://manyforge_example_models/models/pincopen/"
_MESH = {"mesh": {"path": "part.stl"}}
_PART = {"visual": _MESH, "collision": _MESH}


def _component(name: str) -> dict:
    return {
        "component_id": name,
        "component_profile_id": "pollen.pincopen",
        "model_source": {
            "urdf": {"external_path": str(_MODEL / "pincopen.urdf")},
            "srdf": {"external_path": str(_MODEL / "pincopen.srdf")},
            "package_roots": {"manyforge_example_models": {"external_path": str(_PACKAGE)}},
        },
    }


def _capture(folder: Path, *components: dict) -> list:
    return capture_deployment_model_sources(
        {"components": list(components)}, project_root=folder,
        paths=ProjectPathRule([folder, _PACKAGE]),
    )["components"]


def _xml(row: dict, key: str) -> bytes:
    return decode_model_source_artifact(
        row["entrypoints"][key], maximum_bytes=MAX_XML_BYTES, label=key
    )


def _pairs(srdf: ET.Element) -> set[frozenset]:
    return {frozenset((p.get("link1"), p.get("link2"))) for p in srdf.findall("disable_collisions")}


def test_capture_materializes_only_the_selected_instance_and_prepares_it(tmp_path: Path) -> None:
    stock, custom = _component("a"), _component("b")
    mesh = (_MODEL / "meshes/po_left_jaw_collision.stl").read_bytes()
    (tmp_path / "part.stl").write_bytes(mesh)
    pose = {"position_m": [0.02, -0.003, 0], "orientation": {"rpy_deg": [0, 0, 90]}}
    custom["model_source"]["jaw_geometry"] = {
        "left": {"finger": _PART, "pad": {**_PART, "pose": pose}},
        "right": {"pad": _PART},
    }
    original = deepcopy(custom)
    a, b = _capture(tmp_path, stock, custom)
    assert custom == original
    for key in ("urdf", "srdf"):
        assert _xml(a, key) == (_MODEL / f"pincopen.{key}").read_bytes()
    assert "generated_component" not in b
    robot, updated = (ET.fromstring(_xml(row, "urdf")) for row in (a, b))
    for element in robot:
        if element.get("name") in {"po_left_jaw", "po_left_pad", "po_right_pad",
                                    "po_left_pad_joint", "po_right_pad_joint"}:
            continue
        assert ET.tostring(element) == ET.tostring(
            updated.find(f"{element.tag}[@name='{element.get('name')}']")
        )
    uri = captured_mesh_uri("part.stl", mesh, package_prefix=_PREFIX)
    resources = [resource["logical_uri"] for resource in b["resources"]]
    assert resources.count(uri) == 1
    assert not any("po_left_jaw_" in path for path in resources)
    # Two jaw resources and two shared pad resources become one custom mesh.
    assert not any("_pad_" in path for path in resources)
    assert len(resources) == len(a["resources"]) - 3
    for name in ("po_left_jaw", "po_left_pad", "po_right_pad"):
        link = updated.find(f"link[@name='{name}']")
        assert [node.get("filename") for node in link.iter("mesh")] == [uri, uri]
    fixed = updated.find("joint[@name='po_left_pad_joint']")
    assert fixed.get("type") == "fixed"
    assert fixed.find("parent").get("link") == "po_left_jaw"
    assert fixed.find("child").get("link") == "po_left_pad"
    assert fixed.find("origin").get("xyz") == "0.02 -0.003 0"
    rpy = fixed.find("origin").get("rpy").split()
    assert [float(value) for value in rpy] == pytest.approx([0.0, 0.0, math.pi / 2])
    assert updated.find("joint[@name='po_right_pad_joint']/origin").get("xyz") == "0 0 0"
    semantic = ET.fromstring(_xml(b, "srdf"))
    assert semantic.find("group[@name='pincopen']/link[@name='po_left_pad']") is not None
    stock_pairs = _pairs(ET.fromstring(_xml(a, "srdf")))
    expected = {p for p in stock_pairs if not any(n.endswith("_pad") for n in p)}
    for side in ("left", "right"):
        jaw, pad = f"po_{side}_jaw", f"po_{side}_pad"
        expected.add(frozenset((jaw, pad)))
        for pair in stock_pairs:
            if jaw in pair and not any(n.endswith("_pad") for n in pair):
                expected.add(frozenset((pair - {jaw}) | {pad}))
    expected.add(frozenset(("po_left_pad", "po_right_pad")))
    assert stock_pairs == _pairs(semantic) == expected
    assert len(semantic.findall("disable_collisions")) == len(expected)
    # The qualified path accepts only the stock family's own prefix.
    prepare_captured_model_source(b, model_asset_id="pincopen", accepted_package_uri_prefix=_PREFIX)


def test_one_pad_preserves_both_jaws_and_identity_follows_mesh_bytes(tmp_path: Path) -> None:
    component = _component("tool")
    part = {"visual": deepcopy(_MESH), "collision": {"mesh": {"path": "hull.stl"}}}
    part["visual"]["mesh"]["scale"] = [0.001, 0.001, 0.001]
    component["model_source"]["jaw_geometry"] = {"right": {"pad": part}}
    mesh = tmp_path / "part.stl"
    mesh.write_bytes(b"first")
    (tmp_path / "hull.stl").write_bytes(b"collision")
    first, = _capture(tmp_path, component)
    moved = tmp_path / "elsewhere.stl"
    mesh.rename(moved)
    part["visual"]["mesh"]["path"] = str(moved)
    assert _capture(tmp_path, component) == [first]
    moved.write_bytes(b"other")
    second, = _capture(tmp_path, component)
    assert _xml(first, "urdf") != _xml(second, "urdf")
    assert _xml(first, "srdf") == _xml(second, "srdf")
    robot = ET.fromstring(_xml(first, "urdf"))
    assert robot.find("link[@name='po_left_pad']/visual/geometry/mesh").get("filename").endswith("po_left_pad_visual.stl")
    pad = robot.find("link[@name='po_right_pad']/visual/geometry/mesh")
    assert pad.get("scale") == "0.001 0.001 0.001"
    hull = robot.find("link[@name='po_right_pad']/collision/geometry/mesh")
    assert hull.get("filename") == captured_mesh_uri("hull.stl", b"collision", package_prefix=_PREFIX)
    assert hull.get("scale") == "1 1 1"
    assert sum("_jaw_" in row["logical_uri"] for row in first["resources"]) == 4
    moved.unlink()
    with pytest.raises(ModelSourceCaptureError) as failure:
        _capture(tmp_path, component)
    assert failure.value.code == "parametric_tool_mesh_unavailable"


def test_two_instances_keep_independent_mesh_bytes_and_joint_frames(tmp_path: Path) -> None:
    first, second = _component("first"), _component("second")
    for row in (first, second):
        name = row["component_id"]
        path = f"{name}.stl"
        (tmp_path / path).write_bytes(name.encode())
        mesh = {"mesh": {"path": path}}
        row["model_source"]["jaw_geometry"] = {
            "left": {"finger": {"visual": mesh, "collision": mesh}}
        }
    a, b = _capture(tmp_path, second, first)
    for row in (a, b):
        robot = ET.fromstring(_xml(row, "urdf"))
        name = row["component_id"]
        uri = captured_mesh_uri(f"{name}.stl", name.encode(), package_prefix=_PREFIX)
        assert robot.find("link[@name='po_left_jaw']/visual/geometry/mesh").get("filename") == uri
        assert {link.get("name") for link in robot.iter("link") if link.get("name").endswith("_pad")} == {"po_left_pad", "po_right_pad"}
        assert _pairs(ET.fromstring(_xml(row, "srdf"))) == _pairs(ET.parse(_MODEL / "pincopen.srdf").getroot())
    assert _xml(a, "urdf") != _xml(b, "urdf")
    assert _xml(a, "srdf") == _xml(b, "srdf")


@pytest.mark.parametrize("key, content, match", [
    ("urdf", "<robot/>", "missing finger link"),
    ("srdf", "<robot/>", "missing gripper group"),
    ("srdf", "<!DOCTYPE robot><robot/>", "forbidden XML"),
])
def test_incompatible_source_model_is_refused(
    tmp_path: Path, key: str, content: str, match: str,
) -> None:
    component = _component("tool")
    component["model_source"]["jaw_geometry"] = {"left": {"finger": _PART}}
    component["model_source"][key] = {"project_path": "source.xml"}
    (tmp_path / "part.stl").write_bytes(b"mesh")
    (tmp_path / "source.xml").write_text(content)
    with pytest.raises(ModelSourceCaptureError, match=match):
        _capture(tmp_path, component)


@pytest.mark.parametrize("selection", [
    None, {}, {"missing": {"finger": _PART}}, {"slot": {}},
    {"slot": {"finger": {"visual": _MESH}}},
    {"slot": {"pad": {**_PART, "name": "untrusted"}}},
    {"slot": {"finger": {**_PART, "pose": {}}}},
    {"slot": {"pad": {**_PART, "pose": None}}},
    {"slot": {"pad": {**_PART, "pose": {"orientation": {"xyzw": [0, 0, 0, 1]}}}}},
    {"slot": {"pad": {**_PART, "visual": {"sphere": {"radius_m": 1}}}}},
    {"slot": {"pad": {**_PART, "collision": {"mesh": {"path": "bad.obj"}}}}},
    {"slot": {"pad": {**_PART, "visual": {"mesh": {"path": "a.stl", "scale": [0, 1, 1]}}}}},
])
def test_invalid_selections_are_refused_at_the_field(selection: object) -> None:
    with pytest.raises(ParametricToolError) as failure:
        validate_jaw_geometry(selection, {"slot": {"finger": "jaw", "pad": "pad"}})
    assert failure.value.code == "parametric_tool_invalid"
    assert failure.value.field.startswith("model_source.jaw_geometry")


def test_unreadable_card_names_the_failed_file(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
) -> None:
    monkeypatch.setattr(jaw_geometry, "_ROOT", tmp_path)
    registry = tmp_path / jaw_geometry._REGISTRY
    registry.parent.mkdir(parents=True)
    registry.write_text('{"model_families": [{"component_descriptor": "other.yaml"}]}')
    (tmp_path / "other.yaml").write_text("id: [")
    with pytest.raises(ParametricToolError, match=r"other\.yaml") as failure:
        jaw_profile("pollen.pincopen")
    assert "pollen.pincopen" not in str(failure.value)


def test_capture_requires_an_opted_in_card_and_allowed_paths(tmp_path: Path) -> None:
    assert jaw_profile("ufactory.lite_gripper") is None
    component = _component("test")
    component["model_source"]["jaw_geometry"] = {"left": {"finger": _PART}}
    component["component_profile_id"] = "ufactory.lite_gripper"
    with pytest.raises(ModelSourceCaptureError, match="jaw slots"):
        _capture(tmp_path, component)
    component["component_profile_id"] = "pollen.pincopen"
    project = tmp_path / "project"
    project.mkdir()
    (tmp_path / "part.stl").write_bytes(b"outside")
    (project / "part.stl").symlink_to(tmp_path / "part.stl")
    with pytest.raises(ModelSourceCaptureError) as failure:
        _capture(project, component)
    assert failure.value.code == "parametric_tool_mesh_unavailable"


@pytest.mark.parametrize("sides", [("left",), ("right",), ("left", "right")])
def test_remove_stock_pad_preserves_fingers_and_other_mounts(sides):
    profile = jaw_profile("pollen.pincopen")
    selection = validate_jaw_geometry(
        {side: {"pad": {"removed": True}} for side in sides}, profile.slots,
    )
    robot, semantic = jaw_geometry.materialize(
        (_MODEL / "pincopen.urdf").read_bytes(), (_MODEL / "pincopen.srdf").read_bytes(),
        profile, selection, {},
    )
    for side in ("left", "right"):
        assert f"po_{side}_jaw".encode() in robot
        for data in (robot, semantic):
            names = {value for node in ET.fromstring(data).iter()
                     for value in node.attrib.values()}
            assert (f"po_{side}_pad" in names) == (side not in sides)


def test_stock_pad_uses_one_mesh_per_role_with_opposing_faces():
    robot = ET.parse(_MODEL / "pincopen.urdf")
    for role in ("visual", "collision"):
        left, right = (robot.find(f"link[@name='po_{side}_pad']/{role}")
                       for side in ("left", "right"))
        assert left.find("origin") is None
        assert right.find("origin").attrib == {"rpy": f"{math.pi} 0 0"}
        left_mesh = left.find("geometry/mesh")
        assert left_mesh.get("filename").endswith(f"po_left_pad_{role}.stl")
        assert right.find("geometry/mesh").attrib == left_mesh.attrib


@pytest.mark.parametrize("part", [{"finger": {"removed": True}}, {"pad": {"removed": True, **_PART}}])
def test_jaw_removal_is_pad_only_and_exclusive(part):
    with pytest.raises(ParametricToolError):
        validate_jaw_geometry({"left": part}, jaw_profile("pollen.pincopen").slots)
