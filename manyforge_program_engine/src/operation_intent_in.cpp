#include "operation_intent_in.hpp"
#include "link_input.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace manyforge::program_engine {
namespace {

using link_input::Build;

// The typed intent's input views, table by table (the mirror of the P1
// port's Typed()). Their text points into the intent.

void Fill(Build &b, link::RequestContextIn &in, const intent::RequestContext &value);
void Fill(Build &b, link::SceneRevisionIn &in, const intent::SceneRevision &value);
void Fill(Build &b, link::TargetReferenceIn &in, const intent::TargetReference &value);
void Fill(Build &b, link::FrameReferenceIn &in, const intent::FrameReference &value);
void Fill(Build &b, link::PoseIn &in, const intent::Pose &value);
void Fill(Build &b, link::PlannerOverrideIn &in, const intent::PlannerOverride &value);
void Fill(Build &b, link::MotionInterruptScopeIn &in, const intent::MotionInterruptScope &value);
void Fill(Build &b, link::CollisionSpringGroupIn &in, const intent::CollisionSpringGroup &value);
void Fill(Build &b, link::CollisionContactRuleIn &in, const intent::CollisionContactRule &value);
void Fill(Build &b, link::CollisionReleaseRuleIn &in, const intent::CollisionReleaseRule &value);
void Fill(Build &b, link::CollisionRuleIn &in, const intent::CollisionRule &value);
void Fill(Build &b, link::JointDynamicsLimitEntryIn &in, const intent::JointDynamicsLimitEntry &value);
void Fill(Build &b, link::RuntimeObjectBindingIn &in, const intent::RuntimeObjectBinding &value);
void Fill(Build &b, link::MotionPayloadIn &in, const intent::MotionPayload &value);
void Fill(Build &b, link::CommandOptionIn &in, const intent::CommandOption &value);
void Fill(Build &b, link::CapabilityCommandPayloadIn &in, const intent::CapabilityCommandPayload &value);
void Fill(Build &b, link::ActionSpanIn &in, const intent::ActionSpan &value);
void Fill(Build &b, link::NodeAddressIn &in, const intent::NodeAddress &value);
void Fill(Build &b, link::OperationIntentParticipantIn &in, const intent::OperationIntentParticipant &value);
void Fill(Build &b, link::ManualProgramHandoverContextIn &in, const intent::ManualProgramHandoverContext &value);
void Fill(Build &b, link::OperationIntentIn &in, const intent::OperationIntent &value);

/// A table's view.
template <class In, class T>
[[nodiscard]] const In *One(Build &b, const T &value) {
  In *in = b.arena.Make<In>(1U);
  Fill(b, *in, value);
  return in;
}
/// An omittable or nullable table's view (none: null).
template <class In, class T>
[[nodiscard]] const In *Maybe(Build &b, const std::optional<T> &value) {
  return value.has_value() ? One<In>(b, *value) : nullptr;
}
/// A vector of tables' views.
template <class In, class T>
[[nodiscard]] link::Seq<In> Many(Build &b, const std::vector<T> &values) {
  In *out = b.arena.Make<In>(values.size());
  for (std::size_t i = 0U; i < values.size(); ++i)
    Fill(b, out[i], values[i]);
  return {out, values.size()};
}
[[nodiscard]] link::Seq<double> ViewReals(Build &b, const std::vector<double> &values) {
  double *out = b.arena.Make<double>(values.size());
  std::copy(values.begin(), values.end(), out);
  return {out, values.size()};
}
[[nodiscard]] link::Seq<std::string_view> ViewTexts(Build &b, const std::vector<std::string> &values) {
  auto *out = b.arena.Make<std::string_view>(values.size());
  for (std::size_t i = 0U; i < values.size(); ++i)
    out[i] = values[i];
  return {out, values.size()};
}
[[nodiscard]] std::optional<std::string_view> ViewText(const std::optional<std::string> &text) {
  return text.has_value() ? std::optional<std::string_view>(*text) : std::nullopt;
}

// The unions: the arm's view and its type.
[[nodiscard]] link::UnionIn<link::TcpSelector> UnionOf(Build &b, const intent::TcpSelector &tcp) {
  using U = link::TcpSelector;
  if (std::holds_alternative<intent::CurrentTcp>(tcp))
    return {U::current, b.arena.Make<link::CurrentTcpIn>(1U)};
  if (const auto *of = std::get_if<intent::DefaultTcpOfTarget>(&tcp)) {
    auto *in = b.arena.Make<link::DefaultTcpOfTargetIn>(1U);
    in->target = One<link::TargetReferenceIn>(b, of->target);
    return {U::default_of_target, in};
  }
  const auto &entry = std::get<intent::TcpEntrySelector>(tcp);
  auto *in = b.arena.Make<link::TcpEntrySelectorIn>(1U);
  in->target = One<link::TargetReferenceIn>(b, entry.target);
  in->frame = One<link::FrameReferenceIn>(b, entry.frame);
  return {U::entry, in};
}

[[nodiscard]] link::UnionIn<link::MotionReference> UnionOf(Build &b, const intent::MotionReference &reference) {
  using U = link::MotionReference;
  const auto aligned = [&](auto *in) {
    const auto choice = std::visit([](const auto &arm) { return arm.vertical_alignment; }, reference);
    if (choice) {
      auto *a = b.arena.Make<link::VerticalAlignmentIn>(1U);
      a->axis = choice->axis;
      a->mode = choice->mode;
      a->roll_deg = choice->roll_deg;
      in->vertical_alignment = a;
    }
    return in;
  };
  if (std::holds_alternative<intent::CellFrameReference>(reference))
    return {U::cell_frame, aligned(b.arena.Make<link::MotionCellFrameReferenceIn>(1U))};
  if (const auto *frame = std::get_if<intent::ComponentFrameReference>(&reference)) {
    auto *in = b.arena.Make<link::MotionComponentFrameReferenceIn>(1U);
    in->frame = One<link::FrameReferenceIn>(b, frame->frame);
    return {U::component_frame, aligned(in)};
  }
  if (const auto *body = std::get_if<intent::ComponentBodyReference>(&reference)) {
    auto *ref = b.arena.Make<link::ComponentBodyRefIn>(1U);
    ref->component_id = body->body.component_id;
    ref->collision_body_id = body->body.collision_body_id;
    auto *in = b.arena.Make<link::ComponentBodyReferenceIn>(1U);
    in->body = ref;
    return {U::component_body, aligned(in)};
  }
  if (const auto *resource = std::get_if<intent::SceneResourceReference>(&reference)) {
    auto *in = b.arena.Make<link::MotionSceneResourceReferenceIn>(1U);
    in->scene_resource_id = resource->scene_resource_id;
    return {U::scene_resource, aligned(in)};
  }
  if (const auto *object = std::get_if<intent::RuntimeObjectReference>(&reference)) {
    auto *in = b.arena.Make<link::RuntimeObjectReferenceIn>(1U);
    in->runtime_object_id = object->runtime_object_id;
    return {U::runtime_object, aligned(in)};
  }
  auto *in = b.arena.Make<link::PoseReferenceIn>(1U);
  in->pose = One<link::PoseIn>(b, std::get<intent::PoseReference>(reference).pose);
  return {U::pose, aligned(in)};
}
/// A nullable or omittable MotionReference (none: no value).
[[nodiscard]] link::UnionIn<link::MotionReference> MaybeUnion(Build &b,
                                                              const std::optional<intent::MotionReference> &reference) {
  return reference.has_value() ? UnionOf(b, *reference) : link::UnionIn<link::MotionReference>{};
}

[[nodiscard]] link::UnionIn<link::MotionSpec> UnionOf(Build &b, const intent::MotionSpec &motion) {
  using U = link::MotionSpec;
  if (const auto *joint = std::get_if<intent::JointGoal>(&motion)) {
    auto *in = b.arena.Make<link::JointGoalIn>(1U);
    in->joint_names = ViewTexts(b, joint->joint_names);
    in->positions_rad = ViewReals(b, joint->positions_rad);
    return {U::joint_goal, in};
  }
  if (const auto *goal = std::get_if<intent::PoseGoal>(&motion)) {
    auto *in = b.arena.Make<link::PoseGoalIn>(1U);
    in->goal = One<link::PoseIn>(b, goal->goal);
    in->max_angular_acceleration_rad_s2 = goal->max_angular_acceleration_rad_s2;
    in->max_angular_speed_rad_s = goal->max_angular_speed_rad_s;
    in->max_linear_acceleration_mps2 = goal->max_linear_acceleration_mps2;
    in->max_rotation_step_rad = goal->max_rotation_step_rad;
    in->max_translation_step_m = goal->max_translation_step_m;
    in->motion_type = goal->motion_type;
    in->speed_mode = goal->speed_mode;
    return {U::pose_goal, in};
  }
  const auto &path = std::get<intent::CartesianPath>(motion);
  auto *in = b.arena.Make<link::CartesianPathIn>(1U);
  in->waypoints = Many<link::PoseIn>(b, path.waypoints);
  in->max_translation_step_m = path.max_translation_step_m;
  in->max_rotation_step_rad = path.max_rotation_step_rad;
  in->speed_mode = path.speed_mode;
  in->max_angular_speed_rad_s = path.max_angular_speed_rad_s;
  in->max_linear_acceleration_mps2 = path.max_linear_acceleration_mps2;
  in->max_angular_acceleration_rad_s2 = path.max_angular_acceleration_rad_s2;
  in->fallback_policy = path.fallback_policy;
  in->blend_radii_m = ViewReals(b, path.blend_radii_m);
  return {U::cartesian_path, in};
}

[[nodiscard]] link::UnionIn<link::CollisionRuleSelection> UnionOf(Build &b,
                                                                  const intent::CollisionRuleSelection &selection) {
  using U = link::CollisionRuleSelection;
  if (const auto *component = std::get_if<intent::CollisionRuleComponentSelection>(&selection)) {
    auto *in = b.arena.Make<link::CollisionRuleComponentSelectionIn>(1U);
    in->component_id = component->component_id;
    return {U::component, in};
  }
  if (const auto *body = std::get_if<intent::CollisionRuleCollisionBodySelection>(&selection)) {
    auto *in = b.arena.Make<link::CollisionRuleCollisionBodySelectionIn>(1U);
    in->component_id = body->component_id;
    in->collision_body_id = body->collision_body_id;
    return {U::collision_body, in};
  }
  if (const auto *named = std::get_if<intent::CollisionRuleLinkSelection>(&selection)) {
    auto *in = b.arena.Make<link::CollisionRuleLinkSelectionIn>(1U);
    in->component_id = named->component_id;
    in->link = named->link;
    return {U::link, in};
  }
  if (const auto *group = std::get_if<intent::CollisionRuleModelGroupSelection>(&selection)) {
    auto *in = b.arena.Make<link::CollisionRuleModelGroupSelectionIn>(1U);
    in->component_id = group->component_id;
    in->group = group->group;
    return {U::model_group, in};
  }
  if (const auto *attached = std::get_if<intent::CollisionRuleAttachedObjectSelection>(&selection)) {
    auto *in = b.arena.Make<link::CollisionRuleAttachedObjectSelectionIn>(1U);
    in->component_id = attached->component_id;
    in->collision_body_role_id = ViewText(attached->collision_body_role_id);
    return {U::attached_object, in};
  }
  if (std::holds_alternative<intent::CollisionRuleSceneObjectsSelection>(selection))
    return {U::scene_objects, b.arena.Make<link::CollisionRuleSceneObjectsSelectionIn>(1U)};
  if (const auto *object = std::get_if<intent::CollisionRuleSceneObjectSelection>(&selection)) {
    auto *in = b.arena.Make<link::CollisionRuleSceneObjectSelectionIn>(1U);
    in->scene_resource_id = object->scene_resource_id;
    return {U::scene_object, in};
  }
  return {U::active_tcp_contact_bodies, b.arena.Make<link::CollisionRuleActiveTcpContactBodiesSelectionIn>(1U)};
}
/// An omittable vector of CollisionRuleSelection.
[[nodiscard]] std::optional<link::Seq<link::UnionIn<link::CollisionRuleSelection>>> SelectionViews(
    Build &b, const std::optional<std::vector<intent::CollisionRuleSelection>> &selections) {
  if (!selections.has_value())
    return std::nullopt;
  auto *out = b.arena.Make<link::UnionIn<link::CollisionRuleSelection>>(selections->size());
  for (std::size_t i = 0U; i < selections->size(); ++i)
    out[i] = UnionOf(b, (*selections)[i]);
  return link::Seq<link::UnionIn<link::CollisionRuleSelection>>{out, selections->size()};
}

[[nodiscard]] link::UnionIn<link::CapabilityCommandValue> UnionOf(Build &b,
                                                                  const intent::CapabilityCommandValue &value) {
  const auto &gripper = std::get<intent::GripperPositionCommandValue>(value);
  auto *in = b.arena.Make<link::GripperPositionCommandValueIn>(1U);
  if (const auto *angular = std::get_if<intent::AngularPosition>(&gripper.position)) {
    auto *at = b.arena.Make<link::AngularPositionIn>(1U);
    at->value_rad = angular->value_rad;
    in->position = {link::CoordinatePosition::angular_rad, at};
  } else {
    auto *at = b.arena.Make<link::LinearPositionIn>(1U);
    at->value_m = std::get<intent::LinearPosition>(gripper.position).value_m;
    in->position = {link::CoordinatePosition::linear_m, at};
  }
  if (const auto &range = gripper.part_held) {
    auto *at = b.arena.Make<link::PartHeldRangeIn>(1U);
    at->min_position = range->min_position;
    at->max_position = range->max_position;
    at->expected_position = range->expected_position;
    in->part_held = at;
  }
  if (gripper.max_effort.has_value()) {
    if (const auto *angular = std::get_if<intent::AngularEffort>(&*gripper.max_effort)) {
      auto *at = b.arena.Make<link::AngularEffortIn>(1U);
      at->value_nm = angular->value_nm;
      in->max_effort = {link::CoordinateEffort::angular_newton_meter, at};
    } else {
      auto *at = b.arena.Make<link::LinearEffortIn>(1U);
      at->value_n = std::get<intent::LinearEffort>(*gripper.max_effort).value_n;
      in->max_effort = {link::CoordinateEffort::linear_newton, at};
    }
  }
  return {link::CapabilityCommandValue::gripper_position, in};
}

[[nodiscard]] link::UnionIn<link::OperationPayload> UnionOf(Build &b, const intent::OperationPayload &payload) {
  using U = link::OperationPayload;
  if (const auto *motion = std::get_if<intent::MotionPayload>(&payload))
    return {U::motion, One<link::MotionPayloadIn>(b, *motion)};
  if (const auto *command = std::get_if<intent::CapabilityCommandPayload>(&payload))
    return {U::capability_command, One<link::CapabilityCommandPayloadIn>(b, *command)};
  auto *in = b.arena.Make<link::SetTcpPayloadIn>(1U);
  in->tcp = UnionOf(b, std::get<intent::SetTcpPayload>(payload).tcp);
  return {U::set_tcp, in};
}

void Fill(Build &, link::RequestContextIn &in, const intent::RequestContext &value) {
  in.request_key = value.request_key;
  in.source_label = value.source_label;
}
void Fill(Build &, link::SceneRevisionIn &in, const intent::SceneRevision &value) {
  in.content_hash = value.content_hash;
  in.revision_id = value.revision_id;
  in.scene_id = value.scene_id;
}
void Fill(Build &, link::TargetReferenceIn &in, const intent::TargetReference &value) {
  in.component_id = value.component_id;
  in.command_target_id = value.command_target_id;
}
void Fill(Build &, link::FrameReferenceIn &in, const intent::FrameReference &value) {
  in.component_id = value.component_id;
  in.frame_id = value.frame_id;
}
void Fill(Build &b, link::PoseIn &in, const intent::Pose &value) {
  auto *orientation = b.arena.Make<link::QuaternionIn>(1U);
  orientation->w = value.orientation.w;
  orientation->x = value.orientation.x;
  orientation->y = value.orientation.y;
  orientation->z = value.orientation.z;
  auto *position = b.arena.Make<link::PositionMIn>(1U);
  position->x_m = value.position_m.x_m;
  position->y_m = value.position_m.y_m;
  position->z_m = value.position_m.z_m;
  in.orientation = orientation;
  in.position_m = position;
}
void Fill(Build &, link::PlannerOverrideIn &in, const intent::PlannerOverride &value) {
  in.search = value.search;
  in.optimize = value.optimize;
  in.n = value.n;
  in.collision_check_step_rad = value.collision_check_step_rad;
  in.max_nodes = value.max_nodes;
}
void Fill(Build &, link::MotionInterruptScopeIn &, const intent::MotionInterruptScope &) {}
void Fill(Build &b, link::CollisionSpringGroupIn &in, const intent::CollisionSpringGroup &value) {
  in.component_id = value.component_id;
  in.element_id = value.element_id;
  in.axis = ViewReals(b, value.axis);
}
void Fill(Build &b, link::CollisionContactRuleIn &in, const intent::CollisionContactRule &value) {
  in.max_penetration_m = value.max_penetration_m;
  in.end_from_fraction = value.end_from_fraction;
  in.max_compression_step_m = value.max_compression_step_m;
  in.spring_group = Maybe<link::CollisionSpringGroupIn>(b, value.spring_group);
}
void Fill(Build &, link::CollisionReleaseRuleIn &in, const intent::CollisionReleaseRule &value) {
  in.release_evidence_mode = value.release_evidence_mode;
  in.enforce_max_start_penetration = value.enforce_max_start_penetration;
  in.max_start_penetration_m = value.max_start_penetration_m;
  in.release_tolerance_m = value.release_tolerance_m;
  in.min_release_progress_m = value.min_release_progress_m;
  in.require_separation_by_end = value.require_separation_by_end;
  in.require_strictly_decreasing_penetration = value.require_strictly_decreasing_penetration;
  in.allow_recontact = value.allow_recontact;
}
void Fill(Build &b, link::CollisionRuleIn &in, const intent::CollisionRule &value) {
  in.rule_id = value.rule_id;
  in.a = SelectionViews(b, value.a);
  in.b = SelectionViews(b, value.b);
  in.clearance_m = value.clearance_m;
  in.contact = Maybe<link::CollisionContactRuleIn>(b, value.contact);
  in.release = Maybe<link::CollisionReleaseRuleIn>(b, value.release);
}
void Fill(Build &b, link::JointDynamicsLimitEntryIn &in, const intent::JointDynamicsLimitEntry &value) {
  auto *limit = b.arena.Make<link::JointDynamicsLimitIn>(1U);
  limit->max_velocity_rad_s = value.limit.max_velocity_rad_s;
  limit->max_acceleration_rad_s2 = value.limit.max_acceleration_rad_s2;
  limit->max_jerk_rad_s3 = value.limit.max_jerk_rad_s3;
  in.joint_name = value.joint_name;
  in.limit = limit;
}
void Fill(Build &, link::RuntimeObjectBindingIn &in, const intent::RuntimeObjectBinding &value) {
  in.runtime_object_id = value.runtime_object_id;
  in.scene_resource_id = value.scene_resource_id;
}
void Fill(Build &b, link::MotionPayloadIn &in, const intent::MotionPayload &value) {
  in.move_id = value.move_id;
  in.base_frame = One<link::FrameReferenceIn>(b, value.base_frame);
  in.tcp_endpoint = UnionOf(b, value.tcp_endpoint);
  auto *tolerances = b.arena.Make<link::MotionTolerancesIn>(1U);
  tolerances->joint_position_tol_rad = value.tolerances.joint_position_tol_rad;
  tolerances->translation_tol_m = value.tolerances.translation_tol_m;
  tolerances->rotation_tol_rad = value.tolerances.rotation_tol_rad;
  in.tolerances = tolerances;
  auto *speed = b.arena.Make<link::MotionSpeedProfileIn>(1U);
  speed->velocity_scale = value.speed_profile.velocity_scale;
  speed->acceleration_scale = value.speed_profile.acceleration_scale;
  speed->max_tcp_linear_speed_mps = value.speed_profile.max_tcp_linear_speed_mps;
  in.speed_profile = speed;
  auto *timeouts = b.arena.Make<link::MotionTimeoutsIn>(1U);
  timeouts->planning_timeout_s = value.timeouts.planning_timeout_s;
  timeouts->execution_timeout_s = value.timeouts.execution_timeout_s;
  in.timeouts = timeouts;
  in.cache_mode = value.cache_mode;
  in.planner = Maybe<link::PlannerOverrideIn>(b, value.planner);
  in.target_mode = value.target_mode;
  in.target_reference = MaybeUnion(b, value.target_reference);
  in.offset_reference = MaybeUnion(b, value.offset_reference);
  in.goal_frame_reference = MaybeUnion(b, value.goal_frame_reference);
  in.motion_interrupt_scopes = Many<link::MotionInterruptScopeIn>(b, value.motion_interrupt_scopes);
  in.motion = UnionOf(b, value.motion);
  in.collision_rules = Many<link::CollisionRuleIn>(b, value.collision_rules);
  in.per_joint_dynamics_limits = Many<link::JointDynamicsLimitEntryIn>(b, value.per_joint_dynamics_limits);
  in.runtime_object_bindings = Many<link::RuntimeObjectBindingIn>(b, value.runtime_object_bindings);
}
void Fill(Build &, link::CommandOptionIn &in, const intent::CommandOption &value) {
  in.option_id = value.option_id;
  in.value_bool = value.value_bool;
  in.value_s = value.value_s;
}
void Fill(Build &b, link::CapabilityCommandPayloadIn &in, const intent::CapabilityCommandPayload &value) {
  in.command_schema_id = value.command_schema_id;
  in.command_schema_revision = value.command_schema_revision;
  in.command_value = UnionOf(b, value.command_value);
  in.completion_timeout_s = value.completion_timeout_s;
  in.caller_options = Many<link::CommandOptionIn>(b, value.caller_options);
}
void Fill(Build &, link::ActionSpanIn &in, const intent::ActionSpan &value) {
  in.action_source = value.action_source;
  in.action_span_id = value.action_span_id;
  in.program_run_id = value.program_run_id;
  in.node_instance_id = ViewText(value.node_instance_id);
  in.node_attempt_id = ViewText(value.node_attempt_id);
  in.parent_node_attempt_id = ViewText(value.parent_node_attempt_id);
}
void Fill(Build &, link::NodeAddressIn &in, const intent::NodeAddress &value) {
  in.node_attempt_id = value.node_attempt_id;
  in.node_instance_id = value.node_instance_id;
}
void Fill(Build &b, link::OperationIntentParticipantIn &in, const intent::OperationIntentParticipant &value) {
  in.target = One<link::TargetReferenceIn>(b, value.target);
  in.required_capability_id = value.required_capability_id;
  in.action_span = Maybe<link::ActionSpanIn>(b, value.action_span);
  in.payload = UnionOf(b, value.payload);
  in.execution_scope = Maybe<link::NodeAddressIn>(b, value.execution_scope);
}
void Fill(Build &, link::ManualProgramHandoverContextIn &in, const intent::ManualProgramHandoverContext &value) {
  in.program_run_id = value.program_run_id;
  in.claim_generation = value.claim_generation;
  in.hold_revision = value.hold_revision;
}
void Fill(Build &b, link::OperationIntentIn &in, const intent::OperationIntent &value) {
  in.request_context = One<link::RequestContextIn>(b, value.request_context);
  in.program_revision = value.program_revision;
  in.program_binding_id = value.program_binding_id;
  in.program_run_id = value.program_run_id;
  in.expected_graph_revision = value.expected_graph_revision;
  in.expected_retained_bundle_id = value.expected_retained_bundle_id;
  in.expected_scene_revision = Maybe<link::SceneRevisionIn>(b, value.expected_scene_revision);
  in.participants = Many<link::OperationIntentParticipantIn>(b, value.participants);
  in.manual_handover = Maybe<link::ManualProgramHandoverContextIn>(b, value.manual_handover);
}

}  // namespace

const link::OperationIntentIn &OperationIntentInOf(link_input::Arena &arena, const intent::OperationIntent &operation) {
  Build b(arena);
  return *One<link::OperationIntentIn>(b, operation);
}

link::UnionIn<link::MotionReference> MotionReferenceInOf(link_input::Arena &arena,
                                                         const intent::MotionReference &reference) {
  Build b(arena);
  return UnionOf(b, reference);
}

}  // namespace manyforge::program_engine
