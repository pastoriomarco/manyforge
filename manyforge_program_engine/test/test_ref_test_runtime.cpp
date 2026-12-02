// S2.8: reference tests of manyforge_program_runner/tests/test_runtime.py
// ported on the engine's cycle owner (S2.4), with S2.4's cycle rig. Expected
// results kept; the runner's journal-recovery and HTTP mechanics drop.

#include "cycle_rig_support.hpp"

#include <algorithm>
#include <cstddef>

namespace manyforge::program_engine::test {
namespace {

// KEEP-AS-REFERENCE test_run_number_is_announced_only_after_the_kernel_claim
// (with test_cycle_status_projects_pending_acquire_as_starting): while the
// claim is pending the cycle is starting with neither run number nor claim;
// the claim is the Run's first Kernel action, under the Run's key, naming its
// run number; the number is announced once the claim is held.
TEST(RuntimeReference, TheRunNumberIsAnnouncedOnlyAfterTheKernelClaim) {
  CycleRig rig;
  rig.StartToClaim();
  const Object pending = rig.owner.Frame().kernel_cycle_status;
  EXPECT_EQ(Member(pending, "state"), Text("starting"));
  EXPECT_TRUE(Member(pending, "program_run_id").is_null());
  EXPECT_TRUE(Member(pending, "cycle_claim_generation").is_null());
  const el::Request *claim = rig.Last("cell_admission_acquire");
  ASSERT_NE(claim, nullptr);
  const Object &intent = Member(claim->members, "request").as_object();
  EXPECT_EQ(Member(intent, "request_key"), Text("k-start"));
  EXPECT_EQ(Member(intent, "owner_transaction_id"), IntegerValue(1));
  for (const char *gone : {"owner_epoch", "request_payload_digest"})
    for (const auto &[name, value] : intent)
      EXPECT_NE(name, gone);
  rig.AnswerHost("cell_admission_acquire",
                 rig.StartClaim());
  EXPECT_EQ(Member(rig.owner.Frame().kernel_cycle_status, "program_run_id"), IntegerValue(1));
}

// KEEP-AS-REFERENCE test_repeated_run_is_state_rejected_and_keeps_one_active_product_run:
// a second Execute while the run is active is refused by state, with the
// runner's code, and starts nothing. (Re-expressed with a second key: a
// resent key is R3's replay.)
TEST(RuntimeReference, ARepeatedRunIsStateRejectedAndKeepsOneActiveRun) {
  CycleRig rig;
  rig.Start();
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  const std::size_t acquires = std::count_if(rig.engine.host.sent.begin(), rig.engine.host.sent.end(),
                                             [](const el::Request &r) { return r.command == "cell_admission_acquire"; });
  Object members = CycleRig::StartMembers();
  for (auto &[name, value] : members)
    if (name == "request_key")
      value = Text("k-start-2");
  rig.Post(2U, "start_run", std::move(members), "k-start-2");
  ASSERT_FALSE(rig.replies.refused.empty());
  EXPECT_EQ(rig.replies.refused.back().first, 2U);
  EXPECT_EQ(rig.replies.refused.back().second.code, "program_cycle_reset_required");
  EXPECT_EQ(rig.owner.state(), CycleState::kRunning);
  EXPECT_EQ(std::count_if(rig.engine.host.sent.begin(), rig.engine.host.sent.end(),
                          [](const el::Request &r) { return r.command == "cell_admission_acquire"; }),
            static_cast<std::ptrdiff_t>(acquires));
}

// KEEP-AS-REFERENCE test_idle_reload_without_applied_scenario_is_refused_before_any_effect:
// with no Applied Scenario an idle Reload is refused by the Manager's code,
// the cycle stays idle and no claim is taken.
TEST(RuntimeReference, AnIdleReloadWithoutAnAppliedScenarioIsRefusedBeforeAnyEffect) {
  CycleRig rig;
  rig.Post(1U, "reset_cycle", {{"reload_initial_scene", CanonicalValue(true)}},
           "40000000000000040000000000000009");
  EXPECT_EQ(rig.Last("cell_admission_acquire"), nullptr);  // no claim before the Applied read
  ASSERT_FALSE(rig.manager.sent.empty());
  ASSERT_EQ(rig.manager.sent.back().command, "applied_selection");
  el::Result refused;
  refused.seq = ++rig.engine.seq;
  refused.request_id = rig.manager.sent.back().request_id;
  refused.outcome = el::LinkError{"program_applied_selection_not_found",
                                  "the active configuration was not installed from a Scenario", {}, "manager"};
  rig.engine.inbox.PostFrame(LinkId::kManager, refused);
  rig.engine.Settle();
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.Last("cell_admission_acquire"), nullptr);
  const Object frame = FrameOf(rig.owner);
  const auto &ended = Member(Member(frame, "runner_commands").as_object(), "ended").as_array();
  ASSERT_FALSE(ended.empty());
  EXPECT_EQ(Member(Member(ended[0].as_object(), "end").as_object(), "code"),
            Text("program_applied_selection_not_found"));
}

}  // namespace
}  // namespace manyforge::program_engine::test

// --- Fifth pass (S2.8): cycle Reset, scene and journal paths. R2 (OD-411
// (7), OD-405) drops `recovery_required` and the reconciliation flag: a
// failed Reset ends `terminal_awaiting_reset` with its typed cause and the
// next Reset runs it again. ---

