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

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <control_msgs/action/parallel_gripper_command.hpp>
#include <cstdint>
#include <deque>
#include <functional>
#include <manyforge_core/component_stream_health.hpp>
#include <manyforge_core/ports/iexecution_state_sink.hpp>
#include <manyforge_core/ports/igripper_command_backend.hpp>
#include <manyforge_core/time/iclock.hpp>
#include <manyforge_core/time/ischeduler.hpp>
#include <manyforge_core/types/strong_id.hpp>
#include <manyforge_ros2_control_execution/ros2_transport_resources.hpp>
#include <manyforge_ros2_control_execution/signal_recorder.hpp>
#include <memory>
#include <mutex>
#include <optional>
#include <rclcpp/rclcpp.hpp>
#include <rclcpp_action/rclcpp_action.hpp>
#include <sensor_msgs/msg/joint_state.hpp>
#include <span>
#include <string>
#include <stop_token>
#include <unordered_map>
#include <vector>

namespace manyforge::ros2_control_execution {

class GraphEventObserver;
namespace detail {
struct SceneProjectionCompletion;
class SceneProjectionWorker;
}

struct Ros2GripperActionConfig {
  std::string action_name = "/robotiq_gripper_controller/gripper_cmd";
  std::string transport_kind = "ros_gripper_command";
  std::string command_topic;
  std::string state_topic;
  std::vector<std::string> command_joint_names;
  // Exact joint identity carried by the raw transport state topic. This is
  // intentionally separate from joint_name, which is the compiled coordinate
  // used by the execution-state projection sink.
  std::string state_joint_name;
  // Optional execution-state sink projection metadata. The position-commanded
  // path and the no-feedback pneumatic no-output path update the declared
  // gripper group through the same robot-state path as the arm.
  std::string group_id;
  std::string joint_name;
  std::string completion_policy = "position_reached";
  double open_position = 0.0;
  double closed_position = 0.0;
  double open_effort = 0.0;
  double close_effort = 0.0;
  bool publish_nominal_position = false;
  /// Feedback staleness threshold (no code default; must be positive): the
  /// budget of the component's `gripper_feedback` stream row.
  double state_freshness_timeout_s{};
  /// That row's severity, used when the host declares the stream.
  core::StreamSeverityDTO feedback_stream_severity{};
  /// The `gripper_feedback` stream of the owning component, declared by the
  /// host. When set it records every matched feedback sample and owns the
  /// staleness judgement (the readiness snapshot no longer ages feedback).
  std::shared_ptr<core::StreamRecorder> feedback_stream{};
  /// The host's signal recorder (OD-550 (4)): each matched feedback sample
  /// that changed is a gripper row of its ring.
  std::shared_ptr<SignalRecorder> signal_recorder{};
  /// Nominal feedback rate; sizes that ring. Without it the gripper is not recorded.
  std::optional<double> feedback_rate_hz{};
  double wait_for_action_server_timeout_s = 2.0;
  core::GripperActuationKind actuation_kind{
      core::GripperActuationKind::kPositionCommanded};
  /// Display-only callback for pneumatic paths with feedback or no model group.
  std::function<core::Result<void>(double)> publish_display_position;
  core::GripperOutputMode output_mode{core::GripperOutputMode::kCommanded};
  /// Opt-in stall-window grasp evidence for position grippers: a completed
  /// command whose terminal position lies in [min, max] is confirmed, outside
  /// it is not. Absence publishes no grasp evidence (the existing default).
  struct GraspStallWindow {
    double min_position{};
    double max_position{};
  };
  std::optional<GraspStallWindow> grasp_stall_window;
  /// Stop finish tolerance (the gripper's position units, >= 0): a Stop that
  /// finds the fingers this close to the commanded target lets the action
  /// goal finish instead of cancelling it (the stock parallel gripper action
  /// controller never answers a cancel that races its own success). 0 always cancels.
  double stop_finish_tolerance{};
  /// Isaac only. The tool's robot_state_publisher derives mimic transforms
  /// from its measured drive joint. Empty leaves the existing producer alone.
  std::string local_joint_states_topic{};
  /// Mock substitutes the planned opening for physical contact.
  bool simulate_part_held{false};
  bool has_opening_source{false};
};

struct Ros2GripperLifecycleResult {
  bool succeeded{};
  bool effect_started{};
  std::optional<core::ErrorDTO> error;
};

/// One bounded, non-blocking readiness read for a configured gripper
/// transport. This is diagnostic/lifecycle evidence only; it grants no command
/// authority and performs no discovery wait.
struct Ros2GripperTransportReadinessSnapshot {
  std::string transport_kind;
  std::string state_topic;
  std::string state_joint_name;
  bool configured{};
  bool command_path_ready{};
  bool feedback_path_ready{};
  // Physical transport readiness for commanded output, or explicit local
  // owner readiness for none; command admission belongs to the owner.
  bool ready{};
  std::uint64_t feedback_publisher_count{};
  std::uint64_t feedback_messages_received{};
  std::uint64_t feedback_samples_matched{};
  std::vector<std::string> reason_codes;

