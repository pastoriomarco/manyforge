#include <gtest/gtest.h>

#include <manyforge_occupancy_monitor/occupancy_viewer.hpp>
#include <octomap/OcTree.h>

#include "occupancy_test_support.hpp"

#include <algorithm>
#include <cstring>
#include <optional>
#include <memory>
#include <span>
#include <vector>

namespace manyforge::occupancy_monitor {
namespace {

using test::kMillisecond;

float At(const std::vector<std::uint8_t> &records, const std::size_t index) {
  float value;
  std::memcpy(&value, records.data() + 4 * index, sizeof value);
  return value;
}

/// A tree with the eight voxels of one parent occupied (pruned to one
/// leaf) and one more voxel.
occupancy_map::Snapshot EightAndOne() {
  auto tree = std::make_shared<octomap::OcTree>(0.1);
  for (const double x : {0.05, 0.15})
    for (const double y : {0.05, 0.15})
      for (const double z : {0.05, 0.15})
        for (int hit = 0; hit != 5; ++hit) tree->updateNode(x, y, z, true);
  for (int hit = 0; hit != 5; ++hit) tree->updateNode(1.05, 1.05, 1.05, true);
  tree->updateInnerOccupancy();
  tree->prune();
  return occupancy_map::MakeSnapshot(tree, "world", 7, 42);
}

TEST(OccupancyViewer, APrunedLeafIsOneRecordWithItsSize) {
  std::vector<std::uint8_t> records;
  std::size_t leaves = 0;
  std::size_t voxels = 0;
  ASSERT_TRUE(EncodeOccupiedLeaves(EightAndOne(), records, leaves, voxels, kViewerTransportMaxPoints));
  EXPECT_EQ(leaves, 2U);
  EXPECT_EQ(voxels, 9U);
  ASSERT_EQ(records.size(), 2 * kViewerLeafBytes);
  std::vector<float> sizes{At(records, 3), At(records, 7)};
  std::sort(sizes.begin(), sizes.end());
  EXPECT_NEAR(sizes[0], 0.1F, 1e-6F);
  EXPECT_NEAR(sizes[1], 0.2F, 1e-6F);
}

TEST(OccupancyViewer, AnEmptyMapIsNoRecordAndTooManyVoxelsNothing) {
  std::vector<std::uint8_t> records{1, 2, 3};
  std::size_t leaves = 9;
  std::size_t voxels = 9;
  const auto empty =
      occupancy_map::MakeSnapshot(std::make_shared<const octomap::OcTree>(0.05), "world", 3, 9);
  ASSERT_TRUE(EncodeOccupiedLeaves(empty, records, leaves, voxels, kViewerTransportMaxPoints));
  EXPECT_TRUE(records.empty());
  EXPECT_EQ(leaves, 0U);
  // Counted in voxels, never truncated.
  EXPECT_FALSE(EncodeOccupiedLeaves(EightAndOne(), records, leaves, voxels, 8));
  EXPECT_TRUE(records.empty());
  EXPECT_EQ(leaves, 0U);
  EXPECT_GT(voxels, 8U);
}

class FakeTopic final : public IViewerTopic {
 public:
  bool subscribed = true;
  int publications = 0;
  std::size_t last_leaves = 0;
  std::int64_t last_stamp = -1;
  bool Subscribed() const override { return subscribed; }
  void Publish(std::span<const std::uint8_t> records, std::size_t leaves,
               std::int64_t stamp_ns) override {
    EXPECT_EQ(records.size(), leaves * kViewerLeafBytes);
    ++publications;
    last_leaves = leaves;
    last_stamp = stamp_ns;
  }
};

/// A monitor with one integrated image, read by a viewer stepped by hand.
struct ViewerRig {
  ViewerRig() {
    auto created = OccupancyMonitor::Create(test::Settings(), test::Ports(clocks), test::kReaders);
    monitor = std::move(std::get<std::unique_ptr<OccupancyMonitor>>(created));
    const auto binding = monitor->inbox()->ReserveBinding();
    monitor->inbox()->ActivateBinding(binding);
    clocks->Advance(10 * kMillisecond);
    monitor->SetIntegrating(true);
    EXPECT_EQ(monitor->SetMask(0, test::Checked(test::Mask())),
              roboplan_backend::OccupancyMaskRefusal::kNone);
    monitor->inbox()->OfferCameraInfo(binding, 0, test::Info());
    clocks->Advance(10 * kMillisecond);
    monitor->inbox()->OfferDepth(binding, 0, test::Frame(clocks->stamp_ns, test::Transforms()));
    monitor->Step();
    viewer = std::make_unique<OccupancyViewer>(
        [this] { return monitor->Read(); },
        [this] {
          OccupancyViewer::Epoch epoch{monitor->Incarnation(), monitor->AppliedClear()};
          if (incarnation_override) epoch.incarnation = *incarnation_override;
          return epoch;
        },
        topic, kViewerTransportMaxPoints);
  }
  std::shared_ptr<test::FakeClocks> clocks = std::make_shared<test::FakeClocks>();
  std::shared_ptr<FakeTopic> topic = std::make_shared<FakeTopic>();
  std::optional<std::uint64_t> incarnation_override;
  std::unique_ptr<OccupancyMonitor> monitor;
  std::unique_ptr<OccupancyViewer> viewer;
};

TEST(OccupancyViewer, PublishesOnlyWhileInstalledAndSubscribed) {
  ViewerRig rig;
  rig.viewer->Step();  // a candidate: nothing
  EXPECT_EQ(rig.topic->publications, 0);
  rig.viewer->Install();
  rig.topic->subscribed = false;  // no demand: nothing read or published
  rig.viewer->Step();
  EXPECT_EQ(rig.topic->publications, 0);
  rig.topic->subscribed = true;
  rig.viewer->Step();
  ASSERT_EQ(rig.topic->publications, 1);
  EXPECT_GT(rig.topic->last_leaves, 0U);
  EXPECT_EQ(rig.topic->last_stamp, rig.monitor->Read().snapshot->stamp_ns);
  EXPECT_EQ(rig.viewer->Status().publications, 1U);
  rig.viewer->Retire();
  rig.viewer->Install();  // never reopened
  rig.viewer->Step();
  EXPECT_EQ(rig.topic->publications, 1);
}

TEST(OccupancyViewer, AMessageSampledBeforeALoadIsNotPublishedAfterIt) {
  ViewerRig rig;
  rig.viewer->Install();
  // The Load lands between the sample and the publish.
  rig.incarnation_override = rig.monitor->Incarnation() + 1;
  rig.viewer->Step();
  EXPECT_EQ(rig.topic->publications, 0);
  // The newer incarnation's map (empty until the owner's Clear) is shown.
  rig.incarnation_override.reset();
  rig.monitor->ResetForLoad();
  rig.viewer->Step();
  ASSERT_EQ(rig.topic->publications, 1);
  EXPECT_EQ(rig.topic->last_leaves, 0U);
}

TEST(OccupancyViewer, AClearDropsTheCachedMapBeforeItIsRepublished) {
  ViewerRig rig;
  rig.viewer->Install();
  rig.viewer->Step();
  ASSERT_EQ(rig.topic->publications, 1);
  ASSERT_GT(rig.topic->last_leaves, 0U);
  rig.viewer->Step();  // the cached map, republished
  ASSERT_EQ(rig.topic->publications, 2);
  // An idle Clear: the next message is the emptied map, never the cache.
  rig.monitor->RequestClear();
  rig.monitor->Step();
  rig.viewer->Step();
  ASSERT_EQ(rig.topic->publications, 3);
  EXPECT_EQ(rig.topic->last_leaves, 0U);
}

TEST(OccupancyViewer, ARetiredViewerRepublishesNothing) {
  ViewerRig rig;
  rig.viewer->Install();
  rig.viewer->Step();
  ASSERT_EQ(rig.topic->publications, 1);
  rig.viewer->Retire();
  rig.viewer->Step();
  EXPECT_EQ(rig.topic->publications, 1);
  EXPECT_EQ(rig.viewer->Status().publications, 1U);
}

TEST(OccupancyViewer, StopEndsTheThreadWithoutAPeer) {
  ViewerRig rig;
  rig.viewer->Install();
  rig.viewer->Start();
  rig.viewer->Stop();  // the sleep is interrupted at once
  SUCCEED();
}

}  // namespace
}  // namespace manyforge::occupancy_monitor
