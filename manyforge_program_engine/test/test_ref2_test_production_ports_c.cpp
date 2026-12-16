// S2.8 step 2, third pass (area "Node semantics"): the node-correction
// preview cases of manyforge_behavior/tests/test_production_ports.py, on the
// engine's PreviewNode (node_preview.hpp) with the real Program Binding view
// (run_starter.cpp), read from a fixture copied from the other files. The
// rules are the build's catalog (OD-493). No sleep; no effect is made (the
// store is compared).

#include "node_action_test_support.hpp"

#include "manyforge_program_engine/catalog_rules.hpp"
#include "manyforge_program_engine/node_preview.hpp"
#include "manyforge_program_engine/run_starter.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <optional>
#include <set>
#include <string>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;
namespace codes = core::error_codes;

[[nodiscard]] std::string Digest(const char c) { return "sha256:" + std::string(64, c); }
const std::string kBindingId = Digest('a');
const std::string kBundleId = Digest('b');
const std::string kGraphId = Digest('c');
const std::string kSchemaId = Digest('e');
const std::string kRevisionId = Digest('d');
const std::string kKey = "0123456789abcdef0123456789abcdef";

[[nodiscard]] CanonicalValue FrameOf(const std::string &component, const std::string &frame) {
  return Obj({{"component_id", Text(component)}, {"frame_id", Text(frame)}});
}

// --- The Program Binding (the fixture of test_ref2_test_production_ports.cpp). ---

[[nodiscard]] CanonicalValue BindingValue() {
  const CanonicalValue schema = Obj({{"command_schema_id", Text("gripper.command_position")},
                                     {"command_schema_revision", Text(kSchemaId)}});
  const auto frame_row = [](const std::string &component, const std::string &frame) {
    return Obj({{"reference", FrameOf(component, frame)},
                {"compiled_frame_name", Text(component + "/" + frame)},
                {"model_instance_id", Text("model." + component)},
                {"model_revision", Text("revision")}});
  };
  const auto capability_row = [](const char *capability, CanonicalValue command_schema = CanonicalValue()) {
    return Obj({{"capability_definition_revision", Text("1")},
                {"capability_id", Text(capability)},
                {"capability_provider_binding", CanonicalValue()},
                {"command_schema", std::move(command_schema)},
                {"control_binding", CanonicalValue()}});
  };
  const auto target_row = [](CanonicalValue target, CanonicalValue capabilities, CanonicalValue frames,
                             CanonicalValue bodies) {
    return Obj({{"target", std::move(target)},
                {"capability_bindings", std::move(capabilities)},
                {"frame_references", std::move(frames)},
                {"collision_body_references", std::move(bodies)},
                {"frame_associations", Arr({})},
                {"resource_role_bindings", Arr({})},
                {"signal_references", Arr({})}});
  };
  const auto signal_row = [](const char *component, const char *signal, const char *direction) {
    return Obj({{"reference", Obj({{"component_id", Text(component)}, {"signal_name", Text(signal)}})},
                {"target", Target(component, "io")},
                {"runtime_unit_id", Text(std::string(component) + ".unit")},
                {"signal_descriptor_digest", Text(Digest('f'))},
                {"value_type", Text("bool")},
                {"direction", Text(direction)},
                {"transition_capability", Text("sampled_only")}});
  };
  const CanonicalValue arm = target_row(
      Target("robot.1", "arm.command"),
      Arr({capability_row("execution.trajectory.execute"), capability_row("execution.reset"),
           capability_row("execution.stop.soft")}),
      Arr({FrameOf("robot.1", "base"), FrameOf("robot.1", "tcp")}),
      Arr({Obj({{"component_id", Text("robot.1")}, {"collision_body_id", Text("tool_collision")}})}));
  const CanonicalValue tool = target_row(Target("tool.1", "gripper.command"),
                                         Arr({capability_row("tool.gripper.command", schema)}),
                                         Arr({FrameOf("tool.1", "tcp"), FrameOf("tool.1", "tip")}), Arr({}));
  return Obj({{"api_version", Text("manyforge.program_binding.v1")},
              {"program_binding_id", Text(kBindingId)},
              {"program_revision", Text(kRevisionId)},
              {"graph_revision", Text(kGraphId)},
              {"retained_bundle_id", Text(kBundleId)},
              {"node_environment", Obj({{"catalog_digest", Text(Digest('1'))}, {"catalog_id", Text("catalog")},
                                        {"content_version", Text("1")}, {"environment_digest", Text(Digest('2'))}})},
              {"node_policies", Arr({})},
              {"provenance", Obj({{"binding_compiler_contract_digest", Text(Digest('3'))},
                                  {"resolved_output_records", Arr({})},
                                  {"source_records", Arr({})}})},
              {"collision_rule_bodies", Arr({})},
              {"component_bindings", Arr({})},
              {"frame_bindings", Arr({frame_row("robot.1", "base"), frame_row("robot.1", "tcp"), frame_row("tool.1", "tcp"),
                                      frame_row("tool.1", "tip")})},
              {"collision_body_bindings",
               Arr({Obj({{"reference", Obj({{"component_id", Text("robot.1")}, {"collision_body_id", Text("tool_collision")}})},
                         {"compiled_collision_body_names", Arr({})},
                         {"model_instance_id", Text("model.robot.1")},
                         {"model_revision", Text("revision")}})})},
              {"target_bindings", Arr({arm, tool})},
              {"signal_bindings", Arr({signal_row("io.2", "valve.a", "output"), signal_row("io.3", "part", "input")})}});
}


