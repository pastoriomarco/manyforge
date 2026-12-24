// S2.8: reference tests of manyforge_behavior/tests/test_nodes.py ported on
// the engine's pose arithmetic (S2.3, pose_math.hpp). Expected results kept.

#include "node_action_test_support.hpp"
#include "owner_rig_support.hpp"

#include "manyforge_program_engine/pose_math.hpp"

#include <cmath>
#include <string>

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue Position(const CanonicalValue &x, const CanonicalValue &y, const CanonicalValue &z) {
  return Arr({x, y, z});
}

[[nodiscard]] CanonicalValue PoseAt(const CanonicalValue &position, const CanonicalValue &xyzw) {
  return Obj({{"frame_ref", Obj({{"kind", Text("cell_frame")}})},
              {"position_m", position},
              {"orientation", Obj({{"xyzw", xyzw}})}});
}

[[nodiscard]] CanonicalValue Unit() { return Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)}); }

// KEEP-AS-REFERENCE test_position_bounds_are_inclusive_by_choice_and_reject_empty_boxes.
TEST(NodesReference, PositionBoundsAreInclusiveByChoiceAndRejectEmptyBoxes) {
  const CanonicalValue one = Position(Num(1.0), Num(1.0), Num(1.0));
  const CanonicalValue zero = Position(Num(0.0), Num(0.0), Num(0.0));
  EXPECT_EQ(std::get<bool>(WithinBounds(&one, &zero, &one, true)), true);
  EXPECT_EQ(std::get<bool>(WithinBounds(&one, &zero, &one, false)), false);
  const CanonicalValue low = Position(Num(1.0), Num(0.0), Num(0.0));
  const CanonicalValue high = Position(Num(0.0), Num(1.0), Num(1.0));
  const auto empty = WithinBounds(&zero, &low, &high, true);
  ASSERT_TRUE(std::holds_alternative<std::string>(empty));
  EXPECT_NE(std::get<std::string>(empty).find("exceeds"), std::string::npos);
}

// KEEP-AS-REFERENCE test_pose_distance_math_is_finite_and_quaternion_sign_invariant.
TEST(NodesReference, PoseDistanceMathIsFiniteAndQuaternionSignInvariant) {
  const CanonicalValue origin = Position(Num(0.0), Num(0.0), Num(0.0));
  const auto five = DistanceBetween(PoseAt(origin, Unit()), PoseAt(Position(Num(3.0), Num(4.0), Num(0.0)), Unit()));
  EXPECT_DOUBLE_EQ(std::get<PoseDistance>(five).translation_m, 5.0);
  const auto flipped =
      DistanceBetween(PoseAt(origin, Unit()), PoseAt(origin, Arr({Num(0.0), Num(0.0), Num(0.0), Num(-1.0)})));
  EXPECT_DOUBLE_EQ(std::get<PoseDistance>(flipped).rotation_rad, 0.0);
  const double pi = std::acos(-1.0);
  const double s = std::sin(pi / 4.0);
  const double c = std::cos(pi / 4.0);
  const auto quarter =
      DistanceBetween(PoseAt(origin, Unit()), PoseAt(origin, Arr({Num(0.0), Num(0.0), Num(s), Num(c)})));
  EXPECT_NEAR(std::get<PoseDistance>(quarter).rotation_rad, pi / 2.0, 1e-9);
  // A NaN cannot be a canonical value (the codec refuses it), so the
  // reference's NaN case has no engine input; booleans and text remain.
  for (const CanonicalValue &bad : {Flag(true), Text("1")}) {
    const auto refused = DistanceBetween(PoseAt(Position(Num(0.0), Num(0.0), bad), Unit()), PoseAt(origin, Unit()));
    ASSERT_TRUE(std::holds_alternative<std::string>(refused));
    EXPECT_NE(std::get<std::string>(refused).find("finite"), std::string::npos);
  }
  const auto overflow = DistanceBetween(PoseAt(Position(Num(1e308), Num(0.0), Num(0.0)), Unit()),
                                        PoseAt(Position(Num(-1e308), Num(0.0), Num(0.0)), Unit()));
  ASSERT_TRUE(std::holds_alternative<std::string>(overflow));
  EXPECT_NE(std::get<std::string>(overflow).find("finite numeric range"), std::string::npos);
  const CanonicalValue huge = Arr({Num(1e308), Num(1e308), Num(1e308), Num(1e308)});
  const auto same = DistanceBetween(PoseAt(origin, huge), PoseAt(origin, huge));
  EXPECT_NEAR(std::get<PoseDistance>(same).rotation_rad, 0.0, 1e-6);
}

