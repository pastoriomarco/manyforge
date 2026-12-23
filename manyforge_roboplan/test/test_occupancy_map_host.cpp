// The host's seams with the occupancy map (OD-649): the mask authority's
// protocol, the retired map's source release and the planner's encoding.

#include <gtest/gtest.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <atomic>
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <sys/resource.h>
#include <variant>
#include <vector>

#include "fake_host_error_history.hpp"

#include <manyforge_occupancy_map/occupancy_map.hpp>
#include <manyforge_roboplan/occupancy_map_control.hpp>
#include <manyforge_roboplan/occupancy_map_host.hpp>
#include <manyforge_roboplan/process_contained_candidate_client.hpp>
#include <manyforge_roboplan/occupancy_mask_authority.hpp>

namespace manyforge::roboplan_backend {
namespace {

/// A map control over a real map core that records the host's calls.
class RecordingControl final : public IOccupancyMapControl {
 public:
  explicit RecordingControl(std::size_t max_snapshots = 4U) {
    occupancy_map::Config config;
    config.frame = frame_;
    config.resolution_m = 0.05;
    config.min_m = {-1.0, -1.0, -1.0};
    config.max_m = {1.0, 1.0, 1.0};
    config.max_nodes = 1U << 16U;
    config.max_snapshots = max_snapshots;
    config.on_release = [releases = releases] { releases->fetch_add(1U); };
    auto created = occupancy_map::Map::Create(config);
    if (!std::holds_alternative<std::unique_ptr<occupancy_map::Map>>(created)) {
      throw std::runtime_error("occupancy map refused its configuration");
    }
    map_ = std::move(std::get<std::unique_ptr<occupancy_map::Map>>(created));
    updater_.emplace(*map_, occupancy_map::SensorConfig{5.0});
  }

  /// Owner side: one cloud, published at once (or refused).
  occupancy_map::Error publish(const std::vector<occupancy_map::Point> &points) {
    stamp_ns_ += 1'000'000;
    const auto inserted = updater_->Insert({0.0, 0.0, 0.9}, points, {}, stamp_ns_);
    if (inserted != occupancy_map::Error::kNone) return inserted;
    return map_->PublishDue(stamp_ns_);
  }
  /// Owner side: the map emptied (a Clear; a restarted owner's first act).
  occupancy_map::Error clear() {
    stamp_ns_ += 1'000'000;
    return map_->Clear(stamp_ns_);
  }

  [[nodiscard]] OccupancyMapView Read() const noexcept override {
    return {incarnation_.load(), incarnation_.load() == 0U ? map_->Read() : map_->Empty()};
  }
  [[nodiscard]] std::uint64_t Incarnation() const noexcept override {
    return incarnation_.load();
  }
  [[nodiscard]] std::size_t MaxSerializedBytes() const noexcept override { return max_bytes; }
  [[nodiscard]] occupancy_map::SnapshotPin Empty() const noexcept override {
    return map_->Empty();
  }
  [[nodiscard]] const std::string &Frame() const noexcept override { return frame_; }
  [[nodiscard]] CheckedOccupancyMask CheckMask(
      std::shared_ptr<const OccupancyMask> mask) const override {
    calls.push_back("check");
    checked_masks.push_back(mask);
    return {std::move(mask), check_result};
  }
  [[nodiscard]] OccupancyMaskRefusal SetMask(std::uint64_t incarnation,
                                             CheckedOccupancyMask mask) override {
    calls.push_back("set");
    set_incarnations.push_back(incarnation);
    set_masks.push_back(mask.mask);
    if (incarnation != incarnation_.load()) return OccupancyMaskRefusal::kStale;
    return mask.refusal;
  }
  void SetMaskRequest(std::function<void()> request) override {
    calls.push_back("request");
    request_ = std::move(request);
  }
  [[nodiscard]] bool MasksSceneObjects() const override { return false; }
  std::uint64_t Clear() override { return 0U; }
  [[nodiscard]] std::uint64_t AppliedClear() const override { return 0U; }
  void Install() override {
    calls.push_back("install");
    incarnation_.fetch_add(1U);
  }
  void AfterCommit() noexcept override { calls.push_back("after_commit"); }
  void Retire() override {}

  /// The map's owner asks for the mask again (a Clear for a rewound clock).
  void Ask() const { request_(); }

  std::size_t max_bytes{1U << 20U};
  std::shared_ptr<std::atomic<std::uint64_t>> releases =
      std::make_shared<std::atomic<std::uint64_t>>(0U);
  OccupancyMaskRefusal check_result{OccupancyMaskRefusal::kNone};
  mutable std::vector<std::string> calls;
  mutable std::vector<std::shared_ptr<const OccupancyMask>> checked_masks;
  std::vector<std::uint64_t> set_incarnations;
  std::vector<std::shared_ptr<const OccupancyMask>> set_masks;

