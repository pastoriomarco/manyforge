#include "manyforge_headless/headless_api_core.hpp"
#include "manyforge_headless/history_link.hpp"
#include "manyforge_headless/history_records.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <ctime>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <new>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/io_rule_outcome_codec.hpp>
#include <manyforge_core/types/operation_member_id_json.hpp>
#include <manyforge_core/types/application_identity.hpp>
#include <manyforge_core/types/carried_object_lost.hpp>
#include <manyforge_core/types/component_state.hpp>
#include <manyforge_core/types/io_rule_state.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/artifact_codec.hpp>
#include <manyforge_deployment/prepared_activation_input.hpp>
#include <manyforge_deployment/program_binding_outcome.hpp>
#include <manyforge_deployment/program_reference_facts.hpp>
#include <manyforge_deployment/retained_bundle.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::headless {
namespace {

using content_identity::CanonicalValue;

constexpr std::uint64_t kMaximumSafeInteger = 9007199254740991ULL;
constexpr std::string_view kSourceModelProjectionIdentityDomain =
    "manyforge-source-model-projection-semantic";
constexpr std::string_view kAssistantModeIndexIdentityDomain =
    "manyforge-assistant-mode-index-semantic";
constexpr std::string_view kHistoryMissingRecordsAlarm =
    "manyforge.runtime.history_missing_records";
constexpr std::string_view kRuntimeCollisionAlarm = "manyforge.motion.runtime_collision";
constexpr std::string_view kRuntimeMonitorObservationLostAlarm =
    "manyforge.motion.runtime_monitor_observation_lost";
constexpr std::string_view kRuntimeMonitorChecksStoppedAlarm =
    "manyforge.motion.runtime_monitor_checks_stopped";
constexpr std::string_view kAlarmResourceRegistryHealthCode =
    "operator_alarm_resource_registry_unavailable";

constexpr std::string_view kProducer = "headless_api";

/// The loss a History delivery raised: always `historian_projection_failure`
/// at this package's producer, with the raised failure as its typed cause
/// (C18) so a typed inner error keeps its own code and producer.
[[nodiscard]] core::ErrorDTO DeliveryFailure() {
  auto failure = core::MakeError("historian_projection_failure");
  failure.producer = std::string(kProducer);
  return failure;
}

[[nodiscard]] core::ErrorDTO DeliveryFailure(const std::exception &error) {
  auto failure = DeliveryFailure();
  core::SetCause(failure,
                 core::CauseOf(error, "historian_projection_failure", kProducer));
  return failure;
}

/// A runtime condition whose fact is the code alone (a closed core, an
/// exhausted adapter, a held owner lock): no problem path exists, so the code
/// is the whole error.
[[noreturn]] void Fail(const std::string &code) {
  throw OperatorAlarmError(core::MakeError(code));
}

void Require(const bool condition, const std::string &code) {
  if (!condition) {
    Fail(code);
  }
}

[[noreturn]] void CoreFail(const std::string &code, std::string path,
                           const core::ProblemKind kind) {
  throw OperatorAlarmError(core::ProblemError(std::move(path), kind).AsError(code));
}

void Require(const bool condition, const std::string &code, std::string path,
             const core::ProblemKind kind) {
  if (!condition) {
    CoreFail(code, std::move(path), kind);
  }
}

/// A published error read in the one canonical form (a LinkError value).
core::ErrorDTO StoredError(const CanonicalValue &value, std::string path,
                           const std::string &code) {
  try {
    return core::ErrorFromCanonicalValue(value);
  } catch (const link::schema_json::SchemaJsonError &) {
    CoreFail(code, std::move(path), core::ProblemKind::mismatch);
  }
}

HeadlessApiCoreConfig ValidateConfig(HeadlessApiCoreConfig config) {
  Require(!config.install_root.empty() &&
              !config.artifact_root.empty() &&
              !config.node_catalog_path.empty() &&
              !config.node_environment_manifest_path.empty() &&
              !config.alarm_catalog_path.empty() &&
              !config.historian_directory.empty(),
          "headless_api_configuration_invalid",
          "config", core::ProblemKind::missing);
  Require(!config.cell_id.empty() && !config.owner_id.empty() &&
              !config.application_start_id.empty(),
          "headless_api_configuration_invalid",
          "config", core::ProblemKind::missing);
  Require(!config.history_socket_root.empty() ||
              static_cast<bool>(config.history_store_for_test),
          "headless_api_configuration_invalid",
          "config.history_socket_root", core::ProblemKind::missing);
  return config;
}

HeadlessApiCoreClocks ResolveClocks(HeadlessApiCoreClocks clocks) {
  const bool any = static_cast<bool>(clocks.wall_time_ns) ||
                   static_cast<bool>(clocks.monotonic_time_ns);
  if (!any) {
    return ProductionHeadlessApiClocks();
  }
  Require(static_cast<bool>(clocks.wall_time_ns) &&
              static_cast<bool>(clocks.monotonic_time_ns),
          "headless_api_configuration_invalid",
          "clocks", core::ProblemKind::incomplete);
  return clocks;
}

const CanonicalValue &RequiredMember(const CanonicalValue &root,
                                     const std::string_view name) {
  const auto *value = root.find_object_member(name);
  Require(value != nullptr,
          "headless_source_invalid",
          std::string(name), core::ProblemKind::missing);
  return *value;
}

const CanonicalValue &RequiredSection(const CanonicalValue &runtime,
                                      const std::string_view name) {
  const auto &sections = RequiredMember(runtime, "sections");
  Require(sections.is_object(),
          "headless_source_invalid",
          "sections", core::ProblemKind::wrong_type);
  return RequiredMember(sections, name);
}

std::string RequiredString(const CanonicalValue &root,
                           const std::string_view name) {
  const auto *value =
      std::get_if<std::string>(&RequiredMember(root, name).storage());
  Require(value != nullptr && !value->empty(),
          "headless_source_invalid",
          std::string(name), core::ProblemKind::wrong_type);
  return *value;
}

std::uint64_t RequiredCounter(const CanonicalValue &root,
                              std::string_view name,
                              std::uint64_t minimum = 0U);

// A safe integer (at least `minimum`) of a previous-session fact.
bool PreviousSessionInteger(const CanonicalValue &value, const double minimum) {
  const auto *number = std::get_if<double>(&value.storage());
  return number != nullptr && std::isfinite(*number) && *number >= minimum &&
         std::floor(*number) == *number &&
         std::fabs(*number) <= static_cast<double>(kMaximumSafeInteger);
}

// A previous-session UTC time: nanoseconds since the epoch, written like
// every nonnegative int64 (the launcher converts its marker texts).
std::optional<std::int64_t> PreviousSessionUtcNs(const CanonicalValue &value) {
  try {
    return content_identity::parse_nonnegative_int64(value);
  } catch (const content_identity::CanonicalValueError &) {
    return std::nullopt;
  }
}

// A previous-session UTC time as the headline names it (ISO-8601 UTC,
// milliseconds, `Z`).
std::string PreviousSessionUtcText(const CanonicalValue &value) {
  const auto utc_ns = content_identity::parse_nonnegative_int64(value);
  const std::time_t seconds = utc_ns / 1000000000LL;
  std::tm parts{};
  static_cast<void>(::gmtime_r(&seconds, &parts));
  std::array<char, 64> output{};
  const auto count = std::snprintf(
      output.data(), output.size(), "%04d-%02d-%02dT%02d:%02d:%02d.%03lldZ",
      parts.tm_year + 1900, parts.tm_mon + 1, parts.tm_mday, parts.tm_hour,
      parts.tm_min, parts.tm_sec, static_cast<long long>(utc_ns % 1000000000LL / 1000000LL));
  return std::string(output.data(), static_cast<std::size_t>(count));
}

// The stop's History delivery failure (OD-589 (e)): its first typed cause,
// or null.
void ValidateHistoryDelivery(const CanonicalValue &delivery, const std::string &code) {
  if (delivery.is_null()) return;
  Require(delivery.is_object() && delivery.as_object().size() == 7U,
          code, "application_end.history_delivery", core::ProblemKind::unknown_member);
  const auto cause = RequiredString(delivery, "cause");
  const auto nullable_count = [&](const std::string_view name) {
    const auto &value = RequiredMember(delivery, name);
    return value.is_null() || PreviousSessionInteger(value, 0.0);
  };
  const auto nullable_text = [&](const std::string_view name) {
    const auto &value = RequiredMember(delivery, name);
    const auto *text = std::get_if<std::string>(&value.storage());
    return value.is_null() || (text != nullptr && !text->empty() && text->size() <= 64U &&
                               content_identity::is_utf8_nfc(*text));
  };
  const auto &error = RequiredMember(delivery, "error");
  Require((cause == "peer_exit" || cause == "chain_break" || cause == "writer_loss" ||
           cause == "forced" || cause == "host_final_export_failed") &&
              nullable_count("position") && nullable_count("expected_predecessor") &&
              nullable_count("received_predecessor") && nullable_text("role") &&
              nullable_text("forced_step") &&
              (error.is_null() ||
               (error.is_object() && error.find_object_member("code") != nullptr)),
          code, "application_end.history_delivery", core::ProblemKind::invalid_value);
}

// The v4 report's `application_end` (schema manyforge.application_end.v2, or
// the previous build's v1 without `history_delivery`): how the previous run
// ended, as the Manager recorded it, or null.
void ValidateApplicationEnd(const CanonicalValue &end, const std::string &code) {
  if (end.is_null()) return;
  Require(end.is_object(), code, "application_end", core::ProblemKind::mismatch);
  const auto schema = RequiredString(end, "schema_version");
  const bool v2 = schema == "manyforge.application_end.v2";
  Require((v2 && end.as_object().size() == 5U) ||
              (schema == "manyforge.application_end.v1" && end.as_object().size() == 4U),
          code,
          "application_end", core::ProblemKind::mismatch);
  if (v2) ValidateHistoryDelivery(RequiredMember(end, "history_delivery"), code);
  const auto ended_by = RequiredString(end, "ended_by");
  Require((ended_by == "process_exit" || ended_by == "stop_signal" ||
           ended_by == "shutdown_runtime" || ended_by == "manager_failure" ||
           ended_by == "execution_host_stream_lost" || ended_by == "urgent_link_lost") &&
               PreviousSessionUtcNs(RequiredMember(end, "ended_at_utc_ns")).has_value(),
          code,
          "application_end.ended_by", core::ProblemKind::invalid_value);
  // A process exit names its process; a lost host event stream may name the
  // execution host's exit its stop reaped (OD-518); every other ending names
  // none.
  const auto &process = RequiredMember(end, "process");
  const bool stream_lost = ended_by == "execution_host_stream_lost";
  Require(process.is_null() ? ended_by != "process_exit"
                            : ended_by == "process_exit" || stream_lost,
          code,
          "application_end.process", core::ProblemKind::mismatch);
  if (process.is_null()) return;
  Require(process.is_object() && process.as_object().size() == 5U,
          code,
          "application_end.process", core::ProblemKind::unknown_member);
  const auto role = RequiredString(process, "role");
  const auto nullable_integer = [&](const std::string_view name) {
    const auto &value = RequiredMember(process, name);
    return value.is_null() || PreviousSessionInteger(value, -static_cast<double>(kMaximumSafeInteger));
  };
  Require(role.size() <= 256U && content_identity::is_utf8_nfc(role) &&
              (!stream_lost || role == "execution_host") &&
              PreviousSessionInteger(RequiredMember(process, "pid"), 1.0) &&
              nullable_integer("exit_status") && nullable_integer("signal") &&
              std::holds_alternative<bool>(RequiredMember(process, "core_dumped").storage()),
          code,
          "application_end.process", core::ProblemKind::invalid_value);
}

// The v4 report's `archived_older_marker`: null, or the marker format of an
// older build's session the launcher archived at an upgrade.
bool PreviousSessionOlderMarker(const CanonicalValue &value) {
  if (value.is_null()) return true;
  constexpr std::string_view kPrefix = "manyforge.workbench_session.v";
  const auto *text = std::get_if<std::string>(&value.storage());
  return text != nullptr && text->size() <= 64U && text->size() > kPrefix.size() &&
         text->starts_with(kPrefix) &&
         std::all_of(text->begin() + static_cast<std::ptrdiff_t>(kPrefix.size()), text->end(),
                     [](char c) { return c >= '0' && c <= '9'; });
}

// The previous-session alarm's headline when the report names an older
// build's session archived at an upgrade (its marker format and archive),
// the process that ended the run (its role, pid, signal or exit status and
// time) or a Manager failure (its time).
std::optional<std::string> PreviousSessionEndMessage(const CanonicalValue &report) {
  constexpr std::string_view kKept =
      ". The cell started empty; nothing from the previous session was resumed."
      " Its records are kept; details in History.";
  const auto *older = report.find_object_member("archived_older_marker");
  if (older != nullptr && !older->is_null()) {
    return "ManyForge was upgraded: the previous session ran an older build (marker " +
           older->as_string() + ") and was archived to " +
           RequiredString(report, "archive_relative_path") +
           "; whether it closed correctly is unknown" + std::string(kKept);
  }
  const auto *end = report.find_object_member("application_end");
  if (end == nullptr || end->is_null()) return std::nullopt;
  if (RequiredString(*end, "ended_by") == "manager_failure") {
    return "ManyForge did not close correctly last time: the Manager failed at " +
           PreviousSessionUtcText(RequiredMember(*end, "ended_at_utc_ns")) + std::string(kKept);
  }
  if (RequiredString(*end, "ended_by") == "execution_host_stream_lost") {
    return "ManyForge did not close correctly last time: the execution host's "
           "event stream was lost at " +
           PreviousSessionUtcText(RequiredMember(*end, "ended_at_utc_ns")) + std::string(kKept);
  }
  if (RequiredMember(*end, "process").is_null()) return std::nullopt;
  const auto &process = RequiredMember(*end, "process");
  const auto integer = [&](const std::string_view name) {
    return std::to_string(static_cast<long long>(
        std::get<double>(RequiredMember(process, name).storage())));
  };
  std::string how = "ended";
  if (!RequiredMember(process, "signal").is_null()) {
    how = "was ended by signal " + integer("signal");
  } else if (!RequiredMember(process, "exit_status").is_null()) {
    how = "exited with status " + integer("exit_status");
  }
  if (RequiredMember(process, "core_dumped").as_bool()) how += " (core dumped)";
  return "ManyForge did not close correctly last time: " +
         RequiredString(process, "role") + " (pid " + integer("pid") + ") " + how +
         " at " + PreviousSessionUtcText(RequiredMember(*end, "ended_at_utc_ns")) + std::string(kKept);
}

// The v5 report's omittable members: `manager_exit` {exit_status, signal},
// `launch_failure` {code, external_text?} and `removed_files` {items (at most
// 64), count, warning?}. The number present.
std::size_t ValidatePreviousSessionLauncherFacts(const CanonicalValue &report,
                                                 const std::string &code) {
  const auto bounded = [](const CanonicalValue *value) {
    const auto *text = value == nullptr ? nullptr : std::get_if<std::string>(&value->storage());
    return text != nullptr && !text->empty() && text->size() <= 1024U &&
           content_identity::is_utf8_nfc(*text);
  };
  std::size_t present = 0U;
  if (const auto *exit = report.find_object_member("manager_exit")) {
    ++present;
    Require(exit->is_object() && exit->as_object().size() == 2U, code, "manager_exit",
            core::ProblemKind::cardinality);
    for (const auto *name : {"exit_status", "signal"}) {
      const auto &value = RequiredMember(*exit, name);
      Require(value.is_null() ||
                  PreviousSessionInteger(value, -static_cast<double>(kMaximumSafeInteger)),
              code, std::string("manager_exit.") + name, core::ProblemKind::invalid_value);
    }
  }
  if (const auto *failure = report.find_object_member("launch_failure")) {
    ++present;
    const auto *external =
        failure->is_object() ? failure->find_object_member("external_text") : nullptr;
    Require(failure->is_object() &&
                failure->as_object().size() == (external == nullptr ? 1U : 2U) &&
                bounded(failure->find_object_member("code")),
            code, "launch_failure", core::ProblemKind::invalid_value);
    // History's schema checks the text's own members when it is written.
    Require(external == nullptr || external->is_object(), code, "launch_failure.external_text",
            core::ProblemKind::wrong_type);
  }
  if (const auto *removed = report.find_object_member("removed_files")) {
    ++present;
    const auto *warning =
        removed->is_object() ? removed->find_object_member("warning") : nullptr;
    const auto *items = removed->is_object() ? removed->find_object_member("items") : nullptr;
    Require(items != nullptr && items->is_array() && items->as_array().size() <= 64U &&
                removed->as_object().size() == (warning == nullptr ? 2U : 3U) &&
                std::all_of(items->as_array().begin(), items->as_array().end(),
                            [&](const CanonicalValue &item) { return bounded(&item); }) &&
                PreviousSessionInteger(RequiredMember(*removed, "count"),
                                       static_cast<double>(items->as_array().size())) &&
                (warning == nullptr || bounded(warning)),
            code, "removed_files", core::ProblemKind::invalid_value);
  }
  return present;
}

HistorianEvent PreviousSessionReportEvent(const CanonicalValue &report) {
  constexpr auto code = "headless_previous_session_report_invalid";
  Require(report.is_object() &&
              (report.as_object().size() == 11U || report.as_object().size() >= 15U),
          code,
          "report", core::ProblemKind::cardinality);
  const auto text = [&](const std::string_view field) {
    const auto value = RequiredString(report, field);
    Require(value.size() <= 1024U && content_identity::is_utf8_nfc(value),
            code,
            std::string(field), core::ProblemKind::too_large);
    return value;
  };
  // v4 is current: v3, how the previous run ended (`application_end`), the
  // marker format of an older build's session archived at an upgrade
  // (`archived_older_marker`), its start and when the launcher wrote the
  // report.
  // A v2 report was written while the Scene still had a journal; one left
  // pending is filed as recorded, its "scene" family kept.
  const auto version = text("schema_version");
  const bool version2 = version == "manyforge.workbench_previous_session.v2";
  // v5 (OD-498 (b)): v4's members; the Program engine keeps no journal, so
  // the families are the Manager's and the Kernel's.
  const bool version5 = version == "manyforge.workbench_previous_session.v5";
  const bool version4 = version == "manyforge.workbench_previous_session.v4" || version5;
  Require(version == "manyforge.workbench_previous_session.v3" || version2 || version4,
          code,
          "schema_version", core::ProblemKind::version_unsupported);
  // v5's omittable members: how the Manager itself exited, why the launcher
  // could not start the application, the files it removed for room.
  const std::size_t optional_members =
      version5 ? ValidatePreviousSessionLauncherFacts(report, code) : 0U;
  Require(report.as_object().size() == (version4 ? 15U : 11U) + optional_members,
          code,
          "report", core::ProblemKind::cardinality);
  if (version4) {
    ValidateApplicationEnd(RequiredMember(report, "application_end"), code);
    Require(PreviousSessionOlderMarker(RequiredMember(report, "archived_older_marker")),
            code,
            "archived_older_marker", core::ProblemKind::invalid_value);
  }
  const auto session_id = text("session_id");
  Require(session_id.size() == 32U &&
              std::all_of(session_id.begin(), session_id.end(), [](char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
              }) &&
              text("archive_relative_path") == "previous-runs/" + session_id,
          code,
          "session_id", core::ProblemKind::mismatch);
  const auto shutdown = text("shutdown");
  const auto effects = text("effects");
  Require((shutdown == "clean" || shutdown == "unknown") &&
              (effects == "closed" || effects == "unresolved" || effects == "unknown") &&
              text("history_coverage") == "not_imported", code, "report", core::ProblemKind::invalid_value);
  static_cast<void>(text("message"));
  const auto &families = RequiredMember(report, "journal_families");
  std::vector<std::string_view> expected{"program_cycle", "manager", "kernel_operation"};
  if (version2) {
    expected.insert(expected.begin() + 1, "scene");
  }
  if (version5) {
    expected.erase(expected.begin());
  }
  Require(families.is_array() && families.as_array().size() == expected.size(),
          code,
          "journal_families", core::ProblemKind::cardinality);
  for (std::size_t i = 0U; i < expected.size(); ++i) {
    const auto *family = std::get_if<std::string>(&families.as_array()[i].storage());
    Require(family != nullptr && *family == expected[i],
            code,
            "journal_families[" + std::to_string(i) + "]", core::ProblemKind::invalid_value);
  }
  // The previous run's unfinished operations: the first 64 and their count,
  // each marked host_replaced; both null when the journal was unreadable.
  const auto &unfinished = RequiredMember(report, "unfinished_operations");
  const auto &unfinished_count =
      RequiredMember(report, "unfinished_operation_count");
  Require(unfinished.is_null() == unfinished_count.is_null(),
          code,
          "unfinished_operations", core::ProblemKind::mismatch);
  // The start the report describes, read from the previous run's Kernel
  // journal together with its operations: History files the report (and the
  // alarm rows that embed it) under that start.
  const auto &described_start = RequiredMember(report, "application_start_id");
  const auto *described_start_text = std::get_if<std::string>(&described_start.storage());
  Require(described_start.is_null() == unfinished.is_null() &&
              (described_start.is_null() ||
               (described_start_text != nullptr &&
                core::ParseApplicationStartId(*described_start_text).has_value())),
          code,
          "application_start_id", core::ProblemKind::mismatch);
  if (!unfinished.is_null()) {
    Require(unfinished.is_array() && unfinished.as_array().size() <= 64U,
            code,
            "unfinished_operations", core::ProblemKind::cardinality);
    for (const auto &row : unfinished.as_array()) {
      Require(row.is_object() && row.as_object().size() == 2U &&
                  RequiredString(row, "disposition") == "host_replaced",
              code,
              "unfinished_operations", core::ProblemKind::unknown_member);
      // The previous start's operation number (contract 1.5).
      const auto *operation =
          std::get_if<double>(&RequiredMember(row, "operation_id").storage());
      Require(operation != nullptr && std::isfinite(*operation) &&
                  *operation >= 1.0 && std::floor(*operation) == *operation &&
                  *operation <= static_cast<double>(kMaximumSafeInteger),
              code,
              "unfinished_operations.operation_id", core::ProblemKind::out_of_range);
    }
    Require(RequiredCounter(report, "unfinished_operation_count", 0U) >=
                unfinished.as_array().size(),
            code,
            "unfinished_operation_count", core::ProblemKind::cardinality);
  }
  // A v4 report is filed at the previous session's start (its UTC time; no
  // monotonic clock of that run applies), no time when the launcher could
  // not read it; earlier versions have no time. Both times are part of the
  // report file, so a repeated filing is an exact duplicate.
  std::optional<std::int64_t> occurred_at_utc_ns;
  if (version4) {
    const auto &started = RequiredMember(report, "started_at_utc_ns");
    if (!started.is_null()) occurred_at_utc_ns = PreviousSessionUtcNs(started);
    Require((started.is_null() || occurred_at_utc_ns.has_value()) &&
                PreviousSessionUtcNs(RequiredMember(report, "reported_at_utc_ns")).has_value(),
            code,
            "reported_at_utc_ns", core::ProblemKind::invalid_value);
  }
  return MakeHistorianEvent("manyforge.workbench", "previous_session_report", "INFO", 0,
                            occurred_at_utc_ns, report);
}

std::optional<std::string> OptionalStringMember(const CanonicalValue &root,
                                                const std::string_view name) {
  const auto &member = RequiredMember(root, name);
  if (std::holds_alternative<std::nullptr_t>(member.storage())) {
    return std::nullopt;
  }
  const auto *value = std::get_if<std::string>(&member.storage());
  Require(value != nullptr && !value->empty(),
          "headless_source_invalid",
          std::string(name), core::ProblemKind::wrong_type);
  return *value;
}

bool RequiredBool(const CanonicalValue &root, const std::string_view name) {
  const auto *value = std::get_if<bool>(&RequiredMember(root, name).storage());
  Require(value != nullptr,
          "headless_source_invalid",
          std::string(name), core::ProblemKind::wrong_type);
  return *value;
}

std::vector<std::string> StringArray(const CanonicalValue &root,
                                     const std::string_view name) {
  const auto *values =
      std::get_if<CanonicalValue::Array>(&RequiredMember(root, name).storage());
  Require(values != nullptr,
          "headless_source_invalid",
          std::string(name), core::ProblemKind::wrong_type);
  std::vector<std::string> result;
  result.reserve(values->size());
  for (const auto &value : *values) {
    const auto *text = std::get_if<std::string>(&value.storage());
    Require(text != nullptr && !text->empty(),
            "headless_source_invalid",
            std::string(name), core::ProblemKind::wrong_type);
    result.push_back(*text);
  }
  return result;
}

CanonicalValue StringArrayValue(const std::vector<std::string> &values) {
  CanonicalValue::Array result;
  result.reserve(values.size());
  for (const auto &value : values) {
    result.emplace_back(CanonicalValue(value));
  }
  return CanonicalValue(std::move(result));
}

CanonicalValue OptionalStringValue(const std::optional<std::string> &value) {
  return value.has_value() ? CanonicalValue(*value) : CanonicalValue(nullptr);
}

CanonicalValue Number(const std::uint64_t value, const std::string_view label) {
  Require(value <= kMaximumSafeInteger,
          "headless_value_invalid",
          std::string(label), core::ProblemKind::out_of_range);
  return CanonicalValue(static_cast<double>(value));
}

std::uint64_t RequiredCounter(const CanonicalValue &root,
                              const std::string_view name,
                              const std::uint64_t minimum) {
  const auto *value =
      std::get_if<double>(&RequiredMember(root, name).storage());
  Require(value != nullptr && std::isfinite(*value) &&
              *value >= static_cast<double>(minimum) &&
              std::floor(*value) == *value &&
              *value <= static_cast<double>(kMaximumSafeInteger),
          "headless_operation_event_invalid",
          std::string(name), core::ProblemKind::invalid_value);
  return static_cast<std::uint64_t>(*value);
}

std::int64_t JournalNonnegativeInt64(const CanonicalValue &value,
                                     const std::string_view path) {
  try {
    return content_identity::parse_nonnegative_int64(value);
  } catch (const content_identity::CanonicalValueError &) {
    CoreFail("headless_operation_event_invalid", std::string(path),
             core::ProblemKind::invalid_value);
  }
}

// A request key on the wire: exactly 32 lowercase hex (contract 1.4).
bool IsRequestKeyText(const std::string_view text) {
  return text.size() == 32U &&
         std::ranges::all_of(text, [](const char character) {
           return (character >= '0' && character <= '9') ||
                  (character >= 'a' && character <= 'f');
         });
}

const CanonicalValue::Array &RequiredArray(const CanonicalValue &root,
                                           const std::string_view name) {
  const auto *value =
      std::get_if<CanonicalValue::Array>(&RequiredMember(root, name).storage());
  Require(value != nullptr,
          "headless_operation_event_invalid",
          std::string(name), core::ProblemKind::wrong_type);
  return *value;
}

std::optional<std::string>
ManagerApplyTransitionId(const CanonicalValue &runtime) {
  const auto &manager = RequiredSection(runtime, "manager");
  const auto *payload = manager.find_object_member("payload");
  if (payload == nullptr || !payload->is_object()) {
    return std::nullopt;
  }
  const auto *apply = payload->find_object_member("apply");
  if (apply == nullptr || !apply->is_object()) {
    return std::nullopt;
  }
  const auto *records = apply->find_object_member("records");
  if (records == nullptr) {
    return std::nullopt;
  }
  const auto *rows = std::get_if<CanonicalValue::Array>(&records->storage());
  Require(rows != nullptr,
          "headless_source_invalid",
          "payload.apply.records", core::ProblemKind::wrong_type);
  std::optional<std::string> transition;
  const auto admitted_phase = [](const std::string_view phase) noexcept {
    return phase == "fence_held" ||
           phase == "runtime_convergence_pending" ||
           phase == "runtime_staged_ready" ||
           phase == "scene_stage_pending" || phase == "scene_staged" ||
           phase == "activation_selected" || phase == "scene_activated" ||
           phase == "private_materialized" ||
           phase == "command_surfaces_retired" ||
           phase == "active_bundle_published" ||
           phase == "scene_finalized" ||
           phase == "fence_release_pending";
  };
  for (const auto &row : *rows) {
    Require(row.is_object(),
            "headless_source_invalid",
            "payload.apply.records", core::ProblemKind::wrong_type);
    const auto *incomplete = row.find_object_member("incomplete");
    Require(incomplete != nullptr,
            "headless_source_invalid",
            "payload.apply.records.incomplete", core::ProblemKind::missing);
    const auto *pending = std::get_if<bool>(&incomplete->storage());
    Require(pending != nullptr,
            "headless_source_invalid",
            "payload.apply.records.incomplete", core::ProblemKind::wrong_type);
    if (!*pending || !admitted_phase(RequiredString(row, "phase"))) {
      continue;
    }
    const auto &fence = RequiredMember(row, "fence");
    const auto fence_state = RequiredString(fence, "state");
    if (fence_state != "held" && fence_state != "release_pending") {
      continue;
    }
    const auto &scope = RequiredMember(fence, "scope");
    std::set<std::string> affected_components;
    for (const auto &value :
         RequiredArray(scope, "controllable_component_ids")) {
      const auto *component_id = std::get_if<std::string>(&value.storage());
      Require(component_id != nullptr,
              "headless_source_invalid",
              "payload.apply.records.fence.scope.controllable_component_ids", core::ProblemKind::wrong_type);
      affected_components.insert(*component_id);
    }
    std::set<std::string> affected_units;
    const auto &active = RequiredMember(*payload, "active");
    const auto &graph = RequiredMember(active, "cell_graph");
    for (const auto &component :
         RequiredArray(graph, "controllable_components")) {
      if (!affected_components.contains(
              RequiredString(component, "controllable_component_id"))) {
        continue;
      }
      for (const auto &value : RequiredArray(component, "runtime_unit_ids")) {
        const auto *runtime_unit_id =
            std::get_if<std::string>(&value.storage());
        Require(runtime_unit_id != nullptr,
                "headless_source_invalid",
                "payload.active.cell_graph.controllable_components.runtime_unit_ids", core::ProblemKind::wrong_type);
        affected_units.insert(*runtime_unit_id);
      }
    }
    std::set<std::string> desired_units;
    const auto &manager_runtime = RequiredMember(*payload, "runtime");
    for (const auto &unit : RequiredArray(manager_runtime, "desired_units")) {
      desired_units.insert(RequiredString(unit, "runtime_unit_id"));
    }
    // An empty active cell has no predecessor components to map to runtime
    // units. It may still have a cell-level host runtime unit.
    const bool initializing_empty_cell =
        RequiredArray(graph, "controllable_components").empty() &&
        !affected_components.empty();
    std::set<std::string> active_units;
    for (const auto &unit : RequiredArray(graph, "runtime_units")) {
      active_units.insert(RequiredString(unit, "runtime_unit_id"));
    }
    // desired_units describes the active predecessor, not the candidate.
    if (initializing_empty_cell ? desired_units != active_units
                                : desired_units.empty() ||
                                      affected_units != desired_units) {
      continue;
    }
    Require(!transition.has_value(),
            "headless_source_invalid",
            "payload.apply.records", core::ProblemKind::duplicate);
    const auto generation = RequiredCounter(row, "apply_generation", 1U);
    transition = std::to_string(RequiredCounter(row, "apply_id", 1U)) + ":" +
                 std::to_string(generation);
  }
  return transition;
}


bool IsOperationFaultState(const std::string_view state) noexcept {
  return state == "failed" || state == "interrupted" ||
         state == "intervention_required";
}

bool IsNormalOperationTerminal(const std::string_view state) noexcept {
  return state == "completed" || state == "stopped" ||
         state == "cancelled_pre_dispatch";
}

void ValidateInterruptRuleStateProjection(const CanonicalValue &payload) {
  constexpr auto code = "headless_operation_event_invalid";
  const auto closed = [&](const CanonicalValue &value,
                          std::initializer_list<std::string_view> fields) {
    Require(value.is_object() && value.as_object().size() == fields.size(),
            code,
            "payload", core::ProblemKind::cardinality);
    for (const auto field : fields)
      Require(value.find_object_member(field) != nullptr,
              code,
              std::string(field), core::ProblemKind::missing);
  };
  const auto counter = [&](const CanonicalValue &value, std::string_view field) {
    const auto text = RequiredString(value, field);
    std::uint64_t result{};
    const auto parsed =
        std::from_chars(text.data(), text.data() + text.size(), result);
    Require(!text.empty() && text.front() != '0' &&
                parsed.ec == std::errc{} &&
                parsed.ptr == text.data() + text.size() && result != 0U,
            code,
            std::string(field), core::ProblemKind::invalid_value);
    return result;
  };
  const auto state = RequiredString(payload, "state");
  if (state == "unknown")
    closed(payload, {"catalog_generation",
                     "active_publication_generation", "retained_bundle_id",
                     "graph_revision", "rule_id", "state",
                     "triggering_acquisition", "unavailable_reason"});
  else
    closed(payload, {"catalog_generation",
                     "active_publication_generation", "retained_bundle_id",
                     "graph_revision", "rule_id", "state",
                     "triggering_acquisition"});
  const core::IoRuleStateContextDTO context{
      counter(payload, "catalog_generation"),
      core::ActiveBundlePublicationGeneration(
          RequiredCounter(payload, "active_publication_generation", 1U)),
      core::RetainedBundleId(RequiredString(payload, "retained_bundle_id")),
      core::GraphRevision(RequiredString(payload, "graph_revision"))};
  Require(state == "inactive" || state == "clear" || state == "tripped" ||
              state == "unknown",
          code,
          "state", core::ProblemKind::unsupported);
  const auto kind = state == "inactive" ? core::IoGlobalRuleState::kInactive
                  : state == "clear" ? core::IoGlobalRuleState::kClear
                  : state == "tripped" ? core::IoGlobalRuleState::kTripped
                                       : core::IoGlobalRuleState::kUnknown;
  core::IoRuleStateDTO rule{
      core::InterruptPolicyId(RequiredString(payload, "rule_id")), kind,
      std::nullopt};
  if (state == "unknown") {
    rule.unavailable_reason =
        StoredError(RequiredMember(payload, "unavailable_reason"),
                    "unavailable_reason", code);
  }
  const auto &acquired = RequiredMember(payload, "triggering_acquisition");
  if (!acquired.is_null()) {
    closed(acquired, {"source_id", "source_epoch", "source_sequence",
                      "source_cursor"});
    const auto &cursor = RequiredMember(acquired, "source_cursor");
    closed(cursor, {"catalog_generation", "source_id", "record_sequence"});
    rule.triggering_acquisition = core::IoRuleAcquisitionKeyDTO{
        core::InterruptSourceId(RequiredString(acquired, "source_id")),
        core::IoSourceIncarnation(RequiredString(acquired, "source_epoch")),
        counter(acquired, "source_sequence"),
        {counter(cursor, "catalog_generation"),
         core::InterruptSourceId(RequiredString(cursor, "source_id")),
         counter(cursor, "record_sequence")}};
  }
  Require(!core::io_rule_state_field_error(context, rule),
          code,
          "triggering_acquisition", core::ProblemKind::invalid_value);
}

std::string
OperationHistoryEventType(const std::string_view record_kind,
                          const CanonicalValue &payload) {
  if (record_kind == "interrupt_rule_state_changed") {
    return "interrupt_rule_state_changed";
  }
  if (record_kind == "active_tcp_changed" || record_kind == "data_exchange_finished" ||
      record_kind == "cell_latch_changed") {
    return std::string(record_kind);
  }
  if (record_kind == "io_anomaly_recorded") {
    return "io_anomaly_recorded";
  }
  if (record_kind == "operation_accepted") {
    return "operation_accepted";
  }
  if (record_kind == "stop_event_accepted") {
    return "stop_event_accepted";
  }
  if (record_kind == "stop_event_completed") {
    return "stop_event_completed";
  }
  if (record_kind == "runtime_scale_accepted") {
    return "runtime_scale_requested";
  }
  if (record_kind == "control_accepted") {
    return "operation_" +
           RequiredString(RequiredMember(payload, "result"), "control") +
           "_accepted";
  }
  if (record_kind == "state_observed") {
    const auto *intent = payload.find_object_member("intent");
    if (intent != nullptr &&
        intent->find_object_member("runtime_scale_observation") != nullptr &&
        RequiredBool(*intent, "runtime_scale_observation")) {
      return "runtime_scale_status_observed";
    }
  }
  const auto &state = RequiredMember(payload, "operation_state");
  return "operation_" + RequiredString(state, "state");
}

bool SectionFresh(const CanonicalValue &section) {
  return RequiredBool(section, "available") &&
         RequiredString(section, "freshness") == "fresh";
}

} // namespace

