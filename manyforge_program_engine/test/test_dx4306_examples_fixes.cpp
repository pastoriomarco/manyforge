// DX-4306 regression tests against real Execution Host wire shapes:
// - Item 1: `ActionBase::Finish` wraps `publish_program_bbkeys` under `request`
//   (`execution_host_commands.cpp:1395-1407`).
// - Item 3: `MotionAction` with automatic_retries waits for a late F4
//   `operation_assessment` when `Result` arrives before F4, then closes and
//   retries (`v2_owner.py:2692-2700`).
// - Item 4: `motion.move_until_signal` waits for settled F4 and for
//   `apply_operation_recovery` (`close_operation`) to complete before
//   succeeding (`v2_owner.py:2988-2993, 3015-3018, 3043-3054`).

#include "node_action_test_support.hpp"
#include "typed_values_support.hpp"

#include "manyforge_program_engine/value_publication.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_deployment/program_value_path.hpp>

namespace manyforge::program_engine::test {
namespace {

namespace codes = core::error_codes;

KeyDeclaration OutcomeKey(const std::string &id = "n1") {
  return Key(NodeOutcomeKey(id), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)));
}

CanonicalValue::Object OperationResult(const std::int64_t op_id, const std::string &outcome,
                                       CanonicalValue::Object extra = {}) {
  CanonicalValue::Object result{
      {"outcome", Text(outcome)},
      {"operation", Obj({{"operation_id", Int(op_id)}, {"operation_revision", Int(2)}})}};
  for (auto &kv : extra)
    result.push_back(std::move(kv));
  return result;
}

/// `goal` from the key `trial.goal` (a `blackboard_key` value source,
/// compiled as the capture compiles it).
SourcedParameter GoalFromKey() {
  const auto kind = link::NodeParameters::motion_move_to_pose;
  const deployment::ValuePath segments = deployment::parse_value_path("goal");
  SourcedParameter source;
  source.path = "goal";
  source.target = CompileValuePath(kind, segments).value();
  source.parameter = ParameterIndex(kind, "goal").value();
  source.kind = SourceKind::kBlackboardKey;
  source.reference = "trial.goal";
  source.value_type = link::ProgramValueType::stored_pose;
  return source;
}

CanonicalValue::Object RetryAssessment(const bool eligible_close, const std::string &cause,
                                       const bool cleanup_pending = false,
                                       const std::string &op_state = "failed") {
  return {{"operation", Obj({{"operation_id", Int(10)}, {"operation_revision", Int(2)}, {"state", Text(op_state)}})},
          {"operation_id", Int(10)},
          {"recovery_assessment",
           Obj({{"execution_state", Text("Failed")},
                {"status", Text(cleanup_pending ? "waiting" : "retry_ready")},
                {"reason_code", Text(cleanup_pending ? "terminal_cleanup_pending" : "failed_validation_retryable")},
                {"eligible_close", Flag(eligible_close)},
                {"assessment_revision", Int(cleanup_pending ? 1 : 2)},
                {"control_command_epoch", Int(1)},
                {"execution_id", Int(1)},
                {"retry_eligibility", Obj({{"eligible", Flag(!cleanup_pending)}, {"cause", Text(cause)}})}})},
          {"resident", Flag(true)}};
}

/// The host's acceptance of a `publish_program_bbkeys` frame of the scope
/// below (its reply names the publication it accepted).
CanonicalValue::Object PublishAck(const std::string &sequence) {
  return {{"status", Text("accepted")},
          {"program_binding_id", Text("binding-1")},
          {"active_publication_generation", Int(1)},
          {"cycle_generation", Int(1)},
          {"program_run_id", Int(7)},
          {"source_epoch", Text("source-1")},
          {"accepted_sequence", Text(sequence)}};
}

// =========================================================================
// Item 1: `ActionBase::Finish` wraps `publish_program_bbkeys` under `request`.
// =========================================================================

