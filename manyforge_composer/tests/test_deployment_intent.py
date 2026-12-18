"""Focused contract tests for editable source-referenced Deployment intent."""

from __future__ import annotations

from pathlib import Path
import json

import pytest

from manyforge_composer.backend.deployment_intent import (
    DEPLOYMENT_INTENT_API_VERSION,
    DeploymentIntentError,
    iter_source_references,
    rebase_deployment_intent_sources,
    resolve_source_reference,
    unmounted_component_ids,
    validate_deployment_intent,
)
from manyforge_composer.backend.deployment_draft import (
    DeploymentDraftError,
    DeploymentDraftSession,
    validate_deployment_draft_document,
)


def test_deployment_intent_is_portable_and_rejects_authored_runtime_identity() -> None:
    intent = _intent()
    normalized = validate_deployment_intent(intent, source="test")
    assert "cell_id" not in normalized
    intent["cell_id"] = "foreign_runtime"
    with pytest.raises(DeploymentIntentError, match="cell_id"):
        validate_deployment_intent(intent, source="test")


def test_data_exchange_device_keeps_configuration_and_closes_lane_blocks() -> None:
    intent = _intent()
    references = list(iter_source_references(intent))
    description = {
        "interface": "manyforge.data_exchange.v1",
        "device": {"vendor": "Example", "model": "Echo", "adapter_version": "1.0.0"},
        "operations": [
            {"name": "echo", "stop": "atomic", "inputs": [], "outputs": [], "errors": []}
        ],
    }
    component = {
        "component_id": "inspection",
        "component_profile_id": "data_exchange_v0",
        "target_settings": {},
        "configuration": {
            "runtime_kind": "data_exchange",
            "runtime_configuration": {"description": description},
        },
        "lane": "isaac",
        "lanes": {
            "mock": {"mock_results": {"echo": [{"outcome": "completed", "outputs": {}}]}},
            "isaac": {"ros_namespace": "/inspection/echo"},
            "real": {"ros_namespace": "/inspection/device"},
        },
    }
    intent["components"].append(component)
    normalized = validate_deployment_intent(intent, source="test")
    assert component in normalized["components"]
    assert [ref for _path, ref, _ in iter_source_references(intent)] == [
        ref for _path, ref, _ in references
    ]
    component["lanes"]["isaac"]["mock_results"] = {}
    with pytest.raises(DeploymentIntentError, match="exactly one"):
        validate_deployment_intent(intent, source="test")
    del component["lanes"]["isaac"]
    with pytest.raises(DeploymentIntentError, match="missing isaac"):
        validate_deployment_intent(intent, source="test")
    component["active"] = False
    assert component in validate_deployment_intent(intent, source="test")["components"]


def test_mounted_child_omits_its_root_pose() -> None:
    # Merge 6 slice B: a tool mounted through an attachment row takes its
    # placement from the parent interface and carries no root pose.
    intent = _intent()
    intent["attachments"] = [{
        "parent": {"component_id": "robot_a", "interface": "flange"},
        "child": {"component_id": "robot_b", "interface": "mount"},
    }]
    child = next(row for row in intent["components"] if row["component_id"] == "robot_b")
    del child["root_pose_in_cell"]
    normalized = validate_deployment_intent(intent, source="test")
    rows = {row["component_id"]: row for row in normalized["components"]}
    assert "root_pose_in_cell" not in rows["robot_b"]
    assert "root_pose_in_cell" in rows["robot_a"]
    assert normalized["attachments"] == intent["attachments"]
    child["root_pose_in_cell"] = {"position_m": [0, 0, 0], "orientation_xyzw": [0, 0, 0, 1]}
    with pytest.raises(DeploymentIntentError, match="root_pose_in_cell"):
        validate_deployment_intent(intent, source="test")
    intent["attachments"] = []
    del child["root_pose_in_cell"]
    # Unattached without a root pose is unmounted (OD-366): the envelope
    # accepts it, the Draft only for a tool.
    assert unmounted_component_ids(validate_deployment_intent(intent, source="test")) == [
        "robot_b"]
    with pytest.raises(DeploymentDraftError, match="only a tool may be unmounted"):
        validate_deployment_draft_document(json.dumps(intent))
    child["component_profile_id"] = "manyforge.passive_tool"
    document = validate_deployment_draft_document(json.dumps(intent)).document
    assert "root_pose_in_cell" not in {
        row["component_id"]: row for row in document["components"]}["robot_b"]


def test_custom_tcps_are_validated_and_sorted() -> None:
    # A component row's GUI-authored custom TCPs, in the
    # authoring pose shape; the compiler resolves parents and chaining.
    intent = _intent()
    robot = next(row for row in intent["components"] if row["component_id"] == "robot_a")
    robot["custom_tcps"] = [
        {"tcp_id": "probe", "parent_frame": "pen",
         "pose": {"position_m": [0.01, 0, 0], "orientation": {"xyzw": [0, 0, 0, 1]}}},
        {"tcp_id": "pen", "parent_frame": "flange",
         "pose": {"position_m": [0, 0, 0.12], "orientation": {"rpy_deg": [0, 0, 90]}}},
    ]
    normalized = validate_deployment_intent(intent, source="test")
    rows = {row["component_id"]: row for row in normalized["components"]}
    assert [row["tcp_id"] for row in rows["robot_a"]["custom_tcps"]] == ["pen", "probe"]
    assert rows["robot_a"]["custom_tcps"][0]["pose"] == {
        "position_m": [0.0, 0.0, 0.12], "orientation": {"rpy_deg": [0.0, 0.0, 90.0]}}
    assert "custom_tcps" not in rows["robot_b"]

    for bad, message in (
        ({"tcp_id": "pen", "parent_frame": "flange",
          "pose": {"position_m": [0, 0, 0], "orientation": {"xyzw": [0, 0, 0, 2]}}},
         "unit quaternion"),
        ({"tcp_id": "Pen", "parent_frame": "flange",
          "pose": {"position_m": [0, 0, 0], "orientation": {"rpy_deg": [0, 0, 0]}}},
         "portable identifier"),
        ({"tcp_id": "pen", "parent_frame": "flange", "offset": {},
          "pose": {"position_m": [0, 0, 0], "orientation": {"rpy_deg": [0, 0, 0]}}},
         "custom_tcps"),
        ({"tcp_id": "pen", "parent_frame": "flange",
          "pose": {"position_m": [0, 0, 0], "orientation_xyzw": [0, 0, 0, 1]}},
         "pose"),
    ):
        robot["custom_tcps"] = [bad]
        with pytest.raises(DeploymentIntentError, match=message):
            validate_deployment_intent(intent, source="test")
    pen = {"tcp_id": "pen", "parent_frame": "flange",
           "pose": {"position_m": [0, 0, 0], "orientation": {"rpy_deg": [0, 0, 0]}}}
    robot["custom_tcps"] = [pen, dict(pen)]
    with pytest.raises(DeploymentIntentError, match="custom_tcp_duplicate"):
        validate_deployment_intent(intent, source="test")


def test_custom_tcp_contact_bodies_are_optional_sorted_and_unique() -> None:
    intent = _intent()
    robot = next(row for row in intent["components"] if row["component_id"] == "robot_a")
    pose = {"position_m": [0, 0, 0.1], "orientation": {"rpy_deg": [0, 0, 0]}}
    robot["custom_tcps"] = [
        {"tcp_id": "pads", "parent_frame": "flange", "pose": pose,
         "contact_bodies": ["right_pad", "Left_Pad"]},
        {"tcp_id": "bare", "parent_frame": "flange", "pose": pose, "contact_bodies": []},
        {"tcp_id": "plain", "parent_frame": "flange", "pose": pose},
    ]
    rows = {
        row["tcp_id"]: row
        for row in next(
            row for row in validate_deployment_intent(intent, source="test")["components"]
            if row["component_id"] == "robot_a"
        )["custom_tcps"]
    }
    assert rows["pads"]["contact_bodies"] == ["Left_Pad", "right_pad"]
    # An empty list means no contact bodies; an absent key keeps the default.
    assert rows["bare"]["contact_bodies"] == []
    assert "contact_bodies" not in rows["plain"]

    for bad, message in (
        (["pad", "pad"], "repeats a collision body"),
        (["has space"], "collision body id"),
        ("pad", "bounded list"),
    ):
        robot["custom_tcps"] = [
            {"tcp_id": "pads", "parent_frame": "flange", "pose": pose, "contact_bodies": bad}
        ]
        with pytest.raises(DeploymentIntentError, match=message):
            validate_deployment_intent(intent, source="test")