[[nodiscard]] double At(const CanonicalValue &pose, const char *member, const std::size_t i) {
  return pose.find_object_member(member)->as_array().at(i).as_number();
}

// KEEP-AS-REFERENCE test_pose_offset_composes_intrinsic_rpy_in_pose_or_given_axes.
// (The reference's malformed axes case has no engine input: the axes are a
// quaternion by type.)
TEST(NodesReference, PoseOffsetComposesIntrinsicRpyInPoseOrGivenAxes) {
  const double pi = std::acos(-1.0);
  const double s = std::sin(pi / 4.0);
  const double c = std::cos(pi / 4.0);
  const CanonicalValue frame = Obj({{"kind", Text("scene_resource")}, {"scene_resource_id", Text("fixture")}});
  const CanonicalValue rolled = Obj({{"frame_ref", frame},
                                     {"position_m", Arr({Num(1.0), Num(0.0), Num(0.0)})},
                                     {"orientation", Obj({{"xyzw", Arr({Num(s), Num(0.0), Num(0.0), Num(c)})}})}});
  const CanonicalValue offset =
      Obj({{"position_m", Arr({Num(0.0), Num(0.1), Num(0.0)})}, {"rpy_deg", Arr({Num(0.0), Num(0.0), Num(90.0)})}});
  // Rolled 90 degrees about X, the pose's own +Y is the frame's +Z.
  const CanonicalValue moved = std::get<CanonicalValue>(OffsetPose(rolled, offset, nullptr));
  EXPECT_EQ(*moved.find_object_member("frame_ref"), frame);
  EXPECT_NEAR(At(moved, "position_m", 0U), 1.0, 1e-9);
  EXPECT_NEAR(At(moved, "position_m", 1U), 0.0, 1e-9);
  EXPECT_NEAR(At(moved, "position_m", 2U), 0.1, 1e-9);
  // Along the pose frame's own axes (identity): +Y stays +Y, yaw about +Z.
  const Quaternion identity{0.0, 0.0, 0.0, 1.0};
  const CanonicalValue framed = std::get<CanonicalValue>(OffsetPose(rolled, offset, &identity));
  EXPECT_EQ(*framed.find_object_member("frame_ref"), frame);
  EXPECT_NEAR(At(framed, "position_m", 0U), 1.0, 1e-9);
  EXPECT_NEAR(At(framed, "position_m", 1U), 0.1, 1e-9);
  EXPECT_NEAR(At(framed, "position_m", 2U), 0.0, 1e-9);
  const Quaternion yaw{0.0, 0.0, s, c};
  const Quaternion expected = QuaternionMultiply(yaw, Quaternion{s, 0.0, 0.0, c});
  const CanonicalValue &xyzw = *framed.find_object_member("orientation")->find_object_member("xyzw");
  double dot = 0.0;
  for (std::size_t i = 0U; i < 4U; ++i)
    dot += xyzw.as_array().at(i).as_number() * expected[i];
  EXPECT_NEAR(std::fabs(dot), 1.0, 1e-9);
  // Along axes yawed +90 degrees: their +Y is the frame's -X.
  const CanonicalValue turned = std::get<CanonicalValue>(OffsetPose(rolled, offset, &yaw));
  EXPECT_NEAR(At(turned, "position_m", 0U), 0.9, 1e-9);
  EXPECT_NEAR(At(turned, "position_m", 1U), 0.0, 1e-9);
  EXPECT_NEAR(At(turned, "position_m", 2U), 0.0, 1e-9);
}

}  // namespace
}  // namespace manyforge::program_engine::test

