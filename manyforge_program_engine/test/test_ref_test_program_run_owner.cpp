// S2.8: reference tests of manyforge_behavior/tests/test_program_run_owner.py
// ported on the engine's run owner (S2.4), with S2.4's rig (two motion nodes
// in groups arm and tools). Expected results kept; the runner's tick, reads
// and sender drop (S2.8 step 2). A test whose expectation does not hold by
// reading says so in S2.8-COVERAGE.md ("Fails by reading").

#include "owner_rig_support.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <string>

namespace manyforge::program_engine::test {
namespace {

/// The runtime controls' group rows: group id → state.
[[nodiscard]] std::map<std::string, std::string> GroupStates(const OwnerRig &rig) {
  std::map<std::string, std::string> states;
  const Object controls = rig.owner->RuntimeControlsObject();
  for (const auto &group : Member(Member(controls, "execution_selections").as_object(), "groups").as_array()) {
    const Object &row = group.as_object();
    states[Member(row, "group_id").as_string()] = Member(row, "state").as_string();
  }
  return states;
}

void HaltFact(OwnerRig &rig, const std::uint64_t revision, Object hold) {
  PostFact(rig.engine, "run_scope", {{"program_run_id", IntegerValue(7)}},
                      {{"scope", Obj({{"hold_revision", IntegerValue(static_cast<std::int64_t>(revision))},
                                      {"held_node_indices", Arr({IntegerValue(0), IntegerValue(1)})},
                                      {"stopping_node_indices", CanonicalValue(CanonicalValue::Array{})},
                                      {"faulted_node_indices", CanonicalValue(CanonicalValue::Array{})},
                                      {"ready_node_indices", CanonicalValue(CanonicalValue::Array{})}})},
                       {"program_run_hold", CanonicalValue(std::move(hold))}});
  rig.engine.Settle();
}

const std::set<std::string> kBoth{"arm_move", "tool_move"};

// KEEP-AS-REFERENCE test_a_freeze_moves_an_active_run_to_halting_without_a_kernel_call:
// a Halt fact moves the running run to halting and freezes its tree; the
// run sends nothing for it (the rig is not the Mock lane).
TEST(RunOwnerReference, AFreezeMovesAnActiveRunToHaltingWithoutAKernelCall) {
  OwnerRig rig;
  const std::size_t sent = rig.engine.host.sent.size();
  const std::uint64_t before = rig.owner->revision();
  rig.Scope(kBoth, kBoth, 2U, "halt");
  EXPECT_EQ(rig.owner->state(), RunState::kHalting);
  EXPECT_GT(rig.owner->revision(), before);
  EXPECT_TRUE(rig.run->halted());
  EXPECT_EQ(rig.engine.host.sent.size(), sent);
}

// KEEP-AS-REFERENCE test_a_halting_run_is_halted_once_its_scope_settles:
// halting while a node is stopping, halted once none is; a further Halt fact
// on the halted run changes nothing and sends no Stop or release.
TEST(RunOwnerReference, AHaltingRunIsHaltedOnceItsScopeSettles) {
  OwnerRig rig;
  rig.Scope(kBoth, kBoth, 2U, "halt");
  ASSERT_EQ(rig.owner->state(), RunState::kHalting);
  rig.Scope(kBoth, {}, 2U, "halt");
  EXPECT_EQ(rig.owner->state(), RunState::kHalted);
  rig.Scope(kBoth, {}, 3U, "halt");
  EXPECT_EQ(rig.owner->state(), RunState::kHalted);
  EXPECT_TRUE(rig.Sent("stop_program_selection").empty());
  EXPECT_TRUE(rig.Sent("release_program_selection").empty());
  EXPECT_TRUE(rig.Sent("release_halt").empty());
}

// KEEP-AS-REFERENCE test_a_halting_run_with_a_faulted_node_is_halted_once_none_is_stopping.
TEST(RunOwnerReference, AHaltingRunWithAFaultedNodeIsHaltedOnceNoneIsStopping) {
  OwnerRig rig;
  rig.Scope(kBoth, kBoth, 2U, "halt", {"arm_move"});
  ASSERT_EQ(rig.owner->state(), RunState::kHalting);
  rig.Scope(kBoth, {}, 2U, "halt", {"arm_move"});
  EXPECT_EQ(rig.owner->state(), RunState::kHalted);
  const std::uint64_t halted = rig.owner->revision();
  rig.Scope(kBoth, {}, 2U, "halt", {"arm_move"});
  EXPECT_EQ(rig.owner->revision(), halted);
}

// KEEP-AS-REFERENCE test_a_halt_with_a_faulted_stop_shows_the_fault: the
// groups holding the faulted node show the fault.
TEST(RunOwnerReference, AHaltWithAFaultedStopShowsTheFault) {
  OwnerRig rig;
  rig.Scope(kBoth, {}, 2U, "halt", {"arm_move"});
  const auto states = GroupStates(rig);
  EXPECT_EQ(states.at("all"), "faulted");
  EXPECT_EQ(states.at("arm"), "faulted");
}

// KEEP-AS-REFERENCE test_a_released_freeze_returns_a_halting_or_halted_run_to_running
// (both parameters): the host released the freeze; the run is running again
// at a higher revision, its tree no longer frozen, and it sent no release.
TEST(RunOwnerReference, AReleasedFreezeReturnsAHaltingOrHaltedRunToRunning) {
  for (const bool settled : {true, false}) {
    OwnerRig rig;
    rig.Scope(kBoth, settled ? std::set<std::string>{} : kBoth, 2U, "halt");
    ASSERT_EQ(rig.owner->state(), settled ? RunState::kHalted : RunState::kHalting);
    const std::uint64_t halted = rig.owner->revision();
    rig.Scope({}, {}, 3U, "none");
    EXPECT_EQ(rig.owner->state(), RunState::kRunning) << settled;
    EXPECT_GT(rig.owner->revision(), halted);
    EXPECT_FALSE(rig.run->halted());
    EXPECT_TRUE(rig.Sent("release_halt").empty());
  }
}

// KEEP-AS-REFERENCE test_a_halt_without_a_freezing_kind_publishes_no_cause:
// no cause without a kind; the kind arriving with the same freeze is
// published at the next run revision.
TEST(RunOwnerReference, AHaltWithoutAFreezingKindPublishesNoCause) {
  OwnerRig rig;
  HaltFact(rig, 2U, {{"frozen", Text("halt")}});
  ASSERT_EQ(rig.owner->state(), RunState::kHalted);
  EXPECT_TRUE(Member(rig.owner->StatusObject(), "halt").is_null());
  const double halting = Member(rig.owner->StatusObject(), "run_revision").as_number();
  HaltFact(rig, 2U, {{"frozen", Text("halt")},
                     {"frozen_kind", Text("halt")},
                     {"frozen_source_label", Text("operator.halt")}});
  const Object named = rig.owner->StatusObject();
  EXPECT_EQ(Member(named, "run_revision").as_number(), halting + 1.0);
  EXPECT_EQ(Member(named, "halt"), Obj({{"kind", Text("halt")}, {"source_label", Text("operator.halt")}}));
}

// KEEP-AS-REFERENCE test_facts_change_nothing_while_the_run_is_ending
// (frozen none and halt): once a Program Stop ends the run, later hold facts
// change neither its state nor its revision.
TEST(RunOwnerReference, FactsChangeNothingWhileTheRunIsEnding) {
  for (const std::string frozen : {"none", "halt"}) {
    OwnerRig rig;
    rig.Scope(kBoth, kBoth, 2U, "program_end");
    ASSERT_EQ(rig.owner->state(), RunState::kStopping);
    const std::uint64_t stopping = rig.owner->revision();
    rig.Scope(kBoth, kBoth, 3U, frozen);
    EXPECT_EQ(rig.owner->state(), RunState::kStopping) << frozen;
    EXPECT_EQ(rig.owner->revision(), stopping) << frozen;
  }
}

// CHANGED-BY D4
// KEEP-AS-REFERENCE test_program_stop_of_a_halted_run_interrupts_its_wait:
// a Program Stop of a halted run ends it stopped, its running nodes
// interrupted.
TEST(RunOwnerReference, AProgramStopOfAHaltedRunInterruptsItsRunningNodes) {
  OwnerRig rig;
  rig.Scope(kBoth, {}, 2U, "halt");
  ASSERT_EQ(rig.owner->state(), RunState::kHalted);
  rig.Scope(kBoth, {}, 3U, "program_end");
  for (const auto *cancel : rig.Sent("cancel"))
    rig.Result(cancel->request_id, {{"outcome", Text("cancelling")}});
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("interrupted")}});
  rig.SettleInterrupted("arm_move");
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("interrupted")}});
  rig.SettleInterrupted("tool_move");
  ASSERT_EQ(rig.owner->state(), RunState::kStopped);
  const Object status = rig.owner->StatusObject();
  EXPECT_EQ(Member(Member(status, "node_statuses").as_object(), "arm_move"), Text("interrupted"));
  EXPECT_EQ(Member(Member(status, "node_statuses").as_object(), "tool_move"), Text("interrupted"));
}

// KEEP-AS-REFERENCE test_halt_freezes_program_time_and_execute_continues_the_same_attempt:
// Execute after a Halt continues the same attempts (never interrupted, no new
// submit); the run then completes.
TEST(RunOwnerReference, ExecuteAfterAHaltContinuesTheSameAttempts) {
  OwnerRig rig;
  rig.Scope(kBoth, {}, 2U, "halt");
  ASSERT_EQ(rig.owner->state(), RunState::kHalted);
  rig.Command(1U, "resume_halt", {{"expected_hold_revision", IntegerValue(2)}});
  ASSERT_EQ(rig.Sent("release_halt").size(), 1U);
  rig.Scope({}, {}, 3U, "none");
  ASSERT_EQ(rig.owner->state(), RunState::kRunning);
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "running");
  EXPECT_EQ(rig.Submits("arm_move"), 1U);
  EXPECT_EQ(rig.Submits("tool_move"), 1U);
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("succeeded")}});
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
  EXPECT_EQ(rig.owner->state(), RunState::kSucceeded);
}

// KEEP-AS-REFERENCE test_the_run_end_says_why_the_run_ended: no end while
// running; a failure reaching the root ends the run `failed`, naming the
// node and its error (the run's reason code); a succeeded root is
// `completed`.
TEST(RunOwnerReference, TheRunEndSaysWhyTheRunEnded) {
  {
    OwnerRig rig;
    EXPECT_TRUE(Member(rig.owner->StatusObject(), "run_end").is_null());
    rig.Result(rig.Submit("arm_move"), {{"outcome", Text("succeeded")}});
    rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
    ASSERT_EQ(rig.owner->state(), RunState::kFailed);
    const Object status = rig.owner->StatusObject();
    const Object &end = Member(status, "run_end").as_object();
    EXPECT_EQ(Member(end, "end_reason"), Text("failed"));
    const Object &details = Member(end, "details").as_object();
    EXPECT_EQ(Member(details, "node_instance_id"), Text("tool_move"));
    // OD-520 (4): the end's error is the run's own (no `reason_code` beside it).
    EXPECT_EQ(Member(status, "reason_code"), CanonicalValue());
    EXPECT_EQ(Member(Member(details, "error").as_object(), "code"),
              Member(Member(status, "error").as_object(), "code"));
  }
  {
    OwnerRig rig;
    rig.Result(rig.Submit("arm_move"), {{"outcome", Text("succeeded")}});
    rig.Result(rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
    ASSERT_EQ(rig.owner->state(), RunState::kSucceeded);
    EXPECT_EQ(Member(rig.owner->StatusObject(), "run_end"),
              Obj({{"end_reason", Text("completed")}, {"details", Obj({})}}));
  }
}

// KEEP-AS-REFERENCE test_groups_stopped_by_a_failure_hold_show_held: the
// groups a failure pause stopped are held in the runtime controls.
TEST(RunOwnerReference, GroupsStoppedByAFailureHoldShowHeld) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
  ASSERT_EQ(rig.Sent("stop_program_selection").size(), 1U);
  rig.Scope(kBoth, {}, 2U);
  // OD-447: the sibling motion's Stop ends its operation; it is stopping
  // until its stopped operation is reported.
  auto states = GroupStates(rig);
  EXPECT_EQ(states.at("all"), "stopping");
  EXPECT_EQ(states.at("arm"), "stopping");
  EXPECT_EQ(states.at("tools"), "held");
  rig.Assessment(rig.Submit("arm_move"), "stopped", "ordinary_operator_stop");
  states = GroupStates(rig);
  EXPECT_EQ(states.at("all"), "held");
  EXPECT_EQ(states.at("arm"), "held");
  EXPECT_EQ(states.at("tools"), "held");
}

}  // namespace
}  // namespace manyforge::program_engine::test

// --- Second pass (S2.8): the rig's History sink, Mock lane and failure pause. ---

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] const CanonicalValue &AttemptField(const CanonicalValue &attempt, const char *name) {
  static const CanonicalValue kNull;
  const CanonicalValue *found = attempt.find_object_member(name);
  return found != nullptr ? *found : kNull;
}

/// The History attempts of `node`, in the order written.
[[nodiscard]] std::vector<CanonicalValue> AttemptsOf(const OwnerRig &rig, const std::string &node) {
  std::vector<CanonicalValue> found;
  for (const auto &attempt : rig.records.attempts)
    if (AttemptField(attempt, "node_instance_id") == Text(node))
      found.push_back(attempt);
  return found;
}

[[nodiscard]] Object ResumeOffer(const RecoveryOffer &offer, const std::string &action) {
  return {{"request_key", Text("0123456789abcdef0123456789abcdef")},
          {"source_label", Text("operator_ui")},
          {"offer_id", Text(offer.offer_id)},
          {"offer_revision", IntegerValue(static_cast<std::int64_t>(offer.offer_revision))},
          {"action_id", Text(action)},
          {"reason", CanonicalValue()}};
}

