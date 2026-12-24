#include <algorithm>
#include <cmath>
#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/prepared_planning_codec.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_core/types/operation_member_id_json.hpp>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>

namespace manyforge::core {
namespace {
using content_identity::CanonicalValue;
constexpr std::size_t kMaxCoordinates = 4096U;
constexpr std::size_t kMaxWaypoints = 1'000'000U;

constexpr std::string_view kInvalidCode = "prepared_planning_value_invalid";
[[noreturn]] void fail(const ErrorReason reason) {
  throw TypedError(MakeError(kInvalidCode, reason));
}
template <class T>
Result<T> rejected(const std::exception& error) {
  return Result<T>::Err(CauseOf(error, kInvalidCode, {}));
}
/// The canonical text of a built value; a refusal of the value is the refusal.
Result<std::string> encoded(const Result<CanonicalValue>& value) {
  if (!value.ok()) return Result<std::string>::Err(value.error());
  try {
    return Result<std::string>::Ok(content_identity::canonical_json(value.value()));
  } catch (const std::exception& error) {
    return rejected<std::string>(error);
  }
}
CanonicalValue strings(const std::vector<std::string>& values) {
  CanonicalValue::Array rows;
  rows.reserve(values.size());
  for (const auto& value : values) rows.emplace_back(value);
  return CanonicalValue(std::move(rows));
}
template <class Id>
CanonicalValue ids(const std::vector<Id>& values) {
  CanonicalValue::Array rows;
  rows.reserve(values.size());
  for (const auto& value : values) rows.emplace_back(value.value());
  return CanonicalValue(std::move(rows));
}
CanonicalValue numbers(const std::vector<double>& values) {
  CanonicalValue::Array rows;
  rows.reserve(values.size());
  for (double value : values) rows.emplace_back(value);
  return CanonicalValue(std::move(rows));
}

[[nodiscard]] CanonicalValue cartesian_fidelity_value(const CartesianFidelityMetricsDTO& value) {
  if (!valid_cartesian_fidelity_metrics(value)) fail(ErrorReason::trajectory_cartesian_fidelity_invalid);
  return CanonicalValue(CanonicalValue::Object{
      {"certified_max_rotation_error_rad", CanonicalValue(value.certified_max_rotation_error_rad)},
      {"certified_max_translation_error_m",
       CanonicalValue(value.certified_max_translation_error_m)},
      {"measured_max_rotation_error_rad", CanonicalValue(value.measured_max_rotation_error_rad)},
      {"measured_max_translation_error_m", CanonicalValue(value.measured_max_translation_error_m)},
      {"requested_rotation_tolerance_rad", CanonicalValue(value.requested_rotation_tolerance_rad)},
      {"requested_translation_tolerance_m",
       CanonicalValue(value.requested_translation_tolerance_m)},
      {"unsampled_rotation_bound_rad", CanonicalValue(value.unsampled_rotation_bound_rad)},
      {"unsampled_translation_bound_m", CanonicalValue(value.unsampled_translation_bound_m)},
  });
}

void validate_trajectory(const TrajectoryDTO& value,
                         const MovingReplacementInputDTO* replacement = nullptr,
                         bool retained_source_prefix = false);

void validate_replacement_input(const MovingReplacementInputDTO& input) {
  const auto& prefix = input.source_prefix_trajectory;
  validate_trajectory(prefix, nullptr, true);
  const auto safe_counter = [](auto value) {
    return value.nonzero() && value.value() <= 9'007'199'254'740'991ULL;
  };
  const auto positive = [](double value) { return std::isfinite(value) && value > 0.0; };
  const double seam = input.divergence_cursor_s - input.source_cursor_s;
  if (!input.source_goal.nonzero() ||
      input.source_goal.operation_id.value() > 9'007'199'254'740'991ULL ||
      !safe_counter(input.source_binding_epoch) || !std::isfinite(input.source_cursor_s) ||
      input.source_cursor_s < 0.0 || !std::isfinite(input.divergence_cursor_s) || !positive(seam) ||
      prefix.waypoints.front().time_from_start_s != 0.0 ||
      prefix.waypoints.back().time_from_start_s != seam ||
      !prefix.cartesian_waypoint_times_s.empty() || prefix.cartesian_fidelity_metrics ||
      !positive(input.remaining_preparation_budget_s) ||
      (input.remaining_planning_budget_s &&
       (!positive(*input.remaining_planning_budget_s) ||
        *input.remaining_planning_budget_s > input.remaining_preparation_budget_s)) ||
      !positive(input.source_speed_profile.velocity_scale) ||
      !positive(input.source_speed_profile.acceleration_scale) ||
      !input.source_speed_profile.max_tcp_linear_speed_mps ||
      !positive(*input.source_speed_profile.max_tcp_linear_speed_mps) ||
      compiled_frame_name(input.source_base_frame).empty() ||
      compiled_frame_name(input.source_tcp_frame).empty() ||
      !validate_controlled_state(input.suffix_start_state).ok() ||
      input.suffix_start_state.resources != prefix.resources ||
      input.suffix_start_state.joint_names != prefix.joint_names) {
    fail(ErrorReason::moving_replacement_input_invalid);
  }
  for (const auto& point : prefix.waypoints) {
    if (point.velocities_rad_s.size() != prefix.resources.size() ||
        point.accelerations_rad_s2.size() != prefix.resources.size())
      fail(ErrorReason::moving_replacement_prefix_pva_required);
  }
  std::set<ResourceId> limited;
  for (const auto& row : input.source_per_resource_dynamics_limits) {
    const auto found = std::find(prefix.resources.begin(), prefix.resources.end(), row.resource_id);
    if (found == prefix.resources.end() || !limited.insert(row.resource_id).second ||
        row.compiled_joint_name != prefix.joint_names[found - prefix.resources.begin()] ||
        (row.limit.max_velocity_rad_s && !positive(*row.limit.max_velocity_rad_s)) ||
        (row.limit.max_acceleration_rad_s2 && !positive(*row.limit.max_acceleration_rad_s2)) ||
        (row.limit.max_jerk_rad_s3 && !positive(*row.limit.max_jerk_rad_s3)))
      fail(ErrorReason::moving_replacement_source_limits_invalid);
  }
}

void validate_replacement_prefix(const TrajectoryDTO& value,
                                 const MovingReplacementInputDTO& replacement) {
  validate_replacement_input(replacement);
  const auto& prefix = replacement.source_prefix_trajectory;
  if (value.resources != prefix.resources || value.joint_names != prefix.joint_names ||
      value.waypoints.size() <= prefix.waypoints.size())
    fail(ErrorReason::moving_replacement_source_prefix_mismatch);
  for (std::size_t index = 0; index < prefix.waypoints.size(); ++index) {
    const auto& source = prefix.waypoints[index];
    const auto& actual = value.waypoints[index];
    if (actual.time_from_start_s != source.time_from_start_s ||
        actual.positions_rad != source.positions_rad ||
        actual.velocities_rad_s != source.velocities_rad_s ||
        actual.accelerations_rad_s2 != source.accelerations_rad_s2)
      fail(ErrorReason::moving_replacement_source_prefix_mismatch);
  }
}

void validate_trajectory(const TrajectoryDTO& value, const MovingReplacementInputDTO* replacement,
                         bool retained_source_prefix) {
  const auto width = value.resources.size();
  if (width == 0U || width > kMaxCoordinates || value.joint_names.size() != width ||
      value.waypoints.size() < 2U || value.waypoints.size() > kMaxWaypoints ||
      std::any_of(value.resources.begin(), value.resources.end(),
                  [](const auto& id) { return id.empty(); }) ||
      std::any_of(value.joint_names.begin(), value.joint_names.end(),
                  [](const auto& name) { return name.empty(); }) ||
      std::set<ResourceId>(value.resources.begin(), value.resources.end()).size() != width) {
    fail(ErrorReason::trajectory_envelope_invalid);
  }
  double prior = -1.0;
  for (const auto& waypoint : value.waypoints) {
    if (!std::isfinite(waypoint.time_from_start_s) || waypoint.time_from_start_s < 0.0 ||
        waypoint.time_from_start_s <= prior || waypoint.positions_rad.size() != width ||
        (!waypoint.velocities_rad_s.empty() && waypoint.velocities_rad_s.size() != width) ||
        (!waypoint.accelerations_rad_s2.empty() && waypoint.accelerations_rad_s2.size() != width)) {
      fail(ErrorReason::trajectory_waypoint_invalid);
    }
    const auto finite = [](double item) { return std::isfinite(item); };
    if (!std::all_of(waypoint.positions_rad.begin(), waypoint.positions_rad.end(), finite) ||
        !std::all_of(waypoint.velocities_rad_s.begin(), waypoint.velocities_rad_s.end(), finite) ||
        !std::all_of(waypoint.accelerations_rad_s2.begin(), waypoint.accelerations_rad_s2.end(),
                     finite)) {
      fail(ErrorReason::trajectory_number_invalid);
    }
    prior = waypoint.time_from_start_s;
  }
  const auto& milestones = value.cartesian_waypoint_times_s;
  if (!milestones.empty() &&
      (milestones.size() < 2U || milestones.size() > 4096U || milestones.front() != 0.0 ||
       milestones.back() != value.waypoints.back().time_from_start_s ||
       value.waypoints.front().time_from_start_s != 0.0 ||
       !std::is_sorted(milestones.begin(), milestones.end()) ||
       !std::all_of(milestones.begin(), milestones.end(),
                    [](double time) { return std::isfinite(time) && time >= 0.0; })))
    fail(ErrorReason::trajectory_cartesian_milestones_invalid);
  if (value.cartesian_fidelity_metrics &&
      (milestones.empty() || !valid_cartesian_fidelity_metrics(*value.cartesian_fidelity_metrics)))
    fail(ErrorReason::trajectory_cartesian_fidelity_invalid);
  if (value.runtime_scale_bounds) {
    const auto& bounds = *value.runtime_scale_bounds;
    if (!std::isfinite(bounds.max_rate_per_s) || bounds.max_rate_per_s <= 0.0 ||
        !std::isfinite(bounds.max_rate_change_per_s2) || bounds.max_rate_change_per_s2 <= 0.0 ||
        !std::isfinite(bounds.max_stop_path_rate) || bounds.max_stop_path_rate < 1.0 ||
        (bounds.nominal_time_multiplier && (!std::isfinite(*bounds.nominal_time_multiplier) ||
                                            *bounds.nominal_time_multiplier < 1.0)) ||
        value.waypoints.front().time_from_start_s != 0.0) {
      fail(ErrorReason::trajectory_runtime_scale_bounds_invalid);
    }
    for (const auto& waypoint : value.waypoints) {
      if (waypoint.velocities_rad_s.size() != width ||
          waypoint.accelerations_rad_s2.size() != width) {
        fail(ErrorReason::trajectory_runtime_scale_derivatives_incomplete);
      }
    }
    const auto rest = [](const auto& waypoint) {
      const auto zero = [](double x) { return x == 0.0; };
      return std::all_of(waypoint.velocities_rad_s.begin(), waypoint.velocities_rad_s.end(),
                         zero) &&
             std::all_of(waypoint.accelerations_rad_s2.begin(), waypoint.accelerations_rad_s2.end(),
                         zero);
    };
    if (!retained_source_prefix &&
        ((!replacement && !rest(value.waypoints.front())) || !rest(value.waypoints.back()))) {
      fail(ErrorReason::trajectory_runtime_scale_rest_boundary_required);
    }
  }
  if (replacement) {
    if (!value.runtime_scale_bounds) fail(ErrorReason::moving_replacement_runtime_bounds_required);
    validate_replacement_prefix(value, *replacement);
  }
}
CanonicalValue trajectory_value(const TrajectoryDTO& value,
                                const MovingReplacementInputDTO* replacement = nullptr,
                                bool retained_source_prefix = false) {
  validate_trajectory(value, replacement, retained_source_prefix);
  CanonicalValue::Array waypoints;
  waypoints.reserve(value.waypoints.size());
  for (const auto& waypoint : value.waypoints) {
    CanonicalValue::Object row{{"time_from_start_s", CanonicalValue(waypoint.time_from_start_s)},
                               {"positions_rad", numbers(waypoint.positions_rad)}};
    if (!waypoint.velocities_rad_s.empty())
      row.emplace_back("velocities_rad_s", numbers(waypoint.velocities_rad_s));
    if (!waypoint.accelerations_rad_s2.empty())
      row.emplace_back("accelerations_rad_s2", numbers(waypoint.accelerations_rad_s2));
    waypoints.emplace_back(std::move(row));
  }
  CanonicalValue::Object result{{"resources", ids(value.resources)},
                                {"joint_names", strings(value.joint_names)},
                                {"waypoints", CanonicalValue(std::move(waypoints))}};
  if (!value.cartesian_waypoint_times_s.empty())
    result.emplace_back("cartesian_waypoint_times_s", numbers(value.cartesian_waypoint_times_s));
  if (value.cartesian_fidelity_metrics)
    result.emplace_back("cartesian_fidelity_metrics",
                        cartesian_fidelity_value(*value.cartesian_fidelity_metrics));
  if (value.runtime_scale_bounds) {
    CanonicalValue::Object bounds{
        {"max_rate_per_s", CanonicalValue(value.runtime_scale_bounds->max_rate_per_s)},
        {"max_rate_change_per_s2",
         CanonicalValue(value.runtime_scale_bounds->max_rate_change_per_s2)}};
    if (value.runtime_scale_bounds->max_stop_path_rate != 1.0)
      bounds.emplace_back("max_stop_path_rate",
                          CanonicalValue(value.runtime_scale_bounds->max_stop_path_rate));
    if (value.runtime_scale_bounds->nominal_time_multiplier)
      bounds.emplace_back("nominal_time_multiplier",
                          CanonicalValue(*value.runtime_scale_bounds->nominal_time_multiplier));
    result.emplace_back("runtime_scale_bounds", CanonicalValue(std::move(bounds)));
  }
  return CanonicalValue(std::move(result));
}
}  // namespace

Result<CanonicalValue> PreparedTrajectoryValue(const TrajectoryDTO& value,
                                               const MovingReplacementInputDTO* replacement) {
  try {
    return Result<CanonicalValue>::Ok(trajectory_value(value, replacement));
  } catch (const std::exception& error) {
    return rejected<CanonicalValue>(error);
  }
}

Result<std::string> EncodePreparedTrajectory(const TrajectoryDTO& value,
                                             const MovingReplacementInputDTO* replacement) {
  return encoded(PreparedTrajectoryValue(value, replacement));
}

namespace {
CanonicalValue projection_value(const ProjectionRevisionDTO& value) {
  if (!value.valid()) fail(ErrorReason::projection_revision_invalid);
  return CanonicalValue(CanonicalValue::Object{
      {"retained_bundle_id", CanonicalValue(value.retained_bundle_id.value())},
      {"graph_revision", CanonicalValue(value.graph_revision.value())},
      {"scene_revision",
       CanonicalValue(CanonicalValue::Object{
           {"scene_id", CanonicalValue(value.scene_revision.scene_id.value())},
           {"revision_id", CanonicalValue(static_cast<double>(value.scene_revision.revision_id))},
           {"content_hash", CanonicalValue(value.scene_revision.content_hash.value())}})}});
}
CanonicalValue plan_result_value(const PlanResultDTO& value,
                                 const MovingReplacementInputDTO* replacement) {
  if (value.trajectory.has_value() == value.error.has_value()) fail(ErrorReason::plan_result_xor_invalid);
  CanonicalValue::Object fields;
  fields.reserve(value.trajectory.has_value() ? 2U : 1U);
  if (value.trajectory.has_value()) {
    fields.emplace_back("trajectory", trajectory_value(*value.trajectory, replacement));
    fields.emplace_back("projection_revision", projection_value(value.projection_revision));
  } else {
    if (value.projection_revision.valid()) fail(ErrorReason::failed_plan_projection_forbidden);
    fields.emplace_back("error", ErrorCanonicalValue(*value.error));
  }
  return CanonicalValue(std::move(fields));
}
}  // namespace

Result<CanonicalValue> PreparedPlanResultValue(const PlanResultDTO& value,
                                               const MovingReplacementInputDTO* replacement) {
  try {
    return Result<CanonicalValue>::Ok(plan_result_value(value, replacement));
  } catch (const std::exception& error) {
    return rejected<CanonicalValue>(error);
  }
}

Result<std::string> EncodePreparedPlanResult(const PlanResultDTO& value,
                                             const MovingReplacementInputDTO* replacement) {
  return encoded(PreparedPlanResultValue(value, replacement));
}

namespace {
CanonicalValue pose_value(const Pose3DTO& p) {
  return CanonicalValue(CanonicalValue::Object{
      {"position_m",
       CanonicalValue(CanonicalValue::Object{{"x_m", CanonicalValue(p.position_m.x_m)},
                                             {"y_m", CanonicalValue(p.position_m.y_m)},
                                             {"z_m", CanonicalValue(p.position_m.z_m)}})},
      {"orientation",
       CanonicalValue(CanonicalValue::Object{{"x", CanonicalValue(p.orientation.x)},
                                             {"y", CanonicalValue(p.orientation.y)},
                                             {"z", CanonicalValue(p.orientation.z)},
                                             {"w", CanonicalValue(p.orientation.w)}})}});
}
CanonicalValue frame_value(const ResolvedFrameDTO& frame) {
  return std::visit(
      [](const auto& f) {
        using F = std::decay_t<decltype(f)>;
        if constexpr (std::is_same_v<F, ResolvedCellFrameDTO>)
          return CanonicalValue(CanonicalValue::Object{
              {"cell_frame",
               CanonicalValue(CanonicalValue::Object{
                   {"cell_id", CanonicalValue(f.cell_id.value())},
                   {"compiled_frame_name", CanonicalValue(f.compiled_frame_name)}})}});
        else if constexpr (std::is_same_v<F, ResolvedComponentModelFrameDTO>)
          return CanonicalValue(CanonicalValue::Object{
              {"component_model_frame",
               CanonicalValue(CanonicalValue::Object{
                   {"controllable_component_id",
                    CanonicalValue(f.controllable_component_id.value())},
                   {"model_instance_id", CanonicalValue(f.model_instance_id.value())},
                   {"frame_role_id", CanonicalValue(f.frame_role_id.value())},
                   {"compiled_frame_name", CanonicalValue(f.compiled_frame_name)},
                   {"model_revision", CanonicalValue(f.model_revision.value())}})}});
        else
          return CanonicalValue(CanonicalValue::Object{
              {"passive_model_frame",
               CanonicalValue(CanonicalValue::Object{
                   {"model_instance_id", CanonicalValue(f.model_instance_id.value())},
                   {"frame_role_id", CanonicalValue(f.frame_role_id.value())},
                   {"compiled_frame_name", CanonicalValue(f.compiled_frame_name)},
                   {"model_revision", CanonicalValue(f.model_revision.value())}})}});
      },
      frame);
}
CanonicalValue coordinate_position(const CoordinatePositionDTO& v) {
  return std::visit(
      [](const auto& x) {
        using X = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<X, AngularPositionDTO>)
          return CanonicalValue(CanonicalValue::Object{{"value_rad", CanonicalValue(x.value_rad)}});
        else
          return CanonicalValue(CanonicalValue::Object{{"value_m", CanonicalValue(x.value_m)}});
      },
      v);
}
CanonicalValue coordinate_velocity(const CoordinateVelocityDTO& v) {
  return std::visit(
      [](const auto& x) {
        using X = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<X, AngularVelocityDTO>)
          return CanonicalValue(
              CanonicalValue::Object{{"value_rad_s", CanonicalValue(x.value_rad_s)}});
        else
          return CanonicalValue(CanonicalValue::Object{{"value_m_s", CanonicalValue(x.value_m_s)}});
      },
      v);
}
CanonicalValue state_value(const ControlledStateDTO& s) {
  CanonicalValue::Array pos;
  for (const auto& x : s.positions) pos.push_back(coordinate_position(x));
  CanonicalValue::Object f{
      {"controllable_component_id", CanonicalValue(s.controllable_component_id.value())},
      {"command_target_id", CanonicalValue(s.command_target_id.value())},
      {"control_domain_id", CanonicalValue(s.control_domain_id.value())},
      {"control_domain_revision", CanonicalValue(s.control_domain_revision.value())},
      {"control_binding_id", CanonicalValue(s.control_binding_id.value())},
      {"control_binding_revision", CanonicalValue(s.control_binding_revision.value())},
      {"controller_topology_id", CanonicalValue(s.controller_topology_id.value())},
      {"topology_revision", CanonicalValue(s.topology_revision.value())},
      {"control_route_id", CanonicalValue(s.control_route_id.value())},
      {"active_control_configuration_id",
       CanonicalValue(s.active_control_configuration_id.value())},
      {"active_control_configuration_generation",
       CanonicalValue(static_cast<double>(s.active_control_configuration_generation.value()))},
      {"resources", ids(s.resources)},
      {"joint_names", strings(s.joint_names)},
      {"positions", CanonicalValue(std::move(pos))}};
  if (s.velocities) {
    CanonicalValue::Array a;
    for (const auto& x : *s.velocities) a.push_back(coordinate_velocity(x));
    f.emplace_back("velocities", CanonicalValue(std::move(a)));
  }
  return CanonicalValue(std::move(f));
}
CanonicalValue planner_override_value(const PlannerOverrideDTO& x) {
  CanonicalValue::Object f;
  if (x.search) f.emplace_back("search", CanonicalValue(std::string(to_string(*x.search))));
  if (x.optimize) f.emplace_back("optimize", CanonicalValue(std::string(to_string(*x.optimize))));
  if (x.n) f.emplace_back("n", CanonicalValue(static_cast<double>(*x.n)));
  if (x.collision_check_step_rad)
    f.emplace_back("collision_check_step_rad", CanonicalValue(*x.collision_check_step_rad));
  if (x.max_nodes) f.emplace_back("max_nodes", CanonicalValue(static_cast<double>(*x.max_nodes)));
  return CanonicalValue(std::move(f));
}
CanonicalValue motion_value(const ResolvedMotionSpecDTO& m) {
  return std::visit(
      [](const auto& x) -> CanonicalValue {
        using X = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<X, ResolvedJointGoalDTO>)
          return CanonicalValue(CanonicalValue::Object{
              {"joint_goal", CanonicalValue(CanonicalValue::Object{
                                 {"resources", ids(x.resources)},
                                 {"joint_names", strings(x.joint_names)},
                                 {"positions_rad", numbers(x.positions_rad)}})}});
        else if constexpr (std::is_same_v<X, PoseGoalDTO>) {
          if (!x.linear)
            return CanonicalValue(CanonicalValue::Object{{"pose_goal", pose_value(x.goal)}});
          const auto& l = *x.linear;
          CanonicalValue::Object linear{
              {"goal", pose_value(x.goal)},
              {"max_translation_step_m", CanonicalValue(l.max_translation_step_m)},
              {"max_rotation_step_rad", CanonicalValue(l.max_rotation_step_rad)},
              {"max_angular_speed_rad_s", CanonicalValue(l.max_angular_speed_rad_s)},
              {"max_linear_acceleration_mps2", CanonicalValue(l.max_linear_acceleration_mps2)},
              {"max_angular_acceleration_rad_s2",
               CanonicalValue(l.max_angular_acceleration_rad_s2)}};
          if (l.speed_mode)
            linear.emplace_back("speed_mode",
                                CanonicalValue(std::string(cartesian_speed_mode_name(*l.speed_mode))));
          return CanonicalValue(CanonicalValue::Object{
              {"linear_pose_goal", CanonicalValue(std::move(linear))}});
        }
        else if constexpr (std::is_same_v<X, CartesianPathDTO>) {
          CanonicalValue::Array w;
          for (const auto& p : x.waypoints) w.push_back(pose_value(p));
          CanonicalValue::Object path{
              {"waypoints", CanonicalValue(std::move(w))},
              {"max_translation_step_m", CanonicalValue(x.max_translation_step_m)},
              {"max_rotation_step_rad", CanonicalValue(x.max_rotation_step_rad)},
              {"max_angular_speed_rad_s", CanonicalValue(x.max_angular_speed_rad_s)},
              {"max_linear_acceleration_mps2", CanonicalValue(x.max_linear_acceleration_mps2)},
              {"max_angular_acceleration_rad_s2",
               CanonicalValue(x.max_angular_acceleration_rad_s2)},
              {"blend_radii_m", numbers(x.blend_radii_m)},
              {"fallback_policy",
               CanonicalValue(x.fallback_policy == CartesianFallbackPolicyDTO::kFailClosed
                                  ? "fail_closed"
                                  : "allow_joint_space_fallback")}};
          if (x.speed_mode)
            path.emplace_back("speed_mode",
                         CanonicalValue(std::string(cartesian_speed_mode_name(*x.speed_mode))));
          return CanonicalValue(CanonicalValue::Object{
              {"cartesian_path", CanonicalValue(std::move(path))}});
        } else
          fail(ErrorReason::unresolved_named_target_forbidden);
      },
      m);
}
CanonicalValue planner_value(const PlannerCapabilityBindingDTO& p) {
  return CanonicalValue(CanonicalValue::Object{
      {"capability_id", CanonicalValue(p.capability_id.value())},
      {"capability_definition_revision", CanonicalValue(p.capability_definition_revision.value())},
      {"capability_provider_binding_id", CanonicalValue(p.capability_provider_binding_id.value())},
      {"capability_provider_binding_revision",
       CanonicalValue(p.capability_provider_binding_revision.value())},
      {"provider_instance_id", CanonicalValue(p.provider_instance_id.value())},
      {"provider_manifest_id", CanonicalValue(p.provider_manifest_id.value())},
      {"provider_manifest_revision", CanonicalValue(p.provider_manifest_revision.value())},
      {"provider_runtime_unit_id", CanonicalValue(p.provider_runtime_unit_id.value())},
      {"provider_runtime_epoch", CanonicalValue(p.provider_runtime_epoch.value())}});
}
CanonicalValue dynamics_value(const PerResourceDynamicsLimitsDTO& values) {
  CanonicalValue::Array dynamics;
  for (const auto& d : values) {
    CanonicalValue::Object limit;
    if (d.limit.max_velocity_rad_s)
      limit.emplace_back("max_velocity_rad_s", CanonicalValue(*d.limit.max_velocity_rad_s));
    if (d.limit.max_acceleration_rad_s2)
      limit.emplace_back("max_acceleration_rad_s2",
                         CanonicalValue(*d.limit.max_acceleration_rad_s2));
    if (d.limit.max_jerk_rad_s3)
      limit.emplace_back("max_jerk_rad_s3", CanonicalValue(*d.limit.max_jerk_rad_s3));
    dynamics.emplace_back(
        CanonicalValue::Object{{"resource_id", CanonicalValue(d.resource_id.value())},
                               {"compiled_joint_name", CanonicalValue(d.compiled_joint_name)},
                               {"limit", CanonicalValue(std::move(limit))}});
  }
  return CanonicalValue(std::move(dynamics));
}
CanonicalValue speed_value(const SpeedProfileDTO& value) {
  CanonicalValue::Object speed{{"velocity_scale", CanonicalValue(value.velocity_scale)},
                               {"acceleration_scale", CanonicalValue(value.acceleration_scale)}};
  if (value.max_tcp_linear_speed_mps)
    speed.emplace_back("max_tcp_linear_speed_mps", CanonicalValue(*value.max_tcp_linear_speed_mps));
  return CanonicalValue(std::move(speed));
}

