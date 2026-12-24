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

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <unistd.h>

#include <rclcpp/rclcpp.hpp>
#include <xarm_msgs/msg/robot_msg.hpp>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/time/fake_clock.hpp>
#include <manyforge_core/time/manual_scheduler.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <yaml-cpp/yaml.h>

#include <manyforge_roboplan/component_adapter_registry.hpp>
#include <manyforge_roboplan/io_output_writer.hpp>
#include <manyforge_roboplan/retained_ros2_control_lane_config.hpp>
#include <manyforge_roboplan/retained_ros2_control_runtime_handle.hpp>
#include <manyforge_ros2_control_execution/ros2_transport_resources.hpp>

namespace manyforge::xarm_control {
namespace {

using roboplan_backend::ComponentAdapterContext;
using roboplan_backend::ComponentAdapterRegistry;

/// The robot controller's ros2_control lane: prepared, does nothing.
class StillLane final : public core::IComponentAdapter {
public:
  [[nodiscard]] core::ComponentState State(std::int64_t now_ns) const override {
    core::ComponentState made;
    made.lifecycle = core::ComponentLifecycle::kPrepared;
    made.observed_at_ns = now_ns;
    return made;
  }
  [[nodiscard]] core::ActionResult Run(core::ComponentAction action, std::stop_token) override {
    core::ActionResult made;
    made.action = action;
    made.outcome = core::ActionOutcome::kSucceeded;
    return made;
  }
  [[nodiscard]] std::vector<core::Capability> capabilities() const override { return {}; }
};

/// A test install prefix: the family under `xarm` and this package's share
/// folder with its vendor folder.
[[nodiscard]] core::Result<ComponentAdapterRegistry> load_family() {
  const std::filesystem::path library(MANYFORGE_XARM_ADAPTER_FAMILY_LIBRARY);
  const auto prefix = std::filesystem::temp_directory_path() /
                      ("manyforge_xarm_family_index_" + std::to_string(::getpid()));
  std::filesystem::remove_all(prefix);
  const auto index = prefix / "share" / "ament_index" / "resource_index";
  const auto adapters = index / std::string(roboplan_backend::kComponentAdapterResourceType);
  std::filesystem::create_directories(adapters);
  std::filesystem::create_directories(index / "packages");
  std::filesystem::create_directories(prefix / "lib");
  std::filesystem::create_directories(prefix / "share" / "manyforge_xarm_control");
  std::ofstream(adapters / "xarm") << library.filename().string() << '\n';
  std::ofstream(index / "packages" / "manyforge_xarm_control");
  std::filesystem::create_symlink(library, prefix / "lib" / library.filename());
  std::filesystem::create_directory_symlink(
      std::filesystem::path(MANYFORGE_XARM_CONTROL_SOURCE_DIR) / "vendor",
      prefix / "share" / "manyforge_xarm_control" / "vendor");
  ::setenv("AMENT_PREFIX_PATH", prefix.c_str(), 1);
  return ComponentAdapterRegistry::LoadInstalled();
}

struct Host final {
  Host() {
    if (!rclcpp::ok()) rclcpp::init(0, nullptr);
    node = std::make_shared<rclcpp::Node>("xarm_family_test");
  }
  /// Every test declares its Host after loading the family: ROS is shut
  /// down here, before the family's library is unloaded, never at exit.
  ~Host() { rclcpp::shutdown(); }
  /// A component's context on the real lane, with the robot controller's connection.
  [[nodiscard]] ComponentAdapterContext Context(const std::string &id, std::string role,
                                                const std::string &row) const {
    ComponentAdapterContext context{core::ControllableComponentId(id), {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, false, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}};
    context.lane = "real";
    context.row.adapter = "xarm";
    context.lane_row = content_identity::parse_canonical_json(row);
    context.role = std::move(role);
    context.ros_namespace = "/lite6";
    context.address = "192.0.2.1";
    context.node = node;
    context.clock = clock;
    context.scheduler = scheduler;
    context.lane_adapter = lane;
    context.ros2_control = handle;
    context.lifecycle_command_timeout = std::chrono::seconds(10);
    context.measured_joints = [] { return std::optional<std::vector<double>>(); };
    context.restart_driver = [](std::stop_token) { return core::Result<void>::Ok(); };
    return context;
  }

