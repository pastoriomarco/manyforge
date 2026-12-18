# SPDX-License-Identifier: Apache-2.0
"""Solve, cross-check and validation on synthetic data with a known transform."""

from __future__ import annotations

import json
from pathlib import Path
import math

import numpy as np
import pytest
import yaml

from manyforge_handeye.geometry import R_from_rotvec, inv_T, make_T, mean_T, pose_diff
from manyforge_handeye.models import AcceptanceSettings, CalibrationRecord
from manyforge_handeye.planning import SETUPS, moving_side
from manyforge_handeye.solve import (ALL_METHODS, METHODS, REFINED, Acceptance, SolveRefusal, mount_pose, solve,
                                     solve_method, validate)

import synth

ACCEPTANCE = Acceptance(**AcceptanceSettings().model_dump())


def calibration_set(samples, setup):
    cal = [s for s in samples if s.role == "calibration"]
    return [moving_side(s.base_T_flange, setup) for s in cal], [s.camera_T_board for s in cal]


@pytest.mark.parametrize("setup", SETUPS)
@pytest.mark.parametrize("method", METHODS)
def test_each_method_recovers_the_known_transform_without_noise(setup, method):
    samples, X, Z, _K, _D = synth.simulate(setup, px_noise=0.0, robot_trans_noise_m=0.0,
                                           robot_rot_noise_deg=0.0)
    Xs, Zs = solve_method(*calibration_set(samples, setup), method)
    dt, dr = pose_diff(Xs, X)
    assert dt * 1e3 < 0.05 and math.degrees(dr) < 0.01, (method, dt * 1e3, math.degrees(dr))
    dt, dr = pose_diff(Zs, Z)
    assert dt * 1e3 < 0.05 and math.degrees(dr) < 0.01


@pytest.mark.parametrize("method", METHODS)
def test_each_method_recovers_the_known_transform_with_realistic_noise(method):
    # D405-like camera at 0.25 m: 0.15 px corners, 0.1 mm / 0.02 deg robot.
    samples, X, _Z, _K, _D = synth.simulate("eye_in_hand")
    Xs, _Zs = solve_method(*calibration_set(samples, "eye_in_hand"), method)
    dt, dr = pose_diff(Xs, X)
    assert dt * 1e3 < 3.0 and math.degrees(dr) < 0.5, (method, dt * 1e3, math.degrees(dr))


@pytest.mark.parametrize("setup", SETUPS)
def test_solve_accepts_a_sound_session_and_reports_its_numbers(setup):
    # A good camera and arm: 0.1 px corners, 0.05 mm / 0.01 deg robot.
    samples, X, _Z, K, D = synth.simulate(setup, px_noise=0.1, robot_trans_noise_m=5e-5,
                                          robot_rot_noise_deg=0.01)
    solution = solve(setup, samples, K, D, "shah", ACCEPTANCE)
    record = solution.record
    assert record["accepted"], record["reasons"]
    assert record["validation"]["sample_count"] == 6
    assert record["calibration"]["sample_count"] == 16
    assert record["validation"]["translation_max_mm"] < ACCEPTANCE.max_validation_translation_mm
    assert record["validation"]["reprojection_rms_px"] < ACCEPTANCE.max_validation_reprojection_px
    assert [row["method"] for row in record["methods"]] == list(ALL_METHODS)
    assert all(row["validation"]["sample_count"] == 6 for row in record["methods"])
    assert record["motion"]["max_relative_rotation_deg"] > 40.0
    dt, dr = pose_diff(solution.X, X)
    assert dt * 1e3 < 3.0 and math.degrees(dr) < 0.5


@pytest.mark.parametrize("setup", SETUPS)
@pytest.mark.parametrize("method", REFINED)
def test_refinements_recover_the_known_transform_without_noise(setup, method):
    samples, X, _Z, K, D = synth.simulate(setup, px_noise=0.0, robot_trans_noise_m=0.0,
                                          robot_rot_noise_deg=0.0)
    solution = solve(setup, samples, K, D, method, ACCEPTANCE)
    dt, dr = pose_diff(solution.X, X)
    assert dt * 1e3 < 0.05 and math.degrees(dr) < 0.01, (method, dt * 1e3, math.degrees(dr))


