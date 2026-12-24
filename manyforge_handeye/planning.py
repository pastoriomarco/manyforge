# SPDX-License-Identifier: Apache-2.0
"""Calibration robot poses around the board, and the Program subtree that runs them.

Notation (both setups): for every sample  M_i @ X @ B_i = Z, with
B_i = camera_T_board from the detection and X the calibration:
  eye_in_hand:   M_i = base_T_flange_i,      X = flange_T_camera, Z = base_T_board
  fixed_camera:  M_i = inv(base_T_flange_i), X = base_T_camera,   Z = flange_T_board

Views look at the board centre with tilts about different in-plane axes and rolls
about the viewing axis (large rotations about non-parallel axes) from a few
distances near the seed's (small translations). The look-at construction and the
travel order follow intrinsic-ai/intrinsic-core (commit c356226, Apache-2.0,
Copyright 2026 Intrinsic Innovation LLC, calibration/pose_sampling.h), as a fixed
pattern instead of random draws. Reach and collisions are not judged here: each pose
is previewed through the existing motion preview before it is kept, and the run
plans every move through the normal planner.
"""

from __future__ import annotations

import math
from dataclasses import dataclass
from typing import Any

import numpy as np

from .board import Board
from .geometry import R_from_rotvec, inv_T, make_T, pose_diff, pose_to_dict

SETUPS = ("eye_in_hand", "fixed_camera")
DISTANCE_FACTORS = (1.0, 0.85, 1.2)


@dataclass(frozen=True)
class PlannedPose:
    index: int
    role: str                 # "calibration" or "validation"
    base_T_flange: np.ndarray
    tilt_deg: float
    azimuth_deg: float
    roll_deg: float
    distance_m: float


def moving_side(base_T_flange: np.ndarray, setup: str) -> np.ndarray:
    """M_i of the module docstring."""
    return base_T_flange if setup == "eye_in_hand" else inv_T(base_T_flange)


def flange_from_view(setup: str, X: np.ndarray, Z: np.ndarray, board_T_camera: np.ndarray) -> np.ndarray:
    """base_T_flange that puts the camera at board_T_camera (inverse of M X B = Z)."""
    if setup == "eye_in_hand":
        return Z @ board_T_camera @ inv_T(X)
    return X @ inv_T(board_T_camera) @ inv_T(Z)


def board_T_camera(board: Board, tilt_deg: float, azimuth_deg: float, roll_deg: float,
                   distance_m: float, lateral_m: float = 0.0, lateral_dir_deg: float = 0.0) -> np.ndarray:
    """Camera looking at the board centre from distance_m, tilted by tilt_deg about the
    in-plane axis at azimuth_deg, rolled about the viewing axis, shifted sideways."""
    az = math.radians(azimuth_deg)
    R = (R_from_rotvec(np.array([math.cos(az), math.sin(az), 0.0]) * math.radians(tilt_deg))
         @ R_from_rotvec([0.0, 0.0, math.radians(roll_deg)]))
    p = board.center - distance_m * R[:, 2]
    ld = math.radians(lateral_dir_deg)
    p = p + R @ np.array([lateral_m * math.cos(ld), lateral_m * math.sin(ld), 0.0])
    return make_T(R, p)


def board_in_view(board: Board, camera_T_board: np.ndarray, K: np.ndarray,
                  image_size: tuple[int, int], margin: float = 0.04) -> bool:
    w, h = board.size_m
    rect = np.array([[0, 0, 0], [w, 0, 0], [w, h, 0], [0, h, 0]], dtype=float)
    pc = (camera_T_board[:3, :3] @ rect.T).T + camera_T_board[:3, 3]
    if np.any(pc[:, 2] <= 0.01):
        return False
    uv = (K @ (pc / pc[:, 2:3]).T).T[:, :2]
    m = margin * image_size[0]
    return bool(np.all((uv[:, 0] >= m) & (uv[:, 0] <= image_size[0] - m)
                       & (uv[:, 1] >= m) & (uv[:, 1] <= image_size[1] - m)))


def _calibration_pattern(n: int, max_tilt: float, max_roll: float) -> list[tuple[float, float, float, float]]:
    """(tilt, azimuth, roll, distance factor): two frontal views, an outer ring at the
    full tilt and an inner ring at about half, rolls alternating in sign."""
    n_front = 2 if n >= 8 else 1
    n_outer = int(math.ceil((n - n_front) * 0.55))
    n_inner = n - n_front - n_outer
    rolls = (0.0, max_roll, -max_roll, max_roll / 2, -max_roll / 2)
    views = [(0.0, 0.0, 0.0, 1.0), (0.0, 0.0, max_roll, 1.2)][:n_front]
    k = 0
    for count, tilt, phase in ((n_outer, max_tilt, 0.0), (n_inner, max_tilt * 0.55, 0.5)):
        for i in range(count):
            views.append((tilt, 360.0 * (i + phase) / count, rolls[k % len(rolls)],
                          DISTANCE_FACTORS[k % len(DISTANCE_FACTORS)]))
            k += 1
    return views


