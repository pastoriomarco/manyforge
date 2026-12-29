"""Contract tests for the sole v2 node-catalog runtime input."""

from __future__ import annotations

import copy
import hashlib
import json
from pathlib import Path

import pytest
import rfc8785

import manyforge_behavior.catalog as catalog_module
from manyforge_behavior.catalog import (
    EXPECTED_API_VERSION,
    EXPECTED_BUILTIN_CATALOG_DIGEST,
    EXPECTED_CONTENT_VERSION,
    CatalogValidationError,
    NodeCatalog,
    profile_satisfied,
)
from manyforge_behavior.catalog_schema import CatalogSchema, validate_value
from manyforge_behavior.node_registry import build_node_registry


CATALOG_PATH = Path(__file__).parent.parent / "resources" / "node_catalog.yaml"


def _catalog_data() -> dict[str, object]:
    return NodeCatalog(CATALOG_PATH).raw_data


def _write_recomputed(tmp_path: Path, mutation) -> Path:
    data = copy.deepcopy(_catalog_data())
    mutation(data)
    payload = dict(data)
    payload.pop("catalog_digest", None)
    data["catalog_digest"] = "sha256:" + hashlib.sha256(rfc8785.dumps(payload)).hexdigest()
    path = tmp_path / "catalog.yaml"
    path.write_text(
        json.dumps(data, ensure_ascii=False, allow_nan=False),
        encoding="utf-8",
    )
    return path


def test_shipped_catalog_is_exact_frozen_v2_packet() -> None:
    catalog = NodeCatalog(CATALOG_PATH)

    assert catalog.api_version == EXPECTED_API_VERSION
    assert catalog.content_version == EXPECTED_CONTENT_VERSION
    assert catalog.catalog_id == "manyforge_builtin"
    assert catalog.catalog_digest == EXPECTED_BUILTIN_CATALOG_DIGEST
    # Presence, not cardinality: the required nodes are present and every
    # entry has a runner implementation; extra entries are accepted.
    entry_ids = {entry.id for entry in catalog.entries}
    assert {
        "gripper.command_position",
        "motion.move_to_joint_target",
        "motion.move_to_pose",
        "motion.set_tcp",
        "planning.plan_pick_sequence",
        "planning.plan_place_sequence",
    } <= entry_ids
    assert len(entry_ids) == len(catalog.entries)
    assert all(entry.runner_implementation_ids for entry in catalog.entries)


@pytest.mark.parametrize("node_id,parameter_id", [
    ("gripper.command_position", "position"),
    ("planning.plan_pick_sequence", "tool_position"),
    ("planning.plan_place_sequence", "tool_position"),
])
@pytest.mark.parametrize("value,valid", [
    ({"kind": "named_preset", "name": "open"}, True),
    ({"kind": "named_preset", "name": "closed"}, True),
    ({"kind": "angular_rad", "value_rad": 0.2}, True),
    ({"kind": "linear_m", "value_m": 0.008}, True),
    ({"kind": "named_preset"}, False),
    ({"kind": "named_preset", "name": "released"}, False),
    ({"kind": "named_preset", "name": "open", "value_m": 0.0}, False),
    ({"kind": "linear_m", "value_m": 0.0, "name": "open"}, False),
    ({"kind": "angular_rad", "value_rad": 0.1, "value_m": 0.0}, False),
])
def test_gripper_position_schema_keeps_numeric_and_strict_semantic_aliases(
    node_id, parameter_id, value, valid,
) -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    parameter = next(row for row in catalog.get(node_id).parameters if row.id == parameter_id)
    issues = validate_value(parameter.schema, value, registry=catalog.schema_registry)
    assert (not issues) is valid


def test_gripper_program_dwell_policy_is_optional_pause_default() -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    assert catalog.content_version == EXPECTED_CONTENT_VERSION
    gripper = catalog.get("gripper.command_position")
    policy = next(parameter for parameter in gripper.parameters if parameter.id == "dwell_while_held")
    assert policy.required is False
    assert policy.has_default is True
    assert policy.default == "pause"
    assert catalog.schema_registry.resolve(policy.schema).enum_values == ("count", "pause")
    duration = next(parameter for parameter in gripper.parameters if parameter.id == "command_duration_s")
    assert duration.required is False
    assert duration.has_default is False
    assert not validate_value(duration.schema, 0.0, registry=catalog.schema_registry)


@pytest.mark.parametrize("value,valid", [
    ("count", True), ("pause", True), ("continue", False), ("", False),
    (None, False), (False, False), (0, False), (1.0, False),
])
def test_gripper_dwell_policy_uses_the_closed_enum(value, valid) -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    policy = next(parameter for parameter in catalog.get("gripper.command_position").parameters
                  if parameter.id == "dwell_while_held")
    assert (not validate_value(policy.schema, value, registry=catalog.schema_registry)) is valid


@pytest.mark.parametrize("node_id", [
    "motion.move_to_joint_target",
    "motion.move_to_pose",
    "motion.follow_cartesian_path",
])
def test_motion_automatic_retry_parameters_are_optional_with_bounded_defaults(node_id) -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    parameters = {parameter.id: parameter for parameter in catalog.get(node_id).parameters}
    retries = parameters["automatic_retries"]
    delay = parameters["automatic_retry_delay_s"]
    assert (retries.required, retries.has_default, retries.default) == (False, True, 3)
    assert (delay.required, delay.has_default, delay.default) == (False, True, 1.0)
    for value, valid in ((0, True), (10, True), (11, False), (-1, False)):
        assert (not validate_value(retries.schema, value, registry=catalog.schema_registry)) is valid
    for value, valid in ((0.0, True), (60.0, True), (60.5, False), (-0.1, False)):
        assert (not validate_value(delay.schema, value, registry=catalog.schema_registry)) is valid


@pytest.mark.parametrize("node_id", [
    "motion.move_to_joint_target",
    "motion.move_to_pose",
    "motion.follow_cartesian_path",
])
def test_motion_preemption_parameters_are_optional_with_closed_values(node_id) -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    parameters = {parameter.id: parameter for parameter in catalog.get(node_id).parameters}
    priority = parameters["preemption_priority"]
    result = parameters["preempted_result"]
    # The outcome lives in the system-owned node_outcome.<instance_id> key.
    assert "outcome_key" not in parameters
    assert (priority.required, priority.has_default, priority.default) == (False, True, 0)
    assert (result.required, result.has_default, result.default) == (False, True, "failure")
    for value, valid in ((0, True), (100, True), (101, False), (-1, False)):
        assert (not validate_value(priority.schema, value, registry=catalog.schema_registry)) is valid
    for value, valid in (("success", True), ("failure", True), ("aborted", False)):
        assert (not validate_value(result.schema, value, registry=catalog.schema_registry)) is valid


