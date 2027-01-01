"""Signal-move interrupt nodes over the real wire.

One Program Run on the ROS Mock lane drives ``motion.move_until_signal``
through the real Program Runner process and its production Kernel port
against the real execution host, Manager and Headless API. No fake transport:
the trip, its Stop terminal record and the node outcome are each read back
from the processes that own them.

Fixture: ``examples/mock_lite6_signal_moves.scenario`` (shared Deployment
``mock_lite6_signal_moves``), narrowed to its two move_until_signal nodes
and their ``node_outcome`` checks, and to the Lite6 Mock and Mock station_io
components (the ROS ``plc_io`` peer and the global rule are not part of this
check). The nodes author their Mock scripts: ``search_trip``
sets ``probe_contact`` false then true after 1000 ms; ``search_no_trip`` sets
``edge_sensor`` false with no later change.
"""

from __future__ import annotations

from contextlib import contextmanager
from copy import deepcopy
import importlib.util
import json
import os
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import time
from typing import Any, Iterator

import pytest

from manyforge_headless_api.client import HeadlessHttpClient
from manyforge_headless_api.process_tests.host_probe import HostProbe
from manyforge_headless_api.process_tests.test_process_stack import (
    ProcessStack,
    _apply_command,
    _composer_fence,
    _composer_snapshot_stream,
    _matching_composer_snapshot,
    _read_only_tree,
    keep_failure_evidence,
)
from manyforge_headless_api.process_tests.test_dual_robot_grouped_execution import (
    _activate_loaded_components,
    _application_start_id,
    _component_states,
    _disable_for_reload,
    _native_events,
    _reset_cycle,
    _start_motion,
    _start_run,
    _wait_components_reached_requested_target,
    _wait_kernel_attention_reconciled,
    _wait_run_state,
)


REPOSITORY_ROOT = Path(__file__).resolve().parents[2]
TRIAL_SCENARIO = "mock_lite6_signal_moves"
# The trial's base project: its Lite6 Mock is the trial's unchanged robot.
BOOTSTRAP_SCENARIO = "mock_lite6_pick_and_place"
SCENARIO_ID = "mock_lite6_signal_moves_process"
# The dev workbench's ROS cell identity: the trial's proven bootstrap path.
CELL_ID = "canonical_empty_cell"
ADMISSION_FILENAME = f"canonical-empty-admission.{CELL_ID}.json"
KEPT_NODES = ("start_rest", "search_trip", "trip_outcome", "search_no_trip", "no_trip_outcome")
REQUIRED_ENVIRONMENT = (
    "MANYFORGE_MANAGER_DAEMON",
    "MANYFORGE_CANONICAL_EMPTY_PACKAGE_ROOT",
    "MANYFORGE_ROS2_CONTROL_EXECUTION_HOST",
    "MANYFORGE_ROBOPLAN_CANDIDATE_WORKER",
    "MANYFORGE_ACTIVATION_PREPARER",
    "MANYFORGE_EXAMPLE_SCENARIO_ROOT",
)


def _skip_reason() -> str | None:
    if importlib.util.find_spec("manyforge_headless_py") is None:
        return "needs the built manyforge_headless_py module on PYTHONPATH (combined native build)"
    missing = [name for name in REQUIRED_ENVIRONMENT
               if not os.environ.get(name) or not Path(os.environ[name]).exists()]
    if missing:
        return "needs the combined native build binaries/fixtures: " + ", ".join(missing)
    if not os.environ.get("AMENT_PREFIX_PATH"):
        return "needs the sourced ROS bringup overlay (Mock controllers); run in the ROS container"
    return None


def _write_signal_scenario(directory: Path) -> Path:
    """The trial (e) project narrowed to its two signal moves, written by the
    Composer Scenario save path (digests are the ones the GUI would write)."""

    from manyforge_composer.backend.scenario_artifacts import (
        build_scenario_document,
        load_scenario_artifact,
        save_scenario_artifact,
    )

    examples = Path(os.environ["MANYFORGE_EXAMPLE_SCENARIO_ROOT"])
    source = examples / f"{TRIAL_SCENARIO}.scenario"
    trial, _ = load_scenario_artifact(str(source), allowed_roots=[str(examples), str(REPOSITORY_ROOT)])
    program = deepcopy(trial["program_draft"])
    (root,) = program["forest"]
    root["children"] = [row for row in root["children"] if row["instance_id"] in KEPT_NODES]
    assert [row["instance_id"] for row in root["children"]] == list(KEPT_NODES), root
    program["blackboard"] = {"keys": [], "namespaces": []}
    deployment = deepcopy(trial["deployment_draft"])
    deployment["components"] = [
        row for row in deployment["components"] if row["component_id"] != "plc_io"
    ]
    deployment["policies"]["interrupt_rules"] = []
    target = directory / f"{SCENARIO_ID}.scenario"
    scenario = build_scenario_document(
        scenario_id=SCENARIO_ID,
        name=SCENARIO_ID,
        description="mock_lite6_signal_moves narrowed to move_until_signal trip/no-trip.",
        program_draft=program,
        deployment_draft=deployment,
        manyforge_version=(REPOSITORY_ROOT / "VERSION").read_text(encoding="utf-8").strip(),
        last_known_status="unknown",
    )
    save_scenario_artifact(
        scenario, str(target), allowed_roots=[str(directory), str(examples), str(REPOSITORY_ROOT)], overwrite=False,
        source_project_path=str(source),
    )
    return target


def _prepare_bootstrap(activation_root: Path) -> None:
    """The cell's empty predecessor, prepared exactly as the dev workbench's
    ROS bootstrap does (production ActivationPreparer). The workbench admits
    only ros2_control components there, so it is prepared from the trial's
    base (the same Lite6 Mock); the signal scenario is then Loaded."""

    from manyforge_behavior.canonical_artifact import canonical_json_bytes, raw_sha256_digest
    from manyforge_headless_api.activation_preparer import ActivationPreparer

    spec = importlib.util.spec_from_file_location(
        "manyforge_dev_workbench", REPOSITORY_ROOT / "scripts/dev-workbench.py"
    )
    assert spec is not None and spec.loader is not None
    workbench = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(workbench)
    examples = Path(os.environ["MANYFORGE_EXAMPLE_SCENARIO_ROOT"])
    captured, _ = workbench._capture_ros_bootstrap_project(
        str(examples / f"{BOOTSTRAP_SCENARIO}.scenario"), allowed_roots=[examples]
    )
    activation_root.mkdir()
    ActivationPreparer(
        executable=Path(os.environ["MANYFORGE_ACTIVATION_PREPARER"]),
        capability_root=REPOSITORY_ROOT,
        activation_root=activation_root,
        runtime_cell_id=CELL_ID,
        timeout_seconds=180,
        publish_canonical_empty=True,
    ).prepare(
        captured_input_digest=raw_sha256_digest(canonical_json_bytes(captured)), **captured
    )
    assert (activation_root / ADMISSION_FILENAME).is_file()