@pytest.mark.parametrize("setup", SETUPS)
def test_reproj_refinement_with_realistic_noise_is_validated_and_reports_its_robot_corrections(setup):
    samples, X, _Z, K, D = synth.simulate(setup)          # 0.15 px, 0.1 mm / 0.02 deg robot
    record = solve(setup, samples, K, D, "reproj", ACCEPTANCE).record
    row = next(r for r in record["methods"] if r["method"] == "reproj")
    assert row["validation"] == record["validation"]       # the result's own held-out figures
    # Its held-out figures pass (the closed forms may scatter more at the fixed camera's 0.7 m).
    assert not {"validation_translation_high", "validation_rotation_high",
                "validation_reprojection_high"} & set(record["reasons"])
    assert 0.0 < row["robot_correction_rms_mm"] < 1.0      # the assumed 0.3 mm order, not the arm moving
    solution = solve(setup, samples, K, D, "reproj", ACCEPTANCE)
    dt, dr = pose_diff(solution.X, X)
    assert dt * 1e3 < 2.0 and math.degrees(dr) < 0.3


def test_validation_rejects_a_perturbed_result():
    setup = "eye_in_hand"
    samples, _X, _Z, K, D = synth.simulate(setup)
    held_out = [s for s in samples if s.role == "validation"]
    good = solve(setup, samples, K, D, "shah", ACCEPTANCE)
    _figures, reasons = validate(setup, held_out, good.X, good.Z, K, D, ACCEPTANCE)
    assert reasons == []

    # The mount off by 10 mm and 2 degrees; the board pose refitted to it on the
    # calibration samples, as a solver would.
    X_bad = good.X @ make_T(R_from_rotvec(np.radians([2.0, 0.0, 0.0])), [0.010, 0.0, 0.0])
    M, B = calibration_set(samples, setup)
    Z_bad = mean_T([m @ X_bad @ b for m, b in zip(M, B)])
    figures, reasons = validate(setup, held_out, X_bad, Z_bad, K, D, ACCEPTANCE)
    assert reasons, figures
    assert "validation_reprojection_high" in reasons


def test_method_disagreement_rejects_the_session():
    samples, _X, _Z, K, D = synth.simulate("eye_in_hand")
    strict = Acceptance(**{**AcceptanceSettings().model_dump(), "max_method_deviation_mm": 1e-6})
    record = solve("eye_in_hand", samples, K, D, "shah", strict).record
    assert not record["accepted"] and "method_disagreement" in record["reasons"]


def test_excluded_samples_are_not_used_and_too_few_samples_are_refused():
    samples, _X, _Z, K, D = synth.simulate("eye_in_hand")
    for s in samples:
        if s.role == "validation":
            s.excluded = True
    with pytest.raises(SolveRefusal) as refusal:
        solve("eye_in_hand", samples, K, D, "shah", ACCEPTANCE)
    assert refusal.value.code == "too_few_validation_samples"
    with pytest.raises(SolveRefusal) as refusal:
        solve("eye_in_hand", samples[:5], K, D, "shah", ACCEPTANCE)
    assert refusal.value.code == "too_few_calibration_samples"


def test_mount_pose_closes_the_chain():
    rng = np.random.default_rng(3)
    X = make_T(R_from_rotvec(rng.normal(0, 1, 3)), rng.normal(0, 0.1, 3))
    parent_T_flange = make_T(R_from_rotvec(rng.normal(0, 1, 3)), rng.normal(0, 0.05, 3))
    mount_T_optical = make_T(R_from_rotvec(rng.normal(0, 1, 3)), rng.normal(0, 0.03, 3))
    parent_T_mount = mount_pose(X, parent_T_flange, mount_T_optical)
    assert np.allclose(parent_T_mount @ mount_T_optical, parent_T_flange @ X, atol=1e-12)
    assert np.allclose(inv_T(parent_T_flange) @ parent_T_mount @ mount_T_optical, X, atol=1e-12)


