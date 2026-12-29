#pragma once

// Test support for S2.3: a fake link context (records each request, gives
// it the next request id, answers by hand), a permissive captured binding,
// catalog rules that know the parameters a test authors, and a rig that
// makes one node's action. No sleep: Program time is set by the test.
//
// Typed frames: link_frame_support.hpp.

#include "link_frame_support.hpp"
#include "value_test_support.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"
#include "manyforge_program_engine/catalog_rules.hpp"
#include "manyforge_program_engine/node_actions.hpp"
#include "manyforge_program_engine/pose_math.hpp"
#include "manyforge_program_engine/run_starter.hpp"
#include "manyforge_program_engine/tree.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::program_engine::test {

/// The engine link as a leaf sees it: every Send recorded and given the next
/// id; a refusal can be set.
class FakeContext final : public LeafContext {
 public:
  explicit FakeContext(NodeAttempt attempt) : attempt_(std::move(attempt)) {
    spec_.node_instance_id = attempt_.node_instance_id;
  }
  const NodeAttempt &attempt() const override { return attempt_; }
  const NodeSpec &spec() const override { return spec_; }
  Nanoseconds ProgramNow() const override { return now; }
  std::variant<RequestRef, NodeFailure> Send(const OutgoingRequest &request) override {
    if (refusal.has_value())
      return *refusal;
    const std::uint64_t id = next_id++;
    const link::NodeAddressIn node{attempt_.node_attempt_id, attempt_.node_instance_id};
    sent.emplace_back(RequestRef{request.link(), id}, Recorded(request, id, attempt_.program_run_id, &node));
    return sent.back().first;
  }
  const KeptFact *LatestFact(const FactKey &key) const override {
    const auto found = facts.find(key);
    return found == facts.end() ? nullptr : &found->second;
  }
  void ReleaseRequest(RequestRef) override {}
  std::optional<std::uint64_t> ConsumeMotionPreparation(
      const TargetBinding &target, const intent::MotionPayload &payload, bool allow_consume) override {
    return consume_preparation ? consume_preparation(target, payload, allow_consume) : std::nullopt;
  }

  std::function<std::optional<std::uint64_t>(const TargetBinding &, const intent::MotionPayload &, bool)>
      consume_preparation;

  /// Keeps subject `key`'s current value: the `fact` frame of `link` with
  /// `subject` and `value`, as the engine keeps an arriving one (N4).
  void Keep(const FactKey &key, std::string_view fact, CanonicalValue::Object subject, CanonicalValue::Object value,
            LinkId link = LinkId::kExecutionHost);

  /// The last request sent; a test reading it when none was sent fails
  /// (thrown: gtest reports it) instead of reading past the end.
  [[nodiscard]] const SentRequest &Last() const { return LastSent().second; }
  [[nodiscard]] RequestRef LastRef() const { return LastSent().first; }
  [[nodiscard]] const std::pair<RequestRef, SentRequest> &LastSent() const {
    if (sent.empty())
      throw std::logic_error("no request was sent");
    return sent.back();
  }
  /// The answer arm of the request `ref` names: its own arm.
  [[nodiscard]] std::string ArmOf(const RequestRef ref) const {
    for (const auto &[sent_ref, request] : sent)
      if (sent_ref == ref)
        return request.arm;
    throw std::logic_error("no request " + std::to_string(ref.request_id) + " was sent");
  }

  Nanoseconds now{0};
  std::uint64_t next_id{1U};
  std::vector<std::pair<RequestRef, SentRequest>> sent;
  std::map<FactKey, KeptFact> facts;
  std::optional<NodeFailure> refusal;

 private:
  NodeAttempt attempt_;
  NodeSpec spec_;
};

inline HeldEvent ResultOf(const FakeContext &context, const RequestRef ref, CanonicalValue::Object value = {}) {
  return ResultOf(ref, context.ArmOf(ref), std::move(value));
}
inline HeldEvent AcceptedOf(const FakeContext &context, const RequestRef ref, CanonicalValue::Object value = {}) {
  return AcceptedOf(ref, context.ArmOf(ref), std::move(value));
}

