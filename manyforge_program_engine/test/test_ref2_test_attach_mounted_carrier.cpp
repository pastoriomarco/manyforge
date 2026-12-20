// S2.8 reference port: manyforge_behavior/tests/test_attach_mounted_carrier.py
// (OD-372). An arm target attaches to a frame of a component mounted on it.
// The attach node runs against the real Program Binding view
// (ProgramBindingView::Read, run_starter.cpp): frames, collision bodies and
// the target's own frames decide the carrier. The rig's PermissiveBinding is
// used only by the own-frame case, which the view answers the same way.

#include "node_action_test_support.hpp"
#include "typed_values_support.hpp"

#include "manyforge_program_engine/run_starter.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] std::string Digest() { return "sha256:" + std::string(64U, '0'); }

[[nodiscard]] CanonicalValue FrameOf(const std::string &component, const std::string &frame) {
  return Obj({{"component_id", Text(component)}, {"frame_id", Text(frame)}});
}

[[nodiscard]] CanonicalValue BodyOf(const std::string &component, const std::string &body) {
  return Obj({{"component_id", Text(component)}, {"collision_body_id", Text(body)}});
}

[[nodiscard]] CanonicalValue FrameRow(const std::string &component, const std::string &frame) {
  return Obj({{"reference", FrameOf(component, frame)},
              {"compiled_frame_name", Text(component + "/" + frame)},
              {"model_instance_id", Text("model")},
              {"model_revision", Text("revision")}});
}

[[nodiscard]] CanonicalValue BodyRow(const std::string &component, const std::string &body) {
  return Obj({{"reference", BodyOf(component, body)},
              {"compiled_collision_body_names", Arr({})},
              {"model_instance_id", Text("model")},
              {"model_revision", Text("revision")}});
}

[[nodiscard]] CanonicalValue TargetRow(const std::string &component, const std::string &command,
                                       CanonicalValue::Array frames, CanonicalValue::Array bodies) {
  return Obj({{"target", Target(component, command)},
              {"capability_bindings", Arr({})},
              {"frame_references", Arr(std::move(frames))},
              {"collision_body_references", Arr(std::move(bodies))},
              {"frame_associations", Arr({})},
              {"resource_role_bindings", Arr({})},
              {"signal_references", Arr({})}});
}

/// The Program Binding of a robot (robot.1, arm.command) with a tool
/// (tool.1) mounted on it: the tool's frames and bodies are the binding's.
[[nodiscard]] CanonicalValue MountedBinding() {
  const CanonicalValue frames = Arr({FrameRow("robot.1", "tcp"), FrameRow("tool.1", "holder_rod"),
                                     FrameRow("tool.1", "tcp")});
  const CanonicalValue bodies = Arr({BodyRow("robot.1", "tool_collision"), BodyRow("tool.1", "holder_rod")});
  return Obj({{"api_version", Text("manyforge.program_binding.v1")},
              {"program_revision", Text(Digest())},
              {"program_binding_id", Text(Digest())},
              {"retained_bundle_id", Text(Digest())},
              {"graph_revision", Text(Digest())},
              {"node_environment", Obj({{"catalog_digest", Text(Digest())}, {"catalog_id", Text("catalog")},
                                        {"content_version", Text("1")}, {"environment_digest", Text(Digest())}})},
              {"node_policies", Arr({})},
              {"provenance", Obj({{"binding_compiler_contract_digest", Text(Digest())},
                                  {"resolved_output_records", Arr({})},
                                  {"source_records", Arr({})}})},
              {"collision_rule_bodies", Arr({})},
              {"component_bindings", Arr({})},
              {"frame_bindings", frames},
              {"collision_body_bindings", bodies},
              {"signal_bindings", Arr({})},
              {"target_bindings", Arr({TargetRow("robot.1", "arm.command", {FrameOf("robot.1", "tcp")},
                                                 {BodyOf("robot.1", "tool_collision")})})}});
}

/// The view the run start reads from the Applied binding (the L2
/// ProgramBindingDocument, built from its canonical JSON), no `targets` read.
[[nodiscard]] std::unique_ptr<ProgramBindingView> ViewOf(const CanonicalValue &binding) {
  namespace jv = link::json_view;
  flatbuffers::FlatBufferBuilder builder;
  builder.Finish(jv::FromJson(builder, jv::TableIndex("ProgramBindingDocument"), binding));
  auto read = ProgramBindingView::Read(
      *flatbuffers::GetRoot<link::ProgramBindingDocument>(builder.GetBufferPointer()), nullptr, 0U);
  EXPECT_TRUE(std::holds_alternative<std::unique_ptr<ProgramBindingView>>(read));
  return std::move(std::get<std::unique_ptr<ProgramBindingView>>(read));
}

