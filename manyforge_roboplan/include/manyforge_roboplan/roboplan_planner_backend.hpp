#pragma once

#include <manyforge_core/ports/iplanner_backend.hpp>
#include <manyforge_roboplan/host_error_report.hpp>
#include <manyforge_roboplan/roboplan_candidate_computer.hpp>
#include <manyforge_roboplan/roboplan_occupancy_map.hpp>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend {

struct RoboPlanWorkerModelDTO;

struct RoboPlanCandidateProjectionDTO final {
  core::ProjectionLeaseBindingDTO projection_binding;
  core::CollisionWorldSnapshotPtr world;
  std::shared_ptr<const core::CollisionPolicySnapshot> policy;
  /// Planning-only allowance for the pairs of the policy's contact rules
  /// that have an end window. Set for a plan request, not for IK.
  /// Coordinator and runtime contact constraints remain authoritative.
  bool end_contact_pairs_allowed{};
  /// The Kernel's clearance margins for this operation. They do not change
  /// the selected worker generation; they are sent with each plan request.
  std::shared_ptr<const core::CollisionClearanceMargins> clearance_margins{};
};

/// What restoring an occupancy map offer under the projection lock leaves for
/// after it (OD-649): the map reference the restore used and the inner
/// client's offer it displaced or last observed (either may be the last
/// reference of a map), released there so no descriptor closes under the
/// lock, and what to report there: a refusal, or the end of an earlier one.
struct OccupancyMapRestore final {
  std::shared_ptr<const RoboPlanOccupancyMap> held;
  std::shared_ptr<const void> displaced;
  std::optional<core::ErrorDTO> refusal;
  bool refusal_ended{false};
  /// The client's condition "this planner refuses the occupancy map"; set
  /// with either of the two above.
  std::shared_ptr<HostCondition> condition;
};

/// Private candidate-computation transport used by the addressed planner
/// adapter. The production implementation is a supervised worker process;
/// focused tests may provide an in-memory implementation. No public caller can
/// select a model, generated group, or worker through this surface.
class IRoboPlanCandidateClient {
 public:
  virtual ~IRoboPlanCandidateClient() = default;

  [[nodiscard]] virtual const RoboPlanCandidateBindingDTO& binding() const noexcept = 0;

  // `stop` cancels this request only (IPlannerBackend). A stop requested
  // before the client registers the request still cancels it.
  [[nodiscard]] virtual core::Result<core::TrajectoryDTO> compute(
      const RoboPlanCandidateRequestDTO& request, std::stop_token stop) = 0;

  // Optional preview and join evidence from the worker on this request, and
  // the revision of the occupancy map the worker planned with (absent: none,
  // or no answer from the worker).
  [[nodiscard]] virtual core::Result<core::TrajectoryDTO> compute_with_target(
      const RoboPlanCandidateRequestDTO& request, std::stop_token stop,
      std::optional<core::ControlledStateDTO>* target,
      std::optional<core::BlendSplitDTO>* blend_split = nullptr,
      std::optional<std::uint64_t>* occupancy_map_revision = nullptr) {
    if (target) target->reset();
    if (blend_split) blend_split->reset();
    if (occupancy_map_revision) occupancy_map_revision->reset();
    if (request.collision_mode == core::PlannerCollisionMode::kDiagnosticDisabled)
      return core::Result<core::TrajectoryDTO>::Err(core::MakeError(
          core::ErrorCode::kUnsupportedCapability, core::ErrorReason::diagnostic_planning_unavailable,
          link::ErrorDetailsCartesianPathT{}));
    return compute(request, std::move(stop));
  }

  // `occupancy_map_revision`: the revision of the occupancy map the worker
  // solved against (absent: none, or no answer from the worker).
  [[nodiscard]] virtual core::Result<std::vector<double>> solve_ik(
      const core::Pose3DTO& goal, const core::ResolvedFrameDTO& base_frame,
      const core::ResolvedFrameDTO& tcp_frame, const core::ControlledStateDTO& seed_state,
      double timeout_s, std::stop_token stop,
      std::optional<std::uint64_t>* occupancy_map_revision = nullptr) = 0;

  [[nodiscard]] virtual core::Result<std::vector<double>> solve_ik_diagnostic(
      const core::Pose3DTO&, const core::ResolvedFrameDTO&,
      const core::ResolvedFrameDTO&, const core::ControlledStateDTO&, double,
      const std::optional<core::TolerancesDTO>&, std::stop_token) {
    return core::Result<std::vector<double>>::Err(core::MakeError(
        core::ErrorCode::kUnsupportedCapability, core::ErrorReason::diagnostic_ik_unavailable,
        link::ErrorDetailsCartesianPathT{}));
  }

