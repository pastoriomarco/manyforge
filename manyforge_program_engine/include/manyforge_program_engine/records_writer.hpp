#pragma once

// The engine's records writer (OD-419; contract §1 "Records writer
// (ordinary)", P4, O13, O24; OD-411 R18): one ordinary thread carries both
// the History records (node-attempt batches with the run events, and
// forensic captures) to the Manager on the records socket P4, and the
// engine's log lines to stderr, through one bounded hand-off with counted
// drops. The event loop never writes a socket stream for records or stderr
// itself (core rules: no blocking I/O on time-critical paths; logs capped).
//
// Runner map: manyforge_program_runner/diagnostics.py
// `ProgramNodeAttemptPublisher` (one queue for attempts and run events,
// capacity 512, batches of 64, `lost_since_last_batch`, the
// unavailable/recovered notices), and the runner's own log lines, which it
// wrote directly. Their capacities keep today's values (OD-415 NM-4); log
// lines keep S2.1's 256. The standalone records (the Program Reset outcome,
// and OD-455's node counts and flight recorders) have their own queue of 16;
// the runner's forensic captures (`program_diagnostic`) are gone (OD-455).
//
// Rules: Submit and Line take one mutex for one bounded append and return;
// they never wait and never do I/O. The writer takes what is queued under
// that mutex, releases it, and only then encodes and sends; it is the one
// thread that may wait (for P4's socket room, in RecordsChannel). No timer:
// the writer waits on its condition only. At shutdown the channel's waits end
// first; queued log lines are written and queued records are sent as far as
// the socket has room, the rest counted lost and named in one last log line
// (delivery never waits in the engine's shutdown).
//
// F2 (OD-496): the hand-off carries typed facts, never a name/value tree.
// The batch entries (attempts, run events) wait in a ring of
// `attempt_capacity` slots made at construction: a submit copies or moves
// the facts into a slot (its texts' buffers kept, an identity reserved at
// its 256-byte bound), so the loop allocates nothing for a batch entry; the
// writer swaps a batch's slots with its own and encodes them
// (HistoryEncoder, the generated P4 encoder). A standalone record arrives
// encoded (its frame) in a ring of `record_capacity` texts.

#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/history_records.hpp"
#include "manyforge_program_engine/types.hpp"

#include <manyforge_core/process_diagnostics.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace manyforge::program_engine {

/// The batch of finished node attempts and run events (contract §7: v2 → v3
/// on P4, read by the Manager's historian, S1.10; v4 adds the outcome
/// `not_started`, OD-440): its `schema_version`, which names its P4 record
/// arm (p4.fbs P4Record).
inline constexpr std::string_view kNodeAttemptBatchSchema =
    "manyforge.program_node_attempt_batch.v5";
/// P4's message bound (p4.fbs P4Frame request_bytes, O24).
inline constexpr std::size_t kMaximumRecordFrameBytes = link::catalog::kP4FrameRequestBytes;

/// The engine's P4 Hello (OD-470 (j)): `P4Frame{hello}`, role
/// program_runner, P4's schema version; the first message of every
/// subscription (the records socket sends it, program_link.hpp).
[[nodiscard]] std::string EncodeP4Hello(std::string_view application_start_id);

/// S2.5: P4's sending side (the records socket, its one subscriber, the
/// continuation packets). Each frame is one `P4Frame{record}` message
/// (p4.fbs). Called on the records writer's thread only; it may
/// wait for socket room, and returns false when the frame was not delivered
/// (no subscriber, the peer gone). It must return when its peer is gone.
class RecordsChannel {
 public:
  virtual ~RecordsChannel() = default;
  [[nodiscard]] virtual bool Send(std::string_view frame) = 0;
  /// Ends a waiting Send; later ones take only the room there is. Called
  /// once, by the thread that ends the writer.
  virtual void EndWaits() noexcept {}
};

/// Where a log line is written: core::LogLine (stderr) in production.
using LogLineWriter =
    std::function<void(core::LogSeverity severity, std::string_view text,
                       std::string_view code)>;

struct RecordsLimits {
  std::size_t attempt_capacity{512U};
  std::size_t attempt_batch{64U};
  /// Standalone P4 records (the Program Reset outcome, the node counts and
  /// the flight recorders, OD-455), sent one per frame.
  std::size_t record_capacity{16U};
  std::size_t log_line_capacity{256U};
  std::size_t frame_bytes{kMaximumRecordFrameBytes};
};

/// diagnostics.py `health()` of one delivery.
struct DeliveryHealth {
  bool delivery_failed{false};
  std::uint64_t lost_count{0U};
  std::size_t enqueued_count{0U};
  std::uint64_t sent_count{0U};
  std::size_t capacity{0U};
  bool closed{false};
};

class RecordsWriter final : public LogSink, public RecordSubmitter {
 public:
  /// `channel` may be null until P4 exists (S2.5): records are then lost and
  /// counted, as a failed delivery is.
  RecordsWriter(std::string application_start_id, RecordsChannel *channel,
                LogLineWriter lines, UtcClock utc, RecordsLimits limits = {});
  /// Ends the channel's waits, then the writer once its queues are empty.
  ~RecordsWriter() override;
  RecordsWriter(const RecordsWriter &) = delete;
  RecordsWriter &operator=(const RecordsWriter &) = delete;

