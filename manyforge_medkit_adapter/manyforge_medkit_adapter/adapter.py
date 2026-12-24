"""The ros2_medkit bridge process (OD-522, OD-559 (3)).

A thin adapter outside ManyForge's core and execution path. It follows the
control WebSocket read-only, reports ManyForge's component faults and alarms
through the fault manager's ``~/report_fault`` (reconciling against
``~/list_faults`` on each connect), writes the gateway's entity manifest
when an Apply completes and starts the gateway again to read it, and
publishes the per-entity configuration and state topics. One-way: nothing
from medkit reaches ManyForge.

Runs in the optional medkit container (Dockerfile.medkit), next to the fault
manager; the gateway is its child process.
"""

from __future__ import annotations

import argparse
import json
import logging
import os
from pathlib import Path
import sys
import threading
import time
from typing import Any, Final
from urllib.request import urlopen
import uuid

from .faults import OPEN_STATUSES, ErrorCatalog, FaultMapper, FaultReport, open_manyforge_faults
from .gateway import GatewayProcess
from .manifest import build_manifest, write_manifest
from .stream import ControlStreamClosed, follow
from .topics import EntityTopics, applied_identity

_LOGGER = logging.getLogger("manyforge_medkit_bridge")
# A fault manager that does not answer a request within this time is lost
# (OD-214: a time limit only for a lost peer); the bridge exits and its
# container restarts it, which reconciles on connect.
SERVICE_LOST_PEER_S: Final = 10.0
RECONNECT_PAUSE_S: Final = 1.0
EXIT_PEER_LOST: Final = 69


class FaultManagerLost(RuntimeError):
    pass


class _RosSide:
    """rclpy, the fault manager's services and the topic publishers."""

    def __init__(self, fault_manager: str) -> None:
        import rclpy
        from rclpy.executors import SingleThreadedExecutor
        from rclpy.qos import DurabilityPolicy, QoSProfile, ReliabilityPolicy
        from ros2_medkit_msgs.srv import ListFaults, ReportFault
        from std_msgs.msg import String

        rclpy.init()
        self._node = rclpy.create_node("manyforge_medkit_bridge")
        self._report = self._node.create_client(ReportFault, f"{fault_manager}/report_fault")
        self._list = self._node.create_client(ListFaults, f"{fault_manager}/list_faults")
        self._ReportFault, self._ListFaults, self._String = ReportFault, ListFaults, String
        self._latched = QoSProfile(
            depth=1,
            reliability=ReliabilityPolicy.RELIABLE,
            durability=DurabilityPolicy.TRANSIENT_LOCAL,
        )
        self._volatile = QoSProfile(depth=1, reliability=ReliabilityPolicy.RELIABLE)
        executor = SingleThreadedExecutor()
        executor.add_node(self._node)
        threading.Thread(target=executor.spin, name="medkit-ros", daemon=True).start()
        for client in (self._report, self._list):
            while not client.wait_for_service(timeout_sec=5.0):
                _LOGGER.info("waiting for %s", client.srv_name)

    def _call(self, client: Any, request: Any) -> Any:
        done = threading.Event()
        future = client.call_async(request)
        future.add_done_callback(lambda _future: done.set())
        if not done.wait(SERVICE_LOST_PEER_S):
            raise FaultManagerLost(f"{client.srv_name} did not answer")
        return future.result()

    def report(self, report: FaultReport) -> None:
        request = self._ReportFault.Request()
        request.fault_code = report.fault_code
        request.event_type = report.event_type
        request.severity = report.severity
        request.description = report.description
        request.source_id = report.source_id
        if not self._call(self._report, request).accepted:
            _LOGGER.warning("fault manager refused %s", report)

    def open_faults(self) -> list[Any]:
        request = self._ListFaults.Request()
        request.statuses = list(OPEN_STATUSES)
        return list(self._call(self._list, request).faults)

    # PublisherFactory
    def create(self, topic: str, *, latched: bool) -> "_StringPublisher":
        return _StringPublisher(
            self._node.create_publisher(
                self._String, topic, self._latched if latched else self._volatile
            ),
            self._String,
        )

    def destroy(self, publisher: Any) -> None:
        self._node.destroy_publisher(publisher.raw)


