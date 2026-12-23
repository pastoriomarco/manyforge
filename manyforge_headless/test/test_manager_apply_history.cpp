#include <algorithm>

// G slice 2: the Manager's change records of History: the Apply's terminal,
// the content it applied by digest, the start, a change of the system time.

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <tuple>
#include <stdexcept>
#include <string>
#include <vector>

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/client_address.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/program_contract.hpp>

#include "assistant_authoring_fixture.hpp"

#include "manyforge_headless/event_historian.hpp"
#include "manyforge_headless/history_link.hpp"
#include "manyforge_headless/manager_change_records.hpp"

namespace manyforge::headless {
namespace {

using component_manager::ManagerApplyKind;
using component_manager::ManagerApplyTerminalOutcomeState;
using content_identity::CanonicalValue;
using private_stream::history::kHistoryContentSegmentRawBytes;

class TemporaryDirectory final {
public:
  TemporaryDirectory() {
    auto pattern = (std::filesystem::temp_directory_path() / "manyforge-apply-history-XXXXXX").string();
    buffer_.assign(pattern.begin(), pattern.end());
    buffer_.push_back('\0');
    const auto *created = ::mkdtemp(buffer_.data());
    if (created == nullptr) throw std::runtime_error("mkdtemp failed");
    path_ = created;
  }
  ~TemporaryDirectory() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }
  [[nodiscard]] const std::filesystem::path &path() const noexcept { return path_; }

private:
  std::vector<char> buffer_;
  std::filesystem::path path_;
};

const std::string kStart = "0123456789abcdef";

std::string Digest(const char fill) { return "sha256:" + std::string(64U, fill); }

const CanonicalValue &Member(const CanonicalValue &object, const std::string_view name) {
  const auto *member = object.find_object_member(name);
  if (member == nullptr) throw std::runtime_error("no member " + std::string(name));
  return *member;
}

/// A status holding an intent and a terminal outcome, as the journal hands it
/// to its observer (the builders read nothing else).
component_manager::PersistedManagerApplyStatus Status(const ManagerApplyTerminalOutcomeState state,
                                                      const bool with_scope = true) {
  using namespace component_manager;
  ManagerApplyIntentDTO intent{
      core::PublicRequestContextDTO{core::RequestKey::Make(core::RequestKeyClass::kInternal, 0U,
                                                           static_cast<std::uint64_t>(core::RequestKeyMinter::kManager), 1U),
                                    "apply-history-test"},
      core::ApplyId(4U),
      core::ApplyGeneration(1U),
      core::CellId("cell-1"),
      core::ProjectionRevisionDTO{core::RetainedBundleId(Digest('a')), core::GraphRevision(Digest('b')),
                                  core::SceneRevision{core::SceneId(Digest('c')), 7U, core::ContentDigest(Digest('d'))}},
      core::RetainedBundleId(Digest('e')),
      core::GraphRevision(Digest('f')),
      ManagerApplyPreparedActivationDTO{core::ContentDigest(Digest('1')), core::DeploymentRevision(Digest('2')),
                                        core::ProgramBindingId(Digest('3')), core::ContentDigest(Digest('4')),
                                        R"({"program_revision":")" + Digest('5') + R"("})"},
      core::AdmissionGeneration(7U),
      std::nullopt,
      ManagerSceneInitialization::kInitialize,
      ManagerApplyKind::kLoad,
  };
  PersistedManagerApplyStatus status{PersistedManagerApplyIntent{intent, core::ContentDigest(Digest('6'))},
                                   std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt,
                                   std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt};
  if (with_scope) {
    deployment::ApplyComponentDeltaDTO delta;
    delta.components.push_back({core::ControllableComponentId("lite6"), deployment::ApplyComponentDisposition::kReplace,
                                std::nullopt, std::nullopt, {}, {}, {}});
    delta.components.push_back({core::ControllableComponentId("gripper"), deployment::ApplyComponentDisposition::kAdd,
                                std::nullopt, std::nullopt, {}, {}, {}});
    ManagerApplyAffectedScopeDTO scope{core::ApplyId(4U), core::ApplyGeneration(1U),
                                       core::ConfigurationFenceScopeDTO{},
                                       core::ApplyFenceBusyDispositionDTO::kRejectIfAffectedBusy,
                                       std::move(delta)};
    status.affected_scope = PersistedManagerApplyAffectedScope{std::move(scope), core::ContentDigest(Digest('6')),
                                                              core::ContentDigest(Digest('7'))};
  }
  ManagerApplyTerminalOutcomeDTO terminal{core::ApplyId(4U), core::ApplyGeneration(1U), std::nullopt, std::nullopt,
                                          std::nullopt, std::nullopt, state, std::nullopt};
  if (state != ManagerApplyTerminalOutcomeState::kSucceeded) {
    auto error = core::MakeError("apply_admission_failed");
    error.producer = "component_manager";
    terminal.failure = ManagerApplyFailureEvidenceDTO{
        core::ContentDigest(Digest('6')), ManagerApplyPhase::kAccepted, std::move(error),
        state == ManagerApplyTerminalOutcomeState::kFailed ? ManagerApplyEffectDisposition::kKnown
                                                           : ManagerApplyEffectDisposition::kUnknown,
        ManagerApplyEffectBoundary::kUnknown};
  }
  status.terminal_outcome = PersistedManagerApplyTerminalOutcome{std::move(terminal), core::ContentDigest(Digest('8'))};
  return status;
}

AppliedDocument Document(const std::string &role, std::string bytes) {
  return {role, "application/json", std::move(bytes)};
}

HistorianRecordTime Time() { return {5, 1797415200000000000}; }

CanonicalValue Payload(const HistorianEvent &event) { return event.payload; }

std::string Decode64(const std::string &text) {
  std::string out;
  std::uint32_t group = 0U;
  int bits = 0;
  for (const char c : text) {
    if (c == '=') break;
    const auto position = std::string_view("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/").find(c);
    group = group << 6U | static_cast<std::uint32_t>(position);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<char>(group >> static_cast<unsigned>(bits) & 0xFFU));
    }
  }
  return out;
}

