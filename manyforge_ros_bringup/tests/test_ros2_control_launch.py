from __future__ import annotations

import importlib.util
from pathlib import Path
import sys

from launch import LaunchContext
from launch.actions import DeclareLaunchArgument
from launch_ros.actions import Node
from launch_ros.utilities import evaluate_parameters
import pytest
import yaml


ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:  # the launch files import manyforge_ros_bringup
    sys.path.insert(0, str(ROOT))


def _module():
    spec = importlib.util.spec_from_file_location(
        "manyforge_ros2_control_launch", ROOT / "launch/ros2_control.launch.py"
    )
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


CONTROLLERS = """/**/controller_manager:
  ros__parameters:
    update_rate: 100
    joint_state_broadcaster:
      type: joint_state_broadcaster/JointStateBroadcaster
    arm_controller:
      type: joint_trajectory_controller/JointTrajectoryController
    hardware_components_initial_state:
      shutdown_on_initial_state_failure: true

/**/arm_controller:
  ros__parameters:
    joints: [joint1]
"""


def _context(
    tmp_path, *, plugin="mock_components/GenericSystem", frame_prefix="", hardware=None,
    controllers_text=CONTROLLERS,
):
    description = tmp_path / "retained.urdf"
    description.write_text(
        f'<robot name="fixture"><link name="base"/>'
        f'<ros2_control name="arm" type="system"><hardware><plugin>{plugin}</plugin>'
        '<param name="calculate_dynamics">true</param></hardware>'
        '<joint name="joint1"><command_interface name="position"/>'
        '<state_interface name="position"><param name="initial_value">0.4</param>'
        '</state_interface><state_interface name="velocity"/></joint>'
        '</ros2_control></robot>', encoding="utf-8"
    )
    controllers = tmp_path / "controllers.yaml"
    controllers.write_text(controllers_text, encoding="utf-8")
    context = LaunchContext()
    context.launch_configurations.update(
        robot_description_file=str(description), controllers_file=str(controllers),
        runtime_namespace="/fixture/arm", controller_manager_name="control",
        frame_prefix=frame_prefix,
        hardware_plugin=plugin,
    )
    # Unset optional hardware arguments take their launch defaults (none).
    for action in _module().generate_launch_description().entities:
        if isinstance(action, DeclareLaunchArgument) and action.name not in (
            context.launch_configurations
        ):
            action.execute(context)
    context.launch_configurations.update(hardware or {})
    return context


def test_launch_requires_retained_artifacts_and_no_second_pose_input():
    module = _module()
    declarations = {
        action.name for action in module.generate_launch_description().entities
        if isinstance(action, DeclareLaunchArgument)
    }
    assert declarations == {
        "robot_description_file", "controllers_file", "runtime_namespace",
        "controller_manager_name",
        "frame_prefix",
        "hardware_plugin", "driver_parameters_file", "hardware_remappings",
        "world_parent_frame", "publish_tf",
    }


def _params_files(path):
    return {
        "joint_state_broadcaster.params_file": str(path),
        "arm_controller.params_file": str(path),
    }


def test_the_manager_and_observation_run_and_no_spawner(tmp_path):
    module = _module()
    context = _context(tmp_path)
    nodes = module.launch_setup(context)
    assert len(nodes) == 2 and all(isinstance(node, Node) for node in nodes)
    # OD-488: the execution host loads, configures and switches the
    # controllers through the manager's services; the launch starts no spawner.
    assert [node._Node__node_executable for node in nodes] == [
        "robot_state_publisher", "ros2_control_node",
    ]
    publisher_parameters = evaluate_parameters(context, nodes[0]._Node__parameters)
    assert 'name="initial_value">0.4' in publisher_parameters[0]["robot_description"]
    assert publisher_parameters[0]["use_sim_time"] is False
    assert publisher_parameters[0]["frame_prefix"] == ""
    manager_parameters = evaluate_parameters(context, nodes[1]._Node__parameters)
    assert manager_parameters[0] == tmp_path / "controllers.yaml"
    # Each declared controller's parameter file, for the manager's load (no
    # parameter service call).
    assert manager_parameters[1] == {
        "use_sim_time": False, **_params_files(tmp_path / "controllers.yaml"),
    }
    assert len(manager_parameters) == 2
    assert _remaps(context, nodes[1]) == [("~/robot_description", "robot_description")]
    # Only the manager node is named; a process-wide name would also rename
    # the hardware plugin's own in-process nodes.
    assert nodes[1]._Node__node_name is None
    assert nodes[1]._Node__ros_arguments == [
        "--disable-external-lib-logs", "-r", "controller_manager:__node:=control",
    ]