def _rule(rule_id: str, **value: object) -> dict:
    return {
        "rule_id": rule_id,
        "a": [{"kind": "component", "component_id": "robot_a"}],
        "b": [{"kind": "scene_objects"}],
        **value,
    }


def test_collision_rules_start_with_the_first_rule_and_keep_their_order() -> None:
    intent = _intent()
    rules = [
        {"rule_id": "everything", "clearance_m": 0.002},
        _rule("wide", clearance_m=0.01),
        {
            "rule_id": "robots_apart",
            "a": [{"kind": "collision_body", "component_id": "robot_a",
                   "collision_body_id": "default_collision"},
                  {"kind": "link", "component_id": "robot_a", "link": "link5"}],
            "b": [{"kind": "component", "component_id": "robot_b"},
                  {"kind": "attached_object", "component_id": "robot_b"}],
            "contact": {"max_penetration_m": 0.001},
        },
        _rule("lift", release={"release_evidence_mode": "binary_contact"}),
    ]
    intent["collision_rules"] = rules
    assert validate_deployment_intent(intent, source="test")["collision_rules"] == rules


@pytest.mark.parametrize(("rules", "message"), [
    (None, "collision_rules"),
    ([], "starts with the row without selections"),
    ([_rule("wide", clearance_m=0.01)], "starts with the row without selections"),
    ([{"rule_id": "everything", "clearance_m": 0.001},
      {"rule_id": "second", "clearance_m": 0.002}], "second row without selections"),
    ([{"rule_id": "everything", "contact": {}}], "clearance only"),
    ([{"rule_id": "everything", "clearance_m": 0.051}], "clearance_m"),
    ([{"rule_id": "everything", "clearance_m": 0.001},
      _rule("everything", clearance_m=0.01)], "collision_rule_id_duplicate"),
    ([{"rule_id": "everything", "clearance_m": 0.001},
      {**_rule("tip", contact={}), "a": [{"kind": "active_tcp_contact_bodies"}]}],
     "move's rules only"),
    ([{"rule_id": "everything", "clearance_m": 0.001},
      {**_rule("part", contact={}),
       "b": [{"kind": "scene_object", "scene_resource_id": "part"}]}],
     "move's rules only"),
    ([{"rule_id": "everything", "clearance_m": 0.001},
      {**_rule("lift", contact={}), "leg": "retreat"}], "unknown fields"),
    ([{"rule_id": "everything", "clearance_m": 0.001},
      _rule("both", clearance_m=0.01, contact={})], "exactly one of"),
    ([{"rule_id": "everything", "clearance_m": 0.001},
      _rule("lift", release={"release_evidence_mode": "binary_contact",
                             "max_start_penetration_m": 0.01})],
     "binary_contact"),
])
def test_collision_rules_are_refused_by_shape(rules: object, message: str) -> None:
    intent = _intent()
    if rules is None:
        del intent["collision_rules"]
    else:
        intent["collision_rules"] = rules
    with pytest.raises(DeploymentIntentError, match=message):
        validate_deployment_intent(intent, source="test")


def test_an_older_intent_version_names_the_converter() -> None:
    # A v2 file has no collision_rules; the version is what the refusal names.
    intent = _intent()
    intent["api_version"] = "manyforge.deployment_intent.v2"
    del intent["collision_rules"]
    with pytest.raises(DeploymentIntentError, match="convert_scenario_od46.py"):
        validate_deployment_intent(intent, source="test")


def test_the_removed_compatibility_member_is_refused() -> None:
    # The hand-authored compatibility labels were removed: what a Program
    # needs is checked against the cell itself.
    intent = _intent()
    intent["compatibility"] = {"provides": [], "tags": ["cell"]}
    with pytest.raises(DeploymentIntentError, match="compatibility"):
        validate_deployment_intent(intent, source="test")


def test_default_tcp_and_primary_mount_pass_through() -> None:
    # A component's `default_tcp` pair and a mount's `primary` flag are
    # authored fields; the compiler checks them against the component types.
    intent = _intent()
    robot = next(row for row in intent["components"] if row["component_id"] == "robot_a")
    robot["default_tcp"] = {"command_target_id": "gripper", "frame_role_id": "tcp"}
    intent["attachments"] = [{
        "parent": {"component_id": "robot_a", "interface": "flange"},
        "child": {"component_id": "robot_b", "interface": "mount"},
        "primary": True,
    }]
    child = next(row for row in intent["components"] if row["component_id"] == "robot_b")
    del child["root_pose_in_cell"]
    normalized = validate_deployment_intent(intent, source="test")
    rows = {row["component_id"]: row for row in normalized["components"]}
    assert rows["robot_a"]["default_tcp"] == {
        "command_target_id": "gripper", "frame_role_id": "tcp"}
    assert "default_tcp" not in rows["robot_b"]
    assert normalized["attachments"][0]["primary"] is True

    for bad, message in (
        ({"command_target_id": "gripper"}, "frame_role_id"),
        ({"command_target_id": "gripper", "frame_role_id": "Tcp"}, "portable identifier"),
        ({"command_target_id": "gripper", "frame_role_id": "tcp", "x": 1}, "unexpected"),
    ):
        robot["default_tcp"] = bad
        with pytest.raises(DeploymentIntentError, match=message):
            validate_deployment_intent(intent, source="test")


def _intent() -> dict:
    return {
        "api_version": DEPLOYMENT_INTENT_API_VERSION,
        "components": [
            {
                "component_id": "robot_b",
                "component_profile_id": "lite6_native_v1",
                "model_source": {
                    "urdf": {"project_path": "../models/lite6/model.urdf"},
                    "srdf": {"external_path": "/opt/models/lite6/model.srdf"},
                    "package_roots": {
                        "manyforge_example_models": {
                            "project_path": "../models"
                        }
                    },
                },
                "root_pose_in_cell": {
                    "position_m": [1, 0, 0],
                    "orientation_xyzw": [0, 0, 0, 1],
                },
                "target_settings": {
                    "arm": {
                        "maximum_tcp_linear_speed_mps": 0.2,
                        "controlled_stop": {
                            "stop_mode": "soft_on_path",
                            "allow_natural_completion_on_short_path": True,
                            "jerk_limits_enabled": True,
                            "deceleration_time_s": 1.0,
                            "per_joint_limits": [
                                {
                                    "source_joint_name": "joint1",
                                    "max_deceleration_rad_s2": 4.0,
                                    "settle_velocity_threshold_rad_s": 0.01,
                                }
                            ],
                        },
                    }
                },
                "configuration": {},
            },
            {
                "component_id": "robot_a",
                "component_profile_id": "ur5e_native_v1",
                "model_source": {
                    "urdf": {"project_path": "../models/ur5e/model.urdf"},
                    "package_roots": {},
                },
                "root_pose_in_cell": {
                    "position_m": [0, 0, 0],
                    "orientation_xyzw": [0, 0, 0, 2],
                },
                "target_settings": {},
                "configuration": {"controller": "native"},
            },
        ],
        "attachments": [],
        "collision_rules": [{"rule_id": "everything", "clearance_m": 0.001}],
        "policies": {},
        "assistant_profile_id": None,
    }