class HeadlessApiOwnerLock final {
public:
  explicit HeadlessApiOwnerLock(
      const std::filesystem::path &historian_directory) {
    auto lock_path = SqliteEventHistoryStore::DatabasePath(historian_directory);
    lock_path += ".headless-owner.lock";
    const int descriptor =
        ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW,
               S_IRUSR | S_IWUSR);
    if (descriptor < 0) {
      auto failure = core::MakeError("headless_owner_lock_unavailable",
                                     core::ErrorReason::open);
      core::SetExternalText(
          failure, std::system_error(errno, std::generic_category()).what());
      throw OperatorAlarmError(std::move(failure));
    }
    struct stat status {};
    if (::fstat(descriptor, &status) != 0 || !S_ISREG(status.st_mode) ||
        status.st_uid != ::geteuid()) {
      static_cast<void>(::close(descriptor));
      Fail("headless_owner_lock_unavailable");
    }
    if (::flock(descriptor, LOCK_EX | LOCK_NB) != 0) {
      const int error = errno;
      static_cast<void>(::close(descriptor));
      if (error == EWOULDBLOCK || error == EAGAIN) {
        Fail("headless_owner_conflict");
      }
      auto failure = core::MakeError("headless_owner_lock_unavailable",
                                     core::ErrorReason::acquire);
      core::SetExternalText(
          failure, std::system_error(error, std::generic_category()).what());
      throw OperatorAlarmError(std::move(failure));
    }
    descriptor_ = descriptor;
  }

  ~HeadlessApiOwnerLock() {
    if (descriptor_ >= 0) {
      static_cast<void>(::close(descriptor_));
    }
  }

  HeadlessApiOwnerLock(const HeadlessApiOwnerLock &) = delete;
  HeadlessApiOwnerLock &operator=(const HeadlessApiOwnerLock &) = delete;

private:
  int descriptor_{-1};
};

HeadlessApiCoreClocks ProductionHeadlessApiClocks() {
  const auto monotonic_origin =
      std::make_shared<std::chrono::steady_clock::time_point>(
          std::chrono::steady_clock::now());
  return {
      []() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
      },
      [monotonic_origin]() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now() - *monotonic_origin)
            .count();
      },
  };
}

class HeadlessApiCore::PackageRootDescriptor final {
public:
  explicit PackageRootDescriptor(const std::filesystem::path &package_root) {
    descriptor_ = ::open(package_root.c_str(),
                         O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor_ < 0) {
      throw std::system_error(errno, std::generic_category(),
                              "open Headless package root");
    }
  }

  ~PackageRootDescriptor() {
    if (descriptor_ >= 0) {
      static_cast<void>(::close(descriptor_));
    }
  }

  PackageRootDescriptor(const PackageRootDescriptor &) = delete;
  PackageRootDescriptor &operator=(const PackageRootDescriptor &) = delete;

  [[nodiscard]] std::filesystem::path root() const {
    return std::filesystem::path("/proc/self/fd") / std::to_string(descriptor_);
  }

private:
  int descriptor_{-1};
};

struct HeadlessApiCore::PublicationProductMissing final {
  enum class Kind { kViewerModel, kSourceModel };
  std::shared_ptr<const AppliedRunStart> run;
  Kind kind;
};

struct HeadlessApiCore::PublicationProduct final {
  std::shared_ptr<const AppliedRunStart> run;
  PublicationProductMissing::Kind kind;
  std::shared_ptr<const deployment::VerifiedRetainedViewerModel> viewer_model;
  std::optional<CanonicalValue> source_model;
  /// The product's refusal, as its read answers it.
  std::exception_ptr error;
};

struct HeadlessApiCore::PublicationAssets final {
  std::shared_ptr<const AppliedRunStart> run;
  std::optional<PublicationProduct> viewer_model;
  std::optional<PublicationProduct> source_model;
  std::optional<CanonicalValue> assistant_mode_index;
  std::map<std::string, CanonicalValue> assistant_mode_projections;
};

HeadlessApiCore::HeadlessApiCore(HeadlessApiCoreConfig config,
                                 HeadlessApiCoreClocks clocks)
    : config_(ValidateConfig(std::move(config))),
      clocks_(ResolveClocks(std::move(clocks))),
      owner_lock_(std::make_unique<HeadlessApiOwnerLock>(
          config_.historian_directory)),
      package_root_descriptor_(
          std::make_unique<PackageRootDescriptor>(config_.install_root)),
      // Traversal stays anchored through the retained procfd root.
      applied_projection_(AppliedProgramProjectionConfig{
          package_root_descriptor_->root(), config_.artifact_root,
          config_.node_catalog_path, config_.node_environment_manifest_path,
          config_.cell_id, config_.owner_id, config_.application_start_id}),
      retained_model_map_source_(package_root_descriptor_->root(),
                                 config_.artifact_root),
      source_model_projection_(package_root_descriptor_->root(),
                               config_.artifact_root),
      viewer_model_source_(package_root_descriptor_->root(),
                           config_.artifact_root),
      // History is the Manager's (S1.10b, OD-416 D4).
      history_store_(config_.history_store_for_test
                         ? config_.history_store_for_test()
                         : std::shared_ptr<IRetainedHistoryStore>(
                               std::make_shared<RemoteEventHistoryStore>(
                                   config_.history_socket_root,
                                   error_references_.writer_epoch()))),
      history_written_at_open_(
          history_store_->OpenOperationWrites(config_.application_start_id)),
      historian_(history_store_, config_.historian_queue_capacity),
      manager_status_(config_.cell_id,
                      config_.freshness_policy.manager_silence_ns,
                      clocks_.monotonic_time_ns),
      runtime_aggregator_(manager_status_, config_.owner_id + ".projection",
                          config_.application_start_id,
                          clocks_.monotonic_time_ns),
      alarm_owner_(OperatorAlarmCatalog::Load(config_.alarm_catalog_path),
                   config_.cell_id, config_.owner_id + ".alarm",
                   config_.application_start_id,
                   // The host boot the Kernel checks attention against.
                   manyforge::core::ReadHostBootStamp().boot_id,
                   clocks_.monotonic_time_ns, clocks_.wall_time_ns,
                   // Headless currently owns operation and runtime-health
                   // alarm adapters.  Scene-initialization faults use the
                   // runtime-health adapter. The scene-domain carried-object
                   // alarm is optional for reconciliation.
                   {"motion", "runtime_health"}),
      runtime_health_adapter_{
          config_.owner_id + ".runtime-health-adapter",
          "runtime_health",
          "manyforge.alarm_adapter.runtime_health_condition",
          {},
          0U,
          0U,
          {},
          std::nullopt,
      },
      runtime_fault_adapter_{
          config_.owner_id + ".runtime-fault-adapter",
          "runtime_health",
          "manyforge.alarm_adapter.runtime_fault_condition",
          {}, 0U, 0U, {}, std::nullopt,
      },
      component_fault_adapter_{
          config_.owner_id + ".component-fault-adapter", "runtime_health",
          "manyforge.alarm_adapter.runtime_health_condition",
          {}, 0U, 0U, {}, std::nullopt,
      },
      data_exchange_occurrence_adapter_{
          config_.owner_id + ".data-exchange-occurrences", "runtime_health",
          "manyforge.alarm_adapter.runtime_fault_condition",
          {}, 0U, 0U, {}, std::nullopt,
      },
      scene_adapter_{
          config_.owner_id + ".scene-initialization-adapter",
          "runtime_health",
          "manyforge.alarm_adapter.runtime_health_condition",
          {},
          0U,
          0U,
          {},
          std::nullopt,
      },
      scene_pose_adapter_{
          config_.owner_id + ".scene-carried-object-adapter", "scene",
          "manyforge.alarm_adapter.runtime_scene_condition", {}, 0U, 0U, {},
          std::nullopt},
      operation_adapter_{
          config_.owner_id + ".operation-condition-adapter",
          "motion",
          "manyforge.alarm_adapter.kernel_condition",
          {},
          0U,
          0U,
          {},
          std::nullopt,
      },
      program_failure_adapter_{
          config_.owner_id + ".program-failure-adapter", "motion",
          "manyforge.alarm_adapter.program_condition", {}, 0U, 0U, {}, std::nullopt},
      alarm_scope_adapter_{
          config_.owner_id + ".alarm-scope-adapter",
          "runtime_health",
          "manyforge.alarm_adapter.runtime_health_condition",
          {},
          0U,
          0U,
          {},
          std::nullopt,
      },
      workbench_session_adapter_{config_.owner_id + ".workbench-session-adapter",
                                 "runtime_health",
                                 "manyforge.alarm_adapter.workbench_session_condition",
                                 {}, 0U, 0U, {}, std::nullopt},
      history_loss_adapter_{config_.owner_id + ".history-loss-adapter",
                            "runtime_health",
                            "manyforge.alarm_adapter.runtime_health_condition",
                            {}, 0U, 0U, {}, std::nullopt},
      disk_records_adapter_{config_.owner_id + ".disk-records-adapter",
                            "runtime_health",
                            "manyforge.alarm_adapter.runtime_health_condition",
                            {}, 0U, 0U, {}, std::nullopt},
      manager_fault_adapter_{config_.owner_id + ".manager-fault-adapter",
                             "runtime_health",
                             "manyforge.alarm_adapter.runtime_health_condition",
                             {}, 0U, 0U, {}, std::nullopt},
      io_anomaly_adapter_{config_.owner_id + ".io-anomaly-adapter",
                          "runtime_health",
                          "manyforge.alarm_adapter.runtime_health_condition",
                          {}, 0U, 0U, {}, std::nullopt} {
  // OD-589 (c): the operation chain resumes at the Manager's W (the
  // execution events pump starts after it); before any operation record.
  if (history_written_at_open_.has_value())
    historian_.SeedOperationChain(*history_written_at_open_);
  RegisterAdapterEpochLocked(runtime_health_adapter_,
                             config_.application_start_id + ".runtime-health");
  // The retained refusals are this owner's own state and start empty, so the
  // alarm-scope source is complete from its first epoch.
  RegisterAdapterEpochLocked(alarm_scope_adapter_,
                             config_.application_start_id + ".alarm-scope");
  alarm_owner_.CompleteSourceSnapshot(alarm_scope_adapter_.source_id,
                                      alarm_scope_adapter_.source_epoch,
                                      AlarmConditionQuality::kGood);
  // History's loss state is this process's own and starts without loss.
  RegisterAdapterEpochLocked(history_loss_adapter_,
                             config_.application_start_id + ".history-loss");
  alarm_owner_.CompleteSourceSnapshot(history_loss_adapter_.source_id,
                                      history_loss_adapter_.source_epoch,
                                      AlarmConditionQuality::kGood);
  // The disk check is this process's own and starts with the condition absent.
  RegisterAdapterEpochLocked(disk_records_adapter_,
                             config_.application_start_id + ".disk-records");
  alarm_owner_.CompleteSourceSnapshot(disk_records_adapter_.source_id,
                                      disk_records_adapter_.source_epoch,
                                      AlarmConditionQuality::kGood);
  // The Manager's fault (OD-529) starts absent; this start's Manager raises it.
  RegisterAdapterEpochLocked(manager_fault_adapter_,
                             config_.application_start_id + ".manager-fault");
  alarm_owner_.CompleteSourceSnapshot(manager_fault_adapter_.source_id,
                                      manager_fault_adapter_.source_epoch,
                                      AlarmConditionQuality::kGood);
  // The I/O anomaly alarms are their own source (OD-579 (9)): each occurrence
  // is raised and returned at once, so the source holds none from its start.
  RegisterAdapterEpochLocked(io_anomaly_adapter_,
                             config_.application_start_id + ".io-anomaly");
  alarm_owner_.CompleteSourceSnapshot(io_anomaly_adapter_.source_id,
                                      io_anomaly_adapter_.source_epoch,
                                      AlarmConditionQuality::kGood);
  // One clock anchor per start: Headless's event clock, the host's raw
  // CLOCK_MONOTONIC (the Kernel's and Runner's clock) and UTC, read back to
  // back, so this start's rows can be ordered against theirs.
  const auto owner_monotonic_ns = clocks_.monotonic_time_ns();
  timespec raw{};
  static_cast<void>(::clock_gettime(CLOCK_MONOTONIC, &raw));
  const auto utc_ns = clocks_.wall_time_ns();
  const auto clock_owner = "headless:" + config_.application_start_id;
  static_cast<void>(historian_.TryEnqueue(MakeHistorianEvent(
      "manyforge.headless", "clock_anchor", "INFO", owner_monotonic_ns, utc_ns,
      CanonicalValue(CanonicalValue::Object{
          {"clock_owner", CanonicalValue(clock_owner)},
          {"code", CanonicalValue(std::string(
                       manyforge::core::event_codes::kHistoryClockAnchor.token))},
          {"owner_monotonic_ns",
           content_identity::nonnegative_int64_value(owner_monotonic_ns)},
          {"raw_monotonic_ns",
           content_identity::nonnegative_int64_value(
               static_cast<std::int64_t>(raw.tv_sec) * 1000000000LL +
               raw.tv_nsec)},
          {"utc_ns", content_identity::nonnegative_int64_value(utc_ns)}}))));
}

HeadlessApiCore::~HeadlessApiCore() {
  try {
    Shutdown();
  } catch (...) {
  }
}

