// S2.8: reference tests of manyforge_behavior/tests/test_node_attempt_history.py
// ported on the run owner's History records (S2.4, S2.5), with the rig's
// History sink. Expected results kept.

#include "owner_rig_support.hpp"
#include "real_producer_fixtures.hpp"
#include "typed_values_support.hpp"

#include <manyforge_deployment/program_value_path.hpp>

#include <algorithm>
#include <functional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] const CanonicalValue &Field(const CanonicalValue &value, const char *name) {
  static const CanonicalValue kNull;
  const CanonicalValue *found = value.is_object() ? value.find_object_member(name) : nullptr;
  return found != nullptr ? *found : kNull;
}

[[nodiscard]] std::vector<CanonicalValue> AttemptsOf(const OwnerRig &rig, const std::string &node) {
  std::vector<CanonicalValue> found;
  for (const auto &attempt : rig.records.attempts)
    if (Field(attempt, "node_instance_id") == Text(node))
      found.push_back(attempt);
  return found;
}

/// The L1 result value of host request `request` (its arm) with `value`
/// completed: the members the test does not name take their neutral values
/// (typed_values_support.hpp), as the schema requires them present.
[[nodiscard]] Object ResultValue(const OwnerRig &rig, const std::uint64_t request, Object value) {
  const SentRequest *sent = rig.engine.host.Find(request);
  if (sent == nullptr)
    throw std::logic_error("no host request " + std::to_string(request));
  return completion::Completed(completion::ArmTable("L1Result", sent->arm), std::move(value));
}
void Answer(OwnerRig &rig, const std::uint64_t request, Object value) {
  rig.Result(request, ResultValue(rig, request, std::move(value)));
}

[[nodiscard]] OwnerRig HistoryRig(const RecoveryPolicy tool = RecoveryPolicy::kFail) {
  OwnerRigOptions options;
  options.history = true;
  return OwnerRig(tool, false, {}, false, options);
}