  core::GripperOutputMode output_mode{core::GripperOutputMode::kCommanded};
  // A configured local owner, independent of any physical transport path.
  bool logical_owner_ready{};

  friend bool
  operator==(const Ros2GripperTransportReadinessSnapshot &,
             const Ros2GripperTransportReadinessSnapshot &) = default;
};

/// The command owner is the only writer. A receiver can only observe a
/// command ID, never change the command. Zero means no accepted range.
/// A settled grip survives arm Stop, which retires the motion generation.
class GripperOpeningBand final {
public:
  void Clear() noexcept { generation_.store(0); }
  void Accept(std::uint64_t generation, const core::AcceptedGripDTO &grip) noexcept {
    Clear();
    minimum_.store(grip.range.min_position);
    maximum_.store(grip.range.max_position);
    since_.store(grip.received_at_ns);
    generation_.store(generation);
  }
  [[nodiscard]] std::uint64_t generation() const noexcept { return generation_.load(); }
  [[nodiscard]] std::uint64_t ForSample(core::TimePoint received) const noexcept {
    const auto id = generation();
    return received >= since_.load() ? id : 0;
  }
  [[nodiscard]] std::optional<std::pair<double, double>>
  Bounds(std::uint64_t command) const noexcept {
    if (!command || generation() != command) return std::nullopt;
    const auto bounds = std::pair{minimum_.load(), maximum_.load()};
    if (generation() != command) return std::nullopt;
    return bounds;
  }
  [[nodiscard]] bool Outside(std::uint64_t generation, double value,
                             core::TimePoint received) const noexcept {
    // A generation is never reused. If either bound could belong to a
    // different command, the second read cannot equal the first.
    return generation && received >= since_.load() &&
           (value < minimum_.load() || value > maximum_.load()) &&
           generation_.load() == generation;
  }

private:
  static_assert(std::atomic<double>::is_always_lock_free);
  static_assert(std::atomic<core::TimePoint>::is_always_lock_free);
  static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
  std::atomic<double> minimum_{}, maximum_{};
  std::atomic<core::TimePoint> since_{};
  std::atomic<std::uint64_t> generation_{};
};

/// ROS gripper transport and autonomous command progression.
/// The retained host owns ROS resources and quiesces callbacks before
/// destruction. Stop policy and realization are outside this command adapter.
class Ros2GripperCommandBackend final : public core::IGripperCommandBackend {
public:
  Ros2GripperCommandBackend(
      std::shared_ptr<Ros2TransportResources> resources,
      std::shared_ptr<core::IExecutionStateSink> execution_state_sink,
      core::IClock &clock, core::IScheduler &scheduler, bool commanded_sim);
  ~Ros2GripperCommandBackend() override;
  void complete_ros_configuration();
  [[nodiscard]] std::shared_ptr<const GripperOpeningBand>
  opening_band(const std::string &gripper_id) const;
  // No status strings, journal or callbacks on the reconciliation lane.
  // Empty = unavailable, zero = no confirmed grip, else its command ID.
  [[nodiscard]] std::optional<std::uint64_t>
  held_command(const std::string &gripper_id) const;
  void set_retirement_wake(std::function<void()> wake);

