#pragma once

// The run starter (slice S2.7 part B, "Describe and the run starter"): the
// Applied Program read into the run owner's and the tree's setup, the
// stored-values register at run start, and the Applied Program's
// stored-value facts for the stored-value commands.
//
// Runner map: manyforge_program_runner/runtime.py `start_run` (4480-4660),
// `_simulation_context_requirement` (1311-1540), `_applied_global_rule_ids`,
// `_with_global_rule_keys`, `_reconcile_persistent_keys`,
// `_committed_activation`, `_validate_persistent_value`;
// manyforge_behavior program_run_owner.py `build_applied_program_run_admission`,
// `build_program_run_admission`, ProgramRunOwner.start (the
// `manyforge.program_run_capture.v3` capture); program_runtime.py
// ProgramRunCapture; program.py `program_node_policies`,
// `program_value_declarations` (the implicit system keys); assistant_program_port.py
// `bind` (the run-start refusals); production_ports.py `_parse_context`,
// `_target`, `_frame_reference`, `_reference`, `_io_signal`,
// `_collision_rules`, `_gripper_descriptor`, `_named_gripper_position`,
// `_node_pose_and_frame`, the attach's carrier block (OD-372);
// executable_node_resolver.py `_derived_active_tcp_key` and the catalog's
// `blackboard.reads`.
//
// Describe's refusals, in this order:
//  1. the Program format (`program_format_unsupported`) and the compile
//     (`node_timing_unsupported`, `program_capture_resolution_failed`);
//  2. the Applied identities (Program, binding, selection and environment
//     must name one capture: `program_run_admission_failed`, the runner's
//     ProgramRunOwnerError at admission);
//  3. `rule_unknown` (RequireKnownRules);
//  4. the simulator: RequireSimulator for simulator nodes, then the Manager
//     graph's component simulator dependency (`program_run_admission_failed`
//     with the runner's messages);
//  5. the assistant bind refusals in the port's order
//     (`program_run_admission_failed`, the port's messages).
//
// Everything here runs on the event loop, memory only; nothing waits.

#include "manyforge_program_engine/captured_program.hpp"
#include "manyforge_program_engine/catalog_rules.hpp"
#include "manyforge_program_engine/cycle_owner.hpp"
#include "manyforge_program_engine/node_actions.hpp"
#include "manyforge_program_engine/node_availability.hpp"
#include "manyforge_program_engine/persistent_register.hpp"
#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/stored_value_commands.hpp"
#include "manyforge_program_engine/types.hpp"
#include "manyforge_program_engine/value_publication.hpp"
#include "manyforge_program_engine/value_store.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

inline constexpr std::string_view kProgramRunCaptureSchema = "manyforge.program_run_capture.v3";

// ---------------------------------------------------------------------------
// The captured Program's pieces (pure functions of the typed L2 documents;
// node parameters typed, OD-493).
// ---------------------------------------------------------------------------

/// The Program's values (program.py `program_value_declarations`): the
/// declared keys, the implicit system keys (`active_tcp/<c>/<t>` of every
/// motion, planning and Set TCP target, `node_outcome.<id>` of every motion,
/// `motion_group_state.<group>` of `all` and every named group,
/// `interrupt_state.<rule>` of every rule the tree or a formula names, and of
/// each of `deployment_rule_ids`), the Program parameters with their
/// defaults, each key's `allowed_frames`, the declared scene resources, the
/// Program setting `value_capacity` (each member in its range; else
/// refused), and, with `rules` (the build's catalog), every value-source
/// expression typed by its destination. Refused
/// `program_capture_resolution_failed`. The frame facts are the caller's
/// (the Applied `program_frame_facts`).
[[nodiscard]] std::variant<ProgramValuesInput, TypedError> ReadProgramValues(
    const link::ProgramDocument &program, const CatalogParameterRules *rules,
    const std::vector<std::string> &deployment_rule_ids = {});

/// OD-470 (ap): the engine read behind Composer's Apply warning. The stored
/// values (`stored`: the register's values of the candidate's project) of
/// the candidate Program's persistent keys beyond the candidate's
/// `value_capacity`: nullopt when none, else the run-start backstop's answer
/// (StoredValuesBeyondCapacity: same code, message and details). A
/// candidate ReadProgramValues refuses is refused the same way.
[[nodiscard]] std::variant<std::optional<TypedError>, TypedError> CandidateCapacityExcess(
    const link::ProgramDocument &candidate, const KeyValues &stored);

