// S2.8 reference port: manyforge_behavior/tests/test_v3_scene_binding_context.py.
// The Program Binding view (ProgramBindingView, run_starter.cpp) answers the
// target's authority, its frames and its collision bodies, the component
// frames, the motion references and the I/O signal rows; the motion's TCP
// selector is lowered by MotionAction (node_actions.cpp). Ported: the cases
// that the engine answers at run start or run time. Not ported (see the S2.8
// report): the mock simulation row, the I/O read and watch payloads, the
// pneumatic plan, and the signal refusal's text, which the Python formatter
// (describe_owner_failure) produces.

#include "node_action_test_support.hpp"

#include "manyforge_program_engine/run_starter.hpp"

#include <set>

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

[[nodiscard]] CanonicalValue Binding(CanonicalValue::Array frames, CanonicalValue::Array bodies,
                                     CanonicalValue::Array targets, CanonicalValue::Array signals = {}) {
  return Obj({{"program_revision", Text(Digest())},
              {"program_binding_id", Text(Digest())},
              {"retained_bundle_id", Text(Digest())},
              {"graph_revision", Text(Digest())},
              {"component_bindings", Arr({})},
              {"frame_bindings", Arr(std::move(frames))},
              {"collision_body_bindings", Arr(std::move(bodies))},
              {"target_bindings", Arr(std::move(targets))},
              {"signal_bindings", Arr(std::move(signals))}});
}

[[nodiscard]] std::unique_ptr<ProgramBindingView> ViewOf(const CanonicalValue &binding) {
  auto read = ProgramBindingView::Read(binding, CanonicalValue::Object{}, 0U);
  EXPECT_TRUE(std::holds_alternative<std::unique_ptr<ProgramBindingView>>(read));
  return std::move(std::get<std::unique_ptr<ProgramBindingView>>(read));
}

[[nodiscard]] KeyDeclaration OutcomeKey(const std::string &id = "n1") {
  return Key(NodeOutcomeKey(id), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)));
}

[[nodiscard]] CanonicalValue::Object MoveParameters(const CanonicalValue &tcp_endpoint,
                                                    const CanonicalValue &target) {
  return {{"target", target},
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

/// The TCP payload of a motion's Start (its Enter must run).
[[nodiscard]] CanonicalValue TcpEndpointOf(Rig &rig, const CanonicalValue &selector,
                                           const std::optional<std::string> &active_tcp_key) {
  auto action = rig.Make("motion.move_to_pose", MoveParameters(selector, Target("robot", "arm")), "n1", {},
                         active_tcp_key);
  auto context = rig.Context();
  EXPECT_TRUE(action->Enter(context).running());
  const auto &operation = Member(context.Last().members, "operation").as_object();
  const auto &payload =
      Member(Member(operation, "participants").as_array()[0].as_object(), "payload").as_object();
  return Member(payload, "tcp_endpoint");
}

// KEEP-AS-REFERENCE test_v3_scene_binding_context.py::test_scene_binding_keeps_component_observations_and_target_authority_distinct
TEST(V3SceneBindingContext, SceneBindingKeepsComponentObservationsAndTargetAuthorityDistinct) {
  auto view = ViewOf(Binding({FrameRow("tool", "tcp"), FrameRow("tool", "other")},
                             {BodyRow("tool", "jaw"), BodyRow("tool", "cover")},
                             {TargetRow("tool", "grip", {FrameOf("tool", "tcp")}, {BodyOf("tool", "jaw")})}));
  const TargetBinding grip = std::get<TargetBinding>(view->Target(Target("tool", "grip")));
  // The target's frames are {tcp} only: its own frame is exact, `other` is not its.
  EXPECT_TRUE(std::holds_alternative<CarrierResolution>(
      view->Carrier(grip, FrameOf("tool", "tcp"), true, Arr({}))));
  EXPECT_TRUE(std::holds_alternative<NodeFailure>(
      view->Carrier(grip, FrameOf("tool", "other"), true, Arr({}))));
  // The component observation keeps `other` as a component frame.
  EXPECT_TRUE(std::holds_alternative<CanonicalValue>(
      view->Frame(Obj({{"kind", Text("target_frame")}, {"frame", FrameOf("tool", "other")}}), "frame")));
  // The target's collision-body roles are {jaw} only.
  const auto jaw = view->Carrier(grip, FrameOf("tool", "tcp"), true, Arr({BodyOf("tool", "jaw")}));
  ASSERT_TRUE(std::holds_alternative<CarrierResolution>(jaw));
  EXPECT_EQ(std::get<CarrierResolution>(jaw).touch_body_roles, (std::vector<std::string>{"jaw"}));
  EXPECT_TRUE(std::holds_alternative<NodeFailure>(
      view->Carrier(grip, FrameOf("tool", "tcp"), true, Arr({BodyOf("tool", "cover")}))));
}

// KEEP-AS-REFERENCE test_v3_scene_binding_context.py::test_tcp_selector_preserves_independent_target_and_frame_owners
TEST(V3SceneBindingContext, TcpSelectorPreservesIndependentTargetAndFrameOwners) {
  const std::string key = ActiveTcpKey("robot", "arm");
  Rig rig({OutcomeKey(), Key(key, "tcp_entry", KeyAccess::kRead)});
  const CanonicalValue entry =
      Obj({{"target", Target("robot", "arm")}, {"frame", FrameOf("tool", "TCP")}});
  bool declared = false;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteActiveTcp("robot", "arm", entry, declared)));
  const CanonicalValue expected = Obj({{"kind", Text("entry")}, {"target", Target("robot", "arm")},
                                       {"frame", FrameOf("tool", "TCP")}});
  EXPECT_EQ(TcpEndpointOf(rig, Obj({{"kind", Text("current")}}), key), expected);
  EXPECT_EQ(TcpEndpointOf(rig, expected, std::nullopt), expected);
  const CanonicalValue selector =
      Obj({{"kind", Text("default_of_target")}, {"target", Target("robot", "arm")}});
  EXPECT_EQ(TcpEndpointOf(rig, selector, std::nullopt), selector);
}

