// Audit R2 review findings 1 and 3: the Manager command lane's two
// schedules (command_lane_schedule_internal.hpp). A failing runtime
// reconciliation never masks scene-runtime work (a carried-object loss
// publication, a pose expiry); a failed scene read backs off on its own.
// Time is given, never slept.

#include "../src/command_lane_schedule_internal.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <utility>

namespace manyforge::headless::detail {
namespace {

using namespace std::chrono_literals;
using Clock = CommandLaneSchedule::Clock;

constexpr std::int64_t kMs = 1'000'000;

TEST(CommandLaneSchedule, NothingAskedWaitsWithoutLimit) {
  CommandLaneSchedule schedule(500ms);
  const auto now = Clock::now();
  EXPECT_FALSE(schedule.TakeRuntimePass(false, now));
  EXPECT_FALSE(schedule.TakeScenePublication(false, false, now));
  EXPECT_EQ(schedule.WaitMs(now, std::nullopt), -1);
}

TEST(CommandLaneSchedule, AFailedRuntimePassRetriesAfterTheWaitOnly) {
  CommandLaneSchedule schedule(500ms);
  const auto now = Clock::now();
  ASSERT_TRUE(schedule.TakeRuntimePass(true, now));
  schedule.RuntimePassEnded(false, now);
  EXPECT_FALSE(schedule.TakeRuntimePass(false, now + 499ms));
  EXPECT_EQ(schedule.WaitMs(now, std::nullopt), 500);
  EXPECT_TRUE(schedule.TakeRuntimePass(false, now + 500ms));
  schedule.RuntimePassEnded(true, now + 500ms);
  EXPECT_FALSE(schedule.TakeRuntimePass(false, now + 5s));
  EXPECT_EQ(schedule.WaitMs(now + 5s, std::nullopt), -1);
}

TEST(CommandLaneSchedule, ARuntimeRetryNeverHoldsBackSceneWork) {
  CommandLaneSchedule schedule(500ms);
  const auto now = Clock::now();
  ASSERT_TRUE(schedule.TakeRuntimePass(true, now));
  schedule.RuntimePassEnded(false, now);
  // A carried-object loss asks for a publication: it runs at once.
  EXPECT_TRUE(schedule.TakeScenePublication(true, false, now + 1ms));
  schedule.ScenePublicationEnded(true, now + 1ms);
  // A pose expiry passes during the retry wait: it runs at once.
  EXPECT_TRUE(schedule.TakeScenePublication(false, true, now + 2ms));
  schedule.ScenePublicationEnded(true, now + 2ms);
  // The poll wakes for the expiry before the runtime retry.
  EXPECT_EQ(schedule.WaitMs(now, 120 * kMs), 120);
  EXPECT_EQ(schedule.WaitMs(now, 900 * kMs), 500);
}

TEST(CommandLaneSchedule, AFailedSceneReadBacksOffOnItsOwn) {
  CommandLaneSchedule schedule(500ms);
  const auto now = Clock::now();
  ASSERT_TRUE(schedule.TakeScenePublication(true, false, now));
  schedule.ScenePublicationEnded(false, now);
  EXPECT_TRUE(schedule.SceneRetryPending());
  // Requests and expiries wait for the retry; the runtime pass does not.
  EXPECT_FALSE(schedule.TakeScenePublication(true, true, now + 100ms));
  EXPECT_TRUE(schedule.TakeRuntimePass(true, now + 100ms));
  schedule.RuntimePassEnded(true, now + 100ms);
  // The scene retry, not the (earlier) expiry, bounds the wait.
  EXPECT_EQ(schedule.WaitMs(now + 100ms, 10 * kMs), 400);
  EXPECT_TRUE(schedule.TakeScenePublication(false, false, now + 500ms));
  EXPECT_FALSE(schedule.SceneRetryPending());
  schedule.ScenePublicationEnded(true, now + 500ms);
  EXPECT_FALSE(schedule.TakeScenePublication(false, false, now + 1s));
}

TEST(CommandLaneSchedule, WaitsRoundUpAndStayBounded) {
  CommandLaneSchedule schedule(500ms);
  const auto now = Clock::now();
  EXPECT_EQ(schedule.WaitMs(now, 1), 1);
  EXPECT_EQ(schedule.WaitMs(now, -5 * kMs), 1);
  EXPECT_EQ(schedule.WaitMs(now, kMs + 1), 2);
  EXPECT_EQ(schedule.WaitMs(now, 3'600'000 * kMs), 60'000);
}

/// The daemon's due work in memory (RunDueWork's lane): a fake clock the
/// work itself may advance, and the calls counted.
struct FakeLane final {
  Clock::time_point now{Clock::now()};
  bool reconcile_requested = false;
  bool scene_requested = false;
  bool expiry_passed = false;
  bool reconcile_complete = true;
  bool reconcile_asks_scene = true;  // As the pass does (PublishActiveRuntime).
  bool scene_published = true;
  Clock::duration reconcile_takes{};
  int reconciles = 0;
  int publications = 0;

  bool TakeReconcileRequest() { return std::exchange(reconcile_requested, false); }
  bool Reconcile() {
    ++reconciles;
    now += reconcile_takes;
    if (reconcile_asks_scene) scene_requested = true;
    return reconcile_complete;
  }
  void ReconcileEnded() {}
  bool TakeSceneRequest() { return std::exchange(scene_requested, false); }
  void ClearSceneRequest() { scene_requested = false; }
  bool SceneExpiryPassed() const { return expiry_passed; }
  bool PublishScene() {
    ++publications;
    return scene_published;
  }
  Clock::time_point Now() const { return now; }
};

// Review finding 3 (fix4): a failed runtime pass during the scene's
// back-off publishes no scene runtime; its scene request waits for the
// scene retry, and the runtime retry keeps its own deadline.
TEST(CommandLaneDueWork, AFailedRuntimePassDuringSceneBackOffPublishesNothing) {
  CommandLaneSchedule schedule(500ms);
  FakeLane lane;
  lane.scene_requested = true;
  lane.scene_published = false;
  RunDueWork(schedule, lane);  // The scene read fails: back-off.
  ASSERT_EQ(lane.publications, 1);
  ASSERT_TRUE(schedule.SceneRetryPending());
  lane.scene_published = true;
  lane.reconcile_complete = false;
  lane.now += 100ms;
  lane.reconcile_requested = true;
  RunDueWork(schedule, lane);
  EXPECT_EQ(lane.reconciles, 1);
  EXPECT_EQ(lane.publications, 1);
  EXPECT_TRUE(lane.scene_requested);  // Kept for the retry.
  lane.now += 399ms;
  RunDueWork(schedule, lane);
  EXPECT_EQ(lane.publications, 1);
  lane.now += 1ms;  // The scene retry is due (500 ms after its failure).
  RunDueWork(schedule, lane);
  EXPECT_EQ(lane.publications, 2);
  EXPECT_FALSE(lane.scene_requested);
  EXPECT_EQ(lane.reconciles, 1);  // Its retry is 500 ms after the pass.
  lane.now += 100ms;
  RunDueWork(schedule, lane);
  EXPECT_EQ(lane.reconciles, 2);
}

// Review finding 3 (fix4): a failed scene read never fails or repeats the
// runtime pass.
TEST(CommandLaneDueWork, AFailedSceneReadLeavesTheRuntimePassComplete) {
  CommandLaneSchedule schedule(500ms);
  FakeLane lane;
  lane.reconcile_requested = true;
  lane.scene_published = false;
  RunDueWork(schedule, lane);
  EXPECT_EQ(lane.reconciles, 1);
  EXPECT_EQ(lane.publications, 1);
  lane.now += 2s;
  RunDueWork(schedule, lane);
  EXPECT_EQ(lane.reconciles, 1);
  EXPECT_EQ(lane.publications, 2);
}

// Review finding 2 (fix4): the retry waits its full period after a slow
// failed attempt (the clock is read after the outcome).
TEST(CommandLaneDueWork, RetriesCountFromTheEndOfASlowAttempt) {
  CommandLaneSchedule schedule(500ms);
  FakeLane lane;
  lane.reconcile_asks_scene = false;
  lane.reconcile_complete = false;
  lane.reconcile_takes = 2s;
  lane.reconcile_requested = true;
  RunDueWork(schedule, lane);
  ASSERT_EQ(lane.reconciles, 1);
  lane.reconcile_takes = {};
  lane.now += 499ms;
  RunDueWork(schedule, lane);
  EXPECT_EQ(lane.reconciles, 1);
  lane.now += 1ms;
  RunDueWork(schedule, lane);
  EXPECT_EQ(lane.reconciles, 2);
}

}  // namespace
}  // namespace manyforge::headless::detail
