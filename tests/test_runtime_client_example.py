"""The runtime client example speaks the documented REST and /ws/control calls.

The example (examples/runtime_client/runtime_client.py) runs here against
small in-process servers that answer like Composer; no ManyForge runs. To run
it against a real Mock-lane cell, see examples/runtime_client/README.md.
"""

from __future__ import annotations

import importlib.util
import json
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import threading
from urllib.parse import parse_qs, urlsplit

import pytest

_PATH = Path(__file__).resolve().parents[1] / "examples/runtime_client/runtime_client.py"
_SPEC = importlib.util.spec_from_file_location("runtime_client_example", _PATH)
assert _SPEC is not None and _SPEC.loader is not None
client_module = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(client_module)

START_ID = "0123456789abcdef"
CYCLE = {
    "state": "running", "program_run_id": 7, "cycle_generation": 4,
    "cycle_claim_generation": 2, "terminal_or_settlement_reference": None,
}
QUESTION = {
    "offer_id": "a" * 64, "offer_revision": 3, "message": "Continue?",
    "options": [{"option_id": "yes", "label": "Yes", "result": "continue"}],
}
ALARM = {
    "condition_id": "c-1", "activation_id": "act-1", "record_revision": 5,
    "acknowledgement_required": True, "acknowledged": False, "title": "Fault",
    "lifecycle_state": "active_unacknowledged",
}


class _Server:
    """Answers the routes of ``routes`` and records every request."""

    def __init__(self, routes: dict) -> None:
        self.requests: list[tuple[str, str, object]] = []
        outer = self

        class Handler(BaseHTTPRequestHandler):
            def _answer(self) -> None:
                length = int(self.headers.get("Content-Length") or 0)
                body = json.loads(self.rfile.read(length)) if length else None
                url = urlsplit(self.path)
                path = url.path
                outer.requests.append((self.command, self.path, body))
                answer = routes.get((self.command, path))
                if callable(answer):
                    answer = answer(body)
                if self.command == "GET" and path in {
                    "/api/program/runs/7/runtime-controls",
                    "/api/program/runs/7/blackboard-values",
                } and parse_qs(url.query).get("application_start_id") != [START_ID]:
                    answer = ((400, {"detail": {"code": "start_identity_required"}})
                              if not parse_qs(url.query).get("application_start_id")
                              else (404, {"detail": {"code": "program_run_not_found"}}))
                status, payload = answer if answer is not None else (404, {"detail": {"code": "not_found"}})
                data = json.dumps(payload).encode()
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            do_GET = do_POST = _answer

            def log_message(self, *args) -> None:  # noqa: D401 - silence
                pass

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.base = f"http://127.0.0.1:{self.server.server_address[1]}"
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def close(self) -> None:
        self.server.shutdown()
        self.server.server_close()

    def sent(self, method: str, path: str) -> list[object]:
        return [body for m, p, body in self.requests if m == method and p.split("?")[0] == path]


def _routes() -> dict:
    return {
        ("GET", "/api/runtime"): (200, {"application_start_id": START_ID}),
        ("GET", "/api/error-catalog"): (200, {
            "schema_version": "manyforge.error_catalog.v1",
            "rows": [{"code": "program_run_not_ready", "compact": "Not ready", "full": "The Program is not ready."}],
        }),
        ("GET", "/api/cycle/status"): (200, CYCLE),
        ("GET", "/api/program/readiness"): (200, {"can_execute": True, "blocked_reasons": []}),
        ("GET", "/api/program/applied"): (200, {
            "scenario_id": "demo", "source_document_digest": "d" * 64,
            "source": {"record_digest": "r" * 64},
        }),
        ("GET", "/api/program/workspace"): (200, {"draft": {"programRevision": "p" * 64}}),
        ("POST", "/api/program/runs"): (200, {"ok": True}),
        ("POST", "/api/execution/stop-all"): (200, {"ok": True}),
        ("POST", "/api/program/cycle/reset"): (200, {"ok": True}),
        ("GET", "/api/program/runs/7/runtime-controls"): (200, {"operator_questions": [QUESTION]}),
        ("POST", "/api/cycle/recovery-actions"): (200, {"ok": True}),
        ("GET", "/api/execution/alarms"): (200, {"alarms": [ALARM]}),
        ("POST", "/api/execution/alarms/c-1/acknowledge"): (200, {"ok": True}),
        ("GET", "/api/program/persistent-values"): (200, {
            "program_run_id": None, "project_path": "/p/demo.scenario", "program_revision": "p" * 64,
            "keys": [{"key": "tube_length", "access": "read_write", "value": 100}],
        }),
        ("POST", "/api/program/persistent-values"): (200, {"ok": True}),
        ("GET", "/api/program/runs/7/blackboard-values"): (200, {
            "run_revision": 9, "keys": [{"key": "count", "type": "integer", "value": 3, "value_state": "set"}],
        }),
        ("POST", "/api/program/runs/7/blackboard-values"): (200, {"ok": True}),
    }


