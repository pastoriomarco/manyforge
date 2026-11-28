// S2.8 step 2, fourth pass (areas "Node semantics" and "Request sending"):
// the binding residue of manyforge_behavior/tests/test_production_ports.py:
// pick-place planning (intent, output, phase motions, pick offsets), native
// motion results through MotionAction's result mapping, the frame read, the
// deployment identity at the planning node, and the legacy TCP role. The
// binding is the engine's real view (run_starter.cpp), read from the fixture
// copied from the other files. A fake link answers by hand; no sleep.

#include "node_action_test_support.hpp"

#include "manyforge_program_engine/catalog_rules.hpp"
#include "manyforge_program_engine/run_starter.hpp"

#include <cmath>
#include <set>
#include <string>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

[[nodiscard]] std::string Digest(const char c) { return "sha256:" + std::string(64, c); }
const std::string kBindingId = Digest('a');
const std::string kBundleId = Digest('b');
const std::string kGraphId = Digest('c');
const std::string kSchemaId = Digest('e');
const std::string kRevisionId = Digest('d');

[[nodiscard]] KeyDeclaration OutcomeKeyOf(const std::string &id = "n1") {
  return Key(NodeOutcomeKey(id), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)));
}

/// Set `name` to `value` in an object (added when absent).
void Set(Object &object, const std::string &name, CanonicalValue value) {
  for (auto &[member, slot] : object)
    if (member == name) {
      slot = std::move(value);
      return;
    }
  object.emplace_back(name, std::move(value));
}

[[nodiscard]] CanonicalValue FrameOf(const std::string &component, const std::string &frame) {
  return Obj({{"component_id", Text(component)}, {"frame_id", Text(frame)}});
}

[[nodiscard]] CanonicalValue Preset(const std::string &name, const double value) {
  return Obj({{"name", Text(name)},
              {"master_position", Num(value)},
              {"coordinates", Arr({Obj({{"source_coordinate_name", Text("finger_joint")}, {"position", Num(value)}})})}});
}

/// The tool's descriptor: linear metres, released 0.8 (open), grasp 0.1 (closed).
[[nodiscard]] Object Descriptor(const std::string &coordinate = "linear_m") {
  return {{"schema_version", Text("manyforge.manual_control_gripper_descriptor.v5")},
          {"controllable_component_id", Text("tool.1")},
          {"command_target_id", Text("gripper.command")},
          {"target", Obj({{"component_id", Text("tool.1")}, {"command_target_id", Text("gripper.command")}})},
          {"source_kind", Text("model_role")},
          {"coordinate_kind", Text(coordinate)},
          {"unit", Text(coordinate == "angular_rad" ? "rad" : "m")},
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
          {"named_presets", Arr({Preset("released", 0.8), Preset("grasp", 0.1)})}};
}

[[nodiscard]] Object Identity(const std::string &graph = kGraphId) {
  return {{"cell_id", Text("cell-1")}, {"graph_revision", Text(graph)}, {"retained_bundle_id", Text(kBundleId)}};
}

[[nodiscard]] Object Targets(const Object &descriptor, const Object &identity) {
  const CanonicalValue command = Obj({{"command_schema_id", Text("gripper.command_position")},
                                      {"command_schema_revision", Text(kSchemaId)},
                                      {"target_descriptor", CanonicalValue(descriptor)}});
  const CanonicalValue target_row = Obj({{"command_target_id", Text("gripper.command")},
                                         {"operation_capability_id", Text("tool.gripper.command")},
                                         {"presentation", Text("gripper")},
                                         {"command", command}});
  const CanonicalValue component = Obj({{"controllable_component_id", Text("tool.1")}, {"targets", Arr({target_row})}});
  return {{"identity", CanonicalValue(identity)},
          {"targets", Obj({{"schema_version", Text("manyforge.execution_targets.v5")}, {"components", Arr({component})}})}};
}