[[nodiscard]] std::vector<bool> MockPauses(const OwnerRig &rig) {
  std::vector<bool> paused;
  for (const auto *request : rig.Sent("set_mock_io_run_paused"))
    paused.push_back(Member(Member(request->members, "request").as_object(), "paused").as_bool());
  return paused;
}

// KEEP-AS-REFERENCE test_a_halt_shows_its_groups_stopping_then_held: halting
// is `stopping`, halted is `held` for every node, in the runtime controls;
// Run and Stop are unavailable, with the run not running as the reason.
// (The reference's last step, never-started nodes shown ready after Execute,
// has no counterpart here: the rig's nodes are started.)
TEST(RunOwnerReference, AHaltShowsItsGroupsStoppingThenHeld) {
  OwnerRig rig;
  rig.Scope(kBoth, kBoth, 2U, "halt");
  ASSERT_EQ(rig.owner->state(), RunState::kHalting);
  for (const auto &[group, state] : GroupStates(rig))
    EXPECT_EQ(state, "stopping") << group;
  rig.Scope(kBoth, {}, 2U, "halt");
  ASSERT_EQ(rig.owner->state(), RunState::kHalted);
  for (const auto &[group, state] : GroupStates(rig))
    EXPECT_EQ(state, "held") << group;
  const Object controls = rig.owner->RuntimeControlsObject();
  for (const auto &group : Member(Member(controls, "execution_selections").as_object(), "groups").as_array()) {
    const Object &row = group.as_object();
    EXPECT_EQ(Member(row, "held_node_count"), Member(row, "node_count"));
    EXPECT_TRUE(Member(row, "ordinary_held_node_count").is_null());
    EXPECT_EQ(Member(row, "start_allowed"), CanonicalValue(false));
    EXPECT_EQ(Member(row, "stop_allowed"), CanonicalValue(false));
    EXPECT_EQ(Member(row, "start_unavailable_reason"), Text("program_run_not_running"));
  }
}

// KEEP-AS-REFERENCE test_a_newer_freeze_of_a_halted_run_raises_its_run_revision:
// the same facts again change nothing; a newer Halt (a new hold revision)
// raises the run revision by one; Execute then runs again.
TEST(RunOwnerReference, ANewerFreezeOfAHaltedRunRaisesItsRunRevision) {
  OwnerRig rig;
  rig.Scope(kBoth, {}, 2U, "halt");
  ASSERT_EQ(rig.owner->state(), RunState::kHalted);
  const std::uint64_t halted = rig.owner->revision();
  rig.Scope(kBoth, {}, 2U, "halt");
  EXPECT_EQ(rig.owner->revision(), halted);
  rig.Scope(kBoth, {}, 3U, "halt");
  EXPECT_EQ(rig.owner->state(), RunState::kHalted);
  EXPECT_EQ(rig.owner->revision(), halted + 1U);
  rig.Command(1U, "resume_halt", {{"expected_hold_revision", IntegerValue(3)}});
  ASSERT_EQ(rig.Sent("release_halt").size(), 1U);
  rig.Scope({}, {}, 4U, "none");
  EXPECT_EQ(rig.owner->state(), RunState::kRunning);
}

// KEEP-AS-REFERENCE test_a_run_without_a_mock_port_runs_through_halt_resume_and_stop:
// off the Mock lane no Mock pause is ever sent.
TEST(RunOwnerReference, ARunWithoutAMockPortRunsThroughHaltResumeAndStop) {
  OwnerRig rig;
  rig.Scope(kBoth, {}, 2U, "halt");
  ASSERT_EQ(rig.owner->state(), RunState::kHalted);
  rig.Command(1U, "resume_halt", {{"expected_hold_revision", IntegerValue(2)}});
  rig.Scope({}, {}, 3U, "none");
  ASSERT_EQ(rig.owner->state(), RunState::kRunning);
  rig.Scope({}, {}, 4U, "program_end");
  EXPECT_TRUE(rig.Sent("set_mock_io_run_paused").empty());
}

// KEEP-AS-REFERENCE test_mock_run_pause_follows_run_start_halt_and_resume_but_not_teardown:
// on the Mock lane the Halt pauses the Mock run and Execute resumes it; the
// teardown of a Program Stop sends no pause state. The run's first Mock
// START sends the current state first (paused false), as the reference's
// initial record precedes the first START.
TEST(RunOwnerReference, MockRunPauseFollowsHaltAndResumeButNotTeardown) {
  OwnerRigOptions options;
  options.mock_lane = true;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  rig.Scope(kBoth, {}, 2U, "halt");
  rig.AnswerMockPauses();  // OD-497 (29c): the Halt's pause goes at the first's answer
  EXPECT_EQ(MockPauses(rig), (std::vector<bool>{false, true}));
  rig.Command(1U, "resume_halt", {{"expected_hold_revision", IntegerValue(2)}});
  rig.Scope({}, {}, 3U, "none");
  rig.AnswerMockPauses();
  EXPECT_EQ(MockPauses(rig), (std::vector<bool>{false, true, false}));
  rig.Scope({}, {}, 4U, "program_end");
  for (const auto *cancel : rig.Sent("cancel"))
    rig.Result(cancel->request_id, {{"outcome", Text("cancelling")}});
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("interrupted")}});
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("interrupted")}});
  EXPECT_EQ(MockPauses(rig).size(), 3U);
}

// KEEP-AS-REFERENCE test_a_failure_pause_freezes_program_time_until_it_is_resolved:
// the failure pause makes the tree dormant and freezes Program time; its
// Retry resolves it and the clock runs again.
TEST(RunOwnerReference, AFailurePauseFreezesProgramTimeUntilItIsResolved) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
  ASSERT_EQ(rig.owner->state(), RunState::kInterventionRequired);
  EXPECT_TRUE(rig.run->program_clock().frozen());
  rig.Scope(kBoth, {}, 3U);
  for (const auto *stop : rig.Sent("stop_program_selection"))
    rig.engine.Answer(stop->request_id);
  rig.engine.Settle();
  rig.Command(1U, "apply_recovery_action", ResumeOffer(rig.owner->Offers()[0], "retry_runtime_step"));
  for (const auto *check : rig.Sent("check_program_node_motion_attention"))
    rig.engine.Answer(check->request_id);
  rig.engine.Settle();
  EXPECT_FALSE(rig.run->program_clock().frozen());
}

// CHANGED-BY D4
// S2.8 step 1, History (runner program_runtime.py `_NodeAttemptHistory`): an
// attempt a Stop holds has no History row while it is held; the Program
// Stop closes it once, `interrupted` with `program_node_interrupted`, at the
// hold's end (the runner's `_close` stamps the row when it writes it; its
// attempt runs through the hold).
TEST(RunOwnerReference, AHeldAttemptEndedByAProgramStopIsRecordedOnceInterrupted) {
  OwnerRigOptions options;
  options.history = true;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  rig.OperatorStop({"arm_move"}, 2U);
  EXPECT_TRUE(AttemptsOf(rig, "arm_move").empty());
  rig.engine.clock.Advance(5 * kSecond);
  const Nanoseconds hold_end = rig.engine.clock.Now();
  rig.Scope({"arm_move"}, {}, 2U, "program_end");
  for (const auto *cancel : rig.Sent("cancel"))
    rig.Result(cancel->request_id, {{"outcome", Text("cancelling")}});
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("interrupted")}});
  rig.SettleInterrupted("tool_move");
  ASSERT_EQ(rig.owner->state(), RunState::kStopped);
  const auto arm = AttemptsOf(rig, "arm_move");
  ASSERT_EQ(arm.size(), 1U);
  EXPECT_EQ(AttemptField(arm[0], "outcome"), Text("interrupted"));
  EXPECT_EQ(AttemptField(AttemptField(arm[0], "error"), "code"), Text("program_node_interrupted"));
  EXPECT_EQ(AttemptField(arm[0], "finished_at_ns"), Text(std::to_string(hold_end)));
}

// S2.8 step 1, History: a held attempt closed by Resume (the node's next
// attempt) is `stopped` with no error, as the runner's `begin` closes it.
TEST(RunOwnerReference, AHeldAttemptEndedByResumeIsRecordedStopped) {
  OwnerRigOptions options;
  options.history = true;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  rig.OperatorStop({"arm_move"}, 2U);
  rig.Command(1U, "resume_motion",
              {{"group_id", Text("arm")},
               {"expected_hold_revision", IntegerValue(2)},
               {"request_key", Text("0123456789abcdef0123456789abcd06")}});
  rig.AnswerAttention();
  for (const auto *release : rig.Sent("release_program_selection"))
    rig.engine.Answer(release->request_id);
  rig.engine.Settle();
  rig.Scope({}, {}, 3U);
  ASSERT_EQ(rig.Submits("arm_move"), 2U);
  const auto arm = AttemptsOf(rig, "arm_move");
  ASSERT_EQ(arm.size(), 1U);
  EXPECT_EQ(AttemptField(arm[0], "outcome"), Text("stopped"));
  EXPECT_TRUE(AttemptField(arm[0], "error").is_null());
}

}  // namespace
}  // namespace manyforge::program_engine::test

namespace manyforge::program_engine::test {
namespace {

// S2.7 (production_ports.py `record_run_paused`): on the Mock lane nothing is
// sent before the run's first Mock START; a run whose moves author no Mock
// rows halts and resumes without a Mock pause.
TEST(RunOwnerMockPause, AHaltBeforeAnyMockStartSendsNoPause) {
  OwnerRigOptions options;
  options.mock_lane = true;
  options.mock_rows = false;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  rig.Scope(kBoth, {}, 2U, "halt");
  ASSERT_EQ(rig.owner->state(), RunState::kHalted);
  rig.Command(1U, "resume_halt", {{"expected_hold_revision", IntegerValue(2)}});
  rig.Scope({}, {}, 3U, "none");
  EXPECT_TRUE(rig.Sent("set_mock_io_run_paused").empty());
}

// runtime.py `_program_node_admission_evidence`: a scene node's transaction
// names the running run's claim; without a claim there is none.
TEST(RunOwnerEvidence, ASceneNodesEvidenceNamesTheRunsClaim) {
  OwnerRigOptions options;
  options.claim_generation = 9U;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  const NodeAttempt attempt{7U, "arm_move", 4U};
  const auto evidence = rig.owner->ProgramNodeEvidence(attempt, "scene.transaction");
  ASSERT_TRUE(evidence.has_value());
  EXPECT_EQ(*evidence, (Object{{"program_run_id", IntegerValue(7)},
                               {"parent_program_cycle_claim_generation", IntegerValue(9)},
                               {"node_instance_id", Text("arm_move")},
                               {"node_attempt_id", IntegerValue(4)},
                               {"owner_api", Text("scene.transaction")}}));
  OwnerRig unclaimed;
  EXPECT_FALSE(unclaimed.owner->ProgramNodeEvidence(attempt, "scene.transaction").has_value());
}

}  // namespace
}  // namespace manyforge::program_engine::test

// --- Fifth pass (S2.8): the composite tree (Sequence, Fallback, a motion in
// no named group), the Program's own Stop (F6a), the failure holds' releases. ---

