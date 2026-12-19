#pragma once

#include <manyforge_core/types/geometry.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace manyforge::occupancy_monitor {

/// The depth encodings the map reads: millimetres in 16 bits (RealSense
/// `16UC1`, also `mono16`) and metres in 32-bit floats (`32FC1`, Isaac Sim).
enum class DepthEncoding : std::uint8_t { kMillimetres16, kMetres32 };

[[nodiscard]] std::optional<DepthEncoding> DepthEncodingOf(std::string_view ros_encoding);

/// One depth image in host memory (row-major, `step` bytes per row).
struct DepthImageView final {
  std::uint32_t width{};
  std::uint32_t height{};
  std::uint32_t step{};
  DepthEncoding encoding{};
  bool big_endian{};
  std::span<const std::uint8_t> data;
};

/// A pinhole camera and its image size, from camera_info's projection `p`
/// (fx 0 cx 0 / 0 fy cy 0 / 0 0 1 0), which describes the rectified image
/// the depth topics carry (`k` describes the raw sensor; for a monocular
/// depth stream they agree). Depth is along the optical axis (+z), as in ROS
/// optical frames.
struct PinholeIntrinsics final {
  double fx{};
  double fy{};
  double cx{};
  double cy{};
  std::uint32_t width{};
  std::uint32_t height{};
  friend bool operator==(const PinholeIntrinsics &, const PinholeIntrinsics &) = default;
};

enum class DeprojectionError : std::uint8_t {
  kNone,
  /// Zero or non-finite focal lengths or centre.
  kInvalidIntrinsics,
  /// Image size differs from camera_info's, or `step`/data is too short.
  kSizeMismatch,
};

/// The image-space filter before deprojection.
struct DepthSampling final {
  /// Every `decimation`-th pixel in each direction (2-D).
  std::uint32_t decimation{1};
  /// Samples whose depth value (optical Z) is below this are left out. (The
  /// maximum range is the core's, along the ray: Euclidean.)
  double min_range_m{};
  /// Flying-pixel (edge) filter: a sample is left out when a direct
  /// neighbour (one pixel left, right, up or down) with a return differs
  /// from it by more than this fraction of its depth. 0 turns it off.
  double edge_jump_ratio{};
};

/// The largest image the map reads (bytes of one depth image).
inline constexpr std::size_t kMaxDepthImageBytes = 64U * 1024U * 1024U;

/// Points in `pose`'s parent frame (the cell frame): each sampled pixel
/// with a depth return that passes the filter, deprojected in the optical
/// frame and moved by `pose` (cell from optical at the image stamp). Pixels
/// without a return (zero, non-finite or negative) carry no information and
/// are left out. Points beyond the sensor's maximum range are kept: the
/// updater clears their ray up to the range and marks nothing. `out` is
/// cleared first and keeps its capacity (no allocation once grown).
DeprojectionError Deproject(const DepthImageView &image, const PinholeIntrinsics &intrinsics,
                            const DepthSampling &sampling, const core::Pose3DTO &pose,
                            std::vector<core::Vector3DTO> &out);

/// `pose` applied to `point` (rotation, then translation).
[[nodiscard]] core::Vector3DTO Transform(const core::Pose3DTO &pose, const core::Vector3DTO &point);
/// `a * b`: the pose `b` (given in `a`'s child frame) in `a`'s parent frame.
[[nodiscard]] core::Pose3DTO Compose(const core::Pose3DTO &a, const core::Pose3DTO &b);

}  // namespace manyforge::occupancy_monitor
