#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <limits>
#include <manyforge_core/pick_place_candidate.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <numbers>
#include <set>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace manyforge::core {
namespace {

constexpr double kVectorEpsilon = 1.0e-9;

template <typename T>
[[nodiscard]] Result<T> candidate_error(const ErrorReason reason) {
  return Result<T>::Err(MakeError(ErrorCode::kInvalidRequest, reason));
}

[[nodiscard]] bool finite_pose(const Pose3DTO& pose) noexcept {
  const double values[]{pose.position_m.x_m, pose.position_m.y_m, pose.position_m.z_m,
                        pose.orientation.x,  pose.orientation.y,  pose.orientation.z,
                        pose.orientation.w};
  return std::all_of(std::begin(values), std::end(values),
                     [](const double value) { return std::isfinite(value); });
}

[[nodiscard]] double quaternion_norm(const QuaternionDTO& value) noexcept {
  return std::sqrt(value.x * value.x + value.y * value.y + value.z * value.z + value.w * value.w);
}

[[nodiscard]] Result<QuaternionDTO> normalized(QuaternionDTO value) {
  const double norm = quaternion_norm(value);
  if (!std::isfinite(norm) || norm < kVectorEpsilon) {
    return candidate_error<QuaternionDTO>(ErrorReason::pick_candidate_orientation_invalid);
  }
  value.x /= norm;
  value.y /= norm;
  value.z /= norm;
  value.w /= norm;
  return Result<QuaternionDTO>::Ok(value);
}

[[nodiscard]] QuaternionDTO multiply_quaternions(const QuaternionDTO& left,
                                                 const QuaternionDTO& right) {
  return {left.w * right.x + left.x * right.w + left.y * right.z - left.z * right.y,
          left.w * right.y - left.x * right.z + left.y * right.w + left.z * right.x,
          left.w * right.z + left.x * right.y - left.y * right.x + left.z * right.w,
          left.w * right.w - left.x * right.x - left.y * right.y - left.z * right.z};
}

[[nodiscard]] QuaternionDTO rpy_degrees_to_quaternion(const std::array<double, 3U>& rpy_deg) {
  const double scale = std::numbers::pi / 360.0;
  const double cr = std::cos(rpy_deg[0] * scale);
  const double sr = std::sin(rpy_deg[0] * scale);
  const double cp = std::cos(rpy_deg[1] * scale);
  const double sp = std::sin(rpy_deg[1] * scale);
  const double cy = std::cos(rpy_deg[2] * scale);
  const double sy = std::sin(rpy_deg[2] * scale);
  return {sr * cp * cy - cr * sp * sy, cr * sp * cy + sr * cp * sy, cr * cp * sy - sr * sp * cy,
          cr * cp * cy + sr * sp * sy};
}

[[nodiscard]] std::array<double, 3U> rotate_vector(const QuaternionDTO& orientation,
                                                   const std::array<double, 3U>& vector) {
  const QuaternionDTO input{vector[0], vector[1], vector[2], 0.0};
  const QuaternionDTO inverse{-orientation.x, -orientation.y, -orientation.z, orientation.w};
  const auto rotated = multiply_quaternions(multiply_quaternions(orientation, input), inverse);
  return {rotated.x, rotated.y, rotated.z};
}

[[nodiscard]] double dot(const std::array<double, 3U>& left,
                         const std::array<double, 3U>& right) noexcept {
  return left[0] * right[0] + left[1] * right[1] + left[2] * right[2];
}

[[nodiscard]] std::array<double, 3U> cross(const std::array<double, 3U>& left,
                                           const std::array<double, 3U>& right) noexcept {
  return {left[1] * right[2] - left[2] * right[1], left[2] * right[0] - left[0] * right[2],
          left[0] * right[1] - left[1] * right[0]};
}

[[nodiscard]] double norm(const std::array<double, 3U>& value) noexcept {
  return std::sqrt(dot(value, value));
}

[[nodiscard]] std::array<double, 3U> normalize_vector(const std::array<double, 3U>& value) {
  const double length = norm(value);
  if (!std::isfinite(length) || length < kVectorEpsilon) {
    throw ProblemError("vector", ProblemKind::invalid_value);
  }
  return {value[0] / length, value[1] / length, value[2] / length};
}

[[nodiscard]] Result<QuaternionDTO> vertical_down_orientation(
    const QuaternionDTO& object_orientation) {
  auto normalized_object = normalized(object_orientation);
  if (!normalized_object.ok()) {
    return normalized_object;
  }
  const std::array<double, 3U> down{0.0, 0.0, -1.0};
  auto object_x = rotate_vector(normalized_object.value(), {1.0, 0.0, 0.0});
  const auto project = [&](const std::array<double, 3U>& value) {
    const double scale = dot(value, down);
    return std::array<double, 3U>{value[0] - scale * down[0], value[1] - scale * down[1],
                                  value[2] - scale * down[2]};
  };
  auto x_axis = project(object_x);
  if (norm(x_axis) < kVectorEpsilon) {
    x_axis = project(rotate_vector(normalized_object.value(), {0.0, 1.0, 0.0}));
  }
  x_axis = norm(x_axis) < kVectorEpsilon ? std::array<double, 3U>{1.0, 0.0, 0.0}
                                         : normalize_vector(x_axis);
  auto y_axis = cross(down, x_axis);
  y_axis = norm(y_axis) < kVectorEpsilon ? std::array<double, 3U>{0.0, -1.0, 0.0}
                                         : normalize_vector(y_axis);

  const double m00 = x_axis[0];
  const double m01 = y_axis[0];
  const double m02 = down[0];
  const double m10 = x_axis[1];
  const double m11 = y_axis[1];
  const double m12 = down[1];
  const double m20 = x_axis[2];
  const double m21 = y_axis[2];
  const double m22 = down[2];
  QuaternionDTO result;
  const double trace = m00 + m11 + m22;
  if (trace > 0.0) {
    const double scale = std::sqrt(trace + 1.0) * 2.0;
    result = {(m21 - m12) / scale, (m02 - m20) / scale, (m10 - m01) / scale, 0.25 * scale};
  } else if (m00 > m11 && m00 > m22) {
    const double scale = std::sqrt(1.0 + m00 - m11 - m22) * 2.0;
    result = {0.25 * scale, (m01 + m10) / scale, (m02 + m20) / scale, (m21 - m12) / scale};
  } else if (m11 > m22) {
    const double scale = std::sqrt(1.0 + m11 - m00 - m22) * 2.0;
    result = {(m01 + m10) / scale, 0.25 * scale, (m12 + m21) / scale, (m02 - m20) / scale};
  } else {
    const double scale = std::sqrt(1.0 + m22 - m00 - m11) * 2.0;
    result = {(m02 + m20) / scale, (m12 + m21) / scale, 0.25 * scale, (m10 - m01) / scale};
  }
  return normalized(result);
}

[[nodiscard]] Result<std::vector<double>> axis_values(const double minimum, const double maximum,
                                                      const double step) {
  if (!std::isfinite(minimum) || !std::isfinite(maximum) || !std::isfinite(step) || step <= 0.0) {
    return candidate_error<std::vector<double>>(ErrorReason::pick_candidate_grid_axis_invalid);
  }
  if (minimum > maximum + kVectorEpsilon) {
    return candidate_error<std::vector<double>>(ErrorReason::pick_candidate_grid_axis_reversed);
  }
  if (std::abs(minimum - maximum) <= kVectorEpsilon) {
    return Result<std::vector<double>>::Ok({minimum});
  }
  std::vector<double> values;
  double current = minimum;
  while (current <= maximum + kVectorEpsilon) {
    const double rounded = std::round(current * 1.0e9) / 1.0e9;
    values.push_back(rounded);
    if (values.size() > 1'000'000U || current > std::numeric_limits<double>::max() - step) {
      return candidate_error<std::vector<double>>(ErrorReason::pick_candidate_grid_axis_unbounded);
    }
    current += step;
  }
  if (std::abs(values.back() - maximum) > kVectorEpsilon) {
    values.push_back(maximum);
  }
  return Result<std::vector<double>>::Ok(std::move(values));
}

[[nodiscard]] Result<std::vector<PickCandidateGrid::OffsetSample>> offset_samples(
    const PickOffsetEnvelopeDTO& envelope, const double translation_step_m,
    const double rotation_step_deg, const bool include_rotation,
    const std::size_t maximum_sample_count) {
  std::array<std::vector<double>, 6U> axes;
  for (std::size_t axis = 0U; axis < 3U; ++axis) {
    auto values = axis_values(envelope.position_min_m[axis], envelope.position_max_m[axis],
                              translation_step_m);
    if (!values.ok()) {
      return Result<std::vector<PickCandidateGrid::OffsetSample>>::Err(values.error());
    }
    axes[axis] = std::move(values.value());
  }
  for (std::size_t axis = 0U; axis < 3U; ++axis) {
    if (!include_rotation) {
      axes[axis + 3U] = {0.0};
      continue;
    }
    auto values = axis_values(envelope.orientation_rpy_min_deg[axis],
                              envelope.orientation_rpy_max_deg[axis], rotation_step_deg);
    if (!values.ok()) {
      return Result<std::vector<PickCandidateGrid::OffsetSample>>::Err(values.error());
    }
    axes[axis + 3U] = std::move(values.value());
  }

  std::size_t count = 1U;
  for (const auto& axis : axes) {
    if (axis.empty() || count > std::numeric_limits<std::size_t>::max() / axis.size()) {
      return candidate_error<std::vector<PickCandidateGrid::OffsetSample>>(
          ErrorReason::pick_candidate_grid_size_overflow);
    }
    count *= axis.size();
    if (count > maximum_sample_count) {
      return candidate_error<std::vector<PickCandidateGrid::OffsetSample>>(
          ErrorReason::pick_candidate_count_exceeded);
    }
  }
  std::vector<PickCandidateGrid::OffsetSample> result;
  result.reserve(count);
  for (const double x : axes[0]) {
    for (const double y : axes[1]) {
      for (const double z : axes[2]) {
        for (const double roll : axes[3]) {
          for (const double pitch : axes[4]) {
            for (const double yaw : axes[5]) {
              result.push_back({{x, y, z}, {roll, pitch, yaw}});
            }
          }
        }
      }
    }
  }
  return Result<std::vector<PickCandidateGrid::OffsetSample>>::Ok(std::move(result));
}

[[nodiscard]] double shape_top_z(const SceneObjectSnapshotDTO& object,
                                 const Pose3DTO& object_pose) {
  double top = object_pose.position_m.z_m;
  for (const auto& shape : object.collision_shapes) {
    top = std::max(top, object_pose.position_m.z_m +
                            std::visit(
                                [](const auto& value) {
                                  using Shape = std::remove_cvref_t<decltype(value)>;
                                  if constexpr (std::is_same_v<Shape, BoxShapeDTO>) {
                                    return value.dimensions_m.z_m / 2.0;
                                  } else if constexpr (std::is_same_v<Shape, SphereShapeDTO>) {
                                    return value.radius_m;
                                  } else if constexpr (std::is_same_v<Shape, CylinderShapeDTO>) {
                                    return value.height_m / 2.0;
                                  } else {
                                    return 0.0;
                                  }
                                },
                                shape));
  }
  return top;
}

[[nodiscard]] bool clamp_minimum_z(Pose3DTO& pose, const std::optional<double> minimum) {
  if (!minimum.has_value() || pose.position_m.z_m >= *minimum) {
    return false;
  }
  pose.position_m.z_m = *minimum;
  return true;
}

[[nodiscard]] double trajectory_duration(const MotionPreviewResultDTO& value) {
  return value.trajectory.waypoints.empty() ? 0.0
                                            : value.trajectory.waypoints.back().time_from_start_s;
}

[[nodiscard]] bool start_collision(const ErrorDTO& error) {
  const auto* details = DetailsOf<link::ErrorDetailsPlanningFailureT>(error);
  return details != nullptr && details->failure_stage == "start_state";
}

[[nodiscard]] MotionParticipantIntentDTO* motion_payload(
    OperationIntentDTO& operation) noexcept {
  if (operation.participants.size() != 1U) {
    return nullptr;
  }
  return std::get_if<MotionParticipantIntentDTO>(
      &operation.participants.front().payload);
}

[[nodiscard]] const MotionParticipantIntentDTO* motion_payload(
    const OperationIntentDTO& operation) noexcept {
  if (operation.participants.size() != 1U) {
    return nullptr;
  }
  return std::get_if<MotionParticipantIntentDTO>(
      &operation.participants.front().payload);
}

[[nodiscard]] bool same_program_context(const OperationIntentDTO& left,
                                        const OperationIntentDTO& right) {
  return left.program_revision == right.program_revision &&
         left.program_binding_id == right.program_binding_id &&
         left.program_run_id == right.program_run_id &&
         left.expected_graph_revision == right.expected_graph_revision &&
         left.expected_retained_bundle_id ==
             right.expected_retained_bundle_id &&
         left.expected_scene_revision == right.expected_scene_revision;
}

[[nodiscard]] bool same_motion_participant(
    const OperationIntentDTO& left, const OperationIntentDTO& right) {
  if (left.participants.size() != 1U || right.participants.size() != 1U) {
    return false;
  }
  const auto& lhs = left.participants.front();
  const auto& rhs = right.participants.front();
  const auto* lhs_motion = motion_payload(left);
  const auto* rhs_motion = motion_payload(right);
  return lhs_motion != nullptr && rhs_motion != nullptr &&
         lhs.target == rhs.target &&
         lhs.required_capability_id == rhs.required_capability_id &&
         lhs_motion->base_frame == rhs_motion->base_frame &&
         lhs_motion->tcp_endpoint == rhs_motion->tcp_endpoint;
}

void set_absolute_pose(OperationIntentDTO& operation, const Pose3DTO& pose) {
  auto* request = motion_payload(operation);
  if (request == nullptr) {
    throw TypedError(MakeError(ErrorCode::kInvariantViolation,
                               ErrorReason::pick_candidate_motion_payload_missing));
  }
  request->target_mode = MotionTargetModeDTO::kAbsolute;
  request->target_reference.reset();
  request->offset_reference.reset();
  request->goal_frame_reference.reset();
  request->motion = PoseGoalDTO{pose};
  request->cache_mode = CacheMode::kDisable;
}

void set_absolute_path(OperationIntentDTO& operation,
                       const CartesianPathDTO& path) {
  auto* request = motion_payload(operation);
  if (request == nullptr) {
    throw TypedError(MakeError(ErrorCode::kInvariantViolation,
                               ErrorReason::pick_candidate_motion_payload_missing));
  }
  request->target_mode = MotionTargetModeDTO::kAbsolute;
  request->target_reference.reset();
  request->offset_reference.reset();
  request->goal_frame_reference.reset();
  request->motion = path;
  request->cache_mode = CacheMode::kDisable;
}

[[nodiscard]] PickCandidateStageReportDTO successful_stage(const PickCandidateStageDTO stage,
                                                           const MotionPreviewResultDTO& preview) {
  return {stage, true, std::nullopt, trajectory_duration(preview),
          preview.trajectory.waypoints.size()};
}

[[nodiscard]] PickCandidateStageReportDTO failed_stage(const PickCandidateStageDTO stage,
                                                       ErrorDTO error) {
  return {stage, false, std::move(error), 0.0, 0U};
}

[[nodiscard]] QuaternionDTO unit(const QuaternionDTO& value) {
  const double length = quaternion_norm(value);
  return {value.x / length, value.y / length, value.z / length, value.w / length};
}

[[nodiscard]] Pose3DTO compose(const Pose3DTO& left, const Pose3DTO& right) {
  const auto moved = rotate_vector(
      left.orientation, {right.position_m.x_m, right.position_m.y_m, right.position_m.z_m});
  const auto orientation = unit(multiply_quaternions(left.orientation, right.orientation));
  return {{left.position_m.x_m + moved[0], left.position_m.y_m + moved[1],
           left.position_m.z_m + moved[2]},
          orientation};
}

/// Scale before squaring. Workpiece rotations and approach directions
/// must be nonzero but have no minimum or maximum magnitude (spec 430 §3.2).
template <std::size_t N>
[[nodiscard]] bool scale_direction(std::array<double, N>& components) noexcept {
  double scale = 0.0;
  for (const double value : components) {
    if (!std::isfinite(value)) return false;
    scale = std::max(scale, std::abs(value));
  }
  if (scale == 0.0) return false;
  for (double& value : components) value /= scale;
  return true;
}

[[nodiscard]] Result<QuaternionDTO> model_orientation(const QuaternionDTO& value) {
  std::array<double, 4U> q{value.x, value.y, value.z, value.w};
  if (!scale_direction(q))
    return candidate_error<QuaternionDTO>(ErrorReason::pick_candidate_orientation_invalid);
  return normalized({q[0], q[1], q[2], q[3]});
}

[[nodiscard]] QuaternionDTO conjugate(const QuaternionDTO& value) noexcept {
  return {-value.x, -value.y, -value.z, value.w};
}

[[nodiscard]] QuaternionDTO axis_angle(const std::array<double, 3U>& unit_axis,
                                       const double angle_rad) {
  const double half = angle_rad / 2.0;
  const double s = std::sin(half);
  return {unit_axis[0] * s, unit_axis[1] * s, unit_axis[2] * s, std::cos(half)};
}

/// Roll, pitch, yaw in degrees of a unit quaternion: the inverse of
/// rpy_degrees_to_quaternion (Z-Y-X).
[[nodiscard]] std::array<double, 3U> quaternion_to_rpy_degrees(const QuaternionDTO& q) {
  const double degrees = 180.0 / std::numbers::pi;
  const double sin_pitch = std::clamp(2.0 * (q.w * q.y - q.z * q.x), -1.0, 1.0);
  return {std::atan2(2.0 * (q.w * q.x + q.y * q.z), 1.0 - 2.0 * (q.x * q.x + q.y * q.y)) * degrees,
          std::asin(sin_pitch) * degrees,
          std::atan2(2.0 * (q.w * q.z + q.x * q.y), 1.0 - 2.0 * (q.y * q.y + q.z * q.z)) * degrees};
}

/// Angle in radians between a direction and straight down in the base frame
/// (atan2 form: well conditioned near 0 and 180 degrees).
[[nodiscard]] double tilt_from_down(const std::array<double, 3U>& direction) {
  const std::array<double, 3U> down{0.0, 0.0, -1.0};
  return std::atan2(norm(cross(direction, down)), dot(direction, down));
}

/// The approach frame: the smallest rotation from the base z axis to `back`
/// (the unit direction pointing back along the approach), or a half turn
/// about the base x axis when `back` points straight down.
[[nodiscard]] QuaternionDTO approach_frame(const std::array<double, 3U>& back) {
  // atan2 preserves the tilt even when 1 + back.z rounds to zero.
  const double horizontal = std::hypot(back[0], back[1]);
  if (horizontal < std::numeric_limits<double>::epsilon())
    return back[2] < 0.0 ? QuaternionDTO{1.0, 0.0, 0.0, 0.0} : QuaternionDTO{};
  return axis_angle({-back[1] / horizontal, back[0] / horizontal, 0.0},
                    std::atan2(horizontal, back[2]));
}

/// Roll about `unit_axis` that turns `from` closest to `to` (both in the
/// frame the roll acts in); 0 when either lies along the axis.
[[nodiscard]] double best_roll(const std::array<double, 3U>& unit_axis,
                               const std::array<double, 3U>& from,
                               const std::array<double, 3U>& to) {
  const auto across = [&](const std::array<double, 3U>& value) {
    const double along = dot(value, unit_axis);
    return std::array<double, 3U>{value[0] - along * unit_axis[0],
                                  value[1] - along * unit_axis[1],
                                  value[2] - along * unit_axis[2]};
  };
  const auto source = across(from);
  const auto target = across(to);
  if (norm(source) < kVectorEpsilon || norm(target) < kVectorEpsilon) {
    return 0.0;
  }
  return std::atan2(dot(unit_axis, cross(source, target)), dot(source, target));
}

[[nodiscard]] bool zero_rotation(const std::array<double, 3U>& rpy_deg) noexcept {
  return rpy_deg[0] == 0.0 && rpy_deg[1] == 0.0 && rpy_deg[2] == 0.0;
}

// Level the approach about the chosen station on the symmetry axis. Rotating
// about the part origin instead would move an off-centre grasp along the part.
[[nodiscard]] Pose3DTO level_at_station(const Pose3DTO& pose, const Pose3DTO& part,
                                       const std::array<double, 3U>& axis,
                                       const QuaternionDTO& back_frame) {
  const auto& p = pose.position_m;
  const auto& o = part.position_m;
  const double station = dot({p.x_m - o.x_m, p.y_m - o.y_m, p.z_m - o.z_m}, axis);
  const Pose3DTO pivot{{o.x_m + station * axis[0], o.y_m + station * axis[1],
                        o.z_m + station * axis[2]}, conjugate(back_frame)};
  const auto& c = pivot.position_m;
  return compose(pivot, {{p.x_m - c.x_m, p.y_m - c.y_m, p.z_m - c.z_m}, pose.orientation});
}

/// The grid's grasps, most nearly straight-down approach first (stable, so
/// equal tilts keep grasp, discrete rotation and roll order). Without a
/// grasp model: the one default grasp, the base tool orientation (or the
/// vertical pick) at the object's top, approaching straight down. With one:
/// object pose x symmetry x grasp, each continuous axis sampled
/// `rotation_step_deg` apart from the roll that brings the approach closest
/// to straight down. More than `maximum_grasp_count` grasps is refused
/// before any is built (C3).
[[nodiscard]] Result<std::vector<PickCandidateGrid::GraspSample>> grasp_samples(
    const SceneObjectSnapshotDTO& object, const Pose3DTO& object_pose,
    const PickCandidateSynthesisConfigDTO& config, const PartGraspModelDTO* model,
    const std::size_t maximum_grasp_count) {
  using Samples = std::vector<PickCandidateGrid::GraspSample>;
  const auto& plane = config.vertical_plane;
  if (plane && (!model || model->continuous_axes.size() != 1U))
    return candidate_error<Samples>(ErrorReason::pick_vertical_plane_axis_undefined);
  if (plane && (!std::isfinite(plane->max_roll_deg) || plane->max_roll_deg < 0.0 ||
                plane->max_roll_deg > 180.0 || !std::isfinite(plane->roll_step_deg) ||
                plane->roll_step_deg <= 0.0))
    return candidate_error<Samples>(ErrorReason::pick_candidate_grid_axis_invalid);
  if (model == nullptr) {
    PickCandidateGrid::GraspSample sample;
    sample.tcp_pose_in_base.position_m = {object_pose.position_m.x_m, object_pose.position_m.y_m,
                                          shape_top_z(object, object_pose)};
    if (config.force_vertical_pick) {
      auto vertical = vertical_down_orientation(object_pose.orientation);
      if (!vertical.ok()) {
        return Result<Samples>::Err(vertical.error());
      }
      sample.tcp_pose_in_base.orientation = vertical.value();
      sample.rpy_deg = quaternion_to_rpy_degrees(vertical.value());
    } else {
      sample.rpy_deg = config.base_tool_orientation_rpy_deg;
      sample.tcp_pose_in_base.orientation = rpy_degrees_to_quaternion(sample.rpy_deg);
    }
    return Result<Samples>::Ok(Samples{sample});
  }

  const bool continuous = !model->continuous_axes.empty();
  if (continuous && (!std::isfinite(config.rotation_step_deg) || config.rotation_step_deg <= 0.0)) {
    return candidate_error<Samples>(ErrorReason::pick_candidate_grid_axis_invalid);
  }
  if (model->grasps.empty() || model->discrete_rotations.empty()) {
    return candidate_error<Samples>(ErrorReason::pick_candidate_input_invalid);
  }
  double rolls = continuous ? std::max(1.0, std::ceil(360.0 / config.rotation_step_deg - 1.0e-9))
                                  : 1.0;
  bool straight = false;
  if (plane) {
    // All discrete symmetries of a single continuous axis preserve its
    // line, possibly reversing its sign. A level barrel needs no duplicate.
    const auto axis = rotate_vector(object_pose.orientation, model->continuous_axes.front());
    if (std::hypot(axis[0], axis[1]) < kVectorEpsilon)
      return candidate_error<Samples>(ErrorReason::pick_vertical_plane_axis_undefined);
    straight = plane->include_straight_down && std::abs(axis[2]) >= kVectorEpsilon;
    const double steps = std::floor(std::nextafter(plane->max_roll_deg / plane->roll_step_deg,
                                                  std::numeric_limits<double>::infinity()));
    const bool half_turn = steps * plane->roll_step_deg >= 180.0;
    rolls = 1.0 + 2.0 * steps + (straight ? 1.0 : 0.0) - (half_turn ? 1.0 : 0.0);
  }
  // Bound each factor before conversion or multiplication, including
  // a tiny rotation step whose reciprocal overflows.
  if (rolls > static_cast<double>(maximum_grasp_count) ||
      model->grasps.size() > maximum_grasp_count / model->discrete_rotations.size()) {
    return candidate_error<Samples>(ErrorReason::pick_candidate_count_exceeded);
  }
  const auto roll_count = static_cast<std::size_t>(rolls);
  auto count = model->grasps.size() * model->discrete_rotations.size();
  for (std::size_t i = 0; i < model->continuous_axes.size(); ++i) {
    if (count > maximum_grasp_count / roll_count)
      return candidate_error<Samples>(ErrorReason::pick_candidate_count_exceeded);
    count *= roll_count;
  }
  const auto roll_step = [&](std::size_t k) {
    if (!plane || k == 0U) return static_cast<double>(k);
    const auto j = k - (straight ? 1U : 0U);
    return static_cast<double>((j + 1U) / 2U) * (j % 2U ? -1.0 : 1.0);
  };
  const double step_rad = (plane ? plane->roll_step_deg : config.rotation_step_deg) *
                          (std::numbers::pi / 180.0);
  const std::array<double, 3U> down{0.0, 0.0, -1.0};

  Samples samples;
  if (plane) samples.resize(count);
  else samples.reserve(count);
  std::size_t grasp_index = 0U;
  std::vector<QuaternionDTO> rotations;
  std::vector<QuaternionDTO> next;
  std::vector<QuaternionDTO> discrete_rotations;
  discrete_rotations.reserve(model->discrete_rotations.size());
  for (const auto& rotation : model->discrete_rotations) {
    const auto q = model_orientation(rotation);
    if (!q.ok()) return Result<Samples>::Err(q.error());
    discrete_rotations.push_back(q.value());
  }
  for (const auto& grasp : model->grasps) {
    const auto q = model_orientation(grasp.tcp_pose_in_part.orientation);
    if (!q.ok()) return Result<Samples>::Err(q.error());
    const Pose3DTO grasp_pose{grasp.tcp_pose_in_part.position_m, q.value()};
    auto direction = grasp.approach_direction;
    if (!scale_direction(direction))
      return candidate_error<Samples>(ErrorReason::pick_candidate_input_invalid);
    const auto approach_in_grasp = normalize_vector(direction);
    const auto approach_in_part = rotate_vector(grasp_pose.orientation, approach_in_grasp);
    for (const auto& discrete : discrete_rotations) {
      rotations.assign(1U, discrete);
      for (const auto& axis : model->continuous_axes) {
        next.clear();
        for (const auto& rotation : rotations) {
          const auto down_in_frame = rotate_vector(
              conjugate(multiply_quaternions(object_pose.orientation, rotation)), down);
          if (plane && (norm(cross(axis, down_in_frame)) < kVectorEpsilon ||
                        norm(cross(axis, approach_in_part)) < kVectorEpsilon))
            return candidate_error<Samples>(ErrorReason::pick_vertical_plane_axis_undefined);
          const double anchor = best_roll(axis, approach_in_part, down_in_frame);
          for (std::size_t k = 0U; k < roll_count; ++k) {
            // The straight-down alternative shares the anchor before levelling.
            const double step = roll_step(k);
            next.push_back(unit(multiply_quaternions(
                rotation, axis_angle(axis, anchor + step_rad * step))));
          }
        }
        rotations.swap(next);
      }
      for (std::size_t k = 0; k < rotations.size(); ++k) {
        const auto& symmetry = rotations[k];
        PickCandidateGrid::GraspSample sample;
        sample.tcp_pose_in_base =
            compose(object_pose, compose(Pose3DTO{{}, symmetry}, grasp_pose));
        sample.rpy_deg = quaternion_to_rpy_degrees(sample.tcp_pose_in_base.orientation);
        const auto approach = rotate_vector(sample.tcp_pose_in_base.orientation, approach_in_grasp);
        sample.approach_frame_in_base = approach_frame({-approach[0], -approach[1], -approach[2]});
        if (straight && k == 1U) {
          const auto axis = rotate_vector(object_pose.orientation, model->continuous_axes.front());
          sample.tcp_pose_in_base = level_at_station(sample.tcp_pose_in_base, object_pose, axis,
                                                     sample.approach_frame_in_base);
          sample.rpy_deg = quaternion_to_rpy_degrees(sample.tcp_pose_in_base.orientation);
          sample.approach_frame_in_base = QuaternionDTO{};
        }
        if (plane) {
          sample.direction = PickDirectionDTO{straight && k == 1U, roll_step(k) * plane->roll_step_deg};
          // Angle-major order tries every authored grasp before increasing roll.
          samples[k * (count / roll_count) + grasp_index] = sample;
        } else {
          // Round like the grid axes so equal tilts keep their enumeration order.
          sample.approach_tilt_rad = std::round(tilt_from_down(approach) * 1.0e9) / 1.0e9;
          samples.push_back(sample);
        }
      }
      ++grasp_index;
    }
  }
  if (plane) return Result<Samples>::Ok(std::move(samples));
  std::stable_sort(samples.begin(), samples.end(), [](const auto& left, const auto& right) {
    return left.approach_tilt_rad < right.approach_tilt_rad;
  });
  return Result<Samples>::Ok(std::move(samples));
}

}  // namespace

