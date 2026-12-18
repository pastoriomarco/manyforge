// The execution host's publisher of the cell's static transforms (OD-471
// F1): one latched /tf_static message with the whole set; a republication
// (an Apply that moved a root component) replaces it, so a subscriber that
// joins later receives the new set only.

#include <manyforge_roboplan/cell_static_frame_publisher.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <optional>
#include <rclcpp/executors/single_threaded_executor.hpp>
#include <rclcpp/rclcpp.hpp>
#include <string>
#include <tf2_msgs/msg/tf_message.hpp>
#include <tf2_ros/qos.hpp>
#include <vector>

namespace manyforge::roboplan_backend {
namespace {

using namespace std::chrono_literals;
using TfMessage = tf2_msgs::msg::TFMessage;

const deployment::CellStaticFrame kArm{
    "mf1_cell_x", "world", {{0.4, -0.25, 0.1}, {0.0, 0.0, 0.38268343236508984, 0.9238795325112867}}};
const deployment::CellStaticFrame kPrefixedArm{
    "mf1_cell_x", "left/world", {{0.0, 0.5, 0.0}, {0.0, 0.0, 0.0, 1.0}}};
const deployment::CellStaticFrame kCameraLink{
    "cam/camera_link", "cam/camera_color_optical_frame", {{0.01, 0.0, 0.0}, {-0.5, 0.5, -0.5, 0.5}}};

TEST(CellStaticFramePublisher, MessageCarriesEveryFrameWithItsPose) {
  builtin_interfaces::msg::Time stamp;
  stamp.sec = 12;
  stamp.nanosec = 34;
  const auto message = CellStaticFramePublisher::Message({kArm, kCameraLink}, stamp);
  ASSERT_EQ(message.transforms.size(), 2U);
  const auto &arm = message.transforms[0];
  EXPECT_EQ(arm.header.frame_id, "mf1_cell_x");
  EXPECT_EQ(arm.child_frame_id, "world");
  EXPECT_EQ(arm.header.stamp, stamp);
  EXPECT_DOUBLE_EQ(arm.transform.translation.x, 0.4);
  EXPECT_DOUBLE_EQ(arm.transform.translation.y, -0.25);
  EXPECT_DOUBLE_EQ(arm.transform.translation.z, 0.1);
  EXPECT_DOUBLE_EQ(arm.transform.rotation.z, 0.38268343236508984);
  EXPECT_DOUBLE_EQ(arm.transform.rotation.w, 0.9238795325112867);
  const auto &camera = message.transforms[1];
  EXPECT_EQ(camera.header.frame_id, "cam/camera_link");
  EXPECT_EQ(camera.child_frame_id, "cam/camera_color_optical_frame");
  EXPECT_DOUBLE_EQ(camera.transform.rotation.x, -0.5);
  EXPECT_DOUBLE_EQ(camera.transform.rotation.w, 0.5);
  EXPECT_TRUE(CellStaticFramePublisher::Message({}, stamp).transforms.empty());
}

class CellStaticFramePublisherRos : public ::testing::Test {
 protected:
  void SetUp() override {
    context = std::make_shared<rclcpp::Context>();
    context->init(0, nullptr);
  }
  void TearDown() override { context->shutdown("test done"); }

  /// The message a subscriber joining now receives on /tf_static (the
  /// latched one), within `limit`.
  std::optional<TfMessage> LateJoinerReceives(const std::chrono::milliseconds limit) {
    rclcpp::NodeOptions options;
    options.context(context).use_global_arguments(false);
    auto node = std::make_shared<rclcpp::Node>("cell_frames_test_listener", options);
    std::optional<TfMessage> received;
    auto subscription = node->create_subscription<TfMessage>(
        "/tf_static", tf2_ros::StaticListenerQoS(),
        [&received](const TfMessage &message) { received = message; });
    rclcpp::ExecutorOptions executor_options;
    executor_options.context = context;
    rclcpp::executors::SingleThreadedExecutor executor(executor_options);
    executor.add_node(node);
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!received && std::chrono::steady_clock::now() < deadline) executor.spin_some(20ms);
    return received;
  }

  std::shared_ptr<rclcpp::Context> context;
};

TEST_F(CellStaticFramePublisherRos, ALateSubscriberReceivesTheLatestSetOnly) {
  CellStaticFramePublisher publisher(context);
  publisher.Publish({kArm, kCameraLink});
  // A root pose change: the whole set again with the moved root.
  auto moved = kArm;
  moved.pose_in_parent.position_m = {0.3, -0.2, 0.05};
  publisher.Publish({moved, kPrefixedArm, kCameraLink});
  const auto received = LateJoinerReceives(5s);
  ASSERT_TRUE(received.has_value());
  ASSERT_EQ(received->transforms.size(), 3U);
  EXPECT_EQ(received->transforms[0].child_frame_id, "world");
  EXPECT_DOUBLE_EQ(received->transforms[0].transform.translation.x, 0.3);
  EXPECT_EQ(received->transforms[1].child_frame_id, "left/world");
  EXPECT_EQ(received->transforms[2].child_frame_id, "cam/camera_color_optical_frame");
}

} // namespace
} // namespace manyforge::roboplan_backend
