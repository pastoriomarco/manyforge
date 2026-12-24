#include "manyforge_program_engine/records_writer.hpp"

#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/p4_encode.generated.hpp>

#include <algorithm>
#include <utility>
#include <vector>

namespace manyforge::program_engine {
namespace {

constexpr std::uint64_t kMaximumCount = 9007199254740991ULL;
/// An identity's bound (models.py MAX_IDENTITY_BYTES): a slot's node texts
/// are reserved at it, so copying an entry in keeps their buffers.
constexpr std::size_t kIdentityBytes = 256U;

template <class Entry>
[[nodiscard]] std::vector<Entry> Slots(const std::size_t count) {
  std::vector<Entry> slots(count);
  for (Entry &slot : slots) {
    slot.attempt_facts.attempt.node_instance_id.reserve(kIdentityBytes);
    slot.attempt_facts.node_id.reserve(kIdentityBytes);
    slot.answer_facts.attempt.node_instance_id.reserve(kIdentityBytes);
  }
  return slots;
}

[[nodiscard]] std::uint64_t Saturated(const std::uint64_t a, const std::uint64_t b) {
  return a > kMaximumCount - std::min(b, kMaximumCount) ? kMaximumCount : a + b;
}

}  // namespace

std::string EncodeP4Hello(const std::string_view application_start_id) {
  link::HelloIn hello;
  hello.role = link::Role::program_runner;
  hello.application_start_id = application_start_id;
  hello.schema_version = link::catalog::kP4FrameSchemaVersion;
  link::P4FrameIn root;
  root.message = {link::P4Message::hello, &hello};
  // Cold, once per engine start: P4 declares no smaller bound than its one.
  link::Encoder encoder(link::catalog::kP4FrameRequestBytes, link::catalog::kP4FrameRequestOffsets,
                        link::catalog::kP4FrameReservedUpFront);
  encoder.Begin();
  const auto bytes = encoder.Finish(link::Encode(encoder, root), link::P4FrameIdentifier());
  return std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

RecordsWriter::RecordsWriter(std::string application_start_id,
                             RecordsChannel *channel, LogLineWriter lines,
                             UtcClock utc, const RecordsLimits limits)
    : application_start_id_(std::move(application_start_id)),
      channel_(channel),
      lines_(std::move(lines)),
      utc_(std::move(utc)),
      limits_{.attempt_capacity = std::max<std::size_t>(limits.attempt_capacity, 1U),
              .attempt_batch = std::max<std::size_t>(limits.attempt_batch, 1U),
              .record_capacity = std::max<std::size_t>(limits.record_capacity, 1U),
              .log_line_capacity = std::max<std::size_t>(limits.log_line_capacity, 1U),
              .frame_bytes = limits.frame_bytes},
      // Capacities fixed here (C3), before the writer starts: the slots'
      // identity texts reserved at their bound, the batch's views at its size.
      entries_(Slots<Entry>(limits_.attempt_capacity)),
      records_(limits_.record_capacity),
      batch_(Slots<Entry>(std::min(limits_.attempt_batch, limits_.attempt_capacity))),
      encoder_(limits_.frame_bytes),
      writer_([this](const std::stop_token stop) {
        batch_attempts_.reserve(batch_.size());
        batch_events_.reserve(batch_.size());
        batch_answers_.reserve(batch_.size());
        Write(stop);
      }) {}

RecordsWriter::~RecordsWriter() {
  if (channel_ != nullptr)
    channel_->EndWaits();
  writer_.request_stop();
  if (writer_.joinable())
    writer_.join();
}

// ---------------------------------------------------------------------------
// The hand-off (any thread; one bounded append under the mutex).
// ---------------------------------------------------------------------------

void RecordsWriter::Line(const core::LogSeverity severity,
                         const std::string_view code, std::string text) noexcept {
  try {
    {
      const std::lock_guard lock(mutex_);
      if (log_lines_.size() >= limits_.log_line_capacity) {
        ++dropped_lines_;
        ++dropped_lines_total_;
        return;
      }
      log_lines_.push_back(LogEntry{severity, std::string(code), std::move(text)});
    }
    ready_.notify_one();
  } catch (...) {
    // No OOM engineering (core rules): a line that cannot be queued is lost.
  }
}

void RecordsWriter::LoseLocked(Delivery &delivery, const std::uint64_t count) {
  delivery.lost = Saturated(delivery.lost, count);
  if (!delivery.failed)
    delivery.notice_pending = true;
  delivery.failed = true;
  const std::int64_t now = utc_();
  Unreport(Loss{count, now, now});
}

void RecordsWriter::Unreport(const Loss &loss) {
  if (!unreported_.has_value()) {
    unreported_ = loss;
    return;
  }
  unreported_->count = Saturated(unreported_->count, loss.count);
  unreported_->first_utc = std::min(unreported_->first_utc, loss.first_utc);
  unreported_->last_utc = std::max(unreported_->last_utc, loss.last_utc);
}

RecordsWriter::Entry *RecordsWriter::FreeSlotLocked() {
  if (closed_ || entries_count_ >= entries_.size()) {
    LoseLocked(attempts_, 1U);
    return nullptr;
  }
  return &entries_[(entries_head_ + entries_count_++) % entries_.size()];
}

bool RecordsWriter::SubmitAttempt(const AttemptRecordFacts &attempt) noexcept {
  try {
    {
      const std::lock_guard lock(mutex_);
      Entry *slot = FreeSlotLocked();
      if (slot == nullptr)
        return false;
      slot->kind = Entry::Kind::kAttempt;
      slot->attempt_facts = attempt;  // memory only: the slot's buffers kept
    }
    ready_.notify_one();
    return true;
  } catch (...) {
    return false;  // No OOM engineering (core rules).
  }
}

void RecordsWriter::SubmitRunEvent(RunEventFacts &&event) noexcept {
  try {
    {
      const std::lock_guard lock(mutex_);
      Entry *slot = FreeSlotLocked();
      if (slot == nullptr)
        return;
      slot->kind = Entry::Kind::kEvent;
      slot->event_facts = std::move(event);
    }
    ready_.notify_one();
  } catch (...) {
  }
}

void RecordsWriter::SubmitTriggerAnswer(const TriggerAnswerFacts &answer) noexcept {
  try {
    {
      const std::lock_guard lock(mutex_);
      Entry *slot = FreeSlotLocked();
      if (slot == nullptr)
        return;
      slot->kind = Entry::Kind::kTriggerAnswer;
      slot->answer_facts = answer;  // memory only: the slot's buffers kept
    }
    ready_.notify_one();
  } catch (...) {
  }
}

void RecordsWriter::SubmitRecord(const std::span<const std::uint8_t> frame) noexcept {
  try {
    {
      const std::lock_guard lock(mutex_);
      if (closed_ || records_count_ >= records_.size()) {
        LoseLocked(records_delivery_, 1U);
        return;
      }
      records_[(records_head_ + records_count_++) % records_.size()].assign(
          reinterpret_cast<const char *>(frame.data()), frame.size());
    }
    ready_.notify_one();
  } catch (...) {
  }
}

void RecordsWriter::CountLost(const std::uint64_t count) noexcept {
  try {
    {
      const std::lock_guard lock(mutex_);
      const std::int64_t now = utc_();
      Unreport(Loss{count, now, now});
      report_losses_ = true;
    }
    ready_.notify_one();
  } catch (...) {
  }
}

// ---------------------------------------------------------------------------
// Reads.
// ---------------------------------------------------------------------------

DeliveryHealth RecordsWriter::AttemptHealth() const {
  const std::lock_guard lock(mutex_);
  return DeliveryHealth{attempts_.failed, attempts_.lost, entries_count_,
                        attempts_.sent, limits_.attempt_capacity, closed_};
}

DeliveryHealth RecordsWriter::RecordHealth() const {
  const std::lock_guard lock(mutex_);
  return DeliveryHealth{records_delivery_.failed, records_delivery_.lost, records_count_,
                        records_delivery_.sent, limits_.record_capacity, closed_};
}

std::uint64_t RecordsWriter::dropped_log_lines() const {
  const std::lock_guard lock(mutex_);
  return dropped_lines_total_;
}

// ---------------------------------------------------------------------------
// The writer thread.
// ---------------------------------------------------------------------------

bool RecordsWriter::Send(const std::span<const std::uint8_t> frame) {
  // An empty frame: the record could not be encoded or passed P4's bound
  // (HistoryEncoder): lost and counted by the caller.
  if (channel_ == nullptr || frame.empty())
    return false;
  return channel_->Send(std::string_view(reinterpret_cast<const char *>(frame.data()), frame.size()));
}

void RecordsWriter::WriteLines(std::deque<LogEntry> lines,
                               const std::uint64_t dropped) {
  bool first = true;
  for (auto &line : lines) {
    if (first && dropped != 0U)
      line.text += " dropped_lines=" + std::to_string(dropped);
    first = false;
    lines_(line.severity, line.text, line.code);
  }
}

std::size_t RecordsWriter::DeliverEntries(const std::size_t first, const std::size_t count,
                                          std::optional<HistoryEncoder::Loss> &loss) {
  batch_attempts_.clear();
  batch_events_.clear();
  batch_answers_.clear();
  for (std::size_t i = first; i < first + count; ++i) {
    switch (batch_[i].kind) {
      case Entry::Kind::kAttempt:
        batch_attempts_.push_back(&batch_[i].attempt_facts);
        break;
      case Entry::Kind::kEvent:
        batch_events_.push_back(&batch_[i].event_facts);
        break;
      case Entry::Kind::kTriggerAnswer:
        batch_answers_.push_back(&batch_[i].answer_facts);
        break;
    }
  }
  const auto frame = encoder_.Batch(application_start_id_, batch_attempts_, batch_events_, loss, batch_answers_);
  if (frame.empty() && count > 1U) {
    // OD-505 (71): each attempt carries its deciding F4, so the entries may
    // not fit one P4 frame together: each half goes in its own frame (an
    // entry that alone does not fit is lost and counted, as before).
    const std::size_t half = count / 2U;
    const std::size_t delivered = DeliverEntries(first, half, loss);
    return delivered + DeliverEntries(first + half, count - half, loss);
  }
  if (!Send(frame))
    return 0U;
  loss.reset();  // the losses it carried are reported
  return count;
}

void RecordsWriter::Deliver(const std::size_t count) {
  std::optional<Loss> unreported;
  std::uint64_t lost = 0U;
  {
    const std::lock_guard lock(mutex_);
    unreported = std::exchange(unreported_, std::nullopt);
    lost = attempts_.lost;
  }
  std::optional<HistoryEncoder::Loss> loss;
  if (unreported.has_value())
    loss = HistoryEncoder::Loss{unreported->count, unreported->first_utc, unreported->last_utc};
  const std::size_t delivered = DeliverEntries(0U, count, loss);
  // Release the transferred input snapshots here, before the slots go
  // back to the loop. Never free a previous record under its queue lock.
  for (std::size_t i = 0U; i < count; ++i)
    batch_[i].attempt_facts.resolved_inputs.reset();
  bool notice = false;
  bool recovered = false;
  {
    const std::lock_guard lock(mutex_);
    // The losses no frame carried go with the next batch.
    if (loss.has_value() && unreported.has_value())
      Unreport(*unreported);
    if (delivered != 0U)
      attempts_.sent = Saturated(attempts_.sent, delivered);
    if (delivered != count) {
      LoseLocked(attempts_, count - delivered);
    } else {
      recovered = attempts_.failed && lost == attempts_.lost;
      if (recovered)
        attempts_.failed = false;
    }
    notice = std::exchange(attempts_.notice_pending, false);
  }
  if (notice)
    lines_(core::LogSeverity::kError,
           "Program node-attempt delivery unavailable; history may be incomplete",
           {});
  if (recovered)
    lines_(core::LogSeverity::kInfo,
           "Program node-attempt delivery recovered; prior gaps remain recorded", {});
}

void RecordsWriter::ReportLosses() {
  std::optional<Loss> unreported;
  {
    const std::lock_guard lock(mutex_);
    report_losses_ = false;
    unreported = std::exchange(unreported_, std::nullopt);
  }
  if (!unreported.has_value())
    return;
  const HistoryEncoder::Loss loss{unreported->count, unreported->first_utc, unreported->last_utc};
  if (Send(encoder_.Batch(application_start_id_, {}, {}, loss)))
    return;
  // Kept for the next batch or the next record that goes through.
  const std::lock_guard lock(mutex_);
  Unreport(*unreported);
}

void RecordsWriter::DeliverRecord() {
  const bool sent = Send(std::span(reinterpret_cast<const std::uint8_t *>(standalone_.data()), standalone_.size()));
  bool notice = false;
  bool recovered = false;
  {
    const std::lock_guard lock(mutex_);
    if (!sent) {
      LoseLocked(records_delivery_, 1U);
    } else {
      records_delivery_.sent = Saturated(records_delivery_.sent, 1U);
      recovered = records_delivery_.failed;
      records_delivery_.failed = false;
    }
    notice = std::exchange(records_delivery_.notice_pending, false);
  }
  if (notice)
    lines_(core::LogSeverity::kError,
           "Program record delivery unavailable; history may be incomplete", {});
  if (recovered)
    lines_(core::LogSeverity::kInfo,
           "Program record delivery recovered; prior gaps remain recorded", {});
  if (sent)
    ReportLosses();
}

void RecordsWriter::Write(const std::stop_token stop) {
  for (;;) {
    std::deque<LogEntry> lines;
    std::uint64_t dropped = 0U;
    std::size_t batch = 0U;
    bool standalone = false;
    bool report = false;
    bool last = false;
    {
      std::unique_lock lock(mutex_);
      ready_.wait(lock, stop, [this] {
        return !log_lines_.empty() || entries_count_ != 0U || records_count_ != 0U || report_losses_;
      });
      lines.swap(log_lines_);
      dropped = std::exchange(dropped_lines_, 0U);
      // At the stop nothing more is taken in, and what is queued goes out
      // without a wait (EndWaits): a Send without room fails and is counted.
      if (stop.stop_requested())
        closed_ = true;
      report = std::exchange(report_losses_, false);
      // Swapped, not copied: each side keeps its buffers (memory only).
      batch = std::min(batch_.size(), entries_count_);
      for (std::size_t i = 0U; i < batch; ++i) {
        std::swap(batch_[i], entries_[entries_head_]);
        entries_head_ = (entries_head_ + 1U) % entries_.size();
      }
      entries_count_ -= batch;
      if (records_count_ != 0U) {
        standalone_.swap(records_[records_head_]);
        records_head_ = (records_head_ + 1U) % records_.size();
        --records_count_;
        standalone = true;
      }
      last = closed_ && entries_count_ == 0U && records_count_ == 0U;
    }
    WriteLines(std::move(lines), dropped);
    if (batch != 0U)
      Deliver(batch);
    if (standalone)
      DeliverRecord();
    if (report || last)
      ReportLosses();
    if (last) {
      WriteUnreportedLosses();
      return;
    }
  }
}

void RecordsWriter::WriteUnreportedLosses() {
  std::uint64_t lost = 0U;
  {
    const std::lock_guard lock(mutex_);
    if (unreported_.has_value())
      lost = unreported_->count;
  }
  if (lost != 0U)
    lines_(core::LogSeverity::kError,
           "Program History ended with records lost and not reported there: lost_count=" + std::to_string(lost), {});
}

}  // namespace manyforge::program_engine
