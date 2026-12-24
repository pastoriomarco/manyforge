// S2.4: the cycle owner (account R1, R3, R16, R17; RP-05 to RP-08, RP-14;
// OD-144 / G.11, OD-214 / G.1, NM-3, NM-7, JR-40). References:
// manyforge_program_runner/tests test_runtime.py
// (`command_publication_does_not_duplicate_or_erase_an_observation_wake`,
// the Reset phases and options, the busy and in-progress answers, key
// replay). No sleep: a fake clock. No cycle journal (OD-498 (b), OD-487
// item 4): its writer and file cases are gone; the stored-value dedup is the
// owner's memory (`persistent_key_request_replayed`).

#include "cycle_rig_support.hpp"
#include "real_producer_fixtures.hpp"
#include "p1_request_support.hpp"

#include "manyforge_program_engine/cycle_owner.hpp"
#include "manyforge_program_engine/engine_liveness.hpp"
#include "manyforge_program_engine/engine_surface.hpp"
#include "manyforge_program_engine/history_records.hpp"
#include "manyforge_program_engine/persistent_register.hpp"
#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/stored_value_commands.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/cell_admission.hpp>
#include <manyforge_core/types/request_key.hpp>

#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <set>

namespace manyforge::program_engine::test {
namespace {

// The rig (CycleRig, Replies, Frames, Starter, NoScene) is
// cycle_rig_support.hpp's.

// R13 / G.1 (OD-214): accepted at once with its first step, then running.
TEST(CycleOwner, ARunStartIsAnsweredAtAcceptanceAndOpensTheRunAfterOpenRun) {
  CycleRig rig;
  rig.Post(1U, "start_run", CycleRig::StartMembers(), "k-start");
  ASSERT_EQ(rig.replies.accepted.size(), 1U);  // at acceptance ("admitting")
  EXPECT_EQ(rig.replies.accepted[0].first, 1U);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);  // nothing claimed yet
  EXPECT_EQ(rig.manager.sent.back().command, "applied_selection");
  // K-6 / MR-86: an Idle frame names no run (Headless's exact Idle shape).
  EXPECT_TRUE(Member(FrameOf(rig.owner), "program_run_id").is_null());
  rig.AnswerSelection();
  EXPECT_EQ(rig.manager.sent.back().command, "node_environment");
  rig.AnswerManager(CycleRig::Environment());
  ASSERT_EQ(rig.manager.sent.back().command, "run_readiness");
  // The engine's own cycle facts (G2).
  const auto &cycle = Member(rig.manager.sent.back().members, "program_cycle").as_object();
  EXPECT_EQ(Member(cycle, "state"), Text("idle_after_reset"));
  rig.AnswerManager(CycleRig::Readiness(true));
  rig.AnswerHost("targets", CycleRig::Targets(true));
  EXPECT_EQ(rig.starter.reconciled, 1);
  ASSERT_NE(rig.Last("cell_admission_acquire"), nullptr);
  EXPECT_EQ(rig.owner.state(), CycleState::kStarting);
  const auto &intent = Member(rig.Last("cell_admission_acquire")->members, "request").as_object();
  EXPECT_EQ(Member(intent, "claim_kind"), Text("program_cycle"));
  EXPECT_EQ(Member(intent, "expected_admission_generation"), IntegerValue(41));
  rig.AnswerHost("cell_admission_acquire",
                 rig.StartClaim());
  rig.AnswerManager(CycleRig::Applied());  // re-read after the claim
  EXPECT_EQ(rig.starter.reconciled, 2);
  ASSERT_NE(rig.Last("open_run"), nullptr);
  EXPECT_EQ(Member(rig.Last("open_run")->members, "claim_generation"), IntegerValue(5));
  // The host refuses a run it has not opened: the start's requests go
  // outside any run, `open_run` names it.
  EXPECT_FALSE(rig.Last("targets")->program_run_id.has_value());
  EXPECT_FALSE(rig.Last("cell_admission_acquire")->program_run_id.has_value());
  EXPECT_EQ(rig.Last("open_run")->program_run_id, std::optional<std::uint64_t>(1U));
  EXPECT_EQ(rig.engine.loop.FindRun(1U), nullptr);
  rig.AnswerHost("open_run", {});
  EXPECT_EQ(rig.owner.state(), CycleState::kRunning);
  EXPECT_NE(rig.engine.loop.FindRun(1U), nullptr);
}

// RP-08: the readiness gate refuses with its first reason; the cycle stays Idle.
TEST(CycleOwner, ARunStartNotReadyIsRefusedWithItsFirstReasonAndClaimsNothing) {
  CycleRig rig;
  rig.Post(1U, "start_run", CycleRig::StartMembers(), "k-start");
  rig.AnswerSelection();
  rig.AnswerManager(CycleRig::Environment());
  rig.AnswerManager(CycleRig::Readiness(
      false, {Obj({{"code", Text("cell_latched")}})}));
  EXPECT_EQ(rig.Last("cell_admission_acquire"), nullptr);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  const Object frame = FrameOf(rig.owner);
  const auto &ended = Member(Member(frame, "runner_commands").as_object(), "ended");
  ASSERT_FALSE(ended.as_array().empty());
  EXPECT_EQ(EndMember(Member(ended.as_array()[0].as_object(), "end").as_object(), "code"), Text("cell_latched"));
}

// B-run-1: a robot without an end-effector TCP refuses Execute before the claim.
TEST(CycleOwner, ARobotWithoutAnEndEffectorTcpRefusesTheStartBeforeTheClaim) {
  CycleRig rig;
  rig.Post(1U, "start_run", CycleRig::StartMembers(), "k-start");
  rig.AnswerSelection();
  rig.AnswerManager(CycleRig::Environment());
  rig.AnswerManager(CycleRig::Readiness(true));
  rig.AnswerHost("targets", CycleRig::Targets(false));
  EXPECT_EQ(rig.Last("cell_admission_acquire"), nullptr);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
}

// G.11 (OD-144): a command meeting another in progress is refused at once,
// and is no row; the same key in progress gets its row back (R3).
TEST(CycleOwner, ACommandMeetingAnotherInProgressIsRefusedAtOnce) {
  CycleRig rig;
  rig.Post(1U, "start_run", CycleRig::StartMembers(), "k-start");
  rig.Post(2U, "reset_cycle", {}, "k-reset");
  ASSERT_EQ(rig.replies.refused.size(), 1U);
  EXPECT_EQ(rig.replies.refused[0].second.code(), "execution_control_ingress_busy");
  rig.Post(3U, "start_run", CycleRig::StartMembers(), "k-start");
  ASSERT_EQ(rig.replies.accepted.size(), 2U);
  EXPECT_EQ(rig.replies.accepted[1].first, 3U);
  EXPECT_EQ(rig.manager.sent.size(), 1U);  // nothing ran again
}

// R3: a resent key gets its kept refusal back and runs nothing.
TEST(CycleOwner, AResentKeyGetsItsRefusalBack) {
  CycleRig rig;
  rig.Post(1U, "resume_motion", {}, "k-1");
  ASSERT_EQ(rig.replies.refused.size(), 1U);
  EXPECT_EQ(rig.replies.refused[0].second.code(), "program_cycle_state_idle_after_reset");
  rig.Post(2U, "resume_motion", {}, "k-1");
  ASSERT_EQ(rig.replies.refused.size(), 2U);
  EXPECT_EQ(rig.replies.refused[1].second.code(), "program_cycle_state_idle_after_reset");
}

// The run's owner gets the engine's log (CycleOwner::Opened): a value
// publication fault is logged once with its whole cause, the host's typed
// refusal included (P3 keeps one cause level, OD-511 (d)).
TEST(CycleOwner, ARunsPublicationFaultIsLoggedWithItsWholeCause) {
  CycleRig rig;
  rig.Start();
  ASSERT_NE(rig.owner.run_owner(), nullptr);
  const TypedError refusal = TypedError::Make(core::error_codes::kStaleGeneration,
                                              ErrorReason::program_bb_handoff_context_stale,
                                              {.producer = "execution_host"});
  const TypedError fault = TypedError::Make(core::error_codes::kProgramBbkeyPublicationFailed, std::nullopt,
                                            {.producer = kEngineProducer, .cause = &refusal.error()});
  const ValuePublisher publisher(PublicationScope{}, 1U, nullptr);
  const std::size_t logged = rig.engine.log.lines.size();
  rig.owner.run_owner()->OnPublicationFault(publisher, fault);
  std::size_t found = 0U;
  for (std::size_t i = logged; i < rig.engine.log.lines.size(); ++i)
    if (rig.engine.log.lines[i].first == core::error_codes::kProgramBbkeyPublicationFailed) {
      ++found;
      EXPECT_NE(rig.engine.log.lines[i].second.find("program_bb_handoff_context_stale"), std::string::npos);
    }
  EXPECT_EQ(found, 1U);
}

// JR-40: a Stop during `starting` is kept in memory and applied once open.
TEST(CycleOwner, AStopDuringStartingEndsTheRunOnceItIsOpen) {
  CycleRig rig;
  rig.StartToClaim();
  rig.AnswerHost("cell_admission_acquire",
                 rig.StartClaim());
  rig.ProgramEnd();  // during `starting`
  rig.AnswerManager(CycleRig::Applied());
  rig.AnswerHost("open_run", {});
  ASSERT_NE(rig.owner.run_owner(), nullptr);
  EXPECT_TRUE(RunStateTerminal(rig.owner.run_owner()->state()) ||
              rig.owner.run_owner()->state() == RunState::kStopping);
}

// OD-510 (6): the run reads the host's capacities from the `cell` fact of the
// publication its `targets` reply names. A fact of an older publication (the
// reply overtook the fact) makes the start wait for the fact, never refuse;
// the fact of the reply's publication lets it claim.
TEST(CycleOwner, AStartWaitsForTheCellFactOfItsTargetsPublication) {
  CycleRig rig;
  rig.PostFact("cell", {},
               {{"admission_generation", IntegerValue(41)},
                {"authoring_allowed", CanonicalValue(true)},
                {"publication_generation", IntegerValue(CycleRig::kRigPublication - 1)}});
  rig.StartToClaim();
  EXPECT_EQ(rig.Last("cell_admission_acquire"), nullptr);
  EXPECT_TRUE(rig.replies.refused.empty());
  EXPECT_EQ(rig.engine.host.sent.back().command, "targets");  // nothing after the targets read
  rig.Cell(true);  // the reply's publication
  EXPECT_NE(rig.Last("cell_admission_acquire"), nullptr);
}

// OD-510 (6): a `cell` fact of a newer publication than the `targets` reply
// names an Apply since the targets read: the start is refused before any
// claim, as the post-claim Applied re-read refuses one.
TEST(CycleOwner, ACellFactOfANewerPublicationRefusesTheStartBeforeTheClaim) {
  CycleRig rig;
  rig.PostFact("cell", {},
               {{"admission_generation", IntegerValue(41)},
                {"authoring_allowed", CanonicalValue(true)},
                {"publication_generation", IntegerValue(CycleRig::kRigPublication + 1)}});
  rig.StartToClaim();
  EXPECT_EQ(rig.Last("cell_admission_acquire"), nullptr);
  const Object frame = FrameOf(rig.owner);
  const auto &ended = Member(Member(frame, "runner_commands").as_object(), "ended").as_array();
  ASSERT_EQ(ended.size(), 1U);
  EXPECT_EQ(EndMember(Member(ended[0].as_object(), "end").as_object(), "code"), Text("program_run_applied_selection_stale"));
}

// R1 / RP-14: the Reset's phases with its options, then idle_after_reset.
TEST(CycleOwner, AResetRunsItsPhasesWithItsOptionsAndEndsIdle) {
  CycleRig rig;
  rig.Start();
  rig.Post(2U, "reset_cycle", {{"reset_stored_values", CanonicalValue(true)}},
           "k-reset");
  EXPECT_EQ(rig.owner.state(), CycleState::kResetting);
  ASSERT_NE(rig.Last("stop_program_run"), nullptr);
  rig.ProgramEnd();  // the host ends the run; its tree ends
  EXPECT_EQ(rig.starter.stored_value_resets, 0);  // the run closes on the host first
  rig.AnswerHost("close_run", {});
  EXPECT_EQ(rig.starter.stored_value_resets, 1);
  rig.AnswerReleases();  // both links' close_run, the rule reset, the claim
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.owner.cycle_generation(), 2U);
  EXPECT_EQ(rig.starter.released, 1);
  EXPECT_EQ(rig.engine.loop.FindRun(1U), nullptr);
  ASSERT_NE(rig.Last("cell_admission_release"), nullptr);  // the run's claim
  const auto &release = Member(rig.Last("cell_admission_release")->members, "request").as_object();
  EXPECT_EQ(Member(release, "claim_generation"), IntegerValue(5));
  EXPECT_EQ(Member(Member(release, "settlement").as_object(), "settlement_kind"), Text("explicit_reset"));
}

// test_runtime.py `position_reset_refuses_before_scene_effects` and
// `disk_reason_refuses_position_reset_up_front_and_leaves_reset_without_it`:
// an unavailable capability (F19, or none pushed) refuses before any effect.
TEST(CycleOwner, APositionResetWithoutItsCapabilityIsRefusedBeforeAnyEffect) {
  CycleRig rig;
  rig.Start();
  const std::size_t sent = rig.engine.host.sent.size();
  rig.Post(2U, "reset_cycle", {{"reset_robot_position", CanonicalValue(true)}},
           "k-reset");
  ASSERT_FALSE(rig.replies.refused.empty());
  EXPECT_EQ(rig.replies.refused.back().second.code(), "program_cycle_reset_position_unavailable");
  EXPECT_EQ(rig.replies.refused.back().second.reason(),
            std::optional<ErrorReason>(ErrorReason::capability_not_pushed));
  rig.Capability(false);
  rig.Post(3U, "reset_cycle", {{"reset_robot_position", CanonicalValue(true)}},
           "k-reset-2");
  EXPECT_EQ(rig.replies.refused.back().second.code(), "program_cycle_reset_position_unavailable");
  EXPECT_EQ(rig.replies.refused.back().second.reason(),
            std::optional<ErrorReason>(ErrorReason::capability_unavailable));
  EXPECT_EQ(Member(PresentedDetails(rig.replies.refused.back().second), "capability_reason"),
            Text("program_reset_position_disk_full"));
  EXPECT_EQ(rig.engine.host.sent.size(), sent);
  EXPECT_EQ(rig.owner.state(), CycleState::kRunning);
}

// runtime.py 1985-1990: the status shows the capability (F19).
TEST(CycleOwner, TheStatusShowsTheResetPositionCapability) {
  CycleRig rig;
  rig.Capability(true);
  const Object frame = FrameOf(rig.owner);
  const auto &position = Member(frame, "reset_robot_position").as_object();
  EXPECT_EQ(Member(position, "available"), CanonicalValue(true));
}

// runtime.py `_reset_robot_position_after_reset` (6786-6806): the position
// step names the Reset's authorization and F19's deployment identity.
TEST(CycleOwner, APositionResetSendsItsAuthorizationAndTheDeploymentIdentity) {
  CycleRig rig;
  // The real producer's F19 fact (its fact, subject and value; the
  // fixture's transport members `coalesced`/`visited` are no frame members).
  const Object capability = test_fixtures::LoadFixtureValue("l1", "reset_position_capability_pending").as_object();
  rig.PostFact(Member(capability, "fact").as_string(), Member(capability, "subject").as_object(),
               Member(capability, "value").as_object());
  rig.Start();
  rig.Post(2U, "reset_cycle", {{"reset_robot_position", CanonicalValue(true)}},
           "k-reset");
  rig.ProgramEnd();
  rig.AnswerHost("close_run", {});
  const SentRequest *position = rig.Last("reset_robot_position");
  ASSERT_NE(position, nullptr);
  EXPECT_EQ(Member(position->element, "kind"), Text("run"));
  const auto &authorization = Member(position->members, "authorization").as_object();
  EXPECT_EQ(Member(authorization, "program_run_id"), IntegerValue(1));
  EXPECT_EQ(Member(authorization, "cycle_claim_generation"), IntegerValue(5));
  EXPECT_TRUE(Member(authorization, "terminal_or_settlement_reference").is_string());
  EXPECT_TRUE(Member(authorization, "reset_claim_generation").is_null());
  EXPECT_EQ(Member(Member(authorization, "program_cycle_status").as_object(), "state"), Text("resetting"));
  EXPECT_EQ(Member(position->members, "expected_deployment_identity"),
            Member(Member(capability, "value").as_object(), "expected_deployment_identity"));
  const std::size_t manager_before = rig.manager.sent.size();
  rig.engine.Answer(position->request_id);
  rig.engine.Settle();
  // Releasing (OD-470 W16, before: the Manager's no-op `close_run` came
  // next): nothing on the Manager; the host's rule reset.
  EXPECT_EQ(rig.manager.sent.size(), manager_before);
  EXPECT_NE(rig.Last("reset_rule_activation"), nullptr);
}

// runtime.py 7700-7707 (`settling`: `self._host.reset_run`): a run's Reset
// retires the run's terminal Kernel operations (host `close_run`) before its
// scene and position effects; the Kernel refuses the position reset while an
// operation is resident (`program_reset_effects_not_settled`), e.g. the
// motion a Stop left Stopped. The next step follows close_run's answer.
TEST(CycleOwner, ARunResetClosesTheRunOnTheHostBeforeItsSceneAndPositionEffects) {
  CycleRig rig;
  rig.Capability(true);
  rig.Start();
  rig.Post(2U, "reset_cycle",
           {{"reload_initial_scene", CanonicalValue(true)}, {"reset_robot_position", CanonicalValue(true)}},
           "k-reset");
  const std::size_t manager_before = rig.manager.sent.size();
  rig.ProgramEnd();
  const SentRequest *close = rig.Last("close_run");
  ASSERT_NE(close, nullptr);  // settling: the run's terminal work retires first
  const std::uint64_t close_id = close->request_id;
  EXPECT_EQ(rig.manager.sent.size(), manager_before);  // no scene request yet
  EXPECT_EQ(rig.Last("reset_active_tcp"), nullptr);
  EXPECT_EQ(rig.Last("reset_robot_position"), nullptr);
  rig.AnswerHost("close_run", {});
  rig.AnswerSceneReload();
  const SentRequest *position = rig.Last("reset_robot_position");
  ASSERT_NE(position, nullptr);
  EXPECT_LT(close_id, position->request_id);
  rig.AnswerHost("reset_robot_position", {});
  rig.AnswerReleases();
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.Sent("close_run").size(), 1U);  // the host closes the run once
  ASSERT_NE(rig.Last("cell_admission_release"), nullptr);  // the run's claim
}

// A run's Reset releases the ended manual operations after close_run and
// before its effects; a refusal fails the Reset with the host's error, and
// the next Reset asks again without closing the run twice.
TEST(CycleOwner, ARunResetReleasesTheEndedManualOperationsAfterClosingTheRun) {
  CycleRig rig;
  rig.hold_manual_release = true;
  rig.Capability(true);
  rig.Start();
  rig.Post(2U, "reset_cycle", {{"reset_robot_position", CanonicalValue(true)}}, "k-reset");
  rig.ProgramEnd();
  ASSERT_NE(rig.Last("close_run"), nullptr);
  EXPECT_EQ(rig.Last("release_manual_operations"), nullptr);
  rig.AnswerHost("close_run", {});
  ASSERT_NE(rig.Last("release_manual_operations"), nullptr);
  EXPECT_EQ(rig.Last("reset_robot_position"), nullptr);
  rig.RefuseHost("release_manual_operations", "operation_reset_failed", {{"operation_id", IntegerValue(7)}}, {},
                 link::ErrorReason::operation_still_resident);
  EXPECT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  const Object frame = FrameOf(rig.owner);
  const Object &failure = Member(frame, "failure").as_object();
  EXPECT_EQ(Member(failure, "code"), Text("operation_reset_failed"));
  EXPECT_EQ(Member(failure, "failed_phase"), Text("settling"));
  EXPECT_EQ(rig.Last("cell_admission_release"), nullptr);

  rig.Post(3U, "reset_cycle", {{"reset_robot_position", CanonicalValue(true)}}, "k-reset-2");
  ASSERT_EQ(rig.Sent("release_manual_operations").size(), 2U);
  EXPECT_EQ(rig.Sent("close_run").size(), 1U);
  rig.AnswerHost("release_manual_operations", {});
  EXPECT_NE(rig.Last("reset_robot_position"), nullptr);
  rig.AnswerHost("reset_robot_position", {});
  rig.AnswerReleases();
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
}

