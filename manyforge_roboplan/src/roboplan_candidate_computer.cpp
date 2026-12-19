#include <manyforge_roboplan/roboplan_candidate_computer.hpp>

#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_core/trajectory/trajectory_sampler.hpp>
#include <manyforge_core/trajectory/trajectory_splice.hpp>
#include <manyforge_roboplan/cartesian_planning_contract.hpp>
#include <manyforge_roboplan/detail/cartesian_path_densification.hpp>
#include <manyforge_roboplan/detail/cartesian_trajectory_contract.hpp>
#include <manyforge_roboplan/roboplan_planner_options.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <numbers>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <variant>

#include <Eigen/Core>
#include <Eigen/Geometry>
#include <roboplan/core/path_utils.hpp>
#include <roboplan/core/types.hpp>
#include <roboplan_cartesian_planning/cartesian_path_planner.hpp>
#include <roboplan_rrt/rrt.hpp>
#include <roboplan_simple_ik/simple_ik.hpp>
#include <roboplan_toppra/linear_blend_path.hpp>
#include <roboplan_toppra/toppra.hpp>
#include <toppra/algorithm/toppra.hpp>
#include <toppra/constraint.hpp>
#include <toppra/parametrizer/const_accel.hpp>

namespace manyforge::roboplan_backend {
namespace {

using core::ErrorDTO;

constexpr double kNominalScalingHeadroom = 0.20;

template <typename Value>
[[nodiscard]] core::Result<Value> fail(ErrorDTO error) {
  return core::Result<Value>::Err(std::move(error));
}

[[nodiscard]] bool finite(double value) noexcept {
  return std::isfinite(value);
}

[[nodiscard]] bool finite_positive(double value) noexcept {
  return finite(value) && value > 0.0;
}

[[nodiscard]] bool finite_nonnegative(double value) noexcept {
  return finite(value) && value >= 0.0;
}

[[nodiscard]] bool valid_scale_evidence(const core::TrajectoryRuntimeScaleBoundsDTO &bounds) {
  return finite_positive(bounds.max_rate_per_s) &&
         finite_positive(bounds.max_rate_change_per_s2) &&
         finite(bounds.max_stop_path_rate) &&
         bounds.max_stop_path_rate >= 1.0 &&
         (!bounds.nominal_time_multiplier ||
          (finite(*bounds.nominal_time_multiplier) &&
           *bounds.nominal_time_multiplier >= 1.0));
}

[[nodiscard]] bool equivalent_span(double original, double delivered) {
  return finite_positive(original) && finite_positive(delivered) &&
         std::abs(original - delivered) <=
             std::min(1e-9, std::sqrt(std::numeric_limits<double>::epsilon()) *
                                original);
}


/// The colliding pair of an already-failed state check (planning_failure).
[[nodiscard]] link::ErrorDetailsPlanningFailureT
collision_failure_details(const roboplan::Scene &scene,
                          const Eigen::VectorXd &positions,
                          std::string failure_stage) {
  const bool start_state = failure_stage == "start_state";
  link::ErrorDetailsPlanningFailureT details;
  details.failure_stage = std::move(failure_stage);
  // RoboPlan's production broadphase query stops at the first collision but
  // does not populate Scene::getCollisionData().collisionResults. Recompute
  // distances only on this already-failed path so the diagnostic can name the
  // exact pair without slowing successful planning or changing admission.
  scene.computeCollisionDistances(positions);
  const auto &model = scene.getCollisionModel();
  const auto &data = scene.getCollisionData();
  const auto pair_count =
      std::min(model.collisionPairs.size(), data.collisionResults.size());
  // Pairs the request's contact rules deactivated keep stale results.
  for (std::size_t index = 0U; !start_state && index < pair_count; ++index) {
    if (!data.activeCollisionPairs[index] ||
        !data.collisionResults[index].isCollision()) {
      continue;
    }
    const auto &pair = model.collisionPairs[index];
    if (pair.first < model.geometryObjects.size() &&
        pair.second < model.geometryObjects.size()) {
      details.collision_body_a = model.geometryObjects[pair.first].name;
      details.collision_body_b = model.geometryObjects[pair.second].name;
    }
    return details;
  }
  const auto distance_count =
      std::min(model.collisionPairs.size(), data.distanceResults.size());
  // A real contact first; otherwise a pair closer than its collision
  // clearance (the scene's per-pair security margin), reported as
  // `classification: clearance`.
  for (const bool clearance : {false, true}) {
    for (std::size_t index = 0U; index < distance_count; ++index) {
      if (!data.activeCollisionPairs[index]) continue;
      const auto distance = data.distanceResults[index].min_distance;
      const double margin = index < data.collisionRequests.size()
                                ? data.collisionRequests[index].security_margin
                                : 0.0;
      if (!std::isfinite(distance) ||
          (clearance ? !(distance > 0.0 && distance < margin) : distance > 0.0)) {
        continue;
      }
      const auto &pair = model.collisionPairs[index];
      if (pair.first < model.geometryObjects.size() &&
          pair.second < model.geometryObjects.size()) {
        details.collision_body_a = model.geometryObjects[pair.first].name;
        details.collision_body_b = model.geometryObjects[pair.second].name;
        details.collision_signed_distance_m = std::to_string(distance);
      }
      if (clearance) {
        details.classification = "clearance";
        details.collision_clearance_m = std::to_string(margin);
      }
      return details;
    }
  }
  return details;
}

template <typename Value>
[[nodiscard]] bool unique_nonempty(const std::vector<Value> &values) {
  return !values.empty() &&
         std::set<Value>(values.begin(), values.end()).size() == values.size();
}

[[nodiscard]] bool
unique_nonempty_strings(const std::vector<std::string> &values) {
  return !values.empty() &&
         std::all_of(values.begin(), values.end(),
                     [](const std::string &value) { return !value.empty(); }) &&
         std::set<std::string>(values.begin(), values.end()).size() ==
             values.size();
}

[[nodiscard]] Eigen::VectorXd eigen_vector(const std::vector<double> &values) {
  return Eigen::Map<const Eigen::VectorXd>(
      values.data(), static_cast<Eigen::Index>(values.size()));
}

[[nodiscard]] std::vector<double>
standard_vector(const Eigen::VectorXd &values) {
  return {values.data(), values.data() + values.size()};
}

[[nodiscard]] Eigen::Matrix4d native_pose(const core::Pose3DTO &pose) {
  Eigen::Quaterniond orientation(pose.orientation.w, pose.orientation.x,
                                 pose.orientation.y, pose.orientation.z);
  const double scale = orientation.coeffs().cwiseAbs().maxCoeff();
  orientation.coeffs() /= scale;
  orientation.normalize();
  Eigen::Matrix4d transform = Eigen::Matrix4d::Identity();
  transform.block<3, 3>(0, 0) = orientation.normalized().toRotationMatrix();
  transform(0, 3) = pose.position_m.x_m;
  transform(1, 3) = pose.position_m.y_m;
  transform(2, 3) = pose.position_m.z_m;
  return transform;
}

[[nodiscard]] core::Pose3DTO portable_pose(const Eigen::Matrix4d &pose) {
  const Eigen::Quaterniond orientation(Eigen::Matrix3d(pose.block<3, 3>(0, 0)));
  return core::Pose3DTO{
      core::Vector3DTO{pose(0, 3), pose(1, 3), pose(2, 3)},
      core::QuaternionDTO{orientation.x(), orientation.y(), orientation.z(),
                          orientation.w()}};
}

[[nodiscard]] bool valid_pose(const core::Pose3DTO &pose) noexcept {
  const auto &q = pose.orientation;
  const double scale =
      std::max({std::abs(q.x), std::abs(q.y), std::abs(q.z), std::abs(q.w)});
  const double scaled_norm =
      scale > 0.0 && finite(scale)
          ? std::hypot(std::hypot(q.x / scale, q.y / scale),
                       std::hypot(q.z / scale, q.w / scale))
          : 0.0;
  return finite(pose.position_m.x_m) && finite(pose.position_m.y_m) &&
         finite(pose.position_m.z_m) && finite(q.x) && finite(q.y) &&
         finite(q.z) && finite(q.w) && finite_positive(scale) &&
         finite_positive(scaled_norm);
}

[[nodiscard]] std::optional<ErrorDTO>
control_error(const RoboPlanCandidateControl &control, std::string stage) {
  if (control.cancellation_requested && control.cancellation_requested()) {
    link::ErrorDetailsPlanningFailureT details;
    details.failure_stage = std::move(stage);
    return core::MakeError("planning_failed",
                           core::ErrorReason::planning_cancelled_by_interrupt,
                           std::move(details));
  }
  if (control.deadline_expired && control.deadline_expired()) {
    link::ErrorDetailsPlanningJobT details;
    details.failure_stage = std::move(stage);
    return core::MakeError("planning_timeout",
                           core::ErrorReason::planning_timeout,
                           std::move(details));
  }
  return std::nullopt;
}

void log_moving_phase(const RoboPlanCandidateRequestDTO &input,
                      const char *phase,
                      std::chrono::steady_clock::time_point started) noexcept {
  if (!input.moving_replacement)
    return;
  const auto &moving = *input.moving_replacement;
  const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::steady_clock::now() - started)
                           .count();
  const auto remaining = [&](double seconds) {
    return static_cast<long long>(seconds * 1e9) -
           static_cast<long long>(elapsed);
  };
  char line[768];
  const int size = std::snprintf(
      line, sizeof(line),
      "manyforge_moving_candidate_phase pid=%ld source_goal=%llu/%u "
      "generation=%u phase=%s elapsed_ns=%lld suffix_remaining_ns=%lld "
      "preparation_remaining_ns=%lld\n",
      static_cast<long>(::getpid()),
      static_cast<unsigned long long>(moving.source_goal.operation_id.value()),
      moving.source_goal.ordinal, moving.source_goal.generation,
      phase, static_cast<long long>(elapsed),
      moving.remaining_planning_budget_s
          ? remaining(*moving.remaining_planning_budget_s)
          : -1LL,
      remaining(moving.remaining_preparation_budget_s));
  if (size > 0) {
    // Best effort, one bounded write; diagnostics never retry or alter outcome.
    const auto written = ::write(STDERR_FILENO, line,
        std::min(static_cast<std::size_t>(size), sizeof(line) - 1U));
    static_cast<void>(written);
  }
}

[[nodiscard]] std::uint32_t
effective_seed(std::uint32_t base_seed, std::uint32_t attempt_index) noexcept {
  if (attempt_index == 0U) {
    return base_seed;
  }
  std::uint64_t value =
      (static_cast<std::uint64_t>(base_seed) << 32U) | attempt_index;
  value += 0x9e3779b97f4a7c15ULL;
  value = (value ^ (value >> 30U)) * 0xbf58476d1ce4e5b9ULL;
  value = (value ^ (value >> 27U)) * 0x94d049bb133111ebULL;
  value ^= value >> 31U;
  return static_cast<std::uint32_t>(value ^ (value >> 32U));
}

void anchor_trajectory_endpoints(roboplan::JointTrajectory &trajectory,
                                 const Eigen::VectorXd &start_positions,
                                 const Eigen::VectorXd &goal_positions) {
  if (trajectory.positions.empty()) {
    return;
  }
  if (trajectory.positions.front().size() == start_positions.size()) {
    trajectory.positions.front() = start_positions;
  }
  if (!trajectory.times.empty()) {
    trajectory.times.front() = 0.0;
  }
  if (!trajectory.velocities.empty()) {
    trajectory.velocities.front().setZero();
  }
  if (!trajectory.accelerations.empty()) {
    trajectory.accelerations.front().setZero();
  }
  if (trajectory.positions.size() > 1U) {
    if (trajectory.positions.back().size() == goal_positions.size()) {
      trajectory.positions.back() = goal_positions;
    }
    if (trajectory.velocities.size() == trajectory.positions.size()) {
      trajectory.velocities.back().setZero();
    }
    if (trajectory.accelerations.size() == trajectory.positions.size()) {
      trajectory.accelerations.back().setZero();
    }
  }
}

[[nodiscard]] core::Result<core::TrajectoryDTO>
portable_trajectory(const roboplan::JointTrajectory &native,
                    const RoboPlanCandidateBindingDTO &binding,
                    std::size_t maximum_samples,
                    core::TrajectoryRuntimeScaleBoundsDTO scale_bounds) {
  const std::size_t sample_count = native.positions.size();
  if (native.joint_names != binding.compiled_joint_names ||
      native.times.size() != sample_count || sample_count < 2U ||
      sample_count > maximum_samples ||
      (!native.velocities.empty() &&
       native.velocities.size() != sample_count) ||
      (!native.accelerations.empty() &&
       native.accelerations.size() != sample_count)) {
    link::ErrorDetailsPlanningFailureT details;
    details.sample_count = static_cast<std::int64_t>(sample_count);
    return fail<core::TrajectoryDTO>(core::MakeError(
        "planning_failed", core::ErrorReason::native_trajectory_shape_invalid,
        std::move(details)));
  }

  core::TrajectoryDTO result;
  result.resources = binding.resources;
  result.joint_names = binding.compiled_joint_names;
  result.runtime_scale_bounds = scale_bounds;
  result.waypoints.reserve(sample_count);
  double previous_time = -1.0;
  for (std::size_t index = 0U; index < sample_count; ++index) {
    const bool dimensions_valid =
        native.positions[index].size() ==
            static_cast<Eigen::Index>(binding.resources.size()) &&
        (native.velocities.empty() ||
         native.velocities[index].size() ==
             static_cast<Eigen::Index>(binding.resources.size())) &&
        (native.accelerations.empty() ||
         native.accelerations[index].size() ==
             static_cast<Eigen::Index>(binding.resources.size()));
    const bool finite_values =
        native.positions[index].allFinite() &&
        (native.velocities.empty() || native.velocities[index].allFinite()) &&
        (native.accelerations.empty() ||
         native.accelerations[index].allFinite());
    const double time = native.times[index];
    if (!dimensions_valid || !finite_values || !finite(time) || time < 0.0 ||
        (index > 0U && time <= previous_time)) {
      link::ErrorDetailsPlanningFailureT details;
      details.sample_index = static_cast<std::int64_t>(index);
      return fail<core::TrajectoryDTO>(core::MakeError(
          "planning_failed", core::ErrorReason::native_trajectory_sample_invalid,
          std::move(details)));
    }
    core::TrajectoryWaypointDTO waypoint;
    waypoint.time_from_start_s = time;
    waypoint.positions_rad = standard_vector(native.positions[index]);
    if (!native.velocities.empty()) {
      waypoint.velocities_rad_s = standard_vector(native.velocities[index]);
    }
    if (!native.accelerations.empty()) {
      waypoint.accelerations_rad_s2 =
          standard_vector(native.accelerations[index]);
    }
    result.waypoints.push_back(std::move(waypoint));
    previous_time = time;
  }
  return core::Result<core::TrajectoryDTO>::Ok(std::move(result));
}

[[nodiscard]] bool frame_exists(const roboplan::Scene &scene,
                                const core::ResolvedFrameDTO &frame) {
  return scene.getFrameId(core::compiled_frame_name(frame)).has_value();
}

[[nodiscard]] bool frame_identity_valid(const core::ResolvedFrameDTO &frame) {
  if (core::compiled_frame_name(frame).empty()) {
    return false;
  }
  if (const auto *cell = std::get_if<core::ResolvedCellFrameDTO>(&frame)) {
    return !cell->cell_id.empty();
  }
  if (const auto *component =
          std::get_if<core::ResolvedComponentModelFrameDTO>(&frame)) {
    return !component->controllable_component_id.empty() &&
           !component->model_instance_id.empty() &&
           !component->frame_role_id.empty() &&
           !component->model_revision.empty();
  }
  const auto &passive = std::get<core::ResolvedPassiveModelFrameDTO>(frame);
  return !passive.model_instance_id.empty() && !passive.frame_role_id.empty() &&
         !passive.model_revision.empty();
}

[[nodiscard]] bool
contains_frame(const std::vector<core::ResolvedFrameDTO> &frames,
               const core::ResolvedFrameDTO &frame) {
  return std::count(frames.begin(), frames.end(), frame) == 1;
}

[[nodiscard]] bool
unique_frames(const std::vector<core::ResolvedFrameDTO> &frames) {
  if (frames.empty() || frames.size() > 4096U) {
    return false;
  }
  for (std::size_t index = 0U; index < frames.size(); ++index) {
    if (!frame_identity_valid(frames[index]) ||
        std::count(frames.begin(), frames.end(), frames[index]) != 1) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] core::Result<void>
validate_binding(const roboplan::Scene &scene,
                 const RoboPlanCandidateBindingDTO &binding,
                 const RoboPlanCandidateComputerConfig &config) {
  if (binding.controllable_component_id.empty() ||
      binding.command_target_id.empty() || binding.model_instance_id.empty() ||
      binding.model_revision.empty() || binding.compiled_group_name.empty() ||
      !unique_nonempty(binding.resources) ||
      !unique_nonempty_strings(binding.compiled_joint_names) ||
      binding.resources.size() != binding.compiled_joint_names.size() ||
      !unique_frames(binding.permitted_frames) ||
      !std::all_of(
          binding.permitted_frames.begin(), binding.permitted_frames.end(),
          [&](const auto &frame) { return frame_exists(scene, frame); }) ||
      config.maximum_trajectory_samples < 2U ||
      config.maximum_trajectory_samples > 1'000'000U ||
      !finite_positive(config.trajectory_sample_period_s) ||
      !core::valid_planner_settings(config.planner_defaults())) {
    return core::Result<void>::Err(
        core::MakeError("invalid_request", core::ErrorReason::native_candidate_binding_invalid));
  }
  const auto group = scene.getJointGroupInfo(binding.compiled_group_name);
  if (!group.has_value() ||
      group->joint_names != binding.compiled_joint_names ||
      group->nq_collapsed != binding.compiled_joint_names.size()) {
    return core::Result<void>::Err(core::MakeError(
        "invalid_request", core::ErrorReason::native_candidate_group_mismatch));
  }
  return core::Result<void>::Ok();
}

[[nodiscard]] core::Result<void>
validate_request_binding(const RoboPlanCandidateBindingDTO &binding,
                         const RoboPlanCandidateRequestDTO &request) {
  if (request.controllable_component_id != binding.controllable_component_id ||
      request.command_target_id != binding.command_target_id ||
      request.model_instance_id != binding.model_instance_id ||
      request.model_revision != binding.model_revision ||
      request.resources != binding.resources ||
      !contains_frame(binding.permitted_frames, request.base_frame) ||
      !contains_frame(binding.permitted_frames, request.tcp_frame)) {
    return core::Result<void>::Err(
        core::MakeError(
            "invalid_request",
            core::ErrorReason::native_candidate_request_binding_mismatch));
  }
  const auto state_validation =
      core::validate_controlled_state(request.start_state);
  if (!state_validation.ok()) {
    return core::Result<void>::Err(state_validation.error());
  }
  if (request.start_state.controllable_component_id !=
          binding.controllable_component_id ||
      request.start_state.command_target_id != binding.command_target_id ||
      request.start_state.resources != binding.resources ||
      request.start_state.joint_names != binding.compiled_joint_names) {
    return core::Result<void>::Err(core::MakeError(
        "start_state_mismatch", core::ErrorReason::native_candidate_start_state_binding_mismatch));
  }
  const auto &speed = request.speed_profile;
  const auto &tolerances = request.tolerances;
  if (!finite_positive(request.planning_timeout_s) ||
      !finite_positive(speed.velocity_scale) || speed.velocity_scale > 1.0 ||
      !finite_positive(speed.acceleration_scale) ||
      speed.acceleration_scale > 1.0 ||
      (speed.max_tcp_linear_speed_mps.has_value() &&
       !finite_positive(*speed.max_tcp_linear_speed_mps)) ||
      !finite_nonnegative(tolerances.joint_position_tol_rad) ||
      !finite_nonnegative(tolerances.translation_tol_m) ||
      !finite_nonnegative(tolerances.rotation_tol_rad) ||
      !core::valid_planner_override(request.planner)) {
    return core::Result<void>::Err(core::MakeError(
        "invalid_request", core::ErrorReason::native_candidate_request_numeric_invalid));
  }
  return core::Result<void>::Ok();
}

struct ResolvedDynamicsCaps final {
  core::PerJointDynamicsLimitsDTO portable_by_joint;
};

[[nodiscard]] core::Result<ResolvedDynamicsCaps>
resolve_dynamics_caps(const RoboPlanCandidateBindingDTO &binding,
                      const core::PerResourceDynamicsLimitsDTO &requested) {
  ResolvedDynamicsCaps result;
  std::optional<std::size_t> previous_index;
  for (const auto &entry : requested) {
    const auto resource = std::find(binding.resources.begin(),
                                    binding.resources.end(), entry.resource_id);
    if (resource == binding.resources.end()) {
      link::ErrorDetailsCartesianPathT details;
      details.resource_id = entry.resource_id.value();
      return fail<ResolvedDynamicsCaps>(core::MakeError(
          "unsupported_capability",
          core::ErrorReason::unsupported_joint_dynamics_limit,
          std::move(details)));
    }
    const auto index = static_cast<std::size_t>(
        std::distance(binding.resources.begin(), resource));
    if (entry.compiled_joint_name != binding.compiled_joint_names[index] ||
        (previous_index.has_value() && index <= *previous_index)) {
      link::ErrorDetailsInvalidRequestT details;
      details.resource_id = entry.resource_id.value();
      details.compiled_joint_name = entry.compiled_joint_name;
      return fail<ResolvedDynamicsCaps>(core::MakeError(
          "invalid_request", core::ErrorReason::invalid_joint_dynamics_limit,
          std::move(details)));
    }
    previous_index = index;
    const auto &limit = entry.limit;
    const auto malformed = [](const std::optional<double> &value) {
      return value.has_value() && !finite_positive(*value);
    };
    if (malformed(limit.max_velocity_rad_s) ||
        malformed(limit.max_acceleration_rad_s2) ||
        malformed(limit.max_jerk_rad_s3)) {
      link::ErrorDetailsInvalidRequestT details;
      details.resource_id = entry.resource_id.value();
      details.compiled_joint_name = entry.compiled_joint_name;
      return fail<ResolvedDynamicsCaps>(core::MakeError(
          "invalid_request", core::ErrorReason::invalid_joint_dynamics_limit,
          std::move(details)));
    }
    result.portable_by_joint.emplace(entry.compiled_joint_name, limit);
  }
  return core::Result<ResolvedDynamicsCaps>::Ok(std::move(result));
}

[[nodiscard]] double rotation_distance(const Eigen::Matrix3d &lhs,
                                       const Eigen::Matrix3d &rhs) {
  Eigen::Quaterniond relative(lhs.transpose() * rhs);
  relative.normalize();
  return 2.0 * std::acos(std::clamp(std::abs(relative.w()), 0.0, 1.0));
}

void normalize_ik_goal_for_limits(const std::shared_ptr<roboplan::Scene> &scene,
                                  std::string_view group_name,
                                  const Eigen::VectorXd &start,
                                  Eigen::VectorXd &goal) {
  const auto limits =
      scene->getPositionLimitVectors(std::string(group_name), false);
  if (!limits.has_value() || limits->first.size() != goal.size() ||
      limits->second.size() != goal.size() || start.size() != goal.size()) {
    return;
  }
  constexpr long double kTwoPi = 2.0L * 3.141592653589793238462643383279502884L;
  constexpr double kLimitTolerance = 1.0e-6;
  for (Eigen::Index index = 0; index < goal.size(); ++index) {
    const double lower = limits->first[index];
    const double upper = limits->second[index];
    const double value = goal[index];
    if (!finite(lower) || !finite(upper) || !finite(value) ||
        !finite(start[index]) || lower >= upper ||
        upper - lower < kTwoPi - kLimitTolerance) {
      continue;
    }
    const long double first =
        std::ceil((static_cast<long double>(lower) - value) / kTwoPi);
    const long double last =
        std::floor((static_cast<long double>(upper) - value) / kTwoPi);
    if (!std::isfinite(first) || !std::isfinite(last) || first > last) {
      continue;
    }
    const long double ideal =
        std::round((static_cast<long double>(start[index]) - value) / kTwoPi);
    const long double turn = std::clamp(ideal, first, last);
    const long double candidate =
        static_cast<long double>(value) + turn * kTwoPi;
    if (!std::isfinite(candidate) ||
        candidate < static_cast<long double>(lower) - kLimitTolerance ||
        candidate > static_cast<long double>(upper) + kLimitTolerance ||
        candidate < std::numeric_limits<double>::lowest() ||
        candidate > std::numeric_limits<double>::max()) {
      continue;
    }
    goal[index] = static_cast<double>(candidate);
  }
}

} // namespace

namespace detail {
namespace {

// Rotation vector (world frame) taking `from` to `to` along the shorter way.
[[nodiscard]] Eigen::Vector3d rotation_vector(const Eigen::Quaterniond &from,
                                              const Eigen::Quaterniond &to) {
  Eigen::Quaterniond relative = to * from.conjugate();
  if (relative.w() < 0.0) {
    relative.coeffs() *= -1.0;
  }
  const Eigen::AngleAxisd angle_axis(relative.normalized());
  return angle_axis.angle() * angle_axis.axis();
}

[[nodiscard]] Eigen::Quaterniond rotated(const Eigen::Vector3d &rotation,
                                         const Eigen::Quaterniond &base) {
  const double angle = rotation.norm();
  if (angle == 0.0) {
    return base;
  }
  return (Eigen::Quaterniond(Eigen::AngleAxisd(angle, rotation / angle)) * base)
      .normalized();
}

[[nodiscard]] Eigen::Matrix4d pose_of(const Eigen::Vector3d &position,
                                      const Eigen::Quaterniond &orientation) {
  Eigen::Matrix4d pose = Eigen::Matrix4d::Identity();
  pose.block<3, 3>(0, 0) = orientation.toRotationMatrix();
  pose.block<3, 1>(0, 3) = position;
  return pose;
}

// One rounded corner: the arc tangent to both segments at `distance` from the
// waypoint. `rotation_in`/`rotation_out` are the adjacent segments' rotation
// per metre (world rotation vectors).
struct CornerArc final {
  double distance{};
  double turn{};
  double radius{};
  Eigen::Vector3d center;
  Eigen::Vector3d inward;
  Eigen::Vector3d direction_in;
  Eigen::Vector3d rotation_in;
  Eigen::Vector3d rotation_out;
  Eigen::Quaterniond orientation;
  std::size_t steps{};

