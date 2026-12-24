// The one cut-to-ceiling helper (OD-515 C14, OD-516 (3.5)): kept up to its
// ceiling at a UTF-8 boundary, and the cut always marked.
#include "fixture_json.hpp"
#include "manyforge_link_schema/external_text.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>

namespace {

using manyforge::link::CutToCeiling;

std::string Unhex(const std::string &hex) {
  std::string out;
  out.reserve(hex.size() / 2U);
  for (std::size_t i = 0U; i < hex.size(); i += 2U) {
    out.push_back(static_cast<char>(std::stoi(hex.substr(i, 2U), nullptr, 16)));
  }
  return out;
}

std::string Hex(const std::string_view bytes) {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2U);
  for (const unsigned char ch : bytes) {
    out.push_back(kDigits[ch >> 4U]);
    out.push_back(kDigits[ch & 0x0FU]);
  }
  return out;
}

TEST(ExternalText, ATextWithinItsCeilingIsKeptWholeAndNotMarked) {
  const auto kept = CutToCeiling("abc", 3U);
  EXPECT_EQ(kept.text, "abc");
  EXPECT_FALSE(kept.cut);
  const auto empty = CutToCeiling("", 0U);
  EXPECT_EQ(empty.text, "");
  EXPECT_FALSE(empty.cut);
}

TEST(ExternalText, ATextOverItsCeilingIsCutAtAnAsciiBoundaryAndMarked) {
  const auto kept = CutToCeiling("abcdef", 4U);
  EXPECT_EQ(kept.text, "abcd");
  EXPECT_TRUE(kept.cut);
}

TEST(ExternalText, ACutNeverSplitsAMultiByteSequence) {
  const std::string two = "a\xC3\xA9";            // a, e-acute (2 bytes)
  EXPECT_EQ(CutToCeiling(two, 2U).text, "a");
  const std::string three = "a\xE2\x82\xAC";      // a, euro sign (3 bytes)
  EXPECT_EQ(CutToCeiling(three, 2U).text, "a");
  EXPECT_EQ(CutToCeiling(three, 3U).text, "a");
  const std::string four = "a\xF0\x9F\x98\x80";   // a, emoji (4 bytes)
  for (std::size_t ceiling = 1U; ceiling < four.size(); ++ceiling) {
    const auto kept = CutToCeiling(four, ceiling);
    EXPECT_EQ(kept.text, "a") << ceiling;
    EXPECT_TRUE(kept.cut) << ceiling;
  }
  EXPECT_FALSE(CutToCeiling(four, four.size()).cut);
}

TEST(ExternalText, TheCeilingsAreTheSchemaCapacities) {
  EXPECT_EQ(manyforge::link::kExternalTextBytes, 1024U);
  EXPECT_EQ(manyforge::link::kControllerTextBytes, 256U);
}

TEST(ExternalText, SharedCutVectorsMatchByteForByte) {
  const auto doc = manyforge::link::test::ReadFixture(
      std::filesystem::path(MANYFORGE_LINK_SCHEMA_DIR).parent_path() / "test" / "external_text_cut.vectors.json");
  const auto &vectors = doc.find_object_member("vectors")->as_array();
  ASSERT_FALSE(vectors.empty());
  for (const auto &row : vectors) {
    const auto &name = row.find_object_member("name")->as_string();
    const auto input = Unhex(row.find_object_member("input_hex")->as_string());
    const auto ceiling = static_cast<std::size_t>(row.find_object_member("ceiling")->as_number());
    const auto &expected_hex = row.find_object_member("expected_hex")->as_string();
    const bool expected_cut = row.find_object_member("expected_cut")->as_bool();
    const auto kept = CutToCeiling(input, ceiling);
    EXPECT_EQ(Hex(kept.text), expected_hex) << name;
    EXPECT_EQ(kept.cut, expected_cut) << name;
  }
}

}  // namespace
