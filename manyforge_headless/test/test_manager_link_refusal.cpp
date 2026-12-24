// The Manager's typed errors as they leave it (manager_link_refusal_internal.hpp).
// Its outside text is cut where it entered ManyForge to its schema capacity
// and marked `cut` (OD-499 (50), OD-515 C14, OD-516 (3.5)), so the refusal
// always encodes; text within its capacity is carried unchanged and unmarked.
// Every error the Manager sends is recorded whole once in its History under a
// reference that the carried (lean) copy names (OD-547 (1), (2)); a text past
// History's record ceiling keeps only that much in that record.

#include "manager_link_refusal_internal.hpp"

#include <manyforge_link_schema/l2_link_generated.h>
#include <manyforge_link_schema/link_catalog.generated.hpp>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <latch>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace manyforge::headless::detail {
namespace {

namespace catalog = link::catalog;

/// The link's answer encoder (cold: a refusal builds its own).
link::Encoder AnswerEncoder() {
  return {catalog::kL2FrameAnswerBytes, catalog::kL2FrameAnswerOffsets, false};
}

/// 3000 B of two-byte characters: over the link's 1 KiB outside-text capacity
/// and cut on a character boundary.
std::string TwoByteText() {
  std::string text;
  for (int index = 0; index < 1500; ++index) text += "\xC3\xA9";
  return text;
}

/// `text` ends at a UTF-8 character boundary.
bool WholeCharacters(const std::string_view text) {
  std::size_t at = 0U;
  while (at < text.size()) {
    const auto lead = static_cast<unsigned char>(text[at]);
    const std::size_t length = lead < 0x80U ? 1U : lead < 0xE0U ? 2U : lead < 0xF0U ? 3U : 4U;
    if (at + length > text.size()) return false;
    at += length;
  }
  return true;
}

TEST(ManagerLinkRefusal, ExternalTextOverItsCapacityIsCutMarkedAndEncodes) {
  auto error = core::MakeError("scene_commit_failed");
  error.producer = "manager";
  core::SetExternalText(error, TwoByteText());
  ASSERT_NE(error.external_text, nullptr);
  EXPECT_EQ(error.external_text->text.size(), link::kExternalTextBytes);
  EXPECT_TRUE(error.external_text->cut);
  EXPECT_TRUE(WholeCharacters(error.external_text->text));
  auto encoder = AnswerEncoder();
  const auto frame = EncodeL2Refusal(encoder, 7U, error);
  EXPECT_FALSE(encoder.failed());
  EXPECT_FALSE(frame.empty());
  EXPECT_LE(frame.size(), catalog::kL2FrameAnswerBytes);
}

TEST(ManagerLinkRefusal, TextWithinItsCapacityIsCarriedUnchangedAndUnmarked) {
  auto error = core::MakeError("authoring_not_ready");
  error.producer = "manager";
  core::SetExternalText(error, "not ready");
  ASSERT_NE(error.external_text, nullptr);
  EXPECT_EQ(error.external_text->text, "not ready");
  EXPECT_FALSE(error.external_text->cut);
  auto encoder = AnswerEncoder();
  EXPECT_FALSE(EncodeL2Refusal(encoder, 7U, error).empty());
  EXPECT_FALSE(encoder.failed());
}

// OD-501 (3), OD-491: the Manager's one History record of a refusal keeps the
// text as it entered the Manager (not the link's cut copy) and the typed error
// whole; the wire copy stays cut and marked.
TEST(ManagerLinkRefusal, TheRecordKeepsTheWholeTextAndTheTypedError) {
  const auto whole = TwoByteText();
  auto error = core::MakeError("manager_command_rejected");
  error.producer = "component_manager";
  core::SetExternalText(error, whole);
  ASSERT_NE(error.external_text, nullptr);
  ASSERT_TRUE(error.external_text->cut);
  const auto record =
      LinkRefusalRecord("manyforge.manager", error, whole,
                        {7U, "scene", "scene_owner_read"}, 42,
                        1796688000000000000LL);
  EXPECT_EQ(record.component, "manyforge.manager");
  EXPECT_EQ(record.event_type, "engine_request_refused");
  EXPECT_EQ(record.severity, "ERROR");
  EXPECT_FALSE(record.event_id.empty());
  const auto &payload = record.payload;
  const auto *kept_error = payload.find_object_member("error");
  ASSERT_NE(kept_error, nullptr);
  EXPECT_EQ(kept_error->find_object_member("code")->as_string(),
            "manager_command_rejected");
  EXPECT_EQ(kept_error->find_object_member("producer")->as_string(),
            "component_manager");
  const auto *external = kept_error->find_object_member("external_text");
  ASSERT_NE(external, nullptr);
  EXPECT_EQ(external->find_object_member("text")->as_string(), whole);
  EXPECT_EQ(payload.find_object_member("element")->as_string(), "scene");
  EXPECT_EQ(payload.find_object_member("command")->as_string(),
            "scene_owner_read");
  EXPECT_EQ(payload.find_object_member("request_id")->as_number(), 7.0);
}

// A text past History's record ceiling is kept up to it (the process ceiling,
// kMaximumHistorianPayloadBytes), cut at a character boundary and marked.
TEST(ManagerLinkRefusal, TheRecordKeepsTheTextUpToHistorysRecordCeiling) {
  std::string whole;
  for (std::size_t index = 0U; index < kMaximumHistorianPayloadBytes / 2U; ++index)
    whole += "\xC3\xA9";
  auto error = core::MakeError("manager_command_rejected");
  error.producer = "component_manager";
  core::SetExternalText(error, whole);
  const auto record = LinkRefusalRecord("manyforge.manager", error, whole,
                                        {1U, "manager", "run_start_read"}, 1,
                                        1796688000000000000LL);
  EXPECT_LE(record.payload_json.size(), kMaximumHistorianPayloadBytes);
  const auto *external = record.payload.find_object_member("error")
                             ->find_object_member("external_text");
  ASSERT_NE(external, nullptr);
  const auto &kept = external->find_object_member("text")->as_string();
  EXPECT_GE(kept.size(), kMaximumHistorianPayloadBytes - 512U);
  EXPECT_EQ(whole.compare(0U, kept.size(), kept), 0);
  EXPECT_TRUE(WholeCharacters(kept));
  EXPECT_TRUE(external->find_object_member("cut")->as_bool());
}

/// A History store that keeps what it is given (the Manager's historian
/// writes behind into it).
class KeptStore final : public IEventHistoryStore {
public:
  AppendStatus Append(const HistorianEvent &event) override {
    const std::lock_guard lock(mutex_);
    events_.push_back(event);
    return AppendStatus::kStored;
  }
  [[nodiscard]] std::vector<HistorianEvent> events() const {
    const std::lock_guard lock(mutex_);
    return events_;
  }
  HistorianPage Query(const HistorianQuery &) override { return {{}, false, std::nullopt}; }
  std::optional<HistorianStoredEvent> Read(std::uint64_t) override { return std::nullopt; }

private:
  mutable std::mutex mutex_;
  std::vector<HistorianEvent> events_;
};

// OD-547 (1): a Manager refusal names its record: the carried copy's
// reference is the Manager's (its start id, a sequence from 1), and the
// record keeps the error whole under that reference (top-level
// `error_reference`, the History key).
TEST(ManagerLinkRefusal, AManagerRefusalCarriesAReferenceThatNamesItsRecord) {
  constexpr std::uint64_t kManagerStart = 0x1234abcdULL;
  auto store = std::make_shared<KeptStore>();
  AsyncEventHistorian historian(store);
  core::ErrorReferenceSource references(kManagerStart);
  const ManagerErrorWriter writer(references, &historian);

  auto error = core::MakeError("manager_command_rejected");
  error.producer = "component_manager";
  const auto sent = writer.Keep(error, {7U, "scene", "scene_owner_read"});
  ASSERT_NE(sent.reference, nullptr);
  EXPECT_EQ(sent.reference->writer_epoch, kManagerStart);
  EXPECT_EQ(sent.reference->sequence, 1U);

  // The carried copy on L2 names it.
  auto encoder = AnswerEncoder();
  const auto frame = EncodeL2Refusal(encoder, 7U, sent);
  ASSERT_FALSE(frame.empty());
  const auto *root = flatbuffers::GetRoot<link::L2Frame>(frame.data());
  const auto *result = root->message_as_result();
  ASSERT_NE(result, nullptr);
  ASSERT_NE(result->error(), nullptr);
  ASSERT_NE(result->error()->reference(), nullptr);
  EXPECT_EQ(result->error()->reference()->writer_epoch(), kManagerStart);
  EXPECT_EQ(result->error()->reference()->sequence(), 1U);

  // An error that already names a reference (a peer's) passes through
  // unrecorded.
  const auto again = writer.Keep(sent, {8U, "scene", "scene_owner_read"});
  ASSERT_NE(again.reference, nullptr);
  EXPECT_EQ(again.reference->sequence, 1U);

  historian.Shutdown();
  const auto events = store->events();
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(events.front().component, "manyforge.manager");
  EXPECT_EQ(events.front().event_type, "engine_request_refused");
  const auto &payload = events.front().payload;
  ASSERT_NE(payload.find_object_member("error_reference"), nullptr);
  EXPECT_EQ(payload.find_object_member("error_reference")->as_string(),
            core::ErrorReferenceText(*sent.reference));
  const auto *kept = payload.find_object_member("error");
  ASSERT_NE(kept, nullptr);
  EXPECT_EQ(kept->find_object_member("code")->as_string(), "manager_command_rejected");
  EXPECT_NE(kept->find_object_member("reference"), nullptr);

  // A one-shot command's error (no engine request) is recorded as the
  // Manager's command refusal, without request members.
  AsyncEventHistorian one_shot_history(store);
  const ManagerErrorWriter one_shot(references, &one_shot_history);
  const auto refused = one_shot.Keep(core::MakeError("manager_command_rejected"), {});
  ASSERT_NE(refused.reference, nullptr);
  EXPECT_EQ(refused.reference->sequence, 2U);
  one_shot_history.Shutdown();
  const auto all = store->events();
  ASSERT_EQ(all.size(), 2U);
  EXPECT_EQ(all.back().event_type, "manager_command_refused");
  EXPECT_EQ(all.back().payload.find_object_member("request_id"), nullptr);
  EXPECT_EQ(all.back().payload.find_object_member("error_reference")->as_string(),
            core::ErrorReferenceText(*refused.reference));
}

// The same refusal repeated is one whole record and, at the episode's end, one
// count; every copy names the one record. Another cause gets its own record.
TEST(ManagerLinkRefusal, ARepeatedRefusalIsOneRecordAndOneCount) {
  auto store = std::make_shared<KeptStore>();
  AsyncEventHistorian historian(store);
  core::ErrorReferenceSource references(5U);
  RefusalEpisodes episodes("manager:5");
  const ManagerErrorWriter writer(references, &historian, &episodes);
  const RefusedRequest apply{std::nullopt, {}, "apply"};
  const auto first = writer.Keep(core::MakeError("apply_busy"), apply);
  ASSERT_NE(first.reference, nullptr);
  for (int repeat = 0; repeat < 99; ++repeat) {
    const auto again = writer.Keep(core::MakeError("apply_busy"), apply);
    ASSERT_NE(again.reference, nullptr);
    EXPECT_EQ(again.reference->sequence, first.reference->sequence);
  }
  const auto other = writer.Keep(core::MakeError("manager_command_rejected"), apply);
  EXPECT_NE(other.reference->sequence, first.reference->sequence);
  // Still running: nothing ends before the quiet time.
  const auto now = HostHistorianRecordTime();
  episodes.Flush(historian, now);
  episodes.Flush(historian, {now.occurred_at_ns + 2 * RefusalEpisodes::kQuietNs,
                             now.occurred_at_utc_ns + 2 * RefusalEpisodes::kQuietNs});
  // Ended: nothing left to count.
  episodes.Flush(historian, now, true);
  historian.Shutdown();
  const auto events = store->events();
  ASSERT_EQ(events.size(), 3U);
  EXPECT_EQ(events[0].event_type, "manager_command_refused");
  EXPECT_EQ(events[0].payload.find_object_member("command")->as_string(), "apply");
  EXPECT_EQ(events[0].payload.find_object_member("request_id"), nullptr);
  EXPECT_EQ(events[1].event_type, "manager_command_refused");
  const auto &count = events[2];
  EXPECT_EQ(count.event_type, "requests_rejected");
  EXPECT_EQ(count.component, "manyforge.manager");
  EXPECT_EQ(count.payload.find_object_member("count")->as_number(), 100.0);
  EXPECT_EQ(count.payload.find_object_member("source")->as_string(), "apply");
  EXPECT_EQ(count.payload.find_object_member("first_rejection")
                ->find_object_member("code")->as_string(),
            "apply_busy");
}

// Lanes that meet the same refusal at the same time: one of them is first.
TEST(ManagerLinkRefusal, SimultaneousFirstRefusalsAreOneRecordAndOneCount) {
  constexpr std::size_t kLanes = 8U;
  constexpr std::size_t kRounds = 50U;
  auto store = std::make_shared<KeptStore>();
  AsyncEventHistorian historian(store);
  core::ErrorReferenceSource references(5U);
  RefusalEpisodes episodes("manager:5");
  const ManagerErrorWriter writer(references, &historian, &episodes);
  for (std::size_t round = 0U; round < kRounds; ++round) {
    const auto command = "command_" + std::to_string(round);
    std::vector<std::uint64_t> sequences(kLanes);
    std::latch start(static_cast<std::ptrdiff_t>(kLanes));
    {
      std::vector<std::jthread> lanes;
      for (std::size_t lane = 0U; lane < kLanes; ++lane)
        lanes.emplace_back([&, lane] {
          const auto error = core::MakeError("apply_busy");
          start.arrive_and_wait();
          const auto kept = writer.Keep(error, {std::nullopt, {}, command});
          if (kept.reference != nullptr) sequences[lane] = kept.reference->sequence;
        });
    }
    for (const auto sequence : sequences) EXPECT_EQ(sequence, round + 1U);
    episodes.Flush(historian, HostHistorianRecordTime(), true);
  }
  historian.Shutdown();
  const auto events = store->events();
  ASSERT_EQ(events.size(), 2U * kRounds);
  for (std::size_t round = 0U; round < kRounds; ++round) {
    EXPECT_EQ(events[2U * round].event_type, "manager_command_refused");
    EXPECT_EQ(events[2U * round + 1U].event_type, "requests_rejected");
    EXPECT_EQ(events[2U * round + 1U].payload.find_object_member("count")->as_number(),
              static_cast<double>(kLanes));
  }
}

// Details that change with each refusal do not make another record; another
// reason does.
TEST(ManagerLinkRefusal, ARefusalWithChangingDetailsIsOneEpisode) {
  auto store = std::make_shared<KeptStore>();
  AsyncEventHistorian historian(store);
  core::ErrorReferenceSource references(5U);
  RefusalEpisodes episodes("manager:5");
  const ManagerErrorWriter writer(references, &historian, &episodes);
  const RefusedRequest apply{std::nullopt, {}, "apply"};
  for (int repeat = 0; repeat < 20; ++repeat) {
    auto error = core::MakeError("manager_command_rejected");
    core::SetExternalText(error, "revision " + std::to_string(repeat));
    static_cast<void>(writer.Keep(error, apply));
  }
  auto other = core::MakeError("manager_command_rejected");
  other.reason = link::ErrorReason::member_over_capacity;
  static_cast<void>(writer.Keep(other, apply));
  episodes.Flush(historian, HostHistorianRecordTime(), true);
  historian.Shutdown();
  const auto events = store->events();
  ASSERT_EQ(events.size(), 3U);
  EXPECT_EQ(events[0].event_type, "manager_command_refused");
  EXPECT_EQ(events[1].event_type, "manager_command_refused");
  EXPECT_EQ(events[2].event_type, "requests_rejected");
  EXPECT_EQ(events[2].payload.find_object_member("count")->as_number(), 20.0);
  EXPECT_EQ(events[2].payload.find_object_member("first_rejection")
                ->find_object_member("external_text")->find_object_member("text")->as_string(),
            "revision 0");
}

// A failure of the Manager's own names what it concerns, and the same failure
// of another gripper is another record.
TEST(ManagerLinkRefusal, AFailureOfTheManagerNamesWhatItConcerns) {
  auto store = std::make_shared<KeptStore>();
  AsyncEventHistorian historian(store);
  core::ErrorReferenceSource references(5U);
  RefusalEpisodes episodes("manager:5");
  const ManagerErrorWriter writer(references, &historian, &episodes);
  const auto error = core::MakeError("carried_object_lost_signal_unavailable");
  for (int repeat = 0; repeat < 3; ++repeat)
    static_cast<void>(writer.Keep(error, {.component_id = "gripper.1", .command_target_id = "main"},
                                  "carried_object_lost_not_cleared"));
  static_cast<void>(writer.Keep(error, {.component_id = "gripper.2", .command_target_id = "main"},
                                "carried_object_lost_not_cleared"));
  static_cast<void>(writer.Keep(core::MakeError("component_process_killed"),
                                {.component_id = "headless", .pid = 42},
                                "application_stop_incomplete"));
  historian.Shutdown();
  const auto events = store->events();
  ASSERT_EQ(events.size(), 3U);
  EXPECT_EQ(events[0].payload.find_object_member("component_id")->as_string(), "gripper.1");
  EXPECT_EQ(events[0].payload.find_object_member("command_target_id")->as_string(), "main");
  EXPECT_EQ(events[0].payload.find_object_member("pid"), nullptr);
  EXPECT_EQ(events[1].payload.find_object_member("component_id")->as_string(), "gripper.2");
  EXPECT_EQ(events[2].payload.find_object_member("component_id")->as_string(), "headless");
  EXPECT_EQ(events[2].payload.find_object_member("pid")->as_number(), 42.0);
}

// More causes than the table holds: each is still recorded whole.
TEST(ManagerLinkRefusal, AFullEpisodeTableStillRecordsEveryCause) {
  auto store = std::make_shared<KeptStore>();
  AsyncEventHistorian historian(store);
  core::ErrorReferenceSource references(5U);
  RefusalEpisodes episodes("manager:5");
  const ManagerErrorWriter writer(references, &historian, &episodes);
  constexpr auto kCauses = RefusalEpisodes::kMaximumEpisodes + 5U;
  for (std::size_t index = 0U; index < kCauses; ++index) {
    const auto command = "command_" + std::to_string(index);
    EXPECT_NE(writer.Keep(core::MakeError("apply_busy"), {std::nullopt, {}, command}).reference,
              nullptr);
  }
  episodes.Flush(historian, HostHistorianRecordTime(), true);
  historian.Shutdown();
  EXPECT_EQ(store->events().size(), kCauses);
}

// "Nothing applied" answers a state read; the same code on a command, or
// another code on the read, is a refusal.
static_assert(IsNothingAppliedAnswer("applied_selection", "program_applied_selection_not_found"));
static_assert(IsNothingAppliedAnswer("committed_activation", "program_not_selected"));
static_assert(!IsNothingAppliedAnswer("applied_status", "program_applied_selection_invalid"));
static_assert(!IsNothingAppliedAnswer("apply", "program_applied_selection_not_active"));

// Without History the error leaves as it is: no reference names a record
// that does not exist.
TEST(ManagerLinkRefusal, WithoutHistoryAnErrorLeavesWithoutAReference) {
  core::ErrorReferenceSource references(1U);
  const ManagerErrorWriter writer(references, nullptr);
  EXPECT_EQ(writer.Keep(core::MakeError("manager_command_rejected"), {}).reference, nullptr);
  EXPECT_EQ(ManagerErrorWriter().Keep(core::MakeError("manager_command_rejected"), {}).reference,
            nullptr);
}

// A Manager reply its link's schema refuses (OD-493 G-cat2) leaves as the
// Manager's typed refusal with the converter's path and problem as typed
// details, never text: a shape defect as `manager_command_rejected`; a bound
// as `manager_command_response_oversized`, `member_over_capacity`. Kept, it is
// recorded whole once and its carried copy names the record.
TEST(ManagerLinkRefusal, ASchemaRefusedReplyCarriesTheConvertersAccount) {
  const link::document::DocumentRefusal shape{link::document::DocumentError::kShape,
                                              "SceneSceneCommitResult.request_key",
                                              link::ProblemKind::wrong_type};
  const auto rejected = SchemaRefusedReplyError(shape, "component_manager");
  EXPECT_EQ(rejected.code, "manager_command_rejected");
  EXPECT_EQ(rejected.producer, "component_manager");
  EXPECT_EQ(rejected.external_text, nullptr);
  const auto *details = core::DetailsOf<link::ErrorDetailsComponentActionT>(rejected);
  ASSERT_NE(details, nullptr);
  ASSERT_NE(details->problem, nullptr);
  EXPECT_EQ(details->problem->path, shape.path);
  EXPECT_EQ(details->problem->problem, link::ProblemKind::wrong_type);

  const link::document::DocumentRefusal bound{link::document::DocumentError::kCapacityExceeded,
                                              "SceneSceneCommitResult.request_key",
                                              link::ProblemKind::too_large};
  const auto oversized = SchemaRefusedReplyError(bound, "component_manager");
  EXPECT_EQ(oversized.code, "manager_command_response_oversized");
  EXPECT_EQ(oversized.reason, link::ErrorReason::member_over_capacity);
  EXPECT_EQ(oversized.external_text, nullptr);

  auto store = std::make_shared<KeptStore>();
  AsyncEventHistorian historian(store);
  core::ErrorReferenceSource references(5U);
  const ManagerErrorWriter writer(references, &historian);
  const auto sent = writer.Keep(rejected, {9U, "scene", "scene_commit"});
  ASSERT_NE(sent.reference, nullptr);
  auto encoder = AnswerEncoder();
  const auto frame = EncodeL2Refusal(encoder, 9U, sent);
  ASSERT_FALSE(frame.empty());
  const auto *result = flatbuffers::GetRoot<link::L2Frame>(frame.data())->message_as_result();
  ASSERT_NE(result, nullptr);
  ASSERT_NE(result->error(), nullptr);
  ASSERT_NE(result->error()->code(), nullptr);
  EXPECT_EQ(result->error()->code()->string_view(), rejected.code);
  EXPECT_EQ(result->error()->external_text(), nullptr);
  ASSERT_NE(result->error()->reference(), nullptr);
  EXPECT_EQ(result->error()->reference()->writer_epoch(), sent.reference->writer_epoch);
  EXPECT_EQ(result->error()->reference()->sequence(), sent.reference->sequence);
  historian.Shutdown();
  const auto events = store->events();
  ASSERT_EQ(events.size(), 1U);
  const auto *kept = events.front().payload.find_object_member("error");
  ASSERT_NE(kept, nullptr);
  EXPECT_EQ(kept->find_object_member("external_text"), nullptr);
  const auto *kept_details = kept->find_object_member("details");
  ASSERT_NE(kept_details, nullptr);
  const auto *kept_problem = kept_details->find_object_member("problem");
  ASSERT_NE(kept_problem, nullptr);
  using content_identity::CanonicalValue;
  EXPECT_EQ(*kept_problem, CanonicalValue(CanonicalValue::Object{
      {"path", CanonicalValue(shape.path)}, {"problem", CanonicalValue("wrong_type")}}));
  EXPECT_EQ(events.front().payload.find_object_member("error_reference")->as_string(),
            core::ErrorReferenceText(*sent.reference));
}

// OD-549 (3): N, derived from History's record ceiling, the record's
// envelope, the lean error's bound and one diagnostic's worst case.
static_assert(kRecordedReferenceDiagnosticsLimit ==
              (kMaximumHistorianPayloadBytes - kManagerErrorRecordEnvelopeJsonBytes -
               link::catalog::kLinkErrorMaxJsonBytes) /
                  kReferenceDiagnosticJsonBytes);

}  // namespace
}  // namespace manyforge::headless::detail
