#include "ref_request_tree_support.hpp"
#include "manyforge_program_engine/stop_outcome.hpp"
#include "real_producer_fixtures.hpp"
#include "typed_values_support.hpp"

namespace manyforge::program_engine::test {
namespace {

namespace fx = test_fixtures;

/// L1 fixture frame `frame` (its JSON object) as the verified frame the host
/// sends in answer to request `ref`: a result's value read as the request's
/// union arm, a fact's `request_id` subject set to it. Built from the
/// fixture's fact/value through the typed support, its value completed to
/// the schema's shape (typed_values_support.hpp): the fixtures' envelopes
/// predate the current L1 schema (see the S9b-B report).
HeldEvent L1Answer(const FakeContext &context, const RequestRef ref, const CanonicalValue::Object &frame) {
  const auto &value = Member(frame, "value").as_object();
  if (Member(frame, "type").as_string() == "fact")
    return CompleteFactOf(ref, Member(frame, "fact").as_string(), value);
  return CompleteResultOf(context, ref, value);
}

/// The real settled `operation_assessment` with the Stop class, status,
/// reason and close permission of the case.
CanonicalValue::Object StopAssessment(std::string_view recovery_class, std::string_view status, std::string_view reason,
                                      bool eligible_close) {
  auto fact = fx::LoadFixtureObject("l1", "operation_assessment_settled");
  auto value = Member(fact, "value").as_object();
  auto assessment = Member(value, "recovery_assessment").as_object();
  fx::ReplaceFixtureMember(assessment, "recovery_class", Text(std::string(recovery_class)));
  fx::ReplaceFixtureMember(assessment, "status", Text(std::string(status)));
  fx::ReplaceFixtureMember(assessment, "reason_code", Text(std::string(reason)));
  fx::ReplaceFixtureMember(assessment, "eligible_close", Flag(eligible_close));
  fx::ReplaceFixtureMember(value, "recovery_assessment", Obj(std::move(assessment)));
  fx::ReplaceFixtureMember(fact, "value", Obj(std::move(value)));
  return fact;
}

TEST(StopClassRace, AWaitingOperatorClassDoesNotFinishTheMotionBeforeTheStopClassIsDecided) {
  Rig rig({RefOutcomeKey("n1")});
  auto action = rig.Make("motion.move_to_pose", RefMoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const auto submit = context.LastRef();
  ASSERT_EQ(submit.request_id, 1U);  // the fixture's own request id
  ASSERT_TRUE(
      JudgeAct(*action, context, L1Answer(context, submit, fx::LoadFixtureObject("l1", "motion_interrupted_resident")))
          .running());

  // A stronger authority still owns the Stop. The early class cannot decide it.
  const auto early = StopAssessment("ordinary_operator_stop", "waiting", "stronger_authority_active", false);
  const auto row = OwnedTable::Complete("OperationAssessmentValue", Member(early, "value"));
  EXPECT_TRUE(AssessmentPending(row.as<link::OperationAssessmentValue>()->recovery_assessment()));
  const auto waiting = JudgeAct(*action, context, L1Answer(context, submit, early));
  ASSERT_TRUE(waiting.running());
  ASSERT_TRUE(waiting.wait().has_value());
  EXPECT_EQ(waiting.wait()->requests().size(), 1U);
  EXPECT_EQ(context.sent.size(), 1U);

  const auto settled = StopAssessment("ordinary_program_stop", "retry_ready", "", true);
  const auto closing = JudgeAct(*action, context, L1Answer(context, submit, settled));
  ASSERT_TRUE(closing.running());
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "close_operation");

  EXPECT_TRUE(JudgeAct(*action, context,
                       L1Answer(context, context.LastRef(),
                                fx::LoadFixtureObject("l1", "close_operation_accepted")))
                  .interrupted());
}

// A motion the host stopped for an earlier node's late failure keeps the robot
// until it is closed. The Kernel classes that Stop as an operator's; neither
// the class nor the node's own `pause_for_operator` keeps the operation. The
// node ends once the close answered, whichever of result and assessment is first.
TEST(StopClassRace, AMotionStoppedByAnEarlierFailureClosesItsOperationBeforeItEnds) {
  for (const bool pauses : {false, true})
    for (const bool assessed_first : {false, true}) {
      SCOPED_TRACE(std::string(pauses ? "pauses" : "fails") + (assessed_first ? ", assessed first" : ", result first"));
      Rig rig({RefOutcomeKey("n1")});
      if (pauses)
        rig.holding_failures.insert("n1");
      auto action = rig.Make("motion.move_to_pose", RefMoveParameters());
      auto context = rig.Context();
      ASSERT_TRUE(action->Enter(context).running());
      const auto submit = context.LastRef();
      auto result = fx::LoadFixtureObject("l1", "motion_interrupted_resident");
      auto value = Member(result, "value").as_object();
      fx::ReplaceFixtureMember(value, "outcome", Text("stopped_by_earlier_failure"));
      fx::ReplaceFixtureMember(value, "caused_by",
                               Obj({{"node_instance_id", Text("glue")}, {"node_attempt_id", Int(4)}}));
      fx::ReplaceFixtureMember(result, "value", Obj(std::move(value)));
      const auto settled = StopAssessment("ordinary_operator_stop", "action_required", "", true);
      const auto first = JudgeAct(*action, context, L1Answer(context, submit, assessed_first ? settled : result));
      ASSERT_TRUE(first.running());
      EXPECT_EQ(context.sent.size(), 1U);
      const auto closing = JudgeAct(*action, context, L1Answer(context, submit, assessed_first ? result : settled));
      ASSERT_TRUE(closing.running());
      ASSERT_EQ(context.sent.size(), 2U);
      EXPECT_EQ(context.Last().command, "close_operation");
      const auto ended = JudgeAct(*action, context,
                                  L1Answer(context, context.LastRef(),
                                           fx::LoadFixtureObject("l1", "close_operation_accepted")));
      ASSERT_TRUE(ended.stopped_by_earlier_failure());
      const auto *details = ended.failure()->error().details_as_execution_abort();
      ASSERT_NE(details, nullptr);
      ASSERT_NE(details->caused_by(), nullptr);
      EXPECT_EQ(details->caused_by()->node_instance_id()->string_view(), "glue");
      EXPECT_EQ(details->caused_by()->node_attempt_id(), 4U);
    }
}

// v2_owner.py `_fail_to_tree`: `pause_for_operator` holds the failed operation
// live for the operator: no close, the node ends at once.
TEST(StopClassRace, AProgramStopOfAPauseForOperatorNodeEndsWithoutClosing) {
  Rig rig({RefOutcomeKey("n1")});
  rig.holding_failures.insert("n1");
  auto action = rig.Make("motion.move_to_pose", RefMoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const auto submit = context.LastRef();
  ASSERT_TRUE(
      JudgeAct(*action, context, L1Answer(context, submit, fx::LoadFixtureObject("l1", "motion_interrupted_resident")))
          .running());
  const auto settled = StopAssessment("ordinary_program_stop", "retry_ready", "", true);
  EXPECT_TRUE(JudgeAct(*action, context, L1Answer(context, submit, settled)).interrupted());
  EXPECT_EQ(context.sent.size(), 1U);
}

// An operator hold stays resident for its Resume: no close, interrupted.
TEST(StopClassRace, AnOperatorHoldIsNotClosed) {
  Rig rig({RefOutcomeKey("n1")});
  auto action = rig.Make("motion.move_to_pose", RefMoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const auto submit = context.LastRef();
  ASSERT_TRUE(
      JudgeAct(*action, context, L1Answer(context, submit, fx::LoadFixtureObject("l1", "motion_interrupted_resident")))
          .running());
  const auto settled = StopAssessment("ordinary_operator_stop", "retry_ready", "", true);
  EXPECT_TRUE(JudgeAct(*action, context, L1Answer(context, submit, settled)).interrupted());
  EXPECT_EQ(context.sent.size(), 1U);
}

}  // namespace
}  // namespace manyforge::program_engine::test