// A run's Reset whose position step fails after the run closed on the host:
// the next Reset does not close it again (the host knows the run no more)
// and runs the position again.
TEST(CycleOwner, AResetAfterAFailedPositionStepDoesNotCloseTheRunAgain) {
  CycleRig rig;
  rig.Capability(true);
  rig.Start();
  rig.Post(2U, "reset_cycle", {{"reset_robot_position", CanonicalValue(true)}}, "k-reset");
  rig.ProgramEnd();
  rig.AnswerHost("close_run", {});
  const SentRequest *position = rig.Last("reset_robot_position");
  ASSERT_NE(position, nullptr);
  rig.RefuseResetPosition(true);
  ASSERT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  rig.Post(3U, "reset_cycle", {{"reset_robot_position", CanonicalValue(true)}}, "k-reset-2");
  EXPECT_EQ(rig.Sent("close_run").size(), 1U);
  ASSERT_EQ(rig.Sent("reset_robot_position").size(), 2U);
  rig.AnswerHost("reset_robot_position", {});
  rig.AnswerReleases();
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.Sent("close_run").size(), 1U);
}

// runtime.py 6807-6824: a failure that is not a known no-effect leaves the
// robot position unknown.
TEST(CycleOwner, AFailedPositionResetLeavesThePositionUnknown) {
  CycleRig rig;
  rig.Capability(true);
  rig.Start();
  rig.Post(2U, "reset_cycle", {{"reset_robot_position", CanonicalValue(true)}},
           "k-reset");
  rig.ProgramEnd();
  rig.AnswerHost("close_run", {});
  rig.engine.Answer(rig.Last("reset_robot_position")->request_id, false);
  rig.engine.Settle();
  EXPECT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  const Object frame = FrameOf(rig.owner);
  const auto &failure = Member(frame, "failure").as_object();
  EXPECT_EQ(Member(failure, "code"), Text("program_cycle_reconciliation_required"));
}

// runtime.py `_acquire_reset_effect_claim` (6902-6958), test_runtime.py
// `selected_reload_after_proven_never_started_run_uses_reset_claim`: an idle
// Reset that reloads the scene acquires the Program Reset claim (part 2 of
// its key, the cycle status with its accepted occurrence), authorizes the
// scene commits with it, and releases it.
TEST(CycleOwner, AnIdleReloadResetAcquiresTheProgramResetClaimAndAuthorizesTheScene) {
  CycleRig rig;
  const std::string key = "40000000000000040000000000000009";  // class 1, part 0
  rig.Post(1U, "reset_cycle", {{"reload_initial_scene", CanonicalValue(true)}},
           key);
  // S2.8: the Applied selection is read first, before the claim (runtime.py 7088-7101).
  ASSERT_EQ(rig.Last("cell_admission_acquire"), nullptr);
  ASSERT_EQ(rig.manager.sent.size(), 1U);
  rig.AnswerManager(CycleRig::Applied());
  const SentRequest *acquire = rig.Last("cell_admission_acquire");
  ASSERT_NE(acquire, nullptr);
  const Object intent = Member(acquire->members, "request").as_object();
  EXPECT_EQ(Member(intent, "claim_kind"), Text("program_reset"));
  EXPECT_EQ(Member(intent, "request_key"), Text("42000000000000040000000000000009"));  // part 2
  EXPECT_TRUE(Member(intent, "owner_transaction_id").is_null());
  const auto &status = Member(acquire->members, "program_cycle_status").as_object();
  EXPECT_EQ(Member(status, "state"), Text("resetting"));
  const auto &accepted = Member(status, "accepted_reset").as_object();
  EXPECT_EQ(Member(accepted, "request_key"), Text(key));
  EXPECT_EQ(Member(accepted, "reload_initial_scene"), CanonicalValue(true));
  EXPECT_TRUE(Member(accepted, "reset_claim_generation").is_null());
  rig.AnswerHost("cell_admission_acquire",
                 {{"claim", CanonicalValue(Object{{"claim_generation", IntegerValue(8)},
                                                  {"acquired_admission_generation", IntegerValue(41)},
                                                  {"intent", CanonicalValue(intent)}})}});
  ASSERT_FALSE(rig.manager.sent.empty());
  EXPECT_EQ(rig.manager.sent.back().command, "applied_selection");  // the scene preparation runs
  // The publication carries the accepted Reset beside the frame, which
  // cannot (ProgramCycleFrameDTO): P3 projects it from the same value.
  const auto publication = std::make_shared<const CycleFrame>(rig.owner.Frame());
  EXPECT_EQ(publication->program_cycle.find_object_member("accepted_reset"), nullptr);
  EXPECT_EQ(Member(Member(publication->kernel_cycle_status, "accepted_reset").as_object(), "reset_claim_generation"),
            IntegerValue(8));
  // OD-470 (w): P3 no longer projects the cycle (the Manager serves the
  // reads from P2); the projection's input is the publication's
  // KernelCycleStatus, which names the accepted Reset's key.
  EXPECT_EQ(Member(Member(publication->kernel_cycle_status, "accepted_reset").as_object(), "request_key"), Text(key));
}

TEST(CycleOwner, AnIdleResetClaimWhoseReceiptNamesAnotherIntentFails) {
  CycleRig rig;
  rig.Post(1U, "reset_cycle", {{"reload_initial_scene", CanonicalValue(true)}},
           "40000000000000040000000000000009");
  rig.AnswerManager(CycleRig::Applied());  // S2.8: the Applied read comes first
  const std::size_t reads = rig.manager.sent.size();
  rig.AnswerHost("cell_admission_acquire",
                 {{"claim", CanonicalValue(Object{{"claim_generation", IntegerValue(8)},
                                                  {"intent", CanonicalValue(Object{})}})}});
  EXPECT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  EXPECT_EQ(rig.manager.sent.size(), reads);  // no scene preparation
}

TEST(RequestKeys, WithKeyPartReplacesOnlyThePart) {
  EXPECT_EQ(WithKeyPart("40000000000000040000000000000009", 2U),
            std::optional<std::string>("42000000000000040000000000000009"));
  EXPECT_FALSE(WithKeyPart("k-reset", 2U).has_value());
  EXPECT_FALSE(WithKeyPart("40000000000000040000000000000009", 64U).has_value());
}

// RP-09 (test_runtime.py `scene_preparation_refuses_not_ready_but_not_a_
// moved_generation`): only an authoritative Idle cycle prepares the scene.
TEST(CycleOwner, AScenePreparationOutsideIdleIsRefusedAuthoringNotReady) {
  CycleRig rig;
  rig.Start();
  rig.Post(2U, "prepare_applied_scene", {{"expected_applied_record_digest", Text("sha256:applied")}}, "k-scene");
  ASSERT_FALSE(rig.replies.refused.empty());
  EXPECT_EQ(rig.replies.refused.back().second.code(), "authoring_not_ready");
}

// RP-09: a closed authoring admission (F8 `authoring_allowed` false) refuses
// the preparation with `authoring_not_ready` before any scene request.
TEST(CycleOwner, AScenePreparationWithTheAuthoringAdmissionClosedIsRefused) {
  CycleRig rig;
  rig.Cell(false);
  rig.Post(1U, "prepare_applied_scene", {{"expected_applied_record_digest", Text("sha256:applied")}}, "k-scene");
  ASSERT_FALSE(rig.replies.refused.empty());
  EXPECT_EQ(rig.replies.refused.back().second.code(), "authoring_not_ready");
  EXPECT_TRUE(rig.manager.sent.empty());
}

// RP-09 (test_runtime.py `scene_preparation_failure_blocks_run_until_idle_
// reset_converges`): a failed preparation refuses the next Run.
TEST(CycleOwner, AFailedScenePreparationBlocksTheNextRun) {
  CycleRig rig;
  rig.Post(1U, "prepare_applied_scene", {{"expected_applied_record_digest", Text("sha256:applied")}}, "k-scene");
  ASSERT_EQ(rig.manager.sent.size(), 1U);
  EXPECT_EQ(rig.manager.sent.back().command, "applied_selection");
  rig.RefuseManager("run_start_projection_unavailable", {}, "no projection");
  // runtime.py `prepare_applied_scene`: the reply stays at completion
  // (Headless reads the result), so the failure is the reply.
  EXPECT_TRUE(rig.replies.accepted.empty());
  ASSERT_EQ(rig.replies.refused.size(), 1U);
  EXPECT_EQ(rig.replies.refused.back().second.code(), "program_scene_preparation_failed");
  const Object frame = FrameOf(rig.owner);
  const Object &cycle = frame;  // the frame is flat (control state v6)
  EXPECT_EQ(Member(Member(cycle, "failure").as_object(), "code"), Text("program_scene_preparation_failed"));
  rig.Post(2U, "start_run", CycleRig::StartMembers(), "k-start2");
  ASSERT_FALSE(rig.replies.refused.empty());
  EXPECT_EQ(rig.replies.refused.back().second.code(), "program_scene_preparation_failed");
}

// RP-14 with `reload_initial_scene`: the Reset converges the Applied scene
// (`_prepare_scene_after_reset`) on L2 before it releases.
TEST(CycleOwner, AResetWithReloadPreparesTheAppliedSceneOnTheManager) {
  CycleRig rig;
  rig.Start();
  rig.Post(2U, "reset_cycle", {{"reload_initial_scene", CanonicalValue(true)}},
           "k-reset");
  rig.ProgramEnd();
  rig.AnswerHost("close_run", {});
  ASSERT_FALSE(rig.manager.sent.empty());
  EXPECT_EQ(rig.manager.sent.back().command, "applied_selection");
  EXPECT_EQ(rig.owner.state(), CycleState::kResetting);
  // A Reset's row keeps the Reset's own step while the scene is prepared
  // (Composer RUNNER_COMMAND_STEPS.reset rejects `preparing_scene`).
  const Object frame = FrameOf(rig.owner);
  const Object &row = Member(Member(frame, "runner_commands").as_object(), "in_progress").as_object();
  EXPECT_EQ(Member(row, "kind"), Text("reset"));
  EXPECT_EQ(Member(row, "step"), Text("restoring_scene"));
}

// NM-7: published at once, then at most every 50 ms (the latest state).
TEST(StatusRateBound, AChangeIsPublishedAtOnceThenAtMostEveryFiftyMilliseconds) {
  StatusRate rate;
  EXPECT_TRUE(rate.Changed(0));
  EXPECT_FALSE(rate.Changed(10 * kMs));
  EXPECT_FALSE(rate.Changed(20 * kMs));
  EXPECT_EQ(rate.Deadline(), std::optional<Nanoseconds>(50 * kMs));
  EXPECT_FALSE(rate.Due(49 * kMs));
  EXPECT_TRUE(rate.Due(50 * kMs));
  EXPECT_FALSE(rate.Deadline().has_value());
  EXPECT_TRUE(rate.Changed(200 * kMs));
}

// OD-467 (f): the rig's P2 sink receives the transition frames of a start
// without a status deadline, each different from the one before, and the
// read model is the last of them. (The product's P2 slot may replace a frame
// not yet written: every transition reaches readers only with 0.4.2 deltas.)
TEST(StatusRateBound, TransitionFramesReachTheSinkWithoutAStatusDeadline) {
  CycleRig rig;
  const std::size_t before = rig.frames.frames.size();
  // Accepted (`admitting`), then `starting_run`, `starting` and `claiming`,
  // all at the same instant: each step is a transition.
  rig.StartToClaim();
  ASSERT_GT(rig.frames.frames.size(), before + 1U);
  for (std::size_t i = before + 1U; i < rig.frames.frames.size(); ++i)
    EXPECT_NE(CanonicalValue(rig.frames.frames[i - 1U]), CanonicalValue(rig.frames.frames[i]));
  EXPECT_FALSE(rig.engine.loop.NextDeadline().has_value());
  ASSERT_NE(rig.frames.read, nullptr);
  EXPECT_EQ(rig.frames.read->program_cycle, CanonicalValue(rig.frames.frames.back()));
  // The engine's cycle frame (Headless stamps `program_control_state.v7`).
  EXPECT_TRUE(Member(rig.frames.frames.back(), "cycle_generation").is_number());
}

// OD-467 (f), NM-7: progress alone (a running wait's read value) is in the
// read model at once and sent at once, then at most every 50 ms (the newest).
TEST(StatusRateBound, ProgressAloneIsSentAtMostEveryFiftyMilliseconds) {
  CycleRig rig;
  auto utc = std::make_shared<std::int64_t>(1'700'000'000'000'000'000);
  rig.starter.utc = [utc] { return *utc += 1; };
  rig.Start();
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  rig.engine.AdvanceAndSettle(50 * kMs);
  rig.engine.AdvanceAndSettle(50 * kMs);
  ASSERT_FALSE(rig.engine.loop.NextDeadline().has_value());
  RunOwner &owner = *rig.owner.run_owner();
  const auto shown = [](const CanonicalValue &frame) {
    const CanonicalValue &waits = Member(Member(frame.as_object(), "run").as_object(), "node_wait_values");
    const CanonicalValue &wait = Member(waits.as_object(), "a");
    return wait.is_object() ? Member(wait.as_object(), "value") : CanonicalValue();
  };
  const auto observe = [&](const std::int64_t value) {
    // The leaf's image index (C6: the owner finds the record by it): `a`
    // is the one-leaf tree's root, index 0.
    owner.Observed(NodeAttempt{1U, "a", 1U, 0U},
                   WaitObservation{WaitObservation::Kind::kKey, "count", IntegerValue(value), {}, std::nullopt, {}});
    rig.engine.Settle();  // the status is built when the loop goes idle
  };
  const std::size_t before = rig.frames.frames.size();
  observe(1);
  ASSERT_EQ(rig.frames.frames.size(), before + 1U);  // the window was free: at once
  EXPECT_EQ(shown(CanonicalValue(rig.frames.frames.back())), IntegerValue(1));
  observe(2);
  observe(3);
  EXPECT_EQ(rig.frames.frames.size(), before + 1U);  // inside the window: batched
  EXPECT_EQ(shown(rig.frames.read->program_cycle), IntegerValue(3));  // the read model is current
  ASSERT_TRUE(rig.engine.loop.NextDeadline().has_value());
  rig.engine.AdvanceAndSettle(50 * kMs);
  ASSERT_EQ(rig.frames.frames.size(), before + 2U);  // one frame, the newest
  EXPECT_EQ(shown(CanonicalValue(rig.frames.frames.back())), IntegerValue(3));
  // A transition inside a window is sent at once and carries the progress.
  observe(4);
  rig.PostFact("run_scope", {{"program_run_id", IntegerValue(1)}},
                      {{"scope", CanonicalValue(Object{{"hold_revision", IntegerValue(2)},
                                                       {"held_node_indices", CanonicalValue(CanonicalValue::Array{IntegerValue(0)})}})},
                       {"program_run_hold", CanonicalValue(Object{{"frozen", Text("none")}})}});
  rig.engine.Settle();
  ASSERT_GT(rig.frames.frames.size(), before + 2U);
  EXPECT_EQ(shown(CanonicalValue(rig.frames.frames.back())), IntegerValue(4));
  EXPECT_FALSE(rig.engine.loop.NextDeadline().has_value());  // nothing left to send
}

// OD-467 (f), the defect: a run that ends inside the window during a Reset
// (stopping -> stopped -> no longer named, all at one instant) keeps its
// terminal status in the read model (`read_run`), and the rig's P2 sink
// received the transient terminal frame. (The product's P2 slot may replace
// that frame before it is written; readers keep the terminal status through
// `read_run`.)
TEST(StatusRateBound, ARunEndingInsideTheWindowDuringAResetKeepsItsTerminalStatusInTheReadModel) {
  CycleRig rig;
  rig.Start();
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  const std::size_t before = rig.frames.frames.size();
  rig.Post(2U, "reset_cycle", {}, "50000000000000090000000000000002");
  ASSERT_EQ(rig.owner.state(), CycleState::kResetting);
  rig.ProgramEnd();
  rig.AnswerReleases();
  ASSERT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  // read_run (OD-470 (w): the Manager's, kept from the P2 stream): the
  // run's last status sent is its terminal one.
  const CanonicalValue *last_run = nullptr;
  for (const auto &frame : rig.frames.frames)
    if (const CanonicalValue &run = Member(frame, "run"); run.is_object())
      last_run = &run;
  ASSERT_NE(last_run, nullptr);
  EXPECT_EQ(Member(last_run->as_object(), "state"), Text("stopped"));
  // cycle_status: the current frame, which no longer names the run.
  ASSERT_NE(rig.frames.read, nullptr);
  EXPECT_TRUE(Member(rig.frames.read->program_cycle.as_object(), "program_run_id").is_null());
  // The stream: the run's terminal frame was sent, then the idle cycle.
  bool terminal = false;
  for (std::size_t i = before; i < rig.frames.frames.size(); ++i) {
    const CanonicalValue &run = Member(rig.frames.frames[i], "run");
    terminal = terminal || (run.is_object() && Member(run.as_object(), "state") == Text("stopped"));
  }
  EXPECT_TRUE(terminal) << "the run's end never reached the rig's sink";
  EXPECT_EQ(Member(rig.frames.frames.back(), "state"), Text("idle_after_reset"));
  EXPECT_TRUE(Member(rig.frames.frames.back(), "program_run_id").is_null());
}

// OD-467 (1): the Stop the engine sends for a Reset of a running run leaves
// the loop before the status is built and before the command's reply.
TEST(CycleOwner, AResetsStopIsSentBeforeTheStatusBuildAndTheReply) {
  CycleRig rig;
  rig.engine.leaves.scripts["a"] = Waits(LeafScript::Kind::kWaitRequest);
  rig.Start();
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  const CycleFrame *const before_read = rig.frames.read.get();
  const std::size_t before_replies = rig.replies.accepted.size();
  bool sent = false;
  rig.engine.host.on_send = [&](const SentRequest &request) {
    if (request.command != "stop_program_run")
      return;
    sent = true;
    EXPECT_EQ(rig.frames.read.get(), before_read) << "the status was built before the Stop was sent";
    EXPECT_EQ(rig.replies.accepted.size(), before_replies) << "the reply was sent before the Stop";
  };
  rig.Post(2U, "reset_cycle", {}, "50000000000000090000000000000003");
  rig.engine.host.on_send = nullptr;
  EXPECT_TRUE(sent);
  EXPECT_NE(rig.frames.read.get(), before_read);
  EXPECT_EQ(rig.replies.accepted.size(), before_replies + 1U);
}

// OD-467 (1): a failure pause's Stop leaves the loop before the status that
// shows the pause is built.
TEST(CycleOwner, AFailurePausesStopIsSentBeforeTheStatusBuild) {
  CycleRig rig;
  rig.starter.policy = RecoveryPolicy::kPauseForOperator;
  rig.starter.groups = {{"a", {"arm"}}};  // the pause stops the leaf's own group
  LeafScript script;
  script.kind = LeafScript::Kind::kWaitRequest;
  rig.engine.leaves.scripts["a"] = script;
  rig.Start();
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  const CycleFrame *const before_read = rig.frames.read.get();
  bool sent = false;
  rig.engine.host.on_send = [&](const SentRequest &request) {
    if (request.command != "stop_program_selection")
      return;
    sent = true;
    EXPECT_EQ(rig.frames.read.get(), before_read) << "the status was built before the pause's Stop was sent";
  };
  rig.FailOperations({rig.Last("clear_outside_change")->request_id});
  rig.engine.host.on_send = nullptr;
  EXPECT_TRUE(sent);
  EXPECT_NE(rig.frames.read.get(), before_read);
}

