// E1/E2 seeded harness, first version (S2.8): each Program below runs
// through the real engine against a host answering from real producer
// samples, under N seeds of answer order, delays and machine speed; each
// branch's record must equal the undelayed reference run's (E1) and follow
// tree order (E2). No order between Parallel branches is asserted. Scope and
// what is not covered yet: seeded_harness_support.hpp.

#include "seeded_harness_support.hpp"

#include "manyforge_program_engine/applied_reads.hpp"
#include "manyforge_program_engine/run_starter.hpp"

#include <gtest/gtest-spi.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

namespace manyforge::program_engine::test::seeded {
namespace {

constexpr std::uint64_t kSeeds = 50U;

[[nodiscard]] Object MoveParameters(const std::string &component) {
  Object parameters = {{"target", Target(component)},
                       {"base_frame", Obj({{"component_id", Text(component)}, {"frame_id", Text("base")}})},
                       {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target(component)}})},
                       {"goal", Pose()},
                       {"preempted_result", Text("failure")},
                       {"automatic_retries", Num(0.0)}};
  return parameters;
}

[[nodiscard]] Object OutputParameters(const std::string &signal, const bool value) {
  return {{"signal", Obj({{"component_id", Text("plc")}, {"signal_name", Text(signal)}})}, {"value", Flag(value)}};
}

[[nodiscard]] Object Compare(const std::string &key, CanonicalValue value) {
  return {{"key", Text(key)}, {"operator", Text("==")}, {"value", std::move(value)}};
}

[[nodiscard]] KeyDeclaration OutcomeKey(const std::string &motion) {
  return Key(NodeOutcomeKey(motion), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)));
}

void Report(const HarnessProgram &program, const HarnessSummary &summary) {
  std::cout << "[seeded harness] " << program.name << ": " << kSeeds << " seeds, "
            << summary.distinct_interleavings << " distinct interleavings, at most " << summary.max_turns
            << " turns, " << summary.frames << " host frames\n";
}

// --- Programs. ---------------------------------------------------------------

/// Sequence: an output, a motion, a value written and checked (the motion's
/// own outcome key among them), a timer, another output.
HarnessProgram SequenceProgram() {
  HarnessProgram program;
  program.name = "sequence";
  ProgramBuilder b(program);
  program.keys = {OutcomeKey("m1"), Key("count", "int64", KeyAccess::kReadWrite, Int(0))};
  program.root = Sequence(
      "root", {b.Node("out1", "io.set_output", OutputParameters("do1", true)),
               b.Node("m1", "motion.move_to_pose", MoveParameters("arm")),
               b.Node("set_count", "logic.set_value", {{"key", Text("count")}, {"value", Int(1)}}),
               b.Node("check_count", "logic.check_value", Compare("count", Int(1))),
               b.Node("pause", "timer", {{"duration_s", Num(0.02)}}),
               b.Node("out2", "io.set_output", OutputParameters("do2", false))});
  program.expected_entries["root"] = {"out1", "m1", "set_count", "check_count", "pause", "out2"};
  return program;
}

/// Fallback: a failing check, then the recovery sequence.
HarnessProgram FallbackProgram() {
  HarnessProgram program;
  program.name = "fallback";
  ProgramBuilder b(program);
  program.keys = {OutcomeKey("m1"), Key("count", "int64", KeyAccess::kReadWrite, Int(0)),
                  Key("mark", "bool", KeyAccess::kReadWrite, Flag(false))};
  program.root = Fallback(
      "root", {b.Node("never", "logic.check_value", Compare("count", Int(5))),
               Sequence("recover", {b.Node("m1", "motion.move_to_pose", MoveParameters("arm")),
                                    b.Node("set_mark", "logic.set_value", {{"key", Text("mark")}, {"value", Flag(true)}}),
                                    b.Node("out", "io.set_output", OutputParameters("do1", true))})});
  program.expected_entries["root"] = {"never", "m1", "set_mark", "out"};
  return program;
}