TEST(Dx4306ExamplesFixes, NodeBbkeyPublicationWrapsFrameUnderRequestMember) {
  Rig rig({Key("part_lost", "bool", KeyAccess::kReadWrite, Flag(false))});
  PublicationScope scope;
  scope.program_run_id = 7U;
  scope.claim_generation = 3U;
  scope.program_binding_id = "binding-1";
  scope.active_publication_generation = 1U;
  scope.cycle_generation = 1U;
  ValuePublisher publisher(scope, 1U, nullptr);
  ASSERT_FALSE(rig.store->Subscribe({"part_lost"}, publisher).has_value());
  ASSERT_EQ(rig.frames.frames.size(), 1U);
  const HeldEvent baseline_ack = CompleteResultFrame(LinkId::kExecutionHost, 1U, "values_publish_program_bbkeys",
                                             PublishAck("1"));
  std::vector<PublicationFrame> next;
  ASSERT_EQ(publisher.OnResult(rig.frames.frames.at(0), *baseline_ack.frame().l1_result(), next),
            FrameOutcome::kAccepted);

  auto action = rig.Make("logic.set_value", {{"key", Text("part_lost")}, {"value", Flag(true)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.LastRef().link, LinkId::kExecutionHost);
  EXPECT_EQ(context.Last().command, "publish_program_bbkeys");
  // execution_host_commands.cpp:1395-1407 requires `{api_version, command, attribution, request}`;
  // the typed command carries both members (execution_command.fbs PublishProgramBbkeysCommand).
  ASSERT_EQ(context.Last().members.size(), 2U);
  EXPECT_TRUE(Member(context.Last().members, "attribution").is_object());
  const CanonicalValue &request = Member(context.Last().members, "request");
  ASSERT_TRUE(request.is_object());
  EXPECT_EQ(Member(request.as_object(), "kind"), Text("update"));
  EXPECT_EQ(Member(request.as_object(), "values").as_array().size(), 1U);

  const LeafStep done = JudgeAct(*action,
      context, CompleteResultOf(context, context.LastRef(), PublishAck("2")));
  EXPECT_TRUE(done.succeeded());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("part_lost")), Flag(true));
}

// =========================================================================
// Item 3: `lite6_motion_retry` — Result arriving before F4 still retries.
// =========================================================================

TEST(Dx4306ExamplesFixes, MotionAutomaticRetryWaitsForLateF4AssessmentBeforeDeciding) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose",
                         {{"target", Target()},
                          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
                          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
                          {"goal", Pose()},
                          {"velocity_scale", Num(1.0)},
                          {"acceleration_scale", Num(1.0)},
                          {"planning_timeout_s", Num(2.0)},
                          {"execution_timeout_s", Num(10.0)},
                          {"automatic_retries", Num(3.0)},
                          {"automatic_retry_delay_s", Num(1.0)},
                          {"preempted_result", Text("failure")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef first = context.LastRef();
  EXPECT_EQ(context.Last().command, "submit");

  // Host `mf_engine_ends` delivers `ik_failed` Result BEFORE `mf_engine_facts` pushes F4.
  const LeafStep after_result = JudgeAct(*action,
      context,
      CompleteResultOf(context, first, OperationResult(10, "failed",
                                      {{"terminal_error", Obj({{"code", Text("ik_failed")},
                                                               {"details", Obj({})},
                                                               {"external_text",
                                                                Obj({{"text", Text("no solution")},
                                                                     {"cut", Flag(false)}})}})}})));
  ASSERT_TRUE(after_result.running());  // Waits for settled F4 instead of failing immediately.

  // First F4 arrives with status="waiting", reason_code="terminal_cleanup_pending" (eligible_close=false): still waits.
  EXPECT_TRUE(JudgeAct(*action, context, CompleteFactOf(first, "operation_assessment",
                                           RetryAssessment(false, "planning_no_effect", true)))
                  .running());

  // Settled F4 arrives: sends `apply_operation_recovery` (`close_operation`) for retry.
  const LeafStep after_f4 = JudgeAct(*action,
      context, CompleteFactOf(first, "operation_assessment",
                      RetryAssessment(true, "planning_no_effect", false)));
  ASSERT_TRUE(after_f4.running());
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "apply_operation_recovery");
  const RequestRef close_ref = context.LastRef();

  // Close accepted -> enters retry backoff (does not fail the node).
  const LeafStep after_close = JudgeAct(*action,
      context, CompleteResultOf(context, close_ref, {{"result", Obj({{"accepted", Flag(true)}})}}));
  ASSERT_TRUE(after_close.running());
  EXPECT_TRUE(after_close.wait()->deadline().has_value());
}

