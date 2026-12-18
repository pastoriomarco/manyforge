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
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include "manyforge_perception_provider/provider_model.hpp"
#include "../src/pose_pair_handoff.hpp"

namespace manyforge::perception
{
namespace
{

Config FixtureConfig()
{
  Config config;
  config.model_id = "fixture";
  config.model_revision = "fixture-revision";
  config.provider_session = "fixture-session";
  config.settle_frames = 0;
  config.capture_wait_ns = 60'000'000'000;
  config.duplicate_iou = 0.8;
  return config;
}

Request FixtureRequest(std::string id = "request")
{
  Request request;
  request.request_id = std::move(id);
  request.model_id = "fixture";
  request.model_revision = "fixture-revision";
  request.reuse_policy = ReusePolicy::None;
  return request;
}

Request FixtureBestEffort(std::string id = "request")
{
  auto request = FixtureRequest(std::move(id));
  request.work_budget_ns = 1'000'000'000;
  return request;
}

Capture FixtureCapture(Nanoseconds source = 42)
{
  Capture capture;
  capture.source_stamp_ns = source;
  capture.frame_id = "camera_optical";
  capture.calibration_id = "fixture-calibration";
  capture.intrinsics = {1, 0, 0, 0, 1, 0, 0, 0, 1};
  auto rgb = std::make_shared<std::vector<std::uint8_t>>(4 * 2 * 3, 128);
  capture.rgb = Pixels{4, 2, 12, "rgb8", false, rgb};
  auto depth = std::make_shared<std::vector<std::uint8_t>>(4 * 2 * sizeof(float));
  const float metres = 1.0;
  for (std::size_t offset = 0; offset < depth->size(); offset += sizeof(float)) {
    std::memcpy(depth->data() + offset, &metres, sizeof(metres));
  }
  const std::uint16_t endian_test = 1;
  const bool big_endian = reinterpret_cast<const std::uint8_t *>(&endian_test)[0] == 0;
  capture.depth = Pixels{4, 2, 16, "32FC1", big_endian, depth};
  return capture;
}

Pose FixturePose()
{
  Pose pose;
  pose.matrix = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  return pose;
}

Config FixtureWarmConfig()
{
  auto config = FixtureConfig();
  WarmSettings settings;
  settings.crop_side = 2;
  settings.max_reuse = 2;
  settings.matching = MatchLimits{0.8, 1, 0.1};
  settings.gate = GateLimits{0.01, 0.0, 0.5, 0.1, 0.1, 0.0, 0.5};
  settings.refinement = {RefinementLimits{0.05, 0.2, {true, false, false}, {}}};
  config.warm = settings;
  return config;
}

Update FixtureOnePose(ProviderModel & model, Request request, Nanoseconds begin)
{
  EXPECT_TRUE(model.Accept(std::move(request), begin).accepted);
  auto detect = model.ReceiveCapture(FixtureCapture(), begin + 1).admission;
  EXPECT_TRUE(detect);
  if (!detect) {return {};}
  auto pose = model.ReceiveDetections(detect->processing_stamp_ns,
      {{0, 1, {0, 0, 1, 1}, 1, false}}, begin + 2).admission;
  EXPECT_TRUE(pose);
  if (!pose) {return {};}
  return model.ReceivePose(pose->processing_stamp_ns, FixturePose(), begin + 3);
}

// G1: the RealSense's 16UC1 millimetres, converted once per request, give
// the same metric depth as Isaac Sim's 32FC1 metres (as ConvertMetricNode
// did: mm * 0.001f); 0 (no reading) stays 0, which DepthAt's callers treat
// as no depth, as before.
Capture FixtureMillimetreCapture(const std::vector<std::uint16_t> & millimetres, bool swap = false)
{
  auto capture = FixtureCapture();
  auto bytes = std::make_shared<std::vector<std::uint8_t>>(millimetres.size() * 2);
  for (std::size_t i = 0; i < millimetres.size(); ++i) {
    auto value = millimetres[i];
    if (swap) {value = static_cast<std::uint16_t>((value << 8) | (value >> 8));}
    std::memcpy(bytes->data() + 2 * i, &value, sizeof(value));
  }
  const bool big_endian = capture.depth.big_endian != swap;
  capture.depth = Pixels{4, 2, 8, "16UC1", big_endian, bytes};
  return capture;
}

Capture FixtureMetreCapture(const std::vector<std::uint16_t> & millimetres)
{
  auto capture = FixtureCapture();
  auto bytes = std::make_shared<std::vector<std::uint8_t>>(millimetres.size() * sizeof(float));
  for (std::size_t i = 0; i < millimetres.size(); ++i) {
    const float metres = static_cast<float>(millimetres[i]) * 0.001F;
    std::memcpy(bytes->data() + sizeof(float) * i, &metres, sizeof(metres));
  }
  capture.depth.data = bytes;
  return capture;
}

TEST(ProviderModel, MillimetreAndMetreDepthGiveTheSameMetricDepth)
{
  const std::vector<std::uint16_t> millimetres{0, 1, 999, 1000, 1234, 4095, 65535, 250};
  const auto metres = FixtureMetreCapture(millimetres);
  for (const bool swap : {false, true}) {
    SCOPED_TRACE(swap);
    const auto converted = MetricDepth(FixtureMillimetreCapture(millimetres, swap).depth);
    EXPECT_EQ(converted.encoding, "32FC1");
    EXPECT_EQ(converted.step, 16u);
    EXPECT_EQ(converted.big_endian, metres.depth.big_endian);
    EXPECT_EQ(*converted.data, *metres.depth.data);
  }
  // Metres pass through unchanged and uncopied.
  EXPECT_EQ(MetricDepth(metres.depth).data, metres.depth.data);
  auto other = metres.depth;
  other.encoding = "mono16";
  EXPECT_THROW(MetricDepth(other), std::invalid_argument);
  auto short_data = FixtureMillimetreCapture(millimetres).depth;
  short_data.data = std::make_shared<std::vector<std::uint8_t>>(15);
  EXPECT_THROW(MetricDepth(short_data), std::invalid_argument);
}

TEST(ProviderModel, MillimetreDepthIsConvertedOncePerAdmittedRequest)
{
  const std::vector<std::uint16_t> millimetres{0, 500, 500, 500, 500, 500, 500, 2000};
  const auto metres = FixtureMetreCapture(millimetres);
  ProviderModel model(FixtureConfig());
  EXPECT_TRUE(model.Accept(FixtureRequest(), 0).accepted);
  const auto detect = model.ReceiveCapture(FixtureMillimetreCapture(millimetres), 1).admission;
  ASSERT_TRUE(detect);
  const auto & admitted = *detect->capture;
  EXPECT_EQ(admitted.depth.encoding, "32FC1");
  EXPECT_EQ(*admitted.depth.data, *metres.depth.data);
  EXPECT_EQ(admitted.source_stamp_ns, 42);
  EXPECT_EQ(admitted.arrival_ns, 1);
  for (std::uint32_t i = 0; i < 8; ++i) {
    EXPECT_EQ(DepthAt(admitted, i % 4, i / 4), DepthAt(metres, i % 4, i / 4));
  }
  EXPECT_EQ(DepthAt(admitted, 0, 0), 0.0);  // no reading, as before
}

TEST(ProviderModel, PaddedRowsConvertToUnpaddedMetres)
{
  const std::vector<std::uint16_t> millimetres{0, 500, 1000, 1500, 2000, 2500, 3000, 3500};
  const auto metres = FixtureMetreCapture(millimetres);
  // 16UC1 rows of 4 pixels in 12 bytes (4 bytes of padding, set to garbage).
  auto padded = std::make_shared<std::vector<std::uint8_t>>(24, 0xAB);
  for (std::size_t y = 0; y < 2; ++y) {
    std::memcpy(padded->data() + 12 * y, millimetres.data() + 4 * y, 8);
  }
  auto depth = FixtureMillimetreCapture(millimetres).depth;
  depth.step = 12;
  depth.data = padded;
  const auto converted = MetricDepth(depth);
  EXPECT_EQ(converted.step, 16u);
  EXPECT_EQ(*converted.data, *metres.depth.data);
  // Padded host-order metres are kept as they are; DepthAt honours the step.
  auto padded_metres = std::make_shared<std::vector<std::uint8_t>>(40, 0xAB);
  for (std::size_t y = 0; y < 2; ++y) {
    std::memcpy(padded_metres->data() + 20 * y, metres.depth.data->data() + 16 * y, 16);
  }
  auto wide = metres;
  wide.depth.step = 20;
  wide.depth.data = padded_metres;
  EXPECT_EQ(MetricDepth(wide.depth).data, padded_metres);
  for (std::uint32_t i = 0; i < 8; ++i) {
    EXPECT_EQ(DepthAt(wide, i % 4, i / 4), DepthAt(metres, i % 4, i / 4));
  }
}

TEST(ProviderModel, OppositeOrderMetresBecomeHostOrder)
{
  const std::vector<std::uint16_t> millimetres{0, 1, 999, 1000, 1234, 4095, 65535, 250};
  const auto metres = FixtureMetreCapture(millimetres);
  auto swapped = metres;
  auto bytes = std::make_shared<std::vector<std::uint8_t>>(*metres.depth.data);
  for (std::size_t offset = 0; offset < bytes->size(); offset += sizeof(float)) {
    std::reverse(bytes->begin() + offset, bytes->begin() + offset + sizeof(float));
  }
  swapped.depth.data = bytes;
  swapped.depth.big_endian = !metres.depth.big_endian;
  const auto converted = MetricDepth(swapped.depth);
  EXPECT_EQ(converted.big_endian, metres.depth.big_endian);
  EXPECT_EQ(*converted.data, *metres.depth.data);
  // The flip check and FoundationPose read the admitted depth raw: host order.
  ProviderModel model(FixtureConfig());
  EXPECT_TRUE(model.Accept(FixtureRequest(), 0).accepted);
  const auto detect = model.ReceiveCapture(swapped, 1).admission;
  ASSERT_TRUE(detect);
  EXPECT_EQ(*detect->capture->depth.data, *metres.depth.data);
}

// OD-471 C1: an image still in device memory is copied at admission only; a
// failed copy fails that request gpu_failure, and the next request works.
TEST(ProviderModel, ADeviceCopyFailureAtAdmissionFailsOnlyThatRequest)
{
  unsigned loads = 0;
  auto device = [&loads](const Capture & source, bool fail) {
      auto capture = source;
      const auto bytes = capture.depth.data;
      capture.depth.data = nullptr;
      capture.depth.load_host = [&loads, bytes, fail]()
        -> std::shared_ptr<const std::vector<std::uint8_t>> {
          ++loads;
          return fail ? nullptr : bytes;
        };
      return capture;
    };
  ProviderModel model(FixtureConfig());
  // Between requests a device frame is buffered without a copy.
  EXPECT_FALSE(model.ReceiveCapture(device(FixtureCapture(40), false), 0).admission);
  EXPECT_EQ(loads, 0u);
  EXPECT_TRUE(model.Accept(FixtureRequest("failing"), 1).accepted);
  const auto failed = model.ReceiveCapture(device(FixtureCapture(41), true), 2);
  EXPECT_EQ(loads, 1u);
  EXPECT_FALSE(failed.admission);
  ASSERT_EQ(failed.results.size(), 1u);
  EXPECT_EQ(failed.results[0].request_id, "failing");
  EXPECT_EQ(failed.results[0].outcome, Outcome::Failed);
  EXPECT_EQ(failed.results[0].reason, FailureReason::kGpuFailure);
  EXPECT_FALSE(model.busy());

  EXPECT_TRUE(model.Accept(FixtureRequest("next"), 3).accepted);
  const auto detect = model.ReceiveCapture(device(FixtureCapture(42), false), 4).admission;
  ASSERT_TRUE(detect);
  EXPECT_EQ(loads, 2u);
  EXPECT_EQ(*detect->capture->depth.data, *FixtureCapture().depth.data);
  const auto empty = model.ReceiveDetections(detect->processing_stamp_ns, {}, 5);
  ASSERT_EQ(empty.results.size(), 1u);
  EXPECT_EQ(empty.results[0].request_id, "next");
  EXPECT_EQ(empty.results[0].outcome, Outcome::ValidEmpty);
}

TEST(ProviderModel, NextUsesArrivalAndKeepsRealSourceTime)
{
  ProviderModel model(FixtureConfig());
  model.ReceiveCapture(FixtureCapture(900), 5);
  EXPECT_TRUE(model.Accept(FixtureRequest(), 10).accepted);
  EXPECT_FALSE(model.ReceiveCapture(FixtureCapture(900), 10).admission);
  auto detect = model.ReceiveCapture(FixtureCapture(800), 11);
  ASSERT_TRUE(detect.admission);
  ASSERT_EQ(detect.feedback.size(), 1u);
  const auto & capture_feedback = detect.feedback.front();
  EXPECT_EQ(capture_feedback.kind, FeedbackKind::Capture);
  EXPECT_TRUE(capture_feedback.observation.detections.empty());
  EXPECT_FALSE(capture_feedback.instance);
  EXPECT_EQ(capture_feedback.observation.capture, detect.admission->capture);
  EXPECT_EQ(detect.admission->capture->source_stamp_ns, 800);
  EXPECT_EQ(detect.admission->capture->epoch, 1u);
  EXPECT_NE(detect.admission->processing_stamp_ns, 800);
  auto empty = model.ReceiveDetections(detect.admission->processing_stamp_ns, {}, 12);
  ASSERT_EQ(empty.results.size(), 1u);
  EXPECT_EQ(empty.results[0].outcome, Outcome::ValidEmpty);
  EXPECT_EQ(empty.results[0].capture->source_stamp_ns, 800);
  EXPECT_EQ(empty.results[0].capture, capture_feedback.observation.capture);
  EXPECT_EQ(empty.results[0].provider_session, capture_feedback.observation.provider_session);
  EXPECT_EQ(empty.results[0].request_id, capture_feedback.observation.request_id);
  EXPECT_EQ(empty.results[0].attempt, capture_feedback.observation.attempt);
}

TEST(ProviderModel, ImmediateNextRepeatedFrameCannotConsumeCancelledOutput)
{
  ProviderModel model(FixtureConfig());
  model.ReceiveCapture(FixtureCapture(), 0);
  auto first = FixtureRequest("first");
  first.capture_mode = CaptureMode::Latest;
  first.max_capture_age_ns = 100;
  const auto old = model.Accept(first, 1).admission;
  ASSERT_TRUE(old);
  ASSERT_EQ(model.Cancel(2).results.size(), 1u);
  auto second = first;
  second.request_id = "second";
  auto current = model.Accept(second, 3).admission;
  ASSERT_TRUE(current);
  EXPECT_NE(current->processing_stamp_ns, old->processing_stamp_ns);
  EXPECT_TRUE(model.ReceiveDetections(old->processing_stamp_ns, {}, 4).results.empty());
  auto result = model.ReceiveDetections(current->processing_stamp_ns, {}, 5);
  ASSERT_EQ(result.results.size(), 1u);
  EXPECT_EQ(result.results[0].request_id, "second");
  EXPECT_EQ(result.results[0].timing.late_outputs, 1u);
}

TEST(ProviderModel, BudgetEndAnswersPartialAtOnceLikeTheMock)
{
  ProviderModel model(FixtureConfig());
  model.Accept(FixtureBestEffort(), 0);
  auto detect = model.ReceiveCapture(FixtureCapture(), 1).admission;
  ASSERT_TRUE(detect);
  const std::vector<Detection> detections{
    {0, 0.9, {0, 0, 1, 1}, 1, false}, {1, 0.8, {2, 0, 1, 1}, 1, false}};
  // The budget runs from the detections (time 2), not from the acceptance.
  auto pose = model.ReceiveDetections(detect->processing_stamp_ns, detections, 2).admission;
  ASSERT_TRUE(pose);
  ASSERT_TRUE(model.ConfirmAdmission(pose->processing_stamp_ns, 3).accepted);
  EXPECT_EQ(*model.next_deadline(), 1'000'000'002);
  EXPECT_TRUE(model.Tick(1'000'000'001).results.empty());
  auto ended = model.Tick(1'000'000'002);
  ASSERT_EQ(ended.results.size(), 1u);
  const auto & result = ended.results[0];
  EXPECT_EQ(result.outcome, Outcome::Partial);
  EXPECT_EQ(result.reason, FailureReason::kBudgetExhausted);
  // The instance in flight is answered unposed, as the Mock answers a pose cut
  // by the budget; nothing else is admitted.
  for (const auto & instance : result.instances) {
    EXPECT_EQ(instance.status, InstanceStatus::NotAttempted);
    EXPECT_EQ(instance.reason, "work_budget");
  }
  EXPECT_DOUBLE_EQ(result.timing.grace_ms, 0);
  EXPECT_FALSE(ended.admission);
  // Its late output is discarded by stamp.
  EXPECT_TRUE(model.Accept(FixtureRequest("next"), 1'000'000'003).accepted);
  EXPECT_TRUE(model.ReceivePose(pose->processing_stamp_ns, FixturePose(),
        1'000'000'004).results.empty());
}

TEST(ProviderModel, FullObservationHasNoDeadlineAfterCapture)
{
  // After capture, the host alone detects a provider that stopped answering.
  const auto config = FixtureConfig();
  ProviderModel model(config);
  ASSERT_TRUE(model.Accept(FixtureRequest(), 0).accepted);
  EXPECT_EQ(model.next_deadline(), config.capture_wait_ns);
  EXPECT_TRUE(model.Tick(config.capture_wait_ns - 2).results.empty());
  EXPECT_EQ(model.Accept(FixtureRequest("other"), config.capture_wait_ns - 2).rejection, "busy");
  auto detect = model.ReceiveCapture(FixtureCapture(), config.capture_wait_ns - 1).admission;
  ASSERT_TRUE(detect);
  EXPECT_TRUE(model.Tick(2'000'000'000'000).results.empty());
  auto pose = model.ReceiveDetections(detect->processing_stamp_ns,
      {{0, 1, {0, 0, 1, 1}, 1, false}}, 2'000'000'000'001).admission;
  ASSERT_TRUE(pose);
  EXPECT_FALSE(model.next_deadline());
  EXPECT_TRUE(model.Tick(3'000'000'000'000).results.empty());
  auto done = model.ReceivePose(pose->processing_stamp_ns, FixturePose(), 3'000'000'000'001);
  ASSERT_EQ(done.results.size(), 1u);
  EXPECT_EQ(done.results[0].outcome, Outcome::Complete);
}

TEST(ProviderModel, ZeroBudgetIsValidAndNegativeIsRefused)
{
  ProviderModel model(FixtureConfig());
  auto request = FixtureRequest();
  request.work_budget_ns = -1;
  EXPECT_EQ(model.CheckAcceptance(request, 0),
    std::optional<std::string>{"invalid_work_budget"});
  request.work_budget_ns = 0;
  EXPECT_FALSE(model.CheckAcceptance(request, 0));
  request.work_budget_ns = 1;  // any positive budget: no one-second minimum any more
  EXPECT_FALSE(model.CheckAcceptance(request, 0));
}

TEST(ProviderModel, AcceptEndsAnOverdueBudgetBeforeCheckingBusy)
{
  ProviderModel model(FixtureConfig());
  model.Accept(FixtureBestEffort("old"), 0);
  auto detect = model.ReceiveCapture(FixtureCapture(), 1).admission;
  ASSERT_TRUE(detect);
  auto pose = model.ReceiveDetections(detect->processing_stamp_ns,
      {{0, 1, {0, 0, 1, 1}, 1, false}}, 2).admission;
  ASSERT_TRUE(pose);
  EXPECT_EQ(model.Accept(FixtureRequest("early"), 1'000'000'001).rejection, "busy");
  auto next = model.Accept(FixtureRequest("next"), 1'000'000'002);
  EXPECT_TRUE(next.accepted);
  ASSERT_EQ(next.results.size(), 1u);
  EXPECT_EQ(next.results[0].request_id, "old");
  EXPECT_EQ(next.results[0].outcome, Outcome::Partial);
  EXPECT_EQ(next.results[0].instances[0].reason, "work_budget");
}

TEST(ProviderModel, MaxPosedPosesOnlyTheBestScoringAndAnswersComplete)
{
  ProviderModel model(FixtureConfig());
  auto request = FixtureRequest();
  request.max_posed = 2;
  request.order = Order::TopToBottom;  // returned order differs from score order
  model.Accept(request, 0);
  auto detect = model.ReceiveCapture(FixtureCapture(), 1).admission;
  ASSERT_TRUE(detect);
  const std::vector<Detection> detections{
    {0, 0.5, {0, 0, 1, 1}, 1, false}, {1, 0.9, {1, 0, 1, 1}, 1, false},
    {2, 0.7, {2, 0, 1, 1}, 1, false}};
  auto update = model.ReceiveDetections(detect->processing_stamp_ns, detections, 2);
  ASSERT_TRUE(update.admission);
  EXPECT_EQ(update.admission->detection->index, 1u);  // best score first
  ASSERT_TRUE(model.ConfirmAdmission(update.admission->processing_stamp_ns, 3).accepted);
  auto second = model.ReceivePose(update.admission->processing_stamp_ns, FixturePose(), 4);
  ASSERT_TRUE(second.admission);
  EXPECT_EQ(second.admission->detection->index, 2u);
  ASSERT_TRUE(model.ConfirmAdmission(second.admission->processing_stamp_ns, 5).accepted);
  auto done = model.ReceivePose(second.admission->processing_stamp_ns, FixturePose(), 6, 0.8);
  ASSERT_EQ(done.results.size(), 1u);
  const auto & result = done.results[0];
  EXPECT_EQ(result.outcome, Outcome::Complete);
  ASSERT_EQ(result.instances.size(), 3u);
  for (const auto & instance : result.instances) {
    if (instance.index == 0) {
      EXPECT_EQ(instance.status, InstanceStatus::NotAttempted);
      EXPECT_EQ(instance.reason, "max_posed");
    } else {
      EXPECT_EQ(instance.status, InstanceStatus::Posed);
      EXPECT_TRUE(instance.reason.empty());
    }
    if (instance.index == 2) {EXPECT_FLOAT_EQ(instance.pose.score, 0.8f);}
    if (instance.index == 1) {EXPECT_FLOAT_EQ(instance.pose.score, 0.9f);}
  }
}

TEST(ProviderModel, MaxPosedWithBudgetKeepsBothReasons)
{
  ProviderModel model(FixtureConfig());
  auto request = FixtureBestEffort();
  request.max_posed = 1;
  model.Accept(request, 0);
  auto detect = model.ReceiveCapture(FixtureCapture(), 1).admission;
  ASSERT_TRUE(detect);
  auto pose = model.ReceiveDetections(detect->processing_stamp_ns,
      {{0, 0.9, {0, 0, 1, 1}, 1, false}, {1, 0.8, {2, 0, 1, 1}, 1, false}}, 2).admission;
  ASSERT_TRUE(pose);
  auto ended = model.Tick(1'000'000'002);
  ASSERT_EQ(ended.results.size(), 1u);
  EXPECT_EQ(ended.results[0].instances[0].reason, "work_budget");
  EXPECT_EQ(ended.results[0].instances[1].reason, "max_posed");
}

Config FixtureTwoMeshConfig()
{
  auto config = FixtureConfig();
  config.mesh_count = 2;
  config.class_mesh = {0, 1, 1};  // class 0 -> mesh 0; classes 1, 2 -> mesh 1
  return config;
}

TEST(ProviderModel, ClassSelectsTheMeshAndAnUnknownClassFailsTheJob)
{
  auto bad = FixtureTwoMeshConfig();
  bad.class_mesh = {0, 2};
  EXPECT_THROW(ProviderModel{bad}, std::invalid_argument);

  ProviderModel model(FixtureTwoMeshConfig());
  model.Accept(FixtureRequest(), 0);
  auto detect = model.ReceiveCapture(FixtureCapture(), 1).admission;
  ASSERT_TRUE(detect);
  Detection first{0, 0.9, {0, 0, 1, 1}, 1, false};
  first.class_id = 2;
  Detection second{1, 0.8, {2, 0, 1, 1}, 1, false};
  second.class_id = 0;
  auto pose = model.ReceiveDetections(detect->processing_stamp_ns, {first, second}, 2).admission;
  ASSERT_TRUE(pose);
  EXPECT_EQ(pose->mesh, 1u);
  EXPECT_EQ(pose->detection->class_id, 2u);
  auto next = model.ReceivePose(pose->processing_stamp_ns, FixturePose(), 3).admission;
  ASSERT_TRUE(next);
  EXPECT_EQ(next->mesh, 0u);

  ProviderModel unknown(FixtureTwoMeshConfig());
  unknown.Accept(FixtureRequest(), 0);
  detect = unknown.ReceiveCapture(FixtureCapture(), 1).admission;
  ASSERT_TRUE(detect);
  first.class_id = 3;
  auto failed = unknown.ReceiveDetections(detect->processing_stamp_ns, {first}, 2);
  ASSERT_EQ(failed.results.size(), 1u);
  EXPECT_EQ(failed.results[0].outcome, Outcome::Failed);
  EXPECT_EQ(failed.results[0].reason, FailureReason::kInvalidNativeDetection);
}

TEST(SequencerPosePair, CancelledFlipCompletionReleasesHeldMeshWithoutPublishingOldResult)
{
  ProviderModel model(FixtureTwoMeshConfig());
  PosePairHandoff<std::optional<int>, std::optional<int>> pair;
  std::vector<std::uint8_t> painted_mask(8), worker_mask(8);
  Box painted_box{}, worker_box{};
  model.Accept(FixtureRequest("old"), 0);
  auto detect = model.ReceiveCapture(FixtureCapture(), 1).admission;
  ASSERT_TRUE(detect);
  Detection part{0, 0.9, {0, 0, 1, 1}, 1, false};
  part.class_id = 1;
  auto old_pose = model.ReceiveDetections(detect->processing_stamp_ns, {part}, 2).admission;
  ASSERT_TRUE(old_pose);
  ASSERT_TRUE(model.ConfirmAdmission(old_pose->processing_stamp_ns, 3).accepted);
  pair.SetPose(1);
  pair.SetMatrix(2);
  ASSERT_TRUE(pair.TakePair());
  pair.BeginCheck(painted_mask, worker_mask, painted_box, worker_box);
  ASSERT_EQ(model.Cancel(4).results.size(), 1u);
  pair.ClearPair();

  model.Accept(FixtureRequest("new"), 5);
  detect = model.ReceiveCapture(FixtureCapture(), 6).admission;
  ASSERT_TRUE(detect);
  // Mesh 1 still holds the cancelled frame: the estimate is held, not sent.
  auto held = model.ReceiveDetections(detect->processing_stamp_ns, {part}, 7);
  EXPECT_FALSE(held.admission);
  EXPECT_TRUE(held.results.empty());
  // An unrelated stale output frees nothing.
  EXPECT_FALSE(model.DiscardNativeOutput(8, 999).admission);
  // The sequencer discards a late GPU answer by stamp, including GPU failure.
  // The cancelled frame frees the node without feedback or a result.
  EXPECT_FALSE(pair.FinishCheck(old_pose->processing_stamp_ns, model.awaited_stamp()));
  auto released = model.DiscardNativeOutput(9, old_pose->processing_stamp_ns);
  ASSERT_TRUE(released.admission);
  EXPECT_TRUE(released.feedback.empty());
  EXPECT_TRUE(released.results.empty());
  EXPECT_EQ(released.admission->mesh, 1u);
  const auto current_stamp = released.admission->processing_stamp_ns;
  EXPECT_NE(current_stamp, old_pose->processing_stamp_ns);
  ASSERT_TRUE(model.ConfirmAdmission(current_stamp, 10).accepted);
  const auto duplicate = model.DiscardNativeOutput(11, old_pose->processing_stamp_ns);
  EXPECT_FALSE(duplicate.admission);
  EXPECT_TRUE(duplicate.feedback.empty());
  EXPECT_TRUE(duplicate.results.empty());
  EXPECT_EQ(model.awaited_stamp(), current_stamp);
  pair.SetPose(3);
  pair.SetMatrix(4);
  ASSERT_TRUE(pair.TakePair());
  pair.BeginCheck(painted_mask, worker_mask, painted_box, worker_box);
  EXPECT_TRUE(pair.FinishCheck(current_stamp, model.awaited_stamp()));
  auto done = model.ReceivePose(current_stamp, FixturePose(), 12, 0.9);
  ASSERT_EQ(done.results.size(), 1u);
  EXPECT_EQ(done.results[0].request_id, "new");
  EXPECT_EQ(done.results[0].outcome, Outcome::Complete);
  ASSERT_EQ(done.results[0].instances.size(), 1u);
  EXPECT_EQ(done.results[0].instances[0].status, InstanceStatus::Posed);
  EXPECT_FLOAT_EQ(done.results[0].instances[0].pose.score, 0.9f);
}

TEST(SequencerPosePair, AReplacementPairWaitsWhileThePreviousCheckOwnsItsInputs)
{
  PosePairHandoff<std::optional<int>, std::optional<int>> pair;
  std::vector<std::uint8_t> painted_mask{255, 0}, worker_mask(2);
  Box painted_box{0, 0, 1, 1}, worker_box{};
  pair.SetPose(1);
  pair.SetMatrix(2);
  ASSERT_TRUE(pair.TakePair());
  pair.BeginCheck(painted_mask, worker_mask, painted_box, worker_box);
  pair.ClearPair();

  // A different mesh can return both outputs before the old check settles.
  pair.SetMatrix(4);
  pair.SetPose(3);
  EXPECT_TRUE(pair.has_pose());
  EXPECT_TRUE(pair.has_matrix());
  EXPECT_FALSE(pair.TakePair());
  painted_mask[1] = 255;
  painted_box = {1, 0, 1, 1};
  EXPECT_EQ(worker_mask, (std::vector<std::uint8_t>{255, 0}));
  EXPECT_EQ(worker_box.x, 0.0);
  EXPECT_EQ(worker_box.width, 1.0);
  EXPECT_FALSE(pair.FinishCheck(5, 6));
  const auto current = pair.TakePair();
  ASSERT_TRUE(current);
  EXPECT_EQ(current->first, 3);
  EXPECT_EQ(current->second, 4);
  pair.BeginCheck(painted_mask, worker_mask, painted_box, worker_box);
  EXPECT_EQ(worker_mask, (std::vector<std::uint8_t>{0, 255}));
  EXPECT_EQ(worker_box.x, 1.0);
  EXPECT_TRUE(pair.FinishCheck(6, 6));
  EXPECT_FALSE(pair.TakePair());
}

TEST(ProviderModel, FlipCheckRejectionIsUnposedAndItsFailureFailsTheRequest)
{
  // OD-471 C1.
  ProviderModel model(FixtureConfig());
  model.Accept(FixtureRequest(), 0);
  auto detect = model.ReceiveCapture(FixtureCapture(), 1).admission;
  ASSERT_TRUE(detect);
  auto pose = model.ReceiveDetections(detect->processing_stamp_ns,
      {{0, 0.9, {0, 0, 1, 1}, 1, false}, {1, 0.8, {2, 0, 1, 1}, 1, false}}, 2).admission;
  ASSERT_TRUE(pose);
  ASSERT_TRUE(model.ConfirmAdmission(pose->processing_stamp_ns, 3).accepted);
  auto next = model.ReceivePose(pose->processing_stamp_ns, FixturePose(), 4, 0.3, "pose_rejected");
  ASSERT_TRUE(next.admission);
  ASSERT_TRUE(model.ConfirmAdmission(next.admission->processing_stamp_ns, 5).accepted);
  auto failed = model.FailJob(FailureReason::kGpuFailure, 6);
  ASSERT_EQ(failed.results.size(), 1u);
  const auto & result = failed.results[0];
  EXPECT_EQ(result.outcome, Outcome::Failed);
  EXPECT_EQ(result.reason, FailureReason::kGpuFailure);
  EXPECT_EQ(result.instances[0].status, InstanceStatus::Failed);
  EXPECT_EQ(result.instances[0].reason, "pose_rejected");
  EXPECT_FLOAT_EQ(result.instances[0].pose.score, 0.3f);
  // The node whose output arrived is free: the next job is not held.
  model.Accept(FixtureRequest("after"), 7);
  detect = model.ReceiveCapture(FixtureCapture(), 8).admission;
  ASSERT_TRUE(detect);
  EXPECT_TRUE(model.ReceiveDetections(detect->processing_stamp_ns,
      {{0, 0.9, {0, 0, 1, 1}, 1, false}}, 9).admission);
}

TEST(ProviderGeometry, PaintMaskClearsThePreviousRectangle)
{
  std::vector<std::uint8_t> full(4 * 2, 0);
  InstanceMask first{0, 0, 2, 1, {255, 0}};
  const auto painted = PaintMask(first, 4, 2, {}, full);
  EXPECT_EQ(full, (std::vector<std::uint8_t>{255, 0, 0, 0, 0, 0, 0, 0}));
  InstanceMask second{2, 1, 2, 1, {255, 255}};
  PaintMask(second, 4, 2, painted, full);
  EXPECT_EQ(full, (std::vector<std::uint8_t>{0, 0, 0, 0, 0, 0, 255, 255}));
  InstanceMask outside{3, 1, 2, 1, {255, 255}};
  EXPECT_THROW(PaintMask(outside, 4, 2, {}, full), std::invalid_argument);
}

TEST(ProviderModel, SettlingCanSpanSeveralCameraFreshnessWindows)
{
  auto config = FixtureConfig();
  config.capture_wait_ns = 100;
  config.settle_frames = 2;
  ProviderModel model(config);
  ASSERT_TRUE(model.Accept(FixtureRequest(), 10).accepted);
  EXPECT_EQ(model.next_deadline(), 110);
  for (const Nanoseconds arrival : {80, 150}) {
    auto skipped = model.ReceiveCapture(FixtureCapture(arrival), arrival);
    EXPECT_TRUE(skipped.results.empty());
    EXPECT_FALSE(skipped.admission);
    EXPECT_EQ(model.next_deadline(), arrival + config.capture_wait_ns);
  }
  auto captured = model.ReceiveCapture(FixtureCapture(220), 220);
  EXPECT_TRUE(captured.results.empty());
  ASSERT_TRUE(captured.admission);
  EXPECT_EQ(captured.admission->capture->arrival_ns, 220);
  EXPECT_FALSE(model.next_deadline());
}

TEST(ProviderModel, AStreamStallWhileSettlingStartsAtTheLastValidFrame)
{
  auto config = FixtureConfig();
  config.capture_wait_ns = 100;
  config.settle_frames = 2;
  ProviderModel model(config);
  ASSERT_TRUE(model.Accept(FixtureRequest(), 10).accepted);
  EXPECT_FALSE(model.ReceiveCapture(FixtureCapture(80), 80).admission);
  auto malformed = FixtureCapture(120);
  malformed.frame_id.clear();
  EXPECT_THROW(model.ReceiveCapture(std::move(malformed), 120), std::invalid_argument);
  EXPECT_EQ(model.next_deadline(), 180);
  EXPECT_TRUE(model.Tick(179).results.empty());
  auto expired = model.Tick(180);
  ASSERT_EQ(expired.results.size(), 1u);
  EXPECT_EQ(expired.results[0].reason, FailureReason::kNoFreshCapture);
  EXPECT_FALSE(model.busy());
}

TEST(ProviderModel, NoFreshCaptureSettlesAtTheConfiguredCameraFreshnessBound)
{
  for (const auto mode : {CaptureMode::Next, CaptureMode::Latest}) {
    auto config = FixtureConfig();
    config.capture_wait_ns = 100;
    ProviderModel model(config);
    auto request = FixtureRequest();
    request.capture_mode = mode;
    request.max_capture_age_ns = 1;
    ASSERT_TRUE(model.Accept(request, 10).accepted);
    EXPECT_EQ(model.next_deadline(), 110);
    EXPECT_TRUE(model.Tick(109).results.empty());
    // A capture on the deadline cannot prolong the waiting request even
    // when its callback reaches the model before the timer.
    auto expired = model.ReceiveCapture(FixtureCapture(), 110);
    ASSERT_EQ(expired.results.size(), 1u);
    EXPECT_EQ(expired.results.front().outcome, Outcome::Failed);
    EXPECT_EQ(expired.results.front().reason, FailureReason::kNoFreshCapture);
    EXPECT_DOUBLE_EQ(expired.results.front().timing.capture_wait_ms, 0.0001);
    EXPECT_FALSE(expired.admission);
    EXPECT_FALSE(model.busy());
    EXPECT_FALSE(model.next_deadline());
    EXPECT_TRUE(model.Accept(FixtureRequest("next"), 111).accepted);
    EXPECT_TRUE(model.ReceiveCapture(FixtureCapture(), 112).admission);
    EXPECT_FALSE(model.next_deadline());
  }
}

TEST(ProviderModel, LatestEmptyOrStaleBufferCanSelectANewArrival)
{
  for (const bool stale : {false, true}) {
    ProviderModel model(FixtureConfig());
    if (stale) {model.ReceiveCapture(FixtureCapture(1), 0);}
    auto request = FixtureRequest();
    request.capture_mode = CaptureMode::Latest;
    request.max_capture_age_ns = 5;
    auto accepted = model.Accept(request, 10);
    EXPECT_TRUE(accepted.accepted);
    EXPECT_FALSE(accepted.admission);
    auto received = model.ReceiveCapture(FixtureCapture(2), 11);
    ASSERT_TRUE(received.admission);
    EXPECT_EQ(received.admission->capture->source_stamp_ns, 2);
    EXPECT_EQ(received.admission->work, NativeWork::Detect);
  }
}

TEST(ProviderModel, ZeroCapHasNoCountLimitAndDetectionsFeedbackIsFirst)
{
  ProviderModel model(FixtureConfig());
  auto request = FixtureRequest();
  request.max_instances = 0;
  model.Accept(request, 0);
  auto detect = model.ReceiveCapture(FixtureCapture(), 1).admission;
  ASSERT_TRUE(detect);
  auto update = model.ReceiveDetections(detect->processing_stamp_ns,
      {{4, 0.8, {2, 0, 1, 1}, 1, false}, {3, 0.9, {0, 0, 1, 1}, 1, false}}, 2);
  ASSERT_EQ(update.feedback.size(), 1u);
  EXPECT_EQ(update.feedback[0].kind, FeedbackKind::Detections);
  EXPECT_EQ(update.feedback[0].selected_total, 2u);
  ASSERT_TRUE(update.admission);
  EXPECT_EQ(update.admission->detection->index, 3u);
}

TEST(ProviderModel, BoundsReturnedDetectionsAndPosesHighestScoreInReturnedSet)
{
  ProviderModel model(FixtureConfig());
  auto request = FixtureRequest();
  request.observation = 123;
  request.max_instances = 2;
  request.max_posed = 1;
  request.order = Order::RegionCenter;
  ASSERT_TRUE(model.Accept(request, 0).accepted);
  const auto detect = model.ReceiveCapture(FixtureCapture(), 1).admission;
  ASSERT_TRUE(detect);
  auto update = model.ReceiveDetections(detect->processing_stamp_ns,
      {{1, 0.6, {1.5, 0, 1, 1}, 1, false, 10},
        {2, 0.8, {2, 0, 1, 1}, 1, false, 20},
        {3, 0.9, {0, 0, 1, 1}, 1, false, 30},
        {4, 0.5, {0, 0, 1, 1}, 1, false, 40}}, 2);
  // Center ordering controls the return cap, and overlapping classes remain distinct.
  ASSERT_EQ(update.feedback.size(), 1u);
  const auto & observation = update.feedback.front().observation;
  EXPECT_EQ(observation.observation, 123u);
  EXPECT_EQ(observation.detections_total, 4u);
  ASSERT_EQ(observation.detections.size(), 2u);
  EXPECT_EQ(observation.detections[0].class_id, 10u);
  EXPECT_EQ(observation.detections[1].class_id, 20u);
  ASSERT_TRUE(update.admission);
  EXPECT_EQ(update.admission->detection->index, 2u);
  auto completed = model.ReceivePose(update.admission->processing_stamp_ns, FixturePose(), 3);
  ASSERT_EQ(completed.results.size(), 1u);
  const auto & result = completed.results.front();
  EXPECT_EQ(result.observation, 123u);
  EXPECT_EQ(result.outcome, Outcome::Complete);
  ASSERT_EQ(result.instances.size(), 2u);
  EXPECT_EQ(result.instances[0].status, InstanceStatus::NotAttempted);
  EXPECT_EQ(result.instances[0].class_id, 10u);
  EXPECT_EQ(result.instances[0].reason, "max_posed");
  EXPECT_EQ(result.instances[1].status, InstanceStatus::Posed);
  EXPECT_EQ(result.instances[1].class_id, 20u);
}

TEST(ProviderModel, ZeroBudgetHasNoWorkDeadlineAndRemainsPreemptibleAndCancellable)
{
  ProviderModel model(FixtureConfig());
  auto request = FixtureRequest();
  request.work_budget_ns = 0;
  ASSERT_TRUE(model.Accept(request, 0).accepted);
  EXPECT_EQ(model.next_deadline(), FixtureConfig().capture_wait_ns);
  constexpr Nanoseconds late = 30'000'000'000;
  EXPECT_TRUE(model.Tick(late).results.empty());
  const auto detect = model.ReceiveCapture(FixtureCapture(), late).admission;
  ASSERT_TRUE(detect);
  EXPECT_FALSE(model.next_deadline());
  EXPECT_TRUE(model.Tick(2 * late).results.empty());
  const auto pose = model.ReceiveDetections(detect->processing_stamp_ns,
      {{0, 1, {0, 0, 1, 1}, 1, false}}, 2 * late).admission;
  ASSERT_TRUE(pose);
  EXPECT_TRUE(model.ConfirmAdmission(pose->processing_stamp_ns, 3 * late).results.empty());
  EXPECT_EQ(model.CheckAcceptance(request, 3 * late), std::optional<std::string>{"busy"});
  request.preempt = true;
  auto replacement = model.Accept(request, 3 * late);
  ASSERT_TRUE(replacement.accepted);
  ASSERT_EQ(replacement.results.size(), 1u);
  EXPECT_EQ(replacement.results.front().outcome, Outcome::Cancelled);
  EXPECT_DOUBLE_EQ(replacement.results.front().timing.grace_ms, 0.0);
  auto cancelled = model.Cancel(3 * late + 1);
  ASSERT_EQ(cancelled.results.size(), 1u);
  EXPECT_EQ(cancelled.results.front().outcome, Outcome::Cancelled);
}

TEST(ProviderModel, PositiveSubsecondBudgetSetsDeadline)
{
  ProviderModel model(FixtureConfig());
  auto request = FixtureRequest();
  request.work_budget_ns = 100'000'000;
  ASSERT_TRUE(model.Accept(request, 0).accepted);
  EXPECT_EQ(model.next_deadline(), FixtureConfig().capture_wait_ns);
  constexpr Nanoseconds late = 30'000'000'000;
  EXPECT_TRUE(model.Tick(late).results.empty());
  const auto detect = model.ReceiveCapture(FixtureCapture(), late).admission;
  ASSERT_TRUE(detect);
  EXPECT_TRUE(model.Tick(2 * late).results.empty());
  const auto posing = model.ReceiveDetections(detect->processing_stamp_ns,
      {{0, 1, {0, 0, 1, 1}, 1, false}}, 2 * late);
  ASSERT_TRUE(posing.admission);
  const auto cutoff = 2 * late + request.work_budget_ns;
  EXPECT_EQ(model.next_deadline(), cutoff);
  EXPECT_TRUE(model.Tick(cutoff - 1).results.empty());
  auto expired = model.Tick(cutoff);
  ASSERT_EQ(expired.results.size(), 1u);
  EXPECT_EQ(expired.results.front().outcome, Outcome::Partial);
  EXPECT_EQ(expired.results.front().reason, FailureReason::kBudgetExhausted);
}

TEST(ProviderModel, MalformedDetectorOutputIsFailureNotAuthoritativeEmpty)
{
  ProviderModel model(FixtureConfig());
  model.Accept(FixtureRequest(), 0);
  auto detect = model.ReceiveCapture(FixtureCapture(), 1).admission;
  ASSERT_TRUE(detect);
  auto failed = model.ReceiveDetections(detect->processing_stamp_ns,
      {{0, std::numeric_limits<double>::quiet_NaN(), {0, 0, 1, 1}, 1, false}}, 2);
  ASSERT_EQ(failed.results.size(), 1u);
  EXPECT_EQ(failed.results[0].outcome, Outcome::Failed);
  EXPECT_EQ(failed.results[0].reason, FailureReason::kInvalidNativeDetection);
  EXPECT_FALSE(failed.admission);
}

TEST(ProviderModel, ExactLongUptimeAndDeadlineOverflow)
{
  ProviderModel model(FixtureConfig());
  constexpr auto uptime = Nanoseconds(31) * 365 * 24 * 60 * 60 * 1'000'000'000;
  EXPECT_TRUE(model.Accept(FixtureBestEffort(), uptime).accepted);
  auto detect = model.ReceiveCapture(FixtureCapture(), uptime + 1).admission;
  ASSERT_TRUE(detect);
  ASSERT_TRUE(model.ReceiveDetections(detect->processing_stamp_ns,
      {{0, 1, {0, 0, 1, 1}, 1, false}}, uptime + 2).admission);
  EXPECT_TRUE(model.Tick(uptime + 1'000'000'001).results.empty());
  EXPECT_EQ(model.Tick(uptime + 1'000'000'002).results.size(), 1u);
  EXPECT_THROW(model.Accept(FixtureBestEffort(), std::numeric_limits<Nanoseconds>::max() - 10),
    std::invalid_argument);
}

TEST(ProviderModel, ProcessingStampExhaustionNeverWraps)
{
  constexpr auto max_stamp = Nanoseconds(std::numeric_limits<std::int32_t>::max()) *
    1'000'000'000 + 999'999'999;
  ProviderModel model(FixtureConfig(), max_stamp);
  model.Accept(FixtureRequest(), 0);
  auto admission = model.ReceiveCapture(FixtureCapture(), 1).admission;
  ASSERT_TRUE(admission);
  EXPECT_EQ(admission->processing_stamp_ns, max_stamp);
  model.Cancel(2);
  model.Accept(FixtureRequest(), 3);
  EXPECT_THROW(model.ReceiveCapture(FixtureCapture(), 4), std::overflow_error);
}

TEST(ProviderGeometry, SourceLetterboxMaskAndWholeVersusCentre)
{
  const auto box = SourceBox({100, 140, 10, 10}, 1280, 720);
  const auto scaled = SourceBox({50, 70, 5, 5}, 1280, 720, 320);
  EXPECT_EQ(scaled.x, box.x);
  EXPECT_EQ(scaled.y, box.y);
  EXPECT_EQ(scaled.width, box.width);
  EXPECT_EQ(scaled.height, box.height);
  EXPECT_DOUBLE_EQ(box.x, 200);
  EXPECT_DOUBLE_EQ(box.y, 0);
  EXPECT_DOUBLE_EQ(box.width, 20);
  EXPECT_DOUBLE_EQ(box.height, 20);
  const auto mask = Mask({-1, 0, 3, 1}, 4, 2, 0);
  EXPECT_EQ(mask, (std::vector<std::uint8_t>{255, 255, 0, 0, 0, 0, 0, 0}));
  auto capture = FixtureCapture();
  Detection detection{0, 1, {0, 0, 3, 1}, 1, false};
  Region region;
  region.kind = RegionKind::SpaceBox;
  region.frame_id = capture.frame_id;
  region.minimum = {1, -1, 0};
  region.maximum = {2, 1, 2};
  EXPECT_FALSE(InsideRegion(detection, capture, region, RegionMembership::Whole));
  EXPECT_TRUE(InsideRegion(detection, capture, region, RegionMembership::Centre));
  auto empty = std::make_shared<std::vector<std::uint8_t>>(capture.depth.data->size(), 0);
  capture.depth.data = empty;
  EXPECT_FALSE(InsideRegion(detection, capture, region, RegionMembership::Whole));
  EXPECT_FALSE(InsideRegion(detection, capture, region, RegionMembership::Centre));
}

TEST(ProviderGeometry, NonfinitePrincipalPointCannotPassRegionMembership)
{
  auto capture = FixtureCapture();
  capture.intrinsics[2] = std::numeric_limits<double>::quiet_NaN();
  ProviderModel model(FixtureConfig());
  EXPECT_THROW(model.ReceiveCapture(capture, 0), std::invalid_argument);
  Region region;
  region.kind = RegionKind::SpaceBox;
  region.frame_id = capture.frame_id;
  region.minimum = {-10, -10, -10};
  region.maximum = {10, 10, 10};
  Detection detection{0, 1, {0, 0, 1, 1}, 1, false};
  EXPECT_THROW(InsideRegion(detection, capture, region, RegionMembership::Whole),
    std::invalid_argument);
  EXPECT_THROW(InsideRegion(detection, capture, region, RegionMembership::Centre),
    std::invalid_argument);
}

TEST(ProviderWarmOperations, MissingDepthAndAppearanceChangesNeverReuse)
{
  const GateLimits fixture_limits{0.01, 0.0, 0.5, 0.1, 0.1, 0.0, 0.5};
  Crop prior{{1, 1}, {{{0.5f, 0.5f, 0.5f}}, {{0.5f, 0.5f, 0.5f}}}};
  EXPECT_EQ(CompareCrops(prior, prior, fixture_limits), Change::Unchanged);
  auto colour_flip = prior;
  colour_flip.colour[0][0] = 1;
  colour_flip.colour[1][0] = 1;
  EXPECT_EQ(CompareCrops(colour_flip, prior, fixture_limits), Change::Large);
  auto missing = prior;
  missing.depth = {0, std::numeric_limits<float>::quiet_NaN()};
  EXPECT_EQ(CompareCrops(missing, prior, fixture_limits), Change::NoComparablePixels);
  auto nudge = prior;
  nudge.depth[0] += 0.02f;
  EXPECT_EQ(CompareCrops(nudge, prior, fixture_limits), Change::Small);
}

TEST(ProviderWarmOperations, MatchingIsOneToOneAndRefineChecksOwnPriorSymmetry)
{
  Prior prior;
  prior.box = {0, 0, 1, 1};
  prior.pose = FixturePose();
  prior.class_id = 7;
  const auto matches = MatchPriors(
      {{0, 1, prior.box, 1, true, 6}, {1, 1, prior.box, 1, true, 7},
        {2, 1, prior.box, 1, true, 7}}, {prior}, MatchLimits{0.8, 1, 0.1});
  ASSERT_EQ(matches.size(), 3u);
  EXPECT_FALSE(matches[0]);
  EXPECT_EQ(matches[1], 0u);
  EXPECT_FALSE(matches[2]);
  RefinementLimits fixture_limits{0.01, 0.1, {true, false, false}, {}};
  auto refined = prior.pose;
  refined.orientation = {1, 0, 0, 0};
  EXPECT_TRUE(AcceptRefinement(refined, prior.pose, fixture_limits));
  fixture_limits.continuous_symmetry_axes = {};
  EXPECT_FALSE(AcceptRefinement(refined, prior.pose, fixture_limits));
  refined = prior.pose;
  refined.position[0] = 0.02;
  EXPECT_FALSE(AcceptRefinement(refined, prior.pose, fixture_limits));
}

TEST(ProviderWarmRoutes, RejectedRefinementStartsFullWithNewStampBeforeNextInstance)
{
  ProviderModel model(FixtureWarmConfig());
  auto request = FixtureRequest();
  request.reuse_policy = ReusePolicy::Refine;
  auto first = FixtureOnePose(model, request, 0);
  ASSERT_EQ(first.results.size(), 1u);
  EXPECT_EQ(first.results[0].instances[0].method, Method::Estimated);
  model.Accept(request, 10);
  auto detect = model.ReceiveCapture(FixtureCapture(), 11).admission;
  ASSERT_TRUE(detect);
  auto refined = model.ReceiveDetections(detect->processing_stamp_ns,
      {{0, 1, {0, 0, 1, 1}, 1, false}}, 12).admission;
  ASSERT_TRUE(refined);
  EXPECT_EQ(refined->work, NativeWork::Refine);
  ASSERT_TRUE(refined->seed);
  EXPECT_EQ(refined->seed->position, FixturePose().position);
  auto rejected = FixturePose();
  rejected.position[0] = 1;
  auto fallback = model.ReceivePose(refined->processing_stamp_ns, rejected, 13);
  ASSERT_TRUE(fallback.admission);
  EXPECT_EQ(fallback.admission->work, NativeWork::Estimate);
  EXPECT_FALSE(fallback.admission->seed);
  EXPECT_NE(fallback.admission->processing_stamp_ns, refined->processing_stamp_ns);
  auto result = model.ReceivePose(fallback.admission->processing_stamp_ns, FixturePose(), 14);
  ASSERT_EQ(result.results.size(), 1u);
  EXPECT_EQ(result.results[0].instances[0].status, InstanceStatus::Posed);
  EXPECT_EQ(result.results[0].instances[0].method, Method::Estimated);
  EXPECT_TRUE(result.results[0].instances[0].reason.empty());
}

// OD-477 N1: the warm settings carry one refinement limit per mesh (its
// symmetries); a prior refines only a detection of its own mesh, and with
// that mesh's limits.
TEST(ProviderWarmRoutes, APriorRefinesOnlyItsOwnMeshWithThatMeshsLimits)
{
  auto config = FixtureWarmConfig();
  config.mesh_count = 2;
  config.class_mesh = {0, 1};
  EXPECT_THROW(ProviderModel{config}, std::invalid_argument);  // one limit for two meshes
  // Mesh 1 accepts no rotation off its prior at all, mesh 0 is symmetric about x.
  config.warm->refinement = {RefinementLimits{0.05, 0.2, {true, false, false}, {}},
    RefinementLimits{0.05, 0.0, {false, false, false}, {}}};
  auto request = FixtureRequest();
  request.reuse_policy = ReusePolicy::Refine;

  // A prior of mesh 0 (class 0) at the box; then a class-1 detection there.
  ProviderModel other(config);
  ASSERT_EQ(FixtureOnePose(other, request, 0).results.size(), 1u);
  other.Accept(request, 10);
  auto detect = other.ReceiveCapture(FixtureCapture(), 11).admission;
  ASSERT_TRUE(detect);
  Detection detection{0, 1, {0, 0, 1, 1}, 1, false};
  detection.class_id = 1;
  auto estimate = other.ReceiveDetections(detect->processing_stamp_ns, {detection}, 12).admission;
  ASSERT_TRUE(estimate);
  EXPECT_EQ(estimate->work, NativeWork::Estimate);
  EXPECT_EQ(estimate->mesh, 1u);

  // A prior of mesh 1, refined by mesh 1's node; a rotation about x (mesh 0's
  // symmetry axis) is outside mesh 1's limits, so the instance gets a full estimate.
  ProviderModel same(config);
  same.Accept(request, 0);
  detect = same.ReceiveCapture(FixtureCapture(), 1).admission;
  ASSERT_TRUE(detect);
  auto first = same.ReceiveDetections(detect->processing_stamp_ns, {detection}, 2).admission;
  ASSERT_TRUE(first);
  ASSERT_EQ(same.ReceivePose(first->processing_stamp_ns, FixturePose(), 3).results.size(), 1u);
  same.Accept(request, 10);
  detect = same.ReceiveCapture(FixtureCapture(), 11).admission;
  ASSERT_TRUE(detect);
  auto refined = same.ReceiveDetections(detect->processing_stamp_ns, {detection}, 12).admission;
  ASSERT_TRUE(refined);
  EXPECT_EQ(refined->work, NativeWork::Refine);
  EXPECT_EQ(refined->mesh, 1u);
  auto turned = FixturePose();
  turned.orientation = {std::sin(0.25), 0, 0, std::cos(0.25)};  // 0.5 rad about x
  auto fallback = same.ReceivePose(refined->processing_stamp_ns, turned, 13);
  ASSERT_TRUE(fallback.admission);
  EXPECT_EQ(fallback.admission->work, NativeWork::Estimate);
}

TEST(ProviderWarmRoutes, AgeOffUsesExecutionIdentityAndMissingIdentityUsesSession)
{
  auto config = FixtureWarmConfig();
  config.warm->prior_age_enabled = false;
  ProviderModel model(config);
  auto request = FixtureRequest();
  request.reuse_policy = ReusePolicy::Refine;
  request.execution_id = "run-A";
  ASSERT_EQ(FixtureOnePose(model, request, 0).results.size(), 1u);
  auto within_execution = FixtureOnePose(model, request, 100'000'000'000);
  ASSERT_EQ(within_execution.results.size(), 1u);
  EXPECT_EQ(within_execution.results[0].instances[0].method, Method::Refined);
  request.execution_id = "run-B";
  auto changed = FixtureOnePose(model, request, 200'000'000'000);
  ASSERT_EQ(changed.results.size(), 1u);
  EXPECT_EQ(changed.results[0].instances[0].method, Method::Estimated);
  request.execution_id.clear();
  auto absent = FixtureOnePose(model, request, 300'000'000'000);
  ASSERT_EQ(absent.results.size(), 1u);
  EXPECT_EQ(absent.results[0].instances[0].method, Method::Estimated);
  auto same_session = FixtureOnePose(model, request, 400'000'000'000);
  ASSERT_EQ(same_session.results.size(), 1u);
  EXPECT_EQ(same_session.results[0].instances[0].method, Method::Refined);
}

TEST(ProviderWarmRoutes, OversizeEntryDoesNotChangeResultAndLruEvictsWholeViewpoint)
{
  auto request = FixtureRequest();
  request.reuse_policy = ReusePolicy::Refine;
  request.viewpoint_id = "A";
  ProviderModel sizing_model(FixtureWarmConfig());
  ASSERT_EQ(FixtureOnePose(sizing_model, request, 0).results.size(), 1u);
  const auto one_entry_bytes = sizing_model.cached_bytes();
  ASSERT_GT(one_entry_bytes, 0u);
  auto config = FixtureWarmConfig();
  config.warm->cache_byte_budget = one_entry_bytes;
  ProviderModel model(config);
  auto result = FixtureOnePose(model, request, 0);
  ASSERT_EQ(result.results.size(), 1u);
  EXPECT_EQ(result.results[0].outcome, Outcome::Complete);
  EXPECT_EQ(model.cached_bytes(), one_entry_bytes);
  request.viewpoint_id = "B";
  ASSERT_EQ(FixtureOnePose(model, request, 10).results.size(), 1u);
  EXPECT_LE(model.cached_bytes(), one_entry_bytes);
  request.viewpoint_id = "A";
  auto evicted = FixtureOnePose(model, request, 20);
  ASSERT_EQ(evicted.results.size(), 1u);
  EXPECT_EQ(evicted.results[0].instances[0].method, Method::Estimated);
  config.warm->cache_byte_budget = 0;
  ProviderModel no_fit(config);
  auto uncached = FixtureOnePose(no_fit, request, 0);
  ASSERT_EQ(uncached.results.size(), 1u);
  EXPECT_EQ(uncached.results[0].outcome, Outcome::Complete);
  EXPECT_EQ(no_fit.cached_bytes(), 0u);
  auto again = FixtureOnePose(no_fit, request, 10);
  ASSERT_EQ(again.results.size(), 1u);
  EXPECT_EQ(again.results[0].instances[0].method, Method::Estimated);
}

TEST(ProviderWarmRoutes, CurrentFrameEpochResetDropsPriorsAndReuseCountForcesFull)
{
  auto config = FixtureWarmConfig();
  config.warm->max_reuse = 1;
  ProviderModel model(config);
  auto request = FixtureRequest();
  request.reuse_policy = ReusePolicy::Refine;
  ASSERT_EQ(FixtureOnePose(model, request, 0).results.size(), 1u);
  auto reused = FixtureOnePose(model, request, 10);
  ASSERT_EQ(reused.results.size(), 1u);
  EXPECT_EQ(reused.results[0].instances[0].method, Method::Refined);
  auto refresh = FixtureOnePose(model, request, 20);
  ASSERT_EQ(refresh.results.size(), 1u);
  EXPECT_EQ(refresh.results[0].instances[0].method, Method::Estimated);
  model.ReceiveCapture(FixtureCapture(0), 30);
  EXPECT_EQ(model.cached_bytes(), 0u);
}

TEST(ProviderWarmRoutes, CpuGateWorkCannotAdmitNativeWorkAfterDeadline)
{
  Nanoseconds clock = 0;
  ProviderModel model(FixtureWarmConfig(), 1, [&] {return clock;});
  model.Accept(FixtureBestEffort(), 0);
  auto detect = model.ReceiveCapture(FixtureCapture(), 1).admission;
  ASSERT_TRUE(detect);
  clock = 1'000'000'002;
  auto result = model.ReceiveDetections(detect->processing_stamp_ns,
      {{0, 1, {0, 0, 1, 1}, 1, false}}, 2);
  EXPECT_FALSE(result.admission);
  ASSERT_EQ(result.results.size(), 1u);
  EXPECT_EQ(result.results[0].outcome, Outcome::Partial);
  EXPECT_EQ(result.results[0].instances[0].status, InstanceStatus::NotAttempted);
}

TEST(ProviderWarmRoutes, PriorAgeUsesFreshClockAtEligibilityAndAdmission)
{
  for (const auto policy : {ReusePolicy::Refine, ReusePolicy::ReuseAndRefine}) {
    auto config = FixtureWarmConfig();
    Nanoseconds clock = 3;
    ProviderModel model(config, 1, [&] {return clock;});
    auto request = FixtureRequest();
    request.reuse_policy = policy;
    ASSERT_EQ(FixtureOnePose(model, request, 0).results.size(), 1u);
    model.Accept(request, 29'998'000'000);
    auto detect = model.ReceiveCapture(FixtureCapture(), 29'998'000'001).admission;
    ASSERT_TRUE(detect);
    clock = 30'001'000'000;
    auto next = model.ReceiveDetections(detect->processing_stamp_ns,
        {{0, 1, {0, 0, 1, 1}, 1, false}}, 29'999'000'000);
    ASSERT_TRUE(next.admission);
    EXPECT_EQ(next.admission->work, NativeWork::Estimate);
    EXPECT_EQ(next.feedback.size(), 1u);
  }
}

TEST(ProviderWarmRoutes, EnabledAgeAcceptsExactBoundaryAndRejectsBeyond)
{
  for (const Nanoseconds extra : {Nanoseconds(0), Nanoseconds(1)}) {
    ProviderModel model(FixtureWarmConfig());
    auto request = FixtureRequest();
    request.reuse_policy = ReusePolicy::Refine;
    ASSERT_EQ(FixtureOnePose(model, request, 0).results.size(), 1u);
    const auto detection_time = Nanoseconds(30'000'000'001) + extra;
    model.Accept(request, detection_time - 2);
    auto detect = model.ReceiveCapture(FixtureCapture(), detection_time - 1).admission;
    ASSERT_TRUE(detect);
    auto next = model.ReceiveDetections(detect->processing_stamp_ns,
        {{0, 1, {0, 0, 1, 1}, 1, false}}, detection_time);
    ASSERT_TRUE(next.admission);
    EXPECT_EQ(next.admission->work, extra ? NativeWork::Estimate : NativeWork::Refine);
  }
}

TEST(ProviderWarmRoutes, ReusedFeedbackPrecedesFullButAuthoritativeOrderIsPreserved)
{
  ProviderModel model(FixtureWarmConfig());
  auto request = FixtureRequest();
  request.reuse_policy = ReusePolicy::ReuseAndRefine;
  const std::vector<Detection> detections{
    {0, 0.9, {0, 0, 1, 1}, 1, false}, {1, 0.8, {2, 0, 1, 1}, 1, false}};
  model.Accept(request, 0);
  auto detect = model.ReceiveCapture(FixtureCapture(), 1).admission;
  ASSERT_TRUE(detect);
  auto first_pose = model.ReceiveDetections(detect->processing_stamp_ns, detections, 2).admission;
  ASSERT_TRUE(first_pose);
  auto second_pose = model.ReceivePose(first_pose->processing_stamp_ns, FixturePose(), 3).admission;
  ASSERT_TRUE(second_pose);
  ASSERT_EQ(model.ReceivePose(second_pose->processing_stamp_ns, FixturePose(), 4, 0.75).results.size(), 1u);
  model.Accept(request, 10);
  auto capture = FixtureCapture();
  auto rgb = std::make_shared<std::vector<std::uint8_t>>(*capture.rgb.data);
  (*rgb)[0] = 255;
  capture.rgb.data = rgb;
  detect = model.ReceiveCapture(capture, 11).admission;
  ASSERT_TRUE(detect);
  auto update = model.ReceiveDetections(detect->processing_stamp_ns, detections, 12);
  ASSERT_EQ(update.feedback.size(), 2u);
  EXPECT_EQ(update.feedback[0].kind, FeedbackKind::Detections);
  ASSERT_TRUE(update.feedback[1].instance);
  EXPECT_EQ(update.feedback[1].instance->index, 1u);
  EXPECT_EQ(update.feedback[1].instance->method, Method::Reused);
  EXPECT_FLOAT_EQ(update.feedback[1].instance->pose.score, 0.75f);
  ASSERT_TRUE(update.admission);
  EXPECT_EQ(update.admission->detection->index, 0u);
  EXPECT_EQ(update.admission->work, NativeWork::Estimate);
  auto result = model.ReceivePose(update.admission->processing_stamp_ns, FixturePose(), 13);
  ASSERT_EQ(result.results.size(), 1u);
  EXPECT_EQ(result.results[0].instances[0].index, 0u);
  EXPECT_EQ(result.results[0].instances[1].index, 1u);
}

TEST(ProviderWarmRoutes, ReuseRefreshesDetectorConfidenceButKeepsAnExplicitZeroFlipScore)
{
  for (const auto flip_score : {std::optional<double>{}, std::optional<double>{0.0}}) {
    ProviderModel model(FixtureWarmConfig());
    auto request = FixtureRequest();
    request.reuse_policy = ReusePolicy::ReuseAndRefine;
    ASSERT_TRUE(model.Accept(request, 0).accepted);
    auto detect = model.ReceiveCapture(FixtureCapture(), 1).admission;
    ASSERT_TRUE(detect);
    Detection part{0, 0.95, {0, 0, 1, 1}, 1, false};
    auto estimate = model.ReceiveDetections(detect->processing_stamp_ns, {part}, 2).admission;
    ASSERT_TRUE(estimate);
    auto first = model.ReceivePose(estimate->processing_stamp_ns, FixturePose(), 3, flip_score);
    ASSERT_EQ(first.results.size(), 1u);
    ASSERT_EQ(first.results[0].instances.size(), 1u);
    EXPECT_FLOAT_EQ(first.results[0].instances[0].pose.score, flip_score ? 0.0f : 0.95f);

    ASSERT_TRUE(model.Accept(request, 10).accepted);
    detect = model.ReceiveCapture(FixtureCapture(), 11).admission;
    ASSERT_TRUE(detect);
    part.score = 0.25;
    auto reused = model.ReceiveDetections(detect->processing_stamp_ns, {part}, 12);
    EXPECT_FALSE(reused.admission);
    ASSERT_EQ(reused.results.size(), 1u);
    ASSERT_EQ(reused.results[0].instances.size(), 1u);
    const auto & instance = reused.results[0].instances[0];
    EXPECT_EQ(instance.method, Method::Reused);
    EXPECT_FLOAT_EQ(instance.pose.score, flip_score ? 0.0f : 0.25f);
    ASSERT_EQ(reused.feedback.size(), 2u);
    ASSERT_TRUE(reused.feedback[1].instance);
    EXPECT_FLOAT_EQ(reused.feedback[1].instance->pose.score, instance.pose.score);
  }
}

TEST(ProviderWarmRoutes, RefinementAnsweredAfterTheBudgetIsNotPosed)
{
  ProviderModel model(FixtureWarmConfig());
  auto request = FixtureBestEffort();
  request.reuse_policy = ReusePolicy::Refine;
  ASSERT_EQ(FixtureOnePose(model, request, 0).results.size(), 1u);
  model.Accept(request, 10);
  auto detect = model.ReceiveCapture(FixtureCapture(), 11).admission;
  ASSERT_TRUE(detect);
  auto refine = model.ReceiveDetections(detect->processing_stamp_ns,
      {{0, 1, {0, 0, 1, 1}, 1, false}}, 12).admission;
  ASSERT_TRUE(refine);
  auto rejected = FixturePose();
  rejected.position[0] = 1;
  // The budget (from the detections at 12) ends first; the late output is stale.
  auto result = model.ReceivePose(refine->processing_stamp_ns, rejected, 1'000'000'012);
  EXPECT_FALSE(result.admission);
  ASSERT_EQ(result.results.size(), 1u);
  EXPECT_EQ(result.results[0].outcome, Outcome::Partial);
  EXPECT_EQ(result.results[0].instances[0].status, InstanceStatus::NotAttempted);
  EXPECT_EQ(result.results[0].instances[0].reason, "work_budget");
}

TEST(ProviderWarmRoutes, CacheInvalidationReleasesOuterCapacityThenRefillsWithinBudget)
{
  auto config = FixtureWarmConfig();
  config.warm->prior_age_enabled = false;
  auto request = FixtureRequest();
  request.reuse_policy = ReusePolicy::Refine;
  request.execution_id = "execution-A";
  ProviderModel sizing_model(config);
  for (std::uint32_t i = 0; i < 5; ++i) {
    request.viewpoint_id = std::to_string(i);
    ASSERT_EQ(FixtureOnePose(sizing_model, request, i * 10).results.size(), 1u);
  }
  config.warm->cache_byte_budget = sizing_model.cached_bytes();
  ProviderModel model(config);
  for (std::uint32_t i = 0; i < 5; ++i) {
    request.viewpoint_id = std::to_string(i);
    ASSERT_EQ(FixtureOnePose(model, request, i * 10).results.size(), 1u);
  }
  ASSERT_GT(model.cache_capacity_bytes(), 0u);
  EXPECT_LE(model.cached_bytes(), config.warm->cache_byte_budget);
  EXPECT_EQ(model.cached_bytes(), sizing_model.cached_bytes());
  request.execution_id = "execution-B";
  EXPECT_TRUE(model.Accept(request, 100).accepted);
  EXPECT_EQ(model.cache_capacity_bytes(), 0u);
  EXPECT_EQ(model.cached_bytes(), 0u);
  model.Cancel(101);
  ASSERT_EQ(FixtureOnePose(model, request, 110).results.size(), 1u);
  EXPECT_LE(model.cached_bytes(), config.warm->cache_byte_budget);
  model.ReceiveCapture(FixtureCapture(0), 120);
  EXPECT_EQ(model.cache_capacity_bytes(), 0u);
  EXPECT_EQ(model.cached_bytes(), 0u);
  ASSERT_EQ(FixtureOnePose(model, request, 130).results.size(), 1u);
  EXPECT_LE(model.cached_bytes(), config.warm->cache_byte_budget);
}

TEST(ProviderGeometry, SpaceRegionCenterOrderingUsesMetresNotImageMidpoint)
{
  ProviderModel model(FixtureConfig());
  auto request = FixtureRequest();
  request.order = Order::RegionCenter;
  request.region.kind = RegionKind::SpaceBox;
  request.region.frame_id = "camera_optical";
  request.region.minimum = {-1, -1, 0};
  request.region.maximum = {2, 2, 2};
  request.region_membership = RegionMembership::Centre;
  model.Accept(request, 0);
  auto detect = model.ReceiveCapture(FixtureCapture(), 1).admission;
  ASSERT_TRUE(detect);
  auto update = model.ReceiveDetections(detect->processing_stamp_ns,
      {{0, 0.9, {1, 0, 1, 1}, 1, false}, {1, 0.8, {0, 0, 1, 1}, 1, false}}, 2);
  ASSERT_TRUE(update.admission);
  EXPECT_EQ(update.admission->detection->index, 1u);
}

TEST(ProviderModel, PayloadPreparationCannotPublishAfterWorkCutoff)
{
  for (const Nanoseconds finish : {Nanoseconds(1'000'000'002), Nanoseconds(3'000'000'000)}) {
    ProviderModel model(FixtureConfig());
    model.Accept(FixtureBestEffort(), 0);
    auto admission = model.ReceiveCapture(FixtureCapture(), 1).admission;
    ASSERT_TRUE(admission);
    // Detection has no deadline: the budget covers posing only.
    EXPECT_TRUE(model.ConfirmAdmission(admission->processing_stamp_ns, finish).accepted);
    admission = model.ReceiveDetections(admission->processing_stamp_ns,
        {{0, 1, {0, 0, 1, 1}, 1, false}}, finish + 1).admission;
    ASSERT_TRUE(admission);
    const auto cutoff = finish + 1 + FixtureBestEffort().work_budget_ns;
    auto update = model.ConfirmAdmission(admission->processing_stamp_ns, cutoff);
    EXPECT_FALSE(update.accepted);
    ASSERT_EQ(update.results.size(), 1u);
    EXPECT_EQ(update.results.front().outcome, Outcome::Partial);
    EXPECT_EQ(update.results.front().instances.front().status, InstanceStatus::NotAttempted);
    EXPECT_EQ(update.results.front().instances.front().reason, "work_budget");
    EXPECT_TRUE(model.Accept(FixtureRequest("next"), cutoff + 1).accepted);
  }
}

TEST(ProviderWarmRoutes, PayloadPreparationRechecksRefinementAgeWithNewFullStamp)
{
  ProviderModel model(FixtureWarmConfig());
  auto request = FixtureRequest();
  request.reuse_policy = ReusePolicy::Refine;
  ASSERT_EQ(FixtureOnePose(model, request, 0).results.size(), 1u);
  model.Accept(request, 29'999'999'990);
  auto detect = model.ReceiveCapture(FixtureCapture(), 29'999'999'991).admission;
  ASSERT_TRUE(detect);
  auto refine = model.ReceiveDetections(detect->processing_stamp_ns,
      {{0, 1, {0, 0, 1, 1}, 1, false}}, 29'999'999'992).admission;
  ASSERT_TRUE(refine);
  EXPECT_EQ(refine->work, NativeWork::Refine);
  auto update = model.ConfirmAdmission(refine->processing_stamp_ns, 30'000'000'002);
  EXPECT_FALSE(update.accepted);
  ASSERT_TRUE(update.admission);
  EXPECT_EQ(update.admission->work, NativeWork::Estimate);
  EXPECT_NE(update.admission->processing_stamp_ns, refine->processing_stamp_ns);
  EXPECT_FALSE(model.ConfirmAdmission(refine->processing_stamp_ns, 30'000'000'003).accepted);
  EXPECT_TRUE(model.ConfirmAdmission(update.admission->processing_stamp_ns,
        30'000'000'004).accepted);
}

TEST(ProviderWarmRoutes, LongIdEvictionAndReplacementCountActualSurvivorCapacities)
{
  auto config = FixtureWarmConfig();
  ProviderModel sizing(config);
  auto request = FixtureRequest();
  request.viewpoint_id = std::string(4096, 'L');
  ASSERT_EQ(FixtureOnePose(sizing, request, 0).results.size(), 1u);
  request.viewpoint_id = "short";
  ASSERT_EQ(FixtureOnePose(sizing, request, 10).results.size(), 1u);
  config.warm->cache_byte_budget = sizing.cached_bytes();
  for (bool replace_long : {false, true}) {
    ProviderModel model(config);
    request.viewpoint_id = std::string(4096, 'L');
    ASSERT_EQ(FixtureOnePose(model, request, 0).results.size(), 1u);
    request.viewpoint_id = "short";
    ASSERT_EQ(FixtureOnePose(model, request, 10).results.size(), 1u);
    request.viewpoint_id = replace_long ? std::string(4096, 'L') : "new";
    ASSERT_EQ(FixtureOnePose(model, request, 20).results.size(), 1u);
    EXPECT_LE(model.cached_bytes(), config.warm->cache_byte_budget);
    request.viewpoint_id = "short";
    request.reuse_policy = ReusePolicy::Refine;
    ASSERT_TRUE(model.Accept(request, 30).accepted);
    auto detect = model.ReceiveCapture(FixtureCapture(), 31).admission;
    ASSERT_TRUE(detect);
    auto pose = model.ReceiveDetections(detect->processing_stamp_ns,
        {{0, 1, {0, 0, 1, 1}, 1, false}}, 32).admission;
    ASSERT_TRUE(pose);
    // libstdc++ retains the old long-ID destination heap on SSO assignment.
    // Its actual capacity forces eviction of the short survivor too. The old
    // ledger undercount retained that prior and incorrectly selected REFINE.
    EXPECT_EQ(pose->work, NativeWork::Estimate);
    request.reuse_policy = ReusePolicy::None;
  }
}

TEST(ProviderModel, NativeFaultReportsAttemptedFactWithoutCrossStampFailure)
{
  for (bool publication_started : {false, true}) {
    ProviderModel model(FixtureConfig());
    model.Accept(FixtureRequest(), 0);
    auto detect = model.ReceiveCapture(FixtureCapture(), 1).admission;
    ASSERT_TRUE(detect);
    auto pose = model.ReceiveDetections(detect->processing_stamp_ns,
        {{0, 1, {0, 0, 1, 1}, 1, false}}, 2).admission;
    ASSERT_TRUE(pose);
    EXPECT_TRUE(model.FailNative(detect->processing_stamp_ns, FailureReason::kNone, true,
          3).results.empty());
    auto failed = model.FailNative(pose->processing_stamp_ns,
      FailureReason::kNativePublicationFailed, publication_started, 4);
    ASSERT_EQ(failed.results.size(), 1u);
    EXPECT_EQ(failed.results.front().outcome, Outcome::Partial);
    EXPECT_EQ(failed.results.front().instances.front().status,
      publication_started ? InstanceStatus::Failed : InstanceStatus::NotAttempted);
    EXPECT_TRUE(model.Accept(FixtureRequest("next"), 5).accepted);
  }
}

TEST(ActionAdmission, MissingHandleCannotPreemptOrCreateAnOrphanJob)
{
  ProviderModel model(FixtureConfig());
  PendingGoalAdmission admission(model);
  PendingGoalAdmission::GoalId abandoned{}, current{};
  abandoned[0] = 1;
  current[0] = 2;
  ASSERT_TRUE(model.Accept(FixtureRequest("old"), 0).accepted);
  const auto old_detect = model.ReceiveCapture(FixtureCapture(), 1).admission;
  ASSERT_TRUE(old_detect);
  auto preempting = FixtureRequest("never-got-handle");
  preempting.preempt = true;
  ASSERT_FALSE(admission.Prepare(preempting, abandoned, 2));
  // Simulate the framework's failed response send: no Commit is called.
  // The real old output must still finish OLD, rather than a new orphan job.
  auto old_result = model.ReceiveDetections(old_detect->processing_stamp_ns, {}, 3);
  ASSERT_EQ(old_result.results.size(), 1u);
  EXPECT_EQ(old_result.results.front().request_id, "old");
  EXPECT_EQ(old_result.results.front().outcome, Outcome::ValidEmpty);
  EXPECT_FALSE(model.busy());

  ASSERT_FALSE(admission.Prepare(FixtureRequest("current"), current, 4));
  EXPECT_EQ(admission.Commit(abandoned, 5).rejection, "stale_goal_handle");
  EXPECT_FALSE(model.busy());
  EXPECT_TRUE(admission.Commit(current, 6).accepted);
  const auto detect = model.ReceiveCapture(FixtureCapture(), 7).admission;
  ASSERT_TRUE(detect);
  auto result = model.ReceiveDetections(detect->processing_stamp_ns, {}, 8);
  ASSERT_EQ(result.results.size(), 1u);
  EXPECT_EQ(result.results.front().request_id, "current");
  EXPECT_EQ(admission.Commit(current, 9).rejection, "stale_goal_handle");
}

TEST(ActionAdmission, LateRealHandleStillAdmitsTheFreshLatestCapture)
{
  ProviderModel model(FixtureConfig());
  PendingGoalAdmission admission(model);
  model.ReceiveCapture(FixtureCapture(), 0);
  auto request = FixtureRequest();
  request.capture_mode = CaptureMode::Latest;
  request.max_capture_age_ns = 10'000'000'000;
  const PendingGoalAdmission::GoalId id{};
  ASSERT_FALSE(admission.Prepare(request, id, 1));
  EXPECT_FALSE(model.busy());
  // No provider deadline before posing: the late handle gets the capture.
  const auto committed = admission.Commit(id, 1'000'000'001);
  EXPECT_TRUE(committed.accepted);
  ASSERT_TRUE(committed.admission);
  EXPECT_TRUE(committed.results.empty());
  EXPECT_EQ(model.awaited_stamp(), committed.admission->processing_stamp_ns);
  EXPECT_EQ(admission.Prepare(FixtureRequest("next"), id, 1'000'000'002),
    std::optional<std::string>{"busy"});
}

TEST(ActionAdmission, DecisionIsNotBusyAndActualPreemptionCancelsOldCapture)
{
  ProviderModel model(FixtureConfig());
  PendingGoalAdmission admission(model);
  PendingGoalAdmission::GoalId first{}, second{};
  second[0] = 1;
  ASSERT_FALSE(admission.Prepare(FixtureRequest("lost-response"), first, 0));
  ASSERT_FALSE(admission.Prepare(FixtureRequest("replacement"), second, 1));
  EXPECT_TRUE(admission.Commit(second, 2).accepted);
  auto next = FixtureRequest("new");
  next.preempt = true;
  ASSERT_FALSE(admission.Prepare(next, first, 3));
  auto committed = admission.Commit(first, 1'000'000'002);
  EXPECT_TRUE(committed.accepted);
  ASSERT_EQ(committed.results.size(), 1u);
  EXPECT_EQ(committed.results.front().request_id, "replacement");
  EXPECT_EQ(committed.results.front().outcome, Outcome::Cancelled);
  EXPECT_EQ(committed.results.front().reason, FailureReason::kPreempted);
  EXPECT_TRUE(model.busy());
  EXPECT_EQ(model.next_deadline(), 1'000'000'002 + FixtureConfig().capture_wait_ns);
}

TEST(ActionAdmission, HandleCommitUsesCurrentOldElapsedAndLatestFreshness)
{
  ProviderModel model(FixtureConfig());
  PendingGoalAdmission admission(model);
  ASSERT_TRUE(model.Accept(FixtureRequest("old"), 0).accepted);
  const auto detect = model.ReceiveCapture(FixtureCapture(), 1).admission;
  ASSERT_TRUE(detect);
  const auto pose = model.ReceiveDetections(detect->processing_stamp_ns,
      {{0, 1, {0, 0, 1, 1}, 1, false}}, 2).admission;
  ASSERT_TRUE(pose);
  auto request = FixtureRequest("new");
  request.preempt = true;
  request.capture_mode = CaptureMode::Latest;
  request.max_capture_age_ns = 4;
  const PendingGoalAdmission::GoalId id{};
  ASSERT_FALSE(admission.Prepare(request, id, 3));
  const auto committed = admission.Commit(id, 100);
  EXPECT_TRUE(committed.accepted);
  ASSERT_EQ(committed.results.size(), 1u);
  const auto & old = committed.results.front();
  EXPECT_EQ(old.request_id, "old");
  EXPECT_EQ(old.outcome, Outcome::Cancelled);
  EXPECT_DOUBLE_EQ(old.timing.total_ms, 100 / 1'000'000.0);
  ASSERT_EQ(old.instances.size(), 1u);
  EXPECT_DOUBLE_EQ(old.instances.front().estimate_ms, 98 / 1'000'000.0);
  // Buffered capture was fresh at decision3 but stale at actual handle100.
  EXPECT_FALSE(committed.admission);
  EXPECT_EQ(model.next_deadline(), 100 + FixtureConfig().capture_wait_ns);
  const auto fresh = model.ReceiveCapture(FixtureCapture(), 101);
  ASSERT_TRUE(fresh.admission);
  EXPECT_EQ(fresh.admission->capture->arrival_ns, 101);
  const auto completed = model.ReceiveDetections(fresh.admission->processing_stamp_ns, {}, 102);
  ASSERT_EQ(completed.results.size(), 1u);
  EXPECT_DOUBLE_EQ(completed.results.front().timing.capture_wait_ms, 98 / 1'000'000.0);
}

TEST(ProviderOperations, PaddedMaskMembershipAndMedianUseNativeGeometry)
{
  auto capture = FixtureCapture();
  const Detection detection{0, 1, {1, 0, 1, 1}, 1, false};
  Region image;
  image.kind = RegionKind::ImageBox;
  image.image_box = detection.box;
  EXPECT_TRUE(InsideRegion(detection, capture, image, RegionMembership::Whole, 0));
  EXPECT_FALSE(InsideRegion(detection, capture, image, RegionMembership::Whole, 1));
  const auto mask = Mask(detection.box, 4, 2, 1);
  EXPECT_EQ(std::count(mask.begin(), mask.end(), std::uint8_t(255)), 6);

  auto depth = std::make_shared<std::vector<std::uint8_t>>(*capture.depth.data);
  const float three_metres = 3;
  for (std::size_t i = 0; i < 8; ++i) {
    if (i == 1) {continue;}
    std::memcpy(depth->data() + i * sizeof(float), &three_metres, sizeof(float));
  }
  capture.depth.data = depth;
  Region space;
  space.kind = RegionKind::SpaceBox;
  space.frame_id = capture.frame_id;
  space.minimum = {-100, -100, 2.9};
  space.maximum = {100, 100, 3.1};
  EXPECT_FALSE(InsideRegion(detection, capture, space, RegionMembership::Centre, 0));
  EXPECT_TRUE(InsideRegion(detection, capture, space, RegionMembership::Centre, 1));

  auto config = FixtureConfig();
  config.mask_margin_px = 1;
  ProviderModel model(config);
  auto request = FixtureRequest();
  request.region = space;
  request.region_membership = RegionMembership::Centre;
  ASSERT_TRUE(model.Accept(request, 0).accepted);
  const auto detect = model.ReceiveCapture(capture, 1).admission;
  ASSERT_TRUE(detect);
  const auto update = model.ReceiveDetections(detect->processing_stamp_ns, {detection}, 2);
  ASSERT_EQ(update.feedback.size(), 1u);
  ASSERT_EQ(update.feedback.front().observation.detections.size(), 1u);
  EXPECT_DOUBLE_EQ(update.feedback.front().observation.detections.front().depth_m, 3);
}

}  // namespace
}  // namespace manyforge::perception
