#include <manyforge_roboplan/retained_focused_adapters.hpp>

#include <Eigen/Dense>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <limits>
#include <map>
#include <numbers>
#include <set>
#include <shared_mutex>
#include <type_traits>
#include <utility>

#include <manyforge_core/types/typed_error.hpp>

namespace manyforge::roboplan_backend {
namespace {

/// The adapter's own refusal: `code` with its typed reason (the catalog's arm
/// for that code, no member set).
[[nodiscard]] core::ErrorDTO adapter_error(const core::ErrorCode code,
                                           const core::ErrorReason reason) {
  return core::MakeError(code, reason);
}

[[nodiscard]] Eigen::VectorXd vector_from_std(
    const std::vector<double>& values) {
  Eigen::VectorXd result(static_cast<Eigen::Index>(values.size()));
  for (std::size_t index = 0U; index < values.size(); ++index) {
    result[static_cast<Eigen::Index>(index)] = values[index];
  }
  return result;
}

[[nodiscard]] bool is_world_frame(const std::string& frame_id) {
  return frame_id.empty() || frame_id == "universe" || frame_id == "world" ||
         frame_id == "World" || frame_id == "/World";
}

[[nodiscard]] core::Pose3DTO matrix_to_pose(const Eigen::Matrix4d& matrix) {
  core::Pose3DTO pose;
  pose.position_m = {matrix(0, 3), matrix(1, 3), matrix(2, 3)};
  Eigen::Quaterniond quaternion(matrix.block<3, 3>(0, 0));
  quaternion.normalize();
  pose.orientation = {quaternion.x(), quaternion.y(), quaternion.z(),
                      quaternion.w()};
  return pose;
}

/// The validator's refusal: `invalid_request` with `reason`.
[[nodiscard]] core::ValidationResultDTO invalid_request(
    const core::ErrorReason reason) {
  return {false, core::MakeError(core::ErrorCode::kInvalidRequest, reason)};
}

/// The validator's refusal: `invalid_request` with its typed members.
[[nodiscard]] core::ValidationResultDTO invalid_request(
    const core::ErrorReason reason, link::ErrorDetailsInvalidRequestT details) {
  return {false, core::MakeError(core::ErrorCode::kInvalidRequest, reason,
                                 std::move(details))};
}

/// The validator's refusal: a trajectory limit the trajectory breaks.
[[nodiscard]] core::ValidationResultDTO limitation(
    const core::ErrorReason reason, link::ErrorDetailsTrajectoryLimitsT limits) {
  return {false, core::MakeError(core::ErrorCode::kValidationLimitsViolation,
                                 reason, std::move(limits))};
}

/// The validator's refusal: the validation was cancelled.
[[nodiscard]] core::ValidationResultDTO validation_cancelled(
    std::string cancellation_reason) {
  link::ErrorDetailsValidationDeferralT details;
  details.cancellation_reason = std::move(cancellation_reason);
  return {false,
          core::MakeError(core::ErrorCode::kValidationDeferred,
                          core::ErrorReason::noncollision_validation_cancelled,
                          std::move(details))};
}

/// The projector's refusal: `validation_collision` with its typed members.
[[nodiscard]] core::ErrorDTO collision_error(
    const core::ErrorReason reason, link::ErrorDetailsCollisionT details) {
  return core::MakeError(core::ErrorCode::kValidationCollision, reason,
                         std::move(details));
}

[[nodiscard]] const core::RuntimeModelGroupBindingDTO&
exact_angular_group(const core::RuntimeParticipantBinding& binding) {
  const auto& value = binding.value();
  if (!value.control_path.has_value() || value.model_groups.size() != 1U ||
      value.resources.empty()) {
    throw core::ProblemError("binding.model_groups", core::ProblemKind::cardinality);
  }
  const auto& group = value.model_groups.front();
  if (group.compiled_group_name.empty()) {
    throw core::ProblemError("binding.model_group.name",
                             core::ProblemKind::invalid_value);
  }
  for (const auto& resource : value.resources) {
    if (resource.coordinate_kind !=
            core::CoordinateKind::kAngular ||
        std::count(group.expanded_compiled_joint_names.begin(),
                   group.expanded_compiled_joint_names.end(),
                   resource.compiled_resource_name) != 1) {
      throw core::ProblemError("binding.resources", core::ProblemKind::mismatch);
    }
  }
  return group;
}

[[nodiscard]] std::vector<std::string> exact_resource_joint_names(
    const core::RuntimeParticipantBinding& binding) {
  static_cast<void>(exact_angular_group(binding));
  std::vector<std::string> result;
  result.reserve(binding.value().resources.size());
  for (const auto& resource : binding.value().resources) {
    result.push_back(resource.compiled_resource_name);
  }
  return result;
}

[[nodiscard]] bool exact_state_shape(
    const core::RobotStateDTO& state,
    const std::vector<std::string>& joint_names) noexcept {
  return state.joint_names == joint_names &&
         state.positions_rad.size() == joint_names.size() &&
         (state.velocities_rad_s.empty() ||
          state.velocities_rad_s.size() == joint_names.size()) &&
         std::all_of(state.positions_rad.begin(), state.positions_rad.end(),
                     [](double value) { return std::isfinite(value); }) &&
         std::all_of(state.velocities_rad_s.begin(),
                     state.velocities_rad_s.end(),
                     [](double value) { return std::isfinite(value); });
}

}  // namespace

RetainedRoboPlanKinematicsAdapter::RetainedRoboPlanKinematicsAdapter(
    core::RuntimeParticipantBinding binding,
    std::shared_ptr<roboplan::Scene> scene,
    std::shared_ptr<std::mutex> scene_mutex,
    std::vector<std::string> mounted_frame_names)
    : binding_(std::move(binding)),
      scene_(std::move(scene)),
      scene_mutex_(std::move(scene_mutex)) {
  if (!scene_ || !scene_mutex_) {
    throw core::ProblemError("kinematics.scene", core::ProblemKind::missing);
  }
  const auto& group = exact_angular_group(binding_);
  compiled_group_name_ = group.compiled_group_name;
  compiled_joint_names_ = exact_resource_joint_names(binding_);
  for (const auto& frame : binding_.value().frame_bindings) {
    permitted_frames_.push_back(frame.compiled_frame_name);
  }
  permitted_frames_.insert(permitted_frames_.end(),
                           std::make_move_iterator(mounted_frame_names.begin()),
                           std::make_move_iterator(mounted_frame_names.end()));
  std::sort(permitted_frames_.begin(), permitted_frames_.end());
  permitted_frames_.erase(
      std::unique(permitted_frames_.begin(), permitted_frames_.end()),
      permitted_frames_.end());
  if (permitted_frames_.empty()) {
    throw core::ProblemError("kinematics.frame_bindings",
                             core::ProblemKind::empty);
  }

  std::lock_guard<std::mutex> lock(*scene_mutex_);
  const auto scene_group = scene_->getJointGroupInfo(compiled_group_name_);
  if (!scene_group || scene_group->joint_names != compiled_joint_names_) {
    throw core::ProblemError("kinematics.group", core::ProblemKind::mismatch);
  }
}

core::Result<core::Pose3DTO>
RetainedRoboPlanKinematicsAdapter::forward_kinematics(
    const core::FkRequestDTO& request) const {
  if (!exact_state_shape(request.robot_state, compiled_joint_names_) ||
      (!is_world_frame(request.target_frame) &&
       !std::binary_search(permitted_frames_.begin(), permitted_frames_.end(),
                           request.target_frame)) ||
      (!is_world_frame(request.base_frame) &&
       !std::binary_search(permitted_frames_.begin(), permitted_frames_.end(),
                           request.base_frame))) {
    return core::Result<core::Pose3DTO>::Err(
        adapter_error(core::ErrorCode::kInvalidRequest,
                      core::ErrorReason::retained_fk_binding_mismatch));
  }
  try {
    std::lock_guard<std::mutex> lock(*scene_mutex_);
    // The state is exactly this target's group in group order; equal counts
    // with the whole model never make it a full-model vector.
    const Eigen::VectorXd q = scene_->toFullJointPositions(
        compiled_group_name_,
        vector_from_std(request.robot_state.positions_rad));
    const Eigen::Matrix4d root_from_target =
        is_world_frame(request.target_frame)
            ? Eigen::Matrix4d::Identity()
            : scene_->forwardKinematics(q, request.target_frame);
    if (is_world_frame(request.base_frame)) {
      return core::Result<core::Pose3DTO>::Ok(
          matrix_to_pose(root_from_target));
    }
    const auto root_from_base =
        scene_->forwardKinematics(q, request.base_frame);
    return core::Result<core::Pose3DTO>::Ok(
        matrix_to_pose(root_from_base.inverse() * root_from_target));
  } catch (const std::exception& error) {
    return core::Result<core::Pose3DTO>::Err(
        core::CauseOf(error, "invalid_request", "kernel",
                      core::ErrorReason::forward_kinematics_failed));
  }
}

core::Result<std::map<std::string, core::Pose3DTO>>
RetainedRoboPlanKinematicsAdapter::forward_kinematics_batch(
    const core::RobotStateDTO& robot_state,
    const std::vector<std::string>& target_frames,
    const std::string& base_frame) const {
  if (!exact_state_shape(robot_state, compiled_joint_names_) ||
      (!is_world_frame(base_frame) &&
       !std::binary_search(permitted_frames_.begin(), permitted_frames_.end(),
                           base_frame)) ||
      std::any_of(target_frames.begin(), target_frames.end(),
                  [&](const std::string& frame) {
                    return !is_world_frame(frame) &&
                           !std::binary_search(permitted_frames_.begin(),
                                               permitted_frames_.end(), frame);
                  })) {
    return core::Result<std::map<std::string, core::Pose3DTO>>::Err(
        adapter_error(core::ErrorCode::kInvalidRequest,
                      core::ErrorReason::retained_fk_binding_mismatch));
  }
  try {
    std::map<std::string, core::Pose3DTO> result;
    if (target_frames.empty()) {
      return core::Result<std::map<std::string, core::Pose3DTO>>::Ok(
          std::move(result));
    }
    std::lock_guard<std::mutex> lock(*scene_mutex_);
    const Eigen::VectorXd q = scene_->toFullJointPositions(
        compiled_group_name_, vector_from_std(robot_state.positions_rad));
    Eigen::Matrix4d base_from_root = Eigen::Matrix4d::Identity();
    if (!is_world_frame(base_frame)) {
      base_from_root = scene_->forwardKinematics(q, base_frame).inverse();
    }
    for (const auto& target_frame : target_frames) {
      const Eigen::Matrix4d root_from_target =
          is_world_frame(target_frame)
              ? Eigen::Matrix4d::Identity()
              : scene_->forwardKinematics(q, target_frame);
      result.emplace(target_frame,
                     matrix_to_pose(base_from_root * root_from_target));
    }
    return core::Result<std::map<std::string, core::Pose3DTO>>::Ok(
        std::move(result));
  } catch (const std::exception &error) {
    return core::Result<std::map<std::string, core::Pose3DTO>>::Err(
        core::CauseOf(error, "invalid_request", "kernel",
                      core::ErrorReason::forward_kinematics_batch_failed));
  }
}

core::Result<core::JointLimitsDTO>
RetainedRoboPlanKinematicsAdapter::joint_limits(
    const std::string &component_id,
    const std::string &command_target_id) const {
  if (component_id != binding_.value().controllable_component_id.value() ||
      command_target_id != binding_.value().command_target_id.value()) {
    return core::Result<core::JointLimitsDTO>::Err(
        adapter_error(core::ErrorCode::kInvalidRequest,
                      core::ErrorReason::retained_joint_limits_binding_mismatch));
  }
  try {
    std::lock_guard<std::mutex> lock(*scene_mutex_);
    core::JointLimitsDTO limits;
    limits.joint_names = compiled_joint_names_;
    const auto expected_size = compiled_joint_names_.size();
    if (auto position = scene_->getPositionLimitVectors(compiled_group_name_,
                                                        /*collapsed=*/false)) {
      if (static_cast<std::size_t>(position->first.size()) != expected_size ||
          static_cast<std::size_t>(position->second.size()) != expected_size) {
        throw core::TypedError(
            adapter_error(core::ErrorCode::kInvalidRequest,
                          core::ErrorReason::retained_position_limit_dimension_mismatch));
      }
      limits.position_lower_rad.assign(position->first.data(),
                                       position->first.data() +
                                           position->first.size());
      limits.position_upper_rad.assign(position->second.data(),
                                       position->second.data() +
                                           position->second.size());
      for (std::size_t index = 0U; index < expected_size; ++index) {
        if (!std::isfinite(limits.position_lower_rad[index]) ||
            !std::isfinite(limits.position_upper_rad[index]) ||
            limits.position_lower_rad[index] >
                limits.position_upper_rad[index]) {
          throw core::TypedError(
              adapter_error(core::ErrorCode::kInvalidRequest,
                            core::ErrorReason::retained_position_limits_invalid));
        }
      }
    } else {
      throw core::TypedError(
          adapter_error(core::ErrorCode::kInvalidRequest,
                        core::ErrorReason::retained_position_limits_unavailable));
    }
    if (auto velocity = scene_->getVelocityLimitVectors(compiled_group_name_)) {
      if (static_cast<std::size_t>(velocity->second.size()) != expected_size) {
        throw core::TypedError(
            adapter_error(core::ErrorCode::kInvalidRequest,
                          core::ErrorReason::retained_velocity_limit_dimension_mismatch));
      }
      limits.velocity_max_rad_s.assign(velocity->second.data(),
                                       velocity->second.data() +
                                           velocity->second.size());
      if (std::any_of(limits.velocity_max_rad_s.begin(),
                      limits.velocity_max_rad_s.end(), [](double value) {
                        return !std::isfinite(value) || value <= 0.0;
                      })) {
        throw core::TypedError(
            adapter_error(core::ErrorCode::kInvalidRequest,
                          core::ErrorReason::retained_velocity_limits_invalid));
      }
    } else {
      throw core::TypedError(
          adapter_error(core::ErrorCode::kInvalidRequest,
                        core::ErrorReason::retained_velocity_limits_unavailable));
    }
    if (auto acceleration =
            scene_->getAccelerationLimitVectors(compiled_group_name_)) {
      std::vector<double> acceleration_values(acceleration->second.data(),
                                              acceleration->second.data() +
                                                  acceleration->second.size());
      if (acceleration_values.size() != expected_size) {
        throw core::TypedError(
            adapter_error(core::ErrorCode::kInvalidRequest,
                          core::ErrorReason::retained_acceleration_limit_dimension_mismatch));
      }
      const auto missing = [](double value) {
        return value == std::numeric_limits<double>::max();
      };
      const bool any_missing = std::any_of(acceleration_values.begin(),
                                           acceleration_values.end(), missing);
      const bool all_missing = std::all_of(acceleration_values.begin(),
                                           acceleration_values.end(), missing);
      if (any_missing && !all_missing) {
        throw core::TypedError(
            adapter_error(core::ErrorCode::kInvalidRequest,
                          core::ErrorReason::retained_acceleration_limits_partial));
      }
      if (!all_missing) {
        if (std::any_of(acceleration_values.begin(), acceleration_values.end(),
                        [](double value) {
                          return !std::isfinite(value) || value <= 0.0;
                        })) {
          throw core::TypedError(
              adapter_error(core::ErrorCode::kInvalidRequest,
                            core::ErrorReason::retained_acceleration_limits_invalid));
        }
        limits.acceleration_max_rad_s2 = std::move(acceleration_values);
      }
    }
    return core::Result<core::JointLimitsDTO>::Ok(std::move(limits));
  } catch (const core::TypedError &typed) {
    // The query's refusal is `invalid_request` + `joint_limits_unavailable`;
    // the internal reason the limits failed on is its typed cause (C18).
    auto refused = core::MakeError(core::ErrorCode::kInvalidRequest,
                                   core::ErrorReason::joint_limits_unavailable);
    core::SetCause(refused, typed.error());
    return core::Result<core::JointLimitsDTO>::Err(std::move(refused));
  } catch (const std::exception &error) {
    return core::Result<core::JointLimitsDTO>::Err(
        core::CauseOf(error, "invalid_request", "kernel",
                      core::ErrorReason::joint_limits_unavailable));
  }
}

core::Result<std::vector<std::string>>
RetainedRoboPlanKinematicsAdapter::group_joint_names(
    const std::string &command_target_id) const {
  if (command_target_id != binding_.value().command_target_id.value()) {
    return core::Result<std::vector<std::string>>::Err(adapter_error(
        core::ErrorCode::kInvalidRequest,
        core::ErrorReason::retained_joint_names_binding_mismatch));
  }
  return core::Result<std::vector<std::string>>::Ok(compiled_joint_names_);
}

std::unique_ptr<RoboPlanTrajectoryValidator>
RoboPlanTrajectoryValidator::create(
    const core::RuntimeParticipantBinding& binding,
    std::shared_ptr<roboplan::Scene> scene,
    std::shared_ptr<std::mutex> scene_mutex) {
  const auto& group = exact_angular_group(binding);
  const auto resource_joint_names = exact_resource_joint_names(binding);
  auto result = std::unique_ptr<RoboPlanTrajectoryValidator>(
      new RoboPlanTrajectoryValidator(
          std::move(scene), group.compiled_group_name,
          std::move(scene_mutex)));
  if (result->model_joint_names_ != resource_joint_names) {
    throw core::ProblemError("validator.group", core::ProblemKind::mismatch);
  }
  return result;
}

std::unique_ptr<RoboPlanCollisionTrajectoryProjector>
RoboPlanCollisionTrajectoryProjector::create(
    const core::RuntimeParticipantBinding& binding,
    std::shared_ptr<roboplan::Scene> scene,
    std::shared_ptr<std::mutex> scene_mutex) {
  const auto& group = exact_angular_group(binding);
  const auto resource_joint_names = exact_resource_joint_names(binding);
  if (!scene || !scene_mutex) {
    throw core::ProblemError("projection.scene", core::ProblemKind::missing);
  }
  {
    std::lock_guard<std::mutex> lock(*scene_mutex);
    const auto scene_group =
        scene->getJointGroupInfo(group.compiled_group_name);
    if (!scene_group || scene_group->joint_names !=
                            resource_joint_names) {
      throw core::ProblemError("projection.group", core::ProblemKind::mismatch);
    }
  }
  return std::unique_ptr<RoboPlanCollisionTrajectoryProjector>(
      new RoboPlanCollisionTrajectoryProjector(
          std::move(scene), group.compiled_group_name,
          std::move(scene_mutex)));
}

RoboPlanTrajectoryValidator::RoboPlanTrajectoryValidator(
    std::shared_ptr<roboplan::Scene> scene, std::string group_name,
    std::shared_ptr<std::mutex> scene_mutex)
    : scene_(std::move(scene)),
      group_name_(std::move(group_name)),
      scene_mutex_(std::move(scene_mutex)) {
  if (!scene_ || !scene_mutex_ || group_name_.empty()) {
    throw core::ProblemError("validator.scene", core::ProblemKind::missing);
  }
  std::lock_guard<std::mutex> lock(*scene_mutex_);
  const auto group = scene_->getJointGroupInfo(group_name_);
  if (!group) {
    throw core::ProblemError("validator.group", core::ProblemKind::missing,
                             group.error());
  }
  model_joint_names_ = group->joint_names;
  if (auto position =
          scene_->getPositionLimitVectors(group_name_, /*collapsed=*/false)) {
    position_lower_rad_.assign(position->first.data(),
                               position->first.data() + position->first.size());
    position_upper_rad_.assign(position->second.data(),
                               position->second.data() + position->second.size());
  }
  if (auto velocity = scene_->getVelocityLimitVectors(group_name_)) {
    velocity_limits_rad_s_.assign(
        velocity->second.data(),
        velocity->second.data() + velocity->second.size());
  }
  if (auto acceleration = scene_->getAccelerationLimitVectors(group_name_)) {
    acceleration_limits_rad_s2_.assign(
        acceleration->second.data(),
        acceleration->second.data() + acceleration->second.size());
  }
  if (model_joint_names_.empty() ||
      position_lower_rad_.size() != model_joint_names_.size() ||
      position_upper_rad_.size() != model_joint_names_.size() ||
      velocity_limits_rad_s_.size() != model_joint_names_.size() ||
      acceleration_limits_rad_s2_.size() != model_joint_names_.size()) {
    throw core::ProblemError("validator.limits", core::ProblemKind::incomplete);
  }
  continuous_joints_.reserve(model_joint_names_.size());
  for (std::size_t index = 0; index < model_joint_names_.size(); ++index) {
    if (model_joint_names_[index].empty() ||
        std::find(model_joint_names_.begin(),
                  model_joint_names_.begin() +
                      static_cast<std::ptrdiff_t>(index),
                  model_joint_names_[index]) !=
            model_joint_names_.begin() +
                static_cast<std::ptrdiff_t>(index)) {
      throw core::ProblemError("validator.joint_names",
                               core::ProblemKind::invalid_identifier);
    }
    velocity_limits_rad_s_[index] =
        std::abs(velocity_limits_rad_s_[index]);
    acceleration_limits_rad_s2_[index] =
        std::abs(acceleration_limits_rad_s2_[index]);
    continuous_joints_.push_back(
        static_cast<std::uint8_t>(!std::isfinite(position_lower_rad_[index]) &&
                                  !std::isfinite(position_upper_rad_[index])));
  }
}

core::ValidationResultDTO
RoboPlanTrajectoryValidator::validate_non_collision(
    const core::TrajectoryDTO& trajectory,
    const core::ValidationOptionsDTO& options,
    const core::CollisionCancellationToken& cancel) const {
  const auto cancelled = [&]() {
    return validation_cancelled(cancel.reason());
  };
  if (cancel.is_cancel_requested()) {
    return cancelled();
  }

  if (!std::isfinite(options.max_tcp_linear_speed_mps) ||
      options.max_tcp_linear_speed_mps < 0.0) {
    return invalid_request(core::ErrorReason::tcp_linear_speed_limit_invalid);
  }
  if (options.max_tcp_linear_speed_mps > 0.0 &&
      (options.tcp_frame.empty() || options.base_frame.empty())) {
    return invalid_request(core::ErrorReason::tcp_speed_frames_missing);
  }

  if (trajectory.joint_names.empty() || trajectory.waypoints.empty()) {
    return invalid_request(core::ErrorReason::trajectory_empty);
  }
  if (trajectory.cartesian_fidelity_metrics &&
      (trajectory.cartesian_waypoint_times_s.empty() ||
       !core::valid_cartesian_fidelity_metrics(
           *trajectory.cartesian_fidelity_metrics))) {
    return invalid_request(core::ErrorReason::cartesian_fidelity_evidence_invalid);
  }
  std::optional<core::MovingReplacementValidationEvidenceDTO> moving_metrics;
  if (options.retained_prefix) {
    const auto &prefix = *options.retained_prefix;
    const double duration = trajectory.waypoints.back().time_from_start_s;
    if (!std::isfinite(prefix.end_time_s) || !(prefix.end_time_s > 0.0) ||
        !std::isfinite(duration) || !(prefix.end_time_s < duration) ||
        trajectory.waypoints.front().time_from_start_s != 0.0 ||
        !std::isfinite(prefix.max_tcp_linear_speed_mps) ||
        !(prefix.max_tcp_linear_speed_mps > 0.0) ||
        prefix.successor_share.size() == 1U ||
        prefix.successor_share.size() > trajectory.waypoints.size() ||
        !std::ranges::all_of(prefix.successor_share,
                             [](double share) { return share >= 0.0 && share <= 1.0; }) ||
        !(options.max_tcp_linear_speed_mps > 0.0) || prefix.tcp_frame.empty() ||
        prefix.base_frame.empty() || options.tcp_frame.empty() ||
        options.base_frame.empty()) {
      return invalid_request(core::ErrorReason::trajectory_retained_prefix_invalid);
    }
    moving_metrics.emplace();
    moving_metrics->unchanged_prefix.trajectory_duration_s = prefix.end_time_s;
    moving_metrics->changed_future.trajectory_duration_s =
        duration - prefix.end_time_s;
    for (auto *piece :
         {&moving_metrics->unchanged_prefix, &moving_metrics->changed_future}) {
      piece->peak_abs_joint_velocity_rad_s.assign(trajectory.joint_names.size(),
                                                  0.0);
      piece->peak_abs_joint_acceleration_rad_s2.assign(
          trajectory.joint_names.size(), 0.0);
    }
  }
  const bool canonical_joint_order =
      trajectory.joint_names == model_joint_names_;
  std::vector<std::size_t> trajectory_to_model;
  if (!canonical_joint_order) {
    trajectory_to_model.reserve(trajectory.joint_names.size());
    for (std::size_t index = 0; index < trajectory.joint_names.size(); ++index) {
      const auto& joint_name = trajectory.joint_names[index];
      if (joint_name.empty() ||
          std::find(trajectory.joint_names.begin(),
                    trajectory.joint_names.begin() +
                        static_cast<std::ptrdiff_t>(index),
                    joint_name) !=
              trajectory.joint_names.begin() +
                  static_cast<std::ptrdiff_t>(index)) {
        return invalid_request(core::ErrorReason::trajectory_joint_names_invalid);
      }
      const auto model_joint =
          std::find(model_joint_names_.begin(), model_joint_names_.end(),
                    joint_name);
      if (model_joint == model_joint_names_.end()) {
        link::ErrorDetailsInvalidRequestT details;
        details.joint = joint_name;
        details.group_id = group_name_;
        return invalid_request(core::ErrorReason::trajectory_joint_not_in_group,
                               std::move(details));
      }
      trajectory_to_model.push_back(static_cast<std::size_t>(
          std::distance(model_joint_names_.begin(), model_joint)));
    }
  }
  const auto model_index_for = [&](std::size_t trajectory_index) {
    return canonical_joint_order ? trajectory_index
                                 : trajectory_to_model[trajectory_index];
  };

  constexpr double kLimitTolerance = 1e-8;
  std::vector<double> peak_joint_velocity(trajectory.joint_names.size(), 0.0);
  std::vector<double> peak_joint_acceleration(trajectory.joint_names.size(), 0.0);
  bool joint_acceleration_measured = false;
  bool prefix_boundary_seen = false;
  const auto record_piece_joint_peak = [&](std::size_t joint, double value,
                                           bool acceleration, double time,
                                           bool knot) {
    if (!moving_metrics)
      return;
    const double boundary = options.retained_prefix->end_time_s;
    const auto record = [&](core::TrajectoryValidationMetricsDTO &piece) {
      auto &peaks = acceleration ? piece.peak_abs_joint_acceleration_rad_s2
                                 : piece.peak_abs_joint_velocity_rad_s;
      peaks[joint] = std::max(peaks[joint], std::abs(value));
    };
    if (time <= boundary)
      record(moving_metrics->unchanged_prefix);
    if (time > boundary || (knot && time == boundary))
      record(moving_metrics->changed_future);
  };
  double previous_time = -1.0;
  for (std::size_t waypoint_index = 0;
       waypoint_index < trajectory.waypoints.size(); ++waypoint_index) {
    if (cancel.is_cancel_requested()) {
      return cancelled();
    }
    const auto& waypoint = trajectory.waypoints[waypoint_index];
    if (options.retained_prefix &&
        waypoint.time_from_start_s == options.retained_prefix->end_time_s)
      prefix_boundary_seen = true;
    if (!std::isfinite(waypoint.time_from_start_s) ||
        waypoint.time_from_start_s < 0.0 ||
        (waypoint_index > 0 &&
         waypoint.time_from_start_s <= previous_time)) {
      link::ErrorDetailsInvalidRequestT details;
      details.waypoint_index = waypoint_index;
      return invalid_request(core::ErrorReason::trajectory_time_invalid,
                             std::move(details));
    }
    if (waypoint.positions_rad.size() != trajectory.joint_names.size() ||
        (!waypoint.velocities_rad_s.empty() &&
         waypoint.velocities_rad_s.size() != trajectory.joint_names.size()) ||
        (!waypoint.accelerations_rad_s2.empty() &&
         waypoint.accelerations_rad_s2.size() !=
             trajectory.joint_names.size())) {
      link::ErrorDetailsInvalidRequestT details;
      details.waypoint_index = waypoint_index;
      return invalid_request(core::ErrorReason::trajectory_waypoint_shape_mismatch,
                             std::move(details));
    }

    const auto* previous =
        waypoint_index > 0 ? &trajectory.waypoints[waypoint_index - 1]
                           : nullptr;
    const auto* before_previous =
        waypoint_index > 1 ? &trajectory.waypoints[waypoint_index - 2]
                           : nullptr;
    const double segment_duration =
        previous != nullptr ? waypoint.time_from_start_s - previous_time : 0.0;
    const double previous_segment_duration =
        before_previous != nullptr
            ? previous->time_from_start_s - before_previous->time_from_start_s
            : 0.0;

    for (std::size_t joint_index = 0;
         joint_index < trajectory.joint_names.size(); ++joint_index) {
      const auto model_joint_index = model_index_for(joint_index);
      const double position = waypoint.positions_rad[joint_index];
      if (!std::isfinite(position)) {
        link::ErrorDetailsInvalidRequestT details;
        details.waypoint_index = waypoint_index;
        details.joint = trajectory.joint_names[joint_index];
        details.dimension = "position";
        return invalid_request(core::ErrorReason::trajectory_value_not_finite,
                               std::move(details));
      }
      const double lower_limit = position_lower_rad_[model_joint_index];
      const double upper_limit = position_upper_rad_[model_joint_index];
      const bool continuous = continuous_joints_[model_joint_index] != 0U;
      if (position < lower_limit - kLimitTolerance ||
          position > upper_limit + kLimitTolerance) {
        link::ErrorDetailsTrajectoryLimitsT limits;
        limits.waypoint_index = waypoint_index;
        limits.joint = trajectory.joint_names[joint_index];
        limits.limit_type = "joint_position";
        limits.measured = position;
        limits.lower_limit = lower_limit;
        limits.upper_limit = upper_limit;
        return limitation(core::ErrorReason::trajectory_position_limit_exceeded,
                          std::move(limits));
      }
      if (!waypoint.velocities_rad_s.empty()) {
        const double velocity = waypoint.velocities_rad_s[joint_index];
        if (!std::isfinite(velocity)) {
          link::ErrorDetailsInvalidRequestT details;
          details.waypoint_index = waypoint_index;
          details.joint = trajectory.joint_names[joint_index];
          details.dimension = "velocity";
          return invalid_request(core::ErrorReason::trajectory_value_not_finite,
                                 std::move(details));
        }
        const double velocity_limit =
            velocity_limits_rad_s_[model_joint_index];
        peak_joint_velocity[joint_index] =
            std::max(peak_joint_velocity[joint_index], std::abs(velocity));
        record_piece_joint_peak(joint_index, velocity, false,
                                waypoint.time_from_start_s, true);
        if (std::abs(velocity) > velocity_limit + kLimitTolerance) {
          link::ErrorDetailsTrajectoryLimitsT limits;
          limits.waypoint_index = waypoint_index;
          limits.joint = trajectory.joint_names[joint_index];
          limits.limit_type = "joint_velocity";
          limits.measured = velocity;
          limits.limit = velocity_limit;
          return limitation(core::ErrorReason::trajectory_velocity_limit_exceeded,
                            std::move(limits));
        }
      }
      if (!waypoint.accelerations_rad_s2.empty()) {
        const double acceleration =
            waypoint.accelerations_rad_s2[joint_index];
        if (!std::isfinite(acceleration)) {
          link::ErrorDetailsInvalidRequestT details;
          details.waypoint_index = waypoint_index;
          details.joint = trajectory.joint_names[joint_index];
          details.dimension = "acceleration";
          return invalid_request(core::ErrorReason::trajectory_value_not_finite,
                                 std::move(details));
        }
        const double acceleration_limit =
            acceleration_limits_rad_s2_[model_joint_index];
        peak_joint_acceleration[joint_index] = std::max(
            peak_joint_acceleration[joint_index], std::abs(acceleration));
        record_piece_joint_peak(joint_index, acceleration, true,
                                waypoint.time_from_start_s, true);
        joint_acceleration_measured = true;
        if (std::abs(acceleration) >
            acceleration_limit + kLimitTolerance) {
          link::ErrorDetailsTrajectoryLimitsT limits;
          limits.waypoint_index = waypoint_index;
          limits.joint = trajectory.joint_names[joint_index];
          limits.limit_type = "joint_acceleration";
          limits.measured = acceleration;
          limits.limit = acceleration_limit;
          return limitation(core::ErrorReason::trajectory_acceleration_limit_exceeded,
                            std::move(limits));
        }
      }

      if (previous != nullptr) {
        double delta = waypoint.positions_rad[joint_index] -
                       previous->positions_rad[joint_index];
        if (continuous) {
          delta = std::remainder(delta, 2.0 * std::numbers::pi);
        }
        const double segment_velocity = delta / segment_duration;
        const double velocity_limit =
            velocity_limits_rad_s_[model_joint_index];
        peak_joint_velocity[joint_index] = std::max(
            peak_joint_velocity[joint_index], std::abs(segment_velocity));
        record_piece_joint_peak(joint_index, segment_velocity, false,
                                waypoint.time_from_start_s, false);
        if (std::abs(segment_velocity) >
            velocity_limit + kLimitTolerance) {
          link::ErrorDetailsTrajectoryLimitsT limits;
          limits.segment_index = waypoint_index - 1;
          limits.joint = trajectory.joint_names[joint_index];
          limits.limit_type = "joint_velocity";
          limits.measured = segment_velocity;
          limits.limit = velocity_limit;
          return limitation(core::ErrorReason::trajectory_segment_velocity_limit_exceeded,
                            std::move(limits));
        }

        if (before_previous != nullptr) {
          const double acceleration_interval =
              0.5 * (previous_segment_duration + segment_duration);
          double previous_delta =
              previous->positions_rad[joint_index] -
              before_previous->positions_rad[joint_index];
          if (continuous) {
            previous_delta =
                std::remainder(previous_delta, 2.0 * std::numbers::pi);
          }
          const double previous_velocity =
              previous_delta / previous_segment_duration;
          const double acceleration =
              (segment_velocity - previous_velocity) /
              acceleration_interval;
          const double acceleration_limit =
              acceleration_limits_rad_s2_[model_joint_index];
          peak_joint_acceleration[joint_index] = std::max(
              peak_joint_acceleration[joint_index], std::abs(acceleration));
          record_piece_joint_peak(joint_index, acceleration, true,
                                  waypoint.time_from_start_s, false);
          joint_acceleration_measured = true;
          if (std::abs(acceleration) >
              acceleration_limit + kLimitTolerance) {
            link::ErrorDetailsTrajectoryLimitsT limits;
            limits.segment_index = waypoint_index - 1;
            limits.joint = trajectory.joint_names[joint_index];
            limits.limit_type = "joint_acceleration";
            limits.measured = acceleration;
            limits.limit = acceleration_limit;
            return limitation(
                core::ErrorReason::trajectory_segment_acceleration_limit_exceeded,
                std::move(limits));
          }
        }
      }
    }
    previous_time = waypoint.time_from_start_s;
  }
  if (options.retained_prefix && !prefix_boundary_seen) {
    return invalid_request(core::ErrorReason::trajectory_retained_prefix_boundary_missing);
  }

  std::optional<double> peak_tcp_linear_speed_mps;
  std::optional<std::string> peak_tcp_linear_speed_frame;
  if (options.max_tcp_linear_speed_mps > 0.0 &&
      !options.tcp_frame.empty() && trajectory.waypoints.size() >= 2) {
    if (trajectory.joint_names.size() != model_joint_names_.size()) {
      link::ErrorDetailsInvalidRequestT details;
      details.group_id = group_name_;
      return invalid_request(core::ErrorReason::trajectory_joint_group_incomplete,
                             std::move(details));
    }
    // The admitted limit holds at the active TCP; the retained prefix of a
    // moving replacement keeps the source's own TCP.
    const auto speed_started = std::chrono::steady_clock::now();
    try {
      std::lock_guard<std::mutex> lock(*scene_mutex_);
      const auto position_in_frames = [&](const Eigen::VectorXd &q,
                                          const std::string &tcp_frame,
                                          const std::string &base_frame) {
        const Eigen::Matrix4d robot_base_from_tcp =
            scene_->forwardKinematics(q, tcp_frame);
        Eigen::Matrix4d requested_base_from_robot_base =
            Eigen::Matrix4d::Identity();
        if (!is_world_frame(base_frame)) {
          requested_base_from_robot_base =
              scene_->forwardKinematics(q, base_frame).inverse();
        }
        const Eigen::Matrix4d tcp_transform =
            requested_base_from_robot_base * robot_base_from_tcp;
        return Eigen::Vector3d{tcp_transform(0, 3), tcp_transform(1, 3),
                               tcp_transform(2, 3)};
      };
      struct SpeedPeak final {
        double speed{};
        std::size_t segment_index{};
        double segment_duration_s{};
        const std::string *frame{};
        const std::string *frame_role_id{};
        double limit{};
      };
      SpeedPeak whole;
      SpeedPeak prefix;
      // A blend's corner after the cut: the cap mixed from the prefix's to the
      // successor's (successor_share), in the successor's frames. Its segment
      // nearest to, or furthest over, its own cap.
      SpeedPeak corner;
      double corner_speed = 0.0;
      SpeedPeak future;
      std::size_t cut_index = 0U;
      const auto corner_cap = [&](std::size_t knot) {
        const auto &retained = *options.retained_prefix;
        const double share = retained.successor_share[knot - cut_index];
        return retained.max_tcp_linear_speed_mps +
               share * (options.max_tcp_linear_speed_mps -
                        retained.max_tcp_linear_speed_mps);
      };
      std::vector<Eigen::VectorXd> full_positions;
      full_positions.reserve(trajectory.waypoints.size());
      for (const auto &waypoint : trajectory.waypoints) {
        Eigen::VectorXd group_q(
            static_cast<Eigen::Index>(model_joint_names_.size()));
        for (std::size_t joint_index = 0;
             joint_index < trajectory.joint_names.size(); ++joint_index) {
          group_q[static_cast<Eigen::Index>(model_index_for(joint_index))] =
              waypoint.positions_rad[joint_index];
        }
        full_positions.push_back(
            scene_->toFullJointPositions(group_name_, group_q));
      }
      Eigen::Vector3d previous_position = Eigen::Vector3d::Zero();
      bool have_previous = false;
      for (std::size_t waypoint_index = 0;
           waypoint_index < trajectory.waypoints.size(); ++waypoint_index) {
        if (cancel.is_cancel_requested()) {
          return cancelled();
        }
        const auto &waypoint = trajectory.waypoints[waypoint_index];
        const auto &q = full_positions[waypoint_index];
        const bool prefix_point =
            options.retained_prefix &&
            waypoint.time_from_start_s <= options.retained_prefix->end_time_s;
        const auto &frame = prefix_point ? options.retained_prefix->tcp_frame
                                         : options.tcp_frame;
        const auto &frame_role_id =
            prefix_point ? options.retained_prefix->tcp_frame_role_id
                         : options.tcp_frame_role_id;
        const auto &base_frame = prefix_point
                                     ? options.retained_prefix->base_frame
                                     : options.base_frame;
        const Eigen::Vector3d tcp_position =
            position_in_frames(q, frame, base_frame);
        if (moving_metrics && !tcp_position.allFinite()) {
          return invalid_request(core::ErrorReason::tcp_speed_validation_nonfinite);
        }
        if (have_previous) {
          const double duration =
              waypoint.time_from_start_s -
              trajectory.waypoints[waypoint_index - 1].time_from_start_s;
          const double speed =
              (tcp_position - previous_position).norm() / duration;
          if (moving_metrics && !std::isfinite(speed)) {
            return invalid_request(core::ErrorReason::tcp_speed_validation_nonfinite);
          }
          SpeedPeak sample{speed, waypoint_index - 1, duration, &frame,
                           &frame_role_id};
          if (speed > whole.speed || whole.frame == nullptr)
            whole = sample;
          if (moving_metrics) {
            if (!prefix_point &&
                waypoint_index - cut_index <
                    options.retained_prefix->successor_share.size()) {
              sample.limit = std::max(corner_cap(waypoint_index - 1),
                                      corner_cap(waypoint_index));
              corner_speed = std::max(corner_speed, speed);
              if (corner.frame == nullptr ||
                  speed - sample.limit > corner.speed - corner.limit)
                corner = sample;
            } else {
              auto &piece = prefix_point ? prefix : future;
              if (speed > piece.speed || piece.frame == nullptr)
                piece = sample;
            }
          }
        }
        previous_position = tcp_position;
        if (options.retained_prefix &&
            waypoint.time_from_start_s == options.retained_prefix->end_time_s)
          cut_index = waypoint_index;
        if (options.retained_prefix &&
            waypoint.time_from_start_s == options.retained_prefix->end_time_s &&
            (options.retained_prefix->tcp_frame != options.tcp_frame ||
             options.retained_prefix->base_frame != options.base_frame)) {
          // Restart only TCP position history in the successor frames at
          // the exact shared knot. Joint secant/triple history stays intact.
          previous_position =
              position_in_frames(q, options.tcp_frame, options.base_frame);
          if (!previous_position.allFinite()) {
            return invalid_request(core::ErrorReason::tcp_speed_validation_nonfinite);
          }
        }
        have_previous = true;
      }
      peak_tcp_linear_speed_mps = whole.speed;
      if (whole.frame != nullptr)
        peak_tcp_linear_speed_frame = *whole.frame;
      if (moving_metrics) {
        moving_metrics->unchanged_prefix.peak_tcp_linear_speed_mps =
            prefix.speed;
        moving_metrics->changed_future.peak_tcp_linear_speed_mps =
            std::max(corner_speed, future.speed);
      }
      SpeedPeak measured = whole;
      double speed_limit = options.max_tcp_linear_speed_mps;
      std::string measured_tcp_frame = options.tcp_frame;
      std::string measured_base_frame = options.base_frame;
      if (moving_metrics) {
        if (prefix.speed >
            options.retained_prefix->max_tcp_linear_speed_mps +
                kLimitTolerance) {
          measured = prefix;
          speed_limit = options.retained_prefix->max_tcp_linear_speed_mps;
          measured_tcp_frame = options.retained_prefix->tcp_frame;
          measured_base_frame = options.retained_prefix->base_frame;
        } else if (corner.speed > corner.limit + kLimitTolerance) {
          measured = corner;
          speed_limit = corner.limit;
        } else {
          measured = future;
        }
      }
      if (measured.speed > speed_limit + kLimitTolerance) {
        const auto speed_duration_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - speed_started)
                .count();
        link::ErrorDetailsTrajectoryLimitsT limits;
        limits.limit_type = "tcp_linear_speed";
        limits.segment_index = measured.segment_index;
        limits.max_segment_index = measured.segment_index;
        limits.max_segment_dt_s = measured.segment_duration_s;
        limits.tcp_frame = measured_tcp_frame;
        limits.base_frame = measured_base_frame;
        limits.frame = *measured.frame;
        limits.measured = measured.speed;
        limits.limit = speed_limit;
        limits.units = "m/s";
        limits.waypoint_count = trajectory.waypoints.size();
        limits.trajectory_duration_s =
            trajectory.waypoints.back().time_from_start_s;
        limits.speed_validation_duration_ns = speed_duration_ns;
        limits.collision_validation_duration_ns = 0;
        if (!measured.frame_role_id->empty())
          limits.frame_role = *measured.frame_role_id;
        return limitation(core::ErrorReason::tcp_linear_speed_limit_exceeded,
                          std::move(limits));
      }
    } catch (const std::exception& error) {
      return core::ValidationResultDTO{
          false, core::CauseOf(error, "internal_error", "kernel",
                               core::ErrorReason::tcp_speed_validation_failed)};
    }
  }

