#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <manyforge_core/types/configuration_fence.hpp>
#include <manyforge_core/types/cell_admission.hpp>
#include <manyforge_core/types/logical_scene_snapshot.hpp>
#include <manyforge_core/types/projection_common.hpp>
#include <manyforge_core/types/scene_frame_resolution.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::core {

/// Transaction-local reference to another logical scene resource. It is
/// resolved by the scene owner against the exact compare-and-commit snapshot
/// and is never persisted as object placement truth.
struct SceneResourceSceneFrameRefDTO final {
  SceneResourceId scene_resource_id;

  friend bool operator==(const SceneResourceSceneFrameRefDTO &,
                         const SceneResourceSceneFrameRefDTO &) = default;
};

using SceneTransactionFrameRefDTO =
    std::variant<CellSceneFrameRefDTO, ComponentSceneFrameRefDTO,
                 PassiveModelSceneFrameRefDTO, SceneResourceSceneFrameRefDTO>;

/// Widen one persistable native scene-frame reference into the request-local
/// frame vocabulary without changing its meaning.
[[nodiscard]] inline SceneTransactionFrameRefDTO
ToSceneTransactionFrameRef(const SceneFrameRefDTO &frame) {
  return std::visit(
      [](const auto &value) -> SceneTransactionFrameRefDTO { return value; },
      frame);
}

/// Public request to add one portable scene resource.
struct AddObjectRequestDTO final {
  SceneResourceId scene_resource_id;
  CollisionShapeDTO shape;
  Pose3DTO pose;
  SceneTransactionFrameRefDTO frame_ref;
  /// Object mass (kg, finite, >= 0); copied into the snapshot row.
  double mass_kg{0.0};

  friend bool operator==(const AddObjectRequestDTO&,
                         const AddObjectRequestDTO&) = default;
};

/// Public request to create or completely replace one portable scene
/// resource. Unlike UpdateObjectPoseRequestDTO, this operation replaces the
/// authored shape and clears provider evidence.
struct UpsertObjectRequestDTO final {
  SceneResourceId scene_resource_id;
  CollisionShapeDTO shape;
  Pose3DTO pose;
  SceneTransactionFrameRefDTO frame_ref;
  double mass_kg{0.0};
};

struct RemoveObjectRequestDTO final {
  SceneResourceId scene_resource_id;
};

/// Public or trusted-provider pose update. Provider evidence is one atomic
/// optional record, preventing partially attributed observations.
struct UpdateObjectPoseRequestDTO final {
  SceneResourceId scene_resource_id;
  Pose3DTO pose;
  SceneTransactionFrameRefDTO frame_ref;
  std::optional<SceneObjectProviderEvidenceDTO> provider_evidence;
  std::optional<bool> expected_attached;
};

struct AttachCarriedObjectRequestDTO final {
  CarriedObjectAttachmentId carried_object_attachment_id;
  SceneResourceId scene_resource_id;
  ControllableComponentId controllable_component_id;
  CommandTargetId command_target_id;
  FrameRoleId frame_role_id;
  std::vector<CollisionBodyRoleId> touch_body_roles;
  std::vector<ComponentAttachmentRevision> expected_component_attachment_revisions;
  /// Optional Program attach-node bound, kept with the attachment.
  std::optional<CarriedObjectGraspLostBoundDTO> grasp_lost_bound{};
  /// The attach node's `on_grasp_lost`; absent means the defaults. A
  /// non-default response needs a bound and is never encoded equal to them.
  std::optional<GraspLostResponseDTO> on_grasp_lost{};
  /// OD-372: the component that owns `frame_role_id` and the touch bodies,
  /// mounted on the target's robot; absent means the target's own component.
  std::optional<ControllableComponentId> carrier_component_id{};
};

struct DetachCarriedObjectRequestDTO final {
  CarriedObjectAttachmentId carried_object_attachment_id;
  CarriedObjectAttachmentRevision expected_carried_object_attachment_revision;
  Pose3DTO pose;
  SceneTransactionFrameRefDTO frame_ref;
};

