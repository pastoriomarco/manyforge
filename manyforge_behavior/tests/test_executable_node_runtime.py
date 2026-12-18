"""Program validation of node parameters: keys, frames and pose moves."""

from __future__ import annotations

from collections.abc import Mapping, Sequence
import re
from copy import deepcopy
from pathlib import Path
from typing import Any

import pytest

from manyforge_behavior.canonical_artifact import compute_content_identity
from manyforge_behavior.catalog import NodeCatalog
from manyforge_behavior.program import Program, ProgramValidationError

from .v3_fixtures import frame, target

_ROOT = Path(__file__).resolve().parents[2]


def _catalog() -> NodeCatalog:
    return NodeCatalog(_ROOT / "manyforge_behavior/resources/node_catalog.yaml")


def _identified(document: dict[str, Any]) -> dict[str, Any]:
    result = deepcopy(document)
    result["program_revision"] = compute_content_identity(
        result,
        own_field="program_revision",
        identity_domain="program-revision",
        api_version="manyforge.program.v5",
    )
    return result


def _minimal_document() -> dict[str, Any]:
    document = Program(
        _ROOT / "examples/pick_and_place_minimal.program.yaml",
        _catalog(),
    ).to_dict()
    return document


def _portable_pose() -> dict[str, Any]:
    return {
        "frame_ref": {"kind": "target_frame", "frame": frame("ur5_robot", "base")},
        "position_m": [0.4, 0.0, 0.2],
        "orientation": {"xyzw": [0.0, 0.0, 0.0, 1.0]},
    }


def _keyed_document(*keys: dict[str, Any]) -> dict[str, Any]:
    document = _minimal_document()
    document["blackboard"] = {"namespaces": [], "keys": list(keys)}
    # A port-free tree: these tests exercise only the run's value store.
    document["tree"] = {
        "node_id": "logic.check_condition",
        "instance_id": "check",
        "parameters": {"condition": True},
        "children": [],
    }
    return document


def _key(key: str, value_type: str, **extra: Any) -> dict[str, Any]:
    return {
        "key": key,
        "type": value_type,
        "access": "read_write",
        "persistence": "run",
        **extra,
    }


@pytest.mark.parametrize("mutability", ["immutable", "before_run", "between_operations"])
def test_removed_mutability_is_refused_by_name(mutability: str) -> None:
    document = _minimal_document()
    document["parameters"] = [
        {
            "parameter_id": "speed",
            "type": "float64",
            "default": 0.5,
            "runtime_mutability": mutability,
        }
    ]
    with pytest.raises(ProgramValidationError, match="runtime_mutability: was removed"):
        Program.from_dict(_identified(document), _catalog())


def test_removed_persistence_is_refused_by_name() -> None:
    document = _keyed_document(_key("flag", "bool", persistence="node"))
    with pytest.raises(ProgramValidationError, match="node was removed"):
        Program.from_dict(_identified(document), _catalog())


@pytest.mark.parametrize(
    ("value_type", "initial", "message"),
    [
        ("int64", 1.5, "signed 64-bit integer"),
        ("bool", 1, "must be a boolean"),
        ("int64", None, "omitted instead of null"),
        ("model_response", {}, "cannot have an authored default"),
    ],
)
def test_key_initial_value_is_typed(value_type, initial, message) -> None:
    document = _keyed_document(_key("value", value_type, initial=initial))
    with pytest.raises(ProgramValidationError, match=message):
        Program.from_dict(_identified(document), _catalog())


_TCP = {"kind": "target_frame", "frame": frame("ur5_robot", "tcp")}
_TABLE = {"kind": "scene_resource", "scene_resource_id": "table"}


def _two_robot_program(
    keys: Sequence[dict[str, Any]], *children: dict[str, Any]
) -> Program:
    """The minimal Program plus a second robot `peer` with base and flange."""

    document = _minimal_document()
    document["blackboard"] = {"namespaces": [], "keys": sorted(keys, key=lambda row: row["key"])}
    document["tree"] = {
        "node_id": "sequence",
        "instance_id": "root",
        "parameters": {},
        "children": list(children) or [_idle()],
    }
    return _with_frame_facts(Program.from_dict(_identified(document), _catalog()))


