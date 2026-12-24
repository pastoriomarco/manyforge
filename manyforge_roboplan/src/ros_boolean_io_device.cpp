// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#include <manyforge_roboplan/ros_boolean_io_device.hpp>

#include <cmath>
#include <map>
#include <set>
#include <utility>

#include <manyforge_core/types/typed_error.hpp>

namespace manyforge::roboplan_backend {
namespace {

[[nodiscard]] constexpr std::uint64_t bit(const std::size_t index) noexcept {
  return std::uint64_t{1} << index;
}

[[nodiscard]] std::vector<IoBankSignal> device_signals(const std::vector<RosBooleanIoOutput> &outputs) {
  if (outputs.empty() || outputs.size() > kIoDeviceOutputs)
    throw core::ProblemError("outputs", core::ProblemKind::cardinality);
  std::set<std::string, std::less<>> names;
  std::vector<IoBankSignal> signals;
  signals.reserve(outputs.size());
  for (const auto &output : outputs) {
    if (!output.provider || !names.insert(output.signal.name).second)
      throw core::ProblemError("outputs[" + output.signal.name + "]", core::ProblemKind::invalid_value);
    signals.push_back({output.signal.name, core::IoSignalDirection::kOutput,
                       static_cast<int>(signals.size())});
  }
  return signals;
}

} // namespace

IoDeviceCapabilities ros_service_io_capabilities(const std::int64_t lost_after_ns) {
  IoDeviceCapabilities caps;
  caps.send_period_ns = kRosBooleanSendPeriodNs;
  caps.evidence = IoAppliedEvidence::kAnswerOnly;
  caps.answer_bound_ns = lost_after_ns;
  // A SetBool server may serve calls out of order (E5).
  caps.one_in_flight = true;
  return caps;
}

IoDeviceCapabilities ros_gpio_io_capabilities() {
  IoDeviceCapabilities caps;
  caps.send_period_ns = kRosBooleanSendPeriodNs;
  caps.evidence = IoAppliedEvidence::kSentOnly;
  return caps;
}

IoDeviceCapabilities ros_gpio_read_back_capabilities(const double rate_hz) {
  if (!(rate_hz > 0.0) || rate_hz > 1000.0)
    throw core::ProblemError("state.rate_hz", core::ProblemKind::out_of_range);
  const auto period = static_cast<std::int64_t>(std::llround(1e9 / rate_hz));
  IoDeviceCapabilities caps;
  caps.send_period_ns = period;
  caps.evidence = IoAppliedEvidence::kReadBack;
  caps.exchange_time_ns = kRosGpioExchangePeriods * period;
  caps.stale_after_ns = kRosGpioStalePeriods * period;
  caps.stream_period_ns = period;
  return caps;
}

std::shared_ptr<RosBooleanIoDevice>
RosBooleanIoDevice::Create(std::string component_id, std::vector<RosBooleanIoOutput> outputs,
                           IoDeviceCapabilities capabilities, const IoAnomalyReactions reactions,
                           core::IClock &clock, std::shared_ptr<core::IScheduler> scheduler,
                           IoWriteModel::AnomalySink anomalies, RosGpioReadBackHost read_back,
                           IoAnomalyReporting reporting) {
  auto signals = device_signals(outputs);
  auto device = std::make_shared<RosBooleanIoDevice>(
      std::move(signals), std::move(component_id), std::move(outputs), std::move(capabilities),
      reactions, clock, std::move(scheduler), std::move(anomalies), std::move(read_back),
      std::move(reporting));
  // The outputs' gates refuse what their component doesn't admit.
  device->Start();
  device->Listen();
  return device;
}

RosBooleanIoDevice::RosBooleanIoDevice(std::vector<IoBankSignal> signals, std::string component_id,
                                       std::vector<RosBooleanIoOutput> outputs,
                                       IoDeviceCapabilities capabilities,
                                       const IoAnomalyReactions reactions, core::IClock &clock,
                                       std::shared_ptr<core::IScheduler> scheduler,
                                       IoWriteModel::AnomalySink anomalies,
                                       RosGpioReadBackHost read_back,
                                       IoAnomalyReporting reporting)
    : IoScheduledDevice(component_id, std::move(signals), std::move(capabilities), reactions,
                        clock, std::move(scheduler), std::move(anomalies), false,
                        std::move(reporting)),
      component_id_(std::move(component_id)), outputs_(std::move(outputs)),
      read_back_(std::move(read_back)) {
  call_.fill(-1);
  if ((read_back_.updates || read_back_.stream) &&
      model().capabilities().evidence != IoAppliedEvidence::kReadBack)
    throw core::ProblemError("read_back", core::ProblemKind::not_allowed);
  if (model().capabilities().evidence == IoAppliedEvidence::kReadBack) {
    const auto *first = std::get_if<RosGpioOutputAddress>(&outputs_.front().provider->address());
    for (const auto &output : outputs_) {
      const auto *gpio = std::get_if<RosGpioOutputAddress>(&output.provider->address());
      if (gpio == nullptr || !gpio->state || first == nullptr || gpio->topic != first->topic ||
          output.provider->gpio_topic() != outputs_.front().provider->gpio_topic())
        throw core::ProblemError("outputs[" + output.signal.name + "].state",
                                 core::ProblemKind::mismatch);
    }
    topic_ = outputs_.front().provider->gpio_topic();
  }
}

void RosBooleanIoDevice::Listen() {
  const std::weak_ptr<RosBooleanIoDevice> weak =
      std::static_pointer_cast<RosBooleanIoDevice>(shared_from_this());
  const auto evidence = model().capabilities().evidence;
  if (evidence == IoAppliedEvidence::kAnswerOnly) {
    // The server leaving the ROS graph: its sent writes end unknown at once.
    // One listener per service: the outputs of this component on it (one
    // service serves one component, OD-497 (32) B10).
    std::map<const RosBooleanOutputProvider *, std::uint64_t> services;
    for (std::size_t index = 0U; index < outputs_.size(); ++index)
      services[outputs_[index].provider.get()] |= bit(index);
    for (const auto &output : outputs_) {
      const auto found = services.find(output.provider.get());
      if (found == services.end()) continue;
      output.provider->SetServiceLost([weak, outputs = found->second] {
        if (const auto self = weak.lock(); self && self->model().PostLinkLost(outputs))
          self->Wake();
      });
      services.erase(found);
    }
  } else if (evidence == IoAppliedEvidence::kReadBack) {
    std::vector<RosGpioStateSelector> selectors;
    for (const auto &output : outputs_) {
      const auto &state = *std::get<RosGpioOutputAddress>(output.provider->address()).state;
      selectors.push_back({state.group, state.interface_name});
    }
    state_listener_ = RosBooleanOutputProvider::AddGpioStateListener(
        topic_, std::move(selectors), [weak](const std::uint64_t values, const std::uint64_t present) {
          if (const auto self = weak.lock()) self->OnState(values, present);
        });
  }
}

void RosBooleanIoDevice::OnShutdown() {
  if (model().capabilities().evidence == IoAppliedEvidence::kAnswerOnly)
    for (const auto &output : outputs_) output.provider->SetServiceLost({});
  if (state_listener_ != 0U) RosBooleanOutputProvider::RemoveGpioStateListener(topic_, state_listener_);
}

void RosBooleanIoDevice::OnState(const std::uint64_t values, const std::uint64_t present) {
  // A message without every linked interface is not a sample of this device.
  const auto all = outputs_.size() == kIoDeviceOutputs ? ~std::uint64_t{0}
                                                       : bit(outputs_.size()) - 1U;
  if ((present & all) != all) return;
  if (read_back_.stream) read_back_.stream->RecordArrival();
  IoObservation sample;
  sample.received_at_ns = clock_.now();
  sample.outputs = values & all;
  // The device tick applies it (OD-498 (h)).
  if (model().PostObservation(sample)) Wake();
}

void RosBooleanIoDevice::OnUpdates(const std::vector<core::IoSignalUpdateDTO> &updates,
                                   const std::int64_t at_ns) {
  // On the device tick, no lock held: the host's read-back of these
  // outputs, outside changes included (B7).
  if (read_back_.updates && !updates.empty()) read_back_.updates(component_id_, updates, at_ns);
}

bool RosBooleanIoDevice::Send(const IoCommand &command) {
  // One call or publish per output, in group order, none waiting.
  std::array<std::uint8_t, kIoDeviceOutputs> unsent{};
  std::size_t unsent_count = 0U;
  std::uint64_t unknown = 0U;
  bool any = false;
  const std::weak_ptr<RosBooleanIoDevice> weak =
      std::static_pointer_cast<RosBooleanIoDevice>(shared_from_this());
  for (std::size_t nth = 0U; nth < command.count; ++nth) {
    const auto index = command.order[nth];
    const bool value = (command.values & bit(index)) != 0U;
    const auto &output = outputs_[index];
    const auto sent = output.provider->Send(
        output.signal, value, [weak, seq = command.seq, index](const bool success) {
          // The answer's ROS callback: handed to the device tick (OD-498 (h)).
          if (const auto self = weak.lock();
              self && self->model().PostAnswer(
                          seq, index, success ? IoCallAnswer::kApplied : IoCallAnswer::kRefused, 0,
                          self->clock_.now()))
            self->Wake();
        });
    switch (sent.sent) {
    case RosOutputSent::kNotSent: unsent[unsent_count++] = index; continue;
    case RosOutputSent::kUnknown: unknown |= bit(index); break;
    case RosOutputSent::kSent:
      if (sent.request) {
        const std::lock_guard lock(calls_mutex_);
        call_seq_[index] = command.seq;
        call_[index] = *sent.request;
      }
      break;
    }
    any = true;
  }
  if (!any) return false;
  for (std::size_t nth = 0U; nth < unsent_count; ++nth)
    model().OnCallAnswer(command.seq, unsent[nth], IoCallAnswer::kNotSent);
  if (unknown != 0U) model().OnLinkLost(unknown);
  return true;
}

void RosBooleanIoDevice::Ended(const IoCommandRecord &record) {
  // Calls still pending for an ended command are dropped (answered ones are
  // no longer pending in the client).
  std::array<std::int64_t, kIoDeviceOutputs> forget{};
  forget.fill(-1);
  {
    const std::lock_guard lock(calls_mutex_);
    for (std::size_t index = 0U; index < outputs_.size(); ++index)
      if (call_[index] >= 0 && call_seq_[index] == record.seq) {
        forget[index] = call_[index];
        call_[index] = -1;
      }
  }
  for (std::size_t index = 0U; index < outputs_.size(); ++index)
    if (forget[index] >= 0) outputs_[index].provider->Forget(forget[index]);
}

} // namespace manyforge::roboplan_backend
