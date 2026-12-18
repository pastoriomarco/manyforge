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

// Host-only tests: score formula, transforms, OBJ reading (no GPU needed).

#include <gtest/gtest.h>

#include <cmath>
#include <sstream>

#include "manyforge_perception_provider/verification/flip_check.hpp"
#include "manyforge_perception_provider/verification/obj_mesh.hpp"

namespace manyforge::perception::verification
{
namespace
{

TEST(ScoreCounts, PerfectFitScoresOne)
{
  PixelCounts counts;
  counts.rendered = 500;
  counts.inlier = 400;
  counts.inlier_on_mask = 400;
  counts.mask_with_depth = 400;
  const auto score = ScoreCounts(counts, 80);
  EXPECT_DOUBLE_EQ(score.depth, 1.0);
  EXPECT_DOUBLE_EQ(score.coverage, 1.0);
  EXPECT_DOUBLE_EQ(score.precision, 1.0);
  EXPECT_NEAR(score.score, 1.0, 1e-12);
}

TEST(ScoreCounts, WeightedGeometricMeanOfTheTerms)
{
  PixelCounts counts;
  counts.rendered = 1000;
  counts.inlier = 600;
  counts.behind = 300;
  counts.front_own = 100;
  counts.inlier_on_mask = 480;
  counts.mask_with_depth = 800;
  const auto score = ScoreCounts(counts, 80);
  EXPECT_DOUBLE_EQ(score.depth, 0.6);
  EXPECT_DOUBLE_EQ(score.coverage, 0.6);
  EXPECT_DOUBLE_EQ(score.precision, 0.8);
  const double expected = std::exp(
    (0.45 * std::log(0.6) + 0.30 * std::log(0.6) + 0.15 * std::log(0.8)) / 0.9);
  EXPECT_NEAR(score.score, expected, 1e-12);
}

TEST(ScoreCounts, TooFewRenderedPixelsScoreZero)
{
  PixelCounts counts;
  counts.rendered = 79;
  counts.inlier = 79;
  counts.inlier_on_mask = 79;
  counts.mask_with_depth = 79;
  EXPECT_EQ(ScoreCounts(counts, 80).score, 0.0);
  EXPECT_GT(ScoreCounts(counts, 79).score, 0.99);
}

TEST(Transforms, AmbiguityRotatesAboutThePoint)
{
  const auto flip = AmbiguityFromAxisAngle({0.0, 0.0, 2.0}, 180.0, {0.01, 0.0, 0.0});
  // (0.02, 0.005, 0.003) -> mirrored through the axis x = 0.01, y = 0.
  Rigid point;
  point.translation = {0.02, 0.005, 0.003};
  const auto moved = Compose(flip, point).translation;
  EXPECT_NEAR(moved[0], 0.0, 1e-12);
  EXPECT_NEAR(moved[1], -0.005, 1e-12);
  EXPECT_NEAR(moved[2], 0.003, 1e-12);
  // A half turn is its own inverse.
  const auto twice = Compose(flip, flip);
  for (int k = 0; k < 9; ++k) {EXPECT_NEAR(twice.rotation[k], k % 4 == 0 ? 1.0 : 0.0, 1e-12);}
  for (int k = 0; k < 3; ++k) {EXPECT_NEAR(twice.translation[k], 0.0, 1e-12);}
}

TEST(Transforms, ComposeAppliesRightFirst)
{
  Rigid a;
  a.rotation = {0.0, -1.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0};  // 90 deg about z
  a.translation = {1.0, 0.0, 0.0};
  Rigid b;
  b.translation = {0.0, 2.0, 0.0};
  const auto ab = Compose(a, b);
  EXPECT_NEAR(ab.translation[0], -1.0, 1e-12);
  EXPECT_NEAR(ab.translation[1], 0.0, 1e-12);
  EXPECT_EQ(ab.rotation, a.rotation);
}

TEST(ReadObj, PolygonsAreFanTriangulated)
{
  std::istringstream obj(
    "# quad and triangle\nmtllib x.mtl\nv 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\nvt 0 0\n"
    "vn 0 0 1\nf 1/1/1 2/1/1 3/1/1 4/1/1\nf -4//1 -3//1 -1//1\n");
  const auto read = ReadObj(obj);
  ASSERT_EQ(read.error, ObjError::None);
  EXPECT_EQ(read.mesh.vertices.size(), 12u);
  const std::vector<std::uint32_t> expected{0, 1, 2, 0, 2, 3, 0, 1, 3};
  EXPECT_EQ(read.mesh.triangles, expected);
  EXPECT_EQ(read.mesh.minimum[0], 0.0f);
  EXPECT_EQ(read.mesh.maximum[1], 1.0f);
}

TEST(ReadObj, BadInputIsTyped)
{
  std::istringstream out_of_range("v 0 0 0\nv 1 0 0\nv 1 1 0\nf 1 2 4\n");
  EXPECT_EQ(ReadObj(out_of_range).error, ObjError::Malformed);
  std::istringstream two_vertices("v 0 0 0\nv 1 0 0\nf 1 2\n");
  EXPECT_EQ(ReadObj(two_vertices).error, ObjError::Malformed);
  std::istringstream bad_vertex("v 0 zero 0\n");
  EXPECT_EQ(ReadObj(bad_vertex).error, ObjError::Malformed);
  std::istringstream no_faces("v 0 0 0\n");
  EXPECT_EQ(ReadObj(no_faces).error, ObjError::Empty);
  EXPECT_EQ(ReadObjFile("/nonexistent/flip_check.obj").error, ObjError::Unreadable);
}

}  // namespace
}  // namespace manyforge::perception::verification