@contextmanager
def _signal_stack(scenario_writer=_write_signal_scenario) -> Iterator[tuple[ProcessStack, Path]]:
    # Short root: POSIX socket paths are bounded.
    with TemporaryDirectory(prefix="mf-sig-") as temporary_root:
        root = Path(temporary_root)
        scenarios = root / "scenarios"
        scenarios.mkdir()
        project = scenario_writer(scenarios)
        bootstrap = root / "bootstrap"
        _prepare_bootstrap(bootstrap)
        stack_root = root / "stack"
        stack_root.mkdir()
        with _read_only_tree(bootstrap):
            stack = ProcessStack(
                stack_root,
                package_root=bootstrap,
                cell_id=CELL_ID,
                composer_fs_roots=(scenarios, stack_root),
                freshness_milliseconds=120_000,
                enable_program_runner=True,
            )
            try:
                stack.prepare_native_package(ADMISSION_FILENAME, ros2_control=True)
                stack.start_manager()
                stack.start_program_runner()
                stack.start_api()
                stack.wait_manager_source()
                stack.wait_program_runner()
                stack.wait_authoring_admission(expected_allowed=True)
                stack.start_composer()
                stack.wait_composer()
                yield stack, project
            except BaseException:
                stack.log.flush()
                keep_failure_evidence(root)
                log_path = stack_root / "process-stack.log"
                if log_path.is_file():
                    print(
                        "\n--- signal-node process log ---\n"
                        + log_path.read_text(encoding="utf-8", errors="replace"),
                        file=sys.stderr,
                    )
                raise
            finally:
                stack.close()


def _load(
    stack: ProcessStack,
    project: Path,
    *,
    scenario_id: str = SCENARIO_ID,
    activate_components: bool = True,
) -> dict[str, Any]:
    """One ordinary Composer Load and Apply, optionally followed by activation."""

    with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as composer:
        # Load answers at acceptance; its row is followed to the end of the
        # whole Apply; components end prepared.
        loaded = _apply_command(
            composer, "/api/scenario/load", {"path": str(project)}, timeout_seconds=30.0
        )
        assert loaded["end"]["outcome"] == "succeeded", loaded
        if activate_components:
            component_ids = _activate_loaded_components(stack)
            # The Lite 6 robot controller owner `lite6` is a component too;
            # its inactive I/O members never reach the compiled cell.
            assert set(component_ids) == {
                "lite6", "lite6_robot", "lite_gripper", "station_io"
            }, component_ids
            _wait_components_reached_requested_target(stack, component_ids)
        stack.wait_authoring_admission(expected_allowed=True)
        applied = composer.program_applied()
        assert applied["scenario_id"] == scenario_id, applied
        return applied


def _write_runtime_configuration_candidate(directory: Path, project: Path) -> Path:
    """Write a new file for the same Scenario with one changed Lite6 setting."""

    from manyforge_composer.backend.scenario_artifacts import (
        build_scenario_document,
        load_scenario_artifact,
        save_scenario_artifact,
    )

    source, _ = load_scenario_artifact(str(project), allowed_roots=[str(directory), str(REPOSITORY_ROOT)])
    deployment = deepcopy(source["deployment_draft"])
    lite6 = next(
        row for row in deployment["components"]
        if row["component_id"] == "lite6_robot"
    )
    lite6["lanes"]["mock"]["initial_joint_positions_rad"][0] += 0.1
    # Same Scenario identity at a second path: folder, id and name are one name.
    target = directory / "runtime-apply" / f"{SCENARIO_ID}.scenario"
    target.parent.mkdir()
    candidate = build_scenario_document(
        scenario_id=SCENARIO_ID,
        name=SCENARIO_ID,
        description="Changes Lite6 runtime configuration; preserves the Scenario identity.",
        program_draft=source["program_draft"],
        deployment_draft=deployment,
        manyforge_version=(REPOSITORY_ROOT / "VERSION").read_text(
            encoding="utf-8"
        ).strip(),
        last_known_status="unknown",
    )
    save_scenario_artifact(
        candidate,
        str(target),
        allowed_roots=[str(directory), str(REPOSITORY_ROOT)],
        overwrite=False,
        source_project_path=str(project),
    )
    return target


def _runtime_controls(client: HeadlessHttpClient, program_run_id: int) -> dict[str, Any]:
    """The run's runtime controls, a read naming this start's ``A`` (1.6)."""

    return client.request(
        "GET",
        f"/api/program/runs/{program_run_id}/runtime-controls",
        params=(("application_start_id", _application_start_id(client)),),
    )


def _node_attempt_records(
    stack: ProcessStack, program_run_id: int, nodes: set[str], timeout_seconds: float = 10.0
) -> dict[str, dict[str, Any]]:
    """The ``program_node_attempt_finished`` History payloads of ``nodes`` in
    this run (one attempt each), read through the Headless History API. The
    page rows are summaries without payloads; each record's payload (the
    activity record: top-level ``outcome`` and ``error``, the node's facts
    under ``attempt``) comes from the event's detail read. History is written behind
    the run, so the read repeats until every node's record is there or the
    bound passes."""

    deadline = time.monotonic() + timeout_seconds
    with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
        while True:
            page = headless.history(params=(
                ("event_types", "program_node_attempt_finished"),
                ("program_run_id", str(program_run_id)),
                ("limit", 32),
            ))
            payloads = [
                headless.history_detail(row["sequence"])["event"]["payload"]
                for row in page.get("events", [])
            ]
            found = {
                payload["attempt"]["node_instance_id"]: payload
                for payload in payloads
                if payload["attempt"]["node_instance_id"] in nodes
            }
            if set(found) == nodes or time.monotonic() > deadline:
                return found
            time.sleep(0.1)


