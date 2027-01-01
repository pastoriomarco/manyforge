#pragma once

// The run owner of one Program run (slice S2.4; model E11, E12, §2.1
// "Operator and run commands", §2.8; D4 b, D9, D17, D33; OD-395 to OD-397,
// OD-414 (2) O18, OD-420 (D), OD-423; runner-function account R1, R4, R5,
// R10, R11, R17, R21). Runner map: manyforge_behavior/program_run_owner.py
// (B's working tree, merge-s1-obs) and manyforge_program_runner/runtime.py.
//
// What it does, all on the event loop, memory only, never waiting:
// - Run state (B's ProgramRunState): running, intervention_required,
//   halting, halted, stopping, stopped, succeeded, failed (OD-470 (r): the
//   never-entered `finalizing` is gone).
// - Holds: the run's HoldGate from the pushed F3 scope (spec 400 §7.2: a
//   leaf whose effective `operator_stop_policy` is `hold` is held while the
//   host holds it; `continue` keeps running; the root continues) and from
//   the owner's own failure holds (R4). Run::HoldsChanged when either moves.
// - Stop recording (E12, D17): each affected node's Stop outcome is recorded
//   once per attempt and Stop event, from pushed facts only (F3, F4 and the
//   request's result, in their arrival order, ordering R3), with B's
//   classification (stop_outcome.hpp). OD-570 defers attribution until the
//   assessment is decided. The deciding F4 records the outcome once.
//   An interrupt motion is recorded only once its participants'
//   stops ended. The owner sends no request for it.
// - Halt (F3 `program_run_hold.frozen` = `halt`): the tree is halted
//   (Run::SetHalted; OD-423: waits pause with it, the Program clock stands
//   still); Execute after Halt sends `release_halt` at the revision.
// - Program end (`frozen` = `program_end`): the tree is ended (Run::EndTree,
//   D4 b); the run is `stopping`, then `stopped` once the tree ended.
// - Commands from P1 (accepted by the cycle owner, applied here at
//   arrival, OD-470 (aw) B6): Run and Resume by group selection fenced by the hold
//   revision (OD-420 (D): running groups are left undisturbed and succeed; a
//   group still stopping, or one whose held node's assessment is still
//   pending, waits as the visible step `waiting_for_stop_to_settle`, OD-396);
//   Execute after Halt; Retry, Continue, Acknowledge and manual result of a
//   failure hold, against its offer (R11: offer id and revision, no expiry;
//   before a Retry of a motion the O5 attention check); operator answers;
//   manual hand-over; preview (no effect; R12).
// - Failure pause (R4): a failed node whose `recovery_policy` is
//   `pause_for_operator` is held; the tree is dormant and the Program clock
//   stands still; the groups of its `intervention_stop_scope` are stopped
//   with `stop_program_selection`, which also discards their prepared and
//   armed motions at the element as any Stop does (OD-414 (2) O18). Every
//   failure of one turn is its own hold; releasing one ends the dormancy
//   while the others keep their nodes held, and its release leaves out the
//   groups the other holds own (program_run_owner.py
//   `_failure_hold_release`).
// - R21: a motion not started with `simulation_not_playing` is an operator
//   Stop of its groups (`stop_program_selection`), not a failure.
// - The interfaces S2.3 asked for: AfterResultSink (sent at once, one answer),
//   OperatorQuestions, NodeEvidenceSource,
//   HeldTimeSource; every F7 and carried-object-lost fact is written into
//   the store in arrival order (OD-422 (2)).
//
// Nothing here blocks: requests are SendOwnerRequest's memory hand-off and
// their answers come back as events.
//
// OD-470 (m): the reaction does not depend on the tree's size. Every write of
// a node record marks the node (M1: Node(), Mark); the run reports the nodes
// whose tree view changed (M5, Run::ChangedNodes). Changed() re-evaluates
// only what is marked: the shown statuses kept per node (M2), the offers and
// questions of the nodes that have one (M3), the group states when the run
// state, the scope or a held node moved; RecordStops visits the marked nodes,
// and every node that can still record a Stop (M6) after a scope or run-end
// change. Revisions and stamps move exactly as a full re-evaluation would
// move them. The look-ahead is read from a per-leaf table at publication
// (never on the reaction).

#include "manyforge_program_engine/clock.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/history_records.hpp"
#include "manyforge_program_engine/look_ahead.hpp"
#include "manyforge_program_engine/node_actions.hpp"
#include "manyforge_program_engine/operator_command.hpp"
#include "manyforge_program_engine/request_keys.hpp"
#include "manyforge_program_engine/run.hpp"
#include "manyforge_program_engine/stop_outcome.hpp"
#include "manyforge_program_engine/tree.hpp"
#include "manyforge_program_engine/typed_copy.hpp"
#include "manyforge_program_engine/types.hpp"
#include "manyforge_program_engine/value_publication.hpp"
#include "manyforge_program_engine/value_store.hpp"

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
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

class ModelRunContext;

/// The engine's runner fault for a value-publication fault (OD-267, RP-17c;
/// EngineLiveness in production): latched, it fences every command; it is
/// cleared once the loss is confirmed or a newer source supersedes it.
class PublicationFaultLatch {
 public:
  virtual ~PublicationFaultLatch() = default;
  /// The latched fault's reference, or nullopt when another fault is held.
  [[nodiscard]] virtual std::optional<std::string> LatchPublicationFault(const TypedError &fault) = 0;
  virtual bool ClearPublicationFault(std::string_view reference) = 0;
  /// OD-470 (bd): an engine link was lost, a component fault (OD-405),
  /// latched with the link's connection-lost code and never cleared in this
  /// application start. Typed by the link (S2b D5: no code text to refuse).
  virtual void LatchLinkFault(LinkId link, const TypedError &fault) {
    static_cast<void>(link);
    static_cast<void>(fault);
  }
  /// The engine's internal error (EngineLiveness::LatchInternalError, the
  /// component fault an exception escaping a turn latches): latched once,
  /// never cleared in this application start. OD-638: a defect the run
  /// owner detects itself is latched the same way.
  virtual void LatchInternalError(const TypedError &fault) { static_cast<void>(fault); }
};

enum class RunState : std::uint8_t {
  kRunning,
  kInterventionRequired,
  kHalting,
  kHalted,
  kStopping,
  kStopped,
  kSucceeded,
  kFailed,
};
[[nodiscard]] std::string_view RunStateName(RunState state) noexcept;
[[nodiscard]] bool RunStateTerminal(RunState state) noexcept;

/// The visible step of a command that waits for its Stop to settle (OD-396).
inline constexpr std::string_view kWaitingForStopToSettle = "waiting_for_stop_to_settle";

/// spec 400 §7.2 `operator_stop_policy`, resolved (R5: `inherit` is resolved
/// from the parent by S2.7; leaves hold, the root continues).
enum class StopPolicy : std::uint8_t { kHold, kContinue };
/// The node's `recovery_policy` (R4).
enum class RecoveryPolicy : std::uint8_t { kFail, kPauseForOperator };

/// What the owner needs of one captured leaf (S2.7 fills it).
struct OwnedLeaf {
  std::string node_id;
  /// The catalog entry's `execution.owner_api` (failure_details.py `failure_origin`).
  std::string owner_api;
  /// The motion groups the node belongs to (its selection).
  std::vector<std::string> groups;
  StopPolicy stop_policy{StopPolicy::kHold};
  /// The nearest self-or-ancestor whose effective policy is `hold`.
  std::string hold_scope;
  RecoveryPolicy recovery_policy{RecoveryPolicy::kFail};
  /// The groups a failure pause of this node stops (R4, O18): `all`, or
  /// with `own_groups` the node's own `groups` (captured_program.cpp
  /// FillOwnerSetup); equal to `groups`, its release is its own groups
  /// (program_run_owner.py `_failure_hold_release`).
  std::vector<std::string> intervention_stop_scope;
  /// Motion-producing: a Retry first makes the O5 attention check.
  bool motion{false};
  /// An interrupt motion: recorded once its participants' stops ended.
  bool interrupt_motion{false};
  /// OD-511: its interrupt condition's distinct signals and Program keys
  /// (captured_program.cpp; none without one): its rows' rule bound
  /// (RunOwner::RowBoundOf).
  std::size_t rule_signals{0U};
  std::vector<std::string> rule_keys;
  /// The node authors Mock input rows (`mock_simulation`): its request
  /// carries the Mock script, the run's first Mock START (runtime.py).
  bool mock_script{false};
  /// A value write's written key (`logic.set_value` `key`,
  /// `geometry.offset_pose` `output_key`, etc.); used by manual_result output.
  std::string written_key;
};

struct CapturedProgram;

