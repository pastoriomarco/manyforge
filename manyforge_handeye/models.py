# SPDX-License-Identifier: Apache-2.0
"""The hand-eye API and record schema (one versioned schema: these models; the
service publishes them as OpenAPI at /openapi.json).

Every list is bounded here, so a session and its record have a size fixed when the
session is created (C3); the record of a full session stays under
solve.RECORD_MAX_BYTES (tested).
"""

from __future__ import annotations

from typing import Annotated, Literal

from pydantic import BaseModel, ConfigDict, Field

API_VERSION = "manyforge.handeye.v1"
MAX_SAMPLES = 64
MAX_PLANNED_POSES = 48

Finite = Annotated[float, Field(allow_inf_nan=False)]
Name = Annotated[str, Field(min_length=1, max_length=256)]
Setup = Literal["eye_in_hand", "fixed_camera"]
Method = Literal["tsai", "park", "horaud", "andreff", "daniilidis", "shah", "li", "poseloop", "reproj"]


class Strict(BaseModel):
    model_config = ConfigDict(extra="forbid", allow_inf_nan=False)


class Pose(Strict):
    """The Deployment's pose shape (metres; quaternion x, y, z, w)."""
    position_m: Annotated[list[Finite], Field(min_length=3, max_length=3)]
    orientation_xyzw: Annotated[list[Finite], Field(min_length=4, max_length=4)]


class BoardSpec(Strict):
    squares_x: Annotated[int, Field(ge=3, le=32)]
    squares_y: Annotated[int, Field(ge=3, le=31)]
    square_length_m: Annotated[float, Field(gt=0, le=0.5)]
    marker_length_m: Annotated[float, Field(gt=0, le=0.5)]
    dictionary: Annotated[str, Field(pattern=r"^DICT_[0-9A-Z_]+$", max_length=64)] = "DICT_5X5_100"


class CameraFrames(Strict):
    """The camera's frames in the cell TF (its colour topics are the container's)."""
    optical_frame: Name          # frame_id of the colour image
    mount_frame: Name            # the camera model's mount frame (attachment child interface)
    # The attachment parent's interface frame: a camera bracket's camera seat (eye in hand on
    # the D435 bracket), a robot flange, or a fixture. The result (mount_pose) is the
    # camera's attachment pose there; the gripper on the bracket's flange is untouched by it.
    mount_parent_frame: Name


class RobotSource(Strict):
    component_id: Name
    command_target_id: Name
    base_frame: Name             # TF name of the robot's `base` role frame
    flange_frame: Name           # TF name of the robot's `flange` role frame


class PlanSettings(Strict):
    calibration_poses: Annotated[int, Field(ge=8, le=36)] = 16
    validation_poses: Annotated[int, Field(ge=3, le=12)] = 6
    max_tilt_deg: Annotated[float, Field(gt=0, le=45)] = 28.0
    max_roll_deg: Annotated[float, Field(ge=0, le=60)] = 30.0
    still_s: Annotated[float, Field(gt=0, le=60)] = 3.0
    max_tcp_linear_speed_mps: Annotated[float, Field(gt=0)] | None = None


class CaptureSettings(Strict):
    """When a view becomes a sample: the board is usable and robot and image have been
    still for settle_s (robot pose from TF at the image stamp)."""
    settle_s: Annotated[float, Field(gt=0, le=10)] = 1.0
    min_corners: Annotated[int, Field(ge=4, le=1024)] = 10
    max_board_reprojection_px: Annotated[float, Field(gt=0)] = 1.0
    still_translation_m: Annotated[float, Field(gt=0)] = 5e-4
    still_rotation_deg: Annotated[float, Field(gt=0)] = 0.05
    still_corner_px: Annotated[float, Field(gt=0)] = 1.0
    min_new_rotation_deg: Annotated[float, Field(ge=0)] = 5.0
    min_new_translation_m: Annotated[float, Field(ge=0)] = 0.01


