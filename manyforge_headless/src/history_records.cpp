// The History records of a Program run and of the History producers; see
// history_records.hpp. The event builders moved unchanged out of
// headless_api_core.cpp (activity records v3, S1.10b); the record builders
// ported from manyforge_headless_api/activity_history.py and
// program_run_history.py.

#include "manyforge_headless/history_records.hpp"

#include "manyforge_headless/operator_alarm_owner.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_link_schema/p4_generated.h>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_core/types/application_identity.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace manyforge::headless {
namespace {

using content_identity::CanonicalValue;
using Object = CanonicalValue::Object;
using Array = CanonicalValue::Array;

constexpr std::uint64_t kMaximumSafeInteger = 9007199254740991ULL;

[[noreturn]] void CoreFail(const std::string &code, const std::string &message) {
  throw OperatorAlarmError(code, message);
}

void Require(const bool condition, const std::string &code,
             const std::string &message) {
  if (!condition) CoreFail(code, message);
}

const CanonicalValue &RequiredMember(const CanonicalValue &root,
                                     const std::string_view name) {
  const auto *value = root.find_object_member(name);
  Require(value != nullptr, "headless_source_invalid",
          "headless source is missing field " + std::string(name));
  return *value;
}

std::string RequiredString(const CanonicalValue &root,
                           const std::string_view name) {
  const auto *value =
      std::get_if<std::string>(&RequiredMember(root, name).storage());
  Require(value != nullptr && !value->empty(), "headless_source_invalid",
          "headless source field " + std::string(name) +
              " must be a non-empty string");
  return *value;
}


std::optional<std::string> OptionalStringMember(const CanonicalValue &root,
                                                const std::string_view name) {
  const auto &member = RequiredMember(root, name);
  if (std::holds_alternative<std::nullptr_t>(member.storage())) {
    return std::nullopt;
  }
  const auto *value = std::get_if<std::string>(&member.storage());
  Require(value != nullptr && !value->empty(), "headless_source_invalid",
          "headless source optional string is invalid");
  return *value;
}

bool RequiredBool(const CanonicalValue &root, const std::string_view name) {
  const auto *value = std::get_if<bool>(&RequiredMember(root, name).storage());
  Require(value != nullptr, "headless_source_invalid",
          "headless source field " + std::string(name) + " must be boolean");
  return *value;
}

} // namespace

namespace {

// --- OD-455: the counts of instant nodes and the flight recorder (P4) ------

/// A P4 record History cannot read is lost and counted with this code.
constexpr const char *kRecordInvalid = "program_records_frame_invalid";
/// The engine's bounds (history_records.hpp of manyforge_program_engine).
constexpr std::size_t kNodeCountsPerRecord = 512U;
constexpr std::size_t kFlightRecorderAttempts = 200U;
constexpr std::size_t kFlightRecorderMessageBytes = 256U;

void Exact(const CanonicalValue &value, const std::initializer_list<std::string_view> names,
           const std::string &what) {
  Require(value.is_object() && value.as_object().size() == names.size(), kRecordInvalid,
          what + " fields are invalid");
  for (const auto name : names)
    Require(value.find_object_member(name) != nullptr, kRecordInvalid,
            what + " has no " + std::string(name));
}

const CanonicalValue &At(const CanonicalValue &object, const std::string_view name) {
  return *object.find_object_member(name);  // after Exact
}

std::int64_t Whole(const CanonicalValue &value, const bool text, const std::string &what) {
  Require(text ? value.is_string() : value.is_number(), kRecordInvalid, what + " is invalid");
  try {
    return content_identity::parse_nonnegative_int64(value);
  } catch (const std::exception &) {
    CoreFail(kRecordInvalid, what + " is not a nonnegative integer");
  }
}

std::int64_t WallNs(const CanonicalValue &value, const std::string &what) {
  const auto *text = std::get_if<std::string>(&value.storage());
  const auto utc = text != nullptr ? HistorianRecordedUtcNs(*text) : std::nullopt;
  Require(utc.has_value(), kRecordInvalid, what + " is not an RFC 3339 time");
  return *utc;
}

const std::string &Name(const CanonicalValue &value, const std::string &what) {
  const auto *text = std::get_if<std::string>(&value.storage());
  Require(text != nullptr && !text->empty() && text->size() <= 256U &&
              content_identity::is_utf8_nfc(*text),
          kRecordInvalid, what + " is empty, oversized or not NFC");
  return *text;
}

/// `1234567` as `1,234,567`.
std::string Grouped(const std::uint64_t value) {
  std::string digits = std::to_string(value);
  for (std::size_t at = digits.size(); at > 3U; at -= 3U) digits.insert(at - 3U, ",");
  return digits;
}

/// The time of day of an RFC 3339 wall time, to the millisecond.
std::string TimeOfDay(const std::string &wall) {
  const auto t = wall.find('T');
  if (t == std::string::npos || wall.size() < t + 9U) return wall;
  std::string text = wall.substr(t + 1U, 8U);
  std::string fraction = "000";
  if (wall.size() > t + 9U && wall[t + 9U] == '.')
    for (std::size_t i = 0U; i < 3U && t + 10U + i < wall.size() && wall[t + 10U + i] >= '0' &&
                             wall[t + 10U + i] <= '9';
         ++i)
      fraction[i] = wall[t + 10U + i];
  return text + "." + fraction;
}

struct CountsSummary {
  std::int64_t from_ns{};
  std::int64_t to_ns{};
  std::string from_wall;
  std::string to_wall;
  std::uint64_t succeeded{};
  std::uint64_t failed{};
  std::size_t nodes{};
  std::size_t kinds{};
};

/// A count window's `window`, `nodes` (absent in a flight recorder's
/// summary) and `totals`, checked strictly.
CountsSummary CheckCounts(const CanonicalValue &body, const std::size_t maximum_nodes,
                          const bool totals_are_these_nodes) {
  CountsSummary summary;
  const auto &window = At(body, "window");
  Exact(window, {"from_ns", "to_ns", "from_wall", "to_wall"}, "the counts' window");
  summary.from_ns = Whole(At(window, "from_ns"), true, "the window's from_ns");
  summary.to_ns = Whole(At(window, "to_ns"), true, "the window's to_ns");
  Require(summary.from_ns <= summary.to_ns, kRecordInvalid, "the counts' window ends before it begins");
  WallNs(At(window, "from_wall"), "the window's from_wall");
  WallNs(At(window, "to_wall"), "the window's to_wall");
  summary.from_wall = At(window, "from_wall").as_string();
  summary.to_wall = At(window, "to_wall").as_string();
  const auto &totals = At(body, "totals");
  Exact(totals, {"succeeded", "failed"}, "the counts' totals");
  summary.succeeded = static_cast<std::uint64_t>(Whole(At(totals, "succeeded"), false, "the total succeeded"));
  summary.failed = static_cast<std::uint64_t>(Whole(At(totals, "failed"), false, "the total failed"));
  if (body.find_object_member("nodes") == nullptr) return summary;
  const auto &nodes = At(body, "nodes");
  Require(nodes.is_array() && nodes.as_array().size() <= maximum_nodes, kRecordInvalid,
          "the counted nodes are not a bounded list");
  std::set<std::string> kinds;
  std::uint64_t succeeded = 0U;
  std::uint64_t failed = 0U;
  std::optional<std::string> previous;
  for (const auto &node : nodes.as_array()) {
    Exact(node, {"node_instance_id", "node_id", "succeeded", "failed", "first_finished_ns",
                 "last_finished_ns", "first_finished_wall", "last_finished_wall"},
          "a counted node");
    std::string id = Name(At(node, "node_instance_id"), "a counted node's instance id");
    Require(!previous.has_value() || *previous < id, kRecordInvalid,
            "the counted nodes are not sorted and unique");
    previous = std::move(id);
    kinds.insert(Name(At(node, "node_id"), "a counted node's kind"));
    const auto ok = static_cast<std::uint64_t>(Whole(At(node, "succeeded"), false, "a node's succeeded count"));
    const auto bad = static_cast<std::uint64_t>(Whole(At(node, "failed"), false, "a node's failed count"));
    Require(ok + bad >= 1U, kRecordInvalid, "a counted node did not run");
    const auto first = Whole(At(node, "first_finished_ns"), true, "a node's first_finished_ns");
    const auto last = Whole(At(node, "last_finished_ns"), true, "a node's last_finished_ns");
    Require(summary.from_ns <= first && first <= last && last <= summary.to_ns, kRecordInvalid,
            "a counted node's times are outside its window");
    WallNs(At(node, "first_finished_wall"), "a node's first_finished_wall");
    WallNs(At(node, "last_finished_wall"), "a node's last_finished_wall");
    succeeded += ok;
    failed += bad;
  }
  // The totals are the window's; a part of a split window lists some of
  // its nodes only.
  Require(totals_are_these_nodes ? summary.succeeded == succeeded && summary.failed == failed
                                 : summary.succeeded >= succeeded && summary.failed >= failed,
          kRecordInvalid, "the counts' totals disagree with their nodes");
  summary.nodes = nodes.as_array().size();
  summary.kinds = kinds.size();
  return summary;
}

std::string TotalsText(const CountsSummary &counts) {
  std::string text = Grouped(counts.succeeded) + " succeeded";
  if (counts.failed != 0U) text += ", " + Grouped(counts.failed) + " failed";
  return text;
}

std::string CountsText(const CountsSummary &counts) {
  return TotalsText(counts) + " (" + std::to_string(counts.kinds) + (counts.kinds == 1U ? " kind)" : " kinds)");
}

std::string TriggerWords(const std::string &kind) {
  return kind == "run_failed"      ? "run failure"
         : kind == "failure_pause" ? "failure pause"
         : kind == "stop"          ? "Stop"
         : kind == "halt"          ? "Halt"
                                   : "cell latch";
}

/// M13: an event payload (a record and the members History adds), encoded
/// once; its bytes are what History's one record ceiling
/// (kMaximumHistorianPayloadBytes, OD-510 (4)) bounds.
struct EncodedPayload {
  CanonicalValue value;
  std::string json;
};

EncodedPayload EncodePayload(const CanonicalValue &record, Object added) {
  auto members = record.as_object();
  for (auto &[name, value] : added) members.emplace_back(std::move(name), std::move(value));
  EncodedPayload payload{CanonicalValue(std::move(members)), {}};
  payload.json = content_identity::canonical_json(payload.value);
  return payload;
}

EncodedPayload Payload(const CanonicalValue &record, const std::string &start, std::string message) {
  return EncodePayload(record, Object{{"clock_owner", CanonicalValue("program_runner:" + start)},
                                      {"message", CanonicalValue(std::move(message))}});
}

std::string StartOf(const CanonicalValue &record) {
  const auto *start = std::get_if<std::string>(&At(record, "application_start_id").storage());
  Require(start != nullptr && core::ParseApplicationStartId(*start).has_value(), kRecordInvalid,
          "the record's application start is invalid");
  return *start;
}

} // namespace

