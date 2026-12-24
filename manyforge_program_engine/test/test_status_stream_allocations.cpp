// OD-470 (g), (m), (w), (bn) 140; policy rule 9 (C2, C14): P2's publication
// points allocate nothing after a run's opening. The stream reserves its
// buffers at a run's opening, sized from that run's image (with no run yet,
// for the cycle alone); counting starts right after the snapshot (no
// warm-up) and covers progress, status changes (Halt, Execute after Halt), an
// offer shown and withdrawn, an audit append, a look-ahead change, a run's
// end and closing and a new run's opening. A point whose delta opens a run is
// run-open work, counted apart (its tables and its reservation). The global
// operator new is replaced in this binary and counted on the test's thread
// around Prepare and Encode only; the owners' reactions are the run's
// (test_run_allocations.cpp). The reservation itself is proportional to the
// Program and small for the examples (StatusStreamReserve).

// The replaced global operator new and delete pair malloc with free; GCC's
// pairing check, inlined into the standard allocators of this translation
// unit, takes the replaced pair for a mismatch (-Wmismatched-new-delete).
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"

#include "cycle_rig_support.hpp"
#include "real_producer_fixtures.hpp"

#include "manyforge_link_schema/link_catalog.generated.hpp"
#include "manyforge_link_schema/p2_generated.h"
#include "manyforge_program_engine/status_stream.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <utility>

namespace {

std::atomic<std::size_t> g_allocations{0U};
thread_local bool g_counting = false;

}  // namespace

void *operator new(const std::size_t size) {
  if (g_counting)
    g_allocations.fetch_add(1U, std::memory_order_relaxed);
  if (void *block = std::malloc(size == 0U ? 1U : size))
    return block;
  throw std::bad_alloc();
}
void *operator new[](const std::size_t size) { return operator new(size); }
// Out of line (as test_run_allocations.cpp): inlined into a caller, GCC
// pairs the free with the caller's new (-Wmismatched-new-delete).
[[gnu::noinline]] void operator delete(void *block) noexcept { std::free(block); }
[[gnu::noinline]] void operator delete[](void *block) noexcept { std::free(block); }
[[gnu::noinline]] void operator delete(void *block, std::size_t) noexcept { std::free(block); }
[[gnu::noinline]] void operator delete[](void *block, std::size_t) noexcept { std::free(block); }
// The nothrow forms too: the library takes its temporary buffers with them, and a
// block must be freed by the allocator that gave it.
[[gnu::noinline]] void *operator new(const std::size_t size, const std::nothrow_t &) noexcept {
  try {
    return operator new(size);
  } catch (const std::bad_alloc &) {
    return nullptr;
  }
}
[[gnu::noinline]] void *operator new[](const std::size_t size, const std::nothrow_t &tag) noexcept {
  return operator new(size, tag);
}
[[gnu::noinline]] void operator delete(void *block, const std::nothrow_t &) noexcept { operator delete(block); }
[[gnu::noinline]] void operator delete[](void *block, const std::nothrow_t &) noexcept { operator delete(block); }