def _stop_limits(value: dict) -> list:
    return value["components"][0]["target_settings"]["arm"]["controlled_stop"][
        "per_joint_limits"
    ]


def test_intent_keeps_authored_stop_limit_order() -> None:
    intent = _intent()
    _stop_limits(intent).insert(
        0,
        {
            "source_joint_name": "joint2",
            "max_deceleration_rad_s2": 2.0,
            "settle_velocity_threshold_rad_s": 0.02,
        },
    )

    normalized = validate_deployment_intent(intent, source="fixture")

    assert [
        row["source_joint_name"]
        for row in normalized["components"][1]["target_settings"]["arm"][
            "controlled_stop"
        ]["per_joint_limits"]
    ] == ["joint2", "joint1"]


def test_intent_is_closed_normalized_and_component_ordered() -> None:
    normalized = validate_deployment_intent(_intent(), source="fixture")

    assert [row["component_id"] for row in normalized["components"]] == [
        "robot_a",
        "robot_b",
    ]
    assert normalized["components"][1]["target_settings"]["arm"][
        "maximum_tcp_linear_speed_mps"
    ] == 0.2
    assert normalized["components"][0]["root_pose_in_cell"][
        "orientation_xyzw"
    ] == [0.0, 0.0, 0.0, 2.0]


def test_intent_keeps_the_attached_object_override() -> None:
    value = _intent()
    value["components"][0]["target_settings"]["arm"]["max_attached_objects"] = 2

    normalized = validate_deployment_intent(value, source="fixture")

    assert normalized["components"][1]["target_settings"]["arm"][
        "max_attached_objects"
    ] == 2


@pytest.mark.parametrize(
    "mutate, message",
    [
        (lambda value: value.__setitem__("compiled_graph", {}), "unexpected field"),
        (
            lambda value: value["components"][0].__setitem__(
                "component_id", "robot_a"
            ),
            "duplicate component_id",
        ),
        (
            lambda value: value["components"][0]["model_source"].__setitem__(
                "urdf", {"project_path": "/absolute/not/project-relative"}
            ),
            "project-relative",
        ),
        (
            lambda value: value["components"][0]["model_source"].__setitem__(
                "srdf", {"external_path": "relative/model.srdf"}
            ),
            "absolute path",
        ),
        (
            lambda value: value["components"][0]["target_settings"]["arm"].__setitem__(
                "maximum_tcp_linear_speed_mps", 0
            ),
            "positive and finite",
        ),
        (
            lambda value: value["components"][0]["target_settings"]["arm"].__setitem__(
                "max_attached_objects", 0
            ),
            "max_attached_objects must be an integer from 1 to 4096",
        ),
        (
            lambda value: _stop_limits(value).append(dict(_stop_limits(value)[0])),
            "duplicate source joint 'joint1'",
        ),
        (
            lambda value: _stop_limits(value)[0].pop("source_joint_name"),
            "missing source_joint_name",
        ),
        (
            lambda value: _stop_limits(value)[0].__setitem__("source_joint_name", " "),
            "source_joint_name must be bounded non-empty text",
        ),
    ],
)
def test_intent_rejects_generated_fields_aliases_and_invalid_values(
    mutate, message: str
) -> None:
    value = _intent()
    mutate(value)

    with pytest.raises(DeploymentIntentError, match=message):
        validate_deployment_intent(value, source="fixture")


def test_source_reference_inventory_is_exact_and_stable() -> None:
    rows = list(iter_source_references(_intent()))

    assert [(path[-1], directory) for path, _reference, directory in rows] == [
        ("urdf", False),
        ("urdf", False),
        ("srdf", False),
        ("manyforge_example_models", True),
    ]


def _parameter_file_intent() -> dict:
    value = _intent()
    value["components"][1]["model_source"] = {
        "parameters": {"project_path": "tool/probe.tool.yaml"}}
    return value


def test_a_parameter_file_replaces_urdf_srdf_and_package_roots(tmp_path: Path) -> None:
    # OD-352: `model_source.parameters` is a source reference of its own.
    normalized = validate_deployment_intent(_parameter_file_intent(), source="fixture")
    (row,) = [component for component in normalized["components"]
              if component["component_id"] == "robot_a"]
    assert row["model_source"] == {"parameters": {"project_path": "tool/probe.tool.yaml"}}
    rows = list(iter_source_references(_parameter_file_intent()))
    assert [(path[-1], directory) for path, _reference, directory in rows] == [
        ("parameters", False),
        ("urdf", False),
        ("srdf", False),
        ("manyforge_example_models", True),
    ]
    rebased = rebase_deployment_intent_sources(
        _parameter_file_intent(),
        source_project_root=tmp_path / "old" / "cell",
        destination_project_root=tmp_path / "new" / "cell",
    )
    (row,) = [component for component in rebased["components"]
              if component["component_id"] == "robot_a"]
    assert row["model_source"] == {
        "parameters": {"project_path": "../../old/cell/tool/probe.tool.yaml"}}


def test_inline_parameters_reference_no_file(tmp_path: Path) -> None:
    # OD-357: a Tool's parameters inline in its row; nothing to rebase.
    parameters = {"api_version": "manyforge.parametric_tool.v1", "kind": "tool",
                  "body": [], "chains": [], "tcps": [{"id": "tcp"}]}
    value = _intent()
    value["components"][1]["model_source"] = {"parameters": parameters}
    normalized = validate_deployment_intent(value, source="fixture")
    (row,) = [component for component in normalized["components"]
              if component["component_id"] == "robot_a"]
    assert row["model_source"] == {"parameters": parameters}
    rows = list(iter_source_references(value))
    assert "parameters" not in [path[-1] for path, _reference, _directory in rows]
    rebased = rebase_deployment_intent_sources(
        value,
        source_project_root=tmp_path / "old" / "cell",
        destination_project_root=tmp_path / "new" / "cell",
    )
    assert [component for component in rebased["components"]
            if component["component_id"] == "robot_a"][0]["model_source"] == {
                "parameters": parameters}


@pytest.mark.parametrize(
    "model_source",
    [
        {"parameters": {"project_path": "tool/probe.tool.yaml"}, "package_roots": {}},
        {"parameters": {"project_path": "tool/probe.tool.yaml"},
         "urdf": {"project_path": "tool/probe.urdf"}},
        {"parameters": {"path": "tool/probe.tool.yaml"}},
    ],
)
def test_a_parameter_file_row_names_nothing_else(model_source: dict) -> None:
    value = _intent()
    value["components"][1]["model_source"] = model_source
    with pytest.raises(DeploymentIntentError):
        validate_deployment_intent(value, source="fixture")


def test_save_as_rebases_only_project_references(tmp_path: Path) -> None:
    source = tmp_path / "old" / "cell"
    destination = tmp_path / "new" / "cell-copy"
    rebased = rebase_deployment_intent_sources(
        _intent(),
        source_project_root=source,
        destination_project_root=destination,
    )
    original_rows = list(iter_source_references(_intent()))
    rebased_rows = list(iter_source_references(rebased))

    for (_, original, _), (_, replacement, _) in zip(
        original_rows, rebased_rows, strict=True
    ):
        assert resolve_source_reference(
            original, project_root=source
        ) == resolve_source_reference(replacement, project_root=destination)
    assert rebased["components"][1]["model_source"]["srdf"] == {
        "external_path": "/opt/models/lite6/model.srdf"
    }