  /// OD-422 (1): one status change of a gripper, recorded where it happens
  /// (each status revision), pushed to the engine as its status fact.
  /// The status subject and its command scope's binding part (the gripper
  /// status read's `source_*` and active control configuration), fixed for
  /// this backend's life.
  struct GripperStatusIdentity {
    std::string component_id;
    std::string source_id;
    std::string source_revision;
    std::string source_epoch;
    std::string active_control_configuration_id;
    std::uint64_t active_control_configuration_generation{};
  };
  struct GripperStatusChange {
    GripperStatusIdentity identity;
    std::string gripper_id;
    core::GripperCommandState state{core::GripperCommandState::kIdle};
    std::uint64_t revision{};
    std::uint64_t command_id{};
    std::uint64_t generation{};
    std::optional<bool> grasp_confirmed;
  };
  using GripperStatusObserver = std::function<void(const std::vector<GripperStatusChange> &)>;
  /// The host's one observer (the engine facts); memory only, never blocks.
  /// Called after the backend's locks are released.
  static void set_status_observer(std::shared_ptr<const GripperStatusObserver> observer);
  /// The component and binding of the grippers configured after this call
  /// (the status subject and the scope members): a backend serving several
  /// gripper targets sets each target's identity before configuring it.
  void set_status_identity(GripperStatusIdentity identity);
  /// OD-422 (1): every gripper's current status (the facts' baseline),
  /// memory only: each gripper under its own mutex, one at a time.
  [[nodiscard]] std::vector<GripperStatusChange> current_statuses() const;
  void shutdown() noexcept;
  // Only after motion and gripper projection producers have joined.
  // A false result requires the host to retain this backend and its owner.
  [[nodiscard]] bool StopSceneProjectionUntil(
      std::chrono::steady_clock::time_point deadline) noexcept;

