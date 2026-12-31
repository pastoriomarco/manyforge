"""Shared steps of the 0.4.2 end-to-end, contract and edge process tests
(OD-470 (ab)): the shipped example Scenarios, the operator's run commands, and
the run observation compared with its recorded golden.

Built on the existing process stack (test_process_stack.ProcessStack, the
dual-robot Mock cell of test_dual_robot_grouped_execution): the real Manager,
ROS execution host with Mock ros2_control, Program engine, Headless and
Composer. Every wait is an upper bound on a reaction that has a true end
(OD-240); a false expiry only fails the test.

Goldens (tests/contract/golden/<name>.json) are the observed results of the
same steps on 0.4.1 (characterization first, REBUILD-042-POLICY rule 3): a
lane with MANYFORGE_E2E_RECORD_GOLDEN=1 writes a missing golden once and
never overwrites one; otherwise a missing golden fails. A golden differs
from its 0.4.1 recording only where 0.4.1 had a defect, each named here:
mock_dual_arm_separate_groups has operation_completed (0.4.1's journal could
coalesce an operation's completion row away before History read it).
A golden also differs where an approved change adds to what a run records,
each named here and to be confirmed by both real runs before it counts as
observed: mock_ur5_semantic_object_pick.no_endpoint and
.model_receiver_lost list program_scene_selection_build among their History
record kinds (OD-642: the model receiver commits a scene-selection build's
summary before its node answers; both runs build before the model query
fails or the receiver is lost); mock_lite6_io_nodes records its value
change (record_ack_timeout) as an attempt of its own instead of a count.
Goldens added in 0.5.0 are that version's own results, checked by hand
against what the Scenario is meant to show.

A Scenario whose Program queries a model runs with its external edges
(external_edges): the model receiver as the launcher starts it, and the
recorded-response model server and viewer of model_endpoint_standin.py
(OD-470 (ba)).
"""

from __future__ import annotations

from contextlib import ExitStack, contextmanager
import json
import os
import subprocess
import sys
import time
from pathlib import Path
from typing import Any, Callable, Iterator

from manyforge_headless_api.client import HeadlessClientError, HeadlessHttpClient
from manyforge_headless_api.process_tests.test_dual_robot_grouped_execution import (
    _application_start_id,
    _native_events,
    _start_run,
    _wait_kernel_attention_reconciled,
)
from manyforge_headless_api.process_tests.model_endpoint_standin import (
    ModelEndpointStandIn,
    ViewerSnapshotStandIn,
    attaches_snapshot,
    queries_model,
)
from manyforge_headless_api.process_tests.test_managed_execution_path import TERMINAL_STATES
from manyforge_headless_api.process_tests.test_process_stack import (
    ProcessStack,
    _request_key,
    _runner_command_end,
    _runner_command_succeeded,
)

REPOSITORY_ROOT = Path(__file__).resolve().parents[2]
EXAMPLES = REPOSITORY_ROOT / "examples"
GOLDEN_ROOT = REPOSITORY_ROOT / "tests" / "contract" / "golden"
SOURCE_LABEL = "example_end_to_end_process_test"

ENDED_RUN_STATES = frozenset({"succeeded", "failed", "stopped"})
# Upper bounds on reactions with a true end (OD-240).
RUN_END_BOUND_S = 300.0
STEP_BOUND_S = 60.0

# Every shipped mock_* example without a Real component runs here (one with a
# Real component is hardware acceptance's). The others are covered elsewhere
# (OD-470 (ba)), by their name's prefix:
COVERED_ELSEWHERE = {
    "sim_": "the release Isaac live check",
    "real_": "hardware acceptance",
}
# The per-push subset (OD-470 (ab) "a subset per push, all nightly"): robot,
# gripper and scene; I/O and values; two independent groups.
PUSH_SUBSET = (
    "mock_lite6_pick_and_place",
    "mock_lite6_io_nodes",
    "mock_dual_arm_separate_groups",
)
# The recovery action the operator chooses at a failure hold, per Scenario
# whose story has one (its description): Scenario -> action.
HOLD_ACTIONS: dict[str, str] = {
    "mock_lite6_intervention_hold": "continue_with_failure",
}


