"""Exercise the installed Isaac transport with real actions and synthetic JointStates."""

from pathlib import Path
import subprocess
import time
from uuid import uuid4

from action_msgs.msg import GoalStatus
from ament_index_python.packages import get_package_prefix
from control_msgs.action import ParallelGripperCommand as Action
import pytest
import rclpy
from rclpy.action import ActionClient
from rclpy.qos import DurabilityPolicy, QoSProfile
from sensor_msgs.msg import JointState
from std_msgs.msg import Bool
import yaml


BRIDGES = Path(__file__).resolve().parents[2] / "manyforge_isaac_adapter/lane/gripper_bridges"


@pytest.fixture(params=["pincopen", "robotiq_2f_140", "lite_gripper"])
def bridge(request):
    path = BRIDGES / (request.param + ".yaml")
    params = yaml.safe_load(path.read_text())["/**/manyforge_isaac_gripper_action_bridge"]["ros__parameters"]
    ns = "/manyforge/test_" + uuid4().hex
    executable = Path(get_package_prefix("manyforge_ros_bringup")) / "lib/manyforge_ros_bringup/isaac_gripper_action_bridge"
    args = [str(executable), "--ros-args", "-r", "__ns:=" + ns, "--params-file", str(path)]
    for name in ("action_name", "command_topic", "state_topic", "readiness_topic"):
        args.extend(["-p", f"{name}:={ns}/{name}"])
    args.extend(["-p", "state_freshness_timeout_s:=0.5"])
    if request.function is test_orphan_timeout:
        args.extend(["-p", "goal_timeout_s:=0.4"])
    with rclpy.init(args=[]):
        node = rclpy.create_node("test_gripper", namespace=ns)
        process = subprocess.Popen(args)
        try:
            yield Probe(node, params)
        finally:
            node.destroy_node()
            process.terminate()
            try:
                assert process.wait(timeout=5) == 0
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
                raise


class Probe:
    def __init__(self, node, params):
        self.node = node
        self.params = params
        self.names = params["completion_joint_names"]
        self.ready = None
        self.commands = []
        self.states = node.create_publisher(JointState, "state_topic", 10)
        self.sub = node.create_subscription(JointState, "command_topic", self.commands.append, 10)
        node.create_subscription(Bool, "readiness_topic", lambda m: setattr(self, "ready", m.data),
                                 QoSProfile(depth=1, durability=DurabilityPolicy.TRANSIENT_LOCAL))
        self.client = ActionClient(node, Action, "action_name")
        assert self.client.wait_for_server(timeout_sec=10)
        self.wait(lambda: self.ready is False and self.states.get_subscription_count()
                  and self.sub.get_publisher_count())

    def wait(self, condition, timeout=4):
        deadline = time.monotonic() + timeout
        while not condition():
            assert time.monotonic() < deadline, "bridge observation timed out"
            rclpy.spin_once(self.node, timeout_sec=0.01)

    def done(self, future):
        self.wait(future.done)
        return future.result()

    def goal(self, target):
        goal = Action.Goal()
        goal.command.position = [target]
        return self.done(self.client.send_goal_async(goal))

    def sample(self, target):
        positions = [target * factor + offset for factor, offset in zip(
            self.params["completion_multipliers"], self.params["completion_offsets"])]
        return JointState(name=list(self.names), position=positions)

    def send(self, value):
        self.states.publish(self.sample(value))


def test_feedback_and_hold(bridge):
    b = bridge
    assert not b.goal(0.0).accepted
    b.send(0.0)
    b.wait(lambda: b.ready)
    for problem in ("duplicate", "nan", "short", "missing"):
        state = b.sample(0.0)
        if problem == "duplicate":
            state.name.append(state.name[0])
            state.position.append(0.0)
        elif problem == "nan":
            state.position[0] = float("nan")
        elif problem == "short":
            state.position.pop()
        else:
            state.name.pop()
            state.position.pop()
        b.states.publish(state)
        b.wait(lambda: not b.ready)
        assert not b.goal(0.0).accepted
        b.send(0.0)
        b.wait(lambda: b.ready)

    b.wait(lambda: not b.ready)  # stopped simulation, last state is stale
    assert not b.goal(0.0).accepted
    target = 0.0081 if len(b.names) == 1 else 0.25
    b.send(target)
    b.wait(lambda: b.ready)
    goal = b.goal(target)
    assert goal.accepted
    result = goal.get_result_async()
    b.wait(lambda: len(b.commands) >= 2)
    assert list(b.commands[-1].name) == b.params["command_joint_names"]
    assert list(b.commands[-1].position) == [target]
    assert not result.done()  # a pre-command sample never completes a goal
    if len(b.names) > 1:
        assert len(b.names) == 6
        b.send(target)
        assert not b.goal(target).accepted
        b.wait(lambda: not b.ready)
        assert not result.done()  # one matching sample cannot settle
        for _ in range(5):
            lag = b.sample(target)
            lag.position[-1] += 0.1
            b.states.publish(lag)
            count = len(b.commands)
            b.wait(lambda: len(b.commands) > count)
        assert not result.done()
    for _ in range(b.params["completion_min_samples"]):
        b.send(target)
    response = b.done(result)
    assert response.status == GoalStatus.STATUS_SUCCEEDED
    assert response.result.reached_goal and not response.result.stalled
    count = len(b.commands)
    b.wait(lambda: len(b.commands) >= count + 2)
    assert list(b.commands[-1].position) == [target]


