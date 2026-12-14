// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/time/iclock.hpp>
#include <manyforge_core/types/component_state.hpp>
#include <manyforge_core/types/io_signal.hpp>
#include <manyforge_roboplan/io_bank_tracker.hpp>
#include <manyforge_roboplan/io_output_writer.hpp>

namespace manyforge::roboplan_backend {

/// The outputs one I/O device addresses (index 0..63), and so the most
/// entries one command and the grouping table hold (C3).
inline constexpr std::size_t kIoDeviceOutputs = 64U;

/// The most commands sent and not ended one device can have (C3; a
/// configuration needing more is refused).
inline constexpr std::size_t kIoMaxCommandsInFlight = 128U;

/// K: device cycles without the device's `applied_seq` reaching a command,
/// after which its writes are not applied (OD-482; T-7 measures it).
inline constexpr std::uint32_t kIoNotAppliedCycles = 40U;

/// The three I/O anomalies (IO_BANK_DESIGN.md §11.6).
enum class IoAnomaly : std::uint8_t {
  kOutputOverwritten,
  kWrongIoSeqNumber,
  kOutputExternallySet,
};
/// The key word of an anomaly (`io_anomaly.<component_id>.<word>`).
[[nodiscard]] std::string_view to_string(IoAnomaly anomaly) noexcept;

/// What an anomaly does beyond its counter and History record (§11.6).
enum class IoAnomalyReaction : std::uint8_t { kRecord, kAlarm, kFailNode };
[[nodiscard]] std::string_view to_string(IoAnomalyReaction reaction) noexcept;

/// One reaction per anomaly (the device's `anomaly_reactions`, or a write
/// node's override). `wrong_io_seq_number` is `record` or `alarm` only.
struct IoAnomalyReactions final {
  IoAnomalyReaction output_overwritten{IoAnomalyReaction::kRecord};
  IoAnomalyReaction wrong_io_seq_number{IoAnomalyReaction::kRecord};
  IoAnomalyReaction output_externally_set{IoAnomalyReaction::kRecord};

