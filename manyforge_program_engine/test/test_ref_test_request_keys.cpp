// S2.8: reference tests of manyforge_behavior/tests/test_request_keys.py,
// ported onto the engine's request keys (request_keys.hpp). The engine keeps
// only the wire form (32 lowercase hex characters); the reference's byte
// accessors are re-read from that form here.

#include "manyforge_program_engine/request_keys.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <utility>

namespace manyforge::program_engine {
namespace {

[[nodiscard]] unsigned Byte(const std::string &key, const std::size_t index) {
  return static_cast<unsigned>(std::stoul(key.substr(2U * index, 2U), nullptr, 16));
}
[[nodiscard]] unsigned ClassOf(const std::string &key) { return Byte(key, 0U) >> 6U; }
[[nodiscard]] unsigned PartOf(const std::string &key) { return Byte(key, 0U) & 0x3FU; }
[[nodiscard]] std::uint64_t OriginOf(const std::string &key) {
  std::uint64_t origin = 0U;
  for (std::size_t i = 1U; i < 8U; ++i)
    origin = (origin << 8U) | Byte(key, i);
  return origin;
}
[[nodiscard]] std::uint64_t SequenceOf(const std::string &key) {
  std::uint64_t sequence = 0U;
  for (std::size_t i = 8U; i < 16U; ++i)
    sequence = (sequence << 8U) | Byte(key, i);
  return sequence;
}

constexpr auto kProgramNode = static_cast<std::uint16_t>(KeyPhase::kProgramNode);

// KEEP-AS-REFERENCE test_request_keys.py::test_layout_is_class_part_origin_sequence_big_endian
TEST(RequestKeysReference, LayoutIsClassPartOriginSequenceBigEndian) {
  const auto key = FormatRequestKey(KeyClass::kHttpClient, 0x01020304050607ULL, 0x08090A0B0C0D0E0FULL, 5U);
  ASSERT_TRUE(key.has_value());
  EXPECT_EQ(*key, "c5010203040506070809" "0a0b0c0d0e0f");
  EXPECT_EQ(ClassOf(*key), static_cast<unsigned>(KeyClass::kHttpClient));
  EXPECT_EQ(PartOf(*key), 5U);
  EXPECT_EQ(OriginOf(*key), 0x01020304050607ULL);
  EXPECT_EQ(SequenceOf(*key), 0x08090A0B0C0D0E0FULL);
}

// KEEP-AS-REFERENCE test_request_keys.py::test_program_key_rederivation_gives_the_same_key
TEST(RequestKeysReference, ProgramKeyRederivationGivesTheSameKey) {
  const auto first = ProgramKey(3U, 7U, kProgramNode);
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first, ProgramKey(3U, 7U, kProgramNode));
  EXPECT_EQ(ClassOf(*first), static_cast<unsigned>(KeyClass::kProgram));
  EXPECT_EQ(OriginOf(*first), 3U);
  EXPECT_EQ(SequenceOf(*first), 7U * 65536U + kProgramNode);
  EXPECT_NE(ProgramKey(3U, 7U, static_cast<std::uint16_t>(KeyPhase::kProgramClose)), first);
  EXPECT_NE(ProgramKey(3U, 8U, kProgramNode), first);
  EXPECT_NE(ProgramKey(4U, 7U, kProgramNode), first);
}

// KEEP-AS-REFERENCE test_request_keys.py::test_follow_up_parts_keep_the_starting_key
// (Part.OPERATION_STOP is 8, Part.REQUEST 0.)
TEST(RequestKeysReference, FollowUpPartsKeepTheStartingKey) {
  const std::string start = ProgramKey(2U, 1U, kProgramNode).value();
  const auto stop = WithKeyPart(start, 8U);
  ASSERT_TRUE(stop.has_value());
  EXPECT_EQ(PartOf(*stop), 8U);
  EXPECT_EQ(stop->substr(2U), start.substr(2U));
  EXPECT_EQ(ClassOf(*stop), static_cast<unsigned>(KeyClass::kProgram));
  EXPECT_EQ(WithKeyPart(*stop, 0U), start);
}

// KEEP-AS-REFERENCE test_request_keys.py::test_internal_minter_counts_from_one_per_start
TEST(RequestKeysReference, InternalMinterCountsFromOnePerStart) {
  RunnerKeyMinter minter;
  const std::string first = minter.Next();
  const std::string second = minter.Next();
  EXPECT_EQ(ClassOf(first), static_cast<unsigned>(KeyClass::kInternal));
  EXPECT_EQ(OriginOf(first), static_cast<std::uint64_t>(KeyMinter::kRunner));
  EXPECT_EQ(SequenceOf(first), 1U);
  EXPECT_EQ(SequenceOf(second), 2U);
  RunnerKeyMinter next_start;  // a new application start counts from one again
  EXPECT_EQ(next_start.Next(), first);
}

// KEEP-AS-REFERENCE test_request_keys.py::test_wire_form_is_32_lowercase_hex
// The engine never parses a key back; WithKeyPart is its one reader of the
// wire form and refuses what is not 32 lowercase hex characters.
TEST(RequestKeysReference, WireFormIs32LowercaseHex) {
  const std::string text = ProgramKey(9U, 2U, static_cast<std::uint16_t>(KeyPhase::kMove)).value();
  EXPECT_EQ(text.size(), 32U);
  for (const char c : text)
    EXPECT_TRUE((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) << text;
  EXPECT_EQ(WithKeyPart(text, 0U), text);
  for (const std::string &invalid :
       {text.substr(0U, 31U) + "A", text.substr(0U, 31U), text + "0", std::string(32U, 'g')})
    EXPECT_FALSE(WithKeyPart(invalid, 0U).has_value()) << invalid;
}

// KEEP-AS-REFERENCE test_request_keys.py::test_out_of_range_fields_are_refused
TEST(RequestKeysReference, OutOfRangeFieldsAreRefused) {
  const std::pair<std::uint64_t, std::uint64_t> runs_attempts[] = {
      {0U, 1U}, {1U, 0U}, {1U, std::uint64_t{1} << 48U}, {std::uint64_t{1} << 56U, 1U}};
  for (const auto &[run, attempt] : runs_attempts)
    EXPECT_FALSE(ProgramKey(run, attempt, kProgramNode, 0U).has_value()) << run << " " << attempt;
  EXPECT_FALSE(ProgramKey(1U, 1U, kProgramNode, 64U).has_value());
}

// KEEP-AS-REFERENCE test_request_keys.py::test_nested_reset_part_is_three_and_its_effects_take_reset_parts
// (Part.NESTED_RESET 3, RESET_FORCED_END 1, RESET_CLAIM 2.)
TEST(RequestKeysReference, NestedResetPartIsThreeAndItsEffectsTakeResetParts) {
  const std::string action = "c0" + std::string(30U, '1');
  const std::string nested = WithKeyPart(action, 3U).value();
  EXPECT_EQ(PartOf(nested), 3U);
  EXPECT_EQ(WithKeyPart(nested, 1U), WithKeyPart(action, 1U));
  EXPECT_EQ(WithKeyPart(nested, 2U), WithKeyPart(action, 2U));
}

// KEEP-AS-REFERENCE test_request_keys.py::test_model_attempt_keys_are_class_2_per_ordinal_and_rederive
// The engine has no model-attempt phase helper (MODEL_ATTEMPT_BASE 256 plus
// the ordinal); the key of such a phase is still a class 2 Program key that
// rederives and differs per ordinal. The ordinal bounds (0 and 256 refused)
// have no engine function and are not asserted.
TEST(RequestKeysReference, ModelAttemptKeysAreClass2PerOrdinalAndRederive) {
  constexpr std::uint16_t kModelAttemptBase = 256U;
  const auto first = ProgramKey(3U, 7U, kModelAttemptBase + 1U);
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(ClassOf(*first), static_cast<unsigned>(KeyClass::kProgram));
  EXPECT_EQ(SequenceOf(*first), 7U * 65536U + kModelAttemptBase + 1U);
  EXPECT_EQ(first, ProgramKey(3U, 7U, kModelAttemptBase + 1U));
  EXPECT_NE(first, ProgramKey(3U, 7U, kModelAttemptBase + 2U));
}

}  // namespace
}  // namespace manyforge::program_engine
