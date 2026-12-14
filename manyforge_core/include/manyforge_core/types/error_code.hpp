#pragma once

// The one in-memory error of every owner (OD-516 (3.2), C5, C19): the
// generated LinkError of manyforge_link_schema (data/error_details.yaml,
// data/error_details.fbs.in) in its FlatBuffers object-API form. An error is
// code + reason + typed details + typed cause (one level, C18, OD-511 (d)) +
// external_text (text that entered from outside ManyForge only, OD-516 (3.1),
// (3.5)) + producer. It carries no rendered text: readers render the catalog's
// text for the code and reason at presentation (C19). Builders and helpers:
// typed_error.hpp.
#include <manyforge_link_schema/error_details_generated.h>

#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace manyforge::core {

/// The error: `code`, `reason` (optional ErrorReason), `details` (the union
/// arm the code's catalog row names; `none` for a code without members),
/// `producer` (the owner that produced it; empty until the owner's boundary
/// names it), `cause` (one level), `external_text`.
using ErrorDTO = link::LinkErrorT;
/// Why an error happened, within its code (OD-516 (3.3)): one append-only enum.
using ErrorReason = link::ErrorReason;
/// The union discriminant of `ErrorDTO::details` (the arm).
using ErrorDetailsArm = link::ErrorDetails;
/// A typed cause (C18): the peer's code, reason, producer, external text and
/// the reference to the peer's whole record (OD-547 (3)); no details, no
/// cause of its own.
using ErrorCause = link::ErrorCauseT;
/// The record that holds an error whole (OD-547 (1), (4)): its writer
/// process's epoch and the writer's record sequence.
using ErrorReference = link::ErrorReferenceT;
/// Text that entered ManyForge from outside it, bounded and marked when cut.
using ExternalText = link::ExternalTextT;

/// The details arm `code`'s catalog row names (OD-520: one concept shape, every
/// member omittable), with no member set; the `none` arm for a code without
/// members. One allocation (the arm), as the `none` arm needs.
[[nodiscard]] link::ErrorDetailsUnion EmptyDetailsOf(std::string_view code);

/// A code without a reason and with no member set (its arm, empty).
[[nodiscard]] inline ErrorDTO MakeError(const std::string_view code) {
    ErrorDTO error;
    error.code = std::string(code);
    error.details = EmptyDetailsOf(code);
    return error;
}

/// A code with its reason and no member set.
[[nodiscard]] inline ErrorDTO MakeError(const std::string_view code, const ErrorReason reason) {
    auto error = MakeError(code);
    error.reason = reason;
    return error;
}

/// A code with its typed details arm (`link::ErrorDetails<Arm>T`); the union
/// value follows from the arm's type.
template <class Arm>
    requires(link::ErrorDetailsUnionTraits<std::remove_cvref_t<Arm>>::enum_value !=
             link::ErrorDetails::NONE)
[[nodiscard]] ErrorDTO MakeError(const std::string_view code, Arm &&details) {
    ErrorDTO error;
    error.code = std::string(code);
    error.details.Set(std::forward<Arm>(details));
    return error;
}

/// A code with its reason and its typed details arm.
template <class Arm>
    requires(link::ErrorDetailsUnionTraits<std::remove_cvref_t<Arm>>::enum_value !=
             link::ErrorDetails::NONE)
[[nodiscard]] ErrorDTO MakeError(const std::string_view code, const ErrorReason reason,
                                 Arm &&details) {
    auto error = MakeError(code, std::forward<Arm>(details));
    error.reason = reason;
    return error;
}

/// The typed details of `error` when its arm is `Arm`, else nullptr.
template <class Arm>
[[nodiscard]] const Arm *DetailsOf(const ErrorDTO &error) noexcept {
    return error.details.type == link::ErrorDetailsUnionTraits<Arm>::enum_value
               ? static_cast<const Arm *>(error.details.value)
               : nullptr;
}
template <class Arm>
[[nodiscard]] Arm *DetailsOf(ErrorDTO &error) noexcept {
    return error.details.type == link::ErrorDetailsUnionTraits<Arm>::enum_value
               ? static_cast<Arm *>(error.details.value)
               : nullptr;
}

