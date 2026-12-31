#include <gtest/gtest.h>
#include <cmath>
#include <limits>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_ros2_control_execution/signal_recorder.hpp>
#include <cstdlib>
#include <new>
#include <atomic>
#include <bit>
#include <thread>

// Counts this thread's allocations and frees while enabled: the sample
// capture path may do neither.
namespace {
thread_local bool count_heap = false;
thread_local std::size_t heap_calls = 0U;
void *CountedAllocate(std::size_t size) {
  if (count_heap) ++heap_calls;
  if (void *memory = std::malloc(size == 0U ? 1U : size)) return memory;
  throw std::bad_alloc();
}
[[gnu::noinline]] void CountedFree(void *memory) noexcept {
  if (count_heap && memory) ++heap_calls;
  std::free(memory);
}
template <typename Call> std::size_t HeapCallsDuring(Call &&call) {
  heap_calls = 0U;
  count_heap = true;
  call();
  count_heap = false;
  return heap_calls;
}
} // namespace
void *operator new(std::size_t size) { return CountedAllocate(size); }
void *operator new[](std::size_t size) { return CountedAllocate(size); }
void *operator new(std::size_t size, const std::nothrow_t &) noexcept {
  if (count_heap) ++heap_calls;
  return std::malloc(size == 0U ? 1U : size);
}
void *operator new[](std::size_t size, const std::nothrow_t &) noexcept {
  if (count_heap) ++heap_calls;
  return std::malloc(size == 0U ? 1U : size);
}
void operator delete(void *memory) noexcept { CountedFree(memory); }
void operator delete[](void *memory) noexcept { CountedFree(memory); }
void operator delete(void *memory, std::size_t) noexcept { CountedFree(memory); }
void operator delete[](void *memory, std::size_t) noexcept { CountedFree(memory); }
void operator delete(void *memory, const std::nothrow_t &) noexcept { CountedFree(memory); }
void operator delete[](void *memory, const std::nothrow_t &) noexcept { CountedFree(memory); }

