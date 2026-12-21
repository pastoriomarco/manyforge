"""Realistic failures at the edges only (OD-470 (ab)): a lost link, a
controller that refuses, a slow and loaded machine. Nothing is forced inside
the code: each failure is made outside the product, as it happens in a cell
(a peer process dies, the stock controller is switched off, the machine is
loaded with stress-ng), and the product's own typed answer is compared with
its 0.4.1 golden (example_runs).
"""

from __future__ import annotations

import json
import os
import re
import shutil
import signal
import sqlite3
import subprocess
import threading
import time
from contextlib import closing
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any

import pytest

from manyforge_headless_api.client import HeadlessHttpClient
from manyforge_headless_api.process_tests import example_runs as runs
from manyforge_headless_api.process_tests.model_endpoint_standin import model_addresses
from manyforge_headless_api.process_tests.test_dual_robot_grouped_execution import (
    _dual_robot_stack,
    _load_scenario,
)
from manyforge_headless_api.process_tests.test_link_contracts_process import (
    MODEL_SCENARIO,
    PICK_AND_PLACE,
)

JTC_TYPE = "joint_trajectory_controller/JointTrajectoryController"
# The load: every CPU busy, I/O and memory pressure, for at most the run's bound.
STRESS_ARGUMENTS = ("--cpu", "0", "--io", "2", "--vm", "1", "--vm-bytes", "256M")


class _HeldModelEndpoint:
    """The model server at the Deployment's address, test-only: it accepts a
    chat request and holds it, unanswered, until released, so the request is
    in flight (the receiver waits for the answer) for as long as the test
    wants; `received` is set when the request has arrived."""

    def __init__(self, scenario_id: str) -> None:
        self.received = threading.Event()
        self.release = threading.Event()
        self._addresses = model_addresses(scenario_id)
        self._servers: list[ThreadingHTTPServer] = []

    def __enter__(self) -> "_HeldModelEndpoint":
        held = self

        class Handler(BaseHTTPRequestHandler):
            def do_POST(self) -> None:  # noqa: N802
                self.rfile.read(int(self.headers.get("Content-Length", "0")))
                held.received.set()
                held.release.wait(timeout=runs.STEP_BOUND_S)
                self.send_response(503)
                self.send_header("Content-Length", "0")
                self.end_headers()

            def log_message(self, format: str, *args: object) -> None:  # noqa: A002
                pass

        for address in self._addresses:
            host, port = address.rsplit(":", 1)
            server = ThreadingHTTPServer((host, int(port)), Handler)
            server.daemon_threads = True
            threading.Thread(target=server.serve_forever, daemon=True).start()
            self._servers.append(server)
        return self

    def __exit__(self, *exc: object) -> None:
        self.release.set()
        for server in self._servers:
            server.shutdown()
            server.server_close()


def test_a_lost_model_receiver_link_ends_the_model_node_typed() -> None:
    """The model receiver dies (SIGKILL) while the model node waits for the
    model's answer, after the engine made its link to it (an unreachable
    receiver at the start is that start's own typed refusal,
    model_receiver_unavailable): the model server holds the request
    unanswered until the receiver is killed, so the request is in flight when
    the link drops; the node ends with the engine's typed link-loss answer
    (owner_request_failed, link_lost), the run ends, nothing hangs."""

    with _dual_robot_stack() as stack, _HeldModelEndpoint(MODEL_SCENARIO) as endpoint:
        with runs.model_receiver(stack) as receiver:
            applied, _ = _load_scenario(stack, MODEL_SCENARIO)
            with HeadlessHttpClient(stack.composer_url, timeout_seconds=20.0) as client:
                run = runs.execute(stack, applied)
                assert endpoint.received.wait(timeout=runs.STEP_BOUND_S), \
                    "the model request never reached the model server"
                receiver.send_signal(signal.SIGKILL)
                receiver.wait(timeout=30)
                endpoint.release.set()
                runs.drive_to_end(client, MODEL_SCENARIO, run)
                # The latched runner-loss alarm (and its Stop) follows the
                # node's failure: read until it is active, then observe the
                # run, so both goldens see the same settled state.
                alarms = runs._until(
                    lambda: active_alarm_causes(client.alarms(limit=128)),
                    lambda last: any(row[0] == "manyforge.runtime.program_runner_loss"
                                     for row in last["alarms"]),
                    runs.STEP_BOUND_S, "the program runner loss alarm")
                # The alarm comes from the host's fault snapshot, which the
                # event pump reads before it ingests the page's journal rows;
                # the Kernel journals the runner-loss Stop after it records
                # the loss. Read until the run's History has that Stop's
                # acceptance too (observe_run then waits for its completion).
                with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
                    runs._until(
                        lambda: runs.history_of_run(headless, run, ("stop_event_accepted",)),
                        bool, runs.STEP_BOUND_S, "the runner-loss Stop in the run's History")
                observed = runs.observe_run(stack, run)
                assert observed["state"] in runs.ENDED_RUN_STATES
                assert (observed["last_attempts"]["choose_scene_object"]["error_code"]
                        == "owner_request_failed"), observed["last_attempts"]
                runs.check_golden(f"{MODEL_SCENARIO}.model_receiver_lost", observed)
                runs.check_golden(f"{MODEL_SCENARIO}.model_receiver_lost.alarms", alarms)