/// Detach one carried object at its current resolved world pose. This is the
/// bounded Program-node meaning of "detach here"; the scene owner resolves the
/// retained carrier frame under the same compare-and-commit transaction.
struct DetachCarriedObjectAtCurrentPoseRequestDTO final {
  CarriedObjectAttachmentId carried_object_attachment_id;
  CarriedObjectAttachmentRevision expected_carried_object_attachment_revision;
  SceneResourceId expected_scene_resource_id;
  ControllableComponentId expected_controllable_component_id;
  CommandTargetId expected_command_target_id;
};

struct SetCollisionPolicyRequestDTO final {
  CollisionPolicySnapshot configured_policy;
  CollisionPolicyRevision expected_configured_policy_revision;
};

/// The most rows one observed set holds: the largest `max_instances` a
/// perception component may configure (spec 430 §3.2, OD-465 (9)).
inline constexpr std::size_t kMaximumObservedSetObjects = 128U;

/// One row of an observed-set replacement: a cell-fixed pose for the object
/// `<perception_component_id>.part.<observation>.<i>` and the index of its
/// workpiece mesh, the `workpiece_model.meshes` entry its class maps to
/// (spec 210 §3.9.3, OD-469 P2-5).
struct ObservedObjectDTO final {
  SceneResourceId scene_resource_id;
  Pose3DTO pose_in_cell;
  std::uint32_t mesh_index{0U};

  friend bool operator==(const ObservedObjectDTO&,
                         const ObservedObjectDTO&) = default;
};

/// The Manager's resolution of the perception component a replacement
/// names, from the active Deployment: one mesh shape per workpiece model
/// mesh, by mesh index (their content captured into the activation, OD-335;
/// at most the schema's 16 meshes, OD-469 P2-5) and the component's
/// `max_instances`. Filled by the Manager before the scene owner sees the
/// request; never on the wire and never part of the request digest, as the
/// captured mesh digest of add_object.
struct ObservedSetComponentDTO final {
  std::vector<CollisionShapeDTO> shapes;
  std::uint32_t max_instances{0U};

  friend bool operator==(const ObservedSetComponentDTO&,
                         const ObservedSetComponentDTO&) = default;
};

/// Replace one perception component's observed set as a whole, in one
/// transaction (spec 210 §3.9.3, OD-461, OD-464 (2)). Runtime-owned: it
/// carries no authoring admission, Reset authorization or node evidence.
struct ReplaceObservedSetRequestDTO final {
  ControllableComponentId perception_component_id;
  std::uint64_t observation{0U};
  std::vector<ObservedObjectDTO> objects;
  std::optional<ObservedSetComponentDTO> component{};
};

using SceneOperationRequestDTO =
    std::variant<AddObjectRequestDTO, UpsertObjectRequestDTO, RemoveObjectRequestDTO,
                 UpdateObjectPoseRequestDTO, AttachCarriedObjectRequestDTO,
                 DetachCarriedObjectRequestDTO, DetachCarriedObjectAtCurrentPoseRequestDTO,
                 SetCollisionPolicyRequestDTO, ReplaceObservedSetRequestDTO>;

struct SceneTransactionRequestDTO final {
  PublicRequestContextDTO request_context;
  RequestAttributionDTO attribution{};
  ProjectionRevisionDTO expected_projection_revision;
  SceneOperationRequestDTO operation;
  std::optional<AdmissionGeneration> expected_admission_generation;
  std::optional<ProgramResetSceneAuthorizationDTO>
      program_reset_scene_authorization{};
  std::optional<ProgramNodeAdmissionEvidenceDTO> program_node_evidence{};
  /// The HTTP request that sent it and its transport (`http`, `ws`, `mcp`),
  /// History's caller of the change (OD-400). Carried in the Manager
  /// command's `request_context` only: outside the request digest and never
  /// stored by the scene owner.
  std::optional<std::string> request_id{};
  std::optional<std::string> request_transport{};
};

/// Owner-private, non-durable scene-successor request used by deterministic
/// motion candidate search. The public scene operation remains unchanged; the
/// trusted candidate owner additionally supplies the exact immutable frame
/// receipt evaluated at its candidate terminal state. No replay-ledger,
/// journal, projection publication, or physical-effect meaning is implied.
struct ResolvedSceneCandidatePreviewRequestDTO final {
  SceneTransactionRequestDTO request;
  std::optional<SceneFrameResolutionReceiptDTO> frame_resolution;
};

