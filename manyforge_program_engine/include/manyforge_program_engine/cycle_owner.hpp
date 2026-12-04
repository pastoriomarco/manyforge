#pragma once

// The cycle owner (slice S2.4; runner-function account R1, R3, R13, R16,
// R17; RP-05, RP-06, RP-07, RP-08, RP-14, RP-16; OD-144, OD-214, OD-415
// NM-3 and NM-7; rows G.1, G.11, JR-40, MR-86). Runner map:
// manyforge_program_runner/runtime.py (`_runner_command`, `run_command`,
// `_cycle_status_projection`, `start_run`, `reset_cycle`) and
// cycle_journal.py.
//
// One per engine, on the event loop (LoopClient): it takes every operator
// command from P1 on arrival, in the Manager's order (NM-3: no intake
// bound), keeps the cycle state and the command rows, owns the runs' run
// owners, publishes the control state, and keeps the cycle journal.
//
// - Cycle states (control state v5 drops `recovery_required`, R2):
//   idle_after_reset, starting, running, resetting, terminal_awaiting_reset.
// - Commands: one at a time (OD-144, G.11): a command that meets another in
//   progress is refused at once (`execution_control_ingress_busy`; the same
//   key in progress: `execution_control_command_in_progress`); neither is a
//   row. A command is a row from its acceptance to its end; its reply is
//   sent at acceptance (OD-214), which for a run command is the run owner's
//   first step or its refusal at the next tick start (as the runner's tick
//   intent answered). Each step is published. The last 8 ended rows are
//   kept. A resent key gets its kept row or its refusal back (R3).
// - Run start: `open_run` on L1, then the run is opened on the loop. A Stop
//   during `starting` is kept as an in-memory "stop requested" flag and
//   applied once the run is open (JR-40).
//   OWED (reported): the run-start reads from the Manager (O21, R13: the
//   readiness, the applied selection, the node environment) and the cell
//   claim are S2.5's and S1.8's; RunStarter carries what they give.
// - Reset (R1, RP-14): phases stopping, settling, restoring_scene,
//   restoring_position, releasing, then idle_after_reset; options
//   reload_initial_scene, reset_robot_position, reset_stored_values, all off
//   by default. A failed phase leaves terminal_awaiting_reset with the typed
//   cause.
// - Status (R17, contract §6; OD-467 (f)): the control state v6 frame with
//   the run status v8, built when something changed and the loop has
//   nothing left to run (at the end of the turn after which it goes idle,
//   after the turns' requests were sent), into the read model P1's reads
//   answer from (StatusSink::Update); a command's reply builds it first
//   when its row changed (OD-467 (1)). On P2 a state
//   transition is sent at once; a change of progress alone (a running
//   wait's read value) is sent at once, then at most every 50 ms (NM-7 as
//   refined by OD-467 (f), StatusRate).
// - The cycle journal (OD-419, R16): its own writer, memory first.

#include "manyforge_program_engine/cycle_journal.hpp"
#include "manyforge_program_engine/applied_reads.hpp"
#include "manyforge_program_engine/cell_value_source.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/history_records.hpp"
#include "manyforge_program_engine/model_link.hpp"
#include "manyforge_program_engine/model_requests.hpp"
#include "manyforge_program_engine/node_preview.hpp"
#include "manyforge_program_engine/request_keys.hpp"
#include "manyforge_program_engine/run_owner.hpp"
#include "manyforge_program_engine/scene_preparation.hpp"
#include "manyforge_program_engine/status_rate.hpp"
#include "manyforge_program_engine/stored_value_commands.hpp"

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

enum class CycleState : std::uint8_t {
  kIdleAfterReset,
  kStarting,
  kRunning,
  kResetting,
  kTerminalAwaitingReset,
};
[[nodiscard]] std::string_view CycleStateName(CycleState state) noexcept;

