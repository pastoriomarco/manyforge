# SPDX-License-Identifier: Apache-2.0
"""The HTTP API: typed refusals and the end-to-end flow on synthetic views."""

from __future__ import annotations

import numpy as np
from fastapi.testclient import TestClient

from manyforge_handeye.models import CalibrationRecord
from manyforge_handeye.service import create_app
from manyforge_handeye.session import Registry, StaticFrames

import synth
from test_session import FRONT, X, view_at

REQUEST = {
    "setup": "eye_in_hand",
    "board": {"squares_x": 7, "squares_y": 5, "square_length_m": 0.03, "marker_length_m": 0.022},
    "camera": {"optical_frame": "camera_color_optical_frame", "mount_frame": "camera_mount",
               "mount_parent_frame": "link_eef"},
    "robot": {"component_id": "lite6_robot", "command_target_id": "arm",
              "base_frame": "link_base", "flange_frame": "link_eef"},
}


class FakeObserver:
    """Stands in for RunObserver: the test pushes the run's facts itself."""

    def __init__(self) -> None:
        self.followed: list[int] = []
        self.stopped = 0

    def follow(self, _session, program_run_id: int) -> None:
        self.followed.append(program_run_id)

    def stop(self, _session) -> None:
        self.stopped += 1


OBSERVER = FakeObserver()


def client() -> tuple[TestClient, Registry]:
    registry = Registry()
    return TestClient(create_app(registry, OBSERVER)), registry


def test_typed_refusals():
    c, _registry = client()
    assert c.post("/v1/sessions", json={**REQUEST, "board": {**REQUEST["board"], "squares_y": 6}}).json() \
        == {"code": "board_invalid"}
    sid = c.post("/v1/sessions", json=REQUEST).json()["session_id"]
    assert c.post("/v1/sessions", json=REQUEST).json() == {"code": "session_active"}
    assert c.post(f"/v1/sessions/{sid}/poses").json() == {"code": "camera_info_missing"}
    assert c.post(f"/v1/sessions/{sid}/program", json={"kept_indices": [0]}).json() == {"code": "poses_not_planned"}
    assert c.post(f"/v1/sessions/{sid}/run", json={"program_run_id": 1}).json() == {"code": "program_not_built"}
    assert c.post(f"/v1/sessions/{sid}/samples/1/exclude", json={"excluded": True}).status_code == 404
    assert c.get("/v1/sessions/s99").json() == {"code": "session_unknown"}
    assert c.get(f"/v1/sessions/{sid}/result").status_code == 204
    assert c.delete(f"/v1/sessions/{sid}").status_code == 204
    assert c.post("/v1/sessions", json=REQUEST).status_code == 201


def test_flow_seed_plan_program_capture_solve(capsys):
    c, registry = client()
    sid = c.post("/v1/sessions", json=REQUEST).json()["session_id"]
    session = registry.current()
    K, D, _distance = synth.CAMERAS["eye_in_hand"]
    session.set_camera(K, D, synth.SIZE)
    assert c.post(f"/v1/sessions/{sid}/poses").json() == {"code": "camera_frames_unavailable"}
    session.set_frames(StaticFrames(X, np.eye(4), np.eye(4)))
    assert c.post(f"/v1/sessions/{sid}/poses").json() == {"code": "seed_missing"}

    session.consider(view_at(FRONT, 0.0))
    session.consider(view_at(FRONT, 1.0))                       # the seed
    rows = c.post(f"/v1/sessions/{sid}/poses").json()["poses"]
    kept = [r["index"] for r in rows]                           # all previewed reachable
    subtree = c.post(f"/v1/sessions/{sid}/program", json={"kept_indices": kept}).json()["subtree"]
    assert subtree["node_id"] == "sequence"

    assert c.post(f"/v1/sessions/{sid}/run", json={"program_run_id": 3}).json()["run"]["program_run_id"] == 3
    assert OBSERVER.followed[-1] == 3
    # The run dwells at each pose in turn (its status read by the observer; exact data here).
    t = 2.0
    for p in session._planned:
        session.consider(view_at(p.base_T_flange, t))
        session.observe_run({f"handeye_still_{p.index:02d}": "running"}, None)
        session.consider(view_at(p.base_T_flange, t + 1.0))
        t += 2.0
    session.observe_run({}, "completed")
    status = c.get(f"/v1/sessions/{sid}").json()
    # The seed plus every planned pose, except the frontal one: it is the seed's pose (redundant).
    assert len(status["samples"]) == len(rows)

    started: list = []
    session._spawn = started.append                             # run the solve when the test says
    accepted = c.post(f"/v1/sessions/{sid}/solve", json={"method": "park"})
    assert accepted.status_code == 202 and accepted.json()["solve"]["state"] == "running"
    assert c.post(f"/v1/sessions/{sid}/solve", json={"method": "reproj"}).json() == {"code": "solve_running"}
    assert c.get(f"/v1/sessions/{sid}/result").status_code == 204
    started[0]()
    updates = capsys.readouterr().out.splitlines()
    assert "manyforge_handeye status capture" in updates
    assert updates[-2:] == ["manyforge_handeye status solving", "manyforge_handeye status done"]
    assert c.get(f"/v1/sessions/{sid}").json()["solve"] == {"state": "done", "method": "park", "code": None}
    record = c.get(f"/v1/sessions/{sid}/result").json()
    CalibrationRecord.model_validate(record)
    assert record["accepted"], record["reasons"]
    assert record["method"] == "park" and len(record["touch_points"]) == 4
    assert {row["method"] for row in record["methods"]} >= {"poseloop", "reproj"}
