#include "manyforge_headless/event_historian.hpp"

#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <exception>
#include <initializer_list>
#include <iostream>
#include <cstdint>
#include <limits>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/utc_time_text.hpp>
#include <manyforge_private_stream/history_record.hpp>

namespace manyforge::headless {

std::optional<std::int64_t> HistorianRecordedUtcNs(std::string_view wall) noexcept {
  return core::UtcNsFromIsoText(wall);
}

namespace {

using content_identity::CanonicalValue;

constexpr std::uint64_t kMaximumSafeInteger = 9007199254740991ULL;
constexpr std::string_view kHistorianEventV1 = "manyforge.historian_event.v1";
constexpr std::size_t kMaximumIdentityBytes = 1024U;
constexpr std::size_t kMaximumHistorianQueueCapacity = 65536U;
constexpr std::size_t kMaximumSummaryTraversalNodes = 2048U;
constexpr std::size_t kMaximumSummaryTraversalDepth = 12U;

/// A refused History condition: `code` with the typed problem naming where
/// and what (OD-516 (3.1)).
[[noreturn]] void HistorianFail(
    const std::string &code, const std::string &path,
    const core::ProblemKind kind = core::ProblemKind::mismatch) {
  throw EventHistorianError(core::ProblemError(path, kind).AsError(code));
}

void Require(const bool condition, const std::string &code,
             const std::string &path,
             const core::ProblemKind kind = core::ProblemKind::mismatch) {
  if (!condition) {
    HistorianFail(code, path, kind);
  }
}

void ValidateText(const std::string &value, const std::string_view label,
                  const std::size_t maximum_bytes) {
  Require(!value.empty() && value.size() <= maximum_bytes &&
              content_identity::is_utf8_nfc(value),
          "historian_event_invalid", std::string(label),
          core::ProblemKind::invalid_value);
}

void ValidateSafeInteger(const std::uint64_t value,
                         const std::string_view label) {
  Require(value <= kMaximumSafeInteger, "historian_value_invalid",
          std::string(label), core::ProblemKind::out_of_range);
}

void ValidateSafeInteger(const std::int64_t value,
                         const std::string_view label) {
  Require(value >= 0 &&
              static_cast<std::uint64_t>(value) <= kMaximumSafeInteger,
          "historian_value_invalid", std::string(label),
          core::ProblemKind::out_of_range);
}

CanonicalValue Number(const std::uint64_t value, const std::string_view label) {
  ValidateSafeInteger(value, label);
  return CanonicalValue(static_cast<double>(value));
}

CanonicalValue Number(const std::int64_t value, const std::string_view label) {
  ValidateSafeInteger(value, label);
  return CanonicalValue(static_cast<double>(value));
}

CanonicalValue OptionalNumber(const std::optional<std::uint64_t> value,
                              const std::string_view label) {
  return value.has_value() ? Number(*value, label) : CanonicalValue(nullptr);
}

CanonicalValue OptionalString(const std::optional<std::string> &value) {
  return value.has_value() ? CanonicalValue(*value) : CanonicalValue(nullptr);
}

/// An optional int64 as decimal text (the event, summary and export values'
/// form of nanoseconds), or null.
CanonicalValue OptionalDecimal(const std::optional<std::int64_t> value) {
  return value.has_value() ? CanonicalValue(std::to_string(*value)) : CanonicalValue(nullptr);
}

CanonicalValue PersistedNanoseconds(const std::int64_t value) {
  return static_cast<std::uint64_t>(value) <= kMaximumSafeInteger
             ? Number(value, "occurred_at_ns")
             : CanonicalValue(std::to_string(value));
}

void ValidateEvent(const HistorianEvent &event) {
  ValidateText(event.event_id, "event_id", kMaximumIdentityBytes);
  ValidateText(event.component, "component", kMaximumIdentityBytes);
  ValidateText(event.event_type, "event_type", kMaximumIdentityBytes);
  Require(event.severity == "DEBUG" || event.severity == "INFO" ||
              event.severity == "WARN" || event.severity == "ERROR" ||
              event.severity == "CRITICAL",
          "historian_event_invalid", "event.severity",
          core::ProblemKind::unsupported);
  Require(event.occurred_at_ns >= 0, "historian_value_invalid",
          "event.occurred_at_ns", core::ProblemKind::out_of_range);
  Require(!event.occurred_at_utc_ns || *event.occurred_at_utc_ns >= 0, "historian_value_invalid",
          "event.occurred_at_utc_ns", core::ProblemKind::out_of_range);
  // M13: the bytes encoded when the event was made (never empty: canonical
  // JSON of any value has at least one byte).
  Require(!event.payload_json.empty() &&
              event.payload_json.size() <= kMaximumHistorianPayloadBytes,
          "historian_event_invalid", "event.payload_json",
          core::ProblemKind::too_large);
}

std::string Json(const CanonicalValue &value) {
  return content_identity::canonical_json(value);
}

/// RFC 8785 canonical JSON of an object whose members are given in canonical
/// order (their names plain ASCII, sorted) with values that are already
/// canonical JSON: an envelope written around an encoded payload without
/// encoding it again.
std::string ObjectJson(
    const std::initializer_list<std::pair<std::string_view, std::string_view>> members) {
  std::size_t size = 2U;
  for (const auto &[name, value] : members) size += name.size() + value.size() + 4U;
  std::string text;
  text.reserve(size);
  text += '{';
  for (const auto &[name, value] : members) {
    if (text.size() > 1U) text += ',';
    text += '"';
    text += name;
    text += "\":";
    text += value;
  }
  text += '}';
  return text;
}

/// The generic event identity's canonical JSON: {component, event_type,
/// occurred_at_ns, occurred_at_utc_ns, payload, severity}.
// A model attempt's identity names its application start too: run numbers
// and node-attempt counters restart in every start, the historian outlives
// starts. A scene-selection build summary (OD-642) is keyed the same way by
// its `selection_build_id`.
std::optional<CanonicalValue>
DedicatedEventIdentity(const std::string &component,
                       const std::string &event_type,
                       const CanonicalValue &payload) {
  if (component != "manyforge.program" ||
      (event_type != "program_model_attempt" &&
       event_type != "program_scene_selection_build")) {
    return std::nullopt;
  }
  const char *const record_id = event_type == "program_model_attempt"
                                    ? "model_attempt_id"
                                    : "selection_build_id";
  Require(payload.is_object(), "historian_event_invalid", "payload",
          core::ProblemKind::wrong_type);
  const auto member = [&](const char *name) {
    const auto *value = payload.find_object_member(name);
    const auto *text =
        value == nullptr ? nullptr : std::get_if<std::string>(&value->storage());
    Require(text != nullptr, "historian_event_invalid",
            std::string("payload.") + name, core::ProblemKind::missing);
    ValidateText(*text, name, kMaximumIdentityBytes);
    return CanonicalValue(*text);
  };
  return CanonicalValue(CanonicalValue::Object{
      {"application_start_id", member("application_start_id")},
      {record_id, member(record_id)},
  });
}

void Advance(std::uint64_t &value) noexcept {
  if (value < kMaximumSafeInteger) {
    ++value;
  }
}

const std::string *StringMember(const CanonicalValue &value,
                                const std::string_view name) {
  if (!value.is_object()) {
    return nullptr;
  }
  const auto *member = value.find_object_member(name);
  return member == nullptr ? nullptr
                           : std::get_if<std::string>(&member->storage());
}

struct SummaryIdentities final {
  std::optional<std::string> program_run_id;
  std::optional<std::string> operation_id;
  std::optional<std::string> condition_id;
};

SummaryIdentities SummaryIdentityValues(const CanonicalValue &payload) {
  SummaryIdentities result;
  std::set<std::string> run, operation, condition;
  const auto* schema = StringMember(payload, "schema_version");
  const bool producer_identities_only =
      schema != nullptr &&
      std::ranges::find(kProgramRecordTopLevelIdentitySchemaVersions, *schema) !=
          kProgramRecordTopLevelIdentitySchemaVersions.end();
  const auto *attempt = payload.is_object() ? payload.find_object_member("attempt") : nullptr;
  std::size_t visited = 0U;
  bool complete = true;
  const auto visit = [&](auto &&self, const CanonicalValue &current, std::size_t depth) -> void {
    if (++visited > kMaximumSummaryTraversalNodes || depth > kMaximumSummaryTraversalDepth) {
      complete = false;
      return;
    }
    if (current.is_object()) {
      for (const auto &[name, child] : current.as_object()) {
        auto *target = name == "program_run_id" ? &run : name == "operation_id" ? &operation :
            name == "condition_id" || name == "operator_alarm_condition_id" ? &condition : nullptr;
        if (target != nullptr && target->size() < 2) {
          // Run and operation numbers are integers (contract 1.5); the
          // summary names them by their decimal text.
          const auto *text = std::get_if<std::string>(&child.storage());
          const auto *number = std::get_if<double>(&child.storage());
          if (text != nullptr && !text->empty()) {
            target->insert(*text);
          } else if (number != nullptr && name != "condition_id" &&
                     name != "operator_alarm_condition_id" && *number >= 1.0 &&
                     *number <= 9007199254740991.0 &&
                     std::trunc(*number) == *number) {
            target->insert(std::to_string(static_cast<std::uint64_t>(*number)));
          }
        }
        // Blackboard/override values are user data, never producer attribution;
        // a flight recorder's attempts and a count record's nodes stay in
        // the payload. Match the correlation index (top-level only).
        if (!producer_identities_only && (&current != attempt || name != "resolved_inputs"))
          self(self, child, depth + 1);
        if (!complete) return;
      }
    } else if (current.is_array()) {
      for (const auto &child : current.as_array()) {
        self(self, child, depth + 1);
        if (!complete) return;
      }
    }
  };
  visit(visit, payload, 0);
  const auto unique = [&](const std::set<std::string> &values) -> std::optional<std::string> {
    // A list never labels an ambiguous or clipped identity as exact. All
    // applicable keys remain indexed and available through detail/export.
    return complete && values.size() == 1 && values.begin()->size() <= 1024
        ? std::optional(*values.begin()) : std::nullopt;
  };
  result.program_run_id = unique(run);
  result.operation_id = unique(operation);
  result.condition_id = unique(condition);
  return result;
}

/// Where a record keeps its one typed error (C19, OD-547): `kind` is the
/// record's event type, else its payload's schema version, else its alarm
/// definition; `path` names members from the payload (none: the payload
/// itself), and an array on the way stands for its first element (an
/// operation's error is its first participant's terminal error, as the
/// operation table names it). A kind not listed keeps no single error.
struct SummaryErrorLocation final {
  std::string_view kind;
  std::array<std::string_view, 4U> path;
};

constexpr std::array kSummaryErrorLocations{
    // The refusing writer's record: the refusal's error whole.
    SummaryErrorLocation{"engine_request_refused", {"error"}},
    SummaryErrorLocation{"manager_command_refused", {"error"}},
    SummaryErrorLocation{"apply_terminal_failure", {"error"}},
    SummaryErrorLocation{"carrier_stop_not_accepted", {"error"}},
    SummaryErrorLocation{"application_start_failed", {"error"}},
    SummaryErrorLocation{"application_end_cause", {"error"}},
    SummaryErrorLocation{"application_stop_incomplete", {"error"}},
    SummaryErrorLocation{"apply_settlement_deferred", {"error"}},
    SummaryErrorLocation{"scene_adoption_not_ended", {"error"}},
    SummaryErrorLocation{"scene_admission_closed", {"error"}},
    SummaryErrorLocation{"manager_reconcile_failed", {"error"}},
    SummaryErrorLocation{"carried_object_lost_not_cleared", {"error"}},
    SummaryErrorLocation{"execution_event_stream_failed", {"error"}},
    SummaryErrorLocation{"execution_target_observation_unavailable", {"error"}},
    // A window's edge rejections of one source (C25): its first rejection.
    SummaryErrorLocation{"requests_rejected", {"first_rejection"}},
    // The refused alarm update's code, kept without a reason.
    SummaryErrorLocation{"alarm_condition_rejected", {}},
    SummaryErrorLocation{"program_model_attempt", {"error"}},
    SummaryErrorLocation{"interrupt_rule_state_changed", {"journal_payload", "unavailable_reason"}},
    SummaryErrorLocation{"io_anomaly_recorded", {"journal_payload", "error"}},
    SummaryErrorLocation{"manyforge.apply_record.v1", {"error"}},
    SummaryErrorLocation{"data_exchange_finished", {"journal_payload", "error"}},
    SummaryErrorLocation{"manyforge.activity_event.v5", {"error"}},
    SummaryErrorLocation{"manyforge.activity_event.v4", {"error"}},
    SummaryErrorLocation{"manyforge.operation_history_event.v3",
                         {"journal_payload", "operation_state", "participants", "terminal_error"}},
    SummaryErrorLocation{"manyforge.operation_history_event.v2",
                         {"journal_payload", "operation_state", "participants", "terminal_error"}},
    SummaryErrorLocation{"manyforge.motion.execution_fault", {"details", "terminal_error"}},
    SummaryErrorLocation{"manyforge.program.operation_failure", {"details", "failure"}},
    SummaryErrorLocation{"manyforge.runtime.previous_session_unclean", {"details", "failure"}},
    SummaryErrorLocation{"manyforge.runtime.program_runner_loss", {"details", "cause"}},
    SummaryErrorLocation{"manyforge.runtime.operation_journal_write_fault", {"details", "error"}},
    SummaryErrorLocation{"manyforge.runtime.disk_cannot_keep_records", {"details", "failure"}},
    SummaryErrorLocation{"manyforge.runtime.component_fault", {"details", "failure"}},
    SummaryErrorLocation{"manyforge.runtime.component_estop", {"details"}},
    SummaryErrorLocation{"manyforge.runtime.program_engine_silent", {"details", "failure"}},
    SummaryErrorLocation{"manyforge.runtime.manager_descriptors_exhausted", {"details", "failure"}},
};

/// The event types whose payload keeps its event token (a catalog row of kind
/// `event`, OD-561) in its own `code` member: the summary's `code` for a record
/// that is no error. An older stored row keeps no `code` and gets none.
constexpr std::array<std::string_view, 5U> kSummaryEventTypes{
    "clock_anchor", "historian_records_lost", "program_node_counts", "program_flight_recorder",
    "program_run_text_sizes"};

/// A completed Stop: the error of the first stage that was not carried out, of
/// any covered participant, else the loss of the collision checks during it;
/// null when neither happened.
const CanonicalValue *StopStageError(const CanonicalValue &payload) {
  const auto member = [](const CanonicalValue *value, const std::string_view name) {
    return value != nullptr && value->is_object() ? value->find_object_member(name) : nullptr;
  };
  const auto *covered = member(member(&payload, "journal_payload"), "covered");
  if (covered == nullptr || !covered->is_array()) return nullptr;
  const CanonicalValue *monitoring_lost = nullptr;
  for (const auto &entry : covered->as_array()) {
    const auto *deviation = member(&entry, "deviation");
    if (monitoring_lost == nullptr) monitoring_lost = member(deviation, "monitoring_lost");
    const auto *failed = member(deviation, "failed_stages");
    if (failed == nullptr || !failed->is_array() || failed->as_array().empty()) continue;
    const auto *error = member(&failed->as_array().front(), "error");
    if (error != nullptr && StringMember(*error, "code") != nullptr) return error;
  }
  return monitoring_lost != nullptr && StringMember(*monitoring_lost, "code") != nullptr
             ? monitoring_lost
             : nullptr;
}

/// The record's one typed error: its code and, when it has one, its reason
/// token; null when the record keeps none.
const CanonicalValue *SummaryError(const HistorianEvent &event) {
  if (event.event_type == "stop_event_completed") return StopStageError(event.payload);
  const auto location = [](const std::string_view kind) -> const SummaryErrorLocation * {
    const auto found = std::ranges::find(kSummaryErrorLocations, kind, &SummaryErrorLocation::kind);
    return found == kSummaryErrorLocations.end() ? nullptr : &*found;
  };
  const auto *found = location(event.event_type);
  for (const auto name : {"schema_version", "definition_id"}) {
    if (const auto *kind = StringMember(event.payload, name); found == nullptr && kind != nullptr)
      found = location(*kind);
  }
  if (found == nullptr) return nullptr;
  const CanonicalValue *value = &event.payload;
  for (const auto name : found->path) {
    if (name.empty()) break;
    value = value->is_object() ? value->find_object_member(name) : nullptr;
    if (value != nullptr && value->is_array())
      value = value->as_array().empty() ? nullptr : &value->as_array().front();
    if (value == nullptr) return nullptr;
  }
  return StringMember(*value, "code") == nullptr ? nullptr : value;
}

} // namespace


EventHistorianError::EventHistorianError(core::ErrorDTO error)
    : manyforge::core::TypedError(std::move(error)) {}

const std::string &EventHistorianError::code() const noexcept {
  return manyforge::core::TypedError::code();
}

namespace {

/// `payload_json`: the payload's canonical JSON when the caller holds it,
/// else encoded here, once, where the identity first needs it.
HistorianEvent MakeEvent(std::string component, std::string event_type, std::string severity,
                         const std::int64_t occurred_at_ns, const std::optional<std::int64_t> occurred_at_utc_ns,
                         CanonicalValue payload, std::optional<std::string> encoded) {
  ValidateText(component, "component", kMaximumIdentityBytes);
  ValidateText(event_type, "event_type", kMaximumIdentityBytes);
  const auto dedicated_identity =
      DedicatedEventIdentity(component, event_type, payload);
  const bool session_report = component == "manyforge.workbench" &&
                              event_type == "previous_session_report";
  const auto *session_id = session_report
      ? payload.find_object_member("session_id") : nullptr;
  Require(!session_report || (session_id != nullptr &&
              std::holds_alternative<std::string>(session_id->storage())),
          "historian_event_invalid", "payload.session_id",
          core::ProblemKind::missing);
  auto payload_json = encoded ? std::move(*encoded) : content_identity::canonical_json(payload);
  // The generic rule is the writers' shared one (history_record.hpp: the
  // execution host mints its records' ids by it too, OD-506 (77) S1).
  std::string event_id;
  if (session_report || dedicated_identity.has_value()) {
    const auto digest = content_identity::framed_sha256_of_canonical_json(
        session_report ? "manyforge-workbench-previous-session-report-event"
                       : "manyforge-program-model-attempt-event",
        "v1",
        session_report ? Json(CanonicalValue(CanonicalValue::Object{{"session_id", *session_id}}))
                       : Json(*dedicated_identity));
    event_id = "event-" + digest.substr(7U, 32U);
  } else {
    event_id = private_stream::history::HistoryEventId(component, event_type, severity, occurred_at_ns,
                                                       occurred_at_utc_ns, payload_json);
  }
  HistorianEvent event{
      std::move(event_id),
      std::move(component),
      std::move(event_type),
      std::move(severity),
      occurred_at_ns,
      occurred_at_utc_ns,
      std::move(payload),
      std::move(payload_json),
  };
  ValidateEvent(event);
  return event;
}

}  // namespace

HistorianEvent MakeHistorianEvent(std::string component, std::string event_type,
                                  std::string severity,
                                  const std::int64_t occurred_at_ns,
                                  const std::optional<std::int64_t> occurred_at_utc_ns,
                                  CanonicalValue payload) {
  return MakeEvent(std::move(component), std::move(event_type), std::move(severity),
                   occurred_at_ns, occurred_at_utc_ns, std::move(payload), std::nullopt);
}

HistorianEvent MakeHistorianEvent(std::string component, std::string event_type,
                                  std::string severity,
                                  const std::int64_t occurred_at_ns,
                                  const std::optional<std::int64_t> occurred_at_utc_ns,
                                  CanonicalValue payload, std::string payload_json) {
  return MakeEvent(std::move(component), std::move(event_type), std::move(severity),
                   occurred_at_ns, occurred_at_utc_ns, std::move(payload),
                   std::move(payload_json));
}

HistorianEvent
MakeAlarmLifecycleHistorianEvent(const AlarmLifecycleFact &fact) {
  auto payload = AlarmLifecycleFactValue(fact).as_object();
  payload.emplace_back("clock_owner",
                       CanonicalValue("headless:" + fact.application_start_id));
  return MakeHistorianEvent("manyforge.alarm", fact.event_type, "INFO",
                            fact.occurred_at_ns, fact.occurred_at_utc_ns,
                            CanonicalValue(std::move(payload)));
}

CanonicalValue HistorianEventValue(const HistorianEvent &event) {
  ValidateEvent(event);
  return CanonicalValue(CanonicalValue::Object{
      {"component", CanonicalValue(event.component)},
      {"event_id", CanonicalValue(event.event_id)},
      {"event_type", CanonicalValue(event.event_type)},
      {"occurred_at_ns", CanonicalValue(std::to_string(event.occurred_at_ns))},
      {"occurred_at_utc_ns", OptionalDecimal(event.occurred_at_utc_ns)},
      {"payload", event.payload},
      {"schema_version",
       CanonicalValue(std::string(kHistorianEventSchemaVersion))},
      {"severity", CanonicalValue(event.severity)},
  });
}

std::string HistorianPersistenceJson(const HistorianEvent &event) {
  ValidateEvent(event);
  const bool legacy =
      static_cast<std::uint64_t>(event.occurred_at_ns) <= kMaximumSafeInteger;
  return ObjectJson({
      {"component", Json(CanonicalValue(event.component))},
      {"event_id", Json(CanonicalValue(event.event_id))},
      {"event_type", Json(CanonicalValue(event.event_type))},
      {"occurred_at_ns", Json(PersistedNanoseconds(event.occurred_at_ns))},
      {"occurred_at_utc_ns", Json(event.occurred_at_utc_ns
                                      ? content_identity::nonnegative_int64_value(*event.occurred_at_utc_ns)
                                      : CanonicalValue(nullptr))},
      {"payload", event.payload_json},
      {"schema_version",
       Json(CanonicalValue(std::string(legacy ? kHistorianEventV1
                                              : kHistorianEventSchemaVersion)))},
      {"severity", Json(CanonicalValue(event.severity))},
  });
}

bool IsHistorianStopRecord(const HistorianEvent &event) noexcept {
  return event.event_type == "stop_event_accepted" ||
         event.event_type == "stop_event_completed";
}

static CanonicalValue PageGapValue(const HistorianPage &page) {
  return page.gap == HistorianPageGap::kHistoryCursorExpired
      ? CanonicalValue("history_cursor_expired") : CanonicalValue(nullptr);
}

CanonicalValue HistorianPageValue(const HistorianPage &page) {
  CanonicalValue::Array events;
  events.reserve(page.events.size());
  for (const auto &stored : page.events) {
    events.emplace_back(CanonicalValue(CanonicalValue::Object{
        {"application_start_id", CanonicalValue(stored.application_start_id)},
        {"event", HistorianEventValue(stored.event)},
        {"sequence", Number(stored.sequence, "sequence")},
    }));
  }
  return CanonicalValue(CanonicalValue::Object{
      {"events", CanonicalValue(std::move(events))},
      {"gap", PageGapValue(page)},
      {"oldest_kept_sequence", OptionalNumber(page.oldest_kept_sequence, "oldest_kept_sequence")},
      {"next_after_sequence", OptionalNumber(page.next_after_sequence, "next_after_sequence")},
      {"next_before_sequence",
       OptionalNumber(page.next_before_sequence, "next_before_sequence")},
      {"schema_version",
       CanonicalValue(std::string(kHistorianPageSchemaVersion))},
      {"truncated", CanonicalValue(page.truncated)},
  });
}

CanonicalValue HistorianSummaryEventValue(const HistorianEvent& event,
                                          std::optional<std::int64_t> occurred_at_utc_ns,
                                          const std::optional<std::string>& clock_owner,
                                          bool wall_clock_regressed) {
  const auto identities = SummaryIdentityValues(event.payload);
  CanonicalValue::Object summary{
      {"component", CanonicalValue(event.component)},
      {"condition_id", OptionalString(identities.condition_id)},
      {"condition_severity", CanonicalValue(HistorianConditionSeverity(event))},
      {"clock_owner", OptionalString(clock_owner)},
      {"event_id", CanonicalValue(event.event_id)},
      {"event_type", CanonicalValue(event.event_type)},
      {"occurred_at_ns", CanonicalValue(std::to_string(event.occurred_at_ns))},
      {"occurred_at_utc_ns", OptionalDecimal(occurred_at_utc_ns)},
      {"wall_clock_regressed", CanonicalValue(wall_clock_regressed)},
      {"operation_id", OptionalString(identities.operation_id)},
      {"program_run_id", OptionalString(identities.program_run_id)},
      {"schema_version", CanonicalValue(std::string(kHistorianEventSummarySchemaVersion))},
      {"severity", CanonicalValue(event.severity)},
  };
  // The row's catalog text (C19, OD-547, OD-561): the record's one typed
  // error, its code and reason, or else its event token as `code` alone (an
  // event has no reason); both absent when the record keeps neither (C20).
  if (const auto *error = SummaryError(event)) {
    summary.emplace_back("code", CanonicalValue(*StringMember(*error, "code")));
    if (const auto *reason = StringMember(*error, "reason"))
      summary.emplace_back("reason", CanonicalValue(*reason));
  } else if (std::ranges::find(kSummaryEventTypes, event.event_type) != kSummaryEventTypes.end()) {
    if (const auto *code = StringMember(event.payload, "code"))
      summary.emplace_back("code", CanonicalValue(*code));
  }
  if (event.event_type == "program_node_attempt_finished") {
    const auto *subject = StringMember(event.payload, "subject");
    const auto *outcome = StringMember(event.payload, "outcome");
    if (subject && outcome) {
      summary.emplace_back("subject", CanonicalValue(*subject));
      summary.emplace_back("outcome", CanonicalValue(*outcome));
    }
  }
  return CanonicalValue(std::move(summary));
}

CanonicalValue HistorianSummaryPageValue(const HistorianPage &page) {
  CanonicalValue::Array events;
  events.reserve(page.events.size());
  for (const auto &stored : page.events) {
    ValidateEvent(stored.event);
    events.emplace_back(CanonicalValue(CanonicalValue::Object{
        {"application_start_id", CanonicalValue(stored.application_start_id)},
        {"event", HistorianSummaryEventValue(stored.event, stored.event.occurred_at_utc_ns,
                                             stored.clock_owner, stored.wall_clock_regressed)},
        {"sequence", Number(stored.sequence, "sequence")},
    }));
  }
  return HistorianSummaryEnvelopeValue(std::move(events), page);
}

CanonicalValue HistorianSummaryEnvelopeValue(CanonicalValue::Array events,
                                             const HistorianPage& page) {
  return CanonicalValue(CanonicalValue::Object{
      {"events", CanonicalValue(std::move(events))},
      {"gap", PageGapValue(page)},
      {"oldest_kept_sequence", OptionalNumber(page.oldest_kept_sequence, "oldest_kept_sequence")},
      {"next_after_sequence", OptionalNumber(page.next_after_sequence, "next_after_sequence")},
      {"next_before_sequence",
       OptionalNumber(page.next_before_sequence, "next_before_sequence")},
      {"schema_version",
       CanonicalValue(std::string(kHistorianSummaryPageSchemaVersion))},
      {"retention", page.retention},
      {"truncated", CanonicalValue(page.truncated)},
  });
}

std::string HistorianConditionSeverity(const HistorianEvent &event) {
  const auto *schema = StringMember(event.payload, "schema_version");
  const auto *original = StringMember(event.payload, "original_severity");
  if (schema != nullptr && *schema == "manyforge.client_incident_event.v2" && original != nullptr &&
      (*original == "WARN" || *original == "ERROR" || *original == "CRITICAL")) return *original;
  return event.severity;
}

CanonicalValue HistorianExportPageValue(const HistorianPage &page) {
  // Full diagnostic reads remain paged and byte bounded; they never make the
  // control WebSocket carry event payloads or turn export into an archive.
  CanonicalValue::Array events;
  // Reserve the complete fixed envelope, retained-coverage metadata and the
  // HTTP adapter's exact time-window fields, not just event bodies.
  std::size_t bytes = content_identity::canonical_json(page.retention).size() + 512U;
  std::optional<std::uint64_t> last;
  for (const auto &stored : page.events) {
    CanonicalValue value(CanonicalValue::Object{
        {"sequence", Number(stored.sequence, "sequence")},
        {"application_start_id", CanonicalValue(stored.application_start_id)},
        {"chain_previous", CanonicalValue(stored.chain_previous)},
        {"chain_digest", CanonicalValue(stored.chain_digest)},
        {"event", HistorianEventValue(stored.event)},
        {"persistence_digest", CanonicalValue(content_identity::sha256_digest(
            HistorianPersistenceJson(stored.event)))},
        {"clock_owner", OptionalString(stored.clock_owner)},
        {"occurred_at_utc_ns", OptionalDecimal(stored.event.occurred_at_utc_ns)},
        {"wall_clock_regressed", CanonicalValue(stored.wall_clock_regressed)},
        {"condition_severity", CanonicalValue(HistorianConditionSeverity(stored.event))},
    });
    const auto size = content_identity::canonical_json(value).size();
    if (!events.empty() && (events.size() == 32U || bytes + size + 1U > 1024U * 1024U)) break;
    bytes += size + 1U;
    last = stored.sequence;
    events.push_back(std::move(value));
  }
  // The export's own row and byte bound cuts the page at its last row; else
  // the page's cursor stands (the store's scan window may end it short).
  const bool cut = events.size() < page.events.size();
  const bool truncated = page.truncated || cut;
  // A cut page necessarily contains at least two source rows. Their order
  // identifies which exclusive cursor continues from the last exported row.
  const bool cut_ascending = cut && page.events.front().sequence < page.events.back().sequence;
  CanonicalValue::Object envelope{
      {"schema_version", CanonicalValue("manyforge.historian_export_page.v1")},
      {"events", CanonicalValue(std::move(events))},
      {"truncated", CanonicalValue(truncated)},
      {"gap", PageGapValue(page)},
      {"oldest_kept_sequence", OptionalNumber(page.oldest_kept_sequence, "oldest_kept_sequence")},
      {"next_after_sequence", OptionalNumber(cut_ascending ? last : page.next_after_sequence, "next_after_sequence")},
      {"next_before_sequence", OptionalNumber(cut && !cut_ascending ? last : page.next_before_sequence,
                                                "next_before_sequence")},
      {"retention", page.retention},
  };
  // A capture export states its range, contents and known limits with the
  // records it pages; it is retained context, not a complete state dump.
  if (!page.capture.is_null()) envelope.emplace_back("capture", page.capture);
  return CanonicalValue(std::move(envelope));
}

CanonicalValue HistorianDetailValue(const HistorianStoredEvent &stored) {
  ValidateSafeInteger(stored.sequence, "sequence");
  ValidateEvent(stored.event);
  const auto section = [](const bool available, std::string reason,
                          CanonicalValue value) {
    return CanonicalValue(CanonicalValue::Object{
        {"available", CanonicalValue(available)},
        {"reason", available ? CanonicalValue(nullptr)
                             : CanonicalValue(std::move(reason))},
        {"value", available ? std::move(value) : CanonicalValue(nullptr)},
    });
  };
  const auto &event = stored.event;
  const auto *schema = event.payload.is_object()
                           ? event.payload.find_object_member("schema_version")
                           : nullptr;
  const auto *schema_text = schema == nullptr
                                ? nullptr
                                : std::get_if<std::string>(&schema->storage());
  // The 0.4.2 and the 0.5.0 operation events carry the same execution
  // section and `application_start_id`; v3 drops only the failure line
  // (OD-520). 0.4.2 rows keep their stored text (OD-510 (8)).
  const bool operation = schema_text != nullptr &&
                         (*schema_text == "manyforge.operation_history_event.v2" ||
                          *schema_text == "manyforge.operation_history_event.v3");
  const auto condition_severity = HistorianConditionSeverity(event);
  const bool incident = event.component == "manyforge.alarm" ||
                        condition_severity == "WARN" || condition_severity == "ERROR" ||
                        condition_severity == "CRITICAL";

  CanonicalValue::Object execution;
  if (operation) {
    for (const auto name :
         {"native_sequence", "operation_id", "operation_revision", "payload_digest", "record_kind",
          "request_key", "application_start_id", "journal_payload"}) {
      if (const auto *value = event.payload.find_object_member(name);
          value != nullptr) {
        execution.emplace_back(name, *value);
      }
    }
  }

  const CanonicalValue *blackboard = nullptr;
  if (event.payload.is_object()) {
    blackboard = event.payload.find_object_member("blackboard");
    if (blackboard == nullptr) {
      const auto *journal = event.payload.find_object_member("journal_payload");
      if (journal != nullptr && journal->is_object()) {
        blackboard = journal->find_object_member("blackboard");
      }
    }
  }

  const CanonicalValue *latency = nullptr;
  std::string latency_unit;
  if (event.payload.is_object()) {
    for (const auto &[name, unit] :
         {std::pair{"latency_ms", "ms"}, std::pair{"latency_ns", "ns"},
          std::pair{"duration_ns", "ns"}}) {
      if (const auto *value = event.payload.find_object_member(name);
          value != nullptr) {
        latency = value;
        latency_unit = unit;
        break;
      }
    }
  }

  return CanonicalValue(CanonicalValue::Object{
      {"event", HistorianEventValue(event)},
      {"schema_version",
       CanonicalValue(std::string(kHistorianDetailSchemaVersion))},
      {"sections",
       CanonicalValue(CanonicalValue::Object{
           {"blackboard",
            section(blackboard != nullptr,
                    "This event source did not publish a blackboard snapshot.",
                    blackboard == nullptr ? CanonicalValue(nullptr)
                                          : *blackboard)},
           {"execution_digest",
            section(operation,
                    "This event is not an execution or operation record.",
                    CanonicalValue(std::move(execution)))},
           {"incident",
            section(incident, "This event is not an incident record.",
                    CanonicalValue(CanonicalValue::Object{
                        {"component", CanonicalValue(event.component)},
                        {"event_id", CanonicalValue(event.event_id)},
                        {"event_type", CanonicalValue(event.event_type)},
                        {"severity", CanonicalValue(event.severity)},
                        {"condition_severity", CanonicalValue(condition_severity)},
                        {"recorded_facts", event.payload},
                    }))},
           {"latency",
            section(latency != nullptr,
                    "This event source did not publish latency evidence.",
                    latency == nullptr
                        ? CanonicalValue(nullptr)
                        : CanonicalValue(CanonicalValue::Object{
                              {"unit", CanonicalValue(latency_unit)},
                              {"value", *latency},
                          }))},
       })},
      {"sequence", Number(stored.sequence, "sequence")},
  });
}

CanonicalValue AsyncHistorianHealthValue(const AsyncHistorianHealth &health) {
  return CanonicalValue(CanonicalValue::Object{
      {"accepted_count", Number(health.accepted_count, "accepted_count")},
      {"accepting", CanonicalValue(health.accepting)},
      {"available", CanonicalValue(health.available)},
      {"delivered_count", Number(health.delivered_count, "delivered_count")},
      {"delivery_failure_count",
       Number(health.delivery_failure_count, "delivery_failure_count")},
      {"duplicate_count", Number(health.duplicate_count, "duplicate_count")},
      {"error", health.error.has_value()
                    ? core::ErrorCanonicalValue(*health.error)
                    : CanonicalValue(nullptr)},
      {"health_generation",
       Number(health.health_generation, "health_generation")},
      {"overflow_count", Number(health.overflow_count, "overflow_count")},
      {"queue_capacity",
       Number(static_cast<std::uint64_t>(health.queue_capacity),
              "queue_capacity")},
      {"queue_depth",
       Number(static_cast<std::uint64_t>(health.queue_depth), "queue_depth")},
      {"schema_version", CanonicalValue(health.schema_version)},
      {"write_in_flight", CanonicalValue(health.write_in_flight)},
  });
}

IEventHistoryStore::AppendBatchResult
IEventHistoryStore::AppendBatch(const std::span<const HistorianEvent> events) {
  AppendBatchResult result;
  for (const auto &event : events) {
    try {
      result.statuses.push_back(Append(event));
    } catch (...) {
      result.failure = std::current_exception();
      break;
    }
  }
  return result;
}

namespace {

/// The writer is background work: never a realtime thread, and below normal
/// priority, so it only uses capacity that realtime and control work leave.
/// Lowering priority needs no privilege; a refusal leaves the writer at the
/// inherited priority, which is still correct, only less polite.
void LowerWriterThreadPriority() {
  sched_param normal{};
  normal.sched_priority = 0;
  bool lowered = pthread_setschedparam(pthread_self(), SCHED_OTHER, &normal) == 0;
  const auto thread = static_cast<id_t>(::syscall(SYS_gettid));
  errno = 0;
  const auto current = getpriority(PRIO_PROCESS, thread);
  lowered = lowered && errno == 0 &&
            setpriority(PRIO_PROCESS, thread, std::min(19, current + 10)) == 0;
  if (!lowered) {
    // Not a persistence failure: the writer still works at the inherited
    // priority. Reported once so a deployment can see it.
    std::cerr << "historian writer priority could not be lowered; it runs at the inherited priority\n";
  }
}

/// Host CLOCK_MONOTONIC and UTC nanoseconds, read back to back.
std::pair<std::int64_t, std::int64_t> HostTimes() {
  const auto monotonic = std::chrono::steady_clock::now().time_since_epoch();
  const auto utc = std::chrono::system_clock::now().time_since_epoch();
  return {std::chrono::duration_cast<std::chrono::nanoseconds>(monotonic).count(),
          std::chrono::duration_cast<std::chrono::nanoseconds>(utc).count()};
}

}  // namespace

HistorianRecordTime HostHistorianRecordTime() {
  const auto now = HostTimes();
  return {now.first, now.second};
}

namespace {

/// The catalog code of the loss row (a 0.5.0 row carries it where a 0.4.2
/// row carried the rendered line, OD-516 (3.7)).
constexpr std::string_view kHistorianRecordsLostCode = core::event_codes::kHistoryRecordsLost.token;

/// The History row that places one ended loss episode in the sequence
/// (0.5.0: the catalog `code` where 0.4.2 carried the line, and the cause's
/// code; the episode's whole typed error is the health's, OD-520 (2)).
HistorianEvent LossRecord(const std::uint64_t lost, const core::ErrorDTO &cause,
                          const std::pair<std::int64_t, std::int64_t> &first,
                          const std::pair<std::int64_t, std::int64_t> &last) {
  const auto now = HostTimes();
  return MakeHistorianEvent(
      "manyforge.headless.historian", "historian_records_lost", "WARN",
      now.first, now.second,
      CanonicalValue(CanonicalValue::Object{
          {"first_lost_raw_monotonic_ns",
           content_identity::nonnegative_int64_value(first.first)},
          {"first_lost_utc_ns", content_identity::nonnegative_int64_value(first.second)},
          {"last_lost_raw_monotonic_ns",
           content_identity::nonnegative_int64_value(last.first)},
          {"last_lost_utc_ns", content_identity::nonnegative_int64_value(last.second)},
          {"lost_count", Number(lost, "lost_count")},
          {"code", CanonicalValue(std::string(kHistorianRecordsLostCode))},
          {"reason_code", CanonicalValue(cause.code)},
      }));
}

/// The failure a store's batch raised, as the typed error History records:
/// a History error whole; any other exception (outside ManyForge) as
/// `historian_store_failure` with its text as external text.
core::ErrorDTO StoreFailure(const std::exception_ptr &failure) {
  try {
    std::rethrow_exception(failure);
  } catch (const EventHistorianError &error) {
    return error.error();
  } catch (const std::exception &error) {
    return core::CauseOf(error, "historian_store_failure", "component_manager");
  } catch (...) {
    return core::MakeError("historian_store_failure");
  }
}

} // namespace

AsyncEventHistorian::AsyncEventHistorian(
    std::shared_ptr<IEventHistoryStore> store, const std::size_t queue_capacity,
    const std::chrono::milliseconds commit_gap)
    : store_(std::move(store)), queue_capacity_(queue_capacity), commit_gap_(commit_gap) {
  Require(store_ != nullptr, "historian_configuration_invalid", "store",
          core::ProblemKind::missing);
  Require(queue_capacity_ != 0U &&
              queue_capacity_ <= kMaximumHistorianQueueCapacity,
          "historian_configuration_invalid", "queue_capacity",
          core::ProblemKind::out_of_range);
  Require(commit_gap_.count() >= 0 && commit_gap_ <= std::chrono::seconds(1),
          "historian_configuration_invalid", "commit_gap",
          core::ProblemKind::out_of_range);
  in_flight_.reserve(kMaximumHistorianBatchEvents);
  spent_.reserve(kMaximumHistorianBatchEvents);
  work_wake_fd_ = ::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK);
  Require(work_wake_fd_ >= 0, "historian_internal_failure", "work_wake",
          core::ProblemKind::unavailable);
  worker_ = std::thread([this]() { Run(); });
}