  [[nodiscard]] IoAnomalyReaction Of(IoAnomaly anomaly) const noexcept;
  friend bool operator==(const IoAnomalyReactions &, const IoAnomalyReactions &) = default;
};

/// `anomaly_reactions`: `{output_overwritten: record|alarm|fail_node,
/// wrong_io_seq_number: record|alarm, output_externally_set: ...}`; an
/// anomaly left out is `record`. Throws `core::ProblemError`.
[[nodiscard]] IoAnomalyReactions
io_anomaly_reactions_from_value(const content_identity::CanonicalValue &value);

/// What shows that a command was applied (the adapter's declaration, §11.0).
enum class IoAppliedEvidence : std::uint8_t {
  /// The device's `applied_seq` at or after the command's `seq` (numbered
  /// commands, the bank): per-output refusal in `refused` with
  /// `device_code`; not applied after K device cycles or on a rejection;
  /// unknown on a stale stream or a device restart (`cycle` goes back).
  kAppliedSequence,
  /// The controller answers each call; only the answer confirms it. From
  /// the answer on, the read-back is checked for outside changes, allowing
  /// the exchange time for report lag. A call waits for its answer; it ends
  /// unknown only on an unknown answer, a lost link or a stale stream.
  kCallAnswers,
  /// Per-output calls whose answer is the only evidence (a ROS SetBool
  /// service, OD-495 (7)): an accepted call ends succeeded, a refused one
  /// refused, a call that never left not submitted; no answer within the
  /// lost-peer bound (`answer_bound_ns`, OD-214), or the server leaving
  /// (`OnLinkLost`), ends it unknown. No read-back, so no `not_applied` and
  /// no `output_externally_set`.
  kAnswerOnly,
  /// Per-output messages without an answer whose read-back decides (a
  /// ros2_control GPIO output linked to its state interface, OD-495 (7)): a
  /// sample at or after the send showing the value ends it succeeded; not
  /// shown once the exchange time passed while the stream keeps arriving,
  /// not applied; unknown on a stale stream.
  kReadBack,
  /// Messages nothing confirms (a ros2_control GPIO output without a state
  /// interface, OD-495 (7)): a successful send ends the write succeeded with
  /// the detail "sent, effect not observed".
  kSentOnly,
};

/// An adapter's declared capabilities (§11.0 table).
struct IoDeviceCapabilities final {
  /// At most one command per send period.
  std::int64_t send_period_ns{};
  IoAppliedEvidence evidence{IoAppliedEvidence::kAppliedSequence};
  /// `seq` checked by the device, rejections counted (`seq_errors`,
  /// `wrong_io_seq_number`); only with `kAppliedSequence`.
  bool command_numbering{};
  /// K, with `kAppliedSequence`.
  std::uint32_t not_applied_cycles{kIoNotAppliedCycles};
  /// The normal exchange time: with `kCallAnswers`, the report lag allowed
  /// after a call's answer; with `kReadBack`, after the send.
  std::int64_t exchange_time_ns{};
  /// The stream is stale this long after its last fresh sample; 0: never
  /// stale (a loop-back without a stream).
  std::int64_t stale_after_ns{};
  /// The state stream's nominal period (its samples in the inbox, C16); 0:
  /// the device has no stream.
  std::int64_t stream_period_ns{};
  /// Answers and samples arrive on ROS callbacks, through the inbox
  /// (OD-498 (h)); false: the adapter applies them on its own tick (the
  /// loop-back), and the inbox keeps one slot.
  bool callback_delivery{true};
  /// The lost-peer bound with `kAnswerOnly` (OD-214, OD-240): a call still
  /// unanswered this long after its send means the server is lost.
  std::int64_t answer_bound_ns{};
  /// At most one command in flight per output (E5 for a device that may
  /// serve calls out of order): a newer write to an output waits in the
  /// grouping table until the older one ended.
  bool one_in_flight{};
};

/// One command the model asks the adapter to send: the outputs it sets and
/// their values (bit `i` = output index `i`), in group order (the order of
/// the latest write to each output).
struct IoCommand final {
  /// The wire `seq` with command numbering; otherwise the model's own id.
  std::uint16_t seq{};
  std::uint64_t mask{};
  std::uint64_t values{};
  std::array<std::uint8_t, kIoDeviceOutputs> order{};
  std::uint8_t count{};
};

/// One output call's answer (`kCallAnswers`).
enum class IoCallAnswer : std::uint8_t {
  /// The controller accepted the call.
  kApplied,
  /// The device refused it, with its code.
  kRefused,
  /// The transport could not establish the controller outcome.
  kUnknown,
  /// The call never left (no effect).
  kNotSent,
};

/// One command's end, for the adapter's debug log (latency measurement).
struct IoCommandRecord final {
  std::uint16_t seq{};
  /// The outputs it set.
  std::size_t outputs{};
  std::int64_t sent_at_ns{};
  /// When its last output ended; none when it ended unknown.
  std::optional<std::int64_t> decided_at_ns;
  /// Succeeded: every output applied; failed: any refused or not applied;
  /// unknown: any unknown.
  core::ActionOutcome outcome{core::ActionOutcome::kSucceeded};
};

/// The adapter port (P1, §9.3, §11.0): an adapter carries commands and
/// observations; the model decides what they mean.
class IIoDeviceAdapter {
public:
  virtual ~IIoDeviceAdapter() = default;
  /// Arms the paced send tick: `IoWriteModel::Tick` within one send period,
  /// then once per period until it returns false. Non-blocking; called with
  /// no lock held, from a writer's or a callback's thread.
  virtual void ArmTick() = 0;
  /// Sends one command, non-blocking; false when nothing was sent. Called
  /// only from `IoWriteModel::Tick`, with no lock held.
  [[nodiscard]] virtual bool Send(const IoCommand &command) = 0;
  /// A sent command ended (no lock held; non-blocking).
  virtual void Ended(const IoCommandRecord &record) { static_cast<void>(record); }
};

/// One state sample, stamped at receipt.
struct IoObservation final {
  std::int64_t received_at_ns{};
  std::uint64_t inputs{};
  std::uint64_t outputs{};
  /// `kAppliedSequence` only.
  std::uint32_t cycle{};
  std::uint16_t applied_seq{};
  std::uint16_t seq_errors{};
  std::uint16_t seq_error_expected{};
  std::uint16_t seq_error_received{};
  std::uint64_t refused{};
  /// Per output: the device's reason for `refused[i]`, 0 = none (OD-494).
  std::array<std::uint16_t, kIoDeviceOutputs> device_code{};
};

/// One answer or sample a device's ROS callback hands to its device tick
/// (OD-111, OD-498 (h)), stamped at receipt.
struct IoInbound final {
  enum class Kind : std::uint8_t { kObservation, kAnswer };
  Kind kind{Kind::kObservation};
  /// `kObservation`.
  IoObservation sample;
  /// `kAnswer`: the call's command, output, answer and vendor code, and when
  /// it arrived.
  std::uint16_t seq{};
  std::uint8_t index{};
  IoCallAnswer answer{IoCallAnswer::kApplied};
  std::int32_t vendor_code{};
  std::int64_t at_ns{};
};

/// The fixed-capacity, lock-free inbox between a device's ROS callbacks
/// (any number of producers) and its device tick (the one consumer):
/// a bounded ring with one sequence number per cell (Vyukov). Push and Pop
/// never wait and never allocate; the capacity is fixed at construction
/// (C3), rounded up to a power of two, at least two (a one-cell ring of
/// this kind cannot tell full from empty).
class IoInbox final {
public:
  explicit IoInbox(std::size_t capacity);
  IoInbox(const IoInbox &) = delete;
  IoInbox &operator=(const IoInbox &) = delete;