def shipped_examples() -> list[str]:
    return sorted(path.name.removesuffix(".scenario") for path in EXAMPLES.glob("*.scenario"))


def needs_hardware(name: str) -> bool:
    """A component of the Scenario runs on the Real lane (a camera, a robot)."""
    deployment = json.loads((EXAMPLES / f"{name}.scenario" / "deployment.yaml").read_text(encoding="utf-8"))
    return any(component.get("lane") == "real" for component in deployment["components"])


def mock_examples() -> list[str]:
    return [name for name in shipped_examples() if name.startswith("mock_") and not needs_hardware(name)]


def scope() -> str:
    value = os.environ.get("MANYFORGE_TEST_SCOPE", "push")
    if value not in {"push", "nightly"}:
        raise RuntimeError(f"MANYFORGE_TEST_SCOPE must be push or nightly, not {value!r}")
    return value


def scenarios_in_scope() -> list[str]:
    return list(PUSH_SUBSET) if scope() == "push" else mock_examples()


# --- external edges -------------------------------------------------------------


@contextmanager
def model_receiver(stack: ProcessStack) -> Iterator[subprocess.Popen[bytes]]:
    """The model receiver as the launcher starts it (orchestrator.py: the
    Manager run root and Composer's snapshot render)."""

    process = subprocess.Popen(
        [sys.executable, "-X", "faulthandler", "-m", "manyforge_model_receiver",
         "--manager-run-root", str(stack.manager_run_root),
         "--snapshot-url", f"{stack.composer_url}/api/scene/snapshot/render",
         "--application-start-id", stack.application_start_id],
        stdout=stack.log, stderr=subprocess.STDOUT, env=os.environ.copy())
    try:
        socket = stack.manager_run_root / "model-receiver.sock"
        deadline = time.monotonic() + STEP_BOUND_S
        while not socket.is_socket():
            assert process.poll() is None, f"the model receiver exited {process.returncode}"
            assert time.monotonic() < deadline, "the model receiver did not serve its socket"
            time.sleep(0.02)
        yield process
    finally:
        process.terminate()
        process.wait(timeout=30)


@contextmanager
def external_edges(stack: ProcessStack, scenario_id: str) -> Iterator[None]:
    """What a Scenario needs outside the stack: for a Program that queries a
    model, the model receiver and the recorded model server, and for a
    snapshot attachment the recorded viewer. Each recorded edge must have
    answered every request it got from its recording."""

    if not queries_model(scenario_id):
        yield
        return
    with ExitStack() as edges:
        endpoint = edges.enter_context(ModelEndpointStandIn(scenario_id))
        edges.enter_context(model_receiver(stack))
        viewer = (edges.enter_context(ViewerSnapshotStandIn(stack.composer_url, scenario_id))
                  if attaches_snapshot(scenario_id) else None)
        yield
        assert not endpoint.unmatched, (
            f"{scenario_id}: model requests with no recorded response (record again): "
            f"{json.dumps(endpoint.unmatched, sort_keys=True)}")
        assert viewer is None or viewer.answered > 0, f"{scenario_id}: the viewer was never asked"


# --- run commands ------------------------------------------------------------


def controls(client: HeadlessHttpClient, program_run_id: int) -> dict[str, Any]:
    return client.request(
        "GET",
        f"/api/program/runs/{program_run_id}/runtime-controls",
        params=(("application_start_id", _application_start_id(client)),),
    )


def _until(read: Callable[[], Any], done: Callable[[Any], bool], bound_s: float, what: str) -> Any:
    deadline = time.monotonic() + bound_s
    last = read()
    while not done(last):
        if time.monotonic() > deadline:
            raise AssertionError(f"{what} within {bound_s} s; last read: {last!r}")
        time.sleep(0.02)
        last = read()
    return last


def _groups(client: HeadlessHttpClient, program_run_id: int) -> list[dict[str, Any]]:
    selections = controls(client, program_run_id).get("execution_selections") or {}
    return list(selections.get("groups") or [])