CanonicalValue
HeadlessApiCore::ObserveProgramFailureCondition(CanonicalValue condition) {
  constexpr std::string_view definition = "manyforge.program.operation_failure";
  const std::string code = "headless_program_failure_condition_invalid";
  try {
    Require(condition.is_object() && condition.as_object().size() == 10U,
            code,
            "condition", core::ProblemKind::unknown_member);
    const auto text = [&](const CanonicalValue &object, std::string_view name,
                          std::size_t maximum) {
      const auto *encoded =
          std::get_if<std::string>(&RequiredMember(object, name).storage());
      Require(encoded != nullptr, code, std::string(name), core::ProblemKind::wrong_type);
      const auto &value = *encoded;
      Require(!value.empty() && value.size() <= maximum &&
                  content_identity::is_utf8_nfc(value),
              code,
              std::string(name), core::ProblemKind::too_large);
      return value;
    };
    Require(text(condition, "schema_version", 128U) ==
                "manyforge.program_failure_condition.v3",
            code,
            "schema_version", core::ProblemKind::version_unsupported);
    // The runner's conditions are one source for the whole start (its
    // owner is the role `program_runner` with this start's `A`, 1.16.4).
    const auto &epoch = config_.application_start_id;
    const auto run = RequiredCounter(condition, "program_run_id", 1U);
    const auto control_revision =
        RequiredCounter(condition, "execution_control_revision", 1U);
    const auto run_revision = RequiredCounter(condition, "run_revision", 1U);
    const auto state = text(condition, "state", 16U);
    Require(state == "active" || state == "clear" || state == "unknown",
            code,
            "state", core::ProblemKind::unsupported);
    const auto &occurrence = RequiredMember(condition, "occurrence");
    const auto &operation = RequiredMember(condition, "operation");
    const auto &failure = RequiredMember(condition, "failure");
    Require(occurrence.is_object() && occurrence.as_object().size() == 3U,
            code,
            "occurrence", core::ProblemKind::unknown_member);
    Require(operation.is_object() && operation.as_object().size() == 2U,
            code,
            "operation", core::ProblemKind::unknown_member);
    // The run owner's typed error whole (C19): the alarm keeps it, and the
    // History summary reads it as an error (event_historian.cpp).
    static_cast<void>(StoredError(failure, "failure", code));
    const auto node = text(occurrence, "node_instance_id", 128U);
    const auto attempt = RequiredCounter(occurrence, "node_attempt_id", 1U);
    Require(node.find('\0') == std::string::npos,
            code,
            "occurrence.node_instance_id", core::ProblemKind::invalid_identifier);
    const auto facing_revision =
        RequiredCounter(occurrence, "operator_facing_run_revision", 1U);
    Require(run_revision >= facing_revision,
            code,
            "occurrence.operator_facing_run_revision", core::ProblemKind::mismatch);
    const auto operation_id = RequiredCounter(operation, "operation_id", 1U);
    const auto operation_revision =
        RequiredCounter(operation, "operation_revision", 1U);
    // OD-457: a clear an accepted operator command caused names that
    // command's caller, who acknowledges this exact activation with it.
    std::optional<AlarmCallerAttribution> resolved_by;
    if (const auto &caller = RequiredMember(condition, "resolved_by");
        !caller.is_null()) {
      // The one History caller: four members always, three only when known.
      Require(state == "clear" && caller.is_object() &&
                  caller.as_object().size() >= 4U &&
                  caller.as_object().size() <= 7U,
              code,
              "resolved_by", core::ProblemKind::unknown_member);
      for (const auto &[name, member] : caller.as_object()) {
        static_cast<void>(member);
        Require(name == "request_key" || name == "source_label" ||
                    name == "transport" || name == "assurance" ||
                    name == "principal_id" || name == "client_address" ||
                    name == "request_id",
                code, "resolved_by." + name, core::ProblemKind::unknown_member);
      }
      const auto optional_text = [&](const std::string_view name)
          -> std::optional<std::string> {
        return caller.find_object_member(name) == nullptr
                   ? std::nullopt
                   : std::optional<std::string>(text(caller, name, 256U));
      };
      resolved_by = AlarmCallerAttribution{
          text(caller, "request_key", 32U), text(caller, "source_label", 256U),
          text(caller, "transport", 256U), text(caller, "assurance", 256U),
          optional_text("principal_id"), optional_text("client_address"),
          optional_text("request_id")};
      ValidateAlarmCallerAttribution(*resolved_by);
    }
    auto resources = StringArray(condition, "resource_ids");
    Require(!resources.empty() &&
            resources.size() <= kMaximumAlarmSubjectResources &&
            std::is_sorted(resources.begin(), resources.end()) &&
            std::adjacent_find(resources.begin(), resources.end()) ==
                resources.end(),
        code,
        "resource_ids", core::ProblemKind::invalid_value);
    for (const auto &resource : resources)
      Require(!resource.empty() && resource.size() <= 1024U &&
                  content_identity::is_utf8_nfc(resource),
              code,
              "resource_ids", core::ProblemKind::invalid_value);
    // Only the accepted internal Run source supplies operation applicability.
    // Resource IDs scope that operation; they do not classify a logic failure.
    const auto origin = CanonicalValue(CanonicalValue::Object{
        {"program_run_id", Number(run, "program_run_id")},
        {"occurrence", occurrence},
        {"operation", operation}});
    const auto tracking_id = content_identity::framed_sha256(
        "manyforge-program-operation-failure", "v1", origin);
    const AlarmSubject subject{"program_operation", tracking_id, resources};
    const CanonicalValue details(
        CanonicalValue::Object{{"failure", failure},
                               {"node_instance_id", CanonicalValue(node)},
                               {"node_attempt_id",
                                Number(attempt, "node_attempt_id")}});
    CanonicalValue correlations(CanonicalValue::Object{
        {"program_run_id", Number(run, "program_run_id")},
        {"operation_id", Number(operation_id, "operation_id")},
        {"operation_revision",
         Number(operation_revision, "operation_revision")},
        {"operator_facing_run_revision",
         Number(facing_revision, "operator_facing_run_revision")}});
    std::lock_guard lock(mutex_);
    Require(!shutdown_, "headless_api_closed");
    const auto response = [](std::string status, bool changed) {
      return CanonicalValue(CanonicalValue::Object{
          {"schema_version",
           CanonicalValue("manyforge.program_failure_observation.v1")},
          {"status", CanonicalValue(std::move(status))},
          {"changed", CanonicalValue(changed)}});
    };
    if (state != "active" && program_failure_adapter_.source_epoch != epoch)
      return response("stale", false);
    if (program_failure_adapter_.source_epoch == epoch &&
        (control_revision < program_failure_control_revision_ ||
         (run == program_failure_run_id_ &&
          run_revision < program_failure_run_revision_)))
      return response("stale", false);
    const auto before = alarm_owner_.MotionAttentionProjection()->generation;
    if (program_failure_adapter_.source_epoch != epoch) {
      RegisterAdapterEpochLocked(program_failure_adapter_, epoch);
      program_failure_control_revision_ = 0U;
      program_failure_run_revision_ = 0U;
      program_failure_run_id_ = 0U;
    }
    Require(control_revision != program_failure_control_revision_ ||
                program_failure_run_id_ == 0U ||
                program_failure_run_id_ == run,
            code,
            "execution_control_revision", core::ProblemKind::mismatch);
    if (state == "unknown") {
      program_failure_control_revision_ = control_revision;
      program_failure_run_revision_ = run_revision;
      program_failure_run_id_ = run;
      alarm_owner_.MarkSourceQualityUnknown(program_failure_adapter_.source_id,
                                            epoch);
      return response("observed",
                      alarm_owner_.MotionAttentionProjection()->generation !=
                          before);
    }
    const bool active = state == "active";
    const auto point = alarm_owner_.ConditionPoint(definition, subject);
    const auto refused_key = std::string(definition) + '\n' + tracking_id;
    const auto refused = refused_operation_conditions_.find(refused_key);
    const auto origin_control_revision =
        point && point->record
            ? RequiredCounter(point->record->correlations,
                              "condition_control_revision", 1U)
        : refused != refused_operation_conditions_.end()
            ? RequiredCounter(refused->second.update.correlations,
                              "condition_control_revision", 1U)
            : control_revision;
    auto correlation_fields = correlations.as_object();
    correlation_fields.emplace_back(
        "condition_control_revision",
        Number(origin_control_revision, "condition_control_revision"));
    correlations = CanonicalValue(std::move(correlation_fields));
    if (!active &&
        ((point && point->record && IsActive(point->record->lifecycle_state)) ||
         refused != refused_operation_conditions_.end()))
      Require(control_revision > origin_control_revision,
              code,
              "execution_control_revision", core::ProblemKind::mismatch);
    bool duplicate = false;
    if (point) {
      if (!point->record) {
        // A resolved occurrence cannot be resurrected by a delayed active fact.
        if (active && point->activation_count != 0U)
          return response("stale", false);
        duplicate = !active;
      } else {
        const auto &record = *point->record;
        Require(record.details == details &&
                    record.correlations == correlations,
                code,
                "correlations", core::ProblemKind::mismatch);
        duplicate = IsActive(record.lifecycle_state) == active;
        if (active && !IsActive(record.lifecycle_state))
          return response("stale", false);
      }
    }
    if (refused != refused_operation_conditions_.end()) {
      Require(refused->second.update.details == details &&
                  refused->second.update.correlations == correlations,
              code,
              "correlations", core::ProblemKind::mismatch);
      duplicate = active;
      if (!active)
        ForgetRefusedOperationConditionLocked(definition, tracking_id);
    }
    if (!active && !point)
      duplicate = true; // Never create a condition merely to clear it.
    if (!duplicate) {
      Require(program_failure_adapter_.source_sequence < kMaximumSafeInteger,
              "headless_adapter_sequence_exhausted");
      AlarmConditionUpdate update{std::string(definition),
                                  subject,
                                  active,
                                  program_failure_adapter_.source_id,
                                  epoch,
                                  ++program_failure_adapter_.source_sequence,
                                  clocks_.monotonic_time_ns(),
                                  clocks_.wall_time_ns(),
                                  AlarmConditionQuality::kGood,
                                  CanonicalValue(CanonicalValue::Object{}),
                                  details,
                                  {},
                                  correlations};
      if (const auto mutation = SubmitOperationConditionLocked(
              std::move(update), OperationConditionKind::kProgramFailure,
              tracking_id)) {
        static_cast<void>(DeliverFactsLocked(mutation->lifecycle_facts));
        // OD-457: the operator's release acknowledges the activation it
        // just returned, at the record revision this clear left; one that
        // was already acknowledged has left the live set.
        if (resolved_by.has_value() && mutation->status == "returned" &&
            !mutation->records.empty() &&
            mutation->records.front().lifecycle_state ==
                AlarmLifecycleState::kReturnedUnacknowledged) {
          const auto &returned = mutation->records.front();
          const auto acknowledged = alarm_owner_.Acknowledge(
              returned.condition_id, returned.activation_id,
              returned.record_revision, *resolved_by, std::nullopt, true);
          static_cast<void>(DeliverFactsLocked(acknowledged.lifecycle_facts));
        }
      }
    }
    program_failure_control_revision_ = control_revision;
    program_failure_run_revision_ = run_revision;
    program_failure_run_id_ = run;
    alarm_owner_.CompleteSourceSnapshot(program_failure_adapter_.source_id,
                                        epoch, AlarmConditionQuality::kGood);
    return response(duplicate ? "duplicate" : "observed",
                    alarm_owner_.MotionAttentionProjection()->generation !=
                        before);
  } catch (const OperatorAlarmError &) {
    // An invalid current source is UNKNOWN, never a cause-clear observation.
    std::lock_guard lock(mutex_);
    if (!program_failure_adapter_.source_epoch.empty())
      alarm_owner_.MarkSourceQualityUnknown(
          program_failure_adapter_.source_id,
          program_failure_adapter_.source_epoch);
    throw;
  }
}
CanonicalValue HeadlessApiCore::ObserveRuntimeFaultConditions(
    CanonicalValue current_runtime_faults) {
  constexpr auto code = "headless_runtime_fault_invalid";
  const auto text = [&](const CanonicalValue &value, const std::string_view key,
                        const std::size_t maximum) {
    const auto result = RequiredString(value, key);
    Require(!result.empty() && result.size() <= maximum &&
                content_identity::is_utf8_nfc(result),
            code,
            std::string(key), core::ProblemKind::too_large);
    return result;
  };
  const auto closed = [&](const CanonicalValue &value,
                          std::initializer_list<std::string_view> keys) {
    Require(value.is_object() && value.as_object().size() == keys.size(),
            code,
            "runtime_faults", core::ProblemKind::cardinality);
    for (const auto key : keys)
      Require(value.find_object_member(key) != nullptr,
              code,
              std::string(key), core::ProblemKind::missing);
  };
  closed(current_runtime_faults, {"operation_journal_write_fault",
                                  "program_runner_loss", "kernel_internal_fault"});
  Require(content_identity::canonical_json(current_runtime_faults).size() <=
              kMaximumRuntimeFaultSnapshotBytes,
          code,
          "runtime_faults", core::ProblemKind::too_large);
  // Validate the complete snapshot before submitting either condition.
  for (const auto kind : {"operation_journal_write_fault",
                          "program_runner_loss", "kernel_internal_fault"}) {
    const auto &fact = RequiredMember(current_runtime_faults, kind);
    if (fact.is_null())
      continue;
    if (std::string_view(kind) == "operation_journal_write_fault") {
      closed(fact, {"write_kind", "error", "operation_id",
                    "operation_revision", "request_key", "program_run_id",
                    "execution_scope", "queue_full"});
      static_cast<void>(text(fact, "write_kind", 64U));
      // OD-215: the queue's "full" level, read by the disk check from the
      // event pump; not part of this alarm's facts.
      Require(RequiredMember(fact, "queue_full").is_bool(),
              code,
              std::string(kind) + ".queue_full", core::ProblemKind::wrong_type);
      // The journal write's typed error, whole (OD-516 (3.2)).
      static_cast<void>(StoredError(RequiredMember(fact, "error"),
                                    std::string(kind) + ".error", code));
      for (const auto key : {"operation_id", "program_run_id"})
        if (!RequiredMember(fact, key).is_null())
          static_cast<void>(RequiredCounter(fact, key, 1U));
      if (!RequiredMember(fact, "request_key").is_null())
        Require(IsRequestKeyText(RequiredString(fact, "request_key")),
                code,
                std::string(kind) + ".request_key", core::ProblemKind::invalid_value);
      if (!RequiredMember(fact, "operation_revision").is_null())
        static_cast<void>(RequiredCounter(fact, "operation_revision", 1U));
      const auto &scope = RequiredMember(fact, "execution_scope");
      if (!scope.is_null()) {
        closed(scope, {"node_instance_id", "node_attempt_id"});
        static_cast<void>(text(scope, "node_instance_id", 128U));
        static_cast<void>(RequiredCounter(scope, "node_attempt_id", 1U));
      }
    } else if (std::string_view(kind) == "kernel_internal_fault") {
      // Its containment is a Halt, which cannot be refused (stop state model).
      // `error`: the first cause whole (a host that has it sends it).
      if (const auto *error = fact.find_object_member("error")) {
        closed(fact, {"reason", "later_count", "error"});
        static_cast<void>(StoredError(*error, "kernel_internal_fault.error", code));
      } else {
        closed(fact, {"reason", "later_count"});
      }
      static_cast<void>(text(fact, "reason", 128U));
      static_cast<void>(RequiredCounter(fact, "later_count", 0U));
    } else {
      closed(fact, {"application_start_id", "established_cycle",
                    "failure_predicate", "error"});
      static_cast<void>(text(fact, "application_start_id", 16U));
      const auto predicate = text(fact, "failure_predicate", 128U);
      Require(predicate == "program_runner_liveness_probe" ||
                  predicate == "program_runner_liveness_renewal" ||
                  predicate == "program_runner_reconciliation_renewal" ||
                  predicate == "program_runner_fault",
              code,
              std::string(kind) + ".failure_predicate", core::ProblemKind::unsupported);
      // Every Runner loss is typed: a Runner fault carries its own error, a
      // lost contact `program_runner_contact_lost` (OD-296 (a), OD-516 (3.2)).
      const auto loss_error = StoredError(RequiredMember(fact, "error"),
                                          std::string(kind) + ".error", code);
      Require((predicate == "program_runner_fault") !=
                  (loss_error.code == manyforge::core::kProgramRunnerContactLostCode),
              code,
              std::string(kind) + ".error.code", core::ProblemKind::mismatch);
      const auto &cycle = RequiredMember(fact, "established_cycle");
      closed(cycle, {"cycle_generation", "state", "program_run_id",
                     "cycle_claim_generation",
                     "terminal_or_settlement_reference", "accepted_reset"});
      static_cast<void>(RequiredCounter(cycle, "program_run_id", 1U));
      static_cast<void>(RequiredCounter(cycle, "cycle_generation", 1U));
      static_cast<void>(RequiredCounter(cycle, "cycle_claim_generation", 1U));
      const auto state = RequiredString(cycle, "state");
      Require((state == "starting" || state == "running" || state == "stopping") &&
              RequiredMember(cycle, "accepted_reset").is_null() &&
              RequiredMember(cycle, "terminal_or_settlement_reference")
                  .is_null(),
          code,
          std::string(kind) + ".established_cycle.state", core::ProblemKind::unsupported);
    }
  }
  std::lock_guard lock(mutex_);
  Require(!shutdown_, "headless_api_closed");
  bool changed = false;
  for (const auto kind : {"operation_journal_write_fault",
                          "program_runner_loss", "kernel_internal_fault"}) {
    const auto &fact = RequiredMember(current_runtime_faults, kind);
    // The Runner loss and the journal write fault follow the Kernel's current
    // fact: they clear when it is null. The internal fault stays raised.
    if (fact.is_null() && active_runtime_fault_kinds_.contains(kind) &&
        std::string_view(kind) != "kernel_internal_fault") {
      const auto mutation = SubmitAdapterUpdateLocked(
          runtime_fault_adapter_, "manyforge.runtime." + std::string(kind),
          AlarmSubject{"cell", config_.cell_id, {}}, false,
          CanonicalValue(CanonicalValue::Object{}),
          CanonicalValue(CanonicalValue::Object{}));
      static_cast<void>(DeliverFactsLocked(mutation.lifecycle_facts));
      active_runtime_fault_kinds_.erase(std::string(kind));
      changed = true;
      alarm_owner_.CompleteSourceSnapshot(runtime_fault_adapter_.source_id,
                                          runtime_fault_adapter_.source_epoch,
                                          AlarmConditionQuality::kGood);
      continue;
    }
    if (fact.is_null() || active_runtime_fault_kinds_.contains(kind))
      continue;
    RegisterAdapterEpochLocked(runtime_fault_adapter_,
                               config_.application_start_id + ".runtime-faults");
    // Keep exact attribution while respecting the existing 32 KiB details
    // and correlations limits, including six-byte JSON control escapes.
    // History files the row under this start (its own start column).
    CanonicalValue::Object details;
    CanonicalValue::Object correlations;
    for (const auto &[key, value] : fact.as_object()) {
      if (std::string_view(kind) == "operation_journal_write_fault" &&
          key == "queue_full")
        continue; // a level the disk check reads, not this alarm's fact
      if (std::string_view(kind) == "operation_journal_write_fault" &&
          (key == "operation_id" || key == "execution_scope" ||
           key == "write_kind"))
        correlations.emplace_back(key, value);
      // The alarm's details name the loss's error its `cause` and the
      // internal fault's reason its `reason_code` (alarm_details shapes).
      else if (std::string_view(kind) == "program_runner_loss" && key == "error")
        details.emplace_back("cause", value);
      else if (std::string_view(kind) == "kernel_internal_fault" && key == "reason")
        details.emplace_back("reason_code", value);
      else
        details.emplace_back(key, value);
    }
    const auto mutation = SubmitAdapterUpdateLocked(
        runtime_fault_adapter_, "manyforge.runtime." + std::string(kind),
        AlarmSubject{"cell", config_.cell_id, {}}, true,
        CanonicalValue(std::move(details)),
        CanonicalValue(std::move(correlations)));
    static_cast<void>(DeliverFactsLocked(mutation.lifecycle_facts));
    active_runtime_fault_kinds_.insert(kind);
    changed = true;
    alarm_owner_.CompleteSourceSnapshot(runtime_fault_adapter_.source_id,
                                        runtime_fault_adapter_.source_epoch,
                                        AlarmConditionQuality::kGood);
  }
  return CanonicalValue(
      CanonicalValue::Object{{"status", CanonicalValue("observed")},
                             {"changed", CanonicalValue(changed)}});
}

CanonicalValue HeadlessApiCore::ObserveComponentFaults(
    CanonicalValue faults, std::optional<CanonicalValue> component_states) {
  constexpr auto code = "headless_component_fault_invalid";
  constexpr std::string_view kComponentFaultAlarm =
      "manyforge.runtime.component_fault";
  const auto text = [&](const CanonicalValue &value, const std::string_view key,
                        const bool allow_empty) {
    const auto *member = value.find_object_member(key);
    Require(member != nullptr && member->is_string(),
            code,
            std::string(key), core::ProblemKind::missing);
    const auto &result = member->as_string();
    Require((allow_empty || !result.empty()) && result.size() <= 1024U &&
                content_identity::is_utf8_nfc(result),
            code,
            std::string(key), core::ProblemKind::invalid_value);
    return result;
  };
  // Validate the complete list before submitting any condition.
  Require(faults.is_array(), code, "component_faults", core::ProblemKind::wrong_type);
  std::map<std::string, const CanonicalValue *> current;
  for (const auto &entry : faults.as_array()) {
    Require(entry.is_object() && entry.as_object().size() == 2U,
            code,
            "component_faults", core::ProblemKind::cardinality);
    const auto component_id = text(entry, "component_id", false);
    const auto *fault = entry.find_object_member("fault");
    Require(fault != nullptr && fault->is_object(),
            code,
            "component_faults.fault", core::ProblemKind::missing);
    std::size_t fields = 3U;  // code, clearable, operator_action
    Require(manyforge::core::parse_fault_code(text(*fault, "code", false))
                .has_value(),
            code,
            "component_faults.fault.code", core::ProblemKind::unsupported);
    const auto *clearable = fault->find_object_member("clearable");
    Require(clearable != nullptr && clearable->is_bool(),
            code,
            "component_faults.fault.clearable", core::ProblemKind::wrong_type);
    Require(manyforge::core::parse_fault_operator_action(
                text(*fault, "operator_action", false))
                .has_value(),
            code,
            "component_faults.fault.operator_action", core::ProblemKind::unsupported);
    for (const auto key : {"vendor_code", "reason"})
      if (fault->find_object_member(key) != nullptr) {
        static_cast<void>(text(*fault, key, false));
        ++fields;
      }
    // The controller text or process output tail (OD-518 C-5).
    if (const auto *external = fault->find_object_member("external_text")) {
      // Closed: {text, cut}.
      Require(external->is_object() &&
                  std::all_of(external->as_object().begin(), external->as_object().end(),
                              [](const auto &member) {
                                return member.first == "text" || member.first == "cut";
                              }),
              code,
              "component_faults.fault.external_text", core::ProblemKind::unknown_member);
      static_cast<void>(text(*external, "text", true));
      const auto *cut = external->find_object_member("cut");
      Require(cut != nullptr && cut->is_bool(),
              code,
              "component_faults.fault.external_text.cut", core::ProblemKind::wrong_type);
      ++fields;
    }
    // The ManyForge typed error behind the fault (C18, one level): an
    // ErrorCause; History's schema checks it whole when the alarm is written.
    if (const auto *cause = fault->find_object_member("cause")) {
      Require(cause->is_object(), code,
              "component_faults.fault.cause", core::ProblemKind::wrong_type);
      static_cast<void>(text(*cause, "code", false));
      static_cast<void>(text(*cause, "producer", false));
      ++fields;
    }
    // The fault's typed details; History's schema checks them whole.
    if (const auto *fault_details = fault->find_object_member("details")) {
      Require(fault_details->is_object(), code,
              "component_faults.fault.details", core::ProblemKind::wrong_type);
      ++fields;
    }
    if (const auto *concerns = fault->find_object_member("concerns")) {
      Require(concerns->is_array() && !concerns->as_array().empty(),
              code,
              "component_faults.fault.concerns", core::ProblemKind::cardinality);
      for (const auto &member : concerns->as_array())
        Require(member.is_string() && !member.as_string().empty() &&
                    member.as_string().size() <= 1024U &&
                    content_identity::is_utf8_nfc(member.as_string()),
                code,
                "component_faults.fault.concerns", core::ProblemKind::invalid_value);
      ++fields;
    }
    Require(fault->as_object().size() == fields,
            code,
            "component_faults.fault", core::ProblemKind::unknown_member);
    Require(current.emplace(component_id, fault).second,
            code,
            "component_faults", core::ProblemKind::duplicate);
  }
  std::map<std::string, std::pair<std::string, std::string>> states;
  std::map<std::string, const CanonicalValue *> stops;
  if (component_states) {
    Require(component_states->is_array(), code, "component_states", core::ProblemKind::wrong_type);
    for (const auto &entry : component_states->as_array()) {
      const auto *stop = entry.find_object_member("stop");
      Require(entry.is_object() && entry.as_object().size() == (stop == nullptr ? 3U : 4U),
              code, "component_states", core::ProblemKind::cardinality);
      auto component = text(entry, "component_id", false);
      if (stop != nullptr) {
        // {code, vendor_code?, external_text?}; History's schema checks the
        // text's members when the alarm is written.
        Require(stop->is_object(), code, "component_states.stop", core::ProblemKind::wrong_type);
        static_cast<void>(text(*stop, "code", false));
        std::size_t fields = 1U;
        if (stop->find_object_member("vendor_code") != nullptr) {
          static_cast<void>(text(*stop, "vendor_code", false));
          ++fields;
        }
        if (const auto *external = stop->find_object_member("external_text")) {
          Require(external->is_object(), code, "component_states.stop.external_text",
                  core::ProblemKind::wrong_type);
          static_cast<void>(text(*external, "text", true));
          ++fields;
        }
        Require(stop->as_object().size() == fields, code, "component_states.stop",
                core::ProblemKind::unknown_member);
        stops.emplace(component, stop);
      }
      auto lifecycle = text(entry, "lifecycle", false);
      const auto &reason = RequiredMember(entry, "reason");
      Require(reason.is_null() || reason.is_string(),
              code, "component_states.reason", core::ProblemKind::wrong_type);
      Require(states.emplace(std::move(component),
                             std::pair(std::move(lifecycle), reason.is_null() ? "" : reason.as_string())).second,
              code, "component_states", core::ProblemKind::duplicate);
    }
  }
  const auto subject = [](const std::string &component_id) {
    return AlarmSubject{"component", component_id, {}};
  };
  std::lock_guard lock(mutex_);
  Require(!shutdown_, "headless_api_closed");
  bool changed = false;
  // One alarm per component, holding the code it was raised with. A fault
  // that ended, or whose code changed, returns its occurrence to normal; a
  // changed code then raises a new occurrence below. An unchanged fault
  // submits nothing.
  for (auto alarmed = active_component_faults_.begin();
       alarmed != active_component_faults_.end();) {
    const auto found = current.find(alarmed->first);
    if (found != current.end() &&
        found->second->find_object_member("code")->as_string() ==
            alarmed->second) {
      ++alarmed;
      continue;
    }
    try {
      const auto mutation = SubmitAdapterUpdateLocked(
          component_fault_adapter_, std::string(kComponentFaultAlarm),
          subject(alarmed->first), false,
          CanonicalValue(CanonicalValue::Object{
              {"reason", CanonicalValue("fault_ended")}}),
          CanonicalValue(CanonicalValue::Object{}));
      static_cast<void>(DeliverFactsLocked(mutation.lifecycle_facts));
      changed = changed || mutation.changed;
      alarmed = active_component_faults_.erase(alarmed);
    } catch (const OperatorAlarmError &) {
      // The owner counts the refused update and names its health; the
      // unchanged entry is submitted again at the next observation.
      ++alarmed;
    }
  }
  for (const auto &[component_id, fault] : current) {
    if (active_component_faults_.contains(component_id))
      continue;
    RegisterAdapterEpochLocked(
        component_fault_adapter_,
        config_.application_start_id + ".component-faults");
    // The fault's own typed error is the headline (`failure`: its code,
    // reason and external text), the typed error behind it its `cause`; the
    // rest names its action and vendor facts.
    CanonicalValue::Object failure{{"code", RequiredMember(*fault, "code")}};
    for (const auto key : {"reason", "external_text"})
      if (const auto *member = fault->find_object_member(key))
        failure.emplace_back(key, *member);
    CanonicalValue::Object details{
        {"clearable", RequiredMember(*fault, "clearable")},
        {"failure", CanonicalValue(std::move(failure))},
        {"operator_action", RequiredMember(*fault, "operator_action")},
    };
    for (const auto key : {"cause", "concerns", "vendor_code"})
      if (const auto *member = fault->find_object_member(key))
        details.emplace_back(key, *member);
    if (const auto *member = fault->find_object_member("details");
        member != nullptr && !member->as_object().empty())
      details.emplace_back("fault_details", *member);
    try {
      const auto mutation = SubmitAdapterUpdateLocked(
          component_fault_adapter_, std::string(kComponentFaultAlarm),
          subject(component_id), true, CanonicalValue(std::move(details)),
          CanonicalValue(CanonicalValue::Object{}));
      static_cast<void>(DeliverFactsLocked(mutation.lifecycle_facts));
      changed = changed || mutation.changed;
      active_component_faults_.emplace(
          component_id, fault->find_object_member("code")->as_string());
    } catch (const OperatorAlarmError &) {
      // As above: not alarmed yet, submitted again at the next observation.
    }
  }
  if (component_states) {
    const auto update_condition = [&](const std::string_view definition,
                                      const std::string &component, const bool active,
                                      CanonicalValue::Object details) {
      const auto submitted =
          SubmitComponentConditionLocked(definition, component, active, std::move(details));
      changed = changed || submitted.value_or(false);
      return submitted.has_value();
    };
    const auto update_peer_condition = [&](const std::string &component,
                                           const std::string &failure,
                                           const bool active) {
      return update_condition("manyforge.runtime." + failure, component, active,
                              {{"error_code", CanonicalValue(failure)}});
    };
    // E-stops: raised while the component's state carries one.
    std::erase_if(active_component_stops_, [&](const std::string &component) {
      return !stops.contains(component) &&
             update_condition(kComponentEstopAlarm, component, false,
                              {{"reason", CanonicalValue("stop_ended")}});
    });
    for (const auto &[component, stop] : stops)
      if (!active_component_stops_.contains(component) &&
          update_condition(kComponentEstopAlarm, component, true, stop->as_object()))
        active_component_stops_.insert(component);
    // An enabled component that goes offline: not asked for (a power action,
    // a reboot, its owner's end) and not named by a fault or its own alarm.
    const auto now_ns = clocks_.monotonic_time_ns();
    const auto unexpected = [&](const std::string &component, const std::string &reason) {
      return !current.contains(component) && !reason.empty() &&
             reason != core::kShutdownByOperatorReason &&
             reason != core::kComponentRebootingReason && reason != core::kOwnerUnavailableReason &&
             reason != "simulator_unreachable" && reason != "data_exchange_peer_lost" &&
             reason != "data_exchange_description_incompatible";
    };
    for (auto alarmed = active_component_offlines_.begin();
         alarmed != active_component_offlines_.end();) {
      const auto found = states.find(alarmed->first);
      const bool offline = found != states.end() && found->second.first == "offline";
      if (offline && unexpected(found->first, found->second.second)) {
        alarmed->second.reset();
      } else if (found != states.end() && !offline) {
        // ReturnComponentOfflinesLocked ends it once it stayed back.
        if (!alarmed->second) alarmed->second = now_ns;
      } else if (update_condition(kComponentOfflineAlarm, alarmed->first, false,
                                  {{"reason", CanonicalValue("offline_ended")}})) {
        alarmed = active_component_offlines_.erase(alarmed);
        continue;
      }
      ++alarmed;
    }
    std::erase_if(enabled_components_,
                  [&](const std::string &component) { return !states.contains(component); });
    for (const auto &[component, state] : states) {
      if (state.first == "enabled") {
        enabled_components_.insert(component);
        continue;
      }
      if (state.first == "offline" && enabled_components_.contains(component) &&
          !active_component_offlines_.contains(component) &&
          unexpected(component, state.second)) {
        // A refused raise keeps the component eligible: submitted again at
        // the next observation, until accepted or the offline ends.
        if (!update_condition(kComponentOfflineAlarm, component, true,
                              {{"offline_reason", CanonicalValue(state.second)}}))
          continue;
        active_component_offlines_.emplace(component, std::nullopt);
      }
      enabled_components_.erase(component);
    }
    changed = ReturnComponentOfflinesLocked() || changed;
    for (auto active = active_data_exchange_peer_faults_.begin();
         active != active_data_exchange_peer_faults_.end();) {
      const auto found = states.find(active->first);
      const bool ready_or_absent = found == states.end() ||
          found->second.first == "not_prepared" || found->second.first == "prepared" ||
          found->second.first == "enabled";
      if (ready_or_absent && update_peer_condition(active->first, active->second, false)) {
        active = active_data_exchange_peer_faults_.erase(active);
      } else {
        ++active;
      }
    }
    for (const auto &[component, state] : states) {
      const auto &[lifecycle, reason] = state;
      if (lifecycle != "offline" ||
          (reason != "data_exchange_peer_lost" && reason != "data_exchange_description_incompatible")) {
        continue;
      }
      const auto key = std::pair(component, reason);
      if (!active_data_exchange_peer_faults_.contains(key) &&
          update_peer_condition(component, reason, true))
        active_data_exchange_peer_faults_.insert(key);
    }
  }
  if (!component_fault_adapter_.source_epoch.empty())
    alarm_owner_.CompleteSourceSnapshot(component_fault_adapter_.source_id,
                                        component_fault_adapter_.source_epoch,
                                        AlarmConditionQuality::kGood);
  return CanonicalValue(
      CanonicalValue::Object{{"status", CanonicalValue("observed")},
                             {"changed", CanonicalValue(changed)}});
}