HistorianEvent ProgramNodeCountsEvent(const CanonicalValue &record) {
  Exact(record, {"schema_version", "application_start_id", "program_run_id", "reason", "part",
                 "parts", "window", "nodes", "totals"},
        "Program node counts");
  Require(At(record, "schema_version") == CanonicalValue(std::string(kProgramNodeCountsSchemaVersion)),
          kRecordInvalid, "Program node counts version is unsupported");
  const auto start = StartOf(record);
  const auto run = Whole(At(record, "program_run_id"), false, "the counts' run number");
  Require(run >= 1, kRecordInvalid, "the counts' run number is invalid");
  const auto *reason = std::get_if<std::string>(&At(record, "reason").storage());
  Require(reason != nullptr && (*reason == "period" || *reason == "run_end" || *reason == "flight_recorder"),
          kRecordInvalid, "the counts' reason is unknown");
  const auto part = Whole(At(record, "part"), false, "the counts' part");
  const auto parts = Whole(At(record, "parts"), false, "the counts' parts");
  Require(part >= 1 && part <= parts, kRecordInvalid, "the counts' part is out of range");
  const auto counts = CheckCounts(record, kNodeCountsPerRecord, parts == 1);
  Require(counts.nodes >= 1U, kRecordInvalid, "a count record lists no node");
  // Times of day as recorded; the GUI shows each row's time locally.
  std::string message = "Program run " + std::to_string(run) + " \xC2\xB7 instant nodes \xC2\xB7 " +
                        CountsText(counts) + " \xC2\xB7 " + TimeOfDay(counts.from_wall) + " to " +
                        TimeOfDay(counts.to_wall);
  if (*reason == "run_end") message += " \xC2\xB7 run end";
  if (*reason == "flight_recorder") message += " \xC2\xB7 at flight-recorder save";
  if (parts > 1)
    message += " \xC2\xB7 part " + std::to_string(part) + " of " + std::to_string(parts);
  // M13: the payload is encoded once; History's record ceiling bounds it.
  auto payload = Payload(record, start, std::move(message));
  Require(payload.json.size() <= kMaximumHistorianPayloadBytes,
          kRecordInvalid, "Program node counts exceed their byte bound");
  return MakeHistorianEvent("manyforge.program_runner", "program_node_counts", "INFO", counts.to_ns,
                            counts.to_wall, std::move(payload.value), std::move(payload.json));
}

