from __future__ import annotations

import importlib.util
import json
from pathlib import Path
import threading
import time
from types import SimpleNamespace

import pytest
import rclpy
from rclpy.executors import SingleThreadedExecutor
from rclpy.context import Context
from rclpy.node import Node
from sensor_msgs.msg import JointState

from manyforge_ros.isaac_pose_observer import (
    ObservationDispatchSnapshot,
    SITE_CONFIG_VERSION,
)
from manyforge_ros.manager_scene_runtime import PoseObservationIntent
from manyforge_ros_bringup import pose_source_snapshot_publisher


_REPOSITORY_ROOT = Path(__file__).resolve().parents[2]
# A generated observer site document (the UR10e light scene's pose source).
_SITE_FIXTURE = Path(__file__).resolve().parent / "fixtures" / "pose_observer_site.json"


class _FakeDispatcher:
    def __init__(self) -> None:
        self.started = False
        self.closed = False
        self.intents: list[PoseObservationIntent] = []

    def start(self) -> None:
        self.started = True

    def submit(self, intent: PoseObservationIntent) -> None:
        self.intents.append(intent)

    def close(self, *, timeout_s: float = 6.0) -> bool:
        del timeout_s
        self.closed = True
        return True

    def snapshot(self) -> ObservationDispatchSnapshot:
        return ObservationDispatchSnapshot(
            running=self.started and not self.closed,
            pending=0,
            inflight=False,
            submitted=len(self.intents),
            superseded=0,
            delivered=len(self.intents),
            retries=0,
            expired=0,
            joins=1 if self.started else 0,
            last_error_code="",
        )


class _FakeSink:
    def __init__(self, _node: object, component: str, stream_id: str) -> None:
        self.component = component
        self.stream_id = stream_id
        self.stamps: list[int | None] = []

    def record(self, stamp_ns: int | None = None) -> None:
        self.stamps.append(stamp_ns)


class _FakeSinks:
    def __init__(self) -> None:
        self.by_stream: dict[str, _FakeSink] = {}

    def __call__(self, node: object, component: str, stream_id: str) -> _FakeSink:
        sink = _FakeSink(node, component, stream_id)
        self.by_stream[stream_id] = sink
        return sink


def _write_joint_config(path: Path) -> None:
    path.write_text(
        json.dumps(
            {
                "api_version": SITE_CONFIG_VERSION,
                "cell_id": "cell.1",
                "detection3d_sources": [],
                "joint_state": {
                    "eligible": False,
                    "lifetime_ns": 1_000_000_000,
                    "object_id": "robot.1",
                    "policy_id": "viewer.measured_robot",
                    "required_joint_names": ["joint_a", "joint_b"],
                    "topic": "/isaac_joint_states",
                },
                "simulation_entities": [],
                "simulation_poll_period_ms": 250,
                "source_id": "isaac.observer",
            },
            separators=(",", ":"),
            sort_keys=True,
        ),
        encoding="utf-8",
    )


@pytest.mark.parametrize("epoch_base", ["", "manager.base.27"])
def test_publisher_forwards_ros_owner_base_and_keeps_unmanaged_default(
    tmp_path, monkeypatch, epoch_base
) -> None:
    config_path = tmp_path / "site.json"
    _write_joint_config(config_path)
    dispatcher = _FakeDispatcher()
    captured = []

    def for_manager_root(**kwargs):
        captured.append(kwargs)
        return dispatcher

    monkeypatch.setattr(
        pose_source_snapshot_publisher.ObservationDispatcher,
        "for_manager_root",
        for_manager_root,
    )
    rclpy.init(args=["--ros-args", "-p", f"source_epoch_base:={epoch_base}"] if epoch_base else [])
    publisher = None
    try:
        publisher = pose_source_snapshot_publisher.PoseSourceSnapshotPublisher(
            site_config_path=config_path,
            manager_run_root=tmp_path,
        )
        factory = captured[0]["source_epoch_factory"]
        if epoch_base:
            assert factory() == "manager.base.27.1"
            assert factory() == "manager.base.27.2"
        else:
            assert factory is None
        assert captured[0]["manager_run_root"] == tmp_path
    finally:
        if publisher is not None:
            publisher.destroy_node()
        rclpy.shutdown()