Result<Pose3DTO> align_vertical_reference(const Pose3DTO& pose,
                                           const VerticalAlignmentDTO& alignment) {
  using Axis = VerticalAlignmentDTO::Axis;
  using Mode = VerticalAlignmentDTO::Mode;
  const auto unit = normalized(pose.orientation);
  if (!unit.ok() || !std::isfinite(alignment.roll_deg) ||
      (alignment.axis != Axis::kX && alignment.axis != Axis::kY) ||
      (alignment.mode != Mode::kSlopeMatched && alignment.mode != Mode::kStraightDown))
    return candidate_error<Pose3DTO>(ErrorReason::motion_reference_invalid);
  constexpr std::array<double, 3U> up{0., 0., 1.};
  constexpr std::array<double, 3U> x{1., 0., 0.}, y{0., 1., 0.};
  const auto& local = alignment.axis == Axis::kX ? x : y;
  const auto axis = rotate_vector(unit.value(), local);
  if (std::hypot(axis[0], axis[1]) < kVectorEpsilon)
    return candidate_error<Pose3DTO>(ErrorReason::motion_reference_axis_upright);
  const auto anchor = best_roll(axis, rotate_vector(unit.value(), up), up);
  Pose3DTO aligned{pose.position_m, multiply_quaternions(axis_angle(axis, anchor), unit.value())};
  if (alignment.mode == Mode::kStraightDown)
    aligned = level_at_station(aligned, pose, axis, approach_frame(rotate_vector(aligned.orientation, up)));
  // Postmultiply in local coordinates so the roll follows the levelled axis.
  aligned.orientation = multiply_quaternions(
      aligned.orientation, axis_angle(local, alignment.roll_deg * (std::numbers::pi / 180.0)));
  return Result<Pose3DTO>::Ok(aligned);
}

