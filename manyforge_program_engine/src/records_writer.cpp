#include "manyforge_program_engine/records_writer.hpp"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <utility>
#include <vector>

namespace manyforge::program_engine {
namespace {

constexpr std::uint64_t kMaximumCount = 9007199254740991ULL;

[[nodiscard]] std::uint64_t Saturated(const std::uint64_t a, const std::uint64_t b) {
  return a > kMaximumCount - std::min(b, kMaximumCount) ? kMaximumCount : a + b;
}

[[nodiscard]] std::string StateOf(const CanonicalValue &capture) {
  const auto *state = capture.is_object() ? capture.find_object_member("state") : nullptr;
  return state != nullptr && state->is_string() ? state->as_string() : std::string();
}

[[nodiscard]] CanonicalValue WithMember(const CanonicalValue &value,
                                        const std::string &name,
                                        CanonicalValue member) {
  CanonicalValue::Object object =
      value.is_object() ? value.as_object() : CanonicalValue::Object{};
  bool replaced = false;
  for (auto &[existing, item] : object)
    if (existing == name) {
      item = member;
      replaced = true;
    }
  if (!replaced)
    object.emplace_back(name, std::move(member));
  return CanonicalValue(std::move(object));
}

}  // namespace

RecordsWriter::RecordsWriter(std::string application_start_id,
                             RecordsChannel *channel, LogLineWriter lines,
                             UtcClock utc, const RecordsLimits limits)
    : application_start_id_(std::move(application_start_id)),
      channel_(channel),
      lines_(std::move(lines)),
      utc_(std::move(utc)),
      limits_{.attempt_capacity = std::max<std::size_t>(limits.attempt_capacity, 1U),
              .attempt_batch = std::max<std::size_t>(limits.attempt_batch, 1U),
              .diagnostic_capacity = std::max<std::size_t>(limits.diagnostic_capacity, 1U),
              .record_capacity = std::max<std::size_t>(limits.record_capacity, 1U),
              .log_line_capacity = std::max<std::size_t>(limits.log_line_capacity, 1U),
              .frame_bytes = limits.frame_bytes},
      writer_([this](const std::stop_token stop) { Write(stop); }) {}

RecordsWriter::~RecordsWriter() {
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

void RecordsWriter::LoseLocked(Delivery &delivery, const std::uint64_t count,
                               const bool batch) {
  delivery.lost = Saturated(delivery.lost, count);
  if (!delivery.failed)
    delivery.notice_pending = true;
  delivery.failed = true;
  if (batch) {
    const std::int64_t now = utc_();
    Unreport(Loss{count, now, now});
  }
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

void RecordsWriter::Submit(Entry entry) noexcept {
  try {
    {
      const std::lock_guard lock(mutex_);
      if (closed_ || entries_.size() >= limits_.attempt_capacity) {
        LoseLocked(attempts_, 1U, true);
        return;
      }
      entries_.push_back(std::move(entry));
    }
    ready_.notify_one();
  } catch (...) {
  }
}

void RecordsWriter::SubmitAttempt(CanonicalValue attempt) noexcept {
  Submit(Entry{true, std::move(attempt)});
}

void RecordsWriter::SubmitRunEvent(CanonicalValue event) noexcept {
  Submit(Entry{false, std::move(event)});
}

void RecordsWriter::SubmitRecord(CanonicalValue record) noexcept {
  try {
    {
      const std::lock_guard lock(mutex_);
      if (closed_ || records_.size() >= limits_.record_capacity) {
        LoseLocked(records_delivery_, 1U, false);
        return;
      }
      records_.push_back(std::move(record));
    }
    ready_.notify_one();
  } catch (...) {
  }
}

void RecordsWriter::SubmitDiagnostic(CanonicalValue capture) noexcept {
  try {
    {
      const std::lock_guard lock(mutex_);
      if (closed_) {
        LoseLocked(diagnostics_delivery_, 1U, false);
        return;
      }
      if (diagnostics_.size() >= limits_.diagnostic_capacity) {
        // Keep the important tier: a failed or intervention capture
        // displaces the first succeeded or held one still queued.
        const std::string state = StateOf(capture);
        auto victim = diagnostics_.end();
        if (state == "failed" || state == "intervention_required")
          victim = std::find_if(diagnostics_.begin(), diagnostics_.end(),
                                [](const CanonicalValue &pending) {
                                  const std::string s = StateOf(pending);
                                  return s == "succeeded" || s == "held";
                                });
        LoseLocked(diagnostics_delivery_, 1U, false);
        if (victim == diagnostics_.end())
          return;
        diagnostics_.erase(victim);
      }
      diagnostics_.push_back(std::move(capture));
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
  return DeliveryHealth{attempts_.failed, attempts_.lost, entries_.size(),
                        attempts_.sent, limits_.attempt_capacity, closed_};
}

DeliveryHealth RecordsWriter::RecordHealth() const {
  const std::lock_guard lock(mutex_);
  return DeliveryHealth{records_delivery_.failed, records_delivery_.lost, records_.size(),
                        records_delivery_.sent, limits_.record_capacity, closed_};
}

DeliveryHealth RecordsWriter::DiagnosticHealth() const {
  const std::lock_guard lock(mutex_);
  return DeliveryHealth{diagnostics_delivery_.failed, diagnostics_delivery_.lost,
                        diagnostics_.size(), diagnostics_delivery_.sent,
                        limits_.diagnostic_capacity, closed_};
}

std::uint64_t RecordsWriter::dropped_log_lines() const {
  const std::lock_guard lock(mutex_);
  return dropped_lines_total_;
}

// ---------------------------------------------------------------------------
// The writer thread.
// ---------------------------------------------------------------------------

std::string RecordsWriter::Wall(const std::int64_t utc_ns) const {
  // datetime.fromtimestamp(ns / 1e9, timezone.utc).isoformat().
  const std::int64_t seconds = utc_ns >= 0 ? utc_ns / 1'000'000'000
                                           : (utc_ns - 999'999'999) / 1'000'000'000;
  const std::int64_t micros = (utc_ns - seconds * 1'000'000'000) / 1000;
  const std::time_t time = static_cast<std::time_t>(seconds);
  std::tm parts{};
  ::gmtime_r(&time, &parts);
  char text[64];
  std::strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%S", &parts);
  std::string wall(text);
  if (micros != 0) {
    char fraction[32];
    std::snprintf(fraction, sizeof(fraction), ".%06lld",
                  static_cast<long long>(micros));
    wall += fraction;
  }
  return wall + "+00:00";
}

bool RecordsWriter::SendRecord(const CanonicalValue &record) {
  if (channel_ == nullptr)
    return false;
  const CanonicalValue frame(CanonicalValue::Object{
      {"record", record},
      {"schema_version", CanonicalValue(std::string(kRecordsStreamSchema))},
  });
  const std::string encoded = content_identity::canonical_json(frame);
  if (encoded.size() > limits_.frame_bytes)
    return false;  // Over P4's bound: lost and counted.
  return channel_->Send(encoded);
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

void RecordsWriter::Deliver(std::deque<Entry> entries) {
  std::optional<Loss> unreported;
  std::uint64_t lost = 0U;
  {
    const std::lock_guard lock(mutex_);
    unreported = std::exchange(unreported_, std::nullopt);
    lost = attempts_.lost;
  }
  CanonicalValue::Array attempts;
  CanonicalValue::Array run_events;
  for (auto &entry : entries)
    (entry.attempt ? attempts : run_events).push_back(std::move(entry.value));
  CanonicalValue loss;
  if (unreported.has_value())
    loss = CanonicalValue(CanonicalValue::Object{
        {"count", CanonicalValue(static_cast<double>(unreported->count))},
        {"first_lost_wall", CanonicalValue(Wall(unreported->first_utc))},
        {"last_lost_wall", CanonicalValue(Wall(unreported->last_utc))},
    });
  const std::size_t count = entries.size();
  bool sent = false;
  try {
    sent = SendRecord(CanonicalValue(CanonicalValue::Object{
        {"application_start_id", CanonicalValue(application_start_id_)},
        {"attempts", CanonicalValue(std::move(attempts))},
        {"lost_since_last_batch", std::move(loss)},
        {"run_events", CanonicalValue(std::move(run_events))},
        {"schema_version", CanonicalValue(std::string(kNodeAttemptBatchSchema))},
    }));
  } catch (const std::exception &) {
    sent = false;  // A record that cannot be encoded is lost and counted.
  }
  bool notice = false;
  bool recovered = false;
  {
    const std::lock_guard lock(mutex_);
    if (!sent) {
      // The losses it carried go with the next batch.
      if (unreported.has_value())
        Unreport(*unreported);
      LoseLocked(attempts_, count, true);
    } else {
      attempts_.sent = Saturated(attempts_.sent, count);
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

void RecordsWriter::DeliverDiagnostic(CanonicalValue capture,
                                      const std::uint64_t lost) {
  bool sent = false;
  try {
    sent = SendRecord(WithMember(capture, "delivery_loss_count",
                                 CanonicalValue(static_cast<double>(lost))));
  } catch (const std::exception &) {
    sent = false;
  }
  bool notice = false;
  bool recovered = false;
  {
    const std::lock_guard lock(mutex_);
    if (!sent) {
      LoseLocked(diagnostics_delivery_, 1U, false);
    } else {
      diagnostics_delivery_.sent = Saturated(diagnostics_delivery_.sent, 1U);
      recovered = diagnostics_delivery_.failed && lost == diagnostics_delivery_.lost;
      if (recovered)
        diagnostics_delivery_.failed = false;
    }
    notice = std::exchange(diagnostics_delivery_.notice_pending, false);
  }
  if (notice)
    lines_(core::LogSeverity::kError,
           "Program forensic delivery unavailable; history may be incomplete", {});
  if (recovered)
    lines_(core::LogSeverity::kInfo,
           "Program forensic delivery recovered; prior gaps remain recorded", {});
}

void RecordsWriter::DeliverRecord(CanonicalValue record) {
  bool sent = false;
  try {
    sent = SendRecord(record);
  } catch (const std::exception &) {
    sent = false;
  }
  bool notice = false;
  bool recovered = false;
  {
    const std::lock_guard lock(mutex_);
    if (!sent) {
      LoseLocked(records_delivery_, 1U, false);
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
}

void RecordsWriter::Write(const std::stop_token stop) {
  for (;;) {
    std::deque<LogEntry> lines;
    std::uint64_t dropped = 0U;
    std::deque<Entry> batch;
    std::optional<CanonicalValue> capture;
    std::optional<CanonicalValue> standalone;
    std::uint64_t capture_lost = 0U;
    bool last = false;
    {
      std::unique_lock lock(mutex_);
      ready_.wait(lock, stop, [this] {
        return !log_lines_.empty() || !entries_.empty() || !diagnostics_.empty() ||
               !records_.empty();
      });
      lines.swap(log_lines_);
      dropped = std::exchange(dropped_lines_, 0U);
      if (stop.stop_requested()) {
        // Delivery never extends the shutdown: what is queued is lost.
        closed_ = true;
        if (!entries_.empty())
          LoseLocked(attempts_, entries_.size(), true);
        if (!diagnostics_.empty())
          LoseLocked(diagnostics_delivery_, diagnostics_.size(), false);
        if (!records_.empty())
          LoseLocked(records_delivery_, records_.size(), false);
        entries_.clear();
        diagnostics_.clear();
        records_.clear();
        last = true;
      } else {
        const std::size_t take = std::min(limits_.attempt_batch, entries_.size());
        for (std::size_t i = 0U; i < take; ++i) {
          batch.push_back(std::move(entries_.front()));
          entries_.pop_front();
        }
        if (!diagnostics_.empty()) {
          capture = std::move(diagnostics_.front());
          diagnostics_.pop_front();
          capture_lost = diagnostics_delivery_.lost;
        }
        if (!records_.empty()) {
          standalone = std::move(records_.front());
          records_.pop_front();
        }
      }
    }
    WriteLines(std::move(lines), dropped);
    if (last)
      return;
    if (!batch.empty())
      Deliver(std::move(batch));
    if (capture.has_value())
      DeliverDiagnostic(std::move(*capture), capture_lost);
    if (standalone.has_value())
      DeliverRecord(std::move(*standalone));
  }
}

}  // namespace manyforge::program_engine
