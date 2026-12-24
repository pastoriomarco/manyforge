#include <manyforge_occupancy_monitor/occupancy_settings.hpp>

#include <cmath>
#include <initializer_list>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace manyforge::occupancy_monitor {
namespace {

using content_identity::CanonicalValue;
using Object = CanonicalValue::Object;
using Array = CanonicalValue::Array;

[[noreturn]] void refuse(const std::string &name, const std::string_view what) {
  throw std::invalid_argument("the occupancy map's " + name + " " + std::string(what));
}

/// The prefix of a top-level setting (a named object, so `setting` never
/// binds a temporary).
const std::string kTopLevel;

const CanonicalValue &setting(const CanonicalValue &row, const std::string &prefix,
                              const std::string_view name) {
  const auto *value = row.find_object_member(name);
  if (value == nullptr) refuse(prefix + std::string(name), "is missing");
  return *value;
}

std::string text(const CanonicalValue &row, const std::string &prefix, const std::string_view name,
                 const bool may_be_empty = false) {
  const auto &value = setting(row, prefix, name);
  if (!value.is_string() || (!may_be_empty && value.as_string().empty()) ||
      value.as_string().find_first_of(" \t\r\n") != std::string::npos)
    refuse(prefix + std::string(name), "must be a name without spaces");
  return value.as_string();
}

double number(const CanonicalValue &value, const std::string &name, const double minimum,
              const double maximum) {
  if (!value.is_number() || !std::isfinite(value.as_number()) || value.as_number() < minimum ||
      value.as_number() > maximum) {
    std::ostringstream message;
    message << "must be in [" << minimum << ", " << maximum << "]";
    refuse(name, message.str());
  }
  return value.as_number();
}

double number(const CanonicalValue &row, const std::string &prefix, const std::string_view name,
              const double minimum, const double maximum) {
  return number(setting(row, prefix, name), prefix + std::string(name), minimum, maximum);
}

double integer(const CanonicalValue &row, const std::string &prefix, const std::string_view name,
               const double minimum, const double maximum) {
  const auto value = number(row, prefix, name, minimum, maximum);
  if (value != std::floor(value)) refuse(prefix + std::string(name), "must be an integer");
  return value;
}

bool flag(const CanonicalValue &row, const std::string &prefix, const std::string_view name) {
  const auto &value = setting(row, prefix, name);
  if (!value.is_bool()) refuse(prefix + std::string(name), "must be true or false");
  return value.as_bool();
}

core::Vector3DTO point(const CanonicalValue &row, const std::string_view name) {
  const auto &value = setting(row, kTopLevel, name);
  if (!value.is_array() || value.as_array().size() != 3U)
    refuse(std::string(name), "must be [x, y, z] in metres");
  const auto &xyz = value.as_array();
  const auto coordinate = [&](const std::size_t index) {
    return number(xyz[index], std::string(name), -kMaxBoundM, kMaxBoundM);
  };
  return {coordinate(0), coordinate(1), coordinate(2)};
}

CanonicalValue vector_value(const core::Vector3DTO &value) {
  return CanonicalValue(Array{CanonicalValue(value.x_m), CanonicalValue(value.y_m),
                              CanonicalValue(value.z_m)});
}

}  // namespace

bool OccupancyBoundsFit(const double resolution_m, const core::Vector3DTO &min_m,
                        const core::Vector3DTO &max_m) noexcept {
  const auto limit = resolution_m * kKeyHalfRange;
  double steps = 0.0;
  for (const auto &[low, high] : {std::pair{min_m.x_m, max_m.x_m}, std::pair{min_m.y_m, max_m.y_m},
                                  std::pair{min_m.z_m, max_m.z_m}}) {
    if (!(low >= -limit && high < limit)) return false;
    steps += std::ceil((high - low) / resolution_m) + 1.0;
  }
  return steps + 2.0 < kMaxRayKeys;
}