  /// False when full: the item is not kept.
  [[nodiscard]] bool Push(const IoInbound &item) noexcept;
  /// The oldest item; false when empty (or the oldest is still being
  /// written: its producer's wake drains it).
  [[nodiscard]] bool Pop(IoInbound &item) noexcept;
  [[nodiscard]] std::size_t capacity() const noexcept { return mask_ + 1U; }

private:
  struct Cell final {
    std::atomic<std::size_t> sequence{};
    IoInbound item;
  };
  std::unique_ptr<Cell[]> cells_;
  std::size_t mask_{};
  alignas(64) std::atomic<std::size_t> enqueue_{};
  alignas(64) std::atomic<std::size_t> dequeue_{};
};

/// One anomaly, for its History record and (reaction `alarm`) its operator
/// alarm (§11.6). Repeats are merged by the record writer.
struct IoAnomalyEvent final {
  IoAnomaly anomaly{IoAnomaly::kOutputOverwritten};
  /// The reaction applied (`fail_node` without a write node is `record`).
  IoAnomalyReaction reaction{IoAnomalyReaction::kRecord};
  /// The output's position in the device's signals; none for a rejection.
  std::optional<std::size_t> signal;
  /// The value written (overwritten: the lost value) and the read-back.
  std::optional<bool> written;
  std::optional<bool> read_back;
  /// A rejection: how many the device counted, and its latest expected and
  /// received `seq`.
  std::uint16_t count{1U};
  std::uint16_t seq_expected{};
  std::uint16_t seq_received{};
  std::int64_t at_ns{};
};

/// Per-run counters (`io_anomaly.<component_id>.*`), reset at run start.
struct IoAnomalyCounters final {
  std::int64_t output_overwritten{};
  std::int64_t wrong_io_seq_number{};
  std::int64_t output_externally_set{};
  /// The output of the latest anomaly that has one (`last_output`).
  std::optional<std::size_t> last_signal;
  friend bool operator==(const IoAnomalyCounters &, const IoAnomalyCounters &) = default;
};

/// What the adapter shows of the model (`State`).
struct IoModelStatus final {
  bool fresh{};
  std::optional<std::int64_t> last_fresh_at_ns;
  std::optional<std::int64_t> last_any_at_ns;
  /// Writes waiting to be sent or sent and not ended.
  bool busy{};
  /// Outputs waiting in the grouping table.
  std::size_t waiting{};
  /// An output whose last write ended unknown, not yet reported.
  bool unknown{};
};

/// One write node's request: one output (`io.set_output`) or several in one
/// command (`io.set_outputs`, OD-432). Owned by its submitter; lives until
/// `IoWriteModel::Write` returns.
class IoWriteRequest final {
public:
  /// Adds an output (its position in the device's signals) and its value;
  /// at most one per output.
  void Add(std::size_t signal, bool value);
  /// `automatic_retries` (0..10, §11.5): only `io_output_not_applied` is
  /// retried. Numbered devices repeat the identical wire frame.
  std::uint8_t automatic_retries{};
  /// The write node's `anomaly_reactions`; none: the device's.
  std::optional<IoAnomalyReactions> reactions;

private:
  friend class IoWriteModel;
  enum class Verdict : std::uint8_t {
    kOpen,
    kSucceeded,
    kOverwritten,
    kRefused,
    kNotApplied,
    kExternallySet,
    kSentUnobserved,
    kUnknown,
    kNotSubmitted,
    kStopped,
  };
  enum class UnknownWhy : std::uint8_t { kStale, kRestart, kPrepared, kNoAnswer, kLinkLost };
  struct Output final {
    std::size_t signal{};
    std::uint8_t index{};
    bool value{};
    /// In the grouping table, or sent and not ended.
    bool in_table{};
    bool sent{};
    Verdict verdict{Verdict::kOpen};
    /// The verdict counts as failed (a `fail_node` anomaly).
    bool fail{};
    std::int32_t vendor_code{};
    UnknownWhy unknown{UnknownWhy::kStale};
  };
  std::array<Output, kIoDeviceOutputs> outputs_{};
  std::size_t count_{};
  std::size_t open_{};
  std::uint8_t retries_left_{};
  bool done_{};
};

/// The vendor-neutral, ROS-free I/O write model (IO_BANK_DESIGN.md §11.0,
/// OD-490): grouping, pacing, Stop before send, results, the end rule,
/// anomalies and `automatic_retries` for every I/O device; the adapter
/// carries commands and observations. One mutex guards all its state;
/// every entry point does bounded memory work under it and calls the
/// adapter and the anomaly sink only after releasing it.
class IoWriteModel final {
public:
  using AnomalySink = std::function<void(std::span<const IoAnomalyEvent>)>;

