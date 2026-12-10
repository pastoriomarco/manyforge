// OD-470 (bg) 111, end to end on the real loop with the real node action: a
// subject the host pushed at its install, before the engine declared it, is
// not kept (B4); the declaration's read of current values (`current_facts`:
// the host sends the held fact, then its result) gives it its value, so a
// gripper wait_for_status whose state is already met succeeds at once, as in
// 0.4.1 (which kept every pushed subject). The declaration and its read
// themselves: test_cycle_owner.cpp CycleBetweenRuns.SubjectsDeclared...

#include "real_producer_fixtures.hpp"
#include "ref_request_tree_support.hpp"
#include "typed_values_support.hpp"

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

/// The gripper status value as the host's producer writes it, in `state`.
[[nodiscard]] Object Status(const std::string &state) {
  return test_fixtures::L1FixtureValue("gripper_status_pending", {{"state", Text(state)}});
}

TEST(DeclaredSubjects, AStatusPushedBeforeTheDeclarationIsSeenByAWaitAlreadyMet) {
  RequestTree tree;
  const Object subject{{"component_id", Text("gripper")}, {"command_target_id", Text("jaw")}};
  const FactKey key = GripperStatusFactKey("gripper", "jaw");
  // The host's install push, before any declaration: not kept (B4).
  tree.engine.PostFact("gripper_status", subject, Status("idle"));
  EXPECT_EQ(tree.engine.loop.LatestFact(key), nullptr);
  // The Apply notice declares it; the host answers the current-values read
  // with the fact it holds (then its result, which carries no further work).
  tree.engine.Declare({{link::L1Fact::gripper_status, link::SystemValueSubject::NONE, "gripper", "jaw", std::nullopt}});
  tree.engine.PostFact("gripper_status", subject, Status("idle"));
  ASSERT_NE(tree.engine.loop.LatestFact(key), nullptr);
  const NodeSpec wait = tree.Node("w", "gripper.wait_for_status",
                                  {{"target", Target("gripper", "jaw")},
                                   {"expected_state", Text("idle")},
                                   {"timeout_s", Num(5.0)}});
  const ::manyforge::program_engine::Run &run = tree.Open(wait);
  ASSERT_TRUE(run.tree_end().has_value());
  EXPECT_EQ(*run.tree_end(), TreeEnd::kSucceeded);
}

}  // namespace
}  // namespace manyforge::program_engine::test
