#include "ros_perception_action_link.hpp"

#include <manyforge_ros2_control_execution/graph_event_observer.hpp>
#include <manyforge_ros2_control_execution/ros2_transport_resources.hpp>
#include <manyforge_core/execution_event_change_signal.hpp>

#include <tf2/buffer_core.hpp>
#include <tf2_ros/transform_listener.hpp>

#include <chrono>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <utility>

namespace manyforge::roboplan_backend {
namespace {

/// No retired publisher: never a key (keys have 63 bits).
constexpr std::uint64_t kNoPublisher = ~std::uint64_t{0};

/// A publisher's key: 63-bit FNV-1a of its GID (identity of the provider
/// process that sent an echo; a restarted provider has a new GID).
std::uint64_t PublisherKey(const rmw_gid_t &gid) noexcept {
  std::uint64_t hash = 14695981039346656037ULL;
  for (const auto byte : gid.data) {
    hash ^= static_cast<std::uint8_t>(byte);
    hash *= 1099511628211ULL;
  }
  return hash >> 1U;
}

using Action = RosPerceptionActionLink::Action;
using ProviderStatus = manyforge_perception_interfaces::msg::ProviderStatus;
using GoalHandle = rclcpp_action::ClientGoalHandle<Action>;

PerceptionCapture CaptureOf(const auto &message) {
  const auto &stamp = message.capture.stamp;
  return {message.request_id, message.attempt, message.provider_session, message.capture.frame_id,
          static_cast<std::int64_t>(stamp.sec) * 1'000'000'000 + stamp.nanosec,
          message.capture_epoch, message.calibration_id};
}

builtin_interfaces::msg::Duration DurationOf(const std::chrono::nanoseconds duration) {
  builtin_interfaces::msg::Duration message;
  const auto count = duration.count();
  message.sec = static_cast<std::int32_t>(count / 1'000'000'000);
  message.nanosec = static_cast<std::uint32_t>(count % 1'000'000'000);
  return message;
}

/// Response and first cancellation each publish one bit. Whichever
/// arrives second sends the cancellation. A repeated cancellation (for
/// example at the deadline) never sends twice. No ROS callback takes a lock.
struct SentGoal final {
  static constexpr unsigned kAccepted = 1U;
  static constexpr unsigned kCancelled = 2U;
  std::atomic<unsigned> state{};
  GoalHandle::SharedPtr handle;
  std::weak_ptr<rclcpp_action::Client<Action>> client;

  void Publish(unsigned bit) noexcept {
    const auto previous = state.fetch_or(bit, std::memory_order_acq_rel);
    if ((previous | bit) != (kAccepted | kCancelled) || (previous & bit) != 0U) return;
    try {
      if (auto owned = client.lock()) owned->async_cancel_goal(handle);
    } catch (...) {
      // The goal already ended: its result is the answer.
    }
  }
};

class GoalHandleRef final : public IPerceptionGoalHandle {
 public:
  explicit GoalHandleRef(std::shared_ptr<SentGoal> sent) : sent_(std::move(sent)) {}
  void Cancel() noexcept override { sent_->Publish(SentGoal::kCancelled); }

 private:
  std::shared_ptr<SentGoal> sent_;
};

/// tf2's answer for a request that can never be met (its stamp is older
/// than the cache holds).
constexpr tf2::TransformableRequestHandle kNeverTransformable = 0xffffffffffffffffULL;

/// OD-469 P2-1: the transform cache (tf2's default, 10 s).
constexpr std::chrono::seconds kTransformCache{10};

/// One pending transformable request (the primitive under tf2_ros
/// `Buffer::waitForTransform` and `MessageFilter`, without their timer
/// entity); Cancel removes it from the buffer.
class TransformWait final : public IPerceptionTransformWait {
 public:
  TransformWait(std::weak_ptr<tf2::BufferCore> buffer, tf2::TransformableRequestHandle handle)
      : buffer_(std::move(buffer)), handle_(handle) {}
  void Cancel() noexcept override {
    if (auto buffer = buffer_.lock()) buffer->cancelTransformableRequest(handle_);
  }

 private:
  std::weak_ptr<tf2::BufferCore> buffer_;
  tf2::TransformableRequestHandle handle_;
};

/// The transform `target ← source` at `time`, or none (the lookup failed).
std::optional<PerceptionTransform> LookUp(const tf2::BufferCore &buffer, const std::string &target,
                                          const std::string &source, const tf2::TimePoint time) {
  try {
    const auto stamped = buffer.lookupTransform(target, source, time);
    const auto &t = stamped.transform;
    return PerceptionTransform{{t.translation.x, t.translation.y, t.translation.z},
                               {t.rotation.x, t.rotation.y, t.rotation.z, t.rotation.w}};
  } catch (const std::exception &) {
    return std::nullopt;
  }
}

}  // namespace

/// One status echo of the provider (OD-477: the reason only for an invalid
/// configuration).
struct RosPerceptionActionLink::Report final {
  std::uint64_t publisher{};
  std::uint8_t state{};
  std::string reason;
};

/// The adapter action's report watch (WatchReport), published as one atomic
/// weak pointer and called outside the link mutex.
struct RosPerceptionActionLink::ReportWatch final {
  std::atomic<std::weak_ptr<const std::function<void()>>> watcher;
  void Wake() const {
    if (const auto call = watcher.load(std::memory_order_acquire).lock()) (*call)();
  }
};

struct RosPerceptionActionLink::State final {
  rclcpp::Node::SharedPtr node;
  std::weak_ptr<ros2_control_execution::Ros2TransportResources> owner;
  std::shared_ptr<std::atomic<bool>> active;
  rclcpp_action::Client<Action>::SharedPtr client;
  rclcpp::Publisher<std_msgs::msg::Bool>::SharedPtr enabled;
  rclcpp::Subscription<ProviderStatus>::SharedPtr status_echo;
  /// The provider's last status echo (OD-466 (8), OD-477) with its
  /// publisher, a 63-bit FNV-1a hash of the echo's publisher GID; null = none
  /// yet. The callback only stores it (one atomic store, no lock).
  std::atomic<std::shared_ptr<const Report>> echo;
  /// The publisher whose echo a Prepare or Recover retired (ForgetReport):
  /// its echoes, also late ones, read as no report. kNoPublisher = none.
  std::atomic<std::uint64_t> retired{kNoPublisher};
  /// OD-469 P2-1: the shared host TF at capture stamps. Only an ownerless
  /// link holds its own listener.
  std::shared_ptr<tf2::BufferCore> transforms;
  std::unique_ptr<tf2_ros::TransformListener> transform_listener;
  /// E6: the node's graph changes (the provider's server discovered) wake
  /// the report watch; on the adapter executor, no wait.
  std::unique_ptr<ros2_control_execution::GraphEventObserver> graph_observer;
};

struct RosPerceptionActionLink::Rebind final {
  std::shared_ptr<State> old_state;
  std::shared_ptr<State> replacement;
};

RosPerceptionActionLink::RosPerceptionActionLink(
    rclcpp::Node::SharedPtr node, std::string ros_namespace,
    std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner)
    : ros_namespace_(std::move(ros_namespace)), report_watch_(std::make_shared<ReportWatch>()) {
  if (!node || ros_namespace_.empty() || ros_namespace_.front() != '/')
    throw std::invalid_argument("the perception action link needs a node and a namespace");
  state_ = CreateState(std::move(node), std::move(owner), std::make_shared<std::atomic<bool>>(true));
}

std::shared_ptr<RosPerceptionActionLink::State> RosPerceptionActionLink::CreateState(
    rclcpp::Node::SharedPtr node,
    std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner,
    std::shared_ptr<std::atomic<bool>> active) {
  auto transforms = owner ? owner->transform_buffer() : nullptr;
  std::shared_ptr<State> result;
  auto create = [&] {
    auto state = std::make_shared<State>();
    state->node = std::move(node);
    state->owner = owner;
    state->active = std::move(active);
    state->client =
        rclcpp_action::create_client<Action>(state->node, ros_namespace_ + "/estimate_instances");
    const auto latched = rclcpp::QoS(1).reliable().transient_local();
    state->enabled =
        state->node->create_publisher<std_msgs::msg::Bool>(ros_namespace_ + "/enabled", latched);
    std::weak_ptr<State> weak = state;
    state->status_echo = state->node->create_subscription<ProviderStatus>(
        ros_namespace_ + "/status", latched,
        [weak, watch = report_watch_](const ProviderStatus &message,
                                      const rclcpp::MessageInfo &info) {
          if (auto held = weak.lock()) {
            if (!held->active->load(std::memory_order_acquire)) return;
            auto report = std::make_shared<const Report>(Report{
                PublisherKey(info.get_rmw_message_info().publisher_gid), message.state,
                message.state == ProviderStatus::CONFIGURATION_INVALID ? message.reason : std::string()});
            if (report->publisher == held->retired.load(std::memory_order_acquire)) return;
            // Bootstrap and the sequencer use different publishers. A late
            // startup sample must not replace the sequencer's normal or
            // invalid report. ForgetReport retires it at the next Prepare.
            if (report->state == ProviderStatus::AWAITING_CAMERA && CurrentReport(*held)) return;
            const auto prior = held->echo.exchange(report, std::memory_order_acq_rel);
            if (!prior || prior->publisher != report->publisher || prior->state != report->state ||
                prior->reason != report->reason) {
              core::NotifyComponentChange();
            }
            watch->Wake();
          }
        });
    state->transforms = std::move(transforms);
    if (!state->transforms) {
      state->transforms = std::make_shared<tf2::BufferCore>(kTransformCache);
      state->transform_listener =
          std::make_unique<tf2_ros::TransformListener>(*state->transforms, state->node, false);
    }
    state->graph_observer = std::make_unique<ros2_control_execution::GraphEventObserver>(
        state->node, state->node->get_node_base_interface()->get_default_callback_group(),
        [watch = report_watch_, active = std::weak_ptr(state->active)] {
          if (const auto gate = active.lock(); gate && gate->load(std::memory_order_acquire))
            watch->Wake();
        },
        // OD-644: re-check while the provider's server is listed but not
        // matched. Not gated by `active`: a staged link activated later must
        // not have disarmed while inactive (the refresh above is gated).
        [weak, matched = false, goal_service = ros2_control_execution::ActionGoalServiceName(
             ros_namespace_ + "/estimate_instances")]() mutable {
          const auto held = weak.lock();
          if (!held) return false;
          const bool ready = held->client->action_server_is_ready();
          // An Enable during camera startup has no action watcher left.
          // Reconcile on a match change, never on unrelated graph traffic.
          if (std::exchange(matched, ready) != ready &&
              held->active->load(std::memory_order_acquire)) {
            const auto report = CurrentReport(*held);
            if (report && report->state == ProviderStatus::ACCEPTING)
              core::NotifyComponentChange();
          }
          return ros2_control_execution::ListedButUnready(*held->node, ready, goal_service);
        });
    result = owner ? owner->retain_entity(std::move(state)) : std::move(state);
  };
  if (owner)
    owner->invoke_creation(create);
  else
    create();
  return result;
}

PerceptionAnswer RosPerceptionActionLink::AnswerOf(const Action::Result &result) {
  PerceptionAnswer answer;
  switch (result.outcome) {
    case Action::Result::COMPLETE: answer.outcome = PerceptionOutcome::kComplete; break;
    case Action::Result::VALID_EMPTY: answer.outcome = PerceptionOutcome::kValidEmpty; break;
    case Action::Result::PARTIAL: answer.outcome = PerceptionOutcome::kPartial; break;
    case Action::Result::CANCELLED: answer.outcome = PerceptionOutcome::kCancelled; break;
    default: answer.outcome = PerceptionOutcome::kFailed; break;
  }
  // Mock needs the inverse transform to synthesize its poses. Expose the
  // same host outcome as a missing transform during conversion to the cell.
  if (result.outcome == Action::Result::FAILED &&
      result.reason == Action::Result::REASON_CAMERA_FRAME_UNAVAILABLE) {
    answer.outcome = PerceptionOutcome::kPoseNotInCellFrame;
    return answer;
  }
  answer.reason = result.reason;
  answer.detections_total = result.detections_total;
  answer.capture = CaptureOf(result);
  bool outside_capture_frame = false;
  answer.posed.reserve(result.instances.size());
  for (const auto &instance : result.instances) {
    if (instance.status != manyforge_perception_interfaces::msg::Instance::POSED) continue;
    PerceivedInstance posed;
    posed.index = instance.index;
    posed.score = instance.score;
    for (const auto &detection : result.detections) {
      if (detection.index != instance.index) continue;
      posed.class_id = detection.class_id;
      break;
    }
    // The one transform converts the capture frame (OD-469 P2-1).
    if (instance.pose.header.frame_id != result.capture.frame_id) outside_capture_frame = true;
    const auto &pose = instance.pose.pose;
    posed.position_m = {pose.position.x, pose.position.y, pose.position.z};
    posed.orientation_xyzw = {pose.orientation.x, pose.orientation.y, pose.orientation.z,
                              pose.orientation.w};
    answer.posed.push_back(std::move(posed));
  }
  if (outside_capture_frame && (answer.outcome == PerceptionOutcome::kComplete ||
                                answer.outcome == PerceptionOutcome::kPartial)) {
    answer.outcome = PerceptionOutcome::kPoseNotInCellFrame;
    answer.posed.clear();
  }
  return answer;
}

std::unique_ptr<IPerceptionTransformWait> RosPerceptionActionLink::AwaitTransform(
    const std::string &target_frame, const std::string &source_frame, const std::int64_t stamp_ns,
    std::function<void(std::optional<PerceptionTransform>)> done) {
  // tf2 interprets zero as "latest"; a capture must supply an exact stamp.
  if (stamp_ns <= 0 || target_frame.empty() || source_frame.empty()) {
    done(std::nullopt);
    return nullptr;
  }
  std::shared_ptr<State> state;
  {
    const std::lock_guard lock(state_mutex_);
    state = state_;
  }
  const tf2::TimePoint stamp{std::chrono::nanoseconds(stamp_ns)};
  auto finish = std::make_shared<std::function<void(std::optional<PerceptionTransform>)>>(
      std::move(done));
  // The callback runs from tf2's `/tf` handling on the listener executor
  // (the buffer holds it, so the raw buffer outlives it): a lookup in
  // memory and a hand-on, never a wait. tf2 holds none of its frame locks
  // while it calls it.
  const auto *buffer = state->transforms.get();
  const auto handle = state->transforms->addTransformableRequest(
      [buffer, finish](tf2::TransformableRequestHandle, const std::string &target,
                       const std::string &source, const tf2::TimePoint time,
                       const tf2::TransformableResult result) {
        (*finish)(result == tf2::TransformAvailable ? LookUp(*buffer, target, source, time)
                                                    : std::nullopt);
      },
      target_frame, source_frame, stamp);
  if (handle == 0U) {  // available now (or the same frame)
    (*finish)(LookUp(*buffer, target_frame, source_frame, stamp));
    return nullptr;
  }
  if (handle == kNeverTransformable) {  // older than the cache holds
    (*finish)(std::nullopt);
    return nullptr;
  }
  return std::make_unique<TransformWait>(state->transforms, handle);
}

RosPerceptionActionLink::Action::Goal RosPerceptionActionLink::GoalOf(const PerceptionGoal &goal) {
  Action::Goal message;
  message.request_id = std::to_string(goal.observation);
  message.attempt = 1U;
  message.model_id = goal.model_id;
  message.model_revision = goal.model_revision;
  message.capture_mode = Action::Goal::CAPTURE_NEXT;
  message.max_instances = goal.max_instances;
  message.max_posed = goal.max_posed;
  message.observation = goal.observation;
  message.order = Action::Goal::ORDER_SCORE;
  // OD-472 X1: the component's reuse policy (REUSE_NONE by default).
  switch (goal.reuse_policy) {
    case PerceptionReusePolicy::kNone: message.reuse_policy = Action::Goal::REUSE_NONE; break;
    case PerceptionReusePolicy::kRefine: message.reuse_policy = Action::Goal::REUSE_REFINE; break;
    case PerceptionReusePolicy::kReuseAndRefine:
      message.reuse_policy = Action::Goal::REUSE_AND_REFINE;
      break;
  }
  if (goal.work_budget) message.work_budget = DurationOf(*goal.work_budget);
  return message;
}

std::unique_ptr<IPerceptionGoalHandle> RosPerceptionActionLink::Send(
    const PerceptionGoal &goal, std::function<void(PerceptionAnswer)> done, OnCapture capture) {
  std::shared_ptr<State> state;
  {
    const std::lock_guard lock(state_mutex_);
    state = state_;
  }
  auto message = GoalOf(goal);
  auto sent = std::make_shared<SentGoal>();
  sent->client = state->client;
  auto finish = std::make_shared<std::function<void(PerceptionAnswer)>>(std::move(done));
  rclcpp_action::Client<Action>::SendGoalOptions options;
  options.goal_response_callback = [sent, finish](const GoalHandle::SharedPtr &handle) {
    if (!handle) {
      PerceptionAnswer rejected;
      rejected.outcome = PerceptionOutcome::kRejected;
      (*finish)(std::move(rejected));
      return;
    }
    sent->handle = handle;
    sent->Publish(SentGoal::kAccepted);
  };
  options.feedback_callback = [capture = std::move(capture)](
      GoalHandle::SharedPtr, const std::shared_ptr<const Action::Feedback> &feedback) {
    if (feedback && feedback->kind == Action::Feedback::KIND_CAPTURE)
      capture(CaptureOf(*feedback));
  };
  options.result_callback = [finish](const GoalHandle::WrappedResult &wrapped) {
    if (!wrapped.result) {
      PerceptionAnswer failed;
      failed.outcome = wrapped.code == rclcpp_action::ResultCode::CANCELED
                           ? PerceptionOutcome::kCancelled
                           : PerceptionOutcome::kFailed;
      (*finish)(std::move(failed));
      return;
    }
    (*finish)(AnswerOf(*wrapped.result));
  };
  // A provider that is not there never answers: the observe time limit
  // ends that wait (OD-466 (2)).
  static_cast<void>(state->client->async_send_goal(message, options));
  return std::make_unique<GoalHandleRef>(std::move(sent));
}

bool RosPerceptionActionLink::Accepting() const {
  std::shared_ptr<State> state;
  {
    const std::lock_guard lock(state_mutex_);
    state = state_;
  }
  const auto echo = CurrentReport(*state);
  return echo && echo->state == ProviderStatus::ACCEPTING;
}

std::shared_ptr<const RosPerceptionActionLink::Report> RosPerceptionActionLink::CurrentReport(
    const State &state) {
  auto echo = state.echo.load(std::memory_order_acquire);
  // Read here, not in the callback: a retired publisher's late echo never
  // counts, whatever the order of the store and the retirement.
  if (!echo || echo->publisher == state.retired.load(std::memory_order_acquire)) return nullptr;
  return echo;
}

std::optional<std::string> RosPerceptionActionLink::ConfigurationInvalid() const {
  std::shared_ptr<State> state;
  {
    const std::lock_guard lock(state_mutex_);
    state = state_;
  }
  const auto echo = CurrentReport(*state);
  if (!echo || echo->state != ProviderStatus::CONFIGURATION_INVALID) return std::nullopt;
  return echo->reason;
}

bool RosPerceptionActionLink::Reported() const {
  std::shared_ptr<State> state;
  {
    const std::lock_guard lock(state_mutex_);
    state = state_;
  }
  const auto echo = CurrentReport(*state);
  return echo && (echo->state == ProviderStatus::NOT_ACCEPTING || echo->state == ProviderStatus::ACCEPTING);
}

bool RosPerceptionActionLink::AwaitingCamera() const {
  std::shared_ptr<State> state;
  {
    const std::lock_guard lock(state_mutex_);
    state = state_;
  }
  const auto echo = CurrentReport(*state);
  return echo && echo->state == ProviderStatus::AWAITING_CAMERA;
}

void RosPerceptionActionLink::ForgetReport() noexcept {
  std::shared_ptr<State> state;
  {
    const std::lock_guard lock(state_mutex_);
    state = state_;
  }
  const auto echo = state->echo.load(std::memory_order_acquire);
  if (echo) state->retired.store(echo->publisher, std::memory_order_release);
}

void RosPerceptionActionLink::WatchReport(std::weak_ptr<const std::function<void()>> on_report) {
  report_watch_->watcher.store(std::move(on_report), std::memory_order_release);
}

bool RosPerceptionActionLink::ServerReady() const {
  std::shared_ptr<State> state;
  {
    const std::lock_guard lock(state_mutex_);
    state = state_;
  }
  // A read of the client's graph view, outside state_mutex_; never waits.
  return state->client->action_server_is_ready();
}

void RosPerceptionActionLink::SetEnabled(const bool enabled) {
  std::shared_ptr<State> state;
  {
    const std::lock_guard lock(state_mutex_);
    state = state_;
  }
  std_msgs::msg::Bool message;
  message.data = enabled;
  state->enabled->publish(message);
}

std::shared_ptr<void> RosPerceptionActionLink::Stage(const std::shared_ptr<Owner> &expected,
                                                     const std::shared_ptr<Owner> &owner,
                                                     Gate active) {
  if (!expected || !owner || !active || active->load(std::memory_order_acquire))
    throw std::invalid_argument("perception ROS rebind requires an inactive gate and owner");
  std::shared_ptr<State> old;
  {
    const std::lock_guard lock(state_mutex_);
    old = state_;
  }
  if (old->owner.lock() != expected)
    throw std::invalid_argument("perception ROS rebind owner changed");
  return std::make_shared<Rebind>(
      Rebind{std::move(old), CreateState(owner->node(), owner, std::move(active))});
}

bool RosPerceptionActionLink::Validate(const std::shared_ptr<void> &staged) const {
  const auto rebind = std::static_pointer_cast<Rebind>(staged);
  if (!rebind || rebind->replacement->active->load(std::memory_order_acquire)) return false;
  const std::lock_guard lock(state_mutex_);
  return state_ == rebind->old_state;
}

void RosPerceptionActionLink::Commit(const std::shared_ptr<void> &staged) noexcept {
  const auto rebind = std::static_pointer_cast<Rebind>(staged);
  const std::lock_guard lock(state_mutex_);
  rebind->replacement->echo.store(state_->echo.load(std::memory_order_acquire),
                                  std::memory_order_release);
  rebind->replacement->retired.store(state_->retired.load(std::memory_order_acquire),
                                     std::memory_order_release);
  state_ = rebind->replacement;
}

}  // namespace manyforge::roboplan_backend
