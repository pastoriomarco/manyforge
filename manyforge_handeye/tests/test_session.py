# SPDX-License-Identifier: Apache-2.0
"""Capture decisions, bounds and the plan of one session (no ROS)."""

from __future__ import annotations

import math

import numpy as np

from manyforge_handeye.board import BoardPose, Detection
from manyforge_handeye.geometry import R_from_rotvec, inv_T, make_T, project
from manyforge_handeye.history import outcome_body
from manyforge_handeye.models import SessionRequest
from manyforge_handeye.planning import board_T_camera, flange_from_view, moving_side
from manyforge_handeye.session import Refusal, Session, StaticFrames, View

import synth

SETUP = "eye_in_hand"
K, D, DISTANCE = synth.CAMERAS[SETUP]
X, Z = synth.truth(SETUP)
FRONT = flange_from_view(SETUP, X, Z, board_T_camera(synth.BOARD, 0, 0, 0, DISTANCE))


def new_session(max_samples: int = 40, setup: str = SETUP) -> Session:
    return Session("s1", SessionRequest.model_validate({
        "setup": setup,
        "board": {"squares_x": 7, "squares_y": 5, "square_length_m": 0.03, "marker_length_m": 0.022},
        "camera": {"optical_frame": "camera_color_optical_frame", "mount_frame": "camera_mount",
                   "mount_parent_frame": "link_eef"},
        "robot": {"component_id": "lite6_robot", "command_target_id": "arm",
                  "base_frame": "link_base", "flange_frame": "link_eef"},
        "max_samples": max_samples,
    }))


def view_at(base_T_flange: np.ndarray, t_s: float, reason: str | None = None) -> View:
    B = inv_T(moving_side(base_T_flange, SETUP) @ X) @ Z
    uv = project(synth.BOARD.corners, B, K, D)
    det = Detection(np.arange(len(uv)), uv)
    return View(int(t_s * 1e9), base_T_flange, det, BoardPose(B, 0.1, False), reason)


def turned(deg: float) -> np.ndarray:
    """FRONT turned about the camera's viewing axis (a new, valid view)."""
    return FRONT @ X @ make_T(R_from_rotvec([0, 0, math.radians(deg)]), [0, 0, 0]) @ inv_T(X)


def ready_session(**kw) -> Session:
    s = new_session(**kw)
    s.set_camera(K, D, synth.SIZE)
    s.set_frames(StaticFrames(X, np.eye(4), np.eye(4)))
    return s


def test_one_sample_per_still_interval_after_settling():
    s = ready_session()
    assert s.consider(view_at(FRONT, 0.0)) is None
    assert s.status()["live"]["reason"] == "settling"
    assert s.consider(view_at(FRONT, 0.6)) is None
    assert s.consider(view_at(FRONT, 1.0)) == 1
    assert s.consider(view_at(FRONT, 1.4)) is None
    assert s.status()["live"]["reason"] == "captured"
    # A move restarts the still time; the new pose becomes sample 2.
    assert s.consider(view_at(turned(20), 2.0)) is None
    assert s.consider(view_at(turned(20), 3.0)) == 2
    # Back at the first pose: nothing new.
    s.consider(view_at(FRONT, 4.0))
    assert s.consider(view_at(FRONT, 5.0)) is None
    assert s.status()["live"]["reason"] == "redundant"


def test_view_refusals_and_missing_robot_pose_are_reported_not_captured():
    s = ready_session()
    for t in (0.0, 1.0, 2.0):
        assert s.consider(view_at(FRONT, t, reason="too_few_corners")) is None
    assert s.status()["live"]["reason"] == "too_few_corners"
    v = view_at(FRONT, 3.0, reason="robot_pose_unavailable")
    v.base_T_flange = None
    assert s.consider(v) is None
    assert s.status()["samples"] == []


def test_capacity_is_fixed_at_creation():
    s = ready_session(max_samples=8)
    t = 0.0
    for k in range(9):
        T = turned(10.0 * k)
        s.consider(view_at(T, t))
        s.consider(view_at(T, t + 1.0))
        t += 2.0
    status = s.status()
    assert len(status["samples"]) == 8
    assert status["live"]["reason"] == "sample_capacity_reached"