// --- S2.8 fifth pass: the rest of test_nodes.py. The runner's
// OperatorMotionStopState / OperatorMotionStopPolicy wrapper is the run
// owner's HoldGate over the pushed F3 scope here (E11, spec 400 §7.2), on
// the owner rig's composite tree; the logic helpers are the catalog nodes
// that use them. ---

namespace manyforge::program_engine::test {
namespace {

/// The member the typed parameters of `node_id` refuse (OD-493: node
/// parameters are typed by the catalog), empty when they are accepted.
[[nodiscard]] std::string RefusedMember(const std::string &node_id, CanonicalValue::Object parameters) {
  params::Parameters typed;
  const auto problem = params::FromCanonicalValue(*params::KindOf(node_id), Obj(std::move(parameters)), typed);
  return problem.has_value() ? std::string(problem->member) : std::string();
}

/// A submit's result with `outcome`: `ended_by` and `caused_by` are nullable
/// members it always carries (l1_values.fbs SubmitResult).
[[nodiscard]] CanonicalValue::Object Submitted(const std::string &outcome) {
  return {{"outcome", Text(outcome)}, {"ended_by", CanonicalValue(nullptr)}, {"caused_by", CanonicalValue(nullptr)}};
}

[[nodiscard]] OwnerRigOptions TreeOptions(const OwnerRigOptions::Tree tree, std::set<std::string> continue_nodes = {}) {
  OwnerRigOptions options;
  options.tree = tree;
  options.continue_nodes = std::move(continue_nodes);
  return options;
}

// KEEP-AS-REFERENCE test_boolean_condition_is_strict: only a boolean true
// is true. (`expected=1` refused by type: the engine's node has no
// `expected` parameter, its condition is compared with true.) OD-493: the
// condition is typed by the catalog (bool), so a number is refused where the
// Program's parameters are read, before any attempt.
TEST(NodesReference, BooleanConditionIsStrict) {
  Rig rig;
  auto yes = rig.Make("logic.check_condition", {{"condition", Flag(true)}}, "yes");
  auto yes_context = rig.Context("yes");
  EXPECT_TRUE(yes->Enter(yes_context).succeeded());
  EXPECT_EQ(RefusedMember("logic.check_condition", {{"condition", Num(1.0)}}), "condition");
  auto no = rig.Make("logic.check_condition", {{"condition", Flag(false)}}, "no");
  auto no_context = rig.Context("no");
  EXPECT_TRUE(no->Enter(no_context).failed());
}

// KEEP-AS-REFERENCE test_typed_comparison_never_coerces_between_key_types:
// the comparison follows the key's type and never coerces. (`1 == 1.0` on
// an int64 key: a canonical value has one number type, RFC 8785, so an
// integral number is an int64; that case has no counterpart.)
TEST(NodesReference, TypedComparisonNeverCoercesBetweenKeyTypes) {
  Rig rig({Key("f", "float64", KeyAccess::kReadWrite, Num(3.0)),
           Key("g", "float64", KeyAccess::kReadWrite, Num(1.0)),
           Key("flag", "bool", KeyAccess::kReadWrite, Flag(true)),
           Key("name", "string", KeyAccess::kReadWrite, Text("a")),
           Key("pose", "stored_pose", KeyAccess::kReadWrite, Pose())});
  const auto check = [&rig](const std::string &id, const std::string &key, const std::string &op,
                            const CanonicalValue &value, std::optional<double> tolerance = std::nullopt) {
    CanonicalValue::Object parameters{{"key", Text(key)}, {"operator", Text(op)}, {"value", value}};
    if (tolerance.has_value())
      parameters.emplace_back("tolerance", Num(*tolerance));
    auto action = rig.Make("logic.check_value", std::move(parameters), id);
    auto context = rig.Context(id);
    return action->Enter(context);
  };
  EXPECT_TRUE(check("lt", "f", "<", Num(3.5)).succeeded());
  EXPECT_TRUE(check("tol", "g", "==", Num(1.0000001), 1e-6).succeeded());
  // A refused comparison names the node's parameter and the finding there
  // (`program_node_failed` with reason `comparison_failed`).
  const auto refused = [&](const std::string &id, const std::string &key, const std::string &op,
                           const CanonicalValue &value, const std::string &parameter,
                           const link::ProblemKind problem) {
    const LeafStep step = check(id, key, op, value);
    ASSERT_TRUE(step.failed()) << id;
    EXPECT_EQ(step.failure()->code(), codes::kProgramNodeFailed) << id;
    EXPECT_EQ(step.failure()->reason(), std::optional<ErrorReason>(ErrorReason::comparison_failed)) << id;
    const auto *details = step.failure()->error().details_as_program_node();
    ASSERT_NE(details, nullptr) << id;
    ASSERT_NE(details->key(), nullptr) << id;
    EXPECT_EQ(details->key()->string_view(), key) << id;
    ASSERT_NE(details->problem(), nullptr) << id;
    // The path names the node by its kind id (node_preview.cpp's convention).
    EXPECT_EQ(details->problem()->path()->string_view(), "node[logic.check_value].parameters." + parameter) << id;
    EXPECT_EQ(details->problem()->problem(), problem) << id;
  };
  refused("bool", "flag", "==", Int(1), "value", link::ProblemKind::wrong_type);
  refused("float", "f", "==", Flag(true), "value", link::ProblemKind::not_finite);
  refused("string", "name", "<", Text("b"), "operator", link::ProblemKind::not_allowed);
  // A pose key's value is a stored pose (OD-493: an empty object is no
  // Program value and is refused where the parameters are read).
  EXPECT_EQ(RefusedMember("logic.check_value", {{"key", Text("pose")}, {"operator", Text("==")}, {"value", Obj({})}}),
            "value");
  refused("pose", "pose", "==", Pose(), "value", link::ProblemKind::not_allowed);
}

// KEEP-AS-REFERENCE test_operator_stop_policy_holds_without_ticking_and_resumes_exact_run:
// a node the host holds is not entered again while held; when the hold is
// released the same attempt goes on (no new request) and ends with its
// real result.
TEST(NodesReference, OperatorStopPolicyHoldsWithoutTickingAndResumesExactRun) {
  OwnerRig rig;
  ASSERT_EQ(rig.Submits("arm_move"), 1U);
  rig.Scope({"arm_move"}, {}, 1U);
  EXPECT_TRUE(rig.owner->Held(MotionLeaf("arm_move")));
  EXPECT_EQ(rig.Submits("arm_move"), 1U);
  // OD-447: stopping while no stopped operation is reported.
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "stopping");
  rig.Scope({}, {}, 2U);
  EXPECT_FALSE(rig.owner->Held(MotionLeaf("arm_move")));
  EXPECT_EQ(rig.Submits("arm_move"), 1U);  // the exact run goes on
  rig.Result(rig.Submit("arm_move"), Submitted("succeeded"));
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "succeeded");
}

