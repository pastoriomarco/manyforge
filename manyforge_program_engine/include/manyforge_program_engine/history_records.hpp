#pragma once

// The History records the engine sends on P4 (slice S2.5; contract §1 P4,
// §7; OD-411 R18; O13). Runner map: manyforge_program_runner/diagnostics.py
// `program_run_event`, and the node-attempt facts the runner posted to
// Headless (`manyforge_headless_api/models.py` ProgramNodeAttemptFacts,
// ProgramRunEventFacts).
//
// The batch (`manyforge.program_node_attempt_batch.v5`) is composed by the
// RecordsWriter (records_writer.hpp): `{application_start_id, attempts[],
// run_events[], lost_since_last_batch, schema_version}`. This file builds
// its entries, checked against the format so that a malformed entry is never
// produced: an entry that does not fit is refused here with its reason, and
// the caller drops, counts and logs it (OD-215).
//
// v3 against v2 (contract §7), in the attempt entry only:
// - `outcome` adds `stopped_by_earlier_failure` (A2); such an attempt names
//   `caused_by` {node_instance_id, node_attempt_id}, and only such an
//   attempt does;
// - `ended_by`: how a motion ended (`target`, `commit`, `condition`,
//   `end_reached`; D14, D27), null for every other node.
// (OD-508: v3's `triggers` is deleted; nothing produced it, OD-502 (67)(a).)
// Every v2 member keeps its name and meaning. The run event is unchanged.
//
// v4 against v3 (OD-440): `outcome` adds `not_started`, a Start held before
// admission, from when the Program reached the node to when its hold ended
// (the node's next attempt, the run's end); its `error` is the cause (the
// Stop's fence with its `hold_revision`, or `simulation_not_playing`).
//
// v5 (phase 5, D35, amended in place): a motion's attempt lists every
// trigger, fired or not (`triggers`, from its result); a trigger write
// answered after the attempt was recorded is a batch's `trigger_answers`
// entry (a committed row is never changed; the Manager completes the
// motion's entry from it). A gap effect's attempt is recorded once its
// answer arrives, the tree having passed it as sent. A late failure needs
// no member of its own: the stopped motion's `stopped_by_earlier_failure`
// with `caused_by`, the causing node's own failed attempt, and for a
// trigger its entry's `error` (`motion_trigger_write_failed`, D33).
//
// OD-455, OD-673 (History records changes and counts identical instant
// repeats): an attempt that took time (it waited, or is a committed gap's
// node), acted (sent a request of its own: a motion, an I/O write or read,
// any effect; or its own value write changed a stored value,
// RunObserver::OnLeafHistoryFacts), ended otherwise than by succeeding or
// failing on its own (a Stop, an interruption, not started) gets its batch
// entry, always. An attempt that completed in the step it started (the run's
// fact, RunObserver::OnLeafWaiting never named it; or, no Halt or hold
// during it, an I/O wait whose watch the host found met when it armed it, or
// a Timer that ran its whole duration: LeafHistoryFacts), succeeded or
// failed, gets its
// batch entry when its outcome (outcome, detail, error without its
// reference, resolved inputs: the values it read) differs from the same
// node's previous recorded attempt in the run (one the writer admitted; an
// entry refused or lost at admission leaves none); otherwise it is counted per
// node in `manyforge.program_node_counts.v1` (number, first and last time),
// written every count period (5 s) while such nodes run, at the run's end
// and with each flight-recorder save. Every attempt, counted ones included,
// also goes into
// the run's flight recorder: a ring of its last 200 attempts, kept in memory
// and saved as `manyforge.program_flight_recorder.v1` when the run fails,
// takes a failure pause, is touched by a Stop or Halt, or the cell latches.
// Both records go on P4 as standalone records (RecordSubmitter::SubmitRecord).

//
// F2 (OD-496): every record is built typed. The loop checks an entry's
// format (a refusal is dropped, counted and logged here, OD-215) and hands
// the typed facts on; the P4 input structs (`link::P4...In`) are filled from
// them and encoded by the generated encoder (HistoryEncoder): a batch's
// entries on the records writer's thread, a standalone record (counts,
// flight recorder, Reset outcome) here, as its frame. The stored History
// bytes are the Manager's canonical writer over that typed record.

#include "manyforge_program_engine/clock.hpp"
#include "manyforge_program_engine/operation_intent.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/types.hpp"

#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/node_parameters_native.generated.hpp>
#include <manyforge_link_schema/p2_encode.generated.hpp>
#include <manyforge_link_schema/p4_encode.generated.hpp>
#include <manyforge_private_stream/history_record.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

struct AttemptInputs;

/// UTC nanoseconds (the engine's wall clock).
using UtcClock = std::function<std::int64_t()>;

/// The triggers one motion carries at most (contract §3.3, spec 420 §9.2;
/// leaf.hpp kMaxMotionTriggers).
inline constexpr std::size_t kMaxAttemptTriggers = 8U;

/// A trigger's output write as its I/O line answered it (F15).
struct TriggerAnswer {
  link::TriggerOutcome outcome{link::TriggerOutcome::succeeded};
  /// The write's typed error; never with `succeeded`.
  std::optional<TypedError> error;
};

/// One trigger of a motion's attempt (p4.fbs TriggerEntry): every trigger,
/// fired or not (D35); the answer absent while it is outstanding.
struct TriggerRecord {
  /// Its place in the motion's list (0..7).
  std::uint64_t index{0U};
  bool fired{false};
  std::optional<std::uint64_t> fired_at_ns;
  std::optional<link::TriggerPointUsed> point_used;
  std::optional<double> lag_s;
  std::optional<bool> fired_at_start_by_lag;
  std::optional<TriggerAnswer> answer;
};

/// A trigger write answered after its motion's attempt was recorded
/// (p4.fbs P4TriggerAnswer, D35).
struct TriggerAnswerFacts {
  NodeAttempt attempt;
  std::uint64_t index{0U};
  TriggerAnswer answer;
};