def test_every_declared_controller_gets_its_params_file(tmp_path):
    writer = "manyforge_reset_position_" + "a" * 64
    text = CONTROLLERS.replace(
        "    hardware_components_initial_state:",
        f"    {writer}:\n      type: forward_command_controller/ForwardCommandController\n"
        "    hardware_components_initial_state:",
    )
    context = _context(tmp_path, controllers_text=text)
    nodes = _module().launch_setup(context)
    parameters = evaluate_parameters(context, nodes[1]._Node__parameters)[1]
    path = str(tmp_path / "controllers.yaml")
    assert parameters == {
        "use_sim_time": False, **_params_files(tmp_path / "controllers.yaml"),
        f"{writer}.params_file": path,
    }
    # A map without a type (the initial-state block) is no controller.
    assert "hardware_components_initial_state.params_file" not in parameters


@pytest.mark.parametrize("text", [
    "{}\n", CONTROLLERS + "\n/other/controller_manager:\n  ros__parameters: {}\n",
])
def test_a_controllers_file_without_one_manager_block_is_refused(tmp_path, text):
    with pytest.raises(ValueError, match="one controller_manager block"):
        _module().launch_setup(_context(tmp_path, controllers_text=text))


def _remaps(context, node):
    from launch.utilities import perform_substitutions

    return [
        (perform_substitutions(context, source), perform_substitutions(context, target))
        for source, target in node._Node__remappings
    ]


@pytest.mark.parametrize("prefix", ["", "authored_component/"])
def test_a_world_parent_frame_publishes_the_static_world_transform(tmp_path, prefix):
    # Isaac (as before v2): the scene's `universe` holds `<prefix>world`.
    context = _context(
        tmp_path, frame_prefix=prefix, hardware={"world_parent_frame": "universe"}
    )
    nodes = _module().launch_setup(context)
    assert [node._Node__node_executable for node in nodes] == [
        "robot_state_publisher", "ros2_control_node", "static_transform_publisher",
    ]
    assert nodes[2]._Node__arguments == [
        "--frame-id", "universe", "--child-frame-id", f"{prefix}world",
    ]
    assert nodes[2]._Node__node_namespace == "/fixture/arm"


@pytest.mark.parametrize("prefix", ["", "authored_component/"])
def test_explicit_prefix_only_changes_rsp_frames(tmp_path, prefix):
    module = _module()
    context = _context(tmp_path, frame_prefix=prefix)
    nodes = module.launch_setup(context)
    assert len(nodes) == 2
    parameters = evaluate_parameters(context, nodes[0]._Node__parameters)[0]
    assert parameters["frame_prefix"] == prefix
    assert parameters["robot_description"] == (tmp_path / "retained.urdf").read_text()
    assert evaluate_parameters(context, nodes[1]._Node__parameters)[0] == (
        tmp_path / "controllers.yaml"
    )
    assert all(node._Node__node_executable != "static_transform_publisher" for node in nodes)
    declaration = next(
        action for action in module.generate_launch_description().entities
        if isinstance(action, DeclareLaunchArgument) and action.name == "frame_prefix"
    )
    defaults = LaunchContext()
    declaration.execute(defaults)
    assert defaults.launch_configurations["frame_prefix"] == ""


def test_a_gripper_only_launch_runs_the_same_two_nodes(tmp_path):
    module = _module()
    context = _context(
        tmp_path, frame_prefix="tool/",
        controllers_text=CONTROLLERS.replace("arm_controller", "lite_gripper_controller"),
    )
    # Match the gripper-only generator output: actual commanded model joint.
    description_path = tmp_path / "retained.urdf"
    description_path.write_text(
        description_path.read_text().replace('name="arm"', 'name="tool"')
        .replace('name="joint1"', 'name="right_finger_joint"'),
        encoding="utf-8",
    )
    nodes = module.launch_setup(context)
    assert [node._Node__node_executable for node in nodes] == [
        "robot_state_publisher", "ros2_control_node",
    ]
    parameters = evaluate_parameters(context, nodes[0]._Node__parameters)[0]
    assert parameters["robot_description"] == description_path.read_text()
    assert parameters["frame_prefix"] == "tool/"
    assert parameters["use_sim_time"] is False
    manager = evaluate_parameters(context, nodes[1]._Node__parameters)
    assert manager[0] == tmp_path / "controllers.yaml"
    assert manager[1]["lite_gripper_controller.params_file"] == str(tmp_path / "controllers.yaml")


def test_arm_with_no_gripper_output_keeps_structural_fingers(tmp_path):
    module = _module()
    context = _context(tmp_path)
    description = tmp_path / "retained.urdf"
    payload = description.read_text().replace(
        '</robot>',
        '<link name="finger"/><joint name="right_finger_joint" type="prismatic">'
        '<parent link="base"/><child link="finger"/>'
        '<limit lower="0" upper="0.04" effort="5" velocity="0.1"/>'
        '</joint></robot>',
    )
    description.write_text(payload, encoding="utf-8")
    nodes = module.launch_setup(context)
    assert len(nodes) == 2
    retained = evaluate_parameters(context, nodes[0]._Node__parameters)[0]["robot_description"]
    assert retained == payload
    assert 'joint name="right_finger_joint" type="prismatic"' in retained


