// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <manyforge_core/time/iclock.hpp>
#include <manyforge_core/time/ischeduler.hpp>
#include <manyforge_roboplan/io_scheduled_device.hpp>

namespace manyforge::roboplan_backend {

/// The loop-back's own send period, for Mock outputs without a real device
/// (OD-496 (16)): 10 ms.
inline constexpr std::int64_t kIoLoopBackSendPeriodNs = 10'000'000;

/// One output of a loop-back device: its name, the in-memory write (true:
/// taken) and the read-back of the value it holds now.
struct IoLoopBackOutput final {
  std::string name;
  std::function<bool(bool value)> write;
  std::function<std::optional<bool>()> read;
};

/// The loop-back adapter's declaration (docs/reference/IO_ARCHITECTURE.md, "The I/O model"): the real
/// device's send period (OD-494 (9)) or its own (OD-496 (16)), the
/// read-back as the evidence, no numbering, one send period as the exchange
/// time, never stale (no stream).
[[nodiscard]] IoDeviceCapabilities io_loop_back_capabilities(std::int64_t send_period_ns);

/// The host's Mock I/O as an I/O device (OD-490, OD-494 (9), OD-496 (16)):
/// a device's Mock outputs on the Mock and Isaac lanes, behind the same I/O
/// write model as a real device, paced at the real device's send period
/// (a model-form device) or at the loop-back's own period (Mock-only outputs)
/// so that grouping, overwrites, results and anomalies are alike on every
/// lane.
///
/// Each send writes the command's outputs in memory in group order and
/// answers each one (an output whose write is not taken, e.g. its component
/// is not enabled, is not submitted), then hands the model the read-back of
/// every output. Up to 64 outputs, indexed by their order here.
class IoLoopBackDevice final : public IoScheduledDevice {
public:
  /// Throws `core::ProblemError` for no or more than 64 outputs, a
  /// repeated name or a send period that is not positive.
  [[nodiscard]] static std::shared_ptr<IoLoopBackDevice>
  Create(std::string component_id, std::vector<IoLoopBackOutput> outputs,
         std::int64_t send_period_ns, IoAnomalyReactions reactions, core::IClock &clock,
         std::shared_ptr<core::IScheduler> scheduler, IoWriteModel::AnomalySink anomalies = {},
         IoAnomalyReporting reporting = {});

  IoLoopBackDevice(std::vector<IoBankSignal> signals, std::string component_id,
                   std::vector<IoLoopBackOutput> outputs, std::int64_t send_period_ns,
                   IoAnomalyReactions reactions, core::IClock &clock,
                   std::shared_ptr<core::IScheduler> scheduler,
                   IoWriteModel::AnomalySink anomalies, IoAnomalyReporting reporting = {});

  [[nodiscard]] bool Send(const IoCommand &command) override;

private:
  std::vector<IoLoopBackOutput> outputs_;
};

} // namespace manyforge::roboplan_backend