def _node_operations(stack: ProcessStack, program_run_id: int) -> dict[str, list[int]]:
    """Accepted native operation ids per Program node instance of this Run."""

    nodes: dict[str, list[int]] = {}
    for event in _native_events(stack):
        if (
            event["record_kind"] != "operation_accepted"
            or event["payload"]["intent"]["program_run_id"] != program_run_id
        ):
            continue
        (participant,) = event["payload"]["intent"]["participants"]
        node = participant["action_span"]["node_instance_id"]
        nodes.setdefault(node, []).append(event["operation_id"])
    return nodes


def _rule_row(operation: dict[str, Any]) -> tuple[str, dict[str, Any]]:
    """The operation's single participant and its single node-rule result."""

    (participant,) = operation["participants"]
    (row,) = participant["io_rule_outcomes"]
    return participant["participant_id"], row


def _stop_completed(stack: ProcessStack, event_id: int) -> dict[str, Any]:
    """The Stop event's completion row from the native events route."""

    deadline = time.monotonic() + 10.0
    while True:
        rows = [
            event["payload"]
            for event in _native_events(stack)
            if event["record_kind"] == "stop_event_completed"
            and event["payload"]["event_id"] == event_id
        ]
        if rows:
            (completed,) = rows
            return completed
        assert time.monotonic() < deadline, f"no stop_event_completed for {event_id}"
        time.sleep(0.02)


def _stop_chain(native: HostProbe, participant: dict[str, Any]) -> list[str]:
    """The robot's qualified Stop stage order of the exact Targets motion row."""

    inventory = native.targets()["targets"]
    rows = [
        row["command"]
        for component in inventory["components"]
        if component["controllable_component_id"] == participant["controllable_component_id"]
        for row in component["targets"]
        if row["command_target_id"] == participant["command_target_id"]
        and row["operation_capability_id"] == participant["capability_id"]
    ]
    (command,) = rows
    assert command.get("stop_response_error") is None, command
    return [stage["stage_id"] for stage in command["stop_response"]["stages"]]


@pytest.mark.skipif(_skip_reason() is not None, reason=str(_skip_reason()))
def test_move_until_signal_trips_and_completes_over_the_real_wire() -> None:
    with _signal_stack() as (stack, project):
        applied = _load(stack, project)
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as client:
            started = _start_run(
                stack,
                scenario_id=SCENARIO_ID,
                source_document_digest=applied["source_document_digest"],
                applied=applied,
            )
            program_run_id = started["capture"]["program_run_id"]
            _wait_kernel_attention_reconciled(stack)
            _start_motion(client, started, request_id="signal.motion-start")
            terminal_run = _wait_run_state(
                client, program_run_id, {"succeeded", "failed", "stopped"}, timeout_seconds=90.0
            )
        # The authored logic.check_value nodes read node_outcome.search_trip ==
        # signal_trip and node_outcome.search_no_trip == no_signal_trip from
        # the Run's blackboard; the sequence succeeds only if both match.
        assert terminal_run["state"] == "succeeded", terminal_run

        # Each node attempt's History record (OD-375, OD-467): how the move
        # ended (`ended_by`) and the node's result.
        attempts = _node_attempt_records(stack, program_run_id, {"search_trip", "search_no_trip"})
        assert set(attempts) == {"search_trip", "search_no_trip"}, attempts
        assert attempts["search_trip"]["attempt"]["ended_by"] == "condition", attempts
        assert attempts["search_trip"]["outcome"] == "succeeded", attempts  # on_signal: success
        assert attempts["search_no_trip"]["attempt"]["ended_by"] == "end_reached", attempts
        assert attempts["search_no_trip"]["outcome"] == "succeeded", attempts  # default on_no_signal
        # No operation failed or left its effect uncertain, and neither move
        # carries an error (as trial D asserts on its terminal status).
        assert not any(row["error"] for row in attempts.values()), attempts
        assert terminal_run["active_operation_count"] == 0, terminal_run
        assert terminal_run["operation_failures"] == [], terminal_run

        # The Kernel's typed rule result for the very operations the nodes ran.
        native = HostProbe(stack.execution_run_root, timeout_seconds=2.0)
        operations = _node_operations(stack, program_run_id)
        assert len(operations.get("search_trip", ())) == 1, operations  # no automatic retry
        assert len(operations.get("search_no_trip", ())) == 1, operations
        (trip_operation_id,) = operations["search_trip"]
        (no_trip_operation_id,) = operations["search_no_trip"]

        no_trip = native.read(no_trip_operation_id)["operation"]
        _, no_trip_row = _rule_row(no_trip)
        assert no_trip_row["terminal_cause"] == "no_signal_trip", no_trip_row
        assert no_trip_row["evidence"].get("trip") is None, no_trip_row

        trip = native.read(trip_operation_id)["operation"]
        participant_id, trip_row = _rule_row(trip)
        assert trip_row["terminal_cause"] == "signal_trip", trip_row
        assert trip_row["evidence"]["trip"] is not None, trip_row
        assert trip_row["stop_result"] in {"stopped", "stopped_escalated"}, trip_row
        event_id = trip_row["stop_event_id"]
        assert type(event_id) is int and event_id >= 1, trip_row

        # The participant's own Stop state (§6.3.1) names the stage that
        # contained the trip, within the robot's Stop chain; no journal read.
        (participant,) = trip["participants"]
        participant_stop = participant["stop"]
        assert participant_stop["stop_event_id"] == event_id, participant_stop
        assert participant_stop["phase"] == "stopped", participant_stop
        chain = _stop_chain(native, participant)
        assert participant_stop["containing_stage_id"] in chain, (participant_stop, chain)
        # The History completion row of that event agrees.
        completed = _stop_completed(stack, event_id)
        assert completed["result"] == trip_row["stop_result"], completed
        (entry,) = [row for row in completed["covered"]
                    if row["operation_id"] == trip_operation_id]
        assert entry["phase"] == "stopped", completed
        print(f"search_trip ({participant_id}): {trip_row['stop_result']}, contained by "
              f"stage {participant_stop['containing_stage_id']!r} of {chain}")


BLEND_OUTPUT_SCENARIO_ID = "mock_lite6_blend_output_process"


