// OD-505 (71): History records the deciding F4 per attempt as typed, bounded
// data (OD-501 form), written behind. Cause: RecordAttempt wrote no
// assessment and P4NodeAttempt had no member for it, so cutting the node's
// F4 latch (OD-502 (b)) would have lost the operation's participant rows
// from all debugging evidence. Correction: P4NodeAttempt `assessment`
// (OperationAssessmentValue, the attempt's deciding row, copied typed from
// its verified message); the flight recorder keeps none (the attempt's own
// entry has it); a batch whose entries do not fit one P4 frame goes in
// halves (RecordsWriter::DeliverEntries).

#include "manyforge_program_engine/records_writer.hpp"

#include "history_capture_support.hpp"
#include "owner_rig_support.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

[[nodiscard]] const CanonicalValue *AttemptOf(const std::vector<CanonicalValue> &attempts, const std::string &node) {
  for (const auto &attempt : attempts)
    if (const auto *id = attempt.find_object_member("node_instance_id"); id != nullptr && *id == Text(node))
      return &attempt;
  return nullptr;
}

[[nodiscard]] OwnerRigOptions WithHistory() {
  OwnerRigOptions options;
  options.history = true;
  return options;
}

// A failed motion: its attempt's entry carries the deciding F4 whole and
// typed (its operation with the participant rows, the recovery assessment,
// the recovery participants, `resident`).
TEST(Od505HistoryF4, AFailedMotionsAttemptCarriesItsDecidingAssessmentTyped) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, WithHistory());
  const std::uint64_t submit = rig.Submit("tool_move");
  ASSERT_NE(submit, 0U);
  rig.Assessment(submit, "failed", "none", false, 0, "no_effect", "", false);
  rig.Result(submit, {{"outcome", Text("failed")},
                      {"terminal_error", Obj({{"code", Text("planning_failed")}, {"details", Obj({})}})}});
  const CanonicalValue *attempt = AttemptOf(rig.records.attempts, "tool_move");
  ASSERT_NE(attempt, nullptr);
  EXPECT_EQ(*attempt->find_object_member("outcome"), Text("failed"));
  const CanonicalValue *assessment = attempt->find_object_member("assessment");
  ASSERT_NE(assessment, nullptr);
  ASSERT_TRUE(assessment->is_object());
  EXPECT_EQ(*assessment->find_object_member("operation_id"), IntegerValue(static_cast<std::int64_t>(submit)));
  EXPECT_EQ(*assessment->find_object_member("resident"), CanonicalValue(false));
  const CanonicalValue &operation = *assessment->find_object_member("operation");
  EXPECT_EQ(*operation.find_object_member("state"), Text("failed"));
  const auto &participants = operation.find_object_member("participants")->as_array();
  ASSERT_EQ(participants.size(), 1U);
  EXPECT_EQ(*participants[0].find_object_member("resources"), CanonicalValue(CanonicalValue::Array{Text("arm")}));
  const CanonicalValue &recovery = *assessment->find_object_member("recovery_assessment");
  EXPECT_EQ(*recovery.find_object_member("status"), Text("action_required"));
  EXPECT_EQ(*recovery.find_object_member("assessment_revision"), IntegerValue(2));
  EXPECT_TRUE(assessment->find_object_member("recovery_participants")->is_array());
}

// An attempt without an F4 (a motion that succeeded on its result alone)
// carries `assessment: null`.
TEST(Od505HistoryF4, AnAttemptWithoutAnAssessmentCarriesNull) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, WithHistory());
  const std::uint64_t submit = rig.Submit("arm_move");
  ASSERT_NE(submit, 0U);
  rig.Result(submit, {{"outcome", Text("succeeded")}});
  const CanonicalValue *attempt = AttemptOf(rig.records.attempts, "arm_move");
  ASSERT_NE(attempt, nullptr);
  EXPECT_EQ(*attempt->find_object_member("outcome"), Text("succeeded"));
  const CanonicalValue *assessment = attempt->find_object_member("assessment");
  ASSERT_NE(assessment, nullptr);
  EXPECT_TRUE(assessment->is_null());
}

/// The facts of one attempt carrying `f4` (a verified operation_assessment
/// frame's value).
[[nodiscard]] AttemptRecordFacts FactsWith(const std::uint64_t n, const HeldEvent &f4) {
  AttemptRecordFacts facts;
  facts.attempt = NodeAttempt{7U, "pick/approach", n};
  facts.node_id = "motion.move_to_pose";
  facts.started_at_utc_ns = 1'700'000'000'000'000'000;
  facts.finished_at_ns = 123456789012;
  facts.finished_at_utc_ns = 1'700'000'000'250'000'000;
  facts.duration_ms = 250.5;
  facts.outcome = link::P4AttemptOutcome::failed;
  facts.error = TypedError::Make("planning_failed");
  const LinkFrame &frame = f4.frame();
  facts.assessment.Keep(frame.message(), frame.l1_fact()->fact_as_operation_assessment()->value());
  return facts;
}