/// True when `error` carries `reason`.
[[nodiscard]] inline bool HasReason(const ErrorDTO &error, const ErrorReason reason) noexcept {
    return error.reason.has_value() && *error.reason == reason;
}

/// Sets `effect: none` on `error`'s arm when the arm carries the member (a
/// refusal proven to have had no effect); another arm is unchanged.
inline void SetEffectNone(ErrorDTO &error) {
    switch (error.details.type) {
    case link::ErrorDetails::apply:
        if (auto *details = DetailsOf<link::ErrorDetailsApplyT>(error))
            details->effect = "none";
        break;
    case link::ErrorDetails::component_action:
        if (auto *details = DetailsOf<link::ErrorDetailsComponentActionT>(error))
            details->effect = "none";
        break;
    case link::ErrorDetails::invalid_request:
        if (auto *details = DetailsOf<link::ErrorDetailsInvalidRequestT>(error))
            details->effect = link::ErrorDetailsControllerCallEffect::none;
        break;
    case link::ErrorDetails::peer_transport:
        if (auto *details = DetailsOf<link::ErrorDetailsPeerTransportT>(error))
            details->effect = link::ErrorDetailsControllerCallEffect::none;
        break;
    default:
        break;
    }
}

/// Error code enum
enum class ErrorCode {
    kSuccess,
    kInvalidRequest,
    kMissingReference,
    kAmbiguousReference,
    kStaleGeneration,
    kAuthoringNotReady,
    kUnsupportedCapability,
    kPlanningFailed,
    kPlanningTimeout,
    kIkFailed,
    kCartesianIncomplete,
    kStartStateMismatch,
    kValidationCollision,
    kInvalidCollisionRule,
    kContactRuleViolation,
    kValidationDeferred,
    kValidationLimitsViolation,
    kObjectAlreadyExists,
    kObjectNotFound,
    kSceneObjectStateConflict,
    kExecutionRejected,
    kExecutionNotInFlight,
    kExecutionAborted,
    kExecutionTimeout,
    kStopFailed,
    kResetFailed,
    kInternalError,
    kInvariantViolation,
    kInvalidStateTransition,
    kCacheMiss,
    kCollisionDetected,
    kUnknownJointName,
    kSceneChangedDuringValidation,
    // Motion-scoped interrupt outcomes.
    kMotionInterruptArmFailed,
    kMotionInterruptSourceActiveAtArm,
    kMotionInterruptBackendStopFailed,
    kMotionInterruptStopStateInvalid
};

inline const char* to_string(ErrorCode code) {
    switch (code) {
        using enum ErrorCode;
        case kSuccess: return "success";
        case kInvalidRequest: return "invalid_request";
        case kMissingReference: return "missing_reference";
        case kAmbiguousReference: return "ambiguous_reference";
        case kStaleGeneration: return "stale_generation";
        case kAuthoringNotReady: return "authoring_not_ready";
        case kUnsupportedCapability: return "unsupported_capability";
        case kPlanningFailed: return "planning_failed";
        case kPlanningTimeout: return "planning_timeout";
        case kIkFailed: return "ik_failed";
        case kCartesianIncomplete: return "cartesian_incomplete";
        case kStartStateMismatch: return "start_state_mismatch";
        case kValidationCollision: return "validation_collision";
        case kInvalidCollisionRule: return "invalid_collision_rule";
        case kContactRuleViolation: return "contact_rule_violation";
        case kValidationDeferred: return "validation_deferred";
        case kValidationLimitsViolation: return "validation_limits_violation";
        case kObjectAlreadyExists: return "object_already_exists";
        case kObjectNotFound: return "object_not_found";
        case kSceneObjectStateConflict: return "scene_object_state_conflict";
        case kExecutionRejected: return "execution_rejected";
        case kExecutionNotInFlight: return "execution_not_in_flight";
        case kExecutionAborted: return "execution_aborted";
        case kExecutionTimeout: return "execution_timeout";
        case kStopFailed: return "stop_failed";
        case kResetFailed: return "reset_failed";
        case kInternalError: return "internal_error";
        case kInvariantViolation: return "invariant_violation";
        case kInvalidStateTransition: return "invalid_state_transition";
        case kCacheMiss: return "cache_miss";
        case kCollisionDetected: return "collision_detected";
        case kUnknownJointName: return "unknown_joint_name";
        case kSceneChangedDuringValidation: return "scene_changed_during_validation";
        case kMotionInterruptArmFailed: return "motion_interrupt_arm_failed";
        case kMotionInterruptSourceActiveAtArm:
            return "motion_interrupt_source_active_at_arm";
        case kMotionInterruptBackendStopFailed:
            return "motion_interrupt_backend_stop_failed";
        case kMotionInterruptStopStateInvalid:
            return "motion_interrupt_stop_state_invalid";
        default: return "unknown";
    }
}

