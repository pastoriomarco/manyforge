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

// Flip check and pose score (OD-469 P2-3).
//
// After FoundationPose, the pose and its alternative (pose · the part's declared
// ambiguity transform) are rendered on the GPU into depth and compared with the
// observed depth inside a region around the instance mask. Per hypothesis
// (render = model depth, D = observed depth, M = instance mask, tol = depth
// tolerance), over rendered pixels with observed depth:
//   inlier     |D - render| <= tol
//   behind     D - render > tol            (free space seen through the model)
//   front own  render - D > tol and in M   (the instance itself in front of it)
//   (in front of the model outside M: an occluder, neutral)
//   depth      = inlier / (inlier + behind + front own)
//   coverage   = (inlier and in M) / (M with observed depth)   silhouette: mask explained
//   precision  = (inlier and in M) / inlier                     silhouette: not on a neighbour
//   score      = weighted geometric mean (0.45 depth, 0.30 coverage, 0.15
//                precision), 0 when fewer than min_rendered_px pixels render.
// The better hypothesis is kept; when its score is below the mesh's
// accept_score the instance is rejected. The score is the instance's score.
//
// Pixel centres follow ROS CameraInfo / OpenCV: pixel (u, v) is at image
// coordinate (u, v).
//
// Threading: a FlipCheck is used by one thread at a time; it holds no lock and
// owns one CUDA stream. Check() is bounded GPU work followed by one wait on that
// stream; no other wait. All device and pinned memory is allocated in Create().

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace manyforge::perception::verification
{

// Rigid transform: p_out = rotation * p_in + translation; rotation row-major.
struct Rigid
{
  std::array<double, 9> rotation{1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0};
  std::array<double, 3> translation{};
};

Rigid Compose(const Rigid & a, const Rigid & b);  // a · b

// Rotation by angle_deg about the axis through `point` (part frame, metres).
Rigid AmbiguityFromAxisAngle(
  const std::array<double, 3> & axis, double angle_deg,
  const std::array<double, 3> & point);

struct Intrinsics
{
  double fx{}, fy{}, cx{}, cy{};
};

enum class Memory : std::uint8_t { Host, Device };

// Pixel rectangle, exclusive ends.
struct PixelBox
{
  std::uint32_t u0{}, v0{}, u1{}, v1{};
};

// 32FC1 depth in metres; 0 or non-finite = no depth.
struct DepthView
{
  const float * data{};
  std::uint32_t width{}, height{}, step_bytes{};
  Memory memory{Memory::Host};
};

// mono8 instance mask of the loaded depth's size, non-zero = instance. `box`
// holds every non-zero pixel (the decoder's box); pixels outside are not read.
struct MaskView
{
  const std::uint8_t * data{};
  std::uint32_t step_bytes{};
  PixelBox box;
  Memory memory{Memory::Host};
};

struct FlipCheckConfig
{
  std::uint32_t max_width{1280}, max_height{720};
  double depth_tolerance_m{0.002};
  std::uint32_t min_rendered_px{80};
  std::uint32_t roi_margin_px{6};
};

struct MeshSpec
{
  std::string obj_path;
  std::optional<Rigid> ambiguity;  // none: only the pose itself is scored
  double accept_score{};
};

enum class ConfigError : std::uint8_t
{
  None, InvalidConfig, MeshUnreadable, MeshEmpty, GpuUnavailable
};
enum class CheckStatus : std::uint8_t
{
  Checked, NoDepth, FrameOverCapacity, UnknownMesh, GpuFailure
};
enum class Verdict : std::uint8_t { Kept, Alternative, Rejected };

// Pixel counts of one hypothesis (see the header comment).
struct PixelCounts
{
  std::uint32_t rendered{}, inlier{}, behind{}, front_own{}, inlier_on_mask{}, mask_with_depth{};
};

struct HypothesisScore
{
  double score{}, depth{}, coverage{}, precision{};
  PixelCounts counts;
};

// The score of one hypothesis from its counts (pure; exposed for tests).
HypothesisScore ScoreCounts(const PixelCounts & counts, std::uint32_t min_rendered_px);

struct CheckResult
{
  CheckStatus status{CheckStatus::Checked};
  Verdict verdict{Verdict::Rejected};
  Rigid pose;          // kept pose; for Rejected the better of the two
  double score{};      // the better hypothesis' score
  HypothesisScore pose_score;
  std::optional<HypothesisScore> alternative_score;  // none when the mesh has no ambiguity
};

class FlipCheck
{
public:
  struct CreateResult
  {
    std::unique_ptr<FlipCheck> check;
    ConfigError error{ConfigError::None};
  };

  static CreateResult Create(const FlipCheckConfig & config, const std::vector<MeshSpec> & meshes);

  ~FlipCheck();
  FlipCheck(const FlipCheck &) = delete;
  FlipCheck & operator=(const FlipCheck &) = delete;

  // Once per capture, before the checks of its instances.
  CheckStatus LoadDepth(const DepthView & depth);

  // pose: camera optical frame ← part (mesh) frame, as FoundationPose outputs it.
  CheckResult Check(
    std::uint32_t mesh_index, const Intrinsics & intrinsics, const Rigid & pose,
    const MaskView & mask);

  std::uint32_t mesh_count() const;

  struct Impl;

private:
  explicit FlipCheck(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace manyforge::perception::verification