  /// True only for production clients whose worker scene is selected from the
  /// exact Kernel-retained projection before planning or IK.
  [[nodiscard]] virtual bool requires_retained_projection() const noexcept { return false; }

  /// Select one immutable retained projection. Fixed-model test clients keep
  /// this no-op; a client reporting `true` above must replace its worker
  /// generation whenever the selected identity changes.
  [[nodiscard]] virtual core::Result<void> select_retained_projection(
      const RoboPlanCandidateProjectionDTO&) {
    return core::Result<void>::Ok();
  }

  /// Replace the cell planning model a retained-projection worker is built
  /// from. The worker is retired and the projection selection cleared, so no
  /// later request can plan before its exact projection is reselected against
  /// the replacement model. Fixed-model clients have no replaceable model.
  /// `retired`, an empty holder, receives the occupancy map offer the
  /// replacement retired (possibly a map's last reference), for the caller
  /// to release after its lock (OD-649).
  [[nodiscard]] virtual core::Result<void> replace_retained_model(
      const RoboPlanWorkerModelDTO& model, std::shared_ptr<const void>& retired);

  /// Offer the newest occupancy map (null: the cell has none), OD-649, in
  /// the owner's `order`: an offer not later than the newest is dropped.
  /// Never waits for a plan: the worker prepares the map beside its planning
  /// and swaps it into its scene before the next request it starts, never
  /// during one. No request plans with a map of an earlier generation than
  /// the newest offer's. An enforced plan or IK answered by the worker
  /// reports the revision of the map it used, when its scene had one. A map
  /// larger than the client's configured bound is refused: the previous
  /// offer of its generation stays, or, for a later generation, none.
  /// Fixed test clients plan without a map.
  [[nodiscard]] virtual core::Result<void> offer_occupancy_map(
      std::shared_ptr<const RoboPlanOccupancyMap>, RoboPlanOccupancyMapOrder) {
    return core::Result<void>::Ok();
  }

  /// Called by RoboPlanPlannerBackend before each enforced Plan and IK, with
  /// no lock held (before the projection lock): work that must not run under
  /// it, such as preparing and offering the cell's occupancy map. Its time
  /// counts against the request's setup. Returns the occupancy map binding
  /// generation the offer was prepared for (OD-649). Fixed test clients do
  /// nothing and return 0.
  virtual std::uint64_t before_request() { return 0U; }

  /// The installed occupancy map binding generation, read from memory only
  /// (OD-649). The backend reads it at admission, under its projection lock:
  /// admission is the ordering point with a Load's binding. Fixed test
  /// clients return 0.
  [[nodiscard]] virtual std::uint64_t installed_occupancy_map_generation() const noexcept {
    return 0U;
  }

  /// Called by RoboPlanPlannerBackend at admission, under its projection
  /// lock (which every model replacement takes), after any re-preparation:
  /// when a model replacement retired the worker's offer since it was last
  /// taken, restores the latest prepared map in its place
  /// (restore_retired_occupancy_map), in memory: no encoding, no I/O, no
  /// logging. The backend releases what it returns, and logs its refusal,
  /// after the lock (OD-649). Fixed test clients do nothing.
  [[nodiscard]] virtual OccupancyMapRestore restore_occupancy_map_offer() { return {}; }

  /// The inner side of restore_occupancy_map_offer: publishes `map` with
  /// `order` as the newest offer, in the client's one serialized publication
  /// step (shared with every offer), when the newest is
  /// earlier in the order (live or retired) or is the retired offer of the
  /// same order; an equal or later live offer is left alone. True when `map`
  /// or a later offer ended up live (the newest, not retired). Nothing is
  /// sent: the worker's initialization or the next request's normal delivery
  /// takes it. Refused, as offer_occupancy_map, above the client's bound.
  /// `displaced` receives the newest offer the step saw (replaced or left
  /// alone), the only reference it releases: the caller releases it after
  /// its lock. Never
  /// releases the last reference of `map`. Fixed test clients do nothing.
  [[nodiscard]] virtual core::Result<bool> restore_retired_occupancy_map(
      const std::shared_ptr<const RoboPlanOccupancyMap> &, RoboPlanOccupancyMapOrder,
      std::shared_ptr<const void> & /*displaced*/) {
    return core::Result<bool>::Ok(false);
  }