/// program.py `program_node_policies`: the sparse, instance-sorted rows of
/// every node whose recovery policy or Stop policy is not the default.
[[nodiscard]] CanonicalValue::Array NodePolicies(const link::ProgramDocument &program);

/// The capture's `node_policy_digest`: "sha256:" + SHA-256 of RFC 8785 of
/// the node-policy vector (ProgramRunCapture.__post_init__).
[[nodiscard]] std::string NodePolicyDigest(const CanonicalValue::Array &policies);

/// The carrier targets' grasp-lost keys (`<component>/<command target>` ->
/// `on_grasp_lost.set_key` of each `scene.attach_carried_object`, D38).
/// Two attaches of one target naming different keys are refused
/// `program_capture_resolution_failed` (the key is per target).
[[nodiscard]] std::variant<std::map<std::string, std::string, std::less<>>, TypedError>
GraspLostKeys(const link::ProgramDocument &program);

/// The robots whose Active TCP key the Program declares (program.py
/// `_declare_active_tcp_selector_keys`): the target components of every
/// motion, planning and Set TCP node, sorted, unique.
[[nodiscard]] std::vector<std::string> ActiveTcpComponents(const link::ProgramDocument &program);

/// The I/O devices whose `io_anomaly.<component_id>.*` keys the Program
/// declares, sorted, unique: their F7 `io_anomaly` subjects are declared and
/// watched (engine-wide facts).
[[nodiscard]] std::vector<std::string> IoAnomalyComponents(const link::ProgramDocument &program);

/// The Mock lane's input scripts: some I/O node authors `mock_simulation`
/// rows (the runner's Mock port acts only once a node sends one).
[[nodiscard]] bool UsesMockSimulation(const link::ProgramDocument &program);

/// assistant_program_port.py `bind`, the run-start refusals in its order:
/// a query without the retained projection; the projection's own shape
/// (`_parse_assistant`); per query node: an unretained endpoint or template,
/// the template variables, the output key's declaration and fields, the
/// confidence threshold, the response mode and the image transport. Code
/// `program_run_admission_failed` (the runner's admission failure), the
/// port's message. `assistant_projection`: the selection's retained
/// projection (an open document by design, read as a value at this edge),
/// null without one.
/// NOT here: the site transport's `validate_endpoint` (the model receiver's
/// transport) and the audit sink (the receiver's M5 commit).
[[nodiscard]] std::optional<TypedError> RequireAssistantBind(
    const link::ProgramDocument &program, const CanonicalValue *assistant_projection);

/// The id prefix of a simulator component's derived component type (the
/// deployment compiler's `manyforge.<tag>.<shape digest>`, tag `simulator`).
inline constexpr std::string_view kSimulatorComponentTypePrefix = "manyforge.simulator.";

/// program_simulation_port.py `bind` (OD-427): the simulator nodes' context
/// from the Program's `scene`, the Applied `simulation_scene` (null: none)
/// and the binding's `frame_bindings`, with the port's checks; a refusal is
/// `program_run_admission_failed` with the port's message.
[[nodiscard]] std::variant<SimulationRunContext, TypedError> ReadSimulationRunContext(
    const link::ProgramDocument &program, const link::ProgramBindingDocument &binding,
    const link::SimulationScene *simulation_scene);

/// OD-427: the Scenario has a simulator component (its Manager graph's cell
/// graph holds a component of the simulator's derived type). It stands for
/// the runner's configured simulator owner (`--simulation-control-config`).
[[nodiscard]] bool ScenarioHasSimulator(const link::ManagerGraphProjection *manager_graph);

/// What a Program needs of the simulator, read from a catalog's rules
/// (`_simulation_node_requirements`): a node of the simulator owner with a
/// cell-global capability (the catalog build gate admits only the
/// simulator's own, OD-505 (73) R3), and the exact references of each
/// target-bound requirement, (kind `target` | `signal`, component, identity).
struct SimulationNeeds {
  bool simulator_node{false};
  std::set<std::tuple<std::string, std::string, std::string>> references;
};
/// The Program's SimulationNeeds under `rules` (the build's catalog at a
/// run; synthetic catalogs in tests); a target-bound requirement without an
/// exact reference refuses `program_run_admission_failed`.
[[nodiscard]] std::variant<SimulationNeeds, TypedError> SimulationNeedsOf(const CatalogParameterRules &rules,
                                                                          const link::ProgramDocument &program);