@pytest.fixture
def server():
    server = _Server(_routes())
    yield server
    server.close()


def _identity(body: dict) -> None:
    assert len(body["request_key"]) == 32 and int(body["request_key"], 16) >= 0
    assert body["source_label"] == client_module.SOURCE_LABEL
    assert body["application_start_id"] == START_ID


def test_execute_names_the_applied_and_draft_identity(server) -> None:
    client_module.RuntimeClient(server.base).execute()
    (body,) = server.sent("POST", "/api/program/runs")
    _identity(body)
    assert body["scenario_id"] == "demo"
    assert body["expected_applied_record_digest"] == "r" * 64
    assert body["draft_program_revision"] == "p" * 64


def test_stop_all_reset_and_each_attempt_has_its_own_key(server) -> None:
    client = client_module.RuntimeClient(server.base)
    client.stop_all()
    client.stop_all()
    client.reset(reload_initial_scene=True)
    first, second = server.sent("POST", "/api/execution/stop-all")
    assert first["request_context"]["request_key"] != second["request_context"]["request_key"]
    (reset,) = server.sent("POST", "/api/program/cycle/reset")
    _identity(reset)
    assert (reset["program_run_id"], reset["expected_cycle_generation"],
            reset["expected_claim_generation"]) == (7, 4, 2)
    assert reset["reload_initial_scene"] is True


def test_answer_question_names_its_revision_and_refuses_unknown_option(server) -> None:
    client = client_module.RuntimeClient(server.base)
    (question,) = client.open_questions()
    with pytest.raises(ValueError):
        client.answer_question(question, "maybe")
    client.answer_question(question, "yes")
    (body,) = server.sent("POST", "/api/cycle/recovery-actions")
    _identity(body)
    assert (body["offer_id"], body["offer_revision"], body["action_id"]) == ("a" * 64, 3, "yes")


def test_acknowledge_alarm_names_activation_and_revision(server) -> None:
    client = client_module.RuntimeClient(server.base)
    (alarm,) = client.alarms()
    client.acknowledge_alarm(alarm)
    (body,) = server.sent("POST", "/api/execution/alarms/c-1/acknowledge")
    _identity(body)
    assert (body["activation_id"], body["expected_record_revision"], body["confirmed"]) == ("act-1", 5, True)


def test_keys_are_read_and_written(server) -> None:
    client = client_module.RuntimeClient(server.base)
    assert client.persistent_keys()["keys"][0]["key"] == "tube_length"
    client.write_persistent_key("tube_length", 120)
    (stored,) = server.sent("POST", "/api/program/persistent-values")
    _identity(stored)
    assert (stored["key"], stored["value"], stored["project_path"]) == ("tube_length", 120, "/p/demo.scenario")
    assert stored["program_run_id"] is None and stored["expected_run_revision"] is None
    assert client.runtime_keys()[0]["value"] == 3
    client.write_runtime_key("count", 0)
    (written,) = server.sent("POST", "/api/program/runs/7/blackboard-values")
    _identity(written)
    assert (written["program_run_id"], written["expected_run_revision"]) == (7, 9)


def test_persistent_key_write_names_the_active_runs_identity_and_revision() -> None:
    routes = _routes()
    status, persistent = routes["GET", "/api/program/persistent-values"]
    routes["GET", "/api/program/persistent-values"] = (status, {**persistent, "program_run_id": 7})
    server = _Server(routes)
    try:
        client_module.RuntimeClient(server.base).write_persistent_key("tube_length", 120)
        (stored,) = server.sent("POST", "/api/program/persistent-values")
        _identity(stored)
        assert (stored["program_run_id"], stored["expected_run_revision"]) == (7, 9)
    finally:
        server.close()