def test_recomputed_previous_catalog_version_is_not_an_alias(tmp_path: Path) -> None:
    path = _write_recomputed(tmp_path, lambda data: data.__setitem__("content_version", "2.7.0"))
    with pytest.raises(CatalogValidationError, match=f"content_version must be '{EXPECTED_CONTENT_VERSION}'"):
        NodeCatalog(path)


def test_catalog_exposes_structured_v3_semantics() -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    move = catalog.get("motion.move_to_pose")

    assert move.kind == "leaf"
    assert move.category == "motion"
    assert move.min_program_profile == "manyforge-cell-v1"
    assert move.execution.owner_api == "kernel.operation"
    assert move.runner_implementation_ids == {"program_engine": "motion_move_to_pose_v1"}
    assert {parameter.id for parameter in move.parameters} == {
        "acceleration_scale",
        "automatic_retries",
        "automatic_retry_delay_s",
        "base_frame",
        "blend_recheck_goal",
        "blend_zone_m",
        "cache_mode",
        "collision_rules",
        "execution_timeout_s",
        "goal",
        "joint_position_tol_rad",
        "cartesian_timing",
        "max_angular_acceleration_rad_s2",
        "max_angular_speed_rad_s",
        "max_linear_acceleration_mps2",
        "max_rotation_step_rad",
        "max_tcp_linear_speed_mps",
        "max_translation_step_m",
        "motion_type",
        "offset_reference",
        "per_joint_dynamics_limits",
        "planner",
        "planning_timeout_s",
        "preempted_result",
        "preemption_priority",
        "rotation_tol_rad",
        "target_reference",
        "target_mode",
        "target",
        "tcp_endpoint",
        "translation_tol_m",
        "velocity_scale",
        "triggers",
    }
    parameters = {parameter.id: parameter for parameter in move.parameters}
    for parameter_id, default in {
        "automatic_retries": 3,
        "automatic_retry_delay_s": 1.0,
        "preemption_priority": 0,
        "preempted_result": "failure",
    }.items():
        assert parameters[parameter_id].required is False
        assert parameters[parameter_id].has_default is True
        assert parameters[parameter_id].default == default
    assert "outcome_key" not in parameters
    assert {
        (requirement.capability_id, requirement.scope) for requirement in move.required_capabilities
    } >= {
        ("planning.motion.pose_goal", "target_binding"),
        ("execution.trajectory.execute", "target_binding"),
    }
    assert {
        requirement.capability_id
        for requirement in move.required_capabilities
        if requirement.effectful
    } == {"execution.trajectory.execute"}


def test_pose_source_observation_is_target_scoped() -> None:
    assert catalog_module.CAPABILITY_SCOPES["scene.pose.observe"] == "target_binding"


def test_effectful_requirements_are_explicit_target_commands() -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    expected = {
        "execution.reset",
        "execution.stop.soft",
        "execution.trajectory.execute",
        "io.gpio.set_output",
        "tool.gripper.command",
    }
    declared = {
        requirement.capability_id
        for entry in catalog.entries
        for requirement in entry.required_capabilities
        if requirement.effectful
    }
    assert declared == expected
    assert all(
        requirement.scope == "target_binding"
        for entry in catalog.entries
        for requirement in entry.required_capabilities
        if requirement.effectful
    )


def test_profile_comparison_has_no_legacy_profile_family() -> None:
    assert profile_satisfied("manyforge-cell-v1", "manyforge-cell-v2")
    assert not profile_satisfied("manyforge-cell-v2", "manyforge-cell-v1")
    assert not profile_satisfied("v0.1", "v0.2")


def test_catalog_schema_retains_direct_target_and_validates_defaults() -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    move = catalog.get("motion.move_to_pose")
    joint_target = catalog.schema_registry.types["joint_target"]
    target = next(parameter for parameter in move.parameters if parameter.id == "target")
    planner = next(parameter for parameter in move.parameters if parameter.id == "planner")
    joint_name = catalog.schema_registry.resolve(joint_target.properties["joint_name"])

    assert catalog.schema_registry.resolve(target.schema).semantic_type == "target_reference"
    assert joint_target.required == ("joint_name", "position_rad")
    assert joint_name.semantic_type == "source_joint"
    # Planner block: optional, no default (the Deployment's applies); any
    # subset of its members, each range-checked.
    assert planner.has_default is False
    for value in ({}, {"search": "rrt"}, {"optimize": "best_of_n", "n": 8},
                  {"collision_check_step_rad": 0.02, "max_nodes": 20000}):
        assert validate_value(planner.schema, value, registry=catalog.schema_registry) == []
    for value in ({"search": "prm"}, {"optimize": "balanced"}, {"n": 1},
                  {"max_nodes": 10}, {"collision_check_step_rad": 0.0}, {"extra": 1}):
        assert validate_value(planner.schema, value, registry=catalog.schema_registry) != []

    dynamics = catalog.schema_registry.types["per_joint_dynamics_limits"]
    assert (
        validate_value(
            dynamics,
            {"shoulder_pan_joint": {"max_velocity_rad_s": 1.0}},
            registry=catalog.schema_registry,
        )
        == []
    )
    assert validate_value(
        dynamics,
        {"shoulder_pan_joint": {"max_velocity_rad_s": 0.0}},
        registry=catalog.schema_registry,
    )