  core::TrajectoryValidationMetricsDTO metrics{
      trajectory.waypoints.back().time_from_start_s,
      std::move(peak_joint_velocity),
      joint_acceleration_measured ? std::move(peak_joint_acceleration)
                                  : std::vector<double>{},
      peak_tcp_linear_speed_mps,
      trajectory.cartesian_fidelity_metrics};
  metrics.peak_tcp_linear_speed_frame = std::move(peak_tcp_linear_speed_frame);
  core::ValidationResultDTO result{true, std::nullopt, std::move(metrics)};
  if (moving_metrics) {
    if (!joint_acceleration_measured) {
      moving_metrics->unchanged_prefix.peak_abs_joint_acceleration_rad_s2
          .clear();
      moving_metrics->changed_future.peak_abs_joint_acceleration_rad_s2.clear();
    }
    result.moving_replacement = std::move(moving_metrics);
  }
  return result;
}

core::Result<core::TrajectoryDTO>
RoboPlanCollisionTrajectoryProjector::expand_for_collision(
    const core::TrajectoryDTO& trajectory,
    const core::RobotStateDTO& observed_start_state) const {
  if (trajectory.waypoints.empty()) {
    return core::Result<core::TrajectoryDTO>::Ok(trajectory);
  }
  try {
    std::lock_guard<std::mutex> lock(*scene_mutex_);
    const auto current_q = scene_->getCurrentJointPositions();
    const auto full_q_size = static_cast<std::size_t>(current_q.size());
    if (full_q_size == 0) {
      return core::Result<core::TrajectoryDTO>::Ok(trajectory);
    }

    const auto& model = scene_->getModel();
    std::vector<std::string> full_joint_names(full_q_size);
    for (pinocchio::JointIndex joint_id = 1;
         joint_id < static_cast<pinocchio::JointIndex>(model.names.size());
         ++joint_id) {
      if (joint_id >= static_cast<pinocchio::JointIndex>(model.nqs.size()) ||
          joint_id >= static_cast<pinocchio::JointIndex>(model.idx_qs.size()) ||
          model.nqs[joint_id] != 1) {
        continue;
      }
      const auto q_index = model.idx_qs[joint_id];
      if (q_index >= 0 && static_cast<std::size_t>(q_index) < full_q_size) {
        full_joint_names[static_cast<std::size_t>(q_index)] =
            model.names[static_cast<std::size_t>(joint_id)];
      }
    }
    for (std::size_t index = 0; index < full_joint_names.size(); ++index) {
      if (full_joint_names[index].empty()) {
        full_joint_names[index] = "q[" + std::to_string(index) + "]";
      }
    }

    const auto group = scene_->getJointGroupInfo(group_name_);
    if (!group) {
      link::ErrorDetailsCollisionT details;
      details.group_id = group_name_;
      auto refused = collision_error(core::ErrorReason::active_group_unavailable,
                                     std::move(details));
      core::SetExternalText(refused, group.error());
      return core::Result<core::TrajectoryDTO>::Err(std::move(refused));
    }
    if (group->joint_names.size() !=
        static_cast<std::size_t>(group->q_indices.size())) {
      link::ErrorDetailsCollisionT details;
      details.group_id = group_name_;
      return core::Result<core::TrajectoryDTO>::Err(collision_error(
          core::ErrorReason::active_group_contains_mimic_or_fixed_entries,
          std::move(details)));
    }
    std::map<std::string, Eigen::Index> q_index_by_joint;
    for (std::size_t index = 0; index < group->joint_names.size(); ++index) {
      const auto q_index =
          group->q_indices[static_cast<Eigen::Index>(index)];
      if (q_index < 0 || q_index >= current_q.size()) {
        link::ErrorDetailsCollisionT details;
        details.group_id = group_name_;
        details.joint = group->joint_names[index];
        return core::Result<core::TrajectoryDTO>::Err(collision_error(
            core::ErrorReason::active_group_q_index_out_of_range,
            std::move(details)));
      }
      q_index_by_joint.emplace(group->joint_names[index], q_index);
    }

    // Coordinates are mapped by name. A state or trajectory whose length
    // equals the full model is still never taken as full-model positional.
    Eigen::VectorXd baseline = current_q;
    const auto& observed_names = observed_start_state.joint_names;
    const auto& observed_positions = observed_start_state.positions_rad;
    bool observed_valid = observed_names.size() == observed_positions.size();
    if (observed_valid && observed_names == full_joint_names) {
      baseline = vector_from_std(observed_positions);
    } else if (observed_valid &&
               observed_names.size() == q_index_by_joint.size()) {
      std::set<std::string> seen;
      for (std::size_t index = 0; observed_valid && index < observed_names.size();
           ++index) {
        const auto found = q_index_by_joint.find(observed_names[index]);
        observed_valid = found != q_index_by_joint.end() &&
                         seen.insert(observed_names[index]).second;
        if (observed_valid) baseline[found->second] = observed_positions[index];
      }
    } else {
      observed_valid = false;
    }
    if (!observed_valid || !baseline.allFinite()) {
      link::ErrorDetailsCollisionT details;
      details.expected_position_count = full_q_size;
      details.observed_position_count = observed_positions.size();
      return core::Result<core::TrajectoryDTO>::Err(collision_error(
          core::ErrorReason::collision_projection_observed_state_invalid,
          std::move(details)));
    }

    if (trajectory.joint_names == full_joint_names) {
      return core::Result<core::TrajectoryDTO>::Ok(trajectory);
    }

    core::TrajectoryDTO expanded;
    expanded.joint_names = std::move(full_joint_names);
    expanded.waypoints.reserve(trajectory.waypoints.size());
    for (const auto& waypoint : trajectory.waypoints) {
      if (waypoint.positions_rad.size() != trajectory.joint_names.size()) {
        link::ErrorDetailsCollisionT details;
        details.joint_count = trajectory.joint_names.size();
        details.position_count = waypoint.positions_rad.size();
        return core::Result<core::TrajectoryDTO>::Err(collision_error(
            core::ErrorReason::waypoint_position_count_mismatch,
            std::move(details)));
      }
      auto expanded_waypoint = waypoint;
      expanded_waypoint.positions_rad.assign(
          baseline.data(), baseline.data() + baseline.size());
      for (std::size_t index = 0; index < trajectory.joint_names.size();
           ++index) {
        const auto q_index =
            q_index_by_joint.find(trajectory.joint_names[index]);
        if (q_index == q_index_by_joint.end()) {
          link::ErrorDetailsCollisionT details;
          details.group_id = group_name_;
          details.joint = trajectory.joint_names[index];
          return core::Result<core::TrajectoryDTO>::Err(collision_error(
              core::ErrorReason::trajectory_joint_not_in_active_group,
              std::move(details)));
        }
        expanded_waypoint.positions_rad[static_cast<std::size_t>(
            q_index->second)] = waypoint.positions_rad[index];
      }
      expanded.waypoints.push_back(std::move(expanded_waypoint));
    }
    return core::Result<core::TrajectoryDTO>::Ok(std::move(expanded));
  } catch (const std::exception& error) {
    return core::Result<core::TrajectoryDTO>::Err(
        core::CauseOf(error, "validation_collision", "kernel",
                      core::ErrorReason::collision_projection_exception));
  }
}

