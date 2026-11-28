"""JR-41: a process test of Program Stop through the real Program engine.

The real processes, as in the dual-robot process tests: the Manager, the ROS
execution host with Mock ros2_control, the Program engine binary
(``manyforge_program_engine``, started by ``ProcessStack``), Headless and
Composer. The bundled two-robot Mock workbench (``mock_dual_arm_workbench``:
a Lite 6 and a UR5e in parallel, each two joint moves in sequence) is
loaded, Executed and Run; while both robots' first moves are executing, the
operator's Program Stop is issued.

Program Stop is the engine's Forced Program End: the Kernel's
``stop_program_run`` (``end_program_run``, Stop kind ``program_end``),
pushed back to the engine as the run's F3 ``program_end``; the engine ends
the tree (D4: each ended motion's result is recorded once its cancel is
confirmed) and the run ends ``stopped``. The operator surface has no
separate Program Stop command: it is the first phase of Reset (spec 400
"Reset ... invokes the exact run-scoped Kernel controlled Stop, and waits for
owner-issued settlement"; cycle_owner.cpp StartReset), so the test issues
Reset of the running cycle and follows it.

TODO(JR-41, spec 400 "The public Program-run surface ... exposes ... Program
Stop"): spec 400 names a public Program Stop of one exact run, but neither
the engine's P1 (engine_surface.cpp routes) nor the API has one; today the
operator's Program Stop is Reset's first phase. Is a separate Program Stop
command still intended?

Asserted, all from the real processes' own reports:
- the Reset command is accepted and its row ends ``succeeded`` (the Stop
  command ends);
- the host journal shows exactly one ``program_end`` Stop event for this run,
  completed with result ``stopped``, covering the moves that were executing,
  whose operations end ``stopped`` with that event;
- the run ends ``stopped`` (before Reset's later phases), each move that was
  running shows ``interrupted`` (its recorded outcome, E4/E12), and the moves
  never entered show neither ``success`` nor ``interrupted``.

No fixed wait: every bound is a generous upper bound on a reaction that has
a true end (OD-240); a false expiry only fails the test.
"""

from __future__ import annotations

import json
import time
from typing import Any

import pytest

from manyforge_headless_api.client import HeadlessHttpClient
from manyforge_headless_api.process_tests.test_dual_robot_grouped_execution import (
    _application_start_id,
    _dual_robot_stack,
    _load_scenario,
    _native_events,
    _start_motion,
    _start_run,
    _wait_kernel_attention_reconciled,
)
from manyforge_headless_api.process_tests.test_dual_robot_stop_resume_process import (
    LITE6_FIRST,
    LITE6_SECOND,
    MOVES,
    UR5E_FIRST,
    UR5E_SECOND,
    WORKBENCH_SCENARIO,
    _until,
    _Watch,
)
from manyforge_headless_api.process_tests.test_process_stack import (
    _request_key,
    _runner_command_end,
)


SOURCE_LABEL = "program_stop_process_test"
# Upper bounds on reactions with a true end (OD-240): generous, never an
# outcome of their own.
FIRST_MOVES_EXECUTING_BOUND_S = 60.0
STOP_END_BOUND_S = 60.0


def _program_stop(client: HeadlessHttpClient, program_run_id: int) -> dict[str, Any]:
    """The operator's Program Stop of the running cycle: Reset, whose first
    phase is the engine's Forced Program End (``stop_program_run``)."""

    cycle = client.program_cycle_status()
    assert cycle["state"] == "running", cycle
    assert cycle["program_run_id"] == program_run_id, cycle
    return client.program_cycle_reset(
        {
            "request_key": _request_key(),
            "application_start_id": _application_start_id(client),
            "source_label": SOURCE_LABEL,
            "program_run_id": program_run_id,
            "expected_cycle_generation": cycle["cycle_generation"],
            "expected_claim_generation": cycle["cycle_claim_generation"],
            # A running cycle names no terminal reference (cycle_owner.cpp
            # StartReset: absent or null while Running).
            "terminal_reference": cycle["terminal_or_settlement_reference"],
            "settlement_evidence_digest": cycle["terminal_or_settlement_reference"],
        }
    )


