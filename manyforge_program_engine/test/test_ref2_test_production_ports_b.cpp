// S2.8 step 2, second pass (areas "Request sending" and "Node semantics"):
// the rest of the request content of manyforge_behavior/tests/
// test_production_ports.py that a node action decides: the gripper
// descriptor cases (the engine's ProgramBindingView::Gripper), the set-TCP
// node, the scene commit node, and the motion and control results. The
// binding is the engine's real view (run_starter.cpp), read from the fixture
// here (the same fixture as test_ref2_test_production_ports.cpp, copied). A
// fake link answers by hand; no sleep.

#include "node_action_test_support.hpp"

#include "manyforge_program_engine/run_starter.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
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

[[nodiscard]] CanonicalValue FrameOf(const std::string &component, const std::string &frame) {
  return Obj({{"component_id", Text(component)}, {"frame_id", Text(frame)}});
}

/// A refusal of `ref` carrying its reason (the Kernel's refusal shape).
[[nodiscard]] RunEvent RefusedWith(const RequestRef ref, std::string code, std::string reason) {
  el::Result result = Refused(std::move(code), std::move(reason));
  result.request_id = ref.request_id;
  return LinkFrame{ref.link, result};
}

/// The Manager's refusal of a scene commit with its projection status
/// (manager_daemon.cpp CommandReply: carried in the refusal's details), as
/// test_production_ports.py `_scene_rejection` answers (`not_attempted`).
[[nodiscard]] RunEvent SceneRefusedWith(const RequestRef ref, std::string code, std::string reason,
                                        std::string projection_status = "not_attempted") {
  el::Result result = Refused(std::move(code), std::move(reason));
  std::get<el::LinkError>(result.outcome).details.emplace_back("projection_status",
                                                               CanonicalValue(std::move(projection_status)));
  result.request_id = ref.request_id;
  return LinkFrame{ref.link, result};
}

// --- The mutable descriptor and targets (production_ports.py `_preset_transport`). ---

/// Set `name` to `value` in an object (added when absent).
void Set(Object &object, const std::string &name, CanonicalValue value) {
  for (auto &[member, slot] : object)
    if (member == name) {
      slot = std::move(value);
      return;
    }
  object.emplace_back(name, std::move(value));
}

/// Remove `name` from an object (a no-op when absent).
void Drop(Object &object, const std::string &name) {
  object.erase(std::remove_if(object.begin(), object.end(), [&](const auto &row) { return row.first == name; }),
               object.end());
}

[[nodiscard]] Object Descriptor(const std::string &coordinate = "angular_rad") {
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
          {"named_presets", Arr({preset("released", 0.8), preset("grasp", 0.1), preset("open", 0.2),
                                 preset("closed", 0.3)})}};
}

/// The targets read of the run start with the given descriptor and identity
/// (`command_revision` is the component command's schema revision).
[[nodiscard]] Object Targets(const std::optional<Object> &descriptor, const Object &identity,
                             const std::string &command_revision = kSchemaId) {
  CanonicalValue::Array components;
  if (descriptor.has_value())
    components.push_back(Obj({{"controllable_component_id", Text("tool.1")},
                              {"targets", Arr({Obj({{"command_target_id", Text("gripper.command")},
                                                    {"operation_capability_id", Text("tool.gripper.command")},
                                                    {"presentation", Text("gripper")},
                                                    {"command", Obj({{"command_schema_id", Text("gripper.command_position")},
                                                                     {"command_schema_revision", Text(command_revision)},
                                                                     {"target_descriptor", CanonicalValue(*descriptor)}})}})})}}));
  return {{"identity", CanonicalValue(identity)},
          {"targets", Obj({{"schema_version", Text("manyforge.execution_targets.v5")},
                           {"components", CanonicalValue(std::move(components))}})}};
}

[[nodiscard]] Object Identity() {
  return {{"cell_id", Text("cell-1")}, {"graph_revision", Text(kGraphId)}, {"retained_bundle_id", Text(kBundleId)}};
}

/// The Program Binding (the captured form run_starter.cpp reads): the robot's
/// arm, the tool's gripper with its command schema, the frames, the touch
/// body, and the two cell signals of the io cases. `pneumatic` gives the tool
/// its pneumatic valves.
[[nodiscard]] CanonicalValue BindingValue(const bool pneumatic = false) {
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
                                   {"pneumatic_io", pneumatic ? Obj({{"valves", Arr({})}}) : CanonicalValue()}});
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

/// A bench: one Rig whose binding is the Program Binding read at its start.
struct Bench {
  explicit Bench(std::vector<KeyDeclaration> keys = {}, const Object &targets = Targets(Descriptor(), Identity()),
                 const bool pneumatic = false)
      : view(Read(targets, pneumatic)), rig(std::move(keys)) {
    rig.services.binding = view.get();
  }

  static std::unique_ptr<ProgramBindingView> Read(const Object &targets, const bool pneumatic) {
    auto read = ProgramBindingView::Read(BindingValue(pneumatic), targets, 3U);
    if (auto *found = std::get_if<std::unique_ptr<ProgramBindingView>>(&read))
      return std::move(*found);
    ADD_FAILURE() << "the fixture Program Binding does not read";
    return nullptr;
  }

  std::unique_ptr<ProgramBindingView> view;
  Rig rig;
};

[[nodiscard]] Object GripperInputs(const double duration_s = 0.8) {
  return {{"target", Target("tool.1", "gripper.command")},
          {"position", Obj({{"kind", Text("linear_m")}, {"value_m", Num(0.008)}})},
          {"max_effort", Obj({{"kind", Text("linear_newton")}, {"value_n", Num(10.0)}})},
          {"command_duration_s", Num(duration_s)},
          {"completion_timeout_s", Num(30.0)}};
}

[[nodiscard]] const CanonicalValue &M(const OutgoingRequest &request, const std::string_view name) {
  return Member(request.members, name);
}

[[nodiscard]] const CanonicalValue *FindMember(const Object &object, const std::string_view name) {
  for (const auto &[member, value] : object)
    if (member == name)
      return &value;
  return nullptr;
}

/// The one participant's payload of a submit.
[[nodiscard]] const Object &Payload(const OutgoingRequest &request) {
  const Object &operation = M(request, "operation").as_object();
  const Object &participant = Member(operation, "participants").as_array().at(0).as_object();
  return Member(participant, "payload").as_object();
}

// --- Gripper descriptor refusals (production_ports.py v5 descriptor cases). ---

