// DX-4299 / DX-4303 regression tests for BC-1, BC-3, and BC-5 written against
// the real Execution Host (`execution_host_surface.cpp`,
// `execution_host_responses.cpp`) and Manager (`manager_daemon.cpp`) shapes.

#include "node_action_test_support.hpp"
#include "typed_values_support.hpp"
#include "real_producer_fixtures.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_deployment/program_value_path.hpp>

namespace manyforge::program_engine::test {
namespace {

namespace codes = core::error_codes;

CanonicalValue SignalRef() {
  return Obj({{"component_id", Text("plc")}, {"signal_name", Text("do1")}});
}

CanonicalValue CellFrameRef() { return Obj({{"kind", Text("cell_frame")}}); }

// OD-470 (x): a v5 target frame (0.3.1's frame rules refuse the
// `component_frame` kind this fixture had when the pose is written).
CanonicalValue BaseFrameRef() {
  return Obj({{"kind", Text("target_frame")},
              {"frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base_link")}})}});
}

CanonicalValue ProjectionRevisionValue() {
  return Obj({{"retained_bundle_id", Text("bundle-1")},
              {"graph_revision", Text("graph-1")},
              {"scene_revision",
               Obj({{"content_hash", Text("scene-1")}, {"revision_id", Int(1)}, {"scene_id", Text("cell")}})}});
}

/// A real producer's frame `name` (l1): its `value` member.
CanonicalValue::Object FixtureValue(const std::string_view name) {
  return Member(test_fixtures::LoadFixtureValue("l1", name).as_object(), "value").as_object();
}

CanonicalValue::Object SelectionAccepted(const std::optional<std::int64_t> hold_revision,
                                         CanonicalValue::Array selected_indices) {
  auto value = FixtureValue("stop_program_selection_accepted");
  test_fixtures::ReplaceFixtureMember(value, "hold_revision",
                                      hold_revision ? Int(*hold_revision) : CanonicalValue());
  test_fixtures::ReplaceFixtureMember(value, "selected_node_indices", Arr(std::move(selected_indices)));
  return value;
}

CanonicalValue::Object RunScopeFact(const std::int64_t hold_revision,
                                    CanonicalValue::Array stopping_indices,
                                    CanonicalValue::Array faulted_indices) {
  auto value = FixtureValue("run_scope_pending");
  auto scope = Member(value, "scope").as_object();
  test_fixtures::ReplaceFixtureMember(scope, "hold_revision", Int(hold_revision));
  test_fixtures::ReplaceFixtureMember(scope, "stopping_node_indices", Arr(std::move(stopping_indices)));
  test_fixtures::ReplaceFixtureMember(scope, "faulted_node_indices", Arr(std::move(faulted_indices)));
  test_fixtures::ReplaceFixtureMember(value, "scope", Obj(std::move(scope)));
  return value;
}

HeldEvent RunScopeEvent(const std::int64_t run_id, const std::int64_t hold_revision,
                        CanonicalValue::Array stopping_indices,
                        CanonicalValue::Array faulted_indices) {
  return CompleteFactFrameOf(LinkId::kExecutionHost, "run_scope", {{"program_run_id", Int(run_id)}},
                     RunScopeFact(hold_revision, std::move(stopping_indices), std::move(faulted_indices)));
}

/// Keeps F3 of run 7 as the engine keeps an arriving one.
void KeepRunScope(FakeContext &context, CanonicalValue::Object value) {
  context.Keep(RunScopeFactKey(7U), "run_scope", {{"program_run_id", Int(7)}},
               CompletedFactValue(LinkId::kExecutionHost, "run_scope", std::move(value)));
}

/// The host's frame transform observation for the query `request` sent: it
/// echoes the query and carries the transformed pose `value`.
[[nodiscard]] CanonicalValue::Object TransformObserved(const SentRequest &request, CanonicalValue value) {
  CanonicalValue::Object observation;
  for (const auto &[name, member] : Member(request.members, "query").as_object())
    observation.emplace_back(name, name == "schema_version" ? Text("manyforge.target_observation.v3") : member);
  observation.emplace_back("value", std::move(value));
  return {{"target_observation", CanonicalValue(std::move(observation))}};
}

