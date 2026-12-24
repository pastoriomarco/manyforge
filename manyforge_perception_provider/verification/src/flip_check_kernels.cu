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
#include "flip_check_kernels.hpp"

#include <cuda_runtime.h>

namespace manyforge::perception::verification::detail
{
namespace
{

constexpr std::uint32_t kEmpty = 0xFFFFFFFFu;  // z-buffer clear value (memset 0xFF)
constexpr int kRasterBlock = 128;
constexpr int kCompareBlockX = 32;
constexpr int kCompareBlockY = 8;
constexpr int kCounts = 5 * kMaxHypotheses + 1;

// One thread per (triangle, hypothesis): every pixel centre of the ROI inside
// the projected triangle gets the depth of the triangle's plane along that
// pixel's ray; the nearest wins (positive float bits order like the floats).
// Every vertex is in front of the camera (the host checks the mesh's box).
__global__ void Rasterize(KernelArgs args)
{
  const std::uint32_t t = blockIdx.x * blockDim.x + threadIdx.x;
  const int h = blockIdx.y;
  if (t >= args.triangle_count || !args.active[h]) {return;}
  const KernelPose & pose = args.poses[h];
  float c[3][3];
  float u[3], v[3];
  for (int k = 0; k < 3; ++k) {
    const float * p = args.vertices + 3u * args.triangles[3u * t + k];
    for (int r = 0; r < 3; ++r) {
      c[k][r] = pose.rotation[3 * r] * p[0] + pose.rotation[3 * r + 1] * p[1] +
        pose.rotation[3 * r + 2] * p[2] + pose.translation[r];
    }
    u[k] = args.fx * c[k][0] / c[k][2] + args.cx;
    v[k] = args.fy * c[k][1] / c[k][2] + args.cy;
  }
  const int i0 = max(args.roi.u0, static_cast<int>(ceilf(fminf(u[0], fminf(u[1], u[2])))));
  const int i1 = min(args.roi.u1 - 1, static_cast<int>(floorf(fmaxf(u[0], fmaxf(u[1], u[2])))));
  const int j0 = max(args.roi.v0, static_cast<int>(ceilf(fminf(v[0], fminf(v[1], v[2])))));
  const int j1 = min(args.roi.v1 - 1, static_cast<int>(floorf(fmaxf(v[0], fmaxf(v[1], v[2])))));
  if (i1 < i0 || j1 < j0) {return;}
  // Edge functions relative to vertex 0 (small numbers keep float exact enough).
  const float a1 = u[1] - u[0], b1 = v[1] - v[0], a2 = u[2] - u[0], b2 = v[2] - v[0];
  const float area = a1 * b2 - a2 * b1;
  if (area == 0.0f) {return;}  // seen edge-on: covers no pixel centre
  // Triangle plane n · x = d in camera coordinates.
  const float e1[3] = {c[1][0] - c[0][0], c[1][1] - c[0][1], c[1][2] - c[0][2]};
  const float e2[3] = {c[2][0] - c[0][0], c[2][1] - c[0][1], c[2][2] - c[0][2]};
  const float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2],
    e1[0] * e2[1] - e1[1] * e2[0]};
  const float d = n[0] * c[0][0] + n[1] * c[0][1] + n[2] * c[0][2];
  const int roi_width = args.roi.u1 - args.roi.u0;
  std::uint32_t * zbuffer = args.zbuffer + static_cast<std::size_t>(h) * args.zbuffer_capacity;
  for (int j = j0; j <= j1; ++j) {
    const float py = static_cast<float>(j) - v[0];
    for (int i = i0; i <= i1; ++i) {
      const float px = static_cast<float>(i) - u[0];
      // Barycentric numerators (scaled by area): inside when all share its sign.
      const float w1 = px * b2 - py * a2;
      const float w2 = a1 * py - b1 * px;
      const float w0 = area - w1 - w2;
      const bool inside = area > 0.0f ? (w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f) :
        (w0 <= 0.0f && w1 <= 0.0f && w2 <= 0.0f);
      if (!inside) {continue;}
      const float gx = (static_cast<float>(i) - args.cx) / args.fx;
      const float gy = (static_cast<float>(j) - args.cy) / args.fy;
      const float den = n[0] * gx + n[1] * gy + n[2];
      if (den == 0.0f) {continue;}
      const float z = d / den;
      if (!(z > 0.0f)) {continue;}
      atomicMin(zbuffer + (j - args.roi.v0) * roi_width + (i - args.roi.u0), __float_as_uint(z));
    }
  }
}

