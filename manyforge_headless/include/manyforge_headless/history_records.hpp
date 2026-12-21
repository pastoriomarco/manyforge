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
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::link {
struct P4BatchLoss;
struct P4NodeAttempt;
struct P4RecordFrame;
struct P4ResetOutcomeRecord;
struct P4RunEvent;
}  // namespace manyforge::link

namespace manyforge::headless {

/// `manyforge.activity_event.v5` (contract §7; OD-510 (5): one bump for all
/// 0.5.0 row changes): v2 plus the node attempt's `caused_by` and `ended_by`
/// and the outcome `stopped_by_earlier_failure` (v3), the outcome
/// `not_started` with its cause as its error (v4, OD-440), and in v5 the
/// node attempt's `assessment`, its deciding F4 typed or null (OD-505 (71)),
/// and the omittable I/O result detail (OD-578 (6)). OD-508 removed v3's
/// `triggers`. The whole payload stays within
/// History's one record ceiling (kMaximumHistorianPayloadBytes, OD-510 (4)).
/// Stored events keep their own version (v2-v4 rows read as recorded):
/// History reads payloads as recorded and checks only what it writes.
inline constexpr std::string_view kActivityEventSchemaVersion =
    "manyforge.activity_event.v5";
/// OD-455: the counts of a run's instant nodes in one window, and the run's
/// flight recorder (its last 200 attempts at a failure, Stop, Halt or
/// alarm): the record JSON's own `schema_version` (p4.fbs P4Record json
/// names), checked by their builders.
inline constexpr std::string_view kProgramNodeCountsSchemaVersion =
    "manyforge.program_node_counts.v1";
inline constexpr std::string_view kProgramFlightRecorderSchemaVersion =
    "manyforge.program_flight_recorder.v1";
/// The keys that held text in a Program run and the largest text each held
/// (OD-642 measurement), written once when the run ends.
inline constexpr std::string_view kProgramRunTextSizesSchemaVersion =
    "manyforge.program_run_text_sizes.v1";
/// The producer name of the engine's lost records (as the runner's).
inline constexpr std::string_view kProgramHistoryPublisher =
    "program_runner_history_publisher";

/// One activity record (`activity_event.v5`) as its History event; the
/// event is stamped `now` (Headless's event clock, `clock_owner`
/// `headless:<start>`, and UTC nanoseconds) unless the record carries its
/// own end time (the Runner's, `program_runner:<start>`).
/// `error_reference`: the record's writer keeps the record's error whole
/// under this History key (OD-547 (1), core::ErrorReferenceText of the
/// error's `reference`), written at the payload's top level.
[[nodiscard]] HistorianEvent
ActivityRecordEvent(content_identity::CanonicalValue record,
                    const std::string &application_start_id, std::int64_t now_ns,
                    std::int64_t now_utc_ns,
                    std::optional<std::string> error_reference = std::nullopt);

/// `manyforge.program_node_counts.v1` as its History event
/// (`program_node_counts`, INFO, at the window's end), checked strictly.
[[nodiscard]] HistorianEvent
ProgramNodeCountsEvent(const content_identity::CanonicalValue &record);
/// `manyforge.program_flight_recorder.v1` as its History event
/// (`program_flight_recorder`, WARN, at its trigger; it opens a failure
/// capture), checked strictly.
[[nodiscard]] HistorianEvent
ProgramFlightRecorderEvent(const content_identity::CanonicalValue &record);

/// `manyforge.program_run_text_sizes.v1` as its History event
/// (`program_run_text_sizes`, INFO, at the run's end), checked strictly.
[[nodiscard]] HistorianEvent
ProgramRunTextSizesEvent(const content_identity::CanonicalValue &record);

/// One model-receiver record (a model attempt or a scene-selection build
/// summary) and its identity: the record's `model_attempt_id` or
/// `selection_build_id`.
struct ProgramModelAttempt final {
  HistorianEvent event;
  std::string record_id;
};
[[nodiscard]] ProgramModelAttempt
ProgramModelAttemptEvent(content_identity::CanonicalValue record);
/// `manyforge.program_model_receiver_commit.v1`: `record_id` names the
/// committed record.
[[nodiscard]] content_identity::CanonicalValue
ProgramModelAttemptReceipt(const ProgramModelAttempt &attempt,
                           IEventHistoryStore::AppendStatus status);

// The activity records of a Program run (were activity_history.py and
// program_run_history.py), each from the record's JSON (Headless's own
// records, the flight recorder's attempts) or from its typed P4 table (the
// engine's records): one builder, the same row. The typed form reads only the
// members the row takes, each written by the schema's canonical writer
// (MemberToCanonicalValue), so the row is the one its JSON gives.
[[nodiscard]] content_identity::CanonicalValue
NodeAttemptActivityRecord(const content_identity::CanonicalValue &attempt);
[[nodiscard]] content_identity::CanonicalValue
NodeAttemptActivityRecord(const link::P4NodeAttempt &attempt);
[[nodiscard]] content_identity::CanonicalValue
RunEventActivityRecord(const content_identity::CanonicalValue &entry);
[[nodiscard]] content_identity::CanonicalValue
RunEventActivityRecord(const link::P4RunEvent &entry);
/// `lost_since_last_batch` {count, first_lost_utc_ns, last_lost_utc_ns}.
[[nodiscard]] content_identity::CanonicalValue
RecordsLostActivityRecord(const content_identity::CanonicalValue &loss);
[[nodiscard]] content_identity::CanonicalValue
RecordsLostActivityRecord(const link::P4BatchLoss &loss);
/// A Program Reset terminal {outcome, error, reset}.
[[nodiscard]] content_identity::CanonicalValue
ProgramResetActivityRecord(const content_identity::CanonicalValue &body);
[[nodiscard]] content_identity::CanonicalValue
ProgramResetActivityRecord(const link::P4ResetOutcomeRecord &body);

/// One verified P4 record (p4.fbs `P4RecordFrame`: a node-attempt batch, a
/// Program Reset outcome, node counts or a flight recorder) as its History
/// events, in order, chosen by its kind (the union type). Attempts, run
/// events, losses and Reset outcomes go through the typed builders above;
/// node counts and flight recorders through their record's JSON, written by
/// the schema's canonical writer (OD-470 (be) 107: the stored bytes stay
/// identical). An
/// entry that cannot be made into an event is handed to `failed` (its code,
/// and no text: the caller's error is the code), counted by the caller as a
/// lost record; the others still are made. Throws link::schema_json::SchemaJsonError, before any
/// event is made, when a member it reads holds a value outside its schema
/// (an enum or union value it does not declare). `now_ns` is the host's raw
/// CLOCK_MONOTONIC, the Runner's clock: a record without its own time (a
/// Reset outcome, a batch's lost records) is stamped with it under
/// `program_runner:<start>`.
[[nodiscard]] std::vector<HistorianEvent> ProgramRecordEvents(
    const link::P4RecordFrame &record,
    const std::string &application_start_id, std::int64_t now_ns,
    std::int64_t now_utc_ns,
    const std::function<void(const std::string &, const std::string &)> &failed);

} // namespace manyforge::headless