// KEEP-AS-REFERENCE test_v3_scene_binding_context.py::test_motion_component_frame_preserves_exact_owner
TEST(V3SceneBindingContext, MotionComponentFramePreservesExactOwner) {
  auto view = ViewOf(Binding({FrameRow("tool", "TCP")}, {}, {}));
  const auto frame = Obj({{"kind", Text("target_frame")}, {"frame", FrameOf("tool", "TCP")}});
  const auto resolved = view->Frame(frame, "goal");
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(resolved));
  EXPECT_EQ(std::get<CanonicalValue>(resolved),
            Obj({{"type", Text("component_frame")}, {"frame", FrameOf("tool", "TCP")}}));
}

// KEEP-AS-REFERENCE test_v3_scene_binding_context.py::test_motion_component_body_and_base_frame_are_direct
TEST(V3SceneBindingContext, MotionComponentBodyAndBaseFrameAreDirect) {
  auto view = ViewOf(Binding({}, {BodyRow("tool", "Jaw")}, {}));
  const CanonicalValue base = FrameOf("robot", "base");
  const CanonicalValue body = Obj({{"type", Text("component_body")}, {"body", BodyOf("tool", "Jaw")}});
  const auto reference = view->MotionReference(body, base, "reference");
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(reference));
  EXPECT_EQ(std::get<CanonicalValue>(reference), body);
  EXPECT_TRUE(view->IsBaseFrame(Obj({{"kind", Text("target_frame")}, {"frame", base}}), base));
  EXPECT_FALSE(view->IsBaseFrame(
      Obj({{"kind", Text("target_frame")}, {"frame", FrameOf("other", "base")}}), base));
}

// KEEP-AS-REFERENCE test_v3_scene_binding_context.py::test_motion_uses_reserved_key_for_exact_target
TEST(V3SceneBindingContext, MotionUsesReservedKeyForExactTarget) {
  EXPECT_EQ(ActiveTcpKey("robot", "arm.A"), std::string("active_tcp/robot/arm.A"));
}

