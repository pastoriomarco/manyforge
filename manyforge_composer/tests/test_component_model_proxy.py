"""Composer forwards the component model routes."""

from typing import Any

from fastapi import FastAPI
from fastapi.testclient import TestClient

from manyforge_composer.backend.routes_headless import create_headless_router
from manyforge_headless_api.client import HeadlessClientError


class _Headless:
    def __init__(self) -> None:
        self.calls: list[tuple[Any, ...]] = []

    def components(self):
        self.calls.append(("components",))
        return [{"component_id": "robot", "lifecycle": "enabled"}]

    def component_action(self, component_id, action):
        self.calls.append(("action", component_id, action))
        if action == "reboot":
            raise HeadlessClientError(
                "component_action_unsupported", "robot doesn't offer reboot", 409
            )
        return {"action": action}

    def component_actions(self, action, component_ids):
        self.calls.append(("group", action, component_ids))
        return {"action": action}

    def cell_latch(self):
        self.calls.append(("latch",))
        return {"latched": False, "causes": []}

    def io_signals(self):
        self.calls.append(("io",))
        return []

    def set_io_output(self, signal_id, value):
        self.calls.append(("set", signal_id, value))
        return {"outcome": "succeeded"}

    def global_rules(self):
        self.calls.append(("global_rules",))
        return {"schema_version": "manyforge.global_rules.v1", "global_rules": None}

    def operation_progress(self):
        self.calls.append(("operation_progress",))
        return {"schema_version": "manyforge.operation_progress.v1", "operation_progress": []}

    def versions(self):
        self.calls.append(("versions",))
        return {"schema_version": "manyforge.versions.v1", "software_version": "0.5.0", "image": None}

    def error_catalog(self):
        self.calls.append(("error_catalog",))
        return {"schema_version": "manyforge.error_catalog.v1", "rows": []}

    def authoring_admission(self):
        self.calls.append(("authoring_admission",))
        return {"admission_generation": 3}

    def program_readiness(self):
        self.calls.append(("readiness",))
        return {"can_execute": True, "can_resume": False, "blocked_reasons": []}


def _app(headless: _Headless) -> TestClient:
    app = FastAPI()
    app.include_router(create_headless_router(headless, object()))  # type: ignore[arg-type]
    return TestClient(app)


def test_component_model_routes_forward_unchanged() -> None:
    headless = _Headless()
    with _app(headless) as client:
        assert client.get("/api/components").json()[0]["component_id"] == "robot"
        action = client.post("/api/components/robot/actions", json={"action": "enable"})
        group = client.post("/api/components/actions", json={"action": "enable"})
        assert group.status_code == 422  # The caller names the components
        named = client.post(
            "/api/components/actions",
            json={"action": "disable", "component_ids": ["robot"]},
        )
        assert client.get("/api/cell/latch").json() == {"latched": False, "causes": []}
        assert client.get("/api/io").json() == []
        written = client.post("/api/io/robot%2FCO0/set", json={"value": True})
        readiness = client.get("/api/program/readiness")
    assert action.status_code == 202
    assert named.status_code == 202
    assert written.json() == {"outcome": "succeeded"}
    assert readiness.json()["can_execute"] is True
    assert headless.calls == [
        ("components",),
        ("action", "robot", "enable"),
        ("group", "disable", ["robot"]),
        ("latch",),
        ("io",),
        ("set", "robot/CO0", True),
        ("readiness",),
    ]


def test_component_action_refusal_keeps_its_code_and_unknown_actions_are_refused() -> None:
    headless = _Headless()
    with _app(headless) as client:
        refused = client.post("/api/components/robot/actions", json={"action": "reboot"})
        unknown = client.post("/api/components/robot/actions", json={"action": "dance"})
    assert refused.status_code == 409
    assert "component_action_unsupported" in refused.text
    assert unknown.status_code == 422
    assert headless.calls == [("action", "robot", "reboot")]


def test_shell_fact_and_version_reads_forward_unchanged() -> None:
    headless = _Headless()
    with _app(headless) as client:
        rules = client.get("/api/execution/global-rules").json()
        progress = client.get("/api/execution/operation-progress").json()
        running = client.get("/api/versions").json()
    assert rules == headless.global_rules()
    assert progress == headless.operation_progress()
    assert running == headless.versions()
    assert headless.calls[:3] == [("global_rules",), ("operation_progress",), ("versions",)]


def test_error_catalog_and_authoring_admission_reads_forward_unchanged() -> None:
    headless = _Headless()
    with _app(headless) as client:
        catalog = client.get("/api/error-catalog").json()
        admission = client.get("/api/cell/authoring-admission").json()
    assert catalog == headless.error_catalog()
    assert admission == headless.authoring_admission()
    assert headless.calls[:2] == [("error_catalog",), ("authoring_admission",)]
