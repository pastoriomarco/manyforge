# SPDX-License-Identifier: Apache-2.0
"""Hand-eye solve, cross-check and held-out validation, and the bounded record.

Every OpenCV method runs on the calibration samples: calibrateHandEye (TSAI, PARK,
HORAUD, ANDREFF, DANIILIDIS) and calibrateRobotWorldHandEye (SHAH, LI), then two
least-squares refinements (poseloop, reproj). The chosen method gives the result;
the others are its cross-check (largest deviation from it), and every method gets
its own held-out validation. The held-out validation samples, never used by a solver, give the board-pose
spread against the calibration's fixed pose and the pixel reprojection through the
whole chain. Notation as in planning.py: M_i @ X @ B_i = Z.
"""

from __future__ import annotations

import itertools
import math
import uuid
from dataclasses import dataclass, field
from typing import Any

import cv2
import numpy as np
from scipy.optimize import least_squares

from .geometry import R_from_rotvec, inv_T, make_T, mean_T, pose_diff, pose_to_dict, project, rotvec_from_R
from .planning import moving_side

HAND_EYE = {"tsai": cv2.CALIB_HAND_EYE_TSAI, "park": cv2.CALIB_HAND_EYE_PARK,
            "horaud": cv2.CALIB_HAND_EYE_HORAUD, "andreff": cv2.CALIB_HAND_EYE_ANDREFF,
            "daniilidis": cv2.CALIB_HAND_EYE_DANIILIDIS}
ROBOT_WORLD = {"shah": cv2.CALIB_ROBOT_WORLD_HAND_EYE_SHAH, "li": cv2.CALIB_ROBOT_WORLD_HAND_EYE_LI}
METHODS = tuple(HAND_EYE) + tuple(ROBOT_WORLD)
# Least-squares refinements, started from Shah (else the first closed form that
# succeeded): `poseloop` on the pose residual, then `reproj` on the pixels.
REFINED = ("poseloop", "reproj")
ALL_METHODS = METHODS + REFINED
REFINEMENT_START = ("shah", "park", "tsai", "li", "horaud", "daniilidis", "andreff")
RECORD_SCHEMA = "manyforge.handeye_calibration.v1"
RECORD_MAX_BYTES = 64 * 1024


class SolveRefusal(Exception):
    """A typed refusal of a solve request (code; text only at presentation)."""

    def __init__(self, code: str) -> None:
        super().__init__(code)
        self.code = code


@dataclass
class Sample:
    sample_id: int
    stamp_ns: int
    base_T_flange: np.ndarray
    camera_T_board: np.ndarray
    object_points: np.ndarray      # board corners of the detected ids (N x 3)
    image_points: np.ndarray       # their pixels (N x 2)
    role: str                      # "calibration" or "validation"
    planned_index: int | None = None
    excluded: bool = False


@dataclass
class Acceptance:
    """Limits a solution must meet (session request; defaults in models.py)."""
    min_calibration_samples: int
    min_validation_samples: int
    max_method_deviation_mm: float
    max_method_deviation_deg: float
    max_validation_translation_mm: float
    max_validation_rotation_deg: float
    max_validation_reprojection_px: float


@dataclass
class Solution:
    X: np.ndarray
    Z: np.ndarray
    method: str
    methods: dict[str, Any]
    record: dict[str, Any] = field(default_factory=dict)


def solve_method(M: list[np.ndarray], B: list[np.ndarray], method: str) -> tuple[np.ndarray, np.ndarray]:
    """X and Z from one OpenCV method."""
    def rot(Ts):
        return [T[:3, :3].copy() for T in Ts]

    def tra(Ts):
        return [T[:3, 3].reshape(3, 1).copy() for T in Ts]

    if method in HAND_EYE:
        R, t = cv2.calibrateHandEye(rot(M), tra(M), rot(B), tra(B), method=HAND_EYE[method])
        X = make_T(R, t)
        Z = mean_T([m @ X @ b for m, b in zip(M, B)])
    else:
        Mi = [inv_T(m) for m in M]
        Rz, tz, Rx, tx = cv2.calibrateRobotWorldHandEye(rot(B), tra(B), rot(Mi), tra(Mi),
                                                       method=ROBOT_WORLD[method])
        X, Z = inv_T(make_T(Rx, tx)), inv_T(make_T(Rz, tz))
    if not (np.all(np.isfinite(X)) and np.all(np.isfinite(Z))):
        raise SolveRefusal("method_failed")
    return X, Z


