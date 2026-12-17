// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <manyforge_core/component_stream_health.hpp>
#include <manyforge_core/time/iclock.hpp>
#include <manyforge_core/time/ischeduler.hpp>
#include <manyforge_core/types/io_signal.hpp>
#include <manyforge_roboplan/io_scheduled_device.hpp>
#include <manyforge_roboplan/ros_boolean_output_provider.hpp>

namespace manyforge::roboplan_backend {

/// The ROS boolean adapter's own send period (no stream paces it): 10 ms.
inline constexpr std::int64_t kRosBooleanSendPeriodNs = 10'000'000;

/// A GPIO read-back's stream periods without a sample after which it is
/// stale (the bank's and the xArm's rule), and its exchange time in periods:
/// command → controller update → state publish, as the xArm's
/// 2 × (publish + monitor) + publish.
inline constexpr std::int64_t kRosGpioStalePeriods = 10;
inline constexpr std::int64_t kRosGpioExchangePeriods = 5;

/// SetBool services (OD-495 (7)): the answer only, at most one call in
/// flight per output, the device's `output_service_lost_after_s` as the
/// lost-peer bound.
[[nodiscard]] IoDeviceCapabilities ros_service_io_capabilities(std::int64_t lost_after_ns);
/// ros2_control GPIO outputs without a state interface: sent, effect not
/// observed.
[[nodiscard]] IoDeviceCapabilities ros_gpio_io_capabilities();
/// ros2_control GPIO outputs linked to a state interface published at
/// `rate_hz`: one command per state period, the read-back decides.
[[nodiscard]] IoDeviceCapabilities ros_gpio_read_back_capabilities(double rate_hz);

/// One output of a ROS boolean device: its signal and its channel.
struct RosBooleanIoOutput final {
  core::IoSignalId signal;
  std::shared_ptr<RosBooleanOutputProvider> provider;
};

/// What a GPIO read-back device hands the host (OD-497 (32) B7, B8): each
/// state message's signal updates go to the host's I/O sink (the outputs'
/// read-back display and `<output>.changed_outside`), and each arrival is
/// recorded in the component's state stream, whose staleness faults the
/// component (`fault_stream_stale`, as the bank's and the xArm's).
struct RosGpioReadBackHost final {
  /// The host's I/O update sink (`ComponentIoUpdateSink`'s signature): the
  /// component, the updates, their receipt time.
  std::function<void(const std::string &, const std::vector<core::IoSignalUpdateDTO> &,
                     std::int64_t)>
      updates;
  std::unique_ptr<core::StreamRecorder> stream;
};

/// The ROS boolean outputs of one I/O device as the fourth adapter of the
/// I/O write model (docs/reference/IO_ARCHITECTURE.md, "The I/O model", OD-490, OD-495 (7)): one device
/// per declared evidence (SetBool services; GPIO outputs without a state
/// interface; GPIO outputs read back from one state topic). The model groups,
/// paces and ends the writes; each send makes one non-blocking call or
/// publish per output in group order.
///
/// - SetBool: the answer is the outcome (`success=false` is a refusal); the
///   server leaving the ROS graph ends its sent writes unknown at once; a
///   call unanswered for the lost-peer bound ends unknown; a Stop after the
///   send waits for the real answer (OD-330 (a)).
/// - GPIO without a state interface: succeeded, "sent, effect not observed".
/// - GPIO with one: the read-back decides (not applied, outside changes);
///   the read-back reaches the host and its stream's staleness faults the
///   component (`RosGpioReadBackHost`).
/// - A send that failed after the message may have left ends unknown.
/// - Every ROS callback (answer, server left, state message) posts to the
///   model's inbox and wakes the device tick, which applies it (OD-111,
///   OD-498 (h)).
class RosBooleanIoDevice final : public IoScheduledDevice {
public:
  /// Throws `core::ProblemError` for no or more than 64 outputs, a
  /// read-back device whose outputs aren't on one GPIO command topic, or
  /// `read_back` given to any other device.
  [[nodiscard]] static std::shared_ptr<RosBooleanIoDevice>
  Create(std::string component_id, std::vector<RosBooleanIoOutput> outputs,
         IoDeviceCapabilities capabilities, IoAnomalyReactions reactions, core::IClock &clock,
         std::shared_ptr<core::IScheduler> scheduler, IoWriteModel::AnomalySink anomalies = {},
         RosGpioReadBackHost read_back = {}, IoAnomalyReporting reporting = {});

  RosBooleanIoDevice(std::vector<IoBankSignal> signals, std::string component_id,
                     std::vector<RosBooleanIoOutput> outputs, IoDeviceCapabilities capabilities,
                     IoAnomalyReactions reactions, core::IClock &clock,
                     std::shared_ptr<core::IScheduler> scheduler,
                     IoWriteModel::AnomalySink anomalies, RosGpioReadBackHost read_back,
                     IoAnomalyReporting reporting = {});

  [[nodiscard]] bool Send(const IoCommand &command) override;
  void Ended(const IoCommandRecord &record) override;

  /// One state message's read-back (bit `i` = output `i`), stamped now:
  /// the state topic's callback hands it to the device tick.
  void OnState(std::uint64_t values, std::uint64_t present);

private:
  void Listen();
  void OnShutdown() override;
  void OnUpdates(const std::vector<core::IoSignalUpdateDTO> &updates, std::int64_t at_ns) override;

  const std::string component_id_;
  const std::vector<RosBooleanIoOutput> outputs_;
  const RosGpioReadBackHost read_back_;
  /// Leaf lock of the pending SetBool requests, per output: the command
  /// `seq` and request id of its one call in flight (-1: none). Taken on
  /// the device tick and by writers, never in a ROS callback.
  std::mutex calls_mutex_;
  std::array<std::uint16_t, kIoDeviceOutputs> call_seq_{};
  std::array<std::int64_t, kIoDeviceOutputs> call_{};
  /// The read-back's state listener on its command topic (0: none).
  std::shared_ptr<RosBooleanOutputProvider::GpioTopic> topic_;
  std::uint64_t state_listener_{};
};

} // namespace manyforge::roboplan_backend