// OC-459: every run revision change reaches a published frame (its run and
// its runtime controls), also when two changes fall inside one window; a
// value write fenced on the revision published before the change is stale,
// one fenced on the revision published after it is admitted.
TEST(StatusRateBound, EveryRunRevisionChangeReachesThePublishedFrame) {
  CycleRig rig;
  rig.Start();
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  ASSERT_NE(rig.owner.run_owner(), nullptr);
  rig.engine.AdvanceAndSettle(50 * kMs);
  const auto published_revision = [&rig] {
    const Object &frame = rig.frames.frames.back();
    const CanonicalValue &run = Member(frame, "run_revision");
    EXPECT_EQ(Member(Member(frame, "run").as_object(), "run_revision"), run);
    EXPECT_EQ(Member(Member(frame, "runtime_controls").as_object(), "run_revision"), run);
    return run;
  };
  const CanonicalValue before = published_revision();
  EXPECT_EQ(before, IntegerValue(static_cast<std::int64_t>(rig.owner.run_owner()->revision())));
  // Two hold changes of the running run (a group's Stop, then its Run), the
  // second inside the first's window.
  const auto scope = [&rig](const std::int64_t hold_revision, CanonicalValue::Array held) {
    rig.PostFact("run_scope", {{"program_run_id", IntegerValue(1)}},
                        {{"scope", CanonicalValue(Object{{"hold_revision", IntegerValue(hold_revision)},
                                                         {"held_node_indices", CanonicalValue(std::move(held))}})},
                         {"program_run_hold", CanonicalValue(Object{{"frozen", Text("none")}})}});
    rig.engine.Settle();
  };
  scope(2, CanonicalValue::Array{IntegerValue(0)});
  rig.engine.AdvanceAndSettle(10 * kMs);
  scope(3, CanonicalValue::Array{});
  const std::uint64_t revision = rig.owner.run_owner()->revision();
  ASSERT_GT(revision, static_cast<std::uint64_t>(before.as_number()));
  rig.engine.AdvanceAndSettle(50 * kMs);
  EXPECT_EQ(published_revision(), IntegerValue(static_cast<std::int64_t>(revision)));
  EXPECT_FALSE(rig.engine.loop.NextDeadline().has_value());  // nothing left unpublished
  // The fence: the earlier published revision is stale, the current one is admitted.
  const auto write = [&rig](const std::uint64_t reply, const CanonicalValue &expected, const std::string &key) {
    rig.Post(reply, "write_runtime_blackboard",
             {{"program_run_id", IntegerValue(1)}, {"expected_run_revision", expected},
              {"key", Text("not_declared")}, {"value", IntegerValue(1)}},
             key);
  };
  write(2U, before, "40000000000000090000000000000002");
  ASSERT_FALSE(rig.replies.refused.empty());
  EXPECT_EQ(rig.replies.refused.back().first, 2U);
  EXPECT_EQ(rig.replies.refused.back().second.code(), "program_runtime_control_stale");
  EXPECT_FALSE(std::any_of(rig.replies.accepted.begin(), rig.replies.accepted.end(),
                           [](const auto &reply) { return reply.first == 2U; }));
  write(3U, IntegerValue(static_cast<std::int64_t>(revision)), "40000000000000090000000000000003");
  EXPECT_TRUE(std::any_of(rig.replies.accepted.begin(), rig.replies.accepted.end(),
                          [](const auto &reply) { return reply.first == 3U; }));
}

// F5 (coordinator ruling 2026-12-07): the run-revision fence of a manual
// handover is the cycle owner's, before acceptance (the run owner applies
// the command in the same turn and does not check it again). A handover
// fenced on a revision that is not the run's is refused
// `program_runtime_control_stale` as its row, and nothing is sent.
TEST(CycleOwner, AManualHandoverOnAStaleRunRevisionIsRefusedBeforeAcceptance) {
  CycleRig rig;
  rig.Start();
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  const std::uint64_t revision = rig.owner.run_owner()->revision();
  const auto operation = Obj(
      {{"request_context", Obj({{"request_key", Text("40000000000000090000000000000004")},
                                {"source_label", Text("manyforge_behavior")}})},
       {"program_revision", Text("sha256:program")},
       {"program_binding_id", Text("binding")},
       {"program_run_id", IntegerValue(1)},
       {"expected_graph_revision", Text("sha256:graph")},
       {"expected_retained_bundle_id", Text("bundle")},
       {"expected_scene_revision", CanonicalValue()},
       {"participants",
        Arr({Obj({{"target", Obj({{"component_id", Text("tool")}, {"command_target_id", Text("main")}})},
                  {"required_capability_id", Text("tcp.set")},
                  {"action_span", CanonicalValue()},
                  {"payload", Obj({{"kind", Text("set_tcp")}, {"tcp", Obj({{"kind", Text("current")}})}})}})})},
       {"manual_handover", Obj({{"claim_generation", IntegerValue(5)},
                                {"program_run_id", IntegerValue(1)},
                                {"hold_revision", IntegerValue(4)}})}});
  // As the GUI sends it, through P1 and the port's decoder (C13).
  const CanonicalValue request(Object{
      {"program_run_id", IntegerValue(1)},
      {"body", Obj({{"request_key", Text("40000000000000090000000000000004")},
                    {"source_label", Text("operator")},
                    {"program_run_id", IntegerValue(1)},
                    {"reason", Text("operator takes the tool")},
                    {"expected_run_revision", IntegerValue(static_cast<std::int64_t>(revision + 1000U))},
                    {"operation", operation}})}});
  auto decoded = DecodeP1("prepare_manual_handover", request);
  ASSERT_TRUE(std::holds_alternative<OperatorCommand>(decoded));
  const std::size_t sent = rig.engine.host.sent.size();
  rig.PostRaw(2U, std::get<OperatorCommand>(std::move(decoded)), "40000000000000090000000000000004");
  ASSERT_FALSE(rig.replies.refused.empty());
  EXPECT_EQ(rig.replies.refused.back().first, 2U);
  EXPECT_EQ(rig.replies.refused.back().second.code(), "program_runtime_control_stale");
  EXPECT_FALSE(std::any_of(rig.replies.accepted.begin(), rig.replies.accepted.end(),
                           [](const auto &reply) { return reply.first == 2U; }));
  EXPECT_EQ(rig.engine.host.sent.size(), sent);
}

// OD-467 (1), (f): a command's reply is sent only once the read model (P1's
// `cycle_status` reads) and the stream show its row, also inside the NM-7
// window: the client follows the row from the reply on and never finds it
// missing.
TEST(StatusRateBound, ACommandsReplyFollowsAPublishedFrameThatShowsItsRow) {
  CycleRig rig;
  rig.Start();
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  // The start's coalesced rest is published at the first window's end (a
  // publication at that instant); a second window then passes quietly, so
  // the next change is published at once.
  rig.engine.AdvanceAndSettle(50 * kMs);
  rig.engine.AdvanceAndSettle(50 * kMs);
  ASSERT_FALSE(rig.engine.loop.NextDeadline().has_value());
  std::vector<std::uint64_t> checked;  // the replies, each checked as it was sent
  rig.replies.on_accepted = [&rig, &checked](const std::uint64_t reply, const Object &row) {
    checked.push_back(reply);
    ASSERT_FALSE(rig.frames.frames.empty());
    const auto read = rig.frames.read;  // the read model (OD-470 (w): the Manager's, from P2)
    ASSERT_NE(read, nullptr);
    const CanonicalValue &key = Member(row, "request_key");
    const std::vector<const Object *> frames{&rig.frames.frames.back(), &read->program_cycle.as_object()};
    for (const Object *frame : frames) {
      const Object &commands = Member(*frame, "runner_commands").as_object();
      bool shown = false;
      if (const CanonicalValue &current = Member(commands, "in_progress"); current.is_object())
        shown = Member(current.as_object(), "request_key") == key;
      for (const auto &ended : Member(commands, "ended").as_array())
        shown = shown || Member(ended.as_object(), "request_key") == key;
      EXPECT_TRUE(shown) << "the reply went before a frame showing its row";
    }
  };
  // A run change publishes at once and opens a window at this instant.
  const std::size_t before = rig.frames.frames.size();
  rig.PostFact("run_scope", {{"program_run_id", IntegerValue(1)}},
                      {{"scope", CanonicalValue(Object{{"hold_revision", IntegerValue(2)},
                                                       {"held_node_indices", CanonicalValue(CanonicalValue::Array{})}})},
                       {"program_run_hold", CanonicalValue(Object{{"frozen", Text("none")}})}});
  rig.engine.Settle();
  ASSERT_EQ(rig.frames.frames.size(), before + 1U);
  // Two commands inside that window, at the same instant.
  const auto write = [&rig](const std::uint64_t reply, const std::string &key) {
    rig.Post(reply, "write_runtime_blackboard",
             {{"program_run_id", IntegerValue(1)},
              {"expected_run_revision", IntegerValue(static_cast<std::int64_t>(rig.owner.run_owner()->revision()))},
              {"key", Text("not_declared")}, {"value", IntegerValue(1)}},
             key);
  };
  write(2U, "40000000000000090000000000000002");
  write(3U, "40000000000000090000000000000003");
  // Both accepted, each once.
  EXPECT_EQ(checked, (std::vector<std::uint64_t>{2U, 3U}));
}

// ---------------------------------------------------------------------------
// S2.5: History on P4, the cycle's claim and evidence, stored-value commands.
// ---------------------------------------------------------------------------

using Submitted = history_test::HistoryCapture;

const CanonicalValue &Field(const CanonicalValue &value, const char *name) {
  static const CanonicalValue missing;
  const CanonicalValue *member = value.find_object_member(name);
  return member != nullptr ? *member : missing;
}

UtcClock FixedUtc() {
  return [] { return std::int64_t{1'700'000'000'000'000'000}; };
}

// runtime.py `_record_run_started`, `_NodeAttemptHistory`, `_record_run_finished`.
TEST(CycleHistory, ARunsStartItsAttemptsAndItsEndGoToHistory) {
  CycleRig rig;
  Submitted records;
  HistoryRecorder history(records, rig.engine.clock, FixedUtc(), rig.engine.log, "0123456789abcdef");
  rig.owner.SetHistory(&history);
  rig.Start();
  ASSERT_EQ(records.events.size(), 1U);
  EXPECT_EQ(Field(records.events[0], "event"), Text("program_run_started"));
  EXPECT_EQ(Field(records.events[0], "outcome"), Text("started"));
  EXPECT_EQ(Field(Field(records.events[0], "facts"), "scenario_id"), Text("s"));
  EXPECT_EQ(Field(Field(records.events[0], "facts"), "request_key"), Text("k-start"));
  rig.ProgramEnd();  // the host ends the run; the waiting leaf is ended
  ASSERT_EQ(records.attempts.size(), 1U);
  EXPECT_EQ(Field(records.attempts[0], "node_instance_id"), Text("a"));
  EXPECT_EQ(Field(records.attempts[0], "node_id"), Text("motion.move_to_pose"));
  // OD-448: an attempt the run's end ended is interrupted, with its error.
  EXPECT_EQ(Field(records.attempts[0], "outcome"), Text("interrupted"));
  EXPECT_EQ(Field(Field(records.attempts[0], "error"), "code"), Text("program_node_interrupted"));
  ASSERT_EQ(records.events.size(), 2U);
  EXPECT_EQ(Field(records.events[1], "event"), Text("program_run_finished"));
  EXPECT_EQ(Field(records.events[1], "outcome"), Text("stopped"));
  EXPECT_EQ(history.refused(), 0U);
}

// OD-455 test 3, on the loop: the count deadline is the cycle owner's (the
// loop's NextDeadline includes it, no run is woken for it), and the counts
// are written at the turn at that deadline, not before.
TEST(CycleHistory, TheLoopTurnsAtTheCountDeadline) {
  CycleRig rig;
  rig.WithHistory();
  rig.Start();
  const auto counts = [&rig] {
    std::size_t found = 0U;
    for (const auto &record : rig.records.records)
      found += Field(record, "schema_version") == Text("manyforge.program_node_counts.v1");
    return found;
  };
  // OD-673: the leaf's attempts complete in the step they started; the
  // first is recorded, its identical repeat counted.
  for (std::uint64_t id = 1U; id <= 2U; ++id) {
    const NodeAttempt attempt{1U, "a", id};
    rig.history->AttemptStarted(attempt);
    AttemptRecordFacts facts;
    facts.attempt = attempt;
    facts.node_id = "test.wait";
    facts.outcome = link::P4AttemptOutcome::succeeded;
    rig.history->AttemptFinished(std::move(facts), true);
  }
  const Nanoseconds due = rig.engine.clock.Now() + kNodeCountsPeriod;
  ASSERT_EQ(rig.history->Deadline(), std::optional(due));
  ASSERT_TRUE(rig.engine.loop.NextDeadline().has_value());
  EXPECT_LE(*rig.engine.loop.NextDeadline(), due);
  rig.engine.clock.Advance(due - 1 - rig.engine.clock.Now());
  rig.engine.Settle();
  EXPECT_EQ(counts(), 0U);
  // With the status published, the loop's next turn is the count deadline.
  EXPECT_EQ(rig.owner.Deadline(), std::optional(due));
  EXPECT_EQ(rig.engine.loop.NextDeadline(), std::optional(due));
  rig.engine.clock.Advance(1);
  rig.engine.Settle();
  ASSERT_EQ(counts(), 1U);
  EXPECT_EQ(Field(rig.records.records.back(), "reason"), Text("period"));
  EXPECT_FALSE(rig.history->Deadline().has_value());
}

// OD-455 test 7, the alarm: F8's cell latch rising saves the active run's
// flight recorder, once per rise.
TEST(CycleHistory, ACellLatchSavesTheRunsFlightRecorderOncePerRise) {
  CycleRig rig;
  rig.WithHistory();
  rig.Start();
  const auto latch = [&rig](const bool latched) {
    rig.PostFact(
        "cell", {},
        {{"admission_generation", IntegerValue(41)},
         {"authoring_allowed", CanonicalValue(true)},
         {"cell_latch",
          CanonicalValue(Object{
              {"causes", CanonicalValue(CanonicalValue::Array{CanonicalValue(Object{
                             {"component_id", Text("arm")},
                             {"kind", Text("fault")},
                             {"reason", CanonicalValue(Object{{"code", Text("component_fault")}})}})})},
              {"latched", CanonicalValue(latched)}})}});
    rig.engine.Settle();
  };
  const auto saves = [&rig] {
    std::vector<CanonicalValue> found;
    for (const auto &record : rig.records.records)
      if (Field(record, "schema_version") == Text("manyforge.program_flight_recorder.v1"))
        found.push_back(record);
    return found;
  };
  latch(true);
  ASSERT_EQ(saves().size(), 1U);
  EXPECT_EQ(Field(Field(saves()[0], "trigger"), "kind"), Text("cell_latched"));
  EXPECT_EQ(Field(Field(saves()[0], "trigger"), "code"), Text("component_fault"));
  EXPECT_EQ(Field(saves()[0], "program_run_id"), CanonicalValue(1.0));
  latch(true);  // still latched: no new save
  EXPECT_EQ(saves().size(), 1U);
  latch(false);
  latch(true);
  EXPECT_EQ(saves().size(), 2U);
  EXPECT_EQ(rig.history->refused(), 0U);
}

// runtime.py `_record_reset`: every Reset's outcome, refused ones too.
TEST(CycleHistory, EveryResetsOutcomeIsAP4Record) {
  CycleRig rig;
  Submitted records;
  HistoryRecorder history(records, rig.engine.clock, FixedUtc(), rig.engine.log, "0123456789abcdef");
  rig.owner.SetHistory(&history);
  rig.Post(1U, "reset_cycle",
           {{"reset_robot_position", CanonicalValue(true)}}, "k-r1");
  ASSERT_EQ(records.records.size(), 1U);
  const CanonicalValue &refused = records.records[0];
  EXPECT_EQ(Field(refused, "schema_version"), Text("manyforge.program_reset_outcome.v1"));
  EXPECT_EQ(Field(refused, "outcome"), Text("refused"));
  EXPECT_EQ(Field(Field(refused, "error"), "code"), Text("program_cycle_reset_position_unavailable"));
  EXPECT_EQ(Field(Field(refused, "reset"), "reset_robot_position"), CanonicalValue(true));
  EXPECT_EQ(Field(refused, "request_key"), Text("k-r1"));
  rig.Start();
  rig.Post(2U, "reset_cycle", {{"reset_stored_values", CanonicalValue(true)}},
           "k-reset");
  rig.ProgramEnd();
  rig.AnswerReleases();  // both links' close_run, the rule reset, the claim
  ASSERT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  ASSERT_EQ(records.records.size(), 2U);
  const CanonicalValue &done = records.records[1];
  EXPECT_EQ(Field(done, "outcome"), Text("succeeded"));
  EXPECT_EQ(done.find_object_member("error"), nullptr);
  EXPECT_EQ(Field(Field(done, "reset"), "reset_stored_values"), CanonicalValue(true));
  EXPECT_EQ(Field(Field(done, "reset"), "program_run_id"), IntegerValue(1));
}

// The six-member cycle status the Manager validates (ValidateProgramCycleStatus)
// comes from the cycle frame.
TEST(CycleHistory, TheCycleFrameCarriesTheClaimAndTheTerminalEvidence) {
  CycleRig rig;
  rig.Start();
  const Object running = FrameOf(rig.owner);  // flat (control state v6)
  EXPECT_EQ(Member(running, "program_run_id"), IntegerValue(1));
  EXPECT_EQ(Member(running, "cycle_claim_generation"), IntegerValue(5));
  EXPECT_TRUE(Member(running, "terminal_or_settlement_reference").is_null());
  // The accepted Reset is the Kernel proof's, never a frame member
  // (ProgramCycleFrameDTO forbids it).
  EXPECT_EQ(std::count_if(running.begin(), running.end(), [](const auto &m) { return m.first == "accepted_reset"; }),
            0);
  rig.ProgramEnd();
  const auto frame = std::make_shared<const CycleFrame>(rig.owner.Frame());
  const auto &terminal = frame->program_cycle.as_object();
  EXPECT_EQ(Member(terminal, "state"), Text("terminal_awaiting_reset"));
  EXPECT_TRUE(content_identity::is_sha256_digest(
      Member(terminal, "terminal_or_settlement_reference").as_string()));
  // The KernelCycleStatus published with the frame (OD-470 (w): the
  // Manager projects it from P2; before: P3's ProjectCycle).
  EXPECT_EQ(Member(frame->kernel_cycle_status, "cycle_claim_generation"), IntegerValue(5));
  EXPECT_EQ(Member(frame->kernel_cycle_status, "terminal_or_settlement_reference"),
            Member(terminal, "terminal_or_settlement_reference"));
}

[[nodiscard]] std::set<std::string> KeysOf(const Object &object) {
  std::set<std::string> keys;
  for (const auto &[key, value] : object)
    keys.insert(key);
  return keys;
}

