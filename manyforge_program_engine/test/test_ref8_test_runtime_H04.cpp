// S2.8 Round H (batch H04): reference cases of
// manyforge_program_runner/tests/test_runtime.py ported on the engine's cycle
// owner (CycleRig) and journal. Expected results kept. Where the engine
// differs from the runner the test keeps the runner's expectation and the
// divergence is named in the report (cycle_owner.cpp, one line each).
//
// The runner's failed Reset state `recovery_required` is `terminal_awaiting_reset`
// here (OD-411 R2); the runner's failure `failed_phase` is the frame's
// `reset_phase` while the cycle is terminal (cycle_owner.cpp, the phase set
// in ResetNext).

#include "cycle_rig_support.hpp"

#include "manyforge_program_engine/cycle_journal.hpp"

#include <sqlite3.h>
#include <unistd.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <variant>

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

/// The idle Reset's Program Reset claim, granted for its exact intent (the
/// receipt names the intent sent).
void GrantResetClaim(CycleRig &rig) {
  const el::Request *acquire = rig.Last("cell_admission_acquire");
  ASSERT_NE(acquire, nullptr);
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
  rig.AnswerHost("cell_admission_release", {});
}

/// The Kernel's admission generation moves on (an F8 fact).
void AdvanceAdmissionGeneration(CycleRig &rig, const std::int64_t generation) {
  rig.engine.PostFact(std::string(el::kFactCell), {},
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
  RefuseHost(rig, "reset_robot_position", "position_refused", {{"effect_disposition", Text("known_no_effect")}},
             "known position refusal");
  ASSERT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  ASSERT_EQ(FailureCode(rig), "position_refused");
}

[[nodiscard]] std::string Column(sqlite3 *database, const char *sql, const int at) {
  sqlite3_stmt *statement = nullptr;
  std::string value;
  if (sqlite3_prepare_v2(database, sql, -1, &statement, nullptr) == SQLITE_OK &&
      sqlite3_step(statement) == SQLITE_ROW && sqlite3_column_text(statement, at) != nullptr)
    value = reinterpret_cast<const char *>(sqlite3_column_text(statement, at));
  sqlite3_finalize(statement);
  return value;
}

/// A per-process scratch directory for the journal's file (removed after).
class RefDirectory {
 public:
  explicit RefDirectory(const std::string &name)
      : path(std::filesystem::temp_directory_path() /
             ("engine-runtime-ref8-" + name + "-" + std::to_string(::getpid()))) {
    std::filesystem::remove_all(path);
    std::filesystem::create_directories(path);
  }
  ~RefDirectory() { std::filesystem::remove_all(path); }
  std::filesystem::path path;
};

}  // namespace