namespace manyforge::program_engine::test {
namespace {

namespace lk = ::manyforge::link;

/// Small: under half of the one P2 frame bound the stream reserved 18 times
/// over before OD-470 (bn) 140 (two encoders, 14 sections, 2 key texts).
constexpr std::size_t kSmall = lk::catalog::kP2FrameRequestBytes / 2U;

/// A Program's counts as the examples have them: `nodes` nodes, `leaves`
/// of them leaves, 20-byte ids, two robots and two groups, a look-ahead
/// entry per leaf.
[[nodiscard]] StatusStreamCounts Shape(const std::size_t nodes, const std::size_t leaves) {
  StatusStreamCounts c;
  c.nodes = nodes;
  c.leaves = leaves;
  c.node_id_bytes = 20U * nodes;
  c.longest_node_id = 20U;
  c.robots = 2U;
  c.groups = 2U;
  c.look_ahead_entries = leaves;
  c.look_ahead_bytes = 80U * leaves;
  c.capture_bytes = 500U + 215U * nodes;
  c.selection_bytes = 1000U;
  c.hold_group_bytes = 17U * leaves;
  return c;
}

// OD-470 (bn) 140: the reservation is sized from the Program: it grows with
// its nodes, by the same bytes per node once the 32 shown waits are full,
// and stays small for the shipped examples (the largest: 35 nodes, 27
// leaves).
TEST(StatusStreamReservation, IsProportionalToTheProgramAndSmallForTheExamples) {
  const StatusStreamReservation idle = StatusStreamReserve(std::nullopt);
  const StatusStreamReservation example = StatusStreamReserve(Shape(35U, 27U));
  const StatusStreamReservation large = StatusStreamReserve(Shape(202U, 170U));
  EXPECT_LT(idle.total(), example.total());
  EXPECT_LT(example.total(), large.total());
  EXPECT_LT(example.total(), kSmall);
  RecordProperty("idle_bytes", std::to_string(idle.total()));
  RecordProperty("example_bytes", std::to_string(example.total()));
  RecordProperty("nodes_202_bytes", std::to_string(large.total()));
  const StatusStreamReservation r1 = StatusStreamReserve(Shape(64U, 48U));
  const StatusStreamReservation r2 = StatusStreamReserve(Shape(128U, 96U));
  const StatusStreamReservation r3 = StatusStreamReserve(Shape(192U, 144U));
  EXPECT_GT(r2.frame, r1.frame);
  EXPECT_EQ(r3.frame - r2.frame, r2.frame - r1.frame);
  EXPECT_EQ(r3.sections - r2.sections, r2.sections - r1.sections);
  EXPECT_EQ(r3.views - r2.views, r2.views - r1.views);
  EXPECT_EQ(r3.outcome_keys - r2.outcome_keys, r2.outcome_keys - r1.outcome_keys);
}

/// A complete `manyforge.program_run_capture.v3` (as test_status_stream.cpp).
[[nodiscard]] Object Capture(const bool intervention) {
  const Object recovery{{"allow_intervention", CanonicalValue(intervention)}, {"max_retries", IntegerValue(0)}};
  const Object policy{{"instance_id", Text("a")},
                      {"operator_stop_policy", Text("hold")},
                      {"recovery_policy", CanonicalValue(recovery)}};
  const Object owner{{"application_start_id", Text("0123456789abcdef")}, {"role", Text("program_runner")}};
  return {{"schema_version", Text("manyforge.program_run_capture.v3")},
          {"program_run_id", IntegerValue(1)},
          {"applied_record_digest", Text("sha256:applied")},
          {"scenario_id", Text("s")},
          {"source_document_digest", Text("sha256:doc")},
          {"program_revision", Text("p1")},
          {"program_binding_id", Text("binding")},
          {"retained_bundle_id", Text("bundle")},
          {"graph_revision", Text("graph")},
          {"node_environment_digest", Text("sha256:environment")},
          {"node_policies", CanonicalValue(CanonicalValue::Array{CanonicalValue(policy)})},
          {"node_policy_digest", Text("sha256:policies")},
          {"owner_identities", CanonicalValue(CanonicalValue::Array{CanonicalValue(owner)})}};
}

void WithClock(CycleRig &rig) {
  auto utc = std::make_shared<std::int64_t>(1'700'000'000'000'000'000);
  rig.starter.utc = [utc] { return *utc += 1; };
}

/// The host's F3 for run 1: the same hold revision, frozen `halt` or `none`
/// (its settled F3, the producer's fixture, held by no rule and after no Stop).
void Freeze(CycleRig &rig, const std::string &frozen) {
  const CanonicalValue none(CanonicalValue::Array{});
  rig.PostFact("run_scope", {{"program_run_id", IntegerValue(1)}},
               test_fixtures::L1FixtureValue(
                   "run_scope_settled",
                   {{"scope", CanonicalValue(Object{{"program_run_id", IntegerValue(1)},
                                                    {"hold_revision", IntegerValue(2)},
                                                    {"held_node_indices", none},
                                                    {"ready_node_indices", none},
                                                    {"program_held_nodes", none},
                                                    {"stopped_by", CanonicalValue()},
                                                    {"rule_id", CanonicalValue()}})},
                    {"program_run_hold", CanonicalValue(Object{{"program_run_id", IntegerValue(1)},
                                                               {"hold_revision", IntegerValue(2)},
                                                               {"frozen", Text(frozen)}})},
                    {"last_stop_event_id", CanonicalValue()},
                    {"stop_progress_sequence", IntegerValue(0)}}));
}

/// What the counted deltas carried.
struct Covered {
  int opened{0};
  int closed{0};
  bool progress{false};
  bool status{false};
  bool offer_shown{false};
  bool offer_withdrawn{false};
  bool audit{false};
  bool look_ahead{false};
  bool run_end{false};
};

/// The publication points of one P2 connection, counted from right after
/// its snapshot; a point whose delta opens a run is counted apart.
class Points {
 public:
  explicit Points(CycleRig &rig) : rig_(rig) { snapshot_ok = !stream_.Snapshot(rig_.owner).empty(); }