void validate_replacement_request(const PlanRequestDTO& r) {
  if (!r.moving_replacement) return;
  const auto& m = *r.moving_replacement;
  validate_replacement_input(m);
  auto suffix_binding = m.suffix_start_state;
  suffix_binding.positions = r.start_state.positions;
  suffix_binding.velocities = r.start_state.velocities;
  const auto& prefix = m.source_prefix_trajectory;
  const auto positions = angular_position_projection(r.start_state);
  if (!validate_controlled_state(r.start_state).ok() || suffix_binding != r.start_state ||
      prefix.resources != r.resources ||
      prefix.joint_names != r.model_group_binding.compiled_joint_names || !positions.ok() ||
      positions.value() != prefix.waypoints.front().positions_rad || !r.start_state.velocities ||
      r.start_state.velocities->size() != prefix.resources.size())
    fail(ErrorReason::moving_replacement_start_authority_mismatch);
  for (std::size_t j = 0; j < prefix.resources.size(); ++j) {
    const auto* v = std::get_if<AngularVelocityDTO>(&(*r.start_state.velocities)[j]);
    if (!v || v->value_rad_s != prefix.waypoints.front().velocities_rad_s[j])
      fail(ErrorReason::moving_replacement_start_authority_mismatch);
  }
}
CanonicalValue replacement_value(const MovingReplacementInputDTO& m) {
  validate_replacement_input(m);
  CanonicalValue::Object fields{
      {"source_goal", ControllerGoalIdValue(m.source_goal)},
      {"source_binding_epoch", CanonicalValue(static_cast<double>(m.source_binding_epoch.value()))},
      {"source_cursor_s", CanonicalValue(m.source_cursor_s)},
      {"source_prefix_trajectory", trajectory_value(m.source_prefix_trajectory, nullptr, true)},
      {"divergence_cursor_s", CanonicalValue(m.divergence_cursor_s)},
      {"suffix_start_state", state_value(m.suffix_start_state)},
      {"source_base_frame", frame_value(m.source_base_frame)},
      {"source_tcp_frame", frame_value(m.source_tcp_frame)},
      {"source_speed_profile", speed_value(m.source_speed_profile)},
      {"source_per_resource_dynamics_limits",
       dynamics_value(m.source_per_resource_dynamics_limits)},
      {"remaining_preparation_budget_s", CanonicalValue(m.remaining_preparation_budget_s)}};
  if (m.remaining_planning_budget_s)
    fields.emplace_back("remaining_planning_budget_s",
                        CanonicalValue(*m.remaining_planning_budget_s));
  return CanonicalValue(std::move(fields));
}

