"""Process tests fail instead of skipping in their lane (OD-470 (aj)).

A process test skips when its setup (built binaries, fixtures, the sourced ROS
overlay) is missing. Outside a lane that is the honest answer; inside the
lane that runs it, a missing setup is a broken lane and must not pass
silently. test-all.sh sets MANYFORGE_PROCESS_TEST_LANE in the lanes that run
these tests (`headless`, `ros-e2e`, `e2e`); there every skip becomes a
failure with its reason (the C++ twin: test_manager_daemon_process.cpp
EmptyRosApplyConfiguresInactiveMockThenExplicitActivation).
"""

from __future__ import annotations

import os

import pytest

LANE_VARIABLE = "MANYFORGE_PROCESS_TEST_LANE"


@pytest.hookimpl(hookwrapper=True)
def pytest_runtest_makereport(item: pytest.Item, call: pytest.CallInfo[None]):
    outcome = yield
    report = outcome.get_result()
    if report.skipped and os.environ.get(LANE_VARIABLE) and not hasattr(report, "wasxfail"):
        reason = report.longrepr[2] if isinstance(report.longrepr, tuple) else str(report.longrepr)
        report.outcome = "failed"
        report.longrepr = f"{LANE_VARIABLE} is set: this lane must run the test, which skipped: {reason}"