// KEEP-AS-REFERENCE test_without_a_sink_no_attempt_is_tracked.
TEST(NodeAttemptHistoryReference, WithoutASinkNoAttemptIsTracked) {
  OwnerRig rig;
  Answer(rig, rig.Submit("arm_move"), {{"outcome", Text("succeeded")}});
  Answer(rig, rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
  ASSERT_EQ(rig.owner->state(), RunState::kSucceeded);
  EXPECT_EQ(rig.history, nullptr);
  EXPECT_TRUE(rig.records.attempts.empty());
}

// KEEP-AS-REFERENCE test_run_stop_closes_each_running_attempt_with_its_stop_result
// (re-expressed on the rig's two motions): a Program Stop closes each running
// attempt once its Stop settled: one whose cancellation was refused as
// `failed` `owner_cancellation_failed`; a cancellable one as `interrupted`
// with `program_node_interrupted`.
// CHANGED-BY D4
TEST(NodeAttemptHistoryReference, RunStopClosesEachRunningAttemptWithItsStopResult) {
  OwnerRig rig = HistoryRig();
  rig.Scope({}, {}, 2U, "program_end");
  const auto cancels = rig.Sent("cancel");
  ASSERT_EQ(cancels.size(), 2U);
  EXPECT_TRUE(rig.records.attempts.empty());  // closed once the Stop settled
  std::uint64_t arm_cancel = 0U;
  std::uint64_t tool_cancel = 0U;
  for (const auto *cancel : cancels) {
    const auto target = static_cast<std::uint64_t>(Member(cancel->members, "target_request_id").as_number());
    (target == rig.Submit("arm_move") ? arm_cancel : tool_cancel) = cancel->request_id;
  }
  rig.Refuse(arm_cancel, "owner_unreachable");
  Answer(rig, tool_cancel, {{"outcome", Text("cancelling")}});
  Answer(rig, rig.Submit("tool_move"), {{"outcome", Text("interrupted")}});
  rig.SettleInterrupted("tool_move");
  const auto arm = AttemptsOf(rig, "arm_move");
  const auto tool = AttemptsOf(rig, "tool_move");
  ASSERT_EQ(arm.size(), 1U);
  ASSERT_EQ(tool.size(), 1U);
  EXPECT_EQ(Field(arm[0], "outcome"), Text("failed"));
  EXPECT_EQ(Field(Field(arm[0], "error"), "code"), Text("owner_cancellation_failed"));
  EXPECT_EQ(Field(tool[0], "outcome"), Text("interrupted"));
  EXPECT_EQ(Field(Field(tool[0], "error"), "code"), Text("program_node_interrupted"));
}

// KEEP-AS-REFERENCE test_a_failed_attempt_carries_its_code_and_the_retry_is_a_new_attempt
// (re-expressed with the failure pause's Retry in place of a Retry node):
// the failed attempt is one row with its typed code; the retry is a new
// attempt that succeeds.
TEST(NodeAttemptHistoryReference, AFailedAttemptCarriesItsCodeAndTheRetryIsANewAttempt) {
  OwnerRig rig = HistoryRig(RecoveryPolicy::kPauseForOperator);
  // The reference's owner task fails (a failed operation with its typed
  // code), not a refused submit (that one is `owner_request_failed`).
  Answer(rig, rig.Submit("tool_move"),
             {{"outcome", Text("failed")},
              {"terminal_error", Obj({{"code", Text("planning_no_feasible_plan")},
                                      {"details", Obj({})}})}});
  auto tool = AttemptsOf(rig, "tool_move");
  ASSERT_EQ(tool.size(), 1U);
  EXPECT_EQ(Field(tool[0], "outcome"), Text("failed"));
  EXPECT_EQ(Field(Field(tool[0], "error"), "code"), Text("planning_no_feasible_plan"));
  EXPECT_TRUE(Field(tool[0], "error").find_object_member("details") != nullptr);
  const double first = Field(tool[0], "node_attempt_id").as_number();
  rig.Scope({"arm_move", "tool_move"}, {}, 3U);
  for (const auto *stop : rig.Sent("stop_program_selection"))
    rig.engine.Answer(stop->request_id);
  rig.engine.Settle();
  const RecoveryOffer offer = rig.owner->Offers()[0];
  rig.Command(1U, "apply_recovery_action",
              {{"request_key", Text("0123456789abcdef0123456789abcdef")},
               {"source_label", Text("operator_ui")},
               {"offer_id", Text(offer.offer_id)},
               {"offer_revision", IntegerValue(static_cast<std::int64_t>(offer.offer_revision))},
               {"action_id", Text("retry_runtime_step")},
               {"reason", CanonicalValue()}});
  for (const auto *check : rig.Sent("check_program_node_motion_attention"))
    rig.engine.Answer(check->request_id);
  rig.engine.Settle();
  rig.Scope({}, {}, 4U);
  ASSERT_EQ(rig.Submits("tool_move"), 2U);
  Answer(rig, rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
  tool = AttemptsOf(rig, "tool_move");
  ASSERT_EQ(tool.size(), 2U);
  EXPECT_EQ(Field(tool[1], "outcome"), Text("succeeded"));
  EXPECT_GT(Field(tool[1], "node_attempt_id").as_number(), first);
}

// KEEP-AS-REFERENCE test_a_preempted_attempt_is_preempted_whatever_its_literal_result
// (both literal results): a preempted motion's attempt is `preempted` with
// no error, whether its `preempted_result` made it a success or a failure.
TEST(NodeAttemptHistoryReference, APreemptedAttemptIsPreemptedWhateverItsLiteralResult) {
  for (const std::string literal : {"failure", "success"}) {
    OwnerRigOptions options;
    options.history = true;
    options.tool_preempted_result = literal;
    OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
    Answer(rig, rig.Submit("tool_move"), {{"outcome", Text("preempted")}});
    const auto tool = AttemptsOf(rig, "tool_move");
    ASSERT_EQ(tool.size(), 1U) << literal;
    EXPECT_EQ(Field(tool[0], "outcome"), Text("preempted")) << literal;
    EXPECT_TRUE(Field(tool[0], "error").is_null()) << literal;
  }
}

// CHANGED-BY S2.3 (an automatic retry stays one node attempt, with a key
// per retry) test_an_automatic_retry_closes_the_failed_attempt_once: the
// motion's eligible failure is closed, waits its delay, passes its O5
// check and is submitted again within the same attempt; History gets one
// row for it, `succeeded` with that attempt, and none for the failure (the
// reference: a failed attempt, then a new one); the next node is the next
// attempt.
TEST(NodeAttemptHistoryReference, AnAutomaticRetryStaysOneAttemptWithOneRow) {
  OwnerRigOptions options;
  options.history = true;
  options.tree = OwnerRigOptions::Tree::kSequence;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  const std::uint64_t first = rig.Submit("arm_move");
  // The Kernel's order: the submit's accepted, then its operation facts
  // (EventLoop::Admit refuses a fact before the accepted).
  const SentRequest *submit = rig.engine.host.Find(first);
  ASSERT_NE(submit, nullptr);
  Deliver(rig.engine.loop,
          AcceptedOf(RequestRef{LinkId::kExecutionHost, first}, submit->arm,
                     completion::Completed(completion::ArmTable("L1Accepted", submit->arm), {})));
  PostFact(rig.engine, "operation_assessment",
                      {{"request_id", IntegerValue(static_cast<std::int64_t>(first))}},
                      {{"recovery_assessment",
                        Obj({{"recovery_class", Text("none")},
                             {"status", Text("retry_ready")},
                             {"execution_state", Text("Failed")},
                             {"eligible_close", CanonicalValue(true)},
                             {"retry_eligibility", Obj({{"eligible", CanonicalValue(true)},
                                                        {"cause", Text("planning_no_effect")},
                                                        {"effect", Text("known_no_effect")}})}})}});
  rig.engine.Settle();
  Answer(rig, first, {{"outcome", Text("failed")},
                     {"terminal_error", Obj({{"code", Text("planning_failed")},
                                             {"details", Obj({})}})}});
  // The close before the retry, the node's own request; accepted.
  const auto closes = rig.Sent("apply_operation_recovery");
  ASSERT_EQ(closes.size(), 1U);
  Answer(rig, closes[0]->request_id, {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
  EXPECT_TRUE(AttemptsOf(rig, "arm_move").empty());  // the attempt goes on
  rig.engine.AdvanceAndSettle(kSecond);  // the retry delay (1 s by default)
  ASSERT_EQ(rig.Sent("check_program_node_motion_attention").size(), 1U);
  rig.AnswerAttention();
  ASSERT_EQ(rig.Submits("arm_move"), 2U);
  Answer(rig, rig.Submit("arm_move"), {{"outcome", Text("succeeded")}});
  const auto arm = AttemptsOf(rig, "arm_move");
  ASSERT_EQ(arm.size(), 1U);
  EXPECT_EQ(Field(arm[0], "outcome"), Text("succeeded"));
  EXPECT_EQ(Field(arm[0], "node_attempt_id").as_number(), 1.0);
  const auto &inputs = Field(arm[0], "resolved_inputs");
  EXPECT_EQ(Field(Field(inputs, "parameters"), "preempted_result"), Text("failure"));
  EXPECT_TRUE(Field(inputs, "blackboard").is_object());
  EXPECT_TRUE(Field(inputs, "origins").is_array());
  ASSERT_EQ(rig.Submits("tool_move"), 1U);
  Answer(rig, rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
  const auto tool = AttemptsOf(rig, "tool_move");
  ASSERT_EQ(tool.size(), 1U);
  EXPECT_EQ(Field(tool[0], "node_attempt_id").as_number(), 2.0);
  EXPECT_EQ(rig.owner->state(), RunState::kSucceeded);
}

}  // namespace
}  // namespace manyforge::program_engine::test

// --- Fifth pass (S2.8): a Program Stop across a Sequence. ---

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] OwnerRigOptions SequenceWithHistory() {
  OwnerRigOptions options;
  options.history = true;
  options.tree = OwnerRigOptions::Tree::kSequence;
  return options;
}

// KEEP-AS-REFERENCE test_a_scene_change_sent_before_the_stop_records_its_real_result:
// Sequence(move, then a request already sent): a Program Stop does not
// end the sent request early; its real result ends its node and History
// records it once with that result (D4 (b)). (The scene node's own name in
// the row is HistoryRecords.ANodeAttemptCarriesItsFactsAndADisplayLine's.)
TEST(NodeAttemptHistoryReference, ARequestSentBeforeTheStopRecordsItsRealResult) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, SequenceWithHistory());
  Answer(rig, rig.Submit("arm_move"), {{"outcome", Text("succeeded")}});
  ASSERT_EQ(rig.Submits("tool_move"), 1U);
  rig.Scope({}, {}, 2U, "program_end");
  ASSERT_EQ(AttemptsOf(rig, "tool_move").size(), 0U);  // not ended early
  for (const auto *cancel : rig.Sent("cancel"))
    Answer(rig, cancel->request_id, {{"outcome", Text("cancelling")}});
  Answer(rig, rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
  ASSERT_EQ(rig.owner->state(), RunState::kStopped);
  const auto arm = AttemptsOf(rig, "arm_move");
  const auto tool = AttemptsOf(rig, "tool_move");
  ASSERT_EQ(arm.size(), 1U);
  ASSERT_EQ(tool.size(), 1U);
  EXPECT_EQ(Field(arm[0], "outcome"), Text("succeeded"));
  EXPECT_EQ(Field(tool[0], "outcome"), Text("succeeded"));
  EXPECT_TRUE(Field(tool[0], "error").is_null());
}

// CHANGED-BY D4
// CHANGED-BY D9/E4 test_a_start_a_program_stop_withdrew_records_base_s_cancelled_attempt:
// no withdrawn Start: a node a Program Stop prevented from being entered
// records no attempt; the running one records its interruption.
TEST(NodeAttemptHistoryReference, ANodeAProgramStopKeptFromBeingEnteredRecordsNoAttempt) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, SequenceWithHistory());
  ASSERT_EQ(rig.Submits("tool_move"), 0U);
  rig.Scope({}, {}, 2U, "program_end");
  for (const auto *cancel : rig.Sent("cancel"))
    Answer(rig, cancel->request_id, {{"outcome", Text("cancelling")}});
  Answer(rig, rig.Submit("arm_move"), {{"outcome", Text("interrupted")}});
  rig.SettleInterrupted("arm_move");
  ASSERT_EQ(rig.owner->state(), RunState::kStopped);
  EXPECT_TRUE(AttemptsOf(rig, "tool_move").empty());
  const auto arm = AttemptsOf(rig, "arm_move");
  ASSERT_EQ(arm.size(), 1U);
  EXPECT_EQ(Field(arm[0], "outcome"), Text("interrupted"));
  EXPECT_EQ(Field(Field(arm[0], "error"), "code"), Text("program_node_interrupted"));
}