// KEEP-AS-REFERENCE test_operator_stop_projection_keeps_only_current_node_holds:
// the holds are the latest pushed scope's; a node no longer named is not
// held; a composite is never held (spec 400 §7.2). The reference's late
// older read, its revision-less publish and its foreign node are read
// mechanics (D17: the scope is pushed in order on one connection, D10).
TEST(NodesReference, OperatorStopProjectionKeepsOnlyCurrentNodeHolds) {
  OwnerRig rig;
  rig.Scope({"arm_move", "tool_move"}, {}, 1U);
  EXPECT_TRUE(rig.owner->Held(MotionLeaf("arm_move")));
  EXPECT_TRUE(rig.owner->Held(MotionLeaf("tool_move")));
  EXPECT_FALSE(rig.owner->Held(OwnerRig::Root({})));
  rig.Scope({"tool_move"}, {}, 2U);
  EXPECT_TRUE(rig.owner->Held(MotionLeaf("tool_move")));
  EXPECT_FALSE(rig.owner->Held(MotionLeaf("arm_move")));
  EXPECT_EQ(rig.owner->scope().hold_revision, std::optional<std::uint64_t>(2U));
  rig.Scope({}, {}, 3U);
  EXPECT_FALSE(rig.owner->Held(MotionLeaf("tool_move")));
}