def active_alarm_causes(snapshot: dict[str, Any]) -> dict[str, Any]:
    """The active alarms' definitions, subjects and cause codes, without times
    or generated ids (operator_alarm_reducer.cpp OperatorAlarmRecordValue)."""

    def cause_code(row: dict[str, Any]) -> str:
        details = row.get("details") or {}
        return str(details.get("code") or details.get("reason_code")
                   or (details.get("cause") or {}).get("code"))

    rows = [row for row in snapshot["alarms"] if row["active"]]
    return {"alarms": sorted(
        [row["definition_id"], row["subject"]["subject_id"], cause_code(row)] for row in rows)}


_MANAGER_BLOCK = re.compile(r"^(/\S*/controller_manager_g(\d+)):\s*$", re.MULTILINE)


def _started_controller_manager(root: Any, component_id: str) -> str | None:
    """`component_id`'s running controller manager as its last start named it
    (`controller_manager_g<N>`): the manager block of the started controllers
    file its launch artifact records (written before the start); None only
    without a launch artifact."""

    for record in root.rglob("controller_launch_artifacts.json"):
        artifact = json.loads(record.read_bytes())
        if artifact.get("controllable_component_id") != component_id:
            continue
        blocks = _MANAGER_BLOCK.findall(
            open(artifact["started_controllers_file"], encoding="utf-8").read())
        assert len(blocks) == 1, f"one started controller manager of {component_id}: {blocks}"
        return blocks[0][0]
    return None


def _switch_off_arm_controller(root: Any, component_id: str) -> str:
    """Deactivates the stock JTC of `component_id`'s Mock controller manager
    through its own service, as an operator's or a fault's switch would; the
    controller's name. The manager is the one its last start named; only
    without a launch artifact, the highest generation listed (a stopped one
    may linger on the graph until its lease expires)."""

    import rclpy  # noqa: PLC0415
    from controller_manager_msgs.srv import ListControllers, SwitchController  # noqa: PLC0415

    started = _started_controller_manager(root, component_id)
    rclpy.init()
    node = rclpy.create_node("manyforge_edge_failure_test")
    try:
        # A new node sees the ROS graph only after discovery: read until the
        # manager's service shows, up to the bound.
        deadline = time.monotonic() + runs.STEP_BOUND_S
        while True:
            managers = {name.removesuffix("/list_controllers")
                        for name, types in node.get_service_names_and_types()
                        if "controller_manager_msgs/srv/ListControllers" in types
                        and component_id in name}
            if (started in managers if started else managers) or time.monotonic() > deadline:
                break
            rclpy.spin_once(node, timeout_sec=0.05)
        generations = {int(match.group(1)): name for name in managers
                       if (match := re.search(r"/controller_manager_g(\d+)$", name))}
        manager = started or (generations[max(generations)] if generations else None)
        assert manager in managers, f"the running controller manager of {component_id}: {managers}"

        def call(service_type: Any, service: str, request: Any) -> Any:
            client = node.create_client(service_type, service)
            assert client.wait_for_service(timeout_sec=runs.STEP_BOUND_S), service
            future = client.call_async(request)
            rclpy.spin_until_future_complete(node, future, timeout_sec=runs.STEP_BOUND_S)
            assert future.done(), service
            return future.result()

        listed = call(ListControllers, f"{manager}/list_controllers", ListControllers.Request())
        (jtc,) = [row.name for row in listed.controller
                  if row.type == JTC_TYPE and row.state == "active"]
        request = SwitchController.Request()
        request.deactivate_controllers = [jtc]
        request.strictness = SwitchController.Request.STRICT
        assert call(SwitchController, f"{manager}/switch_controller", request).ok
        return jtc
    finally:
        node.destroy_node()
        rclpy.shutdown()