// S2.7 A: the frame, its run status and its runtime controls carry exactly
// the members their consumers validate (all strict: extra members refused).
TEST(CycleStatus, TheFrameRunAndRuntimeControlsCarryExactlyTheirConsumersMembers) {
  CycleRig rig;
  // manyforge_headless_api/program_cycle.py:314-343 (ProgramCycleStatusDTO)
  // and :395-405 (ProgramCycleFrameDTO; run_end optional, always sent).
  const std::set<std::string> frame_members{
      "cycle_generation", "state", "program_run_id", "cycle_claim_generation",
      "terminal_or_settlement_reference", "execution_control_revision", "causal_request_key",
      "current_command_kind", "runner_commands", "failure", "failure_releases", "reset_phase", "reset_options",
      "reset_robot_position", "allowed_commands", "run_revision", "node_status_revision",
      "runtime_control_revision", "recovery_offer", "run", "runtime_controls", "run_end"};
  const Object idle = FrameOf(rig.owner);
  EXPECT_EQ(KeysOf(idle), frame_members);
  for (const char *none : {"program_run_id", "run", "runtime_controls", "run_revision", "node_status_revision",
                           "runtime_control_revision", "recovery_offer", "run_end", "causal_request_key"})
    EXPECT_TRUE(Member(idle, none).is_null()) << none;
  // programRuntime.ts:184-186: each allowed command names its target.
  for (const auto &command : Member(idle, "allowed_commands").as_array())
    EXPECT_EQ(KeysOf(command.as_object()),
              (std::set<std::string>{"command_kind", "semantic_target", "allowed", "disabled_reason"}));
  // runtime.py `allowed_by_state`: the runner's kinds, sorted.
  std::vector<std::string> kinds;
  for (const auto &command : Member(idle, "allowed_commands").as_array())
    kinds.push_back(Member(command.as_object(), "command_kind").as_string());
  EXPECT_EQ(kinds, (std::vector<std::string>{
                       "execution_recovery", "halt", "operation_reset",
                       "operation_start", "operation_stop", "program_discard_halt", "program_manual_handover",
                       "program_manual_result_stage", "program_motion_resume", "program_motion_start",
                       "program_motion_stop", "program_reset", "program_resume_halt", "program_run",
                       "program_runtime_blackboard_write", "runtime_scale", "stop_all"}));

  rig.Start();
  const Object running = FrameOf(rig.owner);
  EXPECT_EQ(KeysOf(running), frame_members);
  EXPECT_GT(Member(running, "execution_control_revision").as_number(),
            Member(idle, "execution_control_revision").as_number());
  // program_cycle.py:224-232 (RunnerCommandRowDTO) and :204-212 (CommandEndDTO).
  const auto &ended = Member(Member(running, "runner_commands").as_object(), "ended").as_array();
  ASSERT_FALSE(ended.empty());
  const Object &start = ended[0].as_object();
  EXPECT_EQ(KeysOf(start), (std::set<std::string>{"kind", "request_key", "step", "accepted_at_ns", "end"}));
  EXPECT_EQ(Member(start, "kind"), Text("start"));
  EXPECT_EQ(KeysOf(Member(start, "end").as_object()),
            (std::set<std::string>{"outcome", "error", "finished_at_ns"}));
  EXPECT_TRUE(Member(Member(start, "end").as_object(), "error").is_null());

  // manyforge_headless_api/service.py:2277-2300 (expected_fields) with
  // :2339 (+ operation_failures; run_end optional, always sent), and
  // values_revision (W13, OD-470 (ao)).
  const Object &run = Member(running, "run").as_object();
  EXPECT_EQ(KeysOf(run),
            (std::set<std::string>{"active_operation_count", "capture", "error", "halt", "look_ahead",
                                   "motion_marks", "node_io_write_details", "node_running_since_utc_ns", "node_status_revision",
                                   "node_statuses", "node_wait_values", "operation_failures", "origin", "owner_id",
                                   "reason_code", "run_revision", "run_end", "schema_version", "state",
                                   "tree_status", "values_revision"}));
  EXPECT_EQ(Member(run, "schema_version"), Text("manyforge.program_run_status.v11"));
  EXPECT_EQ(Member(run, "look_ahead"), CanonicalValue(CanonicalValue::Array{}));
  EXPECT_EQ(Member(run, "motion_marks"), CanonicalValue(Object{}));
  EXPECT_EQ(Member(run, "node_io_write_details"), CanonicalValue(Object{}));
  EXPECT_EQ(Member(running, "run_revision"), Member(run, "run_revision"));
  EXPECT_EQ(Member(running, "node_status_revision"), Member(run, "node_status_revision"));
  EXPECT_EQ(Member(running, "run_end"), Member(run, "run_end"));

  // programRuntime.ts:1484-1489 (parseProgramRuntimeControlProjection).
  const Object &controls = Member(running, "runtime_controls").as_object();
  EXPECT_EQ(KeysOf(controls),
            (std::set<std::string>{"schema_version", "owner_id", "program_run_id", "run_revision",
                                   "runtime_controls", "recovery_offer", "recovery_offers", "operator_questions",
                                   "execution_selections"}));
  EXPECT_EQ(Member(controls, "schema_version"), Text("manyforge.program_runtime_control_projection.v11"));
  EXPECT_EQ(Member(controls, "program_run_id"), Member(running, "program_run_id"));
  EXPECT_EQ(Member(controls, "run_revision"), Member(running, "run_revision"));
  // programRuntime.ts:1055-1057 (parseProgramRuntimeControlsSnapshot).
  const Object &snapshot = Member(controls, "runtime_controls").as_object();
  EXPECT_EQ(KeysOf(snapshot), (std::set<std::string>{"schema_version", "program_run_id", "runtime_control_revision",
                                                      "recovery_fences", "retry_counts", "audit"}));
  EXPECT_EQ(Member(running, "runtime_control_revision"), Member(snapshot, "runtime_control_revision"));
  // programRuntime.ts:1299 and 1307-1311 (parseExecutionSelectionControls):
  // the built-in `all` is always there.
  const Object &selections = Member(controls, "execution_selections").as_object();
  EXPECT_EQ(KeysOf(selections), (std::set<std::string>{"hold_revision", "motion_held", "groups"}));
  const auto &groups = Member(selections, "groups").as_array();
  ASSERT_EQ(groups.size(), 1U);
  EXPECT_EQ(Member(groups[0].as_object(), "group_id"), Text("all"));
  // program.py `_resolve_execution_selections`: `all` is every node of the
  // tree, also with no named group.
  EXPECT_NE(Member(groups[0].as_object(), "node_count"), IntegerValue(0));
  EXPECT_EQ(KeysOf(groups[0].as_object()),
            (std::set<std::string>{"group_id", "node_count", "held_node_count", "ordinary_held_node_count",
                                   "state", "stop_allowed", "start_allowed", "start_unavailable_reason",
                                   "resume_allowed", "resume_unavailable_reason", "runtime_scale_selector",
                                   "runtime_scale_unavailable_reason", "resource_ids", "stopped_by",
                                   "stopped_by_node_instance_id"}));

  // A Reset in progress is the cycle's lifecycle command, with its key.
  rig.Post(2U, "reset_cycle", {}, "k-reset");
  const Object resetting = FrameOf(rig.owner);
  EXPECT_EQ(KeysOf(resetting), frame_members);
  EXPECT_EQ(Member(resetting, "current_command_kind"), Text("program_reset"));
  EXPECT_EQ(Member(resetting, "causal_request_key"), Text("k-reset"));
  EXPECT_EQ(Member(Member(Member(resetting, "runner_commands").as_object(), "in_progress").as_object(), "kind"),
            Text("reset"));
}

class OneKeyApplied final : public AppliedValueSource {
 public:
  std::variant<AppliedValues, TypedError> FromApplied(const AppliedProgram &applied, const CatalogParameterRules *) override {
    seen.push_back(cycle_rig::AppliedJson(applied));
    ProgramValuesInput input;
    KeyDeclaration key;
    key.key = "count";
    key.type = "int64";
    key.persistence = KeyPersistence::kPersistent;
    key.initial = IntegerValue(0);
    input.keys = {key};
    auto compiled = ProgramValues::Compile(std::move(input));
    AppliedValues values;
    values.activation.record_digest = "sha256:applied";
    values.activation.project_path = "/projects/cell";
    values.activation.program = std::get<std::shared_ptr<const ProgramValues>>(std::move(compiled));
    values.activation.apply_id = 1U;
    values.scenario_id = "s";
    values.program_revision = "p1";
    return values;
  }
  std::vector<Object> seen;
};

/// OD-498 (b), OD-487 item 4 (before: the cycle journal's
/// `HasPersistentRequest`): a completed stored-value request is the owner's
/// memory. Once its row left the kept ended rows (R3: a resent key within
/// them gets its row back), the resent key is refused
/// `persistent_key_request_replayed`, and nothing is read or sent.
void ExpectStoredRequestReplayed(CycleRig &rig, const std::uint64_t reply, const Object &edit,
                                 const std::string &key) {
  for (std::uint64_t i = 0U; i < kMaximumEndedCommandRows; ++i)
    rig.Post(900U + i, "resume_motion", {}, "k-evict-" + std::to_string(i));
  const std::size_t reads = rig.manager.sent.size();
  const std::size_t host = rig.engine.host.sent.size();
  rig.Post(reply, "set_persistent_value", edit, key);
  ASSERT_FALSE(rig.replies.refused.empty());
  EXPECT_EQ(rig.replies.refused.back().first, reply);
  EXPECT_EQ(rig.replies.refused.back().second.code(), "persistent_key_request_replayed");
  EXPECT_EQ(rig.manager.sent.size(), reads);
  EXPECT_EQ(rig.engine.host.sent.size(), host);
}

// runtime.py `_persistent_edit`: one row, accepted at once, applied once.
TEST(CycleHistory, AStoredValueEditIsARowThatReadsTheAppliedProgramAndIsAppliedOnce) {
  CycleRig rig;
  // Without the register or the Applied Program's facts: refused, typed.
  rig.Post(1U, "set_persistent_value", {}, "k-none");
  ASSERT_EQ(rig.replies.refused.size(), 1U);
  EXPECT_EQ(rig.replies.refused[0].second.code(), "persistent_key_register_unavailable");

  const auto directory = std::filesystem::temp_directory_path() /
                         ("program-engine-cycle-values-" + std::to_string(::getpid()));
  std::filesystem::remove_all(directory);
  std::filesystem::create_directories(directory);
  {
    auto opened = PersistentRegister::Open(directory, "0123456789abcdef", rig.engine.log);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<PersistentRegister>>(opened));
    auto stored = std::get<std::unique_ptr<PersistentRegister>>(std::move(opened));
    OneKeyApplied applied;
    rig.owner.SetStoredValues(stored.get(), &applied);
    const Object edit{{"request_key", Text("k-set")},     {"source_label", Text("operator_ui")},
                      {"project_path", Text("/projects/cell")}, {"key", Text("count")},
                      {"expected_program_revision", Text("p1")}, {"value", IntegerValue(4)}};
    rig.Post(2U, "set_persistent_value", edit, "k-set");
    ASSERT_EQ(rig.replies.accepted.back().first, 2U);  // at acceptance ("applying")
    ASSERT_EQ(rig.manager.sent.back().command, "applied_selection");
    // AppliedReads: the selection, then the artifacts it names (S1.10b).
    rig.AnswerAppliedArtifacts();
    ASSERT_EQ(applied.seen.size(), 1U);
    EXPECT_EQ(stored->Values("/projects/cell").at("count").value, IntegerValue(4));
    // A resent key gets its kept row; nothing is applied again.
    const std::size_t reads = rig.manager.sent.size();
    rig.Post(3U, "set_persistent_value", edit, "k-set");
    EXPECT_EQ(rig.replies.accepted.back().first, 3U);
    EXPECT_EQ(rig.manager.sent.size(), reads);
    ExpectStoredRequestReplayed(rig, 4U, edit, "k-set");
    rig.owner.SetStoredValues(nullptr, nullptr);
  }
  std::filesystem::remove_all(directory);
}

// runtime.py `node_availability`: the Manager names identities (S1.10b); the
// loop reads each artifact by identity, then the join (the starter's).
TEST(CycleHistory, NodeAvailabilityReadsTheArtifactsByIdentityAndAnswersTheJoin) {
  CycleRig rig;
  const Object identities{{"graph_revision", Text("graph")},
                          {"node_environment_digest", Text("sha256:env")},
                          {"program_binding_id", Text("binding")},
                          {"program_revision", Text("p1")},
                          {"retained_bundle_id", Text("bundle")},
                          {"scenario_id", Text("s")},
                          {"source", CanonicalValue(Object{{"record_digest", Text("sha256:applied")}})}};
  rig.Post(5U, "node_availability", {{"applied", CanonicalValue(identities)}});
  // OD-499 (60) P1: the selection first; it names the request's identities.
  ASSERT_EQ(rig.manager.sent.back().command, "applied_selection");
  Object selection = CycleRig::Selection();
  for (auto &[name, value] : selection)
    if (name == "node_environment_digest")
      value = Text("sha256:env");
  rig.AnswerManager(CycleRig::Read("applied_selection", std::move(selection)));
  ASSERT_EQ(rig.manager.sent.back().command, "applied_program");
  // Each answer carries a mark the join's input is checked by (typed
  // artifacts: before S9b the marks were the documents' JSON text).
  rig.AnswerManager(CycleRig::ProgramArtifact(Obj({{"node_id", Text("sequence")}, {"instance_id", Text("root")},
                                                   {"parameters", Obj({})}, {"children", Arr({})}})));
  ASSERT_EQ(rig.manager.sent.back().command, "applied_binding");
  rig.AnswerManager(CycleRig::BindingArtifact());
  ASSERT_EQ(rig.manager.sent.back().command, "program_frame_facts");
  rig.AnswerManager(CycleRig::FrameFacts());
  ASSERT_EQ(rig.manager.sent.back().command, "node_environment");
  rig.AnswerManager(CycleRig::Environment("graph", "bundle", "sha256:env"));  // the identities' environment
  // The owner facts: the Manager graph (L2), then the host's targets (L1).
  ASSERT_EQ(rig.manager.sent.back().command, "manager_graph");
  Object graph = CycleRig::ManagerGraph();
  for (auto &[name, value] : graph)
    if (name == "value") {
      Object marked = value.as_object();
      for (auto &[member, text] : marked)
        if (member == "schema_version")
          text = Text("manyforge.manager_graph.g");
      value = Obj(std::move(marked));
    }
  rig.AnswerManager(graph);
  rig.AnswerHost("targets", CycleRig::Targets(true));
  ASSERT_EQ(rig.replies.answered.size(), 1U);
  EXPECT_EQ(Member(Member(rig.starter.availability_applied, "manager_graph").as_object(), "schema_version"),
            Text("manyforge.manager_graph.g"));
  ASSERT_TRUE(rig.starter.availability_targets.has_value());
  EXPECT_EQ(Member(Member(*rig.starter.availability_targets, "identity").as_object(), "graph_revision"),
            Text("graph"));
  EXPECT_EQ(rig.replies.answered[0].first, 5U);
  const CanonicalValue &value = rig.replies.answered[0].second;
  EXPECT_EQ(Field(value, "schema_version"), Text("manyforge.program_node_availability.v2"));
  EXPECT_EQ(Field(Field(value, "source"), "program_binding_id"), Text("binding"));
  EXPECT_TRUE(content_identity::is_sha256_digest(Field(Field(value, "source"), "content_digest").as_string()));
  const auto &program = Member(rig.starter.availability_applied, "program").as_object();
  EXPECT_EQ(Member(Member(program, "tree").as_object(), "instance_id"), Text("root"));
  EXPECT_EQ(Member(Member(rig.starter.availability_applied, "program_binding").as_object(), "program_binding_id"),
            Text("binding"));
  // A read: no command row, so a command in progress does not make it busy.
  EXPECT_TRUE(rig.replies.refused.empty());
  rig.Post(6U, "node_availability", {{"applied", CanonicalValue(Object{})}});
  ASSERT_EQ(rig.replies.refused.size(), 1U);
  EXPECT_EQ(rig.replies.refused[0].second.code(), "program_engine_request_invalid");
}

}  // namespace
}  // namespace manyforge::program_engine::test

