#pragma once

// The cycle owner (slice S2.4; runner-function account R1, R3, R13, R16,
// R17; RP-05, RP-06, RP-07, RP-08, RP-14, RP-16; OD-144, OD-214, OD-415
// NM-3 and NM-7; rows G.1, G.11, JR-40, MR-86). Runner map:
// manyforge_program_runner/runtime.py (`_runner_command`, `run_command`,
// `_cycle_status_projection`, `start_run`, `reset_cycle`).
//
// One per engine, on the event loop (LoopClient): it takes every operator
// command from P1 on arrival, in the Manager's order (NM-3: no intake
// bound), keeps the cycle state and the command rows, owns the runs' run
// owners, and publishes the control state.
//
// - Cycle states (control state v5 drops `recovery_required`, R2):
//   idle_after_reset, starting, running, resetting, terminal_awaiting_reset.
// - Commands: one at a time (OD-144, G.11): a command that meets another in
//   progress is refused at once (`execution_control_ingress_busy`; the same
//   key in progress: `execution_control_command_in_progress`); neither is a
//   row. A command is a row from its acceptance to its end; its reply is
//   sent at acceptance (OD-214), which for a run command is the run owner's
//   first step or its refusal, applied at arrival (OD-470 (aw) B6). Each step is published. The last 8 ended rows are
//   kept. A resent key gets its kept row or its refusal back (R3).
// - Run start: `open_run` on L1, then the run is opened on the loop. A Stop
//   during `starting` is kept as an in-memory "stop requested" flag and
//   applied once the run is open (JR-40).
//   OWED (reported): the run-start reads from the Manager (O21, R13: the
//   readiness, the applied selection, the node environment) and the cell
//   claim are S2.5's and S1.8's; RunStarter carries what they give.
// - Reset (R1, RP-14): phases stopping, settling, restoring_scene,
//   restoring_position, releasing, then idle_after_reset. An idle Reset
//   (OD-563) keeps the cycle as it is through its checks, then enters
//   restoring_scene or restoring_position; the stored values alone never
//   leave Idle. Options
//   reload_initial_scene, reset_robot_position, reset_stored_values, all off
//   by default. A failed phase leaves terminal_awaiting_reset with the typed
//   cause.
// - Status (R17, contract §6; OD-467 (f)): the control state v7 frame with
//   the run status v9, built when something changed and the loop has
//   nothing left to run (at the end of the turn after which it goes idle,
//   after the turns' requests were sent), as P2's delta (StatusPublisher:
//   the state itself is what P1's reads answer from); a command's reply
//   publishes it first when its row changed (OD-467 (1)). On P2 a state
//   transition is sent at once; a change of progress alone (a running
//   wait's read value) is sent at once, then at most every 50 ms (NM-7 as
//   refined by OD-467 (f), StatusRate).
// - No cycle journal (OD-498 (b), OD-487 item 4): the Kernel journal records
//   the effects; the stored-value dedup and `execution_control_revision` are
//   this owner's memory.

#include "manyforge_program_engine/applied_reads.hpp"
#include "manyforge_program_engine/cell_value_source.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/history_records.hpp"
#include "manyforge_program_engine/model_link.hpp"
#include "manyforge_program_engine/model_requests.hpp"
#include "manyforge_program_engine/node_preview.hpp"
#include "manyforge_program_engine/request_keys.hpp"
#include "manyforge_program_engine/rule_catalog.hpp"
#include "manyforge_program_engine/run_owner.hpp"
#include "manyforge_program_engine/scene_preparation.hpp"
#include "manyforge_program_engine/status_rate.hpp"
#include "manyforge_program_engine/status_stream.hpp"
#include "manyforge_program_engine/stored_value_commands.hpp"

#include <manyforge_link_schema/p1_generated.h>

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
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

/// The P1 server's reply side (below CycleOwner: it names its rows).
class CommandReplies;

/// One status publication: the `program_cycle` frame (control state v7,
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