def _validation_pattern(n: int, max_tilt: float, max_roll: float) -> list[tuple[float, float, float, float]]:
    """Held-out views between the calibration ones: 3/4 tilt, azimuths offset by a
    quarter step, half rolls."""
    return [(0.75 * max_tilt, 360.0 * (i + 0.25) / max(n, 1), (0.5 if i % 2 == 0 else -0.5) * max_roll, 1.0)
            for i in range(n)]


def generate_poses(setup: str, board: Board, K: np.ndarray, image_size: tuple[int, int],
                   X: np.ndarray, Z: np.ndarray, distance_m: float, start_T: np.ndarray,
                   n_calibration: int, n_validation: int, max_tilt_deg: float,
                   max_roll_deg: float, lateral: float = 0.3) -> list[PlannedPose]:
    """Calibration then validation poses (base_T_flange), each group ordered by travel
    from start_T. A view whose board would leave the image is moved toward the
    centre, then backed off; one that never fits is left out."""
    if setup not in SETUPS:
        raise ValueError("setup_unknown")
    groups = (("calibration", _calibration_pattern(n_calibration, max_tilt_deg, max_roll_deg)),
              ("validation", _validation_pattern(n_validation, max_tilt_deg, max_roll_deg)))
    out: list[PlannedPose] = []
    cursor = start_T
    for role, pattern in groups:
        rows = []
        for tilt, az, roll, factor in pattern:
            d = distance_m * factor
            found = None
            for _ in range(4):
                for side in ((lateral * d, lateral * d / 2, 0.0) if tilt > 0 else (0.0,)):
                    cand = board_T_camera(board, tilt, az, roll, d, side, az + 90.0)
                    if board_in_view(board, inv_T(cand), K, image_size):
                        found = cand
                        break
                if found is not None:
                    break
                d *= 1.1
            if found is not None:
                rows.append((flange_from_view(setup, X, Z, found), tilt, az, roll, d))
        ordered, cursor = _order_by_travel(rows, cursor)
        for T, tilt, az, roll, d in ordered:
            out.append(PlannedPose(len(out), role, T, tilt, az, roll, d))
    return out


def _order_by_travel(rows: list, start_T: np.ndarray, rot_weight_m_per_rad: float = 0.3):
    left, done, cur = list(rows), [], start_T
    while left:
        cost = [pose_diff(cur, r[0]) for r in left]
        i = int(np.argmin([c[0] + rot_weight_m_per_rad * c[1] for c in cost]))
        cur = left[i][0]
        done.append(left.pop(i))
    return done, cur


DWELL_PREFIX = "handeye_still_"


def dwell_index(node_statuses: dict[str, str]) -> int | None:
    """The planned index whose dwell timer the run is executing now (node status
    `running` in the run's own status), or None."""
    for instance_id, status in node_statuses.items():
        if status == "running" and instance_id.startswith(DWELL_PREFIX):
            return int(instance_id[len(DWELL_PREFIX):])
    return None


def program_subtree(poses: list[PlannedPose], robot_component_id: str, command_target_id: str,
                    dwell_s: float, max_tcp_linear_speed_mps: float | None) -> dict[str, Any]:
    """One `sequence` of motion.move_to_pose (flange TCP, absolute, robot base frame)
    and `timer` (the still time the capture needs) per pose, in the Program node
    shape that `tree_draft_insert_node` takes. The capture follows the run's own
    progress (the dwell node running); nothing here sets a time limit."""
    target = {"component_id": robot_component_id, "command_target_id": command_target_id}
    children: list[dict[str, Any]] = []
    for p in poses:
        pose = pose_to_dict(p.base_T_flange)
        parameters: dict[str, Any] = {
            "target": dict(target),
            "base_frame": {"component_id": robot_component_id, "frame_id": "base"},
            "tcp_endpoint": {"kind": "entry", "target": dict(target),
                             "frame": {"component_id": robot_component_id, "frame_id": "flange"}},
            "goal": {"position_m": pose["position_m"], "orientation": {"xyzw": pose["orientation_xyzw"]}},
        }
        if max_tcp_linear_speed_mps is not None:
            parameters["max_tcp_linear_speed_mps"] = max_tcp_linear_speed_mps
        children.append({"instance_id": f"handeye_pose_{p.index:02d}", "node_id": "motion.move_to_pose",
                         "parameters": parameters, "children": []})
        children.append({"instance_id": f"{DWELL_PREFIX}{p.index:02d}", "node_id": "timer",
                         "parameters": {"duration_s": dwell_s}, "children": []})
    return {"instance_id": "handeye_calibration", "node_id": "sequence", "parameters": {},
            "children": children}