def test_cancel_during_republish(bridge):
    b = bridge
    actual = 0.0081 if len(b.names) == 1 else 0.153
    target = 0.0 if len(b.names) == 1 else 0.117
    b.send(actual)
    b.wait(lambda: b.ready)
    goal = b.goal(target)
    assert goal.accepted
    result = goal.get_result_async()
    b.wait(lambda: len(b.commands) >= 2)
    assert list(b.commands[-1].position) == [target]
    assert b.done(goal.cancel_goal_async()).goals_canceling
    response = b.done(result)
    assert response.status == GoalStatus.STATUS_CANCELED
    assert not response.result.reached_goal and not response.result.stalled
    b.wait(lambda: any(m.position[0] == actual for m in b.commands))
    b.wait(lambda: not b.ready)
    positions = [m.position[0] for m in b.commands]
    assert positions[positions.index(actual):] == [actual]


def test_sigterm_with_active_goal(bridge):
    b = bridge
    b.send(0.0)
    b.wait(lambda: b.ready)
    goal = b.goal(0.1)
    assert goal.accepted
    b.wait(lambda: len(b.commands) >= 2)
    assert not goal.get_result_async().done()
    # Fixture sends SIGTERM with the goal outstanding and verifies exit code 0.


def test_orphan_timeout(bridge):
    b = bridge
    b.send(0.0)
    b.wait(lambda: b.ready)
    goal = b.goal(0.1)
    assert goal.accepted
    response = b.done(goal.get_result_async())
    assert response.status == GoalStatus.STATUS_ABORTED
    assert not response.result.stalled and not response.result.reached_goal
    b.wait(lambda: not b.ready)
    assert b.commands
    count = len(b.commands)
    until = time.monotonic() + 0.2
    b.wait(lambda: time.monotonic() >= until)
    assert len(b.commands) == count


@pytest.mark.parametrize("bridge", ["robotiq_2f_140"], indirect=True)
def test_stationary_drive_in_tolerance_with_linkage_short_of_target(bridge):
    b = bridge
    b.send(0.0)
    b.wait(lambda: b.ready)
    goal = b.goal(0.58)
    assert goal.accepted
    result = goal.get_result_async()
    # Isaac box grip. The drive is within 0.04 rad but the right outer
    # knuckle misses by 0.048 rad and the left inner finger still flexes.
    for i in range(13):
        state = b.sample(0.58)
        state.position = [0.569, 0.6205 + 0.0053 * i / 12, -0.567, -0.567, -0.532, 0.6079]
        state.header.stamp.nanosec = (i + 1) * 50_000_000
        b.states.publish(state)
        rclpy.spin_once(b.node, timeout_sec=0.01)
        if i == 8:  # 400 ms since the first stationary sample
            assert not result.done()
    response = b.done(result)
    assert response.status == GoalStatus.STATUS_SUCCEEDED
    assert response.result.stalled and not response.result.reached_goal
    assert list(response.result.state.position) == [0.569]