// =========================================================================
// BC-1: io.set_output accepts ONLY `SetIoOutputResponse`'s `result` envelope.
// =========================================================================
// OD-499 (63) R5: the unwrapped top-level outcome case deleted: the strict
// reader refuses that shape at decode (OD-493/C7).

TEST(Dx4299SetOutput, UnwrapsRealHostResultEnvelopeOnSuccess) {
  Rig rig;
  auto action = rig.Make("io.set_output", {{"signal", SignalRef()}, {"value", Flag(true)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "set_io_output");

  const LeafStep done = JudgeAct(*action,
      context, CompleteResultOf(context, context.LastRef(), {{"result", Obj({{"outcome", Text("succeeded")}})}}));
  EXPECT_TRUE(done.succeeded());
}

TEST(Dx4299SetOutput, UnwrapsRealHostResultEnvelopeOnFailure) {
  Rig rig;
  auto action = rig.Make("io.set_output", {{"signal", SignalRef()}, {"value", Flag(false)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());

  const LeafStep failed = JudgeAct(*action,
      context,
      CompleteResultOf(context, context.LastRef(),
               {{"result", Obj({{"outcome", Text("failed")},
                                {"error", Obj({{"code", Text("io_device_write_failed")},
                                               {"details", Obj({})}})}})}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "io_device_write_failed");
}

// =========================================================================
// BC-3: scene.get_object_pose matches Manager `scene_pose_query` and
// `FramedObjectPoseQuery` (`executable_node_resolver.py:399-440`).
// =========================================================================

TEST(Dx4299SceneGetObjectPose, FailsTypedWhenSceneRevisionNotYetPushed) {
  Rig rig({Key("part_pose", "stored_pose")});
  auto action = rig.Make("scene.get_object_pose",
                         {{"scene_resource_id", Text("table")}, {"output_key", Text("part_pose")}},
                         "read_table");
  auto context = rig.Context("read_table");
  const LeafStep step = action->Enter(context);
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), codes::kSceneProgramRequestFailed);
  EXPECT_TRUE(context.sent.empty());
}

TEST(Dx4299SceneGetObjectPose, SendsExactManagerScenePoseQueryAndParsesRealScenePoseResponse) {
  Rig rig({Key("part_pose", "stored_pose")});
  auto action = rig.Make("scene.get_object_pose",
                         {{"scene_resource_id", Text("table")},
                          {"frame", CellFrameRef()},
                          {"output_key", Text("part_pose")}},
                         "read_table");
  auto context = rig.Context("read_table");
  context.Keep(SceneRevisionFactKey(), "scene_revision", {},
               {{"attachments", Arr({})}, {"projection_revision", ProjectionRevisionValue()}, {"scene_revision_id", Int(1)}},
               LinkId::kManager);

  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.LastRef().link, LinkId::kManager);
  EXPECT_EQ(context.Last().command, "scene_pose_query");
  ASSERT_EQ(context.Last().members.size(), 2U);
  EXPECT_EQ(Member(context.Last().members, "expected_projection_revision"), ProjectionRevisionValue());
  EXPECT_EQ(Member(context.Last().members, "scene_resource_ids"), Arr({Text("table")}));

  const CanonicalValue::Object reply{
      {"poses", Arr({Obj({{"pose_in_cell",
                           Obj({{"orientation_xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})},
                                {"position_m", Obj({{"x", Num(0.4)}, {"y", Num(0.1)}, {"z", Num(0.2)}})}})},
                          {"scene_resource_id", Text("table")}})})},
      {"projection_revision", ProjectionRevisionValue()}};
  // `scene_scene_pose_query` is its own L2Result arm (l2.fbs:1533).
  ASSERT_TRUE(JudgeAct(*action, context,
                       CompleteResultFrame(LinkId::kManager, context.LastRef().request_id, "scene_scene_pose_query", reply))
                  .succeeded());

  const CanonicalValue expected_pose = Obj(
      {{"frame_ref", CellFrameRef()},
       {"position_m", Arr({Num(0.4), Num(0.1), Num(0.2)})},
       {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}});
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("part_pose")), expected_pose);
}

TEST(Dx4299SceneGetObjectPose, NonCellFrameUsesHostFramesTransformNotManagerScenePoseQuery) {
  Rig rig({Key("part_pose", "stored_pose")});
  auto action = rig.Make("scene.get_object_pose",
                         {{"scene_resource_id", Text("table")},
                          {"frame", BaseFrameRef()},
                          {"output_key", Text("part_pose")}},
                         "read_table");
  auto context = rig.Context("read_table");

  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.LastRef().link, LinkId::kExecutionHost);
  EXPECT_EQ(Member(context.Last().element, "kind"), Text("frames"));
  EXPECT_EQ(context.Last().command, "query_target");
  const auto &query = Member(context.Last().members, "query").as_object();
  EXPECT_EQ(Member(query, "kind"), Text("frame_transform"));
  // The frames as the query names them (the resolved MotionReference).
  EXPECT_EQ(Member(query, "source_frame"),
            Obj({{"type", Text("scene_resource")}, {"scene_resource_id", Text("table")}}));
  EXPECT_EQ(Member(query, "target_frame"),
            Obj({{"type", Text("component_frame")},
                 {"frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base_link")}})}}));

  const CanonicalValue::Object reply = TransformObserved(
      context.Last(), Obj({{"position_m", Obj({{"x_m", Num(0.0)}, {"y_m", Num(1.0)}, {"z_m", Num(0.5)}})},
                           {"orientation", Obj({{"x", Num(0.0)}, {"y", Num(0.0)}, {"z", Num(0.0)}, {"w", Num(1.0)}})}}));
  ASSERT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), reply)).succeeded());

  const CanonicalValue expected_pose = Obj(
      {{"frame_ref", BaseFrameRef()},
       {"position_m", Arr({Num(0.0), Num(1.0), Num(0.5)})},
       {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}});
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("part_pose")), expected_pose);
}