class AcceptanceSettings(Strict):
    min_calibration_samples: Annotated[int, Field(ge=3, le=MAX_SAMPLES)] = 8
    min_validation_samples: Annotated[int, Field(ge=1, le=MAX_SAMPLES)] = 3
    max_method_deviation_mm: Annotated[float, Field(gt=0)] = 5.0
    max_method_deviation_deg: Annotated[float, Field(gt=0)] = 1.0
    max_validation_translation_mm: Annotated[float, Field(gt=0)] = 3.0
    max_validation_rotation_deg: Annotated[float, Field(gt=0)] = 1.0
    max_validation_reprojection_px: Annotated[float, Field(gt=0)] = 3.0


class RefinementSettings(Strict):
    """Measurement noise `reproj` assumes (tune live from the corrections it reports)."""
    sigma_px: Annotated[float, Field(gt=0)] = 0.2
    sigma_robot_mm: Annotated[float, Field(gt=0)] = 0.3
    sigma_robot_deg: Annotated[float, Field(gt=0)] = 0.05


class SessionRequest(Strict):
    setup: Setup
    board: BoardSpec
    camera: CameraFrames
    robot: RobotSource
    plan: PlanSettings = Field(default_factory=PlanSettings)
    capture: CaptureSettings = Field(default_factory=CaptureSettings)
    acceptance: AcceptanceSettings = Field(default_factory=AcceptanceSettings)
    refinement: RefinementSettings = Field(default_factory=RefinementSettings)
    max_samples: Annotated[int, Field(ge=8, le=MAX_SAMPLES)] = 40


class ProgramRequest(Strict):
    """The planned poses the motion preview found reachable and collision-free."""
    kept_indices: Annotated[list[Annotated[int, Field(ge=0, lt=MAX_PLANNED_POSES)]],
                            Field(min_length=1, max_length=MAX_PLANNED_POSES)]


class RunLinkRequest(Strict):
    """The Program run executing this session's subtree (from POST /api/program/runs)."""
    program_run_id: Annotated[int, Field(ge=1, le=9_007_199_254_740_991)]


class SolveRequest(Strict):
    method: Method = "shah"


class PlannedPoseRow(Strict):
    index: int
    role: Literal["calibration", "validation"]
    flange_pose_in_base: Pose
    tilt_deg: Finite
    azimuth_deg: Finite
    roll_deg: Finite
    distance_m: Finite


# ------------------------------------------------------------------ the record


class Agreement(Strict):
    max_translation_mm: Finite
    max_rotation_deg: Finite


class Residuals(Strict):
    sample_count: int
    translation_rms_mm: Finite
    translation_max_mm: Finite
    rotation_rms_deg: Finite
    rotation_max_deg: Finite
    reprojection_rms_px: Finite


class MethodRow(Strict):
    """One method's result, its deviation from the chosen one and its own held-out
    validation; reproj also reports how far it moved the reported robot poses."""
    method: Method
    failed: bool
    optical_pose: Pose | None = None
    deviation_mm: Finite | None = None
    deviation_deg: Finite | None = None
    validation: Residuals | None = None
    robot_correction_rms_mm: Finite | None = None
    robot_correction_rms_deg: Finite | None = None


class Motion(Strict):
    max_relative_rotation_deg: Finite
    rotation_axis_spread: Finite


class SampleRow(Strict):
    sample_id: int
    role: Literal["calibration", "validation"]
    planned_index: Annotated[int, Field(ge=0, lt=MAX_PLANNED_POSES)] | None = None
    stamp_s: Annotated[float, Field(ge=0, allow_inf_nan=False)]   # image stamp, seconds (system clock)
    excluded: bool
    corner_count: int
    base_T_flange: Pose
    camera_T_board: Pose
    translation_mm: Finite | None = None
    rotation_deg: Finite | None = None
    reprojection_px: Finite | None = None


class TouchPoint(Strict):
    """A board corner in the robot base frame, for the touch test (jog the gripper TCP
    onto it). `tcp_residual_m` (touched TCP position minus `position_m`, base frame) is
    absent until a touch is recorded. Use it to decide whether to correct
    the TCP."""
    corner_id: int
    position_m: Annotated[list[Finite], Field(min_length=3, max_length=3)]
    tcp_residual_m: Annotated[list[Finite], Field(min_length=3, max_length=3)] | None = None