def test_ros_joint_state_adapter_forwards_good_and_unknown_manager_intents(
    tmp_path: Path,
) -> None:
    config_path = tmp_path / "site.json"
    _write_joint_config(config_path)
    dispatcher = _FakeDispatcher()
    sinks = _FakeSinks()
    rclpy.init()
    publisher: pose_source_snapshot_publisher.PoseSourceSnapshotPublisher | None = (
        None
    )
    source: Node | None = None
    executor = SingleThreadedExecutor()
    try:
        publisher = pose_source_snapshot_publisher.PoseSourceSnapshotPublisher(
            site_config_path=config_path,
            manager_run_root=tmp_path,
            dispatcher_factory=lambda _root, _config, _callback: dispatcher,
            stream_sink_factory=sinks,
        )
        # One sink per binding, on the component's (source_id) streams.
        assert set(sinks.by_stream) == {"poses/robot.1/viewer.measured_robot"}
        sink = sinks.by_stream["poses/robot.1/viewer.measured_robot"]
        assert sink.component == "isaac.observer"
        source = Node("manyforge_pose_observer_joint_test_source")
        joint_publisher = source.create_publisher(
            JointState, "/isaac_joint_states", 1
        )
        executor.add_node(publisher)
        executor.add_node(source)
        publisher.start()

        valid = JointState()
        valid.header.stamp.sec = 12
        valid.header.stamp.nanosec = 34
        valid.name = ["joint_b", "extra", "joint_a"]
        valid.position = [0.2, 9.0, 0.1]
        joint_publisher.publish(valid)
        _spin_until(executor, lambda: len(dispatcher.intents) >= 1)
        # The submitted good observation is one sample at its header stamp.
        assert sink.stamps == [12_000_000_034]

        observed = dispatcher.intents[0]
        assert observed.quality == "good"
        assert observed.eligible is False
        assert observed.payload_value()["joint_names"] == ["joint_a", "joint_b"]
        assert observed.payload_value()["positions"] == [0.1, 0.2]

        invalid = JointState()
        invalid.name = ["joint_a"]
        invalid.position = [0.1]
        joint_publisher.publish(invalid)
        _spin_until(executor, lambda: len(dispatcher.intents) >= 2)

        unknown = dispatcher.intents[1]
        assert unknown.quality == "unknown"
        assert unknown.eligible is False
        assert unknown.payload_value()["source_error"]["code"] == (
            "joint_set_incomplete"
        )
        # An unknown intent is no stream sample.
        assert sink.stamps == [12_000_000_034]
    finally:
        if publisher is not None:
            assert publisher.stop()
        for node in (source, publisher):
            if node is not None:
                executor.remove_node(node)
                node.destroy_node()
        executor.shutdown()
        if rclpy.ok():
            rclpy.shutdown()
    assert dispatcher.started is True
    assert dispatcher.closed is True


def test_simulation_auxiliary_node_uses_the_entrypoint_private_context(
    tmp_path: Path,
) -> None:
    context = Context()
    rclpy.init(context=context)
    dispatcher = _FakeDispatcher()
    publisher: pose_source_snapshot_publisher.PoseSourceSnapshotPublisher | None = (
        None
    )
    try:
        publisher = pose_source_snapshot_publisher.PoseSourceSnapshotPublisher(
            site_config_path=_SITE_FIXTURE,
            manager_run_root=tmp_path,
            dispatcher_factory=lambda _root, _config, _callback: dispatcher,
            simulation_client_factory=lambda node, _timeout_s: node,
            context=context,
        )

        assert publisher.context is context
        assert len(publisher.auxiliary_nodes) == 1
        assert publisher.auxiliary_nodes[0].context is context
    finally:
        if publisher is not None:
            for auxiliary in publisher.auxiliary_nodes:
                auxiliary.destroy_node()
            publisher.destroy_node()
        if context.ok():
            rclpy.shutdown(context=context)


