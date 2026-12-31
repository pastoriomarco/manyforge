// S2.8 step 2, second pass (areas "Request sending" and "Node semantics"):
// the rest of the request content of manyforge_behavior/tests/
// test_production_ports.py that a node action decides: the gripper
// descriptor cases (the engine's ProgramBindingView::Gripper), the set-TCP
// node, the scene commit node, and the motion and control results. The
// binding is the engine's real view (run_starter.cpp), read from the fixture
// here (the same fixture as test_ref2_test_production_ports.cpp, copied). A
// fake link answers by hand; no sleep.

#include "operation_oracle_support.hpp"
#include <manyforge_link_schema/schema_json.hpp>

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

/// A refusal of `ref` carrying its typed `reason`.
[[nodiscard]] HeldEvent RefusedWith(const RequestRef ref, std::string code,
                                    const std::optional<link::ErrorReason> reason = std::nullopt) {
  return RefusalOf(ref, std::move(code), {}, reason);
}

/// The scene owner's failed commit of `ref` (OD-499 (47); manager_daemon.cpp
/// SendSceneCommit): the commit's result with the owner's `error` and its
/// typed `projection_status`, as test_production_ports.py `_scene_rejection`
/// answers (`not_attempted`).
[[nodiscard]] HeldEvent SceneRefusedWith(const RequestRef ref, std::string code,
                                         const std::optional<ErrorReason> reason = std::nullopt,
                                         std::string projection_status = "not_attempted") {
  Object error{{"code", Text(code)}, {"details", Obj(WithNullableArmMembers(code, {}))},
               {"producer", Text("manager")}};
  if (reason.has_value())
    error.emplace_back("reason", Text(std::string(link::EnumNameErrorReason(*reason))));
  return ResultOf(ref, "scene_scene_commit",
                  {{"committed_projection_revision", CanonicalValue()},
                   {"error", Obj(std::move(error))},
                   {"projection_status", Text(std::move(projection_status))},
                   {"replay_status", Text("accepted_new")},
                   {"request_key", Text("key")},
                   {"transaction_sequence", CanonicalValue()},
                   {"update_status", CanonicalValue()}});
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
    components.push_back(Obj({{"availability", Obj({{"command_eligible", Flag(true)}, {"reason", CanonicalValue()}})},
                              {"controllable_component_id", Text("tool.1")},
                              {"targets", Arr({Obj({{"command_target_id", Text("gripper.command")},
                                                    {"operation_capability_id", Text("tool.gripper.command")},
                                                    {"presentation", Text("gripper")},
                                                    {"command", Obj({{"command_schema_id", Text("gripper.command_position")},
                                                                     {"command_schema_revision", Text(command_revision)},
                                                                     // Required members of shared.fbs GripperTargetCommand (the rest completed).
                                                                     {"manual_control", Obj({{"program_binding_id", Text(kBindingId)},
                                                                                             {"program_revision", Text(kRevisionId)}})},
                                                                     {"target", Target("tool.1", "gripper.command")},
                                                                     {"target_descriptor", CanonicalValue(*descriptor)}})}})})}}));
  return {{"identity", CanonicalValue(identity)},
          {"targets", Obj({{"schema_version", Text("manyforge.execution_targets.v5")},
                           {"components", CanonicalValue(std::move(components))}})}};
}

[[nodiscard]] Object Identity() {
  return {{"active_publication_generation", Int(1)}, {"application_start_id", Text("start-1")},
          {"cell_id", Text("cell-1")}, {"control_management_mode", Text("component_lifecycle")},
          {"graph_revision", Text(kGraphId)}, {"retained_bundle_id", Text(kBundleId)},
          {"schema_version", Text("manyforge.execution_identity.v1")}};
}

/// The Program Binding (the captured form run_starter.cpp reads): the robot's
/// arm, the tool's gripper with its command schema, the frames, the touch
/// body, and the two cell signals of the io cases. `pneumatic` gives the tool
/// its pneumatic valves.
[[nodiscard]] CanonicalValue BindingValue(const bool pneumatic = false) {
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
  Object tool = target_row(Target("tool.1", "gripper.command"), Arr({capability_row("tool.gripper.command", schema)}),
                           Arr({FrameOf("tool.1", "tcp"), FrameOf("tool.1", "tip")}), Arr({}))
                    .as_object();
  // The view reads only whether the tool has pneumatic valves.
  if (pneumatic)
    tool.emplace_back("pneumatic_io", Obj({{"inputs", Arr({})}, {"outputs", Arr({})}}));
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
              {"target_bindings", Arr({arm, CanonicalValue(std::move(tool))})},
              {"signal_bindings", Arr({signal_row("io.2", "valve.a", "output"), signal_row("io.3", "part", "input")})}});
}

/// A bench: one Rig whose binding is the Program Binding read at its start.
struct Bench {
  using Wire = std::function<void(link::ManualControlGripperDescriptor &)>;
  explicit Bench(std::vector<KeyDeclaration> keys = {}, const Object &targets = Targets(Descriptor(), Identity()),
                 const bool pneumatic = false, const Wire &wire = {})
      : view(Read(targets, pneumatic, wire)), rig(std::move(keys)) {
    rig.services.binding = view.get();
  }

