"""Hermetic tests of the gateway's manifest reload and of when the bridge asks
for it, against a local stub of the gateway and of ManyForge's graph route."""

from __future__ import annotations

from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import socket
import threading
from typing import Any, Iterator

import pytest

from manyforge_medkit_adapter.adapter import Bridge
from manyforge_medkit_adapter.faults import ErrorCatalog
from manyforge_medkit_adapter.gateway import (
    GATEWAY_UNREACHABLE,
    RELOADED,
    GatewayClient,
    reload_manifest,
)

SECRET = "s3cret"
RELOAD = "/api/v1/manifest/reload"
INVALID = {
    "error_code": "vendor-error",
    "vendor_code": "x-medkit-manifest-invalid",
    "message": "Manifest is invalid (1 errors); the previous manifest stays active",
    "parameters": {
        "manifest_path": "/var/lib/manyforge-medkit/manifest.yaml",
        "strict": True,
        "errors": [{"rule_id": "R007", "message": "Duplicate component ID: arm", "path": "components[2]"}],
        "warnings": [],
    },
}
STATUS = {
    "status": "active",
    "discovery_mode": "hybrid",
    "manifest_path": "/var/lib/manyforge-medkit/manifest.yaml",
    "statistics": {"areas_count": 1, "components_count": 3, "apps_count": 1, "functions_count": 0},
}


class _Stub:
    """The gateway's token and reload routes and ManyForge's graph route."""

    def __init__(self) -> None:
        self.requests: list[tuple[str, str, str | None, Any]] = []
        self.reload_answer: tuple[int, dict[str, Any]] = (200, STATUS)
        self.graph: dict[str, Any] = _graph()
        stub = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_args: Any) -> None:
                pass

            def _answer(self, status: int, body: dict[str, Any]) -> None:
                data = json.dumps(body).encode()
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def _body(self) -> Any:
                length = int(self.headers.get("Content-Length") or 0)
                return json.loads(self.rfile.read(length)) if length else None

            def do_GET(self) -> None:
                stub.requests.append(("GET", self.path, None, None))
                self._answer(200, stub.graph)

            def do_POST(self) -> None:
                body = self._body()
                stub.requests.append(("POST", self.path, self.headers.get("Authorization"), body))
                if self.path == "/api/v1/auth/authorize":
                    if body["client_secret"] != SECRET:
                        self._answer(
                            401, {"error": "invalid_client", "error_description": "Invalid client credentials"}
                        )
                        return
                    self._answer(200, {"access_token": "token-1", "token_type": "Bearer", "expires_in": 3600})
                    return
                if not self._authorized():
                    return
                self._answer(*stub.reload_answer)

            def _authorized(self) -> bool:
                if self.headers.get("Authorization") == "Bearer token-1":
                    return True
                self._answer(401, {"error": "invalid_token", "error_description": "Missing Authorization header"})
                return False

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.url = f"http://127.0.0.1:{self.server.server_address[1]}"
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def client(self, secret: str = SECRET) -> GatewayClient:
        return GatewayClient(self.url, "manyforge-bridge", secret, 5.0)

    def reloads(self) -> int:
        """The reload requests, token requests left out."""
        return sum(1 for _, path, _, _ in self.requests if path == RELOAD)


@pytest.fixture
def stub() -> Iterator[_Stub]:
    server = _Stub()
    yield server
    server.server.shutdown()
    server.server.server_close()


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


def _bridge(stub: _Stub, directory: Path) -> Bridge:
    return Bridge(
        stub.url,
        directory / "manifest.yaml",
        ErrorCatalog({}),
        _Ros(),
        stub.client(),
    )


def test_reload_takes_a_token_and_reports_the_new_tree(stub: _Stub):
    outcome = reload_manifest(stub.client())
    assert outcome.ok and outcome.code == RELOADED
    assert outcome.message == "1 areas, 3 components, 1 apps"
    assert [(method, path, token) for method, path, token, _ in stub.requests] == [
        ("POST", "/api/v1/auth/authorize", None),
        ("POST", RELOAD, "Bearer token-1"),
    ]


def test_a_refused_manifest_carries_the_gateway_code_and_its_errors(stub: _Stub):
    stub.reload_answer = (409, INVALID)
    outcome = reload_manifest(stub.client())
    assert not outcome.ok
    assert outcome.code == "x-medkit-manifest-invalid"
    assert outcome.message == INVALID["message"]
    assert outcome.errors == ("R007: Duplicate component ID: arm",)


def test_a_refused_token_stops_before_the_reload(stub: _Stub):
    outcome = reload_manifest(stub.client(secret="wrong"))
    assert (outcome.code, outcome.message) == ("invalid_client", "Invalid client credentials")
    assert stub.reloads() == 0


def test_a_gateway_that_does_not_listen_is_unreachable():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
    client = GatewayClient(f"http://127.0.0.1:{port}", "manyforge-bridge", SECRET, 5.0)
    assert reload_manifest(client).code == GATEWAY_UNREACHABLE


def test_the_bridge_reloads_once_per_changed_manifest_and_at_first_connect(stub: _Stub, tmp_path: Path):
    bridge = _bridge(stub, tmp_path)

    # First connect: the manifest is written and reloaded.
    bridge.handle(_shell(), True)
    assert (tmp_path / "manifest.yaml").exists()
    assert stub.reloads() == 1

    # Same applied cell: nothing written, nothing sent; a reconnect neither.
    bridge.handle(_shell(), False)
    bridge.handle(_shell(), True)
    assert stub.reloads() == 1

    # An Apply that adds a component: one reload.
    stub.graph = _graph(components=("arm", "gripper"), revision="graph.2")
    bridge.handle(_shell("graph.2"), False)
    assert stub.reloads() == 2

    # An Apply whose manifest comes out the same (only the bundle differs):
    # nothing sent.
    stub.graph = {**_graph(components=("arm", "gripper"), revision="graph.2"), "retained_bundle_id": "bundle.2"}
    bridge.handle(_shell("graph.2", "bundle.2"), False)
    assert stub.reloads() == 2
    assert sum(1 for method, _, _, _ in stub.requests if method == "GET") == 3


def test_the_bridge_reloads_at_first_connect_even_without_a_change(stub: _Stub, tmp_path: Path):
    bridge = _bridge(stub, tmp_path)
    shell = _shell()
    shell["runtime"]["sections"]["manager"]["payload"]["manager_ready"] = False
    bridge.handle(shell, True)
    assert not (tmp_path / "manifest.yaml").exists()
    assert stub.reloads() == 1


def test_a_refused_reload_is_logged_and_not_retried(
    stub: _Stub, tmp_path: Path, caplog: pytest.LogCaptureFixture
):
    stub.reload_answer = (409, INVALID)
    bridge = _bridge(stub, tmp_path)
    bridge.handle(_shell(), True)
    bridge.handle(_shell(), False)
    assert stub.reloads() == 1
    assert "x-medkit-manifest-invalid" in caplog.text
    assert "R007: Duplicate component ID: arm" in caplog.text
