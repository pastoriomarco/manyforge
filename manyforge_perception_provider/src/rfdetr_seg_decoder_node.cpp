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
//
// The RF-DETR-Seg decoder component (BIN_PICKING_PHASE2_PLAN §4.3), after the
// TensorRT node(s) in the perception container: one `tensor_<t>` input per
// placement (one network run each: one for stretch / center_crop, one per tile),
// gathered by their header stamp (the sequencer's processing stamp), decoded
// (rfdetr_seg_decoder.hpp) and published once on `instances` as
// manyforge_perception_interfaces/InstanceMasks (source pixels, descending
// score). Request-driven: it runs only when the sequencer published a frame.
//
// Threading: one mutually exclusive callback group (the node default); the
// callbacks hold no lock; the only wait is the synchronous device-to-host
// copy of the frame's outputs (host_bytes.hpp). A frame whose outputs do not decode
// (a configuration defect: wrong engine or classes) is dropped and the reason
// is published once on the latched `configuration_invalid` (OD-477): the
// sequencer fails the request and reports the configuration invalid; the
// process keeps running.
//
// The TensorRT outputs arrive in device memory (CUDA rosidl::Buffer, passed
// as is inside the container): the decoder reads them with one explicit
// device-to-host copy per tensor (host_bytes.hpp). A copy that fails (a CUDA
// error) fails that frame only: its stamped result carries no instances and
// failure_reason REASON_GPU_FAILURE, and the sequencer fails the matching
// request with gpu_failure (OD-471 C1). Nothing is latched.
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <isaac_ros_tensor_msgs/msg/tensor_list.hpp>
#include <manyforge_perception_interfaces/action/estimate_instances.hpp>
#include <manyforge_perception_interfaces/msg/instance_masks.hpp>
#include <manyforge_perception_interfaces/msg/provider_status.hpp>
#include <rclcpp/rclcpp.hpp>
#include <rclcpp_components/register_node_macro.hpp>

#include "manyforge_perception_provider/host_bytes.hpp"
#include "manyforge_perception_provider/native_translation.hpp"
#include "manyforge_perception_provider/rfdetr_seg_decoder.hpp"

namespace manyforge::perception
{
namespace
{

using TensorList = isaac_ros_tensor_msgs::msg::TensorList;
// The element type of `tensors` (tensor_msgs/ExperimentalTensor since Isaac
// ROS 5.0, which has no isaac_ros_tensor_msgs/Tensor).
using Tensor = TensorList::_tensors_type::value_type;
using InstanceMasks = manyforge_perception_interfaces::msg::InstanceMasks;
using ProviderStatus = manyforge_perception_interfaces::msg::ProviderStatus;

rfdetr::Fit ParseFit(const std::string & value)
{
  if (value == "stretch") {return rfdetr::Fit::Stretch;}
  if (value == "center_crop") {return rfdetr::Fit::CenterCrop;}
  if (value == "tiles") {return rfdetr::Fit::Tiles;}
  throw std::invalid_argument("fit must be stretch, center_crop or tiles");
}

std::uint32_t Positive(rclcpp::Node & node, const char * name)
{
  node.declare_parameter(name, rclcpp::ParameterType::PARAMETER_INTEGER);
  const auto value = node.get_parameter(name).as_int();
  if (value <= 0 || value > 1'000'000) {
    throw std::invalid_argument(std::string(name) + " must be a positive integer");
  }
  return static_cast<std::uint32_t>(value);
}

// One named float32 tensor of `rank` dimensions, contiguous, batch 1.
const Tensor * Find(
  const TensorList & list, const char * name, std::size_t rank)
{
  for (std::size_t i = 0; i < list.names.size() && i < list.tensors.size(); ++i) {
    if (list.names[i] != name) {continue;}
    const auto & tensor = list.tensors[i];
    if (tensor.dtype_code != 2 || tensor.dtype_bits != 32 || tensor.dtype_lanes != 1 ||
      tensor.byte_offset != 0 || !tensor.strides.empty() || tensor.shape.size() != rank ||
      tensor.shape.front() != 1)
    {
      return nullptr;
    }
    return &tensor;
  }
  return nullptr;
}

// Every backend is read (host_bytes.hpp); between processes the RMW then
// keeps a CUDA payload on the GPU up to this node, as for Isaac ROS decoders.
rclcpp::SubscriptionOptions AnyBackend()
{
  rclcpp::SubscriptionOptions options;
  options.acceptable_buffer_backends = "any";
  return options;
}

}  // namespace

class RfDetrSegDecoderNode : public rclcpp::Node
{
public:
  explicit RfDetrSegDecoderNode(const rclcpp::NodeOptions & options)
  : Node("rfdetr_seg_decoder", options), decoder_(ReadConfig())
  {
    const auto count = decoder_.placements().size();
    runs_.resize(count);
    inputs_.resize(count);
    for (std::size_t t = 0; t < count; ++t) {
      inputs_[t] = create_subscription<TensorList>(
        "tensor_" + std::to_string(t), rclcpp::QoS(1).reliable(),
        [this, t](TensorList::ConstSharedPtr message) {OnTensors(t, std::move(message));},
        AnyBackend());
    }
    instances_ = create_publisher<InstanceMasks>("instances", rclcpp::QoS(1).reliable());
    configuration_invalid_ = create_publisher<ProviderStatus>("configuration_invalid",
        rclcpp::QoS(1).reliable().transient_local());
  }

private:
  rfdetr::DecoderConfig ReadConfig()
  {
    rfdetr::DecoderConfig config;
    config.image_width = Positive(*this, "image_width");
    config.image_height = Positive(*this, "image_height");
    config.input_width = Positive(*this, "input_width");
    config.input_height = Positive(*this, "input_height");
    config.num_classes = Positive(*this, "num_classes");
    config.max_queries = static_cast<std::uint32_t>(declare_parameter<std::int64_t>(
        "max_queries", 300));
    declare_parameter("fit", rclcpp::ParameterType::PARAMETER_STRING);
    config.fit = ParseFit(get_parameter("fit").as_string());
    declare_parameter("score_threshold", rclcpp::ParameterType::PARAMETER_DOUBLE);
    config.score_threshold = static_cast<float>(get_parameter("score_threshold").as_double());
    config.duplicate_iou = declare_parameter<double>("duplicate_iou", 0.5);
    return config;
  }

