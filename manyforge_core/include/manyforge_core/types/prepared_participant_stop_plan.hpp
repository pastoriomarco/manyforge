#pragma once

#include <cstdint>
#include <manyforge_core/types/motion_interrupt.hpp>
#include <manyforge_core/types/resolved_stop_base_plan.hpp>
#include <manyforge_core/types/strong_id.hpp>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::core {

inline constexpr std::string_view kPreparedParticipantStopPlanApiVersion =
    "manyforge.prepared_participant_stop_plan.v2";
inline constexpr std::string_view kParticipantStopInvocationPlanIdentityDomain =
    "participant-stop-invocation-plan-digest";

enum class StopStageParameterSourceDTO : std::uint8_t {
  kDeploymentDefault = 0,
  kParticipantProfileMapping,
};

[[nodiscard]] constexpr std::string_view to_string(StopStageParameterSourceDTO value) noexcept {
  switch (value) {
    case StopStageParameterSourceDTO::kDeploymentDefault:
      return "deployment_default";
    case StopStageParameterSourceDTO::kParticipantProfileMapping:
      return "participant_profile_mapping";
  }
  return {};
}

enum class ParticipantStopProfilePurposeDTO : std::uint8_t {
  kOrdinary = 0,
  kOperator,
  kFault,
  kMotionInterruptScope,
};

[[nodiscard]] constexpr std::string_view to_string(
    ParticipantStopProfilePurposeDTO value) noexcept {
  switch (value) {
    case ParticipantStopProfilePurposeDTO::kOrdinary:
      return "ordinary";
    case ParticipantStopProfilePurposeDTO::kOperator:
      return "operator";
    case ParticipantStopProfilePurposeDTO::kFault:
      return "fault";
    case ParticipantStopProfilePurposeDTO::kMotionInterruptScope:
      return "motion_interrupt_scope";
  }
  return {};
}

/// One exact verified base-stage row plus the complete selected provider
/// parameters. The nested row is retained byte-equivalently rather than
/// partially restated by another wire contract.
struct PreparedStopStageCommandDTO final {
  ResolvedStopEscalationStageDTO resolved_stage;
  std::optional<JsonObjectDTO> validated_contract_parameters;
  std::optional<StopStageParameterSourceDTO> parameter_source;

  friend bool operator==(const PreparedStopStageCommandDTO&,
                         const PreparedStopStageCommandDTO&) = default;
};

/// Immutable, content-digested Kernel Prepare product for one participant and
/// one exact optional Stop profile. Multiple interrupt-scope profiles produce
/// separate values and are never merged.
struct PreparedParticipantStopPlanDTO final {
  ContentDigest participant_stop_invocation_plan_digest;
  ResolvedStopBasePlanId resolved_stop_base_plan_id;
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
  std::vector<PreparedStopStageCommandDTO> stage_commands;

  friend bool operator==(const PreparedParticipantStopPlanDTO&,
                         const PreparedParticipantStopPlanDTO&) = default;
};

namespace detail {
struct VerifiedParticipantStopPlanMint;
}

/// A prepared participant Stop plan, verified once where it is made
/// (`MakePreparedParticipantStopPlan`, OD-497 (31) K3). Only that function
/// mints one. The plan is immutable and shared: the Kernel, the prepared
/// products, a take-over and every Stop stage hold the same plan, and nothing
/// verifies it again (OD-235's check runs once, at preparation; K4).
///
/// Not default-constructible: a value always holds a plan (OD-498 (j)). A
/// holder that may have no plan of a kind holds `std::optional`.
class VerifiedParticipantStopPlan final {
 public:
  [[nodiscard]] const PreparedParticipantStopPlanDTO* get() const noexcept { return plan_.get(); }
  [[nodiscard]] const PreparedParticipantStopPlanDTO& value() const noexcept { return *plan_; }
  [[nodiscard]] const PreparedParticipantStopPlanDTO& operator*() const noexcept { return *plan_; }
  [[nodiscard]] const PreparedParticipantStopPlanDTO* operator->() const noexcept {
    return plan_.get();
  }
  /// The shared plan, for a Stop stage that refers to it (K2).
  [[nodiscard]] const std::shared_ptr<const PreparedParticipantStopPlanDTO>& shared()
      const noexcept {
    return plan_;
  }
  /// The plan's canonical JSON (with its digest), written once by Make; the
  /// prepared product's identity embeds it as is.
  [[nodiscard]] std::string_view canonical_json() const noexcept { return *canonical_; }
  /// Whether a Stop stage's plan is this plan (or an equal one).
  [[nodiscard]] bool matches(
      const std::shared_ptr<const PreparedParticipantStopPlanDTO>& plan) const noexcept {
    return plan == plan_ || (plan != nullptr && *plan == *plan_);
  }
  /// The same plan, or an equal one made from the same referents.
  friend bool operator==(const VerifiedParticipantStopPlan& left,
                         const VerifiedParticipantStopPlan& right) noexcept {
    return left.plan_ == right.plan_ || *left.plan_ == *right.plan_;
  }

 private:
  friend struct detail::VerifiedParticipantStopPlanMint;
  VerifiedParticipantStopPlan(std::shared_ptr<const PreparedParticipantStopPlanDTO> plan,
                              const std::string* canonical) noexcept
      : plan_(std::move(plan)), canonical_(canonical) {}
  std::shared_ptr<const PreparedParticipantStopPlanDTO> plan_;
  const std::string* canonical_{};  // owned by `plan_`'s shared block
};

}  // namespace manyforge::core
