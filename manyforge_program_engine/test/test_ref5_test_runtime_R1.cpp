// S2.8 pass 5 (batch R1): reference test of
// manyforge_program_runner/tests/test_runtime.py on the cycle owner rig.
// One engine divergence (see its comment); the rest of the batch is in
// test_ref5_test_runtime_R1_owner.cpp (the run owner rig and the register).

#include "cycle_rig_support.hpp"

namespace manyforge::program_engine::test {
namespace {

// KEEP-AS-REFERENCE test_runtime.py::test_recovery_fences_join_program_and_execution_owner_contracts
// (the refusal part): the runner's `_run_recovery_fences` refuses the start
// when the owners' identity is not exact (its graph revision is not the
// Applied one), so the start fails after its claim and needs a Reset.
// The execution identity is the start's targets read (the runner's
// `kernel.identity()`): one naming another graph fails the start after the
// claim with `program_run_recovery_fence_unavailable` (cycle_owner.cpp Opened).
TEST(RuntimeReference, ARecoveryIdentityThatDoesNotMatchTheAppliedGraphRefusesTheStart) {
  CycleRig rig;
  rig.Post(1U, "start_run", CycleRig::StartMembers(), "k-start");
  rig.AnswerSelection();
  rig.AnswerManager(CycleRig::Environment());
  rig.AnswerManager({{"read", Text("run_readiness")},
                     {"value", CanonicalValue(Object{{"can_execute", CanonicalValue(true)}})}});
  Object targets = CycleRig::Targets(true);
  for (auto &[name, value] : targets)
    if (name == "identity")
      value = CanonicalValue(Object{{"active_publication_generation", IntegerValue(5)},
                                    {"retained_bundle_id", Text("bundle")},
                                    {"graph_revision", Text("graph-other")}});
  rig.AnswerHost("targets", targets);
  rig.AnswerHost("cell_admission_acquire", rig.StartClaim());
  rig.AnswerManager(CycleRig::Applied());  // the re-read after the claim
  rig.AnswerHost("open_run", {});
  EXPECT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  const Object frame = FrameOf(rig.owner);
  const auto &failure = Member(frame, "failure").as_object();
  EXPECT_EQ(Member(failure, "code"), Text("program_run_started_then_failed"));
  // The start's refusal, typed, as the failure's cause (C18).
  const auto &cause = Member(failure, "cause").as_object();
  EXPECT_EQ(Member(cause, "code"), Text("program_run_recovery_fence_unavailable"));
}

}  // namespace
}  // namespace manyforge::program_engine::test
