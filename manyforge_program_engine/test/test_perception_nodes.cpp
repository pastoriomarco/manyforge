// Bin picking (BIN_PICKING_ENGINE_PLAN S4; spec 410 §4.12; contract §3.1,
// §5.11; OD-459, OD-465 (1), OD-466 (2)/(5)): each perception node is one
// request to the bound component's perception element. The fake link uses
// the typed schema used by the production link.
#include "node_action_test_support.hpp"
#include "typed_values_support.hpp"

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

[[nodiscard]] CanonicalValue Camera() { return Target("bin_camera", "perception"); }

[[nodiscard]] CanonicalValue::Object CameraElement() {
  return {{"component_id", Text("bin_camera")}, {"kind", Text("perception")}};
}

[[nodiscard]] Object Observed(const std::string_view outcome, const std::int64_t count, const std::int64_t revision) {
  return {{"outcome", Text(std::string(outcome))},
          {"parts_observed", IntegerValue(count)},
          {"scene_revision_id", IntegerValue(revision)}};
}

[[nodiscard]] Object Selected(const std::string_view key, CanonicalValue pose = Pose(0.4), const double score = 0.91) {
  return {{"part_key", Text(std::string(key))},
          {"part_pose", std::move(pose)},
          {"part_class", Text("bracket")},
          {"part_score", Num(score)}};
}

TEST(ObservePartsNode, OneObserveToTheComponentsElementAndTheOutcomeWrittenAtTheResult) {
  Rig rig({Key("observation", "string")});
  auto action = rig.Make("perception.observe_parts",
                         {{"target", Camera()}, {"outcome_key", Text("observation")}, {"best_effort", Flag(false)}});
  ASSERT_TRUE(NodeActionFactory::ClassOf("perception.observe_parts") == E4Class::kOpensSomething);
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.LastRef().link, LinkId::kExecutionHost);
  EXPECT_EQ(context.Last().element, CameraElement());
  EXPECT_EQ(context.Last().command, "observe");
  // A full observation by default (E1, OD-466 (2)).
  EXPECT_TRUE(context.Last().members.empty());
  EXPECT_FALSE(std::holds_alternative<CanonicalValue>(rig.store->Read("observation")));
  ASSERT_TRUE(JudgeAct(*action, context, AcceptedOf(context, context.LastRef())).running());
  const LeafStep done = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), Observed("observed", 3, 9)));
  ASSERT_TRUE(done.succeeded());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("observation")), Text("observed"));
}

TEST(ObservePartsNode, AnEmptyBinAndNothingRecognisedAreSuccessesWithTheirOutcome) {
  for (const auto outcome : {"empty", "nothing_recognised"}) {
    Rig rig({Key("observation", "string")});
    auto action = rig.Make("perception.observe_parts", {{"target", Camera()}, {"outcome_key", Text("observation")}});
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), Observed(outcome, 0, 4))).succeeded());
    EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("observation")), Text(outcome));
  }
}

