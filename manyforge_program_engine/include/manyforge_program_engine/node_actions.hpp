#pragma once

// Node actions (slice S2.3; model E3, E4, §2.3; contract §3.1, §3.2): one
// leaf action per catalog node kind. On entry a node resolves its inputs
// from one snapshot (S2.2), sends its one request at once and waits for its
// pushed result; its output keys are written in the step that records the
// result (E3, D23); ended or held before its result, its request ends in one
// of E4's three ways:
//
// | E4 class | Ended by its parent (End) | Its result after that |
// | --- | --- | --- |
// | not sent | ended at once | none; the node is not started |
// | completes by itself (C) | nothing is sent; it waits for the result | the real result and keys |
// | opens something (O) | `cancel` (or the watch's release) is sent | `interrupted`, or the real result if it completed first; a refused cancel is `owner_cancellation_failed` |
// | engine-local (L) | ended in place (a question is withdrawn, a value watch dropped) | none |
//
// Runner map: manyforge_behavior/nodes/v2_owner.py, v2_pure.py, operator.py
// and the request members of production_ports.py and kernel_client.py.
//
// The captured Program's half (S2.7) is behind two interfaces: LeafCapture
// (each leaf's authored parameters, value sources, hold scope and v5 fields)
// and CapturedBinding (the Program Binding's lookups today's request members
// need: targets, frames, signals, the gripper descriptor). The run owner's
// half (S2.4) is NodeActionServices' sinks: bookkeeping after a result, the
// owner's publication frames, the open questions, the node evidence.
//
// Every call runs on the event loop thread, never blocks and does bounded
// work (the per-kind work is bounded by the node's inputs, which Program
// validation bounds). Nothing throws: a failure is a typed result.

#include "manyforge_program_engine/attempt_inputs.hpp"
#include "manyforge_program_engine/clock.hpp"
#include "manyforge_program_engine/leaf.hpp"
#include "manyforge_program_engine/model_requests.hpp"
#include "manyforge_program_engine/request_keys.hpp"
#include "manyforge_program_engine/tree.hpp"
#include "manyforge_program_engine/value_store.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

/// E4's request kinds (model §2.3; contract §3.1 column E4).
enum class E4Class : std::uint8_t {
  /// Sent and completes by itself: a write, a read, a Stop, a scene commit.
  kCompletesByItself,
  /// Opens something that keeps going: a motion, a watch, a planning job, a
  /// pneumatic command, a simulator or model request, a question.
  kOpensSomething,
  /// No request: Timer, logic, geometry, an engine-only value.
  kEngineLocal,
};

/// One captured leaf (S2.7 fills it from the captured Program v5).
struct LeafCapture {
  AttemptInputRequest inputs;
  /// The nearest self-or-ancestor whose effective stop policy is `hold`
  /// (S2.4): its held time is left out of `*_while_held: pause` timers.
  std::string hold_scope;
  /// Program v5 `stop_pose_key` of Move until signal and Probe search (D27).
  // TODO(S2.7): read from the captured node (spec 420 §9.2).
  std::optional<std::string> stop_pose_key;
  /// The node's own `recovery_policy` is `pause_for_operator`: its failed
  /// operation stays live for the operator instead of closing
  /// (runner `hold_failures_for_intervention`).
  bool holds_failure{false};
};

/// A command target of the captured Program Binding.
struct TargetBinding {
  std::string component_id;
  std::string command_target_id;
  std::set<std::string, std::less<>> capabilities;
  /// The binding's own target reference, sent as the participant `target`.
  CanonicalValue reference;
};

/// A gripper target's captured descriptor (production_ports.py
/// `_gripper_descriptor`).
struct GripperBinding {
  /// The descriptor has `pneumatic_io`: the gripper element's one
  /// `gripper_command` (D22, O3); else a servo `capability_command`.
  bool pneumatic{false};
  /// The target's `tool.gripper.command` command schema.
  std::string command_schema_id;
  std::string command_schema_revision;
  /// `_named_gripper_position` of the aliases `open` and `closed`:
  /// {kind angular_rad, value_rad} or {kind linear_m, value_m}.
  std::map<std::string, CanonicalValue, std::less<>> named_positions;
  /// The runner's refusal of an alias that does not resolve (an
  /// unconfigured actuation, no unique preset, a non-finite or out-of-limits
  /// master position), for the node that names it.
  std::map<std::string, std::string, std::less<>> named_refusals;
  double min_position{0.0};
  double max_position{0.0};
  /// The descriptor's dwell, used when `command_duration_s` is not authored.
  double default_dwell_s{0.0};
};

/// A carrier frame and its touch bodies, checked against the binding
/// (production_ports.py OD-372 block of the attach).
struct CarrierResolution {
  std::string carrier_component_id;
  std::string frame_role_id;
  bool own{true};
  std::vector<std::string> touch_body_roles;  // sorted
};