namespace manyforge::program_engine::test {
namespace {

const std::string kResetKey = "40000000000000020000000000000002";

void Reset(CycleRig &rig, const std::uint64_t reply, Object options, const std::string &key = kResetKey) {
  rig.Post(reply, "reset_cycle", std::move(options), key);
}

/// The idle Reset's Program Reset claim released, once (runtime.py 7127
/// `_release_reset_effect_claim`; test_runtime.py 2278 and 6805:
/// `len(admission.releases) == 1`).
void AnswerResetClaimRelease(CycleRig &rig, const std::size_t releases = 1U) {
  ASSERT_EQ(rig.Sent("cell_admission_release").size(), releases);
  rig.AnswerHost("cell_admission_release", {});
}

/// The idle Reset's Program Reset claim, granted for its exact intent.
void GrantResetClaim(CycleRig &rig) {
  const el::Request *acquire = rig.Last("cell_admission_acquire");
  ASSERT_NE(acquire, nullptr);
  const Object intent = Member(acquire->members, "request").as_object();
  rig.AnswerHost("cell_admission_acquire",
                 {{"claim", CanonicalValue(Object{{"claim_generation", IntegerValue(8)},
                                                  {"acquired_admission_generation", IntegerValue(41)},
                                                  {"intent", CanonicalValue(intent)}})}});
}

void RefuseHost(CycleRig &rig, const std::string &command, const std::string &code, Object details = {},
                const std::string &message = "refused") {
  el::Result result;
  result.seq = ++rig.engine.seq;
  result.request_id = rig.Last(command)->request_id;
  result.outcome = el::LinkError{code, message, std::move(details), "kernel"};
  rig.engine.inbox.PostFrame(LinkId::kExecutionHost, result);
  rig.engine.Settle();
}

void RefuseManager(CycleRig &rig, const std::string &code, const std::string &message = "refused") {
  el::Result result;
  result.seq = ++rig.engine.seq;
  result.request_id = rig.manager.sent.back().request_id;
  result.outcome = el::LinkError{code, message, {}, "manager"};
  rig.engine.inbox.PostFrame(LinkId::kManager, result);
  rig.engine.Settle();
}

/// A failed scene preparation: the next Run is refused until it converges.
void FailTheScene(CycleRig &rig, const std::uint64_t reply) {
  rig.Post(reply, "prepare_applied_scene", {{"expected_applied_record_digest", Text("sha256:applied")}}, "k-scene");
  RefuseManager(rig, "run_start_projection_unavailable", "Scene needs reload");
}

[[nodiscard]] std::string FailureCode(const CycleRig &rig) {
  const CanonicalValue failure = Member(FrameOf(rig.owner), "failure");
  return failure.is_object() ? Member(failure.as_object(), "code").as_string() : std::string();
}

[[nodiscard]] std::size_t Count(const CycleRig &rig, const std::string &command) {
  return rig.Sent(command).size();
}

[[nodiscard]] std::size_t ManagerReads(const CycleRig &rig, const std::string &command, const std::size_t from = 0U) {
  std::size_t count = 0U;
  for (std::size_t i = from; i < rig.manager.sent.size(); ++i)
    count += rig.manager.sent[i].command == command ? 1U : 0U;
  return count;
}

[[nodiscard]] Object Ended(const CycleRig &rig) {
  // The frame is kept while its rows are read (a reference into a
  // temporary frame would dangle).
  const Object frame = FrameOf(rig.owner);
  const auto &ended = Member(Member(frame, "runner_commands").as_object(), "ended").as_array();
  return ended.empty() ? Object{} : ended[0].as_object();
}

// KEEP-AS-REFERENCE test_program_run_owner.py::test_hold_facts_wake_a_held_run_and_leave_with_its_reset:
// the run's hold facts reach its owner while it runs; once a Reset ended
// the run, its facts reach nothing and change nothing. (The deferred first
// tick is the tick host's, D5/D19.)
TEST(RuntimeReference, HoldFactsReachTheRunAndLeaveWithItsReset) {
  CycleRig rig;
  rig.Start();
  rig.engine.PostFact(std::string(el::kFactRunScope), {{"program_run_id", IntegerValue(1)}},
                      {{"scope", CanonicalValue(Object{{"hold_revision", IntegerValue(2)},
                                                       {"held_node_indices", CanonicalValue(CanonicalValue::Array{IntegerValue(0)})}})},
                       {"program_run_hold", CanonicalValue(Object{{"frozen", Text("none")}})}});
  rig.engine.Settle();
  ASSERT_NE(rig.owner.run_owner(), nullptr);
  EXPECT_EQ(rig.owner.run_owner()->scope().hold_revision, std::optional<std::uint64_t>(2U));
  Reset(rig, 2U, {});
  rig.ProgramEnd();
  rig.AnswerReleases();
  ASSERT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.engine.loop.FindRun(1U), nullptr);
  const auto frames = rig.frames.frames.size();
  rig.engine.PostFact(std::string(el::kFactRunScope), {{"program_run_id", IntegerValue(1)}},
                      {{"scope", CanonicalValue(Object{{"hold_revision", IntegerValue(3)}})},
                       {"program_run_hold", CanonicalValue(Object{{"frozen", Text("halt")}})}});
  rig.engine.Settle();
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.owner.run_owner(), nullptr);
  EXPECT_EQ(rig.frames.frames.size(), frames);
}