  [[nodiscard]] Eigen::Matrix4d at(double fraction) const {
    const double angle = fraction * turn;
    const Eigen::Vector3d position =
        center + radius * (-inward * std::cos(angle) +
                           direction_in * std::sin(angle));
    // Cubic Hermite in rotation-vector space about the waypoint orientation:
    // ends match the segments' orientation, slopes their rotation per metre.
    const double length = radius * turn;
    const double u = fraction, u2 = u * u, u3 = u2 * u;
    const Eigen::Vector3d rotation =
        (2.0 * u3 - 3.0 * u2 + 1.0) * (-distance * rotation_in) +
        (u3 - 2.0 * u2 + u) * (length * rotation_in) +
        (-2.0 * u3 + 3.0 * u2) * (distance * rotation_out) +
        (u3 - u2) * (length * rotation_out);
    return pose_of(position, rotated(rotation, orientation));
  }
};

} // namespace

core::Result<DensifiedCartesianPath>
densify_cartesian_path(const core::CartesianPathDTO &path,
                       const RoboPlanCandidateControl &control) {
  constexpr std::size_t kMaximumInputWaypoints = 4096U;
  constexpr std::size_t kMaximumDensifiedWaypoints = 100'000U;
  constexpr std::size_t kControlStride = 64U;
  // Below this a waypoint is collinear (no corner); above pi minus it the
  // path reverses and no arc can round it.
  constexpr double kMinimumTurnRad = 1e-6;
  constexpr double kMinimumLengthM = 1e-9;
  const auto invalid_radius = [](double radius) {
    return !std::isfinite(radius) || radius < 0.0;
  };
  if (path.waypoints.size() < 2U ||
      path.waypoints.size() > kMaximumInputWaypoints ||
      !finite_positive(path.max_translation_step_m) ||
      !finite_positive(path.max_rotation_step_rad) ||
      path.fallback_policy != core::CartesianFallbackPolicyDTO::kFailClosed ||
      !finite_positive(path.max_angular_speed_rad_s) ||
      !finite_positive(path.max_linear_acceleration_mps2) ||
      !finite_positive(path.max_angular_acceleration_rad_s2) ||
      (!path.blend_radii_m.empty() &&
       path.blend_radii_m.size() != path.waypoints.size()) ||
      std::any_of(path.blend_radii_m.begin(), path.blend_radii_m.end(),
                  invalid_radius)) {
    return fail<DensifiedCartesianPath>(core::MakeError(
        "invalid_request", core::ErrorReason::cartesian_request_invalid));
  }

  const std::size_t count = path.waypoints.size();
  std::vector<Eigen::Vector3d> positions;
  std::vector<Eigen::Quaterniond> orientations;
  positions.reserve(count);
  orientations.reserve(count);
  for (std::size_t index = 0U; index < count; ++index) {
    if (index % kControlStride == 0U) {
      if (auto error = control_error(control, "cartesian_path_densification");
          error.has_value()) {
        return core::Result<DensifiedCartesianPath>::Err(std::move(*error));
      }
    }
    if (!valid_pose(path.waypoints[index])) {
      link::ErrorDetailsInvalidRequestT details;
      details.waypoint_index = static_cast<std::uint64_t>(index);
      return fail<DensifiedCartesianPath>(core::MakeError(
          "invalid_request", core::ErrorReason::cartesian_waypoint_not_finite,
          std::move(details)));
    }
    const Eigen::Matrix4d pose = native_pose(path.waypoints[index]);
    positions.push_back(pose.block<3, 1>(0, 3));
    orientations.emplace_back(Eigen::Matrix3d(pose.block<3, 3>(0, 0)));
  }

  // Segment k runs from waypoint k to k + 1.
  std::vector<double> lengths(count - 1U);
  std::vector<Eigen::Vector3d> rotations(count - 1U);
  for (std::size_t k = 0U; k + 1U < count; ++k) {
    lengths[k] = (positions[k + 1U] - positions[k]).norm();
    rotations[k] = rotation_vector(orientations[k], orientations[k + 1U]);
  }

  std::vector<std::optional<CornerArc>> corners(count);
  for (std::size_t i = 1U; i + 1U < count; ++i) {
    const double requested = path.blend_radii_m.empty() ? 0.0 : path.blend_radii_m[i];
    const double length_in = lengths[i - 1U];
    const double length_out = lengths[i];
    if (requested <= 0.0 || length_in <= kMinimumLengthM ||
        length_out <= kMinimumLengthM) {
      continue;
    }
    const Eigen::Vector3d direction_in =
        (positions[i] - positions[i - 1U]) / length_in;
    const Eigen::Vector3d direction_out =
        (positions[i + 1U] - positions[i]) / length_out;
    const double turn =
        std::acos(std::clamp(direction_in.dot(direction_out), -1.0, 1.0));
    if (turn <= kMinimumTurnRad || turn >= std::numbers::pi - kMinimumTurnRad) {
      continue;
    }
    CornerArc arc;
    arc.distance = std::min({requested, 0.5 * length_in, 0.5 * length_out});
    arc.turn = turn;
    arc.radius = arc.distance / std::tan(0.5 * turn);
    arc.direction_in = direction_in;
    arc.inward = (direction_out - direction_out.dot(direction_in) * direction_in)
                     .normalized();
    arc.center =
        positions[i] - arc.distance * direction_in + arc.radius * arc.inward;
    arc.rotation_in = rotations[i - 1U] / length_in;
    arc.rotation_out = rotations[i] / length_out;
    arc.orientation = orientations[i];
    const double arc_length = arc.radius * turn;
    const double arc_rotation =
        arc.distance * (arc.rotation_in.norm() + arc.rotation_out.norm());
    const double steps = std::max(
        {2.0, std::ceil(turn / kCornerArcMaxTurnRad),
         std::ceil(arc_length / path.max_translation_step_m),
         std::ceil(arc_rotation / path.max_rotation_step_rad)});
    // An even count puts the arc middle on a sample (the waypoint's stand-in).
    arc.steps = static_cast<std::size_t>(steps) + (static_cast<std::size_t>(steps) % 2U);
    corners[i] = arc;
  }

  DensifiedCartesianPath result;
  for (const auto &corner : corners) {
    if (corner) {
      result.smallest_corner_radius_m =
          std::min(result.smallest_corner_radius_m, corner->radius);
    }
  }
  result.poses.reserve(count);
  result.source_waypoint_dense_indices.reserve(count);
  result.poses.push_back(pose_of(positions.front(), orientations.front()));
  result.source_waypoint_dense_indices.push_back(0U);
  const auto budget_exceeded = [&](std::size_t segment, double required) {
    const std::size_t remaining =
        kMaximumDensifiedWaypoints - result.poses.size();
    if (finite(required) && required <= static_cast<double>(remaining)) {
      return std::optional<core::ErrorDTO>{};
    }
    link::ErrorDetailsInvalidRequestT details;
    details.segment_index = static_cast<std::uint64_t>(segment);
    details.maximum_waypoints =
        static_cast<std::int64_t>(kMaximumDensifiedWaypoints);
    return std::optional<core::ErrorDTO>{core::MakeError(
        "invalid_request", core::ErrorReason::cartesian_path_too_dense,
        std::move(details))};
  };
  for (std::size_t segment = 0U; segment + 1U < count; ++segment) {
    if (auto error = control_error(control, "cartesian_path_densification");
        error.has_value()) {
      return core::Result<DensifiedCartesianPath>::Err(std::move(*error));
    }
    // The straight part between this segment's corner arcs, as fractions.
    const double length = lengths[segment];
    const double first =
        corners[segment] ? corners[segment]->distance / length : 0.0;
    const double last =
        corners[segment + 1U] ? 1.0 - corners[segment + 1U]->distance / length
                              : 1.0;
    Eigen::Quaterniond to_orientation = orientations[segment + 1U];
    if (orientations[segment].dot(to_orientation) < 0.0) {
      to_orientation.coeffs() *= -1.0;
    }
    const double span = last - first;
    if (span * length > kMinimumLengthM || !corners[segment + 1U]) {
      const double required = std::max(
          1.0, std::ceil(std::max(span * length / path.max_translation_step_m,
                                  span * rotations[segment].norm() /
                                      path.max_rotation_step_rad)));
      if (auto error = budget_exceeded(segment, required); error.has_value()) {
        return core::Result<DensifiedCartesianPath>::Err(std::move(*error));
      }
      const auto subdivisions = static_cast<std::size_t>(required);
      for (std::size_t step = 1U; step <= subdivisions; ++step) {
        if (step % kControlStride == 0U) {
          if (auto error =
                  control_error(control, "cartesian_path_densification");
              error.has_value()) {
            return core::Result<DensifiedCartesianPath>::Err(std::move(*error));
          }
        }
        const double alpha =
            first + span * static_cast<double>(step) /
                        static_cast<double>(subdivisions);
        result.poses.push_back(pose_of(
            (1.0 - alpha) * positions[segment] + alpha * positions[segment + 1U],
            orientations[segment].slerp(alpha, to_orientation).normalized()));
      }
    }
    const auto &arc = corners[segment + 1U];
    if (!arc) {
      result.source_waypoint_dense_indices.push_back(result.poses.size() - 1U);
      continue;
    }
    if (auto error = budget_exceeded(segment, static_cast<double>(arc->steps));
        error.has_value()) {
      return core::Result<DensifiedCartesianPath>::Err(std::move(*error));
    }
    for (std::size_t step = 1U; step <= arc->steps; ++step) {
      result.poses.push_back(arc->at(static_cast<double>(step) /
                                     static_cast<double>(arc->steps)));
      if (2U * step == arc->steps) {
        result.source_waypoint_dense_indices.push_back(result.poses.size() - 1U);
      }
    }
  }
  return core::Result<DensifiedCartesianPath>::Ok(std::move(result));
}

CartesianResolutionTolerances
cartesian_resolution_tolerances(const DensifiedCartesianPath &dense,
                                double translation_tol_m,
                                double rotation_tol_rad) {
  // RoboPlan 0.8's resolution step is this share of its position and
  // orientation tolerances (`kSeedStepFraction`).
  constexpr double kRoboPlanResolutionStepFraction = 0.5;
  const double scale = std::min(
      1.0, kCornerArcMaxTurnRad * dense.smallest_corner_radius_m /
               (kRoboPlanResolutionStepFraction * translation_tol_m));
  return {scale * translation_tol_m, scale * rotation_tol_rad};
}

} // namespace detail

namespace {

void scale_trajectory_time(roboplan::JointTrajectory &trajectory,
                           double scale) {
  const double acceleration_scale = scale * scale;
  for (auto &time : trajectory.times) {
    time *= scale;
  }
  for (auto &velocity : trajectory.velocities) {
    velocity /= scale;
  }
  for (auto &acceleration : trajectory.accelerations) {
    acceleration /= acceleration_scale;
  }
}

[[nodiscard]] detail::CartesianTrajectoryContractInput
cartesian_contract_input(const RoboPlanCandidateBindingDTO &binding,
                         const RoboPlanCandidateRequestDTO &request,
                         const ResolvedDynamicsCaps &caps) {
  return detail::CartesianTrajectoryContractInput{
      binding.compiled_group_name,
      core::compiled_frame_name(request.base_frame),
      core::compiled_frame_name(request.tcp_frame), request.speed_profile,
      caps.portable_by_joint};
}

[[nodiscard]] CartesianPlanningControl
cartesian_control(const RoboPlanCandidateControl &control) {
  return CartesianPlanningControl{control.cancellation_requested,
                                  control.deadline_expired};
}

[[nodiscard]] std::vector<core::detail::TrajectoryDerivativeLimits>
resolved_runtime_joint_limits(
    const detail::CartesianTrajectoryContractInput &contract,
    const std::vector<std::string> &joint_names,
    const Eigen::VectorXd &model_velocity_limits,
    const Eigen::VectorXd &model_acceleration_limits) {
  std::vector<core::detail::TrajectoryDerivativeLimits> limits;
  limits.reserve(joint_names.size() + 2U);
  for (std::size_t index = 0; index < joint_names.size(); ++index) {
    double velocity =
        std::abs(model_velocity_limits[static_cast<Eigen::Index>(index)]);
    double acceleration =
        std::abs(model_acceleration_limits[static_cast<Eigen::Index>(index)]);
    std::optional<double> jerk;
    const auto found =
        contract.per_joint_dynamics_limits.find(joint_names[index]);
    if (found != contract.per_joint_dynamics_limits.end()) {
      if (found->second.max_velocity_rad_s)
        velocity = std::min(velocity, *found->second.max_velocity_rad_s);
      if (found->second.max_acceleration_rad_s2)
        acceleration =
            std::min(acceleration, *found->second.max_acceleration_rad_s2);
      jerk = found->second.max_jerk_rad_s3;
    }
    limits.push_back({velocity * contract.speed_profile.velocity_scale,
                      acceleration * contract.speed_profile.acceleration_scale,
                      jerk});
  }
  return limits;
}

// Certify the final P/V/A curve once, then stretch all its coordinates
// together. TOPPRA remains the geometric/timing producer; this is not another
// planner.
[[nodiscard]] core::Result<core::TrajectoryRuntimeScaleBoundsDTO>
prepare_candidate_time_law(
    const detail::CartesianTrajectoryContractInput &contract,
    const core::CartesianPathDTO *path,
    const std::shared_ptr<roboplan::Scene> &scene,
    roboplan::JointTrajectory &trajectory,
    const Eigen::VectorXd &model_velocity_limits,
    const Eigen::VectorXd &model_acceleration_limits,
    const CartesianPlanningControl &control,
    std::vector<double>* cartesian_waypoint_times_s = nullptr,
    bool retain_moving_evidence = false) {
  const auto incomplete = [] {
    return fail<core::TrajectoryRuntimeScaleBoundsDTO>(core::MakeError(
        "validation_limits_violation", core::ErrorReason::execution_host_scale_preparation_invalid));
  };
  if (trajectory.positions.size() < 2U ||
      trajectory.times.size() != trajectory.positions.size() ||
      trajectory.velocities.size() != trajectory.positions.size() ||
      trajectory.accelerations.size() != trajectory.positions.size() ||
      model_velocity_limits.size() !=
          static_cast<Eigen::Index>(trajectory.joint_names.size()) ||
      model_acceleration_limits.size() !=
          static_cast<Eigen::Index>(trajectory.joint_names.size())) {
    return incomplete();
  }
  if (trajectory.times.front() != 0.0 ||
      !trajectory.velocities.front().isZero(0.0) ||
      !trajectory.velocities.back().isZero(0.0) ||
      !trajectory.accelerations.front().isZero(0.0) ||
      !trajectory.accelerations.back().isZero(0.0))
    return incomplete();
  auto joint = detail::measure_cartesian_joint_dynamics_envelope(
      contract, trajectory,
      std::span<const double>(
          model_velocity_limits.data(),
          static_cast<std::size_t>(model_velocity_limits.size())),
      std::span<const double>(
          model_acceleration_limits.data(),
          static_cast<std::size_t>(model_acceleration_limits.size())),
      control);
  if (!joint.ok()) {
    return core::Result<core::TrajectoryRuntimeScaleBoundsDTO>::Err(
        joint.error());
  }
  if (!joint.value().complete)
    return incomplete();
  auto derivatives = std::move(joint.value().joint_derivatives);
  auto limits = resolved_runtime_joint_limits(contract, trajectory.joint_names,
                                              model_velocity_limits,
                                              model_acceleration_limits);
  double frame_velocity_ratio = 0.0;
  double tcp_time_multiplier = 1.0;
  if (path &&
      path->speed_mode != core::CartesianSpeedModeDTO::kTimeOptimal) {
    auto frame = detail::measure_cartesian_frame_dynamics_envelope(
        contract, *path, scene, trajectory, control);
    if (!frame.ok())
      return core::Result<core::TrajectoryRuntimeScaleBoundsDTO>::Err(
          frame.error());
    if (!frame.value().complete)
      return incomplete();
    frame_velocity_ratio = std::max(frame.value().linear_speed_ratio,
                                    frame.value().angular_speed_ratio);
    if (path) {
      const double linear_velocity =
          contract.speed_profile.max_tcp_linear_speed_mps.value_or(0.0) *
          contract.speed_profile.velocity_scale;
      const double angular_velocity =
          path->max_angular_speed_rad_s * contract.speed_profile.velocity_scale;
      const double linear_acceleration =
          path->max_linear_acceleration_mps2 *
          contract.speed_profile.acceleration_scale;
      const double angular_acceleration =
          path->max_angular_acceleration_rad_s2 *
          contract.speed_profile.acceleration_scale;
      derivatives.push_back(
          {frame.value().linear_speed_ratio * linear_velocity,
           frame.value().linear_acceleration_ratio * linear_acceleration, 0.0});
      limits.push_back({linear_velocity, linear_acceleration, std::nullopt});
      derivatives.push_back(
          {frame.value().angular_speed_ratio * angular_velocity,
           frame.value().angular_acceleration_ratio * angular_acceleration,
           0.0});
      limits.push_back({angular_velocity, angular_acceleration, std::nullopt});
    }
    tcp_time_multiplier = std::max(1.0, frame_velocity_ratio);
  }
  if (contract.speed_profile.max_tcp_linear_speed_mps) {
    // Retain the original Cartesian sample/envelope time law until the
    // independent validator's chord threshold would actually be exceeded.
    if (!path || path->speed_mode == core::CartesianSpeedModeDTO::kTimeOptimal) {
      const auto sample = detail::measure_tcp_sample_speed_ratio(
          contract, path, scene, trajectory);
      if (!sample) return incomplete();
      frame_velocity_ratio = *sample;
      if (!path || *sample > 1.0)
        tcp_time_multiplier = std::max(
            tcp_time_multiplier, *sample / detail::kTcpSpeedTargetFraction);
    }
    if (!path) {
      const auto chord = detail::measure_tcp_chord_speed_ratio(
          contract, scene, trajectory, control);
      if (!chord.ok())
        return core::Result<core::TrajectoryRuntimeScaleBoundsDTO>::Err(chord.error());
      frame_velocity_ratio = std::max(frame_velocity_ratio, chord.value());
      tcp_time_multiplier = std::max(
          tcp_time_multiplier, chord.value() / detail::kTcpSpeedTargetFraction);
    }
  }
  // One implementation constant, not an extra operator setting. Reserving 20%
  // avoids spending the complete acceleration/jerk budget on nominal timing.
  // 4/s retains the prior rate ceiling; 16/s² removes its rate discontinuity.
  if (!std::isfinite(frame_velocity_ratio))
    return incomplete();
  const auto prepare = [&](double minimum_multiplier) {
    const std::array envelopes{core::detail::TrajectoryDynamicsEnvelope{
        derivatives, limits, minimum_multiplier}};
    return core::detail::prepare_runtime_scaling(
        envelopes, kNominalScalingHeadroom, {4.0, 16.0});
  };
  auto prepared = prepare(tcp_time_multiplier);
  if (!prepared)
    return incomplete();
  if (path && contract.speed_profile.max_tcp_linear_speed_mps) {
    const auto baseline_speed = detail::measure_tcp_chord_speed_mps(
        contract, scene, trajectory, control, prepared->trajectory_time_multiplier);
    if (!baseline_speed.ok())
      return core::Result<core::TrajectoryRuntimeScaleBoundsDTO>::Err(baseline_speed.error());
    // Match final validation's unscaled limit and tolerance exactly.
    constexpr double kValidatorLimitTolerance = 1e-8;
    if (baseline_speed.value() > *contract.speed_profile.max_tcp_linear_speed_mps +
                                     kValidatorLimitTolerance) {
      const auto chord = detail::measure_tcp_chord_speed_ratio(
          contract, scene, trajectory, control);
      if (!chord.ok())
        return core::Result<core::TrajectoryRuntimeScaleBoundsDTO>::Err(chord.error());
      frame_velocity_ratio = std::max(frame_velocity_ratio, chord.value());
      tcp_time_multiplier = std::max(
          tcp_time_multiplier, chord.value() / detail::kTcpSpeedTargetFraction);
      prepared = prepare(tcp_time_multiplier);
      if (!prepared) return incomplete();
    }
  }
  // Retain velocity authority from the exact clipped/scaled limits and the
  // continuous curve envelopes. R/B describe live scaling, not Stop headroom.
  double velocity_ratio = frame_velocity_ratio;
  for (std::size_t i = 0; i < derivatives.size(); ++i)
    velocity_ratio =
        std::max(velocity_ratio, derivatives[i].velocity / limits[i].velocity);
  const double multiplier = prepared->trajectory_time_multiplier;
  const double raw_stop_path_rate =
      velocity_ratio > 0.0 ? multiplier / velocity_ratio : 1.0;
  if (!std::isfinite(velocity_ratio) || !finite_positive(multiplier) ||
      !std::isfinite(raw_stop_path_rate))
    return incomplete();
  const double stop_path_rate =
      std::max(1.0, std::nextafter(raw_stop_path_rate, 0.0));
  const auto original_times =
      retain_moving_evidence ? trajectory.times : std::vector<double>{};
  scale_trajectory_time(trajectory, multiplier);
  if (retain_moving_evidence)
    for (std::size_t index = 1U; index < original_times.size(); ++index)
      if (!equivalent_span((original_times[index] - original_times[index - 1U]) * multiplier,
                           trajectory.times[index] - trajectory.times[index - 1U]))
        return incomplete();
  if (cartesian_waypoint_times_s)
    for (auto& time : *cartesian_waypoint_times_s) time *= multiplier;
  if (!finite_positive(trajectory.times.back()))
    return incomplete();
  return core::Result<core::TrajectoryRuntimeScaleBoundsDTO>::Ok(
      {prepared->scale_bounds.max_rate_per_s,
       prepared->scale_bounds.max_rate_change_per_s2, stop_path_rate, multiplier});
}

// Read-only measurement of one exact piece. The source and changed future use
// their own resolved constraints; neither curve is normalized or dilated.
struct FixedPieceMeasurement final {
  std::vector<core::detail::TrajectoryDerivativeBounds> derivatives;
  std::vector<core::detail::TrajectoryDerivativeLimits> limits;
  double velocity_ratio{};
  double correction_ratio{1.0};
  double duration_ratio{1.0};
  bool chord_correction{};
};

// Diagnostic-only worker-local counters. No curve, qualification or deadline
// is reused or changed. A hard cap bounds stderr work even for long searches.
struct MovingFinalizationMeasurements final {
  const RoboPlanCandidateRequestDTO &input;
  std::chrono::steady_clock::time_point started{
      std::chrono::steady_clock::now()};
  std::array<long long, 3> source_ns{}, future_ns{};
  long long splice_ns{};
  std::size_t entries{}, attempts{}, source_points{}, future_points{},
      future_points_total{};
  std::size_t records{};
  double entry_s{}, duration_s{}, ratio{};
  double endpoint_lower_bound_s{}, future_v_ratio{}, future_a_ratio{},
      future_j_ratio{}, future_tcp_ratio{}, next_duration_ratio{};
  bool source{true};
  bool trace_stages{true};

