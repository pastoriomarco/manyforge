// The collision world's occupancy map source over the map component's
// control (OD-649): it reads the control's gated view, and its owner, not a
// collision world dropped on a query thread, makes the control's final
// release.

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <latch>
#include <optional>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include <coal/octree.h>
#include <manyforge_core/types/collision_world_snapshot.hpp>
#include <manyforge_occupancy_map/occupancy_map.hpp>
#include <manyforge_roboplan/occupancy_map_collision_source.hpp>
#include <manyforge_roboplan/occupancy_map_control.hpp>

namespace manyforge::roboplan_backend {
namespace {

/// A map component's control as C's adapter shows it, over a real map core
/// (its pins are the ones the adapter hands out); its destruction (the
/// adapter's join) records the thread it runs on.
class Control final : public IOccupancyMapControl {
 public:
  explicit Control(std::atomic<std::thread::id>* released_on, std::size_t max_snapshots = 4U)
      : released_on_(released_on) {
    occupancy_map::Config config;
    config.frame = frame_;
    config.resolution_m = 0.05;
    config.min_m = {-1.0, -1.0, -1.0};
    config.max_m = {1.0, 1.0, 1.0};
    config.max_nodes = 1U << 16U;
    config.max_snapshots = max_snapshots;
    auto created = occupancy_map::Map::Create(config);
    if (!std::holds_alternative<std::unique_ptr<occupancy_map::Map>>(created)) {
      throw std::runtime_error("occupancy map refused its configuration");
    }
    map_ = std::move(std::get<std::unique_ptr<occupancy_map::Map>>(created));
    updater_.emplace(*map_, occupancy_map::SensorConfig{5.0});
  }
  ~Control() override { released_on_->store(std::this_thread::get_id()); }

  /// One occupied voxel at `point`, published at once (or refused).
  occupancy_map::Error publish(const occupancy_map::Point& point) {
    stamp_ns_ += 1'000'000;
    const std::array<occupancy_map::Point, 1> points{point};
    const auto inserted = updater_->Insert({0.0, 0.0, 0.9}, points, {}, stamp_ns_);
    if (inserted != occupancy_map::Error::kNone) return inserted;
    return map_->PublishDue(stamp_ns_);
  }
  [[nodiscard]] const occupancy_map::Map& map() const noexcept { return *map_; }

  [[nodiscard]] OccupancyMapView Read() const noexcept override {
    return incarnation_ == 0U ? OccupancyMapView{0U, map_->Read()}
                              : OccupancyMapView{incarnation_, Empty()};
  }
  [[nodiscard]] std::uint64_t Incarnation() const noexcept override { return incarnation_; }
  [[nodiscard]] std::size_t MaxSerializedBytes() const noexcept override { return 1U << 20U; }
  [[nodiscard]] occupancy_map::SnapshotPin Empty() const noexcept override {
    return map_->Empty();
  }
  [[nodiscard]] const std::string& Frame() const noexcept override { return frame_; }
  [[nodiscard]] CheckedOccupancyMask CheckMask(
      std::shared_ptr<const OccupancyMask> mask) const override {
    return {std::move(mask), OccupancyMaskRefusal::kNone};
  }
  [[nodiscard]] OccupancyMaskRefusal SetMask(std::uint64_t, CheckedOccupancyMask) override {
    return OccupancyMaskRefusal::kNone;
  }
  void SetMaskRequest(std::function<void()>) override {}
  [[nodiscard]] bool MasksSceneObjects() const override { return false; }
  std::uint64_t Clear() override { return 0U; }
  [[nodiscard]] std::uint64_t AppliedClear() const override { return 0U; }
  void Install() override { ++incarnation_; }
  void AfterCommit() noexcept override {}
  void Retire() override {}