@pytest.mark.parametrize("bridge", ["pincopen"], indirect=True)
def test_stall_requires_measured_travel_and_continuous_simulation_time(bridge):
    b = bridge
    stamp_ms = 100

    def send(position, delta=50, missing=False):
        nonlocal stamp_ms
        stamp_ms += delta
        message = b.sample(position)
        message.header.stamp.sec, ms = divmod(stamp_ms, 1000)
        message.header.stamp.nanosec = ms * 1_000_000
        message.position[-1] += 0.02  # loaded flex, not a missing joint
        if missing:
            message.name.pop()
            message.position.pop()
        b.states.publish(message)
        rclpy.spin_once(b.node, timeout_sec=0.01)

    def sync():
        count = len(b.commands)
        b.wait(lambda: len(b.commands) >= count + 2)
        assert not result.done()

    send(0.25)
    b.wait(lambda: b.ready)
    goal = b.goal(0.117)
    assert goal.accepted
    result = goal.get_result_async()
    for _ in range(13):
        send(0.25)  # command latency, no travel
    sync()
    for i in range(12):
        send(0.25 - 0.006 * (i + 1))  # still moving
    sync()
    for _ in range(8):
        send(0.153)
    send(0.153, missing=True)
    b.wait(lambda: not b.ready)
    for _ in range(6):
        send(0.153)
    sync()
    for _ in range(13):
        send(0.153, delta=0)  # repeated frozen stamp
    sync()
    send(0.153, delta=800)  # no samples in the gap
    for _ in range(9):
        send(0.153)
    sync()
    for _ in range(3):
        send(0.153)
    response = b.done(result)
    assert response.status == GoalStatus.STATUS_SUCCEEDED
    assert response.result.stalled and not response.result.reached_goal
    assert list(response.result.state.position) == [0.153]
    count = len(b.commands)
    b.wait(lambda: len(b.commands) >= count + 2)
    assert list(b.commands[-1].position) == [0.117]


@pytest.mark.parametrize("bridge", ["pincopen"], indirect=True)
@pytest.mark.parametrize("start,target,measured", [(0.25, 0.117, 0.122), (0.117, 0.25, 0.245)])
def test_within_tolerance_keeps_command_in_either_direction(bridge, start, target, measured):
    b = bridge
    b.send(start)
    b.wait(lambda: b.ready)
    goal = b.goal(target)
    assert goal.accepted
    result = goal.get_result_async()
    for _ in range(b.params["completion_min_samples"]):
        b.send(measured)
    response = b.done(result)
    assert response.status == GoalStatus.STATUS_SUCCEEDED
    assert response.result.reached_goal and not response.result.stalled
    assert list(response.result.state.position) == [measured]
    count = len(b.commands)
    b.wait(lambda: len(b.commands) >= count + 2)
    assert list(b.commands[-1].position) == [target]


@pytest.mark.parametrize("bridge", ["pincopen"], indirect=True)
@pytest.mark.parametrize("interruption", ["none", "gap", "drift", "different_target"])
@pytest.mark.parametrize("first_result", ["cancel", "stall"])
def test_stationary_retry_needs_continuous_feedback(bridge, interruption, first_result):
    b = bridge
    stamp = 0

    def send(position, delta=50):
        nonlocal stamp
        stamp += delta
        message = b.sample(position)
        message.header.stamp.sec, ms = divmod(stamp, 1000)
        message.header.stamp.nanosec = ms * 1_000_000
        b.states.publish(message)
        rclpy.spin_once(b.node, timeout_sec=0.01)

    send(0.25)
    b.wait(lambda: b.ready)
    first = b.goal(0.0)
    assert first.accepted
    result = first.get_result_async()
    send(0.123)
    b.wait(lambda: len(b.commands) >= 2)
    if first_result == "cancel":
        assert b.done(first.cancel_goal_async()).goals_canceling
        assert b.done(result).status == GoalStatus.STATUS_CANCELED
        b.wait(lambda: b.commands[-1].position[0] == 0.123)
    else:
        for _ in range(14):
            send(0.123)
        response = b.done(result)
        assert response.status == GoalStatus.STATUS_SUCCEEDED
        assert response.result.stalled and not response.result.reached_goal
    if interruption == "drift":
        # Returning to the original opening cannot restore the retry.
        send(0.120)
    send(0.123, 800 if interruption == "gap" else 50)
    retry = b.goal(0.02 if interruption == "different_target" else 0.0)
    assert retry.accepted
    result = retry.get_result_async()
    for i in range(14):
        send(0.123 + (i % 2) * 0.0004)
        if i == 8:  # 400 ms of feedback cannot confirm another stall.
            assert not result.done()
    if interruption != "none":
        count = len(b.commands)
        b.wait(lambda: len(b.commands) >= count + 2)
        assert not result.done()
        assert b.done(retry.cancel_goal_async()).goals_canceling
        assert b.done(result).status == GoalStatus.STATUS_CANCELED
    else:
        response = b.done(result)
        assert response.status == GoalStatus.STATUS_SUCCEEDED
        assert response.result.stalled and not response.result.reached_goal