// OD-467 (2): a Stop or End arriving while the node waits for the Kernel's
// assessment of its failed attempt (Result before F4) ends the node at once:
// nothing is left to cancel and nothing more is sent.
TEST(Dx4306ExamplesFixes, AnEndWhileWaitingForTheAssessmentEndsTheNodeAtOnce) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose",
                         {{"target", Target()},
                          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
                          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
                          {"goal", Pose()},
                          {"velocity_scale", Num(1.0)},
                          {"acceleration_scale", Num(1.0)},
                          {"planning_timeout_s", Num(2.0)},
                          {"execution_timeout_s", Num(10.0)},
                          {"automatic_retries", Num(3.0)},
                          {"automatic_retry_delay_s", Num(1.0)},
                          {"preempted_result", Text("failure")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef first = context.LastRef();
  ASSERT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, first, OperationResult(
                                                        10, "failed",
                                                        {{"terminal_error", Obj({{"code", Text("ik_failed")},
                                                               {"details", Obj({})}})}})))
                  .running());  // waiting for the assessment
  const std::size_t sent = context.sent.size();
  EXPECT_TRUE(action->End(context).ended());
  EXPECT_EQ(context.sent.size(), sent);
}

// OD-467 item 2: intervention evidence (the operation's own state) pushed
// before the Kernel's current assessment of the failure does not decide
// while the retry budget remains: the node waits for that assessment, which
// retries it (seen live: a node failed after 1 of its 3 retries).
TEST(Dx4306ExamplesFixes, InterventionEvidenceBeforeTheAssessmentStillRetries) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose",
                         {{"target", Target()},
                          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
                          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
                          {"goal", Pose()},
                          {"velocity_scale", Num(1.0)},
                          {"acceleration_scale", Num(1.0)},
                          {"planning_timeout_s", Num(2.0)},
                          {"execution_timeout_s", Num(10.0)},
                          {"automatic_retries", Num(3.0)},
                          {"automatic_retry_delay_s", Num(1.0)},
                          {"preempted_result", Text("failure")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef first = context.LastRef();
  // F4 with the operation's intervention state, no assessment of it yet.
  ASSERT_TRUE(JudgeAct(*action, context, CompleteFactOf(first, "operation_assessment",
                                           {{"operation", Obj({{"operation_id", Int(10)},
                                                               {"operation_revision", Int(2)},
                                                               {"state", Text("intervention_required")}})},
                                            {"operation_id", Int(10)},
                                            {"resident", Flag(true)}}))
                  .running());
  const LeafStep after_result = JudgeAct(*action,
      context, CompleteResultOf(context, first, OperationResult(10, "failed",
                                               {{"terminal_error", Obj({{"code", Text("ik_failed")},
                                                               {"details", Obj({})}})}})));
  ASSERT_TRUE(after_result.running());  // waits for the Kernel's assessment
  EXPECT_EQ(context.sent.size(), 1U);
  // The current assessment: eligible to close and to retry.
  const LeafStep after_f4 = JudgeAct(*action,
      context, CompleteFactOf(first, "operation_assessment",
                      RetryAssessment(true, "planning_no_effect", false)));
  ASSERT_TRUE(after_f4.running());
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "apply_operation_recovery");
  const LeafStep after_close = JudgeAct(*action,
      context, CompleteResultOf(context, context.LastRef(), {{"result", Obj({{"accepted", Flag(true)}})}}));
  ASSERT_TRUE(after_close.running());
  EXPECT_TRUE(after_close.wait()->deadline().has_value());  // the retry's delay
}

