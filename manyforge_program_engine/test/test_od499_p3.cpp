// OD-499 (60) P3: `missing_key` is carried per read row (catalog v4
// `blackboard.reads[*].missing_key`). A `wait` row's key may still be empty
// when the node is entered (logic.wait_for_value waits for it,
// node_catalog.yaml); a `failure` row's key must have a value
// (logic.check_value fails `node_input_unavailable`).

#include "value_test_support.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"
#include "manyforge_program_engine/catalog_rules.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <gtest/gtest.h>

#include <algorithm>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

AttemptInputRequest Request(const std::string &node_id, Object literals) {
  AttemptInputRequest request;
  request.kind = params::KindOf(node_id).value_or(link::NodeParameters::NONE);
  request.node_instance_id = "n1";
  if (const auto problem =
          params::FromCanonicalValue(request.kind, CanonicalValue(std::move(literals)), request.parameters))
    ADD_FAILURE() << node_id << " parameters refused at `" << problem->member << "`";
  return request;
}

Object Comparison() {
  return {{"key", Text("part_present")}, {"operator", Text("==")}, {"value", CanonicalValue(true)}};
}

TEST(Od499P3, TheCatalogCarriesMissingKeyPerReadRow) {
  const CatalogParameterRules &rules = CatalogParameterRules::Build();
  const auto key_index = [](const char *node_id) {
    return *ParameterIndex(*params::KindOf(node_id), "key");
  };
  const NodeKindRules *wait = rules.Kind(*params::KindOf("logic.wait_for_value"));
  ASSERT_NE(wait, nullptr);
  EXPECT_NE(std::find(wait->waiting_read_parameters.begin(), wait->waiting_read_parameters.end(),
                      key_index("logic.wait_for_value")),
            wait->waiting_read_parameters.end());
  const NodeKindRules *check = rules.Kind(*params::KindOf("logic.check_value"));
  ASSERT_NE(check, nullptr);
  EXPECT_TRUE(check->waiting_read_parameters.empty());
}

TEST(Od499P3, AWaitOnAStillEmptyKeyIsEnteredAndWaits) {
  auto store = OpenStore(Program({Key("part_present", "bool", KeyAccess::kReadWrite)}));
  const auto resolved = ResolveAttemptInputs(*store, CatalogParameterRules::Build(),
                                             Request("logic.wait_for_value", Comparison()));
  ASSERT_TRUE(std::holds_alternative<AttemptInputs>(resolved))
      << std::get<NodeFailure>(resolved).code() << ": " << std::get<NodeFailure>(resolved).message();
  // No value yet: the attempt carries none for the key (the wait watches it).
  EXPECT_FALSE(std::get<AttemptInputs>(resolved).blackboard.contains("key"));
}

TEST(Od499P3, AWaitOnAKeyWithAValueReadsIt) {
  auto store = OpenStore(Program({Key("part_present", "bool", KeyAccess::kReadWrite)}));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInput("part_present", CanonicalValue(false), OperatorOrigin())));
  const auto resolved = ResolveAttemptInputs(*store, CatalogParameterRules::Build(),
                                             Request("logic.wait_for_value", Comparison()));
  ASSERT_TRUE(std::holds_alternative<AttemptInputs>(resolved));
  EXPECT_EQ(std::get<AttemptInputs>(resolved).blackboard.at("key"), CanonicalValue(false));
}

TEST(Od499P3, ACheckOnAnEmptyKeyStillFailsAtEntry) {
  auto store = OpenStore(Program({Key("part_present", "bool", KeyAccess::kReadWrite)}));
  const auto resolved = ResolveAttemptInputs(*store, CatalogParameterRules::Build(),
                                             Request("logic.check_value", Comparison()));
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(resolved));
  EXPECT_EQ(std::get<NodeFailure>(resolved).code(), core::error_codes::kNodeInputUnavailable);
}

}  // namespace
}  // namespace manyforge::program_engine::test
