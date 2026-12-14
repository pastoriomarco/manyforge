// OD-505 (73) R3: the Program's simulator needs (SimulationNeedsOf) derived
// over synthetic catalog entries: the build's own catalog with one entry's
// owner or requirements changed, read by CatalogParameterRules::FromCatalog
// as the engine reads the build's. The variants of ref8 H03
// `ASimulatorDependencyUses…` that the catalog build gate refuses (a
// cell-global capability the simulator does not declare, an unregistered
// one, a simulator capability bound to a target) are
// manyforge_behavior/tests/test_od505_simulator_capabilities.py.

#include "node_action_test_support.hpp"

#include "manyforge_program_engine/catalog_rules.hpp"
#include "manyforge_program_engine/run_starter.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_deployment/program_contract.hpp>

#include <functional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <variant>

namespace manyforge::program_engine::test {
namespace {

namespace codes = core::error_codes;
using Object = CanonicalValue::Object;
using Reference = std::tuple<std::string, std::string, std::string>;

/// `value` with its member `name` replaced by `edit` of it.
[[nodiscard]] CanonicalValue Edited(const CanonicalValue &value, const std::string &name,
                                    const std::function<CanonicalValue(const CanonicalValue &)> &edit) {
  Object out = value.as_object();
  for (auto &[member, inner] : out)
    if (member == name)
      inner = edit(inner);
  return CanonicalValue(std::move(out));
}

/// The build's catalog with the entry `id`'s execution owner and required
/// capabilities replaced.
[[nodiscard]] CatalogParameterRules RulesWith(const std::string &id, const std::string &owner_api,
                                              CanonicalValue::Array requirements) {
  const CanonicalValue catalog =
      Edited(deployment::build_node_catalog(), "entries", [&](const CanonicalValue &entries) {
        CanonicalValue::Array out;
        for (const auto &entry : entries.as_array()) {
          const CanonicalValue *entry_id = entry.find_object_member("id");
          if (entry_id == nullptr || entry_id->as_string() != id) {
            out.push_back(entry);
            continue;
          }
          CanonicalValue changed = Edited(entry, "execution", [&](const CanonicalValue &execution) {
            return Edited(execution, "owner_api", [&](const CanonicalValue &) { return Text(owner_api); });
          });
          out.push_back(Edited(changed, "required_capabilities",
                               [&](const CanonicalValue &) { return CanonicalValue(requirements); }));
        }
        return CanonicalValue(std::move(out));
      });
  auto read = CatalogParameterRules::FromCatalog(catalog);
  EXPECT_TRUE(std::holds_alternative<CatalogParameterRules>(read)) << ErrorJson(std::get<TypedError>(read));
  return std::get<CatalogParameterRules>(std::move(read));
}

[[nodiscard]] CanonicalValue Requirement(const char *capability, const char *scope,
                                         const char *target_parameter = nullptr) {
  Object row{{"capability_id", Text(capability)}, {"scope", Text(scope)}};
  if (target_parameter != nullptr)
    row.emplace_back("target_parameter", Text(target_parameter));
  return CanonicalValue(std::move(row));
}

[[nodiscard]] CanonicalValue Node(const char *id, const char *kind, Object parameters = {}) {
  return Obj({{"children", Arr({})},
              {"instance_id", Text(id)},
              {"node_id", Text(kind)},
              {"parameters", Obj(std::move(parameters))}});
}

[[nodiscard]] OwnedTable ProgramOf(const CanonicalValue &tree) {
  return OwnedTable::Complete(
      "ProgramDocument",
      Obj({{"api_version", Text("manyforge.program.v5")},
           {"program_profile", Text("manyforge-cell-v1")},
           {"blackboard", Obj({{"keys", Arr({})}, {"namespaces", Arr({})}})},
           {"catalog", Obj({{"api_version", Text("manyforge.node_catalog.v4")},
                            {"content_version", Text(std::string(params::kContentVersion))}})},
           {"program_revision", Text("sha256:" + std::string(64, 'd'))},
           {"tree", tree}}));
}

[[nodiscard]] SimulationNeeds NeedsOf(const CatalogParameterRules &rules, const OwnedTable &program) {
  auto read = SimulationNeedsOf(rules, *program.as<link::ProgramDocument>());
  EXPECT_TRUE(std::holds_alternative<SimulationNeeds>(read)) << ErrorJson(std::get<TypedError>(read));
  return std::holds_alternative<SimulationNeeds>(read) ? std::get<SimulationNeeds>(std::move(read))
                                                       : SimulationNeeds{};
}

// The build's catalog: simulation.reset (owner simulator.control, cell_global
// simulator.control.reset) is a simulator node with no target.
TEST(OD505SimulationNeeds, TheBuildCatalogsResetIsASimulatorNode) {
  const SimulationNeeds needs =
      NeedsOf(CatalogParameterRules::Build(), ProgramOf(Node("reset", "simulation.reset")));
  EXPECT_TRUE(needs.simulator_node);
  EXPECT_TRUE(needs.references.empty());
}

// Was H03 "owner kernel.command_target (no simulator dependency)": the same
// cell-global requirement under another owner is no simulator node.
TEST(OD505SimulationNeeds, ANodeOfAnotherOwnerIsNoSimulatorDependency) {
  const CatalogParameterRules rules = RulesWith("simulation.reset", "kernel.command_target",
                                                {Requirement("simulator.control.reset", "cell_global")});
  const SimulationNeeds needs = NeedsOf(rules, ProgramOf(Node("reset", "simulation.reset")));
  EXPECT_FALSE(needs.simulator_node);
  EXPECT_TRUE(needs.references.empty());
}

// Was H03 "target_binding simulator.control.reset on parameter `target`": a
// target-bound requirement is judged per target (its exact reference), never
// as a simulator node.
TEST(OD505SimulationNeeds, ATargetBoundRequirementIsJudgedPerTarget) {
  const CatalogParameterRules rules =
      RulesWith("motion.move_to_joint_target", "simulator.control",
                {Requirement("simulator.control.reset", "target_binding", "target")});
  const SimulationNeeds needs = NeedsOf(
      rules, ProgramOf(Node("step", "motion.move_to_joint_target",
                            {{"target", Obj({{"component_id", Text("lite6_robot")},
                                             {"command_target_id", Text("arm")}})}})));
  EXPECT_FALSE(needs.simulator_node);
  EXPECT_EQ(needs.references, (std::set<Reference>{{"target", "lite6_robot", "arm"}}));
}

// A target-bound requirement whose node names no target refuses with the
// port's message (unchanged by the factoring).
TEST(OD505SimulationNeeds, ATargetBoundRequirementWithoutItsReferenceIsRefused) {
  const CatalogParameterRules rules =
      RulesWith("simulation.reset", "simulator.control",
                {Requirement("simulator.control.reset", "target_binding")});
  auto read = SimulationNeedsOf(rules, *ProgramOf(Node("reset", "simulation.reset")).as<link::ProgramDocument>());
  ASSERT_TRUE(std::holds_alternative<TypedError>(read));
  const TypedError &error = std::get<TypedError>(read);
  EXPECT_EQ(error.code(), codes::kProgramRunAdmissionFailed);
  EXPECT_EQ(error.reason(), std::optional<ErrorReason>(ErrorReason::simulation_dependency_invalid));
  const auto *details = error.error().details_as_program_run();
  ASSERT_NE(details, nullptr);
  ASSERT_NE(details->problem(), nullptr);
  EXPECT_EQ(details->problem()->path()->string_view(), "target");
  EXPECT_EQ(details->problem()->problem(), link::ProblemKind::wrong_type);
}

}  // namespace
}  // namespace manyforge::program_engine::test
