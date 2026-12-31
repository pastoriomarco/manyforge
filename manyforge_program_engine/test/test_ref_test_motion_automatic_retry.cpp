// S2.8: reference tests of manyforge_behavior/tests/test_motion_automatic_retry.py
// (reference test area "Node semantics"), ported to S2.3's motion
// action (node_actions.cpp MotionAction) and, where the reference's outcome
// is the run owner's (a held failure, a preempted node under a pause
// policy), to S2.4's run owner. Each keeps its reference's expected result;
// the mechanism words drop: the runner's owner reads and rereads (D17: the
// assessment is pushed with the request, before its result), the close
// (the owner's bookkeeping after the result, contract §3.2; a completed
// operation the Kernel retires itself, OD-450) and the cancel (which closes a cancelled request at its
// element). A fake link answers by hand; Program time is set by the test;
// no sleep.

#include "engine_test_support.hpp"
#include "node_action_test_support.hpp"
#include "typed_values_support.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"
#include "manyforge_program_engine/run_owner.hpp"

#include <manyforge_deployment/program_value_path.hpp>

#include <algorithm>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;
using EngineRun = ::manyforge::program_engine::Run;

// --- Leaf helpers. ---

[[nodiscard]] KeyDeclaration OutcomeKey(const std::string &id = "n1") {
  return Key(NodeOutcomeKey(id), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)));
}

[[nodiscard]] std::string OutcomeOf(const ValueStore &store, const std::string &id = "n1") {
  return std::get<CanonicalValue>(store.Read(NodeOutcomeKey(id))).as_string();
}

[[nodiscard]] Object MoveParameters() {
  return {{"target", Target()},
          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
          {"goal", Pose()},
          {"velocity_scale", Num(1.0)},
          {"acceleration_scale", Num(1.0)},
          {"planning_timeout_s", Num(2.0)},
          {"execution_timeout_s", Num(10.0)},
          {"automatic_retries", Num(3.0)},
          {"automatic_retry_delay_s", Num(1.0)},
          {"preempted_result", Text("failure")}};
}

/// `parameters` with `name` set to `value` (replaced or added).
[[nodiscard]] Object With(Object parameters, const std::string &name, CanonicalValue value) {
  for (auto &[member, current] : parameters)
    if (member == name) {
      current = std::move(value);
      return parameters;
    }
  parameters.emplace_back(name, std::move(value));
  return parameters;
}