/// The scene facts a commit reads (as the other attach tests set them).
void SceneFacts(FakeContext &context) {
  context.Keep(SceneRevisionFactKey(), "scene_revision", {},
               {{"attachments", Arr({})},
                {"projection_revision",
                 Obj({{"retained_bundle_id", Text(Digest())},
                      {"graph_revision", Text(Digest())},
                      {"scene_revision", Obj({{"content_hash", Text("p1")}, {"revision_id", Int(1)},
                                              {"scene_id", Text("cell")}})}})},
                {"scene_revision_id", Int(1)}},
               LinkId::kManager);
  context.Keep(CellFactKey(), "cell", {},
               {{"admission_generation", Int(9)},
                {"authoring_allowed", Flag(true)},
                {"cell_latch", Obj({{"causes", Arr({})}, {"latched", Flag(false)}})},
                {"component_states", Arr({})},
                {"execution_blocks", Arr({})},
                // OD-510 (6): the targets reply's publication, with the host's capacities.
                {"publication_generation", Int(1)},
                {"capacities", CellCapacities()},
                // OD-650 round 4: no rule catalog installed.
                {"rule_catalog", CanonicalValue()},
                {"rule_holds", Arr({})},
                {"runtime_faults", Obj({{"operation_journal_write_fault", CanonicalValue()},
                                        {"program_runner_loss", CanonicalValue()},
                                        {"kernel_internal_fault", CanonicalValue()}})}});
}

[[nodiscard]] CanonicalValue::Object AttachParameters(CanonicalValue carrier_frame_ref, CanonicalValue touch_bodies,
                                                      const std::string &robot_target = "robot.1") {
  return {{"scene_resource_id", Text("graspable")},
          {"target", Target(robot_target, "arm.command")},
          {"carrier_frame_ref", std::move(carrier_frame_ref)},
          {"touch_bodies", std::move(touch_bodies)}};
}

// KEEP-AS-REFERENCE test_attach_mounted_carrier.py::test_own_frame_sends_no_carrier_component
TEST(AttachMountedCarrier, OwnFrameSendsNoCarrierComponent) {
  Rig rig;
  auto action = rig.Make("scene.attach_carried_object",
                         {{"scene_resource_id", Text("graspable")},
                          {"target", Target("robot.1", "arm.command")},
                          {"carrier_frame_ref", FrameOf("robot.1", "tcp")},
                          {"touch_bodies", Arr({BodyOf("robot.1", "tool_collision")})}});
  auto context = rig.Context();
  SceneFacts(context);
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.LastRef().link, LinkId::kManager);
  EXPECT_EQ(context.Last().command, "scene_commit");
  const auto &operation = Member(Member(context.Last().members, "transaction").as_object(), "operation").as_object();
  for (const auto &[name, value] : operation) {
    static_cast<void>(value);
    EXPECT_NE(name, "carrier_component_id");
  }
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {})).succeeded());
}

// KEEP-AS-REFERENCE test_attach_mounted_carrier.py::test_arm_target_attaches_to_a_mounted_tool_frame
TEST(AttachMountedCarrier, ArmTargetAttachesToAMountedToolFrame) {
  auto view = ViewOf(MountedBinding());
  Rig rig;
  rig.services.binding = view.get();
  auto action = rig.Make("scene.attach_carried_object",
                         AttachParameters(FrameOf("tool.1", "holder_rod"), Arr({BodyOf("tool.1", "holder_rod")})));
  auto context = rig.Context();
  SceneFacts(context);
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  const auto &operation = Member(Member(context.Last().members, "transaction").as_object(), "operation").as_object();
  EXPECT_EQ(Member(operation, "controllable_component_id"), Text("robot.1"));
  EXPECT_EQ(Member(operation, "command_target_id"), Text("arm.command"));
  EXPECT_EQ(Member(operation, "carrier_component_id"), Text("tool.1"));
  EXPECT_EQ(Member(operation, "frame_role_id"), Text("holder_rod"));
  EXPECT_EQ(Member(operation, "touch_body_roles"), Arr({Text("holder_rod")}));
}

