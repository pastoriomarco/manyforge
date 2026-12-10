#pragma once

// The engine's index structures (model §8.7 C2, C6; OD-470 (l)): a FIFO line
// and a deadline heap over items 0..n-1, sized once (Reset) from the run
// image, and a hash map whose entries are kept dense. None takes a lock
// (event loop only); none allocates after its Reset or Reserve.
//
// DenseMap is a fixed-capacity index (OD-470 (aw)): its capacity is set by
// Reserve at configuration (run open, a declaration) and it never grows on
// its own; its owner inserts at most `capacity()` keys (full() before an
// insert that is not structural). Its entries are contiguous, so a walk over
// them costs their number, never the table's slots.

#include "manyforge_program_engine/types.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>
#include <vector>

namespace manyforge::program_engine {

/// A mixed 64-bit hash (splitmix64's finaliser).
[[nodiscard]] constexpr std::uint64_t MixHash(std::uint64_t value) noexcept {
  value ^= value >> 30U;
  value *= 0xbf58476d1ce4e5b9ULL;
  value ^= value >> 27U;
  value *= 0x94d049bb133111ebULL;
  value ^= value >> 31U;
  return value;
}

/// Entries in a vector, found through an open-addressing index (linear
/// probing, backward-shift deletion, at most half full). Erase moves the
/// last entry into the erased one's place.
template <typename Key, typename Value, typename Hash>
class DenseMap {
 public:
  struct Entry {
    Key key;
    Value value;
  };

  /// Room for `keys` keys (configuration only: it may allocate).
  void Reserve(const std::size_t keys) {
    if (keys > capacity_) {
      capacity_ = keys;
      entries_.reserve(keys);
    }
    if (2U * keys > index_.size())
      Rehash(2U * keys);
  }

