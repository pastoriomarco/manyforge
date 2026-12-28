// The perception action link's ROS half (OD-469 P2-1): the host's
// capture-time transforms on a real tf2 buffer and listener fed over `/tf`
// and `/tf_static` (static and moving transforms interpolated at the stamp,
// a transform arriving late, a frame that never comes, a stamp outside the
// 10 s cache, the same frame), and the provider's answer with its capture.

#include "ros_perception_action_link.hpp"

#include <gtest/gtest.h>
#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_ros2_control_execution/ros2_transport_resources.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <rclcpp/executors/single_threaded_executor.hpp>
#include <rclcpp/rclcpp.hpp>
#include <string>
#include <tf2_msgs/msg/tf_message.hpp>
#include <tf2_ros/qos.hpp>
#include <thread>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend {
namespace {

using namespace std::chrono_literals;
using TfMessage = tf2_msgs::msg::TFMessage;

constexpr std::int64_t kT0 = 1'000'000'000'000;  // 1,000 s
constexpr std::int64_t kSecond = 1'000'000'000;

geometry_msgs::msg::TransformStamped Stamped(const std::string &parent, const std::string &child,
                                             const std::int64_t stamp_ns, const double x) {
  geometry_msgs::msg::TransformStamped transform;
  transform.header.frame_id = parent;
  transform.child_frame_id = child;
  transform.header.stamp.sec = static_cast<std::int32_t>(stamp_ns / kSecond);
  transform.header.stamp.nanosec = static_cast<std::uint32_t>(stamp_ns % kSecond);
  transform.transform.translation.x = x;
  transform.transform.rotation.w = 1.0;
  return transform;
}

/// What one wait answered; `done` may be called at most once.
struct Awaited {
  std::mutex mutex;
  std::condition_variable changed;
  int calls{};
  std::optional<PerceptionTransform> transform;

  bool WaitFor(const std::chrono::milliseconds limit) {
    std::unique_lock lock(mutex);
    return changed.wait_for(lock, limit, [this] { return calls > 0; });
  }
  int Calls() {
    const std::lock_guard lock(mutex);
    return calls;
  }
};

class RosPerceptionTransformsTest : public ::testing::Test {
 protected:
  void SetUp() override {
    context = std::make_shared<rclcpp::Context>();
    context->init(0, nullptr);
    rclcpp::NodeOptions options;
    options.context(context);
    options.use_global_arguments(false);
    owner = ros2_control_execution::Ros2TransportResources::create(
        "manyforge_perception_link_test_host", "/", 1U, [this] { return context; });
    tf_node = std::make_shared<rclcpp::Node>("manyforge_perception_link_test_tf", options);
    link = std::make_unique<RosPerceptionActionLink>(owner->node(), "/cam", owner);
    dynamic = tf_node->create_publisher<TfMessage>("/tf", tf2_ros::DynamicBroadcasterQoS());
    statics = tf_node->create_publisher<TfMessage>("/tf_static", tf2_ros::StaticBroadcasterQoS());
    rclcpp::ExecutorOptions executor_options;
    executor_options.context = context;
    executor = std::make_unique<rclcpp::executors::SingleThreadedExecutor>(executor_options);
    executor->add_node(tf_node);
    owner->start();
    spinner = std::thread([this] { executor->spin(); });
    // cancel() before spin() has started is overwritten by spin().
    while (!executor->is_spinning()) std::this_thread::yield();
    // `/tf` is volatile: publish only once the link's listener is matched.
    const auto until = std::chrono::steady_clock::now() + 10s;
    while ((dynamic->get_subscription_count() == 0U || statics->get_subscription_count() == 0U) &&
           std::chrono::steady_clock::now() < until)
      std::this_thread::sleep_for(10ms);
    ASSERT_GT(dynamic->get_subscription_count(), 0U);
  }

  void TearDown() override {
    executor->cancel();
    if (spinner.joinable()) spinner.join();
    link.reset();
    owner->quiesce();
    context->shutdown("test done");
  }

  void PublishStatic(geometry_msgs::msg::TransformStamped transform) {
    TfMessage message;
    message.transforms.push_back(std::move(transform));
    statics->publish(message);
  }

  void Publish(std::vector<geometry_msgs::msg::TransformStamped> transforms) {
    TfMessage message;
    message.transforms = std::move(transforms);
    dynamic->publish(message);
  }