  void Record(const char *stage) noexcept {
    if (!input.moving_replacement || records++ >= 24U)
      return;
    char line[2048];
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();
    const auto &goal = input.moving_replacement->source_goal;
    const int size = std::snprintf(
        line, sizeof(line),
        "manyforge_moving_connector_measure pid=%ld source_goal=%llu/%u "
        "generation=%u stage=%s elapsed_ns=%lld entries=%zu attempts=%zu "
        "entry_s=%.17g duration_s=%.17g ratio=%.17g source_points=%zu "
        "future_points=%zu future_points_total=%zu splice_ns=%lld "
        "source_joint_ns=%lld "
        "source_tcp_ns=%lld source_position_ns=%lld future_joint_ns=%lld "
        "future_tcp_ns=%lld future_position_ns=%lld "
        "endpoint_lower_bound_s=%.17g "
        "future_v_ratio=%.17g future_a_ratio=%.17g future_j_ratio=%.17g "
        "future_tcp_ratio=%.17g next_duration_ratio=%.17g\n",
        static_cast<long>(::getpid()),
        static_cast<unsigned long long>(goal.operation_id.value()), goal.ordinal,
        goal.generation,
        stage, static_cast<long long>(elapsed), entries, attempts, entry_s,
        duration_s, ratio, source_points, future_points, future_points_total,
        splice_ns, source_ns[0], source_ns[1], source_ns[2], future_ns[0],
        future_ns[1], future_ns[2], endpoint_lower_bound_s, future_v_ratio,
        future_a_ratio, future_j_ratio, future_tcp_ratio, next_duration_ratio);
    if (size > 0) {
      const auto written =
          ::write(STDERR_FILENO, line,
                  std::min(static_cast<std::size_t>(size), sizeof(line) - 1U));
      static_cast<void>(written);
    }
  }
  ~MovingFinalizationMeasurements() { Record("finalizer_return"); }
};

struct MovingEnvelopeMeasurement final {
  MovingFinalizationMeasurements &measurements;
  std::size_t metric;
  std::chrono::steady_clock::time_point started{
      std::chrono::steady_clock::now()};
  MovingEnvelopeMeasurement(MovingFinalizationMeasurements &value,
                            std::size_t index, const char *stage)
      : measurements(value), metric(index) {
    if (measurements.trace_stages)
      measurements.Record(stage);
    started = std::chrono::steady_clock::now();
  }
  ~MovingEnvelopeMeasurement() {
    auto &totals =
        measurements.source ? measurements.source_ns : measurements.future_ns;
    totals[metric] += std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now() - started)
                          .count();
  }
};

[[nodiscard]] roboplan::JointTrajectory
native_trajectory(const core::TrajectoryDTO &trajectory) {
  roboplan::JointTrajectory native;
  native.joint_names = trajectory.joint_names;
  for (const auto &point : trajectory.waypoints) {
    native.times.push_back(point.time_from_start_s);
    native.positions.push_back(eigen_vector(point.positions_rad));
    native.velocities.push_back(eigen_vector(point.velocities_rad_s));
    native.accelerations.push_back(eigen_vector(point.accelerations_rad_s2));
  }
  return native;
}

[[nodiscard]] core::Result<void> check_fixed_piece_positions(
    const std::string &group, const std::shared_ptr<roboplan::Scene> &scene,
    const roboplan::JointTrajectory &trajectory, double position_tolerance,
    const CartesianPlanningControl &control) {
  const auto positions = scene->getPositionLimitVectors(group, false);
  const auto width = static_cast<Eigen::Index>(trajectory.joint_names.size());
  if (!positions || positions->first.size() != width ||
      positions->second.size() != width)
    return fail<void>(core::MakeError(
        "validation_limits_violation", core::ErrorReason::execution_host_scale_preparation_invalid));
  const auto invalid = [] {
    return fail<void>(core::MakeError(
        "validation_limits_violation", core::ErrorReason::execution_host_scale_preparation_invalid));
  };
  // Bernstein subdivision is bounded independently of numeric convergence.
  // Exhaustion is inconclusive and never an acceptance of a joint limit.
  constexpr std::size_t kMaximumPositionIntervalChecks = 4096U;
  for (std::size_t segment = 1U; segment < trajectory.times.size(); ++segment) {
    for (Eigen::Index joint_index = 0; joint_index < width; ++joint_index) {
      const double lower = positions->first[joint_index];
      const double upper = positions->second[joint_index];
      if (!finite(lower) || !finite(upper))
        return invalid();
      const auto qualified = detail::check_quintic_position_bounds(
          {trajectory.positions[segment - 1U][joint_index],
           trajectory.velocities[segment - 1U][joint_index],
           trajectory.accelerations[segment - 1U][joint_index]},
          {trajectory.positions[segment][joint_index],
           trajectory.velocities[segment][joint_index],
           trajectory.accelerations[segment][joint_index]},
          trajectory.times[segment] - trajectory.times[segment - 1U], lower,
          upper, position_tolerance, kMaximumPositionIntervalChecks, control);
      if (!qualified.ok())
        return core::Result<void>::Err(qualified.error());
      if (qualified.value() !=
          detail::QuinticPositionBoundResult::kProvenWithin)
        return fail<void>(core::MakeError(
            "validation_limits_violation", core::ErrorReason::native_moving_position_bounds_unqualified));
    }
  }
  return core::Result<void>::Ok();
}

[[nodiscard]] core::Result<FixedPieceMeasurement>
measure_fixed_piece(const detail::CartesianTrajectoryContractInput &contract,
                    const std::shared_ptr<roboplan::Scene> &scene,
                    const roboplan::JointTrajectory &trajectory,
                    double position_tolerance,
                    const CartesianPlanningControl &control,
                    MovingFinalizationMeasurements &measurements,
                    bool preserve_cartesian_timing) {
  if (!measurements.source)
    measurements.future_v_ratio = measurements.future_a_ratio =
        measurements.future_j_ratio = measurements.future_tcp_ratio = 0.0;
  const auto invalid = [] {
    return fail<FixedPieceMeasurement>(core::MakeError(
        "validation_limits_violation", core::ErrorReason::execution_host_scale_preparation_invalid));
  };
  // Both callers supply complete P/V/A curves already checked by the input
  // contract or shared splice builder. Keep absolute output times here: a
  // zero-origin rebase could round a segment duration and certify another
  // interpolant instead of the actual delivered composite.
  const auto model_velocity =
      scene->getVelocityLimitVectors(contract.compiled_group_name);
  const auto model_acceleration =
      scene->getAccelerationLimitVectors(contract.compiled_group_name);
  const auto positions =
      scene->getPositionLimitVectors(contract.compiled_group_name, false);
  const auto width = static_cast<Eigen::Index>(trajectory.joint_names.size());
  if (!model_velocity || !model_acceleration || !positions ||
      model_velocity->second.size() != width ||
      model_acceleration->second.size() != width ||
      positions->first.size() != width || positions->second.size() != width) {
    return invalid();
  }
  auto joint = [&] {
    MovingEnvelopeMeasurement timer(measurements, 0U,
                                    measurements.source ? "source_joint_begin"
                                                        : "future_joint_begin");
    return detail::measure_cartesian_joint_dynamics_envelope(
        contract, trajectory,
        std::span<const double>(model_velocity->second.data(),
                                static_cast<std::size_t>(width)),
        std::span<const double>(model_acceleration->second.data(),
                                static_cast<std::size_t>(width)),
        control);
  }();
  if (!joint.ok())
    return core::Result<FixedPieceMeasurement>::Err(joint.error());
  if (!joint.value().complete)
    return invalid();
  FixedPieceMeasurement result;
  std::optional<double> deferred_cartesian_chord_ratio;
  double sampled_tcp_ratio = 0.0;
  result.derivatives = std::move(joint.value().joint_derivatives);
  result.limits = resolved_runtime_joint_limits(
      contract, trajectory.joint_names, model_velocity->second,
      model_acceleration->second);
  if (contract.speed_profile.max_tcp_linear_speed_mps) {
    MovingEnvelopeMeasurement timer(measurements, 1U,
                                    measurements.source ? "source_tcp_begin"
                                                        : "future_tcp_begin");
    // The retained source remains as delivered. The new connector also needs
    // the final-waypoint chord check used for ordinary candidates.
    const auto ratio =
        detail::measure_tcp_sample_speed_ratio(contract, nullptr, scene,
                                               trajectory);
    if (!ratio)
      return invalid();
    result.velocity_ratio = *ratio;
    sampled_tcp_ratio = *ratio;
    if (!measurements.source) {
      const auto speed = detail::measure_tcp_chord_speed_mps(
          contract, scene, trajectory, control, 1.0);
      if (!speed.ok()) return core::Result<FixedPieceMeasurement>::Err(speed.error());
      constexpr double kValidatorLimitTolerance = 1e-8;
      const double limit = *contract.speed_profile.max_tcp_linear_speed_mps;
      if (!preserve_cartesian_timing ||
          speed.value() > limit + kValidatorLimitTolerance) {
        const double scaled_limit = limit * contract.speed_profile.velocity_scale;
        if (!finite_positive(scaled_limit)) return invalid();
        const double chord_ratio = speed.value() / scaled_limit;
        if (preserve_cartesian_timing) {
          deferred_cartesian_chord_ratio = chord_ratio;
        } else {
          result.velocity_ratio = std::max(result.velocity_ratio, chord_ratio);
          const double target_ratio = result.velocity_ratio / detail::kTcpSpeedTargetFraction;
          result.correction_ratio = std::max(result.correction_ratio, target_ratio);
          result.duration_ratio = std::max(result.duration_ratio, target_ratio);
        }
      }
    }
    if (!measurements.source)
      measurements.future_tcp_ratio = result.velocity_ratio;
  }
  // Use the same nominal reserve as ordinary planning only for the new
  // connector/adjacent interval. The retained source is checked as delivered.
  const double nominal_fraction =
      measurements.source ? 1.0 : 1.0 - kNominalScalingHeadroom;
  for (std::size_t index = 0; index < result.derivatives.size(); ++index) {
    const auto &derivative = result.derivatives[index];
    const auto &limit = result.limits[index];
    if (!finite_positive(limit.velocity) ||
        !finite_positive(limit.acceleration) ||
        (limit.jerk && !finite_positive(*limit.jerk)))
      return invalid();
    result.velocity_ratio =
        std::max(result.velocity_ratio, derivative.velocity / limit.velocity);
    result.correction_ratio =
        std::max({result.correction_ratio, derivative.velocity / limit.velocity,
                  std::sqrt(derivative.acceleration /
                            (nominal_fraction * limit.acceleration))});
    if (limit.jerk)
      result.correction_ratio = std::max(
          result.correction_ratio,
          std::cbrt(derivative.jerk / (nominal_fraction * *limit.jerk)));
    // Fixed endpoint P/V/A includes 1/T terms: uniform-dilation roots are
    // acceptance measurements, not a decisive duration search step.
    result.duration_ratio = std::max(
        {result.duration_ratio, derivative.velocity / limit.velocity,
         derivative.acceleration / (nominal_fraction * limit.acceleration)});
    if (limit.jerk)
      result.duration_ratio =
          std::max(result.duration_ratio,
                   derivative.jerk / (nominal_fraction * *limit.jerk));
    if (!measurements.source) {
      measurements.future_v_ratio = std::max(
          measurements.future_v_ratio, derivative.velocity / limit.velocity);
      measurements.future_a_ratio =
          std::max(measurements.future_a_ratio,
                   derivative.acceleration / limit.acceleration);
      if (limit.jerk)
        measurements.future_j_ratio = std::max(measurements.future_j_ratio,
                                               derivative.jerk / *limit.jerk);
    }
  }
  result.correction_ratio =
      std::max(result.correction_ratio, result.velocity_ratio);
  result.duration_ratio =
      std::max(result.duration_ratio, result.velocity_ratio);
  // Let the existing connector search reach its original accepted candidate
  // before adding the chord correction, preserving every previously passing
  // Cartesian connector and its exact time law.
  if (deferred_cartesian_chord_ratio && result.correction_ratio <= 1.0) {
    result.chord_correction = true;
    const double tcp_ratio = std::max(sampled_tcp_ratio, *deferred_cartesian_chord_ratio);
    result.velocity_ratio = std::max(result.velocity_ratio, tcp_ratio);
    const double target_ratio = tcp_ratio / detail::kTcpSpeedTargetFraction;
    result.correction_ratio = std::max(result.correction_ratio, target_ratio);
    result.duration_ratio = std::max(result.duration_ratio, target_ratio);
    measurements.future_tcp_ratio = result.velocity_ratio;
  }
  if (!finite(result.correction_ratio) || !finite(result.velocity_ratio))
    return invalid();
  MovingEnvelopeMeasurement timer(
      measurements, 2U,
      measurements.source ? "source_position_begin" : "future_position_begin");
  const auto position_proof =
      check_fixed_piece_positions(contract.compiled_group_name, scene,
                                  trajectory, position_tolerance, control);
  if (!position_proof.ok())
    return core::Result<FixedPieceMeasurement>::Err(position_proof.error());
  return core::Result<FixedPieceMeasurement>::Ok(std::move(result));
}

[[nodiscard]] core::Result<roboplan::JointTrajectory>
plan_cartesian_candidate(const std::shared_ptr<roboplan::Scene> &scene,
                         const RoboPlanCandidateBindingDTO &binding,
                         const RoboPlanCandidateRequestDTO &request,
                         const core::CartesianPathDTO &path,
                         const ResolvedDynamicsCaps &caps,
                         const RoboPlanCandidateComputerConfig &config,
                         const RoboPlanCandidateControl &control,
                         core::TrajectoryRuntimeScaleBoundsDTO &scale_bounds,
                         std::vector<double>& waypoint_times_s,
                         core::CartesianFidelityMetricsDTO& fidelity_metrics) {
  if (!finite_positive(request.tolerances.translation_tol_m) ||
      !finite_positive(request.tolerances.rotation_tol_rad)) {
    return fail<roboplan::JointTrajectory>(core::MakeError(
        "invalid_request", core::ErrorReason::cartesian_numeric_option_invalid));
  }
  auto dense = detail::densify_cartesian_path(path, control);
  if (!dense.ok()) {
    return core::Result<roboplan::JointTrajectory>::Err(dense.error());
  }
  auto start = core::angular_position_projection(request.start_state);
  if (!start.ok()) {
    return core::Result<roboplan::JointTrajectory>::Err(start.error());
  }
  const Eigen::VectorXd group_start = eigen_vector(start.value());
  const Eigen::VectorXd full_start =
      scene->toFullJointPositions(binding.compiled_group_name, group_start);
  const Eigen::Matrix4d actual_start = scene->forwardKinematics(
      full_start, core::compiled_frame_name(request.tcp_frame),
      core::compiled_frame_name(request.base_frame));
  const double start_translation_error =
      (actual_start.block<3, 1>(0, 3) -
       dense.value().poses.front().block<3, 1>(0, 3))
          .norm();
  const double start_rotation_error =
      rotation_distance(actual_start.block<3, 3>(0, 0),
                        dense.value().poses.front().block<3, 3>(0, 0));
  if (start_translation_error > request.tolerances.translation_tol_m ||
      start_rotation_error > request.tolerances.rotation_tol_rad) {
    link::ErrorDetailsInvalidRequestT details;
    details.translation_error_m = start_translation_error;
    details.rotation_error_rad = start_rotation_error;
    return fail<roboplan::JointTrajectory>(core::MakeError(
        "invalid_request", core::ErrorReason::cartesian_start_waypoint_mismatch,
        std::move(details)));
  }

  const auto group = scene->getJointGroupInfo(binding.compiled_group_name);
  const auto model_velocity_limits =
      scene->getVelocityLimitVectors(binding.compiled_group_name);
  const auto model_acceleration_limits =
      scene->getAccelerationLimitVectors(binding.compiled_group_name);
  if (!group.has_value() ||
      group->joint_names != binding.compiled_joint_names ||
      !model_velocity_limits.has_value() ||
      !model_acceleration_limits.has_value() ||
      model_velocity_limits->second.size() !=
          static_cast<Eigen::Index>(binding.resources.size()) ||
      model_acceleration_limits->second.size() !=
          static_cast<Eigen::Index>(binding.resources.size())) {
    return fail<roboplan::JointTrajectory>(
        core::MakeError("unsupported_capability",
                        core::ErrorReason::cartesian_model_dynamics_limits_unavailable));
  }

  const auto contract = cartesian_contract_input(binding, request, caps);
  const auto contract_control = cartesian_control(control);
  // The Deployment's `cartesian_timing` applies when the move sets none.
  core::CartesianPathDTO timed = path;
  timed.speed_mode = path.speed_mode.value_or(config.cartesian_timing);
  const bool time_optimal =
      *timed.speed_mode == core::CartesianSpeedModeDTO::kTimeOptimal;

  roboplan::CartesianPlannerOptions options;
  options.group_name = binding.compiled_group_name;
  options.dt = config.trajectory_sample_period_s;
  options.speed_mode = time_optimal ? roboplan::CartesianSpeedMode::TimeOptimal
                                    : roboplan::CartesianSpeedMode::Bounded;
  if (!request.speed_profile.max_tcp_linear_speed_mps.has_value()) {
    return fail<roboplan::JointTrajectory>(core::MakeError(
        "invalid_request", core::ErrorReason::cartesian_tcp_linear_speed_missing));
  }
  options.position_tolerance = request.tolerances.translation_tol_m;
  options.orientation_tolerance = request.tolerances.rotation_tol_rad;
  // Bounded times the resolved samples themselves, so a rounded corner
  // is resolved at most every r/20 (the whole path takes the finer step; the
  // fidelity check below still holds the node's own tolerances). TimeOptimal
  // reduces the samples to its tolerance budget and keeps the node's values.
  if (!time_optimal) {
    const auto resolution = detail::cartesian_resolution_tolerances(
        dense.value(), options.position_tolerance,
        options.orientation_tolerance);
    options.position_tolerance = resolution.translation_m;
    options.orientation_tolerance = resolution.rotation_rad;
  }
  options.velocity_scale = request.speed_profile.velocity_scale;
  // As for fast joint moves: time within the nominal acceleration share
  // directly, so the live-scaling headroom needs no uniform stretch; the
  // final stretch covers only what is still exceeded.
  options.acceleration_scale = request.speed_profile.acceleration_scale *
                               (1.0 - kNominalScalingHeadroom);
  // Bounded applies the scales to the joint limits only, so its Cartesian
  // maxima get them here: speeds at the 0.98 TCP target, accelerations within
  // the nominal share.
  options.max_linear_speed = detail::kTcpSpeedTargetFraction *
                             *request.speed_profile.max_tcp_linear_speed_mps *
                             options.velocity_scale;
  options.max_angular_speed = detail::kTcpSpeedTargetFraction *
                              path.max_angular_speed_rad_s *
                              options.velocity_scale;
  options.max_linear_acceleration =
      path.max_linear_acceleration_mps2 * options.acceleration_scale;
  options.max_angular_acceleration =
      path.max_angular_acceleration_rad_s2 * options.acceleration_scale;
  // Corners are rounded by densify_cartesian_path. TimeOptimal keeps
  // RoboPlan's own small joint-space blend between the waypoints it keeps;
  // The TCP bound holds the active TCP at 0.98 of its linear and angular speed limits
  // on TOPP-RA's grid (patches 0016, 0018).
  if (time_optimal) {
    auto bound =
        detail::make_tcp_speed_path_velocity_bound(contract, &timed, scene);
    if (!bound)
      return fail<roboplan::JointTrajectory>(core::MakeError(
          "validation_limits_violation", core::ErrorReason::execution_host_scale_preparation_invalid));
    options.toppra_max_path_velocity = std::move(*bound);
  }

  if (auto error = control_error(control, "before_cartesian_tracking");
      error.has_value()) {
    return core::Result<roboplan::JointTrajectory>::Err(std::move(*error));
  }
  auto planned = [&] {
    // RoboPlan's Cartesian tracker cannot parameterize a zero-length pose
    // path. Reuse its ordinary stationary joint timing instead. This is only
    // floating-point equality, not permission to omit small authored moves
    // merely because they fit within the goal tolerance.
    const bool stationary =
        std::all_of(dense.value().poses.begin(), dense.value().poses.end(),
                    [&](const auto &target) {
                      return target.isApprox(actual_start, 1e-12);
                    });
    if (stationary) {
      roboplan::PathParameterizerTOPPRA parameterizer(
          scene, binding.compiled_group_name);
      roboplan::TOPPRAOptions timing;
      timing.dt = config.trajectory_sample_period_s;
      timing.mode = roboplan::SplineFittingMode::Hermite;
      timing.velocity_scale = options.velocity_scale;
      timing.acceleration_scale = options.acceleration_scale;
      timing.max_output_samples = config.maximum_trajectory_samples;
      return parameterizer.generate(
          roboplan::JointPath{binding.compiled_joint_names,
                              {group_start, group_start}},
          timing);
    }
    roboplan::CartesianPathPlanner planner(scene, options);
    const roboplan::CartesianPath native_path(
        {core::compiled_frame_name(request.base_frame)},
        {core::compiled_frame_name(request.tcp_frame)},
        {dense.value().poses});
    roboplan::JointConfiguration native_start;
    native_start.positions = full_start;
    return planner.plan(native_path, native_start);
  }();
  if (!planned.has_value()) {
    if (auto error = control_error(control, "cartesian_tracking");
        error.has_value()) {
      return core::Result<roboplan::JointTrajectory>::Err(std::move(*error));
    }
    return core::Result<roboplan::JointTrajectory>::Err(
        map_cartesian_backend_failure(planned.error(), 0.0, 0U));
  }
  auto trajectory = std::move(planned.value());
  if (const auto error =
          detail::validate_and_normalize_cartesian_trajectory_output(
              trajectory, binding.compiled_joint_names, contract_control);
      error.has_value()) {
    return core::Result<roboplan::JointTrajectory>::Err(*error);
  }

  auto interpolant = detail::sample_cartesian_interpolant_path(
      contract, scene, trajectory, request.tolerances.translation_tol_m,
      request.tolerances.rotation_tol_rad, contract_control);
  if (!interpolant.ok()) {
    return core::Result<roboplan::JointTrajectory>::Err(interpolant.error());
  }
  const double certified_translation =
      request.tolerances.translation_tol_m -
      interpolant.value().unsampled_translation_bound_m;
  const double certified_rotation =
      request.tolerances.rotation_tol_rad -
      interpolant.value().unsampled_rotation_bound_rad;
  if (!finite_positive(certified_translation) ||
      !finite_positive(certified_rotation)) {
    link::ErrorDetailsCartesianPathT details;
    details.failure_stage = "cartesian_output_validation";
    details.resource = "interpolant_fidelity_margin";
    return fail<roboplan::JointTrajectory>(core::MakeError(
        "cartesian_incomplete",
        core::ErrorReason::cartesian_resource_budget_exceeded,
        std::move(details)));
  }
  auto fidelity = verify_cartesian_path_fidelity_controlled(
      dense.value().poses, interpolant.value().poses, certified_translation,
      certified_rotation, contract_control,
      dense.value().source_waypoint_dense_indices);
  if (!fidelity.ok()) {
    return core::Result<roboplan::JointTrajectory>::Err(fidelity.error());
  }
  if (!fidelity.value().complete) {
    link::ErrorDetailsCartesianPathT details;
    details.failure_stage = "cartesian_output_validation";
    details.cartesian_timing =
        std::string(core::cartesian_speed_mode_name(*timed.speed_mode));
    details.fraction_completed = fidelity.value().fraction_completed;
    details.max_translation_error_m = fidelity.value().max_translation_error_m;
    details.max_rotation_error_rad = fidelity.value().max_rotation_error_rad;
    if (fidelity.value().first_failing_path_sample_index.has_value()) {
      details.first_failing_path_sample_index =
          *fidelity.value().first_failing_path_sample_index;
    }
    return core::Result<roboplan::JointTrajectory>::Err(core::MakeError(
        "cartesian_incomplete",
        core::ErrorReason::cartesian_path_tolerance_exceeded,
        std::move(details)));
  }

  const auto &matches = fidelity.value().waypoint_actual_sample_indices;
  if (matches.size() != path.waypoints.size() ||
      interpolant.value().times_s.size() != interpolant.value().poses.size())
    return fail<roboplan::JointTrajectory>(core::MakeError(
        "cartesian_incomplete", core::ErrorReason::cartesian_waypoint_correspondence_invalid));
  waypoint_times_s.clear();
  waypoint_times_s.reserve(matches.size());
  for (std::size_t i = 0; i < matches.size(); ++i) {
    if (matches[i] >= interpolant.value().poses.size())
      return fail<roboplan::JointTrajectory>(core::MakeError(
          "cartesian_incomplete", core::ErrorReason::cartesian_waypoint_correspondence_invalid));
    const auto &actual = interpolant.value().poses[matches[i]];
    const auto &requested =
        dense.value().poses[dense.value().source_waypoint_dense_indices[i]];
    if ((actual.block<3, 1>(0, 3) - requested.block<3, 1>(0, 3)).norm() >
            request.tolerances.translation_tol_m ||
        rotation_distance(actual.block<3, 3>(0, 0),
                          requested.block<3, 3>(0, 0)) >
            request.tolerances.rotation_tol_rad)
      return fail<roboplan::JointTrajectory>(core::MakeError(
          "cartesian_incomplete", core::ErrorReason::cartesian_waypoint_correspondence_invalid));
    waypoint_times_s.push_back(interpolant.value().times_s[matches[i]]);
  }
  // Cartesian moves follow `cartesian_timing`, never `motion_timing`:
  // time_optimal carries the TCP bound; constant_speed is certified above.
  auto prepared = prepare_candidate_time_law(
      contract, &timed, scene, trajectory, model_velocity_limits->second,
      model_acceleration_limits->second, contract_control, &waypoint_times_s);
  if (!prepared.ok())
    return core::Result<roboplan::JointTrajectory>::Err(prepared.error());
  scale_bounds = prepared.value();
  fidelity_metrics = core::CartesianFidelityMetricsDTO{
      request.tolerances.translation_tol_m,
      request.tolerances.rotation_tol_rad,
      fidelity.value().max_translation_error_m,
      fidelity.value().max_rotation_error_rad,
      interpolant.value().unsampled_translation_bound_m,
      interpolant.value().unsampled_rotation_bound_rad,
      fidelity.value().max_translation_error_m +
          interpolant.value().unsampled_translation_bound_m,
      fidelity.value().max_rotation_error_rad +
          interpolant.value().unsampled_rotation_bound_rad};
  return core::Result<roboplan::JointTrajectory>::Ok(std::move(trajectory));
}

[[nodiscard]] core::Result<roboplan::JointTrajectory> time_joint_candidate(
    const std::shared_ptr<roboplan::Scene> &scene,
    const RoboPlanCandidateBindingDTO &binding,
    const RoboPlanCandidateRequestDTO &request,
    const RoboPlanCandidateComputerConfig &config,
    const detail::CartesianTrajectoryContractInput &contract,
    const RoboPlanCandidateControl &control, const roboplan::JointPath &path,
    const Eigen::VectorXd &start, const Eigen::VectorXd &goal) {
  if (auto error = control_error(control, "joint_time_parameterization");
      error.has_value())
    return core::Result<roboplan::JointTrajectory>::Err(std::move(*error));

  roboplan::PathParameterizerTOPPRA parameterizer(scene,
                                                  binding.compiled_group_name);
  roboplan::TOPPRAOptions options;
  options.dt = config.trajectory_sample_period_s;
  options.mode = roboplan::SplineFittingMode::Hermite;
  options.velocity_scale = request.speed_profile.velocity_scale;
  // The robot's Deployment `motion_timing`.
  const bool fast = config.motion_timing == core::MotionTimingDTO::kFast;
  // Fast: time within the nominal acceleration share directly, so the
  // live-scaling headroom needs no uniform stretch that would also slow the
  // stretches held at the TCP target; the final stretch covers only what is
  // still exceeded. Smooth: the full acceleration scale; the final
  // uniform stretch adds the TCP target, the headroom and jerk limits.
  options.acceleration_scale =
      request.speed_profile.acceleration_scale *
      (fast ? 1.0 - kNominalScalingHeadroom : 1.0);
  options.max_output_samples = config.maximum_trajectory_samples;
  // Fast: hold the active TCP at 0.98 of its speed limit on TOPP-RA's
  // grid.
  if (fast && contract.speed_profile.max_tcp_linear_speed_mps) {
    auto bound =
        detail::make_tcp_speed_path_velocity_bound(contract, nullptr, scene);
    if (!bound)
      return fail<roboplan::JointTrajectory>(core::MakeError(
          "validation_limits_violation", core::ErrorReason::execution_host_scale_preparation_invalid));
    options.max_path_velocity = std::move(*bound);
  }
  auto generated = parameterizer.generate(path, options);
  if (auto error = control_error(control, "joint_time_parameterization");
      error.has_value())
    return core::Result<roboplan::JointTrajectory>::Err(std::move(*error));
  if (!generated.has_value()) {
    auto failure = core::MakeError("planning_failed", core::ErrorReason::native_time_parameterization_failed);
    core::SetExternalText(failure, generated.error());
    return fail<roboplan::JointTrajectory>(std::move(failure));
  }
  auto trajectory = std::move(generated.value());
  anchor_trajectory_endpoints(trajectory, start, goal);
  // The caller checks the samples and applies one common time dilation for
  // joint caps, the TCP (smooth: down to its target; fast: a sampled
  // exceedance), optional jerk and live-scaling headroom.
  return core::Result<roboplan::JointTrajectory>::Ok(std::move(trajectory));
}

// Internal IK stopping tolerance for pose goals (see solve_ik_locked).
constexpr double kPoseGoalRefineLinearM = 1e-5;
constexpr double kPoseGoalRefineAngularRad = 1e-4;

[[nodiscard]] core::Result<std::vector<double>> solve_ik_locked(
    const std::shared_ptr<roboplan::Scene> &scene,
    const RoboPlanCandidateBindingDTO &binding, const core::Pose3DTO &goal,
    const core::ResolvedFrameDTO &base_frame,
    const core::ResolvedFrameDTO &tcp_frame,
    const core::ControlledStateDTO &seed_state, double timeout_s,
    const RoboPlanCandidateControl &control,
    const core::TolerancesDTO *tolerances = nullptr) {
  if (!valid_pose(goal) || !finite_positive(timeout_s) ||
      !contains_frame(binding.permitted_frames, base_frame) ||
      !contains_frame(binding.permitted_frames, tcp_frame)) {
    return fail<std::vector<double>>(core::MakeError("invalid_request", core::ErrorReason::native_ik_request_invalid));
  }
  const auto state_validation = core::validate_controlled_state(seed_state);
  if (!state_validation.ok() ||
      seed_state.controllable_component_id !=
          binding.controllable_component_id ||
      seed_state.command_target_id != binding.command_target_id ||
      seed_state.resources != binding.resources ||
      seed_state.joint_names != binding.compiled_joint_names) {
    return fail<std::vector<double>>(core::MakeError(
        "start_state_mismatch", core::ErrorReason::native_ik_seed_binding_mismatch));
  }
  auto positions = core::angular_position_projection(seed_state);
  if (!positions.ok()) {
    return core::Result<std::vector<double>>::Err(positions.error());
  }
  if (auto error = control_error(control, "before_ik"); error.has_value()) {
    return core::Result<std::vector<double>>::Err(std::move(*error));
  }

  auto options = production_planning_ik_options(binding.compiled_group_name);
  options.max_time = std::min(options.max_time, timeout_s);
  // A cancel stops the IK restarts too (patch 0020); refinement inherits it.
  options.stop_requested = control.cancellation_requested;
  if (tolerances != nullptr) {
    if (finite_positive(tolerances->translation_tol_m)) {
      options.max_linear_error_norm = std::min(options.max_linear_error_norm,
                                               tolerances->translation_tol_m);
    }
    if (finite_positive(tolerances->rotation_tol_rad)) {
      options.max_angular_error_norm = std::min(options.max_angular_error_norm,
                                                tolerances->rotation_tol_rad);
    }
  }
  roboplan::SimpleIk solver(scene, options);
  const roboplan::CartesianConfiguration native_goal{
      core::compiled_frame_name(base_frame),
      core::compiled_frame_name(tcp_frame), native_pose(goal)};
  const roboplan::JointConfiguration native_seed{
      binding.compiled_joint_names, eigen_vector(positions.value()), {}, {}};
  roboplan::JointConfiguration solution;
  const auto ik_started = std::chrono::steady_clock::now();
  if (!solver.solveIk(native_goal, native_seed, solution)) {
    // A cancelled solve reports the cancel, not a missing solution.
    if (control.cancellation_requested && control.cancellation_requested()) {
      if (auto error = control_error(control, "ik"); error.has_value()) {
        return core::Result<std::vector<double>>::Err(std::move(*error));
      }
    }
    return fail<std::vector<double>>(core::MakeError("ik_failed", core::ErrorReason::native_ik_no_solution));
  }
  if (tolerances != nullptr) {
    // The request tolerances stay the acceptance check above. The first
    // accepted iterate of the damped solver lands just inside them on the start
    // side (about 1 mm short), and a goal closer than that accepts the seed
    // itself. Refine the accepted solution to a tight internal stop so pose
    // goals land on target; keep the accepted one if refinement cannot.
    // Cancellation and the deadline are rechecked first, and refinement only
    // spends what is left of the original IK budget (none left: skip it).
    if (auto error = control_error(control, "before_ik_refinement");
        error.has_value()) {
      return core::Result<std::vector<double>>::Err(std::move(*error));
    }
    auto refine = options;
    refine.max_time =
        options.max_time - std::chrono::duration<double>(
                               std::chrono::steady_clock::now() - ik_started)
                               .count();
    refine.max_linear_error_norm =
        std::min(options.max_linear_error_norm, kPoseGoalRefineLinearM);
    refine.max_angular_error_norm =
        std::min(options.max_angular_error_norm, kPoseGoalRefineAngularRad);
    refine.max_restarts = 0;
    refine.fast_return = true;
    roboplan::JointConfiguration refined;
    if (refine.max_time > 0.0 &&
        roboplan::SimpleIk(scene, refine)
            .solveIk(native_goal, solution, refined) &&
        refined.positions.size() == solution.positions.size() &&
        refined.positions.allFinite()) {
      solution = std::move(refined);
    }
  }
  if (auto error = control_error(control, "after_ik"); error.has_value()) {
    return core::Result<std::vector<double>>::Err(std::move(*error));
  }
  if (solution.joint_names != binding.compiled_joint_names ||
      solution.positions.size() !=
          static_cast<Eigen::Index>(binding.resources.size()) ||
      !solution.positions.allFinite()) {
    return fail<std::vector<double>>(core::MakeError(
        "invariant_violation", core::ErrorReason::native_ik_result_invalid));
  }
  return core::Result<std::vector<double>>::Ok(
      standard_vector(solution.positions));
}

[[nodiscard]] core::Result<RoboPlanCandidateRequestDTO>
moving_suffix_request(const RoboPlanCandidateBindingDTO &binding,
                      const RoboPlanCandidateRequestDTO &input,
                      const CartesianPlanningControl &control,
                      std::size_t maximum_samples) {
  // A Cartesian path never joins a moving robot (OD-347): its waypoint 0 is
  // the start pose. The Kernel refuses such a takeover at admission; one whose
  // incumbent was released only after admission reaches here and takes the
  // caller's stop-first fallback. A linear pose goal is joined below and its
  // connector is proven against its line (finalize_moving_candidate).
  if (std::holds_alternative<core::CartesianPathDTO>(input.motion))
    return fail<RoboPlanCandidateRequestDTO>(core::MakeError(
        "unsupported_capability", core::ErrorReason::native_moving_cartesian_blend_proof_unavailable));
  const auto invalid = [] {
    return fail<RoboPlanCandidateRequestDTO>(core::MakeError(
        "invalid_request", core::ErrorReason::native_moving_source_invalid));
  };
  const auto &moving = *input.moving_replacement;
  const auto &prefix = moving.source_prefix_trajectory;
  const double divergence = moving.divergence_cursor_s - moving.source_cursor_s;
  if (!moving.source_goal.nonzero() ||
      !moving.source_binding_epoch.nonzero() ||
      !finite_nonnegative(moving.source_cursor_s) ||
      !finite_positive(divergence) ||
      !finite_positive(moving.remaining_preparation_budget_s) ||
      prefix.resources != binding.resources ||
      prefix.joint_names != binding.compiled_joint_names ||
      prefix.waypoints.size() < 2U ||
      prefix.waypoints.size() > maximum_samples ||
      prefix.waypoints.front().time_from_start_s != 0.0 ||
      prefix.waypoints.back().time_from_start_s != divergence ||
      (prefix.runtime_scale_bounds && !valid_scale_evidence(*prefix.runtime_scale_bounds)) ||
      !prefix.cartesian_waypoint_times_s.empty() ||
      prefix.cartesian_fidelity_metrics ||
      !contains_frame(binding.permitted_frames, moving.source_base_frame) ||
      !contains_frame(binding.permitted_frames, moving.source_tcp_frame))
    return invalid();
  if (const auto error = detail::validate_cartesian_trajectory_output(
          native_trajectory(prefix), binding.compiled_joint_names, control))
    return core::Result<RoboPlanCandidateRequestDTO>::Err(*error);
  const auto &speed = moving.source_speed_profile;
  if (!finite_positive(speed.velocity_scale) || speed.velocity_scale > 1.0 ||
      !finite_positive(speed.acceleration_scale) ||
      speed.acceleration_scale > 1.0 ||
      (speed.max_tcp_linear_speed_mps &&
       !finite_positive(*speed.max_tcp_linear_speed_mps)))
    return invalid();
  if (!core::validate_controlled_state(moving.suffix_start_state).ok())
    return invalid();
  auto seed_identity = moving.suffix_start_state;
  seed_identity.positions = input.start_state.positions;
  seed_identity.velocities = input.start_state.velocities;
  if (seed_identity != input.start_state)
    return invalid();
  const auto captured = core::angular_position_projection(input.start_state);
  const auto seed =
      core::angular_position_projection(moving.suffix_start_state);
  if (!captured.ok() || !seed.ok() ||
      captured.value() != prefix.waypoints.front().positions_rad ||
      seed.value() != prefix.waypoints.back().positions_rad)
    return invalid();
  for (std::size_t index = 0; index < binding.resources.size(); ++index) {
    double captured_velocity = 0.0;
    if (input.start_state.velocities) {
      const auto *value = std::get_if<core::AngularVelocityDTO>(
          &(*input.start_state.velocities)[index]);
      if (!value)
        return invalid();
      captured_velocity = value->value_rad_s;
    }
    if (captured_velocity != prefix.waypoints.front().velocities_rad_s[index])
      return invalid();
    if (moving.suffix_start_state.velocities) {
      const auto *value = std::get_if<core::AngularVelocityDTO>(
          &(*moving.suffix_start_state.velocities)[index]);
      if (!value || value->value_rad_s != 0.0)
        return invalid();
    }
  }
  // A connector cannot repair an already excessive incoming derivative at
  // its first instant by choosing a longer duration.
  for (const auto &cap : input.dynamics_limits) {
    const auto found = std::find(binding.resources.begin(),
                                 binding.resources.end(), cap.resource_id);
    const auto index =
        static_cast<std::size_t>(found - binding.resources.begin());
    const auto &seam = prefix.waypoints.back();
    if ((cap.limit.max_velocity_rad_s &&
         std::abs(seam.velocities_rad_s[index]) >
             *cap.limit.max_velocity_rad_s *
                 input.speed_profile.velocity_scale) ||
        (cap.limit.max_acceleration_rad_s2 &&
         std::abs(seam.accelerations_rad_s2[index]) >
             *cap.limit.max_acceleration_rad_s2 *
                 input.speed_profile.acceleration_scale))
      return fail<RoboPlanCandidateRequestDTO>(core::MakeError(
          "validation_limits_violation", core::ErrorReason::native_moving_incoming_limits_violated));
  }
  auto suffix = input;
  suffix.moving_replacement.reset();
  suffix.start_state = moving.suffix_start_state;
  if (const auto *authored =
          std::get_if<core::ResolvedJointGoalDTO>(&input.motion)) {
    if (authored->resources.empty() ||
        authored->resources.size() != authored->joint_names.size() ||
        authored->resources.size() != authored->positions_rad.size())
      return invalid();
    core::ResolvedJointGoalDTO resolved{
        binding.resources, binding.compiled_joint_names, captured.value()};
    std::set<std::size_t> selected;
    for (std::size_t index = 0; index < authored->resources.size(); ++index) {
      const auto found =
          std::find(binding.resources.begin(), binding.resources.end(),
                    authored->resources[index]);
      if (found == binding.resources.end() ||
          !finite(authored->positions_rad[index]))
        return invalid();
      const auto offset =
          static_cast<std::size_t>(found - binding.resources.begin());
      if (!selected.insert(offset).second ||
          authored->joint_names[index] != binding.compiled_joint_names[offset])
        return invalid();
      resolved.positions_rad[offset] = authored->positions_rad[index];
    }
    suffix.motion = std::move(resolved);
  }
  return core::Result<RoboPlanCandidateRequestDTO>::Ok(std::move(suffix));
}

// A straight segment start -> goal, interpolated as densify_cartesian_path
// does: position linearly, orientation slerped at the same parameter.
struct LineGeometry final {
  Eigen::Vector3d origin;
  Eigen::Vector3d direction;
  Eigen::Matrix3d start_rotation;
  Eigen::Quaterniond start_orientation;
  Eigen::Quaterniond goal_orientation;
  double length_squared{};
  double turn{};
};

[[nodiscard]] LineGeometry line_geometry(const Eigen::Matrix4d &start,
                                         const Eigen::Matrix4d &goal) {
  LineGeometry line;
  line.origin = start.block<3, 1>(0, 3);
  line.direction = goal.block<3, 1>(0, 3) - line.origin;
  line.start_rotation = start.block<3, 3>(0, 0);
  line.start_orientation = Eigen::Quaterniond(line.start_rotation);
  line.goal_orientation =
      Eigen::Quaterniond(Eigen::Matrix3d(goal.block<3, 3>(0, 0)));
  line.length_squared = line.direction.squaredNorm();
  line.turn = rotation_distance(line.start_rotation, goal.block<3, 3>(0, 0));
  return line;
}

// Translation and rotation error of `pose` from the closest pose on the line.
// Any parameter that meets both tolerances proves the pose, so the
// translation and the rotation projection are tried.
[[nodiscard]] std::pair<double, double>
line_error(const LineGeometry &line, const Eigen::Matrix4d &pose,
           const core::TolerancesDTO &tolerances) {
  const Eigen::Vector3d position = pose.block<3, 1>(0, 3);
  const Eigen::Matrix3d orientation = pose.block<3, 3>(0, 0);
  const std::array parameters{
      line.length_squared > 0.0
          ? std::clamp((position - line.origin).dot(line.direction) /
                           line.length_squared,
                       0.0, 1.0)
          : 0.0,
      line.turn > 0.0
          ? std::clamp(rotation_distance(line.start_rotation, orientation) /
                           line.turn,
                       0.0, 1.0)
          : 0.0};
  std::pair best{std::numeric_limits<double>::infinity(),
                 std::numeric_limits<double>::infinity()};
  double best_score = std::numeric_limits<double>::infinity();
  for (const double s : parameters) {
    const double translation =
        (position - (line.origin + s * line.direction)).norm();
    const double rotation = rotation_distance(
        line.start_orientation.slerp(s, line.goal_orientation)
            .normalized()
            .toRotationMatrix(),
        orientation);
    const double score = std::max(translation / tolerances.translation_tol_m,
                                  rotation / tolerances.rotation_tol_rad);
    if (score < best_score) {
      best_score = score;
      best = {translation, rotation};
    }
  }
  return best;
}

// Where a TCP path must run. Inside the blend zone (a sphere of `zone_m`
// about the shared target `center`) the TCP may leave the lines. Outside it,
// before the zone the TCP stays within the move's tolerances of `approach`,
// after it of `departure`; a null line leaves that side free (a joint move).
// Without a zone (`zone_m` 0) the whole path is the approach.
struct PathProofGeometry final {
  const LineGeometry *approach = nullptr;
  const LineGeometry *departure = nullptr;
  Eigen::Vector3d center = Eigen::Vector3d::Zero();
  double zone_m = 0.0;
};

using JoinFailure = link::ErrorDetailsPlanningFailureJoinFailure;
using JoinPart = link::ErrorDetailsPlanningFailureJoinPart;
using JoinCheck = link::ErrorDetailsPlanningFailureJoinCheck;

// What a blend miss names: the check class, and where available the part of
// the joined path, the failing check and its measured and allowed values
// (m/s, m or rad by the check).
struct JoinFinding final {
  JoinFailure failure = JoinFailure::connector;
  std::optional<JoinPart> part;
  std::optional<JoinCheck> check;
  double measured = 0.0;
  double allowed = 0.0;
};

// A blend miss as one typed refusal: the finding in its details, and the
// refusal behind it, when one refused the joined path, as its cause.
[[nodiscard]] ErrorDTO join_refusal(const JoinFinding &finding,
                                    std::optional<ErrorDTO> cause = std::nullopt) {
  link::ErrorDetailsPlanningFailureT details;
  details.join_failure = finding.failure;
  if (finding.part)
    details.join_part = *finding.part;
  if (finding.check) {
    details.join_check = *finding.check;
    details.join_measured = finding.measured;
    details.join_allowed = finding.allowed;
  }
  auto error = core::MakeError(
      "planning_failed", core::ErrorReason::native_moving_connector_unqualified,
      std::move(details));
  if (cause)
    core::SetCause(error, std::move(*cause));
  return error;
}

struct PathProof final {
  bool within = true;
  double max_translation_error_m = 0.0;
  double max_rotation_error_rad = 0.0;
  // The worst violation (largest error over its allowance), if any.
  std::optional<JoinFinding> worst;
};

// Every sampled pose, plus the motion still possible between samples, keeps
// to `geometry`.
[[nodiscard]] PathProof prove_path(const detail::CartesianInterpolantPath &path,
                                   const PathProofGeometry &geometry,
                                   const core::TolerancesDTO &tolerances) {
  const double translation_budget =
      tolerances.translation_tol_m - path.unsampled_translation_bound_m;
  const double rotation_budget =
      tolerances.rotation_tol_rad - path.unsampled_rotation_bound_rad;
  PathProof proof;
  proof.within = finite_positive(translation_budget) &&
                 finite_positive(rotation_budget);
  double worst_ratio = 1.0;
  bool entered = false;
  for (const auto &pose : path.poses) {
    if (geometry.zone_m > 0.0 &&
        (pose.block<3, 1>(0, 3) - geometry.center).norm() +
                path.unsampled_translation_bound_m <=
            geometry.zone_m) {
      entered = true;
      continue;
    }
    const auto *line = entered ? geometry.departure : geometry.approach;
    if (line == nullptr)
      continue;
    const auto [translation, rotation] = line_error(*line, pose, tolerances);
    proof.max_translation_error_m =
        std::max(proof.max_translation_error_m, translation);
    proof.max_rotation_error_rad =
        std::max(proof.max_rotation_error_rad, rotation);
    if (!(translation <= translation_budget) ||
        !(rotation <= rotation_budget)) {
      proof.within = false;
      const bool turned = rotation / rotation_budget > translation / translation_budget;
      const double ratio = turned ? rotation / rotation_budget
                                  : translation / translation_budget;
      if (!proof.worst || ratio > worst_ratio) {
        worst_ratio = ratio;
        proof.worst = JoinFinding{
            JoinFailure::connector,
            entered ? JoinPart::departure : JoinPart::approach,
            turned ? JoinCheck::line_rotation : JoinCheck::line_translation,
            turned ? rotation : translation,
            turned ? rotation_budget : translation_budget};
      }
    }
  }
  return proof;
}

// A path that leaves its line: the Cartesian proof refusal, its largest
// errors in its details (a moving replacement's stop-first refusal).
[[nodiscard]] ErrorDTO path_refusal(const PathProof &proof) {
  link::ErrorDetailsCartesianPathT details;
  details.max_translation_error_m = proof.max_translation_error_m;
  details.max_rotation_error_rad = proof.max_rotation_error_rad;
  return core::MakeError(
      "unsupported_capability",
      core::ErrorReason::native_moving_cartesian_blend_proof_unavailable,
      std::move(details));
}

// A blend's joined path that leaves a line outside the zone: the worst
// violation as the finding, the Cartesian proof refusal as the cause.
[[nodiscard]] ErrorDTO blend_path_refusal(const PathProof &proof) {
  return join_refusal(proof.worst.value_or(JoinFinding{}), path_refusal(proof));
}

// Whether the quintic connector from `from` to `to` (each knot's P/V/A, as
// the sampler interpolates them) keeps every joint moving the way both its
// ends move. A connector held longer than the path it bridges takes (the
// duration search lengthens it at a fixed landing point) must slow below
// both end speeds to cover the short distance: past about twice that time
// its quintic turns back, and the robot reverses before the landing.
[[nodiscard]] bool connector_keeps_direction(const core::TrajectoryWaypointDTO &from,
                                             const core::TrajectoryWaypointDTO &to) {
  const double duration = to.time_from_start_s - from.time_from_start_s;
  if (!(duration > 0.0))
    return false;
  constexpr int kSamples = 64;
  const auto at = [](const std::vector<double> &values, std::size_t j) {
    return j < values.size() ? values[j] : 0.0;
  };
  for (std::size_t j = 0U; j < from.positions_rad.size(); ++j) {
    const double v0 = at(from.velocities_rad_s, j) * duration;
    const double v1 = at(to.velocities_rad_s, j) * duration;
    if (v0 * v1 < 0.0 || (v0 == 0.0 && v1 == 0.0))
      continue;  // no direction both ends share
    const double sign = v0 + v1 > 0.0 ? 1.0 : -1.0;
    const double h = at(to.positions_rad, j) - from.positions_rad[j];
    const double a0 = at(from.accelerations_rad_s2, j) * duration * duration;
    const double a1 = at(to.accelerations_rad_s2, j) * duration * duration;
    const double c3 = 10.0 * h - 6.0 * v0 - 4.0 * v1 - 1.5 * a0 + 0.5 * a1;
    const double c4 = -15.0 * h + 8.0 * v0 + 7.0 * v1 + 1.5 * a0 - a1;
    const double c5 = 6.0 * h - 3.0 * v0 - 3.0 * v1 - 0.5 * a0 + 0.5 * a1;
    const double tolerance = 1e-9 * (std::abs(v0) + std::abs(v1));
    for (int k = 1; k < kSamples; ++k) {
      const double t = static_cast<double>(k) / kSamples;
      const double velocity =
          v0 + t * (a0 + t * (3.0 * c3 + t * (4.0 * c4 + t * 5.0 * c5)));
      if (sign * velocity < -tolerance)
        return false;
    }
  }
  return true;
}

[[nodiscard]] core::Result<core::TrajectoryDTO> finalize_moving_candidate(
    const RoboPlanCandidateBindingDTO &binding,
    const RoboPlanCandidateRequestDTO &input,
    const ResolvedDynamicsCaps &future_caps,
    const std::shared_ptr<roboplan::Scene> &scene,
    const core::TrajectoryDTO &prefix, core::TrajectoryDTO suffix,
    std::size_t maximum_samples, const RoboPlanCandidateControl &control,
    const PathProofGeometry *geometry = nullptr,
    std::vector<double> entries = {}, JoinFailure *join_failure = nullptr) {
  const double divergence = prefix.waypoints.back().time_from_start_s;
  auto source_caps = resolve_dynamics_caps(
      binding, input.blend ? input.blend->source_per_resource_dynamics_limits
                           : input.moving_replacement->source_per_resource_dynamics_limits);
  if (!source_caps.ok())
    return core::Result<core::TrajectoryDTO>::Err(source_caps.error());
  const detail::CartesianTrajectoryContractInput source_contract{
      binding.compiled_group_name,
      core::compiled_frame_name(input.blend ? input.base_frame : input.moving_replacement->source_base_frame),
      core::compiled_frame_name(input.blend ? input.tcp_frame : input.moving_replacement->source_tcp_frame),
      input.blend ? input.blend->source_speed_profile : input.moving_replacement->source_speed_profile,
      source_caps.value().portable_by_joint};
  const auto future_contract =
      cartesian_contract_input(binding, input, future_caps);
  // A blend's connector lies on the approach half (before the corner middle),
  // which keeps the active move's limits, its TCP cap included (OD-655 (3)).
  const auto &connector_contract =
      input.blend ? source_contract : future_contract;
  const auto contract_control = cartesian_control(control);
  MovingFinalizationMeasurements measurements{input};
  if (prefix.runtime_scale_bounds) {
    const auto positions = check_fixed_piece_positions(
        source_contract.compiled_group_name, scene, native_trajectory(prefix),
        input.tolerances.joint_position_tol_rad, contract_control);
    if (!positions.ok())
      return core::Result<core::TrajectoryDTO>::Err(positions.error());
  }
  auto source_piece = prefix;
  // The Kernel's existing derived bounds cover the retained source. Only the
  // last restricted boundary interval needs a fresh local qualification.
  if (prefix.runtime_scale_bounds && source_piece.waypoints.size() > 2U)
    source_piece.waypoints.erase(source_piece.waypoints.begin(),
                                 source_piece.waypoints.end() - 2);
  measurements.source_points = source_piece.waypoints.size();
  measurements.Record("source_begin");
  auto source = measure_fixed_piece(
      source_contract, scene, native_trajectory(source_piece),
      input.tolerances.joint_position_tol_rad, contract_control, measurements,
      false);
  measurements.Record("source_return");
  measurements.source = false;
  if (!source.ok())
    return core::Result<core::TrajectoryDTO>::Err(source.error());
  if (source.value().correction_ratio > 1.0)
    return fail<core::TrajectoryDTO>(core::MakeError(
        "validation_limits_violation", core::ErrorReason::native_moving_source_limits_violated));
  // Final-time-law suffix evidence certifies retained intervals, never the
  // connector. Splice verifies literal PVA and the explicitly approved <=1ns
  // AND relative-span equivalence for every translated interval.
  if (!suffix.runtime_scale_bounds ||
      !valid_scale_evidence(*suffix.runtime_scale_bounds))
    return fail<core::TrajectoryDTO>(core::MakeError(
        "validation_limits_violation", core::ErrorReason::execution_host_scale_preparation_invalid));
  const auto suffix_bounds = *suffix.runtime_scale_bounds;
  suffix.runtime_scale_bounds.reset();
  const auto velocity_limits =
      scene->getVelocityLimitVectors(binding.compiled_group_name);
  const auto acceleration_limits =
      scene->getAccelerationLimitVectors(binding.compiled_group_name);
  if (!velocity_limits || !acceleration_limits)
    return fail<core::TrajectoryDTO>(core::MakeError(
        "unsupported_capability", core::ErrorReason::native_model_dynamics_limits_unavailable));
  const auto endpoint_limits = resolved_runtime_joint_limits(
      connector_contract, suffix.joint_names, velocity_limits->second,
      acceleration_limits->second);
  const double target_time = suffix.waypoints.back().time_from_start_s;
  for (std::size_t index = 1U; !input.blend && index < suffix.waypoints.size(); ++index) {
    const double from = suffix.waypoints[index - 1U].time_from_start_s;
    const double to = suffix.waypoints[index].time_from_start_s;
    const double middle = from + (to - from) / 2.0;
    if (middle > from && middle < to && middle < target_time)
      entries.push_back(middle);
    if (to < target_time)
      entries.push_back(to);
    if (to >= target_time)
      break;
  }
  const auto nonzero_derivative = [](const auto &values) {
    return std::any_of(values.begin(), values.end(),
                       [](double value) { return value != 0.0; });
  };
  const bool moving_source =
      nonzero_derivative(prefix.waypoints.front().velocities_rad_s) ||
      nonzero_derivative(prefix.waypoints.back().velocities_rad_s) ||
      nonzero_derivative(prefix.waypoints.front().accelerations_rad_s2) ||
      nonzero_derivative(prefix.waypoints.back().accelerations_rad_s2);
  const auto sample_shape = core::validate_trajectory_for_sampling(suffix);
  if (!sample_shape.ok())
    return core::Result<core::TrajectoryDTO>::Err(sample_shape.error());
  core::TrajectorySampleResult entry_state;
  ErrorDTO last = core::MakeError("planning_failed", core::ErrorReason::native_moving_connector_unqualified);
  // A connector within its limits that leaves its line: the caller's
  // existing stop-first fallback then starts the line from rest.
  std::optional<ErrorDTO> line_refusal;
  for (const double entry : entries) {
    ++measurements.entries;
    measurements.entry_s = entry;
    if (auto error = control_error(control, "moving_entry_search"))
      return core::Result<core::TrajectoryDTO>::Err(*error);
    const auto state =
        core::sample_trajectory_prevalidated(suffix, entry, entry_state);
    if (!state.ok())
      return core::Result<core::TrajectoryDTO>::Err(state.error());
    if (moving_source && !nonzero_derivative(entry_state.velocities_rad_s))
      continue;
    core::TrajectoryDTO retained_suffix;
    retained_suffix.resources = suffix.resources;
    retained_suffix.joint_names = suffix.joint_names;
    retained_suffix.waypoints.push_back({entry, entry_state.positions_rad,
                                         entry_state.velocities_rad_s,
                                         entry_state.accelerations_rad_s2});
    for (const auto &point : suffix.waypoints)
      if (point.time_from_start_s > entry)
        retained_suffix.waypoints.push_back(point);
    const auto positions = check_fixed_piece_positions(
        future_contract.compiled_group_name, scene,
        native_trajectory(retained_suffix),
        input.tolerances.joint_position_tol_rad, contract_control);
    if (!positions.ok()) {
      last = positions.error();
      continue;
    }
    // The ordinary suffix's elapsed timing is already derived from its limits.
    // Ratios below suggest new durations only; fixed boundary P/V/A makes the
    // feasibility function non-monotonic, so every suggestion is rebuilt.
    double lower_bound = 0.0;
    const auto &inlet = prefix.waypoints.back();
    for (std::size_t joint = 0; joint < endpoint_limits.size(); ++joint) {
      const auto &limit = endpoint_limits[joint];
      lower_bound = std::max(
          {lower_bound,
           std::abs(entry_state.positions_rad[joint] -
                    inlet.positions_rad[joint]) /
               limit.velocity,
           std::abs(entry_state.velocities_rad_s[joint] -
                    inlet.velocities_rad_s[joint]) /
               ((1.0 - kNominalScalingHeadroom) * limit.acceleration)});
      if (limit.jerk)
        lower_bound = std::max(
            lower_bound, std::abs(entry_state.accelerations_rad_s2[joint] -
                                  inlet.accelerations_rad_s2[joint]) /
                             ((1.0 - kNominalScalingHeadroom) * *limit.jerk));
    }
    double duration = std::max(entry, lower_bound);
    measurements.endpoint_lower_bound_s = lower_bound;
    double previous_ratio = std::numeric_limits<double>::infinity();
    bool chord_search_started = false;
    for (;;) {
      if (auto error = control_error(control, "moving_duration_search"))
        return core::Result<core::TrajectoryDTO>::Err(*error);
      ++measurements.attempts;
      measurements.duration_s = duration;
      measurements.trace_stages = measurements.attempts == 1U;
      if (measurements.attempts <= 128U &&
          (measurements.attempts & (measurements.attempts - 1U)) == 0U)
        measurements.Record("attempt_begin");
      const auto splice_started = std::chrono::steady_clock::now();
      auto composite = core::build_quintic_trajectory_splice(
          prefix, suffix, 0.0, divergence, entry, duration);
      measurements.splice_ns +=
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now() - splice_started)
              .count();
      if (!composite.ok()) {
        if (join_failure) *join_failure = JoinFailure::continuity;
        last = composite.error();
        break;
      }
      if (composite.value().waypoints.size() > maximum_samples) {
        if (join_failure) *join_failure = JoinFailure::limit;
        last = core::MakeError(
            "planning_failed", core::ErrorReason::native_trajectory_shape_invalid);
        break;
      }
      core::TrajectoryDTO future;
      future.resources = composite.value().resources;
      future.joint_names = composite.value().joint_names;
      for (const auto &point : composite.value().waypoints)
        if (point.time_from_start_s >= divergence)
          future.waypoints.push_back(point);
      // Check the connector and its adjacent restricted suffix interval only.
      // Later knots retain the already-qualified suffix PVA/time law.
      // Timestamp translation can move a boundary chord over limit + epsilon;
      // independent final validation then refuses the candidate without motion.
      if (future.waypoints.size() > 3U) future.waypoints.resize(3U);
      measurements.future_points = future.waypoints.size();
      measurements.future_points_total += future.waypoints.size();
      auto changed =
          measure_fixed_piece(connector_contract, scene, native_trajectory(future),
                              input.tolerances.joint_position_tol_rad,
                              contract_control, measurements,
                              core::cartesian_planned(input.motion));
      if (measurements.trace_stages)
        measurements.Record("future_return");
      if (!changed.ok()) {
        last = changed.error();
        break;
      }
      const double ratio = changed.value().correction_ratio;
      measurements.ratio = ratio;
      measurements.next_duration_ratio = changed.value().duration_ratio;
      if (ratio > 1.0) {
        if (join_failure) *join_failure = JoinFailure::limit;
        if (changed.value().chord_correction && !chord_search_started) {
          previous_ratio = std::numeric_limits<double>::infinity();
          chord_search_started = true;
        }
        if (!(ratio < previous_ratio))
          break;
        const double next = std::nextafter(
            duration * changed.value().duration_ratio, std::numeric_limits<double>::infinity());
        if (!finite_positive(next) || !(next > duration))
          break;
        previous_ratio = ratio;
        duration = next;
        continue;
      }
      if (geometry != nullptr) {
        if (join_failure) *join_failure = JoinFailure::connector;
        // The quintic connector is the two knots from the divergence on.
        core::TrajectoryDTO connector;
        connector.resources = composite.value().resources;
        connector.joint_names = composite.value().joint_names;
        for (const auto &point : composite.value().waypoints)
          if (point.time_from_start_s >= divergence &&
              connector.waypoints.size() < 2U)
            connector.waypoints.push_back(point);
        auto sampled = detail::sample_cartesian_interpolant_path(
            future_contract, scene, native_trajectory(connector),
            input.tolerances.translation_tol_m,
            input.tolerances.rotation_tol_rad, contract_control);
        if (!sampled.ok()) {
          last = sampled.error();
          break;
        }
        const auto proof =
            prove_path(sampled.value(), *geometry, input.tolerances);
        if (!proof.within) {
          line_refusal = input.blend ? blend_path_refusal(proof) : path_refusal(proof);
          break;
        }
      }
      // A connector (a blend's or a moving replacement's) never reverses: a
      // longer one only reverses more, so a later landing point is tried
      // instead. Checked after the limits and the line, so a connector that
      // leaves its line keeps that refusal.
      if (future.waypoints.size() < 2U ||
          !connector_keeps_direction(future.waypoints[0], future.waypoints[1])) {
        if (join_failure) *join_failure = JoinFailure::connector;
        break;
      }
      const std::array envelopes{
          core::detail::TrajectoryDynamicsEnvelope{
              source.value().derivatives, source.value().limits,
              std::max(1.0, source.value().velocity_ratio)},
          core::detail::TrajectoryDynamicsEnvelope{
              changed.value().derivatives, changed.value().limits,
              std::max(1.0, changed.value().velocity_ratio)}};
      if (join_failure) *join_failure = JoinFailure::limit;
      const auto prepared =
          core::detail::prepare_fixed_runtime_scaling(envelopes, {4.0, 16.0});
      if (!prepared)
        break;
      const double velocity_ratio = std::max(source.value().velocity_ratio,
                                             changed.value().velocity_ratio);
      const double raw_stop_path_rate =
          velocity_ratio > 0.0 ? 1.0 / velocity_ratio : 1.0;
      if (!finite(raw_stop_path_rate))
        break;
      const double stop_path_rate =
          std::max(1.0, std::nextafter(raw_stop_path_rate, 0.0));
      composite.value().runtime_scale_bounds =
          core::TrajectoryRuntimeScaleBoundsDTO{
              prepared->max_rate_per_s, prepared->max_rate_change_per_s2,
              stop_path_rate, std::nullopt};
      auto &combined = *composite.value().runtime_scale_bounds;
      const auto intersect = [&](const auto &retained) {
        combined.max_rate_per_s =
            std::min(combined.max_rate_per_s, retained.max_rate_per_s);
        combined.max_rate_change_per_s2 = std::min(
            combined.max_rate_change_per_s2, retained.max_rate_change_per_s2);
        combined.max_stop_path_rate =
            std::min(combined.max_stop_path_rate, retained.max_stop_path_rate);
      };
      intersect(suffix_bounds);
      if (prefix.runtime_scale_bounds)
        intersect(*prefix.runtime_scale_bounds);
      if (auto error = control_error(control, "moving_finalization"))
        return core::Result<core::TrajectoryDTO>::Err(*error);
      return composite;
    }
  }
  return core::Result<core::TrajectoryDTO>::Err(
      line_refusal ? std::move(*line_refusal) : std::move(last));
}

