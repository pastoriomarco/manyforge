// S2.8 reference port: manyforge_behavior/tests/test_program_execution_groups.py.
// The captured Program's named motion groups: a node inherits its parent's
// groups unless it names its own; `all` clears the inheritance without joining
// every group. The `all` selection itself (every node) is the run owner's and
// is not part of CapturedProgram::groups, so only the named groups are
// asserted here. The Python validators (membership shape, budgets, canonical
// order, the viewer's and the tree editor's helpers) run at Apply or in the
// Python editor, not in the engine's capture, and are not ported (see the S2.8
// report).

#include "node_action_test_support.hpp"

#include "manyforge_program_engine/captured_program.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue Entry(const char *id, const char *owner_api, const CanonicalValue *timing = nullptr) {
  CanonicalValue::Object execution{{"awaits_result", Flag(true)},
                                   {"cancellable", Flag(true)},
                                   {"owner_api", Text(owner_api)}};
  if (timing != nullptr)
    execution.emplace_back("timing", *timing);
  return Obj({{"id", Text(id)}, {"parameters", Arr({})}, {"execution", Obj(std::move(execution))}});
}

[[nodiscard]] std::shared_ptr<const CatalogParameterRules> Rules() {
  const CanonicalValue effects = Obj({{"accepted", Arr({Text("blocking"), Text("in_flow")})},
                                      {"default", Text("blocking")}});
  const CanonicalValue catalog =
      Obj({{"api_version", Text("manyforge.node_catalog.v4")},
           {"entries", Arr({Entry("sequence", "orchestration.control_flow"),
                            Entry("io.set_output", "kernel.command_target", &effects)})}});
  auto read = CatalogParameterRules::FromCatalog(catalog);
  EXPECT_TRUE(std::holds_alternative<std::shared_ptr<const CatalogParameterRules>>(read));
  return std::get<std::shared_ptr<const CatalogParameterRules>>(read);
}

[[nodiscard]] CanonicalValue Node(const char *id, const char *kind, CanonicalValue::Array children = {},
                                  CanonicalValue::Object extra = {}) {
  CanonicalValue::Object node{{"node_id", Text(kind)},
                              {"instance_id", Text(id)},
                              {"parameters", Obj({})},
                              {"children", Arr(std::move(children))}};
  for (auto &member : extra)
    node.push_back(std::move(member));
  return Obj(std::move(node));
}

[[nodiscard]] CanonicalValue MakeProgram(const CanonicalValue &tree) {
  return Obj({{"api_version", Text("manyforge.program.v5")},
              {"program_revision", Text("sha256:" + std::string(64, '0'))},
              {"program_profile", Text("manyforge-cell-v1")},
              {"catalog", Obj({{"api_version", Text("manyforge.node_catalog.v4")},
                               {"content_version", Text("5.1.0")}})},
              {"tree", tree}});
}

[[nodiscard]] CapturedProgram Compiled(const CanonicalValue &program) {
  auto compiled = CompileCapturedProgram(program, *Rules());
  EXPECT_TRUE(std::holds_alternative<CapturedProgram>(compiled));
  return std::get<CapturedProgram>(std::move(compiled));
}

// KEEP-AS-REFERENCE test_program_execution_groups.py::test_default_all_and_overlapping_inherited_selection
// (the named groups; the `all` selection is the run owner's).
TEST(ProgramExecutionGroups, DefaultAllAndOverlappingInheritedSelection) {
  const CanonicalValue branch_a = Node(
      "branch_a", "sequence",
      {Node("arm_a", "io.set_output"),
       Node("gripper_a", "io.set_output", {}, {{"execution_groups", Arr({Text("all_grippers"), Text("robot_a")})}})},
      {{"execution_groups", Arr({Text("robot_a")})}});
  const CanonicalValue branch_b = Node(
      "branch_b", "sequence",
      {Node("arm_b", "io.set_output"),
       Node("gripper_b", "io.set_output", {}, {{"execution_groups", Arr({Text("all_grippers"), Text("robot_b")})}})},
      {{"execution_groups", Arr({Text("robot_b")})}});
  const auto program = Compiled(MakeProgram(Node("root", "sequence", {branch_a, branch_b})));
  EXPECT_EQ(program.groups.at("robot_a"), (std::vector<std::string>{"arm_a", "branch_a", "gripper_a"}));
  EXPECT_EQ(program.groups.at("robot_b"), (std::vector<std::string>{"arm_b", "branch_b", "gripper_b"}));
  EXPECT_EQ(program.groups.at("all_grippers"), (std::vector<std::string>{"gripper_a", "gripper_b"}));
}

// KEEP-AS-REFERENCE test_program_execution_groups.py::test_all_clears_named_inheritance_without_joining_every_group
// (the named group robot_a; the `all` selection is the run owner's).
TEST(ProgramExecutionGroups, AllClearsNamedInheritanceWithoutJoiningEveryGroup) {
  const CanonicalValue tree = Node("root", "sequence",
                                   {Node("inherited", "io.set_output"),
                                    Node("only_all", "io.set_output", {}, {{"execution_groups", Text("all")}})},
                                   {{"execution_groups", Arr({Text("robot_a")})}});
  const auto program = Compiled(MakeProgram(tree));
  EXPECT_EQ(program.groups.at("robot_a"), (std::vector<std::string>{"inherited", "root"}));
}

// test_program_execution_groups.py::test_invalid_membership_rejects_before_capture
// stays in place: membership is validated when the Program is loaded, by the
// Python Program validator (manyforge_behavior program.py
// parse_execution_groups, authoring half, kept) and the native contract
// (manyforge_deployment program_contract.cpp execution_groups). The engine
// compiles only Programs that passed that validation at Apply.

}  // namespace
}  // namespace manyforge::program_engine::test
