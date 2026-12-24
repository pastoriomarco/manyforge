#!/usr/bin/env python3
"""A small operator client for a running ManyForge cell (REST + /ws/control).

It shows the calls an operator panel makes, one method each:

  load a Scenario ........... POST /api/scenario/load, then its command row
  Execute ................... POST /api/program/runs
  Stop all .................. POST /api/execution/stop-all
  Reset ..................... POST /api/program/cycle/reset
  answer an open question ... POST /api/cycle/recovery-actions
  acknowledge an alarm ...... POST /api/execution/alarms/{condition_id}/acknowledge
  read / write a key ........ GET /api/program/persistent-values,
                              POST /api/program/persistent-values,
                              GET|POST /api/program/runs/{id}/blackboard-values
  follow the status ......... /ws/control (snapshot and delta messages)
  read an error text ........ GET /api/error-catalog

Every call that changes something carries a new request key and the
application start id (see docs/operations/OPERATOR_CLIENTS.md). A command is
answered when it is accepted: what the cell does next is read from the status
(``/ws/control``, or the cycle read), never assumed from the answer. Refusals
are raised as ApiError; decide by ``ApiError.code``, show ``ApiError.text()``.

The client needs Composer (default http://localhost:9000) and the Python
package ``websockets`` (version 16 or later) for ``ControlFeed``; REST needs
only the standard library.

Run it against the Mock lane (no robot, no simulator). Start ManyForge with
a bundled Scenario, for example:

    ./manyforge run --project examples/mock_lite6_intervention_hold.scenario

then, in another terminal:

    python3 examples/runtime_client/runtime_client.py status --seconds 5
    python3 examples/runtime_client/runtime_client.py tour --yes-move

``tour`` starts the Program: it moves the (Mock) cell, so it needs
``--yes-move``. On a real cell, start nothing without the operator's
authorization. ManyForge's Stops are not safety-rated: a client is never a
substitute for the plant's own safety functions.
"""

from __future__ import annotations

import argparse
import json
import secrets
import sys
import threading
import time
from typing import Any
import urllib.error
import urllib.parse
import urllib.request

DEFAULT_BASE = "http://localhost:9000"
SOURCE_LABEL = "runtime_client_example"
CONTROL_PROTOCOL = "manyforge.execution_control.v7"

# Limits of this example (not product limits): they only stop a script from
# waiting for ever.
HTTP_SECONDS = 60.0
COMMAND_ROW_SECONDS = 600.0


class ApiError(Exception):
    """A refusal or failure answer of the API."""

    def __init__(self, status: int, body: Any) -> None:
        self.status = status
        self.body = body
        detail = body.get("detail") if isinstance(body, dict) else None
        self.detail: dict[str, Any] = detail if isinstance(detail, dict) else {}
        self.code: str | None = self.detail.get("code")
        super().__init__(f"HTTP {status}: {self.code or body!r}")

    def text(self, catalog: "ErrorCatalog | None" = None) -> str:
        """Operator text of the refusal: the catalog's compact text when the
        catalog knows the code, else the producer's message."""
        if catalog is not None and self.code is not None:
            known = catalog.compact(self.code)
            if known is not None:
                return known
        return str(self.detail.get("message") or self)


class ErrorCatalog:
    """The compact and full texts of every code, as Composer renders them."""

    def __init__(self, rows: list[dict[str, str]]) -> None:
        self._rows = {row["code"]: row for row in rows}

    def compact(self, code: str) -> str | None:
        row = self._rows.get(code)
        return None if row is None else row["compact"]

    def full(self, code: str) -> str | None:
        row = self._rows.get(code)
        return None if row is None else row["full"]


def new_request_key() -> str:
    """One request key is one attempt: 32 random hexadecimal characters."""
    return secrets.token_hex(16)


