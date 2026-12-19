#pragma once

#include <atomic>
#include <functional>
#include <memory>

#include <manyforge_core/types/occupancy_map_source.hpp>

namespace manyforge::roboplan_backend {

class IOccupancyMapControl;

/// The host's owner of the collision world's occupancy map source (OD-649).
///
/// `source()` reads the map component's control: its `Read()` is the
/// snapshot of `IOccupancyMapControl::Read()` (`OccupancyMapView{incarnation,
/// snapshot}`), the control's gated view, never the map core's own, so a
/// committed Load's reset (Empty(), revision 0, at once) reaches the
/// collision engine as it reaches the planner. Allocation-free and lock-free:
/// one virtual call, the core's Read and one more pin of the same slot (the
/// returned core::OccupancyMapPin holds the revision's CollisionPin).
///
/// Release: the control (the component's adapter, whose destruction joins
/// its threads) is released last by this owner, on the host's owner thread,
/// never by a collision world dropped on a query thread. Collision worlds
/// hold the source: the publisher, the current and retired worlds, runtime
/// bundles, and the passes of running or cancelled jobs. A pin (core::
/// OccupancyMapPin) does not hold the source; its holder keeps the world it
/// read the pin from until it has released the pin, so no pin outlives the
/// source. The host retires a map in this order, with no polling:
///   1. StopIssuing(), at the committed Load that retires it: nothing new
///      takes the source (its publisher publishes no more), and this owner
///      drops its own reference.
///   2. Its composition is released as usual (TryReleaseRetiredComposition),
///      on the owner thread outside every tick and lock; only this owner and
///      the control move to the host's one retiring-map hold
///      (RetiringOccupancyMap). Every internal holder goes with the
///      composition: its projections (and the registry's, once unpinned),
///      their publishers, worlds and bundles, the mask authority and the
///      planner feed. The hold holds neither the source nor anything that
///      does.
///   3. The external holders left (a tick's bundle, a running or cancelled
///      job's pass, a planner request's feed copy) drop the source as they
///      finish; the last one runs `on_released` on its own thread, which
///      wakes the host.
///   4. Woken, the host sees `held()` false and releases the hold on its
///      owner thread: this owner's destruction is the control's final
///      release, and the adapter's join happens there.
/// If nothing outside the composition holds the source, `on_released` runs
/// during step 2, on the owner thread itself, which releases the hold in
/// the same pass.
class OccupancyMapCollisionSourceOwner final {
 public:
  /// `on_released` runs once, on the thread that drops the source's last
  /// reference, possibly a query's real-time thread: it must not throw,
  /// block, lock or allocate, and must own what it uses (it may wake the
  /// host's owner thread). Throws std::invalid_argument without a control.
  OccupancyMapCollisionSourceOwner(std::shared_ptr<const IOccupancyMapControl> control,
                                   std::function<void()> on_released);
  /// Releases the control: on the host's owner thread, once `held()` is
  /// false (with the source still held, that holder's last release would
  /// not be the control's, but its thread is not the owner's).
  ~OccupancyMapCollisionSourceOwner();
  OccupancyMapCollisionSourceOwner(const OccupancyMapCollisionSourceOwner&) = delete;
  OccupancyMapCollisionSourceOwner& operator=(const OccupancyMapCollisionSourceOwner&) = delete;

  /// For the collision world's declaration (core::OccupancyMapDeclaration);
  /// null after StopIssuing().
  [[nodiscard]] const core::OccupancyMapSourcePtr& source() const noexcept { return source_; }
  /// Retirement step 1: hands the source out no more and drops this
  /// owner's own reference.
  void StopIssuing() noexcept { source_.reset(); }
  /// Whether anything still holds the source; false from the last release.
  [[nodiscard]] bool held() const noexcept {
    return !release_->released.load(std::memory_order_acquire);
  }

  struct Release {
    std::atomic<bool> released{false};
    std::function<void()> on_released;
  };

 private:
  std::shared_ptr<const IOccupancyMapControl> control_;
  std::shared_ptr<Release> release_;
  core::OccupancyMapSourcePtr source_;
};

}  // namespace manyforge::roboplan_backend
