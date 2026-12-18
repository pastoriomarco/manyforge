# SPDX-License-Identifier: Apache-2.0
"""Rigid transforms as 4x4 NumPy arrays (metres, radians, quaternions x, y, z, w)."""

from __future__ import annotations

import math
from typing import Iterable, Sequence

import cv2
import numpy as np


def make_T(R, t) -> np.ndarray:
    T = np.eye(4)
    T[:3, :3] = np.asarray(R, dtype=float).reshape(3, 3)
    T[:3, 3] = np.asarray(t, dtype=float).reshape(3)
    return T


def inv_T(T: np.ndarray) -> np.ndarray:
    R, t = T[:3, :3], T[:3, 3]
    return make_T(R.T, -R.T @ t)


def R_from_quat(q: Sequence[float]) -> np.ndarray:
    """Rotation matrix from a quaternion in x, y, z, w order."""
    x, y, z, w = np.asarray(q, dtype=float) / np.linalg.norm(q)
    return np.array([
        [1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
        [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
        [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]])


def quat_from_R(R: np.ndarray) -> np.ndarray:
    """Quaternion x, y, z, w (w >= 0) from a rotation matrix (Bar-Itzhack)."""
    R = np.asarray(R, dtype=float)
    K = np.array([
        [R[0, 0] - R[1, 1] - R[2, 2], 0, 0, 0],
        [R[1, 0] + R[0, 1], R[1, 1] - R[0, 0] - R[2, 2], 0, 0],
        [R[2, 0] + R[0, 2], R[2, 1] + R[1, 2], R[2, 2] - R[0, 0] - R[1, 1], 0],
        [R[2, 1] - R[1, 2], R[0, 2] - R[2, 0], R[1, 0] - R[0, 1], R[0, 0] + R[1, 1] + R[2, 2]],
    ]) / 3.0
    w, V = np.linalg.eigh(K)
    q = V[:, int(np.argmax(w))]
    return q if q[3] >= 0 else -q


def R_from_rotvec(r) -> np.ndarray:
    return cv2.Rodrigues(np.asarray(r, dtype=float).reshape(3, 1))[0]


def rotvec_from_R(R: np.ndarray) -> np.ndarray:
    return cv2.Rodrigues(np.asarray(R, dtype=float))[0].reshape(3)


def rot_angle(R: np.ndarray) -> float:
    return float(np.linalg.norm(rotvec_from_R(R)))


def pose_diff(Ta: np.ndarray, Tb: np.ndarray) -> tuple[float, float]:
    """Translation distance (m) and rotation angle (rad) between two poses."""
    return (float(np.linalg.norm(Ta[:3, 3] - Tb[:3, 3])),
            rot_angle(Ta[:3, :3].T @ Tb[:3, :3]))


def mean_T(Ts: Iterable[np.ndarray]) -> np.ndarray:
    """Mean pose: arithmetic mean translation, chordal mean rotation."""
    Ts = np.asarray(list(Ts))
    U, _, Vt = np.linalg.svd(Ts[:, :3, :3].sum(axis=0))
    R = U @ np.diag([1.0, 1.0, float(np.linalg.det(U @ Vt))]) @ Vt
    return make_T(R, Ts[:, :3, 3].mean(axis=0))


def pose_to_dict(T: np.ndarray) -> dict[str, list[float]]:
    """The Deployment's pose shape: position_m and orientation_xyzw."""
    return {"position_m": [float(v) for v in T[:3, 3]],
            "orientation_xyzw": [float(v) for v in quat_from_R(T[:3, :3])]}


def pose_from_dict(d) -> np.ndarray:
    return make_T(R_from_quat(d["orientation_xyzw"]), d["position_m"])


def project(points3d, T: np.ndarray, K: np.ndarray, D: np.ndarray) -> np.ndarray:
    """Pixel positions (N x 2) of points given in the frame T maps into the camera."""
    return cv2.projectPoints(np.asarray(points3d, dtype=float), rotvec_from_R(T[:3, :3]),
                             T[:3, 3], K, D)[0].reshape(-1, 2)


def degrees(rad: float) -> float:
    return float(math.degrees(rad))