/// The P1 server's reply side (S2.5): a memory hand-off, never a wait.
class CommandReplies {
 public:
  virtual ~CommandReplies() = default;
  /// The reply of an accepted command (its row as it is then).
  virtual void Accepted(std::uint64_t reply_id, CanonicalValue::Object row) = 0;
  /// A refusal at acceptance (no row is kept unless it was accepted).
  virtual void Refused(std::uint64_t reply_id, TypedError refusal) = 0;
  /// The value of a read the loop answers (`node_availability`).
  virtual void Answered(std::uint64_t reply_id, CanonicalValue value) = 0;
};

/// The values P1's reads answer from, published by the loop (a pointer swap
/// under a leaf lock: SurfaceState): `runtime_blackboard` (the run's
/// `manyforge.program_runtime_blackboard_values.v1`) and `persistent_values`
/// (`manyforge.persistent_key_values.v3`), each null while unknown.
class ValuesSink {
 public:
  virtual ~ValuesSink() = default;
  virtual void PublishValues(CanonicalValue::Object values) = 0;
};

/// One status publication: the `program_cycle` frame (control state v6,
/// exactly `ProgramCycleFrameDTO`'s members) and the Kernel cycle facts of
/// the same instant (KernelCycleStatus: the six members P3 projects, among
/// them `accepted_reset`, which the frame may not carry). Built together on
/// the loop and handed over as one immutable value, so the two never
/// disagree.
struct CycleFrame {
  /// An object.
  CanonicalValue program_cycle;
  CanonicalValue::Object kernel_cycle_status;
};

/// The status's two hand-offs (S2.5; OD-467 (f)), both on the loop, both
/// memory only.
class StatusSink {
 public:
  using Frame = std::shared_ptr<const CycleFrame>;
  virtual ~StatusSink() = default;
  /// The read model: the frame after the turns' changes, before anything (a
  /// command's reply, P1's reads) observes them.
  virtual void Update(Frame frame) = 0;
  /// P2: `frame` (the newest Update) to send; it replaces one not yet
  /// written (newest wins).
  virtual void Send(Frame frame) = 0;
};

/// What a change of the frame is on P2 (OD-467 (f)).
enum class StatusChange : std::uint8_t {
  kNone,
  /// Only progress moved: `run.node_wait_values` (each running wait's last
  /// read value and the time it was read).
  kProgress,
  /// Anything else: the cycle's state, phase, rows, revisions, the named
  /// run and its state, node statuses, holds, offers, the Kernel facts.
  kTransition,
};
[[nodiscard]] StatusChange ClassifyStatusChange(const CycleFrame &previous, const CycleFrame &next);

