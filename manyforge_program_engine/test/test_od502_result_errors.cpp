// OD-502 (67)(a): SubmitResult and GripperCommandResult carry the bounded
// LinkError (`terminal_error`, `error`) instead of ErrorBody; the
// always-empty `triggers` is gone; StopPose's joint rows are bounded by the
// retained robot model's joints (runtime:target_joints). Cause: the results'
// ErrorBody details were an unbounded dynamic map, so no result latch had a
// schema maximum. Each test reads a result as the host now writes it.

#include <manyforge_link_schema/l1_values_encode.generated.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_program_engine/typed_copy.hpp>

#include <string>
#include <string_view>
#include <vector>

#include "node_action_test_support.hpp"
#include "real_producer_fixtures.hpp"
#include "typed_values_support.hpp"

namespace manyforge::program_engine::test {
namespace {

namespace cat = link::catalog;

// The two results are bounded now (generated maxima, OD-502 (67)).
static_assert(!cat::kSubmitResultMaxWireBytesUnbounded);
static_assert(!cat::kGripperCommandResultMaxWireBytesUnbounded);
static_assert(cat::kGripperCommandResultMaxWireBytes > cat::kLinkErrorMaxWireBytes);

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

TEST(OD502Item67, ASubmitResultsTypedLinkErrorIsTheNodesFailure) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef submit = context.LastRef();
  static_cast<void>(JudgeAct(*action, context,
                             CompleteFactOf(submit, "operation_assessment", NotRetryable())));
  // planning_failed's arm (planning_failure: typed, no map) and the
  // planner's own text as external text.
  const LeafStep failed = JudgeAct(
      *action, context,
      CompleteResultOf(context, submit,
                       {{"outcome", Text("failed")},
                        {"terminal_error", Obj({{"code", Text("planning_failed")},
                                                {"details", Obj({{"capability", Text("planning.ik.single_shot")}})},
                                                {"external_text", Obj({{"text", Text("no path")}, {"cut", Flag(false)}})},
                                                {"producer", Text("kernel")}})}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "planning_failed");
  ASSERT_NE(failed.failure()->error().details_as_planning_failure(), nullptr);
  EXPECT_EQ(failed.failure()->error().details_as_planning_failure()->capability()->string_view(),
            "planning.ik.single_shot");
  ASSERT_NE(failed.failure()->external_text(), nullptr);
  EXPECT_EQ(failed.failure()->external_text()->text()->string_view(), "no path");
  EXPECT_EQ(failed.failure()->producer(), "kernel");
}

TEST(OD502Item67, ALinkErrorWithoutProducerIsTheOwnersAsBefore) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef submit = context.LastRef();
  static_cast<void>(JudgeAct(*action, context,
                             CompleteFactOf(submit, "operation_assessment", NotRetryable())));
  // A code without its own arm (arm none).
  const LeafStep failed = JudgeAct(
      *action, context,
      CompleteResultOf(context, submit,
                       {{"outcome", Text("failed")},
                        {"terminal_error", Obj({{"code", Text("trajectory_aborted")},
                                                {"details", Obj({})}})}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "trajectory_aborted");
  EXPECT_EQ(failed.failure()->producer(), "owner");
}

TEST(OD502Item67, AGripperCommandResultsLinkErrorIsTheNodesFailure) {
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
                                       {"details", Obj({})},
                                       {"producer", Text("io")}})}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "io_device_write_unknown");
  EXPECT_EQ(failed.failure()->producer(), "io");
}