  rclcpp::Node::SharedPtr node;
  std::shared_ptr<core::FakeClock> clock = std::make_shared<core::FakeClock>();
  std::shared_ptr<core::ManualScheduler> scheduler = std::make_shared<core::ManualScheduler>();
  std::shared_ptr<StillLane> lane = std::make_shared<StillLane>();
  /// An unbound connection: the arm's hardware switch is refused typed.
  std::shared_ptr<roboplan_backend::RetainedRos2ControlRuntimeHandle> handle =
      roboplan_backend::RetainedRos2ControlRuntimeHandle::Create();
};

constexpr std::string_view kArmRow = R"({"adapter":"xarm","dof":6})";

// What a family exports: the library registered under `xarm`
// exports the family with its launch contribution and no lane hooks of its
// own (the generic Real configuration: the driver reports its own state); a
// context it can't use is refused as invalid adapter data.
TEST(XArmAdapterFamily, LoadsFromTheIndexAndRefusesWhatItCantUse) {
  auto loaded = load_family();
  ASSERT_TRUE(loaded.ok()) << loaded.error().code;
  const auto *family = loaded.value().Find("xarm");
  ASSERT_NE(family, nullptr);
  EXPECT_NE(family->launch_contribution, nullptr);
  EXPECT_EQ(family->lane, nullptr);

  Host host;
  auto no_lane = host.Context("lite6_robot", "arm", std::string(kArmRow));
  no_lane.lane_adapter = nullptr;
  auto no_connection = host.Context("lite6_robot", "arm", std::string(kArmRow));
  no_connection.ros2_control = nullptr;
  // A member without its owner's handle (an arm is always a robot controller's
  // member), and a role the robot controller hasn't.
  auto orphan = host.Context("lite6_robot", "arm", std::string(kArmRow));
  auto ownerless = host.Context("lite6_robot", "", std::string(kArmRow));
  auto stranger = host.Context("lite6_robot_camera", "camera", std::string(kArmRow));
  auto owner_context = host.Context("lite6", "", R"({"adapter":"xarm"})");
  owner_context.robot_controller_owner = true;
  const auto owner = loaded.value().Make(owner_context);
  ASSERT_TRUE(owner.ok()) << owner.error().code;
  stranger.owner = owner.value().owner_handle;
  no_lane.owner = owner.value().owner_handle;
  no_connection.owner = owner.value().owner_handle;
  for (const auto *context : {&no_lane, &no_connection, &orphan, &ownerless, &stranger}) {
    const auto made = loaded.value().Make(*context);
    ASSERT_FALSE(made.ok()) << context->component_id.value();
    EXPECT_EQ(made.error().code, "component_adapter_invalid");
  }
}

// The owner returns its handle; the arm and I/O members are
// made on it.
TEST(XArmAdapterFamily, MakesTheOwnerAndItsMembers) {
  auto loaded = load_family();
  ASSERT_TRUE(loaded.ok()) << loaded.error().code;
  Host host;
  auto owner_context = host.Context("lite6", "", R"({"adapter":"xarm"})");
  owner_context.robot_controller_owner = true;
  const auto owner = loaded.value().Make(owner_context);
  ASSERT_TRUE(owner.ok()) << owner.error().code;
  ASSERT_NE(owner.value().owner_handle, nullptr);
  EXPECT_FALSE(owner.value().tool_context.has_value());
  EXPECT_EQ(owner.value().component->capabilities(),
            (std::vector<core::Capability>{core::Capability::kPowerOff,
                                           core::Capability::kReboot}));

  auto arm_context = host.Context("lite6_robot", "arm", std::string(kArmRow));
  arm_context.owner = owner.value().owner_handle;
  const auto arm = loaded.value().Make(arm_context);
  ASSERT_TRUE(arm.ok()) << arm.error().code;
  EXPECT_TRUE(arm.value().tool_context.has_value());
  ASSERT_TRUE(arm.value().display_joints.has_value());
  EXPECT_EQ(arm.value().display_joints->topic, "/lite6/xarm/joint_states");
  EXPECT_TRUE(arm.value().component->capabilities().empty());

  auto io_context = host.Context(
      "lite6_robot_controller_io", "controller_io",
      R"({"adapter":"xarm","bank":"controller","inputs":["CI0"],"outputs":["CO0"]})");
  io_context.lane_adapter = nullptr;
  io_context.measured_joints = nullptr;
  io_context.restart_driver = nullptr;
  io_context.owner = owner.value().owner_handle;
  const auto io = loaded.value().Make(io_context);
  ASSERT_TRUE(io.ok()) << io.error().code;
  EXPECT_NE(dynamic_cast<roboplan_backend::IIoOutputWriter *>(io.value().component.get()),
            nullptr);
}

// OD-111, OD-499 (51) (g): a `robot_states` report's callback takes no lock;
// it only posts the arm's readiness wake, which the arm runs on the host
// scheduler's controller-command lane with the latest report.
TEST(XArmAdapterFamily, ARobotStatesReportReachesTheArmOnTheHostScheduler) {
  auto loaded = load_family();
  ASSERT_TRUE(loaded.ok()) << loaded.error().code;
  Host host;
  auto owner_context = host.Context("lite6", "", R"({"adapter":"xarm"})");
  owner_context.robot_controller_owner = true;
  const auto owner = loaded.value().Make(owner_context);
  ASSERT_TRUE(owner.ok()) << owner.error().code;
  auto arm_context = host.Context("lite6_robot", "arm", std::string(kArmRow));
  arm_context.owner = owner.value().owner_handle;
  const auto arm = loaded.value().Make(arm_context);
  ASSERT_TRUE(arm.ok()) << arm.error().code;
  const auto lane = core::SchedulerPriority::ControllerCommand;
  const auto before = host.scheduler->pending_count(lane);
  auto publisher = host.node->create_publisher<xarm_msgs::msg::RobotMsg>(
      "/lite6/xarm/robot_states", rclcpp::QoS(1));
  xarm_msgs::msg::RobotMsg report;
  report.err = 0;
  report.state = 4;  // not ready: the arm's rule runs (its hardware is off)
  report.mode = 1;
  rclcpp::executors::SingleThreadedExecutor executor;
  executor.add_node(host.node);
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (host.scheduler->pending_count(lane) == before &&
         std::chrono::steady_clock::now() < until) {
    publisher->publish(report);
    executor.spin_some(std::chrono::milliseconds(10));
  }
  // Posted, not run in the callback; further reports merge into it.
  ASSERT_EQ(host.scheduler->pending_count(lane), before + 1U);
  for (int nth = 0; nth < 3; ++nth) {
    publisher->publish(report);
    executor.spin_some(std::chrono::milliseconds(10));
  }
  EXPECT_EQ(host.scheduler->pending_count(lane), before + 1U);
  host.scheduler->advance_to(host.clock->now(), lane);
  EXPECT_LE(host.scheduler->pending_count(lane), before);
  executor.remove_node(host.node);
}

TEST(XArmAdapterFamily, OwnerBackedFamilyRetiresAfterForeignRelease) {
  auto loaded = load_family();
  ASSERT_TRUE(loaded.ok()) << loaded.error().code;
  Host host;
  auto transport = ros2_control_execution::Ros2TransportResources::create(
      "xarm_family_owner_test", "/manyforge", 1U);
  transport->start();
  auto context = host.Context("lite6", "", R"({"adapter":"xarm"})");
  context.robot_controller_owner = true;
  context.node = transport->node();
  context.ros_entity_owner = transport;
  auto made = loaded.value().Make(context);
  ASSERT_TRUE(made.ok()) << made.error().code;
  auto component = std::move(made.value().component);
  auto handle = std::move(made.value().owner_handle);
  std::thread foreign([component = std::move(component), handle = std::move(handle)]() mutable {
    component.reset();
    handle.reset();
  });
  foreign.join();
  // A synchronous owner task verifies that the owner remains responsive after
  // the foreign release; quiescence drains any pending nested retirements.
  bool ran = false;
  transport->invoke([&] { ran = true; });
  EXPECT_TRUE(ran);
  context.ros_entity_owner.reset();
  transport->quiesce();
}

TEST(XArmAdapterFamily, FaultedOwnerRefusesEntityCreation) {
  using namespace std::chrono_literals;
  auto loaded = load_family();
  ASSERT_TRUE(loaded.ok()) << loaded.error().code;
  Host host;
  std::promise<void> observed;
  auto reported = observed.get_future();
  auto transport = ros2_control_execution::Ros2TransportResources::create(
      "xarm_family_fault_test", "/manyforge", 1U);
  transport->set_owner_notification([] { throw std::runtime_error("test owner fault"); });
  transport->set_executor_fault_observer([&](std::string_view) { observed.set_value(); });
  transport->start();
  ASSERT_TRUE(transport->notify_owner());
  ASSERT_EQ(reported.wait_for(3s), std::future_status::ready);
  auto context = host.Context("lite6", "", R"({"adapter":"xarm"})");
  context.robot_controller_owner = true;
  context.node = transport->node();
  context.ros_entity_owner = transport;
  try {
    static_cast<void>(loaded.value().Make(context));
    FAIL() << "faulted owner accepted xArm entity creation";
  } catch (const core::TypedError &error) {
    EXPECT_EQ(error.code(), "ros_transport_executor_failed");
  }
  transport->quiesce();
}

TEST(XArmAdapterFamily, SharedRebindRetainsOwnerAndMemberAdapters) {
  auto loaded = load_family();
  ASSERT_TRUE(loaded.ok()) << loaded.error().code;
  Host host;
  auto old_owner = ros2_control_execution::Ros2TransportResources::create(
      "xarm_rebind_old", "/manyforge", 1U);
  auto new_owner = ros2_control_execution::Ros2TransportResources::create(
      "xarm_rebind_new", "/manyforge", 1U);
  old_owner->start();
  new_owner->start();
  auto owner_context = host.Context("lite6", "", R"({"adapter":"xarm"})");
  owner_context.robot_controller_owner = true;
  owner_context.node = old_owner->node();
  owner_context.ros_entity_owner = old_owner;
  auto made = loaded.value().Make(owner_context);
  ASSERT_TRUE(made.ok()) << made.error().code;
  auto member_context = host.Context(
      "lite6_robot_controller_io", "controller_io",
      R"({"adapter":"xarm","bank":"controller","inputs":["CI0"],"outputs":["CO0"]})");
  member_context.owner = made.value().owner_handle;
  member_context.node = old_owner->node();
  member_context.ros_entity_owner = old_owner;
  auto member = loaded.value().Make(member_context);
  ASSERT_TRUE(member.ok()) << member.error().code;
  auto consumer = made.value().ros_transport_consumer;
  ASSERT_TRUE(consumer);
  EXPECT_EQ(consumer, member.value().ros_transport_consumer);
  auto *const owner_adapter = made.value().component.get();
  auto *const member_adapter = member.value().component.get();
  old_owner->quiesce();
  auto gate = std::make_shared<std::atomic<bool>>(false);
  auto stage = consumer->Stage(old_owner, new_owner, gate);
  ASSERT_TRUE(consumer->Validate(stage));
  consumer->Commit(stage);
  EXPECT_FALSE(consumer->Validate(stage));
  EXPECT_EQ(owner_adapter, made.value().component.get());
  EXPECT_EQ(member_adapter, member.value().component.get());
  gate->store(true, std::memory_order_release);
  stage.reset();
  new_owner->quiesce();
}

// Each xArm model's `lanes.real` row carries everything the Real lane
// configuration requires (the measured-state gates), as the generator reads
// the row.
TEST(XArmAdapterFamily, EveryRealModelRowBuildsTheRealLaneGates) {
  const auto models = std::filesystem::path(MANYFORGE_XARM_CONTROL_SOURCE_DIR) / ".." /
                      "manyforge_example_models" / "models";
  for (const std::string model : {"lite6", "uf850"}) {
    const auto real = YAML::LoadFile((models / model / "component.yaml").string())["lanes"]["real"];
    roboplan_backend::ModelLaneRow row;
    row.adapter = real["adapter"].as<std::string>();
    row.controller = real["controller"].as<std::string>();
    row.arrival_tolerance_rad = real["arrival_tolerance_rad"].as<double>();
    for (const auto &entry : real)
      if (entry.second.IsScalar())
        row.adapter_keys.emplace(entry.first.as<std::string>(), entry.second.as<std::string>());
    const auto gates = roboplan_backend::real_lane_row_gates(row);
    EXPECT_DOUBLE_EQ(gates.joint_state_freshness_s, 0.25) << model;
    EXPECT_DOUBLE_EQ(gates.start_tolerance_rad, 0.02) << model;
    EXPECT_DOUBLE_EQ(gates.completion_state_timeout_s, 1.0) << model;
    EXPECT_DOUBLE_EQ(gates.hard_stop_completion_timeout_s, 1.5) << model;
    row.adapter_keys.erase("start_tolerance_rad");
    EXPECT_THROW(static_cast<void>(roboplan_backend::real_lane_row_gates(row)),
                 std::invalid_argument);
  }
}

// The arm's hardware switch goes to its ros2_control connection: on an
// unbound connection Disable fails typed after the controller switch.
TEST(XArmAdapterFamily, TheArmsHardwareSwitchUsesItsConnection) {
  auto loaded = load_family();
  ASSERT_TRUE(loaded.ok()) << loaded.error().code;
  Host host;
  auto owner_context = host.Context("lite6", "", R"({"adapter":"xarm"})");
  owner_context.robot_controller_owner = true;
  const auto owner = loaded.value().Make(owner_context);
  ASSERT_TRUE(owner.ok()) << owner.error().code;
  auto arm_context = host.Context("lite6_robot", "arm", std::string(kArmRow));
  arm_context.owner = owner.value().owner_handle;
  const auto arm = loaded.value().Make(arm_context);
  ASSERT_TRUE(arm.ok()) << arm.error().code;
  const auto disabled = arm.value().component->Run(core::ComponentAction::kDisable, {});
  EXPECT_EQ(disabled.outcome, core::ActionOutcome::kFailed);
  ASSERT_TRUE(disabled.error.has_value());
  // The connection's typed refusal (reason ros2_control_arm_unbound).
  EXPECT_EQ(disabled.error->code, "component_action_refused");
  EXPECT_EQ(disabled.error->reason, core::ErrorReason::ros2_control_arm_unbound);
}

}  // namespace
}  // namespace manyforge::xarm_control