AsyncEventHistorian::~AsyncEventHistorian() {
  Shutdown();
  ::close(work_wake_fd_);
}

void AsyncEventHistorian::NotifyWorkLocked() {
  condition_.notify_one();
  const std::uint64_t one = 1U;
  // A full counter (EAGAIN) still reads as raised.
  [[maybe_unused]] const auto written = ::write(work_wake_fd_, &one, sizeof(one));
}

void AsyncEventHistorian::SetProgressWake(std::function<void()> wake) {
  std::lock_guard lock(mutex_);
  progress_wake_ = std::move(wake);
}

void AsyncEventHistorian::SeedOperationChain(const std::uint64_t written) {
  std::lock_guard lock(mutex_);
  Require(ingested_operation_sequence_ == 0U && committed_operation_sequence_.load() == 0U,
          "historian_internal_failure", "historian.operation_seed",
          core::ProblemKind::not_allowed);
  ingested_operation_sequence_ = written;
  committed_operation_sequence_.store(written);
}

std::optional<AsyncEventHistorian::OperationChainFailure>
AsyncEventHistorian::ChainFailure() const {
  std::lock_guard lock(mutex_);
  return chain_failure_;
}

void AsyncEventHistorian::ReportOperationLoss(const std::uint64_t position,
                                              core::ErrorDTO error) {
  std::function<void()> wake;
  {
    std::lock_guard lock(mutex_);
    if (!chain_failure_.has_value())
      chain_failure_ = OperationChainFailure{OperationChainFailure::Kind::kWriterLoss, position,
                                             committed_operation_sequence_.load(), 0U, error};
    Advance(delivery_failure_count_);
    MarkLossLocked(std::move(error));
    wake = progress_wake_;
  }
  if (wake) wake();
}