def test_reference_frames_preserve_exact_component_identity() -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    registry = catalog.schema_registry
    reference = registry.resolve(registry.types["motion_reference"])
    assert reference.properties["type"].enum_values[-1] == "cell_frame"
    assert registry.resolve(reference.properties["frame"]).semantic_type == "frame_reference"
    assert registry.resolve(reference.properties["body"]).semantic_type == "collision_body_reference"
    synthesis = registry.resolve(registry.types["pick_synthesis"])
    for offset in ("pick_offset_reference", "approach_offset_reference"):
        assert synthesis.properties[offset].ref == "#/schema_types/motion_reference"
    move = {parameter.id: parameter for parameter in catalog.get("motion.move_to_pose").parameters}
    assert registry.resolve(move["base_frame"].schema).semantic_type == "frame_reference"
    endpoint = registry.resolve(move["tcp_endpoint"].schema)
    assert endpoint.required == ("kind",)
    assert endpoint.properties["kind"].enum_values == ("current", "default_of_target", "entry")
    assert registry.resolve(endpoint.properties["target"]).semantic_type == "target_reference"
    assert registry.resolve(endpoint.properties["frame"]).semantic_type == "frame_reference"
    assert move["tcp_endpoint"].default == {"kind": "current"}
    for node_id in ("motion.move_to_joint_target", "motion.move_to_pose", "motion.follow_cartesian_path", "motion.move_until_signal", "motion.probe_search"):
        selector = next(row for row in catalog.get(node_id).parameters if row.id == "tcp_endpoint")
        assert not selector.required and selector.default == {"kind": "current"}
        assert selector.schema.ref == "#/schema_types/tcp_selector"

    set_tcp = catalog.get("motion.set_tcp")
    assert set_tcp.execution.owner_api == "kernel.operation"
    assert set_tcp.execution.awaits_result and set_tcp.execution.cancellable
    set_tcp_selector = next(row for row in set_tcp.parameters if row.id == "tcp")
    assert set_tcp_selector.schema.ref == "#/schema_types/tcp_selector"
    assert {
        (row.capability_id, row.scope, row.effectful)
        for row in set_tcp.required_capabilities
    } == {("execution.trajectory.execute", "target_binding", True)}

    for node_id in ("planning.plan_pick_sequence", "planning.plan_place_sequence"):
        selector = next(
            row for row in catalog.get(node_id).parameters if row.id == "tcp_endpoint"
        )
        assert selector.required is False
        assert selector.default == {"kind": "current"}
        assert selector.schema.ref == "#/schema_types/tcp_selector"

    attach = {
        row.id: row for row in catalog.get("scene.attach_carried_object").parameters
    }
    assert attach["carrier_frame_ref"].required is False
    assert attach["carrier_frame"].schema.ref == "#/schema_types/active_tcp_carrier_frame"
    # Geometry and Scene nodes choose any declared frame.
    offset = {
        parameter.id: parameter
        for parameter in catalog.get("geometry.offset_pose").parameters
    }
    assert offset["offset_frame"].required is False and not offset["offset_frame"].has_default
    assert offset["offset_frame"].schema.ref == "#/schema_types/pose_frame_ref"
    object_pose = {
        parameter.id: parameter for parameter in catalog.get("scene.get_object_pose").parameters
    }
    assert object_pose["frame"].schema.ref == "#/schema_types/pose_frame_ref"
    for node_id, phrase in (
        ("geometry.offset_pose", "stays in the input pose's frame"),
        ("geometry.check_pose_bounds", "first expressed in the box frame"),
        ("geometry.check_pose_distance", "Pose B is expressed in pose A's frame"),
    ):
        assert phrase in catalog.get(node_id).description
    frame = {p.id: p for p in catalog.get("scene.get_object_pose").parameters}["frame"]
    assert "omitted means the cell frame" in frame.description


@pytest.mark.parametrize(
    "value,valid",
    [
        ({"kind": "current"}, True),
        ({"kind": "default_of_target", "target": {"component_id": "robot", "command_target_id": "arm"}}, True),
        ({"kind": "entry", "target": {"component_id": "robot", "command_target_id": "arm"}, "frame": {"component_id": "tool", "frame_id": "tcp"}}, True),
        ({"kind": "entry", "target": {"component_id": "robot", "command_target_id": "arm"}}, False),
        ({"kind": "default_of_target", "frame": {"component_id": "tool", "frame_id": "tcp"}}, False),
        ({"kind": "current", "target": {"component_id": "robot", "command_target_id": "arm"}}, False),
        ({"kind": "unknown"}, False),
    ],
)
def test_tcp_selector_schema_has_three_closed_forms(value, valid) -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    selector = catalog.schema_registry.types["tcp_selector"]

    assert (not validate_value(selector, value, registry=catalog.schema_registry)) is valid


@pytest.mark.parametrize(
    "value,valid",
    [
        ({"kind": "active_tcp"}, True),
        ({"kind": "frame_role", "frame_role": "flange"}, False),
        ({"kind": "active_tcp", "extra": True}, False),
    ],
)
def test_attach_active_tcp_frame_schema_is_explicit(value, valid) -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    attach = {row.id: row for row in catalog.get("scene.attach_carried_object").parameters}

    assert (
        not validate_value(
            attach["carrier_frame"].schema,
            value,
            registry=catalog.schema_registry,
        )
    ) is valid


@pytest.mark.parametrize(
    "value,valid",
    [
        ({"target": {"component_id": "robot", "command_target_id": "arm"}, "frame": {"component_id": "tool", "frame_id": "flange"}}, True),
        ({"target": {"component_id": "robot", "command_target_id": "arm"}}, False),
        (
            {
                "target": {"component_id": "robot", "command_target_id": "arm"},
                "frame": {"component_id": "tool", "frame_id": "flange"},
                "extra": 1,
            },
            False,
        ),
    ],
)
def test_tcp_entry_schema_is_the_structured_runtime_identity(value, valid) -> None:
    catalog = NodeCatalog(CATALOG_PATH)

    assert (
        not validate_value(
            catalog.schema_registry.types["tcp_entry"],
            value,
            registry=catalog.schema_registry,
        )
    ) is valid


def test_catalog_projects_direct_frame_and_body_references() -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    attach = catalog.get("scene.attach_carried_object")
    detach = catalog.get("scene.detach_carried_object")
    parameters = {parameter.id: parameter for parameter in attach.parameters}

    # The operator names keep the Attach/Detach workflow; ``carried`` is the
    # placement kind the descriptions explain.
    assert attach.name == "Attach object"
    assert detach.name == "Detach object"
    assert "carried" in detach.description

    carrier_schema = catalog.schema_registry.to_json_schema(parameters["carrier_frame_ref"].schema)
    touch_schema = catalog.schema_registry.to_json_schema(parameters["touch_bodies"].schema)
    assert carrier_schema["x-manyforge-semantic-type"] == "frame_reference"
    assert touch_schema["items"]["x-manyforge-semantic-type"] == "collision_body_reference"


def test_attach_node_grasp_lost_bound_parameters_have_defaults() -> None:
    attach = NodeCatalog(CATALOG_PATH).get("scene.attach_carried_object")
    parameters = {parameter.id: parameter for parameter in attach.parameters}
    for parameter_id, default in (
        ("grasp_lost_translation_m", 0.03),
        ("grasp_lost_rotation_rad", 0.26),
    ):
        parameter = parameters[parameter_id]
        assert parameter.required is False
        assert parameter.has_default is True
        assert parameter.default == default


def test_attach_node_on_grasp_lost_defaults_and_nullable_key_schema() -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    parameter = next(
        row
        for row in catalog.get("scene.attach_carried_object").parameters
        if row.id == "on_grasp_lost"
    )
    assert parameter.required is False
    assert parameter.default == {
        "raise_alarm": True,
        "stop_motion": True,
        "set_key": None,
        "detach": True,
    }
    assert not validate_value(
        parameter.schema,
        {"set_key": None},
        registry=catalog.schema_registry,
    )
    assert validate_value(
        parameter.schema,
        {"set_key": 12},
        registry=catalog.schema_registry,
    )
    schema = catalog.schema_registry.to_json_schema(parameter.schema)
    assert schema["properties"]["set_key"]["anyOf"] == [
        {
            "type": "string",
            "x-manyforge-semantic-type": "blackboard_key",
        },
        {"type": "null"},
    ]