/// Projection-ready add/update/detach value. The object placement is already
/// normalized into the semantic cell frame and contains no authored frame.
struct ResolvedUpsertSceneObjectDTO final {
  SceneObjectSnapshotDTO object;
  std::optional<CarriedObjectAttachmentDTO> attachment{};

  friend bool operator==(const ResolvedUpsertSceneObjectDTO&,
                         const ResolvedUpsertSceneObjectDTO&) = default;
};

struct ResolvedRemoveSceneObjectDTO final {
  SceneResourceId scene_resource_id;

  friend bool operator==(const ResolvedRemoveSceneObjectDTO&,
                         const ResolvedRemoveSceneObjectDTO&) = default;
};

struct ResolvedAttachCarriedObjectDTO final {
  SceneObjectSnapshotDTO object;
  CarriedObjectAttachmentDTO attachment;

  friend bool operator==(const ResolvedAttachCarriedObjectDTO&,
                         const ResolvedAttachCarriedObjectDTO&) = default;
};

struct ResolvedDetachCarriedObjectDTO final {
  SceneObjectSnapshotDTO object;
  CarriedObjectAttachmentId removed_attachment_id;
  CarriedObjectAttachmentRevision removed_attachment_revision;

  friend bool operator==(const ResolvedDetachCarriedObjectDTO&,
                         const ResolvedDetachCarriedObjectDTO&) = default;
};

struct ResolvedCollisionPolicyDTO final {
  /// The exact caller-configured policy retained in logical scene truth.
  CollisionPolicySnapshot configured_policy;
  /// The projection-ready policy after owner-derived touch allowances.
  CollisionPolicySnapshot effective_policy;

  friend bool operator==(const ResolvedCollisionPolicyDTO&,
                         const ResolvedCollisionPolicyDTO&) = default;
};

/// Projection-ready observed-set replacement: the removed members, then the
/// added rows with their exact cell-fixed placement, shape and membership,
/// both in ascending id order. No frame is resolved.
struct ResolvedReplaceObservedSetDTO final {
  ControllableComponentId perception_component_id;
  std::vector<SceneResourceId> removed;
  std::vector<SceneObjectSnapshotDTO> added;

  friend bool operator==(const ResolvedReplaceObservedSetDTO&,
                         const ResolvedReplaceObservedSetDTO&) = default;
};

using ResolvedSceneOperationDTO =
    std::variant<ResolvedUpsertSceneObjectDTO, ResolvedRemoveSceneObjectDTO,
                 ResolvedAttachCarriedObjectDTO, ResolvedDetachCarriedObjectDTO,
                 ResolvedCollisionPolicyDTO, ResolvedReplaceObservedSetDTO>;

/// Immutable owner-produced transaction passed to native projections.
struct SceneTransactionDTO final {
  RequestKey request_key;
  RequestAttributionDTO attribution{};
  std::uint64_t transaction_sequence{};
  ProjectionRevisionDTO prior_projection_revision;
  ProjectionRevisionDTO proposed_projection_revision;
  ContentDigest original_request_digest;
  ResolvedSceneOperationDTO resolved_operation;
  std::optional<ContentDigest> resolution_evidence_digest;

  friend bool operator==(const SceneTransactionDTO&,
                         const SceneTransactionDTO&) = default;
};

/// Exact authoritative input for recovery of one already-selected native
/// projection. The retained product is identity evidence; concrete verified
/// artifact/model handles remain adapter-private.
struct NativeProjectionRebuildDTO final {
  ProjectionExecutionHostBindingDTO expected_execution_host_binding;
  ProjectionRevisionDTO target_projection_revision;
  RetainedProductDTO planning_collision_model;
  std::shared_ptr<const LogicalSceneSnapshotDTO> logical_scene;
  /// Only the Scene owner may request an in-place, fenced maintenance
  /// successor. This preserves the publisher already held by the privately
  /// prepared runtime; ordinary recovery still rejects a healthy target.
  std::optional<std::pair<ApplyId, ApplyGeneration>> maintenance_successor{};
  std::optional<ProjectionRevisionDTO> maintenance_predecessor{};