class RuntimeClient:
    """The operator calls over REST. One instance is one client identity."""

    def __init__(self, base: str = DEFAULT_BASE, source_label: str = SOURCE_LABEL) -> None:
        self.base = base.rstrip("/")
        self.source_label = source_label
        self._start_id: str | None = None
        self._catalog: ErrorCatalog | None = None

    # -- transport -------------------------------------------------------

    def request(self, method: str, path: str, body: Any = None,
                query: dict[str, Any] | None = None) -> Any:
        url = self.base + path
        if query:
            url += "?" + urllib.parse.urlencode(query)
        data = None if body is None else json.dumps(body).encode("utf-8")
        request = urllib.request.Request(
            url, data=data, method=method,
            headers={"Content-Type": "application/json", "Accept": "application/json"},
        )
        try:
            with urllib.request.urlopen(request, timeout=HTTP_SECONDS) as response:
                payload = response.read()
        except urllib.error.HTTPError as error:
            raw = error.read()
            try:
                parsed: Any = json.loads(raw)
            except ValueError:
                parsed = raw.decode("utf-8", "replace")
            raise ApiError(error.code, parsed) from None
        return json.loads(payload) if payload else None

    def application_start_id(self, refresh: bool = False) -> str:
        """The id of this start of ManyForge. It changes when ManyForge
        restarts; every value read before is then old (``stale_application_start_id``)."""
        if self._start_id is None or refresh:
            self._start_id = self.request("GET", "/api/runtime")["application_start_id"]
        return self._start_id

    def error_catalog(self) -> ErrorCatalog:
        if self._catalog is None:
            self._catalog = ErrorCatalog(self.request("GET", "/api/error-catalog")["rows"])
        return self._catalog

    def _change(self, method: str, path: str, body: dict[str, Any]) -> Any:
        """A change request: new request key, caller label, start identity."""
        return self.request(method, path, {
            "request_key": new_request_key(),
            "source_label": self.source_label,
            "application_start_id": self.application_start_id(),
            **body,
        })

    # -- Scenario --------------------------------------------------------

    def load_scenario(self, path: str, discard_unsaved: bool = False,
                      seconds: float = COMMAND_ROW_SECONDS) -> dict[str, Any]:
        """Load a Scenario folder and wait until the Load has ended. Returns
        the ended row; raises RuntimeError when it did not succeed."""
        key = new_request_key()
        self.request("POST", "/api/scenario/load", {
            "path": path, "discard_unsaved": discard_unsaved, "request_key": key,
        })
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            row = self._command_row(key)
            if row is not None and row["end"] is not None:
                if row["end"]["outcome"] != "succeeded":
                    error = row["end"]["error"] or {}
                    raise RuntimeError(
                        f"Load {row['end']['outcome']}: {error.get('code')}")
                return row
            time.sleep(0.5)
        raise TimeoutError("the Load did not end")

    def _command_row(self, request_key: str) -> dict[str, Any] | None:
        commands = self.request("GET", "/api/deployment/workspace")["apply_commands"]
        for row in [commands["in_progress"], *commands["ended"]]:
            if row is not None and row["request_key"] == request_key:
                return row
        return None

    # -- status ----------------------------------------------------------

    def cycle(self) -> dict[str, Any]:
        """The Program cycle: ``state``, ``program_run_id``, allowed commands."""
        return self.request("GET", "/api/cycle/status")

    def readiness(self) -> dict[str, Any]:
        return self.request("GET", "/api/program/readiness")

    def components(self) -> list[dict[str, Any]]:
        return self.request("GET", "/api/components")

    # -- commands --------------------------------------------------------

    def execute(self) -> Any:
        """Start the Applied Program (Execute). The cell moves."""
        applied = self.request("GET", "/api/program/applied")
        workspace = self.request("GET", "/api/program/workspace")
        return self._change("POST", "/api/program/runs", {
            "scenario_id": applied["scenario_id"],
            "source_document_digest": applied["source_document_digest"],
            "expected_applied_record_digest": applied["source"]["record_digest"],
            "draft_program_revision": workspace["draft"]["programRevision"],
        })

    def stop_all(self) -> Any:
        """Stop all. It is never refused for a missing or old identity."""
        return self.request("POST", "/api/execution/stop-all", {
            "request_context": {
                "request_key": new_request_key(), "source_label": self.source_label,
            },
        })

    def reset(self, reload_initial_scene: bool = False,
              reset_robot_position: bool = False,
              reset_stored_values: bool = False) -> Any:
        """Reset the Program cycle (after a run ended, or to end a halted run)."""
        cycle = self.cycle()
        return self._change("POST", "/api/program/cycle/reset", {
            "program_run_id": cycle["program_run_id"],
            "expected_cycle_generation": cycle["cycle_generation"],
            "expected_claim_generation": cycle["cycle_claim_generation"],
            "terminal_reference": cycle["terminal_or_settlement_reference"],
            "settlement_evidence_digest": cycle["terminal_or_settlement_reference"],
            "reload_initial_scene": reload_initial_scene,
            "reset_robot_position": reset_robot_position,
            "reset_stored_values": reset_stored_values,
        })

    # -- questions -------------------------------------------------------

    def open_questions(self) -> list[dict[str, Any]]:
        """Questions the Program asks the operator (message, severity, options)."""
        run_id = self.cycle()["program_run_id"]
        if run_id is None:
            return []
        controls = self.request(
            "GET", f"/api/program/runs/{run_id}/runtime-controls",
            query={"application_start_id": self.application_start_id()})
        return controls["operator_questions"]

    def answer_question(self, question: dict[str, Any], option_id: str) -> Any:
        """Answer one open question with one of its option ids. The answer
        names the question's own revision: an answer to a question that has
        moved on is refused."""
        if option_id not in [option["option_id"] for option in question["options"]]:
            raise ValueError(f"{option_id!r} is not an option of the question")
        return self._change("POST", "/api/cycle/recovery-actions", {
            "offer_id": question["offer_id"],
            "offer_revision": question["offer_revision"],
            "action_id": option_id,
            "reason": "answered by the operator",
        })

    # -- alarms ----------------------------------------------------------

    def alarms(self) -> list[dict[str, Any]]:
        return self.request("GET", "/api/execution/alarms")["alarms"]

    def acknowledge_all_alarms(self, reason: str = "seen") -> int:
        """Acknowledge every alarm that needs it, as one operation. The
        request names the complete unacknowledged membership and the alarm
        generation the client read: when either has moved the server refuses
        (nothing is acknowledged) and the client reads again. Returns the
        number of alarms named (0: nothing to acknowledge, nothing sent)."""
        read = self.request("GET", "/api/execution/alarms")
        members = sorted(
            (m["condition_id"], m["activation_id"], m["record_revision"])
            for m in read["unacknowledged_membership"])
        if not members:
            return 0
        self._change("POST", "/api/execution/alarms/acknowledge-all", {
            "members": [{"condition_id": c, "activation_id": a, "record_revision": r}
                        for c, a, r in members],
            "expected_generation": read["generation"],
            "reason": reason,
            "confirmed": True,
        })
        return len(members)

    def acknowledge_alarm(self, alarm: dict[str, Any], reason: str = "seen") -> Any:
        return self._change(
            "POST", f"/api/execution/alarms/{urllib.parse.quote(alarm['condition_id'], safe='')}/acknowledge", {
                "activation_id": alarm["activation_id"],
                "expected_record_revision": alarm["record_revision"],
                "reason": reason,
                "confirmed": True,
            })

    # -- keys ------------------------------------------------------------

    def persistent_keys(self) -> dict[str, Any]:
        """Keys the Applied Program keeps across restarts, with stored values."""
        return self.request("GET", "/api/program/persistent-values")

    def write_persistent_key(self, key: str, value: Any) -> Any:
        """Store one value of a persistent key (access ``write`` or ``read_write``).
        The Program's own limits apply when it reads the value."""
        state = self.persistent_keys()
        run_id = state["program_run_id"]
        body: dict[str, Any] = {
            "project_path": state["project_path"],
            "key": key,
            "expected_program_revision": state["program_revision"],
            "program_run_id": run_id,
            "expected_run_revision": None,
            "value": value,
        }
        if run_id is not None:
            body["expected_run_revision"] = self.request(
                "GET", f"/api/program/runs/{run_id}/blackboard-values",
                query={"application_start_id": self.application_start_id()})["run_revision"]
        return self._change("POST", "/api/program/persistent-values", body)

    def runtime_keys(self) -> list[dict[str, Any]]:
        """Every key of the current run with its value (counters, states)."""
        run_id = self.cycle()["program_run_id"]
        if run_id is None:
            return []
        return self.request(
            "GET", f"/api/program/runs/{run_id}/blackboard-values",
            query={"application_start_id": self.application_start_id()})["keys"]

    def write_runtime_key(self, key: str, value: Any) -> Any:
        """Write one key of the current run (a writable key)."""
        run_id = self.cycle()["program_run_id"]
        if run_id is None:
            raise RuntimeError("no Program run")
        values = self.request(
            "GET", f"/api/program/runs/{run_id}/blackboard-values",
            query={"application_start_id": self.application_start_id()})
        return self._change("POST", f"/api/program/runs/{run_id}/blackboard-values", {
            "program_run_id": run_id,
            "expected_run_revision": values["run_revision"],
            "key": key,
            "value": value,
        })


