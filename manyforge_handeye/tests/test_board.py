# SPDX-License-Identifier: Apache-2.0
"""Board definition and detection on a rendered image."""

from __future__ import annotations

import math

import numpy as np
import pytest

from manyforge_handeye.board import Board, evaluate
from manyforge_handeye.geometry import R_from_rotvec, make_T, pose_diff, project

import synth


@pytest.mark.parametrize("args, code", [
    ((7, 6, 0.03, 0.022), "board_rows_even"),
    ((7, 5, 0.03, 0.03), "board_marker_size_invalid"),
    ((13, 9, 0.03, 0.022, "DICT_4X4_50"), "board_dictionary_too_small"),
])
def test_board_rules(args, code):
    with pytest.raises(ValueError, match=code):
        Board(*args)


def test_board_layout():
    assert len(synth.BOARD.corners) == 24
    assert np.allclose(synth.BOARD.corners[0], [0.03, 0.03, 0])
    assert synth.BOARD.outer_corner_ids() == [0, 5, 18, 23]


def test_detection_recovers_corners_and_board_pose_on_a_rendered_view():
    K = synth.CAMERAS["fixed_camera"][0]
    D = np.zeros(5)
    B = make_T(R_from_rotvec([math.radians(20), math.radians(-10), math.radians(5)]), [-0.10, -0.06, 0.45])
    det, pose, reason = evaluate(synth.render(B, K), synth.BOARD, K, D, 10, 1.0)
    assert reason is None
    assert len(det.ids) >= 20
    truth = project(synth.BOARD.corners[det.ids], B, K, D)
    assert np.abs(det.corners - truth).max() < 0.6
    dt, dr = pose_diff(pose.T, B)
    assert dt < 1e-3 and math.degrees(dr) < 0.2


def test_an_empty_image_is_refused_with_a_reason():
    K = synth.CAMERAS["fixed_camera"][0]
    det, pose, reason = evaluate(np.full((720, 1280), 200, np.uint8), synth.BOARD, K, np.zeros(5), 10, 1.0)
    assert (det, pose, reason) == (None, None, "board_not_found")