// KEEP-AS-REFERENCE test_v3_scene_binding_context.py::test_motion_tcp_payload_accepts_direct_v3_selector
TEST(V3SceneBindingContext, MotionTcpPayloadAcceptsDirectV3Selector) {
  Rig rig({OutcomeKey()});
  const CanonicalValue selector =
      Obj({{"kind", Text("entry")}, {"target", Target("robot", "arm")}, {"frame", FrameOf("tool", "TCP")}});
  EXPECT_EQ(TcpEndpointOf(rig, selector, std::nullopt), selector);
}

// KEEP-AS-REFERENCE test_v3_scene_binding_context.py::test_runtime_context_uses_exact_direct_target_and_derived_signal_rows
TEST(V3SceneBindingContext, RuntimeContextUsesExactDirectTargetAndDerivedSignalRows) {
  const auto signal_row = [](const std::string &name, const std::string &direction) {
    return Obj({{"reference", Obj({{"component_id", Text("io")}, {"signal_name", Text(name)}})},
                {"target", Target("io", "bank")},
                {"runtime_unit_id", Text("unit")},
                {"value_type", Text("bool")},
                {"direction", Text(direction)},
                {"transition_capability", Text("sampled_only")},
                {"signal_descriptor_digest", Text(Digest())}});
  };
  auto view = ViewOf(Binding({}, {}, {TargetRow("io", "bank", {}, {})},
                             {signal_row("DO0", "output"), signal_row("DO0.changed_outside", "input")}));
  const auto bank = view->Target(Target("io", "bank"));
  ASSERT_TRUE(std::holds_alternative<TargetBinding>(bank));
  EXPECT_EQ(std::get<TargetBinding>(bank).reference, Target("io", "bank"));
  const auto output = Obj({{"component_id", Text("io")}, {"signal_name", Text("DO0")}});
  const auto derived = Obj({{"component_id", Text("io")}, {"signal_name", Text("DO0.changed_outside")}});
  EXPECT_FALSE(view->RequireSignal(output, true).has_value());
  EXPECT_FALSE(view->RequireSignal(derived, false).has_value());
  // An unbound derived input names the exact (unbound) output it derives from.
  const auto refused = view->RequireSignal(
      Obj({{"component_id", Text("io")}, {"signal_name", Text("DO1.changed_outside")}}), false);
  ASSERT_TRUE(refused.has_value());
  EXPECT_EQ(Member(refused->details, "reference").as_object(),
            (CanonicalValue::Object{{"component_id", Text("io")}, {"signal_name", Text("DO1")}}));
}

// KEEP-AS-REFERENCE test_v3_scene_binding_context.py::test_motion_participant_uses_direct_target_base_frame_and_tcp
TEST(V3SceneBindingContext, MotionParticipantUsesDirectTargetBaseFrameAndTcp) {
  const CanonicalValue target = Target("robot", "arm");
  const CanonicalValue base = FrameOf("robot", "base");
  const CanonicalValue tcp =
      Obj({{"kind", Text("entry")}, {"target", target}, {"frame", FrameOf("tool", "TCP")}});
  const CanonicalValue target_row =
      Obj({{"target", target},
           {"capability_bindings", Arr({Obj({{"capability_id", Text("execution.trajectory.execute")}})})},
           {"frame_references", Arr({})},
           {"collision_body_references", Arr({})},
           {"pneumatic_io", CanonicalValue()}});
  auto view = ViewOf(Binding({FrameRow("robot", "base")}, {}, {target_row}));
  Rig rig({OutcomeKey()});
  rig.services.binding = view.get();
  CanonicalValue::Object parameters = MoveParameters(tcp, target);
  for (auto &[name, value] : parameters)
    if (name == "base_frame")
      value = base;
  auto action = rig.Make("motion.move_to_pose", parameters);
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const auto &operation = Member(context.Last().members, "operation").as_object();
  const auto &payload =
      Member(Member(operation, "participants").as_array()[0].as_object(), "payload").as_object();
  EXPECT_EQ(Member(payload, "base_frame"), base);
  EXPECT_EQ(Member(payload, "tcp_endpoint"), tcp);
  const TargetBinding bound = std::get<TargetBinding>(view->Target(target));
  EXPECT_EQ(bound.reference, target);
}