// Walk away from the shared target. Only the contiguous part inside the
// zone is eligible. Half travel is measured along the sampled TCP curve.
std::vector<double> blend_times(const detail::CartesianInterpolantPath &path,
                                const Eigen::Vector3d &center, double zone,
                                bool reverse, JoinFailure &failure) {
  const auto count = path.poses.size();
  if (count == 0U || count != path.times_s.size())
    return {};
  const auto index = [&](std::size_t i) { return reverse ? count - 1U - i : i; };
  const auto tcp = [&](std::size_t i) -> Eigen::Vector3d {
    return path.poses[index(i)].block<3, 1>(0, 3);
  };
  if ((tcp(0) - tcp(count - 1U)).isZero(1e-12)) {
    // Distinguish a rotating TCP from zero net travel using the same
    // sampled transforms that qualified the cut, without another FK pass.
    bool rotates = false;
    bool stationary = true;
    for (std::size_t i = 1U; i < count; ++i) {
      stationary = stationary && (tcp(i) - tcp(0)).isZero(1e-12);
      rotates = rotates || !(path.poses[i].block<3, 3>(0, 0) -
                             path.poses.front().block<3, 3>(0, 0)).isZero(1e-12);
    }
    failure = stationary && rotates ? JoinFailure::pure_rotation : JoinFailure::zero_translation;
    return {};
  }
  if (count < 3U) return {};
  double travel = 0.0;
  for (std::size_t i = 1; i < count; ++i)
    travel += (tcp(i) - tcp(i - 1U)).norm();
  if (!finite_positive(travel))
    return {};
  std::vector<double> times;
  double distance = 0.0;
  for (std::size_t i = 1; i + 1U < count; ++i) {
    distance += (tcp(i) - tcp(i - 1U)).norm();
    if (distance > travel / 2.0 || (tcp(i) - center).norm() > zone)
      break;
    if (distance > 0.0)
      times.push_back(path.times_s[index(i)]);
  }
  return times;
}