/// Parallel `all` of three lines (two robots, one I/O line with a timer); the
/// tool line waits for a value the I/O line writes (an explicit wait, the one
/// order between branches the Program itself asks for); then a check and an
/// output after the Parallel.
HarnessProgram ParallelAllProgram() {
  HarnessProgram program;
  program.name = "parallel_all";
  ProgramBuilder b(program);
  program.keys = {OutcomeKey("a1"), OutcomeKey("a2"), OutcomeKey("b1"),
                  Key("ready", "int64", KeyAccess::kReadWrite, Int(0)),
                  Key("done", "int64", KeyAccess::kReadWrite, Int(0))};
  program.root = Sequence(
      "root",
      {Parallel("together", "all",
                {Sequence("arm_line", {b.Node("a1", "motion.move_to_pose", MoveParameters("arm")),
                                       b.Node("arm_out", "io.set_output", OutputParameters("do1", true)),
                                       b.Node("a2", "motion.move_to_pose", MoveParameters("arm"))}),
                 Sequence("io_line", {b.Node("settle", "timer", {{"duration_s", Num(0.03)}}),
                                      b.Node("io_out", "io.set_output", OutputParameters("do2", true)),
                                      b.Node("set_ready", "logic.set_value", {{"key", Text("ready")}, {"value", Int(1)}})}),
                 Sequence("tool_line", {b.Node("wait_ready", "logic.wait_for_value", Compare("ready", Int(1))),
                                        b.Node("b1", "motion.move_to_pose", MoveParameters("tool")),
                                        b.Node("set_done", "logic.set_value", {{"key", Text("done")}, {"value", Int(1)}})})}),
       b.Node("check_done", "logic.check_value", Compare("done", Int(1))),
       b.Node("final_out", "io.set_output", OutputParameters("do3", true))});
  program.expected_entries["root"] = {"check_done", "final_out"};
  program.expected_entries["root/together[0]"] = {"a1", "arm_out", "a2"};
  program.expected_entries["root/together[1]"] = {"settle", "io_out", "set_ready"};
  program.expected_entries["root/together[2]"] = {"wait_ready", "b1", "set_done"};
  program.expect_interleaving = true;
  return program;
}

/// Parallel `one` with no race in it: the side branches each write an
/// output, set their flag and then wait for a value no one writes; the work
/// branch waits for both flags before its motion, so it is the one to
/// succeed and the side branches are always ended by their parent at the
/// same place (a race would be declared time dependent, E1).
HarnessProgram ParallelOneProgram() {
  HarnessProgram program;
  program.name = "parallel_one";
  ProgramBuilder b(program);
  program.keys = {OutcomeKey("a1"), Key("never", "int64", KeyAccess::kReadWrite, Int(0)),
                  Key("side_done", "int64", KeyAccess::kReadWrite, Int(0)),
                  Key("extra_done", "int64", KeyAccess::kReadWrite, Int(0))};
  const auto side = [&b](const std::string &name, const std::string &signal) {
    return Sequence(name, {b.Node(name + "_out", "io.set_output", OutputParameters(signal, true)),
                           b.Node(name + "_flag", "logic.set_value", {{"key", Text(name + "_done")}, {"value", Int(1)}}),
                           b.Node(name + "_never", "logic.wait_for_value", Compare("never", Int(1)))});
  };
  program.root = Sequence(
      "root", {Parallel("race", "one",
                        {Sequence("work", {b.Node("wait_side", "logic.wait_for_value", Compare("side_done", Int(1))),
                                           b.Node("wait_extra", "logic.wait_for_value", Compare("extra_done", Int(1))),
                                           b.Node("a1", "motion.move_to_pose", MoveParameters("arm")),
                                           b.Node("o1", "io.set_output", OutputParameters("do1", true))}),
                         side("side", "do3"), side("extra", "do4")}),
               b.Node("after", "io.set_output", OutputParameters("do2", true))});
  program.expected_entries["root"] = {"after"};
  program.expected_entries["root/race[0]"] = {"wait_side", "wait_extra", "a1", "o1"};
  program.expected_entries["root/race[1]"] = {"side_out", "side_flag", "side_never"};
  program.expected_entries["root/race[2]"] = {"extra_out", "extra_flag", "extra_never"};
  program.expect_interleaving = true;
  return program;
}

