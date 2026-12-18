#include <manyforge_core/flatbuffer_table_vector.hpp>

namespace manyforge::core {

std::vector<flatbuffers::Offset<void>>& OffsetStack() {
  thread_local std::vector<flatbuffers::Offset<void>> stack;
  return stack;
}

}  // namespace manyforge::core
