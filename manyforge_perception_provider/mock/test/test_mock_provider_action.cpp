// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
//
// The Mock provider's action server against a real rclcpp_action client of
// the generated `EstimateInstances` types (C7, C13), with the Manager scene
// read replaced by a stand-in at the node's one reader seam.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <geometry_msgs/msg/transform_stamped.hpp>
#include <tf2_ros/static_transform_broadcaster.hpp>

#include "mock_provider_node.hpp"

namespace manyforge::perception::mock {
namespace {

using namespace std::chrono_literals;
using Action = MockProviderNode::Action;
using ClientHandle = rclcpp_action::ClientGoalHandle<Action>;
using ProviderStatus = manyforge_perception_interfaces::msg::ProviderStatus;

class FakeSceneReader final : public SceneReader {
 public:
  std::optional<core::ErrorDTO> Read(std::span<const std::string> ids,
                                     std::span<ObjectState> states) override {
    std::unique_lock lock(mutex_);
    calls_.emplace_back(ids.begin(), ids.end());
    entered_ = true;
    changed_.notify_all();
    changed_.wait(lock, [this] { return !blocked_; });
    if (fail_) {
      auto error = core::MakeError("manager_command_unavailable");
      error.producer = "headless_api";
      return error;
    }
    for (std::size_t i = 0; i < ids.size(); ++i)
      states[i] = picked_.contains(ids[i]) || removed_.contains(ids[i]) ? ObjectState::kTaken
                                                                        : ObjectState::kInSet;
    return std::nullopt;
  }
  void Pick(const std::string &id) {
    const std::lock_guard lock(mutex_);
    picked_.insert(id);
  }
  void Remove(const std::string &id) {
    const std::lock_guard lock(mutex_);
    removed_.insert(id);
  }
  void Fail() {
    const std::lock_guard lock(mutex_);
    fail_ = true;
  }
  void Block() {
    const std::lock_guard lock(mutex_);
    blocked_ = true;
    entered_ = false;
  }
  bool WaitEntered() {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, 10s, [this] { return entered_; });
  }
  void Release() {
    {
      const std::lock_guard lock(mutex_);
      blocked_ = false;
    }
    changed_.notify_all();
  }
  std::vector<std::vector<std::string>> Calls() {
    const std::lock_guard lock(mutex_);
    return calls_;
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  std::vector<std::vector<std::string>> calls_;
  std::set<std::string> picked_;   // attached or placed: out of the set
  std::set<std::string> removed_;  // absent from the scene
  bool fail_{false};
  bool blocked_{false};
  bool entered_{false};
};

Configuration ThreeParts(const std::int64_t pose_time_ns = 0) {
  Configuration configuration;
  configuration.optical_frame = "camera_optical";
  configuration.model_id = "trocar";
  configuration.model_revision = "r1";
  configuration.class_names = {"short", "long"};
  for (std::uint32_t i = 0; i < 3U; ++i)
    configuration.bin_contents.push_back(
        {i % 2U, {{0.1 * i, 0.2, 0.3}, {0.0, 0.0, 0.0, 1.0}},
         0.875F - 0.125F * i, pose_time_ns});
  return configuration;
}

struct ActionAnswer final {
  rclcpp_action::ResultCode code{rclcpp_action::ResultCode::UNKNOWN};
  Action::Result result;
};

class PerceptionMockProviderAction : public ::testing::Test {
 protected:
  static void SetUpTestSuite() { rclcpp::init(0, nullptr); }
  static void TearDownTestSuite() { rclcpp::shutdown(); }

  /// Each entry's pose time (OD-468 (8)); 0 in the plain fixture.
  virtual std::int64_t PoseTimeNs() const { return 0; }
  /// Whether the cell TF has the camera (OD-471 M): the camera's optical
  /// frame 1 m above the cell origin, looking down (180° about x).
  virtual bool PublishCamera() const { return true; }
  virtual std::chrono::nanoseconds CameraWait() const { return 10s; }