  /// A log line; beyond the bound it is dropped and counted, and the count
  /// is written with the next line that fits.
  void Line(core::LogSeverity severity, std::string_view code,
            std::string text) noexcept override;
  /// One finished node attempt (its facts, checked by HistoryRecorder).
  bool SubmitAttempt(const AttemptRecordFacts &attempt) noexcept override;
  /// One run event (started, finished, audit), stamped by its producer.
  void SubmitRunEvent(RunEventFacts &&event) noexcept override;
  /// One late trigger answer (D35), a batch entry like an attempt.
  void SubmitTriggerAnswer(const TriggerAnswerFacts &answer) noexcept override;
  /// One standalone record's frame (a Program Reset outcome, node counts, a
  /// flight recorder): bounded, a full or closed queue drops it and counts it
  /// (OD-215).
  void SubmitRecord(std::span<const std::uint8_t> frame) noexcept override;
  /// Records never made, reported with the lost ones.
  void CountLost(std::uint64_t count) noexcept override;

  [[nodiscard]] DeliveryHealth AttemptHealth() const;
  [[nodiscard]] DeliveryHealth RecordHealth() const;
  [[nodiscard]] std::uint64_t dropped_log_lines() const;

 private:
  /// One batch entry: an attempt, a run event or a late trigger answer.
  struct Entry {
    enum class Kind : std::uint8_t { kAttempt, kEvent, kTriggerAnswer } kind{Kind::kAttempt};
    AttemptRecordFacts attempt_facts;
    RunEventFacts event_facts;
    TriggerAnswerFacts answer_facts;
  };
  struct LogEntry {
    core::LogSeverity severity{core::LogSeverity::kWarning};
    std::string code;
    std::string text;
  };
  struct Loss {
    std::uint64_t count{0U};
    std::int64_t first_utc{0};
    std::int64_t last_utc{0};
  };
  struct Delivery {
    std::uint64_t lost{0U};
    std::uint64_t sent{0U};
    bool failed{false};
    bool notice_pending{false};
  };

  void Write(std::stop_token stop);
  /// The next free slot, or null when the queue is closed or full (the
  /// entry is then lost and counted). Under `mutex_`.
  [[nodiscard]] Entry *FreeSlotLocked();
  /// Counts the loss for its delivery's health and for the next report.
  void LoseLocked(Delivery &delivery, std::uint64_t count);
  /// Sends the unreported losses in a batch without entries, when a record
  /// just went through and no batch carried them.
  void ReportLosses();
  /// The writer's end: the losses History never got go to the log.
  void WriteUnreportedLosses();
  void Unreport(const Loss &loss);
  /// Sends the first `count` entries of `batch_`.
  void Deliver(std::size_t count);
  /// Sends batch_[first, first + count) (halved while it does not fit one
  /// frame, OD-505 (71)); the number delivered. `loss` goes with the first
  /// frame sent and is reset then.
  std::size_t DeliverEntries(std::size_t first, std::size_t count, std::optional<HistoryEncoder::Loss> &loss);
  void DeliverRecord();
  void WriteLines(std::deque<LogEntry> lines, std::uint64_t dropped);
  [[nodiscard]] bool Send(std::span<const std::uint8_t> frame);

  const std::string application_start_id_;
  RecordsChannel *const channel_;
  const LogLineWriter lines_;
  const UtcClock utc_;
  const RecordsLimits limits_;

  mutable std::mutex mutex_;
  std::condition_variable_any ready_;
  /// The batch entries' ring (attempt_capacity slots): `entries_count_`
  /// queued from `entries_head_`.
  std::vector<Entry> entries_;
  std::size_t entries_head_{0U};
  std::size_t entries_count_{0U};
  /// The standalone frames' ring (record_capacity slots).
  std::vector<std::string> records_;
  std::size_t records_head_{0U};
  std::size_t records_count_{0U};
  std::deque<LogEntry> log_lines_;
  std::uint64_t dropped_lines_{0U};
  std::uint64_t dropped_lines_total_{0U};
  Delivery attempts_;
  Delivery records_delivery_;
  std::optional<Loss> unreported_;
  /// CountLost asked for a report (no entry may come to carry it).
  bool report_losses_{false};
  bool closed_{false};
  // The writer thread's own (cold path, OD-470 (p): History is written
  // behind, never on the reaction path).
  /// The batch being sent (attempt_batch slots, swapped with the ring's).
  std::vector<Entry> batch_;
  std::vector<const AttemptRecordFacts *> batch_attempts_;
  std::vector<const RunEventFacts *> batch_events_;
  std::vector<const TriggerAnswerFacts *> batch_answers_;
  /// The standalone frame being sent (swapped with the ring's).
  std::string standalone_;
  /// The P4 frames' one encoder, reused.
  HistoryEncoder encoder_;
  std::jthread writer_;
};

}  // namespace manyforge::program_engine