  std::pair<std::shared_ptr<Awaited>, std::unique_ptr<IPerceptionTransformWait>> Await(
      const std::string &target, const std::string &source, const std::int64_t stamp_ns) {
    auto awaited = std::make_shared<Awaited>();
    auto wait = link->AwaitTransform(target, source, stamp_ns,
                                     [awaited](std::optional<PerceptionTransform> transform) {
                                       {
                                         const std::lock_guard lock(awaited->mutex);
                                         ++awaited->calls;
                                         awaited->transform = transform;
                                       }
                                       awaited->changed.notify_all();
                                     });
    return {awaited, std::move(wait)};
  }

  std::shared_ptr<rclcpp::Context> context;
  std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner;
  rclcpp::Node::SharedPtr tf_node;
  std::unique_ptr<RosPerceptionActionLink> link;
  rclcpp::Publisher<TfMessage>::SharedPtr dynamic;
  rclcpp::Publisher<TfMessage>::SharedPtr statics;
  std::unique_ptr<rclcpp::executors::SingleThreadedExecutor> executor;
  std::thread spinner;
};

TEST_F(RosPerceptionTransformsTest, TransformCallbacksDoNotRunOnTheAdapterExecutor) {
  auto entered = std::make_shared<std::promise<bool>>();
  auto separate = entered->get_future();
  std::promise<void> release;
  auto wait = link->AwaitTransform("world", "isolated_camera", kT0,
      [transport = owner.get(), entered, resume = release.get_future().share()](auto transform) {
        entered->set_value(transform.has_value() && !transport->on_owner_thread() &&
                           !transport->on_time_critical_thread());
        resume.wait();
      });
  ASSERT_NE(wait, nullptr);
  Publish({Stamped("world", "isolated_camera", kT0, 0.25)});
  ASSERT_EQ(separate.wait_for(5s), std::future_status::ready);
  if (separate.get()) {
    bool dispatched = false;
    owner->invoke([&] { dispatched = owner->on_owner_thread(); });
    EXPECT_TRUE(dispatched);
    EXPECT_FALSE(owner->quiesce_until(std::chrono::steady_clock::now() + 100ms));
    EXPECT_TRUE(owner->cached_context_valid());
  } else {
    ADD_FAILURE() << "The TF callback ran on an adapter executor";
  }
  release.set_value();
  EXPECT_TRUE(owner->quiesce_until(std::chrono::steady_clock::now() + 5s));
}

TEST_F(RosPerceptionTransformsTest, LinksOnTheSameTransportShareTheFrameCache) {
  const auto buffer = owner->transform_buffer();
  RosPerceptionActionLink second(owner->node(), "/second_camera", owner);
  EXPECT_EQ(owner->transform_buffer(), buffer);
  const auto subscribers = owner->node()->get_subscriptions_info_by_topic("/tf");
  EXPECT_EQ(std::count_if(subscribers.begin(), subscribers.end(), [&](const auto &info) {
              return info.node_name() == owner->node()->get_name();
            }),
            1);
}

TEST_F(RosPerceptionTransformsTest, StaticAndMovingTransformsAreInterpolatedAtTheStamp) {
  // Asked before the moving samples exist: answered once they bracket the
  // stamp (cell ← base static, base ← camera moving from x 0 to x 1 in 1 s).
  auto [awaited, wait] = Await("world", "camera_color_optical_frame", kT0 + kSecond / 2);
  PublishStatic(Stamped("world", "link_base", 0, 1.0));
  Publish({Stamped("link_base", "camera_color_optical_frame", kT0, 0.0)});
  Publish({Stamped("link_base", "camera_color_optical_frame", kT0 + kSecond, 1.0)});
  ASSERT_TRUE(awaited->WaitFor(5000ms));
  ASSERT_TRUE(awaited->transform.has_value());
  EXPECT_NEAR(awaited->transform->translation_m[0], 1.5, 1e-9);
  EXPECT_NEAR(awaited->transform->rotation_xyzw[3], 1.0, 1e-12);
  EXPECT_EQ(awaited->Calls(), 1);
  // Already in the buffer: answered at once, on this thread.
  auto [now, none] = Await("world", "camera_color_optical_frame", kT0 + kSecond / 4);
  EXPECT_EQ(now->Calls(), 1);
  EXPECT_EQ(none, nullptr);
  ASSERT_TRUE(now->transform.has_value());
  EXPECT_NEAR(now->transform->translation_m[0], 1.25, 1e-9);
}

TEST_F(RosPerceptionTransformsTest, ALateTransformIsDeliveredWhenItArrives) {
  auto [awaited, wait] = Await("world", "late_camera", kT0);
  ASSERT_NE(wait, nullptr);
  EXPECT_FALSE(awaited->WaitFor(100ms));
  PublishStatic(Stamped("world", "late_camera", 0, 0.25));
  ASSERT_TRUE(awaited->WaitFor(5000ms));
  ASSERT_TRUE(awaited->transform.has_value());
  EXPECT_NEAR(awaited->transform->translation_m[0], 0.25, 1e-12);
}

TEST_F(RosPerceptionTransformsTest, AMissingFrameNeverAnswersAndACancelEndsTheWait) {
  auto [awaited, wait] = Await("world", "nowhere", kT0);
  ASSERT_NE(wait, nullptr);
  EXPECT_FALSE(awaited->WaitFor(300ms));  // no latest-transform fallback
  wait->Cancel();
  PublishStatic(Stamped("world", "nowhere", 0, 0.0));
  std::this_thread::sleep_for(300ms);
  EXPECT_EQ(awaited->Calls(), 0);
}

TEST_F(RosPerceptionTransformsTest, AStampOutsideTheCacheIsNeverTransformable) {
  PublishStatic(Stamped("world", "link_base", 0, 1.0));
  Publish({Stamped("link_base", "camera", kT0, 0.0)});
  auto [capture, capture_wait] = Await("world", "camera", kT0);
  ASSERT_TRUE(capture->WaitFor(5000ms));
  ASSERT_TRUE(capture->transform.has_value());
  Publish({Stamped("link_base", "camera", kT0 + 20 * kSecond, 1.0)});
  // The newest sample is in, 20 s after the first. A stamp before every
  // sample and more than the 10 s cache before the newest can never be had
  // (whether or not tf2 pruned the first sample yet).
  auto [newest, newest_wait] = Await("world", "camera", kT0 + 20 * kSecond);
  ASSERT_TRUE(newest->WaitFor(5000ms));
  ASSERT_TRUE(newest->transform.has_value());
  EXPECT_DOUBLE_EQ(capture->transform->translation_m[0], 1.0);
  EXPECT_DOUBLE_EQ(newest->transform->translation_m[0], 2.0);
  auto [old, old_wait] = Await("world", "camera", kT0 - kSecond);
  EXPECT_EQ(old_wait, nullptr);
  EXPECT_EQ(old->Calls(), 1);  // at once
  EXPECT_FALSE(old->transform.has_value());
}

TEST_F(RosPerceptionTransformsTest, TheSameFrameIsTheIdentity) {
  auto [awaited, wait] = Await("world", "world", kT0);
  EXPECT_EQ(wait, nullptr);
  ASSERT_EQ(awaited->Calls(), 1);
  ASSERT_TRUE(awaited->transform.has_value());
  EXPECT_EQ(awaited->transform->translation_m[0], 0.0);
  EXPECT_EQ(awaited->transform->rotation_xyzw[3], 1.0);
}

TEST_F(RosPerceptionTransformsTest, ZeroCaptureStampDoesNotUseLatestTransform) {
  Publish({Stamped("world", "camera", kT0, 0.25)});
  auto [known, known_wait] = Await("world", "camera", kT0);
  ASSERT_TRUE(known->WaitFor(5000ms));
  ASSERT_TRUE(known->transform.has_value());

  auto [missing_stamp, wait] = Await("world", "camera", 0);
  EXPECT_EQ(wait, nullptr);
  EXPECT_EQ(missing_stamp->Calls(), 1);
  EXPECT_FALSE(missing_stamp->transform.has_value());
}

// OD-477: the provider's latched status echo: accepting, or its configuration
// invalid with the reason; ForgetReport retires the publisher's report.
TEST_F(RosPerceptionTransformsTest, TheStatusEchoCarriesAnInvalidConfigurationAndIsRetired) {
  using ProviderStatus = manyforge_perception_interfaces::msg::ProviderStatus;
  const auto latched = rclcpp::QoS(1).reliable().transient_local();
  auto status = tf_node->create_publisher<ProviderStatus>("/cam/status", latched);
  const auto until = [](const auto &done) {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!done() && std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(10ms);
    return done();
  };
  ProviderStatus waiting;
  waiting.state = ProviderStatus::AWAITING_CAMERA;
  auto bootstrap = tf_node->create_publisher<ProviderStatus>("/cam/status", latched);
  bootstrap->publish(waiting);
  ASSERT_TRUE(until([this] { return link->AwaitingCamera(); }));
  EXPECT_FALSE(link->Reported());
  // Early Enable must reach the sequencer when it subscribes later.
  link->SetEnabled(true);
  auto enabled = std::make_shared<std::atomic<bool>>(false);
  auto subscriber = tf_node->create_subscription<std_msgs::msg::Bool>(
      "/cam/enabled", latched, [enabled](const std_msgs::msg::Bool &flag) {
        enabled->store(flag.data);
      });
  ASSERT_TRUE(until([&] { return enabled->load(); }));
  ProviderStatus accepting;
  accepting.state = ProviderStatus::ACCEPTING;
  status->publish(accepting);
  ASSERT_TRUE(until([this] { return link->Accepting(); }));
  EXPECT_FALSE(link->AwaitingCamera());
  EXPECT_TRUE(link->Reported());
  EXPECT_FALSE(link->ConfigurationInvalid().has_value());
  ProviderStatus invalid;
  invalid.state = ProviderStatus::CONFIGURATION_INVALID;
  invalid.reason = "the perception graph differs from the expected nodes";
  status->publish(invalid);
  ASSERT_TRUE(until([this] { return link->ConfigurationInvalid().has_value(); }));
  EXPECT_EQ(*link->ConfigurationInvalid(), "the perception graph differs from the expected nodes");
  EXPECT_FALSE(link->Accepting());
  // Retired (Prepare, Recover): the same publisher's later echoes never count.
  link->ForgetReport();
  EXPECT_FALSE(link->ConfigurationInvalid().has_value());
  status->publish(accepting);
  std::this_thread::sleep_for(200ms);
  EXPECT_FALSE(link->Accepting());
}

// E6: the report watch is woken by the provider's status echo and by the
// graph change that makes its server discovered (ServerReady); at each wake
// the new state is already readable. No periodic read anywhere.
TEST_F(RosPerceptionTransformsTest, TheEchoAndTheServersDiscoveryWakeTheReportWatch) {
  using ProviderStatus = manyforge_perception_interfaces::msg::ProviderStatus;
  struct Reports {
    std::atomic<bool> reported_at_wake{};
    std::atomic<bool> ready_at_wake{};
  };
  const auto reports = std::make_shared<Reports>();
  auto watch = std::make_shared<const std::function<void()>>([this, reports] {
    if (link->Reported()) reports->reported_at_wake = true;
    if (link->ServerReady()) reports->ready_at_wake = true;
  });
  link->WatchReport(watch);
  const auto until = [](const auto &done) {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!done() && std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(10ms);
    return done();
  };
  const auto latched = rclcpp::QoS(1).reliable().transient_local();
  auto status = tf_node->create_publisher<ProviderStatus>("/cam/status", latched);
  ProviderStatus accepting;
  accepting.state = ProviderStatus::ACCEPTING;
  status->publish(accepting);
  ASSERT_TRUE(until([&] { return reports->reported_at_wake.load(); }));
  EXPECT_FALSE(reports->ready_at_wake.load());
  // The provider's server appears: its discovery (a graph change) wakes the
  // watch with ServerReady true.
  const auto before_match = core::reconcile_wake().Generation();
  using Action = RosPerceptionActionLink::Action;
  auto server = rclcpp_action::create_server<Action>(
      tf_node, "/cam/estimate_instances",
      [](const rclcpp_action::GoalUUID &, std::shared_ptr<const Action::Goal>) {
        return rclcpp_action::GoalResponse::REJECT;
      },
      [](std::shared_ptr<rclcpp_action::ServerGoalHandle<Action>>) {
        return rclcpp_action::CancelResponse::REJECT;
      },
      [](std::shared_ptr<rclcpp_action::ServerGoalHandle<Action>>) {});
  ASSERT_TRUE(until([&] { return reports->ready_at_wake.load(); }));
  EXPECT_TRUE(until([&] { return core::reconcile_wake().Generation() != before_match; }));
}

// ---------------------------------------------------------------------------

using Action = RosPerceptionActionLink::Action;
using Instance = manyforge_perception_interfaces::msg::Instance;

Action::Result PosedResult() {
  Action::Result result;
  result.outcome = Action::Result::COMPLETE;
  result.detections_total = 1U;
  result.request_id = "42";
  result.attempt = 1U;
  result.provider_session = "provider";
  result.capture_epoch = 9U;
  result.calibration_id = "calibration";
  result.capture.frame_id = "camera_color_optical_frame";
  result.capture.stamp.sec = 1'700'000'000;
  result.capture.stamp.nanosec = 250'000'000U;
  auto &detection = result.detections.emplace_back();
  detection.index = 0U;
  detection.class_id = 1U;
  detection.detection_score = 0.75F;
  auto &instance = result.instances.emplace_back();
  instance.index = 0U;
  instance.status = Instance::POSED;
  instance.score = 0.375F;
  instance.pose.header = result.capture;
  instance.pose.pose.position.z = 0.4;
  instance.pose.pose.orientation.w = 1.0;
  return result;
}

TEST(RosPerceptionAnswer, TheAnswerCarriesTheCaptureAndItsPosesInTheCaptureFrame) {
  const auto answer = RosPerceptionActionLink::AnswerOf(PosedResult());
  EXPECT_EQ(answer.outcome, PerceptionOutcome::kComplete);
  EXPECT_EQ(answer.capture.request_id, "42");
  EXPECT_EQ(answer.capture.attempt, 1U);
  EXPECT_EQ(answer.capture.provider_session, "provider");
  EXPECT_EQ(answer.capture.epoch, 9U);
  EXPECT_EQ(answer.capture.calibration_id, "calibration");
  EXPECT_EQ(answer.capture.frame_id, "camera_color_optical_frame");
  EXPECT_EQ(answer.capture.stamp_ns, 1'700'000'000'250'000'000);
  ASSERT_EQ(answer.posed.size(), 1U);
  EXPECT_EQ(answer.posed[0].class_id, 1U);
  EXPECT_DOUBLE_EQ(answer.posed[0].score, 0.375);
  EXPECT_EQ(answer.posed[0].position_m[2], 0.4);
}

TEST(RosPerceptionAnswer, MockMissingCameraTransformMatchesRealConversionFailure) {
  Action::Result result;
  result.outcome = Action::Result::FAILED;
  result.reason = Action::Result::REASON_CAMERA_FRAME_UNAVAILABLE;
  const auto answer = RosPerceptionActionLink::AnswerOf(result);
  EXPECT_EQ(answer.outcome, PerceptionOutcome::kPoseNotInCellFrame);
  EXPECT_EQ(answer.reason, 0U);
  EXPECT_TRUE(answer.posed.empty());
  result.reason = Action::Result::REASON_NO_FRESH_CAPTURE;
  const auto stale = RosPerceptionActionLink::AnswerOf(result);
  EXPECT_EQ(stale.outcome, PerceptionOutcome::kFailed);
  EXPECT_EQ(stale.reason, Action::Result::REASON_NO_FRESH_CAPTURE);
}

// OD-472 X1: the component's reuse policy reaches the provider in every goal
// (none by default), next to the goal's bounds.
TEST(RosPerceptionGoal, TheGoalCarriesTheBoundsAndTheReusePolicy) {
  using Goal = RosPerceptionActionLink::Action::Goal;
  PerceptionGoal goal;
  goal.observation = 12U;
  goal.model_id = "markers";
  goal.max_instances = 8U;
  goal.max_posed = 3U;
  auto message = RosPerceptionActionLink::GoalOf(goal);
  EXPECT_EQ(message.request_id, "12");
  EXPECT_EQ(message.observation, 12U);
  EXPECT_EQ(message.max_instances, 8U);
  EXPECT_EQ(message.max_posed, 3U);
  EXPECT_EQ(message.capture_mode, Goal::CAPTURE_NEXT);
  EXPECT_EQ(message.reuse_policy, Goal::REUSE_NONE);
  EXPECT_EQ(message.work_budget.sec, 0);
  goal.reuse_policy = PerceptionReusePolicy::kRefine;
  EXPECT_EQ(RosPerceptionActionLink::GoalOf(goal).reuse_policy, Goal::REUSE_REFINE);
  goal.reuse_policy = PerceptionReusePolicy::kReuseAndRefine;
  EXPECT_EQ(RosPerceptionActionLink::GoalOf(goal).reuse_policy, Goal::REUSE_AND_REFINE);
}

TEST(RosPerceptionAnswer, AnInstanceOutsideTheCaptureFrameIsPoseNotInCellFrame) {
  auto result = PosedResult();
  result.instances[0].pose.header.frame_id = "world";
  const auto answer = RosPerceptionActionLink::AnswerOf(result);
  EXPECT_EQ(answer.outcome, PerceptionOutcome::kPoseNotInCellFrame);
  EXPECT_TRUE(answer.posed.empty());
}

}  // namespace
}  // namespace manyforge::roboplan_backend