// runtime.py read the run's hold after registering its capture; OD-429:
// `open_run`'s answer carries the run's starting scope, and the run starts
// from it (a ready node, of a group not yet started, is held, never sent).
TEST(RuntimeReference, TheRunStartsFromTheScopeInItsOpenRunAnswer) {
  CycleRig rig;
  rig.StartToClaim();
  rig.AnswerHost("cell_admission_acquire", rig.StartClaim());
  rig.AnswerManager(CycleRig::Applied());
  rig.AnswerHost("open_run",
                 {{"run_scope",
                   CanonicalValue(Object{
                       {"scope", CanonicalValue(Object{{"hold_revision", IntegerValue(2)},
                                                       {"ready_node_indices", CanonicalValue(CanonicalValue::Array{IntegerValue(0)})}})},
                       {"program_run_hold", CanonicalValue(Object{{"frozen", Text("none")}})}})}});
  ASSERT_NE(rig.owner.run_owner(), nullptr);
  EXPECT_EQ(rig.owner.run_owner()->scope().hold_revision, std::optional<std::uint64_t>(2U));
  // program_runtime.py 1376-1410: a ready (never started) node is held.
  EXPECT_FALSE(rig.owner.run_owner()->scope().held_nodes.empty());
}

// KEEP-AS-REFERENCE test_reset_scene_reload_failure_carries_the_typed_owner_cause:
// a Reset whose scene reload fails ends with
// `program_cycle_reset_scene_preparation_failed`, the scene owner's typed
// cause in its details and the failure's message.
TEST(RuntimeReference, AResetSceneReloadFailureCarriesTheTypedOwnerCause) {
  CycleRig rig;
  rig.Start();
  Reset(rig, 2U, {{"reload_initial_scene", CanonicalValue(true)}});
  rig.ProgramEnd();
  rig.AnswerHost("close_run", {});
  ASSERT_EQ(rig.manager.sent.back().command, "applied_selection");
  RefuseManager(rig, "scene_owner_unavailable", "logical scene owner unavailable");
  EXPECT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  const Object end = Member(Ended(rig), "end").as_object();
  EXPECT_EQ(Member(end, "code"), Text("program_cycle_reset_scene_preparation_failed"));
  EXPECT_EQ(FailureCode(rig), "program_cycle_reset_scene_preparation_failed");
  const CanonicalValue failure = Member(FrameOf(rig.owner), "failure");
  ASSERT_TRUE(failure.is_object());
  const CanonicalValue &details = Member(failure.as_object(), "details");
  ASSERT_TRUE(details.is_object());
  EXPECT_EQ(Member(details.as_object(), "cause_code"), Text("scene_owner_unavailable"));
  // The runner's details, each member once: {cause_code, cause_producer}.
  std::size_t causes = 0U;
  for (const auto &[name, value] : details.as_object()) {
    static_cast<void>(value);
    causes += name == "cause_code" ? 1U : 0U;
  }
  EXPECT_EQ(causes, 1U);
  EXPECT_EQ(details.as_object().size(), 2U);
}

// KEEP-AS-REFERENCE test_plain_idle_reset_preserves_scene_failure_without_observation:
// an idle Reset with no option ends idle at the next generation, keeps the
// scene preparation's failure (the Run stays refused) and reads nothing.
TEST(RuntimeReference, APlainIdleResetPreservesTheSceneFailureWithoutObservation) {
  CycleRig rig;
  FailTheScene(rig, 1U);
  ASSERT_EQ(FailureCode(rig), "program_scene_preparation_failed");
  const std::size_t reads = rig.manager.sent.size();
  Reset(rig, 2U, {});
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.owner.cycle_generation(), 2U);
  EXPECT_EQ(rig.manager.sent.size(), reads);
  EXPECT_EQ(FailureCode(rig), "program_scene_preparation_failed");
  rig.Post(3U, "start_run", CycleRig::StartMembers(), "k-start");
  ASSERT_FALSE(rig.replies.refused.empty());
  EXPECT_EQ(rig.replies.refused.back().second.code, "program_scene_preparation_failed");
}

// KEEP-AS-REFERENCE test_position_only_idle_reset_preserves_prior_scene_failure_until_selected_reload
// (position done, position refused): a position-only idle Reset keeps the
// prior scene failure (when its own position step fails, as the prior one
// beside its own); the Run stays refused; only a Reset that reloads the
// scene clears it.
TEST(RuntimeReference, APositionOnlyIdleResetPreservesThePriorSceneFailureUntilASelectedReload) {
  for (const bool fail_position : {false, true}) {
    CycleRig rig;
    rig.Capability(true);
    FailTheScene(rig, 1U);
    Reset(rig, 2U, {{"reset_robot_position", CanonicalValue(true)}});
    GrantResetClaim(rig);
    ASSERT_NE(rig.Last("reset_robot_position"), nullptr) << fail_position;
    if (fail_position) {
      RefuseHost(rig, "reset_robot_position", "position_refused", {{"effect_disposition", Text("known_no_effect")}},
                 "known position refusal");
      const CanonicalValue failure = Member(FrameOf(rig.owner), "failure");
      ASSERT_TRUE(failure.is_object());
      const CanonicalValue &prior = Member(failure.as_object(), "prior_scene_preparation_failure");
      EXPECT_TRUE(prior.is_object() &&
                  Member(prior.as_object(), "code") == Text("program_scene_preparation_failed"));
      Reset(rig, 3U, {{"reset_robot_position", CanonicalValue(true)}}, "40000000000000030000000000000003");
      GrantResetClaim(rig);
    }
    rig.AnswerHost("reset_robot_position", {});
    AnswerResetClaimRelease(rig);  // the failed position Reset released nothing
    EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset) << fail_position;
    EXPECT_EQ(FailureCode(rig), "program_scene_preparation_failed") << fail_position;
    if (FailureCode(rig) == "program_scene_preparation_failed") {  // else the Run would start
      rig.Post(4U, "start_run", CycleRig::StartMembers(), "k-start");
      ASSERT_FALSE(rig.replies.refused.empty());
      EXPECT_EQ(rig.replies.refused.back().second.code, "program_scene_preparation_failed") << fail_position;
    }
    Reset(rig, 5U, {{"reload_initial_scene", CanonicalValue(true)}}, "40000000000000050000000000000005");
    rig.AnswerManager(CycleRig::Applied());  // the Applied read first
    GrantResetClaim(rig);
    rig.AnswerSceneReload();
    AnswerResetClaimRelease(rig, 2U);
    EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset) << fail_position;
    EXPECT_EQ(FailureCode(rig), "") << fail_position;
  }
}