HistorianEvent ProgramFlightRecorderEvent(const CanonicalValue &record) {
  Exact(record, {"schema_version", "application_start_id", "program_run_id", "trigger", "attempts",
                 "overwritten", "counts"},
        "Program flight recorder");
  Require(At(record, "schema_version") == CanonicalValue(std::string(kProgramFlightRecorderSchemaVersion)),
          kRecordInvalid, "Program flight recorder version is unsupported");
  const auto start = StartOf(record);
  const auto run = Whole(At(record, "program_run_id"), false, "the flight recorder's run number");
  Require(run >= 1, kRecordInvalid, "the flight recorder's run number is invalid");
  const auto &trigger = At(record, "trigger");
  Exact(trigger, {"kind", "at_ns", "at_wall", "node_instance_id", "node_attempt_id", "stop_event_id", "code"},
        "the flight recorder's trigger");
  const auto *kind = std::get_if<std::string>(&At(trigger, "kind").storage());
  Require(kind != nullptr && (*kind == "run_failed" || *kind == "failure_pause" || *kind == "stop" ||
                              *kind == "halt" || *kind == "cell_latched"),
          kRecordInvalid, "the flight recorder's trigger is unknown");
  const auto at_ns = Whole(At(trigger, "at_ns"), true, "the trigger's at_ns");
  WallNs(At(trigger, "at_wall"), "the trigger's at_wall");
  const auto &at_wall = At(trigger, "at_wall").as_string();
  const auto optional_name = [&](const std::string_view name) -> std::optional<std::string> {
    const auto &value = At(trigger, name);
    if (value.is_null()) return std::nullopt;
    return Name(value, "the trigger's " + std::string(name));
  };
  const auto optional_number = [&](const std::string_view name) -> std::optional<std::int64_t> {
    const auto &value = At(trigger, name);
    if (value.is_null()) return std::nullopt;
    const auto number = Whole(value, false, "the trigger's " + std::string(name));
    Require(number >= 1, kRecordInvalid, "the trigger's " + std::string(name) + " is invalid");
    return number;
  };
  const auto node = optional_name("node_instance_id");
  const auto code = optional_name("code");
  const auto node_attempt = optional_number("node_attempt_id");
  const auto stop_event = optional_number("stop_event_id");
  const auto &attempts = At(record, "attempts");
  Require(attempts.is_array() && attempts.as_array().size() <= kFlightRecorderAttempts, kRecordInvalid,
          "the flight recorder holds more than 200 attempts");
  for (const auto &attempt : attempts.as_array()) {
    Exact(attempt, {"program_run_id", "node_instance_id", "node_id", "node_attempt_id",
                    "started_at_wall", "finished_at_ns", "finished_at_wall", "duration_ms", "outcome",
                    "error", "scene_operation", "scene_resource_id", "caused_by", "ended_by", "assessment"},
          "a flight-recorder attempt");
    // OD-505 (71): the deciding F4 is in the attempt's own batch entry only.
    Require(At(attempt, "assessment").is_null(), kRecordInvalid,
            "a flight-recorder attempt carries an assessment");
    Require(Whole(At(attempt, "program_run_id"), false, "an attempt's run number") == run,
            kRecordInvalid, "a flight-recorder attempt belongs to another run");
    if (const auto &error = At(attempt, "error"); error.is_object())
      if (const auto *message = error.find_object_member("message");
          message != nullptr && message->is_string())
        Require(message->as_string().size() <= kFlightRecorderMessageBytes, kRecordInvalid,
                "a flight-recorder attempt's message exceeds 256 bytes");
    try {
      // The attempt as a batch entry is checked as History checks one.
      static_cast<void>(ActivityRecordEvent(NodeAttemptActivityRecord(attempt), start, at_ns, at_wall));
    } catch (const std::exception &error) {
      CoreFail(kRecordInvalid, std::string("a flight-recorder attempt: ") + error.what());
    }
  }
  const auto overwritten = Whole(At(record, "overwritten"), false, "the flight recorder's overwritten count");
  const auto &counts_body = At(record, "counts");
  // The window, its totals and the count records (`parts`) that list its
  // nodes at the same instant.
  Exact(counts_body, {"window", "totals", "parts"}, "the flight recorder's counts");
  const auto counts = CheckCounts(counts_body, 0U, true);
  const auto parts = Whole(At(counts_body, "parts"), false, "the flight recorder's count parts");
  std::string message = "Program run " + std::to_string(run) + " \xC2\xB7 flight recorder at " +
                        TriggerWords(*kind) + " \xC2\xB7 " +
                        std::to_string(attempts.as_array().size()) + " attempts";
  if (overwritten > 0) message += " (" + Grouped(static_cast<std::uint64_t>(overwritten)) + " earlier)";
  if (stop_event) message += " \xC2\xB7 Stop " + std::to_string(*stop_event);
  if (node) message += " \xC2\xB7 node " + *node + (node_attempt ? " attempt " + std::to_string(*node_attempt) : "");
  if (code) message += " \xC2\xB7 " + *code;
  if (parts > 0) message += " \xC2\xB7 instant nodes " + TotalsText(counts);
  // A Stop is no error: WARN, and a failure capture opens on it
  // (sqlite_event_history_store.cpp IsFailureTrigger).
  auto payload = Payload(record, start, std::move(message));
  Require(payload.json.size() <= kMaximumHistorianPayloadBytes,
          kRecordInvalid, "the Program flight recorder exceeds its byte bound");
  return MakeHistorianEvent("manyforge.program_runner", "program_flight_recorder", "WARN", at_ns, at_wall,
                            std::move(payload.value), std::move(payload.json));
}
HistorianEvent ActivityRecordEvent(CanonicalValue record,
                                   const std::string &application_start_id,
                                   const std::int64_t now_ns,
                                   const std::string &now_wall) {
  const std::string code = "activity_record_invalid";
  Require(record.is_object(), code, "activity record fields are invalid");
  // A Program Reset record (OD-305) also carries its `reset` facts, a
  // Program node attempt its `attempt` facts and a scene change its
  // `scene_change` facts (OD-375).
  const auto *kind_member = record.find_object_member("kind");
  const auto *kind_text = kind_member == nullptr
                              ? nullptr
                              : std::get_if<std::string>(&kind_member->storage());
  const bool program_reset = kind_text != nullptr && *kind_text == "program_reset";
  const bool node_attempt =
      kind_text != nullptr && *kind_text == "program_node_attempt";
  const bool scene_change = kind_text != nullptr && *kind_text == "scene_change";
  // An operator command's end, a manual output write, a Program run's
  // start, end or audit event, a producer's lost records and a captured
  // motion trace carry one flat object of scalar facts; any kind may name
  // its caller.
  const bool command_finished =
      kind_text != nullptr && *kind_text == "command_finished";
  const bool io_output = kind_text != nullptr && *kind_text == "io_output_written";
  const bool run_event = kind_text != nullptr && *kind_text == "program_run_event";
  const bool records_lost = kind_text != nullptr && *kind_text == "records_lost";
  const bool motion_trace =
      kind_text != nullptr && *kind_text == "motion_trace_captured";
  const bool scalar_kind =
      command_finished || io_output || run_event || records_lost || motion_trace;
  const bool has_caller = record.find_object_member("caller") != nullptr;
  std::set<std::string> fields{"schema_version", "kind",   "subject",
                               "action",         "outcome", "error",
                               "components",     "message"};
  if (program_reset) fields.insert("reset");
  if (node_attempt) fields.insert("attempt");
  if (scene_change) fields.insert("scene_change");
  if (command_finished) fields.insert("command");
  if (io_output) fields.insert("io_output");
  if (run_event) fields.insert("run_event");
  if (records_lost) fields.insert("records_lost");
  if (motion_trace) fields.insert("motion_trace");
  if (has_caller) fields.insert("caller");
  Require(record.as_object().size() == fields.size(), code,
          "activity record fields are invalid");
  for (const auto &[name, value] : record.as_object()) {
    Require(fields.contains(name), code, "activity record field is unknown");
  }
  const auto bounded = [&](const std::string &value, std::size_t limit) {
    Require(!value.empty() && value.size() <= limit &&
                content_identity::is_utf8_nfc(value),
            code, "activity record text is invalid");
  };
  const auto text = [&](const std::string_view name, std::size_t limit = 256U) {
    const auto *value =
        std::get_if<std::string>(&RequiredMember(record, name).storage());
    Require(value != nullptr, code, "activity record text is missing");
    bounded(*value, limit);
    return *value;
  };
  // A typed error: code and message, optionally the vendor's code and text.
  const auto error_value = [&](const CanonicalValue &error) {
    if (std::holds_alternative<std::nullptr_t>(error.storage())) return false;
    Require(error.is_object() && error.as_object().size() <= 7U, code,
            "activity record error is invalid");
    bool has_code = false;
    for (const auto &[name, value] : error.as_object()) {
      if (name == "truncated") {
        // OD-498 (e): the mark of a cut text (only ever true).
        Require(value == CanonicalValue(true), code, "activity record error mark is invalid");
        continue;
      }
      if (name == "details") {
        // Structured details (bounded by the producer and the record bound).
        Require(value.is_object(), code, "activity record error details are invalid");
        continue;
      }
      const auto *member = std::get_if<std::string>(&value.storage());
      Require(member != nullptr &&
                  (name == "code" || name == "message" ||
                   name == "vendor_code" || name == "vendor_text" ||
                   name == "history_event_id"),
              code, "activity record error field is invalid");
      // OD-501 (3): `history_event_id` names the record keeping the whole
      // text of a cut refusal (an event id, at most an identity).
      bounded(*member, name == "code" || name == "history_event_id" ? 256U : 2048U);
      has_code = has_code || name == "code";
    }
    Require(has_code, code, "activity record error has no code");
    return true;
  };
  Require(text("schema_version") == kActivityEventSchemaVersion, code,
          "activity record version is unsupported");
  const auto kind = text("kind");
  const auto subject = text("subject");
  const auto outcome = text("outcome");
  text("message", 4096U);
  const bool component_action = kind == "component_action";
  Require(component_action || kind == "apply" || program_reset ||
              node_attempt || scene_change || scalar_kind,
          code, "activity record kind is unsupported");
  if (has_caller) {
    const auto &caller = RequiredMember(record, "caller");
    Require(caller.is_object() && !caller.as_object().empty() &&
                caller.as_object().size() <= 5U,
            code, "activity record caller is invalid");
    for (const auto &[name, value] : caller.as_object()) {
      const auto *member = std::get_if<std::string>(&value.storage());
      Require(member != nullptr &&
                  (name == "request_id" || name == "request_key" ||
                   name == "transport" || name == "source_label" ||
                   name == "principal_id"),
              code, "activity record caller field is invalid");
      bounded(*member, 256U);
      Require(name != "transport" || *member == "http" || *member == "ws" ||
                  *member == "mcp",
              code, "activity record caller transport is unsupported");
    }
  }
  // A command or run event name, or a run event's outcome label.
  const auto identifier = [](const std::string &value, const bool digits) {
    return value.size() <= 64U &&
           std::all_of(value.begin(), value.end(), [digits](const char c) {
             return (c >= 'a' && c <= 'z') || c == '_' ||
                    (digits && c >= '0' && c <= '9');
           });
  };
  Require(!(command_finished || run_event) || identifier(subject, true), code,
          "activity record subject is invalid");
  // A producer name: lowercase letters, digits, '_' and '.'.
  Require(!records_lost ||
              (subject.size() <= 64U &&
               std::all_of(subject.begin(), subject.end(), [](const char c) {
                 return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                        c == '_' || c == '.';
               })),
          code, "activity record subject is invalid");
  const std::set<std::string> outcomes =
      run_event ? std::set<std::string>{}
      : records_lost ? std::set<std::string>{"lost"}
      : motion_trace ? std::set<std::string>{"succeeded", "failed"}
      : command_finished
          ? std::set<std::string>{"succeeded", "accepted", "refused", "failed",
                                  "unknown"}
      : io_output
          ? std::set<std::string>{"succeeded", "refused", "failed", "unknown"}
      : component_action
          ? std::set<std::string>{"succeeded", "failed", "unknown", "refused",
                                  "interrupted"}
      : program_reset || scene_change
          ? std::set<std::string>{"succeeded", "failed", "unknown", "refused"}
      : node_attempt
          ? std::set<std::string>{"succeeded", "failed", "interrupted",
                                  "stopped", "preempted",
                                  "stopped_by_earlier_failure", "not_started"}
          : std::set<std::string>{"succeeded", "accepted", "failed", "refused"};
  Require(run_event ? identifier(outcome, false) : outcomes.contains(outcome),
          code, "activity record outcome is unsupported");
  const auto &action = RequiredMember(record, "action");
  const auto &components = RequiredMember(record, "components");
  Require(components.is_array() && components.as_array().size() <= 256U, code,
          "activity record components are invalid");
  // The exact fields of a kind's facts object.
  const auto facts_object = [&](const std::string_view name,
                                const std::set<std::string> &names)
      -> const CanonicalValue & {
    const auto &facts = RequiredMember(record, name);
    Require(facts.is_object() && facts.as_object().size() == names.size(),
            code, "activity record facts are invalid");
    for (const auto &[member, value] : facts.as_object()) {
      Require(names.contains(member), code,
              "activity record facts field is unknown");
    }
    return facts;
  };
  const auto optional_fact_text = [&](const CanonicalValue &facts,
                                      const std::string_view name) {
    const auto &value = RequiredMember(facts, name);
    if (std::holds_alternative<std::nullptr_t>(value.storage())) return false;
    const auto *member = std::get_if<std::string>(&value.storage());
    Require(member != nullptr, code, "activity record facts text is invalid");
    bounded(*member, 256U);
    return true;
  };
  const auto fact_number = [&](const CanonicalValue &facts,
                               const std::string_view name, bool optional) {
    const auto &value = RequiredMember(facts, name);
    if (optional && std::holds_alternative<std::nullptr_t>(value.storage())) {
      return;
    }
    const auto *member = std::get_if<double>(&value.storage());
    Require(member != nullptr && std::isfinite(*member) && *member >= 1.0 &&
                std::floor(*member) == *member &&
                *member <= static_cast<double>(kMaximumSafeInteger),
            code, "activity record facts number is invalid");
  };
  const auto fact_duration = [&](const CanonicalValue &facts) {
    const auto *member =
        std::get_if<double>(&RequiredMember(facts, "duration_ms").storage());
    Require(member != nullptr && std::isfinite(*member) && *member >= 0.0,
            code, "activity record duration is invalid");
  };
  // A node attempt's end or a run event (Runner monotonic ns, UTC text): its
  // event time.
  std::optional<std::pair<std::int64_t, std::string>> attempt_end;
  if (component_action) {
    text("action", 64U);
    Require(components.as_array().empty(), code,
            "a component action record carries no component rows");
  } else if (node_attempt || scene_change) {
    Require(std::holds_alternative<std::nullptr_t>(action.storage()) &&
                components.as_array().empty(),
            code, "a node attempt or scene change record carries no action "
                  "or component rows");
    if (node_attempt) {
      // The subject is the node type; the facts name the run, the node
      // instance, the attempt, its start and duration and, for a scene
      // node, the scene operation and object.
      const auto &attempt = facts_object(
          "attempt", {"program_run_id", "node_instance_id", "node_attempt_id",
                      "started_at_wall", "finished_at_ns", "finished_at_wall",
                      "duration_ms", "scene_operation", "scene_resource_id",
                      // v3: the node whose failure stopped this one (exactly
                      // when stopped_by_earlier_failure) and how a motion
                      // ended.
                      "caused_by", "ended_by",
                      // OD-505 (71): the attempt's deciding F4, typed
                      // (p4.fbs OperationAssessmentValue), or null.
                      "assessment"});
      fact_number(attempt, "program_run_id", false);
      fact_number(attempt, "node_attempt_id", false);
      Require(optional_fact_text(attempt, "node_instance_id"), code,
              "activity record node instance is missing");
      const auto *started = std::get_if<std::string>(
          &RequiredMember(attempt, "started_at_wall").storage());
      Require(started != nullptr && started->size() <= 64U &&
                  HistorianRecordedUtcNs(*started).has_value(),
              code, "activity record node attempt start is invalid");
      // The event is stamped at the attempt's end on the Runner's clocks.
      const auto *finished_wall = std::get_if<std::string>(
          &RequiredMember(attempt, "finished_at_wall").storage());
      Require(finished_wall != nullptr && finished_wall->size() <= 64U &&
                  HistorianRecordedUtcNs(*finished_wall).has_value(),
              code, "activity record node attempt end is invalid");
      attempt_end = std::pair{
          content_identity::parse_nonnegative_int64(
              RequiredMember(attempt, "finished_at_ns")),
          *finished_wall};
      fact_duration(attempt);
      optional_fact_text(attempt, "scene_operation");
      optional_fact_text(attempt, "scene_resource_id");
      const auto &caused_by = RequiredMember(attempt, "caused_by");
      Require(caused_by.is_null() == (outcome != "stopped_by_earlier_failure"), code,
              "activity record node attempt cause is invalid");
      if (!caused_by.is_null()) {
        Require(caused_by.is_object() && caused_by.as_object().size() == 2U, code,
                "activity record node attempt cause is invalid");
        Require(optional_fact_text(caused_by, "node_instance_id"), code,
                "activity record node attempt cause is invalid");
        fact_number(caused_by, "node_attempt_id", false);
      }
      {
        const auto &assessment = RequiredMember(attempt, "assessment");
        Require(assessment.is_null() || assessment.is_object(), code,
                "activity record node attempt assessment is invalid");
      }
      if (optional_fact_text(attempt, "ended_by")) {
        const auto ended_by = RequiredString(attempt, "ended_by");
        Require(ended_by == "target" || ended_by == "commit" ||
                    ended_by == "condition" || ended_by == "end_reached",
                code, "activity record node attempt end is unsupported");
      }
    } else {
      const std::set<std::string> operations{
          "add_object",
          "upsert_object",
          "remove_object",
          "update_object_pose",
          "attach_carried_object",
          "detach_carried_object",
          "detach_carried_object_at_current_pose",
          "set_collision_policy"};
      Require(operations.contains(subject), code,
              "activity record scene operation is unsupported");
      // The object, the caller, the time it took and the committed revision.
      // From the Manager's stream also the Manager start and the change's
      // sequence in it (OD-400); null for a failure that never reached it.
      const auto &change = facts_object(
          "scene_change", {"scene_resource_id", "source_label", "principal_id",
                           "duration_ms", "scene_revision_id",
                           "manager_start_id", "sequence"});
      optional_fact_text(change, "scene_resource_id");
      optional_fact_text(change, "source_label");
      optional_fact_text(change, "principal_id");
      fact_duration(change);
      fact_number(change, "scene_revision_id", true);
      Require(optional_fact_text(change, "manager_start_id") ==
                  !std::holds_alternative<std::nullptr_t>(
                      RequiredMember(change, "sequence").storage()),
              code, "activity record scene change sequence is incomplete");
      fact_number(change, "sequence", true);
    }
  } else if (scalar_kind) {
    Require(std::holds_alternative<std::nullptr_t>(action.storage()) &&
                components.as_array().empty(),
            code, "a command, output write, run event, lost-records or motion "
                  "trace record carries no action or component rows");
    const auto &facts = RequiredMember(
        record, command_finished ? "command"
                : io_output      ? "io_output"
                : run_event      ? "run_event"
                : records_lost   ? "records_lost"
                                 : "motion_trace");
    Require(facts.is_object() &&
                facts.as_object().size() >= (run_event ? 3U : 1U) &&
                facts.as_object().size() <=
                    (run_event ? 32U : records_lost ? 8U : 16U),
            code, "activity record facts are invalid");
    for (const auto &[name, value] : facts.as_object()) {
      const auto *member = std::get_if<std::string>(&value.storage());
      const auto *number = std::get_if<double>(&value.storage());
      Require(member != nullptr
                  ? member->size() <= 2048U && content_identity::is_utf8_nfc(*member)
              : number != nullptr ? std::isfinite(*number)
                                  : value.is_null() ||
                                        std::holds_alternative<bool>(value.storage()),
              code, "activity record facts value is invalid");
    }
    const auto required = [&](const std::string_view name) {
      Require(facts.find_object_member(name) != nullptr, code,
              "activity record facts field is missing");
    };
    if (command_finished) {
      // Identical refusals coalesced into this row.
      required("repeat_count");
      fact_number(facts, "repeat_count", false);
    } else if (records_lost) {
      // How many records the producer dropped (its bounded queue was full).
      required("lost_count");
      fact_number(facts, "lost_count", false);
    } else if (run_event) {
      // Stamped by the Runner at production, on its clocks, like a node
      // attempt's end.
      required("program_run_id");
      required("occurred_at_ns");
      required("occurred_at_wall");
      fact_number(facts, "program_run_id", false);
      const auto *wall = std::get_if<std::string>(
          &RequiredMember(facts, "occurred_at_wall").storage());
      Require(wall != nullptr && wall->size() <= 64U &&
                  HistorianRecordedUtcNs(*wall).has_value(),
              code, "activity record run event time is invalid");
      std::optional<std::int64_t> occurred_at_ns;
      try {
        occurred_at_ns = content_identity::parse_nonnegative_int64(
            RequiredMember(facts, "occurred_at_ns"));
      } catch (const content_identity::CanonicalValueError &) {
      }
      Require(occurred_at_ns.has_value(), code,
              "activity record run event time is invalid");
      attempt_end = std::pair{*occurred_at_ns, *wall};
    }
  } else if (program_reset) {
    Require(subject == "program_reset", code,
            "activity record Program Reset subject is unsupported");
    Require(std::holds_alternative<std::nullptr_t>(action.storage()) &&
                components.as_array().empty(),
            code, "a Program Reset record carries no action or component rows");
    // Its options, the run it reset, the Applied Program it used and the
    // scene revision the verified readback left (null when not reloaded).
    const auto &reset = RequiredMember(record, "reset");
    const std::set<std::string> reset_fields{
        "reload_initial_scene", "reset_robot_position", "reset_stored_values",
        "program_run_id",       "program_revision",     "applied_record_digest",
        "scene_revision_id",    "scene_content_hash",   "cause_code"};
    Require(reset.is_object() &&
                reset.as_object().size() == reset_fields.size(),
            code, "activity record reset facts are invalid");
    for (const auto &[name, value] : reset.as_object()) {
      Require(reset_fields.contains(name), code,
              "activity record reset field is unknown");
    }
    const auto flag = [&](const std::string_view name) {
      Require(std::holds_alternative<bool>(RequiredMember(reset, name).storage()),
              code, "activity record reset option is invalid");
    };
    const auto optional_text = [&](const std::string_view name) {
      const auto &value = RequiredMember(reset, name);
      if (std::holds_alternative<std::nullptr_t>(value.storage())) return false;
      const auto *member = std::get_if<std::string>(&value.storage());
      Require(member != nullptr, code, "activity record reset text is invalid");
      bounded(*member, 256U);
      return true;
    };
    const auto optional_number = [&](const std::string_view name) {
      const auto &value = RequiredMember(reset, name);
      if (std::holds_alternative<std::nullptr_t>(value.storage())) return false;
      const auto *member = std::get_if<double>(&value.storage());
      Require(member != nullptr && std::isfinite(*member) && *member >= 1.0 &&
                  std::floor(*member) == *member &&
                  *member <= static_cast<double>(kMaximumSafeInteger),
              code, "activity record reset number is invalid");
      return true;
    };
    flag("reload_initial_scene");
    flag("reset_robot_position");
    flag("reset_stored_values");
    optional_number("program_run_id");
    optional_text("program_revision");
    optional_text("applied_record_digest");
    optional_text("cause_code");
    Require(optional_number("scene_revision_id") ==
                optional_text("scene_content_hash"),
            code, "activity record reset scene revision is incomplete");
  } else {
    Require(std::holds_alternative<std::nullptr_t>(action.storage()), code,
            "an Apply record carries no action");
    const std::set<std::string> apply_kinds{
        "scenario_load",     "scenario_new",  "deployment_apply",
        "deployment_revert", "program_apply", "program_revert"};
    Require(apply_kinds.contains(subject), code,
            "activity record Apply kind is unsupported");
    for (const auto &row : components.as_array()) {
      Require(row.is_object() && row.as_object().size() <= 4U, code,
              "activity record component row is invalid");
      for (const auto &[name, value] : row.as_object()) {
        if (name == "error") {
          error_value(value);
          continue;
        }
        const auto *member = std::get_if<std::string>(&value.storage());
        Require(member != nullptr &&
                    (name == "component_id" || name == "disposition" ||
                     name == "lifecycle_after"),
                code, "activity record component row field is invalid");
        bounded(*member, 256U);
      }
      Require(row.find_object_member("component_id") != nullptr, code,
              "activity record component row has no component id");
    }
  }
  const bool has_error = error_value(RequiredMember(record, "error"));
  // A node attempt carries its error only when it failed or was interrupted
  // (a Stop or a preemption is no error), or its cause when it was not
  // started (OD-440).
  Require(has_error == (node_attempt
                            ? outcome == "failed" || outcome == "interrupted" ||
                                  outcome == "not_started"
                        : run_event ? outcome == "failed"
                        : records_lost ? false
                            : outcome != "succeeded" && outcome != "accepted"),
          code, "activity record error does not match its outcome");
  // A failed node attempt is WARN, never ERROR: a failed condition node is
  // ordinary control flow, and ERROR would start a failure capture.
  // The command, output-write, run-event, lost-records and motion-trace
  // kinds are never ERROR either.
  const auto severity =
      scalar_kind ? (std::set<std::string>{"refused", "failed", "unknown",
                                           "stopped", "halted", "held",
                                           "intervention_required",
                                           "interrupted", "lost"}
                             .contains(outcome)
                         ? "WARN"
                         : "INFO")
      : node_attempt ? (outcome == "failed" ? "WARN" : "INFO")
      : outcome == "succeeded" || outcome == "accepted" ? "INFO"
      : outcome == "refused" || outcome == "interrupted" ? "WARN"
                                                         : "ERROR";
  // M13: the payload is encoded once; History's one record ceiling bounds
  // it, a node attempt's deciding F4 included (OD-510 (4)).
  auto payload = EncodePayload(
      record, Object{{"clock_owner", CanonicalValue((attempt_end ? "program_runner:" : "headless:") +
                                                    application_start_id)}});
  Require(payload.json.size() <= kMaximumHistorianPayloadBytes, code,
          "activity record exceeds its byte bound");

  return MakeHistorianEvent(
      component_action ? subject
      : program_reset || node_attempt || run_event
          ? std::string("manyforge.program_runner")
      : scene_change     ? std::string("manyforge.scene")
      : records_lost     ? std::string(subject.starts_with("program_runner")
                                           ? "manyforge.program_runner"
                                           : "manyforge.headless")
      : command_finished ? std::string("manyforge.headless")
      : io_output        ? std::string("manyforge.io")
      : motion_trace     ? std::string("manyforge.motion")
                         : std::string("manyforge.composer"),
      component_action ? "component_action_finished"
      : program_reset  ? "program_reset_finished"
      : node_attempt   ? "program_node_attempt_finished"
      : scene_change   ? "scene_change_finished"
      : run_event      ? subject
      : records_lost   ? "historian_records_lost"
      : scalar_kind    ? kind
                       : "apply_finished",
      severity,
      attempt_end ? attempt_end->first : now_ns,
      attempt_end ? attempt_end->second : now_wall,
      std::move(payload.value), std::move(payload.json));
}