namespace manyforge::program_engine::test {
namespace {

// runtime.py `start_run`: a failure after the claim is an accepted start that
// failed; it names its cause and that a Reset is needed.
TEST(CycleOwner, AFailureAfterTheClaimIsAStartThatFailedAndNeedsAReset) {
  CycleRig rig;
  rig.starter.build_refusal =
      TypedError::Make("program_run_admission_failed", ErrorReason::assistant_projection_missing);
  rig.Start();
  EXPECT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  const Object frame = FrameOf(rig.owner);
  const auto &failure = Member(frame, "failure").as_object();
  EXPECT_EQ(Member(failure, "code"), Text("program_run_started_then_failed"));
  const auto &details = Member(failure, "details").as_object();
  EXPECT_EQ(Member(details, "needs_reset"), CanonicalValue(true));
  EXPECT_EQ(Member(details, "claim_generation"), IntegerValue(5));
  const auto &cause = Member(failure, "cause").as_object();
  EXPECT_EQ(Member(cause, "code"), Text("program_run_admission_failed"));
  EXPECT_EQ(Member(cause, "reason"), Text("assistant_projection_missing"));
  // OD-470 (bd) C-264 (before: no reference, so the Reset's evidence was
  // null): 0.4.0's `proven_no_effect` settlement of the start is the
  // cycle's terminal reference, the Reset's settlement evidence.
  const std::string settlement = content_identity::sha256_digest(content_identity::canonical_json(CanonicalValue(
      Object{{"schema_version", Text("manyforge.program_cycle_start_settlement.v2")},
             {"kind", Text("proven_no_effect")},
             // The claim as the host's receipt carries it (the schema's
             // writer over the typed claim: every member, as ClaimJson).
             {"claim", cycle_rig::JsonOf(OwnedTable::Complete("CellAdmissionClaim", Member(rig.StartClaim(), "claim"))
                                              .as<link::CellAdmissionClaim>(),
                                         "CellAdmissionClaim")},
             {"program_run_id", IntegerValue(1)},
             {"prepared_scene", CanonicalValue(Object{})}})));
  EXPECT_EQ(Member(frame, "terminal_or_settlement_reference"), Text(settlement));
}

// A cause whose details already name a member the start adds: each member
// once, the start's value (before: a duplicate member, so the frame could not
// be encoded and the turn ended in the engine's internal error). The cause
// carries its code, not its details (OD-547 (3)).
TEST(CycleOwner, AStartedThenFailedCauseWithTheSameDetailNamesKeepsEachMemberOnce) {
  CycleRig rig;
  link::ErrorDetailsProgramRunIn cause_details;
  cause_details.program_run_id = 99;
  rig.starter.build_refusal = TypedError::Encode(
      "program_run_admission_failed", ErrorReason::assistant_projection_missing, cause_details);
  rig.Start();
  const Object frame = FrameOf(rig.owner);  // canonical_json of it must not throw
  EXPECT_NO_THROW(static_cast<void>(content_identity::canonical_json(CanonicalValue(frame))));
  const auto &failure = Member(frame, "failure").as_object();
  const auto &details = Member(failure, "details").as_object();
  std::size_t runs = 0U;
  for (const auto &[name, value] : details)
    runs += name == "program_run_id" ? 1U : 0U;
  EXPECT_EQ(runs, 1U);
  EXPECT_EQ(Member(details, "program_run_id"), IntegerValue(1));
  const auto &cause = Member(failure, "cause").as_object();
  EXPECT_EQ(Member(cause, "code"), Text("program_run_admission_failed"));
  for (const auto &[name, value] : cause)
    EXPECT_NE(name, "details");
}

/// The row's end shown in the frame (the newest ended row).
[[nodiscard]] Object LastEnd(const CycleOwner &owner) {
  const Object frame = FrameOf(owner);
  const auto &ended = Member(Member(frame, "runner_commands").as_object(), "ended").as_array();
  if (ended.empty()) {
    ADD_FAILURE() << "no ended row";
    return {};
  }
  return Member(ended.front().as_object(), "end").as_object();
}

// OD-470 (bd) C-081 (before: the start was refused with the cycle Idle and
// the host's claim orphaned): a claim receipt that names another intent is
// kept and ends the start terminal with the same code; the Reset releases it.
TEST(CycleOwner, AMismatchedClaimReceiptEndsTheStartTerminalKeepingTheClaim) {
  CycleRig rig;
  rig.StartToClaim();
  Object receipt = rig.StartClaim();
  for (auto &[name, value] : receipt)
    if (name == "claim")
      value = CanonicalValue(Object{{"claim_generation", IntegerValue(5)},
                                    {"acquired_admission_generation", IntegerValue(41)},
                                    {"intent", [&rig] {  // another intent: another request key
                                       Object other = rig.IntentSent().as_object();
                                       PutMember(other, "request_key", Text("other-intent"));
                                       return Obj(std::move(other));
                                     }()}});
  rig.AnswerHost("cell_admission_acquire", receipt);
  EXPECT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  const Object frame = FrameOf(rig.owner);
  EXPECT_EQ(Member(frame, "cycle_claim_generation"), IntegerValue(5));
  EXPECT_EQ(Member(Member(frame, "failure").as_object(), "code"), Text("program_cycle_reconciliation_required"));
  EXPECT_TRUE(Member(frame, "terminal_or_settlement_reference").is_string());
  EXPECT_EQ(EndMember(LastEnd(rig.owner), "code"), Text("program_cycle_reconciliation_required"));
}

// OD-470 (ay): the node-availability join moved from the Manager's start
// check into the run start, after the selection's checks, with its codes,
// details and producer.
TEST(CycleOwner, AStartWhoseSelectionIsNotTheActiveEnvironmentIsRefusedStale) {
  CycleRig rig;
  rig.Post(1U, "start_run", CycleRig::StartMembers(), "k-start");
  rig.AnswerSelection();
  rig.AnswerManager(CycleRig::Environment("graph-other"));
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.manager.sent.back().command, "node_environment");  // nothing after it
  const Object end = LastEnd(rig.owner);
  EXPECT_EQ(EndMember(end, "code"), Text("program_node_availability_stale"));
  EXPECT_EQ(Member(EndMember(end, "details").as_object(), "mismatched_fields"),
            CanonicalValue(CanonicalValue::Array{Text("graph_revision")}));
}

// OD-498 (a) B-4: the stale availability's details are typed as 0.4.1's
// (error_details.yaml program_node_availability_stale): the mismatched
// fields, and the node environment digests {active, applied}.
TEST(CycleOwner, AStaleAvailabilityNamesItsFieldsAndBothEnvironmentDigests) {
  CycleRig rig;
  rig.Post(1U, "start_run", CycleRig::StartMembers(), "k-start");
  rig.AnswerSelection();
  rig.AnswerManager(CycleRig::Environment("graph", "bundle-other", "sha256:active"));
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  const Object end = LastEnd(rig.owner);
  EXPECT_EQ(EndMember(end, "code"), Text("program_node_availability_stale"));
  const Object &details = EndMember(end, "details").as_object();
  // A list keeps its first item plus its total on the carriers (OD-547 (2)).
  EXPECT_EQ(Member(details, "mismatched_fields"), CanonicalValue(CanonicalValue::Array{Text("node_environment_digest")}));
  EXPECT_EQ(Member(details, "mismatched_fields_total"), IntegerValue(2));
  EXPECT_EQ(Member(details, "node_environment_digest"),
            Obj({{"active", Text("sha256:active")}, {"applied", Text("sha256:environment")}}));
}

// OD-498 (a) B-3: a readiness refusal for a rule hold names every blocking
// component, typed (error_details.yaml rule_holds), with the rule and scope.
TEST(CycleOwner, ARuleHoldReadinessRefusalCarriesItsComponentIdsTyped) {
  CycleRig rig;
  rig.Post(1U, "start_run", CycleRig::StartMembers(), "k-start");
  rig.AnswerSelection();
  rig.AnswerManager(CycleRig::Environment());
  rig.AnswerManager(CycleRig::Readiness(
      false, {Obj({{"code", Text("rule_holds")},
                   {"rule_id", Text("door")},
                   {"scope", Text("everything")},
                   {"component_ids", Arr({Text("arm"), Text("gripper")})}})}));
  EXPECT_EQ(rig.Last("cell_admission_acquire"), nullptr);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  const Object end = LastEnd(rig.owner);
  EXPECT_EQ(EndMember(end, "code"), Text("rule_holds"));
  const Object &details = EndMember(end, "details").as_object();
  // The first component plus the total (lean_cut, OD-547 (2)).
  EXPECT_EQ(Member(details, "component_ids"), Arr({Text("arm")}));
  EXPECT_EQ(Member(details, "component_ids_total"), IntegerValue(2));
  EXPECT_EQ(Member(details, "rule_id"), Text("door"));
  EXPECT_EQ(Member(details, "scope"), Text("everything"));
}

TEST(CycleOwner, AStartWhoseInstalledPaletteIsNotTheActiveEnvironmentIsRefusedStale) {
  CycleRig rig;
  rig.Post(1U, "start_run", CycleRig::StartMembers(), "k-start");
  rig.AnswerSelection();
  Object environment = CycleRig::Environment();
  for (auto &[name, value] : environment)
    if (name == "value") {
      Object active = value.as_object();
      PutMember(active, "installed_environment_digest", Text("sha256:installed"));
      value = CanonicalValue(std::move(active));
    }
  rig.AnswerManager(environment);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  const Object end = LastEnd(rig.owner);
  EXPECT_EQ(EndMember(end, "code"), Text("program_node_availability_stale"));
}

/// Records the link faults the cycle owner latches.
class LinkFaults final : public PublicationFaultLatch {
 public:
  std::optional<std::string> LatchPublicationFault(const TypedError &) override { return std::nullopt; }
  bool ClearPublicationFault(std::string_view) override { return false; }
  void LatchLinkFault(const LinkId link, const TypedError &fault) override {
    codes.emplace_back(LinkConnectionLostCode(link));
    faults.push_back(fault);
  }
  std::vector<std::string> codes;
  std::vector<TypedError> faults;
};

// OD-470 (bd) (before: a lost link failed the runs and latched nothing): a
// lost engine link latches the component fault with its connection-lost code.
TEST(CycleOwner, ALostEngineLinkLatchesTheFaultWithItsConnectionLostCode) {
  CycleRig rig;
  LinkFaults faults;
  rig.owner.SetFaultLatch(&faults);
  engine_link::LinkClosed closed;
  closed.code = "manager_connection_lost";
  closed.cause = engine_link::CloseCause::kPeerClosed;
  rig.engine.loop.LinkClosed(LinkId::kManager, closed);
  EXPECT_EQ(faults.codes, (std::vector<std::string>{"manager_connection_lost"}));
}

// C18, C19 (OD-517 E-5): a link the peer closed with its error frame
// latches the link's error whole: producer the engine, reason the close
// cause, the peer's typed error as cause; logged once. Before: the bare
// code (no producer, no reason) and the peer's error frame dropped.
TEST(CycleOwner, ALinkClosedWithThePeersErrorLatchesItAsTheCause) {
  CycleRig rig;
  LinkFaults faults;
  rig.owner.SetFaultLatch(&faults);
  const auto peer = engine_link::CodeError(engine_link::kExecutionHostReceiver.own_frame_invalid_code,
                                           link::ErrorReason::fact_not_encoded_for_edges,
                                           engine_link::kExecutionHostReceiver.producer);
  engine_link::LinkClosed closed;
  closed.code = "execution_owner_connection_lost";
  closed.cause = engine_link::CloseCause::kPeerError;
  closed.error_frame = engine_link::EncodeErrorFrame(engine_link::Link::kL1, peer).value_or(std::string());
  ASSERT_FALSE(closed.error_frame.empty());
  const std::size_t logged = rig.engine.log.lines.size();
  rig.engine.loop.LinkClosed(LinkId::kExecutionHost, closed);
  ASSERT_EQ(faults.faults.size(), 1U);
  const TypedError &fault = faults.faults[0];
  EXPECT_EQ(fault.code(), "execution_owner_connection_lost");
  EXPECT_EQ(fault.producer(), kEngineProducer);
  EXPECT_EQ(fault.reason(), std::optional(link::ErrorReason::peer_error));
  const link::ErrorCause *cause = fault.cause();
  ASSERT_NE(cause, nullptr);
  EXPECT_EQ(cause->code()->string_view(), engine_link::kExecutionHostReceiver.own_frame_invalid_code);
  EXPECT_EQ(cause->reason(), std::optional(link::ErrorReason::fact_not_encoded_for_edges));
  EXPECT_EQ(cause->producer()->string_view(), engine_link::kExecutionHostReceiver.producer);
  ASSERT_EQ(rig.engine.log.lines.size(), logged + 1U);
  EXPECT_EQ(rig.engine.log.lines.back().first, "execution_owner_connection_lost");
  EXPECT_NE(rig.engine.log.lines.back().second.find("fact_not_encoded_for_edges"), std::string::npos);
}

/// F3 of run 1: a Program Stop (`program_end`), with the leaf `a` still
/// stopping or not.
void ProgramStopScope(CycleRig &rig, const bool stopping) {
  const CanonicalValue none(CanonicalValue::Array{});
  rig.PostFact("run_scope", {{"program_run_id", IntegerValue(1)}},
                      {{"scope", CanonicalValue(Object{{"hold_revision", IntegerValue(2)},
                                                       {"held_node_indices", none},
                                                       {"stopping_node_indices",
                                                        stopping ? CanonicalValue(CanonicalValue::Array{IntegerValue(0)}) : none},
                                                       {"faulted_node_indices", none},
                                                       {"ready_node_indices", none}})},
                       {"program_run_hold", CanonicalValue(Object{{"frozen", Text("program_end")}})}});
  rig.engine.Settle();
}

// OD-470 (bi) (decision 125, E12): a Stop whose outcome the controller has
// reported, then the link lost: the run stays `stopped` (before: failed
// with the link's code); the fault is latched.
TEST(CycleOwner, ALinkLostAfterTheStopsReportedOutcomeLeavesTheRunStopped) {
  CycleRig rig;
  rig.engine.leaves.scripts["a"] = Waits(LeafScript::Kind::kWaitRequest);
  LinkFaults faults;
  rig.owner.SetFaultLatch(&faults);
  rig.Start();
  ProgramStopScope(rig, false);
  engine_link::LinkClosed closed;
  closed.code = "execution_owner_connection_lost";
  closed.cause = engine_link::CloseCause::kPeerClosed;
  rig.engine.loop.LinkClosed(LinkId::kExecutionHost, closed);
  ASSERT_NE(rig.owner.run_owner(), nullptr);
  EXPECT_EQ(rig.owner.run_owner()->state(), RunState::kStopped);
  EXPECT_EQ(faults.codes, (std::vector<std::string>{"execution_owner_connection_lost"}));
}

// OD-470 (bi): the link lost while the Stop's outcome is unknown (a node
// still stopping): the run fails with the link's code (C-291); the fault is
// latched.
TEST(CycleOwner, ALinkLostWhileTheStopsOutcomeIsUnknownFailsTheRunWithTheLinkCode) {
  CycleRig rig;
  rig.engine.leaves.scripts["a"] = Waits(LeafScript::Kind::kWaitRequest);
  LinkFaults faults;
  rig.owner.SetFaultLatch(&faults);
  rig.Start();
  ProgramStopScope(rig, true);
  engine_link::LinkClosed closed;
  closed.code = "execution_owner_connection_lost";
  closed.cause = engine_link::CloseCause::kPeerClosed;
  rig.engine.loop.LinkClosed(LinkId::kExecutionHost, closed);
  ASSERT_NE(rig.owner.run_owner(), nullptr);
  EXPECT_EQ(rig.owner.run_owner()->state(), RunState::kFailed);
  // OD-520 (4): the failure is the status's `error`; `reason_code` is null.
  const Object status = rig.owner.run_owner()->StatusObject();
  EXPECT_TRUE(Member(status, "reason_code").is_null());
  EXPECT_EQ(Member(Member(status, "error").as_object(), "code"), Text("execution_owner_connection_lost"));
  EXPECT_EQ(faults.codes, (std::vector<std::string>{"execution_owner_connection_lost"}));
}


// runtime.py 6201-6250: an offer's `reset_cycle` runs the ordinary Reset on
// the action's row, keyed with the action key's nested-Reset part (3); the
// cycle shows a Reset (`program_reset`) caused by that key.
TEST(CycleOwner, AnOffersResetCycleRunsTheResetUnderTheActionsNestedKey) {
  CycleRig rig;
  // OD-499 (63) R1: the node's motion is a complete target_submit (accepted,
  // then its F4), as a motion node's.
  rig.engine.leaves.scripts["a"] = Waits(LeafScript::Kind::kWaitSubmit);
  rig.Start();
  const SentRequest *sent = rig.Last("submit");
  ASSERT_NE(sent, nullptr);
  rig.engine.Accept(sent->request_id);
  const CanonicalValue none(CanonicalValue::Array{});
  rig.PostFact("run_scope", {{"program_run_id", IntegerValue(1)}},
                      {{"scope", CanonicalValue(Object{{"hold_revision", IntegerValue(2)},
                                                       {"held_node_indices", CanonicalValue(CanonicalValue::Array{IntegerValue(0)})},
                                                       {"stopping_node_indices", none},
                                                       {"faulted_node_indices", none},
                                                       {"ready_node_indices", none}})},
                       {"program_run_hold", CanonicalValue(Object{{"frozen", Text("none")}})}});
  const CanonicalValue id = IntegerValue(static_cast<std::int64_t>(sent->request_id));
  const Object participant{{"state", Text("stopped")},
                           {"resources", CanonicalValue(CanonicalValue::Array{Text("arm")})},
                           // ParticipantExecutionFactKind is closed: the
                           // operator Stop's preemption (before: `stopped`).
                           {"terminal_fact", CanonicalValue(Object{{"kind", Text("preempted_by_addressed_stop")},
                                                                   {"effect", Text("effect_settled")}})}};
  rig.PostFact(
      "operation_assessment", {{"request_id", id}},
      {{"operation", CanonicalValue(Object{{"state", Text("stopped")},
                                           {"stop_event_id", IntegerValue(3)},
                                           {"operation_id", id},
                                           {"operation_revision", IntegerValue(2)},
                                           {"participants", CanonicalValue(CanonicalValue::Array{
                                                                CanonicalValue(participant)})}})},
       {"operation_id", id},
       {"recovery_assessment",
        CanonicalValue(Object{{"recovery_class", Text("ordinary_operator_stop")},
                              {"status", Text("retry_ready")},
                              {"reason_code", Text("")},
                              {"assessment_revision", IntegerValue(2)},
                              {"execution_state", Text("Stopped")},
                              {"backend_stop_confirmed", CanonicalValue(true)},
                              {"stop_event_id", IntegerValue(3)},
                              {"retry_admissible", CanonicalValue(true)},
                              {"allowed_actions", CanonicalValue(CanonicalValue::Array{
                                                      Text("replan_from_stopped_state"), Text("reset_cycle")})}})},
       {"recovery_participants", none}});
  rig.engine.Settle();
  ASSERT_NE(rig.owner.run_owner(), nullptr);
  const auto offers = rig.owner.run_owner()->Offers();
  ASSERT_EQ(offers.size(), 1U);
  ASSERT_NE(std::find(offers[0].actions.begin(), offers[0].actions.end(), "reset_cycle"), offers[0].actions.end());
  rig.Post(2U, "apply_recovery_action",
           {{"offer_id", Text(offers[0].offer_id)},
            {"offer_revision", IntegerValue(static_cast<std::int64_t>(offers[0].offer_revision))},
            {"action_id", Text("reset_cycle")},
            {"source_label", Text("pendant")}},
           "40000000000000040000000000000009");
  EXPECT_EQ(rig.owner.state(), CycleState::kResetting);
  EXPECT_NE(rig.Last("stop_program_run"), nullptr);
  const Object frame = FrameOf(rig.owner);
  EXPECT_EQ(Member(frame, "current_command_kind"), Text("program_reset"));
  EXPECT_EQ(Member(frame, "causal_request_key"), Text("43000000000000040000000000000009"));
  const Object &row = Member(Member(frame, "runner_commands").as_object(), "in_progress").as_object();
  EXPECT_EQ(Member(row, "kind"), Text("recovery_action"));
  EXPECT_EQ(Member(row, "request_key"), Text("40000000000000040000000000000009"));
  EXPECT_EQ(Member(row, "step"), Text("stopping"));
  // OD-457: the run's holds are released by the operator's own key, not the
  // nested Reset's.
  const auto &releases = Member(frame, "failure_releases").as_array();
  ASSERT_EQ(releases.size(), 1U);
  EXPECT_EQ(Member(releases[0].as_object(), "request_key"), Text("40000000000000040000000000000009"));
  EXPECT_TRUE(Member(releases[0].as_object(), "node_instance_id").is_null());
}

}  // namespace
}  // namespace manyforge::program_engine::test