/// runtime.py `_simulation_context_requirement`: whether the Program needs
/// the simulator owner (a simulator node on a cell with an Isaac ROS
/// component, or a target-bound component that depends on Isaac), from the
/// build's catalog (required capabilities), the binding and the Manager graph
/// (`component_simulator_dependencies`); refused
/// `program_run_admission_failed` when a simulator node has no Isaac
/// component or the Scenario no simulator component (ScenarioHasSimulator,
/// OD-427), or when the graph cannot decide it. A target-bound dependency on
/// Isaac is checked but never refused for the simulator owner (every
/// launcher configured the runner's). `manager_graph` null: the Program
/// needs the graph only when it has a simulator node (refused then); a
/// target-bound dependency is then not checked.
[[nodiscard]] std::optional<TypedError> RequireSimulatorDependency(
    const link::ProgramDocument &program, const link::ProgramBindingDocument &binding,
    const link::ManagerGraphProjection *manager_graph, std::string_view retained_bundle_id,
    std::string_view graph_revision);

// ---------------------------------------------------------------------------
// The captured binding (node_actions.hpp's CapturedBinding).
// ---------------------------------------------------------------------------

/// RP-09 (S2.7): the Applied Program's initial scene, resolved against its
/// binding (production_ports.py `_initial_scene_operations`,
/// `_initial_pose_and_frame`): one `add_object` per Program `scene` row, in
/// id order with the pick objects last; a cell-frame pose names no cell yet
/// (the preparation fills the view's).
class AppliedSceneTargets final : public SceneTargetSource {
 public:
  [[nodiscard]] std::variant<SceneTarget, TypedError> FromApplied(const AppliedProgram &applied) override;
};

/// One authored collision rule row of a move (no spring slider row), the
/// way the motion sends it (collision_rules.py `sent_collision_rules`): its
/// selections and its one value, a release with every default spelled out.
[[nodiscard]] intent::CollisionRule SentCollisionRule(const params::CollisionRuleParameter &row);

/// The run's Program Binding as the node actions read it, read once from
/// the typed binding into memory-only lookups. `targets`: the host's
/// `targets` read at run start (its `identity` and the
/// `manyforge.execution_targets.v5` inventory the gripper descriptors and the
/// Stop chains are read from; null: none, as for the initial scene).
class ProgramBindingView final : public CapturedBinding {
 public:
  /// Refused `program_capture_resolution_failed` for a binding the engine
  /// cannot read (production_ports.py `_parse_context`).
  [[nodiscard]] static std::variant<std::unique_ptr<ProgramBindingView>, TypedError> Read(
      const link::ProgramBindingDocument &binding, const link::TargetsReply *targets,
      std::uint64_t claim_generation);

  [[nodiscard]] const CapturedIdentity &IntentIdentity() const override { return identity_; }
  [[nodiscard]] const std::string &program_binding_id() const override { return identity_.program_binding_id; }
  [[nodiscard]] std::uint64_t claim_generation() const override { return claim_generation_; }
  [[nodiscard]] std::variant<TargetBinding, NodeFailure> Target(
      const std::optional<params::TargetReference> &reference) const override;
  [[nodiscard]] std::variant<intent::MotionReference, NodeFailure> Frame(const params::PoseFrameRef &frame,
                                                                         std::string_view field) const override;
  [[nodiscard]] bool IsBaseFrame(const std::optional<params::PoseFrameRef> &frame,
                                 const std::optional<params::FrameReference> &base_frame) const override;
  [[nodiscard]] std::optional<NodeFailure> RequireCapturedFrame(const std::optional<params::FrameReference> &frame,
                                                                std::string_view field) const override;
  [[nodiscard]] std::variant<std::optional<intent::MotionReference>, NodeFailure> MotionReference(
      const std::optional<params::MotionReferenceParameter> &reference,
      const std::optional<params::FrameReference> &base_frame, std::string_view field) const override;
  [[nodiscard]] std::variant<std::vector<intent::CollisionRule>, NodeFailure> CollisionRules(
      std::span<const params::CollisionRuleParameter> rules) const override;
  [[nodiscard]] std::variant<std::vector<intent::CollisionRule>, NodeFailure> CollisionRules(
      std::span<const params::SequenceCollisionRule> rules, link::SequenceCollisionRuleLeg leg) const override;
  [[nodiscard]] std::variant<GripperBinding, NodeFailure> Gripper(
      const TargetBinding &target, bool read_descriptor) const override;
  [[nodiscard]] std::optional<NodeFailure> RequireSignal(const std::optional<params::SignalReference> &signal,
                                                         bool output) const override;
  [[nodiscard]] std::variant<SceneCommitPose, NodeFailure> ScenePose(
      const std::optional<params::StoredPose> &pose, std::string_view field) const override;
  [[nodiscard]] std::variant<SceneCommitShape, NodeFailure> SceneShape(
      const std::optional<params::ProgramShape> &shape) const override;
  /// The binding's frame of `{component, frame}` (`component_frames`), or
  /// null.
  [[nodiscard]] const SceneCommitComponentFrame *ComponentFrame(std::string_view component,
                                                                std::string_view frame) const;
  [[nodiscard]] std::variant<CarrierResolution, NodeFailure> Carrier(
      const TargetBinding &target, const params::FrameReference &frame, bool explicit_reference,
      const std::optional<std::vector<params::ComponentBodyRef>> &touch_bodies) const override;
  [[nodiscard]] const std::vector<std::string> *StopChain(
      const link::OperationParticipant &participant) const override;

