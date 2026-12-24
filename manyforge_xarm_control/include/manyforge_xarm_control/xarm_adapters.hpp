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

#include <chrono>
#include <functional>
#include <optional>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>

#include <rclcpp/node.hpp>

#include <manyforge_core/ports/icomponent_adapter_port.hpp>
#include <manyforge_core/time/iclock.hpp>
#include <manyforge_xarm_control/xarm_driver_services.hpp>
#include <manyforge_xarm_control/xarm_io_states_transport.hpp>
#include <manyforge_xarm_control/xarm_launch_contribution.hpp>
#include <manyforge_xarm_control/xarm_owner_adapter.hpp>
#include <manyforge_xarm_control/xarm_plugin_controllers.hpp>
#include <manyforge_xarm_control/xarm_robot_states_transport.hpp>

namespace manyforge::xarm_control {

/// The adapter family name in the `manyforge_component_adapters` resource
/// index and in `lanes.real.adapter`.
inline constexpr std::string_view kXArmAdapterFamily = "xarm";

/// One xArm robot controller's connection: the execution host's pieces its owner runs
/// on.
struct XArmRobotControllerInputs final {
  /// `<component namespace>/xarm`.
  std::string driver_namespace;
  /// The robot controller's address (site settings), probed during a reboot.
  std::string address;
  XArmVendorSettings settings;
  /// The ros2_control lane adapter of the robot controller's connection.
  std::shared_ptr<core::IComponentAdapter> lane;
  std::function<core::Result<void>(std::stop_token)> restart_driver;
  /// The robot controller's compiled lifecycle command time (its owner's `prepare`).
  std::chrono::nanoseconds lifecycle_command_timeout{};
  /// Whether the robot controller's launch is still starting (owner port of the same
  /// name).
  std::function<bool()> launch_settling;
  /// The host's load of that launch's controllers (owner port of the same name).
  std::function<std::optional<core::ActionResult>(core::ComponentAction, std::stop_token)>
      load_controllers;
  /// The `switch_controller` client of the robot controller's running
  /// controller manager (its ros2_control connection's).
  XArmPluginControllers::ControllerSwitchClient controller_switch;
  std::function<bool()> controller_load_ended{};
};

/// One robot controller: the owner adapter with the driver services
/// and the subscriptions it holds; its members register with `owner`.
struct XArmRobotController final {
  std::shared_ptr<XArmRobotStatesTransport> robot_states;
  std::shared_ptr<XArmDriverServices> driver;
  std::shared_ptr<XArmOwnerAdapter> owner;
  std::shared_ptr<XArmIoStatesTransport> io_states;
  /// The vendor plugin's controller calls, answered here, and the arm's
  /// deactivation on lost readiness.
  std::shared_ptr<XArmPluginControllers> plugin_controllers;
};

/// Creates the subscriptions, service clients and the plugin's stand-in
/// services on `node` (stamping receipt on `clock`); both outlive the
/// robot controller.
[[nodiscard]] XArmRobotController make_xarm_robot_controller(rclcpp::Node &node, core::IClock &clock,
                                            XArmRobotControllerInputs inputs,
                                            const XArmRosOwner *ros_owner = nullptr);

/// One probe of the controller's command port (TCP 502), bounded by
/// `timeout` (`reboot.probe_interval_ms`): whether it accepts a connection now.
[[nodiscard]] bool xarm_controller_reachable(const std::string &address,
                                             std::chrono::nanoseconds timeout);

} // namespace manyforge::xarm_control