def test_simulation_capture_waits_for_attached_private_executor_spin(
    tmp_path: Path,
) -> None:
    context = Context()
    rclpy.init(context=context)
    dispatcher = _FakeDispatcher()
    captures = threading.Event()
    client_cancelled = threading.Event()
    client_closed = threading.Event()

    class _SimulationClient:
        def capture(self, **_kwargs: object) -> object:
            captures.set()
            assert client_cancelled.wait(timeout=2.0)
            raise RuntimeError("bounded cancelled test capture")

        def cancel(self) -> None:
            client_cancelled.set()

        def close(self) -> None:
            assert captures.is_set()
            assert client_cancelled.is_set()
            client_closed.set()

    simulation_client = _SimulationClient()

    publisher: pose_source_snapshot_publisher.PoseSourceSnapshotPublisher | None = (
        None
    )
    executor = SingleThreadedExecutor(context=context)
    spin_thread: threading.Thread | None = None
    try:
        publisher = pose_source_snapshot_publisher.PoseSourceSnapshotPublisher(
            site_config_path=_SITE_FIXTURE,
            manager_run_root=tmp_path,
            dispatcher_factory=lambda _root, _config, _callback: dispatcher,
            simulation_client_factory=lambda _node, _timeout_s: simulation_client,
            context=context,
        )
        executor.add_node(publisher)
        for auxiliary in publisher.auxiliary_nodes:
            executor.add_node(auxiliary)
        publisher.start()

        assert not captures.wait(timeout=0.1)
        spin_thread = threading.Thread(target=executor.spin)
        spin_thread.start()
        assert captures.wait(timeout=2.0)
    finally:
        stopped = None
        if publisher is not None:
            stopped = publisher.stop()
            for auxiliary in publisher.auxiliary_nodes:
                executor.remove_node(auxiliary)
                auxiliary.destroy_node()
            executor.remove_node(publisher)
            publisher.destroy_node()
        executor.shutdown()
        if spin_thread is not None:
            spin_thread.join()
        if context.ok():
            rclpy.shutdown(context=context)
        # Asserted only after the spin thread is joined (OD-259).
        if publisher is not None:
            assert stopped
            assert client_cancelled.is_set()
            assert client_closed.is_set()
            assert dispatcher.intents == []


class _RecordingStreamSinks:
    """Real ``ComponentStreamSink`` objects whose wire messages are kept."""

    def __init__(self) -> None:
        self.published: dict[str, list[int]] = {}

    def __call__(self, node: object, component: str, stream_id: str) -> object:
        from manyforge_ros.component_stream_health import ComponentStreamSink

        published = self.published.setdefault(stream_id, [])

        class _Sink(ComponentStreamSink):
            def _publish(self, stamp_ns) -> None:
                published.append(stamp_ns)

        return _Sink(node, component, stream_id, heartbeat_period_ns=0)


