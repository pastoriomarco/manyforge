// OD-499 (60) P2: a failure hold gets its operation-failure row also when the
// motion's F4 follows its result (`robot_submit` is `facts_follow_result`,
// node_actions.cpp). Before the fix RunOwner::OnAssessment refreshed only the
// failed run's own row; the held node's row was filled only when the hold was
// made, from the facts present then (none), and stayed empty.

#include "owner_rig_support.hpp"
#include "real_producer_fixtures.hpp"

#include <cstdint>
#include <string>

namespace manyforge::program_engine::test {
namespace {

/// The failed operation's F4 row (closable), as test_run_owner's
/// FailurePause cases push it: the host's F4 row (its producer's
/// fixture) with the failed operation and its assessment.
void PostFailedAssessment(OwnerRig &rig, const std::uint64_t request) {
  const auto id = IntegerValue(static_cast<std::int64_t>(request));
  PostFact(rig.engine, "operation_assessment", {{"request_id", id}},
           test_fixtures::L1FixtureValue("operation_assessment_pending",
           {{"operation", Obj({{"state", Text("failed")}, {"stop_event_id", IntegerValue(0)}, {"operation_id", id},
                               {"operation_revision", IntegerValue(2)},
                               {"participants", Arr({Obj({{"state", Text("failed")},
                                                          {"resources", Arr({Text("arm")})},
                                                          {"terminal_fact", Obj({{"kind", Text("local_failure")},
                                                                                 {"effect", Text("no_effect")}})}})})}})},
            {"operation_id", id},
            {"recovery_assessment", Obj({{"recovery_class", Text("none")},
                                         {"status", Text("action_required")},
                                         {"execution_state", Text("Failed")},
                                         {"eligible_close", CanonicalValue(true)},
                                         {"assessment_revision", IntegerValue(4)},
                                         {"control_command_epoch", IntegerValue(1)},
                                         {"execution_id", IntegerValue(9)},
                                         {"allowed_actions", Arr({})}})},
            {"recovery_participants", Arr({})},
            {"resident", CanonicalValue(true)}}));
  rig.engine.Settle();
}

TEST(OD499P2, AHeldFailureGetsItsOperationFailureRowWhenTheF4FollowsTheResult) {
  OwnerRigOptions options;
  options.arm_policy = RecoveryPolicy::kPauseForOperator;
  options.arm_stop_scope = std::vector<std::string>{"arm"};
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  const std::uint64_t submit = rig.Submit("arm_move");
  rig.Accept(submit);
  // The result first, without any F4 yet: the failure is held at once.
  rig.Result(submit, {{"outcome", Text("failed")},
                      {"terminal_error", Obj({{"code", Text("planning_failed")},
                                              {"message", Text("no path for arm_move")},
                                              {"details", Obj({})}})}});
  ASSERT_TRUE(rig.owner->HoldsResult(MotionLeaf("arm_move")));
  ASSERT_EQ(rig.owner->state(), RunState::kInterventionRequired);
  const std::uint64_t held_at = rig.owner->revision();
  EXPECT_TRUE(Member(rig.owner->StatusObject(), "operation_failures").as_array().empty());

  // The F4 follows: the held node's row is filled from it.
  PostFailedAssessment(rig, submit);
  const Object status = rig.owner->StatusObject();
  const auto &rows = Member(status, "operation_failures").as_array();
  ASSERT_EQ(rows.size(), 1U);
  const Object &row = rows.front().as_object();
  EXPECT_EQ(Member(row, "node_instance_id"), Text("arm_move"));
  EXPECT_EQ(Member(Member(row, "operation").as_object(), "operation_id"),
            IntegerValue(static_cast<std::int64_t>(submit)));
  EXPECT_EQ(Member(row, "recovery_class"), Text("none"));
  // The run revision the operator saw at the hold is kept.
  EXPECT_EQ(Member(row, "operator_facing_run_revision"), IntegerValue(static_cast<std::int64_t>(held_at)));
}

}  // namespace
}  // namespace manyforge::program_engine::test