def test_draft_session_owns_intent_without_inventing_compiled_revisions() -> None:
    session = DeploymentDraftSession()
    initial = session.retained_state()
    prepared = session.preview_source(json.dumps(_intent()))

    session.commit_open(
        prepared,
        "/tmp/cell/deployment.yaml",
        draft_id=initial["draft_id"],
        expected_revision=initial["draft_revision"],
        confirm_discard=False,
    )

    snapshot = session.snapshot()
    assert snapshot["draft"]["document"] == validate_deployment_intent(
        _intent(), source="fixture"
    )
    assert snapshot["draft"]["deploymentRevision"] is None
    assert snapshot["draft"]["graphRevision"] is None
    assert snapshot["draft"]["differsFromSaved"] is False


def test_draft_session_edits_intent_target_setting_and_round_trips_state() -> None:
    session = DeploymentDraftSession()
    initial = session.retained_state()
    opened = session.preview_source(json.dumps(_intent()))
    session.commit_open(
        opened,
        "/tmp/cell/deployment.yaml",
        draft_id=initial["draft_id"],
        expected_revision=initial["draft_revision"],
        confirm_discard=False,
    )
    current = session.retained_state()
    edited = session.preview_motion_target_limit_update(
        controllable_component_id="robot_b",
        command_target_id="arm",
        maximum_tcp_linear_speed_mps=0.4,
        draft_id=current["draft_id"],
        expected_revision=current["draft_revision"],
    )
    session.commit_compiled(
        edited,
        draft_id=current["draft_id"],
        expected_revision=current["draft_revision"],
    )

    retained = session.retained_state()
    restored = DeploymentDraftSession()
    restored.restore_retained_state(retained)
    document = restored.snapshot()["draft"]["document"]
    assert document["components"][1]["target_settings"]["arm"][
        "maximum_tcp_linear_speed_mps"
    ] == 0.4
    assert restored.retained_state() == retained


@pytest.mark.parametrize("stop_mode", ["spring_back_hold", "spring_back_fast"])
def test_draft_session_edits_one_authored_stop_profile_by_target(stop_mode: str) -> None:
    session = DeploymentDraftSession()
    initial = session.retained_state()
    opened = session.preview_source(json.dumps(_intent()))
    session.commit_open(
        opened,
        "/tmp/cell/deployment.yaml",
        draft_id=initial["draft_id"],
        expected_revision=initial["draft_revision"],
        confirm_discard=False,
    )
    current = session.retained_state()
    stop_profile = {
        "stop_mode": stop_mode,
        "allow_natural_completion_on_short_path": False,
        "jerk_limits_enabled": False,
        "deceleration_time_s": 1.25,
        "max_stop_time_s": 3.0,
        "per_resource_limits": [
            {
                "resource_id": "joint1",
                "max_deceleration": {
                    "coordinate_kind": "angular_rad_s2",
                    "value": 3.5,
                },
                "settle_velocity_threshold": {
                    "coordinate_kind": "angular_rad_s",
                    "value": 0.02,
                },
            }
        ],
    }
    edited = session.preview_controlled_stop_update(
        stop_profile,
        controllable_component_id="robot_b",
        command_target_id="arm",
        draft_id=current["draft_id"],
        expected_revision=current["draft_revision"],
    )

    stop = edited.document["components"][1]["target_settings"]["arm"][
        "controlled_stop"
    ]
    assert stop["stop_mode"] == stop_mode
    assert stop["per_joint_limits"] == [
        {
            "source_joint_name": "joint1",
            "max_deceleration_rad_s2": 3.5,
            "settle_velocity_threshold_rad_s": 0.02,
        }
    ]
    # The robot's own explicit maximum Stop time lives in its profile.
    assert stop["max_stop_time_s"] == 3.0
    assert "timing" not in stop
    # A maximum shorter than the deceleration is the robot's own choice,
    # not an Apply-time refusal.
    shorter = session.preview_controlled_stop_update(
        {**stop_profile, "deceleration_time_s": 1.1, "max_stop_time_s": 0.5},
        controllable_component_id="robot_b",
        command_target_id="arm",
        draft_id=current["draft_id"],
        expected_revision=current["draft_revision"],
    )
    shorter_stop = shorter.document["components"][1]["target_settings"]["arm"][
        "controlled_stop"
    ]
    assert shorter_stop["deceleration_time_s"] == 1.1
    assert shorter_stop["max_stop_time_s"] == 0.5


def test_frame_prefix_has_empty_default_and_preserves_authored_literal() -> None:
    intent = _intent()
    normalized = validate_deployment_intent(intent, source="test")
    assert all(component["frame_prefix"] == "" for component in normalized["components"])
    intent["components"][0]["frame_prefix"] = "second/"
    normalized = validate_deployment_intent(intent, source="test")
    assert next(component for component in normalized["components"] if component["component_id"] == "robot_b")["frame_prefix"] == "second/"
    intent["components"][0]["frame_prefix"] = 1
    with pytest.raises(DeploymentIntentError, match="frame_prefix must be a string"):
        validate_deployment_intent(intent, source="test")


@pytest.mark.parametrize("prefix", ["", "second/", "Robot_2/nested/", "0/", "_/", "robot//"])
def test_frame_prefix_preserves_valid_custom_text(prefix: str) -> None:
    intent = _intent()
    intent["components"][0]["frame_prefix"] = prefix
    normalized = validate_deployment_intent(intent, source="test")
    assert next(component for component in normalized["components"]
                if component["component_id"] == "robot_b")["frame_prefix"] == prefix


@pytest.mark.parametrize("prefix", [
    "literal prefix/", "/robot/", "/", "robot", "robot-b/", "robot.b/",
    "röbot/", "robot/\n", "robot\\/",
])
def test_frame_prefix_refuses_invalid_format_with_reason(prefix: str) -> None:
    intent = _intent()
    intent["components"][0]["frame_prefix"] = prefix
    with pytest.raises(DeploymentIntentError, match="frame_prefix must be empty or use only ASCII letters"):
        validate_deployment_intent(intent, source="test")


def _io_device() -> dict:
    return {
        "component_id": "station_io",
        "component_profile_id": "io_device_v0",
        "target_settings": {},
        "configuration": {
            "runtime_kind": "io_provider",
            "runtime_configuration": {
                "io_provider_devices": [
                    {
                        "controllable_component_id": "station_io",
                    }
                ],
                "io_signals": [],
            },
        },
    }


def test_io_device_component_is_model_free_and_appendable() -> None:
    intent = _intent()
    session = DeploymentDraftSession()
    initial = session.retained_state()
    session.commit_open(
        session.preview_source(json.dumps(intent)),
        "/tmp/cell/deployment.yaml",
        draft_id=initial["draft_id"],
        expected_revision=initial["draft_revision"],
        confirm_discard=False,
    )
    state = session.retained_state()
    appended = session.preview_update(
        ["components"],
        _io_device(),
        "append",
        draft_id=state["draft_id"],
        expected_revision=state["draft_revision"],
    )
    rows = {row["component_id"]: row for row in appended.document["components"]}
    assert rows["station_io"] == _io_device()
    for forbidden in ("model_source", "root_pose_in_cell", "frame_prefix"):
        assert forbidden not in rows["station_io"]
    # The device contributes no source reference.
    with_device = json.loads(json.dumps(intent))
    with_device["components"].append(_io_device())
    assert list(iter_source_references(with_device)) == list(
        iter_source_references(intent)
    )


@pytest.mark.parametrize(
    ("mutate", "message"),
    [
        (lambda row: row.update(model_source={}), "model_source"),
        (lambda row: row.update(root_pose_in_cell={}), "root_pose_in_cell"),
        (lambda row: row.update(frame_prefix="io/"), "frame_prefix"),
        (lambda row: row.update(default_fault_stop_profile={}), "default_fault_stop_profile"),
        (lambda row: row.update(target_settings={"io": {}}), "target_settings"),
        (lambda row: row.update(component_id="Station"), "component_id"),
    ],
)
def test_io_device_component_refuses_physical_fields(mutate, message: str) -> None:
    intent = _intent()
    device = _io_device()
    mutate(device)
    intent["components"].append(device)
    with pytest.raises(DeploymentIntentError, match=message):
        validate_deployment_intent(intent, source="test")