// One move's limits on its side of a blend's corner, as TOPP-RA bounds:
// joint velocities, joint accelerations within the nominal share (as fast
// timing) and the TCP speed target (none without a TCP cap).
struct BlendSide final {
  Eigen::VectorXd velocity;
  Eigen::VectorXd acceleration;
  std::optional<detail::TcpPathVelocityBound> tcp;
};
using BlendSides = std::array<BlendSide, 2>;

// Path speed bound: the approach side's limits before the corner middle (path
// parameter `middle`), the departure side's from it on.
class BlendPathVelocity final : public toppra::LinearConstraint {
public:
  BlendPathVelocity(const BlendSides &sides, double middle)
      : toppra::LinearConstraint(0, 0, true, false, true), sides_(sides),
        middle_(middle) {}

  // The middle ends the approach half's last segment and starts the
  // departure half's first: both sides' bounds hold there.
  [[nodiscard]] double at(const toppra::GeometricPath &path, double s) const {
    if (s == middle_)
      return std::min(at_side(path, s, sides_[0]), at_side(path, s, sides_[1]));
    return at_side(path, s, sides_[s < middle_ ? 0U : 1U]);
  }

private:
  [[nodiscard]] static double at_side(const toppra::GeometricPath &path, double s,
                                      const BlendSide &side) {
    const toppra::Vector tangent = path.eval_single(s, 1);
    double rate = 1e8;  // toppra's own ceiling for an unbounded path speed
    for (Eigen::Index k = 0; k < tangent.size(); ++k)
      if (tangent[k] != 0.0)
        rate = std::min(rate, side.velocity[k] / std::abs(tangent[k]));
    if (side.tcp)
      rate = std::min(rate, (*side.tcp)(path.eval_single(s, 0), tangent));
    return rate;
  }

