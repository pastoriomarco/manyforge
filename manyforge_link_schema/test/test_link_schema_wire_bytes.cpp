// The catalog's wire-bytes constants (OD-470 (bn) 140, C7) against an encoded
// minimal instance of every table, and of every vector with one minimal
// element: an encoder sized from the constants (plus kFinishOverhead) encodes
// it without refusal, and the message is no larger than that bound.

#include "manyforge_link_schema/link_catalog.generated.hpp"
#include "manyforge_link_schema/link_minimal.generated.hpp"
#include "manyforge_link_schema/p2_encode.generated.hpp"

#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace {

using manyforge::link::Encoder;
using manyforge::link::EncodeError;

TEST(LinkSchemaWireBytes, AnEncoderSizedFromTheConstantsEncodesEveryMinimalInstance) {
  for (const auto &row : manyforge::link::minimal::Rows()) {
    const std::size_t bound = row.bound + Encoder::kFinishOverhead;
    Encoder e(bound, bound, true);
    e.Begin();
    const auto root = row.encode(e);
    const auto bytes = e.Finish(root, nullptr);
    EXPECT_EQ(e.error(), EncodeError::kNone) << row.name;
    EXPECT_FALSE(bytes.empty()) << row.name;
    EXPECT_LE(bytes.size(), bound) << row.name;
  }
}

// OD-511: a text list's texts are at most text_bytes together
// (program_values.cpp:158-165; common.fbs `texts_together`), so its maximum
// counts that text once, not once per item; and an encoder of that size
// encodes the largest such list.
TEST(LinkSchemaWireBytes, ATextListsTextsCountOnceInItsMaximum) {
  manyforge::link::catalog::RuntimeCapacities c;
  c.program_value_list_items = 64U;
  c.program_value_text_bytes = 4096U;
  const std::size_t bound = manyforge::link::catalog::P2StagedTextListMaxWireBytes(c);
  EXPECT_EQ(bound, 54U + 12U * 64U + 4096U);
  EXPECT_LT(bound, 64U * 4096U);
  // 64 texts of 64 bytes: text_bytes in all.
  const std::vector<std::string> texts(64U, std::string(64U, 't'));
  std::vector<std::string_view> views(texts.begin(), texts.end());
  manyforge::link::P2StagedTextListIn in;
  in.value = {views.data(), views.size()};
  Encoder e(bound + Encoder::kFinishOverhead, 256U, true);
  e.Begin();
  const auto bytes = e.Finish(manyforge::link::Encode(e, in), nullptr);
  EXPECT_EQ(e.error(), EncodeError::kNone);
  EXPECT_LE(bytes.size(), bound + Encoder::kFinishOverhead);
}

}  // namespace