inline void FakeContext::Keep(const FactKey &key, const std::string_view fact, CanonicalValue::Object subject,
                              CanonicalValue::Object value, const LinkId link) {
  namespace jv = link::json_view;
  const auto held = FactFrameOf(link, fact, std::move(subject), std::move(value));
  const LinkFrame &frame = held.frame();
  // The fact's table (its union value) and, in it, the `value` member.
  const flatbuffers::Table *table = nullptr;
  std::int64_t type = 0;
  if (const auto *l1 = frame.l1_fact()) {
    table = static_cast<const flatbuffers::Table *>(l1->fact());
    type = static_cast<std::int64_t>(l1->fact_type());
  } else if (const auto *l2 = frame.l2_fact()) {
    table = static_cast<const flatbuffers::Table *>(l2->fact());
    type = static_cast<std::int64_t>(l2->fact_type());
  }
  const auto &facts_union = jv::EnumAt(jv::EnumIndex(LinkPrefix(link) + "Fact"));
  for (std::size_t i = 1; i < facts_union.count; ++i) {
    if (facts_union.values[i].value != type)
      continue;
    const auto &fact_table = jv::TableAt(facts_union.values[i].table);
    for (std::size_t f = 0; f < fact_table.count; ++f) {
      const auto &field = fact_table.fields[f];
      if (std::string_view(field.json) != "value")
        continue;
      const std::uint8_t value_type =
          field.kind == jv::FieldKind::kUnion ? table->GetField<std::uint8_t>(field.voffset - 2U, 0U) : 0U;
      facts[key].Keep(frame.message(), table->GetPointer<const flatbuffers::Table *>(field.voffset), value_type);
      return;
    }
  }
  throw std::logic_error("the kept fact has no value");
}

/// `event` delivered as the engine delivers it to a scheduled leaf (N3,
/// OD-470 (aw)): Judge at its arrival, then Act at the node's turn. With
/// nothing judged, Act takes nothing and returns the leaf's wait.
inline LeafStep JudgeAct(LeafAction &action, LeafContext &context, const RunEvent &event) {
  static_cast<void>(action.Judge(context, event));
  return action.Act(context);
}
inline LeafStep JudgeAct(LeafAction &action, LeafContext &context, const HeldEvent &event) {
  return JudgeAct(action, context, event.event());
}
/// Judge alone (the frame arrived; the node's turn has not come).
inline bool Judge(LeafAction &action, LeafContext &context, const HeldEvent &event) {
  return action.Judge(context, event.event());
}