// OD-466 (2): best effort is opt-in; the budget goes to the provider.
TEST(ObservePartsNode, BestEffortSendsItsBudgetAndWithoutABudgetFailsBeforeAnyRequest) {
  Rig rig({Key("observation", "string")});
  auto action = rig.Make("perception.observe_parts", {{"target", Camera()},
                                                      {"outcome_key", Text("observation")},
                                                      {"best_effort", Flag(true)},
                                                      {"best_effort_budget_s", Num(1.5)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_EQ(Member(context.Last().members, "best_effort_budget_s"), Num(1.5));

  // A separate rig: Make rebuilds the factory the first action uses.
  Rig other({Key("observation", "string")});
  auto unset = other.Make("perception.observe_parts",
                          {{"target", Camera()}, {"outcome_key", Text("observation")}, {"best_effort", Flag(true)}});
  auto unset_context = other.Context();
  const LeafStep refused = unset->Enter(unset_context);
  ASSERT_TRUE(refused.failed());
  EXPECT_EQ(refused.failure()->code(), "owner_request_failed");
  EXPECT_TRUE(unset_context.sent.empty());
}

// E4: a failed observation changes nothing and is never `empty`; its typed
// reason is the node's failure as the host sent it.
TEST(ObservePartsNode, AFailedObservationIsTheHostsTypedFailureAndWritesNothing) {
  for (const auto reason : {ErrorReason::failed, ErrorReason::provider_not_answering}) {
    Rig rig({Key("observation", "string")});
    auto action = rig.Make("perception.observe_parts", {{"target", Camera()}, {"outcome_key", Text("observation")}});
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const LeafStep failed = JudgeAct(*action, context, RefusalOf(context.LastRef(), "observation_failed", {}, reason));
    ASSERT_TRUE(failed.failed());
    EXPECT_EQ(failed.failure()->code(), "observation_failed");
    EXPECT_TRUE(failed.failure()->has_reason(reason));
    EXPECT_FALSE(std::holds_alternative<CanonicalValue>(rig.store->Read("observation")));
  }
  // OD-466 (8): an observe while the component is disabled.
  Rig rig({Key("observation", "string")});
  auto action = rig.Make("perception.observe_parts", {{"target", Camera()}, {"outcome_key", Text("observation")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep disabled = JudgeAct(
      *action, context, RefusalOf(context.LastRef(), "component_not_enabled", {{"component_id", Text("bin_camera")}}));
  ASSERT_TRUE(disabled.failed());
  EXPECT_EQ(disabled.failure()->code(), "component_not_enabled");
}

TEST(ObservePartsNode, WaitingForCameraDoesNotStartOrWriteAnOutcome) {
  Rig rig({Key("observation", "string")});
  auto action = rig.Make("perception.observe_parts", {{"target", Camera()}, {"outcome_key", Text("observation")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep waiting = JudgeAct(
      *action, context,
      RefusalOf(context.LastRef(), "perception_camera_unavailable", {{"component_id", Text("bin_camera")}}));
  ASSERT_TRUE(waiting.not_started());
  ASSERT_TRUE(waiting.failure().has_value());
  EXPECT_EQ(waiting.failure()->code(), "perception_camera_unavailable");
  EXPECT_FALSE(std::holds_alternative<CanonicalValue>(rig.store->Read("observation")));
}

// Contract §5.11: ended early, the observe gets `cancel`; before the commit
// the host answers `interrupted`; after it, the real result is recorded.
TEST(ObservePartsNode, EndedEarlyItIsCancelledAndRecordsWhatTheHostAnswers) {
  {
    Rig rig({Key("observation", "string")});
    auto action = rig.Make("perception.observe_parts", {{"target", Camera()}, {"outcome_key", Text("observation")}});
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const RequestRef observe = context.LastRef();
    ASSERT_FALSE(action->End(context).ended());
    EXPECT_EQ(context.Last().command, "cancel");
    EXPECT_EQ(context.Last().element, CameraElement());
    const LeafStep interrupted =
        JudgeAct(*action, context, CompleteResultOf(context, observe, {{"outcome", Text("interrupted")}}));
    EXPECT_TRUE(interrupted.interrupted());
    EXPECT_FALSE(std::holds_alternative<CanonicalValue>(rig.store->Read("observation")));
  }
  {
    Rig rig({Key("observation", "string")});
    auto action = rig.Make("perception.observe_parts", {{"target", Camera()}, {"outcome_key", Text("observation")}});
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const RequestRef observe = context.LastRef();
    ASSERT_FALSE(action->End(context).ended());
    const LeafStep real = JudgeAct(*action, context, CompleteResultOf(context, observe, Observed("observed", 2, 5)));
    EXPECT_TRUE(real.succeeded());
    EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("observation")), Text("observed"));
  }
}

TEST(ObservePartsNode, AMalformedAnswerIsTheOwnersInvalidResult) {
  for (const Object &answer : {Observed("observed", 0, 1), Observed("empty", 1, 1), Observed("interrupted", 0, 1),
                               Observed("observed", 1, 0)}) {
    Rig rig({Key("observation", "string")});
    auto action = rig.Make("perception.observe_parts", {{"target", Camera()}, {"outcome_key", Text("observation")}});
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const LeafStep failed = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), answer));
    ASSERT_TRUE(failed.failed());
    EXPECT_EQ(failed.failure()->code(), "owner_result_invalid");
    EXPECT_FALSE(std::holds_alternative<CanonicalValue>(rig.store->Read("observation")));
  }
}

TEST(SelectNextPartNode, ThePartsObjectPoseClassAndScoreAreWrittenInOneStep) {
  Rig rig({Key("part", "scene_resource"), Key("part_pose", "stored_pose"), Key("part_class", "string"),
           Key("part_score", "float64")});
  auto action = rig.Make("perception.select_next_part", {{"target", Camera()},
                                                         {"part_key", Text("part")},
                                                         {"part_pose_key", Text("part_pose")},
                                                         {"part_class_key", Text("part_class")},
                                                         {"part_score_key", Text("part_score")}});
  ASSERT_TRUE(NodeActionFactory::ClassOf("perception.select_next_part") == E4Class::kCompletesByItself);
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_EQ(context.Last().command, "select_part");
  EXPECT_TRUE(context.Last().members.empty());
  const auto pose = Pose(0.4);
  ASSERT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), Selected("bin_camera.part.2.1", pose)))
                  .succeeded());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("part")), Text("bin_camera.part.2.1"));
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("part_pose")), pose);
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("part_class")), Text("bracket"));
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("part_score")), Num(0.91));
}

