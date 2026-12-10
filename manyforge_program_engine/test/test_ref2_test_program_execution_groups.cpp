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
                               {"content_version", Text("5.2.0")}})},
              {"tree", tree}});
}

/// The Program compiled as the run start compiles its Applied artifact (the
/// L2 ProgramDocument, built from its canonical JSON) against the build's
/// catalog (OD-493).
[[nodiscard]] CapturedProgram Compiled(const CanonicalValue &program) {
  namespace jv = link::json_view;
  flatbuffers::FlatBufferBuilder builder;
  builder.Finish(jv::FromJson(builder, jv::TableIndex("ProgramDocument"), program));
  const auto *document = flatbuffers::GetRoot<link::ProgramDocument>(builder.GetBufferPointer());
  auto compiled = CompileCapturedProgram(*document, CatalogParameterRules::Build());
  if (const auto *refused = std::get_if<TypedError>(&compiled))
    ADD_FAILURE() << refused->code() << " " << refused->message();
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