void AsyncEventHistorian::SetOperationRoomWake(std::function<void()> wake) {
  std::lock_guard lock(mutex_);
  operation_room_wake_ = std::move(wake);
  awaiting_queue_limit_ = 0U;
}

std::uint64_t AsyncEventHistorian::IngestedOperationSequence() const {
  std::lock_guard lock(mutex_);
  return ingested_operation_sequence_;
}

AsyncEventHistorian::OperationIngest AsyncEventHistorian::IngestOperation(
    const std::uint64_t sequence, std::string digest,
    std::variant<HistorianEvent, core::ErrorDTO> projected) {
  std::lock_guard lock(mutex_);
  if (sequence <= ingested_operation_sequence_) {
    if (sequence == ingested_operation_sequence_ && digest != operation_record_digest_)
      return OperationIngest::kIdentityConflict;
    return OperationIngest::kAlreadyIngested;
  }
  if (auto *event = std::get_if<HistorianEvent>(&projected)) {
    event->previous_operation_sequence = ingested_operation_sequence_;
    event->operation_sequence = sequence;
    if (!EnqueueLocked(std::move(*event))) return OperationIngest::kAwaitingRoom;
  } else {
    // A projection failure is a real loss. As with a failed write the
    // ingested position advances, leaving a gap in the committed chain; the
    // loss is this writer's `writer_loss` with its own cause (OD-598 (6)),
    // passed to the store's owner before the next record.
    auto &cause = std::get<core::ErrorDTO>(projected);
    if (!chain_failure_.has_value()) {
      chain_failure_ = OperationChainFailure{OperationChainFailure::Kind::kWriterLoss, sequence,
                                             committed_operation_sequence_.load(), 0U, cause};
      operation_loss_unobserved_ = true;
      NotifyWorkLocked();
    }
    Advance(delivery_failure_count_);
    MarkLossLocked(std::move(cause));
  }
  ingested_operation_sequence_ = sequence;
  operation_record_digest_ = std::move(digest);
  return OperationIngest::kIngested;
}