namespace manyforge::program_engine::test {
namespace {

/// F4 of a decided Stop (the terminal cleanup ended): runtime.py's
/// `retry_ready`, `stop_certified`, eligible to close.
/// Answers every operation close sent so far (accepted).
void AnswerCloses(OwnerRig &rig) {
  for (const auto *close : rig.Sent("apply_operation_recovery"))
    rig.Result(close->request_id, {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
}

void Decided(OwnerRig &rig, const std::uint64_t request, const std::string &recovery_class,
             const bool pending = false) {
  Object participant{{"state", Text("stopped")},
                     {"resources", CanonicalValue(CanonicalValue::Array{Text("arm")})}};
  if (!pending)
    participant.emplace_back("terminal_fact", Obj({{"kind", Text("preempted_by_addressed_stop")}, {"effect", Text("effect_settled")}}));
  rig.Accept(request);  // the Kernel's order: accepted before the operation's facts
  PostFact(rig.engine,
      "operation_assessment", {{"request_id", IntegerValue(static_cast<std::int64_t>(request))}},
      {{"operation", Obj({{"state", Text("stopped")},
                          {"stop_event_id", IntegerValue(1)},
                          {"operation_id", IntegerValue(static_cast<std::int64_t>(request))},
                          {"operation_revision", IntegerValue(2)},
                          {"participants", CanonicalValue(CanonicalValue::Array{CanonicalValue(std::move(participant))})}})},
       {"operation_id", IntegerValue(static_cast<std::int64_t>(request))},
       {"recovery_assessment",
        Obj({{"recovery_class", Text(recovery_class)},
             {"status", Text(pending ? "waiting" : "retry_ready")},
             {"reason_code", Text(pending ? "terminal_cleanup_pending" : "stop_certified")},
             {"execution_state", Text("Stopped")}, {"stop_event_id", IntegerValue(1)},
             {"eligible_close", CanonicalValue(!pending)},
             {"assessment_revision", IntegerValue(pending ? 1 : 2)}})},
       {"recovery_participants", CanonicalValue(CanonicalValue::Array{})},
       {"resident", CanonicalValue(true)}});  // the Kernel still holds the operation
  rig.engine.Settle();
}

/// The submit's result of an operation the Program's interrupt rule stopped.
[[nodiscard]] Object InterruptedBy(const std::string &code) {
  return {{"outcome", Text("interrupted")},
          {"terminal_error", Obj({{"code", Text(code)}, {"details", Obj({})}})}};
}

[[nodiscard]] OwnerRigOptions TreeOf(const OwnerRigOptions::Tree tree) {
  OwnerRigOptions options;
  options.tree = tree;
  return options;
}

void EndTheOtherMotion(OwnerRig &rig, const std::string &node) {
  for (const auto *cancel : rig.Sent("cancel"))
    rig.Result(cancel->request_id, {{"outcome", Text("cancelling")}});
  rig.Result(rig.Submit(node), {{"outcome", Text("interrupted")}});
  rig.SettleInterrupted(node);
}

[[nodiscard]] CanonicalValue::Array ReleasedGroups(const SentRequest &release) {
  return Member(Member(release.members, "request").as_object(), "group_ids").as_array();
}

// KEEP-AS-REFERENCE test_parallel_stop_records_both_attempts_before_halt_recovery:
// a Halt of a Parallel of two moving motions records both stopped attempts
// once; Execute keeps them stopped (no new start, no recovery); Run of all
// starts both again.
TEST(RunOwnerReference, AParallelHaltRecordsBothAttemptsAndOnlyRunStartsThemAgain) {
  OwnerRig rig;
  rig.Scope(kBoth, kBoth, 2U, "halt");
  ASSERT_EQ(rig.owner->state(), RunState::kHalting);
  for (const auto &node : kBoth)
    rig.Assessment(rig.Submit(node), "stopped", "ordinary_operator_stop");
  for (const auto &node : kBoth)
    rig.Result(rig.Submit(node), {{"outcome", Text("interrupted")}});
  rig.Scope(kBoth, {}, 2U, "halt");
  ASSERT_EQ(rig.owner->state(), RunState::kHalted);
  EXPECT_NE(rig.Hold("arm_move"), nullptr);
  EXPECT_NE(rig.Hold("tool_move"), nullptr);
  rig.Command(1U, "resume_halt", {{"expected_hold_revision", IntegerValue(2)}});
  ASSERT_EQ(rig.Sent("release_halt").size(), 1U);
  rig.Scope(kBoth, {}, 3U, "none");
  // The runner is `running` as Execute returns; its next tick, with the two
  // Stop interventions kept, is `intervention_required`
  // (program_run_owner.py 4288; test_program_run_owner.py
  // `test_halt_then_execute_keeps_motion_stopped_until_resume` accepts
  // either). The engine's state follows the F3 that released the Halt.
  EXPECT_TRUE(rig.owner->state() == RunState::kRunning || rig.owner->state() == RunState::kInterventionRequired);
  EXPECT_EQ(rig.Submits("arm_move"), 1U);
  EXPECT_EQ(rig.Submits("tool_move"), 1U);
  EXPECT_NE(rig.Hold("arm_move"), nullptr);
  EXPECT_NE(rig.Hold("tool_move"), nullptr);
  rig.Command(2U, "resume_motion",
              {{"group_id", Text("all")},
               {"expected_hold_revision", IntegerValue(3)},
               {"request_key", Text("0123456789abcdef0123456789abcd03")}});
  EXPECT_EQ(rig.Sent("check_program_node_motion_attention").size(), 2U);
  rig.AnswerAttention();
  ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), 2U);
  for (const auto *rec : rig.Sent("apply_operation_recovery"))
    rig.Result(rec->request_id, {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
  ASSERT_EQ(rig.Sent("release_program_selection").size(), 1U);
  rig.engine.Answer(rig.Sent("release_program_selection")[0]->request_id);
  rig.engine.Settle();
  rig.Scope({}, {}, 4U);
  EXPECT_EQ(rig.Submits("arm_move"), 2U);
  EXPECT_EQ(rig.Submits("tool_move"), 2U);
}

// KEEP-AS-REFERENCE test_selected_resume_refreshes_siblings_and_retains_partial_cleanup
// (policy inherit and continue): an operator Stop of both: the settled one
// is held at once, its still-stopping sibling stays running until its own
// stop settles (then held, at a higher run and node-status revision); a
// Resume that fails one of its checks releases nothing and is refused; the
// next Resume releases both once. (The runner's per-task owner recoveries
// are the host's Resume, D17: the engine sends one release after its O5
// checks.)
TEST(RunOwnerReference, ASelectedResumeRefreshesSiblingsAndReleasesOnlyWhenEveryCheckPassed) {
  for (const bool continue_policy : {false, true}) {
    OwnerRigOptions options;
    if (continue_policy)
      options.continue_nodes = {"arm_move", "tool_move"};
    OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
    rig.Scope(kBoth, kBoth, 2U);
    rig.Assessment(rig.Submit("arm_move"), "stopped", "ordinary_operator_stop");
    rig.Result(rig.Submit("arm_move"), {{"outcome", Text("interrupted")}});
    rig.Assessment(rig.Submit("tool_move"), "stopping", "ordinary_operator_stop", true);
    ASSERT_NE(rig.Hold("arm_move"), nullptr) << continue_policy;
    ASSERT_EQ(rig.Hold("tool_move"), nullptr) << continue_policy;
    const std::uint64_t first = rig.owner->revision();
    const double first_nodes = Member(rig.owner->StatusObject(), "node_status_revision").as_number();
    // OD-447: stopping while its Stop ends it; a `continue` node runs on.
    EXPECT_EQ(rig.owner->NodeStatuses().at("tool_move"), continue_policy ? "running" : "stopping")
        << continue_policy;
    rig.Assessment(rig.Submit("tool_move"), "stopped", "ordinary_operator_stop");
    rig.Result(rig.Submit("tool_move"), {{"outcome", Text("interrupted")}});
    rig.Scope(kBoth, {}, 2U);
    EXPECT_GT(rig.owner->revision(), first) << continue_policy;
    EXPECT_EQ(rig.owner->NodeStatuses().at("tool_move"), "held") << continue_policy;
    EXPECT_EQ(Member(rig.owner->StatusObject(), "node_status_revision").as_number(), first_nodes + 1.0)
        << continue_policy;
    EXPECT_NE(rig.Hold("arm_move"), nullptr) << continue_policy;
    EXPECT_NE(rig.Hold("tool_move"), nullptr) << continue_policy;
    rig.Command(1U, "resume_motion",
                {{"group_id", Text("all")},
                 {"expected_hold_revision", IntegerValue(2)},
                 {"request_key", Text("0123456789abcdef0123456789abcd04")}});
    ASSERT_EQ(rig.Sent("check_program_node_motion_attention").size(), 2U) << continue_policy;
    const std::uint64_t first_check = rig.Sent("check_program_node_motion_attention")[0]->request_id;
    const std::uint64_t second_check = rig.Sent("check_program_node_motion_attention")[1]->request_id;
    rig.engine.Answer(first_check);
    rig.engine.Answer(second_check, false);
    rig.engine.Settle();
    ASSERT_TRUE(rig.progress.ended[1U].has_value()) << continue_policy;
    EXPECT_TRUE(rig.Sent("release_program_selection").empty()) << continue_policy;
    rig.answered = {first_check, second_check};
    rig.Command(2U, "resume_motion",
                {{"group_id", Text("all")},
                 {"expected_hold_revision", IntegerValue(2)},
                 {"request_key", Text("0123456789abcdef0123456789abcd05")}});
    rig.AnswerAttention();
    ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), 2U) << continue_policy;
    for (const auto *rec : rig.Sent("apply_operation_recovery"))
      rig.Result(rec->request_id, {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
    ASSERT_EQ(rig.Sent("release_program_selection").size(), 1U) << continue_policy;
    rig.engine.Answer(rig.Sent("release_program_selection")[0]->request_id);
    rig.engine.Settle();
    EXPECT_FALSE(rig.progress.ended[2U].has_value()) << continue_policy;
    rig.Scope({}, {}, 3U);
    EXPECT_EQ(rig.Submits("arm_move"), 2U) << continue_policy;
    EXPECT_EQ(rig.Submits("tool_move"), 2U) << continue_policy;
  }
}

// KEEP-AS-REFERENCE test_f6a_program_requested_stop_fails_into_the_tree_and_closes_after_cleanup
// (its cleanup lengths): the Program's own Stop (class
// `ordinary_program_stop`) is an ordinary node failure, never an operator
// hold: no offer, and the failure reaches the tree with the Stop's typed
// cause. The decided operation is closed and the node ends once the close
// answers (D17: the assessment is pushed, pending then decided).
// CHANGED-BY D4
TEST(RunOwnerReference, TheProgramsOwnStopFailsIntoTheTreeWithItsCause) {
  for (const int cleanup : {0, 1, 3}) {
    OwnerRig rig;
    for (int i = 0; i < cleanup; ++i)
      Decided(rig, rig.Submit("arm_move"), "ordinary_program_stop", true);
    Decided(rig, rig.Submit("arm_move"), "ordinary_program_stop");
    rig.Result(rig.Submit("arm_move"), InterruptedBy("interrupt_fault"));
    AnswerCloses(rig);
    EXPECT_TRUE(rig.owner->Offers().empty()) << cleanup;
    EXPECT_NE(rig.owner->state(), RunState::kInterventionRequired) << cleanup;
    EndTheOtherMotion(rig, "tool_move");
    ASSERT_EQ(rig.owner->state(), RunState::kFailed) << cleanup;
    // OD-520 (4): the failure is the run's `error`; `reason_code` stays null.
    const CanonicalValue::Object status = rig.owner->StatusObject();
    EXPECT_EQ(Member(status, "reason_code"), CanonicalValue()) << cleanup;
    EXPECT_EQ(Member(Member(status, "error").as_object(), "code"), Text("interrupt_fault")) << cleanup;
    EXPECT_EQ(Member(Member(status, "error").as_object(), "producer"), Text(std::string(kEngineProducer))) << cleanup;
  }
}

// Every published error names its producer: a client refuses one without.
TEST(RunOwnerReference, TheEnginesOwnErrorsNameTheEngine) {
  EXPECT_EQ(TypedError::Make(core::error_codes::kProgramTreeFailed).producer(), kEngineProducer);
  EXPECT_EQ(TypedError::Make(core::error_codes::kProgramTreeFailed, std::nullopt, {.producer = "kernel"}).producer(),
            "kernel");
}

// The Stop's facts can arrive before the motion's result: the node is not
// failed until the result says that the Stop did not end it by its own
// condition or for another motion.
TEST(RunOwnerReference, AStopThatIsNotTheOperatorsIsJudgedOnlyWithTheMotionsResult) {
  for (const bool condition : {true, false}) {
    OwnerRig rig;
    Decided(rig, rig.Submit("arm_move"), "ordinary_program_stop");
    EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "running") << condition;
    rig.Result(rig.Submit("arm_move"),
               condition ? CanonicalValue::Object{{"outcome", Text("succeeded")}, {"ended_by", Text("condition")}}
                         : InterruptedBy("interrupt_fault"));
    AnswerCloses(rig);
    EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), condition ? "succeeded" : "failed") << condition;
    // The facts repeated after the result change nothing.
    Decided(rig, rig.Submit("arm_move"), "ordinary_program_stop");
    EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), condition ? "succeeded" : "failed") << condition;
    EXPECT_TRUE(rig.owner->Offers().empty()) << condition;
  }
}

// KEEP-AS-REFERENCE test_f6a_program_requested_stop_runs_the_fallback_recovery_motion:
// Fallback(carry, safe pose): the carry stopped by the Program's own Stop
// fails, the recovery motion on the same robot is started and the run
// succeeds, with no operator hold.
TEST(RunOwnerReference, TheProgramsOwnStopRunsTheFallbackRecoveryMotion) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, TreeOf(OwnerRigOptions::Tree::kFallback));
  ASSERT_EQ(rig.Submits("tool_move"), 0U);
  Decided(rig, rig.Submit("arm_move"), "ordinary_program_stop", true);
  Decided(rig, rig.Submit("arm_move"), "ordinary_program_stop");
  rig.Result(rig.Submit("arm_move"), InterruptedBy("interrupt_fault"));
  ASSERT_EQ(rig.Submits("tool_move"), 0U);  // the stopped carry is closed first
  AnswerCloses(rig);
  ASSERT_EQ(rig.Submits("tool_move"), 1U);
  EXPECT_TRUE(rig.owner->Offers().empty());
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
  EXPECT_EQ(rig.owner->state(), RunState::kSucceeded);
}

// KEEP-AS-REFERENCE test_f6a_program_requested_stop_with_intervention_policy_holds_for_the_operator:
// with the node's pause-for-operator policy the Program's own Stop holds the
// run as a failure hold (not an operator Stop), on the decided assessment,
// with the Stop's cause.
TEST(RunOwnerReference, TheProgramsOwnStopWithAnInterventionPolicyIsAFailureHold) {
  OwnerRigOptions options;
  options.arm_policy = RecoveryPolicy::kPauseForOperator;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  Decided(rig, rig.Submit("arm_move"), "ordinary_program_stop", true);
  Decided(rig, rig.Submit("arm_move"), "ordinary_program_stop");
  rig.Result(rig.Submit("arm_move"), InterruptedBy("interrupt_fault"));
  ASSERT_EQ(rig.owner->state(), RunState::kInterventionRequired);
  const auto offers = rig.owner->Offers();
  ASSERT_EQ(offers.size(), 1U);
  EXPECT_EQ(offers[0].kind, "failure");
  EXPECT_EQ(offers[0].reason_code, "interrupt_fault");
  ASSERT_NE(offers[0].assessment, nullptr);
  EXPECT_EQ(Member(JsonOf(*offers[0].assessment), "status"), Text("retry_ready"));
  EXPECT_EQ(Member(JsonOf(*offers[0].assessment), "eligible_close"), CanonicalValue(true));
  EXPECT_EQ(Member(JsonOf(*offers[0].assessment), "recovery_class"), Text("ordinary_program_stop"));
}

