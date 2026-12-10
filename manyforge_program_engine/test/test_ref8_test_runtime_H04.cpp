// S2.8 Round H (batch H04): reference cases of
// manyforge_program_runner/tests/test_runtime.py ported on the engine's cycle
// owner (CycleRig). Expected results kept. No cycle journal (OD-498 (b),
// OD-487 item 4): the journal file's final-row case is gone. Where the engine
// differs from the runner the test keeps the runner's expectation and the
// divergence is named in the report (cycle_owner.cpp, one line each).
//
// The runner's failed Reset state `recovery_required` and its resume at the
// failed phase are dropped (OD-411 R2): a failed Reset is
// `terminal_awaiting_reset` with no phase, and the next Reset is fresh.

#include "cycle_rig_support.hpp"

#include "manyforge_program_engine/request_keys.hpp"


#include <cstdint>
#include <string>
#include <variant>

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

/// The idle Reset's Program Reset claim, granted for its exact intent (the
/// receipt names the intent sent).
void GrantResetClaim(CycleRig &rig) {
  const SentRequest *acquire = rig.Last("cell_admission_acquire");
  ASSERT_NE(acquire, nullptr);
  // As the real host (C13): while a granted claim is still held, an acquire
  // is refused `authoring_not_ready` (kernel_cell_admission_owner.cpp
  // AdmissionLocked: held_claim_count_ == 0, AcquireClaim
  // `positive_admission_required`).
  if (rig.held_claims != 0U) {
    rig.RefuseHost("cell_admission_acquire", "authoring_not_ready", {{"reason", Text("positive_admission_required")}},
               "cell-authoring admission is not ready");
    return;
  }
  ++rig.held_claims;
  const Object intent = Member(acquire->members, "request").as_object();
  rig.AnswerHost("cell_admission_acquire",
                 {{"claim", CanonicalValue(Object{{"claim_generation", IntegerValue(8)},
                                                  {"acquired_admission_generation", IntegerValue(41)},
                                                  {"intent", CanonicalValue(intent)}})}});
}

/// The idle Reset's Program Reset claim released, `releases` times (runtime.py
/// `_release_reset_effect_claim`).
void AnswerResetClaimRelease(CycleRig &rig, const std::size_t releases = 1U) {
  ASSERT_EQ(rig.Sent("cell_admission_release").size(), releases);
  rig.AnswerRelease();
}

/// OD-470 (bj) 131: the next Reset releases the failed idle Reset's claim
/// first: one release, settled `proven_no_effect` with the evidence of 98's
/// form, sent before this Reset's acquire; answered as the host answers it.
void AnswerHeldClaimRelease(CycleRig &rig) {
  const auto releases = rig.Sent("cell_admission_release");
  ASSERT_EQ(releases.size(), 1U);
  const Object &request = Member(releases[0]->members, "request").as_object();
  EXPECT_EQ(Member(request, "claim_generation"), IntegerValue(8));
  EXPECT_EQ(Member(request, "request_key"), Text(kResetKey));
  const Object &settlement = Member(request, "settlement").as_object();
  EXPECT_EQ(Member(settlement, "settlement_kind"), Text("proven_no_effect"));
  // Before this Reset's own acquire (the host takes them in send order).
  const auto acquires = rig.Sent("cell_admission_acquire");
  ASSERT_FALSE(acquires.empty());
  EXPECT_LT(acquires.front()->request_id, releases[0]->request_id);  // the failed Reset's
  if (acquires.size() > 1U) {
    EXPECT_LT(releases[0]->request_id, acquires[1]->request_id);
  }
  rig.AnswerRelease();
}

/// The Kernel's admission generation moves on (an F8 fact).
void AdvanceAdmissionGeneration(CycleRig &rig, const std::int64_t generation) {
  rig.PostFact("cell", {},
                      {{"admission_generation", IntegerValue(generation)},
                       {"authoring_allowed", CanonicalValue(true)}});
  rig.engine.Settle();
}

