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

#include "manyforge_program_engine/clock.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/records_writer.hpp"
#include "manyforge_program_engine/types.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <variant>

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

/// The engine's History producer (runtime.py `_NodeAttemptHistory`,
/// `_record_run_started`, `_record_run_finished`, `_record_reset`): stamps
/// each entry at production on the engine's clocks and hands it to the
/// records writer. An entry that does not fit its format is dropped,
/// counted and logged (OD-215). Event loop only; memory only.
class HistoryRecorder {
 public:
  HistoryRecorder(RecordSubmitter &records, const MonotonicClock &clock, UtcClock utc, LogSink &log);

  /// An attempt began (its start stamps).
  void AttemptStarted(const NodeAttempt &attempt);
  /// It ended: `facts` without times; the times come from its start and now.
  void AttemptFinished(AttemptRecordFacts facts);
  void RunEvent(RunId run, std::string event, std::string outcome, CanonicalValue::Object facts,
                std::optional<TypedError> error = std::nullopt);
  void ResetOutcome(const ResetOutcomeFacts &facts);
  /// The engine's wall clock (UTC ns), for the status's times.
  [[nodiscard]] std::int64_t UtcNow() const { return utc_(); }
  /// Entries refused by their format (each also logged).
  [[nodiscard]] std::uint64_t refused() const noexcept { return refused_; }
  /// A run ended: attempts of it never finished are forgotten.
  void ForgetRun(RunId run);

 private:
  void Refused(std::string_view what, const std::string &why);

  RecordSubmitter &records_;
  const MonotonicClock &clock_;
  const UtcClock utc_;
  LogSink &log_;
  /// (run, node) -> (monotonic, UTC) of the open attempt's start.
  std::map<std::pair<RunId, std::string>, std::pair<Nanoseconds, std::int64_t>> open_;
  std::uint64_t refused_{0U};
};

/// UTC nanoseconds as Python's `datetime.fromtimestamp(ns / 1e9,
/// timezone.utc).isoformat()` (microseconds, `+00:00`).
[[nodiscard]] std::string WallTime(std::int64_t utc_ns);

}  // namespace manyforge::program_engine