// KEEP-AS-REFERENCE test_f6a_operator_stop_still_holds_on_its_decided_assessment:
// an operator Stop is still an operator hold, recorded once, its offer on
// the decided assessment once the cleanup ended.
TEST(RunOwnerReference, AnOperatorStopStillHoldsOnItsDecidedAssessment) {
  OwnerRig rig;
  rig.Scope({"arm_move"}, {}, 2U);
  Decided(rig, rig.Submit("arm_move"), "ordinary_operator_stop", true);
  Decided(rig, rig.Submit("arm_move"), "ordinary_operator_stop");
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("interrupted")}});
  ASSERT_EQ(rig.owner->state(), RunState::kInterventionRequired);
  ASSERT_NE(rig.Hold("arm_move"), nullptr);
  EXPECT_EQ(rig.Hold("arm_move")->outcome.policy_parameter, std::optional<std::string>("operator_stop_policy"));
  const auto offers = rig.owner->Offers();
  ASSERT_EQ(offers.size(), 1U);
  EXPECT_EQ(offers[0].kind, "operator_stop");
  ASSERT_NE(offers[0].assessment, nullptr);
  EXPECT_EQ(Member(JsonOf(*offers[0].assessment), "status"), Text("retry_ready"));
  EXPECT_EQ(Member(JsonOf(*offers[0].assessment), "recovery_class"), Text("ordinary_operator_stop"));
}

// KEEP-AS-REFERENCE test_own_groups_scope_stops_and_releases_only_the_held_nodes_groups:
// both motions fail, each under `own_groups`: two holds, the pauses stop
// both groups; a Retry of the tool's hold releases only `tools`.
TEST(RunOwnerReference, OwnGroupsScopeStopsAndReleasesOnlyTheHeldNodesGroups) {
  OwnerRigOptions options;
  options.arm_policy = RecoveryPolicy::kPauseForOperator;
  options.arm_stop_scope = std::vector<std::string>{"arm"};
  options.tool_stop_scope = std::vector<std::string>{"tools"};
  OwnerRig rig(RecoveryPolicy::kPauseForOperator, false, {}, false, options);
  rig.FailTogether({"arm_move", "tool_move"});
  ASSERT_EQ(rig.owner->Offers().size(), 2U);
  // OD-502 (61), E12: each refusal is its own frame; the first failure's
  // pause stops `arm`, the later one joins the hold and its Stop names only
  // the group the first did not cover.
  const auto stops = rig.Sent("stop_program_selection");
  ASSERT_EQ(stops.size(), 2U);
  EXPECT_EQ(ReleasedGroups(*stops[0]), (CanonicalValue::Array{Text("arm")}));
  EXPECT_EQ(ReleasedGroups(*stops[1]), (CanonicalValue::Array{Text("tools")}));
  rig.Scope(kBoth, {}, 3U);
  const auto offers = rig.owner->Offers();
  const auto tool = std::find_if(offers.begin(), offers.end(),
                                 [](const RecoveryOffer &offer) { return offer.node_instance_id == "tool_move"; });
  ASSERT_NE(tool, offers.end());
  rig.Command(1U, "apply_recovery_action", ResumeOffer(*tool, "retry_runtime_step"));
  rig.AnswerAttention();
  ASSERT_EQ(rig.Sent("release_program_selection").size(), 1U);
  EXPECT_EQ(ReleasedGroups(*rig.Sent("release_program_selection").back()), (CanonicalValue::Array{Text("tools")}));
}

/// The releases sent after `from`, in order.
[[nodiscard]] std::vector<const SentRequest *> ReleasesAfter(const OwnerRig &rig, const std::size_t from) {
  const auto sent = rig.Sent("release_program_selection");
  return {sent.begin() + static_cast<std::ptrdiff_t>(std::min(from, sent.size())), sent.end()};
}

// KEEP-AS-REFERENCE test_a_hold_in_no_named_group_releases_every_group_no_other_hold_owns
// (re-expressed on the rig's groups `arm` and `tools`; program_run_owner.py
// `_failure_hold_release`): the hold of a motion in no named group alone
// releases `all`; beside the arm's hold of the same turn it releases every
// named group no other hold owns (`tools`), and itself by node.
TEST(RunOwnerReference, AHoldInNoNamedGroupReleasesEveryGroupNoOtherHoldOwns) {
  for (const bool other_hold : {false, true}) {
    OwnerRigOptions options;
    options.free_move = true;
    options.free_policy = RecoveryPolicy::kPauseForOperator;
    if (other_hold)
      options.arm_policy = RecoveryPolicy::kPauseForOperator;
    OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
    rig.FailTogether(other_hold ? std::vector<std::string>{"arm_move", "free_move"}
                                : std::vector<std::string>{"free_move"});
    ASSERT_EQ(rig.owner->Offers().size(), other_hold ? 2U : 1U) << other_hold;
    rig.Scope({"arm_move", "tool_move", "free_move"}, {}, 3U);  // the pauses' Stops hold them
    const auto offers = rig.owner->Offers();
    const auto free = std::find_if(offers.begin(), offers.end(),
                                   [](const RecoveryOffer &offer) { return offer.node_instance_id == "free_move"; });
    ASSERT_NE(free, offers.end()) << other_hold;
    const std::size_t before = rig.Sent("release_program_selection").size();
    rig.Command(1U, "apply_recovery_action", ResumeOffer(*free, "continue_with_failure"));
    auto releases = ReleasesAfter(rig, before);
    ASSERT_EQ(releases.size(), 1U) << other_hold;
    EXPECT_EQ(ReleasedGroups(*releases[0]),
              (other_hold ? CanonicalValue::Array{Text("tools")} : CanonicalValue::Array{Text("all")}))
        << other_hold;
    EXPECT_EQ(Member(releases[0]->members, "expected_hold_revision"), IntegerValue(3)) << other_hold;
    if (other_hold) {
      EXPECT_FALSE(rig.progress.ended.contains(1U));
      rig.Scope({"arm_move", "free_move"}, {}, 4U);
      rig.Result(releases[0]->request_id, {});
      releases = ReleasesAfter(rig, before);
      ASSERT_EQ(releases.size(), 2U);
      const Object &node = Member(releases[1]->members, "request").as_object();
      EXPECT_TRUE(Member(node, "group_ids").as_array().empty());
      EXPECT_EQ(Member(node, "node_instance_id"), Text("free_move"));
      EXPECT_EQ(Member(releases[1]->members, "expected_hold_revision"), IntegerValue(4));
    }
  }
}

// KEEP-AS-REFERENCE test_a_hold_in_no_named_group_releases_only_its_own_node
// (retry and continue): with every named group owned by another hold of the
// same turn (the arm's and the tool's), the hold of the motion in no named
// group releases itself by node, never another hold's group: one release,
// no group, its node instance.
TEST(RunOwnerReference, AHoldInNoNamedGroupReleasesOnlyItsOwnNode) {
  for (const std::string action : {"retry_runtime_step", "continue_with_failure"}) {
    OwnerRigOptions options;
    options.free_move = true;
    options.free_policy = RecoveryPolicy::kPauseForOperator;
    options.arm_policy = RecoveryPolicy::kPauseForOperator;
    OwnerRig rig(RecoveryPolicy::kPauseForOperator, false, {}, false, options);
    rig.FailTogether({"arm_move", "tool_move", "free_move"});
    ASSERT_EQ(rig.owner->Offers().size(), 3U) << action;
    rig.Scope({"arm_move", "tool_move", "free_move"}, {}, 3U);
    const std::size_t releases = rig.Sent("release_program_selection").size();
    const auto offers = rig.owner->Offers();
    const auto free = std::find_if(offers.begin(), offers.end(),
                                   [](const RecoveryOffer &offer) { return offer.node_instance_id == "free_move"; });
    ASSERT_NE(free, offers.end()) << action;
    rig.Command(1U, "apply_recovery_action", ResumeOffer(*free, action));
    rig.AnswerAttention();
    const auto sent = rig.Sent("release_program_selection");
    ASSERT_EQ(sent.size(), releases + 1U) << action;
    const Object &request = Member(sent.back()->members, "request").as_object();
    EXPECT_TRUE(Member(request, "group_ids").as_array().empty()) << action;
    EXPECT_EQ(Member(request, "node_instance_id"), Text("free_move")) << action;
  }
}

// KEEP-AS-REFERENCE test_a_named_group_hold_never_sends_a_node_release: a
// Retry of the arm's hold (beside a hold of the motion in no named group,
// failed in the same turn) releases its group and names no node.
TEST(RunOwnerReference, ANamedGroupHoldNeverSendsANodeRelease) {
  OwnerRigOptions options;
  options.free_move = true;
  options.free_policy = RecoveryPolicy::kPauseForOperator;
  options.arm_policy = RecoveryPolicy::kPauseForOperator;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  rig.FailTogether({"arm_move", "free_move"});
  ASSERT_EQ(rig.owner->Offers().size(), 2U);
  rig.Scope({"arm_move", "tool_move", "free_move"}, {}, 3U);
  const auto offers = rig.owner->Offers();
  const auto arm = std::find_if(offers.begin(), offers.end(),
                                [](const RecoveryOffer &offer) { return offer.node_instance_id == "arm_move"; });
  ASSERT_NE(arm, offers.end());
  const std::size_t before = rig.Sent("release_program_selection").size();
  rig.Command(1U, "apply_recovery_action", ResumeOffer(*arm, "retry_runtime_step"));
  rig.AnswerAttention();
  const auto releases = ReleasesAfter(rig, before);
  ASSERT_EQ(releases.size(), 1U);
  const Object &request = Member(releases[0]->members, "request").as_object();
  EXPECT_EQ(Member(request, "group_ids").as_array(), (CanonicalValue::Array{Text("arm")}));
  EXPECT_EQ(std::count_if(request.begin(), request.end(),
                          [](const auto &member) { return member.first == "node_instance_id"; }),
            0);
}

}  // namespace
}  // namespace manyforge::program_engine::test

// --- Fifth pass (S2.8): failure holds, their offers and releases. ---

namespace manyforge::program_engine::test {
namespace {

/// A recovery action against `offer` at its revision plus `stale`.
[[nodiscard]] Object Press(const RecoveryOffer &offer, const std::string &action, const std::uint64_t stale = 0U) {
  Object members = ResumeOffer(offer, action);
  for (auto &[name, value] : members)
    if (name == "offer_revision")
      value = IntegerValue(static_cast<std::int64_t>(offer.offer_revision + stale));
  return members;
}

/// The action row `action` of the offer's wire form.
[[nodiscard]] Object ActionRow(const RecoveryOffer &offer, const std::string &action) {
  for (const auto &row : Member(offer.wire, "actions").as_array())
    if (Member(row.as_object(), "action_id") == Text(action))
      return row.as_object();
  return {};
}

const CanonicalValue::Array kOwnerActions{Text("acknowledge_and_continue"), Text("retry_motion_from_current_state"),
                                          Text("retry_after_scene_repair")};

// KEEP-AS-REFERENCE test_failed_tree_projects_the_exact_focused_owner_failure:
// a motion whose owner failed fails the run with the owner's exact code and
// (empty) message; the tree's status is failure.
// CHANGED-BY D4
TEST(RunOwnerReference, AFailedTreeProjectsTheExactFocusedOwnerFailure) {
  OwnerRig rig;
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("failed")},
                                      {"terminal_error", Obj({{"code", Text("owner_failed")}, {"details", Obj({})}})}});
  EndTheOtherMotion(rig, "tool_move");
  ASSERT_EQ(rig.owner->state(), RunState::kFailed);
  const Object status = rig.owner->StatusObject();
  EXPECT_EQ(Member(status, "tree_status"), Text("failure"));
  EXPECT_EQ(Member(status, "reason_code"), CanonicalValue());
  EXPECT_EQ(Member(Member(status, "error").as_object(), "code"), Text("owner_failed"));
}

// KEEP-AS-REFERENCE test_failure_pause_stays_dormant_whatever_the_owner_deadline
// (deadlines 0 and 1000 ns): offers do not expire; a dormant failure pause
// stays the same hold (the same offer), the tree enters nothing, whatever
// the owner's observation deadline and however much time passes.
TEST(RunOwnerReference, AFailurePauseStaysDormantWhateverTheOwnerDeadline) {
  std::optional<std::string> first_offer;
  for (const std::int64_t deadline : {0, 1000}) {
    OwnerRig rig(RecoveryPolicy::kPauseForOperator);
    const std::uint64_t submit = rig.Submit("tool_move");
    rig.Accept(submit);  // the Kernel's order: accepted before the operation's facts
    PostFact(rig.engine, "operation_assessment",
                        {{"request_id", IntegerValue(static_cast<std::int64_t>(submit))}},
                        {{"operation", Obj({{"state", Text("failed")},
                                            {"operation_id", IntegerValue(static_cast<std::int64_t>(submit))},
                                            {"operation_revision", IntegerValue(1)}})},
                         {"operation_id", IntegerValue(static_cast<std::int64_t>(submit))},
                         {"recovery_assessment", Obj({{"recovery_class", Text("none")},
                                                      {"status", Text("action_required")},
                                                      {"observed_state_valid_until_ns", IntegerValue(deadline)}})},
                         {"resident", CanonicalValue(true)}});  // the Kernel still holds the operation
    rig.engine.Settle();
    rig.Refuse(submit, "planning_no_feasible_plan");
    ASSERT_EQ(rig.owner->state(), RunState::kInterventionRequired) << deadline;
    const auto offers = rig.owner->Offers();
    ASSERT_EQ(offers.size(), 1U) << deadline;
    ASSERT_NE(offers[0].assessment, nullptr);
    EXPECT_EQ(Member(JsonOf(*offers[0].assessment), "observed_state_valid_until_ns"), IntegerValue(deadline));
    rig.engine.clock.Advance(10 * kSecond);
    rig.engine.Settle();
    EXPECT_EQ(rig.owner->state(), RunState::kInterventionRequired) << deadline;
    EXPECT_EQ(rig.Submits("tool_move"), 1U) << deadline;  // dormant
    EXPECT_FALSE(rig.run->tree_scheduled()) << deadline;
    ASSERT_EQ(rig.owner->Offers().size(), 1U);
    EXPECT_EQ(rig.owner->Offers()[0].offer_id, offers[0].offer_id) << deadline;
    // The deadline is freshness, not the hold's identity.
    if (first_offer.has_value()) {
      EXPECT_EQ(offers[0].offer_id, *first_offer);
    }
    first_offer = offers[0].offer_id;
  }
}

