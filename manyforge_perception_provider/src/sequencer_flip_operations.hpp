#pragma once

#include <functional>
#include <memory>
#include <vector>

#include <rclcpp/node.hpp>

#include "manyforge_perception_provider/verification/flip_check.hpp"

namespace manyforge::perception::detail
{

// The worker owns these operations. The action and executor do not depend on
// how the depth upload or render-and-compare score is computed.
struct FlipOperations
{
  std::function<verification::CheckStatus(const verification::DepthView &)> load_depth;
  std::function<verification::CheckResult(
      std::uint32_t, const verification::Intrinsics &, const verification::Rigid &,
      const verification::MaskView &)> check;
};

using FlipFactory = FlipOperations (*)(
    rclcpp::Node &, const verification::FlipCheckConfig &,
    const std::vector<verification::MeshSpec> &);

std::shared_ptr<rclcpp::Node> MakeInstancePoseSequencer(
  const rclcpp::NodeOptions & options, FlipFactory make_flip);

}  // namespace manyforge::perception::detail