def _with_frame_facts(program: Program) -> Program:
    from types import MappingProxyType
    from manyforge_behavior.program_frame_facts import ProgramFrameFacts
    return program.with_program_frame_facts(ProgramFrameFacts(
        frozenset({"ur5_robot", "peer.robot"}), MappingProxyType({
            ("ur5_robot", "base"): 1, ("ur5_robot", "tcp"): 1,
            ("peer.robot", "flange"): 1, ("peer.robot", "ambiguous"): 2,
        })))


@pytest.mark.parametrize(
    ("key", "message"),
    [
        (_key("n", "int64", allowed_frames=[{"kind": "cell_frame"}]), "only for a stored_pose key"),
        (_key("p", "stored_pose", allowed_frames=[]), "must not be empty"),
        (_key("p", "stored_pose", allowed_frames=[_TCP, {"kind": "cell_frame"}]), "canonical-sorted"),
        (_key("p", "stored_pose", allowed_frames=[_TCP, _TCP]), "canonical-sorted"),
        (
            _key("p", "stored_pose", allowed_frames=[{"kind": "scene_resource", "scene_resource_id": "moon"}]),
            "does not name a declared scene resource",
        ),
        (
            _key(
                "p",
                "stored_pose",
                allowed_frames=[{"kind": "target_frame", "frame": {"component_id": "peer.robot"}}],
            ),
            "missing required fields",
        ),
        (
            _key(
                "p",
                "stored_pose",
                allowed_frames=[_TABLE],
                initial={
                    "frame_ref": {"kind": "cell_frame"},
                    "position_m": [0.0, 0.0, 0.0],
                    "orientation": {"xyzw": [0.0, 0.0, 0.0, 1.0]},
                },
            ),
            "is not one of the key's allowed_frames",
        ),
    ],
)
def test_allowed_frames_is_a_closed_list_of_declared_pose_frames(key, message) -> None:
    with pytest.raises(ProgramValidationError, match=message):
        _two_robot_program([key])


def _relative_move(reference: dict[str, Any], **goal_frame: Any) -> dict[str, Any]:
    return _leaf(
        "motion.move_to_pose",
        "move",
        target=target("ur5_robot", "arm"),
        base_frame=frame("ur5_robot", "base"),
        tcp_endpoint={"kind": "current"},  # TCP migration: old selector without kind; missing/current = own TCP
        goal={"position_m": [0.0, 0.0, 0.1], "orientation": {"rpy_deg": [0.0, 0.0, 0.0]}, **goal_frame},
        target_mode="relative",
        target_reference=reference,
    )


def test_direct_frames_are_checked_against_captured_facts() -> None:
    from manyforge_behavior.program import ProgramFrameReferenceError

    program = _two_robot_program([_key("place", "stored_pose")],
                                 _relative_move({"type": "component_frame", "frame": frame("peer.robot", "flange")}))
    for ref, code in ((frame("peer.robot", "tcp"), "frame_missing"),
                      (frame("ur5_robot", "flange"), "frame_missing"),
                      (frame("peer.robot", "ambiguous"), "reference_ambiguous")):
        with pytest.raises(ProgramFrameReferenceError) as refused:
            program.validate_key_value("place", {**_cell_pose(), "frame_ref": {"kind": "target_frame", "frame": ref}}, path="node")
        assert refused.value.code == code
    # Literal node/allowed-frame references are checked by the shared Apply
    # validator; see ProgramContractTest.KeyTypedStoredPoseMissingFrameIsRefusedBeforeCapture.