// KEEP-AS-REFERENCE test_completed_reload_clears_prior_scene_fault_before_later_position_failure:
// a Reset that reloads the scene and resets the position: the completed
// reload clears the prior scene failure before the position step; the
// position's refusal is then the only failure.
TEST(RuntimeReference, ACompletedReloadClearsThePriorSceneFaultBeforeALaterPositionFailure) {
  CycleRig rig;
  rig.Capability(true);
  FailTheScene(rig, 1U);
  Reset(rig, 2U, {{"reload_initial_scene", CanonicalValue(true)}, {"reset_robot_position", CanonicalValue(true)}});
  rig.AnswerManager(CycleRig::Applied());
  GrantResetClaim(rig);
  rig.AnswerSceneReload();
  ASSERT_NE(rig.Last("reset_robot_position"), nullptr);
  EXPECT_EQ(FailureCode(rig), "");  // cleared by the completed reload
  RefuseHost(rig, "reset_robot_position", "position_refused", {{"effect_disposition", Text("known_no_effect")}},
             "known position refusal");
  EXPECT_EQ(FailureCode(rig), "position_refused");
  const CanonicalValue failure = Member(FrameOf(rig.owner), "failure");
  ASSERT_TRUE(failure.is_object());
  EXPECT_TRUE(Member(failure.as_object(), "prior_scene_preparation_failure").is_null());
}

// KEEP-AS-REFERENCE test_empty_scenario_clear_uses_current_apply_and_not_program_binding:
// clearing the scene of an empty Scenario reads the current Apply's status
// (its record digest), never the Program's Applied selection or binding.
TEST(RuntimeReference, AnEmptyScenarioClearUsesTheCurrentApplyAndNotTheProgramBinding) {
  CycleRig rig;
  rig.Post(1U, "prepare_applied_scene",
           {{"expected_applied_record_digest", Text("sha256:applied")}, {"clear_empty_scene", CanonicalValue(true)}},
           "k-clear");
  ASSERT_EQ(rig.manager.sent.size(), 1U);
  EXPECT_EQ(rig.manager.sent.back().command, "applied_status");
  EXPECT_EQ(ManagerReads(rig, "applied_selection") + ManagerReads(rig, "applied_binding") +
                ManagerReads(rig, "applied_program"),
            0U);
}

// KEEP-AS-REFERENCE test_direct_empty_clear_accepts_bootstrap_and_checks_publication:
// a direct clear (no Apply record: the bootstrap's canonical empty Scene)
// reads the Manager's status and checks its publication; no Applied read.
TEST(RuntimeReference, ADirectEmptyClearAcceptsTheBootstrapAndChecksItsPublication) {
  CycleRig rig;
  rig.Post(1U, "prepare_applied_scene",
           {{"clear_empty_scene", CanonicalValue(true)}, {"expected_publication_generation", IntegerValue(3)}},
           "k-clear");
  ASSERT_EQ(rig.manager.sent.size(), 1U);
  EXPECT_EQ(rig.manager.sent.back().command, "manager_status");
  rig.AnswerManager(
      {{"read", Text("manager_status")},
       {"value", CanonicalValue(Object{
                     {"schema_version", Text("manyforge.manager_status_projection.v2")},
                     {"source", CanonicalValue(Object{{"available", CanonicalValue(true)}, {"freshness", Text("fresh")}})},
                     {"status",
                      CanonicalValue(Object{
                          {"api_version", Text("manyforge.manager_source.v2")},
                          {"active", CanonicalValue(Object{
                                         {"canonical_empty", CanonicalValue(true)},
                                         {"publication", CanonicalValue(Object{
                                                             {"publication_generation", IntegerValue(4)}})},
                                         {"retained_bundle_id", Text("bundle")},
                                         {"graph_revision", Text("graph")}})}})}})}});
  // A newer publication than the request names: superseded, nothing cleared.
  EXPECT_EQ(ManagerReads(rig, "scene_owner_read"), 0U);
  EXPECT_EQ(ManagerReads(rig, "applied_selection"), 0U);
}

