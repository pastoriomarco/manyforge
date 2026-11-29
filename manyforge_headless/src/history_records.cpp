// The History records of a Program run and of the History producers; see
// history_records.hpp. The event builders moved unchanged out of
// headless_api_core.cpp (activity records v3, S1.10b); the record builders
// ported from manyforge_headless_api/activity_history.py and
// program_run_history.py.

#include "manyforge_headless/history_records.hpp"

#include "manyforge_headless/operator_alarm_owner.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/application_identity.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <optional>
#include <set>
#include <string>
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

const std::set<std::string> kFailureDetailKeys{
    "component_id",     "input_problem",  "path",
    "reason",           "reference",      "reference_id",   "reference_type",
    "required_action",  "retryable",      "rule_id",
    "source_kind",      "source_reference"};

// Closed failure `details`/`origin` of a run record. Values pass through

void ValidateFailureDetailsAndOrigin(const CanonicalValue &details,
                                     const CanonicalValue &origin,
                                     const std::string &code) {
  if (!details.is_null()) {
    Require(details.is_object() && !details.as_object().empty() &&
                details.as_object().size() <= 16U &&
                content_identity::canonical_json(details).size() <= 2048U,
            code, "Failure details are empty or exceed their bounds");
    for (const auto &[key, value] : details.as_object()) {
      Require(kFailureDetailKeys.contains(key), code,
              "Failure detail key is not registered");
      if (key == "reference") {
        const auto *kind_value = details.find_object_member("reference_type");
        const auto *kind = kind_value == nullptr ? nullptr : std::get_if<std::string>(&kind_value->storage());
        const std::string_view member = kind == nullptr ? std::string_view{} :
            *kind == "target" ? "command_target_id" :
            *kind == "signal" ? "signal_name" :
            *kind == "frame" ? "frame_id" :
            *kind == "collision_body" ? "collision_body_id" : "";
        Require(!member.empty() && value.is_object() && value.as_object().size() == 2U,
                code, "Failure reference shape is invalid");
        const auto *component_value = value.find_object_member("component_id");
        const auto *identity_value = value.find_object_member(member);
        const auto *component = component_value == nullptr ? nullptr : std::get_if<std::string>(&component_value->storage());
        const auto *identity = identity_value == nullptr ? nullptr : std::get_if<std::string>(&identity_value->storage());
        const auto portable = [](const std::string &text, bool first_lower) {
          if (text.empty() || text.size() > 128U) return false;
          const auto lower = [](char c) { return c >= 'a' && c <= 'z'; };
          const auto upper = [](char c) { return c >= 'A' && c <= 'Z'; };
          const auto digit = [](char c) { return c >= '0' && c <= '9'; };
          if (!(lower(text.front()) || (!first_lower && (upper(text.front()) || digit(text.front()))))) return false;
          return std::all_of(text.begin() + 1, text.end(), [&](char c) {
            return lower(c) || digit(c) || (!first_lower && upper(c)) || c == '_' || c == '.' || c == '-';
          });
        };
        Require(component != nullptr && identity != nullptr && portable(*component, true) &&
                    (member == "signal_name"
                         ? !identity->empty() && identity->size() <= 512U && identity->find('\0') == std::string::npos
                         : portable(*identity, false)),
                code, "Failure reference identity is invalid");
        continue;
      }
      const auto *text = std::get_if<std::string>(&value.storage());
      Require(!value.is_object() && !value.is_array() &&
                  (text == nullptr || text->size() <= 256U),
              code, "Failure detail value is not a bounded scalar");
    }
  }
  if (origin.is_null()) {
    Require(details.is_null(), code,
            "Failure details require a failure origin");
    return;
  }
  Require(origin.is_object() && origin.as_object().size() == 3U, code,
          "Failure origin fields are invalid");
  const auto *kind_member = origin.find_object_member("kind");
  const auto *kind = kind_member == nullptr
                         ? nullptr
                         : std::get_if<std::string>(&kind_member->storage());
  const auto identity =
      [&](const std::string_view name) -> const std::string * {
    const auto *member = origin.find_object_member(name);
    Require(member != nullptr, code, "Failure origin fields are invalid");
    if (member->is_null()) {
      return nullptr;
    }
    const auto *text = std::get_if<std::string>(&member->storage());
    Require(text != nullptr && !text->empty() && text->size() <= 256U, code,
            "Failure origin identity is invalid");
    return text;
  };
  const auto *node = identity("node_instance_id");
  const auto *owner_api = identity("owner_api");
  Require(kind != nullptr &&
              ((*kind == "program_node" && node != nullptr &&
                owner_api == nullptr) ||
               (*kind == "owner" && node != nullptr) ||
               (*kind == "program_runner" && owner_api == nullptr)),
          code, "Failure origin kind is invalid");
}

} // namespace

