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
#include "manyforge_perception_provider/verification/flip_check.hpp"

#include <cuda_runtime_api.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#include "flip_check_kernels.hpp"
#include "manyforge_perception_provider/verification/obj_mesh.hpp"

namespace manyforge::perception::verification
{
namespace
{

constexpr double kWeightDepth = 0.45;
constexpr double kWeightCoverage = 0.30;
constexpr double kWeightPrecision = 0.15;
constexpr double kTermFloor = 1e-3;  // log(0) guard: one failed term pulls the score near 0
constexpr double kNearPlane = 0.01;  // metres; a mesh box corner closer than this: not rendered
constexpr double kPi = 3.14159265358979323846;

std::array<double, 3> Apply(const Rigid & transform, const std::array<double, 3> & point)
{
  const auto & r = transform.rotation;
  return {r[0] * point[0] + r[1] * point[1] + r[2] * point[2] + transform.translation[0],
    r[3] * point[0] + r[4] * point[1] + r[5] * point[2] + transform.translation[1],
    r[6] * point[0] + r[7] * point[1] + r[8] * point[2] + transform.translation[2]};
}

detail::KernelPose ToKernel(const Rigid & pose)
{
  detail::KernelPose out{};
  for (int k = 0; k < 9; ++k) {out.rotation[k] = static_cast<float>(pose.rotation[k]);}
  for (int k = 0; k < 3; ++k) {out.translation[k] = static_cast<float>(pose.translation[k]);}
  return out;
}

}  // namespace

Rigid Compose(const Rigid & a, const Rigid & b)
{
  Rigid out;
  for (int r = 0; r < 3; ++r) {
    for (int c = 0; c < 3; ++c) {
      out.rotation[3 * r + c] = a.rotation[3 * r] * b.rotation[c] +
        a.rotation[3 * r + 1] * b.rotation[3 + c] + a.rotation[3 * r + 2] * b.rotation[6 + c];
    }
  }
  out.translation = Apply(a, b.translation);
  return out;
}

Rigid AmbiguityFromAxisAngle(
  const std::array<double, 3> & axis, double angle_deg, const std::array<double, 3> & point)
{
  const double norm = std::sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
  const double x = axis[0] / norm, y = axis[1] / norm, z = axis[2] / norm;
  const double angle = angle_deg * kPi / 180.0;
  const double c = std::cos(angle), s = std::sin(angle), t = 1.0 - c;
  Rigid out;
  out.rotation = {t * x * x + c, t * x * y - s * z, t * x * z + s * y,
    t * x * y + s * z, t * y * y + c, t * y * z - s * x,
    t * x * z - s * y, t * y * z + s * x, t * z * z + c};
  const auto rotated = Apply(out, point);  // translation still zero
  out.translation = {point[0] - rotated[0], point[1] - rotated[1], point[2] - rotated[2]};
  return out;
}

HypothesisScore ScoreCounts(const PixelCounts & counts, std::uint32_t min_rendered_px)
{
  HypothesisScore out;
  out.counts = counts;
  const auto ratio = [](std::uint32_t part, std::uint32_t whole) {
      return whole ? static_cast<double>(part) / whole : 0.0;
    };
  out.depth = ratio(counts.inlier, counts.inlier + counts.behind + counts.front_own);
  out.coverage = ratio(counts.inlier_on_mask, counts.mask_with_depth);
  out.precision = ratio(counts.inlier_on_mask, counts.inlier);
  if (counts.rendered < min_rendered_px) {return out;}
  const double log_sum = kWeightDepth * std::log(std::max(out.depth, kTermFloor)) +
    kWeightCoverage * std::log(std::max(out.coverage, kTermFloor)) +
    kWeightPrecision * std::log(std::max(out.precision, kTermFloor));
  out.score = std::exp(log_sum / (kWeightDepth + kWeightCoverage + kWeightPrecision));
  return out;
}

struct FlipCheck::Impl
{
  struct Mesh
  {
    float * vertices{};
    std::uint32_t * triangles{};
    std::uint32_t triangle_count{};
    std::array<std::array<double, 3>, 8> corners{};
    std::optional<Rigid> ambiguity;
    double accept_score{};
  };

