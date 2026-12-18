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

#include <stdexcept>
#include <string>
#include <vector>
#include "manyforge_perception_provider/provider_model.hpp"
#include <builtin_interfaces/msg/time.hpp>
#include <isaac_ros_tensor_msgs/msg/tensor_list.hpp>
#include <manyforge_perception_interfaces/action/estimate_instances.hpp>
#include <manyforge_perception_interfaces/msg/instance_masks.hpp>
#include <sensor_msgs/msg/camera_info.hpp>
#include <sensor_msgs/msg/image.hpp>
#include <vision_msgs/msg/detection2_d_array.hpp>
#include <vision_msgs/msg/detection3_d_array.hpp>

namespace manyforge::perception
{

using EstimateInstances = manyforge_perception_interfaces::action::EstimateInstances;

Nanoseconds SourceTime(const builtin_interfaces::msg::Time & stamp);
builtin_interfaces::msg::Time RosTime(Nanoseconds stamp);
Request FromGoal(const EstimateInstances::Goal & goal);
EstimateInstances::Result ToResult(const Result & result);
EstimateInstances::Feedback ToFeedback(const Feedback & feedback);

struct CaptureSize
{
  std::uint32_t width, height;
};

/// The frame is coherent but disagrees with the configured graph.
class CaptureConfigurationMismatch final : public std::invalid_argument
{
public:
  using std::invalid_argument::invalid_argument;
};

// A CPU image is aliased (the capture keeps its message); an image in device
// memory is copied to the host once, explicitly (host_bytes.hpp); a failed
// copy throws DeviceCopyFailed. Depth is kept as published (32FC1 metres or
// 16UC1 millimetres); the model converts it once per admitted request.
Capture FromCapture(
  sensor_msgs::msg::Image::ConstSharedPtr rgb,
  sensor_msgs::msg::Image::ConstSharedPtr depth,
  sensor_msgs::msg::CameraInfo::ConstSharedPtr camera,
  std::optional<CaptureSize> expected_size = std::nullopt);
// The RF-DETR-Seg decoder's instances (source pixels, descending score) as
// detections: index = position in the message, class, score, box and mask.
// An instance with an empty box or mask is skipped (it cannot be posed).
// Throws DeviceCopyFailed for a result whose failure_reason is
// REASON_GPU_FAILURE, std::invalid_argument for another failure_reason or a
// message that does not fit the capture.
std::vector<Detection> FromInstanceMasks(
  const manyforge_perception_interfaces::msg::InstanceMasks & instances, const Capture & capture);
// A box detector's output (OD-472 X2: YOLOv8, boxes in its square `side` x
// `side` letterboxed input) as detections: index = position in the message,
// the best hypothesis' class (`class_id` the class index as text) and score,
// the box in source pixels (SourceBox) and a rectangle instance mask.
// A box that is empty in the image is skipped. Throws std::invalid_argument
// for a malformed detection.
std::vector<Detection> FromDetections(
  const vision_msgs::msg::Detection2DArray & detections, const Capture & capture,
  std::uint32_t side = 640);

struct NativeInputs
{
  sensor_msgs::msg::Image rgb;
  sensor_msgs::msg::CameraInfo camera;
  std::optional<sensor_msgs::msg::Image> depth, mask;
  std::optional<isaac_ros_tensor_msgs::msg::TensorList> seed;
};

// Payload preparation precedes the model's final publication admission check.
// `full_mask`: the estimate's full-image mono8 instance mask (PaintMask); absent,
// the detection's box (plus margin) is the mask.
NativeInputs MakeNativeInputs(
  const Admission & admission, std::uint32_t mask_margin_px,
  const std::vector<std::uint8_t> * full_mask = nullptr);
// The matrix tensor may be in device memory (FoundationPose allocates it
// there): it is read with one explicit copy. Throws std::invalid_argument for
// a pair that is not the current admission's, DeviceCopyFailed for a failed copy.
Pose FromNativePose(
  const vision_msgs::msg::Detection3DArray & pose,
  const isaac_ros_tensor_msgs::msg::TensorList & matrix,
  Nanoseconds expected_processing_stamp, const std::string & optical_frame);

}  // namespace manyforge::perception
