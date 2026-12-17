// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <manyforge_core/time/iclock.hpp>
#include <manyforge_core/time/ischeduler.hpp>
#include <manyforge_roboplan/io_anomaly_history.hpp>
#include <manyforge_roboplan/io_device_tick.hpp>
#include <manyforge_roboplan/io_write_model.hpp>

namespace manyforge::roboplan_backend {

/// A model-form I/O device of the host's own I/O outputs, which has no state
/// stream of its own to pace it (the Mock loop-back, the ROS boolean outputs;
/// OD-490, AUDIT-050-E2E F10): it owns its I/O write model, and its paced
/// tick runs on the host scheduler, armed only while writes wait to be sent
/// (E6, E7): a write held behind its output's open call doesn't keep it
/// running; that call's end arms it again (OD-497 (32) B6). Its ROS
/// callbacks post to the model's inbox and `Wake` the device tick, which
/// applies them (OD-498 (h)).
/// Its anomalies reach the host as a model-form component's do: merged
/// records through the reporting's sink on the scheduler's background lane,
/// and the counters-changed hand-off after every batch (OD-579).
/// An adapter supplies `Send` (and `Ended`). Made with `std::make_shared`;
/// call `Start` once after construction.
class IoScheduledDevice : public IIoDeviceAdapter,
                          public std::enable_shared_from_this<IoScheduledDevice> {
public:
  IoScheduledDevice(const IoScheduledDevice &) = delete;
  IoScheduledDevice &operator=(const IoScheduledDevice &) = delete;

  [[nodiscard]] IoWriteModel &model() noexcept { return model_; }
  /// Several outputs in one command, applied together (OD-432).
  [[nodiscard]] bool multi_output() const noexcept { return multi_output_; }

  void ArmTick() final;

  /// No further sends: a tick already scheduled does nothing, and writes
  /// still waiting end `io_output_not_submitted`; the anomaly records still
  /// open are posted. Call with no lock held.
  void Shutdown();

  /// At host shutdown, after the scheduler is drained: posts the open anomaly
  /// records, then detaches the record sink (nothing posts after this).
  void DetachAnomalyRecords();

protected:
  IoScheduledDevice(std::string component_id, std::vector<IoBankSignal> signals,
                    IoDeviceCapabilities capabilities, IoAnomalyReactions reactions,
                    core::IClock &clock, std::shared_ptr<core::IScheduler> scheduler,
                    IoWriteModel::AnomalySink anomalies, bool multi_output,
                    IoAnomalyReporting reporting = {});
  /// Attaches the model and opens it; the device's own gates (the outputs'
  /// enable) refuse what can't be sent.
  void Start();
  /// Releases what the adapter holds (listeners), after the last send.
  virtual void OnShutdown() {}
  /// After a post to the model's inbox returned true (a ROS callback): the
  /// device tick drains it at once. No lock; never waits.
  void Wake();
  /// One drained sample's signal updates (a read-back device hands them to
  /// the host); no lock held.
  virtual void OnUpdates(const std::vector<core::IoSignalUpdateDTO> &updates,
                         std::int64_t at_ns) {
    static_cast<void>(updates);
    static_cast<void>(at_ns);
  }

  core::IClock &clock_;

private:
  /// The model's anomaly sink: the given one, the record merger and the
  /// counters-changed hand-off. Memory only; called with no model lock held.
  void OnAnomalies(std::span<const IoAnomalyEvent> events);

  const bool multi_output_;
  const std::string anomaly_component_id_;
  const IoWriteModel::AnomalySink anomalies_;
  const IoAnomalyChanged anomaly_changed_;
  std::atomic<bool> anomaly_detached_{false};
  IoWriteModel model_;
  IoDeviceTick tick_;
  std::optional<IoAnomalyReporter> reporter_;
};

} // namespace manyforge::roboplan_backend