def test_io_device_component_id_stays_unique() -> None:
    intent = _intent()
    device = _io_device()
    device["component_id"] = intent["components"][0]["component_id"]
    intent["components"].append(device)
    with pytest.raises(DeploymentIntentError, match="duplicate component_id"):
        validate_deployment_intent(intent, source="test")


def test_io_device_component_has_no_model_source_closure(tmp_path: Path) -> None:
    from manyforge_behavior.model_source_capture import (
        ModelSourceCaptureError,
        capture_deployment_model_sources,
    )
    from manyforge_behavior.project_paths import ProjectPathRule

    closure = capture_deployment_model_sources(
        {"components": [_io_device()]}, project_root=tmp_path,
        paths=ProjectPathRule([tmp_path]),
    )
    assert closure["components"] == []
    with pytest.raises(ModelSourceCaptureError):
        capture_deployment_model_sources(
            {"components": [_io_device(), _io_device()]}, project_root=tmp_path,
            paths=ProjectPathRule([tmp_path]),
        )


def _pose_source() -> dict:
    return {
        "component_id": "isaac_scene_objects",
        "component_profile_id": "pose_source_v0",
        "target_settings": {},
        "configuration": {
            "runtime_kind": "pose_source",
            "runtime_configuration": {
                "stream_budget_ns": 1_000_000_000,
                "simulation": {
                    "poll_period_ms": 250,
                    "source_coordinate_frame_id": "universe",
                    "target_frame_id": "universe",
                },
            },
        },
    }


def test_pose_source_component_is_model_free_and_preserved() -> None:
    intent = _intent()
    intent["components"].append(_pose_source())
    normalized = validate_deployment_intent(intent, source="test")
    rows = {row["component_id"]: row for row in normalized["components"]}
    assert rows["isaac_scene_objects"] == _pose_source()
    # It contributes no source reference (normalization sorts components, so
    # compare the references without their component index).
    assert [ref for _, ref, _ in iter_source_references(intent)] == [
        ref for _, ref, _ in iter_source_references(_intent())
    ]


@pytest.mark.parametrize(
    ("mutate", "message"),
    [
        (lambda row: row.update(model_source={}), "model_source"),
        (lambda row: row.update(root_pose_in_cell={}), "root_pose_in_cell"),
        (lambda row: row.update(frame_prefix="poses/"), "frame_prefix"),
        (lambda row: row.update(target_settings={"poses": {}}), "target_settings"),
    ],
)
def test_pose_source_component_refuses_physical_fields(mutate, message: str) -> None:
    intent = _intent()
    pose_source = _pose_source()
    mutate(pose_source)
    intent["components"].append(pose_source)
    with pytest.raises(DeploymentIntentError, match=message):
        validate_deployment_intent(intent, source="test")


def _ai_model() -> dict:
    return {
        "component_id": "assistant_model",
        "component_profile_id": "ai_model_v0",
        "target_settings": {},
        "configuration": {
            "runtime_kind": "ai_model",
            "runtime_configuration": {
                "base_url": "http://127.0.0.1:8000/v1",
                "model": "gemma4-12b-it-gguf",
                "api_key_env": None,
            },
        },
    }


def test_ai_model_component_is_model_free_and_preserved() -> None:
    intent = _intent()
    intent["components"].append(_ai_model())
    normalized = validate_deployment_intent(intent, source="test")
    rows = {row["component_id"]: row for row in normalized["components"]}
    assert rows["assistant_model"] == _ai_model()
    assert [ref for _, ref, _ in iter_source_references(intent)] == [
        ref for _, ref, _ in iter_source_references(_intent())
    ]


def test_ai_model_component_refuses_model_source() -> None:
    intent = _intent()
    ai_model = _ai_model()
    ai_model["model_source"] = {}
    intent["components"].append(ai_model)
    with pytest.raises(DeploymentIntentError, match="model_source"):
        validate_deployment_intent(intent, source="test")


def test_assistant_model_components_round_trip_sorted() -> None:
    intent = _intent()
    intent["assistant_profile_id"] = "semantic_shape_selection"
    intent["assistant_model_components"] = {
        "selection_model": "selection_model",
        "assistant_model": "chat_model",
    }
    normalized = validate_deployment_intent(intent, source="test")
    assert list(normalized["assistant_model_components"].items()) == [
        ("assistant_model", "chat_model"),
        ("selection_model", "selection_model"),
    ]
    intent["assistant_model_components"] = {"assistant_model": "Not An Id"}
    with pytest.raises(DeploymentIntentError, match="assistant_model_components"):
        validate_deployment_intent(intent, source="test")


def test_assistant_profile_aliases_come_from_the_maintained_profiles() -> None:
    from manyforge_composer.backend.routes_deployment_draft import (
        assistant_profile_aliases,
    )

    aliases = assistant_profile_aliases()
    assert aliases["schemaVersion"] == "manyforge.composer_assistant_profile_aliases.v2"
    profiles = {row["profileId"]: row for row in aliases["profiles"]}
    # The chat alias is bound by the assistant component's row, never listed.
    assert profiles["assistant_scene_authoring"] == {
        "profileId": "assistant_scene_authoring",
        "chat": True,
        "modelEndpointAliases": [],
    }
    assert profiles["semantic_shape_selection"]["chat"] is True
    assert profiles["semantic_shape_selection"]["modelEndpointAliases"] == ["selection_model"]
    assert profiles["vision_bin_selection"]["chat"] is False
    assert profiles["vision_bin_selection"]["modelEndpointAliases"] == ["vision_model"]


def test_an_assistant_row_is_a_lane_free_component() -> None:
    intent = _intent()
    row = {
        "component_id": "assistant",
        "component_profile_id": "manyforge.assistant",
        "target_settings": {},
        "configuration": {
            "runtime_kind": "assistant",
            "runtime_configuration": {
                "model_component_id": "assistant_model",
                "assistant_profile_id": "assistant_scene_authoring",
            },
            "lifecycle_command_timeout_s": 20.0,
        },
    }
    intent["components"].append(row)
    normalized = validate_deployment_intent(intent, source="test")
    assert next(
        component for component in normalized["components"]
        if component["component_id"] == "assistant"
    ) == row
    intent["components"][-1] = {**row, "target_settings": {"arm": {}}}
    with pytest.raises(DeploymentIntentError, match="must be empty for a lane-free component"):
        validate_deployment_intent(intent, source="test")
    intent["components"][-1] = {**row, "lane": "mock"}
    with pytest.raises(DeploymentIntentError):
        validate_deployment_intent(intent, source="test")


def test_a_simulator_row_names_its_lane_and_has_no_settings() -> None:
    """OD-427: the simulator component (Isaac Sim) names the lane it
    simulates; its model's lane row is its whole configuration."""
    intent = _intent()
    row = {
        "component_id": "isaac_sim",
        "component_profile_id": "nvidia.isaac_sim",
        "lane": "isaac",
        "target_settings": {},
        "configuration": {"runtime_kind": "simulator", "runtime_configuration": {}},
    }
    intent["components"].append(row)
    normalized = validate_deployment_intent(intent, source="test")
    assert next(
        component for component in normalized["components"]
        if component["component_id"] == "isaac_sim"
    ) == row
    for invalid, message in (
        ({**row, "configuration": {"runtime_kind": "simulator",
                                   "runtime_configuration": {"response_timeout_s": 1.0}}},
         "runtime_configuration must be empty for a simulator"),
        ({**row, "target_settings": {"arm": {}}}, "target_settings must be empty for a simulator"),
        ({key: value for key, value in row.items() if key != "lane"}, "lane"),
    ):
        intent["components"][-1] = invalid
        with pytest.raises(DeploymentIntentError, match=message):
            validate_deployment_intent(intent, source="test")


