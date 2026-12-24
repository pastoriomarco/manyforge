#include "cycle_rig_support.hpp"
#include "manyforge_program_engine/request_keys.hpp"

namespace manyforge::program_engine::test {
namespace {

const std::string kResetKey = "40000000000000040000000000000009";

// KEEP-AS-REFERENCE test_production_ports.py::test_pending_first_stop_with_no_local_tasks_cannot_report_settlement
// Wait for the host's settlement even with no local operation, and leave
// the start and release paths closed while the first Stop is unanswered.
TEST(ProgramScopePortReference, AFirstStopWithNoOperationStillNeedsSettlement) {
  CycleRig rig;
  rig.Start();
  rig.Post(2U, "reset_cycle", {}, kResetKey);
  ASSERT_EQ(rig.Sent("stop_program_run").size(), 1U);
  EXPECT_TRUE(rig.Sent("submit").empty());
  EXPECT_EQ(rig.owner.state(), CycleState::kResetting);
  EXPECT_TRUE(rig.Sent("close_run").empty());
  EXPECT_TRUE(rig.Sent("cell_admission_release").empty());

  rig.Post(3U, "start_run", CycleRig::StartMembers(), "k-start-after-stop");
  ASSERT_FALSE(rig.replies.refused.empty());
  EXPECT_EQ(rig.replies.refused.back().first, 3U);
  EXPECT_EQ(rig.owner.state(), CycleState::kResetting);
  EXPECT_TRUE(rig.Sent("close_run").empty());

  rig.ProgramEnd();
  rig.AnswerReleases();
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.Sent("stop_program_run").size(), 1U);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_terminal_reset_stop_reuses_identical_native_payload
// Reset still sends the exact containment Stop after a claimed run reached
// terminal. An earlier terminal status is not the Reset's containment.
TEST(ProgramScopePortReference, TerminalResetSendsTheExactContainmentStop) {
  CycleRig rig;
  rig.Start();
  rig.ProgramEnd();
  ASSERT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  rig.Post(2U, "reset_cycle", {}, kResetKey);

  const auto stops = rig.Sent("stop_program_run");
  ASSERT_EQ(stops.size(), 1U);
  const auto part = WithKeyPart(kResetKey, 1U);
  ASSERT_TRUE(part.has_value());
  const Object expected{
      {"request_context", CanonicalValue(Object{{"request_key", Text(*part)},
                                                {"source_label", Text("manyforge_behavior")}})},
      {"program_run_id", IntegerValue(1)}};
  EXPECT_EQ(Member(stops.front()->members, "request"), CanonicalValue(expected));
  EXPECT_TRUE(rig.Sent("close_run").empty());
}

// KEEP-AS-REFERENCE test_production_ports.py::test_program_scope_reset_releases_terminal_residency_once
// Explicit Reset retires the retained stopped operation at its exact
// revision, whether Reset itself first stopped the run or it had ended.
TEST(ProgramScopePortReference, ResetReleasesTheExactTerminalOperationOnce) {
  for (const bool reset_stops_run : {false, true}) {
    SCOPED_TRACE(reset_stops_run);
    CycleRig rig;
    rig.engine.leaves.scripts["a"] = Waits(LeafScript::Kind::kWaitRequest);
    rig.Start();
    const auto *motion = rig.Last("clear_outside_change");
    ASSERT_NE(motion, nullptr);
    const auto request_id = motion->request_id;
    if (reset_stops_run)
      rig.Post(2U, "reset_cycle", {}, kResetKey);

    // The request's refusal, then its F4 (the link rules refuse an F4 of an
    // open request before its `accepted`, event_loop.cpp Admit; before S9b:
    // F4 first).
    rig.engine.Answer(request_id, false);
    rig.engine.Settle();
    rig.PostFact("operation_assessment", {{"request_id", IntegerValue(static_cast<std::int64_t>(request_id))}},
                 {{"operation_id", IntegerValue(77)},
                  {"operation", CanonicalValue(Object{{"operation_id", IntegerValue(77)},
                                                       {"operation_revision", IntegerValue(4)},
                                                       {"state", Text("stopped")}})},
                  {"resident", CanonicalValue(true)}});
    rig.ProgramEnd();
    if (!reset_stops_run)
      rig.Post(2U, "reset_cycle", {}, kResetKey);

    // Maintainer decision 2026-11-27: the host's `close_run` retires the run's
    // terminal operations with the runner's exact key and answers after their
    // retirement (Bench.CloseRunWaitsForKernelRetirementOnItsOwnLine,
    // Bench.ARefusedRetirementLeavesTheRunOpenForReset). At the engine
    // boundary: the Reset sends no operation reset of its own, and releases
    // the claim only after the host's `close_run` answer.
    EXPECT_TRUE(rig.Sent("reset").empty());
    EXPECT_TRUE(rig.Sent("release_halt").empty());
    // The containment Stop of the Reset is answered first (DX-4290).
    if (rig.Last("stop_program_run") != nullptr)
      rig.AnswerHost("stop_program_run", {});
    ASSERT_NE(rig.Last("close_run"), nullptr);
    EXPECT_EQ(rig.Last("cell_admission_release"), nullptr);
    rig.AnswerReleases();
    EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
    EXPECT_TRUE(rig.Sent("reset").empty());
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test