std::optional<bool> HeadlessApiCore::SubmitComponentConditionLocked(
    const std::string_view definition, const std::string &component, const bool active,
    CanonicalValue::Object details) {
  RegisterAdapterEpochLocked(component_fault_adapter_,
                             config_.application_start_id + ".component-faults");
  try {
    const auto mutation = SubmitAdapterUpdateLocked(
        component_fault_adapter_, std::string(definition), AlarmSubject{"component", component, {}},
        active, CanonicalValue(std::move(details)), CanonicalValue(CanonicalValue::Object{}));
    static_cast<void>(DeliverFactsLocked(mutation.lifecycle_facts));
    return mutation.changed;
  } catch (const OperatorAlarmError &) {
    // As with component faults, the owner reports a rejected observation.
    return std::nullopt;
  }
}

bool HeadlessApiCore::ReturnComponentOfflinesLocked() {
  const auto now_ns = clocks_.monotonic_time_ns();
  bool changed = false;
  std::erase_if(active_component_offlines_, [&](const auto &alarmed) {
    if (!alarmed.second || now_ns - *alarmed.second < kComponentBackOnlineNs) return false;
    const auto submitted =
        SubmitComponentConditionLocked(kComponentOfflineAlarm, alarmed.first, false,
                                       {{"reason", CanonicalValue("offline_ended")}});
    changed = changed || submitted.value_or(false);
    return submitted.has_value();
  });
  return changed;
}

CanonicalValue HeadlessApiCore::HistoryDiskSignals() {
  // Deliberately outside `mutex_`: the disk check's thread must not wait on
  // a core call that may be writing to a stalled disk. History's own lock is
  // never held across a write.
  const auto signals = historian_.DiskSignals();
  // S1.10b: the store's owner reports its own; this process's queue still
  // counts (a record its queue drops is lost too).
  if (const auto owner = history_store_->OwnerDiskSignals()) {
    const auto flag = [&](const std::string_view name) {
      const auto *value = owner->find_object_member(name);
      return value != nullptr && value->is_bool() && value->as_bool();
    };
    return CanonicalValue(CanonicalValue::Object{
        {"queue_full", CanonicalValue(signals.queue_full || flag("queue_full"))},
        {"storage_full", CanonicalValue(signals.storage_full || flag("storage_full"))},
    });
  }
  return CanonicalValue(CanonicalValue::Object{
      {"queue_full", CanonicalValue(signals.queue_full)},
      {"storage_full", CanonicalValue(signals.storage_full)},
  });
}

CanonicalValue
HeadlessApiCore::ObserveDiskRecordsCondition(CanonicalValue condition) {
  constexpr auto code = "headless_disk_condition_invalid";
  const auto counter = [&](const CanonicalValue &value, std::string_view key,
                           bool nullable) {
    const auto &member = RequiredMember(value, key);
    if (nullable && member.is_null())
      return;
    static_cast<void>(RequiredCounter(value, key, 0U));
  };
  const auto text = [&](const CanonicalValue &value, std::string_view key,
                        std::size_t maximum) {
    const auto result = RequiredString(value, key);
    Require(!result.empty() && result.size() <= maximum &&
                content_identity::is_utf8_nfc(result),
            code,
            std::string(key), core::ProblemKind::invalid_value);
    return result;
  };
  Require(condition.is_object() && condition.as_object().size() == 2U &&
              RequiredMember(condition, "active").is_bool(),
          code,
          "condition", core::ProblemKind::cardinality);
  const bool active = RequiredMember(condition, "active").as_bool();
  const auto &details = RequiredMember(condition, "details");
  Require(details.is_object() &&
              details.as_object().size() == (active ? 7U : 0U),
          code,
          "condition.details", core::ProblemKind::cardinality);
  if (active) {
    // The facts fixed at entry (OD-215); `failure.message` is the headline.
    const auto cause = text(details, "cause", 16U);
    Require(cause == "below_floor" || cause == "queue_full",
            code,
            "condition.details.cause", core::ProblemKind::unsupported);
    static_cast<void>(text(details, "path", 4096U));
    counter(details, "free_bytes", true);
    counter(details, "floor_bytes", false);
    counter(details, "margin_bytes", false);
    const auto &writer = RequiredMember(details, "writer");
    Require(cause == "queue_full"
                ? writer.is_string() &&
                      (writer.as_string() == "operation_journal" ||
                       writer.as_string() == "event_history")
                : writer.is_null(),
            code,
            "condition.details.writer", core::ProblemKind::unsupported);
    // The panel's headline (`failure.message`), composed from these facts.
    const auto &failure = RequiredMember(details, "failure");
    Require(failure.is_object() && failure.as_object().size() == 1U,
            code,
            "condition.details.failure", core::ProblemKind::cardinality);
    static_cast<void>(text(failure, "message", 4096U));
  }
  std::lock_guard lock(mutex_);
  Require(!shutdown_, "headless_api_closed");
  const auto mutation = SubmitAdapterUpdateLocked(
      disk_records_adapter_, std::string(kDiskCannotKeepRecordsAlarm),
      AlarmSubject{"cell", config_.cell_id, {}}, active, details,
      CanonicalValue(CanonicalValue::Object{}));
  static_cast<void>(DeliverFactsLocked(mutation.lifecycle_facts));
  return CanonicalValue(
      CanonicalValue::Object{{"status", CanonicalValue("observed")},
                             {"changed", CanonicalValue(mutation.changed)}});
}

CanonicalValue HeadlessApiCore::AppendWorkbenchPreviousSessionReport(CanonicalValue report) {
  auto event = PreviousSessionReportEvent(report);
  std::shared_ptr<IRetainedHistoryStore> store;
  {
    std::lock_guard lock(mutex_);
    Require(!shutdown_, "headless_api_closed");
    store = history_store_;
  }
  // The commit precedes this receipt. Duplicate status also
  // verifies the persisted digest, so changed content cannot be finalized.
  const auto status = store->Append(event);
  return CanonicalValue(CanonicalValue::Object{
      {"event_id", CanonicalValue(event.event_id)},
      {"session_id", RequiredMember(report, "session_id")},
      {"status", CanonicalValue(status == IEventHistoryStore::AppendStatus::kStored
                                   ? "stored" : "duplicate")},
  });
}

CanonicalValue HeadlessApiCore::ObserveWorkbenchPreviousSessionReport(CanonicalValue report) {
  // Reuse the immutable report validator and durable duplicate proof. This
  // registration never opens the archived runtime stores.
  const auto event = PreviousSessionReportEvent(report);
  const auto identity = RequiredString(report, "session_id");
  const auto incident_id = "workbench.previous-session." + identity;
  std::shared_ptr<IRetainedHistoryStore> store;
  {
    std::lock_guard lock(mutex_);
    Require(!shutdown_, "headless_api_closed");
    Require(!workbench_previous_session_id_ || *workbench_previous_session_id_ == identity,
            "headless_previous_session_report_invalid",
            "session_id", core::ProblemKind::mismatch);
    store = history_store_;
  }
  static_cast<void>(store->Append(event));
  // The newest ACK of the incident: one seek of the key index. A read failure
  // propagates; absence or an unreadable result is never an ACK.
  const auto ack = store->ReadNewestKeyed("incident_id", incident_id, "operator_alarm_acknowledged");
  const bool acknowledged = ack.has_value() && ack->event.component == "manyforge.alarm" &&
      RequiredString(ack->event.payload, "definition_id") ==
          "manyforge.runtime.previous_session_unclean" &&
      RequiredString(RequiredMember(ack->event.payload, "subject"),
                     "subject_kind") == "workbench_session" &&
      RequiredString(RequiredMember(ack->event.payload, "subject"),
                     "subject_id") == identity &&
      RequiredMember(RequiredMember(ack->event.payload, "subject"),
                     "resource_ids").is_array() &&
      RequiredMember(RequiredMember(ack->event.payload, "subject"),
                     "resource_ids").as_array().empty();
  std::lock_guard lock(mutex_);
  Require(!shutdown_, "headless_api_closed");
  Require(!workbench_previous_session_id_ || *workbench_previous_session_id_ == identity,
          "headless_previous_session_report_invalid",
          "session_id", core::ProblemKind::mismatch);
  const bool visible = RequiredString(report, "shutdown") != "clean" ||
                       RequiredString(report, "effects") == "unresolved";
  if (!workbench_previous_session_id_ && visible && !acknowledged) {
    RegisterAdapterEpochLocked(workbench_session_adapter_,
                               config_.application_start_id + ".workbench-session");
    const AlarmSubject subject{"workbench_session", identity, {}};
    CanonicalValue::Object detail_fields{
        {"previous_session", report},
        {"failure_time", CanonicalValue(nullptr)},
        {"failure_time_status", CanonicalValue("unavailable")},
    };
    // The headline names the process that ended the run when it is known.
    if (const auto ended = PreviousSessionEndMessage(report)) {
      detail_fields.emplace_back(
          "failure", CanonicalValue(CanonicalValue::Object{{"message", CanonicalValue(*ended)}}));
    }
    const CanonicalValue details(std::move(detail_fields));
    const CanonicalValue correlations(CanonicalValue::Object{
        {"incident_id", CanonicalValue(incident_id)},
    });
    // This is a historical occurrence, not a current execution condition.
    // Return leaves the ordinary acknowledgement obligation until seen.
    for (const bool active : {true, false}) {
      const auto mutation = SubmitAdapterUpdateLocked(
          workbench_session_adapter_, "manyforge.runtime.previous_session_unclean",
          subject, active, details, correlations);
      static_cast<void>(DeliverFactsLocked(mutation.lifecycle_facts));
    }
    alarm_owner_.CompleteSourceSnapshot(workbench_session_adapter_.source_id,
                                        workbench_session_adapter_.source_epoch,
                                        AlarmConditionQuality::kGood);
  }
  workbench_previous_session_id_ = identity;
  return CanonicalValue(CanonicalValue::Object{
      {"session_id", CanonicalValue(identity)},
      {"status", CanonicalValue(acknowledged ? "acknowledged" : visible ? "registered" : "quiet")},
  });
}

CanonicalValue HeadlessApiCore::RuntimeSnapshot() {
  std::lock_guard lock(mutex_);
  Require(!shutdown_, "headless_api_closed");
  return RefreshLocked().root;
}

template <class Read> auto HeadlessApiCore::WithAppliedRunStart(Read &&read) {
  std::shared_ptr<const AppliedRunStart> built;
  std::optional<PublicationProduct> product;
  std::unique_lock lock(mutex_);
  for (;;) {
    Require(!shutdown_, "headless_api_closed");
    const auto runtime = RefreshLocked();
    std::optional<RunStartMissing> missing;
    std::optional<PublicationProductMissing> missing_product;
    for (;;) {
      try {
        return read(runtime);
      } catch (const RunStartMissing &need) {
        // Installed only for the publication still read; the read then
        // answers from it under this same lock.
        if (built != nullptr && applied_projection_.InstallRunStart(built, need)) continue;
        missing = need;
      } catch (const PublicationProductMissing &need) {
        if (product.has_value() && InstallPublicationProductLocked(*product, need)) {
          product.reset();
          continue;
        }
        missing_product = need;
      }
      break;
    }
    // Outside the core lock: the immutable sources only.
    lock.unlock();
    if (missing.has_value())
      built = applied_projection_.BuildRunStart(*missing);
    else
      product = BuildPublicationProduct(*missing_product);
    lock.lock();
  }
}

CanonicalValue HeadlessApiCore::NodeEnvironmentProjection() {
  return WithAppliedRunStart([this](const HeadlessRuntimeSnapshot &runtime) {
    return NodeEnvironmentProjectionLocked(runtime);
  });
}

CanonicalValue HeadlessApiCore::SourceModelProjection() {
  return WithAppliedRunStart([this](const HeadlessRuntimeSnapshot &runtime) {
    return SourceModelProjectionLocked(runtime);
  });
}

CanonicalValue HeadlessApiCore::SourceModelContext() {
  return WithAppliedRunStart([this](const HeadlessRuntimeSnapshot &runtime) {
    // The node environment first: a missing run-start object is met before
    // the source model's read; a missing source model is met before its
    // counter moves (the repeated read does not count twice).
    auto node_environment = NodeEnvironmentProjectionLocked(runtime);
    return CanonicalValue(CanonicalValue::Object{
        {"node_environment", std::move(node_environment)},
        {"schema_version",
         CanonicalValue(std::string(kSourceModelContextSchemaVersion))},
        {"source_model", SourceModelProjectionLocked(runtime)},
    });
  });
}

CanonicalValue
HeadlessApiCore::AssistantModeContext(const std::string_view mode_id) {
  // A missing run-start object repeats the assistant mode's read once the
  // object is built (same value: its counter does not rise).
  return WithAppliedRunStart([this, mode_id](const HeadlessRuntimeSnapshot &runtime) {
    return CanonicalValue(CanonicalValue::Object{
        {"assistant_mode", AssistantModeProjectionLocked(runtime, mode_id)},
        {"node_environment", NodeEnvironmentProjectionLocked(runtime)},
        {"schema_version",
         CanonicalValue(std::string(kAssistantModeContextSchemaVersion))},
        {"source_model", SourceModelProjectionLocked(runtime)},
    });
  });
}

const CanonicalValue &HeadlessApiCore::ActiveAppliedRecordLocked(
    const HeadlessRuntimeSnapshot &runtime) {
  return applied_projection_.ActiveAppliedRecord(runtime.root);
}

CanonicalValue HeadlessApiCore::ActiveProgramSelectionLocked(
    const HeadlessRuntimeSnapshot &runtime) {
  return applied_projection_.Selection(runtime.root);
}

CanonicalValue HeadlessApiCore::AppliedProgramSelection() {
  return WithAppliedRunStart([this](const HeadlessRuntimeSnapshot &runtime) {
    return ActiveProgramSelectionLocked(runtime);
  });
}

CanonicalValue HeadlessApiCore::LookupComponentFrame(const CanonicalValue &request) {
  // One implementation, the Manager's too (component_frame_lookup).
  return WithAppliedRunStart([this, &request](const HeadlessRuntimeSnapshot &runtime) {
    return applied_projection_.ComponentFrameLookup(runtime.root, request);
  });
}

CanonicalValue HeadlessApiCore::AppliedProgramStatus() {
  return WithAppliedRunStart([this](const HeadlessRuntimeSnapshot &runtime) {
    return applied_projection_.Status(runtime.root);
  });
}

CanonicalValue HeadlessApiCore::CommittedScenarioActivation() {
  return WithAppliedRunStart([this](const HeadlessRuntimeSnapshot &runtime) {
    return applied_projection_.CommittedActivation(runtime.root);
  });
}

ViewerModelAsset HeadlessApiCore::ViewerModelUrdf() {
  return WithAppliedRunStart([this](const HeadlessRuntimeSnapshot &runtime) {
    return ViewerModelAssetLocked(runtime, std::nullopt, std::nullopt);
  });
}

ViewerModelAsset HeadlessApiCore::ViewerModelResource(
    const std::string_view expected_retained_bundle_id,
    const std::string_view logical_uri) {
  return WithAppliedRunStart([&](const HeadlessRuntimeSnapshot &runtime) {
    return ViewerModelAssetLocked(runtime, expected_retained_bundle_id, logical_uri);
  });
}

CanonicalValue HeadlessApiCore::AssistantModeIndex() {
  return WithAppliedRunStart([this](const HeadlessRuntimeSnapshot &runtime) {
    return AssistantModeIndexLocked(runtime);
  });
}

CanonicalValue
HeadlessApiCore::AssistantModeProjection(const std::string_view mode_id) {
  return WithAppliedRunStart([this, mode_id](const HeadlessRuntimeSnapshot &runtime) {
    return AssistantModeProjectionLocked(runtime, mode_id);
  });
}

CanonicalValue
HeadlessApiCore::AlarmSnapshot(const std::optional<std::size_t> limit,
                               const std::set<AlarmLifecycleState> &states,
                               const AlarmSnapshotOrdering ordering) {
  std::lock_guard lock(mutex_);
  Require(!shutdown_, "headless_api_closed");
  static_cast<void>(RefreshLocked());
  return OperatorAlarmSnapshotValue(
      alarm_owner_.Snapshot(limit, states, ordering));
}

CanonicalValue HeadlessApiCore::AlarmMetrics() {
  std::lock_guard lock(mutex_);
  Require(!shutdown_, "headless_api_closed");
  static_cast<void>(RefreshLocked());
  return OperatorAlarmMetricsValue(alarm_owner_.Metrics());
}

CanonicalValue HeadlessApiCore::OperatorAlarmMotionAttention() {
  // Deliberately outside `mutex_`: the publisher's period must not wait on a
  // source refresh, a bundle verification or any other long core operation.
  // The owner publishes an immutable projection at every generation advance;
  // this read only copies that pointer.
  Require(!shutdown_, "headless_api_closed");
  const auto overdue = [this]() {
    const auto refreshed_at_ns =
        alarm_sources_refreshed_at_ns_.load(std::memory_order_acquire);
    return refreshed_at_ns < 0 || clocks_.monotonic_time_ns() -
                                          refreshed_at_ns >
                                      kAlarmSourceCurrencyBoundNs;
  };
  if (overdue()) {
    // The facts deciding reconciliation may be older than C. Name that as
    // owner health: the owner advances its generation and the projection
    // reports not-reconciled until the next completed refresh clears it.
    // `RefreshLocked` stores the refresh time before it reconciles inside
    // the owner, so re-deciding there never re-marks a completed refresh.
    alarm_owner_.MarkHealthUnavailableIf(
        std::string(kAlarmSourceRefreshOverdueHealthCode),
        "alarm sources were not refreshed within the currency bound", overdue);
  }
  return OperatorAlarmMotionAttentionValue(
      *alarm_owner_.MotionAttentionProjection());
}

CanonicalValue HeadlessApiCore::ApplyManagerStatusFrame(
    const std::string_view frame) {
  auto result = manager_status_.Apply(frame);
  if (result.control_changed) ObserveManagerFault();
  return CanonicalValue(CanonicalValue::Object{
      {"control_changed", CanonicalValue(result.control_changed)},
      {"history_changed", CanonicalValue(result.history_changed)},
      // OD-400: History's recorder takes it on the follower thread.
      {"scene_change", result.scene_change.has_value()
                           ? std::move(*result.scene_change)
                           : CanonicalValue(nullptr)},
      {"tick_advanced", CanonicalValue(result.tick_advanced)},
      {"viewer_changed", CanonicalValue(result.viewer_changed)},
  });
}

void HeadlessApiCore::ObserveManagerFault() {
  const auto view = manager_status_.Load();
  const auto &value = view->sections[ManagerStatusMirror::kManager].last_valid;
  const auto *fault = value != nullptr ? value->payload.find_object_member("fault") : nullptr;
  if (value == nullptr) return;
  const auto submit = [this](const std::string_view definition, const bool active,
                             const CanonicalValue &details) {
    const auto mutation = SubmitAdapterUpdateLocked(
        manager_fault_adapter_, std::string(definition),
        AlarmSubject{"cell", config_.cell_id, {}}, active, details,
        CanonicalValue(CanonicalValue::Object{}));
    static_cast<void>(DeliverFactsLocked(mutation.lifecycle_facts));
  };
  CanonicalValue details(CanonicalValue::Object{});
  if (fault != nullptr) {
    CanonicalValue::Object failure;
    for (const auto key : {"code", "producer", "reason"})
      if (const auto *member = fault->find_object_member(key)) failure.emplace_back(key, *member);
    details = CanonicalValue(
        CanonicalValue::Object{{"failure", CanonicalValue(std::move(failure))}});
  }
  std::lock_guard lock(mutex_);
  Require(!shutdown_, "headless_api_closed");
  if (fault != nullptr && RequiredString(*fault, "code") != "program_engine_silent") {
    // Raised once; this fault stays for this Manager start (the condition
    // fingerprint makes a repeat a no-op) and hides the engine's, whose
    // alarm stays as it is.
    submit(kManagerDescriptorsExhaustedAlarm, true, details);
    return;
  }
  if ((fault != nullptr) == engine_silence_alarmed_) return;
  submit(kProgramEngineSilentAlarm, fault != nullptr, details);
  engine_silence_alarmed_ = fault != nullptr;
}

bool HeadlessApiCore::MarkManagerStatusDisconnected() {
  return manager_status_.MarkDisconnected();
}

std::optional<std::pair<std::string, std::string>>
HeadlessApiCore::ViewerPoseSources() const {
  return manager_status_.ViewerPoseSources();
}

std::optional<std::string> HeadlessApiCore::HistoryWatermark() const {
  return manager_status_.HistoryWatermark();
}

std::optional<std::string>
HeadlessApiCore::LogicalSceneActiveProjection() const {
  return manager_status_.LogicalSceneActiveProjection();
}

CanonicalValue HeadlessApiCore::RefreshAlarmSources() {
  const auto due = [this]() {
    const auto refreshed_at_ns =
        alarm_sources_refreshed_at_ns_.load(std::memory_order_acquire);
    return refreshed_at_ns < 0 || clocks_.monotonic_time_ns() -
                                          refreshed_at_ns >=
                                      kAlarmSourceRefreshPeriodNs;
  };
  bool refreshed = false;
  // A refresh by any reader within the period already made the sources
  // current; only a due refresh takes the coordination lock.
  if (due()) {
    std::lock_guard lock(mutex_);
    Require(!shutdown_, "headless_api_closed");
    if (due()) {
      static_cast<void>(RefreshLocked());
      refreshed = true;
    }
  }
  Require(!shutdown_, "headless_api_closed");
  return CanonicalValue(CanonicalValue::Object{
      {"refreshed", CanonicalValue(refreshed)},
      {"refreshed_at_ns",
       Number(static_cast<std::uint64_t>(alarm_sources_refreshed_at_ns_.load(
                  std::memory_order_acquire)),
              "refreshed_at_ns")},
      {"schema_version",
       CanonicalValue(std::string(kAlarmSourceRefreshSchemaVersion))},
  });
}

CanonicalValue HeadlessApiCore::AcknowledgeAlarm(
    std::string condition_id, std::string activation_id,
    const std::uint64_t expected_record_revision, AlarmCallerAttribution caller,
    std::optional<std::string> reason, const bool confirmed) {
  std::lock_guard lock(mutex_);
  Require(!shutdown_, "headless_api_closed");
  ValidateAlarmCallerAttribution(caller);
  static_cast<void>(RefreshLocked());
  const auto mutation = alarm_owner_.Acknowledge(
      condition_id, activation_id, expected_record_revision, caller,
      std::move(reason), confirmed);
  const auto audit_ids = DeliverFactsLocked(mutation.lifecycle_facts);
  return MutationResponse(mutation, audit_ids);
}

CanonicalValue HeadlessApiCore::AcknowledgeAllAlarms(
    std::vector<AlarmAcknowledgementMember> members,
    const std::uint64_t expected_generation, AlarmCallerAttribution caller,
    std::optional<std::string> reason, const bool confirmed) {
  Require(members.size() <= kMaximumAlarmBulkMembers,
          "operator_alarm_acknowledge_all_members_invalid",
          "members", core::ProblemKind::too_large);
  std::lock_guard lock(mutex_);
  Require(!shutdown_, "headless_api_closed");
  ValidateAlarmCallerAttribution(caller);
  static_cast<void>(RefreshLocked());
  const auto mutation = alarm_owner_.AcknowledgeAll(
      std::move(members), expected_generation,
      caller, std::move(reason), confirmed);
  const auto audit_ids = DeliverFactsLocked(mutation.lifecycle_facts);
  return MutationResponse(mutation, audit_ids);
}

CanonicalValue HeadlessApiCore::HistoryPage(const HistorianQuery &query) {
  std::shared_ptr<IRetainedHistoryStore> store;
  {
    std::lock_guard lock(mutex_);
    Require(!shutdown_, "headless_api_closed");
    store = history_store_;
  }
  // History storage is intentionally outside the core coordination lock.
  // A slow/busy query may delay that observer, but cannot hold up alarm
  // acknowledgement, source refresh, or non-blocking lifecycle delivery.
  return HistorianPageValue(store->Query(query));
}

CanonicalValue HeadlessApiCore::HistoryQueryPage(const HistorianQuery &query,
                                                 const bool full_records) {
  Require(query.limit >= 1U && query.limit <= 32U,
          "historian_query_invalid",
          "query.limit", core::ProblemKind::out_of_range);
  std::shared_ptr<IRetainedHistoryStore> store;
  {
    std::lock_guard lock(mutex_);
    Require(!shutdown_, "headless_api_closed");
    store = history_store_;
  }
  // Keep both the durable read and list projection outside the coordination
  // lock. The summary deliberately omits full payloads; callers fetch one
  // selected event through HistoryDetail instead.
  return full_records ? HistorianExportPageValue(store->QueryExport(query))
                      : store->QuerySummaries(query);
}

CanonicalValue HeadlessApiCore::HistoryDiscovery(const std::string &kind,
                                                 const std::string &after,
                                                 std::size_t limit,
                                                 const std::optional<std::string> &application_start_id) {
  std::shared_ptr<IRetainedHistoryStore> store;
  {
    std::lock_guard lock(mutex_);
    Require(!shutdown_, "headless_api_closed");
    store = history_store_;
  }
  return store->Discover(kind, after, limit, application_start_id);
}

CanonicalValue HeadlessApiCore::HistoryCapturePage(
    const std::optional<std::uint64_t> before_capture_id, const std::size_t limit) {
  std::shared_ptr<IRetainedHistoryStore> store;
  {
    std::lock_guard lock(mutex_);
    Require(!shutdown_, "headless_api_closed");
    store = history_store_;
  }
  // Read-only projection outside the coordination lock; capture state is
  // written only by the asynchronous Historian writer.
  return store->Captures(before_capture_id, limit);
}

