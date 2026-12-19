#include <manyforge_roboplan/roboplan_occupancy_map.hpp>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>

namespace manyforge::roboplan_backend {

std::shared_ptr<const RoboPlanOccupancyMap> RoboPlanOccupancyMap::Create(
    std::span<const std::uint8_t> serialized) {
  if (serialized.empty()) {
    throw std::invalid_argument("occupancy map needs its serialized bytes");
  }
  const int descriptor =
      ::memfd_create("manyforge-occupancy-map", MFD_CLOEXEC | MFD_ALLOW_SEALING);
  if (descriptor < 0) {
    throw std::runtime_error("could not create the occupancy map memfd: " +
                             std::string(std::strerror(errno)));
  }
  std::shared_ptr<const RoboPlanOccupancyMap> map(
      new RoboPlanOccupancyMap(serialized.size(), descriptor));
  std::size_t offset = 0U;
  while (offset < serialized.size()) {
    const auto written =
        ::write(descriptor, serialized.data() + offset, serialized.size() - offset);
    if (written < 0 && errno == EINTR) continue;
    if (written <= 0) {
      throw std::runtime_error("could not write the occupancy map memfd: " +
                               std::string(std::strerror(errno)));
    }
    offset += static_cast<std::size_t>(written);
  }
  // Sealed before any worker sees it: the bytes a worker reads are the bytes
  // written here.
  if (::fcntl(descriptor, F_ADD_SEALS,
              F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE) != 0) {
    throw std::runtime_error("could not seal the occupancy map memfd: " +
                             std::string(std::strerror(errno)));
  }
  return map;
}

RoboPlanOccupancyMap::RoboPlanOccupancyMap(std::size_t size_bytes,
                                           int descriptor) noexcept
    : size_bytes_(size_bytes), descriptor_(descriptor) {}

RoboPlanOccupancyMap::~RoboPlanOccupancyMap() { static_cast<void>(::close(descriptor_)); }

}  // namespace manyforge::roboplan_backend
