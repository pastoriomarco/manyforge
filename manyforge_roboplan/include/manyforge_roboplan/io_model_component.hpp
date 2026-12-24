// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <manyforge_core/ports/icomponent_adapter_port.hpp>
#include <manyforge_core/time/iclock.hpp>
#include <manyforge_core/time/ischeduler.hpp>
#include <manyforge_core/types/io_signal.hpp>
#include <manyforge_roboplan/io_anomaly_history.hpp>
#include <manyforge_roboplan/io_device_tick.hpp>
#include <manyforge_roboplan/io_output_writer.hpp>
#include <manyforge_roboplan/io_write_model.hpp>

namespace manyforge::roboplan_backend {

/// What a model-form I/O component declares besides its write model.
struct IoModelComponentConfig final {
  std::string component_id;
  std::vector<IoBankSignal> signals;
  IoDeviceCapabilities capabilities;
  /// The device's `anomaly_reactions` (§11.6) and where anomalies go.
  IoAnomalyReactions anomaly_reactions{};
  IoWriteModel::AnomalySink anomalies{};
  /// The host's sink for the merged anomaly records (one per anomaly and
  /// output per window, from a background flush): a Kernel journal row;
  /// unset: none are recorded.
  IoAnomalyRecordSink anomaly_records{};
  /// The device's counters changed (after every batch of anomaly events):
  /// the host's memory-only hand-off; unset: none.
  IoAnomalyChanged anomaly_changed{};
  /// Prepare, Recover and Enable wait this long for a stream that has not
  /// reported yet; a stale one is refused at once (OD-499 (51) (c)).
  std::chrono::nanoseconds action_timeout{};
  /// Between reads of that wait (production: 20 ms).
  std::function<void()> pause{};
  /// The state stream's id in `ComponentState::streams`.
  std::string stream_id;
  /// The reasons of the lifecycle refusal of a stream that is not arriving,
  /// of an unsupported action and of a write to an output the device does
  /// not declare (catalog tokens; the text is the catalog's). Unset: none.
  std::optional<core::ErrorReason> stream_missing_reason;
  std::optional<core::ErrorReason> action_unsupported_reason;
  std::optional<core::ErrorReason> signal_unknown_reason;
  /// The device applies several outputs in one command (OD-432): the bank.
  bool multi_output{};
  /// The host scheduler: the device tick's lane (OD-498 (h)).
  std::shared_ptr<core::IScheduler> scheduler;
  /// Where each sample's signal updates go (the host's I/O sink: the
  /// component, the updates, their receipt time); called on the device tick.
  std::function<void(const std::string &, const std::vector<core::IoSignalUpdateDTO> &,
                     std::int64_t)>
      updates;
};

/// The one model-form I/O component (AUDIT-050-E2E F10, OD-490): owns what
/// surrounds the I/O write model for every device adapter on a state stream
/// (the bank, the xArm): lifecycle, freshness, the stale fault, the paced
/// tick on stream samples and the write entry points. An adapter supplies
/// only "send this command" (`Send`, `Ended`) and "here is a sample"
/// (`PostSample`); a timer-paced adapter overrides `ArmTick` with
/// `ArmPacedTick`.
///
/// - The ROS callbacks (samples, call answers) only post to the model's
///   inbox and wake the device tick on the host scheduler, which applies
///   them, hands the updates to the host and, sample-paced, sends the next
///   command (OD-111, OD-498 (h)).
/// - Prepare, Recover, Enable: a stale stream is refused at once with
///   `fault_stream_stale`; a stream that has not reported yet is waited for
///   within the lifecycle command time (OD-499 (51) (c)); Prepare and
///   Recover restart the model.
/// - Health: a stale stream is `fault_stream_stale` while `StaleIsFault`; a
///   full inbox (C3) is `io_inbox_full` until Prepare or Recover
///   (OD-499 (51) (a)).
///
/// Made with `std::make_shared` (the device tick's runs hold it weakly).
class IoModelComponent : public core::IComponentAdapter,
                         public IIoOutputWriter,
                         protected IIoDeviceAdapter,
                         public std::enable_shared_from_this<IoModelComponent> {
public:
  /// Records still open end here, through the same sink.
  ~IoModelComponent() override;
  IoModelComponent(const IoModelComponent &) = delete;
  IoModelComponent &operator=(const IoModelComponent &) = delete;

  [[nodiscard]] core::ComponentState State(std::int64_t now_ns) const override;
  /// OD-499 (57) F11: a fresh stream goes stale just past its bound.
  [[nodiscard]] std::optional<std::int64_t> NextStateChangeAt(std::int64_t now_ns) const override;
  [[nodiscard]] core::ActionResult Run(core::ComponentAction action,
                                       std::stop_token stop) override;
  [[nodiscard]] std::vector<core::Capability> capabilities() const override;

  [[nodiscard]] SetOutputResult SetOutput(std::string_view name,
                                          std::variant<bool, double> value,
                                          std::stop_token stop,
                                          const IoWriteOptions &options = {}) override;
  /// OD-432: one command, one result; only where `multi_output`.
  [[nodiscard]] SetOutputResult SetOutputs(std::span<const OutputWrite> writes,
                                           std::stop_token stop,
                                           const IoWriteOptions &options = {}) override;

  void ResetAnomalyCounters() override { model_.ResetCounters(); }
  /// Posts the records still open, then detaches `anomaly_records`: the sink
  /// is never called after this returns (the destructor posts nothing then).
  void DetachAnomalyRecords() override;
  [[nodiscard]] std::optional<IoAnomalyCountersRead> AnomalyCounters() const override {
    return IoAnomalyCountersOf(model_);
  }

  [[nodiscard]] const std::string &component_id() const noexcept { return config_.component_id; }
  /// The device's write model (counters, events and the Program's requests).
  [[nodiscard]] IoWriteModel &model() noexcept { return model_; }
  [[nodiscard]] const IoWriteModel &model() const noexcept { return model_; }

protected:
  IoModelComponent(IoModelComponentConfig config, core::IClock &clock);

  /// From the stream's ROS callback: one sample, to the device tick. There
  /// its updates go to the host and, while writes wait and the adapter
  /// paces on samples (the default `ArmTick`), the next command is sent.
  void PostSample(const IoObservation &sample);
  /// From a call's ROS callback: its answer, received now, to the device
  /// tick.
  void PostAnswer(std::uint16_t seq, std::uint8_t index, IoCallAnswer answer,
                  std::int32_t vendor_code);
  /// Pacing on stream samples: the next sample ticks the model.
  void ArmTick() override;
  /// Pacing on the device tick's own send period (the bank).
  void ArmPacedTick();

  /// Whether a stale stream is a fault now (default: always once prepared).
  [[nodiscard]] virtual bool StaleIsFault(std::int64_t now_ns) const;
  /// The stale fault's reason (default: none).
  [[nodiscard]] virtual std::optional<core::ErrorReason> StaleReason(const IoModelStatus &status,
                                                                     std::int64_t now_ns) const;
  /// A refusal of a write to `signal` before it enters the model (default:
  /// none).
  [[nodiscard]] virtual std::optional<SetOutputResult> RefuseWrite(std::size_t signal) const;

  const IoModelComponentConfig config_;
  core::IClock &clock_;

private:
  /// A digital output of the model, or the refusal.
  [[nodiscard]] std::variant<std::size_t, SetOutputResult>
  OutputIndex(std::string_view name, const std::variant<bool, double> &value) const;
  /// On the device tick: one drained sample.
  void OnDrainedSample(const std::vector<core::IoSignalUpdateDTO> &updates, std::int64_t at_ns);

  /// The anomalies' History records (set with `anomaly_records` and a
  /// scheduler); the model's sink feeds it.
  std::optional<IoAnomalyReporter> reporter_;
  /// Set once at host shutdown, after the component's background work ended.
  std::atomic<bool> anomaly_detached_{false};
  IoWriteModel model_;
  IoDeviceTick tick_;
  std::atomic<core::ComponentLifecycle> lifecycle_{core::ComponentLifecycle::kNotPrepared};
  /// Writes wait: the next sample ticks the model (sample pacing).
  std::atomic<bool> sample_tick_{};
  /// Leaf lock of the stale and overflow faults' starts (`State` only).
  mutable std::mutex stale_mutex_;
  mutable std::optional<std::int64_t> stale_since_;
  mutable std::optional<std::int64_t> overflow_since_;
};

} // namespace manyforge::roboplan_backend
