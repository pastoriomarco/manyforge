// OD-547: one route for every error. On every carrier an error's details are
// lean: a list over 4 entries or sized at run time keeps its first item plus
// `<name>_total` (common.fbs `lean_cut`), cut by the encoders and by the JSON
// reader (a whole record's list); the cause carries its reference, no
// details; and one LinkError's wire and canonical JSON bounds are constants
// that hold at the schema's maxima.

#include "json_view.hpp"
#include "manyforge_link_schema/error_details_encode.generated.hpp"
#include "manyforge_link_schema/link_catalog.generated.hpp"

#include <manyforge_content_identity/content_identity.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace jv = manyforge::link::json_view;
namespace link = manyforge::link;
namespace catalog = manyforge::link::catalog;
namespace ci = manyforge::content_identity;
using jv::CanonicalValue;
using Object = CanonicalValue::Object;
using link::Encoder;
using link::EncodeError;

const jv::Catalog &C() { return jv::Descriptors(); }

constexpr std::size_t kRuleHoldBytes = catalog::kErrorDetailsRuleHoldMaxWireBytes + Encoder::kFinishOverhead;

const link::ErrorDetailsRuleHold *RuleHoldOf(std::span<const std::uint8_t> bytes) {
  return flatbuffers::GetRoot<link::ErrorDetailsRuleHold>(bytes.data());
}

TEST(ErrorLean, TheEncoderKeepsTheFirstItemPlusTheTotal) {
  const std::array<std::string_view, 3> ids{"arm_left", "arm_right", "gripper"};
  link::ErrorDetailsRuleHoldIn in;
  in.component_ids = link::Seq<std::string_view>{ids.data(), ids.size()};
  Encoder e(kRuleHoldBytes, kRuleHoldBytes, true);
  e.Begin();
  const auto bytes = e.Finish(link::Encode(e, in), nullptr);
  ASSERT_EQ(e.error(), EncodeError::kNone);
  const auto *hold = RuleHoldOf(bytes);
  ASSERT_NE(hold->component_ids(), nullptr);
  ASSERT_EQ(hold->component_ids()->size(), 1U);
  EXPECT_EQ(hold->component_ids()->Get(0)->string_view(), "arm_left");
  ASSERT_TRUE(hold->component_ids_total().has_value());
  EXPECT_EQ(*hold->component_ids_total(), 3U);
  // A list left out has no total; an empty one counts 0.
  EXPECT_FALSE(hold->interlock_alarms_total().has_value());
}

TEST(ErrorLean, ACopyKeepsALeanSourcesTotal) {
  const std::array<std::string_view, 5> ids{"a", "b", "c", "d", "e"};
  link::ErrorDetailsRuleHoldIn in;
  in.component_ids = link::Seq<std::string_view>{ids.data(), ids.size()};
  Encoder first(kRuleHoldBytes, kRuleHoldBytes, true);
  first.Begin();
  const auto lean = first.Finish(link::Encode(first, in), nullptr);
  ASSERT_EQ(first.error(), EncodeError::kNone);
  Encoder second(kRuleHoldBytes, kRuleHoldBytes, true);
  second.Begin();
  const auto copied = second.Finish(link::Copy(second, *RuleHoldOf(lean)), nullptr);
  ASSERT_EQ(second.error(), EncodeError::kNone);
  const auto *hold = RuleHoldOf(copied);
  ASSERT_EQ(hold->component_ids()->size(), 1U);
  EXPECT_EQ(*hold->component_ids_total(), 5U);
}

TEST(ErrorLean, TheReaderCutsAWholeRecordsListAndKeepsAGivenTotal) {
  const int index = jv::TableIndex("ErrorDetailsRuleHold");
  CanonicalValue::Array whole;
  for (int i = 0; i < 300; ++i) whole.emplace_back("component_" + std::to_string(i));
  {
    flatbuffers::FlatBufferBuilder b;
    b.Finish(flatbuffers::Offset<void>(
        jv::FromJson(b, index, CanonicalValue(Object{{"component_ids", CanonicalValue(whole)}})).o));
    const auto *hold = flatbuffers::GetRoot<link::ErrorDetailsRuleHold>(b.GetBufferPointer());
    ASSERT_EQ(hold->component_ids()->size(), 1U);
    EXPECT_EQ(hold->component_ids()->Get(0)->string_view(), "component_0");
    EXPECT_EQ(*hold->component_ids_total(), 300U);
  }
  {
    flatbuffers::FlatBufferBuilder b;
    b.Finish(flatbuffers::Offset<void>(
        jv::FromJson(b, index, CanonicalValue(Object{{"component_ids", CanonicalValue(CanonicalValue::Array{
                                                                          CanonicalValue("component_0")})},
                                                     {"component_ids_total", CanonicalValue(7.0)}}))
            .o));
    const auto *hold = flatbuffers::GetRoot<link::ErrorDetailsRuleHold>(b.GetBufferPointer());
    ASSERT_EQ(hold->component_ids()->size(), 1U);
    EXPECT_EQ(*hold->component_ids_total(), 7U);
  }
}