[[nodiscard]] CanonicalValue SignalRow(const std::string &name, const std::string &direction) {
  return Obj({{"reference", Obj({{"component_id", Text("io")}, {"signal_name", Text(name)}})},
              {"target", Target("io", "bank")},
              {"runtime_unit_id", Text("unit")},
              {"value_type", Text("bool")},
              {"direction", Text(direction)},
              {"transition_capability", Text("sampled_only")},
              {"signal_descriptor_digest", Text(Digest())}});
}

[[nodiscard]] CanonicalValue IoSignal(const std::string &name) {
  return Obj({{"component_id", Text("io")}, {"signal_name", Text(name)}});
}

// KEEP-AS-REFERENCE test_v3_scene_binding_context.py::test_io_read_sends_signal_pair_and_checks_returned_scope
// The observation echoes the query; one naming another signal crossed the
// captured query and fails the node, as production_ports.py refused it.
TEST(V3SceneBindingContext, IoReadSendsSignalPairAndChecksReturnedScope) {
  auto view = ViewOf(Binding({}, {}, {TargetRow("io", "bank", {}, {})}, {SignalRow("CI0", "input")}));
  Rig rig({Key("ci0", "bool")});
  rig.services.binding = view.get();
  const CanonicalValue reference = IoSignal("CI0");
  auto action = rig.Make("io.get_input", {{"signal", reference}, {"output_key", Text("ci0")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  const auto &query = Member(context.Last().members, "query").as_object();
  EXPECT_EQ(Member(query, "signal"), reference);
  for (const auto &[name, value] : query) {
    static_cast<void>(value);
    EXPECT_NE(name, "target_role_id");
    EXPECT_NE(name, "resource_role_id");
  }
  const LeafStep done = action->Resume(
      context, ResultOf(context.LastRef(),
                        {{"target_observation", Obj({{"schema_version", Text("manyforge.target_observation.v3")},
                                                     {"program_binding_id", Member(query, "program_binding_id")},
                                                     {"kind", Text("io_signal")},
                                                     {"signal", reference},
                                                     {"value", Obj({{"value", Flag(true)}, {"quality", Text("fresh")}})}})}}));
  EXPECT_TRUE(done.succeeded());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("ci0")), Flag(true));

  // A returned observation of another signal crossed the captured query.
  Rig crossed({Key("ci0", "bool")});
  crossed.services.binding = view.get();
  auto second = crossed.Make("io.get_input", {{"signal", reference}, {"output_key", Text("ci0")}});
  auto second_context = crossed.Context();
  ASSERT_TRUE(second->Enter(second_context).running());
  const LeafStep refused = second->Resume(
      second_context,
      ResultOf(second_context.LastRef(),
               {{"target_observation", Obj({{"schema_version", Text("manyforge.target_observation.v3")},
                                            {"program_binding_id", Member(query, "program_binding_id")},
                                            {"kind", Text("io_signal")},
                                            {"signal", IoSignal("CI1")},
                                            {"value", Obj({{"value", Flag(true)}, {"quality", Text("fresh")}})}})}}));
  EXPECT_TRUE(refused.failed());
}

// KEEP-AS-REFERENCE test_v3_scene_binding_context.py::test_io_watch_registers_exact_signal_reference
TEST(V3SceneBindingContext, IoWatchRegistersExactSignalReference) {
  auto view = ViewOf(Binding({}, {}, {TargetRow("io", "bank", {}, {})}, {SignalRow("CI0", "input")}));
  Rig rig;
  rig.services.binding = view.get();
  const CanonicalValue reference = IoSignal("CI0");
  auto action = rig.Make("io.wait_for_input", {{"signal", reference}, {"expected_value", Flag(true)}});
  auto context = rig.Context();
  static_cast<void>(action->Enter(context));
  ASSERT_FALSE(context.sent.empty());
  const auto &request = Member(context.Last().members, "request").as_object();
  EXPECT_EQ(Member(request, "signal"), reference);
  EXPECT_EQ(Member(request, "condition"), Obj({{"kind", Text("level")}, {"expected_value", Flag(true)}}));
}

}  // namespace
}  // namespace manyforge::program_engine::test