  void computeParams_impl(const toppra::GeometricPath &path,
                          const toppra::Vector &gridpoints, toppra::Vectors &,
                          toppra::Vectors &, toppra::Vectors &,
                          toppra::Matrices &, toppra::Vectors &,
                          toppra::Bounds &, toppra::Bounds &xbound) override {
    for (Eigen::Index i = 0; i < gridpoints.size(); ++i) {
      const double rate = at(path, gridpoints[i]);
      auto &bound = xbound[static_cast<std::size_t>(i)];
      bound[0] = 0.0;
      bound[1] = rate * rate;
    }
  }

  const BlendSides &sides_;
  double middle_;
};

// Joint acceleration |q'(s) s'' + q''(s) s'^2| within the side's limits,
// normalized so one constant F/g serves both sides.
class BlendJointAcceleration final : public toppra::LinearConstraint {
public:
  BlendJointAcceleration(const BlendSides &sides, double middle)
      : toppra::LinearConstraint(2 * sides[0].acceleration.size(),
                                 sides[0].acceleration.size(), true, false,
                                 false),
        sides_(sides), middle_(middle) {}

private:
  void computeParams_impl(const toppra::GeometricPath &path,
                          const toppra::Vector &gridpoints, toppra::Vectors &a,
                          toppra::Vectors &b, toppra::Vectors &c,
                          toppra::Matrices &F, toppra::Vectors &g,
                          toppra::Bounds &, toppra::Bounds &) override {
    const Eigen::Index n = nbVariables();
    F[0].setZero();
    F[0].topRows(n).setIdentity();
    F[0].bottomRows(n).diagonal().setConstant(-1.0);
    g[0].setOnes();
    for (Eigen::Index i = 0; i < gridpoints.size(); ++i) {
      const auto k = static_cast<std::size_t>(i);
      // At the middle both sides' limits hold (it ends and starts a half).
      const Eigen::VectorXd limit =
          gridpoints[i] == middle_
              ? sides_[0].acceleration.cwiseMin(sides_[1].acceleration).eval()
              : sides_[gridpoints[i] < middle_ ? 0U : 1U].acceleration;
      a[k] = path.eval_single(gridpoints[i], 1).cwiseQuotient(limit);
      b[k] = path.eval_single(gridpoints[i], 2).cwiseQuotient(limit);
      c[k].setZero();
    }
  }

  const BlendSides &sides_;
  double middle_;
};

// RoboPlan's line+arc path rounds every waypoint with an arc that reaches
// at most half of either adjacent segment, while the turn there follows the
// longer one: next to a much shorter segment the arc's radius collapses and
// TOPP-RA must nearly stop for its curvature. A blend's waypoints are samples
// of A and B (and the cut and zone states between them), so such a short
// segment is a sampling accident, not geometry: a waypoint closer than half
// the median spacing to the last kept one is dropped. The first and last
// waypoints and `pinned` (a joint corner) stay; a pinned waypoint replaces a
// crowded predecessor instead.
//
// A waypoint where the path runs on straight is dropped too (pinned ones
// stay): there RoboPlan's arc is degenerate. Its turn angle comes from
// acos of the chords' dot product, which rounding keeps above its own
// straight threshold (1e-9 rad) when the chord directions are equal to
// working precision; their difference, whose direction places the arc's
// centre, is then zero, so the centre falls on the waypoint while the radius
// (half chord over tan of half the angle) reaches about 1e5: points on that
// arc lie about the radius away from the path (P05-like blends sampled knots
// 6e4 to 9e4 rad off). Below 1e-6 rad of turn the direction difference is
// far above rounding, and the dropped point lies on the line between its
// neighbours.
void thin_crowded_waypoints(toppra::Vectors &waypoints,
                            const Eigen::VectorXd *pinned) {
  if (waypoints.size() < 3U)
    return;
  std::vector<double> gaps;
  gaps.reserve(waypoints.size() - 1U);
  for (std::size_t i = 1U; i < waypoints.size(); ++i)
    gaps.push_back((waypoints[i] - waypoints[i - 1U]).norm());
  const auto median = gaps.begin() + static_cast<std::ptrdiff_t>(gaps.size() / 2U);
  std::nth_element(gaps.begin(), median, gaps.end());
  const double minimum = 0.5 * *median;
  const auto is_pinned = [&](const Eigen::VectorXd &point) {
    return pinned != nullptr && point == *pinned;
  };
  toppra::Vectors kept{waypoints.front()};
  kept.reserve(waypoints.size());
  for (std::size_t i = 1U; i < waypoints.size(); ++i) {
    const bool keep = i + 1U == waypoints.size() || is_pinned(waypoints[i]);
    if ((waypoints[i] - kept.back()).norm() >= minimum) {
      kept.push_back(waypoints[i]);
    } else if (keep) {
      if (kept.size() > 1U && !is_pinned(kept.back()))
        kept.back() = waypoints[i];
      else
        kept.push_back(waypoints[i]);
    }
  }
  constexpr double kStraightTurn = 1e-6;
  toppra::Vectors bent{kept.front()};
  bent.reserve(kept.size());
  for (std::size_t i = 1U; i + 1U < kept.size(); ++i) {
    const Eigen::VectorXd in = (kept[i] - bent.back()).normalized();
    const Eigen::VectorXd out = (kept[i + 1U] - kept[i]).normalized();
    if (is_pinned(kept[i]) || !((out - in).norm() < kStraightTurn))
      bent.push_back(kept[i]);
  }
  bent.push_back(kept.back());
  waypoints = std::move(bent);
}

// A blend's joined path from the cut, timed in one TOPP-RA pass over
// RoboPlan's line+arc path through `waypoints`: it starts at A's speed along
// the path and ends at rest; the corner speed follows from its curvature and
// the limits of each side (BlendSides, switched at the gridpoint closest to
// `corner`, inside one line or arc). That gridpoint's time is a sample of the result, `switch_knot`:
// the one switch the time law's certification, the joined path's reported
// split and final validation all use.
[[nodiscard]] core::Result<roboplan::JointTrajectory> time_blend_path(
    const std::vector<std::string> &joint_names,
    const toppra::Vectors &waypoints, double deviation,
    const Eigen::VectorXd &corner, const BlendSides &sides,
    const Eigen::VectorXd &start_velocity,
    const RoboPlanCandidateComputerConfig &config,
    const RoboPlanCandidateControl &control, std::size_t &switch_knot) {
  const auto unparameterized = [] {
    return fail<roboplan::JointTrajectory>(core::MakeError(
        "planning_failed",
        core::ErrorReason::native_time_parameterization_failed));
  };
  if (auto error = control_error(control, "blend_time_parameterization"))
    return core::Result<roboplan::JointTrajectory>::Err(std::move(*error));
  const auto path =
      std::make_shared<roboplan::LinearBlendPath>(waypoints, deviation);
  // As RoboPlan's LinearBlend timing: a grid point on every line/arc junction.
  const toppra::Vector boundaries = path->segmentBoundaries();
  const toppra::Vector proposed =
      path->proposeGridpoints(1.0e-5, 100, 0.02, 100, boundaries);
  if (proposed.size() < 2)
    return unparameterized();
  const auto distance_to_corner = [&](double s) {
    return (path->eval_single(s, 0) - corner).norm();
  };
  Eigen::Index nearest = 0;
  for (Eigen::Index i = 1; i < proposed.size(); ++i)
    if (distance_to_corner(proposed[i]) < distance_to_corner(proposed[nearest]))
      nearest = i;
  // The switch is a grid point inside one line or arc, never on a junction:
  // there the path's curvature jumps, and the knot sampled at the switch
  // would take one side's curvature for both. A junction closest to the
  // corner gives way to the middle of its grid interval toward the corner
  // (no junction lies inside a grid interval).
  std::vector<double> grid(proposed.data(), proposed.data() + proposed.size());
  double middle = proposed[nearest];
  if (std::find(boundaries.data(), boundaries.data() + boundaries.size(),
                middle) != boundaries.data() + boundaries.size()) {
    Eigen::Index neighbour = nearest == 0 ? 1 : nearest - 1;
    if (nearest > 0 && nearest + 1 < proposed.size() &&
        distance_to_corner(proposed[nearest + 1]) <
            distance_to_corner(proposed[nearest - 1]))
      neighbour = nearest + 1;
    middle = 0.5 * (proposed[nearest] + proposed[neighbour]);
    grid.insert(grid.begin() + std::max(nearest, neighbour), middle);
  }
  const toppra::Vector gridpoints = Eigen::Map<const toppra::Vector>(
      grid.data(), static_cast<Eigen::Index>(grid.size()));
  const auto velocity = std::make_shared<BlendPathVelocity>(sides, middle);
  const auto acceleration =
      std::make_shared<BlendJointAcceleration>(sides, middle);
  // A's speed along the path at the cut, just inside the bound there.
  const double start_rate =
      std::clamp(start_velocity.dot(path->eval_single(0.0, 1)), 0.0,
                 (1.0 - 1e-9) * velocity->at(*path, 0.0));
  std::shared_ptr<toppra::algorithm::TOPPRA> algorithm;
  bool solved = false;
  // As RoboPlan: collocation only where interpolation fails numerically.
  for (const auto type : {toppra::DiscretizationType::Interpolation,
                          toppra::DiscretizationType::Collocation}) {
    if (auto error = control_error(control, "blend_time_parameterization"))
      return core::Result<roboplan::JointTrajectory>::Err(std::move(*error));
    acceleration->discretizationType(type);
    algorithm = std::make_shared<toppra::algorithm::TOPPRA>(
        toppra::LinearConstraintPtrs{velocity, acceleration}, path);
    algorithm->setGridpoints(gridpoints);
    // toppra 0.6 seeds its forward pass with the start value as given, in
    // its squared-path-speed variable (the end value it squares itself).
    if (algorithm->computePathParametrization(start_rate * start_rate, 0.0) ==
        toppra::ReturnCode::OK) {
      solved = true;
      break;
    }
  }
  if (!solved)
    return unparameterized();
  const auto &data = algorithm->getParameterizationData();
  const toppra::parametrizer::ConstAccel timed(path, data.gridpoints,
                                               data.parametrization);
  const double end = timed.pathInterval()[1];
  const double period = config.trajectory_sample_period_s;
  const double count = std::ceil(end / period) + 1.0;
  if (!finite_positive(end) ||
      !(count <= static_cast<double>(config.maximum_trajectory_samples)))
    return fail<roboplan::JointTrajectory>(core::MakeError(
        "planning_failed", core::ErrorReason::native_trajectory_shape_invalid));
  // The plain grid at the sample period, shifted so that one knot is the
  // switch gridpoint's time: as many samples as the plain grid, every step
  // the period except the first and the last (half a period up to one and
  // a half).
  const auto &timed_grid = data.gridpoints;
  const auto at_middle = std::find(
      timed_grid.data(), timed_grid.data() + timed_grid.size(), middle);
  if (at_middle == timed_grid.data() + timed_grid.size())
    return unparameterized();
  const double switch_s =
      timed.getTimes()[static_cast<Eigen::Index>(at_middle - timed_grid.data())];
  if (!(switch_s > 0.0 && switch_s < end))
    return unparameterized();
  std::vector<double> samples{0.0};
  samples.reserve(static_cast<std::size_t>(count) + 1U);
  for (double i = std::floor(switch_s / period); i >= 1.0; i -= 1.0)
    if (const double time = switch_s - i * period; time >= 0.5 * period)
      samples.push_back(time);
  switch_knot = samples.size();
  samples.push_back(switch_s);
  for (double i = 1.0; end - (switch_s + i * period) >= 0.5 * period; i += 1.0)
    samples.push_back(switch_s + i * period);
  samples.push_back(end);
  if (!(samples.size() <= config.maximum_trajectory_samples))
    return fail<roboplan::JointTrajectory>(core::MakeError(
        "planning_failed", core::ErrorReason::native_trajectory_shape_invalid));
  const toppra::Vector times = Eigen::Map<const toppra::Vector>(
      samples.data(), static_cast<Eigen::Index>(samples.size()));
  roboplan::JointTrajectory trajectory;
  trajectory.joint_names = joint_names;
  trajectory.times.assign(times.data(), times.data() + times.size());
  trajectory.positions = timed.eval(times, 0);
  trajectory.velocities = timed.eval(times, 1);
  trajectory.accelerations = timed.eval(times, 2);
  trajectory.positions.back() = waypoints.back();
  trajectory.velocities.back().setZero();
  trajectory.accelerations.back().setZero();
  return core::Result<roboplan::JointTrajectory>::Ok(std::move(trajectory));
}

// Certify the joined path's P/V/A curve once, each side against its own move's
// limits (approach knots up to `middle`, departure from it), then stretch all
// of it together as prepare_candidate_time_law does for a joint move.
// `side_stretch`, when given, receives the stretch each side alone needs.
[[nodiscard]] core::Result<core::TrajectoryRuntimeScaleBoundsDTO>
prepare_blend_time_law(
    const std::array<detail::CartesianTrajectoryContractInput, 2> &contracts,
    std::size_t middle, const std::shared_ptr<roboplan::Scene> &scene,
    roboplan::JointTrajectory &trajectory,
    const Eigen::VectorXd &model_velocity_limits,
    const Eigen::VectorXd &model_acceleration_limits,
    const CartesianPlanningControl &control,
    std::array<double, 2> *side_stretch = nullptr) {
  const auto incomplete = [] {
    return fail<core::TrajectoryRuntimeScaleBoundsDTO>(core::MakeError(
        "validation_limits_violation",
        core::ErrorReason::execution_host_scale_preparation_invalid));
  };
  const auto count = trajectory.positions.size();
  if (middle == 0U || middle + 1U >= count || trajectory.times.size() != count ||
      trajectory.velocities.size() != count ||
      trajectory.accelerations.size() != count)
    return incomplete();
  std::array<std::vector<core::detail::TrajectoryDerivativeBounds>, 2>
      derivatives;
  std::array<std::vector<core::detail::TrajectoryDerivativeLimits>, 2> limits;
  std::array<double, 2> minimum{1.0, 1.0};
  double velocity_ratio = 0.0;
  for (std::size_t side = 0U; side < 2U; ++side) {
    const auto first = side == 0U ? 0U : middle;
    const auto last = side == 0U ? middle + 1U : count;
    roboplan::JointTrajectory piece;
    piece.joint_names = trajectory.joint_names;
    piece.times.assign(trajectory.times.begin() + first,
                       trajectory.times.begin() + last);
    piece.positions.assign(trajectory.positions.begin() + first,
                           trajectory.positions.begin() + last);
    piece.velocities.assign(trajectory.velocities.begin() + first,
                            trajectory.velocities.begin() + last);
    piece.accelerations.assign(trajectory.accelerations.begin() + first,
                               trajectory.accelerations.begin() + last);
    auto joint = detail::measure_cartesian_joint_dynamics_envelope(
        contracts[side], piece,
        std::span<const double>(
            model_velocity_limits.data(),
            static_cast<std::size_t>(model_velocity_limits.size())),
        std::span<const double>(
            model_acceleration_limits.data(),
            static_cast<std::size_t>(model_acceleration_limits.size())),
        control);
    if (!joint.ok())
      return core::Result<core::TrajectoryRuntimeScaleBoundsDTO>::Err(
          joint.error());
    if (!joint.value().complete)
      return incomplete();
    derivatives[side] = std::move(joint.value().joint_derivatives);
    limits[side] = resolved_runtime_joint_limits(
        contracts[side], trajectory.joint_names, model_velocity_limits,
        model_acceleration_limits);
    if (derivatives[side].size() != limits[side].size())
      return incomplete();
    for (std::size_t i = 0; i < derivatives[side].size(); ++i)
      velocity_ratio = std::max(velocity_ratio, derivatives[side][i].velocity /
                                                    limits[side][i].velocity);
    if (contracts[side].speed_profile.max_tcp_linear_speed_mps) {
      const auto chord = detail::measure_tcp_chord_speed_ratio(
          contracts[side], scene, piece, control);
      if (!chord.ok())
        return core::Result<core::TrajectoryRuntimeScaleBoundsDTO>::Err(
            chord.error());
      velocity_ratio = std::max(velocity_ratio, chord.value());
      minimum[side] =
          std::max(1.0, chord.value() / detail::kTcpSpeedTargetFraction);
    }
  }
  const std::array envelopes{
      core::detail::TrajectoryDynamicsEnvelope{derivatives[0], limits[0],
                                               minimum[0]},
      core::detail::TrajectoryDynamicsEnvelope{derivatives[1], limits[1],
                                               minimum[1]}};
  const auto prepared = core::detail::prepare_runtime_scaling(
      envelopes, kNominalScalingHeadroom, {4.0, 16.0});
  if (!prepared)
    return incomplete();
  const double multiplier = prepared->trajectory_time_multiplier;
  if (side_stretch)
    for (std::size_t side = 0U; side < 2U; ++side) {
      const auto alone = core::detail::prepare_runtime_scaling(
          std::span(&envelopes[side], 1U), kNominalScalingHeadroom, {4.0, 16.0});
      (*side_stretch)[side] = alone ? alone->trajectory_time_multiplier : multiplier;
    }
  const double raw_stop_path_rate =
      velocity_ratio > 0.0 ? multiplier / velocity_ratio : 1.0;
  if (!std::isfinite(velocity_ratio) || !finite_positive(multiplier) ||
      !std::isfinite(raw_stop_path_rate))
    return incomplete();
  scale_trajectory_time(trajectory, multiplier);
  return core::Result<core::TrajectoryRuntimeScaleBoundsDTO>::Ok(
      {prepared->scale_bounds.max_rate_per_s,
       prepared->scale_bounds.max_rate_change_per_s2,
       std::max(1.0, std::nextafter(raw_stop_path_rate, 0.0)), multiplier});
}