// OD-440: a Start held before admission is recorded `not_started` once its
// hold ends: from when the Program reached the node to then, with its cause.
void ExpectNotStarted(const CanonicalValue &attempt, const std::string &code, const double duration_ms,
                      const Nanoseconds finished_at) {
  EXPECT_EQ(Field(attempt, "outcome"), Text("not_started"));
  EXPECT_EQ(Field(Field(attempt, "error"), "code"), Text(code));
  EXPECT_EQ(Field(attempt, "duration_ms"), CanonicalValue(duration_ms));
  EXPECT_EQ(Field(attempt, "finished_at_ns"), Text(std::to_string(finished_at)));
  EXPECT_TRUE(Field(attempt, "caused_by").is_null());
}

/// The Program Stop's end of the rig's Parallel: the running tool motion's
/// cancel answered and its interruption settled.
void EndByProgramStop(OwnerRig &rig) {
  rig.Scope({}, {}, 3U, "program_end");
  for (const auto *cancel : rig.Sent("cancel"))
    Answer(rig, cancel->request_id, {{"outcome", Text("cancelling")}});
  Answer(rig, rig.Submit("tool_move"), {{"outcome", Text("interrupted")}});
  rig.SettleInterrupted("tool_move");
  ASSERT_EQ(rig.owner->state(), RunState::kStopped);
}

// OD-440 (a): an operator Stop held the Start before admission; a Program
// Stop ends the run: `not_started` with the Stop's fence and hold revision,
// finished at the run's end. The run status shows it not started (`idle`).
TEST(NodeAttemptHistoryReference, AStartHeldBeforeAdmissionIsNotStartedWhenAProgramStopEndsTheRun) {
  OwnerRig rig = HistoryRig();
  rig.Scope({"arm_move"}, {}, 2U);
  rig.Refuse(rig.Submit("arm_move"), "program_node_stop_fence_active");
  ASSERT_NE(rig.Hold("arm_move"), nullptr);
  ASSERT_EQ(rig.Hold("arm_move")->outcome.kind, StopOutcomeKind::kHoldAdmission);
  EXPECT_TRUE(AttemptsOf(rig, "arm_move").empty());  // written when the hold ends
  rig.engine.clock.Advance(40 * kMs);
  EndByProgramStop(rig);
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "idle");
  const auto arm = AttemptsOf(rig, "arm_move");
  ASSERT_EQ(arm.size(), 1U);
  ExpectNotStarted(arm[0], "program_node_stop_fence_active", 40.0, rig.engine.clock.Now());
  EXPECT_EQ(Field(Field(Field(arm[0], "resolved_inputs"), "parameters"), "preempted_result"), Text("failure"));
  EXPECT_EQ(Field(Field(Field(arm[0], "error"), "details"), "hold_revision"), CanonicalValue(2.0));
  ASSERT_EQ(AttemptsOf(rig, "tool_move").size(), 1U);
  EXPECT_TRUE(Field(AttemptsOf(rig, "tool_move")[0], "resolved_inputs").is_object());
  EXPECT_EQ(Field(AttemptsOf(rig, "tool_move")[0], "outcome"), Text("interrupted"));
}

// OD-440 (d), R21: a Start refused because the simulation is not playing is
// not started with that cause; the run's end ends its hold.
TEST(NodeAttemptHistoryReference, AStartRefusedWhileTheSimulationIsNotPlayingIsNotStarted) {
  OwnerRig rig = HistoryRig();
  rig.Refuse(rig.Submit("arm_move"), "simulation_not_playing");
  EXPECT_TRUE(AttemptsOf(rig, "arm_move").empty());
  rig.engine.clock.Advance(15 * kMs);
  EndByProgramStop(rig);
  const auto arm = AttemptsOf(rig, "arm_move");
  ASSERT_EQ(arm.size(), 1U);
  ExpectNotStarted(arm[0], "simulation_not_playing", 15.0, rig.engine.clock.Now());
  EXPECT_EQ(Field(Field(Field(arm[0], "error"), "details"), "hold_revision"), CanonicalValue());
}

// OD-440: the hold released, the node is entered again: the held attempt is
// `not_started`, finished when the next attempt begins; the real request is
// the second attempt.
TEST(NodeAttemptHistoryReference, AStartHeldBeforeAdmissionIsNotStartedAtTheNextAttempt) {
  OwnerRig rig = HistoryRig();
  rig.Scope({"arm_move"}, {}, 2U);
  rig.Refuse(rig.Submit("arm_move"), "program_node_stop_fence_active");
  rig.engine.clock.Advance(30 * kMs);
  rig.Scope({}, {}, 3U);
  ASSERT_EQ(rig.Submits("arm_move"), 2U);
  const auto arm = AttemptsOf(rig, "arm_move");
  ASSERT_EQ(arm.size(), 1U);
  ExpectNotStarted(arm[0], "program_node_stop_fence_active", 30.0, rig.engine.clock.Now());
  Answer(rig, rig.Submit("arm_move"), {{"outcome", Text("succeeded")}});
  const auto after = AttemptsOf(rig, "arm_move");
  ASSERT_EQ(after.size(), 2U);
  EXPECT_EQ(Field(after[1], "outcome"), Text("succeeded"));
  EXPECT_NE(Field(after[1], "node_attempt_id"), Field(after[0], "node_attempt_id"));
}

