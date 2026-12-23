#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <manyforge_core/collision/i_collision_world_snapshot_publisher.hpp>
#include <manyforge_core/ports/iplanner_scene_projection.hpp>
#include <manyforge_core/types/retained_product.hpp>
#include <manyforge_roboplan/host_error_report.hpp>
#include <manyforge_roboplan/retained_collision_world_publisher.hpp>
#include <manyforge_roboplan/retained_scene_frame_resolver.hpp>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend {

class CollisionBuildWake;
class OccupancyMaskAuthority;
class OccupancyMaskBuilder;

struct RetainedPlannerSceneProjectionConfig final {
  std::string publisher_id;
  std::size_t transaction_replay_capacity{256U};
  /// The cell's occupancy map (OD-649), when the cell has one: every world
  /// this projection publishes, scene candidates included, holds its body.
  /// A committed Load changes it (InstallOccupancyMap).
  std::optional<core::OccupancyMapDeclaration> occupancy_map;
};

/// What a committed Load binds a projection to of the cell's occupancy map
/// (OD-649).
struct ProjectionOccupancyMapBinding final {
  /// The map's body in every world; none without a map. Declared first, so
  /// the map's source goes after the authority below wherever a binding is
  /// released (the retirement proof at RunMaskPass).
  std::optional<core::OccupancyMapDeclaration> map;
  /// The cell's one mask duty, on its designated projection only (null on
  /// the others): the map's authority, and the mask builder the Load made
  /// for it at preparation (outside every lock; its refusal refused the
  /// Load). The builder is not thread-safe: only the designated
  /// projection's builder thread calls Build.
  std::shared_ptr<OccupancyMaskAuthority> mask_authority;
  std::shared_ptr<OccupancyMaskBuilder> mask_builder;
};

/// One exact host-owned native projection state machine.
///
/// The logical scene remains externally owned. This adapter accepts only
/// owner-normalized transactions: the owner validated and digested each
/// successor once, and this adapter applies its resolved delta to the exact
/// predecessor, trusting the proposed revision and digest. Scene changes
/// wake the off-RT collision builder immediately. Planning or validation
/// may refresh the same cache first. It also acts
/// as the stable publisher handle used by a runtime composition, so explicit
/// rebuild may replace the concrete publisher without leaving consumers
/// attached to a stale instance.
/// OD-470 (bh): the host's native projection health revision, one counter for
/// every projection participant of this process. It goes up by one whenever
/// a participant's health changes (its state, the identity it is healthy
/// for, or its error); the event stream's `state` carries it as
/// `staging_projection.health_revision`.
[[nodiscard]] std::uint64_t HostProjectionHealthRevision() noexcept;

