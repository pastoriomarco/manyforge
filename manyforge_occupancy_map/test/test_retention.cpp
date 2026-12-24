#include <manyforge_occupancy_map/occupancy_map.hpp>

#include <gtest/gtest.h>

#include <array>
#include <utility>

namespace manyforge::occupancy_map {
namespace {

constexpr Point kFirst{0.125, 0.125, 0.125};
constexpr Point kSecond{0.375, 0.125, 0.125};
constexpr Point kThird{0.125, 0.375, 0.125};
constexpr Point kOtherOctant{-0.125, 0.125, 0.125};

class OccupancyRetentionTest : public testing::Test {
protected:
  Config config{"cell", 0.25, {-2.0, -2.0, -2.0}, {2.0, 2.0, 2.0}, 512, 4};
  std::unique_ptr<Map> map;

  void Create() {
    auto result = Map::Create(config);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<Map>>(result));
    map = std::get<std::unique_ptr<Map>>(std::move(result));
  }

  static const octomap::OcTreeNode *Node(const Snapshot &snapshot,
                                         Point point) {
    return snapshot.tree->search(point.x_m, point.y_m, point.z_m);
  }

  static bool Occupied(const Snapshot &snapshot, Point point) {
    const auto *node = Node(snapshot, point);
    return node && snapshot.tree->isNodeOccupied(node);
  }

