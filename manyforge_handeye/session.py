# SPDX-License-Identifier: Apache-2.0
"""One calibration session, in memory, with a size fixed at creation.

The ROS node (ros_capture.py) evaluates frames and hands each View to
Session.consider; the HTTP service reads status, plans poses, builds the Program
subtree and solves. One leaf lock guards the session's memory: under it only
memory work (no ROS call, no I/O, no second lock); detection and the solve run
outside it on copies. Nothing here waits.
"""

from __future__ import annotations

import logging
import math
import threading
from dataclasses import dataclass
from typing import Any

import numpy as np

from .board import Board, BoardPose, Detection
from .geometry import pose_diff, pose_to_dict
from .history import RecordSolve
from .models import CalibrationRecord, PlannedPoseRow, SessionRequest
from .planning import PlannedPose, dwell_index, generate_poses, moving_side, program_subtree
from .solve import (Acceptance, Sample, SolveRefusal, mount_pose, new_calibration_id, solve, touch_points)


class Refusal(Exception):
    """A typed refusal (models.ErrorBody code) with its HTTP status."""

    def __init__(self, code: str, status: int = 409) -> None:
        super().__init__(code)
        self.code, self.status = code, status


@dataclass
class View:
    """One evaluated frame: the robot pose from TF at its stamp (None when TF has no
    pose at that stamp) and the board view with its first refusal reason."""
    stamp_ns: int
    base_T_flange: np.ndarray | None
    detection: Detection | None
    pose: BoardPose | None
    reason: str | None


@dataclass
class StaticFrames:
    """Fixed transforms of the cell TF, read once per session.
    prior_X: the current mount's flange_T_optical (eye_in_hand) or base_T_optical;
    parent_T_robot: parent_T_flange (eye_in_hand) or parent_T_base (fixed_camera);
    mount_T_optical: from the camera model."""
    prior_X: np.ndarray
    parent_T_robot: np.ndarray
    mount_T_optical: np.ndarray


def _progress(state: str) -> None:
    """Wake the camera status stream after publishing a session change."""
    print(f"manyforge_handeye status {state}", flush=True)


