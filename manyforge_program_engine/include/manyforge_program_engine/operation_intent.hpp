#pragma once

// The Kernel operation (shared.fbs OperationIntent) as the engine keeps it
// (OD-470 (bl) 137): one owned struct per table, member for member, owned
// text; a union is a std::variant of its arms in the schema's order (the
// wire's union type is the arm's index + 1), a nullable or omittable member
// an optional; the enums are the schema's (flatc's). The P1 port fills it
// from `prepare_manual_handover`'s verified request (program_command_port.cpp).
//
// The engine's producers build it (node_actions.cpp, node_preview.cpp).

#include "manyforge_program_engine/types.hpp"

#include <manyforge_link_schema/shared_generated.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace manyforge::program_engine::intent {

struct RequestContext {
  std::string request_key;
  std::string source_label;
  bool operator==(const RequestContext &) const = default;
};

struct SceneRevision {
  std::string content_hash;
  std::uint64_t revision_id{};
  std::string scene_id;
  bool operator==(const SceneRevision &) const = default;
};

struct TargetReference {
  std::string component_id;
  std::string command_target_id;
  bool operator==(const TargetReference &) const = default;
};

struct FrameReference {
  std::string component_id;
  std::string frame_id;
  bool operator==(const FrameReference &) const = default;
};

struct NodeAddress {
  std::uint64_t node_attempt_id{};
  std::string node_instance_id;
  bool operator==(const NodeAddress &) const = default;
};

struct ActionSpan {
  link::ActionSource action_source{};
  std::string action_span_id;
  std::optional<std::uint64_t> program_run_id;
  std::optional<std::string> node_instance_id;
  std::optional<std::string> node_attempt_id;
  std::optional<std::string> parent_node_attempt_id;
  bool operator==(const ActionSpan &) const = default;
};

// --- TcpSelector -------------------------------------------------------------
struct CurrentTcp {
  bool operator==(const CurrentTcp &) const = default;
};
struct DefaultTcpOfTarget {
  TargetReference target;
  bool operator==(const DefaultTcpOfTarget &) const = default;
};
struct TcpEntrySelector {
  TargetReference target;
  FrameReference frame;
  bool operator==(const TcpEntrySelector &) const = default;
};
using TcpSelector = std::variant<CurrentTcp, DefaultTcpOfTarget, TcpEntrySelector>;

// --- Pose ----------------------------------------------------------------------
struct PositionM {
  double x_m{};
  double y_m{};
  double z_m{};
  bool operator==(const PositionM &) const = default;
};
struct Quaternion {
  double w{};
  double x{};
  double y{};
  double z{};
  bool operator==(const Quaternion &) const = default;
};
struct Pose {
  Quaternion orientation;
  PositionM position_m;
  bool operator==(const Pose &) const = default;
};

// --- MotionReference ---------------------------------------------------------
struct VerticalAlignment {
  link::ReferenceAxis axis;
  link::AlignmentMode mode;
  std::optional<double> roll_deg;
  bool operator==(const VerticalAlignment &) const = default;
};
struct CellFrameReference {
  std::optional<VerticalAlignment> vertical_alignment{};
  bool operator==(const CellFrameReference &) const = default;
};
struct ComponentFrameReference {
  FrameReference frame;
  std::optional<VerticalAlignment> vertical_alignment{};
  bool operator==(const ComponentFrameReference &) const = default;
};
struct ComponentBodyRef {
  std::string component_id;
  std::string collision_body_id;
  bool operator==(const ComponentBodyRef &) const = default;
};
struct ComponentBodyReference {
  ComponentBodyRef body;
  std::optional<VerticalAlignment> vertical_alignment{};
  bool operator==(const ComponentBodyReference &) const = default;
};
struct SceneResourceReference {
  std::string scene_resource_id;
  std::optional<VerticalAlignment> vertical_alignment{};
  bool operator==(const SceneResourceReference &) const = default;
};
struct RuntimeObjectReference {
  std::string runtime_object_id;
  std::optional<VerticalAlignment> vertical_alignment{};
  bool operator==(const RuntimeObjectReference &) const = default;
};
struct PoseReference {
  Pose pose;
  std::optional<VerticalAlignment> vertical_alignment{};
  bool operator==(const PoseReference &) const = default;
};
using MotionReference = std::variant<CellFrameReference, ComponentFrameReference, ComponentBodyReference,
                                     SceneResourceReference, RuntimeObjectReference, PoseReference>;