/// An idle Reset that reloads the scene and resets the position, whose
/// position step is refused: the cycle is terminal at `restoring_position`,
/// and the failed Reset released nothing.
void FailIdleResetPosition(CycleRig &rig) {
  rig.Capability(true);
  Reset(rig, 2U, {{"reload_initial_scene", CanonicalValue(true)}, {"reset_robot_position", CanonicalValue(true)}});
  rig.AnswerManager(CycleRig::Applied());  // the selection is read before the claim
  GrantResetClaim(rig);
  rig.AnswerSceneReload();
  ASSERT_NE(rig.Last("reset_robot_position"), nullptr);
  rig.RefuseHost("reset_robot_position", "position_refused", {{"effect_disposition", Text("known_no_effect")}},
             "known position refusal");
  ASSERT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  ASSERT_EQ(FailureCode(rig), "position_refused");
}


// KEEP-AS-REFERENCE test_reset_selectors_order_and_plain_preservation (idle,
// reload and position): an idle Reset that reloads the scene and resets the
// position runs the scene, then its Active TCP reset, then the position, and
// ends idle at the next generation with its claim released once. (The active-
// run variants and the runner's second position preflight are not ported: the
// run's stop sequencing is the Reset's own, and the capability is pushed (F19),
// so no preflight read exists.)
TEST(RuntimeRef8H04, AnIdleResetWithReloadAndPositionRunsItsPhasesInOrderAndEndsIdle) {
  CycleRig rig;
  rig.Capability(true);
  Reset(rig, 2U, {{"reload_initial_scene", CanonicalValue(true)}, {"reset_robot_position", CanonicalValue(true)}});
  rig.AnswerManager(CycleRig::Applied());  // the selection is read before the claim
  GrantResetClaim(rig);
  rig.AnswerSceneReload();
  const SentRequest *tcp = rig.Last("reset_active_tcp");
  const SentRequest *position = rig.Last("reset_robot_position");
  ASSERT_NE(tcp, nullptr);
  ASSERT_NE(position, nullptr);
  EXPECT_LT(tcp->request_id, position->request_id);  // the scene's TCP reset, then the position
  rig.AnswerHost("reset_robot_position", {});
  AnswerResetClaimRelease(rig);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.owner.cycle_generation(), 2U);
  EXPECT_EQ(FailureCode(rig), "");
  EXPECT_EQ(Count(rig, "reset_active_tcp"), 1U);
  EXPECT_EQ(Count(rig, "reset_robot_position"), 1U);
}

// KEEP-AS-REFERENCE test_selected_reset_failure_retains_phase_and_original_options
// (idle, the position step fails), to OD-411 R2: the failed Reset ends
// terminal_awaiting_reset with no phase and released nothing; the next Reset
// is fresh: it reads the selection, acquires its own Program Reset claim and
// runs every selected phase again (the scene reloads again), then ends idle
// at the next generation with its claim released once.
TEST(RuntimeRef8H04, AFailedIdleResetPositionStepEndsTerminalAndTheNextResetIsFresh) {
  CycleRig rig;
  ASSERT_NO_FATAL_FAILURE(FailIdleResetPosition(rig));
  EXPECT_TRUE(Member(FrameOf(rig.owner), "reset_phase").is_null());
  EXPECT_EQ(Count(rig, "cell_admission_release"), 0U);  // the failed Reset released nothing
  Reset(rig, 3U, {{"reload_initial_scene", CanonicalValue(true)}, {"reset_robot_position", CanonicalValue(true)}},
        kResetKeyRetry);
  // OD-470 (bj) 131: the failed Reset's claim is released first, settled
  // proven_no_effect, before this Reset's own acquire.
  ASSERT_NO_FATAL_FAILURE(AnswerHeldClaimRelease(rig));
  rig.AnswerManager(CycleRig::Applied());
  EXPECT_EQ(Count(rig, "cell_admission_acquire"), 2U);  // its own claim
  GrantResetClaim(rig);
  rig.AnswerSceneReload();
  EXPECT_EQ(Count(rig, "reset_robot_position"), 2U);  // the failed position runs again
  rig.AnswerHost("reset_robot_position", {});
  AnswerResetClaimRelease(rig, 2U);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.owner.cycle_generation(), 2U);
  EXPECT_EQ(FailureCode(rig), "");
  EXPECT_EQ(Count(rig, "reset_active_tcp"), 2U);  // every selected phase ran again
}