  void configure_gripper_action(std::string gripper_id,
                                Ros2GripperActionConfig config,
                                core::Duration lifecycle_timeout_ns);
  struct StagedRosRebind;
  /// Builds gated, unpublished entities for the existing runtime records.
  [[nodiscard]] std::shared_ptr<StagedRosRebind> stage_ros_rebind(
      std::shared_ptr<Ros2TransportResources> replacement);
  /// Publish the exact staged replacement after the previous owner joined.
  /// The caller retains the stage until after releasing its own locks.
  [[nodiscard]] core::Result<void> commit_ros_rebind(
      const std::shared_ptr<StagedRosRebind> &stage);
  /// Validate under the gripper's existing authority/map/runtime locks, then
  /// run the enclosing no-throw commit before the final owner publication.
  /// A false callback must leave every enclosing slot unchanged.
  [[nodiscard]] bool commit_ros_rebind_with(
      const std::shared_ptr<StagedRosRebind> &stage,
      bool (*commit)(void *) noexcept, void *context,
      const std::shared_ptr<Ros2TransportResources> &failed_dependency = {});
  /// Enable staged feedback only after the enclosing owner transaction has
  /// published all of its consumers.
  [[nodiscard]] core::Result<void> activate_ros_rebind(
      const std::shared_ptr<StagedRosRebind> &stage);
  [[nodiscard]] Ros2GripperTransportReadinessSnapshot
  gripper_transport_readiness(const std::string &gripper_id) const;
  /// Pure local owner-readiness snapshot; absent or stale evidence is false.
  [[nodiscard]] bool
  cached_gripper_local_owner_ready(const std::string &gripper_id) const;
  [[nodiscard]] core::Result<void> validate_gripper_command(
      const core::GripperCommandRequestDTO &request) const override;
  core::GripperActuationKind
  gripper_actuation_kind(const std::string &gripper_id) const override;
  [[nodiscard]] core::GripperOutputMode
  gripper_output_mode(const std::string &gripper_id) const override;
  core::GripperCommandResultDTO
  command_gripper(const core::GripperCommandRequestDTO &request) override;
  core::GripperCommandResultDTO mark_gripper_grasp_lost(
      const std::string &gripper_id, std::uint64_t expected_command_id,
      std::uint64_t expected_generation, const std::string &evidence_label,
      const std::string &message,
      const std::string &reason_code = "grasp_confirmation_lost") override;
  core::GripperCommandStatusDTO
  get_gripper_status(const std::string &gripper_id) const override;
  /// One gripper target only: its admission and its command. Another
  /// target of this backend is never touched (each has its own admission).
  void invalidate_gripper_target_commands(
      const std::string &gripper_id, core::GripperInvalidationReason reason) noexcept override;
  [[nodiscard]] bool rebuilt_unknown_pending(const std::string &gripper_id,
      std::uint64_t command_id, std::uint64_t generation) const override;
  [[nodiscard]] std::shared_ptr<const void> rebuilt_unknown_owner(const std::string &gripper_id,
      std::uint64_t command_id, std::uint64_t generation) const override;
  [[nodiscard]] core::Result<void> retire_rebuilt_unknown(const std::string &gripper_id,
      std::uint64_t command_id, std::uint64_t generation,
      const std::shared_ptr<const void> &expected_owner) override;
  /// One gripper target only (see the targeted invalidate).
  core::Result<void> try_authorize_gripper_target_commands(
      const std::string &gripper_id) noexcept override;
  [[nodiscard]] Ros2GripperLifecycleResult authorize_lifecycle_gripper(
      const std::string &gripper_id);
  [[nodiscard]] bool lifecycle_disable_pending(
      const std::string &gripper_id) const;
  /// A component's Prepare (`authorize` false) or Enable (`authorize` true)
  /// of its ROS action gripper targets, all or none (OD-467 aa, E4): every
  /// target's preconditions are checked before any target is fenced, so a
  /// refusal leaves every target unchanged. Prepare fences each target's
  /// admission; Enable fences and reopens it (a new authority generation).
  [[nodiscard]] Ros2GripperLifecycleResult prepare_lifecycle_grippers(
      std::span<const std::string> gripper_ids, bool authorize);
  [[nodiscard]] Ros2GripperLifecycleResult disable_lifecycle_gripper(
      const std::string &gripper_id, std::stop_token cancellation,
      std::chrono::steady_clock::time_point deadline =
          std::chrono::steady_clock::time_point::max());
  /// A component's Disable of several gripper targets in steps, so no
  /// target waits on another's cancel (OD-467 b): fence every target
  /// (memory only, never waits), then dispatch every target's cancel, then
  /// settle each with `disable_lifecycle_gripper`, which resumes the
  /// pending disable. Each returns the target's outcome when it is already
  /// decided, or nothing when its cancellation is still pending.
  [[nodiscard]] std::optional<Ros2GripperLifecycleResult> fence_lifecycle_gripper(
      const std::string &gripper_id,
      std::chrono::steady_clock::time_point deadline =
          std::chrono::steady_clock::time_point::max());
  [[nodiscard]] std::optional<Ros2GripperLifecycleResult> dispatch_lifecycle_disable(
      const std::string &gripper_id, std::stop_token cancellation,
      std::chrono::steady_clock::time_point deadline =
          std::chrono::steady_clock::time_point::max());