  /// One publication point: what differs is prepared and encoded; only
  /// Prepare and Encode are counted.
  void Point() {
    const std::size_t before = g_allocations.load();
    g_counting = true;
    std::span<const std::uint8_t> bytes;
    if (stream_.Prepare(rig_.owner).has_value())
      bytes = stream_.Encode();
    g_counting = false;
    const std::size_t made = g_allocations.load() - before;
    const lk::P2Delta *delta = bytes.empty() ? nullptr : lk::GetP2Frame(bytes.data())->message_as_delta();
    if (delta == nullptr) {
      allocations += made;
      return;
    }
    ++sent;
    if (delta->run_as_opened() != nullptr) {
      ++covered.opened;
      opening_allocations += made;
      return;
    }
    allocations += made;
    covered.closed += delta->run_as_closed() != nullptr ? 1 : 0;
    covered.progress = covered.progress || delta->event_class() == lk::P2EventClass::node_progress;
    if (const auto *changes = delta->run_as_changed()) {
      covered.status = covered.status || changes->scalars() != nullptr || changes->node_statuses() != nullptr;
      covered.look_ahead = covered.look_ahead || changes->look_ahead() != nullptr;
      covered.audit = covered.audit || (changes->audit_appended() != nullptr && changes->audit_appended()->size() != 0U);
      if (const auto *outcome = changes->outcome())
        covered.run_end = covered.run_end || outcome->run_end_type() != lk::P2RunEnd::NONE;
      if (const auto *offers = changes->offers())
        (offers->recovery_offer() != nullptr ? covered.offer_shown : covered.offer_withdrawn) = true;
    }
  }

  [[nodiscard]] const StatusStreamReservation &reserved() const { return stream_.reserved(); }

  bool snapshot_ok{false};
  /// Every counted point's but the openings'.
  std::size_t allocations{0U};
  /// The points whose delta opened a run (its tables).
  std::size_t opening_allocations{0U};
  std::size_t sent{0U};
  Covered covered;