// A blend joins the active move A and its successor B through one geometric
// corner. Outside the zone each linear move keeps to its line; inside it the
// corner is free within the zone. A's tail from the cut, the corner and B's
// head are timed together (time_blend_path), so the corner speed follows
// from curvature and limits, not from A's stop and B's start.
core::Result<core::TrajectoryDTO> blend_candidate(
    const RoboPlanCandidateBindingDTO &binding,
    const RoboPlanCandidateRequestDTO &input,
    const ResolvedDynamicsCaps &caps,
    const std::shared_ptr<roboplan::Scene> &scene,
    const RoboPlanCandidateComputerConfig &config,
    const RoboPlanCandidateControl &control, const core::CartesianPathDTO *line,
    std::optional<core::BlendSplitDTO> *split) {
  using Result = core::Result<core::TrajectoryDTO>;
  const auto maximum_samples = config.maximum_trajectory_samples;
  const auto &blend = *input.blend;
  const auto &active = blend.active;
  const auto &successor = blend.successor;
  const auto valid = [&](const core::TrajectoryDTO &trajectory) {
    return trajectory.resources == binding.resources &&
           trajectory.joint_names == binding.compiled_joint_names &&
           trajectory.waypoints.size() >= 2U &&
           trajectory.waypoints.size() <= maximum_samples &&
           trajectory.waypoints.front().time_from_start_s == 0.0 &&
           trajectory.runtime_scale_bounds &&
           valid_scale_evidence(*trajectory.runtime_scale_bounds) &&
           core::validate_trajectory_for_sampling(trajectory).ok();
  };
  const auto start = core::angular_position_projection(input.start_state);
  const auto &speed = blend.source_speed_profile;
  if (input.moving_replacement || !finite_positive(blend.blend_zone_m) ||
      !finite_positive(speed.velocity_scale) || speed.velocity_scale > 1.0 ||
      !finite_positive(speed.acceleration_scale) || speed.acceleration_scale > 1.0 ||
      (speed.max_tcp_linear_speed_mps &&
       !finite_positive(*speed.max_tcp_linear_speed_mps)) ||
      !finite_nonnegative(blend.minimum_cut_s) || !valid(active) ||
      !valid(successor) || !start.ok() ||
      start.value() != active.waypoints.back().positions_rad ||
      start.value() != successor.waypoints.front().positions_rad)
    return fail<core::TrajectoryDTO>(core::MakeError(
        "invalid_request", core::ErrorReason::native_moving_source_invalid));

  const auto contract = cartesian_contract_input(binding, input, caps);
  const auto contract_control = cartesian_control(control);
  const auto sample = [&](const core::TrajectoryDTO &trajectory) {
    return detail::sample_cartesian_interpolant_path(
        contract, scene, native_trajectory(trajectory),
        input.tolerances.translation_tol_m, input.tolerances.rotation_tol_rad,
        contract_control);
  };
  auto a = sample(active);
  if (!a.ok())
    return Result::Err(a.error());
  auto b = sample(successor);
  if (!b.ok())
    return Result::Err(b.error());
  auto failure = JoinFailure::connector;
  // A miss names its check (`join_failure`), where known the part and the
  // failing check's numbers, and the refusal behind it as its typed cause.
  const auto refused = [&](std::optional<ErrorDTO> cause = std::nullopt,
                           std::optional<JoinPart> part = std::nullopt) {
    JoinFinding finding;
    finding.failure = failure;
    finding.part = part;
    return fail<core::TrajectoryDTO>(join_refusal(finding, std::move(cause)));
  };
  if (a.value().poses.empty())
    return refused();
  const Eigen::Matrix4d target = a.value().poses.back();
  const Eigen::Vector3d center = target.block<3, 1>(0, 3);
  const auto cuts = blend_times(a.value(), center, blend.blend_zone_m, true, failure);
  if (cuts.empty()) return refused();
  const auto exits = blend_times(b.value(), center, blend.blend_zone_m, false, failure);
  if (exits.empty())
    return refused();

  // A's limits on the approach half, B's on the departure half, each TCP cap
  // included (OD-655 (3)); final validation splits them at the same corner
  // middle (BlendSplitDTO::switch_s).
  auto source_caps =
      resolve_dynamics_caps(binding, blend.source_per_resource_dynamics_limits);
  if (!source_caps.ok())
    return Result::Err(source_caps.error());
  const std::array contracts{
      detail::CartesianTrajectoryContractInput{
          binding.compiled_group_name, contract.compiled_base_frame,
          contract.compiled_tcp_frame, blend.source_speed_profile,
          source_caps.value().portable_by_joint},
      contract};
  const auto model_velocity =
      scene->getVelocityLimitVectors(binding.compiled_group_name);
  const auto model_acceleration =
      scene->getAccelerationLimitVectors(binding.compiled_group_name);
  if (!model_velocity || !model_acceleration)
    return fail<core::TrajectoryDTO>(core::MakeError(
        "unsupported_capability",
        core::ErrorReason::native_model_dynamics_limits_unavailable));
  BlendSides sides;
  for (std::size_t side = 0U; side < 2U; ++side) {
    const auto limits = resolved_runtime_joint_limits(
        contracts[side], binding.compiled_joint_names, model_velocity->second,
        model_acceleration->second);
    const auto width = static_cast<Eigen::Index>(limits.size());
    sides[side].velocity.resize(width);
    sides[side].acceleration.resize(width);
    for (Eigen::Index k = 0; k < width; ++k) {
      const auto &limit = limits[static_cast<std::size_t>(k)];
      sides[side].velocity[k] = limit.velocity;
      sides[side].acceleration[k] =
          (1.0 - kNominalScalingHeadroom) * limit.acceleration;
    }
    if (contracts[side].speed_profile.max_tcp_linear_speed_mps) {
      sides[side].tcp = detail::make_tcp_speed_path_velocity_bound(
          contracts[side], side == 1U ? line : nullptr, scene);
      if (!sides[side].tcp)
        return fail<core::TrajectoryDTO>(core::MakeError(
            "validation_limits_violation",
            core::ErrorReason::execution_host_scale_preparation_invalid));
    }
  }

  // The cut is A's zone entry, or the start of A's final deceleration when
  // that comes first: up to it A runs as the joined path does, and the latest
  // such cut leaves the most time to send the joined path. A decelerates at a
  // knot where it stands or where its speed falls at more than a tenth of
  // its smallest acceleration limit (its ramps run near a limit; a cruise
  // held at the TCP cap changes joint speed far slower). A miss is an exact
  // stop; a cut at or before minimum_cut_s is refused.
  constexpr double kDecelerationShare = 0.1;
  const double deceleration =
      kDecelerationShare * sides[0].acceleration.minCoeff();
  const auto decelerating = [&](std::size_t index) {
    const auto &point = active.waypoints[index];
    const Eigen::VectorXd velocity = eigen_vector(point.velocities_rad_s);
    const double speed = velocity.norm();
    return speed == 0.0 ||
           velocity.dot(eigen_vector(point.accelerations_rad_s2)) <
               -deceleration * speed;
  };
  std::size_t ramp = active.waypoints.size() - 1U;
  while (ramp > 0U && decelerating(ramp))
    --ramp;
  // Each linear side's line. A runs on its straight line when its TCP path
  // does (a joint move whose TCP runs straight counts alike).
  const auto approach_line = line_geometry(a.value().poses.front(), target);
  const bool active_linear =
      prove_path(a.value(), {&approach_line, &approach_line}, input.tolerances)
          .within;
  std::optional<LineGeometry> departure_line;
  if (line)
    departure_line = line_geometry(native_pose(line->waypoints.front()),
                                   native_pose(line->waypoints.back()));
  const PathProofGeometry geometry{
      active_linear ? &approach_line : nullptr,
      departure_line ? &*departure_line : nullptr, center, blend.blend_zone_m};

  const double cut =
      std::min(cuts.back(), active.waypoints[ramp].time_from_start_s);
  if (!(cut > blend.minimum_cut_s) || !(cut > 0.0))
    return refused();
  if (auto error = control_error(control, "blend_cut"))
    return Result::Err(*error);
  core::TrajectorySampleResult seam;
  if (const auto sampled = core::sample_trajectory_prevalidated(active, cut, seam);
      !sampled.ok())
    return Result::Err(sampled.error());
  const Eigen::VectorXd cut_q = eigen_vector(seam.positions_rad);
  const Eigen::VectorXd cut_v = eigen_vector(seam.velocities_rad_s);
  if (cut_v.isZero(0.0))
    return refused();
  core::TrajectoryDTO prefix;
  prefix.resources = active.resources;
  prefix.joint_names = active.joint_names;
  prefix.runtime_scale_bounds = active.runtime_scale_bounds;
  for (const auto &point : active.waypoints) {
    if (point.time_from_start_s >= cut)
      break;
    prefix.waypoints.push_back(point);
  }
  prefix.waypoints.push_back({cut, seam.positions_rad, seam.velocities_rad_s,
                              seam.accelerations_rad_s2});

  toppra::Vectors waypoints;
  Eigen::VectorXd corner_q;
  double deviation = 0.0;
  if (line && active_linear) {
    // Cartesian corner: A's line, the arc tangent to both lines where they
    // meet the zone (densify_cartesian_path; at most half of either move),
    // B's line. It is tracked from A's start, so the arc reaches the whole
    // zone; the tracked part up to the cut is dropped. The path starts at
    // the first tracked sample past the cut, not at A's state there: that
    // state lies on A's interpolant, slightly off the tracked samples, and
    // the kink to the first sample (rounded within half that short chord)
    // made a curvature whose joint acceleration A's speed could not meet.
    // The connector bridges A's state at the cut onto the path.
    auto corner = *line;
    corner.waypoints = {portable_pose(a.value().poses.front()),
                        line->waypoints.front(), line->waypoints.back()};
    corner.blend_radii_m = {0.0, blend.blend_zone_m, 0.0};
    auto from = input;
    from.blend.reset();
    from.start_state.positions.clear();
    for (const double value : active.waypoints.front().positions_rad)
      from.start_state.positions.emplace_back(core::AngularPositionDTO{value});
    from.start_state.velocities.reset();
    core::TrajectoryRuntimeScaleBoundsDTO tracked_bounds;
    std::vector<double> milestones;
    core::CartesianFidelityMetricsDTO tracked_fidelity;
    auto tracked = plan_cartesian_candidate(scene, binding, from, corner, caps,
                                            config, control, tracked_bounds,
                                            milestones, tracked_fidelity);
    if (!tracked.ok())
      return Result::Err(tracked.error());
    const auto &ik = tracked.value();
    if (milestones.size() != 3U || ik.positions.empty() ||
        ik.times.size() != ik.positions.size())
      return fail<core::TrajectoryDTO>(core::MakeError(
          "cartesian_incomplete",
          core::ErrorReason::cartesian_waypoint_correspondence_invalid));
    const auto at_corner =
        std::lower_bound(ik.times.begin(), ik.times.end(), milestones[1]);
    corner_q = ik.positions[std::min(
        static_cast<std::size_t>(at_corner - ik.times.begin()),
        ik.positions.size() - 1U)];
    const auto tcp_position = [&](const Eigen::VectorXd &q) -> Eigen::Vector3d {
      return scene
          ->forwardKinematics(
              scene->toFullJointPositions(binding.compiled_group_name, q),
              contract.compiled_tcp_frame, contract.compiled_base_frame)
          .block<3, 1>(0, 3);
    };
    const Eigen::Vector3d origin = approach_line.origin;
    const double reached = (tcp_position(cut_q) - origin).norm();
    std::size_t next = 0U;
    while (next < ik.positions.size() &&
           (tcp_position(ik.positions[next]) - origin).norm() <= reached)
      ++next;
    waypoints.insert(waypoints.end(),
                     ik.positions.begin() + static_cast<std::ptrdiff_t>(next),
                     ik.positions.end());
    // RoboPlan's own deviation for line+arc timing of a tracked path.
    deviation = roboplan::CartesianPlannerOptions{}.toppra_blend_deviation;
  } else {
    // Joint-space corner: A's state at the cut and its samples to its zone
    // entry, the shared target, B's samples from its zone exit. The
    // line+arc path rounds the target within the two chords inside the
    // zone (at most half of either).
    waypoints.push_back(cut_q);
    core::TrajectorySampleResult zone_entry;
    core::TrajectorySampleResult zone_exit;
    if (const auto sampled =
            core::sample_trajectory_prevalidated(active, cuts.back(), zone_entry);
        !sampled.ok())
      return Result::Err(sampled.error());
    if (const auto sampled = core::sample_trajectory_prevalidated(
            successor, exits.back(), zone_exit);
        !sampled.ok())
      return Result::Err(sampled.error());
    for (const auto &point : active.waypoints)
      if (point.time_from_start_s > cut &&
          point.time_from_start_s < cuts.back())
        waypoints.push_back(eigen_vector(point.positions_rad));
    const Eigen::VectorXd entry_q = eigen_vector(zone_entry.positions_rad);
    const Eigen::VectorXd exit_q = eigen_vector(zone_exit.positions_rad);
    corner_q = eigen_vector(active.waypoints.back().positions_rad);
    waypoints.push_back(entry_q);
    waypoints.push_back(corner_q);
    waypoints.push_back(exit_q);
    for (const auto &point : successor.waypoints)
      if (point.time_from_start_s > exits.back())
        waypoints.push_back(eigen_vector(point.positions_rad));
    deviation = (entry_q - corner_q).norm() + (exit_q - corner_q).norm();
  }
  thin_crowded_waypoints(waypoints,
                         line && active_linear ? nullptr : &corner_q);
  if (waypoints.size() < 2U)
    return refused();

  std::size_t middle = 0U;
  auto timed = time_blend_path(binding.compiled_joint_names, waypoints,
                               deviation, corner_q, sides, cut_v, config,
                               control, middle);
  if (!timed.ok()) {
    if (!core::HasReason(timed.error(),
                         core::ErrorReason::native_time_parameterization_failed))
      return Result::Err(timed.error());
    failure = JoinFailure::limit;
    return refused(timed.error(), JoinPart::corner);
  }
  auto &curve = timed.value();
  if (const auto error = detail::validate_cartesian_trajectory_output(
          curve, binding.compiled_joint_names, contract_control))
    return Result::Err(*error);
  if (middle == 0U || middle + 1U >= curve.positions.size())
    return refused();
  // One stretch for the whole path would slow A's side for B's limits (or
  // B's for A's). When the sides need different stretches, the path is timed
  // once more with each side's limits slowed by its own stretch (velocity
  // and TCP speed by it, acceleration by its square: as that side stretched
  // alone), so each side runs as fast as its own limits allow and the time
  // law below stretches by about one.
  std::array<double, 2> stretch{1.0, 1.0};
  {
    auto measured = curve;
    if (const auto first = prepare_blend_time_law(
            contracts, middle, scene, measured, model_velocity->second,
            model_acceleration->second, contract_control, &stretch);
        !first.ok())
      return Result::Err(first.error());
  }
  // The path stretched as one, kept for a connector that cannot reach the
  // per-side timing (below).
  std::optional<std::pair<roboplan::JointTrajectory, std::size_t>> uniform;
  if (stretch[0] != stretch[1]) {
    uniform.emplace(curve, middle);
    BlendSides slowed = sides;
    for (std::size_t side = 0U; side < 2U; ++side) {
      const double factor = stretch[side];
      slowed[side].velocity /= factor;
      slowed[side].acceleration /= factor * factor;
      if (const auto tcp = slowed[side].tcp)
        slowed[side].tcp = detail::TcpPathVelocityBound(
            [tcp = *tcp, factor](const Eigen::VectorXd &q,
                                 const Eigen::VectorXd &dq_ds) {
              return tcp(q, dq_ds) / factor;
            });
    }
    auto retimed = time_blend_path(binding.compiled_joint_names, waypoints,
                                   deviation, corner_q, slowed, cut_v, config,
                                   control, middle);
    if (!retimed.ok()) {
      if (!core::HasReason(retimed.error(),
                           core::ErrorReason::native_time_parameterization_failed))
        return Result::Err(retimed.error());
      failure = JoinFailure::limit;
      return refused(retimed.error(), JoinPart::corner);
    }
    curve = std::move(retimed.value());
    if (const auto error = detail::validate_cartesian_trajectory_output(
            curve, binding.compiled_joint_names, contract_control))
      return Result::Err(*error);
    if (middle == 0U || middle + 1U >= curve.positions.size())
      return refused();
  }
  // The time law, the corner proof and the connector onto the joined path.
  const auto join = [&](roboplan::JointTrajectory &curve,
                        const std::size_t middle) -> Result {
    auto bounds = prepare_blend_time_law(
        contracts, middle, scene, curve, model_velocity->second,
        model_acceleration->second, contract_control);
    if (!bounds.ok())
      return Result::Err(bounds.error());
    auto suffix =
        portable_trajectory(curve, binding, maximum_samples, bounds.value());
    if (!suffix.ok())
      return suffix;
    auto corner_path = sample(suffix.value());
    if (!corner_path.ok())
      return Result::Err(corner_path.error());
    if (const auto proof =
            prove_path(corner_path.value(), geometry, input.tolerances);
        !proof.within)
      return fail<core::TrajectoryDTO>(blend_path_refusal(proof));

    // The connector bridges A's exact state at the cut onto the joined path
    // within its approach half.
    std::vector<double> entries;
    const double middle_s = suffix.value().waypoints[middle].time_from_start_s;
    for (const auto &point : suffix.value().waypoints) {
      if (point.time_from_start_s >= middle_s)
        break;
      if (point.time_from_start_s > 0.0)
        entries.push_back(point.time_from_start_s);
    }
    // The joined path keeps this knot literally (the splice translates its
    // time only): where it lands is the side switch final validation applies.
    const auto corner_knot = suffix.value().waypoints[middle].positions_rad;
    failure = JoinFailure::connector;
    auto joined = finalize_moving_candidate(
        binding, input, caps, scene, prefix, std::move(suffix.value()),
        maximum_samples, control, &geometry, std::move(entries), &failure);
    if (joined.ok()) {
      const auto &points = joined.value().waypoints;
      const auto corner = std::find_if(
          points.begin(), points.end(), [&](const core::TrajectoryWaypointDTO &point) {
            return point.time_from_start_s > cut && point.positions_rad == corner_knot;
          });
      if (corner == points.end() || corner + 1 == points.end())
        return fail<core::TrajectoryDTO>(core::MakeError(
            "validation_limits_violation",
            core::ErrorReason::execution_host_scale_preparation_invalid));
      if (split)
        *split = core::BlendSplitDTO{cut, corner->time_from_start_s};
      return joined;
    }
    if (joined.error().code == core::kErrorValidationLimitsViolation)
      failure = JoinFailure::limit;
    if (auto error = control_error(control, "moving_entry_search"))
      return Result::Err(*error);
    // A connector that leaves a line already names its finding.
    if (const auto *details =
            core::DetailsOf<link::ErrorDetailsPlanningFailureT>(joined.error());
        details && details->join_check)
      return joined;
    return refused(joined.error());
  };
  auto joined = join(curve, middle);
  // Each side timed at its own stretch starts at A's speed with the full
  // acceleration of A's side, which a connector from A's state may not reach
  // within A's limits (A slow and steady at the cut). Then the path stretched
  // as one joins instead: its start is gentler, A's side as slow as before.
  if (!joined.ok() && uniform && failure == JoinFailure::limit)
    joined = join(uniform->first, uniform->second);
  return joined;
}

} // namespace

RoboPlanCandidateComputer::RoboPlanCandidateComputer(
    std::shared_ptr<roboplan::Scene> scene, RoboPlanCandidateBindingDTO binding,
    RoboPlanCandidateComputerConfig config)
    : scene_(std::move(scene)), binding_(std::move(binding)),
      config_(std::move(config)) {
  if (!scene_) {
    throw core::ProblemError("scene", core::ProblemKind::missing);
  }
  auto validation = validate_binding(*scene_, binding_, config_);
  if (!validation.ok()) {
    throw core::TypedError(std::move(validation.error()));
  }
}