  void SendCamera() {
    camera_frames_ = std::make_shared<tf2_ros::StaticTransformBroadcaster>(client_node_);
    geometry_msgs::msg::TransformStamped camera;
    camera.header.stamp = client_node_->now();
    camera.header.frame_id = "cell";
    camera.child_frame_id = "camera_optical";
    camera.transform.translation.z = 1.0;
    camera.transform.rotation.x = 1.0;
    camera.transform.rotation.w = 0.0;
    camera_frames_->sendTransform(camera);
  }

  void SetUp() override {
    auto reader = std::make_unique<FakeSceneReader>();
    reader_ = reader.get();
    provider_ = std::make_shared<MockProviderNode>(
        rclcpp::NodeOptions(), NodeSettings{"bin", "cell", ThreeParts(PoseTimeNs()), CameraWait()},
        std::move(reader));
    client_node_ = std::make_shared<rclcpp::Node>("perception_mock_test_client");
    client_ = rclcpp_action::create_client<Action>(client_node_, "estimate_instances");
    const auto latched = rclcpp::QoS(1).reliable().transient_local();
    enabled_ = client_node_->create_publisher<std_msgs::msg::Bool>("enabled", latched);
    status_ = client_node_->create_subscription<ProviderStatus>(
        "status", latched, [this](const ProviderStatus &message) {
          const std::lock_guard lock(mutex_);
          accepting_state_ = message.state == ProviderStatus::ACCEPTING;
          EXPECT_NE(message.state, ProviderStatus::CONFIGURATION_INVALID);
        });
    executor_.add_node(provider_);
    executor_.add_node(client_node_);
    if (PublishCamera()) SendCamera();
    spinner_ = std::thread([this] { executor_.spin(); });
    // cancel() before spin() has started is overwritten by spin().
    while (!executor_.is_spinning()) std::this_thread::yield();
    ASSERT_TRUE(client_->wait_for_action_server(10s));
  }

  void TearDown() override {
    if (reader_ != nullptr) reader_->Release();
    executor_.cancel();
    spinner_.join();
    executor_.remove_node(client_node_);
    executor_.remove_node(provider_);
    provider_.reset();
  }

  bool WaitAccepting(const bool expected) {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (std::chrono::steady_clock::now() < deadline) {
      {
        const std::lock_guard lock(mutex_);
        if (accepting_state_ == expected) return true;
      }
      std::this_thread::sleep_for(10ms);
    }
    return false;
  }

  void SetEnabled(const bool enabled) {
    std_msgs::msg::Bool message;
    message.data = enabled;
    enabled_->publish(message);
    ASSERT_TRUE(WaitAccepting(enabled));
  }

  static Action::Goal MakeGoal(const std::uint64_t observation) {
    Action::Goal goal;
    goal.request_id = "observe-" + std::to_string(observation);
    goal.attempt = 1U;
    goal.model_id = "trocar";
    goal.model_revision = "r1";
    goal.observation = observation;
    goal.max_instances = 8U;
    return goal;
  }

  ClientHandle::SharedPtr SendGoal(const Action::Goal &goal) {
    auto future = client_->async_send_goal(goal);
    EXPECT_EQ(future.wait_for(10s), std::future_status::ready);
    return future.get();
  }

  ActionAnswer ResultOf(const ClientHandle::SharedPtr &handle) {
    auto future = client_->async_get_result(handle);
    EXPECT_EQ(future.wait_for(10s), std::future_status::ready);
    const auto wrapped = future.get();
    return {wrapped.code, *wrapped.result};
  }

  ActionAnswer Observe(const Action::Goal &goal) {
    const auto handle = SendGoal(goal);
    EXPECT_NE(handle, nullptr);
    return handle ? ResultOf(handle) : ActionAnswer{};
  }