namespace manyforge::program_engine::test {
namespace {

// OD-650 round 4: the run is described with the rule catalog F8 carries for
// its Applied selection (RuleCatalogSnapshot), never with F6's per-rule rows,
// which may still be an earlier publication's: a rule rebound under the
// same id reads its new keys; a rule F6 has not dropped yet is not
// described; an empty catalog describes no rule.
[[nodiscard]] Object InstalledRule(const std::vector<std::string> &keys) {
  CanonicalValue::Array read;
  for (const auto &key : keys)
    read.emplace_back(Text(key));
  return {{"installed", CanonicalValue(true)}, {"read_keys", CanonicalValue(std::move(read))}, {"state", Text("clear")}};
}

[[nodiscard]] CanonicalValue StartEnd(CycleRig &rig) {
  const Object frame = FrameOf(rig.owner);
  const auto &ended = Member(Member(frame, "runner_commands").as_object(), "ended").as_array();
  if (ended.size() != 1U)
    return CanonicalValue();
  return EndMember(Member(ended[0].as_object(), "end").as_object(), "code");
}

TEST(CycleOwner, ARuleReboundUnderItsIdIsDescribedWithF8sKeys) {
  CycleRig rig;
  rig.PostFact("rule_state", {{"rule_id", Text("door")}}, InstalledRule({"x"}));  // the earlier publication's
  rig.CellCatalog(CycleRig::kRigPublication, {"door"}, {"y"});
  rig.Start();
  EXPECT_EQ(rig.starter.described_rule_catalog.rule_ids, (std::vector<std::string>{"door"}));
  EXPECT_EQ(rig.starter.described_rule_catalog.read_keys, (std::vector<std::string>{"y"}));
}

TEST(CycleOwner, ARuleF6HasNotDroppedYetIsNotDescribed) {
  CycleRig rig;
  rig.PostFact("rule_state", {{"rule_id", Text("door")}}, InstalledRule({"cell.door_open"}));
  rig.PostFact("rule_state", {{"rule_id", Text("curtain")}}, InstalledRule({"cell.curtain"}));
  rig.CellCatalog(CycleRig::kRigPublication, {"door"}, {"cell.door_open"});
  rig.Start();
  EXPECT_EQ(rig.starter.described_rule_catalog.rule_ids, (std::vector<std::string>{"door"}));
  EXPECT_EQ(rig.starter.described_rule_catalog.read_keys, (std::vector<std::string>{"cell.door_open"}));
}

TEST(CycleOwner, AnEmptyCatalogDescribesNoRuleWhateverF6StillShows) {
  CycleRig rig;
  rig.PostFact("rule_state", {{"rule_id", Text("door")}}, InstalledRule({"cell.door_open"}));
  rig.Start();  // the rig's cell fact: an empty catalog
  EXPECT_TRUE(rig.starter.described_rule_catalog.rule_ids.empty());
  EXPECT_TRUE(rig.starter.described_rule_catalog.read_keys.empty());
}

// F8 naming another selection (the Apply's fact not in yet): the host's
// `targets` read resolves it (OD-650 round 5). Its publication is newer than
// the fact: the start waits before Describe, no request outstanding, and goes
// on at the fact naming its selection, whichever of F6 and F8 came first; the
// readiness gate and the TCP check keep their order after it.
void StartToEnvironment(CycleRig &rig) {
  rig.Post(1U, "start_run", CycleRig::StartMembers(), "k-start");
  rig.AnswerSelection();
  rig.AnswerManager(CycleRig::Environment());
}

void CloseHostLink(CycleRig &rig) {
  engine_link::LinkClosed closed;
  closed.code = "execution_owner_connection_lost";
  closed.cause = engine_link::CloseCause::kPeerClosed;
  rig.engine.loop.LinkClosed(LinkId::kExecutionHost, closed);
}

TEST(CycleOwner, AStartWaitsBeforeDescribeForTheCatalogOfItsSelection) {
  CycleRig rig;
  rig.CellCatalog(CycleRig::kRigPublication - 1, {}, {}, "earlier");
  StartToEnvironment(rig);
  ASSERT_EQ(rig.engine.host.sent.back().command, "targets");  // the identity read
  EXPECT_NE(rig.manager.sent.back().command, "run_readiness");
  rig.AnswerHost("targets", CycleRig::TargetsOf(true, CycleRig::kRigPublication));
  EXPECT_NE(rig.manager.sent.back().command, "run_readiness");
  EXPECT_TRUE(rig.replies.refused.empty());
  rig.PostFact("rule_state", {{"rule_id", Text("door")}}, InstalledRule({"x"}));  // F6 first
  EXPECT_NE(rig.manager.sent.back().command, "run_readiness");
  rig.CellCatalog(CycleRig::kRigPublication, {"door"}, {"y"});
  ASSERT_EQ(rig.manager.sent.back().command, "run_readiness");
  EXPECT_EQ(rig.starter.described_rule_catalog.read_keys, (std::vector<std::string>{"y"}));
  rig.AnswerManager(CycleRig::Readiness(true));
  ASSERT_EQ(rig.engine.host.sent.back().command, "targets");  // the TCP check's read, as before
  rig.AnswerHost("targets", CycleRig::Targets(true));
  EXPECT_NE(rig.Last("cell_admission_acquire"), nullptr);
}

// OD-650 round 6: a queued A -> B -> A. Once the host's publication P is
// known, every fact below P is waited through, one naming the selection
// too: the older A arriving after P is learned does not describe the run;
// A of P does.
TEST(CycleOwner, AnOlderFactNamingTheSelectionIsWaitedThroughOnceTheHostsPublicationIsKnown) {
  CycleRig rig;
  rig.CellCatalog(CycleRig::kRigPublication - 1, {}, {}, "other");  // B
  StartToEnvironment(rig);
  rig.AnswerHost("targets", CycleRig::TargetsOf(true, CycleRig::kRigPublication));
  rig.CellCatalog(CycleRig::kRigPublication - 2, {"door"}, {"old"});  // the older A, late
  EXPECT_NE(rig.manager.sent.back().command, "run_readiness");
  EXPECT_TRUE(rig.replies.refused.empty());
  rig.CellCatalog(CycleRig::kRigPublication, {"door"}, {"y"});  // A of P
  ASSERT_EQ(rig.manager.sent.back().command, "run_readiness");
  EXPECT_EQ(rig.starter.described_rule_catalog.read_keys, (std::vector<std::string>{"y"}));
}

// The fact is of the host's publication or newer and still names another
// identity, already held (a newer F8) or arriving while the start waits: the
// selection is no longer the host's, stale. A host serving another bundle:
// stale too.
TEST(CycleOwner, ACatalogOfTheHostsPublicationOrNewerNamingAnotherIdentityRefusesTheStart) {
  {
    CycleRig rig;  // a newer F8 already held
    rig.CellCatalog(CycleRig::kRigPublication + 1, {}, {}, "later");
    StartToEnvironment(rig);
    rig.AnswerHost("targets", CycleRig::TargetsOf(true, CycleRig::kRigPublication));
    EXPECT_EQ(StartEnd(rig), Text("program_run_applied_selection_stale"));
    EXPECT_EQ(rig.manager.sent.back().command, "node_environment");  // no readiness read
  }
  {
    CycleRig rig;  // arriving while the start waits
    rig.CellCatalog(CycleRig::kRigPublication - 1, {}, {}, "earlier");
    StartToEnvironment(rig);
    rig.AnswerHost("targets", CycleRig::TargetsOf(true, CycleRig::kRigPublication));
    rig.CellCatalog(CycleRig::kRigPublication, {}, {}, "bundle", "another-binding");
    EXPECT_EQ(StartEnd(rig), Text("program_run_applied_selection_stale"));
  }
  {
    CycleRig rig;  // the host serves another bundle
    rig.CellCatalog(CycleRig::kRigPublication - 1, {}, {}, "earlier");
    StartToEnvironment(rig);
    Object targets = CycleRig::TargetsOf(true, CycleRig::kRigPublication);
    for (auto &[name, value] : targets)
      if (name == "identity") {
        Object identity = value.as_object();
        for (auto &[field, member] : identity)
          if (field == "retained_bundle_id")
            member = Text("later");
        value = CanonicalValue(std::move(identity));
      }
    rig.AnswerHost("targets", std::move(targets));
    EXPECT_EQ(StartEnd(rig), Text("program_run_applied_selection_stale"));
  }
}

// The host's link lost while the start waits, or before it reaches the wait
// (during the environment read: the kept facts stay): ended with the link's
// error, never waiting for a fact that cannot come.
TEST(CycleOwner, AWaitForTheCatalogEndsWithTheLostLinkAlsoLostBeforeItsEntry) {
  {
    CycleRig rig;
    rig.CellCatalog(CycleRig::kRigPublication - 1, {}, {}, "earlier");
    StartToEnvironment(rig);
    rig.AnswerHost("targets", CycleRig::TargetsOf(true, CycleRig::kRigPublication));
    CloseHostLink(rig);
    EXPECT_EQ(StartEnd(rig), Text("execution_owner_connection_lost"));
  }
  {
    CycleRig rig;
    rig.CellCatalog(CycleRig::kRigPublication - 1, {}, {}, "earlier");
    rig.Post(1U, "start_run", CycleRig::StartMembers(), "k-start");
    rig.AnswerSelection();
    ASSERT_EQ(rig.manager.sent.back().command, "node_environment");
    CloseHostLink(rig);
    const std::size_t host_sent = rig.engine.host.sent.size();
    rig.AnswerManager(CycleRig::Environment());
    EXPECT_EQ(StartEnd(rig), Text("execution_owner_connection_lost"));
    EXPECT_EQ(rig.engine.host.sent.size(), host_sent);  // no identity read on the lost link
  }
}

// An Apply during the start: the targets reply names a later publication
// whose catalog differs from the described one (the rule rebound): refused
// before any claim. With the same catalog the pin moves and the start claims
// (OD-510 (6)).
TEST(CycleOwner, AnApplyDuringTheStartThatChangesTheCatalogRefusesItBeforeTheClaim) {
  {
    CycleRig rig;
    rig.CellCatalog(CycleRig::kRigPublication, {"door"}, {"x"});
    rig.Post(1U, "start_run", CycleRig::StartMembers(), "k-start");
    rig.AnswerSelection();
    rig.AnswerManager(CycleRig::Environment());
    rig.AnswerManager(CycleRig::Readiness(true));
    rig.AnswerHost("targets", CycleRig::TargetsOf(true, CycleRig::kRigPublication + 1));
    rig.CellCatalog(CycleRig::kRigPublication + 1, {"door"}, {"y"});
    EXPECT_EQ(rig.Last("cell_admission_acquire"), nullptr);
    EXPECT_EQ(StartEnd(rig), Text("program_run_applied_selection_stale"));
  }
  {
    CycleRig rig;
    rig.CellCatalog(CycleRig::kRigPublication, {"door"}, {"x"});
    rig.Post(1U, "start_run", CycleRig::StartMembers(), "k-start");
    rig.AnswerSelection();
    rig.AnswerManager(CycleRig::Environment());
    rig.AnswerManager(CycleRig::Readiness(true));
    rig.AnswerHost("targets", CycleRig::TargetsOf(true, CycleRig::kRigPublication + 1));
    rig.CellCatalog(CycleRig::kRigPublication + 1, {"door"}, {"x"});
    EXPECT_NE(rig.Last("cell_admission_acquire"), nullptr);
  }
  {
    // OD-650 round 5: equal contents installed for another Program binding
    // (same bundle and graph): another identity, stale before the claim.
    CycleRig rig;
    rig.CellCatalog(CycleRig::kRigPublication, {"door"}, {"x"});
    StartToEnvironment(rig);
    rig.AnswerManager(CycleRig::Readiness(true));
    rig.AnswerHost("targets", CycleRig::TargetsOf(true, CycleRig::kRigPublication + 1));
    rig.CellCatalog(CycleRig::kRigPublication + 1, {"door"}, {"x"}, "bundle", "another-binding");
    EXPECT_EQ(rig.Last("cell_admission_acquire"), nullptr);
    EXPECT_EQ(StartEnd(rig), Text("program_run_applied_selection_stale"));
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test

namespace manyforge::program_engine::test {
namespace {

// --- S2.2: the between-runs value source at the cycle owner. ---

[[nodiscard]] CanonicalValue SequenceProgram() {
  return CanonicalValue(Object{
      {"api_version", Text("manyforge.program.v5")},
      {"program_revision", Text("p1")},
      {"catalog", CanonicalValue(Object{{"api_version", Text("manyforge.node_catalog.v4")}})},
      {"tree", CanonicalValue(Object{{"node_id", Text("sequence")},
                                     {"instance_id", Text("root")},
                                     {"parameters", CanonicalValue(Object{})},
                                     {"children", CanonicalValue(CanonicalValue::Array{})}})}});
}

[[nodiscard]] Object FrameAck() {
  return {{"accepted_sequence", Text("1")}, {"source_epoch", Text("epoch-1")}, {"status", Text("accepted")}};
}

[[nodiscard]] const Object &FrameRequest(const SentRequest &request) {
  return Member(request.members, "request").as_object();
}

// runtime.py `reconcile_persistent_values` then `_follow_idle_persistent_edit`
// (test_persistent_values.py, test_bbkey_publication.py): the Apply notice
// establishes the between-runs source; a baseline answered
// `bb_source_not_ready` waits for the host's ready fact naming no run (O20);
// an idle edit is mirrored and its row ends only once the host answered its
// frame (OD-213 part 3).
TEST(CycleBetweenRuns, AnIdleEditsRowEndsOnceItsFrameIsAnsweredAndAPendingSourceStartsOnItsReadyFact) {
  CycleRig rig;
  const auto directory = std::filesystem::temp_directory_path() /
                         ("program-engine-cycle-between-runs-" + std::to_string(::getpid()));
  std::filesystem::remove_all(directory);
  std::filesystem::create_directories(directory);
  {
    auto opened = PersistentRegister::Open(directory, "0123456789abcdef", rig.engine.log);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<PersistentRegister>>(opened));
    auto stored = std::get<std::unique_ptr<PersistentRegister>>(std::move(opened));
    OneKeyApplied applied;
    rig.owner.SetStoredValues(stored.get(), &applied);
    // F8's catalog: a Deployment rule reads `count`.
    rig.CellCatalog(CycleRig::kRigPublication, {"door"}, {"count"});
    // The Apply notice: the register follows the activation, then the source.
    const std::size_t subjects_read = rig.manager.sent.size();  // FollowSubjects' read, sent first
    rig.Post(1U, "reconcile_persistent_values", {});
    rig.AnswerAppliedArtifacts();
    ASSERT_EQ(rig.manager.sent.back().command, "applied_selection");
    rig.AnswerBetweenRunsReads(SequenceProgram());
    // The reconciliation is the engine's own step: never a runner_commands
    // row (Headless's frame lists the operator commands only).
    {
      const Object frame = FrameOf(rig.owner);
      const Object &commands = Member(frame, "runner_commands").as_object();
      EXPECT_TRUE(Member(commands, "in_progress").is_null());
      for (const auto &row : Member(commands, "ended").as_array())
        EXPECT_NE(Member(row.as_object(), "kind"), Text("reconcile_persistent_values"));
    }
    auto frames = rig.Sent("publish_program_bbkeys");
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_FALSE(frames[0]->program_run_id.has_value());
    EXPECT_TRUE(Member(FrameRequest(*frames[0]), "program_run_id").is_null());
    // O20: not ready yet; the host's ready fact for the run-less source.
    rig.RefuseHost("publish_program_bbkeys", "bb_source_not_ready", {}, "the Apply is still installing");
    ASSERT_NE(rig.owner.between_runs_source(), nullptr);
    ASSERT_NE(rig.owner.between_runs_source()->publisher(), nullptr);
    EXPECT_TRUE(rig.owner.between_runs_source()->publisher()->pending());
    rig.PostFact("value_source_ready", {{"program_run_id", CanonicalValue()}}, {});
    rig.engine.Settle();
    frames = rig.Sent("publish_program_bbkeys");
    ASSERT_EQ(frames.size(), 2U);
    EXPECT_EQ(Member(FrameRequest(*frames[1]), "kind"), Text("baseline"));
    rig.AnswerHost("publish_program_bbkeys", FrameAck());
    EXPECT_TRUE(rig.owner.between_runs_source()->publisher()->baseline_accepted());
    // OD-492 (D3): the notice's row ends once its subjects' read and their
    // current values are in.
    ASSERT_EQ(rig.manager.sent[subjects_read].command, "applied_selection");
    rig.AnswerManagerAt(subjects_read, CycleRig::Applied());
    rig.AnswerManager(CycleRig::ProgramArtifact());
    rig.AnswerManager(CycleRig::BindingArtifact());
    rig.AnswerManager(CycleRig::FrameFacts());
    ASSERT_NE(rig.Last("current_facts"), nullptr);
    rig.AnswerHost("current_facts", {{"values", CanonicalValue(CanonicalValue::Array{})}});

    // An idle edit: committed, mirrored, its row open until the answer.
    const Object edit{{"request_key", Text("k-set")},     {"source_label", Text("operator_ui")},
                      {"project_path", Text("/projects/cell")}, {"key", Text("count")},
                      {"expected_program_revision", Text("p1")}, {"value", IntegerValue(4)}};
    rig.Post(2U, "set_persistent_value", edit, "k-set");
    rig.AnswerAppliedArtifacts();
    EXPECT_EQ(stored->Values("/projects/cell").at("count").value, IntegerValue(4));
    frames = rig.Sent("publish_program_bbkeys");
    ASSERT_EQ(frames.size(), 3U);
    const auto &rows = Member(FrameRequest(*frames[2]), "values").as_array();
    ASSERT_EQ(rows.size(), 1U);
    EXPECT_EQ(Member(rows[0].as_object(), "value"), Text("4"));
    // The row is still the current command: another one meets it busy.
    rig.Post(3U, "clear_persistent_values", {{"request_key", Text("k-clear")}, {"project_path", Text("/projects/cell")}},
             "k-clear");
    ASSERT_FALSE(rig.replies.refused.empty());
    EXPECT_EQ(rig.replies.refused.back().first, 3U);
    EXPECT_EQ(rig.replies.refused.back().second.code(), "execution_control_ingress_busy");
    rig.AnswerHost("publish_program_bbkeys", FrameAck());
    EXPECT_TRUE(Member(Member(FrameOf(rig.owner), "runner_commands").as_object(), "in_progress").is_null());
    ExpectStoredRequestReplayed(rig, 4U, edit, "k-set");
    rig.owner.SetStoredValues(nullptr, nullptr);
  }
  std::filesystem::remove_all(directory);
}

// OD-470 (bg) 111: the engine declares its subjects at startup and at each
// Apply notice, with or without the stored-values register (F16), from the
// Applied Program read, then reads their current values once: a subject the
// host pushed at its install, before the declaration, still gets its value;
// a change after the snapshot is delivered. (B4: before the declaration the
// pushed fact was not kept.) The host answers as the real one does
// (EngineFactPublisher::CurrentValues): the held fact of each listed subject,
// then the result {values: [{fact, subject, value | null}]}.
TEST(CycleBetweenRuns, SubjectsDeclaredAtStartupGetTheirCurrentValuesThenTheirChanges) {
  CycleRig rig;
  const Object installed{{"installed", CanonicalValue(true)},
                         {"read_keys", CanonicalValue(CanonicalValue::Array{Text("count")})},
                         {"state", Text("clear")}};
  // F8's catalog installs `door`; the host's F6 install push, before any
  // declaration: not kept (B4).
  rig.CellCatalog(CycleRig::kRigPublication, {"door"}, {"count"});
  rig.PostFact("rule_state", {{"rule_id", Text("door")}}, installed);
  rig.engine.Settle();
  EXPECT_EQ(rig.engine.loop.LatestFact(RuleFact("door")), nullptr);
  // Startup with no register: the Applied Program read, then the declaration.
  rig.owner.EstablishBetweenRunsSource();
  rig.AnswerAppliedArtifacts();
  const SentRequest *read = rig.Last("current_facts");
  ASSERT_NE(read, nullptr);
  const Object door{{"fact", Text("rule_state")}, {"subject", CanonicalValue(Object{{"rule_id", Text("door")}})}};
  const auto &subjects = Member(read->members, "subjects").as_array();
  EXPECT_NE(std::find(subjects.begin(), subjects.end(), CanonicalValue(door)), subjects.end());
  // The real host's answer: the held facts first, then the values.
  CanonicalValue::Array values;
  for (const auto &listed : subjects) {
    Object row = listed.as_object();
    const bool held = listed == CanonicalValue(door);
    if (held)
      rig.PostFact("rule_state", {{"rule_id", Text("door")}}, installed);
    row.emplace_back("value", held ? CanonicalValue(installed) : CanonicalValue());
    values.emplace_back(std::move(row));
  }
  rig.AnswerHost("current_facts", {{"values", CanonicalValue(std::move(values))}});
  // The kept F6 value (typed), read through its JSON view.
  const auto state_of = [&rig]() -> CanonicalValue {
    const KeptFact *kept = rig.engine.loop.LatestFact(RuleFact("door"));
    if (kept == nullptr || !kept->present())
      return CanonicalValue();
    return Member(cycle_rig::JsonOf(kept->as<link::RuleStateValue>(), "RuleStateValue").as_object(), "state");
  };
  EXPECT_EQ(state_of(), Text("clear"));
  // A change after the snapshot.
  Object tripped = installed;
  for (auto &[name, value] : tripped)
    if (name == "state")
      value = Text("tripped");
  rig.PostFact("rule_state", {{"rule_id", Text("door")}}, tripped);
  rig.engine.Settle();
  EXPECT_EQ(state_of(), Text("tripped"));
}

// OD-492 (D3), C23: the Apply notice completes everything a run reads at
// start. Its row ends only once its subjects are declared and their current
// values are in; a run start meanwhile meets it busy (one command at a time),
// so no run can open on undeclared subjects (before: the row ended at once,
// the run started, and the declaration was skipped, `!run_`).
TEST(CycleBetweenRuns, TheApplyNoticeEndsOnlyOnceItsSubjectsAndTheirCurrentValuesAreIn_OD492_D3) {
  CycleRig rig;
  rig.PostFact("rule_state", {{"rule_id", Text("door")}},
               {{"installed", CanonicalValue(true)},
                {"read_keys", CanonicalValue(CanonicalValue::Array{Text("count")})},
                {"state", Text("clear")}});
  rig.engine.Settle();
  const auto replied = [&rig](const std::uint64_t reply) {
    const auto has = [reply](const auto &rows) {
      return std::any_of(rows.begin(), rows.end(), [reply](const auto &row) { return row.first == reply; });
    };
    return has(rig.replies.accepted) || has(rig.replies.refused) || has(rig.replies.answered);
  };
  rig.Post(1U, "reconcile_persistent_values", {});
  rig.Post(2U, "start_run", CycleRig::StartMembers(), "k-start");
  ASSERT_TRUE(replied(2U));
  ASSERT_FALSE(rig.replies.refused.empty());
  EXPECT_EQ(rig.replies.refused.back().first, 2U);
  EXPECT_EQ(rig.replies.refused.back().second.code(), "execution_control_ingress_busy");
  EXPECT_FALSE(replied(1U));
  rig.AnswerAppliedArtifacts();
  const SentRequest *read = rig.Last("current_facts");
  ASSERT_NE(read, nullptr);
  EXPECT_FALSE(replied(1U));
  CanonicalValue::Array values;
  for (const auto &listed : Member(read->members, "subjects").as_array()) {
    Object row = listed.as_object();
    row.emplace_back("value", CanonicalValue());
    values.emplace_back(std::move(row));
  }
  rig.AnswerHost("current_facts", {{"values", CanonicalValue(std::move(values))}});
  // Ended with its own outcome (no register in this rig: refused typed).
  ASSERT_TRUE(replied(1U));
  EXPECT_EQ(rig.replies.refused.back().first, 1U);
  EXPECT_EQ(rig.replies.refused.back().second.code(), "persistent_key_register_unavailable");
}

// OD-650 round 5 (C11/C23): F8 alone never starts a subject read. The Apply
// notice's read declares the rules of the catalog F8 carries for its
// selection: F8s changing other members (the same new rule ids) during the
// subjects' read and during their current values' read start nothing new,
// and the row ends at the one declaration's values.
[[nodiscard]] std::size_t SelectionReads(const CycleRig &rig) {
  return static_cast<std::size_t>(std::count_if(rig.manager.sent.begin(), rig.manager.sent.end(), [](const auto &sent) {
    return sent.command == "applied_selection";
  }));
}

void ChangedCell(CycleRig &rig, const std::int64_t admission) {
  rig.PostFact("cell", {},
               {{"admission_generation", IntegerValue(admission)},
                {"authoring_allowed", CanonicalValue(true)},
                {"rule_catalog", CycleRig::RuleCatalog({"door"}, {"count"})}});
}

[[nodiscard]] bool Replied(const CycleRig &rig, const std::uint64_t reply) {
  const auto has = [reply](const auto &rows) {
    return std::any_of(rows.begin(), rows.end(), [reply](const auto &row) { return row.first == reply; });
  };
  return has(rig.replies.accepted) || has(rig.replies.refused) || has(rig.replies.answered);
}

void AnswerCurrentFacts(CycleRig &rig, const SentRequest &read) {
  CanonicalValue::Array values;
  for (const auto &listed : Member(read.members, "subjects").as_array()) {
    Object row = listed.as_object();
    row.emplace_back("value", CanonicalValue());
    values.emplace_back(std::move(row));
  }
  rig.AnswerHost("current_facts", {{"values", CanonicalValue(std::move(values))}});
}

[[nodiscard]] bool DeclaresRule(const SentRequest &read, const std::string &rule) {
  const Object subject{{"fact", Text("rule_state")}, {"subject", CanonicalValue(Object{{"rule_id", Text(rule)}})}};
  const auto &subjects = Member(read.members, "subjects").as_array();
  return std::find(subjects.begin(), subjects.end(), CanonicalValue(subject)) != subjects.end();
}

TEST(CycleBetweenRuns, ChangedCellFactsDuringEachSubjectReadStartNoNewRead_OD650) {
  CycleRig rig;
  rig.Post(1U, "reconcile_persistent_values", {});
  const std::size_t reads = SelectionReads(rig);
  ChangedCell(rig, 42);  // during the subjects' Applied read
  ChangedCell(rig, 43);
  EXPECT_EQ(SelectionReads(rig), reads);
  rig.AnswerAppliedArtifacts();
  const SentRequest *values = rig.Last("current_facts");
  ASSERT_NE(values, nullptr);
  EXPECT_TRUE(DeclaresRule(*values, "door"));
  const std::size_t host_sent = rig.engine.host.sent.size();
  ChangedCell(rig, 44);  // during their current values' read
  ChangedCell(rig, 45);
  EXPECT_EQ(SelectionReads(rig), reads);
  EXPECT_EQ(rig.engine.host.sent.size(), host_sent);
  EXPECT_FALSE(Replied(rig, 1U));
  AnswerCurrentFacts(rig, *rig.Last("current_facts"));
  EXPECT_TRUE(Replied(rig, 1U));
}

// OD-492 (D3) with OD-650 round 5: the notice's read answered while F8 still
// names an earlier selection declares nothing yet; the row stays open (a
// start right after the notice meets it busy) until the F8 naming the
// selection is in and its rules' current values are read; then a start
// goes on with that catalog.
TEST(CycleBetweenRuns, TheApplyNoticeWaitsForItsSelectionsCatalogBeforeItsSubjects_OD650) {
  CycleRig rig;
  rig.CellCatalog(CycleRig::kRigPublication - 1, {"old"}, {}, "earlier");
  rig.Post(1U, "reconcile_persistent_values", {});
  rig.Post(2U, "start_run", CycleRig::StartMembers(), "k-start");
  ASSERT_FALSE(rig.replies.refused.empty());
  EXPECT_EQ(rig.replies.refused.back().second.code(), "execution_control_ingress_busy");
  rig.AnswerAppliedArtifacts();
  EXPECT_EQ(rig.Last("current_facts"), nullptr);
  EXPECT_FALSE(Replied(rig, 1U));
  rig.Post(3U, "start_run", CycleRig::StartMembers(), "k-start");
  EXPECT_EQ(rig.replies.refused.back().first, 3U);
  EXPECT_EQ(rig.replies.refused.back().second.code(), "execution_control_ingress_busy");
  rig.CellCatalog(CycleRig::kRigPublication, {"door"}, {"count"});
  const SentRequest *values = rig.Last("current_facts");
  ASSERT_NE(values, nullptr);
  EXPECT_TRUE(DeclaresRule(*values, "door"));
  EXPECT_FALSE(DeclaresRule(*values, "old"));
  EXPECT_FALSE(Replied(rig, 1U));
  AnswerCurrentFacts(rig, *values);
  ASSERT_TRUE(Replied(rig, 1U));
  rig.Post(4U, "start_run", CycleRig::StartMembers(), "k-start-4");
  rig.AnswerSelection();
  rig.AnswerManager(CycleRig::Environment());
  EXPECT_EQ(rig.manager.sent.back().command, "run_readiness");
  EXPECT_EQ(rig.starter.described_rule_catalog.rule_ids, (std::vector<std::string>{"door"}));
}

// OD-650 round 6 (C11/C24): the notice's own work ended and its read
// answered; the F8 naming its selection arrives last, and the current-facts
// read is refused at its send with a typed error. The notice settles once,
// failed (its own refusal first, C24), and the row is free without any
// further event.
TEST(CycleBetweenRuns, ARefusedCurrentFactsSendAfterALateCatalogSettlesTheNoticeOnce_OD650) {
  CycleRig rig;
  rig.CellCatalog(CycleRig::kRigPublication - 1, {"old"}, {}, "earlier");
  rig.Post(1U, "reconcile_persistent_values", {});
  rig.AnswerAppliedArtifacts();
  EXPECT_FALSE(Replied(rig, 1U));
  rig.engine.host.refusal = TypedError::Make("execution_owner_connection_lost");
  rig.CellCatalog(CycleRig::kRigPublication, {"door"}, {"count"});
  rig.engine.host.refusal.reset();
  const auto settled = std::count_if(rig.replies.refused.begin(), rig.replies.refused.end(),
                                     [](const auto &row) { return row.first == 1U; });
  ASSERT_EQ(settled, 1);
  EXPECT_EQ(rig.replies.refused.back().second.code(), "persistent_key_register_unavailable");
  EXPECT_TRUE(Member(Member(FrameOf(rig.owner), "runner_commands").as_object(), "in_progress").is_null());
  rig.Post(2U, "start_run", CycleRig::StartMembers(), "k-start");
  EXPECT_NE(rig.replies.refused.back().second.code(), "execution_control_ingress_busy");
}

// OD-467 (h): building the status never changes state: a held node's
// offer (and `offer_revision`) is computed when the run changes, so two
// frames built in a row with no change in between show the same offer.
TEST(CycleOwner, BuildingTheFrameTwiceLeavesTheOfferRevisionEqual) {
  CycleRig rig;
  rig.starter.policy = RecoveryPolicy::kPauseForOperator;
  LeafScript script;
  script.kind = LeafScript::Kind::kWaitRequest;
  rig.engine.leaves.scripts["a"] = script;
  rig.Start();
  rig.FailOperations({rig.Last("clear_outside_change")->request_id});
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  const auto offer_of = [](const Object &frame) {
    const CanonicalValue &offer = Member(frame, "recovery_offer");
    EXPECT_TRUE(offer.is_object());
    return offer.is_object() ? offer.as_object() : Object{};
  };
  const Object first = offer_of(FrameOf(rig.owner));
  const Object second = offer_of(FrameOf(rig.owner));
  ASSERT_TRUE(Member(first, "offer_revision").is_number());
  EXPECT_EQ(Member(second, "offer_revision"), Member(first, "offer_revision"));
  EXPECT_EQ(Member(second, "offer_id"), Member(first, "offer_id"));
  // The read model's frame (built when the loop went idle) shows the same offer.
  ASSERT_NE(rig.frames.read, nullptr);
  EXPECT_EQ(Member(offer_of(rig.frames.read->program_cycle.as_object()), "offer_revision"),
            Member(first, "offer_revision"));
}

// RP-11 (test_node_correction_preview.py) end to end on P1: the held
// attempt is found in the run owner's offers, the preview is answered once
// the host's identity names the captured deployment, and nothing else
// changes; another attempt is stale; another deployment is unavailable.
TEST(CycleNodePreview, TheHeldAttemptsPreviewIsAnsweredAfterTheHostsIdentityWithoutEffect) {
  CycleRig rig;
  rig.starter.policy = RecoveryPolicy::kPauseForOperator;
  rig.starter.capture = {
      {"node_policies",
       CanonicalValue(CanonicalValue::Array{CanonicalValue(Object{
           {"instance_id", Text("a")},
           {"operator_stop_policy", Text("inherit")},  // ProgramNodePolicy: every member
           {"recovery_policy", CanonicalValue(Object{{"allow_intervention", CanonicalValue(true)},
                                                     {"max_retries", IntegerValue(3)}})}})})}};
  LeafScript script;
  script.kind = LeafScript::Kind::kWaitRequest;
  rig.engine.leaves.scripts["a"] = script;
  rig.Start();
  rig.FailOperations({rig.Last("clear_outside_change")->request_id});
  ASSERT_NE(rig.owner.run_owner(), nullptr);
  const auto offers = rig.owner.run_owner()->Offers();
  ASSERT_EQ(offers.size(), 1U);
  const std::uint64_t revision = rig.owner.run_owner()->revision();
  const CycleState state = rig.owner.state();
  const std::string digest = "sha256:" + std::string(64U, 'a');
  const auto preview = [&](const std::uint64_t reply, const std::uint64_t attempt) {
    rig.engine.loop.OperatorCommandArrived(
        TypedCommand(reply, "preview_node_correction",
                     {{"request_key", Text("0123456789abcdef0123456789abcdef")},
                      {"program_run_id", IntegerValue(1)},
                      {"program_revision", Text(digest)},
                      {"program_binding_id", Text(digest)},
                      {"node_instance_id", Text("a")},
                      {"node_attempt_id", IntegerValue(static_cast<std::int64_t>(attempt))},
                      {"proposed_inputs", CanonicalValue(CanonicalValue::Array{})}},
                     "0123456789abcdef0123456789abcdef", RunId{1U}));
    rig.engine.Settle();
  };
  const std::size_t sent = rig.engine.host.sent.size();
  preview(7U, offers[0].node_attempt_id);
  ASSERT_EQ(rig.starter.preview_calls.size(), 1U);
  EXPECT_TRUE(rig.starter.preview_calls[0].held);
  EXPECT_EQ(rig.starter.preview_calls[0].run_revision, revision);
  EXPECT_TRUE(rig.replies.answered.empty());  // the host's identity first
  ASSERT_EQ(rig.engine.host.sent.size(), sent + 1U);
  EXPECT_EQ(rig.engine.host.sent.back().command, "targets");
  rig.AnswerHost("targets", {{"identity", CanonicalValue(Object{{"graph_revision", Text("graph")},
                                                                {"retained_bundle_id", Text("bundle")}})}});
  ASSERT_EQ(rig.replies.answered.size(), 1U);
  EXPECT_EQ(rig.replies.answered[0].first, 7U);
  const Object &reply = rig.replies.answered[0].second.as_object();
  EXPECT_TRUE(Member(reply, "operation").is_object());
  EXPECT_TRUE(Member(reply, "unavailable_reason").is_null());
  // Another attempt: stale, refused at once, nothing sent.
  preview(8U, offers[0].node_attempt_id + 1U);
  ASSERT_FALSE(rig.replies.refused.empty());
  EXPECT_EQ(rig.replies.refused.back().first, 8U);
  EXPECT_EQ(rig.replies.refused.back().second.code(), "program_node_preview_attempt_stale");
  EXPECT_FALSE(rig.starter.preview_calls.back().held);
  // A host serving another deployment: the preview is unavailable.
  preview(9U, offers[0].node_attempt_id);
  rig.AnswerHost("targets", {{"identity", CanonicalValue(Object{{"graph_revision", Text("graph-2")},
                                                                {"retained_bundle_id", Text("bundle")}})}});
  ASSERT_EQ(rig.replies.answered.size(), 2U);
  const Object &stale = rig.replies.answered[1].second.as_object();
  EXPECT_TRUE(Member(stale, "operation").is_null());
  EXPECT_TRUE(Member(stale, "target").is_null());
  EXPECT_EQ(Member(Member(stale, "unavailable_reason").as_object(), "code"), Text("execution_owner_unavailable"));
  // No effect: the run, its hold and the cycle are as they were; the only
  // requests were the two identity reads.
  EXPECT_EQ(rig.owner.run_owner()->revision(), revision);
  EXPECT_EQ(rig.owner.run_owner()->Offers().size(), 1U);
  EXPECT_EQ(rig.owner.state(), state);
  EXPECT_EQ(rig.engine.host.sent.size(), sent + 2U);
}

// OD-497 (29b): one rule reset in flight. The run's end and the Reset each
// ask for one; the Reset's waits for the run end's answer and is then sent
// (never lost), so the host never holds two at once.
TEST(CycleOwner, OneRuleResetInFlightAndTheNewerOneGoesAtItsAnswer_OD497_29b) {
  CycleRig rig;
  rig.Start();
  rig.ProgramEnd();
  ASSERT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  const CanonicalValue terminal = Member(rig.owner.Frame().kernel_cycle_status, "terminal_or_settlement_reference");
  ASSERT_TRUE(terminal.is_string());
  rig.Post(2U, "reset_cycle",
           {{"request_key", Text("40000000000000020000000000000002")},
            {"source_label", Text("operator_ui")},
            {"program_run_id", IntegerValue(1)},
            {"expected_cycle_generation", IntegerValue(1)},
            {"expected_claim_generation", IntegerValue(5)},
            {"terminal_reference", Text(terminal.as_string())},
            {"settlement_evidence_digest", Text(terminal.as_string())}},
           "40000000000000020000000000000002");
  rig.AnswerHost("stop_program_run", {});
  std::set<std::uint64_t> answered;
  for (bool progress = true; progress;) {
    progress = false;
    std::size_t open = 0U;
    for (const auto *reset : rig.Sent("reset_rule_activation"))
      open += answered.contains(reset->request_id) ? 0U : 1U;
    EXPECT_LE(open, 1U);
    for (const auto &request : rig.engine.host.sent)
      if ((request.command == "close_run" || request.command == "reset_rule_activation" ||
           request.command == "cell_admission_release") &&
          rig.released_answers.insert(request.request_id).second) {
        if (request.command == "cell_admission_release") {
          rig.AnswerReleaseAsHost(request);
        } else {
          answered.insert(request.request_id);
          rig.engine.Answer(request.request_id);
        }
        rig.engine.Settle();
        progress = true;
        break;  // an answer may send more: the list is read again
      }
  }
  EXPECT_EQ(rig.Sent("reset_rule_activation").size(), 2U);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
}


// ---------------------------------------------------------------------------
// OD-563 (S3): an idle Reset publishes only states every peer accepts
// (C24): the core validator (cell_admission.cpp ValidateProgramCycleStatus,
// which the Manager and the Kernel run), and the headless and browser
// shape rules (program_cycle.py ProgramCycleStatusDTO.exact_state_shape,
// programRuntime.ts parseProgramCycleStatus).
// ---------------------------------------------------------------------------

/// The published Kernel cycle status as the Manager reads it into the core
/// DTO (manager_program_state_internal.cpp), then the core validator.
[[nodiscard]] std::string CoreProblem(const Object &kernel) {
  core::ProgramCycleStatusDTO status;
  status.cycle_generation = static_cast<std::uint64_t>(Member(kernel, "cycle_generation").as_number());
  static const std::map<std::string, core::ProgramCycleStateDTO> kStates{
      {"idle_after_reset", core::ProgramCycleStateDTO::kIdleAfterReset},
      {"starting", core::ProgramCycleStateDTO::kStarting},
      {"running", core::ProgramCycleStateDTO::kRunning},
      {"resetting", core::ProgramCycleStateDTO::kResetting},
      {"terminal_awaiting_reset", core::ProgramCycleStateDTO::kTerminalAwaitingReset}};
  const auto state = kStates.find(Member(kernel, "state").as_string());
  if (state == kStates.end())
    return "state " + Member(kernel, "state").as_string();
  status.state = state->second;
  const auto count = [&kernel](const char *name) {
    const CanonicalValue &value = Member(kernel, name);
    return value.is_number() ? std::optional<std::uint64_t>(static_cast<std::uint64_t>(value.as_number()))
                             : std::nullopt;
  };
  if (const auto run = count("program_run_id"))
    status.program_run_id = core::ProgramRunNumber(*run);
  if (const auto claim = count("cycle_claim_generation"))
    status.cycle_claim_generation = core::CellAdmissionClaimGeneration(*claim);
  if (const CanonicalValue &terminal = Member(kernel, "terminal_or_settlement_reference"); terminal.is_string())
    status.terminal_or_settlement_reference = core::ContentDigest(terminal.as_string());
  if (const CanonicalValue &reset = Member(kernel, "accepted_reset"); reset.is_object()) {
    const Object &accepted = reset.as_object();
    const auto key = core::ParseRequestKey(Member(accepted, "request_key").as_string());
    if (!key.has_value())
      return "accepted_reset.request_key";
    const CanonicalValue &claim = Member(accepted, "reset_claim_generation");
    status.accepted_reset = core::AcceptedProgramResetDTO{
        *key, core::ContentDigest(Member(accepted, "request_payload_digest").as_string()),
        Member(accepted, "reload_initial_scene").as_bool(), Member(accepted, "reset_robot_position").as_bool(),
        claim.is_number() ? std::optional<core::CellAdmissionClaimGeneration>(
                                core::CellAdmissionClaimGeneration(static_cast<std::uint64_t>(claim.as_number())))
                          : std::nullopt};
  }
  return core::ValidateProgramCycleStatus(status).ok() ? std::string() : std::string("core validator refused");
}

/// The frame's state shape as program_cycle.py:389-431 and
/// programRuntime.ts:212-234 check it (the members a Reset touches).
[[nodiscard]] std::string PeerShapeProblem(const Object &frame) {
  const std::string state = Member(frame, "state").as_string();
  const bool run = !Member(frame, "program_run_id").is_null();
  const bool claim = !Member(frame, "cycle_claim_generation").is_null();
  const bool terminal = !Member(frame, "terminal_or_settlement_reference").is_null();
  const CanonicalValue &phase_value = Member(frame, "reset_phase");
  const std::string phase = phase_value.is_string() ? phase_value.as_string() : std::string();
  const CanonicalValue &options = Member(frame, "reset_options");
  const CanonicalValue &kind = Member(frame, "current_command_kind");
  const bool reset_kind = kind.is_string() && kind.as_string() == "program_reset";
  const bool reload = options.is_object() && Member(options.as_object(), "reload_initial_scene").as_bool();
  const bool position = options.is_object() && Member(options.as_object(), "reset_robot_position").as_bool();
  if (state == "idle_after_reset" && (run || claim || terminal))
    return "Idle shape";
  if (state != "idle_after_reset" && !run) {
    if (state == "starting") {
      if (claim)
        return "starting with a claim and no run";
    } else if (state == "terminal_awaiting_reset") {
      if (claim || terminal)
        return "no-run terminal has a claim or reference";
    } else if (state != "resetting") {
      return "active cycle without its run";
    }
    if ((state == "resetting" || !options.is_null()) &&
        !(!claim && !terminal &&
          (phase == "restoring_scene" || phase == "restoring_position" || phase == "releasing") && reset_kind &&
          (reload || position)))
      return "no-run Reset shape (phase '" + phase + "')";
  }
  if (state == "terminal_awaiting_reset" && run && !terminal)
    return "terminal without its reference";
  if (state == "resetting" && (phase.empty() || options.is_null()))
    return "Resetting without its phase or options";
  if (!options.is_null() && (state != "resetting" || !reset_kind))
    return "Reset options without an active Reset";
  if ((phase == "restoring_scene" && !reload) || (phase == "restoring_position" && !position))
    return "phase without its selected effect";
  return {};
}

/// Every frame published from `from` on, and the frame now, pass all peers;
/// none of them shows a Stop phase.
void ExpectEveryFrameValidForPeers(const CycleRig &rig, const std::size_t from) {
  ASSERT_EQ(rig.frames.frames.size(), rig.frames.kernels.size());
  for (std::size_t at = from; at < rig.frames.frames.size(); ++at) {
    const Object &frame = rig.frames.frames[at];
    EXPECT_EQ(CoreProblem(rig.frames.kernels[at]), "") << "frame " << at;
    EXPECT_EQ(PeerShapeProblem(frame), "") << "frame " << at;
    const CanonicalValue &phase = Member(frame, "reset_phase");
    EXPECT_FALSE(phase.is_string() && (phase.as_string() == "stopping" || phase.as_string() == "settling"))
        << "frame " << at;
  }
  const CycleFrame now = rig.owner.Frame();
  EXPECT_EQ(CoreProblem(now.kernel_cycle_status), "");
  EXPECT_EQ(PeerShapeProblem(now.program_cycle.as_object()), "");
}

/// The states the published frames went through, in order, each once.
[[nodiscard]] std::vector<std::string> PublishedStates(const CycleRig &rig, const std::size_t from) {
  std::vector<std::string> states;
  for (std::size_t at = from; at < rig.frames.frames.size(); ++at) {
    const Object &frame = rig.frames.frames[at];
    const CanonicalValue &phase = Member(frame, "reset_phase");
    std::string state = Member(frame, "state").as_string() + (phase.is_string() ? "/" + phase.as_string() : "");
    if (states.empty() || states.back() != state)
      states.push_back(std::move(state));
  }
  return states;
}

const std::string kIdleResetKey = "40000000000000070000000000000007";

// A Program Reset releases the ended manual operations on the host, also
// with no option selected: under the Reset's own source and its key with the
// operation Reset part; the cycle stays Idle and ends after the answer.
TEST(IdleResetPublication, AResetWithoutOptionsReleasesTheEndedManualOperationsFirst) {
  CycleRig rig;
  rig.hold_manual_release = true;
  const std::size_t from = rig.frames.frames.size();
  rig.Post(1U, "reset_cycle", {{"source_label", Text("pendant")}}, kIdleResetKey);
  ASSERT_EQ(rig.replies.accepted.size(), 1U);
  const SentRequest *release = rig.Last("release_manual_operations");
  ASSERT_NE(release, nullptr);
  const Object &context = Member(release->members, "request_context").as_object();
  EXPECT_EQ(Member(context, "request_key"), Text(*WithKeyPart(kIdleResetKey, 10U)));
  EXPECT_EQ(Member(context, "source_label"), Text("pendant"));
  EXPECT_EQ(rig.owner.cycle_generation(), 1U);  // not finished before the answer
  rig.AnswerHost("release_manual_operations", {});
  EXPECT_EQ(rig.owner.cycle_generation(), 2U);
  EXPECT_EQ(rig.Sent("release_manual_operations").size(), 1U);
  EXPECT_EQ(rig.Last("cell_admission_acquire"), nullptr);
  EXPECT_EQ(PublishedStates(rig, from), std::vector<std::string>{"idle_after_reset"});
  ExpectEveryFrameValidForPeers(rig, from);
}

// The Kernel admits the Program Reset claim only with no manual operation:
// a reload asks for it after the release.
TEST(IdleResetPublication, AReloadAcquiresItsClaimAfterTheManualRelease) {
  CycleRig rig;
  rig.hold_manual_release = true;
  rig.Post(1U, "reset_cycle", {{"reload_initial_scene", CanonicalValue(true)}}, kIdleResetKey);
  EXPECT_EQ(rig.Last("release_manual_operations"), nullptr);  // the Applied selection check first
  rig.AnswerManager(CycleRig::Applied());
  ASSERT_NE(rig.Last("release_manual_operations"), nullptr);
  EXPECT_EQ(rig.Last("cell_admission_acquire"), nullptr);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  rig.AnswerHost("release_manual_operations", {});
  EXPECT_NE(rig.Last("cell_admission_acquire"), nullptr);
  EXPECT_EQ(rig.owner.state(), CycleState::kResetting);
}

// A refused release ends the idle Reset with the host's error, before any
// effect of its own: the cycle stays Idle; the next Reset asks again.
TEST(IdleResetPublication, ARefusedManualReleaseRefusesTheResetWithTheHostsError) {
  CycleRig rig;
  rig.WithHistory();
  rig.hold_manual_release = true;
  rig.Post(1U, "reset_cycle", {{"reset_stored_values", CanonicalValue(true)}}, kIdleResetKey);
  ASSERT_NE(rig.Last("release_manual_operations"), nullptr);
  rig.RefuseHost("release_manual_operations", "operation_reset_failed", {{"operation_id", IntegerValue(7)}}, {},
                 link::ErrorReason::operation_still_resident);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.owner.cycle_generation(), 1U);
  EXPECT_EQ(rig.starter.stored_value_resets, 0);
  const Object frame = FrameOf(rig.owner);
  const auto &ended = Member(Member(frame, "runner_commands").as_object(), "ended").as_array();
  ASSERT_EQ(ended.size(), 1U);
  const Object &end = Member(ended[0].as_object(), "end").as_object();
  EXPECT_EQ(Member(end, "outcome"), Text("refused"));
  EXPECT_EQ(Member(Member(end, "error").as_object(), "code"), Text("operation_reset_failed"));
  ASSERT_EQ(rig.ResetRecords().size(), 1U);
  rig.Post(2U, "reset_cycle", {}, "40000000000000080000000000000008");
  EXPECT_EQ(rig.Sent("release_manual_operations").size(), 2U);
  rig.AnswerHost("release_manual_operations", {});
  EXPECT_EQ(rig.owner.cycle_generation(), 2U);
}

// The host link lost during the release ends the Reset: an idle cycle stays
// Idle, a run's Reset leaves the run to reset again.
TEST(IdleResetPublication, ALinkLostDuringTheManualReleaseEndsTheReset) {
  engine_link::LinkClosed closed;
  closed.code = "execution_owner_connection_lost";
  closed.cause = engine_link::CloseCause::kPeerClosed;
  {
    CycleRig rig;
    rig.hold_manual_release = true;
    rig.Post(1U, "reset_cycle", {}, kIdleResetKey);
    ASSERT_NE(rig.Last("release_manual_operations"), nullptr);
    rig.engine.loop.LinkClosed(LinkId::kExecutionHost, closed);
    EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
    EXPECT_EQ(rig.owner.cycle_generation(), 1U);
    const Object frame = FrameOf(rig.owner);
    const auto &ended = Member(Member(frame, "runner_commands").as_object(), "ended").as_array();
    ASSERT_EQ(ended.size(), 1U);
    EXPECT_EQ(Member(Member(Member(ended[0].as_object(), "end").as_object(), "error").as_object(), "code"),
              Text("execution_owner_connection_lost"));
  }
  {
    CycleRig rig;
    rig.hold_manual_release = true;
    rig.Start();
    rig.Post(2U, "reset_cycle", {}, "k-reset");
    rig.ProgramEnd();
    rig.AnswerHost("close_run", {});
    ASSERT_NE(rig.Last("release_manual_operations"), nullptr);
    rig.engine.loop.LinkClosed(LinkId::kExecutionHost, closed);
    EXPECT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  }
}

// OD-563 (1), runtime.py `_reset_idle_cycle` 7129-7147 (`publish_idle_reset`):
// the stored values alone never leave Idle; the row is `admitting`
// throughout; at the end only the generation moves.
TEST(IdleResetPublication, StoredValuesAloneStayIdleAndOnlyTheGenerationMoves) {
  CycleRig rig;
  const std::size_t from = rig.frames.frames.size();
  rig.Post(1U, "reset_cycle", {{"reset_stored_values", CanonicalValue(true)}}, kIdleResetKey);
  ASSERT_EQ(rig.replies.accepted.size(), 1U);
  EXPECT_EQ(Member(rig.replies.accepted.back().second, "step"), Text("admitting"));
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  const Object during = FrameOf(rig.owner);
  EXPECT_TRUE(Member(during, "reset_phase").is_null());
  EXPECT_TRUE(Member(during, "reset_options").is_null());
  EXPECT_EQ(Member(Member(Member(during, "runner_commands").as_object(), "in_progress").as_object(), "step"),
            Text("admitting"));
  rig.AnswerAppliedArtifacts();
  EXPECT_EQ(rig.starter.stored_value_resets, 1);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.owner.cycle_generation(), 2U);
  const Object after = FrameOf(rig.owner);
  EXPECT_TRUE(Member(after, "current_command_kind").is_null());  // left as it was
  const auto &ended = Member(Member(after, "runner_commands").as_object(), "ended").as_array();
  ASSERT_FALSE(ended.empty());
  EXPECT_EQ(Member(ended[0].as_object(), "step"), Text("admitting"));
  EXPECT_EQ(Member(Member(ended[0].as_object(), "end").as_object(), "outcome"), Text("succeeded"));
  EXPECT_EQ(PublishedStates(rig, from), std::vector<std::string>{"idle_after_reset"});
  ExpectEveryFrameValidForPeers(rig, from);
}

// OD-563 (2), cycle_journal.py `begin_idle_resetting`: a reload stays Idle
// through its Applied-selection check, then enters `resetting` in
// `restoring_scene` (never `stopping` or `settling`), acquires its claim
// there, reads the stored values' Applied Program, reloads, releases and
// ends Idle at the next generation.
TEST(IdleResetPublication, AReloadStaysIdleThroughItsChecksThenRestoresTheSceneDirectly) {
  CycleRig rig;
  const std::size_t from = rig.frames.frames.size();
  rig.Post(1U, "reset_cycle",
           {{"reload_initial_scene", CanonicalValue(true)}, {"reset_stored_values", CanonicalValue(true)}},
           kIdleResetKey);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);  // the Applied selection check
  EXPECT_TRUE(Member(FrameOf(rig.owner), "current_command_kind").is_null());
  ASSERT_EQ(rig.manager.sent.back().command, "applied_selection");
  rig.AnswerManager(CycleRig::Applied());
  EXPECT_EQ(rig.owner.state(), CycleState::kResetting);
  const Object begun = FrameOf(rig.owner);
  EXPECT_EQ(Member(begun, "reset_phase"), Text("restoring_scene"));
  EXPECT_EQ(Member(begun, "current_command_kind"), Text("program_reset"));
  const SentRequest *acquire = rig.Last("cell_admission_acquire");
  ASSERT_NE(acquire, nullptr);
  // The Kernel proves the claim from this status (OD-139): the core validator
  // accepts it.
  EXPECT_EQ(CoreProblem(Member(acquire->members, "program_cycle_status").as_object()), "");
  const Object intent = Member(acquire->members, "request").as_object();
  rig.AnswerHost("cell_admission_acquire",
                 {{"claim", CanonicalValue(Object{{"claim_generation", IntegerValue(8)},
                                                  {"acquired_admission_generation", IntegerValue(41)},
                                                  {"intent", CanonicalValue(intent)}})}});
  rig.AnswerAppliedArtifacts();  // the stored values' Applied Program
  EXPECT_EQ(rig.starter.stored_value_resets, 1);
  rig.AnswerSceneReload();
  rig.AnswerRelease();
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.owner.cycle_generation(), 2U);
  EXPECT_EQ(PublishedStates(rig, from),
            (std::vector<std::string>{"idle_after_reset", "resetting/restoring_scene", "resetting/releasing",
                                      "idle_after_reset"}));
  ExpectEveryFrameValidForPeers(rig, from);
}

// OD-563 (2): a position-only idle Reset enters `resetting` in
// `restoring_position` (nothing to check first), acquires its claim there,
// resets the position, releases and ends Idle.
TEST(IdleResetPublication, APositionResetEntersRestoringPositionDirectly) {
  CycleRig rig;
  rig.Capability(true);
  const std::size_t from = rig.frames.frames.size();
  rig.Post(1U, "reset_cycle", {{"reset_robot_position", CanonicalValue(true)}}, kIdleResetKey);
  EXPECT_EQ(rig.owner.state(), CycleState::kResetting);
  EXPECT_EQ(Member(FrameOf(rig.owner), "reset_phase"), Text("restoring_position"));
  const SentRequest *acquire = rig.Last("cell_admission_acquire");
  ASSERT_NE(acquire, nullptr);
  EXPECT_EQ(rig.Last("reset_robot_position"), nullptr);  // the claim first
  const Object intent = Member(acquire->members, "request").as_object();
  rig.AnswerHost("cell_admission_acquire",
                 {{"claim", CanonicalValue(Object{{"claim_generation", IntegerValue(8)},
                                                  {"acquired_admission_generation", IntegerValue(41)},
                                                  {"intent", CanonicalValue(intent)}})}});
  ASSERT_NE(rig.Last("reset_robot_position"), nullptr);
  rig.AnswerHost("reset_robot_position", {});
  rig.AnswerRelease();
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.owner.cycle_generation(), 2U);
  // The acceptance reply shows the row `admitting` while the cycle is still
  // Idle (runtime.py `_command_accepted("admitting")`), then the Reset begins.
  EXPECT_EQ(PublishedStates(rig, from),
            (std::vector<std::string>{"idle_after_reset", "resetting/restoring_position", "resetting/releasing",
                                      "idle_after_reset"}));
  ExpectEveryFrameValidForPeers(rig, from);
}