@pytest.mark.parametrize("parameter_id", [
    "grasp_lost_translation_m",
    "grasp_lost_rotation_rad",
])
@pytest.mark.parametrize("value,valid", [
    (-0.01, False),
    (0.0, False),
    (0.01, True),
])
def test_attach_node_grasp_lost_bounds_require_positive_values(
    parameter_id, value, valid,
) -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    attach = catalog.get("scene.attach_carried_object")
    parameter = next(row for row in attach.parameters if row.id == parameter_id)
    assert (not validate_value(parameter.schema, value, registry=catalog.schema_registry)) is valid


def test_recomputed_catalog_rejects_unknown_semantic_scope_parameter(
    tmp_path: Path,
) -> None:
    def mutate(data: dict[str, object]) -> None:
        attach = next(
            entry for entry in data["entries"] if entry["id"] == "scene.attach_carried_object"
        )
        carrier = next(
            parameter
            for parameter in attach["parameters"]
            if parameter["id"] == "scene_resource_id"
        )
        carrier["schema"]["semantic_type"] = "frame_role"
        carrier["schema"]["semantic_scope_parameter"] = "missing_target"

    path = _write_recomputed(tmp_path, mutate)
    with pytest.raises(CatalogValidationError, match="semantic scope references unknown"):
        NodeCatalog(path)



def test_key_typed_value_parameters_declare_their_key_and_closed_types() -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    registry = catalog.schema_registry
    setter = {parameter.id: parameter for parameter in catalog.get("logic.set_value").parameters}
    checker = {parameter.id: parameter for parameter in catalog.get("logic.check_value").parameters}

    assert setter["value"].schema.value_type_from_key == "key"
    assert setter["value"].schema.value_types == (
        "bool",
        "float64",
        "int64",
        "stored_pose",
        "string",
    )
    assert checker["value"].schema.value_types == ("bool", "float64", "int64", "string")
    projected = registry.to_json_schema(setter["value"].schema)
    assert projected["x-manyforge-value-type-from-key"] == "key"
    assert [branch.get("type") for branch in projected["anyOf"]] == [
        "boolean",
        "number",
        "integer",
        "object",
        "string",
    ]
    # Context-free validation is the closed union; the Program narrows it.
    pose = {
        "frame_ref": {"kind": "cell_frame"},
        "position_m": [0.0, 0.0, 0.0],
        "orientation": {"xyzw": [0.0, 0.0, 0.0, 1.0]},
    }
    for value in (True, 3, 2.5, "text", pose):
        assert validate_value(setter["value"].schema, value, registry=registry) == []
    for value in ({"x": 1.0}, [1, 2], None, float("inf")):
        assert validate_value(setter["value"].schema, value, registry=registry)
    assert validate_value(checker["value"].schema, pose, registry=registry)


def test_tcp_entry_key_values_project_to_the_catalog_tcp_entry_schema() -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    registry = catalog.schema_registry
    waiter = {
        parameter.id: parameter for parameter in catalog.get("logic.wait_for_value").parameters
    }
    schema = waiter["value"].schema
    assert "tcp_entry" in schema.value_types

    projected = registry.to_json_schema(schema)
    tcp_entry = registry.to_json_schema(CatalogSchema(ref="#/schema_types/tcp_entry"))
    assert tcp_entry["type"] == "object"
    assert sorted(tcp_entry["required"]) == ["frame", "target"]
    assert tcp_entry in projected["anyOf"]

    entry = {
        "target": {"component_id": "arm", "command_target_id": "tool"},
        "frame": {"component_id": "gripper", "frame_id": "tcp"},
    }
    assert validate_value(schema, entry, registry=registry) == []
    assert validate_value(schema, {"target": entry["target"]}, registry=registry)


@pytest.mark.parametrize(
    ("mutation", "message"),
    [
        (
            lambda value, entry: value["schema"].update(value_types=["bool", "int64"]),
            "value_types must equal the blackboard binding types of 'key'",
        ),
        (
            lambda value, entry: value["schema"].update(value_type_from_key="missing"),
            "references unknown parameter 'missing'",
        ),
        (
            lambda value, entry: value.update(default=True),
            "typed by a key and cannot declare a default",
        ),
        (
            lambda value, entry: value["schema"].update(value_types=["stored_pose", "bool"]),
            "value_types must be sorted",
        ),
        (
            lambda value, entry: value["schema"].update(value_types=["model_response"]),
            "value_types must be a non-empty subset",
        ),
        (
            lambda value, entry: value.update(
                schema={"type": "bool", "value_type_from_key": "key"}
            ),
            "require type=key_value",
        ),
        (
            lambda value, entry: value.update(
                schema={
                    "type": "object",
                    "properties": {"nested": dict(value["schema"])},
                }
            ),
            "nests a key-typed value",
        ),
        (
            lambda value, entry: value["schema"].pop("value_type_from_key"),
            "key_value parameter needs value_type_from_key",
        ),
    ],
)
def test_recomputed_catalog_rejects_inconsistent_key_typed_declarations(
    tmp_path: Path, mutation, message
) -> None:
    def mutate(data: dict[str, object]) -> None:
        entry = next(entry for entry in data["entries"] if entry["id"] == "logic.set_value")
        value = next(parameter for parameter in entry["parameters"] if parameter["id"] == "value")
        mutation(value, entry)

    path = _write_recomputed(tmp_path, mutate)
    with pytest.raises(CatalogValidationError, match=message):
        NodeCatalog(path)

def test_boolean_logic_is_one_condition_check_over_typed_values() -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    ids = {entry.id for entry in catalog.entries}

    assert not ids & {"logic.check_bool", "logic.set_bool", "logic.wait_for_bool"}
    condition = catalog.get("logic.check_condition")
    assert (condition.name, condition.category) == ("Check condition", "logic")
    assert [(parameter.id, parameter.required) for parameter in condition.parameters] == [
        ("condition", True)
    ]
    assert condition.parameters[0].schema.schema_type == "bool"
    assert condition.execution.owner_api == "orchestration.blackboard"
    assert condition.runner_implementation_ids == {"program_engine": "logic_check_condition_v1"}


