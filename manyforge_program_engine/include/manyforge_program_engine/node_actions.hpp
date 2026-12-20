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
#include "manyforge_program_engine/operation_intent.hpp"
#include "manyforge_program_engine/request_keys.hpp"
#include "manyforge_program_engine/tree.hpp"
#include "manyforge_program_engine/typed_copy.hpp"
#include "manyforge_program_engine/value_store.hpp"

#include <manyforge_link_schema/link_catalog.generated.hpp>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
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

struct DataExchangeCapture {
  struct Input {
    std::string name;
    std::uint32_t index;
    link::ProgramValueType type;
  };
  struct Output {
    std::string key;
    std::uint32_t index;
    link::ProgramValueType type;
  };
  std::string component_id;
  std::string operation;
  std::uint32_t operation_index{0U};
  std::uint32_t max_fields{0U};
  std::uint32_t max_text_bytes{0U};
  bool cancellable{false};
  std::vector<Input> inputs;
  std::vector<Output> outputs;
};

/// One captured leaf (S2.7 fills it from the captured Program v5).
struct LeafCapture {
  AttemptInputRequest inputs;
  /// The nearest self-or-ancestor whose effective stop policy is `hold`
  /// (S2.4): its held time is left out of `*_while_held: pause` timers.
  std::string hold_scope;
  /// The node's own `recovery_policy` is `pause_for_operator`: its failed
  /// operation stays live for the operator instead of closing
  /// (runner `hold_failures_for_intervention`).
  bool holds_failure{false};
  std::optional<DataExchangeCapture> data_exchange;
};

/// A command target of the captured Program Binding.
struct TargetBinding {
  std::string component_id;
  std::string command_target_id;
  std::set<std::string, std::less<>> capabilities;
};

/// Resolved exactly as for Start, with no attempt-local identity.
struct ResolvedMotionPreparation {
  TargetBinding target;
  intent::MotionPayload payload;  // move_id is assigned only on the wire
  AttemptInputs inputs;
  std::optional<double> blend_zone_m;
  bool blend_recheck_goal{false};  // OD-671
};

