"""Hermetic tests of the gateway process the bridge owns, and of when the
bridge starts it again, against ManyForge's graph as a local value."""

from __future__ import annotations

from pathlib import Path
import sys
import threading
import time
from typing import Any

import pytest

from manyforge_medkit_adapter import gateway as gateway_module
from manyforge_medkit_adapter.adapter import Bridge
from manyforge_medkit_adapter.faults import ErrorCatalog
from manyforge_medkit_adapter.gateway import GatewayProcess


def _graph(components: tuple[str, ...] = ("arm",), revision: str = "graph.1") -> dict[str, Any]:
    return {
        "schema_version": "manyforge.manager_graph_projection.v2",
        "graph_revision": revision,
        "retained_bundle_id": "bundle.1",
        "cell_graph": {
            "cell_id": "cell-a",
            "graph_revision": revision,
            "controllable_components": [
                {"controllable_component_id": c, "component_type_id": "robot", "runtime_unit_ids": []}
                for c in components
            ],
            "runtime_units": [],
        },
    }


def _shell(revision: str = "graph.1", bundle: str = "bundle.1") -> dict[str, Any]:
    return {
        "runtime": {
            "sections": {
                "manager": {
                    "payload": {
                        "cell_id": "cell-a",
                        "manager_ready": True,
                        "active": {"graph_revision": revision, "retained_bundle_id": bundle},
                        "runtime": {"observed_units": []},
                    }
                }
            }
        },
        "component_state": [],
        "alarms": {"alarms": [], "truncated": False},
        "cell_latch": {"latched": False, "causes": []},
        "run_readiness": {"can_execute": True, "blocked_reasons": []},
    }


class _Ros:
    """Fault manager services and topic publishers, unused here."""

    def report(self, _report: Any) -> None:
        pass

    def open_faults(self) -> list[Any]:
        return []

    def create(self, _topic: str, *, latched: bool) -> Any:
        class _Publisher:
            def get_subscription_count(self) -> int:
                return 0

            def publish(self, _text: str) -> None:
                pass

        return _Publisher()

    def destroy(self, _publisher: Any) -> None:
        pass


class _Gateway:
    """Counts the starts; what the manifest and the reports were at each."""

    def __init__(self) -> None:
        self.restarts = 0

    def restart(self) -> None:
        self.restarts += 1


def _bridge(monkeypatch: pytest.MonkeyPatch, directory: Path, gateway: Any, graphs: list[dict[str, Any]]) -> Bridge:
    bridge = Bridge("http://unused", directory / "manifest.yaml", ErrorCatalog({}), _Ros(), gateway)
    monkeypatch.setattr(bridge, "_manager_graph", lambda: graphs[-1])
    return bridge


def test_the_gateway_starts_again_only_when_the_manifest_changed(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
):
    gateway, graphs = _Gateway(), [_graph()]
    bridge = _bridge(monkeypatch, tmp_path, gateway, graphs)

    # First connect: the manifest is written and read.
    bridge.handle(_shell(), True)
    assert (tmp_path / "manifest.yaml").exists()
    assert gateway.restarts == 1

    # Same applied cell, and a reconnect: untouched.
    bridge.handle(_shell(), False)
    bridge.handle(_shell(), True)
    assert gateway.restarts == 1

    # An Apply that adds a component: once more.
    graphs.append(_graph(components=("arm", "gripper"), revision="graph.2"))
    bridge.handle(_shell("graph.2"), False)
    assert gateway.restarts == 2

    # An Apply whose manifest comes out the same (only the bundle differs).
    graphs.append({**graphs[-1], "retained_bundle_id": "bundle.2"})
    bridge.handle(_shell("graph.2", "bundle.2"), False)
    assert gateway.restarts == 2


def test_no_applied_cell_leaves_the_gateway_alone(monkeypatch: pytest.MonkeyPatch, tmp_path: Path):
    gateway = _Gateway()
    shell = _shell()
    shell["runtime"]["sections"]["manager"]["payload"]["manager_ready"] = False
    _bridge(monkeypatch, tmp_path, gateway, [_graph()]).handle(shell, True)
    assert not (tmp_path / "manifest.yaml").exists()
    assert gateway.restarts == 0


def _until(done: Any) -> None:
    deadline = time.monotonic() + 30.0
    while not done():
        assert time.monotonic() < deadline
        time.sleep(0.01)


# A stand-in gateway: notes each start, then runs until it is ended.
_RUN = "import sys, time; open(sys.argv[1], 'a').write('start\\n'); time.sleep(600)"
_DEAF = "import signal; signal.signal(signal.SIGTERM, signal.SIG_IGN); " + _RUN


@pytest.mark.parametrize("program", [_RUN, _DEAF])
def test_a_restart_replaces_the_process_and_is_not_an_end(
    program: str, monkeypatch: pytest.MonkeyPatch, tmp_path: Path
):
    monkeypatch.setattr(gateway_module, "STOP_GRACE_S", 0.2)
    starts, ends = tmp_path / "starts", []
    gateway = GatewayProcess([sys.executable, "-c", program, str(starts)], ends.append)
    gateway.start()
    _until(lambda: starts.exists() and starts.read_text() == "start\n")
    first = gateway._process
    gateway.restart()
    _until(lambda: starts.read_text() == "start\nstart\n")
    assert first is not None and first.returncode is not None  # ended, not left behind
    gateway.stop()
    assert ends == []


def test_a_gateway_that_ends_by_itself_is_reported():
    ended, codes = threading.Event(), []
    gateway = GatewayProcess([sys.executable, "-c", "raise SystemExit(3)"], lambda code: (codes.append(code), ended.set()))
    gateway.start()
    assert ended.wait(30.0)
    assert codes == [3]