  IoWriteModel(std::string component_id, std::vector<IoBankSignal> signals,
               IoDeviceCapabilities capabilities, IoAnomalyReactions reactions,
               core::IClock &clock, AnomalySink anomalies = {});

  /// The adapter, attached once after construction.
  void Attach(IIoDeviceAdapter &adapter);

  /// Writes may be sent (the component is enabled). Leaving it ends every
  /// write still in the grouping table `io_output_not_submitted`.
  void SetEnabled(bool enabled);
  /// Prepare or Recover: numbering restarts from the next fresh sample's
  /// `applied_seq + 1`; writes sent and not ended end unknown (§11.4); an
  /// inbox overflow is cleared.
  void Restart();

  /// One write node's request: grouped into the next command, then ended by
  /// the end rule. Blocks its caller until every output ended (or a Stop
  /// before the send withdrew it). `request` stays the caller's.
  [[nodiscard]] SetOutputResult Write(IoWriteRequest &request, std::stop_token stop);

  /// The paced tick (the adapter calls it after `ArmTick`): sends at most one
  /// command. False when nothing waits that may be sent (with
  /// `one_in_flight`, a write held behind its output's open call doesn't
  /// count: that call's end arms the tick again); the adapter then stops its
  /// tick and, if `Armed()` is true again, rearms it.
  [[nodiscard]] bool Tick();
  [[nodiscard]] bool Armed() const;

  /// From a device's ROS callback (OD-111, OD-498 (h)): hands one sample,
  /// one call's answer or a lost peer to the device tick, which applies it
  /// (`Drain`). Lock-free, never waits, never allocates. True when the
  /// caller must wake the device tick. A full inbox (C3) keeps nothing and
  /// latches `InboxOverflowed`, the component's fault, until `Restart`.
  [[nodiscard]] bool PostObservation(const IoObservation &sample) noexcept;
  [[nodiscard]] bool PostAnswer(std::uint16_t seq, std::uint8_t index, IoCallAnswer answer,
                                std::int32_t vendor_code, std::int64_t at_ns) noexcept;
  /// The adapter lost its peer for these outputs (bit `i` = output index
  /// `i`; a SetBool server left the ROS graph): at the next drain, their
  /// writes sent and not ended end unknown (OD-495 (7)). Merged, so it
  /// needs no inbox slot.
  [[nodiscard]] bool PostLinkLost(std::uint64_t outputs) noexcept;
  /// The device tick: applies everything posted, in order, then the lost
  /// peers; each sample's signal updates go to `on_sample(updates,
  /// received_at_ns)` with no lock held (empty when the sample was a
  /// repeat). The one consumer: called only from the device tick.
  template <typename OnSample> void Drain(OnSample &&on_sample) {
    wake_.store(false, std::memory_order_seq_cst);
    while (inbox_.Pop(drained_)) {
      if (drained_.kind == IoInbound::Kind::kObservation) {
        on_sample(OnObservation(drained_.sample), drained_.sample.received_at_ns);
      } else {
        OnCallAnswer(drained_.seq, drained_.index, drained_.answer, drained_.vendor_code,
                     drained_.at_ns);
      }
    }
    if (const auto lost = lost_.exchange(0U, std::memory_order_acq_rel); lost != 0U)
      OnLinkLost(lost);
  }
  /// An item was lost to a full inbox since the last `Restart`.
  [[nodiscard]] bool InboxOverflowed() const noexcept {
    return overflowed_.load(std::memory_order_acquire);
  }
  [[nodiscard]] std::size_t inbox_capacity() const noexcept { return inbox_.capacity(); }

