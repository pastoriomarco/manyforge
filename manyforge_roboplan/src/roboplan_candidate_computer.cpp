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
#include <roboplan/core/scene_utils.hpp>
#include <roboplan_cartesian_planning/cartesian_path_planner.hpp>
#include <roboplan_rrt/rrt.hpp>
#include <roboplan_simple_ik/simple_ik.hpp>
#include <roboplan_toppra/toppra.hpp>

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


// Keep only the commanded group. The solver's full q also contains other
// components and may use a cosine/sine pair for a continuous joint.
void keep_rejected_target(link::ErrorDetailsPlanningFailureT &details,
                          const roboplan::Scene &scene, const RoboPlanCandidateBindingDTO &binding,
                          const Eigen::VectorXd &full) {
  const auto group = scene.getJointGroupInfo(binding.compiled_group_name);
  if (!group || group->joint_names != binding.compiled_joint_names) return;
  const auto positions = roboplan::collapseContinuousJointPositions(
      scene, binding.compiled_group_name, full(group->q_indices));
  if (!positions || !positions->allFinite() ||
      static_cast<std::size_t>(positions->size()) != group->joint_names.size()) return;
  details.component_id = binding.controllable_component_id.value();
  details.rejected_joint_names = binding.compiled_joint_names;
  details.rejected_positions_rad.assign(positions->data(), positions->data() + positions->size());
}