/// Keep only the rejected configuration for the asynchronous writer. The
/// planning result that carried it can be released with the request.
struct SavedPickEvidence;
[[nodiscard]] std::shared_ptr<const SavedPickEvidence> KeepPickEvidence(const link::PickEvidence &evidence);

/// One immutable copy per run, shared with the asynchronous records writer.
struct AppliedModelFacts {
  std::string graph_revision;
  std::string retained_bundle_id;
};

struct RejectedPoseFacts {
  std::string component_id;
  intent::JointGoal joints;
  std::optional<std::uint64_t> candidate_index;
  std::optional<link::PickCandidateStage> stage;
  struct GripperPositions {
    std::vector<std::string> joint_names;
    std::vector<double> positions_si;
  };
  std::optional<GripperPositions> gripper_joints;
};

/// Only History carries the additional gripper sample. The live audit is
/// sized from Program targets, which may omit a mounted gripper.
template <class Arena>
[[nodiscard]] const link::RejectedPoseIn *RejectedPoseView(
    Arena &arena, const RejectedPoseFacts &pose, bool include_gripper) {
  auto *view = arena.template Make<link::RejectedPoseIn>(1U);
  const auto fill = [&](auto &out, const auto &names, auto &values, const auto &positions) {
    auto *texts = arena.template Make<std::string_view>(names.size());
    for (std::size_t i = 0; i < names.size(); ++i) texts[i] = names[i];
    out.joint_names = {texts, names.size()};
    values = {positions.data(), positions.size()};
  };
  view->component_id = pose.component_id;
  auto *arm = arena.template Make<link::RejectedJointPositionsIn>(1U);
  fill(*arm, pose.joints.joint_names, arm->positions_rad, pose.joints.positions_rad);
  view->joints = arm;
  if (include_gripper && pose.gripper_joints) {
    auto *tool = arena.template Make<link::RejectedGripperPositionsIn>(1U);
    fill(*tool, pose.gripper_joints->joint_names, tool->positions_si, pose.gripper_joints->positions_si);
    view->gripper_joints = tool;
  }
  view->candidate_index = pose.candidate_index;
  view->stage = pose.stage;
  return view;
}
[[nodiscard]] std::shared_ptr<const RejectedPoseFacts> KeepRejectedPose(const link::RejectedPose &pose);

/// One finished node attempt (the facts of models.py
/// ProgramNodeAttemptFacts, plus v3's).
struct AttemptRecordFacts {
  NodeAttempt attempt;
  /// The node kind (`motion.move_to_pose`, ...).
  std::string node_id;
  std::int64_t started_at_utc_ns{};
  /// Stamped at the attempt's end on the engine's clocks.
  Nanoseconds finished_at_ns{};
  std::int64_t finished_at_utc_ns{};
  double duration_ms{};
  link::P4AttemptOutcome outcome{link::P4AttemptOutcome::succeeded};
  /// Exactly when failed, interrupted or not_started (its cause).
  std::optional<TypedError> error;
  std::optional<std::string> scene_operation;
  std::optional<std::string> scene_resource_id;
  /// Exactly when stopped_by_earlier_failure.
  std::optional<NodeAttempt> caused_by;
  std::optional<link::P4AttemptEndedBy> ended_by;
  std::optional<link::P4AttemptDetail> detail;
  /// The node instance whose motion joined this motion's blend; absent when
  /// none did. Its batch entry carries it; the flight recorder does not (as
  /// `detail`).
  std::optional<std::string> blend_joined_into;
  /// The batch owns this fact, outside the lean error and flight recorder.
  std::shared_ptr<const RejectedPoseFacts> rejected_pose;
  std::shared_ptr<const SavedPickEvidence> pick_evidence{};
  std::shared_ptr<const AppliedModelFacts> applied_model{};
  /// OD-505 (71): the attempt's deciding F4 (an OperationAssessmentValue in
  /// its verified message), absent when it had none. Its batch entry carries
  /// it typed (p4.fbs `assessment`); the flight recorder does not keep it.
  KeptFact assessment;
  /// Moved from the finished action. Only the records writer projects these values.
  std::shared_ptr<const AttemptInputs> resolved_inputs;
  /// v5 (D35): a motion's triggers, the first `trigger_count` (none for any
  /// other node). Its batch entry carries them; the flight recorder does
  /// not (as `detail`).
  std::array<TriggerRecord, kMaxAttemptTriggers> triggers{};
  std::size_t trigger_count{0U};
};

/// `program_run_started` (runtime.py `_record_run_started`).
struct RunStartedFacts {
  std::string scenario_id;
  std::string program_revision;
  std::string applied_record_digest;
  std::string program_binding_id;
  std::string request_key;
  std::string source_label;
};

/// `program_run_finished` (runtime.py `_record_run_finished`): the run
/// revision and the names its final `run_end` gives.
struct RunFinishedFacts {
  std::uint64_t run_revision{0U};
  std::optional<link::P4RunEndReason> end_reason;
  std::optional<link::P2RunStoppedBy> stopped_by;
  std::optional<std::string> rule_id;
  std::optional<std::string> component_id;
  std::optional<std::string> node_instance_id;
  /// The ticks that took longer than their budget and the longest one; both
  /// absent when none did.
  std::optional<std::uint64_t> late_ticks{};
  std::optional<double> longest_tick_ms{};
};

