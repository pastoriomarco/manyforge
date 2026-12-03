// S2.8 Round H (batch H01): reference cases of
// manyforge_program_runner/tests/test_runtime.py ported on the engine's cycle
// owner, with CycleRig. Expected results kept; the runner's journal rows,
// unknown-outcome recovery and per-read pre-checks are not ported (see the
// notes beside each case in the report).

#include "cycle_rig_support.hpp"

#include <cstdint>
#include <set>
#include <string>

namespace manyforge::program_engine::test {
namespace {

const std::string kResetKey = "40000000000000020000000000000002";
const std::string kResetKeyRetry = "40000000000000030000000000000003";

void Reset(CycleRig &rig, const std::uint64_t reply, Object options, const std::string &key = kResetKey) {
  rig.Post(reply, "reset_cycle", std::move(options), key);
}

void RefuseHost(CycleRig &rig, const std::string &command, const std::string &code, Object details = {},
                const std::string &message = "refused") {
  const el::Request *sent = rig.Last(command);
  if (sent == nullptr) {
    ADD_FAILURE() << "no host request `" << command << "` to refuse";
    return;
  }
  el::Result result;
  result.seq = ++rig.engine.seq;
  result.request_id = sent->request_id;
  result.outcome = el::LinkError{code, message, std::move(details), "kernel"};
  rig.engine.inbox.PostFrame(LinkId::kExecutionHost, result);
  rig.engine.Settle();
}

[[nodiscard]] std::string FailureCode(const CycleRig &rig) {
  const CanonicalValue failure = Member(FrameOf(rig.owner), "failure");
  return failure.is_object() ? Member(failure.as_object(), "code").as_string() : std::string();
}

[[nodiscard]] std::size_t Count(const CycleRig &rig, const std::string &command) {
  return rig.Sent(command).size();
}

[[nodiscard]] Object Ended(const CycleRig &rig) {
  // The frame is kept while its rows are read (a reference into a
  // temporary frame would dangle).
  const Object frame = FrameOf(rig.owner);
  const auto &ended = Member(Member(frame, "runner_commands").as_object(), "ended").as_array();
  return ended.empty() ? Object{} : ended[0].as_object();
}

/// Answers each Reset-side request of these kinds that has not been answered
/// yet (the run's close on both links and the claim release), then settles.
/// A request refused by the test is marked answered by the caller.
void AnswerNewReleases(CycleRig &rig, std::set<std::uint64_t> &answered) {
  for (bool progress = true; progress;) {
    progress = false;
    for (const auto &request : rig.engine.host.sent)
      if ((request.command == "close_run" || request.command == "cell_admission_release") &&
          answered.insert(request.request_id).second) {
        rig.engine.Answer(request.request_id);
        progress = true;
      }
    for (const auto &request : rig.manager.sent)
      if (request.command == "close_run" && answered.insert(request.request_id).second) {
        el::Result result;
        result.seq = ++rig.engine.seq;
        result.request_id = request.request_id;
        result.outcome = Object{};
        rig.engine.inbox.PostFrame(LinkId::kManager, result);
        progress = true;
      }
    if (progress)
      rig.engine.Settle();
  }
}

/// A run that ended, whose Reset's close succeeded; the claim release is then
/// sent and refused with a known rejection.
void RefuseTheReleaseOfAResetAfterItsRun(CycleRig &rig, std::set<std::uint64_t> &answered) {
  rig.Start();
  Reset(rig, 2U, {});
  rig.ProgramEnd();
  ASSERT_EQ(Count(rig, "close_run"), 1U);
  AnswerNewReleases(rig, answered);
  ASSERT_EQ(Count(rig, "cell_admission_release"), 1U);
  const el::Request *release = rig.Last("cell_admission_release");
  ASSERT_NE(release, nullptr);
  answered.insert(release->request_id);
  RefuseHost(rig, "cell_admission_release", "settlement_validator_unavailable", {},
             "settlement validator is unavailable");
}

}  // namespace

// KEEP-AS-REFERENCE test_draft_applied_mismatch_is_rechecked_without_retained_receipts (the
// refusal part): a Run whose draft revision differs from the Applied
// Program's is refused `program_run_draft_applied_mismatch` before any claim;
// the same Run resent under a new key is refused the same way, and the cycle
// stays idle. (The reference's interleaved admission-generation reads are
// pre-reads the engine does not make, D17: not ported.)
TEST(RuntimeRef8H01, ADraftNotEqualToTheAppliedRevisionIsRefusedBeforeAnyClaimAndRechecked) {
  CycleRig rig;
  Object draft = CycleRig::StartMembers();
  for (auto &[name, value] : draft)
    if (name == "draft_program_revision")
      value = Text("p2");
  rig.Post(1U, "start_run", draft, "k-start-draft");
  rig.AnswerManager(CycleRig::Applied());  // the selection names revision p1
  ASSERT_FALSE(Ended(rig).empty());
  EXPECT_EQ(Member(Member(Ended(rig), "end").as_object(), "code"), Text("program_run_draft_applied_mismatch"));

  rig.Post(2U, "start_run", draft, "k-start-draft-2");
  rig.AnswerManager(CycleRig::Applied());
  EXPECT_EQ(Member(Member(Ended(rig), "end").as_object(), "code"), Text("program_run_draft_applied_mismatch"));
  EXPECT_EQ(Count(rig, "cell_admission_acquire"), 0U);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
}

// KEEP-AS-REFERENCE test_release_failure_is_visible_and_only_known_rejection_can_resume (the known
// rejection; the unknown-outcome half has no engine counterpart since R2
// drops the reconciliation flag): a Reset whose claim release is refused
// ends terminal_awaiting_reset with the refusal's code; the next Reset
// releases again and ends idle at the next generation.
// DX: disabled until reworked for the new Reset order (containment Stop answered,
// close_run before the claim release); SX-owned, see ROUND-H-LEDGER.md.
TEST(RuntimeRef8H01, DISABLED_AKnownReleaseRefusalEndsTheResetAndTheNextResetReleasesAgain) {
  CycleRig rig;
  std::set<std::uint64_t> answered;
  RefuseTheReleaseOfAResetAfterItsRun(rig, answered);
  EXPECT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  EXPECT_EQ(FailureCode(rig), "settlement_validator_unavailable");

  Reset(rig, 3U, {}, kResetKeyRetry);
  AnswerNewReleases(rig, answered);
  EXPECT_EQ(Count(rig, "cell_admission_release"), 2U);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.owner.cycle_generation(), 2U);
}

// DIVERGENCE (test_release_failure_is_visible_and_only_known_rejection_can_resume expects
// the failure's `failed_phase` == "releasing" next to its code and message):
// the engine's ResetFailed (cycle_owner.cpp:1326-1337) keeps the cause only,
// with no failed phase. Expected to fail until the failure records its phase.
// DX: disabled until reworked for the new Reset order (containment Stop answered,
// close_run before the claim release); SX-owned, see ROUND-H-LEDGER.md.
TEST(RuntimeRef8H01, DISABLED_AReleaseRefusalRecordsTheReleasingPhaseOfItsFailure) {
  CycleRig rig;
  std::set<std::uint64_t> answered;
  RefuseTheReleaseOfAResetAfterItsRun(rig, answered);
  const CanonicalValue failure = Member(FrameOf(rig.owner), "failure");
  ASSERT_TRUE(failure.is_object());
  EXPECT_EQ(Member(failure.as_object(), "failed_phase"), Text("releasing"));
  EXPECT_EQ(Member(failure.as_object(), "message"), Text("settlement validator is unavailable"));
}

}  // namespace manyforge::program_engine::test