 private:
  std::string frame_{"cell"};
  std::unique_ptr<occupancy_map::Map> map_;
  std::optional<occupancy_map::Updater> updater_;  // Before the map goes.
  std::int64_t stamp_ns_ = 1'000'000'000;
  std::atomic<std::uint64_t> incarnation_{0U};
  std::function<void()> request_;
};

struct Host final {
  std::atomic<bool> failed{false};
  std::int64_t now_ns{5'000'000'000};
  OccupancyMaskAuthority::Ports ports() {
    return {[this] { return now_ns; }, [this] { return failed.load(); }};
  }
};

std::shared_ptr<const OccupancyMask> mask_of(const std::uint64_t world_revision) {
  auto mask = std::make_shared<OccupancyMask>();
  mask->world_revision = world_revision;
  mask->valid_from_ns = 1'000'000'000;
  mask->empty_world = true;
  return mask;
}

using Outcome = OccupancyMaskAuthority::Outcome;

TEST(OccupancyMaskAuthority, RegistersItsRequestOnceBeforeAnyInstall) {
  auto control = std::make_shared<RecordingControl>();
  Host host;
  const OccupancyMaskAuthority authority(control, host.ports());
  control->Install();
  control->Install();  // A later Load keeps the control and the authority.
  EXPECT_EQ(control->calls, (std::vector<std::string>{"request", "install", "install"}));
  EXPECT_EQ(authority.Incarnation(), 2U);
  EXPECT_THROW(OccupancyMaskAuthority(nullptr, host.ports()), std::invalid_argument);
}

TEST(OccupancyMaskAuthority, SetsTheCheckedObjectWithTheIncarnationSampledAtPublication) {
  auto control = std::make_shared<RecordingControl>();
  Host host;
  OccupancyMaskAuthority authority(control, host.ports());
  const auto builder = std::make_shared<CollisionBuildWake>();
  EXPECT_EQ(authority.Designate(builder), nullptr);
  control->Install();
  control->calls.clear();
  // Sampled under the builder's locks: one atomic load, nothing reaches the map.
  const auto incarnation = authority.Incarnation();
  EXPECT_TRUE(control->calls.empty());
  const auto mask = mask_of(3U);
  EXPECT_EQ(authority.Submit(*builder, incarnation, mask), Outcome(OccupancyMaskRefusal::kNone));
  EXPECT_EQ(control->calls, (std::vector<std::string>{"check", "set", "after_commit"}));
  EXPECT_EQ(control->checked_masks.back(), mask);
  EXPECT_EQ(control->set_masks.back(), mask);
  EXPECT_EQ(control->set_incarnations.back(), 1U);

  // A Load between the publication and the submission: the sampled
  // incarnation is sent (stale), and the map's owner is still woken.
  const auto sampled = authority.Incarnation();
  control->Install();
  control->calls.clear();
  EXPECT_EQ(authority.Submit(*builder, sampled, mask_of(4U)), Outcome(OccupancyMaskRefusal::kStale));
  EXPECT_EQ(control->set_incarnations.back(), 1U);
  EXPECT_EQ(control->calls, (std::vector<std::string>{"check", "set", "after_commit"}));
}

TEST(OccupancyMaskAuthority, ARefusedMaskStillWakesTheMapsOwner) {
  auto control = std::make_shared<RecordingControl>();
  control->check_result = OccupancyMaskRefusal::kIncomplete;
  Host host;
  OccupancyMaskAuthority authority(control, host.ports());
  const auto builder = std::make_shared<CollisionBuildWake>();
  static_cast<void>(authority.Designate(builder));
  control->calls.clear();
  EXPECT_EQ(authority.Submit(*builder, 0U, mask_of(1U)), Outcome(OccupancyMaskRefusal::kIncomplete));
  EXPECT_EQ(control->calls, (std::vector<std::string>{"check", "set", "after_commit"}));
}

TEST(OccupancyMaskAuthority, AFailedCandidateNeverTakesTheLiveRequest) {
  // A candidate that keeps the control builds its own projections; until
  // its install designates one of them, the live builder keeps the request
  // and the submissions; a Load that fails never designates.
  auto control = std::make_shared<RecordingControl>();
  Host host;
  OccupancyMaskAuthority authority(control, host.ports());
  const auto live = std::make_shared<CollisionBuildWake>();
  const auto candidate = std::make_shared<CollisionBuildWake>();
  static_cast<void>(authority.Designate(live));
  ASSERT_TRUE(authority.Submit(*live, 0U, mask_of(1U)).has_value());
  control->calls.clear();
  EXPECT_FALSE(authority.Submit(*candidate, 0U, mask_of(2U)).has_value());
  EXPECT_TRUE(control->calls.empty());
  const auto live_before = live->word().load();
  const auto candidate_before = candidate->word().load();
  control->Ask();
  EXPECT_EQ(live->word().load(), live_before + 1U);
  EXPECT_EQ(candidate->word().load(), candidate_before);
  EXPECT_FALSE(authority.ServiceRequest(*candidate).has_value());
  EXPECT_TRUE(authority.ServiceRequest(*live).has_value());
}

TEST(OccupancyMaskAuthority, OnlyTheDesignatedOfTwoProjectionsSubmits) {
  auto control = std::make_shared<RecordingControl>();
  Host host;
  OccupancyMaskAuthority authority(control, host.ports());
  const auto first = std::make_shared<CollisionBuildWake>();
  const auto second = std::make_shared<CollisionBuildWake>();
  static_cast<void>(authority.Designate(first));
  EXPECT_TRUE(authority.Submit(*first, 0U, mask_of(5U)).has_value());
  EXPECT_FALSE(authority.Submit(*second, 0U, mask_of(9U)).has_value());
  EXPECT_EQ(control->set_masks.size(), 1U);
  // The install moves the duty: the displaced builder is handed back.
  EXPECT_EQ(authority.Designate(second), first);
  EXPECT_FALSE(authority.Submit(*first, 0U, mask_of(6U)).has_value());
  EXPECT_TRUE(authority.Submit(*second, 0U, mask_of(7U)).has_value());
  EXPECT_EQ(control->set_masks.size(), 2U);
}

TEST(OccupancyMaskAuthority, ADelayedOlderSubmissionNeverReplacesTheReissuedMask) {
  auto control = std::make_shared<RecordingControl>();
  Host host;
  OccupancyMaskAuthority authority(control, host.ports());
  const auto builder = std::make_shared<CollisionBuildWake>();
  static_cast<void>(authority.Designate(builder));
  // Nothing submitted yet: a request sends nothing.
  control->Ask();
  EXPECT_FALSE(authority.ServiceRequest(*builder).has_value());

  const auto newer = mask_of(7U);
  ASSERT_TRUE(authority.Submit(*builder, 0U, newer).has_value());
  // An older world's mask, delayed: sent (the map refuses it as stale) but
  // never kept for reissue.
  ASSERT_TRUE(authority.Submit(*builder, 0U, mask_of(5U)).has_value());
  control->calls.clear();
  // A Clear for a rewound stamp clock: the map asks, the builder wakes.
  host.now_ns = 2'000'000;
  const auto woken = builder->word().load();
  control->Ask();
  EXPECT_EQ(builder->word().load(), woken + 1U);
  EXPECT_TRUE(control->calls.empty());  // The request only wakes.
  const auto reissued = authority.ServiceRequest(*builder);
  ASSERT_TRUE(reissued.has_value());
  EXPECT_EQ(*reissued, Outcome(OccupancyMaskRefusal::kNone));
  EXPECT_EQ(control->calls, (std::vector<std::string>{"check", "set", "after_commit"}));
  const auto &sent = control->set_masks.back();
  EXPECT_NE(sent, newer);
  EXPECT_EQ(sent->world_revision, 7U);
  EXPECT_EQ(sent->valid_from_ns, 2'000'000);
  EXPECT_EQ(control->set_incarnations.back(), 0U);
  // Served once.
  EXPECT_FALSE(authority.ServiceRequest(*builder).has_value());
}

TEST(OccupancyMaskAuthority, SendsNothingToAnOwnerInTerminalFault) {
  auto control = std::make_shared<RecordingControl>();
  Host host;
  OccupancyMaskAuthority authority(control, host.ports());
  const auto builder = std::make_shared<CollisionBuildWake>();
  static_cast<void>(authority.Designate(builder));
  ASSERT_TRUE(authority.Submit(*builder, 0U, mask_of(1U)).has_value());
  host.failed.store(true);
  control->calls.clear();
  const auto submitted = authority.Submit(*builder, 0U, mask_of(2U));
  ASSERT_TRUE(submitted.has_value());
  EXPECT_FALSE(submitted->has_value());
  control->Ask();
  const auto reissued = authority.ServiceRequest(*builder);
  ASSERT_TRUE(reissued.has_value());
  EXPECT_FALSE(reissued->has_value());
  EXPECT_TRUE(control->calls.empty());
}

/// A collision world as a cancelled pass keeps it: it holds the map's
/// source until its worker returns.
struct CancelledPass final {
  std::shared_ptr<const core::IOccupancyMapSource> world_source;
};

TEST(OccupancyMapHost, ARetiredMapWaitsForACancelledPassAndIsReleasedOnTheOwnerThread) {
  // The host's retirement (OD-649): StopIssuing at the committed Load, the
  // retiring composition goes (with it the map's planner feed, a holder of
  // the source) and only the retiring-map hold (RetiringOccupancyMap: the
  // source owner and the control) waits, while a cancelled pass still holds
  // its world; its worker's release wakes the host, which then releases the
  // hold (the control's final release) on its own thread.
  auto control = std::make_shared<RecordingControl>();
  std::weak_ptr<RecordingControl> watched = control;
  std::atomic<int> wakes{0};
  std::atomic<std::thread::id> released_on{};
  Host host;
  auto made = MakeOccupancyMapHost(core::ControllableComponentId("map"), std::move(control),
                                   host.ports(), [&] {
                                     released_on.store(std::this_thread::get_id());
                                     wakes.fetch_add(1);
                                   });
  ASSERT_TRUE(made.ok());
  auto map = std::move(made.value());
  // The world (and so the pass) holds the source; the composition's
  // projections are gone.
  CancelledPass pass{map->source->source()};
  ASSERT_NE(pass.world_source, nullptr);
  map->source->StopIssuing();
  std::vector<RetiringOccupancyMap> retiring{{map->source, map->control}};
  map.reset();  // The composition is released at once.
  const auto settle = [&] {
    std::erase_if(retiring, [](const auto &each) { return !each.source->held(); });
  };
  settle();
  ASSERT_EQ(retiring.size(), 1U);  // Still held by the pass.
  EXPECT_EQ(wakes.load(), 0);
  EXPECT_FALSE(watched.expired());
  std::thread worker([&] { pass.world_source.reset(); });  // The worker returns.
  const auto worker_id = worker.get_id();
  worker.join();
  EXPECT_EQ(wakes.load(), 1);
  EXPECT_EQ(released_on.load(), worker_id);
  EXPECT_FALSE(watched.expired());  // The release only woke the host.
  settle();                         // Woken: on the owner thread.
  EXPECT_TRUE(retiring.empty());
  EXPECT_TRUE(watched.expired());
}

/// A planner feed as MakeOccupancyMapHost makes it (no source).
std::shared_ptr<PlannerOccupancyMapFeed> feed_of(std::shared_ptr<IOccupancyMapControl> control) {
  auto initial = EncodeEmptyOccupancyMapForPlanner(*control);
  if (!initial.ok()) throw std::runtime_error("initial encoding failed");
  return std::make_shared<PlannerOccupancyMapFeed>(std::move(control), nullptr,
                                                   std::move(initial.value()));
}

/// The memfd's bytes.
occupancy_map::Bytes bytes_of(const RoboPlanOccupancyMap &map) {
  occupancy_map::Bytes bytes(map.size_bytes());
  const auto read = ::pread(map.descriptor(), bytes.data(), bytes.size(), 0);
  if (read != static_cast<ssize_t>(bytes.size())) throw std::runtime_error("short memfd read");
  return bytes;
}

TEST(EncodeOccupancyMapForPlanner, HoldsTheViewThroughSerializeUnderReusePressure) {
  // Two slots: a publication reuses the only free slot as soon as a pin is
  // dropped. Each encoding must carry exactly the revision it pinned: the
  // content the producer published under that revision.
  auto control = std::make_shared<RecordingControl>(2U);
  std::mutex published_mutex;
  std::map<std::uint64_t, std::size_t> leaves_by_revision;
  std::atomic<bool> stop{false};
  std::thread producer([&] {
    for (int round = 0; !stop.load(); ++round) {
      std::vector<occupancy_map::Point> cloud;
      for (int index = 0; index <= round % 7; ++index) {
        cloud.push_back({-0.5 + 0.1 * index, 0.1 * (round % 5), 0.0});
      }
      if (control->publish(cloud) != occupancy_map::Error::kNone) continue;
      const auto view = control->Read();
      std::lock_guard lock(published_mutex);
      leaves_by_revision.emplace(view.snapshot->revision,
                                 view.snapshot->tree->getNumLeafNodes());
    }
  });
  std::vector<std::pair<std::uint64_t, std::size_t>> encoded;
  for (int round = 0; round < 200; ++round) {
    auto result = EncodeOccupancyMapForPlanner(*control);
    ASSERT_TRUE(result.ok());
    const auto &offer = result.value();
    EXPECT_EQ(offer.incarnation, 0U);
    ASSERT_NE(offer.map, nullptr);
    auto decoded = occupancy_map::Deserialize(bytes_of(*offer.map), 1U << 16U);
    ASSERT_TRUE(std::holds_alternative<occupancy_map::Snapshot>(decoded));
    const auto &snapshot = std::get<occupancy_map::Snapshot>(decoded);
    EXPECT_EQ(snapshot.revision, offer.revision);  // The wire revision.
    encoded.emplace_back(offer.revision, snapshot.tree->getNumLeafNodes());
  }
  stop.store(true);
  producer.join();
  std::lock_guard lock(published_mutex);
  for (const auto &[revision, leaves] : encoded) {
    if (revision == 0U) continue;  // The initial empty revision.
    const auto found = leaves_by_revision.find(revision);
    if (found == leaves_by_revision.end()) continue;  // Superseded before recorded.
    EXPECT_EQ(leaves, found->second) << "revision " << revision;
  }
}

TEST(EncodeOccupancyMapForPlanner, ReleasesThePinBeforeReturning) {
  // Two slots, no other reader: once the encoding returns, its revision is
  // free again, so the next publication fits after a newer one.
  auto control = std::make_shared<RecordingControl>(2U);
  ASSERT_EQ(control->publish({{0.0, 0.0, 0.0}}), occupancy_map::Error::kNone);
  const auto releases = control->releases->load();
  const auto result = EncodeOccupancyMapForPlanner(*control);
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(control->releases->load(), releases + 1U);
  ASSERT_EQ(control->publish({{0.5, 0.0, 0.0}}), occupancy_map::Error::kNone);
  EXPECT_EQ(control->publish({{-0.5, 0.0, 0.0}}), occupancy_map::Error::kNone);
}

TEST(PlannerOccupancyMapSlot, AnotherMapOrNoneStartsAGenerationAKeptOneDoesNot) {
  PlannerOccupancyMapSlot slot;
  EXPECT_EQ(slot.Feed().generation, 0U);
  const auto first = feed_of(std::make_shared<RecordingControl>());
  const auto second = feed_of(std::make_shared<RecordingControl>());
  slot.Bind(nullptr);  // Still no map: the same generation.
  EXPECT_EQ(slot.Feed().generation, 0U);
  slot.Bind(first);
  EXPECT_EQ(slot.Feed().generation, 1U);
  slot.Bind(first);  // A Load that keeps the map.
  EXPECT_EQ(slot.Feed().generation, 1U);
  EXPECT_EQ(slot.Feed().feed, first);
  slot.Bind(second);  // Replaced.
  EXPECT_EQ(slot.Feed().generation, 2U);
  slot.Bind(nullptr);  // Removed.
  EXPECT_EQ(slot.Feed().generation, 3U);
  EXPECT_EQ(slot.Feed().feed, nullptr);
}

TEST(PlannerOccupancyMapFeed, EncodesEachRevisionOnce) {
  auto control = std::make_shared<RecordingControl>();
  auto feed = feed_of(control);
  ASSERT_EQ(control->publish({{0.0, 0.0, 0.0}}), occupancy_map::Error::kNone);
  const auto first = feed->Current();
  ASSERT_NE(first.map, nullptr);
  EXPECT_EQ(first.revision, control->Read().snapshot->revision);
  EXPECT_EQ(feed->Current().map, first.map);  // Unchanged: the same encoding.
  ASSERT_EQ(control->publish({{0.5, 0.0, 0.0}}), occupancy_map::Error::kNone);
  const auto second = feed->Current();
  EXPECT_NE(second.map, first.map);
  EXPECT_EQ(second.revision, first.revision + 1U);
  control->Install();  // A Load: a new incarnation, emptied.
  const auto loaded = feed->Current();
  EXPECT_NE(loaded.map, second.map);
  EXPECT_EQ(loaded.incarnation, 1U);
}

TEST(OccupancyMapHost, AfterARecoveredOwnerTheMaskAndThePlannerFeedResume) {
  // OD-649 D8: Recover of a failed owner starts a new owner with an empty
  // map in the same incarnation. Nothing is sent while the owner is failed;
  // after the Recover the new owner's request reissues the world's latest
  // mask, and the planner's feed moves on to the emptied revision.
  auto control = std::make_shared<RecordingControl>();
  Host host;
  OccupancyMaskAuthority authority(control, host.ports());
  const auto builder = std::make_shared<CollisionBuildWake>();
  static_cast<void>(authority.Designate(builder));
  auto feed = feed_of(control);
  ASSERT_EQ(control->publish({{0.0, 0.0, 0.0}}), occupancy_map::Error::kNone);
  ASSERT_TRUE(authority.Submit(*builder, 0U, mask_of(1U)).has_value());
  const auto served = feed->Current();
  ASSERT_NE(served.map, nullptr);
  // The owner fails: the next world's mask is kept, not sent.
  host.failed.store(true);
  control->calls.clear();
  const auto submitted = authority.Submit(*builder, 0U, mask_of(2U));
  ASSERT_TRUE(submitted.has_value());
  EXPECT_FALSE(submitted->has_value());
  EXPECT_TRUE(control->calls.empty());
  // Recover: the fault clears; the new owner empties the map and asks.
  host.failed.store(false);
  ASSERT_EQ(control->clear(), occupancy_map::Error::kNone);
  control->Ask();
  const auto reissued = authority.ServiceRequest(*builder);
  ASSERT_TRUE(reissued.has_value());
  EXPECT_EQ(*reissued, OccupancyMaskRefusal::kNone);
  EXPECT_EQ(control->set_masks.back()->world_revision, 2U);
  EXPECT_EQ(control->set_incarnations.back(), 0U);
  const auto resumed = feed->Current();
  EXPECT_EQ(resumed.incarnation, served.incarnation);
  EXPECT_GT(resumed.revision, served.revision);
  EXPECT_NE(resumed.map, served.map);
}

TEST(OccupancyMapHost, AMapLargerThanAPlannerTakesIsRefusedAtConfiguration) {
  Host host;
  auto control = std::make_shared<RecordingControl>();
  control->max_bytes = kDefaultPlannerOccupancyMapBytes + 1U;
  std::weak_ptr<RecordingControl> watched = control;
  const auto refused = MakeOccupancyMapHost(core::ControllableComponentId("map"),
                                            std::move(control), host.ports(), [] {});
  ASSERT_FALSE(refused.ok());
  EXPECT_EQ(refused.error().code, "occupancy_map_planner_bound_exceeded");
  EXPECT_TRUE(watched.expired());  // Nothing of it was made.
  auto fits = std::make_shared<RecordingControl>();
  fits->max_bytes = kDefaultPlannerOccupancyMapBytes;
  EXPECT_TRUE(MakeOccupancyMapHost(core::ControllableComponentId("map"), std::move(fits),
                                   host.ports(), [] {})
                  .ok());
}

TEST(PlannerOccupancyMapFeed, AFeedCopyHoldsTheSourceSoTheHostReleasesTheControl) {
  // A planner thread's copy of the feed outlives the host's references: it
  // holds the source, so the source is released (and the host woken) only
  // when that copy goes, and the control stays with its owner.
  Host host;
  auto control = std::make_shared<RecordingControl>();
  std::weak_ptr<RecordingControl> watched = control;
  std::atomic<int> wakes{0};
  auto map = MakeOccupancyMapHost(core::ControllableComponentId("map"), std::move(control),
                                  host.ports(), [&] { wakes.fetch_add(1); })
                 .value();
  auto planner_copy = map->planner;
  // The retiring-map hold keeps the source owner and the control; the rest
  // of the map's host goes with its composition.
  auto owner = map->source;
  auto held_control = map->control;
  owner->StopIssuing();
  map.reset();
  EXPECT_TRUE(owner->held());  // The planner's copy.
  EXPECT_EQ(wakes.load(), 0);
  std::thread planner([&] { planner_copy.reset(); });
  planner.join();
  EXPECT_FALSE(owner->held());
  EXPECT_EQ(wakes.load(), 1);
  EXPECT_FALSE(watched.expired());  // Still the owner's.
  owner.reset();
  held_control.reset();
  EXPECT_TRUE(watched.expired());
}

/// Forwards to a RecordingControl; counts the reads, and the read marked
/// `gate` waits (before reading) until the test opens it.
class GatedControl final : public IOccupancyMapControl {
 public:
  explicit GatedControl(std::shared_ptr<RecordingControl> inner) : inner_(std::move(inner)) {}
  [[nodiscard]] OccupancyMapView Read() const noexcept override {
    if (reads.fetch_add(1U) + 1U == gate) {
      entered.set_value();
      opened.wait();
    }
    return inner_->Read();
  }
  [[nodiscard]] std::uint64_t Incarnation() const noexcept override {
    return inner_->Incarnation();
  }
  [[nodiscard]] std::size_t MaxSerializedBytes() const noexcept override {
    return inner_->MaxSerializedBytes();
  }
  [[nodiscard]] occupancy_map::SnapshotPin Empty() const noexcept override {
    return inner_->Empty();
  }
  [[nodiscard]] const std::string &Frame() const noexcept override { return inner_->Frame(); }
  [[nodiscard]] CheckedOccupancyMask CheckMask(
      std::shared_ptr<const OccupancyMask> mask) const override {
    return inner_->CheckMask(std::move(mask));
  }
  [[nodiscard]] OccupancyMaskRefusal SetMask(std::uint64_t incarnation,
                                             CheckedOccupancyMask mask) override {
    return inner_->SetMask(incarnation, std::move(mask));
  }
  void SetMaskRequest(std::function<void()> request) override {
    inner_->SetMaskRequest(std::move(request));
  }
  [[nodiscard]] bool MasksSceneObjects() const override { return false; }
  std::uint64_t Clear() override { return 0U; }
  [[nodiscard]] std::uint64_t AppliedClear() const override { return 0U; }
  void Install() override { inner_->Install(); }
  void AfterCommit() noexcept override {}
  void Retire() override {}

