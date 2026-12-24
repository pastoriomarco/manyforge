#pragma once

#include <manyforge_core/runtime_participant_binding.hpp>
#include <manyforge_core/runtime_participant_stop_readiness.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/prepared_participant_stop_plan.hpp>
#include <optional>
#include <span>
#include <string>

namespace manyforge::core {

struct PreparedParticipantStopPlanContextDTO final {
  OperationNumber operation_id;
  OperationRevision operation_revision;
  OperationParticipantId participant_id;
  ProgramRevision program_revision;
  ProgramBindingId program_binding_id;
  std::optional<ProgramRunNumber> program_run_id;

  std::optional<MotionInterruptStopProfileDTO> participant_stop_profile;
  ParticipantStopProfilePurposeDTO participant_stop_profile_purpose{
      ParticipantStopProfilePurposeDTO::kOrdinary};
  std::optional<std::string> motion_interrupt_scope_id;
  MotionInterruptNodeCategory node_category{MotionInterruptNodeCategory::kGeneric};
};

/// Make and verify one participant Stop plan: the only place a plan is
/// verified (OD-235, OD-497 (31) K3/K4). Every holder keeps the sealed result.
[[nodiscard]] Result<VerifiedParticipantStopPlan> MakePreparedParticipantStopPlan(
    const ResolvedStopBasePlanDTO& verified_base_plan,
    PreparedParticipantStopPlanContextDTO context,
    std::span<const RuntimeResourceBindingDTO> resources,
    std::span<const HardStopResourceLimitDTO> retained_default_limits);

}  // namespace manyforge::core
