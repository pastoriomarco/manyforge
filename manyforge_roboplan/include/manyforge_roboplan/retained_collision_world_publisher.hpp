#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <manyforge_core/collision/i_collision_world_snapshot_publisher.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/logical_scene_snapshot.hpp>
#include <manyforge_roboplan/retained_collision_world_projector.hpp>

namespace manyforge::roboplan_backend {

/// Converts the latest logical scene into collision bodies and rules over one
/// retained model generation, and publishes the result atomically.
///
/// Scene ownership remains outside this class. A successful publish projects
/// the world (carried objects parented to their gripper body), resolves the
/// effective policy, prepares the runtime query indexes, and swaps one
/// immutable bundle. A failed projection leaves the prior publication intact.
/// Consumers always read the latest bundle.
///
/// With an occupancy map (OD-649) every world holds the map's body and its
/// source. The map's updates never pass through here: each query reads the
/// map itself, so a map update publishes nothing and leaves the world and
/// scene revisions unchanged.
class RetainedCollisionWorldPublisher final
    : public core::ICollisionWorldSnapshotPublisher {
public:
  using Clock = std::function<std::int64_t()>;

  [[nodiscard]] static core::Result<
      std::shared_ptr<RetainedCollisionWorldPublisher>>
  create(RetainedCollisionWorldProjector projector, std::string publisher_id,
         const core::LogicalSceneSnapshotDTO &initial_scene,
         std::int64_t observed_timestamp_ns, Clock clock,
         std::optional<core::OccupancyMapDeclaration> occupancy_map =
             std::nullopt);

  /// What a publish let go of (OD-649): superseded bundles no reader holds,
  /// the previous inventory's world and a refused candidate. Any of them may
  /// hold an occupancy map's source, whose last release wakes the host (an
  /// eventfd write), so none is released under the writer lock: the caller
  /// drops them once its own locks are released.
  struct Released final {
    std::vector<core::RuntimeCollisionQueryBundlePtr> bundles;
    std::vector<core::CollisionWorldSnapshotPtr> worlds;
  };

  /// Publishes and releases what it let go of before returning, after the
  /// writer lock: for a caller that holds no lock.
  [[nodiscard]] core::Result<core::CollisionWorldRevision>
  publish(const core::LogicalSceneSnapshotDTO &logical_scene,
          std::int64_t observed_timestamp_ns);
  /// Publishes and appends what it let go of to `released`, for a caller
  /// that holds its own lock.
  [[nodiscard]] core::Result<core::CollisionWorldRevision>
  publish(const core::LogicalSceneSnapshotDTO &logical_scene,
          std::int64_t observed_timestamp_ns, Released &released);

  /// Reserve one process-local collision-world revision for an immutable
  /// owner-private candidate. The candidate is not published, but consuming
  /// the revision keeps the shared collision-engine scene cache, keyed by
  /// publisher id and revision, free of two contents under one revision.
  [[nodiscard]] core::Result<std::uint64_t>
  reserve_private_collision_world_revision();

  /// OD-649: the map body of the worlds published from now on (a committed
  /// Load changed the cell's map). Returns the one it replaced, for the
  /// caller to release outside its locks.
  [[nodiscard]] std::optional<core::OccupancyMapDeclaration> set_occupancy_map(
      std::optional<core::OccupancyMapDeclaration> occupancy_map) noexcept;

  [[nodiscard]] const collision::ManyForgeCollisionEngine::SharedModelPtr &
  collision_shared_model() const noexcept {
    return projector_.shared_model();
  }

  [[nodiscard]] core::CollisionWorldSnapshotPtr snapshot() const override;
  [[nodiscard]] core::CollisionWorldRevision
  published_collision_world_revision() const override;
  [[nodiscard]] std::optional<core::CollisionPolicySnapshot>
  collision_policy_snapshot() const override;
  [[nodiscard]] core::CollisionWorldPolicySnapshotBundle
  collision_world_policy_snapshot_bundle() const override;
  [[nodiscard]] std::optional<core::CollisionWorldLeaseInventory>
  current_scene_snapshot_lease_inventory() const override;
  /// The latest inventory tagged with the lease id and the publisher clock.
  /// Nothing is retained here; the returned handles stay valid on their own.
  [[nodiscard]] std::optional<core::CollisionWorldLeaseInventory>
  retain_scene_snapshot_lease_inventory(
      core::ProjectionLeaseId projection_lease_id = core::ProjectionLeaseId{
          std::string{}}) override;
  [[nodiscard]] core::RuntimeCollisionQueryBundlePtr
  published_runtime_collision_query_bundle() const override;

private:
  RetainedCollisionWorldPublisher(
      RetainedCollisionWorldProjector projector, std::string publisher_id,
      Clock clock, std::optional<core::OccupancyMapDeclaration> occupancy_map);

  void swap_locked(core::RuntimeCollisionQueryBundlePtr next, Released &released);

  RetainedCollisionWorldProjector projector_;
  std::string publisher_id_;
  Clock clock_;
  std::optional<core::OccupancyMapDeclaration> occupancy_map_;  // writer_mutex_

  mutable std::mutex writer_mutex_;
  std::optional<core::CollisionWorldLeaseInventory> current_inventory_;
  std::uint64_t next_lease_id_ = 1U;
  std::uint64_t collision_world_revision_sequence_ = 0U;
  std::uint64_t policy_revision_id_ = 0U;
  std::string policy_content_hash_;

  std::atomic<core::RuntimeCollisionQueryBundlePtr> runtime_bundle_;
  /// Superseded bundles still referenced by a reader. Holding them here keeps
  /// their last-owner destruction on this NRT writer instead of a runtime
  /// monitor tick; entries no reader holds are dropped on the next publish.
  std::vector<core::RuntimeCollisionQueryBundlePtr> retired_runtime_bundles_;
};

}  // namespace manyforge::roboplan_backend
