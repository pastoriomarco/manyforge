#include <algorithm>
#include <chrono>
#include <cmath>
#include "roboplan_planner_backend_test_access.hpp"

#include <manyforge_core/process_diagnostics.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_roboplan/roboplan_planner_backend.hpp>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <thread>
#include <string>
#include <string_view>
#include <utility>

namespace manyforge::roboplan_backend {
namespace {

using core::ErrorCode;
using core::ErrorDTO;

// Declared before the projection lock: what admission's offer restore left
// is released, and its refusal logged, after the lock (OD-649).
struct AfterProjectionLock final {
  OccupancyMapRestore restore;
  ~AfterProjectionLock() {
    if (restore.refusal)
      core::LogLine(core::LogSeverity::kError,
                    "occupancy map: the planner refused the map: " +
                        core::ErrorJson(*restore.refusal),
                    restore.refusal->code);
  }
};

[[nodiscard]] ErrorDTO error(const ErrorCode code,
                             const core::ErrorReason reason) {
  return core::MakeError(core::to_string(code), reason);
}

// A caught transport failure: a ManyForge typed error becomes the cause, any
// other (outside) exception's text becomes external_text.
[[nodiscard]] ErrorDTO transport_error(const ErrorCode code,
                                       const core::ErrorReason reason,
                                       const std::exception &exception) {
  auto carrier = core::MakeError(core::to_string(code), reason);
  if (dynamic_cast<const core::TypedError *>(&exception) != nullptr ||
      dynamic_cast<const core::ProblemError *>(&exception) != nullptr) {
    core::SetCause(carrier,
                   core::CauseOf(exception, carrier.code, "kernel"));
  } else {
    core::SetExternalText(carrier, exception.what());
  }
  return carrier;
}

[[nodiscard]] core::PlanResultDTO plan_error(ErrorDTO value) {
  return {std::nullopt, std::move(value), {}};
}

[[nodiscard]] core::IkResultDTO ik_error(ErrorDTO value) {
  return {false, {}, {}, {}, std::move(value)};
}

[[nodiscard]] std::optional<ErrorDTO> validate_retained_projection(
    const core::ProjectionLeaseBindingDTO &binding,
    const core::CollisionWorldSnapshotPtr &world,
    const std::shared_ptr<const core::CollisionPolicySnapshot> &policy) {
  if (!binding.valid() || !world || !policy ||
      world->revision.revision_id == 0U ||
      !core::IsExactLowercaseSha256Digest(world->revision.content_hash) ||
      policy->revision.revision_id == 0U ||
      !core::IsExactLowercaseSha256Digest(policy->revision.content_hash)) {
    return error(ErrorCode::kInvalidRequest, core::ErrorReason::native_planner_projection_inventory_invalid);
  }
  return std::nullopt;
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

[[nodiscard]] bool
frame_matches_binding(const core::ResolvedFrameDTO &frame,
                      const RoboPlanCandidateBindingDTO &binding) {
  if (core::compiled_frame_name(frame).empty()) {
    return false;
  }
  if (const auto *component =
          std::get_if<core::ResolvedComponentModelFrameDTO>(&frame)) {
    // A shape check only: the owner-issued inventory
    // (retained_motion_planner_frames) holds each frame once, owner-stamped,
    // so a tool mounted on the motion component keeps its own component and
    // model identity; motion-model frames keep its revision. Requests match
    // the inventory exactly (contains_frame).
    return !component->controllable_component_id.empty() &&
           !component->model_instance_id.empty() &&
           !component->model_revision.empty() &&
           !component->frame_role_id.empty() &&
           (component->model_instance_id != binding.model_instance_id ||
            component->model_revision == binding.model_revision);
  }
  if (const auto *passive =
          std::get_if<core::ResolvedPassiveModelFrameDTO>(&frame)) {
    return passive->model_instance_id == binding.model_instance_id &&
           passive->model_revision == binding.model_revision &&
           !passive->frame_role_id.empty();
  }
  return !std::get<core::ResolvedCellFrameDTO>(frame).cell_id.empty();
}

[[nodiscard]] bool contains_frame(const RoboPlanCandidateBindingDTO &binding,
                                  const core::ResolvedFrameDTO &frame) {
  return std::count(binding.permitted_frames.begin(),
                    binding.permitted_frames.end(), frame) == 1;
}

[[nodiscard]] bool
frame_inventory_valid(const RoboPlanCandidateBindingDTO &binding) {
  if (binding.permitted_frames.empty() ||
      binding.permitted_frames.size() > 4096U) {
    return false;
  }
  return std::all_of(binding.permitted_frames.begin(),
                     binding.permitted_frames.end(), [&](const auto &frame) {
                       return frame_matches_binding(frame, binding) &&
                              contains_frame(binding, frame);
                     });
}

[[nodiscard]] bool
binding_shape_valid(const RoboPlanCandidateBindingDTO &binding) {
  return !binding.controllable_component_id.empty() &&
         !binding.command_target_id.empty() &&
         !binding.model_instance_id.empty() &&
         !binding.model_revision.empty() &&
         !binding.compiled_group_name.empty() &&
         unique_nonempty(binding.resources) &&
         unique_nonempty_strings(binding.compiled_joint_names) &&
         binding.resources.size() == binding.compiled_joint_names.size() &&
         frame_inventory_valid(binding);
}

[[nodiscard]] bool contains_exact_model_binding(
    const std::vector<core::PlannerModelBindingDTO> &models,
    const RoboPlanCandidateBindingDTO &binding) {
  return std::count(models.begin(), models.end(),
                    core::PlannerModelBindingDTO{binding.model_instance_id,
                                                 binding.model_revision}) == 1;
}

[[nodiscard]] bool runtime_units_valid(
    const std::vector<core::PlannerRuntimeUnitBindingDTO> &units) {
  std::set<std::pair<core::RuntimeUnitId, core::RuntimeEpoch>> identities;
  for (const auto &unit : units) {
    if (unit.runtime_unit_id.empty() || unit.runtime_epoch.empty() ||
        !identities.emplace(unit.runtime_unit_id, unit.runtime_epoch).second) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool state_matches_request(const core::PlanRequestDTO &request) {
  const auto &state = request.start_state;
  return state.controllable_component_id == request.controllable_component_id &&
         state.command_target_id == request.command_target_id &&
         state.control_domain_id == request.control_domain_id &&
         state.control_domain_revision == request.control_domain_revision &&
         state.control_binding_id == request.control_binding_id &&
         state.control_binding_revision == request.control_binding_revision &&
         state.controller_topology_id == request.controller_topology_id &&
         state.topology_revision == request.topology_revision &&
         state.control_route_id == request.control_route_id &&
         state.active_control_configuration_id ==
             request.active_control_configuration_id &&
         state.active_control_configuration_generation ==
             request.active_control_configuration_generation &&
         state.resources == request.resources &&
         state.joint_names == request.model_group_binding.compiled_joint_names;
}

[[nodiscard]] std::optional<ErrorDTO>
validate_plan_binding(const core::PlanRequestDTO &request,
                      const core::ProjectionLeaseBindingDTO &projection,
                      const RoboPlanCandidateBindingDTO &binding) {
  const auto &requested_revision =
      request.projection_binding.projection_revision;
  const auto &anchored_revision = projection.projection_revision;
  if (!request.projection_binding.valid() ||
      requested_revision.retained_bundle_id !=
          anchored_revision.retained_bundle_id ||
      requested_revision.graph_revision != anchored_revision.graph_revision ||
      requested_revision.scene_revision.scene_id !=
          anchored_revision.scene_revision.scene_id) {
    return error(ErrorCode::kInvalidRequest, core::ErrorReason::native_planner_projection_binding_mismatch);
  }
  if (!request.operation_id.nonzero() || !request.participant_id.nonzero() ||
      request.program_revision.empty() ||
      request.program_binding_id.empty() ||
      request.move_id.empty() || request.component_type_id.empty() ||
      request.component_type_revision.empty() ||
      request.capability_id.empty() ||
      request.capability_definition_revision.empty() ||
      request.control_domain_id.empty() ||
      request.control_domain_revision.empty() ||
      request.control_binding_id.empty() ||
      request.control_binding_revision.empty() ||
      request.control_interface_contract_id.empty() ||
      request.control_interface_revision.empty() ||
      request.controller_topology_id.empty() ||
      request.topology_revision.empty() || request.control_route_id.empty() ||
      request.activation_set_id.empty() ||
      request.active_control_configuration_id.empty() ||
      !request.active_control_configuration_generation.nonzero() ||
      request.provider_instance_id.empty() ||
      request.provider_manifest_id.empty() ||
      request.provider_manifest_revision.empty() ||
      request.provider_runtime_epoch.empty() ||
      !runtime_units_valid(request.runtime_unit_bindings)) {
    return error(ErrorCode::kInvalidRequest, core::ErrorReason::native_planner_runtime_identity_incomplete);
  }
  if (request.controllable_component_id != binding.controllable_component_id ||
      request.command_target_id != binding.command_target_id ||
      request.model_group_binding.model_instance_id !=
          binding.model_instance_id ||
      request.model_group_binding.model_revision != binding.model_revision ||
      request.model_group_binding.model_group_role_id.empty() ||
      request.model_group_binding.compiled_group_name !=
          binding.compiled_group_name ||
      request.model_group_binding.compiled_joint_names !=
          binding.compiled_joint_names ||
      !contains_exact_model_binding(request.model_bindings, binding) ||
      request.resources != binding.resources ||
      !contains_frame(binding, request.base_frame) ||
      !contains_frame(binding, request.tcp_frame)) {
    return error(ErrorCode::kInvalidRequest, core::ErrorReason::native_planner_participant_binding_mismatch);
  }
  const auto state = core::validate_controlled_state(request.start_state);
  if (!state.ok() || !state_matches_request(request)) {
    return error(ErrorCode::kStartStateMismatch, core::ErrorReason::native_planner_start_state_binding_mismatch);
  }
  return std::nullopt;
}

[[nodiscard]] bool ik_state_matches_request(const core::IkRequestDTO &request) {
  const auto &state = request.seed_state;
  return state.controllable_component_id == request.controllable_component_id &&
         state.command_target_id == request.command_target_id &&
         state.resources == request.resources;
}

[[nodiscard]] std::optional<ErrorDTO>
validate_ik_binding(const core::IkRequestDTO &request,
                    const core::ProjectionLeaseBindingDTO &projection,
                    const RoboPlanCandidateBindingDTO &binding) {
  const auto &requested_revision =
      request.projection_binding.projection_revision;
  const auto &anchored_revision = projection.projection_revision;
  if (!request.projection_binding.valid() ||
      requested_revision.retained_bundle_id !=
          anchored_revision.retained_bundle_id ||
      requested_revision.graph_revision != anchored_revision.graph_revision ||
      requested_revision.scene_revision.scene_id !=
          anchored_revision.scene_revision.scene_id) {
    return error(ErrorCode::kInvalidRequest, core::ErrorReason::native_ik_projection_binding_mismatch);
  }
  if (request.controllable_component_id != binding.controllable_component_id ||
      request.command_target_id != binding.command_target_id ||
      !contains_exact_model_binding(request.model_bindings, binding) ||
      request.resources != binding.resources ||
      !contains_frame(binding, request.base_frame) ||
      !contains_frame(binding, request.tcp_frame) ||
      request.seed_state.joint_names != binding.compiled_joint_names) {
    return error(ErrorCode::kInvalidRequest, core::ErrorReason::native_ik_participant_binding_mismatch);
  }
  const auto state = core::validate_controlled_state(request.seed_state);
  if (!state.ok() || !ik_state_matches_request(request)) {
    return error(ErrorCode::kStartStateMismatch, core::ErrorReason::native_ik_seed_binding_mismatch);
  }
  if (!std::isfinite(request.timeout_s)) {
    return error(ErrorCode::kInvalidRequest, core::ErrorReason::native_ik_timeout_invalid);
  }
  return std::nullopt;
}

[[nodiscard]] bool
trajectory_shape_valid(const core::TrajectoryDTO &trajectory,
                       const RoboPlanCandidateBindingDTO &binding) {
  if (trajectory.resources != binding.resources ||
      trajectory.joint_names != binding.compiled_joint_names ||
      trajectory.waypoints.size() < 2U) {
    return false;
  }
  double previous = -1.0;
  for (const auto &waypoint : trajectory.waypoints) {
    const auto dimension = binding.resources.size();
    if (!std::isfinite(waypoint.time_from_start_s) ||
        waypoint.time_from_start_s < 0.0 ||
        waypoint.time_from_start_s <= previous ||
        waypoint.positions_rad.size() != dimension ||
        (!waypoint.velocities_rad_s.empty() &&
         waypoint.velocities_rad_s.size() != dimension) ||
        (!waypoint.accelerations_rad_s2.empty() &&
         waypoint.accelerations_rad_s2.size() != dimension) ||
        !std::all_of(waypoint.positions_rad.begin(),
                     waypoint.positions_rad.end(),
                     [](double value) { return std::isfinite(value); }) ||
        !std::all_of(waypoint.velocities_rad_s.begin(),
                     waypoint.velocities_rad_s.end(),
                     [](double value) { return std::isfinite(value); }) ||
        !std::all_of(waypoint.accelerations_rad_s2.begin(),
                     waypoint.accelerations_rad_s2.end(),
                     [](double value) { return std::isfinite(value); })) {
      return false;
    }
    previous = waypoint.time_from_start_s;
  }
  return trajectory.waypoints.front().time_from_start_s == 0.0;
}

} // namespace

RoboPlanPlannerBackend::RoboPlanPlannerBackend(
    core::ProjectionLeaseBindingDTO projection_binding,
    RoboPlanCandidateBindingDTO candidate_binding,
    std::unique_ptr<IRoboPlanCandidateClient> candidate_client,
    RoboPlanPlannerBackendConfig config)
    : projection_binding_(std::move(projection_binding)),
      candidate_binding_(std::move(candidate_binding)),
      candidate_client_(std::move(candidate_client)), config_(config) {
  if (!projection_binding_.valid() ||
      !binding_shape_valid(candidate_binding_) || !candidate_client_ ||
      candidate_client_->binding() != candidate_binding_ ||
      !std::isfinite(config_.default_single_shot_ik_timeout_s) ||
      config_.default_single_shot_ik_timeout_s <= 0.0) {
    throw std::invalid_argument(
        "RoboPlan addressed planner construction is inconsistent");
  }
}

core::Result<void> RoboPlanPlannerBackend::RebindProjection(
    const core::ProjectionLeaseBindingDTO& expected_predecessor,
    core::ProjectionLeaseBindingDTO candidate) {
  if (!expected_predecessor.valid() || !candidate.valid()) {
    return core::Result<void>::Err(
        error(ErrorCode::kInvalidRequest,
              core::ErrorReason::native_planner_product_rebind_invalid));
  }
  std::unique_lock lock(projection_mutex_);
  if (projection_binding_ != expected_predecessor) {
    return core::Result<void>::Err(
        error(ErrorCode::kInvalidStateTransition,
              core::ErrorReason::native_planner_product_rebind_stale_predecessor));
  }
  // The candidate client selects the exact retained Scene lease per request.
  // Re-anchor the unchanged worker without replacing its engine or model.
  projection_binding_ = std::move(candidate);
  return core::Result<void>::Ok();
}

core::Result<void> IRoboPlanCandidateClient::replace_retained_model(
    const RoboPlanWorkerModelDTO &, std::shared_ptr<const void> &) {
  return core::Result<void>::Err(
      error(ErrorCode::kInvalidStateTransition,
            core::ErrorReason::native_planner_model_replacement_unavailable));
}

core::Result<void>
RoboPlanPlannerBackend::ReplaceRetainedModel(const RoboPlanWorkerModelDTO &model) {
  // Declared before the lock: the retired map offer is released after it.
  std::shared_ptr<const void> retired;
  std::unique_lock lock(projection_mutex_);
  return candidate_client_->replace_retained_model(model, retired);
}

bool RoboPlanPlannerBackendTestAccess::projection_lock_free(
    const RoboPlanPlannerBackend &backend) {
  bool free = false;
  std::thread probe([&] {
    if (backend.projection_mutex_.try_lock()) {
      free = true;
      backend.projection_mutex_.unlock();
    }
  });
  probe.join();
  return free;
}

core::Result<void> RoboPlanPlannerBackend::ReplaceRetainedSettings(
    const RoboPlanCandidateComputerConfig &settings) {
  std::unique_lock lock(projection_mutex_);
  return candidate_client_->replace_retained_settings(settings);
}

OccupancyMapRestore RoboPlanPlannerBackend::admit_occupancy_map(
    const std::uint64_t prepared, std::unique_lock<std::shared_mutex> &projection_lock) {
  // OD-649 admission, the ordering point with a Load's map binding: a
  // binding installed after it counts as after this request. One installed
  // since the preparation is prepared for now, with the projection lock
  // left (preparation encodes and offers, never under it), once: the
  // request then plans with that binding's map, or a later one.
  if (candidate_client_->installed_occupancy_map_generation() > prepared) {
    projection_lock.unlock();
    static_cast<void>(candidate_client_->before_request());
    projection_lock.lock();
  }
  // A model replacement (under this lock) since the preparation retired the
  // worker's offer: restored here, in memory only, before the computation.
  return candidate_client_->restore_occupancy_map_offer();
}

core::PlanResultDTO
RoboPlanPlannerBackend::plan(const core::PlanRequestDTO &request,
                             std::stop_token stop) {
  const auto setup_started = std::chrono::steady_clock::now();
  // With no lock held (the client is never replaced): e.g. the cell's newest
  // occupancy map, encoded and offered (OD-649). Part of the setup time.
  const auto prepared = candidate_client_->before_request();
  AfterProjectionLock after_lock;
  // Select and consume one operation's worker allowances atomically. Another
  // plan or IK request must not replace them between selection and computation.
  std::unique_lock projection_lock(projection_mutex_);
  after_lock.restore = admit_occupancy_map(prepared, projection_lock);
  if (auto invalid = validate_plan_binding(request, projection_binding_,
                                           candidate_binding_);
      invalid.has_value()) {
    return plan_error(std::move(*invalid));
  }
  if (candidate_client_->requires_retained_projection()) {
    if (auto invalid = validate_retained_projection(
            request.projection_binding, request.retained_collision_world,
            request.retained_collision_policy);
        invalid.has_value()) {
      return plan_error(std::move(*invalid));
    }
    auto selected = candidate_client_->select_retained_projection(
        RoboPlanCandidateProjectionDTO{request.projection_binding,
                                       request.retained_collision_world,
                                       request.retained_collision_policy,
                                       true,
                                       request.retained_clearance_margins});
    if (!selected.ok()) {
      return plan_error(selected.error());
    }
  }

  RoboPlanCandidateRequestDTO candidate{request.controllable_component_id,
                                        request.command_target_id,
                                        candidate_binding_.model_instance_id,
                                        candidate_binding_.model_revision,
                                        request.resources,
                                        request.base_frame,
                                        request.tcp_frame,
                                        request.start_state,
                                        request.motion,
                                        request.tolerances,
                                        request.speed_profile,
                                        request.planner,
                                        request.per_resource_dynamics_limits,
                                        request.planning_timeout_s,
                                        request.planning_attempt_index,
                                        request.action_span,
                                        request.moving_replacement};
  candidate.collision_mode = request.collision_mode;
  candidate.blend = request.blend;
  candidate.diagnostic_qualified_target = request.diagnostic_qualified_target;
  if (candidate.blend ||
      candidate.collision_mode == core::PlannerCollisionMode::kDiagnosticDisabled) {
    candidate.planning_timeout_s -= std::chrono::duration<double>(
        std::chrono::steady_clock::now() - setup_started).count();
    if (!std::isfinite(candidate.planning_timeout_s) || candidate.planning_timeout_s <= 0.0)
      return plan_error(error(ErrorCode::kPlanningTimeout, core::ErrorReason::planning_timeout));
  }
  if (candidate.moving_replacement) {
    const auto setup_elapsed = std::chrono::duration<double>(
                                   std::chrono::steady_clock::now() - setup_started)
                                   .count();
    auto &remaining =
        candidate.moving_replacement->remaining_preparation_budget_s;
    remaining -= setup_elapsed;
    auto &planning = candidate.moving_replacement->remaining_planning_budget_s;
    if (planning) *planning -= setup_elapsed;
    if ((std::isfinite(remaining) && remaining <= 0.0) ||
        (planning && std::isfinite(*planning) && *planning <= 0.0)) {
      return plan_error(error(ErrorCode::kPlanningTimeout, core::ErrorReason::planning_timeout));
    }
  }
  try {
    std::optional<core::ControlledStateDTO> qualified_target;
    std::optional<core::BlendSplitDTO> blend_split;
    std::optional<std::uint64_t> occupancy_map_revision;
    auto result = candidate_client_->compute_with_target(
        candidate, std::move(stop), &qualified_target, &blend_split,
        &occupancy_map_revision);
    if (!result.ok()) {
      auto failure = plan_error(result.error());
      failure.target_qualified = qualified_target.has_value();
      failure.qualified_target = std::move(qualified_target);
      failure.occupancy_map_revision = occupancy_map_revision;
      return failure;
    }
    const bool cut_valid = !blend_split || (candidate.blend &&
        std::isfinite(blend_split->cut_s) &&
        blend_split->cut_s > candidate.blend->minimum_cut_s &&
        !candidate.blend->active.waypoints.empty() &&
        blend_split->cut_s < candidate.blend->active.waypoints.back().time_from_start_s &&
        std::isfinite(blend_split->switch_s) && blend_split->switch_s > blend_split->cut_s &&
        !result.value().waypoints.empty() &&
        blend_split->switch_s < result.value().waypoints.back().time_from_start_s &&
        std::isfinite(blend_split->rejoin_s) && blend_split->rejoin_s > blend_split->switch_s &&
        blend_split->rejoin_s <= result.value().waypoints.back().time_from_start_s);
    if (!trajectory_shape_valid(result.value(), candidate_binding_) ||
        candidate.blend.has_value() != blend_split.has_value() || !cut_valid) {
      return plan_error(
          error(ErrorCode::kInvariantViolation, core::ErrorReason::native_planner_result_invalid));
    }
    return {std::move(result.value()), std::nullopt,
            request.projection_binding.projection_revision, false, {}, blend_split,
            occupancy_map_revision};
  } catch (const std::exception &exception) {
    return plan_error(transport_error(ErrorCode::kPlanningFailed,
                                      core::ErrorReason::native_planner_transport_failure,
                                      exception));
  } catch (...) {
    return plan_error(error(ErrorCode::kPlanningFailed,
                            core::ErrorReason::native_planner_transport_failure));
  }
}

core::IkResultDTO
RoboPlanPlannerBackend::solve_ik(const core::IkRequestDTO &request,
                                 std::stop_token stop) {
  const auto setup_started = std::chrono::steady_clock::now();
  // As for plan; a diagnostic IK (collision disabled) checks no map.
  const bool enforced = request.collision_mode != core::PlannerCollisionMode::kDiagnosticDisabled;
  const auto prepared = enforced ? candidate_client_->before_request() : 0U;
  AfterProjectionLock after_lock;
  std::unique_lock projection_lock(projection_mutex_);
  if (enforced) after_lock.restore = admit_occupancy_map(prepared, projection_lock);
  if (auto invalid =
          validate_ik_binding(request, projection_binding_, candidate_binding_);
      invalid.has_value()) {
    return ik_error(std::move(*invalid));
  }
  if (candidate_client_->requires_retained_projection()) {
    if (auto invalid = validate_retained_projection(
            request.projection_binding, request.retained_collision_world,
            request.retained_collision_policy);
        invalid.has_value()) {
      return ik_error(std::move(*invalid));
    }
    auto selected = candidate_client_->select_retained_projection(
        RoboPlanCandidateProjectionDTO{request.projection_binding,
                                       request.retained_collision_world,
                                       request.retained_collision_policy});
    if (!selected.ok()) {
      return ik_error(selected.error());
    }
  }
  if (request.collision_mode == core::PlannerCollisionMode::kDiagnosticDisabled &&
      !request.diagnostic_tolerances)
    return ik_error(error(ErrorCode::kInvalidRequest, core::ErrorReason::native_ik_request_invalid));
  if (request.collision_mode == core::PlannerCollisionMode::kDiagnosticDisabled &&
      (!std::isfinite(request.timeout_s) || request.timeout_s <= 0.0))
    return ik_error(error(ErrorCode::kPlanningTimeout, core::ErrorReason::planning_timeout));
  double timeout = request.timeout_s > 0.0
                       ? request.timeout_s : config_.default_single_shot_ik_timeout_s;
  if (request.collision_mode == core::PlannerCollisionMode::kDiagnosticDisabled) {
    timeout -= std::chrono::duration<double>(std::chrono::steady_clock::now() - setup_started).count();
    if (!std::isfinite(timeout) || timeout <= 0.0)
      return ik_error(error(ErrorCode::kPlanningTimeout, core::ErrorReason::planning_timeout));
  }
  std::optional<std::uint64_t> occupancy_map_revision;
  try {
    auto result = request.collision_mode == core::PlannerCollisionMode::kDiagnosticDisabled
        ? candidate_client_->solve_ik_diagnostic(request.goal_pose, request.base_frame,
              request.tcp_frame, request.seed_state, timeout, request.diagnostic_tolerances,
              std::move(stop))
        : candidate_client_->solve_ik(request.goal_pose, request.base_frame,
              request.tcp_frame, request.seed_state, timeout, std::move(stop),
              &occupancy_map_revision);
    if (!result.ok()) {
      auto failed = ik_error(result.error());
      failed.occupancy_map_revision = occupancy_map_revision;
      return failed;
    }
    if (result.value().size() != candidate_binding_.resources.size() ||
        !std::all_of(result.value().begin(), result.value().end(),
                     [](double value) { return std::isfinite(value); })) {
      return ik_error(
          error(ErrorCode::kInvariantViolation, core::ErrorReason::native_ik_result_invalid));
    }
    return {true, candidate_binding_.resources,
            candidate_binding_.compiled_joint_names, std::move(result.value()),
            std::nullopt, occupancy_map_revision};
  } catch (const std::exception &exception) {
    return ik_error(transport_error(ErrorCode::kIkFailed,
                                    core::ErrorReason::native_ik_transport_failure,
                                    exception));
  } catch (...) {
    return ik_error(error(ErrorCode::kIkFailed,
                          core::ErrorReason::native_ik_transport_failure));
  }
}

} // namespace manyforge::roboplan_backend
