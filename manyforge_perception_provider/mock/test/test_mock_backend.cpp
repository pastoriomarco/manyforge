// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "manyforge_perception_provider/mock_backend.hpp"

namespace manyforge::perception::mock {
namespace {

using content_identity::CanonicalValue;
using Object = CanonicalValue::Object;
using Array = CanonicalValue::Array;

// The closed schema's row form (spec 430 §3.2).
CanonicalValue Row(const std::string &class_name, const double x,
                   const std::optional<double> pose_time_s = {},
                   const std::optional<double> score = {}) {
  Object row{
      {"class_name", CanonicalValue(class_name)},
      {"pose_in_cell",
       CanonicalValue(Object{
           {"position_m", CanonicalValue(Array{CanonicalValue(x), CanonicalValue(0.5),
                                               CanonicalValue(0.25)})},
           {"orientation_xyzw",
            CanonicalValue(Array{CanonicalValue(0.0), CanonicalValue(0.0),
                                 CanonicalValue(0.0), CanonicalValue(1.0)})}})}};
  if (pose_time_s) row.emplace_back("pose_time_s", CanonicalValue(*pose_time_s));
  if (score) row.emplace_back("score", CanonicalValue(*score));
  return CanonicalValue(std::move(row));
}

CanonicalValue RuntimeConfiguration(Array rows, std::optional<CanonicalValue> noise = {}) {
  Object mock{{"bin_contents", CanonicalValue(std::move(rows))}};
  if (noise) mock.emplace_back("noise", std::move(*noise));
  // The compiled form: the camera binding (OD-471 F5) and one mesh per
  // FoundationPose node (OD-469 P2-5), each class in exactly one mesh.
  const auto mesh = [](const char *id, const char *class_name) {
    return CanonicalValue(Object{
        {"class_names", CanonicalValue(Array{CanonicalValue(class_name)})},
        {"mesh_id", CanonicalValue(id)},
        {"mesh_resource_uri", CanonicalValue(std::string("meshes/") + id + ".obj")},
        {"symmetry",
         CanonicalValue(Object{{"continuous_axes", CanonicalValue(Array{})},
                               {"discrete_rotations_xyzw",
                                CanonicalValue(Array{CanonicalValue(Array{
                                    CanonicalValue(0.0), CanonicalValue(0.0),
                                    CanonicalValue(0.0), CanonicalValue(1.0)})})}})}});
  };
  return CanonicalValue(Object{
      {"camera", CanonicalValue(Object{{"component_id", CanonicalValue("bin_camera")},
                                       {"optical_frame",
                                        CanonicalValue("camera_color_optical_frame")}})},
      {"workpiece_model",
       CanonicalValue(Object{
           {"model_id", CanonicalValue("trocar")},
           {"model_revision", CanonicalValue("r1")},
           {"meshes", CanonicalValue(Array{mesh("trocar_short", "short"),
                                           mesh("trocar_long", "long")})},
           {"class_names", CanonicalValue(Array{CanonicalValue("short"),
                                                CanonicalValue("long")})}})},
      {"order_policy", CanonicalValue("highest_first")},
      {"max_instances", CanonicalValue(8.0)},
      {"failed_mark_match_tolerance_m", CanonicalValue(0.01)},
      {"mock", CanonicalValue(std::move(mock))}});
}

CanonicalValue NoiseValue(const double seed, const double stddev, const double miss) {
  return CanonicalValue(Object{{"seed", CanonicalValue(seed)},
                               {"position_stddev_m", CanonicalValue(stddev)},
                               {"miss_probability", CanonicalValue(miss)}});
}

Backend MakeBackend(const int parts, std::optional<CanonicalValue> noise = {}) {
  Array rows;
  for (int i = 0; i < parts; ++i) rows.push_back(Row(i % 2 == 0 ? "short" : "long", 0.1 * i));
  return Backend(DecodeConfiguration(RuntimeConfiguration(std::move(rows), std::move(noise))));
}

class StepClock final : public Clock {
 public:
  explicit StepClock(const std::int64_t step) : step_(step) {}
  std::int64_t now_ns() override { return now_ += step_; }
  bool WaitUntil(const std::int64_t deadline_ns) override {
    waits.push_back(deadline_ns - now_);
    now_ = std::max(now_, deadline_ns);
    return !interrupt;
  }
  std::vector<std::int64_t> waits;
  bool interrupt{false};