@pytest.mark.parametrize("entity_stamp_ns", [None, 0])
def test_relative_reference_is_read_with_its_object_in_one_batch(
    tmp_path: Path,
    entity_stamp_ns: int | None,
) -> None:
    from types import SimpleNamespace

    from manyforge_ros.scene_mirror_probe import PoseSnapshot

    gripper = (
        "/World/ur10e_robotiq2f_140_ROS/ur10e_robotiq2f_140/"
        "ee_link/robotiq_arg2f_base_link"
    )
    quarter = (0.0, 0.0, 2.0**-0.5, 2.0**-0.5)
    batches: list[tuple[str, ...]] = []

    class _BatchClient:
        def capture_entity_states(self, *, entity_names):
            batches.append(tuple(entity_names))
            return SimpleNamespace(
                errors=(),
                entities=(
                    SimpleNamespace(
                        name=gripper,
                        pose=PoseSnapshot(
                            "robotiq_arg2f_base_link",
                            entity_stamp_ns,
                            (1.0, 0.0, 0.5),
                            quarter,
                        ),
                        errors=(),
                    ),
                    SimpleNamespace(
                        name="/mac_n_cheese_centered",
                        pose=PoseSnapshot(
                            "mac_n_cheese_centered",
                            entity_stamp_ns,
                            (1.0, 0.02, 0.25),
                            (0.0, 0.0, 0.0, 1.0),
                        ),
                        errors=(),
                    ),
                ),
            )

        def capture(self, **_kwargs: object) -> object:
            raise AssertionError("a referenced poll must use the batch read")

    context = Context()
    rclpy.init(context=context)
    dispatcher = _FakeDispatcher()
    sinks = _RecordingStreamSinks()
    executor = SingleThreadedExecutor(context=context)
    publisher = pose_source_snapshot_publisher.PoseSourceSnapshotPublisher(
        site_config_path=_SITE_FIXTURE,
        manager_run_root=tmp_path,
        dispatcher_factory=lambda _root, _config, _callback: dispatcher,
        simulation_client_factory=lambda _node, _timeout_s: _BatchClient(),
        stream_sink_factory=sinks,
        context=context,
    )
    spin_thread = threading.Thread(target=executor.spin)
    try:
        executor.add_node(publisher)
        for auxiliary in publisher.auxiliary_nodes:
            executor.add_node(auxiliary)
        publisher.start()
        spin_thread.start()
        deadline = time.monotonic() + 5.0
        while (
            time.monotonic() < deadline
            and sum(
                intent.object_id == "isaac_cheese_box"
                for intent in dispatcher.intents
            )
            < 3
        ):
            time.sleep(0.01)
    finally:
        stopped = publisher.stop()
        for auxiliary in publisher.auxiliary_nodes:
            executor.remove_node(auxiliary)
            auxiliary.destroy_node()
        executor.remove_node(publisher)
        publisher.destroy_node()
        executor.shutdown()
        spin_thread.join()
        if context.ok():
            rclpy.shutdown(context=context)
        # Asserted only after the spin thread is joined (OD-259).
        assert stopped

    assert batches and batches[0] == (gripper, "/mac_n_cheese_centered")
    cheese = next(
        intent.payload_value()
        for intent in dispatcher.intents
        if intent.object_id == "isaac_cheese_box"
    )
    assert cheese["kind"] == "simulation_entity_pose_with_references.v1"
    assert cheese["pose"]["position_m"] == [1.0, 0.02, 0.25]
    assert len(cheese["references"]) == 1
    reference = cheese["references"][0]
    assert reference["controllable_component_id"] == "isaac_ur10e_light_robot"
    assert reference["command_target_id"] == "gripper"
    assert reference["gripper_link"] == "robotiq_base_link"
    assert reference["coherent"] is True
    assert reference["link"] == "robotiq_base_link"
    assert reference["pose_in_reference"]["position_m"] == pytest.approx(
        [0.02, 0.0, -0.25]
    )
    assert reference["pose_in_reference"]["orientation_xyzw"] == pytest.approx(
        [0.0, 0.0, -(2.0**-0.5), 2.0**-0.5]
    )
    tcp = next(
        intent.payload_value()
        for intent in dispatcher.intents
        if intent.policy_id == "viewer.measured_tcp"
    )
    assert tcp["kind"] == "simulation_entity_pose"
    # Each submitted simulation pose is one sample of its own binding's
    # stream. These entity poses carry no stamp (live Isaac: stamp 0), so
    # every poll is an arrival sample ("0" on the wire); a zero stamp must
    # not freeze the stream after its first sample (live r10-E: stale).
    for stream_id in (
        "poses/isaac_cheese_box",
        "poses/isaac_ur10e_light_robot/viewer.measured_tcp",
    ):
        published = sinks.published[stream_id]
        assert len(published) >= 3 and set(published) == {0}


class _EndedNow(Exception):
    """Raised by the test's stand-in for ``os._exit``."""

    def __init__(self, status: int) -> None:
        super().__init__(status)
        self.status = status


def _end_now(status: int) -> None:
    raise _EndedNow(status)