namespace manyforge::ros2_control_execution {
namespace {
using namespace core;
using V = content_identity::CanonicalValue;
// One goal of participant `ordinal` of operation 1.
ControllerGoalId Key(std::uint32_t ordinal, std::uint32_t generation = 1U) {
  return {OperationNumber(1U), ordinal, generation};
}
SignalRecorder::Goal Goal(double position = 1.0) {
  SignalRecorder::Goal goal;
  goal.trajectory.joint_names = {"j1"};
  trajectory_msgs::msg::JointTrajectoryPoint point;
  point.time_from_start.sec = -1;
  point.time_from_start.nanosec = 500000000U;
  point.positions = {position};
  point.velocities = {0.25};
  point.accelerations = {-0.5};
  goal.trajectory.points.push_back(std::move(point));
  return goal;
}
// 100 Hz state rate: ceil((10 s + 2 s) x 100 Hz x 1.25) rows per arm.
constexpr std::size_t kArmRows = 1500U;
SignalRecorder::SectionPtr Arm(SignalRecorder &trace, const char *name, std::size_t joints,
                    double rate_hz = 100.0) {
  std::vector<std::string> names;
  for (std::size_t i = 0; i < joints; ++i)
    names.push_back("j" + std::to_string(i + 1U));
  return trace.ConfigureArm(name, names, rate_hz);
}
const V &Member(const V &value, const char *name) {
  const auto *member = value.find_object_member(name);
  if (!member)
    throw std::logic_error(name);
  return *member;
}
std::vector<std::string> Names(std::size_t count) {
  std::vector<std::string> names;
  for (std::size_t i = 0; i < count; ++i)
    names.push_back("s" + std::to_string(i));
  return names;
}
double Ordinal(const V &row) {
  return Member(Member(row, "controller_goal_id"), "ordinal").as_number();
}
TEST(SignalRecorderTest, NegativeZeroGoalExportsWithoutChangingRetainedData) {
  SignalRecorder trace;
  SignalRecorder::Garbage garbage;
  const auto token = trace.Begin("/arm/fjt", ExecutionBindingEpoch(1U),
                                 Key(1U), {}, 1, garbage);
  auto goal = Goal(-0.0);
  auto &point = goal.trajectory.points.front();
  point.velocities = {-0.0, -0.25};
  point.accelerations = {-0.0, 0.5};
  point.effort = {-0.0, 2.5};
  trace.Attach(token, std::move(goal), 2, ExecutionPortDispatch::kDispatched,
               garbage);
  const auto result = trace.Snapshot(ApplicationStartId{1U}, 4000U);
  ASSERT_TRUE(result.ok()) << result.error().code << ": " << core::ErrorJson(result.error());
  const auto &exported = Member(Member(Member(result.value(), "goals").as_array().front(),
                                       "trajectory"), "points").as_array().front();
  for (const auto *field : {"p", "v", "a", "effort"}) {
    const auto value = Member(exported, field).as_array().front().as_number();
    EXPECT_EQ(value, 0.0);
    EXPECT_FALSE(std::signbit(value));
  }
  EXPECT_EQ(Member(exported, "v").as_array()[1].as_number(), -0.25);
  EXPECT_EQ(Member(exported, "a").as_array()[1].as_number(), 0.5);
  EXPECT_EQ(Member(exported, "effort").as_array()[1].as_number(), 2.5);
  EXPECT_EQ(Member(exported, "time_sec").as_number(), -1.0);
  EXPECT_LE(content_identity::canonical_json(result.value()).size(), 4000U);
  EXPECT_FALSE(trace.Snapshot(ApplicationStartId{1U}, 1U).ok());

  // Eviction exposes the retained payload: encoding must not rewrite it.
  for (std::size_t i = 0; i < SignalRecorder::kGoalLimit; ++i)
    trace.Begin("/arm/fjt", ExecutionBindingEpoch(1U),
                Key(static_cast<std::uint32_t>(i) + 2U), {}, 3, garbage);
  ASSERT_EQ(garbage.size(), 1U);
  const auto &retained = garbage.front()->trajectory.points.front();
  for (const auto *values : {&retained.positions, &retained.velocities,
                             &retained.accelerations, &retained.effort})
    EXPECT_TRUE(std::signbit(values->front()));
  EXPECT_THROW(V(-0.0), content_identity::CanonicalValueError);
}
TEST(SignalRecorderTest, NegativeZeroSamplesExportAtTheDiagnosticBoundary) {
  for (const auto kind : {0, 1, 2}) {
    SCOPED_TRACE(kind);
    SignalRecorder trace;
    ExecutionControllerSampleDTO sample;
    sample.binding_epoch = ExecutionBindingEpoch(1U);
    sample.cursor_s = kind == 1 ? -0.0 : 1.25;
    sample.applied_factor = kind == 2 ? -0.0 : 0.5;
    sample.reference_positions_rad = {kind == 0 ? -0.0 : 0.0, 1.25};
    sample.reference_velocities_rad_s = sample.reference_positions_rad;
    sample.reference_accelerations_rad_s2 = sample.reference_positions_rad;
    sample.command_positions_rad = sample.reference_positions_rad;
    sample.command_velocities_rad_s = sample.reference_positions_rad;
    sample.measured_positions_rad = sample.reference_positions_rad;
    sample.measured_velocities_rad_s = sample.reference_positions_rad;
    const auto arm = Arm(trace, "/arm/fjt", 2U);
    trace.Sample(*arm, sample);
    const auto result = trace.Snapshot(ApplicationStartId{1U}, 4000U);
    ASSERT_TRUE(result.ok()) << result.error().code << ": " << core::ErrorJson(result.error());
    const auto &row = Member(result.value(), "controller_samples").as_array().front();
    for (const auto *field : {"reference_p", "reference_v", "reference_a",
                              "commanded_p", "commanded_v", "measured_p", "measured_v"}) {
      const auto &values = Member(row, field).as_array();
      EXPECT_FALSE(std::signbit(values.front().as_number()));
      EXPECT_EQ(values[1].as_number(), 1.25);
    }
    EXPECT_EQ(Member(row, "cursor_s").as_number(), kind == 1 ? 0.0 : 1.25);
    EXPECT_FALSE(std::signbit(Member(row, "cursor_s").as_number()));
    EXPECT_EQ(Member(row, "applied_factor").as_number(), kind == 2 ? 0.0 : 0.5);
    EXPECT_FALSE(std::signbit(Member(row, "applied_factor").as_number()));
    EXPECT_EQ(std::signbit(sample.reference_positions_rad.front()), kind == 0);
    EXPECT_EQ(std::signbit(sample.cursor_s), kind == 1);
    EXPECT_EQ(std::signbit(*sample.applied_factor), kind == 2);
    EXPECT_LE(content_identity::canonical_json(result.value()).size(), 4000U);
  }
}
TEST(SignalRecorderTest, NegativeZeroPublishedFactorExportsAsCanonicalZero) {
  SignalRecorder trace;
  const auto arm = Arm(trace, "/arm/fjt", 1U);
  trace.PublishedScale(*arm, ExecutionBindingEpoch(1U), 2, -0.0);
  const auto result = trace.Snapshot(ApplicationStartId{1U}, 4000U);
  ASSERT_TRUE(result.ok()) << result.error().code << ": " << core::ErrorJson(result.error());
  const auto &row = Member(result.value(), "scale_events").as_array().front();
  EXPECT_EQ(Member(row, "kind").as_string(), "published");
  EXPECT_EQ(Member(row, "factor").as_number(), 0.0);
  EXPECT_FALSE(std::signbit(Member(row, "factor").as_number()));
}
TEST(SignalRecorderTest,
     EarlyFeedbackSurvivesPayloadAttachmentAndSignedPointsRemainWhole) {
  SignalRecorder trace;
  SignalRecorder::Garbage garbage;
  const auto key = Key(1U);
  auto token =
      trace.Begin("/arm/fjt", ExecutionBindingEpoch(7U), key, {}, 10, garbage);
  ASSERT_TRUE(token);
  ExecutionGoalObservationDTO facts;
  facts.key = key;
  facts.binding_epoch = ExecutionBindingEpoch(7U);
  facts.mechanism_goal_id = MechanismGoalId{{0x01, 0x23, 0x45, 0x67, 0x89, 0xab,
                                              0xcd, 0xef, 0xfe, 0xdc, 0xba, 0x98,
                                              0x76, 0x54, 0x32, 0x10}};
  facts.accepted_stamp_ns = 11;
  facts.latest_feedback = ExecutionGoalFeedbackDTO{};
  facts.latest_feedback->local_receipt_stamp_ns = 12;
  trace.Observe(token, facts); // Callback before the SDK send returns.
  auto goal = Goal();
  trace.Attach(token, std::move(goal), 13, ExecutionPortDispatch::kDispatched,
               garbage);
  const auto result = trace.Snapshot(ApplicationStartId{1U},
                                     SignalRecorder::kMaximumTraceBytes);
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  const auto &row = Member(result.value(), "goals").as_array().front();
  // The 16 bytes are written as hex only in the export.
  EXPECT_EQ(Member(row, "mechanism_goal_id").as_string(),
            "0123456789abcdeffedcba9876543210");
  EXPECT_EQ(Member(row, "accepted_at_ns").as_number(), 11.0);
  EXPECT_EQ(Member(row, "first_own_feedback_at_ns").as_number(), 12.0);
  EXPECT_EQ(Member(row, "installation").as_string(), "unknown");
  const auto &point =
      Member(Member(row, "trajectory"), "points").as_array().front();
  EXPECT_EQ(Member(point, "time_sec").as_number(), -1.0);
  EXPECT_EQ(Member(point, "time_nanosec").as_number(), 500000000.0);
  EXPECT_EQ(Member(point, "p").as_array().front().as_number(), 1.0);
  const auto encoded = content_identity::canonical_json(result.value());
  EXPECT_EQ(
      Member(Member(result.value(), "coverage"), "exported_bytes").as_number(),
      static_cast<double>(encoded.size()));
  EXPECT_TRUE(goal.trajectory.points.empty());
}
TEST(SignalRecorderTest,
     OnlyExactStopGenerationCanInheritOperationContext) {
  SignalRecorder trace;
  SignalRecorder::Garbage garbage;
  auto parent =
      std::make_shared<SignalRecorder::Token>(SignalRecorder::Token{
          "/arm/fjt", ExecutionBindingEpoch(7U), Key(1U),
          SignalRecorder::Context{OperationNumber(1U),
                                       OperationParticipantId{OperationNumber(1U), 1U},
                                       ProgramRunNumber(1U), "binding.actual",
                                       "robot.actual", 3U}});
  auto stop = trace.Begin("/arm/fjt", ExecutionBindingEpoch(7U),
                          Key(1U, 2U), parent, 10, garbage);
  auto newcomer = trace.Begin("/arm/fjt", ExecutionBindingEpoch(7U),
                              Key(2U), parent, 11, garbage);
  auto epoch = trace.Begin("/arm/fjt", ExecutionBindingEpoch(8U),
                           Key(1U, 2U), parent, 12, garbage);
  ASSERT_TRUE(stop);
  ASSERT_TRUE(newcomer);
  ASSERT_TRUE(epoch);
  ASSERT_TRUE(stop->context);
  EXPECT_EQ(stop->context->operation_id, OperationNumber(1U));
  EXPECT_FALSE(newcomer->context);
  EXPECT_FALSE(epoch->context);
}
TEST(SignalRecorderTest,
     UnsignedIdentityBoundariesRemainExactAndDistinct) {
  constexpr std::uint64_t safe = 9007199254740991ULL;
  const auto maximum = std::numeric_limits<std::uint64_t>::max();
  constexpr auto top = std::numeric_limits<std::uint32_t>::max();
  const auto exact = [&](std::uint32_t generation) {
    return ControllerGoalId{OperationNumber(safe), 1U, generation};
  };
  SignalRecorder trace;
  SignalRecorder::Garbage garbage;
  auto parent =
      std::make_shared<SignalRecorder::Token>(SignalRecorder::Token{
          "/arm/fjt", ExecutionBindingEpoch(safe + 2U), exact(top - 2U),
          SignalRecorder::Context{OperationNumber(safe),
                                       OperationParticipantId{OperationNumber(safe), 1U},
                                       ProgramRunNumber(safe), "binding.actual",
                                       "robot.actual", maximum}});
  auto first = trace.Begin("/arm/fjt", ExecutionBindingEpoch(safe + 2U),
                           exact(top - 1U), parent, 10, garbage);
  auto second = trace.Begin("/arm/fjt", ExecutionBindingEpoch(safe + 2U),
                            exact(top), first, 11, garbage);
  ASSERT_TRUE(first);
  ASSERT_TRUE(second);
  trace.Attach(first, Goal(), 12, ExecutionPortDispatch::kDispatched, garbage);
  trace.Attach(second, Goal(), 13, ExecutionPortDispatch::kDispatched, garbage);
  const auto result = trace.Snapshot(ApplicationStartId{1U},
                                     SignalRecorder::kMaximumTraceBytes);
  ASSERT_TRUE(result.ok());
  const auto &rows = Member(result.value(), "goals").as_array();
  ASSERT_EQ(rows.size(), 2U);
  const auto generation = [](const V &row) {
    return Member(Member(row, "controller_goal_id"), "generation").as_number();
  };
  EXPECT_EQ(generation(rows[0]), static_cast<double>(top));
  EXPECT_EQ(generation(rows[1]), static_cast<double>(top - 1U));
  EXPECT_EQ(Member(Member(rows[0], "controller_goal_id"), "operation_id").as_number(),
            static_cast<double>(safe));
  EXPECT_EQ(Member(rows[0], "operation_id").as_number(), static_cast<double>(safe));
  EXPECT_EQ(Member(Member(rows[0], "participant_id"), "operation_id").as_number(),
            static_cast<double>(safe));
  EXPECT_EQ(Member(Member(rows[0], "participant_id"), "ordinal").as_number(), 1.0);
  EXPECT_EQ(Member(rows[0], "binding_epoch").as_string(), "9007199254740993");
  EXPECT_EQ(Member(rows[0], "operation_revision").as_string(),
            "18446744073709551615");
  EXPECT_EQ(generation(Member(rows[0], "predecessor")),
            static_cast<double>(top - 1U));
  EXPECT_EQ(generation(Member(rows[1], "predecessor")),
            static_cast<double>(top - 2U));
}
TEST(SignalRecorderTest,
     EvictionDetachesPayloadAndCallbackTokenDoesNotPinIt) {
  SignalRecorder trace;
  SignalRecorder::Garbage garbage;
  auto first = trace.Begin("/arm/fjt", ExecutionBindingEpoch(1U), Key(100U),
                           {}, 1, garbage);
  trace.Attach(first, Goal(), 2, ExecutionPortDispatch::kDispatched, garbage);
  for (std::size_t i = 0; i < SignalRecorder::kGoalLimit; ++i) {
    auto token = trace.Begin("/arm/fjt", ExecutionBindingEpoch(1U),
                             Key(static_cast<std::uint32_t>(i) + 1U),
                             {}, 3, garbage);
    trace.Attach(token, Goal(), 4, ExecutionPortDispatch::kDispatched, garbage);
  }
  ASSERT_EQ(garbage.size(), 1U);
  std::weak_ptr<const SignalRecorder::Goal> retired = garbage.front();
  garbage.clear();
  EXPECT_TRUE(retired.expired());
  EXPECT_TRUE(first);
  const auto result = trace.Snapshot(ApplicationStartId{1U},
                                     SignalRecorder::kMaximumTraceBytes);
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(Member(result.value(), "goals").as_array().size(), 16U);
  EXPECT_EQ(
      Member(Member(result.value(), "coverage"), "evicted_goals").as_number(),
      1.0);
}
TEST(SignalRecorderTest,
     TinyAllowanceRefusesAndLargerCutoffOmitsWholeGoal) {
  SignalRecorder trace;
  SignalRecorder::Garbage garbage;
  auto token = trace.Begin("/arm/fjt", ExecutionBindingEpoch(1U), Key(1U),
                           {}, 1, garbage);
  auto goal = Goal();
  goal.trajectory.points.resize(200U, goal.trajectory.points.front());
  trace.Attach(token, std::move(goal), 2, ExecutionPortDispatch::kDispatched,
               garbage);
  EXPECT_FALSE(trace.Snapshot(ApplicationStartId{1U}, 1U).ok());
  // A goal no page holds goes alone, without its trajectory, marked with
  // its size: never silently lost.
  const auto result = trace.Snapshot(ApplicationStartId{1U}, 4000U);
  ASSERT_TRUE(result.ok());
  const auto &rows = Member(result.value(), "goals").as_array();
  ASSERT_EQ(rows.size(), 1U);
  EXPECT_TRUE(Member(rows.front(), "trajectory").is_null());
  EXPECT_TRUE(Member(rows.front(), "trajectory_truncated").as_bool());
  EXPECT_GT(Member(rows.front(), "row_bytes").as_number(), 4000.0);
  EXPECT_TRUE(
      Member(Member(result.value(), "coverage"), "truncated").as_bool());
  const auto &omissions =
      Member(Member(result.value(), "coverage"), "omitted_goals").as_array();
  ASSERT_EQ(omissions.size(), 1U);
  EXPECT_EQ(Member(omissions.front(), "reason").as_string(), "response_allowance");
  // Nothing else is retained: the trace ends here.
  EXPECT_TRUE(Member(result.value(), "next_cursor").is_null());
  EXPECT_LE(content_identity::canonical_json(result.value()).size(), 4000U);
}
TEST(SignalRecorderTest,
     LifetimeChargeIsBoundedUntilDetachedPinsAreReleased) {
  SignalRecorder trace;
  SignalRecorder::Garbage garbage;
  std::vector<SignalRecorder::TokenPtr> pins;
  bool exhausted = false;
  for (int i = 0; i < 160; ++i) {
    auto token = trace.Begin("/arm/fjt", ExecutionBindingEpoch(1U),
                             Key(static_cast<std::uint32_t>(i) + 1U),
                             {}, 1, garbage);
    if (!token) {
      exhausted = true;
      break;
    }
    trace.Attach(token, Goal(), 2, ExecutionPortDispatch::kDispatched, garbage);
    pins.push_back(std::move(token));
  }
  ASSERT_TRUE(exhausted);
  EXPECT_FALSE(trace.Begin("/arm/fjt", ExecutionBindingEpoch(1U),
                           Key(1000U), {}, 3, garbage));
  pins.clear();
  garbage.clear();
  auto resumed = trace.Begin("/arm/fjt", ExecutionBindingEpoch(1U),
                             Key(1001U), {}, 4, garbage);
  ASSERT_TRUE(resumed);
  trace.Attach(resumed, Goal(), 5, ExecutionPortDispatch::kDispatched, garbage);
  const auto result = trace.Snapshot(ApplicationStartId{1U},
                                     SignalRecorder::kMaximumTraceBytes);
  ASSERT_TRUE(result.ok());
  EXPECT_GE(Member(Member(result.value(), "coverage"), "omitted_captures")
                .as_number(),
            2.0);
  EXPECT_EQ(Ordinal(Member(result.value(), "goals").as_array().front()), 1001.0);
}
TEST(SignalRecorderTest,
     ResidentByteBoundEvictsAndOversizedCaptureHasNoPartialPoints) {
  SignalRecorder trace;
  SignalRecorder::Garbage garbage;
  for (int i = 0; i < 8; ++i) {
    auto token = trace.Begin("/arm/fjt", ExecutionBindingEpoch(1U),
                             Key(static_cast<std::uint32_t>(i) + 1U),
                             {}, 1, garbage);
    auto goal = Goal();
    goal.trajectory.points.resize(5000U, goal.trajectory.points.front());
    trace.Attach(token, std::move(goal), 2, ExecutionPortDispatch::kDispatched,
                 garbage);
    garbage.clear();
  }
  const auto bounded = trace.Snapshot(ApplicationStartId{1U}, 4000U);
  ASSERT_TRUE(bounded.ok());
  EXPECT_GT(
      Member(Member(bounded.value(), "coverage"), "evicted_goals").as_number(),
      0.0);

  SignalRecorder oversize;
  auto token = oversize.Begin("/arm/fjt", ExecutionBindingEpoch(1U),
                              Key(1U), {}, 1, garbage);
  auto goal = Goal();
  goal.trajectory.points.front().positions.resize(
      SignalRecorder::kGoalBytes / sizeof(double) + 1U);
  oversize.Attach(token, std::move(goal), 2, ExecutionPortDispatch::kDispatched,
                  garbage);
  const auto result = oversize.Snapshot(ApplicationStartId{1U}, 2000U);
  ASSERT_TRUE(result.ok());
  EXPECT_TRUE(Member(result.value(), "goals").as_array().empty());
  const auto &omissions =
      Member(Member(result.value(), "coverage"), "omitted_goals").as_array();
  ASSERT_EQ(omissions.size(), 1U);
  EXPECT_EQ(Member(omissions.front(), "reason").as_string(),
            "payload_not_retained");
}
TEST(SignalRecorderTest,
     SamplesHaveIndependentBoundsAndScalePublicationIsDistinct) {
  SignalRecorder trace;
  ExecutionControllerSampleDTO sample;
  sample.binding_epoch = ExecutionBindingEpoch(1U);
  sample.applied_factor = 0.5;
  sample.reference_positions_rad = {1.0};
  sample.command_positions_rad = {1.0};
  sample.measured_positions_rad = {0.99};
  const auto arm = Arm(trace, "/arm/fjt", 1U);
  for (std::size_t i = 0; i < kArmRows + 3U; ++i) {
    sample.local_receipt_stamp_ns = static_cast<TimePoint>(i);
    trace.Sample(*arm, sample);
  }
  trace.PublishedScale(*arm, ExecutionBindingEpoch(1U), 2000, 0.25);
  const auto result = trace.Snapshot(ApplicationStartId{1U},
                                     SignalRecorder::kMaximumTraceBytes);
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(Member(result.value(), "controller_samples").as_array().size(), kArmRows);
  EXPECT_GE(
      Member(Member(result.value(), "coverage"), "dropped_samples").as_number(),
      3.0);
  const auto &events = Member(result.value(), "scale_events").as_array();
  ASSERT_EQ(events.size(), 2U);
  EXPECT_EQ(Member(events.front(), "kind").as_string(), "published");
  EXPECT_EQ(Member(events.back(), "kind").as_string(), "applied_observed");
}
// Debug export paging: every page holds whole rows within its allowance, a
// page's `next_cursor` reads the next one, and the pages together hold
// every row of the window exactly once, newest first.
std::vector<V> Pages(const SignalRecorder &trace, std::size_t allowance) {
  std::vector<V> pages;
  MotionTraceCursor cursor;
  for (int page = 0; page < 1000; ++page) {
    const auto result = trace.Snapshot(ApplicationStartId{1U}, allowance, cursor);
    if (!result.ok())
      throw std::runtime_error("page refused: " + core::ErrorJson(result.error()));
    EXPECT_LE(content_identity::canonical_json(result.value()).size(), allowance);
    pages.push_back(result.value());
    const auto &next = Member(pages.back(), "next_cursor");
    EXPECT_EQ(Member(Member(pages.back(), "coverage"), "truncated").as_bool(),
              !next.is_null() ||
                  !Member(Member(pages.back(), "coverage"), "omitted_goals").as_array().empty());
    if (next.is_null())
      return pages;
    const auto parsed = MotionTraceCursor::Parse(next.as_string());
    if (!parsed)
      throw std::runtime_error("next_cursor does not parse: " + next.as_string());
    EXPECT_EQ(parsed->Format(), next.as_string());
    cursor = *parsed;
  }
  throw std::runtime_error("paging does not end");
}
SignalRecorder::Goal Goal(std::size_t points, double position) {
  auto goal = Goal(position);
  goal.trajectory.points.resize(points, goal.trajectory.points.front());
  return goal;
}
TEST(SignalRecorderTest, MotionTraceCursorTextRoundTripsAndMalformedTextIsRefused) {
  for (const char *text : {"g", "g.0", "g.12", "s", "s.1500.1.880", "e", "e.2000.1.1.0",
                           "e.18446744073709551615.1.18446744073709551615.18446744073709551615"}) {
    const auto cursor = MotionTraceCursor::Parse(text);
    ASSERT_TRUE(cursor) << text;
    EXPECT_EQ(cursor->Format(), text);
  }
  EXPECT_EQ(MotionTraceCursor::Parse("g"), MotionTraceCursor{});
  for (const char *text : {"", "x", "g.", "g.1.2", "s.1", "s.1.2", "e.1.2.3", "g.-1", "g.+1",
                           "g.1a", "G.1", "g.18446744073709551616", "s.1.2.3."})
    EXPECT_FALSE(MotionTraceCursor::Parse(text)) << text;
}
TEST(SignalRecorderTest, GoalPagesTogetherHoldEveryGoalOnceNewestFirst) {
  SignalRecorder trace;
  SignalRecorder::Garbage garbage;
  constexpr std::uint32_t kGoals = 10U;
  for (std::uint32_t i = 1U; i <= kGoals; ++i) {
    auto token = trace.Begin("/arm/fjt", ExecutionBindingEpoch(1U), Key(i), {}, i, garbage);
    trace.Attach(token, Goal(40U, i), i, ExecutionPortDispatch::kDispatched, garbage);
  }
  // The whole window in one page, for the reference.
  const auto whole = trace.Snapshot(ApplicationStartId{1U}, SignalRecorder::kMaximumTraceBytes);
  ASSERT_TRUE(whole.ok());
  ASSERT_EQ(Member(whole.value(), "goals").as_array().size(), kGoals);
  EXPECT_TRUE(Member(whole.value(), "next_cursor").is_null());
  EXPECT_FALSE(Member(Member(whole.value(), "coverage"), "truncated").as_bool());

  const auto pages = Pages(trace, 12000U);
  ASSERT_GT(pages.size(), 2U);
  std::vector<double> ordinals;
  for (const auto &page : pages)
    for (const auto &row : Member(page, "goals").as_array()) {
      EXPECT_EQ(row.find_object_member("trajectory_truncated"), nullptr);
      ordinals.push_back(Ordinal(row));
    }
  std::vector<double> expected;
  for (std::uint32_t i = kGoals; i >= 1U; --i)
    expected.push_back(i);
  EXPECT_EQ(ordinals, expected);
  // A page holds only whole goals: the reference rows, unchanged.
  std::size_t at = 0U;
  for (const auto &page : pages)
    for (const auto &row : Member(page, "goals").as_array())
      EXPECT_EQ(row, Member(whole.value(), "goals").as_array()[at++]);
}
TEST(SignalRecorderTest, AGoalLargerThanAPageGoesAloneMarkedAndPagingGoesOn) {
  SignalRecorder trace;
  SignalRecorder::Garbage garbage;
  // Oldest first: small, oversized, small.
  for (const auto &[ordinal, points] :
       {std::pair{1U, 10U}, std::pair{2U, 2000U}, std::pair{3U, 10U}}) {
    auto token = trace.Begin("/arm/fjt", ExecutionBindingEpoch(1U), Key(ordinal), {}, ordinal,
                             garbage);
    trace.Attach(token, Goal(points, ordinal), ordinal, ExecutionPortDispatch::kDispatched,
                 garbage);
  }
  constexpr std::size_t kAllowance = 16000U;
  const auto pages = Pages(trace, kAllowance);
  ASSERT_EQ(pages.size(), 3U);
  const auto goals = [&](std::size_t page) -> const V::Array & {
    return Member(pages[page], "goals").as_array();
  };
  ASSERT_EQ(goals(0).size(), 1U);
  EXPECT_EQ(Ordinal(goals(0).front()), 3.0);
  ASSERT_EQ(goals(1).size(), 1U);
  const auto &cut = goals(1).front();
  EXPECT_EQ(Ordinal(cut), 2.0);
  EXPECT_TRUE(Member(cut, "trajectory").is_null());
  EXPECT_TRUE(Member(cut, "trajectory_truncated").as_bool());
  EXPECT_GT(Member(cut, "row_bytes").as_number(), static_cast<double>(kAllowance));
  const auto &omissions = Member(Member(pages[1], "coverage"), "omitted_goals").as_array();
  ASSERT_EQ(omissions.size(), 1U);
  EXPECT_EQ(Member(omissions.front(), "reason").as_string(), "response_allowance");
  ASSERT_EQ(goals(2).size(), 1U);
  EXPECT_EQ(Ordinal(goals(2).front()), 1.0);
  EXPECT_FALSE(Member(goals(2).front(), "trajectory").is_null());
  // The pages before and after the cut omit nothing.
  for (const std::size_t page : {0U, 2U})
    EXPECT_TRUE(Member(Member(pages[page], "coverage"), "omitted_goals").as_array().empty());
}
TEST(SignalRecorderTest, SampleAndScalePagesHoldEveryRowOnceAcrossArmsWithEqualStamps) {
  SignalRecorder trace;
  const auto left = Arm(trace, "/left/fjt", 7U);
  const auto right = Arm(trace, "/right/fjt", 7U);
  ExecutionControllerSampleDTO sample;
  sample.binding_epoch = ExecutionBindingEpoch(1U);
  sample.reference_positions_rad.assign(7U, 0.5);
  sample.command_positions_rad.assign(7U, 0.5);
  sample.measured_positions_rad.assign(7U, 0.49);
  sample.measured_velocities_rad_s = std::vector<double>(7U, 0.01);
  constexpr std::size_t kRows = 300U;
  for (std::size_t i = 0; i < kRows; ++i) {
    sample.local_receipt_stamp_ns = static_cast<TimePoint>(1000U + i); // both arms alike
    sample.applied_factor = 0.5 + 0.001 * static_cast<double>(i % 7U);
    trace.Sample(*left, sample);
    trace.Sample(*right, sample);
    trace.PublishedScale(*left, ExecutionBindingEpoch(1U), static_cast<TimePoint>(1000U + i), 0.5);
  }
  const auto whole = trace.Snapshot(ApplicationStartId{1U}, SignalRecorder::kMaximumTraceBytes);
  ASSERT_TRUE(whole.ok());
  const auto &all_samples = Member(whole.value(), "controller_samples").as_array();
  const auto &all_scales = Member(whole.value(), "scale_events").as_array();
  ASSERT_EQ(all_samples.size(), 2U * kRows);
  ASSERT_GT(all_scales.size(), SignalRecorder::kScaleRows);

  const auto pages = Pages(trace, 64U * 1024U);
  ASSERT_GT(pages.size(), 3U);
  V::Array samples, scales;
  for (const auto &page : pages) {
    for (const auto &row : Member(page, "controller_samples").as_array())
      samples.push_back(row);
    for (const auto &row : Member(page, "scale_events").as_array())
      scales.push_back(row);
  }
  // Every row once, in the one-page order (newest first).
  EXPECT_EQ(samples, all_samples);
  EXPECT_EQ(scales, all_scales);
  // Each page's count of rows left is what the later pages hold.
  std::size_t left_samples = samples.size();
  for (const auto &page : pages) {
    left_samples -= Member(page, "controller_samples").as_array().size();
    EXPECT_EQ(Member(Member(page, "coverage"), "omitted_samples").as_number(),
              static_cast<double>(left_samples));
  }
}
// The encoding of a retained `ExecutionControllerSampleDTO` before samples
// became compact rows, kept verbatim as the export reference.
V ReferenceNumber(double value) { return V(value == 0.0 ? 0.0 : value); }
V ReferenceNs(TimePoint n) {
  return n >= 0 ? content_identity::nonnegative_int64_value(n)
                : V(std::to_string(n));
}
V ReferenceCount(std::uint64_t n) {
  return n <= 9007199254740991ULL ? V(static_cast<double>(n))
                                  : V(std::to_string(n));
}
V ReferenceNumbers(const std::vector<double> &input) {
  V::Array out;
  for (double value : input)
    out.emplace_back(ReferenceNumber(value));
  return V(std::move(out));
}
V ReferenceRow(const std::string &action, const ExecutionControllerSampleDTO &s) {
  return V(V::Object{
      {"action", V(action)},
      {"binding_epoch", ReferenceCount(s.binding_epoch.value())},
      {"source_stamp_ns", ReferenceNs(s.source_stamp_ns)},
      {"local_receipt_stamp_ns", ReferenceNs(s.local_receipt_stamp_ns)},
      {"cursor_s", ReferenceNumber(s.cursor_s)},
      {"reference_p", ReferenceNumbers(s.reference_positions_rad)},
      {"reference_v", ReferenceNumbers(s.reference_velocities_rad_s)},
      {"reference_a", ReferenceNumbers(s.reference_accelerations_rad_s2)},
      {"commanded_p", ReferenceNumbers(s.command_positions_rad)},
      {"commanded_v", s.command_velocities_rad_s
                          ? ReferenceNumbers(*s.command_velocities_rad_s)
                          : V(nullptr)},
      {"measured_p", ReferenceNumbers(s.measured_positions_rad)},
      {"measured_v", s.measured_velocities_rad_s
                         ? ReferenceNumbers(*s.measured_velocities_rad_s)
                         : V(nullptr)},
      {"applied_factor",
       s.applied_factor ? ReferenceNumber(*s.applied_factor) : V(nullptr)}});
}
std::vector<double> Joints(std::size_t count, double base) {
  std::vector<double> values;
  for (std::size_t i = 0; i < count; ++i)
    values.push_back(base + static_cast<double>(i) * 0.1234567890123);
  return values;
}
ExecutionControllerSampleDTO VariedSample(std::size_t i, std::size_t joints) {
  ExecutionControllerSampleDTO s;
  s.binding_epoch = ExecutionBindingEpoch(i % 5U == 0U ? 9007199254740993ULL : 3U);
  s.source_stamp_ns = static_cast<TimePoint>(i) * 6666667 - 3;
  s.local_receipt_stamp_ns = 1700000000123456789LL + static_cast<TimePoint>(i);
  s.local_receipt_count = ExecutionReceiptCount(i + 1U);
  s.cursor_s = i % 4U == 0U ? -0.0 : static_cast<double>(i) / 3.0;
  if (i % 2U == 0U)
    s.applied_factor = i % 6U == 0U ? -0.0 : 0.1 * static_cast<double>(i % 10U);
  s.reference_positions_rad = Joints(joints, -1.0 / 3.0 - static_cast<double>(i));
  s.reference_velocities_rad_s = Joints(joints, 1e-300);
  if (i % 7U != 0U)
    s.reference_accelerations_rad_s2 = Joints(joints, -2.5e7);
  s.command_positions_rad = Joints(joints, 0.7);
  s.reference_positions_rad.front() = -0.0;
  if (i % 3U == 1U)
    s.command_velocities_rad_s = Joints(joints, -0.25);
  else if (i % 3U == 2U)
    s.command_velocities_rad_s = std::vector<double>{};
  s.measured_positions_rad = Joints(joints, std::numeric_limits<double>::min());
  if (i % 2U == 1U)
    s.measured_velocities_rad_s = Joints(joints, std::numeric_limits<double>::max() / 2.0);
  s.error_positions_rad = Joints(joints, 0.001);
  return s;
}
TEST(SignalRecorderTest, CompactSamplesExportLikeTheRetainedSampleEncoding) {
  SignalRecorder trace;
  const auto left = Arm(trace, "/left/fjt", 7U);
  const auto right = Arm(trace, "/right_arm_controller/follow_joint_trajectory", 6U);
  std::vector<std::pair<std::string, ExecutionControllerSampleDTO>> captured;
  for (std::size_t i = 0; i < 60U; ++i) {
    const bool is_left = i % 2U == 0U;
    captured.emplace_back(is_left ? "/left/fjt" : "/right_arm_controller/follow_joint_trajectory",
                          VariedSample(i, is_left ? 7U : 6U));
    trace.Sample(*(is_left ? left : right), captured.back().second);
  }
  const auto result = trace.Snapshot(ApplicationStartId{1U}, SignalRecorder::kMaximumTraceBytes);
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  const auto &rows = Member(result.value(), "controller_samples").as_array();
  ASSERT_EQ(rows.size(), captured.size());
  for (std::size_t i = 0; i < rows.size(); ++i) {
    const auto &[action, sample] = captured[captured.size() - 1U - i];
    EXPECT_EQ(content_identity::canonical_json(rows[i]),
              content_identity::canonical_json(ReferenceRow(action, sample)))
        << i;
  }
  const auto &coverage = Member(result.value(), "coverage");
  EXPECT_EQ(Member(coverage, "capture_failures").as_number(), 0.0);
  EXPECT_EQ(Member(coverage, "dropped_samples").as_number(), 0.0);
  EXPECT_EQ(Member(Member(result.value(), "retention"), "sample_limit").as_number(),
            static_cast<double>(2U * kArmRows));
}
TEST(SignalRecorderTest, OptionalVectorsKeepAbsentApartFromEmpty) {
  SignalRecorder trace;
  ExecutionControllerSampleDTO sample;
  sample.binding_epoch = ExecutionBindingEpoch(1U);
  sample.reference_positions_rad = {0.5};
  sample.command_velocities_rad_s = std::vector<double>{};
  sample.measured_velocities_rad_s = std::nullopt;
  const auto arm = Arm(trace, "/arm/fjt", 1U);
  trace.Sample(*arm, sample);
  const auto result = trace.Snapshot(ApplicationStartId{1U}, 4000U);
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  const auto &row = Member(result.value(), "controller_samples").as_array().front();
  EXPECT_TRUE(Member(row, "commanded_v").is_array());
  EXPECT_TRUE(Member(row, "commanded_v").as_array().empty());
  EXPECT_TRUE(Member(row, "measured_v").is_null());
  EXPECT_TRUE(Member(row, "reference_a").as_array().empty());
  EXPECT_TRUE(Member(row, "applied_factor").is_null());
  EXPECT_EQ(content_identity::canonical_json(row),
            content_identity::canonical_json(ReferenceRow("/arm/fjt", sample)));
}
TEST(SignalRecorderTest, ArmRingWrapsKeepingArrivalOrderAndCountsTheOverwritten) {
  SignalRecorder trace;
  const auto arm = Arm(trace, "/arm/fjt", 6U);
  ExecutionControllerSampleDTO sample;
  sample.binding_epoch = ExecutionBindingEpoch(1U);
  sample.reference_positions_rad = Joints(6U, 0.0);
  constexpr std::size_t extra = 5U;
  const auto total = kArmRows + extra;
  for (std::size_t i = 0; i < total; ++i) {
    sample.local_receipt_stamp_ns = static_cast<TimePoint>(i);
    trace.Sample(*arm, sample);
  }
  const auto result = trace.Snapshot(ApplicationStartId{1U}, SignalRecorder::kMaximumTraceBytes);
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  const auto &rows = Member(result.value(), "controller_samples").as_array();
  ASSERT_EQ(rows.size(), kArmRows);
  for (std::size_t i = 0; i < rows.size(); ++i)
    EXPECT_EQ(Member(rows[i], "local_receipt_stamp_ns").as_number(),
              static_cast<double>(total - 1U - i));
  EXPECT_EQ(Member(Member(result.value(), "coverage"), "dropped_samples").as_number(),
            static_cast<double>(extra));
}
TEST(SignalRecorderTest, CapacitiesComeFromTheDeclaredRatesAndBadConfigurationIsRefused) {
  SignalRecorder trace;
  // ceil((10 + 2) x 25 Hz x 1.25) = 375 rows of (6 + 7 x 2) words, plus a
  // sequence word per row; the Stop, speed and trigger rings are fixed.
  const auto before = trace.RingBytes();
  const auto arm = Arm(trace, "/arm/fjt", 2U, 25.0);
  EXPECT_EQ(trace.RingBytes() - before, 375U * (6U + 14U + 1U) * 8U);
  // The same shape again is the same section; another shape is a new
  // section beside it (a rebind with another shape is never refused).
  EXPECT_EQ(Arm(trace, "/arm/fjt", 2U, 25.0), arm);
  const auto reshaped = Arm(trace, "/arm/fjt", 3U, 25.0);
  EXPECT_NE(reshaped, arm);
  EXPECT_NE(reshaped->id, arm->id);
  EXPECT_THROW(Arm(trace, "/other", SignalRecorder::kTraceJoints + 1U), core::ProblemError);
  EXPECT_THROW(Arm(trace, "/other", 0U), core::ProblemError);
  EXPECT_THROW(Arm(trace, "/other", 2U, 0.0), core::ProblemError);
  // No process ceiling on the sections: the adopted components bound them
  // (C16), so a large cell or a re-Apply overlap is never refused.
  std::vector<SignalRecorder::SectionPtr> held;
  for (std::size_t i = 0U; i < 40U; ++i)
    EXPECT_NO_THROW(held.push_back(Arm(trace, ("/arm" + std::to_string(i)).c_str(), 1U)));
}
TEST(SignalRecorderTest, AReleasedSectionLeavesTheRecordingsAndARebindKeepsItsRing) {
  SignalRecorder trace;
  const auto before = trace.RingBytes();
  auto first = Arm(trace, "/arm/fjt", 2U);
  const auto bytes = trace.RingBytes() - before;
  // A rebind with the same shape while the old producer still holds it
  // writes the same ring.
  auto rebound = Arm(trace, "/arm/fjt", 2U);
  EXPECT_EQ(rebound, first);
  first.reset();
  rebound.reset();
  EXPECT_EQ(trace.RingBytes(), before);
  // A new adoption with another rate after the old producer is gone.
  const auto next = Arm(trace, "/arm/fjt", 2U, 50.0);
  EXPECT_LT(trace.RingBytes() - before, bytes);
  EXPECT_EQ(next->rate_hz, 50.0);
}
TEST(SignalRecorderTest, MismatchedSamplesAreCountedNotKept) {
  SignalRecorder trace;
  const auto arm = Arm(trace, "/arm/fjt", 2U);
  ExecutionControllerSampleDTO sample;
  sample.binding_epoch = ExecutionBindingEpoch(1U);
  sample.reference_positions_rad = Joints(3U, 0.0);
  trace.Sample(*arm, sample);
  sample.reference_positions_rad = Joints(2U, 0.0);
  sample.measured_velocities_rad_s = Joints(1U, 0.0);
  trace.Sample(*arm, sample);
  sample.measured_velocities_rad_s.reset();
  trace.Sample(*arm, sample);
  const auto result = trace.Snapshot(ApplicationStartId{1U}, SignalRecorder::kMaximumTraceBytes);
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  EXPECT_EQ(Member(result.value(), "controller_samples").as_array().size(), 1U);
  EXPECT_EQ(Member(Member(result.value(), "coverage"), "capture_failures").as_number(), 2.0);
}
TEST(SeqRingTest, ReadsOnlyRowsStillHeldAndNeverATornRow) {
  SeqRing ring;
  ring.Allocate(4U, 3U);
  std::array<std::uint64_t, 3U> row{};
  EXPECT_FALSE(ring.Read(0U, row));
  for (std::uint64_t i = 0; i < 6U; ++i)
    EXPECT_EQ(ring.Write(std::array<std::uint64_t, 3U>{i, i + 100U, i + 200U}), i);
  EXPECT_EQ(ring.Written(), 6U);
  EXPECT_EQ(ring.Oldest(), 2U);
  EXPECT_FALSE(ring.Read(1U, row)); // overwritten
  ASSERT_TRUE(ring.Read(2U, row));
  EXPECT_EQ(row[1], 102U);
  ASSERT_TRUE(ring.Read(5U, row));
  EXPECT_EQ(row[2], 205U);
  EXPECT_FALSE(ring.Read(6U, row)); // not written
  // One writer against a reader: every row read has all its words from one write.
  SeqRing busy;
  busy.Allocate(8U, 3U);
  std::atomic<bool> stop{false};
  std::thread writer([&] {
    for (std::uint64_t i = 0; !stop.load(); ++i)
      busy.Write(std::array<std::uint64_t, 3U>{i, i, i});
  });
  // The reads can end before the writer thread has started.
  while (busy.Written() == 0U)
    std::this_thread::yield();
  std::uint64_t seen = 0;
  for (int pass = 0; pass < 200000; ++pass) {
    const auto written = busy.Written();
    if (busy.Read(written - 1U, row)) {
      EXPECT_EQ(row[0], row[1]);
      EXPECT_EQ(row[1], row[2]);
      ++seen;
    }
  }
  stop = true;
  writer.join();
  EXPECT_GT(seen, 0U);
}

constexpr TimePoint kSecond = 1000000000LL;
// The words of block row `row`, decoded from the recording's little-endian bytes.
std::uint64_t Word(const SignalRecording &recording, const SignalRecording::Block &block,
                   std::size_t row, std::size_t word) {
  std::uint64_t value = 0;
  const auto at = block.offset + row * block.stride_bytes + word * 8U;
  for (unsigned i = 0; i < 8U; ++i)
    value |= static_cast<std::uint64_t>(std::to_integer<unsigned>(recording.bytes[at + i])) << (8U * i);
  return value;
}
const SignalRecording::Block *BlockNamed(const SignalRecording &recording, std::string_view name) {
  for (const auto &block : recording.blocks)
    if (block.name == name)
      return &block;
  return nullptr;
}
void Feed(SignalRecorder &trace, const SignalRecorder::SectionPtr &arm, TimePoint from_s, TimePoint to_s, int hz = 100) {
  ExecutionControllerSampleDTO sample;
  sample.binding_epoch = ExecutionBindingEpoch(3U);
  sample.reference_positions_rad = {0.25};
  sample.command_positions_rad = {0.5};
  sample.measured_positions_rad = {0.75};
  for (TimePoint i = from_s * hz; i < to_s * hz; ++i) {
    sample.local_receipt_stamp_ns = i * (kSecond / hz);
    sample.source_stamp_ns = sample.local_receipt_stamp_ns + 7;
    trace.Sample(*arm, sample);
  }
}
TEST(SignalRecorderTest, ATriggerSavesTheWindowOnceItsTailHasElapsed) {
  SignalRecorder trace;
  const auto arm = Arm(trace, "/arm/fjt", 1U);
  Feed(trace, arm, 0, 15);
  trace.RecordStop(*arm, SignalStopKind::kCancel, Key(2U, 3U), 14 * kSecond);
  std::vector<SignalRecording> out;
  trace.Collect(14 * kSecond + kSecond, false, out); // 1 s of the 2 s tail
  EXPECT_TRUE(out.empty());
  Feed(trace, arm, 15, 17);
  trace.Collect(16 * kSecond, false, out);
  ASSERT_EQ(out.size(), 1U);
  const auto &recording = out.front();
  EXPECT_EQ(recording.counter, 1U);
  EXPECT_FALSE(recording.truncated_tail);
  EXPECT_EQ(recording.window_begin_ns, 4 * kSecond);
  EXPECT_EQ(recording.window_end_ns, 16 * kSecond);
  ASSERT_EQ(recording.triggers.size(), 1U);
  EXPECT_EQ(recording.triggers[0].kind, SignalTrigger::kStop);
  EXPECT_EQ(recording.triggers[0].a, 1U); // operation id of Key()
  EXPECT_EQ(recording.triggers[0].b, (2ULL << 32U) | 3U);
  const auto *block = BlockNamed(recording, "/arm/fjt");
  ASSERT_NE(block, nullptr);
  // 100 Hz from 4.00 s to 16.00 s inclusive of the window ends.
  EXPECT_EQ(block->rows, 1201U);
  EXPECT_EQ(Word(recording, *block, 0U, 0U), static_cast<std::uint64_t>(4 * kSecond));
  EXPECT_EQ(Word(recording, *block, 1200U, 0U), static_cast<std::uint64_t>(16 * kSecond));
  EXPECT_EQ(Word(recording, *block, 0U, 2U), 3U); // binding epoch
  EXPECT_EQ(Word(recording, *block, 0U, 1U), static_cast<std::uint64_t>(4 * kSecond + 7));
  // The measured position is the sixth vector's only joint (head 6 + 5 x 1).
  EXPECT_EQ(std::bit_cast<double>(Word(recording, *block, 5U, 6U + 5U)), 0.75);
  EXPECT_EQ(recording.dropped_rows, 0U);
  EXPECT_FALSE(recording.ring_wrapped);
  // The Stop-instant marker names the newest sample at the Stop.
  const auto *stops = BlockNamed(recording, "stops");
  ASSERT_NE(stops, nullptr);
  ASSERT_EQ(stops->rows, 1U);
  EXPECT_EQ(Word(recording, *stops, 0U, 1U), static_cast<std::uint64_t>(SignalStopKind::kCancel));
  EXPECT_EQ(Word(recording, *stops, 0U, 3U), 1499U); // 15 s x 100 Hz rows written before it
  EXPECT_EQ(Word(recording, *stops, 0U, 5U), (2ULL << 32U) | 3U);
  // Taken once.
  trace.Collect(40 * kSecond, false, out);
  EXPECT_EQ(out.size(), 1U);
}
TEST(SignalRecorderTest, TheRingKeepsTheNewestRowsAndTheRecordingSaysWhenTheWindowReachedFurtherBack) {
  SignalRecorder trace;
  const auto arm = Arm(trace, "/arm/fjt", 1U, 10.0); // 150 rows: 15 s at 10 Hz
  Feed(trace, arm, 0, 30, 10);                       // wraps twice
  trace.Trigger(SignalTrigger::kOperatorMark, 29 * kSecond, 0U, 0U, 0U, "check");
  std::vector<SignalRecording> out;
  trace.Collect(31 * kSecond, false, out);
  ASSERT_EQ(out.size(), 1U);
  const auto *block = BlockNamed(out.front(), "/arm/fjt");
  ASSERT_NE(block, nullptr);
  // The window starts at 19 s; the ring holds 15 s of the newest rows: it
  // reaches 19 s but not further, and no row of the window is missing.
  EXPECT_EQ(block->rows, 110U); // 19.0 .. 29.9 s
  EXPECT_FALSE(block->ring_wrapped);
  EXPECT_EQ(out.front().triggers[0].reason, "check");
  // A window that starts before the oldest retained row is marked.
  SignalRecorder small;
  const auto tight = Arm(small, "/arm/fjt", 1U, 1.0); // 15 rows
  Feed(small, tight, 0, 30, 10); // ten times the declared rate
  small.Trigger(SignalTrigger::kOperatorMark, 29 * kSecond);
  std::vector<SignalRecording> shorter;
  small.Collect(31 * kSecond, false, shorter);
  ASSERT_EQ(shorter.size(), 1U);
  EXPECT_TRUE(shorter.front().ring_wrapped);
  EXPECT_TRUE(BlockNamed(shorter.front(), "/arm/fjt")->ring_wrapped);
}
TEST(SignalRecorderTest, TriggersInsideAnOpenWindowJoinItAndTheListIsBounded) {
  SignalRecorder trace;
  const auto arm = Arm(trace, "/arm/fjt", 1U);
  Feed(trace, arm, 0, 20);
  trace.Trigger(SignalTrigger::kOperatorMark, 10 * kSecond, 0U, 0U, 0U, "first");
  for (std::size_t i = 0; i < SignalRecorder::kListedTriggers + 5U; ++i)
    trace.Trigger(SignalTrigger::kEmergencyStop, 10 * kSecond + 1 + static_cast<TimePoint>(i), 0U, 0U,
                  0U, "cell/robot");
  std::vector<SignalRecording> out;
  trace.Collect(13 * kSecond, false, out);
  ASSERT_EQ(out.size(), 1U);
  EXPECT_EQ(out.front().triggers.size(), SignalRecorder::kListedTriggers);
  EXPECT_EQ(out.front().triggers_not_listed, 6U);
  EXPECT_EQ(out.front().triggers[1].kind, SignalTrigger::kEmergencyStop);
  EXPECT_EQ(out.front().triggers[1].reason, "cell/robot");
  EXPECT_EQ(out.front().incidents_not_saved, 0U);
}
TEST(SignalRecorderTest, OnePendingRecordingThenTheRestAreCountedIntoTheNextHeader) {
  SignalRecorder trace;
  const auto arm = Arm(trace, "/arm/fjt", 1U);
  Feed(trace, arm, 0, 60);
  for (const TimePoint at : {10, 20, 30, 40}) // four incidents, windows 2 s long, far apart
    trace.Trigger(SignalTrigger::kStop, at * kSecond);
  std::vector<SignalRecording> out;
  trace.Collect(45 * kSecond, false, out);
  // The first is open, the second pending; the third and fourth are not saved.
  ASSERT_EQ(out.size(), 2U);
  EXPECT_EQ(out[0].triggers[0].stamp_ns, 10 * kSecond);
  EXPECT_EQ(out[0].incidents_not_saved, 2U); // counted into the next header written
  EXPECT_EQ(out[1].triggers[0].stamp_ns, 20 * kSecond);
  EXPECT_EQ(out[1].incidents_not_saved, 0U);
  // More triggers than the slots hold before a step are counted too.
  for (std::size_t i = 0; i < SignalRecorder::kTriggerSlots + 10U; ++i)
    trace.Trigger(SignalTrigger::kOperatorMark, 50 * kSecond);
  trace.Collect(55 * kSecond, false, out);
  ASSERT_EQ(out.size(), 3U);
  EXPECT_EQ(out[2].triggers.size(), SignalRecorder::kListedTriggers);
  EXPECT_EQ(out[2].incidents_not_saved, 10U);
}
TEST(SignalRecorderTest, ChangeRingsFollowProducerRatesAndBankWidth) {
  SignalRecorder trace;
  const auto tool = trace.ConfigureGripper("tool", 150.0);
  const auto bank = trace.ConfigureIo("bank", Names(3U), 300.0, 0U);
  EXPECT_EQ(tool->ring.rows(), 2250U);
  EXPECT_EQ(bank->ring.rows(), 4500U);
  EXPECT_EQ(trace.ConfigureIo("bank", Names(3U), 60.0, 0U)->ring.rows(), 900U);
}

TEST(SignalRecorderTest, EventRowsUseIngressCapacityEvenWhenMixedWithPeriodicSignals) {
  SignalRecorder trace;
  const auto events = trace.ConfigureIo("bank", Names(2U), 0.0, 16U);
  EXPECT_EQ(events->ring.rows(), 16U);
  EXPECT_EQ(trace.ConfigureIo("bank", Names(2U), 0.0, 32U)->ring.rows(), 32U);
  EXPECT_EQ(trace.ConfigureIo("bank", Names(2U), 100.0, 16U)->ring.rows(), 1516U);
}

TEST(SignalRecorderTest, ARecordingStaysWithinItsByteBound) {
  SignalRecorder trace;
  const auto bank = trace.ConfigureIo("bank", Names(1000U), 1000U * 50.0, 0U);
  // 7 MiB of change rows inside the window: more than a recording may hold.
  constexpr std::size_t rows = 300000U;
  for (std::size_t i = 0; i < rows; ++i)
    trace.IoChange(*bank, 8 * kSecond + static_cast<TimePoint>(i) * 10000, static_cast<std::uint32_t>(i % 1000U), i);
  trace.Trigger(SignalTrigger::kOperatorMark, 10 * kSecond);
  std::vector<SignalRecording> out;
  trace.Collect(13 * kSecond, false, out);
  ASSERT_EQ(out.size(), 1U);
  EXPECT_LE(out.front().bytes.size(), SignalRecorder::kRecordingBytes);
  EXPECT_GT(out.front().rows_omitted_for_size, 0U);
  const auto *block = BlockNamed(out.front(), "bank");
  ASSERT_NE(block, nullptr);
  EXPECT_EQ(block->rows + out.front().rows_omitted_for_size, rows);
  // The newest rows are the ones kept.
  EXPECT_EQ(Word(out.front(), *block, block->rows - 1U, 2U), rows - 1U);
}
TEST(SignalRecorderTest, AnOpenRecordingIsSavedAtOnceWithItsTailCutWhenTheHostStops) {
  SignalRecorder trace;
  const auto arm = Arm(trace, "/arm/fjt", 1U);
  Feed(trace, arm, 0, 11);
  trace.Trigger(SignalTrigger::kProtectiveStop, 10 * kSecond, 0U, 0U, 0U, "robot");
  std::vector<SignalRecording> out;
  trace.Collect(11 * kSecond, false, out);
  EXPECT_TRUE(out.empty());
  trace.Collect(11 * kSecond, true, out);
  ASSERT_EQ(out.size(), 1U);
  EXPECT_TRUE(out.front().truncated_tail);
  EXPECT_EQ(out.front().window_end_ns, 11 * kSecond);
  EXPECT_EQ(BlockNamed(out.front(), "/arm/fjt")->rows, 1100U); // every row up to the cut
  // Nothing is open afterwards, and a window that had elapsed is not truncated.
  trace.Collect(12 * kSecond, true, out);
  EXPECT_EQ(out.size(), 1U);
  trace.Trigger(SignalTrigger::kOperatorMark, 20 * kSecond);
  trace.Collect(30 * kSecond, true, out);
  ASSERT_EQ(out.size(), 2U);
  EXPECT_FALSE(out.back().truncated_tail);
}
TEST(SignalRecorderTest, GripperAndIoRowsAreWrittenOnChangeOnly) {
  SignalRecorder trace;
  const auto gripper = trace.ConfigureGripper("gripper", 20.0);
  const auto bank = trace.ConfigureIo("bank", Names(4U), 4U * 50.0, 0U);
  trace.GripperState(*gripper, 1 * kSecond, 0.5, 2.0, 1U);
  trace.GripperState(*gripper, 2 * kSecond, 0.5, 2.0, 1U); // unchanged: no row
  trace.GripperState(*gripper, 3 * kSecond, 0.6, 2.0, 1U);
  trace.IoChange(*bank, 3 * kSecond, 2U, 1U);
  trace.Trigger(SignalTrigger::kOperatorMark, 4 * kSecond);
  std::vector<SignalRecording> out;
  trace.Collect(7 * kSecond, false, out);
  ASSERT_EQ(out.size(), 1U);
  const auto *g = BlockNamed(out.front(), "gripper");
  ASSERT_NE(g, nullptr);
  ASSERT_EQ(g->rows, 2U);
  EXPECT_EQ(std::bit_cast<double>(Word(out.front(), *g, 1U, 1U)), 0.6);
  const auto *io = BlockNamed(out.front(), "bank");
  ASSERT_NE(io, nullptr);
  ASSERT_EQ(io->rows, 1U);
  EXPECT_EQ(Word(out.front(), *io, 0U, 1U), 2U);
  EXPECT_EQ(Word(out.front(), *io, 0U, 2U), 1U);
}
// Review g3 #5: a change section keeps each signal's newest row before the
// window (stamped before its begin), so a signal steady through the window
// still has its value in the recording; an older row of the same signal does
// not come along.
TEST(SignalRecorderTest, ChangeSectionsKeepTheValueEachSignalHadWhenTheWindowStarts) {
  SignalRecorder trace;
  const auto gripper = trace.ConfigureGripper("gripper", 20.0);
  const auto bank = trace.ConfigureIo("bank", Names(3U), 3U * 50.0, 0U);
  trace.GripperState(*gripper, 1 * kSecond, 0.2, 1.0, 1U);
  trace.GripperState(*gripper, 2 * kSecond, 0.5, 2.0, 2U); // steady from here
  trace.IoChange(*bank, 1 * kSecond, 0U, 1U);
  trace.IoChange(*bank, 2 * kSecond, 0U, 0U);              // signal 0: steady at 0
  trace.IoChange(*bank, 3 * kSecond, 1U, 1U);              // signal 1: changes again inside
  trace.IoChange(*bank, 20 * kSecond, 1U, 0U);
  trace.Trigger(SignalTrigger::kOperatorMark, 21 * kSecond); // window 11 .. 23 s
  std::vector<SignalRecording> out;
  trace.Collect(24 * kSecond, false, out);
  ASSERT_EQ(out.size(), 1U);
  const auto &recording = out.front();
  const auto *g = BlockNamed(recording, "gripper");
  ASSERT_NE(g, nullptr);
  ASSERT_EQ(g->rows, 1U);
  EXPECT_EQ(Word(recording, *g, 0U, 0U), static_cast<std::uint64_t>(2 * kSecond));
  EXPECT_LT(static_cast<TimePoint>(Word(recording, *g, 0U, 0U)), recording.window_begin_ns);
  EXPECT_EQ(std::bit_cast<double>(Word(recording, *g, 0U, 1U)), 0.5);
  EXPECT_EQ(Word(recording, *g, 0U, 3U), 2U);
  const auto *io = BlockNamed(recording, "bank");
  ASSERT_NE(io, nullptr);
  // Signal 0 and signal 1 at the window's start (oldest first), then signal
  // 1's change inside it; signal 2 never changed and has no row.
  ASSERT_EQ(io->rows, 3U);
  EXPECT_EQ(Word(recording, *io, 0U, 0U), static_cast<std::uint64_t>(2 * kSecond));
  EXPECT_EQ(Word(recording, *io, 0U, 1U), 0U);
  EXPECT_EQ(Word(recording, *io, 0U, 2U), 0U);
  EXPECT_EQ(Word(recording, *io, 1U, 0U), static_cast<std::uint64_t>(3 * kSecond));
  EXPECT_EQ(Word(recording, *io, 1U, 1U), 1U);
  EXPECT_EQ(Word(recording, *io, 2U, 0U), static_cast<std::uint64_t>(20 * kSecond));
  EXPECT_FALSE(io->ring_wrapped);
  // A sampled section (the arm) keeps no row before the window.
  const auto arm = Arm(trace, "/arm/fjt", 1U);
  Feed(trace, arm, 30, 45);
  trace.Trigger(SignalTrigger::kOperatorMark, 44 * kSecond);
  out.clear();
  trace.Collect(47 * kSecond, false, out);
  ASSERT_EQ(out.size(), 1U);
  EXPECT_EQ(Word(out.front(), *BlockNamed(out.front(), "/arm/fjt"), 0U, 0U),
            static_cast<std::uint64_t>(34 * kSecond));
}
TEST(SignalRecorderTest, ASaveNeverDropsSamplesOfAConcurrentProducer) {
  SignalRecorder trace;
  const auto arm = Arm(trace, "/arm/fjt", 1U);
  std::atomic<bool> stop{false};
  std::atomic<std::uint64_t> stamp{0};
  std::thread producer([&] {
    ExecutionControllerSampleDTO sample;
    sample.binding_epoch = ExecutionBindingEpoch(1U);
    sample.reference_positions_rad = {1.0};
    while (!stop.load()) {
      sample.local_receipt_stamp_ns = static_cast<TimePoint>(stamp.fetch_add(1U));
      trace.Sample(*arm, sample);
    }
  });
  for (int i = 0; i < 60; ++i) {
    const auto now = static_cast<TimePoint>(stamp.load());
    trace.Trigger(SignalTrigger::kOperatorMark, now);
    std::vector<SignalRecording> out;
    trace.Collect(now + 3 * kSecond, false, out);
    ASSERT_EQ(out.size(), 1U);
    ASSERT_TRUE(trace.Snapshot(ApplicationStartId{1U}, SignalRecorder::kMaximumTraceBytes).ok());
  }
  stop = true;
  producer.join();
  const auto result = trace.Snapshot(ApplicationStartId{1U}, SignalRecorder::kMaximumTraceBytes);
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(Member(Member(result.value(), "coverage"), "capture_failures").as_number(), 0.0);
}
TEST(SignalRecorderTest, TheRecordPathNeitherAllocatesNorFrees) {
  SignalRecorder trace;
  const auto left = Arm(trace, "/left_arm_controller/follow_joint_trajectory", 7U);
  const auto right = Arm(trace, "/right_arm_controller/follow_joint_trajectory", 7U);
  const auto gripper = trace.ConfigureGripper("gripper", 20.0);
  const auto bank = trace.ConfigureIo("bank", Names(8U), 8U * 50.0, 0U);
  ExecutionControllerSampleDTO sample;
  sample.binding_epoch = ExecutionBindingEpoch(1U);
  sample.reference_positions_rad = Joints(7U, 0.1);
  sample.reference_velocities_rad_s = Joints(7U, 0.2);
  sample.reference_accelerations_rad_s2 = Joints(7U, 0.3);
  sample.command_positions_rad = Joints(7U, 0.4);
  sample.command_velocities_rad_s = Joints(7U, 0.5);
  sample.measured_positions_rad = Joints(7U, 0.6);
  sample.measured_velocities_rad_s = Joints(7U, 0.7);
  sample.error_positions_rad = Joints(7U, 0.8);
  const std::string reason(SignalRecorder::kReasonBytes, 'r');
  // Ring wrap of every ring, every producer and the triggers inside the
  // counted window.
  const auto calls = HeapCallsDuring([&] {
    for (std::size_t i = 0; i < 2U * kArmRows + 300U; ++i) {
      sample.local_receipt_stamp_ns = static_cast<TimePoint>(i);
      sample.applied_factor = static_cast<double>((i / 2U) % 2U);
      trace.Sample(*(i % 2U == 0U ? left : right), sample);
      if (i % 3U == 0U)
        trace.PublishedScale(*left, ExecutionBindingEpoch(1U), static_cast<TimePoint>(i), 0.5);
      trace.GripperState(*gripper, static_cast<TimePoint>(i), static_cast<double>(i % 7U), 1.0, i % 3U);
      trace.IoChange(*bank, static_cast<TimePoint>(i), static_cast<std::uint32_t>(i % 8U), i);
      if (i % 5U == 0U)
        trace.RecordStop(*left, SignalStopKind::kReplace, Key(1U, static_cast<std::uint32_t>(i + 1U)),
                         static_cast<TimePoint>(i));
      if (i % 7U == 0U)
        trace.Trigger(SignalTrigger::kOperatorMark, static_cast<TimePoint>(i), 1U, 2U, 3U, reason);
    }
  });
  EXPECT_EQ(calls, 0U);
  const auto result = trace.Snapshot(ApplicationStartId{1U}, SignalRecorder::kMaximumTraceBytes);
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  const auto &coverage = Member(result.value(), "coverage");
  EXPECT_GT(Member(coverage, "dropped_samples").as_number(), 0.0);
  EXPECT_EQ(Member(coverage, "capture_failures").as_number(), 0.0);
}
} // namespace
} // namespace manyforge::ros2_control_execution
