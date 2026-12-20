// S2.3: the catalog's parameter rules (catalog_schema.py `validate_value`;
// the key-typed values of orchestration_values.py), from catalog v4 (S2.7).

#include "node_action_test_support.hpp"

#include "manyforge_program_engine/catalog_rules.hpp"

#include <fstream>
#include <optional>
#include <set>
#include <string>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

// The catalog's parameters are the build's own (OD-493: node parameters are
// typed by a generator from node_catalog.yaml, so a catalog is read only for
// the build's kinds with exactly their parameters). The test catalog keeps
// its own schemas for them (an `offset` schema type, a two-value operator).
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
                           // `string`: a scene_resource key's value is a text
                           // (AKeyTypedSceneResourceValueFollowsItsProvenance).
                           {"value_types", Arr({Text("bool"), Text("int64"), Text("string")})}})}}),
      Obj({{"id", Text("tolerance")}, {"required", Flag(false)}}),
      Obj({{"id", Text("timeout_s")},
           {"required", Flag(false)},
           {"schema", Obj({{"type", Text("float")},
                           {"constraints", Obj({{"min_inclusive", Num(0.01)}, {"max_inclusive", Num(3600.0)}})}})}}),
      Obj({{"id", Text("timeout_while_held")}, {"required", Flag(false)}}),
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

[[nodiscard]] CatalogParameterRules Rules() {
  auto read = CatalogParameterRules::FromCatalog(Catalog());
  EXPECT_TRUE(std::holds_alternative<CatalogParameterRules>(read));
  return std::get<CatalogParameterRules>(std::move(read));
}

constexpr link::NodeParameters kWait = link::NodeParameters::logic_wait_for_value;

/// The first parameter of `logic.wait_for_value` (authored `parameters`)
/// outside its catalog schema, as the attempt checks each one.
[[nodiscard]] std::optional<CatalogParameterRules::Problem> Check(const CatalogParameterRules &rules,
                                                                   CanonicalValue::Object parameters,
                                                                   const ValueStore &store,
                                                                   const ValueProvenance provenance =
                                                                       ValueProvenance::kAuthored) {
  const params::Parameters typed = TypedParameters("logic.wait_for_value", std::move(parameters));
  for (std::size_t i = 0U; i < params::ParametersOf(kWait).size(); ++i)
    if (auto problem = rules.CheckParameter(typed, i, store, provenance))
      return problem;
  return std::nullopt;
}

TEST(CatalogRules, ParametersCarryTheirRequiredFlagsAndDefaults) {
  const auto rules = Rules();
  const auto parameters = params::ParametersOf(kWait);
  // OD-493: the kind's parameters are the build's (six since 0.4.1's
  // `tolerance` and `timeout_while_held`), not a test catalog's.
  ASSERT_EQ(parameters.size(), 6U);
  EXPECT_TRUE(parameters[0].required);
  EXPECT_EQ(params::MemberValue(params::Defaults(kWait), 1U), std::optional<CanonicalValue>(Text("==")));
  EXPECT_FALSE(params::KindOf("unknown.kind").has_value());
  const auto *execution = rules.Execution(kWait);
  ASSERT_NE(execution, nullptr);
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
                             {"parameters", Arr({Obj({{"id", Text("signal")}}), Obj({{"id", Text("value")}})})},
                             {"execution", Obj({{"blocking", Flag(true)}, {"cancellable", Flag(true)},
                                                {"owner_api", Text("kernel.command_target")}})}})})}});
  EXPECT_TRUE(std::holds_alternative<TypedError>(CatalogParameterRules::FromCatalog(blocking)));
}

TEST(CatalogRules, AValueOutsideItsSchemaNamesItsPath) {
  const auto rules = Rules();
  auto store = OpenStore(Program({Key("count", "int64", KeyAccess::kReadWrite, Int(0))}));
  const auto problem = Check(rules, {{"key", Text("count")}, {"value", Int(1)}, {"timeout_s", Num(0.0)}}, *store);
  ASSERT_TRUE(problem.has_value());
  EXPECT_EQ(problem->path, "timeout_s");
  // A nested member is named by its path (the `offset` schema type).
  const auto offset = rules.CheckValue(Obj({{"schema_ref", Text("#/schema_types/offset")}}),
                                       Obj({{"position_m", Arr({Num(1.0)})}}), "offset");
  ASSERT_TRUE(offset.has_value());
  EXPECT_EQ(offset->path, "offset.position_m");
}

