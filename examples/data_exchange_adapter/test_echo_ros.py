"""Real ROS process check. Deadlines here bound the test harness only."""

import subprocess
import sys
import time
from pathlib import Path
from uuid import uuid4

import pytest

rclpy = pytest.importorskip("rclpy")
from action_msgs.msg import GoalStatus  # noqa: E402
from rclpy.action import ActionClient  # noqa: E402
from rclpy.qos import DurabilityPolicy, QoSProfile  # noqa: E402
from manyforge_data_interfaces.action import ExchangeData  # noqa: E402
from manyforge_data_interfaces.msg import DataValue, DeviceDescription  # noqa: E402

from echo import published_description  # noqa: E402


def test_echo_process():
    namespace = "/echo_" + uuid4().hex
    with rclpy.init():
        node = rclpy.create_node("echo_probe", namespace=namespace)
        client = ActionClient(node, ExchangeData, "exchange_data")
        server = subprocess.Popen([
            sys.executable, str(Path(__file__).with_name("echo.py")),
            "--ros-args", "-r", "__ns:=" + namespace,
        ])
        try:
            assert client.wait_for_server(timeout_sec=15)
            published = []
            node.create_subscription(
                DeviceDescription, "description", published.append,
                QoSProfile(depth=1, durability=DurabilityPolicy.TRANSIENT_LOCAL),
            )
            end = time.monotonic() + 15
            while not published and time.monotonic() < end:
                rclpy.spin_once(node, timeout_sec=0.1)
            assert published == [published_description()]

            def wait(future):
                rclpy.spin_until_future_complete(node, future, timeout_sec=15)
                assert future.done()
                return future.result()

            required = DataValue(key="text", type=DataValue.STRING, string_value="hello")
            unknown = DataValue(key="other", type=DataValue.STRING, string_value="hello")
            for inputs in ([], [required, required], [unknown], [required, unknown]):
                invalid = ExchangeData.Goal(operation="echo", inputs=inputs)
                assert not wait(client.send_goal_async(invalid)).accepted
            for text in ("KO", "next", "é" * 128):
                value = DataValue(key="text", type=DataValue.STRING, string_value=text)
                goal = ExchangeData.Goal(operation="echo", inputs=[value])
                handle = wait(client.send_goal_async(goal))
                assert handle.accepted
                answer = wait(handle.get_result_async())
                assert answer.status == GoalStatus.STATUS_SUCCEEDED
                assert answer.result.outcome == ExchangeData.Result.COMPLETED
                assert answer.result.outputs == [value]
                assert answer.result.error == ExchangeData.Result().error
        finally:
            server.terminate()
            try:
                server.wait(timeout=10)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
            client.destroy()
            node.destroy_node()
