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

// Internal: the GPU part of one flip check (z-buffer render of up to two
// hypotheses, then the per-pixel comparison and its counts).

#include <cuda_runtime_api.h>

#include <cstdint>

namespace manyforge::perception::verification::detail
{

constexpr int kMaxHypotheses = 2;

struct KernelPose
{
  float rotation[9];
  float translation[3];
};

struct KernelBox
{
  int u0, v0, u1, v1;  // exclusive ends
};

// rendered[h], inlier[h], behind[h], front_own[h], inlier_on_mask[h], then mask_with_depth.
struct KernelCounts
{
  std::uint32_t value[5 * kMaxHypotheses + 1];
};

struct KernelArgs
{
  const float * vertices;
  const std::uint32_t * triangles;
  std::uint32_t triangle_count;
  KernelPose poses[kMaxHypotheses];
  int active[kMaxHypotheses];  // 0: not rendered (pose not in front of the camera)
  int hypothesis_count;
  float fx, fy, cx, cy;
  KernelBox roi;
  const float * depth;  // full frame
  std::uint32_t depth_pitch;  // elements
  const std::uint8_t * mask;  // at mask_box (u0, v0)
  std::uint32_t mask_pitch;  // bytes
  KernelBox mask_box;
  std::uint32_t * zbuffer;  // kMaxHypotheses x zbuffer_capacity, ROI-local rows
  std::uint32_t zbuffer_capacity;
  float depth_tolerance;
  KernelCounts * counts;  // device
};

// Enqueues the whole check on `stream` and the copy of the counts to
// `host_counts` (pinned). The caller waits on the stream.
cudaError_t EnqueueCheck(const KernelArgs & args, KernelCounts * host_counts, cudaStream_t stream);

}  // namespace manyforge::perception::verification::detail
