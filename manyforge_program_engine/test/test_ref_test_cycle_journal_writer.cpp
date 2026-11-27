// S2.8: reference tests of manyforge_program_runner/tests/test_cycle_journal_writer.py
// ported on the engine's CycleJournal (S2.4). Expected results kept; the
// runner's thread and lock mechanics drop. No sleep: the stalled file is a
// latch the test releases.

#include "engine_test_support.hpp"

#include "manyforge_program_engine/cycle_journal.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <condition_variable>
#include <mutex>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

namespace codes = core::error_codes;

class CountingFile final : public JournalFile {
 public:
  bool Apply(const JournalCommit &commit) override {
    const std::lock_guard lock(mutex);
    commits.push_back(commit);
    return !fail;
  }
  bool MarkRecordsLost() override {
    const std::lock_guard lock(mutex);
    ++mark_attempts;
    return mark_attempts > failing_marks;
  }
  std::mutex mutex;
  std::vector<JournalCommit> commits;
  int mark_attempts{0};
  int failing_marks{0};
  bool fail{false};
};

/// A file whose first write blocks until the test releases it.
class StalledFile final : public JournalFile {
 public:
  bool Apply(const JournalCommit &commit) override {
    std::unique_lock lock(mutex);
    entered = true;
    changed.notify_all();
    changed.wait(lock, [this] { return released; });
    commits.push_back(commit);
    return true;
  }
  bool MarkRecordsLost() override {
    const std::lock_guard lock(mutex);
    ++marks;
    return true;
  }
  void WaitEntered() {
    std::unique_lock lock(mutex);
    changed.wait(lock, [this] { return entered; });
  }
  void Release() {
    {
      const std::lock_guard lock(mutex);
      released = true;
    }
    changed.notify_all();
  }
  std::mutex mutex;
  std::condition_variable changed;
  bool entered{false};
  bool released{false};
  int marks{0};
  std::vector<JournalCommit> commits;
};

[[nodiscard]] CycleRow Row(const std::string &state) {
  CycleRow row;
  row.state = state;
  return row;
}

[[nodiscard]] std::size_t LinesWith(const RecordingLog &log, const std::string_view code) {
  std::size_t count = 0U;
  for (const auto &[line_code, text] : log.lines)
    count += line_code == code;
  return count;
}

/// Stalls the writer on its first commit, then posts `extra` more changes
/// than the hand-off holds.
void OverfillWhileStalled(CycleJournal &journal, StalledFile &file, const std::size_t extra) {
  journal.SetCycle(Row("starting"));
  file.WaitEntered();
  for (std::size_t i = 0U; i < kMaximumQueuedJournalCommits + extra; ++i)
    journal.SetCycle(Row(i % 2U == 0U ? "running" : "starting"));
}

// KEEP-AS-REFERENCE test_a_full_writer_queue_drops_the_record_without_waiting:
// with the writer stalled, a change beyond the bound is dropped and counted;
// none waits for the disk.
TEST(CycleJournalWriterReference, AFullWriterQueueDropsTheRecordWithoutWaiting) {
  RecordingLog log;
  StalledFile file;
  CycleJournal journal(file, log);
  OverfillWhileStalled(journal, file, 10U);
  EXPECT_EQ(journal.dropped(), 10U);
  file.Release();
  journal.Close();
  EXPECT_EQ(file.commits.size(), 1U + kMaximumQueuedJournalCommits);
}

// KEEP-AS-REFERENCE test_a_full_queue_starts_one_loss_episode_until_the_queue_is_written_empty:
// many drops in one episode: one log line and one records_lost mark.
TEST(CycleJournalWriterReference, AFullQueueStartsOneLossEpisode) {
  RecordingLog log;
  StalledFile file;
  CycleJournal journal(file, log);
  OverfillWhileStalled(journal, file, 50U);
  file.Release();
  journal.Close();
  EXPECT_EQ(LinesWith(log, codes::kProgramCycleJournalUnavailable), 1U);
  EXPECT_EQ(file.marks, 1);
}

// KEEP-AS-REFERENCE test_a_start_without_loss_leaves_the_mark_clear_and_logs_nothing.
TEST(CycleJournalWriterReference, AStartWithoutLossLeavesTheMarkClearAndLogsNothing) {
  RecordingLog log;
  CountingFile file;
  CycleJournal journal(file, log);
  journal.SetCycle(Row("starting"));
  journal.SetCycle(Row("running"));
  journal.AddInflight(InflightPut{"k-1", "start_run", "{}", 1U});
  journal.Close();
  EXPECT_EQ(file.commits.size(), 3U);
  EXPECT_EQ(file.mark_attempts, 0);
  EXPECT_TRUE(log.lines.empty());
}

// KEEP-AS-REFERENCE test_a_failing_writer_leaves_every_journal_method_unchanged:
// the loop's side of the journal answers as before while every write fails.
TEST(CycleJournalWriterReference, AFailingWriterLeavesEveryJournalMethodUnchanged) {
  RecordingLog log;
  CountingFile file;
  file.fail = true;
  CycleJournal journal(file, log);
  journal.SetCycle(Row("running"));
  journal.SetRun(7U, 1U, "{}", false);
  journal.AddPersistentRequest("p-1", "set");
  EXPECT_EQ(journal.cycle().state, "running");
  EXPECT_EQ(journal.retained_runs(), 1U);
  EXPECT_TRUE(journal.HasPersistentRequest("p-1"));
  journal.Close();
  EXPECT_EQ(journal.dropped(), 0U);
  EXPECT_EQ(file.commits.size(), 3U);  // each was tried once
}

// KEEP-AS-REFERENCE test_failed_writes_start_one_episode_and_the_mark_is_retried_at_close:
// one log line for the episode; a mark that could not be written is tried
// again at close.
TEST(CycleJournalWriterReference, FailedWritesStartOneEpisodeAndTheMarkIsRetriedAtClose) {
  RecordingLog log;
  CountingFile file;
  file.fail = true;
  file.failing_marks = 1;
  CycleJournal journal(file, log);
  journal.SetCycle(Row("running"));
  journal.SetCycle(Row("starting"));
  journal.Close();
  EXPECT_EQ(LinesWith(log, codes::kProgramCycleJournalUnavailable), 1U);
  EXPECT_EQ(file.mark_attempts, 2);
}

}  // namespace
}  // namespace manyforge::program_engine::test