  /// The view the run start reads: the Applied binding (the L2
  /// ProgramBindingDocument) and the host's `targets` read, both built from
  /// their canonical JSON. `wire`: edits the gripper descriptor's bytes in
  /// place, for what a peer can send that the canonical JSON cannot carry
  /// (an enum byte outside its schema).
  static std::unique_ptr<ProgramBindingView> Read(const Object &targets, const bool pneumatic, const Wire &wire) {
    namespace jv = link::json_view;
    flatbuffers::FlatBufferBuilder document;
    document.Finish(jv::FromJson(document, jv::TableIndex("ProgramBindingDocument"), BindingValue(pneumatic)));
    flatbuffers::FlatBufferBuilder reply;
    reply.ForceDefaults(true);  // every scalar in the buffer, so `wire` can edit it
    // The members the fixture leaves out, completed (the gripper arm's
    // GripperResource and the descriptor's members the view does not read).
    reply.Finish(jv::FromJson(reply, jv::TableIndex("TargetsReply"), Obj(Completed("TargetsReply", targets))));
    if (wire) {
      auto *row = flatbuffers::GetMutableRoot<link::TargetsReply>(reply.GetBufferPointer())
                      ->mutable_targets()
                      ->mutable_components()
                      ->GetMutableObject(0U)
                      ->mutable_targets()
                      ->GetMutableObject(0U);
      wire(*static_cast<link::GripperTargetCommand *>(row->mutable_command())->mutable_target_descriptor());
    }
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

[[nodiscard]] Object GripperInputs(const double duration_s = 0.8) {
  return {{"target", Target("tool.1", "gripper.command")},
          {"position", Obj({{"kind", Text("linear_m")}, {"value_m", Num(0.008)}})},
          {"max_effort", Obj({{"kind", Text("linear_newton")}, {"value_n", Num(10.0)}})},
          {"command_duration_s", Num(duration_s)},
          {"completion_timeout_s", Num(30.0)}};
}

[[nodiscard]] const CanonicalValue &M(const SentRequest &request, const std::string_view name) {
  return Member(request.members, name);
}

using manyforge::link::schema_json::FindMember;

/// The one participant's payload of a submit.
[[nodiscard]] const Object &Payload(const SentRequest &request) {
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
      {"missing_target", [](Object &d) { Drop(d, "target"); }},
      {"wrong_target", [](Object &d) { Set(d, "target", Obj({{"component_id", Text("tool.1")}, {"command_target_id", Text("other.command")}})); }},
      {"missing_mode", [](Object &d) { Drop(d, "output_mode"); }},
      {"null_mode", [](Object &d) { Set(d, "output_mode", CanonicalValue()); }},
      {"position_none", [](Object &d) { Set(d, "output_mode", Text("none")); }},
      {"missing_actuation", [](Object &d) { Drop(d, "actuation_kind"); }},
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
  // The old schema version and unknown output semantics: bytes outside the
  // descriptor's enums (the FlatBuffers verifier passes any enum byte), read
  // by the run start's view and refused by the node before any request.
  const std::vector<std::pair<std::string, Bench::Wire>> wires{
      {"old_version",
       [](link::ManualControlGripperDescriptor &d) {
         ASSERT_TRUE(d.mutate_schema_version(static_cast<link::ManualControlGripperDescriptorSchema>(4)));
       }},
      {"unknown_mode",
       [](link::ManualControlGripperDescriptor &d) {
         ASSERT_TRUE(d.mutate_output_mode(static_cast<link::GripperOutputMode>(7)));
       }},
      {"unknown_actuation",
       [](link::ManualControlGripperDescriptor &d) {
         ASSERT_TRUE(d.mutate_actuation_kind(static_cast<link::GripperActuationKind>(7)));
       }},
  };
  for (const auto &[name, wire] : wires) {
    SCOPED_TRACE(name);
    Bench bench({}, Targets(Descriptor(), Identity()), /*pneumatic=*/false, wire);
    Object parameters = GripperInputs();
    for (auto &[member, value] : parameters)
      if (member == "position")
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
// confirmation and duration null, no named presets) leave the numeric command
// sendable; the metadata the Python port reports is not a node output. The
// host always writes `named_presets` as a sequence (shared.fbs
// ManualControlGripperDescriptor), here empty.
TEST(GripperDescriptor, NumericGripperAcceptsExplicitUnconfiguredLegacyDescriptorWithoutDwell) {
  Object descriptor = Descriptor("linear_m");
  for (const std::string name : {"actuation_kind", "output_mode", "completion_policy", "grasp_confirmation_policy",
                                 "command_duration_s"})
    Set(descriptor, name, CanonicalValue());
  Set(descriptor, "named_presets", Arr({}));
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
// Partial: the completed Set TCP ends the node with success; nothing is
// acknowledged (OD-450). The store write of the confirmed TCP is
// the pushed active-TCP fact (F7, OD-406), not the node's, so it is not run.
TEST(SetTcpNode, SetTcpResultIsAppliedBeforeSuccess) {
  Bench bench;
  auto action = bench.rig.Make("motion.set_tcp", SetTcpInputs(FlangeEntry()), "set-tcp");
  auto context = bench.rig.Context("set-tcp");
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep done = JudgeAct(*action,
      context, ResultOf(context, context.LastRef(),
                        SubmitResultOf({{"outcome", Text("succeeded")},
                                        {"operation", FullOperation(101, 2, "completed")}})));
  EXPECT_TRUE(done.succeeded());
  EXPECT_TRUE(bench.rig.after.requests.empty());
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
  const LeafStep step =
      JudgeAct(*action, context, RefusedWith(context.LastRef(), "execution_rejected"));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "execution_rejected");
}

// --- Scene commit (production_ports.py scene node cases). ---

/// The scene facts a commit reads (the Manager's `scene_revision` fact).
void SceneFacts(FakeContext &context, CanonicalValue::Array attachments = {}) {
  context.Keep(SceneRevisionFactKey(), "scene_revision", {},
               {{"attachments", CanonicalValue(std::move(attachments))},
                {"projection_revision",
                 Obj({{"retained_bundle_id", Text(kBundleId)},
                      {"graph_revision", Text(kGraphId)},
                      {"scene_revision", Obj({{"content_hash", Text("scene-1")}, {"revision_id", Int(1)},
                                              {"scene_id", Text("cell")}})}})},
                {"scene_revision_id", Int(1)}},
               LinkId::kManager);
}

/// The cell fact with its admission generation.
void CellFacts(FakeContext &context, const std::int64_t admission_generation) {
  context.Keep(CellFactKey(), "cell", {},
               {{"admission_generation", Int(admission_generation)},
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

[[nodiscard]] Object AttachParameters() {
  return {{"scene_resource_id", Text("graspable")},
          {"target", Target("robot.1", "arm.command")},
          {"carrier_frame_ref", FrameOf("robot.1", "tcp")},
          {"touch_bodies", Arr({Obj({{"component_id", Text("robot.1")}, {"collision_body_id", Text("tool_collision")}})})}};
}

// KEEP-AS-REFERENCE test_production_ports.py::test_scene_node_never_retries_a_refused_commit
// The Python rows' codes (each with its own reason there: "scene_advanced",
// "claim_owner_epoch_stale"). The node sends one commit and ends with the
// refusal's code; no second send.
TEST(SceneCommitNode, SceneNodeNeverRetriesARefusedCommit) {
  for (const std::string code : {"stale_revision", "stale_generation"}) {
    SCOPED_TRACE(code);
    Bench bench;
    auto action = bench.rig.Make("scene.attach_carried_object", AttachParameters(), "attach");
    auto context = bench.rig.Context("attach");
    SceneFacts(context);
    ASSERT_TRUE(action->Enter(context).running());
    const LeafStep step = JudgeAct(*action, context, SceneRefusedWith(context.LastRef(), code));
    ASSERT_TRUE(step.failed());
    EXPECT_EQ(step.failure()->code(), code);
    EXPECT_EQ(context.sent.size(), 1U);
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_scene_node_failure_keeps_the_owner_reason
// The owner's refusal code and typed reason are kept; the node fails with the
// owner's error whole.
TEST(SceneCommitNode, SceneNodeFailureKeepsTheOwnerReason) {
  Bench bench;
  auto action = bench.rig.Make("scene.detach_carried_object",
                               {{"scene_resource_id", Text("graspable")}, {"target", Target("robot.1", "arm.command")}},
                               "detach");
  auto context = bench.rig.Context("detach");
  SceneFacts(context, {Obj({{"scene_resource_id", Text("graspable")},
                             {"controllable_component_id", Text("robot.1")},
                             {"command_target_id", Text("arm.command")},
                             {"carried_object_attachment_id", Text("attachment-1")},
                             {"carried_object_attachment_revision", Text("revision-1")}})});
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep step = JudgeAct(*action, context,
                                 SceneRefusedWith(context.LastRef(), "invalid_request",
                                                  ErrorReason::observed_state_unavailable_at_evaluation_time));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "invalid_request");
  EXPECT_EQ(step.failure()->reason(),
            std::optional<ErrorReason>(ErrorReason::observed_state_unavailable_at_evaluation_time));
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
  SceneFacts(context);
  CellFacts(context, 9);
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
  SceneFacts(context);
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.LastRef().link, LinkId::kManager);
  const LeafStep step = JudgeAct(*action, context, LinkLost{LinkId::kManager, nullptr});
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "scene_program_request_failed");
  EXPECT_EQ(step.failure()->reason(), std::optional<ErrorReason>(ErrorReason::link_lost));
  const auto *details = step.failure()->error().details_as_scene_object();
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(details->outcome(),
            std::optional<link::ErrorDetailsApplyOutcome>(link::ErrorDetailsApplyOutcome::unknown));
  // The link's own error travels whole as the cause.
  ASSERT_NE(step.failure()->cause(), nullptr);
  EXPECT_EQ(step.failure()->cause()->code()->string_view(), "manager_connection_lost");
  EXPECT_EQ(context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_scene_commit_transport_failure_keeps_its_typed_cause_as_unknown
// The transport's failure leaves the outcome unknown: the Python port raises
// SceneOutcomeUnknownError, which has no `code` (the node fails with
// scene_program_request_failed, production_ports.py scene `invoke`), the
// transport's error whole as its cause. Sent once.
TEST(SceneCommitNode, SceneCommitTransportFailureKeepsItsTypedCauseAsUnknown) {
  Bench bench;
  auto action = bench.rig.Make("scene.attach_carried_object", AttachParameters(), "attach");
  auto context = bench.rig.Context("attach");
  SceneFacts(context);
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep step =
      // The owner's reason is `limit_expired` (error_details.yaml,
      // manager_command_unavailable): the node fails with the outcome
      // unknown, the owner's error as its cause.
      JudgeAct(*action, context,
               RefusedWith(context.LastRef(), "manager_command_unavailable", ErrorReason::limit_expired));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "scene_program_request_failed");
  EXPECT_EQ(step.failure()->reason(), std::optional<ErrorReason>(ErrorReason::outcome_unconfirmed));
  const auto *details = step.failure()->error().details_as_scene_object();
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(details->outcome(),
            std::optional<link::ErrorDetailsApplyOutcome>(link::ErrorDetailsApplyOutcome::unknown));
  ASSERT_NE(step.failure()->cause(), nullptr);
  EXPECT_EQ(step.failure()->cause()->code()->string_view(), "manager_command_unavailable");
  EXPECT_EQ(context.sent.size(), 1U);
}

// production_ports.py `_scene_result`: a refusal whose projection is
// uncertain (`failed_projection_uncertain`) has no proven result: unknown,
// scene_program_request_failed caused by the owner's error.
TEST(SceneCommitNode, AnUncertainProjectionRefusalIsAnUnknownOutcome) {
  Bench bench;
  auto action = bench.rig.Make("scene.attach_carried_object", AttachParameters(), "attach");
  auto context = bench.rig.Context("attach");
  SceneFacts(context);
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep step =
      JudgeAct(*action, context,
               SceneRefusedWith(context.LastRef(), "scene_projection_failed", std::nullopt,
                                "failed_projection_uncertain"));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "scene_program_request_failed");
  EXPECT_EQ(step.failure()->reason(), std::optional<ErrorReason>(ErrorReason::outcome_unconfirmed));
  const auto *details = step.failure()->error().details_as_scene_object();
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(details->outcome(),
            std::optional<link::ErrorDetailsApplyOutcome>(link::ErrorDetailsApplyOutcome::unknown));
  ASSERT_NE(step.failure()->cause(), nullptr);
  EXPECT_EQ(step.failure()->cause()->code()->string_view(), "scene_projection_failed");
  EXPECT_EQ(context.sent.size(), 1U);
}

// --- Motion and control results (production_ports.py result cases). ---

// CHANGED-BY OD-450 test_production_ports.py::test_completed_operation_is_acknowledged_with_exact_revision
// The completed motion succeeds on its result; the Kernel retires the
// operation itself, so the node sends nothing further and reads nothing.
TEST(MotionResult, CompletedOperationSucceedsWithNothingSentAfter) {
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
  const LeafStep done = JudgeAct(*action,
      context, ResultOf(context, context.LastRef(), SubmitResultOf({{"outcome", Text("succeeded")},
                                                                   {"operation", FullOperation(4, 7, "completed")}})));
  EXPECT_TRUE(done.succeeded());
  EXPECT_TRUE(bench.rig.after.requests.empty());
  EXPECT_EQ(context.sent.size(), 1U);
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
  const LeafStep step = JudgeAct(*action, context,
                                 RefusalFrame(context.LastRef().link, context.LastRef().request_id, "refused_by_priority",
                                              {{"winner_operation_id", IntegerValue(1)},
                                               {"winner_node_instance_id", Text("winner")},
                                               {"winner_node_attempt_id", IntegerValue(1)}},
                                              std::nullopt, "kernel"));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "refused_by_priority");
  const auto *details = step.failure()->error().details_as_kernel_refusal();
  ASSERT_NE(details, nullptr);
  ASSERT_TRUE(details->winner_operation_id().has_value());
  EXPECT_EQ(*details->winner_operation_id(), 1U);
  ASSERT_NE(details->winner_node_instance_id(), nullptr);
  EXPECT_EQ(details->winner_node_instance_id()->string_view(), "winner");
  ASSERT_TRUE(details->winner_node_attempt_id().has_value());
  EXPECT_EQ(*details->winner_node_attempt_id(), 1U);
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
    EXPECT_TRUE(JudgeAct(*action, context, ResultOf(context, context.LastRef(), {})).succeeded());
  }
  {
    Bench bench;
    auto action = bench.rig.Make("rules.set_active", {{"rule_id", Text("missing")}, {"active", Flag(false)}}, "rule.2");
    auto context = bench.rig.Context("rule.2");
    ASSERT_TRUE(action->Enter(context).running());
    const LeafStep step = JudgeAct(*action, context, RefusedWith(context.LastRef(), "rule_unknown"));
    ASSERT_TRUE(step.failed());
    EXPECT_EQ(step.failure()->code(), "rule_unknown");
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
    EXPECT_EQ(step.failure()->code(), "io_signal_direction_mismatch");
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

[[nodiscard]] const Object &LogicalPayload(const SentRequest &request) {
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
    EXPECT_EQ(Member(context.Last().element, "kind"), Text("target"));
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
  const LeafStep step = JudgeAct(*action,
      context, ResultOf(context, context.LastRef(),
                        // The pneumatic command's own result (l1_values.fbs
                        // GripperCommandResult: `position`, `valves_written`,
                        // its `error`).
                        {{"outcome", Text("failed")},
                         {"position", Text("open")},
                         {"valves_written", Int(1)},
                         {"error", Obj({{"code", Text("command_failed")}, {"details", Obj({})}, {"producer", Text("kernel")}})}}));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "command_failed");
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
  const LeafStep step = JudgeAct(*action, context,
                                 RefusedWith(context.LastRef(), "program_node_stop_fence_active",
                                             ErrorReason::held_before_admission));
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
  // The io element (no Kernel operation): its JSON view names the element
  // kind beside the component (l1.fbs Element).
  EXPECT_EQ(Member(context.Last().element, "kind"), Text("io"));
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
    // The status observation in its full form (shared.fbs
    // GripperStatusTargetObservation, GripperStatusReport).
    const Object value{{"state", Text("completed")}, {"command_id", Int(1)}, {"generation", Int(2)},
                       {"grasp_confirmed", confirmed.has_value() ? Flag(*confirmed) : CanonicalValue()},
                       {"active_control_configuration_generation", Int(1)},
                       {"active_control_configuration_id", Text("config.1")},
                       {"observed_position", CanonicalValue()}, {"revision", Int(1)},
                       {"source_epoch", Text("epoch-1")}, {"source_id", Text("tool.1")},
                       {"source_revision", Text("1")}};
    const Object observation{{"kind", Text("gripper_status")},
                             {"program_binding_id", Text(kBindingId)},
                             {"schema_version", Text("manyforge.target_observation.v3")},
                             {"source_epoch", Text("epoch-1")},
                             {"source_sequence", Int(1)},
                             {"target", Target("tool.1", "gripper.command")},
                             {"value", CanonicalValue(value)}};
    EXPECT_TRUE(JudgeAct(*action, context, ResultOf(context, context.LastRef(), {{"target_observation", Obj(observation)}}))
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

/// A planning job done with `status` (planned, or no_feasible_candidate), in
/// its full form (operation_oracle_support.hpp FullPlanningJob).
[[nodiscard]] CanonicalValue::Object PlanningJob(const std::string &kind, const std::string &sequence_id,
                                                 const std::string &status, CanonicalValue::Array reports = {}) {
  return FullPlanningJob(kind, sequence_id, "done", status, std::move(reports));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_pick_no_feasible_candidate_preserves_authored_policy_and_diagnostics
// Partial: the failure's code and its typed details (the authored policy).
// The per-candidate reports are the planning result's, not the node's output;
// the last candidate's failed stage is the failure's cause.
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
                                                                         {"details", Obj({})},
                                                                         {"producer", Text("kernel")}})},
                                                          {"trajectory_duration_s", Num(0.0)},
                                                          {"trajectory_waypoint_count", Int(0)}})})}})};
  const LeafStep step = JudgeAct(*action, context, ResultOf(context, context.LastRef(), PlanningJob("pick", sequence_id, "no_feasible_candidate", std::move(reports))));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "no_feasible_candidate");
  const auto *details = step.failure()->error().details_as_operation_stop();
  ASSERT_NE(details, nullptr);
  ASSERT_NE(details->sequence_id(), nullptr);
  EXPECT_EQ(details->sequence_id()->string_view(), sequence_id);
  ASSERT_NE(details->authored_failure_policy(), nullptr);
  EXPECT_EQ(details->authored_failure_policy()->string_view(), "condition_failure");
  ASSERT_NE(details->authored_failure_policy_parameter(), nullptr);
  EXPECT_EQ(details->authored_failure_policy_parameter()->string_view(), "no_feasible_plan_policy");
  ASSERT_NE(step.failure()->cause(), nullptr);
  EXPECT_EQ(step.failure()->cause()->code()->string_view(), "invalid_request");
}

