#pragma once

// The History records of a Program run and of the History producers, made
// into History events (industrial execution S1.10b, OD-416 D4): one C++
// implementation for the Manager's historian (the Program engine's records on
// P4, the model-attempt commit on manager-history.sock) and for Headless's
// own records (HeadlessApiCore). Moved out of headless_api_core.cpp (the
// event builders) and ported from manyforge_headless_api/activity_history.py
// and program_run_history.py (the record builders; those are deleted).
// Refusals are OperatorAlarmError with today's codes; pure, no I/O, no lock.

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_headless/event_historian.hpp>

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::headless {

/// `manyforge.activity_event.v4` (contract §7): v2 plus the node attempt's
/// `caused_by`, `ended_by` and `triggers` and the outcome
/// `stopped_by_earlier_failure` (v3), and the outcome `not_started` with its
/// cause as its error (v4, OD-440). Stored events keep their own version:
/// History reads payloads as recorded and checks only what it writes.
inline constexpr std::string_view kActivityEventSchemaVersion =
    "manyforge.activity_event.v4";
/// The P4 record kinds the historian takes (program_link.hpp P4).
inline constexpr std::string_view kNodeAttemptBatchSchemaVersion =
    "manyforge.program_node_attempt_batch.v4";
inline constexpr std::string_view kProgramResetOutcomeSchemaVersion =
    "manyforge.program_reset_outcome.v1";
/// OD-455: the counts of a run's instant nodes in one window, and the run's
/// flight recorder (its last 200 attempts at a failure, Stop, Halt or
/// alarm).
inline constexpr std::string_view kProgramNodeCountsSchemaVersion =
    "manyforge.program_node_counts.v1";
inline constexpr std::string_view kProgramFlightRecorderSchemaVersion =
    "manyforge.program_flight_recorder.v1";
/// The producer name of the engine's lost records (as the runner's).
inline constexpr std::string_view kProgramHistoryPublisher =
    "program_runner_history_publisher";

/// One activity record (`activity_event.v4`) as its History event; the
/// event is stamped `now` unless the record carries its own end time.
[[nodiscard]] HistorianEvent
ActivityRecordEvent(content_identity::CanonicalValue record,
                    const std::string &application_start_id, std::int64_t now_ns,
                    const std::string &now_wall);

/// `manyforge.program_node_counts.v1` as its History event
/// (`program_node_counts`, INFO, at the window's end), checked strictly.
[[nodiscard]] HistorianEvent
ProgramNodeCountsEvent(const content_identity::CanonicalValue &record);
/// `manyforge.program_flight_recorder.v1` as its History event
/// (`program_flight_recorder`, WARN, at its trigger; it opens a failure
/// capture), checked strictly.
[[nodiscard]] HistorianEvent
ProgramFlightRecorderEvent(const content_identity::CanonicalValue &record);

/// One Program model attempt and its identity.
struct ProgramModelAttempt final {
  HistorianEvent event;
  std::string model_attempt_id;
};
[[nodiscard]] ProgramModelAttempt
ProgramModelAttemptEvent(content_identity::CanonicalValue record);
/// `manyforge.program_model_attempt_commit.v1`.
[[nodiscard]] content_identity::CanonicalValue
ProgramModelAttemptReceipt(const ProgramModelAttempt &attempt,
                           IEventHistoryStore::AppendStatus status);

// The activity records of a Program run (were activity_history.py and
// program_run_history.py).
[[nodiscard]] content_identity::CanonicalValue
NodeAttemptActivityRecord(const content_identity::CanonicalValue &attempt);
[[nodiscard]] content_identity::CanonicalValue
RunEventActivityRecord(const content_identity::CanonicalValue &entry);
/// `lost_since_last_batch` {count, first_lost_wall, last_lost_wall}.
[[nodiscard]] content_identity::CanonicalValue
RecordsLostActivityRecord(const content_identity::CanonicalValue &loss);
/// A Program Reset terminal {outcome, error, reset}.
[[nodiscard]] content_identity::CanonicalValue
ProgramResetActivityRecord(const content_identity::CanonicalValue &body);

/// One record of P4 (a node-attempt batch, a Program Reset outcome, node
/// counts or a flight recorder) as its History events, in order. An entry that cannot be
/// made into an event is handed to `failed` (code, message), counted by the
/// caller as a lost record; the others still are made.
[[nodiscard]] std::vector<HistorianEvent> ProgramRecordEvents(
    const content_identity::CanonicalValue &record,
    const std::string &application_start_id, std::int64_t now_ns,
    const std::string &now_wall,
    const std::function<void(const std::string &, const std::string &)> &failed);

} // namespace manyforge::headless
