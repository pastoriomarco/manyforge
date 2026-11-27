// S2.8 reference port: manyforge_behavior/tests/test_motion_tcp_snapshot.py.
// A motion's direct TCP references (an entry or a default of a target) reach
// the native selection unchanged. The malformed-reference and the captured
// reference refusals are the production binding's checks (ProgramBindingView,
// run_starter.cpp); the rig's binding accepts every reference, so those are
// not ported here (see the S2.8 report).

#include "node_action_test_support.hpp"

#include "manyforge_program_engine/run_starter.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] KeyDeclaration OutcomeKey(const std::string &id = "n1") {
  return Key(NodeOutcomeKey(id), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)));
}

[[nodiscard]] CanonicalValue FrameOf(const std::string &component, const std::string &frame) {
  return Obj({{"component_id", Text(component)}, {"frame_id", Text(frame)}});
}

[[nodiscard]] CanonicalValue::Object MoveParameters(const CanonicalValue &tcp_endpoint) {
  return {{"target", Target("robot.1", "arm.command")},
          {"base_frame", Obj({{"kind", Text("target_frame")}})},
          {"tcp_endpoint", tcp_endpoint},
          {"goal", Pose()},
          {"velocity_scale", Num(1.0)},
          {"acceleration_scale", Num(1.0)},
          {"joint_position_tol_rad", Num(0.05)},
          {"translation_tol_m", Num(0.005)},
          {"rotation_tol_rad", Num(0.05)},
          {"planning_timeout_s", Num(2.0)},
          {"execution_timeout_s", Num(10.0)},
          {"cache_mode", Text("default")},
          {"automatic_retries", Num(3.0)},
          {"automatic_retry_delay_s", Num(1.0)},
          {"preempted_result", Text("failure")}};
}

// KEEP-AS-REFERENCE test_motion_tcp_snapshot.py::test_frozen_direct_tcp_references_reach_native_selection
TEST(MotionTcpSnapshot, FrozenDirectTcpReferencesReachNativeSelection) {
  const CanonicalValue entry =
      Obj({{"kind", Text("entry")},
           {"target", Target("robot.1", "arm.command")},
           {"frame", FrameOf("tool.1", "tcp")}});
  const CanonicalValue default_of_target =
      Obj({{"kind", Text("default_of_target")}, {"target", Target("tool.1", "gripper.command")}});
  for (const CanonicalValue &selector : {entry, default_of_target}) {
    Rig rig({OutcomeKey()});
    auto action = rig.Make("motion.move_to_pose", MoveParameters(selector));
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    const auto &operation = Member(context.Last().members, "operation").as_object();
    const auto &payload =
        Member(Member(operation, "participants").as_array()[0].as_object(), "payload").as_object();
    EXPECT_EQ(Member(payload, "tcp_endpoint"), selector);
  }
}

// KEEP-AS-REFERENCE test_motion_tcp_snapshot.py::test_unbound_or_ambiguous_captured_references_are_refused
// (the captured frame reference is checked against the Program Binding's
// frame bindings: absent, ambiguous, or exactly one).
TEST(MotionTcpSnapshot, UnboundOrAmbiguousCapturedReferencesAreRefused) {
  const CanonicalValue identity = FrameOf("tool.1", "tcp");
  const auto binding_with = [](CanonicalValue::Array frame_rows) {
    return Obj({{"program_revision", Text("sha256:" + std::string(64U, '0'))},
                {"program_binding_id", Text("sha256:" + std::string(64U, '0'))},
                {"retained_bundle_id", Text("sha256:" + std::string(64U, '0'))},
                {"graph_revision", Text("sha256:" + std::string(64U, '0'))},
                {"component_bindings", Arr({})},
                {"frame_bindings", Arr(std::move(frame_rows))},
                {"collision_body_bindings", Arr({})},
                {"signal_bindings", Arr({})},
                {"target_bindings", Arr({})}});
  };
  const auto row = Obj({{"reference", identity}, {"model_instance_id", Text("model")},
                        {"model_revision", Text("revision")}});
  auto absent = ProgramBindingView::Read(binding_with({}), CanonicalValue::Object{}, 0U);
  ASSERT_TRUE(std::holds_alternative<std::unique_ptr<ProgramBindingView>>(absent));
  const auto missing = std::get<std::unique_ptr<ProgramBindingView>>(absent)->RequireCapturedFrame(identity, "frame");
  ASSERT_TRUE(missing.has_value());
  EXPECT_NE(missing->message.find("absent from the Program Binding"), std::string::npos) << missing->message;

  auto twice = ProgramBindingView::Read(binding_with({row, row}), CanonicalValue::Object{}, 0U);
  ASSERT_TRUE(std::holds_alternative<std::unique_ptr<ProgramBindingView>>(twice));
  const auto ambiguous = std::get<std::unique_ptr<ProgramBindingView>>(twice)->RequireCapturedFrame(identity, "frame");
  ASSERT_TRUE(ambiguous.has_value());
  EXPECT_NE(ambiguous->message.find("ambiguous in the Program Binding"), std::string::npos) << ambiguous->message;

  auto once = ProgramBindingView::Read(binding_with({row}), CanonicalValue::Object{}, 0U);
  ASSERT_TRUE(std::holds_alternative<std::unique_ptr<ProgramBindingView>>(once));
  EXPECT_FALSE(std::get<std::unique_ptr<ProgramBindingView>>(once)->RequireCapturedFrame(identity, "frame").has_value());
}

// KEEP-AS-REFERENCE test_motion_tcp_snapshot.py::test_frozen_malformed_direct_tcp_references_are_rejected
// FAILS BY READING: TcpSelector (node_actions.cpp:1470-1471) returns an
// `entry` and a `default_of_target` selector unchecked, so the motion's Start
// is sent for each malformed reference; the refusal would have to come from
// the Program Binding, which only checks the motion's `target`.
TEST(MotionTcpSnapshot, FrozenMalformedDirectTcpReferencesAreRejected) {
  const CanonicalValue target = Target("robot.1", "arm.command");
  const std::vector<CanonicalValue> selectors{
      Obj({{"kind", Text("entry")}, {"target", target}, {"frame", Obj({{"component_id", Text("tool.1")}})}}),
      Obj({{"kind", Text("entry")},
           {"target", Obj({{"component_id", Text("robot.1")}, {"command_target_id", Text("arm.command")},
                           {"extra", Text("bad")}})},
           {"frame", FrameOf("tool.1", "tcp")}}),
      Obj({{"kind", Text("default_of_target")}, {"target", Obj({{"component_id", Text("tool.1")}})}}),
  };
  for (const CanonicalValue &selector : selectors) {
    Rig rig({OutcomeKey()});
    auto action = rig.Make("motion.move_to_pose", MoveParameters(selector));
    auto context = rig.Context();
    EXPECT_TRUE(action->Enter(context).failed());
    EXPECT_TRUE(context.sent.empty());
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test
