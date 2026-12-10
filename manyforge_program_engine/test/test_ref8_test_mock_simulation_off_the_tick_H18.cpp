// S2.8 Round H, batch H18: ports of manyforge_behavior/tests/test_mock_simulation_off_the_tick.py
// (rows 186-191). Ported here: 191 in part (a Start refused by the Stop's fence before admission
// is held, recorded once at the held revision, and keeps waiting while the Stop still holds the
// node). Rows 186-189 (the END of a stopped node, the unconfirmed END, the answered END, the ended
// tree's statuses) have no engine counterpart: the host owns every Mock END. Row 190 (the pending
// stop settlement's scope read) has no counterpart: the engine reads no scope, the Stop's facts are
// pushed (D17). The classification is in the H18 report.

#include "owner_rig_support.hpp"

#include <optional>

namespace manyforge::program_engine::test {
namespace {

// KEEP-AS-REFERENCE test_mock_simulation_off_the_tick.py::test_a_hold_before_admission_reads_the_scope_off_the_tick_and_keeps_waiting
// (the keeps-waiting part): the Stop holds `arm_move` at revision 2 and the Start is refused by its fence,
// so the node is held before admission and recorded once; a re-pushed scope that still holds it at that
// revision records nothing more and never fails it. The off-tick scope read is not ported (D17: no read).
TEST(MockSimulationOffTheTickH18, AHoldBeforeAdmissionKeepsWaitingWhileTheStopStillHoldsIt) {
  OwnerRig rig;
  rig.Scope({"arm_move"}, {}, 2U);  // The Stop holds the node (the reference's held {"node"} at revision 2).
  rig.Refuse(rig.Submit("arm_move"), "program_node_stop_fence_active");
  const auto *hold = rig.Hold("arm_move");
  ASSERT_NE(hold, nullptr);
  EXPECT_EQ(hold->outcome.kind, StopOutcomeKind::kHoldAdmission);
  EXPECT_EQ(hold->outcome.hold_revision, std::optional<std::uint64_t>(2U));
  const auto first = *hold;
  rig.Scope({"arm_move"}, {}, 2U);  // Still held at the same revision: still waiting, nothing more recorded.
  hold = rig.Hold("arm_move");
  ASSERT_NE(hold, nullptr);
  EXPECT_EQ(hold->outcome.kind, StopOutcomeKind::kHoldAdmission);
  EXPECT_EQ(hold->outcome.hold_revision, first.outcome.hold_revision);
  EXPECT_EQ(hold->node_attempt_id, first.node_attempt_id);
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "waiting");
}

}  // namespace
}  // namespace manyforge::program_engine::test
