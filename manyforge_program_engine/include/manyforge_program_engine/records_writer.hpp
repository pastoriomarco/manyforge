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
// unavailable/recovered notices) and `ProgramDiagnosticPublisher` (capacity
// 16, a failed or intervention capture displaces a succeeded or held one,
// `delivery_loss_count`), and the runner's own log lines, which it wrote
// directly. Their capacities keep today's values (OD-415 NM-4); log lines
// keep S2.1's 256.
//
// Rules: Submit and Line take one mutex for one bounded append and return;
// they never wait and never do I/O. The writer takes what is queued under
// that mutex, releases it, and only then encodes and sends; it is the one
// thread that may wait (for P4's socket room, in RecordsChannel). No timer:
// the writer waits on its condition only. At shutdown queued log lines are
// written and queued records are counted lost (delivery never extends the
// engine's shutdown, diagnostics.py `close`).

#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/types.hpp"

#include <manyforge_core/process_diagnostics.hpp>

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace manyforge::program_engine {

/// The P4 frame (contract §7, new): each frame carries one record in its
/// own format.
inline constexpr std::string_view kRecordsStreamSchema =
    "manyforge.program_records_stream.v1";
/// One Program Reset's outcome on P4 (S2.5: the runner's
/// `POST /api/execution/history/program-reset-outcomes` body, models.py
/// ProgramResetOutcomeRequest, with this schema).
inline constexpr std::string_view kProgramResetOutcomeSchema =
    "manyforge.program_reset_outcome.v1";
/// The batch of finished node attempts and run events (contract §7: v2 → v3
/// on P4, read by the Manager's historian, S1.10; v4 adds the outcome
/// `not_started`, OD-440).
inline constexpr std::string_view kNodeAttemptBatchSchema =
    "manyforge.program_node_attempt_batch.v4";
/// P4 uses P2's bound with the same continuation packets (O24).
inline constexpr std::size_t kMaximumRecordFrameBytes = 16U * 1024U * 1024U;

/// S2.5: P4's sending side (the records socket, its one subscriber, the
/// continuation packets). Called on the records writer's thread only; it may
/// wait for socket room, and returns false when the frame was not delivered
/// (no subscriber, the peer gone). It must return when its peer is gone.
class RecordsChannel {
 public:
  virtual ~RecordsChannel() = default;
  [[nodiscard]] virtual bool Send(std::string_view frame) = 0;
};

/// Where a log line is written: core::LogLine (stderr) in production.
using LogLineWriter =
    std::function<void(core::LogSeverity severity, std::string_view text,
                       std::string_view code)>;
/// UTC nanoseconds, for the loss times a batch carries.
using UtcClock = std::function<std::int64_t()>;

struct RecordsLimits {
  std::size_t attempt_capacity{512U};
  std::size_t attempt_batch{64U};
  std::size_t diagnostic_capacity{16U};
  /// Standalone P4 records (the Program Reset outcome), sent one per frame.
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

/// Where History records are handed (the RecordsWriter in production; a
/// fake in tests). Every call returns at once (memory only).
class RecordSubmitter {
 public:
  virtual ~RecordSubmitter() = default;
  virtual void SubmitAttempt(CanonicalValue attempt) noexcept = 0;
  virtual void SubmitRunEvent(CanonicalValue event) noexcept = 0;
  /// A standalone record (its own `schema_version`) in its own P4 frame.
  virtual void SubmitRecord(CanonicalValue record) noexcept = 0;
};

class RecordsWriter final : public LogSink, public RecordSubmitter {
 public:
  /// `channel` may be null until P4 exists (S2.5): records are then lost and
  /// counted, as a failed delivery is.
  RecordsWriter(std::string application_start_id, RecordsChannel *channel,
                LogLineWriter lines, UtcClock utc, RecordsLimits limits = {});
  ~RecordsWriter() override;
  RecordsWriter(const RecordsWriter &) = delete;
  RecordsWriter &operator=(const RecordsWriter &) = delete;

  /// A log line; beyond the bound it is dropped and counted, and the count
  /// is written with the next line that fits.
  void Line(core::LogSeverity severity, std::string_view code,
            std::string text) noexcept override;
  /// One finished node attempt (its record in the batch format's attempt
  /// shape, S2.3/S2.5).
  void SubmitAttempt(CanonicalValue attempt) noexcept override;
  /// One run event (started, finished, audit), stamped by its producer.
  void SubmitRunEvent(CanonicalValue event) noexcept override;
  /// One standalone record (the Program Reset outcome): bounded, a full or
  /// closed queue drops it and counts it (OD-215).
  void SubmitRecord(CanonicalValue record) noexcept override;
  /// One forensic capture; its `state` decides the important tier.
  void SubmitDiagnostic(CanonicalValue capture) noexcept;

  [[nodiscard]] DeliveryHealth AttemptHealth() const;
  [[nodiscard]] DeliveryHealth DiagnosticHealth() const;
  [[nodiscard]] DeliveryHealth RecordHealth() const;
  [[nodiscard]] std::uint64_t dropped_log_lines() const;

 private:
  struct Entry {
    bool attempt{true};
    CanonicalValue value;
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
  void Submit(Entry entry) noexcept;
  void LoseLocked(Delivery &delivery, std::uint64_t count, bool batch);
  void Unreport(const Loss &loss);
  void Deliver(std::deque<Entry> entries);
  void DeliverDiagnostic(CanonicalValue capture, std::uint64_t lost);
  void DeliverRecord(CanonicalValue record);
  void WriteLines(std::deque<LogEntry> lines, std::uint64_t dropped);
  [[nodiscard]] bool SendRecord(const CanonicalValue &record);
  [[nodiscard]] std::string Wall(std::int64_t utc_ns) const;

  const std::string application_start_id_;
  RecordsChannel *const channel_;
  const LogLineWriter lines_;
  const UtcClock utc_;
  const RecordsLimits limits_;

  mutable std::mutex mutex_;
  std::condition_variable_any ready_;
  std::deque<Entry> entries_;
  std::deque<CanonicalValue> diagnostics_;
  std::deque<CanonicalValue> records_;
  std::deque<LogEntry> log_lines_;
  std::uint64_t dropped_lines_{0U};
  std::uint64_t dropped_lines_total_{0U};
  Delivery attempts_;
  Delivery diagnostics_delivery_;
  Delivery records_delivery_;
  std::optional<Loss> unreported_;
  bool closed_{false};
  std::jthread writer_;
};

}  // namespace manyforge::program_engine