// =========================================================================
// BC-5: motion.stop_groups decides from F3 `run_scope` (`nodes/operator.py:240-258`).
// =========================================================================

TEST(Dx4299MotionStopGroups, WaitsForF3HoldRevisionAndStoppingThenSucceeds) {
  Rig rig;
  auto action = rig.Make("motion.stop_groups", {{"groups", Arr({Text("arm")})}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef stop = context.LastRef();

  // Accepted at hold_revision 3 for selected node index 2.
  EXPECT_TRUE(JudgeAct(*action, context, CompleteAcceptedOf(context, stop, SelectionAccepted(3, {Int(2)}))).running());
  // StopEnd result arrives before F3 reaches hold_revision 3: keeps waiting on F3.
  KeepRunScope(context, RunScopeFact(2, {}, {}));
  const LeafStep after_result = JudgeAct(*action, context, CompleteResultOf(context, stop, {{"contained", Flag(true)}}));
  ASSERT_TRUE(after_result.running());
  ASSERT_TRUE(after_result.wait().has_value());

  // F3 reaches hold_revision 3, but selected node 2 is still stopping: keeps waiting.
  EXPECT_TRUE(JudgeAct(*action, context, RunScopeEvent(7, 3, {Int(2)}, {})).running());

  // F3 clears stopping for node 2 (no faulted selected nodes): succeeds.
  EXPECT_TRUE(JudgeAct(*action, context, RunScopeEvent(7, 4, {}, {})).succeeded());
}

TEST(Dx4299MotionStopGroups, FailsWhenSelectedNodeInF3FaultedNodeIndices) {
  Rig rig;
  auto action = rig.Make("motion.stop_groups", {{"groups", Arr({Text("arm")})}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef stop = context.LastRef();

  EXPECT_TRUE(JudgeAct(*action, context, CompleteAcceptedOf(context, stop, SelectionAccepted(5, {Int(1), Int(2)}))).running());
  KeepRunScope(context, RunScopeFact(5, {}, {Int(2)}));
  const LeafStep failed = JudgeAct(*action, context, CompleteResultOf(context, stop, {{"contained", Flag(false)}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), codes::kMotionGroupStopFailed);
}

TEST(Dx4299MotionStopGroups, SucceedsImmediatelyOnNoActiveMotionWhenF3AlreadyAtAcceptedRevision) {
  Rig rig;
  auto action = rig.Make("motion.stop_groups", {{"groups", Arr({Text("arm")})}});
  auto context = rig.Context();
  KeepRunScope(context, RunScopeFact(0, {}, {}));
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef stop = context.LastRef();

  // No active motions stopped. The acceptance is the selection's `accepted`
  // frame (L1Accepted run_stop_program_selection: RunStopProgramSelectionAccepted);
  // the result (StopResult) has no `accepted` member (R5). F3 is already at
  // the accepted revision, so the result succeeds at once. Zero is a
  // valid revision and differs from an absent run scope.
  EXPECT_TRUE(JudgeAct(*action, context, CompleteAcceptedOf(context, stop, SelectionAccepted(0, {Int(1)}))).running());
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, stop)).succeeded());
}

TEST(Dx4299MotionStopGroups, MissingHoldRevisionRemainsASelectionFailure) {
  Rig rig;
  auto action = rig.Make("motion.stop_groups", {{"groups", Arr({Text("arm")})}});
  auto context = rig.Context();
  KeepRunScope(context, RunScopeFact(0, {}, {}));
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef stop = context.LastRef();
  EXPECT_TRUE(JudgeAct(*action, context,
                      CompleteAcceptedOf(context, stop, SelectionAccepted(std::nullopt, {}))).running());
  const auto ended = JudgeAct(*action, context, CompleteResultOf(context, stop));
  ASSERT_TRUE(ended.failed());
  EXPECT_EQ(ended.failure()->code(), codes::kOwnerRequestFailed);
  EXPECT_EQ(ended.failure()->reason(), std::optional<ErrorReason>(ErrorReason::stop_selection_hold_revision_missing));
}

// =========================================================================
// OD-608: scene.check_object asks the Scene owner for one object with one
// `scene_owner_read` (manager_daemon.cpp SelectSceneResources) and succeeds
// when the answered state is one the author chose.
// =========================================================================

CanonicalValue Placed(const std::string &id) {
  return Obj({{"scene_resource_id", Text(id)},
              {"collision_shapes",
               Arr({Obj({{"type", Text("box")},
                         {"box_dimensions_m", Obj({{"x_m", Num(0.1)}, {"y_m", Num(0.1)}, {"z_m", Num(0.1)}})}})})},
              {"placement", Obj({{"kind", Text("cell_fixed")},
                                 {"cell_id", Text("cell")},
                                 {"pose_in_cell",
                                  Obj({{"position_m", Obj({{"x_m", Num(0.0)}, {"y_m", Num(0.0)}, {"z_m", Num(0.0)}})},
                                       {"orientation", Obj({{"x", Num(0.0)}, {"y", Num(0.0)}, {"z", Num(0.0)},
                                                            {"w", Num(1.0)}})}})}})}});
}

CanonicalValue Carried(const std::string &id) {
  return Obj({{"scene_resource_id", Text(id)},
              {"collision_shapes", Arr({})},
              {"placement", Obj({{"kind", Text("carried")},
                                 {"carried_object_attachment_id", Text("carried-object:1")},
                                 {"carried_object_attachment_revision", Text("1")}})}});
}

CanonicalValue AttachmentOf(const std::string &id, const std::string &component, const std::string &target) {
  return Obj({{"carried_object_attachment_id", Text("carried-object:1")},
              {"carried_object_attachment_revision", Text("1")},
              {"carrier_frame_ref", Obj({{"kind", Text("component_frame")}, {"controllable_component_id", Text(component)},
                                         {"frame_role_id", Text("tcp")}, {"model_instance_id", Text("tool-model")}})},
              {"command_target_id", Text(target)},
              {"controllable_component_id", Text(component)},
              {"pose_in_carrier_frame",
               Obj({{"position_m", Obj({{"x_m", Num(0.0)}, {"y_m", Num(0.0)}, {"z_m", Num(0.0)}})},
                    {"orientation", Obj({{"x", Num(0.0)}, {"y", Num(0.0)}, {"z", Num(0.0)}, {"w", Num(1.0)}})}})},
              {"scene_resource_id", Text(id)},
              {"touch_body_roles", Arr({})}});
}

/// `scene_owner_read`'s answer limited to the named objects.
CanonicalValue::Object OwnerRead(CanonicalValue::Array objects, CanonicalValue::Array attachments = {}) {
  return {{"projection_revision", ProjectionRevisionValue()},
          {"logical_scene",
           Obj({{"cell_id", Text("cell")},
                {"objects", Arr(std::move(objects))},
                {"carried_object_attachments", Arr(std::move(attachments))},
                {"configured_collision_policy",
                 Obj({{"allowed_touch_link_pairs", Arr({})}, {"policy_id", Text("policy")},
                      {"require_full_diagnostics", CanonicalValue(false)},
                      {"revision", Obj({{"content_hash", Text("sha256:policy")}, {"revision_id", Int(1)}})},
                      {"static_body_ids", Arr({})}})},
                {"policy_epoch", Int(1)},
                {"revision", Obj({{"content_hash", Text("scene-1")}, {"revision_id", Int(1)}, {"scene_id", Text("cell")}})},
                {"topology_epoch", Int(1)},
                {"transaction_sequence", Int(1)}})}};
}

CanonicalValue States(std::initializer_list<const char *> states) {
  CanonicalValue::Array out;
  for (const char *state : states)
    out.push_back(Text(state));
  return Arr(std::move(out));
}

std::string TextOf(const flatbuffers::String *text) { return text != nullptr ? text->str() : std::string(); }

/// The `scene_object_not_matched` details of `step`: object, state, carrier.
void ExpectNotMatched(const LeafStep &step, const std::string &state, const std::string &component = {},
                      const std::string &target = {}) {
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), codes::kSceneObjectNotMatched);
  EXPECT_EQ(step.failure()->reason(), std::nullopt);
  const auto *details = step.failure()->error().details_as_scene_object();
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(TextOf(details->scene_resource_id()), "part");
  EXPECT_EQ(TextOf(details->state()), state);
  EXPECT_EQ(TextOf(details->component_id()), component);
  EXPECT_EQ(TextOf(details->command_target_id()), target);
}