def test_check_input_reads_one_input_like_get_input() -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    check = catalog.get("io.check_input")
    get = catalog.get("io.get_input")

    assert (check.name, check.category) == ("Check input", "io")
    assert [parameter.id for parameter in check.parameters] == [
        "signal",
        "expected_value",
        "mock_simulation",
    ]
    assert check.parameters[1].schema.schema_type == "bool"
    assert check.required_capabilities == get.required_capabilities
    assert check.execution.owner_api == get.execution.owner_api
    assert not check.blackboard_writes


def test_query_model_template_variables_are_a_map_of_typed_values() -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    registry = catalog.schema_registry
    parameter = next(
        parameter
        for parameter in catalog.get("assistant.query_model").parameters
        if parameter.id == "template_variables"
    )
    schema = registry.resolve(parameter.schema)

    assert {"value_source", "template_variable_binding"}.isdisjoint(registry.types)
    assert parameter.default == {}
    assert schema.schema_type == "object" and not schema.properties
    entry = schema.additional_property_schema
    assert entry.schema_type == "key_value" and entry.value_type_from_key is None
    assert entry.value_types == ("bool", "float64", "int64", "string", "string_list")
    for value in ({}, {"text": "a", "ids": ["a", "b"], "count": 2, "flag": True}):
        assert validate_value(parameter.schema, value, registry=registry) == []
    for value in ([], {"pose": {"x": 1.0}}, {"ids": ["a", 1]}):
        assert validate_value(parameter.schema, value, registry=registry)


def test_assistant_nodes_require_a_usable_model_query() -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    for node_id in (
        "assistant.build_scene_selection",
        "assistant.query_model",
        "assistant.validate_scene_selection",
    ):
        assert [
            (requirement.capability_id, requirement.scope)
            for requirement in catalog.get(node_id).required_capabilities
        ] == [("assistant.model.query", "cell_global")], node_id


def test_catalog_preserves_assistant_and_planning_only_pick_place_contracts() -> None:
    catalog = NodeCatalog(CATALOG_PATH)

    query = catalog.get("assistant.query_model")
    assert {
        "model_endpoint_alias",
        "prompt_template_id",
        "template_variables",
        "scene_attachment",
        "output_key",
        "timeout_s",
        "min_confidence",
    } <= {parameter.id for parameter in query.parameters}

    for node_id, owner_api in (
        ("planning.plan_pick_sequence", "planning.pick_sequence"),
        ("planning.plan_place_sequence", "planning.place_sequence"),
    ):
        preview = catalog.get(node_id)
        assert preview.execution.owner_api == owner_api
        assert preview.blackboard_writes[0].value_type == "pick_planning_result"
        selected_object = next(
            parameter
            for parameter in preview.parameters
            if parameter.id == "selected_object_id"
        )
        assert (
            catalog.schema_registry.resolve(selected_object.schema).semantic_type
            == "scene_resource"
        )

    with pytest.raises(KeyError):
        catalog.get("motion.pick_object")
    with pytest.raises(KeyError):
        catalog.get("motion.place_object")

    with pytest.raises(KeyError):
        catalog.get("motion.invalidate_cached_plans")


@pytest.mark.parametrize(
    "api_version",
    ["manyforge.node_catalog.v0", "manyforge.node_catalog.v1"],
)
def test_old_catalog_apis_are_not_runtime_inputs(
    tmp_path: Path,
    api_version: str,
) -> None:
    path = _write_recomputed(
        tmp_path,
        lambda data: data.__setitem__("api_version", api_version),
    )

    with pytest.raises(
        CatalogValidationError,
        match="api_version must be 'manyforge.node_catalog.v4'",
    ):
        NodeCatalog(path)