// --- the bounds at the schema's maxima -----------------------------------------

/// A string of `bytes` bytes that canonical JSON writes at 6 bytes each.
CanonicalValue Escaped(const std::uint32_t bytes) { return CanonicalValue(std::string(bytes, '\x01')); }

std::size_t JsonBytes(const CanonicalValue &value) { return ci::canonical_json(value).size(); }

CanonicalValue MaxTable(int table);

/// One value of `f` (a vector's element when `element`) at its maxima.
CanonicalValue MaxValue(const jv::FieldDesc &f, const bool element) {
  using K = jv::FieldKind;
  const std::uint32_t bytes = element ? f.string_capacity : f.capacity;
  switch (f.kind) {
    case K::kBool: return CanonicalValue(true);
    case K::kI8: return CanonicalValue(-128.0);
    case K::kU8: return CanonicalValue(255.0);
    case K::kI16: return CanonicalValue(-32768.0);
    case K::kU16: return CanonicalValue(65535.0);
    case K::kI32: return CanonicalValue(-2147483648.0);
    case K::kU32: return CanonicalValue(4294967295.0);
    case K::kI64: return CanonicalValue(std::to_string(std::numeric_limits<std::int64_t>::lowest()));
    case K::kU64: return CanonicalValue(std::to_string(std::numeric_limits<std::uint64_t>::max()));
    case K::kF32: return CanonicalValue(-3.4028234663852886e+38);
    case K::kF64: return CanonicalValue(-1.7976931348623157e+308);
    case K::kString:
      EXPECT_NE(bytes, jv::kNoCapacity) << f.json << ": a string without a bound";
      return Escaped(bytes == jv::kNoCapacity ? 0U : bytes);
    case K::kEnum: {
      const auto &e = C().enums[f.ref];
      std::string longest;
      for (std::size_t i = 0; i < e.count; ++i)
        if (std::string_view(e.values[i].json).size() > longest.size()) longest = e.values[i].json;
      return CanonicalValue(longest);
    }
    case K::kTable: return MaxTable(f.ref);
    case K::kUnion: {
      // The largest arm: in a json_bare union a one-field arm as its field's
      // JSON alone, else the arm with its tag member naming it.
      const auto &u = C().enums[f.ref];
      CanonicalValue best;
      for (std::size_t i = 1; i < u.count; ++i) {
        const auto &t = C().tables[u.values[i].table];
        auto arm = (f.flags & jv::kBare) != 0U && t.count == 1U ? MaxValue(t.fields[0], false)
                                                                : MaxTable(u.values[i].table);
        if ((f.flags & jv::kBare) == 0U && arm.is_object() && f.tag[0] != '\0') {
          auto members = arm.as_object();
          members.emplace_back(f.tag, CanonicalValue(std::string(u.values[i].json)));
          arm = CanonicalValue(std::move(members));
        }
        if (best.is_null() || JsonBytes(arm) > JsonBytes(best)) best = std::move(arm);
      }
      return best;
    }
    default: ADD_FAILURE() << f.json << ": a member form an error does not use"; return CanonicalValue(nullptr);
  }
}

/// Every member present at its maxima (strings at their capacity, escaped;
/// lists at their capacity, a lean list's total too).
CanonicalValue MaxTable(const int table) {
  const auto &t = C().tables[table];
  // A json_bare table (a three-state box): its JSON is its one field's.
  if (t.bare) return MaxValue(t.fields[0], false);
  Object out;
  for (std::size_t i = 0; i < t.count; ++i) {
    const auto &f = t.fields[i];
    EXPECT_EQ(f.flags & (jv::kInline | jv::kMap | jv::kJsonText | jv::kOuterTag), 0U) << f.json;
    if ((f.flags & jv::kVector) != 0U) {
      EXPECT_NE(f.capacity, jv::kNoCapacity) << t.name << "." << f.json << ": a list without a bound";
      CanonicalValue::Array items;
      for (std::uint32_t n = 0; f.capacity != jv::kNoCapacity && n < f.capacity; ++n)
        items.push_back(MaxValue(f, true));
      out.emplace_back(f.json, CanonicalValue(std::move(items)));
      continue;
    }
    out.emplace_back(f.json, MaxValue(f, false));
  }
  return CanonicalValue(std::move(out));
}