def test_relative_goal_and_cartesian_waypoints_keep_one_owner_resolvable_frame() -> None:
    with pytest.raises(ProgramValidationError, match="relative goal is stated in the moving robot"):
        _two_robot_program([], _relative_move({"type": "cell_frame"}, frame_ref={"kind": "cell_frame"}))
    base = {"kind": "target_frame", "frame": frame("ur5_robot", "base")}
    _two_robot_program([], _relative_move({"type": "cell_frame"}, frame_ref=base))
    pose = {"position_m": [0.0, 0.0, 0.1], "orientation": {"rpy_deg": [0.0, 0.0, 0.0]}}
    path = _leaf(
        "motion.follow_cartesian_path",
        "path",
        target=target("ur5_robot", "arm"),
        base_frame=frame("ur5_robot", "base"),
        tcp_endpoint={"kind": "current"},  # TCP migration: old selector without kind; missing/current = own TCP
        path=[{**pose, "frame_ref": {"kind": "cell_frame"}}, {**pose, "frame_ref": base}],
    )
    with pytest.raises(ProgramValidationError, match="waypoints must all use one frame"):
        _two_robot_program([], path)


def test_relative_target_reference_presence_counts_a_whole_value_source() -> None:
    from manyforge_behavior import program as program_module

    check = program_module._validate_node_cross_fields  # noqa: SLF001
    with pytest.raises(ProgramValidationError, match="required for relative pose motion"):
        check("motion.move_to_pose", {"target_mode": "relative"}, sourced=frozenset(), path="n", context=None)
    check(
        "motion.move_to_pose",
        {"target_mode": "relative"},
        sourced=frozenset({"target_reference"}),
        path="n",
        context=None,
    )


def test_scene_check_object_target_needs_carried_and_states_are_distinct() -> None:
    # OD-608: the carrier counts only for carried; a whole-value target counts too.
    from manyforge_behavior import program as program_module

    check = program_module._validate_node_cross_fields  # noqa: SLF001
    carrier = {"component_id": "ur5_robot", "command_target_id": "gripper"}
    check("scene.check_object", {"succeed_when": ["absent", "carried"], "target": carrier},
          sourced=frozenset(), path="n", context=None)
    check("scene.check_object", {"succeed_when": ["free"]}, sourced=frozenset(), path="n",
          context=None)
    with pytest.raises(ProgramValidationError, match=r"n\.parameters\.target: applies only"):
        check("scene.check_object", {"succeed_when": ["absent", "free"], "target": carrier},
              sourced=frozenset(), path="n", context=None)
    with pytest.raises(ProgramValidationError, match=r"n\.parameters\.target: applies only"):
        check("scene.check_object", {"succeed_when": ["free"]}, sourced=frozenset({"target"}),
              path="n", context=None)
    with pytest.raises(ProgramValidationError, match="contains a state twice"):
        check("scene.check_object", {"succeed_when": ["free", "free"]}, sourced=frozenset(),
              path="n", context=None)


def _pose_move(**parameters: Any) -> dict[str, Any]:
    return _leaf(
        "motion.move_to_pose",
        "move",
        target=target("ur5_robot", "arm"),
        base_frame=frame("ur5_robot", "base"),
        tcp_endpoint={"kind": "current"},
        goal={"position_m": [0.3, 0.0, 0.2], "orientation": {"rpy_deg": [180.0, 0.0, 0.0]}},
        **parameters,
    )


_LINE_SETTINGS = {
    "max_translation_step_m": 0.002,
    "max_rotation_step_rad": 0.02,
    "max_angular_speed_rad_s": 0.4,
    "max_linear_acceleration_mps2": 0.3,
    "max_angular_acceleration_rad_s2": 1.0,
    "cartesian_timing": "time_optimal",
}


def test_pose_move_motion_type_defaults_to_joint_and_accepts_linear() -> None:
    # OD-341: existing pose moves stay joint moves; linear takes the line settings.
    _two_robot_program([], _pose_move())
    _two_robot_program([], _pose_move(planner={"search": "rrt"}))
    _two_robot_program([], _pose_move(
        motion_type="joint",
        collision_rules=[{"rule_id": "everything_else", "clearance_m": 0.002}],
    ))
    _two_robot_program([], _pose_move(motion_type="linear", **_LINE_SETTINGS))
    # Shared settings keep their meaning in both modes.
    _two_robot_program([], _pose_move(
        motion_type="linear", velocity_scale=0.5,
        collision_rules=[{"rule_id": "everything_else", "clearance_m": 0.002}],
        max_tcp_linear_speed_mps=0.1, translation_tol_m=0.001, automatic_retries=0,
    ))
    relative = _relative_move({"type": "cell_frame"})
    relative["parameters"]["motion_type"] = "linear"
    _two_robot_program([], relative)


