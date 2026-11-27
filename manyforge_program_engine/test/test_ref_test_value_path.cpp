// S2.8: reference test ported after its slice (PHASE0-TEST-INVENTORY.md,
// area "Blackboard, keys and values"):
// manyforge_behavior/tests/test_value_path.py::test_values_are_read_and_replaced_at_a_path,
// on the engine's use of value paths (attempt_inputs.cpp `Replaced`: a value
// source replaces the value at its path inside the authored parameter). The
// grammar's three conformance tests are manyforge_deployment's
// test_program_value_path.cpp (ProgramValuePathTest.*).

#include "value_test_support.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;
using Array = CanonicalValue::Array;

class GoalCatalog final : public NodeParameterRules {
 public:
  const std::vector<CatalogParameter> *Parameters(const std::string_view node_id) const override {
    return node_id == "motion.move_to_pose" ? &parameters_ : nullptr;
  }
  std::optional<Problem> Check(std::string_view, const Object &, const ValueStore &) const override {
    return std::nullopt;
  }

 private:
  std::vector<CatalogParameter> parameters_{CatalogParameter{"goal", true, std::nullopt},
                                            CatalogParameter{"template_variables", false, std::nullopt}};
};

CanonicalValue Goal() {
  return CanonicalValue(Object{
      {"position_m", CanonicalValue(Array{CanonicalValue(0.1), CanonicalValue(0.2), CanonicalValue(0.3)})},
      {"orientation", CanonicalValue(Object{{"rpy_deg", CanonicalValue(Array{Int(0), Int(0), Int(90)})}})},
  });
}

std::variant<AttemptInputs, NodeFailure> Resolve(const ValueStore &store, const std::string &path,
                                                 const std::string &key) {
  const GoalCatalog catalog;
  AttemptInputRequest request;
  request.node_id = "motion.move_to_pose";
  request.node_instance_id = "move";
  request.parameters = {{"goal", Goal()}, {"template_variables", CanonicalValue(Object{})}};
  request.value_sources.emplace_back(path, ValueSourceSpec{"blackboard_key", key, std::nullopt, std::nullopt});
  return ResolveAttemptInputs(store, catalog, request);
}

const CanonicalValue &Parameter(const std::variant<AttemptInputs, NodeFailure> &resolved, const std::string &id) {
  static const CanonicalValue kMissing;
  if (!std::holds_alternative<AttemptInputs>(resolved)) {
    ADD_FAILURE() << "refused: " << std::get<NodeFailure>(resolved).message;
    return kMissing;
  }
  return Member(std::get<AttemptInputs>(resolved).parameters, id);
}

// KEEP-AS-REFERENCE test_value_path.py::test_values_are_read_and_replaced_at_a_path
// (the replacement half; reading a value at a path and `path_covers` have no
// engine function of their own: a field source reads one field,
// AttemptInputs.AFieldSourceReadsOneFieldAndAnAbsentFieldIsMissing).
TEST(ValuePathReference, ValuesAreReplacedAtAPath) {
  auto store = OpenStore(Program({Key("z", "float64", KeyAccess::kReadWrite, CanonicalValue(-0.1)),
                                  Key("seven", "int64", KeyAccess::kReadWrite, Int(7)),
                                  Key("text", "string", KeyAccess::kReadWrite, Text("a"))}));
  // goal.position_m[2] replaced: the rest of the goal is kept.
  const auto replaced = Resolve(*store, "goal.position_m[2]", "z");
  EXPECT_EQ(Member(Parameter(replaced, "goal").as_object(), "position_m"),
            CanonicalValue(Array{CanonicalValue(0.1), CanonicalValue(0.2), CanonicalValue(-0.1)}));
  // The whole parameter replaced.
  EXPECT_EQ(Parameter(Resolve(*store, "goal", "seven"), "goal"), Int(7));
  // A final name adds an absent entry to an object.
  EXPECT_EQ(Parameter(Resolve(*store, "template_variables.text", "text"), "template_variables"),
            CanonicalValue(Object{{"text", Text("a")}}));
  // An index beyond the list names no value: refused, never padded.
  EXPECT_TRUE(std::holds_alternative<NodeFailure>(Resolve(*store, "goal.position_m[3]", "z")));
  // A name inside a value that does not have it, not at the end: refused.
  EXPECT_TRUE(std::holds_alternative<NodeFailure>(Resolve(*store, "goal.orientation.xyzw[0]", "z")));
}

}  // namespace
}  // namespace manyforge::program_engine::test