 private:
  using Pair = std::pair<std::string, std::string>;
  struct Signal {
    std::string value_type;
    link::IoSignalDirection direction{link::IoSignalDirection::input};
    link::IoTransitionCapability transition{link::IoTransitionCapability::sampled_only};
  };
  /// A bound capability's command schema (`command_schema`; null: none).
  struct CommandSchema {
    std::string id;
    std::string revision;
  };
  struct TargetRow {
    /// capability id -> its command schema, when it names one.
    std::map<std::string, std::optional<CommandSchema>, std::less<>> capabilities;
    bool pneumatic{false};
    /// The target's own frames (`frame_references` of its component).
    std::set<std::string, std::less<>> frames;
    /// The target's own collision-body roles.
    std::set<std::string, std::less<>> bodies;
  };
  struct SpringSlider {
    std::vector<double> axis;
    double max_compression_step_m{0.0};
    double stroke_m{0.0};
  };
  /// What a gripper target's retained descriptor resolves to (the targets
  /// read, `_gripper_descriptor`), read once at Read.
  struct GripperDescriptor {
    double default_dwell_s{0.0};
    double min_position{0.0};
    double max_position{0.0};
    std::map<std::string, intent::CoordinatePosition, std::less<>> named_positions;
    std::map<std::string, std::string, std::less<>> named_refusals;
  };
  /// One Targets motion row's qualified Stop chain (`command.stop_response`),
  /// nullopt when it can never give one (absent, unreadable, an error).
  struct StopChainRow {
    bool motion{false};
    std::string control_binding_id;
    std::string control_binding_revision;
    std::optional<std::vector<std::string>> stages;
  };

  ProgramBindingView() = default;
  /// `_require_captured_reference`: `reference` names exactly one row of
  /// `counts` (the binding's frame or collision-body bindings).
  [[nodiscard]] static std::optional<NodeFailure> RequireReference(const std::map<Pair, std::size_t> &counts,
                                                                   std::string_view component,
                                                                   std::string_view local, std::string_view field);
  void ReadTargets(const link::TargetsReply *targets);
  [[nodiscard]] std::variant<GripperDescriptor, NodeFailure> ReadDescriptor(const link::TargetsReply *targets,
                                                                            const Pair &target,
                                                                            const CommandSchema &schema,
                                                                            bool pneumatic) const;

  CapturedIdentity identity_;
  std::uint64_t claim_generation_{};
  std::string cell_id_;
  /// The targets read names the captured deployment and the v5 inventory.
  bool targets_current_{false};
  std::map<Pair, TargetRow> targets_;
  std::map<Pair, Signal> signals_;
  /// How many rows of `frame_bindings` / `collision_body_bindings` name a
  /// reference.
  std::map<Pair, std::size_t> frame_references_;
  std::map<Pair, std::size_t> body_references_;
  /// (component, frame) -> the native component frame (scene commits).
  std::map<Pair, SceneCommitComponentFrame> component_frames_;
  std::map<std::string, std::set<std::string, std::less<>>, std::less<>> component_bodies_;
  /// (component, element) -> the slider row (`collision_rule_spring_sliders`).
  std::map<Pair, SpringSlider> spring_sliders_;
  /// Each gripper target's descriptor, or the runner's refusal of it.
  std::map<Pair, std::variant<GripperDescriptor, NodeFailure>> gripper_descriptors_;
  /// (component, command target, operation capability) -> its Targets rows.
  /// Found by the participant's views (std::less<>: no key copied).
  std::map<std::tuple<std::string, std::string, std::string>, std::vector<StopChainRow>, std::less<>> stop_chains_;
};