PickCandidateGrid::PickCandidateGrid(SceneObjectSnapshotDTO selected_object,
                                     PickCandidateSynthesisConfigDTO config,
                                     CartesianPathDTO descend_path_template,
                                     CartesianPathDTO retreat_path_template,
                                     std::vector<GraspSample> grasps,
                                     std::vector<OffsetSample> pick_offsets,
                                     std::vector<OffsetSample> approach_offsets)
    : selected_object_(std::move(selected_object)),
      config_(std::move(config)),
      descend_path_template_(std::move(descend_path_template)),
      retreat_path_template_(std::move(retreat_path_template)),
      grasps_(std::move(grasps)),
      pick_offsets_(std::move(pick_offsets)),
      approach_offsets_(std::move(approach_offsets)) {}

Result<PickCandidateGrid> PickCandidateGrid::Create(SceneObjectSnapshotDTO selected_object,
                                                    Pose3DTO object_pose_in_motion_base,
                                                    PickCandidateSynthesisConfigDTO config,
                                                    CartesianPathDTO descend_path_template,
                                                    CartesianPathDTO retreat_path_template,
                                                    const PartGraspModelDTO* grasp_model) {
  if (selected_object.scene_resource_id.empty() || selected_object.collision_shapes.empty() ||
      !finite_pose(object_pose_in_motion_base) || config.maximum_candidate_count == 0U ||
      config.maximum_candidate_count > 1'000'000U ||
      (config.min_tcp_z_m.has_value() &&
       (!std::isfinite(*config.min_tcp_z_m) || *config.min_tcp_z_m < 0.0))) {
    return candidate_error<PickCandidateGrid>(ErrorReason::pick_candidate_input_invalid);
  }
  auto object_orientation = normalized(object_pose_in_motion_base.orientation);
  auto pick_basis = normalized(config.pick_offset_basis.resolved_orientation_in_base);
  auto approach_basis = normalized(config.approach_offset_basis.resolved_orientation_in_base);
  if (!object_orientation.ok() || !pick_basis.ok() || !approach_basis.ok()) {
    return candidate_error<PickCandidateGrid>(ErrorReason::pick_candidate_orientation_invalid);
  }
  object_pose_in_motion_base.orientation = object_orientation.value();
  config.pick_offset_basis.resolved_orientation_in_base = pick_basis.value();
  config.approach_offset_basis.resolved_orientation_in_base = approach_basis.value();

  auto pick_offsets = offset_samples(config.pick_offset_envelope, config.translation_step_m,
                                     config.rotation_step_deg, !config.force_vertical_pick,
                                     config.maximum_candidate_count);
  if (!pick_offsets.ok()) {
    return Result<PickCandidateGrid>::Err(pick_offsets.error());
  }
  auto approach_offsets = offset_samples(config.approach_offset_envelope, config.translation_step_m,
                                         config.rotation_step_deg, !config.force_vertical_pick,
                                         config.maximum_candidate_count);
  if (!approach_offsets.ok()) {
    return Result<PickCandidateGrid>::Err(approach_offsets.error());
  }
  if (pick_offsets.value().empty() || approach_offsets.value().empty() ||
      pick_offsets.value().size() >
          config.maximum_candidate_count / approach_offsets.value().size()) {
    return candidate_error<PickCandidateGrid>(ErrorReason::pick_candidate_count_exceeded);
  }
  auto grasps = grasp_samples(
      selected_object, object_pose_in_motion_base, config, grasp_model,
      config.maximum_candidate_count /
          (pick_offsets.value().size() * approach_offsets.value().size()));
  if (!grasps.ok()) {
    return Result<PickCandidateGrid>::Err(grasps.error());
  }
  return Result<PickCandidateGrid>::Ok(PickCandidateGrid(
      std::move(selected_object), std::move(config), std::move(descend_path_template),
      std::move(retreat_path_template), std::move(grasps.value()),
      std::move(pick_offsets.value()), std::move(approach_offsets.value())));
}