TEST(PlanningNode, AttachmentFailureKeepsEarlierContactAsEvidence) {
  for (const auto reason : {link::ErrorReason::carried_object_physical_parent_ambiguous,
                            link::ErrorReason::carried_object_carrier_frame_missing}) {
    Bench bench({Key("plan", "pick_planning_result")}, Targets(Descriptor("linear_m"), Identity()));
    auto action = bench.rig.Make("planning.plan_pick_sequence", PickParams());
    auto context = bench.rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const std::string sequence = Member(M(context.Last(), "intent").as_object(), "sequence_id").as_string();
    const auto contact = Obj({{"contact_body_a", Text("jaw")}, {"contact_body_b", Text("marker")},
                              {"contact_present", Flag(true)}, {"penetration_depth_m", Num(0.000278)}});
    const auto error = Obj({{"code", Text("contact_rule_violation")}, {"producer", Text("kernel")},
                            {"details", Obj({{"contact_rule", contact}})}});
    const auto stage = Obj({{"stage", Text("descend")}, {"succeeded", Flag(false)}, {"error", error},
                            {"trajectory_duration_s", Num(0.0)}, {"trajectory_waypoint_count", Int(0)}});
    const auto parent = Obj({{"code", Text("invariant_violation")}, {"producer", Text("kernel")},
                             {"reason", Text(std::string(link::EnumNameErrorReason(reason)))}});
    const auto failure = Obj({{"code", Text("invariant_violation")}, {"producer", Text("kernel")},
                              {"reason", Text("native_scene_candidate_projection_failed")},
                              {"details", Obj({})}, {"cause", parent}});
    const auto attach = Obj({{"stage", Text("candidate_attach")}, {"succeeded", Flag(false)},
                             {"error", failure}, {"trajectory_duration_s", Num(0.0)},
                             {"trajectory_waypoint_count", Int(0)}});
    CanonicalValue::Array reports{Obj({{"candidate_index", Int(1)}, {"stages", Arr({stage})}}),
                                  Obj({{"candidate_index", Int(2)}, {"stages", Arr({attach})}})};
    const auto step = JudgeAct(*action, context, ResultOf(context, context.LastRef(),
        PlanningJob("pick", sequence, "no_feasible_candidate", std::move(reports))));
    ASSERT_TRUE(step.failed());
    const auto *details = step.failure()->error().details_as_operation_stop();
    ASSERT_NE(details, nullptr);
    ASSERT_NE(details->collision_body_b(), nullptr);
    EXPECT_EQ(details->collision_body_b()->str(), "marker");
    EXPECT_EQ(details->penetration_depth_m(), 0.000278);
    EXPECT_EQ(details->candidate_index(), 1U);
    ASSERT_NE(step.failure()->cause(), nullptr);
    ASSERT_TRUE(step.failure()->cause()->reason().has_value());
    EXPECT_EQ(*step.failure()->cause()->reason(), reason);
  }
}