/// F3 `run_scope` as the host sends it (sample `run_scope_settled`): the
/// held nodes, the hold revision and the freeze, on the run hold too.
void PostRunScope(OwnerRig &rig, const std::set<std::string> &held, const std::int64_t revision,
                  const std::string &frozen) {
  namespace fx = test_fixtures;
  const CanonicalValue::Object frame = fx::LoadFixtureObject("l1", "run_scope_settled");
  CanonicalValue::Object value = Member(frame, "value").as_object();
  const auto object = [](const CanonicalValue::Object &value, const std::string_view name) {
    for (const auto &[key, member] : value)
      if (key == name)
        return member.as_object();
    return CanonicalValue::Object{};
  };
  CanonicalValue::Array indices;
  for (std::size_t i = 0U; i < rig.nodes.size(); ++i)
    if (held.contains(rig.nodes[i]))
      indices.push_back(IntegerValue(static_cast<std::int64_t>(i)));
  auto hold = object(value, "program_run_hold");
  fx::ReplaceFixtureMember(hold, "frozen", Text(frozen));
  fx::ReplaceFixtureMember(hold, "hold_revision", IntegerValue(revision));
  fx::ReplaceFixtureMember(hold, "held_by_rule", CanonicalValue());
  fx::ReplaceFixtureMember(value, "program_run_hold", CanonicalValue(std::move(hold)));
  auto scope = object(value, "scope");
  fx::ReplaceFixtureMember(scope, "hold_revision", IntegerValue(revision));
  fx::ReplaceFixtureMember(scope, "frozen", Text(frozen));
  fx::ReplaceFixtureMember(scope, "held_node_indices", CanonicalValue(std::move(indices)));
  fx::ReplaceFixtureMember(scope, "stopping_node_indices", CanonicalValue(CanonicalValue::Array{}));
  fx::ReplaceFixtureMember(scope, "ready_node_indices", CanonicalValue(CanonicalValue::Array{}));
  fx::ReplaceFixtureMember(scope, "rule_id", CanonicalValue());
  fx::ReplaceFixtureMember(scope, "stopped_by", CanonicalValue());
  fx::ReplaceFixtureMember(scope, "program_held_nodes", CanonicalValue(CanonicalValue::Array{}));
  fx::ReplaceFixtureMember(value, "scope", CanonicalValue(std::move(scope)));
  rig.engine.PostFact("run_scope", Member(frame, "subject").as_object(), std::move(value));
  rig.engine.Settle();
}

// OD-440 (c), OD-438: a Halt held the Start before admission; the refusal is
// taken at Execute, on Execute's own F3, which no longer holds the node: it
// is entered again at once, `not_started` at that re-entry (its hold
// revision the Halt's), the real request a second attempt.
TEST(NodeAttemptHistoryReference, AStartAHaltHeldIsNotStartedWhenExecuteEntersItAgain) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, SequenceWithHistory());
  PostRunScope(rig, {"arm_move", "tool_move"}, 2, "halt");
  rig.Refuse(rig.Submit("arm_move"), "program_node_stop_fence_active");
  EXPECT_TRUE(AttemptsOf(rig, "arm_move").empty());
  rig.engine.clock.Advance(25 * kMs);
  CanonicalValue::Object members = test_fixtures::LoadP1Members("resume_halt");
  for (auto &[name, value] : members)
    if (name == "expected_run_revision")
      value = IntegerValue(static_cast<std::int64_t>(rig.owner->revision()));
  rig.Command(1U, "resume_halt", std::move(members));
  for (const auto *release : rig.Sent("release_halt"))
    rig.engine.Answer(release->request_id);
  rig.engine.Settle();
  // Execute's F3: the fence's refusal, kept while the tree was halted,
  // reaches the node now, after the hold revision moved: it is entered
  // again at once, with no further F3.
  rig.engine.clock.Advance(5 * kMs);
  PostRunScope(rig, {}, 3, "none");
  ASSERT_EQ(rig.Submits("arm_move"), 2U);
  const auto arm = AttemptsOf(rig, "arm_move");
  ASSERT_EQ(arm.size(), 1U);
  ExpectNotStarted(arm[0], "program_node_stop_fence_active", 30.0, rig.engine.clock.Now());
  EXPECT_EQ(Field(Field(Field(arm[0], "error"), "details"), "hold_revision"), CanonicalValue(2.0));
}

// OD-448: a run with one leaf `n` of the given kind (in group `g`), the run
// owner and History, the leaf's real node action; `loop`: the leaf repeated
// that many times (Repeat `r`), else the leaf alone; `sources`: its
// parameters' value sources.
struct KindRig {
  KindRig(const std::string &kind, CanonicalValue::Object parameters, std::vector<KeyDeclaration> keys,
          const std::int64_t loop = 0, std::vector<SourcedParameter> sources = {}, const bool twin = false)
      : rig(std::move(keys)), requests(engine.loop) {
    RunOwnerSetup setup;
    setup.program_run_id = 7U;
    setup.node_ids = {"n"};
    OwnedLeaf leaf;
    leaf.node_id = kind;
    leaf.groups = {"g"};
    leaf.hold_scope = "n";
    setup.leaves = {{"n", leaf}};
    setup.groups = {{"g", {"n"}}};
    if (twin) {  // `twin`: a second leaf `m` of its own hold scope, run beside `n`
      leaf.hold_scope = "m";
      setup.node_ids = {"n", "m"};
      setup.leaves.emplace("m", leaf);
      setup.groups = {{"g", {"n", "m"}}};
    }
    setup.store = rig.store.get();
    setup.clock = &engine.clock;
    history = std::make_unique<HistoryRecorder>(
        records, engine.clock, [] { return std::int64_t{1'700'000'000'000'000'000}; }, engine.log, "0123456789abcdef");
    setup.history = history.get();
    owner = std::make_unique<RunOwner>(std::move(setup), requests, rig.keys, progress, sink);
    owner->ReserveRows(rig.services.capacities);  // as a run start (OD-511)
    rig.services.held = owner.get();
    rig.services.rows = owner.get();  // OD-513 (14)
    rig.services.after_result = owner.get();
    rig.services.questions = owner.get();
    rig.services.waits = owner.get();
    rig.services.evidence = owner.get();
    if (twin)
      rig.Register(kind, parameters, "m", sources);
    rig.Register(kind, std::move(parameters), "n", std::move(sources));
    NodeSpec root;
    root.node_instance_id = "n";
    root.node_id = kind;
    root.kind = NodeKind::kLeaf;
    RunSetup run_setup;
    run_setup.program_run_id = 7U;
    run_setup.root = loop > 0 ? Repeat("r", loop, std::move(root)) : std::move(root);
    if (twin) {
      NodeSpec other;
      other.node_instance_id = "m";
      other.node_id = kind;
      other.kind = NodeKind::kLeaf;
      std::vector<NodeSpec> both;
      both.push_back(std::move(run_setup.root));
      both.push_back(loop > 0 ? Repeat("rm", loop, std::move(other)) : std::move(other));
      run_setup.root = Parallel("p", "all", std::move(both));
    }
    run_setup.leaves = rig.factory.get();
    run_setup.observer = owner.get();
    run_setup.holds = owner.get();
    auto opened = engine.loop.OpenRun(std::move(run_setup));
    EXPECT_TRUE(std::holds_alternative<EngineRun *>(opened));
    owner->Attach(*std::get<EngineRun *>(opened));
    engine.Settle();
  }
  ~KindRig() { engine.loop.CloseRun(owner->id()); }
  KindRig(const KindRig &) = delete;
  KindRig &operator=(const KindRig &) = delete;