@pytest.mark.parametrize(
    ("spin_failure", "status"),
    ((KeyboardInterrupt, 1), (RuntimeError("source lost"), 78)),
)
def test_entrypoint_does_not_teardown_nodes_while_polling_worker_is_live(
    monkeypatch,
    capsys,
    spin_failure: BaseException | type[BaseException],
    status: int,
) -> None:
    events: list[str] = []

    class _Context:
        def ok(self) -> bool:
            return True

    class _Auxiliary:
        def destroy_node(self) -> None:
            events.append("auxiliary:destroy")

    auxiliary = _Auxiliary()

    class _Publisher:
        auxiliary_nodes = (auxiliary,)

        def __init__(self, *, context: _Context) -> None:
            del context

        def start(self) -> None:
            events.append("publisher:start")

        def stop(self) -> bool:
            events.append("publisher:stop-incomplete")
            return False

        def destroy_node(self) -> None:
            events.append("publisher:destroy")

    class _Executor:
        def __init__(self, *, context: _Context) -> None:
            del context

        def add_node(self, _node: object) -> None:
            pass

        def remove_node(self, _node: object) -> None:
            events.append("executor:remove")

        def spin(self) -> None:
            raise spin_failure

        def shutdown(self, *, timeout_sec: float) -> None:
            del timeout_sec
            events.append("executor:shutdown")

    monkeypatch.setattr(pose_source_snapshot_publisher, "Context", _Context)
    monkeypatch.setattr(
        pose_source_snapshot_publisher, "PoseSourceSnapshotPublisher", _Publisher
    )
    monkeypatch.setattr(
        pose_source_snapshot_publisher, "SingleThreadedExecutor", _Executor
    )
    monkeypatch.setattr(pose_source_snapshot_publisher.rclpy, "init", lambda **_: None)
    monkeypatch.setattr(
        pose_source_snapshot_publisher.rclpy,
        "shutdown",
        lambda **_: events.append("context:shutdown"),
    )

    monkeypatch.setattr(pose_source_snapshot_publisher, "_exit_now", _end_now)

    # OD-236: the process ends at once with the failure's status; no teardown
    # and no interpreter finalization under the live worker.
    with pytest.raises(_EndedNow) as ended:
        pose_source_snapshot_publisher.main([])
    assert ended.value.status == status
    assert events == ["publisher:start", "publisher:stop-incomplete"]
    expected_err = "" if status == 1 else "isaac_pose_observer_failed: source lost\n"
    assert capsys.readouterr().err == expected_err


def test_entrypoint_that_stops_cleanly_tears_down_and_returns(monkeypatch) -> None:
    events: list[str] = []

    class _Context:
        def ok(self) -> bool:
            return True

    class _Publisher:
        auxiliary_nodes = ()

        def __init__(self, *, context: _Context) -> None:
            del context

        def start(self) -> None:
            events.append("publisher:start")

        def stop(self) -> bool:
            events.append("publisher:stop")
            return True

        def destroy_node(self) -> None:
            events.append("publisher:destroy")

    class _Executor:
        def __init__(self, *, context: _Context) -> None:
            del context

        def add_node(self, _node: object) -> None:
            pass

        def remove_node(self, _node: object) -> None:
            events.append("executor:remove")

        def spin(self) -> None:
            raise KeyboardInterrupt

        def shutdown(self, *, timeout_sec: float) -> None:
            del timeout_sec
            events.append("executor:shutdown")

    monkeypatch.setattr(pose_source_snapshot_publisher, "Context", _Context)
    monkeypatch.setattr(
        pose_source_snapshot_publisher, "PoseSourceSnapshotPublisher", _Publisher
    )
    monkeypatch.setattr(
        pose_source_snapshot_publisher, "SingleThreadedExecutor", _Executor
    )
    monkeypatch.setattr(pose_source_snapshot_publisher.rclpy, "init", lambda **_: None)
    monkeypatch.setattr(
        pose_source_snapshot_publisher.rclpy,
        "shutdown",
        lambda **_: events.append("context:shutdown"),
    )
    monkeypatch.setattr(pose_source_snapshot_publisher, "_exit_now", _end_now)

    assert pose_source_snapshot_publisher.main([]) == 0
    assert events == [
        "publisher:start",
        "publisher:stop",
        "executor:remove",
        "publisher:destroy",
        "executor:shutdown",
        "context:shutdown",
    ]