TEST(PlanningNode, FirstBlockedPathReportsItsPairAndMeasuredDepth) {
  Bench bench({Key("plan", "pick_planning_result")}, Targets(Descriptor("linear_m"), Identity()));
  auto action = bench.rig.Make("planning.plan_pick_sequence", PickParams());
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const std::string sequence = Member(M(context.Last(), "intent").as_object(), "sequence_id").as_string();
  const auto contact = Obj({{"contact_body_a", Text("jaw")}, {"contact_body_b", Text("marker")},
                            {"contact_present", Flag(true)}, {"penetration_depth_m", Num(0.000278)}});
  const auto error = Obj({{"code", Text("contact_rule_violation")}, {"producer", Text("kernel")},
                          {"details", Obj({{"contact_rule", contact}})}});
  const auto stage = Obj({{"stage", Text("descend")}, {"succeeded", Flag(false)}, {"error", error},
                          {"trajectory_duration_s", Num(0.0)}, {"trajectory_waypoint_count", Int(0)}});
  CanonicalValue::Array reports{Obj({{"candidate_index", Int(0)}, {"stages", Arr({stage})}})};
  const auto step = JudgeAct(*action, context, ResultOf(context, context.LastRef(),
      PlanningJob("pick", sequence, "no_feasible_candidate", std::move(reports))));
  ASSERT_TRUE(step.failed());
  const auto *details = step.failure()->error().details_as_operation_stop();
  ASSERT_NE(details, nullptr);
  ASSERT_NE(details->collision_body_b(), nullptr);
  EXPECT_EQ(details->collision_body_b()->str(), "marker");
  EXPECT_EQ(details->penetration_depth_m(), 0.000278);
  EXPECT_EQ(details->candidate_index(), 0U);
}