// ---------------------------------------------------------------------------
// The Applied Program's stored-value facts (stored_value_commands.hpp).
// ---------------------------------------------------------------------------

/// From `applied` (the selection with its artifacts, applied_reads.hpp):
/// the committed activation (`source.record_digest`, `project_path`, Apply
/// number `source.source_generation`) with the Program's values, the
/// Scenario, the Program revision, and the value check of a run's own write
/// (access, then the type and the Program's rules against the Applied
/// `program_frame_facts`, then the value capacity:
/// `_validate_persistent_value`; a captured-frame refusal is
/// `persistent_key_value_invalid` with the frame details). An `applied`
/// without a Program artifact is `persistent_key_program_unavailable`;
/// malformed or stale facts, `persistent_key_activation_unavailable`.
class AppliedProgramValues final : public AppliedValueSource {
 public:
  [[nodiscard]] std::variant<AppliedValues, TypedError> FromApplied(const AppliedProgram &applied) override;
};

// ---------------------------------------------------------------------------
// The run starter.
// ---------------------------------------------------------------------------

struct RunStarterConfig {
  /// The engine's application start (the capture's `program_runner` owner).
  std::string application_start_id;
  /// The stored-values register (null: none; persistent keys are then
  /// refused, as the store refuses them).
  PersistentRegister *stored_values{nullptr};
  /// A known simulation reset latches the Manager's scene between nodes
  /// (runtime.py `scene_latch`: the Manager's liveness socket is set).
  bool scene_latch{false};
};

class ProgramRunStarter final : public RunStarter {
 public:
  explicit ProgramRunStarter(RunStarterConfig config);
  ~ProgramRunStarter() override;
  ProgramRunStarter(const ProgramRunStarter &) = delete;
  ProgramRunStarter &operator=(const ProgramRunStarter &) = delete;

  [[nodiscard]] std::variant<Described, TypedError> Describe(
      RunId run, const StartRunRequest &request, const AppliedProgram &applied,
      const std::map<std::string, std::vector<std::string>, std::less<>> &rule_catalog) override;
  [[nodiscard]] std::optional<TypedError> ReconcileStoredValues(const AppliedProgram &applied) override;
  /// P1 `node_availability` (runtime.py `node_availability`): the Applied
  /// Program compiled, then the per-node join with the owner facts (decided
  /// 2026-11-26): the host ports when the host answered `targets` for the
  /// Applied bundle and graph; `scene_transactions` (the L2 reads answered);
  /// `assistant_requests` when the selection carries an assistant
  /// projection; `simulator_control` by the runner's simulator check.
  [[nodiscard]] std::variant<CanonicalValue, TypedError> NodeAvailability(const AppliedProgram &applied,
                                                                         const KeptFact *targets) override;
  void Admitted(RunId run, const link::TargetsReply &targets, const link::CellAdmissionClaim &claim,
                const link::HostRuntimeCapacities &capacities) override;
  [[nodiscard]] std::variant<RunSetup, TypedError> Build(RunId run, RunOwner &owner,
                                                         RunnerKeyMinter &keys) override;
  [[nodiscard]] std::optional<TypedError> ResetStoredValues(RunId run, const AppliedProgram &applied) override;
  void Release(RunId run) override;
  /// RP-11: the held node's preview over the run's own store, catalog and
  /// binding (node_preview.hpp).
  [[nodiscard]] std::variant<NodePreviewReply, TypedError> PreviewNodeCorrection(
      RunId run, std::uint64_t run_revision, bool held, const NodePreviewRequest &request) override;

  /// The run being started or running (tests).
  struct Captured;
  [[nodiscard]] const Captured *captured(RunId run) const;

 private:
  RunStarterConfig config_;
  std::map<RunId, std::unique_ptr<Captured>> runs_;
  /// The engine's creation order of value sources (S2.2 `source_ordinal`).
  std::uint64_t next_source_{1U};
};

}  // namespace manyforge::program_engine