[[nodiscard]] CanonicalValue BindingValue() {
  const CanonicalValue schema = Obj({{"command_schema_id", Text("gripper.command_position")},
                                     {"command_schema_revision", Text(kSchemaId)}});
  const auto frame_row = [](const std::string &component, const std::string &frame) {
    return Obj({{"reference", FrameOf(component, frame)}, {"model_instance_id", Text("model." + component)}});
  };
  const CanonicalValue arm = Obj({{"target", Target("robot.1", "arm.command")},
                                  {"capability_bindings", Arr({Obj({{"capability_id", Text("execution.trajectory.execute")}}),
                                                               Obj({{"capability_id", Text("execution.reset")}}),
                                                               Obj({{"capability_id", Text("execution.stop.soft")}})})},
                                  {"frame_references", Arr({FrameOf("robot.1", "base"), FrameOf("robot.1", "tcp")})},
                                  {"collision_body_references",
                                   Arr({Obj({{"component_id", Text("robot.1")}, {"collision_body_id", Text("tool_collision")}})})},
                                  {"pneumatic_io", CanonicalValue()}});
  const CanonicalValue tool = Obj({{"target", Target("tool.1", "gripper.command")},
                                   {"capability_bindings", Arr({Obj({{"capability_id", Text("tool.gripper.command")}, {"command_schema", schema}})})},
                                   {"frame_references", Arr({FrameOf("tool.1", "tcp"), FrameOf("tool.1", "tip")})},
                                   {"collision_body_references", Arr({})},
                                   {"pneumatic_io", CanonicalValue()}});
  const CanonicalValue output = Obj({{"reference", Obj({{"component_id", Text("io.2")}, {"signal_name", Text("valve.a")}})},
                                     {"value_type", Text("bool")},
                                     {"direction", Text("output")},
                                     {"transition_capability", Text("sampled_only")}});
  return Obj({{"program_binding_id", Text(kBindingId)},
              {"program_revision", Text(kRevisionId)},
              {"graph_revision", Text(kGraphId)},
              {"retained_bundle_id", Text(kBundleId)},
              {"frame_bindings", Arr({frame_row("robot.1", "base"), frame_row("robot.1", "tcp"), frame_row("tool.1", "tcp"),
                                      frame_row("tool.1", "tip")})},
              {"collision_body_bindings",
               Arr({Obj({{"reference", Obj({{"component_id", Text("robot.1")}, {"collision_body_id", Text("tool_collision")}})}})})},
              {"target_bindings", Arr({arm, tool})},
              {"signal_bindings",
               Arr({output, Obj({{"reference", Obj({{"component_id", Text("io.3")}, {"signal_name", Text("part")}})},
                                 {"value_type", Text("bool")},
                                 {"direction", Text("input")},
                                 {"transition_capability", Text("sampled_only")}})})}});
}


struct Bench {
  explicit Bench(std::vector<KeyDeclaration> keys = {}, const Object &targets = Targets(Descriptor(), Identity()))
      : view(Read(targets)), rig(std::move(keys)) {
    rig.services.binding = view.get();
  }

  static std::unique_ptr<ProgramBindingView> Read(const Object &targets) {
    auto read = ProgramBindingView::Read(BindingValue(), targets, 3U);
    if (auto *found = std::get_if<std::unique_ptr<ProgramBindingView>>(&read))
      return std::move(*found);
    ADD_FAILURE() << "the fixture Program Binding does not read";
    return nullptr;
  }

  std::unique_ptr<ProgramBindingView> view;
  Rig rig;
};

[[nodiscard]] const CanonicalValue &M(const OutgoingRequest &request, const std::string_view name) {
  return Member(request.members, name);
}

[[nodiscard]] const CanonicalValue *FindMember(const Object &object, const std::string_view name) {
  for (const auto &[member, value] : object)
    if (member == name)
      return &value;
  return nullptr;
}

/// The Python port's pick sequence inputs (`_pick_inputs`), in engine form.
[[nodiscard]] Object PickInputs(const std::string &policy = "pause_for_operator") {
  const auto envelope = [](const std::vector<double> &lo, const std::vector<double> &hi) {
    return Obj({{"position_min_m", Arr({Num(lo[0]), Num(lo[1]), Num(lo[2])})},
                {"position_max_m", Arr({Num(hi[0]), Num(hi[1]), Num(hi[2])})},
                {"orientation_rpy_min_deg", Arr({Num(0.0), Num(0.0), Num(0.0)})},
                {"orientation_rpy_max_deg", Arr({Num(0.0), Num(0.0), Num(0.0)})}});
  };
  return {{"target", Target("robot.1", "arm.command")},
          {"tool_target", Target("tool.1", "gripper.command")},
          {"base_frame", FrameOf("robot.1", "base")},
          {"tcp_endpoint", Obj({{"kind", Text("entry")}, {"target", Target("robot.1", "arm.command")},
                                {"frame", FrameOf("robot.1", "tcp")}})},
          {"carrier_frame_ref", FrameOf("robot.1", "tcp")},
          {"selected_object_id", Text("graspable")},
          {"synthesis", Obj({{"pick_offset_envelope", envelope({0.0, 0.0, 0.0}, {0.0, 0.0, 0.0})},
                             {"approach_offset_envelope", envelope({0.0, 0.0, 0.05}, {0.0, 0.0, 0.10})}})},
          {"planner", Obj({{"optimize", Text("best_of_n")}, {"n", Int(3)}})},
          {"motion_options", Obj({})},
          {"tool_position", Obj({{"kind", Text("linear_m")}, {"value_m", Num(0.0)}})},
          {"tool_max_effort", Obj({{"kind", Text("linear_newton")}, {"value_n", Num(8.0)}})},
          {"tool_command_duration_s", Num(0.5)},
          {"tool_completion_timeout_s", Num(30.0)},
          {"output_key", Text("pick_plan")},
          {"collision_rules",
           Arr({Obj({{"rule_id", Text("grasp")}, {"leg", Text("descend")},
                     {"a", Arr({Obj({{"kind", Text("active_tcp_contact_bodies")}})})},
                     {"b", Arr({Obj({{"kind", Text("scene_object")}, {"scene_resource_id", Text("graspable")}})})},
                     {"contact", Obj({{"max_penetration_m", Num(0.002)}, {"end_from_fraction", Num(0.8)}})}}),
                Obj({{"rule_id", Text("lift")}, {"leg", Text("retreat")},
                     {"a", Arr({Obj({{"kind", Text("attached_object")}, {"component_id", Text("tool.1")}})})},
                     {"b", Arr({Obj({{"kind", Text("scene_object")}, {"scene_resource_id", Text("table")}})})},
                     {"release", Obj({{"release_evidence_mode", Text("binary_contact")}})}})})},
          {"no_feasible_plan_policy", Text(policy)}};
}