TEST(ManagerApplyHistory, OneRecordPerTerminalOutcome) {
  const auto documents = std::vector{Document("deployment", "{\"a\":1}")};
  for (const auto &[state, outcome, severity] :
       {std::tuple{ManagerApplyTerminalOutcomeState::kSucceeded, "succeeded", "INFO"},
        std::tuple{ManagerApplyTerminalOutcomeState::kFailed, "failed", "ERROR"},
        std::tuple{ManagerApplyTerminalOutcomeState::kUnknownEffect, "unknown_effect", "ERROR"}}) {
    const auto event = ApplyFinishedEvent(Status(state), documents, Time());
    EXPECT_EQ(event.component, "manyforge.manager");
    EXPECT_EQ(event.event_type, "apply_finished");
    EXPECT_EQ(event.severity, severity);
    const auto payload = Payload(event);
    EXPECT_EQ(Member(payload, "schema_version").as_string(), "manyforge.apply_record.v1");
    EXPECT_EQ(Member(payload, "outcome").as_string(), outcome);
    EXPECT_EQ(Member(payload, "apply_kind").as_string(), "load");
    EXPECT_EQ(Member(payload, "scene_initialization").as_string(), "initialize");
    EXPECT_EQ(payload.find_object_member("error") != nullptr, state != ManagerApplyTerminalOutcomeState::kSucceeded);
    const auto &before = Member(payload, "before");
    EXPECT_EQ(Member(before, "retained_bundle_id").as_string(), Digest('a'));
    const auto &after = Member(payload, "after");
    EXPECT_EQ(Member(after, "retained_bundle_id").as_string(), Digest('e'));
    EXPECT_EQ(Member(after, "deployment_revision").as_string(), Digest('2'));
    EXPECT_EQ(Member(after, "program_binding_id").as_string(), Digest('3'));
    EXPECT_EQ(Member(after, "captured_input_digest").as_string(), Digest('1'));
    const auto &content = Member(after, "content").as_array();
    ASSERT_EQ(content.size(), 1U);
    EXPECT_EQ(Member(content.front(), "content_digest").as_string(), AppliedDocumentDigest(documents.front()));
    EXPECT_EQ(Member(content.front(), "role").as_string(), "deployment");
    const auto &components = Member(payload, "components").as_array();
    ASSERT_EQ(components.size(), 2U);
    EXPECT_EQ(Member(components.front(), "component_id").as_string(), "lite6");
    EXPECT_EQ(Member(components.front(), "disposition").as_string(), "replace");
  }
  // A failed Apply is known to have changed nothing: it keeps no content.
  EXPECT_TRUE(AppliedContentIsKept(Status(ManagerApplyTerminalOutcomeState::kSucceeded).terminal_outcome->terminal_outcome));
  EXPECT_TRUE(AppliedContentIsKept(Status(ManagerApplyTerminalOutcomeState::kUnknownEffect).terminal_outcome->terminal_outcome));
  EXPECT_FALSE(AppliedContentIsKept(Status(ManagerApplyTerminalOutcomeState::kFailed).terminal_outcome->terminal_outcome));
}

