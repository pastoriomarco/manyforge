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
// The decoder component with tensors in a non-CPU buffer backend, delivered
// intra-process (perception GPU buffers G2/G4). No GPU: a fixture backend
// stands in for CUDA (direct access throws, to_cpu() copies or fails);
// test_gpu_buffers runs the same harness with the CUDA backend.
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "decoder_node_harness.hpp"

namespace
{

using decoder_harness::ByteBuffer;

class FixtureDeviceBuffer : public rosidl::BufferImplBase<std::uint8_t>
{
public:
  FixtureDeviceBuffer(std::vector<std::uint8_t> bytes, bool fail)
  : bytes_(std::move(bytes)), fail_(fail) {}
  std::string get_backend_type() const override {return "fixture_device";}
  std::size_t size() const override {return bytes_.size();}
  std::unique_ptr<rosidl::BufferImplBase<std::uint8_t>> to_cpu() const override
  {
    if (fail_) {throw std::runtime_error("fixture device copy failed");}
    auto cpu = std::make_unique<rosidl::CpuBufferImpl<std::uint8_t>>();
    cpu->get_storage() = bytes_;
    return cpu;
  }
  std::unique_ptr<rosidl::BufferImplBase<std::uint8_t>> clone() const override
  {return std::make_unique<FixtureDeviceBuffer>(bytes_, fail_);}

private:
  std::vector<std::uint8_t> bytes_;
  bool fail_;
};

decoder_harness::MakeBuffer Device(bool fail)
{
  return [fail](const void * bytes, std::size_t size) {
           const auto * begin = static_cast<const std::uint8_t *>(bytes);
           return ByteBuffer(std::make_unique<FixtureDeviceBuffer>(
               std::vector<std::uint8_t>(begin, begin + size), fail));
         };
}

using DecoderNode = decoder_harness::DecoderNodeHarness;

decoder_harness::MakeBuffer Cpu()
{
  return [](const void * bytes, std::size_t size) {
           const auto * begin = static_cast<const std::uint8_t *>(bytes);
           return ByteBuffer(std::vector<std::uint8_t>(begin, begin + size));
         };
}

TEST_F(DecoderNode, DecodesTensorsFromANonCpuBackend)
{
  const auto observed = Run(Device(false));
  EXPECT_EQ(observed.tensor_backends, std::vector<std::string>{"fixture_device"});
  EXPECT_FALSE(observed.report);
  ASSERT_EQ(observed.results.size(), 1u);
  ExpectReference(observed.results[0]);
}

// OD-471 C1: a failed device copy fails that frame only. Its stamped result
// has no instances and failure_reason REASON_GPU_FAILURE (never a valid
// empty); nothing is latched, and the next frame decodes.
TEST_F(DecoderNode, AFailedDeviceCopyFailsOnlyItsFrame)
{
  const auto observed = RunFrames({{Device(true)}, {Device(false)}});
  EXPECT_FALSE(observed.report);
  ASSERT_EQ(observed.results.size(), 2u);
  const auto & failed = observed.results[0];
  EXPECT_EQ(failed.header.stamp.sec, 7);
  EXPECT_EQ(failed.failure_reason, 11u);
  EXPECT_TRUE(failed.instances.empty());
  EXPECT_EQ(observed.results[1].header.stamp.sec, 8);
  ExpectReference(observed.results[1]);
}

// A frame whose stamp is not a valid ROS time is dropped (logged), as the
// sequencer drops a native output with a malformed header.
TEST_F(DecoderNode, AMalformedStampIsDropped)
{
  decoder_harness::Frame malformed{Cpu()};
  malformed.malformed_stamp = true;
  const auto observed = RunFrames({malformed, {Cpu()}});
  EXPECT_FALSE(observed.report);
  ASSERT_EQ(observed.results.size(), 1u);
  EXPECT_EQ(observed.results[0].header.stamp.sec, 8);
  ExpectReference(observed.results[0]);
}

TEST_F(DecoderNode, CpuTensorsStillDecode)
{
  const auto observed = Run(Cpu());
  EXPECT_EQ(observed.tensor_backends, std::vector<std::string>{"cpu"});
  ASSERT_EQ(observed.results.size(), 1u);
  ExpectReference(observed.results[0]);
}

}  // namespace