class _StringPublisher:
    """A ``std_msgs/msg/String`` publisher behind the ``Publisher`` seam."""

    def __init__(self, raw: Any, message: Any) -> None:
        self.raw = raw
        self._message = message

    def get_subscription_count(self) -> int:
        return self.raw.get_subscription_count()

    def publish(self, text: str) -> None:
        self.raw.publish(self._message(data=text))


class Bridge:
    def __init__(
        self,
        base_url: str,
        manifest_path: Path,
        catalog: ErrorCatalog,
        ros: Any,
        gateway: GatewayProcess,
    ) -> None:
        self._base_url = base_url.rstrip("/")
        self._manifest_path = manifest_path
        self._ros = ros
        self._gateway = gateway
        self._mapper = FaultMapper(catalog)
        self._topics = EntityTopics(ros)
        self._applied: tuple[str, str, str] | None = None

    def _manager_graph(self) -> dict[str, Any]:
        with urlopen(f"{self._base_url}/api/manager/graph", timeout=SERVICE_LOST_PEER_S) as reply:
            return json.load(reply)

    def handle(self, shell: dict[str, Any], first: bool) -> None:
        identity = applied_identity(shell)
        manifest_changed = False
        if identity is not None and identity != self._applied:
            graph = self._manager_graph()
            if (graph["cell_graph"]["cell_id"], graph["graph_revision"],
                    graph["retained_bundle_id"]) == identity:
                if write_manifest(self._manifest_path, build_manifest(graph)):
                    _LOGGER.info("manifest written for %s", identity)
                    manifest_changed = True
                self._topics.configure(graph)
                self._applied = identity
            # Otherwise the Manager moved on between the stream value and
            # the read; the next stream value carries the newer identity.
        if first:
            reports = self._mapper.reconcile(
                shell, open_manyforge_faults(self._ros.open_faults())
            )
        else:
            reports = self._mapper.update(shell)
        for report in reports:
            self._ros.report(report)
        self._topics.update(shell)
        # Last: the faults of this value never wait for the gateway.
        if manifest_changed:
            self._gateway.restart()


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="manyforge_medkit_bridge")
    parser.add_argument(
        "--manyforge-url",
        default=os.environ.get("MANYFORGE_URL", "http://127.0.0.1:9000"),
        help="ManyForge's public (Composer) URL",
    )
    parser.add_argument(
        "--manifest",
        type=Path,
        default=Path(os.environ.get("MANYFORGE_MEDKIT_MANIFEST", "/var/lib/manyforge-medkit/manifest.yaml")),
        help="the gateway's manifest file (discovery.manifest_path)",
    )
    parser.add_argument(
        "--error-catalog",
        type=Path,
        default=Path(os.environ.get("MANYFORGE_ERROR_CATALOG", "/opt/manyforge/error_catalog.tsv")),
    )
    parser.add_argument("--fault-manager", default="/fault_manager")
    parser.add_argument(
        "gateway_command",
        nargs="+",
        help="the medkit gateway's command line, after --",
    )
    arguments = parser.parse_args(argv)
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(name)s %(message)s")

    from websockets.exceptions import WebSocketException

    def gateway_ended(code: int) -> None:
        _LOGGER.error("the medkit gateway ended (%s)", code)
        os._exit(EXIT_PEER_LOST)

    gateway = GatewayProcess(arguments.gateway_command, gateway_ended)
    gateway.start()
    bridge = Bridge(
        arguments.manyforge_url,
        arguments.manifest,
        ErrorCatalog.load(arguments.error_catalog),
        _RosSide(arguments.fault_manager),
        gateway,
    )
    incarnation = uuid.uuid4().hex
    while True:
        try:
            follow(arguments.manyforge_url, incarnation, bridge.handle)
        except FaultManagerLost as error:
            _LOGGER.error("%s", error)
            return EXIT_PEER_LOST
        except (ControlStreamClosed, OSError, WebSocketException) as error:
            _LOGGER.warning("ManyForge control stream ended (%s); reconnecting", error)
        time.sleep(RECONNECT_PAUSE_S)


if __name__ == "__main__":
    sys.exit(main())