def _write_blend_output_scenario(
    directory: Path, triggers: dict[str, list[dict[str, Any]]] | None = None
) -> Path:
    """The signal-moves project with a Program of two blended moves and an
    In flow Set output between them. The first pose move only brings the robot
    to the start, so both blended moves are prepared while it runs.
    ``triggers``: the motion triggers of each move, by its instance."""

    from manyforge_composer.backend.scenario_artifacts import (
        build_scenario_document,
        load_scenario_artifact,
        save_scenario_artifact,
    )

    examples = Path(os.environ["MANYFORGE_EXAMPLE_SCENARIO_ROOT"])
    source = examples / f"{TRIAL_SCENARIO}.scenario"
    trial, _ = load_scenario_artifact(str(source), allowed_roots=[str(examples), str(REPOSITORY_ROOT)])
    program = deepcopy(trial["program_draft"])
    (root,) = program["forest"]
    authored = {row["instance_id"]: row for row in root["children"]}

    def move(instance_id: str, position_m: list[float], blend_zone_m: float) -> dict[str, Any]:
        node = deepcopy(authored["approach_search"])
        node["instance_id"] = instance_id
        node["parameters"]["goal"]["position_m"] = position_m
        node["parameters"]["blend_zone_m"] = blend_zone_m
        # Keep the original approach speed for the long positioning move.
        if instance_id != "move_to_side":
            node["parameters"]["velocity_scale"] = 0.2
        if triggers and instance_id in triggers:
            node["parameters"]["triggers"] = triggers[instance_id]
        return node

    root["children"] = [
        authored["start_rest"],
        move("move_to_side", [0.16, 0.08, 0.2], 0.0),
        move("move_to_corner", [0.2, 0.0, 0.2], 0.03),
        {
            "instance_id": "clamp_at_corner", "node_id": "io.set_output", "timing": "in_flow", "children": [],
            "parameters": {
                "signal": {"component_id": "station_io", "signal_name": "clamp"}, "value": True,
            },
        },
        move("move_past_corner", [0.16, -0.08, 0.2], 0.0),
    ]
    program["blackboard"] = {"keys": [], "namespaces": []}
    deployment = deepcopy(trial["deployment_draft"])
    deployment["components"] = [
        row for row in deployment["components"] if row["component_id"] != "plc_io"
    ]
    deployment["policies"]["interrupt_rules"] = []
    target = directory / f"{BLEND_OUTPUT_SCENARIO_ID}.scenario"
    scenario = build_scenario_document(
        scenario_id=BLEND_OUTPUT_SCENARIO_ID,
        name=BLEND_OUTPUT_SCENARIO_ID,
        description="Two blended Lite6 moves with an In flow output between them.",
        program_draft=program,
        deployment_draft=deployment,
        manyforge_version=(REPOSITORY_ROOT / "VERSION").read_text(encoding="utf-8").strip(),
        last_known_status="unknown",
    )
    save_scenario_artifact(
        scenario, str(target), allowed_roots=[str(directory), str(examples), str(REPOSITORY_ROOT)], overwrite=False,
        source_project_path=str(source),
    )
    return target


def _assert_station_output_on(stack: ProcessStack, signal: str) -> None:
    """Check the device sample independently of the attempt record."""
    with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as client:
        samples = {row["signal_id"]: row for row in client.io_signals()}
    sample = samples[f"station_io/{signal}"]
    assert sample["fresh"] and sample["value"] is True, sample


@pytest.mark.skipif(_skip_reason() is not None, reason=str(_skip_reason()))
def test_an_in_flow_output_is_written_between_two_blended_moves() -> None:
    with _signal_stack(_write_blend_output_scenario) as (stack, project):
        applied = _load(stack, project, scenario_id=BLEND_OUTPUT_SCENARIO_ID)
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as client:
            started = _start_run(
                stack,
                scenario_id=BLEND_OUTPUT_SCENARIO_ID,
                source_document_digest=applied["source_document_digest"],
                applied=applied,
            )
            program_run_id = started["capture"]["program_run_id"]
            _wait_kernel_attention_reconciled(stack)
            _start_motion(client, started, request_id="blend-output.motion-start")
            terminal_run = _wait_run_state(
                client, program_run_id, {"succeeded", "failed", "stopped"}, timeout_seconds=90.0
            )
        assert terminal_run["state"] == "succeeded", terminal_run
        assert terminal_run["operation_failures"] == [], terminal_run
        _assert_station_output_on(stack, "clamp")
        nodes = {"move_to_corner", "clamp_at_corner", "move_past_corner"}
        attempts = _node_attempt_records(stack, program_run_id, nodes)
        assert set(attempts) == nodes, attempts
        assert all(row["outcome"] == "succeeded" for row in attempts.values()), attempts
        # The robot did not stop at the corner: the controller took the joined
        # path, which is when the output is written.
        assert attempts["move_to_corner"]["attempt"]["ended_by"] == "commit", attempts
        assert attempts["move_past_corner"]["attempt"]["ended_by"] == "target", attempts


def _lamp_trigger(value: bool, point: dict[str, Any], **alternatives: dict[str, Any]) -> dict[str, Any]:
    signal = {"component_id": "station_io", "signal_name": "lamp"}
    return {"signal": signal, "value": value, "point": point, **alternatives}


