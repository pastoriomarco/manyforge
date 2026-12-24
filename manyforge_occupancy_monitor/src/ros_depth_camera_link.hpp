#pragma once

#include <manyforge_core/time/iclock.hpp>
#include <manyforge_occupancy_monitor/occupancy_map_adapter.hpp>
#include <manyforge_roboplan/adapter_transport_consumer.hpp>
#include <rclcpp/rclcpp.hpp>

#include <atomic>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

namespace tf2 {
class BufferCore;
}
namespace manyforge::ros2_control_execution {
class Ros2TransportResources;
}

namespace manyforge::occupancy_monitor {

/// IDepthCameraLink on the host's adapter node: one depth image and one
/// camera_info subscription per camera with streams (sensor-data QoS,
/// keep_last(1): latest wins at the transport too). A callback only tags
/// the message with its binding and hands it to the inbox (no copy: a
/// device buffer is copied on the map's owner, for the image it selects);
/// it holds the inbox, never the map. Each binding carries its own
/// transforms: the host's shared transform buffer
/// (Ros2TransportResources::transform_buffer) at the exact stamp, never
/// waiting.
///
/// It is also the viewer's topic (IViewerTopic) when `viewer_topic` is
/// set: a sensor_msgs/PointCloud2 publisher (fields x, y, z, size, FLOAT32;
/// the map's frame), made with each binding's subscriptions on the entity
/// owner (so it follows a rebind) and released with them.
class RosDepthCameraLink final : public IDepthCameraLink,
                                 public IViewerTopic,
                                 public roboplan_backend::AdapterTransportConsumer {
 public:
  RosDepthCameraLink(rclcpp::Node::SharedPtr node, OccupancyMapSettings settings,
                     std::shared_ptr<core::IClock> clock,
                     std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner = {},
                     std::string viewer_topic = {});

  /// The ROS time of the node it currently subscribes on (the map's stamp
  /// clock, MonitorPorts::stamp_now_ns): it moves with a rebind's node and
  /// transform buffer.
  [[nodiscard]] std::int64_t StampNow() const;

  void Subscribe(std::shared_ptr<OccupancyInbox> inbox) override;
  void Unsubscribe() override;

  [[nodiscard]] bool Subscribed() const override;
  void Publish(std::span<const std::uint8_t> records, std::size_t leaves,
               std::int64_t stamp_ns) override;

  std::shared_ptr<void> Stage(const std::shared_ptr<Owner> &expected,
                              const std::shared_ptr<Owner> &replacement, Gate active) override;
  bool Validate(const std::shared_ptr<void> &staged) const override;
  void Commit(const std::shared_ptr<void> &staged) noexcept override;

 private:
  struct State;
  struct Rebind;
  std::shared_ptr<State> CreateState(
      rclcpp::Node::SharedPtr node,
      std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner,
      std::shared_ptr<std::atomic<bool>> active, std::shared_ptr<OccupancyInbox> inbox,
      std::shared_ptr<tf2::BufferCore> buffer);

  const OccupancyMapSettings settings_;
  const std::shared_ptr<core::IClock> clock_;
  const std::string viewer_topic_;
  mutable std::mutex state_mutex_;
  rclcpp::Node::SharedPtr node_;
  rclcpp::Clock::SharedPtr stamp_clock_;
  std::weak_ptr<ros2_control_execution::Ros2TransportResources> owner_;
  std::shared_ptr<tf2::BufferCore> buffer_;
  std::shared_ptr<State> state_;
};

}  // namespace manyforge::occupancy_monitor
