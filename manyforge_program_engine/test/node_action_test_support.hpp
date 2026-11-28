#pragma once

// Test support for S2.3: a fake link context (records each request, gives
// it the next request id, answers by hand), a permissive captured binding,
// catalog rules that know the parameters a test authors, and a rig that
// makes one node's action. No sleep: Program time is set by the test.

#include "value_test_support.hpp"

#include "manyforge_program_engine/node_actions.hpp"
#include "manyforge_program_engine/tree.hpp"

#include <manyforge_private_stream/engine_link.hpp>

#include <map>
#include <set>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::program_engine::test {

inline CanonicalValue Obj(CanonicalValue::Object members) { return CanonicalValue(std::move(members)); }
inline CanonicalValue Arr(CanonicalValue::Array items) { return CanonicalValue(std::move(items)); }
inline CanonicalValue Num(const double value) { return CanonicalValue(value); }
inline CanonicalValue Flag(const bool value) { return CanonicalValue(value); }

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
  std::variant<RequestRef, NodeFailure> Send(const LinkId link, OutgoingRequest request) override {
    if (refusal.has_value())
      return *refusal;
    sent.emplace_back(RequestRef{link, next_id++}, std::move(request));
    return sent.back().first;
  }
  const CanonicalValue::Object *LatestFact(const FactKey &key) const override {
    const auto found = facts.find(key);
    return found == facts.end() ? nullptr : &found->second;
  }
  void ReleaseRequest(RequestRef) override {}

  [[nodiscard]] const OutgoingRequest &Last() const { return sent.back().second; }
  [[nodiscard]] RequestRef LastRef() const { return sent.back().first; }

  Nanoseconds now{0};
  std::uint64_t next_id{1U};
  std::vector<std::pair<RequestRef, OutgoingRequest>> sent;
  std::map<FactKey, CanonicalValue::Object> facts;
  std::optional<NodeFailure> refusal;

 private:
  NodeAttempt attempt_;
  NodeSpec spec_;
};

inline RunEvent ResultOf(const RequestRef ref, CanonicalValue::Object value) {
  el::Result result;
  result.request_id = ref.request_id;
  result.outcome = std::move(value);
  return LinkFrame{ref.link, result};
}

inline RunEvent RefusalOf(const RequestRef ref, std::string code) {
  el::Result result;
  result.request_id = ref.request_id;
  result.outcome = el::LinkError{std::move(code), "refused", {}, "kernel"};
  return LinkFrame{ref.link, result};
}

inline RunEvent AcceptedOf(const RequestRef ref, CanonicalValue::Object value = {}) {
  el::Accepted accepted;
  accepted.request_id = ref.request_id;
  accepted.value = std::move(value);
  return LinkFrame{ref.link, accepted};
}

inline RunEvent FactOf(const RequestRef ref, std::string fact, CanonicalValue::Object value = {}) {
  el::Fact frame;
  frame.fact = std::move(fact);
  frame.subject = {{"request_id", IntegerValue(static_cast<std::int64_t>(ref.request_id))}};
  frame.value = std::move(value);
  return LinkFrame{ref.link, frame};
}

/// A binding that accepts every reference: a target is its own reference.
class PermissiveBinding final : public CapturedBinding {
 public:
  const CanonicalValue::Object &IntentIdentity() const override { return identity_; }
  const std::string &program_binding_id() const override { return binding_id_; }
  std::uint64_t claim_generation() const override { return 3U; }
  std::variant<TargetBinding, NodeFailure> Target(const CanonicalValue &reference) const override {
    if (!reference.is_object())
      return NodeFailure{"owner_request_failed", "Program Binding has no exact target", {}, {}};
    TargetBinding target;
    target.component_id = reference.find_object_member("component_id")->as_string();
    target.command_target_id = reference.find_object_member("command_target_id")->as_string();
    target.capabilities = {"execution.trajectory.execute", "tool.gripper.command"};
    target.reference = reference;
    return target;
  }
  std::variant<CanonicalValue, NodeFailure> Frame(const CanonicalValue &frame, std::string_view) const override {
    return frame;
  }
  bool IsBaseFrame(const CanonicalValue &frame, const CanonicalValue &base) const override {
    return frame.is_null() || frame == base;
  }
  std::optional<NodeFailure> RequireCapturedFrame(const CanonicalValue &, std::string_view) const override {
    return std::nullopt;
  }
  std::variant<CanonicalValue, NodeFailure> MotionReference(const CanonicalValue &reference, const CanonicalValue &,
                                                            std::string_view) const override {
    return reference;
  }
  std::variant<CanonicalValue, NodeFailure> CollisionRules(const CanonicalValue &rules,
                                                           std::optional<std::string_view> leg) const override {
    if (leg.has_value())
      legs.emplace_back(*leg);
    return rules;
  }
  std::variant<GripperBinding, NodeFailure> Gripper(const TargetBinding &, bool) const override { return gripper; }
  std::optional<NodeFailure> RequireSignal(const CanonicalValue &, bool) const override { return std::nullopt; }
  std::variant<CanonicalValue::Object, NodeFailure> ScenePose(const CanonicalValue &pose,
                                                              std::string_view) const override {
    return CanonicalValue::Object{{"pose", pose}, {"frame_ref", Obj({{"kind", Text("cell_frame")}})}};
  }
  std::variant<CanonicalValue, NodeFailure> SceneShape(const CanonicalValue &shape) const override { return shape; }
  std::variant<CarrierResolution, NodeFailure> Carrier(const TargetBinding &target, const CanonicalValue &frame, bool,
                                                       const CanonicalValue &) const override {
    CarrierResolution carrier;
    carrier.carrier_component_id = frame.find_object_member("component_id")->as_string();
    carrier.frame_role_id = frame.find_object_member("frame_id")->as_string();
    carrier.own = carrier.carrier_component_id == target.component_id;
    carrier.touch_body_roles = {"finger"};
    return carrier;
  }
  std::optional<std::vector<std::string>> StopChain(const CanonicalValue::Object &) const override {
    return stop_chain;
  }

