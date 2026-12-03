// S2.8 Round H (batch H06): reference cases of
// manyforge_program_runner/tests/test_runtime.py ported on the cycle owner,
// with CycleRig. Expected results kept. The runner's journal rows (the start
// settlement, the `_allowed` projection) and its lost-reply recovery are not
// ported: the engine restores no runs and the link answers every request once.

#include "cycle_rig_support.hpp"

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

const std::string kResetKey = "40000000000000060000000000000006";
const std::string kResetKeyRetry = "40000000000000060000000000000007";
const std::string kSceneKey = "k-refuse-scene";
const std::string kStaleWriteKey = "k-stale-write";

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

/// The runner's ended rows with this request key, in the frame's order
/// (copies, so they outlive the frame they were read from).
[[nodiscard]] std::vector<Object> EndedRows(const CycleRig &rig, const std::string &key) {
  std::vector<Object> rows;
  const Object commands = Member(FrameOf(rig.owner), "runner_commands").as_object();
  for (const auto &row : Member(commands, "ended").as_array())
    if (Member(row.as_object(), "request_key") == Text(key))
      rows.push_back(row.as_object());
  return rows;
}

/// Answers the close of the run on both links and the rule reset of a
/// Reset, each once, but never its claim release (the caller answers or
/// refuses that one).
void AnswerCloseAndRules(CycleRig &rig, std::set<std::uint64_t> &answered) {
  for (bool progress = true; progress;) {
    progress = false;
    for (const auto &request : rig.engine.host.sent)
      if ((request.command == "close_run" || request.command == "reset_rule_activation") &&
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

}  // namespace

// KEEP-AS-REFERENCE test_failed_start_without_a_host_run_resets_once_per_press:
// a start that failed without a host run (the engine's analogue is a
// refused `open_run`, before any run owner exists) is reset by each press.
// The first press sends no stop, and its refused claim release fails the
// Reset with that refusal's code; the next press releases again and ends Idle
// at the next generation. (The runner's start settlement `proven_no_effect`
// is its journal's record: not ported.)
TEST(RuntimeRef8H06, AFailedStartWithoutAHostRunResetsOncePerPress) {
  CycleRig rig;
  rig.StartToClaim();
  rig.AnswerHost("cell_admission_acquire", rig.StartClaim());
  rig.AnswerManager(CycleRig::Applied());
  RefuseHost(rig, "open_run", "program_run_open_refused", {}, "the host did not open the run");
  ASSERT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);

  std::set<std::uint64_t> answered;
  rig.Post(2U, "reset_cycle", {}, kResetKey);
  ASSERT_FALSE(rig.replies.accepted.empty());
  EXPECT_EQ(rig.replies.accepted.back().first, 2U);
  // No run was created: nothing to stop, one release of the claim.
  EXPECT_TRUE(rig.Sent("stop_program_run").empty());
  AnswerCloseAndRules(rig, answered);
  ASSERT_EQ(rig.Sent("cell_admission_release").size(), 1U);
  RefuseHost(rig, "cell_admission_release", "settlement_validator_unavailable", {},
             "settlement validator is unavailable");
  EXPECT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  EXPECT_EQ(FailureCode(rig), "settlement_validator_unavailable");

  // The next press continues the Reset: its claim is released again.
  rig.Post(3U, "reset_cycle", {}, kResetKeyRetry);
  ASSERT_FALSE(rig.replies.accepted.empty());
  EXPECT_EQ(rig.replies.accepted.back().first, 3U);
  AnswerCloseAndRules(rig, answered);
  const el::Request *release = rig.Last("cell_admission_release");
  ASSERT_NE(release, nullptr);
  rig.engine.Answer(release->request_id);
  rig.engine.Settle();
  EXPECT_EQ(rig.Sent("cell_admission_release").size(), 2U);
  EXPECT_TRUE(rig.Sent("stop_program_run").empty());
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(rig.owner.cycle_generation(), 2U);
}

// KEEP-AS-REFERENCE test_a_refusal_before_acceptance_is_a_row_and_its_replay_is_refused_again
// (the scene part): a scene preparation asked of a running cycle is refused
// `authoring_not_ready` before acceptance; it is one row that ends refused
// with no acceptance time, its replay gets that refusal back without a
// second row, and nothing is sent to the host or the Manager.
TEST(RuntimeRef8H06, ARefusedSceneRequestIsARowAndItsReplayIsRefusedAgain) {
  CycleRig rig;
  rig.Start();
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  const Object request{{"request_key", Text(kSceneKey)},
                       {"source_label", Text("headless_apply_completion")},
                       {"expected_applied_record_digest", Text("sha256:applied")},
                       {"expected_admission_generation", IntegerValue(1)}};
  const std::size_t manager_sent = rig.manager.sent.size();
  const std::size_t host_sent = rig.engine.host.sent.size();

  rig.Post(2U, "prepare_applied_scene", request, kSceneKey);
  ASSERT_FALSE(rig.replies.refused.empty());
  EXPECT_EQ(rig.replies.refused.back().first, 2U);
  EXPECT_EQ(rig.replies.refused.back().second.code, "authoring_not_ready");

  rig.Post(3U, "prepare_applied_scene", request, kSceneKey);
  ASSERT_FALSE(rig.replies.refused.empty());
  EXPECT_EQ(rig.replies.refused.back().first, 3U);
  EXPECT_EQ(rig.replies.refused.back().second.code, "authoring_not_ready");

  const std::vector<Object> rows = EndedRows(rig, kSceneKey);
  ASSERT_EQ(rows.size(), 1U);  // one row: the replay is not a second one
  EXPECT_EQ(Member(rows[0], "kind"), Text("scene_preparation"));
  EXPECT_TRUE(Member(rows[0], "accepted_at_ns").is_null());
  const Object &end = Member(rows[0], "end").as_object();
  EXPECT_EQ(Member(end, "outcome"), Text("refused"));
  EXPECT_EQ(Member(end, "code"), Text("authoring_not_ready"));
  // Nothing ran: no host or Manager request.
  EXPECT_EQ(rig.manager.sent.size(), manager_sent);
  EXPECT_EQ(rig.engine.host.sent.size(), host_sent);
}

// DIVERGENCE (test_a_refusal_before_acceptance_is_a_row_and_its_replay_is_refused_again,
// the runtime write part): the runner refuses a runtime control whose
// `expected_run_revision` is not the run's current revision before accepting
// it (runtime.py 5163-5173, `program_runtime_control_stale`, with its details).
// The engine accepts `write_runtime_blackboard` at once
// (cycle_owner.cpp:424-426) and its run applies the write without reading
// that revision (run_owner.cpp:1078-1100); the revision check exists only on
// the persistent-value path (stored_value_commands.cpp:207-215). Disabled:
// expected to fail until the engine checks the revision before acceptance.
TEST(RuntimeRef8H06, AStaleRuntimeWriteIsRefusedBeforeAcceptanceAsARow) {
  CycleRig rig;
  rig.Start();
  const Object write{{"key", Text("count")}, {"value", IntegerValue(1)}, {"expected_run_revision", IntegerValue(9)}};
  rig.Post(2U, "write_runtime_blackboard", write, kStaleWriteKey);
  ASSERT_FALSE(rig.replies.refused.empty());
  EXPECT_EQ(rig.replies.refused.back().first, 2U);
  EXPECT_EQ(rig.replies.refused.back().second.code, "program_runtime_control_stale");
  EXPECT_EQ(Member(rig.replies.refused.back().second.details, "expected_run_revision"), IntegerValue(9));
  EXPECT_EQ(Member(rig.replies.refused.back().second.details, "current_run_revision"), IntegerValue(1));

  // The replay is refused again and runs nothing; one row, with no acceptance time.
  rig.Post(3U, "write_runtime_blackboard", write, kStaleWriteKey);
  ASSERT_FALSE(rig.replies.refused.empty());
  EXPECT_EQ(rig.replies.refused.back().first, 3U);
  EXPECT_EQ(rig.replies.refused.back().second.code, "program_runtime_control_stale");
  const std::vector<Object> rows = EndedRows(rig, kStaleWriteKey);
  ASSERT_EQ(rows.size(), 1U);
  EXPECT_TRUE(Member(rows[0], "accepted_at_ns").is_null());
  EXPECT_EQ(Member(Member(rows[0], "end").as_object(), "code"), Text("program_runtime_control_stale"));
}

}  // namespace manyforge::program_engine::test