[[nodiscard]] Object Descriptor() {
  const auto preset = [](const std::string &name, const double value) {
    return Obj({{"name", Text(name)},
                {"master_position", Num(value)},
                {"coordinates", Arr({Obj({{"source_coordinate_name", Text("finger_joint")}, {"position", Num(value)}})})}});
  };
  return {{"schema_version", Text("manyforge.manual_control_gripper_descriptor.v5")},
          {"controllable_component_id", Text("tool.1")},
          {"command_target_id", Text("gripper.command")},
          {"target", Obj({{"component_id", Text("tool.1")}, {"command_target_id", Text("gripper.command")}})},
          {"source_kind", Text("model_role")},
          {"coordinate_kind", Text("angular_rad")},
          {"unit", Text("rad")},
          {"min_position", Num(0.0)},
          {"max_position", Num(1.0)},
          {"open_state_ref", Text("released")},
          {"closed_state_ref", Text("grasp")},
          {"actuation_kind", Text("position_commanded")},
          {"output_mode", Text("commanded")},
          {"completion_policy", Text("goal_fenced_target_reached")},
          {"grasp_confirmation_policy", Text("binding_feedback_required")},
          {"command_duration_s", Num(0.8)},
          {"contracts", Obj({{"command_schema", Obj({{"command_schema_id", Text("gripper.command_position")},
                                                    {"command_schema_revision", Text(kSchemaId)}})}})},
          {"named_presets", Arr({preset("released", 0.8), preset("grasp", 0.1)})}};
}

[[nodiscard]] Object Targets() {
  const CanonicalValue command = Obj({{"command_schema_id", Text("gripper.command_position")},
                                      {"command_schema_revision", Text(kSchemaId)},
                                      // Required members of shared.fbs GripperTargetCommand (the rest completed).
                                      {"manual_control", Obj({{"program_binding_id", Text(kBindingId)}, {"program_revision", Text(kRevisionId)}})},
                                      {"target", Target("tool.1", "gripper.command")},
                                      {"target_descriptor", CanonicalValue(Descriptor())}});
  const CanonicalValue target_row = Obj({{"command_target_id", Text("gripper.command")},
                                         {"operation_capability_id", Text("tool.gripper.command")},
                                         {"presentation", Text("gripper")},
                                         {"command", command}});
  const CanonicalValue component = Obj({{"availability", Obj({{"command_eligible", Flag(true)}, {"reason", CanonicalValue()}})},
                                        {"controllable_component_id", Text("tool.1")},
                                        {"targets", Arr({target_row})}});
  return {{"identity", Obj({{"active_publication_generation", Int(1)}, {"application_start_id", Text("start-1")},
                            {"cell_id", Text("cell-1")}, {"control_management_mode", Text("component_lifecycle")},
                            {"graph_revision", Text(kGraphId)}, {"retained_bundle_id", Text(kBundleId)},
                            {"schema_version", Text("manyforge.execution_identity.v3")}})},
          {"targets", Obj({{"schema_version", Text("manyforge.execution_targets.v5")}, {"components", Arr({component})}})}};
}

