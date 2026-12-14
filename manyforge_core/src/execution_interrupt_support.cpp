#include <manyforge_core/execution_collision_support.hpp>
#include <manyforge_core/execution_interrupt_support.hpp>

namespace manyforge::core {

bool validation_cancelled_by_interrupt(const ErrorDTO& error) {
  return error.code == kErrorValidationCollision &&
         HasReason(error, ErrorReason::collision_validation_cancelled);
}

bool authoritative_collision_replan_candidate(const ErrorDTO& error) {
  if ((error.code != kErrorValidationCollision &&
       error.code != kErrorContactRuleViolation) ||
      validation_cancelled_by_interrupt(error)) {
    return false;
  }
  const auto* details = DetailsOf<ValidationCollisionDetails>(error);
  const auto* result = details == nullptr ? nullptr : details->collision_result.get();
  return result != nullptr && result->decision == CollisionDecisionMember::fail &&
         result->engine_status == CollisionEngineStatusMember::ok;
}

const char* interrupt_preemption_result_name(
    InterruptPreemptionResult result) noexcept {
  switch (result) {
    using enum InterruptPreemptionResult;
    case kPending:
      return "pending";
    case kSucceeded:
      return "succeeded";
    case kPartial:
      return "partial";
    case kBackendPreemptFailed:
      return "backend_preempt_failed";
    case kNoneRequired:
      return "none_required";
  }
  return "unknown";
}

}  // namespace manyforge::core
