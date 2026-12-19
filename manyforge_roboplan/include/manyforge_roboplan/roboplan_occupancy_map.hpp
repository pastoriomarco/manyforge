#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace manyforge::roboplan_backend {

/// The order of a map owner's offers to a planner client (OD-649): an
/// offer replaces the client's newest only if it is later; an earlier one
/// arriving later is dropped. `generation` counts the cell's map bindings
/// (each Load that binds the planners to another map, or to none): a worker
/// never plans with an earlier generation's map. Within a generation, the
/// map's (incarnation, revision); no map (`encoded` false) precedes any.
struct RoboPlanOccupancyMapOrder final {
  std::uint64_t generation{};
  bool encoded{false};
  std::uint64_t incarnation{};
  std::uint64_t revision{};
  auto operator<=>(const RoboPlanOccupancyMapOrder&) const = default;
};

/// One occupancy map revision as planner workers receive it (OD-649): the map
/// serialized by manyforge_occupancy_map (`Serialize`: its header with frame,
/// resolution, revision and stamp, then the OctoMap binary data) in a sealed
/// memfd. Immutable: created once per map revision and shared by every
/// planner client, each of which passes the same memfd to its worker. Where
/// the map sits in a worker scene comes from the collision world's occupancy
/// map body, not from the map: a map revision never changes the world.
class RoboPlanOccupancyMap final {
 public:
  /// Copies `serialized` into a new memfd and seals it against every write,
  /// grow and shrink. Throws std::invalid_argument for empty bytes,
  /// std::runtime_error when the memfd cannot be made.
  [[nodiscard]] static std::shared_ptr<const RoboPlanOccupancyMap> Create(
      std::span<const std::uint8_t> serialized);

  ~RoboPlanOccupancyMap();
  RoboPlanOccupancyMap(const RoboPlanOccupancyMap&) = delete;
  RoboPlanOccupancyMap& operator=(const RoboPlanOccupancyMap&) = delete;

  [[nodiscard]] std::size_t size_bytes() const noexcept { return size_bytes_; }
  /// The sealed memfd (close-on-exec), owned by this object.
  [[nodiscard]] int descriptor() const noexcept { return descriptor_; }

 private:
  RoboPlanOccupancyMap(std::size_t size_bytes, int descriptor) noexcept;

  std::size_t size_bytes_;
  int descriptor_;
};

}  // namespace manyforge::roboplan_backend
