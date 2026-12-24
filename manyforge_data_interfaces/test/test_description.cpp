// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#include <gtest/gtest.h>

#include <manyforge_data_interfaces/description.hpp>

namespace manyforge::data {
namespace {
using content_identity::parse_canonical_json;

TEST(DataDescription, ImportedInputsAreSourceSegmentsAndNullableIsNotRepresentable) {
  const auto decode = [](const std::string &key, const std::string &presence) {
    return DecodeDescription(parse_canonical_json(
        R"({"device":{"adapter_version":"1","model":"test","vendor":"Example"},"interface":"manyforge.data_exchange.v1",)"
        R"("operations":[{"errors":[],"inputs":[{"key":")" + key + R"(","presence":")" + presence +
        R"(","type":"bool"}],"name":"read","outputs":[{"key":"Probe.1","type":"bool"}],"stop":"atomic"}]})"));
  };
  EXPECT_TRUE(decode("a", "required"));
  EXPECT_TRUE(decode("a-b_0", "omittable"));
  EXPECT_FALSE(decode("a", "nullable"));
  EXPECT_FALSE(decode("Probe.1", "required"));
  EXPECT_FALSE(decode("a[0]", "required"));
  EXPECT_FALSE(decode("phase", "required"));
}

TEST(DataDescription, HistoryBoundIncludesBothArraysAndTheLargestErrorDetails) {
  Operation op;
  EXPECT_EQ(MaxNamedValuesBytes(op), 4U);
  auto &value = op.outputs.emplace_back();
  value.key = "text";
  value.type = Type::string;
  value.max_length = 2;
  op.errors.emplace_back();
  auto &detail = op.errors.emplace_back().details.emplace_back();
  detail.key = "state";
  detail.type = Type::string;
  detail.values = {"ok", "lengthy"};
  const std::string outputs = R"([{"name":"text","value":"\u0001\u0001"}])";
  const std::string details = R"([{"name":"state","value":"lengthy"}])";
  EXPECT_EQ(MaxNamedValuesBytes(op), outputs.size() + details.size());
}

TEST(DataDescription, MockScriptsAreCompiledAgainstTheImportedFieldsInOrder) {
  const auto d = DecodeDescription(parse_canonical_json(
      R"({"device":{"adapter_version":"1","model":"test","vendor":"Example"},"interface":"manyforge.data_exchange.v1",)"
      R"("operations":[{"errors":[],"inputs":[],"name":"measure","outputs":[{"key":"reading","max":10,"min":1,)"
      R"("presence":"omittable","type":"int64"}],"stop":"atomic"}]})"));
  ASSERT_TRUE(d);
  auto script = DecodeStandIn(
      *d,
      parse_canonical_json(
          R"({"measure":[{"outcome":"completed","outputs":{"reading":10}},{"outcome":"completed","outputs":{}}]})"));
  ASSERT_TRUE(script);
  EXPECT_EQ(std::get<std::int64_t>(script->Next(0).outputs.at(0).value), 10);
  EXPECT_TRUE(script->Next(0).outputs.empty());
  EXPECT_EQ(script->Next(0).outputs.size(), 1U);
  for (const auto *json : {R"({"measure":[]})", R"({"measure":[{"outcome":"completed","outputs":{"reading":11}}]})",
                           R"({"measure":[{"outcome":"completed","outputs":{"other":5}}]})",
                           R"({"measure":[{"outcome":"completed","outputs":{"reading":null}}]})"})
    EXPECT_FALSE(DecodeStandIn(*d, parse_canonical_json(json)));
}
TEST(DataDescription, CanonicalValuesRetainSignedIntegerPrecisionAndFrameReferences) {
  Field f;
  f.type = Type::int64;
  for (const auto n : {INT64_MIN, INT64_MAX}) {
    const auto decoded = DecodeValue(f, EncodeValue(n));
    ASSERT_TRUE(decoded);
    EXPECT_EQ(std::get<std::int64_t>(*decoded), n);
  }
  f.type = Type::stored_pose;
  const auto pose =
      parse_canonical_json(R"({"frame_ref":{"frame":{"component_id":"robot","frame_id":"tool"},"kind":"target_frame"},)"
                           R"("orientation":{"xyzw":[0,0,0,1]},"position_m":[1,2,3]})");
  auto value = DecodeValue(f, pose);
  ASSERT_TRUE(value);
  EXPECT_EQ(EncodeValue(*value), pose);
}
}  // namespace
}  // namespace manyforge::data