TEST(ManagerApplyHistory, TheRecordNamesItsCaller) {
  // The record names the Apply's request; a migrated Apply has no attribution.
  auto status = Status(ManagerApplyTerminalOutcomeState::kSucceeded, false);
  const auto migrated = Member(Payload(ApplyFinishedEvent(status, {}, Time())), "caller");
  EXPECT_EQ(Member(migrated, "source_label").as_string(), "apply-history-test");
  EXPECT_EQ(Member(migrated, "request_key").as_string(),
            core::RequestKeyText(status.intent.intent.request_context.request_key));
  EXPECT_EQ(migrated.find_object_member("transport"), nullptr);
  EXPECT_EQ(migrated.find_object_member("principal_id"), nullptr);
  // An authenticated REST Apply names how and by whom it came.
  const auto address = core::ParseClientAddress("192.168.1.20");
  ASSERT_TRUE(address.has_value());
  status.intent.intent.request_attribution = core::RequestAttributionDTO{
      core::RequestTransportDTO::kHttp, core::RequestAssuranceDTO::kExternallyAuthenticated,
      std::string("operator.1"), *address};
  const auto caller = Member(Payload(ApplyFinishedEvent(status, {}, Time())), "caller");
  EXPECT_EQ(Member(caller, "transport").as_string(), "http");
  EXPECT_EQ(Member(caller, "assurance").as_string(), "externally_authenticated");
  EXPECT_EQ(Member(caller, "principal_id").as_string(), "operator.1");
  EXPECT_EQ(Member(caller, "client_address").as_string(), "192.168.1.20");
  // An unverified Apply names no principal; an unknown address is left out.
  status.intent.intent.request_attribution = core::RequestAttributionDTO{
      core::RequestTransportDTO::kHttp, core::RequestAssuranceDTO::kUnverified, std::nullopt, {}};
  const auto unverified = Member(Payload(ApplyFinishedEvent(status, {}, Time())), "caller");
  EXPECT_EQ(Member(unverified, "assurance").as_string(), "unverified");
  EXPECT_EQ(unverified.find_object_member("principal_id"), nullptr);
  EXPECT_EQ(unverified.find_object_member("client_address"), nullptr);
}

TEST(ManagerApplyHistory, AFailedApplysSummaryCarriesItsErrorCode) {
  const auto failed = ApplyFinishedEvent(Status(ManagerApplyTerminalOutcomeState::kFailed), {}, Time());
  const auto summary = HistorianSummaryEventValue(failed, std::nullopt, std::nullopt, false);
  EXPECT_EQ(Member(summary, "code").as_string(), "apply_admission_failed");
  const auto succeeded = ApplyFinishedEvent(Status(ManagerApplyTerminalOutcomeState::kSucceeded), {}, Time());
  EXPECT_EQ(HistorianSummaryEventValue(succeeded, std::nullopt, std::nullopt, false).find_object_member("code"), nullptr);
}