@pytest.mark.skipif(_skip_reason() is not None, reason=str(_skip_reason()))
def test_motion_triggers_fire_along_two_blended_moves() -> None:
    triggers = {
        "move_to_corner": [
            _lamp_trigger(True, {"from": "start", "distance_m": 0.02}),
            _lamp_trigger(
                False, {"from": "end", "distance_m": 0.0},
                point_if_blending_out={"from": "end", "distance_m": 0.05},
            ),
        ],
        "move_past_corner": [
            _lamp_trigger(
                True, {"from": "start", "distance_m": 0.06},
                point_if_not_blended_in={"from": "start", "distance_m": 0.0},
            ),
        ],
    }

    def write_scenario(directory: Path) -> Path:
        return _write_blend_output_scenario(directory, triggers)

    with _signal_stack(write_scenario) as (stack, project):
        applied = _load(stack, project, scenario_id=BLEND_OUTPUT_SCENARIO_ID)
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as client:
            started = _start_run(
                stack,
                scenario_id=BLEND_OUTPUT_SCENARIO_ID,
                source_document_digest=applied["source_document_digest"],
                applied=applied,
            )
            program_run_id = started["capture"]["program_run_id"]
            _wait_kernel_attention_reconciled(stack)
            _start_motion(client, started, request_id="motion-triggers.motion-start")
            terminal_run = _wait_run_state(
                client, program_run_id, {"succeeded", "failed", "stopped"}, timeout_seconds=90.0
            )
        assert terminal_run["state"] == "succeeded", terminal_run
        assert terminal_run["operation_failures"] == [], terminal_run
        _assert_station_output_on(stack, "lamp")
        attempts = _node_attempt_records(stack, program_run_id, set(triggers))
        assert set(attempts) == set(triggers), attempts
        assert attempts["move_to_corner"]["attempt"]["ended_by"] == "commit", attempts
        rows = [
            row
            for node in ("move_to_corner", "move_past_corner")
            for row in attempts[node]["attempt"]["triggers"]
        ]
        assert [row["index"] for row in rows] == [0, 1, 0], rows
        assert all(row["fired"] for row in rows), rows
        # None: the write was not answered yet when the move's result went.
        assert all(row["outcome"] in {"succeeded", None} for row in rows), rows
        # The second one fires at its own point before the corner, or with the
        # controller's acceptance when that comes later.
        assert rows[0]["point_used"] == "point", rows
        assert rows[1]["point_used"] in {"point_if_blending_out", "at_commit"}, rows
        assert rows[2]["point_used"] in {"point", "at_commit"}, rows
        fired_at = [int(row["fired_at_ns"]) for row in rows]
        assert fired_at == sorted(fired_at), rows


IO_SCENARIO_ID = "mock_lite6_io_nodes_process"


def _write_mock_io_scenario(directory: Path) -> Path:
    """A D-derived Mock-only fixture, explicitly excluding the external PLC.

    The authored D nodes/parameters are retained. Two ordinary logic checks
    make the initial read and Fallback's stored result observable assertions.
    This does not qualify full D, external ROS PLC or manual ACK success.
    """
    from manyforge_composer.backend.scenario_artifacts import (
        build_scenario_document,
        load_scenario_artifact,
        save_scenario_artifact,
    )

    examples = Path(os.environ["MANYFORGE_EXAMPLE_SCENARIO_ROOT"])
    source = examples / "mock_lite6_io_nodes.scenario"
    trial, _ = load_scenario_artifact(str(source), allowed_roots=[str(examples), str(REPOSITORY_ROOT)])
    program = deepcopy(trial["program_draft"])
    (root,) = program["forest"]
    authored = {row["instance_id"]: deepcopy(row) for row in root["children"]}
    assert authored["check_part"]["parameters"].get("mock_simulation") is None
    assert authored["wait_part"]["parameters"]["timeout_s"] == 2.0
    ack_wait = authored["ack_or_timeout"]["children"][0]
    assert ack_wait["instance_id"] == "wait_operator_ack"
    assert ack_wait["parameters"]["timeout_s"] == 5.0
    assert ack_wait["parameters"]["mock_simulation"] == [{
        "signal": {"component_id": "station_io", "signal_name": "operator_ack"},
        "start_value": False,
    }]
    checks = {
        "read_part_initial": ("assert_initial_false", "trial.part_initial", False),
        "ack_or_timeout": ("assert_timeout_recorded", "trial.ack_timed_out", True),
    }
    root["children"] = []
    for child in authored.values():
        if child["instance_id"] in {"plc_start_on", "wait_plc_ready", "plc_start_off"}:
            continue
        root["children"].append(child)
        if child["instance_id"] in checks:
            name, key, value = checks[child["instance_id"]]
            root["children"].append({
                "instance_id": name, "node_id": "logic.check_value", "children": [],
                "parameters": {"key": key, "value": value},
            })
    deployment = deepcopy(trial["deployment_draft"])
    deployment["components"] = [
        row for row in deployment["components"] if row["component_id"] != "plc_io"
    ]
    deployment["policies"]["interrupt_rules"] = []
    target = directory / f"{IO_SCENARIO_ID}.scenario"
    scenario = build_scenario_document(
        scenario_id=IO_SCENARIO_ID,
        name=IO_SCENARIO_ID,
        description="D-derived Mock script, retained input and authored ACK timeout; excludes external PLC.",
        program_draft=program, deployment_draft=deployment,
        manyforge_version=(REPOSITORY_ROOT / "VERSION").read_text(encoding="utf-8").strip(),
        last_known_status="unknown",
    )
    save_scenario_artifact(
        scenario, str(target), allowed_roots=[str(directory), str(examples), str(REPOSITORY_ROOT)],
        overwrite=False, source_project_path=str(source),
    )
    return target