/// The view the run start reads: the Applied binding (the L2
/// ProgramBindingDocument) and the host's `targets` read, both built from
/// their canonical JSON.
[[nodiscard]] std::unique_ptr<ProgramBindingView> ReadBinding() {
  namespace jv = link::json_view;
  flatbuffers::FlatBufferBuilder binding;
  binding.Finish(jv::FromJson(binding, jv::TableIndex("ProgramBindingDocument"), BindingValue()));
  flatbuffers::FlatBufferBuilder targets;
  // The members the fixture leaves out, completed (shared.fbs GripperTargetCommand).
  targets.Finish(jv::FromJson(targets, jv::TableIndex("TargetsReply"), Obj(Completed("TargetsReply", Targets()))));
  auto read = ProgramBindingView::Read(*flatbuffers::GetRoot<link::ProgramBindingDocument>(binding.GetBufferPointer()),
                                       flatbuffers::GetRoot<link::TargetsReply>(targets.GetBufferPointer()), 3U);
  if (auto *found = std::get_if<std::unique_ptr<ProgramBindingView>>(&read))
    return std::move(*found);
  ADD_FAILURE() << "the fixture Program Binding does not read";
  return nullptr;
}

[[nodiscard]] Object Joint(const char *name, const double position) {
  return {{"joint_name", Text(name)}, {"position_rad", Num(position)}};
}

[[nodiscard]] Object JointMove() {
  // test_production_ports.py `_joint_inputs`: `_motion_inputs` (with its
  // base frame), a joint goal.
  return {{"target", Target("robot.1", "arm.command")},
          {"base_frame", FrameOf("robot.1", "base")},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target("robot.1", "arm.command")}})},
          {"goal", Arr({CanonicalValue(Joint("shoulder", -1.2)), CanonicalValue(Joint("elbow", 1.0))})},
          {"velocity_scale", Num(0.5)},
          {"collision_rules", Arr({})}};
}

[[nodiscard]] Object PoseMove() {
  return {{"target", Target("robot.1", "arm.command")},
          {"base_frame", FrameOf("robot.1", "base")},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target("robot.1", "arm.command")}})},
          {"goal", Obj({{"position_m", Arr({Num(0.1), Num(0.0), Num(0.2)})},
                        {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}})},
          {"target_mode", Text("absolute")},
          {"velocity_scale", Num(0.5)},
          {"collision_rules", Arr({})}};
}

/// The interrupt move's parameters: the ordinary motion plus the interrupt
/// fields the captured Program carries.
[[nodiscard]] Object InterruptMove(const char *node_id) {
  // An interrupt move has no target mode and its goal is a stored pose with
  // its frame (node_parameters.fbs MotionMoveUntilSignalParameters,
  // MotionProbeSearchParameters; StoredPose `frame_ref` required): the
  // robot's base frame.
  Object parameters = PoseMove();
  std::erase_if(parameters, [](const auto &member) { return member.first == "target_mode"; });
  for (auto &[name, value] : parameters)
    if (name == "goal") {
      Object goal = value.as_object();
      goal.emplace_back("frame_ref", Obj({{"kind", Text("target_frame")}, {"frame", FrameOf("robot.1", "base")}}));
      value = CanonicalValue(std::move(goal));
    }
  parameters.emplace_back("stop_mode", Text("soft_on_path"));
  parameters.emplace_back("priority", Int(0));
  parameters.emplace_back("on_signal", Text("success"));
  if (std::string(node_id) == "motion.probe_search")
    for (auto &[name, value] : parameters)
      if (name == "collision_rules")  // one member, replaced (never a second one)
        value = Arr({Obj({{"rule_id", Text("tip_on_part")},
                          {"a", Arr({Obj({{"kind", Text("active_tcp_contact_bodies")}})})},
                          {"b", Arr({Obj({{"kind", Text("scene_object")}, {"scene_resource_id", Text("part.7")}})})},
                          {"contact", Obj({{"max_penetration_m", Num(0.002)}, {"end_from_fraction", Num(0.8)}})}})});
  return parameters;
}

[[nodiscard]] const Object &PayloadOf(const CanonicalValue &operation) {
  return Member(Member(operation.as_object(), "participants").as_array().at(0).as_object(), "payload").as_object();
}

/// The preview's typed operation as L1 carries it (null when none).
[[nodiscard]] CanonicalValue OperationOf(const std::optional<intent::OperationIntent> &operation) {
  return operation.has_value() ? OperationJson(*operation) : CanonicalValue();
}

[[nodiscard]] Object Without(Object payload, const std::set<std::string> &names) {
  std::erase_if(payload, [&names](const auto &member) { return names.contains(member.first); });
  return payload;
}