/// One check of `part` answered with `answer`: the step it ends with.
LeafStep CheckPart(CanonicalValue::Object parameters, CanonicalValue::Object answer) {
  Rig rig;
  parameters.emplace_back("scene_resource_id", Text("part"));
  auto action = rig.Make("scene.check_object", std::move(parameters), "check_part");
  auto context = rig.Context("check_part");
  EXPECT_TRUE(action->Enter(context).running());
  EXPECT_EQ(context.sent.size(), 1U);
  return JudgeAct(*action, context,
                  CompleteResultFrame(LinkId::kManager, context.LastRef().request_id, "scene_scene_owner_read",
                                      std::move(answer)));
}

TEST(SceneCheckObject, SendsOneOwnerReadOfTheOneObjectWithoutAPushedRevision) {
  Rig rig;
  auto action = rig.Make("scene.check_object",
                         {{"scene_resource_id", Text("part")}, {"succeed_when", States({"absent"})}}, "check_part");
  auto context = rig.Context("check_part");
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.LastRef().link, LinkId::kManager);
  EXPECT_EQ(context.Last().command, "scene_owner_read");
  EXPECT_EQ(context.Last().members, (CanonicalValue::Object{{"scene_resource_ids", Arr({Text("part")})}}));
  EXPECT_TRUE(JudgeAct(*action, context,
                       CompleteResultFrame(LinkId::kManager, context.LastRef().request_id, "scene_scene_owner_read",
                                           OwnerRead({})))
                  .succeeded());
}

