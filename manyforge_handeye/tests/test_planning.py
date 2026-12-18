# SPDX-License-Identifier: Apache-2.0
"""Generated poses and the Program subtree."""

from __future__ import annotations

import math
from pathlib import Path

import numpy as np
import pytest
import yaml

from manyforge_handeye.geometry import inv_T, pose_diff
from manyforge_handeye.planning import (SETUPS, board_in_view, dwell_index, moving_side, program_subtree)
from manyforge_handeye.solve import motion_report

import synth

CATALOG = Path(__file__).resolve().parents[2] / "manyforge_behavior" / "resources" / "node_catalog.yaml"


@pytest.mark.parametrize("setup", SETUPS)
def test_poses_rotate_about_non_parallel_axes_with_small_translations(setup):
    poses = synth.planned(setup)
    cal = [p.base_T_flange for p in poses if p.role == "calibration"]
    motion = motion_report(cal)
    assert motion["max_relative_rotation_deg"] >= 40.0
    assert motion["rotation_axis_spread"] >= 0.15
    positions = np.array([T[:3, 3] for T in cal])
    _K, _D, distance = synth.CAMERAS[setup]
    assert np.all(positions.max(axis=0) - positions.min(axis=0) <= 2.0 * distance)


@pytest.mark.parametrize("setup", SETUPS)
def test_every_pose_keeps_the_whole_board_in_view(setup):
    K, _D, _distance = synth.CAMERAS[setup]
    X, Z = synth.truth(setup)
    poses = synth.planned(setup)
    assert len(poses) == 22
    for p in poses:
        B = inv_T(moving_side(p.base_T_flange, setup) @ X) @ Z
        assert board_in_view(synth.BOARD, B, K, synth.SIZE)


def test_roles_indices_and_distinct_poses():
    poses = synth.planned("eye_in_hand")
    assert [p.index for p in poses] == list(range(len(poses)))
    assert [p.role for p in poses] == ["calibration"] * 16 + ["validation"] * 6
    for a in poses:
        for b in poses:
            if a.index < b.index:
                dt, dr = pose_diff(a.base_T_flange, b.base_T_flange)
                assert dt > 0.02 or math.degrees(dr) > 6.0     # none redundant (5 deg / 10 mm)


def test_dwell_index_follows_the_running_timer_node():
    assert dwell_index({"handeye_pose_04": "success", "handeye_still_04": "running"}) == 4
    assert dwell_index({"handeye_pose_05": "running", "handeye_still_04": "success"}) is None
    assert dwell_index({}) is None


def test_program_subtree_uses_only_catalog_parameters():
    catalog = {n["id"]: n for n in yaml.safe_load(CATALOG.read_text())["entries"]}
    poses = synth.planned("eye_in_hand")
    subtree = program_subtree(poses, "lite6_robot", "arm", 3.0, 0.05)
    assert subtree["node_id"] == "sequence"
    ids = [c["instance_id"] for c in subtree["children"]]
    assert len(ids) == len(set(ids)) == 2 * len(poses)
    for node in subtree["children"]:
        entry = catalog[node["node_id"]]
        declared = {p["id"]: p for p in entry.get("parameters", [])}
        assert set(node["parameters"]) <= set(declared), node["node_id"]
        assert {k for k, p in declared.items() if p.get("required")} <= set(node["parameters"])
    move = subtree["children"][0]["parameters"]
    assert move["tcp_endpoint"]["frame"] == {"component_id": "lite6_robot", "frame_id": "flange"}
    assert len(move["goal"]["position_m"]) == 3 and len(move["goal"]["orientation"]["xyzw"]) == 4
    assert subtree["children"][1]["parameters"] == {"duration_s": 3.0}