def test_missing_retained_artifact_has_no_vendor_fallback(tmp_path):
    context = _context(tmp_path)
    context.launch_configurations["robot_description_file"] = str(tmp_path / "missing")
    with pytest.raises(ValueError, match="retained absolute file"):
        _module().launch_setup(context)


def test_stock_gripper_plugin_dependency_is_declared():
    import xml.etree.ElementTree as ET

    manifest = ET.fromstring((ROOT / "package.xml").read_text())
    assert "parallel_gripper_controller" in {
        dependency.text for dependency in manifest.findall("exec_depend")
    }
    assert "forward_command_controller" in {
        dependency.text for dependency in manifest.findall("exec_depend")
    }


def test_owned_nodes_disable_external_library_log_files():
    import ast

    source = Path(_module().__file__).read_text(encoding="utf-8")
    nodes = [
        node for node in ast.walk(ast.parse(source))
        if isinstance(node, ast.Call) and isinstance(node.func, ast.Name)
        and node.func.id == "Node"
    ]
    assert nodes
    for node in nodes:
        arguments = next(keyword.value for keyword in node.keywords if keyword.arg == "ros_arguments")
        assert ast.literal_eval(arguments.elts[0]) == "--disable-external-lib-logs"


# The same launch runs a Real component; its hardware data comes
# from the generated artifacts.
REAL_PLUGIN = "uf_robot_hardware/UFRobotSystemHardware"
REAL_REMAPS = (
    "/controller_manager/list_controllers=/fixture/arm/control/list_controllers;"
    "/controller_manager/switch_controller=/fixture/arm/control/switch_controller;"
    "/rviz/moveit/update_goal_state=/fixture/arm/update_goal_state"
)


def _real_context(tmp_path, **hardware):
    driver = tmp_path / "driver_parameters.yaml"
    driver.write_text("/fixture/arm/ufactory_driver:\n  ros__parameters: {}\n", encoding="utf-8")
    values = {
        "hardware_plugin": REAL_PLUGIN,
        "driver_parameters_file": str(driver),
        "hardware_remappings": REAL_REMAPS,
    }
    values.update(hardware)
    return _context(tmp_path, plugin=REAL_PLUGIN, hardware=values)


def test_real_hardware_data_reaches_ros2_control_node(tmp_path):
    context = _real_context(tmp_path)
    nodes = _module().launch_setup(context)
    assert [node._Node__node_executable for node in nodes] == [
        "robot_state_publisher", "ros2_control_node",
    ]
    parameters = evaluate_parameters(context, nodes[1]._Node__parameters)
    assert parameters[0] == tmp_path / "controllers.yaml"
    assert parameters[1] == tmp_path / "driver_parameters.yaml"
    assert parameters[2] == {
        "use_sim_time": False, **_params_files(tmp_path / "controllers.yaml"),
    }
    assert _remaps(context, nodes[1]) == [
        ("~/robot_description", "robot_description"),
        ("/controller_manager/list_controllers", "/fixture/arm/control/list_controllers"),
        ("/controller_manager/switch_controller", "/fixture/arm/control/switch_controller"),
        ("/rviz/moveit/update_goal_state", "/fixture/arm/update_goal_state"),
    ]
    assert _remaps(context, nodes[0]) == []


@pytest.mark.parametrize(
    ("description_plugin", "expected_plugin"),
    [
        ("mock_components/GenericSystem", REAL_PLUGIN),
        (REAL_PLUGIN, "mock_components/GenericSystem"),
        ("topic_based_ros2_control/TopicBasedSystem", REAL_PLUGIN),
    ],
)
def test_a_description_plugin_other_than_the_explicit_one_is_refused(
    tmp_path, description_plugin, expected_plugin,
):
    context = _context(
        tmp_path, plugin=description_plugin, hardware={"hardware_plugin": expected_plugin},
    )
    with pytest.raises(ValueError, match="must use only " + expected_plugin):
        _module().launch_setup(context)


@pytest.mark.parametrize(
    "remaps",
    [
        "/a",
        "a=/b",
        "/a=b",
        "/a=/b=/c",
        "/a=/b;/a=/c",
    ],
)
def test_malformed_hardware_remappings_are_refused(tmp_path, remaps):
    with pytest.raises(ValueError, match="hardware_remappings"):
        _module().launch_setup(_real_context(tmp_path, hardware_remappings=remaps))


def test_missing_driver_parameters_file_is_refused(tmp_path):
    context = _real_context(tmp_path, driver_parameters_file=str(tmp_path / "missing.yaml"))
    with pytest.raises(ValueError, match="driver_parameters_file"):
        _module().launch_setup(context)