 private:
  std::atomic<std::thread::id>* released_on_;
  std::string frame_{"cell"};
  std::unique_ptr<occupancy_map::Map> map_;
  std::optional<occupancy_map::Updater> updater_;  // Before the map goes.
  std::int64_t stamp_ns_ = 1'000'000'000;
  std::uint64_t incarnation_ = 0U;
};

/// The host's wake for its pending-discard settlement: owned by the
/// callback, bumped and notified without a lock (a futex wake).
struct Wake {
  std::atomic<std::uint32_t> count{0};
  std::atomic<std::thread::id> on{};
};

std::function<void()> waking(const std::shared_ptr<Wake>& wake) {
  return [wake] {
    wake->on.store(std::this_thread::get_id());
    wake->count.fetch_add(1);
    wake->count.notify_all();
  };
}

std::shared_ptr<const core::CollisionWorldSnapshot> world_with(
    const core::OccupancyMapSourcePtr& source) {
  auto world = std::make_shared<core::CollisionWorldSnapshot>();
  world->occupancy_map_source = source;
  return world;
}

TEST(OccupancyMapCollisionSource, ReadsTheControlsGatedView) {
  std::atomic<std::thread::id> released_on;
  auto control = std::make_shared<Control>(&released_on);
  const OccupancyMapCollisionSourceOwner owner(control, {});
  ASSERT_EQ(control->publish({0.0, 0.0, 0.0}), occupancy_map::Error::kNone);
  const auto live = control->map().Read();
  ASSERT_TRUE(live->collision);
  auto pin = owner.source()->Read();
  EXPECT_EQ(pin.revision, live->revision);
  EXPECT_EQ(pin.collision, live->collision.get());
  // A committed Load: the view is Empty() at once, though the live map
  // still holds its revision.
  control->Install();
  pin = owner.source()->Read();
  EXPECT_EQ(pin.revision, 0U);
  EXPECT_EQ(pin.collision, nullptr);
  EXPECT_TRUE(control->map().Read()->collision);
  EXPECT_THROW(OccupancyMapCollisionSourceOwner(nullptr, {}), std::invalid_argument);
}

TEST(OccupancyMapCollisionSource, TheReturnedPinHoldsItsRevisionThroughReusePressure) {
  // Two slots, the fewest the core allows. The source drops the control's
  // view inside Read(); only the returned pin's CollisionPin holds the
  // revision. While it is held its slot is never reused: once it is no
  // longer current, every publication is refused (never waited for) and its
  // tree stays as it was; released, the next publication fits.
  std::atomic<std::thread::id> released_on;
  auto control = std::make_shared<Control>(&released_on, 2U);
  const OccupancyMapCollisionSourceOwner owner(control, {});
  ASSERT_EQ(control->publish({0.0, 0.0, 0.0}), occupancy_map::Error::kNone);
  auto pin = std::optional<core::OccupancyMapPin>(owner.source()->Read());
  ASSERT_NE(pin->collision, nullptr);
  const coal::OcTree* const tree = pin->collision;
  const auto boxes = tree->toBoxes();
  const auto revision = pin->revision;

  ASSERT_EQ(control->publish({0.5, 0.0, 0.0}), occupancy_map::Error::kNone);
  for (int round = 0; round < 20; ++round) {
    EXPECT_EQ(control->publish({-0.5, -0.5 + 0.05 * round, 0.0}),
              occupancy_map::Error::kCapacityExceeded);
  }
  EXPECT_EQ(pin->revision, revision);
  EXPECT_EQ(pin->collision, tree);
  const auto held = tree->toBoxes();
  ASSERT_EQ(held.size(), boxes.size());
  for (std::size_t index = 0; index < held.size(); ++index) {
    EXPECT_EQ(held[index], boxes[index]);
  }
  // A Share() holds it as well; the slot frees only with the last pin.
  auto shared = pin->Share();
  pin.reset();
  EXPECT_EQ(control->publish({-0.5, 0.5, 0.0}), occupancy_map::Error::kCapacityExceeded);
  EXPECT_EQ(shared.collision, tree);
  shared = core::OccupancyMapPin{};
  EXPECT_EQ(control->publish({-0.5, 0.5, 0.0}), occupancy_map::Error::kNone);
}

TEST(OccupancyMapCollisionSource, RetirementReleasesTheControlOnTheOwnerAfterTheLastExternalHolder) {
  std::atomic<std::thread::id> released_on;
  auto control = std::make_shared<Control>(&released_on);
  ASSERT_EQ(control->publish({0.0, 0.0, 0.0}), occupancy_map::Error::kNone);
  const auto revision = control->map().Read()->revision;
  const auto wake = std::make_shared<Wake>();
  auto owner = std::make_unique<OccupancyMapCollisionSourceOwner>(std::move(control), waking(wake));

  // The retiring composition's own references: its publisher's current
  // world and a bundle of it.
  auto published = world_with(owner->source());
  auto bundle = published;
  // External holders, each with a pin it took through the world it keeps:
  // a cancelled job whose worker still runs, and an independent query.
  std::latch cancelled_may_finish(1);
  std::latch independent_may_finish(1);
  std::latch both_pinned(2);
  const auto holder = [&](std::latch& may_finish) {
    return std::thread([&, world = world_with(owner->source())]() mutable {
      auto pin = std::optional<core::OccupancyMapPin>(world->occupancy_map_source->Read());
      EXPECT_EQ(pin->revision, revision);
      both_pinned.count_down();
      may_finish.wait();
      pin.reset();    // The pin first,
      world.reset();  // then the world it was read from.
    });
  };
  std::thread cancelled = holder(cancelled_may_finish);
  std::thread independent = holder(independent_may_finish);
  both_pinned.wait();

  // 1. The Load that retires it: nothing new takes the source.
  owner->StopIssuing();
  EXPECT_EQ(owner->source(), nullptr);
  // 2. The composition's own references go, on the owner thread.
  published.reset();
  bundle.reset();
  EXPECT_TRUE(owner->held());
  // 3. The independent query finishes: the cancelled job still holds it.
  independent_may_finish.count_down();
  independent.join();
  EXPECT_TRUE(owner->held());
  EXPECT_EQ(wake->count.load(), 0U);
  // The cancelled job's worker returns last: it signals, on its thread.
  const auto cancelled_id = cancelled.get_id();
  cancelled_may_finish.count_down();
  wake->count.wait(0U);  // The host sleeps until woken; no polling.
  cancelled.join();
  EXPECT_EQ(wake->count.load(), 1U);
  EXPECT_EQ(wake->on.load(), cancelled_id);
  EXPECT_FALSE(owner->held());
  EXPECT_EQ(released_on.load(), std::thread::id{});  // Not on the job's thread.

  // 4. Woken, the host settles: the control's final release is here.
  owner.reset();
  EXPECT_EQ(released_on.load(), std::this_thread::get_id());
}

TEST(OccupancyMapCollisionSource, WithoutExternalHoldersRetirementReleasesAtOnce) {
  std::atomic<std::thread::id> released_on;
  const auto wake = std::make_shared<Wake>();
  auto owner = std::make_unique<OccupancyMapCollisionSourceOwner>(
      std::make_shared<Control>(&released_on), waking(wake));
  auto published = world_with(owner->source());
  owner->StopIssuing();
  EXPECT_TRUE(owner->held());
  published.reset();
  EXPECT_FALSE(owner->held());
  EXPECT_EQ(wake->count.load(), 1U);
  EXPECT_EQ(wake->on.load(), std::this_thread::get_id());
  EXPECT_EQ(released_on.load(), std::thread::id{});
  owner.reset();
  EXPECT_EQ(released_on.load(), std::this_thread::get_id());
}

}  // namespace
}  // namespace manyforge::roboplan_backend