  FakeSceneReader *reader_{nullptr};
  std::shared_ptr<MockProviderNode> provider_;
  rclcpp::Node::SharedPtr client_node_;
  rclcpp_action::Client<Action>::SharedPtr client_;
  rclcpp::Publisher<std_msgs::msg::Bool>::SharedPtr enabled_;
  rclcpp::Subscription<ProviderStatus>::SharedPtr status_;
  rclcpp::executors::SingleThreadedExecutor executor_;
  std::thread spinner_;
  std::mutex mutex_;
  std::optional<bool> accepting_state_;
  std::shared_ptr<tf2_ros::StaticTransformBroadcaster> camera_frames_;
};

TEST_F(PerceptionMockProviderAction, RejectsGoalsUntilEnabledAndAfterDisable) {
  ASSERT_TRUE(WaitAccepting(false));  // prepared, not enabled (OD-466 (8))
  EXPECT_EQ(SendGoal(MakeGoal(1U)), nullptr);
  SetEnabled(true);
  EXPECT_EQ(Observe(MakeGoal(1U)).code, rclcpp_action::ResultCode::SUCCEEDED);
  SetEnabled(false);
  EXPECT_EQ(SendGoal(MakeGoal(2U)), nullptr);
}

// OD-471 M (C13): the answer is in the camera's optical frame, stamped with a
// capture time the host converts at; the camera looks down from 1 m, so a
// cell point (x, y, z) is (x, -y, 1 - z) there and the part's identity
// orientation is a half turn about x.
TEST_F(PerceptionMockProviderAction, AnswersTheBinInTheCamerasOpticalFrameWithClasses) {
  SetEnabled(true);
  const auto answer = Observe(MakeGoal(1U));
  ASSERT_EQ(answer.code, rclcpp_action::ResultCode::SUCCEEDED);
  const auto &result = answer.result;
  EXPECT_EQ(result.outcome, Action::Result::COMPLETE);
  EXPECT_EQ(result.request_id, "observe-1");
  EXPECT_EQ(result.capture.frame_id, "camera_optical");
  EXPECT_TRUE(result.capture.stamp.sec != 0 || result.capture.stamp.nanosec != 0U);
  EXPECT_EQ(result.detections_total, 3U);
  ASSERT_EQ(result.detections.size(), 3U);
  ASSERT_EQ(result.instances.size(), 3U);
  for (std::uint32_t row = 0; row < 3U; ++row) {
    EXPECT_EQ(result.detections[row].class_id, row % 2U);
    EXPECT_FLOAT_EQ(result.detections[row].detection_score, 0.875F - 0.125F * row);
    EXPECT_EQ(result.instances[row].index, row);
    EXPECT_EQ(result.instances[row].status, manyforge_perception_interfaces::msg::Instance::POSED);
    EXPECT_FLOAT_EQ(result.instances[row].score, result.detections[row].detection_score);
    EXPECT_EQ(result.instances[row].pose.header.frame_id, "camera_optical");
    EXPECT_DOUBLE_EQ(result.instances[row].pose.pose.position.x, 0.1 * row);
    EXPECT_NEAR(result.instances[row].pose.pose.position.y, -0.2, 1e-12);
    EXPECT_NEAR(result.instances[row].pose.pose.position.z, 0.7, 1e-12);
    EXPECT_NEAR(std::abs(result.instances[row].pose.pose.orientation.x), 1.0, 1e-12);
    EXPECT_NEAR(result.instances[row].pose.pose.orientation.w, 0.0, 1e-12);
  }
  EXPECT_TRUE(reader_->Calls().empty());  // no earlier observation to check
}

// Read from the feedback topic, not through the action client: a client drops
// feedback that arrives before the answer to its own goal request, and the mock
// captures as soon as it accepts.
TEST_F(PerceptionMockProviderAction, CaptureFeedbackNamesTheTerminalCapture) {
  struct Captures final {
    std::mutex mutex;
    std::condition_variable received;
    std::vector<Action::Feedback> rows;
    /// Under `mutex`.
    std::ptrdiff_t Of(const std::string &request_id) const {
      return std::count_if(rows.begin(), rows.end(), [&](const auto &feedback) {
        return feedback.request_id == request_id;
      });
    }
  };
  const auto captures = std::make_shared<Captures>();
  const auto feedback_topic = client_node_->create_subscription<Action::Impl::FeedbackMessage>(
      "estimate_instances/_action/feedback", rclcpp::QoS(10).reliable(),
      [captures](const Action::Impl::FeedbackMessage &message) {
        if (message.feedback.kind != Action::Feedback::KIND_CAPTURE) return;
        const std::lock_guard lock(captures->mutex);
        captures->rows.push_back(message.feedback);
        captures->received.notify_all();
      });
  SetEnabled(true);
  // Until the provider's publisher has this subscription: a probe's capture
  // arrives.
  auto probe = MakeGoal(1U);
  probe.request_id = "probe";
  probe.model_id = "probe";
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  for (bool connected = false; !connected;) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline);
    static_cast<void>(Observe(probe));
    std::unique_lock lock(captures->mutex);
    connected =
        captures->received.wait_for(lock, 100ms, [&] { return captures->Of("probe") > 0; });
  }

