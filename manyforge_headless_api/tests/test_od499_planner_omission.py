"""A move's planner override leaves absent members out, never null (OD-499 (55), C20).

shared.fbs MotionPayload.planner and PlannerOverride's members are
`omittable`: the strict schema reader refuses null there (the host's decoder
answers ViewError, HANDBACK-050-s5b §5). The request JSON Headless forwards
(``model_dump(mode="json")``, execution.py submit/preview) is checked here
against the generated JSON-view model of MotionPayload (OD-470 (bb)).
"""

from __future__ import annotations

import importlib
import os
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any

import pytest
from pydantic import TypeAdapter, ValidationError

from manyforge_headless_api.models import MotionParticipantRequest

_ROOT = Path(__file__).resolve().parents[2]
# OD-470 (bb): generated at build time, never checked in; the build's copy
# when named, else one generated here.
_BUILT = os.environ.get("MANYFORGE_LINK_SCHEMA_PYTHON_DIR")
if _BUILT is None:
    _BUILT = tempfile.mkdtemp(prefix="planner-bindings-")
    subprocess.run(
        [
            sys.executable,
            str(_ROOT / "manyforge_link_schema" / "tools" / "generate_link_bindings.py"),
            "--python-out",
            _BUILT,
        ],
        check=True,
    )
sys.path.insert(0, _BUILT)
_SHARED = importlib.import_module("manyforge_link_schema.shared")


def _motion(**members: Any) -> dict[str, Any]:
    return {
        "kind": "motion",
        "move_id": "move-1",
        "base_frame": {"component_id": "robot", "frame_id": "base"},
        "tcp_endpoint": {
            "kind": "entry",
            "target": {"component_id": "robot", "command_target_id": "arm"},
            "frame": {"component_id": "tool", "frame_id": "tcp"},
        },
        "tolerances": {
            "joint_position_tol_rad": 0.01,
            "translation_tol_m": 0.001,
            "rotation_tol_rad": 0.01,
        },
        "speed_profile": {
            "velocity_scale": 0.5,
            "acceleration_scale": 0.5,
            "max_tcp_linear_speed_mps": None,
        },
        "timeouts": {"planning_timeout_s": 1.0, "execution_timeout_s": 2.0},
        "cache_mode": "default",
        "target_mode": "absolute",
        "target_reference": None,
        "offset_reference": None,
        "motion": {"kind": "joint_goal", "joint_names": ["joint1"], "positions_rad": [0.1]},
        "collision_rules": [],
        "per_joint_dynamics_limits": {},
        "motion_interrupt_scopes": [],
        "runtime_object_bindings": [],
        **members,
    }


def _wire(request: dict[str, Any]) -> dict[str, Any]:
    """The payload as Headless forwards it, read by the schema's view."""

    dumped = MotionParticipantRequest.model_validate(request).model_dump(mode="json")
    payload = {key: value for key, value in dumped.items() if key != "kind"}
    TypeAdapter(_SHARED.MotionPayload).validate_python(payload)
    return dumped


@pytest.mark.parametrize("given", [{}, {"planner": None}])
def test_absent_planner_is_left_out(given: dict[str, Any]) -> None:
    assert "planner" not in _wire(_motion(**given))


@pytest.mark.parametrize(
    "planner",
    [
        {},
        {"search": "rrt"},
        {"search": "rrt", "n": None, "max_nodes": None},
        {"optimize": "best_of_n", "n": 4},
        {
            "search": "rrt_connect",
            "optimize": "rrt_star",
            "n": 2,
            "collision_check_step_rad": 0.05,
            "max_nodes": 1000,
        },
    ],
)
def test_planner_override_carries_only_the_given_members(planner: dict[str, Any]) -> None:
    given = {key: value for key, value in planner.items() if value is not None}
    assert _wire(_motion(planner=planner))["planner"] == given


def test_the_schema_view_reads_a_null_planner_as_absent() -> None:
    # The planner and its members are the lenient `absent_or_null` (C20,
    # OD-492 A1/A3): a 0.4.2 sender wrote them null; the view reads that as
    # absent, and the writers (models.py) leave them out.
    adapter = TypeAdapter(_SHARED.MotionPayload)
    for planner, expected in (({"search": None}, {}), (None, None)):
        payload = {key: value for key, value in _motion(planner=planner).items() if key != "kind"}
        dumped = adapter.dump_python(adapter.validate_python(payload), mode="json")
        assert dumped.get("planner") == expected
        assert "planner" in dumped or planner is None
