// OD-455: the Composer's `history-event` snapshot fixtures
// (manyforge_composer/frontend/src/testFixtures/backendSnapshots), written by
// the real producers: the engine's History recorder makes a run's
// instant-node counts and its flight recorder (a fake clock, fixed inputs),
// and Headless's P4 reader makes each record into its History event, as the
// Manager's historian does. One line per fixture on stdout:
// `<fixture name>\t<History event (historian_event.v3)>`;
// manyforge_composer/tests/backend_snapshot_fixtures.py writes and checks the
// files from it.

#include <manyforge_headless/history_records.hpp>
#include <manyforge_program_engine/history_records.hpp>

#include "p4_record_frame.hpp"

#include <cstdint>
#include <iostream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

namespace engine = manyforge::program_engine;
using manyforge::content_identity::CanonicalValue;

constexpr std::int64_t kSecond = 1'000'000'000;
constexpr std::int64_t kUtcAtZero = 1'795'000'000'000'000'000;  // 2026-11-18T11:06:40Z
const std::string kStart = "3f9a0000000000a1";

class Clock final : public engine::MonotonicClock {
 public:
  [[nodiscard]] engine::Nanoseconds Now() const noexcept override { return now; }
  engine::Nanoseconds now{100 * kSecond};
};

// The engine hands each standalone record over as its encoded P4 frame.
class Records final : public engine::RecordSubmitter {
 public:
  bool SubmitAttempt(const engine::AttemptRecordFacts &) noexcept override { return true; }
  void SubmitRunEvent(engine::RunEventFacts &&) noexcept override {}
  void CountLost(std::uint64_t) noexcept override {}
  void SubmitTriggerAnswer(const engine::TriggerAnswerFacts &) noexcept override {}
  void SubmitRecord(std::span<const std::uint8_t> frame) noexcept override {
    records.emplace_back(frame.begin(), frame.end());
  }
  std::vector<std::vector<std::uint8_t>> records;
};

class Log final : public engine::LogSink {
 public:
  void Line(manyforge::core::LogSeverity, std::string_view, std::string text) noexcept override {
    lines.push_back(std::move(text));
  }
  std::vector<std::string> lines;
};

void Attempt(engine::HistoryRecorder &history, Clock &clock, const std::string &node,
             const std::string &kind, const std::uint64_t attempt,
             const manyforge::link::P4AttemptOutcome outcome, const bool instant,
             std::optional<engine::TypedError> error = std::nullopt) {
  const engine::NodeAttempt identity{7U, node, attempt};
  history.AttemptStarted(identity);
  clock.now += kSecond / 10;
  engine::AttemptRecordFacts facts;
  facts.attempt = identity;
  facts.node_id = kind;
  facts.outcome = outcome;
  facts.error = std::move(error);
  history.AttemptFinished(std::move(facts), instant);
}

void Emit(const std::string_view name, const std::vector<std::uint8_t> &frame) {
  const auto events = manyforge::headless::ProgramRecordEvents(
      manyforge::headless::test::P4RecordOf(frame), kStart, 0, 1794996900000000000LL,
      [](const std::string &code, const std::string &message) {
        throw std::logic_error("the record was refused: " + code + ": " + message);
      });
  if (events.size() != 1U)
    throw std::logic_error("one record makes one History event");
  std::cout << name << '\t'
            << manyforge::content_identity::canonical_json(
                   manyforge::headless::HistorianEventValue(events.front()))
            << '\n';
}

}  // namespace

int main() {
  // This single-process fixture owns one deterministic writer epoch before any error is made.
  auto *source = &manyforge::program_engine::EngineErrorReferences();
  std::destroy_at(source);
  std::construct_at(source, 7U);
  Clock clock;
  Records records;
  Log log;
  engine::HistoryRecorder history(records, clock, [&clock] { return kUtcAtZero + clock.now; }, log, kStart);
  history.OpenRun(7U, {{"check_ready", "logic.check_condition"}, {"count_up", "logic.set_value"}});
  // A paced loop of instant nodes (OD-673: each node's first attempt is its
  // row, the identical repeats are counted), a failed check repeated
  // identically (its first a row, the second counted), then a motion that is
  // stopped.
  std::uint64_t attempt = 0U;
  using manyforge::link::P4AttemptOutcome;
  for (int i = 0; i < 3; ++i) {
    Attempt(history, clock, "count_up", "logic.set_value", ++attempt, P4AttemptOutcome::succeeded, true);
    Attempt(history, clock, "check_ready", "logic.check_condition", ++attempt, P4AttemptOutcome::succeeded,
            true);
  }
  for (int i = 0; i < 2; ++i)
    Attempt(history, clock, "check_ready", "logic.check_condition", ++attempt, P4AttemptOutcome::failed, true,
            engine::TypedError::Make("program_node_failed", manyforge::core::ErrorReason::condition_false));
  clock.now += 5 * kSecond;
  history.FlushDueCounts();  // the count period ended: one count row
  Attempt(history, clock, "count_up", "logic.set_value", ++attempt, P4AttemptOutcome::succeeded, true);
  Attempt(history, clock, "move_pick", "motion.move_to_pose", ++attempt, P4AttemptOutcome::interrupted, false,
          engine::TypedError::Make("program_node_interrupted"));
  history.SaveFlightRecorder(7U, engine::FlightRecorderTrigger{"stop", std::nullopt, std::nullopt, 12U,
                                                               std::nullopt});
  if (!log.lines.empty() || records.records.size() != 3U)
    throw std::logic_error("the recorder refused a record or wrote another number of them");
  // The period's count row, then (at the save) the counts of that instant
  // and the flight recorder.
  Emit("history-event.program-node-counts.json", records.records[0]);
  Emit("history-event.program-flight-recorder.json", records.records[2]);
  return 0;
}
