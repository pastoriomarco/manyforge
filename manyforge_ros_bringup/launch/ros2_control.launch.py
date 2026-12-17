"""Run one ros2_control component's generated artifacts under Manager ownership.

The one launch of every ros2_control component, on every lane.
The generated artifacts own the differences as data: the hardware plugin the
description must name, an optional driver parameters file and remappings for
`ros2_control_node`, and an optional parent frame of `<prefix>world`.

The deployment generator owns joint order, startup pose and controller values.
This launch starts the controller manager and observation only: the execution
host loads, configures and switches the controllers through the controller
manager's own services (no spawner processes). The manager is told where each
declared controller's parameters are (`<controller>.params_file`), so loading
needs no parameter call. This launch owns no motion policy.
"""

from __future__ import annotations

from pathlib import Path
import xml.etree.ElementTree as ET

import yaml

from launch import LaunchDescription
from launch.actions import DeclareLaunchArgument, EmitEvent, OpaqueFunction
from launch.events import Shutdown
from launch.substitutions import LaunchConfiguration
from launch_ros.actions import Node

from manyforge_ros_bringup.launch_signals import keep_sigint_out_of_tasks


def _artifact(context, name: str) -> Path:
    path = Path(LaunchConfiguration(name).perform(context))
    if not path.is_absolute() or not path.is_file():
        raise ValueError(f"{name} must identify the retained absolute file")
    return path


def _remappings(text: str) -> list[tuple[str, str]]:
    """`from=to` pairs joined by `;`, each name absolute and remapped once."""
    pairs = []
    for entry in text.split(";") if text else []:
        source, separator, target = entry.partition("=")
        if not separator or not source.startswith("/") or not target.startswith("/") \
                or "=" in target:
            raise ValueError("hardware_remappings must be ';'-joined absolute from=to names")
        pairs.append((source, target))
    if len({source for source, _ in pairs}) != len(pairs):
        raise ValueError("hardware_remappings repeats a name")
    return pairs


def _controller_parameter_files(controllers_path: Path) -> dict[str, str]:
    """`<controller>.params_file` for every controller the manager block declares.

    The controller manager reads it when the host loads that controller; its
    nodes do not take the process's global parameter file.
    """
    document = yaml.safe_load(controllers_path.read_text(encoding="utf-8"))
    managers = [
        block for selector, block in (document or {}).items()
        if isinstance(selector, str) and selector.rsplit("/", 1)[-1] == "controller_manager"
    ]
    if len(managers) != 1:
        raise ValueError("the controllers file must have one controller_manager block")
    parameters = (managers[0] or {}).get("ros__parameters") or {}
    return {
        f"{name}.params_file": str(controllers_path)
        for name, value in parameters.items()
        if isinstance(value, dict) and "type" in value
    }


def launch_setup(context, *args, **kwargs):
    keep_sigint_out_of_tasks(context)  # Before any Node action exists.
    description_path = _artifact(context, "robot_description_file")
    controllers_path = _artifact(context, "controllers_file")
    description = description_path.read_text(encoding="utf-8")
    controls = ET.fromstring(description).findall("./ros2_control")
    plugin = LaunchConfiguration("hardware_plugin").perform(context)
    if not controls or any(
        control.findtext("./hardware/plugin") != plugin for control in controls
    ):
        raise ValueError(f"the robot description must use only {plugin} hardware")
    driver_parameters = (
        [str(_artifact(context, "driver_parameters_file"))]
        if LaunchConfiguration("driver_parameters_file").perform(context) else []
    )
    remappings = _remappings(LaunchConfiguration("hardware_remappings").perform(context))

    namespace = LaunchConfiguration("runtime_namespace").perform(context)
    manager_name = LaunchConfiguration("controller_manager_name").perform(context)
    frame_prefix = LaunchConfiguration("frame_prefix").perform(context)
    # A deactivated arm is not in the cell: its frames go to
    # the component's own namespace, not the cell's TF.
    publish_tf = LaunchConfiguration("publish_tf").perform(context) == "true"
    nodes = [
        Node(
            package="robot_state_publisher",
            executable="robot_state_publisher",
            namespace=namespace,
            parameters=[{
                "robot_description": description, "use_sim_time": False,
                "frame_prefix": frame_prefix,
            }],
            remappings=[] if publish_tf else [("/tf", "tf"), ("/tf_static", "tf_static")],
            output="screen",
            ros_arguments=["--disable-external-lib-logs"],
            on_exit=EmitEvent(event=Shutdown(reason="robot_state_publisher exited")),
        ),
        Node(
            package="controller_manager",
            executable="ros2_control_node",
            namespace=namespace,
            parameters=[
                str(controllers_path), *driver_parameters,
                {"use_sim_time": False, **_controller_parameter_files(controllers_path)},
            ],
            remappings=[("~/robot_description", "robot_description"), *remappings],
            output="screen",
            # Name only the manager node: a process-wide name would also rename
            # a hardware plugin's own nodes (the xArm `ufactory_driver`).
            ros_arguments=[
                "--disable-external-lib-logs", "-r", f"controller_manager:__node:={manager_name}",
            ],
            on_exit=EmitEvent(event=Shutdown(reason="controller_manager exited")),
        ),
    ]
    world_parent = LaunchConfiguration("world_parent_frame").perform(context)
    if world_parent:
        # A lane whose scene names the cell frame (Isaac: `universe`): the
        # component's `<prefix>world` hangs from it at identity.
        nodes.append(
            Node(
                package="tf2_ros",
                executable="static_transform_publisher",
                name="manyforge_static_world_tf",
                namespace=namespace,
                arguments=[
                    "--frame-id", world_parent, "--child-frame-id", f"{frame_prefix}world",
                ],
                output="screen",
                ros_arguments=["--disable-external-lib-logs"],
            )
        )
    return nodes


def generate_launch_description() -> LaunchDescription:
    return LaunchDescription(
        [
            DeclareLaunchArgument("robot_description_file"),
            DeclareLaunchArgument("controllers_file"),
            DeclareLaunchArgument("runtime_namespace"),
            DeclareLaunchArgument("controller_manager_name", default_value="controller_manager"),
            DeclareLaunchArgument("frame_prefix", default_value=""),
            DeclareLaunchArgument("publish_tf", default_value="true"),
            DeclareLaunchArgument("hardware_plugin"),
            DeclareLaunchArgument("driver_parameters_file", default_value=""),
            DeclareLaunchArgument("hardware_remappings", default_value=""),
            DeclareLaunchArgument("world_parent_frame", default_value=""),
            OpaqueFunction(function=launch_setup),
        ]
    )