def execute(
    stack: ProcessStack, applied: dict[str, Any],
    after_start: Callable[[], None] | None = None,
) -> int:
    """Execute (the run starts held), then Run every ready group; the run id.
    `after_start` runs once the start has succeeded (the engine's L3 link to
    the model receiver is made at that start), before the groups run."""

    started = _start_run(
        stack, scenario_id=applied["scenario_id"],
        source_document_digest=applied["source_document_digest"], applied=applied,
    )
    program_run_id = started["capture"]["program_run_id"]
    if after_start is not None:
        after_start()
    _wait_kernel_attention_reconciled(stack)
    with HeadlessHttpClient(stack.composer_url, timeout_seconds=20.0) as client:
        if any(group.get("start_allowed") for group in _groups(client, program_run_id)):
            selections = controls(client, program_run_id)["execution_selections"]
            reply = client.program_run_motion_start(program_run_id, {
                "request_key": _request_key(),
                "application_start_id": _application_start_id(client),
                "source_label": SOURCE_LABEL,
                "program_run_id": program_run_id,
                "expected_hold_revision": selections["hold_revision"],
                "reason": "end-to-end Run",
                "group_ids": ["all"],
            })
            _runner_command_succeeded(client, reply)
    return program_run_id


def wait_first_motion(stack: ProcessStack, program_run_id: int) -> bool:
    """Whether a motion of this run was accepted by the host before the run
    ended (the Stop then lands mid-motion)."""

    with HeadlessHttpClient(stack.composer_url, timeout_seconds=10.0) as client:
        start = _application_start_id(client)

        def read() -> tuple[bool, str]:
            accepted = any(
                event["record_kind"] == "operation_accepted"
                and event["payload"]["intent"]["program_run_id"] == program_run_id
                for event in _native_events(stack))
            state = client.program_run(program_run_id, application_start_id=start)["state"]
            return accepted, state

        accepted, _ = _until(read, lambda last: last[0] or last[1] in ENDED_RUN_STATES,
                             STEP_BOUND_S, "a motion of the run accepted or the run ended")
        return accepted


def stop_all(client: HeadlessHttpClient, program_run_id: int) -> dict[str, Any]:
    """The operator's Stop of every group (answered at once by the Stop lane)."""

    try:
        return client.program_run_motion_stop(program_run_id, {
            "request_key": _request_key(),
            "application_start_id": _application_start_id(client),
            "source_label": SOURCE_LABEL,
            "program_run_id": program_run_id,
            "group_ids": ["all"],
            "reason": "end-to-end Stop",
        })
    except HeadlessClientError as error:
        return {"ok": False, "code": error.code, "details": error.details}


def wait_held_or_ended(client: HeadlessHttpClient, program_run_id: int) -> str:
    """`held` once every group is held with Resume allowed, else the run's end."""

    start = _application_start_id(client)

    def read() -> str:
        run = client.program_run(program_run_id, application_start_id=start)
        if run["state"] in ENDED_RUN_STATES:
            return run["state"]
        groups = _groups(client, program_run_id)
        if groups and all(g["state"] == "held" and g.get("resume_allowed") for g in groups):
            return "held"
        return "settling"

    return _until(read, lambda state: state != "settling", STEP_BOUND_S, "the Stop settled")


def submit_resume_all(client: HeadlessHttpClient, program_run_id: int) -> dict[str, Any]:
    selections = controls(client, program_run_id)["execution_selections"]
    return client.program_run_motion_resume(program_run_id, {
        "request_key": _request_key(),
        "application_start_id": _application_start_id(client),
        "source_label": SOURCE_LABEL,
        "program_run_id": program_run_id,
        "group_ids": ["all"],
        "expected_hold_revision": selections["hold_revision"],
        "reason": "end-to-end Resume",
    })


def resume_all(client: HeadlessHttpClient, program_run_id: int) -> None:
    _runner_command_succeeded(client, submit_resume_all(client, program_run_id))