class Session:
    def __init__(self, session_id: str, request: SessionRequest,
                 record_solve: RecordSolve = lambda *_end: None) -> None:
        b = request.board
        try:
            self.board = Board(b.squares_x, b.squares_y, b.square_length_m, b.marker_length_m, b.dictionary)
        except ValueError as error:
            raise Refusal("board_invalid", 422) from error
        self.session_id = session_id
        self._record_solve = record_solve
        self.request = request
        self._lock = threading.Lock()
        self._camera: tuple[np.ndarray, np.ndarray, tuple[int, int]] | None = None
        self._frames: StaticFrames | None = None
        self._samples: list[Sample] = []
        self._planned: list[PlannedPose] = []
        self._kept: tuple[int, ...] = ()
        self._run_id: int | None = None
        self._run_generation = 0
        self._run_dwell: int | None = None
        self._run_end: str | None = None
        self._run_observation_lost = False
        self._dwells_captured: set[int] = set()   # bounded by the planned poses
        self._prev: View | None = None
        self._still_since_ns: int | None = None
        self._captured_this_still = False
        self._live: dict[str, Any] = {"reason": "camera_info_missing", "corner_count": 0, "still_s": 0.0}
        self._preview: bytes | None = None
        self._record: dict[str, Any] | None = None
        self._solve: dict[str, Any] = {"state": "idle", "method": None, "code": None}
        # Runs a solve: its own thread (one at a time, start_solve refuses a second).
        self._spawn = lambda work: threading.Thread(target=work, name="handeye-solve", daemon=True).start()

    # ------------------------------------------------------------ ROS side

    def camera(self) -> tuple[np.ndarray, np.ndarray, tuple[int, int]] | None:
        with self._lock:
            return self._camera

    def set_camera(self, K: np.ndarray, D: np.ndarray, image_size: tuple[int, int]) -> None:
        camera = (np.array(K, dtype=float).reshape(3, 3),
                  np.array(D, dtype=float).reshape(-1), (int(image_size[0]), int(image_size[1])))
        with self._lock:
            if self._camera is None:
                self._camera = camera
            else:
                return
        _progress("capture")

    def frames_known(self) -> bool:
        with self._lock:
            return self._frames is not None

    def set_frames(self, frames: StaticFrames) -> None:
        with self._lock:
            if self._frames is None:
                self._frames = frames
            else:
                return
        _progress("capture")

    def set_preview(self, jpeg: bytes) -> None:
        with self._lock:
            first = self._preview is None
            self._preview = jpeg
        if first:
            _progress("capture")

    def run_generation(self) -> int:
        with self._lock:
            return self._run_generation

    def follows(self, program_run_id: int, generation: int) -> bool:
        with self._lock:
            return self._run_id == program_run_id and self._run_generation == generation

    def detach_run(self) -> None:
        with self._lock:
            self._run_id = self._run_dwell = None
            self._run_generation += 1

    def observe_run(self, node_statuses: dict[str, str], end_reason: str | None,
                    *, generation: int | None = None) -> None:
        """The linked run's own status, pushed (run_observer.py): its running dwell
        node, its end."""
        dwell = None if end_reason is not None else dwell_index(node_statuses)
        with self._lock:
            if generation is None or generation == self._run_generation:
                if (self._run_dwell, self._run_end) == (dwell, end_reason):
                    return
                self._run_dwell, self._run_end = dwell, end_reason
            else:
                return
        _progress("capture")

    def run_observation_lost(self, program_run_id: int, *, generation: int | None = None) -> None:
        """The stream of that run closed before its end: no dwell is known any more."""
        with self._lock:
            if (program_run_id == self._run_id and self._run_end is None
                    and (generation is None or generation == self._run_generation)):
                self._run_observation_lost, self._run_dwell = True, None
            else:
                return
        _progress("failed")

    def consider(self, view: View) -> int | None:
        """Take the view as a sample when it is usable, still for settle_s, new and
        within capacity; one sample per still interval. Before a run is linked (the
        seed, jogged views) any still view counts; with a linked run only a view
        during a dwell node the run is executing, once per dwell, and nothing after
        the run's end. Returns the sample id."""
        c = self.request.capture
        # The capture worker alone advances these fields. HTTP and run facts
        # may change sample exclusions and dwell state but never the captured poses.
        with self._lock:
            prev, still_since = self._prev, self._still_since_ns
            captured = self._captured_this_still
            samples = tuple(self._samples)
        moved = True
        if (prev is not None and view.base_T_flange is not None and prev.base_T_flange is not None
                and view.detection is not None and prev.detection is not None):
            dt, dr = pose_diff(view.base_T_flange, prev.base_T_flange)
            moved = dt > c.still_translation_m or math.degrees(dr) > c.still_rotation_deg
            if not moved:
                common, ia, ib = np.intersect1d(view.detection.ids, prev.detection.ids, return_indices=True)
                moved = len(common) < 4 or float(np.linalg.norm(
                    view.detection.corners[ia] - prev.detection.corners[ib], axis=1).max()) > c.still_corner_px
        # There can only be a new sample after a full still interval and
        # before this interval's first sample. Prepare its arrays outside the lock.
        new_interval = moved or still_since is None
        candidate = None
        redundant = False
        if (view.reason is None and (new_interval or not captured)
                and len(samples) < self.request.max_samples
                and (0.0 if new_interval else (view.stamp_ns - still_since) * 1e-9) >= c.settle_s):
            redundant = self._redundant(view.base_T_flange, samples)
            if not redundant:
                det = view.detection
                candidate = (self.board.corners[det.ids].copy(), det.corners.copy())
        with self._lock:
            if moved or self._still_since_ns is None:
                self._still_since_ns = view.stamp_ns
                self._captured_this_still = False
            self._prev = view
            still_s = (view.stamp_ns - self._still_since_ns) * 1e-9
            reason = view.reason
            dwell = self._run_dwell
            if reason is None and self._run_id is not None:
                if self._run_end is not None:
                    reason = "run_ended"
                elif self._run_observation_lost:
                    reason = "run_observation_lost"
                elif dwell is None:
                    reason = "waiting_for_dwell"
                elif dwell in self._dwells_captured:
                    reason = "captured"
            if reason is None and still_s < c.settle_s:
                reason = "settling"
            if reason is None and self._captured_this_still:
                reason = "captured"
            if reason is None and len(self._samples) >= self.request.max_samples:
                reason = "sample_capacity_reached"
            if reason is None and redundant:
                reason = "redundant"
            sample_id = None
            if reason is None:
                planned = None
                if self._run_id is not None:
                    planned = next(p for p in self._planned if p.index == dwell)
                    self._dwells_captured.add(dwell)
                sample_id = len(self._samples) + 1
                object_points, image_points = candidate
                self._samples.append(Sample(
                    sample_id, view.stamp_ns, view.base_T_flange, view.pose.T,
                    object_points, image_points,
                    planned.role if planned is not None else "calibration",
                    planned.index if planned is not None else None))
                self._captured_this_still = True
            reason_changed = self._live["reason"] != reason
            self._live = {"reason": reason, "still_s": still_s,
                          "corner_count": int(len(view.detection.ids)) if view.detection is not None else 0}
        if sample_id is not None or reason_changed:
            _progress("capture")
        return sample_id

    def _redundant(self, base_T_flange: np.ndarray, samples: tuple[Sample, ...]) -> bool:
        c = self.request.capture
        for s in samples:
            dt, dr = pose_diff(base_T_flange, s.base_T_flange)
            if math.degrees(dr) < c.min_new_rotation_deg and dt < c.min_new_translation_m:
                return True
        return False

    # ----------------------------------------------------------- HTTP side

    def status(self) -> dict[str, Any]:
        with self._lock:
            return {
                "session_id": self.session_id, "setup": self.request.setup,
                "camera_known": self._camera is not None, "frames_known": self._frames is not None,
                "live": dict(self._live), "max_samples": self.request.max_samples,
                "samples": [{"sample_id": s.sample_id, "role": s.role, "planned_index": s.planned_index,
                             "excluded": s.excluded, "corner_count": int(len(s.image_points))}
                            for s in self._samples],
                "planned_count": len(self._planned), "kept_indices": list(self._kept),
                "run": None if self._run_id is None else {
                    "program_run_id": self._run_id, "dwell_index": self._run_dwell,
                    "end_reason": self._run_end, "observation_lost": self._run_observation_lost},
                "solve": dict(self._solve),
            }

    def preview(self) -> bytes | None:
        with self._lock:
            return self._preview

    def plan(self) -> list[dict[str, Any]]:
        """Poses around the board from the seed (the first kept sample) and the
        current mount (prior_X). Replaces an earlier plan, until a run is linked."""
        with self._lock:
            if self._run_id is not None:
                raise Refusal("run_already_linked")
            camera, frames = self._camera, self._frames
            seed = next((s for s in self._samples if not s.excluded), None)
        if camera is None:
            raise Refusal("camera_info_missing")
        if frames is None:
            raise Refusal("camera_frames_unavailable")
        if seed is None:
            raise Refusal("seed_missing")
        K, _D, size = camera
        setup, p = self.request.setup, self.request.plan
        B = seed.camera_T_board
        Z = moving_side(seed.base_T_flange, setup) @ frames.prior_X @ B
        distance = float(np.linalg.norm(B[:3, :3] @ self.board.center + B[:3, 3]))
        poses = generate_poses(setup, self.board, K, size, frames.prior_X, Z, distance, seed.base_T_flange,
                               p.calibration_poses, p.validation_poses, p.max_tilt_deg, p.max_roll_deg)
        with self._lock:
            if self._run_id is not None:
                raise Refusal("run_already_linked")
            self._planned, self._kept = poses, ()
        return [_planned_row(x) for x in poses]

    def program(self, kept_indices: list[int]) -> dict[str, Any]:
        with self._lock:
            if self._run_id is not None:
                raise Refusal("run_already_linked")
            planned = self._planned
        if not planned:
            raise Refusal("poses_not_planned")
        by_index = {p.index: p for p in planned}
        if any(i not in by_index for i in kept_indices):
            raise Refusal("pose_index_unknown", 422)
        kept = sorted(set(kept_indices))
        p, r = self.request.plan, self.request.robot
        subtree = program_subtree([by_index[i] for i in kept], r.component_id, r.command_target_id,
                                  p.still_s, p.max_tcp_linear_speed_mps)
        with self._lock:
            if self._run_id is not None:
                raise Refusal("run_already_linked")
            if self._planned is not planned:
                raise Refusal("plan_changed")
            self._kept = tuple(kept)
        return subtree

    def link_run(self, program_run_id: int) -> None:
        """The run executing the subtree. A new run may follow one that ended (e.g.
        after a Stop), and a run whose observation was lost may be linked again;
        dwells already captured are not taken again. The plan is fixed from the
        first link on. The caller then starts following it (RunObserver.follow)."""
        with self._lock:
            if not self._kept:
                raise Refusal("program_not_built")
            if self._run_id is not None and self._run_end is None and not self._run_observation_lost:
                raise Refusal("run_already_linked")
            self._run_generation += 1
            self._run_id, self._run_dwell, self._run_end = program_run_id, None, None
            self._run_observation_lost = False

    def exclude(self, sample_id: int, excluded: bool) -> None:
        with self._lock:
            if self._solve["state"] == "running":
                raise Refusal("solve_running")
            for s in self._samples:
                if s.sample_id == sample_id:
                    s.excluded = excluded
                    self._record = None
                    self._solve = {"state": "idle", "method": None, "code": None}
                    return
        raise Refusal("sample_unknown", 404)

    def start_solve(self, method: str) -> None:
        """Accept a solve at once and run it on its own thread (the refinements take
        seconds); its state and outcome are in the status, the record in result()."""
        with self._lock:
            if self._solve["state"] == "running":
                raise Refusal("solve_running")
            camera, frames = self._camera, self._frames
            if camera is None:
                raise Refusal("camera_info_missing")
            if frames is None:
                raise Refusal("camera_frames_unavailable")
            samples = [Sample(**vars(s)) for s in self._samples]
            self._solve = {"state": "running", "method": method, "code": None}
            self._record = None
        _progress("solving")
        self._spawn(lambda: self._solve_now(method, samples, camera, frames))

    def _solve_now(self, method: str, samples: list[Sample], camera, frames: StaticFrames) -> None:
        K, D, size = camera
        r = self.request
        sigmas = (r.refinement.sigma_px, r.refinement.sigma_robot_mm * 1e-3, r.refinement.sigma_robot_deg)
        try:
            solution = solve(r.setup, samples, K, D, method, Acceptance(**r.acceptance.model_dump()), sigmas)
            record = build_record(self, solution, frames, K, D, size)
        except SolveRefusal as refusal:
            with self._lock:
                self._solve = {"state": "refused", "method": method, "code": refusal.code}
            _progress("failed")
            self._record_solve(self.session_id, method, refusal.code, None)
            return
        except Exception as error:
            logging.getLogger(__name__).exception("Hand-eye solver could not produce a calibration record")
            with self._lock:
                self._solve = {"state": "refused", "method": method, "code": "method_failed"}
            _progress("failed")
            self._record_solve(
                self.session_id, method, "method_failed", type(error).__name__)
            return
        with self._lock:
            self._record = record
            self._solve = {"state": "done", "method": method, "code": None}
        _progress("done")
        self._record_solve(self.session_id, method, None, None)

    def record(self) -> dict[str, Any] | None:
        with self._lock:
            return self._record