/// S2.7: the run's captured Program Binding, read-only. Each lookup is
/// memory only; a refusal is the node's typed failure
/// (`owner_request_failed` with the binding's reason, as the runner's
/// ProductionPortError).
class CapturedBinding {
 public:
  virtual ~CapturedBinding() = default;
  /// The operation intent's run identities: program_revision,
  /// program_binding_id, expected_graph_revision, expected_retained_bundle_id.
  [[nodiscard]] virtual const CanonicalValue::Object &IntentIdentity() const = 0;
  [[nodiscard]] virtual const std::string &program_binding_id() const = 0;
  [[nodiscard]] virtual std::uint64_t claim_generation() const = 0;
  [[nodiscard]] virtual std::variant<TargetBinding, NodeFailure> Target(
      const CanonicalValue &reference) const = 0;
  /// `_frame_reference`: a declared frame as the native owner resolves it.
  [[nodiscard]] virtual std::variant<CanonicalValue, NodeFailure> Frame(
      const CanonicalValue &frame, std::string_view field) const = 0;
  /// `_is_base_frame`.
  [[nodiscard]] virtual bool IsBaseFrame(const CanonicalValue &frame,
                                         const CanonicalValue &base_frame) const = 0;
  /// `_require_captured_reference(binding, "frame_bindings", ...)`.
  [[nodiscard]] virtual std::optional<NodeFailure> RequireCapturedFrame(
      const CanonicalValue &frame, std::string_view field) const = 0;
  /// `_reference`: a motion's target or offset reference; null stays null.
  [[nodiscard]] virtual std::variant<CanonicalValue, NodeFailure> MotionReference(
      const CanonicalValue &reference, const CanonicalValue &base_frame,
      std::string_view field) const = 0;
  /// `_collision_rules` (with the binding's spring sliders); `leg` selects
  /// one leg's rows of a pick or place sequence.
  [[nodiscard]] virtual std::variant<CanonicalValue, NodeFailure> CollisionRules(
      const CanonicalValue &rules, std::optional<std::string_view> leg) const = 0;
  /// `read_descriptor`: read and check the target's descriptor
  /// (`_gripper_descriptor`); false for the numeric planning preflight,
  /// which reads only the command schema (production_ports.py
  /// `_gripper_payload`).
  [[nodiscard]] virtual std::variant<GripperBinding, NodeFailure> Gripper(
      const TargetBinding &target, bool read_descriptor) const = 0;
  /// `_io_signal`: the signal is bound (and an output when `output`).
  [[nodiscard]] virtual std::optional<NodeFailure> RequireSignal(
      const CanonicalValue &signal, bool output) const = 0;
  /// `_node_pose_and_frame` + `_scene_pose3`: {pose, frame_ref} for a scene
  /// commit.
  [[nodiscard]] virtual std::variant<CanonicalValue::Object, NodeFailure> ScenePose(
      const CanonicalValue &pose, std::string_view field) const = 0;
  /// `_scene_shape`.
  [[nodiscard]] virtual std::variant<CanonicalValue, NodeFailure> SceneShape(
      const CanonicalValue &shape) const = 0;
  /// The attach's carrier (`carrier_frame` already resolved to {component_id,
  /// frame_id}); `explicit_reference` for `carrier_frame_ref`, whose frame
  /// must be in the binding.
  [[nodiscard]] virtual std::variant<CarrierResolution, NodeFailure> Carrier(
      const TargetBinding &target, const CanonicalValue &frame, bool explicit_reference,
      const CanonicalValue &touch_bodies) const = 0;
  /// production_ports.py `_interrupt_stop_chains` (2976-3053): the qualified
  /// Stop stage order of the exact Targets motion row this operation
  /// participant used (`command.stop_response.stages`), or nullopt when
  /// absent, unreadable, mismatched, or carrying `stop_response_error`.
  [[nodiscard]] virtual std::optional<std::vector<std::string>> StopChain(
      const CanonicalValue::Object &participant) const = 0;
};

/// S2.4: bookkeeping after a node's result is recorded (contract §3.2:
/// `acknowledge_completed`, `release_io_watch`, `release_planning_job`, a
/// watch's `cancel` after its match): not part of the node's action. The
/// owner sends it at once and follows its one answer (the host holds an
/// acknowledgement the Kernel refuses while a subordinate effect is in
/// flight and answers once it is final).
class AfterResultSink {
 public:
  virtual ~AfterResultSink() = default;
  virtual void AfterResult(const NodeAttempt &attempt, LinkId link,
                           OutgoingRequest request) = 0;
};

/// S2.4: the open operator questions (model §2.1 "Operator and run
/// commands"): opened on entry, closed when answered or withdrawn. Memory.
class OperatorQuestions {
 public:
  virtual ~OperatorQuestions() = default;
  virtual void Open(const NodeAttempt &attempt, CanonicalValue::Object question) = 0;
  virtual void Close(const NodeAttempt &attempt) = 0;
};

/// What a running wait last read (runtime.py `_running_node_facts`
/// `node_wait_values`; display only): `{kind: key, key, value?}` from the
/// store, `{kind: gripper, component_id?, state}` from the gripper status.
class WaitObservations {
 public:
  virtual ~WaitObservations() = default;
  virtual void Observed(const NodeAttempt &attempt, CanonicalValue::Object observation) = 0;
};

