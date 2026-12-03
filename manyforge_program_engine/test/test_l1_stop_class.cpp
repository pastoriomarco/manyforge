#include "ref_request_tree_support.hpp"
#include "real_producer_fixtures.hpp"

namespace manyforge::program_engine::test {
namespace {

namespace fx = test_fixtures;

el::Fact StopAssessment(std::string_view recovery_class, std::string_view status, std::string_view reason,
                        bool eligible_close) {
  auto fact = std::get<el::Fact>(fx::LoadL1Frame("operation_assessment_settled"));
  auto assessment = Member(fact.value, "recovery_assessment").as_object();
  fx::ReplaceFixtureMember(assessment, "recovery_class", Text(std::string(recovery_class)));
  fx::ReplaceFixtureMember(assessment, "status", Text(std::string(status)));
  fx::ReplaceFixtureMember(assessment, "reason_code", Text(std::string(reason)));
  fx::ReplaceFixtureMember(assessment, "eligible_close", Flag(eligible_close));
  fx::ReplaceFixtureMember(fact.value, "recovery_assessment", Obj(std::move(assessment)));
  return fact;
}

TEST(StopClassRace, AWaitingOperatorClassDoesNotFinishTheMotionBeforeTheStopClassIsDecided) {
  Rig rig({RefOutcomeKey("n1")});
  auto action = rig.Make("motion.move_to_pose", RefMoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const auto submit = context.LastRef();
  auto result = std::get<el::Result>(fx::LoadL1Frame("motion_interrupted_resident"));
  ASSERT_EQ(result.request_id, submit.request_id);
  ASSERT_TRUE(action->Resume(context, LinkFrame{LinkId::kExecutionHost, std::move(result)}).running());

  // The earlier cleanup-only gate did not wait on this other native waiting reason.
  const auto early = StopAssessment("ordinary_operator_stop", "waiting", "stop_owner_active", false);
  const auto waiting = action->Resume(context, LinkFrame{LinkId::kExecutionHost, early});
  ASSERT_TRUE(waiting.running());
  ASSERT_TRUE(waiting.wait().has_value());
  EXPECT_EQ(waiting.wait()->requests().size(), 1U);
  EXPECT_EQ(context.sent.size(), 1U);

  const auto settled = StopAssessment("ordinary_program_stop", "retry_ready", "", true);
  const auto closing = action->Resume(context, LinkFrame{LinkId::kExecutionHost, settled});
  ASSERT_TRUE(closing.running());
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "apply_operation_recovery");

  auto answer = std::get<el::Result>(fx::LoadL1Frame("apply_operation_recovery_accepted"));
  answer.request_id = context.LastRef().request_id;
  EXPECT_TRUE(action->Resume(context, LinkFrame{LinkId::kExecutionHost, std::move(answer)}).interrupted());
}

// v2_owner.py `_fail_to_tree`: `pause_for_operator` holds the failed operation
// live for the operator: no close, the node ends at once.
TEST(StopClassRace, AProgramStopOfAPauseForOperatorNodeEndsWithoutClosing) {
  Rig rig({RefOutcomeKey("n1")});
  rig.holding_failures.insert("n1");
  auto action = rig.Make("motion.move_to_pose", RefMoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  auto result = std::get<el::Result>(fx::LoadL1Frame("motion_interrupted_resident"));
  result.request_id = context.LastRef().request_id;
  ASSERT_TRUE(action->Resume(context, LinkFrame{LinkId::kExecutionHost, std::move(result)}).running());
  const auto settled = StopAssessment("ordinary_program_stop", "retry_ready", "", true);
  EXPECT_TRUE(action->Resume(context, LinkFrame{LinkId::kExecutionHost, settled}).interrupted());
  EXPECT_EQ(context.sent.size(), 1U);
}

// An operator hold stays resident for its Resume: no close, interrupted.
TEST(StopClassRace, AnOperatorHoldIsNotClosed) {
  Rig rig({RefOutcomeKey("n1")});
  auto action = rig.Make("motion.move_to_pose", RefMoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  auto result = std::get<el::Result>(fx::LoadL1Frame("motion_interrupted_resident"));
  result.request_id = context.LastRef().request_id;
  ASSERT_TRUE(action->Resume(context, LinkFrame{LinkId::kExecutionHost, std::move(result)}).running());
  const auto settled = StopAssessment("ordinary_operator_stop", "retry_ready", "", true);
  EXPECT_TRUE(action->Resume(context, LinkFrame{LinkId::kExecutionHost, settled}).interrupted());
  EXPECT_EQ(context.sent.size(), 1U);
}

}  // namespace
}  // namespace manyforge::program_engine::test