def test_a_perception_row_names_its_lane_and_its_workpiece_path_is_rebased(
    tmp_path: Path,
) -> None:
    """OD-460: a perception component names its lane; its runtime
    configuration is the compiler's (closed schema); Save as rebases its
    workpiece mesh paths like model sources."""
    intent = _intent()
    row = {
        "component_id": "bin_perception",
        "component_profile_id": "manyforge.perception",
        "lane": "mock",
        "target_settings": {},
        "configuration": {"runtime_kind": "perception", "runtime_configuration": {
            "max_instances": 4,
            "workpiece_model": {"meshes": [
                {"mesh_resource_uri": "meshes/part.obj"},
                {"mesh_resource_uri": "meshes/cap.obj"},
            ]},
        }},
    }
    intent["components"].append(row)
    normalized = validate_deployment_intent(intent, source="test")
    assert next(
        component for component in normalized["components"]
        if component["component_id"] == "bin_perception"
    ) == row
    source = tmp_path / "a" / "cell.scenario"
    destination = tmp_path / "b" / "deeper" / "cell.scenario"
    rebased = rebase_deployment_intent_sources(
        intent, source_project_root=source, destination_project_root=destination)
    [moved] = [c for c in rebased["components"] if c["component_id"] == "bin_perception"]
    assert moved["configuration"]["runtime_configuration"]["workpiece_model"] == {
        "meshes": [
            {"mesh_resource_uri": "../../../a/cell.scenario/meshes/part.obj"},
            {"mesh_resource_uri": "../../../a/cell.scenario/meshes/cap.obj"},
        ]}
    for invalid, message in (
        ({**row, "target_settings": {"arm": {}}},
         "target_settings must be empty for a perception component"),
        ({key: value for key, value in row.items() if key != "lane"}, "lane"),
        ({**row, "configuration": {"runtime_kind": "perception"}}, "runtime_configuration"),
    ):
        intent["components"][-1] = invalid
        with pytest.raises(DeploymentIntentError, match=message):
            validate_deployment_intent(intent, source="test")


def _with_fallbacks(primary: str, fallbacks: object) -> dict:
    intent = _intent()
    stop = intent["components"][0]["target_settings"]["arm"]["controlled_stop"]
    stop["stop_mode"] = primary
    stop["fallback_stop_modes"] = fallbacks
    return intent


def _normalized_stop(intent: dict) -> dict:
    normalized = validate_deployment_intent(intent, source="test")
    robot = next(
        row for row in normalized["components"] if row["component_id"] == "robot_b"
    )
    return robot["target_settings"]["arm"]["controlled_stop"]


@pytest.mark.parametrize(
    ("primary", "fallbacks"),
    [
        ("soft_on_path", ["spring_back_hold"]),
        ("soft_on_path", ["spring_back_fast"]),
        ("soft_on_path", ["spring_back_hold", "spring_back_fast"]),
        ("spring_back_hold", ["spring_back_fast"]),
    ],
)
def test_intent_accepts_ordered_fallback_stop_modes(primary, fallbacks) -> None:
    stop = _normalized_stop(_with_fallbacks(primary, fallbacks))
    assert stop["stop_mode"] == primary
    assert stop["fallback_stop_modes"] == fallbacks


@pytest.mark.parametrize("primary", ["soft_on_path", "spring_back_hold", "spring_back_fast"])
def test_intent_fallback_stop_modes_absent_or_empty_is_primary_then_hard(primary) -> None:
    absent = _intent()
    absent["components"][0]["target_settings"]["arm"]["controlled_stop"][
        "stop_mode"
    ] = primary
    assert "fallback_stop_modes" not in _normalized_stop(absent)
    # [] equals absent and is not emitted, so documents without fallbacks stay
    # byte-identical.
    assert "fallback_stop_modes" not in _normalized_stop(_with_fallbacks(primary, []))


@pytest.mark.parametrize(
    ("primary", "fallbacks", "message"),
    [
        ("spring_back_hold", ["soft_on_path"], "only list modes below"),
        ("spring_back_fast", ["spring_back_hold"], "only list modes below"),
        ("spring_back_hold", ["spring_back_hold"], "only list modes below"),
        ("spring_back_fast", ["spring_back_fast"], "only list modes below"),
        ("soft_on_path", ["spring_back_fast", "spring_back_hold"], "fixed order"),
        ("soft_on_path", ["spring_back_hold", "spring_back_hold"], "duplicate"),
        ("soft_on_path", ["hard_deceleration"], "always the final step"),
        ("soft_on_path", ["spring_back_hold", "hard_deceleration"], "always the final step"),
        ("soft_on_path", ["spring_back_slow"], "unknown Stop mode"),
        ("soft_on_path", [1], "unknown Stop mode"),
        ("soft_on_path", "spring_back_hold", "must be a list"),
        ("soft_on_path", None, "must be a list"),
    ],
)
def test_intent_rejects_invalid_fallback_stop_modes(primary, fallbacks, message) -> None:
    with pytest.raises(DeploymentIntentError, match="fallback_stop_modes") as error:
        validate_deployment_intent(_with_fallbacks(primary, fallbacks), source="test")
    assert message in str(error.value)


def _stop_update(stop_mode: str, **extra: object) -> dict:
    return {
        "stop_mode": stop_mode,
        "allow_natural_completion_on_short_path": False,
        "jerk_limits_enabled": False,
        "deceleration_time_s": 1.0,
        "per_resource_limits": [
            {
                "resource_id": "joint1",
                "max_deceleration": {"coordinate_kind": "angular_rad_s2", "value": 4.0},
                "settle_velocity_threshold": {
                    "coordinate_kind": "angular_rad_s",
                    "value": 0.01,
                },
            }
        ],
        **extra,
    }


def _opened_session() -> tuple[DeploymentDraftSession, dict]:
    session = DeploymentDraftSession()
    initial = session.retained_state()
    opened = session.preview_source(json.dumps(_intent()))
    session.commit_open(
        opened,
        "/tmp/cell/deployment.yaml",
        draft_id=initial["draft_id"],
        expected_revision=initial["draft_revision"],
        confirm_discard=False,
    )
    return session, session.retained_state()


def test_draft_stop_update_writes_validated_fallback_sequence() -> None:
    from manyforge_composer.backend.deployment_draft import DeploymentDraftError

    session, current = _opened_session()
    fence = {
        "controllable_component_id": "robot_b",
        "command_target_id": "arm",
        "draft_id": current["draft_id"],
        "expected_revision": current["draft_revision"],
    }

    def stop_of(edited) -> dict:
        return edited.document["components"][1]["target_settings"]["arm"][
            "controlled_stop"
        ]

    edited = session.preview_controlled_stop_update(
        _stop_update(
            "soft_on_path",
            fallback_stop_modes=["spring_back_hold", "spring_back_fast"],
        ),
        **fence,
    )
    assert stop_of(edited)["fallback_stop_modes"] == [
        "spring_back_hold",
        "spring_back_fast",
    ]
    cleared = session.preview_controlled_stop_update(
        _stop_update("soft_on_path", fallback_stop_modes=[]), **fence
    )
    assert "fallback_stop_modes" not in stop_of(cleared)
    # A profile without the field keeps today's behaviour: primary, then hard.
    plain = session.preview_controlled_stop_update(_stop_update("soft_on_path"), **fence)
    assert "fallback_stop_modes" not in stop_of(plain)
    # A primary change must prune entries no longer below it (the GUI does);
    # the backend refuses a stale list with a clear reason.
    with pytest.raises(DeploymentDraftError, match="only list modes below") as error:
        session.preview_controlled_stop_update(
            _stop_update(
                "spring_back_hold",
                fallback_stop_modes=["spring_back_hold", "spring_back_fast"],
            ),
            **fence,
        )
    assert error.value.code == "deployment_controlled_stop_invalid"