/// A wire pose (`x_m`, `y_m`, `z_m`; x, y, z, w) at (x, y, z).
[[nodiscard]] CanonicalValue WirePose(const double x, const double y, const double z) {
  return Obj({{"position_m", Obj({{"x_m", Num(x)}, {"y_m", Num(y)}, {"z_m", Num(z)}})},
              {"orientation", Obj({{"x", Num(0.0)}, {"y", Num(0.0)}, {"z", Num(0.0)}, {"w", Num(1.0)}})}});
}

/// A planned pick job for `sequence_id`, every pose at (0.4, 0, 0.2)
/// (production_ports.py `_PickPlaceTransport`'s planned result).
[[nodiscard]] Object PlannedPickJob(const std::string &sequence_id) {
  const CanonicalValue pose = WirePose(0.4, 0.0, 0.2);
  Object planning{{"schema_version", Text("manyforge.pick_place_planning_result.v1")},
                  {"sequence_id", Text(sequence_id)},
                  {"kind", Text("pick")},
                  {"selected_object_id", Text("graspable")},
                  {"status", Text("planned")},
                  {"attempted_candidate_count", Int(1)},
                  {"reports", Arr({})},
                  {"plan", Obj({{"approach_motion", Obj({{"kind", Text("pose_goal")}, {"goal", pose}})},
                                {"descend_motion", Obj({{"kind", Text("cartesian_path")}, {"waypoints", Arr({pose, pose})}})},
                                {"retreat_motion", Obj({{"kind", Text("cartesian_path")}, {"waypoints", Arr({pose, pose})}})}})}};
  return {{"planning_job", Obj({{"job_id", Text(sequence_id)}, {"kind", Text("pick")}, {"state", Text("done")},
                                {"planning_result", Obj(std::move(planning))}})}};
}

/// Whether any member name in a value contains `needle`.
[[nodiscard]] bool HasMemberNameContaining(const CanonicalValue &value, const std::string &needle) {
  if (value.is_object()) {
    for (const auto &[name, member] : value.as_object()) {
      if (name.find(needle) != std::string::npos)
        return true;
      if (HasMemberNameContaining(member, needle))
        return true;
    }
  } else if (value.is_array()) {
    for (const auto &item : value.as_array())
      if (HasMemberNameContaining(item, needle))
        return true;
  }
  return false;
}

// --- Pick-place planning (production_ports.py pick-place cases). ---