ProgramModelAttempt ProgramModelAttemptEvent(CanonicalValue record) {
  constexpr std::size_t kProgramModelAttemptFieldCount = 31U;
  const std::string error_code = "headless_program_model_attempt_invalid";
  Require(record.is_object() &&
              record.as_object().size() == kProgramModelAttemptFieldCount,
          error_code, "Program model-attempt record has wrong fields");
  const auto text = [&](const std::string_view name,
                        const std::size_t maximum_bytes = 512U) {
    const auto value = RequiredString(record, name);
    Require(!value.empty() && value.size() <= maximum_bytes &&
                content_identity::is_utf8_nfc(value),
            error_code,
            "Program model-attempt text field is invalid: " +
                std::string(name));
    return value;
  };
  const auto optional_digest = [&](const std::string_view name) {
    const auto value = OptionalStringMember(record, name);
    Require(!value.has_value() || content_identity::is_sha256_digest(*value),
            error_code,
            "Program model-attempt digest field is invalid: " +
                std::string(name));
    return value;
  };
  const auto counter = [&](const std::string_view name,
                           const std::uint64_t minimum = 0U) {
    const auto *value =
        std::get_if<double>(&RequiredMember(record, name).storage());
    Require(value != nullptr && std::isfinite(*value) &&
                *value >= static_cast<double>(minimum) &&
                std::floor(*value) == *value &&
                *value <= static_cast<double>(kMaximumSafeInteger),
            error_code,
            "Program model-attempt counter field is invalid: " +
                std::string(name));
    return static_cast<std::uint64_t>(*value);
  };
  Require(text("schema_version") == "manyforge.program_model_attempt.v2",
          error_code, "Program model-attempt version is unsupported");
  // ``A`` of the start that made the attempt, inside the record (1.15.12);
  // checked once at the HTTP route.
  Require(core::ParseApplicationStartId(text("application_start_id", 16U))
              .has_value(),
          error_code, "Program model-attempt start identity is invalid");
  const auto model_attempt_id = text("model_attempt_id");
  static_cast<void>(counter("program_run_id", 1U));
  text("node_instance_id");
  static_cast<void>(counter("node_attempt_id", 1U));
  const auto attempt_index = counter("external_attempt_index", 1U);
  Require(attempt_index <= 2U, error_code,
          "Program model-attempt index exceeds the bounded retry contract");
  Require(content_identity::is_sha256_digest(
              text("assistant_projection_digest", 71U)) &&
              content_identity::is_sha256_digest(
                  text("prompt_template_digest", 71U)) &&
              content_identity::is_sha256_digest(text("prompt_digest", 71U)),
          error_code, "Program model-attempt retained identity is invalid");
  text("model_endpoint_alias");
  text("external_resource_alias");
  text("model_id");
  text("prompt_template_id");
  text("prompt_template_version");
  const auto &arguments = RequiredMember(record, "argument_digests");
  Require(arguments.is_object() && arguments.as_object().size() <= 256U,
          error_code, "Program model-attempt argument digests are invalid");
  for (const auto &[name, digest_value] : arguments.as_object()) {
    const auto *digest = std::get_if<std::string>(&digest_value.storage());
    Require(!name.empty() && name.size() <= 512U &&
                content_identity::is_utf8_nfc(name) && digest != nullptr &&
                content_identity::is_sha256_digest(*digest),
            error_code, "Program model-attempt argument digest is invalid");
  }
  optional_digest("attachment_digest");
  const auto &audit_policy = RequiredMember(record, "audit_policy");
  Require(audit_policy.is_object() && audit_policy.as_object().size() == 3U,
          error_code, "Program model-attempt audit policy is invalid");
  const bool redact_arguments =
      RequiredBool(audit_policy, "redact_argument_values");
  const bool store_full_prompts =
      RequiredBool(audit_policy, "store_full_prompts");
  const bool store_full_responses =
      RequiredBool(audit_policy, "store_full_responses");
  const auto &argument_values = RequiredMember(record, "argument_values");
  Require((redact_arguments &&
           std::holds_alternative<std::nullptr_t>(argument_values.storage())) ||
              (!redact_arguments && argument_values.is_object()),
          error_code,
          "Program model-attempt argument retention disagrees with policy");
  const auto &prompt_text = RequiredMember(record, "prompt_text");
  const auto *retained_prompt =
      std::get_if<std::string>(&prompt_text.storage());
  Require((store_full_prompts && retained_prompt != nullptr &&
           !retained_prompt->empty()) ||
              (!store_full_prompts &&
               std::holds_alternative<std::nullptr_t>(prompt_text.storage())),
          error_code,
          "Program model-attempt prompt retention disagrees with policy");
  const auto outcome = text("outcome", 64U);
  const std::set<std::string> outcomes{"success",
                                       "timeout",
                                       "parse_error",
                                       "schema_error",
                                       "confidence_below_threshold",
                                       "cancelled",
                                       "transport_error",
                                       "invalid_response"};
  Require(outcomes.contains(outcome), error_code,
          "Program model-attempt outcome is unsupported");
  const auto attempt_error = OptionalStringMember(record, "error_code");
  Require((outcome == "success") == !attempt_error.has_value() &&
              (!attempt_error.has_value() ||
               (!attempt_error->empty() && attempt_error->size() <= 256U &&
                content_identity::is_utf8_nfc(*attempt_error))),
          error_code,
          "Program model-attempt error identity disagrees with outcome");
  const auto *error_message = std::get_if<std::string>(
      &RequiredMember(record, "error_message").storage());
  const auto *model_version = std::get_if<std::string>(
      &RequiredMember(record, "model_version").storage());
  const auto occurred_at_ns = content_identity::parse_nonnegative_int64(
      RequiredMember(record, "occurred_at_ns"));
  const auto occurred_at_wall = text("occurred_at_wall", 128U);
  // OD-506 (77) S2, OD-501 (3): the failure text has no bound of its own:
  // the record keeps it whole up to History's record ceiling (below).
  Require(error_message != nullptr &&
              content_identity::is_utf8_nfc(*error_message) &&
              model_version != nullptr && model_version->size() <= 4096U &&
              content_identity::is_utf8_nfc(*model_version),
          error_code, "Program model-attempt result text is invalid");
  const auto response_digest = optional_digest("response_digest");
  const auto output_digest = optional_digest("validated_output_digest");
  Require((outcome != "success" ||
           (response_digest.has_value() && output_digest.has_value())) &&
              (outcome == "success" || !output_digest.has_value()),
          error_code,
          "Program model-attempt output evidence disagrees with outcome");
  const auto &response_value = RequiredMember(record, "response_value");
  const bool response_is_present =
      std::holds_alternative<std::string>(response_value.storage()) ||
      response_value.is_object();
  Require((!store_full_responses &&
           std::holds_alternative<std::nullptr_t>(response_value.storage())) ||
              (store_full_responses &&
               ((!response_digest.has_value() && !response_is_present) ||
                (response_digest.has_value() && response_is_present))),
          error_code,
          "Program model-attempt response retention disagrees with policy");
  const auto *latency =
      std::get_if<double>(&RequiredMember(record, "latency_ms").storage());
  Require(latency != nullptr && std::isfinite(*latency) && *latency >= 0.0 &&
              *latency <= 3600000.0,
          error_code, "Program model-attempt latency is invalid");
  const auto &usage = RequiredMember(record, "usage");
  Require(std::holds_alternative<std::nullptr_t>(usage.storage()) ||
              usage.is_object(),
          error_code, "Program model-attempt usage is invalid");
  // M13: the record is the payload, encoded once.
  auto payload_json = content_identity::canonical_json(record);
  // OD-506 (77) S2, OD-501 (3): the failure text (an exception's or a
  // transport's free text) is kept whole up to History's record ceiling;
  // past it, it is cut at a UTF-8 character boundary so the record fits.
  // Each pass shortens it by the overshoot (its JSON form is at least as
  // long as its bytes), so the loop ends within a few passes. The attempt's
  // identity is its `model_attempt_id`, so a resent record cuts alike.
  if (payload_json.size() > kMaximumHistorianPayloadBytes) {
    std::string kept = *error_message;
    while (payload_json.size() > kMaximumHistorianPayloadBytes && !kept.empty()) {
      const std::size_t over = payload_json.size() - kMaximumHistorianPayloadBytes;
      std::size_t end = kept.size() > over ? kept.size() - over : 0U;
      while (end > 0U && (static_cast<unsigned char>(kept[end]) & 0xC0U) == 0x80U) --end;
      kept.resize(end);
      CanonicalValue::Object members;
      for (const auto &[name, value] : record.as_object())
        members.emplace_back(name, name == "error_message" ? CanonicalValue(kept) : value);
      record = CanonicalValue(std::move(members));
      payload_json = content_identity::canonical_json(record);
    }
  }
  Require(payload_json.size() <= kMaximumHistorianPayloadBytes,
          error_code, "Program model-attempt record exceeds its byte bound");

  return ProgramModelAttempt{MakeHistorianEvent("manyforge.program", "program_model_attempt",
                                  outcome == "success" ? "INFO" : "WARN",
                                  static_cast<std::int64_t>(occurred_at_ns),
                                  occurred_at_wall, std::move(record), std::move(payload_json)),
                             model_attempt_id};
}