  using LateCancelJournalHook = std::function<core::Result<void>(
      std::uint64_t, std::uint64_t, std::uint64_t, const core::CommandTargetId &, const std::string &)>;
  [[nodiscard]] core::Result<void> InstallGripperLateCancelJournalHook(
      const std::string &gripper_id, const void *engine_identity,
      LateCancelJournalHook hook);
  enum class LateCancelShutdownStatus { kSettled, kPendingOrFailed, kDurableUnknown, kStuck };
  [[nodiscard]] LateCancelShutdownStatus gripper_late_cancel_shutdown_status() const noexcept;
  [[nodiscard]] bool gripper_late_cancel_failed() const noexcept;
  [[nodiscard]] std::vector<std::shared_ptr<core::GripperPreparedSessionPin>>
  tracked_gripper_prepared_sessions() const override;
  [[nodiscard]] LateCancelShutdownStatus CloseGripperLateCancels(
      std::chrono::steady_clock::time_point deadline);

private:
  struct GripperRuntime;
  struct RosEntities;
  struct LateCancelTracking {
    struct Entry {
      std::string gripper_id;
      std::shared_ptr<core::GripperLateCancelSlot> slot;
      std::shared_ptr<GripperRuntime> runtime;
      std::shared_ptr<RosEntities> bundle;
      std::shared_ptr<core::GripperPreparedSessionPin> session;
    };
    mutable std::mutex mutex;
    std::condition_variable condition;
    std::vector<Entry> entries;
  };
  std::shared_ptr<LateCancelTracking> late_cancel_tracking_ =
      std::make_shared<LateCancelTracking>();
  std::shared_ptr<std::atomic<std::uint64_t>> late_cancel_failure_epoch_ =
      std::make_shared<std::atomic<std::uint64_t>>(0);
  std::atomic<std::uint64_t> late_cancel_cleared_epoch_{0};
  friend class Ros2GripperCommandBackendTestPeer;
  void invalidate_gripper_commands_impl(
      core::GripperInvalidationReason reason) noexcept;
  /// Under `gripper_authority_mutex_`: close one gripper's admission.
  static void close_admission_locked(GripperRuntime &runtime,
                                     core::GripperInvalidationReason reason) noexcept;
  /// Outside every lock: fence one gripper's command (its admission is
  /// already closed by `close_admission_locked`).
  void invalidate_runtime_commands(const std::shared_ptr<GripperRuntime> &runtime,
                                   core::GripperInvalidationReason reason) noexcept;
  core::Result<void> try_authorize_gripper_target_commands_impl(
      const std::shared_ptr<Ros2TransportResources> &owner,
      const std::string &gripper_id) noexcept;
  Ros2GripperLifecycleResult authorize_lifecycle_gripper_impl(
      const std::string &gripper_id, const std::shared_ptr<Ros2TransportResources> &owner);
  enum class DisableStep : std::uint8_t { kFence, kDispatch, kSettle };
  /// The disable up to `last`: nothing when it stopped before the target's
  /// outcome was decided.
  std::optional<Ros2GripperLifecycleResult> disable_lifecycle_gripper_until(
      const std::string &gripper_id, std::stop_token cancellation,
      std::chrono::steady_clock::time_point deadline, DisableStep last);
  /// Under `gripper_authority_mutex_` and `gripper_map_mutex_`: why this
  /// target cannot be prepared, or nothing. No effect.
  [[nodiscard]] std::optional<core::ErrorDTO> lifecycle_prepare_refusal_locked(
      const std::string &gripper_id) const;
  /// Under `gripper_authority_mutex_` and the runtime's mutex: reopen one
  /// gripper's lifecycle admission (a new authority generation).
  static void open_lifecycle_admission_locked(GripperRuntime &runtime) noexcept;
  core::GripperCommandResultDTO mark_gripper_grasp_lost_impl(
      const std::string &gripper_id, std::uint64_t expected_command_id,
      std::uint64_t expected_generation, const std::string &evidence_label,
      const std::string &message, const std::string &reason_code);
  using GripperCommand = control_msgs::action::ParallelGripperCommand;
  using GoalHandleGripper = rclcpp_action::ClientGoalHandle<GripperCommand>;
  struct RosEntities;
  struct GripperRuntime {
    Ros2GripperActionConfig config;
    core::Duration lifecycle_timeout_ns{};
    std::shared_ptr<RosEntities> ros;
    /// The exact transport that sent the current action goal.
    std::shared_ptr<RosEntities> goal_ros;
    mutable std::mutex mutex;
    const void *late_cancel_engine_identity{};
    LateCancelJournalHook late_cancel_journal_hook;
    std::shared_ptr<core::GripperLateCancelSlot> goal_late_cancel_slot;
    std::atomic<std::uint64_t> send_generation{0};
    std::condition_variable_any lifecycle_condition;
    GoalHandleGripper::SharedPtr active_goal_handle;
    std::string state = "idle";
    bool executing = false;
    bool goal_accepted = false;
    bool cancel_pending = false;
    bool lifecycle_disable_pending = false;
    bool lifecycle_disable_terminal = false;
    bool lifecycle_disable_failed = false;
    bool lifecycle_cancel_dispatched = false;
    // A Stop found the command already done (fingers within
    // stop_finish_tolerance, or its command_duration_s elapsed): the goal of
    // this command finishes and is never cancelled (also when its goal
    // response arrives after the Stop).
    bool stop_lets_goal_finish = false;
    std::uint64_t lifecycle_disable_command_id = 0;
    std::uint64_t lifecycle_disable_generation = 0;
    std::uint64_t command_id = 0;
    std::optional<core::AddressedGripperCommandIdentityDTO> addressed_identity;
    std::uint64_t generation = 0;
    std::uint64_t revision = 0;
    double progress = 0.0;
    std::optional<core::ScheduleHandle> lifecycle_handle;
    std::uint64_t lifecycle_schedule_generation = 0;
    std::optional<double> start_position;
    std::optional<double> current_position;
    std::optional<double> observed_position;
    std::optional<std::chrono::steady_clock::time_point> observed_at;
    /// This gripper's ring in the signal recorder (empty without one).
    SignalRecorder::SectionPtr signal_section;
    std::uint64_t feedback_messages_received = 0;
    std::uint64_t feedback_samples_matched = 0;
    std::optional<double> max_effort;
    std::optional<core::PartHeldRangeDTO> part_held;
    // A settled non-grasp remains false across arm Stop. Losing ownership
    // invalidates both levels, even when the last action result is retained.
    bool opening_known{false};
    std::optional<core::AcceptedGripDTO> accepted_grip;
    std::shared_ptr<GripperOpeningBand> band{std::make_shared<GripperOpeningBand>()};
    double target_position = 0.0;
    double duration_s = 0.0;
    bool wait_for_duration = false;
    // The controller reported done; the command waits for duration_s.
    bool controller_done = false;
    core::TimePoint started_at_ns = 0;
    std::optional<core::TimePoint> delivered_at_ns;
    std::optional<core::TimePoint> deadline_at_ns;
    std::string commanded_state;
    std::string actuation_kind;
    std::string state_authority;
    std::string completion_policy;
    std::string grasp_confirmation_policy;
    std::string transport_kind;
    core::GripperProjectionState projection_state =
        core::GripperProjectionState::kNotRequired;
    std::string projection_reason;
    int projection_retry_count = 0;
    std::optional<std::size_t> scene_projection_slot;
    std::uint64_t scene_projection_request_id = 0;
    /// Whether the current pending projection has actually entered the worker.
    bool scene_projection_submitted = false;
    std::uint64_t scene_projection_submitted_request_id = 0;
    bool scene_projection_missed_settled = false;
    std::vector<std::string> evidence;
    std::string evidence_state;
    bool externally_failed = false;
    /// The last command's failure (its code, reason and outside text); the
    /// status's `error`.
    std::optional<core::ErrorDTO> failure;
    /// OD-422 (1): this gripper's id and status subject, and its status
    /// changes not yet handed to the observer (under `mutex`). Never
    /// bounded by dropping: every thread that records drains it right after
    /// its locks are released, so it holds what one locked section recorded.
    /// `status_draining`: one drainer at a time, so changes reach the
    /// observer in their recording order without a lock across the call.
    std::string gripper_id;
    std::shared_ptr<const GripperStatusIdentity> status_identity;
    /// This gripper's command admission, guarded by the backend's
    /// `gripper_authority_mutex_` (not `mutex`). The SDK send leaf cannot
    /// take that mutex: the generations publish the same invalidations to
    /// it. Each gripper target has its own, so a Stop, Reset or lifecycle
    /// fence of one target never closes another's.
    std::atomic<std::uint64_t> authority_generation{1};
    std::atomic<std::uint64_t> lifecycle_generation{1};
    bool admission_blocked = false;         // Destructive lifecycle fence.
    bool motion_admission_blocked = false;  // Stop affects motion only.
    std::deque<GripperStatusChange> status_ring;
    std::atomic<bool> status_draining{false};
  };