  /// F3: the run's Stop (`program_end`: a Program Stop or a Reset's).
  void ProgramEnd() {
    PostFact(engine, "run_scope", {{"program_run_id", IntegerValue(7)}},
                    {{"scope", Obj({{"hold_revision", IntegerValue(2)},
                                    {"held_node_indices", Arr({})},
                                    {"stopping_node_indices", Arr({})},
                                    {"faulted_node_indices", Arr({})},
                                    {"ready_node_indices", Arr({})},
                                    {"program_held_nodes", Arr({})}})},
                     {"program_run_hold", Obj({{"frozen", Text("program_end")}})}});
    engine.Settle();
  }
  [[nodiscard]] const SentRequest *Last(const std::string &command) const {
    const SentRequest *found = nullptr;
    for (const auto &request : engine.host.sent)
      if (request.command == command)
        found = &request;
    return found;
  }
  void Result(const std::uint64_t request, Object value) {
    const SentRequest *sent = engine.host.Find(request);
    ASSERT_NE(sent, nullptr);
    Deliver(engine.loop, CompleteResultFrame(LinkId::kExecutionHost, request, sent->arm, std::move(value)));
    engine.Settle();
  }

  Rig rig;
  Engine engine;
  LoopOwnerRequests requests;
  Progress progress;
  StateSink sink;
  HistorySink records;
  std::unique_ptr<HistoryRecorder> history;
  std::unique_ptr<RunOwner> owner;
};

// OD-448: the History outcome of an attempt a Program Stop (or a Reset, the
// same run end) ends, by node kind: `interrupted` with its error
// `program_node_interrupted` for every kind it ends, the engine-local ones
// (timer and dwell, value wait, gripper wait, operator question) too; a
// request that completes by itself (an I/O write, likewise a read or a
// scene commit) records its real result (atomic actions). A motion's row is
// RunStopClosesEachRunningAttemptWithItsStopResult; a hold's `stopped` rows
// are the held-attempt tests above.
TEST(NodeAttemptHistory, AnAttemptAProgramStopEndsIsInterruptedWithItsErrorForEveryKind) {
  const CanonicalValue signal = Obj({{"component_id", Text("plc")}, {"signal_name", Text("di1")}});
  struct Row {
    std::string kind;
    CanonicalValue::Object parameters;
    std::vector<KeyDeclaration> keys;
    /// What the element answers after the Stop (nothing for an engine-local kind).
    std::function<void(KindRig &)> answer;
    std::string outcome;
    std::string error;
  };
  const std::vector<Row> rows{
      {"timer", {{"duration_s", Num(60.0)}}, {}, nullptr, "interrupted", "program_node_interrupted"},
      {"logic.wait_for_value",
       {{"key", Text("count")}, {"operator", Text("==")}, {"value", IntegerValue(1)}},
       {Key("count", "int64", KeyAccess::kReadWrite, IntegerValue(0))},
       nullptr,
       "interrupted",
       "program_node_interrupted"},
      {"gripper.wait_for_status",
       {{"target", Target("gripper", "jaw")},
        {"expected_state", Text("reached")},
        {"timeout_s", Num(5.0)},
        {"timeout_while_held", Text("pause")}},
       {},
       nullptr,
       "interrupted",
       "program_node_interrupted"},
      {"operator.request_choice",
       {{"message", Text("Part present?")},
        {"severity", Text("info")},
        {"options", Arr({Obj({{"option_id", Text("again")}, {"label", Text("Again")}, {"result", Text("success")}})})},
        {"output_key", Text("choice")}},
       {Key("choice", "string")},
       nullptr,
       "interrupted",
       "program_node_interrupted"},
      {"io.wait_for_input",
       {{"signal", signal}, {"expected_value", CanonicalValue(true)}},
       {},
       [](KindRig &rig) {
         ASSERT_NE(rig.Last("release_io_watch"), nullptr);
         rig.Result(rig.Last("release_io_watch")->request_id, {});
         // The watch's end as the Kernel reports a release (RegisterIoWatchResult).
         rig.Result(rig.Last("register_io_watch")->request_id,
                    {{"released_by", Text("release_io_watch")}, {"outcome", Text("interrupted")}});
       },
       "interrupted",
       "program_node_interrupted"},
      {"io.set_output",
       {{"signal", signal}, {"value", CanonicalValue(true)}},
       {},
       [](KindRig &rig) {
         ASSERT_NE(rig.Last("set_io_output"), nullptr);
         rig.Result(rig.Last("set_io_output")->request_id, {{"result", Obj({{"outcome", Text("succeeded")}})}});
       },
       "succeeded",
       ""},
  };
  for (const Row &row : rows) {
    SCOPED_TRACE(row.kind);
    KindRig rig(row.kind, row.parameters, row.keys);
    ASSERT_EQ(Field(Field(CanonicalValue(rig.owner->StatusObject()), "node_statuses"), "n"), Text("running"));
    rig.ProgramEnd();
    if (row.answer)
      row.answer(rig);
    ASSERT_EQ(rig.owner->state(), RunState::kStopped);
    ASSERT_EQ(rig.records.attempts.size(), 1U);
    const CanonicalValue &attempt = rig.records.attempts[0];
    EXPECT_EQ(Field(attempt, "outcome"), Text(row.outcome));
    if (row.error.empty())
      EXPECT_TRUE(Field(attempt, "error").is_null());
    else
      EXPECT_EQ(Field(Field(attempt, "error"), "code"), Text(row.error));
  }
}