/// What S2.5 and S2.7 give a run start: the captured Program read into the
/// owner's and the tree's setup. The starter keeps what it built (the store,
/// the leaf factory) until Release.
class RunStarter {
 public:
  virtual ~RunStarter() = default;
  struct Described {
    RunOwnerSetup owner;
    /// `open_run`'s members (`register_program_run_capture`'s identities).
    CanonicalValue::Object open_run;
  };
  /// The captured Program from the Applied Program (`applied_selection`'s
  /// value, identities only, with the artifacts it names: `program` and
  /// `program_binding` replaced by the artifacts' roots (`applied_program
  /// {program_revision}`, `applied_binding {program_binding_id}`) and
  /// `retained_model_map` set to the `retained_model_map {retained_bundle_id}`
  /// read (decode it with DecodeRetainedModelMap and derive the frame facts
  /// with EngineProgramFrameFacts, retained_model_map.hpp)) and the node
  /// environment
  /// (`node_environment`'s value), all read on L2 (S2.7: build_applied_program_run_admission; a `rules.set_active`
  /// naming a rule the Deployment lacks is refused `rule_unknown` here).
  [[nodiscard]] virtual std::variant<Described, TypedError> Describe(
      RunId run, const CanonicalValue::Object &members, const CanonicalValue::Object &applied,
      const CanonicalValue::Object &node_environment) = 0;
  /// S2.2: the stored-values register reconciled with the Applied Program
  /// (`register.Reconcile`), before the claim and again after it; a refusal
  /// refuses the Run (runtime.py `_reconcile_persistent_keys`). Build then
  /// opens the store with the values `register.Restore` gives.
  [[nodiscard]] virtual std::optional<TypedError> ReconcileStoredValues(
      const CanonicalValue::Object &applied) = 0;
  /// S2.7: the run start's admission facts, right before Build: the host's
  /// `targets` read (its `identity` and target inventory: the gripper
  /// descriptors, the publication generation) and the cell claim's receipt.
  virtual void Admitted(RunId run, const CanonicalValue::Object &targets,
                        const CanonicalValue::Object &claim) {
    static_cast<void>(run);
    static_cast<void>(targets);
    static_cast<void>(claim);
  }
  /// The tree's setup; `owner` is the run's owner (the leaves' sinks, the
  /// hold gate, the observer are set by the cycle owner). The starter opens
  /// the run's ValueStore with `owner` as its OwnerFrameSender and its
  /// publisher with `owner` as its PublicationFaultSink, then calls
  /// `owner.AttachStore(store)` (S2.2).
  /// `keys`: the engine's one class 1 key counter, for the leaves'
  /// NodeActionFactory (required).
  [[nodiscard]] virtual std::variant<RunSetup, TypedError> Build(RunId run, RunOwner &owner,
                                                                 RunnerKeyMinter &keys) = 0;
  /// Reset with `reset_stored_values`: every persistent key to its initial
  /// value (S2.2 PersistentRegister::ResetToInitial; memory first).
  /// `applied`: the committed Applied selection with its artifacts (the
  /// run's, or read for an idle Reset), as runtime.py reads the committed
  /// projection; a refusal is `program_cycle_reset_persistent_keys_failed`
  /// with `cause_code`.
  [[nodiscard]] virtual std::optional<TypedError> ResetStoredValues(
      RunId run, const CanonicalValue::Object &applied) = 0;
  virtual void Release(RunId run) = 0;
  /// P1's `node_availability` (runtime.py `node_availability`): the join of
  /// the Applied Program (`applied` as Describe gets it) with the node
  /// environment and the owners' availability
  /// (`build_applied_program_run_admission`, `project_node_execution_availability`):
  /// the `availability` member of `manyforge.program_node_availability.v2`.
  /// `targets`: the host's L1 `targets` reply, nullopt when it did not answer
  /// (the host ports' owner fact).
  [[nodiscard]] virtual std::variant<CanonicalValue, TypedError> NodeAvailability(
      const CanonicalValue::Object &applied, const CanonicalValue::Object &node_environment,
      const std::optional<CanonicalValue::Object> &targets) {
    static_cast<void>(applied);
    static_cast<void>(node_environment);
    static_cast<void>(targets);
    TypedError error;
    error.code = "program_node_availability_incompatible";
    error.message = "the Program engine cannot read a captured Program yet (S2.7)";
    return error;
  }
  /// RP-11 P1 `preview_node_correction` (runtime.py): the reply
  /// (`manyforge.program_node_correction_preview_intent.v3`) for one node
  /// of run `run`, effect-free: the capture's identities first
  /// (`program_node_preview_identity_stale`), then `held` (the run owner
  /// holds that exact attempt; else `program_node_preview_attempt_stale`),
  /// then the preview (node_preview.hpp). The cycle owner checks the host's
  /// identity after (`_require_captured_deployment`).
  [[nodiscard]] virtual std::variant<CanonicalValue::Object, TypedError> PreviewNodeCorrection(
      RunId run, std::uint64_t run_revision, bool held, const NodePreviewRequest &request) {
    static_cast<void>(run);
    static_cast<void>(run_revision);
    static_cast<void>(held);
    static_cast<void>(request);
    TypedError error;
    error.code = "program_runner_unavailable";
    error.message = "the Program engine cannot preview a node correction here";
    return error;
  }
};