/// What S2.5 and S2.7 give a run start: the captured Program read into the
/// owner's and the tree's setup. The starter keeps what it built (the store,
/// the leaf factory) until Release.
class RunStarter {
 public:
  virtual ~RunStarter() = default;
  struct Described {
    RunOwnerSetup owner;
    /// `open_run`'s `route_capacity` (the run's routes; the other members
    /// are the start's identities, set by the cycle owner).
    std::uint32_t route_capacity{0U};
  };
  /// The captured Program from the Applied Program (`applied_selection`'s
  /// value, identities only, with the artifacts it names: `program` and
  /// `program_binding` replaced by the artifacts' roots (`applied_program
  /// {program_revision}`, `applied_binding {program_binding_id}`) and
  /// `program_frame_facts` set to the Manager's `program_frame_facts` read
  /// (OD-470 (x)) and the node environment
  /// (`node_environment`'s value), all read on L2 (S2.7: build_applied_program_run_admission; a `rules.set_active`
  /// naming a rule the Deployment lacks is refused `rule_unknown` here).
  /// `request`: the start_run command's members. `rule_catalog`: the Applied
  /// Deployment's rule catalog of the publication the run starts on (F8,
  /// OD-650 round 4).
  [[nodiscard]] virtual std::variant<Described, TypedError> Describe(
      RunId run, const StartRunRequest &request, const AppliedProgram &applied,
      const AppliedRuleCatalog &rule_catalog) = 0;
  /// S2.2: the stored-values register reconciled with the Applied Program
  /// (`register.Reconcile`), before the claim and again after it; a refusal
  /// refuses the Run (runtime.py `_reconcile_persistent_keys`). Build then
  /// opens the store with the values `register.Restore` gives.
  [[nodiscard]] virtual std::optional<TypedError> ReconcileStoredValues(const AppliedProgram &applied) = 0;
  /// S2.7: the run start's admission facts, right before Build: the host's
  /// `targets` read (its `identity` and target inventory: the gripper
  /// descriptors, the publication generation), the cell claim's receipt and
  /// the host's capacities from the `cell` fact of that publication (OD-510
  /// (6)).
  virtual void Admitted(RunId run, const link::TargetsReply &targets, const link::CellAdmissionClaim &claim,
                        const link::HostRuntimeCapacities &capacities) {
    static_cast<void>(run);
    static_cast<void>(targets);
    static_cast<void>(claim);
    static_cast<void>(capacities);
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
      RunId run, const AppliedProgram &applied) = 0;
  virtual void Release(RunId run) = 0;
  /// P1's `node_availability` (runtime.py `node_availability`): the join of
  /// the Applied Program (`applied` as Describe gets it) with the node
  /// environment and the owners' availability
  /// (`build_applied_program_run_admission`, `project_node_execution_availability`):
  /// the `availability` member of `manyforge.program_node_availability.v2`.
  /// `targets`: the host's L1 `targets` reply, nullopt when it did not answer
  /// (the host ports' owner fact).
  [[nodiscard]] virtual std::variant<CanonicalValue, TypedError> NodeAvailability(
      const AppliedProgram &applied, const KeptFact *targets) {
    static_cast<void>(applied);
    static_cast<void>(targets);
    return TypedError::Make("program_node_availability_incompatible", link::ErrorReason::capture_unreadable_yet);
  }
  /// RP-11 P1 `preview_node_correction` (runtime.py): the reply
  /// (`manyforge.program_node_correction_preview_intent.v3`) for one node
  /// of run `run`, effect-free: the capture's identities first
  /// (`program_node_preview_identity_stale`), then `held` (the run owner
  /// holds that exact attempt; else `program_node_preview_attempt_stale`),
  /// then the preview (node_preview.hpp). The cycle owner checks the host's
  /// identity after (`_require_captured_deployment`).
  [[nodiscard]] virtual std::variant<NodePreviewReply, TypedError> PreviewNodeCorrection(
      RunId run, std::uint64_t run_revision, bool held, const NodePreviewRequest &request) {
    static_cast<void>(run);
    static_cast<void>(run_revision);
    static_cast<void>(held);
    static_cast<void>(request);
    return TypedError::Make("program_runner_unavailable", link::ErrorReason::node_correction_preview_unsupported);
  }
};

/// A run's History end (`program_run_finished`, runtime.py
/// `_record_run_finished`): its end state, the names its final `status`
/// (`owner.StatusObject()`, `run_end`) gives and, for a failed run, the
/// owner's reason as its error (no producer). `late`: its ticks beyond their
/// budget. CycleOwner::OnRunEnded's write.
void RecordRunFinished(HistoryRecorder &history, const RunOwner &owner, const CanonicalValue::Object &status,
                       RunId run, RunState state, const LateCounts &late = {});

