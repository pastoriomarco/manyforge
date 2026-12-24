// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#include <manyforge_roboplan/io_loop_back_device.hpp>

#include <manyforge_core/types/typed_error.hpp>

#include <set>
#include <utility>

namespace manyforge::roboplan_backend {
namespace {

[[nodiscard]] std::vector<IoBankSignal> loop_back_signals(const std::vector<IoLoopBackOutput> &outputs) {
  if (outputs.empty() || outputs.size() > kIoDeviceOutputs)
    throw core::ProblemError("outputs", core::ProblemKind::cardinality);
  std::set<std::string, std::less<>> names;
  std::vector<IoBankSignal> signals;
  signals.reserve(outputs.size());
  for (const auto &output : outputs) {
    if (output.name.empty() || !output.write || !output.read || !names.insert(output.name).second)
      throw core::ProblemError("outputs[" + output.name + "]", core::ProblemKind::invalid_value);
    signals.push_back({output.name, core::IoSignalDirection::kOutput,
                       static_cast<int>(signals.size())});
  }
  return signals;
}

} // namespace

IoDeviceCapabilities io_loop_back_capabilities(const std::int64_t send_period_ns) {
  IoDeviceCapabilities caps;
  caps.send_period_ns = send_period_ns;
  caps.evidence = IoAppliedEvidence::kCallAnswers;
  caps.command_numbering = false;
  // Each command is answered and read back within its own send.
  caps.exchange_time_ns = send_period_ns;
  caps.stale_after_ns = 0;
  // Its answers and read-back are applied on its own tick, in `Send`.
  caps.callback_delivery = false;
  return caps;
}

std::shared_ptr<IoLoopBackDevice>
IoLoopBackDevice::Create(std::string component_id, std::vector<IoLoopBackOutput> outputs,
                         const std::int64_t send_period_ns, const IoAnomalyReactions reactions,
                         core::IClock &clock, std::shared_ptr<core::IScheduler> scheduler,
                         IoWriteModel::AnomalySink anomalies, IoAnomalyReporting reporting) {
  if (!(send_period_ns > 0) || !scheduler)
    throw core::ProblemError("loop_back", core::ProblemKind::missing);
  auto signals = loop_back_signals(outputs);
  auto device = std::make_shared<IoLoopBackDevice>(
      std::move(signals), std::move(component_id), std::move(outputs), send_period_ns, reactions,
      clock, std::move(scheduler), std::move(anomalies), std::move(reporting));
  // Enabling is the outputs' own gate: a write not taken is not submitted.
  device->Start();
  return device;
}

IoLoopBackDevice::IoLoopBackDevice(std::vector<IoBankSignal> signals, std::string component_id,
                                   std::vector<IoLoopBackOutput> outputs,
                                   const std::int64_t send_period_ns,
                                   const IoAnomalyReactions reactions, core::IClock &clock,
                                   std::shared_ptr<core::IScheduler> scheduler,
                                   IoWriteModel::AnomalySink anomalies,
                                   IoAnomalyReporting reporting)
    : IoScheduledDevice(std::move(component_id), std::move(signals),
                        io_loop_back_capabilities(send_period_ns), reactions, clock,
                        std::move(scheduler), std::move(anomalies), true, std::move(reporting)),
      outputs_(std::move(outputs)) {}

bool IoLoopBackDevice::Send(const IoCommand &command) {
  // In group order: each output's write, then its answer.
  for (std::size_t nth = 0U; nth < command.count; ++nth) {
    const auto index = command.order[nth];
    const bool value = (command.values & (std::uint64_t{1} << index)) != 0U;
    model().OnCallAnswer(command.seq, index,
                         outputs_[index].write(value) ? IoCallAnswer::kApplied
                                                      : IoCallAnswer::kNotSent);
  }
  // The read-back of every output: what each holds now.
  IoObservation sample;
  sample.received_at_ns = clock_.now();
  for (std::size_t index = 0U; index < outputs_.size(); ++index)
    if (outputs_[index].read().value_or(false)) sample.outputs |= std::uint64_t{1} << index;
  static_cast<void>(model().OnObservation(sample));
  return true;
}

} // namespace manyforge::roboplan_backend