class CycleOwner final : public LoopClient,
                         public CommandProgress,
                         public RunStateSink,
                         public OwnerAnswerSink,
                         public ScenePreparationSink {
 public:
  CycleOwner(const MonotonicClock &clock, EventLoop &loop, OwnerRequests &requests,
             RunStarter &starter, CommandReplies &replies, StatusSink &status, CycleJournal &journal,
             SceneTargetSource &scene_targets);
  /// S2.5: the History producer (run started and finished, every attempt,
  /// every Reset's outcome, on P4) and the stored-value commands (the
  /// register and the Applied Program's stored-value facts). Each may be
  /// null: History is then not recorded, and the stored-value commands are
  /// refused, typed.
  void SetHistory(HistoryRecorder *history) noexcept { history_ = history; }
  /// The runner fault a run's publication fault latches (EngineLiveness).
  void SetFaultLatch(PublicationFaultLatch *latch) noexcept {
    fault_latch_ = latch;
    if (cell_source_ != nullptr)
      cell_source_->SetFaultLatch(latch);
  }
  /// L3 (S2.6): connected at the first run start whose Program has an
  /// `assistant.*` node (ModelLinkPort::ConnectFor).
  void SetModelLink(ModelLinkPort &link) noexcept { model_link_ = &link; }
  /// Where the values P1's reads answer from are published (SurfaceState).
  void SetValuesSink(ValuesSink *sink) {
    values_sink_ = sink;
    PublishValues();
  }
  /// With both, the between-runs value source (cell_value_source.hpp) is
  /// built; `log` names its failures.
  void SetStoredValues(PersistentRegister *stored, AppliedValueSource *applied, LogSink *log = nullptr);
  /// Startup: the between-runs value source of an already Applied Program
  /// (runtime.py `_establish_startup_bbkey_source`); later ones follow each
  /// Apply notice and each Reset.
  void EstablishBetweenRunsSource();
  /// The between-runs value source (null without the stored values).
  [[nodiscard]] const CellValueSource *between_runs_source() const noexcept { return cell_source_.get(); }
  ~CycleOwner() override;

  [[nodiscard]] CycleState state() const noexcept { return state_; }
  [[nodiscard]] std::uint64_t cycle_generation() const noexcept { return generation_; }
  [[nodiscard]] RunOwner *run_owner() noexcept { return owner_.get(); }
  /// The publication as it would be made now: the control state v6 frame,
  /// exactly program_cycle.py `ProgramCycleFrameDTO`'s members (the
  /// cycle's, then the run's revisions, `run` (run status v8),
  /// `runtime_controls`, `recovery_offer` and `run_end`), flat, as P2's
  /// `program_cycle` value; with KernelCycleStatus of the same instant.
  [[nodiscard]] CycleFrame Frame() const;
  /// The current frame as the read model's first and P2's first frame (at
  /// startup, before any socket answers).
  void PublishInitial();

  // --- LoopClient. ---
  void OnOperatorCommand(OperatorCommand command) override;
  void OnUnroutedRunFact(RunId run, const engine_link::Fact &fact) override;
  void OnGlobalFact(const engine_link::Fact &fact) override;
  void OnTurnEnd() override;
  [[nodiscard]] std::optional<Nanoseconds> Deadline() const override;

  // --- CommandProgress (the run owner's steps). ---
  void OnStep(std::uint64_t row, std::string_view step) override;
  void OnEnded(std::uint64_t row, std::optional<TypedError> refusal) override;

  // --- RunStateSink. ---
  void OnRunChanged(RunId run) override;
  void OnRunEnded(RunId run, RunState state) override;
  void OnFailureHoldReleased(RunId run, const std::string &node, std::uint64_t attempt,
                             std::optional<std::uint64_t> command_row) override;

  // --- ScenePreparationSink (RP-09). ---
  void OnSceneStep(std::string_view step) override;
  void OnScenePrepared(std::variant<CanonicalValue::Object, TypedError> outcome) override;

  // --- OwnerAnswerSink (open_run and the Reset's requests). ---
  void OnAnswer(RequestRef request, const ReceiverAnswer &frame) override;
  void OnLinkLost(RequestRef request, const LinkLost &lost) override;

 private:
  /// OD-455: F8's cell latch; its rise saves the active run's flight recorder.
  void OnCellLatch(const CanonicalValue::Object &cell);
  /// What a Reset's reload left (runtime.py `_reset_of_thread.scene`, the
  /// Reset History row's members, OD-305).
  struct ResetScene {
    std::optional<std::string> program_revision;
    std::optional<std::string> applied_record_digest;
    std::optional<std::uint64_t> scene_revision_id;
    std::optional<std::string> scene_content_hash;
  };
  struct Row {
    std::uint64_t id{};
    std::uint64_t reply_id{};
    std::string kind;
    std::string request_key;
    /// UTC ns (WallNow).
    std::optional<Nanoseconds> accepted_at;
    std::string step;
    bool replied{false};
    std::optional<Nanoseconds> finished_at;
    std::optional<TypedError> refusal;
    /// Refused before its acceptance: a resent key gets the refusal back.
    bool refused_at_acceptance{false};
    /// A command whose reply carries a result (the scene preparation).
    std::optional<CanonicalValue::Object> result;
    /// A Reset's request members, for its History outcome.
    std::optional<CanonicalValue::Object> reset_members;
    /// The run whose `program_run_id` a Reset row's outcome names.
    std::optional<RunId> reset_run;
    /// An offer's `reset_cycle` (an `apply_recovery_action` row): the key of
    /// the Reset it nests.
    std::string nested_reset_key;
    /// A stored-value edit routed to the live run: completed in the
    /// journal when the run ends the row.
    bool persistent_request{false};
    /// Refused after its acceptance with no effect (runtime.py
    /// `_CommandRow.rejected`): its end is `refused`, not `failed`.
    bool rejected{false};
    /// A Reset whose reload verified the scene: what it left.
    std::optional<ResetScene> reset_scene;
    /// The code beneath a failed Reset's error when it is not its details'
    /// `cause_code` (the scene preparation failure a reload failure was
    /// raised from), for its History row.
    std::optional<std::string> reset_cause_code;
  };
  enum class SceneFor : std::uint8_t { kCommand, kReset };
  /// R13: the steps of a run start (runtime.py `start_run`).
  enum class StartStep : std::uint8_t {
    kApplied,
    /// The artifacts the selection names, read by identity (S1.10b:
    /// `applied_program`, `applied_binding`; content-addressed, so no race
    /// with an Apply).
    kAppliedProgram,
    kAppliedBinding,
    /// `retained_model_map {retained_bundle_id}`: the frame facts' source.
    kModelMap,
    /// `manager_graph` (L2): the component simulator dependencies the
    /// Describe's simulator check reads (`applied.manager_graph`).
    kManagerGraph,
    kEnvironment,
    kReadiness,
    kTargets,
    kClaim,
    kReapplied,
    kCapture,
  };
  enum class Phase : std::uint8_t {
    kNone,
    kOpening,
    kStopping,
    kSettling,
    kRestoringScene,
    kRestoringPosition,
    kReleasing,
  };

  void StartRun(Row &row, const OperatorCommand &command);
  void StartReset(Row &row, const OperatorCommand &command);
  void StartScenePreparation(Row &row, const OperatorCommand &command);
  void StartStoredValueCommand(Row &row, StoredValueCommand::Action action,
                               const OperatorCommand &command);
  /// P1's `node_availability`: a read, not a row (no busy refusal).
  void StartNodeAvailability(OperatorCommand command);
  /// P1's `preview_node_correction` (RP-11): a read, not a row; answered
  /// from the run's memory, then the host's `targets` identity (an owner
  /// request; the loop never waits).
  void StartNodePreview(OperatorCommand command);
  void NodeAvailabilityDone(std::uint64_t read, std::uint64_t reply_id,
                            const CanonicalValue::Object &identities,
                            std::variant<AppliedReads::Result, TypedError> outcome);
  /// The values P1's `read_runtime_blackboard` and `read_persistent_values`
  /// answer from (published with each status frame).
  void PublishValues();
  void StoredValueDone(std::uint64_t row, StoredValueCommand::Outcome outcome);
  /// What the between-runs source decides with (CellValueSource::Context).
  [[nodiscard]] CellContext BetweenRunsContext() const;
  void RecordReset(const Row &row, const std::optional<TypedError> &refusal);
  void StartScene(ScenePreparation::Options options, SceneFor purpose);
  void ResetNext();
  void ResetFailed(TypedError cause);
  /// The scene preparation failure the cycle carries: `failure_` itself, or
  /// the one nested beneath it.
  [[nodiscard]] std::optional<TypedError> SceneFailure() const;
  /// `failure_` as the status and the journal show it.
  [[nodiscard]] CanonicalValue FailureValue() const;
  /// runtime.py `_command_end`: succeeded, refused, failed or unknown.
  [[nodiscard]] static std::string_view RowOutcome(const Row &row, const std::optional<TypedError> &refusal);
  /// An idle Reset refused before any effect: the cycle stays Idle (runtime.py
  /// `_reset_idle_cycle` 7130-7133, 7167-7171; S2.8).
  void IdleResetRefused(TypedError cause);
  void FinishReset();
  void Opened();
  void StartAnswer(const CanonicalValue::Object &value);
  void StartRefused(TypedError refusal);
  /// A failure after the claim: `program_run_started_then_failed` (runtime.py).
  [[nodiscard]] TypedError StartedThenFailed(TypedError cause) const;
  void Claim();
  void AcquireResetClaim();
  [[nodiscard]] CanonicalValue::Object ResetPositionStatus() const;
  [[nodiscard]] CanonicalValue::Object KernelCycleStatus() const;
  /// The request sent, or none (its refusal handled).
  std::optional<RequestRef> SendCycleRequest(LinkId link, CanonicalValue::Object element, std::string command,
                                             CanonicalValue::Object members);
  /// The Reset's own Program Reset claim released (runtime.py
  /// `_release_reset_effect_claim`).
  void ReleaseResetClaim();
  /// The run's cell claim released, settlement `explicit_reset` (after the
  /// host closed the run).
  void ReleaseRunClaim();
  /// Every global rule back to its start state, its answer awaited by
  /// nothing (runtime.py `_reset_rule_activation`: a failure is only logged).
  void ResetRuleActivation();
  [[nodiscard]] Row *Current();
  [[nodiscard]] Row *Find(std::uint64_t row);
  void Accept(Row &row, std::string_view step);
  void End(Row &row, std::optional<TypedError> refusal);
  [[nodiscard]] static CanonicalValue::Object View(const Row &row);
  /// UTC ns for the rows' times.
  [[nodiscard]] Nanoseconds WallNow() const;
  /// A row as the frame's `runner_commands` show it (program_cycle.py
  /// `RunnerCommandRowDTO`).
  [[nodiscard]] static CanonicalValue::Object StatusRow(const Row &row);
  [[nodiscard]] bool Allowed(std::string_view kind) const;
  void SetState(CycleState state);
  /// Something changed: the journal row, and the change marked
  /// (`dirty_`); the status follows at BuildStatus.
  void Changed();
  /// When something changed since the last build (OD-467 (f)): the frame
  /// built once, into the read model, and to P2: a transition at once,
  /// progress alone within NM-7's window. At the end of a turn after which
  /// no run is ready (the loop goes idle), and before an accepted command's
  /// reply (OD-467 (1)).
  void BuildStatus();
  /// `frame_` and the values to P2.
  void Send();
  /// An accepted command's reply (to `reply_id`: a resent key's reply is
  /// another), after the read model shows its row (BuildStatus).
  void ReplyAccepted(std::uint64_t reply_id, const Row &row);
  void Journal();

  const MonotonicClock &clock_;
  EventLoop &loop_;
  OwnerRequests &requests_;
  RunStarter &starter_;
  CommandReplies &replies_;
  StatusSink &status_;
  CycleJournal &journal_;
  SceneTargetSource &scene_targets_;
  /// The engine's one class 1 key counter (request_keys.hpp).
  RunnerKeyMinter keys_;
  std::unique_ptr<ScenePreparation> scene_;
  SceneFor scene_for_{SceneFor::kCommand};
  StatusRate rate_;
  /// The read model's frame (the newest Update).
  StatusSink::Frame frame_;
  CycleState state_{CycleState::kIdleAfterReset};
  std::uint64_t generation_{1U};
  /// Accepted failure-hold releases not yet journaled: each advances the
  /// execution-control revision once (S2.8).
  std::uint64_t pending_release_advances_{0U};
  /// The cycle row's lifecycle command and its causal key (cycle_journal.py:
  /// `program_run` from the claim, `program_reset` from an effectful Reset,
  /// cleared when that Reset publishes or the acquire is refused; the key
  /// is set with them and otherwise kept). Recovery and Stop commands leave
  /// both as they are.
  std::optional<std::string> lifecycle_kind_;
  std::optional<std::string> causal_key_;
  /// Their values before an idle Reset that is refused before any effect.
  std::optional<std::string> refused_reset_kind_;
  std::optional<std::string> refused_reset_key_;
  std::optional<RunId> run_;
  /// OD-429: the run's starting scope, from its `open_run` answer, until the
  /// run's owner takes it.
  std::optional<CanonicalValue::Object> start_scope_;
  std::unique_ptr<RunOwner> owner_;
  std::optional<TypedError> failure_;
  /// The scene preparation's failure a later failure keeps beneath it
  /// (cycle_journal.py `prior_scene_preparation_failure`): kept across a
  /// Reset that does not reload, cleared by a completed reload.
  std::optional<TypedError> prior_scene_failure_;
  bool stop_requested_{false};
  /// Whether this cycle's Reset containment Stop already settled (runtime.py ~7584).
  bool reset_containment_settled_{false};
  /// Host `close_run` in flight during Reset `kSettling`: it retires the
  /// run's terminal Kernel operations before the Reset's effects (runtime.py
  /// 7700-7707 `reset_run`; the Kernel refuses the position reset while one is
  /// resident); its answer moves the Reset on.
  std::optional<RequestRef> host_close_run_;
  /// The host closed this cycle's run (a later Reset of the same run does
  /// not close it again; the claims are released only after it).
  bool host_run_closed_{false};
  /// The Reset's containment Stop: its answer settles the containment and is
  /// never one of the releases, however late it arrives.
  std::optional<RequestRef> reset_stop_;
  Phase phase_{Phase::kNone};
  /// The Reset's accepted options.
  bool reload_initial_scene_{false};
  bool reset_robot_position_{false};
  bool reset_stored_values_{false};
  // The idle Reset's Program Reset claim (runtime.py
  // `_acquire_reset_effect_claim`, 6902-6958) and its accepted occurrence
  // (`_accepted_reset_context`, 6718-6736).
  std::string reset_request_key_;
  std::string reset_payload_digest_;
  std::optional<CanonicalValue::Object> reset_claim_;
  std::optional<CanonicalValue::Object> reset_claim_intent_;
  /// The run start's claim intent: only a claim of it is the start's.
  std::optional<CanonicalValue::Object> start_claim_intent_;
  bool reset_claim_pending_{false};
  /// S2.8: an idle Reload reads the Applied selection before its claim
  /// (runtime.py 7088-7101): the read is in flight / was made.
  bool applied_check_pending_{false};
  /// An idle Reset with `reset_stored_values`: the Applied selection and its
  /// artifacts, read once before the register's reset (runtime.py
  /// `_committed_projection`).
  std::unique_ptr<AppliedReads> reset_reads_;
  std::optional<CanonicalValue::Object> reset_applied_;
  bool applied_checked_{false};
  /// F19's `expected_deployment_identity` at the Reset's acceptance.
  std::optional<CanonicalValue::Object> expected_deployment_identity_;
  // R13: the run start's state.
  StartStep start_step_{StartStep::kApplied};
  CanonicalValue::Object start_members_;
  /// `applied_selection`'s value (identities only), as read before the claim.
  CanonicalValue::Object applied_selection_;
  /// The selection with its artifacts (applied_reads.hpp's shape).
  CanonicalValue::Object applied_;
  CanonicalValue::Object node_environment_;
  /// The Deployment's installed rules and the keys each reads, from F6
  /// (`rule_state`, "the rule catalog at install"): `applied.rule_catalog`
  /// at Describe (rule_unknown, the value-write default, interrupt_state.*).
  std::map<std::string, CanonicalValue, std::less<>> rule_catalog_;
  /// The host's `targets` read of the run start (RunStarter::Admitted).
  CanonicalValue::Object targets_;
  std::optional<RunStarter::Described> described_;
  /// The cell claim of the run (`cell_admission_acquire`'s `claim`).
  std::optional<CanonicalValue::Object> claim_;
  /// The run's terminal reference (OD-139: the digest of its terminal run
  /// snapshot), the Reset's settlement evidence.
  std::optional<std::string> terminal_reference_;
  bool active_tcp_reset_pending_{false};
  std::size_t releases_left_{0U};
  /// Requests whose answers nothing waits for (the rule resets): their late
  /// answers never reach another phase.
  std::set<RequestRef> unawaited_;
  HistoryRecorder *history_{nullptr};
  /// F8's `cell_latch.latched` as last pushed (OD-455: its rise saves the
  /// active run's flight recorder).
  bool cell_latched_{false};
  PublicationFaultLatch *fault_latch_{nullptr};
  ModelLinkPort *model_link_{nullptr};
  /// The run's model context (S2.6), built at the environment step.
  std::optional<ModelRunContext> model_context_;
  PersistentRegister *stored_values_{nullptr};
  AppliedValueSource *applied_values_{nullptr};
  std::unique_ptr<StoredValueCommand> stored_command_;
  /// The cell-level value source between runs (S2.2).
  std::unique_ptr<CellValueSource> cell_source_;
  /// The Applied Program's stored-value facts last read (for the values
  /// view between commands).
  std::optional<AppliedValues> last_applied_values_;
  ValuesSink *values_sink_{nullptr};
  /// In-flight `node_availability` reads, by their own number.
  std::map<std::uint64_t, std::unique_ptr<AppliedReads>> availability_reads_;
  /// In-flight preview deployment checks (the host's `targets`), by number.
  std::map<std::uint64_t, std::unique_ptr<OwnerAnswerSink>> preview_checks_;
  std::vector<std::unique_ptr<OwnerAnswerSink>> ended_checks_;
  std::uint64_t next_read_{1U};
  /// Reads already answered, released at the next turn end (a read ends
  /// from inside its own answer).
  std::vector<std::unique_ptr<AppliedReads>> ended_reads_;
  std::optional<Row> current_;
  std::deque<Row> ended_;
  /// OD-457: a failure hold an operator command released (`failure_releases`):
  /// the run, the held node attempt (none: a Reset released all the run's
  /// holds) and the operator's request key (an offer's nested Reset: the
  /// offer action's own key). Newest first, kMaximumFailureReleases kept.
  struct FailureRelease {
    RunId run{};
    std::optional<std::string> node;
    std::uint64_t attempt{};
    std::string request_key;
  };
  std::deque<FailureRelease> failure_releases_;
  void RecordFailureRelease(FailureRelease release);
  std::uint64_t next_row_{1U};
  /// A change not yet in the read model (Changed()).
  bool dirty_{false};
};

/// The kept ended command rows (RP-05, `MAXIMUM_ENDED_COMMAND_ROWS`).
inline constexpr std::size_t kMaximumEndedCommandRows = 8U;
/// The kept operator failure-hold releases (OD-457), bounded as the rows.
inline constexpr std::size_t kMaximumFailureReleases = 8U;

}  // namespace manyforge::program_engine
