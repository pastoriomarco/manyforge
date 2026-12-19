#pragma once

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/geometry.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::occupancy_monitor {

/// One camera that feeds the map: one updater (OD-649).
struct OccupancyCameraSettings final {
  /// The camera component.
  std::string component_id;
  /// The camera's lane (`mock`, `isaac`, `real`). One map's cameras share a
  /// stamp domain: Real and Isaac cameras are not mixed (Isaac stamps are
  /// sim time).
  std::string lane;
  /// The compiled optical frame of its depth images (prefix + link).
  std::string optical_frame;
  /// Absolute raw depth image and its camera_info topics (the driver's
  /// unaligned depth on Real, the simulator's depth on Isaac); both empty for
  /// a camera without streams (Mock): the map then gets nothing from it.
  std::string depth_topic;
  std::string camera_info_topic;
  /// Samples whose depth (optical Z, the image value) is below this are left
  /// out (sensor noise at the window).
  double min_range_m{};
  /// Rays longer than this (Euclidean, from the optical centre) clear up to
  /// it and mark nothing (the core's `max_range_m`).
  double max_range_m{};
  /// The mask's padding and scale (MoveIt's `padding_offset`/`padding_scale`).
  double padding_m{};
  double scale{1.0};
  /// Every `decimation`-th pixel in each image direction (2-D, in image
  /// space, before deprojection).
  std::uint32_t decimation{1};
  /// Flying-pixel (edge) filter: a sample whose depth differs from a direct
  /// neighbour's by more than this fraction of its depth is left out.
  double edge_jump_ratio{};
  /// At most this many of the camera's images are integrated per second
  /// (stamp-paced); in between the newest image replaces the waiting one.
  double max_rate_hz{};
  /// The camera rides on the robot (an attachment mounts it): its images
  /// are skipped while its optical frame moves faster than the limits
  /// below (motion gating, from TF at the stamp and 50 ms before).
  bool moving_mount{};
  /// Motion gate limits; 0 = off.
  double max_speed_m_s{};
  double max_angular_speed_rad_s{};
  /// The compiler's one calibration check: false for a Real camera without an
  /// accepted hand-eye record while its `require_accepted_handeye` is on. An
  /// untrusted camera's frames are dropped (`pose_not_calibrated`).
  bool pose_trusted{};
};

/// What a failure of the viewer's bridge process (it exited, did not start
/// or did not stop) does to the component (OD-649 D6): `report_only` (the
/// default) shows it as the `viewer_bridge` detail only, the map keeps
/// serving; `component_fault` makes it the component's fault (or, for a
/// start, Prepare's and Recover's failure).
enum class ViewerFailure : std::uint8_t {
  kReportOnly = 0,
  kComponentFault,
};

/// The effective settings of a `manyforge.occupancy_map` component: its
/// model's adapter row with the compiled Deployment settings set over it, and
/// the cell frame.
struct OccupancyMapSettings final {
  /// The map's frame: the compiled cell frame.
  std::string frame;
  double resolution_m{};
  /// Half-open cell-frame bounds: the map's extent.
  core::Vector3DTO min_m;
  core::Vector3DTO max_m;
  /// OctoMap node ceiling (internal nodes included), per tree: the working
  /// tree, a removal's survivor tree and each retained snapshot may each
  /// hold this many.
  std::size_t max_nodes{};
  /// A changed map is published at most once per period, by image stamps
  /// (Config::publish_period_ns).
  double publish_period_s{};
  /// A camera stream is fresh while a depth image arrived this recently.
  double stream_budget_s{};
  /// How long occupied space no camera sees again stays: none = permanent
  /// (`retention: permanent`), else `retention: expire` after
  /// `retention_s` seconds (stamp domain).
  std::optional<double> retention_s;
  /// At the node ceiling: drop the longest-unseen occupied space first
  /// (`evict_oldest`) or refuse the update (`refuse`).
  bool evict_oldest_at_capacity{true};
  /// Whether the host masks the known scene objects too.
  bool mask_scene_objects{};
  /// OctoMap's sensor model (Config::prob_hit ... occupancy_threshold).
  double prob_hit{0.7};
  double prob_miss{0.4};
  double clamp_min{0.1192};
  double clamp_max{0.971};
  double occupancy_threshold{0.5};
  /// Clear old evidence inside the robot, tool and attachment bodies
  /// (Config::clear_robot_volume).
  bool clear_robot_volume{true};
  /// Setting `viewer_failure`.
  ViewerFailure viewer_failure{ViewerFailure::kReportOnly};
  std::vector<OccupancyCameraSettings> cameras;
};

/// The bounds this parser holds the settings to.
inline constexpr std::size_t kMaxOccupancyCameras = 8;
inline constexpr double kMinResolutionM = 0.005;
inline constexpr double kMaxResolutionM = 0.5;
inline constexpr double kMaxBoundM = 100.0;
inline constexpr double kMinNodes = 1'000.0;
inline constexpr double kMaxNodes = 4'000'000.0;
/// OctoMap's ray buffer (KeyRay::maxSize): the bounds' Manhattan extent in
/// voxels must stay below it, and each bound within the key range
/// (resolution x 2^15 either side of the origin).
inline constexpr double kMaxRayKeys = 100'000.0;
inline constexpr double kKeyHalfRange = 32'768.0;

/// Whether the bounds fit OctoMap's key range and ray buffer at this
/// resolution (what the core checks at Create).
[[nodiscard]] bool OccupancyBoundsFit(double resolution_m, const core::Vector3DTO &min_m,
                                      const core::Vector3DTO &max_m) noexcept;

/// Gives a camera's topic as an absolute name (a relative one is in the
/// camera component's namespace); throws std::invalid_argument when it can't.
using TopicResolver =
    std::function<std::string(const std::string &camera_id, const std::string &topic)>;

/// Parses the effective row; throws std::invalid_argument naming the setting
/// when one is missing or out of range (the registry reports
/// `component_adapter_invalid`). `resolve` makes each topic absolute.
[[nodiscard]] OccupancyMapSettings occupancy_map_settings(
    const content_identity::CanonicalValue &row, const TopicResolver &resolve);

/// The settings as the row `occupancy_map_settings` reads back unchanged
/// (absolute topics): the seam if the map ever runs in its own process.
[[nodiscard]] content_identity::CanonicalValue occupancy_map_settings_row(
    const OccupancyMapSettings &settings);

}  // namespace manyforge::occupancy_monitor
