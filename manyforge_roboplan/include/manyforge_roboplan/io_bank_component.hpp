// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/ports/icomponent_adapter_port.hpp>
#include <manyforge_core/time/iclock.hpp>
#include <manyforge_core/types/io_signal.hpp>
#include <manyforge_roboplan/io_bank_tracker.hpp>
#include <manyforge_roboplan/io_model_component.hpp>
#include <manyforge_roboplan/io_output_writer.hpp>
#include <manyforge_roboplan/io_anomaly_history.hpp>
#include <manyforge_roboplan/io_write_model.hpp>

namespace manyforge::roboplan_backend {

/// State periods without a fresh sample after which the bank's stream is
/// stale (the xArm's rule).
inline constexpr std::int64_t kIoBankStalePeriods = 10;

/// The stale bound: ten state periods (50 ms at 200 Hz).
[[nodiscard]] std::int64_t io_bank_stale_after_ns(double rate_hz);

/// One `IoBankState` sample (docs/authoring/IO_BANKS.md, "Topics and messages"), stamped at receipt.
struct IoBankStateSample final {
  std::uint32_t cycle{};
  std::uint16_t applied_seq{};
  std::uint16_t seq_errors{};
  std::uint16_t seq_error_expected{};
  std::uint16_t seq_error_received{};
  /// Bit `i` = `inputs[i]` / `outputs[i]` / `refused[i]`.
  std::uint64_t inputs{};
  std::uint64_t outputs{};
  std::uint64_t refused{};
  /// Per output: the device's reason for `refused[i]`, 0 = none (OD-494).
  std::array<std::uint16_t, kIoDeviceOutputs> device_code{};
  std::int64_t received_at_ns{};
};

/// One `IoBankCommand` (§11.2): bit `i` of `mask` sets output `i` to bit `i`
/// of `value`.
struct IoBankCommandMessage final {
  std::uint16_t seq{};
  std::uint64_t value{};
  std::uint64_t mask{};
};

/// The bank's transport (`RosIoBankLink`; a fake in tests).
class IIoBankLink {
public:
  virtual ~IIoBankLink() = default;
  /// Publishes one command, non-blocking; false when nothing was sent.
  /// Called on the device tick.
  [[nodiscard]] virtual bool Send(const IoBankCommandMessage &command) = 0;
  /// One ended command, for the debug log (latency measurement; no lock held).
  virtual void Record(const IoCommandRecord &record) = 0;
};

struct IoBankComponentConfig final {
  std::string component_id;
  std::vector<IoBankSignal> signals;
  /// The device's state rate (the model's `rate_hz`), used by both topics.
  double rate_hz{200.0};
  /// The bank's `send_period_factor` (1..10, §11.4): the send period is
  /// `send_period_factor / rate_hz`.
  int send_period_factor{1};
  /// The device's `anomaly_reactions` (§11.6).
  IoAnomalyReactions anomaly_reactions{};
  /// Prepare, Recover and Enable wait this long for a stream that has not
  /// reported yet; a stale one is refused at once (OD-499 (51) (c)).
  std::chrono::nanoseconds action_timeout{};
  /// Between reads of that wait (production: 20 ms).
  std::function<void()> pause{};
  /// Where the anomalies go (History and alarms); empty: counted only.
  IoWriteModel::AnomalySink anomalies{};
  /// The host scheduler (the device tick's lane) and the host's I/O sink
  /// (each sample's updates), as `IoModelComponentConfig`.
  std::shared_ptr<core::IScheduler> scheduler;
  std::function<void(const std::string &, const std::vector<core::IoSignalUpdateDTO> &,
                     std::int64_t)>
      updates;
  /// The host's History sink of the merged anomaly records, as
  /// `IoModelComponentConfig::anomaly_records`.
  IoAnomalyRecordSink anomaly_records{};
  /// The counters changed hand-off, as `IoModelComponentConfig::anomaly_changed`.
  IoAnomalyChanged anomaly_changed{};
};

/// The `ros_io_bank` family id (a model's `lanes.real.adapter`).
inline constexpr std::string_view kIoBankAdapterFamily = "ros_io_bank";

/// The family's check of the row the host hands it (OD-327 D6/D20):
/// `{adapter: ros_io_bank, rate_hz, inputs: [name], outputs: [name],
/// indexes: {name: index}}` plus the device settings of its Deployment row
/// (OD-494 (9)): `send_period_factor` (1..10, default 1) and
/// `anomaly_reactions`. Every signal needs an index 0..63, unique per
/// direction; `rate_hz` is positive. Throws `core::ProblemError`.
[[nodiscard]] IoBankComponentConfig
io_bank_config_from_row(const std::string &component_id,
                        const content_identity::CanonicalValue &lane_row);

/// The send period the bank declares for its model's real lane row plus its
/// device settings (`send_period_factor / rate_hz`): the period of its Mock
/// stand-in (OD-494 (9)). Throws `core::ProblemError` as above.
[[nodiscard]] std::int64_t io_bank_send_period_ns(const content_identity::CanonicalValue &lane_row);

/// The send period and end rule a bank declares (§11.0): one numbered
/// `IoBankCommand` per `send_period_factor / rate_hz`, applied when the
/// device's `applied_seq` reaches it, refused per output in `refused` with
/// `device_code`, not applied after K device cycles or on a rejection,
/// unknown on a stale stream or a restart.
[[nodiscard]] IoDeviceCapabilities io_bank_capabilities(const IoBankComponentConfig &config);

/// A device's I/O bank over the `ros_io_bank` protocol (an owner-less
/// model-form I/O device, OD-327): the bank adapter of the I/O write model
/// (§11.0, §11.9) on the one model-form component. ROS-free; `RosIoBankLink`
/// carries it. It only carries: a state sample becomes an observation of the
/// model (handed from the link's callback to the device tick), a command the
/// model asks for becomes one `IoBankCommand` on the device tick's paced
/// send period; the model decides what writes mean.
///
/// - Reading: a sample whose `cycle` equals the previous one is not fresh;
///   a `cycle` that goes back is a device restart.
/// - Health: a stale stream is `fault_stream_stale` (`reason:
///   cycle_stopped` while samples still arrive with a frozen `cycle`).
class IoBankComponent final : public IoModelComponent {
public:
  /// Made with `std::make_shared`.
  IoBankComponent(IoBankComponentConfig config, core::IClock &clock);

  /// The transport, attached once after construction (its callbacks hold
  /// this component).
  void Attach(std::shared_ptr<IIoBankLink> link);

  /// From the state topic's callback: one sample, to the device tick (no
  /// lock, never waits). There the updates of every signal go to the host's
  /// I/O sink (none when the sample isn't fresh).
  void OnState(const IoBankStateSample &sample);

private:
  void ArmTick() override;
  [[nodiscard]] bool Send(const IoCommand &command) override;
  void Ended(const IoCommandRecord &record) override;
  [[nodiscard]] std::optional<core::ErrorReason> StaleReason(const IoModelStatus &status,
                                                             std::int64_t now_ns) const override;
  [[nodiscard]] std::shared_ptr<IIoBankLink> Link() const;

  const double rate_hz_;
  /// Guards only `link_` (set once by `Attach`).
  mutable std::mutex link_mutex_;
  std::shared_ptr<IIoBankLink> link_;
};

} // namespace manyforge::roboplan_backend