class Frames(Strict):
    base_frame: Name
    flange_frame: Name
    optical_frame: Name
    mount_frame: Name
    mount_parent_frame: Name


class CameraIntrinsics(Strict):
    image_width: int
    image_height: int
    k: Annotated[list[Finite], Field(min_length=9, max_length=9)]
    d: Annotated[list[Finite], Field(max_length=14)]


class CalibrationRecord(Strict):
    """Stored in the Deployment beside the camera's attachment pose (`attachments[i].calibration`
    beside `attachments[i].pose`; on the D435 bracket the attachment on the bracket’s camera seat).
    The Draft output is `mount_pose` written to that pose and this record beside it,
    in one mutation."""
    schema_version: Literal["manyforge.handeye_calibration.v1"]
    calibration_id: Annotated[str, Field(pattern=r"^[0-9a-f]{32}$")]
    setup: Setup
    method: Method
    frames: Frames
    board: BoardSpec
    camera: CameraIntrinsics
    mount_pose: Pose             # parent_T_mount: the Deployment value offered
    optical_pose: Pose           # flange_T_optical (eye_in_hand) or base_T_optical (fixed_camera)
    fixed_pose: Pose             # base_T_board (eye_in_hand) or flange_T_board (fixed_camera)
    methods: Annotated[list[MethodRow], Field(max_length=9)]
    agreement: Agreement
    calibration: Residuals
    validation: Residuals
    motion: Motion
    acceptance: AcceptanceSettings
    refinement: RefinementSettings
    accepted: bool
    reasons: Annotated[list[Literal["method_disagreement", "validation_translation_high",
                                    "validation_rotation_high", "validation_reprojection_high"]],
                       Field(max_length=4)]
    samples: Annotated[list[SampleRow], Field(max_length=MAX_SAMPLES)]
    touch_points: Annotated[list[TouchPoint], Field(max_length=4)]


class ErrorBody(Strict):
    """Every refusal: a typed code (text only at presentation)."""
    code: Literal[
        "session_active", "session_unknown", "board_invalid", "camera_info_missing",
        "camera_frames_unavailable", "seed_missing", "poses_not_planned", "pose_index_unknown",
        "sample_unknown", "too_few_calibration_samples", "too_few_validation_samples",
        "method_failed", "method_unknown", "program_not_built", "run_already_linked", "solve_running",
        "invalid_request", "plan_changed",
    ]


class LiveView(Strict):
    """The last evaluated frame. reason None: it became a sample."""
    reason: Literal[
        "camera_info_missing", "image_encoding_unsupported", "image_invalid", "board_not_found", "too_few_corners",
        "corners_collinear", "reprojection_too_high", "pose_ambiguous", "robot_pose_unavailable",
        "settling", "captured", "sample_capacity_reached", "redundant",
        "waiting_for_dwell", "run_ended", "run_observation_lost",
    ] | None
    still_s: Finite
    corner_count: int


class SampleSummary(Strict):
    sample_id: int
    role: Literal["calibration", "validation"]
    planned_index: int | None
    excluded: bool
    corner_count: int


class RunStatus(Strict):
    """The linked run as last observed: the dwell node running now, its end once ended."""
    program_run_id: int
    dwell_index: int | None
    end_reason: Literal["completed", "failed", "stopped", "cell_fault"] | None
    observation_lost: bool       # the run's stream closed before its end; link the run again


class SolveStatus(Strict):
    """A solve is accepted at once and runs on its own thread; `done` has a record
    (GET …/result), `refused` its typed code."""
    state: Literal["idle", "running", "done", "refused"]
    method: Method | None
    code: Literal["too_few_calibration_samples", "too_few_validation_samples", "method_failed"] | None


class SessionStatus(Strict):
    session_id: str
    setup: Setup
    camera_known: bool
    frames_known: bool
    live: LiveView
    max_samples: int
    samples: Annotated[list[SampleSummary], Field(max_length=MAX_SAMPLES)]
    planned_count: int
    kept_indices: Annotated[list[int], Field(max_length=MAX_PLANNED_POSES)]
    run: RunStatus | None
    solve: SolveStatus
