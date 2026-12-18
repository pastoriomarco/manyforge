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

// GPU tests of the flip check (need a CUDA device: run in the perception container).

#include <cuda_runtime_api.h>
#include <gtest/gtest.h>

#include <cmath>
#include <memory>
#include <string>
#include <vector>

#include "manyforge_perception_provider/verification/flip_check.hpp"
#include "synthetic_scene.hpp"

namespace manyforge::perception::verification
{
namespace
{

using test::BarAmbiguity;
using test::CameraIntrinsics;
using test::kHeight;
using test::kWidth;
using test::Observation;
using test::Observe;
using test::TruePose;

constexpr double kAccept = 0.85;

std::string BarPath()
{
  static const std::string path = test::WriteBarObj(::testing::TempDir() + "flip_check_bar.obj");
  return path;
}

std::unique_ptr<FlipCheck> MakeCheck(bool with_ambiguity, FlipCheckConfig config = {})
{
  MeshSpec spec;
  spec.obj_path = BarPath();
  if (with_ambiguity) {spec.ambiguity = BarAmbiguity();}
  spec.accept_score = kAccept;
  auto created = FlipCheck::Create(config, {spec});
  EXPECT_EQ(created.error, ConfigError::None);
  return std::move(created.check);
}

MaskView HostMask(const Observation & obs)
{
  return {obs.mask.data(), kWidth, obs.box, Memory::Host};
}

DepthView HostDepth(const Observation & obs)
{
  return {obs.depth.data(), kWidth, kHeight, kWidth * sizeof(float), Memory::Host};
}

CheckResult CheckOnce(FlipCheck & check, const Observation & obs, const Rigid & pose)
{
  EXPECT_EQ(check.LoadDepth(HostDepth(obs)), CheckStatus::Checked);
  return check.Check(0, CameraIntrinsics(), pose, HostMask(obs));
}

void ExpectSamePose(const Rigid & a, const Rigid & b)
{
  for (int k = 0; k < 9; ++k) {EXPECT_NEAR(a.rotation[k], b.rotation[k], 1e-9) << k;}
  for (int k = 0; k < 3; ++k) {EXPECT_NEAR(a.translation[k], b.translation[k], 1e-9) << k;}
}

TEST(FlipCheck, CorrectPoseIsKept)
{
  auto check = MakeCheck(true);
  const auto obs = Observe(TruePose());
  const auto result = CheckOnce(*check, obs, TruePose());
  ASSERT_EQ(result.status, CheckStatus::Checked);
  EXPECT_EQ(result.verdict, Verdict::Kept);
  ExpectSamePose(result.pose, TruePose());
  EXPECT_GT(result.score, 0.97);
  EXPECT_GT(result.pose_score.coverage, 0.97);
  EXPECT_GT(result.pose_score.precision, 0.99);
  ASSERT_TRUE(result.alternative_score.has_value());
  EXPECT_LT(result.alternative_score->score, result.score - 0.1);
}

TEST(FlipCheck, FlippedPoseIsCorrected)
{
  auto check = MakeCheck(true);
  const auto obs = Observe(TruePose());
  const auto flipped = Compose(TruePose(), BarAmbiguity());
  const auto result = CheckOnce(*check, obs, flipped);
  ASSERT_EQ(result.status, CheckStatus::Checked);
  EXPECT_EQ(result.verdict, Verdict::Alternative);
  ExpectSamePose(result.pose, TruePose());
  EXPECT_GT(result.score, 0.97);
  EXPECT_LT(result.pose_score.score, result.score - 0.1);
}

TEST(FlipCheck, GarbagePoseIsRejected)
{
  auto check = MakeCheck(true);
  const auto obs = Observe(TruePose());
  // 25 mm sideways and 30 degrees about the viewing axis: neither hypothesis fits.
  const auto turn = AmbiguityFromAxisAngle({0.0, 0.0, 1.0}, 30.0, {0.0, 0.0, 0.0});
  auto garbage = Compose(turn, TruePose());
  garbage.translation[1] += 0.025;
  const auto result = CheckOnce(*check, obs, garbage);
  ASSERT_EQ(result.status, CheckStatus::Checked);
  EXPECT_EQ(result.verdict, Verdict::Rejected);
  EXPECT_LT(result.score, kAccept);
}

TEST(FlipCheck, WithoutAmbiguityOnlyThePoseIsScored)
{
  auto check = MakeCheck(false);
  const auto obs = Observe(TruePose());
  const auto kept = CheckOnce(*check, obs, TruePose());
  EXPECT_EQ(kept.verdict, Verdict::Kept);
  EXPECT_FALSE(kept.alternative_score.has_value());
  const auto flipped = CheckOnce(*check, obs, Compose(TruePose(), BarAmbiguity()));
  EXPECT_EQ(flipped.verdict, Verdict::Rejected);
  EXPECT_FALSE(flipped.alternative_score.has_value());
}

TEST(FlipCheck, PoseBehindTheCameraScoresZero)
{
  auto check = MakeCheck(true);
  const auto obs = Observe(TruePose());
  auto behind = TruePose();
  behind.translation[2] = -test::kPartDistance;
  const auto result = CheckOnce(*check, obs, behind);
  ASSERT_EQ(result.status, CheckStatus::Checked);
  EXPECT_EQ(result.verdict, Verdict::Rejected);
  EXPECT_EQ(result.pose_score.counts.rendered, 0u);
  EXPECT_EQ(result.score, 0.0);
}

TEST(FlipCheck, DeviceInputsGiveTheHostResult)
{
  auto check = MakeCheck(true);
  const auto obs = Observe(TruePose());
  const auto flipped = Compose(TruePose(), BarAmbiguity());
  const auto host = CheckOnce(*check, obs, flipped);

  float * depth = nullptr;
  std::uint8_t * mask = nullptr;
  const std::size_t depth_bytes = obs.depth.size() * sizeof(float);
  ASSERT_EQ(cudaMalloc(reinterpret_cast<void **>(&depth), depth_bytes), cudaSuccess);
  ASSERT_EQ(cudaMalloc(reinterpret_cast<void **>(&mask), obs.mask.size()), cudaSuccess);
  ASSERT_EQ(cudaMemcpy(depth, obs.depth.data(), depth_bytes, cudaMemcpyHostToDevice), cudaSuccess);
  ASSERT_EQ(cudaMemcpy(mask, obs.mask.data(), obs.mask.size(), cudaMemcpyHostToDevice),
    cudaSuccess);
  ASSERT_EQ(check->LoadDepth({depth, kWidth, kHeight, kWidth * sizeof(float), Memory::Device}),
    CheckStatus::Checked);
  const auto device =
    check->Check(0, CameraIntrinsics(), flipped, {mask, kWidth, obs.box, Memory::Device});
  cudaFree(depth);
  cudaFree(mask);

  ASSERT_EQ(device.status, CheckStatus::Checked);
  EXPECT_EQ(device.verdict, host.verdict);
  EXPECT_EQ(device.score, host.score);
  EXPECT_EQ(device.pose_score.counts.inlier, host.pose_score.counts.inlier);
  EXPECT_EQ(device.pose_score.counts.mask_with_depth, host.pose_score.counts.mask_with_depth);
}

TEST(FlipCheck, RepeatedChecksAreIndependent)
{
  // The z-buffers and counts are cleared per check: a bad check leaves no trace.
  auto check = MakeCheck(true);
  const auto obs = Observe(TruePose());
  const auto first = CheckOnce(*check, obs, TruePose());
  auto garbage = TruePose();
  garbage.translation[0] += 0.03;
  CheckOnce(*check, obs, garbage);
  const auto again = CheckOnce(*check, obs, TruePose());
  EXPECT_EQ(again.score, first.score);
  EXPECT_EQ(again.pose_score.counts.rendered, first.pose_score.counts.rendered);
}

TEST(FlipCheck, FrameLargerThanConfiguredIsRefused)
{
  FlipCheckConfig small;
  small.max_width = kWidth / 2;
  small.max_height = kHeight / 2;
  auto check = MakeCheck(true, small);
  const auto obs = Observe(TruePose());
  EXPECT_EQ(check->LoadDepth(HostDepth(obs)), CheckStatus::FrameOverCapacity);
  EXPECT_EQ(check->Check(0, CameraIntrinsics(), TruePose(), HostMask(obs)).status,
    CheckStatus::NoDepth);
}

TEST(FlipCheck, NoDepthAndUnknownMeshAreRefused)
{
  auto check = MakeCheck(true);
  const auto obs = Observe(TruePose());
  EXPECT_EQ(check->Check(0, CameraIntrinsics(), TruePose(), HostMask(obs)).status,
    CheckStatus::NoDepth);
  ASSERT_EQ(check->LoadDepth(HostDepth(obs)), CheckStatus::Checked);
  EXPECT_EQ(check->Check(1, CameraIntrinsics(), TruePose(), HostMask(obs)).status,
    CheckStatus::UnknownMesh);
}

TEST(FlipCheck, ConfigurationErrorsAreTyped)
{
  MeshSpec missing;
  missing.obj_path = ::testing::TempDir() + "flip_check_missing.obj";
  EXPECT_EQ(FlipCheck::Create({}, {missing}).error, ConfigError::MeshUnreadable);
  MeshSpec bar;
  bar.obj_path = BarPath();
  FlipCheckConfig zero;
  zero.max_width = 0;
  EXPECT_EQ(FlipCheck::Create(zero, {bar}).error, ConfigError::InvalidConfig);
  EXPECT_EQ(FlipCheck::Create({}, {}).error, ConfigError::InvalidConfig);
  const auto created = FlipCheck::Create({}, {bar, bar});
  ASSERT_EQ(created.error, ConfigError::None);
  EXPECT_EQ(created.check->mesh_count(), 2u);
}

}  // namespace
}  // namespace manyforge::perception::verification