  mutable std::atomic<std::uint64_t> reads{0U};
  std::uint64_t gate{0U};
  mutable std::promise<void> entered;
  std::shared_future<void> opened;

 private:
  std::shared_ptr<RecordingControl> inner_;
};

TEST(PlannerOccupancyMapFeed, OneCallerEncodesAtATimeWithNoLockHeld) {
  // While one caller reads and encodes (no lock held), another returns at
  // once with the last encoding, without reading the map (the map's one
  // planner reader); the encoder's newer result follows.
  auto recording = std::make_shared<RecordingControl>();
  auto control = std::make_shared<GatedControl>(recording);
  std::promise<void> open;
  control->opened = open.get_future().share();
  control->gate = 2U;  // The second read: the encoding of the second revision.
  auto feed = feed_of(control);
  ASSERT_EQ(recording->publish({{0.0, 0.0, 0.0}}), occupancy_map::Error::kNone);
  const auto first = feed->Current();
  ASSERT_NE(first.map, nullptr);
  ASSERT_EQ(recording->publish({{0.5, 0.0, 0.0}}), occupancy_map::Error::kNone);
  auto encoder = std::async(std::launch::async, [&] { return feed->Current(); });
  control->entered.get_future().wait();  // The encoder is reading.
  auto other = std::async(std::launch::async, [&] { return feed->Current(); });
  ASSERT_EQ(other.wait_for(std::chrono::seconds(10)), std::future_status::ready);
  const auto returned = other.get();
  EXPECT_EQ(returned.map, first.map);       // The last encoding done.
  EXPECT_EQ(control->reads.load(), 2U);     // It did not read the map.
  open.set_value();
  const auto encoded = encoder.get();
  EXPECT_EQ(encoded.revision, first.revision + 1U);
  EXPECT_EQ(feed->Current().map, encoded.map);  // Forward only, encoded once.
}

// The planner keeping an old map is one condition in History until an encoding
// succeeds, however many revisions fail meanwhile.
TEST(PlannerOccupancyMapFeed, AFailedEncodingIsOneConditionUntilOneSucceeds) {
  using Kind = HostErrorReport::Kind;
  testing_support::ScopedHostErrorHistory history;
  auto control = std::make_shared<RecordingControl>();
  auto feed = feed_of(control);
  ASSERT_EQ(control->publish({{0.0, 0.0, 0.0}}), occupancy_map::Error::kNone);
  const auto first = feed->Current();
  rlimit saved{};
  ASSERT_EQ(::getrlimit(RLIMIT_NOFILE, &saved), 0);
  const auto current_without_descriptors = [&] {
    const int lowest_free = ::dup(0);
    ::close(lowest_free);
    rlimit lowered = saved;
    lowered.rlim_cur = static_cast<rlim_t>(lowest_free);
    static_cast<void>(::setrlimit(RLIMIT_NOFILE, &lowered));
    auto current = feed->Current();
    static_cast<void>(::setrlimit(RLIMIT_NOFILE, &saved));
    return current;
  };
  ASSERT_EQ(control->publish({{0.5, 0.0, 0.0}}), occupancy_map::Error::kNone);
  EXPECT_EQ(current_without_descriptors().map, first.map);
  EXPECT_EQ(current_without_descriptors().map, first.map);
  ASSERT_EQ(control->publish({{0.0, 0.5, 0.0}}), occupancy_map::Error::kNone);
  EXPECT_EQ(current_without_descriptors().map, first.map);
  auto reports = history->reports();
  ASSERT_EQ(reports.size(), 1U);
  EXPECT_EQ(reports.front().kind, Kind::kRaised);
  EXPECT_EQ(reports.front().error.code, "occupancy_map_planner_encoding_failed");
  EXPECT_EQ(reports.front().error.reason,
            std::optional(core::ErrorReason::occupancy_map_update_kept_previous));
  EXPECT_NE(reports.front().error.external_text, nullptr);
  EXPECT_NE(feed->Current().map, first.map);
  EXPECT_NE(feed->Current().map, first.map);
  EXPECT_EQ(history->count(Kind::kRaised), 1U);
  EXPECT_EQ(history->count(Kind::kCleared), 1U);
}

TEST(PlannerOccupancyMapSlot, ABindSharesTheInitialEncodingWhileAFirstEncodingIsUnderWay) {
  // A Load starts from an empty map: its sealed bytes are made with the map
  // (MakeOccupancyMapHost, from Empty(), no reader slot); Bind attaches the
  // installed incarnation before the feed is exposed, encoding nothing. A
  // caller that finds the first real encoding under way gets them, never
  // "no map".
  auto recording = std::make_shared<RecordingControl>();
  auto control = std::make_shared<GatedControl>(recording);
  std::promise<void> open;
  control->opened = open.get_future().share();
  control->gate = 1U;  // The first read: the first published revision.
  Host host;
  auto feed = MakeOccupancyMapHost(core::ControllableComponentId("map"), control,
                                   host.ports(), [] {})
                  .value()
                  ->planner;
  PlannerOccupancyMapSlot slot;
  slot.Bind(feed);
  EXPECT_EQ(control->reads.load(), 0U);  // Nothing read: Empty() only.
  EXPECT_EQ(slot.Generation(), 1U);
  ASSERT_EQ(recording->publish({{0.0, 0.0, 0.0}}), occupancy_map::Error::kNone);
  auto encoder = std::async(std::launch::async, [&] { return feed->Current(); });
  control->entered.get_future().wait();  // The first encoding of a revision.
  const auto initial = slot.Feed().feed->Current();
  ASSERT_NE(initial.map, nullptr);  // The initial (empty) encoding, not none.
  EXPECT_EQ(initial.incarnation, control->Incarnation());
  EXPECT_EQ(initial.revision, 0U);
  open.set_value();
  const auto encoded = encoder.get();
  EXPECT_GT(encoded.revision, initial.revision);
  slot.Bind(feed);  // A kept map, same incarnation: its encoding stays.
  EXPECT_EQ(feed->Current().map, encoded.map);
  // A Load that keeps the map installs it again (a new incarnation): Bind
  // starts a new generation and attaches the incarnation to the same initial
  // bytes, so the first request of it shares them, never the previous
  // incarnation's revision.
  control->Install();
  slot.Bind(feed);
  EXPECT_EQ(slot.Generation(), 2U);
  slot.Bind(feed);  // Nothing changed (a refused Apply): the same generation.
  EXPECT_EQ(slot.Generation(), 2U);
  const auto reloaded = slot.Feed().feed->Current();
  EXPECT_EQ(reloaded.incarnation, control->Incarnation());
  EXPECT_GT(reloaded.incarnation, initial.incarnation);
  EXPECT_EQ(reloaded.revision, 0U);
  EXPECT_EQ(reloaded.map, initial.map);
}

TEST(OccupancyMapHost, AnInitialEncodingFailureRefusesTheMapBeforeAnyEffect) {
  // The planner's initial encoding is made with the map, before any of it:
  // its failure (here the memfd, at the descriptor limit) refuses the map
  // with its typed error, nothing of it is made, and the installed
  // predecessor stays bound.
  Host host;
  PlannerOccupancyMapSlot slot;
  const auto predecessor = feed_of(std::make_shared<RecordingControl>());
  slot.Bind(predecessor);
  auto control = std::make_shared<RecordingControl>();
  auto *recorded = control.get();
  std::weak_ptr<RecordingControl> watched = control;
  rlimit saved{};
  ASSERT_EQ(::getrlimit(RLIMIT_NOFILE, &saved), 0);
  const int lowest_free = ::dup(0);
  ASSERT_GE(lowest_free, 0);
  ::close(lowest_free);
  rlimit lowered = saved;
  lowered.rlim_cur = static_cast<rlim_t>(lowest_free);
  ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &lowered), 0);
  auto refused = MakeOccupancyMapHost(core::ControllableComponentId("map"), control,
                                      host.ports(), [] {});
  ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &saved), 0);
  ASSERT_FALSE(refused.ok());
  EXPECT_EQ(refused.error().code, "occupancy_map_planner_encoding_failed");
  EXPECT_TRUE(recorded->calls.empty());  // No mask request registered.
  control.reset();
  EXPECT_TRUE(watched.expired());  // Nothing of it was kept.
  EXPECT_EQ(slot.Feed().feed, predecessor);
  EXPECT_EQ(slot.Generation(), 1U);
  // With descriptors again, the same map is made.
  EXPECT_TRUE(MakeOccupancyMapHost(core::ControllableComponentId("map"),
                                   std::make_shared<RecordingControl>(), host.ports(), [] {})
                  .ok());
}

}  // namespace
}  // namespace manyforge::roboplan_backend