 private:
  std::int64_t step_;
  std::int64_t now_{0};
};

Goal MakeGoal(const std::uint64_t observation) {
  Goal goal;
  goal.model_id = "trocar";
  goal.model_revision = "r1";
  goal.observation = observation;
  goal.max_instances = 0U;
  return goal;
}

std::vector<std::uint32_t> PosedEntries(const Answer &answer) {
  std::vector<std::uint32_t> result;
  for (const auto &detection : answer.detections)
    if (detection.unposed == Unposed::kPosed) result.push_back(detection.entry);
  return result;
}

TEST(PerceptionMockConfiguration, DecodesTheMockMembers) {
  const auto configuration = DecodeConfiguration(
      RuntimeConfiguration(Array{Row("long", 0.3)}, NoiseValue(7.0, 0.002, 0.1)));
  EXPECT_EQ(configuration.model_id, "trocar");
  EXPECT_EQ(configuration.model_revision, "r1");
  ASSERT_EQ(configuration.class_names.size(), 2U);
  ASSERT_EQ(configuration.bin_contents.size(), 1U);
  EXPECT_EQ(configuration.bin_contents[0].class_id, 1U);
  EXPECT_DOUBLE_EQ(configuration.bin_contents[0].pose_in_cell.position_m[0], 0.3);
  EXPECT_DOUBLE_EQ(configuration.bin_contents[0].pose_in_cell.position_m[1], 0.5);
  EXPECT_DOUBLE_EQ(configuration.bin_contents[0].pose_in_cell.position_m[2], 0.25);
  EXPECT_FLOAT_EQ(configuration.bin_contents[0].score, 1.0F);  // default (OD-468 (10))
  EXPECT_EQ(configuration.bin_contents[0].pose_time_ns, 0);    // default (OD-468 (8))
  EXPECT_DOUBLE_EQ(configuration.bin_contents[0].pose_in_cell.orientation_xyzw[3], 1.0);
  ASSERT_TRUE(configuration.noise.has_value());
  EXPECT_EQ(configuration.noise->seed, 7U);
  EXPECT_DOUBLE_EQ(configuration.noise->position_stddev_m, 0.002);
  EXPECT_DOUBLE_EQ(configuration.noise->miss_probability, 0.1);
}

TEST(PerceptionMockConfiguration, RefusesAnUnlistedClassAndAMissingMockMember) {
  EXPECT_THROW(static_cast<void>(DecodeConfiguration(RuntimeConfiguration(Array{Row("other", 0.0)}))),
               std::invalid_argument);
  EXPECT_THROW(static_cast<void>(DecodeConfiguration(CanonicalValue(Object{
                   {"workpiece_model", CanonicalValue(Object{})}}))),
               std::invalid_argument);
}

// OD-471 M: the answer's frame is the bound camera's optical frame; without
// a camera the Mock has no frame to answer in and refuses its configuration.
TEST(PerceptionMockConfiguration, ReadsTheCamerasOpticalFrameAndNeedsIt) {
  EXPECT_EQ(DecodeConfiguration(RuntimeConfiguration(Array{Row("long", 0.3)})).optical_frame,
            "camera_color_optical_frame");
  auto without = RuntimeConfiguration(Array{Row("long", 0.3)}).as_object();
  std::erase_if(without, [](const auto &field) { return field.first == "camera"; });
  EXPECT_THROW(static_cast<void>(DecodeConfiguration(CanonicalValue(std::move(without)))),
               std::invalid_argument);
}

// `optical ← cell` applied to a cell pose: a camera 1 m above the origin
// looking down (its pose in the cell a half turn about x) sees the cell
// point (x, y, z) at (x, -y, 1 - z), and a part turned a quarter about z
// turned a quarter about -z after the half turn.
TEST(PerceptionMockFrame, ComposeTakesACellPoseIntoTheCameraFrame) {
  // optical ← cell: the inverse of the camera's pose {(0, 0, 1), (1, 0, 0, 0)}.
  const Pose optical_from_cell{{0.0, 0.0, 1.0}, {-1.0, 0.0, 0.0, 0.0}};
  const double s = std::sqrt(0.5);
  const Pose part{{0.25, 0.5, 0.125}, {0.0, 0.0, s, s}};
  const auto seen = Compose(optical_from_cell, part);
  EXPECT_NEAR(seen.position_m[0], 0.25, 1e-12);
  EXPECT_NEAR(seen.position_m[1], -0.5, 1e-12);
  EXPECT_NEAR(seen.position_m[2], 0.875, 1e-12);
  // (-1, 0, 0, 0) * (0, 0, s, s) = (-s, s, 0, 0).
  EXPECT_NEAR(seen.orientation_xyzw[0], -s, 1e-12);
  EXPECT_NEAR(seen.orientation_xyzw[1], s, 1e-12);
  EXPECT_NEAR(seen.orientation_xyzw[2], 0.0, 1e-12);
  EXPECT_NEAR(seen.orientation_xyzw[3], 0.0, 1e-12);
  // The identity transform changes nothing.
  const auto same = Compose(Pose{}, part);
  EXPECT_EQ(same.position_m, part.position_m);
  EXPECT_EQ(same.orientation_xyzw, part.orientation_xyzw);
}

TEST(PerceptionMockBackend, AnotherModelIsAFailedJob) {
  auto backend = MakeBackend(2);
  StepClock clock(1);
  auto goal = MakeGoal(1U);
  goal.model_revision = "r2";
  const auto answer = backend.Estimate(goal, clock);
  EXPECT_EQ(answer.outcome, Outcome::kFailed);
  EXPECT_EQ(answer.reason, "model_mismatch");
  EXPECT_TRUE(answer.detections.empty());
  EXPECT_TRUE(backend.RowsToCheck(2U).empty());
}

TEST(PerceptionMockBackend, PosesTheWholeBinWithItsClassesAndTruePoses) {
  auto backend = MakeBackend(3);
  StepClock clock(1'000'000'000);  // no budget: time never matters (E1)
  const auto answer = backend.Estimate(MakeGoal(1U), clock);
  EXPECT_EQ(answer.outcome, Outcome::kComplete);
  EXPECT_EQ(answer.detections_total, 3U);
  EXPECT_EQ(answer.posed, 3U);
  ASSERT_EQ(answer.detections.size(), 3U);
  for (std::uint32_t row = 0; row < 3U; ++row) {
    EXPECT_EQ(answer.detections[row].entry, row);
    EXPECT_EQ(answer.detections[row].class_id, row % 2U);
    EXPECT_DOUBLE_EQ(answer.detections[row].pose_in_cell.position_m[0], 0.1 * row);
    EXPECT_FLOAT_EQ(answer.detections[row].score, 1.0F);
  }
}

TEST(PerceptionMockBackend, AnEmptyBinIsValidEmpty) {
  auto backend = MakeBackend(0);
  StepClock clock(1);
  const auto answer = backend.Estimate(MakeGoal(1U), clock);
  EXPECT_EQ(answer.outcome, Outcome::kValidEmpty);
  EXPECT_EQ(answer.detections_total, 0U);
}

TEST(PerceptionMockBackend, MaxInstancesBoundsTheDetectionsReturned) {
  auto backend = MakeBackend(5);
  StepClock clock(1);
  auto goal = MakeGoal(1U);
  goal.max_instances = 2U;
  const auto answer = backend.Estimate(goal, clock);
  EXPECT_EQ(answer.outcome, Outcome::kComplete);
  EXPECT_EQ(answer.detections_total, 5U);
  EXPECT_EQ(answer.detections.size(), 2U);
  EXPECT_EQ(answer.posed, 2U);
}

TEST(PerceptionMockBackend, MaxPosedPosesTheBestAndAnswersComplete) {
  auto backend = MakeBackend(5);
  StepClock clock(1);
  auto goal = MakeGoal(1U);
  goal.max_instances = 4U;
  goal.max_posed = 2U;
  const auto answer = backend.Estimate(goal, clock);
  EXPECT_EQ(answer.outcome, Outcome::kComplete);  // not PARTIAL (OD-466 amended)
  ASSERT_EQ(answer.detections.size(), 4U);
  EXPECT_EQ(answer.posed, 2U);
  EXPECT_EQ(PosedEntries(answer), (std::vector<std::uint32_t>{0U, 1U}));
  EXPECT_EQ(answer.detections[2].unposed, Unposed::kMaxPosed);
  EXPECT_EQ(answer.detections[3].unposed, Unposed::kMaxPosed);
  EXPECT_EQ(backend.RowsToCheck(2U).size(), 2U);  // only posed rows become objects
}

TEST(PerceptionMockBackend, AWorkBudgetReturnsThePartsPosedWithinIt) {
  auto backend = MakeBackend(5);
  StepClock clock(1'000'000);  // 1 ms per reading
  auto goal = MakeGoal(1U);
  goal.work_budget_ns = 3'000'000;
  const auto answer = backend.Estimate(goal, clock);
  EXPECT_EQ(answer.outcome, Outcome::kPartial);
  EXPECT_EQ(answer.posed, 2U);
  EXPECT_EQ(PosedEntries(answer), (std::vector<std::uint32_t>{0U, 1U}));
  for (std::size_t row = 2; row < answer.detections.size(); ++row) {
    EXPECT_EQ(answer.detections[row].unposed, Unposed::kWorkBudget);
  }
}

TEST(PerceptionMockBackend, AnAmpleWorkBudgetAnswersComplete) {
  auto backend = MakeBackend(3);
  StepClock clock(1);
  auto goal = MakeGoal(1U);
  goal.work_budget_ns = 1'000'000'000;
  EXPECT_EQ(backend.Estimate(goal, clock).outcome, Outcome::kComplete);
}

constexpr auto kInSet = ObjectState::kInSet;
constexpr auto kTaken = ObjectState::kTaken;

TEST(PerceptionMockBackend, PartsAttachedOrPlacedAreTaken) {
  auto backend = MakeBackend(3);
  StepClock clock(1);
  static_cast<void>(backend.Estimate(MakeGoal(1U), clock));
  ASSERT_EQ(backend.RowsToCheck(2U).size(), 3U);
  const ObjectState attached[] = {kInSet, kTaken, kInSet};  // row 1 picked
  backend.ApplyScene(2U, attached);
  const auto answer = backend.Estimate(MakeGoal(2U), clock);
  EXPECT_EQ(PosedEntries(answer), (std::vector<std::uint32_t>{0U, 2U}));
  // Rows of observation 2: entry 0, entry 2; both placed (detached, out of set).
  const ObjectState placed[] = {kTaken, kTaken};
  backend.ApplyScene(3U, placed);
  EXPECT_EQ(backend.Estimate(MakeGoal(3U), clock).outcome, Outcome::kValidEmpty);
}

TEST(PerceptionMockBackend, ARemovedObjectIsTaken) {
  // OD-468 (3): a placed part removed at the next run start, or the set
  // removed by a Program Reset, counts as taken; no refill (OD-468 (7)).
  auto backend = MakeBackend(3);
  StepClock clock(1);
  static_cast<void>(backend.Estimate(MakeGoal(1U), clock));
  const ObjectState picked[] = {kInSet, kTaken, kInSet};
  backend.ApplyScene(2U, picked);
  EXPECT_EQ(PosedEntries(backend.Estimate(MakeGoal(2U), clock)),
            (std::vector<std::uint32_t>{0U, 2U}));
  const ObjectState reset[] = {kTaken, kTaken};
  backend.ApplyScene(3U, reset);
  EXPECT_EQ(backend.Estimate(MakeGoal(3U), clock).outcome, Outcome::kValidEmpty);
}

TEST(PerceptionMockBackend, AFreshBackendIsAFullBinWhateverTheNumber) {
  // A provider start (Prepare, Recover) refills the bin: nothing it did not
  // produce is checked, so the scene's older objects never count as taken.
  auto backend = MakeBackend(3);
  StepClock clock(1);
  EXPECT_TRUE(backend.RowsToCheck(12U).empty());
  EXPECT_EQ(backend.Estimate(MakeGoal(12U), clock).posed, 3U);
}

TEST(PerceptionMockBackend, ARetriedObservationResolvesAgainstThePreviousOne) {
  auto backend = MakeBackend(3);
  StepClock clock(1);
  static_cast<void>(backend.Estimate(MakeGoal(1U), clock));
  const ObjectState first[] = {kInSet, kInSet, kInSet};
  backend.ApplyScene(2U, first);
  static_cast<void>(backend.Estimate(MakeGoal(2U), clock));  // not accepted by the host
  // The host asks for 2 again; meanwhile entry 0 of observation 1 was picked.
  ASSERT_EQ(backend.RowsToCheck(2U).size(), 3U);
  const ObjectState second[] = {kTaken, kInSet, kInSet};
  backend.ApplyScene(2U, second);
  EXPECT_EQ(PosedEntries(backend.Estimate(MakeGoal(2U), clock)),
            (std::vector<std::uint32_t>{1U, 2U}));
}

TEST(PerceptionMockBackend, NothingIsCheckedForAnUnansweredPreviousNumber) {
  auto backend = MakeBackend(2);
  StepClock clock(1);
  static_cast<void>(backend.Estimate(MakeGoal(1U), clock));
  EXPECT_TRUE(backend.RowsToCheck(1U).empty());
  EXPECT_TRUE(backend.RowsToCheck(5U).empty());
  EXPECT_TRUE(backend.RowsToCheck(0U).empty());
}

TEST(PerceptionMockBackend, MinimumScoreFiltersDetections) {
  auto backend = MakeBackend(2);
  StepClock clock(1);
  auto goal = MakeGoal(1U);
  goal.min_detection_score = 1.5F;
  const auto answer = backend.Estimate(goal, clock);
  EXPECT_EQ(answer.outcome, Outcome::kValidEmpty);
  EXPECT_EQ(answer.detections_total, 0U);
}

TEST(PerceptionMockBackend, NoiseIsSeededAndOffUnlessSet) {
  auto first = MakeBackend(4, NoiseValue(42.0, 0.01, 0.0));
  auto second = MakeBackend(4, NoiseValue(42.0, 0.01, 0.0));
  auto other_seed = MakeBackend(4, NoiseValue(43.0, 0.01, 0.0));
  StepClock clock(1);
  const auto a = first.Estimate(MakeGoal(1U), clock);
  const std::vector<Detection> kept(a.detections.begin(), a.detections.end());
  const auto b = second.Estimate(MakeGoal(1U), clock);
  const auto c = other_seed.Estimate(MakeGoal(1U), clock);
  ASSERT_EQ(kept.size(), 4U);
  bool moved = false;
  bool differs = false;
  for (std::size_t row = 0; row < 4U; ++row) {
    EXPECT_EQ(kept[row].pose_in_cell.position_m, b.detections[row].pose_in_cell.position_m);
    moved = moved || kept[row].pose_in_cell.position_m[0] != 0.1 * row;
    differs = differs ||
              kept[row].pose_in_cell.position_m != c.detections[row].pose_in_cell.position_m;
  }
  EXPECT_TRUE(moved);
  EXPECT_TRUE(differs);

  auto quiet = MakeBackend(4, NoiseValue(42.0, 0.0, 0.0));
  const auto d = quiet.Estimate(MakeGoal(1U), clock);
  ASSERT_EQ(d.detections.size(), 4U);
  for (std::size_t row = 0; row < 4U; ++row) {
    EXPECT_DOUBLE_EQ(d.detections[row].pose_in_cell.position_m[0], 0.1 * row);
  }
}

TEST(PerceptionMockBackend, MissProbabilityOneMissesEverything) {
  auto backend = MakeBackend(3, NoiseValue(1.0, 0.0, 1.0));
  StepClock clock(1);
  EXPECT_EQ(backend.Estimate(MakeGoal(1U), clock).outcome, Outcome::kValidEmpty);
}

// OD-468 (10): an entry's score orders the detections (best first) and meets
// the goal's minimum score.
TEST(PerceptionMockBackend, EntryScoresOrderAndFilterTheDetections) {
  Backend backend(DecodeConfiguration(RuntimeConfiguration(
      Array{Row("short", 0.0, {}, 0.3), Row("long", 0.1, {}, 0.9), Row("short", 0.2)})));
  StepClock clock(1);
  auto goal = MakeGoal(1U);
  goal.max_posed = 2U;
  const auto answer = backend.Estimate(goal, clock);
  ASSERT_EQ(answer.detections.size(), 3U);
  EXPECT_EQ(answer.detections[0].entry, 2U);  // score 1 (default)
  EXPECT_EQ(answer.detections[1].entry, 1U);
  EXPECT_FLOAT_EQ(answer.detections[1].score, 0.9F);
  EXPECT_EQ(answer.detections[2].unposed, Unposed::kMaxPosed);
  goal.observation = 2U;
  goal.min_detection_score = 0.5F;
  EXPECT_EQ(backend.Estimate(goal, clock).detections_total, 2U);
}

// OD-468 (8): each entry waits its pose time; without a budget the answer
// is complete after all of them.
TEST(PerceptionMockBackend, PoseTimesAreWaitedAndAnswerComplete) {
  Backend backend(DecodeConfiguration(
      RuntimeConfiguration(Array{Row("short", 0.0, 0.5), Row("long", 0.1), Row("short", 0.2, 2.0)})));
  StepClock clock(1);
  const auto answer = backend.Estimate(MakeGoal(1U), clock);
  EXPECT_EQ(answer.outcome, Outcome::kComplete);
  EXPECT_EQ(answer.posed, 3U);
  ASSERT_EQ(clock.waits.size(), 2U);
  EXPECT_EQ(clock.waits[0], 500'000'000 - 0);
  EXPECT_EQ(clock.waits[1], 2'000'000'000 - 0);
}

// OD-468 (8): with best effort the budget ends the job: the entry whose pose
// would end after it and every later one are unposed, the answer partial and
// given at the budget's end.
TEST(PerceptionMockBackend, ABudgetEndsAPoseTimePartial) {
  Backend backend(DecodeConfiguration(RuntimeConfiguration(
      Array{Row("short", 0.0, 1.0), Row("long", 0.1, 1.0), Row("short", 0.2, 1.0)})));
  StepClock clock(0);
  auto goal = MakeGoal(1U);
  goal.work_budget_ns = 1'500'000'000;
  const auto answer = backend.Estimate(goal, clock);
  EXPECT_EQ(answer.outcome, Outcome::kPartial);
  EXPECT_EQ(PosedEntries(answer), (std::vector<std::uint32_t>{0U}));
  EXPECT_EQ(answer.detections[1].unposed, Unposed::kWorkBudget);
  EXPECT_EQ(answer.detections[2].unposed, Unposed::kWorkBudget);
  ASSERT_EQ(clock.waits.size(), 2U);
  EXPECT_EQ(clock.waits[1], 500'000'000);  // up to the budget's end only
  EXPECT_EQ(backend.RowsToCheck(2U).size(), 1U);
}

TEST(PerceptionMockBackend, AnInterruptedPoseTimeGivesNoAnswer) {
  Backend backend(DecodeConfiguration(RuntimeConfiguration(Array{Row("short", 0.0, 1.0)})));
  StepClock clock(1);
  clock.interrupt = true;
  EXPECT_EQ(backend.Estimate(MakeGoal(1U), clock).outcome, Outcome::kInterrupted);
  EXPECT_TRUE(backend.RowsToCheck(2U).empty());  // nothing of it is checked later
}

TEST(PerceptionMockConfiguration, RefusesAnObjectPosition) {
  Object row{{"class_name", CanonicalValue("short")},
             {"pose_in_cell",
              CanonicalValue(Object{
                  {"position_m", CanonicalValue(Object{{"x", CanonicalValue(0.0)}})},
                  {"orientation_xyzw",
                   CanonicalValue(Array{CanonicalValue(0.0), CanonicalValue(0.0),
                                        CanonicalValue(0.0), CanonicalValue(1.0)})}})}};
  EXPECT_THROW(static_cast<void>(DecodeConfiguration(
                   RuntimeConfiguration(Array{CanonicalValue(std::move(row))}))),
               std::invalid_argument);
}

}  // namespace
}  // namespace manyforge::perception::mock
