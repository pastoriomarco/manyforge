#include "node_ceiling.hpp"

#include <gtest/gtest.h>

#include <limits>

namespace manyforge::occupancy_map {
namespace {

TEST(NodeCeiling, CountsUnprunedNodesOfAMisalignedBox) {
  octomap::OcTreeStamped tree(0.125);
  const octomap::OcTreeKey low(32766, 32767, 32764);
  const octomap::OcTreeKey high(32770, 32770, 32769);
  const auto capacity =
      NodeCeiling(tree, tree.keyToCoord(low), tree.keyToCoord(high));
  ASSERT_TRUE(capacity);
  for (auto x = low[0]; x <= high[0]; ++x) {
    for (auto y = low[1]; y <= high[1]; ++y) {
      for (auto z = low[2]; z <= high[2]; ++z) {
        tree.setNodeValue(octomap::OcTreeKey(x, y, z),
                          tree.getClampingThresMaxLog(), true);
      }
    }
  }
  EXPECT_EQ(*capacity, tree.size());
}

TEST(NodeCeiling, CountsSingleLeafAndItsAncestors) {
  const octomap::OcTreeStamped tree(0.125);
  const auto point = tree.keyToCoord(octomap::OcTreeKey(1, 0, 0));
  const auto capacity = NodeCeiling(tree, point, point);
  ASSERT_TRUE(capacity);
  EXPECT_EQ(*capacity, tree.getTreeDepth() + 1U);
}

TEST(NodeCeiling, CountsPartialPrefixesAtEachLevel) {
  const octomap::OcTreeStamped tree(0.125);
  const auto first = tree.keyToCoord(octomap::OcTreeKey(32731, 32731, 32768));
  const auto last = tree.keyToCoord(octomap::OcTreeKey(32805, 32805, 32817));
  EXPECT_EQ(NodeCeiling(tree, first, last), 323'467U);
}

TEST(NodeCeiling, CountsFullKeyDomainWithoutAllocatingNodes) {
  const octomap::OcTreeStamped tree(0.125);
  constexpr auto last_key = std::numeric_limits<octomap::key_type>::max();
  const auto first = tree.keyToCoord(octomap::OcTreeKey(0, 0, 0));
  const auto last =
      tree.keyToCoord(octomap::OcTreeKey(last_key, last_key, last_key));
  constexpr std::uint64_t full_tree = 321'685'687'669'321ULL;
  const auto capacity = NodeCeiling(tree, first, last);
  if constexpr (full_tree > std::numeric_limits<std::size_t>::max()) {
    EXPECT_FALSE(capacity);
  } else {
    ASSERT_TRUE(capacity);
    EXPECT_EQ(*capacity, full_tree);
  }
  EXPECT_EQ(tree.size(), 0U);
}

TEST(NodeCeiling, RefusesReversedOrUnrepresentableCorners) {
  const octomap::OcTreeStamped tree(0.125);
  const octomap::point3d first(0.0625F, 0.0625F, 0.0625F);
  EXPECT_FALSE(
      NodeCeiling(tree, first, octomap::point3d(-0.0625F, 0.0625F, 0.0625F)));
  EXPECT_FALSE(
      NodeCeiling(tree, first, octomap::point3d(4096.0F, 0.0625F, 0.0625F)));
  EXPECT_FALSE(NodeCeiling(
      tree, first, octomap::point3d(std::numeric_limits<float>::max(), 0, 0)));
  EXPECT_FALSE(NodeCeiling(
      tree, first,
      octomap::point3d(std::numeric_limits<float>::quiet_NaN(), 0, 0)));
}

} // namespace
} // namespace manyforge::occupancy_map