/// A binding that accepts every reference: a target is its own reference, a
/// frame or a motion reference the typed reference it names, a collision
/// rule as the real binding sends it (SentCollisionRule).
class PermissiveBinding final : public CapturedBinding {
 public:
  const CapturedIdentity &IntentIdentity() const override { return identity_; }
  const std::string &program_binding_id() const override { return binding_id_; }
  std::uint64_t claim_generation() const override { return 3U; }
  std::variant<TargetBinding, NodeFailure> Target(const std::optional<params::TargetReference> &reference) const override {
    if (!reference.has_value())
      return TypedError::Make("owner_request_failed");
    TargetBinding target;
    target.component_id = reference->component_id;
    target.command_target_id = reference->command_target_id;
    target.capabilities = {"execution.trajectory.execute", "tool.gripper.command"};
    return target;
  }
  std::variant<intent::MotionReference, NodeFailure> Frame(const params::PoseFrameRef &frame,
                                                           std::string_view) const override {
    if (const auto *resource = std::get_if<params::SceneResourceReference>(&frame.value))
      return intent::MotionReference(intent::SceneResourceReference{resource->scene_resource_id});
    if (const auto *named = std::get_if<params::ComponentFrameReference>(&frame.value))
      return intent::MotionReference(intent::ComponentFrameReference{{named->frame.component_id, named->frame.frame_id}});
    return intent::MotionReference(intent::CellFrameReference{});
  }
  // As ProgramBindingView::IsBaseFrame (run_starter.cpp), C13.
  bool IsBaseFrame(const std::optional<params::PoseFrameRef> &frame,
                   const std::optional<params::FrameReference> &base_frame) const override {
    if (!frame.has_value())
      return true;
    const auto *named = std::get_if<params::ComponentFrameReference>(&frame->value);
    return named != nullptr && base_frame.has_value() && named->frame == *base_frame;
  }
  std::optional<NodeFailure> RequireCapturedFrame(const std::optional<params::FrameReference> &,
                                                  std::string_view) const override {
    return std::nullopt;
  }
  std::variant<std::optional<intent::MotionReference>, NodeFailure> MotionReference(
      const std::optional<params::MotionReferenceParameter> &reference, const std::optional<params::FrameReference> &,
      std::string_view) const override {
    using Reference = std::optional<intent::MotionReference>;
    if (!reference.has_value())
      return Reference();
    const auto alignment = std::visit([](const auto &arm) -> std::optional<intent::VerticalAlignment> {
      if (!arm.vertical_alignment) return std::nullopt;
      const auto &a = *arm.vertical_alignment;
      return intent::VerticalAlignment{a.axis, a.mode, a.roll_deg};
    }, reference->value);
    if (const auto *frame = std::get_if<params::MotionComponentFrameReference>(&reference->value))
      return Reference(intent::ComponentFrameReference{{frame->frame.component_id, frame->frame.frame_id}, alignment});
    if (const auto *body = std::get_if<params::ComponentBodyReference>(&reference->value))
      return Reference(intent::ComponentBodyReference{{body->body.component_id, body->body.collision_body_id}, alignment});
    if (const auto *resource = std::get_if<params::MotionSceneResourceReference>(&reference->value))
      return Reference(intent::SceneResourceReference{resource->scene_resource_id, alignment});
    if (const auto *object = std::get_if<params::RuntimeObjectReference>(&reference->value))
      return Reference(intent::RuntimeObjectReference{object->runtime_object_id, alignment});
    return Reference(intent::CellFrameReference{alignment});
  }
  std::variant<std::vector<intent::CollisionRule>, NodeFailure> CollisionRules(
      std::span<const params::CollisionRuleParameter> rules) const override {
    std::vector<intent::CollisionRule> sent;
    for (const auto &row : rules)
      sent.push_back(SentCollisionRule(row));
    return sent;
  }
  std::variant<std::vector<intent::CollisionRule>, NodeFailure> CollisionRules(
      std::span<const params::SequenceCollisionRule> rules, const link::SequenceCollisionRuleLeg leg) const override {
    legs.emplace_back(link::EnumNameSequenceCollisionRuleLeg(leg));
    std::vector<intent::CollisionRule> sent;
    for (const auto &row : rules) {
      if (row.leg != leg)
        continue;
      sent.push_back(SentCollisionRule(params::CollisionRuleParameter{row.rule_id, row.spring_slider, row.a, row.b,
                                                                      row.clearance_m, row.contact, row.release}));
    }
    return sent;
  }
  std::variant<GripperBinding, NodeFailure> Gripper(const TargetBinding &, bool) const override { return gripper; }
  std::optional<NodeFailure> RequireSignal(const std::optional<params::SignalReference> &, bool) const override {
    return std::nullopt;
  }
  /// The pose in the cell frame (the scene view's cell).
  std::variant<SceneCommitPose, NodeFailure> ScenePose(const std::optional<params::StoredPose> &pose,
                                                       std::string_view /*field*/) const override {
    if (!pose.has_value())
      return TypedError::Make("owner_request_failed");
    auto parts = StoredPoseParts(*pose);
    if (std::holds_alternative<std::string>(parts))
      return TypedError::Make("owner_request_failed");
    return SceneCommitPose{IntentPose(std::get<PoseParts>(parts)), SceneCommitCellFrame{"cell"}};
  }
  std::variant<SceneCommitShape, NodeFailure> SceneShape(const std::optional<params::ProgramShape> &shape) const override {
    if (!shape.has_value())
      return TypedError::Make("owner_request_failed");
    if (const auto *box = std::get_if<params::ProgramBoxShape>(&shape->value))
      return SceneCommitShape(SceneCommitBox{{box->box_dimensions_m[0], box->box_dimensions_m[1], box->box_dimensions_m[2]}});
    if (const auto *sphere = std::get_if<params::SphereShape>(&shape->value))
      return SceneCommitShape(SceneCommitSphere{sphere->sphere_radius_m});
    if (const auto *cylinder = std::get_if<params::CylinderShape>(&shape->value))
      return SceneCommitShape(SceneCommitCylinder{cylinder->cylinder_height_m, cylinder->cylinder_radius_m});
    const auto &mesh = std::get<params::ProgramMeshShape>(shape->value);
    return SceneCommitShape(SceneCommitMesh{mesh.mesh_resource_uri, {1.0, 1.0, 1.0}});
  }
  std::variant<CarrierResolution, NodeFailure> Carrier(const TargetBinding &target, const params::FrameReference &frame,
                                                       bool,
                                                       const std::optional<std::vector<params::ComponentBodyRef>> &) const override {
    CarrierResolution carrier;
    carrier.carrier_component_id = frame.component_id;
    carrier.frame_role_id = frame.frame_id;
    carrier.own = carrier.carrier_component_id == target.component_id;
    carrier.touch_body_roles = {"finger"};
    return carrier;
  }
  const std::vector<std::string> *StopChain(const link::OperationParticipant &) const override {
    return stop_chain.has_value() ? &*stop_chain : nullptr;
  }