HistorianEvent ProgramDiagnosticEvent(CanonicalValue record) {
  const std::string code = "program_diagnostic_invalid";
  const std::set<std::string> fields{"schema_version",
                                     "program_run_id",
                                     "application_start_id",
                                     "program_revision",
                                     "program_binding_id",
                                     "retained_bundle_id",
                                     "graph_revision",
                                     "state",
                                     "reason_code",
                                     "message",
                                     "occurred_at_ns",
                                     "occurred_at_wall",
                                     "blackboard",
                                     "omitted_blackboard_count",
                                     "delivery_loss_count",
                                     "details",
                                     "origin"};
  Require(record.is_object() && record.as_object().size() == fields.size(),
          code, "Program diagnostic fields are invalid");
  for (const auto &[name, value] : record.as_object()) {
    Require(fields.contains(name), code, "Program diagnostic field is unknown");
  }
  const auto text = [&](const std::string_view name, std::size_t limit = 512U) {
    const auto value = RequiredString(record, name);
    Require(value.size() <= limit && content_identity::is_utf8_nfc(value), code,
            "Program diagnostic text is invalid");
    return value;
  };
  Require(text("schema_version") == "manyforge.program_diagnostic.v5", code,
          "Program diagnostic version is unsupported");
  const auto &run_number = RequiredMember(record, "program_run_id");
  Require(run_number.is_number() &&
              content_identity::parse_nonnegative_int64(run_number) >= 1,
          code, "Program diagnostic run number is invalid");
  // ``A`` of the start that recorded it; checked once at the HTTP route.
  const auto start = text("application_start_id", 16U);
  Require(core::ParseApplicationStartId(start).has_value(), code,
          "Program diagnostic start identity is invalid");
  for (const auto name : {"program_revision", "program_binding_id",
                          "retained_bundle_id", "graph_revision"}) {
    Require(content_identity::is_sha256_digest(text(name)), code,
            "Program diagnostic artifact identity is invalid");
  }
  const auto state = text("state");
  Require(state == "succeeded" || state == "failed" || state == "held" ||
              state == "intervention_required",
          code, "Program diagnostic transition is unsupported");
  const auto reason = OptionalStringMember(record, "reason_code");
  Require(!reason || (reason->size() <= 512U &&
                      content_identity::is_utf8_nfc(*reason)),
          code, "Program diagnostic reason is invalid");
  text("message", 4096U);
  const auto &origin = RequiredMember(record, "origin");
  ValidateFailureDetailsAndOrigin(RequiredMember(record, "details"), origin,
                                  code);
  Require(state != "succeeded" || origin.is_null(), code,
          "Program diagnostic success cannot carry a failure origin");
  const auto wall = text("occurred_at_wall", 64U);
  Require(HistorianRecordedUtcNs(wall).has_value(), code,
          "Program diagnostic UTC is invalid");
  const auto monotonic = content_identity::parse_nonnegative_int64(
      RequiredMember(record, "occurred_at_ns"));
  const auto bounded_value = [&](const auto &visit, const CanonicalValue &value,
                                 std::size_t depth, std::size_t &items,
                                 std::int64_t &bytes) -> void {
    bytes -= 2; // Conservative separators/brackets, as at the producer.
    Require(++items <= 512U && depth <= 16U && bytes >= 0, code,
            "Program diagnostic value exceeds traversal or byte bounds");
    if (value.is_object()) {
      for (const auto &[key, child] : value.as_object()) {
        visit(visit, CanonicalValue(key), depth + 1U, items, bytes);
        visit(visit, child, depth + 1U, items, bytes);
      }
    } else if (value.is_array()) {
      for (const auto &child : value.as_array()) {
        visit(visit, child, depth + 1U, items, bytes);
      }
    } else {
      const auto *scalar = std::get_if<std::string>(&value.storage());
      Require(scalar == nullptr || (scalar->size() <= 2048U &&
                                    content_identity::is_utf8_nfc(*scalar)),
              code, "Program diagnostic string is invalid");
      bytes -= static_cast<std::int64_t>(
          content_identity::canonical_json(value).size());
      Require(bytes >= 0, code, "Program diagnostic value exceeds byte bound");
    }
  };
  {
    const auto &values = RequiredMember(record, "blackboard");
    Require(values.is_object() && values.as_object().size() <= 32U, code,
            "Program diagnostic values exceed their entry bound");
    std::int64_t budget = 16 * 1024;
    for (const auto &[key, value] : values.as_object()) {
      std::size_t items = 0U;
      std::int64_t bytes = 16 * 1024 - 2;
      bounded_value(bounded_value, CanonicalValue(key), 0U, items, bytes);
      bounded_value(bounded_value, value, 0U, items, bytes);
      budget -= static_cast<std::int64_t>(
          content_identity::canonical_json(
              CanonicalValue(CanonicalValue::Object{{key, value}}))
              .size());
      Require(budget >= 0, code,
              "Program diagnostic section exceeds byte bound");
    }
  }
  for (const auto name : {"omitted_blackboard_count", "delivery_loss_count"}) {
    const auto value =
        content_identity::parse_nonnegative_int64(RequiredMember(record, name));
    Require(value <= (std::string_view(name) == "delivery_loss_count"
                          ? static_cast<std::int64_t>(kMaximumSafeInteger)
                          : 100000),
            code, "Program diagnostic counter is invalid");
  }
  Require(content_identity::canonical_json(record).size() <= 64U * 1024U, code,
          "Program diagnostic exceeds its byte bound");
  auto payload = record.as_object();
  payload.emplace_back("clock_owner",
                       CanonicalValue("program_runner:" + start));
  // Attribution is not authentication, command acceptance, or physical proof.
  payload.emplace_back("evidence_kind",
                       CanonicalValue("attributed_program_values"));
  return MakeHistorianEvent(
      "manyforge.program_runner", "program_" + state,
      state == "succeeded" || state == "held" ? "INFO" : "ERROR", monotonic,
      wall, CanonicalValue(std::move(payload)));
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
    Require(error.is_object() && error.as_object().size() <= 5U, code,
            "activity record error is invalid");
    bool has_code = false;
    for (const auto &[name, value] : error.as_object()) {
      if (name == "details") {
        // Structured details (bounded by the producer and the record bound).
        Require(value.is_object(), code, "activity record error details are invalid");
        continue;
      }
      const auto *member = std::get_if<std::string>(&value.storage());
      Require(member != nullptr &&
                  (name == "code" || name == "message" ||
                   name == "vendor_code" || name == "vendor_text"),
              code, "activity record error field is invalid");
      bounded(*member, name == "code" ? 256U : 2048U);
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
                      // when stopped_by_earlier_failure), how a motion
                      // ended and its trigger record.
                      "caused_by", "ended_by", "triggers"});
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
  Require(content_identity::canonical_json(record).size() <= 64U * 1024U, code,
          "activity record exceeds its byte bound");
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
  auto payload = record.as_object();
  payload.emplace_back("clock_owner",
                       CanonicalValue((attempt_end ? "program_runner:" : "headless:") +
                                      application_start_id));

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
      CanonicalValue(std::move(payload)));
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
  Require(error_message != nullptr && error_message->size() <= 4096U &&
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
  Require(content_identity::canonical_json(record).size() <=
              kMaximumHistorianPayloadBytes,
          error_code, "Program model-attempt record exceeds its byte bound");

  return ProgramModelAttempt{MakeHistorianEvent("manyforge.program", "program_model_attempt",
                                  outcome == "success" ? "INFO" : "WARN",
                                  static_cast<std::int64_t>(occurred_at_ns),
                                  occurred_at_wall, std::move(record)),
                             model_attempt_id};
}

