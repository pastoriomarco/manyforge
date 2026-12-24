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

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <manyforge_core/ports/icomponent_adapter_port.hpp>
#include <manyforge_core/time/iclock.hpp>
#include <manyforge_core/types/io_signal.hpp>
#include <manyforge_roboplan/io_model_component.hpp>
#include <manyforge_roboplan/io_output_writer.hpp>
#include <manyforge_roboplan/io_anomaly_history.hpp>
#include <manyforge_roboplan/io_write_model.hpp>
#include <manyforge_xarm_control/contract.hpp>

namespace manyforge::xarm_control {

/// One I/O signal an I/O member's model declares (its row's `inputs` and
/// `outputs`): only declared signals are offered, since the controller
/// answers `ret=0` even to writes on outputs that don't exist.
struct XArmIoSignal final {
  /// The signal's name in its I/O component (e.g. `CO1`, `TO0`).
  std::string name;
  core::IoSignalDirection direction{core::IoSignalDirection::kInput};
  /// Its bit in the bank's digital word, and the `ionum` of a write (CI/CO
  /// 0-7, DI/DO 8-15; TI/TO 0-4).
  int pin{};
};

/// The `xarm_io_states` settings (`vendor/manyforge_settings.yaml`, `io_states`).
struct XArmIoSettings final {
  /// The driver's publish rate of `xarm_io_states`.
  double rate_hz{100.0};
  /// The controller's tool monitoring frequency (`set_tgpio_monitor_params`).
  double tgpio_monitor_frequency_hz{100.0};
};

/// Publish periods without a sample after which the stream is stale.
inline constexpr std::int64_t kXArmIoStalePeriods = 10;

/// The stream's stale bound, computed from the settings: ten publish periods
/// (100 ms at 100 Hz).
[[nodiscard]] std::int64_t xarm_io_stale_after_ns(const XArmIoSettings &settings);

/// The normal exchange time: the report lag allowed after an output call's
/// answer before a differing read-back is an outside change, computed from
/// the settings: 2 × (publish period + tool monitoring period) + one publish
/// period (50 ms at 100 Hz / 100 Hz).
[[nodiscard]] std::int64_t xarm_io_confirmation_bound_ns(const XArmIoSettings &settings);

/// What the xArm adapter declares to the I/O write model (§11.0): one
/// stream period per command, the controller answer as evidence,
/// no numbering, the exchange time above, the stream's stale bound, refusals
/// keyed `ret`.
[[nodiscard]] roboplan_backend::IoDeviceCapabilities
xarm_io_capabilities(const XArmIoSettings &settings);

/// One `xarm_msgs/IOStates` sample's digital words, stamped at receipt.
struct XArmIoStatesSample final {
  std::uint16_t cgpio_digital_inputs{};
  std::uint16_t cgpio_digital_outputs{};
  std::uint16_t tgpio_digital_inputs{};
  std::uint16_t tgpio_digital_outputs{};
  std::int64_t received_at_ns{};
};

/// The GPIO module's health and pin configuration from the rich report
/// (`xarm_cgpio_states`, `xarm_msgs/CIOState`).
struct XArmGpioModuleStatus final {
  /// 0 normal, 1 wrong, 6 communication failure.
  int state{};
  /// 0 normal, otherwise the module's error code.
  int code{};
  /// `output_conf`: each controller output's function (0 = general output).
  std::array<int, 16> output_functions{};
};

struct XArmIoComponentConfig final {
  /// The I/O member's component id.
  std::string component_id;
  XArmIoBank bank{XArmIoBank::kController};
  std::vector<XArmIoSignal> signals;
  XArmIoSettings settings;
  /// The component's lifecycle command timeout: Prepare, Recover and Enable
  /// wait this long for an `xarm_io_states` stream that has not reported yet
  /// (none: no wait); a stale one is refused at once (OD-499 (51) (c)).
  std::chrono::nanoseconds action_timeout{};
  /// Between reads of that wait (production: 20 ms, as the arm).
  std::function<void()> pause{};
  /// The device's anomaly reactions (`anomaly_reactions`, §11.6).
  roboplan_backend::IoAnomalyReactions anomaly_reactions{};
  /// Each anomaly, for its History record and alarm (§11.6).
  roboplan_backend::IoWriteModel::AnomalySink anomalies{};
  /// The host scheduler (the device tick's lane, OD-498 (h)) and the host's
  /// I/O sink (each sample's updates of this member, one acquisition).
  std::shared_ptr<core::IScheduler> scheduler{};
  std::function<void(const std::string &, const std::vector<core::IoSignalUpdateDTO> &,
                     std::int64_t)>
      updates{};
  /// The host's History sink of the merged anomaly records, as
  /// `IoModelComponentConfig::anomaly_records`.
  roboplan_backend::IoAnomalyRecordSink anomaly_records{};
  /// The counters changed hand-off, as `IoModelComponentConfig::anomaly_changed`.
  roboplan_backend::IoAnomalyChanged anomaly_changed{};
};

/// An I/O member of an xArm robot controller (controller I/O or tool I/O),
/// on the pushed `xarm_io_states` stream its owner subscribes to: the xArm
/// adapter of the I/O write model (docs/reference/IO_ARCHITECTURE.md, "The I/O model", OD-490) on the
/// one model-form component.
///
/// - Reading: each stream sample gives the bank's inputs (source `device`)
///   and the outputs' read-back to the model.
/// - Writing: the model groups and paces the writes; each sample while
///   writes wait sends one command, one SDK call per output in group order
///   on the owner's driver, without waiting. Returns 0 and 1 mean applied.
///   A call waits for its answer (the SDK call always returns). A read-back
///   still differing the exchange time after the answer is an outside
///   change. SDK transport errors 3 and 8, or a stale stream, leave the
///   outcome unknown. Other refusals carry the SDK code.
/// - A controller output with a controller function is read-only; a write is
///   refused before it enters the model (`io_output_controller_owned`).
/// - Outputs are digital, so a number is refused (`io_signal_type_mismatch`);
///   one write sets one output (several in one command can't be atomic).
/// - Health: a stale stream is `fault_stream_stale` while the owner is usable
///   (prepared, connected, not deliberately offline) and its arming isn't
///   running (that pauses the stream); controller errors (C33,
///   C19, the GPIO module's) are the owner's faults.
/// - The stream's and the calls' ROS callbacks only hand their sample or
///   answer to the device tick (OD-111, OD-498 (h)); the pin configuration
///   is one atomic word.
///
/// Made with `std::make_shared` (the calls' answers hold it weakly).
class XArmIoComponent final : public roboplan_backend::IoModelComponent {
public:
  /// `owner_usable`: whether the owner is usable now (its stream is then
  /// expected). `owner_arming`: whether the owner's arming runs now
  /// (`XArmOwnerAdapter::Arming`; empty: never).
  XArmIoComponent(XArmIoComponentConfig config, std::shared_ptr<const IXArmDriver> driver,
                  std::function<bool(std::int64_t now_ns)> owner_usable, core::IClock &clock,
                  std::function<bool()> owner_arming = {});

