// The History records of a Program run and of the History producers; see
// history_records.hpp. The event builders moved unchanged out of
// headless_api_core.cpp (activity records v3, S1.10b); the record builders
// ported from manyforge_headless_api/activity_history.py and
// program_run_history.py.

#include "manyforge_headless/history_records.hpp"

#include "manyforge_headless/operator_alarm_owner.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_link_schema/l2_generated.h>
#include <manyforge_link_schema/p4_generated.h>
#include <manyforge_link_schema/external_text.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_core/types/application_identity.hpp>
#include <manyforge_core/types/client_address.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <iterator>
#include <memory>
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

/// The code's typed problem (OD-516 (3.1)): the schema path, the closed kind
/// and, for `activity_record_invalid` (its `size_limit` arm), nothing else.
[[nodiscard]] core::ErrorDTO TypedProblem(const std::string &code,
                                         const std::string_view path,
                                         const core::ProblemKind kind) {
  const core::ProblemError problem(std::string(path), kind);
  return code == "activity_record_invalid"
             ? problem.AsError<link::ErrorDetailsSizeLimitT>(code)
             : problem.AsError(code);
}

[[noreturn]] void CoreFail(const std::string &code, const std::string_view path,
                           const core::ProblemKind kind) {
  throw OperatorAlarmError(TypedProblem(code, path, kind));
}

void Require(const bool condition, const std::string &code,
             const std::string_view path, const core::ProblemKind kind) {
  if (!condition) CoreFail(code, path, kind);
}

const CanonicalValue &RequiredMember(const CanonicalValue &root,
                                     const std::string_view name) {
  const auto *value = root.find_object_member(name);
  Require(value != nullptr, "headless_source_invalid", name,
          core::ProblemKind::missing);
  return *value;
}

std::string RequiredString(const CanonicalValue &root,
                           const std::string_view name) {
  const auto *value =
      std::get_if<std::string>(&RequiredMember(root, name).storage());
  Require(value != nullptr && !value->empty(), "headless_source_invalid", name,
          core::ProblemKind::wrong_type);
  return *value;
}


std::optional<std::string> OptionalStringMember(const CanonicalValue &root,
                                                const std::string_view name) {
  const auto &member = RequiredMember(root, name);
  if (std::holds_alternative<std::nullptr_t>(member.storage())) {
    return std::nullopt;
  }
  const auto *value = std::get_if<std::string>(&member.storage());
  Require(value != nullptr && !value->empty(), "headless_source_invalid", name,
          core::ProblemKind::invalid_value);
  return *value;
}

bool RequiredBool(const CanonicalValue &root, const std::string_view name) {
  const auto *value = std::get_if<bool>(&RequiredMember(root, name).storage());
  Require(value != nullptr, "headless_source_invalid", name,
          core::ProblemKind::wrong_type);
  return *value;
}

/// A nonnegative int64 written like every one (a number up to 2^53 - 1,
/// decimal text beyond), or nullopt.
std::optional<std::int64_t> Int64Of(const CanonicalValue &value) {
  try {
    return content_identity::parse_nonnegative_int64(value);
  } catch (const content_identity::CanonicalValueError &) {
    return std::nullopt;
  }
}

} // namespace