struct RunOwnerSetup {
  RunId program_run_id{};
  /// The run status's `capture` (`manyforge.program_run_capture.v3`,
  /// manyforge_behavior ProgramRunCapture.to_dict: the run's captured
  /// identities, node policies and owner identities): RunStarter::Describe
  /// fills it; the status carries it unchanged (S2.7).
  CanonicalValue::Object capture;
  /// Node instance ids in capture order: F3's node indices name them.
  std::vector<std::string> node_ids;
  std::map<std::string, OwnedLeaf, std::less<>> leaves;
  /// Group id -> its nodes (the Program's motion groups).
  std::map<std::string, std::vector<std::string>, std::less<>> groups;
  /// The run's store (S2.2), for operator edits and the mirrored inputs.
  ValueStore *store{nullptr};
  /// The grasp-lost key of each carrier target (`<component>/<command
  /// target>` -> the writable bool key of the attach's `on_grasp_lost`
  /// `set_key`, D38; S2.7 fills it from the captured Program).
  std::map<std::string, std::string, std::less<>> grasp_lost_keys;
  /// The robots whose active TCP the Program declares a key for: their F7
  /// `active_tcp` subjects are watched (engine-wide facts).
  std::vector<std::string> active_tcp_components;
  /// runtime.py `_active_tcp_targets`: each robot's command targets that the
  /// Binding gives `robot_tcps`; a robot's F7 is written under each of them.
  std::map<std::string, std::vector<std::string>, std::less<>> active_tcp_roles;
  /// The Mock lane: a Halt pauses the Mock (`set_mock_io_run_paused`, R20).
  bool mock_lane{false};
  /// Where each finished attempt is recorded for History (S2.5, P4); set by
  /// the cycle owner, null in tests that do not look at History.
  HistoryRecorder *history{nullptr};
  /// The runner fault a publication fault latches (S2.5); set by the cycle
  /// owner, null in tests.
  PublicationFaultLatch *fault_latch{nullptr};
  /// S2.6: the model receiver's context of this run's capture
  /// (ModelRunContext::FromAppliedSelection), kept by the cycle owner for the
  /// run; the starter's Build sets it as `NodeActionServices::model` from
  /// `RunOwner::model_context()`. Null: the run has no model context.
  const ModelRunContext *model_context{nullptr};
  /// The offers' and questions' fences (runtime_controls.py
  /// `recovery_offer`, `operator_question_offer`), set by the cycle owner:
  /// the run's cycle generation (0: the run number, K-6), and the run-start
  /// recovery fences `{program_generation, deployment_generation,
  /// scene_admission_epoch, pose_source_apply_generation}` (runtime.py
  /// `_run_recovery_fences`; empty: all 0, the runner's "none").
  std::uint64_t cycle_generation{0U};
  /// The run's Program-cycle claim generation (the cycle owner's claim):
  /// the scene nodes' admission evidence (runtime.py
  /// `_program_node_admission_evidence`). 0: no claim.
  std::uint64_t claim_generation{0U};
  struct RecoveryFences {
    std::uint64_t program_generation{0U};
    std::uint64_t deployment_generation{0U};
    std::uint64_t scene_admission_epoch{0U};
    std::uint64_t pose_source_apply_generation{0U};
  };
  RecoveryFences recovery_fences;
  /// The Applied binding's `target_bindings` (the groups' runtime-scale
  /// selectors and Kernel resources, program_run_owner.py
  /// `_runtime_scale_selector_for_group`, `_selection_resource_ids`).
  /// Read in place from the cycle owner's kept Applied binding
  /// (AppliedProgram::binding(), kept until the next run start; null: none).
  const flatbuffers::Vector<flatbuffers::Offset<link::ProgramTargetBinding>> *target_bindings{nullptr};
  /// Each node's effectful targets `(component_id, command_target_id)`
  /// (program_runtime.py `_effectful_targets`): the groups' Kernel resources
  /// (`_selection_resource_ids`).
  std::map<std::string, std::vector<std::pair<std::string, std::string>>, std::less<>> effect_targets;
  /// The engine's monotonic clock (an offer's `generated_at_ns`); null: 0.
  const MonotonicClock *clock{nullptr};
  /// Optional warning log (runtime.py:4284-4309 grasp-lost write failures).
  LogSink *log{nullptr};
  /// The wall clock (`node_running_since_utc_ns`); null: none is shown.
  std::function<std::int64_t()> utc;
  /// S2.7: the captured Program compiled for this run (captured_program.hpp):
  /// each node's effective timing, robot and dependencies, for the
  /// look-ahead walk. Set by the starter's Describe.
  std::shared_ptr<const CapturedProgram> program;
};

/// One operator command for the run, accepted by the cycle owner (P1).
struct RunCommand {
  /// The cycle owner's row of the command (its steps and its end).
  std::uint64_t row{};
  /// F5: the run owner dispatches on this tag (RunCommandKindName for texts).
  RunCommandKind kind{RunCommandKind::kResumeMotion};
  /// Its members, typed (OD-470 (bj) 130).
  RunRequest request;
};

/// Where a command's steps and end go (the cycle owner's rows, OD-214).
class CommandProgress {
 public:
  virtual ~CommandProgress() = default;
  virtual void OnStep(std::uint64_t row, std::string_view step) = 0;
  /// The command ended: accepted and done, or refused with its typed code.
  virtual void OnEnded(std::uint64_t row, std::optional<TypedError> refusal) = 0;
};

/// The owner's requests (EventLoop::SendOwnerRequest in production).
class OwnerRequests {
 public:
  virtual ~OwnerRequests() = default;
  /// `request` is encoded before Send returns (its views are the caller's).
  [[nodiscard]] virtual std::variant<RequestRef, TypedError> Send(RunId run, const OutgoingRequest &request,
                                                                  OwnerAnswerSink &sink) = 0;
};

/// EventLoop's owner requests.
class LoopOwnerRequests final : public OwnerRequests {
 public:
  explicit LoopOwnerRequests(EventLoop &loop) : loop_(loop) {}
  std::variant<RequestRef, TypedError> Send(RunId run, const OutgoingRequest &request,
                                            OwnerAnswerSink &sink) override {
    // Run 0: work outside a run (the envelope's null `program_run_id`).
    return loop_.SendOwnerRequest(run == 0U ? std::nullopt : std::optional<RunId>(run), request, sink);
  }

 private:
  EventLoop &loop_;
};

/// The run's state as the owner changes it (the cycle owner publishes it).
class RunStateSink {
 public:
  virtual ~RunStateSink() = default;
  /// Something visible changed (status published at once, then at most
  /// every 50 ms, NM-7).
  virtual void OnRunChanged(RunId run) = 0;
  /// The run reached a terminal state and its tree has ended.
  virtual void OnRunEnded(RunId run, RunState state) = 0;
  /// An accepted failure-hold release (Continue, Retry, manual result, or a
  /// branch's end): the cycle advances its execution-control revision once
  /// (runtime.py; S2.8). `command_row`: the operator command whose effect
  /// released the hold of `node`'s `attempt`, none for a branch's end
  /// (OD-445); the cycle publishes that command's key (OD-457).
  virtual void OnFailureHoldReleased(RunId run, const std::string &node, std::uint64_t attempt,
                                     std::optional<std::uint64_t> command_row) {
    static_cast<void>(run);
    static_cast<void>(node);
    static_cast<void>(attempt);
    static_cast<void>(command_row);
  }
};

/// One recorded Stop outcome (the intervention registry row of base).
struct RecordedStop {
  std::string node_instance_id;
  std::uint64_t node_attempt_id{};
  std::optional<std::int64_t> stop_event_id;
  StopOutcome outcome;
};

/// A recovery offer (R11): one per held node, identity and revision, no
/// expiry; freshness is checked at the press. `wire` is the offer exactly as
/// the runner published it (`manyforge.cycle_recovery_offer.v7`,
/// runtime_controls.py `recovery_offer`): `offer_id` is the digest of its
/// semantic material, `offer_revision` moves when that material changes.
struct RecoveryOffer {
  std::string offer_id;
  std::uint64_t offer_revision{};
  CanonicalValue::Object wire;
  std::string node_instance_id;
  std::uint64_t node_attempt_id{};
  /// `failure` (R4) or `operator_stop` (E12).
  std::string kind;
  /// `action_required`, or `waiting` while the Stop's cleanup is pending.
  std::string status;
  std::string reason_code;
  /// The held failure's reason (or the Stop's cause's), none when neither
  /// names one: the offer's typed reason where the old free text was.
  std::optional<ErrorReason> reason;
  /// The owner's assessment the offer was judged with (the node's latest F4
  /// row's, else the one the Stop was recorded with); a view into the
  /// owner's node record, valid until its next fact or command.
  const link::RecoveryAssessment *assessment{nullptr};
  /// The owner's acknowledgement of a non-moving recovery (production_ports.py
  /// `acknowledged_non_moving`, kept beside the assessment).
  bool acknowledged_non_moving{false};
  /// The enabled action ids of `wire` (its `actions[].action_id`).
  std::vector<std::string> actions;
};

/// program_runtime.py `operation_failure` with v2_owner.py
/// `_note_operation_failure` (P2OperationFailure): the held operation's own
/// failure facts, refilled in place at failure time into storage reserved at
/// run open (Reserve; C2).
struct OperationFailureRow {
  std::uint64_t node_attempt_id{};
  std::optional<std::uint64_t> operation_id;
  std::uint64_t operation_revision{};
  /// Distinct, sorted.
  std::vector<std::string> resource_ids;
  /// The operation's typed failure (C18): its terminal cause whole, else
  /// the state's own code (`operation_<state>`); reserved at run open
  /// (RunOwner::ReserveRows) and refilled in place (SetCopy, SetMade).
  TypedError failure;
  std::vector<TerminalFact> terminal_facts;
  link::RecoveryClass recovery_class{};
  std::uint64_t operator_facing_run_revision{};
  bool present{false};
  void Reserve();
};

/// The owner recovery row of a node's own request row: the target's
/// `apply_operation_recovery` for a request that opens an operation (a submit or a
/// gripper command), NONE for any other request.
[[nodiscard]] link::L1Request RecoveryRowOf(link::L1Request request) noexcept;

