// S2.3: the catalog's parameter rules (catalog_schema.py `validate_value`;
// the key-typed values of orchestration_values.py), from catalog v4 (S2.7).

#include "node_action_test_support.hpp"

#include "manyforge_program_engine/catalog_rules.hpp"

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

[[nodiscard]] CanonicalValue Catalog() {
  const CanonicalValue wait_parameters = Arr({
      Obj({{"id", Text("key")}, {"required", Flag(true)}, {"schema", Obj({{"type", Text("string")}})}}),
      Obj({{"id", Text("operator")},
           {"required", Flag(false)},
           {"default", Text("==")},
           {"schema", Obj({{"type", Text("enum")}, {"values", Arr({Text("=="), Text("!=")})}})}}),
      Obj({{"id", Text("value")},
           {"required", Flag(true)},
           {"schema", Obj({{"type", Text("key_value")},
                           {"value_type_from_key", Text("key")},
                           {"value_types", Arr({Text("bool"), Text("int64")})}})}}),
      Obj({{"id", Text("timeout_s")},
           {"required", Flag(false)},
           {"schema", Obj({{"type", Text("float")},
                           {"constraints", Obj({{"min_inclusive", Num(0.01)}, {"max_inclusive", Num(3600.0)}})}})}}),
      Obj({{"id", Text("offset")}, {"required", Flag(false)}, {"schema_ref", Text("#/schema_types/offset")}}),
  });
  return Obj({{"api_version", Text("manyforge.node_catalog.v4")},
              {"schema_types",
               Obj({{"offset", Obj({{"type", Text("object")},
                                    {"required", Arr({Text("position_m")})},
                                    {"properties", Obj({{"position_m", Obj({{"type", Text("array")},
                                                                             {"length", Num(3.0)},
                                                                             {"items", Obj({{"type", Text("float")}})}})}})}})}})},
              {"entries", Arr({Obj({{"id", Text("logic.wait_for_value")},
                                    {"parameters", wait_parameters},
                                    {"execution", Obj({{"awaits_result", Flag(true)}, {"cancellable", Flag(true)},
                                                       {"owner_api", Text("orchestration.blackboard")},
                                                       {"timing", Obj({{"accepted", Arr({Text("stop_here"), Text("confirm_at_blend")})},
                                                                       {"default", Text("stop_here")}})}})}})})}});
}

[[nodiscard]] std::shared_ptr<const CatalogParameterRules> Rules() {
  auto read = CatalogParameterRules::FromCatalog(Catalog());
  EXPECT_TRUE(std::holds_alternative<std::shared_ptr<const CatalogParameterRules>>(read));
  return std::get<std::shared_ptr<const CatalogParameterRules>>(read);
}

TEST(CatalogRules, ParametersCarryTheirRequiredFlagsAndDefaults) {
  const auto rules = Rules();
  const auto *parameters = rules->Parameters("logic.wait_for_value");
  ASSERT_NE(parameters, nullptr);
  ASSERT_EQ(parameters->size(), 5U);
  EXPECT_TRUE((*parameters)[0].required);
  EXPECT_EQ((*parameters)[1].default_value, Text("=="));
  EXPECT_EQ(rules->Parameters("unknown.kind"), nullptr);
  const auto *execution = rules->Execution("logic.wait_for_value");
  EXPECT_TRUE(execution->awaits_result);
  EXPECT_EQ(execution->accepted_timings, (std::vector<std::string>{"stop_here", "confirm_at_blend"}));
  EXPECT_EQ(execution->default_timing, std::optional<std::string>("stop_here"));
  EXPECT_TRUE(execution->later_motions_depend.empty());
}

TEST(CatalogRules, OnlyCatalogV4IsRead) {
  // A v3 catalog, and a v4 entry with v3's `execution.blocking`, are refused.
  auto v3 = Catalog().as_object();
  for (auto &[name, value] : v3)
    if (name == "api_version")
      value = Text("manyforge.node_catalog.v3");
  EXPECT_TRUE(std::holds_alternative<TypedError>(CatalogParameterRules::FromCatalog(CanonicalValue(v3))));
  const CanonicalValue blocking = Obj(
      {{"api_version", Text("manyforge.node_catalog.v4")},
       {"entries", Arr({Obj({{"id", Text("io.set_output")},
                             {"parameters", Arr({})},
                             {"execution", Obj({{"blocking", Flag(true)}, {"cancellable", Flag(true)},
                                                {"owner_api", Text("kernel.command_target")}})}})})}});
  EXPECT_TRUE(std::holds_alternative<TypedError>(CatalogParameterRules::FromCatalog(blocking)));
}

TEST(CatalogRules, AValueOutsideItsSchemaNamesItsPath) {
  const auto rules = Rules();
  auto store = OpenStore(Program({Key("count", "int64", KeyAccess::kReadWrite, Int(0))}));
  const auto problem = rules->Check("logic.wait_for_value",
                                    {{"key", Text("count")}, {"value", Int(1)}, {"timeout_s", Num(0.0)}}, *store);
  ASSERT_TRUE(problem.has_value());
  EXPECT_EQ(problem->path, "timeout_s");
  const auto offset = rules->Check(
      "logic.wait_for_value",
      {{"key", Text("count")}, {"value", Int(1)}, {"offset", Obj({{"position_m", Arr({Num(1.0)})}})}}, *store);
  ASSERT_TRUE(offset.has_value());
  EXPECT_EQ(offset->path, "offset.position_m");
}

TEST(CatalogRules, AKeyTypedValueIsNarrowedToTheNamedKeysType) {
  const auto rules = Rules();
  auto store = OpenStore(Program({Key("count", "int64", KeyAccess::kReadWrite, Int(0))}));
  EXPECT_FALSE(rules->Check("logic.wait_for_value", {{"key", Text("count")}, {"value", Int(1)}}, *store).has_value());
  const auto problem = rules->Check("logic.wait_for_value", {{"key", Text("count")}, {"value", Flag(true)}}, *store);
  ASSERT_TRUE(problem.has_value());
  EXPECT_EQ(problem->path, "value");
}

TEST(CatalogRules, AnEnumOutsideItsValuesIsRefused) {
  const auto rules = Rules();
  auto store = OpenStore(Program({Key("count", "int64", KeyAccess::kReadWrite, Int(0))}));
  EXPECT_TRUE(rules->Check("logic.wait_for_value",
                           {{"key", Text("count")}, {"value", Int(1)}, {"operator", Text("<")}}, *store)
                  .has_value());
}

}  // namespace
}  // namespace manyforge::program_engine::test
