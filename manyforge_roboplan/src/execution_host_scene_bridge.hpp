#pragma once

#include <manyforge_core/types/error_code.hpp>
#include <exception>
#include "execution_host_config.hpp"
#include <manyforge_core/ports/iscene_authority.hpp>
#include <manyforge_core/ports/iscene_candidate_preview.hpp>
#include <manyforge_core/ports/iplanning_scene_synchronizer.hpp>
#include <manyforge_core/collision/i_collision_world_snapshot_publisher.hpp>
#include <stop_token>
#include <manyforge_core/ports/iplanner_scene_projection.hpp>

namespace manyforge::roboplan_backend::host_detail {

struct ManagerSceneRead final {
  core::ProjectionRevisionDTO projection_revision;
  std::shared_ptr<const core::LogicalSceneSnapshotDTO> logical_scene;
};

/// Process-local adapter to the sole Manager-owned logical-scene reducer.
/// It carries exact owner DTOs over the existing same-user command socket and
/// stores no scene, replay, or projection authority of its own.
class ManagerSceneAuthorityProxy final : public core::ISceneAuthority,
                                         public core::ISceneCandidatePreview {
public:
  /// `attached_object_limits`: the installed bundle's limits, the table the
  /// Scene owner's Commit applies (OD-541 (4)).
  ManagerSceneAuthorityProxy(
      std::filesystem::path manager_run_root,
      std::shared_ptr<core::IPlannerSceneProjection> projection,
      std::vector<core::CarriedObjectTargetLimitDTO> attached_object_limits);

  [[nodiscard]] core::SceneCommitResultDTO
  Commit(const core::SceneTransactionRequestDTO &request) override;

  [[nodiscard]] core::Result<core::SceneCandidatePreviewDTO>
  PreviewResolvedSceneCandidate(
      const core::ResolvedSceneCandidatePreviewRequestDTO &request,
      const core::CollisionWorldLeaseInventory &predecessor) const override;

  [[nodiscard]] core::ProjectionRevisionDTO
  CurrentProjectionRevision() const override;

  [[nodiscard]] core::ProjectionRevisionDTO
  CurrentProjectionRevision(const std::stop_token stop_token) const;

  [[nodiscard]] std::shared_ptr<const core::LogicalSceneSnapshotDTO>
  LogicalSnapshot() const override;

  [[nodiscard]] std::vector<core::SceneObjectSnapshotDTO>
  GetSceneObjects() const override;

  [[nodiscard]] core::SceneObjectStateDTO GetObjectState(
      const core::SceneResourceId &scene_resource_id) const override;

  [[nodiscard]] core::Result<core::Pose3DTO>
  GetObjectPose(const core::SceneResourceId &scene_resource_id) const override;

  [[nodiscard]] ManagerSceneRead
  Read(const std::stop_token stop_token = {}) const;

private:
  std::filesystem::path manager_run_root_;
  std::shared_ptr<core::IPlannerSceneProjection> projection_;
  std::vector<core::CarriedObjectTargetLimitDTO> attached_object_limits_;
};

/// Process-local, non-authoritative join from fresh planning admission to the
/// Manager-owned observation policy. It retains no pose or scene truth: every
/// call asks Manager to latch and waits for the native projection to include
/// that revision before the consumer retains its exact planning snapshot.
class ManagerPlanningSceneSynchronizer final
    : public core::IPlanningSceneSynchronizer {
public:
  ManagerPlanningSceneSynchronizer(
      std::filesystem::path manager_run_root,
      core::RetainedBundleId retained_bundle_id,
      core::GraphRevision graph_revision,
      const core::ActiveBundlePublicationGeneration publication_generation,
      std::shared_ptr<core::ICollisionWorldSnapshotPublisher>
          collision_publisher);

  [[nodiscard]] core::Result<core::ProjectionRevisionDTO>
  SynchronizeBeforePlanning(std::span<const core::SceneResourceId> between_nodes_resources = {}) override;

private:
  [[nodiscard]] core::Result<core::ProjectionRevisionDTO>
  Latch(std::span<const core::SceneResourceId> between_nodes_resources);

  /// The scene synchronization refusal `code` with `reason` and, when the
  /// Manager exchange raised one (`caught`, null: none), the failure that
  /// caused it typed: a validator's problem, a peer's error as the cause, or
  /// any other exception's text as outside text.
  [[nodiscard]] core::Result<core::ProjectionRevisionDTO>
  Failure(std::string code, core::ErrorReason reason, const std::exception *caught) const;

  [[nodiscard]] CanonicalValue RuntimeIdentityValue() const;

  std::filesystem::path manager_run_root_;
  core::RetainedBundleId retained_bundle_id_;
  core::GraphRevision graph_revision_;
  core::ActiveBundlePublicationGeneration publication_generation_;
  std::shared_ptr<core::ICollisionWorldSnapshotPublisher> collision_publisher_;
};
} // namespace manyforge::roboplan_backend::host_detail