def _exp(d: np.ndarray) -> np.ndarray:
    return make_T(R_from_rotvec(d[:3]), d[3:6])


def _loop_pairs(M, B, X, Z, setup: str):
    """The two poses compared per sample (intrinsic-core CostFunctor): the camera
    pose in the base frame (eye_in_hand) or the board pose in the base frame."""
    if setup == "eye_in_hand":
        return [(m @ X, Z @ inv_T(b)) for m, b in zip(M, B)]
    return [(inv_T(m) @ Z, X @ b) for m, b in zip(M, B)]


def _loop_residuals(pairs) -> tuple[np.ndarray, np.ndarray]:
    t = np.array([p1[:3, 3] - p0[:3, 3] for p0, p1 in pairs])
    r = np.array([rotvec_from_R(p0[:3, :3].T @ p1[:3, :3]) for p0, p1 in pairs])
    return t, r


def refine_pose_loop(M, B, X0, Z0, setup: str) -> tuple[np.ndarray, np.ndarray]:
    """Joint least-squares refinement of X and Z on the 6-D pose residual, its rotation
    part weighted so both parts start with the same mean square (Python port of
    intrinsic-core camera_to_robot_calibration.cc NonLinearOptimization, commit
    c356226, Apache-2.0, Copyright 2026 Intrinsic Innovation LLC)."""
    t0, r0 = _loop_residuals(_loop_pairs(M, B, X0, Z0, setup))
    rot_var = float(np.mean(np.sum(r0 ** 2, axis=1)))
    w_rot = math.sqrt(float(np.mean(np.sum(t0 ** 2, axis=1))) / rot_var) if rot_var > 1e-20 else 1.0
    w_rot = w_rot if w_rot > 1e-9 else 1.0

    def fun(p):
        t, r = _loop_residuals(_loop_pairs(M, B, X0 @ _exp(p[:6]), Z0 @ _exp(p[6:]), setup))
        return np.hstack([t, w_rot * r]).ravel()

    sol = least_squares(fun, np.zeros(12), method="lm", x_scale=1e-2)
    return X0 @ _exp(sol.x[:6]), Z0 @ _exp(sol.x[6:])