@pytest.mark.parametrize("name", sorted(_LINE_SETTINGS))
def test_joint_pose_move_refuses_each_linear_setting(name: str) -> None:
    for motion_type in ({}, {"motion_type": "joint"}):
        with pytest.raises(ProgramValidationError, match="applies only to linear moves"):
            _two_robot_program([], _pose_move(**motion_type, **{name: _LINE_SETTINGS[name]}))


@pytest.mark.parametrize("name", ["translation_tol_m", "rotation_tol_rad"])
def test_linear_pose_move_refuses_a_zero_tolerance(name: str) -> None:
    _two_robot_program([], _pose_move(**{name: 0.0}))  # a joint move keeps 0
    with pytest.raises(ProgramValidationError, match="must be above 0 for a linear move"):
        _two_robot_program([], _pose_move(motion_type="linear", **{name: 0.0}))
    _two_robot_program([], _pose_move(motion_type="linear", **{name: 0.001}))


def test_linear_pose_move_refuses_the_joint_planner() -> None:
    with pytest.raises(ProgramValidationError, match="applies only to joint moves"):
        _two_robot_program([], _pose_move(motion_type="linear", planner={"search": "rrt"}))


@pytest.mark.parametrize(
    "node_id", ["motion.move_to_pose", "motion.move_until_signal", "motion.probe_search"]
)
def test_pose_move_settings_follow_motion_type_also_from_a_value_source(node_id: str) -> None:
    from manyforge_behavior import program as program_module

    check = program_module._validate_node_cross_fields  # noqa: SLF001
    check(node_id, {"motion_type": "linear", **_LINE_SETTINGS}, sourced=frozenset(),
          path="n", context=None)
    check(node_id, {"planner": {"search": "rrt"}}, sourced=frozenset(), path="n", context=None)
    with pytest.raises(ProgramValidationError, match=r"n\.parameters\.max_translation_step_m"):
        check(node_id, {}, sourced=frozenset({"max_translation_step_m"}), path="n", context=None)
    with pytest.raises(ProgramValidationError, match=r"n\.parameters\.planner"):
        check(node_id, {"motion_type": "linear"}, sourced=frozenset({"planner"}), path="n",
              context=None)


def test_pose_move_motion_type_is_a_literal() -> None:
    node = _pose_move()
    node["value_sources"] = {"motion_type": {"kind": "blackboard_key", "reference": "mode"}}
    with pytest.raises(ProgramValidationError, match="cannot dynamically select"):
        _two_robot_program([], node)


# --- V13.3 typed value nodes (Logic) and pose nodes (Geometry, Scene) -------


def _cell_pose(position=(0.1, 0.2, 0.3), orientation=None) -> dict[str, Any]:
    return {
        "frame_ref": {"kind": "cell_frame"},
        "position_m": list(position),
        "orientation": orientation or {"xyzw": [0.0, 0.0, 0.0, 1.0]},
    }


def _typed_program(
    keys: Sequence[dict[str, Any]],
    *children: dict[str, Any],
    parameters: Sequence[dict[str, Any]] = (),
) -> Program:
    document = _minimal_document()
    document["blackboard"] = {
        "namespaces": [],
        "keys": sorted(keys, key=lambda row: row["key"]),
    }
    document["parameters"] = sorted(
        [*document["parameters"], *parameters],
        key=lambda row: row["parameter_id"],
    )
    document["tree"] = {
        "node_id": "sequence",
        "instance_id": "root",
        "parameters": {},
        "children": list(children),
    }
    return Program.from_dict(_identified(document), _catalog())


def _leaf(
    node_id: str,
    instance_id: str,
    value_sources: Mapping[str, Any] | None = None,
    **parameters: Any,
) -> dict[str, Any]:
    node = {
        "node_id": node_id,
        "instance_id": instance_id,
        "parameters": parameters,
        "children": [],
    }
    if value_sources:
        node["value_sources"] = dict(value_sources)
    return node