class RunOwner final : public RunObserver,
                       public HoldGate,
                       public HeldTimeSource,
                       public AfterResultSink,
                       public OperatorQuestions,
                       public WaitObservations,
                       public NodeEvidenceSource,
                       public OwnerAnswerSink,
                       public OwnerFrameSender,
                       public OperationRowStore,
                       public PublicationFaultSink {
 public:
  /// `keys`: the engine's minter (the cycle owner's), for the recovery
  /// keys (OD-495 (13)).
  RunOwner(RunOwnerSetup setup, OwnerRequests &requests, RunnerKeyMinter &keys, CommandProgress &progress,
           RunStateSink &state_sink);
  ~RunOwner() override;
  RunOwner(const RunOwner &) = delete;
  RunOwner &operator=(const RunOwner &) = delete;

  /// After EventLoop::OpenRun: the run this owner controls.
  void Attach(Run &run);
  /// Whether its run was opened in the loop: a start that failed at Build or
  /// OpenRun leaves an owner with no run, whose end no tree reports.
  [[nodiscard]] bool attached() const noexcept { return run_ != nullptr; }
  /// F6 `rule_state` of one rule (interrupt_state_mirror.py): its `state`
  /// is written to `interrupt_state.<rule>` when the Program declares it;
  /// null, or a state the mirror does not know (`unknown`, uninstalled),
  /// makes the key unavailable, never `clear`. The cycle owner seeds a new
  /// run with the latest kept fact (`latest`: RuleStateValue, null when
  /// none); later ones arrive as the run's facts.
  void OnRuleState(std::string_view rule_id, const KeptFact *latest);
  /// The run's F3 as pushed during its start, before the run opened (the
  /// cycle owner kept it, RunScopeValue): the scope it starts from.
  void StartFromScope(const KeptFact &value);
  /// runtime.py `_run_end_with_cell_fault`: a run that did not complete while
  /// the cell was latched ends `cell_fault`, naming the latch's first cause.
  void EndedByCellFault(std::string component_id) { cell_fault_component_ = std::move(component_id); }
  /// active_tcp_mirror.py: a run's store starts from each robot's current
  /// Active TCP (F7, engine-wide, pushed before the run existed).
  /// `latest`: the kept F7 value of a subject (null when none).
  void StartFromActiveTcp(const std::function<const KeptFact *(const FactKey &)> &latest);
  /// The same for the I/O devices' `io_anomaly.<component_id>.*` keys the
  /// Program declares (F7 `io_anomaly`, engine-wide).
  void StartFromIoAnomaly(const std::function<const KeptFact *(const FactKey &)> &latest);
  /// The run's store when it is opened after the owner (the starter opens it
  /// with this owner as its OwnerFrameSender, S2.2).
  void AttachStore(ValueStore &store) {
    setup_.store = &store;
    groups_dirty_ = true;  // the group states are published into it
  }
  [[nodiscard]] RunId id() const noexcept { return setup_.program_run_id; }
  /// The run's store (null until attached), for the published values view.
  [[nodiscard]] const ValueStore *store() const noexcept { return setup_.store; }
  /// The run once attached (null before): where the store's met watches go
  /// (Run::DeliverLocal, the starter's RunEventSink, S2.7).
  [[nodiscard]] Run *run() const noexcept { return run_; }
  /// For the starter's NodeActionServices::model (S2.6).
  [[nodiscard]] const ModelRunContext *model_context() const noexcept {
    return setup_.model_context;
  }

  // --- Commands (accepted by the cycle owner; applied at arrival, B6). ---

  void Post(RunCommand command);
  /// A Program Stop of the run itself (the owner's Forced Program End, a
  /// publication fault, a component fault): the tree ends (D4 b).
  void EndRun(std::optional<TypedError> reason);
  /// A Reset of this run settles (runtime_controls.py `mark_reset`): one
  /// `program_runtime_controls_reset` audit event, not again while it is
  /// the last.
  void MarkReset(const std::string &request_key, const CanonicalValue &source_label);

  // --- Reads (status, R17). ---

  [[nodiscard]] RunState state() const noexcept { return state_; }
  [[nodiscard]] std::uint64_t revision() const noexcept { return revision_; }
  [[nodiscard]] const StopScope &scope() const noexcept { return scope_; }
  /// The node's recorded Stop hold (for intervention or before admission,
  /// E12), nullptr while it holds none.
  [[nodiscard]] const RecordedStop *HoldOf(std::string_view node_instance_id) const;
  [[nodiscard]] std::vector<RecoveryOffer> Offers() const;
  /// Per node: idle, running, held, waiting, succeeded, failed, stopped;
  /// a composite (the root included) its own: idle, running, succeeded,
  /// failed (CompositeStatus). A full evaluation, for reads outside the
  /// reaction (tests); the status shows run status v6's names.
  [[nodiscard]] std::map<std::string, std::string, std::less<>> NodeStatuses() const;
  /// The groups' selection state: running, ready, held, mixed, stopping,
  /// faulted, unavailable (B `_selection_group_state`), with the release
  /// reason.
  struct GroupState {
    std::string state;
    std::optional<std::string> reason;
  };
  [[nodiscard]] std::map<std::string, GroupState, std::less<>> Groups() const;
  [[nodiscard]] std::vector<CanonicalValue::Object> OpenQuestions() const;
  [[nodiscard]] const std::optional<TypedError> &reason() const noexcept { return reason_; }
  /// The first value publication fault after a Stop already ended the run
  /// (the run ends `stopped`, its first cause); null otherwise. Kept on as
  /// the run's terminal state: only a fault before the run's History end is
  /// written (RecordRunFinished, once) is in that end.
  [[nodiscard]] const std::optional<TypedError> &fault_after_end() const noexcept { return fault_after_end_; }
  /// The run status v9 object (contract §6). The look-ahead walk publishes
  /// its cursor here, beside the ready preparations.
  [[nodiscard]] CanonicalValue::Object StatusObject() const;
  /// The frame's `runtime_controls`
  /// (`manyforge.program_runtime_control_projection.v11`, runtime.py
  /// `_runtime_controls_projection`): the groups, offers and questions.
  /// `cycle_running`: offers and questions exist only while the run's cycle
  /// runs (runtime.py `_offer_cycle_current`).
  [[nodiscard]] CanonicalValue::Object RuntimeControlsObject(bool cycle_running = true) const;
  /// The open operator questions as `manyforge.program_operator_question.v1`
  /// offers (runtime_controls.py `operator_question_offer`).
  [[nodiscard]] std::vector<CanonicalValue::Object> QuestionOffers() const;
  /// OD-511: reserves each motion or gripper node's operation rows from the
  /// run's capacities and its own bound (RowBoundOf), and the run's
  /// admission copies, one set per distinct bound (run open, S2.7 Build;
  /// allocates). Nothing is reserved per attempt.
  void ReserveRows(const link::catalog::RuntimeCapacities &capacities);
  /// OD-651: the run's `armed_items` capacity, the largest ArmedBound over
  /// its motions: no arm the run makes carries more confirm items, effects,
  /// `sent` or `confirmed` rows.
  [[nodiscard]] std::size_t ArmedItems() const;
  // --- OperationRowStore (OD-513 (14)). ---
  [[nodiscard]] RequestRows *RequestRowsOf(std::string_view node_instance_id) override;
  [[nodiscard]] JudgedRows &JudgedRowsOf(std::size_t branch) override { return judged_[branch]; }
  void ReserveJudged(const std::size_t branches) override { judged_.resize(branches); }
  /// The node's operation, its interrupt rule (its leaf's `rule_signals`,
  /// `rule_keys`; a key not declared non-text counts as text) and its arm
  /// (ArmedBound).
  [[nodiscard]] operation_rows::RowBound RowBoundOf(std::string_view node_instance_id) const override;
  // --- RunObserver. ---
  /// OD-510 (2): a node's result, F4 row or publication result past the
  /// run's declared capacities breaks the link's rule (the broken rule); an
  /// admitted row is kept from its admission copy (OnFrame).
  [[nodiscard]] std::optional<LinkBreach> Admit(const LinkFrame &frame) override;
  void OnEvent(const RunEvent &event) override;
  /// Sends the round's one failure-pause Stop (PauseStop).
  void OnTickEnd() override;
  void OnParallelBranch(NodeIndex root, bool entered) override;
  void OnLeafEntered(const NodeAttempt &attempt) override;
  void OnLeafWaiting(const NodeAttempt &attempt) override;
  void OnLeafHistoryFacts(const NodeAttempt &attempt, const LeafHistoryFacts &facts) override;
  [[nodiscard]] CommittedMotion *CommittedMotionFor(std::string_view node) override;
  [[nodiscard]] std::optional<std::uint32_t> CommittedSuccessor(const NodeAttempt &attempt) const override;
  void CommittedMotionEntered(const NodeAttempt &attempt) override;
  [[nodiscard]] const NodeAttempt *CommittedGapAttempt(std::string_view node) const override;
  [[nodiscard]] bool CommittedGapFails(const NodeAttempt &attempt) const override;
  void CommittedGapDisagrees(const NodeAttempt &attempt) override;
  void CommittedGapDisagreementPassed() override;
  [[nodiscard]] const NodeAttempt *AheadAttempt(std::string_view node) const override;
  [[nodiscard]] bool AllowMotionBlend(const NodeAttempt &attempt) const override;
  void SetPreparationFactory(NodeActionFactory &factory) noexcept { preparation_factory_ = &factory; }
  [[nodiscard]] std::optional<std::uint64_t> ConsumeMotionPreparation(
      const NodeAttempt &attempt, const TargetBinding &target,
      const intent::MotionPayload &payload, bool allow_consume) override;
  void OnRequestSent(const NodeAttempt &attempt, RequestRef request, const OutgoingRequest &sent) override;
  void OnAutomaticRetry(const NodeAttempt &attempt, const NodeFailure &failure,
                        std::uint64_t number, std::uint64_t limit, const link::RejectedPose *pose = nullptr) override;
  void OnLeafFinished(const NodeAttempt &attempt, LeafEnd end, bool ended_by_parent,
                      const NodeFailure *failure, AttemptInputs *inputs = nullptr) override;
  [[nodiscard]] bool TakeTriggerFailure(const NodeAttempt &attempt) override;
  /// OD-442, OD-445: a failure hold whose branch the tree ended (its parent
  /// decided without it): its offer and its operation-failure row end; unless
  /// the run is ending, the hold is resolved as Continue resolves it (its
  /// failed operation closed, then only its own groups released).
  void OnHeldResultEnded(const NodeSpec &node) override;
  void OnTreeFinished(TreeEnd end) override;

  // --- HoldGate. ---
  [[nodiscard]] bool Held(const NodeSpec &node) const override;
  /// Only a failure hold keeps its node's own result (R4): a completion
  /// under an operator Stop's hold is carried up (test_nodes.py
  /// `held_repeat_consumes_each_completed_action_only_once`; S2.8).
  [[nodiscard]] bool HoldsResult(const NodeSpec &node) const override;
  [[nodiscard]] bool NotStartedWaits(const NodeSpec &node) const override;

  // --- HeldTimeSource. ---
  [[nodiscard]] Nanoseconds HeldNanoseconds(std::string_view hold_scope) const override;

  // --- AfterResultSink. ---
  void AfterResult(const NodeAttempt &attempt, LinkId link, OutgoingRequest request) override;

  // --- OperatorQuestions. ---
  void Open(const NodeAttempt &attempt, CanonicalValue::Object question) override;
  void Close(const NodeAttempt &attempt) override;

  // --- WaitObservations (the status's `node_wait_values`). ---
  void Observed(const NodeAttempt &attempt, WaitObservation observation) override;

  // --- NodeEvidenceSource. ---
  [[nodiscard]] std::optional<CanonicalValue::Object> ProgramNodeEvidence(
      const NodeAttempt &attempt, std::string_view owner_api) const override;

  // --- OwnerAnswerSink. ---
  void OnAnswer(RequestRef request, const LinkFrame &frame) override;
  void OnLinkLost(RequestRef request, const LinkLost &lost) override;

  // --- OwnerFrameSender (S2.2: the store's and the nodes' publication
  // frames, sent on L1 as owner requests; each answer goes back to the
  // publisher). ---
  void SendFrame(const ValuePublisher &publisher, PublicationFrame frame) override;

  // --- PublicationFaultSink (R15: a real publication failure stays a fault
  // and stops the run). ---
  void OnPublicationFault(const ValuePublisher &publisher, const TypedError &fault) override;
  void OnLossSettled(const ValuePublisher &publisher, bool confirmed) override;

 private:
  /// P2's encoder (status_stream.cpp, OD-470 (w)) reads the run's own state.
  friend class StatusView;
  struct NodeRecord {
    /// OD-470 (m): the node's place in instance-id order (nodes_), fixed at
    /// construction and kept across attempts.
    std::uint32_t slot{};
    std::uint64_t attempt{};
    bool active{false};
    RequestPhase phase{RequestPhase::kNone};
    std::optional<RequestRef> request;
    /// Bit i: the late failure of this request's trigger i arrived while its
    /// motion ran, so none follows its result.
    std::uint8_t late_triggers{0U};
    /// Automatic resubmits are one attempt. A trigger fires at most once
    /// across all its submits; later results cannot erase an earlier fire.
    std::array<TriggerRecord, kMaxAttemptTriggers> triggers{};
    std::size_t trigger_count{};
    /// First F16 received before this attempt's tree verdict.
    std::optional<NodeFailure> trigger_failure{};
    /// The node's own request's row: its link (high byte) and type.
    std::uint16_t request_row{};
    /// Its L1 row (NONE for another link's).
    link::L1Request request_type{link::L1Request::NONE};
    std::optional<double> blend_zone_m;
    /// OD-671: the motion asks its successor's goal to be resolved again
    /// just before the blend is sent.
    bool blend_recheck_goal{false};
    bool blend_blocked_by_publication{false};
    /// The node asks for a blend but its look-ahead found no motion of the
    /// same robot to blend into (`look_ahead_stopped`): where it stopped
    /// (A itself when A's own end is its result); empty when it asks none.
    std::optional<std::string> blend_look_ahead_stop;
    bool blend_arm_sent{false};
    bool blend_stopped{false};
    /// OD-652: this request's blend result is recorded (a join or a miss):
    /// A's exact end adds no second record.
    bool blend_reported{false};
    /// Why the run owner withdrew B's preparation or arm after this request
    /// (a scene or B's resolved motion changed): the host answers a withdrawn
    /// arm with neither a commit nor a miss, so the run owner records it (at
    /// A's exact end, or at the arm's answer when that comes later).
    std::optional<link::P2BlendReasonCode> blend_withdrawn;
    /// With `preparation_failed`: why B could not be planned.
    TypedError blend_preparation_error;
    /// The node instance B whose motion joined this request's blend: its
    /// attempt record's `blend_joined_into`.
    std::optional<std::string> blend_joined_into;
    /// The element the node's own request went to (its robot): an owner
    /// recovery of its operation is addressed there (`has_element`).
    bool has_element{false};
    std::optional<std::string> component_id;
    std::optional<std::string> command_target_id;
    /// OD-513 (14): the node's request rows (latest F4 row, its result, the
    /// recorded hold's row), the run's store reserved at run open for a
    /// motion or gripper node (ReserveRows); its leaf reads them too.
    RequestRows rows;
    /// OD-510 (2): its admission copies (admitted_rows_), reserved as `rows`.
    std::uint32_t admission{};
    /// The owner's resulting assessment of an accepted recovery (production_ports.py
    /// `refresh_owner_assessment`: an ApplyOperationRecoveryReply's
    /// RecoveryActionResult, `owner_result`), until the next F4 row; with
    /// `acknowledged_non_moving`.
    KeptFact owner_result;
    bool acknowledged_non_moving{false};
    /// An accepted close or replan retired the row's operation (its
    /// `resident` then reads false), until the next F4 row.
    bool retired{false};
    /// Whether any F4 assessment for this attempt reported `observed_state_available == true`.
    bool had_observed_state{false};
    /// The current successful I/O write's details (OD-578 (6)).
    std::uint8_t io_write_details{0U};
    /// The running failure's bounded details (R4 failure hold), filled at
    /// failure time.
    /// The Stop events already recorded for this attempt (E12: once).
    std::set<std::int64_t> recorded_events;
    bool recorded_without_event{false};
    /// A recorded hold for intervention or before admission.
    std::optional<RecordedStop> hold;
    /// A failure hold (R4).
    std::optional<NodeFailure> failure_hold;
    std::uint64_t offer_id{};
    std::uint64_t offer_revision{};
    std::string status{"idle"};
    std::optional<CanonicalValue::Object> question;
    /// A FAIL was recorded for this attempt: it is not held (it fails).
    bool fail_recorded{false};
    /// The node's own leaf sent `cancel` (D4: ended by its parent or the
    /// tree): its Stop is the cancel's, only its result is recorded.
    bool cancelled{false};
    /// The History record of an attempt that ended interrupted while a Stop
    /// held it: written once, when the hold ends, as the runner closed it
    /// (program_runtime.py `_NodeAttemptHistory`): `stopped` at the node's
    /// next attempt (`begin`), `interrupted` with `program_node_interrupted`
    /// at the run's end (`close_finished`). Stamped when it is written, as
    /// the runner's `_close` (its attempt runs through the hold; S2.8 step 1).
    /// A Start held before admission is kept here too, with its cause:
    /// `not_started` at the node's next attempt or the run's end (OD-440).
    struct HeldAttempt {
      NodeAttempt attempt;
      std::optional<NodeFailure> not_started;
    };
    std::optional<HeldAttempt> held_attempt;
    std::shared_ptr<const AttemptInputs> resolved_inputs;
    /// OD-673: the attempt was left waiting (OnLeafWaiting), or is a
    /// committed gap's node; false: it completes in the step it started.
    bool waited{false};
    /// OD-673: its own action's History facts (OnLeafHistoryFacts).
    LeafHistoryFacts history_facts;
    /// OD-673: a Halt was raised, or a Stop's hold of its hold scope began,
    /// while the attempt was active (set when it begins, however short).
    bool paused{false};
  };
  /// An owner request as plain values (ruling 10: its typed input views are
  /// built when it is sent, SendRequest).
  struct OwnerRequest {
    enum class Kind : std::uint8_t {
      kNone,
      kStartSelection,
      kReleaseSelection,
      kStopSelection,
      kReleaseHalt,
      kMockPause,
      kAttention,
      kOperationRecovery,
      kOperationClose,
      kStopRun,
    } kind{Kind::kNone};
    /// Selections: the group ids; a Mock pause: the held node ids.
    std::vector<std::string> ids;
    std::string request_key;
    /// A release's `node_instance_id`, a Stop's `stopped_by_node_instance_id`,
    /// an attention check's node.
    std::optional<std::string> node;
    std::uint64_t expected_hold_revision{};
    // kMockPause.
    bool paused{false};
    std::uint64_t run_revision{};
    // kOperationRecovery, kOperationClose.
    link::L1Request row{link::L1Request::NONE};
    std::optional<std::string> component_id;
    std::optional<std::string> command_target_id;
    std::uint64_t operation_id{};
    std::uint64_t expected_operation_revision{};
    link::RecoveryAction action{};  // kOperationRecovery
    /// A close names it only for an operation that requires intervention.
    std::optional<std::uint64_t> expected_assessment_revision;
    std::uint64_t expected_control_command_epoch{};
    std::uint64_t expected_execution_id{};
    std::string reason;
    std::optional<bool> fresh_motion_attempt;
  };
  /// One owner request in flight, with what it is for.
  struct Pending {
    enum class For : std::uint8_t {
      kRelease,
      kStart,
      kReleaseHalt,
      kStopGroups,
      kAttention,
      kAfterResult,
      /// A value publication frame (S2.2).
      kFrame,
      /// O5 before a Resume's release (contract §3.2).
      kResumeAttention,
      /// An offer's owner action on the held operation
      /// (`apply_operation_recovery`, runtime.py `apply_owner_recovery`).
      kOwnerRecovery,
      /// A Resume's cleanup of one stopped item (`replan_from_stopped_state`,
      /// program_run_owner.py `_recover_stopped_item`) before its release.
      kSelectionRecovery,
      /// Continue's close of the held operation; the hold's release follows
      /// its acceptance (program_run_owner.py `_release_failure_hold`).
      kContinueClose,
      kContinueRelease,
      /// A manual handover's Kernel proof (`read_manual_handover`, runtime.py
      /// `prepare_manual_handover` 6511-6568).
      kHandoverRead,
    } kind{For::kAfterResult};
    /// kOwnerRecovery: the action and the offer it came from.
    std::string action;
    std::string offer_id;
    std::optional<PublicationFrame> frame;
    /// The node's request whose route the bookkeeping keeps (C: F4 after a
    /// submit's result); released when the bookkeeping ends.
    std::optional<RequestRef> keeps_route;
    std::optional<std::uint64_t> row;
    std::string node;
    std::uint64_t attempt{};
    OwnerRequest request;
    /// kOwnerRecovery: the hold revision when the recovery was sent; a newer
    /// Stop meanwhile wins and nothing is released (program_run_owner.py
    /// `_release_failure_hold`: the release is fenced on the captured
    /// revision).
    std::optional<std::uint64_t> hold_revision;
    std::vector<OwnerRequest> continue_releases;
  };
  /// A Resume waiting for its O5 attention checks before its release.
  struct ResumeAfterAttention {
    std::size_t outstanding{0U};
    Pending release;
    /// The stopped items' recoveries, sent after the attention checks.
    std::vector<Pending> recoveries;
    /// A manual handover's cleanup: the recoveries only, never a release
    /// (program_run_owner.py `prepare_manual_handover`).
    bool handover{false};
    std::size_t total{0U};
  };
  /// program_run_owner.py `_recover_motion_selection`: the stopped items'
  /// recoveries, then the selection's release.
  void RecoverThenRelease(std::uint64_t row, std::vector<Pending> recoveries, Pending release);
  struct WaitingCommand {
    RunCommand command;
    std::optional<std::uint64_t> hold_revision;
  };

  void Apply(RunCommand command);
  void ApplySelection(RunCommand command);
  /// One held node's recovery before a release or a manual handover.
  struct NodeRecovery {
    std::optional<Pending> recovery;
    /// The code that blocks the node, empty when it does not block.
    std::string blocked;
  };
  /// Mints the recovery's key (OD-495 (13)).
  [[nodiscard]] NodeRecovery RecoveryFor(const std::string &node, std::uint64_t row,
                                         const std::string &reason_text) const;
  void ApplyResumeHalt(const RunCommand &command);
  void ApplyManualHandover(const RunCommand &command);
  void HandoverProof(std::uint64_t row, const link::ReadManualHandoverReply *answer,
                     std::optional<TypedError> refusal);
  /// A manual handover between its proof read and its end: the request's
  /// held context, its key and reason.
  struct Handover {
    intent::ManualProgramHandoverContext context;
    std::string request_key;
    std::string reason;
  };
  std::map<std::uint64_t, Handover> handovers_;
  /// `apply_recovery_action` {offer_id, offer_revision, action_id, reason?}
  /// (CycleRecoveryActionRequest): a question's offer (the option id is the
  /// action) or a hold's offer, checked against the current one.
  void ApplyRecoveryAction(const RunCommand &command);
  /// `stage_manual_result` {node_instance_id, node_attempt_id, outcome,
  /// output} (ManualResultStageRequest), against the focused hold.
  void ApplyManualResult(const RunCommand &command);
  /// The node's held operation failure row (`operation_failures`), when
  /// its Kernel facts are complete.
  /// (present only then).
  void FillOperationFailureRow(const NodeRecord &record, OperationFailureRow &row) const;
  void OwnerRecoveryAnswered(const Pending &pending, const link::ApplyOperationRecoveryReply *reply,
                             std::string_view message, std::optional<TypedError> refusal);
  void ApplyAnswer(std::uint64_t row, const RecoveryActionRequest &request, const CanonicalValue::Object &question,
                   const std::string &option);
  /// One runtime-control audit event (runtime_controls.py `_event`), typed:
  /// the revision moves, the ring keeps 256, History gets it as a run event.
  void Audit(AuditEvent::Facts facts);
  /// Spec 260: `program_node_mock_simulation`, one per acknowledged Mock
  /// START (`start`: the host's answer), with its applied and inactive rows.
  void RecordMockStart(const std::string &node, const NodeRecord &record,
                       const link::StartMockIoNodeSimulationReply &start);
  /// An explicit failure Retry released its hold: counted, audited.
  void NoteRetry(std::uint64_t row, const std::string &node);
  /// The captured recovery policy of a node (the capture's node policy, the
  /// canonical default otherwise).
  [[nodiscard]] CanonicalValue::Object RecoveryPolicyOf(const std::string &node) const;
  [[nodiscard]] bool RetryPermitted(const std::string &node) const;
  /// The offer of one held node, or nullopt (runtime_controls.py
  /// `recovery_offer`; memoized per node by its semantic material).
  [[nodiscard]] std::optional<RecoveryOffer> OfferOf(const std::string &node,
                                                     const NodeRecord &record) const;
  /// The node's memo entry (its semantic material, its offer) and its one
  /// revision counter (RefreshOffers).
  using OfferMemo = std::pair<CanonicalValue::Object, CanonicalValue::Object>;
  /// `refresh` set (RefreshOffers): the memo entry moved to the current
  /// semantic material, `offer_revision` advanced when it changed; unset
  /// (every read): the memo as last refreshed.
  [[nodiscard]] std::optional<RecoveryOffer> OfferOf(const std::string &node, const NodeRecord &record,
                                                     OfferMemo *refresh, std::uint64_t *revision) const;
  /// OD-467 (h): the offers' and questions' memo and `offer_revision`
  /// follow the run's current state, at every change (Changed()); the reads
  /// (Offers, QuestionOffers, so Frame()) only read the memo.
  void RefreshOffers();
  void RefreshQuestions();
  [[nodiscard]] std::optional<RecoveryOffer> FocusedOffer() const;
  [[nodiscard]] std::string ApplicationStartId() const;
  [[nodiscard]] CanonicalValue::Object Fences() const;
  [[nodiscard]] std::uint64_t CycleGeneration() const noexcept {
    return setup_.cycle_generation != 0U ? setup_.cycle_generation : setup_.program_run_id;
  }
  void ApplyWrite(const RunCommand &command);
  void ApplyResetValue(const RunCommand &command);
  /// One attempt's History entry; a motion's lists its triggers (D35), the
  /// answers that arrived before it merged in. `instant` (OD-673): it
  /// completed in the step it started; `instant_inputs` its inputs, not yet
  /// moved into the record (HistoryRecorder::AttemptFinished).
  void RecordAttempt(const NodeAttempt &attempt, LeafEnd end, const NodeFailure *failure,
                     NodeRecord &record, bool instant = false, AttemptInputs *instant_inputs = nullptr);
  void SendRetryAfterAttention(std::uint64_t row, const std::string &node);
  /// A frame was answered, lost or not sent: the rows waiting for it, and
  /// the next level frame (OD-510 (9)).
  void FrameAnswered(const PublicationFrame &frame);
  void ReleaseRouteIfDone(const std::string &node, RequestRef request);
  [[nodiscard]] bool BookkeepingPending(RequestRef request) const;
  /// `row`: the operator command releasing the hold (OD-457).
  void ReleaseFailureHold(const std::string &node, ParkedOutcome outcome, std::uint64_t row);
  void ResolveFailureHold(const std::string &node, ParkedOutcome outcome, std::uint64_t row);
  /// The engine's side of a failure hold's end: its hold, offer and
  /// operation-failure row; true when the row was there.
  bool ClearFailureHold(const std::string &node, NodeRecord &record);
  /// Continue's close of a failure hold's operation (production_ports.py
  /// `_close_task`) under `request_key`. `names_operation`: the offer names
  /// the held operation; `request` is empty when it names one with no
  /// current eligible closure.
  struct FailureClose {
    bool names_operation{false};
    std::optional<OwnerRequest> request;
  };
  /// A request on the node's own operation: its row's operation and revision,
  /// fenced on the assessment's execution (the record has its F4 row and its
  /// element).
  [[nodiscard]] static OwnerRequest OperationRequest(const NodeRecord &record,
                                                     const link::RecoveryAssessment &assessment,
                                                     OwnerRequest::Kind kind, link::L1Request row,
                                                     const std::string &request_key, std::string_view reason);
  /// Its `apply_operation_recovery`.
  [[nodiscard]] static OwnerRequest OperationRecovery(const NodeRecord &record,
                                                      const link::RecoveryAssessment &assessment,
                                                      link::RecoveryAction action, const std::string &request_key,
                                                      std::string_view reason);
  [[nodiscard]] FailureClose FailureCloseRequest(const RecoveryOffer &offer, const NodeRecord &record,
                                                 const std::string &request_key) const;
  /// Continue's next step: the close's releases in order, then the hold's
  /// resolution. With no command row (OD-445, OnHeldResultEnded) the hold
  /// already ended: only the releases follow.
  void AdvanceContinue(Pending pending);
  /// OD-447: a Stop is ending the node's Kernel operation: its node is held
  /// by the accepted Stop while the operation it opened runs and its stopped
  /// operation is not reported yet (RecordStops then records it `held`).
  [[nodiscard]] bool StopEnding(const std::string &node, const NodeRecord &record) const;
  /// What the operator sees: a move that only ends normally (on its own
  /// signal, or giving way to another motion) is still running, neither held
  /// nor stopping.
  [[nodiscard]] bool ShownHeld(const std::string &node) const;
  [[nodiscard]] bool ShownStopping(const std::string &node, const NodeRecord &record) const;
  /// The node is held by an accepted Stop (its policy `hold`), not Ready.
  [[nodiscard]] bool StopHeld(const std::string &node) const;
  /// A pneumatic command a hold ended (`interrupted`) whose result the tree
  /// has not taken yet: shown and recorded held (contract §5.2 row 3).
  [[nodiscard]] bool PneumaticHeld(const std::string &node, const NodeRecord &record) const;
  /// OD-439: the node's own request reported success while the tree is
  /// halted (the tree takes it at Execute): shown succeeded.
  [[nodiscard]] bool SucceededWhileHalted(const NodeRecord &record) const;
  /// program_run_owner.py `_failure_hold_release` (2808-2847): the groups
  /// released for the hold of `node`; nullopt is the selection `all`.
  [[nodiscard]] std::optional<std::vector<std::string>> FailureHoldRelease(const std::string &node) const;
  [[nodiscard]] std::vector<OwnerRequest> FailureReleaseRequests(
      const std::string &node, std::uint64_t attempt,
      const std::optional<std::vector<std::string>> &release) const;
  /// Running or intervention_required, from the run's interventions
  /// (program_run_owner.py 4231-4300: a failure hold, or a Stop recorded for
  /// the operator's intervention; held scope alone is not one).
  void UpdateInterventionState();
  /// The run's end once its tree ended and, after a Program Stop, F3 shows
  /// no node stopping (program_run_owner.py `reconcile_stop`).
  void FinishRun();
  [[nodiscard]] bool EndWaitsForStop() const;
  /// The run is ending or ended (a Program Stop, Reset, its end).
  [[nodiscard]] bool RunEnding() const { return RunStateTerminal(state_) || state_ == RunState::kStopping; }

  void OnFrame(const LinkFrame &frame);
  /// F7 `active_tcp`: the robot's entry (null: unavailable) under each of
  /// its Binding command targets.
  void WriteActiveTcp(std::string_view component, const link::TcpEntryReference *entry);
  /// F7 `io_anomaly`: the device's counters under its declared keys.
  void WriteIoAnomaly(std::string_view component, const link::IoAnomalyValue &value);
  /// The components the Program declares `io_anomaly.<component_id>.*` keys for.
  [[nodiscard]] std::vector<std::string> IoAnomalyComponents() const;
  /// F6: `interrupt_state.<rule>` (unknown or null: unavailable).
  void WriteRuleState(std::string_view rule_id, flatbuffers::Optional<link::RuleState> state);
  /// F3: `run_scope_` is the new value, `previous_scope_` the one before
  /// (`frame`: its arrival, whose fact edges count; null for a kept value).
  void OnRunScope(const link::L1FactFrame *frame);
  /// F7 (`active_tcp`, `grasp_lost`, `io_anomaly`).
  void OnSystemValue(const link::SystemValueFact &fact);
  /// F4: the request's node's latest row.
  void OnAssessment(const LinkFrame &frame, const link::OperationAssessmentFact &fact);
  /// An accepted close or replan of the row's operation retired it.
  static void NoteRecoveryRetirement(NodeRecord &record, const OwnerRequest &request) noexcept;
  /// The node's facts for stop_outcome (views into its kept facts).
  [[nodiscard]] static RequestFacts FactsOfRecord(const NodeRecord &record) noexcept;
  /// The owner's assessment of a node: its owner result's, else its latest
  /// F4 row's (null when none).
  [[nodiscard]] static const link::RecoveryAssessment *OwnerAssessment(const NodeRecord &record) noexcept;
  /// The assessment the node's hold was recorded with (its deciding row's).
  [[nodiscard]] static const link::RecoveryAssessment *HeldAssessment(const NodeRecord &record) noexcept;
  void RecordStops();
  /// The host stopped `record`'s motion for an earlier node's late failure
  /// (its result says so, or that failure waits for its result). Only for a
  /// record with a request.
  [[nodiscard]] bool StoppedForLateFailure(const NodeRecord &record) const;
  /// True while only the result of `record`'s motion can tell how a Stop that
  /// is not the operator's ended it, and when that result is no failed Stop.
  [[nodiscard]] static bool EndsByItsResult(const NodeRecord &record);
  void Record(const std::string &node, NodeRecord &record, StopOutcome outcome);
  [[nodiscard]] NodeStopFacts FactsOf(const std::string &node, const NodeRecord &record) const;
  [[nodiscard]] bool InterruptParticipantsStopping(const link::OperationState *operation) const;
  void EnterFailurePause(const std::string &node, const NodeFailure &failure);
  /// program_run_owner.py 4086-4098 with `_failure_pause_stop_groups`: one
  /// `stop_program_selection` for the round's new holds, over the union of
  /// every active failure hold's stop scope (`all` when any names it).
  void PauseStop();
  /// The run's Mock pause snapshot (production_ports.py `set_run_paused`):
  /// today's `set_mock_io_run_paused` once the run started a Mock script,
  /// and again at a new revision whenever the Halt or the held mask changes.
  void SendMockPause();
  void StopGroups(const std::vector<std::string> &groups, std::string_view reason,
                  const std::string &node);
  /// A selection's state and release reason (B `_selection_group_state`),
  /// typed; SelectionStateName and SelectionReasonName give the status's
  /// names (P2SelectionGroupState, P2SelectionUnavailableReason).
  enum class SelectionState : std::uint8_t { kRunning, kReady, kMixed, kHeld, kStopping, kFaulted, kUnavailable };
  enum class SelectionReason : std::uint8_t {
    kSelectedStopFaultRequiresRecovery,
    kSelectedMotionIsStopping,
    kSelectionNotHeld,
    kAssessmentPending,
    kProgramRunNotRunning,
  };
  struct SelectionRow {
    SelectionState state{SelectionState::kRunning};
    std::optional<SelectionReason> reason;
  };
  [[nodiscard]] static std::string_view SelectionStateName(SelectionState state) noexcept;
  [[nodiscard]] static std::string_view SelectionReasonName(SelectionReason reason) noexcept;
  /// The row by its names (Groups(), ExecutionSelections()).
  [[nodiscard]] static GroupState Named(const SelectionRow &row);
  [[nodiscard]] std::optional<SelectionReason> GroupSettling(const std::string &group) const;
  [[nodiscard]] std::optional<SelectionReason> NodesSettling(const std::vector<std::string> &nodes) const;
  /// One selection's state over its nodes (Groups(), and the built-in `all`).
  [[nodiscard]] SelectionRow GroupStateOf(const std::vector<std::string> &nodes) const;
  /// `runtime_controls.execution_selections` (B `read_selection_controls`).
  [[nodiscard]] CanonicalValue::Object ExecutionSelections() const;
  void WakeWaiting();
  void Refuse(std::uint64_t row, TypedError error);
  void Send(Pending pending);
  /// Builds `request`'s input views and sends it (the views live for the call).
  [[nodiscard]] std::variant<RequestRef, TypedError> SendRequest(const OwnerRequest &request);
  /// Keeps a sent request's Pending until its answer; a request that was not
  /// sent ends its command (a frame: its source loss).
  void Track(Pending pending, std::variant<RequestRef, TypedError> sent);
  /// SendRequest's group or node id views (reserved at construction).
  std::vector<std::string_view> request_views_;
  /// The run's own failure reason, with its bounded details.
  void SetReason(TypedError reason);
  /// The run's last node failure, with its bounded details.
  void SetLastFailure(const std::string &node, const NodeFailure &failure);
  void SetState(RunState state);
  void Changed();
  /// program_run_owner.py `_publish_motion_group_states` (OD-339): one
  /// store write per engine step (OD-510 (9)).
  void PublishMotionGroupStates();
  void UpdateHeldClock();
  /// The node's record, marked changed (M1): every write of a record goes
  /// through it (or MarkAllLeaves).
  [[nodiscard]] NodeRecord *Node(std::string_view node);
  [[nodiscard]] const NodeRecord *Node(std::string_view node) const;
  /// The same for a leaf attempt of the run, by its image index (F4, C6: no
  /// string lookup per leaf event); null when the leaf has no record.
  [[nodiscard]] NodeRecord *Node(const NodeAttempt &attempt);
  [[nodiscard]] const NodeRecord *Node(const NodeAttempt &attempt) const;
  [[nodiscard]] std::optional<std::string> NodeOfRequest(RequestRef request) const;

  RunOwnerSetup setup_;
  std::shared_ptr<const AppliedModelFacts> applied_model_;
  OwnerRequests &requests_;
  RunnerKeyMinter &keys_;
  CommandProgress &progress_;
  RunStateSink &state_sink_;
  Run *run_{nullptr};
  RunState state_{RunState::kRunning};
  std::uint64_t revision_{1U};
  StopScope scope_;
  /// The run's first published view's ready_nodes (stop_policy.py
  /// `_initial_ready_nodes`, program_run_owner.py:352, 365-371).
  bool has_initial_scope_{false};
  std::set<std::string, std::less<>> initial_ready_nodes_;
  std::string frozen_{"none"};
  /// OD-455: the Stop event whose Stop or Halt last saved the flight
  /// recorder (one save per Stop event that touches the run).
  std::optional<std::uint64_t> flight_recorder_stop_event_;
  /// F3's latest `program_run_hold` (the status's `halt` and a stopped
  /// run's `run_end` rule).
  /// The latest F3 value (RunScopeValue) and the one before it, swapped
  /// (their buffers kept); `run_scope_.present()` once one arrived.
  KeptFact run_scope_;
  /// OD-510 (2), OD-511: the admission copies (Admit): the frame (its
  /// message) whose row was copied, swapped into its node's record when it
  /// arrives; a publication's result is only measured (its leaf keeps it).
  const char *admitted_message_{nullptr};
  /// OD-513 (14): each branch's judged rows (the factory reserves those of
  /// a branch that reaches a motion or gripper kind).
  std::vector<JudgedRows> judged_;
  /// One set per distinct node bound (NodeRecord::admission): a node's
  /// frame is copied into the set reserved as its own rows, so swapping the
  /// copy in (KeepRow) leaves one reserved the same in the set.
  struct AdmissionRows {
    TypedCopy<link::OperationAssessmentValue> assessment;
    TypedCopy<link::SubmitResult> submit;
    TypedCopy<link::GripperCommandResult> command;
  };
  std::vector<AdmissionRows> admitted_rows_;
  TypedCopy<link::L1ResultFrame> admitted_frame_;
  KeptFact previous_scope_;
  /// The run's own failure's bounded details (`reason_`, SetReason).
  /// The run's last node failure's (`last_failure_`).
  /// The failed run's own operation failure row (the last failure's node's),
  /// refilled with its node's facts (RefreshFailedRow).
  OperationFailureRow failed_row_;
  void RefreshFailedRow();
  /// One publication request (B), its views built at send time.
  PublicationRequest publication_request_;
  /// PublishMotionGroupStates' rows (reserved for the run's groups).
  std::vector<MotionGroupWrite> group_writes_;
  /// The status's `node_status_revision`: moves when a shown node status
  /// changes (once per Changed()).
  std::uint64_t node_status_revision_{1U};
  std::optional<TypedError> reason_;
  /// One typed error at the run's capacities (ReserveRows): the status
  /// stream's copies are sized with it (StatusStreamCounts::error_bytes).
  std::size_t error_bytes_{0U};
  bool stop_requested_{false};
  /// Any failure hold (R4).
  bool failure_paused_{false};
  /// The tree is dormant for a failure pause (R4): set by each new failure
  /// pause, cleared when a failure hold is released; the other holds keep
  /// only their own nodes held (program_run_owner.py `resolve_intervention`:
  /// "the tree ticks again while any other failure hold stays held").
  bool dormant_{false};
  /// A link was lost (OD-405): F3 may not come again, so the run's end does
  /// not wait for it.
  bool link_lost_{false};
  /// The failure holds entered in this round, waiting for its one Stop.
  std::vector<std::string> pause_stops_;
  /// The groups the current failure pause's Stops already cover (OD-502
  /// (61)): a later failure joins the hold and stops only what they do not.
  /// Cleared when the pause ends (the tree ticks again).
  std::set<std::string, std::less<>> pause_stopped_groups_;
  /// The runner's Mock pause gate: nothing is sent before the run's first
  /// Mock START (production_ports.py `record_run_paused`).
  bool mock_started_{false};
  /// The last Mock pause snapshot sent (paused, held mask) and its revision.
  std::optional<std::pair<bool, std::vector<std::string>>> mock_pause_sent_;
  std::uint64_t mock_pause_revision_{0U};
  /// OD-497 (29c): a Mock pause is in flight; a newer snapshot is due at
  /// its answer.
  bool mock_pause_in_flight_{false};
  bool mock_pause_due_{false};
  std::optional<TreeEnd> tree_end_;
  std::map<std::string, NodeRecord, std::less<>> nodes_;
  std::map<RequestRef, std::string> request_nodes_;
  std::map<RequestRef, Pending> pending_;
  /// Operator writes waiting for their publication frames' answers (D23,
  /// S2.2): row -> the sequences still unanswered.
  std::map<std::uint64_t, std::set<std::uint64_t>> write_waits_;
  /// Resumes waiting for their attention checks (O5), by row.
  std::map<std::uint64_t, ResumeAfterAttention> resume_attention_;
  std::map<std::uint64_t, ResumeAfterAttention> resume_recovery_;
  std::optional<std::string> cell_fault_component_;
  std::vector<WaitingCommand> waiting_;
  std::uint64_t next_offer_{1U};
  /// The offers' and questions' memo (runtime_controls.py `_offers`,
  /// `_question_offers`): node -> (semantic material, offer), and their one
  /// revision counter. Moved only by RefreshOffers (OD-467 (h)).
  std::map<std::string, OfferMemo, std::less<>> offer_memo_;
  std::map<std::string, OfferMemo, std::less<>> question_memo_;
  std::uint64_t offer_revision_{0U};
  /// The runtime controls (`manyforge.program_runtime_controls.v4`): the
  /// revision, the last 256 audit events and the explicit failure Retries.
  std::uint64_t control_revision_{1U};
  std::deque<AuditEvent> audit_;
  std::map<std::string, std::uint64_t, std::less<>> retry_counts_;
  /// An owner retry's recovery request, sent once its O5 check is accepted.
  std::map<std::uint64_t, Pending> owner_after_attention_;
  /// A Retry's `cycle_recovery_action_applied` facts until its release.
  std::map<std::uint64_t, AuditEvent::RecoveryActionApplied> retry_audits_;
  /// The held operations' failure rows (`operation_failures`), by node.
  /// Per node slot (records_), reserved at run open.
  std::vector<OperationFailureRow> operation_failures_;
  /// A wait's last read: its attempt, the read and the UTC time it was
  /// first seen.
  struct WaitSeen {
    std::uint64_t attempt{};
    WaitObservation observation;
    std::int64_t observed_at_utc_ns{};
  };
  /// Each wait's last read, by node.
  std::map<std::string, WaitSeen, std::less<>> wait_seen_;
  /// OD-470 (g), (m): moves whenever an input of the selections (the run
  /// state, the scope, the initial Ready nodes, a held node's record, those
  /// two members of `run_scope_`) moved; P2 rebuilds them only then.
  std::uint64_t selection_revision_{0U};
  /// OD-470 (g), (m): the motion leaves whose operation is active (StatusObject's
  /// settlement sample: its F4 or result state active, or sent without either),
  /// kept by CountOperation at every write of what decides it; by slot.
  std::uint64_t active_operations_{0U};
  std::vector<std::uint8_t> operation_active_;
  void CountOperation(const NodeRecord &record);
  /// The latest leaf failure (a failed run's terminal failure).
  std::optional<std::pair<std::string, NodeFailure>> last_failure_;
  /// Held time per hold scope on the Program clock (HeldTimeSource).
  std::map<std::string, Nanoseconds, std::less<>> held_total_;
  std::map<std::string, Nanoseconds, std::less<>> held_since_;
  /// F7 and loss facts already written (OD-422 (2): each once, in order).
  std::set<std::string> mirrored_;
  /// The publication faults this run latched, by source (cleared when the
  /// loss is confirmed, and when the run is replaced).
  std::map<const ValuePublisher *, std::string> latched_faults_;

  // --- OD-470 (m): the change marks and what they keep current. All sized
  // at construction (the leaves) and at Attach (the run image); marking and
  // re-evaluating allocate nothing. ---
  using Slot = std::uint32_t;
  static constexpr Slot kNoSlot = std::numeric_limits<Slot>::max();
  /// Run status v6's node statuses (V6NodeStatus); kUnseen before the first
  /// evaluation.
  enum class Shown : std::uint8_t { kUnseen, kIdle, kRunning, kStopping, kHeld, kSuccess, kFailure, kInterrupted };
  static constexpr std::uint8_t kIoSuperseded = 1U;
  static constexpr std::uint8_t kIoEffectNotObserved = 2U;
  [[nodiscard]] static std::uint8_t IoWriteDetailBit(link::IoOutputWriteDetail detail) noexcept;
  [[nodiscard]] static std::span<const link::IoOutputWriteDetail> IoWriteDetails(std::uint8_t bits) noexcept;
  /// One bit per consumer: the status and offers (Changed), RecordStops, and
  /// the offer and Stop-candidate sets (SyncMembers).
  static constexpr std::uint8_t kMarkChanged = 1U;
  static constexpr std::uint8_t kMarkStop = 2U;
  static constexpr std::uint8_t kMarkMember = 4U;
  /// M1: the node's record changed (each list holds a node once).
  void Mark(Slot slot);
  /// Every leaf (the run's end, a Program Stop: once per run).
  void MarkAllLeaves();
  /// The scope's held, ready and ending sets moved: the nodes that entered or
  /// left one are marked (StopHeld and ShownHeld read only those).
  void MarkScopeChange(const StopScope &next);
  /// The offer set and the Stop candidates follow the marked records.
  void SyncMembers();
  /// M6: the node can record a Stop outcome now or once the scope moves
  /// (RecordStops' first two conditions).
  [[nodiscard]] bool StopCandidate(Slot slot) const;
  [[nodiscard]] Shown ShownLeaf(Slot slot) const;
  [[nodiscard]] Shown ShownComposite(NodeIndex node) const;
  /// M2: the marked nodes' shown statuses, `node_status_revision` and the
  /// running stamps (Changed()).
  void UpdateShownStatuses();
  /// `node_running_since_utc_ns` again over every leaf (runtime.py
  /// `_stamp_running_nodes`): only when more than 64 leaves run.
  void RestampRunning();
  [[nodiscard]] bool StopGroupsPending() const;
  /// The leaf's look-ahead entries (look_ahead.hpp LookAheadOfLeaf),
  /// compiled once at run open.
  [[nodiscard]] const std::vector<LookAheadEntry> &LookAheadOf(Slot slot) const;
  /// OD-511: the most gap items (effects, confirmed members and guards) an
  /// arm after the motion at `slot` carries, over every route of its
  /// look-ahead: the bound of its result's `sent` and `confirmed`.
  [[nodiscard]] std::size_t ArmedBound(Slot slot) const;

  struct BlendArm {
    NodeAttempt attempt;
    NodeAttempt predecessor;
    std::optional<std::uint64_t> predecessor_operation_id;
    RequestRef request;
    std::optional<std::uint64_t> operation_id;
    std::optional<link::P2BlendStatus> status;
    std::optional<link::P2BlendReasonCode> reason;
    std::optional<std::string> reason_node;
    bool disarming{false};
    /// Its terminal answer has arrived: what it settles is recorded (an exact
    /// end of A that came first waits for it, RecordUnarmedBlendEnd).
    bool answered{false};
    bool controller_rejected{false};
    /// S5.1/S5.2 (leaf.hpp phase 5 seam): the gap's members in tree order,
    /// their attempts and their effects' request ids reserved with this arm
    /// (D35). Empty for two motions with nothing between them.
    ArmedGap gap;
  };
  /// OD-651: an I/O `confirm_at_blend` node feeding the prepared motion,
  /// read once at B's preparation with the node's own read (under the
  /// attempt reserved for it, O4; its gap member's attempt at the arm). The
  /// value selects B's route (OD-626) and is what the arm expects.
  struct ConfirmRead {
    NodeAttempt attempt;
    /// The read in flight; none once answered.
    std::optional<RequestRef> request;
    /// The check's result (`io.check_input`) or the value read
    /// (`io.get_input`); none when the read failed.
    std::optional<std::variant<bool, CanonicalValue>> value;
  };
  /// H2 (D32): a store key what the arm computes or evaluates reads
  /// (LookAheadEntry::gap_guards), its declared type and its value at B's
  /// preparation, which the arm confirms still holds at B's send; an edit
  /// before the arm prepares B again.
  struct GuardValue {
    std::string reader;
    std::string key;
    std::string type;
    CanonicalValue value;
  };
  struct MotionPreparation {
    std::optional<RequestRef> prepare;
    std::optional<RequestRef> discard;
    std::optional<BlendArm> arm;
    std::optional<CommittedMotion> committed;
    std::optional<RequestRef> attempted_after;
    /// The source request after which a prepare was last sent (an attempt
    /// whose inputs did not resolve sends none): at A's end, B's
    /// preparation started (`not_prepared_in_time`) or never did
    /// (`preparation_not_started`).
    std::optional<RequestRef> started_after;
    std::optional<intent::SceneRevision> attempted_scene;
    std::uint64_t attempted_inputs_revision{};
    const LookAheadEntry *entry{nullptr};
    const std::string *candidate{nullptr};
    const std::string *predecessor{nullptr};
    std::optional<ResolvedMotionPreparation> motion;
    std::uint64_t inputs_revision{};
    bool awaiting_result{false};
    bool ready{false};
    bool joined_path_ready{false};
    std::optional<link::P2BlendReasonCode> join_miss;
    /// The gap node `join_miss` names (`tree_not_there_yet`, model §2.5).
    std::optional<std::string> join_miss_node;
    std::optional<link::ErrorDetailsPlanningFailureJoinFailure> join_failure;
    /// With joined_path_unavailable or joined_path_in_collision: the join's
    /// typed refusal (its details name the failing check or the colliding
    /// bodies), empty when none came.
    TypedError join_error;
    /// OD-651: the I/O confirm reads of this preparation, ended with it.
    std::vector<ConfirmRead> confirm_reads;
    /// H2: the guarded keys' values at this preparation.
    std::vector<GuardValue> guards;
  };
  void PrepareImmediateMotions();
  /// OD-651: the I/O confirm reads and guard values of a fresh preparation,
  /// their end with it, and the reads' answers (true when `request` was
  /// one's).
  void ReadConfirmValues(MotionPreparation &prep, const LookAheadEntry &visible);
  void EndConfirmReads(MotionPreparation &prep);
  [[nodiscard]] bool OnConfirmReadAnswer(RequestRef request, const LinkFrame *frame);
  void ArmMotion(MotionPreparation &prep);
  /// S5.1: the gap's members of an arm, in tree order (contract §3.4): each
  /// node's attempt reserved, each effect's request id reserved with its
  /// route; false when the gap cannot be armed (nothing kept reserved).
  [[nodiscard]] bool ArmGap(MotionPreparation &prep, ArmedGap &gap,
                            std::vector<NodeActionFactory::GapMemberRequest> &requests);
  /// The routes reserved for a gap that will not be sent (the arm dropped).
  void ReleaseGap(const ArmedGap &gap);
  /// A's commit result (model §2.5): each gap node's CommitPass, its attempt
  /// for the tree, and the effects' answers kept (D35).
  void PassGap(const ArmedGap &gap, const link::SubmitResult &commit);

  /// S5.1/S5.3 (D35): an answer that completes a record after the tree went
  /// on: a gap effect's own answer, a motion's trigger answers (F15), and
  /// the late failure (F16) that may follow either. One per request; at most
  /// two per leaf at once (the host's two outstanding writes per writer,
  /// P5-H), reserved at Attach.
  struct LateAnswer {
    RequestRef request;
    /// The attempt the answer belongs to (a gap node's, or the motion's).
    NodeAttempt attempt;
    bool effect{false};
    // A gap effect.
    /// The tree passed the effect as sent, or the motion can still fail
    /// in its place (success or operator hold, once per attempt).
    bool passed{false};
    /// Its answer arrived: nullopt succeeded, else the node's failure.
    std::optional<std::optional<NodeFailure>> answer{};
    /// OD-578 (6): its succeeded write reported an unobserved effect.
    bool effect_not_observed{false};
    std::shared_ptr<const AttemptInputs> inputs{};
    // A motion's triggers.
    /// The motion's attempt is recorded (later answers are History's
    /// `motion_trigger_answered` run events).
    bool recorded{false};
    /// Bit i: trigger i fired and its write is not answered yet.
    std::uint8_t pending{0U};
    /// One F16 owed per failed trigger, or bit zero for a gap effect.
    std::uint8_t failure_follows{0U};
  };
  [[nodiscard]] LateAnswer *LateAnswerOf(RequestRef request);
  [[nodiscard]] LateAnswer *GapEffectOf(const NodeAttempt &attempt);
  /// The answers and facts of the late-answer table (before the node rows):
  /// true when the frame was one of them.
  [[nodiscard]] bool OnLateAnswerFrame(const LinkFrame &frame);
  void OnTriggerResult(const link::TriggerResultFact &fact);
  void OnLateFailure(const link::LateFailureFact &fact);
  /// A motion's result: its fired triggers whose answer (D35) or late failure
  /// follows are kept.
  void KeepTriggerAnswers(NodeRecord &record, const link::SubmitResult &result);
  /// A gap effect's record, once the tree passed it and its answer arrived.
  void RecordGapEffect(LateAnswer &late);
  /// Ends the entry once nothing more can arrive on it, and its route with
  /// it unless the node still holds that route.
  void SettleLateAnswer(LateAnswer &late);
  std::vector<LateAnswer> late_answers_;

  /// D33, R5: a late failure (F16) waiting for the result of the motion it
  /// stopped, which names its cause.
  struct LateFailure {
    std::uint64_t stopped_request_id{};
    NodeFailure failure;
  };
  std::vector<LateFailure> late_failures_;
  /// OD-621 (3): a late failure arrived while the run waited for its owed
  /// answers after the tree's end: the run ends failed.
  bool late_failed_at_end_{false};
  [[nodiscard]] bool EndWaitsForAnswers() const;
  /// D33: the causing node `cause` of the stopped motion `stopped` fails in
  /// its place, when the tree does so (same branch, run.cpp CauseInBranch).
  [[nodiscard]] std::optional<NodeAttempt> LateCauseOf(const NodeAttempt &stopped, const NodeFailure &reason) const;
  void FailInPlace(const NodeAttempt &attempt, const NodeFailure &failure);
  /// The committed gap nodes' reserved attempts, until the tree enters each;
  /// those the route B was committed on expects to fail (CommittedGapFails;
  /// the last committed gap's, reserved at Attach).
  std::vector<NodeAttempt> committed_gap_;
  std::vector<NodeAttempt> committed_gap_fails_;
  /// The engine ends the run itself on a fault: a committed gap node's
  /// result disagreed with B's route (OD-638, a defect; the reason is the
  /// engine's internal-error fault) or the run's value publication faulted
  /// (OD-650 (4a); the reason is the publication fault, unless a Stop
  /// already ends the run: `fault_after_end_`). The reason is kept at
  /// detection, and FinishRun (the one terminal path) ends the run failed,
  /// whatever ended its tree (as `link_lost_`), never `stopped` by an
  /// operator.
  bool engine_fault_{false};
  /// A value publication fault that came while a Stop already ended the run:
  /// the first cause wins (the run ends as that Stop ends it). One that came
  /// before the run's History end is written is that end's error
  /// (RecordRunFinished, once); a later one is kept only by the publication
  /// fault latch.
  std::optional<TypedError> fault_after_end_;
  [[nodiscard]] bool OnBlendFrame(const LinkFrame &frame);
  /// OD-652: a miss at `attempt` (A): its mark's last result and one
  /// History `blend_not_possible` record per miss. `prepared`: B was
  /// prepared at the blend point. `reason_node`: the node the reason names
  /// when not A (the gap or confirm item that missed; A by default);
  /// `error_reason`: the original typed refusal at B's send behind `reason`;
  /// `join_error`: the joined path's typed refusal, or why B could not be
  /// planned (preparation_failed); recorded whole. Its cause gives
  /// `error_reason` and its details the failing check.
  void RecordBlendMiss(const NodeAttempt &attempt, link::P2BlendReasonCode reason,
                       std::optional<std::uint64_t> operation_id, std::optional<std::uint64_t> stop_id,
                       bool prepared,
                       std::optional<link::ErrorDetailsPlanningFailureJoinFailure> join_failure = std::nullopt,
                       const std::optional<std::string> &reason_node = std::nullopt,
                       std::optional<link::ErrorReason> error_reason = std::nullopt,
                       const TypedError &join_error = {});
  /// OD-652: B (`joined`) joined A at `attempt`: A's mark's last result and
  /// A's attempt record's `blend_joined_into` (a join is no History record
  /// of its own).
  void RecordBlendJoin(const NodeAttempt &attempt, const NodeAttempt &joined);
  /// OD-652: A's exact end (`result`) records its blend miss unless the
  /// blend is already recorded, a Stop ended A, or an arm is still
  /// unanswered: its answer settles it (OnBlendFrame): an admitted arm is the
  /// host's to record (F13); an arm refused before admission or disarmed
  /// calls this again.
  void RecordUnarmedBlendEnd(const NodeRecord &record, const link::SubmitResult &result);
  /// Where the look-ahead of `record`'s robot stops short of a blendable
  /// next motion (`look_ahead_stopped`): empty without a look-ahead entry;
  /// nullopt when the next motion is blendable.
  [[nodiscard]] std::optional<std::string> BlendLookAheadStop(const NodeRecord &record, std::string_view component,
                                                              std::string_view target) const;
  /// The run owner withdraws `prep` for `reason`: noted on its A (above).
  void NoteBlendWithdrawn(const MotionPreparation &prep, link::P2BlendReasonCode reason);
  [[nodiscard]] bool HasImmediateBlendSuccessor(const NodeRecord &record) const;
  [[nodiscard]] bool PublishesMotionOutcome(std::string_view node) const;
  /// OD-652: a motion's last blend result as A in this run: joined, or not
  /// joined with its reason and the node it names (the motion itself, or the
  /// gap node that could not run at the commit instant, model §2.5);
  /// `prepared`: B was prepared at the blend point; `misses`: the run's misses
  /// at this node so far (each miss moves it, so a client sees every one);
  /// `error_reason`: the original typed refusal behind a miss's reason;
  /// `error`: the joined path's typed refusal, empty when none.
  struct BlendResult {
    bool joined{false};
    link::P2BlendReasonCode code{};
    std::string node;
    bool prepared{false};
    std::uint64_t misses{0U};
    std::optional<link::ErrorReason> error_reason;
    TypedError error;
  };
  std::map<std::string, BlendResult, std::less<>> blend_results_;
  /// A motion accepted from another branch took over (or superseded) the
  /// running one: that one's prepared or armed blend is withdrawn.
  void WithdrawBlendFor(const std::string &accepted, const NodeRecord &record);
  void DiscardMotionPreparation(MotionPreparation &preparation, bool notify_host = true);
  [[nodiscard]] bool HandlePreparationAnswer(RequestRef request, const LinkFrame *frame);
  [[nodiscard]] bool PreparationHeld(const MotionPreparation &preparation) const;

  /// The run's leaf factory: preparations, and the phase 5 gap seam
  /// (GapMemberOf, GapAnswerOf, CarryOf).
  NodeActionFactory *preparation_factory_{nullptr};
  std::map<std::string, MotionPreparation, std::less<>> preparations_;

  /// By slot: the record and its instance id (nodes_ never changes shape).
  std::vector<NodeRecord *> records_;
  std::vector<const std::string *> ids_;
  std::vector<std::uint8_t> marks_;
  std::vector<Slot> changed_;
  std::vector<Slot> stop_marked_;
  std::vector<Slot> member_marked_;
  /// RecordStops' visit list (twice the leaves: the marked and the candidates).
  std::vector<Slot> stop_visit_;
  /// M3: the nodes with an offer or a question, in id order.
  std::vector<Slot> offer_members_;
  /// M6: the Stop candidates, in id order.
  std::vector<Slot> stop_candidates_;
  /// M2: each leaf's shown status and since when it is shown running (UTC
  /// ns, kNotRunning: none; at most 64 stamped, the first by id).
  static constexpr std::int64_t kNotRunning = std::numeric_limits<std::int64_t>::min();
  std::vector<Shown> shown_;
  std::vector<std::uint8_t> shown_io_write_details_;
  std::vector<std::int64_t> running_since_;
  std::size_t running_shown_{0U};
  bool running_capped_{false};
  /// By image index: a composite's shown status; the leaf's slot.
  std::vector<Shown> composite_shown_;
  std::vector<Slot> slot_of_image_;
  /// By slot: the leaf's image index (kNoNode before Attach).
  std::vector<NodeIndex> image_of_slot_;
  bool composites_unseen_{false};
  bool halted_seen_{false};
  /// Global inputs moved since their consumer last ran: the group states
  /// (run state, scope), every offer (scope), every Stop candidate (scope;
  /// RunEnding() as last seen).
  bool groups_dirty_{true};
  bool offers_dirty_{false};
  bool stop_groups_pending_seen_{false};
  bool stops_dirty_{false};
  bool run_ending_seen_{false};
  /// S2.7: the entered leaves, whatever their kind (the look-ahead's
  /// starting points, model §2.4), and each leaf's look-ahead (display
  /// state; never in results or History).
  std::vector<Slot> executing_;
  /// Number of active writer branches per captured (Parallel, key) slot.
  std::vector<std::size_t> active_writers_;
  bool writer_activity_changed_{false};
  /// D24: the decide_ahead nodes whose value is held or being read, each
  /// with the attempt reserved for it (the tree enters it with that one,
  /// AheadAttempt), until the tree enters them or a Stop discards them; the
  /// reads in flight.
  struct AheadRead {
    RequestRef request;
    NodeAttempt attempt;
  };
  std::vector<NodeAttempt> ahead_taken_;
  std::vector<AheadRead> ahead_reads_;
  void TakeAheadFrom(Slot slot);
  /// D24: the held and in-flight values no executing leaf's selected route
  /// reaches any more (and no committed gap holds) are released (M1).
  void ReleaseUnreachedAhead();
  /// OD-626: per slot, every route the walk from its leaf can take
  /// (RoutedLookAheadOfLeaf, at run open; at most kRouteVariants walks) and
  /// the variant selected now; the slots whose selection is due (an answer
  /// moved: a value taken ahead, a confirm read's result, an arm that found the
  /// values changed), done by the next preparation pass (RefreshRoutes).
  static constexpr std::size_t kRouteVariants = 64U;
  std::vector<RoutedLookAhead> routed_;
  std::vector<std::uint32_t> selected_;
  std::vector<std::uint8_t> route_due_;
  bool routes_due_{false};
  /// The ValueStore revision the routes were last selected on: a value
  /// written since (an operator's or the system's) makes them due.
  std::uint64_t routed_inputs_revision_{0U};
  /// By captured node order (-1 none, 0 false, 1 true): a confirm-at-blend
  /// I/O check's result read at B's preparation (OD-651), and the result
  /// the selected route took for it (what the arm expects).
  std::vector<std::int8_t> confirm_result_;
  std::vector<std::int8_t> walked_result_;
  /// The fed checks' values (DecideFed; reused, the preparation pass only).
  KeyValues route_overlay_;
  void MarkRoutesDue();
  void RefreshRoutes();
  [[nodiscard]] std::uint32_t SelectRoute(Slot slot, bool evaluate);
  [[nodiscard]] std::uint8_t RouteAnswer(const RoutedLookAhead::Question &question, bool evaluate);
  [[nodiscard]] std::optional<bool> DecideFed(const RoutedLookAhead::Question &question);
  void ChangeRoute(Slot slot, std::uint32_t variant);
  [[nodiscard]] bool OnAheadAnswer(RequestRef request, const LinkFrame *frame);
  void DiscardAhead();
};

}  // namespace manyforge::program_engine
