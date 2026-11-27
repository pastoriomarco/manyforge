// S2.8: reference tests of manyforge_program_runner/tests/test_reset_history.py
// ported on the cycle owner's Reset (S2.4) with History on P4 (S2.5: the
// `manyforge.program_reset_outcome.v1` record), with the cycle rig's scene
// reload. Expected results kept; R2 (OD-411 (7), OD-405) drops the
// `program_cycle_recovery_required` wrapper: a failed Reset's error is its
// own typed code, its cause the code beneath.

#include "cycle_rig_support.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] const CanonicalValue &Field(const CanonicalValue &value, const char *name) {
  static const CanonicalValue missing;
  const CanonicalValue *member = value.is_object() ? value.find_object_member(name) : nullptr;
  return member != nullptr ? *member : missing;
}

const std::string kKey = "40000000000000020000000000000002";

void GrantResetClaim(CycleRig &rig) {
  const el::Request *acquire = rig.Last("cell_admission_acquire");
  ASSERT_NE(acquire, nullptr);
  const Object intent = Member(acquire->members, "request").as_object();
  rig.AnswerHost("cell_admission_acquire",
                 {{"claim", CanonicalValue(Object{{"claim_generation", IntegerValue(8)},
                                                  {"acquired_admission_generation", IntegerValue(41)},
                                                  {"intent", CanonicalValue(intent)}})}});
}

// KEEP-AS-REFERENCE test_a_reset_that_reloads_the_scene_records_what_it_used_and_left:
// an idle Reset that reloads the scene records, once it succeeded, what it
// reloaded: the Applied Program's revision and record digest, and the scene
// revision it left.
TEST(ResetHistoryReference, AResetThatReloadsTheSceneRecordsWhatItUsedAndLeft) {
  CycleRig rig;
  rig.WithHistory();
  rig.Post(1U, "reset_cycle", {{"options", CanonicalValue(Object{{"reload_initial_scene", CanonicalValue(true)}})}},
           kKey);
  rig.AnswerManager(CycleRig::Applied());
  GrantResetClaim(rig);
  rig.AnswerSceneReload();
  // The Program Reset claim is released once before the cycle is Idle
  // (runtime.py 7127; test_runtime.py 2278: one release).
  ASSERT_EQ(rig.Sent("cell_admission_release").size(), 1U);
  rig.AnswerHost("cell_admission_release", {});
  ASSERT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  ASSERT_EQ(rig.ResetRecords().size(), 1U);
  const CanonicalValue &record = rig.ResetRecords()[0];
  EXPECT_EQ(Field(record, "outcome"), Text("succeeded"));
  const CanonicalValue &reset = Field(record, "reset");
  EXPECT_EQ(Field(reset, "reload_initial_scene"), CanonicalValue(true));
  EXPECT_EQ(Field(reset, "reset_robot_position"), CanonicalValue(false));
  EXPECT_EQ(Field(reset, "reset_stored_values"), CanonicalValue(false));
  EXPECT_TRUE(Field(reset, "program_run_id").is_null());
  EXPECT_EQ(Field(reset, "program_revision"), Text("p1"));
  EXPECT_EQ(Field(reset, "applied_record_digest"), Text("sha256:applied"));
  EXPECT_EQ(Field(reset, "scene_revision_id"), Text("r1"));
  EXPECT_TRUE(Field(reset, "cause_code").is_null());
}

// KEEP-AS-REFERENCE test_a_failed_reset_records_its_typed_error_and_cause:
// a Reset whose scene reload fails records `failed` with its typed error
// (the scene owner's message kept) and its cause, and no scene it left.
TEST(ResetHistoryReference, AFailedResetRecordsItsTypedErrorAndCause) {
  CycleRig rig;
  rig.WithHistory();
  rig.Start();
  rig.Post(2U, "reset_cycle", {{"options", CanonicalValue(Object{{"reload_initial_scene", CanonicalValue(true)}})}},
           kKey);
  rig.ProgramEnd();
  ASSERT_EQ(rig.manager.sent.back().command, "applied_selection");
  el::Result refused;
  refused.seq = ++rig.engine.seq;
  refused.request_id = rig.manager.sent.back().request_id;
  refused.outcome = el::LinkError{"scene_owner_unavailable", "logical scene owner unavailable", {}, "manager"};
  rig.engine.inbox.PostFrame(LinkId::kManager, refused);
  rig.engine.Settle();
  ASSERT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  ASSERT_EQ(rig.ResetRecords().size(), 1U);
  const CanonicalValue &record = rig.ResetRecords()[0];
  EXPECT_EQ(Field(record, "outcome"), Text("failed"));
  EXPECT_EQ(Field(Field(record, "error"), "code"), Text("program_cycle_reset_scene_preparation_failed"));
  EXPECT_NE(Field(Field(record, "error"), "message").as_string().find("logical scene owner unavailable"),
            std::string::npos);
  // The cause is the code beneath the Reset's error (the scene preparation's).
  EXPECT_EQ(Field(Field(record, "reset"), "cause_code"), Text("program_scene_preparation_failed"));
  EXPECT_TRUE(Field(Field(record, "reset"), "scene_revision_id").is_null());
}

/// A History writer that loses every row (P4 is fire and forget).
class LosingRecords final : public RecordSubmitter {
 public:
  void SubmitAttempt(CanonicalValue) noexcept override { ++lost; }
  void SubmitRunEvent(CanonicalValue) noexcept override { ++lost; }
  void SubmitRecord(CanonicalValue) noexcept override { ++lost; }
  std::size_t lost{0U};
};

// KEEP-AS-REFERENCE test_a_lost_history_row_never_changes_the_reset_result:
// the Reset's History row is lost; the Reset still ends idle at the next
// generation, its result unchanged, one row given to History.
TEST(ResetHistoryReference, ALostHistoryRowNeverChangesTheResetResult) {
  FakeClock clock;
  RecordingLog log;
  LosingRecords losing;
  HistoryRecorder history(losing, clock, [] { return std::int64_t{1'700'000'000'000'000'000}; }, log);
  CycleRig rig;  // destroyed before the History producer it holds
  rig.owner.SetHistory(&history);
  rig.Post(1U, "reset_cycle", {{"options", CanonicalValue(Object{})}}, kKey);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.owner.cycle_generation(), 2U);
  EXPECT_EQ(losing.lost, 1U);
  ASSERT_FALSE(rig.replies.accepted.empty());
  EXPECT_TRUE(rig.replies.refused.empty());
}

}  // namespace
}  // namespace manyforge::program_engine::test