CanonicalValue HeadlessApiCore::HistoryDetail(const std::uint64_t sequence) {
  std::shared_ptr<IRetainedHistoryStore> store;
  {
    std::lock_guard lock(mutex_);
    Require(!shutdown_, "headless_api_closed");
    store = history_store_;
  }
  const auto stored = store->Read(sequence);
  Require(stored.has_value(), "historian_event_not_found", "sequence", core::ProblemKind::missing);
  return HistorianDetailValue(*stored);
}

CanonicalValue HeadlessApiCore::HistoryEvent(const std::string &event_id) {
  std::shared_ptr<IRetainedHistoryStore> store;
  {
    std::lock_guard lock(mutex_);
    Require(!shutdown_, "headless_api_closed");
    store = history_store_;
  }
  const auto stored = store->ReadEvent(event_id);
  Require(stored.has_value(), "historian_event_not_found", "event_id", core::ProblemKind::missing);
  return HistorianDetailValue(*stored);
}

CanonicalValue HeadlessApiCore::RecordClientIncident(
    std::string incident_id, std::string incident_kind, std::string phase,
    const std::optional<std::uint64_t> control_session_number,
    std::string client_incarnation,
    std::string source_label, std::string reason_code,
    const std::uint64_t occurrence_count,
    const std::optional<std::uint64_t> maximum_delay_ns,
    const std::uint64_t first_observed_ns, const std::uint64_t last_observed_ns,
    std::map<std::string, std::string> causal_context) {
  const auto bounded_text = [](const std::string &value,
                               const std::size_t maximum_bytes) {
    return !value.empty() && value.size() <= maximum_bytes &&
           content_identity::is_utf8_nfc(value);
  };
  const std::set<std::string> allowed_kinds{
      "browser_render_delayed", "command_delivery_unconfirmed",
      "control_delayed",        "control_disconnected",
      "control_stale",          "control_projection_invalid",
      "history_detail_request_failed",
      "history_request_failed", "control_source_unavailable",
      // Browser-only viewer conditions presented as errors:
      // an unavailable/unverified view of the applied robot or Scene.
      "viewer_model_unavailable", "viewer_scene_unverified",
      "viewer_observation_stale", "viewer_geometry_unavailable"};
  Require(bounded_text(incident_id, 256U) &&
              (!control_session_number.has_value() ||
               (*control_session_number != 0U &&
                *control_session_number <= kMaximumSafeInteger)) &&
              bounded_text(client_incarnation, 256U) &&
              bounded_text(source_label, 256U) &&
              bounded_text(reason_code, 256U),
          "client_incident_invalid",
          "client_incident", core::ProblemKind::invalid_value);
  Require(allowed_kinds.contains(incident_kind),
          "client_incident_invalid",
          "incident_kind", core::ProblemKind::unsupported);
  Require(phase == "activated" || phase == "resolved",
          "client_incident_invalid",
          "phase", core::ProblemKind::unsupported);
  Require(occurrence_count > 0U && occurrence_count <= kMaximumSafeInteger &&
              first_observed_ns <= last_observed_ns &&
              (!maximum_delay_ns.has_value() ||
               *maximum_delay_ns <= kMaximumSafeInteger),
          "client_incident_invalid",
          "occurrence_count", core::ProblemKind::out_of_range);

  const bool warning = incident_kind == "control_delayed";
  const auto severity = warning ? "WARN" : "ERROR";
  Require(causal_context.size() <= 24,
          "client_incident_invalid",
          "causal_context", core::ProblemKind::cardinality);
  const std::set<std::string> context_fields{"program_run_id",
                                             "cycle_generation",
                                             "cycle_state",
                                             "reset_phase",
                                             "execution_control_revision",
                                             "run_revision",
                                             "program_revision",
                                             "graph_revision",
                                             "retained_bundle_id",
                                             "program_binding_id",
                                             "node_environment_digest",
                                             "scene_id",
                                             "scene_revision_id",
                                             "scene_content_hash",
                                             "scene_source_owner_id",
                                             "scene_source_generation",
                                             "scene_source_freshness",
                                             "program_source_current",
                                             "cold_source_current"};
  CanonicalValue::Object context{
      {"schema_version", CanonicalValue("manyforge.incident_context.v2")},
      {"capture_semantics", CanonicalValue("last_received_source_facts")}};
  for (auto &[name, value] : causal_context) {
    Require(context_fields.contains(name) && bounded_text(value, 1024U),
            "client_incident_invalid",
            "causal_context." + name, core::ProblemKind::invalid_value);
    context.emplace_back(name, CanonicalValue(std::move(value)));
  }
  CanonicalValue payload(CanonicalValue::Object{
      {"causal_context", CanonicalValue(std::move(context))},
      {"client_incarnation", CanonicalValue(client_incarnation)},
      {"clock_owner", CanonicalValue("headless:" + config_.application_start_id)},
      {"control_session_number",
       control_session_number.has_value()
           ? Number(*control_session_number, "control_session_number")
           : CanonicalValue(nullptr)},
      {"first_observed_ns", CanonicalValue(std::to_string(first_observed_ns))},
      {"incident_id", CanonicalValue(incident_id)},
      {"incident_kind", CanonicalValue(incident_kind)},
      {"last_observed_ns", CanonicalValue(std::to_string(last_observed_ns))},
      {"maximum_delay_ns", maximum_delay_ns.has_value()
                               ? Number(*maximum_delay_ns, "maximum_delay_ns")
                               : CanonicalValue(nullptr)},
      {"occurrence_count", Number(occurrence_count, "occurrence_count")},
      {"original_severity", CanonicalValue(severity)},
      {"phase", CanonicalValue(phase)},
      {"reason_code", CanonicalValue(reason_code)},
      {"schema_version", CanonicalValue("manyforge.client_incident_event.v2")},
      {"source_label", CanonicalValue(source_label)},
  });

  std::lock_guard lock(mutex_);
  Require(!shutdown_, "headless_api_closed");
  auto event = MakeHistorianEvent(
      "manyforge.composer", "client_incident_" + phase,
      phase == "resolved" ? "INFO" : severity, clocks_.monotonic_time_ns(),
      clocks_.wall_time_ns(), std::move(payload));
  const auto event_id = event.event_id;
  const bool recorded = historian_.TryEnqueue(std::move(event));
  return CanonicalValue(CanonicalValue::Object{
      {"event_id", CanonicalValue(event_id)},
      {"recorded", CanonicalValue(recorded)},
      {"schema_version", CanonicalValue("manyforge.client_incident_record.v1")},
  });
}

CanonicalValue HeadlessApiCore::RecordRequestRejections(
    std::optional<std::string> source, const std::uint64_t window_start_ns,
    const std::uint64_t window_end_ns, const std::uint32_t count,
    CanonicalValue first_rejection) {
  const std::string kCode = "activity_record_invalid";
  Require(!source || (!source->empty() && source->size() <= 256U),
          kCode, "source", core::ProblemKind::invalid_value);
  Require(window_start_ns < window_end_ns, kCode, "window_end_ns",
          core::ProblemKind::mismatch);
  Require(count >= 1U, kCode, "count", core::ProblemKind::out_of_range);
  Require(first_rejection.is_object() &&
              first_rejection.find_object_member("code") != nullptr &&
              first_rejection.find_object_member("code")->is_string(),
          kCode, "first_rejection", core::ProblemKind::wrong_type);
  CanonicalValue payload(CanonicalValue::Object{
      {"clock_owner", CanonicalValue("headless:" + config_.application_start_id)},
      {"count", CanonicalValue(static_cast<double>(count))},
      {"first_rejection", std::move(first_rejection)},
      {"schema_version", CanonicalValue("manyforge.requests_rejected.v1")},
      {"source", source ? CanonicalValue(std::move(*source)) : CanonicalValue(nullptr)},
      {"window_end_ns", CanonicalValue(std::to_string(window_end_ns))},
      {"window_start_ns", CanonicalValue(std::to_string(window_start_ns))},
  });
  std::lock_guard lock(mutex_);
  Require(!shutdown_, "headless_api_closed");
  auto event = MakeHistorianEvent("manyforge.headless", "requests_rejected", "WARN",
                                  clocks_.monotonic_time_ns(), clocks_.wall_time_ns(),
                                  std::move(payload));
  const auto event_id = event.event_id;
  const bool recorded = historian_.TryEnqueue(std::move(event));
  return CanonicalValue(CanonicalValue::Object{
      {"event_id", CanonicalValue(event_id)},
      {"recorded", CanonicalValue(recorded)},
      {"schema_version", CanonicalValue("manyforge.requests_rejected_record.v1")},
  });
}

CanonicalValue HeadlessApiCore::RecordHistoryExport(CanonicalValue record) {
  const std::string kCode = "activity_record_invalid";
  const auto text = [](const CanonicalValue *value, const std::size_t maximum_bytes) {
    const auto *string = value == nullptr ? nullptr : std::get_if<std::string>(&value->storage());
    return string != nullptr && !string->empty() && string->size() <= maximum_bytes &&
           content_identity::is_utf8_nfc(*string);
  };
  Require(record.is_object(), kCode, "record", core::ProblemKind::wrong_type);
  // OD-598 (5): the export's filter fields, typed (ManagerHistoryExportFilters):
  // each present only when the request set it.
  static const std::set<std::string> kTexts{
      "clock_owner", "minimum_severity", "search", "alarm_phase", "retention_class",
      "application_start_id", "program_run_id", "operation_id", "action_span_id",
      "node_instance_id", "node_attempt_id", "parent_node_attempt_id",
      "intervention_session_id", "rule_id", "incident_id", "condition_id",
      "alarm_condition_id", "activation_id", "stop_event_id", "resource_id", "channel",
      "phase", "error_reference", "signal_recording_id"};
  static const std::set<std::string> kTimes{"start_ns", "end_ns", "start_utc_ns", "end_utc_ns"};
  static const std::set<std::string> kCounts{"recent_seconds", "capture_id"};
  static const std::set<std::string> kLists{"components", "event_types", "severities"};
  const auto *filters = record.find_object_member("filters");
  Require(filters != nullptr && filters->is_object(), kCode, "filters",
          core::ProblemKind::wrong_type);
  for (const auto &[name, value] : filters->as_object()) {
    bool valid = false;
    if (kTexts.contains(name)) {
      valid = text(&value, 1024U);
    } else if (kTimes.contains(name)) {
      valid = value.is_string() && PreviousSessionUtcNs(value).has_value();
    } else if (kCounts.contains(name)) {
      valid = PreviousSessionInteger(value, 1.0);
    } else if (kLists.contains(name)) {
      valid = value.is_array() && !value.as_array().empty() && value.as_array().size() <= 256U &&
              std::all_of(value.as_array().begin(), value.as_array().end(),
                          [&](const CanonicalValue &item) { return text(&item, 1024U); });
    }
    Require(valid, kCode, "filters." + name, core::ProblemKind::invalid_value);
  }
  CanonicalValue::Object payload{
      {"clock_owner", CanonicalValue("headless:" + config_.application_start_id)},
      {"filters", *filters},
      {"schema_version", CanonicalValue("manyforge.history_exported.v1")},
  };
  if (const auto *caller = record.find_object_member("caller"); caller != nullptr) {
    Require(caller->is_object() && caller->as_object().size() <= 7U, kCode, "caller",
            core::ProblemKind::invalid_value);
    for (const auto &[name, value] : caller->as_object()) {
      static const std::set<std::string> kNames{"request_id", "request_key", "source_label", "transport",
                                                "assurance", "principal_id", "client_address"};
      Require(kNames.contains(name) && text(&value, 256U), kCode, "caller", core::ProblemKind::invalid_value);
    }
    payload.emplace_back("caller", *caller);
  }
  std::lock_guard lock(mutex_);
  Require(!shutdown_, "headless_api_closed");
  auto event = MakeHistorianEvent("manyforge.headless", "history_exported", "INFO",
                                  clocks_.monotonic_time_ns(), clocks_.wall_time_ns(),
                                  CanonicalValue(std::move(payload)));
  const auto event_id = event.event_id;
  const bool recorded = historian_.TryEnqueue(std::move(event));
  return CanonicalValue(CanonicalValue::Object{
      {"event_id", CanonicalValue(event_id)},
      {"recorded", CanonicalValue(recorded)},
      {"schema_version", CanonicalValue("manyforge.history_exported_record.v1")},
  });
}

CanonicalValue HeadlessApiCore::HistorianHealth() {
  std::shared_ptr<IRetainedHistoryStore> store;
  {
    std::lock_guard lock(mutex_);
    Require(!shutdown_, "headless_api_closed");
    store = history_store_;
  }
  // S1.10b: History's health is its owner's (the Manager's writer).
  if (auto owner = store->OwnerHealth()) return std::move(*owner);
  std::lock_guard lock(mutex_);
  return AsyncHistorianHealthValue(historian_.Health());
}

namespace {

/// A reference in the schema's JSON form (`ErrorReference`; an integer
/// above 2^53 - 1 as decimal text).
CanonicalValue ErrorReferenceValue(const core::ErrorReference &reference) {
  flatbuffers::FlatBufferBuilder builder(64);
  builder.Finish(link::ErrorReference::Pack(builder, &reference));
  static const int kIndex = link::schema_json::TableIndex("ErrorReference");
  return link::schema_json::ToCanonicalValue(
      flatbuffers::GetRoot<flatbuffers::Table>(builder.GetBufferPointer()), kIndex);
}

}  // namespace

CanonicalValue HeadlessApiCore::RecordActivity(CanonicalValue record) {
  // OD-547 (1), OD-549 (4): the record keeps its error whole; an error no
  // writer keeps yet gets Headless's next reference (memory only).
  std::optional<CanonicalValue> reference;
  std::optional<std::string> error_reference;
  if (const auto *error = record.is_object() ? record.find_object_member("error") : nullptr;
      error != nullptr && error->is_object() && error->find_object_member("code") != nullptr &&
      error->find_object_member("reference") == nullptr) {
    const auto next = error_references_.Next();
    reference = ErrorReferenceValue(next);
    error_reference = core::ErrorReferenceText(next);
    auto members = std::move(record).take_object();
    for (auto &[name, value] : members) {
      if (name != "error") continue;
      auto error_members = std::move(value).take_object();
      error_members.emplace_back("reference", *reference);
      value = CanonicalValue(std::move(error_members));
    }
    record = CanonicalValue(std::move(members));
  }
  std::lock_guard lock(mutex_);
  Require(!shutdown_, "headless_api_closed");
  auto event = ActivityRecordEvent(std::move(record), config_.application_start_id,
                                   clocks_.monotonic_time_ns(),
                                   clocks_.wall_time_ns(), std::move(error_reference));
  const auto event_id = event.event_id;
  const bool recorded = historian_.TryEnqueue(std::move(event));
  CanonicalValue::Object receipt{
      {"event_id", CanonicalValue(event_id)},
      {"recorded", CanonicalValue(recorded)},
      {"schema_version", CanonicalValue("manyforge.activity_record.v1")}};
  if (recorded && reference) receipt.emplace_back("reference", std::move(*reference));
  return CanonicalValue(std::move(receipt));
}

CanonicalValue
HeadlessApiCore::CommitProgramModelAttempt(CanonicalValue record) {
  auto attempt = ProgramModelAttemptEvent(std::move(record));
  std::shared_ptr<IRetainedHistoryStore> store;
  {
    std::lock_guard lock(mutex_);
    Require(!shutdown_, "headless_api_closed");
    store = history_store_;
  }
  // OD-221: the synchronous write runs after the core lock; the store's
  // unique event identity decides "stored" or "duplicate".
  const auto status = store->Append(attempt.event);
  return ProgramModelAttemptReceipt(attempt, status);
}

namespace {

// The current v10 common row carries one neutral addressed command identity:
// `participant_id` {operation_id, ordinal} and `command_id` {operation_id,
// ordinal, generation} (contract 1.5). Optional rule evidence retains its
// existing typed validation.
void ValidateParticipantExtensions(const CanonicalValue& state) {
  for (const auto& participant : RequiredArray(state, "participants")) {
    Require(participant.is_object() &&
                participant.find_object_member("controller_goal_id") == nullptr &&
                participant.find_object_member("controller_goal_generation") == nullptr,
            "headless_operation_event_invalid",
            "participants.controller_goal_id", core::ProblemKind::unknown_member);
    const auto participant_id =
        core::ParseOperationParticipantId(RequiredMember(participant, "participant_id"));
    const auto command_id =
        core::ParseControllerGoalId(RequiredMember(participant, "command_id"));
    Require(participant_id.has_value() && command_id.has_value(),
            "headless_operation_event_invalid",
            "participants.participant_id", core::ProblemKind::wrong_type);
    const auto* rules = participant.find_object_member("io_rule_outcomes");
    if (!rules) continue;
    const auto& capability = RequiredMember(participant, "capability_provider_binding_id");
    const auto& capability_revision =
        RequiredMember(participant, "capability_provider_binding_revision");
    std::optional<core::CapabilityProviderBindingIdentityDTO> capability_binding;
    if (!capability.is_null() || !capability_revision.is_null()) {
      capability_binding = core::CapabilityProviderBindingIdentityDTO{
          core::CapabilityProviderBindingId(RequiredString(participant, "capability_provider_binding_id")),
          core::CapabilityProviderBindingRevision(RequiredString(participant, "capability_provider_binding_revision"))};
    }
    const core::ParticipantBindingIdentityDTO identity{
        core::ControlDomainId(RequiredString(participant, "control_domain_id")),
        core::ControlDomainRevision(RequiredString(participant, "control_domain_revision")),
        core::ControllerParticipantBindingIdentityDTO{
            core::ControlBindingId(RequiredString(participant, "control_binding_id")),
            core::ControlBindingRevision(RequiredString(participant, "control_binding_revision")),
            capability_binding}};
    Require(identity.locally_valid(),
            "headless_operation_event_invalid",
            "participants.control_binding_id", core::ProblemKind::invalid_value);
    const auto decoded = core::DecodeIoRuleOutcomes(content_identity::canonical_json(*rules));
    Require(decoded.ok() && !decoded.value().empty(),
            "headless_operation_event_invalid",
            "participants.io_rule_outcomes", core::ProblemKind::invalid_value);
    // Share the journal's historical chronology and exact containing tuple
    // checks. This observation never grants live execution authority.
    const auto qualified = core::ValidateIoRuleOutcomeParticipant(
        core::OperationNumber(RequiredCounter(state, "operation_id", 1U)),
        core::OperationRevision(RequiredCounter(state, "operation_revision", 1U)),
        *participant_id,
        core::ControllableComponentId(RequiredString(participant, "controllable_component_id")),
        core::CommandTargetId(RequiredString(participant, "command_target_id")),
        *command_id,
        decoded.value());
    Require(qualified.ok(),
            "headless_operation_event_invalid",
            "participants.io_rule_outcomes", core::ProblemKind::mismatch);
  }
}

} // namespace

HeadlessApiCore::ParsedOperationFacts HeadlessApiCore::ParseOperationFacts(
    const CanonicalValue &state, const CanonicalValue *intent,
    const bool captured_origin_allowed, const bool terminal_facts_allowed,
    const bool preemption_allowed) {
  const auto parse_participants = [&](const CanonicalValue::Array &participants,
                                      const bool allow_facts) {
    ParsedOperationFacts result;
    for (const auto &participant : participants) {
      Require(participant.is_object(),
              "headless_operation_event_invalid",
              "participants", core::ProblemKind::wrong_type);
      Require(participant.find_object_member("automatic_retry_context") ==
                  nullptr,
              "headless_operation_event_invalid",
              "participants.automatic_retry_context", core::ProblemKind::unknown_member);
      const auto *error = participant.find_object_member("terminal_error");
      const auto *state_value = participant.find_object_member("state");
      const std::string_view participant_state =
          state_value && state_value->is_string() ? state_value->as_string()
                                                  : std::string_view{};
      if (const auto *fact = participant.find_object_member("terminal_fact")) {
        Require(allow_facts && fact->is_object() &&
                    fact->as_object().size() == 3U,
                "headless_operation_event_invalid",
                "participants.terminal_fact", core::ProblemKind::unknown_member);
        Require(IsOperationFaultState(participant_state) ||
                    IsNormalOperationTerminal(participant_state),
                "headless_operation_event_invalid",
                "participants.state", core::ProblemKind::mismatch);
        const auto kind = RequiredString(*fact, "kind");
        const auto effect = RequiredString(*fact, "effect");
        Require((kind == "computed_completion" || kind == "local_failure" ||
                 kind == "cancelled_before_dispatch" ||
                 kind == "preempted_by_addressed_stop" ||
                 kind == "preempted_by_replacement") &&
                    (effect == "no_effect" || effect == "effect_settled" ||
                     effect == "effect_uncertain"),
                "headless_operation_event_invalid",
                "participants.terminal_fact", core::ProblemKind::unsupported);
        const auto &fact_error = RequiredMember(*fact, "error");
        // Each error is null or a typed error (LinkError, OD-516 (3.2)).
        const auto validate_error_shape = [](const CanonicalValue &value) {
          if (!value.is_null())
            static_cast<void>(StoredError(value, "participants.terminal_error",
                                          "headless_operation_event_invalid"));
        };
        validate_error_shape(fact_error);
        Require(error != nullptr,
                "headless_operation_event_invalid",
                "participants.terminal_error", core::ProblemKind::missing);
        validate_error_shape(*error);
        if (kind == "preempted_by_replacement") {
          const auto *preemption = state.find_object_member("preemption");
          Require(preemption_allowed && preemption &&
                      RequiredString(*preemption, "kind") == "preempted" &&
                      participant_state == "stopped" &&
                      effect == "effect_settled" && fact_error.is_null(),
                  "headless_operation_event_invalid",
                  "participants.terminal_fact", core::ProblemKind::mismatch);
        }
        result.terminal_facts_present = true;
      }
      const auto *scope = participant.find_object_member("execution_scope");
      if (scope) {
        Require(captured_origin_allowed && scope->is_object() &&
                    scope->as_object().size() == 2U,
                "headless_operation_event_invalid",
                "participants.execution_scope", core::ProblemKind::unknown_member);
        const auto &node = RequiredString(*scope, "node_instance_id");
        static_cast<void>(RequiredCounter(*scope, "node_attempt_id", 1U));
        Require(node.size() <= 128U && node.find('\0') == std::string::npos,
                "headless_operation_event_invalid",
                "participants.execution_scope.node_instance_id", core::ProblemKind::invalid_identifier);
        result.captured_origin = true;
      }
    }
    return result;
  };
  Require(state.find_object_member("motion_retry_candidate") == nullptr &&
              state.find_object_member("motion_retry_disposition") == nullptr,
          "headless_operation_event_invalid",
          "operation_state", core::ProblemKind::unknown_member);
  auto result = parse_participants(RequiredArray(state, "participants"),
                                   terminal_facts_allowed);
  if (result.captured_origin) {
    const auto &order = RequiredMember(state, "journal_capture_order");
    Require(order.is_string() &&
                JournalNonnegativeInt64(order, "journal_capture_order") > 0,
            "headless_operation_event_invalid",
            "journal_capture_order", core::ProblemKind::invalid_value);
  }
  if (const auto *preemption = state.find_object_member("preemption")) {
    Require(preemption_allowed && result.captured_origin &&
                preemption->is_object() && preemption->as_object().size() == 2U,
            "headless_operation_event_invalid",
            "preemption", core::ProblemKind::incomplete);
    const auto kind = RequiredString(*preemption, "kind");
    const auto &by = RequiredMember(*preemption, "by");
    Require((kind == "preempted" || kind == "superseded_unsent") &&
                by.is_object() && by.as_object().size() == 3U,
            "headless_operation_event_invalid",
            "preemption", core::ProblemKind::unknown_member);
    const auto operation = RequiredCounter(by, "operation_id", 1U);
    const auto &node = RequiredString(by, "node_instance_id");
    static_cast<void>(RequiredCounter(by, "node_attempt_id", 1U));
    Require(node.size() <= 128U && node.find('\0') == std::string::npos &&
                operation != RequiredCounter(state, "operation_id", 1U),
            "headless_operation_event_invalid",
            "preemption.by.node_instance_id", core::ProblemKind::invalid_value);
    result.preemption_present = true;
  }
  if (intent && intent->is_object()) {
    if (const auto *participants = intent->find_object_member("participants")) {
      Require(participants->is_array(),
              "headless_operation_event_invalid",
              "intent.participants", core::ProblemKind::wrong_type);
      static_cast<void>(parse_participants(participants->as_array(), false));
    }
  }
  return result;
}
namespace {
/// OD-547 (4): the reference of the errors a Kernel journal row holds under
/// the row's own identity. The Kernel's journal writer sets the reference
/// (its writer epoch, the row's sequence) on each error of the row that has
/// none (journal_record.hpp JournalRecord::sequence), so the error (an object
/// with code, details and reference) whose reference names this row's
/// sequence is one the row is the record of. Sequences are unique in the
/// journal across starts. An error that came with a peer's reference keeps
/// it; its whole record is the peer's.
std::optional<std::string> RowErrorReference(const CanonicalValue &value,
                                             const std::uint64_t row_sequence) {
  if (value.is_array()) {
    for (const auto &item : value.as_array())
      if (auto reference = RowErrorReference(item, row_sequence)) return reference;
    return std::nullopt;
  }
  if (!value.is_object()) return std::nullopt;
  const auto *reference = value.find_object_member("reference");
  if (reference != nullptr && reference->is_object() &&
      value.find_object_member("code") != nullptr &&
      value.find_object_member("details") != nullptr) {
    const auto error = core::ErrorFromCanonicalValue(value);
    if (error.reference != nullptr && error.reference->sequence == row_sequence)
      return core::ErrorReferenceText(*error.reference);
  }
  for (const auto &[name, member] : value.as_object()) {
    static_cast<void>(name);
    if (auto found = RowErrorReference(member, row_sequence)) return found;
  }
  return std::nullopt;
}
}  // namespace

void HeadlessApiCore::RaiseIoAnomalyAlarm(const std::string &component_id,
                                          const std::string &anomaly,
                                          const std::string &error_reference,
                                          const std::string &event_id) {
  std::lock_guard lock(mutex_);
  Require(!shutdown_, "headless_api_closed");
  // The row is already committed to History: a refused activation never fails
  // the operation-event feed (it would rewind and pause the ingestion of every
  // later row, Stop rows included). The alarm owner counts the refusal
  // (rejected_updates) and reports capacity exhaustion as health; nothing is
  // kept here. Active, then returned at once: the occurrence stays listed
  // until acknowledged and blocks nothing (as the carried-object-lost alarm).
  // Own source (OD-579 (9)); the evidence names the record by both ids.
  const auto submit = [&](const bool active) {
    return SubmitAdapterUpdateLocked(
        io_anomaly_adapter_, "manyforge.io." + anomaly,
        AlarmSubject{"component", component_id, {}}, active,
        CanonicalValue(CanonicalValue::Object{{"anomaly", CanonicalValue(anomaly)},
                                              {"error_reference", CanonicalValue(error_reference)},
                                              {"record_id", CanonicalValue(event_id)}}),
        CanonicalValue(CanonicalValue::Object{}), {error_reference, event_id});
  };
  try {
    static_cast<void>(DeliverFactsLocked(submit(true).lifecycle_facts));
  } catch (const OperatorAlarmError &) {
    return;
  }
  static_cast<void>(DeliverFactsLocked(submit(false).lifecycle_facts));
}

