#pragma once

// The run owner of one Program run (slice S2.4; model E11, E12, §2.1
// "Operator and run commands", §2.8; D4 b, D9, D17, D33; OD-395 to OD-397,
// OD-414 (2) O18, OD-420 (D), OD-423; runner-function account R1, R4, R5,
// R10, R11, R17, R21). Runner map: manyforge_behavior/program_run_owner.py
// (B's working tree, merge-s1-obs) and manyforge_program_runner/runtime.py.
//
// What it does, all on the event loop, memory only, never waiting:
// - Run state (B's ProgramRunState): running, intervention_required,
//   halting, halted, stopping, finalizing, stopped, succeeded, failed.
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
// - Commands from P1 (accepted by the cycle owner, applied here at the next
//   tick start, RB-02): Run and Resume by group selection fenced by the hold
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

#include "manyforge_program_engine/clock.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/look_ahead.hpp"
#include "manyforge_program_engine/node_actions.hpp"
#include "manyforge_program_engine/run.hpp"
#include "manyforge_program_engine/stop_outcome.hpp"
#include "manyforge_program_engine/tree.hpp"
#include "manyforge_program_engine/types.hpp"
#include "manyforge_program_engine/value_publication.hpp"
#include "manyforge_program_engine/value_store.hpp"

#include <cstdint>
#include <deque>
#include <functional>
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

class HistoryRecorder;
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
};

enum class RunState : std::uint8_t {
  kRunning,
  kInterventionRequired,
  kHalting,
  kHalted,
  kStopping,
  kFinalizing,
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
  CanonicalValue::Object recovery_fences;
  /// The Applied binding's `target_bindings` (the groups' runtime-scale
  /// selectors and Kernel resources, program_run_owner.py
  /// `_runtime_scale_selector_for_group`, `_selection_resource_ids`).
  CanonicalValue::Array target_bindings;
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
  /// `resume_motion`, `start_motion`, `resume_halt`, `retry`,
  /// `continue`, `acknowledge`, `manual_result`, `answer_operator_question`,
  /// `prepare_manual_handover`, `write_runtime_blackboard`,
  /// `reset_runtime_blackboard` (an operator Reset of a persistent key).
  std::string kind;
  CanonicalValue::Object members;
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
  [[nodiscard]] virtual std::variant<RequestRef, TypedError> Send(
      RunId run, LinkId link, OutgoingRequest request, OwnerAnswerSink &sink) = 0;
};