  auto goal = MakeGoal(1U);
  goal.request_id = "capture";  // the camera frame's probes are "observe-1"
  const auto answer = Observe(goal);
  ASSERT_EQ(answer.code, rclcpp_action::ResultCode::SUCCEEDED);
  // A later goal's capture closes the count: the topic keeps the order.
  auto last = probe;
  last.request_id = "last";
  static_cast<void>(Observe(last));
  std::unique_lock lock(captures->mutex);
  ASSERT_TRUE(
      captures->received.wait_for(lock, 10s, [&] { return captures->Of("last") > 0; }));
  ASSERT_EQ(captures->Of(goal.request_id), 1);
  const auto &rows = captures->rows;
  const auto feedback = *std::find_if(rows.begin(), rows.end(), [&](const auto &row) {
    return row.request_id == goal.request_id;
  });
  EXPECT_EQ(feedback.capture, answer.result.capture);
  EXPECT_EQ(feedback.capture_epoch, answer.result.capture_epoch);
  EXPECT_EQ(feedback.calibration_id, answer.result.calibration_id);
  EXPECT_EQ(feedback.provider_session, answer.result.provider_session);
  EXPECT_EQ(feedback.request_id, answer.result.request_id);
  EXPECT_EQ(feedback.attempt, answer.result.attempt);
}

TEST_F(PerceptionMockProviderAction, AnotherModelAbortsWithFailed) {
  SetEnabled(true);
  auto goal = MakeGoal(1U);
  goal.model_id = "other";
  const auto answer = Observe(goal);
  EXPECT_EQ(answer.code, rclcpp_action::ResultCode::ABORTED);
  EXPECT_EQ(answer.result.outcome, Action::Result::FAILED);
  EXPECT_EQ(answer.result.reason, Action::Result::REASON_MODEL_MISMATCH);
}

TEST_F(PerceptionMockProviderAction, TakesPartsOutOfTheSetAndRemovedOnes) {
  SetEnabled(true);
  ASSERT_EQ(Observe(MakeGoal(1U)).result.instances.size(), 3U);
  reader_->Pick("bin.part.1.1");    // attached: taken
  reader_->Remove("bin.part.1.2");  // removed from the scene: taken (OD-468 (3))
  const auto answer = Observe(MakeGoal(2U));
  ASSERT_EQ(answer.code, rclcpp_action::ResultCode::SUCCEEDED);
  const auto calls = reader_->Calls();
  ASSERT_EQ(calls.size(), 1U);
  EXPECT_EQ(calls[0],
            (std::vector<std::string>{"bin.part.1.0", "bin.part.1.1", "bin.part.1.2"}));
  ASSERT_EQ(answer.result.instances.size(), 1U);
  EXPECT_DOUBLE_EQ(answer.result.instances[0].pose.pose.position.x, 0.0);
}

// A fresh provider checks nothing for its first goal, whatever number it
// carries: objects it did not produce never count as taken (OD-468 (3)).
TEST_F(PerceptionMockProviderAction, AFreshStartIsAFullBin) {
  SetEnabled(true);
  reader_->Remove("bin.part.6.0");
  const auto answer = Observe(MakeGoal(7U));
  ASSERT_EQ(answer.code, rclcpp_action::ResultCode::SUCCEEDED);
  EXPECT_EQ(answer.result.instances.size(), 3U);
  EXPECT_TRUE(reader_->Calls().empty());
}

