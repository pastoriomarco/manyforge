// S2.8 reference port: manyforge_behavior/tests/test_attach_mounted_carrier.py
// (OD-372). An arm target attaches to a frame of a component mounted on it.
// The attach node runs against the real Program Binding view
// (ProgramBindingView::Read, run_starter.cpp): frames, collision bodies and
// the target's own frames decide the carrier. The rig's PermissiveBinding is
// used only by the own-frame case, which the view answers the same way.

#include "node_action_test_support.hpp"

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
              {"model_instance_id", Text("model")},
              {"model_revision", Text("revision")}});
}

[[nodiscard]] CanonicalValue BodyRow(const std::string &component, const std::string &body) {
  return Obj({{"reference", BodyOf(component, body)},
              {"model_instance_id", Text("model")},
              {"model_revision", Text("revision")}});
}

[[nodiscard]] CanonicalValue TargetRow(const std::string &component, const std::string &command,
                                       CanonicalValue::Array frames, CanonicalValue::Array bodies) {
  return Obj({{"target", Target(component, command)},
              {"capability_bindings", Arr({})},
              {"frame_references", Arr(std::move(frames))},
              {"collision_body_references", Arr(std::move(bodies))},
              {"pneumatic_io", CanonicalValue()}});
}

/// The Program Binding of a robot (robot.1, arm.command) with a tool
/// (tool.1) mounted on it: the tool's frames and bodies are the binding's.
[[nodiscard]] CanonicalValue MountedBinding() {
  const CanonicalValue frames = Arr({FrameRow("robot.1", "tcp"), FrameRow("tool.1", "holder_rod"),
                                     FrameRow("tool.1", "tcp")});
  const CanonicalValue bodies = Arr({BodyRow("robot.1", "tool_collision"), BodyRow("tool.1", "holder_rod")});
  return Obj({{"program_revision", Text(Digest())},
              {"program_binding_id", Text(Digest())},
              {"retained_bundle_id", Text(Digest())},
              {"graph_revision", Text(Digest())},
              {"component_bindings", Arr({})},
              {"frame_bindings", frames},
              {"collision_body_bindings", bodies},
              {"signal_bindings", Arr({})},
              {"target_bindings", Arr({TargetRow("robot.1", "arm.command", {FrameOf("robot.1", "tcp")},
                                                 {BodyOf("robot.1", "tool_collision")})})}});
}

[[nodiscard]] std::unique_ptr<ProgramBindingView> ViewOf(const CanonicalValue &binding) {
  auto read = ProgramBindingView::Read(binding, CanonicalValue::Object{}, 0U);
  EXPECT_TRUE(std::holds_alternative<std::unique_ptr<ProgramBindingView>>(read));
  return std::move(std::get<std::unique_ptr<ProgramBindingView>>(read));
}

/// The scene facts a commit reads (as the other attach tests set them).
void SceneFacts(FakeContext &context) {
  context.facts[SceneRevisionFactKey()] = {{"projection_revision", Obj({{"retained_bundle_id", Text(Digest())},
                                    {"graph_revision", Text(Digest())},
                                    {"scene_revision", Text("p1")}})}};
  context.facts[CellFactKey()] = {{"admission_generation", Int(9)}};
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
  EXPECT_TRUE(action->Resume(context, ResultOf(context.LastRef(), {})).succeeded());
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
  EXPECT_NE(step.failure()->message.find("no exact carrier frame"), std::string::npos) << step.failure()->message;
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
    EXPECT_NE(step.failure()->message.find("touch body belongs to another component"), std::string::npos)
        << step.failure()->message;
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
  context.facts[ActiveTcpFactKey("robot.1")] = {
      {"entry", Obj({{"target", Target("robot.1", "arm.command")}, {"frame", FrameOf("tool.1", "tcp")}})}};
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  const auto &operation = Member(Member(context.Last().members, "transaction").as_object(), "operation").as_object();
  EXPECT_EQ(Member(operation, "controllable_component_id"), Text("robot.1"));
  EXPECT_EQ(Member(operation, "carrier_component_id"), Text("tool.1"));
  EXPECT_EQ(Member(operation, "frame_role_id"), Text("tcp"));
}

}  // namespace
}  // namespace manyforge::program_engine::test