// OD-673 with the host's "matched when armed": a wait loop on an input that
// holds is recorded once, then counted; an attempt that had to wait for the
// input (it did not hold when armed) is recorded, and the next one that
// finds it held is compared with it.
TEST(NodeAttemptHistory, AWaitLoopOnAHeldInputIsCountedAfterItsFirstRecordAndAWaitThatWaitedIsRecorded) {
  const CanonicalValue signal = Obj({{"component_id", Text("plc")}, {"signal_name", Text("di1")}});
  const std::vector<bool> held_when_armed{true, true, true, false, true, true};
  KindRig rig("io.wait_for_input", {{"signal", signal}, {"expected_value", CanonicalValue(true)}}, {},
              static_cast<std::int64_t>(held_when_armed.size()));
  std::size_t answered = 0U;
  for (const bool held : held_when_armed) {
    SCOPED_TRACE(answered);
    std::vector<const SentRequest *> watches;
    for (const auto &request : rig.engine.host.sent)
      if (request.command == "register_io_watch")
        watches.push_back(&request);
    ASSERT_EQ(watches.size(), answered + 1U);  // this iteration's watch
    const std::uint64_t id = watches.back()->request_id;
    const CanonicalValue registration =
        Obj({{"catalog_generation", Text("1")},
             {"registration_id", Text(std::to_string(id))},
             {"scope", Obj({{"program_run_id", IntegerValue(7)},
                            {"node", Obj({{"node_instance_id", Text("n")},
                                          {"node_attempt_id", IntegerValue(static_cast<std::int64_t>(answered + 1U))}})}})}});
    Deliver(rig.engine.loop, AcceptedOf(RequestRef{LinkId::kExecutionHost, id}, "io_register_io_watch",
                                        {{"registration", registration}, {"matched_when_armed", Flag(held)}}));
    rig.engine.Settle();
    PostFact(rig.engine, "watch_matched", {{"request_id", IntegerValue(static_cast<std::int64_t>(id))}},
             NoSampleMatch());
    ++answered;
    // The release after the result, and the watch's own end.
    ASSERT_NE(rig.Last("release_io_watch"), nullptr);
    rig.Result(rig.Last("release_io_watch")->request_id, {});
    rig.Result(id, {{"released_by", Text("release_io_watch")}, {"outcome", Text("matched")}});
    rig.engine.AdvanceAndSettle(kSecond / 100);  // the loop's pacing, if any
  }
  ASSERT_EQ(rig.owner->state(), RunState::kSucceeded);
  std::vector<CanonicalValue> recorded;
  for (const auto &attempt : rig.records.attempts)
    recorded.push_back(Field(attempt, "node_attempt_id"));
  // 1 (the first), 4 (it waited); 2, 3, 5 and 6 counted.
  EXPECT_EQ(recorded, (std::vector<CanonicalValue>{CanonicalValue(1.0), CanonicalValue(4.0)}));
  double counted = 0.0;
  for (const auto &record : rig.records.records)
    if (Field(record, "schema_version") == Text("manyforge.program_node_counts.v1"))
      for (const auto &node : Field(record, "nodes").as_array())
        counted += Field(node, "succeeded").as_number();
  EXPECT_EQ(counted, 4.0);
}

/// The Timer's `duration_s` from the float64 key `key`.
[[nodiscard]] SourcedParameter DurationFromKey(std::string key) {
  const auto kind = *params::KindOf("timer");
  const deployment::ValuePath segments = deployment::parse_value_path("duration_s");
  SourcedParameter source;
  source.path = "duration_s";
  source.target = CompileValuePath(kind, segments).value();
  source.parameter = ParameterIndex(kind, "duration_s").value();
  source.kind = SourceKind::kBlackboardKey;
  source.reference = std::move(key);
  source.value_type = link::ProgramValueType::float64;
  return source;
}

/// The run's counted successes of its node counts records (of node `only`,
/// when named).
[[nodiscard]] double CountedSucceeded(const HistorySink &records, const std::string &only = {}) {
  double counted = 0.0;
  for (const auto &record : records.records)
    if (Field(record, "schema_version") == Text("manyforge.program_node_counts.v1"))
      for (const auto &node : Field(record, "nodes").as_array())
        if (only.empty() || Field(node, "node_instance_id") == Text(only))
          counted += Field(node, "succeeded").as_number();
  return counted;
}

/// The recorded attempts as (node_instance_id, node_attempt_id), in order;
/// of node `only`, when named.
[[nodiscard]] std::vector<std::pair<std::string, double>> RecordedPairs(const HistorySink &records,
                                                                        const std::string &only = {}) {
  std::vector<std::pair<std::string, double>> recorded;
  for (const auto &attempt : records.attempts)
    if (only.empty() || Field(attempt, "node_instance_id") == Text(only))
      recorded.emplace_back(Field(attempt, "node_instance_id").as_string(),
                            Field(attempt, "node_attempt_id").as_number());
  return recorded;
}

[[nodiscard]] std::vector<CanonicalValue> RecordedAttempts(const HistorySink &records) {
  std::vector<CanonicalValue> recorded;
  for (const auto &attempt : records.attempts)
    recorded.push_back(Field(attempt, "node_attempt_id"));
  return recorded;
}

// OD-673 (maintainer, round 4): a Timer that ran its whole duration is
// compared like an outcome: a loop of the same duration is recorded once,
// then counted.
TEST(NodeAttemptHistory, ATimerLoopOfOneDurationIsRecordedOnceThenCounted) {
  KindRig rig("timer", {{"duration_s", Num(0.5)}}, {}, 4);
  rig.engine.AdvanceAndSettle(kSecond / 10, 25);
  ASSERT_EQ(rig.owner->state(), RunState::kSucceeded);
  EXPECT_EQ(RecordedAttempts(rig.records), std::vector<CanonicalValue>{CanonicalValue(1.0)});
  EXPECT_EQ(CountedSucceeded(rig.records), 3.0);
}

// A Timer whose duration comes from a value is recorded each time the
// duration it resolved changed, and counted while it stays.
TEST(NodeAttemptHistory, ATimerIsRecordedWhenItsResolvedDurationChanges) {
  KindRig rig("timer", {{"duration_s", Num(0.0)}}, {Key("wait_s", "float64", KeyAccess::kReadWrite, Num(0.5))}, 4,
              {DurationFromKey("wait_s")});
  rig.engine.AdvanceAndSettle(kSecond / 10, 6);  // attempt 1 (0.5 s) done, attempt 2 running
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.rig.store->WriteInput("wait_s", Num(0.3), OperatorOrigin())));
  rig.engine.AdvanceAndSettle(kSecond / 10, 30);  // 2 (0.5 s, read at its entry), 3 and 4 (0.3 s)
  ASSERT_EQ(rig.owner->state(), RunState::kSucceeded);
  // 1 (the first), 3 (0.3 s); 2 and 4 counted.
  EXPECT_EQ(RecordedAttempts(rig.records), (std::vector<CanonicalValue>{CanonicalValue(1.0), CanonicalValue(3.0)}));
  EXPECT_EQ(CountedSucceeded(rig.records), 2.0);
}

// A Timer a Halt held, or a Stop ended, is recorded in full, also when it
// is identical to its last record.
TEST(NodeAttemptHistory, ATimerAHaltHeldOrAStopEndedIsRecordedInFull) {
  KindRig rig("timer", {{"duration_s", Num(0.5)}}, {}, 3);
  rig.engine.AdvanceAndSettle(kSecond / 10, 6);  // attempt 1 recorded, 2 running
  PostFact(rig.engine, "run_scope", {{"program_run_id", IntegerValue(7)}},
           {{"scope", Obj({{"hold_revision", IntegerValue(2)},
                           {"held_node_indices", Arr({})},
                           {"stopping_node_indices", Arr({})},
                           {"faulted_node_indices", Arr({})},
                           {"ready_node_indices", Arr({})},
                           {"program_held_nodes", Arr({})}})},
            {"program_run_hold", Obj({{"frozen", Text("halt")}})}});
  rig.engine.Settle();
  rig.engine.AdvanceAndSettle(kSecond / 10, 3);
  PostFact(rig.engine, "run_scope", {{"program_run_id", IntegerValue(7)}},
           {{"scope", Obj({{"hold_revision", IntegerValue(3)},
                           {"held_node_indices", Arr({})},
                           {"stopping_node_indices", Arr({})},
                           {"faulted_node_indices", Arr({})},
                           {"ready_node_indices", Arr({})},
                           {"program_held_nodes", Arr({})}})},
            {"program_run_hold", Obj({{"frozen", Text("none")}})}});
  rig.engine.Settle();
  rig.engine.AdvanceAndSettle(kSecond / 10, 6);  // attempt 2 ends after the Halt; 3 running
  ASSERT_EQ(RecordedAttempts(rig.records), (std::vector<CanonicalValue>{CanonicalValue(1.0), CanonicalValue(2.0)}));
  rig.ProgramEnd();  // attempt 3: ended by the Program Stop
  ASSERT_EQ(rig.owner->state(), RunState::kStopped);
  ASSERT_EQ(rig.records.attempts.size(), 3U);
  EXPECT_EQ(Field(rig.records.attempts[2], "outcome"), Text("interrupted"));
}