def refine_reprojection(M, samples: list[Sample], X0, Z0, K, D, sigma_px: float, sigma_robot_m: float,
                        sigma_robot_deg: float) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Joint refinement of X and Z on the pixel error of every detected corner, with a
    small correction of each reported robot pose held by a prior (corners and robot
    poses are both measurements; with the robot taken as exact an eye-in-hand result
    gets worse than the closed forms). Returns X, Z and the corrections (N x 6)."""
    n, s_r = len(M), math.radians(sigma_robot_deg)

    def fun(p):
        X, Z, res = X0 @ _exp(p[:6]), Z0 @ _exp(p[6:12]), []
        for i, (m, s) in enumerate(zip(M, samples)):
            d = p[12 + 6 * i:18 + 6 * i]
            res += [(project(s.object_points, inv_T(m @ _exp(d) @ X) @ Z, K, D) - s.image_points).ravel()
                    / sigma_px, d[:3] / s_r, d[3:] / sigma_robot_m]
        return np.concatenate(res)

    sol = least_squares(fun, np.zeros(12 + 6 * n), method="trf", loss="huber", f_scale=3.0, x_scale=1e-2)
    return X0 @ _exp(sol.x[:6]), Z0 @ _exp(sol.x[6:12]), sol.x[12:].reshape(n, 6)


def fixed_pose_errors(M, B, X, Z) -> tuple[np.ndarray, np.ndarray]:
    """Per sample: the fixed pose it sees (M X B) against Z, in mm and degrees."""
    d = [pose_diff(Z, m @ X @ b) for m, b in zip(M, B)]
    return np.array([x[0] for x in d]) * 1e3, np.degrees([x[1] for x in d])


def reprojection_errors(M, samples: list[Sample], X, Z, K, D) -> np.ndarray:
    """Per sample RMS pixel error of the board predicted through the chain."""
    out = []
    for m, s in zip(M, samples):
        e = project(s.object_points, inv_T(m @ X) @ Z, K, D) - s.image_points
        out.append(float(np.sqrt(np.mean(np.sum(e ** 2, axis=1)))))
    return np.array(out)


def _summary(t_mm: np.ndarray, r_deg: np.ndarray, px: np.ndarray) -> dict[str, float | int]:
    return {"sample_count": int(len(t_mm)),
            "translation_rms_mm": float(np.sqrt(np.mean(t_mm ** 2))),
            "translation_max_mm": float(t_mm.max()),
            "rotation_rms_deg": float(np.sqrt(np.mean(r_deg ** 2))),
            "rotation_max_deg": float(r_deg.max()),
            "reprojection_rms_px": float(np.sqrt(np.mean(px ** 2)))}


def motion_report(base_T_flange: list[np.ndarray]) -> dict[str, float]:
    """How well the robot poses constrain the solution."""
    rv = [rotvec_from_R(a[:3, :3].T @ b[:3, :3]) for a, b in itertools.combinations(base_T_flange, 2)]
    ang = np.degrees(np.linalg.norm(rv, axis=1))
    s = np.linalg.svd(np.array(rv), compute_uv=False)
    return {"max_relative_rotation_deg": float(ang.max()),
            "rotation_axis_spread": float(s[-1] / s[0])}


def validate(setup: str, held_out: list[Sample], X: np.ndarray, Z: np.ndarray,
             K: np.ndarray, D: np.ndarray, acceptance: Acceptance) -> tuple[dict[str, Any], list[str]]:
    """Held-out figures of one solution and the acceptance reasons it fails."""
    M = [moving_side(s.base_T_flange, setup) for s in held_out]
    B = [s.camera_T_board for s in held_out]
    t_mm, r_deg = fixed_pose_errors(M, B, X, Z)
    px = reprojection_errors(M, held_out, X, Z, K, D)
    summary = _summary(t_mm, r_deg, px)
    reasons = []
    if summary["translation_max_mm"] > acceptance.max_validation_translation_mm:
        reasons.append("validation_translation_high")
    if summary["rotation_max_deg"] > acceptance.max_validation_rotation_deg:
        reasons.append("validation_rotation_high")
    if summary["reprojection_rms_px"] > acceptance.max_validation_reprojection_px:
        reasons.append("validation_reprojection_high")
    return {**summary, "per_sample": list(zip(t_mm.tolist(), r_deg.tolist(), px.tolist()))}, reasons


def solve(setup: str, samples: list[Sample], K: np.ndarray, D: np.ndarray, method: str,
          acceptance: Acceptance, sigmas: tuple[float, float, float] = (0.2, 3e-4, 0.05)) -> Solution:
    """All methods and refinements on the calibration samples, each validated on the
    held-out ones; the chosen one is the result. sigmas: corner px, robot m, robot deg
    assumed by `reproj`."""
    if method not in ALL_METHODS:
        raise SolveRefusal("method_unknown")
    used = [s for s in samples if not s.excluded]
    cal = [s for s in used if s.role == "calibration"]
    val = [s for s in used if s.role == "validation"]
    if len(cal) < max(3, acceptance.min_calibration_samples):
        raise SolveRefusal("too_few_calibration_samples")
    if len(val) < max(1, acceptance.min_validation_samples):
        raise SolveRefusal("too_few_validation_samples")
    M = [moving_side(s.base_T_flange, setup) for s in cal]
    B = [s.camera_T_board for s in cal]
    methods: dict[str, Any] = {}
    for name in METHODS:
        try:
            methods[name] = solve_method(M, B, name)
        except (cv2.error, SolveRefusal):
            methods[name] = None
    corrections = None
    methods["poseloop"] = methods["reproj"] = None
    start = next((methods[n] for n in REFINEMENT_START if methods[n] is not None), None)
    if start is not None:   # a closed form's finite result: no refinement without one
        methods["poseloop"] = refine_pose_loop(M, B, *start, setup)
        X_r, Z_r, corrections = refine_reprojection(M, cal, *methods["poseloop"], K, D, *sigmas)
        methods["reproj"] = (X_r, Z_r)
    if methods[method] is None:
        raise SolveRefusal("method_failed")
    X, Z = methods[method]

    rows, worst_t, worst_r = [], 0.0, 0.0
    for name in ALL_METHODS:
        if methods[name] is None:
            rows.append({"method": name, "failed": True})
            continue
        Xm, Zm = methods[name]
        dt, dr = pose_diff(Xm, X)
        worst_t, worst_r = max(worst_t, dt * 1e3), max(worst_r, math.degrees(dr))
        own, _ = validate(setup, val, Xm, Zm, K, D, acceptance)
        own.pop("per_sample")
        row = {"method": name, "failed": False, "optical_pose": pose_to_dict(Xm),
               "deviation_mm": dt * 1e3, "deviation_deg": math.degrees(dr), "validation": own}
        if name == "reproj":
            row["robot_correction_rms_mm"] = float(np.sqrt(np.mean(np.sum(corrections[:, 3:] ** 2, axis=1))) * 1e3)
            row["robot_correction_rms_deg"] = float(np.degrees(np.sqrt(np.mean(np.sum(corrections[:, :3] ** 2,
                                                                                         axis=1)))))
        rows.append(row)
    reasons = []
    if worst_t > acceptance.max_method_deviation_mm or worst_r > acceptance.max_method_deviation_deg:
        reasons.append("method_disagreement")

    t_cal, r_cal = fixed_pose_errors(M, B, X, Z)
    px_cal = reprojection_errors(M, cal, X, Z, K, D)
    validation, val_reasons = validate(setup, val, X, Z, K, D, acceptance)
    reasons += val_reasons

    per_sample: dict[int, tuple[float, float, float]] = {}
    for s, t, r, p in zip(cal, t_cal, r_cal, px_cal):
        per_sample[s.sample_id] = (float(t), float(r), float(p))
    for s, row in zip(val, validation.pop("per_sample")):
        per_sample[s.sample_id] = row
    record = {
        "methods": rows,
        "agreement": {"max_translation_mm": worst_t, "max_rotation_deg": worst_r},
        "calibration": _summary(t_cal, r_cal, px_cal),
        "validation": validation,
        "motion": motion_report([s.base_T_flange for s in cal]),
        "accepted": not reasons,
        "reasons": reasons,
        "samples": [_sample_row(s, per_sample.get(s.sample_id)) for s in samples],
    }
    return Solution(X, Z, method, methods, record)


def _sample_row(s: Sample, errors: tuple[float, float, float] | None) -> dict[str, Any]:
    row: dict[str, Any] = {
        "sample_id": s.sample_id, "role": s.role, "planned_index": s.planned_index,
        "stamp_s": s.stamp_ns * 1e-9, "excluded": s.excluded, "corner_count": int(len(s.image_points)),
        "base_T_flange": pose_to_dict(s.base_T_flange), "camera_T_board": pose_to_dict(s.camera_T_board),
    }
    if errors is not None:
        row.update({"translation_mm": errors[0], "rotation_deg": errors[1], "reprojection_px": errors[2]})
    return row


def mount_pose(X: np.ndarray, parent_T_robot_frame: np.ndarray, mount_T_optical: np.ndarray) -> np.ndarray:
    """parent_T_mount: the camera's mount pose in its attachment parent's frame.
    X is flange_T_optical (eye_in_hand) or base_T_optical (fixed_camera);
    parent_T_robot_frame is parent_T_flange or parent_T_base, from the cell TF."""
    return parent_T_robot_frame @ X @ inv_T(mount_T_optical)


def touch_points(setup: str, Z: np.ndarray, board_corners: np.ndarray, ids: list[int]) -> list[dict[str, Any]]:
    """Eye-in-hand only: the base-frame positions of the given board corners, for the
    touch test (jog the TCP onto a corner and compare)."""
    if setup != "eye_in_hand":
        return []
    return [{"corner_id": int(i), "position_m": [float(v) for v in (Z[:3, :3] @ board_corners[i] + Z[:3, 3])]}
            for i in ids]


def new_calibration_id() -> str:
    return uuid.uuid4().hex