bool AsyncEventHistorian::TryEnqueue(HistorianEvent event) {
  ValidateEvent(event);
  std::lock_guard lock(mutex_);
  return EnqueueLocked(std::move(event));
}

bool AsyncEventHistorian::TryEnqueueOrKeep(HistorianEvent &event) {
  ValidateEvent(event);
  std::lock_guard lock(mutex_);
  return EnqueueLocked(std::move(event));
}

bool AsyncEventHistorian::EnqueueLocked(HistorianEvent &&event) {
  Require(accepting_, "historian_closed", "historian.queue",
          core::ProblemKind::not_allowed);
  if (queued_ids_.contains(event.event_id)) {
    // Rare path: only a repeated identity walks the queue (and the batch in
    // flight, read only here and by the writer) to compare content.
    const auto same = [&event](const auto &queued) { return queued.event_id == event.event_id; };
    const HistorianEvent *duplicate = nullptr;
    if (const auto queued = std::find_if(queue_.begin(), queue_.end(), same); queued != queue_.end())
      duplicate = &*queued;
    else if (const auto flying = std::find_if(in_flight_.begin(), in_flight_.end(), same);
             flying != in_flight_.end())
      duplicate = &*flying;
    Require(duplicate != nullptr, "historian_internal_failure",
            "historian.queue", core::ProblemKind::integrity_failed);
    // The same content: every member, the payload by its encoded bytes.
    Require(duplicate->component == event.component &&
                duplicate->event_type == event.event_type &&
                duplicate->severity == event.severity &&
                duplicate->occurred_at_ns == event.occurred_at_ns &&
                duplicate->occurred_at_utc_ns == event.occurred_at_utc_ns &&
                duplicate->payload_json == event.payload_json,
            "historian_event_identity_conflict", "event.event_id",
            core::ProblemKind::duplicate);
    Advance(duplicate_count_);
    return true;
  }
  // OD-495 (8 rule 2), C17: a Stop record may also take the Stop share,
  // which ordinary records never fill.
  const auto limit =
      queue_capacity_ + (IsHistorianStopRecord(event) ? core::kJournalQueueStopReserve : 0U);
  if (queue_.size() + in_flight_.size() >= limit) {
    if (event.operation_sequence != 0U) {
      // The writer cannot drain between observing full and arming the edge.
      awaiting_queue_limit_ = limit;
      return false;
    }
    Advance(overflow_count_);
    queue_full_ = true;
    MarkLossLocked(core::ProblemError("historian.queue",
                                      core::ProblemKind::too_large)
                       .AsError("historian_queue_overflow"));
    return false;
  }
  queued_ids_.insert(event.event_id);
  queue_.push_back(std::move(event));
  Advance(accepted_count_);
  NotifyWorkLocked();
  return true;
}