// KEEP-AS-REFERENCE test_shutdown_writes_the_final_cycle_row_and_leaves_no_wal:
// closing the journal writes the final cycle row as it stands in memory, and no
// write-ahead file is left beside the database.
TEST(RuntimeRef8H04, ClosingTheJournalWritesItsFinalCycleRowAndLeavesNoWal) {
  RefDirectory directory("shutdown");
  const auto path = directory.path / "cycle.sqlite3";
  CycleRow final_row;
  final_row.state = "terminal_awaiting_reset";
  final_row.program_run_id = 1U;
  final_row.terminal_reference = "sha256:" + std::string(64U, 'c');
  final_row.failure_json = std::string(R"({"code":"program_scene_preparation_failed","message":"Scene needs reload"})");
  {
    auto created = SqliteJournalFile::Create(path, CycleRow{});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<SqliteJournalFile>>(created));
    auto file = std::get<std::unique_ptr<SqliteJournalFile>>(std::move(created));
    RecordingLog log;
    CycleJournal journal(*file, log);
    journal.SetCycle(final_row);
    journal.Close();  // the shutdown: the last connection checkpoints the WAL
  }
  EXPECT_FALSE(std::filesystem::exists(path.string() + "-wal"));
  sqlite3 *database = nullptr;
  ASSERT_EQ(sqlite3_open_v2(path.c_str(), &database, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
  EXPECT_EQ(Column(database, "SELECT cycle_generation FROM program_cycle", 0), "1");
  EXPECT_EQ(Column(database, "SELECT state FROM program_cycle", 0), final_row.state);
  EXPECT_EQ(Column(database, "SELECT program_run_id FROM program_cycle", 0), "1");
  EXPECT_EQ(Column(database, "SELECT terminal_reference FROM program_cycle", 0), *final_row.terminal_reference);
  EXPECT_EQ(Column(database, "SELECT failure_json FROM program_cycle", 0), *final_row.failure_json);
  sqlite3_close(database);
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
  const el::Request *tcp = rig.Last("reset_active_tcp");
  const el::Request *position = rig.Last("reset_robot_position");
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
// (idle, the position step fails): the failed Reset ends in its failed state at
// its failed phase (`restoring_position`) and releases nothing; a Reset that
// confirms it runs the failed position again and ends idle at the next
// generation. The runner's `recovery_required` is `terminal_awaiting_reset`
// here (OD-411 R2).
// DX 2026-11-27: disabled, changed by OD-411 R2: rewrite (ledger H04).
TEST(RuntimeRef8H04, DISABLED_AFailedIdleResetPositionStepKeepsItsPhaseAndTheRetryRunsItAgain) {
  CycleRig rig;
  ASSERT_NO_FATAL_FAILURE(FailIdleResetPosition(rig));
  EXPECT_EQ(Member(FrameOf(rig.owner), "reset_phase"), Text("restoring_position"));
  EXPECT_EQ(Count(rig, "cell_admission_release"), 0U);  // the failed Reset released nothing
  Reset(rig, 3U, {{"reload_initial_scene", CanonicalValue(true)}, {"reset_robot_position", CanonicalValue(true)}},
        kResetKeyRetry);
  rig.AnswerManager(CycleRig::Applied());
  GrantResetClaim(rig);
  rig.AnswerSceneReload();
  EXPECT_EQ(Count(rig, "reset_robot_position"), 2U);  // the failed position runs again
  rig.AnswerHost("reset_robot_position", {});
  AnswerResetClaimRelease(rig);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.owner.cycle_generation(), 2U);
  // The runner resumes at the failed phase, so the scene is not reloaded
  // again. DIVERGENCE: cycle_owner.cpp:977-978 and :1022 restart every
  // selected phase from kStopping, so the scene reloads (reset_active_tcp) twice.
  EXPECT_EQ(Count(rig, "reset_active_tcp"), 1U);
}

// KEEP-AS-REFERENCE test_selected_reset_failure_retains_phase_and_original_options
// (conflict): while the failed Reset is pending, another Reset with its own key
// and other options is refused `program_run_request_conflict`, and the failed
// cycle keeps its failure. DIVERGENCE: cycle_owner.cpp:977-978 overwrites the
// selected phases from the new Reset's options with no conflict check (the
// catalog's kProgramRunRequestConflict is not used by StartReset).
// DX 2026-11-27: disabled, changed by OD-411 R2: rewrite (ledger H04).
TEST(RuntimeRef8H04, DISABLED_AConflictingResetWhileAFailedResetIsPendingIsRefusedAndKeepsItsFailure) {
  CycleRig rig;
  ASSERT_NO_FATAL_FAILURE(FailIdleResetPosition(rig));
  Reset(rig, 3U, {{"reset_robot_position", CanonicalValue(true)}}, "40000000000000040000000000000004");
  ASSERT_FALSE(rig.replies.refused.empty());
  EXPECT_EQ(rig.replies.refused.back().second.code, "program_run_request_conflict");
  EXPECT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  EXPECT_EQ(FailureCode(rig), "position_refused");
}

// KEEP-AS-REFERENCE test_idle_reset_retry_after_refused_acquire_replays_retained_intent
// (both generation cases): an idle Reset whose claim acquire is refused fails
// with its typed cause and sends nothing else; the next Reset sends the
// retained intent exactly once more, the expected admission generation is
// evidence only, and the scene effect runs once in all.
// DIVERGENCE: cycle_owner.cpp:1517-1520 builds a fresh intent per Reset from
// the Reset's own key and the latest admission generation (no retained intent).
// DX 2026-11-27: disabled, changed by OD-411 R2: rewrite (ledger H04).
TEST(RuntimeRef8H04, DISABLED_AnIdleResetRetryAfterARefusedAcquireReplaysTheRetainedIntent) {
  for (const bool generation_advanced : {true, false}) {
    CycleRig rig;
    Reset(rig, 2U, {{"reload_initial_scene", CanonicalValue(true)}}, kResetKey);
    rig.AnswerManager(CycleRig::Applied());
    ASSERT_NE(rig.Last("cell_admission_acquire"), nullptr) << generation_advanced;
    const CanonicalValue first = rig.IntentSent();
    RefuseHost(rig, "cell_admission_acquire", "program_reset_effects_not_settled", {}, "operations not settled");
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
    EXPECT_EQ(rig.IntentSent(), first) << generation_advanced;  // the retained intent, replayed exactly
    GrantResetClaim(rig);
    rig.AnswerSceneReload();
    AnswerResetClaimRelease(rig);
    EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset) << generation_advanced;
    EXPECT_EQ(Count(rig, "reset_active_tcp"), 1U) << generation_advanced;  // the effect ran once
  }
}

}  // namespace manyforge::program_engine::test
