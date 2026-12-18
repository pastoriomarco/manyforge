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
// Perception GPU buffers (G4): CUDA-backed rosidl::Buffer payloads, allocated
// as Isaac ROS 5.x nodes allocate them (cuda_buffer_backend), through the
// decoder component (intra-process, as in the perception container) and the
// sequencer's translation. Needs a CUDA device: run in the perception image
// with the NVIDIA runtime (like verification/test_flip_check).
#include <cuda_runtime_api.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include <cuda_buffer/cuda_buffer_api.hpp>

#include "decoder_node_harness.hpp"
#include "manyforge_perception_provider/native_translation.hpp"
#include "manyforge_perception_provider/provider_model.hpp"

namespace
{

using decoder_harness::ByteBuffer;
namespace perception = manyforge::perception;

cudaStream_t Stream()
{
  static cudaStream_t stream = [] {
      cudaStream_t created = nullptr;
      EXPECT_EQ(cudaStreamCreateWithFlags(&created, cudaStreamNonBlocking), cudaSuccess);
      return created;
    }();
  return stream;
}

// The bytes in a CUDA buffer, written as an Isaac ROS node writes its output.
ByteBuffer Device(const void * bytes, std::size_t size)
{
  auto buffer = cuda_buffer_backend::allocate_buffer(size);
  {
    auto handle = cuda_buffer_backend::from_output_buffer(buffer, Stream());
    EXPECT_EQ(cudaMemcpyAsync(handle.get_ptr(), bytes, size, cudaMemcpyHostToDevice, Stream()),
      cudaSuccess);
  }
  EXPECT_EQ(buffer.get_backend_type(), "cuda");
  return buffer;
}

template<typename T>
ByteBuffer Device(const std::vector<T> & values)
{
  return Device(values.data(), values.size() * sizeof(T));
}

TEST(GpuBuffers, ACudaDevicePresent)
{
  int count = 0;
  ASSERT_EQ(cudaGetDeviceCount(&count), cudaSuccess);
  ASSERT_GT(count, 0);
}

using DecoderNode = decoder_harness::DecoderNodeHarness;

// G2: TensorRT's CUDA outputs reach the decoder as CUDA, though a default
// subscriber declares "cpu" (intra-process ignores the declaration).
TEST_F(DecoderNode, DecodesCudaTensorsDeliveredIntraProcess)
{
  const auto observed = Run([](const void * bytes, std::size_t size) {
        return Device(bytes, size);
      });
  EXPECT_EQ(observed.tensor_backends, std::vector<std::string>{"cuda"});
  EXPECT_FALSE(observed.report);
  ASSERT_EQ(observed.results.size(), 1u);
  ExpectReference(observed.results[0]);
}

// G1 + ImagePixels: a CUDA colour image and CUDA 16UC1 millimetre depth stay
// on the device for every frame; at admission they are read to the host once
// and the depth becomes the 32FC1 metres.
TEST(GpuBuffers, CudaImagesBecomeAHostCaptureWithMetricDepth)
{
  auto rgb = std::make_shared<sensor_msgs::msg::Image>();
  rgb->header.stamp = perception::RosTime(42);
  rgb->header.frame_id = "camera_optical";
  rgb->width = 4;
  rgb->height = 2;
  rgb->step = 12;
  rgb->encoding = "rgb8";
  std::vector<std::uint8_t> colour(24);
  for (std::size_t i = 0; i < colour.size(); ++i) {colour[i] = static_cast<std::uint8_t>(i * 7);}
  rgb->data = Device(colour);
  auto depth = std::make_shared<sensor_msgs::msg::Image>();
  depth->header = rgb->header;
  depth->width = 4;
  depth->height = 2;
  depth->step = 8;
  depth->encoding = "16UC1";
  const std::uint16_t endian_test = 1;
  depth->is_bigendian = reinterpret_cast<const std::uint8_t *>(&endian_test)[0] == 0;
  const std::vector<std::uint16_t> millimetres{0, 1, 500, 999, 1000, 1234, 4095, 65535};
  depth->data = Device(millimetres);
  auto camera = std::make_shared<sensor_msgs::msg::CameraInfo>();
  camera->header = rgb->header;
  camera->width = 4;
  camera->height = 2;
  camera->k = {1, 0, 0, 0, 1, 0, 0, 0, 1};

  auto capture = perception::FromCapture(rgb, depth, camera, perception::CaptureSize{4, 2});
  EXPECT_FALSE(capture.rgb.data);
  EXPECT_FALSE(capture.depth.data);
  perception::Config config;
  config.model_id = "fixture";
  config.model_revision = "r1";
  config.provider_session = "session";
  config.settle_frames = 0;
  config.capture_wait_ns = 60'000'000'000;
  config.duplicate_iou = 0.8;
  perception::ProviderModel model(config);
  perception::Request request;
  request.request_id = "gpu";
  request.model_id = "fixture";
  request.model_revision = "r1";
  request.reuse_policy = perception::ReusePolicy::None;
  ASSERT_TRUE(model.Accept(std::move(request), 0).accepted);
  const auto admitted = model.ReceiveCapture(std::move(capture), 1).admission;
  ASSERT_TRUE(admitted);
  EXPECT_EQ(*admitted->capture->rgb.data, colour);
  const auto & metric = admitted->capture->depth;
  EXPECT_EQ(metric.encoding, "32FC1");
  ASSERT_EQ(metric.data->size(), millimetres.size() * sizeof(float));
  for (std::size_t i = 0; i < millimetres.size(); ++i) {
    float value;
    std::memcpy(&value, metric.data->data() + i * sizeof(float), sizeof(value));
    EXPECT_EQ(value, static_cast<float>(millimetres[i]) * 0.001F);
  }
}

// G3: FoundationPose's pose matrix is a CUDA tensor; it is read, not rejected.
TEST(GpuBuffers, ACudaPoseMatrixIsRead)
{
  const std::array<float, 16> matrix{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0.5F, -0.25F, 0.75F, 1};
  isaac_ros_tensor_msgs::msg::TensorList list;
  list.header.stamp = perception::RosTime(99);
  list.header.frame_id = "camera_optical";
  list.names = {"output"};
  list.tensors.resize(1);
  auto & tensor = list.tensors.front();
  tensor.dtype_code = 2;
  tensor.dtype_bits = 32;
  tensor.dtype_lanes = 1;
  tensor.shape = {1, 4, 4};
  tensor.byte_offset = 0;
  tensor.data = Device(matrix.data(), sizeof(matrix));
  vision_msgs::msg::Detection3DArray pose;
  pose.header = list.header;
  pose.detections.resize(1);
  pose.detections.front().results.resize(1);
  const auto read = perception::FromNativePose(pose, list, 99, "camera_optical");
  for (std::size_t i = 0; i < matrix.size(); ++i) {EXPECT_EQ(read.matrix[i], matrix[i]);}
}

}  // namespace
