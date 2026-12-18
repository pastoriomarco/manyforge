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
// The installed RF-DETR-Seg decoder component, loaded as the container loads
// it, fed one TensorList intra-process (as TensorRT feeds it in the
// perception container) and observed on `instances` and
// `configuration_invalid`. `MakeBuffer` places each tensor's bytes in the
// backend under test (CUDA on a GPU, a fixture backend elsewhere).
#pragma once

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <class_loader/class_loader.hpp>
#include <isaac_ros_tensor_msgs/msg/tensor_list.hpp>
#include <manyforge_perception_interfaces/msg/instance_masks.hpp>
#include <manyforge_perception_interfaces/msg/provider_status.hpp>
#include <rclcpp/rclcpp.hpp>
#include <rclcpp_components/node_factory.hpp>

#include "manyforge_perception_provider/host_bytes.hpp"

namespace decoder_harness
{

struct ExpectedInstance
{
  unsigned class_id;
  float score;
  unsigned query;
  float box[4];
  std::uint8_t mask[40 * 24];  // full frame, row-major
};

#include "rfdetr_seg_fixtures.inc"

using TensorList = isaac_ros_tensor_msgs::msg::TensorList;
using InstanceMasks = manyforge_perception_interfaces::msg::InstanceMasks;
using ProviderStatus = manyforge_perception_interfaces::msg::ProviderStatus;
using ByteBuffer = manyforge::perception::ByteBuffer;
using MakeBuffer = std::function<ByteBuffer(const void * bytes, std::size_t size)>;

struct Frame
{
  MakeBuffer make;
  bool malformed_stamp{};  // nanosec out of range: the decoder must drop it
};

struct Observed
{
  std::vector<std::string> tensor_backends;  // as a default (CPU-only) subscriber got them
  std::vector<InstanceMasks> results;  // one per answered frame, in order
  std::optional<ProviderStatus> report;
};

class DecoderNodeHarness : public ::testing::Test
{
protected:
  static void SetUpTestSuite() {rclcpp::init(0, nullptr);}
  static void TearDownTestSuite() {rclcpp::shutdown();}