def build_record(session: Session, solution, frames: StaticFrames, K, D, size) -> dict[str, Any]:
    """The bounded record (models.CalibrationRecord), validated before it leaves."""
    r = session.request
    mount = mount_pose(solution.X, frames.parent_T_robot, frames.mount_T_optical)
    doc = {
        "schema_version": "manyforge.handeye_calibration.v1",
        "calibration_id": new_calibration_id(),
        "setup": r.setup, "method": solution.method,
        "frames": {"base_frame": r.robot.base_frame, "flange_frame": r.robot.flange_frame,
                   "optical_frame": r.camera.optical_frame, "mount_frame": r.camera.mount_frame,
                   "mount_parent_frame": r.camera.mount_parent_frame},
        "board": r.board.model_dump(),
        "camera": {"image_width": size[0], "image_height": size[1],
                   "k": [float(v) for v in np.asarray(K).reshape(-1)],
                   "d": [float(v) for v in np.asarray(D).reshape(-1)]},
        "mount_pose": pose_to_dict(mount),
        "optical_pose": pose_to_dict(solution.X),
        "fixed_pose": pose_to_dict(solution.Z),
        "acceptance": r.acceptance.model_dump(),
        "refinement": r.refinement.model_dump(),
        "touch_points": touch_points(r.setup, solution.Z, session.board.corners,
                                     session.board.outer_corner_ids()),
        **solution.record,
    }
    # Optional values absent, not null: the closed schema of the Deployment copy.
    return CalibrationRecord.model_validate(doc).model_dump(mode="json", exclude_none=True)