class ControlFeed:
    """Follows ``/ws/control``: the cell's authoritative status, pushed.

    Start it with ``start()``; read ``state`` (``control`` and ``shell`` of
    the newest snapshot or delta) from any thread; ``changed`` is set at each
    update. The feed answers the heartbeat and returns the state credit the
    server waits for; without them the server ends the session. A feed
    reports state; send commands with ``RuntimeClient``.
    """

    def __init__(self, base: str = DEFAULT_BASE, source_label: str = SOURCE_LABEL) -> None:
        self.url = "ws" + base.rstrip("/").removeprefix("http") + "/ws/control"
        self.source_label = source_label
        self.state: dict[str, Any] = {"control": None, "shell": {}}
        self.changed = threading.Event()
        self.closed = threading.Event()  # the session ended (see ``error``)
        self.has_snapshot = False
        self.session_number: int | None = None
        self.application_start_id: str | None = None
        self.error: BaseException | None = None
        self._socket: Any = None
        self._thread: threading.Thread | None = None
        self._lock = threading.Lock()
        self._client_sequence = 0

    def start(self, wait_seconds: float = 10.0) -> None:
        self._thread = threading.Thread(target=self._run, name="control-feed", daemon=True)
        self._thread.start()
        deadline = time.monotonic() + wait_seconds
        while not self.has_snapshot:
            if self.closed.is_set():
                raise ConnectionError(f"{self.url} closed before a snapshot: {self.error}")
            if time.monotonic() >= deadline:
                raise TimeoutError(f"no snapshot from {self.url}")
            self.changed.wait(0.1)
            self.changed.clear()

    def close(self) -> None:
        if self._socket is not None:
            self._socket.close()
        if self._thread is not None:
            self._thread.join(5.0)

    def snapshot(self) -> dict[str, Any]:
        with self._lock:
            return json.loads(json.dumps(self.state))

    def _send(self, message: dict[str, Any]) -> None:
        self._socket.send(json.dumps(message))

    def _next_sequence(self) -> str:
        self._client_sequence += 1
        return str(self._client_sequence)

    def _run(self) -> None:
        from websockets.sync.client import connect

        try:
            with connect(self.url, max_size=None) as socket:
                self._socket = socket
                self._send({
                    "schema_version": CONTROL_PROTOCOL,
                    "message_kind": "client_hello",
                    "supported_versions": [CONTROL_PROTOCOL],
                    "client_incarnation": secrets.token_hex(16),
                    "source_label": self.source_label,
                })
                for raw in socket:
                    self._handle(json.loads(raw))
        except Exception as error:  # noqa: BLE001 - reported to the caller
            self.error = error
        finally:
            self.closed.set()
            self.changed.set()

    def _handle(self, message: dict[str, Any]) -> None:
        kind = message["message_kind"]
        if kind == "server_hello":
            self.session_number = message["control_session_number"]
            self.application_start_id = message["application_start_id"]
        elif kind == "heartbeat_challenge":
            self._send({
                "message_kind": "heartbeat_echo",
                "control_session_number": self.session_number,
                "client_sequence": self._next_sequence(),
                "challenge_sequence": message["challenge_sequence"],
            })
        elif kind in ("snapshot", "delta"):
            with self._lock:
                if message.get("control") is not None:
                    self.state["control"] = message["control"]
                # A snapshot carries every shell key; a delta only the keys
                # that changed.
                if kind == "snapshot":
                    self.has_snapshot = True
                    self.state["shell"] = dict(message["shell"])
                else:
                    self.state["shell"].update(message["shell"])
            # The credit lets the server send the next owner state.
            if message.get("state_sequence") is not None:
                self._send({
                    "message_kind": "state_applied",
                    "control_session_number": self.session_number,
                    "state_sequence": message["state_sequence"],
                })
            self.changed.set()
        elif kind == "error":
            self.error = RuntimeError(json.dumps(message["error"]))
        # command_receipt: this client sends its commands over REST.