TEST(SceneCheckObject, SucceedsOnlyInAChosenState) {
  EXPECT_TRUE(CheckPart({{"succeed_when", States({"absent", "carried"})}}, OwnerRead({})).succeeded());
  EXPECT_TRUE(CheckPart({{"succeed_when", States({"free"})}}, OwnerRead({Placed("part")})).succeeded());
  EXPECT_TRUE(CheckPart({{"succeed_when", States({"carried"})}},
                        OwnerRead({Carried("part")}, {AttachmentOf("part", "tool", "gripper")}))
                  .succeeded());

  ExpectNotMatched(CheckPart({{"succeed_when", States({"absent", "carried"})}}, OwnerRead({Placed("part")})), "free");
  ExpectNotMatched(CheckPart({{"succeed_when", States({"free", "carried"})}}, OwnerRead({})), "absent");
  ExpectNotMatched(CheckPart({{"succeed_when", States({"absent", "free"})}},
                             OwnerRead({Carried("part")}, {AttachmentOf("part", "tool", "gripper")})),
                   "carried", "tool", "gripper");
}

TEST(SceneCheckObject, CarriedCountsOnlyForTheAuthoredCarrier) {
  const CanonicalValue gripper = Obj({{"component_id", Text("tool")}, {"command_target_id", Text("gripper")}});
  EXPECT_TRUE(CheckPart({{"succeed_when", States({"carried"})}, {"target", gripper}},
                        OwnerRead({Carried("part")}, {AttachmentOf("part", "tool", "gripper")}))
                  .succeeded());
  // Carried by another tool: the details name the carrier found.
  ExpectNotMatched(CheckPart({{"succeed_when", States({"carried"})}, {"target", gripper}},
                             OwnerRead({Carried("part")}, {AttachmentOf("part", "other_tool", "gripper")})),
                   "carried", "other_tool", "gripper");
  // The carrier never changes the other states.
  EXPECT_TRUE(CheckPart({{"succeed_when", States({"absent", "carried"})}, {"target", gripper}}, OwnerRead({}))
                  .succeeded());
}

