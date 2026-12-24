#pragma once

// The input views' storage of the generated link encoders (manyforge_link_schema
// encoder.hpp `<Table>In`): one bump arena, on its own so that a user of the
// storage alone (node actions, model requests, the OperationIntent views) does
// not pull in link_input.hpp and through it cycle_owner.hpp (S2b proposal C,
// HANDBACK-050-s2b.md).

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <vector>

namespace manyforge::program_engine::link_input {

/// The input views' storage: bump-allocated, reset per message, its blocks
/// kept, so a message allocates nothing once the blocks reached the largest
/// message's size. A reserved arena (P2, OD-470 (bn) 140) is one block sized
/// by its user and never grows: passing it is an engine defect, thrown
/// (std::logic_error), as the encoder's refusals are.
class Arena {
 public:
  explicit Arena(const std::size_t block_bytes) : block_bytes_(block_bytes) {}
  /// One block of `bytes`, the arena's only one from now on (its pages are
  /// touched only as views are made).
  void Reserve(const std::size_t bytes) {
    blocks_.clear();
    blocks_.push_back(Block{std::make_unique_for_overwrite<std::byte[]>(bytes), bytes});
    block_bytes_ = 0U;
    Reset();
  }
  void Reset() noexcept {
    current_ = 0U;
    used_ = 0U;
  }
  /// Where the next view goes; Rewind drops every view made since.
  struct Mark {
    std::size_t block{0U};
    std::size_t used{0U};
  };
  [[nodiscard]] Mark Here() const noexcept { return {current_, used_}; }
  void Rewind(const Mark mark) noexcept {
    current_ = mark.block;
    used_ = mark.used;
  }
  template <class T>
  [[nodiscard]] T *Make(const std::size_t count) {
    static_assert(std::is_trivially_destructible_v<T>);
    std::byte *const at = Take(count * sizeof(T), alignof(T));
    T *first = reinterpret_cast<T *>(at);
    for (std::size_t i = 0U; i < count; ++i) {
      T *const made = ::new (static_cast<void *>(at + i * sizeof(T))) T{};
      if (i == 0U)
        first = made;
    }
    return first;
  }
  [[nodiscard]] std::string_view Copy(const std::string_view text) {
    if (text.empty())
      return {};
    char *const at = reinterpret_cast<char *>(Take(text.size(), 1U));
    std::memcpy(at, text.data(), text.size());
    return {at, text.size()};
  }
  /// Decimal text (today's `std::to_string` of a time).
  [[nodiscard]] std::string_view Decimal(const std::int64_t value) {
    std::array<char, 24> digits{};
    const char *const end = std::to_chars(digits.data(), digits.data() + digits.size(), value).ptr;
    return Copy(std::string_view(digits.data(), static_cast<std::size_t>(end - digits.data())));
  }

 private:
  struct Block {
    std::unique_ptr<std::byte[]> bytes;
    std::size_t size{0U};
  };
  [[nodiscard]] std::byte *Take(const std::size_t bytes, const std::size_t align) {
    for (;;) {
      if (current_ < blocks_.size()) {
        Block &block = blocks_[current_];
        const std::size_t at = (used_ + align - 1U) & ~(align - 1U);
        if (at <= block.size && bytes <= block.size - at) {
          used_ = at + bytes;
          return block.bytes.get() + at;
        }
        ++current_;
        used_ = 0U;
        continue;
      }
      if (block_bytes_ == 0U)
        throw std::logic_error("the P2 status could not be encoded: its input views passed their reservation");
      const std::size_t size = std::max(block_bytes_, bytes);
      blocks_.push_back(Block{std::make_unique_for_overwrite<std::byte[]>(size), size});
    }
  }
  std::size_t block_bytes_;
  std::vector<Block> blocks_;
  std::size_t current_{0U};
  std::size_t used_{0U};
};

}  // namespace manyforge::program_engine::link_input
