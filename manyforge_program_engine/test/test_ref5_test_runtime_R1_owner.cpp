// S2.8 pass 5 (batch R1): reference tests of
// manyforge_program_runner/tests/test_runtime.py that need the run owner rig
// (a carried-object loss while the run stops) or the stored-values register
// (a terminal loss kept for the next run). Kept apart from the cycle rig's
// file: the two rigs' helpers collide in one translation unit.

#include "owner_rig_support.hpp"
#include "ref_register_support.hpp"

namespace manyforge::program_engine::test {
namespace {

// KEEP-AS-REFERENCE test_runtime.py::test_loss_writes_during_stopping_and_terminal_until_reset
// (the stopping part only): a carried-object loss that arrives while the
// run is stopped sets its captured key once. The rig's Stop leaves the run
// held (the closest state the rig reaches); the terminal and the Reset's
// retirement of the binding are not ported (the rig does not Reset a run).
TEST(RuntimeReference, ACarriedObjectLossArrivingWhileTheRunStopsSetsItsKey) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {{"arm/gripper", "part_lost"}});
  rig.OperatorStop({"arm_move", "tool_move"}, 2U);
  rig.engine.PostFact(std::string(el::kFactSystemValue),
                      {{"kind", Text("grasp_lost")},
                       {"target", Obj({{"component_id", Text("arm")}, {"command_target_id", Text("gripper")}})}},
                      {{"object", Text("part")}, {"sequence", IntegerValue(1)}});
  rig.engine.Settle();
  EXPECT_EQ(std::get<CanonicalValue>(rig.rig.store->Read("part_lost")), CanonicalValue(true));
}

class TerminalLossRegister : public RegisterDirectory {};

// KEEP-AS-REFERENCE test_runtime.py::test_terminal_carried_loss_restores_from_persistent_register_for_next_run
// (the register part): a loss written to a persistent key by the run's
// grasp-lost source is stored in the register and restored for the next run
// of the same project (the reopened register, as after a restart).
TEST_F(TerminalLossRegister, ATerminalLossIsStoredAndRestoredForTheNextRun) {
  const auto program = Program({Persistent("part_lost", "bool", CanonicalValue(false))});
  const std::string project = "/projects/terminal-loss-persistence.scenario";
  RegisterEditIdentity grasp;
  grasp.source_label = "grasp_lost";
  grasp.program_run_id = RunId{1};
  {
    auto registry = Open();
    ASSERT_NE(registry, nullptr);
    const CommittedActivation activation{"sha256:" + std::string(64U, 'c'), project, program, 1U};
    ASSERT_EQ(registry->Reconcile(activation).outcome, ReconcileOutcome::kReconciled);
    ASSERT_FALSE(registry->Commit(project, *program->Find("part_lost"), CanonicalValue(true), grasp));
  }
  auto reopened = Open();
  ASSERT_NE(reopened, nullptr);
  EXPECT_EQ(reopened->Restore(project, *program), (KeyValues{{"part_lost", CanonicalValue(true)}}));
}

}  // namespace
}  // namespace manyforge::program_engine::test