/// One runtime-control audit event (RunOwner::Audit, runtime_controls.py
/// `_event`; p2.fbs P2AuditEvent): its revision and its typed facts, one
/// alternative per P2AuditFacts arm in union order (`facts.index() + 1` is the
/// arm). The run owner keeps it. P2 and P4 share the facts (OD-487 item
/// 23) except the P2-only move warning. History records the attempt.
struct AuditEvent {
  struct RecoveryActionApplied {
    std::string offer_id;
    link::P2RecoveryOfferAction action_id{};
    std::string node_instance_id;
    std::uint64_t node_attempt_id{0U};
    bool cycle_resumed{false};
  };
  struct HaltResumed {
    std::optional<std::string> reason;
  };
  struct ManualResultStaged {
    std::string node_instance_id;
    std::uint64_t node_attempt_id{0U};
    link::P2ManualResultOutcome outcome{};
    /// The staged output (P1's typed `output`): present only when
    /// succeeded and given.
    std::optional<link::params::ProgramValue> output;
  };
  struct OperatorChoiceAnswered {
    std::string node_instance_id;
    std::optional<std::uint64_t> node_attempt_id;
    std::string option_id;
    std::string label;
    link::P2OperatorChoiceResult result{};
    std::string request_key;
    std::string source_label;
  };
  struct HeldFailureResolutionRefused {
    std::string node_instance_id;
    std::string code;
  };
  struct MockSimulation {
    std::string node_instance_id;
    std::uint64_t node_attempt_id{0U};
    std::string node_start_index;
    std::string started_at_ns;
    std::vector<link::params::SignalReference> applied;
    std::vector<link::params::SignalReference> inactive;
  };
  struct RuntimeControlsReset {
    std::string request_key;
    std::optional<std::string> source_label;
    link::P2RecoveryOfferAction action_id{};
  };
  struct NodeRetry {
    std::string node_instance_id;
    std::uint64_t retry_count{0U};
  };
  struct MotionFailed {
    std::string node_instance_id;
    std::uint64_t node_attempt_id{0U};
    std::optional<std::string> scene_resource_id;
    TypedError error;
    std::optional<std::uint64_t> retry_number;
    std::optional<std::uint64_t> retry_limit;
    std::shared_ptr<const RejectedPoseFacts> rejected_pose{};
  };
  using Facts = std::variant<RecoveryActionApplied, HaltResumed, ManualResultStaged, OperatorChoiceAnswered,
                             HeldFailureResolutionRefused, MockSimulation, RuntimeControlsReset, NodeRetry, MotionFailed>;

  std::uint64_t event_revision{0U};
  Facts facts;

  [[nodiscard]] const link::LinkError *error() const noexcept {
    const auto *failed = std::get_if<MotionFailed>(&facts);
    return failed != nullptr ? &failed->error.error() : nullptr;
  }

  /// Its P2AuditFacts arm.
  [[nodiscard]] link::P2AuditFacts kind() const noexcept {
    return static_cast<link::P2AuditFacts>(facts.index() + 1U);
  }
};

/// The audit event's P2 facts input (`P2Audit*In`, the arm of `event.kind()`),
/// its views into `event`; `arena`: the frame's input storage (`Make<T>(n)`).
/// `error` is the frame's copy of event.error(), null for other events.
template <class Arena>
[[nodiscard]] link::UnionIn<link::P2AuditFacts> AuditFactsIn(Arena &arena, const AuditEvent &event,
                                                            const link::LinkErrorIn *error);

/// A joined path's failing check (planning_failure details): where it failed,
/// which check, and its measured and allowed values (m/s, m or rad).
struct BlendCheckFacts {
  std::optional<link::ErrorDetailsPlanningFailureJoinPart> part{};
  std::optional<link::ErrorDetailsPlanningFailureJoinCheck> check{};
  std::optional<double> measured{};
  std::optional<double> allowed{};
};

struct BlendMissFacts {
  std::string node_instance_id;
  std::uint64_t node_attempt_id;
  link::P2BlendReasonCode reason;
  std::optional<std::uint64_t> operation_id;
  std::optional<std::uint64_t> stop_event_id;
  std::optional<link::ErrorDetailsPlanningFailureJoinFailure> join_failure{};
  /// OD-652: the node the reason names when not the motion itself (the gap
  /// or confirm item that missed).
  std::optional<std::string> reason_node_instance_id{};
  /// OD-652: the original typed refusal at B's send behind `reason`.
  std::optional<link::ErrorReason> error_reason{};
  /// The joined path's failing check (joined_path_unavailable).
  BlendCheckFacts check{};
};

/// One run event: its start, its end, a blend miss or an audit event (diagnostics.py
/// `program_run_event`), stamped at production.
struct RunEventFacts {
  RunId program_run_id{};
  link::P4RunEventOutcome outcome{link::P4RunEventOutcome::started};
  Nanoseconds occurred_at_ns{};
  std::int64_t occurred_at_utc_ns{};
  std::optional<TypedError> error;
  std::variant<RunStartedFacts, RunFinishedFacts, AuditEvent, BlendMissFacts> facts;
};

/// Why an attempt does not fit the format (nullopt: it fits). Its error is
/// the typed LinkError, kept whole (p4.fbs, OD-511 (c)).
[[nodiscard]] std::optional<std::string> AttemptRefusal(const AttemptRecordFacts &facts);
/// Why a run event does not fit the format.
[[nodiscard]] std::optional<std::string> RunEventRefusal(const RunEventFacts &facts);
/// Why a late trigger answer does not fit the format.
[[nodiscard]] std::optional<std::string> TriggerAnswerRefusal(const TriggerAnswerFacts &facts);

/// One Program Reset's outcome (`manyforge.program_reset_outcome.v1`, the
/// runner's ProgramResetOutcomeRequest body with its schema): outcome
/// succeeded | refused | failed | unknown; `error` the typed error exactly
/// when it did not succeed; `reset` its options and run.
struct ResetOutcomeFacts {
  std::string outcome;
  std::optional<TypedError> error;
  bool reload_initial_scene{false};
  bool reset_robot_position{false};
  bool reset_stored_values{false};
  std::optional<RunId> program_run_id;
  /// Set only when the Reset reloaded and verified the scene.
  std::optional<std::string> program_revision;
  std::optional<std::string> applied_record_digest;
  std::optional<std::uint64_t> scene_revision_id;
  std::optional<std::string> scene_content_hash;
  std::optional<std::string> cause_code;
  /// Who asked.
  std::optional<std::string> request_key{};
  std::optional<std::string> source_label{};
};
/// Why a Reset outcome does not fit the format.
[[nodiscard]] std::optional<std::string> ResetOutcomeRefusal(const ResetOutcomeFacts &facts);

