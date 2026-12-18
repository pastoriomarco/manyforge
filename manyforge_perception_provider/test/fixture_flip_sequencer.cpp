// SPDX-License-Identifier: Apache-2.0
#include <chrono>
#include <condition_variable>
#include <mutex>

#include <rclcpp_components/register_node_macro.hpp>
#include <std_msgs/msg/bool.hpp>
#include <std_msgs/msg/u_int32.hpp>

#include "sequencer_flip_operations.hpp"

namespace manyforge::perception::test
{
namespace
{
using namespace std::chrono_literals;

struct Gate
{
  std::mutex mutex;
  std::condition_variable changed;
  bool held{};
  rclcpp::Publisher<std_msgs::msg::UInt32>::SharedPtr started;
  rclcpp::Publisher<std_msgs::msg::Bool>::SharedPtr acknowledged;
  rclcpp::Subscription<std_msgs::msg::Bool>::SharedPtr command;
};

detail::FlipOperations CreateFixtureFlip(
  rclcpp::Node & node, const verification::FlipCheckConfig &,
  const std::vector<verification::MeshSpec> &)
{
  auto gate = std::make_shared<Gate>();
  gate->started = node.create_publisher<std_msgs::msg::UInt32>("fixture/check_started", 10);
  gate->acknowledged = node.create_publisher<std_msgs::msg::Bool>("fixture/check_held", 10);
  gate->command = node.create_subscription<std_msgs::msg::Bool>(
    "fixture/hold_check", 10, [weak = std::weak_ptr<Gate>(gate)](const std_msgs::msg::Bool & command) {
      if (auto state = weak.lock()) {
        {
          const std::lock_guard lock(state->mutex);
          state->held = command.data;
        }
        state->changed.notify_one();
        state->acknowledged->publish(command);
      }
    });
  return {
    [](const verification::DepthView &) {return verification::CheckStatus::Checked;},
    [gate](std::uint32_t mesh, const verification::Intrinsics &, const verification::Rigid & pose,
      const verification::MaskView &) {
      std::unique_lock lock(gate->mutex);
      const auto was_held = gate->held;
      lock.unlock();
      std_msgs::msg::UInt32 started;
      started.data = mesh;
      gate->started->publish(started);
      verification::CheckResult answer;
      lock.lock();
      const auto released = gate->changed.wait_for(lock, 10s, [&gate] {return !gate->held;});
      if (was_held || !released) {
        answer.status = verification::CheckStatus::GpuFailure;
        return answer;
      }
      answer.verdict = verification::Verdict::Kept;
      answer.pose = pose;
      answer.score = 0.625;
      return answer;
    }};
}

}  // namespace

class FixtureFlipSequencer
{
public:
  explicit FixtureFlipSequencer(const rclcpp::NodeOptions & options)
  : node_(detail::MakeInstancePoseSequencer(options, CreateFixtureFlip)) {}

  rclcpp::node_interfaces::NodeBaseInterface::SharedPtr get_node_base_interface()
  {
    return node_->get_node_base_interface();
  }

private:
  std::shared_ptr<rclcpp::Node> node_;
};

}  // namespace manyforge::perception::test

RCLCPP_COMPONENTS_REGISTER_NODE(manyforge::perception::test::FixtureFlipSequencer)
