// OD-499 (60) P8 (C7): the generated reader enforces the catalog's exclusive
// member groups (`mutually_exclusive` / `exactly_one`: at most one present).
// A collision rule with both `clearance_m` and `contact` was sent with its
// clearance only (run_starter.cpp Sent: clearance first, contact dropped).
// Now the JSON reader refuses it, and the run's capture of an L2 node
// (CaptureAttemptInputs, after params::FromTable) refuses it with the
// existing `program_capture_resolution_failed`.

#include "link_frame_support.hpp"
#include "value_test_support.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <gtest/gtest.h>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;
using Array = CanonicalValue::Array;

CanonicalValue Rule(const bool clearance, const bool contact) {
  Object rule{{"rule_id", Text("tip")},
              {"a", CanonicalValue(Array{CanonicalValue(Object{{"kind", Text("active_tcp_contact_bodies")}})})},
              {"b", CanonicalValue(Array{CanonicalValue(
                        Object{{"kind", Text("scene_object")}, {"scene_resource_id", Text("part.7")}})})}};
  if (contact)
    rule.emplace_back("contact", CanonicalValue(Object{}));
  if (clearance)
    rule.emplace_back("clearance_m", CanonicalValue(0.001));
  return CanonicalValue(std::move(rule));
}

Object Move(const bool clearance, const bool contact) {
  return {{"collision_rules", CanonicalValue(Array{Rule(clearance, contact)})}};
}

const link::NodeParameters kMove = *params::KindOf("motion.move_to_pose");

TEST(Od499P8, TheReaderRefusesBothMembersOfAnExclusiveGroup) {
  params::Parameters parameters;
  const auto problem = params::FromCanonicalValue(kMove, CanonicalValue(Move(true, true)), parameters);
  ASSERT_TRUE(problem.has_value());
  EXPECT_EQ(problem->code, params::ValueProblem::kExclusiveMembers);
  EXPECT_EQ(problem->member, "contact");  // the group's second present member
}

TEST(Od499P8, TheReaderTakesOneMemberOfAGroup) {
  params::Parameters parameters;
  EXPECT_FALSE(params::FromCanonicalValue(kMove, CanonicalValue(Move(true, false)), parameters).has_value());
  EXPECT_FALSE(params::FromCanonicalValue(kMove, CanonicalValue(Move(false, true)), parameters).has_value());
  EXPECT_FALSE(params::CheckGroups(parameters).has_value());
}

/// One table built from its JSON by the schema's reader (json_view).
class Built {
 public:
  Built(const std::string_view table, const CanonicalValue &json) {
    builder_.Finish(link::json_view::FromJson(builder_, link::json_view::TableIndex(table), json));
  }
  template <class Table>
  [[nodiscard]] const Table *as() const {
    return flatbuffers::GetRoot<Table>(builder_.GetBufferPointer());
  }

 private:
  flatbuffers::FlatBufferBuilder builder_;
};

/// A Program document (the wire form the Manager sends; its reader checks
/// no groups) whose tree is one move node (test_captured_program's form).
struct L2Node {
  explicit L2Node(const Object &parameters)
      : program("ProgramDocument",
                CanonicalValue(Object{
                    {"api_version", Text("manyforge.program.v5")},
                    {"program_revision", Text("sha256:" + std::string(64, '0'))},
                    {"program_profile", Text("manyforge-cell-v1")},
                    {"catalog", CanonicalValue(Object{{"api_version", Text("manyforge.node_catalog.v4")},
                                                      {"content_version", Text("5.2.0")}})},
                    {"tree", CanonicalValue(Object{{"node_id", Text("motion.move_to_pose")},
                                                   {"instance_id", Text("move")},
                                                   {"parameters", CanonicalValue(parameters)},
                                                   {"children", CanonicalValue(Array{})}})}})) {}
  [[nodiscard]] const link::ProgramDocument &document() const { return *program.as<link::ProgramDocument>(); }
  [[nodiscard]] const link::ProgramNode &node() const { return *document().tree(); }
  Built program;
};

TEST(Od499P8, TheRunsCaptureRefusesAnL2NodeThatBreaksAGroup) {
  const L2Node both(Move(true, true));
  const auto captured = CaptureAttemptInputs(both.node(), both.document());
  ASSERT_TRUE(std::holds_alternative<TypedError>(captured));
  const TypedError &error = std::get<TypedError>(captured);
  EXPECT_EQ(error.code(), core::error_codes::kProgramCaptureResolutionFailed);
  EXPECT_EQ(error.reason(), std::optional<ErrorReason>(ErrorReason::captured_program_unreadable));
  const auto *details = error.error().details_as_program_node();
  ASSERT_NE(details, nullptr);
  ASSERT_NE(details->problem(), nullptr);
  EXPECT_EQ(details->problem()->path()->string_view(), "move.parameters");
  EXPECT_EQ(details->problem()->problem(), link::ProblemKind::not_allowed);

  const L2Node one(Move(false, true));
  EXPECT_TRUE(std::holds_alternative<AttemptInputRequest>(
      CaptureAttemptInputs(one.node(), one.document())));
}

}  // namespace
}  // namespace manyforge::program_engine::test