 private:
  CycleRig &rig_;
  StatusStream stream_;
};

/// A run start (R13) with a point after each of its steps; `claim`: the
/// host's claim receipt.
void StartRun(CycleRig &rig, Points &points, const std::uint64_t reply, const std::string &key,
              const std::int64_t claim_generation) {
  // The real producer's start (P1 fixture) of the rig's Applied record.
  rig.Post(reply, "start_run",
           test_fixtures::P1FixtureMembers(
               "start_run", test_fixtures::Overlaid(CycleRig::StartMembers(), {{"request_key", Text(key)}})),
           key);
  points.Point();
  rig.AnswerSelection();
  rig.AnswerManager(CycleRig::Environment());
  rig.AnswerManager({{"read", Text("run_readiness")},
                     {"value", CanonicalValue(Object{{"can_execute", CanonicalValue(true)}})}});
  rig.AnswerHost("targets", CycleRig::Targets(true));
  points.Point();
  rig.AnswerHost("cell_admission_acquire",
                 {{"claim", CanonicalValue(Object{{"claim_generation", IntegerValue(claim_generation)},
                                                  {"acquired_admission_generation", IntegerValue(36 + claim_generation)},
                                                  {"intent", rig.IntentSent()}})}});
  points.Point();
  rig.AnswerManager(CycleRig::Applied());
  rig.AnswerHost("open_run", {});
  points.Point();
}

/// A Reset of the running cycle, its run's end and closing, a point after
/// each step.
void ResetCycle(CycleRig &rig, Points &points, const std::uint64_t reply) {
  const std::string key = "k-reset-" + std::to_string(reply);
  rig.Post(reply, "reset_cycle", test_fixtures::ResetCycleMembers(key), key);
  points.Point();
  rig.ProgramEnd();
  points.Point();
  rig.AnswerReleases();
  points.Point();
}

// A running run from its start: wait progress, a Halt and the Execute after
// it, the Reset (an audit event, the run's end and closing), then a second
// run's opening and its progress.
TEST(StatusStreamAllocations, ARunningRunsPublicationPointsAllocateNothingAfterTheLinkOpened_C2) {
  CycleRig rig;
  rig.starter.capture = Capture(false);
  // Each run's leaf attempt as the run gave it (with its image index, by
  // which the run owner finds the node, C6).
  std::optional<NodeAttempt> attempt;
  LeafScript script = Waits(LeafScript::Kind::kWaitCommand);
  script.on_enter = [&attempt](const NodeAttempt &entered) { attempt = entered; };
  rig.engine.leaves.scripts["a"] = script;
  WithClock(rig);
  Points points(rig);
  ASSERT_TRUE(points.snapshot_ok);
  const std::size_t idle = StatusStreamReserve(std::nullopt).total();
  EXPECT_EQ(points.reserved().total(), idle) << "with no run yet, the cycle alone";
  points.Point();
  StartRun(rig, points, 1U, "k-start", 5);
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  RunOwner *owner = rig.owner.run_owner();
  ASSERT_NE(owner, nullptr);
  // OD-470 (bn) 140: sized from the run at its opening, small for a
  // one-leaf Program.
  const StatusStreamReservation run = points.reserved();
  EXPECT_GT(run.total(), idle);
  EXPECT_LT(run.total(), kSmall);
  std::int64_t value = 0;
  const auto observe = [&] {
    ASSERT_TRUE(attempt.has_value());
    owner->Observed(*attempt, WaitObservation{.kind = WaitObservation::Kind::kKey,
                                              .key = "count",
                                              .value = IntegerValue(++value),
                                              .component_id = std::nullopt,
                                              .operation = {}});
    rig.engine.Settle();
    points.Point();
  };
  const auto round = [&] {
    observe();
    Freeze(rig, "halt");
    points.Point();
    Freeze(rig, "none");
    points.Point();
    observe();
  };
  for (int i = 0; i < 100; ++i) {
    round();
    for (int j = 0; j < 5; ++j)
      observe();
  }
  ASSERT_EQ(owner->state(), RunState::kRunning);
  ResetCycle(rig, points, 2U);
  ASSERT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(points.reserved().total(), run.total()) << "a run's close keeps its reservation";
  StartRun(rig, points, 3U, "k-start-2", 6);
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  owner = rig.owner.run_owner();
  ASSERT_NE(owner, nullptr);
  for (int j = 0; j < 20; ++j)
    observe();
  // A command refused while the run runs: its ended row carries the refusal
  // whole (P2CommandEnd.error), copied into the frame without allocating.
  for (std::uint64_t reply = 4U; reply < 4U + kMaximumEndedCommandRows + 2U; ++reply) {
    rig.Post(reply, "start_run", CycleRig::StartMembers(), "k-start-refused-" + std::to_string(reply));
    points.Point();
  }
  EXPECT_GE(points.sent, 200U) << "the counted points sent too few deltas to cover the sections";
  EXPECT_GE(points.covered.opened, 2) << "both runs' openings";
  EXPECT_GE(points.covered.closed, 1);
  EXPECT_TRUE(points.covered.progress);
  EXPECT_TRUE(points.covered.status);
  EXPECT_TRUE(points.covered.audit);
  EXPECT_TRUE(points.covered.run_end);
  EXPECT_EQ(points.allocations, 0U);
  RecordProperty("run_opening_allocations", std::to_string(points.opening_allocations));
}

// A failure hold's offer shown (intervention_required): points with nothing
// changed, a Halt and its Execute (scalars, outcome with the hold's failure,
// selections, the offer set read at every point); then the Reset withdraws
// the offer and ends the run.
TEST(StatusStreamAllocations, PublicationPointsWithAnOfferAllocateNothingAfterTheLinkOpened_C2) {
  CycleRig rig;
  rig.starter.capture = Capture(true);
  rig.starter.policy = RecoveryPolicy::kPauseForOperator;
  rig.starter.groups = {{"a", {"arm"}}};
  LeafScript script;
  script.kind = LeafScript::Kind::kWaitRequest;
  rig.engine.leaves.scripts["a"] = script;
  WithClock(rig);
  Points points(rig);
  ASSERT_TRUE(points.snapshot_ok);
  StartRun(rig, points, 1U, "k-start", 5);
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  ASSERT_NE(rig.Last("clear_outside_change"), nullptr);
  rig.FailOperations({rig.Last("clear_outside_change")->request_id});
  points.Point();
  RunOwner &owner = *rig.owner.run_owner();
  ASSERT_EQ(owner.state(), RunState::kInterventionRequired);
  EXPECT_TRUE(Member(FrameOf(rig.owner), "recovery_offer").is_object()) << "the offer is not shown";
  const auto round = [&] {
    points.Point();
    Freeze(rig, "halt");
    points.Point();
    Freeze(rig, "none");
    points.Point();
    points.Point();
  };
  for (int i = 0; i < 100; ++i)
    round();
  ASSERT_EQ(owner.state(), RunState::kInterventionRequired);
  ResetCycle(rig, points, 2U);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_GE(points.sent, 200U) << "the counted points sent too few deltas to cover the sections";
  EXPECT_TRUE(points.covered.offer_shown);
  EXPECT_TRUE(points.covered.offer_withdrawn);
  EXPECT_TRUE(points.covered.run_end);
  EXPECT_EQ(points.allocations, 0U);
  RecordProperty("run_opening_allocations", std::to_string(points.opening_allocations));
}

// A motion leaf of a captured Program (its look-ahead shown while it
// executes): its start, its look-ahead withdrawn when the Reset ends it.
TEST(StatusStreamAllocations, ALookAheadChangeAllocatesNothingAfterTheLinkOpened_C2) {
  CycleRig rig;
  rig.starter.capture = Capture(false);
  rig.starter.motion_targets = {{"a", {"ur5_robot", "arm"}}};
  rig.starter.target_bindings = {CanonicalValue(Object{
      {"target", CanonicalValue(Object{{"component_id", Text("ur5_robot")}, {"command_target_id", Text("arm")}})}})};
  LeafScript script;
  script.kind = LeafScript::Kind::kWaitRequest;
  rig.engine.leaves.scripts["a"] = script;
  WithClock(rig);
  Points points(rig);
  ASSERT_TRUE(points.snapshot_ok);
  StartRun(rig, points, 1U, "k-start", 5);
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  for (int i = 0; i < 10; ++i)
    points.Point();
  ResetCycle(rig, points, 2U);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_TRUE(points.covered.look_ahead) << "no delta carried a look-ahead change";
  EXPECT_EQ(points.allocations, 0U);
  RecordProperty("run_opening_allocations", std::to_string(points.opening_allocations));
}

}  // namespace
}  // namespace manyforge::program_engine::test