TEST(PlanningNode, FirstNamedCollisionSurvivesALaterFailedGrasp) {
  Bench bench({Key("plan", "pick_planning_result")}, Targets(Descriptor("linear_m"), Identity()));
  auto action = bench.rig.Make("planning.plan_pick_sequence", PickParams());
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const std::string sequence = Member(M(context.Last(), "intent").as_object(), "sequence_id").as_string();
  CanonicalValue::Array reports;
  for (int i = 0; i < 3; ++i) {
    Object details;
    if (i != 2) {
      details.emplace_back("collision_body_a", Text("jaw"));
      details.emplace_back("collision_body_b", Text(i == 0 ? "rim" : "floor"));
      details.emplace_back("classification", Text("clearance"));
    }
    const auto error = Obj({{"code", Text("ik_failed")}, {"producer", Text("kernel")},
                            {"reason", Text(i == 2 ? "native_ik_no_solution" : "native_ik_collision")},
                            {"details", CanonicalValue(std::move(details))}});
    const auto stage = Obj({{"stage", Text("approach")}, {"succeeded", Flag(false)}, {"error", error},
                            {"trajectory_duration_s", Num(0.0)}, {"trajectory_waypoint_count", Int(0)}});
    reports.push_back(Obj({{"candidate_index", Int(i)}, {"stages", Arr({stage})}}));
  }
  const auto step = JudgeAct(*action, context, ResultOf(context, context.LastRef(),
      PlanningJob("pick", sequence, "no_feasible_candidate", std::move(reports))));
  ASSERT_TRUE(step.failed());
  const auto *details = step.failure()->error().details_as_operation_stop();
  ASSERT_NE(details, nullptr);
  ASSERT_NE(details->collision_body_a(), nullptr);
  ASSERT_NE(details->collision_body_b(), nullptr);
  ASSERT_NE(details->classification(), nullptr);
  ASSERT_NE(details->failure_stage(), nullptr);
  EXPECT_EQ(details->candidate_index().value_or(99U), 0U);
  EXPECT_EQ(details->collision_body_a()->str(), "jaw");
  EXPECT_EQ(details->collision_body_b()->str(), "rim");
  EXPECT_EQ(details->classification()->str(), "clearance");
  EXPECT_EQ(details->failure_stage()->str(), "approach");
}

