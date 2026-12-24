"""Additional browser client origins: the CORS list and the /ws/control origin check."""

from __future__ import annotations

import json
import re
from pathlib import Path
from typing import Any

import pytest
from fastapi import WebSocketDisconnect
from fastapi.testclient import TestClient

from manyforge_composer.backend import headless_ws
from manyforge_composer.backend.app import create_app
from manyforge_composer.backend.security import (
    MAXIMUM_CLIENT_ORIGINS,
    SecurityConfig,
    parse_client_origins,
)
from manyforge_composer.backend.state import ComposerState

ADDED = "http://hmi.example:8080"


CASES = json.loads((Path(__file__).resolve().parents[2] / "tests/client_origin_cases.json").read_text())


@pytest.mark.parametrize("origin", CASES["valid"])
def test_valid_origins_are_accepted(origin: str) -> None:
    assert parse_client_origins(origin) == [origin]


@pytest.mark.parametrize("origin", [case for case in CASES["invalid"] if case and case == case.strip() and "," not in case])
def test_anything_but_an_origin_is_refused(origin: str) -> None:
    with pytest.raises(ValueError):
        parse_client_origins(origin)


def test_lists_are_split_trimmed_counted_and_deduplicated() -> None:
    assert parse_client_origins("") == []
    assert parse_client_origins(" , ") == []
    assert parse_client_origins("https://panel.local, http://192.168.1.50:3000") == [
        "https://panel.local", "http://192.168.1.50:3000"]
    with pytest.raises(ValueError):
        parse_client_origins("http://a.example,http://a.example")
    with pytest.raises(ValueError):
        parse_client_origins(",".join(f"http://h{index}.example" for index in range(MAXIMUM_CLIENT_ORIGINS + 1)))


def test_the_manager_test_holds_exactly_the_shared_cases() -> None:
    """The C++ gtest cannot read the JSON file; its copy must not drift."""
    text = (Path(__file__).resolve().parents[2]
            / "manyforge_component_manager/test/test_site_settings.cpp").read_text()
    for name in ("valid", "invalid"):
        block = re.search(
            rf"client-origin-cases:{name}:begin.*?\n(.*?)// client-origin-cases:{name}:end", text, re.S)
        assert block is not None
        assert re.findall(r'^\s*"([^"\n]*)",$', block[1], re.M) == CASES[name]


def test_the_mcp_transport_trusts_the_same_origins() -> None:
    """Added origins are explicitly trusted callers of the MCP transport too."""
    source = (Path(__file__).resolve().parents[1] / "backend/mcp_adapter.py").read_text()
    assert "allowed_origins=security.cors_origins" in source


def test_default_origins_are_unchanged_without_the_setting(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.delenv("MANYFORGE_CLIENT_ORIGINS", raising=False)
    monkeypatch.delenv("MANYFORGE_CORS_ORIGINS", raising=False)
    assert SecurityConfig.from_env().cors_origins == ["http://localhost:3000"]
    monkeypatch.setenv("MANYFORGE_CORS_ORIGINS", "http://localhost:3000,http://127.0.0.1:3000")
    assert SecurityConfig.from_env().cors_origins == ["http://localhost:3000", "http://127.0.0.1:3000"]


def test_client_origins_extend_the_cors_list(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("MANYFORGE_CLIENT_ORIGINS", f"{ADDED},http://localhost:3000")
    assert SecurityConfig.from_env().cors_origins == ["http://localhost:3000", ADDED]
    monkeypatch.setenv("MANYFORGE_CLIENT_ORIGINS", "*")
    with pytest.raises(ValueError):
        SecurityConfig.from_env()


def _preflight(client: TestClient, origin: str) -> Any:
    return client.options(
        "/api/health",
        headers={"Origin": origin, "Access-Control-Request-Method": "GET"},
    )


def test_a_listed_client_origin_passes_cors_and_others_do_not(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("MANYFORGE_CLIENT_ORIGINS", ADDED)
    client = TestClient(create_app(ComposerState(application_start_id=1), security=SecurityConfig.from_env()))
    allowed = _preflight(client, ADDED)
    assert allowed.headers.get("access-control-allow-origin") == ADDED
    assert "access-control-allow-origin" not in _preflight(client, "http://other.example:8080").headers


class _Source:
    """Stands in for the state source; the origin check comes first."""

    control_websocket_url = "ws://headless.test/ws/control"


def _control_client(monkeypatch: pytest.MonkeyPatch, security: SecurityConfig) -> tuple[TestClient, list[str]]:
    served: list[str] = []

    async def serve(websocket: Any, source: Any) -> None:
        served.append(websocket.headers.get("origin", ""))
        await websocket.accept()
        await websocket.close(code=1000)

    monkeypatch.setattr(headless_ws, "serve_headless_state", serve)
    state = ComposerState(application_start_id=0x3F9A0000000000A1, headless_client=_Source())  # type: ignore[arg-type]
    return TestClient(create_app(state, security=security)), served


def _connect(client: TestClient, origin: str | None) -> int | None:
    headers = {} if origin is None else {"origin": origin}
    try:
        with client.websocket_connect("/ws/control", headers=headers):
            return None
    except WebSocketDisconnect as error:
        return error.code


def test_control_session_origin_check_honours_the_added_origins(monkeypatch: pytest.MonkeyPatch) -> None:
    plain, served = _control_client(monkeypatch, SecurityConfig())
    assert _connect(plain, "http://localhost:3000") is None
    assert _connect(plain, ADDED) == 1008
    assert _connect(plain, None) is None  # no Origin header: not a browser
    assert served == ["http://localhost:3000", ""]
    extended, served = _control_client(
        monkeypatch, SecurityConfig(cors_origins=["http://localhost:3000", ADDED]))
    assert _connect(extended, ADDED) is None
    assert _connect(extended, "http://other.example:8080") == 1008
    assert served == [ADDED]
