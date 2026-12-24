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


#include <manyforge_xarm_control/xarm_tool_context.hpp>

#include <cmath>
#include <cstddef>
#include <numbers>
#include <string>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <utility>

namespace manyforge::xarm_control {
namespace {

using Offset = std::array<double, 6>;

[[nodiscard]] core::Result<bool> refused(core::ErrorDTO error) {
  return core::Result<bool>::Err(std::move(error));
}

// The step's effect on the error: the arm's `effect` member, whichever
// concept the error's code names (`kernel_refusal` for the refusal,
// `controller_call` for the call's own code).
void set_effect(core::ErrorDTO &error, const link::ErrorDetailsControllerCallEffect effect) {
  if (auto *refusal = core::DetailsOf<link::ErrorDetailsKernelRefusalT>(error))
    refusal->effect = effect;
  else if (auto *call = core::DetailsOf<link::ErrorDetailsControllerCallT>(error))
    call->effect = effect;
}

// A sent call's effect: `observed` once this step re-armed the robot.
void mark_effect(core::ErrorDTO &error, const bool rearmed) {
  if (rearmed) set_effect(error, link::ErrorDetailsControllerCallEffect::observed);
}

[[nodiscard]] core::ErrorDTO load_not_applied(const XArmServiceCallResult &call,
                                              const bool rearmed) {
  // A sent call with no answer in time is the robot controller
  // unresponsive (the component fault); a call left unsent for want of time
  // the expired lifecycle deadline; any other failure the typed refusal.
  const bool unanswered = call.outcome == XArmServiceCallOutcome::kUnknown &&
                         XArmCallUnanswered(call.reason);
  const bool expired = call.outcome == XArmServiceCallOutcome::kNotSent &&
                       call.reason == XArmServiceCallReason::component_lifecycle_deadline_expired;
  core::ErrorDTO error;
  if (unanswered || expired) {
    link::ErrorDetailsControllerCallT details;
    details.tool_context_field = "tcp_load";
    if (call.reason) details.call_reason = *call.reason;
    if (call.vendor_return) details.vendor_return = *call.vendor_return;
    error = core::MakeError(
        unanswered ? kRobotControllerUnresponsiveCode
                   : std::string_view("component_lifecycle_deadline_expired"),
        expired ? core::ErrorReason::deadline_exhausted
                : core::ErrorReason::tool_context_not_applied,
        std::move(details));
  } else {
    link::ErrorDetailsKernelRefusalT details;
    error = core::MakeError(core::error_codes::kExecutionRejected,
                            core::ErrorReason::tool_context_not_applied,
                            std::move(details));
  }
  if (rearmed) mark_effect(error, true);
  else if (call.outcome == XArmServiceCallOutcome::kUnknown)
    set_effect(error, link::ErrorDetailsControllerCallEffect::possible);
  return error;
}

// Within the tolerances (a reported offset is a float); angles the shorter
// way round.
[[nodiscard]] bool offset_matches(const Offset &reported, const Offset &wanted,
                                  const bool require_finite = false) {
  for (std::size_t index = 0U; index < 6U; ++index) {
    const double difference =
        index < 3U ? std::abs(wanted[index] - reported[index])
                   : std::abs(std::remainder(wanted[index] - reported[index],
                                             2.0 * std::numbers::pi));
    if ((require_finite && !std::isfinite(difference)) ||
        difference > (index < 3U ? kXArmTcpOffsetToleranceMm : kXArmTcpOffsetToleranceRad))
      return false;
  }
  return true;
}

} // namespace

XArmToolContextSender::XArmToolContextSender(SendTcpOffset send_offset,
                                             SendTcpLoad send_load,
                                             ReportedTcpOffset reported_offset)
    : send_offset_(std::move(send_offset)), send_load_(std::move(send_load)),
      reported_offset_(std::move(reported_offset)) {}

core::Result<bool>
XArmToolContextSender::Apply(const std::optional<core::Pose3DTO> &offset,
                             const std::optional<core::ToolContextPointMassDTO> &payload,
                             const bool at_enable, const XArmToolContextBound &bound) {
  // Serialized upstream (see the header); no lock across the driver calls.
  bool rearmed = false;
  if (offset) {
    const core::Pose3DTO &sent = *offset;
    const Offset wanted = xarm_tcp_offset(sent);
    bool send = true;
    if (at_enable) {
      const auto reported = reported_offset_();
      if (!reported) {
        link::ErrorDetailsKernelRefusalT details;
        details.effect = link::ErrorDetailsControllerCallEffect::not_started;
        return refused(core::MakeError(core::error_codes::kExecutionRejected,
                                       core::ErrorReason::xarm_status_unavailable,
                                       std::move(details)));
      }
      // If the host crashes after an asynchronous offset
      // send, a matching report at the new host's Enable can skip this send
      // before the old request lands. The maintainer accepted that residual.
      send = !offset_matches(*reported, wanted);
    }
    if (send) {
      // The offset, `set_state(0)` and a fresh ready report (the controller
      // drops to state 5 after `set_tcp_offset`), each call once.
      auto sent_result = send_offset_(sent, bound);
      if (!sent_result.confirmed) {
        if (sent_result.error.has_value()) return refused(std::move(*sent_result.error));
        link::ErrorDetailsKernelRefusalT details;
        details.effect = link::ErrorDetailsControllerCallEffect::possible;
        return refused(core::MakeError(core::error_codes::kExecutionRejected,
                                       core::ErrorReason::tool_context_not_applied,
                                       std::move(details)));
      }
      rearmed = true;
      // The report after the re-arm shows the sent offset.
      if (!sent_result.ready_offset || !offset_matches(*sent_result.ready_offset, wanted, true)) {
        link::ErrorDetailsControllerCallT details;
        details.tool_context_field = "tcp_offset";
        details.vendor = "xarm";
        auto error = core::MakeError("tcp_offset_not_applied", std::move(details));
        mark_effect(error, rearmed);
        return refused(std::move(error));
      }
    }
  }
  // The payload: `set_tcp_load` only, which keeps the controller ready
  // (refused in state 5, hence after the offset's re-arm).
  if (payload) {
    const auto call = send_load_(payload->mass_kg, payload->position_in_flange_m, bound);
    if (call.outcome != XArmServiceCallOutcome::kSucceeded)
      return refused(load_not_applied(call, rearmed));
  }
  return core::Result<bool>::Ok(rearmed);
}

} // namespace manyforge::xarm_control