namespace {

// --- The record builders (were activity_history.py, program_run_history.py) --

constexpr std::size_t kTextBytes = 2048U;
constexpr std::size_t kMaximumEventFacts = 29U;
constexpr std::size_t kFactTextBytes = 1024U;
constexpr std::size_t kCallerTextBytes = 256U;
constexpr const char *kDot = " \xC2\xB7 ";

const CanonicalValue *Find(const CanonicalValue &object, const std::string_view name) {
  return object.is_object() ? object.find_object_member(name) : nullptr;
}

CanonicalValue Get(const CanonicalValue &object, const std::string_view name) {
  const auto *member = Find(object, name);
  return member != nullptr ? *member : CanonicalValue(nullptr);
}

/// Python's truthiness of one JSON value.
bool Truthy(const CanonicalValue &value) {
  if (value.is_null()) return false;
  if (value.is_bool()) return value.as_bool();
  if (value.is_number()) return value.as_number() != 0.0;
  if (value.is_string()) return !value.as_string().empty();
  if (value.is_array()) return !value.as_array().empty();
  return !value.as_object().empty();
}

/// Python's `str(value)` of one JSON scalar as the records show it.
std::string Str(const CanonicalValue &value) {
  if (value.is_string()) return value.as_string();
  if (value.is_null()) return "None";
  if (value.is_bool()) return value.as_bool() ? "True" : "False";
  if (value.is_number()) {
    const double number = value.as_number();
    if (std::floor(number) == number && std::fabs(number) <= 9007199254740991.0)
      return std::to_string(static_cast<long long>(number));
  }
  return content_identity::canonical_json(value);
}

/// The first `limit` bytes of `text`, without a cut character.
std::string Bounded(std::string text, const std::size_t limit = kTextBytes) {
  if (text.size() <= limit) return text;
  std::size_t end = limit;
  while (end > 0U && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U) --end;
  text.resize(end);
  return text;
}

/// The first `count` characters of `text`.
std::string Characters(const std::string &text, const std::size_t count) {
  std::size_t seen = 0U;
  for (std::size_t at = 0U; at < text.size(); ++at) {
    if ((static_cast<unsigned char>(text[at]) & 0xC0U) != 0x80U) {
      if (seen == count) return text.substr(0U, at);
      ++seen;
    }
  }
  return text;
}

std::string Words(std::string identifier) {
  std::replace(identifier.begin(), identifier.end(), '_', ' ');
  return identifier;
}

/// `_error`: the typed error's code and texts, or null without a code.
/// OD-498 (e), OD-491: a text cut here (History's 2 KiB text bound) or
/// already cut by its producer (`truncated` of a P4 record error) is marked
/// `truncated: true`; an uncut error is stored exactly as before. OD-501
/// (3), OD-506 (77) S3: `history_event_id` (the record keeping the whole
/// text of a cut refusal) is kept as it came.
CanonicalValue Error(const CanonicalValue &error) {
  if (!error.is_object() || !Truthy(Get(error, "code"))) return CanonicalValue(nullptr);
  Object typed;
  bool cut = Get(error, "truncated") == CanonicalValue(true);
  if (Truthy(Get(error, "history_event_id")))
    typed.emplace_back("history_event_id", Get(error, "history_event_id"));
  for (const auto name : {"code", "message", "vendor_code", "vendor_text"})
    if (Truthy(Get(error, name))) {
      auto text = Str(Get(error, name));
      auto kept = Bounded(text);
      cut = cut || kept.size() != text.size();
      typed.emplace_back(name, CanonicalValue(std::move(kept)));
    }
  if (cut) typed.emplace_back("truncated", CanonicalValue(true));
  return CanonicalValue(std::move(typed));
}

/// `_typed_error`: with its details, whole (OD-511 (c): the P4 error is the
/// engine's LinkError, its details typed and bounded by the schema; no
/// size-based drop, OD-491).
CanonicalValue TypedError(const CanonicalValue &error) {
  auto typed = Error(error);
  if (typed.is_null()) return typed;
  const auto details = Get(error, "details");
  if (details.is_object() && !details.as_object().empty()) {
    auto members = typed.as_object();
    members.emplace_back("details", details);
    typed = CanonicalValue(std::move(members));
  }
  return typed;
}

std::string Line(const std::string &subject, const std::string &outcome,
                 const CanonicalValue &error) {
  std::string line = subject + " " + outcome;
  if (!error.is_null()) {
    line += ": " + Str(Get(error, "code"));
    if (Truthy(Get(error, "message"))) line += ": " + Str(Get(error, "message"));
    if (Truthy(Get(error, "vendor_code")))
      line += " (vendor " + Str(Get(error, "vendor_code")) + ")";
  }
  return line;
}

std::string Duration(const double milliseconds) {
  char text[64];
  if (milliseconds < 1000.0)
    std::snprintf(text, sizeof(text), "%.0f ms", milliseconds);
  else
    std::snprintf(text, sizeof(text), "%.2f s", milliseconds / 1000.0);
  return text;
}

std::string Join(const std::vector<std::string> &parts) {
  std::string joined;
  for (const auto &part : parts) {
    if (!joined.empty()) joined += kDot;
    joined += part;
  }
  return joined;
}

CanonicalValue Record(const std::string_view kind, std::string subject,
                      const std::string &outcome, CanonicalValue error,
                      const std::string &message) {
  return CanonicalValue(Object{
      {"action", CanonicalValue(nullptr)},
      {"components", CanonicalValue(Array{})},
      {"error", std::move(error)},
      {"kind", CanonicalValue(std::string(kind))},
      {"message", CanonicalValue(Bounded(message, 4096U))},
      {"outcome", CanonicalValue(outcome)},
      {"schema_version", CanonicalValue(std::string(kActivityEventSchemaVersion))},
      {"subject", CanonicalValue(std::move(subject))}});
}

CanonicalValue With(CanonicalValue record, const std::string_view name, CanonicalValue value) {
  auto members = record.as_object();
  members.emplace_back(std::string(name), std::move(value));
  return CanonicalValue(std::move(members));
}

/// `_scalar`: null, bool, a safe number or bounded text; a structured value
/// becomes its compact canonical JSON text.
CanonicalValue Scalar(const CanonicalValue &value) {
  if (value.is_null() || value.is_bool()) return value;
  if (value.is_number()) {
    const double number = value.as_number();
    if (std::floor(number) == number && std::fabs(number) > 9007199254740991.0)
      return CanonicalValue(Str(value));
    return value;
  }
  return CanonicalValue(Bounded(value.is_string() ? value.as_string()
                                                  : content_identity::canonical_json(value),
                                kFactTextBytes));
}

}  // namespace

