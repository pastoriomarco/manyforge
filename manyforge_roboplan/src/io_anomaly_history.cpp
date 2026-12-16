// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0

#include <manyforge_roboplan/io_anomaly_history.hpp>

#include <algorithm>
#include <limits>
#include <utility>

namespace manyforge::roboplan_backend {

namespace {
constexpr std::size_t kAnomalies = 3U;
/// The records one `Flush` pass takes out under the lock.
constexpr std::size_t kFlushChunk = 64U;
}  // namespace

core::ErrorDTO IoAnomalyError(const IoAnomalyRecord &record) {
  link::ErrorDetailsIoSignalT arm;
  arm.signal_component_id = std::string(record.device);
  if (record.signal) arm.signal_name = std::string(*record.signal);
  arm.count = static_cast<std::int64_t>(record.count);
  arm.first_at_ns = record.first_at_ns;
  arm.last_at_ns = record.last_at_ns;
  std::string_view code = "io_output_overwritten";
  switch (record.anomaly) {
  case IoAnomaly::kOutputOverwritten:
    if (record.written) arm.written = *record.written;
    break;
  case IoAnomaly::kOutputExternallySet:
    code = "io_output_externally_set";
    if (record.written) arm.written = *record.written;
    if (record.read_back) arm.read_back = *record.read_back;
    break;
  case IoAnomaly::kWrongIoSeqNumber:
    code = "wrong_io_seq_number";
    arm.seq_expected = static_cast<std::int64_t>(record.seq_expected);
    arm.seq_received = static_cast<std::int64_t>(record.seq_received);
    break;
  }
  return core::MakeError(code, std::move(arm));
}

IoAnomalyHistoryMerger::IoAnomalyHistoryMerger(std::string component_id,
                                               const std::vector<IoBankSignal> &signals, Emit emit,
                                               const std::int64_t window_ns)
    : component_id_(std::move(component_id)), emit_(std::move(emit)), window_ns_(window_ns),
      slots_(kAnomalies * (signals.size() + 1U)) {
  names_.reserve(signals.size());
  for (const auto &signal : signals) names_.push_back(signal.name);
}

std::size_t IoAnomalyHistoryMerger::SlotOf(const IoAnomalyEvent &event) const noexcept {
  const auto row = names_.size() + 1U;
  const auto signal = event.signal && *event.signal < names_.size() ? *event.signal : names_.size();
  return static_cast<std::size_t>(event.anomaly) * row + signal;
}

void IoAnomalyHistoryMerger::Add(const std::span<const IoAnomalyEvent> events) {
  const std::lock_guard lock(mutex_);
  for (const auto &event : events) {
    auto &slot = slots_[SlotOf(event)];
    const bool alarm = event.reaction == IoAnomalyReaction::kAlarm;
    if (slot.open) {
      slot.record.count += event.count;
      slot.record.last_at_ns = std::max(slot.record.last_at_ns, event.at_ns);
      slot.record.alarm = slot.record.alarm || alarm;
      continue;
    }
    slot.open = true;
    auto &record = slot.record;
    record = IoAnomalyRecord{};
    record.device = component_id_;
    record.anomaly = event.anomaly;
    record.alarm = alarm;
    if (event.signal && *event.signal < names_.size()) record.signal = names_[*event.signal];
    record.written = event.written;
    record.read_back = event.read_back;
    record.count = event.count;
    record.seq_expected = event.seq_expected;
    record.seq_received = event.seq_received;
    record.first_at_ns = event.at_ns;
    record.last_at_ns = event.at_ns;
  }
}

void IoAnomalyHistoryMerger::Flush(const std::int64_t now_ns) {
  for (;;) {
    std::array<IoAnomalyRecord, kFlushChunk> ended;
    std::size_t count = 0U;
    {
      const std::lock_guard lock(mutex_);
      for (auto &slot : slots_) {
        if (count == ended.size()) break;
        if (slot.open && now_ns - slot.record.first_at_ns >= window_ns_) {
          ended[count++] = slot.record;
          slot.open = false;
        }
      }
    }
    for (std::size_t i = 0U; i < count; ++i)
      if (emit_) emit_(ended[i]);
    if (count < ended.size()) return;
  }
}

std::optional<std::int64_t> IoAnomalyHistoryMerger::NextDue() const {
  const std::lock_guard lock(mutex_);
  std::optional<std::int64_t> due;
  for (const auto &slot : slots_)
    if (slot.open && (!due || slot.record.first_at_ns + window_ns_ < *due))
      due = slot.record.first_at_ns + window_ns_;
  return due;
}

IoAnomalyReporter::IoAnomalyReporter(std::string component_id, const std::vector<IoBankSignal> &signals,
                                     Sink sink, std::shared_ptr<core::IScheduler> scheduler,
                                     core::IClock &clock, const std::int64_t window_ns)
    : merger_(std::move(component_id), signals, std::move(sink), window_ns),
      scheduler_(std::move(scheduler)), clock_(clock) {}

void IoAnomalyReporter::Add(const std::span<const IoAnomalyEvent> events,
                            std::weak_ptr<const void> owner) {
  merger_.Add(events);
  ArmIfIdle(owner);
}

void IoAnomalyReporter::ArmIfIdle(const std::weak_ptr<const void> &owner) {
  if (armed_.load()) return;
  const auto due = merger_.NextDue();
  if (due && !armed_.exchange(true)) Schedule(*due, owner);
}

void IoAnomalyReporter::Schedule(const std::int64_t due_ns, std::weak_ptr<const void> owner) {
  // The callback may start before `schedule` returns.
  scheduler_->schedule(
      due_ns,
      [this, owner = std::move(owner)] {
        if (const auto held = owner.lock()) Flush(owner);
      },
      core::SchedulerPriority::Background);
}

void IoAnomalyReporter::Flush(const std::weak_ptr<const void> &owner) {
  merger_.Flush(clock_.now());
  if (const auto due = merger_.NextDue()) {
    Schedule(*due, owner);
    return;
  }
  armed_.store(false);
  // A window an `Add` opened while the flag was still set.
  ArmIfIdle(owner);
}

void IoAnomalyReporter::FlushAll() {
  merger_.Flush(std::numeric_limits<std::int64_t>::max());
}

}  // namespace manyforge::roboplan_backend
