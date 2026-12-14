// The Manager's typed refusal on L2 (manager_link_refusal_internal.hpp): the
// one typed error whole. Its outside text is cut where it entered ManyForge to
// its schema capacity and marked `cut` (OD-499 (50), OD-515 C14, OD-516
// (3.5)), so the refusal always encodes; text within its capacity is carried
// unchanged and unmarked. A text past History's record ceiling keeps only that
// much in the Manager's one record of the refusal.

#include "manager_link_refusal_internal.hpp"

#include <manyforge_link_schema/link_catalog.generated.hpp>

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>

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
                        "2026-12-08T00:00:00.000Z");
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
                                        "2026-12-08T00:00:00.000Z");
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

TEST(ManagerLinkRefusal, AnUncutRefusalNeedsNoRecord) {
  auto error = core::MakeError("authoring_not_ready");
  error.producer = "manager";
  core::SetExternalText(error, "not ready");
  ASSERT_NE(error.external_text, nullptr);
  EXPECT_FALSE(error.external_text->cut);
  EXPECT_TRUE(error.external_text->history_event_id.empty());
}

}  // namespace
}  // namespace manyforge::headless::detail