std::size_t PickCandidateGrid::size() const noexcept {
  return grasps_.size() * pick_offsets_.size() * approach_offsets_.size();
}

Result<PickPoseCandidateDTO> PickCandidateGrid::candidate(
    const std::size_t zero_based_index) const {
  if (zero_based_index >= size()) {
    return candidate_error<PickPoseCandidateDTO>(ErrorReason::pick_candidate_index_out_of_range);
  }
  const std::size_t offsets = pick_offsets_.size() * approach_offsets_.size();
  const auto& grasp = grasps_[zero_based_index / offsets];
  const std::size_t offset_index = zero_based_index % offsets;
  const auto& pick_offset = pick_offsets_[offset_index / approach_offsets_.size()];
  const auto& approach_offset = approach_offsets_[offset_index % approach_offsets_.size()];

  // Rotation offsets are added to the grasp's roll, pitch and yaw in the
  // base frame (the historical rule); a zero offset keeps the grasp exactly.
  std::array<double, 3U> pick_rpy{};
  for (std::size_t axis = 0U; axis < 3U; ++axis) {
    pick_rpy[axis] = grasp.rpy_deg[axis] + pick_offset.orientation_rpy_deg[axis];
  }
  const QuaternionDTO pick_orientation = zero_rotation(pick_offset.orientation_rpy_deg)
                                             ? grasp.tcp_pose_in_base.orientation
                                             : rpy_degrees_to_quaternion(pick_rpy);
  const auto pick_translation =
      rotate_vector(config_.pick_offset_basis.use_candidate_tcp_orientation
                        ? pick_orientation
                        : config_.pick_offset_basis.resolved_orientation_in_base,
                    pick_offset.position);
  PickPoseCandidateDTO result;
  result.candidate_index = zero_based_index + 1U;
  result.direction = grasp.direction;
  result.pick_pose = {{grasp.tcp_pose_in_base.position_m.x_m + pick_translation[0],
                       grasp.tcp_pose_in_base.position_m.y_m + pick_translation[1],
                       grasp.tcp_pose_in_base.position_m.z_m + pick_translation[2]},
                      pick_orientation};
  result.min_tcp_z_applied = clamp_minimum_z(result.pick_pose, config_.min_tcp_z_m);

  const QuaternionDTO& approach_basis =
      config_.approach_offset_basis.use_candidate_tcp_orientation
          ? result.pick_pose.orientation
          : (config_.approach_offset_basis.use_grasp_approach_frame
                 ? grasp.approach_frame_in_base
                 : config_.approach_offset_basis.resolved_orientation_in_base);
  const auto approach_translation = rotate_vector(approach_basis, approach_offset.position);
  result.approach_pose.position_m = {result.pick_pose.position_m.x_m + approach_translation[0],
                                     result.pick_pose.position_m.y_m + approach_translation[1],
                                     result.pick_pose.position_m.z_m + approach_translation[2]};
  if (zero_rotation(approach_offset.orientation_rpy_deg)) {
    result.approach_pose.orientation = result.pick_pose.orientation;
  } else {
    std::array<double, 3U> approach_rpy{};
    for (std::size_t axis = 0U; axis < 3U; ++axis) {
      approach_rpy[axis] = pick_rpy[axis] + approach_offset.orientation_rpy_deg[axis];
    }
    result.approach_pose.orientation = rpy_degrees_to_quaternion(approach_rpy);
  }
  result.min_tcp_z_applied =
      clamp_minimum_z(result.approach_pose, config_.min_tcp_z_m) || result.min_tcp_z_applied;
  result.retreat_pose = result.approach_pose;
  result.descend_path = descend_path_template_;
  result.descend_path.waypoints = {result.approach_pose, result.pick_pose};
  result.retreat_path = retreat_path_template_;
  result.retreat_path.waypoints = {result.pick_pose, result.retreat_pose};
  result.descend_path.blend_radii_m = {0.0, 0.0};
  result.retreat_path.blend_radii_m = {0.0, 0.0};
  return Result<PickPoseCandidateDTO>::Ok(std::move(result));
}