  /// The device tick's own steps (and the adapter's `Send`, on the tick):
  /// one state sample, with the signal updates for the host (empty when the
  /// sample is a repeat): the model's fixed-capacity storage, one update per
  /// signal, valid until the next sample (OD-499 (51) (i)); one output
  /// call's answer (`kCallAnswers`, `kAnswerOnly`) at `at_ns` (none: now); a
  /// lost peer.
  [[nodiscard]] const std::vector<core::IoSignalUpdateDTO> &
  OnObservation(const IoObservation &sample);
  void OnCallAnswer(std::uint16_t seq, std::uint8_t index, IoCallAnswer answer,
                    std::int32_t vendor_code = 0, std::optional<std::int64_t> at_ns = {});
  void OnLinkLost(std::uint64_t outputs);

  [[nodiscard]] IoModelStatus Status(std::int64_t now_ns) const;
  [[nodiscard]] IoAnomalyCounters Counters() const;
  /// Run start: the counters start at zero.
  void ResetCounters();

  [[nodiscard]] const std::vector<IoBankSignal> &signals() const noexcept { return signals_; }
  [[nodiscard]] std::optional<std::size_t> Find(std::string_view name) const {
    return probe_.Find(name);
  }
  [[nodiscard]] const IoDeviceCapabilities &capabilities() const noexcept { return caps_; }

private:
  using Verdict = IoWriteRequest::Verdict;
  struct Command final {
    std::uint16_t seq{};
    std::int64_t sent_at_ns{};
    std::uint32_t sent_cycle{};
    std::uint64_t mask{};
    std::uint64_t values{};
    /// Outputs not ended.
    std::uint64_t open{};
    /// `kCallAnswers`: outputs whose call was accepted, and when.
    std::uint64_t answered{};
    std::array<std::int64_t, kIoDeviceOutputs> answered_at_ns{};
    std::array<IoWriteRequest *, kIoDeviceOutputs> request{};
    std::array<std::uint8_t, kIoDeviceOutputs> slot{};
    core::ActionOutcome outcome{core::ActionOutcome::kSucceeded};
    std::optional<std::int64_t> decided_at_ns;
  };
  struct TableEntry final {
    IoWriteRequest *request{};
    std::uint8_t slot{};
  };
  /// What an entry point does after releasing the mutex.
  struct After final {
    bool arm{};
    /// OD-499 (57) F11: a fact the component's state reads changed (a
    /// stale stream's fresh sample); the host's lane runs after the unlock.
    bool notify{};
    std::size_t events{};
    std::array<IoAnomalyEvent, 4U * kIoDeviceOutputs + 8U> event{};
    std::size_t ended{};
    std::array<IoCommandRecord, kIoMaxCommandsInFlight> record{};
  };