std::shared_ptr<const RetainedKinematicModelGeneration>
make_retained_motion_model_generation(
    const core::RuntimeParticipantBinding& motion_binding,
    std::shared_ptr<roboplan::Scene> scene,
    std::shared_ptr<std::mutex> scene_mutex,
    std::shared_ptr<RetainedKinematicStateProjector> state_projector,
    std::vector<std::string> mounted_frame_names) {
  if (!scene || !scene_mutex || !state_projector) {
    throw core::ProblemError("model_generation", core::ProblemKind::missing);
  }
  auto generation = std::make_shared<RetainedKinematicModelGeneration>();
  generation->kinematics = std::make_shared<RetainedRoboPlanKinematicsAdapter>(
      motion_binding, scene, scene_mutex, std::move(mounted_frame_names));
  generation->trajectory_validator =
      RoboPlanTrajectoryValidator::create(motion_binding, scene, scene_mutex);
  generation->collision_trajectory_projector =
      RoboPlanCollisionTrajectoryProjector::create(motion_binding, scene,
                                                   scene_mutex);
  generation->scene = std::move(scene);
  generation->scene_mutex = std::move(scene_mutex);
  generation->state_projector = std::move(state_projector);
  return generation;
}

RetainedKinematicModelProxy::RetainedKinematicModelProxy(
    std::shared_ptr<const RetainedKinematicModelGeneration> generation)
    : generation_(std::move(generation)) {
  if (!generation_ || !generation_->kinematics ||
      !generation_->trajectory_validator ||
      !generation_->collision_trajectory_projector) {
    throw core::ProblemError("model_proxy.generation",
                             core::ProblemKind::incomplete);
  }
}

