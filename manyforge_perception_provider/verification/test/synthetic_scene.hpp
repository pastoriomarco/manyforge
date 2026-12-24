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

// Test fixture: a bar with a tapered tip (not end-to-end symmetric), lying on a
// table under a pinhole camera; the observed depth and instance mask come from
// an independent CPU ray caster (Möller–Trumbore), not from the code under test.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#include "manyforge_perception_provider/verification/flip_check.hpp"

namespace manyforge::perception::verification::test
{

constexpr std::uint32_t kWidth = 320, kHeight = 240;
constexpr double kFx = 400.0, kFy = 400.0, kCx = 160.0, kCy = 120.0;
constexpr double kPartDistance = 0.40;  // camera to the part's axis, metres
constexpr double kHalfWidth = 0.008;    // bar cross-section half width
constexpr double kTipHalfWidth = 0.002;
constexpr double kBack = -0.06, kTaperStart = 0.03, kTip = 0.06;
constexpr double kTable = kPartDistance + kHalfWidth;  // the bar rests on it

struct Bar
{
  std::vector<std::array<double, 3>> vertices;
  std::vector<std::array<std::uint32_t, 3>> triangles;
};

// Three square rings along x (back, taper start, tip), quads between them, caps at both ends.
inline Bar MakeBar()
{
  Bar bar;
  const double xs[3] = {kBack, kTaperStart, kTip};
  const double hw[3] = {kHalfWidth, kHalfWidth, kTipHalfWidth};
  const double corners[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
  for (int ring = 0; ring < 3; ++ring) {
    for (const auto & c : corners) {
      bar.vertices.push_back({xs[ring], c[0] * hw[ring], c[1] * hw[ring]});
    }
  }
  for (std::uint32_t ring = 0; ring < 2; ++ring) {
    for (std::uint32_t k = 0; k < 4; ++k) {
      const std::uint32_t a = 4 * ring + k, b = 4 * ring + (k + 1) % 4;
      bar.triangles.push_back({a, b, b + 4});
      bar.triangles.push_back({a, b + 4, a + 4});
    }
  }
  bar.triangles.push_back({0, 2, 1});
  bar.triangles.push_back({0, 3, 2});
  bar.triangles.push_back({8, 9, 10});
  bar.triangles.push_back({8, 10, 11});
  return bar;
}

// Quads as OBJ faces would be equally valid; triangles keep the file obvious.
inline std::string WriteBarObj(const std::string & path)
{
  const Bar bar = MakeBar();
  std::ofstream out(path);
  out.precision(9);
  for (const auto & v : bar.vertices) {out << "v " << v[0] << ' ' << v[1] << ' ' << v[2] << '\n';}
  for (const auto & t : bar.triangles) {
    out << "f " << t[0] + 1 << ' ' << t[1] + 1 << ' ' << t[2] + 1 << '\n';
  }
  return path;
}

// The bar lying flat along the image x axis, its top face (+z) towards the camera.
inline Rigid TruePose()
{
  Rigid pose;
  pose.rotation = {1.0, 0.0, 0.0, 0.0, -1.0, 0.0, 0.0, 0.0, -1.0};
  pose.translation = {0.0, 0.0, kPartDistance};
  return pose;
}

// End to end: 180 degrees about the part z axis through the bounding-box centre (the origin).
inline Rigid BarAmbiguity()
{
  return AmbiguityFromAxisAngle({0.0, 0.0, 1.0}, 180.0, {0.0, 0.0, 0.0});
}

inline Intrinsics CameraIntrinsics() {return {kFx, kFy, kCx, kCy};}

struct Observation
{
  std::vector<float> depth;          // kWidth x kHeight, metres
  std::vector<std::uint8_t> mask;    // 255 where the bar is the first surface
  PixelBox box{kWidth, kHeight, 0, 0};
};

inline std::array<double, 3> Transform(const Rigid & t, const std::array<double, 3> & p)
{
  const auto & r = t.rotation;
  return {r[0] * p[0] + r[1] * p[1] + r[2] * p[2] + t.translation[0],
    r[3] * p[0] + r[4] * p[1] + r[5] * p[2] + t.translation[1],
    r[6] * p[0] + r[7] * p[1] + r[8] * p[2] + t.translation[2]};
}

// Ray from the camera centre along g = ((u - cx) / fx, (v - cy) / fy, 1): returns z of the hit.
inline double RayTriangleZ(
  const std::array<double, 3> & g, const std::array<double, 3> & a,
  const std::array<double, 3> & b, const std::array<double, 3> & c)
{
  const std::array<double, 3> e1{b[0] - a[0], b[1] - a[1], b[2] - a[2]};
  const std::array<double, 3> e2{c[0] - a[0], c[1] - a[1], c[2] - a[2]};
  const std::array<double, 3> p{g[1] * e2[2] - g[2] * e2[1], g[2] * e2[0] - g[0] * e2[2],
    g[0] * e2[1] - g[1] * e2[0]};
  const double det = e1[0] * p[0] + e1[1] * p[1] + e1[2] * p[2];
  const double none = std::numeric_limits<double>::infinity();
  if (std::abs(det) < 1e-15) {return none;}
  const std::array<double, 3> s{-a[0], -a[1], -a[2]};
  const double u = (s[0] * p[0] + s[1] * p[1] + s[2] * p[2]) / det;
  if (u < 0.0 || u > 1.0) {return none;}
  const std::array<double, 3> q{s[1] * e1[2] - s[2] * e1[1], s[2] * e1[0] - s[0] * e1[2],
    s[0] * e1[1] - s[1] * e1[0]};
  const double v = (g[0] * q[0] + g[1] * q[1] + g[2] * q[2]) / det;
  if (v < 0.0 || u + v > 1.0) {return none;}
  const double t = (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]) / det;
  return t > 0.0 ? t : none;  // g.z = 1, so t is the depth
}

inline Observation Observe(const Rigid & pose)
{
  const Bar bar = MakeBar();
  std::vector<std::array<double, 3>> posed;
  for (const auto & v : bar.vertices) {posed.push_back(Transform(pose, v));}
  Observation obs;
  obs.depth.assign(kWidth * kHeight, static_cast<float>(kTable));
  obs.mask.assign(kWidth * kHeight, 0);
  for (std::uint32_t v = 0; v < kHeight; ++v) {
    for (std::uint32_t u = 0; u < kWidth; ++u) {
      const std::array<double, 3> g{(u - kCx) / kFx, (v - kCy) / kFy, 1.0};
      double nearest = std::numeric_limits<double>::infinity();
      for (const auto & t : bar.triangles) {
        nearest = std::min(nearest, RayTriangleZ(g, posed[t[0]], posed[t[1]], posed[t[2]]));
      }
      if (nearest < kTable) {
        obs.depth[v * kWidth + u] = static_cast<float>(nearest);
        obs.mask[v * kWidth + u] = 255;
        obs.box.u0 = std::min(obs.box.u0, u);
        obs.box.v0 = std::min(obs.box.v0, v);
        obs.box.u1 = std::max(obs.box.u1, u + 1);
        obs.box.v1 = std::max(obs.box.v1, v + 1);
      }
    }
  }
  return obs;
}

}  // namespace manyforge::perception::verification::test
