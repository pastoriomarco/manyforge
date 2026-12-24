#include <manyforge_occupancy_map/occupancy_map.hpp>

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstdlib>
#include <new>
#include <thread>
#include <vector>

// Frees counted on the threads that ask for it: a reader's release must free
// nothing while the Map lives.
namespace {
thread_local bool counting_frees = false;
thread_local std::size_t frees = 0;
void Count() noexcept {
  if (counting_frees)
    ++frees;
}
} // namespace

void operator delete(void *pointer) noexcept {
  Count();
  std::free(pointer);
}
void operator delete(void *pointer, std::size_t) noexcept {
  Count();
  std::free(pointer);
}
void operator delete[](void *pointer) noexcept {
  Count();
  std::free(pointer);
}
void operator delete[](void *pointer, std::size_t) noexcept {
  Count();
  std::free(pointer);
}
void operator delete(void *pointer, std::align_val_t) noexcept {
  Count();
  std::free(pointer);
}
void operator delete(void *pointer, std::size_t, std::align_val_t) noexcept {
  Count();
  std::free(pointer);
}

namespace manyforge::occupancy_map {
namespace {

constexpr Point kOrigin{0.125, 0.125, 0.125};
constexpr Point kHit{0.625, 0.125, 0.125};

Config TwoSlots(std::function<void()> on_release = {}) {
  Config config{"cell", 0.25, {-2.0, -2.0, -2.0}, {2.0, 2.0, 2.0}, 512, 2};
  config.on_release = std::move(on_release);
  return config;
}

std::unique_ptr<Map> Make(Config config) {
  auto made = Map::Create(std::move(config));
  return std::move(std::get<std::unique_ptr<Map>>(made));
}

TEST(OccupancyMapRelease, OnlyTheLastPinOfARevisionNotifies) {
  std::atomic<int> notified{0};
  auto map = Make(TwoSlots([&] { ++notified; }));
  Updater camera(*map, SensorConfig{3.0});
  ASSERT_EQ(camera.Insert(kOrigin, std::array{kHit}, {}, 10), Error::kNone);
  auto snapshot = map->Read();
  auto again = snapshot.Share();
  auto tree = PinTree(snapshot);
  auto collision = PinCollision(snapshot);
  ASSERT_TRUE(collision);
  EXPECT_EQ(again, snapshot);
  snapshot.reset();
  again.reset();
  collision.reset();
  EXPECT_EQ(notified.load(), 0);
  tree.reset();
  EXPECT_EQ(notified.load(), 1);
}

TEST(OccupancyMapRelease, ATreeOrCollisionPinAloneHoldsItsSlot) {
  for (const bool keep_tree : {true, false}) {
    auto map = Make(TwoSlots());
    Updater camera(*map, SensorConfig{3.0});
    ASSERT_EQ(camera.Insert(kOrigin, std::array{kHit}, {}, 10), Error::kNone);
    TreePin tree;
    CollisionPin collision;
    {
      const auto snapshot = map->Read();
      if (keep_tree)
        tree = PinTree(snapshot);
      else
        collision = PinCollision(snapshot);
    }
    ASSERT_EQ(map->Clear(11), Error::kNone); // the other slot
    EXPECT_EQ(map->Clear(12), Error::kCapacityExceeded);
    tree.reset();
    collision.reset();
    EXPECT_EQ(map->Clear(12), Error::kNone);
  }
}

TEST(OccupancyMapRelease, TheEmptyRevisionIsPermanentAndOutsideTheBudget) {
  auto map = Make(TwoSlots());
  const auto empty = map->Empty();
  EXPECT_EQ(empty->revision, 0U);
  EXPECT_EQ(empty->frame, "cell");
  EXPECT_EQ(empty->collision, nullptr);
  Updater camera(*map, SensorConfig{3.0});
  for (std::int64_t stamp = 10; stamp != 16; ++stamp)
    ASSERT_EQ(camera.Insert(kOrigin, std::array{kHit}, {}, stamp), Error::kNone);
  EXPECT_EQ(map->Empty(), empty);
}

TEST(OccupancyMapRelease, AReaderInsideItsReleaseNeverFreesWhileTheOwnerReuses) {
  std::atomic<bool> inside{false}, resume{false};
  auto map = Make(TwoSlots([&] {
    // Test only: hold the releasing reader (the counting thread) inside
    // its notification.
    if (!counting_frees)
      return;
    inside.store(true);
    inside.notify_all();
    resume.wait(false);
  }));
  Updater camera(*map, SensorConfig{3.0});
  ASSERT_EQ(camera.Insert(kOrigin, std::array{kHit}, {}, 10), Error::kNone);
  auto pinned = map->Read(); // revision 1
  ASSERT_EQ(map->Clear(11), Error::kNone); // revision 2, the other slot
  std::size_t reader_frees = 1;
  std::thread reader([&] {
    counting_frees = true;
    pinned.reset(); // the last pin of revision 1
    counting_frees = false;
    reader_frees = frees;
  });
  inside.wait(false);
  // The reader is inside on_release: its slot is free, the owner reuses it
  // and frees revision 1 on this thread.
  EXPECT_EQ(map->Clear(12), Error::kNone);
  EXPECT_EQ(map->Read()->revision, 3U);
  resume.store(true);
  resume.notify_all();
  reader.join();
  EXPECT_EQ(reader_frees, 0U);
}

TEST(OccupancyMapRelease, ARapidlyReusedSlotNeverChangesUnderAPin) {
  auto map = Make(TwoSlots());
  Updater camera(*map, SensorConfig{3.0});
  std::atomic<bool> broken{false};
  {
    std::vector<std::jthread> readers;
    for (int reader = 0; reader != 3; ++reader)
      readers.emplace_back([&](const std::stop_token stop) {
        std::uint64_t last = 0;
        while (!stop.stop_requested()) {
          const auto pin = map->Read();
          const auto revision = pin->revision;
          const auto stamp = pin->stamp_ns;
          const auto *tree = pin->tree.get();
          for (int spin = 0; spin != 8; ++spin)
            std::this_thread::yield();
          // The pinned revision never changes under the pin (ABA).
          if (revision < last || pin->revision != revision ||
              pin->stamp_ns != stamp || pin->tree.get() != tree)
            broken.store(true);
          last = revision;
        }
      });
    // Two slots: each publication reuses the slot a reader just left.
    std::int64_t stamp = 10;
    for (int publication = 0; publication != 2000; ++publication) {
      const auto result = publication % 2 == 0
                              ? map->Clear(++stamp)
                              : camera.Insert(kOrigin, std::array{kHit}, {},
                                              ++stamp);
      EXPECT_TRUE(result == Error::kNone || result == Error::kCapacityExceeded);
    }
  } // readers stop and join
  EXPECT_FALSE(broken.load());
}

TEST(OccupancyMapRelease, AnOwnerWaitingOnReleasesNeverStalls) {
  std::atomic<std::uint32_t> released{0};
  auto map = Make(TwoSlots([&] {
    released.fetch_add(1);
    released.notify_all();
  }));
  Updater camera(*map, SensorConfig{3.0});
  std::size_t published = 0;
  {
    std::vector<std::jthread> readers;
    for (int reader = 0; reader != 2; ++reader)
      readers.emplace_back([&](const std::stop_token stop) {
        while (!stop.stop_requested()) {
          const auto pin = map->Read();
          for (int spin = 0; spin != 16; ++spin)
            std::this_thread::yield();
        }
      });
    // Insert and Clear may be refused while a reader pins the other slot:
    // the owner waits for a release (armed before it asks), never a timer.
    std::int64_t stamp = 10;
    while (published != 500) {
      const auto armed = released.load();
      ++stamp;
      const auto result = published % 2 == 0
                              ? map->Clear(stamp)
                              : camera.Insert(kOrigin, std::array{kHit}, {},
                                              stamp);
      if (result == Error::kNone) {
        ++published;
      } else if (result == Error::kCapacityExceeded) {
        released.wait(armed);
      } else {
        ADD_FAILURE() << "unexpected refusal";
        break;
      }
    }
  } // readers stop and join
  EXPECT_EQ(published, 500U);
}

TEST(OccupancyMapRelease, AClaimRacingTheLastNotifierNeverMissesTheFreeSlot) {
  // SX DX-4830 (1), two slots: the last pin's release is still counted as
  // notifying (inside on_release) when the owner loads the word, and leaves
  // while the owner claims. Once the release has been seen the slot is free:
  // the owner's claim must take it, whatever the notifier does meanwhile.
  std::atomic<int> released{0};
  std::atomic<int> spins{0};
  auto map = Make(TwoSlots([&] {
    released.fetch_add(1, std::memory_order_seq_cst);
    // Still a notifier: its unit leaves the word only after this returns.
    for (int spin = spins.load(); spin != 0; --spin)
      std::this_thread::yield();
  }));
  Updater camera(*map, SensorConfig{3.0});
  ASSERT_EQ(camera.Insert(kOrigin, std::array{kHit}, {}, 10), Error::kNone);
  std::int64_t stamp = 11;
  for (int round = 0; round != 2000; ++round) {
    spins.store(round % 8);
    auto pinned = map->Read();
    ASSERT_EQ(map->Clear(stamp++), Error::kNone); // the other slot
    ASSERT_EQ(map->Clear(stamp++), Error::kCapacityExceeded);
    const auto seen = released.load(std::memory_order_seq_cst);
    std::jthread reader([&pinned] { pinned.reset(); });
    while (released.load(std::memory_order_seq_cst) == seen)
      std::this_thread::yield();
    // Racing the notifier's exit: never refused.
    ASSERT_EQ(map->Clear(stamp++), Error::kNone) << "round " << round;
  }
}

TEST(OccupancyMapRelease, TheOwnersOwnLookIsNoRelease) {
  // SX DX-4830 (2): the owner reads its current revision and occupancy
  // without a pin, so it never notifies (wakes) itself.
  std::atomic<int> notified{0};
  auto map = Make(TwoSlots([&] { ++notified; }));
  EXPECT_FALSE(map->CurrentOccupied());
  Updater camera(*map, SensorConfig{3.0});
  ASSERT_EQ(camera.Insert(kOrigin, std::array{kHit}, {}, 10), Error::kNone);
  EXPECT_TRUE(map->CurrentOccupied());
  EXPECT_EQ(map->CurrentRevision(), map->Read()->revision);
  notified.store(0);
  for (int look = 0; look != 10; ++look) {
    EXPECT_NE(map->CurrentRevision(), 0U);
    EXPECT_TRUE(map->CurrentOccupied());
  }
  EXPECT_EQ(notified.load(), 0);
  ASSERT_EQ(map->Clear(11), Error::kNone);
  EXPECT_FALSE(map->CurrentOccupied());
}

TEST(OccupancyMapRelease, PinsOutliveTheMap) {
  std::atomic<int> notified{0};
  auto map = Make(TwoSlots([&] { ++notified; }));
  {
    Updater camera(*map, SensorConfig{3.0});
    ASSERT_EQ(camera.Insert(kOrigin, std::array{kHit}, {}, 10), Error::kNone);
  }
  auto snapshot = map->Read();
  auto tree = PinTree(snapshot);
  auto collision = PinCollision(snapshot);
  auto empty = map->Empty();
  map.reset();
  EXPECT_EQ(snapshot->revision, 1U);
  EXPECT_GT(tree->size(), 0U);
  EXPECT_TRUE(collision);
  EXPECT_EQ(empty->revision, 0U);
  snapshot.reset();
  tree.reset();
  collision.reset(); // the last pin frees the revision (after teardown)
  empty.reset();     // and the last slot the block
  EXPECT_EQ(notified.load(), 0); // no notification once the Map is gone
}

} // namespace
} // namespace manyforge::occupancy_map
