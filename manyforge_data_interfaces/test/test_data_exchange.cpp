// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#include <gtest/gtest.h>

#include <limits>
#include <manyforge_data_interfaces/ros.hpp>

namespace manyforge::data {
namespace {
Description Echo() {
  Description d;
  d.interface_version = schema::version;
  d.device = {"Example", "Echo", "1"};
  auto &op = d.operations.emplace_back();
  op.name = "echo";
  op.stop = Stop::cancellable;
  auto &field = op.outputs.emplace_back();
  field.key = "text";
  field.type = Type::string;
  field.max_length = 12;
  op.inputs = op.outputs;
  op.errors = {{"lost", {"no_reply", "connection_dropped"}, Outcome::effect_unknown, "medium", {}},
               {"cancel", {"stopped"}, Outcome::cancelled, "low", {}}};
  return d;
}

TEST(DataInterfaces, TypedValuesAndDescriptionRoundTripOverTheAdapterMessages) {
  const auto d = Echo();
  const auto published = FromRos(ToRos(d));
  ASSERT_TRUE(published);
  const std::array<std::string, 1> used{"echo"};
  EXPECT_TRUE(Covers(d, *published, used));
  const Result r{Outcome::completed,
                 {{"bool", true},
                  {"n", std::numeric_limits<std::int64_t>::min()},
                  {"f", 0.125},
                  {"s", std::string("abc")},
                  {"p", Pose{{1, 2, 3}, {0, 0, 0, 1}, "base"}}},
                 {}};
  EXPECT_EQ(FromRos(ToRos(r)), r);
  auto malformed = ToRos(r);
  malformed.outputs[0].type = 255;
  Result received;
  EXPECT_FALSE(FromRos(malformed, received));
  EXPECT_EQ(received.outputs.size(), 4U);
}

TEST(DataInterfaces, DescriptionRejectsDuplicateAndReservedNamesAndUnboundedStrings) {
  auto d = ToRos(Echo());
  auto &op = d.operations.front();
  auto &input = op.inputs.front();
  input.max_length = 0;
  EXPECT_FALSE(FromRos(d));
  input.values = {"ok", "no"};
  EXPECT_TRUE(FromRos(d));
  input.key = "phase";
  EXPECT_FALSE(FromRos(d));
  input.key = "name";
  op.inputs.push_back(input);
  EXPECT_FALSE(FromRos(d));
}

TEST(DataInterfaces, PublishedFieldsRejectNullableAndOnlyInputsUseSourcePathNames) {
  auto published = ToRos(Echo());
  auto &op = published.operations.front();
  op.errors.front().details.push_back(op.inputs.front());
  for (auto *field : {&op.inputs.front(), &op.outputs.front(), &op.errors.front().details.front()}) {
    field->presence = "nullable";
    EXPECT_FALSE(FromRos(published));
    field->presence = "omittable";
  }
  op.outputs.front().key = "Sensor.A[2]";
  op.errors.front().details.front().key = "raw.code";
  op.inputs.front().key = "sensor_a-2";
  const auto decoded = FromRos(published);
  ASSERT_TRUE(decoded);
  EXPECT_EQ(decoded->operations.front().inputs.front().presence, Presence::omittable);
  EXPECT_EQ(decoded->operations.front().outputs.front().key, "Sensor.A[2]");
  for (const char *key : {"", "Upper", "_field", "1st", "a.b", "a[0]", "a\n", "a b", "aé", "outcome"}) {
    op.inputs.front().key = key;
    EXPECT_FALSE(FromRos(published)) << key;
  }
}

TEST(DataInterfaces, LivePeerMustAcceptOmissionsAllowedByImportedInputs) {
  const auto required = Echo();
  auto omittable = required;
  omittable.operations.front().inputs.front().presence = Presence::omittable;
  const std::array<std::string, 1> used{"echo"};
  EXPECT_TRUE(Covers(required, omittable, used));
  EXPECT_FALSE(Covers(omittable, required, used));
  EXPECT_TRUE(Covers(omittable, omittable, used));
}

TEST(DataInterfaces, LivePeerMustAcceptImportedNumericInputRanges) {
  auto imported = Echo();
  auto &inputs = imported.operations.front().inputs;
  inputs.clear();
  inputs.resize(2);
  inputs[0].key = "count";
  inputs[0].type = Type::int64;
  inputs[0].min_int64 = 0;
  inputs[0].max_int64 = 10;
  inputs[1].key = "ratio";
  inputs[1].type = Type::float64;
  inputs[1].min_float64 = 0.0;
  inputs[1].max_float64 = 1.0;
  auto published = imported;
  auto &live_inputs = published.operations.front().inputs;
  const std::array<std::string, 1> used{"echo"};

  live_inputs[0].min_int64 = -1;
  live_inputs[0].max_int64.reset();
  EXPECT_TRUE(Covers(imported, published, used));
  EXPECT_FALSE(Covers(published, imported, used));
  live_inputs[0] = inputs[0];

  live_inputs[1].min_float64.reset();
  live_inputs[1].max_float64 = 1.5;
  EXPECT_TRUE(Covers(imported, published, used));
  EXPECT_FALSE(Covers(published, imported, used));
}

TEST(DataInterfaces, LivePeerMustAcceptImportedStringInputs) {
  auto imported = Echo();
  auto published = imported;
  auto &input = imported.operations.front().inputs.front();
  auto &live_input = published.operations.front().inputs.front();
  const std::array<std::string, 1> used{"echo"};

  live_input.max_length = 10;
  EXPECT_FALSE(Covers(imported, published, used));
  EXPECT_TRUE(Covers(published, imported, used));

  live_input.max_length = 12;
  live_input.values = {"red", "green", "blue"};
  EXPECT_FALSE(Covers(imported, published, used));
  input.values = {"red", "green"};
  EXPECT_TRUE(Covers(imported, published, used));
  EXPECT_FALSE(Covers(published, imported, used));

  live_input.values.clear();
  live_input.max_length = 5;
  EXPECT_TRUE(Covers(imported, published, used));
  live_input.max_length = 4;
  EXPECT_FALSE(Covers(imported, published, used));
}

TEST(DataInterfaces, CoverageOnlyChecksUsedOperationsAndDoesNotPinAdapterVersion) {
  const auto d = Echo();
  auto next = d;
  next.device.adapter_version = "2";
  next.operations.push_back(next.operations.front());
  next.operations.back().name = "other";
  auto &op = next.operations.front();
  op.outputs.front().values = {"a", "b"};
  op.errors.front().reasons = {"no_reply"};
  const std::array<std::string, 1> used{"echo"};
  EXPECT_TRUE(Covers(d, next, used));
  op.outputs.front().presence = Presence::omittable;
  EXPECT_FALSE(Covers(d, next, used));
  op.outputs.front().presence = Presence::required;
  op.outputs.front().values.clear();
  op.outputs.front().max_length = 13;
  EXPECT_FALSE(Covers(d, next, used));
  op.outputs.front().max_length = 12;
  op.stop = Stop::atomic;
  EXPECT_FALSE(Covers(d, next, used));
  op.stop = Stop::cancellable;
  op.errors.front().reasons = {"new_reason"};
  EXPECT_FALSE(Covers(d, next, used));
  op.errors.front().reasons = {"no_reply"};
  op.errors.front().outcome = Outcome::not_performed;
  EXPECT_FALSE(Covers(d, next, used));
}

TEST(DataInterfaces, PresenceBoundsAndStatusAreCheckedTogether) {
  auto op = Echo().operations.front();
  Result r{Outcome::completed, {{"text", std::string("KO")}}, {}};
  EXPECT_TRUE(CheckInputs(op, r.outputs));
  EXPECT_TRUE(CheckResult(op, r, false));
  EXPECT_FALSE(CheckResult(op, r, true));
  r.outputs.push_back(r.outputs.front());
  EXPECT_FALSE(CheckResult(op, r, false));
  r.outputs.clear();
  EXPECT_FALSE(CheckResult(op, r, false));
  op.outputs.front().presence = Presence::omittable;
  EXPECT_TRUE(CheckResult(op, r, false));
  r.error = {"cancel", "stopped", {}, ""};
  EXPECT_FALSE(CheckResult(op, r, false));
  r.outcome = Outcome::cancelled;
  EXPECT_FALSE(CheckResult(op, r, false));
  EXPECT_TRUE(CheckResult(op, r, true));
  op.stop = Stop::atomic;
  EXPECT_FALSE(CheckResult(op, r, true));
  r = {Outcome::effect_unknown, {}, {"lost", "no_reply", {}, "device closed"}};
  EXPECT_TRUE(CheckResult(op, r, false));
  r.error.reason = "undeclared";
  EXPECT_FALSE(CheckResult(op, r, false));
}

TEST(DataInterfaces, IntegerBoundsRemainExactAndStringLengthCountsCharacters) {
  Field f;
  f.type = Type::int64;
  f.min_int64 = INT64_MAX;
  EXPECT_TRUE(CheckValue(f, INT64_MAX));
  EXPECT_FALSE(CheckValue(f, INT64_MAX - 1));
  f.type = Type::string;
  f.max_length = 1;
  EXPECT_TRUE(CheckValue(f, std::string("é")));
  EXPECT_FALSE(CheckValue(f, std::string("éa")));
}
TEST(DataInterfaces, OnlyBoundOmittableInputsAppearAndEveryPresentInputAppearsOnce) {
  auto op = Echo().operations.front();
  auto optional = op.inputs.front();
  optional.presence = Presence::omittable;
  optional.key = "suffix";
  op.inputs.push_back(optional);
  optional.key = "prefix";
  op.inputs.push_back(optional);
  const DataValue text{"text", std::string("ok")};
  const DataValue suffix{"suffix", std::string("")};
  const DataValue unknown{"other", std::string("x")};
  EXPECT_TRUE(CheckInputs(op, std::array{text}));
  EXPECT_TRUE(CheckInputs(op, std::array{suffix, text}));
  EXPECT_FALSE(CheckInputs(op, std::array{suffix}));
  EXPECT_FALSE(CheckInputs(op, std::array{text, text}));
  EXPECT_FALSE(CheckInputs(op, std::array{text, suffix, suffix}));
  EXPECT_FALSE(CheckInputs(op, std::array{text, unknown}));
  op.inputs.front().presence = Presence::omittable;
  EXPECT_TRUE(CheckInputs(op, {}));
}

TEST(DataInterfaces, UnorderedPeerValuesStillRequireEveryDeclaredInputExactlyOnce) {
  auto operation = Echo().operations.front();
  operation.inputs.push_back(operation.inputs.front());
  operation.inputs.back().key = "second";
  std::vector<DataValue> rows{{"second", std::string("b")}, {"text", std::string("a")}};
  EXPECT_TRUE(CheckInputs(operation, rows));
  rows[1].key = "second";
  EXPECT_FALSE(CheckInputs(operation, rows));
  rows[1].key = "unknown";
  EXPECT_FALSE(CheckInputs(operation, rows));
  rows.resize(1);
  EXPECT_FALSE(CheckInputs(operation, rows));
  operation.inputs.front().presence = Presence::omittable;
  EXPECT_TRUE(CheckInputs(operation, rows));
}
}  // namespace
}  // namespace manyforge::data