/// One `manyforge.program_command_finished.v1` record (p4.fbs
/// P4CommandFinished): a command accepted and later ended with an error, or
/// what happened to the stored values.
struct CommandFinishedFacts {
  /// The command's P1 name, or kStoredValuesDropped, kStoredValuesSave.
  std::string command;
  link::P4ResetOutcome outcome{link::P4ResetOutcome::succeeded};
  /// Exactly when it did not succeed.
  std::optional<TypedError> error{};
  std::optional<std::string> request_key{};
  std::optional<std::string> source_label{};
  std::optional<RunId> program_run_id{};
  std::optional<std::string> node_instance_id{};
  std::optional<std::string> key{};
  /// Several keys, joined by AppendKey; `key_count` counts all.
  std::optional<std::string> keys{};
  std::optional<std::uint64_t> key_count{};
  std::optional<std::string> reason{};
  std::optional<std::uint64_t> failed_writes{};
  std::uint64_t repeat_count{1U};
  std::optional<double> duration_ms{};
};
inline constexpr std::string_view kStoredValuesDropped = "stored_values_dropped";
inline constexpr std::string_view kStoredValuesSave = "stored_values_save";
/// `text` with `key` appended after ", ", never beyond 1 KiB (a key that does
/// not fit is left out: the record's `key_count` counts all).
void AppendKey(std::string &text, std::string_view key);
/// Why the record does not fit the format.
[[nodiscard]] std::optional<std::string> CommandFinishedRefusal(const CommandFinishedFacts &facts);

/// OD-455: the records of instant nodes and of the flight recorder.
inline constexpr std::string_view kProgramNodeCountsSchema = "manyforge.program_node_counts.v1";
inline constexpr std::string_view kProgramRunTextSizesSchema = "manyforge.program_run_text_sizes.v1";
inline constexpr std::string_view kProgramFlightRecorderSchema =
    "manyforge.program_flight_recorder.v1";
/// The count period: counts are written this long after the first counted
/// attempt of a window (a deadline of the records path, never of a run).
inline constexpr Nanoseconds kNodeCountsPeriod = 5'000'000'000;
/// Repeats of the same failed command end when none came for this long; what
/// History could not take is reported at most once per this long.
inline constexpr Nanoseconds kHistoryEpisodeQuiet = 60'000'000'000;
/// The repeated failures counted at once; one more ends the oldest.
inline constexpr std::size_t kMaximumCommandEpisodes = 16U;
/// The attempts a flight recorder keeps per run.
inline constexpr std::size_t kFlightRecorderAttempts = 200U;
/// The nodes one count record lists; a window with more is split in parts.
inline constexpr std::size_t kNodeCountsPerRecord = 512U;

/// History's one record ceiling (history_record.hpp
/// kMaximumHistorianPayloadBytes, OD-510 (4)) less 1 KiB left for the
/// members History adds (its clock owner and row text).
inline constexpr std::size_t kMaximumProgramRecordBytes =
    private_stream::history::kMaximumHistorianPayloadBytes - 1024U;

/// One counted node in one window: its attempts by outcome and the end
/// times of its first and last attempt in the window.
struct NodeCountFacts {
  std::string node_instance_id;
  /// The node kind (`logic.set_value`, ...).
  std::string node_id;
  std::uint64_t succeeded{0U};
  /// OD-455 Q1 B: a failed check of an instant kind is counted here.
  std::uint64_t failed{0U};
  Nanoseconds first_finished_ns{};
  Nanoseconds last_finished_ns{};
  std::int64_t first_finished_utc_ns{};
  std::int64_t last_finished_utc_ns{};
};

/// One run's count window.
struct NodeCountsFacts {
  std::string application_start_id;
  RunId program_run_id{};
  /// period | run_end | flight_recorder.
  std::string reason;
  Nanoseconds from_ns{};
  Nanoseconds to_ns{};
  std::int64_t from_utc_ns{};
  std::int64_t to_utc_ns{};
  /// The nodes that ran in the window, sorted by node_instance_id.
  std::vector<NodeCountFacts> nodes;
};

/// One `program_node_counts.v1` record of a window: its nodes
/// [first, last).
struct NodeCountsPart {
  std::size_t first{0U};
  std::size_t last{0U};
};
/// The window's `program_node_counts.v1` records, one per part (at most 512
/// nodes, and within kMaximumProgramRecordBytes of the stored canonical
/// form, each with the window and its totals); or why the window does not
/// fit the format. A flight recorder's `counts` names the window, its
/// totals and the number of these records (`parts`) of the same instant
/// (reason `flight_recorder`; 0 when no counted node ran since the last
/// count row): the nodes themselves are only in those records, so the
/// flight recorder's size does not grow with the Program.
[[nodiscard]] std::variant<std::vector<NodeCountsPart>, std::string> NodeCountsParts(
    const NodeCountsFacts &facts);

/// What saved a flight recorder.
struct FlightRecorderTrigger {
  /// run_failed | failure_pause | stop | halt | cell_latched.
  std::string kind;
  std::optional<std::string> node_instance_id;
  std::optional<std::uint64_t> node_attempt_id;
  std::optional<std::uint64_t> stop_event_id;
  /// The typed code of the cause, when there is one.
  std::optional<std::string> code;
};

