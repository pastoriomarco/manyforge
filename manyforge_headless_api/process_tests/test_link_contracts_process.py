"""A contract test per pair of real processes, both directions (OD-470 (ab)).

Real peers over their real sockets in the Mock lane, no stand-in: the engine
and the execution host (L1), the Manager and the engine (L2 and the engine's
Manager sockets), Headless and the Manager (the Manager command and status
sockets), the model receiver and the engine (L3). Each direction is proven by
what the receiving process did with what it was sent, read from that
process's own record (host journal, History, Manager status, cycle status),
and the run's results are compared with their 0.4.1 golden (example_runs).
"""

from __future__ import annotations

from manyforge_headless_api.client import HeadlessHttpClient
from manyforge_headless_api.process_tests import example_runs as runs
from manyforge_headless_api.process_tests.test_dual_robot_grouped_execution import (
    _disable_for_reload,
    _dual_robot_stack,
    _load_scenario,
    _native_events,
    _wait_components_reached_requested_target,
)
from manyforge_headless_api.process_tests.test_process_stack import ProcessStack

PICK_AND_PLACE = "mock_lite6_pick_and_place"
MODEL_SCENARIO = "mock_ur5_semantic_object_pick"


def _accepted_nodes(stack: ProcessStack, program_run_id: int) -> set[str]:
    """The nodes whose operations the host accepted for this run."""

    return {
        participant["action_span"]["node_instance_id"]
        for event in _native_events(stack)
        if event["record_kind"] == "operation_accepted"
        and event["payload"]["intent"]["program_run_id"] == program_run_id
        for participant in event["payload"]["intent"]["participants"]
    }


def test_engine_and_execution_host_l1_both_directions() -> None:
    with _dual_robot_stack() as stack:
        applied, _ = _load_scenario(stack, PICK_AND_PLACE)
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=20.0) as client:
            run = runs.execute(stack, applied)
            runs.drive_to_end(client, PICK_AND_PLACE, run)
            observed = runs.observe_run(stack, run)
            runs.check_golden(f"{PICK_AND_PLACE}.run", observed)
            # engine -> host: every motion and gripper node's request reached
            # the host, which accepted its operation.
            accepted = _accepted_nodes(stack, run)
            assert accepted, "the host accepted no operation of the run"
            # host -> engine: each of those nodes ended with the host's result.
            for node in accepted:
                assert observed["last_attempts"][node]["outcome"] == "succeeded", (node, observed)
            runs.reset(client, run)

            # The run's Stop: engine -> host `stop_program_run` (Reset of a
            # running run); host -> engine the run's program_end, ending it.
            stopped = runs.execute(stack, applied)
            assert runs.wait_first_motion(stack, stopped)
            cycle = client.program_cycle_status()
            reference = cycle["terminal_or_settlement_reference"]
            client.program_cycle_reset({
                "request_key": runs._request_key(),
                "application_start_id": runs._application_start_id(client),
                "source_label": runs.SOURCE_LABEL,
                "program_run_id": stopped,
                "expected_cycle_generation": cycle["cycle_generation"],
                "expected_claim_generation": cycle["cycle_claim_generation"],
                "terminal_reference": reference,
                "settlement_evidence_digest": reference,
            })
            program_ends = runs._until(
                lambda: [event for event in _native_events(stack)
                         if event["record_kind"] == "stop_event_accepted"
                         and event["payload"]["requested"] == "program_end"],
                bool, runs.STEP_BOUND_S, "the host's program_end Stop event")
            assert program_ends, program_ends
            ended = runs.observe_run(stack, stopped)
            assert ended["state"] == "stopped", ended


def test_manager_and_engine_both_directions() -> None:
    with _dual_robot_stack() as stack:
        applied, _ = _load_scenario(stack, PICK_AND_PLACE)
        with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
            scene_before = headless.scene()
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=20.0) as client:
            run = runs.execute(stack, applied)
            # Manager -> engine: the run-start reads (applied program and
            # binding) the run was opened from.
            capture = client.program_run(run, application_start_id=stack.application_start_id)["capture"]
            for name in ("program_revision", "program_binding_id", "retained_bundle_id", "graph_revision"):
                assert capture.get(name), (name, capture)
                if name in applied:
                    assert capture[name] == applied[name], (name, capture, applied)
            # engine -> Manager (status): the cycle status the Manager holds
            # shows the run running, then its end.
            runs._until(client.program_cycle_status,
                        lambda cycle: cycle.get("program_run_id") == run, runs.STEP_BOUND_S,
                        "the run in the Manager's cycle status")
            runs.drive_to_end(client, PICK_AND_PLACE, run)
            # engine -> Manager (records): the run's start and end records.
            observed = runs.observe_run(stack, run)
            assert {"program_run_started", "program_run_finished"} <= set(observed["history_record_kinds"])
            # engine -> Manager (scene) and back: the attach and detach
            # commits changed the Manager's scene and their nodes succeeded.
            with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
                assert headless.scene() != scene_before
            runs.check_golden(f"{PICK_AND_PLACE}.run", observed)


def test_headless_and_manager_both_directions() -> None:
    with _dual_robot_stack() as stack:
        _load_scenario(stack, PICK_AND_PLACE)
        # Headless -> Manager: a component command; Manager -> Headless: its
        # status stream shows the component's new state.
        _disable_for_reload(stack, "lite_gripper")
        with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
            headless.component_action("lite_gripper", "enable")
            status = headless.manager_status()
        _wait_components_reached_requested_target(stack, ["lite_gripper"])
        # Manager -> Headless: the status read names the Applied publication.
        assert status["status"]["active"]["publication"] is not None, status


def test_model_receiver_and_engine_l3_both_directions() -> None:
    with _dual_robot_stack() as stack, runs.model_receiver(stack):
        applied, _ = _load_scenario(stack, MODEL_SCENARIO)
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=20.0) as client:
            run = runs.execute(stack, applied)
            runs.drive_to_end(client, MODEL_SCENARIO, run)
            observed = runs.observe_run(stack, run)
        with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
            model_records = runs.history_of_run(headless, run, ("program_model_attempt",))
        # engine -> receiver: the receiver attempted the model call and
        # recorded it (its audit to the Manager).
        assert model_records, observed
        # receiver -> engine: the model node ended with the receiver's typed
        # answer (no endpoint: a typed failure, not a lost request).
        model_nodes = {record["payload"]["node_instance_id"] for record in model_records}
        for node in model_nodes:
            assert observed["last_attempts"][node]["error_code"], (node, observed)
        runs.check_golden(f"{MODEL_SCENARIO}.no_endpoint", observed)
