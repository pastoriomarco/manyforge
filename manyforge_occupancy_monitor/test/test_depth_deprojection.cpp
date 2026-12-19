#include <gtest/gtest.h>

#include <manyforge_occupancy_monitor/depth_deprojection.hpp>

#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

namespace manyforge::occupancy_monitor {
namespace {

std::vector<std::uint8_t> Millimetres(const std::vector<std::uint16_t> &values,
                                      const bool big_endian = false) {
  std::vector<std::uint8_t> bytes(values.size() * 2U);
  for (std::size_t index = 0; index != values.size(); ++index) {
    auto value = values[index];
    if (big_endian != (std::endian::native == std::endian::big)) value = __builtin_bswap16(value);
    std::memcpy(bytes.data() + 2U * index, &value, 2U);
  }
  return bytes;
}

DepthImageView View(const std::vector<std::uint8_t> &bytes, std::uint32_t width,
                    std::uint32_t height, bool big_endian = false) {
  return {width, height, width * 2U, DepthEncoding::kMillimetres16, big_endian, bytes};
}

const core::Pose3DTO kIdentity{};

TEST(DepthDeprojection, KnowsTheDepthEncodings) {
  EXPECT_EQ(DepthEncodingOf("16UC1"), DepthEncoding::kMillimetres16);
  EXPECT_EQ(DepthEncodingOf("mono16"), DepthEncoding::kMillimetres16);
  EXPECT_EQ(DepthEncodingOf("32FC1"), DepthEncoding::kMetres32);
  EXPECT_FALSE(DepthEncodingOf("rgb8").has_value());
}

TEST(DepthDeprojection, DeprojectsThroughThePinholeAndSkipsMissingReturns) {
  // 2x2, principal point at pixel (0, 0): pixel (1, 1) at 2 m is (1, 1, 2)
  // with f = 2.
  const auto bytes = Millimetres({1000, 0, 0, 2000});
  std::vector<core::Vector3DTO> points;
  ASSERT_EQ(Deproject(View(bytes, 2, 2), {2.0, 2.0, 0.0, 0.0, 2, 2}, {}, kIdentity, points),
            DeprojectionError::kNone);
  ASSERT_EQ(points.size(), 2U);
  EXPECT_DOUBLE_EQ(points[0].z_m, 1.0);
  EXPECT_DOUBLE_EQ(points[0].x_m, 0.0);
  EXPECT_DOUBLE_EQ(points[1].x_m, 1.0);
  EXPECT_DOUBLE_EQ(points[1].y_m, 1.0);
  EXPECT_DOUBLE_EQ(points[1].z_m, 2.0);
}

TEST(DepthDeprojection, DecimatesInTwoDimensionsAndDropsNearReturns) {
  // 4x4 at 1 m; decimation 2 keeps (0,0), (2,0), (0,2), (2,2).
  const auto bytes = Millimetres(std::vector<std::uint16_t>(16, 1000));
  std::vector<core::Vector3DTO> points;
  DepthSampling sampling;
  sampling.decimation = 2;
  ASSERT_EQ(Deproject(View(bytes, 4, 4), {1.0, 1.0, 0.0, 0.0, 4, 4}, sampling, kIdentity, points),
            DeprojectionError::kNone);
  ASSERT_EQ(points.size(), 4U);
  EXPECT_DOUBLE_EQ(points[1].x_m, 2.0);
  EXPECT_DOUBLE_EQ(points[2].y_m, 2.0);
  sampling.min_range_m = 1.5;
  ASSERT_EQ(Deproject(View(bytes, 4, 4), {1.0, 1.0, 0.0, 0.0, 4, 4}, sampling, kIdentity, points),
            DeprojectionError::kNone);
  EXPECT_TRUE(points.empty());
}

TEST(DepthDeprojection, LeavesOutFlyingPixels) {
  // 3x1: a 1.5 m pixel between two 1 m pixels is an edge artefact.
  const auto bytes = Millimetres({1000, 1500, 1000});
  std::vector<core::Vector3DTO> points;
  DepthSampling sampling;
  sampling.edge_jump_ratio = 0.1;
  ASSERT_EQ(Deproject(View(bytes, 3, 1), {1.0, 1.0, 0.0, 0.0, 3, 1}, sampling, kIdentity, points),
            DeprojectionError::kNone);
  // Every pixel has a neighbour 50 cm away: all three are on the edge.
  EXPECT_TRUE(points.empty());
  sampling.edge_jump_ratio = 0.0;
  ASSERT_EQ(Deproject(View(bytes, 3, 1), {1.0, 1.0, 0.0, 0.0, 3, 1}, sampling, kIdentity, points),
            DeprojectionError::kNone);
  EXPECT_EQ(points.size(), 3U);
}

TEST(DepthDeprojection, ReadsBigEndianAndFloatImages) {
  const auto big = Millimetres({1234}, true);
  std::vector<core::Vector3DTO> points;
  ASSERT_EQ(Deproject(View(big, 1, 1, true), {1.0, 1.0, 0.0, 0.0, 1, 1}, {}, kIdentity, points),
            DeprojectionError::kNone);
  ASSERT_EQ(points.size(), 1U);
  EXPECT_DOUBLE_EQ(points[0].z_m, 1.234);

  const float metres[2] = {0.75F, std::numeric_limits<float>::quiet_NaN()};
  std::vector<std::uint8_t> bytes(sizeof(metres));
  std::memcpy(bytes.data(), metres, sizeof(metres));
  const DepthImageView view{2, 1, 8, DepthEncoding::kMetres32, false, bytes};
  ASSERT_EQ(Deproject(view, {1.0, 1.0, 0.0, 0.0, 2, 1}, {}, kIdentity, points),
            DeprojectionError::kNone);
  ASSERT_EQ(points.size(), 1U);
  EXPECT_DOUBLE_EQ(points[0].z_m, 0.75);
}

TEST(DepthDeprojection, RefusesMismatchedSizesAndIntrinsics) {
  const auto bytes = Millimetres({1000, 1000});
  std::vector<core::Vector3DTO> points;
  EXPECT_EQ(Deproject(View(bytes, 2, 1), {1.0, 1.0, 0.0, 0.0, 4, 1}, {}, kIdentity, points),
            DeprojectionError::kSizeMismatch);
  EXPECT_EQ(Deproject(View(bytes, 2, 2), {1.0, 1.0, 0.0, 0.0, 2, 2}, {}, kIdentity, points),
            DeprojectionError::kSizeMismatch);
  EXPECT_EQ(Deproject(View(bytes, 2, 1), {0.0, 1.0, 0.0, 0.0, 2, 1}, {}, kIdentity, points),
            DeprojectionError::kInvalidIntrinsics);
}

TEST(DepthDeprojection, MovesPointsIntoTheCellFrame) {
  // Optical +z (the depth axis) turned onto cell +x (90 degrees about y),
  // camera at (0, 0, 1).
  const double half = std::sqrt(0.5);
  const core::Pose3DTO pose{{0.0, 0.0, 1.0}, {0.0, half, 0.0, half}};
  const auto bytes = Millimetres({2000});
  std::vector<core::Vector3DTO> points;
  ASSERT_EQ(Deproject(View(bytes, 1, 1), {1.0, 1.0, 0.0, 0.0, 1, 1}, {}, pose, points),
            DeprojectionError::kNone);
  ASSERT_EQ(points.size(), 1U);
  EXPECT_NEAR(points[0].x_m, 2.0, 1e-12);
  EXPECT_NEAR(points[0].y_m, 0.0, 1e-12);
  EXPECT_NEAR(points[0].z_m, 1.0, 1e-12);
  const auto twice = Compose(pose, pose);
  EXPECT_NEAR(twice.position_m.x_m, 1.0, 1e-12);  // R(0,0,1) = (1,0,0)
  EXPECT_NEAR(twice.position_m.z_m, 1.0, 1e-12);
  EXPECT_NEAR(twice.orientation.y, 1.0, 1e-12);   // 180 degrees about y
}

}  // namespace
}  // namespace manyforge::occupancy_monitor
