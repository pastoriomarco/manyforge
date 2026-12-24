#include "self_filter.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <memory>
#include <numbers>

namespace manyforge::occupancy_map {

struct SelfFilterTestAccess {
  static auto Hull(const SelfFilter &filter, std::size_t index) {
    return filter.masks_.at(index).hull;
  }
};

namespace {

constexpr double kHalfRootTwo = std::numbers::sqrt2 / 2;
constexpr core::Pose3DTO kQuarterTurn{{10, 0, 0},
                                      {0, 0, kHalfRootTwo, kHalfRootTwo}};

TEST(SelfFilterTest, RotatedBoxAndCylinderUseBodyAxes) {
  SelfFilter filter;
  const std::array box{Body{Box{{4, 1, 1}}, kQuarterTurn}};
  ASSERT_TRUE(filter.Prepare(box, 0, 1));
  EXPECT_TRUE(filter.Contains({10, 1, 0}));
  EXPECT_FALSE(filter.Contains({11, 0, 0}));

  const std::array cylinder{
      Body{Cylinder{0.5, 4}, {{}, {0, kHalfRootTwo, 0, kHalfRootTwo}}}};
  ASSERT_TRUE(filter.Prepare(cylinder, 0, 1));
  EXPECT_TRUE(filter.Contains({1, 0, 0}));
  EXPECT_FALSE(filter.Contains({0, 0, 1}));
}

TEST(SelfFilterTest, RotatedOffsetHullExcludesEmptyBoxCorners) {
  // Regular tetrahedron centered at local (3,0,0), cell (10,3,0).
  constexpr std::array points{Point{4, 1, 1}, Point{4, -1, -1}, Point{2, 1, -1},
                              Point{2, -1, 1}};
  constexpr std::array<std::array<std::uint32_t, 3>, 4> faces{
      {{0, 1, 2}, {0, 1, 3}, {0, 2, 3}, {1, 2, 3}}};
  const std::array bodies{Body{Mesh{points, faces}, kQuarterTurn}};
  SelfFilter filter;
  ASSERT_TRUE(filter.Prepare(bodies, 0, 1));
  EXPECT_TRUE(filter.Contains({10, 3, 0}));
  EXPECT_TRUE(filter.Contains({9.2, 3.8, 0.8}));
  EXPECT_FALSE(filter.Contains({9.2, 3.8, -0.8}));
  EXPECT_FALSE(filter.Contains({13, 0, 0}));

  // Radial padding adds 0.25 per coordinate to each scaled vertex.
  ASSERT_TRUE(filter.Prepare(bodies, std::sqrt(3.0) / 4, 1.5));
  EXPECT_TRUE(filter.Contains({10, 4.7, 0}));
  EXPECT_FALSE(filter.Contains({10, 4.8, 0}));
  EXPECT_FALSE(filter.Contains({9.2, 3.8, -0.8}));
}

TEST(SelfFilterTest, FlatMeshDoesNotDefineASolidMask) {
  constexpr std::array points{Point{0, 0, 0}, Point{1, 0, 0}, Point{0, 1, 0},
                              Point{1, 1, 0}};
  constexpr std::array<std::array<std::uint32_t, 3>, 2> faces{
      {{0, 1, 2}, {1, 2, 3}}};
  const std::array bodies{Body{Mesh{points, faces}, {}}};
  SelfFilter filter;
  EXPECT_FALSE(filter.Prepare(bodies, 0.1, 1));
}

struct Geometry {
  std::array<Point, 4> points{{{4, 1, 1}, {4, -1, -1}, {2, 1, -1}, {2, -1, 1}}};
  std::array<std::array<std::uint32_t, 3>, 4> faces{
      {{0, 1, 2}, {0, 1, 3}, {0, 2, 3}, {1, 2, 3}}};
};

TEST(SelfFilterTest, ReusesImmutableHullAcrossInstancesPosesAndOrder) {
  SelfFilter filter;
  std::weak_ptr<const Geometry> lifetime;
  {
    const auto geometry = std::make_shared<const Geometry>();
    lifetime = geometry;
    const Mesh mesh{geometry->points, geometry->faces, geometry};
    const Body robot{mesh, {}};
    const Body scene{mesh, kQuarterTurn, false};
    const Body sphere{Sphere{0.25}, {}};
    ASSERT_TRUE(filter.Prepare(std::array{robot, sphere}, 0, 1));
    const auto first = SelfFilterTestAccess::Hull(filter, 0);
    ASSERT_TRUE(first);
    ASSERT_TRUE(filter.Prepare(std::array{sphere, scene, robot}, 0, 1));
    EXPECT_EQ(first, SelfFilterTestAccess::Hull(filter, 1));
    EXPECT_EQ(first, SelfFilterTestAccess::Hull(filter, 2));
    ASSERT_EQ(filter.Bounds().size(), 3U);
    EXPECT_NEAR(filter.Bounds()[1][0].x_m, 9.0, 1e-12);
    EXPECT_NEAR(filter.Bounds()[1][1].y_m, 4.0, 1e-12);
    EXPECT_TRUE(filter.Contains({10, 3, 0}));
    EXPECT_FALSE(filter.ContainsRobot(1, {10, 3, 0}));
    EXPECT_TRUE(filter.ContainsRobot(2, {3, 0, 0}));
    EXPECT_FALSE(filter.ContainsRobot(0, {3, 0, 0}));

    ASSERT_TRUE(filter.Prepare(std::array{robot}, 0.1, 1));
    const auto padded = SelfFilterTestAccess::Hull(filter, 0);
    EXPECT_NE(first, padded);
    ASSERT_TRUE(filter.Prepare(std::array{robot}, 0.1, 2));
    EXPECT_NE(padded, SelfFilterTestAccess::Hull(filter, 0));
  }
  EXPECT_FALSE(lifetime.expired());
  ASSERT_TRUE(filter.Prepare({}, 0, 1));
  EXPECT_TRUE(lifetime.expired());
}

TEST(SelfFilterTest, BorrowedMeshComparedByValueEvenAtSameAddress) {
  SelfFilter filter;
  Geometry geometry;
  const std::array bodies{Body{Mesh{geometry.points, geometry.faces}, {}}};
  ASSERT_TRUE(filter.Prepare(bodies, 0, 1));
  const auto initial = SelfFilterTestAccess::Hull(filter, 0);
  ASSERT_TRUE(filter.Prepare(bodies, 0, 1));
  EXPECT_EQ(initial, SelfFilterTestAccess::Hull(filter, 0));
  for (auto &point : geometry.points) {
    point.x_m += 10;
  }
  ASSERT_TRUE(filter.Prepare(bodies, 0, 1));
  EXPECT_NE(initial, SelfFilterTestAccess::Hull(filter, 0));
  EXPECT_FALSE(filter.Contains({3, 0, 0}));
  EXPECT_TRUE(filter.Contains({13, 0, 0}));
  geometry.faces[0][0] = 4;
  EXPECT_FALSE(filter.Prepare(bodies, 0, 1));
  EXPECT_TRUE(filter.Bounds().empty());
}

} // namespace
} // namespace manyforge::occupancy_map