// C24 (one typed settlement per failed command), runtime.py 7088-7101: an
// idle Reload whose check is refused (no Applied Scenario) ends once, with
// the typed refusal; the cycle never left Idle, its generation, command and
// key are unchanged, no claim was asked for, and History records it once.
TEST(IdleResetPublication, ARefusedCheckSettlesOnceWithItsTypedErrorAndTheCycleStaysIdle) {
  CycleRig rig;
  rig.WithHistory();
  const std::size_t from = rig.frames.frames.size();
  const Object before = FrameOf(rig.owner);
  rig.Post(1U, "reset_cycle", {{"reload_initial_scene", CanonicalValue(true)}}, kIdleResetKey);
  ASSERT_EQ(rig.replies.accepted.size(), 1U);  // accepted at once (OD-214)
  rig.RefuseManager("program_applied_selection_not_found");
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.owner.cycle_generation(), 1U);
  EXPECT_EQ(rig.Last("cell_admission_acquire"), nullptr);
  const Object after = FrameOf(rig.owner);
  EXPECT_EQ(Member(after, "current_command_kind"), Member(before, "current_command_kind"));
  EXPECT_EQ(Member(after, "causal_request_key"), Member(before, "causal_request_key"));
  EXPECT_TRUE(Member(after, "failure").is_null());
  const auto &commands = Member(after, "runner_commands").as_object();
  EXPECT_TRUE(Member(commands, "in_progress").is_null());
  std::size_t settlements = 0U;
  for (const CanonicalValue &row : Member(commands, "ended").as_array())
    if (Member(row.as_object(), "request_key") == Text(kIdleResetKey)) {
      ++settlements;
      const Object &end = Member(row.as_object(), "end").as_object();
      EXPECT_EQ(Member(end, "outcome"), Text("refused"));
      EXPECT_EQ(Member(Member(end, "error").as_object(), "code"), Text("program_applied_selection_not_found"));
    }
  EXPECT_EQ(settlements, 1U);
  ASSERT_EQ(rig.ResetRecords().size(), 1U);
  EXPECT_EQ(Member(rig.ResetRecords()[0].as_object(), "outcome"), Text("refused"));
  EXPECT_EQ(PublishedStates(rig, from), std::vector<std::string>{"idle_after_reset"});
  ExpectEveryFrameValidForPeers(rig, from);
}

