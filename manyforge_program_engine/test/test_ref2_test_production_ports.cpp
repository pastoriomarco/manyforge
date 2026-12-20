// S2.8 step 2 (reference-test port, areas "Request sending" and "Node
// semantics"): the request content of manyforge_behavior/tests/
// test_production_ports.py, on the engine's node actions (node_actions.cpp)
// with the engine's real Program Binding view (run_starter.cpp
// ProgramBindingView::Read), read from the fixture binding below. The
// binding fixture is the one test_run_starter.cpp builds, cut to the cell
// the Python port's _context() names. A fake link answers by hand; no sleep.
// The split of this area: _b holds the set-TCP, pneumatic, scene commit,
// planning, preview and motion/control result cases.

#include "operation_oracle_support.hpp"
#include <manyforge_link_schema/schema_json.hpp>

#include "manyforge_program_engine/run_starter.hpp"

#include <cmath>
#include <set>
#include <string>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

/// `_DIGEST_A`: the Program Binding's identity; `_DIGEST_B`: the retained
/// bundle; `_DIGEST_C`: the graph; `_DIGEST_E`: the gripper's command schema.
[[nodiscard]] std::string Digest(const char c) { return "sha256:" + std::string(64, c); }
const std::string kBindingId = Digest('a');
const std::string kBundleId = Digest('b');
const std::string kGraphId = Digest('c');
const std::string kSchemaId = Digest('e');
const std::string kRevisionId = Digest('d');

[[nodiscard]] KeyDeclaration OutcomeKeyOf(const std::string &id = "n1") {
  return Key(NodeOutcomeKey(id), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)));
}

/// A frame reference as the Program Binding names it (`{component_id, frame_id}`).
[[nodiscard]] CanonicalValue FrameOf(const std::string &component, const std::string &frame) {
  return Obj({{"component_id", Text(component)}, {"frame_id", Text(frame)}});
}

/// The gripper's command descriptor (production_ports.py `_preset_transport`):
/// named presets released 0.8, grasp 0.1, open 0.2, closed 0.3; `open` is
/// released and `closed` is grasp.
[[nodiscard]] CanonicalValue GripperDescriptor(const std::string &coordinate = "angular_rad") {
  const CanonicalValue schema = Obj({{"command_schema_id", Text("gripper.command_position")},
                                     {"command_schema_revision", Text(kSchemaId)}});
  const auto preset = [&](const std::string &name, const double value) {
    return Obj({{"name", Text(name)},
                {"master_position", Num(value)},
                {"coordinates", Arr({Obj({{"source_coordinate_name", Text("finger_joint")}, {"position", Num(value)}})})}});
  };
  return Obj({{"schema_version", Text("manyforge.manual_control_gripper_descriptor.v5")},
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
              {"contracts", Obj({{"command_schema", schema}})},
              {"named_presets", Arr({preset("released", 0.8), preset("grasp", 0.1), preset("open", 0.2),
                                     preset("closed", 0.3)})}});
}

