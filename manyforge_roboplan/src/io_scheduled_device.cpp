// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#include <manyforge_roboplan/io_scheduled_device.hpp>

#include <utility>

namespace manyforge::roboplan_backend {

IoScheduledDevice::IoScheduledDevice(std::string component_id, std::vector<IoBankSignal> signals,
                                     IoDeviceCapabilities capabilities,
                                     const IoAnomalyReactions reactions, core::IClock &clock,
                                     std::shared_ptr<core::IScheduler> scheduler,
                                     IoWriteModel::AnomalySink anomalies, const bool multi_output,
                                     IoAnomalyReporting reporting)
    : clock_(clock), multi_output_(multi_output), anomaly_component_id_(component_id),
      anomalies_(std::move(anomalies)), anomaly_changed_(std::move(reporting.changed)),
      model_(std::move(component_id), std::move(signals), std::move(capabilities), reactions,
             clock,
             [this](const std::span<const IoAnomalyEvent> events) { OnAnomalies(events); }),
      tick_(model_, clock, scheduler,
            [this](const std::vector<core::IoSignalUpdateDTO> &updates, const std::int64_t at_ns) {
              OnUpdates(updates, at_ns);
            }) {
  if (reporting.records && scheduler)
    reporter_.emplace(
        anomaly_component_id_, model_.signals(),
        // The record whole, once, to the host's sink (a Kernel journal row)
        // until the sink is detached.
        [this, sink = std::move(reporting.records)](const IoAnomalyRecord &record) {
          if (!anomaly_detached_.load()) sink(record);
        },
        std::move(scheduler), clock);
}

void IoScheduledDevice::OnAnomalies(const std::span<const IoAnomalyEvent> events) {
  if (anomalies_) anomalies_(events);
  if (reporter_) reporter_->Add(events, weak_from_this());
  if (anomaly_changed_) anomaly_changed_(anomaly_component_id_);
}

void IoScheduledDevice::Start() {
  model_.Attach(*this);
  model_.SetEnabled(true);
}

void IoScheduledDevice::ArmTick() { tick_.Arm(weak_from_this()); }

void IoScheduledDevice::Wake() { tick_.Wake(weak_from_this()); }

void IoScheduledDevice::Shutdown() {
  tick_.Shutdown();
  // Writes still waiting end not submitted; none is left waiting.
  model_.SetEnabled(false);
  OnShutdown();
  // The records still open end here, through the same sink (a no-op once
  // detached).
  if (reporter_) reporter_->FlushAll();
}

void IoScheduledDevice::DetachAnomalyRecords() {
  if (reporter_) reporter_->FlushAll();
  anomaly_detached_.store(true);
}

} // namespace manyforge::roboplan_backend
