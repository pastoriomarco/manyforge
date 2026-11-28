// S2.8 pass 5, batch P2 (cycle part): reference tests of
// manyforge_behavior/tests/test_production_ports.py for the Program-scope Stop
// (the Kernel's `stop_program_run`), ported to the cycle owner's Reset, which
// is the engine's one sender of that request (cycle_owner.cpp, the Reset's
// Forced Program End; the run owner's publication fault sends the same
// request). The Python port's scope reads are the host's pushed run-scope
// facts here. A fake Manager and host answer by hand; no sleep.

#include "cycle_rig_support.hpp"

#include "manyforge_program_engine/request_keys.hpp"

namespace manyforge::program_engine::test {
namespace {

/// The Reset's request key (32 lowercase hex characters, so its Forced
/// Program End key part can be derived).
const std::string kResetKey = "40000000000000040000000000000009";

}  // namespace

// KEEP-AS-REFERENCE test_production_ports.py::test_program_scope_stop_is_one_exact_batch_without_operation_reads
// The Stop is one `stop_program_run` at the Reset's entry, carrying the
// request's key with its Forced Program End part and the run's id, and no
// reason; nothing follows it on the host link; the run's settlement sends no
// second Stop and the cycle returns to idle once the releases are answered.
TEST(ProgramScopeStopReference, AProgramScopeStopIsOneExactBatchWithoutOperationReads) {
  CycleRig rig;
  rig.Start();
  rig.Post(2U, "reset_cycle", {}, kResetKey);
  const std::vector<const el::Request *> stops = rig.Sent("stop_program_run");
  ASSERT_EQ(stops.size(), 1U);
  ASSERT_FALSE(rig.engine.host.sent.empty());
  EXPECT_EQ(rig.engine.host.sent.back().command, "stop_program_run");  // no read follows it
  EXPECT_EQ(rig.owner.state(), CycleState::kResetting);

  const CanonicalValue &request = Member(stops[0]->members, "request");
  ASSERT_TRUE(request.is_object());
  EXPECT_EQ(request.as_object().size(), 2U);  // request_context and program_run_id: no reason
  EXPECT_EQ(Member(request.as_object(), "program_run_id"), IntegerValue(1));
  const CanonicalValue &context = Member(request.as_object(), "request_context");
  ASSERT_TRUE(context.is_object());
  EXPECT_EQ(Member(context.as_object(), "request_key"), CanonicalValue(*WithKeyPart(kResetKey, 1)));
  EXPECT_EQ(Member(context.as_object(), "source_label"), CanonicalValue(std::string("manyforge_behavior")));

  // The settlement is the host's run end, not an operation sweep or a second Stop.
  rig.ProgramEnd();
  EXPECT_EQ(rig.Sent("stop_program_run").size(), 1U);
  rig.AnswerReleases();
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_program_scope_stop_reaches_kernel_before_first_task_is_retained
// A Stop with no operation task retained yet still reaches the host at
// once, with no submit; a Start that arrives while the Reset runs is
// refused and starts nothing. (The run here is the rig's wait leaf: it has
// no operation, so the "before the first task" state is the run's start.)
TEST(ProgramScopeStopReference, AStopBeforeTheFirstTaskReachesTheHostAtOnceAndNoStartFollows) {
  CycleRig rig;
  rig.Start();
  rig.Post(2U, "reset_cycle", {}, kResetKey);
  ASSERT_EQ(rig.Sent("stop_program_run").size(), 1U);
  EXPECT_TRUE(rig.Sent("submit").empty());  // no operation was ever submitted
  rig.Post(3U, "start_run", CycleRig::StartMembers(), "k-start-after-stop");
  ASSERT_FALSE(rig.replies.refused.empty());
  EXPECT_EQ(rig.replies.refused.back().first, 3U);
  EXPECT_EQ(rig.Sent("stop_program_run").size(), 1U);  // the refused Start sent nothing more
}

}  // namespace manyforge::program_engine::test
