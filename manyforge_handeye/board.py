# SPDX-License-Identifier: Apache-2.0
"""ChArUco board: definition, detection on a grey image, board pose, view checks.

The detection gates (marker perimeter floor, duplicate marker ids, minimum corner
count, collinear corners) are Python ports of intrinsic-ai/intrinsic-core (commit
c356226, Apache-2.0, Copyright 2026 Intrinsic Innovation LLC,
calibration/charuco_pattern_utils.cc and services/v1/calibration_service_impl.cc).
"""

from __future__ import annotations

import math
from dataclasses import dataclass

import cv2
import numpy as np

from .geometry import R_from_rotvec, make_T, pose_diff, project, rotvec_from_R

# Every refusal reason a view can get (typed, text only at presentation).
VIEW_REASONS = (
    "board_not_found",
    "too_few_corners",
    "corners_collinear",
    "reprojection_too_high",
    "pose_ambiguous",
)


class Board:
    """ChArUco board (lengths in metres). Frame as OpenCV defines it: origin at
    the top-left corner of the pattern, x right, y down, z into the board."""

    def __init__(self, squares_x: int, squares_y: int, square_length_m: float,
                 marker_length_m: float, dictionary: str = "DICT_5X5_100") -> None:
        self.squares_x, self.squares_y = int(squares_x), int(squares_y)
        self.square_length_m, self.marker_length_m = float(square_length_m), float(marker_length_m)
        self.dictionary = dictionary
        if self.squares_x < 3 or self.squares_y < 3:
            raise ValueError("board_too_small")
        if self.squares_y % 2 == 0:
            # Even-row ChArUco layouts differ between OpenCV versions (opencv#23152).
            raise ValueError("board_rows_even")
        if not 0 < self.marker_length_m < self.square_length_m:
            raise ValueError("board_marker_size_invalid")
        if not hasattr(cv2.aruco, dictionary):
            raise ValueError("board_dictionary_unknown")
        self.aruco_dictionary = cv2.aruco.getPredefinedDictionary(getattr(cv2.aruco, dictionary))
        if len(self.aruco_dictionary.bytesList) < (self.squares_x * self.squares_y) // 2:
            raise ValueError("board_dictionary_too_small")
        self.cv = cv2.aruco.CharucoBoard((self.squares_x, self.squares_y), self.square_length_m,
                                         self.marker_length_m, self.aruco_dictionary)
        self.corners = np.asarray(self.cv.getChessboardCorners(), dtype=float).reshape(-1, 3)

    @property
    def size_m(self) -> tuple[float, float]:
        return self.squares_x * self.square_length_m, self.squares_y * self.square_length_m

    @property
    def center(self) -> np.ndarray:
        w, h = self.size_m
        return np.array([w / 2, h / 2, 0.0])

    def outer_corner_ids(self) -> list[int]:
        """Ids of the four outermost inner corners (the touch-test points)."""
        n = len(self.corners)
        per_row = self.squares_x - 1
        return [0, per_row - 1, n - per_row, n - 1]

    def draw(self, px_per_square: int) -> np.ndarray:
        size = (self.squares_x * px_per_square, self.squares_y * px_per_square)
        return self.cv.generateImage(size, marginSize=0, borderBits=1)


@dataclass
class Detection:
    ids: np.ndarray       # ChArUco corner ids (N,)
    corners: np.ndarray   # pixel positions, pixel-centre convention (N x 2)


def _detect_raw(gray: np.ndarray, board: Board) -> Detection | None:
    # Intrinsic's floor: a marker side of at least 10 px.
    params = cv2.aruco.DetectorParameters()
    params.minMarkerPerimeterRate = 40.0 / max(gray.shape[:2])
    detector = cv2.aruco.CharucoDetector(board.cv, cv2.aruco.CharucoParameters(), params)
    c_corners, c_ids, _, m_ids = detector.detectBoard(gray)
    if m_ids is None or len(m_ids) == 0 or c_ids is None or len(c_ids) == 0:
        return None
    m_ids = np.asarray(m_ids).reshape(-1)
    if len(set(m_ids.tolist())) != len(m_ids):
        return None  # a second board in view
    return Detection(np.asarray(c_ids, dtype=int).reshape(-1),
                     np.asarray(c_corners, dtype=float).reshape(-1, 2))