  static Error Hit(Updater &camera, Point point, std::int64_t stamp) {
    return camera.Insert(point, std::array{point}, {}, stamp);
  }
};

TEST_F(OccupancyRetentionTest, ExpiryIsInclusiveAndRunsWithoutANewCloud) {
  config.expire_after_ns = 10;
  ASSERT_NO_FATAL_FAILURE(Create());
  Updater camera(*map, SensorConfig{3.0});
  // The ray records kFirst as free and kSecond as occupied.
  ASSERT_EQ(camera.Insert(kFirst, std::array{kSecond}, {}, 10), Error::kNone);
  ASSERT_EQ(Hit(camera, kThird, 15), Error::kNone);
  const auto before = map->Read();
  ASSERT_TRUE(Occupied(*before, kSecond));
  ASSERT_TRUE(Occupied(*before, kThird));
  ASSERT_EQ(map->PublishDue(19), Error::kNone);
  EXPECT_EQ(map->Read(), before);
  EXPECT_EQ(map->ExpiredNodes(), 0U);

  ASSERT_EQ(map->PublishDue(20), Error::kNone);
  const auto changed = map->Read();
  EXPECT_EQ(changed->revision, before->revision + 1U);
  EXPECT_EQ(Node(*changed, kSecond), nullptr);
  ASSERT_NE(Node(*changed, kFirst), nullptr);
  EXPECT_FALSE(Occupied(*changed, kFirst));
  EXPECT_TRUE(Occupied(*changed, kThird));
  EXPECT_TRUE(Occupied(*before, kSecond));
  EXPECT_EQ(map->ExpiredNodes(), 1U);

  ASSERT_EQ(map->PublishDue(25), Error::kNone);
  EXPECT_EQ(Node(*map->Read(), kThird), nullptr);
  EXPECT_EQ(map->ExpiredNodes(), 2U);
  EXPECT_EQ(map->EvictedNodes(), 0U);
}

TEST_F(OccupancyRetentionTest, PermanentOccupiedSpaceDoesNotExpire) {
  ASSERT_NO_FATAL_FAILURE(Create());
  Updater camera(*map, SensorConfig{3.0});
  ASSERT_EQ(Hit(camera, kFirst, 10), Error::kNone);
  const auto before = map->Read();
  ASSERT_EQ(map->PublishDue(1'000'000'000'000), Error::kNone);
  EXPECT_EQ(map->Read(), before);
  EXPECT_TRUE(Occupied(*before, kFirst));
  EXPECT_EQ(map->ExpiredNodes(), 0U);
}

TEST_F(OccupancyRetentionTest,
       ClearResetsObservationStampsAndDiscardsPendingClouds) {
  config.expire_after_ns = 10;
  config.publish_period_ns = 4;
  ASSERT_NO_FATAL_FAILURE(Create());
  Updater camera(*map, SensorConfig{3.0});
  ASSERT_EQ(Hit(camera, kFirst, 10), Error::kNone);
  ASSERT_EQ(Hit(camera, kSecond, 11), Error::kNone);
  ASSERT_EQ(map->Clear(12), Error::kNone);
  EXPECT_EQ(map->Read()->tree->size(), 0U);
  ASSERT_EQ(Hit(camera, kFirst, 13), Error::kNone);
  ASSERT_EQ(map->PublishDue(20), Error::kNone);
  EXPECT_TRUE(Occupied(*map->Read(), kFirst));
  EXPECT_EQ(Node(*map->Read(), kSecond), nullptr);
  EXPECT_EQ(map->ExpiredNodes(), 0U);
  ASSERT_EQ(map->PublishDue(23), Error::kNone);
  EXPECT_EQ(Node(*map->Read(), kFirst), nullptr);
  EXPECT_EQ(map->ExpiredNodes(), 1U);
}

TEST_F(OccupancyRetentionTest,
       EvictionUsesTheMostRecentObservationOfEachOccupiedVoxel) {
  // Eight sibling leaves would prune. Two siblings use 18 nodes.
  config.max_nodes = 18;
  ASSERT_NO_FATAL_FAILURE(Create());
  Updater camera(*map, SensorConfig{3.0});
  ASSERT_EQ(Hit(camera, kFirst, 10), Error::kNone);
  ASSERT_EQ(Hit(camera, kSecond, 11), Error::kNone);
  ASSERT_EQ(Hit(camera, kFirst, 12), Error::kNone);
  ASSERT_EQ(Hit(camera, kThird, 13), Error::kNone);
  const auto snapshot = map->Read();
  EXPECT_TRUE(Occupied(*snapshot, kFirst));
  EXPECT_EQ(Node(*snapshot, kSecond), nullptr);
  EXPECT_TRUE(Occupied(*snapshot, kThird));
  EXPECT_LE(snapshot->tree->size(), config.max_nodes);
  EXPECT_EQ(map->EvictedNodes(), 1U);
  EXPECT_EQ(map->ExpiredNodes(), 0U);
}

TEST_F(OccupancyRetentionTest, EvictionContinuesUntilTheUpdateFits) {
  config.max_nodes = 19;
  ASSERT_NO_FATAL_FAILURE(Create());
  Updater camera(*map, SensorConfig{3.0});
  ASSERT_EQ(Hit(camera, kFirst, 10), Error::kNone);
  ASSERT_EQ(Hit(camera, kSecond, 11), Error::kNone);
  ASSERT_EQ(Hit(camera, kThird, 12), Error::kNone);
  // A leaf in a different root branch fits only after the old branch is gone.
  ASSERT_EQ(Hit(camera, kOtherOctant, 13), Error::kNone);
  const auto snapshot = map->Read();
  EXPECT_TRUE(Occupied(*snapshot, kOtherOctant));
  EXPECT_EQ(Node(*snapshot, kFirst), nullptr);
  EXPECT_EQ(Node(*snapshot, kSecond), nullptr);
  EXPECT_EQ(Node(*snapshot, kThird), nullptr);
  EXPECT_LE(snapshot->tree->size(), config.max_nodes);
  EXPECT_EQ(map->EvictedNodes(), 3U);
}

TEST_F(OccupancyRetentionTest, RefusePreservesWorkingAndPublishedTrees) {
  config.max_nodes = 18;
  config.capacity_policy = CapacityPolicy::kRefuse;
  ASSERT_NO_FATAL_FAILURE(Create());
  Updater camera(*map, SensorConfig{3.0});
  ASSERT_EQ(Hit(camera, kFirst, 10), Error::kNone);
  ASSERT_EQ(Hit(camera, kSecond, 11), Error::kNone);
  const auto before = map->Read();
  EXPECT_EQ(Hit(camera, kThird, 12), Error::kCapacityExceeded);
  EXPECT_EQ(map->Read(), before);
  ASSERT_EQ(Hit(camera, kFirst, 13), Error::kNone);
  const auto after = map->Read();
  EXPECT_EQ(after->revision, before->revision + 1U);
  EXPECT_TRUE(Occupied(*after, kFirst));
  EXPECT_TRUE(Occupied(*after, kSecond));
  EXPECT_EQ(Node(*after, kThird), nullptr);
  EXPECT_EQ(map->EvictedNodes(), 0U);
  EXPECT_EQ(map->ExpiredNodes(), 0U);
}

TEST_F(OccupancyRetentionTest, RepackingPreservesOldAndSaturatedObservations) {
  config.max_nodes = 18;
  config.expire_after_ns = 60;
  ASSERT_NO_FATAL_FAILURE(Create());
  Updater camera(*map, SensorConfig{3.0});
  constexpr std::int64_t start = 1800000000000000000LL;
  ASSERT_EQ(Hit(camera, kFirst, start), Error::kNone);
  for (int i = 1; i <= 50; ++i)
    ASSERT_EQ(Hit(camera, kSecond, start + i), Error::kNone);
  ASSERT_EQ(map->PublishDue(start + 60), Error::kNone);
  EXPECT_EQ(Node(*map->Read(), kFirst), nullptr);
  EXPECT_TRUE(Occupied(*map->Read(), kSecond));
  ASSERT_EQ(map->PublishDue(start + 110), Error::kNone);
  EXPECT_EQ(map->Read()->tree->size(), 0U);
  EXPECT_EQ(map->Read()->collision, nullptr);
  EXPECT_EQ(map->ExpiredNodes(), 2U);
}

} // namespace
} // namespace manyforge::occupancy_map
