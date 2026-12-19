#include <algorithm>
#include <cmath>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/prepared_motion_evidence_codec.hpp>
#include <manyforge_core/prepared_planning_codec.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <stdexcept>
#include <utility>

namespace manyforge::core {
namespace {

using content_identity::CanonicalValue;
constexpr double kMaximumSafeInteger = 9'007'199'254'740'991.0;
constexpr std::size_t kMaximumIdentityBytes = 128U;

constexpr std::string_view kInvalidCode = "prepared_motion_evidence_invalid";

[[noreturn]] void fail(const ErrorReason reason) {
  throw TypedError(MakeError(kInvalidCode, reason));
}

[[nodiscard]] CanonicalValue numbers(const std::vector<double>& values) {
  CanonicalValue::Array result;
  result.reserve(values.size());
  for (const double value : values) {
    if (!std::isfinite(value)) fail(ErrorReason::finite_number_required);
    result.emplace_back(value);
  }
  return CanonicalValue(std::move(result));
}

[[nodiscard]] bool portable_identifier(std::string_view value) noexcept {
  if (value.empty() || value.size() > kMaximumIdentityBytes) return false;
  const auto alpha_numeric = [](unsigned char character) {
    return (character >= '0' && character <= '9') || (character >= 'A' && character <= 'Z') ||
           (character >= 'a' && character <= 'z');
  };
  if (!alpha_numeric(static_cast<unsigned char>(value.front()))) return false;
  return std::all_of(value.begin() + 1, value.end(), [&](char character) {
    return alpha_numeric(static_cast<unsigned char>(character)) || character == '.' ||
           character == '_' || character == '-';
  });
}

void require_digest(std::string_view value, const ErrorReason reason) {
  if (!content_identity::is_sha256_digest(value)) fail(reason);
}

[[nodiscard]] CanonicalValue provider_binding_value(const PlannerCapabilityBindingDTO& value) {
  return CanonicalValue(CanonicalValue::Object{
      {"capability_id", CanonicalValue(value.capability_id.value())},
      {"capability_definition_revision",
       CanonicalValue(value.capability_definition_revision.value())},
      {"capability_provider_binding_id",
       CanonicalValue(value.capability_provider_binding_id.value())},
      {"capability_provider_binding_revision",
       CanonicalValue(value.capability_provider_binding_revision.value())},
      {"provider_instance_id", CanonicalValue(value.provider_instance_id.value())},
      {"provider_manifest_id", CanonicalValue(value.provider_manifest_id.value())},
      {"provider_manifest_revision", CanonicalValue(value.provider_manifest_revision.value())},
      {"provider_runtime_unit_id", CanonicalValue(value.provider_runtime_unit_id.value())},
      {"provider_runtime_epoch", CanonicalValue(value.provider_runtime_epoch.value())}});
}

[[nodiscard]] CanonicalValue planning_value(const PreparedMotionPlanningEvidenceDTO& value,
                                            const MovingReplacementInputDTO* replacement) {
  auto plan_result = PreparedPlanResultValue(value.planning_result, replacement);
  if (!plan_result.ok() || !value.planning_result.trajectory.has_value() ||
      value.planning_result.error.has_value()) {
    fail(ErrorReason::accepted_planning_result_required);
  }
  return CanonicalValue(CanonicalValue::Object{
      {"planning_result", std::move(plan_result.value())},
      {"planning_attempt_index", CanonicalValue(static_cast<double>(value.planning_attempt_index))},
      {"planner_capability_binding", provider_binding_value(value.planner_capability_binding)}});
}

[[nodiscard]] CanonicalValue revision_value(const CollisionWorldRevision& value) {
  if (value.revision_id == 0U || static_cast<double>(value.revision_id) > kMaximumSafeInteger) {
    fail(ErrorReason::collision_world_revision_id_invalid);
  }
  require_digest(value.content_hash, ErrorReason::collision_world_content_hash_invalid);
  return CanonicalValue(CanonicalValue::Object{
      {"revision_id", CanonicalValue(static_cast<double>(value.revision_id))},
      {"content_hash", CanonicalValue(value.content_hash)}});
}

[[nodiscard]] CanonicalValue revision_value(const CollisionPolicyRevision& value) {
  if (value.revision_id == 0U || static_cast<double>(value.revision_id) > kMaximumSafeInteger) {
    fail(ErrorReason::collision_policy_revision_id_invalid);
  }
  require_digest(value.content_hash, ErrorReason::collision_policy_content_hash_invalid);
  return CanonicalValue(CanonicalValue::Object{
      {"revision_id", CanonicalValue(static_cast<double>(value.revision_id))},
      {"content_hash", CanonicalValue(value.content_hash)}});
}

[[nodiscard]] CanonicalValue decision_value(const CollisionDecision& value) {
  if (!value.accepted || value.severity != CollisionDecisionSeverity::kNone ||
      value.action != CollisionDecisionAction::kDispatch || value.first_failing_waypoint ||
      value.first_failing_time_ns || !value.collision_world_revision || value.failure_archive_id) {
    fail(ErrorReason::accepted_collision_decision_required);
  }
  CanonicalValue::Object decision{
      {"accepted", CanonicalValue(true)},
      {"severity", CanonicalValue("none")},
      {"action", CanonicalValue("dispatch")},
      {"collision_world_revision", revision_value(*value.collision_world_revision)}};
  // The occupancy map revision the validation was pinned to (OD-649): its
  // publication count, never its content. A world without a map encodes as
  // before.
  if (value.occupancy_map_revision) {
    decision.emplace_back("occupancy_map_revision",
                          CanonicalValue(static_cast<double>(*value.occupancy_map_revision)));
  }
  return CanonicalValue(std::move(decision));
}

[[nodiscard]] bool same_revision(const CollisionWorldRevision& lhs,
                                 const CollisionWorldRevision& rhs) noexcept {
  return lhs.revision_id == rhs.revision_id && lhs.content_hash == rhs.content_hash;
}

[[nodiscard]] CanonicalValue cartesian_fidelity_value(
    const std::optional<CartesianFidelityMetricsDTO>& value) {
  if (!value) return CanonicalValue(nullptr);
  if (!valid_cartesian_fidelity_metrics(*value)) fail(ErrorReason::cartesian_fidelity_metrics_invalid);
  return CanonicalValue(CanonicalValue::Object{
      {"certified_max_rotation_error_rad", CanonicalValue(value->certified_max_rotation_error_rad)},
      {"certified_max_translation_error_m",
       CanonicalValue(value->certified_max_translation_error_m)},
      {"measured_max_rotation_error_rad", CanonicalValue(value->measured_max_rotation_error_rad)},
      {"measured_max_translation_error_m", CanonicalValue(value->measured_max_translation_error_m)},
      {"requested_rotation_tolerance_rad", CanonicalValue(value->requested_rotation_tolerance_rad)},
      {"requested_translation_tolerance_m",
       CanonicalValue(value->requested_translation_tolerance_m)},
      {"unsampled_rotation_bound_rad", CanonicalValue(value->unsampled_rotation_bound_rad)},
      {"unsampled_translation_bound_m", CanonicalValue(value->unsampled_translation_bound_m)},
  });
}

[[nodiscard]] CanonicalValue metrics_value(const TrajectoryValidationMetricsDTO& metrics) {
  const auto metrics_valid = [](const std::vector<double>& values) {
    return std::all_of(values.begin(), values.end(),
                       [](const double item) { return std::isfinite(item) && item >= 0.0; });
  };
  if (!std::isfinite(metrics.trajectory_duration_s) || metrics.trajectory_duration_s < 0.0 ||
      metrics.peak_abs_joint_velocity_rad_s.empty() ||
      !metrics_valid(metrics.peak_abs_joint_velocity_rad_s) ||
      (!metrics.peak_abs_joint_acceleration_rad_s2.empty() &&
       metrics.peak_abs_joint_acceleration_rad_s2.size() !=
           metrics.peak_abs_joint_velocity_rad_s.size()) ||
      !metrics_valid(metrics.peak_abs_joint_acceleration_rad_s2) ||
      (metrics.peak_tcp_linear_speed_mps.has_value() &&
       (!std::isfinite(*metrics.peak_tcp_linear_speed_mps) ||
        *metrics.peak_tcp_linear_speed_mps < 0.0)) ||
      (metrics.cartesian_fidelity_metrics.has_value() &&
       !valid_cartesian_fidelity_metrics(*metrics.cartesian_fidelity_metrics)) ||
      (metrics.peak_tcp_linear_speed_frame.has_value() &&
       (metrics.peak_tcp_linear_speed_frame->empty() ||
        !metrics.peak_tcp_linear_speed_mps.has_value()))) {
    fail(ErrorReason::trajectory_validation_metrics_invalid);
  }
  CanonicalValue::Object metrics_fields{
      {"peak_abs_joint_acceleration_rad_s2",
       metrics.peak_abs_joint_acceleration_rad_s2.empty()
           ? CanonicalValue(nullptr)
           : numbers(metrics.peak_abs_joint_acceleration_rad_s2)},
      {"peak_abs_joint_velocity_rad_s", numbers(metrics.peak_abs_joint_velocity_rad_s)},
      {"peak_tcp_linear_speed_mps", metrics.peak_tcp_linear_speed_mps.has_value()
                                        ? CanonicalValue(*metrics.peak_tcp_linear_speed_mps)
                                        : CanonicalValue(nullptr)},
      {"trajectory_duration_s", CanonicalValue(metrics.trajectory_duration_s)},
  };
  if (metrics.cartesian_fidelity_metrics)
    metrics_fields.emplace_back("cartesian_fidelity_metrics",
                                cartesian_fidelity_value(metrics.cartesian_fidelity_metrics));
  if (metrics.peak_tcp_linear_speed_frame)
    metrics_fields.emplace_back("peak_tcp_linear_speed_frame",
                                CanonicalValue(*metrics.peak_tcp_linear_speed_frame));
  return CanonicalValue(std::move(metrics_fields));
}

void validate_piece_diagnostics(const MovingReplacementValidationEvidenceDTO& pair) {
  // Only the complete candidate carries authored-path fidelity authority.
  if (pair.unchanged_prefix.cartesian_fidelity_metrics ||
      pair.changed_future.cartesian_fidelity_metrics)
    fail(ErrorReason::moving_replacement_piece_fidelity_forbidden);
}

[[nodiscard]] CanonicalValue validation_value(const PreparedMotionValidationEvidenceDTO& value) {
  if (!portable_identifier(value.validation_revision.value()) || !value.noncollision_result.valid ||
      value.noncollision_result.error || !value.noncollision_result.trajectory_metrics ||
      !value.collision_decision.collision_world_revision ||
      !same_revision(*value.collision_decision.collision_world_revision,
                     value.collision_world_revision)) {
    fail(ErrorReason::accepted_validation_evidence_required);
  }
  CanonicalValue::Object noncollision{
      {"trajectory_metrics", metrics_value(*value.noncollision_result.trajectory_metrics)},
      {"valid", CanonicalValue(true)}};
  if (value.noncollision_result.moving_replacement) {
    const auto& pair = *value.noncollision_result.moving_replacement;
    validate_piece_diagnostics(pair);
    noncollision.emplace_back("moving_replacement",
                              CanonicalValue(CanonicalValue::Object{
                                  {"unchanged_prefix", metrics_value(pair.unchanged_prefix)},
                                  {"changed_future", metrics_value(pair.changed_future)}}));
  }
  return CanonicalValue(CanonicalValue::Object{
      {"validation_revision", CanonicalValue(value.validation_revision.value())},
      {"noncollision_result", CanonicalValue(std::move(noncollision))},
      {"collision_world_revision", revision_value(value.collision_world_revision)},
      {"collision_policy_revision", revision_value(value.collision_policy_revision)},
      {"collision_decision", decision_value(value.collision_decision)}});
}

template <class Value, class Encoder>
[[nodiscard]] Result<CanonicalValue> build(const Value& value, Encoder&& encoder) {
  try {
    return Result<CanonicalValue>::Ok(encoder(value));
  } catch (const std::exception& error) {
    return Result<CanonicalValue>::Err(CauseOf(error, kInvalidCode, {}));
  }
}

template <class Value, class Encoder>
[[nodiscard]] Result<std::string> encode(const Value& value, Encoder&& encoder) {
  try {
    const auto bytes = content_identity::canonical_json(encoder(value));
    if (bytes.size() > content_identity::kMaximumCanonicalJsonBytes) {
      fail(ErrorReason::canonical_byte_bound_exceeded);
    }
    return Result<std::string>::Ok(bytes);
  } catch (const std::exception& error) {
    return Result<std::string>::Err(CauseOf(error, kInvalidCode, {}));
  }
}

}  // namespace

Result<CanonicalValue> PreparedMotionPlanningEvidenceValue(
    const PreparedMotionPlanningEvidenceDTO& value, const MovingReplacementInputDTO* replacement) {
  return build(value,
               [replacement](const auto& item) { return planning_value(item, replacement); });
}

Result<CanonicalValue> PreparedMotionValidationEvidenceValue(
    const PreparedMotionValidationEvidenceDTO& value) {
  return build(value, validation_value);
}

Result<std::string> EncodePreparedMotionPlanningEvidence(
    const PreparedMotionPlanningEvidenceDTO& value, const MovingReplacementInputDTO* replacement) {
  return encode(value,
                [replacement](const auto& item) { return planning_value(item, replacement); });
}

Result<std::string> EncodePreparedMotionValidationEvidence(
    const PreparedMotionValidationEvidenceDTO& value) {
  return encode(value, validation_value);
}

}  // namespace manyforge::core