  /// Replace the planner settings (seed, collision-check step; cell context)
  /// a retained-projection worker is started with. A worker started with
  /// other settings is retired; the next request starts one with these.
  /// Fixed test clients keep their own.
  [[nodiscard]] virtual core::Result<void> replace_retained_settings(
      const RoboPlanCandidateComputerConfig&) {
    return core::Result<void>::Ok();
  }
};

struct RoboPlanPlannerBackendConfig final {
  /// Used only when IkRequestDTO::timeout_s is <= 0.
  double default_single_shot_ik_timeout_s{0.05};
};

/// Resource-addressed IPlannerBackend adapter for RoboPlan 0.8.
///
/// This boundary validates the complete Kernel-issued participant/projection
/// identity, strips it to the exact private candidate contract, and restores
/// only portable resources and frame identities in the result. Native
/// planning runs behind IRoboPlanCandidateClient: a call's stop is answered
/// cooperatively by the worker, which the client ends only when it does not
/// answer.
class RoboPlanPlannerBackend final : public core::IPlannerBackend {
 public:
  RoboPlanPlannerBackend(core::ProjectionLeaseBindingDTO projection_binding,
                         RoboPlanCandidateBindingDTO candidate_binding,
                         std::unique_ptr<IRoboPlanCandidateClient> candidate_client,
                         RoboPlanPlannerBackendConfig config = {});

  RoboPlanPlannerBackend(const RoboPlanPlannerBackend&) = delete;
  RoboPlanPlannerBackend& operator=(const RoboPlanPlannerBackend&) = delete;

  [[nodiscard]] core::PlanResultDTO plan(const core::PlanRequestDTO& request,
                                         std::stop_token stop) override;
  [[nodiscard]] core::IkResultDTO solve_ik(const core::IkRequestDTO& request,
                                           std::stop_token stop) override;

  /// Construction-time structural/scene-lineage anchor. Individual planning
  /// calls carry their own exact current projection lease; the adapter must
  /// not freeze the logical-scene revision at process startup.
  [[nodiscard]] core::ProjectionLeaseBindingDTO projection_binding() const {
    std::shared_lock lock(projection_mutex_);
    return projection_binding_;
  }

  /// Re-anchor an unchanged planner/controller to the candidate Scene product
  /// under the Manager's Apply fence. An in-flight plan/IK query finishes on
  /// its predecessor lease before the new lease becomes visible.
  [[nodiscard]] core::Result<void> RebindProjection(
      const core::ProjectionLeaseBindingDTO& expected_predecessor,
      core::ProjectionLeaseBindingDTO candidate);

  /// Replace the cell planning model of this unchanged planner under the
  /// Manager's Apply fence, when a retained controller's candidate product
  /// carries another cell planning model. An in-flight plan/IK query finishes
  /// on its predecessor model before the replacement becomes visible.
  [[nodiscard]] core::Result<void> ReplaceRetainedModel(
      const RoboPlanWorkerModelDTO& model);

  /// Replace the planner settings of this unchanged planner under the
  /// Manager's Apply fence (they are cell context: a retained component
  /// takes the candidate's). An in-flight query finishes on the old ones.
  [[nodiscard]] core::Result<void> ReplaceRetainedSettings(
      const RoboPlanCandidateComputerConfig& settings);

  /// Offer the cell's newest occupancy map to this planner's worker. Called
  /// from the map's publisher; never waits for a plan or for the Apply fence
  /// (the client is never replaced while this backend lives).
  [[nodiscard]] core::Result<void> OfferOccupancyMap(
      std::shared_ptr<const RoboPlanOccupancyMap> map, const RoboPlanOccupancyMapOrder order) {
    return candidate_client_->offer_occupancy_map(std::move(map), order);
  }

  [[nodiscard]] const RoboPlanCandidateBindingDTO& candidate_binding() const noexcept {
    return candidate_binding_;
  }

 private:
  /// OD-649: admission against the installed occupancy map binding
  /// (projection lock held; left only to prepare a newer binding, once) and
  /// against a model replacement since the preparation (restored under it;
  /// the caller releases the result, and logs its refusal, after the lock).
  friend struct RoboPlanPlannerBackendTestAccess;
  [[nodiscard]] OccupancyMapRestore admit_occupancy_map(std::uint64_t prepared,
                           std::unique_lock<std::shared_mutex> &projection_lock);
  mutable std::shared_mutex projection_mutex_;
  core::ProjectionLeaseBindingDTO projection_binding_;
  RoboPlanCandidateBindingDTO candidate_binding_;
  std::unique_ptr<IRoboPlanCandidateClient> candidate_client_;
  RoboPlanPlannerBackendConfig config_;
};

}  // namespace manyforge::roboplan_backend