namespace {

// --- OD-455: the counts of instant nodes and the flight recorder (P4) ------

/// A P4 record History cannot read is lost and counted with this code.
constexpr const char *kRecordInvalid = "program_records_frame_invalid";
/// The catalog codes of the two P4 records: a 0.5.0 row carries the code
/// where a 0.4.2 row carried the rendered line (OD-516 (3.7), OD-520).
constexpr std::string_view kProgramNodeCountsCode =
    core::event_codes::kProgramRunNodeCounts.token;
constexpr std::string_view kProgramFlightRecorderCode =
    core::event_codes::kProgramRunFlightRecorderSaved.token;
constexpr std::string_view kProgramRunTextSizesCode = core::event_codes::kProgramRunTextSizes.token;
/// A Program key: the longest system key active_tcp/<id>/<id> (p4.fbs).
constexpr std::size_t kProgramKeyBytes = 268U;
/// The engine's bounds (history_records.hpp of manyforge_program_engine).
constexpr std::size_t kNodeCountsPerRecord = 512U;
constexpr std::size_t kFlightRecorderAttempts = 200U;

void Exact(const CanonicalValue &value, const std::initializer_list<std::string_view> names,
           const std::string_view what) {
  Require(value.is_object() && value.as_object().size() == names.size(), kRecordInvalid,
          what, core::ProblemKind::unknown_member);
  for (const auto name : names)
    if (value.find_object_member(name) == nullptr)
      CoreFail(kRecordInvalid, std::string(what) + "." + std::string(name),
               core::ProblemKind::missing);
}

const CanonicalValue &At(const CanonicalValue &object, const std::string_view name) {
  return *object.find_object_member(name);  // after Exact
}

std::int64_t Whole(const CanonicalValue &value, const bool text, const std::string_view what) {
  Require(text ? value.is_string() : value.is_number(), kRecordInvalid, what,
          core::ProblemKind::wrong_type);
  try {
    return content_identity::parse_nonnegative_int64(value);
  } catch (const std::exception &) {
    CoreFail(kRecordInvalid, what, core::ProblemKind::invalid_value);
  }
}

/// UTC nanoseconds (a long of the record: a number or decimal text).
std::int64_t UtcNs(const CanonicalValue &value, const std::string_view what) {
  const auto utc = Int64Of(value);
  Require(utc.has_value(), kRecordInvalid, what, core::ProblemKind::invalid_value);
  return *utc;
}

const std::string &Name(const CanonicalValue &value, const std::string_view what) {
  const auto *text = std::get_if<std::string>(&value.storage());
  Require(text != nullptr && !text->empty() && text->size() <= 256U &&
              content_identity::is_utf8_nfc(*text),
          kRecordInvalid, what, core::ProblemKind::invalid_identifier);
  return *text;
}

struct CountsSummary {
  std::int64_t from_ns{};
  std::int64_t to_ns{};
  std::int64_t to_utc_ns{};
  std::uint64_t succeeded{};
  std::uint64_t failed{};
  std::size_t nodes{};
};

/// A count window's `window`, `nodes` (absent in a flight recorder's
/// summary) and `totals`, checked strictly.
CountsSummary CheckCounts(const CanonicalValue &body, const std::size_t maximum_nodes,
                          const bool totals_are_these_nodes) {
  CountsSummary summary;
  const auto &window = At(body, "window");
  Exact(window, {"from_ns", "to_ns", "from_utc_ns", "to_utc_ns"}, "window");
  summary.from_ns = Whole(At(window, "from_ns"), true, "window.from_ns");
  summary.to_ns = Whole(At(window, "to_ns"), true, "window.to_ns");
  Require(summary.from_ns <= summary.to_ns, kRecordInvalid, "window",
          core::ProblemKind::out_of_range);
  static_cast<void>(UtcNs(At(window, "from_utc_ns"), "window.from_utc_ns"));
  summary.to_utc_ns = UtcNs(At(window, "to_utc_ns"), "window.to_utc_ns");
  const auto &totals = At(body, "totals");
  Exact(totals, {"succeeded", "failed"}, "totals");
  summary.succeeded = static_cast<std::uint64_t>(Whole(At(totals, "succeeded"), false, "totals.succeeded"));
  summary.failed = static_cast<std::uint64_t>(Whole(At(totals, "failed"), false, "totals.failed"));
  if (body.find_object_member("nodes") == nullptr) return summary;
  const auto &nodes = At(body, "nodes");
  Require(nodes.is_array() && nodes.as_array().size() <= maximum_nodes, kRecordInvalid,
          "nodes", core::ProblemKind::too_large);
  std::uint64_t succeeded = 0U;
  std::uint64_t failed = 0U;
  std::optional<std::string> previous;
  for (const auto &node : nodes.as_array()) {
    Exact(node, {"node_instance_id", "node_id", "succeeded", "failed", "first_finished_ns",
                 "last_finished_ns", "first_finished_utc_ns", "last_finished_utc_ns"},
          "nodes[]");
    std::string id = Name(At(node, "node_instance_id"), "nodes[].node_instance_id");
    Require(!previous.has_value() || *previous < id, kRecordInvalid,
            "nodes", core::ProblemKind::invalid_value);
    previous = std::move(id);
    static_cast<void>(Name(At(node, "node_id"), "nodes[].node_id"));
    const auto ok = static_cast<std::uint64_t>(Whole(At(node, "succeeded"), false, "nodes[].succeeded"));
    const auto bad = static_cast<std::uint64_t>(Whole(At(node, "failed"), false, "nodes[].failed"));
    Require(ok + bad >= 1U, kRecordInvalid, "nodes[]", core::ProblemKind::empty);
    const auto first = Whole(At(node, "first_finished_ns"), true, "nodes[].first_finished_ns");
    const auto last = Whole(At(node, "last_finished_ns"), true, "nodes[].last_finished_ns");
    Require(summary.from_ns <= first && first <= last && last <= summary.to_ns, kRecordInvalid,
            "nodes[]", core::ProblemKind::out_of_range);
    static_cast<void>(UtcNs(At(node, "first_finished_utc_ns"), "nodes[].first_finished_utc_ns"));
    static_cast<void>(UtcNs(At(node, "last_finished_utc_ns"), "nodes[].last_finished_utc_ns"));
    succeeded += ok;
    failed += bad;
  }
  // The totals are the window's; a part of a split window lists some of
  // its nodes only.
  Require(totals_are_these_nodes ? summary.succeeded == succeeded && summary.failed == failed
                                 : summary.succeeded >= succeeded && summary.failed >= failed,
          kRecordInvalid, "totals", core::ProblemKind::mismatch);
  summary.nodes = nodes.as_array().size();
  return summary;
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

EncodedPayload Payload(const CanonicalValue &record, const std::string &start,
                       const std::string_view code) {
  return EncodePayload(record, Object{{"clock_owner", CanonicalValue("program_runner:" + start)},
                                      {"code", CanonicalValue(std::string(code))}});
}

std::string StartOf(const CanonicalValue &record) {
  const auto *start = std::get_if<std::string>(&At(record, "application_start_id").storage());
  Require(start != nullptr && core::ParseApplicationStartId(*start).has_value(), kRecordInvalid,
          "application_start_id", core::ProblemKind::invalid_identifier);
  return *start;
}

} // namespace

HistorianEvent ProgramNodeCountsEvent(const CanonicalValue &record) {
  Exact(record, {"schema_version", "application_start_id", "program_run_id", "reason", "part",
                 "parts", "window", "nodes", "totals"},
        "record");
  Require(At(record, "schema_version") == CanonicalValue(std::string(kProgramNodeCountsSchemaVersion)),
          kRecordInvalid, "schema_version", core::ProblemKind::version_unsupported);
  const auto start = StartOf(record);
  const auto run = Whole(At(record, "program_run_id"), false, "program_run_id");
  Require(run >= 1, kRecordInvalid, "program_run_id", core::ProblemKind::out_of_range);
  const auto *reason = std::get_if<std::string>(&At(record, "reason").storage());
  Require(reason != nullptr && (*reason == "period" || *reason == "run_end" || *reason == "flight_recorder"),
          kRecordInvalid, "reason", core::ProblemKind::unsupported);
  const auto part = Whole(At(record, "part"), false, "part");
  const auto parts = Whole(At(record, "parts"), false, "parts");
  Require(part >= 1 && part <= parts, kRecordInvalid, "part", core::ProblemKind::out_of_range);
  const auto counts = CheckCounts(record, kNodeCountsPerRecord, parts == 1);
  Require(counts.nodes >= 1U, kRecordInvalid, "nodes", core::ProblemKind::empty);
  // M13: the payload is encoded once; History's record ceiling bounds it.
  auto payload = Payload(record, start, kProgramNodeCountsCode);
  Require(payload.json.size() <= kMaximumHistorianPayloadBytes,
          kRecordInvalid, "record", core::ProblemKind::too_large);
  return MakeHistorianEvent("manyforge.program_runner", "program_node_counts", "INFO", counts.to_ns,
                            counts.to_utc_ns, std::move(payload.value), std::move(payload.json));
}

HistorianEvent ProgramRunTextSizesEvent(const CanonicalValue &record) {
  Exact(record, {"schema_version", "application_start_id", "program_run_id", "at_ns", "at_utc_ns", "sizes"},
        "record");
  Require(At(record, "schema_version") == CanonicalValue(std::string(kProgramRunTextSizesSchemaVersion)),
          kRecordInvalid, "schema_version", core::ProblemKind::version_unsupported);
  const auto start = StartOf(record);
  const auto run = Whole(At(record, "program_run_id"), false, "program_run_id");
  Require(run >= 1, kRecordInvalid, "program_run_id", core::ProblemKind::out_of_range);
  const auto at_ns = Whole(At(record, "at_ns"), true, "at_ns");
  const auto at_utc_ns = UtcNs(At(record, "at_utc_ns"), "at_utc_ns");
  const auto &sizes = At(record, "sizes");
  Require(sizes.is_array(), kRecordInvalid, "sizes", core::ProblemKind::wrong_type);
  Require(!sizes.as_array().empty(), kRecordInvalid, "sizes", core::ProblemKind::empty);
  const std::string *previous = nullptr;
  for (const auto &size : sizes.as_array()) {
    Exact(size, {"key", "bytes"}, "sizes[]");
    const auto *key = std::get_if<std::string>(&At(size, "key").storage());
    Require(key != nullptr && !key->empty() && key->size() <= kProgramKeyBytes &&
                content_identity::is_utf8_nfc(*key),
            kRecordInvalid, "sizes[].key", core::ProblemKind::invalid_identifier);
    // Key order, each key once.
    Require(previous == nullptr || *previous < *key, kRecordInvalid, "sizes[].key", core::ProblemKind::mismatch);
    previous = key;
    static_cast<void>(Whole(At(size, "bytes"), false, "sizes[].bytes"));
  }
  auto payload = Payload(record, start, kProgramRunTextSizesCode);
  Require(payload.json.size() <= kMaximumHistorianPayloadBytes,
          kRecordInvalid, "record", core::ProblemKind::too_large);
  return MakeHistorianEvent("manyforge.program_runner", "program_run_text_sizes", "INFO", at_ns, at_utc_ns,
                            std::move(payload.value), std::move(payload.json));
}

HistorianEvent ProgramFlightRecorderEvent(const CanonicalValue &record) {
  Exact(record, {"schema_version", "application_start_id", "program_run_id", "trigger", "attempts",
                 "overwritten", "counts"},
        "record");
  Require(At(record, "schema_version") == CanonicalValue(std::string(kProgramFlightRecorderSchemaVersion)),
          kRecordInvalid, "schema_version", core::ProblemKind::version_unsupported);
  const auto start = StartOf(record);
  const auto run = Whole(At(record, "program_run_id"), false, "program_run_id");
  Require(run >= 1, kRecordInvalid, "program_run_id", core::ProblemKind::out_of_range);
  const auto &trigger = At(record, "trigger");
  Exact(trigger, {"kind", "at_ns", "at_utc_ns", "node_instance_id", "node_attempt_id", "stop_event_id", "code"},
        "trigger");
  const auto *kind = std::get_if<std::string>(&At(trigger, "kind").storage());
  Require(kind != nullptr && (*kind == "run_failed" || *kind == "failure_pause" || *kind == "stop" ||
                              *kind == "halt" || *kind == "cell_latched"),
          kRecordInvalid, "trigger.kind", core::ProblemKind::unsupported);
  const auto at_ns = Whole(At(trigger, "at_ns"), true, "trigger.at_ns");
  const auto at_utc_ns = UtcNs(At(trigger, "at_utc_ns"), "trigger.at_utc_ns");
  const auto optional_name = [&](const std::string_view name) -> std::optional<std::string> {
    const auto &value = At(trigger, name);
    if (value.is_null()) return std::nullopt;
    return Name(value, std::string("trigger.") + std::string(name));
  };
  const auto optional_number = [&](const std::string_view name) -> std::optional<std::int64_t> {
    const auto &value = At(trigger, name);
    if (value.is_null()) return std::nullopt;
    const auto number = Whole(value, false, std::string("trigger.") + std::string(name));
    Require(number >= 1, kRecordInvalid, std::string("trigger.") + std::string(name),
            core::ProblemKind::out_of_range);
    return number;
  };
  static_cast<void>(optional_name("node_instance_id"));
  static_cast<void>(optional_name("code"));
  static_cast<void>(optional_number("node_attempt_id"));
  static_cast<void>(optional_number("stop_event_id"));
  const auto &attempts = At(record, "attempts");
  Require(attempts.is_array() && attempts.as_array().size() <= kFlightRecorderAttempts, kRecordInvalid,
          "attempts", core::ProblemKind::too_large);
  for (const auto &attempt : attempts.as_array()) {
    Exact(attempt, {"program_run_id", "node_instance_id", "node_id", "node_attempt_id",
                    "started_at_utc_ns", "finished_at_ns", "finished_at_utc_ns", "duration_ms", "outcome",
                    "error", "scene_operation", "scene_resource_id", "caused_by", "ended_by", "assessment"},
          "attempts[]");
    // OD-505 (71): the deciding F4 is in the attempt's own batch entry only.
    Require(At(attempt, "assessment").is_null(), kRecordInvalid,
            "attempts[].assessment", core::ProblemKind::not_allowed);
    Require(Whole(At(attempt, "program_run_id"), false, "attempts[].program_run_id") == run,
            kRecordInvalid, "attempts[].program_run_id", core::ProblemKind::mismatch);
    try {
      // The attempt as a batch entry is checked as History checks one.
      static_cast<void>(ActivityRecordEvent(NodeAttemptActivityRecord(attempt), start, at_ns, at_utc_ns));
    } catch (const OperatorAlarmError &error) {
      // The entry's own problem, one level out (C18, OD-518 D1).
      auto outer = TypedProblem(kRecordInvalid, "attempts[]", core::ProblemKind::invalid_value);
      core::SetCause(outer, error.error());
      throw OperatorAlarmError(std::move(outer));
    }
  }
  static_cast<void>(Whole(At(record, "overwritten"), false, "overwritten"));
  const auto &counts_body = At(record, "counts");
  // The window, its totals and the count records (`parts`) that list its
  // nodes at the same instant.
  Exact(counts_body, {"window", "totals", "parts"}, "counts");
  static_cast<void>(CheckCounts(counts_body, 0U, true));
  static_cast<void>(Whole(At(counts_body, "parts"), false, "counts.parts"));
  // A Stop is no error: WARN, and a failure capture opens on it
  // (sqlite_event_history_store.cpp IsFailureTrigger).
  auto payload = Payload(record, start, kProgramFlightRecorderCode);
  Require(payload.json.size() <= kMaximumHistorianPayloadBytes,
          kRecordInvalid, "record", core::ProblemKind::too_large);
  return MakeHistorianEvent("manyforge.program_runner", "program_flight_recorder", "WARN", at_ns, at_utc_ns,
                            std::move(payload.value), std::move(payload.json));
}
namespace {

/// ActivityRecordEvent with the clock `now_ns` was read on: `now_owner` is
/// that clock's owner prefix (`headless:` for Headless's event clock,
/// `program_runner:` for the host's raw CLOCK_MONOTONIC the Runner stamps
/// with). A record carrying its own end time is always the Runner's.
HistorianEvent StampedActivityEvent(CanonicalValue record,
                                    const std::string &application_start_id,
                                    const std::int64_t now_ns,
                                    const std::int64_t now_utc_ns,
                                    std::optional<std::string> error_reference,
                                    const std::string_view now_owner) {
  const std::string code = "activity_record_invalid";
  Require(record.is_object(), code, "record", core::ProblemKind::wrong_type);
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
  // start, end or audit event and a producer's lost records carry one flat
  // object of scalar facts; any kind may name its caller.
  const bool command_finished =
      kind_text != nullptr && *kind_text == "command_finished";
  const bool io_output = kind_text != nullptr && *kind_text == "io_output_written";
  const bool run_event = kind_text != nullptr && *kind_text == "program_run_event";
  const bool records_lost = kind_text != nullptr && *kind_text == "records_lost";
  const bool scalar_kind =
      command_finished || io_output || run_event || records_lost;
  const bool has_caller = record.find_object_member("caller") != nullptr;
  std::set<std::string> fields{"schema_version", "kind",   "subject",
                               "action",         "outcome", "error",
                               "components"};
  if (program_reset) fields.insert("reset");
  if (node_attempt) fields.insert("attempt");
  if (scene_change) fields.insert("scene_change");
  if (command_finished) fields.insert("command");
  if (io_output) fields.insert("io_output");
  if (run_event) fields.insert("run_event");
  if (records_lost) fields.insert("records_lost");
  if (has_caller) fields.insert("caller");
  Require(record.as_object().size() == fields.size(), code,
          "record", core::ProblemKind::unknown_member);
  for (const auto &[name, value] : record.as_object()) {
    Require(fields.contains(name), code, name, core::ProblemKind::unknown_member);
  }
  const auto bounded = [&](const std::string &value, std::size_t limit,
                           const std::string_view path) {
    Require(!value.empty() && value.size() <= limit &&
                content_identity::is_utf8_nfc(value),
            code, path, core::ProblemKind::invalid_value);
  };
  const auto text = [&](const std::string_view name, std::size_t limit = 256U) {
    const auto *value =
        std::get_if<std::string>(&RequiredMember(record, name).storage());
    Require(value != nullptr, code, name, core::ProblemKind::wrong_type);
    bounded(*value, limit, name);
    return *value;
  };
  // The v5 typed error (OD-516 (3.2)), whole (OD-547 (1)): code and, each
  // only when set, its reason, producer, typed details, typed cause,
  // external text, the vendor's code and the reference of the record that
  // keeps it whole.
  const auto error_value = [&](const CanonicalValue &error) {
    if (std::holds_alternative<std::nullptr_t>(error.storage())) return false;
    Require(error.is_object() && error.as_object().size() <= 8U, code,
            "error", core::ProblemKind::unknown_member);
    bool has_code = false;
    for (const auto &[name, value] : error.as_object()) {
      if (name == "details" || name == "cause" || name == "external_text" ||
          name == "reference") {
        Require(value.is_object(), code, std::string("error.") + name,
                core::ProblemKind::wrong_type);
        continue;
      }
      const auto *member = std::get_if<std::string>(&value.storage());
      Require(member != nullptr && (name == "code" || name == "reason" ||
                                    name == "vendor_code" || name == "producer"),
              code, std::string("error.") + name, core::ProblemKind::unknown_member);
      bounded(*member, 256U, std::string("error.") + name);
      has_code = has_code || name == "code";
    }
    Require(has_code, code, "error.code", core::ProblemKind::missing);
    return true;
  };
  Require(text("schema_version") == kActivityEventSchemaVersion, code,
          "schema_version", core::ProblemKind::version_unsupported);
  const auto kind = text("kind");
  const auto subject = text("subject");
  const auto outcome = text("outcome");
  const bool component_action = kind == "component_action";
  Require(component_action || program_reset ||
              node_attempt || scene_change || scalar_kind,
          code, "kind", core::ProblemKind::unsupported);
  if (has_caller) {
    const auto &caller = RequiredMember(record, "caller");
    Require(caller.is_object() && !caller.as_object().empty() &&
                caller.as_object().size() <= 7U,
            code, "caller", core::ProblemKind::unknown_member);
    for (const auto &[name, value] : caller.as_object()) {
      const auto *member = std::get_if<std::string>(&value.storage());
      Require(member != nullptr &&
                  (name == "request_id" || name == "request_key" ||
                   name == "transport" || name == "source_label" ||
                   name == "assurance" || name == "principal_id" ||
                   name == "client_address"),
              code, std::string("caller.") + name, core::ProblemKind::unknown_member);
      bounded(*member, 256U, std::string("caller.") + name);
      Require(name != "transport" || *member == "ros" || *member == "http" ||
                  *member == "internal" || *member == "ws" || *member == "mcp",
              code, "caller.transport", core::ProblemKind::unsupported);
      Require(name != "assurance" || *member == "unverified" ||
                  *member == "externally_authenticated",
              code, "caller.assurance", core::ProblemKind::unsupported);
      Require(name != "client_address" ||
                  core::ParseClientAddress(*member).has_value(),
              code, "caller.client_address", core::ProblemKind::invalid_value);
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
          "subject", core::ProblemKind::invalid_identifier);
  // A producer name: lowercase letters, digits, '_' and '.'.
  Require(!records_lost ||
              (subject.size() <= 64U &&
               std::all_of(subject.begin(), subject.end(), [](const char c) {
                 return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                        c == '_' || c == '.';
               })),
          code, "subject", core::ProblemKind::invalid_identifier);
  const std::set<std::string> outcomes =
      run_event ? std::set<std::string>{}
      : records_lost ? std::set<std::string>{"lost"}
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
          : std::set<std::string>{"succeeded", "failed", "interrupted",
                                  "stopped", "preempted",
                                  "stopped_by_earlier_failure", "not_started"};
  Require(run_event ? identifier(outcome, false) : outcomes.contains(outcome),
          code, "outcome", core::ProblemKind::unsupported);
  const auto &action = RequiredMember(record, "action");
  const auto &components = RequiredMember(record, "components");
  Require(components.is_array() && components.as_array().size() <= 256U, code,
          "components", core::ProblemKind::too_large);
  // The exact fields of a kind's facts object.
  const auto facts_object = [&](const std::string_view name,
                                const std::set<std::string> &names,
                                const std::set<std::string> &omittable = {})
      -> const CanonicalValue & {
    const auto &facts = RequiredMember(record, name);
    const auto present = std::count_if(omittable.begin(), omittable.end(), [&](const auto &member) {
      return facts.find_object_member(member) != nullptr;
    });
    Require(facts.is_object() && facts.as_object().size() == names.size() + static_cast<std::size_t>(present),
            code, name, core::ProblemKind::unknown_member);
    for (const auto &[member, value] : facts.as_object()) {
      Require(names.contains(member) || omittable.contains(member), code, std::string(name) + "." + member,
              core::ProblemKind::unknown_member);
    }
    return facts;
  };
  const auto optional_fact_text = [&](const CanonicalValue &facts,
                                      const std::string_view name) {
    const auto &value = RequiredMember(facts, name);
    if (std::holds_alternative<std::nullptr_t>(value.storage())) return false;
    const auto *member = std::get_if<std::string>(&value.storage());
    Require(member != nullptr, code, name, core::ProblemKind::wrong_type);
    bounded(*member, 256U, name);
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
            code, name, core::ProblemKind::out_of_range);
  };
  const auto fact_duration = [&](const CanonicalValue &facts) {
    const auto *member =
        std::get_if<double>(&RequiredMember(facts, "duration_ms").storage());
    Require(member != nullptr && std::isfinite(*member) && *member >= 0.0,
            code, "duration_ms", core::ProblemKind::out_of_range);
  };
  // A node attempt's end or a run event (Runner monotonic ns, UTC ns): its
  // event time.
  std::optional<std::pair<std::int64_t, std::int64_t>> attempt_end;
  if (component_action) {
    text("action", 64U);
    Require(components.as_array().empty(), code,
            "components", core::ProblemKind::not_allowed);
  } else if (node_attempt || scene_change) {
    Require(std::holds_alternative<std::nullptr_t>(action.storage()) &&
                components.as_array().empty(),
            code, "action", core::ProblemKind::not_allowed);
    if (node_attempt) {
      // The subject is the node type; the facts name the run, the node
      // instance, the attempt, its start and duration and, for a scene
      // node, the scene operation and object.
      const auto &attempt = facts_object(
          "attempt", {"program_run_id", "node_instance_id", "node_attempt_id",
                      "started_at_utc_ns", "finished_at_ns", "finished_at_utc_ns",
                      "duration_ms", "scene_operation", "scene_resource_id",
                      // v3: the node whose failure stopped this one (exactly
                      // when stopped_by_earlier_failure) and how a motion
                      // ended.
                      "caused_by", "ended_by",
                      // OD-505 (71): the attempt's deciding F4, typed
                      // (p4.fbs OperationAssessmentValue), or null.
                      "assessment"}, {"detail", "resolved_inputs", "blend_joined_into", "rejected_pose", "pick_evidence",
                                      "applied_model", "triggers"});
      if (const auto *triggers = attempt.find_object_member("triggers")) {
        // The P4 schema checks the typed fields;
        // keep the same bounds and answer rules as the attempt writer.
        constexpr std::size_t kMaxTriggers = 8U;
        Require(triggers->is_array() && triggers->as_array().size() <= kMaxTriggers,
                code, "attempt.triggers", core::ProblemKind::cardinality);
        for (const auto &trigger : triggers->as_array()) {
          Exact(trigger, {"index", "fired", "fired_at_ns", "point_used", "lag_s",
                          "fired_at_start_by_lag", "outcome", "error"}, "attempt.triggers[]");
          const auto &index = At(trigger, "index");
          Require(index.is_number() && index.as_number() >= 0.0 && index.as_number() < kMaxTriggers &&
                      std::floor(index.as_number()) == index.as_number(),
                  code, "attempt.triggers[].index", core::ProblemKind::out_of_range);
          const auto &answer = At(trigger, "outcome");
          Require(RequiredBool(trigger, "fired") || (At(trigger, "fired_at_ns").is_null() && answer.is_null()),
                  code, "attempt.triggers[].fired", core::ProblemKind::mismatch);
          const auto &error = At(trigger, "error");
          Require(error.is_null() || (answer.is_string() && answer.as_string() != "succeeded" &&
                                      error.is_object() && optional_fact_text(error, "code")),
                  code, "attempt.triggers[].error", core::ProblemKind::mismatch);
        }
      }
      if (const auto *model = attempt.find_object_member("applied_model")) {
        Require(attempt.find_object_member("rejected_pose") != nullptr, code,
                "attempt.applied_model", core::ProblemKind::mismatch);
        Exact(*model, {"graph_revision", "retained_bundle_id"}, "attempt.applied_model");
        for (const auto *name : {"graph_revision", "retained_bundle_id"}) {
          const auto *id = std::get_if<std::string>(&RequiredMember(*model, name).storage());
          Require(id != nullptr, code, name, core::ProblemKind::wrong_type);
          bounded(*id, link::catalog::kIdentityBytes, name);
        }
      }
      if (const auto *evidence = attempt.find_object_member("pick_evidence")) {
        Require(outcome == "failed" && evidence->is_object(), code,
                "attempt.pick_evidence", core::ProblemKind::mismatch);
      }
      if (const auto *pose = attempt.find_object_member("rejected_pose")) {
        Require(outcome == "failed" && pose->is_object(), code,
                "attempt.rejected_pose", core::ProblemKind::mismatch);
        Require(optional_fact_text(*pose, "component_id"), code,
                "attempt.rejected_pose.component_id", core::ProblemKind::missing);
        const auto *index = pose->find_object_member("candidate_index");
        const auto *stage = pose->find_object_member("stage");
        Require((index == nullptr) == (stage == nullptr), code,
                "attempt.rejected_pose.stage", core::ProblemKind::mismatch);
        const auto check_joints = [&](const auto &joints, const char *coordinates, const char *path) {
          const auto &names = RequiredMember(joints, "joint_names");
          const auto &positions = RequiredMember(joints, coordinates);
          Require(names.is_array() && positions.is_array() && !names.as_array().empty() &&
                      names.as_array().size() == positions.as_array().size(),
                  code, path, core::ProblemKind::cardinality);
        };
        check_joints(RequiredMember(*pose, "joints"), "positions_rad", "attempt.rejected_pose.joints");
        if (const auto *gripper = pose->find_object_member("gripper_joints"))
          check_joints(*gripper, "positions_si", "attempt.rejected_pose.gripper_joints");
      }
      if (const auto *inputs = attempt.find_object_member("resolved_inputs")) {
        Exact(*inputs, {"parameters", "blackboard", "origins"}, "attempt.resolved_inputs");
        Require(RequiredMember(*inputs, "parameters").is_object() &&
                    RequiredMember(*inputs, "blackboard").is_object() &&
                    RequiredMember(*inputs, "origins").is_array(),
                code, "attempt.resolved_inputs", core::ProblemKind::invalid_value);
      }
      if (const auto *detail = attempt.find_object_member("detail")) {
        Require(detail->is_string() && detail->as_string() == "effect_not_observed",
                code, "attempt.detail", core::ProblemKind::unsupported);
        Require(outcome == "succeeded" && (subject == "io.set_output" || subject == "io.set_outputs"),
                code, "attempt.detail", core::ProblemKind::mismatch);
      }
      fact_number(attempt, "program_run_id", false);
      fact_number(attempt, "node_attempt_id", false);
      Require(optional_fact_text(attempt, "node_instance_id"), code,
              "attempt.node_instance_id", core::ProblemKind::missing);
      Require(Int64Of(RequiredMember(attempt, "started_at_utc_ns")).has_value(),
              code, "attempt.started_at_utc_ns", core::ProblemKind::invalid_value);
      // The event is stamped at the attempt's end on the Runner's clocks.
      const auto finished_utc_ns = Int64Of(RequiredMember(attempt, "finished_at_utc_ns"));
      Require(finished_utc_ns.has_value(),
              code, "attempt.finished_at_utc_ns", core::ProblemKind::invalid_value);
      attempt_end = std::pair{
          content_identity::parse_nonnegative_int64(
              RequiredMember(attempt, "finished_at_ns")),
          *finished_utc_ns};
      fact_duration(attempt);
      optional_fact_text(attempt, "scene_operation");
      optional_fact_text(attempt, "scene_resource_id");
      if (attempt.find_object_member("blend_joined_into") != nullptr)
        Require(optional_fact_text(attempt, "blend_joined_into"), code,
                "attempt.blend_joined_into", core::ProblemKind::wrong_type);
      const auto &caused_by = RequiredMember(attempt, "caused_by");
      Require(caused_by.is_null() == (outcome != "stopped_by_earlier_failure"), code,
              "attempt.caused_by", core::ProblemKind::mismatch);
      if (!caused_by.is_null()) {
        Require(caused_by.is_object() && caused_by.as_object().size() == 2U, code,
                "attempt.caused_by", core::ProblemKind::unknown_member);
        Require(optional_fact_text(caused_by, "node_instance_id"), code,
                "attempt.caused_by.node_instance_id", core::ProblemKind::missing);
        fact_number(caused_by, "node_attempt_id", false);
      }
      {
        const auto &assessment = RequiredMember(attempt, "assessment");
        Require(assessment.is_null() || assessment.is_object(), code,
                "attempt.assessment", core::ProblemKind::wrong_type);
      }
      if (optional_fact_text(attempt, "ended_by")) {
        const auto ended_by = RequiredString(attempt, "ended_by");
        Require(ended_by == "target" || ended_by == "commit" ||
                    ended_by == "condition" || ended_by == "end_reached",
                code, "attempt.ended_by", core::ProblemKind::unsupported);
      }
    } else {
      // Every scene operation of the schema, by its name there.
      const auto &operations = link::EnumValuesSceneOperation();
      Require(std::any_of(std::begin(operations), std::end(operations),
                          [&](const auto operation) {
                            return operation != link::SceneOperation::NONE &&
                                   subject == link::EnumNameSceneOperation(operation);
                          }),
              code, "subject", core::ProblemKind::unsupported);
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
              code, "scene_change.sequence", core::ProblemKind::incomplete);
      fact_number(change, "sequence", true);
    }
  } else if (scalar_kind) {
    Require(std::holds_alternative<std::nullptr_t>(action.storage()) &&
                components.as_array().empty(),
            code, "action", core::ProblemKind::not_allowed);
    const std::string_view facts_member =
        command_finished ? "command"
        : io_output      ? "io_output"
        : run_event      ? "run_event"
                         : "records_lost";
    const auto &facts = RequiredMember(record, facts_member);
    Require(facts.is_object() &&
                facts.as_object().size() >= (run_event ? 3U : 1U) &&
                facts.as_object().size() <=
                    (run_event ? 32U : records_lost ? 8U : 16U),
            code, facts_member, core::ProblemKind::unknown_member);
    for (const auto &[name, value] : facts.as_object()) {
      const auto *member = std::get_if<std::string>(&value.storage());
      const auto *number = std::get_if<double>(&value.storage());
      Require(member != nullptr
                  ? member->size() <= 2048U && content_identity::is_utf8_nfc(*member)
              : number != nullptr ? std::isfinite(*number)
                                  : value.is_null() ||
                                        std::holds_alternative<bool>(value.storage()),
              code, std::string(facts_member) + "." + name, core::ProblemKind::invalid_value);
    }
    const auto required = [&](const std::string_view name) {
      Require(facts.find_object_member(name) != nullptr, code,
              std::string(facts_member) + "." + std::string(name),
              core::ProblemKind::missing);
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
      if (subject == "blend_not_possible") {
        if (const auto *failure = facts.find_object_member("join_failure")) {
          const auto &reason = RequiredMember(facts, "reason");
          const auto *reason_text = std::get_if<std::string>(&reason.storage());
          Require(reason_text != nullptr && *reason_text == "joined_path_unavailable",
                  code, "run_event.join_failure", core::ProblemKind::not_allowed);
          const auto *name = std::get_if<std::string>(&failure->storage());
          const auto &checks = link::EnumValuesErrorDetailsPlanningFailureJoinFailure();
          Require(name != nullptr && std::any_of(std::begin(checks), std::end(checks),
                      [name](const auto check) {
                        return *name == link::EnumNameErrorDetailsPlanningFailureJoinFailure(check);
                      }),
                  code, "run_event.join_failure", core::ProblemKind::invalid_value);
        }
      }
      // Stamped by the Runner at production, on its clocks, like a node
      // attempt's end.
      required("program_run_id");
      required("occurred_at_ns");
      required("occurred_at_utc_ns");
      fact_number(facts, "program_run_id", false);
      const auto occurred_at_utc_ns = Int64Of(RequiredMember(facts, "occurred_at_utc_ns"));
      Require(occurred_at_utc_ns.has_value(), code,
              std::string(facts_member) + ".occurred_at_utc_ns",
              core::ProblemKind::invalid_value);
      const auto occurred_at_ns = Int64Of(RequiredMember(facts, "occurred_at_ns"));
      Require(occurred_at_ns.has_value(), code,
              std::string(facts_member) + ".occurred_at_ns", core::ProblemKind::invalid_value);
      attempt_end = std::pair{*occurred_at_ns, *occurred_at_utc_ns};
    }
  } else {
    Require(subject == "program_reset", code,
            "subject", core::ProblemKind::unsupported);
    Require(std::holds_alternative<std::nullptr_t>(action.storage()) &&
                components.as_array().empty(),
            code, "action", core::ProblemKind::not_allowed);
    // Its options, the run it reset, the Applied Program it used and the
    // scene revision the verified readback left (null when not reloaded).
    const auto &reset = RequiredMember(record, "reset");
    const std::set<std::string> reset_fields{
        "reload_initial_scene", "reset_robot_position", "reset_stored_values",
        "program_run_id",       "program_revision",     "applied_record_digest",
        "scene_revision_id",    "scene_content_hash",   "cause_code"};
    Require(reset.is_object() &&
                reset.as_object().size() == reset_fields.size(),
            code, "reset", core::ProblemKind::unknown_member);
    for (const auto &[name, value] : reset.as_object()) {
      Require(reset_fields.contains(name), code, std::string("reset.") + name,
              core::ProblemKind::unknown_member);
    }
    const auto flag = [&](const std::string_view name) {
      Require(std::holds_alternative<bool>(RequiredMember(reset, name).storage()),
              code, std::string("reset.") + std::string(name),
              core::ProblemKind::wrong_type);
    };
    const auto optional_text = [&](const std::string_view name) {
      const auto &value = RequiredMember(reset, name);
      if (std::holds_alternative<std::nullptr_t>(value.storage())) return false;
      const auto *member = std::get_if<std::string>(&value.storage());
      Require(member != nullptr, code, std::string("reset.") + std::string(name),
              core::ProblemKind::wrong_type);
      bounded(*member, 256U, std::string("reset.") + std::string(name));
      return true;
    };
    const auto optional_number = [&](const std::string_view name) {
      const auto &value = RequiredMember(reset, name);
      if (std::holds_alternative<std::nullptr_t>(value.storage())) return false;
      const auto *member = std::get_if<double>(&value.storage());
      Require(member != nullptr && std::isfinite(*member) && *member >= 1.0 &&
                  std::floor(*member) == *member &&
                  *member <= static_cast<double>(kMaximumSafeInteger),
              code, std::string("reset.") + std::string(name),
              core::ProblemKind::out_of_range);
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
            code, "reset.scene_revision_id", core::ProblemKind::incomplete);
  }
  const bool has_error = error_value(RequiredMember(record, "error"));
  // A node attempt carries its error only when it failed or was interrupted
  // (a Stop or a preemption is no error), or its cause when it was not
  // started (OD-440).
  // A blend miss carries one exactly when an error caused it, a late trigger
  // answer when the device gave one.
  Require((run_event && (subject == "blend_not_possible" || subject == "motion_trigger_answered")) ||
          has_error == (node_attempt
                            ? outcome == "failed" || outcome == "interrupted" ||
                                  outcome == "not_started"
                        : run_event ? outcome == "failed"
                        : records_lost ? false
                            : outcome != "succeeded" && outcome != "accepted"),
          code, "error", core::ProblemKind::mismatch);
  // A failed node attempt is WARN, never ERROR: a failed condition node is
  // ordinary control flow, and ERROR would start a failure capture.
  // The command, output-write, run-event, lost-records and motion-trace
  // kinds are never ERROR either. A blend miss is WARN (OD-652): the motion
  // stopped exactly where the author asked for a blend.
  const auto severity =
      run_event && subject == "blend_not_possible" ? "WARN"
      : scalar_kind ? (std::set<std::string>{"refused", "failed", "unknown",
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
  Object added{{"clock_owner",
                CanonicalValue((attempt_end ? std::string("program_runner:") : std::string(now_owner)) +
                               application_start_id)}};
  if (error_reference) {
    Require(has_error, code, "error_reference", core::ProblemKind::mismatch);
    added.emplace_back("error_reference", CanonicalValue(std::move(*error_reference)));
  }
  auto payload = EncodePayload(record, std::move(added));
  if (payload.json.size() > kMaximumHistorianPayloadBytes) {
    link::ErrorDetailsSizeLimitT details;
    details.bytes = static_cast<std::uint32_t>(payload.json.size());
    details.maximum = static_cast<std::uint32_t>(kMaximumHistorianPayloadBytes);
    details.problem = std::make_unique<core::ValidationProblem>(
        core::ProblemError::Problem("record", core::ProblemKind::too_large));
    throw OperatorAlarmError(core::MakeError(code, std::move(details)));
  }

  return MakeHistorianEvent(
      component_action ? subject
      : program_reset || node_attempt || run_event
          ? std::string("manyforge.program_runner")
      : scene_change     ? std::string("manyforge.scene")
      : records_lost     ? std::string(subject.starts_with("program_runner")
                                           ? "manyforge.program_runner"
                                           : "manyforge.headless")
      : command_finished ? std::string(now_owner.starts_with("program_runner")
                                           ? "manyforge.program_runner"
                                           : "manyforge.headless")
                         : std::string("manyforge.io"),
      component_action ? "component_action_finished"
      : program_reset  ? "program_reset_finished"
      : node_attempt   ? "program_node_attempt_finished"
      : scene_change   ? "scene_change_finished"
      : run_event      ? subject
      : records_lost   ? "historian_records_lost"
                       : kind,
      severity,
      attempt_end ? attempt_end->first : now_ns,
      attempt_end ? attempt_end->second : now_utc_ns,
      std::move(payload.value), std::move(payload.json));
}

}  // namespace

HistorianEvent ActivityRecordEvent(CanonicalValue record,
                                   const std::string &application_start_id,
                                   const std::int64_t now_ns,
                                   const std::int64_t now_utc_ns,
                                   std::optional<std::string> error_reference) {
  return StampedActivityEvent(std::move(record), application_start_id, now_ns, now_utc_ns,
                              std::move(error_reference), "headless:");
}

namespace {

/// The candidates one scene-selection build may hold
/// (manyforge_behavior/scene_selection.py `_MAX_CANDIDATES`).
constexpr std::size_t kMaximumSelectionCandidates = 4096U;

/// `program_scene_selection_build.v1` (OD-642): the summary the model
/// receiver commits for each published `assistant.build_scene_selection`
/// build, exactly 15 members, whatever the assistant's audit policy. The
/// request text and the candidate ids are Program value texts (at most
/// kProgramValueBytes each, the ids together), so the record stays below
/// History's record ceiling for every legal build (worst case about 220 KB
/// with every byte escaped, about 48 KB without).
ProgramModelAttempt SceneSelectionBuildEvent(CanonicalValue record) {
  constexpr std::size_t kSceneSelectionBuildFieldCount = 15U;
  const std::string error_code = "headless_program_model_attempt_invalid";
  Require(record.is_object() &&
              record.as_object().size() == kSceneSelectionBuildFieldCount,
          error_code, "record", core::ProblemKind::unknown_member);
  const auto bounded = [&](const CanonicalValue &value, const std::string_view name,
                           const std::size_t maximum_bytes) {
    const auto *text = std::get_if<std::string>(&value.storage());
    Require(text != nullptr && !text->empty() && text->size() <= maximum_bytes,
            error_code, std::string(name), core::ProblemKind::invalid_value);
    return *text;
  };
  const auto text = [&](const std::string_view name,
                        const std::size_t maximum_bytes = 512U) {
    const auto value = bounded(RequiredMember(record, name), name, maximum_bytes);
    Require(content_identity::is_utf8_nfc(value), error_code, std::string(name),
            core::ProblemKind::invalid_value);
    return value;
  };
  const auto counter = [&](const CanonicalValue &value, const std::string_view name,
                           const std::uint64_t minimum = 0U) {
    const auto *number = std::get_if<double>(&value.storage());
    Require(number != nullptr && std::isfinite(*number) &&
                *number >= static_cast<double>(minimum) &&
                std::floor(*number) == *number &&
                *number <= static_cast<double>(kMaximumSafeInteger),
            error_code, std::string(name), core::ProblemKind::out_of_range);
    return static_cast<std::uint64_t>(*number);
  };
  Require(text("schema_version") == "manyforge.program_scene_selection_build.v1",
          error_code, "schema_version", core::ProblemKind::version_unsupported);
  Require(core::ParseApplicationStartId(text("application_start_id", 16U)).has_value(),
          error_code, "application_start_id", core::ProblemKind::invalid_identifier);
  const auto selection_build_id = text("selection_build_id");
  static_cast<void>(counter(RequiredMember(record, "program_run_id"), "program_run_id", 1U));
  text("node_instance_id");
  // The class 2 key's attempt field: 48 bits.
  Require(counter(RequiredMember(record, "node_attempt_id"), "node_attempt_id", 1U) <
              (std::uint64_t{1} << 48U),
          error_code, "node_attempt_id", core::ProblemKind::out_of_range);
  text("scene_context_id", link::catalog::kProgramValueBytes);
  // Program value texts: bounded as the engine bounds them, not NFC-checked.
  static_cast<void>(bounded(RequiredMember(record, "selection_request_text"),
                            "selection_request_text", link::catalog::kProgramValueBytes));
  const auto &candidates = RequiredMember(record, "candidate_object_ids");
  Require(candidates.is_array() && !candidates.as_array().empty() &&
              candidates.as_array().size() <= kMaximumSelectionCandidates,
          error_code, "candidate_object_ids", core::ProblemKind::too_large);
  std::size_t candidate_bytes = 0U;
  for (const auto &candidate : candidates.as_array())
    candidate_bytes += bounded(candidate, "candidate_object_ids", 512U).size();
  Require(candidate_bytes <= link::catalog::kProgramValueBytes, error_code,
          "candidate_object_ids", core::ProblemKind::too_large);
  Require(counter(RequiredMember(record, "candidate_count"), "candidate_count") ==
              candidates.as_array().size(),
          error_code, "candidate_count", core::ProblemKind::mismatch);
  text("scene_frame_id");
  const auto &revision = RequiredMember(record, "scene_revision");
  Require(revision.is_object() && revision.as_object().size() == 3U, error_code,
          "scene_revision", core::ProblemKind::unknown_member);
  Require(content_identity::is_sha256_digest(text("manifest_digest", 71U)), error_code,
          "manifest_digest", core::ProblemKind::invalid_identifier);
  static_cast<void>(bounded(RequiredMember(revision, "scene_id"), "scene_revision.scene_id",
                            link::catalog::kIdentityBytes));
  static_cast<void>(bounded(RequiredMember(revision, "content_hash"),
                            "scene_revision.content_hash", link::catalog::kIdentityBytes));
  static_cast<void>(counter(RequiredMember(revision, "revision_id"), "scene_revision.revision_id"));
  const auto occurred_at_ns = content_identity::parse_nonnegative_int64(
      RequiredMember(record, "occurred_at_ns"));
  const auto occurred_at_utc_ns = Int64Of(RequiredMember(record, "occurred_at_utc_ns"));
  Require(occurred_at_utc_ns.has_value(), error_code, "occurred_at_utc_ns",
          core::ProblemKind::invalid_value);
  const auto payload_json = content_identity::canonical_json(record);
  Require(payload_json.size() <= kMaximumHistorianPayloadBytes,
          error_code, "record", core::ProblemKind::too_large);
  return ProgramModelAttempt{
      MakeHistorianEvent("manyforge.program", "program_scene_selection_build", "INFO",
                         static_cast<std::int64_t>(occurred_at_ns), *occurred_at_utc_ns,
                         std::move(record), std::move(payload_json)),
      selection_build_id};
}

}  // namespace

ProgramModelAttempt ProgramModelAttemptEvent(CanonicalValue record) {
  // The model receiver's other record on the same path (OD-642).
  if (const auto *schema =
          record.is_object() ? record.find_object_member("schema_version") : nullptr;
      schema != nullptr && schema->is_string() &&
      schema->as_string() == "manyforge.program_scene_selection_build.v1")
    return SceneSelectionBuildEvent(std::move(record));
  constexpr std::size_t kProgramModelAttemptFieldCount = 31U;
  const std::string error_code = "headless_program_model_attempt_invalid";
  Require(record.is_object() &&
              record.as_object().size() == kProgramModelAttemptFieldCount,
          error_code, "record", core::ProblemKind::unknown_member);
  const auto text = [&](const std::string_view name,
                        const std::size_t maximum_bytes = 512U) {
    const auto value = RequiredString(record, name);
    Require(!value.empty() && value.size() <= maximum_bytes &&
                content_identity::is_utf8_nfc(value),
            error_code, std::string(name), core::ProblemKind::invalid_value);
    return value;
  };
  const auto optional_digest = [&](const std::string_view name) {
    const auto value = OptionalStringMember(record, name);
    Require(!value.has_value() || content_identity::is_sha256_digest(*value),
            error_code, std::string(name), core::ProblemKind::invalid_identifier);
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
            error_code, std::string(name), core::ProblemKind::out_of_range);
    return static_cast<std::uint64_t>(*value);
  };
  Require(text("schema_version") == "manyforge.program_model_attempt.v3",
          error_code, "schema_version", core::ProblemKind::version_unsupported);
  // ``A`` of the start that made the attempt, inside the record (1.15.12);
  // checked once at the HTTP route.
  Require(core::ParseApplicationStartId(text("application_start_id", 16U))
              .has_value(),
          error_code, "application_start_id", core::ProblemKind::invalid_identifier);
  const auto model_attempt_id = text("model_attempt_id");
  static_cast<void>(counter("program_run_id", 1U));
  text("node_instance_id");
  static_cast<void>(counter("node_attempt_id", 1U));
  const auto attempt_index = counter("external_attempt_index", 1U);
  Require(attempt_index <= 2U, error_code,
          "external_attempt_index", core::ProblemKind::out_of_range);
  Require(content_identity::is_sha256_digest(
              text("assistant_projection_digest", 71U)) &&
              content_identity::is_sha256_digest(
                  text("prompt_template_digest", 71U)) &&
              content_identity::is_sha256_digest(text("prompt_digest", 71U)),
          error_code, "assistant_projection_digest",
          core::ProblemKind::invalid_identifier);
  text("model_endpoint_alias");
  text("external_resource_alias");
  text("model_id");
  text("prompt_template_id");
  text("prompt_template_version");
  const auto &arguments = RequiredMember(record, "argument_digests");
  Require(arguments.is_object() && arguments.as_object().size() <= 256U,
          error_code, "argument_digests", core::ProblemKind::too_large);
  for (const auto &[name, digest_value] : arguments.as_object()) {
    const auto *digest = std::get_if<std::string>(&digest_value.storage());
    Require(!name.empty() && name.size() <= 512U &&
                content_identity::is_utf8_nfc(name) && digest != nullptr &&
                content_identity::is_sha256_digest(*digest),
            error_code, "argument_digests", core::ProblemKind::invalid_identifier);
  }
  optional_digest("attachment_digest");
  const auto &audit_policy = RequiredMember(record, "audit_policy");
  Require(audit_policy.is_object() && audit_policy.as_object().size() == 3U,
          error_code, "audit_policy", core::ProblemKind::unknown_member);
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
          error_code, "argument_values", core::ProblemKind::mismatch);
  const auto &prompt_text = RequiredMember(record, "prompt_text");
  const auto *retained_prompt =
      std::get_if<std::string>(&prompt_text.storage());
  Require((store_full_prompts && retained_prompt != nullptr &&
           !retained_prompt->empty()) ||
              (!store_full_prompts &&
               std::holds_alternative<std::nullptr_t>(prompt_text.storage())),
          error_code, "prompt_text", core::ProblemKind::mismatch);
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
          "outcome", core::ProblemKind::unsupported);
  const auto attempt_error = OptionalStringMember(record, "error_code");
  Require((outcome == "success") == !attempt_error.has_value() &&
              (!attempt_error.has_value() ||
               (!attempt_error->empty() && attempt_error->size() <= 256U &&
                content_identity::is_utf8_nfc(*attempt_error))),
          error_code, "error_code", core::ProblemKind::mismatch);
  // The failure's one typed error (v3, OD-516 (3.2), OD-520): null exactly
  // on success, its code `error_code`.
  const auto &attempt_error_value = RequiredMember(record, "error");
  Require((outcome == "success") == attempt_error_value.is_null(), error_code,
          "error", core::ProblemKind::mismatch);
  if (!attempt_error_value.is_null()) {
    // The record keeps the error whole (OD-547): its outside text is bounded
    // only by History's record ceiling (below), not by the wire's ExternalText
    // capacity. The error is checked against the schema with that text left
    // empty, and the text itself as NFC text.
    Require(attempt_error_value.is_object(), error_code, "error", core::ProblemKind::wrong_type);
    Object shape = attempt_error_value.as_object();
    for (auto &[name, member] : shape)
      if (name == "external_text" && member.is_object()) {
        Object external = member.as_object();
        for (auto &[field, value] : external)
          if (field == "text") {
            Require(value.is_string() && content_identity::is_utf8_nfc(value.as_string()), error_code,
                    "error.external_text.text", core::ProblemKind::invalid_value);
            value = CanonicalValue(std::string());
          }
        member = CanonicalValue(std::move(external));
      }
    std::optional<std::string> typed_code;
    try {
      typed_code = core::ErrorFromCanonicalValue(CanonicalValue(std::move(shape))).code;
    } catch (const std::exception &) {
      CoreFail(error_code, "error", core::ProblemKind::wrong_type);
    }
    Require(typed_code == *attempt_error, error_code, "error.code",
            core::ProblemKind::mismatch);
  }
  const auto *model_version = std::get_if<std::string>(
      &RequiredMember(record, "model_version").storage());
  const auto occurred_at_ns = content_identity::parse_nonnegative_int64(
      RequiredMember(record, "occurred_at_ns"));
  const auto occurred_at_utc_ns = Int64Of(RequiredMember(record, "occurred_at_utc_ns"));
  Require(occurred_at_utc_ns.has_value(), error_code, "occurred_at_utc_ns",
          core::ProblemKind::invalid_value);
  // OD-506 (77) S2, OD-501 (3): the failure's outside text has no bound of
  // its own beyond the one cut the producer makes; the record keeps it whole
  // up to History's record ceiling (below).
  Require(model_version != nullptr && model_version->size() <= 4096U &&
              content_identity::is_utf8_nfc(*model_version),
          error_code, "model_version", core::ProblemKind::invalid_value);
  const auto response_digest = optional_digest("response_digest");
  const auto output_digest = optional_digest("validated_output_digest");
  Require((outcome != "success" ||
           (response_digest.has_value() && output_digest.has_value())) &&
              (outcome == "success" || !output_digest.has_value()),
          error_code, "response_digest", core::ProblemKind::mismatch);
  const auto &response_value = RequiredMember(record, "response_value");
  const bool response_is_present =
      std::holds_alternative<std::string>(response_value.storage()) ||
      response_value.is_object();
  Require((!store_full_responses &&
           std::holds_alternative<std::nullptr_t>(response_value.storage())) ||
              (store_full_responses &&
               ((!response_digest.has_value() && !response_is_present) ||
                (response_digest.has_value() && response_is_present))),
          error_code, "response_value", core::ProblemKind::mismatch);
  const auto *latency =
      std::get_if<double>(&RequiredMember(record, "latency_ms").storage());
  Require(latency != nullptr && std::isfinite(*latency) && *latency >= 0.0 &&
              *latency <= 3600000.0,
          error_code, "latency_ms", core::ProblemKind::out_of_range);
  const auto &usage = RequiredMember(record, "usage");
  Require(std::holds_alternative<std::nullptr_t>(usage.storage()) ||
              usage.is_object(),
          error_code, "usage", core::ProblemKind::wrong_type);
  // M13: the record is the payload, encoded once.
  const auto payload_json = content_identity::canonical_json(record);
  Require(payload_json.size() <= kMaximumHistorianPayloadBytes,
          error_code, "record", core::ProblemKind::too_large);

  return ProgramModelAttempt{MakeHistorianEvent("manyforge.program", "program_model_attempt",
                                  outcome == "success" ? "INFO" : "WARN",
                                  static_cast<std::int64_t>(occurred_at_ns),
                                  *occurred_at_utc_ns, std::move(record), std::move(payload_json)),
                             model_attempt_id};
}

