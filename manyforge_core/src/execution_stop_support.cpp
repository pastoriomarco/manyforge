#include <manyforge_core/execution_stop_support.hpp>

#include <chrono>

namespace manyforge::core {

const char* stop_mode_string(MotionInterruptStopMode mode) {
  switch (mode) {
    using enum MotionInterruptStopMode;
    case kSpringBackHold: return "spring_back_hold";
    case kSoftOnPath: return "soft_on_path";
    case kHardDeceleration: return "hard_deceleration";
    case kSpringBackFast: return "spring_back_fast";
  }
  return "unknown";
}

const char* stop_command_source_string(
    MotionInterruptStopCommandSource source) {
  switch (source) {
    using enum MotionInterruptStopCommandSource;
    case kFjtPreemptHold: return "fjt_preempt_hold";
    case kFjtPreemptPathRamp: return "fjt_preempt_path_ramp";
    case kJtcSpeedScalingRamp: return "jtc_speed_scaling_ramp";
    case kJtcCancelDecelerateOnCancel: return "jtc_cancel_decelerate_on_cancel";
    case kJtcCancelUnprofiledHold: return "jtc_cancel_unprofiled_hold";
    case kRobotNativeStop: return "robot_native_stop";
    case kDiagnosticOther: return "diagnostic_other";
  }
  return "unknown";
}

bool drain_execution_handle_bounded(ExecutionHandle& handle) {
  if (!handle.wait_for_completion) {
    return true;
  }
  const auto until = std::chrono::steady_clock::now() +
                     std::chrono::nanoseconds(kCertifiedContainmentDrainNs);
  for (auto now = std::chrono::steady_clock::now(); now < until;
       now = std::chrono::steady_clock::now()) {
    if (handle.wait_for_completion(
            std::chrono::duration_cast<std::chrono::nanoseconds>(until - now).count())) {
      return true;
    }
  }
  return false;
}

ErrorDTO operator_intervention_error(ErrorCode code,
                                     std::string message,
                                     std::string phase,
                                     ExecutionState previous_state,
                                     std::uint64_t execution_id,
                                     const std::string& move_id) {
  return ErrorDTO{std::string(to_string(code)),
                  std::move(message),
                  {{"requires_operator_intervention", "true"},
                   {"phase", std::move(phase)},
                   {"previous_state", to_string(previous_state)},
                   {"execution_id", std::to_string(execution_id)},
                   {"move_id", move_id}}};
}

}  // namespace manyforge::core
