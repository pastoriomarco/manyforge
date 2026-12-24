#include <manyforge_occupancy_map/occupancy_map.hpp>

#include <coal/octree.h>
#include <gtest/gtest.h>

#include <array>
#include <barrier>
#include <thread>

namespace manyforge::occupancy_map {
namespace {

TEST(OccupancyMapConcurrent,
     ReadersKeepTreeAndCollisionAliveAcrossPublications) {
  constexpr Point origin{0.125, 0.125, 0.125};
  constexpr Point endpoint{0.625, 0.125, 0.125};
  constexpr int rounds = 64;
  auto result =
      Map::Create({"cell", 0.25, {-2.0, -2.0, -2.0}, {2.0, 2.0, 2.0}, 512, 3});
  ASSERT_TRUE(std::holds_alternative<std::unique_ptr<Map>>(result));
  auto &map = *std::get<std::unique_ptr<Map>>(result);
  Updater camera(map, SensorConfig{3.0});
  ASSERT_EQ(camera.Insert(origin, std::array{endpoint}, {}, 10), Error::kNone);

  std::barrier phase(3);
  std::array<bool, 2> valid{true, true};
  const auto occupied = [&](const octomap::OcTree &tree) {
    const auto *node = tree.search(endpoint.x_m, endpoint.y_m, endpoint.z_m);
    return node && tree.isNodeOccupied(node);
  };
  const auto read_during_publication = [&](std::size_t reader) {
    std::uint64_t last_revision = 0;
    for (int i = 0; i < rounds; ++i) {
      phase.arrive_and_wait();
      for (int read = 0; read < 16; ++read) {
        const auto snapshot = map.Read();
        if (!snapshot || snapshot->revision < last_revision ||
            (snapshot->collision == nullptr) !=
                (snapshot->tree->size() == 0U) ||
            (snapshot->collision && !occupied(*snapshot->tree))) {
          valid[reader] = false;
        }
        if (snapshot)
          last_revision = snapshot->revision;
      }
      phase.arrive_and_wait();
    }
  };

  // Each reader keeps one part of the first revision alone.
  std::thread tree_reader([&] {
    const auto tree = PinTree(map.Read());
    read_during_publication(0);
    valid[0] = valid[0] && tree && occupied(*tree);
  });
  std::thread collision_reader([&] {
    auto snapshot = map.Read();
    const auto collision = PinCollision(snapshot);
    snapshot.reset();
    read_during_publication(1);
    // The held collision geometry still shows the occupied tree it was
    // built from (looked at, never kept).
    valid[1] = valid[1] && collision && collision->getTree() &&
               occupied(*collision->getTree());
  });

  for (int i = 0; i < rounds; ++i) {
    phase.arrive_and_wait();
    const auto stamp = 11 + i * 2;
    const auto raced =
        i % 2 == 0 ? map.Clear(stamp)
                   : camera.Insert(origin, std::array{endpoint}, {}, stamp);
    phase.arrive_and_wait();
    // A reader acquiring a handle may cost this publication attempt. With
    // both readers at the next barrier the single writer can always publish.
    EXPECT_TRUE(raced == Error::kNone || raced == Error::kCapacityExceeded);
    const auto settled =
        i % 2 == 0 ? map.Clear(stamp + 1)
                   : camera.Insert(origin, std::array{endpoint}, {}, stamp + 1);
    EXPECT_EQ(settled, Error::kNone);
  }
  tree_reader.join();
  collision_reader.join();
  EXPECT_TRUE(valid[0]);
  EXPECT_TRUE(valid[1]);
  EXPECT_TRUE(occupied(*map.Read()->tree));
}

TEST(OccupancyMapConcurrent, TreeOrCollisionHandleAlonePreventsSlotReuse) {
  constexpr Point point{0.125, 0.125, 0.125};
  for (const bool keep_tree : {true, false}) {
    auto result = Map::Create(
        {"cell", 0.25, {-2.0, -2.0, -2.0}, {2.0, 2.0, 2.0}, 512, 2});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<Map>>(result));
    auto &map = *std::get<std::unique_ptr<Map>>(result);
    Updater camera(map, SensorConfig{3.0});
    ASSERT_EQ(camera.Insert(point, std::array{point}, {}, 10), Error::kNone);
    auto tree = keep_tree ? PinTree(map.Read()) : TreePin{};
    auto collision = keep_tree ? CollisionPin{} : PinCollision(map.Read());
    ASSERT_TRUE(tree || collision);
    ASSERT_EQ(map.Clear(11), Error::kNone);
    EXPECT_EQ(camera.Insert(point, std::array{point}, {}, 12),
              Error::kCapacityExceeded);
    EXPECT_EQ(map.Read()->revision, 2U);
    tree.reset();
    collision.reset();
    EXPECT_EQ(camera.Insert(point, std::array{point}, {}, 12), Error::kNone);
    EXPECT_EQ(map.Read()->revision, 3U);
  }
}

} // namespace
} // namespace manyforge::occupancy_map
