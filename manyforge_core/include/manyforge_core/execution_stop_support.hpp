#pragma once

#include <manyforge_core/ports/iexecution_backend.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/execution_status.hpp>
#include <manyforge_core/types/motion_interrupt.hpp>

#include <cstdint>
#include <map>
#include <string>

namespace manyforge::core {

/// The bound of the quiesce after certified containment (1 s).
inline constexpr std::int64_t kCertifiedContainmentDrainNs = 1'000'000'000;

const char* stop_mode_string(MotionInterruptStopMode mode);
const char* stop_command_source_string(MotionInterruptStopCommandSource source);

/// Retirement after certified containment only: lets the contained handle
/// quiesce until it ends or `kCertifiedContainmentDrainNs` passed; each wait
/// ends at the controller's next report (no period). Decides no outcome.
bool drain_execution_handle_bounded(ExecutionHandle& handle);
ErrorDTO operator_intervention_error(ErrorCode code,
                                     std::string message,
                                     std::string phase,
                                     ExecutionState previous_state,
                                     std::uint64_t execution_id,
                                     const std::string& move_id);

}  // namespace manyforge::core