def drive_to_end(client: HeadlessHttpClient, scenario_id: str, program_run_id: int) -> dict[str, Any]:
    """Follows the run to its end, answering a failure hold with the
    Scenario's documented choice (HOLD_ACTIONS); any other hold fails."""

    start = _application_start_id(client)
    deadline = time.monotonic() + RUN_END_BOUND_S
    while True:
        run = client.program_run(program_run_id, application_start_id=start)
        if run["state"] in ENDED_RUN_STATES:
            return run
        offers = controls(client, program_run_id).get("recovery_offers") or []
        if offers:
            action = HOLD_ACTIONS.get(scenario_id)
            assert action is not None, f"{scenario_id}: an unexpected hold: {offers!r}"
            offer = offers[0]["offer"]
            reply = client.cycle_recovery_action({
                "request_key": _request_key(),
                "application_start_id": start,
                "source_label": SOURCE_LABEL,
                "offer_id": offer["offer_id"],
                "offer_revision": offer["offer_revision"],
                "action_id": action,
                "reason": f"end-to-end {action}",
            })
            _runner_command_end(client, reply)
        assert time.monotonic() < deadline, f"{scenario_id}: no run end within {RUN_END_BOUND_S} s: {run!r}"
        time.sleep(0.05)


def reset(client: HeadlessHttpClient, program_run_id: int) -> None:
    """Reset of the ended run, back to the initial Scene: the next run starts
    from the same Scene as this one, whatever the Program did to it."""

    cycle = client.program_cycle_status()
    reference = cycle["terminal_or_settlement_reference"]
    reply = client.program_cycle_reset({
        "request_key": _request_key(),
        "application_start_id": _application_start_id(client),
        "source_label": SOURCE_LABEL,
        "program_run_id": program_run_id,
        "expected_cycle_generation": cycle["cycle_generation"],
        "expected_claim_generation": cycle["cycle_claim_generation"],
        "terminal_reference": reference,
        "settlement_evidence_digest": reference,
        "reload_initial_scene": True,
    })
    _runner_command_succeeded(client, reply)
    assert client.program_cycle_status()["state"] == "idle_after_reset"


# --- observation and goldens ---------------------------------------------------


def history_of_run(headless: HeadlessHttpClient, program_run_id: int,
                   event_types: tuple[str, ...] = ()) -> list[dict[str, Any]]:
    """Every History record of the run, oldest first, with its payload."""

    rows: list[dict[str, Any]] = []
    before: int | None = None
    while True:
        params: list[tuple[str, str | int]] = [("program_run_id", str(program_run_id)), ("limit", 32)]
        params += [("event_types", name) for name in event_types]
        if before is not None:
            params.append(("before_sequence", before))
        page = headless.history(params=params)
        rows.extend(page["events"])
        if not page["truncated"] or page["next_before_sequence"] is None:
            break
        before = page["next_before_sequence"]
    rows.sort(key=lambda row: row["sequence"])
    return [headless.history_detail(row["sequence"])["event"] for row in rows]


def _history_closed(headless: HeadlessHttpClient, rows: list[dict[str, Any]]) -> bool:
    """The run and each accepted operation and Stop have ended in History, and
    each completed operation's acknowledgement, recorded after it, is there."""

    if not any(row["event_type"] == "program_run_finished" for row in rows):
        return False
    operations = {row["payload"]["operation_id"] for row in rows
                  if row["event_type"] == "operation_accepted"}
    for row in rows:
        kind = row["event_type"]
        if kind.startswith("operation_") and kind.removeprefix("operation_") in TERMINAL_STATES:
            operations.discard(row["payload"]["operation_id"])
    if operations:
        return False
    completed, acknowledged = (
        {row["payload"]["operation_id"] for row in rows if row["event_type"] == kind}
        for kind in ("operation_completed", "operation_acknowledge_completed_accepted"))
    if not completed <= acknowledged:
        return False
    # Only the acceptance carries program_run_id. Look up the completion
    # by its Stop id within the same application start.
    for row in rows:
        if row["event_type"] == "stop_event_accepted":
            payload = row["payload"]
            if not headless.history(params=[
                ("application_start_id", payload["application_start_id"]),
                ("stop_event_id", str(payload["stop_event_id"])),
                ("event_types", "stop_event_completed"), ("limit", 1),
            ])["events"]:
                return False
    return True