// OD-673 (round 5): a Stop's hold of the Timer's scope during its attempt
// is a fact set when the hold begins, however short: the Timer is recorded
// in full after it resumes, whether its duration paused or counted.
TEST(NodeAttemptHistory, ATimerAStopHeldAndReleasedIsRecordedInFullForPauseAndCount) {
  for (const char *mode : {"pause", "count"}) {
    SCOPED_TRACE(mode);
    KindRig rig("timer", {{"duration_s", Num(0.5)}, {"duration_while_held", Text(mode)}}, {}, 2);
    rig.engine.AdvanceAndSettle(kSecond / 10, 6);  // attempt 1 recorded, 2 running
    const auto scope = [&rig](const bool held, const std::int64_t revision) {
      PostFact(rig.engine, "run_scope", {{"program_run_id", IntegerValue(7)}},
               {{"scope", Obj({{"hold_revision", IntegerValue(revision)},
                               {"held_node_indices", held ? Arr({IntegerValue(0)}) : Arr({})},
                               {"stopping_node_indices", Arr({})},
                               {"faulted_node_indices", Arr({})},
                               {"ready_node_indices", Arr({})},
                               {"program_held_nodes", Arr({})}})},
                {"program_run_hold", Obj({{"frozen", Text("none")}})}});
      rig.engine.Settle();
    };
    scope(true, 2);   // a Stop holds the Timer's scope ...
    scope(false, 3);  // ... and releases it at the same Program time
    rig.engine.AdvanceAndSettle(kSecond / 10, 10);
    ASSERT_EQ(rig.owner->state(), RunState::kSucceeded);
    EXPECT_EQ(RecordedAttempts(rig.records), (std::vector<CanonicalValue>{CanonicalValue(1.0), CanonicalValue(2.0)}));
    EXPECT_EQ(CountedSucceeded(rig.records), 0.0);
  }
}

/// A Stop's hold of the node scopes `held` (indices of the run owner's node
/// ids), at revision `revision`; none releases it.
void PostStopHold(Engine &engine, const std::vector<std::int64_t> &held, const std::int64_t revision) {
  CanonicalValue::Array indices;
  for (const std::int64_t index : held)
    indices.push_back(IntegerValue(index));
  PostFact(engine, "run_scope", {{"program_run_id", IntegerValue(7)}},
           {{"scope", Obj({{"hold_revision", IntegerValue(revision)},
                           {"held_node_indices", Arr(std::move(indices))},
                           {"stopping_node_indices", Arr({})},
                           {"faulted_node_indices", Arr({})},
                           {"ready_node_indices", Arr({})},
                           {"program_held_nodes", Arr({})}})},
            {"program_run_hold", Obj({{"frozen", Text("none")}})}});
  engine.Settle();
}

/// The store's met watches go to the run at once, as in production
/// (run_starter.cpp RunEvents: Run::DeliverLocal): a value wait met when it
/// is armed is judged within its own step and never reported waiting.
class RunLocalEvents final : public RunEventSink {
 public:
  void Post(RunEvent event) override {
    if (run != nullptr)
      run->DeliverLocal(std::move(event));
  }
  EngineRun *run{nullptr};
};

/// OD-673: a value wait `w` (key `ready`, met when armed) repeated in
/// Parallel with a branch that runs in step with it and fails at its third
/// iteration, `pause_for_operator`:
///   p: Parallel(all)
///     r: Repeat(4) of s: Sequence(t: timer 0.5 s, w)
///     s2: Sequence(t2a: timer 0.5 s, w2a, t2b: timer 0.5 s, w2b, t2c: timer 0.5 s, c)
/// `c` checks `ok == 1` (`ok` is 0). Each timer ends in its own round, each
/// next node is entered in the round after and `w` acts in the round after
/// its entry, `r`'s branch ahead of `s2`'s in every round: `c` is entered,
/// and fails, in the round that enters `w`'s third attempt, after it.
/// Attempt ids (one counter for the tree, entries in that order): t 1, t2a 2,
/// w 3, w2a 4, t 5, t2b 6, w 7, w2b 8, t 9, t2c 10, w 11, c 12.
struct DormantRig {
  DormantRig() : requests(engine.loop) {
    auto opened = ValueStore::Open(Program({Key("ready", "int64", KeyAccess::kReadWrite, IntegerValue(1)),
                                            Key("ok", "int64", KeyAccess::kReadWrite, IntegerValue(0))}),
                                   RunId{7}, nullptr, {}, &events, &rig.frames);
    EXPECT_TRUE(std::holds_alternative<std::unique_ptr<ValueStore>>(opened));
    rig.store = std::get<std::unique_ptr<ValueStore>>(std::move(opened));
    rig.services.store = rig.store.get();
    const CanonicalValue::Object timer{{"duration_s", Num(0.5)}};
    const CanonicalValue::Object wait{{"key", Text("ready")}, {"operator", Text("==")}, {"value", IntegerValue(1)}};
    const CanonicalValue::Object check{{"key", Text("ok")}, {"operator", Text("==")}, {"value", IntegerValue(1)}};
    const std::vector<std::pair<std::string, std::string>> leaves{
        {"w", "logic.wait_for_value"}, {"t", "timer"},   {"t2a", "timer"}, {"w2a", "logic.wait_for_value"},
        {"t2b", "timer"},              {"w2b", "logic.wait_for_value"}, {"t2c", "timer"}, {"c", "logic.check_value"}};
    RunOwnerSetup setup;
    setup.program_run_id = 7U;
    for (const auto &[id, kind] : leaves) {
      setup.node_ids.push_back(id);  // `w` is index 0
      OwnedLeaf leaf;
      leaf.node_id = kind;
      leaf.groups = {"g"};
      leaf.hold_scope = id;
      if (id == "c")
        leaf.recovery_policy = RecoveryPolicy::kPauseForOperator;
      setup.leaves.emplace(id, leaf);
      rig.Register(kind, kind == "timer" ? timer : kind == "logic.check_value" ? check : wait, id);
    }
    setup.groups = {{"g", setup.node_ids}};
    setup.store = rig.store.get();
    setup.clock = &engine.clock;
    history = std::make_unique<HistoryRecorder>(
        records, engine.clock, [] { return std::int64_t{1'700'000'000'000'000'000}; }, engine.log, "0123456789abcdef");
    setup.history = history.get();
    owner = std::make_unique<RunOwner>(std::move(setup), requests, rig.keys, progress, sink);
    owner->ReserveRows(rig.services.capacities);
    rig.services.held = owner.get();
    rig.services.rows = owner.get();
    rig.services.after_result = owner.get();
    rig.services.questions = owner.get();
    rig.services.waits = owner.get();
    rig.services.evidence = owner.get();
    const auto leaf = [](const std::string &id, const std::string &kind) {
      NodeSpec spec;
      spec.node_instance_id = id;
      spec.node_id = kind;
      spec.kind = NodeKind::kLeaf;
      return spec;
    };
    std::vector<NodeSpec> branches;
    branches.push_back(Repeat("r", 4, Sequence("s", {leaf("t", "timer"), leaf("w", "logic.wait_for_value")})));
    branches.push_back(Sequence("s2", {leaf("t2a", "timer"), leaf("w2a", "logic.wait_for_value"),
                                       leaf("t2b", "timer"), leaf("w2b", "logic.wait_for_value"),
                                       leaf("t2c", "timer"), leaf("c", "logic.check_value")}));
    NodeSpec root = Parallel("p", "all", std::move(branches));
    rig.Root(root);
    RunSetup run_setup;
    run_setup.program_run_id = 7U;
    run_setup.root = std::move(root);
    run_setup.leaves = rig.factory.get();
    run_setup.observer = owner.get();
    run_setup.holds = owner.get();
    auto opened_run = engine.loop.OpenRun(std::move(run_setup));
    EXPECT_TRUE(std::holds_alternative<EngineRun *>(opened_run));
    events.run = std::get<EngineRun *>(opened_run);
    owner->Attach(*events.run);
    engine.Settle();
  }
  ~DormantRig() { engine.loop.CloseRun(owner->id()); }
  DormantRig(const DormantRig &) = delete;
  DormantRig &operator=(const DormantRig &) = delete;

