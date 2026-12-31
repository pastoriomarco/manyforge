#pragma once

#include <cmath>
#include <manyforge_core/types/preview_tool_position.hpp>
#include <cstddef>
#include <cstdint>
#include <manyforge_core/ports/iexecution_port.hpp>
#include <manyforge_core/types/action_span.hpp>
#include <manyforge_core/types/collision.hpp>
#include <manyforge_core/types/collision_world_snapshot.hpp>
#include <manyforge_core/types/coordinate_state.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/joint_dynamics_limits.hpp>
#include <manyforge_core/types/motion_spec.hpp>
#include <manyforge_core/types/projection_common.hpp>
#include <manyforge_core/types/resolved_frame.hpp>
#include <manyforge_core/types/speed_profile.hpp>
#include <manyforge_core/types/tolerances.hpp>
#include <manyforge_core/types/trajectory_dto.hpp>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace manyforge::core {

enum class PlannerCollisionMode { kEnforced, kDiagnosticDisabled };

struct PlannerModelBindingDTO final {
  ModelInstanceId model_instance_id;
  ModelRevision model_revision;

  friend bool operator==(const PlannerModelBindingDTO&, const PlannerModelBindingDTO&) = default;
};

struct PlannerModelGroupBindingDTO final {
  ModelGroupRoleId model_group_role_id;
  ModelInstanceId model_instance_id;
  ModelRevision model_revision;
  std::string compiled_group_name;
  std::vector<std::string> compiled_joint_names;

  friend bool operator==(const PlannerModelGroupBindingDTO&,
                         const PlannerModelGroupBindingDTO&) = default;
};

struct PlannerRuntimeUnitBindingDTO final {
  RuntimeUnitId runtime_unit_id;
  RuntimeEpoch runtime_epoch;

  friend bool operator==(const PlannerRuntimeUnitBindingDTO&,
                         const PlannerRuntimeUnitBindingDTO&) = default;
};

/// Exact capability-provider generation selected for candidate computation.
/// The participant's public capability remains the execution capability;
/// this separate owner-produced value proves which planner implementation is
/// allowed to realize the requested motion kind.
struct PlannerCapabilityBindingDTO final {
  CapabilityId capability_id;
  CapabilityDefinitionRevision capability_definition_revision;
  CapabilityProviderBindingId capability_provider_binding_id;
  CapabilityProviderBindingRevision capability_provider_binding_revision;
  ProviderInstanceId provider_instance_id;
  ProviderManifestId provider_manifest_id;
  ProviderManifestRevision provider_manifest_revision;
  RuntimeUnitId provider_runtime_unit_id;
  RuntimeEpoch provider_runtime_epoch;

  friend bool operator==(const PlannerCapabilityBindingDTO&,
                         const PlannerCapabilityBindingDTO&) = default;
};

/// Immutable Kernel-selected source for one speculative moving replacement.
/// This carries provenance, not Replace permission or an execution owner.
struct MovingReplacementInputDTO final {
  ControllerGoalId source_goal;
  ExecutionBindingEpoch source_binding_epoch;
  double source_cursor_s{};
  TrajectoryDTO source_prefix_trajectory;
  double divergence_cursor_s{};
  ControlledStateDTO suffix_start_state;
  ResolvedFrameDTO source_base_frame;
  ResolvedFrameDTO source_tcp_frame;
  SpeedProfileDTO source_speed_profile;
  PerResourceDynamicsLimitsDTO source_per_resource_dynamics_limits;
  double remaining_preparation_budget_s{};
  /// Remaining suffix-planning window; absent retains the legacy timeout.
  std::optional<double> remaining_planning_budget_s{};
};

/// A speculative join of two already planned paths, independent of moving
/// takeover. The ordinary successor remains available for an exact stop.
struct BlendInputDTO final {
  static constexpr std::size_t kMaximumSamples = 500000U;

  TrajectoryDTO active;
  TrajectoryDTO successor;
  double blend_zone_m{};
  SpeedProfileDTO source_speed_profile;
  PerResourceDynamicsLimitsDTO source_per_resource_dynamics_limits;
  /// Exclusive lower bound on the next source cut when shrinking the join.
  double minimum_cut_s{};
  /// Where the active move's own path starts on `active`: 0, or after an
  /// earlier blend its rejoin, so a corner never reaches into an earlier one.
  double active_start_s{};
};

/// Kernel-produced, fully resolved planning request.
/// Public callers never construct this type and no field permits selection by
/// a singleton robot/group spelling. Generated frame/joint names appear only
/// inside their exact compiler-owned model/resource binding.
struct PlanRequestDTO final {
  OperationNumber operation_id;
  OperationParticipantId participant_id;
  ProgramRevision program_revision;
  ProgramBindingId program_binding_id;
  std::optional<ProgramRunNumber> program_run_id;

  MoveId move_id;

  ControllableComponentId controllable_component_id;
  ComponentTypeId component_type_id;
  ComponentTypeRevision component_type_revision;
  CommandTargetId command_target_id;
  CapabilityId capability_id;
  CapabilityDefinitionRevision capability_definition_revision;
  PlannerCapabilityBindingDTO planner_capability_binding;
  std::vector<PlannerModelBindingDTO> model_bindings;
  PlannerModelGroupBindingDTO model_group_binding;