static Object PlaceParameters() {
  Object parameters = PickParams(Linear(0.04));
  for (auto it = parameters.begin(); it != parameters.end(); ++it)
    if (it->first == "synthesis") {
      parameters.erase(it);
      break;
    }
  parameters.emplace_back("place_pose", Obj({{"position_m", Arr({Num(0.4), Num(0.1), Num(0.2)})},
                                             {"orientation", Obj({{"rpy_deg", Arr({Num(180.0), Num(0.0), Num(0.0)})}})}}));
  parameters.emplace_back("approach_offset_m", Arr({Num(0.0), Num(0.0), Num(0.08)}));
  Set(parameters, "output_key", Text("place_plan"));  // one member (PickParams names `plan`)
  return parameters;
}

TEST(PlanningNode, KeepsOnlyTheSelectedCheckAndNeverInventsAContactForAnIncompleteCheck) {
  for (const auto reason : {link::ErrorReason::contact_before_terminal_window,
                            link::ErrorReason::new_active_contact_after_clear_start,
                            link::ErrorReason::final_sample_not_separated,
                            link::ErrorReason::collision_validation_inconclusive}) {
    const bool incomplete = reason == link::ErrorReason::collision_validation_inconclusive;
    const bool descend = reason == link::ErrorReason::contact_before_terminal_window;
    const bool pick = descend || incomplete;
    Bench bench({Key(pick ? "plan" : "place_plan", "pick_planning_result")},
                Targets(Descriptor("linear_m"), Identity()));
    auto action = bench.rig.Make(pick ? "planning.plan_pick_sequence" : "planning.plan_place_sequence",
                                 pick ? PickParams() : PlaceParameters());
    auto context = bench.rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const std::string sequence = Member(M(context.Last(), "intent").as_object(), "sequence_id").as_string();
    Object rule{{"contact_body_a", Text("pad")}, {"contact_body_b", Text("bin")},
                {"collision_rule_id", Text("pads")},
                {"contact_rule_violation", Text(std::string(link::EnumNameErrorReason(
                    incomplete ? link::ErrorReason::missing_signed_clearance : reason)))}};
    if (descend) rule.emplace_back("sample_fraction", Num(0.625));
    Object error{{"code", Text("contact_rule_violation")}, {"producer", Text("kernel")},
                 {"details", Obj({{"first_failing_waypoint", Int(3)}, {"contact_rule", Obj(std::move(rule))}})}};
    if (incomplete) error.emplace_back("reason", Text("collision_validation_inconclusive"));
    const auto stage = Obj({{"stage", Text(descend ? "descend" : "retreat")}, {"succeeded", Flag(false)},
                            {"error", Obj(std::move(error))}, {"trajectory_duration_s", Num(0.0)},
                            {"trajectory_waypoint_count", Int(0)}});
    CanonicalValue::Array reports{Obj({{"candidate_index", Int(1)}, {"stages", Arr({stage})}})};
    const auto step = JudgeAct(*action, context, ResultOf(context, context.LastRef(),
        PlanningJob(pick ? "pick" : "place", sequence, "no_feasible_candidate", std::move(reports))));
    ASSERT_TRUE(step.failed());
    const auto *details = step.failure()->error().details_as_operation_stop();
    ASSERT_NE(details, nullptr);
    EXPECT_EQ(details->contact_rule_violation(),
              incomplete ? link::ErrorReason::missing_signed_clearance : reason);
    EXPECT_EQ(details->checked_sample_index(), 3);
    ASSERT_NE(details->collision_rule_id(), nullptr);
    EXPECT_EQ(details->collision_rule_id()->str(), "pads");
    EXPECT_EQ(details->collision_body_a() == nullptr, incomplete);
    EXPECT_EQ(details->collision_body_b() == nullptr, incomplete);
    if (descend) EXPECT_EQ(details->sample_fraction(), 0.625);
    else EXPECT_FALSE(details->sample_fraction().has_value());
  }
}