/// The same builders from an ErrorCode.
[[nodiscard]] inline ErrorDTO MakeError(const ErrorCode code) { return MakeError(to_string(code)); }
[[nodiscard]] inline ErrorDTO MakeError(const ErrorCode code, const ErrorReason reason) {
    return MakeError(to_string(code), reason);
}
template <class Arm>
    requires(link::ErrorDetailsUnionTraits<std::remove_cvref_t<Arm>>::enum_value !=
             link::ErrorDetails::NONE)
[[nodiscard]] ErrorDTO MakeError(const ErrorCode code, Arm &&details) {
    return MakeError(to_string(code), std::forward<Arm>(details));
}
template <class Arm>
    requires(link::ErrorDetailsUnionTraits<std::remove_cvref_t<Arm>>::enum_value !=
             link::ErrorDetails::NONE)
[[nodiscard]] ErrorDTO MakeError(const ErrorCode code, const ErrorReason reason, Arm &&details) {
    return MakeError(to_string(code), reason, std::forward<Arm>(details));
}

/// Result type for fallible operations
template <typename T>
struct Result {
private:
    std::optional<T> value_;
    std::optional<ErrorDTO> error_;

public:
    /// Create a successful result
    static Result Ok(const T& val) {
        Result r;
        r.value_ = val;
        return r;
    }

    static Result Ok(T&& val) {
        Result r;
        r.value_ = std::move(val);
        return r;
    }

    /// Create an error result
    static Result Err(const ErrorDTO& err) {
        Result r;
        r.error_ = err;
        return r;
    }

    static Result Err(ErrorDTO&& err) {
        Result r;
        r.error_ = std::move(err);
        return r;
    }

    /// Create an error result from ErrorCode
    static Result Err(ErrorCode code) {
        Result r;
        r.error_ = MakeError(to_string(code));
        return r;
    }

    /// Check if result is ok
    [[nodiscard]] bool ok() const {
        return value_.has_value();
    }

    /// Get the value (throws if error)
    [[nodiscard]] T& value() {
        if (!value_.has_value()) {
            throw std::runtime_error("Called value() on error Result");
        }
        return *value_;
    }

    [[nodiscard]] const T& value() const {
        if (!value_.has_value()) {
            throw std::runtime_error("Called value() on error Result");
        }
        return *value_;
    }

    /// Get the error (throws if ok)
    [[nodiscard]] ErrorDTO& error() {
        if (!error_.has_value()) {
            throw std::runtime_error("Called error() on ok Result");
        }
        return *error_;
    }

    [[nodiscard]] const ErrorDTO& error() const {
        if (!error_.has_value()) {
            throw std::runtime_error("Called error() on ok Result");
        }
        return *error_;
    }

    /// Get value or default
    T value_or(T default_val) const {
        if (value_.has_value()) {
            return *value_;
        }
        return default_val;
    }
};

// Specialization for void results
template <>
struct Result<void> {
private:
    bool ok_;
    ErrorDTO error_;

public:
    /// Create a successful result
    static Result Ok() {
        Result r;
        r.ok_ = true;
        return r;
    }

    /// Create an error result
    static Result Err(const ErrorDTO& err) {
        Result r;
        r.ok_ = false;
        r.error_ = err;
        return r;
    }

    static Result Err(ErrorDTO&& err) {
        Result r;
        r.ok_ = false;
        r.error_ = std::move(err);
        return r;
    }