CanonicalValue NodeAttemptActivityRecord(const CanonicalValue &facts) {
  const auto outcome = Str(Get(facts, "outcome"));
  const auto typed = outcome == "failed" || outcome == "interrupted" || outcome == "not_started"
                         ? TypedError(Get(facts, "error"))
                         : CanonicalValue(nullptr);
  Object attempt;
  for (const auto name :
       {"program_run_id", "node_instance_id", "node_attempt_id", "started_at_wall",
        "finished_at_ns", "finished_at_wall", "duration_ms", "scene_operation",
        "scene_resource_id", "caused_by", "ended_by", "assessment"})
    attempt.emplace_back(name, Get(facts, name));
  std::vector<std::string> parts{
      Line("Node " + Str(Get(facts, "node_instance_id")) + " (" +
               Str(Get(facts, "node_id")) + ")",
           outcome == "not_started"                  ? "not started"
           : outcome == "stopped_by_earlier_failure" ? "stopped by an earlier failure"
                                                     : outcome,
           typed),
      "run " + Str(Get(facts, "program_run_id")) + " attempt " +
          Str(Get(facts, "node_attempt_id")),
      Duration(Get(facts, "duration_ms").is_number() ? Get(facts, "duration_ms").as_number()
                                                      : 0.0)};
  const auto operation = Get(facts, "scene_operation");
  const auto resource = Get(facts, "scene_resource_id");
  std::string target;
  if (Truthy(operation)) target = Words(Str(operation));
  if (Truthy(resource)) target += (target.empty() ? "" : " ") + Str(resource);
  if (!target.empty()) parts.push_back(target);
  // v3: the node whose failure stopped this one.
  if (const auto *cause = Find(facts, "caused_by"); cause != nullptr && cause->is_object())
    parts.push_back("stopped after node " + Str(Get(*cause, "node_instance_id")) +
                    " failed");
  return With(Record("program_node_attempt", Str(Get(facts, "node_id")), outcome, typed,
                     Join(parts)),
              "attempt", CanonicalValue(std::move(attempt)));
}