void RetainedKinematicModelProxy::ReplaceGeneration(
    std::shared_ptr<const RetainedKinematicModelGeneration> candidate) {
  if (!candidate || !candidate->kinematics ||
      !candidate->trajectory_validator ||
      !candidate->collision_trajectory_projector) {
    throw core::ProblemError("model_proxy.replacement",
                             core::ProblemKind::incomplete);
  }
  std::unique_lock lock(mutex_);
  generation_ = std::move(candidate);
}

std::shared_ptr<const RetainedKinematicModelGeneration>
RetainedKinematicModelProxy::current_generation() const {
  std::shared_lock lock(mutex_);
  return generation_;
}

core::Result<core::Pose3DTO> RetainedKinematicModelProxy::forward_kinematics(
    const core::FkRequestDTO& request) const {
  std::shared_lock lock(mutex_);
  return generation_->kinematics->forward_kinematics(request);
}

core::Result<std::map<std::string, core::Pose3DTO>>
RetainedKinematicModelProxy::forward_kinematics_batch(
    const core::RobotStateDTO& robot_state,
    const std::vector<std::string>& target_frames,
    const std::string& base_frame) const {
  std::shared_lock lock(mutex_);
  return generation_->kinematics->forward_kinematics_batch(
      robot_state, target_frames, base_frame);
}

