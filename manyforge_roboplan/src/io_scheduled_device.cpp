// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#include <manyforge_roboplan/io_scheduled_device.hpp>

#include <utility>

namespace manyforge::roboplan_backend {

IoScheduledDevice::IoScheduledDevice(std::string component_id, std::vector<IoBankSignal> signals,
                                     IoDeviceCapabilities capabilities,
                                     const IoAnomalyReactions reactions, core::IClock &clock,
                                     std::shared_ptr<core::IScheduler> scheduler,
                                     IoWriteModel::AnomalySink anomalies, const bool multi_output)
    : clock_(clock), multi_output_(multi_output),
      model_(std::move(component_id), std::move(signals), std::move(capabilities), reactions,
             clock, std::move(anomalies)),
      tick_(model_, clock, std::move(scheduler),
            [this](const std::vector<core::IoSignalUpdateDTO> &updates, const std::int64_t at_ns) {
              OnUpdates(updates, at_ns);
            }) {}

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
}

} // namespace manyforge::roboplan_backend