def test_simulation_worker_future_completes_on_single_threaded_executor() -> None:
    from std_srvs.srv import Trigger

    from manyforge_ros.scene_mirror_probe import SimulationSceneMirrorClient

    context = Context()
    rclpy.init(context=context)
    node = Node("pose_source_single_executor_service_test", context=context)
    executor = SingleThreadedExecutor(context=context)
    executor.add_node(node)
    client = SimulationSceneMirrorClient(node, service_timeout_s=2.0)
    service_name = "/pose_source_single_executor_service_test/read"
    completed = threading.Event()
    replies: list[object] = []
    errors: list[Exception] = []

    def respond(_request: object, response: object) -> object:
        response.success = True
        response.message = "completed on the attached executor"
        return response

    service = node.create_service(Trigger, service_name, respond)

    def capture() -> None:
        try:
            replies.append(
                client._call_service(service_name, Trigger, Trigger.Request())
            )
        except Exception as error:
            errors.append(error)
        finally:
            completed.set()

    spinner = threading.Thread(target=executor.spin)
    worker = threading.Thread(target=capture, daemon=True)
    try:
        spinner.start()
        deadline = time.monotonic() + 2.0
        while not executor.is_spinning and time.monotonic() < deadline:
            time.sleep(0.001)
        assert executor.is_spinning
        worker.start()
        assert completed.wait(timeout=3.0)
        worker.join(timeout=1.0)
        assert not worker.is_alive()
        assert errors == []
        assert len(replies) == 1 and replies[0].success
    finally:
        client.cancel()
        if worker.ident is not None:
            worker.join(timeout=3.0)
        worker_stopped = not worker.is_alive()
        if worker_stopped:
            client.close()
        executor.shutdown()
        spinner.join()
        executor.remove_node(node)
        node.destroy_service(service)
        node.destroy_node()
        if context.ok():
            rclpy.shutdown(context=context)
        # Asserted only after the spin thread is joined (OD-259).
        assert worker_stopped


def test_pose_entity_create_task_failure_reports_owner_fault() -> None:
    scheduling_error = RuntimeError("executor trigger failed")
    operations: list[str] = []
    calls: list[object] = []

    def fail_create_task(task: object) -> None:
        calls.append(task)
        raise scheduling_error

    publisher = SimpleNamespace(
        _simulation_node=SimpleNamespace(
            executor=SimpleNamespace(is_spinning=True, create_task=fail_create_task)
        ),
        _simulation_owner_fault=threading.Event(),
    )
    with pytest.raises(pose_source_snapshot_publisher._EntityOperationOwnerUnavailable) as exc:
        pose_source_snapshot_publisher.PoseSourceSnapshotPublisher._dispatch_simulation_entity_operation(
            publisher, lambda: operations.append("ran")
        )

    assert exc.value.__cause__ is scheduling_error
    assert publisher._simulation_owner_fault.is_set()
    assert len(calls) == 1
    assert operations == []


