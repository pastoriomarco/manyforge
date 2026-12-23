# SPDX-License-Identifier: Apache-2.0
"""Container entry: the ROS capture node on its own thread, the HTTP API in the
foreground. ROS parameters (image_topic, camera_info_topic, evaluation_rate_hz)
come as --ros-args; the API binds MANYFORGE_HANDEYE_HOST:MANYFORGE_HANDEYE_PORT
(default loopback, OS-assigned port); a linked run is followed on ManyForge's control stream
MANYFORGE_HANDEYE_CONTROL_URL (default ws://127.0.0.1:9010/ws/control)."""

from __future__ import annotations

import os

import rclpy
import uvicorn

from .history import solve_recorder
from .ros_capture import spin_in_thread
from .run_observer import RunObserver
from .service import create_app
from .session import Registry


class _HandEyeServer(uvicorn.Server):
    async def startup(self, sockets=None) -> None:
        await super().startup(sockets=sockets)
        if self.started:
            # The starter admits the camera action after the HTTP socket listens.
            port = self.servers[0].sockets[0].getsockname()[1]
            print(f"manyforge_handeye ready {port}", flush=True)


def main() -> None:
    control_url = os.environ.get("MANYFORGE_HANDEYE_CONTROL_URL", "ws://127.0.0.1:9010/ws/control")
    registry = Registry(solve_recorder(control_url))
    node, ros_thread = spin_in_thread(registry)
    observer = RunObserver(control_url)
    try:
        server = _HandEyeServer(uvicorn.Config(
            create_app(registry, observer), host=os.environ.get("MANYFORGE_HANDEYE_HOST", "127.0.0.1"),
            port=int(os.environ.get("MANYFORGE_HANDEYE_PORT", "0")), log_level="warning"))
        server.run()
    finally:
        observer.shutdown()
        rclpy.try_shutdown()
        ros_thread.join()
        node.stop_capture()
        node.destroy_node()


if __name__ == "__main__":
    main()
