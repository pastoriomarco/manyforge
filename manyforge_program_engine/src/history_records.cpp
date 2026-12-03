#include "manyforge_program_engine/history_records.hpp"

#include <algorithm>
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

[[nodiscard]] bool StartId(const std::string &text) {
  return text.size() == 16U && std::all_of(text.begin(), text.end(), [](const char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}

[[nodiscard]] bool SafeCount(const std::uint64_t value) {
  return static_cast<double>(value) <= kMaximumSafeInteger;
}

[[nodiscard]] CanonicalValue OptionalCount(const std::optional<std::uint64_t> &value) {
  return value.has_value() ? Count(*value) : CanonicalValue();
}

/// The first `limit` bytes of `text`, without a cut character.
[[nodiscard]] std::string Cut(std::string text, const std::size_t limit) {
  if (text.size() <= limit)
    return text;
  text.resize(limit);
  while (!text.empty() && !content_identity::is_utf8_nfc(text))
    text.pop_back();
  return text;
}

/// A count window's members, checked; or why it does not fit.
struct CountsParts {
  CanonicalValue window;
  std::vector<CanonicalValue> nodes;
  CanonicalValue totals;
};

[[nodiscard]] std::variant<CountsParts, std::string> CountsOf(const NodeCountsFacts &facts) {
  static const std::set<std::string> kReasons{"period", "run_end", "flight_recorder"};
  if (!StartId(facts.application_start_id))
    return std::string("the counts' application start is not 16 lowercase hex digits");
  if (!RunNumber(facts.program_run_id))
    return std::string("the counts' run number is out of range");
  if (!kReasons.contains(facts.reason))
    return "unknown counts reason '" + facts.reason + "'";
  if (facts.from_ns < 0 || facts.to_ns < facts.from_ns)
    return std::string("the counts' window is invalid");
  CountsParts parts;
  std::uint64_t succeeded = 0U;
  std::uint64_t failed = 0U;
  const std::string *previous = nullptr;
  try {
    parts.nodes.reserve(facts.nodes.size());
    for (const auto &node : facts.nodes) {
      if (!Identity(node.node_instance_id) || !Identity(node.node_id))
        return std::string("a counted node's identity is empty, oversized or not NFC");
      if (previous != nullptr && !(*previous < node.node_instance_id))
        return std::string("the counted nodes are not sorted and unique");
      previous = &node.node_instance_id;
      if (node.succeeded + node.failed == 0U || !SafeCount(node.succeeded) || !SafeCount(node.failed))
        return std::string("a counted node's counts are out of range");
      if (node.first_finished_ns < facts.from_ns || node.last_finished_ns < node.first_finished_ns ||
          node.last_finished_ns > facts.to_ns)
        return std::string("a counted node's times are outside its window");
      succeeded += node.succeeded;
      failed += node.failed;
      parts.nodes.emplace_back(Object{
          {"node_instance_id", Str(node.node_instance_id)},
          {"node_id", Str(node.node_id)},
          {"succeeded", Count(node.succeeded)},
          {"failed", Count(node.failed)},
          {"first_finished_ns", Str(std::to_string(node.first_finished_ns))},
          {"last_finished_ns", Str(std::to_string(node.last_finished_ns))},
          {"first_finished_wall", Str(WallTime(node.first_finished_utc_ns))},
          {"last_finished_wall", Str(WallTime(node.last_finished_utc_ns))},
      });
    }
    if (!SafeCount(succeeded) || !SafeCount(failed))
      return std::string("the counts' totals are out of range");
    parts.window = CanonicalValue(Object{
        {"from_ns", Str(std::to_string(facts.from_ns))},
        {"to_ns", Str(std::to_string(facts.to_ns))},
        {"from_wall", Str(WallTime(facts.from_utc_ns))},
        {"to_wall", Str(WallTime(facts.to_utc_ns))},
    });
    parts.totals = CanonicalValue(Object{{"succeeded", Count(succeeded)}, {"failed", Count(failed)}});
  } catch (const std::exception &error) {
    return std::string("the counts cannot be encoded: ") + error.what();
  }
  return parts;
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

std::variant<CanonicalValue, std::string> NodeCountsSummary(const NodeCountsFacts &facts,
                                                            const std::uint64_t parts) {
  auto checked = CountsOf(facts);
  if (auto *why = std::get_if<std::string>(&checked))
    return std::move(*why);
  if (!SafeCount(parts))
    return std::string("the counts' parts are out of range");
  auto &counts = std::get<CountsParts>(checked);
  return CanonicalValue(Object{
      {"window", std::move(counts.window)},
      {"totals", std::move(counts.totals)},
      {"parts", Count(parts)},
  });
}

std::variant<std::vector<CanonicalValue>, std::string> NodeCountsRecords(const NodeCountsFacts &facts) {
  auto parts = CountsOf(facts);
  if (auto *why = std::get_if<std::string>(&parts))
    return std::move(*why);
  auto &counts = std::get<CountsParts>(parts);
  try {
    // Each part holds at most 512 nodes and stays within the record bound:
    // its nodes' encoded bytes within the bound less 4 KiB for the members
    // around them (a node entry is at most about 1 KiB: its two identities
    // are at most 256 bytes each).
    constexpr std::size_t kNodeBytes = kMaximumProgramRecordBytes - 4U * 1024U;
    std::vector<std::pair<std::size_t, std::size_t>> ranges;  // [first, last)
    std::size_t first = 0U;
    std::size_t bytes = 0U;
    for (std::size_t i = 0U; i < counts.nodes.size(); ++i) {
      const std::size_t size = content_identity::canonical_json(counts.nodes[i]).size() + 1U;
      if (i > first && (i - first == kNodeCountsPerRecord || bytes + size > kNodeBytes)) {
        ranges.emplace_back(first, i);
        first = i;
        bytes = 0U;
      }
      bytes += size;
    }
    ranges.emplace_back(first, counts.nodes.size());
    std::vector<CanonicalValue> records;
    records.reserve(ranges.size());
    for (std::size_t part = 0U; part < ranges.size(); ++part) {
      CanonicalValue::Array nodes(std::make_move_iterator(counts.nodes.begin() + static_cast<std::ptrdiff_t>(ranges[part].first)),
                                  std::make_move_iterator(counts.nodes.begin() + static_cast<std::ptrdiff_t>(ranges[part].second)));
      records.emplace_back(Object{
          {"schema_version", Str(std::string(kProgramNodeCountsSchema))},
          {"application_start_id", Str(facts.application_start_id)},
          {"program_run_id", Count(facts.program_run_id)},
          {"reason", Str(facts.reason)},
          {"part", Count(part + 1U)},
          {"parts", Count(ranges.size())},
          {"window", counts.window},
          {"nodes", CanonicalValue(std::move(nodes))},
          {"totals", counts.totals},
      });
      if (content_identity::canonical_json(records.back()).size() > kMaximumProgramRecordBytes)
        return std::string("a count record exceeds its byte bound");
    }
    return records;
  } catch (const std::exception &error) {
    return std::string("the counts cannot be encoded: ") + error.what();
  }
}

std::variant<CanonicalValue, std::string> FlightRecorderRecord(const FlightRecorderFacts &facts) {
  static const std::set<std::string> kKinds{"run_failed", "failure_pause", "stop", "halt", "cell_latched"};
  const FlightRecorderTrigger &trigger = facts.trigger;
  if (!StartId(facts.application_start_id))
    return std::string("the flight recorder's application start is not 16 lowercase hex digits");
  if (!RunNumber(facts.program_run_id) || facts.counts.program_run_id != facts.program_run_id)
    return std::string("the flight recorder's run number is out of range or differs from its counts'");
  if (!kKinds.contains(trigger.kind))
    return "unknown flight-recorder trigger '" + trigger.kind + "'";
  if (facts.at_ns < 0)
    return std::string("the flight recorder's time is negative");
  if ((trigger.node_instance_id.has_value() && !Identity(*trigger.node_instance_id)) ||
      (trigger.code.has_value() && !Identity(*trigger.code)))
    return std::string("the flight recorder's trigger node or code is empty, oversized or not NFC");
  if ((trigger.node_attempt_id.has_value() && !RunNumber(*trigger.node_attempt_id)) ||
      (trigger.stop_event_id.has_value() && !RunNumber(*trigger.stop_event_id)))
    return std::string("the flight recorder's trigger attempt or Stop event is out of range");
  if (facts.attempts.size() > kFlightRecorderAttempts || !SafeCount(facts.overwritten))
    return std::string("the flight recorder holds more than 200 attempts or its overwritten count is out of range");
  auto counts = NodeCountsSummary(facts.counts, facts.counts_parts);
  if (auto *why = std::get_if<std::string>(&counts))
    return "the flight recorder's counts: " + *why;
  try {
    CanonicalValue::Array attempts;
    attempts.reserve(facts.attempts.size());
    for (const auto &attempt : facts.attempts) {
      if (attempt.attempt.program_run_id != facts.program_run_id)
        return std::string("a flight-recorder attempt belongs to another run");
      AttemptRecordFacts entry = attempt;
      if (entry.error.has_value())
        entry.error->message = Cut(std::move(entry.error->message), kFlightRecorderMessageBytes);
      auto built = NodeAttemptRecord(entry);
      if (auto *why = std::get_if<std::string>(&built))
        return "a flight-recorder attempt: " + *why;
      attempts.push_back(std::move(std::get<CanonicalValue>(built)));
    }
    CanonicalValue record(Object{
        {"schema_version", Str(std::string(kProgramFlightRecorderSchema))},
        {"application_start_id", Str(facts.application_start_id)},
        {"program_run_id", Count(facts.program_run_id)},
        {"trigger", CanonicalValue(Object{
                        {"kind", Str(trigger.kind)},
                        {"at_ns", Str(std::to_string(facts.at_ns))},
                        {"at_wall", Str(WallTime(facts.at_utc_ns))},
                        {"node_instance_id", OptionalStr(trigger.node_instance_id)},
                        {"node_attempt_id", OptionalCount(trigger.node_attempt_id)},
                        {"stop_event_id", OptionalCount(trigger.stop_event_id)},
                        {"code", OptionalStr(trigger.code)},
                    })},
        {"attempts", CanonicalValue(std::move(attempts))},
        {"overwritten", Count(facts.overwritten)},
        {"counts", std::move(std::get<CanonicalValue>(counts))},
    });
    if (content_identity::canonical_json(record).size() > kMaximumProgramRecordBytes)
      return std::string("the flight recorder exceeds its byte bound");
    return record;
  } catch (const std::exception &error) {
    return std::string("the flight recorder cannot be encoded: ") + error.what();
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
                                 UtcClock utc, LogSink &log, std::string application_start_id)
    : records_(records),
      clock_(clock),
      utc_(std::move(utc)),
      log_(log),
      application_start_id_(std::move(application_start_id)) {}

void HistoryRecorder::OpenRun(const RunId run, std::vector<CountedNode> counted) {
  std::sort(counted.begin(), counted.end(),
            [](const CountedNode &a, const CountedNode &b) { return a.node_instance_id < b.node_instance_id; });
  RunRecords records;
  records.counts.reserve(counted.size());
  records.index.reserve(counted.size());
  records.ran.reserve(counted.size());
  for (auto &node : counted) {
    records.index.emplace(node.node_instance_id, records.counts.size());
    NodeCountFacts row;
    row.node_instance_id = std::move(node.node_instance_id);
    row.node_id = std::move(node.node_id);
    records.counts.push_back(std::move(row));
  }
  records.window_from_ns = clock_.Now();
  records.window_from_utc_ns = utc_();
  records.ring.reserve(kFlightRecorderAttempts);
  runs_.insert_or_assign(run, std::move(records));
}

void HistoryRecorder::AttemptStarted(const NodeAttempt &attempt) {
  open_[{attempt.program_run_id, attempt.node_instance_id}] = {clock_.Now(), utc_()};
}

void HistoryRecorder::AttemptFinished(AttemptRecordFacts facts, const bool counted) {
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
  const auto run = runs_.find(facts.attempt.program_run_id);
  RunRecords *records = run != runs_.end() ? &run->second : nullptr;
  // OD-455: a counted kind that succeeded, or failed (Q1 B), is counted;
  // every other attempt gets its batch entry.
  std::size_t counted_index = 0U;
  bool count = false;
  if (records != nullptr && counted && (facts.outcome == "succeeded" || facts.outcome == "failed"))
    if (const auto index = records->index.find(facts.attempt.node_instance_id); index != records->index.end()) {
      counted_index = index->second;
      count = true;
    }
  if (count) {
    NodeCountFacts &node = records->counts[counted_index];
    if (node.succeeded + node.failed == 0U) {
      node.first_finished_ns = now;
      node.first_finished_utc_ns = wall;
      records->ran.push_back(counted_index);
      if (!records->deadline.has_value())
        records->deadline = now + kNodeCountsPeriod;
    }
    ++(facts.outcome == "succeeded" ? node.succeeded : node.failed);
    node.last_finished_ns = now;
    node.last_finished_utc_ns = wall;
  } else {
    auto entry = NodeAttemptRecord(facts);
    if (auto *why = std::get_if<std::string>(&entry))
      Refused("node attempt", *why);
    else
      records_.SubmitAttempt(std::move(std::get<CanonicalValue>(entry)));
  }
  if (records == nullptr)
    return;
  // The flight recorder keeps every attempt, the last 200 (memory only; its
  // record is built only when it is saved).
  if (records->ring.size() < kFlightRecorderAttempts) {
    records->ring.push_back(std::move(facts));
  } else {
    records->ring[records->next] = std::move(facts);
    records->next = (records->next + 1U) % kFlightRecorderAttempts;
  }
  ++records->attempts;
}

NodeCountsFacts HistoryRecorder::TakeCounts(const RunId run, RunRecords &records, const std::string_view reason,
                                            const Nanoseconds now, const std::int64_t utc) {
  NodeCountsFacts counts;
  counts.application_start_id = application_start_id_;
  counts.program_run_id = run;
  counts.reason = std::string(reason);
  counts.from_ns = records.window_from_ns;
  counts.from_utc_ns = records.window_from_utc_ns;
  counts.to_ns = now;
  counts.to_utc_ns = utc;
  std::sort(records.ran.begin(), records.ran.end());  // the counts are sorted by node
  counts.nodes.reserve(records.ran.size());
  for (const std::size_t index : records.ran) {
    NodeCountFacts &count = records.counts[index];
    counts.nodes.push_back(count);
    count.succeeded = 0U;
    count.failed = 0U;
  }
  records.ran.clear();
  records.deadline.reset();
  records.window_from_ns = now;
  records.window_from_utc_ns = utc;
  return counts;
}

std::size_t HistoryRecorder::WriteCounts(const NodeCountsFacts &counts) {
  if (counts.nodes.empty())
    return 0U;  // only nodes that ran in the window are listed
  auto built = NodeCountsRecords(counts);
  if (auto *why = std::get_if<std::string>(&built)) {
    Refused("node counts", *why);
    return 0U;
  }
  auto &records = std::get<std::vector<CanonicalValue>>(built);
  for (auto &record : records)
    records_.SubmitRecord(std::move(record));
  return records.size();
}

void HistoryRecorder::FlushCounts(const RunId run, const std::string_view reason) {
  const auto found = runs_.find(run);
  if (found == runs_.end() || found->second.ran.empty())
    return;
  WriteCounts(TakeCounts(run, found->second, reason, clock_.Now(), utc_()));
}

void HistoryRecorder::FlushDueCounts() {
  const Nanoseconds now = clock_.Now();
  for (auto &[run, records] : runs_)
    if (records.deadline.has_value() && *records.deadline <= now)
      WriteCounts(TakeCounts(run, records, "period", now, utc_()));
}

std::optional<Nanoseconds> HistoryRecorder::Deadline() const {
  std::optional<Nanoseconds> earliest;
  for (const auto &[run, records] : runs_) {
    static_cast<void>(run);
    if (records.deadline.has_value() && (!earliest.has_value() || *records.deadline < *earliest))
      earliest = records.deadline;
  }
  return earliest;
}

void HistoryRecorder::SaveFlightRecorder(const RunId run, FlightRecorderTrigger trigger) {
  const auto found = runs_.find(run);
  if (found == runs_.end())
    return;
  RunRecords &records = found->second;
  FlightRecorderFacts facts;
  facts.application_start_id = application_start_id_;
  facts.program_run_id = run;
  facts.trigger = std::move(trigger);
  facts.at_ns = clock_.Now();
  facts.at_utc_ns = utc_();
  // The counts of this instant: their nodes in their own records (reason
  // flight_recorder), the flight recorder names the window, totals and parts.
  facts.counts = TakeCounts(run, records, "flight_recorder", facts.at_ns, facts.at_utc_ns);
  facts.counts_parts = WriteCounts(facts.counts);
  // Oldest first: once the ring is full, `next` is its oldest entry.
  facts.attempts.reserve(records.ring.size());
  for (std::size_t i = 0U; i < records.ring.size(); ++i)
    facts.attempts.push_back(records.ring[(records.next + i) % records.ring.size()]);
  facts.overwritten = records.attempts - records.ring.size();
  auto built = FlightRecorderRecord(facts);
  if (auto *why = std::get_if<std::string>(&built)) {
    Refused("flight recorder", *why);
    return;
  }
  records_.SubmitRecord(std::move(std::get<CanonicalValue>(built)));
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
  FlushCounts(run, "run_end");
  runs_.erase(run);
  for (auto it = open_.begin(); it != open_.end();)
    it = it->first.first == run ? open_.erase(it) : std::next(it);
}

void HistoryRecorder::Refused(const std::string_view what, const std::string &why) {
  ++refused_;
  log_.Warning({}, "Program History " + std::string(what) + " dropped (refused_count=" +
                       std::to_string(refused_) + "): " + why);
}

}  // namespace manyforge::program_engine