TEST(ManagerApplyHistory, AMigratedApplyCarriesNoKind) {
  auto status = Status(ManagerApplyTerminalOutcomeState::kSucceeded, false);
  status.intent.intent.apply_kind.reset();
  const auto payload = Payload(ApplyFinishedEvent(status, {}, Time()));
  EXPECT_EQ(payload.find_object_member("apply_kind"), nullptr);
  EXPECT_TRUE(Member(payload, "components").as_array().empty());
}

TEST(ManagerApplyHistory, ContentSegmentsRoundTripToTheSameBytes) {
  // Larger than two segments, every byte value present.
  std::string bytes;
  for (std::size_t index = 0U; index < 2U * kHistoryContentSegmentRawBytes + 1001U; ++index)
    bytes.push_back(static_cast<char>(index * 31U + index / 251U));
  const auto document = Document("program", bytes);
  const auto events = AppliedContentEvents(document, Time());
  ASSERT_EQ(events.size(), 4U);
  const auto header = Payload(events.front());
  EXPECT_EQ(events.front().event_type, "applied_content");
  EXPECT_EQ(Member(header, "content_digest").as_string(), AppliedDocumentDigest(document));
  EXPECT_EQ(Member(header, "media_type").as_string(), "application/json");
  EXPECT_EQ(Member(header, "bytes").as_number(), static_cast<double>(bytes.size()));
  EXPECT_EQ(Member(header, "segment_count").as_number(), 3.0);
  std::string joined;
  for (std::size_t index = 1U; index < events.size(); ++index) {
    EXPECT_EQ(events[index].event_type, "applied_content_segment");
    // A full segment's row is at most 192 KiB of base64, its record well
    // inside History's 256 KiB record ceiling.
    EXPECT_LT(events[index].payload_json.size(), kMaximumHistorianPayloadBytes);
    const auto segment = Payload(events[index]);
    EXPECT_EQ(Member(segment, "segment_index").as_number(), static_cast<double>(index - 1U));
    EXPECT_EQ(Member(segment, "content_digest").as_string(), AppliedDocumentDigest(document));
    const auto &data = Member(segment, "data_base64").as_string();
    EXPECT_LE(data.size(), 192U * 1024U);
    if (index < 3U) {
      EXPECT_EQ(data.size(), 192U * 1024U);
    }
    joined += Decode64(data);
  }
  EXPECT_EQ(joined, bytes);
  EXPECT_EQ(content_identity::sha256_digest(joined), AppliedDocumentDigest(document));
  // An empty document is a header and one empty segment.
  EXPECT_EQ(AppliedContentEvents(Document("receipt", ""), Time()).size(), 2U);
}

TEST(ManagerApplyHistory, TheSameDigestIsKeptOnce) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  const auto document = Document("deployment", std::string(3U * kHistoryContentSegmentRawBytes / 2U, 'x'));
  for (const auto &event : AppliedContentEvents(document, Time()))
    EXPECT_EQ(store.Append(event), IEventHistoryStore::AppendStatus::kStored);
  // The same document again, at another time, adds nothing.
  for (const auto &event : AppliedContentEvents(document, {9, 1797415500000000000}))
    EXPECT_EQ(store.Append(event), IEventHistoryStore::AppendStatus::kDuplicate);
  HistorianQuery query;
  query.event_types = {"applied_content", "applied_content_segment"};
  EXPECT_EQ(store.Query(query).events.size(), 3U);
  // A different document is kept.
  const auto other = Document("program", "other");
  for (const auto &event : AppliedContentEvents(other, Time()))
    EXPECT_EQ(store.Append(event), IEventHistoryStore::AppendStatus::kStored);
  EXPECT_EQ(store.Query(query).events.size(), 5U);
  // The change log syncs each commit.
  EXPECT_TRUE(store.LastCommitDurable());
  store.Close();
}

std::size_t CountOf(SqliteEventHistoryStore &store, const std::string &type) {
  HistorianQuery query;
  query.event_types = {type};
  return store.Query(query).events.size();
}

