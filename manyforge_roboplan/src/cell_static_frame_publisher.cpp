// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#include <manyforge_roboplan/cell_static_frame_publisher.hpp>

#include <utility>

namespace manyforge::roboplan_backend {

CellStaticFramePublisher::CellStaticFramePublisher(
    const std::shared_ptr<rclcpp::Context> &context) {
  rclcpp::NodeOptions options;
  options.context(context).use_clock_thread(false).start_parameter_services(false)
      .start_parameter_event_publisher(false);
  node_ = std::make_shared<rclcpp::Node>("manyforge_cell_frames", "/manyforge", options);
  // tf2_ros::StaticBroadcasterQoS.
  publisher_ = node_->create_publisher<tf2_msgs::msg::TFMessage>(
      "/tf_static", rclcpp::QoS(1).reliable().transient_local());
}

tf2_msgs::msg::TFMessage
CellStaticFramePublisher::Message(const std::vector<deployment::CellStaticFrame> &frames,
                                  const builtin_interfaces::msg::Time &stamp) {
  tf2_msgs::msg::TFMessage message;
  message.transforms.reserve(frames.size());
  for (const auto &frame : frames) {
    auto &transform = message.transforms.emplace_back();
    transform.header.stamp = stamp;
    transform.header.frame_id = frame.parent_frame;
    transform.child_frame_id = frame.child_frame;
    const auto &pose = frame.pose_in_parent;
    transform.transform.translation.x = pose.position_m[0];
    transform.transform.translation.y = pose.position_m[1];
    transform.transform.translation.z = pose.position_m[2];
    transform.transform.rotation.x = pose.orientation_xyzw[0];
    transform.transform.rotation.y = pose.orientation_xyzw[1];
    transform.transform.rotation.z = pose.orientation_xyzw[2];
    transform.transform.rotation.w = pose.orientation_xyzw[3];
  }
  return message;
}

void CellStaticFramePublisher::Publish(const std::vector<deployment::CellStaticFrame> &frames) {
  publisher_->publish(Message(frames, node_->get_clock()->now()));
}

} // namespace manyforge::roboplan_backend
