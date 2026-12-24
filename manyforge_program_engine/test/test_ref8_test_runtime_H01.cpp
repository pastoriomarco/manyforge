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

/// Answers each host `close_run` and `reset_rule_activation` of a Reset not
/// answered yet, never its claim release (the caller answers or refuses
/// that one), then settles.
void AnswerCloseAndRules(CycleRig &rig, std::set<std::uint64_t> &answered) {
  for (bool progress = true; progress;) {
    progress = false;
    for (const auto &request : rig.engine.host.sent)
      if ((request.command == "close_run" || request.command == "reset_rule_activation") &&
          answered.insert(request.request_id).second) {
        rig.engine.Answer(request.request_id);
        progress = true;
      }
    if (progress)
      rig.engine.Settle();
  }
}

/// A run that ended under its Reset (the containment Stop answered); the
/// host closed the run in settling; Releasing then sends the rule reset and
/// the run claim release (DX-4298; no Manager scene `close_run`, OD-470 (z)).
/// The rule reset is answered and the claim release refused with a known
/// rejection.
void RefuseTheReleaseOfAResetAfterItsRun(CycleRig &rig, std::set<std::uint64_t> &answered) {
  rig.Start();
  Reset(rig, 2U, {});
  ASSERT_EQ(Count(rig, "stop_program_run"), 1U);
  rig.ProgramEnd();
  rig.AnswerHost("stop_program_run", {});
  ASSERT_EQ(Count(rig, "close_run"), 1U);
  EXPECT_EQ(Count(rig, "cell_admission_release"), 0U);  // the claim goes once the run is closed
  AnswerCloseAndRules(rig, answered);
  ASSERT_EQ(Count(rig, "reset_rule_activation"), 1U);
  ASSERT_EQ(Count(rig, "cell_admission_release"), 1U);
  for (const auto &request : rig.manager.sent)
    EXPECT_NE(request.command, "close_run");
  rig.RefuseHost("cell_admission_release", "settlement_validator_unavailable", {},
             "settlement validator is unavailable");
}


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
  EXPECT_EQ(EndMember(Member(Ended(rig), "end").as_object(), "code"), Text("program_run_draft_applied_mismatch"));

  rig.Post(2U, "start_run", draft, "k-start-draft-2");
  rig.AnswerManager(CycleRig::Applied());
  EXPECT_EQ(EndMember(Member(Ended(rig), "end").as_object(), "code"), Text("program_run_draft_applied_mismatch"));
  EXPECT_EQ(Count(rig, "cell_admission_acquire"), 0U);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
}

// KEEP-AS-REFERENCE test_release_failure_is_visible_and_only_known_rejection_can_resume (the known
// rejection; the unknown-outcome half has no engine counterpart since R2
// drops the reconciliation flag), in the Reset order of DX-4298: a Reset
// whose claim release is refused ends terminal_awaiting_reset with the
// refusal's code; the next Reset releases again and ends idle at the next
// generation.
TEST(RuntimeRef8H01, AKnownReleaseRefusalEndsTheResetAndTheNextResetReleasesAgain) {
  CycleRig rig;
  std::set<std::uint64_t> answered;
  RefuseTheReleaseOfAResetAfterItsRun(rig, answered);
  EXPECT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  EXPECT_EQ(FailureCode(rig), "settlement_validator_unavailable");

  Reset(rig, 3U, {}, kResetKeyRetry);
  AnswerCloseAndRules(rig, answered);
  ASSERT_NE(rig.Last("cell_admission_release"), nullptr);
  rig.AnswerRelease();
  EXPECT_EQ(Count(rig, "cell_admission_release"), 2U);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.owner.cycle_generation(), 2U);
}

// test_release_failure_is_visible_and_only_known_rejection_can_resume expects
// the failure's `failed_phase` == "releasing" next to its code and the
// outside text it carries (cycle_journal.py `fail_reset`: every failed Reset
// records its phase).
TEST(RuntimeRef8H01, AReleaseRefusalRecordsTheReleasingPhaseOfItsFailure) {
  CycleRig rig;
  std::set<std::uint64_t> answered;
  RefuseTheReleaseOfAResetAfterItsRun(rig, answered);
  const CanonicalValue failure = Member(FrameOf(rig.owner), "failure");
  ASSERT_TRUE(failure.is_object());
  EXPECT_EQ(Member(failure.as_object(), "failed_phase"), Text("releasing"));
  const CanonicalValue &outside = Member(failure.as_object(), "external_text");
  ASSERT_TRUE(outside.is_object());
  EXPECT_EQ(Member(outside.as_object(), "text"), Text("settlement validator is unavailable"));
  EXPECT_EQ(Member(outside.as_object(), "cut"), CanonicalValue(false));
}

}  // namespace
}  // namespace manyforge::program_engine::test