class RetainedPlannerSceneProjection final
    : public core::IPlannerSceneProjection,
      public core::ICollisionWorldSnapshotPublisher {
public:
  using Clock = std::function<std::int64_t()>;

  ~RetainedPlannerSceneProjection() override;
  RetainedPlannerSceneProjection(const RetainedPlannerSceneProjection &) =
      delete;
  RetainedPlannerSceneProjection &
  operator=(const RetainedPlannerSceneProjection &) = delete;

  [[nodiscard]] static core::Result<
      std::shared_ptr<RetainedPlannerSceneProjection>>
  CreateInitialized(
      RetainedCollisionWorldProjector projector,
      core::RetainedProductDTO planning_collision_model,
      core::ProjectionExecutionHostBindingDTO execution_host_binding,
      core::LogicalSceneSnapshotDTO initial_scene,
      RetainedPlannerSceneProjectionConfig config, Clock clock,
      std::shared_ptr<const RetainedSceneFrameResolver> frame_resolver =
          nullptr);

  [[nodiscard]] static core::Result<
      std::shared_ptr<RetainedPlannerSceneProjection>>
  CreateUninitialized(
      RetainedCollisionWorldProjector projector,
      core::RetainedProductDTO planning_collision_model,
      core::ProjectionExecutionHostBindingDTO execution_host_binding,
      RetainedPlannerSceneProjectionConfig config, Clock clock,
      std::shared_ptr<const RetainedSceneFrameResolver> frame_resolver =
          nullptr);

  /// Install the direct-provider resolver assembled by the exact active
  /// physical composition. The caller performs this once while command
  /// admission is closed, after candidate participants are installed.
  /// OD-649, the irrevocable install of a committed Load, under its locks
  /// (the registry checked every projection's identity first): in memory
  /// only, no build, no publication, no syscall, no final release. A changed
  /// map declaration reaches the next world the builder publishes (one new
  /// world revision); an unchanged one publishes nothing. The designated
  /// projection samples the authority's incarnation here (the control's
  /// Install precedes it) and tags every world it publishes under this
  /// binding with it; with a new duty or incarnation its current world's
  /// mask is staged too, submitted by its builder outside every lock.
  /// Returns what it replaced (and a world whose mask it no longer
  /// submits), to be released after the locks.
  struct ReplacedOccupancyMapBinding final {
    ProjectionOccupancyMapBinding binding;
    core::CollisionWorldSnapshotPtr unsubmitted_world;
  };
  [[nodiscard]] ReplacedOccupancyMapBinding InstallOccupancyMap(
      ProjectionOccupancyMapBinding binding) noexcept;
  /// After the commit locks: wakes the builder for the installed binding.
  void AfterOccupancyMapInstall() noexcept;
  /// What a map's mask request wakes (OccupancyMaskAuthority::Designate).
  [[nodiscard]] const std::shared_ptr<CollisionBuildWake> &collision_build_wake() const noexcept {
    return build_wake_;
  }
  /// The projector a Load makes this projection's mask builder from, at
  /// preparation (OccupancyMaskBuilder); fixed for the projection's life.
  [[nodiscard]] const RetainedCollisionWorldProjector &collision_world_projector() const noexcept {
    return projector_;
  }
  [[nodiscard]] core::Result<void> InstallActiveFrameResolver(
      const core::ProjectionRevisionDTO &expected_active_revision,
      std::shared_ptr<const RetainedSceneFrameResolver> frame_resolver);

  [[nodiscard]] core::ProjectionCommitResultDTO
  ApplyTransaction(const core::SceneTransactionDTO &transaction) override;
  [[nodiscard]] core::Result<core::CollisionWorldLeaseInventory>
  RetainProjection(const core::ProjectionRevisionDTO &projection_revision,
                   core::ProjectionLeaseId projection_lease_id) override;
  [[nodiscard]] core::Result<core::CollisionWorldLeaseInventory>
  RetainCurrentProjection(core::ProjectionLeaseId projection_lease_id) override;

  void ReleaseProjection(
      const core::ProjectionLeaseId &projection_lease_id) override;
  [[nodiscard]] core::ProjectionHealthDTO ProjectionHealth() const override;
  [[nodiscard]] core::ProjectionCommitResultDTO
  RebuildProjection(const core::NativeProjectionRebuildDTO &request) override;
  [[nodiscard]] core::NativeProjectionBootstrapRebuildResultDTO
  RebuildBootstrapProjection(
      const core::NativeProjectionBootstrapRebuildDTO &request) override;
  [[nodiscard]] core::NativeProjectionBootstrapStatusDTO
  BootstrapProjectionStatus(const core::NativeProjectionBootstrapStatusQueryDTO
                                &query) const override;
  [[nodiscard]] core::Result<core::SceneFrameResolutionReceiptDTO>
  ResolveSceneFrame(
      const core::SceneFrameResolutionQueryDTO &query) const override;
  [[nodiscard]] core::Result<core::SceneFrameResolutionReceiptDTO>
  ResolveCandidateSceneFrame(
      const core::CandidateSceneFrameResolutionQueryDTO &query) const override;
  [[nodiscard]] core::Result<core::CollisionWorldLeaseInventory>
  ProjectSceneCandidate(
      const core::SceneCandidatePreviewDTO &candidate,
      const core::ProjectionLeaseBindingDTO &predecessor_binding,
      core::ProjectionLeaseId candidate_lease_id) const override;
  [[nodiscard]] core::Result<core::CollisionPolicySnapshot>
  ProjectEffectiveCollisionPolicy(
      const core::LogicalSceneSnapshotDTO &logical_scene,
      std::uint64_t effective_policy_revision_id) const override;
  /// Health plus CommitCandidatePolicy; the owner's candidate is not read.
  [[nodiscard]] core::Result<core::SceneCommitPreflightDTO> CommitPreflight(
      const core::ProjectionRevisionDTO &selected_revision,
      const core::SceneTransactionDTO *transaction,
      const core::LogicalSceneSnapshotDTO *candidate) const override;
  /// The effective policy of the owner's validated successor, rebuilt from
  /// this projection's predecessor and the transaction's resolved delta.
  /// Absent unless the projection is healthy at the exact predecessor.
  [[nodiscard]] std::optional<core::Result<core::CollisionPolicySnapshot>>
  CommitCandidatePolicy(const core::SceneTransactionDTO &transaction) const;

  [[nodiscard]] std::shared_ptr<const core::LogicalSceneSnapshotDTO>
  logical_snapshot() const;
  [[nodiscard]] collision::ManyForgeCollisionEngine::SharedModelPtr
  collision_shared_model() const;

  [[nodiscard]] core::CollisionWorldSnapshotPtr snapshot() const override;
  [[nodiscard]] core::CollisionWorldRevision
  published_collision_world_revision() const override;
  [[nodiscard]] std::optional<core::CollisionPolicySnapshot>
  collision_policy_snapshot() const override;
  [[nodiscard]] core::CollisionWorldPolicySnapshotBundle
  collision_world_policy_snapshot_bundle() const override;
  [[nodiscard]] std::optional<core::CollisionWorldLeaseInventory>
  current_scene_snapshot_lease_inventory() const override;
  [[nodiscard]] std::optional<core::CollisionWorldLeaseInventory>
  retain_scene_snapshot_lease_inventory(
      core::ProjectionLeaseId projection_lease_id = core::ProjectionLeaseId{
          std::string{}}) override;
  void release_scene_snapshot_lease_inventory(
      const core::ProjectionLeaseId &projection_lease_id) override;
  [[nodiscard]] core::CollisionWorldLeaseRetentionStats
  scene_snapshot_lease_retention_stats() const override;
  [[nodiscard]] core::RuntimeCollisionQueryBundlePtr
  published_runtime_collision_query_bundle() const override;

private:
  struct TransactionRecord final {
    core::SceneTransactionDTO transaction;
    core::ProjectionCommitResultDTO result;
  };

  struct BootstrapRecord final {
    core::BootstrapId bootstrap_id;
    core::BootstrapGeneration bootstrap_generation;
    core::ProjectionRevisionDTO target;
  };

  enum class RebuildConstructionContext {
    kOrdinary,
    kBootstrap,
  };

  [[nodiscard]] std::shared_ptr<const core::LogicalSceneSnapshotDTO>
  RetainedScene(const core::ProjectionLeaseBindingDTO &binding) const;

  /// Bounds the projection leases held for local and remote planners; a
  /// leaked lease cannot grow memory without limit.
  static constexpr std::size_t kMaxRetainedProjectionLeases = 64U;

  RetainedPlannerSceneProjection(
      RetainedCollisionWorldProjector projector,
      core::RetainedProductDTO planning_collision_model,
      core::ProjectionExecutionHostBindingDTO execution_host_binding,
      RetainedPlannerSceneProjectionConfig config, Clock clock,
      std::shared_ptr<const RetainedSceneFrameResolver> frame_resolver);

  class HealthPublishingMutex;
  /// Prepare immutable mesh resources unlocked. Only publish a still-current
  /// scene under the projection lock. Failure desynchronizes the projection.
  void BuildCollisionWorldLocked(std::unique_lock<HealthPublishingMutex> &lock,
                                 bool on_builder = false);
  /// NRT consumer entry: bring the collision world up to date before use.
  void RefreshCollisionWorld() const;
  void WakeCollisionBuilder() noexcept;
  void RunCollisionWorldBuilds();
  /// The builder's mask pass, outside every lock (OD-649).
  void RunMaskPass();

  [[nodiscard]] core::Result<std::shared_ptr<RetainedCollisionWorldPublisher>>
  BuildPublisher(const RetainedCollisionWorldProjector &projector,
                 const core::LogicalSceneSnapshotDTO &snapshot) const;
  [[nodiscard]] core::ProjectionCommitResultDTO
  RollbackProven(std::optional<std::uint64_t> transaction_sequence,
                 const core::ProjectionRevisionDTO &proposed,
                 core::ErrorDTO error);
  [[nodiscard]] core::ProjectionCommitResultDTO
  Desynchronize(std::optional<std::uint64_t> transaction_sequence,
                const core::ProjectionRevisionDTO &proposed,
                core::ErrorDTO error);
  [[nodiscard]] bool
  HealthyAt(const core::ProjectionRevisionDTO &revision) const noexcept;
  [[nodiscard]] core::Result<core::CollisionWorldLeaseInventory>
  RetainProjectionLocked(const core::ProjectionRevisionDTO &revision,
                         core::ProjectionLeaseId lease_id);
  [[nodiscard]] core::ProjectionCommitResultDTO
  RebuildProjectionLocked(
      const core::NativeProjectionRebuildDTO &request,
      RebuildConstructionContext construction_context,
      std::unique_lock<HealthPublishingMutex> &lock);

  RetainedCollisionWorldProjector projector_;
  core::RetainedProductDTO planning_collision_model_;
  std::shared_ptr<const RetainedSceneFrameResolver> frame_resolver_;
  core::ProjectionExecutionHostBindingDTO execution_host_binding_;
  RetainedPlannerSceneProjectionConfig config_;
  Clock clock_;
  // BuildPublisher is called during construction or under mutex_. Each
  // concrete publisher restarts its revision sequence, so it must also have
  // a distinct identity within this projection lifetime.
  mutable std::uint64_t next_publisher_incarnation_{1U};

  /// The projection's lock. A health change noted under it
  /// (NoteHealthLocked) is published when it is released: the host's
  /// projection health revision goes up by one and the change signal is
  /// raised, never under this lock. A projection that lost its
  /// world is one condition in History (reported there too) until it is
  /// healthy again or gone.
  class HealthPublishingMutex final {
   public:
    explicit HealthPublishingMutex(const std::string &condition) : condition_(condition) {}
    HealthPublishingMutex(const HealthPublishingMutex &) = delete;
    HealthPublishingMutex &operator=(const HealthPublishingMutex &) = delete;
    void lock() { mutex_.lock(); }
    [[nodiscard]] bool try_lock() { return mutex_.try_lock(); }
    void unlock() noexcept;
    /// Under the lock.
    void NoteHealthChanged() noexcept { health_changed_ = true; }
    void NoteWorldLost(core::ErrorDTO error) noexcept {
      lost_ = std::move(error);
      healthy_ = false;
    }
    void NoteHealthy() noexcept {
      lost_.reset();
      healthy_ = lost_reported_;
    }

   private:
    HostCondition condition_;
    std::mutex mutex_;
    // Under `mutex_`, taken by unlock().
    bool health_changed_{false};
    std::optional<core::ErrorDTO> lost_;
    bool healthy_{false};
    bool lost_reported_{false};
  };
  /// Under mutex_: notes a change of `health_`'s state, the identity it is
  /// healthy for or its error, against `before`.
  void NoteHealthLocked(const core::ProjectionHealthDTO &before) const noexcept;

  mutable HealthPublishingMutex mutex_;
  core::ProjectionHealthDTO health_;
  std::shared_ptr<const core::LogicalSceneSnapshotDTO> logical_snapshot_;
  std::map<std::uint64_t, TransactionRecord> transaction_records_;
  std::optional<BootstrapRecord> bootstrap_record_;
  std::optional<core::NativeProjectionRebuildDTO> maintenance_successor_;
  /// Retained inventories by lease id: the exact scene and world a planner
  /// started from. Their handles stay valid across later publications.
  std::map<core::ProjectionLeaseId, core::CollisionWorldLeaseInventory>
      retained_lease_publishers_;
  std::deque<core::ProjectionLeaseId> retained_lease_order_;
  std::atomic<std::shared_ptr<RetainedCollisionWorldPublisher>>
      active_publisher_;
  /// Change notification only: commits advance scene_change_ and a build
  /// records the change it covered in built_change_. Never a precondition.
  std::atomic<std::uint64_t> scene_change_{0U};
  std::atomic<std::uint64_t> built_change_{0U};
  /// The builder's wake word; shared with a map's mask request (OD-649).
  const std::shared_ptr<CollisionBuildWake> build_wake_;
  /// OD-649, under mutex_: the installed mask duty (its map's source is
  /// `config_.occupancy_map`'s, declared before it, so released after it),
  /// the incarnation its install sampled, the world (with that incarnation)
  /// whose mask is not submitted yet, and what a map change replaced (the
  /// publisher's declaration and the worlds holding the old source), dropped
  /// by the builder outside the lock.
  ProjectionOccupancyMapBinding mask_binding_;
  struct MaskWork final {
    core::CollisionWorldSnapshotPtr world;
    std::uint64_t incarnation{};
  };
  std::optional<MaskWork> mask_work_;
  std::uint64_t mask_incarnation_{};
  bool occupancy_map_changed_{false};
  std::vector<core::OccupancyMapDeclaration> retired_occupancy_maps_;
  /// What publications let go of, and publishers this projection dropped
  /// (a desynchronization or rebuild), under `mutex_`: any of them may hold
  /// an occupancy map's source, whose last release wakes the host (an
  /// eventfd write). The builder releases them outside every lock on its
  /// next pass (every path that fills them wakes it).
  RetainedCollisionWorldPublisher::Released released_;
  std::vector<std::shared_ptr<RetainedCollisionWorldPublisher>> retired_publishers_;
  std::atomic<bool> stopping_{false};
  /// Off-real-time builder woken by scene changes. Declared last so it
  /// starts after, and is joined before, every member it touches.
  std::thread build_worker_;
};

} // namespace manyforge::roboplan_backend