CanonicalValue plan_request_value(const PlanRequestDTO& r) {
  if (r.collision_mode != PlannerCollisionMode::kEnforced || r.diagnostic_qualified_target)
    fail(ErrorReason::diagnostic_planning_not_preparable);
  validate_replacement_request(r);
  if (r.retained_collision_world || r.retained_collision_policy || r.retained_clearance_margins)
    fail(ErrorReason::private_collision_handles_must_be_null);
  if (!r.active_control_configuration_generation.nonzero() ||
      static_cast<double>(r.active_control_configuration_generation.value()) >
          9'007'199'254'740'991.0) {
    fail(ErrorReason::active_control_configuration_generation_invalid);
  }
  CanonicalValue::Array models;
  for (const auto& m : r.model_bindings)
    models.emplace_back(
        CanonicalValue::Object{{"model_instance_id", CanonicalValue(m.model_instance_id.value())},
                               {"model_revision", CanonicalValue(m.model_revision.value())}});
  CanonicalValue::Array units;
  for (const auto& u : r.runtime_unit_bindings)
    units.emplace_back(
        CanonicalValue::Object{{"runtime_unit_id", CanonicalValue(u.runtime_unit_id.value())},
                               {"runtime_epoch", CanonicalValue(u.runtime_epoch.value())}});
  CanonicalValue::Object f{
      {"operation_id", CanonicalValue(static_cast<double>(r.operation_id.value()))},
      {"participant_id", OperationParticipantIdValue(r.participant_id)},
      {"program_revision", CanonicalValue(r.program_revision.value())},
      {"program_binding_id", CanonicalValue(r.program_binding_id.value())},
      {"move_id", CanonicalValue(r.move_id.value())},
      {"controllable_component_id", CanonicalValue(r.controllable_component_id.value())},
      {"component_type_id", CanonicalValue(r.component_type_id.value())},
      {"component_type_revision", CanonicalValue(r.component_type_revision.value())},
      {"command_target_id", CanonicalValue(r.command_target_id.value())},
      {"capability_id", CanonicalValue(r.capability_id.value())},
      {"capability_definition_revision", CanonicalValue(r.capability_definition_revision.value())},
      {"planner_capability_binding", planner_value(r.planner_capability_binding)},
      {"model_bindings", CanonicalValue(std::move(models))},
      {"model_group_binding",
       CanonicalValue(CanonicalValue::Object{
           {"model_group_role_id",
            CanonicalValue(r.model_group_binding.model_group_role_id.value())},
           {"model_instance_id", CanonicalValue(r.model_group_binding.model_instance_id.value())},
           {"model_revision", CanonicalValue(r.model_group_binding.model_revision.value())},
           {"compiled_group_name", CanonicalValue(r.model_group_binding.compiled_group_name)},
           {"compiled_joint_names", strings(r.model_group_binding.compiled_joint_names)}})},
      {"control_domain_id", CanonicalValue(r.control_domain_id.value())},
      {"control_domain_revision", CanonicalValue(r.control_domain_revision.value())},
      {"control_binding_id", CanonicalValue(r.control_binding_id.value())},
      {"control_binding_revision", CanonicalValue(r.control_binding_revision.value())},
      {"control_interface_contract_id", CanonicalValue(r.control_interface_contract_id.value())},
      {"control_interface_revision", CanonicalValue(r.control_interface_revision.value())},
      {"controller_topology_id", CanonicalValue(r.controller_topology_id.value())},
      {"topology_revision", CanonicalValue(r.topology_revision.value())},
      {"control_route_id", CanonicalValue(r.control_route_id.value())},
      {"activation_set_id", CanonicalValue(r.activation_set_id.value())},
      {"active_control_configuration_id",
       CanonicalValue(r.active_control_configuration_id.value())},
      {"active_control_configuration_generation",
       CanonicalValue(static_cast<double>(r.active_control_configuration_generation.value()))},
      {"provider_instance_id", CanonicalValue(r.provider_instance_id.value())},
      {"provider_manifest_id", CanonicalValue(r.provider_manifest_id.value())},
      {"provider_manifest_revision", CanonicalValue(r.provider_manifest_revision.value())},
      {"provider_runtime_epoch", CanonicalValue(r.provider_runtime_epoch.value())},
      {"runtime_unit_bindings", CanonicalValue(std::move(units))},
      {"resources", ids(r.resources)},
      {"base_frame", frame_value(r.base_frame)},
      {"tcp_frame", frame_value(r.tcp_frame)},
      {"start_state", state_value(r.start_state)},
      {"motion", motion_value(r.motion)},
      {"tolerances",
       CanonicalValue(CanonicalValue::Object{
           {"joint_position_tol_rad", CanonicalValue(r.tolerances.joint_position_tol_rad)},
           {"translation_tol_m", CanonicalValue(r.tolerances.translation_tol_m)},
           {"rotation_tol_rad", CanonicalValue(r.tolerances.rotation_tol_rad)}})},
      {"speed_profile", speed_value(r.speed_profile)},
      {"planner", planner_override_value(r.planner)},
      {"per_resource_dynamics_limits", dynamics_value(r.per_resource_dynamics_limits)},
      {"planning_timeout_s", CanonicalValue(r.planning_timeout_s)},
      {"planning_attempt_index", CanonicalValue(static_cast<double>(r.planning_attempt_index))},
      {"projection_binding",
       CanonicalValue(CanonicalValue::Object{
           {"projection_revision", projection_value(r.projection_binding.projection_revision)},
           {"projection_lease_id",
            CanonicalValue(r.projection_binding.projection_lease_id.value())}})},
      {"component_attachment_revisions", ids(r.component_attachment_revisions)},
      {"carried_object_attachment_revisions", ids(r.carried_object_attachment_revisions)}};
  if (r.action_span)
    f.emplace_back(
        "action_span",
        CanonicalValue(CanonicalValue::Object{
            {"action_source", CanonicalValue(to_string(r.action_span->action_source))},
            {"action_span_id", CanonicalValue(r.action_span->action_span_id)},
            {"program_run_id",
             r.action_span->program_run_id
                 ? CanonicalValue(static_cast<double>(r.action_span->program_run_id->value()))
                 : CanonicalValue(nullptr)},
            {"node_instance_id", CanonicalValue(r.action_span->node_instance_id)},
            {"node_attempt_id", CanonicalValue(r.action_span->node_attempt_id)},
            {"parent_node_attempt_id", CanonicalValue(r.action_span->parent_node_attempt_id)}}));
  // Manual work has no run.
  if (r.program_run_id)
    f.emplace_back("program_run_id",
                   CanonicalValue(static_cast<double>(r.program_run_id->value())));
  if (r.moving_replacement)
    f.emplace_back("moving_replacement", replacement_value(*r.moving_replacement));
  return CanonicalValue(std::move(f));
}
}  // namespace

Result<CanonicalValue> PreparedPlanRequestValue(const PlanRequestDTO& value) {
  try {
    return Result<CanonicalValue>::Ok(plan_request_value(value));
  } catch (const std::exception& e) {
    return rejected<CanonicalValue>(e);
  }
}
Result<CanonicalValue> PreparedControlledStateValue(const ControlledStateDTO& value) {
  try {
    return Result<CanonicalValue>::Ok(state_value(value));
  } catch (const std::exception& error) {
    return rejected<CanonicalValue>(error);
  }
}
Result<std::string> EncodePreparedPlanRequest(const PlanRequestDTO& value) {
  return encoded(PreparedPlanRequestValue(value));
}
Result<std::string> EncodePreparedControlledState(const ControlledStateDTO& value) {
  return encoded(PreparedControlledStateValue(value));
}
}  // namespace manyforge::core