def _planned_row(p: PlannedPose) -> dict[str, Any]:
    return PlannedPoseRow(index=p.index, role=p.role, flange_pose_in_base=pose_to_dict(p.base_T_flange),
                          tilt_deg=p.tilt_deg, azimuth_deg=p.azimuth_deg, roll_deg=p.roll_deg,
                          distance_m=p.distance_m).model_dump(mode="json")


class Registry:
    """At most one session per container (one camera, one calibration at a time)."""

    def __init__(self, record_solve: RecordSolve = lambda *_end: None) -> None:
        self._lock = threading.Lock()
        self._record_solve = record_solve
        self._session: Session | None = None
        self._counter = 0

    def current(self) -> Session | None:
        with self._lock:
            return self._session

    def create(self, request: SessionRequest) -> Session:
        with self._lock:
            if self._session is not None:
                raise Refusal("session_active")
            self._counter += 1
            session_id = f"s{self._counter}"
        session = Session(session_id, request, self._record_solve)   # board checks outside the lock
        with self._lock:
            if self._session is not None:
                raise Refusal("session_active")
            self._session = session
        return session

    def get(self, session_id: str) -> Session:
        with self._lock:
            session = self._session
        if session is None or session.session_id != session_id:
            raise Refusal("session_unknown", 404)
        return session

    def close(self, session_id: str) -> Session:
        with self._lock:
            if self._session is None or self._session.session_id != session_id:
                raise Refusal("session_unknown", 404)
            session, self._session = self._session, None
        session.detach_run()
        return session