// KEEP-AS-REFERENCE test_operator_stop_state_measures_held_time_per_subtree_on_its_clock:
// held time per hold scope on the Program clock: it counts while held,
// stops at the release and accumulates over a later hold. (The parent's
// "whole subtree held" time has no counterpart: a hold scope is the nearest
// self-or-ancestor whose policy is `hold`, R5; the rig's leaves are their
// own scopes.)
TEST(NodesReference, OperatorStopStateMeasuresHeldTimePerScopeOnItsClock) {
  OwnerRig rig;
  EXPECT_EQ(rig.owner->HeldNanoseconds("arm_move"), 0);
  rig.Scope({"arm_move"}, {}, 1U);
  rig.engine.clock.Advance(2 * kSecond);
  EXPECT_EQ(rig.owner->HeldNanoseconds("arm_move"), 2 * kSecond);
  rig.Scope({"arm_move", "tool_move"}, {}, 2U);
  rig.engine.clock.Advance(kSecond);
  EXPECT_EQ(rig.owner->HeldNanoseconds("arm_move"), 3 * kSecond);
  EXPECT_EQ(rig.owner->HeldNanoseconds("tool_move"), kSecond);
  rig.Scope({}, {}, 3U);
  rig.engine.clock.Advance(7 * kSecond);
  EXPECT_EQ(rig.owner->HeldNanoseconds("arm_move"), 3 * kSecond);
  EXPECT_EQ(rig.owner->HeldNanoseconds("tool_move"), kSecond);
  rig.Scope({"arm_move"}, {}, 4U);
  rig.engine.clock.Advance(kSecond / 2);
  EXPECT_EQ(rig.owner->HeldNanoseconds("arm_move"), 3 * kSecond + kSecond / 2);
}

// KEEP-AS-REFERENCE test_held_transaction_completes_visibly_without_starting_or_replaying_actions
// (success in a Sequence, failure in a Fallback): a held node whose
// operation completes shows its real result; the next node is not started
// while held and the completed one is not started again; after the release
// the next node starts. (`observed_before_tick` is py_trees' order.)
TEST(NodesReference, HeldTransactionCompletesVisiblyWithoutStartingOrReplayingActions) {
  for (const bool success : {true, false}) {
    OwnerRig rig(RecoveryPolicy::kFail, false, {}, false,
                 TreeOptions(success ? OwnerRigOptions::Tree::kSequence : OwnerRigOptions::Tree::kFallback));
    ASSERT_EQ(rig.Submits("arm_move"), 1U);
    ASSERT_EQ(rig.Submits("tool_move"), 0U);
    rig.Scope({"arm_move", "tool_move"}, {}, 1U);
    if (success)
      rig.Result(rig.Submit("arm_move"), Submitted("succeeded"));
    else
      rig.Refuse(rig.Submit("arm_move"), "planning_no_feasible_plan");
    EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), success ? "succeeded" : "failed") << success;
    EXPECT_EQ(rig.Submits("tool_move"), 0U) << success;
    EXPECT_FALSE(RunStateTerminal(rig.owner->state())) << success;
    rig.engine.Settle();
    EXPECT_EQ(rig.Submits("arm_move"), 1U) << success;
    rig.Scope({}, {}, 2U);
    EXPECT_EQ(rig.Submits("arm_move"), 1U) << success;
    EXPECT_EQ(rig.Submits("tool_move"), 1U) << success;
  }
}

