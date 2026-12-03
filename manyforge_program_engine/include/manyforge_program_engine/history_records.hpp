#pragma once

// The History records the engine sends on P4 (slice S2.5; contract §1 P4,
// §7; OD-411 R18; O13). Runner map: manyforge_program_runner/diagnostics.py
// `program_run_event`, and the node-attempt facts the runner posted to
// Headless (`manyforge_headless_api/models.py` ProgramNodeAttemptFacts,
// ProgramRunEventFacts).
//
// The batch (`manyforge.program_node_attempt_batch.v4`) is composed by the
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
//   `end_reached`; D14, D27), null for every other node;
// - `triggers`: the motion's trigger record as its result carried it (D30,
//   D35), null when the node has none.
// Every v2 member keeps its name and meaning. The run event is unchanged.
//
// v4 against v3 (OD-440): `outcome` adds `not_started`, a Start held before
// admission, from when the Program reached the node to when its hold ended
// (the node's next attempt, the run's end); its `error` is the cause (the
// Stop's fence with its `hold_revision`, or `simulation_not_playing`).
//
// OD-455 (History records what debugging needs): an attempt of an instant
// node kind (catalog_rules.hpp CountedInHistory: Timer, Check condition, Set
// value, Check value) that succeeded or failed gets no batch entry; it is
// counted per node in `manyforge.program_node_counts.v1`, written every
// count period (5 s) while such nodes run, at the run's end and with each
// flight-recorder save. Every attempt, counted ones included, also goes into
// the run's flight recorder: a ring of its last 200 attempts, kept in memory
// and saved as `manyforge.program_flight_recorder.v1` when the run fails,
// takes a failure pause, is touched by a Stop or Halt, or the cell latches.
// Both records go on P4 as standalone records (RecordSubmitter::SubmitRecord).

#include "manyforge_program_engine/clock.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/records_writer.hpp"
#include "manyforge_program_engine/types.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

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
  /// succeeded | failed | interrupted | stopped | preempted |
  /// stopped_by_earlier_failure | not_started.
  std::string outcome;
  /// Exactly when failed, interrupted or not_started (its cause).
  std::optional<TypedError> error;
  std::optional<std::string> scene_operation;
  std::optional<std::string> scene_resource_id;
  /// Exactly when stopped_by_earlier_failure.
  std::optional<NodeAttempt> caused_by;
  std::optional<std::string> ended_by;
  std::optional<CanonicalValue> triggers;
};

/// One run event: its start, its end or an audit event (diagnostics.py
/// `program_run_event`), stamped at production.
struct RunEventFacts {
  RunId program_run_id{};
  /// [a-z0-9_]{1,64}: `program_run_started`, `program_run_finished`, ...
  std::string event;
  /// [a-z_]{1,64}.
  std::string outcome;
  Nanoseconds occurred_at_ns{};
  std::int64_t occurred_at_utc_ns{};
  std::optional<TypedError> error;
  /// At most 29 members.
  CanonicalValue::Object facts;
};

/// The attempt entry, or why it does not fit the format.
[[nodiscard]] std::variant<CanonicalValue, std::string> NodeAttemptRecord(
    const AttemptRecordFacts &facts);
/// The run event entry, or why it does not fit the format.
[[nodiscard]] std::variant<CanonicalValue, std::string> RunEventRecord(
    const RunEventFacts &facts);

/// One Program Reset's outcome (`manyforge.program_reset_outcome.v1`, the
/// runner's ProgramResetOutcomeRequest body with its schema): outcome
/// succeeded | refused | failed | unknown; `error` {code, message} exactly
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
};
[[nodiscard]] std::variant<CanonicalValue, std::string> ResetOutcomeRecord(
    const ResetOutcomeFacts &facts);

/// OD-455: the records of instant nodes and of the flight recorder.
inline constexpr std::string_view kProgramNodeCountsSchema = "manyforge.program_node_counts.v1";
inline constexpr std::string_view kProgramFlightRecorderSchema =
    "manyforge.program_flight_recorder.v1";
/// The count period: counts are written this long after the first counted
/// attempt of a window (a deadline of the records path, never of a run).
inline constexpr Nanoseconds kNodeCountsPeriod = 5'000'000'000;
/// The attempts a flight recorder keeps per run.
inline constexpr std::size_t kFlightRecorderAttempts = 200U;
/// The nodes one count record lists; a window with more is split in parts.
inline constexpr std::size_t kNodeCountsPerRecord = 512U;
/// A flight-recorder attempt keeps the first 256 bytes of its error message.
inline constexpr std::size_t kFlightRecorderMessageBytes = 256U;
/// History keeps a payload of at most 256 KiB (event_historian.hpp
/// kMaximumHistorianPayloadBytes); 1 KiB of it is left for the members
/// History adds (its clock owner and row text).
inline constexpr std::size_t kMaximumProgramRecordBytes = 255U * 1024U;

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

