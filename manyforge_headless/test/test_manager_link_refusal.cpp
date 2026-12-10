// The Manager's typed refusal on L2 (manager_link_refusal_internal.hpp):
// external text is cut where it enters to its schema capacity and marked
// `truncated` (OD-499 (50), OD-498 (e)), so the refusal always encodes;
// text within its capacity is carried unchanged and unmarked.

#include "manager_link_refusal_internal.hpp"

#include <gtest/gtest.h>

#include <manyforge_private_stream/engine_link.hpp>

#include <map>
#include <string>

namespace manyforge::headless::detail {
namespace {

namespace engine_link = manyforge::engine_link;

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
  std::string message;
  for (int i = 0; i < 1500; ++i) message += "\xC3\xA9";  // 3000 B of two-byte characters
  std::map<std::string, std::string> details;
  for (int i = 0; i < 70; ++i)
    details.emplace("key_" + std::to_string(100 + i) + std::string(150U, 'k'),
                    std::string(300U, 'v'));
  const LinkRefusal refusal("scene_commit_failed", message, details, "manager");
  ASSERT_TRUE(refusal.in.truncated.has_value());
  EXPECT_TRUE(*refusal.in.truncated);
  EXPECT_LE(refusal.in.message.size(), LinkRefusal::kMessageBytes);
  EXPECT_GE(refusal.in.message.size(), LinkRefusal::kMessageBytes - 1U);
  EXPECT_TRUE(WholeCharacters(refusal.in.message));
  ASSERT_EQ(refusal.members.size(), LinkRefusal::kMaximumRefusalDetails);
  for (const auto &member : refusal.members) {
    EXPECT_LE(member.key.size(), LinkRefusal::kIdentityBytes);
    EXPECT_LE(member.value.size(), LinkRefusal::kTextBytes);
  }
  EXPECT_TRUE(engine_link::EncodeRefusal(engine_link::Link::kL2, 7U, refusal.in).has_value());
}

TEST(ManagerLinkRefusal, TextWithinItsCapacityIsCarriedUnchangedAndUnmarked) {
  const std::map<std::string, std::string> details{{"admission_generation", "12"},
                                                   {"reason", "stale"}};
  const LinkRefusal refusal("authoring_not_ready", "not ready", details, "manager");
  EXPECT_FALSE(refusal.in.truncated.has_value());
  EXPECT_EQ(refusal.in.message, "not ready");
  EXPECT_EQ(refusal.generation.value, "12");
  ASSERT_EQ(refusal.members.size(), 1U);
  EXPECT_EQ(refusal.members.front().key, "reason");
  EXPECT_EQ(refusal.members.front().value, "stale");
  EXPECT_TRUE(engine_link::EncodeRefusal(engine_link::Link::kL2, 7U, refusal.in).has_value());
}

// OD-501 (3), OD-491: a cut refusal's whole text is kept inline in the
// Manager's one History record of it; the wire copy stays cut and marked
// and carries that record's id.
TEST(ManagerLinkRefusal, ACutRefusalKeepsItsWholeTextInOneRecordWhoseIdTheCopyCarries) {
  std::string message;
  for (int i = 0; i < 1500; ++i) message += "\xC3\xA9";  // 3000 B, over the 1 KiB capacity
  const std::map<std::string, std::string> details{{"library", std::string(600U, 'v')},
                                                   {"reason", "stale"}};
  LinkRefusal refusal("manager_command_rejected", message, details, "component_manager");
  ASSERT_TRUE(refusal.cut_);
  const auto record =
      LinkRefusalRecord("manyforge.manager", "manager_command_rejected", message, details, "component_manager",
                        {7U, "scene", "scene_owner_read"}, 42, "2026-12-08T00:00:00.000Z");
  EXPECT_EQ(record.component, "manyforge.manager");
  EXPECT_EQ(record.event_type, "engine_request_refused");
  EXPECT_EQ(record.severity, "ERROR");
  const auto &payload = record.payload;
  EXPECT_EQ(payload.find_object_member("message")->as_string(), message);
  EXPECT_EQ(payload.find_object_member("details")->find_object_member("library")->as_string(),
            std::string(600U, 'v'));
  EXPECT_EQ(payload.find_object_member("code")->as_string(), "manager_command_rejected");
  EXPECT_EQ(payload.find_object_member("producer")->as_string(), "component_manager");
  EXPECT_EQ(payload.find_object_member("element")->as_string(), "scene");
  EXPECT_EQ(payload.find_object_member("command")->as_string(), "scene_owner_read");
  EXPECT_EQ(payload.find_object_member("request_id")->as_number(), 7.0);
  EXPECT_EQ(payload.find_object_member("truncated"), nullptr);

  refusal.KeptIn(record.event_id);
  ASSERT_TRUE(refusal.in.history_event_id.has_value());
  EXPECT_EQ(*refusal.in.history_event_id, record.event_id);
  EXPECT_LE(refusal.in.message.size(), LinkRefusal::kMessageBytes);
  ASSERT_TRUE(refusal.in.truncated.has_value());
  EXPECT_TRUE(*refusal.in.truncated);
  EXPECT_TRUE(engine_link::EncodeRefusal(engine_link::Link::kL2, 7U, refusal.in).has_value());
}

// A text past History's record ceiling is kept up to it (the process
// ceiling, kMaximumHistorianPayloadBytes), cut at a character boundary and
// the record marked.
TEST(ManagerLinkRefusal, TheRecordKeepsTheTextUpToHistorysRecordCeiling) {
  std::string message;
  for (std::size_t i = 0U; i < kMaximumHistorianPayloadBytes / 2U; ++i) message += "\xC3\xA9";
  const auto record = LinkRefusalRecord("manyforge.manager", "manager_command_rejected", message, {},
                                        "component_manager",
                                        {1U, "manager", "run_start_read"}, 1,
                                        "2026-12-08T00:00:00.000Z");
  EXPECT_LE(record.payload_json.size(), kMaximumHistorianPayloadBytes);
  const auto &kept = record.payload.find_object_member("message")->as_string();
  EXPECT_GE(kept.size(), kMaximumHistorianPayloadBytes - 512U);
  EXPECT_EQ(message.compare(0U, kept.size(), kept), 0);
  EXPECT_TRUE(WholeCharacters(kept));
  ASSERT_NE(record.payload.find_object_member("truncated"), nullptr);
  EXPECT_TRUE(record.payload.find_object_member("truncated")->as_bool());
}

TEST(ManagerLinkRefusal, AnUncutRefusalNamesNoRecord) {
  const LinkRefusal refusal("authoring_not_ready", "not ready", {}, "manager");
  EXPECT_FALSE(refusal.cut_);
  EXPECT_FALSE(refusal.in.history_event_id.has_value());
}

}  // namespace
}  // namespace manyforge::headless::detail