def test_catalog_digest_is_computed_over_rfc8785_content(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    assert NodeCatalog(CATALOG_PATH).diagnostics == ()
    data = _catalog_data()
    data["entries"][0]["name"] = "Changed without digest"
    stale = data["catalog_digest"]
    payload = dict(data)
    payload.pop("catalog_digest")
    computed = "sha256:" + hashlib.sha256(rfc8785.dumps(payload)).hexdigest()
    # The frozen-packet pin (if still present) is a separate check.
    monkeypatch.setattr(
        catalog_module, "EXPECTED_BUILTIN_CATALOG_DIGEST", computed, raising=False
    )
    path = tmp_path / "catalog.yaml"
    path.write_text(json.dumps(data), encoding="utf-8")

    catalog = NodeCatalog(path)

    assert catalog.catalog_digest == computed != stale
    assert catalog.raw_data["catalog_digest"] == computed
    assert [row["code"] for row in catalog.diagnostics] == ["edited_outside_manyforge"]


def test_recomputed_packet_change_cannot_reuse_frozen_content_version(
    tmp_path: Path,
) -> None:
    path = _write_recomputed(
        tmp_path,
        lambda data: data["entries"][0].__setitem__(
            "name",
            "Semantically valid but not the frozen packet",
        ),
    )

    with pytest.raises(
        CatalogValidationError,
        match="does not match the frozen built-in",
    ):
        NodeCatalog(path)


def test_strict_loader_rejects_duplicate_keys(tmp_path: Path) -> None:
    path = tmp_path / "duplicate.yaml"
    path.write_text(
        "api_version: manyforge.node_catalog.v4\n" "api_version: manyforge.node_catalog.v4\n",
        encoding="utf-8",
    )

    with pytest.raises(CatalogValidationError, match="duplicate mapping key"):
        NodeCatalog(path)


def test_strict_loader_rejects_excessive_nesting(tmp_path: Path) -> None:
    path = tmp_path / "deep.yaml"
    path.write_text(("[" * 140) + "null" + ("]" * 140), encoding="utf-8")

    with pytest.raises(CatalogValidationError, match="nesting exceeds"):
        NodeCatalog(path)


def test_recomputed_catalog_cannot_add_runner_import_metadata(
    tmp_path: Path,
) -> None:
    def mutate(data: dict[str, object]) -> None:
        data["entries"][0]["runners"]["program_engine"]["module"] = "unsafe.module"

    path = _write_recomputed(tmp_path, mutate)
    with pytest.raises(CatalogValidationError, match="unknown fields.*module"):
        NodeCatalog(path)


def test_distinct_nodes_may_share_one_registered_implementation(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    def mutate(data: dict[str, object]) -> None:
        data["entries"][1]["runners"]["program_engine"]["implementation_id"] = data["entries"][0][
            "runners"
        ]["program_engine"]["implementation_id"]

    path = _write_recomputed(tmp_path, mutate)
    digest = json.loads(path.read_text(encoding="utf-8"))["catalog_digest"]
    monkeypatch.setattr(
        catalog_module,
        "EXPECTED_BUILTIN_CATALOG_DIGEST",
        digest,
    )
    catalog = NodeCatalog(path)
    registry = build_node_registry(catalog)
    node_ids = [
        entry["id"] for entry in json.loads(path.read_text(encoding="utf-8"))["entries"][:2]
    ]

    assert (
        registry.record(node_ids[0]).implementation_id
        == registry.record(node_ids[1]).implementation_id
    )


def test_recomputed_catalog_rejects_wrong_capability_scope(
    tmp_path: Path,
) -> None:
    def mutate(data: dict[str, object]) -> None:
        move = next(entry for entry in data["entries"] if entry["id"] == "motion.move_to_pose")
        move["required_capabilities"][0]["scope"] = "cell_global"
        move["required_capabilities"][0].pop("target_parameter")

    path = _write_recomputed(tmp_path, mutate)
    with pytest.raises(CatalogValidationError, match="scope must be 'target_binding'"):
        NodeCatalog(path)


def test_recomputed_catalog_rejects_effectful_non_target_requirement(
    tmp_path: Path,
) -> None:
    def mutate(data: dict[str, object]) -> None:
        move = next(entry for entry in data["entries"] if entry["id"] == "motion.move_to_pose")
        collision = next(
            requirement
            for requirement in move["required_capabilities"]
            if requirement["capability_id"] == "collision.query.pre_execution"
        )
        collision["effectful"] = True

    path = _write_recomputed(tmp_path, mutate)
    with pytest.raises(CatalogValidationError, match="valid only for target_binding"):
        NodeCatalog(path)


def test_recomputed_catalog_rejects_source_joint_without_one_target_scope(
    tmp_path: Path,
) -> None:
    def mutate(data: dict[str, object]) -> None:
        move = next(
            entry for entry in data["entries"] if entry["id"] == "motion.move_to_joint_target"
        )
        target = next(
            parameter for parameter in move["parameters"] if parameter["id"] == "target"
        )
        target["schema"] = {"type": "string"}
        # Frame roles are scoped by target_role; unscope them so this
        # mutation reaches the source_joint rule under test.
        for parameter in move["parameters"]:
            parameter.get("schema", {}).pop("semantic_scope_parameter", None)

    path = _write_recomputed(tmp_path, mutate)
    with pytest.raises(
        CatalogValidationError,
        match="source_joint semantics require exactly one target_role parameter",
    ):
        NodeCatalog(path)


def test_recomputed_catalog_rejects_runtime_identity_parameter(
    tmp_path: Path,
) -> None:
    def mutate(data: dict[str, object]) -> None:
        timer = next(entry for entry in data["entries"] if entry["id"] == "timer")
        timer["parameters"][0]["id"] = "controller_name"

    path = _write_recomputed(tmp_path, mutate)
    with pytest.raises(
        CatalogValidationError,
        match="forbidden runtime identity",
    ):
        NodeCatalog(path)


def test_cancellable_leaves_declare_interrupted_and_others_never_do() -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    leaves = [entry for entry in catalog.entries if entry.kind == "leaf"]

    assert leaves
    for entry in leaves:
        # Every leaf can fail; the timer only when duration_s is unresolvable.
        expected = {"success", "failure"} | (
            {"interrupted"} if entry.execution.cancellable else set()
        )
        assert set(entry.outcomes) == expected, entry.id
    assert catalog.get("gripper.wait_for_status").outcomes["interrupted"] == "cancelled"
    assert dict(catalog.get("timer").outcomes) == {
        "success": "elapsed",
        "failure": "input_unavailable",
        "interrupted": "cancelled",
    }


def test_recomputed_catalog_requires_a_leaf_success_outcome(tmp_path: Path) -> None:
    def mutate(data: dict[str, object]) -> None:
        entry = next(row for row in data["entries"] if row["id"] == "timer")
        entry["outcomes"] = {"failure": "timer_failed", "interrupted": "cancelled"}

    path = _write_recomputed(tmp_path, mutate)
    with pytest.raises(
        CatalogValidationError,
        match=r"outcomes is missing required fields \['success'\]",
    ):
        NodeCatalog(path)


@pytest.mark.parametrize("node_id", ["gripper.wait_for_status", "timer"])
@pytest.mark.parametrize("mutation", ["omit_interrupted", "omit_outcomes"])
def test_recomputed_catalog_rejects_cancellable_leaf_without_interrupted(
    tmp_path: Path, node_id: str, mutation: str
) -> None:
    def mutate(data: dict[str, object]) -> None:
        entry = next(row for row in data["entries"] if row["id"] == node_id)
        if mutation == "omit_outcomes":
            entry.pop("outcomes")
        else:
            entry["outcomes"].pop("interrupted")

    path = _write_recomputed(tmp_path, mutate)
    with pytest.raises(
        CatalogValidationError,
        match=r"outcomes is missing required fields \[.*'interrupted'.*\]",
    ):
        NodeCatalog(path)


def test_recomputed_catalog_rejects_interrupted_on_non_cancellable_leaf(
    tmp_path: Path,
) -> None:
    def mutate(data: dict[str, object]) -> None:
        entry = next(row for row in data["entries"] if row["id"] == "gripper.check_status")
        assert entry["execution"]["cancellable"] is False
        entry["outcomes"]["interrupted"] = "cancelled"

    path = _write_recomputed(tmp_path, mutate)
    with pytest.raises(
        CatalogValidationError,
        match=r"outcomes has unknown fields \['interrupted'\]",
    ):
        NodeCatalog(path)


def test_recomputed_catalog_rejects_authoring_schema_as_persisted_parameter(
    tmp_path: Path,
) -> None:
    def mutate(data: dict[str, object]) -> None:
        timer = next(entry for entry in data["entries"] if entry["id"] == "timer")
        timer["parameters"][0].pop("schema")
        timer["parameters"][0]["schema_ref"] = "#/schema_types/pose_authoring_input"

    path = _write_recomputed(tmp_path, mutate)
    with pytest.raises(CatalogValidationError, match="authoring-only schema"):
        NodeCatalog(path)


def test_recomputed_catalog_rejects_blackboard_control_protocol(
    tmp_path: Path,
) -> None:
    def mutate(data: dict[str, object]) -> None:
        getter = next(entry for entry in data["entries"] if entry["id"] == "io.get_input")
        next(row for row in getter["parameters"] if row["id"] == "output_key")["id"] = "stop_requested"
        getter["blackboard"]["writes"][0]["key_parameter"] = "stop_requested"

    path = _write_recomputed(tmp_path, mutate)
    with pytest.raises(
        CatalogValidationError,
        match="forbidden execution-control blackboard protocol",
    ):
        NodeCatalog(path)


def test_legacy_catalog_model_fields_are_removed() -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    parameter = catalog.get("timer").parameters[0]

    assert not hasattr(catalog, "version")
    assert not hasattr(parameter, "name")
    assert not hasattr(parameter, "type")
    assert not hasattr(parameter, "enum_values")
    assert not hasattr(catalog.get("timer"), "runtime_injections")


def test_parsed_schema_maps_are_deeply_read_only() -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    stored_pose = catalog.schema_registry.types["stored_pose"]

    with pytest.raises(TypeError):
        catalog.schema_registry.types["forged"] = stored_pose  # type: ignore[index]
    with pytest.raises(TypeError):
        stored_pose.properties["forged"] = stored_pose  # type: ignore[index]

    shape = catalog.schema_registry.types["shape"]
    box_dimensions = shape.properties["box_dimensions_m"]
    with pytest.raises(TypeError):
        box_dimensions.required_when["type"] = "mesh"  # type: ignore[index]

    timer = catalog.get("timer")
    with pytest.raises(TypeError):
        timer.outcomes["success"] = "forged"  # type: ignore[index]


def test_nested_parameter_defaults_are_transitively_read_only(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    def mutate(data: dict[str, object]) -> None:
        add = next(entry for entry in data["entries"] if entry["id"] == "scene.add_object")
        shape = next(parameter for parameter in add["parameters"] if parameter["id"] == "shape")
        shape["default"] = {
            "type": "box",
            "box_dimensions_m": [1.0, 2.0, 3.0],
        }

    path = _write_recomputed(tmp_path, mutate)
    digest = json.loads(path.read_text(encoding="utf-8"))["catalog_digest"]
    monkeypatch.setattr(
        catalog_module,
        "EXPECTED_BUILTIN_CATALOG_DIGEST",
        digest,
    )
    catalog = NodeCatalog(path)
    default = next(
        parameter.default
        for parameter in catalog.get("scene.add_object").parameters
        if parameter.id == "shape"
    )

    with pytest.raises(TypeError):
        default["type"] = "sphere"
    with pytest.raises(TypeError):
        default["box_dimensions_m"][0] = 99.0


_COLLISION_RULE_NODES = {
    "motion.move_to_joint_target": "collision_rule",
    "motion.move_to_pose": "collision_rule",
    "motion.follow_cartesian_path": "collision_rule",
    "motion.move_until_signal": "collision_rule",
    "motion.probe_search": "collision_rule",
    "planning.plan_pick_sequence": "sequence_collision_rule",
    "planning.plan_place_sequence": "sequence_collision_rule",
}


def test_motion_and_sequence_nodes_take_optional_collision_rules() -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    registry = catalog.schema_registry
    for entry in catalog.entries:
        parameters = {row.id: row for row in entry.parameters}
        # The replaced contact and clearance parameters are gone everywhere.
        assert not {"clearance_m", "contact_policy_id", "contact_scene_resource_id"} & set(
            parameters
        )
        assert ("collision_rules" in parameters) is (entry.id in _COLLISION_RULE_NODES)
    for node_id, row_type in _COLLISION_RULE_NODES.items():
        rules = {row.id: row for row in catalog.get(node_id).parameters}["collision_rules"]
        assert rules.required is False
        assert rules.has_default is False
        schema = registry.resolve(rules.schema)
        assert schema.schema_type == "array"
        assert schema.max_items == 64
        assert registry.resolve(schema.items) is registry.types[row_type]
    selection = registry.types["collision_rule_selection"]
    assert set(registry.resolve(selection.properties["kind"]).enum_values) == {
        "component", "collision_body", "link", "attached_object", "scene_objects",
        "scene_object", "active_tcp_contact_bodies",
    }
    assert registry.resolve(selection.properties["scene_resource_id"]).semantic_type == (
        "scene_resource"
    )
    assert registry.resolve(selection.properties["blackboard_key"]).semantic_type == (
        "blackboard_key"
    )
    assert "leg" in registry.types["sequence_collision_rule"].required
    assert "leg" not in registry.types["collision_rule"].properties


def test_every_entry_parameter_and_schema_type_is_documented() -> None:
    """The catalog is the one documentation source (assistant, palette, docs).

    Self-evident schema-type properties may stay undescribed.
    """
    catalog = NodeCatalog(CATALOG_PATH)
    missing = [
        f"entries.{entry.id}" for entry in catalog.entries if not entry.description.strip()
    ]
    missing += [
        f"entries.{entry.id}.parameters.{parameter.id}"
        for entry in catalog.entries
        for parameter in entry.parameters
        if not parameter.description.strip()
    ]
    missing += [
        f"schema_types.{name}"
        for name, schema in catalog.schema_registry.types.items()
        if not schema.description.strip()
    ]
    assert missing == []


def test_parameter_and_schema_reference_descriptions_are_accepted(tmp_path: Path) -> None:
    def mutate(data: dict[str, object]) -> None:
        selector = data["schema_types"]["tcp_selector"]["properties"]["target"]
        selector["description"] = "Described reference property."

    catalog_module_digest = catalog_module.EXPECTED_BUILTIN_CATALOG_DIGEST
    path = _write_recomputed(tmp_path, mutate)
    computed = json.loads(path.read_text(encoding="utf-8"))["catalog_digest"]
    try:
        catalog_module.EXPECTED_BUILTIN_CATALOG_DIGEST = computed
        catalog = NodeCatalog(path)
    finally:
        catalog_module.EXPECTED_BUILTIN_CATALOG_DIGEST = catalog_module_digest
    target = catalog.schema_registry.types["tcp_selector"].properties["target"]
    assert target.description == "Described reference property."
    entry = catalog.get("motion.move_to_pose")
    assert all(parameter.description for parameter in entry.parameters)


def test_schema_defaults_match_the_pick_code_fallbacks() -> None:
    """Catalog defaults of the pick types are the values production_ports.py
    falls back to (_pick_synthesis, _phase_motion_payload)."""

    catalog = NodeCatalog(CATALOG_PATH)
    types = catalog.schema_registry.types
    defaults = {
        name: {
            field: schema.default
            for field, schema in types[name].properties.items()
            if schema.has_default
        }
        for name in ("pick_synthesis", "pick_motion_options")
    }
    assert defaults["pick_synthesis"] == {
        "base_tool_orientation_rpy_deg": [180.0, 0.0, 0.0],
        "translation_step_m": 0.01,
        "rotation_step_deg": 15.0,
        "force_vertical_pick": False,
        "maximum_candidate_count": 4096,
        "search_strategy": "first_feasible",
    }
    assert defaults["pick_motion_options"]["cache_mode"] == "disable"
    assert defaults["pick_motion_options"]["approach_velocity_scale"] == 0.35


def test_schema_default_must_satisfy_its_schema(tmp_path: Path) -> None:
    def mutate(data: dict[str, object]) -> None:
        data["schema_types"]["pick_motion_options"]["properties"]["cache_mode"]["default"] = "x"

    path = _write_recomputed(tmp_path, mutate)
    with pytest.raises(CatalogValidationError):
        NodeCatalog(path)


def test_set_outputs_binds_each_list_item_signal_as_target() -> None:
    entry = NodeCatalog(CATALOG_PATH).get("io.set_outputs")
    (requirement,) = entry.required_capabilities

    assert (requirement.capability_id, requirement.scope, requirement.effectful) == (
        "io.gpio.set_output", "target_binding", True,
    )
    assert (requirement.target_parameter, requirement.target_item_field) == ("outputs", "signal")
    first = {"component_id": "bank", "signal_name": "q0"}
    second = {"component_id": "bank", "signal_name": "q1"}
    assert requirement.selected_targets(
        [{"signal": first, "value": True}, {"signal": second, "value": False}]
    ) == (first, second)


def _set_outputs_requirement(data: dict[str, object]) -> dict[str, object]:
    entry = next(entry for entry in data["entries"] if entry["id"] == "io.set_outputs")
    return entry["required_capabilities"][0]


def test_recomputed_catalog_rejects_target_item_field_on_non_list_parameter(
    tmp_path: Path,
) -> None:
    def mutate(data: dict[str, object]) -> None:
        output = next(entry for entry in data["entries"] if entry["id"] == "io.set_output")
        output["required_capabilities"][0]["target_item_field"] = "signal"

    path = _write_recomputed(tmp_path, mutate)
    with pytest.raises(CatalogValidationError, match="list of objects"):
        NodeCatalog(path)


def test_recomputed_catalog_rejects_target_item_field_outside_target_binding(
    tmp_path: Path,
) -> None:
    def mutate(data: dict[str, object]) -> None:
        move = next(entry for entry in data["entries"] if entry["id"] == "motion.move_to_pose")
        collision = next(
            requirement
            for requirement in move["required_capabilities"]
            if requirement["capability_id"] == "collision.query.pre_execution"
        )
        collision["target_item_field"] = "signal"

    path = _write_recomputed(tmp_path, mutate)
    with pytest.raises(CatalogValidationError, match="requires target_binding"):
        NodeCatalog(path)


@pytest.mark.parametrize(
    ("field", "message"),
    [("value", "must select a target_role parameter"), ("missing", "required item field")],
)
def test_recomputed_catalog_rejects_target_item_field_that_is_not_a_target(
    tmp_path: Path, field: str, message: str
) -> None:
    def mutate(data: dict[str, object]) -> None:
        _set_outputs_requirement(data)["target_item_field"] = field

    path = _write_recomputed(tmp_path, mutate)
    with pytest.raises(CatalogValidationError, match=message):
        NodeCatalog(path)


def test_perception_nodes_follow_spec_410_section_4_12() -> None:
    """Content 5.2.0 (OD-459, OD-465 (1), OD-466 (2)/(5)): three perception
    leaves on the owner API perception.part_list, stop here only; the
    component is a target_reference whose target offers the target-binding
    capability perception.part_list; Observe parts' best effort is opt-in;
    Mark part failed takes no reason."""
    catalog = NodeCatalog(CATALOG_PATH)
    assert catalog.content_version == "5.3.0"
    expected = {
        "perception.observe_parts": (True, ("target", "outcome_key", "best_effort", "best_effort_budget_s")),
        "perception.select_next_part": (
            False,
            ("target", "part_key", "part_pose_key", "part_class_key", "part_score_key"),
        ),
        "perception.mark_part_failed": (False, ("target", "part_key")),
    }
    for node_id, (cancellable, parameter_ids) in expected.items():
        entry = catalog.get(node_id)
        assert entry.category == "perception"
        assert entry.execution.owner_api == "perception.part_list"
        assert entry.execution.awaits_result is True
        assert entry.execution.cancellable is cancellable
        assert entry.execution.timing_accepted == ("stop_here",)
        assert entry.execution.timing_default == "stop_here"
        assert [
            (r.capability_id, r.scope, r.target_parameter) for r in entry.required_capabilities
        ] == [("perception.part_list", "target_binding", "target")]
        assert tuple(parameter.id for parameter in entry.parameters) == parameter_ids
        target = next(parameter for parameter in entry.parameters if parameter.id == "target")
        assert target.required is True
        assert catalog.schema_registry.resolve(target.schema).semantic_type == "target_reference"

    observe = catalog.get("perception.observe_parts")
    best_effort = next(parameter for parameter in observe.parameters if parameter.id == "best_effort")
    assert best_effort.required is False and best_effort.has_default and best_effort.default is False
    budget = next(parameter for parameter in observe.parameters if parameter.id == "best_effort_budget_s")
    assert budget.required is False and not budget.has_default
    assert validate_value(budget.schema, 0.5, registry=catalog.schema_registry)
    assert validate_value(budget.schema, 600.5, registry=catalog.schema_registry)
    assert not validate_value(budget.schema, 1.5, registry=catalog.schema_registry)
    assert [(b.key_parameter, b.value_type) for b in observe.blackboard_writes] == [("outcome_key", "string")]

    select = catalog.get("perception.select_next_part")
    assert [(b.key_parameter, b.value_type) for b in select.blackboard_writes] == [
        ("part_key", "scene_resource"),
        ("part_pose_key", "stored_pose"),
        ("part_class_key", "string"),
        ("part_score_key", "float64"),
    ]
    mark = catalog.get("perception.mark_part_failed")
    assert [(b.key_parameter, b.value_type, b.missing_key) for b in mark.blackboard_reads] == [
        ("part_key", "scene_resource", "failure")
    ]
    assert mark.blackboard_writes == ()


@pytest.mark.parametrize("node_id", ["motion.move_to_pose", "motion.follow_cartesian_path"])
def test_relative_alignment_only_on_motion_bases(node_id: str) -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    registry = catalog.schema_registry
    parameters = {parameter.id: parameter.schema for parameter in catalog.get(node_id).parameters}
    for name in ("target_reference", "offset_reference"):
        def issues(choice):
            return validate_value(parameters[name], {
                "type": "cell_frame", "vertical_alignment": choice,
            }, registry=registry)

        assert not issues({"axis": "x", "mode": "slope_matched"})
        assert not issues({"axis": "y", "mode": "straight_down", "roll_deg": -5.0})
        assert issues({"axis": "z", "mode": "straight_down"})
        assert issues({"axis": "y", "mode": "straight_down", "roll_step_deg": 2.0})
        assert issues({"axis": "x"})
        assert issues(None)
    assert validate_value(registry.types["pose_frame_ref"], {
        "kind": "cell_frame", "vertical_alignment": {"axis": "x", "mode": "straight_down"},
    }, registry=registry)