// KEEP-AS-REFERENCE test_production_ports.py::test_pick_planning_assembles_portable_intent_without_prepared_authority
// The reference in full: the portable output (approach, descend and retreat
// poses in the base frame, the pick and retreat poses, the selected object,
// the tool position), the intent's synthesis defaults, each leg's collision
// rules (the descend's grasp rule and the retreat's lift rule with its
// release), the tool command's schema revision, four distinct request keys,
// each leg's execution scope and action span, no prepared authority in the
// intent, and the job released after its result.
TEST(PickPlanning, PickPlanningAssemblesPortableIntentWithoutPreparedAuthority) {
  Bench bench({Key("pick_plan", "pick_planning_result")});
  auto action = bench.rig.Make("planning.plan_pick_sequence", PickInputs(), "plan-pick");
  auto context = bench.rig.Context("plan-pick");
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "plan_pick");
  const Object &intent = M(context.Last(), "intent").as_object();
  const std::string sequence_id = Member(intent, "sequence_id").as_string();

  const LeafStep done = action->Resume(context, ResultOf(context.LastRef(), PlannedPickJob(sequence_id)));
  EXPECT_TRUE(done.succeeded());

  // The portable output, written at the output key.
  const CanonicalValue output = std::get<CanonicalValue>(bench.rig.store->Read("pick_plan"));
  const CanonicalValue base = FrameOf("robot.1", "base");
  const CanonicalValue frame_ref = Obj({{"kind", Text("target_frame")}, {"frame", base}});
  const CanonicalValue pose = Obj({{"frame_ref", frame_ref},
                                   {"position_m", Arr({Num(0.4), Num(0.0), Num(0.2)})},
                                   {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}});
  EXPECT_EQ(output, Obj({{"approach_pose", pose},
                         {"descend_path", Arr({pose, pose})},
                         {"pick_pose", pose},
                         {"retreat_path", Arr({pose, pose})},
                         {"retreat_pose", pose},
                         {"selected_object_id", Text("graspable")},
                         {"tool_position", Obj({{"kind", Text("linear_m")}, {"value_m", Num(0.0)}})}}));

  // The intent's synthesis defaults.
  EXPECT_FALSE(FindMember(intent, "selected_runtime_object_id") != nullptr);
  const Object &synthesis = Member(intent, "synthesis").as_object();
  EXPECT_EQ(Member(synthesis, "base_tool_orientation_rpy_deg"), Arr({Num(180.0), Num(0.0), Num(0.0)}));
  EXPECT_EQ(Member(synthesis, "maximum_candidate_count"), Int(4096));

  // Each leg's collision rules, and no runtime object in any leg.
  const auto leg_payload = [&](const std::string &phase) -> const Object & {
    return Member(Member(Member(intent, phase + "_operation").as_object(), "participants").as_array().at(0).as_object(), "payload").as_object();
  };
  EXPECT_EQ(Member(leg_payload("approach"), "collision_rules"), Arr({}));
  EXPECT_EQ(Member(leg_payload("descend"), "collision_rules"),
            Arr({Obj({{"rule_id", Text("grasp")},
                      {"a", Arr({Obj({{"kind", Text("active_tcp_contact_bodies")}})})},
                      {"b", Arr({Obj({{"kind", Text("scene_object")}, {"scene_resource_id", Text("graspable")}})})},
                      {"contact", Obj({{"max_penetration_m", Num(0.002)}, {"end_from_fraction", Num(0.8)}})}})}));
  const CanonicalValue &lift = Member(leg_payload("retreat"), "collision_rules");
  ASSERT_EQ(lift.as_array().size(), 1U);
  EXPECT_EQ(Member(lift.as_array()[0].as_object(), "rule_id"), Text("lift"));
  EXPECT_EQ(Member(Member(lift.as_array()[0].as_object(), "release").as_object(), "release_evidence_mode"),
            Text("binary_contact"));
  for (const std::string phase : {"approach", "descend", "retreat"})
    EXPECT_EQ(Member(leg_payload(phase), "runtime_object_bindings"), Arr({}));

  // The tool command's schema revision, from the Program Binding.
  EXPECT_EQ(Member(Member(Member(Member(intent, "tool_operation").as_object(), "participants").as_array().at(0).as_object(), "payload").as_object(),
                   "command_schema_revision"),
            Text(kSchemaId));

  // Four distinct request keys; each participant's scope and span.
  std::set<std::string> keys;
  for (const std::string phase : {"approach", "descend", "tool", "retreat"}) {
    const Object &operation = Member(intent, phase + "_operation").as_object();
    keys.insert(Member(Member(operation, "request_context").as_object(), "request_key").as_string());
    const Object &participant = Member(operation, "participants").as_array().at(0).as_object();
    EXPECT_EQ(Member(participant, "execution_scope"),
              Obj({{"node_instance_id", Text("plan-pick")}, {"node_attempt_id", Int(1)}}));
    EXPECT_EQ(Member(Member(participant, "action_span").as_object(), "node_instance_id"),
              Text("plan-pick/" + phase));
  }
  EXPECT_EQ(keys.size(), 4U);
  EXPECT_FALSE(HasMemberNameContaining(CanonicalValue(intent), "prepared"));

  // The job is released after its result (the Python port's acknowledge).
  ASSERT_FALSE(bench.rig.after.requests.empty());
  EXPECT_EQ(bench.rig.after.requests.back().command, "release_planning_job");
}

