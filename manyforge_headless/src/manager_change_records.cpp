// The Manager's change records of History; see manager_change_records.hpp.

#include "manyforge_headless/manager_change_records.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <string_view>
#include <utility>

#include <unistd.h>

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/client_address.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/apply_component_delta.hpp>
#include <manyforge_private_stream/history_record.hpp>

namespace manyforge::headless {
namespace {

using content_identity::CanonicalValue;
using Object = CanonicalValue::Object;
using Array = CanonicalValue::Array;

constexpr std::string_view kJsonMediaType = "application/json";
constexpr std::size_t kSegmentBytes =
    private_stream::history::kHistoryContentSegmentRawBytes;

std::string Base64(const std::string_view bytes) {
  constexpr std::string_view kAlphabet =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string encoded;
  encoded.reserve((bytes.size() + 2U) / 3U * 4U);
  for (std::size_t offset = 0U; offset < bytes.size(); offset += 3U) {
    const auto count = std::min<std::size_t>(3U, bytes.size() - offset);
    std::uint32_t group = 0U;
    for (std::size_t index = 0U; index < 3U; ++index)
      group = group << 8U | (index < count ? static_cast<unsigned char>(bytes[offset + index]) : 0U);
    encoded.push_back(kAlphabet[group >> 18U & 63U]);
    encoded.push_back(kAlphabet[group >> 12U & 63U]);
    encoded.push_back(count > 1U ? kAlphabet[group >> 6U & 63U] : '=');
    encoded.push_back(count > 2U ? kAlphabet[group & 63U] : '=');
  }
  return encoded;
}

CanonicalValue Number(const std::uint64_t value) { return CanonicalValue(static_cast<double>(value)); }

CanonicalValue ContentRefs(const std::vector<AppliedDocument> &documents) {
  Array refs;
  for (const auto &document : documents)
    refs.emplace_back(Object{{"content_digest", CanonicalValue(AppliedDocumentDigest(document))},
                             {"role", CanonicalValue(document.role)}});
  return CanonicalValue(std::move(refs));
}

/// The Apply's `caller` (ManagerHistoryCaller): its request and source, and,
/// for an Apply that recorded who asked, the transport, the assurance, the
/// principal (authenticated only) and the client address when known.
CanonicalValue ApplyCaller(const component_manager::ManagerApplyIntentDTO &intent) {
  Object caller{{"request_key", CanonicalValue(core::RequestKeyText(intent.request_context.request_key))},
                {"source_label", CanonicalValue(intent.request_context.source_label)}};
  if (const auto &attribution = intent.request_attribution; attribution.has_value()) {
    constexpr std::array<std::string_view, 5> kTransports{"ros", "http", "internal", "ws", "mcp"};
    caller.emplace_back("transport",
                        CanonicalValue(std::string(kTransports.at(static_cast<std::size_t>(attribution->transport)))));
    caller.emplace_back("assurance",
                        CanonicalValue(attribution->assurance == core::RequestAssuranceDTO::kExternallyAuthenticated
                                           ? "externally_authenticated"
                                           : "unverified"));
    if (attribution->principal_id.has_value())
      caller.emplace_back("principal_id", CanonicalValue(*attribution->principal_id));
    if (attribution->client_address.known())
      caller.emplace_back("client_address", CanonicalValue(core::FormatClientAddress(attribution->client_address)));
  }
  return CanonicalValue(std::move(caller));
}

} // namespace

std::string AppliedDocumentDigest(const AppliedDocument &document) {
  return content_identity::sha256_digest(document.bytes);
}

std::vector<AppliedDocument>
ReadAppliedDocuments(const deployment::IVerifiedRetainedBundleSource &bundles,
                     const deployment::IProgramSource &programs,
                     const component_manager::PersistedManagerApplyStatus &status) {
  const auto &intent = status.intent.intent;
  const auto bundle = bundles.get_verified(intent.candidate_retained_bundle_id);
  if (bundle == nullptr)
    throw core::ProblemError("applied_content.retained_bundle_id", core::ProblemKind::missing);
  std::vector<AppliedDocument> documents;
  documents.push_back({"deployment", std::string(kJsonMediaType), std::string(bundle->canonical_bytes())});
  const auto receipt = content_identity::parse_canonical_json(
      intent.prepared_activation.canonical_receipt_json,
      {component_manager::kMaximumManagerApplyPreparedReceiptBytes, 16U, 4096U});
  if (const auto *revision = receipt.find_object_member("program_revision");
      revision != nullptr && revision->is_string()) {
    const auto program =
        programs.get_verified(core::ProgramRevision(revision->as_string()), *bundle);
    if (program == nullptr)
      throw core::ProblemError("applied_content.program_revision", core::ProblemKind::missing);
    documents.push_back({"program", std::string(kJsonMediaType),
                         std::string(program->canonical_program_bytes())});
  }
  documents.push_back({"receipt", std::string(kJsonMediaType), intent.prepared_activation.canonical_receipt_json});
  return documents;
}

bool AppliedContentIsKept(const component_manager::ManagerApplyTerminalOutcomeDTO &terminal) noexcept {
  return terminal.state != component_manager::ManagerApplyTerminalOutcomeState::kFailed;
}

std::vector<HistorianEvent> AppliedContentEvents(const AppliedDocument &document,
                                                 const HistorianRecordTime &time) {
  const auto digest = AppliedDocumentDigest(document);
  const std::size_t segments =
      std::max<std::size_t>(1U, (document.bytes.size() + kSegmentBytes - 1U) / kSegmentBytes);
  std::vector<HistorianEvent> events;
  events.reserve(segments + 1U);
  events.push_back(MakeHistorianEvent(
      "manyforge.manager", "applied_content", "INFO", time.occurred_at_ns, time.occurred_at_utc_ns,
      CanonicalValue(Object{{"schema_version", CanonicalValue("manyforge.applied_content.v1")},
                            {"content_digest", CanonicalValue(digest)},
                            {"media_type", CanonicalValue(document.media_type)},
                            {"bytes", Number(document.bytes.size())},
                            {"segment_count", Number(segments)}})));
  for (std::size_t index = 0U; index < segments; ++index) {
    const auto start = std::min(document.bytes.size(), index * kSegmentBytes);
    const auto length = std::min(kSegmentBytes, document.bytes.size() - start);
    events.push_back(MakeHistorianEvent(
        "manyforge.manager", "applied_content_segment", "INFO", time.occurred_at_ns, time.occurred_at_utc_ns,
        CanonicalValue(Object{{"schema_version", CanonicalValue("manyforge.applied_content_segment.v1")},
                              {"content_digest", CanonicalValue(digest)},
                              {"segment_index", Number(index)},
                              {"data_base64", CanonicalValue(Base64(std::string_view(document.bytes).substr(start, length)))}})));
  }
  return events;
}

HistorianEvent ApplyFinishedEvent(const component_manager::PersistedManagerApplyStatus &status,
                                  const std::vector<AppliedDocument> &documents,
                                  const HistorianRecordTime &time) {
  using component_manager::ManagerApplyTerminalOutcomeState;
  const auto &intent = status.intent.intent;
  const auto &terminal = status.terminal_outcome->terminal_outcome;
  const char *outcome = terminal.state == ManagerApplyTerminalOutcomeState::kSucceeded ? "succeeded"
                        : terminal.state == ManagerApplyTerminalOutcomeState::kFailed  ? "failed"
                                                                                        : "unknown_effect";
  const auto &before = intent.expected_active_projection_revision;
  Object after{{"retained_bundle_id", CanonicalValue(intent.candidate_retained_bundle_id.value())},
               {"graph_revision", CanonicalValue(intent.candidate_graph_revision.value())},
               {"deployment_revision", CanonicalValue(intent.prepared_activation.deployment_revision.value())}};
  if (intent.prepared_activation.program_binding_id.has_value())
    after.emplace_back("program_binding_id", CanonicalValue(intent.prepared_activation.program_binding_id->value()));
  after.emplace_back("captured_input_digest", CanonicalValue(intent.prepared_activation.captured_input_digest.value()));
  after.emplace_back("content", ContentRefs(documents));
  Array components;
  if (status.affected_scope.has_value())
    for (const auto &change : status.affected_scope->affected_scope.component_delta.components)
      components.emplace_back(Object{
          {"component_id", CanonicalValue(change.controllable_component_id.value())},
          {"disposition", CanonicalValue(std::string(deployment::to_string(change.disposition)))}});
  Object payload{{"schema_version", CanonicalValue("manyforge.apply_record.v1")},
                 {"apply_id", Number(intent.apply_id.value())},
                 {"apply_generation", Number(intent.apply_generation.value())}};
  if (intent.apply_kind.has_value())
    payload.emplace_back("apply_kind", CanonicalValue(component_manager::ToString(*intent.apply_kind)));
  payload.emplace_back("outcome", CanonicalValue(outcome));
  if (terminal.failure.has_value()) payload.emplace_back("error", core::ErrorCanonicalValue(terminal.failure->error));
  payload.emplace_back("before", CanonicalValue(Object{
      {"retained_bundle_id", CanonicalValue(before.retained_bundle_id.value())},
      {"graph_revision", CanonicalValue(before.graph_revision.value())},
      {"scene_id", CanonicalValue(before.scene_revision.scene_id.value())},
      {"scene_revision_id", Number(before.scene_revision.revision_id)},
      {"scene_content_hash", CanonicalValue(before.scene_revision.content_hash.value())}}));
  payload.emplace_back("after", CanonicalValue(std::move(after)));
  payload.emplace_back("scene_initialization", CanonicalValue(component_manager::ToString(intent.scene_initialization)));
  payload.emplace_back("components", CanonicalValue(std::move(components)));
  payload.emplace_back("caller", ApplyCaller(intent));
  return MakeHistorianEvent("manyforge.manager", "apply_finished",
                            terminal.state == ManagerApplyTerminalOutcomeState::kSucceeded ? "INFO" : "ERROR",
                            time.occurred_at_ns, time.occurred_at_utc_ns, CanonicalValue(std::move(payload)));
}

AppliedDocument SoftwareDocument() {
  // A bound per value: these are short settings, not documents.
  const auto value = [](const std::string_view text) {
    return CanonicalValue(content_identity::utf8_nfc_escaping_invalid(text.substr(0U, 256U)));
  };
  Object image;
  for (const auto &[variable, member] :
       {std::pair{"MANYFORGE_IMAGE_VERSION", "version"},
        std::pair{"MANYFORGE_IMAGE_REVISION", "revision"},
        std::pair{"MANYFORGE_IMAGE_BASE", "base_image"}})
    if (const char *text = std::getenv(variable); text != nullptr && *text != '\0')
      image.emplace_back(member, value(text));
  Object overrides;
  for (char **entry = ::environ; entry != nullptr && *entry != nullptr; ++entry) {
    const std::string_view variable(*entry);
    const auto equals = variable.find('=');
    if (equals == std::string_view::npos) continue;
    for (const std::string_view prefix :
         {"MANYFORGE_EXPERIMENTAL_", "MANYFORGE_SCHEDULED_", "MANYFORGE_VALIDATION_"})
      if (variable.starts_with(prefix))
        overrides.emplace_back(std::string(variable.substr(0U, equals)),
                               value(variable.substr(equals + 1U)));
  }
  return {"software", std::string(kJsonMediaType),
          content_identity::canonical_json(CanonicalValue(
              Object{{"image", CanonicalValue(std::move(image))},
                     {"overrides", CanonicalValue(std::move(overrides))},
                     {"version", CanonicalValue(MANYFORGE_SOFTWARE_VERSION)}}))};
}

HistorianEvent ApplicationStartedEvent(const std::string &application_start_id,
                                       const std::optional<AppliedDocument> &site_settings,
                                       const AppliedDocument &software,
                                       const HistorianRecordTime &time) {
  Object payload{{"schema_version", CanonicalValue("manyforge.application_started.v1")},
                 {"application_start_id", CanonicalValue(application_start_id)}};
  if (site_settings.has_value())
    payload.emplace_back("site_settings_digest", CanonicalValue(AppliedDocumentDigest(*site_settings)));
  std::vector<AppliedDocument> documents{software};
  if (site_settings.has_value()) documents.insert(documents.begin(), *site_settings);
  payload.emplace_back("content", ContentRefs(documents));
  payload.emplace_back("history_format", Number(SqliteEventHistoryStore::FormatVersion()));
  Array budgets;
  for (const auto &[name, bytes] : SqliteEventHistoryStore::RetentionBudgets())
    budgets.emplace_back(Object{{"retention_class", CanonicalValue(name)}, {"record_bytes", Number(bytes)}});
  payload.emplace_back("retention_budgets", CanonicalValue(std::move(budgets)));
  return MakeHistorianEvent("manyforge.manager", "application_started", "INFO", time.occurred_at_ns,
                            time.occurred_at_utc_ns, CanonicalValue(std::move(payload)));
}

} // namespace manyforge::headless