// OD-511: a commit result's `sent` and `confirmed` are bounded by the
// motion's own arm (RowBound::armed gap items, RunOwner::ArmedBound) and each
// confirmation's value by the Program value bounds (the run's list_items, the
// fixed text bound, OD-642). A result at that legal bound fits the node's
// reservation; one more item than reserved does not (each item here is larger
// than the maximum's slack for the absent members: the unset errors, the
// triggers and the operation, about 190 KB at these capacities).
TEST(OD511SubmitRows, ACommitResultAtItsArmsBoundFitsItsReservation) {
  cat::RuntimeCapacities c{};
  c.program_value_list_items = 16384U;
  constexpr std::size_t kArmed = 3U;
  // Each confirmation a text list at the bounds: list_items texts, the fixed
  // text bound together, at its encoded maximum: four bytes each in the
  // first ones (a four-byte text fills its padded string, a shorter one
  // hides in the padding), the rest empty.
  std::vector<std::string> texts(c.program_value_list_items);
  for (std::size_t i = 0U; i < cat::kProgramValueBytes / 4U; ++i)
    texts[i] = "tttt";
  const std::vector<std::string_view> views(texts.begin(), texts.end());
  const std::string node_id(cat::kIdentityBytes, 'n');
  std::vector<link::NodeAddressIn> nodes(kArmed);
  std::vector<link::SentEffectIn> sent(kArmed);
  std::vector<link::BoundedTextListValueIn> lists(kArmed);
  std::vector<link::ConfirmationEvidenceIn> confirmed(kArmed);
  for (std::size_t i = 0U; i < kArmed; ++i) {
    nodes[i].node_attempt_id = i + 1U;
    nodes[i].node_instance_id = node_id;
    sent[i].request_id = 100U + i;
    sent[i].node = &nodes[i];
    lists[i].value = {views.data(), views.size()};
    confirmed[i].node = &nodes[i];
    confirmed[i].value = {link::BoundedProgramValue::text_list_value, &lists[i]};
    confirmed[i].sample_at_ns = 1U;
  }
  link::SubmitResultIn in;
  in.ended_by = link::MotionEndedBy::commit;
  in.outcome = link::MotionOutcome::succeeded;
  in.sent = link::Seq<link::SentEffectIn>{sent.data(), sent.size()};
  in.confirmed = link::Seq<link::ConfirmationEvidenceIn>{confirmed.data(), confirmed.size()};
  link::Encoder source(4U * 1024U * 1024U, 2U * c.program_value_list_items, false);
  source.Begin();
  const auto bytes = source.Finish(link::Encode(source, in), nullptr);
  ASSERT_FALSE(bytes.empty());
  const auto &result = *flatbuffers::GetRoot<link::SubmitResult>(bytes.data());
  ASSERT_EQ(result.confirmed()->size(), kArmed);

  RequestRows rows;
  rows.Reserve(c, {.armed = kArmed});
  EXPECT_TRUE(rows.submit_result.SetCopy(result));
  ASSERT_NE(rows.submit_result.get(), nullptr);
  EXPECT_EQ(rows.submit_result.get()->sent()->size(), kArmed);
  EXPECT_EQ(rows.submit_result.get()->confirmed()->size(), kArmed);

  RequestRows fewer;
  fewer.Reserve(c, {.armed = kArmed - 1U});
  EXPECT_FALSE(fewer.submit_result.SetCopy(result));
  RequestRows none;  // the reservation before OD-511's fix: no arm counted
  none.Reserve(c, {});
  EXPECT_FALSE(none.submit_result.SetCopy(result));
}

// OD-642: a node's rows are the generated maxima at the node's own counts;
// each key its rule reads may carry a Program value text, at most the fixed
// bound (TextCapacity program_value), so no key type narrows them.
TEST(OD511RowBound, EveryReadKeyCarriesAtMostTheFixedTextBound) {
  cat::RuntimeCapacities c{};
  c.participants = 4U;  // the cell's; a node's operation has one
  c.participant_resources = 2U;
  c.target_joints = 6U;
  c.rule_inputs = 9U;
  c.rule_read_keys = 9U;
  c.program_value_list_items = 16U;
  const operation_rows::RowBound own{.rule_inputs = 4U, .rule_read_keys = 5U, .armed = 3U};
  cat::RuntimeCapacities counts = c;  // the node's counts
  counts.participants = 1U;
  counts.rule_inputs = 4U;
  counts.rule_read_keys = 5U;
  counts.armed_items = 3U;
  constexpr std::size_t kFinish = link::Encoder::kFinishOverhead;
  EXPECT_EQ(operation_rows::AssessmentBytes(c, own), cat::OperationAssessmentValueMaxWireBytes(counts) + kFinish);
  EXPECT_EQ(operation_rows::SubmitBytes(c, own), cat::SubmitResultMaxWireBytes(counts) + kFinish);
  // One more read key adds at least one fixed-bound text, and no more than
  // the text and its key row's fixed members.
  operation_rows::RowBound more = own;
  ++more.rule_read_keys;
  const std::size_t added = operation_rows::AssessmentBytes(c, more) - operation_rows::AssessmentBytes(c, own);
  EXPECT_GE(added, cat::kProgramValueBytes);
  EXPECT_LT(added, cat::kProgramValueBytes + 1024U);
}

}  // namespace
}  // namespace manyforge::program_engine::test
