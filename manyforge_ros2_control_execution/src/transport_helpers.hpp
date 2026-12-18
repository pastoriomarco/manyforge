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

#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <manyforge_ros2_control_execution/graph_event_observer.hpp>
#include <rclcpp_action/rclcpp_action.hpp>

namespace manyforge::ros2_control_execution::detail {
inline double clamp_progress(double progress) {
  return std::max(0.0, std::min(1.0, progress));
}

/// Wait on the calling thread until the action server is ready or the timeout
/// passes. Woken by the context's GraphWatcher: rclcpp_action's
/// wait_for_action_server would start rclcpp's GraphListener, which on a
/// shared context hears only the first watching node. OD-644: re-checks every
/// 100 ms only while the server is listed but not yet matched.
template <typename ActionT>
bool wait_for_action_server_until(
    const std::shared_ptr<rclcpp_action::Client<ActionT>> &client,
    const rclcpp::Node::SharedPtr &node, const std::string &action_name,
    double timeout_s) {
  if (!client || !node) {
    return false;
  }
  const auto budget =
      std::chrono::duration_cast<std::chrono::steady_clock::duration>(
          std::chrono::duration<double>(std::max(0.0, timeout_s)));
  const auto goal_service = ActionGoalServiceName(action_name);
  return GraphWatcher::for_context(node->get_node_base_interface()->get_context())
      ->wait_until([&] { return client->action_server_is_ready(); },
                   [&] { return ListedButUnready(*node, false, goal_service); },
                   std::chrono::steady_clock::now() + budget);
}

} // namespace manyforge::ros2_control_execution::detail