// KEEP-AS-REFERENCE test_applied_activation_prepares_scene_while_idle_without_run_claim:
// an Idle cycle prepares the Applied scene with the authoring admission's
// generation and takes no claim; the cycle stays idle.
TEST(RuntimeReference, AnAppliedActivationPreparesTheSceneWhileIdleWithoutARunClaim) {
  CycleRig rig;
  rig.Post(1U, "prepare_applied_scene", {{"expected_applied_record_digest", Text("sha256:applied")}}, "k-scene");
  rig.AnswerManager(CycleRig::Applied());
  rig.AnswerSceneArtifacts();
  rig.AnswerManager(CycleRig::EmptySceneView());
  rig.AnswerManager(CycleRig::EmptySceneView());
  rig.AnswerManager(Member(CycleRig::Applied(), "value").as_object());
  const Object row = Ended(rig);
  ASSERT_FALSE(row.empty());
  EXPECT_TRUE(Member(row, "end").is_null() || !Member(row, "end").is_object() ||
              Member(Member(row, "end").as_object(), "code").is_null());
  EXPECT_EQ(Count(rig, "cell_admission_acquire"), 0U);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(FailureCode(rig), "");
  // runtime.py returns the preparation result to Headless: one reply, at
  // completion, carrying `program_scene_preparation.v1`.
  EXPECT_TRUE(rig.replies.accepted.empty());
  ASSERT_EQ(rig.replies.answered.size(), 1U);
  ASSERT_TRUE(rig.replies.answered.back().second.is_object());
  const Object &result = rig.replies.answered.back().second.as_object();
  EXPECT_EQ(Member(result, "schema_version"), Text("manyforge.program_scene_preparation.v1"));
  EXPECT_EQ(Member(result, "status"), Text("prepared"));
  // Exactly the runner's members (Headless refuses any other).
  std::vector<std::string> names;
  for (const auto &[name, value] : result)
    names.push_back(name);
  std::sort(names.begin(), names.end());
  EXPECT_EQ(names, (std::vector<std::string>{"admission_generation", "applied_record_digest", "prepared_scene",
                                             "program_revision", "schema_version", "status"}));
  EXPECT_TRUE(Member(result, "admission_generation").is_number());
}

// KEEP-AS-REFERENCE test_applied_scene_preparation_precedes_run_and_run_never_checks_scene
// (with test_run_does_not_compare_changed_authored_scene): after the
// preparation the Run reads no scene and compares no authored scene; it
// takes its one claim and runs.
TEST(RuntimeReference, TheScenePreparationPrecedesTheRunAndTheRunNeverChecksTheScene) {
  CycleRig rig;
  rig.Post(1U, "prepare_applied_scene", {{"expected_applied_record_digest", Text("sha256:applied")}}, "k-scene");
  rig.AnswerManager(CycleRig::Applied());
  rig.AnswerSceneArtifacts();
  rig.AnswerManager(CycleRig::EmptySceneView());
  rig.AnswerManager(CycleRig::EmptySceneView());
  rig.AnswerManager(Member(CycleRig::Applied(), "value").as_object());
  const std::size_t before_run = rig.manager.sent.size();
  rig.Start();
  EXPECT_EQ(rig.owner.state(), CycleState::kRunning);
  EXPECT_EQ(ManagerReads(rig, "scene_owner_read", before_run), 0U);
  EXPECT_EQ(Count(rig, "cell_admission_acquire"), 1U);
}

// KEEP-AS-REFERENCE test_immediate_run_after_idle_reset_uses_server_generation_and_exact_program:
// the Run right after an idle Reset claims at the admission generation the
// host pushed (F8), at the new cycle generation; a Run whose Applied
// selection moved is refused stale before any claim and the cycle stays
// idle.
TEST(RuntimeReference, AnImmediateRunAfterAnIdleResetUsesTheServerGenerationAndTheExactProgram) {
  CycleRig rig;
  Reset(rig, 1U, {});
  ASSERT_EQ(rig.owner.cycle_generation(), 2U);
  Object stale = CycleRig::StartMembers();
  for (auto &[name, value] : stale)
    if (name == "expected_applied_record_digest")
      value = Text("sha256:other");
  rig.Post(2U, "start_run", std::move(stale), "k-stale");
  rig.AnswerManager(CycleRig::Applied());  // the selection names another record
  ASSERT_FALSE(Ended(rig).empty());
  EXPECT_EQ(Member(Member(Ended(rig), "end").as_object(), "code"), Text("program_run_applied_selection_stale"));
  EXPECT_EQ(Count(rig, "cell_admission_acquire"), 0U);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  rig.engine.PostFact(std::string(el::kFactCell), {},
                      {{"admission_generation", IntegerValue(38)}, {"authoring_allowed", CanonicalValue(true)}});
  rig.engine.Settle();
  rig.StartToClaim();
  const el::Request *claim = rig.Last("cell_admission_acquire");
  ASSERT_NE(claim, nullptr);
  EXPECT_EQ(Member(Member(claim->members, "request").as_object(), "expected_admission_generation"), IntegerValue(38));
  EXPECT_EQ(Count(rig, "cell_admission_acquire"), 1U);
}

// KEEP-AS-REFERENCE test_reset_fails_typed_on_failed_cleanup_and_the_next_reset_retries_it
// (OD-279): a failed run cleanup ends the Reset failed with its typed cause
// (no wait without end); the next Reset retries the cleanup once and ends
// idle.
TEST(RuntimeReference, AResetFailsTypedOnAFailedCleanupAndTheNextResetRetriesIt) {
  CycleRig rig;
  rig.Start();
  Reset(rig, 2U, {});
  rig.ProgramEnd();
  ASSERT_EQ(Count(rig, "close_run"), 1U);
  RefuseHost(rig, "close_run", "program_run_cleanup_failed");
  EXPECT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  EXPECT_EQ(FailureCode(rig), "program_run_cleanup_failed");
  Reset(rig, 3U, {}, "40000000000000030000000000000003");
  EXPECT_EQ(Count(rig, "close_run"), 2U);
  rig.AnswerReleases();
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.owner.cycle_generation(), 2U);
}

