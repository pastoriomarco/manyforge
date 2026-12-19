#pragma once

#include <manyforge_roboplan/occupancy_map_control.hpp>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>

namespace manyforge::roboplan_backend {

/// The word a scene projection's collision builder sleeps on. Shared, so a
/// map's mask request can wake the designated builder without owning its
/// projection (which holds the map's source, which holds the map: no
/// cycle). Owns nothing.
class CollisionBuildWake final {
 public:
  void Wake() noexcept {
    word_.fetch_add(1U, std::memory_order_acq_rel);
    word_.notify_one();
  }
  [[nodiscard]] std::atomic<std::uint64_t> &word() noexcept { return word_; }

 private:
  std::atomic<std::uint64_t> word_{0U};
};

/// The one mask authority of one map control: made with the control (a
/// Load that keeps the control keeps it), so the map's one request is
/// registered once, at configuration time, before any Install; a candidate
/// that never commits changes nothing of it.
///
/// One collision builder of the cell is designated (Designate, at the
/// irrevocable install): only it submits and services the map's requests;
/// any other builder's call is ignored. Protocol:
///   1. The designated builder samples Incarnation() under its locks when
///      it publishes a world (or when the install designates it).
///   2. Outside every lock it builds that world's mask (valid from
///      StampNow()) and calls Submit with
///      the sampled incarnation: CheckMask, SetMask of that very checked
///      object, AfterCommit; refused and stale masks included. The latest
///      submitted (incarnation, world revision) is kept for reissue; an
///      older one (a delayed submission) never replaces it.
///   3. The map asks again (a Clear dropped its mask for a rewound stamp
///      clock, or a recovered owner restarted empty): the request marks and wakes the designated builder, which
///      calls ServiceRequest on every pass: the kept mask again, valid from
///      the stamp clock's now, with its incarnation (a Load since makes it
///      stale, which the map ignores), then AfterCommit.
/// Nothing is sent while the map's owner is failed (component_owner_failed);
/// its Recover starts a new owner, which asks again (3.).
class OccupancyMaskAuthority final {
 public:
  struct Ports final {
    /// The stamp clock's now (the host's ROS time, the clock of image and
    /// TF stamps): a submitted mask holds from here.
    std::function<std::int64_t()> stamp_now_ns;
    /// True while the map's owner is failed (until its Recover).
    std::function<bool()> owner_failed;
  };

  /// What a sent mask did: the map's answer, or nothing sent (the owner
  /// failed).
  using Outcome = std::optional<OccupancyMaskRefusal>;

  /// Registers the map's request. Throws std::invalid_argument without a
  /// control or a port.
  OccupancyMaskAuthority(std::shared_ptr<IOccupancyMapControl> control, Ports ports);
  OccupancyMaskAuthority(const OccupancyMaskAuthority &) = delete;
  OccupancyMaskAuthority &operator=(const OccupancyMaskAuthority &) = delete;

  /// One atomic load (IOccupancyMapControl::Incarnation): callable under
  /// any lock.
  [[nodiscard]] std::uint64_t Incarnation() const noexcept { return control_->Incarnation(); }
  /// The stamp clock's now: a mask built now holds from here (no earlier
  /// than its world's change). Outside every lock.
  [[nodiscard]] std::int64_t StampNow() const { return ports_.stamp_now_ns(); }

  /// At the irrevocable install, under the commit locks (one leaf lock, no
  /// allocation, no syscall): `builder` becomes the one that submits.
  /// Returns the displaced one, to be dropped after the locks.
  [[nodiscard]] std::shared_ptr<CollisionBuildWake> Designate(
      std::shared_ptr<CollisionBuildWake> builder) noexcept;

  /// Outside every lock, on `from`'s builder: the mask of the world `from`
  /// published with `incarnation` sampled then. Absent when `from` is not
  /// the designated builder (nothing sent).
  std::optional<Outcome> Submit(const CollisionBuildWake &from, std::uint64_t incarnation,
                                std::shared_ptr<const OccupancyMask> mask);
  /// Outside every lock, on `from`'s builder, every pass: the requested
  /// reissue. Absent when nothing was requested, nothing was submitted yet
  /// or `from` is not designated.
  std::optional<Outcome> ServiceRequest(const CollisionBuildWake &from);

 private:
  struct Request final {
    std::atomic<bool> pending{false};
    std::mutex mutex;  // Leaf: guards `target` only.
    std::shared_ptr<CollisionBuildWake> target;
  };
  struct Committed final {
    std::uint64_t incarnation{};
    std::shared_ptr<const OccupancyMask> mask;
  };

  [[nodiscard]] bool Designated(const CollisionBuildWake &from) const;
  Outcome Send(std::uint64_t incarnation, std::shared_ptr<const OccupancyMask> mask);

  const std::shared_ptr<IOccupancyMapControl> control_;
  const Ports ports_;
  const std::shared_ptr<Request> request_;
  mutable std::mutex committed_mutex_;  // Leaf: guards `committed_` only.
  Committed committed_;
};

}  // namespace manyforge::roboplan_backend