/// One preview's world: the captured store, the catalog rules, the binding
/// and the node's capture. The rig makes the node's own execution request
/// with the same binding.
struct PreviewWorld {
  explicit PreviewWorld(const char *node_id, Object parameters, const std::string &id = "move")
      : view(ReadBinding()),
        store(OpenStore(Program({Key(NodeOutcomeKey(id), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone))),
                                 Key("speed", "float64", KeyAccess::kReadWrite, Num(0.5))}))) {
    leaf.inputs.kind = params::KindOf(node_id).value_or(link::NodeParameters::NONE);
    leaf.inputs.node_instance_id = id;
    leaf.inputs.parameters = TypedParameters(node_id, std::move(parameters));
  }

  [[nodiscard]] NodePreviewRequest Request() const {
    NodePreviewRequest request;
    request.request_key = kKey;
    request.program_run_id = 7U;
    request.program_revision = kRevisionId;
    request.program_binding_id = kBindingId;
    request.node_instance_id = leaf.inputs.node_instance_id;
    request.node_attempt_id = 1U;
    return request;
  }

  [[nodiscard]] std::variant<NodePreviewOutcome, TypedError> Preview(const NodePreviewRequest &request) {
    return PreviewNode(NodePreviewCapture{*store, CatalogParameterRules::Build(), *view, leaf}, request);
  }

  std::unique_ptr<ProgramBindingView> view;
  std::unique_ptr<ValueStore> store;
  LeafCapture leaf;
};

/// The payload the node's own execution submit carries, with the same
/// binding; none (and a test failure) when the node sent no submit.
[[nodiscard]] std::optional<Object> Executed(ProgramBindingView &view, const char *node_id, const Object &parameters,
                                             const std::string &id) {
  Rig rig({Key(NodeOutcomeKey(id), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)))});
  rig.services.binding = &view;
  auto action = rig.Make(node_id, parameters, id);
  auto context = rig.Context(id);
  const LeafStep entered = action->Enter(context);
  if (!entered.running()) {
    ADD_FAILURE() << "the node did not start: "
                  << (entered.failure().has_value() ? ErrorJson(*entered.failure()) : std::string("no failure"));
    return std::nullopt;
  }
  if (context.sent.empty() || context.Last().command != "submit") {
    ADD_FAILURE() << "the node sent no submit";
    return std::nullopt;
  }
  const CanonicalValue &operation = Member(context.Last().members, "operation");
  const CanonicalValue *participants = operation.is_object() ? operation.find_object_member("participants") : nullptr;
  if (participants == nullptr || !participants->is_array() || participants->as_array().empty()) {
    ADD_FAILURE() << "the submit names no participant";
    return std::nullopt;
  }
  return Member(participants->as_array().front().as_object(), "payload").as_object();
}