namespace {

// --- The record builders (were activity_history.py, program_run_history.py) --

constexpr std::size_t kMaximumEventFacts = 29U;
constexpr std::size_t kFactTextBytes = 1024U;
constexpr std::size_t kCallerTextBytes = 256U;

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

/// `error` as a 0.5.0 activity row carries it (OD-516 (3.2), (3.7)): the
/// typed error's own members, each only when set. LinkError uses an empty
/// producer for an engine-local error. A named producer stays (OD-547).
CanonicalValue Error(const CanonicalValue &error) {
  if (!error.is_object() || !Truthy(Get(error, "code"))) return CanonicalValue(nullptr);
  Object typed;
  for (const std::string_view name : {"code", "reason", "details", "cause", "external_text",
                                      "vendor_code", "producer", "reference"}) {
    const auto *member = Find(error, name);
    if (member == nullptr || member->is_null()) continue;
    if (name == "producer" && member->is_string() && member->as_string().empty()) continue;
    typed.emplace_back(name, *member);
  }
  return CanonicalValue(std::move(typed));
}

CanonicalValue Record(const std::string_view kind, std::string subject,
                      const std::string &outcome, CanonicalValue error) {
  return CanonicalValue(Object{
      {"action", CanonicalValue(nullptr)},
      {"components", CanonicalValue(Array{})},
      {"error", std::move(error)},
      {"kind", CanonicalValue(std::string(kind))},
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
  const auto text = value.is_string() ? value.as_string() : content_identity::canonical_json(value);
  return CanonicalValue(std::string(link::CutToCeiling(text, kFactTextBytes).text));
}

// The members a builder reads, in the order of its `k...Reads` names: from
// an entry's JSON by name, or from its typed table by the field indices
// resolved once (the schema's canonical writer per member, so the values are
// the JSON's: integers beyond 2^53 - 1 as text, enums by their JSON names).
// nullopt: the member is absent (left out of the JSON).
template <std::size_t N>
using Reads = std::array<std::optional<CanonicalValue>, N>;
template <std::size_t N>
using Names = std::array<std::string_view, N>;

/// A read member's value, null when absent.
CanonicalValue MemberOrNull(std::optional<CanonicalValue> &member) {
  return member ? std::move(*member) : CanonicalValue(nullptr);
}

template <std::size_t N>
Reads<N> JsonReads(const CanonicalValue &entry, const Names<N> &names) {
  Reads<N> out;
  for (std::size_t i = 0; i < N; ++i)
    if (const auto *member = Find(entry, names[i])) out[i] = *member;
  return out;
}

/// The fields of table `table` named `names` (once per builder: a static).
template <std::size_t N>
std::array<std::size_t, N> FieldsOf(const int table, const Names<N> &names) {
  std::array<std::size_t, N> out{};
  for (std::size_t i = 0; i < N; ++i) out[i] = link::schema_json::FieldIndex(table, names[i]);
  return out;
}

template <class T, std::size_t N>
Reads<N> TypedReads(const T &table, const int table_index, const std::array<std::size_t, N> &fields) {
  Reads<N> out;
  for (std::size_t i = 0; i < N; ++i)
    out[i] = link::schema_json::MemberToCanonicalValue(
        reinterpret_cast<const flatbuffers::Table *>(&table), table_index, fields[i]);
  return out;
}

/// NodeAttemptActivityRecord's reads: the record's members, then the
/// attempt's in their row order, the last seven only when present.
enum AttemptRead : std::size_t { kAttemptOutcome, kAttemptError, kAttemptNodeId, kAttemptFirst };
constexpr Names<22> kAttemptReads = {
    "outcome", "error", "node_id",
    "program_run_id", "node_instance_id", "node_attempt_id", "started_at_utc_ns",
    "finished_at_ns", "finished_at_utc_ns", "duration_ms", "scene_operation",
    "scene_resource_id", "caused_by", "ended_by", "assessment", "detail", "resolved_inputs",
    "blend_joined_into", "rejected_pose", "pick_evidence", "applied_model", "triggers"};
constexpr std::size_t kAttemptOptionalFirst = kAttemptReads.size() - 7U;

/// RunEventActivityRecord's reads besides `event`.
enum RunEventRead : std::size_t {
  kRunOutcome, kRunError, kRunFacts, kRunProgramRunId, kRunOccurredAtNs, kRunOccurredAtUtcNs
};
constexpr Names<6> kRunEventReads = {"outcome", "error", "facts", "program_run_id",
                                     "occurred_at_ns", "occurred_at_utc_ns"};

enum LossRead : std::size_t { kLossCount, kLossFirst, kLossLast };
constexpr Names<3> kLossReads = {"count", "first_lost_utc_ns", "last_lost_utc_ns"};

enum ResetRead : std::size_t { kResetOutcome, kResetError, kResetRequestKey, kResetSourceLabel };
constexpr Names<4> kResetReads = {"outcome", "error", "request_key", "source_label"};
constexpr Names<9> kResetFactReads = {
    "reload_initial_scene", "reset_robot_position", "reset_stored_values",
    "program_run_id", "program_revision", "applied_record_digest",
    "scene_revision_id", "scene_content_hash", "cause_code"};

/// P4CommandFinished: the record's members, then the command's facts, each only
/// when present.
enum CommandRead : std::size_t {
  kCommandName, kCommandOutcome, kCommandError, kCommandRequestKey, kCommandSourceLabel,
  kCommandFactFirst
};
constexpr Names<14> kCommandReads = {
    "command", "outcome", "error", "request_key", "source_label",
    "program_run_id", "node_instance_id", "key", "keys", "key_count", "reason",
    "failed_writes", "repeat_count", "duration_ms"};

/// `record` with its caller, when the engine named one.
CanonicalValue WithCaller(CanonicalValue record, const std::optional<CanonicalValue> &request_key,
                          const std::optional<CanonicalValue> &source_label) {
  Object caller;
  const auto add = [&caller](const std::string_view name, const std::optional<CanonicalValue> &value) {
    if (value && value->is_string() && !value->as_string().empty())
      caller.emplace_back(name, CanonicalValue(std::string(
                                    link::CutToCeiling(value->as_string(), kCallerTextBytes).text)));
  };
  add("request_key", request_key);
  add("source_label", source_label);
  if (caller.empty()) return record;
  return With(std::move(record), "caller", CanonicalValue(std::move(caller)));
}

CanonicalValue NodeAttemptRecord(Reads<kAttemptReads.size()> m) {
  const auto outcome = Str(MemberOrNull(m[kAttemptOutcome]));
  const auto typed = outcome == "failed" || outcome == "interrupted" || outcome == "not_started"
                         ? Error(MemberOrNull(m[kAttemptError]))
                         : CanonicalValue(nullptr);
  Object attempt;
  for (std::size_t i = kAttemptFirst; i < kAttemptOptionalFirst; ++i)
    attempt.emplace_back(kAttemptReads[i], MemberOrNull(m[i]));
  for (std::size_t i = kAttemptOptionalFirst; i < kAttemptReads.size(); ++i)
    if (m[i]) attempt.emplace_back(kAttemptReads[i], std::move(*m[i]));
  return With(Record("program_node_attempt", Str(MemberOrNull(m[kAttemptNodeId])), outcome, typed),
              "attempt", CanonicalValue(std::move(attempt)));
}

CanonicalValue RunEventRecord(std::optional<CanonicalValue> event_member, Reads<kRunEventReads.size()> m) {
  const auto event = Str(MemberOrNull(event_member));
  const auto outcome = Str(MemberOrNull(m[kRunOutcome]));
  // A failed run's error; a blend miss's or a trigger write's, when it has one.
  auto error = MemberOrNull(m[kRunError]);
  const auto typed = outcome == "failed" || ((event == "blend_not_possible" || event == "motion_trigger_answered") && !error.is_null())
                         ? Error(std::move(error))
                         : CanonicalValue(nullptr);
  const auto facts_value = MemberOrNull(m[kRunFacts]);
  const auto facts = facts_value.is_object() ? facts_value.as_object() : Object{};
  Object caller;
  Object kept;
  for (const auto &[name, value] : facts) {
    if ((name == "request_key" || name == "source_label") && value.is_string() &&
        !value.as_string().empty()) {
      caller.emplace_back(name, CanonicalValue(std::string(
                                    link::CutToCeiling(value.as_string(), kCallerTextBytes).text)));
      continue;
    }
    if (kept.size() < kMaximumEventFacts) kept.emplace_back(name, Scalar(value));
  }
  Object run_event = kept;
  run_event.emplace_back("program_run_id", MemberOrNull(m[kRunProgramRunId]));
  {
    const auto text = Str(MemberOrNull(m[kRunOccurredAtNs]));
    long long number = 0;
    const auto parsed = std::sscanf(text.c_str(), "%lld", &number) == 1;
    run_event.emplace_back("occurred_at_ns",
                           parsed && number <= 9007199254740991LL
                               ? CanonicalValue(static_cast<double>(number))
                               : CanonicalValue(text));
  }
  run_event.emplace_back("occurred_at_utc_ns", MemberOrNull(m[kRunOccurredAtUtcNs]));
  auto record = With(Record("program_run_event", event, outcome, typed),
                     "run_event", CanonicalValue(std::move(run_event)));
  if (!caller.empty()) record = With(std::move(record), "caller", CanonicalValue(std::move(caller)));
  return record;
}

CanonicalValue RecordsLostRecord(Reads<kLossReads.size()> m) {
  const auto count = MemberOrNull(m[kLossCount]);
  return With(Record("records_lost", std::string(kProgramHistoryPublisher), "lost",
                     CanonicalValue(nullptr)),
              "records_lost",
              CanonicalValue(Object{{"first_lost_utc_ns", MemberOrNull(m[kLossFirst])},
                                    {"last_lost_utc_ns", MemberOrNull(m[kLossLast])},
                                    {"lost_count", count}}));
}

CanonicalValue ProgramResetRecord(Reads<kResetReads.size()> m, Reads<kResetFactReads.size()> reset) {
  const auto outcome = Str(MemberOrNull(m[kResetOutcome]));
  const auto typed = Error(MemberOrNull(m[kResetError]));
  Object facts;
  for (std::size_t i = 0; i < kResetFactReads.size(); ++i)
    facts.emplace_back(kResetFactReads[i], MemberOrNull(reset[i]));
  return WithCaller(With(Record("program_reset", "program_reset", outcome, typed),
                         "reset", CanonicalValue(std::move(facts))),
                    m[kResetRequestKey], m[kResetSourceLabel]);
}

CanonicalValue CommandFinishedRecord(const link::P4CommandFinished &body) {
  static const int kTable = link::schema_json::TableIndex("P4CommandFinished");
  static const auto kFields = FieldsOf(kTable, kCommandReads);
  auto m = TypedReads(body, kTable, kFields);
  const auto outcome = Str(MemberOrNull(m[kCommandOutcome]));
  const auto typed = outcome == "succeeded" ? CanonicalValue(nullptr)
                                            : Error(MemberOrNull(m[kCommandError]));
  Object facts;
  for (std::size_t i = kCommandFactFirst; i < kCommandReads.size(); ++i)
    if (m[i]) facts.emplace_back(kCommandReads[i], std::move(*m[i]));
  return WithCaller(With(Record("command_finished", Str(MemberOrNull(m[kCommandName])), outcome, typed),
                         "command", CanonicalValue(std::move(facts))),
                    m[kCommandRequestKey], m[kCommandSourceLabel]);
}

}  // namespace

CanonicalValue NodeAttemptActivityRecord(const CanonicalValue &facts) {
  return NodeAttemptRecord(JsonReads(facts, kAttemptReads));
}

CanonicalValue NodeAttemptActivityRecord(const link::P4NodeAttempt &attempt) {
  static const int kTable = link::schema_json::TableIndex("P4NodeAttempt");
  static const auto kFields = FieldsOf(kTable, kAttemptReads);
  return NodeAttemptRecord(TypedReads(attempt, kTable, kFields));
}

CanonicalValue RunEventActivityRecord(const CanonicalValue &entry) {
  const auto *event = Find(entry, "event");
  return RunEventRecord(event != nullptr ? std::optional<CanonicalValue>(*event) : std::nullopt,
                        JsonReads(entry, kRunEventReads));
}

CanonicalValue RunEventActivityRecord(const link::P4RunEvent &entry) {
  static const int kTable = link::schema_json::TableIndex("P4RunEvent");
  static const auto kFields = FieldsOf(kTable, kRunEventReads);
  // `event`: the facts union's value name (the JSON's json_discriminator).
  auto event = CanonicalValue(std::string(link::schema_json::UnionValueJson(
      reinterpret_cast<const flatbuffers::Table *>(&entry), kTable, kFields[kRunFacts])));
  return RunEventRecord(std::move(event), TypedReads(entry, kTable, kFields));
}

CanonicalValue RecordsLostActivityRecord(const CanonicalValue &loss) {
  return RecordsLostRecord(JsonReads(loss, kLossReads));
}

CanonicalValue RecordsLostActivityRecord(const link::P4BatchLoss &loss) {
  static const int kTable = link::schema_json::TableIndex("P4BatchLoss");
  static const auto kFields = FieldsOf(kTable, kLossReads);
  return RecordsLostRecord(TypedReads(loss, kTable, kFields));
}

CanonicalValue ProgramResetActivityRecord(const CanonicalValue &body) {
  return ProgramResetRecord(JsonReads(body, kResetReads), JsonReads(Get(body, "reset"), kResetFactReads));
}

CanonicalValue ProgramResetActivityRecord(const link::P4ResetOutcomeRecord &body) {
  static const int kTable = link::schema_json::TableIndex("P4ResetOutcomeRecord");
  static const auto kFields = FieldsOf(kTable, kResetReads);
  static const int kFactsTable = link::schema_json::TableIndex("P4ResetFacts");
  static const auto kFactFields = FieldsOf(kFactsTable, kResetFactReads);
  // `reset` is required: the verified record holds it.
  return ProgramResetRecord(TypedReads(body, kTable, kFields),
                            TypedReads(*body.reset(), kFactsTable, kFactFields));
}

CanonicalValue ProgramModelAttemptReceipt(const ProgramModelAttempt &attempt,
                                          const IEventHistoryStore::AppendStatus status) {
  return CanonicalValue(Object{
      {"event_id", CanonicalValue(attempt.event.event_id)},
      {"record_id", CanonicalValue(attempt.record_id)},
      {"schema_version", CanonicalValue("manyforge.program_model_receiver_commit.v1")},
      {"status", CanonicalValue(status == IEventHistoryStore::AppendStatus::kStored
                                    ? "stored"
                                    : "duplicate")}});
}

std::vector<HistorianEvent> ProgramRecordEvents(
    const link::P4RecordFrame &frame, const std::string &application_start_id,
    const std::int64_t now_ns, const std::int64_t now_utc_ns,
    const std::function<void(const std::string &, const std::string &)> &failed) {
  std::vector<HistorianEvent> events;
  const auto attempt = [&](const CanonicalValue &activity) {
    try {
      // `now` is the Manager's read of the host's raw CLOCK_MONOTONIC, the
      // Runner's own clock: a record without its own time is stamped there.
      events.push_back(StampedActivityEvent(activity, application_start_id, now_ns, now_utc_ns,
                                            std::nullopt, "program_runner:"));
    } catch (const core::TypedError &error) {
      // The failure is its code; the typed problem is the caller's (C19).
      failed(error.code(), {});
    } catch (const std::exception &) {
      failed("activity_record_invalid", {});
    }
  };
  // The whole frame's values first, as the canonical writer refuses them
  // (OD-470 (be) 107): an enum or union value outside the schema anywhere in
  // the frame refuses it (SchemaJsonError) before any event is made. The
  // records then read only their own members from the typed tables.
  static const int kFrameTable = link::schema_json::TableIndex("P4RecordFrame");
  link::schema_json::CheckValues(reinterpret_cast<const flatbuffers::Table *>(&frame), kFrameTable);
  const auto kind = frame.record_type();
  if (kind == link::P4Record::node_attempt_batch) {
    const auto &batch = *frame.record_as_node_attempt_batch();
    for (const auto *entry : *batch.attempts()) {
      try {
        attempt(NodeAttemptActivityRecord(*entry));
      } catch (const std::exception &) {
        failed("activity_record_invalid", {});
      }
    }
    for (const auto *entry : *batch.run_events()) {
      try {
        attempt(RunEventActivityRecord(*entry));
      } catch (const std::exception &) {
        failed("activity_record_invalid", {});
      }
    }
    if (const auto *loss = batch.lost_since_last_batch()) attempt(RecordsLostActivityRecord(*loss));
    return events;
  }
  if (kind == link::P4Record::reset_outcome) {
    attempt(ProgramResetActivityRecord(*frame.record_as_reset_outcome()));
    return events;
  }
  if (kind == link::P4Record::command_finished) {
    attempt(CommandFinishedRecord(*frame.record_as_command_finished()));
    return events;
  }
  // Today's record JSON (its own `schema_version`, the union tag, included),
  // written from the typed record by the canonical writer (OD-470 (be) 107).
  static const auto kRecordField = link::schema_json::FieldIndex(kFrameTable, "record");
  const auto record = *link::schema_json::MemberToCanonicalValue(
      reinterpret_cast<const flatbuffers::Table *>(&frame), kFrameTable, kRecordField);
  try {
    // OD-455: the counts of instant nodes, a flight recorder; the run's
    // text sizes.
    events.push_back(kind == link::P4Record::node_counts      ? ProgramNodeCountsEvent(record)
                     : kind == link::P4Record::run_text_sizes ? ProgramRunTextSizesEvent(record)
                                                              : ProgramFlightRecorderEvent(record));
  } catch (const core::TypedError &error) {
    failed(error.code(), {});
  } catch (const std::exception &) {
    failed(kRecordInvalid, {});
  }
  return events;
}

} // namespace manyforge::headless