/// A run's text sizes (`program_run_text_sizes.v1`, OD-642 measurement): the
/// keys of its value store that held text and the largest text each held,
/// written once at the run's end, none cut; nothing without a store or when
/// no key held text. CycleOwner::OnRunEnded's write, immediately before the
/// run's finished event.
void RecordRunTextSizes(HistoryRecorder &history, const ValueStore *store, RunId run);

class CycleOwner final : public LoopClient,
                         public CommandProgress,
                         public RunStateSink,
                         public OwnerAnswerSink,
                         public ScenePreparationSink {
 public:
  CycleOwner(const MonotonicClock &clock, EventLoop &loop, OwnerRequests &requests,
             RunStarter &starter, CommandReplies &replies, StatusPublisher &status,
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
  /// The publication as it would be made now: the control state v7 frame,
  /// exactly program_cycle.py `ProgramCycleFrameDTO`'s members (the
  /// cycle's, then the run's revisions, `run` (run status v9),
  /// `runtime_controls`, `recovery_offer` and `run_end`), flat, as P2's
  /// `program_cycle` value; with KernelCycleStatus of the same instant.
  [[nodiscard]] CycleFrame Frame() const;
  /// The values P1's `read_runtime_blackboard` and `read_persistent_values`
  /// answer from, read now on the loop (OD-470 (w): answered fresh):
  /// {persistent_register_configured, runtime_blackboard (or null),
  /// persistent_values (or null)}, the members today's reads answer.
  [[nodiscard]] CanonicalValue::Object CurrentValues() const;

  // --- LoopClient. ---
  void OnOperatorCommand(OperatorCommand command) override;
  void OnUnroutedRunFact(RunId run, const LinkFrame &fact) override;
  void OnGlobalFact(const LinkFrame &fact) override;
  /// OD-470 (bd): a lost link latches the engine's component fault.
  void OnLinkClosed(const LinkLost &lost) override;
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
  void OnAnswer(RequestRef request, const LinkFrame &frame) override;
  void OnLinkLost(RequestRef request, const LinkLost &lost) override;

 private:
  /// P2's encoder (status_stream.cpp, OD-470 (w)) reads the cycle's own state.
  friend class StatusView;
  /// OD-455: F8's cell latch; its rise saves the active run's flight recorder.
  void OnCellLatch(const link::CellValue &cell);
  /// F8 as the loop keeps it; null before the first.
  [[nodiscard]] const link::CellValue *LatestCell() const;
  /// What a Reset's reload left (runtime.py `_reset_of_thread.scene`, the
  /// Reset History row's members, OD-305).
  struct ResetScene {
    std::optional<std::string> program_revision;
    std::optional<std::string> applied_record_digest;
    std::optional<std::uint64_t> scene_revision_id;
    std::optional<std::string> scene_content_hash;
  };

 public:
  /// One command row (CommandReplies::Accepted hands it to P1's encoder).
  struct Row {
    std::uint64_t id{};
    std::uint64_t reply_id{};
    std::string kind;
    std::string request_key;
    /// Who asked and what for, for its History record.
    std::string source_label;
    std::optional<std::string> key;
    std::optional<std::string> node_instance_id;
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
    std::optional<ResetCycleRequest> reset_request;
    /// The run whose `program_run_id` a Reset row's outcome names.
    std::optional<RunId> reset_run;
    /// An offer's `reset_cycle` (an `apply_recovery_action` row): the key of
    /// the Reset it nests.
    std::string nested_reset_key;
    /// A stored-value edit routed to the live run: completed when the
    /// run ends the row.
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
  /// A row as today's JSON reply showed it (ProgramCommandReplyDTO; the
  /// scene preparation's own form): the JSON intake's and the tests' view.
  [[nodiscard]] static CanonicalValue::Object View(const Row &row);

 private:
  enum class SceneFor : std::uint8_t { kCommand, kReset };
  /// R13: the steps of a run start (runtime.py `start_run`).
  enum class StartStep : std::uint8_t {
    kApplied,
    /// The artifacts the selection names, read by identity (S1.10b:
    /// `applied_program`, `applied_binding`; content-addressed, so no race
    /// with an Apply).
    kAppliedProgram,
    kAppliedBinding,
    /// OD-470 (x): `program_frame_facts {graph_revision, program_binding_id,
    /// program_revision, retained_bundle_id, record_digest}`.
    kFrameFacts,
    /// `manager_graph` (L2): the component simulator dependencies the
    /// Describe's simulator check reads (`applied.manager_graph`).
    kManagerGraph,
    kEnvironment,
    /// OD-650 round 5: the latest `cell` fact's catalog names another
    /// Applied identity: the host's `targets` read resolves it (its
    /// identity and active publication; DescribeAtCatalog).
    kCatalogTargets,
    /// OD-650 round 4: waiting for the `cell` fact whose rule catalog names
    /// the Applied selection (its publication's complete catalog, before
    /// Describe), the host's publication known older than it (round 5); no
    /// request outstanding.
    kCatalog,
    kReadiness,
    kTargets,
    /// OD-510 (6): waiting for the `cell` fact of the publication the
    /// `targets` reply names (the fact carries the run's capacities and may
    /// follow the reply); no request outstanding.
    kTargetsCell,
    kClaim,
    kReapplied,
    kCapture,
  };
  enum class Phase : std::uint8_t {
    kNone,
    kOpening,
    /// OD-563: an idle Reset's checks; the cycle keeps its state (no phase shown).
    kAdmitting,
    kStopping,
    kSettling,
    kRestoringScene,
    kRestoringPosition,
    kReleasing,
  };

  /// A claim's intent as sent (cell_admission.py `acquire`): "only a claim
  /// of this exact intent is this acquisition's". Scope and the
  /// intervention and node evidence are always empty here.
  struct ClaimIntent {
    link::CellAdmissionClaimKind kind{link::CellAdmissionClaimKind::program_cycle};
    std::optional<std::uint64_t> owner_transaction_id;
    std::string request_key;
    std::uint64_t expected_admission_generation{0U};
    /// {draft_program_revision, applied_program_revision}.
    std::optional<std::pair<std::string, std::string>> program_cycle_evidence;
    [[nodiscard]] bool Matches(const link::CellAdmissionClaimIntent &receipt) const;
    /// The input view (`scope` and `evidence`: the caller's storage).
    [[nodiscard]] link::CellAdmissionClaimIntentIn In(link::CellAdmissionScopeIn &scope,
                                                      link::CellAdmissionProgramCycleEvidenceIn &evidence) const;
  };

  void StartRun(Row &row, const StartRunRequest &request);
  /// `payload`: the Reset's request members as sent (their digest names the
  /// accepted Reset).
  void StartReset(Row &row, const ResetCycleRequest &request, const CanonicalValue::Object &payload);
  void StartScenePreparation(Row &row, const ScenePreparationRequest &request);
  void StartStoredValueCommand(Row &row, StoredValueCommand::Action action, PersistentEditRequest request);
  /// P1's `node_availability`: a read, not a row (no busy refusal).
  void StartNodeAvailability(std::uint64_t reply_id, const NodeAvailabilityRequest &request);
  /// P1's `preview_node_correction` (RP-11): a read, not a row; answered
  /// from the run's memory, then the host's `targets` identity (an owner
  /// request; the loop never waits).
  void StartNodePreview(std::uint64_t reply_id, const NodePreviewRequest &request);
  void NodeAvailabilityDone(std::uint64_t read, std::uint64_t reply_id,
                            const SelectionIdentities &identities,
                            std::variant<AppliedReads::Result, TypedError> outcome);
  void StoredValueDone(std::uint64_t row, StoredValueCommand::Outcome outcome);
  /// OD-470 (bg) 111: the Applied Program read for DeclareSubjects (at
  /// startup and at each Apply notice).
  void FollowSubjects();
  /// Ends a stored-value row; the Apply notice's row waits for its subjects
  /// (OD-492 (D3), C23).
  void EndStoredRow(Row &row, std::optional<TypedError> outcome);
  void NoteSubjectsFailure(TypedError failure);
  void ApplyNoticeProgress();
  /// OD-470 (bg) 111: the engine-wide subjects declared from a follow's
  /// Applied Program and binding (and the Deployment's rules), then read.
  void DeclareSubjects(const AppliedProgram &applied, const link::CellValue &cell);
  /// The declared subjects' `current_facts` read (one in flight, 29b).
  void ReadCurrentFacts(const std::vector<SubjectDeclaration> &subjects);
  /// What the between-runs source decides with (CellValueSource::Context).
  [[nodiscard]] CellContext BetweenRunsContext() const;
  /// `interrupt_state.<rule>` from the rule's latest F6 (none: unknown or
  /// not pushed yet).
  [[nodiscard]] std::optional<link::RuleState> LatestRuleState(std::string_view rule) const;
  void RecordReset(const Row &row, const std::optional<TypedError> &refusal);
  /// An accepted command's end with an error (its reply was the acceptance).
  void RecordCommandFailed(const Row &row, const TypedError &refusal);
  /// The stored values dropped since the last command's end.
  void RecordDroppedValues();
  void StartScene(ScenePreparation::Options options, SceneFor purpose);
  void ResetNext();
  /// Asks the host to release the ended manual operations, before the
  /// Reset's effects: true once it has; else its answer moves the Reset on.
  [[nodiscard]] bool ManualOperationsReleased();
  /// That request refused or lost: the Reset ends with `cause`.
  void ManualReleaseFailed(TypedError cause);
  /// The Reset's selected effects in order: the stored values, the scene,
  /// then the position step (ResetNext `kRestoringScene`).
  void ResetEffects();
  void ResetFailed(TypedError cause);
  /// The scene preparation failure the cycle carries: `failure_` itself, or
  /// the one nested beneath it.
  [[nodiscard]] std::optional<TypedError> SceneFailure() const;
  /// `failure_` as the status shows it.
  [[nodiscard]] CanonicalValue FailureValue() const;
  /// The phase's wire name (`reset_phase`); empty for none.
  [[nodiscard]] static std::string_view PhaseName(Phase phase) noexcept;
  /// runtime.py `_command_end`: succeeded, refused, failed or unknown.
  [[nodiscard]] static std::string_view RowOutcome(const Row &row, const std::optional<TypedError> &refusal);
  /// An idle Reset refused before any effect: the cycle keeps its state (runtime.py
  /// `_reset_idle_cycle` 7130-7133, 7167-7171; S2.8).
  void IdleResetRefused(TypedError cause);
  void FinishReset();
  void Opened();
  /// Each run-start step's answer, read typed (ruling (b): the parts of the
  /// Applied Program kept in `applied_`).
  void StartAnswer(const LinkFrame &frame);
  void StartRefused(TypedError refusal);
  /// A start failed while its claim is held (OD-470 (bd) C-264, C-086,
  /// C-081): terminal with `refusal` (StartedThenFailed's, or a mismatched
  /// claim receipt's own), the start's `proven_no_effect` settlement as the
  /// terminal reference.
  void FailAfterClaim(TypedError refusal);
  /// OD-470 (ay): the node-availability join of a run start (the Manager's
  /// before 0.4.2): `program_node_availability_stale`, or none.
  [[nodiscard]] std::optional<TypedError> NodeAvailabilityStale() const;
  /// A failure after the claim: `program_run_started_then_failed` (runtime.py).
  [[nodiscard]] TypedError StartedThenFailed(const TypedError &cause) const;
  /// The digest of a failed start's `proven_no_effect` settlement.
  [[nodiscard]] std::string StartSettlementDigest(const link::CellAdmissionClaim *claim) const;
  /// The held claims' receipts (none: not held) and the run claim's generation.
  [[nodiscard]] const link::CellAdmissionClaim *HeldClaim() const;
  [[nodiscard]] const link::CellAdmissionClaim *ResetClaim() const;
  [[nodiscard]] std::optional<std::uint64_t> ClaimGeneration() const;
  /// OD-510 (6): the claim once `cell` (the latest `cell` fact, or the one
  /// arriving) is of the `targets` reply's publication (waits for an older
  /// one; a newer one means an Apply since the targets read).
  void ClaimAtTargetsPublication(const link::CellValue *cell);
  void Claim(const link::CellValue *cell);
  /// OD-650 round 4: Describe once the latest `cell` fact's rule catalog
  /// names the Applied selection (pinning its publication). Round 5: one
  /// naming another identity is resolved by the host's `targets` read: a
  /// fact older than the host's publication is waited for (kCatalog); one
  /// of that publication or newer, or a host serving another bundle or
  /// graph, refuses the start stale.
  void DescribeAtCatalog(const link::CellValue *cell);
  /// OD-650 round 5: the subjects' Applied read waiting for the `cell` fact
  /// whose catalog names its selection (`cell`: the latest or the arriving
  /// one) declares them; none while a run is open (the idle Reset's end
  /// declares then).
  void DeclareAtCatalog(const link::CellValue *cell);
  void AcquireResetClaim();
  [[nodiscard]] CanonicalValue::Object ResetPositionStatus() const;
  /// `_kernel_cycle_status`, typed (the Kernel validates Reset proofs
  /// against it, OD-139): a copy with its own reset row; In() links them.
  struct WireCycleStatus {
    link::ProgramCycleStatusIn status;
    link::AcceptedProgramResetIn reset;
    bool has_reset{false};
    [[nodiscard]] const link::ProgramCycleStatusIn &In() {
      status.accepted_reset = has_reset ? &reset : nullptr;
      return status;
    }
  };
  [[nodiscard]] WireCycleStatus KernelStatus() const;
  /// The same as P3 presents it (JSON, presentation only).
  [[nodiscard]] CanonicalValue::Object KernelCycleStatus() const;
  /// The request sent, or none (its refusal handled): `command` is the
  /// body's input view (`body`'s table), encoded inside Send.
  std::optional<RequestRef> SendManagerRead(link::L2Request body, const void *command);
  std::optional<RequestRef> SendHostRequest(link::L1Request body, const void *command);
  std::optional<RequestRef> Sent(std::variant<RequestRef, TypedError> sent);
  /// The Reset's own Program Reset claim released (runtime.py
  /// `_release_reset_effect_claim`).
  /// `proven_no_effect`: a failed idle Reset's claim, released by the next
  /// Reset before its own acquire (OD-470 (bj) 131).
  std::optional<RequestRef> ReleaseResetClaim(bool proven_no_effect);
  /// OD-470 (bj) 131: that release in flight (its answer is not the Reset's).
  std::optional<RequestRef> held_release_;
  /// The run's cell claim released, settlement `explicit_reset` (after the
  /// host closed the run).
  void ReleaseRunClaim();
  /// Every global rule back to its start state, its answer awaited by
  /// nothing (runtime.py `_reset_rule_activation`: a failure is only logged).
  void ResetRuleActivation();
  /// A rule reset's or a current_facts read's answer or loss: true when it
  /// was one (OD-497 (29b)); the newer one due is sent.
  bool UnawaitedEnded(RequestRef request);
  [[nodiscard]] Row *Current();
  [[nodiscard]] Row *Find(std::uint64_t row);
  void Accept(Row &row, std::string_view step);
  void End(Row &row, std::optional<TypedError> refusal);
  /// UTC ns for the rows' times.
  [[nodiscard]] Nanoseconds WallNow() const;
  /// A row as the frame's `runner_commands` show it (program_cycle.py
  /// `RunnerCommandRowDTO`).
  [[nodiscard]] static CanonicalValue::Object StatusRow(const Row &row);
  [[nodiscard]] bool Allowed(link::P1Command kind) const;
  void SetState(CycleState state);
  /// Something changed: the revision advanced, and the change marked
  /// (`dirty_`); the status follows at BuildStatus.
  void Changed();
  /// When something changed since the last publication (OD-467 (f)): P2's
  /// delta, a transition at once, progress alone within NM-7's window
  /// (StatusChange). At the end of a turn after which no run is ready (the loop
  /// goes idle), and before an accepted command's reply (OD-467 (1)).
  void BuildStatus();
  /// An accepted command's reply (to `reply_id`: a resent key's reply is
  /// another), after P2 carries its row (BuildStatus).
  void ReplyAccepted(std::uint64_t reply_id, const Row &row);
  /// `execution_control_revision`: + 1 with each change of the cycle row
  /// (RowKey), + 1 for each accepted failure-hold release (S2.8).
  void Revise();
  /// The row's claim and failure again (after claim_, failure_ or
  /// prior_scene_failure_ changed), where they change (M7).
  void ReviseClaimAndFailure();

  const MonotonicClock &clock_;
  EventLoop &loop_;
  OwnerRequests &requests_;
  RunStarter &starter_;
  CommandReplies &replies_;
  StatusPublisher &status_;
  SceneTargetSource &scene_targets_;
  /// The engine's one class 1 key counter (request_keys.hpp).
  RunnerKeyMinter keys_;
  std::unique_ptr<ScenePreparation> scene_;
  SceneFor scene_for_{SceneFor::kCommand};
  StatusRate rate_;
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
  std::optional<RunId> run_;
  /// OD-429: the run's starting scope, from its `open_run` answer, until the
  /// run's owner takes it.
  /// The run's F3 scope the host pushed during the start (RunScopeValue).
  KeptFact start_scope_;
  std::unique_ptr<RunOwner> owner_;
  std::optional<TypedError> failure_;
  /// The phase a failed Reset failed in (cycle_journal.py `fail_reset`
  /// `failed_phase`), shown beside `failure_` until a Reset finishes.
  Phase failed_phase_{Phase::kNone};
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
  /// This Reset's release of the ended manual operations: in flight / done.
  std::optional<RequestRef> manual_release_;
  bool manual_released_{false};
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
  KeptFact reset_claim_;
  std::optional<ClaimIntent> reset_claim_intent_;
  /// The run start's claim intent: only a claim of it is the start's.
  std::optional<ClaimIntent> start_claim_intent_;
  bool reset_claim_pending_{false};
  /// S2.8: an idle Reload reads the Applied selection before its claim
  /// (runtime.py 7088-7101): the read is in flight / was made.
  bool applied_check_pending_{false};
  /// An idle Reset with `reset_stored_values`: the Applied selection and its
  /// artifacts, read once before the register's reset (runtime.py
  /// `_committed_projection`).
  std::unique_ptr<AppliedReads> reset_reads_;
  AppliedProgram reset_applied_;
  bool applied_checked_{false};
  /// F19's `expected_deployment_identity` at the Reset's acceptance (kept:
  /// the fact's view lives for its arrival turn only).
  struct DeploymentIdentity {
    std::uint64_t active_publication_generation{};
    std::string application_start_id;
    std::string graph_revision;
    std::string retained_bundle_id;
  };
  std::optional<DeploymentIdentity> expected_deployment_identity_;
  // R13: the run start's state.
  StartStep start_step_{StartStep::kApplied};
  StartRunRequest start_request_;
  /// The run start's verified reads (selection, artifacts, frame facts,
  /// graph, environment), kept for the run (ruling (b)).
  AppliedProgram applied_;
  /// OD-650 round 4: the run start's rule catalog, F8's of the publication
  /// the start pinned before Describe (rule_unknown, the value-write
  /// default, interrupt_state.*); the `targets` reply and the claim must name
  /// the same publication. F6 is the rules' live state only.
  std::optional<AppliedRuleCatalog> start_catalog_;
  /// OD-650 round 5: the host's active publication its `targets` read named
  /// while the latest F8 named another Applied identity (kCatalogTargets).
  std::optional<std::uint64_t> catalog_targets_publication_;
  /// OD-650 round 5: the host's link closed (it never reopens), with its
  /// error: a wait for a host fact entered afterwards ends at its entry.
  std::optional<TypedError> host_link_lost_;
  /// The host's `targets` reply of the run start (TargetsReply;
  /// RunStarter::Admitted).
  KeptFact targets_;
  std::optional<RunStarter::Described> described_;
  /// The cell claim of the run (`cell_admission_acquire`'s `claim`:
  /// CellAdmissionClaim).
  KeptFact claim_;
  /// The cycle row whose changes move `execution_control_revision`
  /// (0.4.x cycle_journal.py; OD-498 (b): kept in memory). Claim and failure
  /// are taken where they change (ReviseClaimAndFailure).
  struct RowKey {
    std::uint64_t generation{1U};
    CycleState state{CycleState::kIdleAfterReset};
    std::optional<RunId> run;
    std::optional<std::string> terminal_reference;
    std::optional<std::string> lifecycle_kind;
    std::optional<std::string> causal_key;
    /// The phase's wire name (PhaseName; empty for none).
    std::string_view phase;
    /// Moves when the claim or the failure changed (ReviseClaimAndFailure).
    std::uint64_t claim_and_failure{0U};
    friend bool operator==(const RowKey &, const RowKey &) = default;
  };
  /// The row's claim and failure as last taken.
  struct ClaimAndFailure {
    std::optional<std::uint64_t> claim_generation;
    std::optional<TypedError> failure;
    Phase failed_phase{Phase::kNone};
    std::optional<TypedError> prior_scene_failure;
    friend bool operator==(const ClaimAndFailure &, const ClaimAndFailure &) = default;
  };
  RowKey row_;
  ClaimAndFailure claim_and_failure_;
  std::uint64_t claim_and_failure_changes_{0U};
  std::uint64_t execution_control_revision_{1U};
  /// Completed stored-value requests of this start, never applied again
  /// (runtime.py `complete_persistent_value_request`), the oldest trimmed
  /// beyond kMaximumCompletedStoredValueRequests (C3).
  std::unordered_set<std::string> completed_stored_requests_;
  std::deque<std::string> completed_stored_order_;
  /// The run's terminal reference (OD-139: the digest of its terminal run
  /// snapshot), the Reset's settlement evidence.
  std::optional<std::string> terminal_reference_;
  bool active_tcp_reset_pending_{false};
  std::size_t releases_left_{0U};
  /// Requests whose answers nothing waits for: their late answers never
  /// reach another phase. OD-497 (29b): one in flight per kind, a newer one
  /// due at its answer (the rule reset; the latest declaration's read).
  std::optional<RequestRef> rule_reset_;
  bool rule_reset_due_{false};
  std::optional<RequestRef> current_facts_;
  std::optional<std::vector<SubjectDeclaration>> current_facts_due_;
  /// A newer FollowSubjects waits for the read in flight (OD-497 (29b)).
  bool follow_due_{false};
  /// OD-492 (D3), C23: the Apply notice (`reconcile_persistent_values`) row
  /// waiting for the subjects it declared and their current values: its own
  /// outcome once its stored-value work ended, and the subjects' first
  /// failure (C24: one typed settlement).
  struct ApplyNotice {
    std::uint64_t row_id{};
    std::optional<std::optional<TypedError>> outcome;
    std::optional<TypedError> subjects_failure;
  };
  std::optional<ApplyNotice> apply_notice_;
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
  /// The subjects' Applied Program read in flight (FollowSubjects).
  std::unique_ptr<AppliedReads> subject_reads_;
  /// OD-650 round 5: its answer, waiting for the `cell` fact naming its
  /// selection (DeclareAtCatalog); the Apply notice waits for it too.
  std::optional<AppliedReads::Result> subjects_wait_;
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
  /// A change not yet published (Changed()).
  bool dirty_{false};
  /// The run's values revision the status last showed (W13, OD-470 (ao)).
  std::uint64_t values_revision_shown_{0U};
};

/// The P1 server's reply side (S2.5): a memory hand-off, never a wait.
class CommandReplies {
 public:
  virtual ~CommandReplies() = default;
  /// The reply of an accepted command: its row as it is then, read during
  /// the call (OD-470 (bj) 130: P1 encodes it as P2 does, typed).
  virtual void Accepted(std::uint64_t reply_id, const CycleOwner::Row &row) = 0;
  /// A refusal at acceptance (no row is kept unless it was accepted).
  virtual void Refused(std::uint64_t reply_id, TypedError refusal) = 0;
  /// The value of a read the loop answers (`node_availability`).
  virtual void Answered(std::uint64_t reply_id, CanonicalValue value) = 0;
  /// The answer of `preview_node_correction`, its operation typed (OD-470
  /// (bl) 137).
  virtual void Previewed(std::uint64_t reply_id, NodePreviewReply reply) = 0;
};

/// The kept ended command rows (RP-05, `MAXIMUM_ENDED_COMMAND_ROWS`).
inline constexpr std::size_t kMaximumEndedCommandRows = 8U;
/// Completed stored-value request keys one start keeps (NM-4's journal bound,
/// 0.4.x cycle_journal.py; OD-498 (b)).
inline constexpr std::size_t kMaximumCompletedStoredValueRequests = 16'384U;
/// The kept operator failure-hold releases (OD-457), bounded as the rows.
inline constexpr std::size_t kMaximumFailureReleases = 8U;

}  // namespace manyforge::program_engine