  struct RosEntities {
    struct ActionLeaf { std::timed_mutex mutex; };
    struct PublisherLeaf {
      enum class State : std::uint8_t { kOpen, kRebindFenced, kRetired };
      std::timed_mutex mutex;
      std::atomic<State> state{State::kOpen};
    };
    std::shared_ptr<Ros2TransportResources> owner;
    std::shared_ptr<std::atomic<bool>> callbacks_enabled;
    // OD-66: the action client's own time-critical group (null on an owner
    // without a time-critical thread: the default group).
    rclcpp::CallbackGroup::SharedPtr action_callback_group;
    rclcpp_action::Client<GripperCommand>::SharedPtr action_client;
    std::shared_ptr<ActionLeaf> action_leaf;
    std::shared_ptr<PublisherLeaf> publisher_leaf;
    std::shared_ptr<std::atomic<int>> action_ready;
    std::shared_ptr<GraphEventObserver> action_graph_observer;
    // -1 until the exact publisher receives a matched event.
    std::shared_ptr<std::atomic<std::int64_t>> command_matches;
    rclcpp::Publisher<sensor_msgs::msg::JointState>::SharedPtr joint_state_pub;
    rclcpp::Subscription<sensor_msgs::msg::JointState>::SharedPtr joint_state_sub;
  };
  [[nodiscard]] static bool old_effect_owner_retired(const GripperRuntime &runtime) noexcept;
  [[nodiscard]] static RosEntities create_ros_entities(
      const std::shared_ptr<Ros2TransportResources> &owner,
      const std::shared_ptr<GripperRuntime> &runtime,
      std::shared_ptr<std::atomic<bool>> callbacks_enabled = {});

