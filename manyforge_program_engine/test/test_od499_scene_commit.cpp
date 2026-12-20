// OD-499 (47): the scene owner answers a failed commit as the commit's typed
// result (SceneSceneCommitResult: its `error` and typed `projection_status`);
// the scene node reads the status from it. A refusal (the Manager answered
// without the owner's outcome) carries no status: an unknown outcome.

#include "node_action_test_support.hpp"

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

Object Projection() {
  return {{"retained_bundle_id", Text("bundle")},
          {"graph_revision", Text("graph")},
          {"scene_revision", Obj({{"scene_id", Text("scene")}, {"revision_id", IntegerValue(1)},
                                  {"content_hash", Text("sha256:scene")}})}};
}

Object CellValue() {
  return {{"admission_generation", IntegerValue(41)},
          {"authoring_allowed", CanonicalValue(true)},
          {"cell_latch", Obj({{"causes", Arr({})}, {"latched", CanonicalValue(false)}})},
          {"component_states", Arr({})},
          {"execution_blocks", Arr({})},
          // OD-510 (6): the targets reply's publication, with the host's capacities.
          {"publication_generation", IntegerValue(1)},
          {"capacities", CellCapacities()},
          // OD-650 round 4: no rule catalog installed.
          {"rule_catalog", CanonicalValue()},
          {"rule_holds", Arr({})},
          {"runtime_faults", Obj({{"operation_journal_write_fault", CanonicalValue()},
                                  {"program_runner_loss", CanonicalValue()},
                                  {"kernel_internal_fault", CanonicalValue()}})}};
}

void SceneFacts(FakeContext &context) {
  context.Keep(SceneRevisionFactKey(), "scene_revision", {},
               {{"attachments", Arr({})}, {"projection_revision", Obj(Projection())},
                {"scene_revision_id", IntegerValue(1)}},
               LinkId::kManager);
  context.Keep(CellFactKey(), "cell", {}, CellValue());
}

/// The owner's failed commit of `ref`: `code` with the `reason` the owner gives, `details` and `status`.
HeldEvent FailedCommit(const RequestRef ref, const std::string &code, Object details, const std::string &status,
                       const std::optional<ErrorReason> reason = std::nullopt) {
  CanonicalValue::Object error{{"code", Text(code)}, {"details", Obj(WithNullableArmMembers(code, std::move(details)))},
                               {"producer", Text("manager")}};
  if (reason.has_value())
    error.emplace_back("reason", Text(std::string(link::EnumNameErrorReason(*reason))));
  return ResultOf(ref, "scene_scene_commit",
                  {{"committed_projection_revision", CanonicalValue()},
                   {"error", Obj(std::move(error))},
                   {"projection_status", Text(status)},
                   {"replay_status", Text("accepted_new")},
                   {"request_key", Text("key")},
                   {"transaction_sequence", CanonicalValue()},
                   {"update_status", CanonicalValue()}});
}

struct Remove {
  Remove() : action(rig.Make("scene.remove_object", {{"scene_resource_id", Text("graspable")}}, "remove")),
             context(rig.Context("remove")) {
    SceneFacts(context);
    const LeafStep entered = action->Enter(context);
    EXPECT_TRUE(entered.running());
  }
  Rig rig;
  std::unique_ptr<LeafAction> action;
  FakeContext context;
};

TEST(Od499SceneCommit, ANoEffectFailedCommitKeepsTheOwnersTypedError) {
  for (const std::string status : {"not_attempted", "rejected_rollback_proven"}) {
    SCOPED_TRACE(status);
    Remove node;
    const LeafStep step =
        JudgeAct(*node.action, node.context,
                 FailedCommit(node.context.LastRef(), "manager_command_unavailable", {}, status,
                              ErrorReason::limit_expired));
    ASSERT_TRUE(step.failed());
    EXPECT_EQ(step.failure()->code(), "manager_command_unavailable");
    EXPECT_EQ(step.failure()->reason(), std::optional<ErrorReason>(ErrorReason::limit_expired));
    EXPECT_EQ(node.context.sent.size(), 1U);
  }
}

TEST(Od499SceneCommit, AnUncertainFailedCommitIsAnUnknownOutcome) {
  Remove node;
  const LeafStep step = JudgeAct(*node.action, node.context,
                                 FailedCommit(node.context.LastRef(), "scene_projection_failed", {},
                                              "failed_projection_uncertain"));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "scene_program_request_failed");
  EXPECT_EQ(step.failure()->reason(), std::optional<ErrorReason>(ErrorReason::outcome_unconfirmed));
  const auto *details = step.failure()->error().details_as_scene_object();
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(details->outcome(), std::optional<link::ErrorDetailsApplyOutcome>(link::ErrorDetailsApplyOutcome::unknown));
  // The owner's own error, whole, as the cause.
  ASSERT_NE(step.failure()->cause(), nullptr);
  EXPECT_EQ(step.failure()->cause()->code()->string_view(), "scene_projection_failed");
}

TEST(Od499SceneCommit, ARefusedCommitHasNoProvenOutcome) {
  Remove node;
  const LeafStep step =
      JudgeAct(*node.action, node.context,
               RefusalFrame(LinkId::kManager, node.context.LastRef().request_id, "manager_command_rejected", {},
                            std::nullopt, "manager"));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "scene_program_request_failed");
}

TEST(Od499SceneCommit, AFailedCommitHeldBeforeAdmissionIsNotStarted) {
  Remove node;
  const LeafStep step = JudgeAct(*node.action, node.context,
                                 FailedCommit(node.context.LastRef(), "program_node_stop_fence_active",
                                              {{"hold_revision", IntegerValue(1)}}, "not_attempted"));
  ASSERT_TRUE(step.not_started());
  ASSERT_TRUE(step.failure().has_value());
  EXPECT_EQ(step.failure()->code(), "program_node_stop_fence_active");
  const auto *details = step.failure()->error().details_as_preemption();
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(details->hold_revision(), std::optional<std::int64_t>(1));
}

TEST(Od499SceneCommit, ASuccessfulCommitStillSucceeds) {
  Remove node;
  const LeafStep step =
      JudgeAct(*node.action, node.context,
               ResultOf(node.context.LastRef(), "scene_scene_commit",
                        {{"committed_projection_revision", Obj(Projection())},
                         {"error", CanonicalValue()},
                         {"projection_status", Text("committed")},
                         {"replay_status", Text("accepted_new")},
                         {"request_key", Text("key")},
                         {"transaction_sequence", IntegerValue(2)},
                         {"update_status", Text("geometry_changed")}}));
  EXPECT_TRUE(step.succeeded());
}

}  // namespace
}  // namespace manyforge::program_engine::test
