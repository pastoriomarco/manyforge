// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
// The Mock perception provider process (spec 100 §6.8), started by the
// execution host's component process launcher at the component's Prepare.
#include <cstdio>
#include <exception>
#include <memory>

#include <rclcpp/rclcpp.hpp>

#include "mock_provider_node.hpp"

int main(int argc, char **argv) {
  rclcpp::init(argc, argv);
  int status = 0;
  try {
    rclcpp::spin(std::make_shared<manyforge::perception::mock::MockProviderNode>(
        rclcpp::NodeOptions()));
  } catch (const std::exception &error) {
    // A missing launch parameter ends the process (a configuration that does
    // not decode is reported on the status echo instead, OD-477); the host
    // reports the exit as
    // the component's fault with this line in its output tail.
    std::fprintf(stderr, "perception Mock provider: %s\n", error.what());
    status = 1;
  }
  rclcpp::shutdown();
  return status;
}
