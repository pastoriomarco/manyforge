// OD-502 (67)(a): SubmitResult and GripperCommandResult carry the bounded
// ExecutionError (`terminal_error`, `error`) instead of ErrorBody; the
// always-empty `triggers` is gone; StopPose's joint rows are bounded by the
// retained robot model's joints (runtime:target_joints). Cause: the results'
// ErrorBody details were an unbounded dynamic map, so no result latch had a
// schema maximum. Each test reads a result as the host now writes it.

#include <manyforge_link_schema/link_catalog.generated.hpp>

#include "node_action_test_support.hpp"
#include "real_producer_fixtures.hpp"
#include "typed_values_support.hpp"

namespace manyforge::program_engine::test {
namespace {

namespace cat = link::catalog;

// The two results are bounded now (generated maxima, OD-502 (67)).
static_assert(!cat::kSubmitResultMaxWireBytesUnbounded);
static_assert(!cat::kGripperCommandResultMaxWireBytesUnbounded);
static_assert(cat::kGripperCommandResultMaxWireBytes > cat::kExecutionErrorMaxWireBytes);

TEST(OD502Item67, StopPoseRowsAreBoundedByTheTargetJoints) {
  cat::RuntimeCapacities six{};
  six.target_joints = 6U;
  cat::RuntimeCapacities seven = six;
  seven.target_joints = 7U;
  // One more joint: one more name (identity) and one more position.
  EXPECT_GT(cat::SubmitResultMaxWireBytes(seven), cat::SubmitResultMaxWireBytes(six));
}

[[nodiscard]] KeyDeclaration OutcomeKey() {
  return Key(NodeOutcomeKey("n1"), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)));
}

[[nodiscard]] CanonicalValue::Object MoveParameters() {
  return {{"target", Target()},
          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
          {"goal", Pose()},
          {"velocity_scale", Num(1.0)},
          {"acceleration_scale", Num(1.0)},
          {"joint_position_tol_rad", Num(0.05)},
          {"translation_tol_m", Num(0.005)},
          {"rotation_tol_rad", Num(0.05)},
          {"planning_timeout_s", Num(2.0)},
          {"execution_timeout_s", Num(10.0)},
          {"cache_mode", Text("default")},
          {"automatic_retries", Num(0.0)},
          {"automatic_retry_delay_s", Num(1.0)},
          {"preempted_result", Text("failure")}};
}

/// The host's F4 row (its producer's fixture), assessed: no retry
/// (planning had no effect).
[[nodiscard]] CanonicalValue::Object NotRetryable() {
  return test_fixtures::L1FixtureValue(
      "operation_assessment_pending",
      {{"recovery_assessment",
        Obj({{"retry_eligibility", Obj({{"eligible", Flag(false)}, {"cause", Text("planning_no_effect")}})}})}});
}

TEST(OD502Item67, ASubmitResultsTypedExecutionErrorIsTheNodesFailure) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef submit = context.LastRef();
  static_cast<void>(JudgeAct(*action, context,
                             CompleteFactOf(submit, "operation_assessment", NotRetryable())));
  // The planning_failed arm of ExecutionErrorDetails (typed, no map).
  const LeafStep failed = JudgeAct(
      *action, context,
      CompleteResultOf(context, submit,
                       {{"outcome", Text("failed")},
                        {"terminal_error", Obj({{"code", Text("planning_failed")},
                                                {"message", Text("no path")},
                                                {"details", Obj({{"capability", Text("planning.ik.single_shot")}})},
                                                {"producer", Text("kernel")}})}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "planning_failed");
  EXPECT_EQ(failed.failure()->message(), "no path");
  EXPECT_EQ(failed.failure()->producer(), "kernel");
}

TEST(OD502Item67, AnExecutionErrorWithoutProducerIsTheOwnersAsBefore) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef submit = context.LastRef();
  static_cast<void>(JudgeAct(*action, context,
                             CompleteFactOf(submit, "operation_assessment", NotRetryable())));
  // A code without its own arm: the fallback arm's members are kept.
  const LeafStep failed = JudgeAct(
      *action, context,
      CompleteResultOf(context, submit,
                       {{"outcome", Text("failed")},
                        {"terminal_error", Obj({{"code", Text("trajectory_aborted")},
                                                {"message", Text("controller aborted")},
                                                {"details", Obj({{"cause_code", Text("goal_tolerance")}})}})}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "trajectory_aborted");
  EXPECT_EQ(failed.failure()->message(), "controller aborted");
  EXPECT_EQ(failed.failure()->producer(), "owner");
}

TEST(OD502Item67, AGripperCommandResultsExecutionErrorIsTheNodesFailure) {
  Rig rig;
  rig.binding.gripper.pneumatic = true;
  rig.binding.gripper.named_positions = LinearAliases(0.0, 1.0);
  rig.binding.gripper.max_position = 1.0;
  auto action = rig.Make("gripper.command_position", {{"target", Target("gripper", "jaw")}, {"position", Named("open")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.Last().command, "gripper_command");
  const LeafStep failed = JudgeAct(
      *action, context,
      CompleteResultOf(context, context.LastRef(),
                       {{"outcome", Text("failed")},
                        {"position", Text("open")},
                        {"valves_written", Num(1.0)},
                        {"error", Obj({{"code", Text("io_device_write_unknown")},
                                       {"message", Text("the valve write was not confirmed")},
                                       {"details", Obj({})},
                                       {"producer", Text("io")}})}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "io_device_write_unknown");
  EXPECT_EQ(failed.failure()->message(), "the valve write was not confirmed");
  EXPECT_EQ(failed.failure()->producer(), "io");
}

}  // namespace
}  // namespace manyforge::program_engine::test