def _tour(client: RuntimeClient, feed: ControlFeed, seconds: float) -> bool:
    """Execute, follow, acknowledge, and always attempt Stop all afterwards.
    Returns True only when Stop all was accepted. The caller has a received
    snapshot (``ControlFeed.start``)."""
    catalog = client.error_catalog()
    print("start id:", client.application_start_id())
    print("readiness:", client.readiness())
    print("cycle state:", client.cycle()["state"])
    try:
        print("execute accepted:", client.execute())
    except ApiError as error:
        print("Execute refused:", error.text(catalog))
        return True  # nothing started
    except BaseException:
        # No answer: the Execute may have been accepted. Stop all is the
        # safe end; it is attempted below.
        _stop_all_report(client)
        raise
    try:
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            feed.changed.clear()
            feed.changed.wait(1.0)
            if feed.closed.is_set():
                raise ConnectionError(f"control session ended: {feed.error}")
            control = feed.snapshot()["control"]
            print("cycle:", control["cycle_state"] if control else None)
            for question in client.open_questions():
                print("question:", question["offer_id"], question["offer_revision"],
                      question["message"],
                      [option["option_id"] for option in question["options"]])
            count = client.acknowledge_all_alarms()
            if count:
                print("acknowledged alarms:", count)
    finally:
        stopped = _stop_all_report(client)
    return stopped