// KEEP-AS-REFERENCE test_failure_retry_recovers_while_held_then_releases_and_restarts:
// an owner Retry is recovered by the owner while the motion stays held;
// only then is the pause's Stop released once, and the node starts afresh.
TEST(RunOwnerReference, AFailureRetryRecoversWhileHeldThenReleasesAndRestarts) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.HoldRecoverableFailure("tool_move", kOwnerActions);
  rig.Scope(kBoth, {}, 3U);
  rig.Command(1U, "apply_recovery_action", Press(rig.owner->Offers()[0], "retry_motion_from_current_state"));
  rig.AnswerAttention();
  ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), 1U);
  EXPECT_TRUE(rig.Sent("release_program_selection").empty());  // still held
  rig.Result(rig.Sent("apply_operation_recovery")[0]->request_id,
             {{"result", Obj({{"accepted", CanonicalValue(true)},
                              {"resulting_assessment", Obj({{"status", Text("retry_ready")}})}})}});
  EXPECT_EQ(rig.Sent("release_program_selection").size(), 1U);
  ASSERT_TRUE(rig.progress.ended.contains(1U));
  EXPECT_FALSE(rig.progress.ended[1U].has_value());
  EXPECT_EQ(rig.owner->state(), RunState::kRunning);
  rig.Scope({}, {}, 4U);
  EXPECT_EQ(rig.Submits("tool_move"), 2U);
}

// KEEP-AS-REFERENCE test_stop_during_failure_retry_wins_and_keeps_motion_held:
// a newer Stop that lands while the Retry's owner recovery is prepared wins:
// the Retry is refused, nothing is released and the run stays held.
TEST(RunOwnerReference, AStopDuringAFailureRetryWinsAndKeepsMotionHeld) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.HoldRecoverableFailure("tool_move", kOwnerActions);
  rig.Scope(kBoth, {}, 3U);
  rig.Command(1U, "apply_recovery_action", Press(rig.owner->Offers()[0], "retry_motion_from_current_state"));
  rig.AnswerAttention();
  ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), 1U);
  rig.Scope(kBoth, {}, 4U);  // a newer Stop
  rig.Result(rig.Sent("apply_operation_recovery")[0]->request_id,
             {{"result", Obj({{"accepted", CanonicalValue(true)},
                              {"resulting_assessment", Obj({{"status", Text("retry_ready")}})}})}});
  ASSERT_TRUE(rig.progress.ended.contains(1U));
  EXPECT_TRUE(rig.progress.ended[1U].has_value());
  EXPECT_TRUE(rig.Sent("release_program_selection").empty());
  EXPECT_EQ(rig.owner->state(), RunState::kInterventionRequired);
  EXPECT_EQ(rig.Submits("tool_move"), 1U);
}

// KEEP-AS-REFERENCE test_rejected_failure_recovery_releases_nothing: the
// owner refuses the Retry's recovery: the action is refused with the
// owner's reason, nothing is released and the hold stays.
TEST(RunOwnerReference, ARejectedFailureRecoveryReleasesNothing) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.HoldRecoverableFailure("tool_move", kOwnerActions);
  rig.Command(1U, "apply_recovery_action", Press(rig.owner->Offers()[0], "retry_motion_from_current_state"));
  rig.AnswerAttention();
  ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), 1U);
  rig.Result(rig.Sent("apply_operation_recovery")[0]->request_id,
             {{"result",
               Obj({{"accepted", CanonicalValue(false)},
                    {"error", Obj({{"code", Text("owner_refused")}, {"details", Obj({})}})}})}});
  ASSERT_TRUE(rig.progress.ended[1U].has_value());
  EXPECT_EQ(rig.progress.ended[1U]->code(), "owner_refused");
  EXPECT_TRUE(rig.Sent("release_program_selection").empty());
  EXPECT_EQ(rig.owner->Offers().size(), 1U);
}

// KEEP-AS-REFERENCE test_unconfirmed_failure_containment_is_visible_and_blocks_retry:
// while the pause's Stop of the other motion is not confirmed, the moving
// recoveries are unavailable (shown with their reason) and a Retry is
// refused; once the Stop is confirmed the Retry is offered again.
TEST(RunOwnerReference, UnconfirmedFailureContainmentIsVisibleAndBlocksRetry) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
  ASSERT_EQ(rig.Sent("stop_program_selection").size(), 1U);  // not answered yet
  const RecoveryOffer offer = rig.owner->Offers().at(0);
  const Object retry = ActionRow(offer, "retry_runtime_step");
  EXPECT_EQ(Member(retry, "enabled"), CanonicalValue(false));
  EXPECT_EQ(Member(retry, "disabled_reason_code"), Text("failure_pause_containment_unconfirmed"));
  rig.Command(1U, "apply_recovery_action", Press(offer, "retry_runtime_step"));
  ASSERT_TRUE(rig.progress.ended[1U].has_value());
  EXPECT_EQ(rig.Submits("tool_move"), 1U);
  ASSERT_FALSE(rig.Sent("stop_program_selection").empty());
  rig.engine.Answer(rig.Sent("stop_program_selection")[0]->request_id);
  rig.engine.Settle();
  rig.Scope(kBoth, {}, 3U);
  EXPECT_EQ(Member(ActionRow(rig.owner->Offers().at(0), "retry_runtime_step"), "enabled"), CanonicalValue(true));
}

// KEEP-AS-REFERENCE test_recovery_preflights_only_its_exact_program_stop
// (with and without the selection Stop): a Resume of the selection Stop
// while its node still stops waits (OD-396: accepted, the visible step)
// and releases once it settled; an operator Stop not held by the selection
// is recovered by its owner action (`replan_from_stopped_state`) and
// releases no selection.
TEST(RunOwnerReference, ARecoveryPreflightsOnlyItsExactProgramStop) {
  {
    OwnerRig rig;
    rig.Scope({"arm_move"}, {"arm_move"}, 2U);
    rig.Assessment(rig.Submit("arm_move"), "stopped", "ordinary_operator_stop");
    rig.Result(rig.Submit("arm_move"), {{"outcome", Text("interrupted")}});
    rig.Command(1U, "resume_motion",
              {{"group_id", Text("arm")},
               {"expected_hold_revision", IntegerValue(2)},
               {"request_key", Text("0123456789abcdef0123456789abcd06")}});
    EXPECT_EQ(rig.progress.steps[1U], (std::vector<std::string>{std::string(kWaitingForStopToSettle)}));
    EXPECT_TRUE(rig.Sent("release_program_selection").empty());
    rig.Scope({"arm_move"}, {}, 2U);
    rig.AnswerAttention();
    ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), 1U);
    rig.Result(rig.Sent("apply_operation_recovery")[0]->request_id,
               {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
    EXPECT_EQ(rig.Sent("release_program_selection").size(), 1U);
  }
  {
    OwnerRig rig;
    const std::uint64_t submit = rig.Submit("arm_move");
    rig.Accept(submit);  // the Kernel's order: accepted before the operation's facts
    PostFact(rig.engine,
        "operation_assessment", {{"request_id", IntegerValue(static_cast<std::int64_t>(submit))}},
        {{"operation", Obj({{"state", Text("stopped")},
                            {"stop_event_id", IntegerValue(3)},
                            {"operation_id", IntegerValue(static_cast<std::int64_t>(submit))},
                            {"operation_revision", IntegerValue(2)},
                            {"participants", Arr({Obj({{"state", Text("stopped")},
                                                       {"resources", Arr({Text("arm")})},
                                                       {"terminal_fact", Obj({{"kind", Text("preempted_by_addressed_stop")},
                                                                              {"effect", Text("effect_settled")}})}})})}})},
         {"operation_id", IntegerValue(static_cast<std::int64_t>(submit))},
         {"recovery_assessment", Obj({{"recovery_class", Text("ordinary_operator_stop")},
                                      {"status", Text("retry_ready")},
                                      {"execution_state", Text("Stopped")}, {"stop_event_id", IntegerValue(3)},
                                      {"assessment_revision", IntegerValue(2)},
                                      {"allowed_actions", Arr({Text("replan_from_stopped_state"), Text("reset_cycle")})}})},
         {"recovery_participants", Arr({})},
         {"resident", CanonicalValue(true)}});  // the Kernel still holds the operation
    rig.engine.Settle();
    rig.Result(submit, {{"outcome", Text("interrupted")}});
    const auto offers = rig.owner->Offers();
    ASSERT_EQ(offers.size(), 1U);
    rig.Command(1U, "apply_recovery_action", Press(offers[0], "replan_from_stopped_state"));
    ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), 1U);
    rig.Result(rig.Sent("apply_operation_recovery")[0]->request_id,
               {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
    ASSERT_TRUE(rig.progress.ended.contains(1U));
    EXPECT_FALSE(rig.progress.ended[1U].has_value());
    EXPECT_TRUE(rig.Sent("release_program_selection").empty());
  }
}

// KEEP-AS-REFERENCE test_initial_motion_run_releases_ready_scope_without_recovery:
// held-ready groups (started held) offer Run and not Stop; Run is the
// selection's start, sent without a recovery or an attention check and
// without entering a node again; once released the group runs, Stop
// offered and Run not.
TEST(RunOwnerReference, AnInitialMotionRunReleasesTheReadyScopeWithoutRecovery) {
  OwnerRig rig;
  PostFact(rig.engine, "run_scope", {{"program_run_id", IntegerValue(7)}},
                      {{"scope", Obj({{"hold_revision", IntegerValue(1)},
                                      {"held_node_indices", Arr({IntegerValue(0), IntegerValue(1)})},
                                      {"stopping_node_indices", Arr({})},
                                      {"faulted_node_indices", Arr({})},
                                      {"ready_node_indices", Arr({IntegerValue(0), IntegerValue(1)})}})},
                       {"program_run_hold", Obj({{"frozen", Text("none")}})}});
  rig.engine.Settle();
  const auto row = [&rig](const std::string &group) {
    const Object controls = rig.owner->RuntimeControlsObject();
    for (const auto &item : Member(Member(controls, "execution_selections").as_object(), "groups").as_array())
      if (Member(item.as_object(), "group_id") == Text(group))
        return item.as_object();
    return Object{};
  };
  EXPECT_EQ(Member(row("arm"), "state"), Text("ready"));
  EXPECT_EQ(Member(row("arm"), "start_allowed"), CanonicalValue(true));
  EXPECT_EQ(Member(row("arm"), "stop_allowed"), CanonicalValue(false));
  EXPECT_EQ(Member(row("arm"), "resume_allowed"), CanonicalValue(true));
  rig.Command(1U, "start_motion", {{"group_id", Text("all")}, {"expected_hold_revision", IntegerValue(1)}});
  EXPECT_TRUE(rig.Sent("check_program_node_motion_attention").empty());
  EXPECT_TRUE(rig.Sent("apply_operation_recovery").empty());
  ASSERT_EQ(rig.Sent("start_program_selection").size(), 1U);
  rig.engine.Answer(rig.Sent("start_program_selection")[0]->request_id);
  rig.engine.Settle();
  rig.Scope({}, {}, 2U);
  EXPECT_EQ(rig.owner->state(), RunState::kRunning);
  EXPECT_EQ(rig.Submits("arm_move"), 1U);
  EXPECT_EQ(Member(row("arm"), "state"), Text("running"));
  EXPECT_EQ(Member(row("arm"), "start_allowed"), CanonicalValue(false));
  EXPECT_EQ(Member(row("arm"), "stop_allowed"), CanonicalValue(true));
}

