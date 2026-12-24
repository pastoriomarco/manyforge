"""Start the point-cloud bridge of one ManyForge point-cloud source component.

ros2 launch manyforge_ros_bringup pointcloud_source.launch.py namespace:=<ns>
    topic:=<topic> source_frame_id:=<frame> cell_id:=<cell>
    max_points:=<n> minimum_period_s:=<s> [mode:=cloud|voxels resolution_m:=<m>]
    [switch_node:=<node> switch_parameter:=<name>]

The execution host's `pointcloud` adapter starts this at the component's
Prepare with its effective settings and supervises it; the bridge reads the
Composer base URL and owner id from the environment it inherits. The
`occupancy_map` adapter starts it with `mode:=voxels` and the map's
resolution for its `occupancy_voxels` topic.
"""

from __future__ import annotations

from launch import LaunchDescription
from launch.actions import DeclareLaunchArgument, OpaqueFunction
from launch.substitutions import LaunchConfiguration
from launch_ros.actions import Node

from manyforge_ros_bringup.launch_signals import keep_sigint_out_of_tasks

ARGUMENTS = (
    "namespace",
    "topic",
    "source_frame_id",
    "cell_id",
    "max_points",
    "minimum_period_s",
)
# Optional, with their defaults: a point-cloud source passes neither.
OPTIONAL_ARGUMENTS = (
    ("mode", "cloud"),
    ("resolution_m", "0.0"),
    ("switch_node", ""),
    ("switch_parameter", ""),
)


def node_kwargs(
    namespace: str,
    topic: str,
    source_frame_id: str,
    cell_id: str,
    max_points: str,
    minimum_period_s: str,
    mode: str = "cloud",
    resolution_m: str = "0.0",
    switch_node: str = "",
    switch_parameter: str = "",
) -> dict:
    for name, value in (("namespace", namespace), ("topic", topic)):
        if not value.startswith("/"):
            raise ValueError(f"{name} must be an absolute ROS name")
    for name, value in (("source_frame_id", source_frame_id), ("cell_id", cell_id)):
        if not value:
            raise ValueError(f"{name} must not be empty")
    return {
        "package": "manyforge_ros_bringup",
        "executable": "pointcloud_observer_bridge",
        "name": "pointcloud_observer_bridge",
        "namespace": namespace,
        "output": "screen",
        "ros_arguments": ["--disable-external-lib-logs"],
        "parameters": [
            {
                "topic": topic,
                "source_frame_id": source_frame_id,
                "cell_id": cell_id,
                "max_points": int(max_points),
                "minimum_period_s": float(minimum_period_s),
                "mode": mode,
                "resolution_m": float(resolution_m),
                "switch_node": switch_node,
                "switch_parameter": switch_parameter,
            }
        ],
    }


def launch_setup(context, *args, **kwargs):
    keep_sigint_out_of_tasks(context)  # Before any Node action exists.
    names = (*ARGUMENTS, *(name for name, _ in OPTIONAL_ARGUMENTS))
    values = [LaunchConfiguration(name).perform(context) for name in names]
    return [Node(**node_kwargs(*values))]


def generate_launch_description() -> LaunchDescription:
    return LaunchDescription([
        *(DeclareLaunchArgument(name) for name in ARGUMENTS),
        *(
            DeclareLaunchArgument(name, default_value=default)
            for name, default in OPTIONAL_ARGUMENTS
        ),
        OpaqueFunction(function=launch_setup),
    ])