def test_a_controller_switched_off_mid_run_ends_the_motion_typed() -> None:
    """The arm's stock controller is deactivated while the run moves: the
    controller ends the goal and refuses the next; the run ends with the
    host's typed answer, nothing hangs."""

    with _dual_robot_stack() as stack:
        applied, _ = _load_scenario(stack, PICK_AND_PLACE)
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=20.0) as client:
            run = runs.execute(stack, applied)
            assert runs.wait_first_motion(stack, run)
            _switch_off_arm_controller(stack.root, "lite6")
            runs.drive_to_end(client, PICK_AND_PLACE, run)
            observed = runs.observe_run(stack, run)
            assert observed["state"] in runs.ENDED_RUN_STATES
            runs.check_golden(f"{PICK_AND_PLACE}.controller_switched_off", observed)

        # Leave the test stack's normal shutdown in charge. The Manager's
        # waitpid report proves the actual host's exit independently of the
        # shutdown command response. Drain the log before reading it.
        manager = stack.manager
        assert manager is not None and manager.poll() is None
        log = stack.root / "process-stack.log"
        shutdown_offset = log.stat().st_size
        stack.close(close_log=False)
        with log.open("rb") as stream:
            stream.seek(shutdown_offset)
            shutdown = stream.read().decode("utf-8", errors="replace")
        assert manager.returncode == 0, shutdown
        host_pids = re.findall(r"execution host child shutdown requested: pid=(\d+)", shutdown)
        assert len(host_pids) == 1, shutdown
        host_pid = host_pids[0]
        assert re.search(rf"^execution host child exited: pid={host_pid} status=0\s*$",
                         shutdown, re.MULTILINE), shutdown

        # Read committed History after both owners have gone. A live page
        # before shutdown cannot rule out a late handoff record.
        (history,) = stack.history_directory.glob("history.v*.sqlite3")
        with closing(sqlite3.connect(f"{history.as_uri()}?mode=ro", uri=True)) as database:
            # Manager and host each request a planned Stop. Each failure can
            # raise its own Halt. Pair by event identity across the whole start.
            accepted = set()
            completed = set()
            failed_participants = set()
            for kind, event_id, payload in database.execute(
                """
                SELECT event_type, json_extract(payload_json, '$.stop_event_id'),
                       json_extract(payload_json, '$.journal_payload')
                FROM historian_events WHERE application_start_id = ?
                  AND event_type IN ('stop_event_accepted', 'stop_event_completed')
                ORDER BY sequence
                """,
                (stack.application_start_id,),
            ):
                stop = json.loads(payload)
                assert event_id == stop["event_id"] and event_id > 0, stop
                if kind == "stop_event_accepted":
                    assert event_id not in accepted, stop
                    accepted.add(event_id)
                    continue
                assert event_id in accepted and event_id not in completed, stop
                completed.add(event_id)
                if stop["result"] == "some_failed":
                    failed_participants.update(
                        (entry["operation_id"], entry["participant_ordinal"])
                        for entry in stop["covered"] if entry["phase"] == "failed"
                    )
            assert completed == accepted, (accepted, completed)
            assert failed_participants, completed
            for operation_id, ordinal in failed_participants:
                # The ordinary handoff posts a subordinate state observation.
                # Inspect every participant error independently of the
                # transition reason, and prove the failed participant is present.
                state_rows = database.execute(
                    """
                    SELECT event.sequence, json_extract(participant.value, '$.participant_id.ordinal'),
                           json_extract(participant.value, '$.terminal_error.reason')
                    FROM historian_events AS event,
                         json_each(event.payload_json, '$.journal_payload.operation_state.participants')
                             AS participant
                    WHERE event.application_start_id = ?
                      AND json_extract(event.payload_json, '$.operation_id') = ?
                      AND json_extract(event.payload_json, '$.record_kind') = 'state_observed'
                    """,
                    (stack.application_start_id, operation_id),
                ).fetchall()
                assert any(seen_ordinal == ordinal for _, seen_ordinal, _ in state_rows), (
                    operation_id, ordinal, state_rows,
                )
                for sequence, seen_ordinal, reason in state_rows:
                    assert reason not in {
                        "late_cancel_outcome_unknown", "late_gripper_cancel_outcome_unknown",
                    }, (operation_id, seen_ordinal, sequence, reason)


def test_a_loaded_machine_gives_the_same_results() -> None:
    """Under stress-ng (every CPU, I/O, memory) in the container the run's
    results equal the unloaded golden: load moves timing only (E1, OD-240)."""

    stress = shutil.which("stress-ng")
    if stress is None:
        pytest.skip("stress-ng is not installed in this image")  # a failure in the lane (conftest)
    with _dual_robot_stack() as stack:
        applied, _ = _load_scenario(stack, PICK_AND_PLACE)
        load = subprocess.Popen(
            [stress, *STRESS_ARGUMENTS, "--timeout", f"{int(runs.RUN_END_BOUND_S)}s", "--quiet"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=os.environ.copy())
        try:
            with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as client:
                run = runs.execute(stack, applied)
                runs.drive_to_end(client, PICK_AND_PLACE, run)
                observed = runs.observe_run(stack, run)
        finally:
            load.terminate()
            load.wait(timeout=60)
        runs.check_golden(f"{PICK_AND_PLACE}.run", observed)