struct FlightRecorderFacts {
  std::string application_start_id;
  RunId program_run_id{};
  FlightRecorderTrigger trigger;
  Nanoseconds at_ns{};
  std::int64_t at_utc_ns{};
  /// Oldest first, at most 200, each as its batch entry would be built.
  std::vector<AttemptRecordFacts> attempts;
  /// The run's attempts that left the ring before this save.
  std::uint64_t overwritten{0U};
  /// The counts of the same instant, and the number of count records that
  /// list their nodes.
  NodeCountsFacts counts;
  std::uint64_t counts_parts{0U};
};

/// Why the `program_flight_recorder.v1` record (each attempt's error
/// message cut to 256 bytes) does not fit the format, its byte bound (the
/// stored canonical form within kMaximumProgramRecordBytes) included.
[[nodiscard]] std::optional<std::string> FlightRecorderRefusal(const FlightRecorderFacts &facts);
/// The size of the record's stored canonical form (RFC 8785), counted from
/// the facts (no JSON is built but the open data's: error details).
[[nodiscard]] std::size_t FlightRecorderBytes(const FlightRecorderFacts &facts);

/// One Program value key that held text in a run and the largest text it held
/// (UTF-8 bytes; a list: its texts together, as ProgramValues::CheckCapacity
/// counts), p4.fbs P4RunTextValueSize.
struct RunTextValueSize {
  std::string key;
  std::uint64_t bytes{0U};
};

/// `manyforge.program_run_text_sizes.v1` (OD-642 measurement): the keys that
/// held text in a run, written once when the run ends, none cut.
struct RunTextSizesFacts {
  std::string application_start_id;
  RunId program_run_id{};
  Nanoseconds at_ns{};
  std::int64_t at_utc_ns{};
  /// Key order, unique.
  std::vector<RunTextValueSize> sizes;
};
/// Why the record does not fit the format (no key, a key empty or beyond 268
/// bytes, a size out of range), its byte bound (the stored canonical form
/// within kMaximumProgramRecordBytes) included.
[[nodiscard]] std::optional<std::string> RunTextSizesRefusal(const RunTextSizesFacts &facts);
/// The size of the record's stored canonical form (RFC 8785).
[[nodiscard]] std::size_t RunTextSizesBytes(const RunTextSizesFacts &facts);

/// Where History records are handed (the RecordsWriter in production; a
/// fake in tests). Every call returns at once (memory only).
class RecordSubmitter {
 public:
  virtual ~RecordSubmitter() = default;
  /// One finished attempt's batch entry (copied: the recorder keeps the
  /// facts in its flight recorder). True when it was admitted (taken for
  /// writing, not yet written); false when it was lost at admission.
  virtual bool SubmitAttempt(const AttemptRecordFacts &attempt) noexcept = 0;
  virtual void SubmitRunEvent(RunEventFacts &&event) noexcept = 0;
  /// A trigger answer that arrived after its motion's attempt (D35).
  virtual void SubmitTriggerAnswer(const TriggerAnswerFacts &answer) noexcept = 0;
  /// A standalone record (its own `schema_version`): one encoded
  /// `P4Frame{record}` message (HistoryEncoder).
  virtual void SubmitRecord(std::span<const std::uint8_t> frame) noexcept = 0;
  /// `count` records never made (refused by their format): reported with the
  /// other lost records.
  virtual void CountLost(std::uint64_t count) noexcept = 0;
};

/// The P4 frames of History's records (p4.fbs): the generated input structs
/// filled from the typed facts and encoded by the generated encoder, one
/// reused cold encoder (P4's `path: "cold"`, kP4FrameReservedUpFront).
/// A frame is the encoder's bytes, valid until its next call; an empty span
/// when the record cannot be encoded or passes `frame_bytes` (lost and
/// counted by its caller). Facts are checked first (the `*Refusal`s).
/// One thread at a time.
class HistoryEncoder {
 public:
  explicit HistoryEncoder(std::size_t frame_bytes = link::catalog::kP4FrameRequestBytes);
  ~HistoryEncoder();
  HistoryEncoder(const HistoryEncoder &) = delete;
  HistoryEncoder &operator=(const HistoryEncoder &) = delete;

  /// `lost_since_last_batch`.
  struct Loss {
    std::uint64_t count{0U};
    std::int64_t first_utc{0};
    std::int64_t last_utc{0};
  };
  /// `manyforge.program_node_attempt_batch.v5`: each array in submission
  /// order. The writer splits at entry boundaries when the frame is full.
  [[nodiscard]] std::span<const std::uint8_t> Batch(std::string_view application_start_id,
                                                    std::span<const AttemptRecordFacts *const> attempts,
                                                    std::span<const RunEventFacts *const> events,
                                                    const std::optional<Loss> &loss,
                                                    std::span<const TriggerAnswerFacts *const> answers = {});
  /// Part `part` of `parts` of the window: its nodes [first, last).
  [[nodiscard]] std::span<const std::uint8_t> NodeCounts(const NodeCountsFacts &facts, NodeCountsPart nodes,
                                                         std::uint64_t part, std::uint64_t parts);
  [[nodiscard]] std::span<const std::uint8_t> FlightRecorder(const FlightRecorderFacts &facts);
  [[nodiscard]] std::span<const std::uint8_t> RunTextSizes(const RunTextSizesFacts &facts);
  [[nodiscard]] std::span<const std::uint8_t> ResetOutcome(const ResetOutcomeFacts &facts);
  [[nodiscard]] std::span<const std::uint8_t> CommandFinished(const CommandFinishedFacts &facts);

 private:
  struct Storage;
  [[nodiscard]] std::span<const std::uint8_t> Finish(link::P4Record type, const void *record);

  const std::size_t frame_bytes_;
  std::unique_ptr<Storage> storage_;
  link::Encoder encoder_;
};

/// The engine's History producer (runtime.py `_NodeAttemptHistory`,
/// `_record_run_started`, `_record_run_finished`, `_record_reset`): stamps
/// each entry at production on the engine's clocks and hands it to the
/// records writer. An entry that does not fit its format is dropped,
/// counted and logged (OD-215). Event loop only; memory only.
class HistoryRecorder {
 public:
  HistoryRecorder(RecordSubmitter &records, const MonotonicClock &clock, UtcClock utc, LogSink &log,
                  std::string application_start_id);

