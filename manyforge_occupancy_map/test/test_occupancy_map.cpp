#include <manyforge_occupancy_map/occupancy_map.hpp>

#include <gtest/gtest.h>

#include <array>
#include <limits>
#include <utility>

namespace manyforge::occupancy_map {
namespace {

constexpr Point kOrigin{0.125, 0.125, 0.125};
constexpr Point kNear{0.625, 0.125, 0.125};
constexpr Point kFar{1.625, 0.125, 0.125};

class OccupancyMapTest : public testing::Test {
protected:
  Config config{"cell", 0.25, {-2.0, -2.0, -2.0}, {2.0, 2.0, 2.0}, 512, 4};
  std::unique_ptr<Map> map;

  void Create() {
    auto result = Map::Create(config);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<Map>>(result));
    map = std::get<std::unique_ptr<Map>>(std::move(result));
  }

  enum class Cell { kUnknown, kFree, kOccupied };
  static Cell State(const Snapshot &snapshot, Point point) {
    const auto *node = snapshot.tree->search(point.x_m, point.y_m, point.z_m);
    if (!node)
      return Cell::kUnknown;
    return snapshot.tree->isNodeOccupied(node) ? Cell::kOccupied : Cell::kFree;
  }
};

TEST_F(OccupancyMapTest, RaysClearAndHitsWinOverMissesWithinTheSameScan) {
  ASSERT_NO_FATAL_FAILURE(Create());
  Updater camera(*map, SensorConfig{3.0});
  ASSERT_EQ(camera.Insert(kOrigin, std::array{kNear, kFar}, {}, 10),
            Error::kNone);
  auto snapshot = map->Read();
  EXPECT_EQ(snapshot->revision, 1U);
  EXPECT_EQ(State(*snapshot, kOrigin), Cell::kFree);
  EXPECT_EQ(State(*snapshot, kNear), Cell::kOccupied);
  EXPECT_EQ(State(*snapshot, kFar), Cell::kOccupied);
  EXPECT_EQ(State(*snapshot, {0.625, 0.625, 0.125}), Cell::kUnknown);

  for (int stamp = 11; stamp <= 13; ++stamp) {
    ASSERT_EQ(camera.Insert(kOrigin, std::array{kFar}, {}, stamp),
              Error::kNone);
  }
  EXPECT_EQ(State(*map->Read(), kNear), Cell::kFree);
  EXPECT_EQ(State(*map->Read(), kFar), Cell::kOccupied);
}

TEST_F(OccupancyMapTest, RangeClippingOmitsTheClippedEndpoint) {
  ASSERT_NO_FATAL_FAILURE(Create());
  Updater camera(*map, SensorConfig{1.0});
  ASSERT_EQ(camera.Insert(kOrigin, std::array{kFar}, {}, 10), Error::kNone);
  auto snapshot = map->Read();
  EXPECT_EQ(State(*snapshot, kNear), Cell::kFree);
  EXPECT_EQ(State(*snapshot, {1.125, 0.125, 0.125}), Cell::kUnknown);
  EXPECT_EQ(State(*snapshot, kFar), Cell::kUnknown);
}

TEST_F(OccupancyMapTest, BoundsKeepOnlyTheInCellPartOfTheRay) {
  ASSERT_NO_FATAL_FAILURE(Create());
  Updater camera(*map, SensorConfig{10.0});
  ASSERT_EQ(camera.Insert({-2.625, 0.125, 0.125},
                          std::array{Point{2.625, 0.125, 0.125}}, {}, 10),
            Error::kNone);
  auto snapshot = map->Read();
  EXPECT_EQ(State(*snapshot, {-2.125, 0.125, 0.125}), Cell::kUnknown);
  EXPECT_EQ(State(*snapshot, {-1.875, 0.125, 0.125}), Cell::kFree);
  EXPECT_EQ(State(*snapshot, kFar), Cell::kFree);
  EXPECT_EQ(State(*snapshot, {2.125, 0.125, 0.125}), Cell::kUnknown);
}

TEST_F(OccupancyMapTest, SelfFilterPaddingAndScaleClearAnOccupiedEndpoint) {
  ASSERT_NO_FATAL_FAILURE(Create());
  Updater camera(*map, SensorConfig{3.0, 0.1, 1.5});
  const std::array bodies{
      Body{Box{{0.2, 0.2, 0.2}}, {{1.4, 0.125, 0.125}, {0.0, 0.0, 0.0, 1.0}}}};
  ASSERT_EQ(camera.Insert(kOrigin, std::array{kFar}, {}, 10), Error::kNone);
  ASSERT_EQ(State(*map->Read(), kFar), Cell::kOccupied);
  ASSERT_EQ(camera.Insert(kOrigin, std::array{kFar}, bodies, 11), Error::kNone);
  EXPECT_EQ(State(*map->Read(), kFar), Cell::kFree);
  EXPECT_EQ(State(*map->Read(), kNear), Cell::kFree);
}

TEST_F(OccupancyMapTest, SphereCylinderAndMeshMaskEndpoints) {
  ASSERT_NO_FATAL_FAILURE(Create());
  Updater camera(*map, SensorConfig{3.0});
  constexpr std::array vertices{Point{-0.2, -0.2, -0.2}, Point{0.2, -0.2, 0.2},
                                Point{0.2, 0.2, -0.2}, Point{-0.2, 0.2, 0.2}};
  constexpr std::array triangles{std::array<std::uint32_t, 3>{0, 1, 2},
                                 std::array<std::uint32_t, 3>{0, 1, 3},
                                 std::array<std::uint32_t, 3>{0, 2, 3},
                                 std::array<std::uint32_t, 3>{1, 2, 3}};
  std::int64_t stamp = 10;
  for (const auto &shape : std::array<Shape, 3>{Sphere{0.2}, Cylinder{0.2, 0.4},
                                                Mesh{vertices, triangles}}) {
    ASSERT_EQ(camera.Insert(kOrigin, std::array{kFar}, {}, stamp++),
              Error::kNone);
    ASSERT_EQ(State(*map->Read(), kFar), Cell::kOccupied);
    const std::array bodies{Body{shape, {kFar, {}}}};
    ASSERT_EQ(camera.Insert(kOrigin, std::array{kFar}, bodies, stamp++),
              Error::kNone);
    EXPECT_EQ(State(*map->Read(), kFar), Cell::kFree);
    ASSERT_EQ(map->Clear(stamp++), Error::kNone);
  }
}

TEST_F(OccupancyMapTest, RetainedSnapshotsSurviveInsertAndClear) {
  ASSERT_NO_FATAL_FAILURE(Create());
  const auto initial = map->Read();
  EXPECT_EQ(initial->revision, 0U);
  Updater camera(*map, SensorConfig{3.0});
  ASSERT_EQ(camera.Insert(kOrigin, std::array{kNear}, {}, 10), Error::kNone);
  const auto inserted = map->Read();
  EXPECT_EQ(inserted->revision, 1U);
  EXPECT_EQ(inserted->stamp_ns, 10);
  ASSERT_EQ(map->Clear(20), Error::kNone);
  const auto cleared = map->Read();
  EXPECT_EQ(cleared->revision, 2U);
  EXPECT_EQ(cleared->stamp_ns, 20);
  EXPECT_EQ(State(*initial, kNear), Cell::kUnknown);
  EXPECT_EQ(State(*inserted, kNear), Cell::kOccupied);
  EXPECT_NE(inserted->collision, nullptr);
  EXPECT_EQ(State(*cleared, kNear), Cell::kUnknown);
}

TEST_F(OccupancyMapTest, NodeCapacityRefusesTheWholeScan) {
  config.capacity_policy = CapacityPolicy::kRefuse;
  config.max_nodes = 17; // Root plus one leaf's path at OctoMap depth 16.
  config.publish_period_ns = 10;
  ASSERT_NO_FATAL_FAILURE(Create());
  Updater camera(*map, SensorConfig{4.0});
  ASSERT_EQ(camera.Insert(kOrigin, std::array{kOrigin}, {}, 10), Error::kNone);
  const auto before = map->Read();
  ASSERT_EQ(before->tree->size(), config.max_nodes);
  constexpr Point adjacent{0.375, 0.125, 0.125};
  // Two evidence voxels fit. A second leaf exceeds the tree limit.
  EXPECT_EQ(camera.Insert(kOrigin, std::array{adjacent}, {}, 11),
            Error::kCapacityExceeded);
  EXPECT_EQ(map->Read(), before);
  EXPECT_EQ(State(*before, kOrigin), Cell::kOccupied);
  ASSERT_EQ(camera.Insert(kOrigin, std::array{kOrigin}, {}, 20), Error::kNone);
  const auto after = map->Read();
  EXPECT_EQ(after->revision, 2U);
  EXPECT_EQ(after->tree->size(), config.max_nodes);
  EXPECT_EQ(State(*after, adjacent), Cell::kUnknown);
}

TEST_F(OccupancyMapTest,
       PublishPeriodCombinesCloudsAndClearPublishesImmediately) {
  config.publish_period_ns = 10;
  ASSERT_NO_FATAL_FAILURE(Create());
  EXPECT_EQ(map->Read()->collision, nullptr);
  Updater camera(*map, SensorConfig{3.0});
  constexpr Point side{0.125, 0.625, 0.125};
  ASSERT_EQ(camera.Insert(kOrigin, std::array{kNear}, {}, 10), Error::kNone);
  const auto first = map->Read();
  EXPECT_EQ(first->revision, 1U);
  ASSERT_EQ(camera.Insert(kOrigin, std::array{side}, {}, 19), Error::kNone);
  EXPECT_EQ(map->Read(), first);
  ASSERT_EQ(camera.Insert(kOrigin, std::array{kFar}, {}, 20), Error::kNone);
  const auto combined = map->Read();
  EXPECT_EQ(combined->revision, 2U);
  EXPECT_EQ(combined->stamp_ns, 20);
  EXPECT_EQ(State(*combined, kNear), Cell::kOccupied);
  EXPECT_EQ(State(*combined, side), Cell::kOccupied);
  EXPECT_EQ(State(*combined, kFar), Cell::kOccupied);
  ASSERT_EQ(map->Clear(21), Error::kNone);
  EXPECT_EQ(map->Read()->revision, 3U);
  EXPECT_EQ(map->Read()->collision, nullptr);
}

TEST_F(OccupancyMapTest, SubsampleStrideSelectsEveryNthInputPoint) {
  ASSERT_NO_FATAL_FAILURE(Create());
  Updater camera(*map, SensorConfig{3.0, 0.0, 1.0, 2});
  constexpr Point skipped{0.125, -0.625, 0.125};
  constexpr Point selected{0.125, 0.625, 0.125};
  ASSERT_EQ(
      camera.Insert(kOrigin, std::array{kNear, skipped, selected}, {}, 10),
      Error::kNone);
  const auto snapshot = map->Read();
  EXPECT_EQ(State(*snapshot, kNear), Cell::kOccupied);
  EXPECT_EQ(State(*snapshot, skipped), Cell::kUnknown);
  EXPECT_EQ(State(*snapshot, selected), Cell::kOccupied);
}

TEST_F(OccupancyMapTest, ABodyEndpointOverridesAnUnmaskedHitInTheSameVoxel) {
  ASSERT_NO_FATAL_FAILURE(Create());
  Updater camera(*map, SensorConfig{3.0});
  const std::array bodies{Body{Sphere{0.01}, {kNear, {}}}};
  constexpr Point unmasked{0.7, 0.125, 0.125};
  for (const auto &points :
       {std::array{kNear, unmasked}, std::array{unmasked, kNear}}) {
    ASSERT_EQ(camera.Insert(kOrigin, points, bodies, map->Read()->stamp_ns + 1),
              Error::kNone);
    EXPECT_EQ(State(*map->Read(), kNear), Cell::kFree);
  }
}

TEST_F(OccupancyMapTest, InvalidConfigurationAndInputsAreRefused) {
  auto invalid = config;
  invalid.publish_period_ns = 0;
  EXPECT_EQ(std::get<Error>(Map::Create(invalid)),
            Error::kInvalidConfiguration);
  invalid = config;
  invalid.max_m = invalid.min_m;
  EXPECT_EQ(std::get<Error>(Map::Create(invalid)),
            Error::kInvalidConfiguration);
  invalid = config;
  invalid.max_m.x_m = 1e6;
  EXPECT_EQ(std::get<Error>(Map::Create(invalid)),
            Error::kInvalidConfiguration);
  invalid = config;
  invalid.max_snapshots = 1;
  EXPECT_EQ(std::get<Error>(Map::Create(invalid)),
            Error::kInvalidConfiguration);
  ASSERT_NO_FATAL_FAILURE(Create());
  const auto initial = map->Read();
  Updater bad_sensor(*map, SensorConfig{3.0, 0.0, 1.0, 0});
  EXPECT_EQ(bad_sensor.Insert(kOrigin, std::array{kNear}, {}, 10),
            Error::kInvalidInput);
  Updater camera(*map, SensorConfig{3.0});
  const auto nan = std::numeric_limits<double>::quiet_NaN();
  EXPECT_EQ(camera.Insert({nan, 0.0, 0.0}, std::array{kNear}, {}, 10),
            Error::kInvalidInput);
  const std::array bad_bodies{Body{Sphere{-1.0}, {kNear, {}}}};
  EXPECT_EQ(camera.Insert(kOrigin, std::array{kNear}, bad_bodies, 10),
            Error::kInvalidInput);
  const std::array zero_rotation{
      Body{Sphere{0.1}, {kNear, {0.0, 0.0, 0.0, 0.0}}}};
  EXPECT_EQ(camera.Insert(kOrigin, std::array{kNear}, zero_rotation, 10),
            Error::kInvalidInput);
  constexpr std::array vertices{kNear};
  constexpr std::array<std::array<std::uint32_t, 3>, 1> triangles{{{0, 1, 2}}};
  const std::array invalid_mesh{Body{Mesh{vertices, triangles}, {kNear, {}}}};
  EXPECT_EQ(camera.Insert(kOrigin, std::array{kNear}, invalid_mesh, 10),
            Error::kInvalidInput);
  EXPECT_EQ(map->Read(), initial);
  ASSERT_EQ(
      camera.Insert(kOrigin, std::array{Point{nan, 0.0, 0.0}, kNear}, {}, 10),
      Error::kNone);
  EXPECT_EQ(State(*map->Read(), kNear), Cell::kOccupied);
}

TEST_F(OccupancyMapTest, SnapshotCapacityRefusesUntilAnOldReaderReleases) {
  config.max_snapshots = 2;
  ASSERT_NO_FATAL_FAILURE(Create());
  auto initial = map->Read();
  Updater camera(*map, SensorConfig{3.0});
  ASSERT_EQ(camera.Insert(kOrigin, std::array{kNear}, {}, 10), Error::kNone);
  const auto current = map->Read();
  EXPECT_EQ(camera.Insert(kOrigin, std::array{kFar}, {}, 20),
            Error::kCapacityExceeded);
  EXPECT_EQ(map->Clear(20), Error::kCapacityExceeded);
  EXPECT_EQ(map->Read(), current);
  initial.reset();
  ASSERT_EQ(camera.Insert(kOrigin, std::array{kFar}, {}, 20), Error::kNone);
  EXPECT_EQ(map->Read()->revision, 2U);
  EXPECT_EQ(State(*current, kFar), Cell::kUnknown);
  EXPECT_EQ(State(*map->Read(), kFar), Cell::kOccupied);
}

TEST_F(OccupancyMapTest, BinaryRoundTripPreservesMetadataAndCellStates) {
  ASSERT_NO_FATAL_FAILURE(Create());
  Updater camera(*map, SensorConfig{3.0});
  ASSERT_EQ(camera.Insert(kOrigin, std::array{kFar}, {}, 42), Error::kNone);
  const auto original = map->Read();
  const auto encoded = Serialize(*original);
  ASSERT_TRUE(std::holds_alternative<Bytes>(encoded));
  const auto &bytes = std::get<Bytes>(encoded);
  const auto decoded = Deserialize(bytes, config.max_nodes);
  ASSERT_TRUE(std::holds_alternative<Snapshot>(decoded));
  const auto &copy = std::get<Snapshot>(decoded);
  EXPECT_EQ(copy.frame, original->frame);
  EXPECT_EQ(copy.revision, original->revision);
  EXPECT_EQ(copy.stamp_ns, original->stamp_ns);
  EXPECT_DOUBLE_EQ(copy.tree->getResolution(), config.resolution_m);
  EXPECT_NE(copy.collision, nullptr);
  EXPECT_EQ(State(copy, kFar), Cell::kOccupied);
  EXPECT_EQ(State(copy, kNear), Cell::kFree);
  EXPECT_EQ(State(copy, {0.625, 0.625, 0.125}), Cell::kUnknown);
}

TEST_F(OccupancyMapTest, EmptyBinaryAndRefusedPayloads) {
  ASSERT_NO_FATAL_FAILURE(Create());
  auto empty = Serialize(*map->Read());
  ASSERT_TRUE(std::holds_alternative<Bytes>(empty));
  auto copy = Deserialize(std::get<Bytes>(empty), config.max_nodes);
  ASSERT_TRUE(std::holds_alternative<Snapshot>(copy));
  EXPECT_EQ(std::get<Snapshot>(copy).tree->size(), 0U);
  Updater camera(*map, SensorConfig{3.0});
  ASSERT_EQ(camera.Insert(kOrigin, std::array{kFar}, {}, 1), Error::kNone);
  auto encoded = Serialize(*map->Read());
  ASSERT_TRUE(std::holds_alternative<Bytes>(encoded));
  auto &bytes = std::get<Bytes>(encoded);
  EXPECT_EQ(std::get<Error>(Deserialize(bytes, 1)), Error::kCapacityExceeded);
  bytes.pop_back();
  EXPECT_EQ(std::get<Error>(Deserialize(bytes, config.max_nodes)),
            Error::kInvalidSnapshot);
}

TEST_F(OccupancyMapTest, OwnerFlushesLastCloudAndClearCancelsPending) {
  config.publish_period_ns = 10;
  ASSERT_NO_FATAL_FAILURE(Create());
  Updater camera(*map, SensorConfig{3.0});
  ASSERT_EQ(camera.Insert(kOrigin, std::array{kNear}, {}, 10), Error::kNone);
  ASSERT_EQ(camera.Insert(kOrigin, std::array{kFar}, {}, 11), Error::kNone);
  EXPECT_EQ(map->PublishDue(19), Error::kNone);
  EXPECT_EQ(map->Read()->revision, 1U);
  ASSERT_EQ(map->PublishDue(20), Error::kNone);
  EXPECT_EQ(map->Read()->stamp_ns, 11);
  EXPECT_EQ(map->Read()->revision, 2U);
  ASSERT_EQ(camera.Insert(kOrigin, std::array{kNear}, {}, 21), Error::kNone);
  ASSERT_EQ(map->Clear(22), Error::kNone);
  EXPECT_EQ(map->PublishDue(40), Error::kNone);
  EXPECT_EQ(map->Read()->revision, 3U);
  EXPECT_EQ(map->Read()->tree->size(), 0U);
}

TEST_F(OccupancyMapTest, PrunedLeafExpansionIsChargedBeforeMutation) {
  config.capacity_policy = CapacityPolicy::kRefuse;
  config.max_nodes = 24;
  ASSERT_NO_FATAL_FAILURE(Create());
  Updater camera(*map, SensorConfig{3.0});
  std::array<Point, 8> cube;
  for (unsigned i = 0; i < 8; ++i)
    cube[i] = {i & 1 ? 0.375 : 0.125, i & 2 ? 0.375 : 0.125,
               i & 4 ? 0.375 : 0.125};
  ASSERT_EQ(camera.Insert(kOrigin, cube, {}, 1), Error::kNone);
  ASSERT_EQ(map->Read()->tree->size(), 16U);
  // A disjoint leaf under a neighbouring depth-15 parent costs 2.
  ASSERT_EQ(camera.Insert(kNear, std::array{kNear}, {}, 2), Error::kNone);
  auto before = map->Read();
  ASSERT_EQ(before->tree->size(), 18U);
  EXPECT_EQ(camera.Insert(kOrigin, std::array{kOrigin}, {}, 3),
            Error::kCapacityExceeded);
  EXPECT_EQ(map->Read(), before);
}
TEST(OccupancyMapCapacity, CountsTheInclusiveKeysOfAnUnalignedBoxStraddlingZero) {
  // 0.2 m wide at 0.25 m: under one resolution, yet two keys per axis.
  Config config{"cell", 0.25, {-0.1, -0.1, -0.1}, {0.1, 0.1, 0.1}, 512, 2};
  auto capacity = CapacityOf(config);
  ASSERT_TRUE(capacity);
  EXPECT_EQ(capacity->voxels, 8U);
  // Two prefixes per axis at shifts 0..15 (keys 32767 and 32768), one root.
  EXPECT_EQ(capacity->nodes, 16U * 8U + 1U);
  EXPECT_EQ(capacity->serialized_bytes, 33U + 4U + 2U * capacity->nodes);
  // max_nodes below the box's ceiling bounds the nodes.
  config.max_nodes = 100;
  capacity = CapacityOf(config);
  ASSERT_TRUE(capacity);
  EXPECT_EQ(capacity->nodes, 100U);
  EXPECT_EQ(capacity->serialized_bytes, SerializedBound(4, 100));
  EXPECT_EQ(SerializedBound(4, 100), 237U);
}

TEST(OccupancyMapCapacity, RefusesWhatCreateRefuses) {
  EXPECT_FALSE(CapacityOf(Config{"", 0.25, {-1, -1, -1}, {1, 1, 1}, 512, 2}));
  EXPECT_FALSE(CapacityOf(Config{"cell", 0.25, {1, 1, 1}, {-1, -1, -1}, 512, 2}));
  EXPECT_FALSE(CapacityOf(Config{"cell", 0.0, {-1, -1, -1}, {1, 1, 1}, 512, 2}));
}

TEST_F(OccupancyMapTest, ASerializedRevisionFitsItsBound) {
  ASSERT_NO_FATAL_FAILURE(Create());
  const auto capacity = CapacityOf(config);
  ASSERT_TRUE(capacity);
  EXPECT_EQ(capacity->voxels, 16U * 16U * 16U);
  Updater camera(*map, SensorConfig{3.0});
  ASSERT_EQ(camera.Insert(kOrigin, std::array{kNear, kFar}, {}, 10), Error::kNone);
  const auto encoded = Serialize(*map->Read());
  ASSERT_TRUE(std::holds_alternative<Bytes>(encoded));
  EXPECT_LE(std::get<Bytes>(encoded).size(), capacity->serialized_bytes);
}

} // namespace
} // namespace manyforge::occupancy_map