AsyncHistorianHealth AsyncEventHistorian::Health() const {
  std::lock_guard lock(mutex_);
  return {
      "manyforge.async_historian_health.v3",
      !loss_active_,
      accepting_,
      health_generation_,
      error_,
      queue_.size() + in_flight_.size(),
      queue_capacity_ + core::kJournalQueueStopReserve,
      write_in_flight_,
      accepted_count_,
      delivered_count_,
      duplicate_count_,
      overflow_count_,
      delivery_failure_count_,
  };
}

AsyncHistorianDiskSignals AsyncEventHistorian::DiskSignals() const {
  std::lock_guard lock(mutex_);
  return {queue_full_,
          loss_active_ && error_ && error_->code == "historian_storage_full"};
}

void AsyncEventHistorian::ReportDeliveryFailure(core::ErrorDTO error) {
  std::lock_guard lock(mutex_);
  Advance(delivery_failure_count_);
  MarkLossLocked(std::move(error));
}

void AsyncEventHistorian::ReportRemoteLosses(const std::uint64_t lost,
                                             std::optional<core::ErrorDTO> cause) {
  std::lock_guard lock(mutex_);
  const auto counted = std::min(lost, kMaximumSafeInteger - delivery_failure_count_);
  if (counted == 0U) return;
  delivery_failure_count_ += counted;
  if (cause)
    MarkLossLocked(std::move(*cause));
  else
    reported_losses_ += counted;
}