  void OnTensors(std::size_t tile, TensorList::ConstSharedPtr message)
  {
    // The sequencer's processing stamp, validated as every native output's.
    Nanoseconds stamp;
    try {
      stamp = SourceTime(message->header.stamp);
    } catch (const std::invalid_argument & error) {
      RCLCPP_ERROR(get_logger(), "Discarding tensors with a malformed header: %s", error.what());
      return;
    }
    if (!gathering_ || *gathering_ != stamp) {
      // A newer frame: the parts of an older one that never completed are dropped.
      for (auto & run : runs_) {run.reset();}
      gathering_ = stamp;
    }
    runs_[tile] = std::move(message);
    for (const auto & run : runs_) {
      if (!run) {return;}
    }
    Publish();
    for (auto & run : runs_) {run.reset();}
    gathering_.reset();
  }

  // The engine's outputs do not fit the configured model (wrong engine,
  // classes or input size): a configuration defect, not a frame's (OD-477).
  // The frame is dropped; the reason is reported once (latched) to the
  // sequencer, which fails the request and reports the configuration invalid.
  // Later frames are dropped too (the sequencer sends none once it reported).
  void ReportMisconfigured(const std::string & what)
  {
    if (misconfigured_) {return;}
    misconfigured_ = true;
    RCLCPP_ERROR(get_logger(), "Perception provider misconfigured: %s", what.c_str());
    ProviderStatus report;
    report.state = ProviderStatus::CONFIGURATION_INVALID;
    report.reason = what;
    try {
      configuration_invalid_->publish(report);
    } catch (const std::exception & error) {
      RCLCPP_ERROR(get_logger(), "Configuration report not published: %s", error.what());
    }
  }

  // The frame's result: instances, or none with a failure reason.
  void Send(std::unique_ptr<InstanceMasks> message)
  {
    try {
      instances_->publish(std::move(message));
    } catch (const std::exception & error) {
      RCLCPP_ERROR(get_logger(), "Instances not published: %s", error.what());
    }
  }