def test_record_of_a_full_session_is_bounded():
    from manyforge_handeye.models import MAX_SAMPLES
    from manyforge_handeye.session import StaticFrames, build_record
    from manyforge_handeye.solve import RECORD_MAX_BYTES
    from test_session import new_session

    samples, _X, _Z, K, D = synth.simulate("eye_in_hand", n_calibration=36, n_validation=12)
    # The capacity filled: the rest as excluded copies (in the record, not in the solve).
    extra = [synth.Sample(**{**vars(s), "excluded": True}) for s in samples]
    samples = (samples + extra * 2)[:MAX_SAMPLES]
    for i, s in enumerate(samples, 1):
        s.sample_id = i
    session = new_session(max_samples=MAX_SAMPLES)
    solution = solve("eye_in_hand", samples, K, D, "shah", ACCEPTANCE)
    record = build_record(session, solution, StaticFrames(np.eye(4), np.eye(4), np.eye(4)), K, D, synth.SIZE)
    CalibrationRecord.model_validate(record)
    assert len(record["samples"]) == MAX_SAMPLES
    assert len(json.dumps(record).encode()) <= RECORD_MAX_BYTES
    assert_fits_closed_schema(record)


DEPLOYMENT_SCHEMA = (Path(__file__).resolve().parents[2] / "manyforge_deployment" / "resources" / "closed_schema"
                     / "value" / "manyforge.value_schema.calibration.handeye.v1.yaml")


def assert_fits_closed_schema(record: dict) -> None:
    """The record as the Deployment stores it fits its closed schema: no unknown field,
    every required one, enums, array bounds, no integer beyond the I-JSON range, no null."""
    schema = yaml.safe_load(DEPLOYMENT_SCHEMA.read_text())
    definitions = {d["definition_id"]: d["value_schema"] for d in schema["definitions"]}

    def check(value, spec, path):
        if spec["kind"] == "local_ref":
            return check(value, definitions[spec["definition_id"]], path)
        assert value is not None, path
        if spec["kind"] == "object":
            fields = {f["field_id"]: f for f in spec["fields"]}
            assert set(value) <= set(fields), (path, set(value) - set(fields))
            assert {k for k, f in fields.items() if f["presence"] == "required"} <= set(value), path
            for key, item in value.items():
                check(item, fields[key]["value_schema"], f"{path}.{key}")
        elif spec["kind"] == "array":
            assert spec["min_items"] <= len(value) <= spec["max_items"], path
            for i, item in enumerate(value):
                check(item, spec["item_schema"], f"{path}[{i}]")
        else:
            if spec["scalar_type"] == "integer":
                assert type(value) is int and abs(value) <= 2 ** 53 - 1, path
            for constraint in spec.get("constraints", []):
                if constraint["kind"] == "enum":
                    assert value in constraint["values"], (path, value)

    check(record, definitions[schema["root_definition_id"]], "record")


@pytest.mark.parametrize("method", ["shah", "reproj"])
def test_the_record_fits_the_deployments_closed_schema(method):
    from manyforge_handeye.session import StaticFrames, build_record
    from test_session import new_session

    samples, _X, _Z, K, D = synth.simulate("eye_in_hand")
    solution = solve("eye_in_hand", samples, K, D, method, ACCEPTANCE)
    record = build_record(new_session(), solution, StaticFrames(np.eye(4), np.eye(4), np.eye(4)), K, D, synth.SIZE)
    assert_fits_closed_schema(record)
    assert record["samples"][0]["stamp_s"] == pytest.approx(1.0)


def test_a_touch_residual_fits_the_record_and_the_deployments_closed_schema():
    """OD-477 N4: the touch test's TCP residual (touched TCP minus corner, base frame)
    is part of the record; absent until a touch is recorded."""
    from manyforge_handeye.session import StaticFrames, build_record
    from test_session import new_session

    samples, _X, _Z, K, D = synth.simulate("eye_in_hand")
    solution = solve("eye_in_hand", samples, K, D, "shah", ACCEPTANCE)
    record = build_record(new_session(), solution, StaticFrames(np.eye(4), np.eye(4), np.eye(4)), K, D, synth.SIZE)
    assert all("tcp_residual_m" not in point for point in record["touch_points"])
    record["touch_points"][0]["tcp_residual_m"] = [0.0012, -0.0004, 0.0021]
    CalibrationRecord.model_validate(record)
    assert_fits_closed_schema(record)
    record["touch_points"][0]["tcp_residual_m"] = [0.0012, -0.0004]
    with pytest.raises(ValueError):
        CalibrationRecord.model_validate(record)