CanonicalValue RunEventActivityRecord(const CanonicalValue &entry) {
  const auto event = Str(Get(entry, "event"));
  const auto outcome = Str(Get(entry, "outcome"));
  const auto run = Str(Get(entry, "program_run_id"));
  const auto typed = outcome == "failed" ? TypedError(Get(entry, "error"))
                                         : CanonicalValue(nullptr);
  const auto facts_value = Get(entry, "facts");
  const auto facts = facts_value.is_object() ? facts_value.as_object() : Object{};
  Object caller;
  Object kept;
  for (const auto &[name, value] : facts) {
    if ((name == "request_key" || name == "source_label") && value.is_string() &&
        !value.as_string().empty()) {
      caller.emplace_back(name, CanonicalValue(Bounded(value.as_string(), kCallerTextBytes)));
      continue;
    }
    if (kept.size() < kMaximumEventFacts) kept.emplace_back(name, Scalar(value));
  }
  const auto fact = [&](const std::string_view name) -> const CanonicalValue * {
    for (const auto &[member, value] : facts)
      if (member == name && !((name == "request_key" || name == "source_label") &&
                              value.is_string() && !value.as_string().empty()))
        return &value;
    return nullptr;
  };
  Object run_event = kept;
  run_event.emplace_back("program_run_id", Get(entry, "program_run_id"));
  {
    const auto text = Str(Get(entry, "occurred_at_ns"));
    long long number = 0;
    const auto parsed = std::sscanf(text.c_str(), "%lld", &number) == 1;
    run_event.emplace_back("occurred_at_ns",
                           parsed && number <= 9007199254740991LL
                               ? CanonicalValue(static_cast<double>(number))
                               : CanonicalValue(text));
  }
  run_event.emplace_back("occurred_at_wall", Get(entry, "occurred_at_wall"));
  std::vector<std::string> parts;
  if (event == "program_run_started") {
    parts.push_back("Program run " + run + " started");
    for (const auto &[name, label] : {std::pair{"scenario_id", "scenario"},
                                      std::pair{"program_revision", "Program"}})
      if (const auto *value = fact(name); value != nullptr && value->is_string())
        parts.push_back(std::string(label) + " " + Characters(value->as_string(), 19U));
  } else if (event == "program_run_finished") {
    parts.push_back(Line("Program run " + run, outcome, typed));
    if (const auto *reason = fact("end_reason");
        reason != nullptr && !reason->is_null() && Str(*reason) != outcome &&
        Str(*reason) != "completed")
      parts.push_back(Words(Str(*reason)));
    for (const auto name : {"stopped_by", "rule_id", "component_id", "node_instance_id"})
      if (const auto *value = fact(name); value != nullptr && value->is_string())
        parts.push_back(Words(name) + " " + value->as_string());
  } else {
    parts.push_back(outcome != "recorded"
                        ? Line("Program run " + run + " " + Words(event), outcome, typed)
                        : "Program run " + run + ": " + Words(event));
    for (const auto &[name, label] :
         {std::pair{"node_instance_id", "node"}, std::pair{"node_attempt_id", "attempt"},
          std::pair{"action_id", "action"}, std::pair{"option_id", "option"},
          std::pair{"code", "code"}})
      if (const auto *value = fact(name);
          value != nullptr && (value->is_string() ||
                               (value->is_number() &&
                                std::floor(value->as_number()) == value->as_number())))
        parts.push_back(std::string(label) + " " + Str(*value));
  }
  for (const auto &[name, value] : caller)
    if (name == "source_label") parts.push_back(value.as_string());
  auto record = With(Record("program_run_event", event, outcome, typed, Join(parts)),
                     "run_event", CanonicalValue(std::move(run_event)));
  if (!caller.empty()) record = With(std::move(record), "caller", CanonicalValue(std::move(caller)));
  return record;
}