  GripperBinding gripper;
  std::optional<std::vector<std::string>> stop_chain;
  mutable std::vector<std::string> legs;

 private:
  CanonicalValue::Object identity_{{"program_binding_id", Text("binding-1")},
                                   {"program_revision", Text("rev-1")}};
  std::string binding_id_{"binding-1"};
};

/// Catalog rules that list exactly the parameters the test authors.
class AuthoredRules final : public NodeParameterRules {
 public:
  const std::vector<CatalogParameter> *Parameters(std::string_view node_id) const override {
    const auto found = parameters.find(std::string(node_id));
    return found == parameters.end() ? &empty_ : &found->second;
  }
  std::optional<Problem> Check(std::string_view, const CanonicalValue::Object &, const ValueStore &) const override {
    return std::nullopt;
  }
  std::map<std::string, std::vector<CatalogParameter>> parameters;

 private:
  std::vector<CatalogParameter> empty_;
};

class RecordingAfterResult final : public AfterResultSink {
 public:
  void AfterResult(const NodeAttempt &, const LinkId, OutgoingRequest request) override {
    requests.push_back(std::move(request));
  }
  std::vector<OutgoingRequest> requests;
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

inline CanonicalValue Target(const std::string &component = "arm", const std::string &target = "tcp") {
  return Obj({{"component_id", Text(component)}, {"command_target_id", Text(target)}});
}

inline CanonicalValue Pose(const double x = 0.1) {
  return Obj({{"frame_ref", Obj({{"kind", Text("cell_frame")}})},
              {"position_m", Arr({Num(x), Num(0.0), Num(0.0)})},
              {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}});
}

/// One node's action with its run's store and sinks.
struct Rig {
  explicit Rig(std::vector<KeyDeclaration> keys = {}) {
    store = OpenStore(Program(std::move(keys)), &events, &frames);
    services.store = store.get();
    services.rules = &rules;
    services.binding = &binding;
    services.held = &held;
    services.after_result = &after;
    services.frames = &frames;
    services.questions = &questions;
  }

  /// Registers node `id` and (re)builds the factory, making no attempt.
  NodeActionFactory &Register(const std::string &node_id, CanonicalValue::Object parameters,
                              const std::string &id) {
    std::vector<CatalogParameter> catalog;
    for (const auto &[name, value] : parameters) {
      static_cast<void>(value);
      catalog.push_back(CatalogParameter{name, false, std::nullopt});
    }
    rules.parameters[node_id] = std::move(catalog);
    LeafCapture capture;
    capture.inputs.node_id = node_id;
    capture.inputs.node_instance_id = id;
    capture.inputs.parameters = std::move(parameters);
    capture.hold_scope = "root";
    capture.holds_failure = holding_failures.contains(id);
    captures[id] = capture;
    factory = std::make_unique<NodeActionFactory>(services, keys, captures);
    return *factory;
  }

  /// The action of node `id` of kind `node_id` with these parameters.
  /// Node instances whose `recovery_policy` is `pause_for_operator`.
  std::set<std::string, std::less<>> holding_failures;
  std::unique_ptr<LeafAction> Make(const std::string &node_id, CanonicalValue::Object parameters,
                                   const std::string &id = "n1", std::vector<std::string> reads = {},
                                   std::optional<std::string> active_tcp_key = std::nullopt,
                                   std::optional<std::string> stop_pose_key = std::nullopt) {
    std::vector<CatalogParameter> catalog;
    for (const auto &[name, value] : parameters) {
      static_cast<void>(value);
      catalog.push_back(CatalogParameter{name, false, std::nullopt});
    }
    rules.parameters[node_id] = std::move(catalog);
    LeafCapture capture;
    capture.inputs.node_id = node_id;
    capture.inputs.node_instance_id = id;
    capture.inputs.parameters = std::move(parameters);
    capture.inputs.blackboard_read_parameters = std::move(reads);
    capture.inputs.derived_active_tcp_key = std::move(active_tcp_key);
    capture.hold_scope = "root";
    capture.stop_pose_key = std::move(stop_pose_key);
    capture.holds_failure = holding_failures.contains(id);
    captures[id] = capture;
    factory = std::make_unique<NodeActionFactory>(services, keys, captures);
    NodeSpec spec;
    spec.node_instance_id = id;
    spec.node_id = node_id;
    auto made = factory->NewAttempt(spec, NodeAttempt{7U, id, ++attempts});
    EXPECT_TRUE(std::holds_alternative<std::unique_ptr<LeafAction>>(made));
    return std::get<std::unique_ptr<LeafAction>>(std::move(made));
  }

  /// A new attempt of an already made node, from the same factory (the
  /// node's carry across attempts is kept).
  std::unique_ptr<LeafAction> Again(const std::string &id = "n1") {
    NodeSpec spec;
    spec.node_instance_id = id;
    spec.node_id = captures.at(id).inputs.node_id;
    auto made = factory->NewAttempt(spec, NodeAttempt{7U, id, ++attempts});
    EXPECT_TRUE(std::holds_alternative<std::unique_ptr<LeafAction>>(made));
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
  AuthoredRules rules;
  PermissiveBinding binding;
  SetHeldTime held;
  RecordingAfterResult after;
  RecordingQuestions questions;
  NodeActionServices services;
  std::map<std::string, LeafCapture, std::less<>> captures;
  std::unique_ptr<NodeActionFactory> factory;
  std::uint64_t attempts{0U};
};

}  // namespace manyforge::program_engine::test