def test_recorded_fallbacks_read_the_list_and_refuse_the_deleted_field() -> None:
    from manyforge_composer.backend.stop_fallback_sequence import (
        fallback_candidates,
        recorded_fallback_stop_modes,
    )

    assert recorded_fallback_stop_modes({"stop_mode": "soft_on_path"}) == []
    assert recorded_fallback_stop_modes(None) == []
    assert recorded_fallback_stop_modes(
        {"stop_mode": "soft_on_path", "fallback_stop_modes": ["spring_back_fast"]}
    ) == ["spring_back_fast"]
    # The deleted field is refused, not converted, alone or with the list.
    deleted = {
        "stop_mode": "soft_on_path",
        "recoverable_substitution_mode": "spring_back_hold",
    }
    for parameters in (
        deleted,
        {**deleted, "stop_mode": "spring_back_hold"},
        {**deleted, "fallback_stop_modes": []},
    ):
        with pytest.raises(ValueError, match="recoverable_substitution_mode"):
            recorded_fallback_stop_modes(parameters)
    assert fallback_candidates("soft_on_path") == ("spring_back_hold", "spring_back_fast")
    assert fallback_candidates("spring_back_hold") == ("spring_back_fast",)
    assert fallback_candidates("spring_back_fast") == ()
    assert fallback_candidates("hard_deceleration") == ()


# --- robot controllers: owner and member rows ---------------------------


def _robot_controller_intent() -> dict:
    """`robot_b` becomes the arm member of owner `cell_arm`, plus I/O members."""
    intent = _intent()
    arm = intent["components"][0]
    arm.pop("lane", None)
    arm.update(owner="cell_arm", role="arm")
    intent["components"] += [
        {
            "component_id": "cell_arm",
            "component_profile_id": "ufactory.lite6_controller",
            "lane": "real",
            "configuration": {},
            "lanes": {"real": {"device_address_ref": "lite6_main"}},
        },
        {
            "component_id": "cell_arm_controller_io",
            "component_profile_id": "ufactory.lite6_controller_io",
            "owner": "cell_arm",
            "role": "controller_io",
        },
        {
            "component_id": "cell_arm_tool_io",
            "component_profile_id": "ufactory.lite6_tool_io",
            "owner": "cell_arm",
            "role": "tool_io",
            "active": False,
        },
    ]
    return intent


def test_robot_controller_rows_round_trip_and_keep_inactive_members() -> None:
    normalized = validate_deployment_intent(_robot_controller_intent(), source="test")
    rows = {row["component_id"]: row for row in normalized["components"]}
    assert rows["cell_arm"] == {
        "component_id": "cell_arm",
        "component_profile_id": "ufactory.lite6_controller",
        "lane": "real",
        "configuration": {},
        "lanes": {"real": {"device_address_ref": "lite6_main"}},
    }
    assert rows["robot_b"]["owner"] == "cell_arm" and rows["robot_b"]["role"] == "arm"
    assert "lane" not in rows["robot_b"] and "active" not in rows["robot_b"]
    assert rows["cell_arm_controller_io"] == {
        "component_id": "cell_arm_controller_io",
        "component_profile_id": "ufactory.lite6_controller_io",
        "owner": "cell_arm",
        "role": "controller_io",
    }
    # Inactive rows stay in the file; only the compiler leaves them out.
    assert rows["cell_arm_tool_io"]["active"] is False
    # Members without a model source add no source reference.
    assert [ref for _path, ref, _dir in iter_source_references(_robot_controller_intent())] == [
        ref for _path, ref, _dir in iter_source_references(_intent())
    ]


def test_lane_blocks_round_trip_on_active_and_inactive_lanes() -> None:
    intent = _robot_controller_intent()
    arm = intent["components"][0]
    arm["lanes"] = {
        "mock": {"initial_joint_positions_rad": [0.0, 0.1]},
        "isaac": {"initial_joint_positions_rad": [0.2, 0.3]},
        "real": {"stop_lead_in_anchor": "commanded", "controller_tcp_offset_sync": False},
    }
    owner = next(row for row in intent["components"] if row["component_id"] == "cell_arm")
    owner["lane"] = "mock"
    normalized = validate_deployment_intent(intent, source="test")
    rows = {row["component_id"]: row for row in normalized["components"]}
    assert rows[arm["component_id"]]["lanes"] == arm["lanes"]
    assert rows["cell_arm"]["lanes"] == owner["lanes"]


@pytest.mark.parametrize(("blocks", "message"), [
    (None, r"lanes must be an object"),
    ({"physical": {}}, r"lanes has unexpected field physical"),
    ({"mock": []}, r"lanes.mock must be an object"),
    ({"mock": {"device_address_ref": "site_key"}}, r"unexpected field device_address_ref"),
    ({"mock": {"initial_joint_positions_rad": [False]}}, r"must be a list of numbers"),
    ({"real": {"initial_joint_positions_rad": [0]}}, r"unexpected field initial_joint_positions_rad"),
    ({"real": {"controller_tcp_offset_sync": 1}}, r"must be a boolean"),
    ({"real": {"stop_lead_in_anchor": []}}, r"must be a string"),
    ({"real": {"device_address_ref": "site_key"}}, r"unexpected field device_address_ref"),
])
def test_lane_blocks_refuse_wrong_shapes_even_on_inactive_lanes(blocks, message) -> None:
    intent = _robot_controller_intent()
    intent["components"][0]["lanes"] = blocks
    with pytest.raises(DeploymentIntentError, match=message):
        validate_deployment_intent(intent, source="test")


def test_robot_controller_active_true_is_the_default() -> None:
    intent = _robot_controller_intent()
    intent["components"][-1]["active"] = True
    rows = {
        row["component_id"]: row
        for row in validate_deployment_intent(intent, source="test")["components"]
    }
    assert "active" not in rows["cell_arm_tool_io"]


@pytest.mark.parametrize(
    ("mutate", "message"),
    [
        (lambda rows: rows["cell_arm"].update(target_settings={}), "target_settings"),
        (lambda rows: rows["cell_arm"]["configuration"].update(address="10.0.0.1"),
         "address"),
        (lambda rows: rows["cell_arm"].pop("lane"), "missing lane"),
        (lambda rows: rows["cell_arm_controller_io"].update(io_signals=[]), "io_signals"),
        (lambda rows: rows["cell_arm_controller_io"].update(active="no"),
         "active must be a boolean"),
        (lambda rows: rows["robot_b"].update(lane="real"), "lane"),
        (lambda rows: rows["robot_b"].pop("role"), "missing role"),
    ],
)
def test_robot_controller_rows_are_closed(mutate, message: str) -> None:
    intent = _robot_controller_intent()
    mutate({row["component_id"]: row for row in intent["components"]})
    with pytest.raises(DeploymentIntentError, match=message):
        validate_deployment_intent(intent, source="test")


def _open_session(intent: dict) -> tuple[DeploymentDraftSession, dict]:
    session = DeploymentDraftSession()
    initial = session.retained_state()
    session.commit_open(
        session.preview_source(json.dumps(intent)),
        "/tmp/cell/deployment.yaml",
        draft_id=initial["draft_id"],
        expected_revision=initial["draft_revision"],
        confirm_discard=False,
    )
    return session, session.retained_state()


def test_draft_adds_a_robot_controller_and_toggles_a_member() -> None:
    controller = _robot_controller_intent()
    added = [row for row in controller["components"] if row["component_id"] != "robot_a"]
    intent = _intent()
    intent["components"] = [intent["components"][1]]  # robot_a only
    session, state = _open_session(intent)
    compiled = session.preview_component_addition(
        added, [], draft_id=state["draft_id"], expected_revision=state["draft_revision"]
    )
    ids = [row["component_id"] for row in compiled.document["components"]]
    assert ids == sorted(
        ["robot_a", "robot_b", "cell_arm", "cell_arm_controller_io", "cell_arm_tool_io"]
    )
    session.commit_compiled(
        compiled, draft_id=state["draft_id"], expected_revision=state["draft_revision"]
    )
    state = session.retained_state()
    index = ids.index("cell_arm_tool_io")
    toggled = session.preview_update(
        ["components", index, "active"], True, "set",
        draft_id=state["draft_id"], expected_revision=state["draft_revision"],
    )
    assert "active" not in toggled.document["components"][index]