struct CommittedMotion {
  NodeAttempt attempt;
  RequestRef request;
  ResolvedMotionPreparation motion;
  std::optional<std::uint64_t> operation_id;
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
  /// `_named_gripper_position` of the aliases `open` and `closed`.
  std::map<std::string, intent::CoordinatePosition, std::less<>> named_positions;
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

/// A scene commit's `frame_ref` (l2.fbs SceneTransactionFrameRef, the arms
/// a Program node names), owned: the cell frame with the cell's identity,
/// the Program Binding's exact component frame, or a scene resource.
struct SceneCommitCellFrame {
  std::string cell_id;
};
struct SceneCommitComponentFrame {
  std::string controllable_component_id;
  std::string frame_role_id;
  std::string model_instance_id;
};
struct SceneCommitResourceFrame {
  std::string scene_resource_id;
};
using SceneCommitFrame = std::variant<SceneCommitCellFrame, SceneCommitComponentFrame, SceneCommitResourceFrame>;
/// `_node_pose_and_frame` + `_scene_pose3`: a scene operation's `pose` (the
/// wire's Pose, unit quaternion) and `frame_ref`.
struct SceneCommitPose {
  intent::Pose pose;
  SceneCommitFrame frame_ref;
};
/// `_scene_shape`: a scene operation's `shape` (l2.fbs RequestCollisionShape;
/// a mesh without its digest, which the Manager fills). Equal when every
/// member is (numbers by value: -0.0 equals 0.0, as their canonical JSON).
struct SceneCommitBox {
  intent::PositionM box_dimensions_m;
  bool operator==(const SceneCommitBox &) const = default;
};
struct SceneCommitSphere {
  double sphere_radius_m{};
  bool operator==(const SceneCommitSphere &) const = default;
};
struct SceneCommitCylinder {
  double cylinder_height_m{};
  double cylinder_radius_m{};
  bool operator==(const SceneCommitCylinder &) const = default;
};
struct SceneCommitMesh {
  std::string mesh_resource_uri;
  intent::PositionM mesh_scale;
  bool operator==(const SceneCommitMesh &) const = default;
};
using SceneCommitShape = std::variant<SceneCommitBox, SceneCommitSphere, SceneCommitCylinder, SceneCommitMesh>;

/// The operation intent's run identities (the captured Program Binding's).
struct CapturedIdentity {
  std::string program_revision;
  std::string program_binding_id;
  std::string expected_graph_revision;
  std::string expected_retained_bundle_id;
};

struct PoseParts;  // pose_math.hpp
/// A stored pose's parts as the operation intent's Pose.
[[nodiscard]] intent::Pose IntentPose(const PoseParts &pose);

/// S2.7: the run's captured Program Binding, read-only. Each lookup is
/// memory only; a refusal is the node's typed failure
/// (`owner_request_failed` with the binding's reason, as the runner's
/// ProductionPortError).
class CapturedBinding {
 public:
  virtual ~CapturedBinding() = default;
  [[nodiscard]] virtual const CapturedIdentity &IntentIdentity() const = 0;
  [[nodiscard]] virtual const std::string &program_binding_id() const = 0;
  [[nodiscard]] virtual std::uint64_t claim_generation() const = 0;
  /// A node's `target` (OD-493: typed; an absent `target` is refused as the
  /// runner refused a missing reference).
  [[nodiscard]] virtual std::variant<TargetBinding, NodeFailure> Target(
      const std::optional<params::TargetReference> &reference) const = 0;
  /// `_frame_reference`: a declared frame as the native owner resolves it.
  [[nodiscard]] virtual std::variant<intent::MotionReference, NodeFailure> Frame(
      const params::PoseFrameRef &frame, std::string_view field) const = 0;
  /// `_is_base_frame`.
  [[nodiscard]] virtual bool IsBaseFrame(const std::optional<params::PoseFrameRef> &frame,
                                         const std::optional<params::FrameReference> &base_frame) const = 0;
  /// `_require_captured_reference(binding, "frame_bindings", ...)`.
  [[nodiscard]] virtual std::optional<NodeFailure> RequireCapturedFrame(
      const std::optional<params::FrameReference> &frame, std::string_view field) const = 0;
  /// `_reference`: a motion's target or offset reference; null stays none.
  [[nodiscard]] virtual std::variant<std::optional<intent::MotionReference>, NodeFailure> MotionReference(
      const std::optional<params::MotionReferenceParameter> &reference,
      const std::optional<params::FrameReference> &base_frame, std::string_view field) const = 0;
  /// `_collision_rules` (with the binding's spring sliders) of a move.
  [[nodiscard]] virtual std::variant<std::vector<intent::CollisionRule>, NodeFailure> CollisionRules(
      std::span<const params::CollisionRuleParameter> rules) const = 0;
  /// The same of one leg's rows of a pick or place sequence.
  [[nodiscard]] virtual std::variant<std::vector<intent::CollisionRule>, NodeFailure> CollisionRules(
      std::span<const params::SequenceCollisionRule> rules, link::SequenceCollisionRuleLeg leg) const = 0;
  /// `read_descriptor`: read and check the target's descriptor
  /// (`_gripper_descriptor`); false for the numeric planning preflight,
  /// which reads only the command schema (production_ports.py
  /// `_gripper_payload`).
  [[nodiscard]] virtual std::variant<GripperBinding, NodeFailure> Gripper(
      const TargetBinding &target, bool read_descriptor) const = 0;
  /// `_io_signal`: the signal is bound (and an output when `output`).
  [[nodiscard]] virtual std::optional<NodeFailure> RequireSignal(
      const std::optional<params::SignalReference> &signal, bool output) const = 0;
  /// `_node_pose_and_frame` + `_scene_pose3`: a scene commit's pose and frame
  /// (OD-493: typed; an absent `pose` is refused as the runner refused a
  /// missing mapping). `field` names the parameter in the refusals.
  [[nodiscard]] virtual std::variant<SceneCommitPose, NodeFailure> ScenePose(
      const std::optional<params::StoredPose> &pose, std::string_view field) const = 0;
  /// `_scene_shape` (field `shape`; an absent shape is refused).
  [[nodiscard]] virtual std::variant<SceneCommitShape, NodeFailure> SceneShape(
      const std::optional<params::ProgramShape> &shape) const = 0;
  /// The attach's carrier: `frame` is `carrier_frame_ref` when
  /// `explicit_reference` (its frame must be in the binding), else the frame
  /// of the robot's active TCP the node resolved for `carrier_frame:
  /// {kind: active_tcp}`; an absent `touch_bodies` is refused.
  [[nodiscard]] virtual std::variant<CarrierResolution, NodeFailure> Carrier(
      const TargetBinding &target, const params::FrameReference &frame, bool explicit_reference,
      const std::optional<std::vector<params::ComponentBodyRef>> &touch_bodies) const = 0;
  /// production_ports.py `_interrupt_stop_chains` (2976-3053): the qualified
  /// Stop stage order of the exact Targets motion row this operation
  /// participant used (`command.stop_response.stages`), or null when absent,
  /// unreadable, mismatched, or carrying `stop_response_error`: the row read
  /// once at run open, held by reference (OD-507 P3: valid for the run; no
  /// copy). `participant`: a typed participant of the operation the motion's
  /// result or F4 row carries (shared.fbs OperationParticipant); read for its
  /// component, command target, capability and control binding id and
  /// revision. Act only (the interrupt judgment); allocates nothing.
  [[nodiscard]] virtual const std::vector<std::string> *StopChain(
      const link::OperationParticipant &participant) const = 0;
};

/// S2.4: bookkeeping after a node's result is recorded (contract §3.2:
/// `release_io_watch`, `release_planning_job`, a close, a watch's `cancel`
/// after its match): not part of the node's action. The owner sends it at
/// once and follows its one answer.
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
/// `node_wait_values`; display only; P2WaitValue): a key's read from the
/// store, or the gripper status's judged state.
struct WaitObservation {
  enum class Kind : std::uint8_t { kKey, kGripper, kDataExchange };
  Kind kind{Kind::kKey};
  /// kKey: the key and its read (absent: nothing read yet).
  std::string key;
  std::optional<CanonicalValue> value;
  /// kGripper: the judged state and the gripper, when the node names one.
  link::GripperCommandState state{};
  std::optional<std::string> component_id;
  // kDataExchange: the operation awaiting settlement on component_id.
  std::string operation;
  [[nodiscard]] bool operator==(const WaitObservation &) const = default;
};

class WaitObservations {
 public:
  virtual ~WaitObservations() = default;
  virtual void Observed(const NodeAttempt &attempt, WaitObservation observation) = 0;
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
  /// Required: the sourced values' checks (ResolveAttemptInputs).
  const CatalogParameterRules *rules{nullptr};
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
  /// OD-505 (72) A, OD-510 (6), C16: the run's capacities (the host's, from
  /// its `cell` fact of the run's publication, and the run image's), from
  /// which the factory reserves every branch's latches at run open.
  link::catalog::RuntimeCapacities capacities{};
  /// OD-513 (14): the run owner's operation-row store (a motion's or
  /// gripper's request rows, each branch's judged rows).
  OperationRowStore *rows{nullptr};
};

/// What a node keeps across its attempts within one run (the factory holds
/// it per node instance): the pneumatic dwell still to run after a Stop
/// (O17), the Mock input script's start index (O4), and phase 5's trigger
/// progress, decide-ahead value and commit pass (leaf.hpp phase 5 seam).
struct NodeCarry {
  /// Program time of the dwell that ran before the confirmed cancel.
  std::optional<Nanoseconds> dwell_elapsed;
  /// Program time of the confirmed cancel, and the held time of the hold
  /// scope then (for `dwell_while_held: count`).
  Nanoseconds dwell_cancelled_at{0};
  std::uint64_t mock_start_index{0U};
  /// S5.3, a motion node: fired triggers and travel of this execution
  /// (D30 b). E2 writes it (F14, the motion's result) and resets it.
  TriggerProgress triggers;
  /// S5.2, a `decide_ahead` node: the value taken ahead (D24). E2 writes it;
  /// a Stop before the tree passes the node discards it (E1).
  std::optional<AheadValue> ahead;
  /// S5.1/S5.2, a node of a committed gap: written by E1 on A's commit
  /// result, read once by the node's leaf when the tree passes it.
  std::optional<CommitPass> commit_pass;
  /// The input views of the node's arm effect, confirm item or early read
  /// (GapMemberOf, TakeAhead): made at the node's first such request in the
  /// run and reused; valid until the next one.
  std::shared_ptr<void> views;
};

namespace link_input {
class Arena;
}

class NodeActionFactory final : public LeafFactory {
 public:
  /// `leaves`: every leaf of the run's tree by node instance id.
  /// `keys`: the engine's one class 1 key counter per application start
  /// (request_keys.hpp), owned by the cycle owner (S2.4); it outlives the
  /// factory.
  /// `root`: the run's tree; the run's latch arena (one per branch that can
  /// be in flight at once) is reserved from it here, at run open.
  NodeActionFactory(NodeActionServices services, RunnerKeyMinter &keys,
                    std::map<std::string, LeafCapture, std::less<>> leaves, const NodeSpec &root);
  ~NodeActionFactory() override;