@pytest.mark.skipif(_skip_reason() is not None, reason=str(_skip_reason()))
def test_trial_d_mock_script_retains_value_and_operator_ack_times_out_over_real_wire() -> None:
    """One real process Run; no PLC emulation or manual-input mutation."""
    with _signal_stack(_write_mock_io_scenario) as (stack, project):
        applied = _load(stack, project, scenario_id=IO_SCENARIO_ID)
        transitions: list[dict[str, Any]] = []
        last_statuses: dict[str, str] = {}
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as client:
            began = time.monotonic()
            started = _start_run(
                stack, scenario_id=IO_SCENARIO_ID,
                source_document_digest=applied["source_document_digest"], applied=applied,
            )
            run_id = started["capture"]["program_run_id"]
            _wait_kernel_attention_reconciled(stack)
            _start_motion(client, started, request_id="trial-d-mock.motion-start")
            deadline = time.monotonic() + 30.0
            terminal: dict[str, Any] = {}
            start = _application_start_id(client)
            while time.monotonic() < deadline:
                observed = client.program_run(run_id, application_start_id=start)
                for node, status in observed["node_statuses"].items():
                    if last_statuses.get(node) != status:
                        transitions.append({
                            "node": node, "status": status,
                            "observed_elapsed_seconds": time.monotonic() - began,
                            "observed_monotonic_ns": time.monotonic_ns(),
                        })
                        last_statuses[node] = status
                if observed["state"] in {"succeeded", "failed", "stopped"}:
                    terminal = observed
                    break
                time.sleep(0.01)
            controls = _runtime_controls(client, run_id)
        # Keep observed timing, not a new tight wall-clock timing requirement.
        evidence = {
            "scope": "D-derived Mock-only; no external PLC/manual ACK-success qualification",
            "actual_terminal_run": terminal, "actual_controls": controls,
            "actual_observed_transitions": transitions,
            "authored_wait_part_change_after_ms": 250,
            "authored_operator_ack_timeout_s": 5.0,
            "manual_input_commands_sent": 0,
        }
        evidence_root = os.environ.get("MANYFORGE_PROCESS_TEST_EVIDENCE_ROOT")
        if evidence_root:
            directory = Path(evidence_root)
            directory.mkdir(parents=True, exist_ok=True)
            try:
                (directory / "trial-d-mock-io-result.json").write_text(
                    json.dumps(evidence, indent=2, sort_keys=True) + "\n", encoding="utf-8"
                )
            except Exception as error:
                print(f"Trial D evidence write failed: {error!r}", file=sys.stderr)
        assert terminal.get("state") == "succeeded", evidence
        statuses = terminal["node_statuses"]
        for node in ("read_part_initial", "assert_initial_false", "wait_part", "check_part",
                     "clamp_on", "ack_or_timeout", "record_ack_timeout", "assert_timeout_recorded",
                     "lamp_on", "clamp_off", "trial_d"):
            assert statuses[node] == "success", (node, evidence)
        assert statuses["wait_operator_ack"] == "failure", evidence
        assert not {"plc_start_on", "wait_plc_ready", "plc_start_off"}.intersection(statuses), evidence
        assert terminal["active_operation_count"] == 0, terminal
        assert terminal["operation_failures"] == [], terminal
        scripted = [row for row in controls["runtime_controls"]["audit"]
                    if row["kind"] == "program_node_mock_simulation"]
        assert [row["node_instance_id"] for row in scripted] == [
            "read_part_initial", "wait_part", "wait_operator_ack"
        ], scripted
        assert all(row["applied"] and not row["inactive"] for row in scripted), scripted
        # RPC/poll timing may miss an intermediate Running state. The actual
        # child timeout reason is captured separately by the qualification
        # wrapper; polling is observation, not proof of a node's execution.
        # Preserve actual durable artifacts at the assertion boundary even on success.
        stack.log.flush()
        keep_failure_evidence(stack.root.parent)


@pytest.mark.skipif(_skip_reason() is not None, reason=str(_skip_reason()))
def test_inactive_runtime_apply_rejoins_retained_io_component() -> None:
    """Same-Scenario Load with a changed runtime configuration.

    Load is New, then Apply of the project (DEVELOPMENT_WORKBENCH.md "Load,
    New, Activate, Execute, Run"): every component, the unchanged I/O one
    included, comes up fresh and **prepared**, never enabled (CHANGELOG 0.2.0
    "Load and Apply leave components prepared, never enabled").
    """

    with _signal_stack() as (stack, project):
        before_apply = _load(stack, project)
        with (
            HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless,
            HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as composer,
        ):
            io_before = _component_states(headless)["station_io"]
            assert io_before["lifecycle"] == "enabled", io_before
            selected_before = composer.request("GET", "/api/deployment/workspace")["managerApplied"]
            assert selected_before["scenarioId"] == SCENARIO_ID, selected_before
        _disable_for_reload(stack, "lite6_robot")
        candidate = _write_runtime_configuration_candidate(project.parent, project)
        _load(stack, candidate, activate_components=False)
        with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
            motion_after = _component_states(headless)["lite6_robot"]
            io_after = _component_states(headless)["station_io"]
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as composer:
            selected_after = composer.request("GET", "/api/deployment/workspace")["managerApplied"]
        assert before_apply["scenario_id"] == SCENARIO_ID, before_apply
        assert selected_after["scenarioId"] == SCENARIO_ID, selected_after
        assert selected_after["deploymentRevision"] != selected_before["deploymentRevision"]
        assert motion_after["lifecycle"] == "prepared", motion_after
        assert io_after["lifecycle"] == "prepared", io_after


RETRY_SCENARIO = "mock_lite6_motion_retry"
RETRY_SCENARIO_ID = "mock_lite6_motion_retry_process"


def _write_retry_scenario(directory: Path) -> Path:
    """The shipped motion-retry example: an arm-only Program whose moves use
    the Current TCP on a Lite6 carrying its gripper. Only the ROS ``plc_io``
    peer and the global rule, which the Program does not use, are left out."""

    from manyforge_composer.backend.scenario_artifacts import (
        build_scenario_document,
        load_scenario_artifact,
        save_scenario_artifact,
    )

    examples = Path(os.environ["MANYFORGE_EXAMPLE_SCENARIO_ROOT"])
    source = examples / f"{RETRY_SCENARIO}.scenario"
    trial, _ = load_scenario_artifact(str(source), allowed_roots=[str(examples), str(REPOSITORY_ROOT)])
    deployment = deepcopy(trial["deployment_draft"])
    deployment["components"] = [
        row for row in deployment["components"] if row["component_id"] != "plc_io"
    ]
    deployment["policies"]["interrupt_rules"] = []
    target = directory / f"{RETRY_SCENARIO_ID}.scenario"
    scenario = build_scenario_document(
        scenario_id=RETRY_SCENARIO_ID,
        name=RETRY_SCENARIO_ID,
        description="mock_lite6_motion_retry without the unused ROS plc_io peer and rule.",
        program_draft=deepcopy(trial["program_draft"]),
        deployment_draft=deployment,
        manyforge_version=(REPOSITORY_ROOT / "VERSION").read_text(encoding="utf-8").strip(),
        last_known_status="unknown",
    )
    save_scenario_artifact(
        scenario, str(target), allowed_roots=[str(directory), str(examples), str(REPOSITORY_ROOT)], overwrite=False,
        source_project_path=str(source),
    )
    return target


