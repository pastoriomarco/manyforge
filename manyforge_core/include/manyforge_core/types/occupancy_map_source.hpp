#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>

#include <manyforge_core/types/strong_id.hpp>

namespace coal {
class OcTree;
}

namespace manyforge::core {

/// One published revision of the cell's occupancy map (OD-649), held by a
/// query or a job for as long as it uses it. A pin does not hold its source:
/// its holder keeps the collision world it read the pin from (which holds
/// the source, and through it the map) until it has released the pin, so a
/// pin never outlives its map and its release frees nothing.
///
/// Move-only: `Share()` takes one more pin of the same revision (one atomic
/// increment, no allocation). The producer's own pin (for the map core,
/// `occupancy_map::CollisionPin`) is held inside, so `collision` stays valid
/// exactly as long as this pin or a Share() of it is held; it is never an
/// owner and is never kept past the pin. Core names no producer type: the
/// producer hands its pin to `Held` (no ROS, OctoMap or map core here).
class OccupancyMapPin final {
 public:
  /// The map's publication count. 0 is the empty map it starts with, and
  /// the empty map a Load shows at once until the map's owner publishes.
  std::uint64_t revision = 0;
  /// The revision's immutable collision tree in the cell frame, its local
  /// AABB already computed; non-owning, valid while this pin is held. Null:
  /// the map holds no occupied cell.
  const coal::OcTree* collision = nullptr;

  OccupancyMapPin() noexcept = default;
  /// A revision that holds nothing: an empty map, or one its producer keeps
  /// alive for longer than every reader (fixed maps in tests).
  OccupancyMapPin(const std::uint64_t revision_in, const coal::OcTree* collision_in) noexcept
      : revision(revision_in), collision(collision_in) {}

  /// `collision` held by the producer's pin `hold`: move-only, nothrow
  /// movable, with a noexcept const `Share()` returning another `Hold`; its
  /// destruction must not block, lock, allocate or free on the caller's
  /// thread (the map core's pins only count down and notify).
  template <class Hold>
  [[nodiscard]] static OccupancyMapPin Held(std::uint64_t revision,
                                            const coal::OcTree* collision, Hold hold) noexcept {
    static_assert(sizeof(Hold) <= kHoldBytes && alignof(Hold) <= kHoldAlign,
                  "the producer's pin must fit the pin's hold");
    static_assert(std::is_nothrow_move_constructible_v<Hold>);
    static constexpr HoldOps ops{
        [](const void* from, void* to) noexcept {
          ::new (to) Hold(static_cast<const Hold*>(from)->Share());
        },
        [](void* from, void* to) noexcept {
          ::new (to) Hold(std::move(*static_cast<Hold*>(from)));
          static_cast<Hold*>(from)->~Hold();
        },
        [](void* hold) noexcept { static_cast<Hold*>(hold)->~Hold(); }};
    OccupancyMapPin pin(revision, collision);
    ::new (static_cast<void*>(pin.hold_)) Hold(std::move(hold));
    pin.ops_ = &ops;
    return pin;
  }

  OccupancyMapPin(OccupancyMapPin&& other) noexcept
      : revision(other.revision), collision(std::exchange(other.collision, nullptr)) {
    take(other);
  }
  OccupancyMapPin& operator=(OccupancyMapPin&& other) noexcept {
    if (this != &other) {
      release();
      revision = other.revision;
      collision = std::exchange(other.collision, nullptr);
      take(other);
    }
    return *this;
  }
  OccupancyMapPin(const OccupancyMapPin&) = delete;
  OccupancyMapPin& operator=(const OccupancyMapPin&) = delete;
  ~OccupancyMapPin() { release(); }

  /// One more pin of the same revision.
  [[nodiscard]] OccupancyMapPin Share() const noexcept {
    OccupancyMapPin pin(revision, collision);
    if (ops_ != nullptr) {
      ops_->share(hold_, pin.hold_);
      pin.ops_ = ops_;
    }
    return pin;
  }

 private:
  struct HoldOps {
    void (*share)(const void* from, void* to) noexcept;
    void (*move)(void* from, void* to) noexcept;
    void (*destroy)(void* hold) noexcept;
  };
  static constexpr std::size_t kHoldBytes = 32;
  static constexpr std::size_t kHoldAlign = alignof(std::uint64_t);

