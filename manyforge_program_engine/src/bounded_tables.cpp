#include "manyforge_program_engine/bounded_tables.hpp"

namespace manyforge::program_engine {

// ---------------------------------------------------------------------------
// DeadlineHeap.
// ---------------------------------------------------------------------------

void DeadlineHeap::Reset(const std::size_t items) {
  heap_.clear();
  heap_.reserve(items);
  position_.assign(items, kAbsent);
  keys_.assign(items, {});
}

void DeadlineHeap::Set(const std::uint32_t item, const Nanoseconds at,
                       const std::uint64_t order) {
  Remove(item);
  keys_[item] = {at, order};
  position_[item] = static_cast<std::uint32_t>(heap_.size());
  heap_.push_back(item);  // Within the reserved items: no allocation.
  Up(heap_.size() - 1U);
}

void DeadlineHeap::Remove(const std::uint32_t item) noexcept {
  const std::uint32_t at = position_[item];
  if (at == kAbsent)
    return;
  const std::size_t last = heap_.size() - 1U;
  if (at != last) {
    Swap(at, last);
    heap_.pop_back();
    position_[item] = kAbsent;
    Down(at);
    Up(at);
    return;
  }
  heap_.pop_back();
  position_[item] = kAbsent;
}

void DeadlineHeap::Swap(const std::size_t a, const std::size_t b) noexcept {
  std::swap(heap_[a], heap_[b]);
  position_[heap_[a]] = static_cast<std::uint32_t>(a);
  position_[heap_[b]] = static_cast<std::uint32_t>(b);
}

void DeadlineHeap::Up(std::size_t at) noexcept {
  while (at > 0U) {
    const std::size_t parent = (at - 1U) / 2U;
    if (!Before(heap_[at], heap_[parent]))
      return;
    Swap(at, parent);
    at = parent;
  }
}

void DeadlineHeap::Down(std::size_t at) noexcept {
  for (;;) {
    const std::size_t left = 2U * at + 1U;
    if (left >= heap_.size())
      return;
    std::size_t least = left;
    if (left + 1U < heap_.size() && Before(heap_[left + 1U], heap_[left]))
      least = left + 1U;
    if (!Before(heap_[least], heap_[at]))
      return;
    Swap(at, least);
    at = least;
  }
}

// ---------------------------------------------------------------------------
// FifoLine.
// ---------------------------------------------------------------------------

void FifoLine::Reset(const std::size_t items) {
  next_.assign(items, kEnd);
  prev_.assign(items, kEnd);
  in_.assign(items, 0U);
  head_ = kEnd;
  tail_ = kEnd;
}

void FifoLine::PushBack(const std::uint32_t item) noexcept {
  if (in_[item] != 0U)
    return;
  in_[item] = 1U;
  next_[item] = kEnd;
  prev_[item] = tail_;
  if (tail_ == kEnd)
    head_ = item;
  else
    next_[tail_] = item;
  tail_ = item;
}

void FifoLine::Remove(const std::uint32_t item) noexcept {
  if (in_[item] == 0U)
    return;
  in_[item] = 0U;
  if (prev_[item] == kEnd)
    head_ = next_[item];
  else
    next_[prev_[item]] = next_[item];
  if (next_[item] == kEnd)
    tail_ = prev_[item];
  else
    prev_[next_[item]] = prev_[item];
  next_[item] = kEnd;
  prev_[item] = kEnd;
}

void FifoLine::Clear() noexcept {
  while (head_ != kEnd)
    Remove(head_);
}

}  // namespace manyforge::program_engine
