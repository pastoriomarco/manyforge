// Copyright 2026 Marco Pastorio
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// Host access to a message's uint8[] field (rosidl::Buffer on Lyrical).
//
// Isaac ROS 5.x nodes publish image and tensor data in CUDA-backed buffers.
// Inside the perception container (one component_container_mt, intra-process
// on) rclcpp hands every subscriber the publisher's own message, whatever the
// subscription's `acceptable_buffer_backends` says; that option only steers
// the RMW between processes. So every ManyForge node in the container reads
// uint8[] fields through these helpers, never through the implicit
// std::vector conversion or data(), which throw for a non-CPU buffer.
#pragma once

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include <rosidl_buffer/buffer.hpp>

namespace manyforge::perception
{

using ByteBuffer = rosidl::Buffer<std::uint8_t>;

/// A field in device memory could not be copied to the host (a CUDA error of
/// the backend). Callers refuse the message typed; it never escapes a callback.
class DeviceCopyFailed final : public std::runtime_error
{
public:
  using std::runtime_error::runtime_error;
};

/// The field's bytes as a host vector: a copy for every backend (CPU: a plain
/// vector copy; another backend: one device-to-host copy, ordered after the
/// producer's write by the backend). Throws DeviceCopyFailed.
inline std::vector<std::uint8_t> HostCopy(const ByteBuffer & field)
{
  try {
    return field.to_vector();
  } catch (const std::runtime_error & error) {
    throw DeviceCopyFailed("device-to-host copy of a " + field.get_backend_type() +
            " buffer failed: " + error.what());
  }
}

/// The field's bytes in host memory, kept alive by the result. A CPU field is
/// aliased (no copy; `owner` keeps its message alive); another backend is
/// copied once (HostCopy). Throws DeviceCopyFailed.
template<typename Message>
std::shared_ptr<const std::vector<std::uint8_t>> HostBytes(
  const std::shared_ptr<const Message> & owner, const ByteBuffer & field)
{
  if (field.get_backend_type() == "cpu") {
    return {owner, &static_cast<const std::vector<std::uint8_t> &>(field)};
  }
  return std::make_shared<const std::vector<std::uint8_t>>(HostCopy(field));
}

}  // namespace manyforge::perception
