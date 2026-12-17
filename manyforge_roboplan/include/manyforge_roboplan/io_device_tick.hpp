// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include <manyforge_core/time/iclock.hpp>
#include <manyforge_core/time/ischeduler.hpp>
#include <manyforge_core/types/io_signal.hpp>
#include <manyforge_roboplan/io_write_model.hpp>

namespace manyforge::roboplan_backend {

/// The device tick of one I/O write model (docs/reference/IO_ARCHITECTURE.md, "The I/O model", OD-490,
/// OD-498 (h)), on the host scheduler's controller-command lane:
/// - the paced send tick, armed only while writes wait (E6, E7):
///   `IoWriteModel::Tick` one send period after `Arm`, then once per period
///   until nothing waits that may be sent;
/// - the drain, woken by a device's ROS callback whose post asked for it
///   (`Wake`): it applies the model's inbox at once, so a callback takes no
///   lock and never waits (OD-111), and an answer or sample reaches the model
///   one scheduler hop after its receipt. The wake is made once here and
///   posted without allocating (OD-499 (51) (h)).
/// Both run on the one lane, so never at the same time. Every scheduled run
/// holds the owner (the device or component this tick is a member of)
/// weakly: a run after the owner went does nothing.
class IoDeviceTick final {
public:
  /// What each drained sample does (its signal updates, in the model's
  /// fixed-capacity storage until the next sample; its receipt time).
  using OnSample = std::function<void(const std::vector<core::IoSignalUpdateDTO> &, std::int64_t)>;

  IoDeviceTick(IoWriteModel &model, core::IClock &clock,
               std::shared_ptr<core::IScheduler> scheduler, OnSample on_sample);
  IoDeviceTick(const IoDeviceTick &) = delete;
  IoDeviceTick &operator=(const IoDeviceTick &) = delete;

  /// Arms the paced send tick (a writer's or the tick's own thread; takes
  /// this tick's leaf lock, memory only).
  void Arm(std::weak_ptr<const void> owner);
  /// After a post returned true (a ROS callback): the drain runs at once.
  /// No ManyForge lock, no allocation; never waits.
  void Wake(std::weak_ptr<const void> owner) noexcept;
  /// No further sends: a tick already scheduled does nothing. Drains go
  /// on, so the calls still in flight end with their answers.
  void Shutdown();

private:
  void Schedule(std::weak_ptr<const void> owner);
  void OnTick(const std::weak_ptr<const void> &owner);
  void OnDrain();

  IoWriteModel &model_;
  core::IClock &clock_;
  const std::shared_ptr<core::IScheduler> scheduler_;
  const std::int64_t period_ns_;
  const OnSample on_sample_;
  /// The drain's wake on the controller-command lane, made at construction.
  const std::shared_ptr<core::IScheduledWake> drain_;
  /// Guards only the three flags below (a leaf lock: memory only; never
  /// taken in a ROS callback).
  std::mutex tick_mutex_;
  bool shut_{};
  bool scheduled_{};
  bool again_{};
};

} // namespace manyforge::roboplan_backend
