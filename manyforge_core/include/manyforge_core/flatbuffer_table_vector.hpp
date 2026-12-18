#pragma once

// A FlatBuffers vector of tables written one element at a time, without an
// allocation per vector: the element offsets go on one stack per thread that
// every writer shares (core's I/O rule outcomes, the host's replies).

#include <flatbuffers/flatbuffers.h>

#include <cstddef>
#include <utility>
#include <vector>

namespace manyforge::core {

/// The offsets of the vectors of tables being written on this thread: nested
/// vectors push above their parent's entries and pop back. The one stack per
/// thread for every TableVector (a writer may reserve it once), kept from one
/// message to the next.
[[nodiscard]] std::vector<flatbuffers::Offset<void>>& OffsetStack();

/// A vector of `count` tables, each written by `write(i)`. The stack is
/// restored when `write` throws.
template <class T, class F>
[[nodiscard]] flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<T>>> TableVector(
    flatbuffers::FlatBufferBuilder& fbb, const std::size_t count, F&& write) {
  auto& stack = OffsetStack();
  const std::size_t base = stack.size();
  try {
    for (std::size_t i = 0U; i < count; ++i) stack.push_back(flatbuffers::Offset<void>(write(i).o));
  } catch (...) {
    stack.resize(base);
    throw;
  }
  const auto vector = fbb.CreateVector(reinterpret_cast<const flatbuffers::Offset<T>*>(stack.data() + base), count);
  stack.resize(base);
  return vector;
}

}  // namespace manyforge::core
