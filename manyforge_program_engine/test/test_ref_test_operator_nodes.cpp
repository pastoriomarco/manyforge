// S2.8: reference tests of manyforge_behavior/tests/test_operator_nodes.py
// ported to the engine's `motion.stop_groups` (S2.3; node_actions.cpp
// ControlAction). The others of the file are in test_node_actions.cpp and
// test_reference_ports.cpp. The reference's scope reads drop (D17): the
// selection Stop is one request whose result says it completed.

#include "node_action_test_support.hpp"

namespace manyforge::program_engine::test {
namespace {

// KEEP-AS-REFERENCE test_operator_nodes.py::test_stop_motion_groups_succeeds_once_its_stop_has_completed:
// the Stop of the named groups is requested once; accepted is not done;
// the node succeeds once the Stop completed.
TEST(StopMotionGroupsReference, SucceedsOnceItsStopHasCompleted) {
  Rig rig;
  auto action = rig.Make("motion.stop_groups", {{"groups", Arr({Text("arm")})}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "stop_program_selection");
  EXPECT_EQ(Member(Member(context.Last().members, "request").as_object(), "group_ids"), Arr({Text("arm")}));
  // The run is the selection's (`program_stop_request()[0]`): today's
  // members carry the selection as the command's `request`.
  EXPECT_EQ(Member(Member(context.Last().members, "request").as_object(), "program_run_id"), Int(7));
  const RequestRef stop = context.LastRef();
  EXPECT_TRUE(
      action
          ->Resume(context, AcceptedOf(stop, {{"accepted", Obj({{"group_ids", Arr({Text("arm")})},
                                                                {"selected_node_indices", Arr({Int(1)})},
                                                                {"state", Obj({{"hold_revision", Int(2)}})}})}}))
          .running());  // still stopping
  context.facts[MakeFactKey(std::string(el::kFactRunScope), {{"program_run_id", Int(7)}})] = {
      {"scope", Obj({{"hold_revision", Int(2)}, {"stopping_node_indices", Arr({})},
                     {"faulted_node_indices", Arr({})}})}};
  EXPECT_TRUE(action->Resume(context, ResultOf(stop, {})).succeeded());
  EXPECT_EQ(context.sent.size(), 1U);
}

}  // namespace
}  // namespace manyforge::program_engine::test