  void Publish()
  {
    if (misconfigured_) {return;}
    std::vector<rfdetr::RawOutputs> raw(runs_.size());
    // Host bytes of every output, alive until the frame is decoded.
    std::vector<std::shared_ptr<const std::vector<std::uint8_t>>> host;
    host.reserve(3 * runs_.size());
    const auto bytes = [&](std::size_t t, const Tensor & tensor) {
        host.push_back(HostBytes(runs_[t], tensor.data));
        return std::span<const std::uint8_t>(*host.back());
      };
    for (std::size_t t = 0; t < runs_.size(); ++t) {
      const auto * dets = Find(*runs_[t], "dets", 3);
      const auto * labels = Find(*runs_[t], "labels", 3);
      const auto * masks = Find(*runs_[t], "masks", 4);
      if (!dets || !labels || !masks) {
        ReportMisconfigured("an RF-DETR-Seg output lacks float32 dets/labels/masks");
        return;
      }
      auto & run = raw[t];
      run.queries = static_cast<std::uint32_t>(dets->shape[1]);
      run.label_slots = static_cast<std::uint32_t>(labels->shape[2]);
      run.mask_height = static_cast<std::uint32_t>(masks->shape[2]);
      run.mask_width = static_cast<std::uint32_t>(masks->shape[3]);
      if (dets->shape[2] != 4 || labels->shape[1] != dets->shape[1] ||
        masks->shape[1] != dets->shape[1])
      {
        ReportMisconfigured("the RF-DETR-Seg outputs have inconsistent shapes");
        return;
      }
      try {
        run.dets = bytes(t, *dets);
        run.labels = bytes(t, *labels);
        run.masks = bytes(t, *masks);
      } catch (const DeviceCopyFailed & error) {
        // This frame only: the matching request fails gpu_failure.
        RCLCPP_ERROR(get_logger(), "RF-DETR-Seg outputs unreadable: %s", error.what());
        auto failed = std::make_unique<InstanceMasks>();
        failed->header = runs_.front()->header;
        failed->width = decoder_.config().image_width;
        failed->height = decoder_.config().image_height;
        failed->failure_reason =
          manyforge_perception_interfaces::action::EstimateInstances::Result::REASON_GPU_FAILURE;
        Send(std::move(failed));
        return;
      }
    }
    switch (decoder_.Decode(raw, decoded_)) {
      case rfdetr::DecodeError::None:
        break;
      case rfdetr::DecodeError::RunCount:
        ReportMisconfigured("RF-DETR-Seg run count differs from the number of image placements");
        return;
      case rfdetr::DecodeError::Shape:
        ReportMisconfigured("RF-DETR-Seg tensor dimensions or byte counts do not match the model");
        return;
      case rfdetr::DecodeError::TooManyQueries:
        ReportMisconfigured("RF-DETR-Seg output exceeds the configured maximum query count");
        return;
    }
    auto message = std::make_unique<InstanceMasks>();
    message->header = runs_.front()->header;
    message->width = decoder_.config().image_width;
    message->height = decoder_.config().image_height;
    message->instances.resize(decoded_.size());
    for (std::size_t i = 0; i < decoded_.size(); ++i) {
      auto & instance = decoded_[i];
      auto & out = message->instances[i];
      out.class_id = instance.class_id;
      out.score = instance.score;
      const auto & box = instance.box_xyxy;
      out.bbox = {box[0], box[1], static_cast<double>(box[2]) - box[0],
        static_cast<double>(box[3]) - box[1]};
      out.mask_roi = {instance.roi.x, instance.roi.y, instance.roi.width, instance.roi.height};
      out.mask = std::move(instance.mask);
    }
    Send(std::move(message));
  }

  rfdetr::Decoder decoder_;
  std::vector<rclcpp::Subscription<TensorList>::SharedPtr> inputs_;
  rclcpp::Publisher<InstanceMasks>::SharedPtr instances_;
  rclcpp::Publisher<ProviderStatus>::SharedPtr configuration_invalid_;
  bool misconfigured_{};
  // The frame being gathered: one output per placement, same stamp.
  std::optional<Nanoseconds> gathering_;
  std::vector<TensorList::ConstSharedPtr> runs_;
  std::vector<rfdetr::Instance> decoded_;
};

}  // namespace manyforge::perception

RCLCPP_COMPONENTS_REGISTER_NODE(manyforge::perception::RfDetrSegDecoderNode)