Result<PickCandidateSearchOutcomeDTO> AddressedPickCandidatePlanner::Search(
    PickCandidatePlanningRequestDTO request, const std::stop_token stop_token) {
  const auto reject = [](const ErrorReason reason) {
    return candidate_error<PickCandidateSearchOutcomeDTO>(reason);
  };
  const auto& predecessor = request.predecessor_projection;
  const auto* attach =
      std::get_if<AttachCarriedObjectRequestDTO>(&request.attach_preview_request.request.operation);
  const auto* approach_motion = motion_payload(request.approach_operation);
  const auto* descend_motion = motion_payload(request.descend_operation);
  const auto* retreat_motion = motion_payload(request.retreat_operation);
  if (request.grid.size() == 0U || request.start_state.joint_names.empty() ||
      !predecessor.projection_binding.valid() || !predecessor.logical_scene ||
      !predecessor.logical_scene->locally_valid() || !predecessor.bundle.world ||
      !predecessor.bundle.policy.has_value() || attach == nullptr ||
      !request.carrier_frame_selector.valid() || request.candidate_lease_scope.empty() ||
      request.attach_preview_request.frame_resolution.has_value() ||
      request.attach_preview_request.request.expected_projection_revision !=
          predecessor.projection_binding.projection_revision ||
      attach->scene_resource_id != request.grid.selected_object_id() ||
      attach->controllable_component_id !=
          request.carrier_frame_selector.controllable_component_id ||
      attach->command_target_id != request.carrier_frame_selector.command_target_id ||
      attach->frame_role_id != request.carrier_frame_selector.frame_role_id ||
      approach_motion == nullptr || descend_motion == nullptr ||
      retreat_motion == nullptr ||
      !same_program_context(request.approach_operation,
                            request.descend_operation) ||
      !same_program_context(request.approach_operation,
                            request.retreat_operation) ||
      !same_motion_participant(request.approach_operation,
                               request.descend_operation) ||
      !same_motion_participant(request.approach_operation,
                               request.retreat_operation) ||
      request.approach_operation.expected_scene_revision !=
          std::optional(predecessor.projection_binding.projection_revision
                            .scene_revision) ||
      !approach_motion->runtime_object_bindings.empty() ||
      descend_motion->runtime_object_bindings.size() > 1U ||
      (descend_motion->runtime_object_bindings.size() == 1U &&
       descend_motion->runtime_object_bindings.front().scene_resource_id !=
           request.grid.selected_object_id()) ||
      !retreat_motion->runtime_object_bindings.empty()) {
    return reject(ErrorReason::pick_candidate_planning_request_invalid);
  }

  PickCandidateSearchOutcomeDTO outcome;
  outcome.reports.reserve(request.grid.size());
  std::optional<PlannedPickCandidateDTO> best;

  for (std::size_t index = 0U; index < request.grid.size(); ++index) {
    if (stop_token.stop_requested()) {
      return Result<PickCandidateSearchOutcomeDTO>::Err(
          MakeError(ErrorCode::kExecutionAborted, ErrorReason::pick_candidate_search_cancelled));
    }
    auto synthesized = request.grid.candidate(index);
    if (!synthesized.ok()) {
      return Result<PickCandidateSearchOutcomeDTO>::Err(synthesized.error());
    }
    ++outcome.attempted_candidate_count;
    outcome.last_attempted_candidate.emplace(std::move(synthesized.value()));
    const auto& candidate = *outcome.last_attempted_candidate;
    PickCandidateReportDTO report{candidate.candidate_index, {}, candidate.direction};
    report.stages.reserve(4U);
    const auto attempt = static_cast<std::uint32_t>(index);

    auto approach_operation = request.approach_operation;
    set_absolute_pose(approach_operation, candidate.approach_pose);
    auto approach = motion_.preview_motion(std::move(approach_operation), predecessor,
                                           request.start_state, attempt, stop_token);
    if (!approach.ok()) {
      const bool invariant = start_collision(approach.error());
      report.stages.push_back(failed_stage(PickCandidateStageDTO::kApproach, approach.error()));
      outcome.reports.push_back(std::move(report));
      if (invariant) {
        outcome.stopped_on_invariant_failure = true;
        break;
      }
      continue;
    }
    report.stages.push_back(successful_stage(PickCandidateStageDTO::kApproach, approach.value()));

    auto descend_operation = request.descend_operation;
    set_absolute_path(descend_operation, candidate.descend_path);
    auto descend = motion_.preview_motion(std::move(descend_operation), predecessor,
                                          approach.value().final_state, attempt, stop_token);
    if (!descend.ok()) {
      report.stages.push_back(failed_stage(PickCandidateStageDTO::kDescend, descend.error()));
      outcome.reports.push_back(std::move(report));
      continue;
    }
    report.stages.push_back(successful_stage(PickCandidateStageDTO::kDescend, descend.value()));

    auto frame = projection_.ResolveCandidateSceneFrame(CandidateSceneFrameResolutionQueryDTO{
        request.carrier_frame_selector, predecessor.projection_binding,
        descend.value().final_controlled_state});
    if (!frame.ok()) {
      report.stages.push_back(failed_stage(PickCandidateStageDTO::kCandidateAttach, frame.error()));
      outcome.reports.push_back(std::move(report));
      outcome.stopped_on_invariant_failure = true;
      return Result<PickCandidateSearchOutcomeDTO>::Ok(std::move(outcome));
    }
    auto candidate_request = request.attach_preview_request;
    candidate_request.frame_resolution = std::move(frame.value());
    auto attached = scene_.PreviewResolvedSceneCandidate(candidate_request, predecessor);
    if (!attached.ok()) {
      report.stages.push_back(
          failed_stage(PickCandidateStageDTO::kCandidateAttach, attached.error()));
      outcome.reports.push_back(std::move(report));
      outcome.stopped_on_invariant_failure = true;
      return Result<PickCandidateSearchOutcomeDTO>::Ok(std::move(outcome));
    }
    auto candidate_projection = projection_.ProjectSceneCandidate(
        attached.value(), predecessor.projection_binding,
        ProjectionLeaseId(request.candidate_lease_scope + "." +
                          std::to_string(candidate.candidate_index)));
    if (!candidate_projection.ok()) {
      report.stages.push_back(
          failed_stage(PickCandidateStageDTO::kCandidateAttach, candidate_projection.error()));
      outcome.reports.push_back(std::move(report));
      outcome.stopped_on_invariant_failure = true;
      return Result<PickCandidateSearchOutcomeDTO>::Ok(std::move(outcome));
    }
    report.stages.push_back({PickCandidateStageDTO::kCandidateAttach, true, std::nullopt, 0.0, 0U});

    candidate_projection.value().preview_tool_position = request.preview_tool_position;
    auto retreat_operation = request.retreat_operation;
    set_absolute_path(retreat_operation, candidate.retreat_path);
    retreat_operation.expected_scene_revision =
        candidate_projection.value().projection_binding.projection_revision.scene_revision;
    auto retreat = motion_.preview_motion(std::move(retreat_operation),
                                          std::move(candidate_projection.value()),
                                          descend.value().final_state, attempt, stop_token);
    if (!retreat.ok()) {
      report.stages.push_back(failed_stage(PickCandidateStageDTO::kRetreat, retreat.error()));
      outcome.reports.push_back(std::move(report));
      continue;
    }
    report.stages.push_back(successful_stage(PickCandidateStageDTO::kRetreat, retreat.value()));

    const double score = trajectory_duration(approach.value()) +
                         trajectory_duration(descend.value()) +
                         trajectory_duration(retreat.value()) +
                         0.01 * static_cast<double>(approach.value().trajectory.waypoints.size() +
                                                    descend.value().trajectory.waypoints.size() +
                                                    retreat.value().trajectory.waypoints.size());
    PlannedPickCandidateDTO planned{candidate,
                                    std::move(approach.value()),
                                    std::move(descend.value()),
                                    std::move(candidate_request.request),
                                    std::move(attached.value()),
                                    std::move(retreat.value()),
                                    score};
    outcome.reports.push_back(std::move(report));
    if (request.grid.search_strategy() == PickCandidateSearchStrategyDTO::kFirstFeasible) {
      outcome.selected = std::move(planned);
      return Result<PickCandidateSearchOutcomeDTO>::Ok(std::move(outcome));
    }
    if (!best.has_value() || planned.planning_score < best->planning_score) {
      best = std::move(planned);
    }
  }
  outcome.selected = std::move(best);
  return Result<PickCandidateSearchOutcomeDTO>::Ok(std::move(outcome));
}

