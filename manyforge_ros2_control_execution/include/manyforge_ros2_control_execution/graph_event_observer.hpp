// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_ros2_control_execution/graph_watcher.hpp>

#include <rclcpp/rclcpp.hpp>
#include <rclcpp/waitable.hpp>

#include <functional>
#include <atomic>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::ros2_control_execution {

/// OD-644 (removable when the RMW raises an event on a client match): true
/// while a required service is in the graph but its client is not ready
/// (not yet matched). A graph read; never waits.
inline bool ListedButUnready(rclcpp::Node &node, const bool ready,
                             const std::string &service_name) {
  return !ready && node.count_services(service_name) > 0;
}
/// The graph name that lists an action server (its goal service).
inline std::string ActionGoalServiceName(const std::string &action_name) {
  return action_name + "/_action/send_goal";
}

/// Owner-executor observation of node graph changes. The context's
/// GraphWatcher (the one consumer of its graph guard) posts each change here;
/// rclcpp's per-node graph events are never used. Construct and destroy on
/// the node's owner. The supplied callbacks must not wait and must capture
/// exact entity lifetime pins or weak references.
///
/// `recheck` (OD-644), when given, is evaluated on the same executor just
/// before every refresh: true while a required service is listed but not
/// ready. The
/// observer is armed from construction, before the first readiness
/// evaluation, so a match that lands before that evaluation is not missed;
/// each refresh then keeps or drops the re-check.
class GraphEventObserver final {
  class EventWaitable final : public rclcpp::Waitable {
   public:
    EventWaitable(std::function<void()> refresh, std::function<bool()> recheck)
        : refresh_(std::move(refresh)), recheck_(std::move(recheck)) {}
    void add_to_wait_set(rcl_wait_set_t &) override {}
    bool is_ready(const rcl_wait_set_t &) override {
      return requested_.exchange(false, std::memory_order_acq_rel);
    }
    std::shared_ptr<void> take_data() override { return {}; }
    std::shared_ptr<void> take_data_by_entity_id(size_t) override { return {}; }
    void execute(const std::shared_ptr<void> &) override {
      // The context's graph watcher failed: this owner faults through its
      // executor-fault path (the throw leaves spin) instead of losing events.
      if (registration_ && registration_->failed())
        throw core::TypedError(core::MakeError(core::error_codes::kRosGraphWatchFailed));
      // OD-644: sample the re-check before the refresh, so the observation
      // that disarms it always precedes one refresh: a match landing between
      // the two re-arms or is seen by that refresh, never lost. A throwing
      // graph read leaves spin like a throwing refresh: the owner faults.
      const bool armed = recheck_ && registration_ && recheck_();
      refresh_();
      if (recheck_ && registration_) registration_->set_recheck(armed);
    }
    void set_on_ready_callback(std::function<void(size_t, int)>) override {}
    void clear_on_ready_callback() override {}
    std::vector<std::shared_ptr<rclcpp::TimerBase>> get_timers() const override { return {}; }
    void request() noexcept { requested_.store(true, std::memory_order_release); }
    // Set once, before the waitable is added to the node.
    std::shared_ptr<GraphWatcher::Registration> registration_;
   private:
    std::function<void()> refresh_;
    std::function<bool()> recheck_;
    std::atomic<bool> requested_{false};
  };

 public:
  GraphEventObserver(rclcpp::Node::SharedPtr node, rclcpp::CallbackGroup::SharedPtr group,
                     std::function<void()> refresh, std::function<bool()> recheck = {})
      : node_(std::move(node)), group_(std::move(group)),
        waitable_(std::make_shared<EventWaitable>(std::move(refresh), recheck)) {
    // The post only marks the waitable and wakes the node's executors, as
    // request_refresh(); it runs on the watcher thread and never waits.
    waitable_->registration_ =
        GraphWatcher::for_context(node_->get_node_base_interface()->get_context())
            ->register_post([waitable = waitable_.get(),
                             base = node_->get_node_base_interface().get()] {
              waitable->request();
              base->trigger_notify_guard_condition();
            });
    if (recheck) waitable_->registration_->set_recheck(true);
    node_->get_node_waitables_interface()->add_waitable(waitable_, group_);
  }
  ~GraphEventObserver() {
    // Unregister first: no post reaches the node once this returns.
    waitable_->registration_->close();
    node_->get_node_waitables_interface()->remove_waitable(waitable_, group_);
  }
  GraphEventObserver(const GraphEventObserver &) = delete;
  GraphEventObserver &operator=(const GraphEventObserver &) = delete;
  /// Ask the owner to refresh without waiting. Call without application locks.
  bool request_refresh() noexcept {
    waitable_->request();
    try {
      node_->get_node_base_interface()->trigger_notify_guard_condition();
      return true;
    } catch (...) {
      return false;
    }
  }

 private:
  rclcpp::Node::SharedPtr node_;
  rclcpp::CallbackGroup::SharedPtr group_;
  std::shared_ptr<EventWaitable> waitable_;
};

}  // namespace manyforge::ros2_control_execution