def test_load_waits_for_its_command_row(server) -> None:
    state = {"key": None, "polls": 0}

    def load(body):
        state["key"] = body["request_key"]
        return 202, {"command": {"request_key": body["request_key"], "end": None}}

    def workspace(_body):
        state["polls"] += 1
        row = {"request_key": state["key"], "end": None if state["polls"] < 2 else {
            "outcome": "succeeded", "error": None, "finished_at_ns": 1}}
        return 200, {"apply_commands": {
            "in_progress": row if row["end"] is None else None,
            "ended": [row] if row["end"] is not None else []}}

    routes = _routes()
    routes[("POST", "/api/scenario/load")] = load
    routes[("GET", "/api/deployment/workspace")] = workspace
    local = _Server(routes)
    try:
        ended = client_module.RuntimeClient(local.base).load_scenario("/p/demo.scenario")
    finally:
        local.close()
    assert ended["end"]["outcome"] == "succeeded"
    assert state["polls"] == 2


def test_refusal_is_typed_and_shows_the_catalog_text() -> None:
    routes = _routes()
    routes[("POST", "/api/program/runs")] = (
        409, {"detail": {"code": "program_run_not_ready", "message": "producer text"}})
    local = _Server(routes)
    try:
        client = client_module.RuntimeClient(local.base)
        with pytest.raises(client_module.ApiError) as raised:
            client.execute()
        assert raised.value.code == "program_run_not_ready"
        assert raised.value.text(client.error_catalog()) == "Not ready"
        assert client.error_catalog().full("program_run_not_ready") == "The Program is not ready."
        assert raised.value.text() == "producer text"
    finally:
        local.close()


def test_control_feed_answers_heartbeat_and_credits_state() -> None:
    from websockets.sync.server import serve

    received: list[dict] = []
    control = {"cycle_state": "idle_after_reset"}

    def handler(connection) -> None:
        hello = json.loads(connection.recv())
        received.append(hello)
        connection.send(json.dumps({
            "message_kind": "server_hello", "control_session_number": 1,
            "application_start_id": START_ID}))
        connection.send(json.dumps({
            "message_kind": "heartbeat_challenge", "control_session_number": 1,
            "challenge_sequence": "5"}))
        connection.send(json.dumps({
            "message_kind": "snapshot", "control_session_number": 1, "state_sequence": "1",
            "control": control, "shell": {"alarms": {"live_count": 0}, "program_cycle": {"state": "idle"}}}))
        received.append(json.loads(connection.recv()))
        received.append(json.loads(connection.recv()))
        connection.send(json.dumps({
            "message_kind": "delta", "control_session_number": 1, "state_sequence": "2",
            "control": {"cycle_state": "running"}, "shell": {"alarms": {"live_count": 1}}}))
        received.append(json.loads(connection.recv()))

    with serve(handler, "127.0.0.1", 0) as socket_server:
        port = socket_server.socket.getsockname()[1]
        threading.Thread(target=socket_server.serve_forever, daemon=True).start()
        feed = client_module.ControlFeed(f"http://127.0.0.1:{port}")
        feed.start()
        try:
            deadline_state = None
            for _ in range(100):
                deadline_state = feed.snapshot()
                if deadline_state["control"] == {"cycle_state": "running"}:
                    break
                feed.changed.clear()
                feed.changed.wait(0.1)
        finally:
            feed.close()
        socket_server.shutdown()
    assert received[0]["supported_versions"] == [client_module.CONTROL_PROTOCOL]
    kinds = {message["message_kind"]: message for message in received[1:]}
    assert kinds["heartbeat_echo"]["challenge_sequence"] == "5"
    assert kinds["heartbeat_echo"]["client_sequence"] == "1"
    assert [m["state_sequence"] for m in received[1:] if m["message_kind"] == "state_applied"] == ["1", "2"]
    assert deadline_state["control"] == {"cycle_state": "running"}
    # A delta replaces only the shell keys it carries.
    assert deadline_state["shell"] == {"alarms": {"live_count": 1}, "program_cycle": {"state": "idle"}}


def _alarm_routes(count: int = 33) -> dict:
    routes = _routes()
    members = [
        {"condition_id": f"condition-{index:024x}", "activation_id": f"act-{index}", "record_revision": 1}
        for index in range(count)
    ]
    routes[("GET", "/api/execution/alarms")] = (200, {
        "generation": 12, "truncated": True,
        # The page holds fewer alarms than the membership.
        "alarms": [ALARM], "unacknowledged_membership": list(reversed(members)),
    })
    routes[("POST", "/api/execution/alarms/acknowledge-all")] = (200, {"ok": True})
    return routes


def test_acknowledge_all_is_one_generation_fenced_operation_over_the_whole_membership() -> None:
    local = _Server(_alarm_routes())
    try:
        count = client_module.RuntimeClient(local.base).acknowledge_all_alarms()
        (body,) = local.sent("POST", "/api/execution/alarms/acknowledge-all")
        assert not local.sent("POST", "/api/execution/alarms/c-1/acknowledge")
    finally:
        local.close()
    assert count == 33
    _identity(body)
    assert body["expected_generation"] == 12 and body["confirmed"] is True
    keys = [(m["condition_id"], m["activation_id"], m["record_revision"]) for m in body["members"]]
    assert len(keys) == 33 and keys == sorted(keys)