// KEEP-AS-REFERENCE test_operator_alarm_refusal_keeps_the_kernel_code_and_releases_nothing:
// a Resume's O5 check names the held node, its run and the command's key
// (`program_recovery_control`); the host's operator-alarm refusal keeps its
// code and details and releases nothing; with the alarm gone the Resume
// releases.
TEST(RunOwnerReference, AnOperatorAlarmRefusalKeepsTheKernelCodeAndReleasesNothing) {
  OwnerRig rig;
  rig.OperatorStop({"arm_move"}, 2U);
  const std::string key = "0123456789abcdef0123456789abcd11";
  rig.Command(1U, "resume_motion",
              {{"group_id", Text("arm")}, {"expected_hold_revision", IntegerValue(2)}, {"request_key", Text(key)}});
  ASSERT_EQ(rig.Sent("check_program_node_motion_attention").size(), 1U);
  const SentRequest &check = *rig.Sent("check_program_node_motion_attention")[0];
  const Object &request = Member(check.members, "request").as_object();
  EXPECT_EQ(Member(request, "schema_version"), Text("manyforge.program_node_motion_attention_check.v2"));
  EXPECT_EQ(Member(request, "node_instance_id"), Text("arm_move"));
  EXPECT_EQ(Member(request, "program_run_id"), IntegerValue(7));
  EXPECT_EQ(Member(Member(request, "request_context").as_object(), "request_key"), Text(key));
  EXPECT_EQ(Member(Member(request, "request_context").as_object(), "source_label"), Text("program_recovery_control"));
  // The code's arm is `rule_hold`: the interlock alarms it names, and the
  // kernel's own words as the refusal's external text. The case has no
  // reason (`operator_alarm_interlock_active` is no reason token).
  const Object details{{"interlock_alarms", Arr({Text("c")})}};
  const std::uint64_t check_id = check.request_id;
  Deliver(rig.engine.loop, RefusalFrame(LinkId::kExecutionHost, check_id, "operator_alarm_interlock_active", details,
                                        std::nullopt, "kernel",
                                        "an active operator-alarm condition interlock gates this motion"));
  rig.engine.Settle();
  rig.answered.insert(check_id);
  ASSERT_TRUE(rig.progress.ended[1U].has_value());
  EXPECT_EQ(rig.progress.ended[1U]->code(), "operator_alarm_interlock_active");
  EXPECT_EQ(rig.progress.ended[1U]->details_type(), link::ErrorDetails::rule_hold);
  // As delivered, with the lean cut's total (OD-547 (2)).
  EXPECT_EQ(PresentedDetails(*rig.progress.ended[1U]),
            (Object{{"interlock_alarms", Arr({Text("c")})}, {"interlock_alarms_total", IntegerValue(1)}}));
  ASSERT_NE(rig.progress.ended[1U]->external_text(), nullptr);
  EXPECT_EQ(rig.progress.ended[1U]->external_text()->text()->string_view(),
            "an active operator-alarm condition interlock gates this motion");
  EXPECT_TRUE(rig.Sent("release_program_selection").empty());
  rig.Command(2U, "resume_motion",
              {{"group_id", Text("arm")},
               {"expected_hold_revision", IntegerValue(2)},
               {"request_key", Text("0123456789abcdef0123456789abcd07")}});
  rig.AnswerAttention();
  ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), 1U);
  rig.Result(rig.Sent("apply_operation_recovery")[0]->request_id,
             {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
  EXPECT_EQ(rig.Sent("release_program_selection").size(), 1U);
}

// KEEP-AS-REFERENCE test_selected_resume_keeps_cleanup_once_across_release_failure
// (unchanged reply, new Stop): a release the host answers without moving the
// hold, or refuses because a newer Stop moved it, opens nothing: the node
// is not entered again; a Resume at the stale revision is refused; one at
// the current revision releases, and the node then runs again once. (The
// lost reply is a link loss under D10: a component fault that ends the
// run, OD-405.)
TEST(RunOwnerReference, ASelectedResumeOpensNothingUntilACurrentReleaseIsConfirmed) {
  for (const bool new_stop : {false, true}) {
    OwnerRig rig;
    rig.OperatorStop({"arm_move"}, 2U);
    rig.Command(1U, "resume_motion",
              {{"group_id", Text("arm")},
               {"expected_hold_revision", IntegerValue(2)},
               {"request_key", Text("0123456789abcdef0123456789abcd06")}});
    rig.AnswerAttention();
    ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), 1U) << new_stop;
    rig.Result(rig.Sent("apply_operation_recovery")[0]->request_id,
               {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
    ASSERT_EQ(rig.Sent("release_program_selection").size(), 1U) << new_stop;
    const std::uint64_t release = rig.Sent("release_program_selection")[0]->request_id;
    if (new_stop) {
      rig.Scope({"arm_move"}, {}, 3U);
      rig.Refuse(release, "program_selection_revision_stale");
      ASSERT_TRUE(rig.progress.ended[1U].has_value());
    } else {
      rig.engine.Answer(release);  // answered, the hold unchanged
      rig.engine.Settle();
    }
    EXPECT_EQ(rig.Submits("arm_move"), 1U) << new_stop;
    EXPECT_TRUE(rig.owner->Held(MotionLeaf("arm_move"))) << new_stop;
    // Runner `test_selected_resume_keeps_cleanup_once_across_release_failure`
    // (L3930-3931): accepted cleanup already consumed the intervention even
    // though the release did not complete.
    EXPECT_TRUE(rig.owner->Offers().empty()) << new_stop;
    if (new_stop) {
      rig.Command(2U, "resume_motion",
              {{"group_id", Text("arm")},
               {"expected_hold_revision", IntegerValue(2)},
               {"request_key", Text("0123456789abcdef0123456789abcd07")}});
      ASSERT_TRUE(rig.progress.ended[2U].has_value());
      EXPECT_EQ(rig.progress.ended[2U]->code(), "program_selection_revision_stale");
    }
    const std::int64_t current = new_stop ? 3 : 2;
    rig.Command(3U, "resume_motion",
                {{"group_id", Text("arm")},
                 {"expected_hold_revision", IntegerValue(current)},
                 {"request_key", Text("0123456789abcdef0123456789abcd08")}});
    rig.AnswerAttention();
    // Runner L3956 (`assert len(task.recoveries) == 1`): the consumed cleanup
    // is never repeated on the retry Resume; it goes straight to release.
    EXPECT_EQ(rig.Sent("apply_operation_recovery").size(), 1U) << new_stop;
    const auto releases = rig.Sent("release_program_selection");
    ASSERT_EQ(releases.size(), 2U) << new_stop;
    rig.engine.Answer(releases.back()->request_id);
    rig.engine.Settle();
    rig.Scope({}, {}, static_cast<std::uint64_t>(current) + 1U);
    EXPECT_EQ(rig.Submits("arm_move"), 2U) << new_stop;
  }
}

// KEEP-AS-REFERENCE test_failure_is_not_relabelled_as_stopped_while_kernel_work_settles:
// a tree failure while the other motion's Stop still settles ends the run
// failed with the node's own reason, never stopped. (The runner's stopping
// step while it read the terminal scope is RB-06's scope proof, D17: the
// engine reads nothing at the end.)
// CHANGED-BY D4
TEST(RunOwnerReference, AFailureIsNotRelabelledAsStoppedWhileKernelWorkSettles) {
  OwnerRig rig;
  rig.Scope({"tool_move"}, {"tool_move"}, 2U);
  rig.Refuse(rig.Submit("arm_move"), "planning_no_feasible_plan");
  EndTheOtherMotion(rig, "tool_move");
  ASSERT_EQ(rig.owner->state(), RunState::kFailed);
  // OD-520 (4): a run ended by a node's failure carries that error whole, and
  // `reason_code` only when there is none. The node's own code is the
  // wrapper; the host's refusal is its one-level cause.
  const CanonicalValue::Object status = rig.owner->StatusObject();
  EXPECT_EQ(Member(status, "reason_code"), CanonicalValue());
  const Object &error = Member(status, "error").as_object();
  EXPECT_EQ(Member(error, "code"), Text("owner_request_failed"));
  const Object &cause = Member(error, "cause").as_object();
  EXPECT_EQ(Member(cause, "code"), Text("planning_no_feasible_plan"));
}

// KEEP-AS-REFERENCE test_continue_refused_when_the_held_operation_cannot_close:
// a held operation that is not eligible to close cannot be continued: the
// Continue is refused and nothing is released.
TEST(RunOwnerReference, ContinueIsRefusedWhenTheHeldOperationCannotClose) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.HoldRecoverableFailure("tool_move", kOwnerActions, false);
  const RecoveryOffer offer = rig.owner->Offers().at(0);
  EXPECT_EQ(Member(ActionRow(offer, "continue_with_failure"), "disabled_reason_code"),
            Text("recovery_close_not_eligible"));
  const std::size_t releases = rig.Sent("release_program_selection").size();
  rig.Command(1U, "apply_recovery_action", Press(offer, "continue_with_failure"));
  ASSERT_TRUE(rig.progress.ended[1U].has_value());
  EXPECT_EQ(rig.Sent("release_program_selection").size(), releases);
  EXPECT_EQ(rig.owner->Offers().size(), 1U);
}

// KEEP-AS-REFERENCE test_refused_release_does_not_record_revision: a refused
// selection release and a refused Halt release record nothing: facts at the
// unchanged hold revision still apply (a Halt then halts; the released
// Halt returns the run to running).
TEST(RunOwnerReference, ARefusedReleaseRecordsNoRevision) {
  {
    OwnerRig rig;
    rig.OperatorStop({"arm_move"}, 2U);
    rig.Command(1U, "resume_motion",
              {{"group_id", Text("arm")},
               {"expected_hold_revision", IntegerValue(2)},
               {"request_key", Text("0123456789abcdef0123456789abcd06")}});
    rig.AnswerAttention();
    ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), 1U);
    rig.Result(rig.Sent("apply_operation_recovery")[0]->request_id,
               {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
    ASSERT_EQ(rig.Sent("release_program_selection").size(), 1U);
    rig.Refuse(rig.Sent("release_program_selection")[0]->request_id, "program_selection_operator_attention_required");
    ASSERT_TRUE(rig.progress.ended[1U].has_value());
    rig.Scope(kBoth, kBoth, 2U, "halt");
    EXPECT_EQ(rig.owner->state(), RunState::kHalting);
  }
  {
    OwnerRig rig;
    rig.Scope(kBoth, {}, 2U, "halt");
    ASSERT_EQ(rig.owner->state(), RunState::kHalted);
    rig.Command(1U, "resume_halt", {{"expected_hold_revision", IntegerValue(2)}});
    ASSERT_FALSE(rig.Sent("release_halt").empty());
    rig.Refuse(rig.Sent("release_halt")[0]->request_id, "program_halt_release_stale");
    ASSERT_TRUE(rig.progress.ended[1U].has_value());
    EXPECT_EQ(rig.progress.ended[1U]->code(), "program_halt_release_stale");
    EXPECT_EQ(rig.owner->state(), RunState::kHalted);
    rig.Scope({}, {}, 2U, "none");
    EXPECT_EQ(rig.owner->state(), RunState::kRunning);
  }
}

// KEEP-AS-REFERENCE test_hold_facts_of_earlier_runs_the_owner_no_longer_holds_are_dropped:
// a hold fact of another run changes nothing of this run.
TEST(RunOwnerReference, HoldFactsOfOtherRunsChangeNothing) {
  OwnerRig rig;
  const std::uint64_t before = rig.owner->revision();
  PostFact(rig.engine, "run_scope", {{"program_run_id", IntegerValue(6)}},
                      {{"scope", Obj({{"hold_revision", IntegerValue(1)},
                                      {"held_node_indices", Arr({IntegerValue(0)})},
                                      {"stopping_node_indices", Arr({})},
                                      {"faulted_node_indices", Arr({})},
                                      {"ready_node_indices", Arr({})}})},
                       {"program_run_hold", Obj({{"frozen", Text("halt")}})}});
  rig.engine.Settle();
  EXPECT_EQ(rig.owner->revision(), before);
  EXPECT_EQ(rig.owner->state(), RunState::kRunning);
  EXPECT_FALSE(rig.owner->scope().hold_revision.has_value());
}

// KEEP-AS-REFERENCE test_a_retry_for_a_dormant_failure_hold_is_taken_and_answered:
// a Retry posted to a dormant failure-paused run is taken and answered with
// the same refusal as at once (here: a stale offer).
TEST(RunOwnerReference, ARetryForADormantFailureHoldIsTakenAndAnswered) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
  ASSERT_FALSE(rig.run->tree_scheduled());
  rig.Command(1U, "apply_recovery_action", Press(rig.owner->Offers().at(0), "retry_runtime_step", 99U));
  ASSERT_TRUE(rig.progress.ended.contains(1U));
  ASSERT_TRUE(rig.progress.ended[1U].has_value());
  EXPECT_EQ(rig.progress.ended[1U]->code(), "cycle_recovery_offer_stale");
}

// KEEP-AS-REFERENCE test_a_program_stop_attributes_the_held_group_until_it_is_released:
// a node's own Stop of its group (an operator question holding `arm`) is
// attributed to the Program and that node on the group's row, and only
// there, until the operator's Run releases the group; the node does not
// stop the group again for the same attempt. (The group's
// `motion_group_state` key is the status agent's area.)
TEST(RunOwnerReference, AProgramStopAttributesTheHeldGroupUntilItIsReleased) {
  OwnerRigOptions options;
  options.tool_asks = true;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  const auto stops = rig.Sent("stop_program_selection");
  ASSERT_EQ(stops.size(), 1U);
  EXPECT_EQ(Member(Member(stops[0]->members, "request").as_object(), "stopped_by_node_instance_id"),
            Text("tool_move"));
  // The host's Kernel attributes the held `arm_move` to `tool_move`'s Stop.
  rig.Scope({"arm_move"}, {}, 2U, "none", {}, {{"arm_move", "tool_move"}});
  const auto rows = [&rig] {
    std::map<std::string, Object> by_group;
    const Object controls = rig.owner->RuntimeControlsObject();
    for (const auto &item : Member(Member(controls, "execution_selections").as_object(), "groups").as_array())
      by_group[Member(item.as_object(), "group_id").as_string()] = item.as_object();
    return by_group;
  };
  auto held = rows();
  EXPECT_EQ(Member(held["arm"], "stopped_by"), Text("program"));
  EXPECT_EQ(Member(held["arm"], "stopped_by_node_instance_id"), Text("tool_move"));
  for (const char *other : {"all", "tools"}) {
    EXPECT_TRUE(Member(held[other], "stopped_by").is_null()) << other;
    EXPECT_TRUE(Member(held[other], "stopped_by_node_instance_id").is_null()) << other;
  }
  rig.Command(1U, "resume_motion",
              {{"group_id", Text("arm")},
               {"expected_hold_revision", IntegerValue(2)},
               {"request_key", Text("0123456789abcdef0123456789abcd06")}});
  rig.AnswerAttention();
  for (const auto *release : rig.Sent("release_program_selection"))
    rig.engine.Answer(release->request_id);
  rig.engine.Settle();
  rig.Scope({}, {}, 3U);
  auto released = rows();
  EXPECT_TRUE(Member(released["arm"], "stopped_by").is_null());
  EXPECT_TRUE(Member(released["arm"], "stopped_by_node_instance_id").is_null());
  EXPECT_EQ(rig.Sent("stop_program_selection").size(), 1U);
}

