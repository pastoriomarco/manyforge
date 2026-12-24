#pragma once

#include <cstddef>

namespace manyforge::core {

/// Maximum serialized bytes in one saved signal recording.
inline constexpr std::size_t kSignalRecordingBytes = 4U * 1024U * 1024U;

}  // namespace manyforge::core
