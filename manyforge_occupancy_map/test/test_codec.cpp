#include "manyforge_occupancy_map/occupancy_map.hpp"

#include <coal/collision.h>
#include <coal/octree.h>
#include <coal/shape/geometric_shapes.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <sstream>

namespace manyforge::occupancy_map {
namespace {

TEST(OccupancyCodecTest, RejectsMalformedHeadersAndOctreeRecords) {
  const auto tree = std::make_shared<octomap::OcTree>(0.25);
  const auto encoded = Serialize(MakeSnapshot(tree, "cell", 9, -42));
  const auto *header = std::get_if<Bytes>(&encoded);
  ASSERT_NE(header, nullptr);
  ASSERT_EQ(header->size(), 37U);
  constexpr std::size_t kFlags = 32;

  const auto check = [](const Bytes &bytes, Error expected) {
    const auto decoded = Deserialize(bytes, 4096);
    const auto *error = std::get_if<Error>(&decoded);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(*error, expected);
  };
  auto input = *header;
  input[0] = 0;
  check(input, Error::kInvalidSnapshot);
  input = *header;
  input.resize(kFlags);
  check(input, Error::kInvalidSnapshot);
  input = *header;
  input[4] = 5; // Only four frame bytes remain.
  check(input, Error::kInvalidSnapshot);
  input = *header;
  std::fill_n(input.begin() + 8, 8, 0); // Zero resolution.
  check(input, Error::kInvalidSnapshot);
  input = *header;
  input[kFlags] = 2; // Unknown flag.
  check(input, Error::kInvalidSnapshot);
  input[kFlags] = 1; // Free-root flag on an empty tree.
  check(input, Error::kInvalidSnapshot);
  input.insert(input.end(), {2, 0}); // Occupied child contradicts a lone root.
  check(input, Error::kInvalidSnapshot);

  input = *header;
  input.insert(input.end(), {3, 0}); // Missing child record.
  check(input, Error::kInvalidSnapshot);
  input.insert(input.end(), {0, 0}); // Empty child record.
  check(input, Error::kInvalidSnapshot);
  input = *header;
  input.insert(input.end(), {2, 0, 0}); // Trailing byte.
  check(input, Error::kInvalidSnapshot);

  input = *header;
  for (unsigned int depth = 0; depth < tree->getTreeDepth(); ++depth) {
    input.insert(input.end(), {3, 0});
  }
  input.insert(input.end(), {2, 0}); // Branch at leaf depth.
  check(input, Error::kInvalidSnapshot);

  input = *header;
  input.insert(input.end(), {2, 0}); // One leaf plus the root.
  const auto too_many = Deserialize(input, 1);
  ASSERT_TRUE(std::holds_alternative<Error>(too_many));
  EXPECT_EQ(std::get<Error>(too_many), Error::kCapacityExceeded);
  EXPECT_TRUE(std::holds_alternative<Snapshot>(Deserialize(input, 2)));
}

TEST(OccupancyCodecTest, RoundTripsEveryLeafAndMetadata) {
  auto tree = std::make_shared<octomap::OcTree>(0.25);
  for (const float x : {0.125F, 0.375F}) {
    for (const float y : {0.125F, 0.375F}) {
      for (const float z : {0.125F, 0.375F}) {
        ASSERT_NE(tree->updateNode(octomap::point3d(x, y, z), true), nullptr);
      }
    }
  }
  ASSERT_NE(tree->updateNode(octomap::point3d(-0.125F, 0.125F, 0.125F), false),
            nullptr);
  tree->prune();
  const auto source =
      MakeSnapshot(tree, "cell_frame", 0xfedcba9876543210ULL, -321);
  const auto encoded = Serialize(source);
  ASSERT_TRUE(std::holds_alternative<Bytes>(encoded));
  const auto result = Deserialize(std::get<Bytes>(encoded), tree->size());
  const auto *decoded = std::get_if<Snapshot>(&result);
  ASSERT_NE(decoded, nullptr);
  EXPECT_EQ(decoded->frame, source.frame);
  EXPECT_EQ(decoded->stamp_ns, source.stamp_ns);
  EXPECT_EQ(decoded->revision, source.revision);
  EXPECT_EQ(decoded->tree->getResolution(), tree->getResolution());
  EXPECT_EQ(decoded->tree->size(), tree->size());
  EXPECT_NE(decoded->collision, nullptr);

  auto left = tree->begin_leafs();
  auto right = decoded->tree->begin_leafs();
  bool saw_pruned_leaf = false;
  for (; left != tree->end_leafs(); ++left, ++right) {
    ASSERT_NE(right, decoded->tree->end_leafs());
    EXPECT_TRUE(left.getKey() == right.getKey());
    EXPECT_EQ(left.getDepth(), right.getDepth());
    EXPECT_EQ(tree->isNodeOccupied(*left),
              decoded->tree->isNodeOccupied(*right));
    saw_pruned_leaf |= left.getDepth() < tree->getTreeDepth();
  }
  EXPECT_EQ(right, decoded->tree->end_leafs());
  EXPECT_TRUE(saw_pruned_leaf);
}

TEST(OccupancyCodecTest, RoundTripsLoneFreeRoot) {
  auto tree = std::make_shared<octomap::OcTree>(0.25);
  std::istringstream binary(std::string(2, '\0'), std::ios::binary);
  ASSERT_TRUE(tree->readBinaryData(binary).good());
  ASSERT_EQ(tree->size(), 1U);
  tree->getRoot()->setLogOdds(tree->getClampingThresMinLog());
  const auto encoded = Serialize(MakeSnapshot(tree, "cell", 5, 0));
  ASSERT_TRUE(std::holds_alternative<Bytes>(encoded));
  const auto result = Deserialize(std::get<Bytes>(encoded), 1);
  const auto *decoded = std::get_if<Snapshot>(&result);
  ASSERT_NE(decoded, nullptr);
  ASSERT_EQ(decoded->tree->size(), 1U);
  EXPECT_FALSE(decoded->tree->isNodeOccupied(decoded->tree->getRoot()));
  EXPECT_EQ(decoded->collision, nullptr);
}

TEST(OccupancyCodecTest, CustomThresholdClassesMatchCoalBeforeAndAfterDecode) {
  auto tree = std::make_shared<octomap::OcTree>(0.25);
  tree->setOccupancyThres(0.8);
  const octomap::point3d occupied{0.125F, 0.125F, 0.125F};
  const octomap::point3d free{0.875F, 0.125F, 0.125F};
  const auto *occupied_node =
      tree->setNodeValue(occupied, tree->getOccupancyThresLog());
  ASSERT_NE(occupied_node, nullptr);
  ASSERT_TRUE(tree->isNodeOccupied(occupied_node));
  const auto *free_node = tree->updateNode(free, true);
  ASSERT_NE(free_node, nullptr);
  ASSERT_GT(free_node->getOccupancy(), 0.5);
  ASSERT_FALSE(tree->isNodeOccupied(free_node));
  const auto snapshot = MakeSnapshot(tree, "cell", 1, 0);
  ASSERT_NE(snapshot.collision, nullptr);
  const auto encoded = Serialize(snapshot);
  ASSERT_TRUE(std::holds_alternative<Bytes>(encoded));
  const auto result = Deserialize(std::get<Bytes>(encoded), tree->size());
  const auto *decoded = std::get_if<Snapshot>(&result);
  ASSERT_NE(decoded, nullptr);
  ASSERT_NE(decoded->collision, nullptr);

  const coal::Box probe(0.1, 0.1, 0.1);
  const coal::Transform3s identity(coal::Matrix3s::Identity(),
                                   coal::Vec3s::Zero());
  const auto collides_at = [&](const Snapshot &map,
                               const octomap::point3d &point) {
    const coal::Transform3s pose(coal::Matrix3s::Identity(),
                                 coal::Vec3s(point.x(), point.y(), point.z()));
    coal::CollisionResult result;
    coal::collide(map.collision.get(), identity, &probe, pose,
                  coal::CollisionRequest{}, result);
    return result.isCollision();
  };
  EXPECT_TRUE(collides_at(snapshot, occupied));
  EXPECT_FALSE(collides_at(snapshot, free));
  EXPECT_TRUE(collides_at(*decoded, occupied));
  EXPECT_FALSE(collides_at(*decoded, free));
}

TEST(OccupancyCodecTest, FreeOnlyBranchOmitsCollisionBeforeAndAfterDecode) {
  const auto tree = std::make_shared<octomap::OcTree>(0.25);
  tree->setOccupancyThres(0.8);
  const octomap::point3d point{0.125F, 0.125F, 0.125F};
  const auto *node = tree->updateNode(point, true);
  ASSERT_NE(node, nullptr);
  ASSERT_FALSE(tree->isNodeOccupied(node));
  ASSERT_GT(tree->size(), 1U);
  const auto snapshot = MakeSnapshot(tree, "cell", 8, 0);
  EXPECT_EQ(snapshot.collision, nullptr);

  const auto encoded = Serialize(snapshot);
  ASSERT_TRUE(std::holds_alternative<Bytes>(encoded));
  const auto result = Deserialize(std::get<Bytes>(encoded), tree->size());
  const auto *decoded = std::get_if<Snapshot>(&result);
  ASSERT_NE(decoded, nullptr);
  ASSERT_EQ(decoded->tree->size(), tree->size());
  ASSERT_NE(decoded->tree->search(point), nullptr);
  EXPECT_FALSE(decoded->tree->isNodeOccupied(decoded->tree->search(point)));
  EXPECT_FALSE(decoded->tree->isNodeOccupied(decoded->tree->getRoot()));
  EXPECT_EQ(decoded->collision, nullptr);
}

TEST(OccupancyCodecTest, EmptyTreeOmitsCollisionGeometryBeforeAndAfterDecode) {
  const auto tree = std::make_shared<octomap::OcTree>(0.25);
  const auto snapshot = MakeSnapshot(tree, "cell", 7, 0);
  EXPECT_EQ(snapshot.collision, nullptr);

  const auto encoded = Serialize(snapshot);
  ASSERT_TRUE(std::holds_alternative<Bytes>(encoded));
  const auto result = Deserialize(std::get<Bytes>(encoded), 0);
  const auto *decoded = std::get_if<Snapshot>(&result);
  ASSERT_NE(decoded, nullptr);
  EXPECT_EQ(decoded->tree->size(), 0U);
  EXPECT_EQ(decoded->collision, nullptr);
}

} // namespace
} // namespace manyforge::occupancy_map
