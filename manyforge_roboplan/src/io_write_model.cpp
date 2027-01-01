// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0

#include <string>
#include <vector>
#include <manyforge_roboplan/io_write_model.hpp>

#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <algorithm>
#include <bit>
#include <chrono>
#include <utility>

namespace manyforge::roboplan_backend {

using core::ActionOutcome;

namespace {

[[nodiscard]] SetOutputResult failed(const std::string_view code, const core::ErrorReason reason,
                                     const ActionOutcome outcome = ActionOutcome::kFailed) {
  return {outcome, core::MakeError(code, reason)};
}

/// The device refused the write to a named output: the `io_signal` arm names
/// the output and its device code (D12 (a)). The cause stays lean (OD-547).
[[nodiscard]] SetOutputResult refused(const std::string_view component_id,
                                      const std::string_view signal_name,
                                      const std::int32_t vendor_code) {
  auto result = IoSignalFailed("io_output_source_rejected",
                               core::ErrorReason::output_refused_by_device, component_id,
                               signal_name);
  if (vendor_code != 0) result.error->details.Asio_signal()->vendor_code = std::to_string(vendor_code);
  core::SetCause(*result.error, core::MakeError("io_output_write_failed"));
  return result;
}

/// The device's own return code of a refused or unanswered write: the
/// `controller_call` arm's `vendor_return`.
[[nodiscard]] SetOutputResult vendor_failed(const std::string_view code,
                                            const std::optional<core::ErrorReason> reason,
                                            const std::optional<std::int32_t> vendor_code,
                                            const ActionOutcome outcome) {
  link::ErrorDetailsControllerCallT arm;
  arm.vendor_return = vendor_code;
  auto error = core::MakeError(code, std::move(arm));
  error.reason = reason;
  return {outcome, std::move(error)};
}

[[nodiscard]] constexpr std::uint64_t bit(const std::size_t index) noexcept {
  return std::uint64_t{1} << index;
}

[[nodiscard]] constexpr bool seq_at_or_before(const std::uint16_t a,
                                              const std::uint16_t b) noexcept {
  return a == b || io_seq_after(b, a);
}

[[nodiscard]] std::int64_t periods(const std::int64_t span_ns, const std::int64_t period_ns) {
  return (span_ns + period_ns - 1) / period_ns;
}

/// The commands one write's end rule can leave open: K cycles (at most one
/// command per device cycle) or the exchange time, plus a stale stream's
/// bound, twice over for timer jitter (C3: fixed at configuration). With
/// one command in flight per output, each open command holds an output of
/// its own: at most one per output. A sent-only command ends at its send.
/// (The constructor refuses capabilities this can't size.)
[[nodiscard]] std::int64_t command_capacity(const IoDeviceCapabilities &caps) {
  if (caps.evidence == IoAppliedEvidence::kSentOnly) return 1;
  if (caps.one_in_flight || caps.send_period_ns <= 0) return static_cast<std::int64_t>(kIoDeviceOutputs);
  const auto bound = caps.evidence == IoAppliedEvidence::kAppliedSequence
                         ? static_cast<std::int64_t>(caps.not_applied_cycles)
                         : periods(caps.exchange_time_ns, caps.send_period_ns);
  return 2 * (bound + periods(std::max<std::int64_t>(caps.stale_after_ns, 0), caps.send_period_ns) + 2);
}

/// The inbox's capacity (C16, derived at configuration): every call that
/// can be unanswered at once, and the samples of two stale bounds (a tick
/// that falls a whole stale bound behind has stalled; twice over for
/// bursts). A device without answers or a stream posts nothing.
[[nodiscard]] std::size_t inbox_size(const IoDeviceCapabilities &caps,
                                     const std::vector<IoBankSignal> &signals) {
  std::int64_t outputs = 0;
  for (const auto &signal : signals)
    if (signal.direction == core::IoSignalDirection::kOutput) ++outputs;
  std::int64_t capacity = 0;
  if (!caps.callback_delivery) return 1U;
  if (caps.evidence == IoAppliedEvidence::kCallAnswers ||
      caps.evidence == IoAppliedEvidence::kAnswerOnly)
    capacity += caps.one_in_flight ? outputs : command_capacity(caps) * outputs;
  if (caps.stream_period_ns > 0 && caps.stale_after_ns > 0)
    capacity += 2 * periods(caps.stale_after_ns, caps.stream_period_ns);
  return static_cast<std::size_t>(std::max<std::int64_t>(capacity, 1));
}

} // namespace

std::string_view to_string(const IoAnomaly anomaly) noexcept {
  switch (anomaly) {
  case IoAnomaly::kOutputOverwritten: return "output_overwritten";
  case IoAnomaly::kWrongIoSeqNumber: return "wrong_io_seq_number";
  case IoAnomaly::kOutputExternallySet: return "output_externally_set";
  }
  return "output_overwritten";
}

std::string_view to_string(const IoAnomalyReaction reaction) noexcept {
  switch (reaction) {
  case IoAnomalyReaction::kRecord: return "record";
  case IoAnomalyReaction::kAlarm: return "alarm";
  case IoAnomalyReaction::kFailNode: return "fail_node";
  }
  return "record";
}

IoAnomalyReaction IoAnomalyReactions::Of(const IoAnomaly anomaly) const noexcept {
  switch (anomaly) {
  case IoAnomaly::kOutputOverwritten: return output_overwritten;
  case IoAnomaly::kWrongIoSeqNumber: return wrong_io_seq_number;
  case IoAnomaly::kOutputExternallySet: return output_externally_set;
  }
  return IoAnomalyReaction::kRecord;
}

std::optional<IoAnomalyReaction> IoAnomalyOverrides::Of(const IoAnomaly anomaly) const noexcept {
  switch (anomaly) {
  case IoAnomaly::kOutputOverwritten: return output_overwritten;
  case IoAnomaly::kWrongIoSeqNumber: return wrong_io_seq_number;
  case IoAnomaly::kOutputExternallySet: return output_externally_set;
  }
  return std::nullopt;
}

IoAnomalyReactions io_anomaly_reactions_from_value(const content_identity::CanonicalValue &value) {
  if (!value.is_object()) throw core::ProblemError("anomaly_reactions", core::ProblemKind::wrong_type);
  IoAnomalyReactions reactions;
  for (const auto &[key, entry] : value.as_object()) {
    if (!entry.is_string())
      throw core::ProblemError("anomaly_reactions." + key, core::ProblemKind::wrong_type);
    const auto &word = entry.as_string();
    IoAnomalyReaction reaction{};
    if (word == "record")
      reaction = IoAnomalyReaction::kRecord;
    else if (word == "alarm")
      reaction = IoAnomalyReaction::kAlarm;
    else if (word == "fail_node")
      reaction = IoAnomalyReaction::kFailNode;
    else
      throw core::ProblemError("anomaly_reactions." + key, core::ProblemKind::mismatch);
    if (key == to_string(IoAnomaly::kOutputOverwritten)) {
      reactions.output_overwritten = reaction;
    } else if (key == to_string(IoAnomaly::kWrongIoSeqNumber)) {
      // Its writes fail anyway (§11.6).
      if (reaction == IoAnomalyReaction::kFailNode)
        throw core::ProblemError("anomaly_reactions.wrong_io_seq_number",
                                 core::ProblemKind::not_allowed);
      reactions.wrong_io_seq_number = reaction;
    } else if (key == to_string(IoAnomaly::kOutputExternallySet)) {
      reactions.output_externally_set = reaction;
    } else {
      throw core::ProblemError("anomaly_reactions." + key, core::ProblemKind::unknown_member);
    }
  }
  return reactions;
}

void IoWriteRequest::Add(const std::size_t signal, const bool value) {
  if (count_ == outputs_.size())
    throw core::ProblemError("outputs", core::ProblemKind::cardinality);
  outputs_[count_++] = Output{signal, 0U, value};
}

IoWriteModel::IoWriteModel(std::string component_id, std::vector<IoBankSignal> signals,
                           IoDeviceCapabilities capabilities, IoAnomalyReactions reactions,
                           core::IClock &clock, AnomalySink anomalies)
    : component_id_(std::move(component_id)), signals_(std::move(signals)),
      caps_(std::move(capabilities)), reactions_(reactions), clock_(clock),
      anomalies_(std::move(anomalies)), probe_(component_id_, signals_),
      tracker_(component_id_, signals_), inbox_(inbox_size(caps_, signals_)) {
  if (caps_.send_period_ns <= 0)
    throw core::ProblemError("capabilities.send_period_ns", core::ProblemKind::out_of_range);
  if (caps_.stale_after_ns < 0)
    throw core::ProblemError("capabilities.stale_after_ns", core::ProblemKind::out_of_range);
  if (caps_.command_numbering && caps_.evidence != IoAppliedEvidence::kAppliedSequence)
    throw core::ProblemError("capabilities.command_numbering", core::ProblemKind::mismatch);
  if (caps_.evidence == IoAppliedEvidence::kAppliedSequence && caps_.not_applied_cycles == 0U)
    throw core::ProblemError("capabilities.not_applied_cycles", core::ProblemKind::out_of_range);
  if ((caps_.evidence == IoAppliedEvidence::kCallAnswers ||
       caps_.evidence == IoAppliedEvidence::kReadBack) &&
      caps_.exchange_time_ns <= 0)
    throw core::ProblemError("capabilities.exchange_time_ns", core::ProblemKind::out_of_range);
  if (caps_.evidence == IoAppliedEvidence::kReadBack && caps_.stale_after_ns <= 0)
    throw core::ProblemError("capabilities.stale_after_ns", core::ProblemKind::out_of_range);
  if (caps_.stream_period_ns < 0)
    throw core::ProblemError("capabilities.stream_period_ns", core::ProblemKind::out_of_range);
  if ((caps_.evidence == IoAppliedEvidence::kAnswerOnly) != (caps_.answer_bound_ns > 0))
    throw core::ProblemError("capabilities.answer_bound_ns", core::ProblemKind::mismatch);
  if (reactions_.wrong_io_seq_number == IoAnomalyReaction::kFailNode)
    throw core::ProblemError("anomaly_reactions.wrong_io_seq_number",
                             core::ProblemKind::not_allowed);
  const auto capacity = command_capacity(caps_);
  if (capacity > static_cast<std::int64_t>(kIoMaxCommandsInFlight))
    throw core::ProblemError("capabilities.send_period_ns", core::ProblemKind::out_of_range);
  ring_.resize(static_cast<std::size_t>(capacity));
}

// ------------------------------------------------------------------ inbox

// At least two cells: with one, a cell freed and a cell written carry the
// same sequence, so a second push would overwrite an item not yet popped
// instead of reporting the ring full (found by OD-499 (51) (j)).
IoInbox::IoInbox(const std::size_t capacity)
    : cells_(std::make_unique<Cell[]>(std::bit_ceil(std::max<std::size_t>(capacity, 2U)))),
      mask_(std::bit_ceil(std::max<std::size_t>(capacity, 2U)) - 1U) {
  for (std::size_t index = 0U; index <= mask_; ++index)
    cells_[index].sequence.store(index, std::memory_order_relaxed);
}

bool IoInbox::Push(const IoInbound &item) noexcept {
  auto position = enqueue_.load(std::memory_order_relaxed);
  for (;;) {
    auto &cell = cells_[position & mask_];
    const auto sequence = cell.sequence.load(std::memory_order_acquire);
    const auto difference =
        static_cast<std::ptrdiff_t>(sequence) - static_cast<std::ptrdiff_t>(position);
    if (difference == 0) {
      if (enqueue_.compare_exchange_weak(position, position + 1U, std::memory_order_relaxed)) {
        cell.item = item;
        cell.sequence.store(position + 1U, std::memory_order_release);
        return true;
      }
    } else if (difference < 0) {
      return false;
    } else {
      position = enqueue_.load(std::memory_order_relaxed);
    }
  }
}

bool IoInbox::Pop(IoInbound &item) noexcept {
  const auto position = dequeue_.load(std::memory_order_relaxed);
  auto &cell = cells_[position & mask_];
  const auto sequence = cell.sequence.load(std::memory_order_acquire);
  if (static_cast<std::ptrdiff_t>(sequence) - static_cast<std::ptrdiff_t>(position + 1U) < 0)
    return false;
  item = cell.item;
  dequeue_.store(position + 1U, std::memory_order_relaxed);
  cell.sequence.store(position + mask_ + 1U, std::memory_order_release);
  return true;
}

bool IoWriteModel::PostObservation(const IoObservation &sample) noexcept {
  IoInbound item;
  item.kind = IoInbound::Kind::kObservation;
  item.sample = sample;
  // OD-499 (57) F11: the overflow latches the component's fault; the host's
  // lane reads it at once (lock-free).
  if (!inbox_.Push(item) && !overflowed_.exchange(true, std::memory_order_acq_rel))
    core::NotifyComponentChange();
  return !wake_.exchange(true, std::memory_order_seq_cst);
}

bool IoWriteModel::PostAnswer(const std::uint16_t seq, const std::uint8_t index,
                              const IoCallAnswer answer, const std::int32_t vendor_code,
                              const std::int64_t at_ns) noexcept {
  IoInbound item;
  item.kind = IoInbound::Kind::kAnswer;
  item.seq = seq;
  item.index = index;
  item.answer = answer;
  item.vendor_code = vendor_code;
  item.at_ns = at_ns;
  if (!inbox_.Push(item) && !overflowed_.exchange(true, std::memory_order_acq_rel))
    core::NotifyComponentChange();
  return !wake_.exchange(true, std::memory_order_seq_cst);
}

bool IoWriteModel::PostLinkLost(const std::uint64_t outputs) noexcept {
  lost_.fetch_or(outputs, std::memory_order_acq_rel);
  return !wake_.exchange(true, std::memory_order_seq_cst);
}

void IoWriteModel::Attach(IIoDeviceAdapter &adapter) {
  const std::lock_guard lock(mutex_);
  adapter_ = &adapter;
}

// ---------------------------------------------------------------- helpers

std::uint8_t IoWriteModel::FactsLocked() const {
  return static_cast<std::uint8_t>((table_count_ > 0U || ring_count_ > 0U ? 1U : 0U) |
                                   (tracker_.AnyUnknown() ? 2U : 0U));
}

void IoWriteModel::FlushLocked(std::unique_lock<std::mutex> &lock, After &after) {
  // OD-499 (57) F11: the host's lane runs when a fact its state reads
  // changed; an unchanged pass raises nothing.
  if (const auto facts = FactsLocked(); facts != reported_facts_) {
    reported_facts_ = facts;
    after.notify = true;
  }
  if (!after.arm && after.events == 0U && after.ended == 0U && !after.notify) return;
  const bool notify = std::exchange(after.notify, false);
  const bool arm = std::exchange(after.arm, false);
  const auto events = std::exchange(after.events, 0U);
  const auto ended = std::exchange(after.ended, 0U);
  auto *const adapter = adapter_;
  after_ = nullptr;
  lock.unlock();
  if (adapter != nullptr) {
    for (std::size_t nth = 0U; nth < ended; ++nth) adapter->Ended(after.record[nth]);
    if (arm) adapter->ArmTick();
  }
  if (events > 0U && anomalies_) anomalies_({after.event.data(), events});
  if (notify) core::NotifyComponentChange();
  lock.lock();
  after_ = &after;
}

void IoWriteModel::EventLocked(IoAnomalyEvent event) {
  if (after_ == nullptr || after_->events == after_->event.size()) return;
  after_->event[after_->events++] = event;
}

IoAnomalyReaction IoWriteModel::ReactionLocked(const IoWriteRequest &request,
                                               const IoAnomaly anomaly) const {
  return request.reactions.Of(anomaly).value_or(reactions_.Of(anomaly));
}

bool IoWriteModel::FreshLocked(const std::int64_t now_ns) const {
  if (caps_.stale_after_ns == 0) return true;
  return last_fresh_at_ns_ && now_ns - *last_fresh_at_ns_ <= caps_.stale_after_ns;
}

bool IoWriteModel::SendableLocked(const std::int64_t now_ns) const {
  return FreshLocked(now_ns) && (!caps_.command_numbering || next_seq_.has_value());
}

// --------------------------------------------------------- grouping table

void IoWriteModel::EnterLocked(IoWriteRequest &request, const std::size_t slot,
                               const std::int64_t now_ns) {
  auto &output = request.outputs_[slot];
  const auto index = output.index;
  if ((table_mask_ & bit(index)) != 0U) {
    // Last wins: the earlier write never reaches the device (§11.4).
    auto &entry = table_[index];
    auto &earlier = *entry.request;
    auto &lost = earlier.outputs_[entry.slot];
    const auto reaction = ReactionLocked(earlier, IoAnomaly::kOutputOverwritten);
    ++counters_.output_overwritten;
    EventLocked({IoAnomaly::kOutputOverwritten, reaction, lost.signal, lost.value, std::nullopt,
                 1U, 0U, 0U, now_ns});
    const auto at = std::find(table_order_.begin(), table_order_.begin() + table_count_, index);
    std::copy(at + 1, table_order_.begin() + table_count_, at);
    --table_count_;
    table_mask_ &= ~bit(index);
    lost.in_table = false;
    lost.fail = reaction == IoAnomalyReaction::kFailNode;
    EndOutputLocked(earlier, entry.slot, Verdict::kOverwritten);
  }
  table_[index] = TableEntry{&request, static_cast<std::uint8_t>(slot)};
  table_mask_ |= bit(index);
  table_order_[table_count_++] = index;
  output.in_table = true;
  output.verdict = Verdict::kOpen;
  output.fail = false;
}

void IoWriteModel::WithdrawLocked(IoWriteRequest &request) {
  // A Stop before the send removes the write (OD-330 (a)); nothing is retried.
  request.retries_left_ = 0U;
  if (PendingRetryLocked()) {
    decided_at_ns_ = clock_.now();
    RewindBankLocked(*next_seq_, &request);
    PopEndedLocked();
  }
  for (std::size_t slot = 0U; slot < request.count_; ++slot) {
    auto &output = request.outputs_[slot];
    if (!output.in_table) continue;
    const auto at =
        std::find(table_order_.begin(), table_order_.begin() + table_count_, output.index);
    std::copy(at + 1, table_order_.begin() + table_count_, at);
    --table_count_;
    table_mask_ &= ~bit(output.index);
    output.in_table = false;
    EndOutputLocked(request, slot, Verdict::kStopped);
  }
}

void IoWriteModel::EndTableLocked(const Verdict verdict) {
  const auto count = std::exchange(table_count_, 0U);
  table_mask_ = 0U;
  for (std::size_t nth = 0U; nth < count; ++nth) {
    const auto entry = table_[table_order_[nth]];
    entry.request->outputs_[entry.slot].in_table = false;
    EndOutputLocked(*entry.request, entry.slot, verdict);
  }
}

// ------------------------------------------------------------- write ends

void IoWriteModel::EndOutputLocked(IoWriteRequest &request, const std::size_t slot,
                                   const Verdict verdict) {
  request.outputs_[slot].verdict = verdict;
  if (request.outputs_[slot].fail) request.retries_left_ = 0U;
  if (--request.open_ > 0U) return;
  // Only unnumbered GPIO read-back retries return to grouping. Bank
  // retries stay in their original command until its final outcome.
  bool retry = caps_.evidence == IoAppliedEvidence::kReadBack && request.retries_left_ > 0U;
  bool not_applied = false;
  for (std::size_t one = 0U; one < request.count_ && retry; ++one) {
    const auto &output = request.outputs_[one];
    switch (output.verdict) {
    case Verdict::kNotApplied: not_applied = true; break;
    case Verdict::kSucceeded:
    case Verdict::kSentUnobserved: break;
    case Verdict::kOverwritten:
    case Verdict::kExternallySet: retry = !output.fail; break;
    default: retry = false; break;
    }
  }
  if (retry && not_applied && enabled_) {
    --request.retries_left_;
    const auto now = clock_.now();
    for (std::size_t one = 0U; one < request.count_; ++one) {
      auto &output = request.outputs_[one];
      if (output.verdict != Verdict::kNotApplied) continue;
      ++request.open_;
      if ((table_mask_ & bit(output.index)) != 0U) {
        // A newer write to the output already waits: it wins (§11.4).
        const auto reaction = ReactionLocked(request, IoAnomaly::kOutputOverwritten);
        ++counters_.output_overwritten;
        EventLocked({IoAnomaly::kOutputOverwritten, reaction, output.signal, output.value,
                     std::nullopt, 1U, 0U, 0U, now});
        output.fail = reaction == IoAnomalyReaction::kFailNode;
        --request.open_;
        output.verdict = Verdict::kOverwritten;
        continue;
      }
      EnterLocked(request, one, now);
    }
    if (request.open_ > 0U) {
      if (!armed_ && after_ != nullptr) {
        armed_ = true;
        after_->arm = true;
      }
      return;
    }
  }
  request.done_ = true;
  changed_.notify_all();
}

void IoWriteModel::EndSentLocked(Command &command, const std::size_t index, const Verdict verdict,
                                 const std::int32_t vendor_code,
                                 const IoWriteRequest::UnknownWhy why) {
  if ((command.open & bit(index)) == 0U) return;
  command.open &= ~bit(index);
  auto &request = *command.request[index];
  const auto slot = command.slot[index];
  auto &output = request.outputs_[slot];
  output.sent = false;
  output.vendor_code = vendor_code;
  output.unknown = why;
  IoBankTracker::End end = IoBankTracker::End::kDevice;
  if (verdict == Verdict::kSucceeded || verdict == Verdict::kSentUnobserved)
    end = IoBankTracker::End::kWritten;
  else if (verdict == Verdict::kExternallySet)
    end = IoBankTracker::End::kOutside;
  else if (verdict == Verdict::kUnknown)
    end = IoBankTracker::End::kUnknown;
  tracker_.Resolve(output.signal, end, output.value);
  // A newer write held behind this one (E5) may go now: the end arms the
  // tick, so no tick runs while a write only waits for its answer (B6).
  if (caps_.one_in_flight && (table_mask_ & bit(index)) != 0U && !armed_ && after_ != nullptr) {
    armed_ = true;
    after_->arm = true;
  }
  if (verdict == Verdict::kUnknown) {
    command.outcome = ActionOutcome::kUnknown;
  } else if (verdict != Verdict::kSucceeded && verdict != Verdict::kExternallySet &&
             verdict != Verdict::kSentUnobserved &&
             command.outcome == ActionOutcome::kSucceeded) {
    command.outcome = ActionOutcome::kFailed;
  }
  command.decided_at_ns = command.outcome == ActionOutcome::kUnknown
                              ? std::nullopt
                              : std::optional<std::int64_t>(decided_at_ns_);
  EndOutputLocked(request, slot, verdict);
}

void IoWriteModel::EndAllSentLocked(const Verdict verdict, const IoWriteRequest::UnknownWhy why) {
  for (std::size_t nth = 0U; nth < ring_count_; ++nth) {
    auto &command = CommandAt(nth);
    for (std::size_t index = 0U; index < kIoDeviceOutputs; ++index)
      if ((command.open & bit(index)) != 0U) EndSentLocked(command, index, verdict, 0, why);
  }
  PopEndedLocked();
}

// A rewind makes the existing ring's suffix eligible for transmission
// again. The next wire number is also the cursor into that suffix.
IoWriteModel::Command *IoWriteModel::PendingRetryLocked() {
  if (!next_seq_ || ring_count_ == 0U ||
      io_seq_after(*next_seq_, CommandAt(ring_count_ - 1U).seq))
    return nullptr;
  for (std::size_t nth = 0U; nth < ring_count_; ++nth) {
    auto &command = CommandAt(nth);
    if (command.open && command.seq == *next_seq_) return &command;
  }
  return nullptr;
}

void IoWriteModel::RewindBankLocked(const std::uint16_t expected, IoWriteRequest *stopped) {
  next_seq_ = expected;
  bool replay = enabled_;
  for (std::size_t nth = 0U; nth < ring_count_; ++nth) {
    auto &command = CommandAt(nth);
    if (!command.open || !seq_at_or_before(expected, command.seq)) continue;
    // The PLC cannot accept a suffix with a hole. Neither split a frame
    // nor repeat an output whose request has no retries left.
    for (auto mask = command.open; replay && mask; mask &= mask - 1U) {
      replay = command.request[std::countr_zero(mask)]->retries_left_ != 0U;
    }
    if (!replay) {
      // Sent and proven not applied, also when the component left enabled;
      // a write withdrawn by its Stop before its resend ends stopped.
      for (auto mask = command.open; mask; mask &= mask - 1U) {
        const auto index = std::countr_zero(mask);
        EndSentLocked(command, index,
                      command.request[index] == stopped ? Verdict::kStopped : Verdict::kNotApplied);
      }
    }
  }
  if (PendingRetryLocked() && !armed_) {
    armed_ = true;
    after_->arm = true;
  }
}

void IoWriteModel::PopEndedLocked() {
  while (ring_count_ > 0U && CommandAt(0U).open == 0U) {
    const auto &command = CommandAt(0U);
    if (after_ != nullptr && after_->ended < after_->record.size())
      after_->record[after_->ended++] =
          IoCommandRecord{command.seq, static_cast<std::size_t>(std::popcount(command.mask)),
                          command.sent_at_ns, command.decided_at_ns, command.outcome};
    ring_head_ = (ring_head_ + 1U) % ring_.size();
    --ring_count_;
  }
}

std::optional<std::int64_t> IoWriteModel::NextDeadlineLocked() const {
  std::optional<std::int64_t> deadline;
  if (caps_.stale_after_ns > 0 && last_fresh_at_ns_)
    deadline = *last_fresh_at_ns_ + caps_.stale_after_ns;
  if (caps_.answer_bound_ns > 0) {
    // Commands are sent in ring order: the oldest open one expires first.
    for (std::size_t nth = 0U; nth < ring_count_; ++nth) {
      const auto &command = ring_[(ring_head_ + nth) % ring_.size()];
      if (command.open == 0U) continue;
      const auto lost = command.sent_at_ns + caps_.answer_bound_ns;
      if (!deadline || lost < *deadline) deadline = lost;
      break;
    }
  }
  return deadline;
}

void IoWriteModel::ExpireLocked(const std::int64_t now_ns) {
  if (caps_.answer_bound_ns > 0) {
    // A call unanswered for the lost-peer bound: the server is lost; whether
    // the call took effect can't be known (OD-214, OD-495 (7)).
    for (std::size_t nth = 0U; nth < ring_count_; ++nth) {
      auto &command = CommandAt(nth);
      if (command.open == 0U || now_ns - command.sent_at_ns <= caps_.answer_bound_ns) continue;
      for (std::size_t index = 0U; index < kIoDeviceOutputs; ++index)
        EndSentLocked(command, index, Verdict::kUnknown, 0, IoWriteRequest::UnknownWhy::kNoAnswer);
    }
    PopEndedLocked();
  }
  if (FreshLocked(now_ns) || !last_fresh_at_ns_) return;
  // The stream went stale: whether sent writes took effect can't be known;
  // writes not sent can't be sent.
  EndAllSentLocked(Verdict::kUnknown, IoWriteRequest::UnknownWhy::kStale);
  EndTableLocked(Verdict::kNotSubmitted);
}

// ----------------------------------------------------------- entry points

void IoWriteModel::SetEnabled(const bool enabled) {
  After after;
  std::unique_lock lock(mutex_);
  after_ = &after;
  enabled_ = enabled;
  if (!enabled) {
    EndTableLocked(Verdict::kNotSubmitted);
    if (PendingRetryLocked()) {
      RewindBankLocked(*next_seq_);
      PopEndedLocked();
    }
  }
  FlushLocked(lock, after);
  after_ = nullptr;
}

void IoWriteModel::Restart() {
  After after;
  std::unique_lock lock(mutex_);
  after_ = &after;
  EndAllSentLocked(Verdict::kUnknown, IoWriteRequest::UnknownWhy::kPrepared);
  renumber_ = true;
  if (caps_.command_numbering) next_seq_.reset();
  rewound_to_.reset();
  // The items a full inbox lost end with the writes they concerned.
  overflowed_.store(false, std::memory_order_release);
  FlushLocked(lock, after);
  after_ = nullptr;
}

SetOutputResult IoWriteModel::Write(IoWriteRequest &request, const std::stop_token stop) {
  if (request.count_ == 0U)
    return failed("io_signal_unknown", core::ErrorReason::multi_output_write_empty);
  std::uint64_t named = 0U;
  for (std::size_t slot = 0U; slot < request.count_; ++slot) {
    auto &output = request.outputs_[slot];
    if (output.signal >= signals_.size() ||
        signals_[output.signal].direction != core::IoSignalDirection::kOutput)
      return failed("io_signal_unknown", core::ErrorReason::signal_not_output);
    output.index = static_cast<std::uint8_t>(signals_[output.signal].index);
    if ((named & bit(output.index)) != 0U)
      return IoSignalFailed("io_signal_unknown", core::ErrorReason::multi_output_write_duplicate,
                           component_id_, signals_[output.signal].name);
    named |= bit(output.index);
    output.sent = false;
    output.in_table = false;
    output.verdict = Verdict::kOpen;
    output.fail = false;
  }
  request.open_ = request.count_;
  request.stop_ = stop;
  request.retries_left_ = std::min<std::uint8_t>(request.automatic_retries, 10U);
  request.done_ = false;

  After after;
  std::unique_lock lock(mutex_);
  after_ = &after;
  const auto leave = [&] { after_ = nullptr; };
  const auto now = clock_.now();
  if (!enabled_) {
    leave();
    return failed("io_output_not_submitted", core::ErrorReason::output_component_not_enabled);
  }
  if (!SendableLocked(now)) {
    leave();
    return failed("io_output_not_submitted", core::ErrorReason::state_stream_not_arriving);
  }
  if (stop.stop_requested()) {
    leave();
    return failed("component_action_interrupted_by_stop",
                  core::ErrorReason::stop_before_output_sent);
  }
  for (std::size_t slot = 0U; slot < request.count_; ++slot) EnterLocked(request, slot, now);
  if (!armed_ && table_count_ > 0U) {
    armed_ = true;
    after.arm = true;
  }
  FlushLocked(lock, after);
  bool withdrawn = false;
  while (!request.done_) {
    // Other entry points ran while this writer waited.
    after_ = &after;
    if (!withdrawn && stop.stop_requested()) {
      withdrawn = true;
      WithdrawLocked(request);
      FlushLocked(lock, after);
      continue;
    }
    const auto deadline = NextDeadlineLocked();
    // A send gives a writer an earlier deadline (a call's lost-peer bound):
    // it wakes to wait for that one.
    const auto ready = [&] {
      if (request.done_ || (!withdrawn && stop.stop_requested())) return true;
      const auto next = NextDeadlineLocked();
      return next && (!deadline || *next < *deadline);
    };
    if (deadline) {
      // Wakes when the stream would be stale or a call's peer lost, to end
      // the writes then.
      const auto remaining = *deadline - clock_.now();
      if (remaining >= 0) {
        if (withdrawn)
          changed_.wait_for(lock, std::chrono::nanoseconds(remaining + 1), ready);
        else
          changed_.wait_for(lock, stop, std::chrono::nanoseconds(remaining + 1), ready);
      }
      after_ = &after;
      ExpireLocked(clock_.now());
      FlushLocked(lock, after);
    } else if (withdrawn) {
      changed_.wait(lock, ready);
    } else {
      changed_.wait(lock, stop, ready);
    }
  }
  leave();
  lock.unlock();
  return Result(request);
}

bool IoWriteModel::Tick() {
  After after;
  std::unique_lock lock(mutex_);
  after_ = &after;
  const auto finish = [&](const bool keep) {
    if (!keep) armed_ = false;
    FlushLocked(lock, after);
    after_ = nullptr;
    return keep;
  };
  auto *retry = PendingRetryLocked();
  if (!retry && table_count_ == 0U) return finish(false);
  const auto now = clock_.now();
  if (!enabled_ || !SendableLocked(now) || adapter_ == nullptr) {
    if (retry) ExpireLocked(now);
    EndTableLocked(Verdict::kNotSubmitted);
    return finish(false);
  }
  // The tick may win the lock before a writer woken by Stop.
  // Check before claiming any part of the frame. Use the writer's own
  // withdrawal, which leaves already dispatched outputs to their answers.
  if (retry) {
    for (auto mask = retry->open; mask; mask &= mask - 1U) {
      auto &request = *retry->request[std::countr_zero(mask)];
      if (!request.stop_.stop_requested()) continue;
      // This is the first frame awaiting replay. With one of its writes
      // withdrawn neither it nor the frames following it can be replayed.
      WithdrawLocked(request);
      retry = nullptr;
      break;
    }
  }
  if (!retry) {
    for (auto mask = table_mask_; mask; mask &= mask - 1U) {
      const auto index = std::countr_zero(mask);
      if ((table_mask_ & bit(index)) == 0U) continue;  // already withdrawn with its request
      auto &request = *table_[index].request;
      if (request.stop_.stop_requested()) WithdrawLocked(request);
    }
    if (table_count_ == 0U) return finish(false);
  }
  IoCommand message;
  const std::uint16_t seq = caps_.command_numbering ? *next_seq_ : next_id_;
  message.seq = seq;
  if (retry) {
    // Only numbered devices replay (`PendingRetryLocked` needs `next_seq_`,
    // kept only with command numbering): their wire is seq, mask and values,
    // one frame the device applies whole, so `order`/`count` stay empty.
    // Charge each request once, including a request owning several outputs
    // of this frame.
    for (auto mask = retry->open; mask; mask &= mask - 1U) {
      const auto index = std::countr_zero(mask);
      auto &request = *retry->request[index];
      if (std::none_of(request.outputs_.begin(), request.outputs_.begin() + retry->slot[index],
                       [](const auto &output) { return output.sent; }))
        --request.retries_left_;
    }
    message.mask = retry->mask;
    message.values = retry->values;
    retry->sent_at_ns = now;
    retry->sent_cycle = *last_cycle_;
  } else {
    // Every slot holds a command not ended: the writes wait for the next tick.
    if (ring_count_ == ring_.size()) return finish(true);
    // One command in flight per output: an output whose earlier write is
    // still open waits in the table (E5); the tick stops, and that write's
    // end arms it again (`EndSentLocked`).
    const std::uint64_t held = HeldLocked();
    if ((table_mask_ & ~held) == 0U) return finish(false);
    auto &command = CommandAt(ring_count_);
    command = Command{};
    std::size_t kept = 0U;
    for (std::size_t nth = 0U; nth < table_count_; ++nth) {
      const auto index = table_order_[nth];
      if ((held & bit(index)) != 0U) {
        table_order_[kept++] = index;
        continue;
      }
      const auto entry = table_[index];
      auto &output = entry.request->outputs_[entry.slot];
      output.in_table = false;
      output.sent = true;
      tracker_.Hold(output.signal);
      command.mask |= bit(index);
      if (output.value) command.values |= bit(index);
      command.request[index] = entry.request;
      command.slot[index] = entry.slot;
      message.order[message.count++] = index;
    }
    message.mask = command.mask;
    message.values = command.values;
    command.seq = seq;
    command.open = command.mask;
    command.sent_at_ns = now;
    command.sent_cycle = last_cycle_.value_or(0U);
    ++ring_count_;
    table_count_ = kept;
    table_mask_ &= held;
  }
  if (caps_.command_numbering)
    next_seq_ = static_cast<std::uint16_t>(seq + 1U);
  else
    ++next_id_;
  auto *const adapter = adapter_;
  after_ = nullptr;
  lock.unlock();
  const bool sent = adapter->Send(message);
  lock.lock();
  after_ = &after;
  decided_at_ns_ = clock_.now();
  // A writer waiting for a lost-peer deadline now has one.
  changed_.notify_all();
  if (sent && caps_.evidence == IoAppliedEvidence::kSentOnly) {
    // Nothing confirms it: sent, effect not observed (OD-495 (7)).
    for (std::size_t nth = 0U; nth < ring_count_; ++nth) {
      auto &published = CommandAt(nth);
      if (published.seq != seq || published.open == 0U) continue;
      for (std::size_t index = 0U; index < kIoDeviceOutputs; ++index)
        if ((published.open & bit(index)) != 0U)
          EndSentLocked(published, index, Verdict::kSentUnobserved);
    }
    PopEndedLocked();
  }
  if (!sent) {
    for (std::size_t nth = 0U; nth < ring_count_; ++nth) {
      auto &unsent = CommandAt(nth);
      // An unsent retry also breaks the remaining replay sequence.
      if (unsent.open == 0U || (unsent.seq != seq && !(retry && io_seq_after(unsent.seq, seq))))
        continue;
      for (std::size_t index = 0U; index < kIoDeviceOutputs; ++index)
        if ((unsent.open & bit(index)) != 0U) EndSentLocked(unsent, index, Verdict::kNotSubmitted);
    }
    PopEndedLocked();
    // The number was never used: the device still expects it.
    if (caps_.command_numbering && next_seq_ == static_cast<std::uint16_t>(seq + 1U))
      next_seq_ = seq;
  }
  return finish(PendingRetryLocked() || (table_mask_ & ~HeldLocked()) != 0U);
}

std::uint64_t IoWriteModel::HeldLocked() const {
  std::uint64_t held = 0U;
  if (caps_.one_in_flight)
    for (std::size_t nth = 0U; nth < ring_count_; ++nth)
      held |= ring_[(ring_head_ + nth) % ring_.size()].open;
  return held;
}

bool IoWriteModel::Armed() const {
  const std::lock_guard lock(mutex_);
  return armed_;
}

void IoWriteModel::OutsideLocked(Command &command, const std::size_t index,
                                 const IoObservation &sample) {
  const bool written = (command.values & bit(index)) != 0U;
  const bool read = (sample.outputs & bit(index)) != 0U;
  auto &request = *command.request[index];
  auto &output = request.outputs_[command.slot[index]];
  const auto reaction = ReactionLocked(request, IoAnomaly::kOutputExternallySet);
  ++counters_.output_externally_set;
  EventLocked({IoAnomaly::kOutputExternallySet, reaction, output.signal, written, read, 1U, 0U,
               0U, sample.received_at_ns});
  output.fail = reaction == IoAnomalyReaction::kFailNode;
  EndSentLocked(command, index, Verdict::kExternallySet);
}

void IoWriteModel::ConfirmLocked(Command &command, const IoObservation &sample,
                                 const std::uint64_t later_writes) {
  for (std::size_t index = 0U; index < kIoDeviceOutputs; ++index) {
    if ((command.open & bit(index)) == 0U) continue;
    if ((later_writes & bit(index)) != 0U) {
      // A later command of ours applied in the same sample wrote the output:
      // its refusal bit and read-back are that command's (OD-486).
      EndSentLocked(command, index, Verdict::kSucceeded);
    } else if ((sample.refused & bit(index)) != 0U) {
      EndSentLocked(command, index, Verdict::kRefused, sample.device_code[index]);
    } else {
      const bool read = (sample.outputs & bit(index)) != 0U;
      const bool written = (command.values & bit(index)) != 0U;
      if (read == written) {
        EndSentLocked(command, index, Verdict::kSucceeded);
        continue;
      }
      OutsideLocked(command, index, sample);
    }
  }
}

const std::vector<core::IoSignalUpdateDTO> &
IoWriteModel::OnObservation(const IoObservation &sample) {
  // A repeat reports nothing.
  static const std::vector<core::IoSignalUpdateDTO> kNone;
  After after;
  std::unique_lock lock(mutex_);
  after_ = &after;
  decided_at_ns_ = sample.received_at_ns;
  last_any_at_ns_ = sample.received_at_ns;
  const bool sequenced = caps_.evidence == IoAppliedEvidence::kAppliedSequence;
  bool first = false;
  if (sequenced) {
    // The same cycle again: the device didn't refresh its state.
    if (last_cycle_ && sample.cycle == *last_cycle_) {
      after_ = nullptr;
      return kNone;
    }
    // A cycle that goes back: the device restarted (a wrap of the 32-bit
    // counter reads the same way, harmlessly).
    const bool restart = last_cycle_ && sample.cycle < *last_cycle_;
    first = !last_cycle_ || restart || renumber_;
    renumber_ = false;
    if (restart) {
      EndAllSentLocked(Verdict::kUnknown, IoWriteRequest::UnknownWhy::kRestart);
      tracker_.NewEpoch();
    }
    last_cycle_ = sample.cycle;
  }
  // OD-499 (57) F11: the first fresh sample, or one after the stream went
  // stale, changes the component's freshness.
  if (!last_fresh_at_ns_ || !FreshLocked(sample.received_at_ns)) after.notify = true;
  last_fresh_at_ns_ = sample.received_at_ns;
  const auto result = tracker_.OnSample(sample.inputs, sample.outputs);
  // Raw outside changes while no write of ours is pending (OD-489).
  for (std::size_t index = 0U; index < kIoDeviceOutputs; ++index) {
    if ((result.outside_changes & bit(index)) == 0U) continue;
    const auto signal = tracker_.OutputAt(static_cast<int>(index));
    ++counters_.output_externally_set;
    // No write node to fail: `fail_node` records it (§11.6).
    auto reaction = reactions_.output_externally_set;
    if (reaction == IoAnomalyReaction::kFailNode) reaction = IoAnomalyReaction::kRecord;
    EventLocked({IoAnomaly::kOutputExternallySet, reaction, signal, std::nullopt,
                 (sample.outputs & bit(index)) != 0U, 1U, 0U, 0U, sample.received_at_ns});
  }
  if (sequenced && first) {
    // Numbering at Prepare and after a restart (§11.4).
    if (caps_.command_numbering) {
      next_seq_ = static_cast<std::uint16_t>(sample.applied_seq + 1U);
      last_seq_errors_ = sample.seq_errors;
      rewound_to_.reset();
    }
  } else if (sequenced) {
    // Applied: each command at or before `applied_seq`, newest first so an
    // older one knows which outputs a newer one wrote in the same sample.
    std::uint64_t later = 0U;
    for (std::size_t nth = ring_count_; nth-- > 0U;) {
      auto &command = CommandAt(nth);
      if (command.open == 0U || !seq_at_or_before(command.seq, sample.applied_seq)) continue;
      ConfirmLocked(command, sample, later);
      later |= command.mask;
    }
    // The device applied from the rewind's number on: the rewind is confirmed.
    if (rewound_to_ && seq_at_or_before(*rewound_to_, sample.applied_seq)) rewound_to_.reset();
    if (caps_.command_numbering && sample.seq_errors != last_seq_errors_) {
      // Rejected: every write sent from the expected number on was not
      // applied; the next command takes that number (§11.3, §11.4).
      const auto count = static_cast<std::uint16_t>(sample.seq_errors - last_seq_errors_);
      last_seq_errors_ = sample.seq_errors;
      counters_.wrong_io_seq_number += count;
      EventLocked({IoAnomaly::kWrongIoSeqNumber, reactions_.wrong_io_seq_number, std::nullopt,
                   std::nullopt, std::nullopt, count, sample.seq_error_expected,
                   sample.seq_error_received, sample.received_at_ns});
      // While a rewind to E is unconfirmed, a rejection expecting E is the
      // device's rejection of a frame sent before the rewind (each later
      // frame is rejected once): counted, nothing rewound or charged again.
      // A lost resend is caught by the K-cycle wait.
      if (rewound_to_ != sample.seq_error_expected) {
        RewindBankLocked(sample.seq_error_expected);
        rewound_to_ = sample.seq_error_expected;
      }
    }
    // A late original may have applied before the retry tick.
    if (next_seq_ && seq_at_or_before(*next_seq_, sample.applied_seq))
      next_seq_ = static_cast<std::uint16_t>(sample.applied_seq + 1U);
    for (std::size_t nth = 0U; nth < ring_count_; ++nth) {
      auto &command = CommandAt(nth);
      if (!command.open || (next_seq_ && seq_at_or_before(*next_seq_, command.seq)) ||
          sample.cycle - command.sent_cycle < caps_.not_applied_cycles)
        continue;
      if (caps_.command_numbering) {
        RewindBankLocked(static_cast<std::uint16_t>(sample.applied_seq + 1U));
        rewound_to_ = static_cast<std::uint16_t>(sample.applied_seq + 1U);
        break;
      }
      for (std::size_t index = 0U; index < kIoDeviceOutputs; ++index)
        EndSentLocked(command, index, Verdict::kNotApplied);
    }
  } else if (caps_.evidence == IoAppliedEvidence::kReadBack) {
    // The read-back decides (OD-495 (7)): a sample at or after the send
    // showing the value; not shown once the exchange time passed.
    for (std::size_t nth = 0U; nth < ring_count_; ++nth) {
      auto &command = CommandAt(nth);
      for (std::size_t index = 0U; index < kIoDeviceOutputs && command.open != 0U; ++index) {
        if ((command.open & bit(index)) == 0U) continue;
        const bool shown = ((sample.outputs ^ command.values) & bit(index)) == 0U;
        if (shown && sample.received_at_ns >= command.sent_at_ns)
          EndSentLocked(command, index, Verdict::kSucceeded);
        else if (sample.received_at_ns - command.sent_at_ns > caps_.exchange_time_ns)
          EndSentLocked(command, index, Verdict::kNotApplied);
      }
    }
  } else {
    // Only the controller's answer confirms application (trust the
    // controller): an unanswered call waits for its answer, which always
    // comes, a lost link or a stale stream. From the answer on, reports get
    // the exchange time to catch up; a read-back that differs after it is an
    // outside change.
    for (std::size_t nth = 0U; nth < ring_count_; ++nth) {
      auto &command = CommandAt(nth);
      const auto answered = command.open & command.answered;
      for (std::size_t index = 0U; index < kIoDeviceOutputs; ++index) {
        if ((answered & bit(index)) == 0U ||
            sample.received_at_ns < command.answered_at_ns[index])
          continue;
        if (((sample.outputs ^ command.values) & bit(index)) == 0U)
          EndSentLocked(command, index, Verdict::kSucceeded);
        else if (sample.received_at_ns - command.answered_at_ns[index] > caps_.exchange_time_ns)
          OutsideLocked(command, index, sample);
      }
    }
  }
  PopEndedLocked();
  FlushLocked(lock, after);
  after_ = nullptr;
  return tracker_.updates();
}

void IoWriteModel::OnCallAnswer(const std::uint16_t seq, const std::uint8_t index,
                                const IoCallAnswer answer, const std::int32_t vendor_code,
                                const std::optional<std::int64_t> at_ns) {
  if (index >= kIoDeviceOutputs) return;
  After after;
  std::unique_lock lock(mutex_);
  after_ = &after;
  // Stamped at receipt: a sample received after the answer confirms it.
  const auto now = at_ns.value_or(clock_.now());
  decided_at_ns_ = now;
  for (std::size_t nth = 0U; nth < ring_count_; ++nth) {
    auto &command = CommandAt(nth);
    if (command.seq != seq || (command.open & bit(index)) == 0U) continue;
    switch (answer) {
    case IoCallAnswer::kApplied:
      if (caps_.evidence == IoAppliedEvidence::kAnswerOnly) {
        // The answer is the only evidence (OD-495 (7)).
        EndSentLocked(command, index, Verdict::kSucceeded);
        break;
      }
      command.answered |= bit(index);
      command.answered_at_ns[index] = now;
      break;
    case IoCallAnswer::kUnknown:
      EndSentLocked(command, index, Verdict::kUnknown, vendor_code, IoWriteRequest::UnknownWhy::kNoAnswer);
      break;
    case IoCallAnswer::kRefused:
      EndSentLocked(command, index, Verdict::kRefused, vendor_code);
      break;
    case IoCallAnswer::kNotSent:
      EndSentLocked(command, index, Verdict::kNotSubmitted);
      break;
    }
    break;
  }
  PopEndedLocked();
  FlushLocked(lock, after);
  after_ = nullptr;
}

void IoWriteModel::OnLinkLost(const std::uint64_t outputs) {
  After after;
  std::unique_lock lock(mutex_);
  after_ = &after;
  decided_at_ns_ = clock_.now();
  for (std::size_t nth = 0U; nth < ring_count_; ++nth) {
    auto &command = CommandAt(nth);
    for (std::size_t index = 0U; index < kIoDeviceOutputs; ++index)
      if ((command.open & outputs & bit(index)) != 0U)
        EndSentLocked(command, index, Verdict::kUnknown, 0,
                      IoWriteRequest::UnknownWhy::kLinkLost);
  }
  PopEndedLocked();
  FlushLocked(lock, after);
  after_ = nullptr;
}

IoModelStatus IoWriteModel::Status(const std::int64_t now_ns) const {
  const std::lock_guard lock(mutex_);
  IoModelStatus status;
  status.fresh = last_fresh_at_ns_ && FreshLocked(now_ns);
  status.last_fresh_at_ns = last_fresh_at_ns_;
  status.last_any_at_ns = last_any_at_ns_;
  status.busy = table_count_ > 0U || ring_count_ > 0U;
  status.waiting = table_count_;
  status.unknown = tracker_.AnyUnknown();
  return status;
}

IoAnomalyCounters IoWriteModel::Counters() const {
  const std::lock_guard lock(mutex_);
  return counters_;
}

IoAnomalyCountersRead IoAnomalyCountersOf(const IoWriteModel &model) {
  const auto counters = model.Counters();
  IoAnomalyCountersRead read;
  read.output_overwritten = counters.output_overwritten;
  read.wrong_io_seq_number = counters.wrong_io_seq_number;
  read.output_externally_set = counters.output_externally_set;
  return read;
}

void IoWriteModel::ResetCounters() {
  const std::lock_guard lock(mutex_);
  counters_ = IoAnomalyCounters{};
}

// ----------------------------------------------------------------- result

SetOutputResult IoWriteModel::Result(const IoWriteRequest &request) const {
  // Read with no lock: the request ended, the model no longer touches it.
  // One result for the request (E3, E4): failed if any output failed,
  // unknown if any is unknown, otherwise succeeded (§11.4).
  const IoWriteRequest::Output *unknown = nullptr;
  bool superseded = false;
  bool unobserved = false;
  // The result names every refused output of the write that failed alike
  // (OD-557 (3)): the first in `signal_name`, all in `signal_names`.
  const auto names_all = [&](SetOutputResult result, const std::size_t first) {
    const auto verdict = request.outputs_[first].verdict;
    std::vector<std::string> names;
    for (std::size_t slot = first; slot < request.count_; ++slot) {
      const auto &output = request.outputs_[slot];
      if (output.verdict == verdict &&
          ((verdict != Verdict::kOverwritten && verdict != Verdict::kExternallySet) || output.fail)) {
        names.push_back(signals_[output.signal].name);
      }
    }
    if (names.size() > 1U) {
      result.error->details.Asio_signal()->signal_names = std::move(names);
    }
    return result;
  };
  for (std::size_t slot = 0U; slot < request.count_; ++slot) {
    const auto &output = request.outputs_[slot];
    const auto &name = signals_[output.signal].name;
    switch (output.verdict) {
    case Verdict::kOpen:
    case Verdict::kSucceeded: break;
    case Verdict::kSentUnobserved: unobserved = true; break;
    case Verdict::kOverwritten:
      if (output.fail)
        return names_all(IoSignalFailed("io_output_overwritten", std::nullopt, component_id_, name),
                         slot);
      superseded = true;
      break;
    case Verdict::kExternallySet:
      if (output.fail)
        return names_all(
            IoSignalFailed("io_output_externally_set", std::nullopt, component_id_, name), slot);
      break;
    case Verdict::kRefused:
      return names_all(refused(component_id_, name, output.vendor_code), slot);
    case Verdict::kNotApplied:
      return names_all(IoSignalFailed("io_output_not_applied", std::nullopt, component_id_, name),
                       slot);
    case Verdict::kNotSubmitted:
      return names_all(IoSignalFailed("io_output_not_submitted",
                                      core::ErrorReason::command_not_published, component_id_, name),
                       slot);
    case Verdict::kStopped:
      return failed("component_action_interrupted_by_stop",
                    core::ErrorReason::stop_before_output_sent);
    case Verdict::kUnknown:
      if (unknown == nullptr) unknown = &output;
      break;
    }
  }
  if (unknown != nullptr) {
    auto why = core::ErrorReason::state_stream_not_arriving;
    switch (unknown->unknown) {
    case IoWriteRequest::UnknownWhy::kStale: break;
    case IoWriteRequest::UnknownWhy::kRestart: why = core::ErrorReason::device_restarted; break;
    case IoWriteRequest::UnknownWhy::kPrepared: why = core::ErrorReason::device_prepared_again; break;
    case IoWriteRequest::UnknownWhy::kNoAnswer:
      why = caps_.evidence == IoAppliedEvidence::kCallAnswers
                ? core::ErrorReason::controller_confirmation_missing
                : core::ErrorReason::write_answer_missing;
      break;
    case IoWriteRequest::UnknownWhy::kLinkLost: why = core::ErrorReason::device_service_gone; break;
    }
    std::optional<std::int32_t> vendor;
    if (unknown->vendor_code != 0) vendor = unknown->vendor_code;
    return vendor_failed("io_output_acceptance_unknown", why, vendor, ActionOutcome::kUnknown);
  }
  SetOutputResult result{ActionOutcome::kSucceeded, std::nullopt};
  if (unobserved)
    result.detail = IoWriteDetail::kEffectNotObserved;
  if (superseded)
    result.detail = result.detail | IoWriteDetail::kSuperseded;
  return result;
}

} // namespace manyforge::roboplan_backend