  [[nodiscard]] bool valid() const noexcept {
    return expected_execution_host_binding.valid() &&
           target_projection_revision.valid() &&
           planning_collision_model.product_kind ==
               RetainedProductKind::kPlanningCollisionModel &&
           !planning_collision_model.product_id.empty() &&
           !planning_collision_model.product_contract_id.empty() &&
           !planning_collision_model.product_contract_revision.empty() &&
           logical_scene != nullptr && logical_scene->locally_valid() &&
           logical_scene->revision ==
               target_projection_revision.scene_revision &&
           maintenance_successor.has_value() ==
               maintenance_predecessor.has_value() &&
           (!maintenance_successor.has_value() ||
            (maintenance_successor->first.nonzero() &&
             maintenance_successor->second.nonzero() &&
             maintenance_predecessor->valid() &&
             maintenance_predecessor->retained_bundle_id ==
                 target_projection_revision.retained_bundle_id &&
             maintenance_predecessor->graph_revision ==
                 target_projection_revision.graph_revision &&
             maintenance_predecessor->scene_revision.scene_id ==
                 target_projection_revision.scene_revision.scene_id));
  }

  friend bool operator==(const NativeProjectionRebuildDTO& lhs,
                         const NativeProjectionRebuildDTO& rhs) {
    return lhs.expected_execution_host_binding ==
               rhs.expected_execution_host_binding &&
           lhs.target_projection_revision == rhs.target_projection_revision &&
           lhs.planning_collision_model == rhs.planning_collision_model &&
           lhs.logical_scene != nullptr && rhs.logical_scene != nullptr &&
           *lhs.logical_scene == *rhs.logical_scene &&
           lhs.maintenance_successor == rhs.maintenance_successor &&
           lhs.maintenance_predecessor == rhs.maintenance_predecessor;
  }
};

enum class SceneUpdateStatusDTO {
  kGeometryChanged,
  kFreshnessOnly,
  kNoOp,
};

/// Immutable, non-durable logical-scene successor produced by the same
/// reducer and effective-policy projector used by Commit(). Candidate search
/// may project this value into a private collision world, but it cannot publish
/// it as scene truth or use it as evidence that a grasp/release occurred.
struct SceneCandidatePreviewDTO final {
  ContentDigest request_digest;
  ProjectionRevisionDTO prior_projection_revision;
  ProjectionRevisionDTO proposed_projection_revision;
  std::shared_ptr<const LogicalSceneSnapshotDTO> logical_scene;
  ResolvedSceneOperationDTO resolved_operation;
  CollisionPolicySnapshot effective_collision_policy;
  SceneUpdateStatusDTO update_status{SceneUpdateStatusDTO::kGeometryChanged};
  std::optional<ContentDigest> resolution_evidence_digest;

  [[nodiscard]] bool valid() const noexcept {
    return IsExactLowercaseSha256Digest(request_digest.value()) &&
           prior_projection_revision.valid() &&
           proposed_projection_revision.valid() && logical_scene &&
           logical_scene->locally_valid() &&
           logical_scene->revision ==
               proposed_projection_revision.scene_revision &&
           prior_projection_revision.retained_bundle_id ==
               proposed_projection_revision.retained_bundle_id &&
           prior_projection_revision.graph_revision ==
               proposed_projection_revision.graph_revision &&
           prior_projection_revision.scene_revision.scene_id ==
               proposed_projection_revision.scene_revision.scene_id &&
           effective_collision_policy.revision.revision_id != 0U &&
           !effective_collision_policy.revision.content_hash.empty() &&
           (!resolution_evidence_digest.has_value() ||
            IsExactLowercaseSha256Digest(
                resolution_evidence_digest->value()));
  }
};

[[nodiscard]] constexpr std::string_view to_string(SceneUpdateStatusDTO status) noexcept {
  switch (status) {
    case SceneUpdateStatusDTO::kGeometryChanged:
      return "geometry_changed";
    case SceneUpdateStatusDTO::kFreshnessOnly:
      return "freshness_only";
    case SceneUpdateStatusDTO::kNoOp:
      return "no_op";
  }
  return {};
}

enum class SceneProjectionCommitStatusDTO {
  kNotAttempted,
  kCommitted,
  kRejectedRollbackProven,
  kFailedProjectionUncertain,
};

