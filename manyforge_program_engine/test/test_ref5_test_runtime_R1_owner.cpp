// S2.8 pass 5 (batch R1): reference tests of
// manyforge_program_runner/tests/test_runtime.py that need the run owner rig
// (a carried-object loss while the run stops) or the stored-values register
// (a terminal loss kept for the next run). Kept apart from the cycle rig's
// file: the two rigs' helpers collide in one translation unit.

#include "owner_rig_support.hpp"
#include "ref_register_support.hpp"
#include "typed_values_support.hpp"

#include <set>

namespace manyforge::program_engine::test {
namespace {

/// The host's `accepted` of the rig's request `request` (its arm's value
/// completed to the schema): the operation's F4 follows it (EventLoop::Admit).
void Accept(OwnerRig &rig, const std::uint64_t request) {
  const SentRequest *sent = rig.engine.host.Find(request);
  ASSERT_NE(sent, nullptr);
  const std::string arm = AnswerArm(sent->arm);
  Deliver(rig.engine.loop,
          AcceptedOf(RequestRef{LinkId::kExecutionHost, request}, arm,
                     completion::Completed(completion::ArmTable(LinkPrefix(LinkId::kExecutionHost) + "Accepted", arm),
                                           {})));
  rig.engine.Settle();
}

/// The F4 of an operator-stopped operation as OwnerRig::Assessment posts it
/// ("stopped", `ordinary_operator_stop`, Stop event 3, cleanup ended), the
/// operation still bound (`resident`).
void StopAssessment(OwnerRig &rig, const std::uint64_t request) {
  const auto id = IntegerValue(static_cast<std::int64_t>(request));
  PostFact(rig.engine, "operation_assessment", {{"request_id", id}},
           {{"operation", Obj({{"state", Text("stopped")},
                               {"stop_event_id", IntegerValue(3)},
                               {"operation_id", id},
                               {"operation_revision", IntegerValue(2)},
                               {"participants", Arr({Obj({{"state", Text("stopped")},
                                                         {"resources", Arr({Text("arm")})},
                                                         {"terminal_fact",
                                                          Obj({{"kind", Text("preempted_by_addressed_stop")},
                                                               {"effect", Text("effect_settled")}})}})})}})},
            {"operation_id", id},
            {"recovery_assessment", Obj({{"recovery_class", Text("ordinary_operator_stop")},
                                         {"status", Text("action_required")},
                                         {"reason_code", Text("")},
                                         {"stop_event_id", IntegerValue(3)},
                                         {"assessment_revision", IntegerValue(2)},
                                         {"control_command_epoch", IntegerValue(1)},
                                         {"execution_id", IntegerValue(9)},
                                         {"execution_state", Text("Stopped")},
                                         {"allowed_actions", Arr({Text("replan_from_stopped_state")})}})},
            {"recovery_participants", Arr({})},
            {"resident", Flag(true)}});
  rig.engine.Settle();
}

/// An operator Stop of `nodes`, settled (OwnerRig::OperatorStop with the
/// submits accepted first and the interrupted results completed to the
/// schema).
void OperatorStop(OwnerRig &rig, const std::set<std::string> &nodes, const std::uint64_t revision) {
  for (const auto &node : nodes)
    Accept(rig, rig.Submit(node));
  rig.Scope(nodes, nodes, revision);
  for (const auto &node : nodes)
    StopAssessment(rig, rig.Submit(node));
  for (const auto &node : nodes) {
    const SentRequest *sent = rig.engine.host.Find(rig.Submit(node));
    ASSERT_NE(sent, nullptr);
    rig.Result(sent->request_id,
               completion::Completed(completion::ArmTable(LinkPrefix(LinkId::kExecutionHost) + "Result", sent->arm),
                                     {{"outcome", Text("interrupted")}}));
  }
  rig.Scope(nodes, {}, revision);
}

// KEEP-AS-REFERENCE test_runtime.py::test_loss_writes_during_stopping_and_terminal_until_reset
// (the stopping part only): a carried-object loss that arrives while the
// run is stopped sets its captured key once. The rig's Stop leaves the run
// held (the closest state the rig reaches); the terminal and the Reset's
// retirement of the binding are not ported (the rig does not Reset a run).
TEST(RuntimeReference, ACarriedObjectLossArrivingWhileTheRunStopsSetsItsKey) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {{"arm/gripper", "part_lost"}});
  OperatorStop(rig, {"arm_move", "tool_move"}, 2U);
  PostFact(rig.engine, "system_value",
                      {{"kind", Text("grasp_lost")},
                       {"target", Obj({{"component_id", Text("arm")}, {"command_target_id", Text("gripper")}})}},
                      {{"object", Text("part")}, {"sequence", Text("1")}});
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