/// The Program Binding (the captured form run_starter.cpp reads): the robot's
/// arm, the tool's gripper with its command schema, the frames of both, the
/// touch body and the tool's holder rod, and optionally one spring slider of
/// the tool.
[[nodiscard]] CanonicalValue BindingValue(const bool spring_slider = false) {
  const CanonicalValue schema = Obj({{"command_schema_id", Text("gripper.command_position")},
                                     {"command_schema_revision", Text(kSchemaId)}});
  const auto frame_row = [](const std::string &component, const std::string &frame) {
    return Obj({{"reference", FrameOf(component, frame)},
                {"compiled_frame_name", Text(component + "/" + frame)},
                {"model_instance_id", Text("model." + component)},
                {"model_revision", Text("revision")}});
  };
  const auto body_ref = [](const std::string &component, const std::string &body) {
    return Obj({{"component_id", Text(component)}, {"collision_body_id", Text(body)}});
  };
  const auto body_row = [&body_ref](const std::string &component, const std::string &body) {
    return Obj({{"reference", body_ref(component, body)},
                {"compiled_collision_body_names", Arr({})},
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
  const CanonicalValue arm = target_row(
      Target("robot.1", "arm.command"),
      Arr({capability_row("execution.trajectory.execute"), capability_row("execution.reset"),
           capability_row("execution.stop.soft")}),
      Arr({FrameOf("robot.1", "base"), FrameOf("robot.1", "tcp")}), Arr({body_ref("robot.1", "tool_collision")}));
  const CanonicalValue tool = target_row(Target("tool.1", "gripper.command"),
                                         Arr({capability_row("tool.gripper.command", schema)}),
                                         Arr({FrameOf("tool.1", "tcp"), FrameOf("tool.1", "tip")}),
                                         Arr({body_ref("tool.1", "holder_rod")}));
  Object binding{
      {"api_version", Text("manyforge.program_binding.v1")},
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
      {"collision_body_bindings", Arr({body_row("robot.1", "tool_collision"), body_row("tool.1", "holder_rod")})},
      {"target_bindings", Arr({arm, tool})},
      {"signal_bindings", Arr({})}};
  if (spring_slider)
    binding.emplace_back("collision_rule_spring_sliders",
                         Arr({Obj({{"body", body_ref("tool.1", "holder_rod")}, {"axis", Arr({Num(0.0), Num(0.0), Num(1.0)})},
                                       {"stroke_m", Num(0.02)}, {"max_compression_step_m", Num(0.002)}})}));
  return CanonicalValue(std::move(binding));
}

/// The targets read of the run start: the cell's identity and the tool's
/// command target with its descriptor. An empty `descriptor` leaves the
/// tool with no command target.
[[nodiscard]] Object TargetsReply(const std::optional<CanonicalValue> &descriptor = GripperDescriptor()) {
  Object identity{{"active_publication_generation", Int(1)}, {"application_start_id", Text("start-1")},
                  {"cell_id", Text("cell-1")}, {"control_management_mode", Text("component_lifecycle")},
                  {"graph_revision", Text(kGraphId)}, {"retained_bundle_id", Text(kBundleId)},
                  {"schema_version", Text("manyforge.execution_identity.v1")}};
  CanonicalValue::Array targets;
  if (descriptor.has_value()) {
    const CanonicalValue schema = Obj({{"command_schema_id", Text("gripper.command_position")},
                                       {"command_schema_revision", Text(kSchemaId)}});
    Object command{{"command_schema_id", Text("gripper.command_position")},
                   {"command_schema_revision", Text(kSchemaId)},
                   // Required members of shared.fbs GripperTargetCommand (the rest completed).
                   {"manual_control", Obj({{"program_binding_id", Text(kBindingId)}, {"program_revision", Text(kRevisionId)}})},
                   {"target", Target("tool.1", "gripper.command")},
                   {"target_descriptor", *descriptor}};
    (void)schema;
    targets.push_back(Obj({{"availability", Obj({{"command_eligible", Flag(true)}, {"reason", CanonicalValue()}})},
                           {"controllable_component_id", Text("tool.1")},
                           {"targets", Arr({Obj({{"command_target_id", Text("gripper.command")},
                                                 {"operation_capability_id", Text("tool.gripper.command")},
                                                 {"presentation", Text("gripper")},
                                                 {"command", CanonicalValue(std::move(command))}})})}}));
  }
  return {{"identity", CanonicalValue(std::move(identity))},
          {"targets", Obj({{"schema_version", Text("manyforge.execution_targets.v5")},
                           {"components", CanonicalValue(std::move(targets))}})}};
}

/// A bench: one Rig whose binding is the Program Binding read at its start.
struct Bench {
  explicit Bench(std::vector<KeyDeclaration> keys = {}, const Object &targets = TargetsReply(),
                 const bool spring_slider = false)
      : view(Read(BindingValue(spring_slider), targets)), rig(std::move(keys)) {
    rig.services.binding = view.get();
  }

  /// The view the run start reads: the Applied binding (the L2
  /// ProgramBindingDocument) and the host's `targets` read, both built from
  /// their canonical JSON.
  static std::unique_ptr<ProgramBindingView> Read(const CanonicalValue &binding, const Object &targets) {
    namespace jv = link::json_view;
    flatbuffers::FlatBufferBuilder document;
    document.Finish(jv::FromJson(document, jv::TableIndex("ProgramBindingDocument"), binding));
    flatbuffers::FlatBufferBuilder reply;
    // The members the fixture leaves out, completed (the gripper arm's
    // GripperResource and the descriptor's members the view does not read).
    reply.Finish(jv::FromJson(reply, jv::TableIndex("TargetsReply"), Obj(Completed("TargetsReply", targets))));
    auto read = ProgramBindingView::Read(*flatbuffers::GetRoot<link::ProgramBindingDocument>(document.GetBufferPointer()),
                                         flatbuffers::GetRoot<link::TargetsReply>(reply.GetBufferPointer()), 3U);
    if (auto *found = std::get_if<std::unique_ptr<ProgramBindingView>>(&read))
      return std::move(*found);
    ADD_FAILURE() << "the fixture Program Binding does not read";
    return nullptr;
  }

  std::unique_ptr<ProgramBindingView> view;
  Rig rig;
};

[[nodiscard]] const CanonicalValue &M(const SentRequest &request, const std::string_view name) {
  return Member(request.members, name);
}

/// `members.operation` of a submit.
[[nodiscard]] const Object &OperationOf(const SentRequest &request) {
  return M(request, "operation").as_object();
}

/// The one participant of an operation.
[[nodiscard]] const Object &ParticipantOf(const SentRequest &request) {
  return Member(OperationOf(request), "participants").as_array().at(0).as_object();
}

/// The participant's payload (the node's motion, gripper or set-TCP payload).
[[nodiscard]] const Object &PayloadOf(const SentRequest &request) {
  return Member(ParticipantOf(request), "payload").as_object();
}

[[nodiscard]] const Object &MotionOf(const SentRequest &request) {
  return Member(PayloadOf(request), "motion").as_object();
}

[[nodiscard]] const Object &ScopeOf(const SentRequest &request) {
  return Member(ParticipantOf(request), "execution_scope").as_object();
}

/// The member `name` of an object, or nullptr when it is absent.
using manyforge::link::schema_json::FindMember;

/// `_motion_inputs()` of the Python port, in the engine's parameter form.
[[nodiscard]] Object RelativeMove() {
  return {{"target", Target("robot.1", "arm.command")},
          {"base_frame", FrameOf("robot.1", "base")},
          {"tcp_endpoint", Obj({{"kind", Text("entry")},
                                {"target", Target("robot.1", "arm.command")},
                                {"frame", FrameOf("robot.1", "tcp")}})},
          {"goal", Obj({{"position_m", Arr({Num(0.0), Num(0.0), Num(0.1)})},
                        {"orientation", Obj({{"rpy_deg", Arr({Num(180.0), Num(0.0), Num(0.0)})}})}})},
          {"target_mode", Text("relative")},
          {"target_reference", Obj({{"type", Text("scene_resource")}, {"scene_resource_id", Text("graspable")}})},
          {"offset_reference", Obj({{"type", Text("component_frame")}, {"frame", FrameOf("robot.1", "base")}})},
          {"velocity_scale", Num(0.4)},
          {"acceleration_scale", Num(0.4)},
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

/// `_absolute_inputs("motion.move_to_pose", ...)`: the goal in the cell, with
/// an optional goal frame.
[[nodiscard]] Object AbsoluteMove(const std::optional<CanonicalValue> &goal_frame = std::nullopt) {
  Object parameters = RelativeMove();
  for (auto &[name, value] : parameters)
    if (name == "target_mode")
      value = Text("absolute");
  // The references are omittable, never null (node_parameters.fbs
  // MotionMoveToPoseParameters): an absolute move leaves them out.
  std::erase_if(parameters, [](const auto &member) {
    return member.first == "target_reference" || member.first == "offset_reference";
  });
  Object goal{{"position_m", Arr({Num(0.1), Num(0.0), Num(0.2)})},
              {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}};
  if (goal_frame.has_value())
    goal.emplace_back("frame_ref", *goal_frame);
  for (auto &[name, value] : parameters)
    if (name == "goal")
      value = CanonicalValue(std::move(goal));
  return parameters;
}

/// `parameters` (an AbsoluteMove) for `node_id`: an interrupt move
/// (motion.move_until_signal, motion.probe_search) has no target mode, no
/// references, no automatic retry or preemption members, no blend zone
/// (Probe search has none; the cases send none to either), and its goal
/// is a stored pose with its frame (node_parameters.fbs
/// MotionMoveUntilSignalParameters, MotionProbeSearchParameters; StoredPose
/// `frame_ref` required): the robot's base frame, which sends no goal frame
/// reference. Other kinds keep `parameters`.
[[nodiscard]] Object ForKind(const std::string &node_id, Object parameters) {
  if (node_id != "motion.move_until_signal" && node_id != "motion.probe_search")
    return parameters;
  std::erase_if(parameters, [](const auto &member) {
    for (const std::string_view absent :
         {"target_mode", "target_reference", "offset_reference", "per_joint_dynamics_limits", "automatic_retries",
          "automatic_retry_delay_s", "preemption_priority", "preempted_result", "blend_zone_m"})
      if (member.first == absent)
        return true;
    return false;
  });
  for (auto &[name, value] : parameters)
    if (name == "goal") {
      Object goal = value.as_object();
      goal.emplace_back("frame_ref", Obj({{"kind", Text("target_frame")}, {"frame", FrameOf("robot.1", "base")}}));
      value = CanonicalValue(std::move(goal));
    }
  return parameters;
}

/// One waypoint of a cartesian path (`_absolute_inputs`' pose).
[[nodiscard]] CanonicalValue Waypoint(const double x, const std::optional<CanonicalValue> &frame = std::nullopt) {
  Object pose{{"position_m", Arr({Num(x), Num(0.0), Num(0.2)})},
              {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}};
  if (frame.has_value())
    pose.emplace_back("frame_ref", *frame);
  return CanonicalValue(std::move(pose));
}

/// The path motion's parameters (`_absolute_inputs("motion.follow_cartesian_path", ...)`).
[[nodiscard]] Object CartesianMove(CanonicalValue::Array path) {
  Object parameters = AbsoluteMove();
  Object without_goal;
  for (auto &[name, value] : parameters)
    if (name != "goal")
      without_goal.emplace_back(name, value);
  without_goal.emplace_back("path", CanonicalValue(std::move(path)));
  without_goal.emplace_back("max_translation_step_m", Num(0.005));
  without_goal.emplace_back("max_rotation_step_rad", Num(0.05));
  without_goal.emplace_back("max_angular_speed_rad_s", Num(0.5));
  without_goal.emplace_back("max_linear_acceleration_mps2", Num(0.5));
  without_goal.emplace_back("max_angular_acceleration_rad_s2", Num(2.5));
  without_goal.emplace_back("fallback_policy", Text("fail_closed"));
  without_goal.emplace_back("blend_radius_m", Num(0.01));
  return without_goal;
}

[[nodiscard]] Object LineSettings() {
  return {{"max_translation_step_m", Num(0.002)},
          {"max_rotation_step_rad", Num(0.02)},
          {"max_angular_speed_rad_s", Num(0.4)},
          {"max_linear_acceleration_mps2", Num(0.3)},
          {"max_angular_acceleration_rad_s2", Num(1.0)}};
}

/// `_RELEASE_SENT` of the Python port: the release the owner receives.
[[nodiscard]] Object ReleaseSent() {
  return {{"release_evidence_mode", Text("signed_penetration")},
          {"enforce_max_start_penetration", Flag(true)},
          {"max_start_penetration_m", Num(0.0)},
          {"min_release_progress_m", Num(0.0)},
          {"release_tolerance_m", Num(1e-5)},
          {"require_strictly_decreasing_penetration", Flag(true)},
          {"require_separation_by_end", Flag(true)},
          {"allow_recontact", Flag(false)}};
}

[[nodiscard]] CanonicalValue TipA() { return Arr({Obj({{"kind", Text("active_tcp_contact_bodies")}})}); }
[[nodiscard]] CanonicalValue TipB() {
  return Arr({Obj({{"kind", Text("scene_object")}, {"scene_resource_id", Text("part.7")}})});
}

// --- Motion request content (production_ports.py motion cases). ---

// KEEP-AS-REFERENCE test_production_ports.py::test_relative_pose_submission_uses_capture_and_preserves_direct_references
TEST(MotionRequest, RelativePoseSubmissionUsesCaptureAndPreservesDirectReferences) {
  Bench bench({OutcomeKeyOf()});
  Rig &rig = bench.rig;
  auto action = rig.Make("motion.move_to_pose", RelativeMove());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  const auto &submit = context.Last();
  EXPECT_EQ(submit.command, "submit");
  EXPECT_EQ(Member(submit.element, "kind"), Text("target"));
  EXPECT_EQ(Member(OperationOf(submit), "program_binding_id"), Text(kBindingId));
  EXPECT_TRUE(Member(OperationOf(submit), "expected_scene_revision").is_null());
  EXPECT_EQ(Member(ParticipantOf(submit), "target"), Target("robot.1", "arm.command"));
  EXPECT_EQ(Member(ScopeOf(submit), "node_instance_id"), Text("n1"));
  EXPECT_EQ(Member(ScopeOf(submit), "node_attempt_id"), Int(1));
  const Object &payload = PayloadOf(submit);
  EXPECT_EQ(Member(payload, "target_mode"), Text("relative"));
  EXPECT_EQ(Member(payload, "target_reference"),
            Obj({{"type", Text("scene_resource")}, {"scene_resource_id", Text("graspable")}}));
  EXPECT_EQ(Member(payload, "offset_reference"),
            Obj({{"type", Text("component_frame")}, {"frame", FrameOf("robot.1", "base")}}));
  // rpy 180 degrees about x: the quaternion's x is 1.
  const auto &orientation = Member(Member(MotionOf(submit), "goal").as_object(), "orientation").as_object();
  EXPECT_NEAR(Member(orientation, "x").as_number(), 1.0, 1e-9);
  EXPECT_EQ(FindMember(payload, "goal_frame_reference"), nullptr);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_absolute_goal_frame_is_forwarded_as_one_goal_frame_reference
TEST(MotionRequest, AbsoluteGoalFrameIsForwardedAsOneGoalFrameReference) {
  struct Row {
    std::optional<CanonicalValue> frame;
    std::optional<CanonicalValue> expected;
  };
  const std::vector<Row> cases{
      {std::nullopt, std::nullopt},
      {Obj({{"kind", Text("target_frame")}, {"frame", FrameOf("robot.1", "base")}}), std::nullopt},
      {Obj({{"kind", Text("cell_frame")}}), Obj({{"type", Text("cell_frame")}})},
      {Obj({{"kind", Text("scene_resource")}, {"scene_resource_id", Text("fixture")}}),
       Obj({{"type", Text("scene_resource")}, {"scene_resource_id", Text("fixture")}})},
      {Obj({{"kind", Text("target_frame")}, {"frame", FrameOf("robot.1", "tcp")}}),
       Obj({{"type", Text("component_frame")}, {"frame", FrameOf("robot.1", "tcp")}})},
      {Obj({{"kind", Text("target_frame")}, {"frame", FrameOf("tool.1", "tcp")}}),
       Obj({{"type", Text("component_frame")}, {"frame", FrameOf("tool.1", "tcp")}})},
  };
  for (const auto &kase : cases) {
    SCOPED_TRACE(kase.frame.has_value() ? "frame row" : "no frame");
    {
      Bench bench({OutcomeKeyOf()});
      auto action = bench.rig.Make("motion.move_to_pose", AbsoluteMove(kase.frame));
      auto context = bench.rig.Context();
      ASSERT_TRUE(action->Enter(context).running());
      const Object &payload = PayloadOf(context.Last());
      EXPECT_EQ(Member(payload, "target_mode"), Text("absolute"));
      if (kase.expected.has_value())
        EXPECT_EQ(Member(payload, "goal_frame_reference"), *kase.expected);
      else
        EXPECT_EQ(FindMember(payload, "goal_frame_reference"), nullptr);
      EXPECT_EQ(Member(Member(MotionOf(context.Last()), "goal").as_object(), "position_m"),
                Obj({{"x_m", Num(0.1)}, {"y_m", Num(0.0)}, {"z_m", Num(0.2)}}));
    }
    {
      Bench bench({OutcomeKeyOf()});
      CanonicalValue::Array path;
      const std::optional<CanonicalValue> waypoint_frame = kase.frame;
      path.push_back(Waypoint(0.1, waypoint_frame));
      path.push_back(Waypoint(0.2, waypoint_frame));
      auto action = bench.rig.Make("motion.follow_cartesian_path", CartesianMove(std::move(path)));
      auto context = bench.rig.Context();
      ASSERT_TRUE(action->Enter(context).running());
      const Object &payload = PayloadOf(context.Last());
      if (kase.expected.has_value())
        EXPECT_EQ(Member(payload, "goal_frame_reference"), *kase.expected);
      else
        EXPECT_EQ(FindMember(payload, "goal_frame_reference"), nullptr);
      EXPECT_EQ(Member(Member(MotionOf(context.Last()), "waypoints").as_array().at(0).as_object(), "position_m"),
                Obj({{"x_m", Num(0.1)}, {"y_m", Num(0.0)}, {"z_m", Num(0.2)}}));
    }
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_goal_frames_the_owner_cannot_take_fail_before_submission
TEST(MotionRequest, GoalFramesTheOwnerCannotTakeFailBeforeSubmission) {
  {
    Bench bench({OutcomeKeyOf()});
    auto action = bench.rig.Make(
        "motion.follow_cartesian_path",
        CartesianMove({Waypoint(0.1, Obj({{"kind", Text("cell_frame")}})),
                       Waypoint(0.2, Obj({{"kind", Text("target_frame")}, {"frame", FrameOf("robot.1", "base")}}))}));
    auto context = bench.rig.Context();
    const LeafStep step = action->Enter(context);
    ASSERT_TRUE(step.failed());
    EXPECT_EQ(step.failure()->code(), "owner_request_failed");
    EXPECT_EQ(step.failure()->reason(), std::optional<ErrorReason>(ErrorReason::binding_invalid));
    const auto *details = step.failure()->error().details_as_owner_state();
    ASSERT_NE(details, nullptr);
    ASSERT_NE(details->problem(), nullptr);
    EXPECT_EQ(details->problem()->path()->string_view(), "path");
    EXPECT_EQ(details->problem()->problem(), link::ProblemKind::mismatch);
    EXPECT_TRUE(context.sent.empty());
  }
  {
    Bench bench({OutcomeKeyOf()});
    Object parameters = RelativeMove();
    for (auto &[name, value] : parameters)
      if (name == "goal")
        value = Obj({{"position_m", Arr({Num(0.0), Num(0.0), Num(0.1)})},
                     {"orientation", Obj({{"rpy_deg", Arr({Num(180.0), Num(0.0), Num(0.0)})}})},
                     {"frame_ref", Obj({{"kind", Text("cell_frame")}})}});
    auto action = bench.rig.Make("motion.move_to_pose", parameters);
    auto context = bench.rig.Context();
    const LeafStep step = action->Enter(context);
    ASSERT_TRUE(step.failed());
    EXPECT_EQ(step.failure()->code(), "owner_request_failed");
    EXPECT_EQ(step.failure()->reason(), std::optional<ErrorReason>(ErrorReason::binding_invalid));
    const auto *details = step.failure()->error().details_as_owner_state();
    ASSERT_NE(details, nullptr);
    ASSERT_NE(details->problem(), nullptr);
    EXPECT_EQ(details->problem()->path()->string_view(), "goal.frame_ref");
    EXPECT_EQ(details->problem()->problem(), link::ProblemKind::mismatch);
    EXPECT_TRUE(context.sent.empty());
  }
  {
    // The Program Binding has no ghost frame: refused before any request.
    Bench bench({OutcomeKeyOf()});
    auto action = bench.rig.Make(
        "motion.move_to_pose",
        AbsoluteMove(Obj({{"kind", Text("target_frame")}, {"frame", FrameOf("ghost", "tcp")}})));
    auto context = bench.rig.Context();
    const LeafStep step = action->Enter(context);
    ASSERT_TRUE(step.failed());
    EXPECT_EQ(step.failure()->code(), "owner_request_failed");
    EXPECT_EQ(step.failure()->reason(), std::optional<ErrorReason>(ErrorReason::binding_invalid));
    const auto *details = step.failure()->error().details_as_owner_state();
    ASSERT_NE(details, nullptr);
    ASSERT_NE(details->problem(), nullptr);
    EXPECT_EQ(details->problem()->path()->string_view(), "goal.frame_ref");
    EXPECT_EQ(details->problem()->problem(), link::ProblemKind::missing);
    EXPECT_TRUE(context.sent.empty());
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_cartesian_blend_radii_take_the_waypoint_override_else_the_node_default
TEST(MotionRequest, CartesianBlendRadiiTakeTheWaypointOverrideElseTheNodeDefault) {
  Object parameters = CartesianMove({Waypoint(0.1), Waypoint(0.2), Waypoint(0.3)});
  for (auto &[name, value] : parameters)
    if (name == "path") {
      CanonicalValue::Array path = value.as_array();
      CanonicalValue::Object second = path[1].as_object();
      second.emplace_back("blend_radius_m", Num(0.03));
      path[1] = CanonicalValue(std::move(second));
      CanonicalValue::Object third = path[2].as_object();
      third.emplace_back("blend_radius_m", Num(0.0));
      path[2] = CanonicalValue(std::move(third));
      value = CanonicalValue(std::move(path));
    }
  Bench bench({OutcomeKeyOf()});
  auto action = bench.rig.Make("motion.follow_cartesian_path", parameters);
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const Object &motion = MotionOf(context.Last());
  EXPECT_EQ(Member(motion, "blend_radii_m"), Arr({Num(0.01), Num(0.03), Num(0.0)}));
  for (const auto &waypoint : Member(motion, "waypoints").as_array())
    EXPECT_EQ(waypoint.find_object_member("blend_radius_m"), nullptr);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_cartesian_speed_mode_is_sent_only_when_the_node_sets_cartesian_timing
TEST(MotionRequest, CartesianSpeedModeIsSentOnlyWhenTheNodeSetsCartesianTiming) {
  for (const std::string timing : {"", "constant_speed", "time_optimal"}) {
    SCOPED_TRACE("cartesian_timing=" + timing);
    Object parameters = CartesianMove({Waypoint(0.1), Waypoint(0.2)});
    if (!timing.empty())
      parameters.emplace_back("cartesian_timing", Text(timing));
    Bench bench({OutcomeKeyOf()});
    auto action = bench.rig.Make("motion.follow_cartesian_path", parameters);
    auto context = bench.rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const Object &motion = MotionOf(context.Last());
    if (timing.empty())
      EXPECT_EQ(FindMember(motion, "speed_mode"), nullptr);
    else
      EXPECT_EQ(Member(motion, "speed_mode"), Text(timing));
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_linear_pose_move_sends_a_pose_goal_with_its_line_settings
// (OD-341: the linear pose move stays a pose goal with its line settings.)
TEST(MotionRequest, LinearPoseMoveSendsAPoseGoalWithItsLineSettings) {
  for (const std::string timing : {"", "time_optimal"}) {
    SCOPED_TRACE("cartesian_timing=" + timing);
    Object parameters = RelativeMove();
    for (const auto &[name, value] : LineSettings())
      parameters.emplace_back(name, value);
    parameters.emplace_back("motion_type", Text("linear"));
    if (!timing.empty())
      parameters.emplace_back("cartesian_timing", Text(timing));
    Bench bench({OutcomeKeyOf()});
    auto action = bench.rig.Make("motion.move_to_pose", parameters);
    auto context = bench.rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const Object &motion = MotionOf(context.Last());
    EXPECT_EQ(Member(motion, "kind"), Text("pose_goal"));
    EXPECT_EQ(Member(motion, "motion_type"), Text("linear"));
    EXPECT_NE(FindMember(motion, "goal"), nullptr);
    for (const auto &[name, value] : LineSettings())
      EXPECT_EQ(Member(motion, name), value) << name;
    if (timing.empty())
      EXPECT_EQ(FindMember(motion, "speed_mode"), nullptr);
    else
      EXPECT_EQ(Member(motion, "speed_mode"), Text(timing));
    EXPECT_EQ(motion.size(), timing.empty() ? 8U : 9U);  // kind, goal, type, five lines, speed mode.
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_joint_pose_move_keeps_its_two_field_pose_goal
TEST(MotionRequest, JointPoseMoveKeepsItsTwoFieldPoseGoal) {
  for (const bool explicit_joint : {false, true}) {
    SCOPED_TRACE(explicit_joint ? "motion_type=joint" : "no motion_type");
    Object parameters = RelativeMove();
    for (const auto &[name, value] : LineSettings())
      parameters.emplace_back(name, value);
    parameters.emplace_back("cartesian_timing", Text("time_optimal"));
    if (explicit_joint)
      parameters.emplace_back("motion_type", Text("joint"));
    Bench bench({OutcomeKeyOf()});
    auto action = bench.rig.Make("motion.move_to_pose", parameters);
    auto context = bench.rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const Object &motion = MotionOf(context.Last());
    // `set(motion) == {"kind", "goal"}`: the members, in any order (an
    // object's members are kept in canonical order).
    std::set<std::string> names;
    for (const auto &member : motion)
      names.insert(member.first);
    EXPECT_EQ(names, (std::set<std::string>{"kind", "goal"}));
    EXPECT_EQ(motion.size(), 2U);
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_linear_pose_move_payload_reaches_the_owner
TEST(MotionRequest, LinearPoseMovePayloadReachesTheOwner) {
  Object parameters = RelativeMove();
  for (const auto &[name, value] : LineSettings())
    parameters.emplace_back(name, value);
  parameters.emplace_back("motion_type", Text("linear"));
  Bench bench({OutcomeKeyOf()});
  auto action = bench.rig.Make("motion.move_to_pose", parameters);
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const Object &payload = PayloadOf(context.Last());
  EXPECT_EQ(Member(MotionOf(context.Last()), "motion_type"), Text("linear"));
  EXPECT_EQ(Member(payload, "target_mode"), Text("relative"));
  EXPECT_EQ(FindMember(payload, "planner"), nullptr);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_motion_sends_its_collision_rules
TEST(MotionRequest, MotionSendsItsCollisionRules) {
  const CanonicalValue everything_else = Obj({{"rule_id", Text("everything_else")}, {"clearance_m", Num(0.0)}});
  const CanonicalValue tip_contact =
      Obj({{"rule_id", Text("tip")}, {"a", TipA()}, {"b", TipB()},
            {"contact", Obj({{"max_penetration_m", Num(0.002)}, {"end_from_fraction", Num(0.8)}})}});
  const CanonicalValue tip_empty_contact =
      Obj({{"rule_id", Text("tip")}, {"a", TipA()}, {"b", TipB()}, {"contact", Obj({})}});
  const CanonicalValue leave_release = Obj({{"rule_id", Text("leave")}, {"a", TipA()},
                                            {"b", TipB()}, {"release", Obj({})}});
  const CanonicalValue leave_binary =
      Obj({{"rule_id", Text("leave")}, {"a", TipA()}, {"b", TipB()},
           {"release", Obj({{"release_evidence_mode", Text("binary_contact")}})}});
  // The release a binary contact sends: no start-penetration check, no
  // strictly decreasing penetration, and zero tolerance.
  Object binary_sent = ReleaseSent();
  for (auto &[name, value] : binary_sent) {
    if (name == "release_evidence_mode")
      value = Text("binary_contact");
    if (name == "enforce_max_start_penetration" || name == "require_strictly_decreasing_penetration")
      value = Flag(false);
    if (name == "release_tolerance_m")
      value = Num(0.0);
  }
  struct Case {
    std::optional<CanonicalValue> authored;
    CanonicalValue sent;
  };
  const std::vector<Case> cases{
      {std::nullopt, Arr({})},
      {Arr({everything_else}), Arr({everything_else})},
      {Arr({tip_contact}), Arr({tip_contact})},
      {Arr({tip_empty_contact}), Arr({tip_empty_contact})},
      {Arr({leave_release}),
       Arr({Obj({{"rule_id", Text("leave")}, {"a", TipA()}, {"b", TipB()},
                 {"release", CanonicalValue(ReleaseSent())}})})},
      {Arr({leave_binary}),
       Arr({Obj({{"rule_id", Text("leave")}, {"a", TipA()}, {"b", TipB()},
                 {"release", CanonicalValue(binary_sent)}})})},
  };
  for (const auto &kase : cases) {
    Object parameters = RelativeMove();
    if (kase.authored.has_value())
      parameters.emplace_back("collision_rules", *kase.authored);
    Bench bench({OutcomeKeyOf()});
    auto action = bench.rig.Make("motion.move_to_pose", parameters);
    auto context = bench.rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const Object &payload = PayloadOf(context.Last());
    EXPECT_EQ(Member(payload, "collision_rules"), kase.sent);
    EXPECT_EQ(Member(payload, "runtime_object_bindings"), Arr({}));
    EXPECT_EQ(FindMember(payload, "contact_policy_id"), nullptr);
    EXPECT_EQ(FindMember(payload, "clearance_m"), nullptr);
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_motion_refuses_malformed_collision_rules_before_submission
// OD-499 (60) P8 (C7, as R4): the generated reader enforces the exclusive
// group (clearance_m, contact, release), so such a node is never made, let
// alone sent (the run's capture refuses its L2 form: test_od499_p8).
TEST(MotionRequest, MotionRefusesMalformedCollisionRulesBeforeSubmission) {
  Object parameters = RelativeMove();
  parameters.emplace_back(
      "collision_rules",
      Arr({Obj({{"rule_id", Text("tip")}, {"a", TipA()}, {"b", TipB()}, {"contact", Obj({})},
                {"clearance_m", Num(0.001)}})}));
  params::Parameters typed;
  const auto problem = params::FromCanonicalValue(*params::KindOf("motion.move_to_pose"),
                                                  CanonicalValue(std::move(parameters)), typed);
  ASSERT_TRUE(problem.has_value());
  EXPECT_EQ(problem->code, params::ValueProblem::kExclusiveMembers);
  EXPECT_EQ(problem->member, "contact");
}

// KEEP-AS-REFERENCE test_production_ports.py::test_motion_spells_out_a_spring_slider_rule_from_the_binding
TEST(MotionRequest, MotionSpellsOutASpringSliderRuleFromTheBinding) {
  Object parameters = RelativeMove();
  parameters.emplace_back(
      "collision_rules",
      Arr({Obj({{"rule_id", Text("press")},
                {"spring_slider", Obj({{"component_id", Text("tool.1")}, {"element_id", Text("holder_rod")}})},
                {"b", Arr({Obj({{"kind", Text("scene_object")}, {"scene_resource_id", Text("part.7")}})})},
                {"contact", Obj({{"end_from_fraction", Num(0.0)}})}})}));
  Bench bench({OutcomeKeyOf()}, TargetsReply(), /*spring_slider=*/true);
  auto action = bench.rig.Make("motion.move_to_pose", parameters);
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const CanonicalValue &rules = Member(PayloadOf(context.Last()), "collision_rules");
  ASSERT_EQ(rules.as_array().size(), 1U);
  const Object &rule = rules.as_array()[0].as_object();
  EXPECT_EQ(Member(rule, "a"), Arr({Obj({{"kind", Text("collision_body")},
                                         {"component_id", Text("tool.1")},
                                         {"collision_body_id", Text("holder_rod")}}),
                                    Obj({{"kind", Text("attached_object")},
                                         {"component_id", Text("tool.1")},
                                         {"collision_body_role_id", Text("holder_rod")}})}));
  EXPECT_EQ(Member(rule, "contact"),
            Obj({{"end_from_fraction", Num(0.0)},
                 {"max_penetration_m", Num(0.02)},
                 {"max_compression_step_m", Num(0.002)},
                 {"spring_group", Obj({{"component_id", Text("tool.1")},
                                       {"element_id", Text("holder_rod")},
                                       {"axis", Arr({Num(0.0), Num(0.0), Num(1.0)})}})}}));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_motion_refuses_a_spring_slider_the_binding_does_not_hold
TEST(MotionRequest, MotionRefusesASpringSliderTheBindingDoesNotHold) {
  Object parameters = RelativeMove();
  parameters.emplace_back(
      "collision_rules",
      Arr({Obj({{"rule_id", Text("press")},
                {"spring_slider", Obj({{"component_id", Text("tool.1")}, {"element_id", Text("holder_rod")}})},
                {"b", Arr({Obj({{"kind", Text("scene_objects")}})})}})}));
  Bench bench({OutcomeKeyOf()});
  auto action = bench.rig.Make("motion.move_to_pose", parameters);
  auto context = bench.rig.Context();
  const LeafStep step = action->Enter(context);
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "owner_request_failed");
  EXPECT_EQ(step.failure()->reason(), std::optional<ErrorReason>(ErrorReason::binding_invalid));
  const auto *details = step.failure()->error().details_as_owner_state();
  ASSERT_NE(details, nullptr);
  ASSERT_NE(details->problem(), nullptr);
  EXPECT_EQ(details->problem()->path()->string_view(), "collision_rules[0].spring_slider");
  EXPECT_EQ(details->problem()->problem(), link::ProblemKind::unknown_reference);
  EXPECT_TRUE(context.sent.empty());
}

// KEEP-AS-REFERENCE test_production_ports.py::test_reference_names_another_robot_frame_or_the_cell_by_binding_identity
TEST(MotionRequest, ReferenceNamesAnotherRobotFrameOrTheCellByBindingIdentity) {
  Object parameters = RelativeMove();
  for (auto &[name, value] : parameters) {
    if (name == "target_reference")
      value = Obj({{"type", Text("component_frame")}, {"frame", FrameOf("tool.1", "tcp")}});
    if (name == "offset_reference")
      value = Obj({{"type", Text("cell_frame")}});
  }
  Bench bench({OutcomeKeyOf()});
  auto action = bench.rig.Make("motion.move_to_pose", parameters);
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const Object &payload = PayloadOf(context.Last());
  EXPECT_EQ(Member(payload, "target_reference"),
            Obj({{"type", Text("component_frame")}, {"frame", FrameOf("tool.1", "tcp")}}));
  EXPECT_EQ(Member(payload, "offset_reference"), Obj({{"type", Text("cell_frame")}}));
  EXPECT_EQ(FindMember(payload, "goal_frame_reference"), nullptr);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_motion_planner_override_carries_only_its_set_members
TEST(MotionRequest, MotionPlannerOverrideCarriesOnlyItsSetMembers) {
  {
    // The node parameter `planner` itself is strictly omittable. C20's
    // lenient presence applies to the shared PlannerOverride members.
    Object parameters = RelativeMove();
    parameters.emplace_back("planner", CanonicalValue());
    params::Parameters typed;
    const auto problem =
        params::FromCanonicalValue(link::NodeParameters::motion_move_to_pose, Obj(std::move(parameters)), typed);
    ASSERT_TRUE(problem.has_value());
    EXPECT_EQ(problem->member, "planner");
  }
  {
    Object parameters = RelativeMove();
    parameters.emplace_back("planner", Obj({{"search", Text("rrt")}, {"n", CanonicalValue()}}));
    Bench bench({OutcomeKeyOf()});
    auto action = bench.rig.Make("motion.move_to_pose", parameters);
    auto context = bench.rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    EXPECT_EQ(Member(PayloadOf(context.Last()), "planner"), Obj({{"search", Text("rrt")}}));
  }
  {
    Object parameters = RelativeMove();
    parameters.emplace_back("planner", Obj({}));
    Bench bench({OutcomeKeyOf()});
    auto action = bench.rig.Make("motion.move_to_pose", parameters);
    auto context = bench.rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    EXPECT_EQ(Member(PayloadOf(context.Last()), "planner"), Obj({}));
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_motion_start_accepts_frozen_tcp_selectors
// Partial: the `current` row reads the derived active-TCP key (the
// set-TCP group covers it with the blackboard fixture); the two selectors
// here are checked and sent as authored.
TEST(MotionRequest, MotionStartAcceptsFrozenTcpSelectors) {
  const CanonicalValue tool_target = Target("tool.1", "gripper.command");
  const std::vector<std::pair<CanonicalValue, CanonicalValue>> rows{
      {Obj({{"kind", Text("default_of_target")}, {"target", tool_target}}),
       Obj({{"kind", Text("default_of_target")}, {"target", tool_target}})},
      {Obj({{"kind", Text("entry")}, {"target", tool_target}, {"frame", FrameOf("tool.1", "tcp")}}),
       Obj({{"kind", Text("entry")}, {"target", tool_target}, {"frame", FrameOf("tool.1", "tcp")}})},
  };
  for (const auto &[selector, expected] : rows) {
    Object parameters = RelativeMove();
    for (auto &[name, value] : parameters)
      if (name == "tcp_endpoint")
        value = selector;
    Bench bench({OutcomeKeyOf()});
    auto action = bench.rig.Make("motion.move_to_pose", parameters);
    auto context = bench.rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    EXPECT_EQ(Member(PayloadOf(context.Last()), "tcp_endpoint"), expected);
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_motion_start_rejects_invalid_frozen_tcp_selectors
// OD-493: node parameters are typed from the catalog (TcpSelector, a union
// keyed by `kind`), so every row is refused when the authored parameters are
// read, before any run (as LegacyTcpRole in _d): a non-mapping, an
// unsupported kind, an unknown field, a missing field and a frame without
// its frame_id. 0.4.1's node-time refusal (CheckTcpSelector and its texts)
// cannot be reached; the reader's typed problem and member are checked.
TEST(MotionRequest, MotionStartRejectsInvalidFrozenTcpSelectors) {
  const CanonicalValue tool_target = Target("tool.1", "gripper.command");
  using params::ValueProblem;
  struct Case {
    CanonicalValue selector;
    ValueProblem code;
    std::string member;
  };
  const std::vector<Case> cases{
      {CanonicalValue(), ValueProblem::kWrongType, "tcp_endpoint"},
      {Arr({Text("current")}), ValueProblem::kWrongType, "tcp_endpoint"},
      {Obj({{"kind", Text("unsupported")}}), ValueProblem::kUnknownChoice, "kind"},
      // OD-499 (60) P5: an unknown member is reported by its own name.
      {Obj({{"kind", Text("current")}, {"role", Text("gripper")}}), ValueProblem::kUnknownMember, "role"},
      {Obj({{"kind", Text("default_of_target")}}), ValueProblem::kMissingMember, "target"},
      {Obj({{"kind", Text("entry")}, {"target", tool_target}, {"frame", Obj({{"component_id", Text("tool.1")}})}}),
       ValueProblem::kMissingMember, "frame_id"},
  };
  for (const auto &kase : cases) {
    SCOPED_TRACE(kase.member);
    Object parameters = RelativeMove();
    for (auto &[name, value] : parameters)
      if (name == "tcp_endpoint")
        value = kase.selector;
    params::Parameters typed;
    const auto problem =
        params::FromCanonicalValue(link::NodeParameters::motion_move_to_pose, Obj(std::move(parameters)), typed);
    ASSERT_TRUE(problem.has_value());
    EXPECT_EQ(problem->code, kase.code);
    EXPECT_EQ(problem->member, kase.member);
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_motion_participants_carry_no_automatic_retry_context
TEST(MotionRequest, MotionParticipantsCarryNoAutomaticRetryContext) {
  Bench bench({OutcomeKeyOf()});
  auto action = bench.rig.Make("motion.move_to_pose", RelativeMove());
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_EQ(FindMember(ParticipantOf(context.Last()), "automatic_retry_context"), nullptr);
  EXPECT_EQ(FindMember(PayloadOf(context.Last()), "automatic_retry_context"), nullptr);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_interrupt_move_submits_the_ordinary_motion_with_its_node_context
// (the probe's rule is the one `_PROBE_CONTACT_RULE` the Python port sends.)
TEST(MotionRequest, InterruptMoveSubmitsTheOrdinaryMotionWithItsNodeContext) {
  const CanonicalValue probe_rule =
      Obj({{"rule_id", Text("tip_on_part")}, {"a", TipA()}, {"b", TipB()},
           {"contact", Obj({{"max_penetration_m", Num(0.002)}, {"end_from_fraction", Num(0.8)}})}});
  for (const std::string node_id : {"motion.move_until_signal", "motion.probe_search"}) {
    SCOPED_TRACE(node_id);
    Object parameters = ForKind(node_id, AbsoluteMove());
    // The interrupt fields travel in the captured Program only. The
    // condition is a whole compare (operand, op, value: node_parameters.fbs
    // ComponentInterruptCompare, each required).
    parameters.emplace_back("stop_mode", Text("soft_on_path"));
    parameters.emplace_back("priority", Int(0));
    parameters.emplace_back("on_signal", Text("success"));
    parameters.emplace_back(
        "interrupt_condition",
        Obj({{"compare", Obj({{"operand", Obj({{"signal", Obj({{"component_id", Text("plc")},
                                                              {"signal_name", Text("di1")}})}})},
                              {"op", Text("==")},
                              {"value", Flag(true)}})}}));
    if (node_id == "motion.probe_search")
      parameters.emplace_back("collision_rules", Arr({probe_rule}));
    Bench bench({OutcomeKeyOf("search")});
    auto action = bench.rig.Make(node_id, parameters, "search");
    auto context = bench.rig.Context("search");
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    const auto &submit = context.Last();
    EXPECT_EQ(Member(ParticipantOf(submit), "required_capability_id"), Text("execution.trajectory.execute"));
    EXPECT_EQ(Member(ScopeOf(submit), "node_instance_id"), Text("search"));
    EXPECT_EQ(Member(ScopeOf(submit), "node_attempt_id"), Int(1));
    const Object &payload = PayloadOf(submit);
    EXPECT_EQ(Member(payload, "motion_interrupt_scopes"), Arr({}));
    EXPECT_EQ(Member(MotionOf(submit), "kind"), Text("pose_goal"));
    EXPECT_EQ(Member(payload, "target_mode"), Text("absolute"));
    EXPECT_EQ(FindMember(payload, "goal_frame_reference"), nullptr);
    for (const std::string_view field : {"interrupt_condition", "stop_mode", "on_signal", "priority"})
      EXPECT_EQ(FindMember(payload, field), nullptr) << field;
    EXPECT_EQ(Member(payload, "collision_rules"), node_id == "motion.probe_search" ? Arr({probe_rule}) : Arr({}));
    EXPECT_EQ(Member(payload, "runtime_object_bindings"), Arr({}));
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_probe_search_needs_no_collision_rule
TEST(MotionRequest, ProbeSearchNeedsNoCollisionRule) {
  Bench bench({OutcomeKeyOf()});
  auto action = bench.rig.Make("motion.probe_search", ForKind("motion.probe_search", AbsoluteMove()));
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_EQ(Member(PayloadOf(context.Last()), "collision_rules"), Arr({}));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_qualified_tcp_endpoint_is_identical_for_execution_and_preview
// Partial: the execution payload's endpoint (node_preview.cpp's preview of
// the same builder is in _b). The Python pydantic round trip is the
// Python wire model's; no engine equivalent.
TEST(MotionRequest, QualifiedTcpEndpointIsIdenticalForExecutionAndPreview) {
  for (const std::string node_id : {"motion.move_to_pose", "motion.probe_search"}) {
    SCOPED_TRACE(node_id);
    Object parameters = ForKind(node_id, AbsoluteMove());
    for (auto &[name, value] : parameters)
      if (name == "tcp_endpoint")
        value = Obj({{"kind", Text("entry")}, {"target", Target("tool.1", "gripper.command")},
                     {"frame", FrameOf("tool.1", "tcp")}});
    Bench bench({OutcomeKeyOf()});
    auto action = bench.rig.Make(node_id, parameters);
    auto context = bench.rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const Object &payload = PayloadOf(context.Last());
    EXPECT_EQ(Member(payload, "tcp_endpoint"),
              Obj({{"kind", Text("entry")}, {"target", Target("tool.1", "gripper.command")},
                   {"frame", FrameOf("tool.1", "tcp")}}));
    EXPECT_EQ(FindMember(payload, "tcp_frame_role_id"), nullptr);
    EXPECT_EQ(context.sent.size(), 1U);
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_joint_goal_sends_a_release_rule_for_the_selected_tcp
// (the Python wire model's round trip is not run: no engine equivalent.)
TEST(MotionRequest, JointGoalSendsAReleaseRuleForTheSelectedTcp) {
  const CanonicalValue rule = Obj({{"rule_id", Text("withdraw")},
                                   {"a", Arr({Obj({{"kind", Text("active_tcp_contact_bodies")}})})},
                                   {"b", Arr({Obj({{"kind", Text("scene_object")}, {"scene_resource_id", Text("part.7")}})})},
                                   {"release", Obj({{"max_start_penetration_m", Num(0.002)}})}});
  // motion.move_to_joint_target has no goal pose and no references
  // (node_parameters.fbs MotionMoveToJointTargetParameters).
  Object parameters = RelativeMove();
  std::erase_if(parameters, [](const auto &member) {
    return member.first == "goal" || member.first == "target_reference" || member.first == "offset_reference";
  });
  for (auto &[name, value] : parameters) {
    if (name == "target_mode")
      value = Text("absolute");
    if (name == "tcp_endpoint")
      value = Obj({{"kind", Text("entry")}, {"target", Target("tool.1", "gripper.command")},
                   {"frame", FrameOf("tool.1", "tcp")}});
  }
  parameters.emplace_back("goal", Arr({Obj({{"joint_name", Text("joint1")}, {"position_rad", Num(0.0)}})}));
  parameters.emplace_back("collision_rules", Arr({rule}));
  Bench bench({OutcomeKeyOf("withdraw")});
  auto action = bench.rig.Make("motion.move_to_joint_target", parameters, "withdraw");
  auto context = bench.rig.Context("withdraw");
  ASSERT_TRUE(action->Enter(context).running());
  const Object &payload = PayloadOf(context.Last());
  EXPECT_EQ(Member(MotionOf(context.Last()), "kind"), Text("joint_goal"));
  Object expected_release = ReleaseSent();
  for (auto &[name, value] : expected_release)
    if (name == "max_start_penetration_m")
      value = Num(0.002);
  EXPECT_EQ(Member(payload, "collision_rules"),
            Arr({Obj({{"rule_id", Text("withdraw")},
                      {"a", Arr({Obj({{"kind", Text("active_tcp_contact_bodies")}})})},
                      {"b", Arr({Obj({{"kind", Text("scene_object")}, {"scene_resource_id", Text("part.7")}})})},
                      {"release", CanonicalValue(expected_release)}})}));
  EXPECT_EQ(Member(payload, "runtime_object_bindings"), Arr({}));
}

// --- Gripper request content (production_ports.py gripper cases). ---

[[nodiscard]] Object GripperInputs(const double duration_s = 0.8) {
  return {{"target", Target("tool.1", "gripper.command")},
          {"position", Obj({{"kind", Text("linear_m")}, {"value_m", Num(0.008)}})},
          {"max_effort", Obj({{"kind", Text("linear_newton")}, {"value_n", Num(10.0)}})},
          {"command_duration_s", Num(duration_s)},
          {"completion_timeout_s", Num(30.0)}};
}

// KEEP-AS-REFERENCE test_production_ports.py::test_gripper_schema_comes_from_captured_program_binding
TEST(GripperRequest, GripperSchemaComesFromCapturedProgramBinding) {
  Bench bench;
  auto action = bench.rig.Make("gripper.command_position", GripperInputs());
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "submit");
  EXPECT_EQ(Member(context.Last().element, "kind"), Text("target"));
  EXPECT_EQ(Member(ParticipantOf(context.Last()), "target"), Target("tool.1", "gripper.command"));
  EXPECT_EQ(Member(PayloadOf(context.Last()), "command_schema_revision"), Text(kSchemaId));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_named_gripper_alias_hands_effort_to_kernel_with_the_grippers_own_kind
// (OD-90: a linear gripper's preset resolves to linear_m; the angular effort
// is sent as authored, for the kernel's own unit check.)
TEST(GripperRequest, NamedGripperAliasHandsEffortToKernelWithTheGrippersOwnKind) {
  Bench bench({}, TargetsReply(GripperDescriptor("linear_m")));
  Object parameters = GripperInputs();
  for (auto &[name, value] : parameters) {
    if (name == "position")
      value = Named("closed");
    if (name == "max_effort")
      value = Obj({{"kind", Text("angular_newton_meter")}, {"value_nm", Num(1.0)}});
  }
  auto action = bench.rig.Make("gripper.command_position", parameters);
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const Object &value = Member(PayloadOf(context.Last()), "command_value").as_object();
  EXPECT_EQ(Member(value, "position"), Linear(0.1));
  EXPECT_EQ(Member(value, "max_effort"), Obj({{"kind", Text("angular_newton_meter")}, {"value_nm", Num(1.0)}}));
}

// CHANGED-BY D17 test_production_ports.py::test_named_gripper_alias_resolves_configured_reference_once_per_attempt:
// the descriptor is the run start's `targets` read, captured once
// (ProgramBindingView::Read); the runner re-read it per attempt. The
// descriptor cannot change during a run: the host builds it when it composes
// the gripper's runtime, from the retained bundle's SRDF presets and the
// authored gripper configuration (ros_managed_runtime_host.cpp
// BuildManualControlGripperDescriptor), so only an Apply changes it, and an
// Apply is refused while a run is in progress, a held or finished run being
// Reset first (apply_orchestration.py `require_no_run`,
// `apply_refused_run_in_progress`). Each attempt resolves the alias from the
// captured descriptor; the Python edit between attempts has no engine
// equivalent, so both attempts send the configured preset.
TEST(GripperRequest, NamedGripperAliasResolvesConfiguredReferenceOncePerAttempt) {
  for (const bool angular : {true, false}) {
    for (const auto &[alias, value] : std::vector<std::pair<std::string, double>>{{"open", 0.8}, {"closed", 0.1}}) {
      SCOPED_TRACE(std::string(angular ? "angular_rad " : "linear_m ") + alias);
      Bench bench({}, TargetsReply(GripperDescriptor(angular ? "angular_rad" : "linear_m")));
      const auto position = [&](const double metres_or_rad) {
        return angular ? Obj({{"kind", Text("angular_rad")}, {"value_rad", Num(metres_or_rad)}})
                       : Linear(metres_or_rad);
      };
      Object parameters = GripperInputs();
      for (auto &[name, param] : parameters) {
        if (name == "position")
          param = Named(alias);
        if (name == "max_effort")
          param = angular ? Obj({{"kind", Text("angular_newton_meter")}, {"value_nm", Num(1.0)}})
                          : Obj({{"kind", Text("linear_newton")}, {"value_n", Num(1.0)}});
      }
      auto action = bench.rig.Make("gripper.command_position", parameters);
      auto context = bench.rig.Context();
      ASSERT_TRUE(action->Enter(context).running());
      EXPECT_EQ(Member(Member(PayloadOf(context.Last()), "command_value").as_object(), "position"), position(value));
      auto again = bench.rig.Again();
      auto next = bench.rig.Context();
      ASSERT_TRUE(again->Enter(next).running());
      EXPECT_EQ(Member(Member(PayloadOf(next.Last()), "command_value").as_object(), "position"), position(value));
    }
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_numeric_gripper_command_reads_descriptor_without_resolving_named_presets
TEST(GripperRequest, NumericGripperCommandReadsDescriptorWithoutResolvingNamedPresets) {
  Bench bench({}, TargetsReply(GripperDescriptor("linear_m")));
  auto action = bench.rig.Make("gripper.command_position", GripperInputs());
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_EQ(Member(Member(PayloadOf(context.Last()), "command_value").as_object(), "position"), Linear(0.008));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_numeric_gripper_descriptor_unavailability_refuses_before_effect
// A Program gripper command of a numeric position reads the descriptor too
// (production_ports.py `_gripper_payload` with `capture_timing`); with none
// it is refused before any request.
TEST(GripperRequest, NumericGripperDescriptorUnavailabilityRefusesBeforeEffect) {
  Bench bench({}, TargetsReply(std::nullopt));
  auto action = bench.rig.Make("gripper.command_position", GripperInputs());
  auto context = bench.rig.Context();
  const LeafStep step = action->Enter(context);
  EXPECT_TRUE(step.failed());
  EXPECT_TRUE(context.sent.empty());
}

// KEEP-AS-REFERENCE test_production_ports.py::test_gripper_command_passes_wait_for_duration_as_bool_option
TEST(GripperRequest, GripperCommandPassesWaitForDurationAsBoolOption) {
  for (const std::optional<bool> wait : {std::optional<bool>{}, std::optional<bool>{false}, std::optional<bool>{true}}) {
    SCOPED_TRACE(wait.has_value() ? (*wait ? "wait=true" : "wait=false") : "wait absent");
    Object parameters = GripperInputs(0.4);
    if (wait.has_value())
      parameters.emplace_back("wait_for_duration", Flag(*wait));
    Bench bench;
    auto action = bench.rig.Make("gripper.command_position", parameters);
    auto context = bench.rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    CanonicalValue::Array expected{Obj({{"option_id", Text("command_duration_s")}, {"value_s", Num(0.4)}})};
    if (wait.value_or(false))
      expected.push_back(Obj({{"option_id", Text("wait_for_duration")}, {"value_bool", Flag(true)}}));
    EXPECT_EQ(Member(PayloadOf(context.Last()), "caller_options"), CanonicalValue(std::move(expected)));
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_gripper_attempt_captures_typed_default_and_override_once
// Partial: the position-commanded row. The actuation metadata and the
// per-attempt descriptor reads are not reported by the node.
TEST(GripperRequest, GripperAttemptCapturesTypedDefaultAndOverrideOnce) {
  for (const std::optional<double> authored : {std::optional<double>{}, std::optional<double>{0.0},
                                               std::optional<double>{0.4}}) {
    SCOPED_TRACE(authored.has_value() ? std::to_string(*authored) : "absent");
    Object parameters = GripperInputs();
    for (auto it = parameters.begin(); it != parameters.end(); ++it)
      if (it->first == "command_duration_s") {
        parameters.erase(it);
        break;
      }
    if (authored.has_value())
      parameters.emplace_back("command_duration_s", Num(*authored));
    Bench bench;
    auto action = bench.rig.Make("gripper.command_position", parameters);
    auto context = bench.rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    EXPECT_EQ(Member(PayloadOf(context.Last()), "caller_options"),
              Arr({Obj({{"option_id", Text("command_duration_s")}, {"value_s", Num(authored.value_or(0.0))}})}));
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_named_gripper_alias_consumes_exact_v5_mode_policy_matrix
// Partial: the position-commanded row of the matrix. The pneumatic rows need
// the Program Binding's pneumatic_io and are in the _b file.
TEST(GripperRequest, NamedGripperAliasConsumesTheV5ModePolicyMatrix) {
  for (const auto &[alias, value] : std::vector<std::pair<std::string, double>>{{"open", 0.8}, {"closed", 0.1}}) {
    SCOPED_TRACE(alias);
    Bench bench({}, TargetsReply(GripperDescriptor("linear_m")));
    Object parameters = GripperInputs();
    for (auto &[name, param] : parameters)
      if (name == "position")
        param = Named(alias);
    auto action = bench.rig.Make("gripper.command_position", parameters);
    auto context = bench.rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    EXPECT_EQ(Member(Member(PayloadOf(context.Last()), "command_value").as_object(), "position"), Linear(value));
    EXPECT_TRUE(context.sent.size() == 1U);
  }
}

// --- Stop, reset, recovery requests (production_ports.py control cases). ---

// KEEP-AS-REFERENCE test_production_ports.py::test_control_node_submits_once_then_observes_owner_outcome
// Partial: the observation of the reset's outcome is the host's pushed
// result, checked by the control node's own tests; the operation revision is
// not sent by the node (the element resolves it).
TEST(ControlRequest, ControlNodeSubmitsOnceThenObservesOwnerOutcome) {
  Bench bench;
  auto action = bench.rig.Make("kernel.reset_operation", {{"target", Target("robot.1", "arm.command")}}, "control");
  auto context = bench.rig.Context("control");
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  const auto &reset = context.Last();
  EXPECT_EQ(reset.command, "reset");
  EXPECT_EQ(Member(reset.element, "component_id"), Text("robot.1"));
  EXPECT_EQ(Member(reset.element, "command_target_id"), Text("arm.command"));
  EXPECT_EQ(Member(M(reset, "request_context").as_object(), "source_label"), Text("manyforge_behavior"));
  EXPECT_FALSE(Member(M(reset, "request_context").as_object(), "request_key").as_string().empty());
  EXPECT_EQ(Member(M(reset, "execution_scope").as_object(), "node_instance_id"), Text("control"));
  EXPECT_EQ(Member(M(reset, "execution_scope").as_object(), "node_attempt_id"), Int(1));
  EXPECT_EQ(Member(M(reset, "query").as_object(), "schema_version"), Text("manyforge.program_operation_query.v3"));
  EXPECT_EQ(Member(M(reset, "query").as_object(), "target"), Target("robot.1", "arm.command"));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_stop_control_node_waits_for_its_stop_event
// Partial: the operation stop's request and its contained/not-contained
// results. The engine does no pre-read (D17); the element resolves the query.
// Python terminal states map to the engine's results: succeeded -> stopped,
// partial -> not contained (l1_values.fbs StopResult `contained`).
TEST(ControlRequest, StopControlNodeWaitsForItsStopEvent) {
  Bench bench;
  auto action = bench.rig.Make("kernel.stop_operation", {{"target", Target("robot.1", "arm.command")}}, "control");
  auto context = bench.rig.Context("control");
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "stop");
  EXPECT_EQ(Member(context.Last().element, "command_target_id"), Text("arm.command"));
  EXPECT_EQ(Member(context.Last().members, "reason"), Text("Program Stop node"));
  ASSERT_TRUE(JudgeAct(*action, context, ResultOf(context, context.LastRef(), {{"contained", Flag(true)}})).succeeded());

  Bench partial;
  auto stopping = partial.rig.Make("kernel.stop_operation", {{"target", Target("robot.1", "arm.command")}}, "control");
  auto partial_context = partial.rig.Context("control");
  ASSERT_TRUE(stopping->Enter(partial_context).running());
  const LeafStep failed =
      JudgeAct(*stopping, partial_context, ResultOf(partial_context, partial_context.LastRef(), {{"contained", Flag(false)}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "stop_not_contained");
}

// KEEP-AS-REFERENCE test_production_ports.py::test_cell_stop_never_needs_ordinary_read_or_fresh_owner
TEST(ControlRequest, CellStopNeverNeedsOrdinaryReadOrFreshOwner) {
  Rig rig;
  auto action = rig.Make("kernel.cell_stop", {}, "control");
  auto context = rig.Context("control");
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  const auto &stop = context.Last();
  EXPECT_EQ(stop.command, "cell_stop");
  EXPECT_EQ(Member(stop.element, "kind"), Text("cell"));
  // The engine's internal attribution, added by 0.4.1's event loop at the
  // send (event_loop.cpp:61-70), is the typed request's own member now
  // (l1.fbs cell_cell_stop `attribution: "internal"`; WIRE-SWITCH-042): the
  // same bytes on the wire, written by the node.
  ASSERT_EQ(stop.members.size(), 2U);
  EXPECT_EQ(M(stop, "attribution"), Obj({{"assurance", Text("unverified")},
                                         {"principal_id", CanonicalValue()},
                                         {"transport", Text("internal")}}));
  const Object &request = M(stop, "request").as_object();
  ASSERT_EQ(request.size(), 1U);
  const Object &request_context = Member(request, "request_context").as_object();
  EXPECT_EQ(request_context.size(), 2U);
  EXPECT_EQ(Member(request_context, "source_label"), Text("manyforge_behavior"));
  EXPECT_FALSE(Member(request_context, "request_key").as_string().empty());
}

// KEEP-AS-REFERENCE test_production_ports.py::test_recovery_node_submits_only_the_authored_current_offer_once
// Partial: the authored offer, the principal and the reason are sent, once.
// The expected assessment revision, control epoch and execution id are the
// host element's to read at the press (R11, node_actions.cpp ControlAction).
TEST(ControlRequest, RecoveryNodeSubmitsOnlyTheAuthoredCurrentOfferOnce) {
  Bench bench;
  auto action = bench.rig.Make("recovery.apply_offered_action",
                               {{"target", Target("robot.1", "arm.command")},
                                {"recovery_action", Text("acknowledge_and_continue")}},
                               "recovery");
  auto context = bench.rig.Context("recovery");
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  const auto &apply = context.Last();
  EXPECT_EQ(apply.command, "apply_operation_recovery");
  EXPECT_EQ(M(apply, "action"), Text("acknowledge_and_continue"));
  EXPECT_EQ(M(apply, "principal_id"), Text("program_runner"));
  EXPECT_EQ(M(apply, "reason"), Text("Program recovery node"));
  EXPECT_FALSE(M(apply, "request_key").as_string().empty());
}

// --- Planning requests (production_ports.py pick planning cases). ---

[[nodiscard]] CanonicalValue Envelope() {
  const CanonicalValue zero = Arr({Num(0.0), Num(0.0), Num(0.0)});
  return Obj({{"position_min_m", zero},
              {"position_max_m", zero},
              {"orientation_rpy_min_deg", zero},
              {"orientation_rpy_max_deg", zero}});
}

[[nodiscard]] Object PickParameters() {
  return {{"target", Target("robot.1", "arm.command")},
          {"tool_target", Target("tool.1", "gripper.command")},
          {"base_frame", FrameOf("robot.1", "base")},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target("robot.1", "arm.command")}})},
          {"carrier_frame_ref", FrameOf("tool.1", "tcp")},
          {"selected_object_id", Text("box")},
          {"synthesis", Obj({{"pick_offset_envelope", Envelope()}, {"approach_offset_envelope", Envelope()}})},
          {"tool_position", Named("closed")},
          {"output_key", Text("plan")}};
}

/// A pushed pick job that is done with a planned result (the host's
/// planning_job in its full form, operation_oracle_support.hpp).
[[nodiscard]] Object DonePickJob(const std::string &sequence_id) {
  return FullPlanningJob("pick", sequence_id, "done", "planned");
}

// KEEP-AS-REFERENCE test_production_ports.py::test_planning_is_never_a_start
// Partial: the engine's planning node has one path, the plan request; it
// never sends a start (submit) for a planning job.
TEST(PlanningRequest, PlanningIsNeverAStart) {
  Bench bench({Key("plan", "pick_planning_result")}, TargetsReply(GripperDescriptor("linear_m")));
  auto action = bench.rig.Make("planning.plan_pick_sequence", PickParameters());
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "plan_pick");
  EXPECT_EQ(Member(context.Last().element, "kind"), Text("planner"));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_pick_planning_is_a_job_read_once_and_released
// Partial: the read of the job is the pushed result here, not a request; the
// release after the result is checked.
TEST(PlanningRequest, PickPlanningIsAJobReadOnceAndReleased) {
  Bench bench({Key("plan", "pick_planning_result")}, TargetsReply(GripperDescriptor("linear_m")));
  auto action = bench.rig.Make("planning.plan_pick_sequence", PickParameters());
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const std::string sequence_id = Member(M(context.Last(), "intent").as_object(), "sequence_id").as_string();
  const LeafStep done = JudgeAct(*action, context, ResultOf(context, context.LastRef(), DonePickJob(sequence_id)));
  EXPECT_TRUE(done.succeeded());
  ASSERT_FALSE(bench.rig.after.requests.empty());
  EXPECT_EQ(bench.rig.after.requests.back().command, "release_planning_job");
  EXPECT_EQ(Member(bench.rig.after.requests.back().members, "job_id"), Text(sequence_id));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_a_cancelled_or_failed_planning_job_ends_as_the_host_says
// Partial: the failed job ends the node with the host's code. The cancel of
// a job by the node's own Stop is not a node request here.
TEST(PlanningRequest, ACancelledOrFailedPlanningJobEndsAsTheHostSays) {
  Bench bench({Key("plan", "pick_planning_result")}, TargetsReply(GripperDescriptor("linear_m")));
  auto action = bench.rig.Make("planning.plan_pick_sequence", PickParameters());
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const std::string sequence_id = Member(M(context.Last(), "intent").as_object(), "sequence_id").as_string();
  // The failed job in its full form (shared.fbs PlanningJob, its LinkError).
  const CanonicalValue::Object failed =
      FullPlanningJob("pick", sequence_id, "failed", "", {},
                      Obj({{"code", Text("pick_planning_cancelled")}, {"details", Obj({})}, {"producer", Text("kernel")}}));
  const LeafStep step = JudgeAct(*action, context, ResultOf(context, context.LastRef(), failed));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "pick_planning_cancelled");
}

// --- Scene requests (production_ports.py scene cases). ---

/// The projection revision the scene facts name (shared.fbs ProjectionRevision).
[[nodiscard]] CanonicalValue Projection() {
  return Obj({{"retained_bundle_id", Text(kBundleId)},
              {"graph_revision", Text(kGraphId)},
              {"scene_revision", Obj({{"content_hash", Text("scene-1")}, {"revision_id", Int(1)},
                                      {"scene_id", Text("cell")}})}});
}

/// The scene facts a scene node reads (the Manager's `scene_revision` fact).
void SceneFacts(FakeContext &context, CanonicalValue::Array attachments) {
  context.Keep(SceneRevisionFactKey(), "scene_revision", {},
               {{"attachments", CanonicalValue(std::move(attachments))},
                {"projection_revision", Projection()},
                {"scene_revision_id", Int(1)}},
               LinkId::kManager);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_scene_nodes_translate_roles_and_detach_at_current_pose
// Partial: the two commit bodies' operations (attach, then detach at the
// current pose). The engine commits through the manager's scene_commit.
TEST(SceneRequest, SceneNodesTranslateRolesAndDetachAtCurrentPose) {
  Bench attach;
  auto attaching = attach.rig.Make("scene.attach_carried_object",
                                   {{"scene_resource_id", Text("graspable")},
                                    {"target", Target("robot.1", "arm.command")},
                                    {"carrier_frame_ref", FrameOf("robot.1", "tcp")},
                                    {"touch_bodies", Arr({Obj({{"component_id", Text("robot.1")},
                                                               {"collision_body_id", Text("tool_collision")}})})}},
                                   "attach");
  auto attach_context = attach.rig.Context("attach");
  SceneFacts(attach_context, {});
  ASSERT_TRUE(attaching->Enter(attach_context).running());
  ASSERT_EQ(attach_context.sent.size(), 1U);
  EXPECT_EQ(attach_context.LastRef().link, LinkId::kManager);
  EXPECT_EQ(attach_context.Last().command, "scene_commit");
  const Object &attach_op = Member(M(attach_context.Last(), "transaction").as_object(), "operation").as_object();
  EXPECT_EQ(Member(attach_op, "kind"), Text("attach_carried_object"));
  EXPECT_EQ(Member(attach_op, "controllable_component_id"), Text("robot.1"));
  EXPECT_EQ(Member(attach_op, "command_target_id"), Text("arm.command"));
  EXPECT_EQ(Member(attach_op, "expected_component_attachment_revisions"), Arr({}));

  Bench detach;
  auto detaching = detach.rig.Make("scene.detach_carried_object",
                                   {{"scene_resource_id", Text("graspable")},
                                    {"target", Target("robot.1", "arm.command")}},
                                   "detach");
  auto detach_context = detach.rig.Context("detach");
  SceneFacts(detach_context, 
      {Obj({{"scene_resource_id", Text("graspable")},
            {"controllable_component_id", Text("robot.1")},
            {"command_target_id", Text("arm.command")},
            {"carried_object_attachment_id", Text("attachment-1")},
            {"carried_object_attachment_revision", Text("revision-1")}})});
  ASSERT_TRUE(detaching->Enter(detach_context).running());
  ASSERT_EQ(detach_context.sent.size(), 1U);
  const Object &detach_op = Member(M(detach_context.Last(), "transaction").as_object(), "operation").as_object();
  EXPECT_EQ(Member(detach_op, "kind"), Text("detach_carried_object_at_current_pose"));
  EXPECT_EQ(Member(detach_op, "expected_scene_resource_id"), Text("graspable"));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_attach_node_encodes_on_grasp_lost_only_when_non_default
// Partial: the omitted and the bounded rows (the default-valued row is the
// same as omitted). OD-499 (62) B5 confirmed (OD-493): the bound's members
// carry catalog defaults (0.03 m, 0.26 rad), so an attach without an
// authored bound sends `grasp_lost_bound` with those defaults; only
// `on_grasp_lost` is omitted when nothing differs from its defaults.
TEST(SceneRequest, AttachNodeEncodesOnGraspLostOnlyWhenNonDefault) {
  const Object base{{"scene_resource_id", Text("graspable")},
                    {"target", Target("robot.1", "arm.command")},
                    {"carrier_frame_ref", FrameOf("robot.1", "tcp")},
                    {"touch_bodies", Arr({Obj({{"component_id", Text("robot.1")},
                                               {"collision_body_id", Text("tool_collision")}})})}};
  {
    Bench bench;
    auto action = bench.rig.Make("scene.attach_carried_object", base, "attach");
    auto context = bench.rig.Context("attach");
    SceneFacts(context, {});
    ASSERT_TRUE(action->Enter(context).running());
    const Object &operation = Member(M(context.Last(), "transaction").as_object(), "operation").as_object();
    EXPECT_EQ(FindMember(operation, "on_grasp_lost"), nullptr);
    EXPECT_EQ(Member(operation, "grasp_lost_bound"), Obj({{"translation_m", Num(0.03)}, {"rotation_rad", Num(0.26)}}));
  }
  {
    Object parameters = base;
    parameters.emplace_back("grasp_lost_translation_m", Num(0.03));
    parameters.emplace_back("grasp_lost_rotation_rad", Num(0.26));
    parameters.emplace_back("on_grasp_lost", Obj({{"raise_alarm", Flag(false)},
                                                  {"stop_motion", Flag(false)},
                                                  {"set_key", Text("part.lost")},
                                                  {"detach", Flag(false)}}));
    Bench bench;
    auto action = bench.rig.Make("scene.attach_carried_object", parameters, "attach");
    auto context = bench.rig.Context("attach");
    SceneFacts(context, {});
    ASSERT_TRUE(action->Enter(context).running());
    const Object &operation = Member(M(context.Last(), "transaction").as_object(), "operation").as_object();
    EXPECT_EQ(Member(operation, "grasp_lost_bound"), Obj({{"translation_m", Num(0.03)}, {"rotation_rad", Num(0.26)}}));
    EXPECT_EQ(Member(operation, "on_grasp_lost"), Obj({{"raise_alarm", Flag(false)},
                                                       {"stop_motion", Flag(false)},
                                                       {"set_key", Text("part.lost")},
                                                       {"detach", Flag(false)}}));
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_scene_object_pose_is_a_read_of_owner_truth_never_a_transaction
// Partial: the query's members (the object and the revision it was read at);
// the answer's translation is the owner's and is not run here.
TEST(SceneRequest, SceneObjectPoseIsAReadOfOwnerTruthNeverATransaction) {
  Rig rig;
  auto action = rig.Make("scene.get_object_pose",
                         {{"scene_resource_id", Text("old-part")}, {"output_key", Text("pose")}}, "read");
  auto context = rig.Context("read");
  SceneFacts(context, {});
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.LastRef().link, LinkId::kManager);
  EXPECT_EQ(context.Last().command, "scene_pose_query");
  EXPECT_EQ(M(context.Last(), "scene_resource_ids"), Arr({Text("old-part")}));
  EXPECT_EQ(M(context.Last(), "expected_projection_revision"), Projection());
  EXPECT_EQ(FindMember(context.Last().members, "frame"), nullptr);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_scene_resource_relative_pose_is_forwarded_to_the_scene_owner
// Partial: the frame and the pose's translation are checked as the scene
// owner receives them (the pose conversion is ProgramBindingView::ScenePose).
TEST(SceneRequest, SceneResourceRelativePoseIsForwardedToTheSceneOwner) {
  Bench bench;
  auto action = bench.rig.Make(
      "scene.update_object_pose",
      {{"scene_resource_id", Text("graspable")},
       {"pose", Obj({{"frame_ref", Obj({{"kind", Text("scene_resource")}, {"scene_resource_id", Text("table")}})},
                     {"position_m", Arr({Num(0.1), Num(0.2), Num(0.3)})},
                     {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}})}},
      "relative-update");
  auto context = bench.rig.Context("relative-update");
  SceneFacts(context, {});
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  const Object &body_operation = Member(M(context.Last(), "transaction").as_object(), "operation").as_object();
  EXPECT_EQ(Member(body_operation, "frame_ref"),
            Obj({{"kind", Text("scene_resource")}, {"scene_resource_id", Text("table")}}));
  EXPECT_EQ(Member(Member(body_operation, "pose").as_object(), "position_m"),
            Obj({{"x_m", Num(0.1)}, {"y_m", Num(0.2)}, {"z_m", Num(0.3)}}));
}

// --- OD-470 (bl) 137: the typed OperationIntent leaves as today's bytes. ---

const OperationIdentities kIdentities{kRevisionId, kBindingId, kGraphId, kBundleId};

TEST(OperationIntentBytes, AMotionsSubmitIsTodaysJsonAndTheSchemasCanonicalForm) {
  const CanonicalValue everything_else = Obj({{"rule_id", Text("everything_else")}, {"clearance_m", Num(0.0)}});
  const CanonicalValue tip_contact =
      Obj({{"rule_id", Text("tip")}, {"a", TipA()}, {"b", TipB()},
           {"contact", Obj({{"max_penetration_m", Num(0.002)}, {"end_from_fraction", Num(0.8)}})}});
  const CanonicalValue leave = Obj({{"rule_id", Text("leave")}, {"a", TipA()}, {"b", TipB()}, {"release", Obj({})}});
  const CanonicalValue press =
      Obj({{"rule_id", Text("press")},
           {"spring_slider", Obj({{"component_id", Text("tool.1")}, {"element_id", Text("holder_rod")}})},
           {"b", TipB()},
           {"contact", Obj({{"end_from_fraction", Num(0.0)}})}});
  const CanonicalValue limits = Obj({{"joint1", Obj({{"max_velocity_rad_s", Num(1.5)},
                                                     {"max_acceleration_rad_s2", Num(12.0)},
                                                     {"max_jerk_rad_s3", Num(30.0)}})}});
  const CanonicalValue goal = Obj({{"position_m", Arr({Num(0.0), Num(0.0), Num(0.1)})},
                                   {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}});
  Object parameters = RelativeMove();
  for (auto &[name, value] : parameters) {
    if (name == "goal")
      value = goal;
    if (name == "per_joint_dynamics_limits")
      value = limits;
  }
  // The override only supplies search and the node budget.
  parameters.emplace_back("planner", Obj({{"search", Text("rrt_connect")}, {"max_nodes", Num(5000.0)}}));
  parameters.emplace_back("collision_rules", Arr({everything_else, tip_contact, leave, press}));
  Bench bench({OutcomeKeyOf()}, TargetsReply(), /*spring_slider=*/true);
  auto action = bench.rig.Make("motion.move_to_pose", parameters);
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const SentRequest &submit = context.Last();
  const CanonicalValue payload = Obj(
      {{"kind", Text("motion")},
       {"move_id", Member(PayloadOf(submit), "move_id")},
       {"base_frame", FrameOf("robot.1", "base")},
       {"tcp_endpoint", Obj({{"kind", Text("entry")},
                             {"target", Target("robot.1", "arm.command")},
                             {"frame", FrameOf("robot.1", "tcp")}})},
       {"tolerances", Obj({{"joint_position_tol_rad", Num(0.05)},
                           {"translation_tol_m", Num(0.005)},
                           {"rotation_tol_rad", Num(0.05)}})},
       {"speed_profile", Obj({{"velocity_scale", Num(0.4)},
                              {"acceleration_scale", Num(0.4)},
                              {"max_tcp_linear_speed_mps", CanonicalValue()}})},
       {"timeouts", Obj({{"planning_timeout_s", Num(2.0)}, {"execution_timeout_s", Num(10.0)}})},
       {"cache_mode", Text("default")},
       {"target_mode", Text("relative")},
       {"target_reference", Obj({{"type", Text("scene_resource")}, {"scene_resource_id", Text("graspable")}})},
       {"offset_reference", Obj({{"type", Text("component_frame")}, {"frame", FrameOf("robot.1", "base")}})},
       {"motion", Obj({{"kind", Text("pose_goal")},
                       {"goal", Obj({{"position_m", Obj({{"x_m", Num(0.0)}, {"y_m", Num(0.0)}, {"z_m", Num(0.1)}})},
                                     {"orientation",
                                      Obj({{"x", Num(0.0)}, {"y", Num(0.0)}, {"z", Num(0.0)}, {"w", Num(1.0)}})}})}})},
       {"collision_rules",
        Arr({everything_else, tip_contact,
             Obj({{"rule_id", Text("leave")}, {"a", TipA()}, {"b", TipB()}, {"release", CanonicalValue(ReleaseSent())}}),
             Obj({{"rule_id", Text("press")},
                  {"a", Arr({Obj({{"kind", Text("collision_body")},
                                  {"component_id", Text("tool.1")},
                                  {"collision_body_id", Text("holder_rod")}}),
                             Obj({{"kind", Text("attached_object")},
                                  {"component_id", Text("tool.1")},
                                  {"collision_body_role_id", Text("holder_rod")}})})},
                  {"b", TipB()},
                  {"contact", Obj({{"end_from_fraction", Num(0.0)},
                                   {"max_penetration_m", Num(0.02)},
                                   {"max_compression_step_m", Num(0.002)},
                                   {"spring_group", Obj({{"component_id", Text("tool.1")},
                                                         {"element_id", Text("holder_rod")},
                                                         {"axis", Arr({Num(0.0), Num(0.0), Num(1.0)})}})}})}})})},
       {"per_joint_dynamics_limits", limits},
       {"motion_interrupt_scopes", Arr({})},
       {"runtime_object_bindings", Arr({})},
       {"planner", Obj({{"search", Text("rrt_connect")}, {"max_nodes", Num(5000.0)}})}});
  const CanonicalValue &sent = M(submit, "operation");
  EXPECT_EQ(content_identity::canonical_json(sent),
            content_identity::canonical_json(TodaysNodeOperation(kIdentities, RequestKeyOf(sent),
                                                                 Target("robot.1", "arm.command"),
                                                                 "execution.trajectory.execute", payload)));
  ExpectCanonicalOperation(sent);
}

// OD-470 (bm) 141 (B): a Program limit with only the velocity set reaches L1
// with all three members, the unset ones as explicit nulls (the host
// requires the three, each nullable).
TEST(OperationIntentBytes, AVelocityOnlyJointLimitReachesL1WithExplicitNulls) {
  Object parameters = RelativeMove();
  for (auto &[name, value] : parameters)
    if (name == "per_joint_dynamics_limits")
      value = Obj({{"joint1", Obj({{"max_velocity_rad_s", Num(1.5)}})}});
  Bench bench({OutcomeKeyOf()}, TargetsReply());
  auto action = bench.rig.Make("motion.move_to_pose", parameters);
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const CanonicalValue &sent = M(context.Last(), "operation");
  const CanonicalValue &payload =
      *sent.find_object_member("participants")->as_array().at(0).find_object_member("payload");
  EXPECT_EQ(*payload.find_object_member("per_joint_dynamics_limits"),
            Obj({{"joint1", Obj({{"max_velocity_rad_s", Num(1.5)},
                                 {"max_acceleration_rad_s2", CanonicalValue()},
                                 {"max_jerk_rad_s3", CanonicalValue()}})}}));
  ExpectCanonicalOperation(sent);
}

TEST(OperationIntentBytes, AServoGrippersSubmitIsTodaysJsonAndTheSchemasCanonicalForm) {
  Object parameters = GripperInputs(0.4);
  parameters.emplace_back("wait_for_duration", Flag(true));
  Bench bench;
  auto action = bench.rig.Make("gripper.command_position", parameters);
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const SentRequest &submit = context.Last();
  const CanonicalValue payload = Obj(
      {{"kind", Text("capability_command")},
       {"command_schema_id", Text("gripper.command_position")},
       {"command_schema_revision", Text(kSchemaId)},
       {"command_value", Obj({{"kind", Text("gripper_position")},
                              {"position", Obj({{"kind", Text("linear_m")}, {"value_m", Num(0.008)}})},
                              {"max_effort", Obj({{"kind", Text("linear_newton")}, {"value_n", Num(10.0)}})}})},
       {"completion_timeout_s", Num(30.0)},
       {"caller_options", Arr({Obj({{"option_id", Text("command_duration_s")}, {"value_s", Num(0.4)}}),
                               Obj({{"option_id", Text("wait_for_duration")}, {"value_bool", Flag(true)}})})}});
  const CanonicalValue &sent = M(submit, "operation");
  EXPECT_EQ(content_identity::canonical_json(sent),
            content_identity::canonical_json(TodaysNodeOperation(kIdentities, RequestKeyOf(sent),
                                                                 Target("tool.1", "gripper.command"),
                                                                 "tool.gripper.command", payload)));
  ExpectCanonicalOperation(sent);
}

}  // namespace
}  // namespace manyforge::program_engine::test
