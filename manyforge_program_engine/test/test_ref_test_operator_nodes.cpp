// S2.8: reference tests of manyforge_behavior/tests/test_operator_nodes.py
// ported to the engine's `motion.stop_groups` (S2.3; node_actions.cpp
// ControlAction). The others of the file are in test_node_actions.cpp and
// test_reference_ports.cpp. The reference's scope reads drop (D17): the
// selection Stop is one request whose result says it completed.

#include "node_action_test_support.hpp"

namespace manyforge::program_engine::test {
namespace {

/// The run's execution scope at `hold_revision` (every member, as the host
/// sends ProgramExecutionScope).
[[nodiscard]] CanonicalValue Scope(const std::int64_t hold_revision) {
  return Obj({{"schema_version", Text("manyforge.program_execution_scope.v4")},
              {"claim_generation", Int(3)},
              {"program_run_id", Int(7)},
              {"hold_revision", Int(hold_revision)},
              {"ready_node_indices", Arr({})},
              {"held_node_indices", Arr({})},
              {"stopping_node_indices", Arr({})},
              {"faulted_node_indices", Arr({})},
              {"selection_release_block_reason", CanonicalValue()},
              {"group_release_block_reasons", Arr({})},
              {"stopped_by", CanonicalValue()},
              {"rule_id", CanonicalValue()},
              {"program_held_nodes", Arr({})},
              {"frozen", Text("none")},
              {"frozen_by", CanonicalValue()},
              {"all_groups_held", Flag(false)}});
}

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
      JudgeAct(*action, context,
               AcceptedOf(context, stop,
                          {{"accepted",
                            Obj({{"schema_version", Text("manyforge.program_execution_selection.v4")},
                                 {"group_ids", Arr({Text("arm")})},
                                 {"selected_node_indices", Arr({Int(1)})},
                                 {"state", Scope(2)},
                                 {"stop", Obj({{"accepted_at_ns", Int(0)}, {"applied", Text("groups")},
                                               {"covered", Arr({})}, {"event_id", Int(1)},
                                               {"hold_revision", Int(2)}, {"program_run_id", Int(7)},
                                               {"replay_status", Text("accepted_new")},
                                               {"request_key", Text("stop-1")}, {"requested", Text("groups")},
                                               {"stale_diagnostics", Arr({})}, {"stale_total", Int(0)},
                                               {"widen_reason", Text("none")}})}})}}))
          .running());  // still stopping
  context.Keep(RunScopeFactKey(7U), "run_scope", {{"program_run_id", Int(7)}},
               {{"scope", Scope(2)},
                {"program_run_hold", CanonicalValue()},
                {"last_stop_event_id", CanonicalValue()},
                {"stop_progress_sequence", Int(1)}});
  EXPECT_TRUE(JudgeAct(*action, context, ResultOf(context, stop)).succeeded());
  EXPECT_EQ(context.sent.size(), 1U);
}

}  // namespace
}  // namespace manyforge::program_engine::test
