// OD-499 (60) P5 (C19, OD-491): the parameter reader's unknown-member problem
// names the member (it was `Problem{kUnknownMember, {}}`).

#include "manyforge_program_engine/attempt_inputs.hpp"

#include <gtest/gtest.h>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

TEST(Od499P5, AnUnknownParameterIsNamed) {
  params::Parameters parameters;
  const auto problem = params::FromCanonicalValue(*params::KindOf("timer"),
                                                  CanonicalValue(Object{{"duraton_s", CanonicalValue(1.0)}}), parameters);
  ASSERT_TRUE(problem.has_value());
  EXPECT_EQ(problem->code, params::ValueProblem::kUnknownMember);
  EXPECT_EQ(problem->member, "duraton_s");
}

TEST(Od499P5, AnUnknownNestedMemberIsNamed) {
  params::Parameters parameters;
  const auto problem = params::FromCanonicalValue(
      *params::KindOf("motion.move_to_pose"),
      CanonicalValue(Object{{"target", CanonicalValue(Object{{"component_id", CanonicalValue(std::string("robot"))},
                                                             {"command_target_id", CanonicalValue(std::string("arm"))},
                                                             {"role", CanonicalValue(std::string("x"))}})}}),
      parameters);
  ASSERT_TRUE(problem.has_value());
  EXPECT_EQ(problem->code, params::ValueProblem::kUnknownMember);
  EXPECT_EQ(problem->member, "role");
}

}  // namespace
}  // namespace manyforge::program_engine::test
