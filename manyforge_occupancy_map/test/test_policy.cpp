#include <manyforge_occupancy_map/occupancy_map.hpp>

#include <gtest/gtest.h>

#include <array>
#include <limits>
#include <utility>

namespace manyforge::occupancy_map {
namespace {

Config PolicyConfig(std::size_t max_nodes = 512) {
  return {"cell", 0.25, {0.0, 0.0, 0.0}, {1.0, 1.0, 1.0}, max_nodes, 4};
}

const octomap::OcTreeNode *Node(const Snapshot &snapshot, Point point) {
  return snapshot.tree->search(point.x_m, point.y_m, point.z_m);
}

bool Occupied(const Snapshot &snapshot, Point point) {
  const auto *node = Node(snapshot, point);
  return node && snapshot.tree->isNodeOccupied(node);
}

void ExpectEquivalent(const Map &fast, const Map &constrained) {
  const auto left = fast.Read();
  const auto right = constrained.Read();
  ASSERT_EQ(left->revision, right->revision);
  ASSERT_EQ(left->stamp_ns, right->stamp_ns);
  ASSERT_EQ(left->tree->size(), right->tree->size());
  auto a = left->tree->begin_leafs();
  auto b = right->tree->begin_leafs();
  for (; a != left->tree->end_leafs(); ++a, ++b) {
    ASSERT_NE(b, right->tree->end_leafs());
    EXPECT_EQ(a.getKey(), b.getKey());
    EXPECT_EQ(a.getDepth(), b.getDepth());
    EXPECT_FLOAT_EQ(a->getLogOdds(), b->getLogOdds());
    EXPECT_EQ(left->tree->isNodeOccupied(*a), right->tree->isNodeOccupied(*b));
  }
  EXPECT_EQ(b, right->tree->end_leafs());
  EXPECT_EQ(fast.ExpiredNodes(), constrained.ExpiredNodes());
  EXPECT_EQ(fast.EvictedNodes(), constrained.EvictedNodes());
}

TEST(OccupancyProbabilityPolicy, RefusesInvalidSensorModels) {
  using Field = double Config::*;
  constexpr std::array invalid{
      std::pair<Field, double>{&Config::prob_hit, 0.4},
      std::pair<Field, double>{&Config::prob_miss, 0.6},
      std::pair<Field, double>{&Config::clamp_min, 0.0},
      std::pair<Field, double>{&Config::clamp_max, 1.0},
      std::pair<Field, double>{&Config::occupancy_threshold, 0.99},
      std::pair<Field, double>{&Config::prob_hit,
                               std::numeric_limits<double>::quiet_NaN()},
  };
  for (const auto &[field, value] : invalid) {
    auto config = PolicyConfig();
    config.*field = value;
    const auto result = Map::Create(config);
    ASSERT_TRUE(std::holds_alternative<Error>(result));
    EXPECT_EQ(std::get<Error>(result), Error::kInvalidConfiguration);
  }
  auto config = PolicyConfig();
  config.clamp_min = 0.8;
  config.clamp_max = 0.2;
  const auto result = Map::Create(config);
  ASSERT_TRUE(std::holds_alternative<Error>(result));
  EXPECT_EQ(std::get<Error>(result), Error::kInvalidConfiguration);
}

TEST(OccupancyProbabilityPolicy, PublishedTreeUsesConfiguredThresholdAndClamp) {
  constexpr Point hit{0.125, 0.125, 0.125};
  auto config = PolicyConfig();
  config.prob_hit = 0.6;
  config.occupancy_threshold = 0.65;
  config.clamp_max = 0.7;
  auto result = Map::Create(config);
  ASSERT_TRUE(std::holds_alternative<std::unique_ptr<Map>>(result));
  auto &map = *std::get<std::unique_ptr<Map>>(result);
  Updater camera(map, SensorConfig{3.0});
  ASSERT_EQ(camera.Insert(hit, std::array{hit}, {}, 10), Error::kNone);
  const auto first = map.Read();
  ASSERT_NE(Node(*first, hit), nullptr);
  EXPECT_FALSE(Occupied(*first, hit));
  ASSERT_EQ(camera.Insert(hit, std::array{hit}, {}, 11), Error::kNone);
  EXPECT_TRUE(Occupied(*map.Read(), hit));
  ASSERT_EQ(camera.Insert(hit, std::array{hit}, {}, 12), Error::kNone);
  const auto capped = map.Read();
  ASSERT_NE(Node(*capped, hit), nullptr);
  EXPECT_NEAR(Node(*capped, hit)->getOccupancy(), 0.7, 1e-6);
}

TEST(OccupancyCapacityPolicy,
     CeilingFastPathMatchesConstrainedSplitAndMergeReplay) {
  // Four voxels per axis occupy 15 shared ancestors, 8 branches and 64 leaves.
  auto config = PolicyConfig(87);
  config.publish_period_ns = 5;
  config.expire_after_ns = 50;
  config.clamp_max = 0.8;
  config.capacity_policy = CapacityPolicy::kRefuse;
  auto wide = Map::Create(config);
  config.max_nodes =
      64; // Below the full-cell ceiling, above this replay's needs.
  auto narrow = Map::Create(config);
  ASSERT_TRUE(std::holds_alternative<std::unique_ptr<Map>>(wide));
  ASSERT_TRUE(std::holds_alternative<std::unique_ptr<Map>>(narrow));
  auto &fast = *std::get<std::unique_ptr<Map>>(wide);
  auto &constrained = *std::get<std::unique_ptr<Map>>(narrow);
  Updater fast_camera(fast, SensorConfig{3.0});
  Updater constrained_camera(constrained, SensorConfig{3.0});
  constexpr Point origin{0.125, 0.125, 0.125};
  constexpr Point outside_cube{0.625, 0.125, 0.125};
  std::array<Point, 8> cube;
  for (std::size_t i = 0; i < cube.size(); ++i) {
    cube[i] = {i & 1 ? 0.375 : 0.125, i & 2 ? 0.375 : 0.125,
               i & 4 ? 0.375 : 0.125};
  }
  const auto insert = [&](std::span<const Point> points, std::int64_t stamp) {
    EXPECT_EQ(fast_camera.Insert(origin, points, {}, stamp), Error::kNone);
    EXPECT_EQ(constrained_camera.Insert(origin, points, {}, stamp),
              Error::kNone);
  };
  const auto publish = [&](std::int64_t now) {
    EXPECT_EQ(fast.PublishDue(now), Error::kNone);
    EXPECT_EQ(constrained.PublishDue(now), Error::kNone);
    ExpectEquivalent(fast, constrained);
  };

  insert(cube, 10);
  insert(cube, 11);
  publish(15);
  const auto merged_size = fast.Read()->tree->size();
  insert(std::array{outside_cube}, 16);
  publish(20);
  const auto split_size = fast.Read()->tree->size();
  EXPECT_GT(split_size, merged_size);
  insert(cube, 21);
  insert(cube, 22);
  publish(25);
  EXPECT_LT(fast.Read()->tree->size(), split_size);
  EXPECT_EQ(fast.EvictedNodes(), 0U);
  publish(80);
  EXPECT_GT(fast.ExpiredNodes(), 0U);
  EXPECT_FALSE(Occupied(*fast.Read(), origin));
}

TEST(OccupancyVolumePolicy, ClearsKnownRobotVolumeClippedToCellWithNoPoints) {
  constexpr Point in_mask{0.875, 0.125, 0.125};
  constexpr Point outside_mask{0.625, 0.125, 0.125};
  constexpr Point unknown{0.875, 0.375, 0.125};
  constexpr Point outside_bounds{1.125, 0.125, 0.125};
  auto result = Map::Create(PolicyConfig());
  ASSERT_TRUE(std::holds_alternative<std::unique_ptr<Map>>(result));
  auto &map = *std::get<std::unique_ptr<Map>>(result);
  Updater camera(map, SensorConfig{3.0});
  ASSERT_EQ(
      camera.Insert(outside_mask, std::array{outside_mask, in_mask}, {}, 10),
      Error::kNone);
  const auto before = map.Read();
  ASSERT_TRUE(Occupied(*before, in_mask));
  ASSERT_TRUE(Occupied(*before, outside_mask));

  const std::array robot{Body{Box{{0.4, 0.6, 0.25}}, {{1.0, 0.25, 0.125}, {}}}};
  ASSERT_EQ(camera.Insert(outside_mask, {}, robot, 11), Error::kNone);
  const auto cleared = map.Read();
  ASSERT_NE(Node(*cleared, in_mask), nullptr);
  EXPECT_FALSE(Occupied(*cleared, in_mask));
  EXPECT_TRUE(Occupied(*cleared, outside_mask));
  EXPECT_EQ(Node(*cleared, unknown), nullptr);
  EXPECT_EQ(Node(*cleared, outside_bounds), nullptr);
  EXPECT_TRUE(Occupied(*before, in_mask));
}

TEST(OccupancyVolumePolicy, SceneClearingIsIndependentOfRobotClearing) {
  constexpr Point hit{0.375, 0.125, 0.125};
  constexpr Point neighbour{0.625, 0.125, 0.125};
  for (const bool robot : {false, true}) {
    auto config = PolicyConfig();
    config.clear_robot_volume = false;
    auto result = Map::Create(config);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<Map>>(result));
    auto &map = *std::get<std::unique_ptr<Map>>(result);
    Updater camera(map, SensorConfig{3.0, 0.3});
    ASSERT_EQ(camera.Insert(hit, std::array{hit, neighbour}, {}, 10), Error::kNone);
    ASSERT_TRUE(Occupied(*map.Read(), hit));
    ASSERT_TRUE(Occupied(*map.Read(), neighbour));
    const std::array mask{Body{Sphere{0.1}, {hit, {}}, robot}};
    ASSERT_EQ(camera.Insert(hit, {}, mask, 11), Error::kNone);
    EXPECT_EQ(Occupied(*map.Read(), hit), robot);
    EXPECT_TRUE(Occupied(*map.Read(), neighbour)); // Inside padding only.
    ASSERT_EQ(camera.Insert(hit, std::array{hit}, mask, 12), Error::kNone);
    EXPECT_FALSE(Occupied(*map.Read(), hit));
  }
}

TEST(OccupancyVolumePolicy, ScenePublicationWaitsForAPinAndKeepsImageTime) {
  auto config = PolicyConfig();
  config.max_snapshots = 2;
  config.publish_period_ns = 100;
  auto result = Map::Create(config);
  ASSERT_TRUE(std::holds_alternative<std::unique_ptr<Map>>(result));
  auto &map = *std::get<std::unique_ptr<Map>>(result);
  auto pinned = map.Read();
  Updater camera(map, SensorConfig{3.0});
  constexpr Point hit{0.375, 0.125, 0.125};
  constexpr Point neighbour{0.625, 0.125, 0.125};
  const std::array scene{Body{Sphere{0.1}, {hit, {}}, false}};
  ASSERT_EQ(camera.Insert(hit, std::array{hit}, {}, 10), Error::kNone);
  ASSERT_EQ(camera.Insert(neighbour, std::array{neighbour}, {}, 11), Error::kNone);
  const auto before = map.Read();
  EXPECT_FALSE(map.ClearScene(scene).has_value());
  EXPECT_EQ(map.Read(), before);
  pinned.reset();
  ASSERT_EQ(map.ClearScene(scene), Error::kNone);
  const auto after = map.Read();
  EXPECT_TRUE(Occupied(*before, hit));
  EXPECT_FALSE(Occupied(*after, hit));
  EXPECT_TRUE(Occupied(*after, neighbour));
  EXPECT_EQ(after->stamp_ns, 11);
  EXPECT_EQ(after->revision, before->revision + 1);
  EXPECT_EQ(map.ClearScene(scene), Error::kNone);
  EXPECT_EQ(map.Read(), after);
}

TEST(OccupancyVolumePolicy, MaskAndImageBothClearOnlyTouchingSceneCubes) {
  constexpr Point hit{0.375, 0.125, 0.125};
  for (const bool immediate : {false, true}) {
    auto result = Map::Create(PolicyConfig());
    auto &map = *std::get<std::unique_ptr<Map>>(result);
    Updater camera(map, SensorConfig{3.0, 0.05});
    ASSERT_EQ(camera.Insert(hit, std::array{hit}, {}, 10), Error::kNone);
    const auto apply = [&](double x, bool robot, int stamp) {
      const std::array mask{Body{Sphere{0.125}, {{x, 0.125, 0.125}, {}}, robot}};
      if (immediate && !robot)
        EXPECT_EQ(map.ClearScene(mask), Error::kNone);
      else
        EXPECT_EQ(camera.Insert(hit, {}, mask, stamp), Error::kNone);
    };
    apply(0.62501, false, 11); // 10 micrometres clear, within padding.
    EXPECT_TRUE(Occupied(*map.Read(), hit));
    apply(0.6, true, 12); // Robot still clears centres only.
    EXPECT_TRUE(Occupied(*map.Read(), hit));
    apply(0.625, false, 13); // Exact face contact at x = 0.5.
    EXPECT_FALSE(Occupied(*map.Read(), hit));
  }
}

TEST(OccupancyVolumePolicy, PartialPrunedLeafClearsOnlyUnpaddedCentres) {
  auto result = Map::Create(PolicyConfig());
  auto &map = *std::get<std::unique_ptr<Map>>(result);
  Updater camera(map, SensorConfig{3.0, 0.3});
  std::array<Point, 8> cube;
  for (unsigned i = 0; i < 8; ++i)
    cube[i] = {i & 1 ? 0.375 : 0.125, i & 2 ? 0.375 : 0.125,
               i & 4 ? 0.375 : 0.125};
  ASSERT_EQ(camera.Insert(cube[0], cube, {}, 10), Error::kNone);
  const auto before = map.Read();
  ASSERT_EQ(before->tree->size(), 16U);
  const std::array robot{Body{Sphere{0.1}, {cube[0], {}}}};
  ASSERT_EQ(camera.Insert(cube[0], {}, robot, 11), Error::kNone);
  const auto after = map.Read();
  ASSERT_NE(Node(*after, cube[0]), nullptr);
  EXPECT_FLOAT_EQ(Node(*after, cube[0])->getLogOdds(),
                  after->tree->getClampingThresMinLog());
  for (unsigned i = 1; i < 8; ++i)
    EXPECT_TRUE(Occupied(*after, cube[i]));
  EXPECT_TRUE(Occupied(*before, cube[0]));
}
} // namespace
} // namespace manyforge::occupancy_map