    /// Create an error result from ErrorCode
    static Result Err(ErrorCode code) {
        Result r;
        r.ok_ = false;
        r.error_ = MakeError(to_string(code));
        return r;
    }

    /// Check if result is ok
    [[nodiscard]] bool ok() const {
        return ok_;
    }

    /// Get the error (throws if ok)
    [[nodiscard]] ErrorDTO& error() {
        if (ok_) {
            throw std::runtime_error("Called error() on ok Result");
        }
        return error_;
    }

    [[nodiscard]] const ErrorDTO& error() const {
        if (ok_) {
            throw std::runtime_error("Called error() on ok Result");
        }
        return error_;
    }
};

/// Error code string constants

// Request / capability
inline const char* kErrorInvalidRequest = "invalid_request";
inline const char* kErrorMissingReference = "missing_reference";
inline const char* kErrorAmbiguousReference = "ambiguous_reference";
inline const char* kErrorStaleGeneration = "stale_generation";
inline const char* kErrorAuthoringNotReady = "authoring_not_ready";
inline const char* kErrorUnsupportedCapability = "unsupported_capability";
inline const char* kErrorRecoveryActionRejected = "recovery_action_rejected";

// Planning
inline const char* kErrorPlanningFailed = "planning_failed";
inline const char* kErrorPlanningTimeout = "planning_timeout";
inline const char* kErrorIkFailed = "ik_failed";
inline const char* kErrorCartesianIncomplete = "cartesian_incomplete";

// Validation (pre-execution gate)
inline const char* kErrorStartStateMismatch = "start_state_mismatch";
inline const char* kErrorValidationCollision = "validation_collision";
inline const char* kErrorInvalidCollisionRule = "invalid_collision_rule";
inline const char* kErrorContactRuleViolation = "contact_rule_violation";
inline const char* kErrorValidationDeferred = "validation_deferred";
inline const char* kErrorValidationLimitsViolation = "validation_limits_violation";
inline const char* kErrorSceneChangedDuringValidation =
    "scene_changed_during_validation";

// Scene editing
inline const char* kErrorObjectAlreadyExists = "object_already_exists";
inline const char* kErrorObjectNotFound = "object_not_found";
inline const char* kErrorSceneObjectStateConflict =
    "scene_object_state_conflict";

// Execution
inline const char* kErrorExecutionRejected = "execution_rejected";
inline const char* kErrorExecutionNotInFlight = "execution_not_in_flight";
inline const char* kErrorExecutionAborted = "execution_aborted";
inline const char* kErrorExecutionTimeout = "execution_timeout";
inline const char* kErrorStopFailed = "stop_failed";
inline const char* kErrorResetFailed = "reset_failed";
// The runtime collision monitor could not be prepared at dispatch. A critical
// fault with no effect: nothing is sent and the operation needs Reset.
inline const char* kErrorRuntimeCollisionMonitorPrepareFailed =
    "runtime_collision_monitor_prepare_failed";

// Internal
inline const char* kErrorInternalError = "internal_error";
inline const char* kErrorInvariantViolation = "invariant_violation";

// Motion-scoped interrupt outcomes.
// `motion_interrupt_arm_failed` — atomic arm-before-dispatch rejected
// at least one `MotionInterruptScopeDTO`; the execution never reached
// `Executing`. `motion_interrupt_source_active_at_arm` is the specific
// arm-failure reason for `require_inactive_at_arm`. The two
// backend/stop-state failures are emitted when a
// `complete_move_on_signal` trip cannot produce a validated
// `ExecutionStopSnapshotDTO`.
inline const char* kErrorMotionInterruptArmFailed =
    "motion_interrupt_arm_failed";
inline const char* kErrorMotionInterruptSourceActiveAtArm =
    "motion_interrupt_source_active_at_arm";
inline const char* kErrorMotionInterruptBackendStopFailed =
    "motion_interrupt_backend_stop_failed";
inline const char* kErrorMotionInterruptStopStateInvalid =
    "motion_interrupt_stop_state_invalid";

}  // namespace manyforge::core