// OD-467 item 2: intervention evidence with the Kernel's first, still pending
// current assessment (`waiting` / `terminal_cleanup_pending`, no close
// permission) does not decide either: the node keeps waiting and retries once
// the settled assessment arrives (seen in CI: zero retries instead of three).
TEST(Dx4306ExamplesFixes, InterventionEvidenceWithAPendingAssessmentWaitsThenRetries) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose",
                         {{"target", Target()},
                          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
                          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
                          {"goal", Pose()},
                          {"velocity_scale", Num(1.0)},
                          {"acceleration_scale", Num(1.0)},
                          {"planning_timeout_s", Num(2.0)},
                          {"execution_timeout_s", Num(10.0)},
                          {"automatic_retries", Num(3.0)},
                          {"automatic_retry_delay_s", Num(1.0)},
                          {"preempted_result", Text("failure")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef first = context.LastRef();
  // Pending current assessment of the failure, operation in intervention.
  ASSERT_TRUE(JudgeAct(*action, context, CompleteFactOf(first, "operation_assessment",
                                           RetryAssessment(false, "planning_no_effect", true,
                                                           "intervention_required")))
                  .running());
  const LeafStep after_result = JudgeAct(*action,
      context, CompleteResultOf(context, first, OperationResult(10, "failed",
                                               {{"terminal_error", Obj({{"code", Text("ik_failed")},
                                                               {"details", Obj({})}})}})));
  ASSERT_TRUE(after_result.running());  // waits for the settled assessment
  EXPECT_EQ(context.sent.size(), 1U);
  // A republication still pending keeps waiting.
  ASSERT_TRUE(JudgeAct(*action, context, CompleteFactOf(first, "operation_assessment",
                                           RetryAssessment(false, "planning_no_effect", true,
                                                           "intervention_required")))
                  .running());
  EXPECT_EQ(context.sent.size(), 1U);
  // The settled assessment: eligible to close and to retry.
  const LeafStep after_f4 = JudgeAct(*action,
      context, CompleteFactOf(first, "operation_assessment",
                      RetryAssessment(true, "planning_no_effect", false, "intervention_required")));
  ASSERT_TRUE(after_f4.running());
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "apply_operation_recovery");
  const LeafStep after_close = JudgeAct(*action,
      context, CompleteResultOf(context, context.LastRef(), {{"result", Obj({{"accepted", Flag(true)}})}}));
  ASSERT_TRUE(after_close.running());
  EXPECT_TRUE(after_close.wait()->deadline().has_value());  // the retry's delay
}

// =========================================================================
// Item 4: `lite6_signal_moves` — interrupt trip waits for F4 and close_operation
// before succeeding (preventing `participant_engine_busy` on the next motion).
// =========================================================================

TEST(Dx4306ExamplesFixes, InterruptMotionWaitsForF4AndCloseBeforeSucceeding) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_until_signal",
                         {{"target", Target()},
                          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
                          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
                          {"goal", Pose()},
                          {"velocity_scale", Num(1.0)},
                          {"acceleration_scale", Num(1.0)},
                          {"planning_timeout_s", Num(2.0)},
                          {"execution_timeout_s", Num(10.0)},
                          {"stop_mode", Text("soft_on_path")},
                          // motion.move_until_signal has no `preempted_result` (node_parameters.fbs
                          // MotionMoveUntilSignalParameters; node_catalog.yaml).
                          {"on_signal", Text("success")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef first = context.LastRef();
  EXPECT_EQ(context.Last().command, "submit");

  // Stopped interrupt trip Result arrives before F4.
  const LeafStep after_result = JudgeAct(*action,
      context, CompleteResultOf(context, first, OperationResult(11, "interrupted", {{"ended_by", Text("condition")}})));
  ASSERT_TRUE(after_result.running());

  // Settled F4 arrives with eligible_close=true -> sends close_operation and WAITS (not fire-and-forget).
  const LeafStep after_f4 = JudgeAct(*action,
      context, CompleteFactOf(first, "operation_assessment",
                      {{"operation", Obj({{"operation_id", Int(11)}, {"operation_revision", Int(2)},
                                          {"state", Text("stopped")}})},
                       {"operation_id", Int(11)},
                       {"recovery_assessment",
                        Obj({{"status", Text("retry_ready")},
                             {"reason_code", Text("stop_certified")},
                             {"eligible_close", Flag(true)},
                             {"assessment_revision", Int(1)},
                             {"control_command_epoch", Int(1)},
                             {"execution_id", Int(2)}})}}));
  ASSERT_TRUE(after_f4.running());
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "apply_operation_recovery");
  EXPECT_TRUE(rig.after.requests.empty());

  // Once close_operation is accepted, the node succeeds and the robot is free.
  const LeafStep done = JudgeAct(*action,
      context, CompleteResultOf(context, context.LastRef(), {{"result", Obj({{"accepted", Flag(true)}})}}));
  EXPECT_TRUE(done.succeeded());
}

