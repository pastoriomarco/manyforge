// S2.8 reference port: manyforge_behavior/tests/test_dynamic_motion_defaults.py
// (decision Q1.2-b). A velocity scale read from a blackboard key resolves into
// the move's inputs when it is within the Program's ceiling. The ceiling
// refusal is in test_attempt_inputs.cpp; the out-of-range cases of the Python
// file are the catalog's value check (CatalogParameterRules::Check, a schema
// fixture the attempt-inputs rig does not carry), so they are not ported here
// (see the S2.8 report).

#include "value_test_support.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"

#include <manyforge_deployment/program_value_path.hpp>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

/// OD-493: the rules are the build's own catalog; the parameters are typed:
/// the catalog defaults, then `literals`, as the captured Program reads them.
AttemptInputRequest Request(const std::string &node_id, std::string instance, Object literals = {}) {
  AttemptInputRequest request;
  request.kind = params::KindOf(node_id).value_or(link::NodeParameters::NONE);
  request.node_instance_id = std::move(instance);
  if (const auto problem =
          params::FromCanonicalValue(request.kind, CanonicalValue(std::move(literals)), request.parameters))
    ADD_FAILURE() << node_id << " parameters refused at `" << problem->member << "`";
  return request;
}

/// A `blackboard_key` value source of `request`, its path compiled as at
/// capture (CaptureAttemptInputs) with the key's declared type.
SourcedParameter FromKey(const AttemptInputRequest &request, const std::string &path, std::string key,
                         const std::optional<link::ProgramValueType> type = std::nullopt) {
  const auto segments = deployment::parse_value_path(path);
  SourcedParameter source;
  source.path = path;
  if (auto compiled = CompileValuePath(request.kind, segments))
    source.target = std::move(*compiled);
  else
    ADD_FAILURE() << "the path " << path << " names no parameter member";
  source.parameter = ParameterIndex(request.kind, std::get<std::string>(segments.front())).value_or(0U);
  source.kind = SourceKind::kBlackboardKey;
  source.reference = std::move(key);
  source.value_type = type;
  return source;
}

// KEEP-AS-REFERENCE test_dynamic_motion_defaults.py::test_a_valid_dynamic_speed_resolves_for_the_move
TEST(DynamicMotionDefaults, AValidDynamicSpeedResolvesForTheMove) {
  auto store = OpenStore(Program(
      {Key("speed", "float64", KeyAccess::kReadWrite, CanonicalValue(0.25))},
      {ParameterDeclaration{"velocity_scale", "float64", CanonicalValue(0.4)}}));
  const CatalogParameterRules &catalog = CatalogParameterRules::Build();
  // The goal literal is not read here: OD-493 types literals at load and
  // checks only sourced values at the attempt (an empty goal object is no
  // motion_pose and cannot be authored).
  AttemptInputRequest request = Request("motion.move_to_pose", "move_to_pick_approach");
  request.value_sources.push_back(FromKey(request, "velocity_scale", "speed", link::ProgramValueType::float64));
  auto resolved = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<AttemptInputs>(resolved));
  const CanonicalValue parameters = params::ToCanonicalValue(std::get<AttemptInputs>(resolved).parameters);
  EXPECT_EQ(*parameters.find_object_member("velocity_scale"), CanonicalValue(0.25));
}

}  // namespace
}  // namespace manyforge::program_engine::test