  /// From the stream's callback: one sample, to the device tick. There the
  /// updates of every declared signal of this component go to the host's
  /// I/O sink (one acquisition) and, while writes wait, the next command is
  /// sent (the paced tick).
  void OnIoStates(const XArmIoStatesSample &sample);
  /// One rich report's pin configuration (controller-owned outputs); no
  /// lock.
  void OnGpioModuleStatus(const XArmGpioModuleStatus &status);

  /// Whether an output is controller-owned now (from the latest pin
  /// configuration); tool outputs never are.
  [[nodiscard]] bool ControllerOwned(const std::string &name) const;

private:
  [[nodiscard]] bool Send(const roboplan_backend::IoCommand &command) override;
  void Ended(const roboplan_backend::IoCommandRecord &record) override;
  [[nodiscard]] bool StaleIsFault(std::int64_t now_ns) const override;
  [[nodiscard]] std::optional<roboplan_backend::SetOutputResult>
  RefuseWrite(std::size_t signal) const override;
  void OnAnswer(std::uint16_t seq, std::uint8_t pin, std::int32_t vendor_return);
  [[nodiscard]] bool Owned(const XArmIoSignal &signal) const;

  const XArmIoBank bank_;
  const std::vector<XArmIoSignal> signals_;
  const std::shared_ptr<const IXArmDriver> driver_;
  const std::function<bool(std::int64_t)> owner_usable_;
  const std::function<bool()> owner_arming_;
  /// The controller outputs with a controller function (bit = pin), from
  /// the latest pin configuration; none before the first.
  std::atomic<std::uint16_t> owned_{};
  /// Leaf lock of the calls' request ids, per command (`seq` modulo the
  /// model's command bound: the open commands are consecutive) and pin;
  /// -1: none. A command's end drops its unanswered requests.
  std::mutex calls_mutex_;
  std::array<std::array<std::int64_t, 16>, roboplan_backend::kIoMaxCommandsInFlight> calls_{};
};

} // namespace manyforge::xarm_control