  /// One leaf of a run (OD-455, OD-673).
  struct RunLeaf {
    std::string node_instance_id;
    std::string node_id;
  };
  /// A run opened: its counts, its leaves' last recorded outcomes and its
  /// flight recorder are reserved here, one count row per leaf.
  void OpenRun(RunId run, std::vector<RunLeaf> leaves);
  /// An attempt began (its start stamps).
  void AttemptStarted(const NodeAttempt &attempt);
  /// It ended: `facts` without times; the times come from its start and now.
  /// It goes into the run's flight recorder. OD-673: an `instant` attempt
  /// (completed in the step it started) that succeeded or failed with the
  /// outcome of its node's previous recorded attempt is counted; any other
  /// gets its batch entry, and once the writer admitted it, it is the one
  /// later attempts are compared with. `inputs`: an instant attempt's
  /// resolved inputs, compared in place and moved into its entry only when it
  /// gets one. Allocation: a counted success allocates nothing; a recorded
  /// attempt (the first, a changed one) allocates its entry and its kept
  /// comparison form, and a failure's error is compared by a JSON form made
  /// for each failed attempt, counted repeats included.
  void AttemptFinished(AttemptRecordFacts facts, bool instant, AttemptInputs *inputs = nullptr);
  /// Writes the run's counts since its last write (`reason` run_end or
  /// period); nothing when no counted node ran since.
  void FlushCounts(RunId run, std::string_view reason);
  /// Writes what is due: the counts of each run whose count period ended, the
  /// ends of repeated failed commands, the records lost here.
  void FlushDueCounts();
  /// The engine's end: the same for everything still open, due or not.
  void Finish();
  /// When FlushDueCounts next has something to write.
  [[nodiscard]] std::optional<Nanoseconds> Deadline() const;
  /// Saves the run's flight recorder with the counts of this instant.
  void SaveFlightRecorder(RunId run, FlightRecorderTrigger trigger);
  /// Writes the run's text sizes (`program_run_text_sizes.v1`, key order);
  /// nothing when no key held text. Called at the run's end, immediately
  /// before RunFinished.
  void RunTextSizes(RunId run, std::vector<RunTextValueSize> sizes);
  /// The run's start (outcome `started`).
  void RunStarted(RunId run, RunStartedFacts facts);
  /// The run's end (`outcome`: its end state), with a failed run's error.
  void RunFinished(RunId run, link::P4RunEventOutcome outcome, RunFinishedFacts facts,
                   std::optional<TypedError> error = std::nullopt);
  /// An audit event (outcome `recorded`).
  void Audit(RunId run, AuditEvent event);
  /// A trigger write answered after its motion's attempt was recorded (D35).
  void TriggerAnswered(const TriggerAnswerFacts &facts);
  /// One blend miss (OD-652): `reason_node`: the node the reason names when
  /// not `attempt`'s; `error_reason`: the original typed refusal behind it;
  /// `error`: the joined path's refusal, or why the next motion could not be
  /// planned, whole.
  void BlendNotPossible(const NodeAttempt &attempt, link::P2BlendReasonCode reason,
                        std::optional<std::uint64_t> operation_id, std::optional<std::uint64_t> stop_event_id,
                        std::optional<link::ErrorDetailsPlanningFailureJoinFailure> join_failure = std::nullopt,
                        std::optional<std::string> reason_node = std::nullopt,
                        std::optional<link::ErrorReason> error_reason = std::nullopt,
                        const BlendCheckFacts &check = {}, std::optional<TypedError> error = std::nullopt);
  void ResetOutcome(const ResetOutcomeFacts &facts);
  /// An accepted command that ended with an error. The first is recorded
  /// whole; the same one again (command, outcome, error code and reason,
  /// source) is counted, and one record gives their count and duration once
  /// none came for kHistoryEpisodeQuiet.
  void CommandFailed(CommandFinishedFacts facts);
  /// One record, never counted (stored values dropped).
  void CommandFinished(const CommandFinishedFacts &facts);
  /// The engine's wall clock (UTC ns), for the status's times.
  [[nodiscard]] std::int64_t UtcNow() const { return utc_(); }
  /// Entries refused by their format (each also logged).
  [[nodiscard]] std::uint64_t refused() const noexcept { return refused_; }
  /// A run ended: its counts since the last write are written (run_end);
  /// attempts of it never finished, its counts and its flight recorder are
  /// forgotten.
  void ForgetRun(RunId run);

 private:
  /// OD-673: a leaf's previous recorded attempt in the run, as compared:
  /// one per leaf, bounded by the leaf's own inputs and error.
  struct LastRecorded {
    bool present{false};
    link::P4AttemptOutcome outcome{link::P4AttemptOutcome::succeeded};
    std::optional<link::P4AttemptDetail> detail;
    /// Its error without its reference (every error made has its own); null
    /// when none.
    CanonicalValue error;
    std::shared_ptr<const AttemptInputs> inputs;
  };
  /// One run's counts and flight recorder (memory only, reserved at open).
  struct RunRecords {
    /// One per leaf, sorted by node_instance_id.
    std::vector<NodeCountFacts> counts;
    /// OD-673: one per leaf, as `counts`.
    std::vector<LastRecorded> last;
    std::unordered_map<std::string, std::size_t> index;
    /// The leaves counted in the current window.
    std::vector<std::size_t> ran;
    Nanoseconds window_from_ns{};
    std::int64_t window_from_utc_ns{};
    /// The end of the count period, once a counted attempt opened it.
    std::optional<Nanoseconds> deadline;
    /// The last attempts; `next` is the oldest once the ring is full.
    std::vector<AttemptRecordFacts> ring;
    std::size_t next{0U};
    std::uint64_t attempts{0U};
  };
  /// One failed command and its repeats since its first record.
  struct CommandEpisode {
    /// The last one; its `repeat_count` counts the repeats (0: none yet).
    CommandFinishedFacts facts;
    Nanoseconds first_ns{};
    Nanoseconds last_ns{};
  };
  /// Records the episode's repeats, if any.
  void EndEpisode(CommandEpisode &episode);
  /// The window's counts (and a new window from now).
  [[nodiscard]] NodeCountsFacts TakeCounts(RunId run, RunRecords &records, std::string_view reason,
                                           Nanoseconds now, std::int64_t utc);
  /// The count records written (0: none ran, or refused).
  std::size_t WriteCounts(const NodeCountsFacts &counts);
  void SubmitEvent(RunEventFacts entry);
  void Refused(std::string_view what, const std::string &why);