/// A flight recorder's `counts`: the window, its totals and the number of
/// `program_node_counts.v1` records (`parts`) that list its nodes at the
/// same instant (reason `flight_recorder`; 0 when no counted node ran since
/// the last count row); or why it does not fit the format. The nodes
/// themselves are only in those records, so the flight recorder's size does
/// not grow with the Program.
[[nodiscard]] std::variant<CanonicalValue, std::string> NodeCountsSummary(const NodeCountsFacts &facts,
                                                                          std::uint64_t parts);
/// The window's `program_node_counts.v1` records, one per part (at most 512
/// nodes, and within kMaximumProgramRecordBytes), each with the window and
/// its totals; or why the window does not fit the format.
[[nodiscard]] std::variant<std::vector<CanonicalValue>, std::string> NodeCountsRecords(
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

/// The `program_flight_recorder.v1` record (each attempt's error message
/// cut to 256 bytes), or why it does not fit the format.
[[nodiscard]] std::variant<CanonicalValue, std::string> FlightRecorderRecord(
    const FlightRecorderFacts &facts);

/// The engine's History producer (runtime.py `_NodeAttemptHistory`,
/// `_record_run_started`, `_record_run_finished`, `_record_reset`): stamps
/// each entry at production on the engine's clocks and hands it to the
/// records writer. An entry that does not fit its format is dropped,
/// counted and logged (OD-215). Event loop only; memory only.
class HistoryRecorder {
 public:
  HistoryRecorder(RecordSubmitter &records, const MonotonicClock &clock, UtcClock utc, LogSink &log,
                  std::string application_start_id);

  /// One counted leaf of a run (OD-455).
  struct CountedNode {
    std::string node_instance_id;
    std::string node_id;
  };
  /// A run opened: its counts and its flight recorder are reserved here
  /// (`counted`: its leaves of an instant kind).
  void OpenRun(RunId run, std::vector<CountedNode> counted);
  /// An attempt began (its start stamps).
  void AttemptStarted(const NodeAttempt &attempt);
  /// It ended: `facts` without times; the times come from its start and now.
  /// It goes into the run's flight recorder; an attempt of a counted kind
  /// (`counted`) that succeeded or failed is counted, any other gets its
  /// batch entry.
  void AttemptFinished(AttemptRecordFacts facts, bool counted);
  /// Writes the run's counts since its last write (`reason` run_end or
  /// period); nothing when no counted node ran since.
  void FlushCounts(RunId run, std::string_view reason);
  /// Writes the counts of each run whose count period ended.
  void FlushDueCounts();
  /// The earliest end of a count period, over the runs with counts to write.
  [[nodiscard]] std::optional<Nanoseconds> Deadline() const;
  /// Saves the run's flight recorder with the counts of this instant.
  void SaveFlightRecorder(RunId run, FlightRecorderTrigger trigger);
  void RunEvent(RunId run, std::string event, std::string outcome, CanonicalValue::Object facts,
                std::optional<TypedError> error = std::nullopt);
  void ResetOutcome(const ResetOutcomeFacts &facts);
  /// The engine's wall clock (UTC ns), for the status's times.
  [[nodiscard]] std::int64_t UtcNow() const { return utc_(); }
  /// Entries refused by their format (each also logged).
  [[nodiscard]] std::uint64_t refused() const noexcept { return refused_; }
  /// A run ended: its counts since the last write are written (run_end);
  /// attempts of it never finished, its counts and its flight recorder are
  /// forgotten.
  void ForgetRun(RunId run);

 private:
  /// One run's counts and flight recorder (memory only, reserved at open).
  struct RunRecords {
    /// One per counted leaf, sorted by node_instance_id.
    std::vector<NodeCountFacts> counts;
    std::unordered_map<std::string, std::size_t> index;
    /// The counted leaves that ran in the current window.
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
  /// The window's counts (and a new window from now).
  [[nodiscard]] NodeCountsFacts TakeCounts(RunId run, RunRecords &records, std::string_view reason,
                                           Nanoseconds now, std::int64_t utc);
  /// The count records written (0: none ran, or refused).
  std::size_t WriteCounts(const NodeCountsFacts &counts);
  void Refused(std::string_view what, const std::string &why);

  RecordSubmitter &records_;
  const MonotonicClock &clock_;
  const UtcClock utc_;
  LogSink &log_;
  const std::string application_start_id_;
  /// (run, node) -> (monotonic, UTC) of the open attempt's start.
  std::map<std::pair<RunId, std::string>, std::pair<Nanoseconds, std::int64_t>> open_;
  std::map<RunId, RunRecords> runs_;
  std::uint64_t refused_{0U};
};

/// UTC nanoseconds as Python's `datetime.fromtimestamp(ns / 1e9,
/// timezone.utc).isoformat()` (microseconds, `+00:00`).
[[nodiscard]] std::string WallTime(std::int64_t utc_ns);

}  // namespace manyforge::program_engine