  // One decoder component; per frame one stretch frame of the NumPy reference
  // fixture (run 0), every tensor made by the frame's `make`, published
  // intra-process (stamp 7 + its index). A well-formed frame is awaited until
  // answered before the next is sent; a malformed one is given time and must
  // stay unanswered.
  Observed RunFrames(const std::vector<Frame> & frames)
  {
    const auto intra = rclcpp::NodeOptions().use_intra_process_comms(true);
    auto decoder_options = intra;
    decoder_options.parameter_overrides({
        rclcpp::Parameter("image_width", static_cast<std::int64_t>(kImageWidth)),
        rclcpp::Parameter("image_height", static_cast<std::int64_t>(kImageHeight)),
        rclcpp::Parameter("input_width", static_cast<std::int64_t>(kNet)),
        rclcpp::Parameter("input_height", static_cast<std::int64_t>(kNet)),
        rclcpp::Parameter("num_classes", static_cast<std::int64_t>(kClasses)),
        rclcpp::Parameter("max_queries", static_cast<std::int64_t>(kQueries)),
        rclcpp::Parameter("fit", std::string("stretch")),
        rclcpp::Parameter("score_threshold", static_cast<double>(kThreshold))});
    class_loader::ClassLoader loader(RFDETR_SEG_DECODER_NODE_LIBRARY);
    auto factory = loader.createInstance<rclcpp_components::NodeFactory>(
      "rclcpp_components::NodeFactoryTemplate<manyforge::perception::RfDetrSegDecoderNode>");
    auto decoder = factory->create_node_instance(decoder_options);

    Observed observed;
    auto probe = std::make_shared<rclcpp::Node>("decoder_harness", intra);
    const auto reliable = rclcpp::QoS(1).reliable();
    auto publisher = probe->create_publisher<TensorList>("tensor_0", reliable);
    // Default options (acceptable_buffer_backends "cpu"): intra-process still
    // hands it the publisher's own buffers.
    auto tensors = probe->create_subscription<TensorList>("tensor_0", reliable,
        [&observed](TensorList::ConstSharedPtr message) {
          observed.tensor_backends.push_back(message->tensors.front().data.get_backend_type());
        });
    auto instances = probe->create_subscription<InstanceMasks>("instances",
        rclcpp::QoS(10).reliable(),
        [&observed](const InstanceMasks & message) {observed.results.push_back(message);});
    auto reports = probe->create_subscription<ProviderStatus>("configuration_invalid",
        rclcpp::QoS(1).reliable().transient_local(),
        [&observed](const ProviderStatus & message) {observed.report = message;});

    rclcpp::executors::SingleThreadedExecutor executor;
    executor.add_node(decoder.get_node_base_interface());
    executor.add_node(probe);
    EXPECT_EQ(publisher->get_intra_process_subscription_count(), 2u);

    for (std::size_t f = 0; f < frames.size(); ++f) {
      const auto & make = frames[f].make;
      auto message = std::make_unique<TensorList>();
      message->header.stamp.sec = static_cast<std::int32_t>(7 + f);
      if (frames[f].malformed_stamp) {message->header.stamp.nanosec = 1'000'000'000;}
      message->header.frame_id = "camera_optical";
      message->names = {"dets", "labels", "masks"};
      message->tensors.resize(3);
      const auto fill = [&make](auto & tensor, std::vector<std::int64_t> shape,
        const auto & values) {
          tensor.dtype_code = 2;
          tensor.dtype_bits = 32;
          tensor.dtype_lanes = 1;
          tensor.shape = std::move(shape);
          tensor.byte_offset = 0;
          tensor.data = make(values, sizeof(values));
        };
      const std::int64_t queries = kQueries, grid = kGrid, slots = kClasses + 1;
      fill(message->tensors[0], {1, queries, 4}, kDets0);
      fill(message->tensors[1], {1, queries, slots}, kLabels0);
      fill(message->tensors[2], {1, queries, grid, grid}, kMasks0);
      const auto answered = observed.results.size();
      publisher->publish(std::move(message));
      const auto wait = frames[f].malformed_stamp ? std::chrono::milliseconds(300) :
        std::chrono::milliseconds(10'000);
      const auto deadline = std::chrono::steady_clock::now() + wait;
      while (observed.results.size() == answered && !observed.report) {
        if (std::chrono::steady_clock::now() > deadline) {
          if (!frames[f].malformed_stamp) {ADD_FAILURE() << "the decoder answered nothing";}
          break;
        }
        executor.spin_some(std::chrono::milliseconds(10));
      }
    }
    executor.remove_node(probe);
    executor.remove_node(decoder.get_node_base_interface());
    return observed;
  }

  Observed Run(const MakeBuffer & make) {return RunFrames({Frame{make}});}

  // The decoder's instances equal the NumPy reference's (stretch, run 0).
  static void ExpectReference(const InstanceMasks & got)
  {
    EXPECT_EQ(got.failure_reason, 0u);
    ASSERT_EQ(got.width, kImageWidth);
    ASSERT_EQ(got.height, kImageHeight);
    ASSERT_EQ(got.instances.size(), std::size(kStretch));
    for (std::size_t i = 0; i < got.instances.size(); ++i) {
      SCOPED_TRACE(i);
      const auto & instance = got.instances[i];
      EXPECT_EQ(instance.class_id, kStretch[i].class_id);
      EXPECT_NEAR(instance.score, kStretch[i].score, 1e-6F);
      std::vector<std::uint8_t> frame(kImageWidth * kImageHeight, 0);
      const auto mask = instance.mask.to_vector();
      const auto & roi = instance.mask_roi;
      ASSERT_EQ(mask.size(), static_cast<std::size_t>(roi[2]) * roi[3]);
      for (std::uint32_t y = 0; y < roi[3]; ++y) {
        std::memcpy(frame.data() + (roi[1] + y) * kImageWidth + roi[0],
          mask.data() + y * roi[2], roi[2]);
      }
      EXPECT_EQ(0, std::memcmp(frame.data(), kStretch[i].mask, frame.size()));
    }
  }
};

}  // namespace decoder_harness