// --- MotionSpec ----------------------------------------------------------------
struct JointGoal {
  std::vector<std::string> joint_names;
  std::vector<double> positions_rad;
  bool operator==(const JointGoal &) const = default;
};
struct PoseGoal {
  Pose goal;
  std::optional<double> max_angular_acceleration_rad_s2;
  std::optional<double> max_angular_speed_rad_s;
  std::optional<double> max_linear_acceleration_mps2;
  std::optional<double> max_rotation_step_rad;
  std::optional<double> max_translation_step_m;
  std::optional<link::PoseMotionType> motion_type;
  std::optional<link::CartesianSpeedMode> speed_mode;
  bool operator==(const PoseGoal &) const = default;
};
struct CartesianPath {
  std::vector<Pose> waypoints;
  double max_translation_step_m{};
  double max_rotation_step_rad{};
  std::optional<link::CartesianSpeedMode> speed_mode;
  double max_angular_speed_rad_s{};
  double max_linear_acceleration_mps2{};
  double max_angular_acceleration_rad_s2{};
  link::CartesianFallbackPolicy fallback_policy{};
  std::vector<double> blend_radii_m;
  bool operator==(const CartesianPath &) const = default;
};
using MotionSpec = std::variant<JointGoal, PoseGoal, CartesianPath>;

// --- Motion payload pieces ---------------------------------------------------
struct MotionTolerances {
  double joint_position_tol_rad{};
  double translation_tol_m{};
  double rotation_tol_rad{};
  bool operator==(const MotionTolerances &) const = default;
};
struct MotionSpeedProfile {
  double velocity_scale{};
  double acceleration_scale{};
  std::optional<double> max_tcp_linear_speed_mps;
  bool operator==(const MotionSpeedProfile &) const = default;
};
struct MotionTimeouts {
  double planning_timeout_s{};
  double execution_timeout_s{};
  bool operator==(const MotionTimeouts &) const = default;
};
struct PlannerOverride {
  std::optional<link::PlannerSearch> search;
  std::optional<link::PlannerOptimize> optimize;
  std::optional<std::uint64_t> n;
  std::optional<double> collision_check_step_rad;
  std::optional<std::uint64_t> max_nodes;
  bool operator==(const PlannerOverride &) const = default;
};
struct JointDynamicsLimit {
  // OD-470 (bm) 141 (B): each limit is optional; an unset one is sent as an
  // explicit null (the host requires the three members, each nullable).
  std::optional<double> max_velocity_rad_s;
  std::optional<double> max_acceleration_rad_s2;
  std::optional<double> max_jerk_rad_s3;
  bool operator==(const JointDynamicsLimit &) const = default;
};
struct JointDynamicsLimitEntry {
  std::string joint_name;
  JointDynamicsLimit limit;
  bool operator==(const JointDynamicsLimitEntry &) const = default;
};
struct RuntimeObjectBinding {
  std::string runtime_object_id;
  std::string scene_resource_id;
  bool operator==(const RuntimeObjectBinding &) const = default;
};
struct MotionInterruptScope {
  bool operator==(const MotionInterruptScope &) const = default;
};

// --- Collision rules -----------------------------------------------------------
struct CollisionRuleComponentSelection {
  std::string component_id;
  bool operator==(const CollisionRuleComponentSelection &) const = default;
};
struct CollisionRuleCollisionBodySelection {
  std::string component_id;
  std::string collision_body_id;
  bool operator==(const CollisionRuleCollisionBodySelection &) const = default;
};
struct CollisionRuleLinkSelection {
  std::string component_id;
  std::string link;
  bool operator==(const CollisionRuleLinkSelection &) const = default;
};
struct CollisionRuleModelGroupSelection {
  std::string component_id;
  std::string group;
  bool operator==(const CollisionRuleModelGroupSelection &) const = default;
};
struct CollisionRuleAttachedObjectSelection {
  std::string component_id;
  std::optional<std::string> collision_body_role_id;
  bool operator==(const CollisionRuleAttachedObjectSelection &) const = default;
};
struct CollisionRuleSceneObjectsSelection {
  bool operator==(const CollisionRuleSceneObjectsSelection &) const = default;
};
struct CollisionRuleSceneObjectSelection {
  std::string scene_resource_id;
  bool operator==(const CollisionRuleSceneObjectSelection &) const = default;
};
struct CollisionRuleActiveTcpContactBodiesSelection {
  bool operator==(const CollisionRuleActiveTcpContactBodiesSelection &) const = default;
};
using CollisionRuleSelection =
    std::variant<CollisionRuleComponentSelection, CollisionRuleCollisionBodySelection, CollisionRuleLinkSelection,
                 CollisionRuleModelGroupSelection, CollisionRuleAttachedObjectSelection,
                 CollisionRuleSceneObjectsSelection, CollisionRuleSceneObjectSelection,
                 CollisionRuleActiveTcpContactBodiesSelection>;