  GripperBinding gripper;
  std::optional<std::vector<std::string>> stop_chain;
  /// The legs of each sequence's collision-rule lookups, in order.
  mutable std::vector<std::string> legs;

 private:
  CapturedIdentity identity_{"rev-1", "binding-1", "", ""};
  std::string binding_id_{"binding-1"};
};

/// The typed parameters of `node_id` from its authored JSON (the catalog
/// defaults, then `parameters`), as the captured Program reads them. A
/// node_id this build does not know, or parameters its schema refuses, fail
/// the test.
inline params::Parameters TypedParameters(const std::string &node_id, CanonicalValue::Object parameters) {
  const auto kind = params::KindOf(node_id);
  if (!kind.has_value()) {
    ADD_FAILURE() << "no node kind " << node_id;
    return {};
  }
  params::Parameters typed;
  if (const auto problem = params::FromCanonicalValue(*kind, Obj(std::move(parameters)), typed); problem.has_value())
    ADD_FAILURE() << node_id << " parameters refused at member `" << problem->member << "`";
  return typed;
}

/// Each request handed on after a result, recorded as its link carries it
/// (its views live for the call only).
class RecordingAfterResult final : public AfterResultSink {
 public:
  void AfterResult(const NodeAttempt &attempt, const LinkId, OutgoingRequest request) override {
    const link::NodeAddressIn node{attempt.node_attempt_id, attempt.node_instance_id};
    requests.push_back(Recorded(request, 0U, attempt.program_run_id, &node));
  }
  std::vector<SentRequest> requests;
};

class RecordingQuestions final : public OperatorQuestions {
 public:
  void Open(const NodeAttempt &attempt, CanonicalValue::Object) override { open.push_back(attempt.node_instance_id); }
  void Close(const NodeAttempt &attempt) override { closed.push_back(attempt.node_instance_id); }
  std::vector<std::string> open;
  std::vector<std::string> closed;
};

/// Held time per hold scope, set by the test.
class SetHeldTime final : public HeldTimeSource {
 public:
  Nanoseconds HeldNanoseconds(std::string_view) const override { return held; }
  Nanoseconds held{0};
};

/// A linear gripper position and a named preset (production_ports.py
/// `_named_gripper_position`).
inline CanonicalValue Linear(const double metres) {
  return Obj({{"kind", Text("linear_m")}, {"value_m", Num(metres)}});
}
inline CanonicalValue Named(const std::string &name) {
  return Obj({{"kind", Text("named_preset")}, {"name", Text(name)}});
}
/// A linear gripper descriptor's `open` and `closed` aliases.
inline std::map<std::string, intent::CoordinatePosition, std::less<>> LinearAliases(const double open,
                                                                                   const double closed) {
  return {{"open", intent::LinearPosition{open}}, {"closed", intent::LinearPosition{closed}}};
}

inline CanonicalValue Target(const std::string &component = "arm", const std::string &target = "tcp") {
  return Obj({{"component_id", Text(component)}, {"command_target_id", Text(target)}});
}

inline CanonicalValue Pose(const double x = 0.1) {
  return Obj({{"frame_ref", Obj({{"kind", Text("cell_frame")}})},
              {"position_m", Arr({Num(x), Num(0.0), Num(0.0)})},
              {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}});
}

/// The run owner's operation-row store as a node-action rig has it
/// (OD-513 (14)): each node's request rows reserved at its first attempt,
/// fresh for each attempt (the owner's OnRequestSent). A rig's node has no
/// captured bound of its own: its rows take any row within the rig's
/// capacities (every participant, rule input and read key of them, each
/// key text; an arm of `nodes` gap items).
class RigRowStore final : public OperationRowStore {
 public:
  explicit RigRowStore(const link::catalog::RuntimeCapacities &capacities) : capacities_(capacities) {}
  RequestRows *RequestRowsOf(const std::string_view node) override {
    auto found = requests_.find(node);
    if (found == requests_.end()) {
      found = requests_.emplace(std::string(node), RequestRows{}).first;
      found->second.Reserve(capacities_, RowBoundOf(node));
    }
    found->second.ClearRequest();
    return &found->second;
  }
  JudgedRows &JudgedRowsOf(const std::size_t branch) override { return judged_[branch]; }
  void ReserveJudged(const std::size_t branches) override { judged_.resize(branches); }
  [[nodiscard]] operation_rows::RowBound RowBoundOf(std::string_view) const override {
    return {.participants = capacities_.participants,
            .rule_inputs = capacities_.rule_inputs,
            .rule_read_keys = capacities_.rule_read_keys,
            .armed = capacities_.nodes};
  }