// KEEP-AS-REFERENCE test_selected_reset_failure_retains_phase_and_original_options
// (another Reset with its own key and other options after the failure), to
// OD-411 R2: no failed Reset is retained, so there is nothing for its options
// to conflict with (the runner's `program_run_request_conflict` guarded the
// retained occurrence): the new Reset is fresh, runs its own options only
// (the position, no scene reload) and ends idle at the next generation.
TEST(RuntimeRef8H04, AnotherResetAfterAFailedResetRunsItsOwnOptions) {
  CycleRig rig;
  ASSERT_NO_FATAL_FAILURE(FailIdleResetPosition(rig));
  Reset(rig, 3U, {{"reset_robot_position", CanonicalValue(true)}}, "40000000000000040000000000000004");
  EXPECT_TRUE(rig.replies.refused.empty());
  EXPECT_EQ(Count(rig, "cell_admission_acquire"), 2U);  // its own claim, no selection read
  // OD-470 (bj) 131: sent before that acquire.
  ASSERT_NO_FATAL_FAILURE(AnswerHeldClaimRelease(rig));
  GrantResetClaim(rig);
  EXPECT_EQ(Count(rig, "reset_robot_position"), 2U);
  rig.AnswerHost("reset_robot_position", {});
  AnswerResetClaimRelease(rig, 2U);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.owner.cycle_generation(), 2U);
  EXPECT_EQ(FailureCode(rig), "");
  EXPECT_EQ(Count(rig, "reset_active_tcp"), 1U);  // no scene reload this time
}

// KEEP-AS-REFERENCE test_idle_reset_retry_after_refused_acquire_replays_retained_intent
// (both generation cases), to OD-411 R2 (no retained intent): an idle Reset
// whose claim acquire is refused fails with its typed cause and sends nothing
// else; the next Reset is fresh: it acquires under its own key (part 2 of
// its key) with the latest admission generation, and the scene effect runs
// once in all.
TEST(RuntimeRef8H04, AnIdleResetAfterARefusedAcquireAcquiresAFreshIntent) {
  for (const bool generation_advanced : {true, false}) {
    CycleRig rig;
    Reset(rig, 2U, {{"reload_initial_scene", CanonicalValue(true)}}, kResetKey);
    rig.AnswerManager(CycleRig::Applied());
    ASSERT_NE(rig.Last("cell_admission_acquire"), nullptr) << generation_advanced;
    const CanonicalValue first = rig.IntentSent();
    rig.RefuseHost("cell_admission_acquire", "program_reset_effects_not_settled", {}, "operations not settled");
    EXPECT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset) << generation_advanced;
    EXPECT_EQ(FailureCode(rig), "program_reset_effects_not_settled") << generation_advanced;
    EXPECT_EQ(Count(rig, "reset_active_tcp"), 0U) << generation_advanced;  // no effect before the claim
    EXPECT_EQ(Count(rig, "cell_admission_release"), 0U) << generation_advanced;
    if (generation_advanced) {
      AdvanceAdmissionGeneration(rig, 42);  // the blocking operation closed
    }
    Reset(rig, 3U, {{"reload_initial_scene", CanonicalValue(true)}}, kResetKeyRetry);
    rig.AnswerManager(CycleRig::Applied());
    ASSERT_NE(rig.Last("cell_admission_acquire"), nullptr) << generation_advanced;
    EXPECT_EQ(Count(rig, "cell_admission_acquire"), 2U) << generation_advanced;
    const CanonicalValue second = rig.IntentSent();
    ASSERT_TRUE(first.is_object() && second.is_object()) << generation_advanced;
    EXPECT_EQ(Member(first.as_object(), "request_key"), Text(*WithKeyPart(kResetKey, 2U))) << generation_advanced;
    EXPECT_EQ(Member(second.as_object(), "request_key"), Text(*WithKeyPart(kResetKeyRetry, 2U)))
        << generation_advanced;
    EXPECT_EQ(Member(second.as_object(), "expected_admission_generation"),
              IntegerValue(generation_advanced ? 42 : 41))
        << generation_advanced;
    GrantResetClaim(rig);
    rig.AnswerSceneReload();
    AnswerResetClaimRelease(rig);
    EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset) << generation_advanced;
    EXPECT_EQ(Count(rig, "reset_active_tcp"), 1U) << generation_advanced;  // the effect ran once
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test