bool AsyncEventHistorian::WaitUntilIdle(
    const std::chrono::milliseconds timeout) const {
  Require(timeout.count() >= 0, "historian_timeout_invalid", "timeout",
          core::ProblemKind::out_of_range);
  std::unique_lock lock(mutex_);
  return idle_condition_.wait_for(
      lock, timeout, [this]() { return queue_.empty() && !write_in_flight_; });
}

void AsyncEventHistorian::Shutdown() {
  {
    std::lock_guard lock(mutex_);
    if (!accepting_ && !worker_.joinable()) {
      return;
    }
    accepting_ = false;
    stop_requested_ = true;
    condition_.notify_all();
    NotifyWorkLocked();
  }
  if (worker_.joinable()) {
    worker_.join();
  }
}

void AsyncEventHistorian::MarkLossLocked(core::ErrorDTO error) {
  last_loss_ = HostTimes();
  if (!loss_active_) {
    loss_active_ = true;
    first_loss_ = last_loss_;
    unlogged_loss_ = core::ErrorJson(error);
    NotifyWorkLocked();
  }
  if (!error_ || !(*error_ == error)) {
    error_ = std::move(error);
    Advance(health_generation_);
  }
}

void AsyncEventHistorian::Run() {
  LowerWriterThreadPriority();
  // What a Stop with a failing store drops: freed once the lock is released
  // (declared before it, so destroyed after it).
  std::deque<HistorianEvent> discarded;
  std::unordered_set<std::string> discarded_ids;
  std::unique_lock lock(mutex_);
  const auto work = [this]() {
    return stop_requested_ || unlogged_loss_.has_value() || operation_loss_unobserved_ ||
           !queue_.empty();
  };
  while (true) {
    // The last batch's records, freed outside the lock (its bookkeeping, the
    // queue-full end and the room decision, was done under it).
    if (!spent_.empty()) {
      lock.unlock();
      spent_.clear();
      lock.lock();
    }
    // OD-589: a store whose owner returns its written watermark is serviced
    // here even when idle: the work wake and the reply descriptor in one
    // poll, outside the lock; no reply queue (the latest W only).
    while (!work()) {
      const int reply = store_->OwnerReplyFd();
      lock.unlock();
      std::array<pollfd, 2U> ready{{{work_wake_fd_, POLLIN, 0}, {reply, POLLIN, 0}}};
      const nfds_t count = reply >= 0 ? 2U : 1U;
      std::optional<std::uint64_t> written;
      if (::poll(ready.data(), count, -1) > 0) {
        if ((ready[0].revents & POLLIN) != 0) {
          std::uint64_t value = 0U;
          [[maybe_unused]] const auto drained = ::read(work_wake_fd_, &value, sizeof(value));
        }
        if (count == 2U && ready[1].revents != 0) {
          try {
            written = store_->ServiceOwnerReplies();
          } catch (...) {
            // The connection's loss: the next batch reopens it.
          }
        }
      }
      std::function<void()> wake;
      lock.lock();
      if (written && *written > committed_operation_sequence_.load()) {
        committed_operation_sequence_.store(*written);
        // The pump reports History's committed position on its next turn.
        wake = operation_room_wake_;
      }
      if (wake) {
        lock.unlock();
        wake();
        lock.lock();
      }
    }
    if (unlogged_loss_.has_value()) {
      // One line per loss episode, written outside the lock.
      const auto line = std::move(*unlogged_loss_);
      unlogged_loss_.reset();
      lock.unlock();
      std::cerr << "historian records dropped; History has gaps until it writes again: "
                << line << '\n';
      lock.lock();
      continue;
    }
    if (operation_loss_unobserved_) {
      // OD-598 (6): the latched writer loss goes to the store's owner before
      // any later record (in order on its writes connection), outside the
      // lock.
      operation_loss_unobserved_ = false;
      const auto position = chain_failure_->position;
      const auto cause = chain_failure_->cause.value_or(core::MakeError("historian_store_failure"));
      lock.unlock();
      try {
        store_->ObserveOperationLoss(position, cause);
      } catch (...) {
        // The owner is unreachable: its end of the connection says so.
      }
      lock.lock();
      continue;
    }
    if (queue_.empty()) {
      if (stop_requested_) {
        break;
      }
      continue;
    }
    // At most one commit per gap: events arriving meanwhile join this batch.
    // Shutdown skips the wait so the queue drains promptly.
    if (last_commit_ && !stop_requested_) {
      condition_.wait_until(lock, *last_commit_ + commit_gap_,
                            [this]() { return stop_requested_; });
    }
    write_in_flight_ = true;
    // The batch is moved, not copied, into the writer's own buffer (reserved
    // at construction): under the lock only pointers change hands, so a
    // producer never waits for a copy of payloads. Its records still count
    // against the queue's capacity and keep their identities in
    // `queued_ids_` until confirmed; an unconfirmed tail goes back to the
    // queue's front, in order.
    const auto count = std::min(queue_.size(), kMaximumHistorianBatchEvents);
    for (std::size_t index = 0U; index < count; ++index) {
      in_flight_.push_back(std::move(queue_.front()));
      queue_.pop_front();
    }
    const std::span<const HistorianEvent> batch(in_flight_);
    // Losses are counted when they happen, before later events are written;
    // the store may use the cumulative value only to mark coverage uncertain.
    const auto delivery_loss = overflow_count_ + delivery_failure_count_;
    last_commit_ = std::chrono::steady_clock::now();
    lock.unlock();

    IEventHistoryStore::AppendBatchResult result;
    // A thrown failure is a failure of the whole write: nothing committed.
    bool write_failed = false;
    try {
      store_->ObserveDeliveryLoss(delivery_loss);
      result = store_->AppendBatch(batch);
      // Without a failure a store may commit a leading part of the batch
      // (its transaction bound); the rest waits for the next commit.
      if (result.statuses.size() + (result.failure ? 1U : 0U) > batch.size() ||
          (!result.failure && result.statuses.empty())) {
        throw EventHistorianError(
            core::ProblemError("historian.batch", core::ProblemKind::integrity_failed)
                .AsError("historian_store_failure"));
      }
    } catch (...) {
      result = {{}, std::current_exception()};
      write_failed = true;
    }

    lock.lock();
    write_in_flight_ = false;
    // A record whose write failed is dropped and counted, never retried: the
    // one failing record when it failed alone, the whole batch when the write
    // failed. The writer then continues with the next records.
    const auto written = result.statuses.size();
    const std::size_t dropped =
        !result.failure ? 0U : (write_failed ? batch.size() : 1U);
    const auto committed_before = committed_operation_sequence_.load();
    const bool failure_before = chain_failure_.has_value();
    std::optional<core::ErrorDTO> store_failure;
    if (result.failure) store_failure = StoreFailure(result.failure);
    for (std::size_t index = 0; index < written + dropped; ++index) {
      queued_ids_.erase(batch[index].event_id);
      // AppendBatch confirms only its successful prefix, including records
      // already stored. Its positions are unrelated to the store's row ids.
      // Journal positions may be sparse. A dropped row breaks this chain
      // even when subsequent writes succeed, so the journal retains the gap.
      // A forwarded record is not written yet: the owner's returned
      // watermark advances it instead (OD-589).
      const auto &record = batch[index];
      const auto committed = committed_operation_sequence_.load();
      if (index < written && record.operation_sequence != 0U &&
          result.statuses[index] != IEventHistoryStore::AppendStatus::kForwarded) {
        if (record.previous_operation_sequence == committed)
          committed_operation_sequence_.store(record.operation_sequence);
        else if (record.operation_sequence > committed && !chain_failure_.has_value())
          // OD-589 (e) chain_break: never synthesised across the gap.
          chain_failure_ = OperationChainFailure{OperationChainFailure::Kind::kChainBreak,
                                                 record.operation_sequence, committed,
                                                 record.previous_operation_sequence, std::nullopt};
      }
      if (index >= written && record.operation_sequence > committed &&
          !chain_failure_.has_value())
      {
        // OD-589 (e) writer_loss: this writer could not write it (OD-215);
        // passed to the store's owner (OD-598 (6)).
        chain_failure_ = OperationChainFailure{OperationChainFailure::Kind::kWriterLoss,
                                               record.operation_sequence, committed, 0U,
                                               store_failure};
        operation_loss_unobserved_ = true;
      }
      if (index >= written) {
        Advance(delivery_failure_count_);
      } else if (result.statuses[index] == IEventHistoryStore::AppendStatus::kDuplicate) {
        Advance(duplicate_count_);
      } else {
        Advance(delivered_count_);
      }
    }
    // What the store did not confirm waits, in order, for the next commit.
    for (std::size_t index = batch.size(); index > written + dropped; --index)
      queue_.push_front(std::move(in_flight_[index - 1U]));
    // The confirmed and dropped records go to the spare buffer (both keep
    // their room); their payloads are freed at the next iteration's start,
    // outside the lock, once this batch's bookkeeping is done.
    in_flight_.swap(spent_);
    // OD-215: "queue full" ends once the queue is empty, whether or not the
    // batch was written (a store failing for another reason cannot hold the
    // disk check's stop).
    if (queue_.empty()) queue_full_ = false;
    const bool room = queue_.size() + in_flight_.size() < awaiting_queue_limit_;
    if (room) awaiting_queue_limit_ = 0U;
    if (room || queue_.empty() || committed_operation_sequence_.load() != committed_before ||
        chain_failure_.has_value() != failure_before) {
      const auto wake = room ? operation_room_wake_ : std::function<void()>{};
      const auto progress = progress_wake_;
      lock.unlock();
      if (wake) wake();
      if (progress) progress();
      lock.lock();
    }
    if (!result.failure) {
      if (queue_.empty()) {
        // Written empty again: the loss episode, if any, ends here.
        if (loss_active_) {
          loss_active_ = false;
          const auto losses = overflow_count_ + delivery_failure_count_;
          const auto lost = losses - reported_losses_;
          reported_losses_ = losses;
          const auto cause = error_.value_or(core::MakeError("historian_store_failure"));
          const auto first = first_loss_, last = last_loss_;
          error_.reset();
          Advance(health_generation_);
          // This thread places the episode in the sequence with one row,
          // made outside the lock; it is written with the next commit.
          write_in_flight_ = true;
          lock.unlock();
          auto record = LossRecord(lost, cause, first, last);
          lock.lock();
          write_in_flight_ = false;
          queued_ids_.insert(record.event_id);
          queue_.push_back(std::move(record));
          Advance(accepted_count_);
        }
        idle_condition_.notify_all();
      }
      continue;
    }

    MarkLossLocked(*store_failure);
    idle_condition_.notify_all();
    if (stop_requested_) {
      discarded.swap(queue_);  // freed after the lock is released
      discarded_ids.swap(queued_ids_);
      idle_condition_.notify_all();
      break;
    }
    condition_.wait_for(lock, std::chrono::milliseconds(50),
                        [this]() { return stop_requested_; });
  }
  write_in_flight_ = false;
  idle_condition_.notify_all();
  lock.unlock();
  spent_.clear();  // the last batch's records, outside the lock
}

} // namespace manyforge::headless