// KEEP-AS-REFERENCE test_failure_release_revision.py::test_acknowledge_closes_no_hold_and_neither_advances_nor_clears:
// an accepted Acknowledge keeps the hold: no failure-hold release, so the
// cycle's revision does not advance and the row stays.
TEST(FailureReleaseRevisionOwnerReference, AcknowledgeClosesNoHoldAndNeitherAdvancesNorClears) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.HoldRecoverableFailure("tool_move", kOwnerActions);
  const std::size_t rows = Member(rig.owner->StatusObject(), "operation_failures").as_array().size();
  rig.Command(1U, "apply_recovery_action", Press(rig.owner->Offers().at(0), "acknowledge_and_continue"));
  ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), 1U);
  rig.Result(rig.Sent("apply_operation_recovery")[0]->request_id,
             {{"result", Obj({{"accepted", CanonicalValue(true)},
                              {"resulting_assessment", Obj({{"status", Text("action_required")}})}})}});
  ASSERT_TRUE(rig.progress.ended.contains(1U));
  EXPECT_FALSE(rig.progress.ended[1U].has_value());
  EXPECT_EQ(rig.sink.failure_releases, 0U);
  EXPECT_EQ(rig.owner->Offers().size(), 1U);
  EXPECT_EQ(Member(rig.owner->StatusObject(), "operation_failures").as_array().size(), rows);
}

// KEEP-AS-REFERENCE test_failure_release_revision.py::test_stale_press_refusal_keeps_the_owner_typed_reason:
// a press against a stale offer is refused with the owner's typed code and
// the current offer; nothing is released.
TEST(FailureReleaseRevisionOwnerReference, AStalePressRefusalKeepsTheOwnerTypedReason) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
  const RecoveryOffer offer = rig.owner->Offers().at(0);
  rig.Command(1U, "apply_recovery_action", Press(offer, "continue_with_failure", 1U));
  ASSERT_TRUE(rig.progress.ended[1U].has_value());
  EXPECT_EQ(rig.progress.ended[1U]->code(), "cycle_recovery_offer_stale");
  EXPECT_EQ(Member(Member(PresentedDetails(*rig.progress.ended[1U]), "recovery_offer").as_object(), "offer_id"),
            Text(offer.offer_id));
  EXPECT_EQ(rig.sink.failure_releases, 0U);
  EXPECT_TRUE(rig.Sent("release_program_selection").empty());
}

}  // namespace
}  // namespace manyforge::program_engine::test

// --- Fifth pass (S2.8): Halt, Program Stop and faulted Stops, one by one. ---

namespace manyforge::program_engine::test {
namespace {

void HeldReady(OwnerRig &rig, const std::int64_t revision, const std::string &frozen = "none") {
  PostFact(rig.engine, "run_scope", {{"program_run_id", IntegerValue(7)}},
                      {{"scope", Obj({{"hold_revision", IntegerValue(revision)},
                                      {"held_node_indices", Arr({IntegerValue(0), IntegerValue(1)})},
                                      {"stopping_node_indices", Arr({})},
                                      {"faulted_node_indices", Arr({})},
                                      {"ready_node_indices", Arr({IntegerValue(0), IntegerValue(1)})}})},
                       {"program_run_hold", Obj({{"frozen", Text(frozen)}})}});
  rig.engine.Settle();
}

[[nodiscard]] Object GroupRow(const OwnerRig &rig, const std::string &group) {
  const Object controls = rig.owner->RuntimeControlsObject();
  for (const auto &item : Member(Member(controls, "execution_selections").as_object(), "groups").as_array())
    if (Member(item.as_object(), "group_id") == Text(group))
      return item.as_object();
  return {};
}

// KEEP-AS-REFERENCE test_authored_pause_requires_intervention_without_redispatch:
// a failure under the node's authored pause requires intervention with the
// failure's reason, an unknown active-operation count, and never sends the
// node again; a Program Stop ends the run stopped with no hold left.
// CHANGED-BY D4
TEST(RunOwnerReference, AnAuthoredPauseRequiresInterventionWithoutRedispatch) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.Result(rig.Submit("tool_move"),
             {{"outcome", Text("failed")},
              {"terminal_error", Obj({{"code", Text("no_feasible_candidate")}, {"details", Obj({})}})}});
  ASSERT_EQ(rig.owner->state(), RunState::kInterventionRequired);
  const Object status = rig.owner->StatusObject();
  EXPECT_TRUE(Member(status, "active_operation_count").is_null());
  EXPECT_EQ(Member(status, "reason_code"), CanonicalValue());
  EXPECT_EQ(Member(Member(status, "error").as_object(), "code"), Text("no_feasible_candidate"));
  rig.engine.Settle();
  EXPECT_EQ(rig.Submits("tool_move"), 1U);
  rig.Scope(kBoth, {}, 2U, "program_end");
  EndTheOtherMotion(rig, "arm_move");
  EXPECT_EQ(rig.owner->state(), RunState::kStopped);
  EXPECT_EQ(rig.Submits("tool_move"), 1U);
  // No hold is offered once the run ended: the offers exist only while the
  // run's cycle runs (runtime.py `_offer_cycle_current`; the cycle owner
  // passes `cycle_running` false for a terminal run).
  EXPECT_TRUE(Member(rig.owner->RuntimeControlsObject(false), "recovery_offers").as_array().empty());
}

// KEEP-AS-REFERENCE test_halt_overtakes_a_held_execute_without_releasing_the_newer_halt:
// an Execute the host refuses because a newer Halt overtook it keeps the
// host's code; nothing is stopped or released, the run stays halted and
// nothing is entered again.
TEST(RunOwnerReference, AHaltOvertakesAHeldExecuteWithoutReleasingTheNewerHalt) {
  OwnerRig rig;
  rig.Scope(kBoth, {}, 2U, "halt");
  ASSERT_EQ(rig.owner->state(), RunState::kHalted);
  rig.Command(1U, "resume_halt", {{"expected_hold_revision", IntegerValue(2)}});
  ASSERT_EQ(rig.Sent("release_halt").size(), 1U);
  rig.Scope(kBoth, {}, 3U, "halt");  // the newer Halt
  rig.Refuse(rig.Sent("release_halt")[0]->request_id, "program_halt_release_stale");
  ASSERT_TRUE(rig.progress.ended[1U].has_value());
  EXPECT_EQ(rig.progress.ended[1U]->code(), "program_halt_release_stale");
  EXPECT_TRUE(rig.Sent("stop_program_selection").empty());
  EXPECT_TRUE(rig.Sent("release_program_selection").empty());
  EXPECT_EQ(rig.owner->state(), RunState::kHalted);
  EXPECT_EQ(rig.Submits("arm_move"), 1U);
}

// KEEP-AS-REFERENCE test_halt_before_run_then_execute_keeps_motion_ready_for_run:
// Execute, Halt, Execute: the tree runs again but never-started motion still
// needs Run (ready, Run offered); Run releases it.
TEST(RunOwnerReference, AHaltBeforeRunThenExecuteKeepsMotionReadyForRun) {
  OwnerRig rig;
  HeldReady(rig, 1);
  HeldReady(rig, 2, "halt");
  ASSERT_EQ(rig.owner->state(), RunState::kHalted);
  rig.Command(1U, "resume_halt", {{"expected_hold_revision", IntegerValue(2)}});
  ASSERT_FALSE(rig.Sent("release_halt").empty());
  rig.engine.Answer(rig.Sent("release_halt")[0]->request_id);
  rig.engine.Settle();
  HeldReady(rig, 3);
  EXPECT_EQ(rig.owner->state(), RunState::kRunning);
  EXPECT_EQ(rig.Submits("arm_move"), 1U);
  const Object arm = GroupRow(rig, "arm");
  EXPECT_EQ(Member(arm, "state"), Text("ready"));
  EXPECT_EQ(Member(arm, "start_allowed"), CanonicalValue(true));
  rig.Command(2U, "start_motion", {{"group_id", Text("arm")}, {"expected_hold_revision", IntegerValue(3)}});
  EXPECT_EQ(rig.Sent("start_program_selection").size(), 1U);
}

// KEEP-AS-REFERENCE test_halt_then_execute_keeps_motion_stopped_until_resume:
// a Halt stops the running motion (no cancel, no Stop of its own): halted
// with no active operation, the stopped attempt recorded; Execute releases
// the Halt once at its revision and the run runs, the motion still held
// (no recovery, not entered again); Resume starts it again.
TEST(RunOwnerReference, AHaltThenExecuteKeepsMotionStoppedUntilResume) {
  OwnerRig rig;
  rig.Scope({"arm_move"}, {"arm_move"}, 2U, "halt");
  rig.Assessment(rig.Submit("arm_move"), "stopped", "ordinary_operator_stop");
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("interrupted")}});
  rig.Scope({"arm_move"}, {}, 2U, "halt");
  ASSERT_EQ(rig.owner->state(), RunState::kHalted);
  EXPECT_TRUE(rig.Sent("cancel").empty());
  EXPECT_TRUE(rig.Sent("stop_program_selection").empty());
  EXPECT_NE(rig.Hold("arm_move"), nullptr);
  rig.Command(1U, "resume_halt", {{"expected_hold_revision", IntegerValue(2)}});
  ASSERT_EQ(rig.Sent("release_halt").size(), 1U);
  EXPECT_EQ(Member(rig.Sent("release_halt")[0]->members, "expected_hold_revision"), IntegerValue(2));
  rig.engine.Answer(rig.Sent("release_halt")[0]->request_id);
  rig.engine.Settle();
  rig.Scope({"arm_move"}, {}, 3U, "none");
  // As the reference after its next tick: running or intervention_required
  // (the Stop intervention is kept; program_run_owner.py 4288).
  EXPECT_TRUE(rig.owner->state() == RunState::kRunning || rig.owner->state() == RunState::kInterventionRequired);
  EXPECT_TRUE(Member(rig.owner->StatusObject(), "active_operation_count").is_null());
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "held");
  EXPECT_EQ(rig.Submits("arm_move"), 1U);
  rig.Command(2U, "resume_motion",
              {{"group_id", Text("arm")},
               {"expected_hold_revision", IntegerValue(3)},
               {"request_key", Text("0123456789abcdef0123456789abcd09")}});
  rig.AnswerAttention();
  ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), 1U);
  rig.Result(rig.Sent("apply_operation_recovery")[0]->request_id,
             {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
  ASSERT_EQ(rig.Sent("release_program_selection").size(), 1U);
  rig.engine.Answer(rig.Sent("release_program_selection")[0]->request_id);
  rig.engine.Settle();
  rig.Scope({}, {}, 4U);
  EXPECT_EQ(rig.Submits("arm_move"), 2U);
}

// KEEP-AS-REFERENCE test_program_stop_refuses_new_work_before_the_runner_records_it:
// once a Program Stop ends the run, new work (a Resume) is refused and
// nothing is entered again.
TEST(RunOwnerReference, AProgramStopRefusesNewWork) {
  OwnerRig rig;
  rig.OperatorStop({"arm_move"}, 2U);
  rig.Scope({"arm_move"}, {}, 3U, "program_end");
  ASSERT_NE(rig.owner->state(), RunState::kRunning);
  const std::size_t submits = rig.Submits("arm_move");
  rig.Command(1U, "resume_motion", {{"group_id", Text("arm")}, {"expected_hold_revision", IntegerValue(3)}});
  ASSERT_TRUE(rig.progress.ended[1U].has_value());
  EXPECT_EQ(rig.Submits("arm_move"), submits);
  EXPECT_TRUE(rig.Sent("release_program_selection").empty());
}

// KEEP-AS-REFERENCE test_execute_after_a_halt_with_a_faulted_node_keeps_the_kernel_refusal:
// Execute of a Halt whose Stop faulted a node is refused with the Kernel's
// code (never an unknown outcome); the run stays halted at its revision,
// with the Stop's failure as its reason, the clock frozen, nothing released.
TEST(RunOwnerReference, ExecuteAfterAHaltWithAFaultedNodeKeepsTheKernelRefusal) {
  OwnerRig rig;
  rig.Scope(kBoth, {}, 2U, "halt", {"arm_move"});
  ASSERT_EQ(rig.owner->state(), RunState::kHalted);
  const std::uint64_t halted = rig.owner->revision();
  rig.Command(1U, "resume_halt", {{"expected_hold_revision", IntegerValue(2)}});
  if (!rig.Sent("release_halt").empty())
    rig.Refuse(rig.Sent("release_halt")[0]->request_id, "program_selection_recovery_required");
  ASSERT_TRUE(rig.progress.ended[1U].has_value());
  EXPECT_EQ(rig.progress.ended[1U]->code(), "program_selection_recovery_required");
  EXPECT_EQ(rig.owner->state(), RunState::kHalted);
  EXPECT_EQ(rig.owner->revision(), halted);
  {
    const CanonicalValue::Object stopped = rig.owner->StatusObject();
    EXPECT_EQ(Member(stopped, "reason_code"), CanonicalValue());
    EXPECT_EQ(Member(Member(stopped, "error").as_object(), "code"), Text("program_run_stop_failed"));
  }
  EXPECT_TRUE(rig.run->program_clock().frozen());
  EXPECT_TRUE(rig.Sent("release_program_selection").empty());
}

// KEEP-AS-REFERENCE test_a_forced_end_with_a_faulted_node_waits_while_a_node_is_stopping:
// a Program Stop that faulted a node stays stopping, with the Stop's
// failure as its reason, while another node still stops; then it is
// stopped with that reason.
// CHANGED-BY D4
TEST(RunOwnerReference, AForcedEndWithAFaultedNodeWaitsWhileANodeIsStopping) {
  OwnerRig rig;
  rig.Scope(kBoth, {"tool_move"}, 2U, "program_end", {"arm_move"});
  ASSERT_EQ(rig.owner->state(), RunState::kStopping);
  EndTheOtherMotion(rig, "arm_move");
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("interrupted")}});
  rig.SettleInterrupted("tool_move");
  EXPECT_EQ(rig.owner->state(), RunState::kStopping);  // tool_move still stops
  {
    const CanonicalValue::Object stopped = rig.owner->StatusObject();
    EXPECT_EQ(Member(stopped, "reason_code"), CanonicalValue());
    EXPECT_EQ(Member(Member(stopped, "error").as_object(), "code"), Text("program_run_stop_failed"));
  }
  rig.Scope(kBoth, {}, 2U, "program_end", {"arm_move"});
  EXPECT_EQ(rig.owner->state(), RunState::kStopped);
  {
    const CanonicalValue::Object stopped = rig.owner->StatusObject();
    EXPECT_EQ(Member(stopped, "reason_code"), CanonicalValue());
    EXPECT_EQ(Member(Member(stopped, "error").as_object(), "code"), Text("program_run_stop_failed"));
  }
}