  [[nodiscard]] std::variant<std::unique_ptr<LeafAction>, NodeFailure> NewAttempt(
      const NodeSpec &leaf, const NodeAttempt &attempt) override;

  /// Observe the same values and binding that a Start would resolve now.
  /// Speculative failures have no Program effect and leave Start to resolve again.
  [[nodiscard]] std::optional<ResolvedMotionPreparation> ResolveMotionPreparation(
      std::string_view node_instance_id) const;
  [[nodiscard]] intent::OperationIntent MotionArmIntent(
      const NodeAttempt &attempt, const ResolvedMotionPreparation &resolved) const;
  [[nodiscard]] intent::OperationIntent MotionPreparationIntent(
      RunId run, const ResolvedMotionPreparation &resolved,
      const std::string &preparation_key) const;

  /// Phase 5 seam (leaf.hpp), owner P5-E2.
  /// The node's carry, for the run owner's writes (CommitPass at A's commit
  /// result, AheadValue discard on a Stop); null for no leaf of the run.
  [[nodiscard]] NodeCarry *CarryOf(std::string_view node_instance_id);
  /// S5.1/S5.2 (model §2.5 "What is armed", contract §3.4): how the gap node
  /// `attempt` (reserved at the arm) is passed at A's commit.
  /// - an `in_flow` effect: kEffect, with the request it would send on entry,
  ///   values fixed now (its views live in the node's carry until its next
  ///   request): `io.set_output(s)`, `rules.set_active`,
  ///   `io.clear_outside_change`, a pneumatic `gripper.command_position`, and
  ///   a `logic.set_value` whose key the host reads (O9: its publication;
  ///   the write is prepared now and committed when the tree passes the node).
  /// - `logic.set_value`, `geometry.offset_pose`, and a `logic.check_condition`
  ///   whose condition is a literal: kEngineLocal (run on A's commit result).
  /// - a decision or a wait (`confirm_at_blend`) whose source the host can
  ///   read (OD-651: an input's level, a key's comparison): kConfirmed,
  ///   `source` its value's source, expecting the check's result `prepared`
  ///   (the route to B, OD-626; `true` without one; a wait passes only if
  ///   already met when B is sent, spec 420 §9.2). A read (`io.get_input`)
  ///   expects `prepared`, the value B was prepared with, read once at B's
  ///   preparation (D39).
  /// - a node with its value taken ahead (`decide_ahead`, TakeAhead):
  ///   kDecidedAhead once its read answered or held as failed (OD-627);
  ///   whatever its result, the look-ahead's route (OD-626) already leads
  ///   from it to B.
  /// Anything else is a typed failure: the gap cannot be armed (B's miss
  /// `tree_not_there_yet`, naming this node).
  struct GapMemberRequest {
    GapMember member;
    std::optional<OutgoingRequest> effect;
    /// kConfirmed: the confirm item's `source` (views in the node's carry).
    link::UnionIn<link::ArmConfirmSource> source{};
  };
  /// `overlay` (OD-631): the gap's earlier writes computed at the arm
  /// (GapWriteOf), read in place of the store's values.
  [[nodiscard]] std::variant<GapMemberRequest, NodeFailure> GapMemberOf(
      const NodeAttempt &attempt,
      const std::optional<std::variant<bool, CanonicalValue>> &prepared = std::nullopt,
      const KeyValues *overlay = nullptr);
  /// OD-631: the values the gap's writer `attempt` (LookAheadEntry::
  /// gap_computed) will write when the tree passes it, known now: a value
  /// write (`logic.set_value`) computed from its inputs (`overlay`: the gap's
  /// earlier computed writes), or a read taken ahead, its answer's values.
  /// A typed failure when it cannot be resolved (the gap is then not armed).
  [[nodiscard]] std::variant<ValueWrites, NodeFailure> GapWriteOf(const NodeAttempt &attempt,
                                                                  const KeyValues *overlay);
  /// OD-631, OD-626: the result decision `node` (`logic.check_value`,
  /// `logic.check_condition`) gives on `overlay` in place of the store's
  /// values for its keys (false: it fails); nullopt for another kind.
  [[nodiscard]] std::optional<bool> DecideWith(std::string_view node, const KeyValues &overlay);
  /// S5.1 (D35): a gap effect's answer (its `effects[]` request's result or
  /// refusal, after the tree passed the node as sent), judged as the node's
  /// leaf judges its own request's answer: nullopt succeeded, else the
  /// node's typed failure (a late failure, D26). A publication's answer goes
  /// to the publisher; a refused one still committed (nullopt).
  [[nodiscard]] std::optional<NodeFailure> GapAnswerOf(const NodeAttempt &attempt, const LinkFrame &answer);
  /// S5.2 (D24; model §2.4 "Decide ahead, exactly"): take the value of the
  /// `decide_ahead` node `context.attempt()` now (look_ahead.hpp
  /// DecideAheadOfLeaf names when), under the attempt the run owner reserved
  /// for it; the tree enters the node with that attempt. The node's own
  /// request is sent through `context` (its Mock input script with it, O4).
  /// Taken once: with a value already held, nothing (monostate). A decision
  /// on Program values or poses already known is decided at once
  /// (monostate). A read returns its request, whose answer goes to
  /// AheadAnswerOf; a read refused at its send is the node's result, held
  /// (monostate; OD-627). A typed failure (the node failed before its read):
  /// nothing is held; the node is evaluated at its entry.
  [[nodiscard]] std::variant<std::monostate, RequestRef, NodeFailure> TakeAhead(LeafContext &context);
  /// The answer of TakeAhead's read `read`, held as the node's (OD-627; the
  /// read is not sent again): a refusal is held as the node's failure; a
  /// result is judged now (OD-626): a decision is decided on it, a read
  /// holds its failure or the values it writes when the tree passes it. An
  /// answer to a read no longer held (discarded by a Stop) holds nothing.
  void AheadAnswerOf(LeafContext &context, RequestRef read, const LinkFrame &answer);
  /// OD-626: the result decision `context.attempt()` would give now, from
  /// the values held now (a Program-value check, a pose comparison in one
  /// frame), without sending or holding anything; nullopt when it needs a
  /// read or is no decision. The look-ahead routes a confirm-at-blend
  /// decision by it.
  [[nodiscard]] std::optional<bool> DecideNow(LeafContext &context);
  /// H2 (D32): store key `key`'s declared type and its value now, which
  /// the arm confirms still holds at B's send (ArmedGap::Guard). Nullopt
  /// when the key's declared type has no host comparison (bool, int64,
  /// float64, string) or it holds no value: not guarded.
  [[nodiscard]] std::optional<std::pair<std::string, CanonicalValue>> GuardValueOf(std::string_view key);
  /// H2: `guard`'s confirm item source (`key == value`), built in `arena`.
  [[nodiscard]] static link::UnionIn<link::ArmConfirmSource> GuardSourceIn(const ArmedGap::Guard &guard,
                                                                           link_input::Arena &arena);
  /// S5.3 (contract §3.3, §3.4): the `triggers[]` of motion `node`'s Start
  /// as B's arm carries them (`ArmMembers.triggers`), built in `arena` from
  /// its resolved `inputs` and its execution's progress. Nullopt: none.
  [[nodiscard]] std::optional<link::Seq<link::TriggerRequestIn>> MotionTriggers(
      std::string_view node, const AttemptInputs &inputs, link_input::Arena &arena);
  /// O4 (OD-659): on the Mock lane, interrupt move `node`'s input script as
  /// B's arm carries it (`ArmMembers.mock_simulation`; the arm is B's first
  /// Start), built in `arena` for `attempt` from its resolved `inputs`.
  /// Null off the Mock lane, for another kind, or without rows.
  [[nodiscard]] const link::MockIoNodeStartIn *MotionMockScript(
      std::string_view node, const NodeAttempt &attempt, const AttemptInputs &inputs, link_input::Arena &arena);

  /// The E4 class of a node kind (contract §3.1); nullopt for a kind that is
  /// no leaf of the catalog.
  [[nodiscard]] static std::optional<E4Class> ClassOf(std::string_view node_id);
  /// OD-511: a kind whose request gets operation rows (a motion's or a
  /// gripper's: its result and F4 rows), reserved at run open.
  [[nodiscard]] static bool KeepsOperationRows(std::string_view node_id);
  /// Every leaf kind of the catalog (content 4.0.0) the engine runs.
  [[nodiscard]] static const std::vector<std::string_view> &LeafKinds();

  struct Shared;

 private:
  std::unique_ptr<Shared> shared_;
};

}  // namespace manyforge::program_engine
