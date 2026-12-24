#pragma once

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/prepared_operation_participant.hpp>
#include <string>

namespace manyforge::core {

/// The values the `Encode*` below write, for a caller that embeds them.
[[nodiscard]] Result<content_identity::CanonicalValue> PreparedMotionPlanningEvidenceValue(
    const PreparedMotionPlanningEvidenceDTO& value,
    const MovingReplacementInputDTO* replacement = nullptr);
[[nodiscard]] Result<content_identity::CanonicalValue> PreparedMotionValidationEvidenceValue(
    const PreparedMotionValidationEvidenceDTO& value);

[[nodiscard]] Result<std::string> EncodePreparedMotionPlanningEvidence(
    const PreparedMotionPlanningEvidenceDTO& value,
    const MovingReplacementInputDTO* replacement = nullptr);
[[nodiscard]] Result<std::string> EncodePreparedMotionValidationEvidence(
    const PreparedMotionValidationEvidenceDTO& value);

}  // namespace manyforge::core