def test_draft_removing_an_owner_removes_its_members() -> None:
    session, state = _open_session(_robot_controller_intent())
    ids = [row["component_id"] for row in session.snapshot()["draft"]["document"]["components"]]
    compiled = session.preview_update(
        ["components", ids.index("cell_arm")], None, "remove",
        draft_id=state["draft_id"], expected_revision=state["draft_revision"],
    )
    assert [row["component_id"] for row in compiled.document["components"]] == ["robot_a"]


def _sensor_intent(**changes: object) -> dict:
    row = {
        "component_id": "front_points",
        "component_profile_id": "manyforge.pointcloud_source",
        "target_settings": {},
        "configuration": {
            "runtime_kind": "sensor",
            "runtime_configuration": {"topic": "/front/points", "max_points": 1000},
        },
        **changes,
    }
    return {
        "api_version": DEPLOYMENT_INTENT_API_VERSION,
        "components": [row],
        "attachments": [],
        "collision_rules": [{"rule_id": "everything", "clearance_m": 0.001}],
        "policies": {},
    }


def test_sensor_row_keeps_its_model_and_settings() -> None:
    intent = _sensor_intent()
    assert validate_deployment_intent(intent, source="test")["components"] == intent["components"]


def test_sensor_row_keeps_its_lifecycle_time() -> None:
    intent = _sensor_intent(configuration={
        "runtime_kind": "sensor",
        "lifecycle_command_timeout_s": 20.0,
        "runtime_configuration": {"topic": "/front/points"},
    })
    assert validate_deployment_intent(intent, source="test")["components"] == intent["components"]


@pytest.mark.parametrize("changes", [
    {"lane": "isaac"},
    {"target_settings": {"arm": {}}},
    {"model_source": {}},
    {"configuration": {"runtime_kind": "sensor"}},
])
def test_sensor_row_refuses_a_lane_targets_models_and_missing_settings(changes: dict) -> None:
    intent = _sensor_intent(**changes)
    with pytest.raises(DeploymentIntentError):
        validate_deployment_intent(intent, source="test")


def test_an_io_member_keeps_its_mock_inputs_from_geometry() -> None:
    # OD-356: TI0 true on Mock while the carried tube presses into the endplate.
    from manyforge_composer.backend.deployment_intent import _validate_io_member

    row = {
        "component_id": "uf850_tool_io",
        "component_profile_id": "ufactory.uf850_tool_io",
        "owner": "uf850",
        "role": "tool_io",
    }
    inputs = [{
        "signal_name": "TI0",
        "geometric_contact": {
            "robot_component_id": "uf850_robot",
            "a": [{"kind": "attached_object", "component_id": "holder"}],
            "b": [{"kind": "scene_object", "scene_resource_id": "endplate"}],
            "trip_depth_m": 0.004,
            "release_depth_m": 0.003,
        },
    }]
    row["lanes"] = {"mock": {"mock_inputs": inputs}}
    assert _validate_io_member(row, "components[3]")["lanes"] == row["lanes"]
    for change, message in (
        ({"mock_inputs": [{"signal_name": "TI0"}]}, "geometric_contact"),
        ({"mock_inputs": inputs * 2}, "once per list"),
        ({"mock_inputs": [{**inputs[0], "geometric_contact": {
            **inputs[0]["geometric_contact"], "b": []}}]}, "non-empty list"),
        ({"mock_inputs": [{**inputs[0], "geometric_contact": {
            **inputs[0]["geometric_contact"], "release_depth_m": -1}}]},
         "release_depth_m"),
    ):
        with pytest.raises(DeploymentIntentError, match=message):
            _validate_io_member({**row, "lanes": {"mock": change}}, "components[3]")


def test_io_device_settings_are_kept_on_member_and_owner_rows() -> None:
    # OD-494 (9): `send_period_factor` (1-10) and `anomaly_reactions` sit on an
    # I/O member row or an owner-less device's `configuration`.
    from manyforge_composer.backend.deployment_intent import (
        _validate_io_member, _validate_robot_controller_owner)

    settings = {"send_period_factor": 2,
                "anomaly_reactions": {"output_overwritten": "fail_node",
                                      "wrong_io_seq_number": "alarm"}}
    member = {"component_id": "lite6_robot_tool_io",
              "component_profile_id": "ufactory.lite6_tool_io",
              "owner": "lite6", "role": "tool_io", **settings}
    kept = _validate_io_member(member, "components[2]")
    assert {key: kept[key] for key in settings} == settings
    owner = {"component_id": "plc_io", "component_profile_id": "manyforge.io_bank_64x64",
             "lane": "real", "configuration": dict(settings)}
    kept = _validate_robot_controller_owner(owner, "components[0]")
    assert {key: kept["configuration"][key] for key in settings} == settings
    for change, message in (
        ({"send_period_factor": 0}, "send_period_factor"),
        ({"send_period_factor": 11}, "send_period_factor"),
        ({"send_period_factor": 2.0}, "send_period_factor"),
        ({"send_period_factor": True}, "send_period_factor"),
        ({"anomaly_reactions": {"unknown": "alarm"}}, "unknown anomaly"),
        ({"anomaly_reactions": {"wrong_io_seq_number": "fail_node"}}, "wrong_io_seq_number"),
        ({"anomaly_reactions": []}, "anomaly_reactions"),
        ({"send_period": 2}, "send_period"),
    ):
        with pytest.raises(DeploymentIntentError, match=message):
            _validate_io_member({**member, **change}, "components[2]")
        with pytest.raises(DeploymentIntentError, match=message):
            _validate_robot_controller_owner(
                {**owner, "configuration": {**settings, **change}}, "components[0]")


def test_a_mock_input_follows_a_spring_slider() -> None:
    # OD-371: TI0 follows the tube holder's slider pressed into the endplate.
    from manyforge_composer.backend.deployment_intent import _validate_io_member

    slider_row = {
        "signal_name": "TI0",
        "spring_slider": {"component_id": "tube_holder", "element_id": "holder_rod"},
        "b": [{"kind": "scene_object", "scene_resource_id": "endplate"}],
        "maximum_sample_age_ms": 500,
    }
    row = {
        "component_id": "uf850_tool_io",
        "component_profile_id": "ufactory.uf850_tool_io",
        "owner": "uf850",
        "role": "tool_io",
        "lanes": {"mock": {"mock_inputs": [slider_row]}},
    }
    assert _validate_io_member(row, "components[3]")["lanes"] == row["lanes"]
    contact = {
        "robot_component_id": "uf850_robot",
        "a": [{"kind": "attached_object", "component_id": "tube_holder"}],
        "b": slider_row["b"],
    }
    for bad, message in (
        ({**slider_row, "geometric_contact": contact}, "exactly one of"),
        ({key: value for key, value in slider_row.items() if key != "b"}, "missing b"),
        ({**slider_row, "b": []}, "non-empty list"),
        ({**slider_row, "trip_depth_m": 0.01}, "unexpected field trip_depth_m"),
        ({**slider_row, "spring_slider": {"component_id": "tube_holder"}}, "element_id"),
        ({**slider_row, "maximum_sample_age_ms": -1}, "maximum_sample_age_ms"),
    ):
        with pytest.raises(DeploymentIntentError, match=message):
            _validate_io_member({**row, "lanes": {"mock": {"mock_inputs": [bad]}}}, "components[3]")