// KEEP-AS-REFERENCE test_production_ports.py::test_node_preview_uses_the_execution_motion_builder_exactly
// Partial: the joint and pose variants. The Python port's wire form of the
// per-joint limit rows is the host's and is not applied here; the preview
// payload is compared with the execution payload as built.
TEST(NodePreview, PreviewUsesTheExecutionMotionBuilderExactly) {
  struct Case {
    const char *node_id;
    Object parameters;
  };
  for (const Case &kase : {Case{"motion.move_to_joint_target", JointMove()}, Case{"motion.move_to_pose", PoseMove()}}) {
    SCOPED_TRACE(kase.node_id);
    PreviewWorld world(kase.node_id, kase.parameters);
    const auto executed_payload = Executed(*world.view, kase.node_id, kase.parameters, "move");
    ASSERT_TRUE(executed_payload.has_value());
    const Object &executed = *executed_payload;
    const std::size_t values_before = world.store->CurrentValues().size();
    const auto previewed = world.Preview(world.Request());
    ASSERT_TRUE(std::holds_alternative<NodePreviewOutcome>(previewed));
    const NodePreviewOutcome &exact = std::get<NodePreviewOutcome>(previewed);
    ASSERT_FALSE(exact.unavailable.has_value());
    EXPECT_EQ(exact.node_id, kase.node_id);
    EXPECT_EQ(exact.target, Target("robot.1", "arm.command"));
    const CanonicalValue operation = OperationOf(exact.operation);
    const Object &payload = PayloadOf(operation);
    EXPECT_NE(Member(payload, "move_id"), Member(executed, "move_id"));
    EXPECT_EQ(Without(payload, {"move_id"}), Without(executed, {"move_id"}));
    EXPECT_EQ(Member(Member(operation.as_object(), "request_context").as_object(), "request_key"), Text(kKey));
    EXPECT_EQ(world.store->CurrentValues().size(), values_before);  // nothing written
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_node_preview_refuses_unbound_runs_and_non_motion_nodes
// Partial: a non-motion node has no preview (unavailable, not a request), and
// a motion whose goal frame the Program Binding does not name is refused.
// The unbound run is the run starter's (no node preview exists before a run
// is bound), not checked here.
TEST(NodePreview, PreviewRefusesNonMotionNodesAndUnboundFrames) {
  {
    PreviewWorld world("logic.set_value", {{"key", Text("speed")}, {"value", Num(0.7)}});
    const auto previewed = world.Preview(world.Request());
    ASSERT_TRUE(std::holds_alternative<NodePreviewOutcome>(previewed));
    const NodePreviewOutcome &outcome = std::get<NodePreviewOutcome>(previewed);
    ASSERT_TRUE(outcome.unavailable.has_value());
    EXPECT_EQ(outcome.unavailable->code(), codes::kNodeMotionPreviewUnsupported);
  }
  {
    Object parameters = PoseMove();
    for (auto &[name, value] : parameters)
      if (name == "goal")
        value = Obj({{"position_m", Arr({Num(0.1), Num(0.0), Num(0.2)})},
                     {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})},
                     {"frame_ref", Obj({{"kind", Text("target_frame")}, {"frame", FrameOf("ghost", "tcp")}})}});
    PreviewWorld world("motion.move_to_pose", parameters);
    const auto previewed = world.Preview(world.Request());
    ASSERT_TRUE(std::holds_alternative<TypedError>(previewed));
    const TypedError &refused = std::get<TypedError>(previewed);
    EXPECT_EQ(refused.code(), "program_node_preview_input_invalid");
    EXPECT_EQ(refused.reason(), std::optional<ErrorReason>(ErrorReason::execution_would_refuse));
    // The cause is the motion's own refusal: the goal frame is not one the
    // captured Program Binding carries (run_starter.cpp: the binding's
    // `owner_request_failed`, reason `binding_invalid`; a cause carries no
    // details, OD-547 (3)).
    ASSERT_NE(refused.cause(), nullptr);
    EXPECT_EQ(refused.cause()->code()->string_view(), "owner_request_failed");
    EXPECT_EQ(refused.cause()->reason(), std::optional<ErrorReason>(ErrorReason::binding_invalid));
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_interrupt_move_preview_keeps_the_original_node_context
// The interrupt move's preview keeps its node context: the same payload as its
// execution (apart from the move id), no action span, and the node's own
// execution scope (added for an interrupt move only, node_preview.cpp).
TEST(NodePreview, InterruptMovePreviewKeepsTheOriginalNodeContext) {
  for (const char *node_id : {"motion.move_until_signal", "motion.probe_search"}) {
    SCOPED_TRACE(node_id);
    const Object parameters = InterruptMove(node_id);
    PreviewWorld world(node_id, parameters, "search");
    Rig rig({Key(NodeOutcomeKey("search"), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)))});
    rig.services.binding = world.view.get();
    auto action = rig.Make(node_id, parameters, "search");
    auto context = rig.Context("search");
    ASSERT_TRUE(action->Enter(context).running());
    const Object &executed_participant = Member(Member(context.Last().members, "operation").as_object(), "participants").as_array().at(0).as_object();
    const auto previewed = world.Preview(world.Request());
    ASSERT_TRUE(std::holds_alternative<NodePreviewOutcome>(previewed));
    const NodePreviewOutcome &outcome = std::get<NodePreviewOutcome>(previewed);
    ASSERT_FALSE(outcome.unavailable.has_value());
    const CanonicalValue operation = OperationOf(outcome.operation);
    const Object &participant = Member(operation.as_object(), "participants").as_array().at(0).as_object();
    EXPECT_EQ(Without(Member(participant, "payload").as_object(), {"move_id"}),
              Without(Member(executed_participant, "payload").as_object(), {"move_id"}));
    EXPECT_TRUE(Member(participant, "action_span").is_null());
    EXPECT_EQ(Member(participant, "execution_scope"), Member(executed_participant, "execution_scope"));
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test