/// EventLoop's owner requests.
class LoopOwnerRequests final : public OwnerRequests {
 public:
  explicit LoopOwnerRequests(EventLoop &loop) : loop_(loop) {}
  std::variant<RequestRef, TypedError> Send(RunId run, LinkId link, OutgoingRequest request,
                                            OwnerAnswerSink &sink) override {
    // Run 0: work outside a run (the envelope's null `program_run_id`).
    return loop_.SendOwnerRequest(run == 0U ? std::nullopt : std::optional<RunId>(run), link,
                                  std::move(request), sink);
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
  std::optional<CanonicalValue::Object> assessment;
  /// The enabled action ids of `wire` (its `actions[].action_id`).
  std::vector<std::string> actions;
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
                       public PublicationFaultSink {
 public:
  RunOwner(RunOwnerSetup setup, OwnerRequests &requests, CommandProgress &progress,
           RunStateSink &state_sink);
  ~RunOwner() override;
  RunOwner(const RunOwner &) = delete;
  RunOwner &operator=(const RunOwner &) = delete;

  /// After EventLoop::OpenRun: the run this owner controls.
  void Attach(Run &run);
  /// F6 `rule_state` of one rule (interrupt_state_mirror.py): its `state`
  /// is written to `interrupt_state.<rule>` when the Program declares it;
  /// null, or a state the mirror does not know (`unknown`, uninstalled),
  /// makes the key unavailable, never `clear`. The cycle owner seeds a new
  /// run with the latest facts; later ones arrive as the run's facts.
  void OnRuleState(std::string_view rule_id, const CanonicalValue::Object *value);
  /// The run's F3 as pushed during its start, before the run opened (the
  /// cycle owner kept it): the scope it starts from.
  void StartFromScope(const CanonicalValue::Object &value) { OnRunScope(value); }
  /// runtime.py `_run_end_with_cell_fault`: a run that did not complete while
  /// the cell was latched ends `cell_fault`, naming the latch's first cause.
  void EndedByCellFault(std::string component_id) { cell_fault_component_ = std::move(component_id); }
  /// active_tcp_mirror.py: a run's store starts from each robot's current
  /// Active TCP (F7, engine-wide, pushed before the run existed).
  void StartFromActiveTcp(const std::function<const CanonicalValue::Object *(const FactKey &)> &latest);
  /// The run's store when it is opened after the owner (the starter opens it
  /// with this owner as its OwnerFrameSender, S2.2).
  void AttachStore(ValueStore &store) { setup_.store = &store; }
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

  // --- Commands (accepted by the cycle owner; applied at the next tick). ---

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
  [[nodiscard]] const std::vector<RecordedStop> &recorded() const noexcept { return recorded_; }
  [[nodiscard]] std::vector<RecoveryOffer> Offers() const;
  /// Per node: idle, running, held, waiting, succeeded, failed, stopped;
  /// a composite (the root included) its own: idle, running, succeeded,
  /// failed (CompositeStatus).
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
  // --- RunObserver. ---
  void OnEvent(const RunEvent &event) override;
  void OnTickStart() override;
  /// Sends the round's one failure-pause Stop (PauseStop).
  void OnTickEnd() override;
  void OnLeafEntered(const NodeAttempt &attempt) override;
  void OnRequestSent(const NodeAttempt &attempt, RequestRef request, std::string_view command,
                     const CanonicalValue::Object &element) override;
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
  void OnAnswer(RequestRef request, const ReceiverAnswer &frame) override;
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
  struct NodeRecord {
    std::uint64_t attempt{};
    bool active{false};
    RequestPhase phase{RequestPhase::kNone};
    std::optional<RequestRef> request;
    std::string command;
    /// The element the node's own request went to (its robot): an owner
    /// recovery of its operation is addressed there.
    std::optional<CanonicalValue::Object> element;
    std::optional<CanonicalValue::Object> assessment_fact;
    /// Whether any F4 assessment for this attempt reported `observed_state_available == true`.
    bool had_observed_state{false};
    std::optional<CanonicalValue::Object> result_value;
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
    LinkId link{LinkId::kExecutionHost};
    OutgoingRequest request;
    /// kOwnerRecovery: the hold revision when the recovery was sent; a newer
    /// Stop meanwhile wins and nothing is released (program_run_owner.py
    /// `_release_failure_hold`: the release is fenced on the captured
    /// revision).
    std::optional<std::uint64_t> hold_revision;
    std::vector<OutgoingRequest> continue_releases;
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
  void ApplySelection(RunCommand command, bool start);
  /// One held node's recovery before a release or a manual handover.
  struct NodeRecovery {
    std::optional<Pending> recovery;
    /// The code that blocks the node, empty when it does not block.
    std::string blocked;
  };
  [[nodiscard]] NodeRecovery RecoveryFor(const std::string &node, std::uint64_t row, const std::string &command_key,
                                         const std::string &reason_text, std::size_t index) const;
  void ApplyResumeHalt(const RunCommand &command);
  void ApplyManualHandover(const RunCommand &command);
  void HandoverProof(std::uint64_t row, const CanonicalValue::Object *answer, std::optional<TypedError> refusal);
  /// A manual handover between its proof read and its end: the request's
  /// held context, its key and reason.
  struct Handover {
    CanonicalValue context;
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
  [[nodiscard]] std::optional<CanonicalValue::Object> OperationFailureRow(const std::string &node,
                                                                          const NodeRecord &record) const;
  void OwnerRecoveryAnswered(const Pending &pending, const CanonicalValue::Object *value,
                             std::optional<TypedError> refusal);
  void ApplyAnswer(const RunCommand &command, const CanonicalValue::Object &question,
                   const std::string &option);
  /// One runtime-control audit event (runtime_controls.py `_event`): the
  /// revision moves, the ring keeps 256, History gets it as a run event.
  void Audit(std::string kind, CanonicalValue::Object facts);
  /// Spec 260: `program_node_mock_simulation`, one per acknowledged Mock
  /// START (`start`: the host's answer), with its applied and inactive rows.
  void RecordMockStart(const std::string &node, const NodeRecord &record, const CanonicalValue &start);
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
  void FrameAnswered(std::uint64_t sequence);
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
    std::optional<OutgoingRequest> request;
  };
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
  [[nodiscard]] std::vector<OutgoingRequest> FailureReleaseRequests(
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
  [[nodiscard]] bool RunEnding() const {
    return RunStateTerminal(state_) || state_ == RunState::kStopping || state_ == RunState::kFinalizing;
  }

  void OnFrame(const LinkFrame &frame);
  void OnRunScope(const CanonicalValue::Object &value);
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
  [[nodiscard]] std::optional<std::string> GroupSettling(const std::string &group) const;
  [[nodiscard]] std::optional<std::string> NodesSettling(const std::vector<std::string> &nodes) const;
  /// One selection's state over its nodes (Groups(), and the built-in `all`).
  [[nodiscard]] GroupState GroupStateOf(const std::vector<std::string> &nodes) const;
  /// `runtime_controls.execution_selections` (B `read_selection_controls`).
  [[nodiscard]] CanonicalValue::Object ExecutionSelections() const;
  void WakeWaiting();
  void Refuse(std::uint64_t row, std::string_view code, std::string message,
              CanonicalValue::Object details = {});
  void Send(Pending pending, const CanonicalValue::Object &element);
  void SetState(RunState state);
  void Changed();
  /// program_run_owner.py `_publish_motion_group_states` (OD-339).
  void PublishMotionGroupStates();
  void UpdateHeldClock();
  /// S2.7: the look-ahead cursor again, from the executing motions (display
  /// state, published with the next change; never in results or History).
  void UpdateLookAhead();
  [[nodiscard]] NodeRecord *Node(std::string_view node);
  [[nodiscard]] const NodeRecord *Node(std::string_view node) const;
  [[nodiscard]] std::optional<std::string> NodeOfRequest(RequestRef request) const;

  RunOwnerSetup setup_;
  OwnerRequests &requests_;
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
  std::optional<CanonicalValue::Object> run_hold_;
  /// The status's `node_status_revision`: moves when a node status changes.
  std::uint64_t node_status_revision_{1U};
  std::map<std::string, std::string, std::less<>> node_statuses_seen_;
  /// The Run's composite revision the shown statuses include.
  std::uint64_t composite_revision_seen_{0U};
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
  /// The runner's Mock pause gate: nothing is sent before the run's first
  /// Mock START (production_ports.py `record_run_paused`).
  bool mock_started_{false};
  /// The last Mock pause snapshot sent (paused, held mask) and its revision.
  std::optional<std::pair<bool, std::vector<std::string>>> mock_pause_sent_;
  std::uint64_t mock_pause_revision_{0U};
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
  std::deque<RunCommand> inbox_;
  std::vector<WaitingCommand> waiting_;
  std::vector<RecordedStop> recorded_;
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
  std::deque<CanonicalValue::Object> audit_;
  std::map<std::string, std::uint64_t, std::less<>> retry_counts_;
  /// An owner retry's recovery request, sent once its O5 check is accepted.
  std::map<std::uint64_t, Pending> owner_after_attention_;
  /// A Retry's `cycle_recovery_action_applied` facts until its release.
  std::map<std::uint64_t, CanonicalValue::Object> retry_audits_;
  /// The held operations' failure rows (`operation_failures`), by node.
  std::map<std::string, CanonicalValue::Object, std::less<>> operation_failures_;
  /// When each running node was first seen running (UTC ns), by node.
  std::map<std::string, std::int64_t, std::less<>> running_since_;
  /// Each wait's last read (attempt, observation with `observed_at_utc_ns`).
  std::map<std::string, std::pair<std::uint64_t, CanonicalValue::Object>, std::less<>> wait_seen_;
  /// F3's latest `scope` value (its `program_held_nodes`, and the
  /// `group_release_block_reasons` and `selection_release_block_reason`
  /// for the group rows).
  std::optional<CanonicalValue::Object> scope_fact_;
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
  /// The command target of each robot's last active-TCP write.
  /// S2.7: the entered leaves, whatever their kind (the look-ahead's
  /// starting points, model §2.4) and the cursor walked from them.
  std::vector<std::string> executing_leaves_;
  std::vector<LookAheadEntry> look_ahead_;
};

}  // namespace manyforge::program_engine