// KEEP-AS-REFERENCE test_attach_mounted_carrier.py::test_frame_absent_from_the_binding_is_refused
TEST(AttachMountedCarrier, FrameAbsentFromTheBindingIsRefused) {
  auto view = ViewOf(MountedBinding());
  Rig rig;
  rig.services.binding = view.get();
  auto action = rig.Make("scene.attach_carried_object",
                         AttachParameters(FrameOf("other.1", "tcp"), Arr({BodyOf("other.1", "tool_collision")})));
  auto context = rig.Context();
  SceneFacts(context);
  const LeafStep step = action->Enter(context);
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "owner_request_failed");
  EXPECT_EQ(step.failure()->reason(), std::optional<ErrorReason>(ErrorReason::binding_invalid));
  const auto *details = step.failure()->error().details_as_owner_state();
  ASSERT_NE(details, nullptr);
  ASSERT_NE(details->problem(), nullptr);
  EXPECT_EQ(details->problem()->path()->string_view(), "carrier_frame_ref");
  EXPECT_EQ(details->problem()->problem(), link::ProblemKind::unknown_reference);
  EXPECT_TRUE(context.sent.empty());
}

// KEEP-AS-REFERENCE test_attach_mounted_carrier.py::test_touch_bodies_belong_to_the_carrier_frame_component
TEST(AttachMountedCarrier, TouchBodiesBelongToTheCarrierFrameComponent) {
  auto view = ViewOf(MountedBinding());
  const std::vector<std::pair<CanonicalValue, CanonicalValue>> cases{
      {FrameOf("tool.1", "holder_rod"), Arr({BodyOf("robot.1", "tool_collision")})},
      {FrameOf("robot.1", "tcp"), Arr({BodyOf("tool.1", "holder_rod")})},
  };
  for (const auto &[frame_ref, bodies] : cases) {
    Rig rig;
    rig.services.binding = view.get();
    auto action = rig.Make("scene.attach_carried_object", AttachParameters(frame_ref, bodies));
    auto context = rig.Context();
    SceneFacts(context);
    const LeafStep step = action->Enter(context);
    ASSERT_TRUE(step.failed());
    EXPECT_EQ(step.failure()->code(), "owner_request_failed");
    EXPECT_EQ(step.failure()->reason(), std::optional<ErrorReason>(ErrorReason::binding_invalid));
    const auto *details = step.failure()->error().details_as_owner_state();
    ASSERT_NE(details, nullptr);
    ASSERT_NE(details->problem(), nullptr);
    EXPECT_EQ(details->problem()->path()->string_view(), "touch_bodies.component_id");
    EXPECT_EQ(details->problem()->problem(), link::ProblemKind::mismatch);
    EXPECT_TRUE(context.sent.empty());
  }
}

// KEEP-AS-REFERENCE test_attach_mounted_carrier.py::test_active_tcp_on_the_arm_selects_the_mounted_tool_tcp
TEST(AttachMountedCarrier, ActiveTcpOnTheArmSelectsTheMountedToolTcp) {
  auto view = ViewOf(MountedBinding());
  Rig rig;
  rig.services.binding = view.get();
  auto action = rig.Make("scene.attach_carried_object",
                         {{"scene_resource_id", Text("graspable")},
                          {"target", Target("robot.1", "arm.command")},
                          {"carrier_frame", Obj({{"kind", Text("active_tcp")}})},
                          {"touch_bodies", Arr({BodyOf("tool.1", "holder_rod")})}});
  auto context = rig.Context();
  SceneFacts(context);
  context.Keep(ActiveTcpFactKey("robot.1"), "system_value",
               {{"kind", Text("active_tcp")}, {"target", Obj({{"component_id", Text("robot.1")}})}},
               {{"entry", Obj({{"target", Target("robot.1", "arm.command")}, {"frame", FrameOf("tool.1", "tcp")}})},
                {"registration_generation", Int(1)},
                {"sequence", Int(1)}});
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  const auto &operation = Member(Member(context.Last().members, "transaction").as_object(), "operation").as_object();
  EXPECT_EQ(Member(operation, "controllable_component_id"), Text("robot.1"));
  EXPECT_EQ(Member(operation, "carrier_component_id"), Text("tool.1"));
  EXPECT_EQ(Member(operation, "frame_role_id"), Text("tcp"));
}

}  // namespace
}  // namespace manyforge::program_engine::test