/// The longest reason `code` allows (none when it allows none).
std::optional<std::string> LongestReason(std::string_view code) {
  const auto &reasons = C().enums[jv::EnumIndex("ErrorReason")];
  std::optional<std::string> longest;
  for (const auto &row : link::kErrorShapes) {
    if (row.code != code) continue;
    for (std::uint16_t i = 0; i < row.reason_count; ++i) {
      const auto value = static_cast<std::int64_t>(link::kErrorShapeReasons[row.first_reason + i]);
      for (std::size_t r = 0; r < reasons.count; ++r)
        if (reasons.values[r].value == value &&
            (!longest || std::string_view(reasons.values[r].json).size() > longest->size()))
          longest = std::string(reasons.values[r].json);
    }
  }
  return longest;
}

TEST(ErrorLean, OneErrorsBoundsAreConstantsThatHoldAtTheMaxima) {
  static_assert(!catalog::kLinkErrorMaxWireBytesUnbounded);
  static_assert(catalog::kLinkErrorMaxWireBytes > 0U && catalog::kLinkErrorMaxJsonBytes > 0U);
  // The decided size (OD-547): about 61 KB of canonical JSON, a constant.
  EXPECT_LE(catalog::kLinkErrorMaxJsonBytes, 64U * 1024U);
  const int error_table = jv::TableIndex("LinkError");
  const auto &details = C().enums[jv::EnumIndex("ErrorDetails")];
  const auto &error = C().tables[error_table];
  std::size_t largest_json = 0U;
  std::size_t largest_wire = 0U;
  for (std::size_t arm = 1; arm < details.count; ++arm) {
    const std::string json_codes = details.values[arm].json;
    const std::string code = json_codes.substr(0, json_codes.find(' '));
    Object members;
    for (std::size_t i = 0; i < error.count; ++i) {
      const auto &f = error.fields[i];
      const std::string_view name = f.json;
      if (name == "details") {
        members.emplace_back(f.json, MaxTable(details.values[arm].table));
      } else if (name == "code") {
        members.emplace_back(f.json, CanonicalValue(code));
      } else if (name == "reason") {
        if (const auto reason = LongestReason(code)) members.emplace_back(f.json, CanonicalValue(*reason));
      } else if (name == "cause") {
        auto cause = MaxTable(f.ref).as_object();
        for (auto &[key, value] : cause) {
          if (key == "code") value = CanonicalValue(code);
        }
        std::erase_if(cause, [](const auto &m) { return m.first == "reason"; });
        if (const auto reason = LongestReason(code)) cause.emplace_back("reason", CanonicalValue(*reason));
        members.emplace_back(f.json, CanonicalValue(std::move(cause)));
      } else {
        members.emplace_back(f.json, MaxValue(f, false));
      }
    }
    const CanonicalValue value(std::move(members));
    SCOPED_TRACE(code);
    flatbuffers::FlatBufferBuilder b;
    try {
      b.Finish(flatbuffers::Offset<void>(jv::FromJson(b, error_table, value).o));
    } catch (const std::exception &failure) {
      ADD_FAILURE() << failure.what();
      continue;
    }
    const auto *root = flatbuffers::GetRoot<link::LinkError>(b.GetBufferPointer());
    const auto json = jv::ToJson(reinterpret_cast<const flatbuffers::Table *>(root), error_table);
    const std::size_t json_bytes = JsonBytes(json);
    EXPECT_LE(json_bytes, catalog::kLinkErrorMaxJsonBytes);
    constexpr std::size_t kWire = catalog::kLinkErrorMaxWireBytes + Encoder::kFinishOverhead;
    Encoder e(kWire, kWire, true);
    e.Begin();
    const auto bytes = e.Finish(link::Copy(e, *root), nullptr);
    EXPECT_EQ(e.error(), EncodeError::kNone);
    EXPECT_LE(bytes.size(), kWire);
    largest_json = std::max(largest_json, json_bytes);
    largest_wire = std::max(largest_wire, bytes.size());
  }
  // The bound is the largest arm's, not a loose ceiling (strings counted at
  // their escaped worst case, so the instances reach most of it).
  EXPECT_GE(largest_json * 2U, catalog::kLinkErrorMaxJsonBytes);
  EXPECT_GE(largest_wire * 2U, catalog::kLinkErrorMaxWireBytes);
}

}  // namespace