[[nodiscard]] constexpr std::string_view to_string(SceneProjectionCommitStatusDTO status) noexcept {
  switch (status) {
    case SceneProjectionCommitStatusDTO::kNotAttempted:
      return "not_attempted";
    case SceneProjectionCommitStatusDTO::kCommitted:
      return "committed";
    case SceneProjectionCommitStatusDTO::kRejectedRollbackProven:
      return "rejected_rollback_proven";
    case SceneProjectionCommitStatusDTO::kFailedProjectionUncertain:
      return "failed_projection_uncertain";
  }
  return {};
}

enum class ProjectionCommitResultStateDTO {
  kAccepted,
  kCommitted,
  kRejectedRollbackProven,
  kFailedProjectionUncertain,
};

/// One native projection's exact acknowledgement or rollback evidence.
struct ProjectionCommitResultDTO final {
  std::optional<std::uint64_t> transaction_sequence;
  ProjectionRevisionDTO proposed_projection_revision;
  ProjectionCommitResultStateDTO result;
  std::optional<ProjectionRevisionDTO> acknowledged_projection_revision;
  std::optional<std::uint64_t> native_projection_generation;
  bool rollback_proven{};
  ProjectionHealthDTO resulting_health;
  std::optional<ErrorDTO> error;

  [[nodiscard]] bool presence_valid() const noexcept;
};

struct SceneCommitResultDTO final {
  RequestKey request_key;
  RequestReplayStatusDTO replay_status;
  bool success{};
  std::optional<ErrorDTO> error;
  std::optional<std::uint64_t> transaction_sequence;
  std::optional<ProjectionRevisionDTO> committed_projection_revision;
  SceneProjectionCommitStatusDTO projection_status;
  std::optional<SceneUpdateStatusDTO> update_status;

  [[nodiscard]] bool presence_valid() const noexcept;
};

struct SceneObjectStateDTO final {
  SceneResourceId scene_resource_id;
  bool exists{};
  bool attached{};
  std::optional<CarriedObjectAttachmentId> carried_object_attachment_id;
  std::optional<SceneObjectProviderEvidenceDTO> provider_evidence;
};

inline bool ProjectionCommitResultDTO::presence_valid() const noexcept {
  if (!proposed_projection_revision.valid() || !resulting_health.valid() ||
      (transaction_sequence.has_value() && *transaction_sequence == 0U) ||
      (acknowledged_projection_revision.has_value() &&
       !acknowledged_projection_revision->valid()) ||
      (native_projection_generation.has_value() && *native_projection_generation == 0U)) {
    return false;
  }
  switch (result) {
    case ProjectionCommitResultStateDTO::kAccepted:
      return !acknowledged_projection_revision.has_value() &&
             !rollback_proven && !error.has_value() &&
             resulting_health.state == ProjectionHealthState::kRebuilding;
    case ProjectionCommitResultStateDTO::kCommitted:
      return acknowledged_projection_revision.has_value() &&
             *acknowledged_projection_revision == proposed_projection_revision &&
             !rollback_proven && !error.has_value() &&
             resulting_health.healthy_for_target(proposed_projection_revision);
    case ProjectionCommitResultStateDTO::kRejectedRollbackProven:
      return rollback_proven && error.has_value();
    case ProjectionCommitResultStateDTO::kFailedProjectionUncertain:
      return !rollback_proven && error.has_value() &&
             (resulting_health.state == ProjectionHealthState::kDesynchronized ||
              resulting_health.state == ProjectionHealthState::kUnavailable);
  }
  return false;
}

inline bool SceneCommitResultDTO::presence_valid() const noexcept {
  if (success) {
    return IsAcceptedRequestReplayStatus(replay_status) && !error.has_value() &&
           transaction_sequence.has_value() && *transaction_sequence != 0U &&
           committed_projection_revision.has_value() && committed_projection_revision->valid() &&
           projection_status == SceneProjectionCommitStatusDTO::kCommitted &&
           update_status.has_value();
  }
  return error.has_value() && !transaction_sequence.has_value() &&
         !committed_projection_revision.has_value() && !update_status.has_value() &&
         projection_status != SceneProjectionCommitStatusDTO::kCommitted;
}

}  // namespace manyforge::core