def _program_end_events(
    stack: Any, operation_ids: set[int]
) -> tuple[list[dict[str, Any]], list[dict[str, Any]]]:
    """The host journal's ``program_end`` Stop events covering this run's
    operations, and their completions."""

    events = _native_events(stack)
    accepted = [
        event
        for event in events
        if event["record_kind"] == "stop_event_accepted"
        and event["payload"]["requested"] == "program_end"
        and operation_ids & {entry["operation_id"] for entry in event["payload"]["covered"]}
    ]
    ids = {event["payload"]["event_id"] for event in accepted}
    completed = [
        event
        for event in events
        if event["record_kind"] == "stop_event_completed"
        and event["payload"]["event_id"] in ids
    ]
    return accepted, completed


def test_program_stop_ends_the_run_stopped_with_each_running_nodes_outcome(
    capsys: pytest.CaptureFixture[str],
) -> None:
    with _dual_robot_stack() as stack:
        applied, _digest = _load_scenario(stack, WORKBENCH_SCENARIO)
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as client:
            watch = _Watch(stack, client)
            started = _start_run(
                stack,
                scenario_id=applied["scenario_id"],
                source_document_digest=applied["source_document_digest"],
                applied=applied,
            )
            program_run_id = started["capture"]["program_run_id"]
            _wait_kernel_attention_reconciled(stack)
            _start_motion(client, started, request_id="program-stop.run")

            # Both robots' first moves are executing (each mid-move).
            moving, seen = _until(
                lambda: watch.observe(program_run_id),
                lambda observed: {LITE6_FIRST, UR5E_FIRST} <= observed.executing,
                deadline=time.monotonic() + FIRST_MOVES_EXECUTING_BOUND_S,
            )
            assert moving, f"both first moves never executed together: {seen!r}"
            running = sorted(node for node in MOVES if seen.statuses.get(node) == "running")
            assert set(running) == {LITE6_FIRST, UR5E_FIRST}, seen.statuses
            operations = watch.operations_by_node(program_run_id)
            executing_ids = {max(operations[node]) for node in running}

            # The Program Stop.
            stop_at = time.monotonic()
            reply = _program_stop(client, program_run_id)

            # The run ends `stopped`, each running node with its recorded
            # outcome, before Reset's later phases (scene, claim).
            ended, terminal = _until(
                lambda: watch.run(program_run_id),
                lambda run: run["state"] in {"stopped", "succeeded", "failed"},
                deadline=stop_at + STOP_END_BOUND_S,
            )
            stopped_after_s = time.monotonic() - stop_at
            assert ended, f"the run did not end after the Program Stop: {terminal!r}"
            assert terminal["state"] == "stopped", terminal
            statuses = terminal["node_statuses"]
            for node in running:
                assert statuses.get(node) == "interrupted", (node, statuses)
            for node in (LITE6_SECOND, UR5E_SECOND):
                assert statuses.get(node) not in {"success", "interrupted", "running"}, (node, statuses)

            # The Stop command ends: the Reset row (its first phase the
            # Program Stop) ends succeeded and the cycle is idle again.
            row, cycle = _runner_command_end(client, reply, timeout_seconds=STOP_END_BOUND_S)
            assert row["end"]["outcome"] == "succeeded", row
            assert client.program_cycle_status()["state"] == "idle_after_reset"

            # The host's own record: one `program_end` Stop of this run,
            # completed `stopped`, covering the executing moves, whose
            # operations ended `stopped` by it.
            accepted, completed = _program_end_events(stack, executing_ids)
            assert len(accepted) == 1, accepted
            stop = accepted[0]["payload"]
            assert executing_ids <= {entry["operation_id"] for entry in stop["covered"]}, stop
            assert len(completed) == 1, completed
            assert completed[0]["payload"]["result"] == "stopped", completed
            for operation_id in executing_ids:
                contained = watch.native.read(operation_id)["operation"]
                assert contained["state"] == "stopped", contained
                assert contained["stop_event_id"] == stop["event_id"], contained

        with capsys.disabled():
            print(
                "\nProgram Stop: "
                + json.dumps(
                    {
                        "program_run_id": program_run_id,
                        "running_at_stop": running,
                        "stopped_operation_ids": sorted(executing_ids),
                        "stop_event_id": stop["event_id"],
                        "run_stopped_after_s": round(stopped_after_s, 3),
                        "node_statuses": statuses,
                        "reset_steps_end": row["end"],
                    },
                    sort_keys=True,
                    default=str,
                )
            )