TEST_F(PerceptionMockProviderAction, ASceneReadFailureFailsTheJob) {
  SetEnabled(true);
  static_cast<void>(Observe(MakeGoal(1U)));
  reader_->Fail();
  const auto answer = Observe(MakeGoal(2U));
  EXPECT_EQ(answer.code, rclcpp_action::ResultCode::ABORTED);
  EXPECT_EQ(answer.result.outcome, Action::Result::FAILED);
  EXPECT_EQ(answer.result.reason, Action::Result::REASON_SCENE_READ_FAILED);
}

TEST_F(PerceptionMockProviderAction, MaxPosedReturnsTheRestUnposedAndComplete) {
  SetEnabled(true);
  auto goal = MakeGoal(1U);
  goal.max_posed = 1U;
  const auto answer = Observe(goal);
  ASSERT_EQ(answer.code, rclcpp_action::ResultCode::SUCCEEDED);
  EXPECT_EQ(answer.result.outcome, Action::Result::COMPLETE);
  ASSERT_EQ(answer.result.detections.size(), 3U);
  ASSERT_EQ(answer.result.instances.size(), 3U);
  EXPECT_EQ(answer.result.instances[0].status,
            manyforge_perception_interfaces::msg::Instance::POSED);
  for (std::size_t row = 1; row < 3U; ++row) {
    EXPECT_EQ(answer.result.instances[row].status,
              manyforge_perception_interfaces::msg::Instance::NOT_ATTEMPTED);
    EXPECT_EQ(answer.result.instances[row].reason, "max_posed");
    EXPECT_FLOAT_EQ(answer.result.detections[row].detection_score, 0.875F - 0.125F * row);
    EXPECT_FLOAT_EQ(answer.result.instances[row].score, 0.0F);
  }
}

TEST_F(PerceptionMockProviderAction, OneGoalAtATimeAndCancelEndsCancelled) {
  SetEnabled(true);
  static_cast<void>(Observe(MakeGoal(1U)));
  reader_->Block();
  const auto served = SendGoal(MakeGoal(2U));
  ASSERT_NE(served, nullptr);
  ASSERT_TRUE(reader_->WaitEntered());
  EXPECT_EQ(SendGoal(MakeGoal(3U)), nullptr);  // busy: rejected
  auto cancel = client_->async_cancel_goal(served);
  ASSERT_EQ(cancel.wait_for(10s), std::future_status::ready);
  reader_->Release();
  const auto answer = ResultOf(served);
  EXPECT_EQ(answer.code, rclcpp_action::ResultCode::CANCELED);
  EXPECT_EQ(answer.result.outcome, Action::Result::CANCELLED);
  EXPECT_EQ(Observe(MakeGoal(2U)).code, rclcpp_action::ResultCode::SUCCEEDED);  // free again
}

TEST_F(PerceptionMockProviderAction, AGoalSentOnThePreviousResultIsAccepted) {
  SetEnabled(true);
  // Each next goal leaves from the client's result callback, on the executor
  // thread, the moment the previous result arrives: the job slot must already
  // be free then (it is released before the terminal answer is sent).
  constexpr std::uint64_t kChain = 20U;
  std::mutex mutex;
  std::condition_variable done;
  std::uint64_t answered = 0U;
  std::uint64_t rejected = 0U;
  std::function<void(std::uint64_t)> send = [&](const std::uint64_t observation) {
    rclcpp_action::Client<Action>::SendGoalOptions options;
    options.goal_response_callback = [&](const ClientHandle::SharedPtr &handle) {
      if (handle) return;
      const std::lock_guard lock(mutex);
      ++rejected;
      done.notify_all();
    };
    options.result_callback = [&, observation](const ClientHandle::WrappedResult &result) {
      // Send first, count last: the test body leaves only after the count.
      if (observation < kChain) send(observation + 1U);
      const std::lock_guard lock(mutex);
      if (result.code == rclcpp_action::ResultCode::SUCCEEDED) ++answered;
      done.notify_all();
    };
    static_cast<void>(client_->async_send_goal(MakeGoal(observation), options));
  };
  send(1U);
  std::unique_lock lock(mutex);
  ASSERT_TRUE(done.wait_for(lock, 30s, [&] { return answered == kChain || rejected > 0U; }));
  EXPECT_EQ(rejected, 0U);
  EXPECT_EQ(answered, kChain);
}

