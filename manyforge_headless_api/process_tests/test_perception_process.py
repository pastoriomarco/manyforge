"""Perception in a cell with and without a robot controller, end to end.

The Mock perception provider (`manyforge_perception_provider`) is a ROS
process the execution host's component process launcher starts from the
component adapter prefix. Only the ROS integration graph builds it, so this
file belongs to the ROS mock-cell lane (MOCK_CELL_ROS_PROCESS_TESTS in
scripts/test-all.sh, which builds and indexes the provider), not to the
headless lane.
"""

from __future__ import annotations

import json
import time
from pathlib import Path

import pytest

from manyforge_headless_api.client import HeadlessHttpClient
from manyforge_headless_api.process_tests.test_process_stack import (
    _PERCEPTION_SKIP,
    _apply_command,
    _program_surface_stack,
    _request_key,
    _runner_command_end,
    _stage_perception_scenario,
    _started_run,
)


def _run_failure_summary(terminal: dict) -> str:
    """The ended run's failure in full: state, the nodes that did not
    succeed, and the typed error, origin, run end and operation failures
    (P2RunStatus), so a failed run names its node and error code."""

    statuses = terminal.get("node_statuses") or {}
    summary = {
        "state": terminal.get("state"),
        "unsuccessful_nodes": {node: status for node, status in statuses.items()
                               if status != "success"},
        **{key: terminal.get(key) for key in (
            "error", "reason_code", "origin", "run_end", "operation_failures", "tree_status")},
    }
    return json.dumps(summary, indent=1, sort_keys=True, default=str)


@_PERCEPTION_SKIP
@pytest.mark.parametrize("with_arm", [False, True], ids=["robot-less", "with-arm"])
def test_perception_runs_in_a_cell_with_and_without_a_robot_controller(
    tmp_path: Path, with_arm: bool
) -> None:
    """OD-625 follow-up: a perception component needs no robot controller,
    only its camera. The Mock perception component (nested workpiece model,
    three bin parts) bound to the Mock root camera `bin_camera`, alone in a
    cell with no control domain and beside a Mock Lite 6, Loads and runs
    Observe parts and Select next part to the end: the run start does not look
    for a controller profile of the perception component. The camera needs a
    valid cell-to-optical transform even without a robot."""

    from manyforge_headless_api.process_tests.test_managed_execution_path import (
        _component_states,
        _prepare_and_enable_all,
    )

    scenario_id = "perception_with_arm" if with_arm else "perception_robot_less"
    path = _stage_perception_scenario(tmp_path, scenario_id, with_arm=with_arm)
    expected_components = (
        {"bin_camera", "bin_perception", "lite6", "lite6_robot", "lite_gripper"}
        if with_arm else {"bin_camera", "bin_perception"})

    with _program_surface_stack(composer_fs_roots=(tmp_path,)) as stack:
        stack.wait_authoring_admission(expected_allowed=True)
        stack.start_composer()
        stack.wait_composer()
        with (
            HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as composer,
            HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless,
        ):
            loaded = _apply_command(
                composer, "/api/scenario/load", {"path": str(path)}, timeout_seconds=30.0,
            )
            assert loaded["end"]["outcome"] == "succeeded", loaded
            graph = headless.manager_graph()["cell_graph"]
            assert {row["controllable_component_id"]
                    for row in graph["controllable_components"]} == expected_components, graph
            assert bool(graph["control_domains"]) is with_arm, graph
            # Perception has no controller profile, with or without an arm.
            profiled = {
                profile["controllable_component_id"]
                for unit in graph["runtime_units"]
                for profile in (unit.get("configuration") or {}).get("controller_profiles", [])
            }
            assert "bin_perception" not in profiled and bool(profiled) is with_arm, profiled
            _prepare_and_enable_all(stack.execution_run_root)
            states = {row["component_id"]: row["lifecycle"]
                      for row in _component_states(stack.execution_run_root)}
            assert states["bin_perception"] == "enabled", states
            applied = composer.program_applied()
            stack.wait_authoring_admission(expected_allowed=True)
            draft = composer.request("GET", "/api/program/draft")["program"]
            reply = headless.program_run_start({
                "request_key": _request_key(), "source_label": "perception_lane_free_test",
                "scenario_id": scenario_id,
                "source_document_digest": applied["source_document_digest"],
                "expected_applied_record_digest": applied["source"]["record_digest"],
                "draft_program_revision": draft["program_revision"],
            })
            started = _started_run(*_runner_command_end(headless, reply, timeout_seconds=10.0))
            run_id = started["capture"]["program_run_id"]
            deadline = time.monotonic() + 60.0
            while True:
                terminal = headless.program_run(run_id, application_start_id=stack.application_start_id)
                if terminal["state"] in {"succeeded", "failed", "stopped"}:
                    break
                assert time.monotonic() < deadline, terminal
                time.sleep(0.05)
            assert terminal["state"] == "succeeded", _run_failure_summary(terminal)


@_PERCEPTION_SKIP
def test_camera_only_cell_with_a_scene_object_loads(tmp_path: Path) -> None:
    """OD-650 (4c): a cell of one Mock root camera (a collision box, no
    command target, no robot, so no model frame) and the perception component
    Loads with a non-empty scene. The collision world is not queried without
    motion, and a frame-less world-fixed body stays refused there (no identity
    default)."""

    path = _stage_perception_scenario(
        tmp_path, "perception_camera_only_scene", with_arm=False, scene_box=True)
    with _program_surface_stack(composer_fs_roots=(tmp_path,)) as stack:
        stack.wait_authoring_admission(expected_allowed=True)
        stack.start_composer()
        stack.wait_composer()
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as composer:
            loaded = _apply_command(
                composer, "/api/scenario/load", {"path": str(path)}, timeout_seconds=30.0,
            )
            assert loaded["end"]["outcome"] == "succeeded", loaded