// KEEP-AS-REFERENCE test_production_ports.py::test_pick_place_cartesian_phases_keep_exact_corners_and_deployment_timing
// Partial: the Python helper takes three waypoints; the engine's pick-place
// legs are two-waypoint paths. The corners are exact (zero blend) and the
// deployment's cartesian timing is not sent (no speed mode).
TEST(PickPlanning, PickPlaceCartesianPhasesKeepExactCornersAndDeploymentTiming) {
  Bench bench({Key("pick_plan", "pick_planning_result")});
  auto action = bench.rig.Make("planning.plan_pick_sequence", PickInputs(), "plan-pick");
  auto context = bench.rig.Context("plan-pick");
  ASSERT_TRUE(action->Enter(context).running());
  const Object &intent = M(context.Last(), "intent").as_object();
  for (const std::string phase : {"descend", "retreat"}) {
    const Object &motion = Member(Member(Member(Member(intent, phase + "_operation").as_object(), "participants").as_array().at(0).as_object(), "payload").as_object(), "motion").as_object();
    EXPECT_EQ(Member(motion, "blend_radii_m"), Arr({Num(0.0), Num(0.0)}));
    EXPECT_EQ(FindMember(motion, "speed_mode"), nullptr);
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_pick_place_phase_motion_preserves_qualified_tcp_endpoint
// The phase motions carry the qualified TCP endpoint as authored, with no
// legacy frame role. The wire model's round trip is the Python package's.
TEST(PickPlanning, PickPlacePhaseMotionPreservesQualifiedTcpEndpoint) {
  Object inputs = PickInputs();
  const CanonicalValue endpoint = Obj({{"kind", Text("entry")}, {"target", Target("tool.1", "gripper.command")},
                                       {"frame", FrameOf("tool.1", "tcp")}});
  for (auto &[name, value] : inputs)
    if (name == "tcp_endpoint")
      value = endpoint;
  Bench bench({Key("pick_plan", "pick_planning_result")});
  auto action = bench.rig.Make("planning.plan_pick_sequence", inputs, "pick-endpoint");
  auto context = bench.rig.Context("pick-endpoint");
  ASSERT_TRUE(action->Enter(context).running());
  const Object &intent = M(context.Last(), "intent").as_object();
  for (const std::string phase : {"approach", "descend", "retreat"}) {
    const Object &payload = Member(Member(Member(intent, phase + "_operation").as_object(), "participants").as_array().at(0).as_object(), "payload").as_object();
    EXPECT_EQ(Member(payload, "tcp_endpoint"), endpoint);
    EXPECT_EQ(FindMember(payload, "tcp_frame_role_id"), nullptr);
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_pick_offset_object_key_is_bound_to_the_selected_object_on_descend
// The runtime object of a pick offset is bound to the selected object on the
// descend leg only; naming a second runtime object is refused before any
// request.
TEST(PickPlanning, PickOffsetObjectKeyIsBoundToTheSelectedObjectOnDescend) {
  Object inputs = PickInputs();
  for (auto &[name, value] : inputs)
    if (name == "synthesis") {
      Object synthesis = value.as_object();
      Set(synthesis, "pick_offset_reference", Obj({{"type", Text("runtime_object")}, {"runtime_object_id", Text("selected_object")}}));
      value = CanonicalValue(synthesis);
    }
  Bench bench({Key("pick_plan", "pick_planning_result")});
  auto action = bench.rig.Make("planning.plan_pick_sequence", inputs, "plan-pick-object-offset");
  auto context = bench.rig.Context("plan-pick-object-offset");
  ASSERT_TRUE(action->Enter(context).running());
  const Object &intent = M(context.Last(), "intent").as_object();
  EXPECT_EQ(Member(intent, "selected_runtime_object_id"), Text("selected_object"));
  EXPECT_EQ(Member(Member(Member(Member(intent, "descend_operation").as_object(), "participants").as_array().at(0).as_object(), "payload").as_object(),
                   "runtime_object_bindings"),
            Arr({Obj({{"runtime_object_id", Text("selected_object")}, {"scene_resource_id", Text("graspable")}})}));
  for (const std::string phase : {"approach", "retreat"})
    EXPECT_EQ(Member(Member(Member(Member(intent, phase + "_operation").as_object(), "participants").as_array().at(0).as_object(), "payload").as_object(),
                     "runtime_object_bindings"),
              Arr({}));

  // A second runtime object is refused before any request.
  for (auto &[name, value] : inputs)
    if (name == "synthesis") {
      Object synthesis = value.as_object();
      Set(synthesis, "approach_offset_reference", Obj({{"type", Text("runtime_object")}, {"runtime_object_id", Text("another_object")}}));
      value = CanonicalValue(synthesis);
    }
  Bench second({Key("pick_plan", "pick_planning_result")});
  auto refused = second.rig.Make("planning.plan_pick_sequence", inputs, "plan-pick-two-objects");
  auto refused_context = second.rig.Context("plan-pick-two-objects");
  const LeafStep step = refused->Enter(refused_context);
  ASSERT_TRUE(step.failed());
  EXPECT_NE(step.failure()->message.find("more than one runtime object"), std::string::npos);
  EXPECT_TRUE(refused_context.sent.empty());
}

// KEEP-AS-REFERENCE test_production_ports.py::test_pick_offsets_accept_cell_and_other_robot_frames_like_motion_references
// A pick offset names a cell frame, or another robot's frame that the
// Program Binding carries; a frame it does not carry is refused before any
// request, with the binding's message.
TEST(PickPlanning, PickOffsetsAcceptCellAndOtherRobotFramesLikeMotionReferences) {
  Object inputs = PickInputs();
  for (auto &[name, value] : inputs)
    if (name == "synthesis") {
      Object synthesis = value.as_object();
      Set(synthesis, "pick_offset_reference", Obj({{"type", Text("cell_frame")}}));
      Set(synthesis, "approach_offset_reference",
          Obj({{"type", Text("component_frame")}, {"frame", FrameOf("tool.1", "tcp")}}));
      value = CanonicalValue(synthesis);
    }
  Bench bench({Key("pick_plan", "pick_planning_result")});
  auto action = bench.rig.Make("planning.plan_pick_sequence", inputs, "plan-pick-offsets");
  auto context = bench.rig.Context("plan-pick-offsets");
  ASSERT_TRUE(action->Enter(context).running());
  const Object &synthesis = Member(M(context.Last(), "intent").as_object(), "synthesis").as_object();
  EXPECT_EQ(Member(synthesis, "pick_offset_reference"), Obj({{"type", Text("cell_frame")}}));
  EXPECT_EQ(Member(synthesis, "approach_offset_reference"),
            Obj({{"type", Text("component_frame")}, {"frame", FrameOf("tool.1", "tcp")}}));

  for (auto &[name, value] : inputs)
    if (name == "synthesis") {
      Object synthesis_inputs = value.as_object();
      Set(synthesis_inputs, "approach_offset_reference",
          Obj({{"type", Text("component_frame")}, {"frame", FrameOf("unbound_robot", "tcp")}}));
      value = CanonicalValue(synthesis_inputs);
    }
  Bench second({Key("pick_plan", "pick_planning_result")});
  auto unbound = second.rig.Make("planning.plan_pick_sequence", inputs, "plan-pick-unbound-offset");
  auto unbound_context = second.rig.Context("plan-pick-unbound-offset");
  const LeafStep step = unbound->Enter(unbound_context);
  ASSERT_TRUE(step.failed());
  EXPECT_NE(step.failure()->message.find("absent from the Program Binding"), std::string::npos);
  EXPECT_TRUE(unbound_context.sent.empty());
}

// KEEP-AS-REFERENCE test_production_ports.py::test_stale_native_deployment_fails_before_dispatch
// Covered at the run start, where the runner refused (its port's `bind`):
// ProgramRunStarter::Build refuses a host whose targets read names another
// graph or bundle than the captured Program Binding ("native execution owner
// and captured Program deployment disagree", run_starter.cpp Build), before
// the binding view, the tree or any node exists, so no request can be sent
// (test_run_starter.cpp RunStarterBuild.AHostServingAnotherDeploymentRefusesAtBuild).
// The runner's later per-node re-reads of the host identity have no engine
// equivalent (D17): the identity is the run start's read, and it cannot
// change during a run (an Apply is refused while a run is in progress,
// apply_orchestration.py `require_no_run`). A bench view read from a stale
// identity is a state the run start never builds, so it is not run here.

// --- Native motion results (production_ports.py native motion cases). ---

[[nodiscard]] Object MovePose() {
  return {{"target", Target("robot.1", "arm.command")},
          {"base_frame", FrameOf("robot.1", "base")},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target("robot.1", "arm.command")}})},
          {"goal", Obj({{"position_m", Arr({Num(0.1), Num(0.0), Num(0.2)})},
                        {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}})},
          {"target_mode", Text("absolute")},
          {"velocity_scale", Num(1.0)},
          {"acceleration_scale", Num(1.0)},
          {"per_joint_dynamics_limits", Obj({})},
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

/// A motion's stopped result as the host sends it (execution_host_surface_engine.cpp
/// MotionEnd): the `interrupted` outcome, the stopped operation (Stop event
/// 11, its participant with the terminal error when it has one) and that
/// terminal error.
[[nodiscard]] CanonicalValue::Object StoppedResult(const CanonicalValue &terminal_error = CanonicalValue()) {
  Object participant{{"state", Text("stopped")}, {"terminal_error", terminal_error}};
  Object result{{"outcome", Text("interrupted")},
                {"operation", Obj({{"operation_id", Int(4)},
                                   {"operation_revision", Int(3)},
                                   {"state", Text("stopped")},
                                   {"stop_event_id", Int(11)},
                                   {"participants", Arr({CanonicalValue(std::move(participant))})}})}};
  if (!terminal_error.is_null())
    result.emplace_back("terminal_error", terminal_error);
  return result;
}

/// The operation's pushed recovery assessment (F4) of `recovery_class`.
[[nodiscard]] CanonicalValue::Object StopAssessment(const std::string &recovery_class) {
  const Object operation = StoppedResult();
  return {{"operation", Member(operation, "operation")}, {"operation_id", Int(4)},
          {"recovery_assessment", Obj({{"recovery_class", Text(recovery_class)}, {"stop_event_id", Int(11)},
                                       {"execution_state", Text("Stopped")},
                                       {"status", Text("action_required")}})}};
}

// KEEP-AS-REFERENCE test_production_ports.py::test_native_motion_stop_projects_exact_operator_recovery_policy
// The operator's Stop ends the move interrupted, not failed, with
// `operation_stopped`; its reason carries the Stop event id and the
// operator Stop's authored failure policy (the Python port's metadata), and
// no active Stop id.
TEST(NativeMotionResults, NativeMotionStopProjectsExactOperatorRecoveryPolicy) {
  Bench bench({OutcomeKeyOf()});
  auto action = bench.rig.Make("motion.move_to_pose", MovePose());
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_TRUE(action->Resume(context, FactOf(context.LastRef(), std::string(el::kFactOperationAssessment),
                                             StopAssessment("ordinary_operator_stop")))
                  .running());
  const LeafStep step = action->Resume(context, ResultOf(context.LastRef(), StoppedResult()));
  ASSERT_TRUE(step.interrupted());
  EXPECT_FALSE(step.failed());
  EXPECT_EQ(step.failure()->code, "operation_stopped");
  const CanonicalValue *stop_event = FindMember(step.failure()->details, "stop_event_id");
  ASSERT_NE(stop_event, nullptr);
  EXPECT_EQ(*stop_event, Int(11));
  EXPECT_EQ(FindMember(step.failure()->details, "active_stop_id"), nullptr);
  EXPECT_EQ(*FindMember(step.failure()->details, "authored_failure_policy"), Text("pause_for_operator"));
  EXPECT_EQ(*FindMember(step.failure()->details, "authored_failure_policy_parameter"), Text("operator_stop_policy"));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_native_motion_program_stop_fails_with_its_cause_and_never_holds
// A Stop the Program's own configuration requested (`ordinary_program_stop`)
// is no operator hold: no authored failure policy, and the node is
// interrupted with the Stop's typed cause. Rows: the terminal codes
// interrupt_fault and carried_object_lost keep their code; a stop with no row
// error is `operation_stopped`.
TEST(NativeMotionResults, NativeMotionProgramStopFailsWithItsCauseAndNeverHolds) {
  struct Case {
    CanonicalValue terminal_error;
    std::string code;
  };
  const std::vector<Case> cases{
      {Obj({{"code", Text("interrupt_fault")}, {"message", Text("Global interrupt rule matched")},
             {"details", Obj({{"reason", Text("io_global_rule_fault_terminal")}, {"rule_id", Text("part_lost_guard")}})}}),
       "interrupt_fault"},
      {Obj({{"code", Text("carried_object_lost")}, {"message", Text("The carried object was lost from its grasp")},
             {"details", Obj({{"reason", Text("carried_object_lost")}})}}),
       "carried_object_lost"},
      {CanonicalValue(), "operation_stopped"},
  };
  for (const Case &kase : cases) {
    SCOPED_TRACE(kase.code);
    Bench bench({OutcomeKeyOf()});
    auto action = bench.rig.Make("motion.move_to_pose", MovePose());
    auto context = bench.rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_TRUE(action->Resume(context, FactOf(context.LastRef(), std::string(el::kFactOperationAssessment),
                                               StopAssessment("ordinary_program_stop")))
                    .running());
    const LeafStep step = action->Resume(context, ResultOf(context.LastRef(), StoppedResult(kase.terminal_error)));
    ASSERT_TRUE(step.interrupted());
    EXPECT_EQ(step.failure()->code, kase.code);
    EXPECT_EQ(FindMember(step.failure()->details, "authored_failure_policy"), nullptr);
    EXPECT_EQ(FindMember(step.failure()->details, "authored_failure_policy_parameter"), nullptr);
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_native_motion_clean_collision_stop_fails_with_its_collision_cause
// A collision Stop that contained cleanly (`runtime_collision`) ends the move
// interrupted with the typed cause and its details, and no authored failure
// policy.
TEST(NativeMotionResults, NativeMotionCleanCollisionStopFailsWithItsCollisionCause) {
  Bench bench({OutcomeKeyOf()});
  auto action = bench.rig.Make("motion.move_to_pose", MovePose());
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_TRUE(action->Resume(context, FactOf(context.LastRef(), std::string(el::kFactOperationAssessment),
                                             StopAssessment("runtime_collision")))
                  .running());
  const LeafStep step = action->Resume(
      context,
      ResultOf(context.LastRef(),
               StoppedResult(Obj({{"code", Text("execution_aborted")},
                                  {"message", Text("Runtime collision containment stopped the operation")},
                                  {"details", Obj({{"reason", Text("runtime_collision_fault")}})}}))));
  ASSERT_TRUE(step.interrupted());
  EXPECT_EQ(step.failure()->code, "execution_aborted");
  const CanonicalValue *reason = FindMember(step.failure()->details, "reason");
  ASSERT_NE(reason, nullptr);
  EXPECT_EQ(*reason, Text("runtime_collision_fault"));
  EXPECT_EQ(FindMember(step.failure()->details, "authored_failure_policy"), nullptr);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_accepted_native_motion_recovery_releases_the_obsolete_task
// Not ported (no equivalent at the node): the operator's recovery and the
// release of the obsolete task belong to the run owner's recover path
// (operations.recover). The node's own close of an ending interrupted move is
// covered by test_ref2_test_production_ports.cpp's close cases.

// --- Frame read (production_ports.py express_pose). ---

// KEEP-AS-REFERENCE test_production_ports.py::test_frame_transform_query_forwards_both_frames_and_names_owner_refusals
// Partial: the engine has no frame-transform node (express_pose). Its frame
// read, the model's get_frame_pose, sends the frame it names and answers the
// cell-frame pose in the Python port's shape. The transform's refusal reason
// is the owner's and is not run here.
TEST(FrameRead, FrameReadForwardsItsFrameAndAnswersTheCellFramePose) {
  // The pose is written to the node's `output_key` (node_catalog.yaml), a
  // `stored_pose` key (OD-412 (2): Get frame pose writes a stored pose).
  Bench bench({Key("pose", "stored_pose")});
  auto action = bench.rig.Make("model.get_frame_pose",
                               {{"target", Target("tool.1", "gripper.command")},
                                {"frame", FrameOf("tool.1", "tcp")},
                                {"output_key", Text("pose")}},
                               "bounds");
  auto context = bench.rig.Context("bounds");
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "query_target");
  const Object &query = Member(context.Last().members, "query").as_object();
  EXPECT_EQ(Member(query, "kind"), Text("frame_pose"));
  EXPECT_EQ(Member(query, "frame"), FrameOf("tool.1", "tcp"));
  const LeafStep done = action->Resume(
      context, ResultOf(context.LastRef(),
                        {{"target_observation",
                          Obj({{"value", Obj({{"position_m", Obj({{"x_m", Num(1.0)}, {"y_m", Num(2.0)}, {"z_m", Num(3.0)}})},
                                              {"orientation", Obj({{"x", Num(0.0)}, {"y", Num(0.0)}, {"z", Num(0.0)}, {"w", Num(1.0)}})}})}})}}));
  ASSERT_TRUE(done.succeeded());
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(bench.rig.store->Read("pose")));
  const CanonicalValue written = std::get<CanonicalValue>(bench.rig.store->Read("pose"));
  EXPECT_EQ(written, Obj({{"frame_ref", Obj({{"kind", Text("cell_frame")}})},
                          {"position_m", Arr({Num(1.0), Num(2.0), Num(3.0)})},
                          {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}}));
}

// --- Legacy TCP role (production_ports.py motion_start_rejects_legacy_tcp_frame_role). ---

// KEEP-AS-REFERENCE test_production_ports.py::test_motion_start_rejects_legacy_tcp_frame_role_before_submission
// Fails by reading: the refusal is the Python Program validator's
// (manyforge_behavior/manyforge_behavior/program.py:3261), and the engine's
// catalog ignores a top-level parameter it does not declare
// (catalog_rules.cpp:344-347), so the legacy `tcp_frame_role` is accepted
// by the catalog check and sent by the node.
TEST(LegacyTcpRole, MotionStartRejectsLegacyTcpFrameRoleBeforeSubmission) {
  const CanonicalValue catalog = Obj({
      {"api_version", Text("manyforge.node_catalog.v4")},
      {"entries",
       Arr({Obj({{"id", Text("motion.move_to_pose")},
                 {"parameters",
                  Arr({Obj({{"id", Text("target")}, {"schema", Obj({{"type", Text("object")}, {"additional_properties", Flag(true)}})}}),
                       Obj({{"id", Text("tcp_endpoint")}, {"schema", Obj({{"type", Text("object")}, {"additional_properties", Flag(true)}})}}),
                       Obj({{"id", Text("goal")}, {"schema", Obj({{"type", Text("object")}, {"additional_properties", Flag(true)}})}})})},
                 {"required_capabilities", Arr({})},
                 {"execution", Obj({{"awaits_result", Flag(true)}, {"cancellable", Flag(true)}, {"owner_api", Text("kernel.operation")}})}})})},
  });
  auto read = CatalogParameterRules::FromCatalog(catalog);
  ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const CatalogParameterRules>>(read));
  const auto rules = std::get<std::shared_ptr<const CatalogParameterRules>>(read);
  auto store = OpenStore(Program({}));
  Object parameters = MovePose();
  parameters.emplace_back("tcp_frame_role", Text("tcp"));
  const auto problem = rules->Check("motion.move_to_pose", parameters, *store);
  EXPECT_TRUE(problem.has_value());
}

}  // namespace
}  // namespace manyforge::program_engine::test