// A stopped operation still resident without an assessment is not judged yet,
// whether that row arrives before or after the result: the node waits for the
// assessment of the end. Close permission closes and waits for the answer,
// reset required retains the failure, and a retired operation has none to come,
// also when only the result says that it is retired: no row follows it.
TEST(Dx4306ExamplesFixes, InterruptMotionWaitsForTheAssessmentOfAResidentStoppedOperation) {
  const auto row = [](const bool resident, CanonicalValue assessment) {
    return CanonicalValue::Object{
        {"operation", Obj({{"operation_id", Int(11)}, {"operation_revision", Int(2)},
                           {"state", Text("stopped")}})},
        {"operation_id", Int(11)},
        {"resident", Flag(resident)},
        {"recovery_assessment", std::move(assessment)}};
  };
  const auto assessment = [](const char *status, const bool eligible_close) {
    return Obj({{"execution_state", Text("Stopped")}, {"status", Text(status)},
                {"reason_code", Text("stop_certified")}, {"eligible_close", Flag(eligible_close)},
                {"assessment_revision", Int(1)}, {"control_command_epoch", Int(1)},
                {"execution_id", Int(2)}});
  };
  enum class End { kClosed, kResetRequired, kRetired, kRetiredInResult };
  for (const bool row_first : {true, false}) {
    for (const End end : {End::kClosed, End::kResetRequired, End::kRetired, End::kRetiredInResult}) {
      SCOPED_TRACE(testing::Message() << "row_first " << row_first << " end " << static_cast<int>(end));
      Rig rig({OutcomeKey()});
      auto action = rig.Make("motion.move_until_signal",
                             {{"target", Target()},
                              {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
                              {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
                              {"goal", Pose()},
                              {"velocity_scale", Num(1.0)},
                              {"acceleration_scale", Num(1.0)},
                              {"planning_timeout_s", Num(2.0)},
                              {"execution_timeout_s", Num(10.0)},
                              {"stop_mode", Text("soft_on_path")},
                              {"on_signal", Text("success")}});
      auto context = rig.Context();
      ASSERT_TRUE(action->Enter(context).running());
      const RequestRef first = context.LastRef();
      const auto fact = [&](CanonicalValue::Object value) {
        return JudgeAct(*action, context,
                        CompleteFactOf(first, "operation_assessment", std::move(value)));
      };
      const auto result = [&] {
        CanonicalValue::Object extra{{"ended_by", Text("condition")}};
        if (end == End::kRetiredInResult) extra.emplace_back("resident", Flag(false));
        return JudgeAct(*action, context,
                        CompleteResultOf(context, first, OperationResult(11, "interrupted", std::move(extra))));
      };
      if (end == End::kRetiredInResult) {
        if (row_first) {
          ASSERT_TRUE(fact(row(true, CanonicalValue())).running());
        }
        EXPECT_TRUE(result().succeeded());
        EXPECT_EQ(context.sent.size(), 1U);
        continue;
      }
      if (row_first) {
        ASSERT_TRUE(fact(row(true, CanonicalValue())).running());
        ASSERT_TRUE(result().running());
      } else {
        ASSERT_TRUE(result().running());
        ASSERT_TRUE(fact(row(true, CanonicalValue())).running());
      }
      EXPECT_EQ(context.sent.size(), 1U);
      if (end == End::kRetired) {
        EXPECT_TRUE(fact(row(false, CanonicalValue())).succeeded());
        EXPECT_EQ(context.sent.size(), 1U);
      } else if (end == End::kResetRequired) {
        const LeafStep retained = fact(row(true, assessment("reset_required", false)));
        ASSERT_TRUE(retained.failure().has_value());
        EXPECT_EQ(retained.failure()->code(), "motion_interrupt_operation_retained");
        EXPECT_EQ(context.sent.size(), 1U);
      } else {
        ASSERT_TRUE(fact(row(true, assessment("action_required", true))).running());
        ASSERT_EQ(context.sent.size(), 2U);
        EXPECT_EQ(context.Last().command, "apply_operation_recovery");
        EXPECT_TRUE(JudgeAct(*action, context,
                             CompleteResultOf(context, context.LastRef(),
                                              {{"result", Obj({{"accepted", Flag(true)}})}}))
                        .succeeded());
      }
    }
  }
}

// =========================================================================
// DX-4313 Item 2: `lite6_motion_retry` — automatic retry re-resolves
// blackboard `value_sources` (`trial.goal`) and rebuilds the motion payload.
// =========================================================================

TEST(Dx4306ExamplesFixes, MotionAutomaticRetryReResolvesBlackboardGoalBeforeRetrySubmit) {
  auto pose_at = [](const double x) {
    // OD-470 (x): a v5 target frame (0.3.1's frame rules refuse the bare
    // `{kind: target_frame}` this fixture had).
    return Obj({{"frame_ref", Obj({{"kind", Text("target_frame")},
                                   {"frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})}})},
                {"position_m", Arr({Num(x), Num(0.0), Num(0.2)})},
                {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}});
  };
  Rig rig({OutcomeKey(), Key("trial.goal", "stored_pose", KeyAccess::kReadWrite, pose_at(1.5))});
  CanonicalValue::Object params{{"target", Target()},
                                {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
                                {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
                                {"velocity_scale", Num(1.0)},
                                {"acceleration_scale", Num(1.0)},
                                {"planning_timeout_s", Num(1.0)},
                                {"execution_timeout_s", Num(30.0)},
                                {"automatic_retries", Num(3.0)},
                                {"automatic_retry_delay_s", Num(1.0)},
                                {"preempted_result", Text("failure")}};
  auto action = rig.Make("motion.move_to_pose", std::move(params), "n1", {GoalFromKey()});
  auto context = rig.Context();

  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  const auto goal_x = [](const SentRequest &submit) -> double {
    const auto &op = Member(submit.members, "operation").as_object();
    const auto &payload = Member(Member(op, "participants").as_array()[0].as_object(), "payload").as_object();
    const auto &motion = Member(payload, "motion").as_object();
    const auto &pos = Member(Member(motion, "goal").as_object(), "position_m").as_object();
    return Member(pos, "x_m").as_number();
  };
  EXPECT_DOUBLE_EQ(goal_x(context.Last()), 1.5);
  const RequestRef first = context.LastRef();

  // Attempt 0 fails `ik_failed` -> F4 -> close_operation -> enters backoff.
  ASSERT_TRUE(JudgeAct(*action, context,
                           CompleteResultOf(context, first, OperationResult(10, "failed",
                                                           {{"terminal_error", Obj({{"code", Text("ik_failed")},
                                                                                    {"details", Obj({})}})}})))
                  .running());
  ASSERT_TRUE(JudgeAct(*action, context, CompleteFactOf(first, "operation_assessment",
                                           RetryAssessment(true, "planning_no_effect", false)))
                  .running());
  ASSERT_EQ(context.Last().command, "apply_operation_recovery");
  const LeafStep backoff = JudgeAct(*action,
      context, CompleteResultOf(context, context.LastRef(), {{"result", Obj({{"accepted", Flag(true)}})}}));
  ASSERT_TRUE(backoff.running());
  ASSERT_TRUE(backoff.wait()->deadline().has_value());

  // Sibling updates `trial.goal` to a reachable pose during backoff.
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      rig.store->WriteInput("trial.goal", pose_at(0.25), OperatorOrigin())));

  // Backoff deadline expires -> attention check -> retry submits with the UPDATED goal (0.25).
  context.now = *backoff.wait()->deadline();
  const LeafStep attention = JudgeAct(*action, context, DeadlineReached{context.now});
  ASSERT_TRUE(attention.running());
  EXPECT_EQ(context.Last().command, "check_program_node_motion_attention");
  const LeafStep retry = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {}));
  ASSERT_TRUE(retry.running());
  EXPECT_EQ(context.Last().command, "submit");
  EXPECT_DOUBLE_EQ(goal_x(context.Last()), 0.25);
}

// =========================================================================
// DX-4314 Item 1: `mock_lite6_motion_retry` live sequence — initial active
// `planning` F4 (`recovery_assessment: null`), then `ik_failed` Result, then
// `waiting`/`terminal_cleanup_pending` F4, then settled `retry_ready` F4,
// close_operation, backoff, updated `trial.goal`, O5 check, and retry submit.
// =========================================================================

TEST(Dx4306ExamplesFixes, MotionAutomaticRetryIgnoresPreTerminalNullAssessmentAndWaitingPendingF4) {
  auto pose_at = [](const double x) {
    // OD-470 (x): a v5 target frame (0.3.1's frame rules refuse the bare
    // `{kind: target_frame}` this fixture had).
    return Obj({{"frame_ref", Obj({{"kind", Text("target_frame")},
                                   {"frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})}})},
                {"position_m", Arr({Num(x), Num(0.0), Num(0.2)})},
                {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}});
  };
  Rig rig({OutcomeKey(), Key("trial.goal", "stored_pose", KeyAccess::kReadWrite, pose_at(1.5))});
  CanonicalValue::Object params{{"target", Target()},
                                {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
                                {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
                                {"velocity_scale", Num(1.0)},
                                {"acceleration_scale", Num(1.0)},
                                {"planning_timeout_s", Num(1.0)},
                                {"execution_timeout_s", Num(30.0)},
                                {"automatic_retries", Num(3.0)},
                                {"automatic_retry_delay_s", Num(1.0)},
                                {"preempted_result", Text("failure")}};
  auto action = rig.Make("motion.move_to_pose", std::move(params), "n1", {GoalFromKey()});
  auto context = rig.Context();

  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef first = context.LastRef();
  const auto goal_x = [](const SentRequest &submit) -> double {
    const auto &op = Member(submit.members, "operation").as_object();
    const auto &payload = Member(Member(op, "participants").as_array()[0].as_object(), "payload").as_object();
    const auto &motion = Member(payload, "motion").as_object();
    const auto &pos = Member(Member(motion, "goal").as_object(), "position_m").as_object();
    return Member(pos, "x_m").as_number();
  };
  EXPECT_DOUBLE_EQ(goal_x(context.Last()), 1.5);

  // 1. Real Host EngineFactPublisher pushes an active `planning` F4 with `recovery_assessment: null`.
  ASSERT_TRUE(
      JudgeAct(*action, context,
                   CompleteFactOf(first, "operation_assessment",
                          {{"operation", Obj({{"operation_id", Int(10)}, {"operation_revision", Int(1)},
                                              {"state", Text("planning")}})},
                           {"operation_id", Int(10)},
                           {"recovery_assessment", CanonicalValue(nullptr)},
                           {"resident", Flag(true)}}))
          .running());

  // 2. `ik_failed` Result arrives before the terminal F4: must NOT treat the active null F4 as settled.
  ASSERT_TRUE(
      JudgeAct(*action, context,
                   CompleteResultOf(context, first, OperationResult(10, "failed",
                                                   {{"terminal_error", Obj({{"code", Text("ik_failed")},
                                                                            {"details", Obj({})}})}})))
          .running());

  // 3. Terminal F4 arrives with real Host `status: "waiting"`, `reason_code: "terminal_cleanup_pending"`: still waits.
  ASSERT_TRUE(JudgeAct(*action, context, CompleteFactOf(first, "operation_assessment",
                                           RetryAssessment(false, "planning_no_effect", true, "failed")))
                  .running());
  EXPECT_EQ(context.sent.size(), 1U);

  // 4. Settled F4 arrives (`status: "retry_ready"`, `eligible_close: true`): sends `close_operation`.
  ASSERT_TRUE(JudgeAct(*action, context, CompleteFactOf(first, "operation_assessment",
                                           RetryAssessment(true, "planning_no_effect", false, "failed")))
                  .running());
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "apply_operation_recovery");

  // 5. Close accepted -> enters 1.0s retry backoff; sibling updates `trial.goal` -> O5 check -> retry submits 0.25.
  const LeafStep backoff = JudgeAct(*action,
      context, CompleteResultOf(context, context.LastRef(), {{"result", Obj({{"accepted", Flag(true)}})}}));
  ASSERT_TRUE(backoff.running());
  ASSERT_TRUE(backoff.wait()->deadline().has_value());
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      rig.store->WriteInput("trial.goal", pose_at(0.25), OperatorOrigin())));
  context.now = *backoff.wait()->deadline();
  ASSERT_TRUE(JudgeAct(*action, context, DeadlineReached{context.now}).running());
  EXPECT_EQ(context.Last().command, "check_program_node_motion_attention");
  ASSERT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {})).running());
  EXPECT_EQ(context.Last().command, "submit");
  EXPECT_DOUBLE_EQ(goal_x(context.Last()), 0.25);
}

}  // namespace
}  // namespace manyforge::program_engine::test