// OD-468 (8): every entry takes 200 ms to pose.
class PerceptionMockProviderPoseTime : public PerceptionMockProviderAction {
 protected:
  std::int64_t PoseTimeNs() const override { return 200'000'000; }
};

TEST_F(PerceptionMockProviderPoseTime, PoseTimesDelayTheCompleteAnswer) {
  SetEnabled(true);
  const auto started = std::chrono::steady_clock::now();
  const auto answer = Observe(MakeGoal(1U));
  ASSERT_EQ(answer.code, rclcpp_action::ResultCode::SUCCEEDED);
  EXPECT_EQ(answer.result.outcome, Action::Result::COMPLETE);
  EXPECT_EQ(answer.result.timing.estimated, 3U);
  EXPECT_GE(std::chrono::steady_clock::now() - started, 600ms);
}

TEST_F(PerceptionMockProviderPoseTime, AWorkBudgetEndsTheJobPartial) {
  SetEnabled(true);
  auto goal = MakeGoal(1U);
  goal.work_budget.sec = 0;
  goal.work_budget.nanosec = 300'000'000U;  // the first pose ends at 200 ms
  const auto answer = Observe(goal);
  ASSERT_EQ(answer.code, rclcpp_action::ResultCode::SUCCEEDED);
  EXPECT_EQ(answer.result.outcome, Action::Result::PARTIAL);
  ASSERT_EQ(answer.result.instances.size(), 3U);
  EXPECT_EQ(answer.result.instances[0].status,
            manyforge_perception_interfaces::msg::Instance::POSED);
  for (std::size_t row = 1; row < 3U; ++row) {
    EXPECT_EQ(answer.result.instances[row].reason, "work_budget");
    EXPECT_FLOAT_EQ(answer.result.instances[row].score, 0.0F);
  }
}

TEST_F(PerceptionMockProviderPoseTime, ACancelEndsAPoseTimeAtOnce) {
  SetEnabled(true);
  const auto served = SendGoal(MakeGoal(1U));
  ASSERT_NE(served, nullptr);
  const auto started = std::chrono::steady_clock::now();
  auto cancel = client_->async_cancel_goal(served);
  ASSERT_EQ(cancel.wait_for(10s), std::future_status::ready);
  const auto answer = ResultOf(served);
  EXPECT_EQ(answer.code, rclcpp_action::ResultCode::CANCELED);
  EXPECT_EQ(answer.result.outcome, Action::Result::CANCELLED);
  EXPECT_LT(std::chrono::steady_clock::now() - started, 600ms);  // not the 3 x 200 ms
  EXPECT_EQ(Observe(MakeGoal(1U)).code, rclcpp_action::ResultCode::SUCCEEDED);  // free again
}

// OD-471 M: no `optical ← cell` in the TF (no camera frames published): the
// goal fails once its wait ends, before any scene read.
class PerceptionMockProviderNoCamera : public PerceptionMockProviderAction {
 protected:
  bool PublishCamera() const override { return false; }
  std::chrono::nanoseconds CameraWait() const override { return 200ms; }
};

TEST_F(PerceptionMockProviderNoCamera, AMissingCameraFrameFailsTheJob) {
  SetEnabled(true);
  const auto answer = Observe(MakeGoal(1U));
  EXPECT_EQ(answer.code, rclcpp_action::ResultCode::ABORTED);
  EXPECT_EQ(answer.result.outcome, Action::Result::FAILED);
  EXPECT_EQ(answer.result.reason, Action::Result::REASON_CAMERA_FRAME_UNAVAILABLE);
  EXPECT_TRUE(answer.result.instances.empty());
  EXPECT_TRUE(reader_->Calls().empty());
  // The slot is free again (not busy): the next goal is accepted.
  const auto next = SendGoal(MakeGoal(2U));
  ASSERT_NE(next, nullptr);
  EXPECT_EQ(ResultOf(next).result.reason, Action::Result::REASON_CAMERA_FRAME_UNAVAILABLE);
}