// KEEP-AS-REFERENCE test_rejected_and_completed_resets_do_not_consume_inflight_capacity:
// a Reset naming another cycle generation is refused stale, before any
// effect, again and again; a valid one completes; none leaves an in-flight
// row.
TEST(RuntimeReference, RejectedAndCompletedResetsDoNotConsumeInflightCapacity) {
  CycleRig rig;
  rig.Start();
  rig.Post(2U, "reset_cycle", {{"expected_cycle_generation", IntegerValue(7)}},
           "40000000000000070000000000000007");
  ASSERT_FALSE(rig.replies.refused.empty());
  EXPECT_EQ(rig.replies.refused.back().second.code, "program_cycle_reset_stale");
  EXPECT_EQ(rig.owner.state(), CycleState::kRunning);
  rig.Post(3U, "reset_cycle", {{"expected_cycle_generation", IntegerValue(1)}},
           kResetKey);
  rig.ProgramEnd();
  rig.AnswerReleases();
  ASSERT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  rig.Post(4U, "reset_cycle", {{"expected_cycle_generation", IntegerValue(1)}},
           "40000000000000080000000000000008");
  EXPECT_EQ(rig.replies.refused.back().second.code, "program_cycle_reset_stale");
  EXPECT_EQ(Count(rig, "cell_admission_release"), 1U);
}

// KEEP-AS-REFERENCE test_published_command_in_progress_clears_when_the_command_raises:
// a command that ends refused leaves no command in progress.
TEST(RuntimeReference, APublishedCommandInProgressClearsWhenTheCommandIsRefused) {
  CycleRig rig;
  rig.Start();
  rig.Post(2U, "write_runtime_blackboard", {{"key", Text("not_declared")}, {"value", IntegerValue(1)}}, "k-write");
  const Object commands = Member(FrameOf(rig.owner), "runner_commands").as_object();
  EXPECT_TRUE(Member(commands, "in_progress").is_null());
  EXPECT_TRUE(Member(Ended(rig), "end").is_object());  // it ended, with its refusal
}

// CHANGED-BY R3 (OD-411 (7)) test_execute_just_before_a_reset_marks_resetting_is_refused:
// an idle Reset holds the cycle from its first step: an Execute meanwhile
// is refused busy, naming the Reset; the Reset then ends idle. The
// reference's resend calls `reset_cycle` directly (`_runner_command`:
// `execution_control_command_in_progress`); through the operator surface
// (`run_command`, R3) a resent key of an accepted row gets that row back
// and runs nothing, and the engine accepts the Reset at its first step.
TEST(RuntimeReference, AnExecuteDuringAResetIsRefusedBusy) {
  CycleRig rig;
  Reset(rig, 1U, {{"reload_initial_scene", CanonicalValue(true)}});
  ASSERT_EQ(rig.manager.sent.back().command, "applied_selection");  // the Reset holds the cycle
  rig.Post(2U, "start_run", CycleRig::StartMembers(), "k-start");
  ASSERT_FALSE(rig.replies.refused.empty());
  EXPECT_EQ(rig.replies.refused.back().first, 2U);
  EXPECT_EQ(rig.replies.refused.back().second.code, "execution_control_ingress_busy");
  EXPECT_EQ(Member(rig.replies.refused.back().second.details, "command_in_progress"), Text("reset_cycle"));
  rig.Post(3U, "reset_cycle", {{"reload_initial_scene", CanonicalValue(true)}},
           kResetKey);
  ASSERT_FALSE(rig.replies.accepted.empty());
  EXPECT_EQ(rig.replies.accepted.back().first, 3U);
  EXPECT_EQ(rig.replies.refused.back().first, 2U);  // nothing refused it
  rig.AnswerManager(CycleRig::Applied());
  GrantResetClaim(rig);
  rig.AnswerSceneReload();
  AnswerResetClaimRelease(rig);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.owner.cycle_generation(), 2U);
}

// KEEP-AS-REFERENCE test_native_position_errors_preserve_known_vs_unknown_effect_policy
// (known no effect, unknown): the idle position step names the Reset's key,
// its Program Reset claim and F19's deployment identity, with the cycle
// resetting and the accepted Reset; a known no-effect refusal keeps its
// code, any other leaves the position unknown
// (`program_cycle_reconciliation_required`); nothing is released.
TEST(RuntimeReference, NativePositionErrorsPreserveTheKnownVersusUnknownEffectPolicy) {
  for (const bool known : {true, false}) {
    CycleRig rig;
    rig.Capability(true);
    Reset(rig, 1U, {{"reset_robot_position", CanonicalValue(true)}});
    GrantResetClaim(rig);
    const el::Request *position = rig.Last("reset_robot_position");
    ASSERT_NE(position, nullptr) << known;
    const Object &authorization = Member(position->members, "authorization").as_object();
    EXPECT_EQ(Member(authorization, "request_key"), Text(kResetKey));
    EXPECT_EQ(Member(authorization, "reset_claim_generation"), IntegerValue(8));
    EXPECT_TRUE(Member(authorization, "program_run_id").is_null());
    const Object &carried = Member(authorization, "program_cycle_status").as_object();
    EXPECT_EQ(Member(carried, "state"), Text("resetting"));
    EXPECT_TRUE(Member(carried, "program_run_id").is_null());
    EXPECT_EQ(Member(Member(carried, "accepted_reset").as_object(), "request_key"), Text(kResetKey));
    EXPECT_EQ(Member(Member(carried, "accepted_reset").as_object(), "reset_claim_generation"), IntegerValue(8));
    EXPECT_EQ(Member(Member(position->members, "expected_deployment_identity").as_object(), "graph_revision"),
              Text("graph"));
    RefuseHost(rig, "reset_robot_position", "position_refused",
               known ? Object{{"effect_disposition", Text("known_no_effect")}} : Object{});
    EXPECT_EQ(FailureCode(rig), known ? "position_refused" : "program_cycle_reconciliation_required") << known;
    EXPECT_EQ(Count(rig, "cell_admission_release"), 0U) << known;
  }
}

