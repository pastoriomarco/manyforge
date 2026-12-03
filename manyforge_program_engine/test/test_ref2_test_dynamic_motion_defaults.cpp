// S2.8 reference port: manyforge_behavior/tests/test_dynamic_motion_defaults.py
// (decision Q1.2-b). A velocity scale read from a blackboard key resolves into
// the move's inputs when it is within the Program's ceiling. The ceiling
// refusal is in test_attempt_inputs.cpp; the out-of-range cases of the Python
// file are the catalog's value check (CatalogParameterRules::Check, a schema
// fixture the attempt-inputs rig does not carry), so they are not ported here
// (see the S2.8 report).

#include "value_test_support.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

/// The move's catalog parameters; every check passes.
class MoveCatalog final : public NodeParameterRules {
 public:
  const std::vector<CatalogParameter> *Parameters(const std::string_view node_id) const override {
    return node_id == "motion.move_to_pose" ? &parameters_ : nullptr;
  }
  std::optional<Problem> Check(std::string_view, const Object &, const ValueStore &) const override {
    return std::nullopt;
  }

 private:
  std::vector<CatalogParameter> parameters_{
      CatalogParameter{"goal", true, std::nullopt},
      CatalogParameter{"velocity_scale", false, CanonicalValue(1.0)},
  };
};

// KEEP-AS-REFERENCE test_dynamic_motion_defaults.py::test_a_valid_dynamic_speed_resolves_for_the_move
TEST(DynamicMotionDefaults, AValidDynamicSpeedResolvesForTheMove) {
  auto store = OpenStore(Program(
      {Key("speed", "float64", KeyAccess::kReadWrite, CanonicalValue(0.25))},
      {ParameterDeclaration{"velocity_scale", "float64", CanonicalValue(0.4)}}));
  const MoveCatalog catalog;
  AttemptInputRequest request;
  request.node_id = "motion.move_to_pose";
  request.node_instance_id = "move_to_pick_approach";
  request.parameters = {{"goal", CanonicalValue(Object{})}};
  request.value_sources.emplace_back(
      "velocity_scale", ValueSourceSpec{"blackboard_key", std::string("speed"), std::nullopt, std::nullopt});
  auto resolved = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<AttemptInputs>(resolved));
  const CanonicalValue parameters(std::get<AttemptInputs>(resolved).parameters);
  EXPECT_EQ(*parameters.find_object_member("velocity_scale"), CanonicalValue(0.25));
}

}  // namespace
}  // namespace manyforge::program_engine::test
