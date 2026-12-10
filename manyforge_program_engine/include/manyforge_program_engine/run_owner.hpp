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
//   classification (stop_outcome.hpp); also during cleanup (OD-396: with the
//   pending assessment, never read again), and in the same event it was
//   decided. An interrupt motion is recorded only once its participants'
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
  [[nodiscard]] virtual std::optional<std::string> LatchPublicationFault(std::string message) = 0;
  virtual bool ClearPublicationFault(std::string_view reference) = 0;
  /// OD-470 (bd): an engine link was lost, a component fault (OD-405),
  /// latched with the link's connection-lost code and never cleared in this
  /// application start. Typed by the link (S2b D5: no code text to refuse).
  virtual void LatchLinkFault(LinkId link, std::string message) {
    static_cast<void>(link);
    static_cast<void>(message);
  }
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
  /// OD-455: an instant kind; History counts its successful (and failed)
  /// attempts instead of giving each a row (captured_program.cpp).
  bool counted_in_history{false};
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
/// the runner published it (`manyforge.cycle_recovery_offer.v6`,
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
  std::string message;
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

/// failure_details.py `bounded_failure_details` (79-133) of a typed failure,
/// as P2FailureDetails carries it (OD-498 (a) A6): the 12 registered keys in
/// their order, filled from the code's typed details shape: each text key the
/// shape's text or enum member (a text over 256 bytes is left out),
/// `reference` the shape's typed SignalReference beside `reference_type`
/// "signal" (the io_input_unavailable and io_signal_* shapes; the only
/// failure_details.py _DIRECT_MEMBERS kind any producer writes), `retryable`
/// the owners' "true"/"false" as a bool; at most 2,048 canonical bytes in
/// all. Its texts are reserved at run open (Reserve) and refilled in place at
/// failure time (Fill): no allocation then (C2). The full details stay in the
/// failure's History record (the TypedError).
class BoundedFailureDetails {
 public:
  static constexpr std::array<std::string_view, 12U> kKeys{
      "reason", "reference_type", "reference", "reference_id", "input_problem", "path",
      "source_kind", "source_reference", "rule_id", "component_id", "retryable", "required_action"};
  /// kKeys' indexes of the two keys that are not text.
  static constexpr std::size_t kReference = 2U;
  static constexpr std::size_t kRetryable = 10U;
  static constexpr std::size_t kTextBytes = 256U;
  static constexpr std::size_t kCanonicalBytes = 2048U;

  /// `reference`: the signal the failure names (P2FailureReference
  /// {component_id, signal_name}).
  struct SignalReference {
    std::string_view component_id;
    std::string_view signal_name;
  };

  void Reserve();
  /// The details of `error` (none for an empty one).
  void Fill(const TypedError &error);
  void Clear() noexcept { present_.fill(false); }
  /// Null when nothing remains.
  [[nodiscard]] bool empty() const noexcept;
  /// Text key `index` of kKeys (not kReference or kRetryable); null when
  /// absent.
  [[nodiscard]] const std::string *Text(std::size_t index) const noexcept {
    return index != kReference && index != kRetryable && present_[index] ? &texts_[index] : nullptr;
  }
  [[nodiscard]] std::optional<SignalReference> Reference() const noexcept {
    if (!present_[kReference])
      return std::nullopt;
    return SignalReference{texts_[kReference], signal_name_};
  }
  [[nodiscard]] std::optional<bool> Retryable() const noexcept {
    return present_[kRetryable] ? std::optional<bool>(retryable_) : std::nullopt;
  }