/// A goal stated in the base frame (a relative goal must be, MotionAction).
[[nodiscard]] Object RelativeMove() {
  Object goal = Pose().as_object();
  for (auto &[member, value] : goal)
    if (member == "frame_ref")
      value = Obj({{"kind", Text("target_frame")},
                   {"frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})}});
  return With(MoveParameters(), "goal", Obj(std::move(goal)));
}

[[nodiscard]] Object InterruptParameters(Object extra = {}) {
  // Move until signal and Probe search have no automatic retry and no
  // preempted_result (node_parameters.fbs MotionMoveUntilSignalParameters).
  Object parameters;
  for (auto &member : MoveParameters())
    if (member.first != "automatic_retries" && member.first != "automatic_retry_delay_s" &&
        member.first != "preempted_result")
      parameters.push_back(std::move(member));
  parameters = With(std::move(parameters), "stop_mode", Text("soft_on_path"));
  for (auto &[name, value] : extra)
    parameters = With(std::move(parameters), name, value);
  return parameters;
}

/// The last request sent. An Enter that sent nothing fails the test here
/// (gtest reports the exception) instead of reading past the end.
[[nodiscard]] RequestRef LastSent(const FakeContext &context) {
  if (context.sent.empty())
    throw std::logic_error("no request was sent");
  return context.LastRef();
}

/// The pushed operation assessment (F4) with its retry eligibility.
[[nodiscard]] Object Assessment(const bool eligible = true, const std::string &status = "retry_ready",
                                const bool eligible_close = true,
                                const std::string &execution_state = "Failed",
                                const std::string &effect = "known_no_effect") {
  // The closed RecoveryClass has no `planning_failed`: `failed_validation`,
  // a class other than a Stop's, stands for it. The members not named here
  // take their neutral values (typed_values_support.hpp).
  // `resident` is a required member (l1_values.fbs OperationAssessmentValue):
  // the failed operation is still live until it is closed.
  return {{"resident", Flag(true)},
          {"recovery_assessment",
           Obj({{"recovery_class", Text("failed_validation")},
                {"status", Text(status)},
                {"execution_state", Text(execution_state)},
                {"eligible_close", Flag(eligible_close)},
                {"retry_eligibility",
                 Obj({{"eligible", Flag(eligible)},
                      {"cause", Text(eligible ? "planning_no_effect" : "not_eligible")},
                      {"effect", Text(effect)}})}})}};
}

[[nodiscard]] HeldEvent AssessmentOf(const RequestRef ref, Object assessment) {
  return CompleteFactOf(ref, "operation_assessment", std::move(assessment));
}

/// `assessment` (F4) with its recovery assessment's `name` set to `value`.
[[nodiscard]] Object WithRecovery(Object assessment, const std::string &name, CanonicalValue value) {
  for (auto &[member, current] : assessment)
    if (member == "recovery_assessment")
      current = Obj(With(current.as_object(), name, std::move(value)));
  return assessment;
}

/// A failed result with its operation's own typed error.
/// A result's operation preempted (`kind`) by operation `operation_id` of
/// node `node`: the members the node reads, the rest completed.
[[nodiscard]] CanonicalValue Preempted(const std::string &kind, const std::int64_t operation_id,
                                       const std::string &node) {
  return Obj({{"preemption", Obj({{"kind", Text(kind)},
                                  {"by", Obj({{"operation_id", Int(operation_id)},
                                              {"node_instance_id", Text(node)}})}})}});
}

[[nodiscard]] Object Failed(const std::string &code = "planning_failed", const std::string &outside = {},
                            Object details = {}) {
  Object error{{"code", Text(code)}, {"details", Obj(std::move(details))}};
  if (!outside.empty())
    error.emplace_back("external_text", Obj({{"text", Text(outside)}, {"cut", Flag(false)}}));
  return {{"outcome", Text("failed")}, {"terminal_error", Obj(std::move(error))}};
}

/// `result` with its operation in `operation_state`, its residency and its
/// participants, one per `(state, facts)`: the participant's own facts
/// (shared.fbs OperationState, OperationParticipant). The host writes
/// `resident` whenever it writes `operation` (execution_host_engine_elements.cpp:409-412).
[[nodiscard]] Object WithParticipants(Object result, const std::string &operation_state, const bool resident,
                                      const std::vector<std::pair<std::string, Object>> &participants) {
  CanonicalValue::Array items;
  std::int64_t ordinal = 0;
  for (const auto &[state, facts] : participants) {
    Object participant{{"participant_id", Obj({{"operation_id", Int(1)}, {"ordinal", Int(++ordinal)}})},
                       {"state", Text(state)}};
    for (const auto &member : facts)
      participant.push_back(member);
    items.push_back(Obj(std::move(participant)));
  }
  result = With(std::move(result), "resident", Flag(resident));
  return With(std::move(result), "operation",
              Obj({{"state", Text(operation_state)}, {"participants", CanonicalValue(std::move(items))}}));
}

/// A participant's terminal fact (shared.fbs ParticipantTerminalFact).
[[nodiscard]] std::pair<std::string, Object> ParticipantFact(const std::string &state, const std::string &kind,
                                                          const std::string &effect) {
  return {state, {{"terminal_fact", Obj({{"kind", Text(kind)}, {"effect", Text(effect)}})}}};
}

[[nodiscard]] HeldEvent RefusedWith(const RequestRef ref, std::string code, std::string outside,
                                    Object details = {}) {
  return RefusalFrame(ref.link, ref.request_id, std::move(code), std::move(details), std::nullopt, "kernel", outside);
}

/// The operation's closes after its result: a failed one closed
/// (`close_operation`, production_ports.py `_close_task`); a completed one
/// the Kernel retires itself (OD-450), so none is sent for it.
[[nodiscard]] std::size_t Acknowledged(const Rig &rig) {
  return static_cast<std::size_t>(std::count_if(rig.after.requests.begin(), rig.after.requests.end(),
                                                [](const SentRequest &r) {
                                                  return r.command == "acknowledge_completed" ||
                                                         r.command == "close_operation";
                                                }));
}

[[nodiscard]] const Object &PayloadOf(const SentRequest &submit) {
  const auto &operation = Member(submit.members, "operation").as_object();
  return Member(Member(operation, "participants").as_array()[0].as_object(), "payload").as_object();
}

/// The close before a retry (`close_operation`, the node's own request),
/// answered; then the retry waits its delay (v2_owner.py `_after_close`).
LeafStep AnswerClose(LeafAction &action, FakeContext &context, const bool accepted = true) {
  EXPECT_EQ(context.Last().command, "close_operation");
  return JudgeAct(action, context, CompleteResultOf(context, LastSent(context), {{"result", Obj({{"accepted", Flag(accepted)}})}}));
}

/// After the delay the retry's attention check (O5) is sent; its answer
/// sends the fresh submit.
LeafStep AnswerAttention(LeafAction &action, FakeContext &context) {
  EXPECT_EQ(context.Last().command, "check_program_node_motion_attention");
  return JudgeAct(action, context, CompleteResultOf(context, LastSent(context), {}));
}

/// Enters a move and fails it with `assessment` pushed first.
struct Move {
  explicit Move(Object parameters = MoveParameters(), const std::string &node_id = "motion.move_to_pose")
      : rig({OutcomeKey()}), action(rig.Make(node_id, std::move(parameters))), context(rig.Context()) {
    entered = action->Enter(context);
  }
  LeafStep Fail(Object assessment, Object result = Failed()) {
    const RequestRef ref = LastSent(context);
    EXPECT_TRUE(JudgeAct(*action, context, AssessmentOf(ref, std::move(assessment))).running());
    return JudgeAct(*action, context, CompleteResultOf(context, ref, std::move(result)));
  }
  /// An eligible failure: its close is sent and accepted; the retry waits.
  LeafStep FailAndClose(Object assessment, Object result = Failed()) {
    EXPECT_TRUE(Fail(std::move(assessment), std::move(result)).running());
    return AnswerClose(*action, context);
  }
  /// The delay ran out at `at`: the attention check, answered; the submit.
  LeafStep RetryAt(const Nanoseconds at) {
    context.now = at;
    EXPECT_TRUE(JudgeAct(*action, context, DeadlineReached{at}).running());
    return AnswerAttention(*action, context);
  }
  Rig rig;
  std::unique_ptr<LeafAction> action;
  FakeContext context;
  LeafStep entered{LeafStep::Succeeded()};
};

// --- Owner helpers (a copy of test_run_owner.cpp's rig: two motion nodes,
// `tool_move` under the authored recovery policy). ---

[[nodiscard]] Object OwnerMove() {
  return {{"target", Target()},
          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
          {"goal", Pose()},
          {"preempted_result", Text("failure")}};
}

[[nodiscard]] NodeSpec MotionLeaf(const std::string &id) {
  NodeSpec node;
  node.node_instance_id = id;
  node.node_id = "motion.move_to_pose";
  node.kind = NodeKind::kLeaf;
  return node;
}

class Progress final : public CommandProgress {
 public:
  void OnStep(const std::uint64_t row, const std::string_view step) override { steps[row].emplace_back(step); }
  void OnEnded(const std::uint64_t row, std::optional<TypedError> refusal) override {
    ended[row] = std::move(refusal);
  }
  std::map<std::uint64_t, std::vector<std::string>> steps;
  std::map<std::uint64_t, std::optional<TypedError>> ended;
};

class StateSink final : public RunStateSink {
 public:
  void OnRunChanged(RunId) override { ++changes; }
  void OnRunEnded(RunId, const RunState state) override { ended = state; }
  std::size_t changes{0U};
  std::optional<RunState> ended;
};

const std::vector<std::string> kNodes{"arm_move", "tool_move"};

struct OwnerRig {
  explicit OwnerRig(const RecoveryPolicy tool_policy)
      : rig({OutcomeKey("arm_move"), OutcomeKey("tool_move")}), requests(engine.loop) {
    RunOwnerSetup setup;
    setup.program_run_id = 7U;
    setup.node_ids = kNodes;
    OwnedLeaf arm;
    arm.node_id = "motion.move_to_pose";
    arm.groups = {"arm"};
    arm.hold_scope = "arm_move";
    arm.motion = true;
    OwnedLeaf tool = arm;
    tool.groups = {"tools"};
    tool.hold_scope = "tool_move";
    tool.recovery_policy = tool_policy;
    tool.intervention_stop_scope = {"arm", "tools"};
    setup.leaves = {{"arm_move", arm}, {"tool_move", tool}};
    setup.groups = {{"arm", {"arm_move"}}, {"tools", {"tool_move"}}};
    setup.store = rig.store.get();
    owner = std::make_unique<RunOwner>(std::move(setup), requests, keys, progress, sink);
    owner->ReserveRows(rig.services.capacities);  // as a run start (OD-511)
    rig.services.held = owner.get();
    rig.services.rows = owner.get();  // OD-513 (14)
    rig.services.after_result = owner.get();
    rig.services.questions = owner.get();
    rig.services.evidence = owner.get();
    rig.Register("motion.move_to_pose", OwnerMove(), "arm_move");
    rig.Register("motion.move_to_pose", OwnerMove(), "tool_move");
    RunSetup run_setup;
    run_setup.program_run_id = 7U;
    run_setup.root = Parallel("root", "all", {MotionLeaf("arm_move"), MotionLeaf("tool_move")});
    run_setup.leaves = rig.factory.get();
    run_setup.observer = owner.get();
    run_setup.holds = owner.get();
    auto opened = engine.loop.OpenRun(std::move(run_setup));
    EXPECT_TRUE(std::holds_alternative<EngineRun *>(opened));
    run = std::get<EngineRun *>(opened);
    owner->Attach(*run);
    engine.Settle();
  }

  [[nodiscard]] std::size_t SentCount(const std::string &command) const {
    return static_cast<std::size_t>(std::count_if(engine.host.sent.begin(), engine.host.sent.end(),
                                                  [&](const SentRequest &r) { return r.command == command; }));
  }
  [[nodiscard]] std::uint64_t Submit(const std::string &node) const {
    std::uint64_t id = 0U;
    for (const auto &request : engine.host.sent)
      if (request.command == "submit" && request.node.has_value() && request.node->node_instance_id == node)
        id = request.request_id;
    return id;
  }
  [[nodiscard]] std::size_t Submits(const std::string &node) const {
    std::size_t count = 0U;
    for (const auto &request : engine.host.sent)
      count += request.command == "submit" && request.node.has_value() && request.node->node_instance_id == node;
    return count;
  }
  /// The submit's `accepted`, once (the Kernel's order: accepted, then its
  /// operation facts and result; EventLoop::Admit holds it).
  void Accept(const std::uint64_t request) {
    if (!accepted.insert(request).second)
      return;
    const SentRequest *sent = engine.host.Find(request);
    ASSERT_NE(sent, nullptr);
    const RequestRef ref{LinkId::kExecutionHost, request};
    Deliver(engine.loop,
            AcceptedOf(ref, sent->arm,
                       completion::Completed(completion::ArmTable("L1Accepted", sent->arm), {})));
  }
  void PushAssessment(const std::uint64_t request, Object value) {
    Accept(request);
    Deliver(engine.loop, CompleteFactOf(RequestRef{LinkId::kExecutionHost, request}, "operation_assessment",
                                        std::move(value)));
    engine.Settle();
  }
  void Result(const std::uint64_t request, Object value) {
    Accept(request);
    const SentRequest *sent = engine.host.Find(request);
    ASSERT_NE(sent, nullptr);
    Deliver(engine.loop, CompleteResultFrame(LinkId::kExecutionHost, request, sent->arm, std::move(value)));
    engine.Settle();
  }

  // The rig (and its store) outlives the loop, whose runs' node actions
  // release their store watches when they are destroyed.
  Rig rig;
  Engine engine;
  LoopOwnerRequests requests;
  RunnerKeyMinter keys;
  Progress progress;
  StateSink sink;
  std::unique_ptr<RunOwner> owner;
  EngineRun *run{nullptr};
  std::set<std::uint64_t> accepted;
};

/// A held failure keeps its operation live: the owner holds the node
/// (R4) and nothing closes the failed operation.
void ExpectHeldWithTheOperationLive(OwnerRig &rig) {
  EXPECT_EQ(rig.owner->state(), RunState::kInterventionRequired);
  EXPECT_EQ(rig.Submits("tool_move"), 1U);
  EXPECT_EQ(rig.SentCount("acknowledge_completed"), 0U);
  EXPECT_EQ(rig.SentCount("close_operation"), 0U);  // the close waits for Continue
}

// ===========================================================================
// Automatic retry, close and the held failure.
// ===========================================================================

[[nodiscard]] Object CollisionAssessment(bool close = true) {
  auto row = WithRecovery(Assessment(true, "retry_ready", close, "Stopped"),
                          "recovery_class", Text("runtime_collision"));
  row = WithRecovery(std::move(row), "assessment_revision", Int(6));
  return WithRecovery(std::move(row), "retry_eligibility",
                      Obj({{"eligible", Flag(true)}, {"cause", Text("collision_stop_nominal")},
                           {"effect", Text("effect_observed")}}));
}

[[nodiscard]] Object CollisionResult() {
  return WithParticipants({{"outcome", Text("interrupted")},
                           {"terminal_error", Obj({{"code", Text("operation_stopped")}, {"details", Obj({})}})}},
                          "stopped", true, {ParticipantFact("stopped", "preempted_by_addressed_stop", "effect_settled")});
}

TEST(MotionAutomaticRetryReference, OnlyAnAcceptedRetryCloseReportsTheFailedSubmitWithinTheAttempt) {
  struct Observer final : RunObserver {
    void OnAutomaticRetry(const NodeAttempt &attempt, const NodeFailure &failure, std::uint64_t number,
                          std::uint64_t limit, const link::RejectedPose *pose) override {
      EXPECT_EQ(pose, nullptr);
      ++retries;
      EXPECT_EQ(attempt, (NodeAttempt{7U, "n1", 1U}));
      EXPECT_EQ(number, retries);
      EXPECT_EQ(limit, 3U);
      EXPECT_EQ(failure.code(), "planning_failed");
      const auto *details = failure.error().details_as_planning_failure();
      ASSERT_NE(details, nullptr);
      ASSERT_NE(details->capability(), nullptr);
      EXPECT_EQ(details->capability()->string_view(), "planning.ik.single_shot");
    }
    void OnLeafFinished(const NodeAttempt &, LeafEnd, bool, const NodeFailure *, AttemptInputs *) override {
      ++finished;
    }
    std::uint64_t retries{};
    std::size_t finished{};
  } observer;
  Rig rig({OutcomeKey()});
  Engine engine;
  RunSetup setup;
  setup.program_run_id = 7U;
  setup.root = MotionLeaf("n1");
  setup.leaves = &rig.Register("motion.move_to_pose", MoveParameters(), "n1");
  setup.observer = &observer;
  ASSERT_TRUE(std::holds_alternative<EngineRun *>(engine.loop.OpenRun(std::move(setup))));
  engine.Settle();
  const auto answer = [&](std::string_view command, Object result) {
    ASSERT_FALSE(engine.host.sent.empty());
    const auto &sent = engine.host.sent.back();
    ASSERT_EQ(sent.command, command);
    const RequestRef ref{sent.link, sent.request_id};
    if (command == "submit") {
      Deliver(engine.loop, CompleteAcceptedFrame(ref, sent.arm));
      Deliver(engine.loop, AssessmentOf(ref, Assessment()));
    }
    Deliver(engine.loop, CompleteResultFrame(ref.link, ref.request_id, sent.arm, std::move(result)));
    engine.Settle();
  };
  for (std::uint64_t prior = 0U; prior < 3U; ++prior) {
    answer("submit", Failed("planning_failed", {}, {{"capability", Text("planning.ik.single_shot")}}));
    EXPECT_EQ(observer.retries, prior);
    EXPECT_EQ(observer.finished, 0U);
    const bool accepted = prior < 2U;
    answer("close_operation", {{"result", Obj({{"accepted", Flag(accepted)}})}});
    if (accepted) {
      EXPECT_EQ(observer.retries, prior + 1U);
      EXPECT_EQ(observer.finished, 0U);
      engine.AdvanceAndSettle(kSecond);
      answer("check_program_node_motion_attention", {});
    }
  }
  EXPECT_EQ(observer.retries, 2U);
  EXPECT_EQ(observer.finished, 1U);
}

TEST(MotionAutomaticRetryReference, NominalCollisionClosesThenReplansForEitherAssessmentOrder) {
  for (const bool result_first : {false, true}) {
    Move move(With(MoveParameters(), "automatic_retries", Num(1.0)));
    if (result_first) {
      const auto submit = LastSent(move.context);
      ASSERT_TRUE(JudgeAct(*move.action, move.context,
                           CompleteResultOf(move.context, submit, CollisionResult())).running());
      EXPECT_EQ(move.context.sent.size(), 1U);
      ASSERT_TRUE(JudgeAct(*move.action, move.context, AssessmentOf(submit, CollisionAssessment())).running());
    } else {
      ASSERT_TRUE(move.Fail(CollisionAssessment(), CollisionResult()).running());
    }
    // The retry was decided on this assessment, so its close names it.
    EXPECT_EQ(Member(move.context.Last().members, "expected_assessment_revision"), Int(6));
    const auto waiting = AnswerClose(*move.action, move.context);
    ASSERT_TRUE(waiting.running());
    ASSERT_TRUE(waiting.wait()->deadline().has_value());
    EXPECT_EQ(*waiting.wait()->deadline(), kSecond);
    ASSERT_TRUE(move.RetryAt(kSecond).running());
    EXPECT_EQ(move.context.Last().command, "submit");
    // A planning failure shares the attempt consumed by this collision.
    EXPECT_TRUE(move.Fail(Assessment()).failed());
  }
}

TEST(MotionAutomaticRetryReference, CollisionNeedsClosePermissionAndAcceptedClose) {
  Move denied;
  EXPECT_TRUE(denied.Fail(CollisionAssessment(false), CollisionResult()).interrupted());
  EXPECT_EQ(denied.context.sent.size(), 1U);
  Move refused;
  ASSERT_TRUE(refused.Fail(CollisionAssessment(), CollisionResult()).running());
  const auto failure = AnswerClose(*refused.action, refused.context, false);
  ASSERT_TRUE(failure.failed());
  EXPECT_EQ(failure.failure()->code(), "operation_stopped");
  EXPECT_EQ(refused.context.sent.size(), 2U);
}

// A Stop for a lost robot state contains the motion (execution Stopped), and
// the Kernel ends the operation itself for intervention, with Reset as the
// only way on. The move fails with that cause; it never waits for another
// assessment, whichever of the two arrives first.
TEST(MotionAutomaticRetryReference, AContainedStopThatNeedsInterventionFailsTheMoveAtOnce) {
  const auto assessment = [](const std::string &status) {
    auto row = WithRecovery(Assessment(false, status, false, "Stopped", "effect_uncertain"), "recovery_class",
                            Text("runtime_collision"));
    row.emplace_back("operation", Obj({{"state", Text("intervention_required")}}));
    return row;
  };
  const auto result = [] {
    return WithParticipants(Failed("runtime_monitor_observation_lost", {}, {{"caused_by", CanonicalValue()}}),
                            "intervention_required", true,
                            {ParticipantFact("intervention_required", "preempted_by_addressed_stop", "effect_settled")});
  };
  for (const bool result_first : {false, true}) {
    Move move;
    std::optional<LeafStep> step;
    if (result_first) {
      const auto submit = LastSent(move.context);
      ASSERT_TRUE(JudgeAct(*move.action, move.context, CompleteResultOf(move.context, submit, result())).running());
      // The motion's own cleanup still runs: not decided yet.
      ASSERT_TRUE(JudgeAct(*move.action, move.context, AssessmentOf(submit, assessment("waiting"))).running());
      step = JudgeAct(*move.action, move.context, AssessmentOf(submit, assessment("reset_required")));
    } else {
      step = move.Fail(assessment("reset_required"), result());
    }
    ASSERT_TRUE(step->failed()) << result_first;
    EXPECT_EQ(step->failure()->code(), "runtime_monitor_observation_lost");
    EXPECT_EQ(Acknowledged(move.rig), 0U);
    EXPECT_EQ(move.context.sent.size(), 1U);  // neither retried nor closed
  }
}

TEST(MotionAutomaticRetryReference, NoCollisionRetryWithZeroBudgetOrWhenEndedDuringDelay) {
  Move disabled(With(MoveParameters(), "automatic_retries", Num(0.0)));
  ASSERT_TRUE(disabled.Fail(CollisionAssessment(), CollisionResult()).running());
  EXPECT_TRUE(AnswerClose(*disabled.action, disabled.context).interrupted());
  EXPECT_EQ(disabled.context.sent.size(), 2U);
  Move ending;
  ASSERT_TRUE(ending.FailAndClose(CollisionAssessment(), CollisionResult()).running());
  EXPECT_TRUE(ending.action->End(ending.context).ended());
  EXPECT_EQ(ending.context.sent.size(), 2U);
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_ineligible_failure_with_an_authored_pause_holds_the_operation_live
TEST(MotionAutomaticRetryReference, IneligibleFailureWithAnAuthoredPauseHoldsTheOperationLive) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.PushAssessment(rig.Submit("tool_move"), Assessment(false));
  rig.Result(rig.Submit("tool_move"), Failed());
  ExpectHeldWithTheOperationLive(rig);  // paused for the operator, not retried
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_ineligible_failure_closes_before_failure_returns_to_the_tree
TEST(MotionAutomaticRetryReference, IneligibleFailureClosesBeforeFailureReturnsToTheTree) {
  Move move;
  const LeafStep failed = move.Fail(Assessment(false));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "planning_failed");
  EXPECT_EQ(Acknowledged(move.rig), 1U);  // closed in the step of the result
  EXPECT_EQ(move.context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_a_failure_held_by_the_nodes_own_policy_keeps_its_operation_live
TEST(MotionAutomaticRetryReference, AFailureHeldByTheNodesOwnPolicyKeepsItsOperationLive) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.PushAssessment(rig.Submit("tool_move"), Assessment(false));
  rig.Result(rig.Submit("tool_move"), Failed());
  ExpectHeldWithTheOperationLive(rig);
  EXPECT_EQ(rig.owner->Offers().size(), 1U);
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_an_operation_not_eligible_to_close_is_retained_and_never_retried
TEST(MotionAutomaticRetryReference, AnOperationNotEligibleToCloseIsRetainedAndNeverRetried) {
  Move move;
  const LeafStep failed = move.Fail(Assessment(true, "retry_ready", false));
  EXPECT_TRUE(failed.failed());  // retry needs the close; Reset releases it
  EXPECT_EQ(Acknowledged(move.rig), 0U);
  EXPECT_EQ(move.context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_a_refused_close_before_the_wait_returns_the_failure_retained
// The close is the owner's bookkeeping now; the outcome kept: an eligible
// failure is not retried until its close is known to have succeeded.
TEST(MotionAutomaticRetryReference, ARefusedCloseBeforeTheWaitReturnsTheFailureRetained) {
  Move move;
  const LeafStep step = move.Fail(Assessment());
  // The close has no answer yet: no retry wait is armed on it.
  ASSERT_TRUE(step.running());
  EXPECT_FALSE(step.wait()->deadline().has_value());
  ASSERT_EQ(move.context.sent.size(), 2U);
  // Refused: the failure returns, its operation retained; no retry.
  const LeafStep failed = AnswerClose(*move.action, move.context, false);
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "planning_failed");
  EXPECT_EQ(move.context.sent.size(), 2U);
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_the_item_seven_grammar_applies_to_the_resolved_attempt
// (the four parameters): a relative move retries only with a target
// reference; the mode is the resolved one.
TEST(MotionAutomaticRetryReference, TheItemSevenGrammarAppliesToTheResolvedAttempt) {
  const auto retried = [](const Object &parameters) {
    Move move(parameters);
    EXPECT_TRUE(move.entered.running());
    const LeafStep step = move.Fail(Assessment());
    // Retried: its close is sent first; not retried: nothing more.
    EXPECT_EQ(move.context.sent.size(), step.running() ? 2U : 1U);
    return step.running();
  };
  // `target_reference` is omittable, not nullable (node_parameters.fbs
  // MotionMoveToPoseParameters): no reference is its absence.
  EXPECT_FALSE(retried(With(RelativeMove(), "target_mode", Text("relative"))));
  EXPECT_TRUE(retried(With(With(RelativeMove(), "target_mode", Text("relative")), "target_reference",
                           Obj({{"type", Text("scene_resource")}, {"scene_resource_id", Text("table")}}))));

  // The mode from a value source, resolved relative.
  Rig rig({OutcomeKey(), Key("mode", "string", KeyAccess::kReadWrite, Text("relative"))});
  // The `target_mode` value source (a blackboard key), compiled as the
  // capture compiles it (test_node_preview.cpp KeySource).
  SourcedParameter mode;
  mode.path = "target_mode";
  mode.target = CompileValuePath(link::NodeParameters::motion_move_to_pose,
                                 deployment::parse_value_path("target_mode")).value();
  mode.parameter = ParameterIndex(link::NodeParameters::motion_move_to_pose, "target_mode").value();
  mode.kind = SourceKind::kBlackboardKey;
  mode.reference = "mode";
  mode.value_type = link::ProgramValueType::string_;
  auto action = rig.Make("motion.move_to_pose", With(RelativeMove(), "target_mode", Text("absolute")), "n1", {mode});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_TRUE(JudgeAct(*action, context, AssessmentOf(LastSent(context), Assessment())).running());
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, LastSent(context), Failed())).failed());
  EXPECT_EQ(context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_relative_joint_move_is_never_retried
TEST(MotionAutomaticRetryReference, RelativeJointMoveIsNeverRetried) {
  Object parameters = MoveParameters();
  parameters = With(std::move(parameters), "goal",
                    Arr({Obj({{"joint_name", Text("joint1")}, {"position_rad", Num(0.1)}})}));
  parameters = With(std::move(parameters), "target_mode", Text("relative"));
  Move move(parameters, "motion.move_to_joint_target");
  ASSERT_TRUE(move.entered.running());
  EXPECT_TRUE(move.Fail(Assessment()).failed());
  EXPECT_EQ(move.context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_delay_counts_on_the_program_clock_and_stands_still_while_halted
// The leaf counts Program time; while halted the run's Program clock
// stands still (test_program_clock), so a Halt adds nothing to the delay.
TEST(MotionAutomaticRetryReference, DelayCountsOnTheProgramClockAndStandsStillWhileHalted) {
  Move move;
  ASSERT_TRUE(move.FailAndClose(Assessment()).running());
  move.context.now = kSecond * 3 / 4;  // 0.75 s of Program time
  const LeafStep early = JudgeAct(*move.action, move.context, DeadlineReached{move.context.now});
  ASSERT_TRUE(early.running());
  EXPECT_EQ(move.context.sent.size(), 2U);  // the submit and its close
  ASSERT_TRUE(early.wait()->deadline().has_value());
  EXPECT_EQ(*early.wait()->deadline(), kSecond);
  EXPECT_TRUE(move.RetryAt(kSecond).running());
  ASSERT_EQ(move.context.sent.size(), 4U);  // the attention check, then the fresh submit
  EXPECT_EQ(move.context.Last().command, "submit");
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_operator_stop_hold_pauses_the_wait_and_a_release_restarts_the_budget
TEST(MotionAutomaticRetryReference, OperatorStopHoldPausesTheWaitAndAReleaseRestartsTheBudget) {
  Move move(With(MoveParameters(), "automatic_retries", Num(1.0)));
  ASSERT_TRUE(move.FailAndClose(Assessment()).running());
  move.rig.held.held = 5 * kSecond;  // the Stop holds the node for five seconds
  move.context.now = 5 * kSecond + kSecond / 2;
  EXPECT_TRUE(JudgeAct(*move.action, move.context, DeadlineReached{move.context.now}).running());
  EXPECT_EQ(move.context.sent.size(), 2U);  // still waiting: the submit and its close
  EXPECT_TRUE(move.RetryAt(6 * kSecond).running());  // 1.0 s of Program time outside the hold
  ASSERT_EQ(move.context.sent.size(), 4U);
  EXPECT_EQ(move.context.Last().command, "submit");
  // The Resume's new attempt has its full budget again: one more retry.
  auto again = move.rig.Again();
  auto context = move.rig.Context();
  ASSERT_TRUE(again->Enter(context).running());
  ASSERT_TRUE(JudgeAct(*again, context, AssessmentOf(LastSent(context), Assessment())).running());
  EXPECT_TRUE(JudgeAct(*again, context, CompleteResultOf(context, LastSent(context), Failed())).running());
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_operator_retry_after_exhaustion_starts_a_new_series_with_the_full_budget
TEST(MotionAutomaticRetryReference, OperatorRetryAfterExhaustionStartsANewSeriesWithTheFullBudget) {
  Move move(With(With(MoveParameters(), "automatic_retries", Num(1.0)), "automatic_retry_delay_s", Num(0.0)));
  ASSERT_TRUE(move.FailAndClose(Assessment()).running());
  ASSERT_TRUE(move.RetryAt(0).running());
  ASSERT_EQ(move.context.sent.size(), 4U);  // submit, close, attention, submit
  EXPECT_TRUE(move.Fail(Assessment()).failed());  // exhausted
  // The operator's Retry is a new attempt: a new series, the full budget.
  auto again = move.rig.Again();
  auto context = move.rig.Context();
  ASSERT_TRUE(again->Enter(context).running());
  ASSERT_TRUE(JudgeAct(*again, context, AssessmentOf(LastSent(context), Assessment())).running());
  ASSERT_TRUE(JudgeAct(*again, context, CompleteResultOf(context, LastSent(context), Failed())).running());
  ASSERT_TRUE(AnswerClose(*again, context).running());
  ASSERT_TRUE(JudgeAct(*again, context, DeadlineReached{0}).running());
  ASSERT_TRUE(AnswerAttention(*again, context).running());
  EXPECT_TRUE(JudgeAct(*again, context, CompleteResultOf(context, LastSent(context), {{"outcome", Text("succeeded")}})).succeeded());
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_a_resident_operation_with_an_eligible_close_still_closes
TEST(MotionAutomaticRetryReference, AResidentOperationWithAnEligibleCloseStillCloses) {
  Move move;
  Object assessment = Assessment(false);
  assessment.emplace_back("resident", Flag(true));
  const LeafStep failed = move.Fail(std::move(assessment));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "planning_failed");
  EXPECT_EQ(Acknowledged(move.rig), 1U);
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_a_run_ending_during_a_retry_wait_has_nothing_resident_to_report
TEST(MotionAutomaticRetryReference, ARunEndingDuringARetryWaitHasNothingResidentToReport) {
  Move move;
  ASSERT_TRUE(move.FailAndClose(Assessment()).running());  // closed; the retry waits
  EXPECT_TRUE(move.action->End(move.context).ended());
  EXPECT_EQ(move.context.sent.size(), 2U);  // the submit and its close; no cancel
  EXPECT_EQ(Acknowledged(move.rig), 0U);
}

// CHANGED-BY D4
// test_motion_automatic_retry.py::test_an_abandoned_active_move_is_cancelled_then_closed_before_a_new_execute
// D4: the abandoned move waits for its settled Stop assessment, closes it,
// and waits for the close answer before ending interrupted.
TEST(MotionAutomaticRetryReference, AnAbandonedActiveMoveIsCancelledThenClosedBeforeANewExecute) {
  Move move;
  const RequestRef submit = LastSent(move.context);
  const EndResult ending = move.action->End(move.context);
  ASSERT_FALSE(ending.ended());  // its Stop still settles
  ASSERT_EQ(move.context.sent.size(), 2U);
  EXPECT_EQ(move.context.Last().command, "cancel");
  EXPECT_TRUE(JudgeAct(*move.action, move.context, CompleteResultOf(move.context, LastSent(move.context), {})).running());
  ASSERT_TRUE(
      JudgeAct(*move.action, move.context, CompleteResultOf(move.context, submit, {{"outcome", Text("interrupted")}})).running());
  ASSERT_TRUE(JudgeAct(*move.action, move.context, AssessmentOf(submit, Assessment(true, "retry_ready", true, "Stopped")))
                  .running());
  ASSERT_EQ(move.context.Last().command, "close_operation");
  EXPECT_TRUE(
      JudgeAct(*move.action, move.context, CompleteResultOf(move.context, LastSent(move.context), {{"result", Obj({{"accepted", Flag(true)}})}}))
          .interrupted());
  auto again = move.rig.Again();
  auto context = move.rig.Context();
  ASSERT_TRUE(again->Enter(context).running());
  EXPECT_EQ(context.Last().command, "submit");
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_an_abandoned_move_not_eligible_to_close_is_left_for_reset
// Nothing closes it besides the cancel: no acknowledgement follows.
TEST(MotionAutomaticRetryReference, AnAbandonedMoveNotEligibleToCloseIsLeftForReset) {
  Move move;
  const RequestRef submit = LastSent(move.context);
  ASSERT_FALSE(move.action->End(move.context).ended());
  ASSERT_TRUE(JudgeAct(*move.action, move.context, AssessmentOf(submit, Assessment(false, "retry_ready", false, "Stopped")))
                  .running());
  EXPECT_TRUE(JudgeAct(*move.action, move.context, CompleteResultOf(move.context, submit, {{"outcome", Text("interrupted")}}))
                  .interrupted());
  EXPECT_EQ(Acknowledged(move.rig), 0U);
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_a_logically_preempted_move_ends_with_the_default_failure_and_its_outcome
TEST(MotionAutomaticRetryReference, ALogicallyPreemptedMoveEndsWithTheDefaultFailureAndItsOutcome) {
  Move move;
  const LeafStep failed = JudgeAct(*move.action,
      move.context,
      CompleteResultOf(move.context, LastSent(move.context),
               {{"outcome", Text("preempted")},
                // OD-498 (a): the winner is read from the result's `operation.preemption.by`.
                {"operation", Preempted("preempted", 2, "other")}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "motion_preempted");
  // OD-498 (a): the details name the winner from `operation.preemption.by`.
  const Object details = PresentedDetails(*failed.failure());
  ASSERT_TRUE(Member(details, "by").is_object());
  EXPECT_EQ(Member(Member(details, "by").as_object(), "node_instance_id"), Text("other"));
  EXPECT_EQ(OutcomeOf(*move.rig.store), "preempted");
  EXPECT_EQ(move.context.sent.size(), 1U);  // nothing cancelled
  EXPECT_EQ(Acknowledged(move.rig), 0U);    // the Kernel owns the handover
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_a_newcomer_refused_by_priority_ends_at_once_with_its_configured_result
TEST(MotionAutomaticRetryReference, ANewcomerRefusedByPriorityEndsAtOnceWithItsConfiguredResult) {
  Move move;
  const LeafStep failed = JudgeAct(*move.action,
      move.context,
      CompleteResultOf(move.context, LastSent(move.context),
               {{"outcome", Text("refused_by_priority")},
                // OD-498 (a): the winner is read from the result's `operation.preemption.by`.
                {"operation", Preempted("preempted", 1, "winner")}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "refused_by_priority");
  // The winner is named, read from the result's `operation.preemption.by`
  // (OD-498 (a)), as the typed details' `winner_*` members
  // (error_details.yaml `refused_by_priority`).
  const Object details = PresentedDetails(*failed.failure());
  EXPECT_EQ(Member(details, "winner_node_instance_id"), Text("winner"));
  EXPECT_EQ(Member(details, "winner_operation_id"), IntegerValue(1));
  EXPECT_EQ(move.context.sent.size(), 1U);
  EXPECT_EQ(OutcomeOf(*move.rig.store), "refused_by_priority");
}

// OD-498 (a) G3-1 (owed by E-wave2): each restored motion outcome, its
// pending descriptor (what Act applies while the tree is not scheduled,
// decision 143) and its node result.
struct JudgedOutcome {
  explicit JudgedOutcome(Object result) {
    EXPECT_TRUE(move.entered.running());
    const HeldEvent event = CompleteResultOf(move.context, LastSent(move.context), std::move(result));
    judged = Judge(*move.action, move.context, event);
    pending = move.action->Pending();
    step = move.action->Act(move.context);
  }
  Move move;
  bool judged{false};
  std::optional<PendingEffect> pending;
  LeafStep step{LeafStep::Succeeded()};
};

TEST(MotionAutomaticRetryReference, HeldBeforeAdmissionIsNotStartedWithItsPendingDescriptor) {
  JudgedOutcome held({{"outcome", Text("held_before_admission")}});
  EXPECT_TRUE(held.judged);
  ASSERT_TRUE(held.pending.has_value());
  EXPECT_EQ(held.pending->kind, PendingEffectKind::kResultReady);
  EXPECT_EQ(held.pending->outcome, PendingOutcome::kNotStarted);
  EXPECT_EQ(held.pending->code, "program_node_stop_fence_active");
  ASSERT_TRUE(held.step.not_started());
  EXPECT_EQ(held.step.failure()->code(), "program_node_stop_fence_active");
  EXPECT_EQ(held.move.context.sent.size(), 1U);  // nothing cancelled or closed
  EXPECT_EQ(Acknowledged(held.move.rig), 0U);
}

TEST(MotionAutomaticRetryReference, StoppedByEarlierFailureNamesTheFailedNodeWithItsPendingDescriptor) {
  JudgedOutcome stopped({{"outcome", Text("stopped_by_earlier_failure")},
                         {"caused_by", Obj({{"node_attempt_id", Int(4)}, {"node_instance_id", Text("first")}})}});
  EXPECT_TRUE(stopped.judged);
  ASSERT_TRUE(stopped.pending.has_value());
  EXPECT_EQ(stopped.pending->kind, PendingEffectKind::kFailurePending);
  EXPECT_EQ(stopped.pending->outcome, PendingOutcome::kStoppedByEarlierFailure);
  EXPECT_EQ(stopped.pending->code, "stopped_by_earlier_failure");
  ASSERT_TRUE(stopped.step.stopped_by_earlier_failure());
  EXPECT_EQ(stopped.step.failure()->code(), "stopped_by_earlier_failure");
  const Object details = PresentedDetails(*stopped.step.failure());
  ASSERT_TRUE(Member(details, "caused_by").is_object());
  EXPECT_EQ(Member(Member(details, "caused_by").as_object(), "node_instance_id"), Text("first"));
  EXPECT_EQ(stopped.move.context.sent.size(), 1U);
}

TEST(MotionAutomaticRetryReference, PreemptedSupersededAndRefusedByPriorityDescribeTheirFailureAndNameTheWinner) {
  const std::vector<std::pair<std::string, std::string>> outcomes{
      {"preempted", "motion_preempted"}, {"superseded", "motion_superseded"}, {"refused_by_priority", "refused_by_priority"}};
  for (const auto &[outcome, code] : outcomes) {
    JudgedOutcome ended({{"outcome", Text(outcome)}, {"operation", Preempted("preempted", 9, "winner")}});
    EXPECT_TRUE(ended.judged) << outcome;
    ASSERT_TRUE(ended.pending.has_value()) << outcome;
    EXPECT_EQ(ended.pending->kind, PendingEffectKind::kFailurePending) << outcome;
    EXPECT_EQ(ended.pending->outcome, PendingOutcome::kFailed) << outcome;
    EXPECT_EQ(ended.pending->code, code) << outcome;
    EXPECT_FALSE(ended.pending->sends_close) << outcome;  // the Kernel owns the handover
    ASSERT_TRUE(ended.step.failed()) << outcome;
    EXPECT_EQ(ended.step.failure()->code(), code) << outcome;
    const Object details = PresentedDetails(*ended.step.failure());
    if (outcome == "refused_by_priority") {
      EXPECT_EQ(Member(details, "winner_node_instance_id"), Text("winner"));
      EXPECT_EQ(Member(details, "winner_operation_id"), IntegerValue(9));
    } else {
      ASSERT_TRUE(Member(details, "by").is_object()) << outcome;
      EXPECT_EQ(Member(Member(details, "by").as_object(), "node_instance_id"), Text("winner")) << outcome;
    }
    EXPECT_EQ(OutcomeOf(*ended.move.rig.store), outcome);
    EXPECT_EQ(ended.move.context.sent.size(), 1U) << outcome;  // never retried, nothing closed
  }
}

TEST(MotionAutomaticRetryReference, APreemptedResultSetToSuccessDescribesASuccess) {
  for (const std::string outcome : {"preempted", "superseded", "refused_by_priority"}) {
    Move move(With(MoveParameters(), "preempted_result", Text("success")));
    ASSERT_TRUE(move.entered.running());
    const HeldEvent event = CompleteResultOf(move.context, LastSent(move.context), {{"outcome", Text(outcome)}});
    EXPECT_TRUE(Judge(*move.action, move.context, event));
    const auto pending = move.action->Pending();
    ASSERT_TRUE(pending.has_value()) << outcome;
    EXPECT_EQ(pending->kind, PendingEffectKind::kResultReady) << outcome;
    EXPECT_EQ(pending->outcome, PendingOutcome::kSucceeded) << outcome;
    EXPECT_TRUE(move.action->Act(move.context).succeeded()) << outcome;
  }
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_a_refused_by_priority_node_under_an_intervention_policy_returns_its_result
TEST(MotionAutomaticRetryReference, ARefusedByPriorityNodeUnderAnInterventionPolicyReturnsItsResult) {
  Move move(With(With(MoveParameters(), "automatic_retries", Num(5.0)), "preempted_result", Text("success")));
  EXPECT_TRUE(JudgeAct(*move.action, move.context, CompleteResultOf(move.context, LastSent(move.context), {{"outcome", Text("refused_by_priority")}}))
                  .succeeded());
  EXPECT_EQ(move.context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_a_rejected_outcome_write_fails_the_node
// (the key undeclared, as the reference's refusing store).
TEST(MotionAutomaticRetryReference, ARejectedOutcomeWriteFailsTheNode) {
  Rig rig;
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  LeafStep step = action->Enter(context);
  if (step.running())
    step = JudgeAct(*action, context, CompleteResultOf(context, LastSent(context), {{"outcome", Text("succeeded")}}));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "owner_output_rejected");
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_a_tree_reentry_is_a_new_node_attempt_with_its_own_automatic_budget
TEST(MotionAutomaticRetryReference, ATreeReentryIsANewNodeAttemptWithItsOwnAutomaticBudget) {
  Move move(With(With(MoveParameters(), "automatic_retries", Num(1.0)), "automatic_retry_delay_s", Num(0.0)));
  ASSERT_TRUE(move.FailAndClose(Assessment()).running());
  ASSERT_TRUE(move.RetryAt(0).running());
  EXPECT_TRUE(move.Fail(Assessment()).failed());  // the first series' budget is spent
  EXPECT_EQ(move.context.sent.size(), 4U);  // submit, close, attention, submit
  auto again = move.rig.Again();
  auto context = move.rig.Context();
  ASSERT_TRUE(again->Enter(context).running());
  ASSERT_TRUE(JudgeAct(*again, context, AssessmentOf(LastSent(context), Assessment())).running());
  EXPECT_TRUE(JudgeAct(*again, context, CompleteResultOf(context, LastSent(context), Failed())).running());  // a fresh budget
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_close_permission_decides_first_over_legacy_labels_and_allowed_actions
TEST(MotionAutomaticRetryReference, ClosePermissionDecidesFirstOverLegacyLabelsAndAllowedActions) {
  Move move;
  // The legacy labels are the typed recovery assessment's own members.
  Object assessment = Assessment(false, "reset_required", true, "InterventionRequired");
  assessment = WithRecovery(std::move(assessment), "allowed_actions", Arr({}));
  assessment = WithRecovery(std::move(assessment), "retry_admissible", Flag(false));
  EXPECT_TRUE(move.Fail(std::move(assessment)).failed());
  EXPECT_EQ(Acknowledged(move.rig), 1U);
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_no_close_permission_with_uncertain_effect_or_intervention_is_retained_at_once
// (both parameters).
TEST(MotionAutomaticRetryReference, NoClosePermissionWithUncertainEffectOrInterventionIsRetainedAtOnce) {
  {
    Move uncertain;  // effect uncertain, unassessed
    const LeafStep failed = JudgeAct(*uncertain.action,
        uncertain.context,
        CompleteResultOf(uncertain.context, LastSent(uncertain.context),
                 WithParticipants(Failed(), "failed", false, {ParticipantFact("failed", "local_failure", "effect_uncertain")})));
    EXPECT_TRUE(failed.failed());
    EXPECT_EQ(Acknowledged(uncertain.rig), 0U);
  }
  {
    Move intervention;  // unresolved intervention, no close permission
    const LeafStep failed = intervention.Fail(Assessment(true, "waiting", false, "InterventionRequired"));
    EXPECT_TRUE(failed.failed());
    EXPECT_EQ(Acknowledged(intervention.rig), 0U);
    EXPECT_EQ(intervention.context.sent.size(), 1U);
  }
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_an_uncertain_failure_under_an_intervention_policy_is_held_with_its_identity
TEST(MotionAutomaticRetryReference, AnUncertainFailureUnderAnInterventionPolicyIsHeldWithItsIdentity) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.Result(rig.Submit("tool_move"),
             WithParticipants(Failed(), "failed", false, {ParticipantFact("failed", "local_failure", "effect_uncertain")}));
  ExpectHeldWithTheOperationLive(rig);
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_a_held_failure_after_its_terminal_cleanup_offers_continue
TEST(MotionAutomaticRetryReference, AHeldFailureAfterItsTerminalCleanupOffersContinue) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  for (int i = 0; i < 150; ++i)
    rig.PushAssessment(rig.Submit("tool_move"), Assessment(true, "waiting", false));
  rig.PushAssessment(rig.Submit("tool_move"), Assessment(false));
  rig.Result(rig.Submit("tool_move"), Failed());
  ExpectHeldWithTheOperationLive(rig);
  // The pause's Stop of the other motion is answered: its containment is
  // confirmed (until then only the non-moving actions are offered). The
  // reference checks the hold's close permission, which this offer carries.
  for (const auto &request : rig.engine.host.sent)
    if (request.command == "stop_program_selection")
      rig.engine.Answer(request.request_id);
  rig.engine.Settle();
  ASSERT_EQ(rig.owner->Offers().size(), 1U);
  const auto offers = rig.owner->Offers();
  const auto &actions = offers[0].actions;
  EXPECT_NE(std::find(actions.begin(), actions.end(), "continue_with_failure"), actions.end());
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_a_failed_move_with_retries_is_retried_after_its_terminal_cleanup
TEST(MotionAutomaticRetryReference, AFailedMoveWithRetriesIsRetriedAfterItsTerminalCleanup) {
  Move move(With(With(MoveParameters(), "automatic_retries", Num(1.0)), "automatic_retry_delay_s", Num(0.0)));
  const RequestRef first = LastSent(move.context);
  for (int i = 0; i < 150; ++i)  // the cleanup runs: no close permission yet
    ASSERT_TRUE(JudgeAct(*move.action, move.context, AssessmentOf(first, Assessment(true, "waiting", false))).running());
  EXPECT_EQ(Acknowledged(move.rig), 0U);
  EXPECT_EQ(move.context.sent.size(), 1U);  // nothing closed while the cleanup runs
  ASSERT_TRUE(move.FailAndClose(Assessment()).running());
  ASSERT_TRUE(move.RetryAt(0).running());
  EXPECT_EQ(move.context.sent.size(), 4U);
  EXPECT_TRUE(JudgeAct(*move.action, move.context, CompleteResultOf(move.context, LastSent(move.context), {{"outcome", Text("succeeded")}}))
                  .succeeded());
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_a_preempted_node_under_an_intervention_policy_is_neither_held_nor_retried
TEST(MotionAutomaticRetryReference, APreemptedNodeUnderAnInterventionPolicyIsNeitherHeldNorRetried) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("preempted")}});
  EXPECT_NE(rig.owner->state(), RunState::kInterventionRequired);  // straight to the tree
  EXPECT_TRUE(rig.owner->Offers().empty());
  EXPECT_EQ(rig.Submits("tool_move"), 1U);
  EXPECT_EQ(rig.SentCount("acknowledge_completed"), 0U);
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_raw_co_participant_facts_never_replace_the_selected_cause_and_permission
TEST(MotionAutomaticRetryReference, RawCoParticipantFactsNeverReplaceTheSelectedCauseAndPermission) {
  Move move;
  Object failed = WithParticipants(Failed(), "failed", true, {ParticipantFact("failed", "local_failure", "no_effect"),
                                              ParticipantFact("stopped", "computed_completion", "effect_settled")});
  ASSERT_TRUE(move.FailAndClose(Assessment(), std::move(failed)).running());  // closed, then the retry waits
  ASSERT_TRUE(move.RetryAt(kSecond).running());
  EXPECT_TRUE(JudgeAct(*move.action, move.context, CompleteResultOf(move.context, LastSent(move.context), {{"outcome", Text("succeeded")}}))
                  .succeeded());
}

// ===========================================================================
// CHANGED-BY D17: the reads go; the assessment is pushed before the result
// and the node decides on the latest one at its result.
// ===========================================================================
// OD-499 (63) R5: cases on removed members (recovery_assessment_failure,
// top-level status: unavailable) deleted (OD-493/C7).

// CHANGED-BY D17 test_motion_automatic_retry.py::test_a_failure_arriving_before_its_assessment_settles_waits_read_only
TEST(MotionAutomaticRetryReference, AFailureArrivingBeforeItsAssessmentSettlesWaitsReadOnly) {
  Move move;
  const RequestRef ref = LastSent(move.context);
  Object waiting{{"recovery_assessment", Obj({{"status", Text("waiting")}, {"allowed_actions", Arr({})}})}};
  ASSERT_TRUE(JudgeAct(*move.action, move.context, AssessmentOf(ref, std::move(waiting))).running());
  ASSERT_TRUE(JudgeAct(*move.action, move.context, AssessmentOf(ref, Assessment(false, "retry_ready", true, "Failed",
                                                                             "effect_uncertain")))
                  .running());
  EXPECT_EQ(Acknowledged(move.rig), 0U);
  ASSERT_TRUE(move.Fail(Assessment()).running());  // settled and eligible: closed, then the wait
  ASSERT_EQ(move.context.sent.size(), 2U);
  EXPECT_EQ(move.context.Last().command, "close_operation");
}

// CHANGED-BY D17 test_motion_automatic_retry.py::test_a_read_failure_before_any_decision_reports_the_operation_reason
TEST(MotionAutomaticRetryReference, AReadFailureBeforeAnyDecisionReportsTheOperationReason) {
  Move move;
  const LeafStep failed = JudgeAct(*move.action,
      move.context, CompleteResultOf(move.context, LastSent(move.context),
                             Failed("motion_replacement_recognition_lead_expired",
                                    "replacement recognition lead expired")));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "motion_replacement_recognition_lead_expired");
  EXPECT_EQ(failed.failure()->external_text()->text()->string_view(), "replacement recognition lead expired");
  EXPECT_EQ(move.context.sent.size(), 1U);
}

// CHANGED-BY D17 test_motion_automatic_retry.py::test_an_assessment_that_stays_undecided_is_reread_every_tick_without_giving_up
// (the unassessed parameter; the unavailable one was on a removed member,
// OD-499 (63) R5).
TEST(MotionAutomaticRetryReference, AnAssessmentThatStaysUndecidedIsRereadEveryTickWithoutGivingUp) {
  {
    Move move;
    const RequestRef ref = LastSent(move.context);
    for (int i = 0; i < 150; ++i) {
      const LeafStep step = JudgeAct(*move.action, move.context, AssessmentOf(ref, {}));
      ASSERT_TRUE(step.running());  // never gives up while undecided
      EXPECT_FALSE(step.wait()->deadline().has_value());
    }
    EXPECT_EQ(Acknowledged(move.rig), 0U);
    const LeafStep failed = move.Fail(Assessment(false));
    ASSERT_TRUE(failed.failed());
    EXPECT_EQ(Acknowledged(move.rig), 1U);
    EXPECT_EQ(move.context.sent.size(), 1U);
    EXPECT_EQ(failed.failure()->code(), "planning_failed");
  }
}

// CHANGED-BY D17 test_motion_automatic_retry.py::test_a_transiently_unavailable_assessment_closes_once_it_is_readable
TEST(MotionAutomaticRetryReference, ATransientlyUnavailableAssessmentClosesOnceItIsReadable) {
  Move move;
  ASSERT_TRUE(JudgeAct(*move.action, move.context, AssessmentOf(LastSent(move.context), {})).running());
  EXPECT_TRUE(move.Fail(Assessment(false)).failed());
  EXPECT_EQ(Acknowledged(move.rig), 1U);
}

// CHANGED-BY D17 test_motion_automatic_retry.py::test_a_successful_read_showing_no_residency_is_already_retired
TEST(MotionAutomaticRetryReference, ASuccessfulReadShowingNoResidencyIsAlreadyRetired) {
  Move move;
  EXPECT_TRUE(move.Fail({{"resident", Flag(false)}}).failed());
  EXPECT_EQ(move.context.sent.size(), 1U);
}

// CHANGED-BY D4
// CHANGED-BY D17 test_motion_automatic_retry.py::test_an_abandoned_move_whose_assessment_stays_undecided_is_reread_until_it_closes
TEST(MotionAutomaticRetryReference, AnAbandonedMoveWhoseAssessmentStaysUndecidedIsRereadUntilItCloses) {
  Move move;
  const RequestRef submit = LastSent(move.context);
  ASSERT_FALSE(move.action->End(move.context).ended());
  for (int i = 0; i < 150; ++i)
    ASSERT_TRUE(JudgeAct(*move.action, move.context, AssessmentOf(submit, {})).running());
  EXPECT_EQ(move.context.sent.size(), 2U);  // the submit and its one cancel
  ASSERT_TRUE(JudgeAct(*move.action, move.context, AssessmentOf(submit, Assessment(true, "retry_ready", true, "Stopped")))
                  .running());
  ASSERT_TRUE(JudgeAct(*move.action, move.context, CompleteResultOf(move.context, submit, {{"outcome", Text("interrupted")}})).running());
  ASSERT_EQ(move.context.Last().command, "close_operation");
  EXPECT_TRUE(
      JudgeAct(*move.action, move.context, CompleteResultOf(move.context, LastSent(move.context), {{"result", Obj({{"accepted", Flag(true)}})}}))
          .interrupted());
}

// ===========================================================================
// Interrupt motions (move until signal, probe search), as the element now
// reports them: `ended_by` condition (a trip) or end_reached.
// ===========================================================================

[[nodiscard]] Object Trip() {
  return {{"outcome", Text("succeeded")}, {"ended_by", Text("condition")}};
}
[[nodiscard]] Object NoTrip() {
  return {{"outcome", Text("succeeded")}, {"ended_by", Text("end_reached")}};
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_interrupt_adapter_uses_the_mapper_for_a_contained_trip
TEST(MotionAutomaticRetryReference, InterruptAdapterUsesTheMapperForAContainedTrip) {
  Move move(InterruptParameters(), "motion.move_until_signal");
  ASSERT_TRUE(move.entered.running());
  EXPECT_TRUE(JudgeAct(*move.action, move.context, CompleteResultOf(move.context, LastSent(move.context), Trip())).succeeded());
  EXPECT_EQ(Acknowledged(move.rig), 0U);  // OD-450: the Kernel retires the completed operation
  EXPECT_EQ(OutcomeOf(*move.rig.store), "signal_trip");
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_interrupt_adapter_closes_a_contained_trip_on_the_captured_stopped_assessment
TEST(MotionAutomaticRetryReference, InterruptAdapterClosesAContainedTripOnTheCapturedStoppedAssessment) {
  Move move(InterruptParameters(), "motion.move_until_signal");
  ASSERT_TRUE(JudgeAct(*move.action, move.context, AssessmentOf(LastSent(move.context),
                                                      Assessment(false, "retry_ready", true, "Stopped")))
                  .running());
  EXPECT_TRUE(JudgeAct(*move.action, move.context, CompleteResultOf(move.context, LastSent(move.context), Trip())).succeeded());
  EXPECT_EQ(Acknowledged(move.rig), 0U);  // OD-450: the Kernel retires the completed operation
  EXPECT_EQ(OutcomeOf(*move.rig.store), "signal_trip");
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_interrupt_adapter_retains_a_trip_whose_assessment_requires_intervention
TEST(MotionAutomaticRetryReference, InterruptAdapterRetainsATripWhoseAssessmentRequiresIntervention) {
  Move move(InterruptParameters(), "motion.move_until_signal");
  ASSERT_TRUE(JudgeAct(*move.action, move.context, AssessmentOf(LastSent(move.context),
                                                      Assessment(false, "reset_required", false,
                                                                 "InterventionRequired")))
                  .running());
  const LeafStep failed = JudgeAct(*move.action, move.context, CompleteResultOf(move.context, LastSent(move.context), Trip()));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "motion_interrupt_operation_retained");
  EXPECT_EQ(Acknowledged(move.rig), 0U);
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_f6a_on_signal_failure_default_policy_closes_then_fails_into_the_tree
// (both parameters: the result comes once the cleanup ended).
TEST(MotionAutomaticRetryReference, F6aOnSignalFailureDefaultPolicyClosesThenFailsIntoTheTree) {
  for (const bool pending : {false, true}) {
    Move move(InterruptParameters({{"on_signal", Text("failure")}}), "motion.move_until_signal");
    const RequestRef ref = LastSent(move.context);
    if (pending) {
      ASSERT_TRUE(JudgeAct(*move.action, move.context, AssessmentOf(ref, Assessment(false, "waiting", false, "Stopped")))
                      .running());
    }
    const LeafStep failed = JudgeAct(*move.action, move.context, CompleteResultOf(move.context, ref, Trip()));
    ASSERT_TRUE(failed.failed());
    EXPECT_NE(failed.failure()->code(), "motion_interrupt_operation_retained");
    EXPECT_EQ(Acknowledged(move.rig), 0U);  // OD-450: the Kernel retires the completed operation
    EXPECT_EQ(OutcomeOf(*move.rig.store), "signal_trip");
  }
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_f6a_on_signal_failure_with_intervention_policy_holds_the_live_operation
// (both parameters). The run owner holds the failure; the operation stays live.
TEST(MotionAutomaticRetryReference, F6aOnSignalFailureWithInterventionPolicyHoldsTheLiveOperation) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.PushAssessment(rig.Submit("tool_move"), Assessment(false, "waiting", false, "Stopped"));
  EXPECT_EQ(rig.SentCount("acknowledge_completed"), 0U);  // pending: no close
  rig.PushAssessment(rig.Submit("tool_move"), Assessment(false, "retry_ready", true, "Stopped"));
  rig.Result(rig.Submit("tool_move"), Failed("motion_signal_trip_mapped_failure", "the signal tripped"));
  ExpectHeldWithTheOperationLive(rig);
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_f6a_on_signal_success_succeeds_after_the_stop
TEST(MotionAutomaticRetryReference, F6aOnSignalSuccessSucceedsAfterTheStop) {
  for (const bool pending : {false, true}) {
    Move move(InterruptParameters({{"on_signal", Text("success")}}), "motion.move_until_signal");
    const RequestRef ref = LastSent(move.context);
    if (pending) {
      ASSERT_TRUE(JudgeAct(*move.action, move.context, AssessmentOf(ref, Assessment(false, "waiting", false, "Stopped")))
                      .running());
    }
    EXPECT_TRUE(JudgeAct(*move.action, move.context, CompleteResultOf(move.context, ref, Trip())).succeeded());
    EXPECT_EQ(Acknowledged(move.rig), 0U);  // OD-450: the Kernel retires the completed operation
    EXPECT_EQ(OutcomeOf(*move.rig.store), "signal_trip");
  }
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_an_unconfirmed_stop_waits_for_the_component_then_gets_its_normal_result
TEST(MotionAutomaticRetryReference, AnUnconfirmedStopWaitsForTheComponentThenGetsItsNormalResult) {
  Move move(InterruptParameters({{"on_signal", Text("success")}}), "motion.move_until_signal");
  const RequestRef ref = LastSent(move.context);
  for (int i = 0; i < 6; ++i) {
    const LeafStep step =
        JudgeAct(*move.action, move.context, AssessmentOf(ref, Assessment(false, "waiting", false, "Stopped")));
    ASSERT_TRUE(step.running());
    EXPECT_FALSE(step.wait()->deadline().has_value());  // no time limit
  }
  EXPECT_TRUE(move.rig.questions.open.empty());
  EXPECT_EQ(Acknowledged(move.rig), 0U);
  EXPECT_TRUE(JudgeAct(*move.action, move.context, CompleteResultOf(move.context, ref, Trip())).succeeded());
  EXPECT_EQ(Acknowledged(move.rig), 0U);  // OD-450: the Kernel retires the completed operation
  EXPECT_EQ(move.context.sent.size(), 1U);
  EXPECT_EQ(OutcomeOf(*move.rig.store), "signal_trip");
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_interrupt_adapter_keeps_operator_stop_handling
TEST(MotionAutomaticRetryReference, InterruptAdapterKeepsOperatorStopHandling) {
  Move move(InterruptParameters(), "motion.move_until_signal");
  const LeafStep step = JudgeAct(*move.action,
      move.context,
      CompleteResultOf(move.context, LastSent(move.context),
                       WithParticipants({{"outcome", Text("interrupted")}}, "interrupted", true,
                                        {{"stopped",
                                          {{"stop", Obj({{"phase", Text("stopped")},
                                                         {"attempt", Int(1)},
                                                         {"stop_event_id", Int(1)},
                                                         {"mode", Text("ordinary")},
                                                         {"attribution_class", Text("operator")},
                                                         {"plan_digest", CanonicalValue()},
                                                         {"containing_stage_id", CanonicalValue()},
                                                         {"containing_stage_index", CanonicalValue()},
                                                         {"escalated", Flag(false)}})}}}})));
  EXPECT_TRUE(step.interrupted());  // the motion Stop handling, never a rule outcome
  EXPECT_EQ(OutcomeOf(*move.rig.store), "none");
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_interrupt_adapter_keeps_ordinary_stop_handling
TEST(MotionAutomaticRetryReference, InterruptAdapterKeepsOrdinaryStopHandling) {
  Move move(InterruptParameters(), "motion.move_until_signal");
  const LeafStep step =
      JudgeAct(*move.action, move.context, CompleteResultOf(move.context, LastSent(move.context), {{"outcome", Text("interrupted")}}));
  EXPECT_TRUE(step.interrupted());
  EXPECT_EQ(OutcomeOf(*move.rig.store), "none");
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_interrupt_adapter_holds_a_stop_before_its_rule_was_armed_as_any_stop
TEST(MotionAutomaticRetryReference, InterruptAdapterHoldsAStopBeforeItsRuleWasArmedAsAnyStop) {
  Move move(InterruptParameters(), "motion.move_until_signal");
  const LeafStep step = JudgeAct(*move.action,
      move.context,
      CompleteResultOf(move.context, LastSent(move.context),
               {{"outcome", Text("interrupted")},
                {"terminal_error", Obj({{"code", Text("operation_cancelled_pre_dispatch")},
                                                                                {"details", Obj({})}})}}));
  ASSERT_TRUE(step.interrupted());  // held as any Stop, with the Stop's own reason
  EXPECT_EQ(step.failure()->code(), "operation_cancelled_pre_dispatch");
  EXPECT_EQ(Acknowledged(move.rig), 0U);
  EXPECT_EQ(OutcomeOf(*move.rig.store), "none");
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_interrupt_adapter_fails_a_refused_arm_with_the_kernels_reason
TEST(MotionAutomaticRetryReference, InterruptAdapterFailsARefusedArmWithTheKernelsReason) {
  Move move(InterruptParameters(), "motion.probe_search");
  const LeafStep failed = JudgeAct(*move.action,
      move.context,
      CompleteResultOf(move.context, LastSent(move.context), Failed("motion_interrupt_source_active_at_arm", "I/O rule is active at arm")));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "motion_interrupt_source_active_at_arm");
  EXPECT_EQ(move.context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_interrupt_adapter_keeps_result_missing_for_a_completed_motion_without_a_rule
TEST(MotionAutomaticRetryReference, InterruptAdapterKeepsResultMissingForACompletedMotionWithoutARule) {
  Move move(InterruptParameters(), "motion.move_until_signal");
  const LeafStep failed =
      JudgeAct(*move.action, move.context, CompleteResultOf(move.context, LastSent(move.context), {{"outcome", Text("succeeded")}}));
  ASSERT_TRUE(failed.failed());  // ran to its end unwatched
  EXPECT_EQ(failed.failure()->code(), "motion_interrupt_result_missing");
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_interrupt_nodes_are_qualified_and_build_the_interrupt_adapter
TEST(MotionAutomaticRetryReference, InterruptNodesAreQualifiedAndBuildTheInterruptAdapter) {
  for (const std::string node_id : {"motion.move_until_signal", "motion.probe_search"}) {
    EXPECT_EQ(NodeActionFactory::ClassOf(node_id), E4Class::kOpensSomething);
    Move move(InterruptParameters(), node_id);
    ASSERT_TRUE(move.entered.running());
    EXPECT_EQ(move.context.Last().command, "submit");
  }
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_interrupt_adapter_maps_a_trip_to_its_authored_outcome
// (both kinds).
TEST(MotionAutomaticRetryReference, InterruptAdapterMapsATripToItsAuthoredOutcome) {
  for (const std::string node_id : {"motion.move_until_signal", "motion.probe_search"})
    for (const bool success : {true, false}) {
      Move move(InterruptParameters({{"on_signal", Text(success ? "success" : "failure")}}), node_id);
      const LeafStep step = JudgeAct(*move.action, move.context, CompleteResultOf(move.context, LastSent(move.context), Trip()));
      EXPECT_EQ(step.succeeded(), success);
      EXPECT_EQ(step.failed(), !success);
      EXPECT_EQ(OutcomeOf(*move.rig.store), "signal_trip");
      EXPECT_EQ(move.context.sent.size(), 1U);
    }
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_interrupt_adapter_maps_no_trip_to_its_authored_outcome
// (both kinds).
TEST(MotionAutomaticRetryReference, InterruptAdapterMapsNoTripToItsAuthoredOutcome) {
  for (const std::string node_id : {"motion.move_until_signal", "motion.probe_search"})
    for (const bool success : {true, false}) {
      Move move(InterruptParameters({{"on_no_signal", Text(success ? "success" : "failure")}}), node_id);
      const LeafStep step = JudgeAct(*move.action, move.context, CompleteResultOf(move.context, LastSent(move.context), NoTrip()));
      EXPECT_EQ(step.succeeded(), success);
      EXPECT_EQ(OutcomeOf(*move.rig.store), "no_signal_trip");
    }
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_interrupt_adapter_fails_a_source_loss_without_automatic_retry
TEST(MotionAutomaticRetryReference, InterruptAdapterFailsASourceLossWithoutAutomaticRetry) {
  Move move(InterruptParameters(), "motion.move_until_signal");
  const RequestRef ref = LastSent(move.context);
  ASSERT_TRUE(JudgeAct(*move.action, move.context, AssessmentOf(ref, Assessment())).running());
  const LeafStep failed = JudgeAct(*move.action,
      move.context, CompleteResultOf(move.context, ref, Failed("interrupt_source_unavailable", "the guard source station.io was lost")));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "interrupt_source_unavailable");
  ASSERT_NE(failed.failure()->external_text(), nullptr);
  EXPECT_NE(failed.failure()->external_text()->text()->string_view().find("station.io"), std::string_view::npos);
  EXPECT_EQ(OutcomeOf(*move.rig.store), "failed");
  EXPECT_EQ(move.context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_interrupt_adapter_never_retries_an_ordinary_failure_automatically
TEST(MotionAutomaticRetryReference, InterruptAdapterNeverRetriesAnOrdinaryFailureAutomatically) {
  Move move(InterruptParameters(), "motion.move_until_signal");
  EXPECT_TRUE(move.Fail(Assessment()).failed());
  EXPECT_EQ(move.context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_probe_search_refused_by_its_unavailable_contact_capability_fails
TEST(MotionAutomaticRetryReference, ProbeSearchRefusedByItsUnavailableContactCapabilityFails) {
  Move move(InterruptParameters(), "motion.probe_search");
  const LeafStep failed = JudgeAct(*move.action,
      move.context, RefusedWith(LastSent(move.context), "unsupported_capability",
                                "execution.interrupt.contact_rule has no provider in the Applied cell"));
  ASSERT_TRUE(failed.failed());
  // C18 (OD-517 E-1): the host's refusal is the typed cause; its words are
  // the cause's outside text.
  ASSERT_NE(failed.failure()->cause(), nullptr);
  ASSERT_NE(failed.failure()->cause()->external_text(), nullptr);
  EXPECT_NE(failed.failure()->cause()->external_text()->text()->string_view().find("execution.interrupt.contact_rule"),
            std::string_view::npos);
  EXPECT_EQ(OutcomeOf(*move.rig.store), "failed");
  EXPECT_EQ(move.context.sent.size(), 1U);
  EXPECT_EQ(Acknowledged(move.rig), 0U);
}

// ===========================================================================
// Refusals at admission, and the newcomers ended by a Stop.
// ===========================================================================

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_a_motion_refused_by_a_holding_rule_fails_at_once
TEST(MotionAutomaticRetryReference, AMotionRefusedByAHoldingRuleFailsAtOnce) {
  Move move;
  const LeafStep failed = JudgeAct(*move.action,
      move.context, RefusedWith(LastSent(move.context), "rule_holds",
                                "Rule curtain holds its scope (its condition holds)", {{"rule_id", Text("curtain")}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "rule_holds");
  ASSERT_NE(failed.failure()->external_text(), nullptr);
  EXPECT_NE(failed.failure()->external_text()->text()->string_view().find("curtain"), std::string_view::npos);
  EXPECT_EQ(move.context.sent.size(), 1U);  // no wait and no automatic retry
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_a_cartesian_path_refused_as_a_moving_takeover_fails_at_once
TEST(MotionAutomaticRetryReference, ACartesianPathRefusedAsAMovingTakeoverFailsAtOnce) {
  // A Cartesian path has no `goal` (node_parameters.fbs MotionFollowCartesianPathParameters).
  Object parameters;
  for (auto &member : With(MoveParameters(), "preempted_result", Text("success")))
    if (member.first != "goal")
      parameters.push_back(std::move(member));
  parameters = With(std::move(parameters), "path", Arr({Pose(0.1), Pose(0.2)}));
  Move move(parameters, "motion.follow_cartesian_path");
  ASSERT_TRUE(move.entered.running());
  const LeafStep failed = JudgeAct(*move.action,
      move.context, RefusedWith(LastSent(move.context), "cartesian_path_moving_takeover_refused",
                                "a Cartesian path cannot take over a robot that is still moving"));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "cartesian_path_moving_takeover_refused");
  EXPECT_EQ(move.context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_a_held_failure_of_a_retired_operation_holds_without_an_owner_task
TEST(MotionAutomaticRetryReference, AHeldFailureOfARetiredOperationHoldsWithoutAnOwnerTask) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.PushAssessment(rig.Submit("tool_move"), {{"resident", Flag(false)}});
  rig.Result(rig.Submit("tool_move"),
             Failed("rule_holds", "Rule light_curtain holds its scope (its condition holds)"));
  EXPECT_EQ(rig.owner->state(), RunState::kInterventionRequired);  // held for the operator
  ASSERT_EQ(rig.owner->Offers().size(), 1U);
  EXPECT_EQ(rig.Submits("tool_move"), 1U);
}

[[nodiscard]] Object StoppedNewcomer(const std::string &effect = "no_effect",
                                     const std::string &kind = "cancelled_before_dispatch") {
  return WithParticipants({{"outcome", Text("interrupted")},
                           {"terminal_error", Obj({{"code", Text("operation_stopped")},
                                                                                                      {"details", Obj({})}})}},
                          "stopped", false, {ParticipantFact("stopped", kind, effect)});
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_a_newcomer_ended_by_the_stop_that_holds_it_holds_and_resubmits_on_resume
TEST(MotionAutomaticRetryReference, ANewcomerEndedByTheStopThatHoldsItHoldsAndResubmitsOnResume) {
  Move move;
  const LeafStep held = JudgeAct(*move.action, move.context, CompleteResultOf(move.context, LastSent(move.context), StoppedNewcomer()));
  ASSERT_TRUE(held.interrupted());  // held (re-entered on Resume), not a failure
  EXPECT_EQ(Acknowledged(move.rig), 0U);
  auto again = move.rig.Again();
  auto context = move.rig.Context();
  ASSERT_TRUE(again->Enter(context).running());
  EXPECT_NE(context.attempt().node_attempt_id, move.context.attempt().node_attempt_id);
  EXPECT_TRUE(JudgeAct(*again, context, CompleteResultOf(context, LastSent(context), {{"outcome", Text("succeeded")}})).succeeded());
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_a_moved_newcomer_ended_by_the_stop_that_holds_it_holds_and_resubmits_on_resume
TEST(MotionAutomaticRetryReference, AMovedNewcomerEndedByTheStopThatHoldsItHoldsAndResubmitsOnResume) {
  Move move;
  const SentRequest first = move.context.Last();
  ASSERT_TRUE(JudgeAct(*move.action, move.context, CompleteResultOf(move.context, LastSent(move.context),
                                                  StoppedNewcomer("effect_settled", "preempted_by_addressed_stop")))
                  .interrupted());
  auto again = move.rig.Again();
  auto context = move.rig.Context();
  ASSERT_TRUE(again->Enter(context).running());
  // The same inputs; the element plans from the kept rest.
  EXPECT_EQ(Member(PayloadOf(context.Last()), "motion"), Member(PayloadOf(first), "motion"));
  EXPECT_TRUE(JudgeAct(*again, context, CompleteResultOf(context, LastSent(context), {{"outcome", Text("succeeded")}})).succeeded());
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_a_moved_newcomer_stopping_until_the_old_stop_ends_holds_and_resubmits_on_resume
TEST(MotionAutomaticRetryReference, AMovedNewcomerStoppingUntilTheOldStopEndsHoldsAndResubmitsOnResume) {
  Move move;
  const RequestRef ref = LastSent(move.context);
  for (int i = 0; i < 2; ++i)  // stopping: no result yet
    ASSERT_TRUE(JudgeAct(*move.action, move.context, AssessmentOf(ref, {{"operation", Obj({{"state", Text("stopping")}})}})).running());
  ASSERT_TRUE(
      JudgeAct(*move.action, move.context, CompleteResultOf(move.context, ref, StoppedNewcomer("effect_settled", "preempted_by_addressed_stop")))
          .interrupted());
  auto again = move.rig.Again();
  auto context = move.rig.Context();
  ASSERT_TRUE(again->Enter(context).running());
  EXPECT_TRUE(JudgeAct(*again, context, CompleteResultOf(context, LastSent(context), {{"outcome", Text("succeeded")}})).succeeded());
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_a_moved_newcomer_whose_rest_is_refused_on_resume_fails_its_node
TEST(MotionAutomaticRetryReference, AMovedNewcomerWhoseRestIsRefusedOnResumeFailsItsNode) {
  Move move;
  ASSERT_TRUE(JudgeAct(*move.action, move.context, CompleteResultOf(move.context, LastSent(move.context),
                                                  StoppedNewcomer("effect_settled", "preempted_by_addressed_stop")))
                  .interrupted());
  auto again = move.rig.Again();
  auto context = move.rig.Context();
  ASSERT_TRUE(again->Enter(context).running());
  const LeafStep failed = JudgeAct(*again,
      context, RefusedWith(LastSent(context), "operation_recovery_invalid",
                           "motion dispatch outcome is not settled"));
  ASSERT_TRUE(failed.failed());
  // C18 (OD-517 E-1): the host's refusal is the typed cause; its words are
  // the cause's outside text.
  ASSERT_NE(failed.failure()->cause(), nullptr);
  ASSERT_NE(failed.failure()->cause()->external_text(), nullptr);
  EXPECT_NE(failed.failure()->cause()->external_text()->text()->string_view().find("dispatch outcome"),
            std::string_view::npos);
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_a_stopped_newcomer_whose_node_is_not_held_still_fails
// The leaf reports the interruption with its typed reason; a node that is
// not held fails with it (run.cpp FinishLeaf). A newcomer whose effect is
// uncertain fails even under a holding Stop.
TEST(MotionAutomaticRetryReference, AStoppedNewcomerWhoseNodeIsNotHeldStillFails) {
  for (const auto &[effect, kind] : std::vector<std::pair<std::string, std::string>>{
           {"no_effect", "cancelled_before_dispatch"}, {"effect_settled", "preempted_by_addressed_stop"}}) {
    Move move;
    const LeafStep step = JudgeAct(*move.action, move.context, CompleteResultOf(move.context, LastSent(move.context), StoppedNewcomer(effect, kind)));
    ASSERT_TRUE(step.interrupted());
    EXPECT_EQ(step.failure()->code(), "operation_stopped");
  }
  // CHANGED-BY E4 (reclassified during S2.8: the
  // stopped newcomer with an uncertain effect is held, not failed).
  Move uncertain;
  const LeafStep held = JudgeAct(*uncertain.action,
      uncertain.context, CompleteResultOf(uncertain.context, LastSent(uncertain.context), StoppedNewcomer("effect_uncertain", "local_failure")));
  EXPECT_FALSE(held.failed());
  ASSERT_TRUE(held.interrupted());
  EXPECT_EQ(held.failure()->code(), "operation_stopped");
}

// ===========================================================================
// The outcome key published to the host (D23).
// ===========================================================================

struct PublishedMove {
  PublishedMove() : publisher(RunScope(), 1U, &faults), rig({OutcomeKey()}) {
    EXPECT_FALSE(rig.store->Subscribe({NodeOutcomeKey("n1")}, publisher).has_value());
    std::vector<PublicationFrame> next;
    EXPECT_EQ(publisher.OnResult(rig.frames.frames.at(0), Accepted(), next), FrameOutcome::kAccepted);
    action = rig.Make("motion.move_to_pose", MoveParameters());
    context = std::make_unique<FakeContext>(rig.Context());
    EXPECT_TRUE(action->Enter(*context).running());
  }
  RecordingFaults faults;
  ValuePublisher publisher;
  Rig rig;
  std::unique_ptr<LeafAction> action;
  std::unique_ptr<FakeContext> context;
};

/// The host's reply accepting the publication frame `request` sent (its
/// sequence named).
[[nodiscard]] Object HostAccepted(const SentRequest &request) {
  const Object &frame = Member(request.members, "request").as_object();
  return {{"accepted_sequence", Member(frame, "message_sequence")},
          {"active_publication_generation", Member(frame, "active_publication_generation")},
          {"cycle_generation", Member(frame, "cycle_generation")},
          {"program_binding_id", Member(frame, "program_binding_id")},
          {"program_run_id", Member(frame, "program_run_id")},
          {"source_epoch", Text("epoch-1")},
          {"status", Text("accepted")}};
}

// CHANGED-BY D23/E3 test_motion_automatic_retry.py::test_a_published_outcome_returns_the_result_after_the_host_answer
// The key is written in the step of the result, after the host's answer.
TEST(MotionAutomaticRetryReference, APublishedOutcomeReturnsTheResultAfterTheHostAnswer) {
  PublishedMove move;
  const LeafStep waiting =
      JudgeAct(*move.action, *move.context, CompleteResultOf(*move.context, LastSent(*move.context), {{"outcome", Text("succeeded")}}));
  ASSERT_TRUE(waiting.running());
  ASSERT_EQ(move.context->sent.size(), 2U);  // the submit and the publication frame
  EXPECT_EQ(OutcomeOf(*move.rig.store), "none");
  const LeafStep done = JudgeAct(*move.action, *move.context, CompleteResultOf(*move.context, LastSent(*move.context), HostAccepted(move.context->Last())));
  EXPECT_TRUE(done.succeeded());
  EXPECT_EQ(OutcomeOf(*move.rig.store), "completed");
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_a_stop_while_the_outcome_is_on_its_way_ends_with_the_real_result
TEST(MotionAutomaticRetryReference, AStopWhileTheOutcomeIsOnItsWayEndsWithTheRealResult) {
  PublishedMove move;
  ASSERT_TRUE(
      JudgeAct(*move.action, *move.context, CompleteResultOf(*move.context, LastSent(*move.context), {{"outcome", Text("succeeded")}})).running());
  const EndResult ending = move.action->End(*move.context);  // forced Program End after the write
  ASSERT_FALSE(ending.ended());
  const LeafStep done = JudgeAct(*move.action, *move.context, CompleteResultOf(*move.context, LastSent(*move.context), HostAccepted(move.context->Last())));
  EXPECT_TRUE(done.succeeded());
  EXPECT_EQ(OutcomeOf(*move.rig.store), "completed");
}

}  // namespace
}  // namespace manyforge::program_engine::test