@pytest.mark.skipif(_skip_reason() is not None, reason=str(_skip_reason()))
def test_arm_only_program_moves_at_the_mounted_gripper_current_tcp() -> None:
    """0.2.1 regression: a Program that never references the mounted gripper
    failed its first Current move with runtime_motion_endpoint_unresolved."""

    with _signal_stack(_write_retry_scenario) as (stack, project):
        applied = _load(stack, project, scenario_id=RETRY_SCENARIO_ID)
        with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
            binding = headless.program_applied()["program_binding"]
        # The Program never names the gripper: only the robot's TCP list does.
        assert {row["target"]["component_id"] for row in binding["target_bindings"]} == {
            "lite6_robot"
        }, binding
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as client:
            started = _start_run(
                stack,
                scenario_id=RETRY_SCENARIO_ID,
                source_document_digest=applied["source_document_digest"],
                applied=applied,
            )
            program_run_id = started["capture"]["program_run_id"]
            _wait_kernel_attention_reconciled(stack)
            _start_motion(client, started, request_id="retry.motion-start")
            terminal_run = _wait_run_state(
                client, program_run_id, {"succeeded", "failed", "stopped"}, timeout_seconds=90.0
            )
        assert terminal_run["state"] == "succeeded", terminal_run
        operations = _node_operations(stack, program_run_id)
        assert operations.get("start_rest") and operations.get("end_rest"), operations


def _status_scenario_writer(source_scenario: str, scenario_id: str, gripper: str, command: str):
    """The source example's Deployment with a Program that opens its gripper
    and then checks and waits for the command state `reached`."""

    def write(directory: Path) -> Path:
        from manyforge_composer.backend.scenario_artifacts import (
            build_scenario_document,
            load_scenario_artifact,
            save_scenario_artifact,
        )

        examples = Path(os.environ["MANYFORGE_EXAMPLE_SCENARIO_ROOT"])
        source = examples / f"{source_scenario}.scenario"
        trial, _ = load_scenario_artifact(str(source), allowed_roots=[str(examples), str(REPOSITORY_ROOT)])
        program = deepcopy(trial["program_draft"])
        (root,) = program["forest"]
        (opened,) = [row for row in root["children"] if row["instance_id"] == command]
        target = {"component_id": gripper, "command_target_id": "gripper"}
        root["children"] = [
            opened,
            {"children": [], "instance_id": "check_reached", "node_id": "gripper.check_status",
             "parameters": {"target": target, "expected_state": "reached"}},
            {"children": [], "instance_id": "wait_reached", "node_id": "gripper.wait_for_status",
             "parameters": {"target": target, "expected_state": "reached", "timeout_s": 5.0}},
        ]
        target_path = directory / f"{scenario_id}.scenario"
        scenario = build_scenario_document(
            scenario_id=scenario_id,
            name=scenario_id,
            description=f"{source_scenario}: open the gripper, then check its command state.",
            program_draft=program,
            deployment_draft=deepcopy(trial["deployment_draft"]),
            manyforge_version=(REPOSITORY_ROOT / "VERSION").read_text(encoding="utf-8").strip(),
            last_known_status="unknown",
        )
        save_scenario_artifact(
            scenario, str(target_path), allowed_roots=[str(directory), str(examples), str(REPOSITORY_ROOT)],
            overwrite=False, source_project_path=str(source),
        )
        return target_path

    return write


@pytest.mark.skipif(_skip_reason() is not None, reason=str(_skip_reason()))
@pytest.mark.parametrize("source_scenario,gripper,command", [
    # Pneumatic, valve-only (Mock Lite gripper): reached = delivered + dwell.
    ("mock_lite6_pick_and_place", "lite_gripper", "open_gripper_start"),
    # Position gripper with controller feedback.
    ("mock_ur10e_pick_and_place", "robotiq_2f_140", "command_gripper"),
])
def test_gripper_status_reports_the_command_state_of_a_standalone_gripper(
    source_scenario: str, gripper: str, command: str,
) -> None:
    """The gripper runs as its own component; its status owner resolves
    through its feedback binding and reports the command state."""

    scenario_id = f"{source_scenario}_status_process"
    writer = _status_scenario_writer(source_scenario, scenario_id, gripper, command)
    with _signal_stack(writer) as (stack, project):
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as client:
            loaded = _apply_command(
                client, "/api/scenario/load", {"path": str(project)}, timeout_seconds=30.0
            )
            assert loaded["end"]["outcome"] == "succeeded", loaded
            component_ids = _activate_loaded_components(stack)
            assert gripper in component_ids, component_ids
            stack.wait_authoring_admission(expected_allowed=True)
            applied = client.program_applied()
            assert applied["scenario_id"] == scenario_id, applied
            started = _start_run(
                stack,
                scenario_id=scenario_id,
                source_document_digest=applied["source_document_digest"],
                applied=applied,
            )
            program_run_id = started["capture"]["program_run_id"]
            _wait_kernel_attention_reconciled(stack)
            _start_motion(client, started, request_id=f"{scenario_id}.motion-start")
            terminal_run = _wait_run_state(
                client, program_run_id, {"succeeded", "failed", "stopped"}, timeout_seconds=90.0
            )
        assert terminal_run["state"] == "succeeded", terminal_run
        statuses = terminal_run["node_statuses"]
        for node in (command, "check_reached", "wait_reached"):
            assert statuses[node] == "success", (node, terminal_run)