/// Repeat 3 of a motion and a pulse; Retry 3 of a motion whose first
/// submit the host refuses (the real `host_refusal` sample).
HarnessProgram RetryRepeatProgram() {
  HarnessProgram program;
  program.name = "retry_repeat";
  ProgramBuilder b(program);
  program.keys = {OutcomeKey("m"), OutcomeKey("flaky")};
  program.root = Sequence(
      "root", {Repeat("cycle", 3,
                      Sequence("step", {b.Node("m", "motion.move_to_pose", MoveParameters("arm")),
                                        b.Node("pulse", "io.set_output", OutputParameters("do1", true))})),
               Retry("again", 3, b.Node("flaky", "motion.move_to_pose", MoveParameters("tool"))),
               b.Node("done", "io.set_output", OutputParameters("do2", true))});
  program.answer_overrides[{"flaky", 1U}] = "host_refusal";
  program.expected_entries["root"] = {"m", "pulse", "m", "pulse", "m", "pulse", "flaky", "flaky", "done"};
  return program;
}

/// A Repeat of a Parallel holding a nested Parallel (branches inside
/// branches, entered again each iteration).
HarnessProgram NestedParallelProgram() {
  HarnessProgram program;
  program.name = "nested_parallel";
  ProgramBuilder b(program);
  program.keys = {OutcomeKey("a"), OutcomeKey("b")};
  program.root = Repeat(
      "loop", 2,
      Parallel("pair", "all",
               {Sequence("left", {b.Node("a", "motion.move_to_pose", MoveParameters("arm")),
                                  b.Node("left_pause", "timer", {{"duration_s", Num(0.01)}})}),
                Parallel("inner", "all",
                         {b.Node("x1", "io.set_output", OutputParameters("do1", true)),
                          Sequence("right", {b.Node("b", "motion.move_to_pose", MoveParameters("tool")),
                                             b.Node("x2", "io.set_output", OutputParameters("do2", true))})})}));
  program.expected_entries["root/pair[0]"] = {"a", "left_pause", "a", "left_pause"};
  program.expected_entries["root/pair[1]/inner[0]"] = {"x1", "x1"};
  program.expected_entries["root/pair[1]/inner[1]"] = {"b", "x2", "b", "x2"};
  program.expect_interleaving = true;
  return program;
}

// --- A Mock example Program, read from examples/. ----------------------------

[[nodiscard]] CanonicalValue ReadJson(const std::filesystem::path &path) {
  std::ifstream input(path);
  EXPECT_TRUE(input.is_open()) << path;
  std::ostringstream text;
  text << input.rdbuf();
  auto parsed = json_text::Parse(text.str(), 16U * 1024U * 1024U);
  EXPECT_TRUE(std::holds_alternative<CanonicalValue>(parsed)) << path;
  return std::holds_alternative<CanonicalValue>(parsed) ? std::get<CanonicalValue>(parsed) : CanonicalValue();
}

[[nodiscard]] std::optional<NodeKind> CompositeKind(const std::string &node_id) {
  static const std::map<std::string, NodeKind> kinds{{"sequence", NodeKind::kSequence},
                                                     {"fallback", NodeKind::kFallback},
                                                     {"parallel", NodeKind::kParallel},
                                                     {"inverter", NodeKind::kInverter},
                                                     {"repeat", NodeKind::kRepeat},
                                                     {"retry", NodeKind::kRetry}};
  const auto found = kinds.find(node_id);
  return found == kinds.end() ? std::nullopt : std::optional<NodeKind>(found->second);
}