CanonicalValue HeadlessApiCore::IngestOperationEvent(
    const std::uint64_t source_sequence,
    std::string record_kind, std::optional<std::string> request_key,
    const std::optional<std::uint64_t> operation_id,
    const std::optional<std::uint64_t> operation_revision,
    const std::int64_t occurred_at_ns, const std::int64_t occurred_at_utc_ns,
    CanonicalValue journal_payload,
    std::string payload_digest) {
  const bool has_operation_id = operation_id.has_value();
  const bool has_operation_revision = operation_revision.has_value();
  // Stop state model: one acceptance and one completion row per Stop event
  // (payload `manyforge.stop_event.v1`); neither names a request key column
  // or an operation.
  const bool stop_event_accepted = record_kind == "stop_event_accepted";
  const bool stop_event_completed = record_kind == "stop_event_completed";
  // Active TCP: one History event per confirmed change (robot,
  // old -> new entry, source, offset sent), carried in the journal payload.
  const bool active_tcp_projection = record_kind == "active_tcp_changed";
  // OD-579 (10): one merged I/O anomaly record, a non-operation row; its
  // alarm (reaction `alarm`) is raised here, from the committed record.
  const bool io_anomaly_projection = record_kind == "io_anomaly_recorded";
  const bool rule_state_projection = record_kind == "interrupt_rule_state_changed";
  const bool data_exchange_projection = record_kind == "data_exchange_finished";
  // The cell latched, or its latch cleared. The components that caused it have
  // their own alarms; this row says when the cell refused commands.
  const bool cell_latch_projection = record_kind == "cell_latch_changed";
  const bool independent_row = active_tcp_projection || io_anomaly_projection ||
                               rule_state_projection || data_exchange_projection ||
                               cell_latch_projection;
  const bool stop_event_row = stop_event_accepted || stop_event_completed;
  Require(source_sequence != 0U &&
              source_sequence <= kMaximumSafeInteger && !record_kind.empty() &&
              has_operation_id == has_operation_revision &&
              ((stop_event_row || independent_row) != has_operation_id) &&
              (!has_operation_id ||
               (*operation_id != 0U && *operation_id <= kMaximumSafeInteger &&
                *operation_revision != 0U &&
                *operation_revision <= kMaximumSafeInteger)) &&
              occurred_at_ns >= 0 && occurred_at_utc_ns >= 0 &&
              (!request_key.has_value() || IsRequestKeyText(*request_key)) &&
              content_identity::is_sha256_digest(payload_digest) &&
              journal_payload.is_object(),
          "headless_operation_event_invalid",
          "event", core::ProblemKind::invalid_value);
  const std::set<std::string_view> supported_kinds{"operation_accepted",
                                                   "control_accepted",
                                                   "stop_event_accepted",
                                                   "stop_event_completed",
                                                   "runtime_scale_accepted",
                                                   "interrupt_rule_state_changed",
                                                   "active_tcp_changed",
                                                   "io_anomaly_recorded",
                                                   "data_exchange_finished",
                                                   "cell_latch_changed",
                                                   "operation_prepared",
                                                   "state_observed"};
  Require(supported_kinds.contains(record_kind),
          "headless_operation_event_invalid",
          "record_kind", core::ProblemKind::unsupported);
  const auto payload_json = content_identity::canonical_json(journal_payload);
  Require(content_identity::sha256_digest(payload_json) == payload_digest &&
              (independent_row || stop_event_row ||
               RequiredString(journal_payload, "record_kind") == record_kind),
          "headless_operation_event_invalid",
          "journal_payload", core::ProblemKind::mismatch);
  const CanonicalValue *operation_state = nullptr;
  std::optional<std::uint64_t> stop_event_id;
  std::optional<std::uint64_t> stop_duration_ns;
  std::optional<std::string> stop_result;
  std::optional<core::ErrorDTO> exchange_error;
  std::string exchange_alarm;
  bool cell_latched = false;
  if (active_tcp_projection) {
    Require(!request_key &&
                RequiredString(journal_payload, "api_version") ==
                    "manyforge.active_tcp_change.v3" &&
                !RequiredString(journal_payload, "component_id").empty(),
            "headless_operation_event_invalid",
            "journal_payload.api_version", core::ProblemKind::version_unsupported);
  } else if (io_anomaly_projection) {
    constexpr auto anomaly_invalid = "headless_operation_event_invalid";
    Require(!request_key, anomaly_invalid, "request_key", core::ProblemKind::not_allowed);
    const auto anomaly = RequiredString(journal_payload, "anomaly");
    Require(RequiredString(journal_payload, "api_version") == "manyforge.io_anomaly_recorded.v1" &&
                !RequiredString(journal_payload, "component_id").empty(),
            anomaly_invalid, "journal_payload.api_version", core::ProblemKind::version_unsupported);
    Require(anomaly == "output_overwritten" || anomaly == "wrong_io_seq_number" ||
                anomaly == "output_externally_set",
            anomaly_invalid, "journal_payload.anomaly", core::ProblemKind::unsupported);
    Require(RequiredMember(journal_payload, "alarm").is_bool() &&
                RequiredMember(journal_payload, "error").is_object() &&
                RowErrorReference(journal_payload, source_sequence).has_value(),
            anomaly_invalid, "journal_payload.error", core::ProblemKind::invalid_value);
  } else if (rule_state_projection) {
    Require(!request_key,
            "headless_operation_event_invalid",
            "request_key", core::ProblemKind::not_allowed);
    ValidateInterruptRuleStateProjection(journal_payload);
  } else if (cell_latch_projection) {
    cell_latched = RequiredBool(journal_payload, "latched");
    const auto &duration = RequiredMember(journal_payload, "duration_ns");
    if (!duration.is_null())
      static_cast<void>(JournalNonnegativeInt64(duration, "journal_payload.duration_ns"));
    Require(!request_key &&
                RequiredString(journal_payload, "api_version") == "manyforge.cell_latch_changed.v1" &&
                cell_latched == duration.is_null() &&
                !RequiredArray(journal_payload, "causes").empty(),
            "headless_operation_event_invalid", "journal_payload", core::ProblemKind::mismatch);
  } else if (data_exchange_projection) {
    constexpr auto code = "headless_operation_event_invalid";
    const auto outcome = RequiredString(journal_payload, "outcome");
    const auto &error = RequiredMember(journal_payload, "error");
    const auto &priority = RequiredMember(journal_payload, "alarm_priority");
    const auto duration_ns = JournalNonnegativeInt64(
        RequiredMember(journal_payload, "duration_ns"), "journal_payload.duration_ns");
    const bool completed = outcome == "completed";
    Require(!request_key &&
                RequiredString(journal_payload, "api_version") == "manyforge.data_exchange_finished.v1" &&
                !RequiredString(journal_payload, "component_id").empty() &&
                !RequiredString(journal_payload, "operation").empty() &&
                (completed || outcome == "not_performed" || outcome == "effect_unknown" || outcome == "cancelled") &&
                completed == error.is_null() && duration_ns <= occurred_at_ns &&
                (completed ? priority.is_null() && RequiredArray(journal_payload, "error_details").empty()
                           : RequiredArray(journal_payload, "outputs").empty()),
            code, "journal_payload", core::ProblemKind::mismatch);
    if (!completed) {
      exchange_error = StoredError(error, "journal_payload.error", code);
      if (!priority.is_null()) {
        const auto token = priority.is_string() ? priority.as_string() : "";
        Require(token == "low" || token == "medium" || token == "high" || token == "critical",
                code, "journal_payload.alarm_priority", core::ProblemKind::unsupported);
        exchange_alarm = "manyforge.runtime.data_exchange_" + token;
      }
    }
  } else if (stop_event_row) {
    // The rows carry the Kernel's event record as written (contract §5.11);
    // History keeps the payload whole and derives severity and duration.
    stop_event_id = RequiredCounter(journal_payload, "event_id", 1U);
    const auto token_in = [&](const std::string_view name,
                              std::initializer_list<std::string_view> tokens) {
      const auto token = RequiredString(journal_payload, name);
      return std::ranges::find(tokens, std::string_view(token)) != tokens.end();
    };
    const auto covered_valid = [&](const bool completed) {
      for (const auto &entry : RequiredArray(journal_payload, "covered")) {
        static_cast<void>(RequiredCounter(entry, "operation_id", 1U));
        static_cast<void>(RequiredCounter(entry, "participant_ordinal", 1U));
        static_cast<void>(RequiredBool(entry, "started"));
        if (completed) {
          const auto phase = RequiredString(entry, "phase");
          if (phase != "stopping" && phase != "stopped" && phase != "failed")
            return false;
          static_cast<void>(RequiredBool(entry, "escalated"));
          static_cast<void>(RequiredBool(entry, "stop_path_collision"));
          if (RequiredMember(entry, "containing_stage_index").is_null() !=
              RequiredMember(entry, "containing_stage_kind").is_null())
            return false;
          if (const auto *deviation = entry.find_object_member("deviation")) {
            for (const auto &failed : RequiredArray(*deviation, "failed_stages")) {
              static_cast<void>(RequiredCounter(failed, "stage_index", 0U));
              static_cast<void>(RequiredString(failed, "stage_kind"));
              static_cast<void>(StoredError(RequiredMember(failed, "error"),
                                            "journal_payload.covered.deviation.failed_stages.error",
                                            "headless_operation_event_invalid"));
            }
            for (const auto &refused : RequiredArray(*deviation, "refused_modes"))
              static_cast<void>(RequiredString(refused, "mode"));
            if (const auto *lost = deviation->find_object_member("monitoring_lost"))
              static_cast<void>(StoredError(*lost, "journal_payload.covered.deviation.monitoring_lost",
                                            "headless_operation_event_invalid"));
          }
        }
      }
      return true;
    };
    const auto accepted_at_ns = JournalNonnegativeInt64(
        RequiredMember(journal_payload, "accepted_at_ns"),
        "journal_payload.accepted_at_ns");
    Require(!request_key &&
                RequiredString(journal_payload, "schema_version") ==
                    "manyforge.stop_event.v1" &&
                RequiredString(journal_payload, "row") ==
                    (stop_event_accepted ? "accepted" : "completed") &&
                !RequiredString(journal_payload, "applied").empty() &&
                covered_valid(stop_event_completed),
            "headless_operation_event_invalid",
            "journal_payload", core::ProblemKind::mismatch);
    if (stop_event_accepted) {
      Require(IsRequestKeyText(RequiredString(journal_payload, "request_key")) &&
                  !RequiredString(journal_payload, "requested").empty() &&
                  !RequiredString(journal_payload, "widen_reason").empty() &&
                  RequiredMember(journal_payload, "reason").is_string() &&
                  RequiredMember(journal_payload, "source_label").is_string() &&
                  RequiredMember(journal_payload, "attribution").is_object() &&
                  RequiredArray(journal_payload, "groups").size() <=
                      RequiredCounter(journal_payload, "group_count") &&
                  RequiredArray(journal_payload, "stale_diagnostics").size() <=
                      RequiredCounter(journal_payload, "stale_total"),
              "headless_operation_event_invalid",
              "journal_payload", core::ProblemKind::invalid_value);
    } else {
      const auto completed_at_ns = JournalNonnegativeInt64(
          RequiredMember(journal_payload, "completed_at_ns"),
          "journal_payload.completed_at_ns");
      Require(token_in("result",
                       {"no_effect", "stopped", "stopped_escalated", "some_failed"}) &&
                  completed_at_ns >= accepted_at_ns,
              "headless_operation_event_invalid",
              "journal_payload.result", core::ProblemKind::invalid_value);
      stop_duration_ns =
          static_cast<std::uint64_t>(completed_at_ns - accepted_at_ns);
      stop_result = RequiredString(journal_payload, "result");
    }
  } else {
    const auto record_api = RequiredString(journal_payload, "api_version");
    Require(record_api == "manyforge.operation_journal_record.v11",
            "headless_operation_event_invalid",
            "journal_payload.api_version", core::ProblemKind::version_unsupported);
    operation_state = &RequiredMember(journal_payload, "operation_state");
    const auto *capture_order =
        operation_state->find_object_member("journal_capture_order");
    Require(capture_order == nullptr ||
                (capture_order->is_string() &&
                 JournalNonnegativeInt64(*capture_order,
                                         "operation_state.journal_capture_order") > 0),
            "headless_operation_event_invalid",
            "operation_state.journal_capture_order", core::ProblemKind::invalid_value);
    Require(operation_state->is_object() &&
                RequiredCounter(*operation_state, "operation_id", 1U) ==
                    *operation_id &&
                RequiredCounter(*operation_state, "operation_revision", 1U) ==
                    *operation_revision,
            "headless_operation_event_invalid",
            "operation_state", core::ProblemKind::mismatch);
    // "Did this operation have a Stop": its `stop_event_id` (stop state
    // model H2), an event id or null.
    const auto &stop_event = RequiredMember(*operation_state, "stop_event_id");
    if (!stop_event.is_null())
      static_cast<void>(RequiredCounter(*operation_state, "stop_event_id", 1U));
    ValidateParticipantExtensions(*operation_state);
    // Rows are History records (OD-205 (b)): validated, never alarm input.
    static_cast<void>(ParseOperationFacts(
        *operation_state, journal_payload.find_object_member("intent"), true, true, true));
  }
  const auto event_type = OperationHistoryEventType(record_kind, journal_payload);
  // Handling a failure changes its alarm disposition, not its history class.
  const bool stopped_with_error =
      operation_state != nullptr &&
      RequiredString(*operation_state, "state") == "stopped" &&
      std::ranges::any_of(RequiredArray(*operation_state, "participants"),
                          [](const auto &participant) {
                            const auto *error = participant.find_object_member(
                                "terminal_error");
                            return error != nullptr && !error->is_null();
                          });
  const auto severity =
      exchange_error || stopped_with_error || stop_result == "some_failed" ||
              (operation_state != nullptr &&
               IsOperationFaultState(RequiredString(*operation_state, "state")))
          ? "ERROR"
      : (stop_result == "stopped_escalated" || io_anomaly_projection || cell_latched)
          ? "WARN"
          : "INFO";
  const auto native_record_digest = content_identity::framed_sha256(
      "manyforge-operation-journal-event", "v1",
      CanonicalValue(CanonicalValue::Object{
          {"occurred_at_ns",
           content_identity::nonnegative_int64_value(occurred_at_ns)},
          {"occurred_at_utc_ns",
           content_identity::nonnegative_int64_value(occurred_at_utc_ns)},
          {"operation_id", operation_id.has_value()
                               ? Number(*operation_id, "operation_id")
                               : CanonicalValue(nullptr)},
          {"operation_revision",
           operation_revision.has_value()
               ? Number(*operation_revision, "operation_revision")
               : CanonicalValue(nullptr)},
          {"payload_digest", CanonicalValue(payload_digest)},
          {"record_kind", CanonicalValue(record_kind)},
          {"request_key", OptionalStringValue(request_key)},
          {"source_sequence", Number(source_sequence, "source_sequence")},
      }));

  {
    std::lock_guard lock(mutex_);
    Require(!shutdown_, "headless_api_closed");
    RegisterOperationSourceLocked();
  }

  CanonicalValue::Object history_fields{
      {"application_start_id", CanonicalValue(config_.application_start_id)},
      {"journal_payload", journal_payload},
      {"native_sequence", Number(source_sequence, "native_sequence")},
      {"operation_id", operation_id.has_value()
                           ? Number(*operation_id, "operation_id")
                           : CanonicalValue(nullptr)},
      {"operation_revision",
       operation_revision.has_value()
           ? Number(*operation_revision, "operation_revision")
           : CanonicalValue(nullptr)},
      {"payload_digest", CanonicalValue(payload_digest)},
      {"record_kind", CanonicalValue(record_kind)},
      {"request_key", OptionalStringValue(request_key)},
      {"schema_version",
       CanonicalValue("manyforge.operation_history_event.v3")},
  };
  if (stop_event_id.has_value()) {
    history_fields.emplace_back("stop_event_id",
                                Number(*stop_event_id, "stop_event_id"));
  }
  if (stop_duration_ns.has_value()) {
    history_fields.emplace_back("duration_ns",
                                Number(*stop_duration_ns, "duration_ns"));
  }
  // OD-547 (4): this record holds the row's errors whole; their reference
  // resolves to it (an indexed top-level key).
  if (auto error_reference = RowErrorReference(journal_payload, source_sequence))
    history_fields.emplace_back("error_reference", CanonicalValue(std::move(*error_reference)));
  CanonicalValue history_payload(std::move(history_fields));
  std::optional<std::string> event_id;
  auto projected = [&]() -> std::variant<HistorianEvent, core::ErrorDTO> {
    try {
      auto event = MakeHistorianEvent("manyforge.runtime", event_type, severity,
                                      occurred_at_ns, occurred_at_utc_ns,
                                      std::move(history_payload));
      event_id = event.event_id;
      return event;
    } catch (const std::exception &error) {
      return DeliveryFailure(error);
    } catch (...) {
      return DeliveryFailure();
    }
  }();
  using Ingest = AsyncEventHistorian::OperationIngest;
  const auto status = historian_.IngestOperation(source_sequence, native_record_digest,
                                                 std::move(projected));
  Require(status != Ingest::kIdentityConflict, "headless_operation_event_identity_conflict",
          "native_sequence", core::ProblemKind::mismatch);
  if (status != Ingest::kIngested) event_id.reset();
  // OD-579 (10): one alarm per committed anomaly record, raised only when this
  // call committed the row (a re-delivered row, already ingested, raises
  // nothing: the native journal sequence is the dedup). A refused update is
  // the typed error of this call.
  if (io_anomaly_projection && status == Ingest::kIngested &&
      RequiredMember(journal_payload, "alarm").as_bool())
    RaiseIoAnomalyAlarm(RequiredString(journal_payload, "component_id"),
                        RequiredString(journal_payload, "anomaly"),
                        RowErrorReference(journal_payload, source_sequence).value_or(std::string{}),
                        event_id.value_or(std::string{}));

  // Each declared exchange alarm is one occurrence with its own History
  // evidence. Peer conditions come from the component state independently.
  if (event_id && exchange_error && !exchange_alarm.empty()) {
    const auto &error = RequiredMember(journal_payload, "error");
    CanonicalValue::Object details{
        {"operation", RequiredMember(journal_payload, "operation")},
        {"outcome", RequiredMember(journal_payload, "outcome")},
        {"error_code", RequiredMember(error, "code")}};
    if (exchange_error->reference)
      details.emplace_back("error_reference",
                           CanonicalValue(core::ErrorReferenceText(*exchange_error->reference)));
    CanonicalValue::Object correlations;
    for (const auto key : {"program_run_id", "node_instance_id", "node_attempt_id"})
      correlations.emplace_back(key, RequiredMember(journal_payload, key));
    std::lock_guard lock(mutex_);
    RegisterAdapterEpochLocked(data_exchange_occurrence_adapter_,
                               config_.application_start_id + ".data-exchange-occurrences");
    const AlarmSubject occurrence{"data_exchange_occurrence",
        RequiredString(journal_payload, "component_id") + "/" + std::to_string(source_sequence), {}};
    for (const bool active : {true, false}) {
      const auto mutation = SubmitAdapterUpdateLocked(
          data_exchange_occurrence_adapter_, exchange_alarm, occurrence, active,
          CanonicalValue(details), CanonicalValue(correlations), {*event_id});
      static_cast<void>(DeliverFactsLocked(mutation.lifecycle_facts));
    }
    alarm_owner_.CompleteSourceSnapshot(data_exchange_occurrence_adapter_.source_id,
                                        data_exchange_occurrence_adapter_.source_epoch,
                                        AlarmConditionQuality::kGood);
  }
  return CanonicalValue(CanonicalValue::Object{
      {"event_id", OptionalStringValue(event_id)},
      {"native_sequence", Number(source_sequence, "native_sequence")},
      {"schema_version", CanonicalValue("manyforge.operation_event_ingest.v1")},
      {"status", CanonicalValue(status == Ingest::kAwaitingRoom ? "awaiting_room"
                               : status == Ingest::kAlreadyIngested ? "already_ingested"
                                                                   : "ingested")},
  });
}

CanonicalValue HeadlessApiCore::CompleteOperationEventSnapshot(
    const std::uint64_t through_source_sequence) {
  Require(through_source_sequence <= kMaximumSafeInteger,
          "headless_operation_event_invalid",
          "through_source_sequence", core::ProblemKind::out_of_range);
  {
    std::lock_guard lock(mutex_);
    Require(!shutdown_, "headless_api_closed");
    RegisterOperationSourceLocked();
  }
  Require(through_source_sequence == historian_.IngestedOperationSequence(),
      "headless_operation_event_snapshot_incomplete",
      "through_source_sequence", core::ProblemKind::mismatch);

  // The operation source's quality follows the operations table
  // (`ObserveOperationTable`), independently of the journal cursor.
  return CanonicalValue(CanonicalValue::Object{
      {"native_sequence", Number(through_source_sequence, "native_sequence")},
      {"schema_version",
       CanonicalValue("manyforge.operation_event_snapshot.v2")},
      {"status", CanonicalValue("complete")},
  });
}

CanonicalValue HeadlessApiCore::MarkOperationEventSourceUnknown() {
  std::lock_guard lock(mutex_);
  Require(!shutdown_, "headless_api_closed");
  // Before the first event of this start the source is not registered yet,
  // so there is nothing to mark.
  const bool current = !operation_adapter_.source_epoch.empty();
  if (current) {
    alarm_owner_.MarkSourceQualityUnknown(operation_adapter_.source_id,
                                          operation_adapter_.source_epoch);
  }
  return CanonicalValue(CanonicalValue::Object{
      {"schema_version",
       CanonicalValue("manyforge.operation_event_source_quality.v2")},
      {"status", CanonicalValue(current ? "marked_unknown" : "stale_ignored")},
  });
}

void HeadlessApiCore::Shutdown() {
  {
    std::lock_guard lock(mutex_);
    if (shutdown_) {
      return;
    }
    shutdown_ = true;
  }
  historian_.Shutdown();
  history_store_->Close();
  owner_lock_.reset();
}

HeadlessRuntimeSnapshot HeadlessApiCore::RefreshLocked() {
  auto runtime = runtime_aggregator_.Evaluate();
  SynchronizeAlarmResourceRegistryLocked(runtime);
  RefreshRuntimeHealthAdapterLocked(runtime);
  RefreshSceneAdapterLocked(runtime);
  SynchronizeHistoryLossAlarmLocked();
  static_cast<void>(ReturnComponentOfflinesLocked());
  // Only a refresh that completed every alarm source makes them current, as
  // of the instant the sources were observed (never later).
  alarm_sources_refreshed_at_ns_.store(runtime.projected_at_ns,
                                       std::memory_order_release);
  alarm_owner_.ReconcileHealth(kAlarmSourceRefreshOverdueHealthCode);
  return runtime;
}

HeadlessApiCore::PublicationAssets &
HeadlessApiCore::PublicationAssetsLocked(const HeadlessRuntimeSnapshot &runtime) {
  auto run = applied_projection_.PublicationOf(runtime.root);
  // A new publication's products are its own (OD-640): none carried over.
  if (publication_assets_ == nullptr ||
      !AppliedProgramProjection::SamePublication(*publication_assets_->run, *run)) {
    publication_assets_ = std::make_unique<PublicationAssets>();
    publication_assets_->run = std::move(run);
  }
  return *publication_assets_;
}

std::shared_ptr<const manyforge::deployment::RetainedBundle>
HeadlessApiCore::PublicationBundleOf(const AppliedRunStart &run,
                                     const std::string_view retained_bundle_id,
                                     const std::string_view graph_revision,
                                     const std::string_view invalid_code,
                                     const std::string_view unavailable_code) const {
  std::shared_ptr<const manyforge::deployment::RetainedBundle> selected;
  try {
    selected = AppliedProgramProjection::PublicationBundle(run);
  } catch (const std::exception &error) {
    auto failure = core::MakeError(std::string(invalid_code));
    core::SetCause(failure,
                   core::CauseOf(error, std::string(invalid_code), kProducer));
    throw OperatorAlarmError(std::move(failure));
  }
  if (selected == nullptr) {
    Fail(std::string(unavailable_code));
  }
  Require(selected->value().cell_graph.cell_id.value() == config_.cell_id &&
              selected->value().cell_graph.graph_revision.value() ==
                  graph_revision &&
              selected->retained_bundle_id().value() == retained_bundle_id,
          std::string(invalid_code),
          "managed_selection", core::ProblemKind::mismatch);
  return selected;
}

HeadlessApiCore::PublicationProduct
HeadlessApiCore::BuildPublicationProduct(const PublicationProductMissing &need) const {
  PublicationProduct built{need.run, need.kind, nullptr, std::nullopt, nullptr};
  try {
    // The read checked the publication's bundle before it asked.
    const auto bundle = AppliedProgramProjection::PublicationBundle(*need.run);
    if (need.kind == PublicationProductMissing::Kind::kViewerModel) {
      const auto &viewer_product = bundle->value().compiled_products.viewer_model;
      std::optional<deployment::VerifiedRetainedViewerModel> selected;
      try {
        selected = viewer_model_source_.get_verified(deployment::RetainedViewerModelQuery{
            bundle->retained_bundle_id(), viewer_product->product_id});
      } catch (const std::exception &error) {
        auto failure = core::MakeError("viewer_model_asset_invalid");
        core::SetCause(failure,
                       core::CauseOf(error, "viewer_model_asset_invalid", kProducer));
        throw OperatorAlarmError(std::move(failure));
      }
      Require(selected.has_value(),
              "viewer_model_asset_unavailable",
              "compiled_products.viewer_model", core::ProblemKind::missing);
      built.viewer_model =
          std::make_shared<deployment::VerifiedRetainedViewerModel>(
              std::move(*selected));
    } else {
      try {
        built.source_model = source_model_projection_.Project(*bundle);
      } catch (const SourceModelProjectionError &error) {
        throw OperatorAlarmError(
            core::ProblemError(error.problem())
                .Within("projection")
                .AsError("source_model_projection_invalid"));
      }
    }
  } catch (...) {
    built.error = std::current_exception();
  }
  return built;
}

bool HeadlessApiCore::InstallPublicationProductLocked(
    PublicationProduct &built, const PublicationProductMissing &need) {
  if (publication_assets_ == nullptr || built.kind != need.kind ||
      !AppliedProgramProjection::SamePublication(*publication_assets_->run, *built.run))
    return false;
  auto &slot = built.kind == PublicationProductMissing::Kind::kViewerModel
                   ? publication_assets_->viewer_model
                   : publication_assets_->source_model;
  // The first installed answer of the publication stands.
  if (!slot.has_value()) slot = std::move(built);
  return true;
}

CanonicalValue HeadlessApiCore::NodeEnvironmentProjectionLocked(
    const HeadlessRuntimeSnapshot &runtime) {
  return applied_projection_.NodeEnvironment(runtime.root);
}