Result<PlacePlanningOutcomeDTO> AddressedPlacePlanner::Plan(PlacePlanningRequestDTO request,
                                                            const std::stop_token stop_token) {
  const auto reject = [](const ErrorReason reason) {
    return candidate_error<PlacePlanningOutcomeDTO>(reason);
  };
  const auto& predecessor = request.predecessor_projection;
  const auto* requested_detach =
      std::get_if<DetachCarriedObjectRequestDTO>(&request.detach_preview_request.request.operation);
  const auto* approach_motion = motion_payload(request.approach_operation);
  const auto* descend_motion = motion_payload(request.descend_operation);
  const auto* retreat_motion = motion_payload(request.retreat_operation);
  if (request.selected_object_id.empty() || request.start_state.joint_names.empty() ||
      !predecessor.projection_binding.valid() || !predecessor.logical_scene ||
      !predecessor.logical_scene->locally_valid() || !predecessor.bundle.world ||
      !predecessor.bundle.policy.has_value() || requested_detach == nullptr ||
      !request.carrier_frame_selector.valid() || request.candidate_lease_scope.empty() ||
      request.detach_preview_request.frame_resolution.has_value() ||
      request.detach_preview_request.request.expected_projection_revision !=
          predecessor.projection_binding.projection_revision ||
      approach_motion == nullptr || descend_motion == nullptr ||
      retreat_motion == nullptr ||
      !same_program_context(request.approach_operation,
                            request.descend_operation) ||
      !same_program_context(request.approach_operation,
                            request.retreat_operation) ||
      !same_motion_participant(request.approach_operation,
                               request.descend_operation) ||
      !same_motion_participant(request.approach_operation,
                               request.retreat_operation) ||
      request.approach_operation.expected_scene_revision !=
          std::optional(predecessor.projection_binding.projection_revision
                            .scene_revision) ||
      !approach_motion->runtime_object_bindings.empty() ||
      !descend_motion->runtime_object_bindings.empty() ||
      !retreat_motion->runtime_object_bindings.empty()) {
    return reject(ErrorReason::place_planning_request_invalid);
  }

  const auto object =
      std::lower_bound(predecessor.logical_scene->objects.begin(),
                       predecessor.logical_scene->objects.end(), request.selected_object_id,
                       [](const SceneObjectSnapshotDTO& candidate, const SceneResourceId& id) {
                         return candidate.scene_resource_id < id;
                       });
  const auto attachment = std::lower_bound(
      predecessor.logical_scene->carried_object_attachments.begin(),
      predecessor.logical_scene->carried_object_attachments.end(),
      requested_detach->carried_object_attachment_id,
      [](const CarriedObjectAttachmentDTO& candidate, const CarriedObjectAttachmentId& id) {
        return candidate.carried_object_attachment_id < id;
      });
  if (object == predecessor.logical_scene->objects.end() ||
      object->scene_resource_id != request.selected_object_id ||
      !std::holds_alternative<CarriedSceneObjectPlacementDTO>(object->placement) ||
      attachment == predecessor.logical_scene->carried_object_attachments.end() ||
      attachment->carried_object_attachment_id != requested_detach->carried_object_attachment_id ||
      attachment->carried_object_attachment_revision !=
          requested_detach->expected_carried_object_attachment_revision ||
      attachment->scene_resource_id != request.selected_object_id ||
      attachment->controllable_component_id !=
          request.carrier_frame_selector.controllable_component_id ||
      attachment->command_target_id != request.carrier_frame_selector.command_target_id ||
      !std::holds_alternative<ComponentSceneFrameRefDTO>(attachment->carrier_frame_ref)) {
    return reject(ErrorReason::place_selected_attachment_mismatch);
  }
  const auto& carrier_frame = std::get<ComponentSceneFrameRefDTO>(attachment->carrier_frame_ref);
  if (carrier_frame.controllable_component_id !=
          request.carrier_frame_selector.controllable_component_id ||
      carrier_frame.frame_role_id != request.carrier_frame_selector.frame_role_id) {
    return reject(ErrorReason::place_selected_carrier_frame_mismatch);
  }

  PickCandidateReportDTO report{1U, {}};
  report.stages.reserve(4U);
  auto approach_operation = request.approach_operation;
  auto descend_operation = request.descend_operation;
  auto retreat_operation = request.retreat_operation;
  const MotionSpecDTO portable_approach = approach_motion->motion;
  const MotionSpecDTO portable_descend = descend_motion->motion;
  const MotionSpecDTO portable_retreat = retreat_motion->motion;
  auto approach = motion_.preview_motion(std::move(approach_operation), predecessor,
                                         request.start_state, 0U, stop_token);
  if (!approach.ok()) {
    report.stages.push_back(failed_stage(PickCandidateStageDTO::kApproach, approach.error()));
    return Result<PlacePlanningOutcomeDTO>::Ok(PlacePlanningOutcomeDTO{
        std::nullopt, std::move(report), start_collision(approach.error())});
  }
  report.stages.push_back(successful_stage(PickCandidateStageDTO::kApproach, approach.value()));

  auto descend = motion_.preview_motion(std::move(descend_operation), predecessor,
                                        approach.value().final_state, 0U, stop_token);
  if (!descend.ok()) {
    report.stages.push_back(failed_stage(PickCandidateStageDTO::kDescend, descend.error()));
    return Result<PlacePlanningOutcomeDTO>::Ok(
        PlacePlanningOutcomeDTO{std::nullopt, std::move(report), false});
  }
  report.stages.push_back(successful_stage(PickCandidateStageDTO::kDescend, descend.value()));

  auto frame = projection_.ResolveCandidateSceneFrame(CandidateSceneFrameResolutionQueryDTO{
      request.carrier_frame_selector, predecessor.projection_binding,
      descend.value().final_controlled_state});
  if (!frame.ok()) {
    report.stages.push_back(failed_stage(PickCandidateStageDTO::kCandidateDetach, frame.error()));
    return Result<PlacePlanningOutcomeDTO>::Ok(
        PlacePlanningOutcomeDTO{std::nullopt, std::move(report), true});
  }
  auto candidate_request = request.detach_preview_request;
  candidate_request.frame_resolution = frame.value();
  auto* candidate_detach =
      std::get_if<DetachCarriedObjectRequestDTO>(&candidate_request.request.operation);
  candidate_detach->pose = attachment->pose_in_carrier_frame;
  candidate_detach->frame_ref =
      ToSceneTransactionFrameRef(attachment->carrier_frame_ref);
  auto detached = scene_.PreviewResolvedSceneCandidate(candidate_request, predecessor);
  if (!detached.ok()) {
    report.stages.push_back(
        failed_stage(PickCandidateStageDTO::kCandidateDetach, detached.error()));
    return Result<PlacePlanningOutcomeDTO>::Ok(
        PlacePlanningOutcomeDTO{std::nullopt, std::move(report), true});
  }
  auto candidate_projection =
      projection_.ProjectSceneCandidate(detached.value(), predecessor.projection_binding,
                                        ProjectionLeaseId(request.candidate_lease_scope + ".1"));
  if (!candidate_projection.ok()) {
    report.stages.push_back(
        failed_stage(PickCandidateStageDTO::kCandidateDetach, candidate_projection.error()));
    return Result<PlacePlanningOutcomeDTO>::Ok(
        PlacePlanningOutcomeDTO{std::nullopt, std::move(report), true});
  }
  report.stages.push_back({PickCandidateStageDTO::kCandidateDetach, true, std::nullopt, 0.0, 0U});

  retreat_operation.expected_scene_revision =
      candidate_projection.value().projection_binding.projection_revision.scene_revision;
  candidate_projection.value().preview_tool_position = request.preview_tool_position;
  auto retreat = motion_.preview_motion(std::move(retreat_operation),
                                        std::move(candidate_projection.value()),
                                        descend.value().final_state, 0U, stop_token);
  if (!retreat.ok()) {
    report.stages.push_back(failed_stage(PickCandidateStageDTO::kRetreat, retreat.error()));
    return Result<PlacePlanningOutcomeDTO>::Ok(
        PlacePlanningOutcomeDTO{std::nullopt, std::move(report), false});
  }
  report.stages.push_back(successful_stage(PickCandidateStageDTO::kRetreat, retreat.value()));
  auto selected =
      PlannedPlaceDTO{portable_approach,                 portable_descend,
                      portable_retreat,                  std::move(approach.value()),
                      std::move(descend.value()),         std::move(candidate_request.request),
                      std::move(detached.value()),        std::move(retreat.value())};
  return Result<PlacePlanningOutcomeDTO>::Ok(PlacePlanningOutcomeDTO{
      std::optional<PlannedPlaceDTO>{std::move(selected)}, std::move(report), false});
}

}  // namespace manyforge::core