def test_with_a_linked_run_a_sample_needs_the_runs_dwell_node():
    s = ready_session()
    s.consider(view_at(FRONT, 0.0))
    assert s.consider(view_at(FRONT, 1.0)) == 1              # the seed, jogged
    rows = s.plan()
    assert [r["role"] for r in rows].count("validation") == 6
    s.program([r["index"] for r in rows])
    s.link_run(7)
    target = next(p for p in s._planned if p.role == "validation")
    dwell = f"handeye_still_{target.index:02d}"
    # Still at the pose, but the run is not in its dwell yet: no sample.
    s.consider(view_at(target.base_T_flange, 2.0))
    assert s.consider(view_at(target.base_T_flange, 3.0)) is None
    assert s.status()["live"]["reason"] == "waiting_for_dwell"
    s.observe_run({dwell: "running"}, None)
    assert s.consider(view_at(target.base_T_flange, 3.5)) == 2
    sample = s.status()["samples"][1]
    assert sample["role"] == "validation" and sample["planned_index"] == target.index
    assert s.status()["samples"][0]["role"] == "calibration"   # the seed is not a planned pose
    # The run's end ends the capture.
    s.observe_run({dwell: "success"}, "stopped")
    other = next(p for p in s._planned if p.index != target.index and p.index != 0)
    s.consider(view_at(other.base_T_flange, 4.0))
    assert s.consider(view_at(other.base_T_flange, 5.0)) is None
    assert s.status()["live"]["reason"] == "run_ended"
    assert s.status()["run"]["end_reason"] == "stopped"


def test_run_link_rules():
    s = ready_session()
    assert _refused(lambda: s.link_run(1)) == "program_not_built"
    s.consider(view_at(FRONT, 0.0))
    s.consider(view_at(FRONT, 1.0))
    rows = s.plan()
    s.program([rows[1]["index"]])
    s.link_run(1)
    assert _refused(lambda: s.link_run(2)) == "run_already_linked"
    assert _refused(s.plan) == "run_already_linked"
    s.observe_run({}, "failed")
    s.link_run(2)                                             # a new run after the end
    assert s.status()["run"]["program_run_id"] == 2
    # The stream of run 2 closes before its end: no samples, and the run may be linked again.
    s.run_observation_lost(1)                                 # an older run's stream: ignored
    assert s.status()["run"]["observation_lost"] is False
    prior_generation = s.run_generation()
    s.run_observation_lost(2)
    assert s.status()["run"]["observation_lost"] is True
    s.consider(view_at(FRONT, 2.0))
    s.consider(view_at(FRONT, 3.0))
    assert s.status()["live"]["reason"] == "run_observation_lost"
    s.link_run(2)
    s.observe_run({}, "stopped", generation=prior_generation)
    s.run_observation_lost(2, generation=prior_generation)
    assert s.status()["run"]["end_reason"] is None
    assert s.status()["run"]["observation_lost"] is False


def _refused(call) -> str | None:
    try:
        call()
    except Refusal as refusal:
        return refusal.code
    return None


def test_program_keeps_only_the_previewed_poses():
    s = ready_session()
    s.consider(view_at(FRONT, 0.0))
    s.consider(view_at(FRONT, 1.0))
    rows = s.plan()
    kept = [r["index"] for r in rows][::2]
    subtree = s.program(kept)
    moves = [c for c in subtree["children"] if c["node_id"] == "motion.move_to_pose"]
    assert [m["instance_id"] for m in moves] == [f"handeye_pose_{i:02d}" for i in kept]
    assert s.status()["kept_indices"] == kept


def test_every_solve_end_is_recorded_once_with_its_cause(monkeypatch):
    ends = []
    s = ready_session()
    s._record_solve = lambda *end: ends.append(end)
    s._spawn = lambda run: run()
    s.start_solve("daniilidis")  # no samples: refused by the solver
    [(session_id, method, code, text)] = ends
    assert (session_id, method, text) == ("s1", "daniilidis", None)
    assert code == s._solve["code"]

    def broken(*_args):
        raise RuntimeError("singular matrix")

    monkeypatch.setattr("manyforge_handeye.session.solve", broken)
    s.start_solve("daniilidis")
    assert ends[1] == ("s1", "daniilidis", "method_failed", "RuntimeError")
    body = outcome_body(*ends[1])
    assert (body["command"], body["outcome"]) == ("handeye_solve", "failed")
    assert body["error"]["external_text"] == {"text": "RuntimeError", "cut": False}
    assert outcome_body("s1", "daniilidis", None, None)["error"] is None
