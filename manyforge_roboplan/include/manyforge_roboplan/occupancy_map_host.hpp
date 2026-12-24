#pragma once

#include <manyforge_core/types/error_code.hpp>
#include <manyforge_occupancy_map/occupancy_map.hpp>
#include <manyforge_roboplan/host_error_report.hpp>
#include <manyforge_roboplan/occupancy_map_collision_source.hpp>
#include <manyforge_roboplan/occupancy_map_control.hpp>
#include <manyforge_roboplan/occupancy_mask_authority.hpp>
#include <manyforge_roboplan/roboplan_occupancy_map.hpp>
#include <manyforge_roboplan/roboplan_planner_backend.hpp>

#include <atomic>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>

namespace manyforge::roboplan_backend {

/// The host's seams with the cell's occupancy map (OD-649) that need no ROS:
/// the bundle carried with a map control and the planner's encoding.

/// The host's side of one map control, made once with the control and
/// carried wherever the control is: the control, its mask authority and the
/// collision world's source owner. A full Load makes a new one (with a new
/// adapter); only an exact view refresh keeps it.
class PlannerOccupancyMapFeed;

struct OccupancyMapHost final {
  /// The map component (the world's body `occupancy/<component_id>`).
  core::ControllableComponentId component_id;
  std::shared_ptr<IOccupancyMapControl> control;
  std::shared_ptr<OccupancyMaskAuthority> mask;
  std::shared_ptr<OccupancyMapCollisionSourceOwner> source;
  /// The map's one encoding for every planner of the cell.
  std::shared_ptr<PlannerOccupancyMapFeed> planner;
};

/// The host's one retiring-map hold (OD-649): what of a retired map must
/// outlive its composition until the map's collision source has no holder
/// left, so that the control's final release (its adapter's join) runs on
/// the host's owner thread. Only these two: the OccupancyMapHost itself (its
/// mask authority and planner feed, which hold the control or the source)
/// goes with the composition, so the hold never holds the source it waits
/// for. The host keeps at most one (see the commit's preflight).
struct RetiringOccupancyMap final {
  std::shared_ptr<OccupancyMapCollisionSourceOwner> source;
  std::shared_ptr<IOccupancyMapControl> control;
};

/// Configuration time (with the control's adapter): registers the map's
/// request and makes the source owner (`on_released` as there) and the
/// planner feed. Refused, before any of it is made (so the Load is refused
/// before any effect and the predecessor stays active):
/// `occupancy_map_planner_bound_exceeded` when the map's own bound (from its
/// node limit, with its frame name) is above the planner client's
/// (kDefaultPlannerOccupancyMapBytes, the bound the host's clients use),
/// checked here, once, so no offer is ever refused for its size; and the
/// planner's initial encoding's own error (EncodeEmptyOccupancyMapForPlanner).
[[nodiscard]] core::Result<std::shared_ptr<OccupancyMapHost>> MakeOccupancyMapHost(
    core::ControllableComponentId component_id, std::shared_ptr<IOccupancyMapControl> control,
    OccupancyMaskAuthority::Ports ports,
    std::function<void()> on_released);

/// The map's current revision, encoded for the planner's workers.
struct PlannerOccupancyMap final {
  std::uint64_t incarnation{};
  std::uint64_t revision{};
  std::shared_ptr<const RoboPlanOccupancyMap> map;
};

/// Encodes a view of the control for the planner: the view's pin is held
/// only through Serialize(*view.snapshot) and dropped before the memfd work.
/// The revision on the wire is the snapshot's. Errors, typed: the core's own
/// refusal to serialize (its reason), and the memfd's failure
/// (`occupancy_map_planner_encoding_failed`, with the OS text as external
/// text). Call it with no lock held.
[[nodiscard]] core::Result<PlannerOccupancyMap> EncodeOccupancyMapForPlanner(OccupancyMapView view);
/// The same, of the control's current view.
[[nodiscard]] core::Result<PlannerOccupancyMap> EncodeOccupancyMapForPlanner(
    const IOccupancyMapControl &control);
/// The sealed bytes of the control's permanent empty revision (Empty(), no
/// reader slot): a Load always starts from it. The incarnation is not part
/// of them (envelope metadata, attached at install). Errors as above; the
/// memfd's failure with reason `occupancy_map_load_refused` (configuration:
/// the Load is refused). A live update's failure (Current) has reason
/// `occupancy_map_update_kept_previous`.
[[nodiscard]] core::Result<std::shared_ptr<const RoboPlanOccupancyMap>>
EncodeEmptyOccupancyMapForPlanner(const IOccupancyMapControl &control);

/// The planner's one encoding of a map control: shared by every planner of
/// the cell, so the map has one planner reader (OccupancyMapReaders) and a
/// revision is encoded once. Non-RT: called on the planners' request path,
/// before any planner lock.
///
/// Lifetime (OD-649): the feed holds the map's collision source, so a
/// planner thread's copy counts as a holder of the source
/// (OccupancyMapCollisionSourceOwner::held()) and is never the control's
/// last holder: the host's retiring-map hold keeps the source owner and the
/// control, and releases them on its owner thread once nothing holds the
/// source. The feed is not part of that hold: it goes with the
/// OccupancyMapHost.
class PlannerOccupancyMapFeed final {
 public:
  /// `source`: the map's collision source (OccupancyMapCollisionSourceOwner::
  /// source()), held for the feed's lifetime. `initial`: the sealed bytes of
  /// the map's empty revision (EncodeEmptyOccupancyMapForPlanner), never
  /// null: the feed's encoding until the first one of a published revision.
  PlannerOccupancyMapFeed(std::shared_ptr<IOccupancyMapControl> control,
                          core::OccupancyMapSourcePtr source,
                          std::shared_ptr<const RoboPlanOccupancyMap> initial);
  ~PlannerOccupancyMapFeed();
  PlannerOccupancyMapFeed(const PlannerOccupancyMapFeed &) = delete;
  PlannerOccupancyMapFeed &operator=(const PlannerOccupancyMapFeed &) = delete;

