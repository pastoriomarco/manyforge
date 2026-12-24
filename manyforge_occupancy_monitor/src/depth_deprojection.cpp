#include <manyforge_occupancy_monitor/depth_deprojection.hpp>

#include <bit>
#include <cmath>
#include <cstring>
#include <type_traits>

namespace manyforge::occupancy_monitor {
namespace {

template <typename T>
T Load(const std::uint8_t *bytes, const bool swap) {
  using Word = std::conditional_t<sizeof(T) == 2, std::uint16_t, std::uint32_t>;
  Word word;
  std::memcpy(&word, bytes, sizeof(word));
  if (swap) {
    if constexpr (sizeof(Word) == 2)
      word = __builtin_bswap16(word);
    else
      word = __builtin_bswap32(word);
  }
  return std::bit_cast<T>(word);
}

}  // namespace

std::optional<DepthEncoding> DepthEncodingOf(const std::string_view ros_encoding) {
  if (ros_encoding == "16UC1" || ros_encoding == "mono16") return DepthEncoding::kMillimetres16;
  if (ros_encoding == "32FC1") return DepthEncoding::kMetres32;
  return std::nullopt;
}

DeprojectionError Deproject(const DepthImageView &image, const PinholeIntrinsics &intrinsics,
                            const DepthSampling &sampling, const core::Pose3DTO &pose,
                            std::vector<core::Vector3DTO> &out) {
  out.clear();
  if (!(std::isfinite(intrinsics.fx) && std::isfinite(intrinsics.fy) && intrinsics.fx != 0.0 &&
        intrinsics.fy != 0.0 && std::isfinite(intrinsics.cx) && std::isfinite(intrinsics.cy)) ||
      sampling.decimation == 0U)
    return DeprojectionError::kInvalidIntrinsics;
  const std::size_t pixel = image.encoding == DepthEncoding::kMillimetres16 ? 2U : 4U;
  if (image.width != intrinsics.width || image.height != intrinsics.height ||
      image.step < image.width * pixel ||
      image.data.size() < static_cast<std::size_t>(image.step) * image.height)
    return DeprojectionError::kSizeMismatch;
  const bool swap = image.big_endian != (std::endian::native == std::endian::big);
  // Depth in metres at (u, v); 0 for no return.
  const auto depth_at = [&](const std::uint32_t u, const std::uint32_t v) -> double {
    const auto *at = image.data.data() + static_cast<std::size_t>(v) * image.step + u * pixel;
    if (image.encoding == DepthEncoding::kMillimetres16)
      return 1e-3 * Load<std::uint16_t>(at, swap);
    const double metres = Load<float>(at, swap);
    return std::isfinite(metres) && metres > 0.0 ? metres : 0.0;
  };
  const auto flying = [&](const std::uint32_t u, const std::uint32_t v, const double depth) {
    if (sampling.edge_jump_ratio <= 0.0) return false;
    const double limit = sampling.edge_jump_ratio * depth;
    const auto jumps = [&](const double neighbour) {
      return neighbour > 0.0 && std::abs(neighbour - depth) > limit;
    };
    return (u > 0U && jumps(depth_at(u - 1U, v))) ||
           (u + 1U < image.width && jumps(depth_at(u + 1U, v))) ||
           (v > 0U && jumps(depth_at(u, v - 1U))) ||
           (v + 1U < image.height && jumps(depth_at(u, v + 1U)));
  };
  const double inverse_fx = 1.0 / intrinsics.fx;
  const double inverse_fy = 1.0 / intrinsics.fy;
  const auto step = sampling.decimation;
  for (std::uint32_t v = 0; v < image.height; v += step) {
    const double y_per_metre = (static_cast<double>(v) - intrinsics.cy) * inverse_fy;
    for (std::uint32_t u = 0; u < image.width; u += step) {
      const double depth = depth_at(u, v);
      if (depth <= 0.0 || depth < sampling.min_range_m || flying(u, v, depth)) continue;
      out.push_back(Transform(
          pose, {(static_cast<double>(u) - intrinsics.cx) * inverse_fx * depth,
                 y_per_metre * depth, depth}));
    }
  }
  return DeprojectionError::kNone;
}

core::Vector3DTO Transform(const core::Pose3DTO &pose, const core::Vector3DTO &p) {
  const auto &q = pose.orientation;
  // v' = v + 2w (u x v) + 2 u x (u x v), u = (x, y, z).
  const double tx = 2.0 * (q.y * p.z_m - q.z * p.y_m);
  const double ty = 2.0 * (q.z * p.x_m - q.x * p.z_m);
  const double tz = 2.0 * (q.x * p.y_m - q.y * p.x_m);
  return {p.x_m + q.w * tx + (q.y * tz - q.z * ty) + pose.position_m.x_m,
          p.y_m + q.w * ty + (q.z * tx - q.x * tz) + pose.position_m.y_m,
          p.z_m + q.w * tz + (q.x * ty - q.y * tx) + pose.position_m.z_m};
}

core::Pose3DTO Compose(const core::Pose3DTO &a, const core::Pose3DTO &b) {
  const auto &p = a.orientation;
  const auto &q = b.orientation;
  core::Pose3DTO result;
  result.position_m = Transform(a, b.position_m);
  result.orientation = {p.w * q.x + p.x * q.w + p.y * q.z - p.z * q.y,
                        p.w * q.y - p.x * q.z + p.y * q.w + p.z * q.x,
                        p.w * q.z + p.x * q.y - p.y * q.x + p.z * q.w,
                        p.w * q.w - p.x * q.x - p.y * q.y - p.z * q.z};
  return result;
}

}  // namespace manyforge::occupancy_monitor
