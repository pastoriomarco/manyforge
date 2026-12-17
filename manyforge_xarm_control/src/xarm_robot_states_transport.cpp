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

#include <manyforge_xarm_control/xarm_robot_states_transport.hpp>

#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/generation_wake.hpp>

#include <atomic>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>

#include <rclcpp/qos.hpp>

namespace manyforge::xarm_control {

struct XArmRobotStatesTransport::Cache final {
  explicit Cache(core::IClock &clock_in) : clock(clock_in) {}

  /// The subscription's callback: no lock (OD-111, OD-499 (51) (g)). The
  /// report replaces the latest whole; the listener only hands it on.
  void Store(const xarm_msgs::msg::RobotMsg &message) {
    auto report = std::make_shared<XArmObservedState>();
    report->received_timestamp_ns = clock.now();
    report->state = message.state;
    report->mode = message.mode;
    report->error_code = message.err;
    report->warning_code = message.warn;
    report->motion_enable_mask = message.mt_able;
    // Only for the Enable gate's agreement check, never a state.
    report->joint_angles_rad.assign(message.angle.begin(), message.angle.end());
    // The tool context compares it at Enable.
    report->tcp_offset.assign(message.offset.begin(), message.offset.end());
    std::shared_ptr<const XArmObservedState> stored = std::move(report);
    const auto previous = latest.exchange(stored, std::memory_order_acq_rel);
    report_changed.Notify();
    // OD-499 (57) F11: the host's lane runs when what the adapters' states
    // read changed: the first report, one after the stream went stale, or a
    // changed state, mode, error, warning or motor mask (lock-free).
    if (!previous ||
        *stored->received_timestamp_ns - *previous->received_timestamp_ns > kXArmStatusFreshnessNs ||
        previous->state != stored->state || previous->mode != stored->mode ||
        previous->error_code != stored->error_code ||
        previous->warning_code != stored->warning_code ||
        previous->motion_enable_mask != stored->motion_enable_mask)
      core::NotifyComponentChange();
    if (const auto notify = listener.load(std::memory_order_acquire)) (*notify)(*stored);
  }

  core::IClock &clock;
  std::atomic<std::shared_ptr<const XArmObservedState>> latest;
  std::atomic<std::shared_ptr<const XArmReportListener>> listener;
  core::GenerationWake report_changed;
};

std::string xarm_robot_states_topic(const std::string_view driver_namespace) {
  if (driver_namespace.empty() || driver_namespace.front() != '/' ||
      driver_namespace.back() == '/') {
    throw std::invalid_argument(
        "the xArm driver namespace must be one absolute ROS namespace");
  }
  return std::string(driver_namespace) + "/robot_states";
}

XArmRobotStatesTransport::XArmRobotStatesTransport(
    rclcpp::Node &node, const std::string_view driver_namespace,
    core::IClock &clock, const XArmRosOwner *ros_owner)
    : topic_(xarm_robot_states_topic(driver_namespace)),
      cache_(std::make_shared<Cache>(clock)) {
  const auto create = [&] {
    struct Entities final {
      rclcpp::Node::SharedPtr node;
      std::shared_ptr<core::IClock> clock;
      rclcpp::Subscription<xarm_msgs::msg::RobotMsg>::SharedPtr subscription;
    };
    auto entities = std::make_shared<Entities>();
    if (ros_owner) {
      entities->node = ros_owner->node;
      entities->clock = ros_owner->clock;
    }
    // The driver publishes reliably at 5 Hz; only the latest report matters.
    entities->subscription = node.create_subscription<xarm_msgs::msg::RobotMsg>(
        topic_, rclcpp::SensorDataQoS().keep_last(1),
        [cache = cache_, active = ros_owner ? ros_owner->active : nullptr](const xarm_msgs::msg::RobotMsg::ConstSharedPtr message) {
          if (active && !active->load(std::memory_order_acquire)) return;
          cache->Store(*message);
        });
    std::shared_ptr<void> held = ros_owner ? ros_owner->retain(std::move(entities)) : entities;
    auto *raw = static_cast<Entities *>(held.get());
    subscription_ = decltype(subscription_)(held, raw->subscription.get());
  };
  if (ros_owner) ros_owner->invoke(create);
  else create();
}

XArmObservedState XArmRobotStatesTransport::observe() const {
  std::shared_ptr<Cache> cache;
  { std::lock_guard lock(state_mutex_); cache = cache_; }
  const auto latest = cache->latest.load(std::memory_order_acquire);
  return latest ? *latest : XArmObservedState{};
}

void XArmRobotStatesTransport::WaitForReportAfter(
    const std::optional<std::int64_t> seen, const std::chrono::nanoseconds wait,
    const std::stop_token stop) const noexcept {
  std::shared_ptr<Cache> cache;
  core::WakeGeneration generation;
  {
    std::lock_guard lock(state_mutex_);
    cache = cache_;
    generation = cache->report_changed.Generation();
  }
  const auto latest = cache->latest.load(std::memory_order_acquire);
  if ((latest ? latest->received_timestamp_ns : std::nullopt) == seen)
    cache->report_changed.WaitAfter(generation, std::chrono::steady_clock::now() + wait, stop);
}

void XArmRobotStatesTransport::Receive(const xarm_msgs::msg::RobotMsg &message) {
  std::shared_ptr<Cache> cache;
  { std::lock_guard lock(state_mutex_); cache = cache_; }
  cache->Store(message);
}

void XArmRobotStatesTransport::SetReportListener(XArmReportListener listener) {
  std::lock_guard lock(state_mutex_);
  cache_->listener.store(
      listener ? std::make_shared<const XArmReportListener>(std::move(listener)) : nullptr,
      std::memory_order_release);
}

void XArmRobotStatesTransport::SwapRosState(XArmRobotStatesTransport &replacement) noexcept {
  std::scoped_lock lock(state_mutex_, replacement.state_mutex_);
  // The listener moves to the new subscription's cache.
  replacement.cache_->listener.store(cache_->listener.exchange(nullptr, std::memory_order_acq_rel),
                                     std::memory_order_release);
  cache_.swap(replacement.cache_);
  subscription_.swap(replacement.subscription_);
  replacement.cache_->report_changed.Notify();
}

} // namespace manyforge::xarm_control
