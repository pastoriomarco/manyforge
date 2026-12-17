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

#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

#include <rclcpp/node.hpp>
#include <rclcpp/subscription.hpp>
#include <xarm_msgs/msg/robot_msg.hpp>

#include <manyforge_core/time/iclock.hpp>
#include <manyforge_xarm_control/contract.hpp>
#include <manyforge_xarm_control/xarm_ros_owner.hpp>

namespace manyforge::xarm_control {

/// The unmodified driver's status topic below its namespace
/// (`<component namespace>/<hw_ns>`).
[[nodiscard]] std::string xarm_robot_states_topic(std::string_view driver_namespace);

/// Called with each received report, on the subscription's callback thread,
/// after the cache holds it; it takes no lock and never waits: it hands the
/// report on (OD-111, OD-499 (51) (g)).
using XArmReportListener = std::function<void(const XArmObservedState &)>;

/// The production transport: one subscription to the driver's
/// `robot_states` (standard `xarm_msgs/msg/RobotMsg`). It keeps the status
/// fields of the latest report, stamped at receipt on the given clock; the
/// joint angles serve only the Enable gate and the pose is never read.
/// Message callbacks run on the node's
/// executor and hold only the shared report cache, never this object; they
/// take no lock: the latest report is an atomic snapshot.
/// `observe` and `Receive` take this object's lock only for the cache
/// pointer (`SwapRosState`).
class XArmRobotStatesTransport final : public IXArmStatusSource {
public:
  /// `clock` outlives every callback of the subscription.
  XArmRobotStatesTransport(rclcpp::Node &node, std::string_view driver_namespace,
                           core::IClock &clock, const XArmRosOwner *ros_owner = nullptr);

  [[nodiscard]] XArmObservedState observe() const override;

  /// A lifecycle waiter is woken by a later receipt, ROS rebind, Stop, or its bound.
  void WaitForReportAfter(std::optional<std::int64_t> seen, std::chrono::nanoseconds wait,
                          std::stop_token stop) const noexcept;

  /// The subscription's reception, applied to the cache (also the test seam).
  void Receive(const xarm_msgs::msg::RobotMsg &message);

  /// Replaces the listener of each received report (the arm member's
  /// readiness rule); it follows an owner rebind.
  void SetReportListener(XArmReportListener listener);

  [[nodiscard]] const std::string &topic() const noexcept { return topic_; }

  /// Swap only ROS/cache state; the status-source object remains installed.
  void SwapRosState(XArmRobotStatesTransport &replacement) noexcept;

private:
  struct Cache;

  std::string topic_;
  mutable std::mutex state_mutex_;
  std::shared_ptr<Cache> cache_;
  rclcpp::Subscription<xarm_msgs::msg::RobotMsg>::SharedPtr subscription_;
};

} // namespace manyforge::xarm_control