/// S2.4: the run's admission evidence of a scene node (runtime.py
/// `program_node_evidence`), or null when none is owed.
class NodeEvidenceSource {
 public:
  virtual ~NodeEvidenceSource() = default;
  [[nodiscard]] virtual std::optional<CanonicalValue::Object> ProgramNodeEvidence(
      const NodeAttempt &attempt, std::string_view owner_api) const = 0;
};

/// OD-427: what the simulator nodes resolve at the engine
/// (program_simulation_port.py `_BoundRun`, bound at run start): the
/// Deployment's object links (`simulation_scene`: the cell frame and the
/// simulator entity of each Program scene resource it declares), the
/// Program's declared scene resources and the Program Binding's frames
/// (`frame_bindings`: {component, frame} -> compiled frame name).
struct SimulationRunContext {
  /// None when the Deployment links no simulation entity.
  std::optional<std::string> cell_frame_id;
  std::map<std::string, std::string, std::less<>> scene_entities;
  std::set<std::string, std::less<>> declared_scene_resources;
  std::map<std::pair<std::string, std::string>, std::string> target_frames;
  /// A known reset's between-nodes scene latch at the Manager (runtime.py:
  /// with the Manager's liveness socket only).
  bool scene_latch{false};
};

/// program_simulation_port.py `_text`: a string of 1 to 4096 bytes with no
/// whitespace and no control character.
[[nodiscard]] bool SimulationIdentifierText(const CanonicalValue *value) noexcept;

struct NodeActionServices {
  /// Required.
  ValueStore *store{nullptr};
  /// Required (CatalogParameterRules).
  const NodeParameterRules *rules{nullptr};
  /// Required for every node kind that sends a request.
  const CapturedBinding *binding{nullptr};
  /// The held time of hold scopes (S2.4); null: nothing is ever held.
  const HeldTimeSource *held{nullptr};
  AfterResultSink *after_result{nullptr};
  /// The run owner's publication sender (frames a node's answer asks for).
  OwnerFrameSender *frames{nullptr};
  OperatorQuestions *questions{nullptr};
  /// The waits' last reads (the run owner); null: not shown.
  WaitObservations *waits{nullptr};
  const NodeEvidenceSource *evidence{nullptr};
  /// The run executes on the Mock lane: the I/O requests carry their node's
  /// input script (O4).
  bool mock_lane{false};
  /// S2.6: what the stateless model receiver needs of the run's capture
  /// (model_requests.hpp), built from the Applied Program selection; null:
  /// every `assistant.*` request carries no contract and the receiver
  /// refuses `assistant.query_model` typed (`model_contract_unavailable`).
  // TODO(S2.4): the run owner builds it with ModelRunContext::FromAppliedSelection.
  const ModelRunContext *model{nullptr};
  /// OD-427: the run's simulator context; null when the Program has no
  /// simulator node.
  const SimulationRunContext *simulation{nullptr};
};

/// What a node keeps across its attempts within one run (the factory holds
/// it per node instance): the pneumatic dwell still to run after a Stop
/// (O17) and the Mock input script's start index (O4).
struct NodeCarry {
  /// Program time of the dwell that ran before the confirmed cancel.
  std::optional<Nanoseconds> dwell_elapsed;
  /// Program time of the confirmed cancel, and the held time of the hold
  /// scope then (for `dwell_while_held: count`).
  Nanoseconds dwell_cancelled_at{0};
  std::uint64_t mock_start_index{0U};
};

class NodeActionFactory final : public LeafFactory {
 public:
  /// `leaves`: every leaf of the run's tree by node instance id.
  /// `keys`: the engine's one class 1 key counter per application start
  /// (request_keys.hpp), owned by the cycle owner (S2.4); it outlives the
  /// factory.
  NodeActionFactory(NodeActionServices services, RunnerKeyMinter &keys,
                    std::map<std::string, LeafCapture, std::less<>> leaves);
  ~NodeActionFactory() override;

  [[nodiscard]] std::variant<std::unique_ptr<LeafAction>, NodeFailure> NewAttempt(
      const NodeSpec &leaf, const NodeAttempt &attempt) override;

  /// The E4 class of a node kind (contract §3.1); nullopt for a kind that is
  /// no leaf of the catalog.
  [[nodiscard]] static std::optional<E4Class> ClassOf(std::string_view node_id);
  /// Every leaf kind of the catalog (content 4.0.0) the engine runs.
  [[nodiscard]] static const std::vector<std::string_view> &LeafKinds();

  struct Shared;

 private:
  std::unique_ptr<Shared> shared_;
};

/// The latest-fact keys a node reads (contract §4; subjects as S1.6 sends
/// them).
[[nodiscard]] FactKey CellFactKey();
[[nodiscard]] FactKey SceneRevisionFactKey();
[[nodiscard]] FactKey ActiveTcpFactKey(std::string_view component_id);

}  // namespace manyforge::program_engine
