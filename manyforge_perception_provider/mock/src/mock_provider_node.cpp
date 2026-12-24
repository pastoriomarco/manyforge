// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#include "mock_provider_node.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <span>
#include <stdexcept>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/observed_set.hpp>
#include <manyforge_core/types/typed_error.hpp>

namespace manyforge::perception::mock {

namespace {

constexpr std::int64_t kSecond = 1'000'000'000;

std::int64_t SteadyNow() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

}  // namespace

/// The job thread's clock: steady time; a wait ends at its deadline, or
/// early on the goal's cancel or the node's shutdown (a release of `wake`).
class MockProviderNode::GoalClock final : public Clock {
 public:
  GoalClock(MockProviderNode &node, const std::shared_ptr<GoalHandle> &handle)
      : node_(node), handle_(handle) {}
  std::int64_t now_ns() override { return SteadyNow(); }
  bool WaitUntil(const std::int64_t deadline_ns) override {
    return WaitUntil(deadline_ns, [] { return false; });
  }
  /// As above; also ends, true, once `done` holds (checked at each wake).
  template <typename Done>
  bool WaitUntil(const std::int64_t deadline_ns, const Done &done) {
    for (;;) {
      if (node_.signal_.load(std::memory_order_acquire) == kStop) return false;
      // The cancel callback runs before the goal turns canceling; once it
      // has, the job answers canceled.
      if (node_.cancel_requested_.load(std::memory_order_acquire) && handle_->is_canceling())
        return false;
      const auto now = SteadyNow();
      if (now >= deadline_ns || done()) return true;
      // A cancel seen before its goal turned canceling: the transition
      // follows at once in the executor, so re-check after a short wait.
      const auto wait = node_.cancel_requested_.load(std::memory_order_acquire)
                            ? std::min<std::int64_t>(deadline_ns - now, kCancelRecheckNs)
                            : deadline_ns - now;
      if (node_.wake_.try_acquire_for(std::chrono::nanoseconds(wait)))
        node_.wake_pending_.store(false, std::memory_order_release);
    }
  }

