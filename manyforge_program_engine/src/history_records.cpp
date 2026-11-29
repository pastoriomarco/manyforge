#include "manyforge_program_engine/history_records.hpp"

#include <cmath>
#include <iterator>
#include <utility>
#include <cstdio>
#include <ctime>
#include <exception>
#include <set>

namespace manyforge::program_engine {
namespace {

using Object = CanonicalValue::Object;

constexpr double kMaximumSafeInteger = 9007199254740991.0;
/// models.py MAX_IDENTITY_BYTES.
constexpr std::size_t kMaximumIdentityBytes = 256U;
constexpr std::size_t kMaximumRunEventFacts = 29U;

[[nodiscard]] CanonicalValue Str(std::string text) { return CanonicalValue(std::move(text)); }
[[nodiscard]] CanonicalValue OptionalStr(const std::optional<std::string> &text) {
  return text.has_value() ? Str(*text) : CanonicalValue();
}
[[nodiscard]] CanonicalValue Count(const std::uint64_t value) {
  return CanonicalValue(static_cast<double>(value));
}

[[nodiscard]] bool Identity(const std::string &text) {
  return !text.empty() && text.size() <= kMaximumIdentityBytes &&
         content_identity::is_utf8_nfc(text);
}

[[nodiscard]] bool Pattern(const std::string &text, const bool digits) {
  if (text.empty() || text.size() > 64U)
    return false;
  for (const char c : text)
    if (!((c >= 'a' && c <= 'z') || c == '_' || (digits && c >= '0' && c <= '9')))
      return false;
  return true;
}

[[nodiscard]] bool RunNumber(const std::uint64_t value) {
  return value >= 1U && static_cast<double>(value) <= kMaximumSafeInteger;
}

[[nodiscard]] CanonicalValue ErrorEntry(const TypedError &error) {
  return CanonicalValue(Object{
      {"code", Str(error.code)},
      {"message", error.message.empty() ? CanonicalValue() : Str(error.message)},
      {"details", error.details.empty() ? CanonicalValue() : CanonicalValue(error.details)},
  });
}

}  // namespace

std::string WallTime(const std::int64_t utc_ns) {
  const std::int64_t seconds =
      utc_ns >= 0 ? utc_ns / 1'000'000'000 : (utc_ns - 999'999'999) / 1'000'000'000;
  const std::int64_t micros = (utc_ns - seconds * 1'000'000'000) / 1000;
  const std::time_t time = static_cast<std::time_t>(seconds);
  std::tm parts{};
  ::gmtime_r(&time, &parts);
  char text[64];
  std::strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%S", &parts);
  std::string wall(text);
  if (micros != 0) {
    char fraction[32];
    std::snprintf(fraction, sizeof(fraction), ".%06lld", static_cast<long long>(micros));
    wall += fraction;
  }
  return wall + "+00:00";
}

std::variant<CanonicalValue, std::string> NodeAttemptRecord(const AttemptRecordFacts &facts) {
  static const std::set<std::string> kOutcomes{
      "succeeded", "failed", "interrupted", "stopped", "preempted",
      "stopped_by_earlier_failure", "not_started"};
  static const std::set<std::string> kEndedBy{"target", "commit", "condition", "end_reached"};
  if (!RunNumber(facts.attempt.program_run_id) || !RunNumber(facts.attempt.node_attempt_id))
    return std::string("the attempt's run or attempt number is out of range");
  if (!Identity(facts.attempt.node_instance_id) || !Identity(facts.node_id))
    return std::string("the attempt's node identity is empty, oversized or not NFC");
  if (!kOutcomes.contains(facts.outcome))
    return "unknown node attempt outcome '" + facts.outcome + "'";
  // v4: a `not_started` attempt carries its cause as its error (OD-440).
  const bool errored = facts.outcome == "failed" || facts.outcome == "interrupted" ||
                       facts.outcome == "not_started";
  if (facts.error.has_value() != errored)
    return std::string(
        "a node attempt carries its error exactly when it failed, was interrupted or was not started");
  if (facts.error.has_value() && !Identity(facts.error->code))
    return std::string("the attempt's error code is empty or oversized");
  const bool caused = facts.outcome == "stopped_by_earlier_failure";
  if (facts.caused_by.has_value() != caused)
    return std::string(
        "a node attempt names caused_by exactly when it was stopped by an earlier failure");
  if (facts.caused_by.has_value() &&
      (!Identity(facts.caused_by->node_instance_id) ||
       !RunNumber(facts.caused_by->node_attempt_id)))
    return std::string("the attempt's caused_by is malformed");
  if (facts.ended_by.has_value() && !kEndedBy.contains(*facts.ended_by))
    return "unknown ended_by '" + *facts.ended_by + "'";
  if (facts.finished_at_ns < 0 || !std::isfinite(facts.duration_ms) || facts.duration_ms < 0.0)
    return std::string("the attempt's end time or duration is invalid");
  for (const auto &text : {facts.scene_operation, facts.scene_resource_id})
    if (text.has_value() && !Identity(*text))
      return std::string("the attempt's scene identity is empty, oversized or not NFC");
  try {
    return CanonicalValue(Object{
        {"program_run_id", Count(facts.attempt.program_run_id)},
        {"node_instance_id", Str(facts.attempt.node_instance_id)},
        {"node_id", Str(facts.node_id)},
        {"node_attempt_id", Count(facts.attempt.node_attempt_id)},
        {"started_at_wall", Str(WallTime(facts.started_at_utc_ns))},
        {"finished_at_ns", Str(std::to_string(facts.finished_at_ns))},
        {"finished_at_wall", Str(WallTime(facts.finished_at_utc_ns))},
        {"duration_ms", CanonicalValue(facts.duration_ms)},
        {"outcome", Str(facts.outcome)},
        {"error", facts.error.has_value() ? ErrorEntry(*facts.error) : CanonicalValue()},
        {"scene_operation", OptionalStr(facts.scene_operation)},
        {"scene_resource_id", OptionalStr(facts.scene_resource_id)},
        {"caused_by", facts.caused_by.has_value()
                          ? CanonicalValue(Object{
                                {"node_instance_id", Str(facts.caused_by->node_instance_id)},
                                {"node_attempt_id", Count(facts.caused_by->node_attempt_id)},
                            })
                          : CanonicalValue()},
        {"ended_by", OptionalStr(facts.ended_by)},
        {"triggers", facts.triggers.has_value() ? *facts.triggers : CanonicalValue()},
    });
  } catch (const std::exception &error) {
    return std::string("the attempt cannot be encoded: ") + error.what();
  }
}

std::variant<CanonicalValue, std::string> ResetOutcomeRecord(const ResetOutcomeFacts &facts) {
  static const std::set<std::string> kOutcomes{"succeeded", "refused", "failed", "unknown"};
  if (!kOutcomes.contains(facts.outcome))
    return "unknown Reset outcome '" + facts.outcome + "'";
  if (facts.error.has_value() != (facts.outcome != "succeeded"))
    return std::string("a Reset outcome carries its error exactly when it did not succeed");
  if (facts.error.has_value() && !Identity(facts.error->code))
    return std::string("the Reset outcome's error code is empty or oversized");
  if (facts.program_run_id.has_value() && !RunNumber(*facts.program_run_id))
    return std::string("the Reset outcome's run number is out of range");
  try {
    Object out{
        {"schema_version", Str("manyforge.program_reset_outcome.v1")},
        {"outcome", Str(facts.outcome)},
        {"reset", CanonicalValue(Object{
                      {"reload_initial_scene", CanonicalValue(facts.reload_initial_scene)},
                      {"reset_robot_position", CanonicalValue(facts.reset_robot_position)},
                      {"reset_stored_values", CanonicalValue(facts.reset_stored_values)},
                      {"program_run_id", facts.program_run_id.has_value()
                                             ? Count(*facts.program_run_id)
                                             : CanonicalValue()},
                      {"program_revision", OptionalStr(facts.program_revision)},
                      {"applied_record_digest", OptionalStr(facts.applied_record_digest)},
                      {"scene_revision_id", facts.scene_revision_id.has_value() ? CanonicalValue(static_cast<double>(*facts.scene_revision_id)) : CanonicalValue()},
                      {"scene_content_hash", OptionalStr(facts.scene_content_hash)},
                      {"cause_code", OptionalStr(facts.cause_code)},
                  })},
    };
    if (facts.error.has_value()) {
      // History keeps the first 2 KiB of each text (runtime.py `_record_reset`).
      std::string message = facts.error->message.substr(0U, 2048U);
      while (!message.empty() && !content_identity::is_utf8_nfc(message))
        message.pop_back();
      out.emplace_back("error", CanonicalValue(Object{{"code", Str(facts.error->code)},
                                                      {"message", Str(std::move(message))}}));
    }
    return CanonicalValue(std::move(out));
  } catch (const std::exception &error) {
    return std::string("the Reset outcome cannot be encoded: ") + error.what();
  }
}

std::variant<CanonicalValue, std::string> RunEventRecord(const RunEventFacts &facts) {
  if (!RunNumber(facts.program_run_id))
    return std::string("the run event's run number is out of range");
  if (!Pattern(facts.event, true))
    return "the run event name '" + facts.event + "' does not fit [a-z0-9_]{1,64}";
  if (!Pattern(facts.outcome, false))
    return "the run event outcome '" + facts.outcome + "' does not fit [a-z_]{1,64}";
  if (facts.occurred_at_ns < 0)
    return std::string("the run event's time is negative");
  if (facts.facts.size() > kMaximumRunEventFacts)
    return std::string("a run event carries at most 29 facts");
  if (facts.error.has_value() && !Identity(facts.error->code))
    return std::string("the run event's error code is empty or oversized");
  try {
    return CanonicalValue(Object{
        {"program_run_id", Count(facts.program_run_id)},
        {"event", Str(facts.event)},
        {"outcome", Str(facts.outcome)},
        {"occurred_at_ns", Str(std::to_string(facts.occurred_at_ns))},
        {"occurred_at_wall", Str(WallTime(facts.occurred_at_utc_ns))},
        {"error", facts.error.has_value() ? ErrorEntry(*facts.error) : CanonicalValue()},
        {"facts", CanonicalValue(facts.facts)},
    });
  } catch (const std::exception &error) {
    return std::string("the run event cannot be encoded: ") + error.what();
  }
}

// ---------------------------------------------------------------------------
// HistoryRecorder
// ---------------------------------------------------------------------------

HistoryRecorder::HistoryRecorder(RecordSubmitter &records, const MonotonicClock &clock,
                                 UtcClock utc, LogSink &log)
    : records_(records), clock_(clock), utc_(std::move(utc)), log_(log) {}

void HistoryRecorder::AttemptStarted(const NodeAttempt &attempt) {
  open_[{attempt.program_run_id, attempt.node_instance_id}] = {clock_.Now(), utc_()};
}

void HistoryRecorder::AttemptFinished(AttemptRecordFacts facts) {
  const Nanoseconds now = clock_.Now();
  const std::int64_t wall = utc_();
  const auto found = open_.find({facts.attempt.program_run_id, facts.attempt.node_instance_id});
  const auto started = found != open_.end() ? found->second : std::pair{now, wall};
  if (found != open_.end())
    open_.erase(found);
  facts.started_at_utc_ns = started.second;
  facts.finished_at_ns = now;
  facts.finished_at_utc_ns = wall;
  // runtime.py: round((finished - started) / 1e6, 3).
  facts.duration_ms = std::round(static_cast<double>(now - started.first) / 1e3) / 1e3;
  if (facts.duration_ms < 0.0)
    facts.duration_ms = 0.0;
  if (facts.error.has_value()) {
    // runtime.py `_ATTEMPT_MESSAGE_BYTES`: the first 2 KiB of the message.
    std::string &message = facts.error->message;
    if (message.size() > 2048U) {
      message.resize(2048U);
      while (!message.empty() && !content_identity::is_utf8_nfc(message))
        message.pop_back();
    }
  }
  auto entry = NodeAttemptRecord(facts);
  if (auto *why = std::get_if<std::string>(&entry)) {
    Refused("node attempt", *why);
    return;
  }
  records_.SubmitAttempt(std::move(std::get<CanonicalValue>(entry)));
}

void HistoryRecorder::RunEvent(const RunId run, std::string event, std::string outcome,
                               Object facts, std::optional<TypedError> error) {
  RunEventFacts entry;
  entry.program_run_id = run;
  entry.event = std::move(event);
  entry.outcome = std::move(outcome);
  entry.occurred_at_ns = clock_.Now();
  entry.occurred_at_utc_ns = utc_();
  entry.error = std::move(error);
  entry.facts = std::move(facts);
  auto built = RunEventRecord(entry);
  if (auto *why = std::get_if<std::string>(&built)) {
    Refused("run event", *why);
    return;
  }
  records_.SubmitRunEvent(std::move(std::get<CanonicalValue>(built)));
}

void HistoryRecorder::ResetOutcome(const ResetOutcomeFacts &facts) {
  auto built = ResetOutcomeRecord(facts);
  if (auto *why = std::get_if<std::string>(&built)) {
    Refused("Reset outcome", *why);
    return;
  }
  records_.SubmitRecord(std::move(std::get<CanonicalValue>(built)));
}

void HistoryRecorder::ForgetRun(const RunId run) {
  for (auto it = open_.begin(); it != open_.end();)
    it = it->first.first == run ? open_.erase(it) : std::next(it);
}

void HistoryRecorder::Refused(const std::string_view what, const std::string &why) {
  ++refused_;
  log_.Warning({}, "Program History " + std::string(what) + " dropped (refused_count=" +
                       std::to_string(refused_) + "): " + why);
}

}  // namespace manyforge::program_engine