// C24: a claim refused after an idle Reset begins fails the Reset once.
TEST(IdleResetPublication, ARefusedClaimAfterBeginSettlesOnceWithItsTypedError) {
  CycleRig rig;
  rig.WithHistory();
  rig.Capability(true);
  const std::size_t from = rig.frames.frames.size();
  rig.Post(1U, "reset_cycle", {{"reset_robot_position", CanonicalValue(true)}}, kIdleResetKey);
  ASSERT_EQ(rig.replies.accepted.size(), 1U);
  ASSERT_EQ(rig.owner.state(), CycleState::kResetting);
  ASSERT_NE(rig.Last("cell_admission_acquire"), nullptr);
  rig.RefuseHost("cell_admission_acquire", "program_reset_effects_not_settled", {}, "operations not settled");

  EXPECT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  EXPECT_EQ(rig.owner.cycle_generation(), 1U);
  EXPECT_EQ(rig.Last("reset_robot_position"), nullptr);
  EXPECT_EQ(rig.Last("cell_admission_release"), nullptr);
  const Object frame = FrameOf(rig.owner);
  EXPECT_TRUE(Member(frame, "program_run_id").is_null());
  EXPECT_TRUE(Member(frame, "cycle_claim_generation").is_null());
  EXPECT_TRUE(Member(frame, "terminal_or_settlement_reference").is_null());
  const Object &failure = Member(frame, "failure").as_object();
  EXPECT_EQ(Member(failure, "code"), Text("program_reset_effects_not_settled"));
  EXPECT_EQ(Member(failure, "failed_phase"), Text("restoring_position"));
  const Object &commands = Member(frame, "runner_commands").as_object();
  EXPECT_TRUE(Member(commands, "in_progress").is_null());
  const auto &ended = Member(commands, "ended").as_array();
  ASSERT_EQ(ended.size(), 1U);
  EXPECT_EQ(Member(ended[0].as_object(), "request_key"), Text(kIdleResetKey));
  const Object &end = Member(ended[0].as_object(), "end").as_object();
  EXPECT_EQ(Member(end, "outcome"), Text("failed"));
  EXPECT_EQ(Member(Member(end, "error").as_object(), "code"), Text("program_reset_effects_not_settled"));
  ASSERT_EQ(rig.ResetRecords().size(), 1U);
  EXPECT_EQ(Member(rig.ResetRecords()[0].as_object(), "outcome"), Text("failed"));
  EXPECT_EQ(PublishedStates(rig, from),
            (std::vector<std::string>{"idle_after_reset", "resetting/restoring_position", "terminal_awaiting_reset"}));
  ExpectEveryFrameValidForPeers(rig, from);
}

}  // namespace
}  // namespace manyforge::program_engine::test

namespace manyforge::program_engine::test {
namespace {

/// The `program_command_finished.v1` records captured so far.
[[nodiscard]] std::vector<CanonicalValue> CommandRecords(const CycleRig &rig) {
  std::vector<CanonicalValue> found;
  for (const auto &record : rig.records.records)
    if (Field(record, "schema_version") == Text("manyforge.program_command_finished.v1"))
      found.push_back(record);
  return found;
}

/// One Execute accepted, then refused: another record was applied meanwhile.
void RefusedStart(CycleRig &rig, const std::uint64_t reply, const std::string &key) {
  Object members = CycleRig::StartMembers();
  for (auto &[name, value] : members)
    if (name == "request_key")
      value = Text(key);
  members.emplace_back("source_label", Text("operator_ui"));
  rig.Post(reply, "start_run", std::move(members), key);
  rig.AnswerManager(CycleRig::Applied("sha256:other"));
}

// The caller of an accepted command is only told of its acceptance: its later
// error is a History record under the same key.
TEST(CycleHistory, AnAcceptedCommandThatEndsWithAnErrorIsRecordedWithItsKeySourceAndError) {
  CycleRig rig;
  rig.WithHistory();
  RefusedStart(rig, 1U, "k-1");
  ASSERT_EQ(rig.replies.accepted.size(), 1U);
  ASSERT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  const auto records = CommandRecords(rig);
  ASSERT_EQ(records.size(), 1U);
  EXPECT_EQ(Field(records[0], "command"), Text("start_run"));
  EXPECT_EQ(Field(records[0], "outcome"), Text("failed"));
  EXPECT_EQ(Field(Field(records[0], "error"), "code"), Text("program_run_applied_selection_stale"));
  EXPECT_EQ(Field(Field(records[0], "error"), "reason"), Text("changed_before_admission"));
  EXPECT_EQ(Field(records[0], "request_key"), Text("k-1"));
  EXPECT_EQ(Field(records[0], "source_label"), Text("operator_ui"));
  EXPECT_EQ(Field(records[0], "repeat_count"), IntegerValue(1));
  // A command refused before its acceptance is its reply (Headless records it).
  rig.Post(2U, "resume_halt", {}, "k-2");
  ASSERT_EQ(rig.replies.refused.size(), 1U);
  EXPECT_EQ(CommandRecords(rig).size(), 1U);
  EXPECT_EQ(rig.history->refused(), 0U);
}

TEST(CycleHistory, RepeatsOfTheSameFailedCommandAreOneRecordWithTheirCount) {
  CycleRig rig;
  rig.WithHistory();
  for (std::uint64_t i = 1U; i <= 50U; ++i) {
    RefusedStart(rig, i, "k-" + std::to_string(i));
    rig.engine.clock.Advance(1'000'000'000);
  }
  EXPECT_EQ(CommandRecords(rig).size(), 1U);
  rig.engine.clock.Advance(kHistoryEpisodeQuiet);
  rig.engine.Settle();
  const auto records = CommandRecords(rig);
  ASSERT_EQ(records.size(), 2U);
  EXPECT_EQ(Field(records[1], "repeat_count"), IntegerValue(49));
  EXPECT_EQ(Field(records[1], "request_key"), Text("k-50"));
  EXPECT_EQ(Field(records[1], "duration_ms"), CanonicalValue(49'000.0));
  EXPECT_EQ(Field(Field(records[1], "error"), "code"), Text("program_run_applied_selection_stale"));
  // Nothing more is due, and the next failure is recorded again.
  EXPECT_FALSE(rig.history->Deadline().has_value());
  RefusedStart(rig, 51U, "k-51");
  EXPECT_EQ(CommandRecords(rig).size(), 3U);
}

// The engine ends within an episode: its repeats are recorded, once.
TEST(CycleHistory, TheEnginesEndRecordsTheRepeatsOfAnOpenEpisode) {
  CycleRig rig;
  rig.WithHistory();
  for (std::uint64_t i = 1U; i <= 3U; ++i)
    RefusedStart(rig, i, "k-" + std::to_string(i));
  ASSERT_EQ(CommandRecords(rig).size(), 1U);
  rig.history->Finish();
  const auto records = CommandRecords(rig);
  ASSERT_EQ(records.size(), 2U);
  EXPECT_EQ(Field(records[1], "repeat_count"), IntegerValue(2));
  EXPECT_EQ(Field(records[1], "request_key"), Text("k-3"));
  rig.history->Finish();
  EXPECT_EQ(CommandRecords(rig).size(), 2U);
}

// The Program would start these keys from `initial:`: History says which
// stored values went and why, once.
TEST(CycleHistory, StoredValuesDroppedByAnApplyAreOneRecord) {
  CycleRig rig;
  rig.WithHistory();
  const auto directory = std::filesystem::temp_directory_path() /
                         ("program-engine-cycle-dropped-" + std::to_string(::getpid()));
  std::filesystem::remove_all(directory);
  std::filesystem::create_directories(directory);
  {
    auto opened = PersistentRegister::Open(directory, "0123456789abcdef", rig.engine.log);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<PersistentRegister>>(opened));
    auto stored = std::get<std::unique_ptr<PersistentRegister>>(std::move(opened));
    // The earlier Program also kept `gone` and `old`.
    ProgramValuesInput input;
    for (const auto *name : {"count", "gone", "old"}) {
      KeyDeclaration key;
      key.key = name;
      key.type = "int64";
      key.persistence = KeyPersistence::kPersistent;
      key.initial = IntegerValue(0);
      input.keys.push_back(key);
    }
    CommittedActivation before;
    before.record_digest = "sha256:before";
    before.project_path = "/projects/cell";
    before.program = std::get<std::shared_ptr<const ProgramValues>>(ProgramValues::Compile(std::move(input)));
    before.apply_id = 1U;
    static_cast<void>(stored->Reconcile(before));
    for (const auto *name : {"gone", "old"})
      ASSERT_FALSE(stored->Commit("/projects/cell", *before.program->Find(name), IntegerValue(3), {}).has_value());
    OneKeyApplied applied;
    rig.owner.SetStoredValues(stored.get(), &applied);
    const Object edit{{"request_key", Text("k-set")},     {"source_label", Text("operator_ui")},
                      {"project_path", Text("/projects/cell")}, {"key", Text("count")},
                      {"expected_program_revision", Text("p1")}, {"value", IntegerValue(4)}};
    rig.Post(1U, "set_persistent_value", edit, "k-set");
    rig.AnswerAppliedArtifacts();
    const auto records = CommandRecords(rig);
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(Field(records[0], "command"), Text("stored_values_dropped"));
    EXPECT_EQ(Field(records[0], "outcome"), Text("succeeded"));
    EXPECT_EQ(Field(records[0], "reason"), Text("key_not_declared_persistent"));
    EXPECT_EQ(Field(records[0], "keys"), Text("gone, old"));
    EXPECT_EQ(Field(records[0], "key_count"), IntegerValue(2));
    // The next command finds nothing dropped.
    rig.Post(2U, "resume_halt", {}, "k-2");
    EXPECT_EQ(CommandRecords(rig).size(), 1U);
    rig.owner.SetStoredValues(nullptr, nullptr);
  }
  std::filesystem::remove_all(directory);
}

}  // namespace
}  // namespace manyforge::program_engine::test