 private:
  static constexpr std::int64_t kCancelRecheckNs = 1'000'000;
  MockProviderNode &node_;
  const std::shared_ptr<GoalHandle> &handle_;
};

namespace {

std::string RequiredText(rclcpp::Node &node, const std::string &name) {
  const auto value = node.declare_parameter<std::string>(name, "");
  if (value.empty()) throw std::invalid_argument("parameter " + name + " is required");
  return value;
}

Configuration ReadConfiguration(const std::string &path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) throw std::invalid_argument("cannot read the configuration file " + path);
  const std::string bytes{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  return DecodeConfiguration(content_identity::parse_canonical_json(bytes));
}

}  // namespace

MockProviderNode::MockProviderNode(const rclcpp::NodeOptions &options)
    : rclcpp::Node("perception_mock_provider", options) {
  auto component_id = RequiredText(*this, "component_id");
  auto cell_frame_id = RequiredText(*this, "cell_frame_id");
  const auto file = RequiredText(*this, "configuration_file");
  std::optional<Configuration> configuration;
  try {
    configuration = ReadConfiguration(file);
  } catch (const std::exception &error) {
    // OD-477: reported on the status echo; the process keeps running.
    StartConfigurationInvalid(error.what());
    return;
  }
  NodeSettings settings{std::move(component_id), std::move(cell_frame_id),
                        std::move(*configuration)};
  auto reader = std::make_unique<ManagerSceneReader>(RequiredText(*this, "manager_run_root"),
                                                     settings.component_id);
  Start(std::move(settings), std::move(reader));
}

void MockProviderNode::StartConfigurationInvalid(std::string reason) {
  RCLCPP_ERROR(get_logger(), "Perception Mock provider configuration invalid: %s", reason.c_str());
  configuration_invalid_ =
      reason.empty() ? "the perception provider configuration is invalid" : std::move(reason);
  const auto latched = rclcpp::QoS(1).reliable().transient_local();
  status_publisher_ = create_publisher<ProviderStatus>("status", latched);
  PublishStatus(false);
  enabled_ = create_subscription<std_msgs::msg::Bool>(
      "enabled", latched, [this](const std_msgs::msg::Bool &) { PublishStatus(false); });
}

void MockProviderNode::PublishStatus(const bool accepting) {
  ProviderStatus status;
  if (!configuration_invalid_.empty()) {
    status.state = ProviderStatus::CONFIGURATION_INVALID;
    status.reason = configuration_invalid_;
  } else {
    status.state = accepting ? ProviderStatus::ACCEPTING : ProviderStatus::NOT_ACCEPTING;
  }
  status_publisher_->publish(status);
}

MockProviderNode::MockProviderNode(const rclcpp::NodeOptions &options, NodeSettings settings,
                                   std::unique_ptr<SceneReader> reader)
    : rclcpp::Node("perception_mock_provider", options) {
  Start(std::move(settings), std::move(reader));
}

void MockProviderNode::Start(NodeSettings settings, std::unique_ptr<SceneReader> reader) {
  component_id_ = std::move(settings.component_id);
  cell_frame_id_ = std::move(settings.cell_frame_id);
  optical_frame_ = settings.configuration.optical_frame;
  camera_wait_ = settings.camera_wait;
  if (optical_frame_.empty())
    throw std::invalid_argument("the Mock provider needs its camera's optical frame");
  // OD-471 M: the cell TF, fed on this node's executor (no thread of its own).
  transforms_ = std::make_unique<tf2_ros::Buffer>(get_clock());
  transform_listener_ = std::make_unique<tf2_ros::TransformListener>(*transforms_, this, false);
  provider_session_ = "mock:" + component_id_ + ":" + std::to_string(SteadyNow());
  backend_.emplace(std::move(settings.configuration));
  reader_ = std::move(reader);
  const auto bin = backend_->configuration().bin_contents.size();
  query_.reserve(bin);
  query_ids_.reserve(bin);
  query_states_ = std::make_unique<ObjectState[]>(bin == 0U ? 1U : bin);
  row_states_ = std::make_unique<ObjectState[]>(bin == 0U ? 1U : bin);

  const auto latched = rclcpp::QoS(1).reliable().transient_local();
  status_publisher_ = create_publisher<ProviderStatus>("status", latched);
  PublishStatus(false);
  enabled_ = create_subscription<std_msgs::msg::Bool>(
      "enabled", latched, [this](const std_msgs::msg::Bool &message) { OnEnabled(message); });
  server_ = rclcpp_action::create_server<Action>(
      this, "estimate_instances",
      [this](const rclcpp_action::GoalUUID &uuid, std::shared_ptr<const Action::Goal> goal) {
        return OnGoal(uuid, std::move(goal));
      },
      [this](std::shared_ptr<GoalHandle> handle) { return OnCancel(std::move(handle)); },
      [this](std::shared_ptr<GoalHandle> handle) { OnAccepted(std::move(handle)); });
  // Finish creating the ROS entities before starting the joinable worker.
  worker_ = std::thread([this] { Work(); });
}

MockProviderNode::~MockProviderNode() {
  signal_.store(kStop, std::memory_order_release);
  signal_.notify_one();
  Wake();
  if (worker_.joinable()) worker_.join();
}

void MockProviderNode::Wake() noexcept {
  if (!wake_pending_.exchange(true, std::memory_order_acq_rel)) wake_.release();
}

void MockProviderNode::OnEnabled(const std_msgs::msg::Bool &message) {
  accepting_.store(message.data, std::memory_order_release);
  PublishStatus(message.data);
}

rclcpp_action::GoalResponse MockProviderNode::OnGoal(const rclcpp_action::GoalUUID &,
                                                     std::shared_ptr<const Action::Goal>) {
  // Not accepting: refused without claiming the slot.
  if (!accepting_.load(std::memory_order_acquire)) return rclcpp_action::GoalResponse::REJECT;
  bool free = false;
  return busy_.compare_exchange_strong(free, true, std::memory_order_acq_rel)
             ? rclcpp_action::GoalResponse::ACCEPT_AND_EXECUTE
             : rclcpp_action::GoalResponse::REJECT;
}

rclcpp_action::CancelResponse MockProviderNode::OnCancel(std::shared_ptr<GoalHandle>) {
  // One goal at a time: the request is the current goal's. Ends a pose-time
  // wait early without blocking.
  cancel_requested_.store(true, std::memory_order_release);
  Wake();
  return rclcpp_action::CancelResponse::ACCEPT;
}

void MockProviderNode::OnAccepted(std::shared_ptr<GoalHandle> handle) {
  // This goal holds the claim OnGoal made, so nothing else writes pending_.
  cancel_requested_.store(false, std::memory_order_release);
  pending_ = std::move(handle);
  signal_.store(kGoal, std::memory_order_release);
  signal_.notify_one();
}

void MockProviderNode::Work() {
  for (;;) {
    signal_.wait(kIdle, std::memory_order_acquire);
    auto expected = kGoal;
    // Fails only on kStop (a stop wins over a goal not yet taken).
    if (!signal_.compare_exchange_strong(expected, kIdle, std::memory_order_acq_rel)) return;
    const auto handle = std::move(pending_);
    const auto [terminal, result] = Serve(handle);
    // Free before the answer leaves: a client that sends its next goal on
    // this result is never refused as busy.
    busy_.store(false, std::memory_order_release);
    switch (terminal) {
      case Terminal::kSucceed: handle->succeed(result); break;
      case Terminal::kAbort: handle->abort(result); break;
      case Terminal::kCanceled: handle->canceled(result); break;
      case Terminal::kNone: return;  // shutting down: the handle ends it
    }
  }
}

bool MockProviderNode::AwaitCamera(GoalClock &clock) {
  const tf2::BufferCore &frames = *transforms_;
  const auto arrived = [&] {
    return frames.canTransform(optical_frame_, cell_frame_id_, tf2::TimePointZero);
  };
  if (arrived()) return true;
  // tf2 calls back from its subscription when the transform arrives; the
  // node outlives the request (the job thread is joined first).
  const auto request = transforms_->addTransformableRequest(
      [this](tf2::TransformableRequestHandle, const std::string &, const std::string &,
             tf2::TimePoint, tf2::TransformableResult) { Wake(); },
      optical_frame_, cell_frame_id_, tf2::TimePointZero);
  const bool served = clock.WaitUntil(clock.now_ns() + camera_wait_.count(), arrived);
  transforms_->cancelTransformableRequest(request);
  return served;
}

bool MockProviderNode::ReadScene(const std::uint64_t observation) {
  const auto rows = backend_->RowsToCheck(observation);
  if (rows.empty()) return true;
  query_.clear();
  query_ids_.clear();
  const core::ControllableComponentId component(component_id_);
  for (std::uint32_t row = 0; row < rows.size(); ++row)
    query_.emplace_back(core::ObservedObjectId(component, observation - 1U, row).value(), row);
  std::sort(query_.begin(), query_.end());
  for (const auto &entry : query_) query_ids_.push_back(entry.first);
  const auto error =
      reader_->Read(query_ids_, std::span<ObjectState>(query_states_.get(), query_.size()));
  if (error) {
    RCLCPP_ERROR(get_logger(), "%s", core::ErrorJson(*error).c_str());
    return false;
  }
  for (std::size_t i = 0; i < query_.size(); ++i) row_states_[query_[i].second] = query_states_[i];
  backend_->ApplyScene(observation,
                       std::span<const ObjectState>(row_states_.get(), rows.size()));
  return true;
}

std::pair<MockProviderNode::Terminal, std::shared_ptr<MockProviderNode::Action::Result>>
MockProviderNode::Serve(const std::shared_ptr<GoalHandle> &handle) {
  const auto goal = handle->get_goal();
  auto result = std::make_shared<Action::Result>();
  result->request_id = goal->request_id;
  result->attempt = goal->attempt;
  result->provider_session = provider_session_;
  result->capture.frame_id = optical_frame_;

  GoalClock clock(*this, handle);
  const auto interrupted = [&]() -> std::pair<Terminal, std::shared_ptr<Action::Result>> {
    if (signal_.load(std::memory_order_acquire) == kStop) return {Terminal::kNone, result};
    result->outcome = Action::Result::CANCELLED;
    return {Terminal::kCanceled, result};
  };
  if (!AwaitCamera(clock)) return interrupted();
  result->capture.stamp = now();

  // OD-471 M: the camera's view of the cell, `optical ← cell`, the newest
  // the buffer has; the capture takes that transform's time, or
  // now() for a static-only chain (valid at every time).
  Pose optical_from_cell;
  try {
    const auto transform =
        transforms_->lookupTransform(optical_frame_, cell_frame_id_, tf2::TimePointZero);
    if (transform.header.stamp.sec != 0 || transform.header.stamp.nanosec != 0U)
      result->capture.stamp = transform.header.stamp;
    const auto &t = transform.transform.translation;
    const auto &q = transform.transform.rotation;
    optical_from_cell = Pose{{t.x, t.y, t.z}, {q.x, q.y, q.z, q.w}};
  } catch (const tf2::TransformException &error) {
    RCLCPP_ERROR(get_logger(), "No transform %s <- %s: %s", optical_frame_.c_str(),
                 cell_frame_id_.c_str(), error.what());
    result->outcome = Action::Result::FAILED;
    result->reason = Action::Result::REASON_CAMERA_FRAME_UNAVAILABLE;
    return {Terminal::kAbort, result};
  }

  auto capture_feedback = std::make_shared<Action::Feedback>();
  capture_feedback->kind = Action::Feedback::KIND_CAPTURE;
  capture_feedback->request_id = result->request_id;
  capture_feedback->attempt = result->attempt;
  capture_feedback->provider_session = result->provider_session;
  capture_feedback->capture = result->capture;
  capture_feedback->capture_epoch = result->capture_epoch;
  capture_feedback->calibration_id = result->calibration_id;
  if (!handle->is_canceling()) handle->publish_feedback(capture_feedback);

  if (!ReadScene(goal->observation)) {
    result->outcome = Action::Result::FAILED;
    result->reason = Action::Result::REASON_SCENE_READ_FAILED;
    return {Terminal::kAbort, result};
  }
  if (handle->is_canceling()) {
    result->outcome = Action::Result::CANCELLED;
    return {Terminal::kCanceled, result};
  }

  const auto started = clock.now_ns();
  const Goal request{goal->model_id,
                     goal->model_revision,
                     goal->observation,
                     goal->max_instances,
                     goal->max_posed,
                     static_cast<std::int64_t>(goal->work_budget.sec) * kSecond +
                         goal->work_budget.nanosec,
                     goal->min_detection_score};
  const auto answer = backend_->Estimate(request, clock);
  result->detections_total = answer.detections_total;
  result->detections.reserve(answer.detections.size());
  result->instances.reserve(answer.detections.size());
  for (std::uint32_t row = 0; row < answer.detections.size(); ++row) {
    const auto &found = answer.detections[row];
    auto &detection = result->detections.emplace_back();
    detection.index = row;
    detection.detection_score = found.score;
    detection.class_id = found.class_id;
    detection.selected = true;
    auto &instance = result->instances.emplace_back();
    instance.index = row;
    instance.method = manyforge_perception_interfaces::msg::Instance::ESTIMATED;
    instance.pose.header = result->capture;
    switch (found.unposed) {
      case Unposed::kPosed: {
        instance.status = manyforge_perception_interfaces::msg::Instance::POSED;
        instance.score = found.score;
        // In the capture's optical frame, as a real provider answers (C13).
        const auto pose = Compose(optical_from_cell, found.pose_in_cell);
        instance.pose.pose.position.x = pose.position_m[0];
        instance.pose.pose.position.y = pose.position_m[1];
        instance.pose.pose.position.z = pose.position_m[2];
        instance.pose.pose.orientation.x = pose.orientation_xyzw[0];
        instance.pose.pose.orientation.y = pose.orientation_xyzw[1];
        instance.pose.pose.orientation.z = pose.orientation_xyzw[2];
        instance.pose.pose.orientation.w = pose.orientation_xyzw[3];
        break;
      }
      case Unposed::kMaxPosed:
        instance.status = manyforge_perception_interfaces::msg::Instance::NOT_ATTEMPTED;
        instance.reason = "max_posed";
        break;
      case Unposed::kWorkBudget:
        instance.status = manyforge_perception_interfaces::msg::Instance::NOT_ATTEMPTED;
        instance.reason = "work_budget";
        break;
    }
  }
  result->timing.estimated = answer.posed;
  result->timing.work_ms = static_cast<double>(clock.now_ns() - started) / 1e6;
  result->timing.total_ms = result->timing.work_ms;
  switch (answer.outcome) {
    case Outcome::kComplete:
      result->outcome = Action::Result::COMPLETE;
      return {Terminal::kSucceed, result};
    case Outcome::kValidEmpty:
      result->outcome = Action::Result::VALID_EMPTY;
      return {Terminal::kSucceed, result};
    case Outcome::kPartial:
      result->outcome = Action::Result::PARTIAL;
      return {Terminal::kSucceed, result};
    case Outcome::kFailed:
      result->outcome = Action::Result::FAILED;
      result->reason = Action::Result::REASON_MODEL_MISMATCH;
      return {Terminal::kAbort, result};
    case Outcome::kInterrupted:
      return interrupted();
  }
  return {Terminal::kAbort, result};  // unreachable: every outcome is listed
}

}  // namespace manyforge::perception::mock