/// The example's Program as the engine reads it on L2 (ProgramDocument): the
/// authored file's members the document has, its one forest root as `tree`,
/// and a revision (the Manager's Apply fills it). Owns its bytes.
class ProgramDocumentBytes {
 public:
  explicit ProgramDocumentBytes(const CanonicalValue &authored) {
    namespace jv = link::json_view;
    Object document{{"program_revision", Text("sha256:" + std::string(64, '0'))}};
    for (const auto &[name, value] : authored.as_object()) {
      if (name == "forest" && value.is_array() && value.as_array().size() == 1U)
        document.emplace_back("tree", value.as_array().front());
      else if (name == "api_version" || name == "program_profile" || name == "catalog" || name == "compatibility" ||
               name == "scene" || name == "parameters" || name == "blackboard" || name == "execution_groups")
        document.emplace_back(name, value);
    }
    flatbuffers::FlatBufferBuilder builder;
    builder.Finish(jv::FromJson(builder, jv::TableIndex("ProgramDocument"), CanonicalValue(std::move(document))));
    bytes_.assign(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
  }
  [[nodiscard]] const link::ProgramDocument &get() const {
    return *flatbuffers::GetRoot<link::ProgramDocument>(bytes_.data());
  }

 private:
  std::vector<std::uint8_t> bytes_;
};

/// The document's nodes by instance id.
using DocumentNodes = std::map<std::string, const link::ProgramNode *, std::less<>>;

/// The authored forest node as the tree takes it; each leaf's attempt
/// request captured from the document's node as a run start captures it
/// (CaptureAttemptInputs), the robots whose Active TCP key a leaf reads
/// recorded for the host's F7.
NodeSpec ReadForestNode(const CanonicalValue &node, const DocumentNodes &nodes, const link::ProgramDocument &document,
                        HarnessProgram &program) {
  const auto text = [&node](const std::string_view name) {
    const CanonicalValue *member = node.find_object_member(name);
    return member != nullptr && member->is_string() ? member->as_string() : std::string();
  };
  NodeSpec spec;
  spec.node_instance_id = text("instance_id");
  spec.node_id = text("node_id");
  if (const auto kind = CompositeKind(spec.node_id)) {
    spec.kind = *kind;
    const CanonicalValue *parameters = node.find_object_member("parameters");
    if (parameters != nullptr && parameters->is_object())
      for (const auto &[name, value] : parameters->as_object())
        if (name == CompositeParameter(*kind))
          spec.fixed_parameter = value;
    if (const CanonicalValue *children = node.find_object_member("children"); children != nullptr)
      for (const auto &child : children->as_array())
        spec.children.push_back(ReadForestNode(child, nodes, document, program));
    return spec;
  }
  spec.kind = NodeKind::kLeaf;
  const auto found = nodes.find(spec.node_instance_id);
  if (found == nodes.end()) {
    ADD_FAILURE() << spec.node_instance_id << " is not in the document";
    return spec;
  }
  auto inputs = CaptureAttemptInputs(*found->second, document);
  if (const auto *refused = std::get_if<TypedError>(&inputs)) {
    ADD_FAILURE() << spec.node_instance_id << " was not captured: " << refused->code();
    return spec;
  }
  LeafDecl leaf{std::get<AttemptInputRequest>(std::move(inputs))};
  // The capture's derived Active TCP key (a motion with `tcp_endpoint:
  // current`, or none): `active_tcp/<component>/<command target>`.
  if (const auto &key = leaf.inputs.derived_active_tcp_key; key.has_value()) {
    const std::string_view rest = std::string_view(*key).substr(std::string_view("active_tcp/").size());
    const auto robot =
        std::make_pair(std::string(rest.substr(0U, rest.find('/'))), std::string(rest.substr(rest.find('/') + 1U)));
    if (std::find(program.active_tcp_targets.begin(), program.active_tcp_targets.end(), robot) ==
        program.active_tcp_targets.end())
      program.active_tcp_targets.push_back(robot);
  }
  program.leaves[spec.node_instance_id] = std::move(leaf);
  return spec;
}

/// examples/mock_dual_arm_workbench.scenario: a Parallel of two robots'
/// Sequences of joint motions, their speeds from Program parameters. Its
/// values are read by the product's ReadProgramValues (the implicit
/// `node_outcome` keys included).
HarnessProgram DualArmExample() {
  HarnessProgram program;
  program.name = "example_mock_dual_arm_workbench";
  const CanonicalValue authored =
      ReadJson(std::filesystem::path(MANYFORGE_EXAMPLES_DIR) / "mock_dual_arm_workbench.scenario" / "program.yaml");
  const CanonicalValue *forest = authored.find_object_member("forest");
  if (forest == nullptr || !forest->is_array() || forest->as_array().size() != 1U) {
    ADD_FAILURE() << "the example has no single-root forest";
    return program;
  }
  const ProgramDocumentBytes document(authored);
  auto values = ReadProgramValues(document.get(), &CatalogParameterRules::Build());
  if (!std::holds_alternative<ProgramValuesInput>(values)) {
    ADD_FAILURE() << "the example's values were refused: " << ErrorJson(std::get<TypedError>(values));
    return program;
  }
  program.keys = std::get<ProgramValuesInput>(values).keys;
  program.parameters = std::get<ProgramValuesInput>(values).parameters;
  DocumentNodes nodes;
  ForEachProgramNode(document.get(), [&nodes](const link::ProgramNode &node) { nodes[node.instance_id()->str()] = &node; });
  program.root = ReadForestNode(forest->as_array().front(), nodes, document.get(), program);
  program.expected_entries["root/paired_joint_motion[0]"] = {"lite6_joint_motion", "lite6_joint_motion_2"};
  program.expected_entries["root/paired_joint_motion[1]"] = {"ur5e_joint_motion", "ur5e_joint_motion_2"};
  program.expect_interleaving = true;
  return program;
}

// --- Tests. ------------------------------------------------------------------

TEST(SeededHarnessE1E2, SequenceKeepsItsRecordUnderEverySeed) {
  const auto program = SequenceProgram();
  Report(program, CheckProgram(program, kSeeds));
}

TEST(SeededHarnessE1E2, FallbackKeepsItsRecordUnderEverySeed) {
  const auto program = FallbackProgram();
  Report(program, CheckProgram(program, kSeeds));
}

TEST(SeededHarnessE1E2, ParallelAllKeepsEachBranchRecordUnderEverySeed) {
  const auto program = ParallelAllProgram();
  Report(program, CheckProgram(program, kSeeds));
}

TEST(SeededHarnessE1E2, ParallelOneKeepsEachBranchRecordUnderEverySeed) {
  const auto program = ParallelOneProgram();
  Report(program, CheckProgram(program, kSeeds));
}

TEST(SeededHarnessE1E2, RetryAndRepeatKeepTheirRecordUnderEverySeed) {
  const auto program = RetryRepeatProgram();
  Report(program, CheckProgram(program, kSeeds));
}

TEST(SeededHarnessE1E2, NestedParallelInALoopKeepsEachBranchRecordUnderEverySeed) {
  const auto program = NestedParallelProgram();
  Report(program, CheckProgram(program, kSeeds));
}

TEST(SeededHarnessE1E2, MockDualArmExampleKeepsEachBranchRecordUnderEverySeed) {
  const auto program = DualArmExample();
  ASSERT_FALSE(program.leaves.empty());
  Report(program, CheckProgram(program, kSeeds));
}

/// The harness itself: the same seed gives the same run; another seed
/// another interleaving (checked in CheckProgram), and the records it
/// compares are not empty.
TEST(SeededHarnessE1E2, TheRecordNamesEveryEffect) {
  const auto program = ParallelAllProgram();
  const RunRecord run = RunOnce(program, Perturbation{7U});
  const auto &arm = run.branches.at("root/together[0]");
  std::size_t sends = 0U;
  for (const auto &line : arm)
    sends += line.rfind("send ", 0U) == 0U;
  EXPECT_EQ(sends, 3U);  // two motions' submits and one output write
  EXPECT_EQ(run.tree_end, "succeeded");
  EXPECT_EQ(run.final_values.at("done"), "1");
}

/// The harness has teeth: a host whose answers depend on timing (it refuses
/// what it answers late) changes node results with the seed, and the
/// harness reports the branch that differs from the reference.
TEST(SeededHarnessE1E2, ATimingDependentHostIsCaught) {
  auto program = ParallelAllProgram();
  program.name = "parallel_all_with_timing_dependent_host";
  program.timing_dependent_host = true;
  ::testing::TestPartResultArray failures;
  {
    ::testing::ScopedFakeTestPartResultReporter reporter(
        ::testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD, &failures);
    static_cast<void>(CheckProgram(program, kSeeds));
  }
  bool caught = false;
  for (int i = 0; i < failures.size(); ++i)
    caught = caught || std::string(failures.GetTestPartResult(i).message()).find("differs from the reference (E1)") !=
                           std::string::npos;
  EXPECT_TRUE(caught) << failures.size() << " failures, none an E1 difference";
}

}  // namespace
}  // namespace manyforge::program_engine::test::seeded