 private:
  void Keep(std::size_t index, std::string_view text, std::size_t &bytes);
  /// texts_[kReference] holds the reference's component_id.
  std::array<std::string, kKeys.size()> texts_;
  std::string signal_name_;
  bool retryable_{false};
  std::array<bool, kKeys.size()> present_{};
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
  std::string code;
  /// Cut to 4,096 bytes.
  std::string message;
  std::vector<TerminalFact> terminal_facts;
  link::RecoveryClass recovery_class{};
  std::uint64_t operator_facing_run_revision{};
  bool present{false};
  void Reserve();
};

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
  /// The run status v8 object (contract §6; v8 adds the node status
  /// `stopping`, OD-447): run status v6's members
  /// (manyforge_headless_api/service.py `_validate_program_run_snapshot`)
  /// plus `look_ahead` (the walk's cursor, S2.7 part B) and `motion_marks`
  /// (empty: nothing is prepared before phase 4).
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
  /// OD-511: reserves each motion or gripper node's operation rows and the
  /// run's admission copies from the run's capacities (run open, S2.7 Build;
  /// allocates). Nothing is reserved per attempt.
  void ReserveRows(const link::catalog::RuntimeCapacities &capacities);
  // --- OperationRowStore (OD-513 (14)). ---
  [[nodiscard]] RequestRows *RequestRowsOf(std::string_view node_instance_id) override;
  [[nodiscard]] JudgedRows &JudgedRowsOf(std::size_t branch) override { return judged_[branch]; }
  void ReserveJudged(const std::size_t branches) override { judged_.resize(branches); }
  // --- RunObserver. ---
  /// OD-510 (2): a node's result, F4 row or publication result past the
  /// run's declared capacities breaks the link's rule (the broken rule); an
  /// admitted row is kept from its admission copy (OnFrame).
  [[nodiscard]] std::optional<std::string> Admit(const LinkFrame &frame) override;
  void OnEvent(const RunEvent &event) override;
  /// Sends the round's one failure-pause Stop (PauseStop).
  void OnTickEnd() override;
  void OnLeafEntered(const NodeAttempt &attempt) override;
  void OnRequestSent(const NodeAttempt &attempt, RequestRef request, const OutgoingRequest &sent) override;
  void OnLeafFinished(const NodeAttempt &attempt, LeafEnd end, bool ended_by_parent,
                      const NodeFailure *failure) override;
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
  void Observed(const NodeAttempt &attempt, CanonicalValue::Object observation) override;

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
    /// The node's own request's row: its link (high byte) and type.
    std::uint16_t request_row{};
    /// Its L1 row (NONE for another link's).
    link::L1Request request_type{link::L1Request::NONE};
    /// The element the node's own request went to (its robot): an owner
    /// recovery of its operation is addressed there (`has_element`).
    bool has_element{false};
    std::optional<std::string> component_id;
    std::optional<std::string> command_target_id;
    /// OD-513 (14): the node's request rows (latest F4 row, its result, the
    /// recorded hold's row), the run's store reserved at run open for a
    /// motion or gripper node (ReserveRows); its leaf reads them too.
    RequestRows rows;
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
    /// The running failure's bounded details (R4 failure hold), filled at
    /// failure time.
    BoundedFailureDetails failure_details;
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
    // kOperationRecovery.
    link::L1Request row{link::L1Request::NONE};
    std::optional<std::string> component_id;
    std::optional<std::string> command_target_id;
    std::uint64_t operation_id{};
    std::uint64_t expected_operation_revision{};
    link::RecoveryAction action{};
    std::uint64_t expected_assessment_revision{};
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
  void RecordAttempt(const NodeAttempt &attempt, LeafEnd end, const NodeFailure *failure,
                     const NodeRecord &record) const;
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
  /// The node's own operation's `apply_operation_recovery` (its row's
  /// operation and revision; the record has its F4 row and its element).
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
  /// F6: `interrupt_state.<rule>` (unknown or null: unavailable).
  void WriteRuleState(std::string_view rule_id, flatbuffers::Optional<link::RuleState> state);
  /// F3: `run_scope_` is the new value, `previous_scope_` the one before
  /// (`frame`: its arrival, whose fact edges count; null for a kept value).
  void OnRunScope(const link::L1FactFrame *frame);
  /// F7 (`active_tcp`, `grasp_lost`).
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
  void Record(const std::string &node, NodeRecord &record, StopOutcome outcome);
  [[nodiscard]] NodeStopFacts FactsOf(const std::string &node, const NodeRecord &record) const;
  [[nodiscard]] bool InterruptParticipantsStopping(const NodeRecord &record) const;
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
    kTerminalCleanupPending,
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
  TypedCopy<link::OperationAssessmentValue> admitted_assessment_;
  TypedCopy<link::SubmitResult> admitted_submit_;
  TypedCopy<link::GripperCommandResult> admitted_command_;
  TypedCopy<link::L1ResultFrame> admitted_frame_;
  KeptFact previous_scope_;
  /// The run's own failure's bounded details (`reason_`, SetReason).
  BoundedFailureDetails reason_details_;
  /// The run's last node failure's (`last_failure_`).
  BoundedFailureDetails last_failure_details_;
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
  /// Each wait's last read (attempt, observation with `observed_at_utc_ns`).
  std::map<std::string, std::pair<std::uint64_t, CanonicalValue::Object>, std::less<>> wait_seen_;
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
  /// One bit per consumer: the status and offers (Changed), RecordStops, and
  /// the offer and Stop-candidate sets (SyncMembers).
  static constexpr std::uint8_t kMarkChanged = 1U;
  static constexpr std::uint8_t kMarkStop = 2U;
  static constexpr std::uint8_t kMarkMember = 4U;
  /// M1: the node's record changed (each list holds a node once).
  void Mark(Slot slot);
  /// Every leaf (the run's end, a Program Stop: once per run).
  void MarkAllLeaves();
  /// The scope's held and ready sets moved: the nodes that entered or left
  /// either are marked (StopHeld reads only those).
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
  /// filled the first time the leaf executes while the status is built.
  [[nodiscard]] const std::vector<LookAheadEntry> &LookAheadOf(Slot slot) const;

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
  mutable std::vector<std::optional<std::vector<LookAheadEntry>>> look_ahead_table_;
};

}  // namespace manyforge::program_engine