OccupancyMapSettings occupancy_map_settings(const CanonicalValue &row,
                                            const TopicResolver &resolve) {
  if (!row.is_object()) refuse("adapter row", "is not an object");
  OccupancyMapSettings settings;
  settings.frame = text(row, "", "frame");
  settings.resolution_m = number(row, "", "resolution_m", kMinResolutionM, kMaxResolutionM);
  settings.min_m = point(row, "min_m");
  settings.max_m = point(row, "max_m");
  if (!(settings.min_m.x_m < settings.max_m.x_m && settings.min_m.y_m < settings.max_m.y_m &&
        settings.min_m.z_m < settings.max_m.z_m))
    refuse("min_m", "must be below max_m on every axis");
  if (!OccupancyBoundsFit(settings.resolution_m, settings.min_m, settings.max_m))
    refuse("max_m", "spans more voxels than OctoMap's key range or ray buffer at this resolution");
  settings.max_nodes =
      static_cast<std::size_t>(integer(row, "", "max_nodes", kMinNodes, kMaxNodes));
  settings.publish_period_s = number(row, "", "publish_period_s", 0.05, 10.0);
  settings.stream_budget_s = number(row, "", "stream_budget_s", 0.001, 60.0);
  const auto retention = text(row, "", "retention");
  if (retention == "expire")
    settings.retention_s = number(row, "", "retention_s", 0.1, 86'400.0);
  else if (retention != "permanent")
    refuse("retention", "must be permanent or expire");
  else if (row.find_object_member("retention_s") != nullptr)
    refuse("retention_s", "is only for retention expire");
  const auto at_capacity = text(row, "", "at_capacity");
  if (at_capacity != "evict_oldest" && at_capacity != "refuse")
    refuse("at_capacity", "must be evict_oldest or refuse");
  settings.evict_oldest_at_capacity = at_capacity == "evict_oldest";
  settings.mask_scene_objects = flag(row, "", "mask_scene_objects");
  settings.prob_hit = number(row, "", "prob_hit", 0.51, 0.99);
  settings.prob_miss = number(row, "", "prob_miss", 0.01, 0.49);
  settings.clamp_min = number(row, "", "clamp_min", 0.001, 0.49);
  settings.clamp_max = number(row, "", "clamp_max", 0.51, 0.999);
  settings.occupancy_threshold = number(row, "", "occupancy_threshold", 0.5, 0.99);
  if (!(settings.occupancy_threshold < settings.clamp_max))
    refuse("occupancy_threshold", "must be below clamp_max");
  settings.clear_robot_volume = flag(row, "", "clear_robot_volume");
  const auto viewer_failure = text(row, "", "viewer_failure");
  if (viewer_failure != "report_only" && viewer_failure != "component_fault")
    refuse("viewer_failure", "must be report_only or component_fault");
  settings.viewer_failure = viewer_failure == "component_fault" ? ViewerFailure::kComponentFault
                                                                : ViewerFailure::kReportOnly;
  const auto &cameras = setting(row, kTopLevel, "cameras");
  if (!cameras.is_array() || cameras.as_array().empty() ||
      cameras.as_array().size() > kMaxOccupancyCameras)
    refuse("cameras", "must list 1 to " + std::to_string(kMaxOccupancyCameras) + " cameras");
  std::set<std::string, std::less<>> seen;
  for (std::size_t index = 0; index != cameras.as_array().size(); ++index) {
    const auto &entry = cameras.as_array()[index];
    const auto prefix = "cameras[" + std::to_string(index) + "].";
    if (!entry.is_object()) refuse("cameras[" + std::to_string(index) + "]", "is not an object");
    OccupancyCameraSettings camera;
    camera.component_id = text(entry, prefix, "component_id");
    if (!seen.insert(camera.component_id).second)
      refuse(prefix + "component_id", "names a camera twice");
    camera.lane = text(entry, prefix, "lane");
    if (camera.lane != "mock" && camera.lane != "isaac" && camera.lane != "real")
      refuse(prefix + "lane", "must be mock, isaac or real");
    camera.optical_frame = text(entry, prefix, "optical_frame");
    const auto depth = text(entry, prefix, "depth_topic", true);
    const auto info = text(entry, prefix, "camera_info_topic", true);
    // Mock cameras have no streams; every other lane's camera has both.
    if (depth.empty() != (camera.lane == "mock") || info.empty() != (camera.lane == "mock"))
      refuse(prefix + "depth_topic",
             "and camera_info_topic must both be empty on Mock and both be set otherwise");
    if (!depth.empty()) {
      camera.depth_topic = resolve(camera.component_id, depth);
      camera.camera_info_topic = resolve(camera.component_id, info);
    }
    camera.min_range_m = number(entry, prefix, "min_range_m", 0.0, 5.0);
    camera.max_range_m = number(entry, prefix, "max_range_m", 0.05, 20.0);
    if (!(camera.min_range_m < camera.max_range_m))
      refuse(prefix + "min_range_m", "must be below max_range_m");
    camera.padding_m = number(entry, prefix, "padding_m", 0.0, 0.5);
    camera.scale = number(entry, prefix, "scale", 1.0, 2.0);
    camera.decimation =
        static_cast<std::uint32_t>(integer(entry, prefix, "decimation", 1.0, 16.0));
    camera.edge_jump_ratio = number(entry, prefix, "edge_jump_ratio", 0.0, 1.0);
    camera.max_rate_hz = number(entry, prefix, "max_rate_hz", 0.1, 60.0);
    camera.moving_mount = flag(entry, prefix, "moving_mount");
    camera.max_speed_m_s = number(entry, prefix, "max_speed_m_s", 0.0, 10.0);
    camera.max_angular_speed_rad_s = number(entry, prefix, "max_angular_speed_rad_s", 0.0, 20.0);
    camera.pose_trusted = flag(entry, prefix, "pose_trusted");
    settings.cameras.push_back(std::move(camera));
  }
  bool real = false;
  bool isaac = false;
  for (const auto &camera : settings.cameras) {
    real |= camera.lane == "real";
    isaac |= camera.lane == "isaac";
  }
  if (real && isaac) refuse("cameras", "mix Real and Isaac cameras (two stamp domains)");
  return settings;
}

CanonicalValue occupancy_map_settings_row(const OccupancyMapSettings &settings) {
  Array cameras;
  for (const auto &camera : settings.cameras)
    cameras.emplace_back(Object{
        {"camera_info_topic", CanonicalValue(camera.camera_info_topic)},
        {"component_id", CanonicalValue(camera.component_id)},
        {"decimation", CanonicalValue(static_cast<double>(camera.decimation))},
        {"depth_topic", CanonicalValue(camera.depth_topic)},
        {"edge_jump_ratio", CanonicalValue(camera.edge_jump_ratio)},
        {"lane", CanonicalValue(camera.lane)},
        {"max_angular_speed_rad_s", CanonicalValue(camera.max_angular_speed_rad_s)},
        {"max_range_m", CanonicalValue(camera.max_range_m)},
        {"max_rate_hz", CanonicalValue(camera.max_rate_hz)},
        {"max_speed_m_s", CanonicalValue(camera.max_speed_m_s)},
        {"min_range_m", CanonicalValue(camera.min_range_m)},
        {"moving_mount", CanonicalValue(camera.moving_mount)},
        {"optical_frame", CanonicalValue(camera.optical_frame)},
        {"padding_m", CanonicalValue(camera.padding_m)},
        {"pose_trusted", CanonicalValue(camera.pose_trusted)},
        {"scale", CanonicalValue(camera.scale)},
    });
  Object row{
      {"at_capacity",
       CanonicalValue(settings.evict_oldest_at_capacity ? "evict_oldest" : "refuse")},
      {"cameras", CanonicalValue(std::move(cameras))},
      {"clamp_max", CanonicalValue(settings.clamp_max)},
      {"clamp_min", CanonicalValue(settings.clamp_min)},
      {"clear_robot_volume", CanonicalValue(settings.clear_robot_volume)},
      {"frame", CanonicalValue(settings.frame)},
      {"mask_scene_objects", CanonicalValue(settings.mask_scene_objects)},
      {"max_m", vector_value(settings.max_m)},
      {"max_nodes", CanonicalValue(static_cast<double>(settings.max_nodes))},
      {"min_m", vector_value(settings.min_m)},
      {"occupancy_threshold", CanonicalValue(settings.occupancy_threshold)},
      {"prob_hit", CanonicalValue(settings.prob_hit)},
      {"prob_miss", CanonicalValue(settings.prob_miss)},
      {"publish_period_s", CanonicalValue(settings.publish_period_s)},
      {"resolution_m", CanonicalValue(settings.resolution_m)},
      {"retention", CanonicalValue(settings.retention_s ? "expire" : "permanent")},
      {"stream_budget_s", CanonicalValue(settings.stream_budget_s)},
      {"viewer_failure",
       CanonicalValue(settings.viewer_failure == ViewerFailure::kComponentFault
                          ? "component_fault"
                          : "report_only")},
  };
  // The value orders its members itself (RFC 8785).
  if (settings.retention_s) row.emplace_back("retention_s", CanonicalValue(*settings.retention_s));
  return CanonicalValue(std::move(row));
}

}  // namespace manyforge::occupancy_monitor
