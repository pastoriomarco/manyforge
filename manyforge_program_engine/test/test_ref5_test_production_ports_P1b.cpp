// S2.8 pass 5, batch P1 (Round 2): reference tests of
// manyforge_behavior/tests/test_production_ports.py (the Stop, reset and
// recovery controls, the native queries, a lost admission reply), ported on
// the engine's control, query and motion nodes (node_actions.cpp) and on the
// cycle owner's Reset (cycle_rig_support.hpp). The Python port's own state
// (the observed operation, its task table, the Program-run scope fence) has
// no engine counterpart: the engine's node waits for its pushed reply, and
// the Reset is one cycle command. Where the runner's expectation is not the
// engine's behaviour, the test states the runner's expectation anyway and
// the report names the engine source (divergence).

#include "cycle_rig_support.hpp"

#include <string>

namespace manyforge::program_engine::test {
namespace {


// --- Reset of the Program cycle (cycle_owner.cpp Reset). ---

// KEEP-AS-REFERENCE test_production_ports.py::test_uncontained_stop_reset_completes_after_intervention_is_retired
// Partial: the Reset completes once the run has ended after a Program Stop
// that left a node faulted (the run ends stopped with the Stop's failure,
// reason program_run_stop_failed: run_owner.cpp). Omitted: the Python's
// observed UNKNOWN state and its "no release halt" check, which have no engine
// counterpart (the engine releases the run through close_run).
TEST(CycleResetReference, AResetCompletesAfterAFaultedForcedEnd) {
  CycleRig rig;
  rig.Start();
  rig.Post(2U, "reset_cycle", {}, "k-reset");
  EXPECT_EQ(rig.owner.state(), CycleState::kResetting);
  ASSERT_NE(rig.Last("stop_program_run"), nullptr);
  const CanonicalValue none(CanonicalValue::Array{});
  // The forced end: node 0 faulted, nothing stopping; the run ends.
  rig.engine.PostFact(std::string(el::kFactRunScope), {{"program_run_id", IntegerValue(1)}},
                      {{"scope", CanonicalValue(Object{{"hold_revision", IntegerValue(2)},
                                                       {"held_node_indices", none},
                                                       {"stopping_node_indices", none},
                                                       {"faulted_node_indices", CanonicalValue(CanonicalValue::Array{IntegerValue(0)})},
                                                       {"ready_node_indices", none}})},
                       {"program_run_hold", CanonicalValue(Object{{"frozen", Text("program_end")}})}});
  rig.engine.Settle();
  rig.AnswerReleases();
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
}

}  // namespace
}  // namespace manyforge::program_engine::test