// A goal right after the start can come before the camera's transform: it
// waits for it and is served; a cancel ends that wait.
class PerceptionMockProviderLateCamera : public PerceptionMockProviderNoCamera {
 protected:
  std::chrono::nanoseconds CameraWait() const override { return 60s; }
};

TEST_F(PerceptionMockProviderLateCamera, AGoalWaitsForTheCamerasFirstTransform) {
  SetEnabled(true);
  const auto cancelled = SendGoal(MakeGoal(1U));
  ASSERT_NE(cancelled, nullptr);
  ASSERT_EQ(client_->async_cancel_goal(cancelled).wait_for(10s), std::future_status::ready);
  EXPECT_EQ(ResultOf(cancelled).code, rclcpp_action::ResultCode::CANCELED);

  const auto waiting = SendGoal(MakeGoal(1U));
  ASSERT_NE(waiting, nullptr);
  auto result = client_->async_get_result(waiting);
  EXPECT_EQ(result.wait_for(100ms), std::future_status::timeout);
  SendCamera();
  ASSERT_EQ(result.wait_for(10s), std::future_status::ready);
  const auto answer = result.get();
  EXPECT_EQ(answer.code, rclcpp_action::ResultCode::SUCCEEDED);
  EXPECT_EQ(answer.result->outcome, Action::Result::COMPLETE);
  EXPECT_EQ(answer.result->instances.size(), 3U);
}

// OD-477: a configuration that does not decode is reported on the status echo
// with its reason, also after an Enable; the process keeps running and offers
// no action (the host fails Enable `perception_configuration_invalid`).
TEST(PerceptionMockProviderConfigurationInvalid, ReportsTheReasonAndStaysUp) {
  rclcpp::init(0, nullptr);
  {
    const auto options = rclcpp::NodeOptions().parameter_overrides({
        rclcpp::Parameter("component_id", "bin"),
        rclcpp::Parameter("cell_frame_id", "cell"),
        rclcpp::Parameter("configuration_file", "/dev/null"),
    });
    auto provider = std::make_shared<MockProviderNode>(options);
    auto client_node = std::make_shared<rclcpp::Node>("perception_mock_invalid_client");
    const auto latched = rclcpp::QoS(1).reliable().transient_local();
    std::mutex mutex;
    std::vector<ProviderStatus> seen;
    auto status = client_node->create_subscription<ProviderStatus>(
        "status", latched, [&](const ProviderStatus &message) {
          const std::lock_guard lock(mutex);
          seen.push_back(message);
        });
    auto enabled = client_node->create_publisher<std_msgs::msg::Bool>("enabled", latched);
    auto client = rclcpp_action::create_client<Action>(client_node, "estimate_instances");
    rclcpp::executors::SingleThreadedExecutor executor;
    executor.add_node(provider);
    executor.add_node(client_node);
    std::thread spinner([&] { executor.spin(); });
    // cancel() before spin() has started is overwritten by spin().
    while (!executor.is_spinning()) std::this_thread::yield();
    const auto wait_seen = [&](const std::size_t count) {
      const auto deadline = std::chrono::steady_clock::now() + 10s;
      while (std::chrono::steady_clock::now() < deadline) {
        {
          const std::lock_guard lock(mutex);
          if (seen.size() >= count) return true;
        }
        std::this_thread::sleep_for(10ms);
      }
      return false;
    };
    EXPECT_TRUE(wait_seen(1U));
    std_msgs::msg::Bool on;
    on.data = true;
    enabled->publish(on);
    EXPECT_TRUE(wait_seen(2U));
    {
      const std::lock_guard lock(mutex);
      for (const auto &message : seen) {
        EXPECT_EQ(message.state, ProviderStatus::CONFIGURATION_INVALID);
        EXPECT_FALSE(message.reason.empty());
        EXPECT_EQ(message.reason, seen.front().reason);
      }
    }
    EXPECT_FALSE(client->action_server_is_ready());
    executor.cancel();
    spinner.join();
  }
  rclcpp::shutdown();
}

}  // namespace
}  // namespace manyforge::perception::mock
