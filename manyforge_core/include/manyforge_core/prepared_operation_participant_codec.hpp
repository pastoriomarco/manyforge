#pragma once

#include <manyforge_core/runtime_participant_binding.hpp>
#include <manyforge_core/runtime_participant_stop_readiness.hpp>
#include <manyforge_core/types/prepared_operation_participant.hpp>
#include <span>
#include <string>
#include <string_view>

namespace manyforge::core {

[[nodiscard]] Result<PreparedOperationParticipantDTO> MakePreparedOperationParticipant(
    PreparedOperationParticipantDTO candidate, const RuntimeParticipantBinding& binding,
    const RuntimeParticipantStopReadiness& readiness);

}  // namespace manyforge::core
