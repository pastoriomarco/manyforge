// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#include <manyforge_roboplan/io_device_tick.hpp>

#include <manyforge_core/types/typed_error.hpp>

#include <utility>

namespace manyforge::roboplan_backend {

IoDeviceTick::IoDeviceTick(IoWriteModel &model, core::IClock &clock,
                           std::shared_ptr<core::IScheduler> scheduler, OnSample on_sample)
    : model_(model), clock_(clock), scheduler_(std::move(scheduler)),
      period_ns_(model.capabilities().send_period_ns), on_sample_(std::move(on_sample)),
      drain_(scheduler_ ? scheduler_->make_wake([this] { OnDrain(); },
                                                core::SchedulerPriority::ControllerCommand)
                        : nullptr) {
  if (!scheduler_) throw core::ProblemError("io_device_tick.scheduler", core::ProblemKind::missing);
}

void IoDeviceTick::Arm(std::weak_ptr<const void> owner) {
  {
    const std::lock_guard lock(tick_mutex_);
    if (shut_) return;
    // A tick already due: it looks again after its send.
    if (scheduled_) {
      again_ = true;
      return;
    }
    scheduled_ = true;
  }
  Schedule(std::move(owner));
}

void IoDeviceTick::Schedule(std::weak_ptr<const void> owner) {
  // Outside `tick_mutex_`: the callback may start before `schedule` returns.
  scheduler_->schedule(
      clock_.now() + period_ns_,
      [this, owner = std::move(owner)] {
        if (const auto held = owner.lock()) OnTick(owner);
      },
      core::SchedulerPriority::ControllerCommand);
}

void IoDeviceTick::OnTick(const std::weak_ptr<const void> &owner) {
  {
    const std::lock_guard lock(tick_mutex_);
    if (shut_) {
      scheduled_ = false;
      return;
    }
    again_ = false;
  }
  const bool more = model_.Tick();
  {
    const std::lock_guard lock(tick_mutex_);
    // Once per period while writes wait, or a writer armed it meanwhile.
    if (shut_ || (!more && !again_)) {
      scheduled_ = false;
      return;
    }
    again_ = false;
  }
  Schedule(owner);
}

void IoDeviceTick::Wake(std::weak_ptr<const void> owner) noexcept {
  // The OD-111 hand-off: the scheduler's lane runs the drain while it holds
  // the owner; nothing here takes a ManyForge lock, allocates or waits
  // (OD-499 (51) (h)).
  drain_->post(std::move(owner));
}

void IoDeviceTick::OnDrain() {
  model_.Drain([this](const std::vector<core::IoSignalUpdateDTO> &updates, const std::int64_t at_ns) {
    if (on_sample_) on_sample_(updates, at_ns);
  });
}

void IoDeviceTick::Shutdown() {
  const std::lock_guard lock(tick_mutex_);
  shut_ = true;
}

} // namespace manyforge::roboplan_backend
