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
#include <gtest/gtest.h>
#include <cstring>
#include <limits>
#include <stdexcept>
#include "manyforge_perception_provider/host_bytes.hpp"
#include "manyforge_perception_provider/native_translation.hpp"

namespace manyforge::perception
{
namespace
{

// A non-CPU backend without an accelerator (the CUDA backend itself is
// exercised by test_gpu_buffers on a GPU machine): direct access throws, as
// for CUDA; to_cpu() counts the explicit copies, or fails like a CUDA error.
class FixtureNonCpuBuffer : public rosidl::BufferImplBase<std::uint8_t> {
public:
  FixtureNonCpuBuffer(
    std::shared_ptr<unsigned> copies, std::vector<std::uint8_t> bytes, bool fail = false)
  : copies_(std::move(copies)), bytes_(std::move(bytes)), fail_(fail) {}
  std::string get_backend_type() const override {return "fixture_non_cpu";}
  std::size_t size() const override {return bytes_.size();}
  std::unique_ptr<rosidl::BufferImplBase<std::uint8_t>> to_cpu() const override
  {
    ++*copies_;
    if (fail_) {throw std::runtime_error("fixture device copy failed");}
    auto cpu = std::make_unique<rosidl::CpuBufferImpl<std::uint8_t>>();
    cpu->get_storage() = bytes_;
    return cpu;
  }
  std::unique_ptr<rosidl::BufferImplBase<std::uint8_t>> clone() const override
  {return std::make_unique<FixtureNonCpuBuffer>(copies_, bytes_, fail_);}

private:
  std::shared_ptr<unsigned> copies_;
  std::vector<std::uint8_t> bytes_;
  bool fail_;
};

ByteBuffer NonCpu(
  const std::shared_ptr<unsigned> & copies, std::vector<std::uint8_t> bytes, bool fail = false)
{
  return ByteBuffer(std::make_unique<FixtureNonCpuBuffer>(copies, std::move(bytes), fail));
}

Capture FixtureNativeCapture()
{
  auto rgb = std::make_shared<sensor_msgs::msg::Image>();
  rgb->header.stamp = RosTime(42);
  rgb->header.frame_id = "camera_optical";
  rgb->width = 4;
  rgb->height = 2;
  rgb->step = 12;
  rgb->encoding = "rgb8";
  rgb->data.resize(24, 128);
  auto depth = std::make_shared<sensor_msgs::msg::Image>(*rgb);
  depth->step = 16;
  depth->encoding = "32FC1";
  depth->data.resize(32);
  auto camera = std::make_shared<sensor_msgs::msg::CameraInfo>();
  camera->header = rgb->header;
  camera->width = rgb->width;
  camera->height = rgb->height;
  camera->k = {1, 0, 0, 0, 1, 0, 0, 0, 1};
  return FromCapture(rgb, depth, camera);
}

TEST(NativeTranslation, ExactSourceTimeIncludingNegativeAndLongUptime)
{
  for (Nanoseconds value : {Nanoseconds(-1), Nanoseconds(0),
      Nanoseconds(31LL * 365 * 24 * 60 * 60 * 1'000'000'000)})
  {
    EXPECT_EQ(SourceTime(RosTime(value)), value);
  }
  auto invalid = RosTime(0);
  invalid.nanosec = 1'000'000'000;
  EXPECT_THROW(SourceTime(invalid), std::invalid_argument);
  EXPECT_THROW(RosTime(std::numeric_limits<Nanoseconds>::max()), std::invalid_argument);
}

// G2/G3 (perception GPU buffers): inside the container Isaac ROS nodes hand
// device-memory buffers to every subscriber. Images, masks and pose matrices
// are read with one explicit copy each; a failed copy is a typed refusal.
TEST(NativeTranslation, NonCpuImagesAreCopiedOnceExplicitly)
{
  const auto capture = std::make_shared<Capture>(FixtureNativeCapture());
  Admission admission{NativeWork::Estimate, 42, capture,
    Detection{0, 1, {0, 0, 1, 1}, 1, true}, std::nullopt};
  auto packet = MakeNativeInputs(admission, 0);
  auto rgb = std::make_shared<sensor_msgs::msg::Image>(std::move(packet.rgb));
  auto depth = std::make_shared<sensor_msgs::msg::Image>(std::move(*packet.depth));
  auto camera = std::make_shared<sensor_msgs::msg::CameraInfo>(std::move(packet.camera));
  const auto rgb_bytes = rgb->data.to_vector();
  const auto depth_bytes = depth->data.to_vector();
  auto copies = std::make_shared<unsigned>(0);
  rgb->data = NonCpu(copies, rgb_bytes);
  depth->data = NonCpu(copies, depth_bytes);
  ASSERT_THROW(static_cast<void>(rgb->data.data()), std::runtime_error);
  // Every frame: no copy. The model copies at admission only (load_host).
  auto deferred = FromCapture(rgb, depth, camera);
  EXPECT_EQ(*copies, 0u);
  ASSERT_FALSE(deferred.rgb.data);
  ASSERT_TRUE(deferred.rgb.load_host);
  ASSERT_TRUE(deferred.depth.load_host);
  EXPECT_EQ(*deferred.rgb.load_host(), rgb_bytes);
  EXPECT_EQ(*deferred.depth.load_host(), depth_bytes);
  EXPECT_EQ(*copies, 2u);

  // A failed copy yields no bytes (the model fails the request gpu_failure).
  depth->data = NonCpu(copies, depth_bytes, true);
  const auto failing = FromCapture(rgb, depth, camera);
  EXPECT_FALSE(failing.depth.load_host());
  // A short image is refused before any copy.
  depth->data = NonCpu(copies, std::vector<std::uint8_t>(3));
  *copies = 0;
  EXPECT_THROW(FromCapture(rgb, depth, camera), std::invalid_argument);
  EXPECT_EQ(*copies, 0u);
}

// The decoder's stamped failure result (OD-471 C1): REASON_GPU_FAILURE is a
// GPU failure, never a valid empty; any other reason is a malformed result.
TEST(NativeTranslation, ADecoderFailureResultIsNeverAValidEmpty)
{
  const auto capture = FixtureNativeCapture();
  manyforge_perception_interfaces::msg::InstanceMasks failed;
  failed.width = capture.rgb.width;
  failed.height = capture.rgb.height;
  failed.failure_reason = EstimateInstances::Result::REASON_GPU_FAILURE;
  EXPECT_THROW(FromInstanceMasks(failed, capture), DeviceCopyFailed);
  failed.failure_reason = EstimateInstances::Result::REASON_INVALID_NATIVE_DETECTION;
  EXPECT_THROW(FromInstanceMasks(failed, capture), std::invalid_argument);
  failed.failure_reason = EstimateInstances::Result::REASON_NONE;
  EXPECT_TRUE(FromInstanceMasks(failed, capture).empty());
}

TEST(NativeTranslation, ANonCpuDecoderMaskIsCopied)
{
  const auto capture = FixtureNativeCapture();
  manyforge_perception_interfaces::msg::InstanceMasks masks;
  masks.width = capture.rgb.width;
  masks.height = capture.rgb.height;
  auto & instance = masks.instances.emplace_back();
  instance.score = 1;
  instance.bbox = {0, 0, 1, 1};
  instance.mask_roi = {0, 0, 1, 1};
  const auto copies = std::make_shared<unsigned>();
  instance.mask = NonCpu(copies, {255});
  const auto detections = FromInstanceMasks(masks, capture);
  ASSERT_EQ(detections.size(), 1u);
  EXPECT_EQ(detections[0].mask->pixels, (std::vector<std::uint8_t>{255}));
  EXPECT_EQ(*copies, 1u);
}

TEST(NativeTranslation, ANonCpuPoseMatrixIsCopiedAndAFailedCopyIsRefused)
{
  auto capture = std::make_shared<Capture>(FixtureNativeCapture());
  Pose prior;
  prior.matrix = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 9, 8, 7, 1};
  auto inputs = MakeNativeInputs({NativeWork::Refine, 99, capture, std::nullopt, prior}, 0);
  ASSERT_TRUE(inputs.seed);
  vision_msgs::msg::Detection3DArray output;
  output.header = inputs.rgb.header;
  output.detections.resize(1);
  output.detections.front().results.resize(1);
  auto & tensor = inputs.seed->tensors.front();
  const auto bytes = tensor.data.to_vector();
  const auto copies = std::make_shared<unsigned>();
  tensor.data = NonCpu(copies, bytes);
  EXPECT_EQ(FromNativePose(output, *inputs.seed, 99, "camera_optical").matrix, prior.matrix);
  EXPECT_EQ(*copies, 1u);
  tensor.data = NonCpu(copies, bytes, true);
  EXPECT_THROW(FromNativePose(output, *inputs.seed, 99, "camera_optical"), DeviceCopyFailed);
}

// G1: the RealSense's 16UC1 millimetres are accepted as published (the model
// converts them once per request); other encodings stay a mismatch.
TEST(NativeTranslation, MillimetreDepthIsAcceptedAsPublished)
{
  const auto capture = std::make_shared<Capture>(FixtureNativeCapture());
  Admission admission{NativeWork::Estimate, 42, capture,
    Detection{0, 1, {0, 0, 1, 1}, 1, true}, std::nullopt};
  auto packet = MakeNativeInputs(admission, 0);
  auto rgb = std::make_shared<sensor_msgs::msg::Image>(std::move(packet.rgb));
  auto depth = std::make_shared<sensor_msgs::msg::Image>(std::move(*packet.depth));
  auto camera = std::make_shared<sensor_msgs::msg::CameraInfo>(std::move(packet.camera));
  depth->header.stamp = rgb->header.stamp = camera->header.stamp = RosTime(42);
  depth->encoding = "16UC1";
  depth->step = 8;
  depth->data = std::vector<std::uint8_t>(16, 1);
  const auto millimetres = FromCapture(rgb, depth, camera, CaptureSize{4, 2});
  EXPECT_EQ(millimetres.depth.encoding, "16UC1");
  EXPECT_EQ(millimetres.depth.data->size(), 16u);
  depth->step = 7;  // shorter than 4 pixels of 2 bytes
  EXPECT_THROW(FromCapture(rgb, depth, camera), std::invalid_argument);
  // A capture handed to FoundationPose must hold metric depth (MetricDepth).
  auto unconverted = std::make_shared<Capture>(millimetres);
  EXPECT_THROW(MakeNativeInputs({NativeWork::Estimate, 42, unconverted,
      Detection{0, 1, {0, 0, 1, 1}, 1, true}, std::nullopt}, 0), std::invalid_argument);
}

TEST(NativeTranslation, OnlyCoherentCapturesCanReportConfigurationMismatch)
{
  const auto capture = std::make_shared<Capture>(FixtureNativeCapture());
  const Admission admission{NativeWork::Estimate, 42, capture,
    Detection{0, 1, {0, 0, 1, 1}, 1, true}, std::nullopt};
  auto packet = MakeNativeInputs(admission, 0);
  auto rgb = std::make_shared<sensor_msgs::msg::Image>(std::move(packet.rgb));
  auto depth = std::make_shared<sensor_msgs::msg::Image>(std::move(*packet.depth));
  auto camera = std::make_shared<sensor_msgs::msg::CameraInfo>(std::move(packet.camera));

  EXPECT_THROW(FromCapture(rgb, depth, camera, CaptureSize{8, 2}), CaptureConfigurationMismatch);
  depth->encoding = "mono16";
  EXPECT_THROW(FromCapture(rgb, depth, camera, CaptureSize{4, 2}), CaptureConfigurationMismatch);
  depth->data.resize(1);
  try {
    FromCapture(rgb, depth, camera, CaptureSize{8, 2});
    ADD_FAILURE() << "short capture accepted";
  } catch (const CaptureConfigurationMismatch &) {
    ADD_FAILURE() << "short capture treated as a configuration mismatch";
  } catch (const std::invalid_argument &) {
  }
}

TEST(NativeTranslation, CaptureOwnersAndCalibrationExcludeProcessingStamp)
{
  auto capture = FixtureNativeCapture();
  const auto bytes = capture.rgb.data;
  ASSERT_TRUE(bytes);
  EXPECT_EQ(bytes->size(), 24u);
  EXPECT_EQ(capture.calibration_id.size(), 64u);
  EXPECT_EQ(capture.calibration_id, FixtureNativeCapture().calibration_id);
  Admission admission;
  admission.capture = std::make_shared<Capture>(capture);
  admission.processing_stamp_ns = 100;
  admission.work = NativeWork::Estimate;
  admission.detection = Detection{0, 1, {1, 0, 1, 1}, 0, true};
  auto inputs = MakeNativeInputs(admission, 0);
  EXPECT_EQ(SourceTime(inputs.rgb.header.stamp), 100);
  EXPECT_EQ(SourceTime(inputs.camera.header.stamp), 100);
  ASSERT_TRUE(inputs.depth);
  ASSERT_TRUE(inputs.mask);
  EXPECT_EQ(SourceTime(inputs.depth->header.stamp), 100);
  EXPECT_EQ(SourceTime(inputs.mask->header.stamp), 100);
  EXPECT_EQ(capture.source_stamp_ns, 42);
  EXPECT_EQ(inputs.mask->encoding, "mono8");
  EXPECT_EQ(inputs.mask->data[1], 255);
  EXPECT_EQ(inputs.mask->data[2], 0);
  EXPECT_EQ(capture.rgb.data, bytes);
}

TEST(NativeTranslation, PublicOriginalPoseAndCenteredSeedArePreservedSeparately)
{
  auto capture = std::make_shared<Capture>(FixtureNativeCapture());
  Pose prior;
  prior.position = {1, 2, 3};
  prior.matrix = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 9, 8, 7, 1};
  Admission admission{NativeWork::Refine, 99, capture, std::nullopt, prior};
  auto inputs = MakeNativeInputs(admission, 0);
  ASSERT_TRUE(inputs.seed);
  vision_msgs::msg::Detection3DArray output;
  output.header = inputs.rgb.header;
  output.detections.resize(1);
  output.detections.front().results.resize(1);
  auto & public_pose = output.detections.front().results.front().pose.pose;
  public_pose.position.x = 1;
  public_pose.position.y = 2;
  public_pose.position.z = 3;
  public_pose.orientation.w = 1;
  const auto translated = FromNativePose(output, *inputs.seed, 99, "camera_optical");
  EXPECT_EQ(translated.position, prior.position);
  EXPECT_EQ(translated.matrix, prior.matrix);
  Result result;
  result.capture = capture;
  result.instances = {Instance{0, InstanceStatus::Posed, Method::Refined, "", translated, 1}};
  const auto message = ToResult(result);
  EXPECT_EQ(SourceTime(message.capture.stamp), 42);
  EXPECT_EQ(SourceTime(message.instances.front().pose.header.stamp), 42);
  EXPECT_EQ(message.instances.front().pose.pose.position.x, 1);
  EXPECT_THROW(FromNativePose(output, *inputs.seed, 100, "camera_optical"), std::invalid_argument);
  inputs.seed->tensors.front().byte_offset = 4;
  EXPECT_THROW(FromNativePose(output, *inputs.seed, 99, "camera_optical"), std::invalid_argument);
}

TEST(NativeTranslation, InstanceScoreIsPublishedOnlyForPosedInstances)
{
  Instance instance;
  instance.pose.score = 0.75F;
  instance.status = InstanceStatus::Posed;
  Result result;
  result.instances.push_back(instance);
  const auto message = ToResult(result);
  ASSERT_EQ(message.instances.size(), 1u);
  EXPECT_FLOAT_EQ(message.instances.front().score, 0.75F);

  Feedback feedback;
  feedback.instance = instance;
  EXPECT_FLOAT_EQ(ToFeedback(feedback).instance.score, 0.75F);
  for (const auto status : {InstanceStatus::Failed, InstanceStatus::NotAttempted}) {
    result.instances.front().status = status;
    feedback.instance->status = status;
    EXPECT_FLOAT_EQ(ToResult(result).instances.front().score, 0.0F);
    EXPECT_FLOAT_EQ(ToFeedback(feedback).instance.score, 0.0F);
  }
}

TEST(NativeTranslation, DetectionUsesSourceLetterboxAndMalformedCannotLookEmpty)
{
  auto capture = FixtureNativeCapture();
  capture.rgb.width = capture.depth.width = 1280;
  capture.rgb.height = capture.depth.height = 720;
  vision_msgs::msg::Detection2DArray native;
  native.detections.resize(1);
  auto & detection = native.detections.front();
  detection.bbox.center.position.x = 320;
  detection.bbox.center.position.y = 320;
  detection.bbox.size_x = 100;
  detection.bbox.size_y = 100;
  detection.results.resize(1);
  detection.results.front().hypothesis.score = 0.9;
  detection.results.front().hypothesis.class_id = "0";
  const auto result = FromDetections(native, capture);
  ASSERT_EQ(result.size(), 1u);
  EXPECT_EQ(result.front().box.x, 540);
  EXPECT_EQ(result.front().box.y, 260);
  detection.results.front().hypothesis.score = std::numeric_limits<double>::quiet_NaN();
  EXPECT_THROW(FromDetections(native, capture), std::invalid_argument);
  native.detections.clear();
  EXPECT_TRUE(FromDetections(native, capture).empty());
}

TEST(NativeTranslation, DetectionClassFollowsTheWinningScoreIntoTheAction)
{
  const auto capture = FixtureNativeCapture();
  vision_msgs::msg::Detection2DArray native;
  native.detections.resize(1);
  auto & detection = native.detections.front();
  detection.bbox.center.position.x = 320;
  detection.bbox.center.position.y = 320;
  detection.bbox.size_x = detection.bbox.size_y = 320;
  detection.results.resize(3);
  detection.results[0].hypothesis.class_id = "0";
  detection.results[0].hypothesis.score = 0.25;
  detection.results[1].hypothesis.class_id = "7";
  detection.results[1].hypothesis.score = 0.75;
  detection.results[2].hypothesis.class_id = "9";
  detection.results[2].hypothesis.score = 0.75;

  Result result;
  result.detections = FromDetections(native, capture);
  result.detections_total = 3;
  ASSERT_EQ(result.detections.size(), 1u);
  EXPECT_EQ(result.detections.front().score, 0.75);
  EXPECT_EQ(result.detections.front().class_id, 7u);
  const auto message = ToResult(result);
  ASSERT_EQ(message.detections.size(), 1u);
  EXPECT_EQ(message.detections_total, 3u);
  EXPECT_EQ(message.detections.front().class_id, 7u);
  Feedback feedback;
  feedback.observation = result;
  feedback.kind = FeedbackKind::Detections;
  const auto progress = ToFeedback(feedback);
  ASSERT_EQ(progress.detections.size(), 1u);
  EXPECT_EQ(progress.detections.front().class_id, 7u);

  for (const auto * class_id : {"", "-1", "7x", "4294967296"}) {
    detection.results[1].hypothesis.class_id = class_id;
    EXPECT_THROW(FromDetections(native, capture), std::invalid_argument) << class_id;
  }
}

TEST(NativeTranslation, DecoderInstancesCarryClassScoreBoxAndMask)
{
  const auto capture = FixtureNativeCapture();  // 4 x 2
  manyforge_perception_interfaces::msg::InstanceMasks native;
  native.width = 4;
  native.height = 2;
  native.instances.resize(3);
  auto & part = native.instances[0];
  part.class_id = 2;
  part.score = 0.75F;
  part.bbox = {1, 0, 2, 2};
  part.mask_roi = {1, 0, 2, 2};
  part.mask = std::vector<std::uint8_t>{255, 0, 255, 255};
  auto & empty = native.instances[1];  // an empty mask cannot be posed: skipped
  empty.score = 0.6F;
  empty.bbox = {0, 0, 1, 1};
  auto & other = native.instances[2];
  other.class_id = 1;
  other.score = 0.55F;
  other.bbox = {0, 0, 1, 1};
  other.mask_roi = {0, 1, 1, 1};
  other.mask = std::vector<std::uint8_t>{255};
  const auto detections = FromInstanceMasks(native, capture);
  ASSERT_EQ(detections.size(), 2u);
  EXPECT_EQ(detections[0].index, 0u);
  EXPECT_EQ(detections[0].class_id, 2u);
  EXPECT_FLOAT_EQ(detections[0].score, 0.75F);
  EXPECT_EQ(detections[0].box.x, 1);
  ASSERT_TRUE(detections[0].mask);
  EXPECT_EQ(detections[0].mask->width, 2u);
  EXPECT_EQ(detections[1].index, 2u);  // the message position, not the kept rank

  // The painted full-image mask is what FoundationPose receives.
  std::vector<std::uint8_t> full(8, 0);
  PaintMask(*detections[0].mask, 4, 2, {}, full);
  Admission admission;
  admission.capture = std::make_shared<Capture>(capture);
  admission.processing_stamp_ns = 7;
  admission.work = NativeWork::Estimate;
  admission.detection = detections[0];
  const auto inputs = MakeNativeInputs(admission, 0, &full);
  ASSERT_TRUE(inputs.mask);
  const auto & sent = static_cast<const std::vector<std::uint8_t> &>(inputs.mask->data);
  EXPECT_EQ(sent, (std::vector<std::uint8_t>{0, 255, 0, 0, 0, 255, 255, 0}));
  std::vector<std::uint8_t> wrong(3, 0);
  EXPECT_THROW(MakeNativeInputs(admission, 0, &wrong), std::invalid_argument);

  // Instances that do not fit the capture are refused, never read as empty.
  auto bad = native;
  bad.width = 5;
  EXPECT_THROW(FromInstanceMasks(bad, capture), std::invalid_argument);
  bad = native;
  bad.instances[0].mask_roi = {3, 0, 2, 2};
  EXPECT_THROW(FromInstanceMasks(bad, capture), std::invalid_argument);
  bad = native;
  bad.instances[0].score = std::numeric_limits<float>::quiet_NaN();
  EXPECT_THROW(FromInstanceMasks(bad, capture), std::invalid_argument);
}

// OD-472 X2: a box detector's boxes (letterboxed square input) become
// detections with their rectangle as the mask; the best hypothesis gives
// class and score.
TEST(NativeTranslation, BoxDetectionsCarryClassScoreSourceBoxAndRectangleMask)
{
  const auto capture = FixtureNativeCapture();  // 4 x 2: in a 4 x 4 input, 1 px pad top
  vision_msgs::msg::Detection2DArray native;
  native.detections.resize(2);
  auto & part = native.detections[0];
  part.bbox.center.position.x = 2;
  part.bbox.center.position.y = 2;
  part.bbox.size_x = 2;
  part.bbox.size_y = 2;
  part.results.resize(2);
  part.results[0].hypothesis.class_id = "0";
  part.results[0].hypothesis.score = 0.4;
  part.results[1].hypothesis.class_id = "3";
  part.results[1].hypothesis.score = 0.8;
  auto & padding = native.detections[1];  // entirely in the padding: skipped
  padding.bbox.center.position.x = 2;
  padding.bbox.center.position.y = 0.25;
  padding.bbox.size_x = 2;
  padding.bbox.size_y = 0.5;
  padding.results.resize(1);
  padding.results[0].hypothesis.class_id = "0";
  padding.results[0].hypothesis.score = 0.9;
  const auto detections = FromDetections(native, capture, 4);
  ASSERT_EQ(detections.size(), 1u);
  EXPECT_EQ(detections[0].index, 0u);
  EXPECT_EQ(detections[0].class_id, 3u);
  EXPECT_DOUBLE_EQ(detections[0].score, 0.8);
  EXPECT_DOUBLE_EQ(detections[0].box.x, 1);
  EXPECT_DOUBLE_EQ(detections[0].box.y, 0);
  EXPECT_DOUBLE_EQ(detections[0].box.width, 2);
  EXPECT_DOUBLE_EQ(detections[0].box.height, 2);
  ASSERT_TRUE(detections[0].mask);
  EXPECT_EQ(detections[0].mask->x, 1u);
  EXPECT_EQ(detections[0].mask->width, 2u);
  EXPECT_EQ(detections[0].mask->height, 2u);
  EXPECT_EQ(detections[0].mask->pixels, (std::vector<std::uint8_t>(4, 255)));

  auto bad = native;
  bad.detections[0].results[1].hypothesis.class_id = "cap";
  EXPECT_THROW(FromDetections(bad, capture, 4), std::invalid_argument);
  bad = native;
  bad.detections[0].results[1].hypothesis.score = 1.5;
  EXPECT_THROW(FromDetections(bad, capture, 4), std::invalid_argument);
  bad = native;
  bad.detections[0].results.clear();
  EXPECT_THROW(FromDetections(bad, capture, 4), std::invalid_argument);
}

TEST(NativeTranslation, GoalFieldsAndTerminalOutcomeUseApprovedPayload)
{
  EstimateInstances::Goal goal;
  goal.request_id = "request";
  goal.execution_id = "run";
  goal.work_budget.sec = 5;
  goal.max_capture_age.nanosec = 100;
  goal.max_posed = 3;
  goal.observation = 4'294'967'297ULL;
  goal.region_membership = goal.REGION_CENTRE;
  goal.reuse_policy = goal.REUSE_AND_REFINE;
  goal.preempt = true;
  const auto request = FromGoal(goal);
  EXPECT_EQ(request.execution_id, "run");
  EXPECT_EQ(request.work_budget_ns, 5'000'000'000);
  EXPECT_EQ(request.max_posed, 3u);
  EXPECT_EQ(request.observation, 4'294'967'297ULL);
  EXPECT_EQ(request.region_membership, RegionMembership::Centre);
  EXPECT_EQ(request.reuse_policy, ReusePolicy::ReuseAndRefine);
  EXPECT_TRUE(request.preempt);
  Result result;
  result.outcome = Outcome::Cancelled;
  result.reason = FailureReason::kPreempted;
  const auto message = ToResult(result);
  EXPECT_EQ(message.outcome, EstimateInstances::Result::CANCELLED);
  EXPECT_EQ(message.reason, EstimateInstances::Result::REASON_PREEMPTED);
  const auto default_request = FromGoal(EstimateInstances::Goal{});
  EXPECT_EQ(default_request.work_budget_ns, 0);
  EXPECT_EQ(default_request.max_posed, 0u);
  goal.work_budget.nanosec = 1'000'000'000;
  EXPECT_THROW(FromGoal(goal), std::invalid_argument);
}

// OD-518 D4: the result reason is a closed uint8 enum, append-only in this
// exact order.
TEST(NativeTranslation, ResultReasonEnumIsTheInterfaceOrder)
{
  EXPECT_EQ(EstimateInstances::Result::REASON_NONE, 0u);
  EXPECT_EQ(EstimateInstances::Result::REASON_BUDGET_EXHAUSTED, 1u);
  EXPECT_EQ(EstimateInstances::Result::REASON_REGION_FRAME_MISMATCH, 2u);
  EXPECT_EQ(EstimateInstances::Result::REASON_INVALID_NATIVE_DETECTION, 3u);
  EXPECT_EQ(EstimateInstances::Result::REASON_NATIVE_PUBLICATION_FAILED, 4u);
  EXPECT_EQ(EstimateInstances::Result::REASON_NO_FRESH_CAPTURE, 5u);
  EXPECT_EQ(EstimateInstances::Result::REASON_DETECTION_TIMEOUT, 6u);
  EXPECT_EQ(EstimateInstances::Result::REASON_COMPLETION_GRACE_EXHAUSTED, 7u);
  EXPECT_EQ(EstimateInstances::Result::REASON_PREEMPTED, 8u);
  EXPECT_EQ(EstimateInstances::Result::REASON_MODEL_MISMATCH, 9u);
  EXPECT_EQ(EstimateInstances::Result::REASON_SCENE_READ_FAILED, 10u);
  EXPECT_EQ(static_cast<std::uint8_t>(FailureReason::kGpuFailure),
            EstimateInstances::Result::REASON_GPU_FAILURE);
  EXPECT_EQ(static_cast<std::uint8_t>(FailureReason::kNone),
            EstimateInstances::Result::REASON_NONE);
  EXPECT_EQ(static_cast<std::uint8_t>(FailureReason::kPreempted),
            EstimateInstances::Result::REASON_PREEMPTED);
}

}  // namespace
}  // namespace manyforge::perception
