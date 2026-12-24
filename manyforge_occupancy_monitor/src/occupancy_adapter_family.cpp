// The occupancy map adapter family `occupancy_map` (OD-649): one library,
// registered in the ament resource index `manyforge_component_adapters`. A
// `kind: sensor` model with sensor type `occupancy_map` names it in its one
// adapter row (a sensor has no lane); the compiled Deployment settings
// arrive set over the row. The map runs in the execution host on one non-RT
// thread; the host reads it, masks, clears and resets it through
// `occupancy_map`; the adapter shows it in the viewer: it publishes the
// occupied leaves on `<namespace>/occupancy_voxels` (sensor_msgs/PointCloud2)
// while its bridge process (pointcloud_source.launch.py, mode:=voxels)
// subscribes, which the bridge does only while a Composer viewer wants the
// map; the bridge posts them as MFOB VOXELS packets. No HTTP in the host.

#include <manyforge_occupancy_monitor/mask_bodies.hpp>
#include <manyforge_occupancy_monitor/occupancy_map_adapter.hpp>
#include <manyforge_roboplan/component_adapter_registry.hpp>
#include <manyforge_roboplan/controller_launch_artifacts.hpp>
#include <rclcpp/rclcpp.hpp>

#include "ros_depth_camera_link.hpp"

#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace {

manyforge::roboplan_backend::ComponentAdapters make_occupancy_map_adapter(
    const manyforge::roboplan_backend::ComponentAdapterContext &context) {
  using namespace manyforge::occupancy_monitor;
  using manyforge::content_identity::CanonicalValue;
  using manyforge::roboplan_backend::controller_runtime_namespace;
  if (context.cell_frame_id.empty())
    throw manyforge::core::ProblemError("frame", manyforge::core::ProblemKind::missing);
  // The map's frame is the compiled cell frame; a camera's relative topic is
  // in its component's namespace.
  auto row = context.lane_row.as_object();
  row.emplace_back("frame", CanonicalValue(context.cell_frame_id));
  auto settings = occupancy_map_settings(
      CanonicalValue(std::move(row)), [](const std::string &camera, const std::string &topic) {
        return topic.front() == '/' ? topic : controller_runtime_namespace(camera) + "/" + topic;
      });
  // The viewer: only where the host's processes reach a Composer
  // (MANYFORGE_COMPOSER_URL, which the bridge reads and checks itself) and
  // ROS entities have their owner.
  const bool viewer = std::getenv("MANYFORGE_COMPOSER_URL") != nullptr &&
                      context.start_process && context.ros_entity_owner &&
                      !context.ros_namespace.empty();
  const auto viewer_topic = viewer ? context.ros_namespace + "/occupancy_voxels" : std::string();
  ViewerBridge bridge;
  if (viewer) {
    std::ostringstream resolution;
    resolution << std::setprecision(std::numeric_limits<double>::max_digits10)
               << settings.resolution_m;
    bridge.start_process = context.start_process;
    bridge.command = {"manyforge_ros_bringup",
                      "pointcloud_source.launch.py",
                      {"namespace:=" + context.ros_namespace, "topic:=" + viewer_topic,
                       "source_frame_id:=" + context.cell_frame_id,
                       "cell_id:=" + context.cell_id,
                       "max_points:=" + std::to_string(ViewerMaxVoxels(settings)),
                       // The host publishes at most once per second.
                       "minimum_period_s:=0.0", "mode:=voxels",
                       "resolution_m:=" + resolution.str()}};
  }
  auto link = std::make_shared<RosDepthCameraLink>(context.node, settings, context.clock,
                                                   context.ros_entity_owner, viewer_topic);
  MonitorPorts ports;
  // The clock of the stamps: the ROS time of the node the link subscribes
  // on (system time; sim time where it follows /clock), the clock its TF
  // buffer and the camera drivers stamp with; it follows a rebind.
  ports.stamp_now_ns = [link] { return link->StampNow(); };
  ports.steady_now_ns = [] {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  };
  // The coordinator's clock, which stamps State: an owner failure's onset.
  ports.component_now_ns = [clock = context.clock] { return clock->now(); };
  ports.drop_reason_changed = [cameras = settings.cameras,
                               logger = rclcpp::get_logger("occupancy_map." +
                                                           context.component_id.value())](
                                  const std::size_t camera, const FrameDrop reason,
                                  const std::string &detail) {
    RCLCPP_WARN(logger, "camera %s: images dropped: %s%s%s", cameras[camera].component_id.c_str(),
                std::string(FrameDropName(reason)).c_str(), detail.empty() ? "" : " ",
                detail.c_str());
  };
  // A mask refused (or, `stale`, dropped by a Clear after the stamp clock
  // ran back), once per refusal: the map is left unmasked and integrates
  // nothing until a valid mask is set (fail closed). A stale SetMask
  // changes nothing and is not reported.
  ports.mask_refused = [logger = rclcpp::get_logger("occupancy_map." +
                                                    context.component_id.value())](
                           const manyforge::roboplan_backend::OccupancyMaskRefusal refusal,
                           const std::uint64_t world_revision) {
    RCLCPP_WARN(logger,
                "mask of world revision %llu refused (%s): nothing is integrated until a "
                "valid mask is set",
                static_cast<unsigned long long>(world_revision),
                std::string(MaskRefusalName(refusal)).c_str());
  };
  // An applied Clear or Load and each publication (at most one per
  // publish period) change the component's details.
  ports.state_changed = [] { manyforge::core::NotifyComponentChange(); };
  auto adapter = std::make_shared<OccupancyMapAdapter>(
      std::move(settings), link, std::move(ports), context.occupancy_map_readers,
      viewer ? std::shared_ptr<IViewerTopic>(link) : nullptr, std::move(bridge));
  manyforge::roboplan_backend::ComponentAdapters made{
      adapter, {}, std::nullopt, std::nullopt, context.ros_entity_owner ? link : nullptr};
  made.occupancy_map = adapter;
  return made;
}

// In-host (its viewer bridge is a component process the adapter starts) and
// no ros2_control lane: no launch contribution.
constexpr manyforge::roboplan_backend::ComponentAdapterFamily kFamily{
    "occupancy_map", &make_occupancy_map_adapter, nullptr, nullptr};

}  // namespace

extern "C" const manyforge::roboplan_backend::ComponentAdapterFamily *
manyforge_component_adapter_family() {
  return &kFamily;
}