  /// An open attempt's start. Slots [0, open_count_) are open; a closed
  /// slot keeps its node text's buffer for the next attempt.
  struct OpenAttempt {
    RunId run{};
    std::string node_instance_id;
    Nanoseconds started_ns{};
    std::int64_t started_utc_ns{};
  };
  void CloseOpen(std::size_t slot);

  RecordSubmitter &records_;
  const MonotonicClock &clock_;
  const UtcClock utc_;
  LogSink &log_;
  const std::string application_start_id_;
  /// The open attempts' starts, one per (run, node) (a node's new start
  /// replaces its open one). Found by a scan: the open attempts are the
  /// runs' running leaves, few; the facts carry no node slot index.
  std::vector<OpenAttempt> open_;
  std::size_t open_count_{0U};
  std::map<RunId, RunRecords> runs_;
  std::uint64_t refused_{0U};
  /// Refused since the last CountLost, and when the next one may be made.
  std::uint64_t refused_unreported_{0U};
  std::optional<Nanoseconds> next_loss_report_;
  /// At most kMaximumCommandEpisodes.
  std::vector<CommandEpisode> episodes_;
  /// The standalone records' frames (cold: count periods, saves, Resets).
  HistoryEncoder encoder_;
};

// --- AuditFactsIn (template: P2's and P4's frame arenas) ---

namespace audit_detail {

template <class Arena, class T>
[[nodiscard]] link::Seq<double> Reals(Arena &arena, const T &values) {
  double *out = arena.template Make<double>(values.size());
  std::size_t i = 0U;
  for (const double value : values)
    out[i++] = value;
  return {out, values.size()};
}

template <class Arena>
[[nodiscard]] link::Seq<link::SignalReferenceIn> Signals(Arena &arena,
                                                        const std::vector<link::params::SignalReference> &signals) {
  auto *rows = arena.template Make<link::SignalReferenceIn>(signals.size());
  for (std::size_t i = 0U; i < signals.size(); ++i) {
    rows[i].component_id = signals[i].component_id;
    rows[i].signal_name = signals[i].signal_name;
  }
  return {rows, signals.size()};
}

/// The staged output (shared.fbs ProgramValue) as BoundedProgramValue: the same
/// arms in the same order.
template <class Arena>
[[nodiscard]] link::UnionIn<link::BoundedProgramValue> StagedValueIn(Arena &arena, const link::params::ProgramValue &value) {
  namespace params = link::params;
  using link::BoundedProgramValue;
  if (const auto *flag = std::get_if<params::BoolValue>(&value.value)) {
    auto *in = arena.template Make<link::BoolValueIn>(1U);
    in->value = flag->value;
    return {BoundedProgramValue::bool_value, in};
  }
  if (const auto *integer = std::get_if<params::Int64Value>(&value.value)) {
    auto *in = arena.template Make<link::Int64ValueIn>(1U);
    in->value = integer->value;
    return {BoundedProgramValue::int64_value, in};
  }
  if (const auto *real = std::get_if<params::Float64Value>(&value.value)) {
    auto *in = arena.template Make<link::Float64ValueIn>(1U);
    in->value = real->value;
    return {BoundedProgramValue::float64_value, in};
  }
  if (const auto *text = std::get_if<params::TextValue>(&value.value)) {
    auto *in = arena.template Make<link::BoundedTextValueIn>(1U);
    in->value = text->value;
    return {BoundedProgramValue::text_value, in};
  }
  if (const auto *texts = std::get_if<params::TextListValue>(&value.value)) {
    auto *items = arena.template Make<std::string_view>(texts->value.size());
    for (std::size_t i = 0U; i < texts->value.size(); ++i)
      items[i] = texts->value[i];
    auto *in = arena.template Make<link::BoundedTextListValueIn>(1U);
    in->value = {items, texts->value.size()};
    return {BoundedProgramValue::text_list_value, in};
  }
  if (const auto *pose = std::get_if<params::StoredPose>(&value.value)) {
    auto *in = arena.template Make<link::StoredPoseIn>(1U);
    if (std::holds_alternative<params::CellFrameReference>(pose->frame_ref.value)) {
      in->frame_ref = {link::PoseFrameRef::cell_frame, arena.template Make<link::CellFrameReferenceIn>(1U)};
    } else if (const auto *component = std::get_if<params::ComponentFrameReference>(&pose->frame_ref.value)) {
      auto *frame = arena.template Make<link::FrameReferenceIn>(1U);
      frame->component_id = component->frame.component_id;
      frame->frame_id = component->frame.frame_id;
      auto *ref = arena.template Make<link::ComponentFrameReferenceIn>(1U);
      ref->frame = frame;
      in->frame_ref = {link::PoseFrameRef::target_frame, ref};
    } else {
      auto *ref = arena.template Make<link::SceneResourceReferenceIn>(1U);
      ref->scene_resource_id = std::get<params::SceneResourceReference>(pose->frame_ref.value).scene_resource_id;
      in->frame_ref = {link::PoseFrameRef::scene_resource, ref};
    }
    in->position_m = Reals(arena, pose->position_m);
    auto *orientation = arena.template Make<link::PoseOrientationIn>(1U);
    if (pose->orientation.xyzw.has_value())
      orientation->xyzw = Reals(arena, *pose->orientation.xyzw);
    if (pose->orientation.rpy_deg.has_value())
      orientation->rpy_deg = Reals(arena, *pose->orientation.rpy_deg);
    in->orientation = orientation;
    return {BoundedProgramValue::stored_pose_value, in};
  }
  const auto &entry = std::get<params::TcpEntryReference>(value.value);
  auto *target = arena.template Make<link::TargetReferenceIn>(1U);
  target->component_id = entry.target.component_id;
  target->command_target_id = entry.target.command_target_id;
  auto *frame = arena.template Make<link::FrameReferenceIn>(1U);
  frame->component_id = entry.frame.component_id;
  frame->frame_id = entry.frame.frame_id;
  auto *in = arena.template Make<link::TcpEntryReferenceIn>(1U);
  in->target = target;
  in->frame = frame;
  return {BoundedProgramValue::tcp_entry_value, in};
}

template <class T>
[[nodiscard]] std::optional<std::string_view> ViewOf(const std::optional<T> &text) {
  return text.has_value() ? std::optional<std::string_view>(*text) : std::nullopt;
}

}  // namespace audit_detail

