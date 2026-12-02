// S2.8: reference tests of manyforge_program_runner/tests/test_reset_history.py
// ported on the cycle owner's Reset (S2.4) with History on P4 (S2.5: the
// `manyforge.program_reset_outcome.v1` record), with the cycle rig's scene
// reload. Expected results kept; R2 (OD-411 (7), OD-405) drops the
// `program_cycle_recovery_required` wrapper: a failed Reset's error is its
// own typed code, its cause the code beneath.

#include "cycle_rig_support.hpp"
#include "real_producer_fixtures.hpp"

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
  rig.Post(1U, "reset_cycle", {{"reload_initial_scene", CanonicalValue(true)}},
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
  EXPECT_EQ(Field(reset, "scene_revision_id"), CanonicalValue(1.0));
  EXPECT_TRUE(Field(reset, "cause_code").is_null());
}

// KEEP-AS-REFERENCE test_a_failed_reset_records_its_typed_error_and_cause:
// a Reset whose scene reload fails records `failed` with its typed error
// (the scene owner's message kept) and its cause, and no scene it left.
TEST(ResetHistoryReference, AFailedResetRecordsItsTypedErrorAndCause) {
  CycleRig rig;
  rig.WithHistory();
  rig.Start();
  rig.Post(2U, "reset_cycle", {{"reload_initial_scene", CanonicalValue(true)}},
           kKey);
  rig.ProgramEnd();
  rig.AnswerHost("close_run", {});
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
  HistoryRecorder history(losing, clock, [] { return std::int64_t{1'700'000'000'000'000'000}; }, log, "0123456789abcdef");
  CycleRig rig;  // destroyed before the History producer it holds
  rig.owner.SetHistory(&history);
  rig.Post(1U, "reset_cycle", {}, kKey);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.owner.cycle_generation(), 2U);
  EXPECT_EQ(losing.lost, 1U);
  ASSERT_FALSE(rig.replies.accepted.empty());
  EXPECT_TRUE(rig.replies.refused.empty());
}

// OD-440 (b): a Start an operator Stop held before admission, then a Reset
// ends the run: History records the attempt `not_started`, from when the
// Program reached the node to the run's end, with the Stop's fence and its
// hold revision as its cause.
TEST(ResetHistoryReference, AResetEndsAStartHeldBeforeAdmissionAsNotStarted) {
  CycleRig rig;
  rig.WithHistory();
  LeafScript &script = rig.engine.leaves.scripts["a"];
  script.kind = LeafScript::Kind::kWaitRequest;
  script.not_started_codes = {"program_node_stop_fence_active"};
  rig.Start();
  {
    // F3 (sample `run_scope_settled`): an operator Stop holds `a`.
    auto frame = std::get<el::Fact>(test_fixtures::LoadL1Frame("run_scope_settled"));
    frame.seq = ++rig.engine.seq;
    test_fixtures::ReplaceFixtureMember(frame.subject, "program_run_id", IntegerValue(1));
    Object scope = Field(CanonicalValue(frame.value), "scope").as_object();
    test_fixtures::ReplaceFixtureMember(scope, "hold_revision", IntegerValue(2));
    test_fixtures::ReplaceFixtureMember(scope, "program_run_id", IntegerValue(1));
    test_fixtures::ReplaceFixtureMember(scope, "held_node_indices",
                                        CanonicalValue(CanonicalValue::Array{IntegerValue(0)}));
    test_fixtures::ReplaceFixtureMember(scope, "ready_node_indices", CanonicalValue(CanonicalValue::Array{}));
    test_fixtures::ReplaceFixtureMember(scope, "program_held_nodes", CanonicalValue(CanonicalValue::Array{}));
    test_fixtures::ReplaceFixtureMember(scope, "rule_id", CanonicalValue());
    test_fixtures::ReplaceFixtureMember(scope, "stopped_by", CanonicalValue());
    test_fixtures::ReplaceFixtureMember(frame.value, "scope", CanonicalValue(std::move(scope)));
    Object hold = Field(CanonicalValue(frame.value), "program_run_hold").as_object();
    test_fixtures::ReplaceFixtureMember(hold, "hold_revision", IntegerValue(2));
    test_fixtures::ReplaceFixtureMember(hold, "program_run_id", IntegerValue(1));
    test_fixtures::ReplaceFixtureMember(frame.value, "program_run_hold", CanonicalValue(std::move(hold)));
    rig.engine.inbox.PostFrame(LinkId::kExecutionHost, frame);
    rig.engine.Settle();
  }
  const el::Request *start = rig.Last("test_command");
  ASSERT_NE(start, nullptr);
  el::Result refused;
  refused.seq = ++rig.engine.seq;
  refused.request_id = start->request_id;
  refused.outcome = el::LinkError{"program_node_stop_fence_active", "held by a Stop", {}, "kernel"};
  rig.engine.inbox.PostFrame(LinkId::kExecutionHost, refused);
  rig.engine.Settle();
  ASSERT_TRUE(rig.records.attempts.empty());  // written when the hold ends
  rig.engine.clock.Advance(20 * kMs);
  rig.Post(2U, "reset_cycle", {}, kKey);
  rig.ProgramEnd();
  ASSERT_EQ(rig.records.attempts.size(), 1U);
  const CanonicalValue &attempt = rig.records.attempts[0];
  EXPECT_EQ(Field(attempt, "node_instance_id"), Text("a"));
  EXPECT_EQ(Field(attempt, "outcome"), Text("not_started"));
  EXPECT_EQ(Field(Field(attempt, "error"), "code"), Text("program_node_stop_fence_active"));
  EXPECT_EQ(Field(Field(Field(attempt, "error"), "details"), "hold_revision"), CanonicalValue(2.0));
  EXPECT_EQ(Field(attempt, "duration_ms"), CanonicalValue(20.0));
  EXPECT_EQ(Field(attempt, "finished_at_ns"), Text(std::to_string(rig.engine.clock.Now())));
}

}  // namespace
}  // namespace manyforge::program_engine::test