_PIXEL_SHIFT: float | None = None


def charuco_pixel_shift() -> float:
    """Offset of OpenCV's ChArUco corners from pixel-centre coordinates.

    camera_info intrinsics put the centre of the top-left pixel at (0, 0); some
    OpenCV versions return ChArUco corners half a pixel further (4.6, 4.10: +0.5;
    5.1: 0). Measured once on a drawn board whose corners are known exactly.
    """
    global _PIXEL_SHIFT
    if _PIXEL_SHIFT is None:
        board, pps, pad = Board(5, 3, 0.02, 0.015, "DICT_4X4_50"), 100, 40
        img = cv2.copyMakeBorder(board.draw(pps), pad, pad, pad, pad, cv2.BORDER_CONSTANT, value=255)
        det = _detect_raw(img, board)
        if det is None:
            raise RuntimeError("ChArUco self-check found no board")
        truth = board.corners[det.ids][:, :2] / board.square_length_m * pps - 0.5 + pad
        _PIXEL_SHIFT = round(float(np.median(det.corners - truth)) * 2) / 2
    return _PIXEL_SHIFT


def detect(gray: np.ndarray, board: Board) -> Detection | None:
    det = _detect_raw(gray, board)
    if det is not None:
        det.corners = det.corners - charuco_pixel_shift()
    return det


@dataclass
class BoardPose:
    T: np.ndarray         # camera_T_board
    rms_px: float
    ambiguous: bool


def board_pose(det: Detection, board: Board, K: np.ndarray, D: np.ndarray) -> BoardPose:
    """Board pose in the camera frame. Planar PnP has two candidates (IPPE); the
    better is refined, the other flags views where they cannot be told apart."""
    obj, img = board.corners[det.ids], det.corners
    n, rvecs, tvecs, _ = cv2.solvePnPGeneric(obj, img, K, D, flags=cv2.SOLVEPNP_IPPE)
    cands = []
    for i in range(n):
        rvec, tvec = cv2.solvePnPRefineLM(obj, img, K, D, rvecs[i], tvecs[i])
        T = make_T(R_from_rotvec(rvec), tvec)
        e = np.linalg.norm(project(obj, T, K, D) - img, axis=1)
        cands.append((float(np.sqrt(np.mean(e ** 2))), T))
    cands.sort(key=lambda c: c[0])
    rms, T = cands[0]
    ambiguous = (len(cands) > 1 and cands[1][0] / max(rms, 1e-9) < 2.0
                 and math.degrees(pose_diff(T, cands[1][1])[1]) > 3.0)
    return BoardPose(T, rms, ambiguous)


def corners_collinear(points3d: np.ndarray) -> bool:
    p = points3d - points3d.mean(axis=0)
    s = np.linalg.svd(p, compute_uv=False)
    return len(s) < 2 or s[1] < 1e-3 * s[0]


def evaluate(gray: np.ndarray, board: Board, K: np.ndarray, D: np.ndarray,
             min_corners: int, max_reprojection_px: float
             ) -> tuple[Detection | None, BoardPose | None, str | None]:
    """Detection, board pose and the first refusal reason (None = usable view)."""
    det = detect(gray, board)
    if det is None:
        return None, None, "board_not_found"
    if len(det.ids) < max(4, min_corners):
        return det, None, "too_few_corners"
    if corners_collinear(board.corners[det.ids]):
        return det, None, "corners_collinear"
    pose = board_pose(det, board, K, D)
    if pose.rms_px > max_reprojection_px:
        return det, pose, "reprojection_too_high"
    if pose.ambiguous:
        return det, pose, "pose_ambiguous"
    return det, pose, None


def annotate(bgr: np.ndarray, det: Detection | None, pose: BoardPose | None,
             board: Board, K: np.ndarray, D: np.ndarray) -> np.ndarray:
    """The view with the detected corners and the board axes (the GUI preview)."""
    out = bgr.copy()
    if det is not None:
        for u, v in det.corners:
            cv2.circle(out, (int(round(u)), int(round(v))), 4, (0, 255, 0), 1)
    if pose is not None:
        cv2.drawFrameAxes(out, K, D, rotvec_from_R(pose.T[:3, :3]), pose.T[:3, 3],
                          board.square_length_m * 2)
    return out