  FlipCheckConfig config;
  std::vector<Mesh> meshes;
  cudaStream_t stream{};
  std::uint32_t * zbuffer{};
  float * depth_buffer{};
  std::uint8_t * mask_buffer{};
  detail::KernelCounts * device_counts{};
  detail::KernelCounts * host_counts{};
  // The loaded capture.
  const float * depth{};
  std::uint32_t depth_pitch{}, width{}, height{};

  ~Impl()
  {
    for (auto & mesh : meshes) {
      cudaFree(mesh.vertices);
      cudaFree(mesh.triangles);
    }
    cudaFree(zbuffer);
    cudaFree(depth_buffer);
    cudaFree(mask_buffer);
    cudaFree(device_counts);
    cudaFreeHost(host_counts);
    if (stream) {cudaStreamDestroy(stream);}
  }

  std::size_t frame_pixels() const
  {
    return static_cast<std::size_t>(config.max_width) * config.max_height;
  }
};

FlipCheck::FlipCheck(std::unique_ptr<Impl> impl)
: impl_(std::move(impl)) {}

FlipCheck::~FlipCheck() = default;

std::uint32_t FlipCheck::mesh_count() const
{
  return static_cast<std::uint32_t>(impl_->meshes.size());
}

FlipCheck::CreateResult FlipCheck::Create(
  const FlipCheckConfig & config, const std::vector<MeshSpec> & meshes)
{
  CreateResult result;
  if (config.max_width == 0 || config.max_height == 0 || !(config.depth_tolerance_m > 0.0) ||
    meshes.empty())
  {
    result.error = ConfigError::InvalidConfig;
    return result;
  }
  auto impl = std::make_unique<Impl>();
  impl->config = config;
  // Meshes are read before any GPU allocation.
  std::vector<TriangleMesh> geometry;
  geometry.reserve(meshes.size());
  for (const auto & spec : meshes) {
    auto read = ReadObjFile(spec.obj_path);
    if (read.error == ObjError::Empty) {result.error = ConfigError::MeshEmpty; return result;}
    if (read.error != ObjError::None) {result.error = ConfigError::MeshUnreadable; return result;}
    geometry.push_back(std::move(read.mesh));
  }
  const auto gpu = [&](cudaError_t status) {return status == cudaSuccess;};
  const std::size_t pixels = impl->frame_pixels();
  if (!gpu(cudaStreamCreateWithFlags(&impl->stream, cudaStreamNonBlocking)) ||
    !gpu(cudaMalloc(reinterpret_cast<void **>(&impl->zbuffer),
    detail::kMaxHypotheses * pixels * sizeof(std::uint32_t))) ||
    !gpu(cudaMalloc(reinterpret_cast<void **>(&impl->depth_buffer), pixels * sizeof(float))) ||
    !gpu(cudaMalloc(reinterpret_cast<void **>(&impl->mask_buffer), pixels)) ||
    !gpu(cudaMalloc(reinterpret_cast<void **>(&impl->device_counts),
    sizeof(detail::KernelCounts))) ||
    !gpu(cudaMallocHost(reinterpret_cast<void **>(&impl->host_counts),
    sizeof(detail::KernelCounts))))
  {
    result.error = ConfigError::GpuUnavailable;
    return result;
  }
  impl->meshes.reserve(meshes.size());
  for (std::size_t m = 0; m < meshes.size(); ++m) {
    const auto & mesh = geometry[m];
    Impl::Mesh device;
    device.triangle_count = static_cast<std::uint32_t>(mesh.triangles.size() / 3);
    device.ambiguity = meshes[m].ambiguity;
    device.accept_score = meshes[m].accept_score;
    for (int k = 0; k < 8; ++k) {
      device.corners[k] = {(k & 1) ? mesh.maximum[0] : mesh.minimum[0],
        (k & 2) ? mesh.maximum[1] : mesh.minimum[1], (k & 4) ? mesh.maximum[2] : mesh.minimum[2]};
    }
    impl->meshes.push_back(device);
    auto & stored = impl->meshes.back();
    const std::size_t vertex_bytes = mesh.vertices.size() * sizeof(float);
    const std::size_t triangle_bytes = mesh.triangles.size() * sizeof(std::uint32_t);
    if (!gpu(cudaMalloc(reinterpret_cast<void **>(&stored.vertices), vertex_bytes)) ||
      !gpu(cudaMalloc(reinterpret_cast<void **>(&stored.triangles), triangle_bytes)) ||
      !gpu(cudaMemcpy(stored.vertices, mesh.vertices.data(), vertex_bytes,
      cudaMemcpyHostToDevice)) ||
      !gpu(cudaMemcpy(stored.triangles, mesh.triangles.data(), triangle_bytes,
      cudaMemcpyHostToDevice)))
    {
      result.error = ConfigError::GpuUnavailable;
      return result;
    }
  }
  result.check.reset(new FlipCheck(std::move(impl)));
  return result;
}

CheckStatus FlipCheck::LoadDepth(const DepthView & depth)
{
  auto & s = *impl_;
  s.depth = nullptr;
  if (depth.width > s.config.max_width || depth.height > s.config.max_height) {
    return CheckStatus::FrameOverCapacity;
  }
  if (depth.memory == Memory::Device) {
    s.depth = depth.data;
    s.depth_pitch = depth.step_bytes / sizeof(float);
  } else {
    if (cudaMemcpy2DAsync(s.depth_buffer, depth.width * sizeof(float), depth.data, depth.step_bytes,
      depth.width * sizeof(float), depth.height, cudaMemcpyHostToDevice, s.stream) != cudaSuccess)
    {
      return CheckStatus::GpuFailure;
    }
    s.depth = s.depth_buffer;
    s.depth_pitch = depth.width;
  }
  s.width = depth.width;
  s.height = depth.height;
  return CheckStatus::Checked;
}

CheckResult FlipCheck::Check(
  std::uint32_t mesh_index, const Intrinsics & intrinsics, const Rigid & pose,
  const MaskView & mask)
{
  auto & s = *impl_;
  CheckResult result;
  result.pose = pose;
  if (mesh_index >= s.meshes.size()) {result.status = CheckStatus::UnknownMesh; return result;}
  if (!s.depth) {result.status = CheckStatus::NoDepth; return result;}
  const auto & mesh = s.meshes[mesh_index];

  Rigid hypotheses[detail::kMaxHypotheses] = {pose, pose};
  const int count = mesh.ambiguity ? 2 : 1;
  if (mesh.ambiguity) {hypotheses[1] = Compose(pose, *mesh.ambiguity);}

  detail::KernelArgs args{};
  const int width = static_cast<int>(s.width), height = static_cast<int>(s.height);
  const detail::KernelBox mask_box{static_cast<int>(std::min(mask.box.u0, s.width)),
    static_cast<int>(std::min(mask.box.v0, s.height)),
    static_cast<int>(std::min(mask.box.u1, s.width)),
    static_cast<int>(std::min(mask.box.v1, s.height))};
  const bool mask_empty = mask_box.u1 <= mask_box.u0 || mask_box.v1 <= mask_box.v0;
  // ROI: the mask box and every rendered hypothesis' projected mesh box, plus the margin.
  double u_min = mask_empty ? width : mask_box.u0, v_min = mask_empty ? height : mask_box.v0;
  double u_max = mask_empty ? 0 : mask_box.u1, v_max = mask_empty ? 0 : mask_box.v1;
  for (int h = 0; h < count; ++h) {
    args.poses[h] = ToKernel(hypotheses[h]);
    args.active[h] = 1;
    for (const auto & corner : mesh.corners) {
      const auto p = Apply(hypotheses[h], corner);
      if (p[2] <= kNearPlane) {args.active[h] = 0; break;}
      const double u = intrinsics.fx * p[0] / p[2] + intrinsics.cx;
      const double v = intrinsics.fy * p[1] / p[2] + intrinsics.cy;
      u_min = std::min(u_min, std::floor(u));
      v_min = std::min(v_min, std::floor(v));
      u_max = std::max(u_max, std::ceil(u) + 1.0);
      v_max = std::max(v_max, std::ceil(v) + 1.0);
    }
  }
  const double margin = s.config.roi_margin_px;
  args.roi = {static_cast<int>(std::clamp(u_min - margin, 0.0, static_cast<double>(width))),
    static_cast<int>(std::clamp(v_min - margin, 0.0, static_cast<double>(height))),
    static_cast<int>(std::clamp(u_max + margin, 0.0, static_cast<double>(width))),
    static_cast<int>(std::clamp(v_max + margin, 0.0, static_cast<double>(height)))};

  PixelCounts counts[detail::kMaxHypotheses];
  if (args.roi.u1 > args.roi.u0 && args.roi.v1 > args.roi.v0) {
    args.vertices = mesh.vertices;
    args.triangles = mesh.triangles;
    args.triangle_count = mesh.triangle_count;
    args.hypothesis_count = count;
    args.fx = static_cast<float>(intrinsics.fx);
    args.fy = static_cast<float>(intrinsics.fy);
    args.cx = static_cast<float>(intrinsics.cx);
    args.cy = static_cast<float>(intrinsics.cy);
    args.depth = s.depth;
    args.depth_pitch = s.depth_pitch;
    args.mask_box = mask_empty ? detail::KernelBox{0, 0, 0, 0} : mask_box;
    args.zbuffer = s.zbuffer;
    args.zbuffer_capacity = static_cast<std::uint32_t>(s.frame_pixels());
    args.depth_tolerance = static_cast<float>(s.config.depth_tolerance_m);
    args.counts = s.device_counts;
    const std::size_t box_width =
      mask_empty ? 0 : static_cast<std::size_t>(mask_box.u1 - mask_box.u0);
    const std::size_t box_height =
      mask_empty ? 0 : static_cast<std::size_t>(mask_box.v1 - mask_box.v0);
    const std::uint8_t * box_origin = mask_empty ? nullptr :
      mask.data + static_cast<std::size_t>(mask_box.v0) * mask.step_bytes + mask_box.u0;
    if (mask.memory == Memory::Device || mask_empty) {
      args.mask = box_origin;
      args.mask_pitch = mask.step_bytes;
    } else {
      if (cudaMemcpy2DAsync(s.mask_buffer, box_width, box_origin, mask.step_bytes, box_width,
        box_height, cudaMemcpyHostToDevice, s.stream) != cudaSuccess)
      {
        result.status = CheckStatus::GpuFailure;
        return result;
      }
      args.mask = s.mask_buffer;
      args.mask_pitch = static_cast<std::uint32_t>(box_width);
    }
    if (detail::EnqueueCheck(args, s.host_counts, s.stream) != cudaSuccess ||
      cudaStreamSynchronize(s.stream) != cudaSuccess)
    {
      result.status = CheckStatus::GpuFailure;
      return result;
    }
    const auto & value = s.host_counts->value;
    constexpr int n = detail::kMaxHypotheses;
    for (int h = 0; h < count; ++h) {
      counts[h] = {value[h], value[n + h], value[2 * n + h], value[3 * n + h], value[4 * n + h],
        value[5 * n]};
    }
  }

  result.pose_score = ScoreCounts(counts[0], s.config.min_rendered_px);
  result.score = result.pose_score.score;
  result.verdict = Verdict::Kept;
  if (mesh.ambiguity) {
    result.alternative_score = ScoreCounts(counts[1], s.config.min_rendered_px);
    if (result.alternative_score->score > result.pose_score.score) {
      result.verdict = Verdict::Alternative;
      result.pose = hypotheses[1];
      result.score = result.alternative_score->score;
    }
  }
  if (result.score < mesh.accept_score) {result.verdict = Verdict::Rejected;}
  return result;
}

}  // namespace manyforge::perception::verification