core::Result<core::JointLimitsDTO> RetainedKinematicModelProxy::joint_limits(
    const std::string& component_id,
    const std::string& command_target_id) const {
  std::shared_lock lock(mutex_);
  return generation_->kinematics->joint_limits(component_id,
                                               command_target_id);
}

core::Result<std::vector<std::string>>
RetainedKinematicModelProxy::group_joint_names(
    const std::string& command_target_id) const {
  std::shared_lock lock(mutex_);
  return generation_->kinematics->group_joint_names(command_target_id);
}

core::ValidationResultDTO RetainedKinematicModelProxy::validate_non_collision(
    const core::TrajectoryDTO& trajectory,
    const core::ValidationOptionsDTO& options,
    const core::CollisionCancellationToken& cancel) const {
  std::shared_lock lock(mutex_);
  return generation_->trajectory_validator->validate_non_collision(
      trajectory, options, cancel);
}

core::Result<core::TrajectoryDTO>
RetainedKinematicModelProxy::expand_for_collision(
    const core::TrajectoryDTO& trajectory,
    const core::RobotStateDTO& observed_start_state) const {
  std::shared_lock lock(mutex_);
  return generation_->collision_trajectory_projector->expand_for_collision(
      trajectory, observed_start_state);
}

}  // namespace manyforge::roboplan_backend
