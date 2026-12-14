// S2.8: reference test ported after its slice (PHASE0-TEST-INVENTORY.md,
// area "Blackboard, keys and values"):
// manyforge_behavior/tests/test_value_path.py::test_values_are_read_and_replaced_at_a_path,
// on the engine's use of value paths (attempt_inputs.cpp `Replaced`: a value
// source replaces the value at its path inside the authored parameter). The
// grammar's three conformance tests are manyforge_deployment's
// test_program_value_path.cpp (ProgramValuePathTest.*).

#include "value_test_support.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"

#include <manyforge_deployment/program_value_path.hpp>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;
using Array = CanonicalValue::Array;

/// OD-493: the parameters are typed (the catalog defaults, then `literals`).
AttemptInputRequest Request(const std::string &node_id, Object literals) {
  AttemptInputRequest request;
  request.kind = params::KindOf(node_id).value_or(link::NodeParameters::NONE);
  request.node_instance_id = "node";
  if (const auto problem =
          params::FromCanonicalValue(request.kind, CanonicalValue(std::move(literals)), request.parameters))
    ADD_FAILURE() << node_id << " parameters refused at `" << problem->member << "`";
  return request;
}

CanonicalValue Goal() {
  return CanonicalValue(Object{
      {"position_m", CanonicalValue(Array{CanonicalValue(0.1), CanonicalValue(0.2), CanonicalValue(0.3)})},
      {"orientation", CanonicalValue(Object{{"rpy_deg", CanonicalValue(Array{Int(0), Int(0), Int(90)})}})},
  });
}

/// `node_id`'s parameters (`literals`) with `path` sourced from blackboard
/// key `key` (of Program value type `type`), its path compiled as at capture.
/// A path that does not compile is refused at capture (CaptureAttemptInputs:
/// program_capture_resolution_failed), never resolved.
std::variant<AttemptInputs, NodeFailure> Resolve(const ValueStore &store, const std::string &node_id,
                                                 Object literals, const std::string &path, const std::string &key,
                                                 const link::ProgramValueType type) {
  AttemptInputRequest request = Request(node_id, std::move(literals));
  const auto segments = deployment::parse_value_path(path);
  auto compiled = CompileValuePath(request.kind, segments);
  if (!compiled.has_value()) {
    // The capture's refusal for a path that names no parameter member
    // (attempt_inputs.cpp `Unresolved`: the program_node arm's problem).
    const std::string where = request.node_instance_id + ".value_sources." + path;
    link::ValidationProblemIn problem;
    problem.path = where;
    problem.problem = ProblemKind::unknown_reference;
    link::ErrorDetailsProgramNodeIn details;
    details.problem = &problem;
    return TypedError::Encode(codes::kProgramCaptureResolutionFailed, ErrorReason::captured_program_unreadable,
                              details);
  }
  SourcedParameter source;
  source.path = path;
  source.target = std::move(*compiled);
  source.parameter = *ParameterIndex(request.kind, std::get<std::string>(segments.front()));
  source.kind = SourceKind::kBlackboardKey;
  source.reference = key;
  source.value_type = type;
  request.value_sources.push_back(std::move(source));
  return ResolveAttemptInputs(store, CatalogParameterRules::Build(), request);
}
std::variant<AttemptInputs, NodeFailure> Resolve(const ValueStore &store, const std::string &path,
                                                 const std::string &key, const link::ProgramValueType type) {
  return Resolve(store, "motion.move_to_pose", {{"goal", Goal()}}, path, key, type);
}

const CanonicalValue &Parameter(const std::variant<AttemptInputs, NodeFailure> &resolved, const std::string &id) {
  static CanonicalValue kept;
  if (!std::holds_alternative<AttemptInputs>(resolved)) {
    ADD_FAILURE() << "refused: " << ErrorJson(std::get<NodeFailure>(resolved));
    kept = CanonicalValue();
    return kept;
  }
  kept = Member(params::ToCanonicalValue(std::get<AttemptInputs>(resolved).parameters).as_object(), id);
  return kept;
}

// KEEP-AS-REFERENCE test_value_path.py::test_values_are_read_and_replaced_at_a_path
// (the replacement half; reading a value at a path and `path_covers` have no
// engine function of their own: a field source reads one field,
// AttemptInputs.AFieldSourceReadsOneFieldAndAnAbsentFieldIsMissing).
TEST(ValuePathReference, ValuesAreReplacedAtAPath) {
  auto store = OpenStore(Program({Key("z", "float64", KeyAccess::kReadWrite, CanonicalValue(-0.1)),
                                  Key("seven", "int64", KeyAccess::kReadWrite, Int(7)),
                                  Key("text", "string", KeyAccess::kReadWrite, Text("a"))}));
  using Type = link::ProgramValueType;
  // goal.position_m[2] replaced: the rest of the goal is kept.
  const auto replaced = Resolve(*store, "goal.position_m[2]", "z", Type::float64);
  EXPECT_EQ(Member(Parameter(replaced, "goal").as_object(), "position_m"),
            CanonicalValue(Array{CanonicalValue(0.1), CanonicalValue(0.2), CanonicalValue(-0.1)}));
  // The whole parameter replaced. OD-493: the parameters are typed by the
  // build's catalog (0.4.2's case replaced the goal with an int under a
  // permissive stub catalog, which a typed MotionPose cannot hold), so the
  // whole-parameter replacement uses an int64 parameter: repeat.num_cycles.
  EXPECT_EQ(Parameter(Resolve(*store, "repeat", {}, "num_cycles", "seven", Type::int64), "num_cycles"), Int(7));
  // A final name adds an absent entry to an object (OD-493: the typed
  // template_variables map of assistant.query_model).
  EXPECT_EQ(Parameter(Resolve(*store, "assistant.query_model", {{"template_variables", CanonicalValue(Object{})}},
                              "template_variables.text", "text", Type::string_),
                      "template_variables"),
            CanonicalValue(Object{{"text", Text("a")}}));
  // An index beyond the list names no value: refused, never padded.
  EXPECT_TRUE(std::holds_alternative<NodeFailure>(Resolve(*store, "goal.position_m[3]", "z", Type::float64)));
  // A name inside a value that does not have it, not at the end: refused.
  EXPECT_TRUE(std::holds_alternative<NodeFailure>(Resolve(*store, "goal.orientation.xyzw[0]", "z", Type::float64)));
}

}  // namespace
}  // namespace manyforge::program_engine::test