  void take(OccupancyMapPin& other) noexcept {
    if (other.ops_ != nullptr) {
      other.ops_->move(other.hold_, hold_);
      ops_ = std::exchange(other.ops_, nullptr);
    }
  }
  void release() noexcept {
    if (ops_ != nullptr) std::exchange(ops_, nullptr)->destroy(hold_);
    collision = nullptr;
  }

  alignas(kHoldAlign) unsigned char hold_[kHoldBytes];
  const HoldOps* ops_ = nullptr;
};

/// A pass's or query's pin as its carrier (a pass config, a query) holds it.
/// The carriers are copied (a pool's workers, a query per waypoint, a
/// cancelled job's pass); each copy is an explicit Share() of the same
/// revision, so every copy holds the revision as long as it lives.
class CarriedOccupancyMapPin final {
 public:
  CarriedOccupancyMapPin() noexcept = default;
  // NOLINTBEGIN(google-explicit-constructor): a carrier takes a pin as is.
  CarriedOccupancyMapPin(OccupancyMapPin pin) noexcept : pin_(std::move(pin)) {}
  CarriedOccupancyMapPin(std::optional<OccupancyMapPin> pin) noexcept : pin_(std::move(pin)) {}
  // NOLINTEND(google-explicit-constructor)
  CarriedOccupancyMapPin(const CarriedOccupancyMapPin& other) noexcept : pin_(other.Share()) {}
  CarriedOccupancyMapPin& operator=(const CarriedOccupancyMapPin& other) noexcept {
    if (this != &other) pin_ = other.Share();
    return *this;
  }
  CarriedOccupancyMapPin(CarriedOccupancyMapPin&&) noexcept = default;
  CarriedOccupancyMapPin& operator=(CarriedOccupancyMapPin&&) noexcept = default;

  [[nodiscard]] std::optional<OccupancyMapPin> Share() const noexcept {
    if (!pin_) return std::nullopt;
    return pin_->Share();
  }
  [[nodiscard]] bool has_value() const noexcept { return pin_.has_value(); }
  explicit operator bool() const noexcept { return pin_.has_value(); }
  const OccupancyMapPin* operator->() const noexcept { return &*pin_; }
  const OccupancyMapPin& operator*() const noexcept { return *pin_; }
  void reset() noexcept { pin_.reset(); }

 private:
  std::optional<OccupancyMapPin> pin_;
};

/// The newest occupancy map, wherever it is produced (OD-649).
///
/// The map is one collision body of the world with a stable id; its geometry
/// is not part of the world. A map update is therefore never a new
/// collision-world revision: each query binds the map itself. The runtime
/// tick reads the newest map once per tick; validation and lookahead pin one
/// revision per pass and record it.
///
/// A pin keeps its revision's tree alive (a pin of an empty map keeps
/// none). A producer that keeps a bounded number of revisions (the map
/// core's `max_snapshots`) needs, besides its current revision and the one
/// it is publishing, one slot per distinct older revision that may be
/// pinned at once: one per independent pass in flight (a validation pool
/// pins only once it admits a pass, so a caller waiting on its call lock or
/// refused while abandoned workers drain holds none: one pass per pool; a
/// cancelled pass keeps its pin until its workers return, and the pool
/// admits no next pass before that), one per direct query in progress, the
/// runtime tick's read (held only during one tick), and each planner
/// serialization and viewer encoding in progress. Nothing pins for longer.
/// When they do not fit, the producer's publication is refused and retried
/// later; no reader ever waits.
class IOccupancyMapSource {
 public:
  virtual ~IOccupancyMapSource() = default;

  /// Allocation-free and lock-free (the map core's read retries only when
  /// its slot was reused for a whole newer publication meanwhile): the
  /// runtime tick calls it. Dropping the returned pin never frees a map on
  /// the caller's thread while the source lives.
  [[nodiscard]] virtual OccupancyMapPin Read() const noexcept = 0;

 protected:
  IOccupancyMapSource() = default;
  IOccupancyMapSource(const IOccupancyMapSource&) = default;
  IOccupancyMapSource& operator=(const IOccupancyMapSource&) = default;
};

using OccupancyMapSourcePtr = std::shared_ptr<const IOccupancyMapSource>;

/// The cell's occupancy map as its collision world declares it (OD-649): one
/// world-fixed body `occupancy/<map_id>` in the cell frame, whose geometry
/// each query reads from `source`. Fixed for a configuration: its presence is
/// part of the world's content, its updates never are.
struct OccupancyMapDeclaration final {
  ControllableComponentId map_id;
  OccupancyMapSourcePtr source;
};

}  // namespace manyforge::core