def _source(kind: str, reference: str) -> dict[str, str]:
    return {"kind": kind, "reference": reference}


@pytest.mark.parametrize(
    ("key", "node", "message"),
    [
        (
            _key("count", "int64"),
            _leaf("logic.set_value", "set", key="count", value=2.5),
            "signed 64-bit integer",
        ),
        (
            _key("count", "int64"),
            _leaf("logic.set_value", "set", key="count", value=True),
            "signed 64-bit integer",
        ),
        (
            _key("place", "stored_pose"),
            _leaf(
                "logic.set_value",
                "set",
                key="place",
                value={
                    **_portable_pose(),
                    "frame_ref": {
                        "kind": "target_frame",
                        "frame": {"component_id": "ur5_robot"},
                    },
                },
            ),
            "must be a value of one of the key types",
        ),
        (
            _key("count", "int64"),
            _leaf(
                "logic.set_value",
                "set",
                {"value": _source("program_parameter", "pick_velocity_scale")},
                key="count",
            ),
            "source type 'float64' does not match the 'int64' type of key 'count'",
        ),
        (
            _key("count", "int64", access="read"),
            _leaf("logic.set_value", "set", key="count", value=1),
            "does not permit write access",
        ),
        (
            _key("plan", "model_response", fields=[{"field": "reason", "type": "string"}]),
            _leaf("logic.set_value", "set", key="plan", value="x"),
            "declares type 'model_response', expected",
        ),
        (
            _key("place", "stored_pose"),
            _leaf("logic.check_value", "check", key="place", value=1.0),
            "declares type 'stored_pose', expected",
        ),
        (
            _key("ready", "bool"),
            _leaf("logic.check_value", "check", key="ready", operator="<", value=True),
            "bool keys support only == and !=",
        ),
        (
            _key("label", "string"),
            _leaf("logic.check_value", "check", key="label", value="a", tolerance=0.1),
            "tolerance applies only to == and != on numeric keys",
        ),
        (
            _key("speed", "float64"),
            _leaf(
                "logic.wait_for_value",
                "wait",
                key="speed",
                operator=">=",
                value=1.0,
                tolerance=0.1,
                timeout_s=1.0,
            ),
            "tolerance applies only to == and != on numeric keys",
        ),
    ],
)
def test_key_typed_parameters_are_refused_by_name_at_validation(
    key, node, message
) -> None:
    with pytest.raises(ProgramValidationError, match=re.escape(message)):
        _typed_program([key], node)


def test_wait_for_value_held_time_policy_is_a_closed_enum() -> None:
    with pytest.raises(ProgramValidationError, match="timeout_while_held"):
        _typed_program(
            [_key("count", "int64")],
            _leaf(
                "logic.wait_for_value",
                "wait",
                key="count",
                value=5,
                timeout_s=1.0,
                timeout_while_held="freeze",
            ),
        )


def test_check_pose_bounds_refuses_an_empty_box_and_an_undeclared_frame_pair() -> None:
    bounds = {
        "frame_ref": {"kind": "cell_frame"},
        "min_position_m": [0.0, 0.0, 0.0],
        "max_position_m": [1.0, 1.0, 1.0],
    }
    with pytest.raises(ProgramValidationError, match="exceeds max_position_m"):
        _typed_program(
            [],
            _leaf(
                "geometry.check_pose_bounds",
                "bounds",
                pose=_cell_pose(),
                **{**bounds, "min_position_m": [0.0, 2.0, 0.0]},
            ),
        )
    with pytest.raises(ProgramValidationError, match="frame_id: is required"):
        _typed_program(
            [],
            _leaf(
                "geometry.check_pose_bounds",
                "bounds",
                pose=_cell_pose(),
                **{
                    **bounds,
                    "frame_ref": {
                        "kind": "target_frame",
                        "frame": {"component_id": "ur5_robot"},
                    },
                },
            ),
        )


# --- V13.5 expressions, computed keys and value sources by path ------------


def _idle() -> dict[str, Any]:
    return _leaf("logic.check_condition", "idle", condition=True)


# ---- Pick/place planning jobs (OD-213 (1)) ---------------------------------