CanonicalValue RecordsLostActivityRecord(const CanonicalValue &loss) {
  const auto count = Get(loss, "count");
  const auto first = Str(Get(loss, "first_lost_wall"));
  const auto last = Str(Get(loss, "last_lost_wall"));
  const auto when = first == last ? "at " + first : "between " + first + " and " + last;
  const bool one = count.is_number() && count.as_number() == 1.0;
  return With(Record("records_lost", std::string(kProgramHistoryPublisher), "lost",
                     CanonicalValue(nullptr),
                     "Program Runner history lost " + Str(count) + " " +
                         (one ? "record" : "records") + " " + when),
              "records_lost",
              CanonicalValue(Object{{"first_lost_wall", Get(loss, "first_lost_wall")},
                                    {"last_lost_wall", Get(loss, "last_lost_wall")},
                                    {"lost_count", count}}));
}

CanonicalValue ProgramResetActivityRecord(const CanonicalValue &body) {
  const auto outcome = Str(Get(body, "outcome"));
  const auto typed = Error(Get(body, "error"));
  const auto reset = Get(body, "reset");
  Object facts;
  for (const auto name :
       {"reload_initial_scene", "reset_robot_position", "reset_stored_values",
        "program_run_id", "program_revision", "applied_record_digest",
        "scene_revision_id", "scene_content_hash", "cause_code"})
    facts.emplace_back(name, Get(reset, name));
  const auto fact = [&](const std::string_view name) { return Get(reset, name); };
  std::vector<std::string> parts{Line("Program reset", outcome, typed)};
  if (!fact("program_run_id").is_null()) parts.push_back("run " + Str(fact("program_run_id")));
  if (!fact("scene_revision_id").is_null())
    parts.push_back("reloaded initial scene (scene revision " +
                    Str(fact("scene_revision_id")) + ")");
  else if (Truthy(fact("reload_initial_scene")))
    parts.push_back("reload initial scene");
  if (Truthy(fact("reset_robot_position"))) parts.push_back("reset robot position");
  if (Truthy(fact("reset_stored_values"))) parts.push_back("reset stored values");
  if (!fact("cause_code").is_null()) parts.push_back("cause " + Str(fact("cause_code")));
  return With(Record("program_reset", "program_reset", outcome, typed, Join(parts)),
              "reset", CanonicalValue(std::move(facts)));
}

CanonicalValue ProgramModelAttemptReceipt(const ProgramModelAttempt &attempt,
                                          const IEventHistoryStore::AppendStatus status) {
  return CanonicalValue(Object{
      {"event_id", CanonicalValue(attempt.event.event_id)},
      {"model_attempt_id", CanonicalValue(attempt.model_attempt_id)},
      {"schema_version", CanonicalValue("manyforge.program_model_attempt_commit.v1")},
      {"status", CanonicalValue(status == IEventHistoryStore::AppendStatus::kStored
                                    ? "stored"
                                    : "duplicate")}});
}

std::vector<HistorianEvent> ProgramRecordEvents(
    const link::P4RecordFrame &frame, const std::string &application_start_id,
    const std::int64_t now_ns, const std::string &now_wall,
    const std::function<void(const std::string &, const std::string &)> &failed) {
  std::vector<HistorianEvent> events;
  const auto attempt = [&](const CanonicalValue &activity) {
    try {
      events.push_back(ActivityRecordEvent(activity, application_start_id, now_ns, now_wall));
    } catch (const core::TypedError &error) {
      failed(error.code(), error.what());
    } catch (const std::exception &error) {
      failed("activity_record_invalid", error.what());
    }
  };
  // Today's record JSON (its own `schema_version` included), written from
  // the typed record by the canonical writer (OD-470 (be) 107).
  static const int kFrameTable = link::schema_json::TableIndex("P4RecordFrame");
  const auto written = link::schema_json::ToCanonicalValue(
      reinterpret_cast<const flatbuffers::Table *>(&frame), kFrameTable);
  const CanonicalValue &record = *written.find_object_member("record");
  const auto kind = frame.record_type();
  if (kind == link::P4Record::node_attempt_batch) {
    for (const char *list : {"attempts", "run_events"}) {
      const bool attempts = std::string_view(list) == "attempts";
      for (const auto &entry : record.find_object_member(list)->as_array()) {
        try {
          attempt(attempts ? NodeAttemptActivityRecord(entry) : RunEventActivityRecord(entry));
        } catch (const std::exception &error) {
          failed("activity_record_invalid", error.what());
        }
      }
    }
    if (const auto *loss = Find(record, "lost_since_last_batch");
        loss != nullptr && loss->is_object())
      attempt(RecordsLostActivityRecord(*loss));
    return events;
  }
  if (kind == link::P4Record::reset_outcome) {
    attempt(ProgramResetActivityRecord(record));
    return events;
  }
  try {
    // OD-455: the counts of instant nodes, a flight recorder.
    events.push_back(kind == link::P4Record::node_counts ? ProgramNodeCountsEvent(record)
                                                         : ProgramFlightRecorderEvent(record));
  } catch (const core::TypedError &error) {
    failed(error.code(), error.what());
  } catch (const std::exception &error) {
    failed(kRecordInvalid, error.what());
  }
  return events;
}

} // namespace manyforge::headless