  ControlDomainId control_domain_id;
  ControlDomainRevision control_domain_revision;
  ControlBindingId control_binding_id;
  ControlBindingRevision control_binding_revision;
  ControlInterfaceContractId control_interface_contract_id;
  ControlInterfaceRevision control_interface_revision;
  ControllerTopologyId controller_topology_id;
  TopologyRevision topology_revision;
  ControlRouteId control_route_id;
  ActivationSetId activation_set_id;
  ActiveControlConfigurationId active_control_configuration_id;
  ActiveControlConfigurationGeneration active_control_configuration_generation;
  ProviderInstanceId provider_instance_id;
  ProviderManifestId provider_manifest_id;
  ProviderManifestRevision provider_manifest_revision;
  RuntimeEpoch provider_runtime_epoch;
  std::vector<PlannerRuntimeUnitBindingDTO> runtime_unit_bindings;

  std::vector<ResourceId> resources;
  std::optional<ActionSpanDTO> action_span;
  ResolvedFrameDTO base_frame;
  ResolvedFrameDTO tcp_frame;
  ControlledStateDTO start_state;
  ResolvedMotionSpecDTO motion;
  TolerancesDTO tolerances;
  SpeedProfileDTO speed_profile;
  PlannerOverrideDTO planner{};
  PerResourceDynamicsLimitsDTO per_resource_dynamics_limits;
  double planning_timeout_s{5.0};
  /// Kernel-owned zero-based attempt ordinal for this logical motion plan.
  /// Candidate producers may combine it with a deployment seed to make retry
  /// diversity reproducible. It is execution metadata, not program intent.
  std::uint32_t planning_attempt_index{0U};
  /// Exact retained-bundle, graph, and logical-scene projection retained for
  /// this request. Production planners must reject an invalid or unavailable
  /// binding; silently planning against any newer member is not permitted.
  ProjectionLeaseBindingDTO projection_binding;

  /// Empty means the exact retained graph/scene has no attachment of that
  /// class. These ordered revisions plus the projection content hash prevent
  /// a candidate computed for a different attachment set from being admitted.
  std::vector<ComponentAttachmentRevision> component_attachment_revisions;
  std::vector<CarriedObjectAttachmentRevision> carried_object_attachment_revisions;

  /// Immutable world/policy handles retained by `projection_binding` for this
  /// exact planning call. These are private in-process owner projections, not
  /// public wire fields. A scene-aware production planner consumes them when
  /// constructing its native candidate scene; authoritative collision
  /// validation remains Kernel-owned.
  CollisionWorldSnapshotPtr retained_collision_world{};
  std::shared_ptr<const CollisionPolicySnapshot> retained_collision_policy{};
  std::optional<MovingReplacementInputDTO> moving_replacement{};
  /// Operation-local clearance margins retained with the same projection. A
  /// scene-aware planner keeps the same clearance as Kernel validation. Null
  /// means margin 0.
  std::shared_ptr<const CollisionClearanceMargins> retained_clearance_margins{};
  PlannerCollisionMode collision_mode{PlannerCollisionMode::kEnforced};
  std::optional<ControlledStateDTO> diagnostic_qualified_target{};
  std::optional<BlendInputDTO> blend{};
  std::optional<PreviewToolPosition> preview_tool_position{};
};

/// Where a qualified joined trajectory leaves A (`cut_s`, source-path time),
/// where it rejoins B's own knots (`rejoin_s`, time on the joined trajectory:
/// a later blend's corner starts after it), and how the speed limits pass from
/// A's to B's in between: B's share, from 0 to 1, at each joined knot from the
/// cut to the rejoin, both included. The planner times the corner against
/// these mixed limits, and final validation applies the same shares.
struct BlendSplitDTO {
  double cut_s{};
  double rejoin_s{};
  std::vector<double> b_share{};

  [[nodiscard]] bool valid() const noexcept {
    if (!std::isfinite(cut_s) || !(cut_s > 0.0) || !std::isfinite(rejoin_s) ||
        !(rejoin_s > cut_s) || b_share.size() < 2U || b_share.back() != 1.0)
      return false;
    double previous = 0.0;
    for (const double share : b_share) {
      if (!(share >= previous && share <= 1.0)) return false;
      previous = share;
    }
    return true;
  }
};

/// Planning result
struct PlanResultDTO {
  std::optional<TrajectoryDTO> trajectory;  // present on success
  std::optional<ErrorDTO> error;            // present on failure; absent on success
  /// Exact composite projection consumed by the planner. Required whenever
  /// `trajectory` is present and must equal the request projection revision.
  ProjectionRevisionDTO projection_revision;
  bool target_qualified{false};
  std::optional<ControlledStateDTO> qualified_target{};
  /// Cut, rejoin and limit shares of a qualified joined trajectory.
  std::optional<BlendSplitDTO> blend_split{};
  /// Revision of the occupancy map the planner checked this plan against
  /// (OD-649), when the planner answered and its scene held one. Absent for a
  /// diagnostic plan, a transport failure or a replaced result. A map update
  /// never changes the projection revision above.
  std::optional<std::uint64_t> occupancy_map_revision{};
};

}  // namespace manyforge::core
