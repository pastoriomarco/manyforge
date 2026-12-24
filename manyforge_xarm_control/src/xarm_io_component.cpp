// Copyright 2026 Marco Pastorio
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <manyforge_xarm_control/xarm_io_component.hpp>

#include <manyforge_core/types/typed_error.hpp>

#include <algorithm>
#include <cmath>
#include <utility>

namespace manyforge::xarm_control {

using core::ActionOutcome;
using roboplan_backend::IoCallAnswer;
using roboplan_backend::SetOutputResult;

namespace {

constexpr std::string_view kStreamId = "io_states";

[[nodiscard]] std::int64_t period_ns(const double hz) {
  return static_cast<std::int64_t>(std::llround(1e9 / hz));
}

[[nodiscard]] std::vector<roboplan_backend::IoBankSignal>
bank_signals(const std::vector<XArmIoSignal> &signals) {
  std::vector<roboplan_backend::IoBankSignal> bank;
  for (const auto &signal : signals) {
    if (signal.pin < 0 || signal.pin > 15)
      throw core::ProblemError("signals[" + signal.name + "].pin", core::ProblemKind::out_of_range);
    bank.push_back({signal.name, signal.direction, signal.pin});
  }
  return bank;
}

[[nodiscard]] const XArmIoSettings &checked(const XArmIoSettings &settings) {
  if (!(settings.rate_hz > 0.0) || !(settings.tgpio_monitor_frequency_hz > 0.0))
    throw core::ProblemError("settings.rate_hz", core::ProblemKind::out_of_range);
  return settings;
}

} // namespace

std::int64_t xarm_io_confirmation_bound_ns(const XArmIoSettings &settings) {
  const auto publish = period_ns(settings.rate_hz);
  return 2 * (publish + period_ns(settings.tgpio_monitor_frequency_hz)) + publish;
}

std::int64_t xarm_io_stale_after_ns(const XArmIoSettings &settings) {
  return kXArmIoStalePeriods * period_ns(settings.rate_hz);
}

roboplan_backend::IoDeviceCapabilities xarm_io_capabilities(const XArmIoSettings &settings) {
  roboplan_backend::IoDeviceCapabilities caps;
  caps.send_period_ns = period_ns(checked(settings).rate_hz);
  caps.evidence = roboplan_backend::IoAppliedEvidence::kCallAnswers;
  caps.command_numbering = false;
  caps.exchange_time_ns = xarm_io_confirmation_bound_ns(settings);
  caps.stale_after_ns = xarm_io_stale_after_ns(settings);
  caps.stream_period_ns = period_ns(settings.rate_hz);
  return caps;
}

namespace {

[[nodiscard]] roboplan_backend::IoModelComponentConfig
xarm_component_config(const XArmIoComponentConfig &config) {
  roboplan_backend::IoModelComponentConfig made;
  made.component_id = config.component_id;
  made.signals = bank_signals(config.signals);
  made.capabilities = xarm_io_capabilities(config.settings);
  made.anomaly_reactions = config.anomaly_reactions;
  made.anomalies = config.anomalies;
  made.action_timeout = config.action_timeout;
  made.pause = config.pause;
  made.stream_id = std::string(kStreamId);
  made.multi_output = false;
  made.scheduler = config.scheduler;
  made.updates = config.updates;
  made.anomaly_records = config.anomaly_records;
  made.anomaly_changed = config.anomaly_changed;
  return made;
}

} // namespace

XArmIoComponent::XArmIoComponent(XArmIoComponentConfig config,
                                 std::shared_ptr<const IXArmDriver> driver,
                                 std::function<bool(std::int64_t)> owner_usable,
                                 core::IClock &clock, std::function<bool()> owner_arming)
    : IoModelComponent(xarm_component_config(config), clock), bank_(config.bank),
      signals_(std::move(config.signals)), driver_(std::move(driver)),
      owner_usable_(std::move(owner_usable)), owner_arming_(std::move(owner_arming)) {
  if (!driver_ || !owner_usable_)
    throw core::ProblemError("xarm_io.owner", core::ProblemKind::missing);
  for (auto &command : calls_) command.fill(-1);
}

bool XArmIoComponent::Owned(const XArmIoSignal &signal) const {
  return bank_ == XArmIoBank::kController &&
         signal.direction == core::IoSignalDirection::kOutput &&
         ((owned_.load(std::memory_order_acquire) >> signal.pin) & 1U) != 0U;
}

bool XArmIoComponent::ControllerOwned(const std::string &name) const {
  const auto found = model().Find(name);
  return found && Owned(signals_[*found]);
}

std::optional<SetOutputResult> XArmIoComponent::RefuseWrite(const std::size_t signal) const {
  if (!Owned(signals_[signal])) return std::nullopt;
  return SetOutputResult{ActionOutcome::kFailed, core::MakeError("io_output_controller_owned")};
}

bool XArmIoComponent::StaleIsFault(const std::int64_t now_ns) const {
  // Its own stream only while the owner is usable; otherwise the core shows
  // the member offline through its owner. The owner's arming pauses the
  // stream: no fault meanwhile (the stream still shows stale).
  return owner_usable_(now_ns) && !(owner_arming_ && owner_arming_());
}

void XArmIoComponent::OnIoStates(const XArmIoStatesSample &sample) {
  const bool tool = bank_ == XArmIoBank::kTool;
  roboplan_backend::IoObservation observation;
  observation.received_at_ns = sample.received_at_ns;
  observation.inputs = tool ? sample.tgpio_digital_inputs : sample.cgpio_digital_inputs;
  observation.outputs = tool ? sample.tgpio_digital_outputs : sample.cgpio_digital_outputs;
  // On the device tick: the updates, then the paced tick (one command per
  // stream period while writes wait).
  PostSample(observation);
}

void XArmIoComponent::OnGpioModuleStatus(const XArmGpioModuleStatus &status) {
  std::uint16_t owned = 0U;
  for (std::size_t pin = 0U; pin < status.output_functions.size(); ++pin)
    if (status.output_functions[pin] != 0) owned |= static_cast<std::uint16_t>(1U << pin);
  owned_.store(owned, std::memory_order_release);
}

bool XArmIoComponent::Send(const roboplan_backend::IoCommand &command) {
  // One call per output, in group order, none waiting: the driver node
  // serves them in arrival order (OD-490).
  const auto slot = command.seq % roboplan_backend::kIoMaxCommandsInFlight;
  std::array<std::uint8_t, roboplan_backend::kIoDeviceOutputs> unsent{};
  std::size_t unsent_count = 0U;
  bool any = false;
  for (std::size_t nth = 0U; nth < command.count; ++nth) {
    const auto pin = command.order[nth];
    const bool value = ((command.values >> pin) & 1U) != 0U;
    const auto request = driver_->SendDigitalOutput(
        bank_, pin, value,
        [weak = weak_from_this(), seq = command.seq, pin](const std::int32_t vendor_return) {
          if (const auto self = weak.lock())
            static_cast<XArmIoComponent &>(*self).OnAnswer(seq, pin, vendor_return);
        });
    if (!request) {
      unsent[unsent_count++] = pin;
      continue;
    }
    any = true;
    const std::lock_guard lock(calls_mutex_);
    calls_[slot][pin] = *request;
  }
  if (!any) return false;
  for (std::size_t nth = 0U; nth < unsent_count; ++nth)
    model().OnCallAnswer(command.seq, unsent[nth], IoCallAnswer::kNotSent);
  return true;
}

void XArmIoComponent::Ended(const roboplan_backend::IoCommandRecord &record) {
  std::array<std::int64_t, 16> requests{};
  {
    const std::lock_guard lock(calls_mutex_);
    auto &calls = calls_[record.seq % roboplan_backend::kIoMaxCommandsInFlight];
    requests = calls;
    calls.fill(-1);
  }
  // An answered request is no longer pending; this drops the others.
  for (const auto request : requests)
    if (request >= 0) driver_->ForgetDigitalOutput(bank_, request);
}

void XArmIoComponent::OnAnswer(const std::uint16_t seq, const std::uint8_t pin,
                               const std::int32_t vendor_return) {
  // `ret=1`: a controller error is present and the write still takes effect;
  // the error is the owner's fault.
  // The answer's ROS callback: handed to the device tick (OD-498 (h)).
  const bool applied = vendor_return == 0 || vendor_return == 1;
  const bool unknown = vendor_return == 3 || vendor_return == 8;
  const auto answer = applied ? IoCallAnswer::kApplied
                              : unknown ? IoCallAnswer::kUnknown : IoCallAnswer::kRefused;
  PostAnswer(seq, pin, answer, vendor_return);
}

} // namespace manyforge::xarm_control