  void FlushLocked(std::unique_lock<std::mutex> &lock, After &after);
  /// The facts the component's state reads that only the model changes
  /// (bit 0: writes wait or are in flight; bit 1: an output ended unknown).
  [[nodiscard]] std::uint8_t FactsLocked() const;
  void EventLocked(IoAnomalyEvent event);
  void EnterLocked(IoWriteRequest &request, std::size_t slot, std::int64_t now_ns);
  void WithdrawLocked(IoWriteRequest &request);
  void EndTableLocked(Verdict verdict);
  void EndOutputLocked(IoWriteRequest &request, std::size_t slot, Verdict verdict);
  void EndSentLocked(Command &command, std::size_t index, Verdict verdict,
                     std::int32_t vendor_code = 0,
                     IoWriteRequest::UnknownWhy why = IoWriteRequest::UnknownWhy::kStale);
  void EndAllSentLocked(Verdict verdict, IoWriteRequest::UnknownWhy why);
  void PopEndedLocked();
  void RewindBankLocked(std::uint16_t expected, IoWriteRequest *stopped = nullptr);
  [[nodiscard]] Command *PendingRetryLocked();
  void OutsideLocked(Command &command, std::size_t index, const IoObservation &sample);
  void ExpireLocked(std::int64_t now_ns);
  /// When a waiting writer must look again (a stale stream, a lost peer).
  [[nodiscard]] std::optional<std::int64_t> NextDeadlineLocked() const;
  void ConfirmLocked(Command &command, const IoObservation &sample, std::uint64_t later_writes);
  [[nodiscard]] bool SendableLocked(std::int64_t now_ns) const;
  /// With `one_in_flight`: the outputs whose write is sent and not ended.
  [[nodiscard]] std::uint64_t HeldLocked() const;
  [[nodiscard]] bool FreshLocked(std::int64_t now_ns) const;
  [[nodiscard]] IoAnomalyReaction ReactionLocked(const IoWriteRequest &request,
                                                 IoAnomaly anomaly) const;
  /// The request's one result; read with no lock once it ended.
  [[nodiscard]] SetOutputResult Result(const IoWriteRequest &request) const;
  [[nodiscard]] Command &CommandAt(std::size_t nth) {
    return ring_[(ring_head_ + nth) % ring_.size()];
  }

  const std::string component_id_;
  const std::vector<IoBankSignal> signals_;
  const IoDeviceCapabilities caps_;
  const IoAnomalyReactions reactions_;
  core::IClock &clock_;
  const AnomalySink anomalies_;
  /// Name lookups only (never changes after construction).
  const IoBankTracker probe_;
  IIoDeviceAdapter *adapter_{};

  mutable std::mutex mutex_;
  /// Notified when a request ends or the table changes.
  std::condition_variable_any changed_;
  IoBankTracker tracker_;
  bool enabled_{};
  bool armed_{};
  /// The grouping table: one entry per output (C3), in group order.
  std::array<TableEntry, kIoDeviceOutputs> table_{};
  std::uint64_t table_mask_{};
  std::array<std::uint8_t, kIoDeviceOutputs> table_order_{};
  std::size_t table_count_{};
  /// Commands sent and not ended, oldest first (fixed capacity, C3).
  std::vector<Command> ring_;
  std::size_t ring_head_{};
  std::size_t ring_count_{};
  /// The next command's `seq`; none until numbering is known.
  std::optional<std::uint16_t> next_seq_;
  std::uint16_t next_id_{};
  std::optional<std::uint32_t> last_cycle_;
  /// Prepare or Recover: the next fresh sample restarts the numbering.
  bool renumber_{};
  /// The number a rewind went back to, until a sample shows `applied_seq`
  /// at or after it (numbered devices).
  std::optional<std::uint16_t> rewound_to_;
  std::uint16_t last_seq_errors_{};
  std::optional<std::int64_t> last_fresh_at_ns_;
  std::optional<std::int64_t> last_any_at_ns_;
  /// `FactsLocked` as last handed to the host's lane (OD-499 (57) F11).
  std::uint8_t reported_facts_{};
  IoAnomalyCounters counters_;
  /// The ROS callbacks' hand-off to the device tick (OD-498 (h)): its
  /// capacity is derived from the capabilities (C16); the lost peers are
  /// merged in one mask; `wake_` is set while a drain is due.
  IoInbox inbox_;
  std::atomic<std::uint64_t> lost_{};
  std::atomic<bool> wake_{};
  std::atomic<bool> overflowed_{};
  /// The item being applied (the one consumer's).
  IoInbound drained_;
  /// The current entry point's deferred work, and the time its ends carry.
  After *after_{};
  std::int64_t decided_at_ns_{};
};

/// Serial comparison of `uint16` sequence numbers (RFC 1982): `a` is after
/// `b` when `(a - b) mod 65536` is in 1..32767.
[[nodiscard]] constexpr bool io_seq_after(const std::uint16_t a, const std::uint16_t b) noexcept {
  const auto difference = static_cast<std::uint16_t>(a - b);
  return difference >= 1U && difference <= 32767U;
}

} // namespace manyforge::roboplan_backend