def _stop_all_report(client: RuntimeClient) -> bool:
    """Send Stop all; say so only when the server accepted it."""
    try:
        result = client.stop_all()
    except BaseException as error:  # noqa: BLE001 - reported, never hidden
        print(f"STOP ALL NOT CONFIRMED ({type(error).__name__}: {error}): "
              "stop the cell by other means", file=sys.stderr)
        return False
    if isinstance(result, dict) and result.get("ok") is False:
        print("STOP ALL NOT ACCEPTED:", result, file=sys.stderr)
        return False
    print("stop all accepted:", result)
    return True


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--base", default=DEFAULT_BASE, help="Composer address")
    commands = parser.add_subparsers(dest="command", required=True)
    status = commands.add_parser("status", help="follow /ws/control and print the cycle state")
    status.add_argument("--seconds", type=float, default=5.0)
    load = commands.add_parser("load", help="Load a Scenario folder")
    load.add_argument("path")
    load.add_argument("--discard-unsaved", action="store_true")
    execute = commands.add_parser("execute", help="Execute: the cell moves")
    execute.add_argument("--yes-move", action="store_true", required=True)
    commands.add_parser("stop-all", help="Stop all")
    reset = commands.add_parser("reset", help="Reset the Program cycle")
    reset.add_argument("--reload-initial-scene", action="store_true")
    commands.add_parser("questions", help="list the open questions")
    answer = commands.add_parser(
        "answer", help="answer the question shown by `questions` (its offer id and revision)")
    answer.add_argument("--offer-id", required=True)
    answer.add_argument("--offer-revision", type=int, required=True)
    answer.add_argument("option_id")
    commands.add_parser("alarms", help="list the alarms")
    commands.add_parser("acknowledge-all", help="acknowledge every alarm that needs it (one operation)")
    keys = commands.add_parser("keys", help="read the persistent keys")
    keys.add_argument("--runtime", action="store_true", help="the current run's keys instead")
    write = commands.add_parser("write-key", help="write a persistent key (JSON value)")
    write.add_argument("key")
    write.add_argument("value")
    error = commands.add_parser("error-text", help="the catalog text of a code")
    error.add_argument("code")
    tour = commands.add_parser("tour", help="Execute, follow, answer, acknowledge, Stop all")
    tour.add_argument("--yes-move", action="store_true", required=True)
    tour.add_argument("--seconds", type=float, default=20.0)
    args = parser.parse_args(argv)

    client = RuntimeClient(args.base)
    try:
        if args.command in ("status", "tour"):
            feed = ControlFeed(args.base)
            feed.start()
            try:
                if args.command == "tour":
                    if not _tour(client, feed, args.seconds):
                        return 2
                else:
                    end = time.monotonic() + args.seconds
                    while time.monotonic() < end:
                        if feed.closed.is_set():
                            print(f"control session ended: {feed.error}", file=sys.stderr)
                            return 1
                        control = feed.snapshot()["control"]
                        print(control["cycle_state"] if control else None)
                        feed.changed.clear()
                        feed.changed.wait(1.0)
            finally:
                feed.close()
        elif args.command == "load":
            print(client.load_scenario(args.path, args.discard_unsaved)["end"])
        elif args.command == "execute":
            print(client.execute())
        elif args.command == "stop-all":
            print(client.stop_all())
        elif args.command == "reset":
            print(client.reset(reload_initial_scene=args.reload_initial_scene))
        elif args.command == "questions":
            print(json.dumps(client.open_questions(), indent=2))
        elif args.command == "answer":
            # The answer goes to the question the operator saw: its offer id
            # and revision. A question that moved on is never answered.
            shown = [q for q in client.open_questions()
                     if q["offer_id"] == args.offer_id
                     and q["offer_revision"] == args.offer_revision]
            if not shown:
                print("that question is no longer open at that revision; "
                      "read `questions` again", file=sys.stderr)
                return 1
            print(client.answer_question(shown[0], args.option_id))
        elif args.command == "alarms":
            for alarm in client.alarms():
                print(alarm["condition_id"], alarm["lifecycle_state"], alarm["title"])
        elif args.command == "acknowledge-all":
            print("acknowledged alarms:", client.acknowledge_all_alarms())
        elif args.command == "keys":
            print(json.dumps(client.runtime_keys() if args.runtime
                             else client.persistent_keys(), indent=2))
        elif args.command == "write-key":
            print(client.write_persistent_key(args.key, json.loads(args.value)))
        elif args.command == "error-text":
            catalog = client.error_catalog()
            print(catalog.compact(args.code), "|", catalog.full(args.code))
    except ApiError as error:
        print("refused:", error.text(client.error_catalog()), file=sys.stderr)
        return 1
    except (ConnectionError, TimeoutError) as error:
        print("no control session:", error, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