TEST(PlanningNode, TimeoutKeepsChosenLegAndItsBudget) {
  for (const bool pick : {false, true}) {
    Bench bench({Key(pick ? "plan" : "place_plan", "pick_planning_result")},
                Targets(Descriptor("linear_m"), Identity()));
    auto action = bench.rig.Make(pick ? "planning.plan_pick_sequence" : "planning.plan_place_sequence",
                                 pick ? PickParams() : PlaceParameters());
    auto context = bench.rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const std::string sequence = Member(M(context.Last(), "intent").as_object(), "sequence_id").as_string();
    const auto error = Obj({{"code", Text("planning_timeout")}, {"producer", Text("kernel")},
                            {"reason", Text("motion_preview_planning_timeout")},
                            {"details", Obj({{"planning_elapsed_ns", Int(2240000000LL)},
                                             {"planning_budget_ns", Int(2000000000)}})}});
    const auto stage = Obj({{"stage", Text("descend")}, {"succeeded", Flag(false)}, {"error", error},
                            {"trajectory_duration_s", Num(0.0)}, {"trajectory_waypoint_count", Int(0)}});
    CanonicalValue::Array reports{Obj({{"candidate_index", Int(0)}, {"stages", Arr({stage})}})};
    const auto step = JudgeAct(*action, context, ResultOf(context, context.LastRef(),
        PlanningJob(pick ? "pick" : "place", sequence, "no_feasible_candidate", std::move(reports))));
    ASSERT_TRUE(step.failed());
    ASSERT_NE(step.failure()->cause(), nullptr);
    EXPECT_EQ(step.failure()->cause()->code()->string_view(), "planning_timeout");
    const auto *details = step.failure()->error().details_as_operation_stop();
    ASSERT_NE(details, nullptr);
    ASSERT_NE(details->failure_stage(), nullptr);
    EXPECT_EQ(details->failure_stage()->str(), "descend");
    EXPECT_EQ(details->candidate_index().has_value(), pick);
    EXPECT_EQ(details->planning_elapsed_ns(), 2240000000LL);
    EXPECT_EQ(details->planning_budget_ns(), 2000000000);
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_place_intent_preserves_authored_pose_and_has_no_grasp_exception
// The place intent: the authored place pose lifted by the approach offset
// (z 0.2 + 0.08), and no collision rule or runtime object in any phase.
TEST(PlanningNode, PlaceIntentPreservesAuthoredPoseAndHasNoGraspException) {
  Bench bench({Key("place_plan", "pick_planning_result")}, Targets(Descriptor("linear_m"), Identity()));
  auto parameters = PlaceParameters();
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
      if (phase == "place")  // a place has no synthesis (PlanningPlanPlaceSequenceParameters)
        std::erase_if(parameters, [](const auto &member) { return member.first == "synthesis"; });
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
[[nodiscard]] CanonicalValue::Object CloseAssessment(const std::int64_t revision, const bool eligible_close,
                                                      const std::string &state = "failed") {
  // F4 in its full form (operation_oracle_support.hpp).
  return FullAssessmentValue(
      FullOperation(4, 1, state),
      FullRecoveryAssessment({{"assessment_revision", Int(revision)},
                              {"execution_state", Text("Failed")},
                              {"eligible_close", Flag(eligible_close)},
                              {"retry_eligibility", Obj({{"cause", Text("planning_no_effect")},
                                                         {"effect", Text("known_no_effect")},
                                                         {"eligible", Flag(false)},
                                                         {"reason", Text("not_retryable_state")}})}}));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_close_operation_is_fenced_without_a_fresh_attempt_and_retires_the_task
// Changed: the final failure's close names no assessment revision unless the
// operation requires intervention; it carries no recovery action.
TEST(MotionControlResult, CloseOperationIsFencedWithoutAFreshAttemptAndRetiresTheTask) {
  for (const std::string state : {"failed", "intervention_required"}) {
    SCOPED_TRACE(state);
    Bench bench({OutcomeKeyOf()});
    auto action = bench.rig.Make("motion.move_to_pose", MovePoseParams());
    auto context = bench.rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const RequestRef first = context.LastRef();
    ASSERT_TRUE(
        JudgeAct(*action, context, FactOf(first, "operation_assessment", CloseAssessment(3, true, state))).running());
    const LeafStep failed =
        JudgeAct(*action, context,
                 ResultOf(context, first,
                          SubmitResultOf({{"outcome", Text("failed")},
                                          {"terminal_error", Obj({{"code", Text("planning_failed")},
                                                                  {"details", Obj({})},
                                                                  {"producer", Text("kernel")}})}})));
    ASSERT_TRUE(failed.failed());
    ASSERT_FALSE(bench.rig.after.requests.empty());
    const SentRequest &close = bench.rig.after.requests.back();
    EXPECT_EQ(close.command, "close_operation");
    EXPECT_EQ(FindMember(close.members, "request"), nullptr);
    EXPECT_EQ(FindMember(close.members, "action"), nullptr);
    EXPECT_EQ(M(close, "principal_id"), Text("program_runner"));
    EXPECT_EQ(M(close, "expected_control_command_epoch"), Int(1));
    EXPECT_EQ(M(close, "expected_execution_id"), Int(9));
    const auto *revision = FindMember(close.members, "expected_assessment_revision");
    ASSERT_EQ(revision != nullptr, state == "intervention_required");
    if (revision != nullptr) {
      EXPECT_EQ(*revision, Int(3));
    }
  }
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
  ASSERT_TRUE(JudgeAct(*action, context, FactOf(first, "operation_assessment", CloseAssessment(3, true))).running());
  const LeafStep failed = JudgeAct(*action, context, ResultOf(context, first, SubmitResultOf({{"outcome", Text("failed")},
                                                                  {"terminal_error", Obj({{"code", Text("planning_failed")}, {"details", Obj({})}, {"producer", Text("kernel")}})}})));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "planning_failed");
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
  const LeafStep step = JudgeAct(*action, context, ResultOf(context, context.LastRef(), SubmitResultOf({{"outcome", Text("preempted")}})));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "motion_preempted");
}

// KEEP-AS-REFERENCE test_production_ports.py::test_a_rule_holds_refusal_is_the_kernels_own_admission_refusal
TEST(MotionControlResult, ARuleHoldsRefusalIsTheKernelsOwnAdmissionRefusal) {
  Bench bench({OutcomeKeyOf()});
  auto action = bench.rig.Make("motion.move_to_pose", MovePoseParams());
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep step = JudgeAct(*action, context, RefusedWith(context.LastRef(), "rule_holds"));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "rule_holds");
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
    EXPECT_EQ(step.failure()->code(), "io_signal_direction_mismatch");
    EXPECT_TRUE(context.sent.empty());
  }
}