  /// The current revision, encoded: re-encoded only when the map's
  /// (incarnation, revision) changed since the last encoding. One caller at
  /// a time reads and encodes (the map's one planner reader), with no lock
  /// held; a caller that finds an encoding under way gets the latest one
  /// done, at least the initial one: never no map. A failed encoding is
  /// one condition in History (until one succeeds) and the previous encoding stays.
  /// Encodings only move forward: (incarnation, revision) never decreases.
  [[nodiscard]] PlannerOccupancyMap Current();

  /// The map's Install (a Load starts from its empty revision): attaches the
  /// control's incarnation to the initial bytes, once per incarnation, so
  /// every first request of it shares them. Called by the slot's Bind
  /// before the feed is exposed; memory only (no encoding). A no-op when the
  /// feed already has an encoding of that incarnation (a predecessor kept
  /// across a refused Apply). Returns the installed incarnation.
  std::uint64_t AttachInstalled();

 private:
  // Declared first: released last, after the control (the hold keeps the
  // control, so this is never the control's final release).
  const core::OccupancyMapSourcePtr source_;
  const std::shared_ptr<IOccupancyMapControl> control_;
  const std::shared_ptr<const RoboPlanOccupancyMap> initial_;
  std::mutex mutex_;  // Leaf: the exchange of `current_` and `encoding_` only.
  // Under `mutex_`: replaced by the encoder (only forward) and AttachInstalled.
  PlannerOccupancyMap current_;
  bool encoding_{false};
  bool failure_raised_{false};
  HostCondition encoding_condition_{"occupancy_map_encoding"};  // It ends with the feed.
};

/// Host-stable (one per host): the cell's map feed the planners offer from.
/// Rebound after each committed Load, outside the commit locks; null while
/// the cell has no map. A Bind of another feed (a replaced or removed map),
/// or of the bound feed with another installation incarnation (a Load that
/// keeps the map installs it again), starts a new generation: the planner
/// never uses a previous Load's map. Only a Bind with neither changed (the
/// predecessor after a refused Apply) keeps it. An offer made from a later
/// generation is newer than any made from an earlier one, and the planner
/// never plans with an earlier generation's map. Within one generation the
/// ordinary one-request lag stays: a request may plan with the revision
/// before the newest.
class PlannerOccupancyMapSlot final {
 public:
  struct Bound final {
    std::shared_ptr<PlannerOccupancyMapFeed> feed;
    std::uint64_t generation{};
  };
  void Bind(std::shared_ptr<PlannerOccupancyMapFeed> feed);
  [[nodiscard]] Bound Feed() const;
  /// The installed binding's generation: a memory-only read (a planner's
  /// admission, under its projection lock).
  [[nodiscard]] std::uint64_t Generation() const noexcept;

