#pragma once

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/plan_request.hpp>
#include <string>

namespace manyforge::core {

/// The value each `Encode*` below writes: a caller that embeds the document
/// in a larger one takes the value instead of encoding and parsing its text.
[[nodiscard]] Result<content_identity::CanonicalValue> PreparedTrajectoryValue(
    const TrajectoryDTO& value, const MovingReplacementInputDTO* replacement = nullptr);
[[nodiscard]] Result<content_identity::CanonicalValue> PreparedPlanRequestValue(
    const PlanRequestDTO& value);
[[nodiscard]] Result<content_identity::CanonicalValue> PreparedPlanResultValue(
    const PlanResultDTO& value, const MovingReplacementInputDTO* replacement = nullptr);
[[nodiscard]] Result<content_identity::CanonicalValue> PreparedControlledStateValue(
    const ControlledStateDTO& value);

/// Ordinary calls retain rest-boundary checks. A typed source context admits
/// only its exact unchanged prefix and PVA, never dispatch authorization.
[[nodiscard]] Result<std::string> EncodePreparedTrajectory(
    const TrajectoryDTO& value, const MovingReplacementInputDTO* replacement = nullptr);
[[nodiscard]] Result<std::string> EncodePreparedPlanRequest(const PlanRequestDTO& value);
[[nodiscard]] Result<std::string> EncodePreparedPlanResult(
    const PlanResultDTO& value, const MovingReplacementInputDTO* replacement = nullptr);
[[nodiscard]] Result<std::string> EncodePreparedControlledState(const ControlledStateDTO& value);

}  // namespace manyforge::core