// KEEP-AS-REFERENCE test_held_repeat_consumes_each_completed_action_only_once:
// a Repeat of 2: the first iteration completes while held and is consumed
// once (no new start while held); after the release the second iteration
// starts; it completes while held again and the Repeat succeeds.
TEST(NodesReference, HeldRepeatConsumesEachCompletedActionOnlyOnce) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, TreeOptions(OwnerRigOptions::Tree::kRepeat));
  ASSERT_EQ(rig.Submits("arm_move"), 1U);
  rig.Scope({"arm_move"}, {}, 1U);
  rig.Result(rig.Submit("arm_move"), Submitted("succeeded"));
  for (int i = 0; i < 3; ++i) {
    rig.engine.Settle();
    EXPECT_EQ(rig.Submits("arm_move"), 1U);
    EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "succeeded");
    // The root still runs (the reference's root RUNNING): a held scope with
    // no recorded intervention keeps the run `running` (program_run_owner.py
    // 4288: only an intervention makes it intervention_required).
    EXPECT_EQ(rig.owner->state(), RunState::kRunning);
  }
  rig.Scope({}, {}, 2U);
  EXPECT_EQ(rig.Submits("arm_move"), 2U);
  rig.Scope({"arm_move"}, {}, 3U);
  rig.Result(rig.Submit("arm_move"), Submitted("succeeded"));
  EXPECT_EQ(rig.owner->state(), RunState::kSucceeded);
}

// KEEP-AS-REFERENCE test_stop_settlement_changes_wake_once_without_reopening_a_hold:
// each change of the pushed scope (stopping, settled, faulted) is taken
// once; the same fact again changes nothing. (The reference's delayed
// older observations are read crossings: the scope is pushed in order,
// D17, D10.)
TEST(NodesReference, StopSettlementChangesWakeOnceWithoutReopeningAHold) {
  OwnerRig rig;
  const std::set<std::string> held{"arm_move", "tool_move"};
  const std::uint64_t before = rig.owner->revision();
  rig.Scope(held, held, 1U);
  const std::uint64_t stopping = rig.owner->revision();
  EXPECT_GT(stopping, before);
  rig.Scope(held, {"tool_move"}, 1U);
  EXPECT_EQ(rig.owner->scope().stopping_nodes, (std::set<std::string, std::less<>>{"tool_move"}));
  const std::uint64_t one_stopping = rig.owner->revision();
  rig.Scope(held, {"tool_move"}, 1U);  // the same fact again
  EXPECT_EQ(rig.owner->revision(), one_stopping);
  rig.Scope(held, {}, 1U, "none", {"tool_move"});
  EXPECT_EQ(rig.owner->scope().faulted_nodes, (std::set<std::string, std::less<>>{"tool_move"}));
  const std::uint64_t faulted = rig.owner->revision();
  rig.Scope(held, {}, 1U, "none", {"tool_move"});
  EXPECT_EQ(rig.owner->revision(), faulted);
  EXPECT_EQ(rig.Submits("arm_move"), 1U);  // no hold reopened, nothing entered again
  EXPECT_EQ(rig.Submits("tool_move"), 1U);
}