// KEEP-AS-REFERENCE test_reset_and_run_keys_never_self_conflict: every
// Kernel action a request causes takes its own part of that request's key:
// the run's claim is the Run's key, the Reset's Forced Program End its part
// 1, the run claim's release the Reset's key; no two are the same.
TEST(RuntimeReference, ResetAndRunKeysNeverSelfConflict) {
  CycleRig rig;
  const std::string run_key = "40000000000000010000000000000001";
  Object members = CycleRig::StartMembers();
  for (auto &[name, value] : members)
    if (name == "request_key")
      value = Text(run_key);
  rig.Post(1U, "start_run", std::move(members), run_key);
  rig.AnswerSelection();
  rig.AnswerManager({{"read", Text("node_environment")}, {"value", CanonicalValue(Object{})}});
  rig.AnswerManager({{"read", Text("run_readiness")}, {"value", CanonicalValue(Object{{"can_execute", CanonicalValue(true)}})}});
  rig.AnswerHost("targets", CycleRig::Targets(true));
  const std::string claim =
      Member(Member(rig.Last("cell_admission_acquire")->members, "request").as_object(), "request_key").as_string();
  // The host's receipt names the intent sent (cell_admission.py `acquire`).
  rig.AnswerHost("cell_admission_acquire", rig.StartClaim());
  rig.AnswerManager(CycleRig::Applied());
  rig.AnswerHost("open_run", {});
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  Reset(rig, 2U, {});
  ASSERT_NE(rig.Last("stop_program_run"), nullptr);
  const std::string forced_end = Member(Member(Member(rig.Last("stop_program_run")->members, "request").as_object(),
                                               "request_context").as_object(),
                                        "request_key").as_string();
  rig.ProgramEnd();
  // The run's close is answered before its claim is released (runtime.py 7700-7707).
  if (rig.Last("close_run") != nullptr)
    rig.AnswerHost("close_run", {});
  if (!rig.manager.sent.empty() && rig.manager.sent.back().command == "close_run")
    rig.AnswerManager({});
  ASSERT_NE(rig.Last("cell_admission_release"), nullptr);
  const std::string release =
      Member(Member(rig.Last("cell_admission_release")->members, "request").as_object(), "request_key").as_string();
  EXPECT_EQ(claim, run_key);
  EXPECT_EQ(forced_end, "41000000000000020000000000000002");
  EXPECT_EQ(release, kResetKey);
  const std::set<std::string> keys{claim, forced_end, release};
  EXPECT_EQ(keys.size(), 3U);
}

// KEEP-AS-REFERENCE test_an_accepted_command_ends_refused_or_unknown_as_the_journal_records_it
// (refused): a command accepted at once and refused by the run ends
// refused in its row, with its acceptance time, and leaves no pending
// command. (`unknown` comes only from a lost link, a component fault under
// D10, OD-405.)
TEST(RuntimeReference, AnAcceptedCommandEndsRefusedAsTheJournalRecordsIt) {
  CycleRig rig;
  rig.Start();
  rig.Post(2U, "write_runtime_blackboard", {{"key", Text("not_declared")}, {"value", IntegerValue(1)}},
           "40000000000000090000000000000009");
  // Accepted at once (its reply), then ended refused in its row.
  EXPECT_TRUE(std::any_of(rig.replies.accepted.begin(), rig.replies.accepted.end(),
                          [](const auto &reply) { return reply.first == 2U; }));
  const Object row = Ended(rig);
  ASSERT_FALSE(row.empty());
  EXPECT_TRUE(Member(row, "end").is_object());
  EXPECT_FALSE(Member(row, "accepted_at_ns").is_null());
  EXPECT_TRUE(Member(Member(FrameOf(rig.owner), "runner_commands").as_object(), "in_progress").is_null());
}

}  // namespace
}  // namespace manyforge::program_engine::test

// --- Fifth pass (S2.8): the run's end and the rows' ends. ---