def observe_run(stack: ProcessStack, program_run_id: int) -> dict[str, Any]:
    """The run's end as the operator and History see it, without times or
    generated ids: its state, its end record's facts, each node's final status
    and last attempt's outcome and error code, and the History record kinds.
    History follows the run asynchronously. Wait for all accepted work to end."""

    with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
        # A stopped run is `stopping` until its robots are at rest.
        run = _until(
            lambda: headless.program_run(program_run_id, application_start_id=stack.application_start_id),
            lambda last: last["state"] in ENDED_RUN_STATES, STEP_BOUND_S, "the run to end")
        events = _until(
            lambda: history_of_run(headless, program_run_id),
            lambda rows: _history_closed(headless, rows),
            STEP_BOUND_S, "the run, its operations and its Stops to close in History")
    finished = [row for row in events if row["event_type"] == "program_run_finished"]
    # The end facts are the record's `run_event` member (flat scalars beside
    # program_run_id and the times), not a `facts` member. A missing or empty
    # container would compare only nulls, so it fails here.
    facts = finished[-1]["payload"].get("run_event")
    assert isinstance(facts, dict) and facts.get("end_reason"), (
        f"program_run_finished of run {program_run_id} has no run_event end facts: "
        f"{finished[-1]['payload']!r}")
    attempts: dict[str, dict[str, Any]] = {}
    for row in events:
        if row["event_type"] != "program_node_attempt_finished":
            continue
        payload = row["payload"]
        error = payload.get("error") or {}
        attempts[payload["attempt"]["node_instance_id"]] = {
            "outcome": payload.get("outcome"), "error_code": error.get("code")}
    return {
        "state": run["state"],
        "end": {name: facts.get(name) for name in
                ("end_reason", "stopped_by", "rule_id", "component_id", "node_instance_id")},
        "run_finished_records": len(finished),
        "node_statuses": dict(sorted(run.get("node_statuses", {}).items())),
        "last_attempts": dict(sorted(attempts.items())),
        # `program_run_text_sizes` is an optional measurement written for runs
        # in which a Program key held text, in a separate record queue from the
        # finished event: it is not part of the run's outcome kinds, and no
        # test waits for it. A blend is best effort: whether the next move was
        # ready in time is timing, not outcome.
        "history_record_kinds": sorted({row["event_type"] for row in events}
                                       - {"program_run_text_sizes", "blend_not_possible"}),
    }


def check_golden(name: str, observed: dict[str, Any], *, keys: tuple[str, ...] | None = None) -> None:
    """`observed` equals the recorded golden `name` (only `keys` when given).
    An example's golden (`<example>.run`) is recorded only from a run that
    succeeded: a failed one would make the example's defect its reference."""

    path = GOLDEN_ROOT / f"{name}.json"
    if not path.exists():
        if os.environ.get("MANYFORGE_E2E_RECORD_GOLDEN") == "1" and keys is None:
            assert not name.endswith(".run") or observed["state"] == "succeeded", (
                f"{name}: a run that did not succeed is no golden: {json.dumps(observed, sort_keys=True)}")
            path.parent.mkdir(parents=True, exist_ok=True)
            with path.open("x", encoding="utf-8") as file:
                json.dump(observed, file, indent=2, sort_keys=True)
                file.write("\n")
            return
        raise AssertionError(f"no golden {path} (record it with MANYFORGE_E2E_RECORD_GOLDEN=1 and check it by hand); observed: "
                             f"{json.dumps(observed, sort_keys=True)}")
    golden = json.loads(path.read_text(encoding="utf-8"))
    if keys is not None:
        golden = {key: golden[key] for key in keys}
        observed = {key: observed[key] for key in keys}
    assert observed == golden, (
        f"{name}: differs from its golden\nobserved {json.dumps(observed, sort_keys=True)}\n"
        f"golden   {json.dumps(golden, sort_keys=True)}")
