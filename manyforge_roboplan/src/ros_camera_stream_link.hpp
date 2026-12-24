#pragma once

#include <atomic>
#include <cstdint>
#include <manyforge_core/time/iclock.hpp>
#include <manyforge_roboplan/adapter_transport_consumer.hpp>
#include <manyforge_roboplan/camera_component_adapter.hpp>
#include <memory>
#include <mutex>
#include <rclcpp/rclcpp.hpp>
#include <sensor_msgs/msg/camera_info.hpp>

namespace manyforge::ros2_control_execution {
class Ros2TransportResources;
}

namespace manyforge::roboplan_backend {

/// ICameraStreamLink over the camera's two camera_info topics, on the host's
/// adapter node (which the host spins): each arrival is stamped on `clock`
/// into an atomic (no lock and no work in the callback beyond the store).
/// camera_info is small, so the host copies no images.
class RosCameraStreamLink final : public ICameraStreamLink, public AdapterTransportConsumer {
 public:
  RosCameraStreamLink(rclcpp::Node::SharedPtr node, CameraTopics topics,
                      std::shared_ptr<core::IClock> clock,
                      std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner = {});

  [[nodiscard]] CameraStreamObservation Observed() const override;

  /// Build replacement ROS entities without admitting their callbacks.
  std::shared_ptr<void> Stage(const std::shared_ptr<Owner> &expected,
                              const std::shared_ptr<Owner> &replacement, Gate active) override;
  bool Validate(const std::shared_ptr<void> &staged) const override;
  void Commit(const std::shared_ptr<void> &staged) noexcept override;

 private:
  /// The last arrivals, kept across a rebind; INT64_MIN = none yet.
  struct Arrivals final {
    std::atomic<std::int64_t> color{INT64_MIN};
    std::atomic<std::int64_t> depth{INT64_MIN};
  };
  struct State;
  struct Rebind;
  std::shared_ptr<State> CreateState(
      rclcpp::Node::SharedPtr node,
      std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner,
      std::shared_ptr<std::atomic<bool>> active);
  const CameraTopics topics_;
  const std::shared_ptr<core::IClock> clock_;
  const std::shared_ptr<Arrivals> arrivals_;
  mutable std::mutex state_mutex_;  // guards state_ only
  std::shared_ptr<State> state_;
};

}  // namespace manyforge::roboplan_backend