 private:
  mutable std::mutex mutex_;  // Leaf lock: a pointer copy only.
  Bound bound_;
  std::uint64_t incarnation_{0U};  // The bound feed's installation incarnation.
  std::atomic<std::uint64_t> generation_{0U};  // bound_.generation, published.
};

/// A planner client that offers the cell's map to its worker (OD-649). Before
/// each enforced Plan and IK, RoboPlanPlannerBackend calls before_request()
/// with no lock held: it takes the slot's feed's current encoding (encoding
/// it there if the map changed) and, unless the inner client already has
/// that offer or a later one, offers it itself, in its order (slot
/// generation, incarnation, revision; RoboPlanOccupancyMapOrder). The offer
/// is a short in-memory exchange in the inner client, made outside every
/// lock; concurrent callers may each offer, and the inner client drops any
/// offer not later than its newest, so offers never go backwards. So when
/// before_request returns, the inner client has this caller's offer or a
/// later one, and its request never plans with an earlier slot generation's
/// map (the inner client's contract), whatever another caller is doing.
/// before_request returns the generation it prepared for; the backend
/// compares it at admission with installed_occupancy_map_generation (the
/// slot's, memory only) and, when a Load bound another map or none since,
/// prepares again with its lock left, once. A model replacement drops the
/// worker's offer (the client's contract); the backend's admission then
/// calls restore_occupancy_map_offer under its projection lock (which every
/// replacement takes): the latest prepared map becomes the inner client's
/// newest offer when that is the retired one, or an earlier live one (a
/// caller racing the replacement published it), in memory only (the
/// worker's initialization or the request's normal delivery brings it); an
/// equal or later live offer is left alone. It is recorded as the worker's
/// only when it, or a later offer, ended up live. A refused offer is one condition in History (until one
/// is accepted), is not taken as the worker's, and is not offered again; a
/// newer one is. Every other call is forwarded unchanged.
class OccupancyMapOfferingClient final : public IRoboPlanCandidateClient {
 public:
  OccupancyMapOfferingClient(std::unique_ptr<IRoboPlanCandidateClient> inner,
                             std::shared_ptr<const PlannerOccupancyMapSlot> slot);
  ~OccupancyMapOfferingClient() override;

  [[nodiscard]] const RoboPlanCandidateBindingDTO &binding() const noexcept override;
  [[nodiscard]] core::Result<core::TrajectoryDTO> compute(
      const RoboPlanCandidateRequestDTO &request, std::stop_token stop) override;
  [[nodiscard]] core::Result<core::TrajectoryDTO> compute_with_target(
      const RoboPlanCandidateRequestDTO &request, std::stop_token stop,
      std::optional<core::ControlledStateDTO> *target,
      std::optional<core::BlendSplitDTO>* blend_split = nullptr,
      std::optional<std::uint64_t> *occupancy_map_revision = nullptr) override;
  [[nodiscard]] core::Result<std::vector<double>> solve_ik(
      const core::Pose3DTO &goal, const core::ResolvedFrameDTO &base_frame,
      const core::ResolvedFrameDTO &tcp_frame, const core::ControlledStateDTO &seed_state,
      double timeout_s, std::stop_token stop,
      std::optional<std::uint64_t> *occupancy_map_revision = nullptr) override;
  [[nodiscard]] core::Result<std::vector<double>> solve_ik_diagnostic(
      const core::Pose3DTO &goal, const core::ResolvedFrameDTO &base_frame,
      const core::ResolvedFrameDTO &tcp_frame, const core::ControlledStateDTO &seed_state,
      double timeout_s, const std::optional<core::TolerancesDTO> &tolerances,
      std::stop_token stop) override;
  [[nodiscard]] bool requires_retained_projection() const noexcept override;
  [[nodiscard]] core::Result<void> select_retained_projection(
      const RoboPlanCandidateProjectionDTO &projection) override;
  [[nodiscard]] core::Result<void> replace_retained_model(
      const RoboPlanWorkerModelDTO &model, std::shared_ptr<const void> &retired) override;
  [[nodiscard]] core::Result<void> offer_occupancy_map(
      std::shared_ptr<const RoboPlanOccupancyMap> map,
      RoboPlanOccupancyMapOrder order) override;
  std::uint64_t before_request() override;
  [[nodiscard]] std::uint64_t installed_occupancy_map_generation() const noexcept override;
  [[nodiscard]] OccupancyMapRestore restore_occupancy_map_offer() override;
  [[nodiscard]] core::Result<void> replace_retained_settings(
      const RoboPlanCandidateComputerConfig &settings) override;

 private:
  struct Prepared final {
    RoboPlanOccupancyMapOrder key;
    std::shared_ptr<const RoboPlanOccupancyMap> map;
  };
  // Offers `next` (prepared in model epoch `epoch`) with no lock of this
  // client held, and records the inner client's answer.
  void make_offer(Prepared next, std::uint64_t epoch);

  const std::unique_ptr<IRoboPlanCandidateClient> inner_;
  const std::shared_ptr<const PlannerOccupancyMapSlot> slot_;
  std::mutex mutex_;  // Leaf: the exchange below only, never an offer.
  Prepared latest_;  // The newest prepared offer.
  // The latest offer the inner client returned from (it has it or a later
  // one); none: nothing since the last model replacement. The inner client
  // starts with the default order (no map).
  std::optional<RoboPlanOccupancyMapOrder> offered_{RoboPlanOccupancyMapOrder{}};
  std::optional<RoboPlanOccupancyMapOrder> refused_;  // Not offered again.
  std::uint64_t model_epoch_{0U};  // An offer across a replacement is not the worker's.
  bool refusal_raised_{false};
  const std::shared_ptr<HostCondition> refusal_condition_;  // It ends with this client.
};

}  // namespace manyforge::roboplan_backend
