# Copyright 2026 Marco Pastorio
# SPDX-License-Identifier: Apache-2.0
"""Start the Mock provider of one ManyForge perception component.

ros2 launch manyforge_perception_provider mock_provider.launch.py
    namespace:=<ns> component_id:=<id> cell_frame_id:=<frame>
    manager_run_root:=<dir> configuration_file:=<file>

The execution host's `perception` adapter starts this at the component's
Prepare (the Mock lane row's `provider_launch`, spec 100 §6.8) and
supervises it. `configuration_file` holds the component's runtime
configuration (spec 430 §3.2) as canonical JSON.
"""

from __future__ import annotations

from launch import LaunchDescription
from launch.actions import DeclareLaunchArgument, OpaqueFunction
from launch.substitutions import LaunchConfiguration
from launch_ros.actions import Node

from manyforge_ros_bringup.launch_signals import keep_sigint_out_of_tasks

ARGUMENTS = (
    "namespace",
    "component_id",
    "cell_frame_id",
    "manager_run_root",
    "configuration_file",
)


def node_kwargs(
    namespace: str,
    component_id: str,
    cell_frame_id: str,
    manager_run_root: str,
    configuration_file: str,
) -> dict:
    if not namespace.startswith("/"):
        raise ValueError("namespace must be an absolute ROS name")
    return {
        "package": "manyforge_perception_provider",
        "executable": "perception_mock_provider",
        "name": "perception_mock_provider",
        "namespace": namespace,
        "output": "screen",
        "ros_arguments": ["--disable-external-lib-logs"],
        "parameters": [
            {
                "component_id": component_id,
                "cell_frame_id": cell_frame_id,
                "manager_run_root": manager_run_root,
                "configuration_file": configuration_file,
            }
        ],
    }


def launch_setup(context, *args, **kwargs):
    keep_sigint_out_of_tasks(context)  # Before any Node action exists.
    values = [LaunchConfiguration(name).perform(context) for name in ARGUMENTS]
    return [Node(**node_kwargs(*values))]


def generate_launch_description() -> LaunchDescription:
    return LaunchDescription([
        *(DeclareLaunchArgument(name) for name in ARGUMENTS),
        OpaqueFunction(function=launch_setup),
    ])