CanonicalValue HeadlessApiCore::SourceModelProjectionLocked(
    const HeadlessRuntimeSnapshot &runtime) {
  const auto &manager_section = RequiredSection(runtime.root, "manager");
  const auto &manager_payload = RequiredMember(manager_section, "payload");
  if (std::holds_alternative<std::nullptr_t>(manager_payload.storage())) {
    CoreFail("source_model_projection_unavailable", "manager.payload", core::ProblemKind::missing);
  }
  Require(manager_payload.is_object(),
          "source_model_projection_invalid",
          "manager.payload", core::ProblemKind::wrong_type);
  const auto &active = RequiredMember(manager_payload, "active");
  const auto retained_bundle_id = RequiredString(active, "retained_bundle_id");
  const auto graph_revision = RequiredString(active, "graph_revision");
  const auto manager_ready = RequiredBool(manager_payload, "manager_ready");
  const auto &manager_runtime = RequiredMember(manager_payload, "runtime");
  const auto manager_converged = RequiredBool(manager_runtime, "converged");
  Require(manager_ready == manager_converged,
          "source_model_projection_invalid",
          "manager.payload.manager_ready", core::ProblemKind::mismatch);

  auto &assets = PublicationAssetsLocked(runtime);
  static_cast<void>(PublicationBundleOf(
      *assets.run, retained_bundle_id, graph_revision,
      "source_model_projection_invalid", "source_model_projection_unavailable"));
  if (!assets.source_model.has_value())
    throw PublicationProductMissing{assets.run,
                                    PublicationProductMissing::Kind::kSourceModel};
  if (assets.source_model->error != nullptr)
    std::rethrow_exception(assets.source_model->error);
  const auto &projection = *assets.source_model->source_model;
  const auto semantic_digest = content_identity::framed_sha256(
      kSourceModelProjectionIdentityDomain, kSourceModelProjectionApiVersion,
      projection);
  if (source_model_generation_ == 0U) {
    source_model_generation_ = 1U;
  } else if (semantic_digest != previous_source_model_digest_) {
    Require(source_model_generation_ < kMaximumSafeInteger,
            "source_model_projection_invalid",
            "source_generation", core::ProblemKind::out_of_range);
    ++source_model_generation_;
  }
  previous_source_model_digest_ = semantic_digest;

  CanonicalValue::Object result = projection.as_object();
  result.emplace_back(
      "source",
      CanonicalValue(CanonicalValue::Object{
          {"available", RequiredMember(manager_section, "available")},
          {"freshness", RequiredMember(manager_section, "freshness")},
          {"known_gaps", RequiredMember(manager_section, "known_gaps")},
          {"projection_generation",
           Number(source_model_generation_, "projection_generation")},
          {"receiver_age_ns",
           RequiredMember(manager_section, "receiver_age_ns")},
          {"selection_projection_generation",
           RequiredMember(manager_section, "projection_generation")},
          {"selection_source_content_digest",
           RequiredMember(manager_section, "source_content_digest")},
          {"selection_source_generation",
           RequiredMember(manager_section, "source_generation")},
          {"selection_source_owner_id",
           RequiredMember(manager_section, "source_owner_id")},
          {"source_content_digest", CanonicalValue(semantic_digest)},
          {"source_generation",
           Number(source_model_generation_, "source_generation")},
          {"source_owner_id",
           CanonicalValue(config_.owner_id + ".source-model")},
          {"source_owner_kind", CanonicalValue("source_model_projection")},
      }));
  return CanonicalValue(std::move(result));
}

ViewerModelAsset HeadlessApiCore::ViewerModelAssetLocked(
    const HeadlessRuntimeSnapshot &runtime,
    const std::optional<std::string_view> expected_retained_bundle_id,
    const std::optional<std::string_view> logical_uri) {
  const auto &manager_section = RequiredSection(runtime.root, "manager");
  const auto &manager_payload = RequiredMember(manager_section, "payload");
  if (std::holds_alternative<std::nullptr_t>(manager_payload.storage())) {
    CoreFail("viewer_model_asset_unavailable", "manager.payload", core::ProblemKind::missing);
  }
  Require(manager_payload.is_object(),
          "viewer_model_asset_invalid",
          "manager.payload", core::ProblemKind::wrong_type);
  const auto &active = RequiredMember(manager_payload, "active");
  const auto retained_bundle_id = RequiredString(active, "retained_bundle_id");
  const auto graph_revision = RequiredString(active, "graph_revision");
  const auto manager_ready = RequiredBool(manager_payload, "manager_ready");
  const auto &manager_runtime = RequiredMember(manager_payload, "runtime");
  const auto manager_converged = RequiredBool(manager_runtime, "converged");
  Require(manager_ready == manager_converged,
          "viewer_model_asset_invalid",
          "manager.payload.manager_ready", core::ProblemKind::mismatch);

  if (expected_retained_bundle_id.has_value()) {
    Require(content_identity::is_sha256_digest(*expected_retained_bundle_id),
            "viewer_model_asset_invalid",
            "expected_retained_bundle_id", core::ProblemKind::invalid_value);
    Require(*expected_retained_bundle_id == retained_bundle_id,
            "viewer_model_selection_stale",
            "expected_retained_bundle_id", core::ProblemKind::stale);
  }
  if (logical_uri.has_value()) {
    Require(!logical_uri->empty() &&
                logical_uri->size() <= kMaximumViewerModelResourceUriBytes &&
                logical_uri->find('\0') == std::string_view::npos,
            "viewer_model_asset_invalid",
            "logical_uri", core::ProblemKind::too_large);
  }

  auto &assets = PublicationAssetsLocked(runtime);
  const auto active_bundle = PublicationBundleOf(
      *assets.run, retained_bundle_id, graph_revision, "viewer_model_asset_invalid",
      "viewer_model_asset_unavailable");
  const auto &viewer_product =
      active_bundle->value().compiled_products.viewer_model;
  Require(viewer_product.has_value(),
          "viewer_model_asset_unavailable",
          "compiled_products.viewer_model", core::ProblemKind::missing);

  if (!assets.viewer_model.has_value())
    throw PublicationProductMissing{assets.run,
                                    PublicationProductMissing::Kind::kViewerModel};
  if (assets.viewer_model->error != nullptr)
    std::rethrow_exception(assets.viewer_model->error);
  const auto &verified_viewer_model = assets.viewer_model->viewer_model;
  Require(verified_viewer_model->query().retained_bundle_id ==
                  active_bundle->retained_bundle_id() &&
              verified_viewer_model->query().product_id ==
                  viewer_product->product_id,
          "viewer_model_asset_invalid",
          "compiled_products.viewer_model", core::ProblemKind::mismatch);

  const auto &output_records = active_bundle->value().provenance.output_records;
  const auto output = std::find_if(
      output_records.begin(), output_records.end(),
      [&viewer_product](const core::RetainedOutputRecordDTO &candidate) {
        return candidate.product_id == viewer_product->product_id &&
               candidate.product_kind ==
                   core::RetainedProductKind::kViewerModel;
      });
  Require(output != output_records.end(),
          "viewer_model_asset_invalid",
          "provenance.output_records", core::ProblemKind::missing);

  std::optional<std::size_t> resource_index;
  if (logical_uri.has_value()) {
    const auto &resources = verified_viewer_model->resources();
    const auto resource = std::lower_bound(
        resources.begin(), resources.end(), *logical_uri,
        [](const deployment::VerifiedRetainedPlanningResource &candidate,
           const std::string_view selected_uri) {
          return candidate.logical_uri() < selected_uri;
        });
    Require(resource != resources.end() &&
                resource->logical_uri() == *logical_uri,
            "viewer_model_resource_not_found",
            "logical_uri", core::ProblemKind::missing);
    resource_index =
        static_cast<std::size_t>(std::distance(resources.begin(), resource));
  }

  return ViewerModelAsset(verified_viewer_model, config_.cell_id,
                          graph_revision, output->content_digest,
                          resource_index);
}

CanonicalValue HeadlessApiCore::AssistantModeProjectionLocked(
    const HeadlessRuntimeSnapshot &runtime, const std::string_view mode_id) {
  Require(!mode_id.empty() && mode_id.size() <= 256U,
          "assistant_mode_projection_invalid",
          "mode_id", core::ProblemKind::too_large);
  const auto &manager_section = RequiredSection(runtime.root, "manager");
  const auto &manager_payload = RequiredMember(manager_section, "payload");
  if (std::holds_alternative<std::nullptr_t>(manager_payload.storage())) {
    CoreFail("assistant_mode_projection_unavailable",
             "manager.payload", core::ProblemKind::missing);
  }
  Require(manager_payload.is_object(),
          "assistant_mode_projection_invalid",
          "manager.payload", core::ProblemKind::wrong_type);
  const auto &active = RequiredMember(manager_payload, "active");
  const auto retained_bundle_id = RequiredString(active, "retained_bundle_id");
  const auto graph_revision = RequiredString(active, "graph_revision");
  const auto manager_ready = RequiredBool(manager_payload, "manager_ready");
  const auto &manager_runtime = RequiredMember(manager_payload, "runtime");
  const auto manager_converged = RequiredBool(manager_runtime, "converged");
  Require(manager_ready == manager_converged,
          "assistant_mode_projection_invalid",
          "manager.payload.manager_ready", core::ProblemKind::mismatch);

  auto &assets = PublicationAssetsLocked(runtime);
  const auto active_bundle = PublicationBundleOf(
      *assets.run, retained_bundle_id, graph_revision,
      "assistant_mode_projection_invalid", "assistant_mode_projection_unavailable");

  CanonicalValue projection;
  const std::string mode_key(mode_id);
  const auto cached = assets.assistant_mode_projections.find(mode_key);
  if (cached != assets.assistant_mode_projections.end()) {
    projection = cached->second;
  } else {
    try {
      projection = ProjectAssistantMode(*active_bundle, mode_id);
    } catch (const AssistantModeProjectionError &error) {
      throw OperatorAlarmError(error.error());
    }
    assets.assistant_mode_projections.emplace(mode_key, projection);
  }
  // The node catalog part (tool descriptors, the derived node set, their
  // digests and source_content_digest) is joined by the Python service of
  // this process, which owns the loaded catalog.
  CanonicalValue::Object result = projection.as_object();
  result.emplace_back(
      "source",
      CanonicalValue(CanonicalValue::Object{
          {"available", RequiredMember(manager_section, "available")},
          {"freshness", RequiredMember(manager_section, "freshness")},
          {"known_gaps", RequiredMember(manager_section, "known_gaps")},
          {"projection_generation",
           RequiredMember(manager_section, "projection_generation")},
          {"receiver_age_ns",
           RequiredMember(manager_section, "receiver_age_ns")},
          {"selection_projection_generation",
           RequiredMember(manager_section, "projection_generation")},
          {"selection_source_content_digest",
           RequiredMember(manager_section, "source_content_digest")},
          {"selection_source_generation",
           RequiredMember(manager_section, "source_generation")},
          {"selection_source_owner_id",
           RequiredMember(manager_section, "source_owner_id")},
          {"source_generation",
           RequiredMember(manager_section, "projection_generation")},
          {"source_owner_id",
           CanonicalValue(config_.owner_id + ".assistant-mode." +
                          std::string(mode_id))},
          {"source_owner_kind", CanonicalValue("assistant_mode_projection")},
      }));
  return CanonicalValue(std::move(result));
}

CanonicalValue HeadlessApiCore::AssistantModeIndexLocked(
    const HeadlessRuntimeSnapshot &runtime) {
  const auto &manager_section = RequiredSection(runtime.root, "manager");
  const auto &manager_payload = RequiredMember(manager_section, "payload");
  if (std::holds_alternative<std::nullptr_t>(manager_payload.storage())) {
    CoreFail("assistant_mode_projection_unavailable",
             "manager.payload", core::ProblemKind::missing);
  }
  Require(manager_payload.is_object(),
          "assistant_mode_projection_invalid",
          "manager.payload", core::ProblemKind::wrong_type);
  const auto &active = RequiredMember(manager_payload, "active");
  const auto retained_bundle_id = RequiredString(active, "retained_bundle_id");
  const auto graph_revision = RequiredString(active, "graph_revision");
  const auto manager_ready = RequiredBool(manager_payload, "manager_ready");
  const auto &manager_runtime = RequiredMember(manager_payload, "runtime");
  const auto manager_converged = RequiredBool(manager_runtime, "converged");
  Require(manager_ready == manager_converged,
          "assistant_mode_projection_invalid",
          "manager.payload.manager_ready", core::ProblemKind::mismatch);

  auto &assets = PublicationAssetsLocked(runtime);
  const auto active_bundle = PublicationBundleOf(
      *assets.run, retained_bundle_id, graph_revision,
      "assistant_mode_projection_invalid", "assistant_mode_projection_unavailable");

  CanonicalValue projection;
  if (assets.assistant_mode_index.has_value()) {
    projection = *assets.assistant_mode_index;
  } else {
    try {
      projection = ProjectAssistantModeIndex(*active_bundle);
    } catch (const AssistantModeProjectionError &error) {
      throw OperatorAlarmError(error.error());
    }
    assets.assistant_mode_index = projection;
  }
  const auto semantic_digest = content_identity::framed_sha256(
      kAssistantModeIndexIdentityDomain, kAssistantModeIndexApiVersion,
      projection);
  CanonicalValue::Object result = projection.as_object();
  result.emplace_back(
      "source",
      CanonicalValue(CanonicalValue::Object{
          {"available", RequiredMember(manager_section, "available")},
          {"freshness", RequiredMember(manager_section, "freshness")},
          {"known_gaps", RequiredMember(manager_section, "known_gaps")},
          {"projection_generation",
           RequiredMember(manager_section, "projection_generation")},
          {"receiver_age_ns",
           RequiredMember(manager_section, "receiver_age_ns")},
          {"selection_projection_generation",
           RequiredMember(manager_section, "projection_generation")},
          {"selection_source_content_digest",
           RequiredMember(manager_section, "source_content_digest")},
          {"selection_source_generation",
           RequiredMember(manager_section, "source_generation")},
          {"selection_source_owner_id",
           RequiredMember(manager_section, "source_owner_id")},
          {"source_content_digest", CanonicalValue(semantic_digest)},
          {"source_generation",
           RequiredMember(manager_section, "projection_generation")},
          {"source_owner_id",
           CanonicalValue(config_.owner_id + ".assistant-mode-index")},
          {"source_owner_kind", CanonicalValue("assistant_mode_index")},
      }));
  return CanonicalValue(std::move(result));
}

void HeadlessApiCore::RefreshRuntimeHealthAdapterLocked(
    const HeadlessRuntimeSnapshot &runtime) {
  const bool complete = RequiredBool(runtime.root, "complete");
  const auto transition_id = ManagerApplyTransitionId(runtime.root);
  if (complete) {
    runtime_health_baseline_observed_ = true;
  } else if (!runtime_health_baseline_observed_) {
    // Retained publications can be valid but stale while a workbench starts.
    // Until this Headless owner observes one complete fresh source set there
    // is no transition-to-unavailable fact to alarm on. Readiness remains
    // degraded, while the alarm domain stays unknown rather than fabricating
    // an acknowledgement obligation. A later loss after the fresh baseline
    // is authoritative and follows the normal alarm lifecycle below.
    alarm_owner_.MarkSourceQualityUnknown(runtime_health_adapter_.source_id,
                                          runtime_health_adapter_.source_epoch);
    return;
  } else if (transition_id.has_value()) {
    // Manager's durable incomplete operation is the owner-issued explanation
    // for this planned unavailable interval. Keep readiness fail-closed and
    // expose that operation's phase, but do not turn its intentional teardown
    // into a runtime-loss alarm. A terminal failure removes the incomplete
    // operation, so a still-unavailable provider is alarmed on the next owner
    // publication without a timeout or inferred recovery.
    alarm_owner_.MarkSourceQualityUnknown(runtime_health_adapter_.source_id,
                                          runtime_health_adapter_.source_epoch);
    return;
  }
  const bool active = !complete;
  const auto reasons = StringArray(runtime.root, "reasons");
  const auto unavailable = StringArray(runtime.root, "unavailable_sections");
  const CanonicalValue details(CanonicalValue::Object{
      {"projection_content_digest",
       CanonicalValue(runtime.semantic_content_digest)},
      {"projection_generation",
       Number(runtime.projection_generation, "projection_generation")},
      {"reasons", StringArrayValue(reasons)},
      {"unavailable_sections", StringArrayValue(unavailable)},
  });
  const CanonicalValue correlations(CanonicalValue::Object{
      {"graph_revision", RequiredMember(runtime.root, "active_graph_revision")},
      {"retained_bundle_id",
       RequiredMember(runtime.root, "active_retained_bundle_id")},
  });
  const auto mutation = SubmitAdapterUpdateLocked(
      runtime_health_adapter_, "manyforge.runtime.provider_unavailable",
      AlarmSubject{"cell", config_.cell_id, {}}, active, details, correlations);
  static_cast<void>(DeliverFactsLocked(mutation.lifecycle_facts));
  alarm_owner_.CompleteSourceSnapshot(runtime_health_adapter_.source_id,
                                      runtime_health_adapter_.source_epoch,
                                      AlarmConditionQuality::kGood);
}

void HeadlessApiCore::RefreshSceneAdapterLocked(
    const HeadlessRuntimeSnapshot &runtime) {
  const auto &section = RequiredSection(runtime.root, "scene_runtime");
  if (!SectionFresh(section)) {
    for (const auto *cursor : {&scene_adapter_, &scene_pose_adapter_}) {
      if (!cursor->source_epoch.empty()) {
        alarm_owner_.MarkSourceQualityUnknown(cursor->source_id,
                                              cursor->source_epoch);
      }
    }
    return;
  }
  // The scene source is this start's Manager; both adapters register once,
  // at the first fresh scene source of this start.
  const auto &source_epoch = config_.application_start_id;
  RegisterAdapterEpochLocked(scene_adapter_, source_epoch);
  const auto &payload = RequiredMember(section, "payload");
  const auto &state = RequiredMember(payload, "state");
  const auto state_name = RequiredString(state, "state");
  const auto active = state_name == "failed";
  const CanonicalValue details(CanonicalValue::Object{
      {"error", RequiredMember(state, "error")},
      {"initialization_generation",
       RequiredMember(state, "initialization_generation")},
      {"initialization_token", RequiredMember(state, "initialization_token")},
      {"reason", RequiredMember(state, "reason")},
      {"scene_runtime_state", CanonicalValue(state_name)},
  });
  const CanonicalValue correlations(CanonicalValue::Object{
      {"graph_revision", RequiredMember(runtime.root, "active_graph_revision")},
      {"retained_bundle_id",
       RequiredMember(runtime.root, "active_retained_bundle_id")},
  });
  const auto mutation = SubmitAdapterUpdateLocked(
      scene_adapter_, "manyforge.runtime.scene_initialization_fault",
      AlarmSubject{"cell", config_.cell_id, {}}, active, details, correlations);
  static_cast<void>(DeliverFactsLocked(mutation.lifecycle_facts));
  alarm_owner_.CompleteSourceSnapshot(scene_adapter_.source_id,
                                      scene_adapter_.source_epoch,
                                      AlarmConditionQuality::kGood);

  // Each new carried-object-lost event whose attachment has
  // `on_grasp_lost.raise_alarm` raises its dedicated alarm once. It returns at
  // once and stays listed until acknowledged; nothing is blocked. A loss whose
  // gripper signal fails after it was first listed turns `raise_alarm` on
  // later (OD-499 (53) W2-2): it raises then, once.
  RegisterAdapterEpochLocked(scene_pose_adapter_, source_epoch);
  std::set<std::string> published;
  if (const auto *losses = state.find_object_member("carried_object_losses")) {
    for (const auto &loss : losses->as_array()) {
      const auto event_id = RequiredString(loss, "event_id");
      if (raised_carried_object_losses_.contains(event_id)) {
        published.insert(event_id);
        continue;
      }
      if (!RequiredBool(RequiredMember(loss, "on_grasp_lost"), "raise_alarm"))
        continue;
      published.insert(event_id);
      const AlarmSubject subject{"scene_resource",
                                 RequiredString(loss, "scene_resource_id"), {}};
      CanonicalValue::Object loss_fields{
          {"code", RequiredMember(loss, "code")},
          {"event_id", CanonicalValue(event_id)},
          {"error", RequiredMember(loss, "error")},
      };
      // The typed publication error of a fail-closed loss.
      if (const auto *signal_error = loss.find_object_member("signal_error"))
        loss_fields.emplace_back("signal_error", *signal_error);
      // A carrier Stop that never reached the Kernel (OD-499 (53) W2-1).
      if (const auto *stop_error = loss.find_object_member("stop_error"))
        loss_fields.emplace_back("stop_error", *stop_error);
      const CanonicalValue loss_details(std::move(loss_fields));
      for (const bool active : {true, false}) {
        const auto raised = SubmitAdapterUpdateLocked(
            scene_pose_adapter_,
            std::string(manyforge::core::kCarriedObjectLostRow.code), subject,
            active, loss_details, correlations);
        static_cast<void>(DeliverFactsLocked(raised.lifecycle_facts));
      }
    }
  }
  raised_carried_object_losses_ = std::move(published);
  alarm_owner_.CompleteSourceSnapshot(scene_pose_adapter_.source_id,
                                      scene_pose_adapter_.source_epoch,
                                      AlarmConditionQuality::kGood);
}

void HeadlessApiCore::RegisterOperationSourceLocked() {
  // Registered once per start, at the first event: the operation source is
  // this start's execution host, whose identity is this start's.
  if (!operation_adapter_.source_epoch.empty()) {
    return;
  }
  RegisterAdapterEpochLocked(operation_adapter_, config_.application_start_id);
  std::erase_if(refused_operation_conditions_, [](const auto &entry) {
    return entry.second.kind != OperationConditionKind::kProgramFailure;
  });
  SynchronizeAlarmScopeConditionLocked();
  observed_operation_table_entries_.clear();
}

namespace {

constexpr auto kOperationTableInvalid = "headless_operation_table_invalid";

bool IsRuntimeMonitorReason(const CanonicalValue &reason) {
  return reason.is_string() &&
         (reason.as_string() == "runtime_collision_fault" ||
          reason.as_string() ==
              manyforge::core::error_codes::kRuntimeMonitorObservationLost ||
          reason.as_string() ==
              manyforge::core::error_codes::kRuntimeMonitorChecksStopped);
}

// "Ordinary proven Program failure": every participant has its authored
// origin, at least one failed, and each failing participant's terminal fact
// is a local failure with no or settled effect whose error is its terminal
// error. The rule formerly applied to journal rows, unchanged; the table
// carries its raw inputs.
bool CapturedFailureEffectsKnown(const CanonicalValue::Array &participants) {
  bool all_captured = !participants.empty();
  bool has_failure = false;
  bool failure_effects_known = true;
  for (const auto &participant : participants) {
    Require(participant.is_object(),
            kOperationTableInvalid,
            "participants", core::ProblemKind::wrong_type);
    const auto state = RequiredString(participant, "state");
    const auto &error = RequiredMember(participant, "terminal_error");
    const auto &fact = RequiredMember(participant, "terminal_fact");
    Require(error.is_null() || error.is_object(),
            kOperationTableInvalid,
            "participants.terminal_error", core::ProblemKind::wrong_type);
    Require(fact.is_null() || fact.is_object(),
            kOperationTableInvalid,
            "participants.terminal_fact", core::ProblemKind::wrong_type);
    all_captured = all_captured && RequiredBool(participant, "execution_scope");
    if (!error.is_null() || IsOperationFaultState(state)) {
      has_failure = true;
      bool known_local_failure = false;
      if (fact.is_object()) {
        const auto effect = RequiredString(fact, "effect");
        known_local_failure = RequiredString(fact, "kind") == "local_failure" &&
                              RequiredString(fact, "error") == "same" &&
                              (effect == "no_effect" || effect == "effect_settled");
      }
      failure_effects_known = failure_effects_known && known_local_failure;
    }
  }
  return all_captured && has_failure && failure_effects_known;
}

// The first participant's terminal error in the alarm's details: its code
// and reason (OperationTableError, OD-511 (a); OD-518 D-C4), as published.
CanonicalValue TableTerminalError(const CanonicalValue &error) {
  if (error.is_null()) return CanonicalValue(nullptr);
  Require(error.is_object(),
          kOperationTableInvalid,
          "terminal_error", core::ProblemKind::wrong_type);
  Require(RequiredMember(error, "code").is_string(),
          kOperationTableInvalid,
          "terminal_error.code", core::ProblemKind::wrong_type);
  CanonicalValue::Object typed{{"code", RequiredMember(error, "code")}};
  if (const auto *reason = error.find_object_member("reason");
      reason != nullptr && !reason->is_null()) {
    Require(reason->is_string(),
            kOperationTableInvalid,
            "terminal_error.reason", core::ProblemKind::wrong_type);
    typed.emplace_back("reason", *reason);
  }
  for (const auto &[name, value] : error.as_object()) {
    static_cast<void>(value);
    Require(name == "code" || name == "reason",
            kOperationTableInvalid,
            "terminal_error." + name, core::ProblemKind::unknown_member);
  }
  return CanonicalValue(std::move(typed));
}

} // namespace

CanonicalValue HeadlessApiCore::ObserveOperationTable(CanonicalValue operations) {
  Require(operations.is_object(),
          kOperationTableInvalid,
          "operations", core::ProblemKind::wrong_type);
  static_cast<void>(RequiredCounter(operations, "change"));
  const auto &faulted = RequiredArray(operations, "faulted");
  const auto faulted_total = RequiredCounter(operations, "faulted_total");
  Require(faulted.size() <= faulted_total,
          kOperationTableInvalid,
          "faulted", core::ProblemKind::cardinality);
  // Every operation is listed: an absent one no longer raises an alarm.
  const bool all_listed = faulted.size() == faulted_total;
  bool fully_read = all_listed;
  std::lock_guard lock(mutex_);
  Require(!shutdown_, "headless_api_closed");
  RegisterOperationSourceLocked();
  bool changed = false;
  std::set<std::string> listed;
  for (const auto &entry : faulted) {
    Require(entry.is_object(), kOperationTableInvalid, "faulted", core::ProblemKind::wrong_type);
    const auto operation_id =
        std::to_string(RequiredCounter(entry, "operation_id", 1U));
    Require(listed.insert(operation_id).second,
            kOperationTableInvalid,
            "faulted", core::ProblemKind::duplicate);
    fully_read = fully_read && RequiredBool(entry, "complete");
    auto key = content_identity::canonical_json(entry);
    const auto seen = observed_operation_table_entries_.find(operation_id);
    if (seen != observed_operation_table_entries_.end() && seen->second == key) continue;
    changed = true;
    // An entry whose evaluation throws (as a refused journal row before) is
    // evaluated again at the next observation: it is remembered once applied.
    ReconcileOperationTableEntryLocked(entry);
    observed_operation_table_entries_.insert_or_assign(operation_id, std::move(key));
  }
  std::erase_if(observed_operation_table_entries_, [&](const auto &item) {
    return !listed.contains(item.first);
  });
  if (all_listed) {
    // Follow-up A: an operation that left the list (retired by Reset,
    // Recover or retry, or out of its fault state) clears its alarms.
    const auto absent = [&](const auto &map) {
      std::vector<std::string> ids;
      for (const auto &[operation_id, condition] : map) {
        static_cast<void>(condition);
        if (!listed.contains(operation_id)) ids.push_back(operation_id);
      }
      return ids;
    };
    const CanonicalValue retired_details(CanonicalValue::Object{
        {"reason", CanonicalValue("operation_not_faulted")}});
    for (const auto &operation_id : absent(active_operation_faults_)) {
      const auto subject = active_operation_faults_.at(operation_id);
      SubmitOperationTableConditionLocked(
          "manyforge.motion.execution_fault", subject, false, retired_details,
          CanonicalValue(CanonicalValue::Object{
              {"operation_id", Number(std::stoull(operation_id), "operation_id")}}),
          OperationConditionKind::kExecutionFault, operation_id);
      active_operation_faults_.erase(operation_id);
      changed = true;
    }
    for (const auto &operation_id : absent(active_runtime_collisions_)) {
      const auto condition = active_runtime_collisions_.at(operation_id);
      SubmitOperationTableConditionLocked(
          condition.definition_id, condition.subject, false, retired_details,
          CanonicalValue(CanonicalValue::Object{
              {"operation_id", Number(std::stoull(operation_id), "operation_id")}}),
          OperationConditionKind::kRuntimeCollision, operation_id);
      active_runtime_collisions_.erase(operation_id);
      changed = true;
    }
    std::vector<std::pair<std::string, std::string>> refused;
    for (const auto &[key, entry] : refused_operation_conditions_) {
      static_cast<void>(key);
      if (entry.kind != OperationConditionKind::kProgramFailure &&
          !listed.contains(entry.tracking_id))
        refused.emplace_back(entry.update.definition_id, entry.tracking_id);
    }
    for (const auto &[definition_id, operation_id] : refused) {
      ForgetRefusedOperationConditionLocked(definition_id, operation_id);
      changed = true;
    }
  }
  // An unlisted operation or an entry without its alarm facts: the source
  // is not fully read; the present alarms stay as they are.
  alarm_owner_.CompleteSourceSnapshot(
      operation_adapter_.source_id, operation_adapter_.source_epoch,
      fully_read ? AlarmConditionQuality::kGood : AlarmConditionQuality::kUnknown);
  return CanonicalValue(CanonicalValue::Object{
      {"changed", CanonicalValue(changed)},
      {"fully_read", CanonicalValue(fully_read)},
      {"schema_version",
       CanonicalValue("manyforge.operation_table_observation.v1")},
  });
}