TEST(CatalogRules, AKeyTypedValueIsNarrowedToTheNamedKeysType) {
  const auto rules = Rules();
  auto store = OpenStore(Program({Key("count", "int64", KeyAccess::kReadWrite, Int(0))}));
  EXPECT_FALSE(Check(rules, {{"key", Text("count")}, {"value", Int(1)}}, *store).has_value());
  const auto problem = Check(rules, {{"key", Text("count")}, {"value", Flag(true)}}, *store);
  ASSERT_TRUE(problem.has_value());
  EXPECT_EQ(problem->path, "value");
}

// OD-650 (1): a key-typed value filled from a key or an expression is a
// runtime value (an object created at runtime is accepted); authored, it
// names a declared scene resource.
TEST(CatalogRules, AKeyTypedSceneResourceValueFollowsItsProvenance) {
  const auto rules = Rules();
  auto store = OpenStore(Program({Key("part", "scene_resource")}));
  const CanonicalValue::Object wait{{"key", Text("part")}, {"value", Text("bin_camera.part.3.0")}};
  EXPECT_FALSE(Check(rules, wait, *store, ValueProvenance::kRuntime).has_value());
  const auto authored = Check(rules, wait, *store, ValueProvenance::kAuthored);
  ASSERT_TRUE(authored.has_value());
  EXPECT_EQ(authored->path, "value");
  EXPECT_EQ(authored->problem, ProblemKind::unknown_reference);
}

TEST(CatalogRules, AnEnumOutsideItsValuesIsRefused) {
  const auto rules = Rules();
  auto store = OpenStore(Program({Key("count", "int64", KeyAccess::kReadWrite, Int(0))}));
  EXPECT_TRUE(Check(rules, {{"key", Text("count")}, {"value", Int(1)}, {"operator", Text("<")}}, *store).has_value());
}

// OD-455: History counts exactly the instant kinds of the shipped catalog
// (`execution.owner_api` orchestration.clock, or orchestration.blackboard
// without an awaited result): Timer, Check condition, Set value, Check
// value. Each entry is read from the catalog file itself (its top-level
// `- id:` lines and their `execution` block's two fields).
TEST(CatalogRules, CatalogCountedKinds) {
  std::ifstream catalog(MANYFORGE_NODE_CATALOG_YAML);
  ASSERT_TRUE(catalog.is_open()) << MANYFORGE_NODE_CATALOG_YAML;
  struct Entry {
    std::string id;
    std::string owner_api;
    std::string awaits_result;
  };
  std::vector<Entry> entries;
  const auto value = [](const std::string &line, const std::string &prefix) {
    return line.rfind(prefix, 0U) == 0U ? std::optional(line.substr(prefix.size())) : std::nullopt;
  };
  for (std::string line; std::getline(catalog, line);) {
    if (const auto id = value(line, "- id: "))
      entries.push_back({*id, {}, {}});
    else if (const auto api = value(line, "    owner_api: "); api && !entries.empty())
      entries.back().owner_api = *api;
    else if (const auto awaits = value(line, "    awaits_result: "); awaits && !entries.empty())
      entries.back().awaits_result = *awaits;
  }
  ASSERT_GE(entries.size(), 50U);
  std::set<std::string> counted;
  for (const auto &entry : entries) {
    ASSERT_FALSE(entry.owner_api.empty()) << entry.id;
    ASSERT_TRUE(entry.awaits_result == "true" || entry.awaits_result == "false") << entry.id;
    if (CountedInHistory(entry.owner_api, entry.awaits_result == "true"))
      counted.insert(entry.id);
  }
  EXPECT_EQ(counted, (std::set<std::string>{"logic.check_condition", "logic.check_value",
                                            "logic.set_value", "timer"}));
  // The waits on Program state stay per attempt.
  EXPECT_FALSE(CountedInHistory("orchestration.blackboard", true));
  EXPECT_TRUE(CountedInHistory("orchestration.clock", true));
  EXPECT_FALSE(CountedInHistory("kernel.operation", false));
}

}  // namespace
}  // namespace manyforge::program_engine::test
