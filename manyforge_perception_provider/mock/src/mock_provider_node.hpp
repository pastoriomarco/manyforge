// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#pragma once

// The Mock perception provider (spec 100 §6.8): one rclcpp node serving the
// component's `EstimateInstances` action in the component's namespace.
//
// States (OD-466 (8)): the process starts at Prepare with its configuration
// loaded; the adapter's latched `enabled` Bool turns accepting goals on and
// off, and the node echoes the state it applied on the latched `status`
// (ProviderStatus), as the Isaac ROS provider does (C13). A goal while not
// accepting, or while another goal is served, is rejected (the action's goal
// response). A configuration file that does not decode is reported
// CONFIGURATION_INVALID with its reason (OD-477): the process keeps running
// with no action server and no job thread until it is restarted.
//
// Threads: the executor thread runs the callbacks, which take no lock: the
// goal callback claims the one job slot with a compare-exchange on `busy_`
// (a goal refused for not accepting never claims it), the accepted callback
// writes the handle the claim reserved and wakes the job thread through the
// atomic `signal_` (wait/notify). One job thread serves the goal: the Manager
// scene read (a socket wait that ends on the Manager's reply), the entries'
// pose times (OD-468 (8): a timed wait on `wake_`, which the cancel callback
// and the destructor release without blocking) and the answer. It is not a
// ROS entity owner, holds no lock, and frees the slot before it sends the
// terminal answer. A job ended by the destructor sends none: its dropped
// handle ends the goal canceled (rclcpp_action).
//
// Frame (OD-471 M, C13): the answer is in the referenced (passive Mock)
// camera's optical frame, as a real provider's: the job converts the cell
// truth with `optical ← cell` from the cell TF, read once per goal (the
// newest transform the buffer has; the TF subscriptions run on the node's
// executor and fill tf2's buffer, which guards itself). A goal right after
// the process started can come before the camera's transform: the job then
// waits on `wake_`, which tf2 releases when it arrives. The
// capture is stamped with that transform's time (now() for a static-only
// chain), so the host's capture-time conversion back to the cell runs on
// this lane too. No transform within `camera_wait`: the goal fails
// (`camera_frame_unavailable`).

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <semaphore>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <manyforge_perception_interfaces/action/estimate_instances.hpp>
#include <manyforge_perception_interfaces/msg/provider_status.hpp>
#include <rclcpp/rclcpp.hpp>
#include <rclcpp_action/rclcpp_action.hpp>
#include <std_msgs/msg/bool.hpp>
#include <tf2_ros/buffer.hpp>
#include <tf2_ros/transform_listener.hpp>

#include "manyforge_perception_provider/mock_backend.hpp"
#include "scene_reader.hpp"

namespace manyforge::perception::mock {

struct NodeSettings final {
  std::string component_id;
  std::string cell_frame_id;
  Configuration configuration;
  /// The longest a goal waits for the camera's first transform.
  std::chrono::nanoseconds camera_wait{std::chrono::seconds{5}};
};

class MockProviderNode final : public rclcpp::Node {
 public:
  using Action = manyforge_perception_interfaces::action::EstimateInstances;
  using GoalHandle = rclcpp_action::ServerGoalHandle<Action>;

  /// Production: parameters `component_id`, `cell_frame_id`,
  /// `manager_run_root` and `configuration_file` (the component's
  /// runtime configuration as canonical JSON). Throws when a parameter is
  /// missing; a configuration that does not decode is reported (OD-477).
  explicit MockProviderNode(const rclcpp::NodeOptions &options);
  /// Tests: the settings and the scene reader are given.
  MockProviderNode(const rclcpp::NodeOptions &options, NodeSettings settings,
                   std::unique_ptr<SceneReader> reader);
  ~MockProviderNode() override;

  MockProviderNode(const MockProviderNode &) = delete;
  MockProviderNode &operator=(const MockProviderNode &) = delete;

 private:
  class GoalClock;
  using ProviderStatus = manyforge_perception_interfaces::msg::ProviderStatus;
  void Start(NodeSettings settings, std::unique_ptr<SceneReader> reader);
  /// OD-477: the status echo and the enabled flag only; the echo stays
  /// CONFIGURATION_INVALID.
  void StartConfigurationInvalid(std::string reason);
  void PublishStatus(bool accepting);
  rclcpp_action::GoalResponse OnGoal(const rclcpp_action::GoalUUID &uuid,
                                     std::shared_ptr<const Action::Goal> goal);
  rclcpp_action::CancelResponse OnCancel(std::shared_ptr<GoalHandle> handle);
  void OnAccepted(std::shared_ptr<GoalHandle> handle);
  void OnEnabled(const std_msgs::msg::Bool &message);
  void Work();
  enum class Terminal : std::uint8_t { kSucceed, kAbort, kCanceled, kNone };
  /// Computes the answer; Work() sends it after freeing the slot.
  std::pair<Terminal, std::shared_ptr<Action::Result>> Serve(
      const std::shared_ptr<GoalHandle> &handle);
  /// Until the TF has `optical ← cell`, at most `camera_wait_`; false when
  /// the goal was cancelled or the node shuts down meanwhile.
  bool AwaitCamera(GoalClock &clock);
  /// Reads the scene for the rows of the previous observation; false and the
  /// error logged when the read failed.
  bool ReadScene(std::uint64_t observation);
  /// Ends the job thread's current wait early (never blocks; callbacks and
  /// the destructor).
  void Wake() noexcept;

  std::string component_id_;
  std::string cell_frame_id_;
  std::string optical_frame_;
  std::chrono::nanoseconds camera_wait_{};
  std::string provider_session_;
  // The cell TF (OD-471 M); its subscriptions are the node's, on its executor.
  std::unique_ptr<tf2_ros::Buffer> transforms_;
  std::unique_ptr<tf2_ros::TransformListener> transform_listener_;
  std::optional<Backend> backend_;
  std::unique_ptr<SceneReader> reader_;
  // Job-thread buffers, sized at configuration (C3).
  std::vector<std::pair<std::string, std::uint32_t>> query_;
  std::vector<std::string> query_ids_;
  std::unique_ptr<ObjectState[]> query_states_;
  std::unique_ptr<ObjectState[]> row_states_;

  rclcpp_action::Server<Action>::SharedPtr server_;
  rclcpp::Subscription<std_msgs::msg::Bool>::SharedPtr enabled_;
  rclcpp::Publisher<ProviderStatus>::SharedPtr status_publisher_;
  std::atomic<bool> accepting_{false};
  /// OD-477: why the configuration is invalid; empty while it is valid. Set
  /// once at construction, read by the executor's callbacks.
  std::string configuration_invalid_;

  // The job slot. `busy_` is claimed by OnGoal and released by the job thread
  // after it took `pending_`; only the claim holder writes `pending_`, and
  // the job thread reads it after `signal_` says so (release/acquire).
  static constexpr std::uint32_t kIdle = 0U;
  static constexpr std::uint32_t kGoal = 1U;
  static constexpr std::uint32_t kStop = 2U;
  std::atomic<bool> busy_{false};
  std::shared_ptr<GoalHandle> pending_;
  std::atomic<std::uint32_t> signal_{kIdle};
  // The current goal's cancel request, set by OnCancel, cleared by
  // OnAccepted before the goal is handed over. `wake_` is released at most
  // once while `wake_pending_` is set, so it never exceeds its maximum.
  std::atomic<bool> cancel_requested_{false};
  std::atomic<bool> wake_pending_{false};
  std::binary_semaphore wake_{0};
  std::thread worker_;
};

}  // namespace manyforge::perception::mock
