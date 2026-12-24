#pragma once

// What History keeps of the engine's records, for tests: each submission is
// encoded as P4 carries it (HistoryEncoder, the generated encoder) and read
// back through the Manager's canonical writer (schema_json::ToCanonicalValue,
// as ProgramRecordEvents stores it). The stored forms are the oracle (F2,
// OD-496: the records are built typed; the stored bytes stay today's).

#include "manyforge_program_engine/history_records.hpp"
#include "manyforge_program_engine/records_writer.hpp"

#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/p4_generated.h>
#include <manyforge_link_schema/schema_json.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace manyforge::program_engine::history_test {

/// A message's verified P4 frame (the root's generated options), else null.
inline const link::P4Frame *VerifiedP4(const std::string_view message) {
  const auto *data = reinterpret_cast<const std::uint8_t *>(message.data());
  flatbuffers::Verifier::Options options;
  options.max_depth = link::catalog::kP4FrameVerifierMaxDepth;
  options.max_tables = link::catalog::kP4FrameVerifierMaxTables;
  flatbuffers::Verifier verifier(data, message.size(), options);
  return link::VerifyP4FrameBuffer(verifier) ? link::GetP4Frame(data) : nullptr;
}

/// The record a P4 message carries, as the Manager stores it (null when the
/// message is not a verified record frame).
inline CanonicalValue StoredRecord(const std::string_view message) {
  const link::P4Frame *frame = VerifiedP4(message);
  EXPECT_NE(frame, nullptr);
  if (frame == nullptr)
    return CanonicalValue();
  const link::P4RecordFrame *record = frame->message_as_record();
  EXPECT_NE(record, nullptr);
  if (record == nullptr)
    return CanonicalValue();
  static const int kRecordFrame = link::schema_json::TableIndex("P4RecordFrame");
  const CanonicalValue written =
      link::schema_json::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(record), kRecordFrame);
  return *written.find_object_member("record");
}
inline CanonicalValue StoredRecord(const std::span<const std::uint8_t> frame) {
  return StoredRecord(std::string_view(reinterpret_cast<const char *>(frame.data()), frame.size()));
}

/// One attempt's batch entry as History stores it.
inline CanonicalValue StoredAttempt(const AttemptRecordFacts &facts) {
  HistoryEncoder encoder;
  const AttemptRecordFacts *attempts[] = {&facts};
  const auto frame = encoder.Batch("0123456789abcdef", attempts, {}, std::nullopt);
  EXPECT_FALSE(frame.empty());
  if (frame.empty())
    return CanonicalValue();
  return StoredRecord(frame).find_object_member("attempts")->as_array().at(0);
}

/// One run event's batch entry as History stores it.
inline CanonicalValue StoredRunEvent(const RunEventFacts &facts) {
  HistoryEncoder encoder;
  const RunEventFacts *events[] = {&facts};
  const auto frame = encoder.Batch("0123456789abcdef", {}, events, std::nullopt);
  EXPECT_FALSE(frame.empty());
  if (frame.empty())
    return CanonicalValue();
  return StoredRecord(frame).find_object_member("run_events")->as_array().at(0);
}

/// One late trigger answer's batch entry as History stores it (D35).
inline CanonicalValue StoredTriggerAnswer(const TriggerAnswerFacts &facts) {
  HistoryEncoder encoder;
  const TriggerAnswerFacts *answers[] = {&facts};
  const auto frame = encoder.Batch("0123456789abcdef", {}, {}, std::nullopt, answers);
  EXPECT_FALSE(frame.empty());
  if (frame.empty())
    return CanonicalValue();
  return StoredRecord(frame).find_object_member("trigger_answers")->as_array().at(0);
}

/// What History receives (P4's records), in the stored forms.
class HistoryCapture final : public RecordSubmitter {
 public:
  bool SubmitAttempt(const AttemptRecordFacts &attempt) noexcept override {
    if (full)
      return false;  // lost at admission, as the writer's full queue
    attempts.push_back(StoredAttempt(attempt));
    return true;
  }
  void SubmitRunEvent(RunEventFacts &&event) noexcept override { events.push_back(StoredRunEvent(event)); }
  void SubmitTriggerAnswer(const TriggerAnswerFacts &answer) noexcept override {
    trigger_answers.push_back(StoredTriggerAnswer(answer));
  }
  void SubmitRecord(const std::span<const std::uint8_t> frame) noexcept override {
    CanonicalValue record = StoredRecord(frame);
    const CanonicalValue *schema = record.is_object() ? record.find_object_member("schema_version") : nullptr;
    if (schema != nullptr && *schema == CanonicalValue("manyforge.program_reset_outcome.v1"))
      resets.push_back(record);
    records.push_back(std::move(record));
  }
  void CountLost(const std::uint64_t count) noexcept override { losses.push_back(count); }
  /// The losses counted, one per CountLost.
  std::vector<std::uint64_t> losses;
  /// While set, every attempt is lost at admission.
  bool full{false};
  std::vector<CanonicalValue> attempts;
  std::vector<CanonicalValue> events;
  /// The late trigger answers (D35), in submission order.
  std::vector<CanonicalValue> trigger_answers;
  /// Every standalone record (OD-455: also node counts and flight recorders).
  std::vector<CanonicalValue> records;
  /// The Reset outcomes among them.
  std::vector<CanonicalValue> resets;
};

/// Waits (bounded) until the writer has counted `count` attempts sent. The
/// writer counts a batch only after its last Send has returned, so a frame in
/// the channel is not yet a counted one: a test reading the count right after
/// the frame arrives races the writer (OD-505 F4 test, seen under load).
[[nodiscard]] inline bool AwaitAttemptsSent(const RecordsWriter &writer, const std::uint64_t count) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (writer.AttemptHealth().sent_count < count) {
    if (std::chrono::steady_clock::now() >= deadline)
      return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

}  // namespace manyforge::program_engine::history_test
