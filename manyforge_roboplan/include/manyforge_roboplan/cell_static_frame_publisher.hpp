// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <memory>
#include <vector>

#include <manyforge_deployment/cell_static_frames.hpp>
#include <rclcpp/context.hpp>
#include <rclcpp/node.hpp>
#include <rclcpp/publisher.hpp>
#include <tf2_msgs/msg/tf_message.hpp>

namespace manyforge::roboplan_backend {

/// The execution host's one publisher of the cell's static transforms on
/// `/tf_static` (OD-471 F1, `deployment::cell_static_frames`): the cell frame
/// → every root component's root, and a process-less root's fixed links.
///
/// Its node has no callbacks, so it joins no executor: it is created and
/// destroyed by the host's start thread (entity lifetime only), and the
/// Apply thread publishes on it. The QoS is tf2's static one (reliable,
/// transient local, depth 1): the last published set is the one a late
/// subscriber receives, so each publication carries the whole set.
class CellStaticFramePublisher final {
 public:
  explicit CellStaticFramePublisher(const std::shared_ptr<rclcpp::Context> &context);
  CellStaticFramePublisher(const CellStaticFramePublisher &) = delete;
  CellStaticFramePublisher &operator=(const CellStaticFramePublisher &) = delete;

  /// Publishes `frames` as the cell's whole static set, replacing the
  /// previous one. Called once per installed Apply (activation included),
  /// with no lock held; never on a timer.
  void Publish(const std::vector<deployment::CellStaticFrame> &frames);

  /// The message `Publish` sends for `frames` stamped `stamp`.
  [[nodiscard]] static tf2_msgs::msg::TFMessage
  Message(const std::vector<deployment::CellStaticFrame> &frames,
          const builtin_interfaces::msg::Time &stamp);

 private:
  rclcpp::Node::SharedPtr node_;
  rclcpp::Publisher<tf2_msgs::msg::TFMessage>::SharedPtr publisher_;
};

} // namespace manyforge::roboplan_backend
