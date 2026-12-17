// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <atomic>
#include <memory>

#include <manyforge_core/time/iclock.hpp>
#include <manyforge_core/time/ischeduler.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_roboplan/io_write_model.hpp>

namespace manyforge::roboplan_backend {

/// Repeats of one anomaly on one output within this long of the first one
/// merge into one History record with a count (no log floods; the key's
/// counter stays exact).
inline constexpr std::int64_t kIoAnomalyMergeNs = 1'000'000'000;

/// One History record of an I/O anomaly: the first anomaly whole (device,
/// output, values and, for a rejection, the `seq` expected and received) and
/// how many anomalies the record stands for. The views are the merger's own
/// and valid for its lifetime.
struct IoAnomalyRecord final {
  std::string_view device;
  IoAnomaly anomaly{IoAnomaly::kOutputOverwritten};
  /// Some anomaly the record holds has the reaction `alarm`.
  bool alarm{};
  /// The output's name; none for a rejection.
  std::optional<std::string_view> signal;
  /// The first anomaly's values: the value written (overwritten: the lost
  /// value) and the read-back.
  std::optional<bool> written;
  std::optional<bool> read_back;
  std::uint64_t count{};
  /// A rejection: the first expected and received `seq` (a merged record keeps
  /// its first occurrence whole, C25).
  std::uint16_t seq_expected{};
  std::uint16_t seq_received{};
  std::int64_t first_at_ns{};
  std::int64_t last_at_ns{};
};

/// The record as one typed error, C19 shape (the History record's payload,
/// written whole once): the anomaly's catalog code, the `io_signal` details
/// naming the device and output and holding the count, the first anomaly's
/// values, the span of the merged ones and, for a rejection, the numbers.
[[nodiscard]] core::ErrorDTO IoAnomalyError(const IoAnomalyRecord &record);

/// Where a device's merged records go (the host's one path, OD-579 (10)): the
/// host posts each as one non-operation Kernel journal row; Headless commits it
/// to History and raises the alarm of a record with the reaction `alarm`.
/// Memory only and non-blocking; called by the device's background flush.
using IoAnomalyRecordSink = std::function<void(const IoAnomalyRecord &)>;

/// The host's hand-off that an I/O device's anomaly counters changed (named
/// by component id): memory-only and non-blocking, called after every batch
/// of anomaly events from the device's own lane, never under its lock.
using IoAnomalyChanged = std::function<void(const std::string &component_id)>;

/// The host's two anomaly hand-offs for an I/O device it installs itself (the
/// Mock loop-back and the ROS boolean outputs), as a model-form component gets
/// them through its `ComponentAdapterContext`: none given, none is made.
struct IoAnomalyReporting final {
  IoAnomalyRecordSink records{};
  IoAnomalyChanged changed{};
};

/// Merges an event source's repeats into records, count plus first whole
/// (one per anomaly and output per window; the shared mechanism for rejection
/// counting, C25). Fixed capacity derived at configuration from the signals:
/// one open record per anomaly and output (and one per rejection), allocated
/// at construction; `Add` and `Flush` allocate nothing. Thread-safe: its
/// mutex guards memory work only. `Add` never emits: a record whose window is
/// over takes further repeats until `Flush` ends it, so the count stays exact
/// and no emission runs on the caller's lane. `Flush` calls `emit` after the
/// mutex is released, once per record.
class IoAnomalyHistoryMerger final {
public:
  using Emit = std::function<void(const IoAnomalyRecord &)>;

  /// `signals`: the device's signals, in the order of the events' `signal`
  /// index; `window_ns` is the merge window.
  IoAnomalyHistoryMerger(std::string component_id, const std::vector<IoBankSignal> &signals,
                         Emit emit, std::int64_t window_ns = kIoAnomalyMergeNs);

  /// The model's anomaly sink: merges the events. Memory only.
  void Add(std::span<const IoAnomalyEvent> events);
  /// Emits every record whose window ended at `now_ns`.
  void Flush(std::int64_t now_ns);
  /// When the earliest open record's window ends; none when none is open.
  [[nodiscard]] std::optional<std::int64_t> NextDue() const;

private:
  struct Slot final {
    bool open{};
    IoAnomalyRecord record;
  };
  [[nodiscard]] std::size_t SlotOf(const IoAnomalyEvent &event) const noexcept;

  const std::string component_id_;
  std::vector<std::string> names_;
  const Emit emit_;
  const std::int64_t window_ns_;
  mutable std::mutex mutex_;
  /// Three anomalies, each with one slot per output and one for no output.
  std::vector<Slot> slots_;
};

/// One device's anomaly reporting: the merger plus its flush. `Add` merges
/// and, when it opens a window, arms one flush on the host scheduler's
/// background lane at the window's end (no thread, no timer); the flush
/// emits what ended and re-arms only while a window is still open. Nothing
/// runs on the device tick lane (`Add` allocates and emits nothing). As the
/// device tick's runs, a flush holds the owner (the device or component this
/// reporter is a member of) and does nothing once it went.
class IoAnomalyReporter final {
public:
  using Sink = IoAnomalyHistoryMerger::Emit;

  IoAnomalyReporter(std::string component_id, const std::vector<IoBankSignal> &signals, Sink sink,
                    std::shared_ptr<core::IScheduler> scheduler, core::IClock &clock,
                    std::int64_t window_ns = kIoAnomalyMergeNs);
  IoAnomalyReporter(const IoAnomalyReporter &) = delete;
  IoAnomalyReporter &operator=(const IoAnomalyReporter &) = delete;

  /// The model's anomaly sink (called on the device tick or a writer's thread).
  void Add(std::span<const IoAnomalyEvent> events, std::weak_ptr<const void> owner);
  /// The scheduled flush: ends what the window has closed on, then re-arms
  /// while a window is open.
  void Flush(const std::weak_ptr<const void> &owner);
  /// Teardown: emits every open record whatever its window, through the same
  /// sink (the owner is going; nothing is armed again).
  void FlushAll();

private:
  /// Arms one flush when none is armed and a window is open.
  void ArmIfIdle(const std::weak_ptr<const void> &owner);
  void Schedule(std::int64_t due_ns, std::weak_ptr<const void> owner);

  IoAnomalyHistoryMerger merger_;
  const std::shared_ptr<core::IScheduler> scheduler_;
  core::IClock &clock_;
  /// A flush is scheduled or running.
  std::atomic<bool> armed_{false};
};

}  // namespace manyforge::roboplan_backend
