"""Every shipped example Scenario end to end in the Mock lane (OD-470 (ab)).

Per Scenario, on the real processes (example_runs.py): Load; Execute and Run
to the run's end, compared with its golden (run end, each node's final status
and last attempt, the History record kinds); Reset; Execute and Run again,
the operator's Stop of every group once a motion is under way, Resume, to the
run's end, whose end and node results equal the undisturbed run's (E1: timing
never changes meaning); Reset.

A subset per push (MANYFORGE_TEST_SCOPE=push, example_runs.PUSH_SUBSET), every
Mock-lane example nightly (MANYFORGE_TEST_SCOPE=nightly). A Scenario whose
Program queries a model runs with the recorded model server and viewer at
its external edges (example_runs.external_edges, OD-470 (ba)).
"""

from __future__ import annotations

import pytest

from manyforge_headless_api.client import HeadlessHttpClient
from manyforge_headless_api.process_tests import example_runs as runs
from manyforge_headless_api.process_tests.test_dual_robot_grouped_execution import (
    _dual_robot_stack,
    _load_scenario,
)

# The run's end as both runs must give it (the Stop moves only timing).
STABLE = ("state", "end", "run_finished_records", "node_statuses")


def test_every_shipped_example_runs_here_or_in_the_isaac_check_or_hardware_acceptance() -> None:
    """Every shipped Scenario runs here (mock_*), or is a sim_* Scenario the
    release Isaac live check covers, or a real_* Scenario hardware acceptance
    covers (OD-470 (ba)); a Scenario of any other name fails."""

    for name in runs.shipped_examples():
        assert name in runs.mock_examples() or any(
            name.startswith(prefix) for prefix in runs.COVERED_ELSEWHERE), name
    assert set(runs.PUSH_SUBSET) <= set(runs.mock_examples())


@pytest.mark.parametrize("scenario_id", runs.scenarios_in_scope())
def test_example_scenario_loads_executes_stops_resumes_and_resets(scenario_id: str) -> None:
    with _dual_robot_stack() as stack, runs.external_edges(stack, scenario_id):
        applied, _ = _load_scenario(stack, scenario_id)
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=20.0) as client:
            # Undisturbed.
            first = runs.execute(stack, applied)
            runs.drive_to_end(client, scenario_id, first)
            undisturbed = runs.observe_run(stack, first)
            runs.check_golden(f"{scenario_id}.run", undisturbed)
            runs.reset(client, first)

            # Stopped mid-motion and resumed.
            second = runs.execute(stack, applied)
            if runs.wait_first_motion(stack, second):
                runs.stop_all(client, second)
                if runs.wait_held_or_ended(client, second) == "held":
                    runs.resume_all(client, second)
            runs.drive_to_end(client, scenario_id, second)
            resumed = runs.observe_run(stack, second)
            assert {key: resumed[key] for key in STABLE} == {key: undisturbed[key] for key in STABLE}, (
                f"{scenario_id}: Stop and Resume changed the run's result\n"
                f"undisturbed {undisturbed!r}\nresumed {resumed!r}")
            runs.reset(client, second)