TEST(ManagerApplyHistory, ContentLivesAsLongAsALastReferencingRecord) {
  TemporaryDirectory directory;
  const auto first = Document("deployment", "first");
  const auto second = Document("deployment", "second");
  const auto finished = [&](const AppliedDocument &document, const std::uint64_t id) {
    auto status = Status(ManagerApplyTerminalOutcomeState::kSucceeded, false);
    status.intent.intent.apply_id = core::ApplyId(id);
    return ApplyFinishedEvent(status, {document},
        {static_cast<std::int64_t>(id), 1797415200000000000});
  };
  const auto bytes = [](const HistorianEvent &event) {
    return static_cast<std::int64_t>(HistorianPersistenceJson(event).size());
  };
  const auto content_bytes = [&](const AppliedDocument &document) {
    std::int64_t total = 0;
    for (const auto &event : AppliedContentEvents(document, Time())) total += bytes(event);
    return total;
  };
  auto budgets = HistorianClassBudgets{};
  budgets.record_bytes[3] = content_bytes(first) + content_bytes(second) +
      std::max(bytes(finished(first, 1U)) + bytes(finished(first, 2U)) + bytes(finished(second, 3U)),
               bytes(finished(first, 2U)) + bytes(finished(second, 3U)) + bytes(finished(second, 4U)));
  SqliteEventHistoryStore store(directory.path(), kStart, {}, {}, {}, budgets);
  const auto apply = [&](const AppliedDocument &document, const std::uint64_t id,
                         const IEventHistoryStore::AppendStatus expected) {
    EXPECT_EQ(store.Append(finished(document, id)), IEventHistoryStore::AppendStatus::kStored);
    // Content already kept by an earlier Apply is a duplicate, not stored again.
    for (const auto &event : AppliedContentEvents(document, Time()))
      EXPECT_EQ(store.Append(event), expected);
  };
  apply(first, 1U, IEventHistoryStore::AppendStatus::kStored);
  EXPECT_EQ(CountOf(store, "applied_content"), 1U);
  // Another Apply of the same content shares it.
  apply(first, 2U, IEventHistoryStore::AppendStatus::kDuplicate);
  EXPECT_EQ(CountOf(store, "apply_finished"), 2U);
  EXPECT_EQ(CountOf(store, "applied_content"), 1U);
  apply(second, 3U, IEventHistoryStore::AppendStatus::kStored);
  EXPECT_EQ(CountOf(store, "apply_finished"), 3U);
  EXPECT_EQ(CountOf(store, "applied_content"), 2U);
  // Apply 1 is pruned; Apply 2 still names the first document.
  apply(second, 4U, IEventHistoryStore::AppendStatus::kDuplicate);
  EXPECT_EQ(CountOf(store, "apply_finished"), 3U);
  EXPECT_EQ(CountOf(store, "applied_content"), 2U);
  // Apply 2, the last to name it, is pruned: the first document goes with it.
  apply(second, 5U, IEventHistoryStore::AppendStatus::kDuplicate);
  EXPECT_EQ(CountOf(store, "applied_content"), 1U);
  EXPECT_EQ(CountOf(store, "applied_content_segment"), 1U);
  HistorianQuery query;
  query.event_types = {"applied_content"};
  EXPECT_EQ(Member(store.Query(query).events.front().event.payload, "content_digest").as_string(),
            AppliedDocumentDigest(second));
  store.Close();
}

TEST(ManagerApplyHistory, ContentNothingNamesIsPrunedFirst) {
  TemporaryDirectory directory;
  const auto kept = Document("program", "kept");
  const auto record = ApplyFinishedEvent(Status(ManagerApplyTerminalOutcomeState::kSucceeded, false), {kept}, Time());
  const auto content = AppliedContentEvents(kept, Time());
  auto budgets = HistorianClassBudgets{};
  budgets.record_bytes[3] = static_cast<std::int64_t>(HistorianPersistenceJson(record).size());
  for (const auto &event : content)
    budgets.record_bytes[3] += static_cast<std::int64_t>(HistorianPersistenceJson(event).size());
  SqliteEventHistoryStore store(directory.path(), kStart, {}, {}, {}, budgets);
  // An orphan (its record was lost), then a record with its own content.
  for (const auto &event : AppliedContentEvents(Document("deployment", "orphan"), Time()))
    EXPECT_EQ(store.Append(event), IEventHistoryStore::AppendStatus::kStored);
  EXPECT_EQ(store.Append(record), IEventHistoryStore::AppendStatus::kStored);
  for (const auto &event : content)
    EXPECT_EQ(store.Append(event), IEventHistoryStore::AppendStatus::kStored);
  // The byte budget accommodates the referenced content and its record.
  EXPECT_EQ(CountOf(store, "apply_finished"), 1U);
  HistorianQuery query;
  query.event_types = {"applied_content"};
  const auto page = store.Query(query);
  ASSERT_EQ(page.events.size(), 1U);
  EXPECT_EQ(Member(page.events.front().event.payload, "content_digest").as_string(), AppliedDocumentDigest(kept));
  store.Close();
}