// CHANGED-BY D4
// KEEP-AS-REFERENCE test_reset_ends_a_run_whose_forced_end_left_a_node_faulted:
// a run whose Program Stop left a node faulted ends stopped with the Stop's
// failure and no active operation.
TEST(RunOwnerReference, TheEndOfARunWhoseForcedEndLeftANodeFaulted) {
  OwnerRig rig;
  rig.Scope(kBoth, {}, 2U, "program_end", {"arm_move"});
  EndTheOtherMotion(rig, "arm_move");
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("interrupted")}});
  rig.SettleInterrupted("tool_move");
  ASSERT_EQ(rig.owner->state(), RunState::kStopped);
  const Object status = rig.owner->StatusObject();
  EXPECT_EQ(Member(status, "reason_code"), CanonicalValue());
  EXPECT_EQ(Member(Member(status, "error").as_object(), "code"), Text("program_run_stop_failed"));
  EXPECT_EQ(Member(status, "active_operation_count"), IntegerValue(0));
}

// CHANGED-BY D4
// KEEP-AS-REFERENCE test_commands_for_runs_not_being_ticked_are_still_taken_and_answered:
// a halted run (its tree not running) still takes and answers Execute; once
// stopped, later commands are answered with the run's refusal.
TEST(RunOwnerReference, CommandsForARunWhoseTreeDoesNotRunAreTakenAndAnswered) {
  OwnerRig rig;
  rig.Scope(kBoth, {}, 2U, "halt");
  ASSERT_TRUE(rig.run->halted());
  rig.Command(1U, "resume_halt", {{"expected_hold_revision", IntegerValue(2)}});
  ASSERT_EQ(rig.Sent("release_halt").size(), 1U);
  rig.engine.Answer(rig.Sent("release_halt")[0]->request_id);
  rig.engine.Settle();
  ASSERT_TRUE(rig.progress.ended.contains(1U));
  EXPECT_FALSE(rig.progress.ended[1U].has_value());
  rig.Scope({}, {}, 3U, "program_end");
  EndTheOtherMotion(rig, "arm_move");
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("interrupted")}});
  rig.SettleInterrupted("tool_move");
  ASSERT_TRUE(RunStateTerminal(rig.owner->state()));
  rig.Command(2U, "resume_halt", {{"expected_hold_revision", IntegerValue(3)}});
  ASSERT_TRUE(rig.progress.ended[2U].has_value());
}

// CHANGED-BY D17 test_selection_projection_uses_retained_owner_assessment_without_owner_io:
// the selection controls come from the pushed assessment: after an operator
// Stop the group offers Resume and the run sent nothing to read it.
TEST(RunOwnerReference, TheSelectionProjectionUsesThePushedAssessmentWithoutARead) {
  OwnerRig rig;
  rig.OperatorStop({"arm_move"}, 2U);
  const std::size_t sent = rig.engine.host.sent.size();
  EXPECT_EQ(Member(GroupRow(rig, "arm"), "resume_allowed"), CanonicalValue(true));
  EXPECT_EQ(rig.engine.host.sent.size(), sent);
}

// KEEP-AS-REFERENCE test_runtime.py::test_a_typed_owner_refusal_of_resume_keeps_its_code_and_details:
// a selected Resume's typed owner refusal reaches the command with its
// catalog code and reason, not a generic rejection.
TEST(RunOwnerReference, ATypedOwnerRefusalOfResumeKeepsItsCodeAndReason) {
  OwnerRig rig;
  rig.OperatorStop({"arm_move"}, 2U);
  rig.Command(1U, "resume_motion",
              {{"group_id", Text("arm")},
               {"expected_hold_revision", IntegerValue(2)},
               {"request_key", Text("0123456789abcdef0123456789abcd06")}});
  ASSERT_EQ(rig.Sent("check_program_node_motion_attention").size(), 1U);
  // The Kernel's own refusal of that check (resource_addressed_kernel_admission.cpp
  // check_program_node_motion_attention): the selection is not current.
  Deliver(rig.engine.loop,
          RefusalFrame(LinkId::kExecutionHost, rig.Sent("check_program_node_motion_attention")[0]->request_id,
                       "invalid_state_transition", {}, ErrorReason::program_selection_stale));
  rig.engine.Settle();
  ASSERT_TRUE(rig.progress.ended[1U].has_value());
  EXPECT_EQ(rig.progress.ended[1U]->code(), "invalid_state_transition");
  EXPECT_EQ(rig.progress.ended[1U]->reason(), std::optional<ErrorReason>(ErrorReason::program_selection_stale));
  EXPECT_EQ(rig.progress.ended[1U]->details_type(), link::ErrorDetails::state_mismatch);
}

}  // namespace
}  // namespace manyforge::program_engine::test

namespace manyforge::program_engine::test {
namespace {

// KEEP-AS-REFERENCE test_retry_of_one_hold_releases_every_group_not_owned_by_another_hold:
// both motions fail at once into their holds; a Retry of the arm's hold
// releases only `arm` (`tools` is the other hold's); the run stays
// intervention-required with the tool's reason and only the tool's
// operation-failure row; the arm's fresh attempt starts while the tool
// stays held.
TEST(RunOwnerReference, ARetryOfOneHoldReleasesEveryGroupNotOwnedByAnotherHold) {
  OwnerRigOptions options;
  options.arm_policy = RecoveryPolicy::kPauseForOperator;
  options.arm_stop_scope = std::vector<std::string>{"arm", "tools"};
  OwnerRig rig(RecoveryPolicy::kPauseForOperator, false, {}, false, options);
  // no_feasible_candidate's typed details require the pick's sequence_id
  // (error_details.yaml `no_feasible_candidate`).
  rig.FailTogether({"arm_move", "tool_move"}, "no_feasible_candidate", {{"sequence_id", Text("pick-1")}});
  rig.Scope(kBoth, {}, 3U);
  const auto offers = rig.owner->Offers();
  ASSERT_EQ(offers.size(), 2U);
  const auto arm = std::find_if(offers.begin(), offers.end(),
                                [](const RecoveryOffer &offer) { return offer.node_instance_id == "arm_move"; });
  ASSERT_NE(arm, offers.end());
  rig.Command(1U, "apply_recovery_action", Press(*arm, "retry_runtime_step"));
  rig.AnswerAttention();
  ASSERT_EQ(rig.Sent("release_program_selection").size(), 1U);
  EXPECT_EQ(ReleasedGroups(*rig.Sent("release_program_selection").back()), (CanonicalValue::Array{Text("arm")}));
  // The other hold stays: still intervention_required, but the tree ticks
  // (program_run_owner.py `resolve_intervention`).
  EXPECT_EQ(rig.owner->state(), RunState::kInterventionRequired);
  EXPECT_TRUE(rig.run->tree_scheduled());
  rig.Scope({"tool_move"}, {}, 4U);
  EXPECT_EQ(rig.Submits("arm_move"), 2U);
  EXPECT_EQ(rig.Submits("tool_move"), 1U);
  EXPECT_EQ(rig.owner->Offers().size(), 1U);
}

}  // namespace
}  // namespace manyforge::program_engine::test

namespace manyforge::program_engine::test {
namespace {

/// F4 of `node`'s operation stopped by an ordinary operator Stop, settled,
/// offering `replan_from_stopped_state`. (The F4 RecoveryAssessment has no
/// `acknowledged_non_moving`: the run owner sets it only after its own
/// accepted `acknowledge_and_continue`, run_owner.cpp:1359.)
void OperatorStoppedF4(OwnerRig &rig, const std::string &node) {
  const std::uint64_t request = rig.Submit(node);
  const CanonicalValue id = IntegerValue(static_cast<std::int64_t>(request));
  rig.Accept(request);  // the Kernel's order: accepted before the operation's facts
  PostFact(rig.engine,
      "operation_assessment", {{"request_id", id}},
      {{"operation", Obj({{"state", Text("stopped")},
                          {"stop_event_id", IntegerValue(3)},
                          {"operation_id", id},
                          {"operation_revision", IntegerValue(2)},
                          {"participants", Arr({Obj({{"state", Text("stopped")},
                                                     {"resources", Arr({Text("arm")})},
                                                     {"terminal_fact", Obj({{"kind", Text("preempted_by_addressed_stop")},
                                                                            {"effect", Text("effect_settled")}})}})})}})},
       {"operation_id", id},
       {"recovery_assessment", Obj({{"recovery_class", Text("ordinary_operator_stop")},
                                    {"status", Text("action_required")},
                                    {"reason_code", Text("")},
                                    {"execution_state", Text("Stopped")},
                                    {"stop_event_id", IntegerValue(3)},
                                    {"assessment_revision", IntegerValue(2)},
                                    {"control_command_epoch", IntegerValue(1)},
                                    {"execution_id", IntegerValue(9)},
                                    {"allowed_actions", Arr({Text("replan_from_stopped_state")})}})},
       {"recovery_participants", Arr({})},
       {"resident", CanonicalValue(true)}});  // the Kernel still holds the operation
  rig.engine.Settle();
}

// G7 (OD-467 (d)/(e)): two motion groups, each held by its own operator
// Stop (arm at hold revision 2, then tools at 3). The recovery action on the
// arm's held node resumes only the arm's own selection: the O5 check, the
// `replan_from_stopped_state` recovery and the one release cover the arm
// only; the tools, stopped by a separate operator Stop, stay held.
// OD-499 (62) B11: driven on the real path. The host's F4 offers
// `replan_from_stopped_state`; `retry_runtime_step` is offered only after an
// accepted `acknowledge_and_continue` (run_owner.cpp:1359, :3733), which a
// node the selection Stop holds cannot take (run_owner.cpp:1300-1302), so
// the held arm is offered no Retry (before: Retry was reached through an F4
// member the host does not send).
TEST(RunOwnerReference, G7ARecoveryOfferOnOneOperatorStopHeldNodeResumesOnlyItsOwnSelection) {
  const std::string action = "replan_from_stopped_state";
  {
    OwnerRigOptions options;
    options.arm_policy = RecoveryPolicy::kPauseForOperator;  // Retry would be permitted (RetryPermitted)
    OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
    // The first operator Stop: group `arm` only.
    rig.Scope({"arm_move"}, {"arm_move"}, 2U);
    OperatorStoppedF4(rig, "arm_move");
    rig.Result(rig.Submit("arm_move"), {{"outcome", Text("interrupted")}});
    rig.Scope({"arm_move"}, {}, 2U);
    // The second, separate operator Stop: group `tools`.
    rig.Scope(kBoth, {"tool_move"}, 3U);
    OperatorStoppedF4(rig, "tool_move");
    rig.Result(rig.Submit("tool_move"), {{"outcome", Text("interrupted")}});
    rig.Scope(kBoth, {}, 3U);
    ASSERT_NE(rig.Hold("arm_move"), nullptr);
    ASSERT_NE(rig.Hold("tool_move"), nullptr);

    const auto offers = rig.owner->Offers();
    const auto arm = std::find_if(offers.begin(), offers.end(),
                                  [](const RecoveryOffer &offer) { return offer.node_instance_id == "arm_move"; });
    ASSERT_NE(arm, offers.end());
    ASSERT_NE(std::find(arm->actions.begin(), arm->actions.end(), action), arm->actions.end());
    EXPECT_EQ(std::find(arm->actions.begin(), arm->actions.end(), "retry_runtime_step"), arm->actions.end());
    rig.Command(1U, "apply_recovery_action", Press(*arm, action));

    // The O5 attention check covers the arm's held motion only.
    const auto checks = rig.Sent("check_program_node_motion_attention");
    ASSERT_EQ(checks.size(), 1U);
    rig.AnswerAttention();
    // Only the arm's stopped operation is recovered; the tool's is not.
    const auto recoveries = rig.Sent("apply_operation_recovery");
    ASSERT_EQ(recoveries.size(), 1U);
    EXPECT_EQ(Member(Member(recoveries[0]->members, "request").as_object(), "action"),
              Text("replan_from_stopped_state"));
    EXPECT_EQ(static_cast<std::int64_t>(Member(recoveries[0]->members, "operation_id").as_number()),
              static_cast<std::int64_t>(rig.Submit("arm_move")));
    EXPECT_TRUE(rig.Sent("release_program_selection").empty());
    rig.Result(recoveries[0]->request_id, {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
    // One release of the arm's own selection; `tools` stays held.
    ASSERT_EQ(rig.Sent("release_program_selection").size(), 1U);
    EXPECT_EQ(ReleasedGroups(*rig.Sent("release_program_selection").back()), (CanonicalValue::Array{Text("arm")}));
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test