namespace {

// --- The record builders (were activity_history.py, program_run_history.py) --

constexpr std::size_t kTextBytes = 2048U;
constexpr std::size_t kFailureDetailsBytes = 2048U;  // MAX_FAILURE_DETAILS_BYTES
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
CanonicalValue Error(const CanonicalValue &error) {
  if (!error.is_object() || !Truthy(Get(error, "code"))) return CanonicalValue(nullptr);
  Object typed;
  for (const auto name : {"code", "message", "vendor_code", "vendor_text"})
    if (Truthy(Get(error, name))) typed.emplace_back(name, CanonicalValue(Bounded(Str(Get(error, name)))));
  return CanonicalValue(std::move(typed));
}

/// `_typed_error`: with its details when they fit the failure-details bound.
CanonicalValue TypedError(const CanonicalValue &error) {
  auto typed = Error(error);
  if (typed.is_null()) return typed;
  const auto details = Get(error, "details");
  if (details.is_object() && !details.as_object().empty() &&
      content_identity::canonical_json(details).size() <= kFailureDetailsBytes) {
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
        "scene_resource_id", "caused_by", "ended_by", "triggers"})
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
    const CanonicalValue &record, const std::string &application_start_id,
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
  const auto schema = Str(Get(record, "schema_version"));
  if (schema == kNodeAttemptBatchSchemaVersion) {
    for (const auto *list : {Find(record, "attempts"), Find(record, "run_events")}) {
      if (list == nullptr || !list->is_array()) {
        failed("activity_record_invalid", "the node-attempt batch is not closed");
        continue;
      }
      const bool attempts = list == Find(record, "attempts");
      for (const auto &entry : list->as_array()) {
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
  if (schema == kProgramResetOutcomeSchemaVersion) {
    attempt(ProgramResetActivityRecord(record));
    return events;
  }
  try {
    // A forensic capture (`manyforge.program_diagnostic.v5`).
    events.push_back(ProgramDiagnosticEvent(record));
  } catch (const core::TypedError &error) {
    failed(error.code(), error.what());
  } catch (const std::exception &error) {
    failed("program_diagnostic_invalid", error.what());
  }
  return events;
}

} // namespace manyforge::headless