// --- OD-470 (bl) 137: the typed OperationIntent leaves as today's bytes. ---

const OperationIdentities kIdentities{kRevisionId, kBindingId, kGraphId, kBundleId};

TEST(OperationIntentBytes, ASetTcpSubmitIsTodaysJsonAndTheSchemasCanonicalForm) {
  Bench bench;
  auto action = bench.rig.Make("motion.set_tcp", SetTcpInputs(FlangeEntry()));
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const CanonicalValue &sent = M(context.Last(), "operation");
  EXPECT_EQ(content_identity::canonical_json(sent),
            content_identity::canonical_json(TodaysNodeOperation(
                kIdentities, RequestKeyOf(sent), Target("robot.1", "arm.command"), "execution.trajectory.execute",
                Obj({{"kind", Text("set_tcp")}, {"tcp", FlangeEntry()}}))));
  ExpectCanonicalOperation(sent);
}

TEST(OperationIntentBytes, APneumaticCommandsLogicalOperationIsTodaysJsonAndTheSchemasCanonicalForm) {
  Bench bench({}, Targets(PneumaticDescriptor(), Identity()), /*pneumatic=*/true);
  auto action = bench.rig.Make("gripper.command_position", PneumaticInputs(Named("open"), 0.35));
  auto context = bench.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.Last().command, "gripper_command");
  const Object &logical = M(context.Last(), "logical_operation").as_object();
  EXPECT_EQ(Member(logical, "attribution"),
            Obj({{"assurance", Text("unverified")}, {"principal_id", CanonicalValue()}, {"transport", Text("internal")}}));
  // The open alias (`released`, 0.5 m) is the logical position.
  const CanonicalValue payload =
      Obj({{"kind", Text("capability_command")},
           {"command_schema_id", Text("gripper.command_position")},
           {"command_schema_revision", Text(kSchemaId)},
           {"command_value", Obj({{"kind", Text("gripper_position")},
                                  {"position", Obj({{"kind", Text("linear_m")}, {"value_m", Num(0.5)}})},
                                  {"max_effort", Obj({{"kind", Text("linear_newton")}, {"value_n", Num(10.0)}})}})},
           {"completion_timeout_s", Num(30.0)},
           {"caller_options", Arr({Obj({{"option_id", Text("command_duration_s")}, {"value_s", Num(0.35)}})})}});
  const CanonicalValue &sent = Member(logical, "operation");
  EXPECT_EQ(content_identity::canonical_json(sent),
            content_identity::canonical_json(TodaysNodeOperation(kIdentities, RequestKeyOf(sent),
                                                                 Target("tool.1", "gripper.command"),
                                                                 "tool.gripper.command", payload)));
  ExpectCanonicalOperation(sent);
}

}  // namespace
}  // namespace manyforge::program_engine::test