// KEEP-AS-REFERENCE test_production_ports.py::test_named_gripper_alias_refuses_old_or_incomplete_v5_descriptor
// Every row is refused before any request: the old schema and the target
// cross the retained binding, and the v5 output semantics (`actuation_kind`,
// `output_mode`, `completion_policy`, `grasp_confirmation_policy`) must be
// present and one complete row of the mode-policy matrix
// (ProgramBindingView::Gripper, production_ports.py `_gripper_descriptor`).
TEST(GripperDescriptor, NamedGripperAliasRefusesOldOrIncompleteV5Descriptor) {
  struct Case {
    std::string name;
    std::function<void(Object &)> mutate;
  };
  const std::vector<Case> cases{
      {"old_version", [](Object &d) { Set(d, "schema_version", Text("manyforge.manual_control_gripper_descriptor.v4")); }},
      {"missing_target", [](Object &d) { Drop(d, "target"); }},
      {"wrong_target", [](Object &d) { Set(d, "target", Obj({{"component_id", Text("tool.1")}, {"command_target_id", Text("other.command")}})); }},
      {"missing_mode", [](Object &d) { Drop(d, "output_mode"); }},
      {"null_mode", [](Object &d) { Set(d, "output_mode", CanonicalValue()); }},
      {"unknown_mode", [](Object &d) { Set(d, "output_mode", Text("off")); }},
      {"position_none", [](Object &d) { Set(d, "output_mode", Text("none")); }},
      {"missing_actuation", [](Object &d) { Drop(d, "actuation_kind"); }},
      {"unknown_actuation", [](Object &d) { Set(d, "actuation_kind", Text("unknown")); }},
      {"missing_completion", [](Object &d) { Drop(d, "completion_policy"); }},
      {"wrong_confirmation", [](Object &d) { Set(d, "grasp_confirmation_policy", Text("not_required")); }},
      {"missing_confirmation", [](Object &d) { Drop(d, "grasp_confirmation_policy"); }},
  };
  for (const auto &kase : cases) {
    SCOPED_TRACE(kase.name);
    Object descriptor = Descriptor();
    kase.mutate(descriptor);
    Bench bench({}, Targets(descriptor, Identity()));
    Object parameters = GripperInputs();
    for (auto &[name, value] : parameters)
      if (name == "position")
        value = Obj({{"kind", Text("named_preset")}, {"name", Text("open")}});
    auto action = bench.rig.Make("gripper.command_position", parameters);
    auto context = bench.rig.Context();
    const LeafStep step = action->Enter(context);
    EXPECT_TRUE(step.failed());
    EXPECT_TRUE(context.sent.empty());
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_named_gripper_alias_refuses_unverified_metadata_before_command
// Every row is refused before any request: a missing reference, a missing or
// duplicate preset, a non-finite or out of limits master position
// (`_number`: finite only), a unit, a source kind, a foreign target, a
// foreign schema revision, a foreign graph or bundle.
TEST(GripperDescriptor, NamedGripperAliasRefusesUnverifiedMetadataBeforeCommand) {
  struct Case {
    std::string name;
    std::function<void(Object &, Object &, Object &)> mutate;  // descriptor, identity, component command
  };
  const std::vector<Case> cases{
      {"missing_reference", [](Object &d, Object &, Object &) { Set(d, "open_state_ref", CanonicalValue()); }},
      {"missing_preset", [](Object &d, Object &, Object &) {
         const CanonicalValue presets = Member(d, "named_presets");
         CanonicalValue::Array rows;
         for (const auto &row : presets.as_array())
           if (Member(row.as_object(), "name") != Text("released"))
             rows.push_back(row);
         Set(d, "named_presets", CanonicalValue(std::move(rows)));
       }},
      {"duplicate_preset", [](Object &d, Object &, Object &) {
         CanonicalValue presets = Member(d, "named_presets");
         CanonicalValue::Array rows = presets.as_array();
         rows.push_back(rows.front());
         Set(d, "named_presets", CanonicalValue(std::move(rows)));
       }},
      {"out_of_limits", [](Object &d, Object &, Object &) {
         CanonicalValue presets = Member(d, "named_presets");
         CanonicalValue::Array rows = presets.as_array();
         Object first = rows.front().as_object();
         Set(first, "master_position", Num(2.0));
         rows.front() = CanonicalValue(std::move(first));
         Set(d, "named_presets", CanonicalValue(std::move(rows)));
       }},
      {"unit", [](Object &d, Object &, Object &) { Set(d, "unit", Text("m")); }},
      {"source_kind", [](Object &d, Object &, Object &) { Set(d, "source_kind", Text("component_local")); }},
      {"target", [](Object &d, Object &, Object &) { Set(d, "command_target_id", Text("foreign")); }},
      {"command_schema", [](Object &, Object &, Object &c) { Set(c, "command_schema_revision", Text(Digest('f'))); }},
      {"graph", [](Object &, Object &i, Object &) { Set(i, "graph_revision", Text(Digest('f'))); }},
      {"bundle", [](Object &, Object &i, Object &) { Set(i, "retained_bundle_id", Text(Digest('f'))); }},
  };
  // The non-finite master position: a canonical value (I-JSON, the host's
  // wire) cannot carry one, so it never reaches the node.
  EXPECT_ANY_THROW(static_cast<void>(Num(std::nan(""))));
  for (const auto &kase : cases) {
    SCOPED_TRACE(kase.name);
    Object descriptor = Descriptor();
    Object identity = Identity();
    Object component_command{};  // The component's schema row is set by the Targets argument.
    kase.mutate(descriptor, identity, component_command);
    Bench bench({}, Targets(descriptor, identity, kase.name == "command_schema" ? Digest('f') : kSchemaId));
    Object parameters = GripperInputs();
    for (auto &[name, value] : parameters)
      if (name == "position")
        value = Obj({{"kind", Text("named_preset")}, {"name", Text("open")}});
    auto action = bench.rig.Make("gripper.command_position", parameters);
    auto context = bench.rig.Context();
    const LeafStep step = action->Enter(context);
    EXPECT_TRUE(step.failed());
    EXPECT_TRUE(context.sent.empty());
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_numeric_gripper_reuses_verified_descriptor_and_refuses_before_effect
// A numeric servo command reads and checks the descriptor too
// (production_ports.py `_gripper_payload` with `capture_timing`): a missing
// type, a policy outside the matrix, a non-finite or negative duration, a
// foreign graph or bundle, a missing schema contract, inverted limits and a
// wrong unit are each refused before any request.
TEST(GripperDescriptor, NumericGripperReusesVerifiedDescriptorAndRefusesBeforeEffect) {
  struct Case {
    std::string name;
    std::function<void(Object &, Object &)> mutate;  // descriptor, identity
  };
  const std::vector<Case> cases{
      {"missing_type", [](Object &d, Object &) { Drop(d, "actuation_kind"); }},
      {"policy", [](Object &d, Object &) { Set(d, "completion_policy", Text("output_delivery")); }},
      {"duration_negative", [](Object &d, Object &) { Set(d, "command_duration_s", Num(-1.0)); }},
      {"graph", [](Object &, Object &i) { Set(i, "graph_revision", Text("foreign")); }},
      {"bundle", [](Object &, Object &i) { Set(i, "retained_bundle_id", Text("foreign")); }},
      {"schema", [](Object &d, Object &) { Set(d, "contracts", Obj({})); }},
      {"limits", [](Object &d, Object &) { Set(d, "min_position", Num(2.0)); }},
      {"unit", [](Object &d, Object &) { Set(d, "unit", Text("rad")); }},
  };
  // A non-finite duration cannot be carried by a canonical value (I-JSON).
  EXPECT_ANY_THROW(static_cast<void>(Num(std::nan(""))));
  for (const auto &kase : cases) {
    SCOPED_TRACE(kase.name);
    Object descriptor = Descriptor("linear_m");
    Object identity = Identity();
    kase.mutate(descriptor, identity);
    Bench bench({}, Targets(descriptor, identity));
    auto action = bench.rig.Make("gripper.command_position", GripperInputs());
    auto context = bench.rig.Context();
    const LeafStep step = action->Enter(context);
    EXPECT_TRUE(step.failed());
    EXPECT_TRUE(context.sent.empty());
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_numeric_gripper_accepts_explicit_unconfigured_legacy_descriptor_without_dwell
// Partial: the unconfigured legacy fields (actuation, output, completion,
// confirmation, duration and named presets absent) leave the numeric command
// sendable; the metadata the Python port reports is not a node output.
TEST(GripperDescriptor, NumericGripperAcceptsExplicitUnconfiguredLegacyDescriptorWithoutDwell) {
  Object descriptor = Descriptor("linear_m");
  for (const std::string name : {"actuation_kind", "output_mode", "completion_policy", "grasp_confirmation_policy",
                                 "command_duration_s", "named_presets"})
    Set(descriptor, name, CanonicalValue());
  Bench bench({}, Targets(descriptor, Identity()));
  auto action = bench.rig.Make("gripper.command_position", GripperInputs());
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "submit");
}

// KEEP-AS-REFERENCE test_production_ports.py::test_numeric_gripper_keeps_descriptor_owner_for_effect_submit_cas
// Partial: the intent carries the captured Program Binding's expected graph
// and retained bundle, the compare-and-set the submit is refused on. The
// Python test replaces the owner's identity after its read; the engine reads
// the identity once, at the run start (run_starter.cpp ProgramBindingView::Read),
// so the replacement has no node-level equivalent and is not run here.
TEST(GripperDescriptor, NumericGripperKeepsDescriptorOwnerForEffectSubmitCas) {
  Bench bench({}, Targets(Descriptor("linear_m"), Identity()));
  auto action = bench.rig.Make("gripper.command_position", GripperInputs());
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const Object &operation = M(context.Last(), "operation").as_object();
  EXPECT_EQ(Member(operation, "expected_graph_revision"), Text(kGraphId));
  EXPECT_EQ(Member(operation, "expected_retained_bundle_id"), Text(kBundleId));
  EXPECT_EQ(Member(operation, "program_binding_id"), Text(kBindingId));
}

// --- Set TCP (production_ports.py set-TCP cases). ---

[[nodiscard]] Object SetTcpInputs(const CanonicalValue &tcp) {
  return {{"target", Target("robot.1", "arm.command")}, {"tcp", tcp}};
}

[[nodiscard]] CanonicalValue FlangeEntry() {
  return Obj({{"kind", Text("entry")}, {"target", Target("robot.1", "arm.command")}, {"frame", FrameOf("robot.1", "flange")}});
}

// KEEP-AS-REFERENCE test_production_ports.py::test_set_tcp_current_lowers_blackboard_entry_before_submission
// Partial: the entry selector is sent as the submitted TCP. The `current` row
// reads the derived active-TCP blackboard key and is not run here.
TEST(SetTcpNode, SetTcpSendsItsEntrySelectorAsTheSubmittedTcp) {
  Bench bench;
  auto action = bench.rig.Make("motion.set_tcp", SetTcpInputs(FlangeEntry()), "set-tcp");
  auto context = bench.rig.Context("set-tcp");
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "submit");
  EXPECT_EQ(Member(Payload(context.Last()), "kind"), Text("set_tcp"));
  EXPECT_EQ(Member(Payload(context.Last()), "tcp"), FlangeEntry());
}

// KEEP-AS-REFERENCE test_production_ports.py::test_set_tcp_result_is_applied_before_success
// Partial: the completed Set TCP ends the node with success and its operation
// is acknowledged after the result. The store write of the confirmed TCP is
// the pushed active-TCP fact (F7, OD-406), not the node's, so it is not run.
TEST(SetTcpNode, SetTcpResultIsAppliedBeforeSuccess) {
  Bench bench;
  auto action = bench.rig.Make("motion.set_tcp", SetTcpInputs(FlangeEntry()), "set-tcp");
  auto context = bench.rig.Context("set-tcp");
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep done = action->Resume(
      context, ResultOf(context.LastRef(),
                        {{"outcome", Text("succeeded")},
                         {"operation", Obj({{"operation_id", Int(101)}, {"operation_revision", Int(2)}})}}));
  EXPECT_TRUE(done.succeeded());
  ASSERT_FALSE(bench.rig.after.requests.empty());
  EXPECT_EQ(bench.rig.after.requests.back().command, "acknowledge_completed");
}

// KEEP-AS-REFERENCE test_production_ports.py::test_admitted_set_tcp_failure_applies_confirmed_value_before_failure
// Partial: the admitted failure ends the node with its code (the Python
// reason `tcp_offset_not_applied` is the host's detail, not compared). The
// confirmed value's store write is the pushed F7 (OD-406).
TEST(SetTcpNode, AdmittedSetTcpFailureKeepsItsCodeBeforeTheFailure) {
  Bench bench;
  auto action = bench.rig.Make("motion.set_tcp", SetTcpInputs(FlangeEntry()), "set-tcp");
  auto context = bench.rig.Context("set-tcp");
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep step = action->Resume(context, RefusedWith(context.LastRef(), "execution_rejected", "tcp_offset_not_applied"));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code, "execution_rejected");
}

// --- Scene commit (production_ports.py scene node cases). ---

[[nodiscard]] Object SceneFacts(const std::optional<CanonicalValue> &generation = std::nullopt) {
  Object facts{{"projection_revision", Obj({{"retained_bundle_id", Text(kBundleId)},
                                               {"graph_revision", Text(kGraphId)},
                                               {"scene_revision", Text("scene-1")}})}, {"attachments", Arr({})}};
  if (generation.has_value())
    facts.emplace_back("admission_generation", *generation);
  return facts;
}

[[nodiscard]] Object AttachParameters() {
  return {{"scene_resource_id", Text("graspable")},
          {"target", Target("robot.1", "arm.command")},
          {"carrier_frame_ref", FrameOf("robot.1", "tcp")},
          {"touch_bodies", Arr({Obj({{"component_id", Text("robot.1")}, {"collision_body_id", Text("tool_collision")}})})}};
}

// KEEP-AS-REFERENCE test_production_ports.py::test_scene_node_never_retries_a_refused_commit
// The Python rows are (code, reason): ("stale_revision", "scene_advanced")
// and ("stale_generation", "claim_owner_epoch_stale"). The node sends one
// commit and ends with the refusal's code; no second send.
TEST(SceneCommitNode, SceneNodeNeverRetriesARefusedCommit) {
  for (const auto &[code, reason] : std::vector<std::pair<std::string, std::string>>{
           {"stale_revision", "scene_advanced"}, {"stale_generation", "claim_owner_epoch_stale"}}) {
    SCOPED_TRACE(code);
    Bench bench;
    auto action = bench.rig.Make("scene.attach_carried_object", AttachParameters(), "attach");
    auto context = bench.rig.Context("attach");
    context.facts[SceneRevisionFactKey()] = SceneFacts();
    ASSERT_TRUE(action->Enter(context).running());
    const LeafStep step = action->Resume(context, SceneRefusedWith(context.LastRef(), code, reason));
    ASSERT_TRUE(step.failed());
    EXPECT_EQ(step.failure()->code, code);
    EXPECT_EQ(context.sent.size(), 1U);
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_scene_node_failure_keeps_the_owner_reason
// Partial: the owner's refusal code is kept (the message's reason suffix is
// the Python port's rendering, not compared).
TEST(SceneCommitNode, SceneNodeFailureKeepsTheOwnerReason) {
  Bench bench;
  auto action = bench.rig.Make("scene.detach_carried_object",
                               {{"scene_resource_id", Text("graspable")}, {"target", Target("robot.1", "arm.command")}},
                               "detach");
  auto context = bench.rig.Context("detach");
  context.facts[SceneRevisionFactKey()] = {
      {"projection_revision", Obj({{"retained_bundle_id", Text(kBundleId)},
                                               {"graph_revision", Text(kGraphId)},
                                               {"scene_revision", Text("scene-1")}})},
      {"attachments", Arr({Obj({{"scene_resource_id", Text("graspable")},
                                {"controllable_component_id", Text("robot.1")},
                                {"command_target_id", Text("arm.command")},
                                {"carried_object_attachment_id", Text("attachment-1")},
                                {"carried_object_attachment_revision", Text("revision-1")}})})}};
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep step =
      action->Resume(context, SceneRefusedWith(context.LastRef(), "invalid_request", "observed_state_unavailable_at_evaluation_time"));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code, "invalid_request");
  EXPECT_EQ(*FindMember(step.failure()->details, "reason"), Text("observed_state_unavailable_at_evaluation_time"));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_scene_node_commit_key_follows_the_admission_generation
// Partial: the commit carries the admission generation of the cell it was
// read under (the generation the Python port resends or advances). The
// replay of a rejected key is the port's resend; the node mints one key per
// request and never resends.
TEST(SceneCommitNode, SceneNodeCommitKeyFollowsTheAdmissionGeneration) {
  Bench bench;
  auto action = bench.rig.Make("scene.attach_carried_object", AttachParameters(), "attach");
  auto context = bench.rig.Context("attach");
  context.facts[SceneRevisionFactKey()] = SceneFacts();
  context.facts[CellFactKey()] = {{"admission_generation", Int(9)}};
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_EQ(Member(M(context.Last(), "transaction").as_object(), "expected_admission_generation"), Int(9));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_a_lost_scene_reply_is_an_unknown_outcome_never_resubmitted
// The engine's lost reply is its Manager link closing before the commit's
// result (an invalid reply frame closes the link, engine_link_connection.cpp;
// LinkLost, OD-405): the outcome is unknown, the node fails with
// scene_program_request_failed (the Python port's SceneOutcomeUnknownError
// has no `code`), the link's code is its typed cause, and the commit is
// never sent again.
TEST(SceneCommitNode, ALostSceneReplyIsAnUnknownOutcomeNeverResubmitted) {
  Bench bench;
  auto action = bench.rig.Make("scene.attach_carried_object", AttachParameters(), "attach");
  auto context = bench.rig.Context("attach");
  context.facts[SceneRevisionFactKey()] = SceneFacts();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.LastRef().link, LinkId::kManager);
  const LeafStep step = action->Resume(context, LinkLost{LinkId::kManager, nullptr});
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code, "scene_program_request_failed");
  EXPECT_EQ(*FindMember(step.failure()->details, "outcome"), Text("unknown"));
  EXPECT_EQ(*FindMember(step.failure()->details, "reason"), Text("manager_connection_lost"));
  EXPECT_EQ(context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_scene_commit_transport_failure_keeps_its_typed_cause_as_unknown
// The transport's failure leaves the outcome unknown: the Python port raises
// SceneOutcomeUnknownError, which has no `code` (the node fails with
// scene_program_request_failed, production_ports.py scene `invoke`), its
// typed cause kept (`cause_code`): the node's reason. Sent once.
TEST(SceneCommitNode, SceneCommitTransportFailureKeepsItsTypedCauseAsUnknown) {
  Bench bench;
  auto action = bench.rig.Make("scene.attach_carried_object", AttachParameters(), "attach");
  auto context = bench.rig.Context("attach");
  context.facts[SceneRevisionFactKey()] = SceneFacts();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep step =
      action->Resume(context, RefusedWith(context.LastRef(), "manager_command_unavailable", "connect_refused"));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code, "scene_program_request_failed");
  EXPECT_EQ(*FindMember(step.failure()->details, "outcome"), Text("unknown"));
  EXPECT_EQ(*FindMember(step.failure()->details, "reason"), Text("manager_command_unavailable"));
  EXPECT_EQ(context.sent.size(), 1U);
}

// production_ports.py `_scene_result`: a refusal whose projection is
// uncertain (`failed_projection_uncertain`) has no proven result: unknown,
// scene_program_request_failed with the owner's code as its reason.
TEST(SceneCommitNode, AnUncertainProjectionRefusalIsAnUnknownOutcome) {
  Bench bench;
  auto action = bench.rig.Make("scene.attach_carried_object", AttachParameters(), "attach");
  auto context = bench.rig.Context("attach");
  context.facts[SceneRevisionFactKey()] = SceneFacts();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep step = action->Resume(
      context, SceneRefusedWith(context.LastRef(), "scene_projection_failed", "provider_lost", "failed_projection_uncertain"));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code, "scene_program_request_failed");
  EXPECT_EQ(*FindMember(step.failure()->details, "outcome"), Text("unknown"));
  EXPECT_EQ(*FindMember(step.failure()->details, "reason"), Text("scene_projection_failed"));
  EXPECT_EQ(context.sent.size(), 1U);
}

// --- Motion and control results (production_ports.py result cases). ---

// KEEP-AS-REFERENCE test_production_ports.py::test_completed_operation_is_acknowledged_with_exact_revision
// The completed motion is acknowledged once, at its completed revision, after
// its result (contract §3.2); the node reads nothing further.
TEST(MotionResult, CompletedOperationIsAcknowledgedWithExactRevision) {
  Bench bench({OutcomeKeyOf()});
  auto action = bench.rig.Make("motion.move_to_pose",
                               {{"target", Target("robot.1", "arm.command")},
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
                                {"preempted_result", Text("failure")}});
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep done = action->Resume(
      context, ResultOf(context.LastRef(), {{"outcome", Text("succeeded")},
                                            {"operation", Obj({{"operation_id", Int(4)}, {"operation_revision", Int(7)}})}}));
  EXPECT_TRUE(done.succeeded());
  ASSERT_EQ(bench.rig.after.requests.size(), 1U);
  EXPECT_EQ(bench.rig.after.requests[0].command, "acknowledge_completed");
  EXPECT_EQ(Member(Member(bench.rig.after.requests[0].members, "request").as_object(), "expected_operation_revision"),
            Int(7));
  EXPECT_EQ(Member(Member(bench.rig.after.requests[0].members, "request").as_object(), "operation_id"), Int(4));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_a_newcomer_refused_by_priority_names_the_winner
// The Kernel's admission refusal names the winner in its details
// (resource_addressed_kernel_takeover.cpp: winner_operation_id,
// winner_node_instance_id, winner_node_attempt_id); the node fails with
// refused_by_priority and carries the winner exactly as reported
// (v2_owner.py `_on_priority_refusal`).
TEST(MotionResult, ANewcomerRefusedByPriorityNamesTheWinner) {
  Bench bench({OutcomeKeyOf()});
  auto action = bench.rig.Make("motion.move_to_pose",
                               {{"target", Target("robot.1", "arm.command")},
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
                                {"preempted_result", Text("failure")}});
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  el::Result refused;
  refused.request_id = context.LastRef().request_id;
  refused.outcome = el::LinkError{"refused_by_priority", "a higher-priority motion holds the robot",
                                  {{"winner_operation_id", Text("1")},
                                   {"winner_node_instance_id", Text("winner")},
                                   {"winner_node_attempt_id", Text("1")}},
                                  "kernel"};
  const LeafStep step = action->Resume(context, LinkFrame{context.LastRef().link, refused});
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code, "refused_by_priority");
  const CanonicalValue *winner = FindMember(step.failure()->details, "winner_operation_id");
  ASSERT_NE(winner, nullptr);
  EXPECT_EQ(*winner, Text("1"));
  EXPECT_EQ(*FindMember(step.failure()->details, "winner_node_instance_id"), Text("winner"));
  EXPECT_EQ(*FindMember(step.failure()->details, "winner_node_attempt_id"), Text("1"));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_rules_set_active_is_one_immediate_kernel_call
// The refusal keeps the kernel's code (`rule_unknown`); one call.
TEST(ControlResult, RulesSetActiveIsOneImmediateKernelCall) {
  {
    Bench bench;
    auto action = bench.rig.Make("rules.set_active", {{"rule_id", Text("curtain")}, {"active", Flag(true)}}, "rule");
    auto context = bench.rig.Context("rule");
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(context.Last().command, "set_rule_active");
    EXPECT_TRUE(action->Resume(context, ResultOf(context.LastRef(), {})).succeeded());
  }
  {
    Bench bench;
    auto action = bench.rig.Make("rules.set_active", {{"rule_id", Text("missing")}, {"active", Flag(false)}}, "rule.2");
    auto context = bench.rig.Context("rule.2");
    ASSERT_TRUE(action->Enter(context).running());
    const LeafStep step = action->Resume(context, RefusedWith(context.LastRef(), "rule_unknown", "Rule missing is not in the Deployment"));
    ASSERT_TRUE(step.failed());
    EXPECT_EQ(step.failure()->code, "rule_unknown");
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_clear_outside_change_names_the_bound_output_and_writes_nothing
// The bound output is named in one call; an input is refused before any call
// (the direction check of the signal binding).
TEST(ControlResult, ClearOutsideChangeNamesTheBoundOutputAndWritesNothing) {
  {
    Bench bench;
    auto action = bench.rig.Make("io.clear_outside_change",
                                 {{"signal", Obj({{"component_id", Text("io.2")}, {"signal_name", Text("valve.a")}})}},
                                 "clear");
    auto context = bench.rig.Context("clear");
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(context.Last().command, "clear_outside_change");
    EXPECT_EQ(Member(context.Last().members, "controllable_component_id"), Text("io.2"));
    EXPECT_EQ(Member(context.Last().members, "signal_name"), Text("valve.a"));
  }
  {
    Bench bench;
    auto action = bench.rig.Make("io.clear_outside_change",
                                 {{"signal", Obj({{"component_id", Text("io.3")}, {"signal_name", Text("part")}})}},
                                 "clear.2");
    auto context = bench.rig.Context("clear.2");
    const LeafStep step = action->Enter(context);
    ASSERT_TRUE(step.failed());
    EXPECT_EQ(step.failure()->code, "io_signal_direction_mismatch");
    EXPECT_TRUE(context.sent.empty());
  }
}

// --- Pneumatic gripper (production_ports.py pneumatic cases). ---

/// A preset of the descriptor (`{name, master, coordinates}`).
[[nodiscard]] CanonicalValue Preset(const std::string &name, const double value) {
  return Obj({{"name", Text(name)},
              {"master_position", Num(value)},
              {"coordinates", Arr({Obj({{"source_coordinate_name", Text("finger_joint")}, {"position", Num(value)}})})}});
}

/// The pneumatic descriptor: `released` (open) at 0.5, `grasp` (closed) at 0.0,
/// linear metres, as the Python port's pneumatic fixture.
[[nodiscard]] Object PneumaticDescriptor() {
  Object descriptor = Descriptor("linear_m");
  Set(descriptor, "actuation_kind", Text("pneumatic"));
  Set(descriptor, "completion_policy", Text("output_delivery"));
  Set(descriptor, "grasp_confirmation_policy", Text("not_required"));
  Set(descriptor, "named_presets", Arr({Preset("released", 0.5), Preset("grasp", 0.0), Preset("open", 0.2),
                                        Preset("closed", 0.3)}));
  return descriptor;
}

[[nodiscard]] Object PneumaticInputs(CanonicalValue position, const double duration_s = 0.8) {
  return {{"target", Target("tool.1", "gripper.command")},
          {"position", std::move(position)},
          {"max_effort", Obj({{"kind", Text("linear_newton")}, {"value_n", Num(10.0)}})},
          {"command_duration_s", Num(duration_s)},
          {"completion_timeout_s", Num(30.0)}};
}

[[nodiscard]] const Object &LogicalPayload(const OutgoingRequest &request) {
  const Object &logical = M(request, "logical_operation").as_object();
  const Object &operation = Member(logical, "operation").as_object();
  return Member(Member(operation, "participants").as_array().at(0).as_object(), "payload").as_object();
}

// KEEP-AS-REFERENCE test_production_ports.py::test_pneumatic_held_result_drains_without_successor_retry_or_resend
// Partial: one command to the gripper element, its dwell as the element's
// remaining Program time; the logical operation's caller_options carry the
// authored duration (production_ports.py `pneumatic_plan`: the logical
// command is the node's parameters with the open or closed alias).
TEST(PneumaticGripper, PneumaticHeldResultDrainsWithoutSuccessorRetryOrResend) {
  for (const double duration_s : {0.0, 0.35}) {
    SCOPED_TRACE("duration " + std::to_string(duration_s));
    Bench bench({}, Targets(PneumaticDescriptor(), Identity()), /*pneumatic=*/true);
    auto action = bench.rig.Make("gripper.command_position", PneumaticInputs(Named("open"), duration_s));
    auto context = bench.rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(context.Last().command, "gripper_command");
    EXPECT_EQ(Member(context.Last().element, "kind"), Text("gripper"));
    EXPECT_EQ(M(context.Last(), "remaining_dwell_s"), Num(duration_s));
    EXPECT_EQ(Member(LogicalPayload(context.Last()), "caller_options"),
              Arr({Obj({{"option_id", Text("command_duration_s")}, {"value_s", Num(duration_s)}})}));
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_final_pneumatic_failure_keeps_result_and_exact_ack_revision
// Partial: the final failure ends the node with the host's code. The exact
// acknowledgement and the result's reads belong to the gripper element's
// logical operation (D22), which the node does not acknowledge.
TEST(PneumaticGripper, FinalPneumaticFailureKeepsItsResult) {
  Bench bench({}, Targets(PneumaticDescriptor(), Identity()), /*pneumatic=*/true);
  auto action = bench.rig.Make("gripper.command_position", PneumaticInputs(Named("open")));
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep step = action->Resume(
      context, ResultOf(context.LastRef(),
                        {{"outcome", Text("failed")},
                         {"terminal_error", Obj({{"code", Text("command_failed")},
                                                 {"message", Text("pneumatic output was not confirmed as sent")},
                                                 {"details", Obj({{"reason", Text("delivery_reply_lost")}})}})}}));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code, "command_failed");
}

// KEEP-AS-REFERENCE test_production_ports.py::test_pneumatic_plan_uses_endpoint_and_false_before_true
// Partial: the logical position is the open or closed alias nearest the
// request (a tie is closed), of the gripper's kind. The valve order (false
// before true) is the element's and is not checked here.
TEST(PneumaticGripper, PneumaticPlanUsesEndpointAndFalseBeforeTrue) {
  const std::vector<std::pair<CanonicalValue, std::pair<std::string, double>>> rows{
      {Named("open"), {"open", 0.5}},
      {Named("closed"), {"close", 0.0}},
      {Linear(0.25), {"close", 0.0}},
  };
  for (const auto &[position, expected] : rows) {
    SCOPED_TRACE(expected.first);
    Bench bench({}, Targets(PneumaticDescriptor(), Identity()), /*pneumatic=*/true);
    Object parameters = PneumaticInputs(position);
    parameters.emplace_back("required_inputs", Arr({Obj({{"input", Text("workpiece_grasped")}, {"value", Flag(true)}})}));
    auto action = bench.rig.Make("gripper.command_position", parameters);
    auto context = bench.rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    EXPECT_EQ(M(context.Last(), "position"), Text(expected.first));
    EXPECT_EQ(Member(Member(LogicalPayload(context.Last()), "command_value").as_object(), "position"),
              Linear(expected.second));
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_unadmitted_pneumatic_command_remains_held_without_a_send
// Partial: a command refused by the run's stop fence before admission is
// NOT STARTED with no failure. The Python port holds the command before its
// Enter; the engine sends at Enter and the run owner keeps it from Enter while
// the run is held, so only the refusal's handling is checked here.
TEST(PneumaticGripper, UnadmittedPneumaticCommandRemainsHeldWithoutAFailure) {
  Bench bench({}, Targets(PneumaticDescriptor(), Identity()), /*pneumatic=*/true);
  auto action = bench.rig.Make("gripper.command_position", PneumaticInputs(Named("open")));
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep step = action->Resume(context, RefusedWith(context.LastRef(), "program_node_stop_fence_active", "held"));
  EXPECT_FALSE(step.failed());
}

// KEEP-AS-REFERENCE test_production_ports.py::test_pneumatic_valve_rows_write_their_signal_ids_without_kernel_operations
// Partial: one output write of a bound valve, its signal id and value, as one
// request to the io element; the second valve of the Python test is not bound
// in this fixture.
TEST(PneumaticGripper, PneumaticValveRowsWriteTheirSignalIdsWithoutKernelOperations) {
  Bench bench;
  auto action = bench.rig.Make("io.set_output",
                               {{"signal", Obj({{"component_id", Text("io.2")}, {"signal_name", Text("valve.a")}})},
                                {"value", Flag(false)}},
                               "valve");
  auto context = bench.rig.Context("valve");
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "set_io_output");
  EXPECT_EQ(Member(Member(context.Last().members, "request").as_object(), "signal_id"), Text("io.2/valve.a"));
  EXPECT_EQ(Member(Member(context.Last().members, "request").as_object(), "value"), Flag(false));
  EXPECT_EQ(context.Last().element.at(0).first, "kind");
}

// KEEP-AS-REFERENCE test_production_ports.py::test_pneumatic_grasp_confirmation_reads_the_mapped_workpiece_input
// Partial: the authored required inputs travel with the gripper command; the
// mapped workpiece read and the metadata are the element's.
TEST(PneumaticGripper, PneumaticGraspConfirmationReadsTheMappedWorkpieceInput) {
  for (const std::string name : {"open", "closed"}) {
    SCOPED_TRACE(name);
    Bench bench({}, Targets(PneumaticDescriptor(), Identity()), /*pneumatic=*/true);
    Object parameters = PneumaticInputs(Named(name));
    const CanonicalValue required = Arr({Obj({{"input", Text("workpiece_grasped")}, {"value", Flag(true)}})});
    parameters.emplace_back("required_inputs", required);
    auto action = bench.rig.Make("gripper.command_position", parameters);
    auto context = bench.rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    EXPECT_EQ(M(context.Last(), "required_inputs"), required);
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_gripper_status_read_carries_typed_grasp_evidence
// Partial: the status read reaches `reached` on a completed gripper state for
// each grasp answer. The typed grasp evidence is not a node output.
TEST(GripperStatus, GripperStatusReadCarriesTypedGraspEvidence) {
  for (const std::optional<bool> confirmed : {std::optional<bool>{true}, std::optional<bool>{false}, std::optional<bool>{}}) {
    Bench bench;
    auto action = bench.rig.Make("gripper.check_status",
                                 {{"target", Target("tool.1", "gripper.command")}, {"expected_state", Text("reached")}},
                                 "grasp");
    auto context = bench.rig.Context("grasp");
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(context.Last().command, "query_target");
    Object value{{"state", Text("completed")}, {"command_id", Int(1)}, {"generation", Int(2)}};
    if (confirmed.has_value())
      value.emplace_back("grasp_confirmed", Flag(*confirmed));
    EXPECT_TRUE(action->Resume(context, ResultOf(context.LastRef(), {{"target_observation", Obj({{"value", CanonicalValue(value)}})}}))
                    .succeeded());
  }
}

// --- Planning (production_ports.py pick and place planning cases). ---

[[nodiscard]] CanonicalValue Envelope() {
  const CanonicalValue zero = Arr({Num(0.0), Num(0.0), Num(0.0)});
  return Obj({{"position_min_m", zero},
              {"position_max_m", zero},
              {"orientation_rpy_min_deg", zero},
              {"orientation_rpy_max_deg", zero}});
}

/// The pick parameters of the Python port's `_pick_inputs`, in engine form.
[[nodiscard]] Object PickParams(const CanonicalValue &tool_position = Named("closed")) {
  return {{"target", Target("robot.1", "arm.command")},
          {"tool_target", Target("tool.1", "gripper.command")},
          {"base_frame", FrameOf("robot.1", "base")},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target("robot.1", "arm.command")}})},
          {"carrier_frame_ref", FrameOf("tool.1", "tcp")},
          {"selected_object_id", Text("box")},
          {"synthesis", Obj({{"pick_offset_envelope", Envelope()}, {"approach_offset_envelope", Envelope()}})},
          {"tool_position", tool_position},
          {"output_key", Text("plan")}};
}

[[nodiscard]] CanonicalValue WireStep(const double x) {
  return Obj({{"position_m", Obj({{"x_m", Num(x)}, {"y_m", Num(0.0)}, {"z_m", Num(0.0)}})},
              {"orientation", Obj({{"x", Num(0.0)}, {"y", Num(0.0)}, {"z", Num(0.0)}, {"w", Num(1.0)}})}});
}

/// A planning job done with `status` (planned, or no_feasible_candidate).
[[nodiscard]] CanonicalValue::Object PlanningJob(const std::string &kind, const std::string &sequence_id,
                                                 const std::string &status, CanonicalValue::Array reports = {}) {
  Object planning{{"schema_version", Text("manyforge.pick_place_planning_result.v1")},
                  {"sequence_id", Text(sequence_id)},
                  {"kind", Text(kind)},
                  {"selected_object_id", Text("box")},
                  {"status", Text(status)},
                  {"attempted_candidate_count", Int(static_cast<std::int64_t>(reports.size()))},
                  {"reports", CanonicalValue(std::move(reports))}};
  if (status == "planned")
    planning.emplace_back("plan",
                          Obj({{"approach_motion", Obj({{"kind", Text("pose_goal")}, {"goal", WireStep(0.1)}})},
                               {"descend_motion", Obj({{"kind", Text("cartesian_path")}, {"waypoints", Arr({WireStep(0.1), WireStep(0.2)})}})},
                               {"retreat_motion", Obj({{"kind", Text("cartesian_path")}, {"waypoints", Arr({WireStep(0.2), WireStep(0.1)})}})}}));
  return {{"planning_job", Obj({{"job_id", Text(sequence_id)}, {"kind", Text(kind)}, {"state", Text("done")},
                                {"planning_result", Obj(std::move(planning))}})}};
}

// KEEP-AS-REFERENCE test_production_ports.py::test_pick_no_feasible_candidate_preserves_authored_policy_and_diagnostics
// Partial: the failure's code, its message and the authored failure policy.
// The per-candidate reports are the planning result's, not the node's output.
TEST(PlanningNode, PickNoFeasibleCandidatePreservesAuthoredPolicyAndDiagnostics) {
  Bench bench({Key("plan", "pick_planning_result")}, Targets(Descriptor("linear_m"), Identity()));
  Object parameters = PickParams();
  parameters.emplace_back("no_feasible_plan_policy", Text("condition_failure"));
  auto action = bench.rig.Make("planning.plan_pick_sequence", parameters);
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const std::string sequence_id = Member(M(context.Last(), "intent").as_object(), "sequence_id").as_string();
  CanonicalValue::Array reports{Obj({{"candidate_index", Int(1)},
                                     {"stages", Arr({Obj({{"stage", Text("approach")}, {"succeeded", Flag(false)},
                                                          {"error", Obj({{"code", Text("invalid_request")},
                                                                         {"details", Obj({{"reason", Text("motion_start_state_in_collision")}})},
                                                                         {"message", Text("start state is in collision")}})},
                                                          {"trajectory_duration_s", Num(0.0)},
                                                          {"trajectory_waypoint_count", Int(0)}})})}})};
  const LeafStep step = action->Resume(context, ResultOf(context.LastRef(), PlanningJob("pick", sequence_id, "no_feasible_candidate", std::move(reports))));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code, "no_feasible_candidate");
  EXPECT_EQ(step.failure()->message,
            "No feasible pick/place candidate was found; last rejection at approach: start state is in collision");
  EXPECT_EQ(FindMember(step.failure()->details, "authored_failure_policy") != nullptr
                ? *FindMember(step.failure()->details, "authored_failure_policy")
                : CanonicalValue(),
            Text("condition_failure"));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_place_intent_preserves_authored_pose_and_has_no_grasp_exception
// The place intent: the authored place pose lifted by the approach offset
// (z 0.2 + 0.08), and no collision rule or runtime object in any phase.
TEST(PlanningNode, PlaceIntentPreservesAuthoredPoseAndHasNoGraspException) {
  Bench bench({Key("place_plan", "pick_planning_result")}, Targets(Descriptor("linear_m"), Identity()));
  Object parameters = PickParams(Linear(0.04));
  for (auto it = parameters.begin(); it != parameters.end(); ++it)
    if (it->first == "synthesis") {
      parameters.erase(it);
      break;
    }
  parameters.emplace_back("place_pose", Obj({{"position_m", Arr({Num(0.4), Num(0.1), Num(0.2)})},
                                             {"orientation", Obj({{"rpy_deg", Arr({Num(180.0), Num(0.0), Num(0.0)})}})}}));
  parameters.emplace_back("approach_offset_m", Arr({Num(0.0), Num(0.0), Num(0.08)}));
  parameters.emplace_back("output_key", Text("place_plan"));
  auto action = bench.rig.Make("planning.plan_place_sequence", parameters);
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "plan_place");
  const Object &intent = M(context.Last(), "intent").as_object();
  const Object &approach = Member(Member(intent, "approach_operation").as_object(), "participants").as_array().at(0).as_object();
  const Object &motion = Member(Member(approach, "payload").as_object(), "motion").as_object();
  EXPECT_NEAR(Member(Member(Member(motion, "goal").as_object(), "position_m").as_object(), "z_m").as_number(), 0.28, 1e-9);
  for (const std::string phase : {"approach", "descend", "retreat"}) {
    const Object &payload = Member(Member(Member(intent, phase + "_operation").as_object(), "participants").as_array().at(0).as_object(), "payload").as_object();
    EXPECT_EQ(Member(payload, "collision_rules"), Arr({}));
    EXPECT_EQ(Member(payload, "runtime_object_bindings"), Arr({}));
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_named_planning_output_reuses_resolved_numeric_tool_position
// Partial: the intent's tool command carries the alias resolved at planning
// (the descriptor is captured once per run, so a change after planning is not
// seen; that case is the descriptor's per-attempt fails-by-reading). The
// planning output's tool_position is not compared here.
TEST(PlanningNode, NamedPlanningOutputReusesResolvedNumericToolPosition) {
  for (const bool angular : {true, false}) {
    for (const std::string phase : {"pick", "place"}) {
      const std::string alias = phase == "pick" ? "closed" : "open";
      const double value = phase == "pick" ? 0.1 : 0.8;
      SCOPED_TRACE(std::string(angular ? "angular_rad " : "linear_m ") + phase);
      Bench bench({Key("plan", "pick_planning_result"), Key("place_plan", "pick_planning_result")},
                  Targets(Descriptor(angular ? "angular_rad" : "linear_m"), Identity()));
      Object parameters = PickParams(Named(alias));
      if (phase == "place")
        parameters.emplace_back("place_pose", Obj({{"position_m", Arr({Num(0.4), Num(0.1), Num(0.2)})},
                                                   {"orientation", Obj({{"rpy_deg", Arr({Num(180.0), Num(0.0), Num(0.0)})}})}}));
      auto action = bench.rig.Make("planning." + std::string("plan_") + phase + "_sequence", parameters);
      auto context = bench.rig.Context();
      ASSERT_TRUE(action->Enter(context).running());
      const Object &intent = M(context.Last(), "intent").as_object();
      const Object &tool = Member(Member(Member(intent, "tool_operation").as_object(), "participants").as_array().at(0).as_object(), "payload").as_object();
      const CanonicalValue expected = angular ? Obj({{"kind", Text("angular_rad")}, {"value_rad", Num(value)}}) : Linear(value);
      EXPECT_EQ(Member(Member(tool, "command_value").as_object(), "position"), expected);
    }
  }
}

// --- Motion and control results (production_ports.py result cases). ---

[[nodiscard]] Object MovePoseParams() {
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

/// The failure assessment that makes the close of a final failure eligible
/// (the node's recovery_assessment fact, test_node_actions.cpp's pattern).
[[nodiscard]] CanonicalValue::Object CloseAssessment(const std::int64_t revision, const bool eligible_close) {
  return {{"recovery_assessment",
           Obj({{"assessment_revision", Int(revision)},
                {"execution_state", Text("Failed")},
                {"eligible_close", Flag(eligible_close)},
                {"retry_eligibility", Obj({{"eligible", Flag(false)}, {"cause", Text("planning_no_effect")}})}})}};
}

// KEEP-AS-REFERENCE test_production_ports.py::test_close_operation_is_fenced_without_a_fresh_attempt_and_retires_the_task
// The final failure is closed at its assessment revision, with no fresh
// attempt flag and no stop certificate fields.
TEST(MotionControlResult, CloseOperationIsFencedWithoutAFreshAttemptAndRetiresTheTask) {
  Bench bench({OutcomeKeyOf()});
  auto action = bench.rig.Make("motion.move_to_pose", MovePoseParams());
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef first = context.LastRef();
  ASSERT_TRUE(action->Resume(context, FactOf(first, std::string(el::kFactOperationAssessment), CloseAssessment(3, true))).running());
  const LeafStep failed = action->Resume(context, ResultOf(first, {{"outcome", Text("failed")},
                                                                  {"terminal_error", Obj({{"code", Text("planning_failed")}, {"message", Text("no plan")}})}}));
  ASSERT_TRUE(failed.failed());
  ASSERT_FALSE(bench.rig.after.requests.empty());
  const OutgoingRequest &close = bench.rig.after.requests.back();
  EXPECT_EQ(close.command, "apply_operation_recovery");
  const Object &request = M(close, "request").as_object();
  EXPECT_EQ(Member(request, "action"), Text("close_operation"));
  EXPECT_EQ(Member(request, "expected_assessment_revision"), Int(3));
  EXPECT_EQ(FindMember(request, "fresh_motion_attempt"), nullptr);
  EXPECT_EQ(FindMember(request, "expected_stop_certificate_id"), nullptr);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_a_refused_close_keeps_the_operation_retained_for_reset
// Partial: the final failure keeps its own code whatever the close's answer;
// the close is sent once. The retention for Reset is the run owner's; the
// close's refusal reaches the owner, not this node.
TEST(MotionControlResult, ARefusedCloseKeepsTheOperationRetainedForReset) {
  Bench bench({OutcomeKeyOf()});
  auto action = bench.rig.Make("motion.move_to_pose", MovePoseParams());
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef first = context.LastRef();
  ASSERT_TRUE(action->Resume(context, FactOf(first, std::string(el::kFactOperationAssessment), CloseAssessment(3, true))).running());
  const LeafStep failed = action->Resume(context, ResultOf(first, {{"outcome", Text("failed")},
                                                                  {"terminal_error", Obj({{"code", Text("planning_failed")}, {"message", Text("no plan")}})}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "planning_failed");
  EXPECT_EQ(bench.rig.after.requests.size(), 1U);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_a_logical_preemption_is_read_from_the_operation_state_exactly
// Partial: the preempted outcome of the result ends the node with the
// preempted code (the operation state read is the host's).
TEST(MotionControlResult, ALogicalPreemptionEndsTheNodeWithThePreemptedCode) {
  Bench bench({OutcomeKeyOf()});
  auto action = bench.rig.Make("motion.move_to_pose", MovePoseParams());
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep step = action->Resume(context, ResultOf(context.LastRef(), {{"outcome", Text("preempted")}}));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code, "motion_preempted");
}

// KEEP-AS-REFERENCE test_production_ports.py::test_a_rule_holds_refusal_is_the_kernels_own_admission_refusal
TEST(MotionControlResult, ARuleHoldsRefusalIsTheKernelsOwnAdmissionRefusal) {
  Bench bench({OutcomeKeyOf()});
  auto action = bench.rig.Make("motion.move_to_pose", MovePoseParams());
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep step = action->Resume(context, RefusedWith(context.LastRef(), "rule_holds", "a rule holds the motion"));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code, "rule_holds");
}

// KEEP-AS-REFERENCE test_production_ports.py::test_changed_outside_is_read_like_any_fresh_input_signal
// The derived changed-outside input of a bound output is read as a fresh
// input signal (one query); an input has no changed-outside signal and is
// refused by its direction.
TEST(MotionControlResult, ChangedOutsideIsReadLikeAnyFreshInputSignal) {
  {
    Bench bench;
    auto action = bench.rig.Make("io.check_input",
                                 {{"signal", Obj({{"component_id", Text("io.2")}, {"signal_name", Text("valve.a.changed_outside")}})},
                                  {"expected_value", Flag(true)}},
                                 "outside");
    auto context = bench.rig.Context("outside");
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(context.Last().command, "query_target");
    EXPECT_EQ(Member(M(context.Last(), "query").as_object(), "signal"),
              Obj({{"component_id", Text("io.2")}, {"signal_name", Text("valve.a.changed_outside")}}));
  }
  {
    Bench bench;
    auto action = bench.rig.Make("io.check_input",
                                 {{"signal", Obj({{"component_id", Text("io.3")}, {"signal_name", Text("part.changed_outside")}})},
                                  {"expected_value", Flag(true)}},
                                 "outside.2");
    auto context = bench.rig.Context("outside.2");
    const LeafStep step = action->Enter(context);
    ASSERT_TRUE(step.failed());
    EXPECT_EQ(step.failure()->code, "io_signal_direction_mismatch");
    EXPECT_TRUE(context.sent.empty());
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test