def test_pose_simulation_client_entities_use_owner_executor(tmp_path: Path) -> None:
    from std_srvs.srv import Trigger

    context = Context()
    rclpy.init(context=context)
    dispatcher = _FakeDispatcher()
    executor = SingleThreadedExecutor(context=context)
    publisher = pose_source_snapshot_publisher.PoseSourceSnapshotPublisher(
        site_config_path=_SITE_FIXTURE,
        manager_run_root=tmp_path,
        dispatcher_factory=lambda _root, _config, _callback: dispatcher,
        stream_sink_factory=_FakeSinks(),
        context=context,
    )
    auxiliary = publisher.auxiliary_nodes[0]
    owner_threads: list[int] = []
    client_operation_threads: list[tuple[str, int]] = []
    completed = threading.Event()
    replies: list[object] = []
    errors: list[Exception] = []

    def respond(_request: object, response: object) -> object:
        owner_threads.append(threading.get_ident())
        response.success = True
        response.message = "completed on the pose owner executor"
        return response

    service = auxiliary.create_service(
        Trigger,
        "/pose_source_owner_executor_service_test/read",
        respond,
    )
    create_client = auxiliary.create_client
    destroy_client = auxiliary.destroy_client

    def tracked_create_client(*args: object, **kwargs: object) -> object:
        client_operation_threads.append(("create", threading.get_ident()))
        return create_client(*args, **kwargs)

    def tracked_destroy_client(client: object) -> None:
        client_operation_threads.append(("destroy", threading.get_ident()))
        destroy_client(client)

    auxiliary.create_client = tracked_create_client
    auxiliary.destroy_client = tracked_destroy_client
    executor.add_node(publisher)
    executor.add_node(auxiliary)

    client = publisher._simulation_client

    def capture() -> None:
        try:
            replies.append(
                client._call_service(
                    "/pose_source_owner_executor_service_test/read",
                    Trigger,
                    Trigger.Request(),
                )
            )
        except Exception as error:
            errors.append(error)
        finally:
            completed.set()

    spinner = threading.Thread(target=executor.spin)
    worker = threading.Thread(target=capture, daemon=True)
    try:
        spinner.start()
        deadline = time.monotonic() + 2.0
        while not executor.is_spinning and time.monotonic() < deadline:
            time.sleep(0.001)
        assert executor.is_spinning
        worker.start()
        assert completed.wait(timeout=3.0)
        worker.join(timeout=1.0)
        assert not worker.is_alive()
        assert errors == []
        assert len(replies) == 1 and replies[0].success
        assert owner_threads
        assert client_operation_threads == [("create", owner_threads[0])]

        # The foreign lifecycle caller waits for close to run on the same
        # executor thread; no ROS entity work happens on the poll worker.
        client.close()
        assert client_operation_threads == [
            ("create", owner_threads[0]),
            ("destroy", owner_threads[0]),
        ]
    finally:
        client.cancel()
        if worker.ident is not None:
            worker.join(timeout=3.0)
        worker_stopped = not worker.is_alive()
        if worker_stopped and not client._closed:
            client.close()
        executor.shutdown()
        spinner.join()
        executor.remove_node(auxiliary)
        executor.remove_node(publisher)
        auxiliary.destroy_service(service)
        auxiliary.destroy_node()
        publisher.destroy_node()
        if context.ok():
            rclpy.shutdown(context=context)
        # Asserted only after the spin thread is joined (OD-259).
        assert worker_stopped


def test_entrypoint_has_no_retired_composer_or_deployment_owner_surface() -> None:
    source = Path(pose_source_snapshot_publisher.__file__).read_text(
        encoding="utf-8"
    )
    for retired in (
        "composer_url",
        "urllib.request",
        "manyforge_behavior.deployment",
        "apply_policy",
        "isaac_demo_supervisor",
    ):
        assert retired not in source
    assert "ObservationDispatcher.for_manager_root" in source
    assert "DepthOneSubscriptionAdapter" in source
    assert "capture_simulation_entity_poses" in source
    # The Manager-side configuration check is gone with its only caller.
    assert "--check-config" not in source


def _spin_until(
    executor: SingleThreadedExecutor,
    predicate,
    *,
    timeout_s: float = 2.0,
) -> None:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        executor.spin_once(timeout_sec=0.05)
        if predicate():
            return
    raise AssertionError("ROS pose observer did not receive the expected sample")


def _pose_source_launch_module():
    spec = importlib.util.spec_from_file_location(
        "pose_source_launch",
        _REPOSITORY_ROOT / "manyforge_ros_bringup/launch/pose_source.launch.py",
    )
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def test_pose_source_launch_runs_the_observer_with_the_host_parameters() -> None:
    module = _pose_source_launch_module()
    kwargs = module.node_kwargs(
        "/run/x/pose_source.json", "/run/manager", "isaac_scene_objects.ab12"
    )
    assert kwargs["executable"] == "pose_source_snapshot_publisher"
    assert kwargs["output"] == "screen"
    assert kwargs["parameters"] == [
        {
            "site_config_path": "/run/x/pose_source.json",
            "manager_run_root": "/run/manager",
            "source_epoch_base": "isaac_scene_objects.ab12",
        }
    ]
    for arguments in (
        ("relative.json", "/run/manager", "base"),
        ("/run/x/pose_source.json", "", "base"),
        ("/run/x/pose_source.json", "/run/manager", ""),
    ):
        with pytest.raises(ValueError):
            module.node_kwargs(*arguments)
    assert (
        "pose_source_snapshot_publisher = "
        "manyforge_ros_bringup.pose_source_snapshot_publisher:main"
    ) in (_REPOSITORY_ROOT / "manyforge_ros_bringup/setup.cfg").read_text(
        encoding="utf-8"
    )