  void advance_pneumatic_locked(GripperRuntime &runtime) const;
  // A controller completion of a wait_for_duration command before
  // duration_s has elapsed holds it executing (controller_done); the
  // lifecycle tick then completes it. False when the command completes now.
  bool hold_until_duration_locked(GripperRuntime &runtime) const;
  void confirm_pneumatic_delivery_locked(GripperRuntime &runtime);
  void publish_pneumatic_display(const std::shared_ptr<GripperRuntime> &runtime,
                                 double fallback_position) noexcept;

  std::optional<double>
  scene_group_joint_position(const std::string &group_id,
                             const std::string &joint_name) const;
  bool schedule_gripper_scene_projection_locked(
      const std::shared_ptr<GripperRuntime> &runtime, double position,
      bool terminal);
  void on_gripper_scene_projection_complete(
      const std::weak_ptr<GripperRuntime> &runtime,
      const detail::SceneProjectionCompletion &completion) noexcept;
  void on_gripper_feedback(
      const std::shared_ptr<GripperRuntime> &runtime, std::uint64_t command_id,
      std::uint64_t generation, GoalHandleGripper::SharedPtr,
      const std::shared_ptr<const GripperCommand::Feedback> feedback);
  void on_gripper_result(const std::shared_ptr<GripperRuntime> &runtime,
                         std::uint64_t command_id, std::uint64_t generation,
                         const GoalHandleGripper::WrappedResult &result);
  // Sends the cancel of a pending disable's goal (command_id, generation).
  // For a command already fenced by a Stop/invalidation, the server's
  // ACCEPT settles it like the goal's own result, whichever comes first.
  // send_on_calling_thread: the Stop invalidation sends directly under the
  // action leaf (its caller holds no lock). ROS callbacks keep the
  // StopControl hop: they run under rclcpp_action's internal locks, so
  // entering the leaf there would order those locks before the leaf, the
  // reverse of async_send_goal under the leaf.
  void dispatch_disable_cancel(
      const std::shared_ptr<GripperRuntime> &runtime,
      const std::shared_ptr<RosEntities> &goal_ros,
      const GoalHandleGripper::SharedPtr &goal, std::uint64_t command_id,
      std::uint64_t generation,
      const std::shared_ptr<core::GripperLateCancelSlot> &slot,
      bool settle_lifecycle_on_accept = true,
      bool send_on_calling_thread = false);
  bool
  schedule_gripper_lifecycle(const std::shared_ptr<GripperRuntime> &runtime,
                             std::uint64_t command_id, std::uint64_t generation,
                             core::TimePoint deadline_ns);
  void advance_gripper_command(const std::shared_ptr<GripperRuntime> &runtime,
                               std::uint64_t command_id,
                               std::uint64_t generation,
                               std::uint64_t schedule_generation);

