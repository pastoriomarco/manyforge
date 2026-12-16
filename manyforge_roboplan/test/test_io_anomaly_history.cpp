// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0

// The History records of the I/O anomalies: one record per anomaly and output
// per 1 s window with a count, never one record per anomaly (no log floods).

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <manyforge_core/time/fake_clock.hpp>
#include <manyforge_core/time/manual_scheduler.hpp>
#include <manyforge_roboplan/io_anomaly_history.hpp>

namespace manyforge::roboplan_backend {
namespace {

constexpr std::int64_t kMs = 1'000'000;

struct Fixture final {
  Fixture()
      : merger("plc_io",
               {{"I0", core::IoSignalDirection::kInput, 0},
                {"Q1", core::IoSignalDirection::kOutput, 1},
                {"Q2", core::IoSignalDirection::kOutput, 2}},
               [this](const IoAnomalyRecord &record) { records.push_back(record); }) {}

  static IoAnomalyEvent Overwritten(const std::size_t signal, const std::int64_t at_ms,
                                    const bool written = true) {
    IoAnomalyEvent event;
    event.anomaly = IoAnomaly::kOutputOverwritten;
    event.signal = signal;
    event.written = written;
    event.at_ns = at_ms * kMs;
    return event;
  }

  IoAnomalyHistoryMerger merger;
  std::vector<IoAnomalyRecord> records;
};

TEST(IoAnomalyHistory, RepeatsWithinOneSecondMergeIntoOneRecordWithACount) {
  Fixture fixture;
  const IoAnomalyEvent events[] = {Fixture::Overwritten(1, 0), Fixture::Overwritten(1, 400, false),
                                   Fixture::Overwritten(1, 999)};
  fixture.merger.Add(events);
  // Nothing is written while the window is open.
  EXPECT_TRUE(fixture.records.empty());
  ASSERT_TRUE(fixture.merger.NextDue().has_value());
  EXPECT_EQ(*fixture.merger.NextDue(), 1000 * kMs);
  // The window ends: one record for the three.
  fixture.merger.Flush(1000 * kMs);
  ASSERT_EQ(fixture.records.size(), 1U);
  const auto &record = fixture.records[0];
  EXPECT_EQ(record.device, "plc_io");
  EXPECT_EQ(record.anomaly, IoAnomaly::kOutputOverwritten);
  EXPECT_EQ(record.signal, std::optional<std::string_view>("Q1"));
  EXPECT_EQ(record.count, 3U);
  // The first anomaly's values; the span of the merged ones.
  EXPECT_EQ(record.written, std::optional<bool>(true));
  EXPECT_EQ(record.first_at_ns, 0);
  EXPECT_EQ(record.last_at_ns, 999 * kMs);
  EXPECT_FALSE(fixture.merger.NextDue().has_value());
}

TEST(IoAnomalyHistory, AddNeverEmitsAndARepeatAfterTheWindowStillCountsUntilTheFlush) {
  Fixture fixture;
  const IoAnomalyEvent first[] = {Fixture::Overwritten(1, 0), Fixture::Overwritten(1, 10)};
  fixture.merger.Add(first);
  const IoAnomalyEvent later[] = {Fixture::Overwritten(1, 1500)};
  fixture.merger.Add(later);
  // Nothing was emitted on the caller's lane, and the count stays exact.
  EXPECT_TRUE(fixture.records.empty());
  fixture.merger.Flush(2500 * kMs);
  ASSERT_EQ(fixture.records.size(), 1U);
  EXPECT_EQ(fixture.records[0].count, 3U);
  EXPECT_EQ(fixture.records[0].first_at_ns, 0);
  EXPECT_EQ(fixture.records[0].last_at_ns, 1500 * kMs);
  // The next repeat opens the next record.
  const IoAnomalyEvent next[] = {Fixture::Overwritten(1, 3000)};
  fixture.merger.Add(next);
  fixture.merger.Flush(4000 * kMs);
  ASSERT_EQ(fixture.records.size(), 2U);
  EXPECT_EQ(fixture.records[1].first_at_ns, 3000 * kMs);
}

TEST(IoAnomalyHistory, OtherOutputsAndOtherAnomaliesAreOtherRecords) {
  Fixture fixture;
  IoAnomalyEvent outside;
  outside.anomaly = IoAnomaly::kOutputExternallySet;
  outside.signal = 1U;
  outside.written = true;
  outside.read_back = false;
  outside.at_ns = 5 * kMs;
  const IoAnomalyEvent events[] = {Fixture::Overwritten(1, 0), Fixture::Overwritten(2, 1), outside};
  fixture.merger.Add(events);
  fixture.merger.Flush(1000 * kMs);
  ASSERT_EQ(fixture.records.size(), 1U);
  EXPECT_EQ(fixture.records[0].signal, std::optional<std::string_view>("Q1"));
  EXPECT_EQ(fixture.records[0].anomaly, IoAnomaly::kOutputOverwritten);
  fixture.merger.Flush(1001 * kMs);
  ASSERT_EQ(fixture.records.size(), 2U);
  EXPECT_EQ(fixture.records[1].signal, std::optional<std::string_view>("Q2"));
  EXPECT_EQ(fixture.records[1].anomaly, IoAnomaly::kOutputOverwritten);
  fixture.merger.Flush(1005 * kMs);
  ASSERT_EQ(fixture.records.size(), 3U);
  EXPECT_EQ(fixture.records[2].signal, std::optional<std::string_view>("Q1"));
  EXPECT_EQ(fixture.records[2].anomaly, IoAnomaly::kOutputExternallySet);
  for (const auto &record : fixture.records) EXPECT_EQ(record.count, 1U);
}

TEST(IoAnomalyHistory, ARejectionHasNoOutputAndKeepsTheLatestSequenceNumbers) {
  Fixture fixture;
  IoAnomalyEvent rejection;
  rejection.anomaly = IoAnomaly::kWrongIoSeqNumber;
  rejection.count = 2U;
  rejection.seq_expected = 7U;
  rejection.seq_received = 9U;
  rejection.at_ns = 0;
  auto second = rejection;
  second.count = 1U;
  second.seq_expected = 8U;
  second.seq_received = 11U;
  second.at_ns = 50 * kMs;
  const IoAnomalyEvent events[] = {rejection, second};
  fixture.merger.Add(events);
  fixture.merger.Flush(1000 * kMs);
  ASSERT_EQ(fixture.records.size(), 1U);
  const auto &record = fixture.records[0];
  EXPECT_FALSE(record.signal.has_value());
  EXPECT_EQ(record.count, 3U);
  // The first rejection whole: a repeat adds to the count, never replaces its numbers.
  EXPECT_EQ(record.seq_expected, 7U);
  EXPECT_EQ(record.seq_received, 9U);
  EXPECT_EQ(record.last_at_ns, 50 * kMs);
}

TEST(IoAnomalyHistory, TheRecordIsOneTypedErrorWithTheDetailsAndTheAlarmFlagFollowsAnyEvent) {
  Fixture fixture;
  IoAnomalyEvent outside;
  outside.anomaly = IoAnomaly::kOutputExternallySet;
  outside.signal = 2U;
  outside.written = true;
  outside.read_back = false;
  outside.at_ns = 7 * kMs;
  auto alarmed = outside;
  alarmed.reaction = IoAnomalyReaction::kAlarm;
  alarmed.at_ns = 9 * kMs;
  const IoAnomalyEvent events[] = {outside, alarmed};
  fixture.merger.Add(events);
  fixture.merger.Flush(1000 * kMs);
  EXPECT_TRUE(fixture.records.empty());
  fixture.merger.Flush(1007 * kMs);
  ASSERT_EQ(fixture.records.size(), 1U);
  EXPECT_TRUE(fixture.records[0].alarm);
  const auto error = IoAnomalyError(fixture.records[0]);
  EXPECT_EQ(error.code, "io_output_externally_set");
  const auto *details = error.details.Asio_signal();
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(details->signal_component_id, "plc_io");
  EXPECT_EQ(details->signal_name, "Q2");
  EXPECT_EQ(details->count, 2);
  EXPECT_EQ(details->written, std::optional<bool>(true));
  EXPECT_EQ(details->read_back, std::optional<bool>(false));
  EXPECT_EQ(details->first_at_ns, 7 * kMs);
  EXPECT_EQ(details->last_at_ns, 9 * kMs);
  EXPECT_FALSE(details->seq_expected.has_value());
}

TEST(IoAnomalyHistory, ARejectionIsTheWrongIoSeqNumberCodeWithTheNumbers) {
  Fixture fixture;
  IoAnomalyEvent rejection;
  rejection.anomaly = IoAnomaly::kWrongIoSeqNumber;
  rejection.seq_expected = 7U;
  rejection.seq_received = 9U;
  const IoAnomalyEvent events[] = {rejection};
  fixture.merger.Add(events);
  fixture.merger.Flush(1000 * kMs);
  ASSERT_EQ(fixture.records.size(), 1U);
  const auto error = IoAnomalyError(fixture.records[0]);
  EXPECT_EQ(error.code, "wrong_io_seq_number");
  const auto *details = error.details.Asio_signal();
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(details->seq_expected, 7);
  EXPECT_EQ(details->seq_received, 9);
  EXPECT_TRUE(details->signal_name.empty());
}

// The flush is one background task armed when a window opens: Add emits
// nothing and schedules once; the flush writes and re-arms only while a
// window is still open.
TEST(IoAnomalyReporter, ArmsOneBackgroundFlushPerWindowAndRearmsOnlyWhileOneIsOpen) {
  core::FakeClock clock;
  auto scheduler = std::make_shared<core::ManualScheduler>();
  std::vector<std::uint64_t> counts;
  const auto owner = std::make_shared<int>(0);
  IoAnomalyReporter reporter(
      "plc_io",
      std::vector<IoBankSignal>{{"I0", core::IoSignalDirection::kInput, 0},
                                {"Q1", core::IoSignalDirection::kOutput, 1}},
      [&](const IoAnomalyRecord &record) { counts.push_back(record.count); }, scheduler, clock);
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::Background), 0U);
  const IoAnomalyEvent first[] = {Fixture::Overwritten(1, 0)};
  reporter.Add(first, owner);
  const IoAnomalyEvent second[] = {Fixture::Overwritten(1, 100)};
  reporter.Add(second, owner);
  // One flush for the window, on the background lane; nothing emitted yet.
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::Background), 1U);
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::ControllerCommand), 0U);
  EXPECT_TRUE(counts.empty());
  clock.set(1000 * kMs);
  scheduler->advance_to(1000 * kMs);
  ASSERT_EQ(counts.size(), 1U);
  EXPECT_EQ(counts[0], 2U);
  // No window is open: nothing is armed.
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::Background), 0U);
  // The next anomaly arms the next flush.
  const IoAnomalyEvent third[] = {Fixture::Overwritten(1, 1500)};
  reporter.Add(third, owner);
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::Background), 1U);
}