namespace manyforge::program_engine::test {
namespace {

// KEEP-AS-REFERENCE test_a_run_end_without_a_latch_keeps_its_own_reason
// (the stopped case): a run ended by a Program Stop keeps its own end
// reason; every rule returns to its start state once at the run's end, and
// a running run starts no such reset.
TEST(RuntimeReference, ARunEndWithoutALatchKeepsItsOwnReason) {
  CycleRig rig;
  rig.Start();
  EXPECT_EQ(rig.Sent("reset_rule_activation").size(), 0U);
  EXPECT_TRUE(Member(rig.owner.run_owner()->StatusObject(), "run_end").is_null());
  rig.ProgramEnd();
  ASSERT_EQ(rig.owner.run_owner()->state(), RunState::kStopped);
  const Object end = Member(rig.owner.run_owner()->StatusObject(), "run_end").as_object();
  EXPECT_EQ(Member(end, "end_reason"), Text("stopped"));
  EXPECT_EQ(rig.Sent("reset_rule_activation").size(), 1U);
}

// KEEP-AS-REFERENCE test_the_end_of_a_row_follows_the_codes_of_the_contract:
// a row's end is `succeeded`, `refused` before it took effect, `failed`
// after its acceptance, and `unknown` when its effect could not be
// confirmed (`program_cycle_reconciliation_required`), with the typed code
// and its details.
TEST(RuntimeReference, TheEndOfARowFollowsTheCodesOfTheContract) {
  CycleRig rig;
  rig.Capability(true);
  rig.Start();
  // Failed after its acceptance: the Reset's cleanup is refused.
  Reset(rig, 2U, {});
  rig.ProgramEnd();
  RefuseHost(rig, "close_run", "program_run_cleanup_failed", {{"cause_code", Text("program_cycle_reset_failed")}});
  Object end = Member(Ended(rig), "end").as_object();
  EXPECT_EQ(Member(end, "outcome"), Text("failed"));
  EXPECT_EQ(Member(end, "code"), Text("program_run_cleanup_failed"));
  EXPECT_EQ(Member(end, "details"), CanonicalValue(Object{{"cause_code", Text("program_cycle_reset_failed")}}));
  // Unknown: the position step failed with an effect not known to be none.
  Reset(rig, 3U, {{"reset_robot_position", CanonicalValue(true)}}, "40000000000000030000000000000003");
  ASSERT_EQ(rig.Sent("close_run").size(), 2U);  // the refused close is sent again
  rig.AnswerHost("close_run", {});
  ASSERT_NE(rig.Last("reset_robot_position"), nullptr);
  RefuseHost(rig, "reset_robot_position", "position_refused");
  end = Member(Ended(rig), "end").as_object();
  EXPECT_EQ(Member(end, "outcome"), Text("unknown"));
  EXPECT_EQ(Member(end, "code"), Text("program_cycle_reconciliation_required"));
  // Refused before it took effect (the cycle is not Idle).
  rig.Post(4U, "start_run", CycleRig::StartMembers(), "k-start-again");
  end = Member(Ended(rig), "end").as_object();
  EXPECT_EQ(Member(end, "outcome"), Text("refused"));
  EXPECT_EQ(Member(end, "code"), Text("program_cycle_reset_required"));
}

// DX-4294 (2), DX-4292: a Reset of a running run whose end (F3) arrives
// before the containment Stop's answer: that late answer settles the
// containment and is never counted as a release, so the Reset still waits
// for the run's close and its claim release; the claim release, sent after
// the host's `close_run` answer, is outside the closed run (run 0).
TEST(RuntimeReference, ALateContainmentStopAnswerIsNotARelease) {
  CycleRig rig;
  rig.Start();
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  Reset(rig, 2U, {});
  ASSERT_NE(rig.Last("stop_program_run"), nullptr);
  rig.ProgramEnd();
  ASSERT_NE(rig.Last("close_run"), nullptr);
  rig.AnswerHost("stop_program_run", {});  // late: after the run's end
  EXPECT_EQ(rig.owner.state(), CycleState::kResetting);
  EXPECT_EQ(rig.Last("cell_admission_release"), nullptr);  // not before the close
  rig.AnswerHost("close_run", {});
  const el::Request *release = rig.Last("cell_admission_release");
  ASSERT_NE(release, nullptr);
  EXPECT_TRUE(!release->program_run_id.has_value() || *release->program_run_id == 0U);
  EXPECT_EQ(rig.owner.state(), CycleState::kResetting);  // the claim release is still out
}

// Stop matrix 2026-11-29 (stop_all@failure_hold): a Reset that reloads the
// scene, of a run whose end (F3) arrives before the containment Stop's
// answer. That late answer is not the run close's nor the scene restore's:
// the Reset waits for the host's close_run, then its reload (no other release
// before it), then ends Idle with the reloaded scene. Before, the late answer moved the Reset past its restore and the
// abandoned restore kept committing in later cycles.
TEST(RuntimeReference, ALateContainmentStopAnswerDoesNotSkipTheSceneReload) {
  CycleRig rig;
  rig.Start();
  Reset(rig, 2U, {{"reload_initial_scene", CanonicalValue(true)}});
  ASSERT_NE(rig.Last("stop_program_run"), nullptr);
  rig.ProgramEnd();
  ASSERT_NE(rig.Last("close_run"), nullptr);  // settling: the run closes first
  rig.AnswerHost("stop_program_run", {});  // late: after the run's end
  EXPECT_EQ(rig.owner.state(), CycleState::kResetting);
  rig.AnswerHost("close_run", {});
  ASSERT_EQ(rig.manager.sent.back().command, "applied_selection");  // the scene restore began
  rig.AnswerSceneReload();
  rig.AnswerReleases();
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(FailureCode(rig), "");
}

// The same late containment Stop answer, refused (the run had already
// ended): the run's end contained it, so it fails neither the scene restore
// nor the Reset.
TEST(RuntimeReference, ALateRefusedContainmentStopAnswerDoesNotFailTheReset) {
  CycleRig rig;
  rig.Start();
  Reset(rig, 2U, {{"reload_initial_scene", CanonicalValue(true)}});
  const el::Request *stop = rig.Last("stop_program_run");
  ASSERT_NE(stop, nullptr);
  const auto stop_request = stop->request_id;
  rig.ProgramEnd();
  rig.AnswerHost("close_run", {});
  ASSERT_EQ(rig.manager.sent.back().command, "applied_selection");  // the scene restore began
  el::Result refused;
  refused.seq = ++rig.engine.seq;
  refused.request_id = stop_request;
  refused.outcome = el::LinkError{"program_run_not_active", "refused", {}, "kernel"};
  rig.engine.inbox.PostFrame(LinkId::kExecutionHost, refused);  // late: after the run's end
  rig.engine.Settle();
  EXPECT_EQ(rig.owner.state(), CycleState::kResetting);
  EXPECT_EQ(FailureCode(rig), "");
  rig.AnswerSceneReload();
  rig.AnswerReleases();
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(FailureCode(rig), "");
}

}  // namespace
}  // namespace manyforge::program_engine::test
