#include "ros_camera_stream_link.hpp"

#include <manyforge_ros2_control_execution/ros2_transport_resources.hpp>

#include <stdexcept>
#include <utility>

namespace manyforge::roboplan_backend {

struct RosCameraStreamLink::State final {
  std::weak_ptr<ros2_control_execution::Ros2TransportResources> owner;
  std::shared_ptr<std::atomic<bool>> active;
  rclcpp::Subscription<sensor_msgs::msg::CameraInfo>::SharedPtr color;
  rclcpp::Subscription<sensor_msgs::msg::CameraInfo>::SharedPtr depth;
};

struct RosCameraStreamLink::Rebind final {
  std::shared_ptr<State> old_state;
  std::shared_ptr<State> replacement;
};

RosCameraStreamLink::RosCameraStreamLink(
    rclcpp::Node::SharedPtr node, CameraTopics topics, std::shared_ptr<core::IClock> clock,
    std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner)
    : topics_(std::move(topics)), clock_(std::move(clock)), arrivals_(std::make_shared<Arrivals>()) {
  if (!node || !clock_ || topics_.color_camera_info.empty() || topics_.depth_camera_info.empty())
    throw std::invalid_argument("the camera stream link needs a node, a clock and its topics");
  state_ = CreateState(std::move(node), std::move(owner), std::make_shared<std::atomic<bool>>(true));
}

std::shared_ptr<RosCameraStreamLink::State> RosCameraStreamLink::CreateState(
    rclcpp::Node::SharedPtr node,
    std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner,
    std::shared_ptr<std::atomic<bool>> active) {
  std::shared_ptr<State> result;
  auto create = [&] {
    auto state = std::make_shared<State>();
    state->owner = owner;
    state->active = std::move(active);
    // Sensor QoS (best effort) also matches the driver's reliable publisher.
    const auto stamp = [clock = clock_, arrivals = std::weak_ptr<Arrivals>(arrivals_),
                        gate = state->active](std::atomic<std::int64_t> Arrivals::*slot) {
      return [clock, arrivals, gate, slot](const sensor_msgs::msg::CameraInfo &) {
        if (!gate->load(std::memory_order_acquire)) return;
        if (const auto held = arrivals.lock())
          ((*held).*slot).store(clock->now(), std::memory_order_release);
      };
    };
    state->color = node->create_subscription<sensor_msgs::msg::CameraInfo>(
        topics_.color_camera_info, rclcpp::SensorDataQoS(), stamp(&Arrivals::color));
    state->depth = node->create_subscription<sensor_msgs::msg::CameraInfo>(
        topics_.depth_camera_info, rclcpp::SensorDataQoS(), stamp(&Arrivals::depth));
    result = owner ? owner->retain_entity(std::move(state)) : std::move(state);
  };
  if (owner)
    owner->invoke_creation(create);
  else
    create();
  return result;
}

std::shared_ptr<void> RosCameraStreamLink::Stage(const std::shared_ptr<Owner> &expected,
                                                 const std::shared_ptr<Owner> &owner, Gate active) {
  if (!expected || !owner || !active || active->load(std::memory_order_acquire))
    throw std::invalid_argument("camera ROS rebind requires an inactive gate and owner");
  std::shared_ptr<State> old;
  {
    std::lock_guard lock(state_mutex_);
    old = state_;
  }
  if (old->owner.lock() != expected) throw std::invalid_argument("camera ROS rebind owner changed");
  return std::make_shared<Rebind>(
      Rebind{std::move(old), CreateState(owner->node(), owner, std::move(active))});
}

bool RosCameraStreamLink::Validate(const std::shared_ptr<void> &staged) const {
  const auto rebind = std::static_pointer_cast<Rebind>(staged);
  if (!rebind || rebind->replacement->active->load(std::memory_order_acquire)) return false;
  std::lock_guard lock(state_mutex_);
  return state_ == rebind->old_state;
}

void RosCameraStreamLink::Commit(const std::shared_ptr<void> &staged) noexcept {
  // The arrivals are the link's, not the state's: nothing to carry over.
  const auto rebind = std::static_pointer_cast<Rebind>(staged);
  std::lock_guard lock(state_mutex_);
  state_ = rebind->replacement;
}

CameraStreamObservation RosCameraStreamLink::Observed() const {
  const auto read = [](const std::atomic<std::int64_t> &slot) -> std::optional<std::int64_t> {
    const auto value = slot.load(std::memory_order_acquire);
    return value == INT64_MIN ? std::nullopt : std::optional<std::int64_t>(value);
  };
  return {read(arrivals_->color), read(arrivals_->depth)};
}

}  // namespace manyforge::roboplan_backend