def _generated_tool_scenario_writer(scenario_id: str):
    """The Mock Lite 6 pneumatic cell with its gripper replaced by a Tool made
    from its parameters (inline; two jaw pairs, `outer` and `inner`), each
    pair wired to its own valve of the Mock I/O device, and a Program that
    commands each pair."""

    def write(directory: Path) -> Path:
        import yaml  # noqa: PLC0415

        from manyforge_composer.backend.scenario_artifacts import (
            build_scenario_document,
            load_scenario_artifact,
            save_scenario_artifact,
        )

        examples = Path(os.environ["MANYFORGE_EXAMPLE_SCENARIO_ROOT"])
        source = examples / "mock_lite6_pneumatic_pick_and_place.scenario"
        trial, _ = load_scenario_artifact(str(source), allowed_roots=[str(examples), str(REPOSITORY_ROOT)])
        deployment = deepcopy(trial["deployment_draft"])
        (io,) = [row for row in deployment["components"] if row["component_id"] == "gripper_io"]
        signals = io["configuration"]["runtime_configuration"]["io_signals"]
        (valve,) = [row for row in signals if row["signal_name"] == "valve"]
        signals.append({**deepcopy(valve), "signal_name": "inner_valve",
                        "resource_role_id": "inner_valve", "source_id": "gripper_io.inner_valve",
                        "provider": {**valve["provider"], "channel": "inner_valve"}})
        (tool,) = [row for row in deployment["components"]
                   if row["component_id"] == "lite_gripper"]

        def wiring(pair: str, output: str) -> dict[str, Any]:
            return {
                "command_target_id": pair,
                "controllable_component_id": "lite_gripper",
                "pneumatic_io": {"inputs": {}, "outputs": [{
                    "close_value": True, "open_value": False,
                    "signal": {"controllable_component_id": "gripper_io", "signal_name": output}}]},
            }

        parameters = yaml.safe_load(
            (REPOSITORY_ROOT / "manyforge_example_models/models/tool/dual_jaw_gripper.tool.yaml")
            .read_text(encoding="utf-8"))
        for chain in parameters["chains"]:
            for element in chain["elements"]:
                if "jaw_pair" in element:
                    element["jaw_pair"]["command_duration_s"] = 0.2
        tool.clear()
        tool.update({
            "component_id": "lite_gripper",
            "component_profile_id": "manyforge.tool",
            "frame_prefix": "",
            "model_source": {"parameters": parameters},
            "target_settings": {},
            "configuration": {
                "runtime_kind": "ros2_control",
                "runtime_configuration": {
                    "component_streams": [],
                    "gripper_target_configurations": [
                        wiring("inner", "inner_valve"), wiring("outer", "valve")],
                },
            },
        })
        # The replaced gripper's exclusions name its own links.
        for attachment in deployment["attachments"]:
            attachment.pop("collision_exclusions", None)

        def command(instance_id: str, pair: str, preset: str) -> dict[str, Any]:
            return {
                "children": [], "instance_id": instance_id, "node_id": "gripper.command_position",
                "parameters": {
                    "command_duration_s": 0.2,
                    "position": {"kind": "named_preset", "name": preset},
                    "target": {"component_id": "lite_gripper", "command_target_id": pair}}}

        program = deepcopy(trial["program_draft"])
        (root,) = program["forest"]
        root["children"] = [
            command("open_outer", "outer", "open"),
            command("close_inner", "inner", "closed"),
            command("close_outer", "outer", "closed"),
            command("open_inner", "inner", "open"),
        ]
        target_path = directory / f"{scenario_id}.scenario"
        scenario = build_scenario_document(
            scenario_id=scenario_id,
            name=scenario_id,
            description="A generated tool with two jaw pairs: command each pair.",
            program_draft=program,
            deployment_draft=deployment,
            manyforge_version=(REPOSITORY_ROOT / "VERSION").read_text(encoding="utf-8").strip(),
            last_known_status="unknown",
        )
        save_scenario_artifact(
            scenario, str(target_path), allowed_roots=[str(directory), str(examples), str(REPOSITORY_ROOT)],
            overwrite=False, source_project_path=str(source),
        )
        return target_path

    return write


@pytest.mark.skipif(_skip_reason() is not None, reason=str(_skip_reason()))
def test_each_jaw_pair_of_a_generated_tool_is_its_own_gripper_target() -> None:
    """OD-352 slice 2, OD-467 (b): one tool component with two gripper targets.
    The host runs one transport and gripper backend for the tool, each target
    a channel of its own, and a Program commands each pair by component and
    target."""

    scenario_id = "generated_tool_two_jaw_pairs_process"
    with _signal_stack(_generated_tool_scenario_writer(scenario_id)) as (stack, project):
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as client:
            loaded = _apply_command(
                client, "/api/scenario/load", {"path": str(project)}, timeout_seconds=30.0
            )
            assert loaded["end"]["outcome"] == "succeeded", loaded
            component_ids = _activate_loaded_components(stack)
            assert "lite_gripper" in component_ids, component_ids
            stack.wait_authoring_admission(expected_allowed=True)
            applied = client.program_applied()
            assert applied["scenario_id"] == scenario_id, applied
            started = _start_run(
                stack,
                scenario_id=scenario_id,
                source_document_digest=applied["source_document_digest"],
                applied=applied,
            )
            program_run_id = started["capture"]["program_run_id"]
            _wait_kernel_attention_reconciled(stack)
            _start_motion(client, started, request_id=f"{scenario_id}.motion-start")
            terminal_run = _wait_run_state(
                client, program_run_id, {"succeeded", "failed", "stopped"}, timeout_seconds=90.0
            )
        assert terminal_run["state"] == "succeeded", terminal_run
        statuses = terminal_run["node_statuses"]
        for node in ("open_outer", "close_inner", "close_outer", "open_inner"):
            assert statuses[node] == "success", (node, terminal_run)

        # OD-357: an Apply that leaves the Tool unchanged keeps it running.
        with (
            HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless,
            HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as composer,
        ):
            _reset_cycle(composer, program_run_id)
            before = _component_states(headless)["lite_gripper"]
            workspace = composer.request("GET", "/api/deployment/workspace")
            draft = workspace["draft"]
            attachments = draft["document"]["attachments"]
            index = next(i for i, row in enumerate(attachments)
                         if row["child"]["component_id"] == "lite_gripper")
            with _composer_snapshot_stream(stack, client_id="generated-tool-keep") as snapshots:
                program = composer.request("GET", "/api/program/draft")
                snapshot = _matching_composer_snapshot(snapshots, program)
                fence = _composer_fence(snapshot, application_start_id=stack.application_start_id,
                                        request_id="generated-tool-keep.edit")
                fence.update({"draftId": draft["id"], "expectedDraftRevision": draft["revision"]})
                composer.request("POST", "/api/deployment/draft/mutations", body={
                    **fence, "path": ["attachments", index, "collision_exclusions"],
                    "value": [{"child_link": "tool_body", "parent_link": "link6"}]})
            preview = composer.request("POST", "/api/deployment/preview", body={})
            dispositions = {row["component_id"]: row["disposition"] for row in preview["components"]}
            assert dispositions["lite_gripper"] == "retain", preview
            applied_result = _apply_command(composer, "/api/deployment/apply",
                                            {"scope": preview["scope"]}, timeout_seconds=30.0)
            assert applied_result["end"]["outcome"] == "succeeded", applied_result
            after = _component_states(headless)["lite_gripper"]
            assert after["lifecycle"] == before["lifecycle"], (before, after)
            assert after.get("last_action") == before.get("last_action"), (before, after)

