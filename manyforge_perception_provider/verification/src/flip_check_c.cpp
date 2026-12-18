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

// C entry points of the flip check for the offline tuning tool
// (verification/tools/flip_check_tune.py, ctypes). Host memory only. Not used
// on the execution path; the sequencer links the C++ library directly.

#include <cstdint>
#include <vector>

#include "manyforge_perception_provider/verification/flip_check.hpp"

namespace v = manyforge::perception::verification;

namespace
{

v::Rigid RigidFrom(const double * values)
{
  v::Rigid out;
  for (int k = 0; k < 9; ++k) {out.rotation[k] = values[k];}
  for (int k = 0; k < 3; ++k) {out.translation[k] = values[9 + k];}
  return out;
}

void PutScore(const v::HypothesisScore & score, double * out)
{
  out[0] = score.score;
  out[1] = score.depth;
  out[2] = score.coverage;
  out[3] = score.precision;
  out[4] = score.counts.rendered;
}

}  // namespace

extern "C" {

// ambiguity: mesh_count x 12 (row-major rotation, then translation); read only
// where has_ambiguity[m] != 0. *error receives the ConfigError value.
void * mf_flip_check_create(
  std::uint32_t max_width, std::uint32_t max_height, double depth_tolerance_m,
  std::uint32_t min_rendered_px, std::uint32_t roi_margin_px, std::uint32_t mesh_count,
  const char * const * obj_paths, const std::uint8_t * has_ambiguity, const double * ambiguity,
  const double * accept_score, int * error)
{
  v::FlipCheckConfig config;
  config.max_width = max_width;
  config.max_height = max_height;
  config.depth_tolerance_m = depth_tolerance_m;
  config.min_rendered_px = min_rendered_px;
  config.roi_margin_px = roi_margin_px;
  std::vector<v::MeshSpec> meshes(mesh_count);
  for (std::uint32_t m = 0; m < mesh_count; ++m) {
    meshes[m].obj_path = obj_paths[m];
    if (has_ambiguity[m]) {meshes[m].ambiguity = RigidFrom(ambiguity + 12 * m);}
    meshes[m].accept_score = accept_score[m];
  }
  auto created = v::FlipCheck::Create(config, meshes);
  *error = static_cast<int>(created.error);
  return created.check.release();
}

int mf_flip_check_load_depth(
  void * handle, const float * depth, std::uint32_t width, std::uint32_t height,
  std::uint32_t step_bytes)
{
  return static_cast<int>(static_cast<v::FlipCheck *>(handle)->LoadDepth(
           {depth, width, height, step_bytes, v::Memory::Host}));
}

// intrinsics: fx, fy, cx, cy; pose: 12 values as above; box: u0, v0, u1, v1.
// out (25): verdict, score, kept pose (12), pose score/depth/coverage/precision/
// rendered (5), the same for the alternative (5), alternative scored (0/1).
// Returns the CheckStatus value.
int mf_flip_check_run(
  void * handle, std::uint32_t mesh_index, const double * intrinsics, const double * pose,
  const std::uint8_t * mask, std::uint32_t mask_step_bytes, const std::uint32_t * box, double * out)
{
  const v::MaskView view{mask, mask_step_bytes, {box[0], box[1], box[2], box[3]}, v::Memory::Host};
  const auto result = static_cast<v::FlipCheck *>(handle)->Check(
    mesh_index, {intrinsics[0], intrinsics[1], intrinsics[2], intrinsics[3]}, RigidFrom(pose),
    view);
  out[0] = static_cast<double>(result.verdict);
  out[1] = result.score;
  for (int k = 0; k < 9; ++k) {out[2 + k] = result.pose.rotation[k];}
  for (int k = 0; k < 3; ++k) {out[11 + k] = result.pose.translation[k];}
  PutScore(result.pose_score, out + 14);
  out[24] = result.alternative_score ? 1.0 : 0.0;
  if (result.alternative_score) {PutScore(*result.alternative_score, out + 19);}
  return static_cast<int>(result.status);
}

void mf_flip_check_destroy(void * handle)
{
  delete static_cast<v::FlipCheck *>(handle);
}

}  // extern "C"