  RunLocalEvents events;  // declared before the store's rig: it outlives the store
  Rig rig;
  Engine engine;
  LoopOwnerRequests requests;
  Progress progress;
  StateSink sink;
  HistorySink records;
  std::unique_ptr<HistoryRecorder> history;
  std::unique_ptr<RunOwner> owner;
};

// OD-673: an attempt that neither waited nor sent a request, and that a Stop
// held, is recorded in full, not counted as an identical repeat. Such an
// attempt can be held in production: a value wait met when armed acts in the
// round after its entry (Run::Waiting, no OnLeafWaiting); when a failure
// pause of another branch, in the round of its entry, makes the tree dormant,
// it acts only in the tree's next step (StepQueued), after the facts the
// owner takes meanwhile: here a Stop's hold of its scope (UpdateHeldClock).
TEST(NodeAttemptHistory, AnAttemptThatNeverWaitedButAStopHeldIsRecordedInFullAndTheNextRepeatIsCounted) {
  DormantRig rig;
  rig.engine.AdvanceAndSettle(kSecond / 10, 15);  // the timers end at 0.5, 1.0 and 1.5 s
  // `c` failed and holds the tree dormant; `w`'s third attempt was entered
  // in that round and has not acted yet.
  ASSERT_EQ(rig.owner->state(), RunState::kInterventionRequired);
  ASSERT_EQ(rig.owner->NodeStatuses().at("w"), "running");
  // 3 recorded (the first); 7, identical, not: `w`'s attempts are instant
  // (no wait, no request of their own).
  ASSERT_EQ(RecordedPairs(rig.records, "w"), (std::vector<std::pair<std::string, double>>{{"w", 3.0}}));
  // A Stop holds `w`'s scope: the dormant tree steps `w` once the owner took
  // the hold; it succeeds, identical to attempt 3, and is recorded in full.
  PostStopHold(rig.engine, {0}, 2);
  EXPECT_EQ(RecordedPairs(rig.records, "w"),
            (std::vector<std::pair<std::string, double>>{{"w", 3.0}, {"w", 11.0}}));
  // The hold released, `ok` set and `c` retried: the tree runs again; `w`'s
  // fourth attempt, unheld and identical to 11, is counted.
  PostStopHold(rig.engine, {}, 3);
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.rig.store->WriteInput("ok", IntegerValue(1), OperatorOrigin())));
  const auto offers = rig.owner->Offers();
  ASSERT_EQ(offers.size(), 1U);
  rig.owner->Post(RunCommand{1U, RunCommandKind::kApplyRecoveryAction,
                             RecoveryActionRequest{"0123456789abcdef0123456789abcdef", "", offers[0].offer_id,
                                                   offers[0].offer_revision, "retry_runtime_step", std::nullopt}});
  rig.engine.Settle();
  rig.engine.AdvanceAndSettle(kSecond / 10, 6);  // `t`, entered at the retry, then `w`'s fourth attempt
  ASSERT_EQ(rig.owner->state(), RunState::kSucceeded);
  // 7 counted, and the fourth attempt (against 11).
  EXPECT_EQ(RecordedPairs(rig.records, "w"),
            (std::vector<std::pair<std::string, double>>{{"w", 3.0}, {"w", 11.0}}));
  EXPECT_EQ(CountedSucceeded(rig.records, "w"), 2.0);
}

// Two nodes of their own hold scopes run side by side; a Stop holds only
// `n`'s scope: its attempt is recorded in full, `m`'s identical repeats are
// still counted. Attempt ids: n 1, m 2, n 3, m 4, n 5, m 6 (entered in
// child order).
TEST(NodeAttemptHistory, AStopHoldOfOneScopeDoesNotHoldTheOtherScopesAttempt) {
  KindRig rig("timer", {{"duration_s", Num(0.5)}}, {}, 3, {}, true);
  rig.engine.AdvanceAndSettle(kSecond / 10, 6);  // n 1 and m 2 recorded; n 3 and m 4 running
  PostStopHold(rig.engine, {0}, 2);  // n's scope only (node id index 0) ...
  PostStopHold(rig.engine, {}, 3);   // ... released at the same Program time
  rig.engine.AdvanceAndSettle(kSecond / 10, 30);
  ASSERT_EQ(rig.owner->state(), RunState::kSucceeded);
  // n: 1 (the first), 3 (held), 5 counted; m: 2 (the first), 4 and 6 counted.
  EXPECT_EQ(RecordedPairs(rig.records),
            (std::vector<std::pair<std::string, double>>{{"n", 1.0}, {"m", 2.0}, {"n", 3.0}}));
  EXPECT_EQ(CountedSucceeded(rig.records, "n"), 1.0);
  EXPECT_EQ(CountedSucceeded(rig.records, "m"), 2.0);
}

}  // namespace
}  // namespace manyforge::program_engine::test
