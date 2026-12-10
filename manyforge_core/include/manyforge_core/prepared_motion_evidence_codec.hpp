#pragma once

#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/prepared_operation_participant.hpp>
#include <string>

namespace manyforge::core {

[[nodiscard]] Result<std::string> EncodePreparedMotionPlanningEvidence(
    const PreparedMotionPlanningEvidenceDTO& value,
    const MovingReplacementInputDTO* replacement = nullptr);
[[nodiscard]] Result<std::string> EncodePreparedMotionValidationEvidence(
    const PreparedMotionValidationEvidenceDTO& value);

}  // namespace manyforge::core
