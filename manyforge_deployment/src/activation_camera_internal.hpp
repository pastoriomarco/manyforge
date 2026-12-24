#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include <manyforge_deployment/canonical_value.hpp>

namespace manyforge::deployment::detail {

/// The closed schema of a camera component's `runtime_configuration.camera`
/// (spec 430 §3.2).
inline constexpr std::string_view kCameraConfigurationSchemaId =
    "manyforge.value_schema.runtime.camera.v1";
inline constexpr std::string_view kCameraConfigurationSchemaRevision =
    "sha256:d66bb7f5dbe4eb8af0f9cdd44456d3c5d5ae90c15878b048d974e7e5dd7bd2a6";

/// The `sensors` row of one camera component (spec 430 §3.2): `adapter_row`
/// its model's `lanes.<lane>` row, `settings` `{frame_prefix, lane, optical_frame, serial?
/// (real, optional), topics? (isaac)}`. `authored` is its `runtime_configuration.camera`
/// (null = `{}`), normalized by `manyforge.value_schema.runtime.camera.v1`;
/// the lane rules (real: no topics and optionally a serial of digits, the
/// label/SDK serial; without one the host's only RealSense camera, OD-653
/// (A); isaac: four absolute topics and no serial; mock: neither) refuse with
/// `sensor_configuration_invalid` (details `component_id`, `field`).
/// The settings also carry `frame_prefix` (the driver's tf_prefix, so its
/// image headers name the frames ManyForge publishes) and `optical_frame`, the
/// compiled frame of the model's `camera.optical_frame` (prefix + link).
[[nodiscard]] CanonicalValue camera_sensor_row(const std::string &component_id,
                                               const std::string &lane,
                                               const CanonicalValue &lane_row,
                                               const std::string &frame_prefix,
                                               const std::string &optical_link,
                                               const CanonicalValue *authored);

/// The closed schema of a camera's hand-eye record (OD-471 F4; the hand-eye
/// tool's `CalibrationRecord`, manyforge_handeye/models.py).
inline constexpr std::string_view kCameraCalibrationSchemaId =
    "manyforge.value_schema.calibration.handeye.v1";
inline constexpr std::string_view kCameraCalibrationSchemaRevision =
    "sha256:913b0a04bb31d603fbdf0e04bc31588d5bf3be371b13976ec1bc4bbd2139d7b6";
/// The record's bound in canonical JSON bytes (the hand-eye tool's
/// RECORD_MAX_BYTES).
inline constexpr std::size_t kCameraCalibrationMaxBytes = 64U * 1024U;

/// Checks one camera's hand-eye record, kept beside its mount pose (an
/// attachment's `pose` or its `root_pose_in_cell`): the closed schema, the
/// 64 KiB bound, a 32-hex `calibration_id`, and `mount_pose` equal to that
/// pose (the record describes the value in use; a pose edited by hand needs
/// the record removed). No runtime effect. Throws std::invalid_argument
/// naming `label`.
void check_camera_calibration(const CanonicalValue &record, const CanonicalValue *pose,
                              const std::string &label);

} // namespace manyforge::deployment::detail