template <class Arena>
link::UnionIn<link::P2AuditFacts> AuditFactsIn(Arena &arena, const AuditEvent &event,
                                                            const link::LinkErrorIn *error) {
  using E = AuditEvent;
  return std::visit(
      [&arena, error](const auto &facts) -> link::UnionIn<link::P2AuditFacts> {
        using F = std::decay_t<decltype(facts)>;
        if constexpr (std::is_same_v<F, E::RecoveryActionApplied>) {
          auto *in = arena.template Make<link::P2AuditRecoveryActionAppliedIn>(1U);
          in->offer_id = facts.offer_id;
          in->action_id = facts.action_id;
          in->node_instance_id = facts.node_instance_id;
          in->node_attempt_id = facts.node_attempt_id;
          in->cycle_resumed = facts.cycle_resumed;
          return {link::P2AuditFacts::cycle_recovery_action_applied, in};
        } else if constexpr (std::is_same_v<F, E::HaltResumed>) {
          auto *in = arena.template Make<link::P2AuditHaltResumedIn>(1U);
          in->reason = audit_detail::ViewOf(facts.reason);
          return {link::P2AuditFacts::halt_resumed, in};
        } else if constexpr (std::is_same_v<F, E::ManualResultStaged>) {
          auto *in = arena.template Make<link::P2AuditManualResultStagedIn>(1U);
          in->node_instance_id = facts.node_instance_id;
          in->node_attempt_id = facts.node_attempt_id;
          in->outcome = facts.outcome;
          if (facts.output.has_value())
            in->output = audit_detail::StagedValueIn(arena, *facts.output);
          return {link::P2AuditFacts::manual_result_staged, in};
        } else if constexpr (std::is_same_v<F, E::OperatorChoiceAnswered>) {
          auto *in = arena.template Make<link::P2AuditOperatorChoiceAnsweredIn>(1U);
          in->node_instance_id = facts.node_instance_id;
          in->node_attempt_id = facts.node_attempt_id;
          in->option_id = facts.option_id;
          in->label = facts.label;
          in->result = facts.result;
          in->request_key = facts.request_key;
          in->source_label = facts.source_label;
          return {link::P2AuditFacts::program_operator_choice_answered, in};
        } else if constexpr (std::is_same_v<F, E::HeldFailureResolutionRefused>) {
          auto *in = arena.template Make<link::P2AuditHeldFailureResolutionRefusedIn>(1U);
          in->node_instance_id = facts.node_instance_id;
          in->code = facts.code;
          return {link::P2AuditFacts::held_failure_resolution_refused, in};
        } else if constexpr (std::is_same_v<F, E::MockSimulation>) {
          auto *in = arena.template Make<link::P2AuditMockSimulationIn>(1U);
          in->node_instance_id = facts.node_instance_id;
          in->node_attempt_id = facts.node_attempt_id;
          in->node_start_index = facts.node_start_index;
          in->started_at_ns = facts.started_at_ns;
          in->applied = audit_detail::Signals(arena, facts.applied);
          in->inactive = audit_detail::Signals(arena, facts.inactive);
          return {link::P2AuditFacts::program_node_mock_simulation, in};
        } else if constexpr (std::is_same_v<F, E::RuntimeControlsReset>) {
          auto *in = arena.template Make<link::P2AuditRuntimeControlsResetIn>(1U);
          in->request_key = facts.request_key;
          in->source_label = audit_detail::ViewOf(facts.source_label);
          in->action_id = facts.action_id;
          return {link::P2AuditFacts::program_runtime_controls_reset, in};
        } else if constexpr (std::is_same_v<F, E::NodeRetry>) {
          auto *in = arena.template Make<link::P2AuditNodeRetryIn>(1U);
          in->node_instance_id = facts.node_instance_id;
          in->retry_count = facts.retry_count;
          return {link::P2AuditFacts::program_node_retry, in};
        } else {
          static_assert(std::is_same_v<F, E::MotionFailed>);
          auto *in = arena.template Make<link::P2AuditMotionFailedIn>(1U);
          in->node_instance_id = facts.node_instance_id;
          in->node_attempt_id = facts.node_attempt_id;
          in->scene_resource_id = audit_detail::ViewOf(facts.scene_resource_id);
          in->error = error;
          in->retry_number = facts.retry_number;
          in->retry_limit = facts.retry_limit;
          if (facts.rejected_pose) in->rejected_pose = RejectedPoseView(arena, *facts.rejected_pose, false);
          return {link::P2AuditFacts::program_motion_failed, in};
        }
      },
      event.facts);
}

}  // namespace manyforge::program_engine