TEST(SceneCheckObject, ARefusedReadFailsWithTheManagersTypedError) {
  Rig rig;
  auto action = rig.Make("scene.check_object",
                         {{"scene_resource_id", Text("part")}, {"succeed_when", States({"absent"})}}, "check_part");
  auto context = rig.Context("check_part");
  ASSERT_TRUE(action->Enter(context).running());
  // A closed projection gate is never read as "absent".
  const LeafStep refused =
      JudgeAct(*action, context,
               RefusalFrame(LinkId::kManager, context.LastRef().request_id, "manager_command_rejected", {},
                            std::nullopt, "manager"));
  ASSERT_TRUE(refused.failed());
  EXPECT_EQ(refused.failure()->code(), "manager_command_rejected");
}

TEST(SceneCheckObject, AnAnswerForAnotherObjectIsADefectNotAState) {
  const LeafStep other = CheckPart({{"succeed_when", States({"free"})}}, OwnerRead({Placed("bin")}));
  ASSERT_TRUE(other.failed());
  EXPECT_EQ(other.failure()->code(), codes::kSceneProgramRequestFailed);
  EXPECT_EQ(other.failure()->reason(), std::optional<ErrorReason>(ErrorReason::scene_other_resource_named));
}

TEST(SceneCheckObject, TheObjectMayComeFromAKey) {
  const auto kind = link::NodeParameters::scene_check_object;
  SourcedParameter source;
  source.path = "scene_resource_id";
  source.target = CompileValuePath(kind, deployment::parse_value_path("scene_resource_id")).value();
  source.parameter = ParameterIndex(kind, "scene_resource_id").value();
  source.kind = SourceKind::kBlackboardKey;
  source.reference = "picked";
  source.value_type = link::ProgramValueType::string_;
  Rig rig({Key("picked", "string", KeyAccess::kReadWrite, Text("part_7"))});
  auto action = rig.Make("scene.check_object", {{"succeed_when", States({"free"})}}, "check_picked", {source});
  auto context = rig.Context("check_picked");
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_EQ(context.Last().members, (CanonicalValue::Object{{"scene_resource_ids", Arr({Text("part_7")})}}));
  EXPECT_TRUE(JudgeAct(*action, context,
                       CompleteResultFrame(LinkId::kManager, context.LastRef().request_id, "scene_scene_owner_read",
                                           OwnerRead({Placed("part_7")})))
                  .succeeded());
}

}  // namespace
}  // namespace manyforge::program_engine::test
