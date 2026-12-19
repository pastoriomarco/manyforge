#pragma once

#include <memory>
#include <mutex>
#include <utility>

#include <manyforge_core/types/component_state.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_roboplan/component_process.hpp>

namespace manyforge::roboplan_backend {

/// The caller serializes replacement and retirement. State readers may
/// still hold a copy, so stop explicitly outside the slot lock.
[[nodiscard]] inline core::Result<void> StopOwnedProcess(
    std::mutex &mutex, std::shared_ptr<IComponentProcess> &slot,
    std::shared_ptr<const core::ErrorDTO> &failure) {
  std::shared_ptr<IComponentProcess> process;
  {
    const std::lock_guard lock(mutex);
    process = slot;
  }
  if (!process) return core::Result<void>::Ok();
  auto stopped = [&] {
    try {
      return process->stop();
    } catch (...) {
      return core::Result<void>::Err(core::MakeError("component_process_stop_failed"));
    }
  }();
  if (!stopped.ok()) {
    auto error = std::make_shared<const core::ErrorDTO>(stopped.error());
    const std::lock_guard lock(mutex);
    failure = std::move(error);
  } else {
    const std::lock_guard lock(mutex);
    slot.reset();
    failure.reset();
  }
  return stopped;
}

/// Sets the exit fault's `vendor_code` from the exited process, when its
/// starter reported one.
inline void WithExitVendorCode(core::ComponentState &state, const IComponentProcess &process) {
  auto code = process.exit_vendor_code();
  if (!code || !state.fault || state.fault->code != core::FaultCode::kProcessExited) return;
  auto fault = *state.fault;
  fault.vendor_code = std::move(code);
  state.fault = std::make_shared<const core::Fault>(std::move(fault));
}

[[nodiscard]] inline core::ActionError ProcessStopActionError(const core::ErrorDTO &error) {
  core::ActionError result;
  result.code = error.code;
  result.reason = error.reason;
  const auto *details = error.details.Ascomponent_fault();
  if (details && !details->vendor_code.empty()) result.vendor_code = details->vendor_code;
  if (error.external_text) result.external_text = *error.external_text;
  if (error.cause) result.cause = *error.cause;
  return result;
}

[[nodiscard]] inline std::shared_ptr<const core::Fault> ProcessStopFault(
    const core::ErrorDTO &error, const std::int64_t now_ns) {
  core::Fault fault;
  fault.code = core::FaultCode::kProcessStopFailed;
  fault.clearable = true;
  fault.operator_action = core::FaultOperatorAction::kRecover;
  fault.since_ns = now_ns;
  const auto *details = error.details.Ascomponent_fault();
  if (details && !details->vendor_code.empty()) fault.vendor_code = details->vendor_code;
  if (error.external_text) fault.external_text = *error.external_text;
  fault.details = error.details;
  return std::make_shared<const core::Fault>(std::move(fault));
}

}  // namespace manyforge::roboplan_backend
