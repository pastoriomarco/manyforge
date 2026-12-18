# SPDX-License-Identifier: Apache-2.0
"""Synthetic hand-eye data with a known transform (no ROS, no hardware).

The robot visits the planned poses; each view's corners are projected through the
true chain, noised, and turned into a board pose by the same PnP as live; the
reported robot pose gets its own noise.
"""

from __future__ import annotations

import math

import cv2
import numpy as np

from manyforge_handeye.board import Board, Detection, board_pose
from manyforge_handeye.geometry import R_from_rotvec, inv_T, make_T, project
from manyforge_handeye.planning import (board_T_camera, flange_from_view, generate_poses, moving_side)
from manyforge_handeye.solve import Sample

BOARD = Board(7, 5, 0.030, 0.022)
SIZE = (1280, 720)
CAMERAS = {
    "eye_in_hand": (np.array([[650.0, 0, 642.0], [0, 650.0, 357.0], [0, 0, 1]]),
                    np.array([-0.055, 0.062, 0.0006, -0.0004, -0.020]), 0.25),
    "fixed_camera": (np.array([[915.0, 0, 648.0], [0, 915.0, 362.0], [0, 0, 1]]), np.zeros(5), 0.70),
}


def R_rpy(roll: float, pitch: float, yaw: float) -> np.ndarray:
    """URDF fixed-axis X, Y, Z."""
    return (R_from_rotvec([0, 0, yaw]) @ R_from_rotvec([0, pitch, 0]) @ R_from_rotvec([roll, 0, 0]))


def truth(setup: str) -> tuple[np.ndarray, np.ndarray]:
    """X and Z (planning.py notation) for a Lite 6 sized cell."""
    if setup == "eye_in_hand":   # camera on a bracket beside the flange, board flat on the table
        return (make_T(R_rpy(0.02, -0.03, math.radians(88)), [0.062, -0.018, 0.031]),
                make_T(R_rpy(math.pi, 0.0, math.radians(8)), [0.20, 0.09, 0.012]))
    # camera on a stand looking back and down, board on the flange
    return (make_T(R_rpy(math.radians(-120), 0.03, math.radians(95)), [0.95, 0.06, 0.52]),
            make_T(R_rpy(0.04, -0.02, math.radians(30)), [-0.12, -0.085, 0.022]))


def small_T(rng, trans_sigma_m: float, rot_sigma_deg: float) -> np.ndarray:
    return make_T(R_from_rotvec(rng.normal(0, math.radians(rot_sigma_deg), 3)), rng.normal(0, trans_sigma_m, 3))


def planned(setup: str, n_calibration: int = 16, n_validation: int = 6):
    K, _D, distance = CAMERAS[setup]
    X, Z = truth(setup)
    start = flange_from_view(setup, X, Z, board_T_camera(BOARD, 0, 0, 0, distance))
    return generate_poses(setup, BOARD, K, SIZE, X, Z, distance, start, n_calibration, n_validation, 28.0, 30.0)


def simulate(setup: str, px_noise: float = 0.15, robot_trans_noise_m: float = 1e-4,
             robot_rot_noise_deg: float = 0.02, seed: int = 1, n_calibration: int = 16, n_validation: int = 6):
    """Samples as the session stores them, plus the truth and the camera."""
    rng = np.random.default_rng(seed)
    K, D, _distance = CAMERAS[setup]
    X, Z = truth(setup)
    samples = []
    for p in planned(setup, n_calibration, n_validation):
        B_true = inv_T(moving_side(p.base_T_flange, setup) @ X) @ Z
        uv = project(BOARD.corners, B_true, K, D)
        ok = (uv[:, 0] > 5) & (uv[:, 0] < SIZE[0] - 5) & (uv[:, 1] > 5) & (uv[:, 1] < SIZE[1] - 5)
        det = Detection(np.flatnonzero(ok), uv[ok] + rng.normal(0, px_noise, (int(ok.sum()), 2)))
        reported = p.base_T_flange @ small_T(rng, robot_trans_noise_m, robot_rot_noise_deg)
        samples.append(Sample(len(samples) + 1, 1_000_000_000 * (len(samples) + 1), reported,
                              board_pose(det, BOARD, K, D).T, BOARD.corners[det.ids], det.corners,
                              p.role, p.index))
    return samples, X, Z, K, D


def render(B: np.ndarray, K: np.ndarray, px_per_square: int = 80, blur: float = 0.8) -> np.ndarray:
    """Grey image of BOARD at camera_T_board = B (pinhole, no distortion)."""
    img = BOARD.draw(px_per_square)
    s = BOARD.square_length_m / px_per_square
    S = np.array([[s, 0, 0.5 * s], [0, s, 0.5 * s], [0, 0, 1]])
    H = K @ np.column_stack([B[:3, 0], B[:3, 1], B[:3, 3]]) @ S
    out = cv2.warpPerspective(img, H, SIZE, flags=cv2.INTER_LINEAR, borderMode=cv2.BORDER_CONSTANT,
                              borderValue=225)
    return cv2.GaussianBlur(out, (0, 0), blur) if blur > 0 else out