  std::atomic<std::shared_ptr<Ros2TransportResources>> resources_;
  std::shared_ptr<core::IExecutionStateSink> execution_state_sink_;
  core::IClock &clock_;
  core::IScheduler &scheduler_;
  std::unique_ptr<detail::SceneProjectionWorker> scene_projection_worker_;
  bool commanded_sim_;
  bool is_commanded_sim_mode() const noexcept { return commanded_sim_; }
  mutable std::mutex ros_configuration_mutex_;
  bool ros_configuration_complete_ = false;
  std::atomic<bool> shutdown_started_{false};
  // Authority serializes admission/dispatch against reset, stop, and runtime
  // replacement without holding lifecycle or scene locks across ROS waits.
  // Lock order is authority -> map -> per-runtime; callbacks only take the
  // per-runtime leaf lock.
  mutable std::mutex gripper_authority_mutex_;
  std::function<void()> retirement_wake_;
  // Each gripper's admission is its runtime's (GripperRuntime, under this
  // mutex); only the terminal close is the backend's.
  bool gripper_terminally_closed_ = false; // Protected by gripper_authority_mutex_.
  mutable std::mutex gripper_map_mutex_;
  std::unordered_map<std::string, std::shared_ptr<GripperRuntime>> grippers_;

  // OD-422 (1): status changes are recorded under the runtime's mutex
  // (`note_status_change_locked`, memory only, no second lock) and drained
  // to the observer by the recording thread after its locks are released:
  // `StatusFlush` at the backend's entry points (every gripper), and
  // `RuntimeStatusFlush` in callbacks that hold only the runtime (they may
  // outlive the backend; the runtime and the static observer are all they
  // use). Only the outermost flush on a thread drains.
  [[nodiscard]] static core::GripperCommandState status_state_locked(const GripperRuntime &runtime);
  static void note_status_change_locked(GripperRuntime &runtime);
  [[nodiscard]] static GripperStatusChange status_change_locked(const GripperRuntime &runtime);
  static void drain_status_changes(GripperRuntime &runtime) noexcept;
  void flush_status_changes() const noexcept;
  struct StatusFlush {
    explicit StatusFlush(const Ros2GripperCommandBackend &owner) noexcept;
    ~StatusFlush();
    StatusFlush(const StatusFlush &) = delete;
    StatusFlush &operator=(const StatusFlush &) = delete;
    const Ros2GripperCommandBackend &backend;
  };
  struct RuntimeStatusFlush {
    explicit RuntimeStatusFlush(std::shared_ptr<GripperRuntime> owner) noexcept;
    ~RuntimeStatusFlush();
    RuntimeStatusFlush(const RuntimeStatusFlush &) = delete;
    RuntimeStatusFlush &operator=(const RuntimeStatusFlush &) = delete;
    std::shared_ptr<GripperRuntime> runtime;
  };
  std::shared_ptr<const GripperStatusIdentity> status_identity_{
      std::make_shared<const GripperStatusIdentity>()};
  std::atomic<std::uint64_t> next_gripper_command_id_{1};
  std::atomic<std::uint64_t> next_gripper_generation_{1};
};

} // namespace manyforge::ros2_control_execution