/// The colliding pair of an already-failed state check (planning_failure).
[[nodiscard]] link::ErrorDetailsPlanningFailureT
collision_failure_details(const roboplan::Scene &scene,
                          const Eigen::VectorXd &positions,
                          std::string failure_stage) {
  // IK used a private SceneContext. Only distances recomputed here
  // belong to this pose, never the Scene's previous collision results.
  const bool use_collision_results = failure_stage == "goal_state";
  link::ErrorDetailsPlanningFailureT details;
  details.failure_stage = std::move(failure_stage);
  // RoboPlan's production broadphase query stops at the first collision but
  // does not populate Scene::getCollisionData().collisionResults. Recompute
  // distances only on this already-failed path so the diagnostic can name the
  // exact pair without slowing successful planning or changing admission.
  scene.computeCollisionDistances(positions);
  const auto &model = scene.getCollisionModel();
  const auto &data = scene.getCollisionData();
  // The projection keys robot geometry by its owning frame, including
  // links with several shapes. Appended scene and map geometry has its own
  // key even when attached to a robot frame.
  const auto native_body = [&](std::size_t index) -> const std::string & {
    const auto &geometry = model.geometryObjects[index];
    if (index < scene.getRobotCollisionGeometryIds().size() &&
        geometry.parentFrame < scene.getModel().frames.size()) {
      return scene.getModel().frames[geometry.parentFrame].name;
    }
    return geometry.name;
  };
  const auto keep_depth = [&](std::size_t index) {
    if (index >= data.distanceRequests.size() || index >= data.distanceResults.size() ||
        !data.distanceRequests[index].enable_signed_distance) return;
    const double distance = data.distanceResults[index].min_distance;
    if (std::isfinite(distance) && distance <= 0.0) details.penetration_depth_m = -distance;
  };
  const auto pair_count =
      std::min(model.collisionPairs.size(), data.collisionResults.size());
  // Pairs the request's contact rules deactivated keep stale results. A result
  // also counts as a collision inside the pair's clearance: a pair still apart
  // is left to the distance pass below, which looks for a contact first and
  // names a clearance as one.
  for (std::size_t index = 0U; use_collision_results && index < pair_count; ++index) {
    if (!data.activeCollisionPairs[index] ||
        !data.collisionResults[index].isCollision() ||
        (index < data.distanceResults.size() &&
         data.distanceResults[index].min_distance > 0.0)) {
      continue;
    }
    const auto &pair = model.collisionPairs[index];
    if (pair.first < model.geometryObjects.size() &&
        pair.second < model.geometryObjects.size()) {
      details.collision_body_a = native_body(pair.first);
      details.collision_body_b = native_body(pair.second);
      keep_depth(index);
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
        details.collision_body_a = native_body(pair.first);
        details.collision_body_b = native_body(pair.second);
        details.collision_signed_distance_m = std::to_string(distance);
        if (!clearance) keep_depth(index);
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
  // The Deployment's `cartesian_timing` applies when the move sets none.
  core::CartesianPathDTO timed = path;
  timed.speed_mode = path.speed_mode.value_or(config.cartesian_timing);
  // Keep the authored start for the tolerance check. Build the first leg
  // and its rounded corner from the same FK pose as a linear pose move.
  // Leave malformed waypoints for the usual densification errors.
  if (!path.waypoints.empty() && valid_pose(path.waypoints.front())) {
    timed.waypoints.front() = portable_pose(actual_start);
  }
  auto dense = detail::densify_cartesian_path(timed, control);
  if (!dense.ok()) {
    return core::Result<roboplan::JointTrajectory>::Err(dense.error());
  }
  const Eigen::Matrix4d authored_start = native_pose(path.waypoints.front());
  const double start_translation_error =
      (actual_start.block<3, 1>(0, 3) - authored_start.block<3, 1>(0, 3)).norm();
  const double start_rotation_error =
      rotation_distance(actual_start.block<3, 3>(0, 0),
                        authored_start.block<3, 3>(0, 0));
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
  const bool time_optimal =
      *timed.speed_mode == core::CartesianSpeedModeDTO::kTimeOptimal;

  roboplan::CartesianPlannerOptions options;
  if (control.cancellation_requested || control.deadline_expired) {
    options.stop_requested = [&control] {
      return (control.cancellation_requested && control.cancellation_requested()) ||
             (control.deadline_expired && control.deadline_expired());
    };
  }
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
      timing.stop_requested = options.stop_requested;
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
    // Preserve the actual failed solve. Never restart IK to diagnose it.
    if (const auto &rejected = solver.firstCollisionRejectedPositions();
        rejected && !(control.deadline_expired && control.deadline_expired())) {
      auto details = collision_failure_details(*scene, *rejected, "ik");
      keep_rejected_target(details, *scene, binding, *rejected);
      if (control.cancellation_requested && control.cancellation_requested()) {
        if (auto error = control_error(control, "ik"); error.has_value())
          return core::Result<std::vector<double>>::Err(std::move(*error));
      }
      if (!details.collision_body_a.empty() && details.classification.empty())
        details.classification = "contact";
      return fail<std::vector<double>>(core::MakeError(
          "ik_failed", core::ErrorReason::native_ik_collision, std::move(details)));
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
    const PathProofGeometry *geometry = nullptr) {
  const double divergence = prefix.waypoints.back().time_from_start_s;
  const auto &moving = *input.moving_replacement;
  auto source_caps =
      resolve_dynamics_caps(binding, moving.source_per_resource_dynamics_limits);
  if (!source_caps.ok())
    return core::Result<core::TrajectoryDTO>::Err(source_caps.error());
  const detail::CartesianTrajectoryContractInput source_contract{
      binding.compiled_group_name,
      core::compiled_frame_name(moving.source_base_frame),
      core::compiled_frame_name(moving.source_tcp_frame),
      moving.source_speed_profile, source_caps.value().portable_by_joint};
  const auto future_contract =
      cartesian_contract_input(binding, input, future_caps);
  const auto &connector_contract = future_contract;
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
  std::vector<double> entries;
  for (std::size_t index = 1U; index < suffix.waypoints.size(); ++index) {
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
        last = composite.error();
        break;
      }
      if (composite.value().waypoints.size() > maximum_samples) {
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
          line_refusal = path_refusal(proof);
          break;
        }
      }
      // A moving replacement's connector never reverses: a longer one only
      // reverses more, so a later landing point is tried instead. Checked
      // after the limits and the line, so a connector that leaves its line
      // keeps that refusal.
      if (future.waypoints.size() < 2U ||
          !connector_keeps_direction(future.waypoints[0], future.waypoints[1]))
        break;
      const std::array envelopes{
          core::detail::TrajectoryDynamicsEnvelope{
              source.value().derivatives, source.value().limits,
              std::max(1.0, source.value().velocity_ratio)},
          core::detail::TrajectoryDynamicsEnvelope{
              changed.value().derivatives, changed.value().limits,
              std::max(1.0, changed.value().velocity_ratio)}};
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

// -- Blend corner: A fading out while B fades in -----------------------------

// The group's TCP pose relative to the base frame, and its Jacobian, on the
// blend's own Pinocchio data and buffers.
class BlendKinematics final {
public:
  BlendKinematics(const roboplan::Scene &scene, std::string group, std::string tcp,
                  std::string base, pinocchio::FrameIndex tcp_id,
                  pinocchio::FrameIndex base_id, Eigen::VectorXi columns)
      : scene_(scene), group_(std::move(group)), tcp_(std::move(tcp)),
        base_(std::move(base)), tcp_id_(tcp_id), base_id_(base_id),
        columns_(std::move(columns)),
        data_(scene.getModel()), full_(6, scene.getModel().nv) {}

  [[nodiscard]] Eigen::Matrix4d pose(const Eigen::VectorXd &q) const {
    return scene_.forwardKinematics(data_, scene_.toFullJointPositions(group_, q), tcp_,
                                    base_);
  }
  // The TCP twist relative to the base per joint rate (linear, then
  // angular), in the base frame's orientation.
  void jacobian(const Eigen::VectorXd &q, Eigen::Matrix<double, 6, Eigen::Dynamic> &out) const {
    scene_.computeRelativeFrameJacobian(data_, scene_.toFullJointPositions(group_, q),
                                        tcp_id_, base_, pinocchio::LOCAL_WORLD_ALIGNED, full_);
    const Eigen::Matrix3d world_to_base = data_.oMf[base_id_].rotation().transpose();
    out.resize(6, columns_.size());
    for (Eigen::Index j = 0; j < columns_.size(); ++j) {
      out.block<3, 1>(0, j) = world_to_base * full_.block<3, 1>(0, columns_[j]);
      out.block<3, 1>(3, j) = world_to_base * full_.block<3, 1>(3, columns_[j]);
    }
  }
  // TCP speed for joint rates `rate` at `q`.
  [[nodiscard]] double tcp_rate(const Eigen::VectorXd &q, const Eigen::VectorXd &rate) const {
    jacobian(q, scratch_);
    return (scratch_.topRows<3>() * rate).norm();
  }

private:
  const roboplan::Scene &scene_;
  std::string group_, tcp_, base_;
  pinocchio::FrameIndex tcp_id_, base_id_;
  Eigen::VectorXi columns_;
  mutable pinocchio::Data data_;
  mutable Eigen::MatrixXd full_;
  mutable Eigen::Matrix<double, 6, Eigen::Dynamic> scratch_;
};

// The knots `from`..`to` of one move, sampled from its own interpolant (each
// interval split in four), with a path coordinate `sigma`: TCP travel for a
// Cartesian corner, joint travel for a joint corner. `travel` starts at
// `travel0`. Between nodes the path is the cubic Hermite through the nodes'
// positions with their unit tangents (dq/dsigma), so it runs on the move's
// own path; `speed` is the move's own dsigma/dt.
struct BlendLeg final {
  std::vector<double> time, travel, sigma, speed;
  std::vector<Eigen::VectorXd> q, v, a, tangent;
  std::vector<Eigen::Matrix4d> pose;
  // The node of each knot `from + k` of the move.
  std::vector<std::size_t> knot_node;

  [[nodiscard]] std::size_t size() const { return time.size(); }

  // Position, dq/dsigma and d2q/dsigma2 at `s`; straight on past either end.
  void at(double s, Eigen::VectorXd &position, Eigen::VectorXd &first,
          Eigen::VectorXd &second) const {
    const auto n = sigma.size();
    if (n < 2U || s <= sigma.front() || s >= sigma.back()) {
      const std::size_t k = n < 2U || s <= sigma.front() ? 0U : n - 1U;
      position = q[k] + (s - sigma[k]) * tangent[k];
      first = tangent[k];
      second = Eigen::VectorXd::Zero(q[k].size());
      return;
    }
    const auto k = static_cast<std::size_t>(
        std::upper_bound(sigma.begin(), sigma.end(), s) - sigma.begin() - 1);
    const double h = sigma[k + 1U] - sigma[k];
    const double x = (s - sigma[k]) / h;
    const double x2 = x * x, x3 = x2 * x;
    position = (2.0 * x3 - 3.0 * x2 + 1.0) * q[k] +
               (x3 - 2.0 * x2 + x) * h * tangent[k] +
               (-2.0 * x3 + 3.0 * x2) * q[k + 1U] +
               (x3 - x2) * h * tangent[k + 1U];
    first = (6.0 * x2 - 6.0 * x) / h * (q[k] - q[k + 1U]) +
            (3.0 * x2 - 4.0 * x + 1.0) * tangent[k] +
            (3.0 * x2 - 2.0 * x) * tangent[k + 1U];
    second = (12.0 * x - 6.0) / (h * h) * (q[k] - q[k + 1U]) +
             ((6.0 * x - 4.0) * tangent[k] + (6.0 * x - 2.0) * tangent[k + 1U]) / h;
  }

  // `values` at TCP travel `distance`, linear between nodes.
  [[nodiscard]] double by_travel(const std::vector<double> &values,
                                 double distance) const {
    if (distance <= travel.front())
      return values.front();
    if (distance >= travel.back())
      return values.back();
    const auto k = static_cast<std::size_t>(
        std::upper_bound(travel.begin(), travel.end(), distance) - travel.begin() - 1);
    const double span = travel[k + 1U] - travel[k];
    const double x = span > 0.0 ? (distance - travel[k]) / span : 0.0;
    return values[k] + x * (values[k + 1U] - values[k]);
  }
};

[[nodiscard]] core::Result<BlendLeg> blend_leg(const core::TrajectoryDTO &trajectory,
                                               std::size_t from, std::size_t to,
                                               double travel0,
                                               const BlendKinematics &kinematics) {
  BlendLeg leg;
  const auto &points = trajectory.waypoints;
  core::TrajectorySampleResult state;
  for (std::size_t k = from; k <= to; ++k) {
    leg.knot_node.push_back(leg.time.size());
    const int parts = k < to ? 4 : 1;
    for (int j = 0; j < parts; ++j) {
      if (j == 0) {
        leg.time.push_back(points[k].time_from_start_s);
        leg.q.push_back(eigen_vector(points[k].positions_rad));
        leg.v.push_back(eigen_vector(points[k].velocities_rad_s));
        leg.a.push_back(eigen_vector(points[k].accelerations_rad_s2));
      } else {
        const double t = points[k].time_from_start_s +
                         j * (points[k + 1U].time_from_start_s -
                              points[k].time_from_start_s) / 4.0;
        if (const auto sampled = core::sample_trajectory_prevalidated(trajectory, t, state);
            !sampled.ok())
          return core::Result<BlendLeg>::Err(sampled.error());
        leg.time.push_back(t);
        leg.q.push_back(eigen_vector(state.positions_rad));
        leg.v.push_back(eigen_vector(state.velocities_rad_s));
        leg.a.push_back(eigen_vector(state.accelerations_rad_s2));
      }
      leg.pose.push_back(kinematics.pose(leg.q.back()));
      leg.travel.push_back(
          leg.travel.empty()
              ? travel0
              : leg.travel.back() + (leg.pose.back().block<3, 1>(0, 3) -
                                     leg.pose[leg.pose.size() - 2U].block<3, 1>(0, 3))
                                        .norm());
    }
  }
  return core::Result<BlendLeg>::Ok(std::move(leg));
}

// Set the leg's path coordinate (TCP or joint travel), its unit tangents and
// its own path speed; nodes that do not advance are dropped.
void set_blend_metric(BlendLeg &leg, bool tcp, const BlendKinematics &kinematics) {
  const auto rate = [&](const Eigen::VectorXd &q, const Eigen::VectorXd &d) {
    return tcp ? kinematics.tcp_rate(q, d) : d.norm();
  };
  const auto n = leg.time.size();
  leg.sigma.assign(n, 0.0);
  leg.speed.assign(n, 0.0);
  leg.tangent.assign(n, Eigen::VectorXd());
  for (std::size_t i = 1U; i < n; ++i)
    leg.sigma[i] = leg.sigma[i - 1U] + (tcp ? leg.travel[i] - leg.travel[i - 1U]
                                            : (leg.q[i] - leg.q[i - 1U]).norm());
  for (std::size_t i = 0U; i < n; ++i) {
    leg.speed[i] = rate(leg.q[i], leg.v[i]);
    if (leg.speed[i] > 0.0) {
      leg.tangent[i] = leg.v[i] / leg.speed[i];
      continue;
    }
    // At rest the path leaves (or reaches) the node along the acceleration.
    const std::size_t before = i > 0U ? i - 1U : i;
    const std::size_t after = i + 1U < n ? i + 1U : i;
    const Eigen::VectorXd chord = leg.q[after] - leg.q[before];
    Eigen::VectorXd direction = leg.a[i];
    if (direction.dot(chord) < 0.0)
      direction = -direction;
    const double norm = rate(leg.q[i], direction);
    const double span = leg.sigma[after] - leg.sigma[before];
    leg.tangent[i] = norm > 0.0 ? Eigen::VectorXd(direction / norm)
                     : span > 0.0 ? Eigen::VectorXd(chord / span)
                                  : Eigen::VectorXd::Zero(leg.q[i].size());
  }
  std::vector<std::size_t> index(n, 0U);
  std::size_t kept = 0U;
  for (std::size_t i = 0U; i < n; ++i) {
    if (i > 0U && !(leg.sigma[i] > leg.sigma[kept - 1U])) {
      index[i] = kept - 1U;
      continue;
    }
    index[i] = kept;
    leg.time[kept] = leg.time[i];
    leg.travel[kept] = leg.travel[i];
    leg.sigma[kept] = leg.sigma[i];
    leg.speed[kept] = leg.speed[i];
    leg.q[kept] = leg.q[i];
    leg.v[kept] = leg.v[i];
    leg.a[kept] = leg.a[i];
    leg.tangent[kept] = leg.tangent[i];
    leg.pose[kept] = leg.pose[i];
    ++kept;
  }
  for (auto *values : {&leg.time, &leg.travel, &leg.sigma, &leg.speed})
    values->resize(kept);
  for (auto *values : {&leg.q, &leg.v, &leg.a, &leg.tangent})
    values->resize(kept);
  leg.pose.resize(kept);
  for (auto &node : leg.knot_node)
    node = index[node];
}

// The corner: with u in [0, 1], h = 3u^2 - 2u^3 and H = u^3 - u^4/2, A
// advances from its trim (`da` before the target) by 2 da (u - H) and B from
// the target by 2 db H; the corner is A's position plus B's offset from the
// target. Each side's weight fades smoothly, so the corner leaves A and joins
// B with their own tangent and curvature, and two collinear moves stay on
// their line. A joint corner sums joint positions; a Cartesian corner sums
// TCP positions (and composes B's rotation from the target onto A's), and
// its joints follow by Gauss-Newton from the summed joint positions.
struct BlendCorner final {
  const BlendLeg &a;
  const BlendLeg &b;
  const BlendKinematics &kinematics;
  double a_trim{};
  double da{};
  double db{};
  Eigen::VectorXd target_q;
  Eigen::Matrix4d target_pose;
  bool cartesian{};
  mutable Eigen::VectorXd qa, qb, first, second;
  mutable Eigen::Matrix<double, 6, Eigen::Dynamic> jacobian;
  mutable Eigen::CompleteOrthogonalDecomposition<Eigen::MatrixXd> solver;

  [[nodiscard]] double length() const { return da + db; }
  // The corner's own path coordinate, matching A's at u = 0 and B's at 1.
  [[nodiscard]] double s_of(double u) const {
    const double weight = u * u * u - 0.5 * u * u * u * u;
    return 2.0 * (da * (u - weight) + db * weight);
  }
  [[nodiscard]] double u_of(double s) const {
    double low = 0.0, high = 1.0;
    for (int i = 0; i < 64; ++i) {
      const double middle = 0.5 * (low + high);
      (s_of(middle) < s ? low : high) = middle;
    }
    return 0.5 * (low + high);
  }

  // B's share of the limits at `s`: 0 at A's trim, 1 at B's, along h.
  [[nodiscard]] double b_share(double s) const {
    if (s <= 0.0)
      return 0.0;
    if (s >= length())
      return 1.0;
    const double u = u_of(s);
    return u * u * (3.0 - 2.0 * u);
  }

  // The joints at `u`; false when they do not reach the summed pose.
  [[nodiscard]] bool q_at(double u, Eigen::VectorXd &q) const {
    const double weight = u * u * u - 0.5 * u * u * u * u;
    a.at(a_trim + 2.0 * da * (u - weight), qa, first, second);
    b.at(2.0 * db * weight, qb, first, second);
    q = qa + qb - target_q;
    if (!cartesian)
      return true;
    const Eigen::Matrix4d pa = kinematics.pose(qa);
    const Eigen::Matrix4d pb = kinematics.pose(qb);
    const Eigen::Vector3d position = pa.block<3, 1>(0, 3) + pb.block<3, 1>(0, 3) -
                                     target_pose.block<3, 1>(0, 3);
    const Eigen::Quaterniond rotation(
        Eigen::Matrix3d(pb.block<3, 3>(0, 0) *
                        target_pose.block<3, 3>(0, 0).transpose() *
                        pa.block<3, 3>(0, 0)));
    // Solved to FK precision (the corner's derivatives are differences of
    // these joints), reached when within 1e-10 m and 1e-9 rad.
    Eigen::Matrix<double, 6, 1> residual;
    int iteration = 0;
    for (;; ++iteration) {
      const Eigen::Matrix4d pose = kinematics.pose(q);
      residual.head<3>() = position - pose.block<3, 1>(0, 3);
      residual.tail<3>() = detail::rotation_vector(
          Eigen::Quaterniond(Eigen::Matrix3d(pose.block<3, 3>(0, 0))), rotation);
      if (residual.norm() < 1e-14 || iteration == 8)
        break;
      kinematics.jacobian(q, jacobian);
      solver.compute(jacobian);
      q += solver.solve(residual);
    }
    return residual.head<3>().norm() < 1e-10 && residual.tail<3>().norm() < 1e-9;
  }

  // Position, dq/ds and d2q/ds2 at corner coordinate `s`; false when the
  // joints do not reach the corner there.
  [[nodiscard]] bool at(double s, Eigen::VectorXd &position, Eigen::VectorXd &first_out,
                        Eigen::VectorXd &second_out) const {
    const double u = u_of(s);
    constexpr double kStep = 1e-4;
    Eigen::VectorXd ahead, behind;
    if (!q_at(u, position) || !q_at(u + kStep, ahead) || !q_at(u - kStep, behind))
      return false;
    const double h = 3.0 * u * u - 2.0 * u * u * u;
    const double s_u = 2.0 * (da * (1.0 - h) + db * h);
    const double s_uu = 2.0 * (db - da) * (6.0 * u - 6.0 * u * u);
    first_out = (ahead - behind) / (2.0 * kStep) / s_u;
    second_out = ((ahead - 2.0 * position + behind) / (kStep * kStep) - first_out * s_uu) /
                 (s_u * s_u);
    return true;
  }
};

// A smooth change of path speed from v0 (path acceleration a0) to v1 (a1):
// the cubic in time through both ends' speed and acceleration.
struct SpeedChange final {
  double v0{}, a0{}, c2{}, c3{}, duration{};

  [[nodiscard]] double speed(double t) const {
    return v0 + t * (a0 + t * (c2 + t * c3));
  }
  [[nodiscard]] double acceleration(double t) const {
    return a0 + t * (2.0 * c2 + 3.0 * t * c3);
  }
  [[nodiscard]] double distance(double t) const {
    return t * (v0 + t * (0.5 * a0 + t * (c2 / 3.0 + 0.25 * t * c3)));
  }
  [[nodiscard]] double length() const { return distance(duration); }
  // The smallest and largest speed and the largest |acceleration| on it.
  struct Extremes final {
    double slowest, fastest, steepest;
  };
  [[nodiscard]] Extremes extremes() const {
    Extremes result{std::min(speed(0.0), speed(duration)),
                    std::max(speed(0.0), speed(duration)),
                    std::max(std::abs(acceleration(0.0)), std::abs(acceleration(duration)))};
    const auto visit = [&](double t) {
      if (t > 0.0 && t < duration) {
        result.slowest = std::min(result.slowest, speed(t));
        result.fastest = std::max(result.fastest, speed(t));
      }
    };
    if (c3 != 0.0) {
      const double vertex = -c2 / (3.0 * c3);
      if (vertex > 0.0 && vertex < duration)
        result.steepest = std::max(result.steepest, std::abs(acceleration(vertex)));
      // Zero acceleration: a0 + 2 c2 t + 3 c3 t^2 = 0.
      const double discriminant = c2 * c2 - 3.0 * c3 * a0;
      if (discriminant >= 0.0)
        for (const double sign : {-1.0, 1.0})
          visit((-c2 + sign * std::sqrt(discriminant)) / (3.0 * c3));
    } else if (c2 != 0.0) {
      visit(-a0 / (2.0 * c2));
    }
    return result;
  }
};

// The change from (v0, a0) to (v1, a1) as short as the path acceleration
// `acceleration` (and the path jerk `jerk`, when one is set) allow: peak
// acceleration 1.5 |v1 - v0| / T and peak jerk 6 |v1 - v0| / T^2 without end
// accelerations, then fitted once to the peak with them. An end acceleration
// toward the new speed keeps the change monotone (T <= 3 |v1 - v0| / |a|),
// so it never passes the new speed. A change with an end acceleration lasts
// at least `minimum`.
[[nodiscard]] SpeedChange speed_change(double v0, double a0, double v1, double a1,
                                       double acceleration,
                                       std::optional<double> jerk, double minimum) {
  const double change = v1 - v0;
  const auto make = [&](double duration) {
    SpeedChange result{v0, a0, 0.0, 0.0, duration};
    if (duration > 0.0) {
      result.c2 = (3.0 * change - (2.0 * a0 + a1) * duration) / (duration * duration);
      result.c3 = (-2.0 * change + (a0 + a1) * duration) /
                  (duration * duration * duration);
    }
    return result;
  };
  const auto peak_jerk = [](const SpeedChange &result) {
    return std::max(std::abs(2.0 * result.c2),
                    std::abs(2.0 * result.c2 + 6.0 * result.c3 * result.duration));
  };
  double shortest = 0.0;
  if (jerk)
    shortest = std::max(std::sqrt(6.0 * std::abs(change) / *jerk),
                        4.0 * std::max(std::abs(a0), std::abs(a1)) / *jerk);
  if (a0 != 0.0 || a1 != 0.0)
    shortest = std::max(shortest, minimum);
  double duration = std::max(shortest, 1.5 * std::abs(change) / acceleration);
  // No time to change (an unbounded acceleration: a model without
  // acceleration limits): a step. A duration whose cube underflows is one
  // too; its cubic would not be finite (its length NaN).
  if (!(duration > 0.0) || !std::isnormal(duration * duration * duration))
    return make(0.0);
  // With the end accelerations the peak differs: fit the duration to it.
  if (const double peak = make(duration).extremes().steepest; peak > 0.0)
    duration = std::max(shortest, duration * peak / acceleration);
  double monotone = std::numeric_limits<double>::infinity();
  for (const double end : {a0, a1})
    if (end * change > 0.0)
      monotone = std::min(monotone, 3.0 * std::abs(change) / std::abs(end));
  if (monotone >= shortest)
    duration = std::min(duration, monotone);
  auto result = make(duration);
  if (const double peak = result.extremes().steepest; peak > acceleration)
    result = make(duration *= peak / acceleration);
  if (jerk)
    if (const double peak = peak_jerk(result); peak > *jerk)
      result = make(duration * std::sqrt(peak / *jerk));
  return result;
}

// The window's path speed, in phases, each a SpeedChange (a steady phase is
// one with no change): A's acceleration settles (`lead`), A's speed is kept,
// it changes to `hold` (`first`), the hold, it changes to B's speed
// (`last`), B's speed is kept, B's acceleration is taken up (`tail`).
struct BlendTimeLaw final {
  static constexpr std::size_t kLead = 0U, kCruiseA = 1U, kFirst = 2U, kHold = 3U,
                               kLast = 4U, kCruiseB = 5U, kTail = 6U;
  std::array<SpeedChange, 7> phases{};

  [[nodiscard]] double duration() const {
    double total = 0.0;
    for (const auto &phase : phases)
      total += phase.duration;
    return total;
  }
  // Distance from the window start, path speed and path acceleration at `t`.
  void at(double t, double &s, double &speed, double &acceleration) const {
    s = 0.0;
    for (std::size_t i = 0U; i < phases.size(); ++i) {
      const auto &phase = phases[i];
      if (t <= phase.duration || i + 1U == phases.size()) {
        const double local = std::min(t, phase.duration);
        s += phase.distance(local);
        speed = phase.speed(local);
        acceleration = phase.acceleration(local);
        return;
      }
      t -= phase.duration;
      s += phase.length();
    }
  }
  // Path speed and path acceleration at distance `x` from the window start,
  // and the phase there.
  std::size_t state_at(double x, double &speed, double &acceleration) const {
    for (std::size_t i = 0U; i < phases.size(); ++i) {
      const auto &phase = phases[i];
      const double length = phase.length();
      if (x <= length || i + 1U == phases.size()) {
        double low = 0.0, high = phase.duration;
        for (int k = 0; k < 48; ++k) {
          const double t = 0.5 * (low + high);
          (phase.distance(t) < x ? low : high) = t;
        }
        speed = phase.speed(0.5 * (low + high));
        acceleration = phase.acceleration(0.5 * (low + high));
        return i;
      }
      x -= length;
    }
    return kTail;
  }
};

// The limits at one point of a blend: each joint's, and the TCP speed.
struct BlendLimits final {
  std::vector<core::detail::TrajectoryDerivativeLimits> joints;
  std::optional<double> tcp_speed;
};

// A's limits mixed into B's: B has the share `share`, A the rest. A limit
// that only one move sets is that move's own.
[[nodiscard]] BlendLimits mixed_limits(const BlendLimits &a, const BlendLimits &b,
                                       double share) {
  if (share <= 0.0)
    return a;
  if (share >= 1.0)
    return b;
  const auto mix = [share](double x, double y) {
    if (!std::isfinite(x) || !std::isfinite(y))
      return std::min(x, y);
    return x + share * (y - x);
  };
  const auto optional_mix = [&](const std::optional<double> &x,
                                const std::optional<double> &y) {
    return x && y ? std::optional(mix(*x, *y)) : x ? x : y;
  };
  BlendLimits result;
  result.joints.reserve(a.joints.size());
  for (std::size_t j = 0U; j < a.joints.size(); ++j)
    result.joints.push_back({mix(a.joints[j].velocity, b.joints[j].velocity),
                             mix(a.joints[j].acceleration, b.joints[j].acceleration),
                             optional_mix(a.joints[j].jerk, b.joints[j].jerk)});
  result.tcp_speed = optional_mix(a.tcp_speed, b.tcp_speed);
  return result;
}

// A steady phase at `speed` over `length`.
[[nodiscard]] SpeedChange steady(double speed, double length) {
  return SpeedChange{speed, 0.0, 0.0, 0.0, speed > 0.0 && length > 0.0 ? length / speed : 0.0};
}

// A change from v0 to v1 with no end accelerations over `length`: the
// gentlest one that covers it (T = 2 length / (v0 + v1)).
[[nodiscard]] SpeedChange gentle_ramp(double v0, double v1, double length) {
  const double duration = length > 0.0 && v0 + v1 > 0.0 ? 2.0 * length / (v0 + v1) : 0.0;
  SpeedChange result{v0, 0.0, 0.0, 0.0, duration};
  if (duration > 0.0) {
    result.c2 = 3.0 * (v1 - v0) / (duration * duration);
    result.c3 = -2.0 * (v1 - v0) / (duration * duration * duration);
  }
  return result;
}

// The longest ramp from v0 to v1 (no end accelerations) that is down to
// `limit` within `distance` of its start: with h = 3t^2 - 2t^3 and
// g = v0 t + (v1 - v0)(t^3 - t^4/2) at the normalized time t where the speed
// meets the limit, the ramp's length is at most distance (v0 + v1) / (2 g).
[[nodiscard]] double longest_ramp(double v0, double v1, double limit, double distance) {
  if (!(limit < v0))
    return std::numeric_limits<double>::infinity();
  const double share = std::min(1.0, (v0 - limit) / (v0 - v1));
  double low = 0.0, high = 1.0;
  for (int i = 0; i < 48; ++i) {
    const double t = 0.5 * (low + high);
    (3.0 * t * t - 2.0 * t * t * t < share ? low : high) = t;
  }
  const double t = high;
  const double g = v0 * t + (v1 - v0) * (t * t * t - 0.5 * t * t * t * t);
  return g > 0.0 ? std::max(0.0, distance) * (v0 + v1) / (2.0 * g) : 0.0;
}

// A blend joins the active move A (its own last move: after an earlier blend,
// from that blend's rejoin on) and its successor B through one corner
// (BlendCorner) trimmed at most the zone, half of A and half of B from the
// shared target. Only the path speed along the joined path is planned: from
// A's state where the window starts on A (its trim, or the start of A's final
// deceleration when that comes first, or earlier when A must slow for the
// corner, never before half of A) to B's state at a knot of B where it ends
// (its trim, or the end of B's first acceleration, at most half of B). A runs
// unchanged up to the window, B (shifted in time) after it.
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
      !finite_nonnegative(blend.minimum_cut_s) ||
      !finite_nonnegative(blend.active_start_s) || !valid(active) ||
      !(blend.active_start_s < active.waypoints.back().time_from_start_s) ||
      !valid(successor) || !start.ok() ||
      start.value() != active.waypoints.back().positions_rad ||
      start.value() != successor.waypoints.front().positions_rad)
    return fail<core::TrajectoryDTO>(core::MakeError(
        "invalid_request", core::ErrorReason::native_moving_source_invalid));

  const auto contract = cartesian_contract_input(binding, input, caps);
  const auto contract_control = cartesian_control(control);
  // A miss names its check, where known the part, and the refusal behind it
  // as its typed cause.
  const auto refused = [&](JoinFailure failure, std::optional<JoinPart> part = std::nullopt,
                           std::optional<ErrorDTO> cause = std::nullopt) {
    JoinFinding finding;
    finding.failure = failure;
    finding.part = part;
    return fail<core::TrajectoryDTO>(join_refusal(finding, std::move(cause)));
  };

  // A's limits before the corner, B's after it; on it they pass from A's to
  // B's along the curve that fades the positions (BlendCorner::b_share). Final
  // validation mixes the TCP caps with the same shares (BlendSplitDTO).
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
  std::array<std::vector<core::detail::TrajectoryDerivativeLimits>, 2> limits;
  for (std::size_t side = 0U; side < 2U; ++side)
    limits[side] = resolved_runtime_joint_limits(
        contracts[side], binding.compiled_joint_names, model_velocity->second,
        model_acceleration->second);
  std::array<BlendLimits, 2> move_limits;
  for (std::size_t side = 0U; side < 2U; ++side) {
    move_limits[side].joints = limits[side];
    const auto &profile = contracts[side].speed_profile;
    if (profile.max_tcp_linear_speed_mps)
      move_limits[side].tcp_speed = *profile.max_tcp_linear_speed_mps * profile.velocity_scale;
  }

  const auto group = scene->getJointGroupInfo(binding.compiled_group_name);
  const auto tcp_id = scene->getFrameId(contract.compiled_tcp_frame);
  const auto base_id = scene->getFrameId(contract.compiled_base_frame);
  if (!group || !tcp_id || !base_id ||
      group->v_indices.size() != static_cast<Eigen::Index>(binding.compiled_joint_names.size()))
    return refused(JoinFailure::frames);
  const BlendKinematics kinematics{*scene,
                                   binding.compiled_group_name,
                                   contract.compiled_tcp_frame,
                                   contract.compiled_base_frame,
                                   *tcp_id,
                                   *base_id,
                                   group->v_indices};
  if (auto error = control_error(control, "blend_corner"))
    return Result::Err(*error);

  // TCP poses and chord travel at the knots of A's own move and of B.
  const auto &a_points = active.waypoints;
  const auto &b_points = successor.waypoints;
  std::size_t own = 0U;
  while (a_points[own].time_from_start_s < blend.active_start_s)
    ++own;
  const auto knot_poses = [&](const core::TrajectoryDTO &trajectory, std::size_t from,
                              std::vector<Eigen::Matrix4d> &poses,
                              std::vector<double> &travel) {
    const auto &points = trajectory.waypoints;
    poses.assign(points.size(), Eigen::Matrix4d::Identity());
    travel.assign(points.size(), 0.0);
    for (std::size_t k = from; k < points.size(); ++k) {
      poses[k] = kinematics.pose(eigen_vector(points[k].positions_rad));
      if (k > from)
        travel[k] = travel[k - 1U] +
                    (poses[k].block<3, 1>(0, 3) - poses[k - 1U].block<3, 1>(0, 3)).norm();
    }
  };
  std::vector<Eigen::Matrix4d> a_poses, b_poses;
  std::vector<double> a_knot_travel, b_knot_travel;
  knot_poses(active, own, a_poses, a_knot_travel);
  knot_poses(successor, 0U, b_poses, b_knot_travel);
  // Each move needs TCP travel of its own (a move that only rotates the TCP,
  // or none at all, has nothing to blend).
  const auto eligible = [&](const std::vector<Eigen::Matrix4d> &poses,
                            const std::vector<double> &travel,
                            std::size_t from) -> std::optional<JoinFailure> {
    if (travel.back() > 1e-12)
      return std::nullopt;
    for (std::size_t k = from + 1U; k < poses.size(); ++k)
      if (!(poses[k].block<3, 3>(0, 0) - poses[from].block<3, 3>(0, 0)).isZero(1e-12))
        return JoinFailure::pure_rotation;
    return JoinFailure::zero_translation;
  };
  if (const auto failure = eligible(a_poses, a_knot_travel, own))
    return refused(*failure, JoinPart::approach);
  if (const auto failure = eligible(b_poses, b_knot_travel, 0U))
    return refused(*failure, JoinPart::departure);
  const Eigen::Matrix4d target = a_poses.back();
  const Eigen::Vector3d center = target.block<3, 1>(0, 3);
  const double a_travel = a_knot_travel.back();
  const double b_travel = b_knot_travel.back();

  // A's final straight run: back from the target while its TCP stays within
  // the move's tolerance of one line (the whole of a linear move).
  std::size_t straight = a_points.size() - 1U;
  {
    std::size_t reference = straight;
    while (reference > own && (a_poses[reference].block<3, 1>(0, 3) - center).norm() < 1e-3)
      --reference;
    const Eigen::Vector3d direction =
        (center - a_poses[reference].block<3, 1>(0, 3)).normalized();
    while (straight > own) {
      const Eigen::Vector3d back = center - a_poses[straight - 1U].block<3, 1>(0, 3);
      const double along = back.dot(direction);
      if (!(along >= 0.0) ||
          (back - along * direction).norm() > input.tolerances.translation_tol_m)
        break;
      --straight;
    }
  }
  const double straight_travel = a_travel - a_knot_travel[straight];
  // Half of B, at a knot of B: the window ends on a knot no later than it
  // (B travels, so without one its knots leave the window no end).
  std::size_t half_knot = 0U;
  for (std::size_t k = 1U; k < b_points.size(); ++k)
    if (b_knot_travel[k] <= 0.5 * b_travel)
      half_knot = k;
  if (half_knot == 0U)
    return refused(JoinFailure::continuity, JoinPart::departure);
  const double half_b = b_knot_travel[half_knot];
  // A Cartesian corner joins A's straight run to B's line.
  const bool cartesian =
      line != nullptr &&
      (straight == own || straight_travel >= 2.0 * std::min(blend.blend_zone_m, half_b));
  // Half of A's run, at a knot of A: the window starts no earlier.
  const std::size_t run_start = cartesian ? straight : own;
  std::size_t half_a_knot = run_start;
  while (half_a_knot + 1U < a_points.size() &&
         a_knot_travel[half_a_knot] < 0.5 * (a_knot_travel[run_start] + a_travel))
    ++half_a_knot;
  const double half_a = a_travel - a_knot_travel[half_a_knot];
  // Both travel: a window side without room is a knot spacing, not a lack of
  // travel.
  const double trim = std::min({blend.blend_zone_m, half_a, half_b});
  if (!finite_positive(trim))
    return refused(JoinFailure::continuity,
                   finite_positive(half_a) ? JoinPart::departure : JoinPart::approach);

  // Only the window's parts of A and B are sampled.
  auto leg_a = blend_leg(active, half_a_knot, a_points.size() - 1U,
                         a_knot_travel[half_a_knot], kinematics);
  if (!leg_a.ok())
    return Result::Err(leg_a.error());
  auto leg_b = blend_leg(successor, 0U, half_knot, 0.0, kinematics);
  if (!leg_b.ok())
    return Result::Err(leg_b.error());
  auto &la = leg_a.value();
  auto &lb = leg_b.value();
  set_blend_metric(la, cartesian, kinematics);
  set_blend_metric(lb, cartesian, kinematics);
  if (la.size() < 2U || lb.size() < 2U)
    return refused(JoinFailure::zero_translation);
  const double a_end = la.travel.back();
  if (auto error = control_error(control, "blend_corner"))
    return Result::Err(*error);

  const auto approach_line = line_geometry(a_poses[straight], target);
  std::optional<LineGeometry> departure_line;
  if (line)
    departure_line = line_geometry(native_pose(line->waypoints.front()),
                                   native_pose(line->waypoints.back()));
  const PathProofGeometry geometry{
      straight == own || cartesian ? &approach_line : nullptr,
      departure_line ? &*departure_line : nullptr, center, blend.blend_zone_m};

  const double a_trim_sigma = la.by_travel(la.sigma, a_end - trim);
  const BlendCorner corner{la,
                           lb,
                           kinematics,
                           a_trim_sigma,
                           la.sigma.back() - a_trim_sigma,
                           lb.by_travel(lb.sigma, trim),
                           la.q.back(),
                           target,
                           cartesian,
                           {},
                           {},
                           {},
                           {},
                           {},
                           {}};
  if (!finite_positive(corner.da) || !finite_positive(corner.db))
    return refused(JoinFailure::zero_translation, JoinPart::corner);

  // Where the window may start on A: at the latest at A's trim or the start
  // of A's final deceleration, at the earliest at half of A's run, after the
  // earliest cut the request allows.
  constexpr double kRampShare = 0.1;
  const auto ramping = [&](const core::TrajectoryWaypointDTO &point, std::size_t side,
                           double sign) {
    const Eigen::VectorXd velocity = eigen_vector(point.velocities_rad_s);
    const double rate = velocity.norm();
    double smallest = std::numeric_limits<double>::infinity();
    for (const auto &limit : limits[side])
      smallest = std::min(smallest, (1.0 - kNominalScalingHeadroom) * limit.acceleration);
    return rate == 0.0 || sign * velocity.dot(eigen_vector(point.accelerations_rad_s2)) >
                              kRampShare * smallest * rate;
  };
  std::size_t ramp = a_points.size() - 1U;
  while (ramp > half_a_knot && ramping(a_points[ramp], 0U, -1.0))
    --ramp;
  const double latest_cut =
      std::min(la.by_travel(la.time, a_end - trim), a_points[ramp].time_from_start_s);
  std::size_t first_cut = 0U;
  while (first_cut < la.size() &&
         (!(la.time[first_cut] > blend.minimum_cut_s) || !(la.time[first_cut] > 0.0)))
    ++first_cut;
  // A request after A's trim comes too late for a corner.
  if (first_cut >= la.size() || la.sigma[first_cut] > corner.a_trim + 1e-9 * corner.da)
    return refused(JoinFailure::continuity, JoinPart::approach);
  std::size_t default_cut = first_cut;
  while (default_cut + 1U < la.size() && la.time[default_cut + 1U] <= latest_cut + 1e-9)
    ++default_cut;

  // Where it ends on B: a knot of B at its trim or the end of B's first
  // acceleration, at most half of B.
  std::size_t rise = 0U;
  while (rise + 1U < b_points.size() && ramping(b_points[rise], 1U, 1.0))
    ++rise;
  const double rejoin_time =
      std::max(lb.by_travel(lb.time, trim),
               std::min(b_points[rise].time_from_start_s,
                        b_points[half_knot].time_from_start_s));
  std::size_t rejoin = 1U;
  while (rejoin < half_knot && b_points[rejoin].time_from_start_s < rejoin_time - 1e-9)
    ++rejoin;
  // Never where B decelerates: arriving at B's speed while slowing means
  // passing it just before, above the faster of A's and B's speeds. A later
  // knot up to half of B; past that the law's check refuses (`over_cap`).
  while (rejoin < half_knot && ramping(b_points[rejoin], 1U, -1.0))
    ++rejoin;
  const std::size_t rejoin_node = lb.knot_node[rejoin];
  if (lb.sigma[rejoin_node] < corner.db * (1.0 - 1e-9))
    return refused(JoinFailure::continuity, JoinPart::departure);

  // The window's path coordinate is 0 at A's trim: A's nodes before it, the
  // corner, then B's nodes after its trim. At each corner node, the path
  // speed the limits there allow: joint speed, TCP speed, half of each
  // joint's acceleration for the path's curvature (a speed change uses what
  // the curvature leaves, `tangential`) and, with a jerk limit, half of each
  // joint's jerk for the curvature's change. The legs' own nodes keep their
  // moves' own timing.
  struct Node final {
    double s{};
    double cap{};    // what the hold may use (half shares for the curvature)
    double limit{};  // what the speed may reach (the whole usable share)
    double turn{};   // `cap` for the curvature alone
    double own{};    // a leg's own speed
    bool leg{};
    double tcp_rate{};
    BlendLimits limits;
    Eigen::VectorXd q, first, second;
    Eigen::Vector3d tcp;
  };
  std::vector<Node> nodes;
  for (std::size_t i = first_cut; i < la.size() && la.sigma[i] < corner.a_trim; ++i) {
    Node node;
    node.s = la.sigma[i] - corner.a_trim;
    la.at(la.sigma[i], node.q, node.first, node.second);
    node.leg = true;
    node.own = la.speed[i];
    node.tcp = la.pose[i].block<3, 1>(0, 3);
    nodes.push_back(std::move(node));
  }
  constexpr int kCornerNodes = 128;
  for (int i = 0; i <= kCornerNodes; ++i) {
    if (auto error = i % 16 == 0 ? control_error(control, "blend_corner") : std::nullopt)
      return Result::Err(*error);
    Node node;
    node.s = corner.s_of(static_cast<double>(i) / kCornerNodes);
    if (!corner.at(node.s, node.q, node.first, node.second))
      return refused(JoinFailure::limit, JoinPart::corner);
    node.tcp = kinematics.pose(node.q).block<3, 1>(0, 3);
    nodes.push_back(std::move(node));
  }
  for (std::size_t i = 0U; i <= rejoin_node; ++i) {
    if (!(lb.sigma[i] > corner.db))
      continue;
    Node node;
    node.s = corner.length() + lb.sigma[i] - corner.db;
    lb.at(lb.sigma[i], node.q, node.first, node.second);
    node.leg = true;
    node.own = lb.speed[i];
    node.tcp = lb.pose[i].block<3, 1>(0, 3);
    nodes.push_back(std::move(node));
  }
  std::optional<double> path_jerk;
  for (std::size_t i = 0U; i < nodes.size(); ++i) {
    auto &node = nodes[i];
    const std::size_t before = i > 0U ? i - 1U : i;
    const std::size_t after = i + 1U < nodes.size() ? i + 1U : i;
    const double span = nodes[after].s - nodes[before].s;
    node.tcp_rate = (nodes[after].tcp - nodes[before].tcp).norm() / span;
    node.limits = mixed_limits(move_limits[0], move_limits[1], corner.b_share(node.s));
    // Joint and TCP speed at their target share; the curvature's acceleration
    // and jerk at half the usable share (`cap`) or all of it (`limit`).
    double speed_cap = std::numeric_limits<double>::infinity();
    double bend = std::numeric_limits<double>::infinity();
    double twist = std::numeric_limits<double>::infinity();
    for (std::size_t j = 0U; j < node.limits.joints.size(); ++j) {
      const auto &limit = node.limits.joints[j];
      const auto index = static_cast<Eigen::Index>(j);
      const double usable = (1.0 - kNominalScalingHeadroom) * limit.acceleration;
      const double first = std::abs(node.first[index]);
      const double second = std::abs(node.second[index]);
      if (first > 0.0) {
        speed_cap = std::min(speed_cap, limit.velocity / first);
        if (limit.jerk)
          path_jerk = std::min(path_jerk.value_or(std::numeric_limits<double>::infinity()),
                               0.25 * (1.0 - kNominalScalingHeadroom) * *limit.jerk / first);
      }
      if (second > 0.0)
        bend = std::min(bend, std::sqrt(usable / second));
      // Jerk at a steady speed: d3q/ds3 times the speed cubed.
      if (limit.jerk && !node.leg && span > 0.0)
        if (const double third =
                std::abs(nodes[after].second[index] - nodes[before].second[index]) / span;
            third > 0.0)
          twist = std::min(twist, std::cbrt((1.0 - kNominalScalingHeadroom) * *limit.jerk / third));
    }
    if (node.limits.tcp_speed && node.tcp_rate > 0.0)
      speed_cap = std::min(speed_cap, *node.limits.tcp_speed / node.tcp_rate);
    // `limit`: what the measurement below refuses (joint and TCP speed, the
    // usable acceleration and jerk); `cap`: the speeds' target share and half
    // of the usable share for the curvature, leaving the rest to the changes.
    node.limit = std::min({speed_cap, bend, twist});
    node.turn = std::min(std::sqrt(0.5) * bend, std::cbrt(0.5) * twist);
    node.cap = std::min(detail::kTcpSpeedTargetFraction * speed_cap, node.turn);
    // A leg's own speed is within its move's limits.
    if (node.leg) {
      node.cap = std::max(node.cap, node.own);
      node.turn = std::max(node.turn, node.own);
      node.limit = std::max(node.limit, node.own);
    }
  }
  if (path_jerk && !finite_positive(*path_jerk))
    return refused(JoinFailure::limit, JoinPart::corner);
  // The path acceleration a speed change may use on nodes [from, to): each
  // joint's usable acceleration less what the path's curvature takes at the
  // change's highest speed `speed`. A joint's jerk is the curvature's
  // (d3q/ds3 v^3, half the usable share through the caps), the path jerk's
  // (dq/ds j, a quarter through `path_jerk`) and the change's cross term
  // (3 d2q/ds2 v a, the last quarter here).
  const auto tangential = [&](double from, double to, double speed) {
    double result = std::numeric_limits<double>::infinity();
    for (const auto &node : nodes) {
      if (node.s < from || node.s >= to)
        continue;
      const double rate = std::min(speed, node.cap);
      for (std::size_t j = 0U; j < node.limits.joints.size(); ++j) {
        const auto index = static_cast<Eigen::Index>(j);
        const double first = std::abs(node.first[index]);
        const double second = std::abs(node.second[index]);
        if (first > 0.0)
          result = std::min(result,
                            detail::kTcpSpeedTargetFraction *
                                ((1.0 - kNominalScalingHeadroom) * node.limits.joints[j].acceleration -
                                 second * rate * rate) /
                                first);
        if (node.limits.joints[j].jerk && second > 0.0 && rate > 0.0)
          result = std::min(result, detail::kTcpSpeedTargetFraction * 0.25 *
                                        (1.0 - kNominalScalingHeadroom) *
                                        *node.limits.joints[j].jerk / (3.0 * second * rate));
      }
    }
    return result;
  };

  // A path state's path acceleration from its joint state, one-sided toward
  // `side` (+1 after it, -1 before it): the side the window continues.
  const auto path_acceleration = [&](const Eigen::VectorXd &q, const Eigen::VectorXd &v,
                                     const Eigen::VectorXd &a, double side) {
    if (!cartesian) {
      const double rate = v.norm();
      return rate > 0.0 ? v.dot(a) / rate : side * a.norm();
    }
    constexpr double kDt = 1e-6;
    const Eigen::VectorXd moved = q + side * kDt * v + 0.5 * kDt * kDt * a;
    return side * (kinematics.tcp_rate(moved, v + side * kDt * a) - kinematics.tcp_rate(q, v)) /
           kDt;
  };

  // The time law for a window from A's node `cut`: A's speed changes to the
  // lowest the corner allows (`hold`, never above the faster of A's and B's
  // speeds) early enough that every corner node stays within its cap, and
  // from it to B's speed late enough for the same.
  const double end_s = nodes.back().s;
  const double b_speed = lb.speed[rejoin_node];
  const double b_acceleration =
      path_acceleration(lb.q[rejoin_node], lb.v[rejoin_node], lb.a[rejoin_node], -1.0);
  // B still decelerating at the rejoin (none of its knots up to half of B
  // is free of it): the law reaches B's speed from above.
  const bool b_slowing = ramping(b_points[rejoin], 1U, -1.0);
  const double minimum_change = 2.0 * config.trajectory_sample_period_s;
  struct Plan final {
    BlendTimeLaw law;
    double cut_s{};
    double room{};  // the latest window start that fits, on the path coordinate
    bool fits{};
    bool over_cap{};  // B's deceleration into the rejoin passes the cap
  };
  // The gentlest law that meets every node: each change spreads over all
  // the room it has. The first slows from A's speed to the hold over the
  // longest ramp that is down to each node's limit by that node; the last
  // rises from the hold to B's speed over the longest ramp that has not
  // passed any node's limit before it (counted back from the tail); a change
  // with no node to meet spans the window. A change whose gentle ramp misses
  // a node takes its shortest instead, the lower of its speeds kept over the
  // rest of its room; a change (or A's or B's acceleration taken up) that
  // still misses a node's joint acceleration takes the share of its path
  // acceleration that meets it.
  // On B's leg (or A's) a node's speed cap shapes a ramp only when its limit
  // is below the ramp's faster speed, the leg's own speed: a leg whose TCP
  // travels slightly less per joint travel would otherwise squeeze the ramp.
  // The curvature's share, which leaves the ramp its acceleration, stays.
  constexpr int kRounds = 16;
  const auto ramp_cap = [](const Node &node, double faster) {
    return node.leg && node.limit >= faster ? node.turn : node.cap;
  };
  const auto plan_through = [&](std::size_t cut, bool direct) {
    Plan result;
    result.cut_s = la.sigma[cut] - corner.a_trim;
    result.room = result.cut_s;
    const double a_speed = la.speed[cut];
    const double a_acceleration = path_acceleration(la.q[cut], la.v[cut], la.a[cut], 1.0);
    double hold = std::max(a_speed, b_speed);
    for (const auto &node : nodes)
      if (node.s >= std::max(result.cut_s, 0.0))
        hold = std::min(hold, node.cap);
    if (direct)
      hold = std::min({hold, a_speed, b_speed});
    auto &phases = result.law.phases;
    using Law = BlendTimeLaw;
    // Each change's acceleration on its own move's leg (the whole window when
    // that has no room). On the corner the exact check below governs.
    const auto budget_on = [&](double from, double to, double speed) {
      const double budget = tangential(from, to, speed);
      return finite_positive(budget) ? budget : tangential(result.cut_s, end_s + 1.0, speed);
    };
    double first_budget = budget_on(result.cut_s, 0.0, std::max(a_speed, hold));
    double last_budget = budget_on(corner.length(), end_s + 1.0, std::max(hold, b_speed));
    if (!finite_positive(first_budget) || !finite_positive(last_budget) || !(hold > 0.0))
      return result;
    const bool falls = hold < a_speed;
    const bool rises = b_speed > hold;
    bool first_short = false;
    bool last_short = false;
    for (int round = 0; round < kRounds; ++round) {
      phases[Law::kLead] = speed_change(a_speed, a_acceleration, a_speed, 0.0, first_budget,
                                        path_jerk, minimum_change);
      phases[Law::kTail] = speed_change(b_speed, 0.0, b_speed, b_acceleration, last_budget,
                                        path_jerk, minimum_change);
      if (b_slowing &&
          phases[Law::kTail].extremes().fastest > std::max(a_speed, b_speed) * (1.0 + 1e-9)) {
        result.over_cap = true;
        return result;
      }
      // The shortest each change may be.
      const double first_shortest =
          speed_change(a_speed, 0.0, hold, 0.0, first_budget, path_jerk, minimum_change)
              .length();
      const double last_shortest =
          speed_change(hold, 0.0, b_speed, 0.0, last_budget, path_jerk, minimum_change)
              .length();
      const double start = result.cut_s + phases[Law::kLead].length();
      const double finish = end_s - phases[Law::kTail].length();
      const double width = finish - start;
      // Each change's longest ramp: the first down to each node's cap by that
      // node and to the hold by the first node that needs it; the last up from
      // the hold after the last node that needs it, past no node's cap before
      // that node. Each keeps at least the other's shortest room.
      double first_cap = std::numeric_limits<double>::infinity();
      double last_cap = std::numeric_limits<double>::infinity();
      const double needs = hold * (1.0 + 1e-12);
      bool hold_seen = false;
      std::optional<double> last_hold;
      for (const auto &node : nodes) {
        if (node.s < result.cut_s)
          continue;
        if (falls) {
          first_cap = std::min(first_cap, longest_ramp(a_speed, hold, ramp_cap(node, a_speed),
                                                       node.s - start));
          if (!hold_seen && node.cap <= needs && node.s >= 0.0)
            first_cap = std::min(first_cap, std::max(0.0, node.s - start));
        }
        if (rises) {
          last_cap = std::min(last_cap, longest_ramp(b_speed, hold, ramp_cap(node, b_speed),
                                                     finish - node.s));
          if (node.cap <= needs && node.s >= 0.0)
            last_hold = node.s;
        }
        hold_seen = hold_seen || (node.cap <= needs && node.s >= 0.0);
      }
      if (last_hold)
        last_cap = std::min(last_cap, std::max(0.0, finish - *last_hold));
      double first_length = 0.0;
      double last_length = 0.0;
      if (falls) {
        first_length = std::min(first_cap, width - last_shortest);
        last_length = rises ? std::max(std::min(last_cap, width - first_length), last_shortest)
                            : width - first_length;
      } else if (rises) {
        last_length = std::max(std::min(last_cap, width - first_shortest), last_shortest);
        first_length = a_speed < hold ? width - last_length : 0.0;
      } else {
        first_length = a_speed < hold ? width : 0.0;
        last_length = width - first_length;
      }
      // A change that cannot be as short as it must: the window starts earlier
      // on A by what it lacks.
      const double lack = std::max(
          {0.0, first_shortest - first_length, first_shortest + last_shortest - width});
      if (lack > 1e-12) {
        result.room = result.cut_s - lack;
        return result;
      }
      // The changes, each over all its room or at its shortest with the lower
      // of its speeds over the rest (the hold, or A's or B's speed).
      const double first = first_short ? std::min(first_length, first_shortest) : first_length;
      const double last = last_short ? std::min(last_length, last_shortest) : last_length;
      const double first_rest = first_length - first;
      const double last_rest = last_length - last;
      const bool first_low = falls;
      const bool last_low = rises;
      phases[Law::kCruiseA] = steady(a_speed, first_low ? 0.0 : first_rest);
      phases[Law::kFirst] = gentle_ramp(a_speed, hold, first);
      phases[Law::kHold] = steady(hold, width - first_length - last_length +
                                            (first_low ? first_rest : 0.0) +
                                            (last_low ? last_rest : 0.0));
      phases[Law::kLast] = gentle_ramp(hold, b_speed, last);
      phases[Law::kCruiseB] = steady(b_speed, last_low ? 0.0 : last_rest);
      // The first node off its limits (speed; on the corner, each joint's
      // acceleration from the curvature and the law's path acceleration there
      // within the usable share at the speeds' target share): its phase and
      // the share of that phase's path acceleration that meets it (none when
      // that cannot).
      std::optional<std::pair<std::size_t, double>> miss;
      for (const auto &node : nodes) {
        if (node.s < result.cut_s)
          continue;
        double speed = 0.0;
        double acceleration = 0.0;
        const std::size_t phase =
            result.law.state_at(node.s - result.cut_s, speed, acceleration);
        if (speed > node.limit * (1.0 + 1e-9)) {
          miss = std::pair{phase, 0.0};
          break;
        }
        if (node.leg)
          continue;
        for (std::size_t j = 0U; j < node.limits.joints.size(); ++j) {
          const auto index = static_cast<Eigen::Index>(j);
          const double usable = detail::kTcpSpeedTargetFraction *
                                (1.0 - kNominalScalingHeadroom) *
                                node.limits.joints[j].acceleration;
          const double bend = node.second[index] * speed * speed;
          const double change = node.first[index] * acceleration;
          if (std::abs(bend + change) > usable) {
            miss = std::pair{phase, change != 0.0 ? (usable - std::abs(bend)) / std::abs(change)
                                                  : 0.0};
            break;
          }
        }
        if (miss)
          break;
      }
      if (!miss) {
        result.fits = true;
        return result;
      }
      const auto [phase, share] = *miss;
      if (phase == Law::kHold)
        return result;
      const bool on_first = phase < Law::kHold;
      bool &shortest = on_first ? first_short : last_short;
      if ((phase == Law::kFirst || phase == Law::kLast) && !shortest &&
          (on_first ? first_length > first_shortest : last_length > last_shortest))
        shortest = true;
      else if (share > 0.0)
        (on_first ? first_budget : last_budget) *= share;
      else
        return result;
    }
    return result;
  };
  // Where no node needs less than the slower of A's and B's speeds, the law is
  // either two changes, through the speed the nodes need, or one, straight from
  // A's speed to B's: the gentler one that fits.
  const auto plan = [&](std::size_t cut) {
    auto through = plan_through(cut, false);
    auto direct = plan_through(cut, true);
    if (through.fits != direct.fits)
      return through.fits ? through : direct;
    if (!through.fits)
      return through.room < direct.room ? direct : through;
    const auto steepest = [](const Plan &candidate) {
      double result = 0.0;
      for (const auto phase : {BlendTimeLaw::kFirst, BlendTimeLaw::kLast}) {
        const auto &change = candidate.law.phases[phase];
        result = std::max(result, 0.5 * std::abs(change.c2) * change.duration);
      }
      return result;
    };
    return steepest(direct) < steepest(through) ? direct : through;
  };
  auto chosen = plan(default_cut);
  std::size_t cut_node = default_cut;
  // A arrives too fast: the window starts earlier on A, on A's own path, by
  // the room the changes lack (never before A's first cut).
  while (!chosen.fits && chosen.room < chosen.cut_s && cut_node > first_cut) {
    while (cut_node > first_cut && la.sigma[cut_node] - corner.a_trim > chosen.room)
      --cut_node;
    chosen = plan(cut_node);
  }
  if (!chosen.fits)
    return refused(JoinFailure::limit, chosen.over_cap ? JoinPart::departure : JoinPart::corner);
  const auto &law = chosen.law;
  if (std::any_of(law.phases.begin(), law.phases.end(),
                  [](const SpeedChange &phase) { return phase.extremes().slowest < 0.0; }))
    return refused(JoinFailure::limit, JoinPart::corner);

  // Geometry along the whole window, by path coordinate.
  const auto path_at = [&](double s, Eigen::VectorXd &q, Eigen::VectorXd &first,
                           Eigen::VectorXd &second) {
    if (s <= 0.0) {
      la.at(corner.a_trim + s, q, first, second);
      return true;
    }
    if (s >= corner.length()) {
      lb.at(corner.db + s - corner.length(), q, first, second);
      return true;
    }
    return corner.at(s, q, first, second);
  };
  const double cut = la.time[cut_node];
  const double duration = law.duration();
  const auto window_count = static_cast<std::size_t>(
      std::max(1.0, std::ceil(duration / config.trajectory_sample_period_s)));
  std::size_t prefix = 0U;
  while (a_points[prefix].time_from_start_s < cut)
    ++prefix;
  if (prefix + window_count + b_points.size() - rejoin > maximum_samples)
    return refused(JoinFailure::limit, JoinPart::corner);

  core::TrajectoryDTO joined;
  joined.resources = active.resources;
  joined.joint_names = active.joint_names;
  joined.waypoints.reserve(prefix + window_count + b_points.size() - rejoin);
  joined.waypoints.assign(a_points.begin(), a_points.begin() + static_cast<std::ptrdiff_t>(prefix));
  core::TrajectorySampleResult seam;
  if (const auto sampled = core::sample_trajectory_prevalidated(active, cut, seam);
      !sampled.ok())
    return Result::Err(sampled.error());
  if (eigen_vector(seam.velocities_rad_s).isZero(0.0))
    return refused(JoinFailure::continuity, JoinPart::approach);
  const std::size_t cut_index = joined.waypoints.size();
  joined.waypoints.push_back(
      {cut, seam.positions_rad, seam.velocities_rad_s, seam.accelerations_rad_s2});
  // B's share of the limits at each knot from the cut to the rejoin.
  std::vector<double> b_share{corner.b_share(chosen.cut_s)};
  b_share.reserve(window_count + 1U);
  Eigen::VectorXd q, first, second;
  for (std::size_t k = 1U; k < window_count; ++k) {
    if (auto error = k % 16U == 0U ? control_error(control, "blend_corner") : std::nullopt)
      return Result::Err(*error);
    const double t = duration * static_cast<double>(k) / static_cast<double>(window_count);
    double s = 0.0, rate = 0.0, change = 0.0;
    law.at(t, s, rate, change);
    if (!path_at(chosen.cut_s + s, q, first, second))
      return refused(JoinFailure::limit, JoinPart::corner);
    b_share.push_back(corner.b_share(chosen.cut_s + s));
    joined.waypoints.push_back({cut + t, standard_vector(q),
                                standard_vector(first * rate),
                                standard_vector(first * change + second * rate * rate)});
  }
  b_share.push_back(1.0);
  const std::size_t rejoin_index = joined.waypoints.size();
  const double shift = cut + duration - b_points[rejoin].time_from_start_s;
  for (std::size_t k = rejoin; k < b_points.size(); ++k) {
    auto point = b_points[k];
    point.time_from_start_s += shift;
    joined.waypoints.push_back(std::move(point));
  }
  for (std::size_t k = cut_index + 1U; k <= rejoin_index; ++k)
    if (!(joined.waypoints[k].time_from_start_s >
          joined.waypoints[k - 1U].time_from_start_s))
      return refused(JoinFailure::limit, JoinPart::corner);

  // The window keeps to the lines outside the zone.
  const auto piece = [&](std::size_t from, std::size_t to) {
    core::TrajectoryDTO part;
    part.resources = joined.resources;
    part.joint_names = joined.joint_names;
    part.waypoints.assign(joined.waypoints.begin() + static_cast<std::ptrdiff_t>(from),
                          joined.waypoints.begin() + static_cast<std::ptrdiff_t>(to) + 1);
    return part;
  };
  auto window = detail::sample_cartesian_interpolant_path(
      contract, scene, native_trajectory(piece(cut_index, rejoin_index)),
      input.tolerances.translation_tol_m, input.tolerances.rotation_tol_rad,
      contract_control);
  if (!window.ok())
    return Result::Err(window.error());
  if (const auto proof = prove_path(window.value(), geometry, input.tolerances);
      !proof.within)
    return fail<core::TrajectoryDTO>(blend_path_refusal(proof));

  // Within the limits (nominal share): A's before the corner, B's after it,
  // on it segment by segment the larger mixed limits of the segment's two
  // ends. The window's runtime scale bounds are intersected with A's and B's.
  MovingFinalizationMeasurements measurements{input};
  measurements.source = false;
  std::vector<FixedPieceMeasurement> measured;
  const auto measure = [&](const detail::CartesianTrajectoryContractInput &limits_of,
                           std::size_t from, std::size_t to) -> std::optional<Result> {
    auto result = measure_fixed_piece(limits_of, scene, native_trajectory(piece(from, to)),
                                      input.tolerances.joint_position_tol_rad,
                                      contract_control, measurements, true);
    if (!result.ok()) {
      if (auto error = control_error(control, "blend_corner"))
        return Result::Err(*error);
      return refused(JoinFailure::limit, JoinPart::corner, result.error());
    }
    if (result.value().correction_ratio > 1.0)
      return refused(JoinFailure::limit, JoinPart::corner);
    measured.push_back(std::move(result.value()));
    return std::nullopt;
  };
  const auto corner_contract = [&](double from, double to) {
    const auto x = mixed_limits(move_limits[0], move_limits[1], from);
    const auto y = mixed_limits(move_limits[0], move_limits[1], to);
    auto result = contract;
    result.speed_profile = {1.0, 1.0, std::nullopt};
    if (x.tcp_speed && y.tcp_speed)
      result.speed_profile.max_tcp_linear_speed_mps = std::max(*x.tcp_speed, *y.tcp_speed);
    result.per_joint_dynamics_limits.clear();
    for (std::size_t j = 0U; j < x.joints.size(); ++j) {
      core::JointDynamicsLimitDTO limit;
      limit.max_velocity_rad_s = std::max(x.joints[j].velocity, y.joints[j].velocity);
      limit.max_acceleration_rad_s2 =
          std::max(x.joints[j].acceleration, y.joints[j].acceleration);
      if (x.joints[j].jerk && y.joints[j].jerk)
        limit.max_jerk_rad_s3 = std::max(*x.joints[j].jerk, *y.joints[j].jerk);
      result.per_joint_dynamics_limits.emplace(binding.compiled_joint_names[j], limit);
    }
    return result;
  };
  std::size_t corner_from = 0U;
  while (corner_from + 1U < b_share.size() && b_share[corner_from + 1U] <= 0.0)
    ++corner_from;
  std::size_t corner_to = b_share.size() - 1U;
  while (corner_to > corner_from && b_share[corner_to - 1U] >= 1.0)
    --corner_to;
  measured.reserve(corner_to - corner_from + 2U);
  if (corner_from > 0U)
    if (auto miss = measure(contracts[0], cut_index, cut_index + corner_from))
      return std::move(*miss);
  for (std::size_t k = corner_from; k < corner_to; ++k)
    if (auto miss = measure(corner_contract(b_share[k], b_share[k + 1U]), cut_index + k,
                            cut_index + k + 1U))
      return std::move(*miss);
  if (cut_index + corner_to < rejoin_index)
    if (auto miss = measure(contracts[1], cut_index + corner_to, rejoin_index))
      return std::move(*miss);
  // The envelopes borrow the measurements.
  double velocity_ratio = 0.0;
  std::vector<core::detail::TrajectoryDynamicsEnvelope> envelopes;
  envelopes.reserve(measured.size());
  for (const auto &part : measured) {
    velocity_ratio = std::max(velocity_ratio, part.velocity_ratio);
    envelopes.push_back({part.derivatives, part.limits, std::max(1.0, part.velocity_ratio)});
  }
  const auto prepared =
      core::detail::prepare_fixed_runtime_scaling(envelopes, {4.0, 16.0});
  if (!prepared)
    return refused(JoinFailure::limit, JoinPart::corner);
  const double raw_stop_path_rate = velocity_ratio > 0.0 ? 1.0 / velocity_ratio : 1.0;
  if (!finite(raw_stop_path_rate))
    return refused(JoinFailure::limit, JoinPart::corner);
  joined.runtime_scale_bounds = core::TrajectoryRuntimeScaleBoundsDTO{
      prepared->max_rate_per_s, prepared->max_rate_change_per_s2,
      std::max(1.0, std::nextafter(raw_stop_path_rate, 0.0)), std::nullopt};
  auto &combined = *joined.runtime_scale_bounds;
  for (const auto *retained : {&*active.runtime_scale_bounds, &*successor.runtime_scale_bounds}) {
    combined.max_rate_per_s = std::min(combined.max_rate_per_s, retained->max_rate_per_s);
    combined.max_rate_change_per_s2 =
        std::min(combined.max_rate_change_per_s2, retained->max_rate_change_per_s2);
    combined.max_stop_path_rate =
        std::min(combined.max_stop_path_rate, retained->max_stop_path_rate);
  }
  if (auto error = control_error(control, "blend_corner"))
    return Result::Err(*error);
  if (split)
    *split = core::BlendSplitDTO{cut, joined.waypoints[rejoin_index].time_from_start_s,
                                 std::move(b_share)};
  return Result::Ok(std::move(joined));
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
    const RoboPlanCandidateControl &control,
    std::optional<core::ControlledStateDTO> *qualified_target,
    std::optional<core::BlendSplitDTO> *blend_split) {
  auto result = compute_candidate(input, control, qualified_target, blend_split);
  if (!result.ok())
    return result;
  // Prepared data refuses -0.0 to keep its identity unique, and the planner's
  // arithmetic gives it for a joint that stays still (0.0 * a negative rate).
  for (auto &point : result.value().waypoints)
    for (auto *values :
         {&point.positions_rad, &point.velocities_rad_s, &point.accelerations_rad_s2})
      for (double &value : *values)
        if (value == 0.0)
          value = 0.0;
  return result;
}

core::Result<core::TrajectoryDTO> RoboPlanCandidateComputer::compute_candidate(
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
      keep_rejected_target(details, *planning_scene, binding_, full_goal);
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
