#pragma once

#include <cstdint>
#include <utility>

// A reader's pin on one published map revision, free of OctoMap and Coal
// (the snapshot and geometry types may stay incomplete here).

namespace manyforge::occupancy_map {

namespace detail {
struct PinBlock;
// One more pin of a slot that is already pinned (never fails).
void AddPin(PinBlock *block, std::uint32_t slot) noexcept;
// Drops one pin: one atomic read-modify-write; the last pin of a live slot
// also calls the Map's `on_release` (no lock, no allocation, no free).
void DropPin(PinBlock *block, std::uint32_t slot,
             std::uint64_t generation) noexcept;
} // namespace detail

// Holds one published revision (or a part of it: its tree or its collision
// geometry) until it is dropped. Move-only; Share() takes one more pin of
// the same revision. While any pin of a revision exists, the Map's owner
// never frees or reuses that revision's slot; dropping the last pin only
// counts down and notifies, it never frees (only the owner frees, on its
// own thread). Pins may outlive the Map: then the last pin of a revision
// frees it on the dropping thread (after teardown only).
template <typename T> class Pinned final {
public:
  Pinned() noexcept = default;
  Pinned(Pinned &&other) noexcept
      : block_(std::exchange(other.block_, nullptr)), slot_(other.slot_),
        generation_(other.generation_),
        value_(std::exchange(other.value_, nullptr)) {}
  Pinned &operator=(Pinned &&other) noexcept {
    if (this != &other) {
      reset();
      block_ = std::exchange(other.block_, nullptr);
      slot_ = other.slot_;
      generation_ = other.generation_;
      value_ = std::exchange(other.value_, nullptr);
    }
    return *this;
  }
  Pinned(const Pinned &) = delete;
  Pinned &operator=(const Pinned &) = delete;
  ~Pinned() { reset(); }

  void reset() noexcept {
    if (block_ != nullptr)
      detail::DropPin(std::exchange(block_, nullptr), slot_, generation_);
    value_ = nullptr;
  }
  [[nodiscard]] const T *get() const noexcept { return value_; }
  const T &operator*() const noexcept { return *value_; }
  const T *operator->() const noexcept { return value_; }
  explicit operator bool() const noexcept { return value_ != nullptr; }
  // One more pin of the same revision.
  [[nodiscard]] Pinned Share() const noexcept { return Part(value_); }
  // A pin of the same revision for one of its parts (null: an empty pin).
  template <typename U>
  [[nodiscard]] Pinned<U> Part(const U *part) const noexcept {
    if (block_ == nullptr || part == nullptr)
      return {};
    detail::AddPin(block_, slot_);
    return Pinned<U>(block_, slot_, generation_, part);
  }
  // The same revision (and part).
  friend bool operator==(const Pinned &a, const Pinned &b) noexcept {
    return a.value_ == b.value_;
  }

private:
  template <typename> friend class Pinned;
  friend class Map;
  Pinned(detail::PinBlock *block, std::uint32_t slot,
         std::uint64_t generation, const T *value) noexcept
      : block_(block), slot_(slot), generation_(generation), value_(value) {}

  detail::PinBlock *block_{};
  std::uint32_t slot_{};
  std::uint64_t generation_{};
  const T *value_{};
};

} // namespace manyforge::occupancy_map