  [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
  [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
  [[nodiscard]] bool full() const noexcept { return entries_.size() >= capacity_; }
  [[nodiscard]] std::span<Entry> entries() noexcept { return entries_; }
  [[nodiscard]] std::span<const Entry> entries() const noexcept { return entries_; }

  [[nodiscard]] Value *Find(const Key &key) noexcept {
    const std::size_t at = Slot(key);
    return at == kAbsent ? nullptr : &entries_[index_[at] - 1U].value;
  }
  [[nodiscard]] const Value *Find(const Key &key) const noexcept {
    const std::size_t at = Slot(key);
    return at == kAbsent ? nullptr : &entries_[index_[at] - 1U].value;
  }

  /// The value of `key`, inserted as `value` when absent (second: inserted).
  /// Precondition: found, or not full() (never grows).
  std::pair<Value *, bool> Insert(const Key &key, Value value) {
    if (Value *found = Find(key))
      return {found, false};
    entries_.push_back(Entry{key, std::move(value)});
    Place(Hash{}(key), static_cast<std::uint32_t>(entries_.size()));
    return {&entries_.back().value, true};
  }

  bool Erase(const Key &key) noexcept {
    const std::size_t at = Slot(key);
    if (at == kAbsent)
      return false;
    EraseSlot(at);
    return true;
  }
  /// Erases the entry at `position` of entries(); the last entry moves
  /// there.
  void EraseAt(const std::size_t position) noexcept {
    EraseSlot(Slot(entries_[position].key));
  }

 private:
  static constexpr std::size_t kAbsent = std::numeric_limits<std::size_t>::max();

  [[nodiscard]] std::size_t Home(const std::uint64_t hash) const noexcept {
    return static_cast<std::size_t>(hash) & (index_.size() - 1U);
  }
  [[nodiscard]] std::size_t Next(const std::size_t at) const noexcept {
    return (at + 1U) & (index_.size() - 1U);
  }
  [[nodiscard]] std::size_t Slot(const Key &key) const noexcept {
    if (entries_.empty())
      return kAbsent;
    for (std::size_t at = Home(Hash{}(key)); index_[at] != 0U; at = Next(at))
      if (entries_[index_[at] - 1U].key == key)
        return at;
    return kAbsent;
  }
  void Place(const std::uint64_t hash, const std::uint32_t position) noexcept {
    std::size_t at = Home(hash);
    while (index_[at] != 0U)
      at = Next(at);
    index_[at] = position;
  }
  void Rehash(std::size_t slots) {
    std::size_t size = 16U;
    while (size < slots)
      size <<= 1U;
    index_.assign(size, 0U);
    for (std::size_t position = 0U; position < entries_.size(); ++position)
      Place(Hash{}(entries_[position].key), static_cast<std::uint32_t>(position + 1U));
  }
  void EraseSlot(std::size_t hole) noexcept {
    const std::size_t position = index_[hole] - 1U;
    // Backward-shift deletion: an entry stays when its home lies cyclically
    // in (hole, next].
    index_[hole] = 0U;
    for (std::size_t next = Next(hole); index_[next] != 0U; next = Next(next)) {
      const std::size_t home = Home(Hash{}(entries_[index_[next] - 1U].key));
      const bool stays = hole <= next ? (hole < home && home <= next) : (hole < home || home <= next);
      if (stays)
        continue;
      index_[hole] = index_[next];
      index_[next] = 0U;
      hole = next;
    }
    // The last entry fills the erased one's place.
    const std::size_t last = entries_.size() - 1U;
    if (position != last) {
      std::size_t at = Home(Hash{}(entries_[last].key));
      while (index_[at] != last + 1U)
        at = Next(at);
      index_[at] = static_cast<std::uint32_t>(position + 1U);
      entries_[position] = std::move(entries_[last]);
    }
    entries_.pop_back();
  }

  std::vector<Entry> entries_;
  std::size_t capacity_{0U};
  /// 0: empty; else the entry's position + 1.
  std::vector<std::uint32_t> index_;
};

/// One deadline per item (a branch), earliest first; ties in the order they
/// were set (`order`, a counter of the owner).
class DeadlineHeap {
 public:
  static constexpr std::uint32_t kAbsent = std::numeric_limits<std::uint32_t>::max();

  /// Configuration only: items 0 .. items-1, none due.
  void Reset(std::size_t items);
  void Set(std::uint32_t item, Nanoseconds at, std::uint64_t order);
  void Remove(std::uint32_t item) noexcept;
  [[nodiscard]] bool empty() const noexcept { return heap_.empty(); }
  [[nodiscard]] std::uint32_t top() const noexcept { return heap_.front(); }
  [[nodiscard]] Nanoseconds top_at() const noexcept { return keys_[heap_.front()].first; }

 private:
  [[nodiscard]] bool Before(std::uint32_t a, std::uint32_t b) const noexcept {
    return keys_[a] < keys_[b];
  }
  void Swap(std::size_t a, std::size_t b) noexcept;
  void Up(std::size_t at) noexcept;
  void Down(std::size_t at) noexcept;

  std::vector<std::uint32_t> heap_;
  std::vector<std::uint32_t> position_;
  std::vector<std::pair<Nanoseconds, std::uint64_t>> keys_;
};

/// A FIFO line of items 0 .. items-1, each in it at most once, removable
/// from anywhere (intrusive links).
class FifoLine {
 public:
  static constexpr std::uint32_t kEnd = std::numeric_limits<std::uint32_t>::max();

  /// Configuration only.
  void Reset(std::size_t items);
  void PushBack(std::uint32_t item) noexcept;
  void Remove(std::uint32_t item) noexcept;
  [[nodiscard]] bool Contains(std::uint32_t item) const noexcept { return in_[item] != 0U; }
  [[nodiscard]] bool empty() const noexcept { return head_ == kEnd; }
  [[nodiscard]] std::uint32_t front() const noexcept { return head_; }
  void Clear() noexcept;

 private:
  std::vector<std::uint32_t> next_;
  std::vector<std::uint32_t> prev_;
  std::vector<std::uint8_t> in_;
  std::uint32_t head_{kEnd};
  std::uint32_t tail_{kEnd};
};

}  // namespace manyforge::program_engine