[[nodiscard]] HeldEvent F4(const std::uint64_t request) {
  const auto id = IntegerValue(static_cast<std::int64_t>(request));
  return FactFrameOf(
      LinkId::kExecutionHost, "operation_assessment", {{"request_id", id}},
      CompletedFactValue("operation_assessment",
                         {{"operation", Obj({{"state", Text("failed")},
                                             {"operation_id", id},
                                             {"operation_revision", IntegerValue(2)},
                                             {"participants", CanonicalValue(CanonicalValue::Array{Obj(
                                                                  {{"state", Text("failed")},
                                                                   {"resources", CanonicalValue(CanonicalValue::Array{
                                                                                     Text("arm")})}})})}})},
                          {"operation_id", id},
                          {"recovery_assessment", Obj({{"status", Text("action_required")}})},
                          {"recovery_participants", CanonicalValue(CanonicalValue::Array{})},
                          {"resident", CanonicalValue(false)}}));
}

class Frames final : public RecordsChannel {
 public:
  bool Send(const std::string_view frame) override {
    std::unique_lock lock(mutex);
    frames.emplace_back(frame);
    changed.notify_all();
    // The first frame is held until the test opens: what is submitted
    // meanwhile is taken as one batch.
    changed.wait(lock, [this] { return open || frames.size() > 1U; });
    return true;
  }
  void Open() {
    const std::lock_guard lock(mutex);
    open = true;
    changed.notify_all();
  }
  bool open{false};
  bool Await(const std::size_t count) {
    std::unique_lock lock(mutex);
    return changed.wait_for(lock, std::chrono::seconds(5), [&] { return frames.size() >= count; });
  }
  std::mutex mutex;
  std::condition_variable changed;
  std::vector<std::string> frames;
};

// Two attempts whose F4s do not fit one P4 frame together go in two frames,
// each whole; none is lost.
TEST(Od505HistoryF4, EntriesThatDoNotFitOneFrameTogetherGoInSeparateFramesWhole) {
  const HeldEvent first_f4 = F4(11U);
  const HeldEvent second_f4 = F4(12U);
  const AttemptRecordFacts first = FactsWith(1U, first_f4);
  const AttemptRecordFacts second = FactsWith(2U, second_f4);
  // The frame bound: one entry fits, both together do not.
  std::size_t one = 0U;
  std::size_t both = 0U;
  {
    HistoryEncoder encoder;
    const AttemptRecordFacts *single[] = {&first};
    one = encoder.Batch("0123456789abcdef", single, {}, std::nullopt).size();
    const AttemptRecordFacts *pair[] = {&first, &second};
    both = encoder.Batch("0123456789abcdef", pair, {}, std::nullopt).size();
  }
  ASSERT_GT(one, 0U);
  ASSERT_GT(both, one);
  Frames channel;
  RecordsLimits limits;
  limits.frame_bytes = one + (both - one) / 2U;
  {
    // Both are queued before the writer takes them (one batch of two).
    RecordsWriter writer("0123456789abcdef", &channel, [](core::LogSeverity, std::string_view, std::string_view) {},
                         [] { return std::int64_t{1'700'000'000'000'000'000}; }, limits);
    AttemptRecordFacts held = first;
    held.attempt.node_attempt_id = 3U;
    held.assessment = KeptFact{};
    writer.SubmitAttempt(held);
    ASSERT_TRUE(channel.Await(1U));  // the writer is held in its first Send
    writer.SubmitAttempt(first);
    writer.SubmitAttempt(second);
    channel.Open();
    ASSERT_TRUE(channel.Await(3U));
    ASSERT_TRUE(history_test::AwaitAttemptsSent(writer, 3U));
    EXPECT_EQ(writer.AttemptHealth().lost_count, 0U);
    EXPECT_EQ(writer.AttemptHealth().sent_count, 3U);
  }
  ASSERT_EQ(channel.frames.size(), 3U);
  std::vector<std::uint64_t> operations;
  for (std::size_t i = 1U; i < channel.frames.size(); ++i) {
    const std::string &frame = channel.frames[i];
    const CanonicalValue record = history_test::StoredRecord(frame);
    for (const auto &attempt : record.find_object_member("attempts")->as_array())
      operations.push_back(
          static_cast<std::uint64_t>(attempt.find_object_member("assessment")->find_object_member("operation_id")->as_number()));
  }
  EXPECT_EQ(operations, (std::vector<std::uint64_t>{11U, 12U}));
}

}  // namespace
}  // namespace manyforge::program_engine::test