struct CollisionSpringGroup {
  std::string component_id;
  std::string element_id;
  std::vector<double> axis;
  bool operator==(const CollisionSpringGroup &) const = default;
};
struct CollisionContactRule {
  std::optional<double> max_penetration_m;
  std::optional<double> end_from_fraction;
  std::optional<double> max_compression_step_m;
  std::optional<CollisionSpringGroup> spring_group;
  bool operator==(const CollisionContactRule &) const = default;
};
struct CollisionReleaseRule {
  link::ContactReleaseEvidenceMode release_evidence_mode{};
  bool enforce_max_start_penetration{false};
  double max_start_penetration_m{};
  double release_tolerance_m{};
  double min_release_progress_m{};
  bool require_separation_by_end{false};
  bool require_strictly_decreasing_penetration{false};
  bool allow_recontact{false};
  bool operator==(const CollisionReleaseRule &) const = default;
};
struct CollisionRule {
  std::string rule_id;
  std::optional<std::vector<CollisionRuleSelection>> a;
  std::optional<std::vector<CollisionRuleSelection>> b;
  std::optional<double> clearance_m;
  std::optional<CollisionContactRule> contact;
  std::optional<CollisionReleaseRule> release;
  bool operator==(const CollisionRule &) const = default;
};

// --- OperationPayload ----------------------------------------------------------
struct MotionPayload {
  std::string move_id;
  FrameReference base_frame;
  TcpSelector tcp_endpoint;
  MotionTolerances tolerances;
  MotionSpeedProfile speed_profile;
  MotionTimeouts timeouts;
  link::MotionCacheMode cache_mode{};
  std::optional<PlannerOverride> planner;
  link::MotionTargetMode target_mode{};
  std::optional<MotionReference> target_reference;
  std::optional<MotionReference> offset_reference;
  std::optional<MotionReference> goal_frame_reference;
  std::vector<MotionInterruptScope> motion_interrupt_scopes;
  MotionSpec motion;
  std::vector<CollisionRule> collision_rules;
  std::vector<JointDynamicsLimitEntry> per_joint_dynamics_limits;
  std::vector<RuntimeObjectBinding> runtime_object_bindings;
  bool operator==(const MotionPayload &) const = default;
};

struct AngularPosition {
  double value_rad{};
  bool operator==(const AngularPosition &) const = default;
};
struct LinearPosition {
  double value_m{};
  bool operator==(const LinearPosition &) const = default;
};
using CoordinatePosition = std::variant<AngularPosition, LinearPosition>;
struct AngularEffort {
  double value_nm{};
  bool operator==(const AngularEffort &) const = default;
};
struct LinearEffort {
  double value_n{};
  bool operator==(const LinearEffort &) const = default;
};
using CoordinateEffort = std::variant<AngularEffort, LinearEffort>;
struct PartHeldRange {
  double min_position;
  double max_position;
  double expected_position;
  bool operator==(const PartHeldRange &) const = default;
};
struct GripperPositionCommandValue {
  CoordinatePosition position;
  std::optional<CoordinateEffort> max_effort;
  std::optional<PartHeldRange> part_held{};
  bool operator==(const GripperPositionCommandValue &) const = default;
};
using CapabilityCommandValue = std::variant<GripperPositionCommandValue>;
struct CommandOption {
  std::string option_id;
  std::optional<bool> value_bool;
  std::optional<double> value_s;
  bool operator==(const CommandOption &) const = default;
};
struct CapabilityCommandPayload {
  std::string command_schema_id;
  std::string command_schema_revision;
  CapabilityCommandValue command_value;
  double completion_timeout_s{};
  std::vector<CommandOption> caller_options;
  bool operator==(const CapabilityCommandPayload &) const = default;
};

struct SetTcpPayload {
  TcpSelector tcp;
  bool operator==(const SetTcpPayload &) const = default;
};

using OperationPayload = std::variant<MotionPayload, CapabilityCommandPayload, SetTcpPayload>;

// --- OperationIntent -----------------------------------------------------------
struct OperationIntentParticipant {
  TargetReference target;
  std::string required_capability_id;
  std::optional<ActionSpan> action_span;
  OperationPayload payload;
  std::optional<NodeAddress> execution_scope;
  bool operator==(const OperationIntentParticipant &) const = default;
};

struct ManualProgramHandoverContext {
  std::uint64_t program_run_id{};
  std::uint64_t claim_generation{};
  std::uint64_t hold_revision{};
  bool operator==(const ManualProgramHandoverContext &) const = default;
};

struct OperationIntent {
  RequestContext request_context;
  std::string program_revision;
  std::string program_binding_id;
  std::optional<std::uint64_t> program_run_id;
  std::string expected_graph_revision;
  std::string expected_retained_bundle_id;
  std::optional<SceneRevision> expected_scene_revision;
  std::vector<OperationIntentParticipant> participants;
  std::optional<ManualProgramHandoverContext> manual_handover;
  bool operator==(const OperationIntent &) const = default;
};

/// One CoordinatePosition as canonical JSON (shared.fbs's JSON names; its
/// `kind` names the arm): the pick and place plan's `tool_position` output.
[[nodiscard]] CanonicalValue CoordinatePositionJson(const CoordinatePosition &position);

}  // namespace manyforge::program_engine::intent