 private:
  const link::catalog::RuntimeCapacities &capacities_;
  std::map<std::string, RequestRows, std::less<>> requests_;
  std::vector<JudgedRows> judged_;
};

/// One node's action with its run's store and sinks. The rules are the
/// build's own catalog (CatalogParameterRules::Build, as the engine's start
/// reads it).
struct Rig {
  explicit Rig(std::vector<KeyDeclaration> keys = {}) {
    services.rows = &rows;
    store = OpenStore(Program(std::move(keys)), &events, &frames);
    services.store = store.get();
    services.rules = &CatalogParameterRules::Build();
    services.binding = &binding;
    services.held = &held;
    services.after_result = &after;
    services.frames = &frames;
    services.questions = &questions;
    // The run's capacities, as a run start fills them from the host's
    // (HostCapacities(8), OD-505 (72) A): the latches and a motion's rows are
    // reserved from them (OD-511).
    services.capacities = RigCapacities();
  }

  /// Registers node `id` of kind `node_id` (its authored JSON `parameters`,
  /// its value sources) and (re)builds the factory, making no attempt.
  NodeActionFactory &Register(const std::string &node_id, CanonicalValue::Object parameters, const std::string &id,
                              std::vector<SourcedParameter> sources = {},
                              std::optional<std::string> active_tcp_key = std::nullopt) {
    LeafCapture capture;
    capture.inputs.kind = params::KindOf(node_id).value_or(link::NodeParameters::NONE);
    capture.inputs.node_instance_id = id;
    capture.inputs.parameters = TypedParameters(node_id, std::move(parameters));
    capture.inputs.value_sources = std::move(sources);
    capture.inputs.derived_active_tcp_key = std::move(active_tcp_key);
    capture.hold_scope = "root";
    capture.holds_failure = holding_failures.contains(id);
    captures[id] = std::move(capture);
    NodeSpec leaf;
    leaf.node_instance_id = id;
    leaf.node_id = node_id;
    leaf.kind = NodeKind::kLeaf;
    Root(std::move(leaf));
    return *factory;
  }

  /// The factory again over the run's `root` (its Parallel branches), the
  /// captures unchanged.
  NodeActionFactory &Root(NodeSpec root) {
    root_ = std::move(root);
    factory = std::make_unique<NodeActionFactory>(services, keys, captures, root_);
    return *factory;
  }

  /// Node instances whose `recovery_policy` is `pause_for_operator`.
  std::set<std::string, std::less<>> holding_failures;
  /// The action of node `id` of kind `node_id` with these parameters.
  std::unique_ptr<LeafAction> Make(const std::string &node_id, CanonicalValue::Object parameters,
                                   const std::string &id = "n1", std::vector<SourcedParameter> sources = {},
                                   std::optional<std::string> active_tcp_key = std::nullopt) {
    Register(node_id, std::move(parameters), id, std::move(sources), std::move(active_tcp_key));
    return Again(id);
  }

  /// A new attempt of an already made node, from the same factory (the
  /// node's carry across attempts is kept).
  std::unique_ptr<LeafAction> Again(const std::string &id = "n1") {
    NodeSpec spec;
    spec.node_instance_id = id;
    spec.node_id = std::string(captures.at(id).inputs.node_id());
    auto made = factory->NewAttempt(spec, NodeAttempt{7U, id, ++attempts});
    EXPECT_TRUE(std::holds_alternative<std::unique_ptr<LeafAction>>(made));
    if (!std::holds_alternative<std::unique_ptr<LeafAction>>(made))
      return nullptr;
    return std::get<std::unique_ptr<LeafAction>>(std::move(made));
  }

  [[nodiscard]] FakeContext Context(const std::string &id = "n1") const {
    return FakeContext(NodeAttempt{7U, id, attempts});
  }

  /// The application start's one class 1 key counter (the cycle owner's).
  RunnerKeyMinter keys;
  RecordingEvents events;
  RecordingFrames frames;
  std::unique_ptr<ValueStore> store;
  PermissiveBinding binding;
  SetHeldTime held;
  RecordingAfterResult after;
  RecordingQuestions questions;
  NodeActionServices services;
  RigRowStore rows{services.capacities};
  std::map<std::string, LeafCapture, std::less<>> captures;
  std::unique_ptr<NodeActionFactory> factory;
  std::uint64_t attempts{0U};

 private:
  NodeSpec root_;
};

}  // namespace manyforge::program_engine::test