__device__ std::uint32_t WarpSum(std::uint32_t value)
{
  for (int offset = 16; offset > 0; offset /= 2) {
    value += __shfl_down_sync(0xFFFFFFFFu, value, offset);
  }
  return value;
}

// One thread per ROI pixel; counts reduced per warp, one atomic per warp and count.
__global__ void Compare(KernelArgs args)
{
  const int i = args.roi.u0 + static_cast<int>(blockIdx.x * blockDim.x + threadIdx.x);
  const int j = args.roi.v0 + static_cast<int>(blockIdx.y * blockDim.y + threadIdx.y);
  std::uint32_t local[kCounts] = {};
  if (i < args.roi.u1 && j < args.roi.v1) {
    const float observed = args.depth[static_cast<std::size_t>(j) * args.depth_pitch + i];
    const bool valid = isfinite(observed) && observed > 0.0f;
    const bool in_mask = i >= args.mask_box.u0 && i < args.mask_box.u1 &&
      j >= args.mask_box.v0 && j < args.mask_box.v1 &&
      args.mask[static_cast<std::size_t>(j - args.mask_box.v0) * args.mask_pitch +
      (i - args.mask_box.u0)] != 0;
    local[5 * kMaxHypotheses] = (in_mask && valid) ? 1u : 0u;
    const int roi_width = args.roi.u1 - args.roi.u0;
    const std::size_t pixel =
      static_cast<std::size_t>(j - args.roi.v0) * roi_width + (i - args.roi.u0);
    for (int h = 0; h < args.hypothesis_count; ++h) {
      const std::uint32_t bits =
        args.zbuffer[h * static_cast<std::size_t>(args.zbuffer_capacity) + pixel];
      if (bits == kEmpty) {continue;}
      local[h] = 1u;
      if (!valid) {continue;}
      const float diff = observed - __uint_as_float(bits);
      if (fabsf(diff) <= args.depth_tolerance) {
        local[kMaxHypotheses + h] = 1u;
        local[4 * kMaxHypotheses + h] = in_mask ? 1u : 0u;
      } else if (diff > args.depth_tolerance) {
        local[2 * kMaxHypotheses + h] = 1u;
      } else if (in_mask) {
        local[3 * kMaxHypotheses + h] = 1u;
      }
    }
  }
  const bool lane0 = ((threadIdx.y * blockDim.x + threadIdx.x) & 31u) == 0u;
  for (int k = 0; k < kCounts; ++k) {
    const std::uint32_t sum = WarpSum(local[k]);
    if (lane0 && sum) {atomicAdd(&args.counts->value[k], sum);}
  }
}

}  // namespace

cudaError_t EnqueueCheck(const KernelArgs & args, KernelCounts * host_counts, cudaStream_t stream)
{
  const int roi_width = args.roi.u1 - args.roi.u0;
  const int roi_height = args.roi.v1 - args.roi.v0;
  const std::size_t roi_bytes =
    static_cast<std::size_t>(roi_width) * roi_height * sizeof(std::uint32_t);
  for (int h = 0; h < args.hypothesis_count; ++h) {
    const cudaError_t cleared = cudaMemsetAsync(
      args.zbuffer + static_cast<std::size_t>(h) * args.zbuffer_capacity, 0xFF, roi_bytes, stream);
    if (cleared != cudaSuccess) {return cleared;}
  }
  cudaError_t status = cudaMemsetAsync(args.counts, 0, sizeof(KernelCounts), stream);
  if (status != cudaSuccess) {return status;}
  const dim3 raster_grid(
    (args.triangle_count + kRasterBlock - 1) / kRasterBlock, args.hypothesis_count);
  Rasterize<<<raster_grid, kRasterBlock, 0, stream>>>(args);
  const dim3 compare_block(kCompareBlockX, kCompareBlockY);
  const dim3 compare_grid((roi_width + kCompareBlockX - 1) / kCompareBlockX,
    (roi_height + kCompareBlockY - 1) / kCompareBlockY);
  Compare<<<compare_grid, compare_block, 0, stream>>>(args);
  status = cudaGetLastError();
  if (status != cudaSuccess) {return status;}
  return cudaMemcpyAsync(
    host_counts, args.counts, sizeof(KernelCounts), cudaMemcpyDeviceToHost, stream);
}

}  // namespace manyforge::perception::verification::detail