// KEEP-AS-REFERENCE test_operator_stop_holds_only_the_authored_branch_while_parallel_continue_ticks:
// in a Parallel the held branch waits while the branch whose policy is
// `continue` goes on to its result.
TEST(NodesReference, OperatorStopHoldsOnlyTheAuthoredBranchWhileParallelContinueRuns) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false,
               TreeOptions(OwnerRigOptions::Tree::kParallelAll, {"tool_move"}));
  rig.Scope({"arm_move", "tool_move"}, {}, 1U);
  EXPECT_TRUE(rig.owner->Held(MotionLeaf("arm_move")));
  EXPECT_FALSE(rig.owner->Held(MotionLeaf("tool_move")));
  rig.Result(rig.Submit("tool_move"), Submitted("succeeded"));
  EXPECT_EQ(rig.owner->NodeStatuses().at("tool_move"), "succeeded");
  // OD-447: the held motion is stopping until its stopped operation is reported.
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "stopping");
  EXPECT_EQ(rig.Submits("arm_move"), 1U);
  EXPECT_FALSE(rig.run->tree_end().has_value());
}

// KEEP-AS-REFERENCE test_operator_stop_mixed_ancestor_preserves_independent_work_and_sequence_order
// (parallel and sequence): a hold of the first motion leaves the
// Parallel's other motion running to its end, and in a Sequence the
// second motion is never reached past the held first; once released the
// first motion runs again (its stopped attempt is entered afresh).
TEST(NodesReference, OperatorStopMixedAncestorPreservesIndependentWorkAndSequenceOrder) {
  for (const auto tree : {OwnerRigOptions::Tree::kParallelAll, OwnerRigOptions::Tree::kSequence}) {
    const bool parallel = tree == OwnerRigOptions::Tree::kParallelAll;
    OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, TreeOptions(tree));
    rig.OperatorStop({"arm_move"}, 1U);
    EXPECT_EQ(rig.Submits("arm_move"), 1U) << parallel;
    EXPECT_EQ(rig.Submits("tool_move"), parallel ? 1U : 0U) << parallel;
    if (parallel) {
      rig.Result(rig.Submit("tool_move"), Submitted("succeeded"));
      EXPECT_EQ(rig.owner->NodeStatuses().at("tool_move"), "succeeded");
    }
    EXPECT_FALSE(RunStateTerminal(rig.owner->state())) << parallel;
    rig.Command(1U, "resume_motion", {{"group_id", Text("arm")}, {"expected_hold_revision", IntegerValue(1)}});
    rig.AnswerAttention();
    for (const auto *release : rig.Sent("release_program_selection"))
      rig.engine.Answer(release->request_id);
    rig.engine.Settle();
    rig.Scope({}, {}, 2U);
    EXPECT_EQ(rig.Submits("arm_move"), 2U) << parallel;
    EXPECT_EQ(rig.Submits("tool_move"), parallel ? 1U : 0U) << parallel;
  }
}

// CHANGED-BY D17 test_initial_ready_nodes_come_from_the_first_published_snapshot:
// the host pushes the full node mask with every scope (D17), the ready
// nodes included; the run takes the latest one and its hold revision, never
// a remembered first view.
TEST(NodesReference, ReadyNodesComeFromTheLatestPushedScope) {
  OwnerRig rig;
  const auto push = [&rig](const std::int64_t revision, CanonicalValue::Array indices) {
    PostFact(rig.engine, "run_scope", {{"program_run_id", IntegerValue(7)}},
                        {{"scope", Obj({{"hold_revision", IntegerValue(revision)},
                                        {"held_node_indices", Arr(indices)},
                                        {"stopping_node_indices", Arr({})},
                                        {"faulted_node_indices", Arr({})},
                                        {"ready_node_indices", Arr(indices)}})},
                         {"program_run_hold", Obj({{"frozen", Text("none")}})}});
    rig.engine.Settle();
  };
  push(41, {IntegerValue(0), IntegerValue(1)});
  EXPECT_EQ(rig.owner->scope().ready_nodes, (std::set<std::string, std::less<>>{"arm_move", "tool_move"}));
  push(42, {IntegerValue(1)});
  EXPECT_EQ(rig.owner->scope().hold_revision, std::optional<std::uint64_t>(42U));
  EXPECT_EQ(rig.owner->scope().ready_nodes, (std::set<std::string, std::less<>>{"tool_move"}));
}

}  // namespace
}  // namespace manyforge::program_engine::test