void HeadlessApiCore::ReconcileOperationTableEntryLocked(const CanonicalValue &entry) {
  const auto operation_number = RequiredCounter(entry, "operation_id", 1U);
  // Subject and tracking ids stay text: the operation number in decimal.
  const auto operation_id = std::to_string(operation_number);
  const auto revision = RequiredCounter(entry, "operation_revision", 1U);
  const auto state_name = RequiredString(entry, "state");
  const bool complete = RequiredBool(entry, "complete");
  const auto &pending = RequiredMember(entry, "pending_control");
  Require(pending.is_null() || pending.is_string(),
          kOperationTableInvalid,
          "pending_control", core::ProblemKind::wrong_type);
  // The Reset's acceptance: the Kernel keeps it pending until it settles.
  const bool reset_accepted = pending.is_string() && pending.as_string() == "reset";
  const auto &stop_event = RequiredMember(entry, "stop_event_id");
  if (!stop_event.is_null())
    static_cast<void>(RequiredCounter(entry, "stop_event_id", 1U));
  const auto &monitor_stop = RequiredMember(entry, "runtime_monitor_stop");
  Require(monitor_stop.is_null() || monitor_stop.is_object(),
          kOperationTableInvalid,
          "runtime_monitor_stop", core::ProblemKind::wrong_type);
  const CanonicalValue program_binding_id =
      complete ? RequiredMember(entry, "program_binding_id") : CanonicalValue(nullptr);
  const CanonicalValue program_run_id =
      complete ? RequiredMember(entry, "program_run_id") : CanonicalValue(nullptr);
  const auto observed_details = [&](std::string_view reason) {
    return CanonicalValue(CanonicalValue::Object{
        {"reason", CanonicalValue(std::string(reason))},
        {"state", CanonicalValue(state_name)},
    });
  };
  const auto correlations = [&](CanonicalValue request_key) {
    CanonicalValue::Object fields{
        {"operation_id", Number(operation_number, "operation_id")}};
    if (complete) {
      fields.emplace_back("program_binding_id", program_binding_id);
      fields.emplace_back("program_run_id", program_run_id);
    }
    fields.emplace_back("request_key", std::move(request_key));
    return CanonicalValue(std::move(fields));
  };
  // The alarm subject: the union of every participant's resources, at most
  // the alarm's bound (as for journal rows before OD-205 (b)).
  const auto subject = [&] {
    auto resources = StringArray(entry, "resources");
    const auto total = RequiredCounter(entry, "resource_total");
    Require(!resources.empty() && total == resources.size() &&
                total <= kMaximumAlarmSubjectResources,
            "headless_operation_event_invalid",
            "resources", core::ProblemKind::cardinality);
    return AlarmSubject{"operation", operation_id, std::move(resources)};
  };

  // 1. A Reset's acceptance clears the runtime-monitor Stop alarm.
  if (reset_accepted) {
    const auto collision = active_runtime_collisions_.find(operation_id);
    if (collision != active_runtime_collisions_.end()) {
      const auto condition = collision->second;
      SubmitOperationTableConditionLocked(
          condition.definition_id, condition.subject, false,
          observed_details("operation_reset_accepted"), correlations(CanonicalValue(nullptr)),
          OperationConditionKind::kRuntimeCollision, operation_id);
      active_runtime_collisions_.erase(operation_id);
    } else {
      ForgetRefusedOperationConditionLocked(kRuntimeCollisionAlarm, operation_id);
      ForgetRefusedOperationConditionLocked(kRuntimeMonitorObservationLostAlarm,
                                            operation_id);
      ForgetRefusedOperationConditionLocked(kRuntimeMonitorChecksStoppedAlarm,
                                            operation_id);
    }
  }
  // 2. The runtime monitor's Stop (a collision, lost measured robot state, or
  //    collision checks that did not run) raises its own alarm while no Reset
  //    is accepted.
  if (!reset_accepted && complete && monitor_stop.is_object()) {
    const auto &reason = RequiredMember(monitor_stop, "reason");
    Require(IsRuntimeMonitorReason(reason),
            "headless_operation_event_invalid",
            "runtime_monitor_stop.reason", core::ProblemKind::unsupported);
    const auto alarm =
        reason.as_string() == manyforge::core::error_codes::kRuntimeMonitorObservationLost
            ? kRuntimeMonitorObservationLostAlarm
        : reason.as_string() == manyforge::core::error_codes::kRuntimeMonitorChecksStopped
            ? kRuntimeMonitorChecksStoppedAlarm
            : kRuntimeCollisionAlarm;
    const auto request_key = RequiredString(monitor_stop, "request_key");
    Require(IsRequestKeyText(request_key),
            kOperationTableInvalid,
            "runtime_monitor_stop.request_key", core::ProblemKind::invalid_value);
    // OD-463 (2): one alarm occurrence per Stop; a later revision of the
    // same Stop (`stopping`, then `stopped`) is not submitted again.
    const auto raised = active_runtime_collisions_.find(operation_id);
    const bool same_stop = raised != active_runtime_collisions_.end() &&
                           raised->second.definition_id == alarm &&
                           raised->second.stop_event_id == stop_event;
    if (!same_stop) {
      SubmitOperationTableConditionLocked(
          std::string(alarm),
          subject(), true,
          CanonicalValue(CanonicalValue::Object{
              {"reason", reason},
              {"source_label", RequiredMember(monitor_stop, "source_label")},
              {"stop_event_id", stop_event},
          }),
          CanonicalValue(CanonicalValue::Object{
              {"operation_id", Number(operation_number, "operation_id")},
              {"program_run_id", program_run_id},
              {"request_key", CanonicalValue(request_key)},
          }),
          OperationConditionKind::kRuntimeCollision, operation_id);
    }
  }
  // 3. The motion fault. A runtime collision is its own condition; an
  //    ordinary proven Program failure with no Stop is annunciated by the Run.
  bool runtime_collision_outcome = active_runtime_collisions_.contains(operation_id);
  bool ordinary_program_failure = false;
  if (complete) {
    const auto &participants = RequiredArray(entry, "participants");
    for (const auto &participant : participants) {
      const auto &error = RequiredMember(participant, "terminal_error");
      if (error.is_object() && IsRuntimeMonitorReason(RequiredMember(error, "reason")))
        runtime_collision_outcome = true;
    }
    ordinary_program_failure =
        CapturedFailureEffectsKnown(participants) && stop_event.is_null();
  }
  const bool active = IsOperationFaultState(state_name) && !reset_accepted &&
                      !runtime_collision_outcome && !ordinary_program_failure;
  const bool clear = reset_accepted || IsNormalOperationTerminal(state_name);
  if (active && complete) {
    SubmitOperationTableConditionLocked(
        "manyforge.motion.execution_fault", subject(), true,
        CanonicalValue(CanonicalValue::Object{
            {"operation_revision", Number(revision, "operation_revision")},
            {"state", CanonicalValue(state_name)},
            {"terminal_error", TableTerminalError(RequiredMember(entry, "terminal_error"))},
        }),
        correlations(CanonicalValue(nullptr)), OperationConditionKind::kExecutionFault,
        operation_id);
  } else if (clear) {
    const auto found = active_operation_faults_.find(operation_id);
    if (found == active_operation_faults_.end()) {
      ForgetRefusedOperationConditionLocked("manyforge.motion.execution_fault",
                                            operation_id);
      return;
    }
    const auto subject_of_alarm = found->second;
    SubmitOperationTableConditionLocked(
        "manyforge.motion.execution_fault", subject_of_alarm, false,
        observed_details(reset_accepted ? "operation_reset_accepted"
                                        : "operation_normal_terminal"),
        correlations(CanonicalValue(nullptr)), OperationConditionKind::kExecutionFault,
        operation_id);
    active_operation_faults_.erase(operation_id);
  }
}

void HeadlessApiCore::SubmitOperationTableConditionLocked(
    std::string definition_id, AlarmSubject subject, const bool active,
    CanonicalValue details, CanonicalValue correlations,
    const OperationConditionKind kind, const std::string &operation_id) {
  Require(operation_adapter_.source_sequence < kMaximumSafeInteger,
          "headless_adapter_sequence_exhausted");
  ++operation_adapter_.source_sequence;
  // Observed from Kernel memory: the time is this observation's; the
  // History row of the same change carries the journal's evidence.
  AlarmConditionUpdate update{
      std::move(definition_id),
      std::move(subject),
      active,
      operation_adapter_.source_id,
      operation_adapter_.source_epoch,
      operation_adapter_.source_sequence,
      clocks_.monotonic_time_ns(),
      clocks_.wall_time_ns(),
      AlarmConditionQuality::kGood,
      CanonicalValue(CanonicalValue::Object{}),
      std::move(details),
      {},
      std::move(correlations),
  };
  if (const auto mutation =
          SubmitOperationConditionLocked(std::move(update), kind, operation_id)) {
    static_cast<void>(DeliverFactsLocked(mutation->lifecycle_facts));
  }
}

void HeadlessApiCore::SynchronizeAlarmResourceRegistryLocked(
    const HeadlessRuntimeSnapshot &runtime) {
  // The alarm resource inventory is the one Manager publishes with the
  // active configuration's identity, in the same mirrored value (OD-641):
  // installed from memory, no bundle read. Before the first publication it
  // stays empty; a stale publication keeps its last named configuration,
  // because no newer configuration can be active without Manager publishing
  // it. An inventory follows from its configuration alone, so a
  // republication of the configuration last judged changes nothing.
  const auto bundle_id =
      OptionalStringMember(runtime.root, "active_retained_bundle_id");
  const auto graph_revision =
      OptionalStringMember(runtime.root, "active_graph_revision");
  if (!bundle_id.has_value() || !graph_revision.has_value()) {
    return;
  }
  auto identity = std::make_pair(*bundle_id, *graph_revision);
  if (alarm_registry_judged_ == identity) {
    return;
  }
  alarm_registry_judged_ = identity;
  std::string detail;
  try {
    // Validated by the mirror (ValidateManagerPayload).
    const auto &inventory = RequiredMember(
        RequiredMember(
            RequiredMember(RequiredSection(runtime.root, "manager"), "payload"),
            "active"),
        "alarm_resources");
    if (const auto *failure = inventory.find_object_member("error")) {
      throw core::TypedError(core::ErrorFromCanonicalValue(*failure));
    }
    std::set<std::string> resources;
    for (const auto &resource :
         RequiredMember(inventory, "resource_ids").as_array()) {
      resources.insert(resource.as_string());
    }
    alarm_owner_.ReplaceResourceRegistry(
        AlarmResourceRegistry{*bundle_id, *graph_revision, std::move(resources)});
  } catch (const std::exception &error) {
    detail = error.what();
    if (detail.empty() || detail.size() > 1024U ||
        !content_identity::is_utf8_nfc(detail)) {
      detail = "inventory verification failed";
    }
  }
  if (detail.empty()) {
    alarm_registry_identity_ = std::move(identity);
    alarm_owner_.ReconcileHealth(kAlarmResourceRegistryHealthCode);
    ReconsiderRefusedOperationConditionsLocked();
    return;
  }
  // An active configuration whose inventory cannot be verified leaves no
  // trustworthy attention scope: name it as owner health, which blocks new
  // motion admission, and install it with no admitted resource, so no new
  // resource-scoped activation is judged against the configuration it
  // replaced. Retained alarms stay visible and may still return to normal.
  alarm_owner_.MarkHealthUnavailable(
      std::string(kAlarmResourceRegistryHealthCode),
      "active configuration " + *bundle_id +
          " has no verified alarm resource inventory: " + detail);
  alarm_owner_.ReplaceResourceRegistry(
      AlarmResourceRegistry{*bundle_id, *graph_revision, {}});
  alarm_registry_identity_ = std::move(identity);
}

namespace {

std::string RefusedConditionKey(const std::string_view definition_id,
                                const std::string_view tracking_id) {
  return std::string(definition_id) + '\n' + std::string(tracking_id);
}

} // namespace

void HeadlessApiCore::TrackAdmittedOperationConditionLocked(
    const OperationConditionKind kind, const std::string &tracking_id,
    const AlarmConditionUpdate &update) {
  const auto &subject = update.subject;
  switch (kind) {
  case OperationConditionKind::kExecutionFault:
    active_operation_faults_.insert_or_assign(tracking_id, subject);
    break;
  case OperationConditionKind::kRuntimeCollision:
    active_runtime_collisions_.insert_or_assign(
        tracking_id,
        RuntimeMonitorStopCondition{update.definition_id, subject,
                                    RequiredMember(update.details, "stop_event_id")});
    break;
  case OperationConditionKind::kProgramFailure:
    break; // AlarmLifecycleOwner is the sole Program condition registry.
  }
}

void HeadlessApiCore::ForgetRefusedOperationConditionLocked(
    const std::string_view definition_id, const std::string_view tracking_id) {
  refused_operation_conditions_.erase(
      RefusedConditionKey(definition_id, tracking_id));
  SynchronizeAlarmScopeConditionLocked();
}

void HeadlessApiCore::ReconsiderRefusedOperationConditionsLocked() {
  // Observation reconciliation for a changed active configuration: each
  // still-current refused activation is offered once more. A renewed refusal
  // is kept silently; it was already recorded when first observed.
  auto refused = std::exchange(refused_operation_conditions_, {});
  for (auto &[key, entry] : refused) {
    auto &cursor = entry.kind == OperationConditionKind::kProgramFailure
                       ? program_failure_adapter_
                       : operation_adapter_;
    if (entry.update.source_epoch != cursor.source_epoch ||
        cursor.source_sequence >= kMaximumSafeInteger) {
      continue;
    }
    entry.update.source_sequence = ++cursor.source_sequence;
    try {
      const auto mutation = alarm_owner_.Submit(entry.update);
      static_cast<void>(DeliverFactsLocked(mutation.lifecycle_facts));
      TrackAdmittedOperationConditionLocked(entry.kind, entry.tracking_id,
                                            entry.update);
    } catch (const OperatorAlarmError &) {
      refused_operation_conditions_.insert_or_assign(key, std::move(entry));
    }
  }
  SynchronizeAlarmScopeConditionLocked();
}

void HeadlessApiCore::SynchronizeAlarmScopeConditionLocked() {
  // One cell-scoped condition stands for every retained refusal, so it can
  // never itself be refused for its scope. It names the refused faults within
  // the details bound and returns to normal once none is retained (admitted
  // after reconsideration, superseded, cleared, or ended with their source).
  constexpr std::size_t kMaximumNamedRefusalBytes = 24U * 1024U;
  CanonicalValue::Array named;
  std::size_t named_bytes = 0U;
  for (const auto &[key, entry] : refused_operation_conditions_) {
    static_cast<void>(key);
    CanonicalValue refusal(CanonicalValue::Object{
        {"definition_id", CanonicalValue(entry.update.definition_id)},
        {"subject",
         CanonicalValue(CanonicalValue::Object{
             {"resource_ids",
              StringArrayValue(entry.update.subject.resource_ids)},
             {"subject_id", CanonicalValue(entry.update.subject.subject_id)},
             {"subject_kind",
              CanonicalValue(entry.update.subject.subject_kind)},
         })},
        {"tracking_id", CanonicalValue(entry.tracking_id)},
    });
    const auto bytes = content_identity::canonical_json(refusal).size() + 1U;
    if (named_bytes + bytes > kMaximumNamedRefusalBytes) {
      break;
    }
    named_bytes += bytes;
    named.push_back(std::move(refusal));
  }
  const bool active = !refused_operation_conditions_.empty();
  const bool truncated = named.size() < refused_operation_conditions_.size();
  // While refusals are retained, the configuration they were judged against
  // is correlated; with none retained, a configuration change alone is not a
  // new observation of this condition.
  CanonicalValue::Object correlations;
  if (active) {
    CanonicalValue registry(nullptr);
    if (alarm_registry_identity_.has_value()) {
      registry = CanonicalValue(CanonicalValue::Object{
          {"graph_revision", CanonicalValue(alarm_registry_identity_->second)},
          {"retained_bundle_id",
           CanonicalValue(alarm_registry_identity_->first)},
      });
    }
    correlations.emplace_back("active_configuration", std::move(registry));
  }
  const CanonicalValue details(CanonicalValue::Object{
      {"refused_condition_count",
       Number(refused_operation_conditions_.size(), "refused_condition_count")},
      {"refused_conditions", CanonicalValue(std::move(named))},
      {"refused_conditions_truncated", CanonicalValue(truncated)},
  });
  try {
    const auto mutation = SubmitAdapterUpdateLocked(
        alarm_scope_adapter_, "manyforge.runtime.alarm_scope_unavailable",
        AlarmSubject{"cell", config_.cell_id, {}}, active, details,
        CanonicalValue(std::move(correlations)));
    static_cast<void>(DeliverFactsLocked(mutation.lifecycle_facts));
  } catch (const OperatorAlarmError &) {
    // The owner already counts the rejected update and names an exhausted
    // capacity as health. The unchanged cursor resubmits on the next change
    // of the retained refusals; the operation feed is never failed by it.
  }
}

std::optional<AlarmMutation> HeadlessApiCore::SubmitOperationConditionLocked(
    AlarmConditionUpdate update, const OperationConditionKind kind,
    std::string tracking_id) {
  if (update.active && !update.subject.resource_ids.empty()) {
    // Judge a new resource-scoped activation against the configuration
    // Manager publishes now, not against the last one a reader happened to
    // refresh: an Apply may have added or removed these resources. This is a
    // read of the existing publication per fault fact, not a poll. The
    // inventory arrives with the identity in the mirrored Manager value
    // (OD-641), so every publication received before this activation
    // judges it.
    static_cast<void>(RefreshLocked());
  }
  const auto refused_key =
      RefusedConditionKey(update.definition_id, tracking_id);
  try {
    auto mutation = alarm_owner_.Submit(update);
    if (refused_operation_conditions_.erase(refused_key) != 0U) {
      SynchronizeAlarmScopeConditionLocked();
    }
    if (update.active) {
      TrackAdmittedOperationConditionLocked(kind, tracking_id, update);
    }
    return mutation;
  } catch (const OperatorAlarmError &error) {
    if (error.code() != "operator_alarm_scope_inactive" &&
        error.code() != "operator_alarm_scope_invalid") {
      throw;
    }
    if (update.active) {
      // Bounded like the live alarm set; beyond it a refusal stays recorded
      // in history but is not reconsidered.
      if (refused_operation_conditions_.contains(refused_key) ||
          refused_operation_conditions_.size() < kMaximumLiveAlarmCapacity) {
        refused_operation_conditions_.insert_or_assign(
            refused_key,
            RefusedOperationCondition{update, kind, std::move(tracking_id)});
      }
    } else {
      refused_operation_conditions_.erase(refused_key);
    }
    CanonicalValue registry(nullptr);
    if (alarm_registry_identity_.has_value()) {
      registry = CanonicalValue(CanonicalValue::Object{
          {"graph_revision", CanonicalValue(alarm_registry_identity_->second)},
          {"retained_bundle_id",
           CanonicalValue(alarm_registry_identity_->first)},
      });
    }
    const auto definition_version =
        alarm_owner_.DefinitionVersion(update.definition_id);
    try {
      CanonicalValue::Object rejection{
          {"active", CanonicalValue(update.active)},
          {"active_configuration", std::move(registry)},
          {"correlations", update.correlations},
          {"code", CanonicalValue(error.code())},
          {"definition_id", CanonicalValue(update.definition_id)},
          {"schema_version",
           CanonicalValue("manyforge.alarm_condition_rejection.v2")},
          {"source_epoch", CanonicalValue(update.source_epoch)},
          {"source_id", CanonicalValue(update.source_id)},
          {"source_sequence", Number(update.source_sequence, "source_sequence")},
          {"subject",
           CanonicalValue(CanonicalValue::Object{
               {"resource_ids", StringArrayValue(update.subject.resource_ids)},
               {"subject_id", CanonicalValue(update.subject.subject_id)},
               {"subject_kind", CanonicalValue(update.subject.subject_kind)},
           })},
      };
      // The catalog's version of the refused definition; a definition this
      // catalog does not know has no version to name (the member is omittable).
      if (definition_version.has_value()) {
        rejection.emplace_back(
            "definition_version",
            Number(*definition_version, "definition_version"));
      }
      auto event = MakeHistorianEvent(
          "manyforge.alarm", "alarm_condition_rejected", "ERROR",
          update.observed_at_ns, update.observed_at_utc_ns,
          CanonicalValue(std::move(rejection)));
      static_cast<void>(historian_.TryEnqueue(std::move(event)));
    } catch (const std::exception &history_error) {
      historian_.ReportDeliveryFailure(DeliveryFailure(history_error));
    }
    SynchronizeAlarmScopeConditionLocked();
    return std::nullopt;
  }
}

void HeadlessApiCore::RegisterAdapterEpochLocked(AdapterCursor &cursor,
                                                 std::string source_epoch) {
  if (cursor.source_epoch == source_epoch) {
    return;
  }
  Require(cursor.source_epoch_order < kMaximumSafeInteger,
          "headless_adapter_epoch_exhausted");
  ++cursor.source_epoch_order;
  cursor.source_sequence = 0U;
  cursor.last_condition_fingerprint.clear();
  cursor.last_update.reset();
  alarm_owner_.RegisterSource(cursor.domain, cursor.source_id,
                              cursor.adapter_id, source_epoch,
                              cursor.source_epoch_order);
  cursor.source_epoch = std::move(source_epoch);
}

AlarmMutation HeadlessApiCore::SubmitAdapterUpdateLocked(
    AdapterCursor &cursor, std::string definition_id, AlarmSubject subject,
    const bool active, CanonicalValue details, CanonicalValue correlations,
    std::vector<std::string> evidence_refs) {
  const CanonicalValue condition(CanonicalValue::Object{
      {"active", CanonicalValue(active)},
      {"correlations", correlations},
      {"definition_id", CanonicalValue(definition_id)},
      {"details", details},
      {"evidence_refs", StringArrayValue(evidence_refs)},
      {"subject", CanonicalValue(CanonicalValue::Object{
                      {"resource_ids", StringArrayValue(subject.resource_ids)},
                      {"subject_id", CanonicalValue(subject.subject_id)},
                      {"subject_kind", CanonicalValue(subject.subject_kind)},
                  })},
  });
  const auto fingerprint = content_identity::framed_sha256(
      "manyforge-headless-alarm-adapter-condition", "v1", condition);
  if (fingerprint == cursor.last_condition_fingerprint &&
      cursor.last_update.has_value()) {
    const auto snapshot = alarm_owner_.Snapshot();
    return {"unchanged", false, snapshot.generation, snapshot.state_revision,
            {},          {}};
  }
  Require(cursor.source_sequence < kMaximumSafeInteger,
          "headless_adapter_sequence_exhausted");
  ++cursor.source_sequence;
  AlarmConditionUpdate update{
      std::move(definition_id),
      std::move(subject),
      active,
      cursor.source_id,
      cursor.source_epoch,
      cursor.source_sequence,
      clocks_.monotonic_time_ns(),
      clocks_.wall_time_ns(),
      AlarmConditionQuality::kGood,
      CanonicalValue(CanonicalValue::Object{}),
      std::move(details),
      std::move(evidence_refs),
      std::move(correlations),
  };
  auto mutation = alarm_owner_.Submit(update);
  cursor.last_condition_fingerprint = fingerprint;
  cursor.last_update = std::move(update);
  return mutation;
}

std::vector<std::string> HeadlessApiCore::DeliverFactsLocked(
    const std::vector<AlarmLifecycleFact> &facts) {
  std::vector<std::string> identities;
  identities.reserve(facts.size());
  for (const auto &fact : facts) {
    try {
      auto event = MakeAlarmLifecycleHistorianEvent(fact);
      identities.push_back(event.event_id);
      static_cast<void>(historian_.TryEnqueue(std::move(event)));
    } catch (const std::exception &error) {
      historian_.ReportDeliveryFailure(DeliveryFailure(error));
    } catch (...) {
      historian_.ReportDeliveryFailure(DeliveryFailure());
    }
  }
  return identities;
}

void HeadlessApiCore::SynchronizeHistoryLossAlarmLocked() {
  // A record History could not take or write is dropped and counted by
  // History; it never makes the alarm owner unhealthy. This alarm only says
  // so, and returns to normal once History has written its queue empty.
  // S1.10b: History's owner (the Manager's writer) and this process's
  // sender together; the owner's as of its last reading (the disk check's).
  const bool losing =
      !historian_.Health().available || history_store_->OwnerLosing();
  if (!losing && !history_loss_adapter_.last_update.has_value()) {
    return; // Never raised in this start: nothing to return to normal.
  }
  try {
    const auto mutation = SubmitAdapterUpdateLocked(
        history_loss_adapter_, std::string(kHistoryMissingRecordsAlarm),
        AlarmSubject{"cell", config_.cell_id, {}}, losing,
        CanonicalValue(CanonicalValue::Object{}),
        CanonicalValue(CanonicalValue::Object{}));
    static_cast<void>(DeliverFactsLocked(mutation.lifecycle_facts));
  } catch (const OperatorAlarmError &) {
    // The owner already counts the rejected update and names an exhausted
    // capacity as health. The unchanged cursor resubmits on the next refresh.
  }
}

CanonicalValue HeadlessApiCore::MutationResponse(
    const AlarmMutation &mutation,
    const std::vector<std::string> &audit_event_ids) {
  return CanonicalValue(CanonicalValue::Object{
      {"audit_event_ids", StringArrayValue(audit_event_ids)},
      {"changed", CanonicalValue(mutation.changed)},
      {"schema_version",
       CanonicalValue(std::string(kHeadlessApiMutationResponseSchemaVersion))},
      {"snapshot", OperatorAlarmSnapshotValue(alarm_owner_.Snapshot())},
      {"status", CanonicalValue(mutation.status)},
  });
}

} // namespace manyforge::headless