core::Result<std::vector<double>> RoboPlanCandidateComputer::solve_ik(
    const core::Pose3DTO &goal, const core::ResolvedFrameDTO &base_frame,
    const core::ResolvedFrameDTO &tcp_frame,
    const core::ControlledStateDTO &seed_state, double timeout_s,
    const RoboPlanCandidateControl &control,
    const core::TolerancesDTO *tolerances) {
  std::lock_guard lock(computation_mutex_);
  try {
    if (config_.rng_seed.has_value()) {
      scene_->setRngSeed(*config_.rng_seed);
    }
    auto result = solve_ik_locked(scene_, binding_, goal, base_frame, tcp_frame,
                                  seed_state, timeout_s, control, tolerances);
    if (!result.ok() || tolerances == nullptr) return result;
    const Eigen::VectorXd q = eigen_vector(result.value());
    const auto limits = scene_->getPositionLimitVectors(binding_.compiled_group_name, false);
    if (!limits || limits->first.size() != q.size() || limits->second.size() != q.size())
      return fail<std::vector<double>>(core::MakeError(
          "ik_failed", core::ErrorReason::native_diagnostic_ik_unqualified));
    for (Eigen::Index i = 0; i < q.size(); ++i) {
      if (std::isnan(limits->first[i]) || std::isnan(limits->second[i]) ||
          q[i] < limits->first[i] || q[i] > limits->second[i])
        return fail<std::vector<double>>(core::MakeError(
            "ik_failed", core::ErrorReason::native_diagnostic_ik_unqualified));
    }
    const auto full = scene_->toFullJointPositions(binding_.compiled_group_name, q);
    const auto actual = scene_->forwardKinematics(full, core::compiled_frame_name(tcp_frame),
                                                   core::compiled_frame_name(base_frame));
    const auto expected = native_pose(goal);
    auto options = production_planning_ik_options(binding_.compiled_group_name);
    if (finite_positive(tolerances->translation_tol_m))
      options.max_linear_error_norm = std::min(options.max_linear_error_norm, tolerances->translation_tol_m);
    if (finite_positive(tolerances->rotation_tol_rad))
      options.max_angular_error_norm = std::min(options.max_angular_error_norm, tolerances->rotation_tol_rad);
    if (!actual.allFinite() ||
        (actual.block<3, 1>(0, 3) - expected.block<3, 1>(0, 3)).norm() > options.max_linear_error_norm ||
        rotation_distance(actual.block<3, 3>(0, 0), expected.block<3, 3>(0, 0)) > options.max_angular_error_norm)
      return fail<std::vector<double>>(core::MakeError(
          "ik_failed", core::ErrorReason::native_diagnostic_ik_unqualified));
    if (auto expired = control_error(control, "diagnostic_ik_qualification"))
      return core::Result<std::vector<double>>::Err(std::move(*expired));
    return result;
  } catch (const std::exception &error) {
    auto failure = core::MakeError("planning_failed", core::ErrorReason::native_ik_adapter_failure);
    if (dynamic_cast<const core::TypedError *>(&error) != nullptr ||
        dynamic_cast<const core::ProblemError *>(&error) != nullptr) {
      core::SetCause(failure, core::CauseOf(error, failure.code, "kernel"));
    } else {
      core::SetExternalText(failure, error.what());
    }
    return fail<std::vector<double>>(std::move(failure));
  }
}

core::Result<core::TrajectoryDTO> RoboPlanCandidateComputer::compute(
    const RoboPlanCandidateRequestDTO &input,
    const RoboPlanCandidateControl &caller_control,
    std::optional<core::ControlledStateDTO> *qualified_target,
    std::optional<core::BlendSplitDTO> *blend_split) {
  if (blend_split) blend_split->reset();
  if (qualified_target) qualified_target->reset();
  const auto whole_started = input.moving_replacement
                                 ? std::chrono::steady_clock::now()
                                 : std::chrono::steady_clock::time_point{};
  RoboPlanCandidateControl whole_control;
  if (input.moving_replacement) {
    whole_control = caller_control;
    const double remaining =
        input.moving_replacement->remaining_preparation_budget_s;
    if (!finite_positive(remaining) ||
        remaining >
            std::chrono::duration<double>(std::chrono::hours(24)).count())
      return fail<core::TrajectoryDTO>(core::MakeError(
          "invalid_request", core::ErrorReason::native_moving_source_invalid));
    const auto planning = input.moving_replacement->remaining_planning_budget_s;
    if (planning &&
        (!finite_positive(*planning) ||
         *planning > std::chrono::duration<double>(std::chrono::hours(24)).count()))
      return fail<core::TrajectoryDTO>(core::MakeError(
          "invalid_request", core::ErrorReason::native_moving_source_invalid));
    const auto deadline =
        whole_started +
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(remaining));
    whole_control.deadline_expired =
        [deadline, external = caller_control.deadline_expired] {
          return (external && external()) ||
                 std::chrono::steady_clock::now() >= deadline;
        };
  }
  const auto request_validation = validate_request_binding(binding_, input);
  if (!request_validation.ok()) {
    return core::Result<core::TrajectoryDTO>::Err(request_validation.error());
  }
  auto caps = resolve_dynamics_caps(binding_, input.dynamics_limits);
  if (!caps.ok()) {
    return core::Result<core::TrajectoryDTO>::Err(caps.error());
  }

  log_moving_phase(input, "compute_begin", whole_started);
  std::lock_guard lock(computation_mutex_);
  try {
    std::optional<RoboPlanCandidateRequestDTO> suffix_request;
    RoboPlanCandidateControl suffix_control;
    std::optional<std::chrono::steady_clock::time_point> suffix_deadline;
    if (input.moving_replacement) {
      auto suffix = moving_suffix_request(binding_, input,
                                          cartesian_control(whole_control),
                                          config_.maximum_trajectory_samples);
      if (!suffix.ok())
        return core::Result<core::TrajectoryDTO>::Err(suffix.error());
      suffix_request = std::move(suffix.value());
      const double remaining =
          std::min(input.moving_replacement->remaining_preparation_budget_s,
                   input.moving_replacement->remaining_planning_budget_s.value_or(
                       input.moving_replacement->remaining_preparation_budget_s)) -
          std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                        whole_started)
              .count();
      if (!finite_positive(remaining))
        return fail<core::TrajectoryDTO>(core::MakeError("planning_timeout", core::ErrorReason::planning_timeout));
      suffix_request->planning_timeout_s =
          std::min(input.planning_timeout_s, remaining);
      suffix_deadline =
          std::chrono::steady_clock::now() +
          std::chrono::duration_cast<std::chrono::steady_clock::duration>(
              std::chrono::duration<double>(
                  suffix_request->planning_timeout_s));
      if (const auto planning = input.moving_replacement->remaining_planning_budget_s)
        suffix_deadline = std::min(
            *suffix_deadline,
            whole_started + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                std::chrono::duration<double>(*planning)));
      suffix_control.cancellation_requested =
          whole_control.cancellation_requested;
      suffix_control.deadline_expired = [deadline = *suffix_deadline,
                                         expired =
                                             whole_control.deadline_expired,
                                         planning_expired =
                                             caller_control.planning_deadline_expired] {
        return (expired && expired()) ||
               (planning_expired && planning_expired()) ||
               std::chrono::steady_clock::now() >= deadline;
      };
    }
    log_moving_phase(input, "suffix_begin", whole_started);
    const auto &request = suffix_request ? *suffix_request : input;
    const auto &control = suffix_request ? suffix_control : caller_control;
    const auto remaining_planning_timeout = [&] {
      return suffix_deadline ? std::min(request.planning_timeout_s,
                                        std::chrono::duration<double>(
                                            *suffix_deadline -
                                            std::chrono::steady_clock::now())
                                            .count())
                             : request.planning_timeout_s;
    };
    if (auto error = control_error(control, "before_scene_access");
        error.has_value()) {
      return core::Result<core::TrajectoryDTO>::Err(std::move(*error));
    }
    const auto &planning_scene = scene_;
    const std::optional<std::uint32_t> request_seed =
        config_.rng_seed.has_value()
            ? std::optional<std::uint32_t>(effective_seed(
                  *config_.rng_seed, request.planning_attempt_index))
            : std::nullopt;
    if (request_seed.has_value()) {
      planning_scene->setRngSeed(*request_seed);
    }
    auto start_positions =
        core::angular_position_projection(request.start_state);
    if (!start_positions.ok()) {
      return core::Result<core::TrajectoryDTO>::Err(start_positions.error());
    }
    const Eigen::VectorXd native_start_positions =
        eigen_vector(start_positions.value());
    const roboplan::JointConfiguration native_start{
        binding_.compiled_joint_names, native_start_positions, {}, {}};
    const Eigen::VectorXd full_start = planning_scene->toFullJointPositions(
        binding_.compiled_group_name, native_start_positions);
    if (planning_scene->hasCollisions(full_start)) {
      auto details = collision_failure_details(*planning_scene, full_start, "start_state");
      details.state_source = "observed";
      return fail<core::TrajectoryDTO>(core::MakeError(
          "planning_failed", core::ErrorReason::native_start_state_collision,
          std::move(details)));
    }
    if (auto error = control_error(control, "start_collision_check");
        error.has_value()) {
      return core::Result<core::TrajectoryDTO>::Err(std::move(*error));
    }

    // A linear pose goal (OD-341) is the strict straight line from this
    // request's own start state's TCP pose to its goal, planned exactly as a
    // two-waypoint Cartesian path: no deviation, no joint-space fallback.
    std::optional<core::CartesianPathDTO> linear_path;
    if (const auto *pose = std::get_if<core::PoseGoalDTO>(&request.motion);
        pose != nullptr && pose->linear) {
      linear_path = core::linear_pose_path(
          portable_pose(planning_scene->forwardKinematics(
              full_start, core::compiled_frame_name(request.tcp_frame),
              core::compiled_frame_name(request.base_frame))),
          *pose);
    }
    if (input.blend)
      return blend_candidate(binding_, input, caps.value(), planning_scene,
                             config_, control,
                             linear_path ? &*linear_path : nullptr, blend_split);
    if (const auto *cartesian =
            linear_path ? &*linear_path
                        : std::get_if<core::CartesianPathDTO>(&request.motion)) {
      core::TrajectoryRuntimeScaleBoundsDTO scale_bounds;
      std::vector<double> waypoint_times_s;
      core::CartesianFidelityMetricsDTO fidelity_metrics;
      auto trajectory = plan_cartesian_candidate(
          planning_scene, binding_, request, *cartesian, caps.value(), config_,
          control, scale_bounds, waypoint_times_s, fidelity_metrics);
      if (!trajectory.ok()) {
        return core::Result<core::TrajectoryDTO>::Err(trajectory.error());
      }
      auto portable =
          portable_trajectory(trajectory.value(), binding_,
                              config_.maximum_trajectory_samples, scale_bounds);
      if (portable.ok() && input.moving_replacement) {
        // Only a linear pose goal reaches here moving (moving_suffix_request).
        // The joined trajectory starts with the incumbent's prefix, so it
        // carries no milestones or fidelity certificate of the line itself;
        // the connector is proven against the line instead.
        log_moving_phase(input, "connector_begin", whole_started);
        const auto line = line_geometry(native_pose(linear_path->waypoints.front()),
                                        native_pose(linear_path->waypoints.back()));
        const PathProofGeometry on_line{&line, &line};
        auto finalized = finalize_moving_candidate(
            binding_, input, caps.value(), planning_scene,
            input.moving_replacement->source_prefix_trajectory,
            std::move(portable.value()), config_.maximum_trajectory_samples,
            whole_control, &on_line);
        log_moving_phase(input, "connector_return", whole_started);
        return finalized;
      }
      if (portable.ok())
        portable.value().cartesian_waypoint_times_s =
            std::move(waypoint_times_s);
      if (portable.ok())
        portable.value().cartesian_fidelity_metrics = fidelity_metrics;
      return portable;
    }

    roboplan::JointConfiguration native_goal;
    native_goal.joint_names = binding_.compiled_joint_names;
    bool resolved_from_pose = false;
    if (request.collision_mode == core::PlannerCollisionMode::kDiagnosticDisabled) {
      if (!request.diagnostic_qualified_target) {
        return fail<core::TrajectoryDTO>(core::MakeError(
            "invalid_request", core::ErrorReason::native_diagnostic_target_missing));
      }
      auto expected = request.start_state;
      expected.positions = request.diagnostic_qualified_target->positions;
      expected.velocities = request.diagnostic_qualified_target->velocities;
      auto projected = core::angular_position_projection(*request.diagnostic_qualified_target);
      if (expected != *request.diagnostic_qualified_target || !projected.ok() ||
          request.diagnostic_qualified_target->velocities.has_value()) {
        return fail<core::TrajectoryDTO>(core::MakeError(
            "invalid_request", core::ErrorReason::native_diagnostic_target_invalid));
      }
      native_goal.positions = eigen_vector(projected.value());
      resolved_from_pose = std::holds_alternative<core::PoseGoalDTO>(request.motion);
    } else if (const auto *joint =
            std::get_if<core::ResolvedJointGoalDTO>(&request.motion)) {
      if (joint->resources.empty() ||
          joint->resources.size() != joint->joint_names.size() ||
          joint->resources.size() != joint->positions_rad.size() ||
          joint->resources.size() > binding_.resources.size()) {
        return fail<core::TrajectoryDTO>(core::MakeError(
            "invalid_request", core::ErrorReason::native_joint_goal_binding_mismatch));
      }
      native_goal.positions = native_start.positions;
      std::set<std::size_t> selected_indices;
      for (std::size_t index = 0U; index < joint->resources.size(); ++index) {
        const auto selected =
            std::find(binding_.resources.begin(), binding_.resources.end(),
                      joint->resources[index]);
        if (selected == binding_.resources.end() ||
            !finite(joint->positions_rad[index])) {
          return fail<core::TrajectoryDTO>(core::MakeError(
              "invalid_request", core::ErrorReason::native_joint_goal_binding_mismatch));
        }
        const auto selected_index = static_cast<std::size_t>(
            std::distance(binding_.resources.begin(), selected));
        if (binding_.compiled_joint_names[selected_index] !=
                joint->joint_names[index] ||
            !selected_indices.insert(selected_index).second) {
          return fail<core::TrajectoryDTO>(core::MakeError(
              "invalid_request", core::ErrorReason::native_joint_goal_binding_mismatch));
        }
        native_goal.positions[static_cast<Eigen::Index>(selected_index)] =
            joint->positions_rad[index];
      }
    } else if (const auto *pose =
                   std::get_if<core::PoseGoalDTO>(&request.motion)) {
      const double ik_timeout = remaining_planning_timeout();
      if (suffix_deadline && !finite_positive(ik_timeout))
        return fail<core::TrajectoryDTO>(core::MakeError("planning_timeout", core::ErrorReason::planning_timeout));
      auto solution = solve_ik_locked(
          planning_scene, binding_, pose->goal, request.base_frame,
          request.tcp_frame, request.start_state, ik_timeout, control,
          &request.tolerances);
      if (!solution.ok()) {
        return core::Result<core::TrajectoryDTO>::Err(solution.error());
      }
      native_goal.positions = eigen_vector(solution.value());
      normalize_ik_goal_for_limits(planning_scene, binding_.compiled_group_name,
                                   native_start.positions,
                                   native_goal.positions);
      resolved_from_pose = true;
    } else if (std::holds_alternative<core::NamedTargetDTO>(request.motion)) {
      return fail<core::TrajectoryDTO>(core::MakeError("invalid_request", core::ErrorReason::unresolved_named_target));
    } else {
      return fail<core::TrajectoryDTO>(core::MakeError(
          "unsupported_capability", core::ErrorReason::native_motion_type_unsupported));
    }

    if (native_goal.positions.size() != native_start.positions.size() ||
        !native_goal.positions.allFinite()) {
      return fail<core::TrajectoryDTO>(core::MakeError(
          "invalid_request", core::ErrorReason::native_goal_shape_invalid));
    }
    // This evidence does not change ordinary planning or its errors. Only a
    // finite target within the retained limits may qualify for preview replan.
    const auto limits = planning_scene->getPositionLimitVectors(binding_.compiled_group_name, false);
    bool within_limits = limits && limits->first.size() == native_goal.positions.size() &&
                         limits->second.size() == native_goal.positions.size();
    if (within_limits) {
      for (Eigen::Index i = 0; i < native_goal.positions.size(); ++i) {
        if (std::isnan(limits->first[i]) || std::isnan(limits->second[i]) ||
            native_goal.positions[i] < limits->first[i] ||
            native_goal.positions[i] > limits->second[i]) {
          within_limits = false;
          break;
        }
      }
    }
    if (!within_limits && request.collision_mode == core::PlannerCollisionMode::kDiagnosticDisabled)
      return fail<core::TrajectoryDTO>(core::MakeError(
          "invalid_request", core::ErrorReason::native_diagnostic_target_invalid));
    if (within_limits && qualified_target) {
      auto target = request.start_state;
      target.positions.clear();
      for (Eigen::Index i = 0; i < native_goal.positions.size(); ++i)
        target.positions.emplace_back(core::AngularPositionDTO{native_goal.positions[i]});
      target.velocities.reset();
      *qualified_target = std::move(target);
    }
    const Eigen::VectorXd full_goal = planning_scene->toFullJointPositions(
        binding_.compiled_group_name, native_goal.positions);
    if (planning_scene->hasCollisions(full_goal)) {
      auto details = collision_failure_details(*planning_scene, full_goal, "goal_state");
      details.goal_source = resolved_from_pose ? "pose" : "joint";
      return fail<core::TrajectoryDTO>(core::MakeError(
          "planning_failed", core::ErrorReason::native_goal_state_collision,
          std::move(details)));
    }
    if (auto error = control_error(control, "goal_collision_check");
        error.has_value()) {
      return core::Result<core::TrajectoryDTO>::Err(std::move(*error));
    }

    const double rrt_timeout = remaining_planning_timeout();
    if (suffix_deadline && !finite_positive(rrt_timeout))
      return fail<core::TrajectoryDTO>(core::MakeError("planning_timeout", core::ErrorReason::planning_timeout));
    const auto planner_settings = core::resolve_planner_settings(
        config_.planner_defaults(), request.planner);
    // A cancel stops RRT and shortcutting inside their loops (patch 0020).
    const auto rrt_options = [&](double budget_s) {
      auto options = production_rrt_options(binding_.compiled_group_name,
                                            budget_s,
                                            request.planning_attempt_index,
                                            planner_settings);
      options.stop_requested = control.cancellation_requested;
      return options;
    };
    roboplan::RRT planner(planning_scene, rrt_options(rrt_timeout));
    // best_of_n: n first-path plans with distinct seeds (seed + run) sharing
    // the RRT budget; the shortest shortcut path wins. Other modes plan once.
    const auto search_started = std::chrono::steady_clock::now();
    const std::uint32_t runs =
        planner_settings.optimize == core::PlannerOptimizeDTO::kBestOfN
            ? planner_settings.n
            : 1U;
    std::optional<roboplan::JointPath> candidate_path;
    double candidate_length = std::numeric_limits<double>::infinity();
    std::string planner_error;
    for (std::uint32_t run = 0U; run < runs; ++run) {
      if (run > 0U) {
        const double remaining =
            rrt_timeout - std::chrono::duration<double>(
                              std::chrono::steady_clock::now() - search_started)
                              .count();
        if (!finite_positive(remaining)) break;
        planner.setOptions(rrt_options(remaining));
      }
      const auto run_seed =
          request_seed.has_value()
              ? std::optional<std::uint32_t>(*request_seed + run)
              : std::nullopt;
      if (run_seed.has_value()) {
        planner.setRngSeed(*run_seed);
      }
      auto path = planner.plan(native_start, native_goal);
      if (auto error = control_error(control, "rrt"); error.has_value()) {
        return core::Result<core::TrajectoryDTO>::Err(std::move(*error));
      }
      if (!path.has_value()) {
        planner_error = path.error();
        continue;
      }
      auto run_path = std::move(path.value());
      if (shortcut_candidate_for_attempt(request.planning_attempt_index)) {
        auto shortcut_options = production_shortcutting_options(
            binding_.compiled_group_name, run_seed,
            request.planning_attempt_index,
            planner_settings.collision_check_step_rad);
        shortcut_options.stop_requested = control.cancellation_requested;
        roboplan::PathShortcutter shortcutter(planning_scene, shortcut_options);
        run_path = shortcutter.shortcut(run_path);
        if (auto error = control_error(control, "shortcut"); error.has_value()) {
          return core::Result<core::TrajectoryDTO>::Err(std::move(*error));
        }
      }
      const double length =
          runs == 1U ? 0.0
                     : roboplan::computePathLength(*planning_scene,
                                                   binding_.compiled_group_name,
                                                   run_path)
                           .value_or(std::numeric_limits<double>::infinity());
      if (!candidate_path.has_value() || length < candidate_length) {
        candidate_path = std::move(run_path);
        candidate_length = length;
      }
    }
    if (!candidate_path.has_value()) {
      auto failure = core::MakeError("planning_failed", core::ErrorReason::native_rrt_failed);
      core::SetExternalText(failure, planner_error);
      return fail<core::TrajectoryDTO>(std::move(failure));
    }
    const auto contract =
        cartesian_contract_input(binding_, request, caps.value());
    auto trajectory = time_joint_candidate(
        planning_scene, binding_, request, config_, contract, control,
        *candidate_path, native_start.positions, native_goal.positions);
    if (!trajectory.ok()) {
      return core::Result<core::TrajectoryDTO>::Err(trajectory.error());
    }
    if (auto error = control_error(control, "trajectory_conversion");
        error.has_value()) {
      return core::Result<core::TrajectoryDTO>::Err(std::move(*error));
    }
    const auto model_velocity =
        planning_scene->getVelocityLimitVectors(binding_.compiled_group_name);
    const auto model_acceleration = planning_scene->getAccelerationLimitVectors(
        binding_.compiled_group_name);
    if (!model_velocity || !model_acceleration) {
      return fail<core::TrajectoryDTO>(core::MakeError(
          "unsupported_capability", core::ErrorReason::native_model_dynamics_limits_unavailable));
    }
    auto prepared = prepare_candidate_time_law(
        contract, nullptr,
        planning_scene, trajectory.value(), model_velocity->second,
        model_acceleration->second, cartesian_control(control),
        nullptr, input.moving_replacement.has_value());
    if (!prepared.ok())
      return core::Result<core::TrajectoryDTO>::Err(prepared.error());
    auto portable = portable_trajectory(trajectory.value(), binding_,
                                        config_.maximum_trajectory_samples,
                                        prepared.value());
    if (portable.ok() && input.moving_replacement) {
      log_moving_phase(input, "connector_begin", whole_started);
      auto finalized = finalize_moving_candidate(
          binding_, input, caps.value(), planning_scene,
          input.moving_replacement->source_prefix_trajectory,
          std::move(portable.value()), config_.maximum_trajectory_samples,
          whole_control);
      log_moving_phase(input, "connector_return", whole_started);
      return finalized;
    }
    return portable;
  } catch (const std::exception &error) {
    auto failure = core::MakeError("planning_failed", core::ErrorReason::native_candidate_adapter_failure);
    if (dynamic_cast<const core::TypedError *>(&error) != nullptr ||
        dynamic_cast<const core::ProblemError *>(&error) != nullptr) {
      core::SetCause(failure, core::CauseOf(error, failure.code, "kernel"));
    } else {
      core::SetExternalText(failure, error.what());
    }
    return fail<core::TrajectoryDTO>(std::move(failure));
  }
}

} // namespace manyforge::roboplan_backend
