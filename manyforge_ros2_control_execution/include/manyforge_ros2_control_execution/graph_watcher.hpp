// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <rcl/guard_condition.h>
#include <rcl/node.h>
#include <rclcpp/context.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace manyforge::ros2_control_execution {

/// The one consumer of a context's ROS graph guard condition.
///
/// rmw_fastrtps gives every node of a context the same graph guard condition,
/// and one wait consumes its trigger. rclcpp's GraphListener waits on it once
/// per watching node, so only the first watching node of a shared context
/// hears a graph change. ManyForge therefore never uses rclcpp's per-node
/// graph events (Node::get_graph_event, NodeGraph::wait_for_graph_change,
/// ClientBase::wait_for_service, rclcpp_action wait_for_action_server); this
/// watcher waits on the guard once per context and fans each change out to
/// every registration.
///
/// One watcher per rclcpp::Context, created on first use and kept for the
/// context's lifetime (an rclcpp sub-context of it). It owns one hidden rcl
/// node (for the graph guard), one rcl guard condition (its own wake) and one
/// thread, `mf_graph_watch`, which replaces the GraphListener thread that no
/// longer starts. It stops and joins before rcl shuts the context down.
///
/// OD-644 (removable when the RMW raises an event on a client match): a
/// client's DDS match raises no graph event, so a registration that is
/// waiting on a service listed in the graph but not yet ready arms a
/// re-check; while at least one is armed the watcher also wakes the armed
/// ones every `kMatchRecheck`. Nothing else is periodic.
///
/// A failed rcl wait is an unexplained internal failure: it is logged as
/// `manyforge_fault code=ros_graph_watch_failed` and every registration is
/// woken failed, so each observer's owner faults through its executor-fault
/// path and each blocking wait throws; nothing loses events silently.
class GraphWatcher final : public std::enable_shared_from_this<GraphWatcher> {
 public:
  /// Same as rclcpp's ClientBase::wait_for_service re-check (OD-644).
  static constexpr std::chrono::milliseconds kMatchRecheck{100};

  struct Entry;
  /// One registration; its destruction or close() unregisters it. Close may
  /// wait only for one post already in progress (a per-entity leaf lock held
  /// across that single non-waiting post). Thread-safe.
  class Registration final {
   public:
    Registration(std::weak_ptr<GraphWatcher> watcher, std::shared_ptr<Entry> entry) noexcept
        : watcher_(std::move(watcher)), entry_(std::move(entry)) {}
    ~Registration() { close(); }
    Registration(const Registration &) = delete;
    Registration &operator=(const Registration &) = delete;
    /// OD-644: arm (or disarm) the match re-check for this registration.
    void set_recheck(bool armed) noexcept;
    /// The watcher failed (ros_graph_watch_failed): graph events are lost.
    [[nodiscard]] bool failed() const noexcept;
    void close() noexcept;

   private:
    friend class GraphWatcher;
    std::weak_ptr<GraphWatcher> watcher_;
    std::shared_ptr<Entry> entry_;
  };

  /// The context's watcher, created on first use. Throws as rcl does when the
  /// context is no longer valid, and the typed ros_graph_watch_failed once
  /// the context's watcher has failed.
  static std::shared_ptr<GraphWatcher> for_context(const std::shared_ptr<rclcpp::Context> &context);

  ~GraphWatcher();
  GraphWatcher(const GraphWatcher &) = delete;
  GraphWatcher &operator=(const GraphWatcher &) = delete;

  /// Register a post that the watcher thread runs on every graph change (and
  /// on an armed re-check). Throws the typed ros_graph_watch_failed, and
  /// registers nothing, once the watcher has failed. The post runs under the registration's leaf lock:
  /// it only hands off (sets a flag, triggers a guard condition), never waits,
  /// takes no lock and does not throw.
  std::unique_ptr<Registration> register_post(std::function<void()> post);

  /// Block the calling thread until `ready()` holds or `deadline` passes;
  /// returns the last `ready()`. Woken by every graph change; while
  /// `listed()` holds and `ready()` does not, re-checks every kMatchRecheck
  /// (OD-644). Never call from a callback or an owner thread. Both functions
  /// are graph reads, called without any watcher lock. Throws the typed
  /// ros_graph_watch_failed when the watcher has failed.
  bool wait_until(const std::function<bool()> &ready, const std::function<bool()> &listed,
                  std::chrono::steady_clock::time_point deadline);

  /// Graph changes fanned out so far (tests and diagnostics).
  std::uint64_t graph_changes() const noexcept {
    return graph_changes_.load(std::memory_order_acquire);
  }

 private:
  friend class GraphWatcherTestPeer;
  struct Slot;
  explicit GraphWatcher(const std::shared_ptr<rclcpp::Context> &context);
  void start(const std::shared_ptr<rclcpp::Context> &context);
  static unsigned starts_for_tests() noexcept;
  void run() noexcept;
  void stop() noexcept;
  void wake() noexcept;
  void unregister(const std::shared_ptr<Entry> &entry) noexcept;
  void fail(const char *step) noexcept;
  [[noreturn]] static void ThrowFailed();
  void arm(bool armed) noexcept;
  static void notify(Entry &entry) noexcept;

  // Keeps rcl's context (not rclcpp's: the watcher is rclcpp's sub-context)
  // alive until the node and guard condition below are finalized.
  std::shared_ptr<rcl_context_t> rcl_context_;
  std::weak_ptr<rclcpp::Context> context_;
  rclcpp::PreShutdownCallbackHandle pre_shutdown_{};
  bool pre_shutdown_installed_ = false;
  rcl_node_t node_;
  bool node_ready_ = false;  // start() only; read in the destructor
  rcl_guard_condition_t wake_;
  std::atomic<bool> wake_ready_{false};
  std::atomic<bool> stopping_{false};
  std::atomic<bool> failed_{false};
  std::atomic<std::size_t> armed_{0};
  std::atomic<std::uint64_t> graph_changes_{0};
  // Guards `entries_` only; memory-only work, never held with an entry lock.
  std::mutex registry_mutex_;
  std::vector<std::shared_ptr<Entry>> entries_;
  std::thread thread_;
};

}  // namespace manyforge::ros2_control_execution