TEST(SelectNextPartNode, OmittedOptionalKeysAreNotWrittenAndNoPartIsItsTypedFailure) {
  Rig rig({Key("part", "scene_resource"), Key("part_pose", "stored_pose")});
  auto action = rig.Make("perception.select_next_part",
                         {{"target", Camera()}, {"part_key", Text("part")}, {"part_pose_key", Text("part_pose")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_TRUE(
      JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), Selected("bin_camera.part.2.0", Pose(), 0.5)))
          .succeeded());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("part")), Text("bin_camera.part.2.0"));

  auto again = rig.Again();
  auto next = rig.Context();
  ASSERT_TRUE(again->Enter(next).running());
  const LeafStep none =
      JudgeAct(*again, next, RefusalOf(next.LastRef(), "no_part_pickable", {}, ErrorReason::all_parts_tried));
  ASSERT_TRUE(none.failed());
  EXPECT_EQ(none.failure()->code(), "no_part_pickable");
  EXPECT_TRUE(none.failure()->has_reason(ErrorReason::all_parts_tried));
  // The earlier selection stays (nothing written at a failure).
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("part")), Text("bin_camera.part.2.0"));
}

TEST(SelectNextPartNode, APartPoseOutsideTheCellFrameIsTheOwnersInvalidResult) {
  Rig rig({Key("part", "scene_resource"), Key("part_pose", "stored_pose")});
  auto action = rig.Make("perception.select_next_part",
                         {{"target", Camera()}, {"part_key", Text("part")}, {"part_pose_key", Text("part_pose")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  auto pose = Pose().as_object();
  for (auto &[key, value] : pose)
    if (key == "frame_ref")
      value = Obj({{"kind", Text("target_frame")},
                   {"frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("robot_base")}})}});
  const LeafStep step =
      JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), Selected("bin_camera.part.2.0", Obj(pose))));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "owner_result_invalid");
}

// Class C: ended after it was sent, it waits for its real result.
TEST(SelectNextPartNode, EndedAfterItWasSentItWaitsForItsRealResult) {
  Rig rig({Key("part", "scene_resource"), Key("part_pose", "stored_pose")});
  auto action = rig.Make("perception.select_next_part",
                         {{"target", Camera()}, {"part_key", Text("part")}, {"part_pose_key", Text("part_pose")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef select = context.LastRef();
  ASSERT_FALSE(action->End(context).ended());
  EXPECT_EQ(context.sent.size(), 1U);  // no cancel
  EXPECT_TRUE(
      JudgeAct(*action, context, CompleteResultOf(context, select, Selected("bin_camera.part.2.0", Pose(), 0.5))).succeeded());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("part")), Text("bin_camera.part.2.0"));
}

// OD-466 (5): Mark part failed sends the part and no reason. The part is
// Select next part's result: an object the perception created at runtime
// (OD-650 (1)).
TEST(MarkPartFailedNode, ThePartFromItsKeyIsSentWithoutAReason) {
  Rig rig({Key("part", "scene_resource")});
  WriteNodeResult(*rig.store, "part", Text("bin_camera.part.2.0"), "select_next_part");
  auto action = rig.Make("perception.mark_part_failed", {{"target", Camera()}, {"part_key", Text("part")}});
  ASSERT_TRUE(NodeActionFactory::ClassOf("perception.mark_part_failed") == E4Class::kCompletesByItself);
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_EQ(context.Last().command, "mark_part");
  EXPECT_EQ(context.Last().element, CameraElement());
  EXPECT_EQ(context.Last().members, (Object{{"part_key", Text("bin_camera.part.2.0")}}));
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {})).succeeded());
}

// OD-650 (1), C2 (maintainer, round 7): a restored value is checked as
// authored. A found part's id a run left in a persistent key is not a
// declared Scene resource: at the next run start it is dropped with the
// typed persistent_key_value_invalid notice and the key starts empty (no
// initial), so Mark part failed never sends a part from an earlier run.
// A part not in the latest observation within a run is
// APartNotInTheLatestObservationIsItsTypedFailure.
TEST(MarkPartFailedNode, ARestoredFoundPartIdIsDroppedAtRunStartWithItsNotice) {
  MemoryPersistent register_values;
  auto store = OpenStore(Program({Persistent("part", "scene_resource")}), nullptr, nullptr, &register_values,
                         {{"part", Text("bin_camera.part.1.4")}});
  ASSERT_NE(store, nullptr);
  EXPECT_EQ(register_values.dropped, (std::vector<std::pair<std::string, std::string>>{{"part", "value_invalid"}}));
  EXPECT_EQ(register_values.dropped_codes, (std::vector<std::string>{"persistent_key_value_invalid"}));
  EXPECT_TRUE(std::holds_alternative<ReadFailure>(store->Read("part")));
}

TEST(MarkPartFailedNode, APartNotInTheLatestObservationIsItsTypedFailure) {
  Rig rig({Key("part", "scene_resource")});
  WriteNodeResult(*rig.store, "part", Text("bin_camera.part.1.4"), "select_next_part");
  auto action = rig.Make("perception.mark_part_failed", {{"target", Camera()}, {"part_key", Text("part")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = JudgeAct(
      *action, context, RefusalOf(context.LastRef(), "part_not_listed", {{"part_key", Text("bin_camera.part.1.4")}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "part_not_listed");
}

}  // namespace
}  // namespace manyforge::program_engine::test