TEST(ManagerApplyHistory, AppliedDocumentsAreReadThroughTheStoreReaders) {
  // A real activation root (a copy: the Program store locks its root): the
  // retained bundle and the Program published against it, read through the
  // stores' verified readers.
  TemporaryDirectory directory;
  const auto root = directory.path() / "activation";
  std::filesystem::copy(MANYFORGE_HEADLESS_TEST_ASSISTANT_PACKAGE_ROOT, root,
                        std::filesystem::copy_options::recursive);
  const auto bundle = test::LoadAssistantAuthoringBundle();
  std::string program_revision;
  for (const auto &entry : std::filesystem::recursive_directory_iterator(root / "programs")) {
    if (!entry.is_regular_file() || entry.path().extension() != ".json") continue;
    std::ifstream stream(entry.path(), std::ios::binary);
    const std::string bytes{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
    ASSERT_TRUE(program_revision.empty()) << "the fixture publishes one Program";
    program_revision = Member(content_identity::parse_canonical_json(bytes), "program_revision").as_string();
  }
  ASSERT_FALSE(program_revision.empty());
  const deployment::FilesystemVerifiedRetainedBundleSource bundles(root);
  const deployment::FilesystemProgramRepository programs(root);
  auto status = Status(ManagerApplyTerminalOutcomeState::kSucceeded, false);
  auto &intent = status.intent.intent;
  intent.candidate_retained_bundle_id = bundle->retained_bundle_id();
  intent.prepared_activation.canonical_receipt_json = R"({"program_revision":")" + program_revision + R"("})";
  const auto documents = ReadAppliedDocuments(bundles, programs, status);
  ASSERT_EQ(documents.size(), 3U);
  EXPECT_EQ(documents[0].role, "deployment");
  EXPECT_EQ(documents[0].bytes, bundle->canonical_bytes());
  EXPECT_EQ(documents[1].role, "program");
  EXPECT_EQ(Member(content_identity::parse_canonical_json(documents[1].bytes), "program_revision").as_string(),
            program_revision);
  EXPECT_EQ(documents[2].role, "receipt");
  EXPECT_EQ(documents[2].bytes, intent.prepared_activation.canonical_receipt_json);
  // A Scenario without a Program applies the Deployment and the receipt only.
  intent.prepared_activation.canonical_receipt_json = "{}";
  EXPECT_EQ(ReadAppliedDocuments(bundles, programs, status).size(), 2U);
  // A Program the store does not hold, or a missing bundle, is a typed failure.
  intent.prepared_activation.canonical_receipt_json = R"({"program_revision":")" + Digest('9') + R"("})";
  EXPECT_THROW(static_cast<void>(ReadAppliedDocuments(bundles, programs, status)), core::ProblemError);
  intent.candidate_retained_bundle_id = core::RetainedBundleId(Digest('9'));
  EXPECT_THROW(static_cast<void>(ReadAppliedDocuments(bundles, programs, status)), core::ProblemError);
}

TEST(ManagerApplyHistory, TheStartRecordNamesTheSiteSettings) {
  const auto settings = Document("site_settings", "{\"site\":true}");
  const auto software = Document("software", "{\"version\":\"1\"}");
  const auto event = ApplicationStartedEvent(kStart, settings, software, Time());
  EXPECT_EQ(event.component, "manyforge.manager");
  EXPECT_EQ(event.event_type, "application_started");
  const auto payload = Payload(event);
  EXPECT_EQ(Member(payload, "application_start_id").as_string(), kStart);
  EXPECT_EQ(Member(payload, "site_settings_digest").as_string(), AppliedDocumentDigest(settings));
  EXPECT_EQ(Member(Member(payload, "content").as_array().front(), "role").as_string(), "site_settings");
  EXPECT_EQ(Member(payload, "history_format").as_number(), static_cast<double>(SqliteEventHistoryStore::FormatVersion()));
  EXPECT_EQ(Member(payload, "retention_budgets").as_array().size(), SqliteEventHistoryStore::RetentionBudgets().size());
  // Without a site settings document it names none.
  const auto without = Payload(ApplicationStartedEvent(kStart, std::nullopt, software, Time()));
  EXPECT_EQ(without.find_object_member("site_settings_digest"), nullptr);
  ASSERT_EQ(Member(without, "content").as_array().size(), 1U);
  EXPECT_EQ(Member(Member(without, "content").as_array().front(), "role").as_string(), "software");
  // It is a change-log record: it syncs its commit.
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  EXPECT_EQ(store.Append(event), IEventHistoryStore::AppendStatus::kStored);
  EXPECT_TRUE(store.LastCommitDurable());
  store.Close();
}

// What ran: the version, the image's facts and the environment overrides that
// change motion, and no other variable.
TEST(ManagerApplyHistory, TheSoftwareDocumentNamesTheVersionAndTheOverrides) {
  ASSERT_EQ(::setenv("MANYFORGE_IMAGE_REVISION", "abc", 1), 0);
  ASSERT_EQ(::setenv("MANYFORGE_EXPERIMENTAL_RELEASE_TIMER_LATENCY_MS", "3", 1), 0);
  ASSERT_EQ(::setenv("MANYFORGE_OTHER_SETTING", "hidden", 1), 0);
  const auto document = SoftwareDocument();
  ::unsetenv("MANYFORGE_IMAGE_REVISION");
  ::unsetenv("MANYFORGE_EXPERIMENTAL_RELEASE_TIMER_LATENCY_MS");
  ::unsetenv("MANYFORGE_OTHER_SETTING");
  EXPECT_EQ(document.role, "software");
  EXPECT_NE(document.bytes.find("\"version\":\""), std::string::npos);
  EXPECT_NE(document.bytes.find("\"revision\":\"abc\""), std::string::npos);
  EXPECT_NE(document.bytes.find("\"MANYFORGE_EXPERIMENTAL_RELEASE_TIMER_LATENCY_MS\":\"3\""),
            std::string::npos);
  EXPECT_EQ(document.bytes.find("hidden"), std::string::npos);
}

TEST(ManagerApplyHistory, ASetOfTheClockIsRecordedFromTheKnownOffset) {
  // The offset was 1000 s; the monotonic clock reads 50 s and the realtime
  // clock 1090 s: the clock was set 40 s forward.
  constexpr std::int64_t second = 1000000000LL;
  const auto change = ComputeSystemTimeChange(1000 * second, 50 * second, 1090 * second);
  EXPECT_EQ(change.monotonic_ns, 50 * second);
  EXPECT_EQ(change.utc_before_ns, 1050 * second);
  EXPECT_EQ(change.utc_after_ns, 1090 * second);
  EXPECT_EQ(change.offset_change_ns, 40 * second);
  const auto event = SystemTimeChangedEvent(change);
  EXPECT_EQ(event.component, "manyforge.manager");
  EXPECT_EQ(event.event_type, "system_time_changed");
  EXPECT_EQ(Member(event.payload, "offset_change_ns").as_string(), std::to_string(40 * second));
  // A set backwards is a negative change.
  EXPECT_EQ(ComputeSystemTimeChange(1000 * second, 50 * second, 1000 * second).offset_change_ns, -50 * second);
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  EXPECT_EQ(store.Append(event), IEventHistoryStore::AppendStatus::kStored);
  EXPECT_TRUE(store.LastCommitDurable());
  store.Close();
}

} // namespace
} // namespace manyforge::headless