TEST(IoAnomalyReporter, FlushAllEmitsTheOpenRecordsWhateverTheirWindow) {
  core::FakeClock clock;
  auto scheduler = std::make_shared<core::ManualScheduler>();
  std::size_t emitted = 0U;
  const auto owner = std::make_shared<int>(0);
  IoAnomalyReporter reporter(
      "plc_io", std::vector<IoBankSignal>{{"Q1", core::IoSignalDirection::kOutput, 1}},
      [&](const IoAnomalyRecord &) { ++emitted; }, scheduler, clock);
  const IoAnomalyEvent event[] = {Fixture::Overwritten(0, 0)};
  reporter.Add(event, owner);
  EXPECT_EQ(emitted, 0U);
  reporter.FlushAll();
  EXPECT_EQ(emitted, 1U);
}

TEST(IoAnomalyReporter, AFlushAfterTheOwnerWentDoesNothing) {
  core::FakeClock clock;
  auto scheduler = std::make_shared<core::ManualScheduler>();
  std::size_t emitted = 0U;
  auto owner = std::make_shared<int>(0);
  IoAnomalyReporter reporter(
      "plc_io", std::vector<IoBankSignal>{{"Q1", core::IoSignalDirection::kOutput, 1}},
      [&](const IoAnomalyRecord &) { ++emitted; }, scheduler, clock);
  const IoAnomalyEvent event[] = {Fixture::Overwritten(0, 0)};
  reporter.Add(event, owner);
  owner.reset();
  clock.set(1000 * kMs);
  scheduler->advance_to(1000 * kMs);
  EXPECT_EQ(emitted, 0U);
}

}  // namespace
}  // namespace manyforge::roboplan_backend