def test_acknowledge_all_sends_nothing_when_nothing_needs_it(server) -> None:
    routes = _alarm_routes(0)
    local = _Server(routes)
    try:
        assert client_module.RuntimeClient(local.base).acknowledge_all_alarms() == 0
        assert not local.sent("POST", "/api/execution/alarms/acknowledge-all")
    finally:
        local.close()


def test_answer_cli_refuses_a_question_that_moved_on(capsys) -> None:
    routes = _routes()
    other = {**QUESTION, "offer_id": "b" * 64, "offer_revision": 8}
    routes[("GET", "/api/program/runs/7/runtime-controls")] = (200, {"operator_questions": [other]})
    local = _Server(routes)
    try:
        code = client_module.main([
            "--base", local.base, "answer", "--offer-id", "a" * 64,
            "--offer-revision", "3", "yes"])
        assert code == 1
        assert not local.sent("POST", "/api/cycle/recovery-actions")
        # The shown question (same id and revision) is answered as shown.
        routes[("GET", "/api/program/runs/7/runtime-controls")] = (200, {"operator_questions": [QUESTION]})
        assert client_module.main([
            "--base", local.base, "answer", "--offer-id", "a" * 64,
            "--offer-revision", "3", "yes"]) == 0
        (body,) = local.sent("POST", "/api/cycle/recovery-actions")
        assert (body["offer_id"], body["offer_revision"]) == ("a" * 64, 3)
    finally:
        local.close()


class _Feed:
    """A stand-in for ControlFeed that is already past its snapshot."""

    def __init__(self, closed: bool = False) -> None:
        self.changed = threading.Event()
        self.closed = threading.Event()
        self.error = None
        if closed:
            self.error = RuntimeError("gone")
            self.closed.set()

    def snapshot(self) -> dict:
        return {"control": {"cycle_state": "running"}, "shell": {}}


def test_control_feed_refused_handshake_raises_and_tour_never_executes() -> None:
    local = _Server(_routes())
    try:
        # REST works; the server refuses the WebSocket handshake (404).
        feed = client_module.ControlFeed(local.base)
        with pytest.raises(ConnectionError):
            feed.start(wait_seconds=5)
        assert feed.closed.is_set() and not feed.has_snapshot
        assert client_module.main(["--base", local.base, "tour", "--yes-move"]) == 1
        assert not local.sent("POST", "/api/program/runs")
    finally:
        local.close()


def test_tour_stops_all_when_the_loop_fails() -> None:
    routes = _routes()
    routes[("GET", "/api/program/runs/7/runtime-controls")] = (500, {"detail": {"code": "boom"}})
    local = _Server(routes)
    try:
        with pytest.raises(client_module.ApiError):
            client_module._tour(client_module.RuntimeClient(local.base), _Feed(), 5.0)
        assert len(local.sent("POST", "/api/execution/stop-all")) == 1
    finally:
        local.close()


def test_tour_stops_all_when_the_session_ends_and_on_interrupt(capsys) -> None:
    local = _Server(_routes())
    try:
        with pytest.raises(ConnectionError):
            client_module._tour(client_module.RuntimeClient(local.base), _Feed(closed=True), 5.0)
        assert len(local.sent("POST", "/api/execution/stop-all")) == 1

        client = client_module.RuntimeClient(local.base)

        def interrupted():
            raise KeyboardInterrupt

        client.open_questions = interrupted  # type: ignore[method-assign]
        with pytest.raises(KeyboardInterrupt):
            client_module._tour(client, _Feed(), 5.0)
        assert len(local.sent("POST", "/api/execution/stop-all")) == 2
    finally:
        local.close()
    assert "stop all accepted" in capsys.readouterr().out


def test_tour_never_reports_a_stop_that_the_server_did_not_accept(capsys) -> None:
    routes = _alarm_routes(0)
    routes[("POST", "/api/execution/stop-all")] = (503, {"detail": {"code": "unavailable"}})
    local = _Server(routes)
    try:
        client = client_module.RuntimeClient(local.base)
        stopped = client_module._tour(client, _Feed(), 0.3)
    finally:
        local.close()
    captured = capsys.readouterr()
    assert stopped is False
    assert "STOP ALL NOT CONFIRMED" in captured.err
    assert "stop all accepted" not in captured.out
