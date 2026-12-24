#include <algorithm>
#include <cmath>
#include <limits>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/motion_interrupt/stop_profile_mapper.hpp>
#include <manyforge_core/prepared_participant_stop_plan_codec.hpp>
#include <manyforge_core/resolved_stop_base_plan_codec.hpp>
#include <manyforge_core/stop_timing.hpp>
#include <manyforge_core/types/operation_member_id_json.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

#include "stop_fallback_codec_internal.hpp"

namespace manyforge::core {
namespace {

using content_identity::CanonicalValue;

constexpr std::uint64_t kMaximumSafeUnsignedInteger = 9'007'199'254'740'991ULL;
constexpr std::size_t kMaximumIdentityBytes = 128U;

constexpr std::string_view kPlanInvalid = "prepared_participant_stop_plan_invalid";

/// A plan or context field that breaks the closed Prepare product.
[[noreturn]] void fail(std::string path, const ProblemKind kind) {
  throw ProblemError(std::move(path), kind);
}

/// A mapper's refusal: the plan is invalid because of `cause`.
[[noreturn]] void fail_with(ErrorDTO cause) {
  auto error = MakeError(kPlanInvalid, link::ErrorDetailsValidationProblemT{});
  SetCause(error, std::move(cause));
  throw TypedError(std::move(error));
}

[[nodiscard]] bool portable_identifier(std::string_view value) noexcept {
  if (value.empty() || value.size() > kMaximumIdentityBytes) {
    return false;
  }
  const auto alphanumeric = [](const unsigned char character) noexcept {
    return (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') ||
           (character >= '0' && character <= '9');
  };
  if (!alphanumeric(static_cast<unsigned char>(value.front()))) {
    return false;
  }
  return std::all_of(value.begin() + 1, value.end(), [&](const char character) {
    return alphanumeric(static_cast<unsigned char>(character)) || character == '.' ||
           character == '_' || character == '-';
  });
}

[[nodiscard]] constexpr std::string_view interrupt_mode_string(
    MotionInterruptStopMode value) noexcept {
  switch (value) {
    case MotionInterruptStopMode::kSpringBackHold:
      return "spring_back_hold";
    case MotionInterruptStopMode::kSoftOnPath:
      return "soft_on_path";
    case MotionInterruptStopMode::kHardDeceleration:
      return "hard_deceleration";
    case MotionInterruptStopMode::kSpringBackFast:
      return "spring_back_fast";
  }
  return {};
}

/// The path of prepared stage `index`'s contract parameters.
[[nodiscard]] std::string stage_path(const std::size_t index) {
  return "stage_commands[" + std::to_string(index) + "].validated_contract_parameters";
}

void require_identifier(std::string_view value, std::string path) {
  if (!portable_identifier(value)) {
    fail(std::move(path), ProblemKind::invalid_identifier);
  }
}

[[nodiscard]] CanonicalValue safe_unsigned(std::uint64_t value) {
  if (value > kMaximumSafeUnsignedInteger) {
    fail("operation_revision", ProblemKind::out_of_range);
  }
  return CanonicalValue(static_cast<double>(value));
}

[[nodiscard]] CanonicalValue json_value(const JsonValueDTO& value) {
  return std::visit(
      [](const auto& item) -> CanonicalValue {
        using Item = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<Item, std::nullptr_t>) {
          return CanonicalValue(nullptr);
        } else if constexpr (std::is_same_v<Item, bool> || std::is_same_v<Item, double> ||
                             std::is_same_v<Item, std::string>) {
          return CanonicalValue(item);
        } else if constexpr (std::is_same_v<Item, JsonValueDTO::Array>) {
          CanonicalValue::Array result;
          result.reserve(item.size());
          for (const auto& child : item) {
            result.emplace_back(json_value(child));
          }
          return CanonicalValue(std::move(result));
        } else {
          CanonicalValue::Object result;
          result.reserve(item.size());
          for (const auto& [name, child] : item) {
            result.emplace_back(name, json_value(child));
          }
          return CanonicalValue(std::move(result));
        }
      },
      value.value);
}

[[nodiscard]] CanonicalValue json_object(const JsonObjectDTO& object) {
  JsonValueDTO wrapper;
  wrapper.value = object;
  return json_value(wrapper);
}

[[nodiscard]] JsonObjectDTO acceleration_value(const CoordinateAccelerationDTO& acceleration) {
  return std::visit(
      [](const auto& value) -> JsonObjectDTO {
        if constexpr (requires { value.value_rad_s2; }) {
          return {{"coordinate_kind", JsonValueDTO{std::string("angular_rad_s2")}},
                  {"value_rad_s2", JsonValueDTO{value.value_rad_s2}}};
        } else {
          return {{"coordinate_kind", JsonValueDTO{std::string("linear_m_s2")}},
                  {"value_m_s2", JsonValueDTO{value.value_m_s2}}};
        }
      },
      acceleration);
}

[[nodiscard]] JsonObjectDTO velocity_value(const CoordinateVelocityDTO& velocity) {
  return std::visit(
      [](const auto& value) -> JsonObjectDTO {
        if constexpr (requires { value.value_rad_s; }) {
          return {{"coordinate_kind", JsonValueDTO{std::string("angular_rad_s")}},
                  {"value_rad_s", JsonValueDTO{value.value_rad_s}}};
        } else {
          return {{"coordinate_kind", JsonValueDTO{std::string("linear_m_s")}},
                  {"value_m_s", JsonValueDTO{value.value_m_s}}};
        }
      },
      velocity);
}

[[nodiscard]] JsonObjectDTO jerk_value(const CoordinateJerkDTO& jerk) {
  return std::visit(
      [](const auto& value) -> JsonObjectDTO {
        if constexpr (requires { value.value_rad_s3; })
          return {{"coordinate_kind", JsonValueDTO{std::string("angular_rad_s3")}},
                  {"value_rad_s3", JsonValueDTO{value.value_rad_s3}}};
        else
          return {{"coordinate_kind", JsonValueDTO{std::string("linear_m_s3")}},
                  {"value_m_s3", JsonValueDTO{value.value_m_s3}}};
      },
      jerk);
}

[[nodiscard]] JsonObjectDTO contract_parameters_value(
    const MotionControlledStopContractParametersDTO& parameters) {
  return std::visit(
      [](const auto& selected) {
        using Selected = std::decay_t<decltype(selected)>;
        JsonObjectDTO result{
            {"stop_mode", JsonValueDTO{std::string(to_string(selected.stop_mode))}}};
        JsonValueDTO::Array limits;
        limits.reserve(selected.per_resource_limits.size());
        for (const auto& limit : selected.per_resource_limits) {
          JsonObjectDTO row{{"resource_id", JsonValueDTO{limit.resource_id.value()}},
                            {"settle_velocity_threshold",
                             JsonValueDTO{velocity_value(limit.settle_velocity_threshold)}}};
          if constexpr (!std::is_same_v<Selected, HardDecelerationStopParametersDTO>) {
            row.emplace("max_deceleration",
                        JsonValueDTO{acceleration_value(limit.max_deceleration)});
            if (limit.max_jerk) row.emplace("max_jerk", JsonValueDTO{jerk_value(*limit.max_jerk)});
          }
          limits.emplace_back(JsonValueDTO{std::move(row)});
        }
        result.emplace("per_resource_limits", JsonValueDTO{std::move(limits)});
        if constexpr (!std::is_same_v<Selected, HardDecelerationStopParametersDTO>) {
          result.emplace("deceleration_time_s", JsonValueDTO{selected.deceleration_time_s});
          if (selected.max_stop_time_s.has_value())
            result.emplace("max_stop_time_s", JsonValueDTO{*selected.max_stop_time_s});
          result.emplace("jerk_limits_enabled", JsonValueDTO{selected.jerk_limits_enabled});
          result.emplace("allow_natural_completion_on_short_path",
                         JsonValueDTO{selected.allow_natural_completion_on_short_path});
        }
        if constexpr (!std::is_same_v<Selected, HardDecelerationStopParametersDTO>) {
          if (!selected.fallback_stop_modes.empty()) {
            JsonValueDTO::Array modes;
            for (const auto mode : selected.fallback_stop_modes)
              modes.push_back(JsonValueDTO{std::string(to_string(mode))});
            result.emplace("fallback_stop_modes", JsonValueDTO{std::move(modes)});
          }
        }
        return result;
      },
      parameters);
}

[[nodiscard]] CanonicalValue coordinate_acceleration_value(const CoordinateAccelerationDTO& value) {
  return json_object(acceleration_value(value));
}

[[nodiscard]] CanonicalValue coordinate_velocity_value(const CoordinateVelocityDTO& value) {
  return json_object(velocity_value(value));
}

[[nodiscard]] CanonicalValue profile_value(const MotionInterruptStopProfileDTO& profile) {
  CanonicalValue::Object fields{
      {"profile_id", CanonicalValue(profile.profile_id)},
      {"stop_mode", CanonicalValue(std::string(interrupt_mode_string(profile.stop_mode)))},
      {"allow_natural_completion_on_short_path",
       CanonicalValue(profile.allow_natural_completion_on_short_path)},
      {"require_backend_confirmation", CanonicalValue(profile.require_backend_confirmation)}};
  if (profile.jerk_limits_enabled)
    fields.emplace_back("jerk_limits_enabled", CanonicalValue(*profile.jerk_limits_enabled));
  if (!profile.per_joint_max_jerk.empty()) {
    CanonicalValue::Object limits;
    for (const auto& [joint, limit] : profile.per_joint_max_jerk)
      limits.emplace_back(joint, json_object(jerk_value(limit)));
    fields.emplace_back("per_joint_max_jerk", CanonicalValue(std::move(limits)));
  }
  if (profile.deceleration_time_s.has_value()) {
    fields.emplace_back("deceleration_time_s", CanonicalValue(*profile.deceleration_time_s));
  }
  if (profile.max_stop_time_s.has_value()) {
    fields.emplace_back("max_stop_time_s", CanonicalValue(*profile.max_stop_time_s));
  }
  if (!profile.per_joint_max_deceleration.empty()) {
    CanonicalValue::Object limits;
    limits.reserve(profile.per_joint_max_deceleration.size());
    for (const auto& [joint, limit] : profile.per_joint_max_deceleration) {
      limits.emplace_back(joint, coordinate_acceleration_value(limit));
    }
    fields.emplace_back("per_joint_max_deceleration", CanonicalValue(std::move(limits)));
  }
  if (!profile.fallback_stop_modes.empty()) {
    CanonicalValue::Array modes;
    for (const auto mode : profile.fallback_stop_modes)
      modes.emplace_back(std::string(interrupt_mode_string(mode)));
    fields.emplace_back("fallback_stop_modes", CanonicalValue(std::move(modes)));
  }
  if (profile.per_joint_settle_velocity_threshold.has_value()) {
    CanonicalValue::Object thresholds;
    thresholds.reserve(profile.per_joint_settle_velocity_threshold->size());
    for (const auto& [joint, threshold] : *profile.per_joint_settle_velocity_threshold) {
      thresholds.emplace_back(joint, coordinate_velocity_value(threshold));
    }
    fields.emplace_back("per_joint_settle_velocity_threshold",
                        CanonicalValue(std::move(thresholds)));
  }
  if (!profile.diagnostics.empty()) {
    CanonicalValue::Object diagnostics;
    diagnostics.reserve(profile.diagnostics.size());
    for (const auto& [name, scalar] : profile.diagnostics) {
      diagnostics.emplace_back(
          name, std::visit([](const auto& value) { return CanonicalValue(value); }, scalar));
    }
    fields.emplace_back("diagnostics", CanonicalValue(std::move(diagnostics)));
  }
  return CanonicalValue(std::move(fields));
}

struct BaseWireRows final {
  CanonicalValue::Array escalation_stages;
};

[[nodiscard]] BaseWireRows base_wire_rows(const ResolvedStopBasePlanDTO& base_plan) {
  const auto encoded = EncodeResolvedStopBasePlan(base_plan);
  if (!encoded.ok()) {
    fail("resolved_stop_base_plan", ProblemKind::integrity_failed);
  }
  const auto root = content_identity::parse_canonical_json(encoded.value());
  const auto* stages = root.find_object_member("escalation_stages");
  if (stages == nullptr || !stages->is_array()) {
    fail("resolved_stop_base_plan.escalation_stages", ProblemKind::missing);
  }
  return {stages->as_array()};
}

// `base_wire` is the verified base plan's rows (`base_wire_rows`), derived once
// per Make/Verify/Encode call.
[[nodiscard]] CanonicalValue plan_value(const PreparedParticipantStopPlanDTO& plan,
                                        const BaseWireRows& base_wire, bool include_digest) {
  if (base_wire.escalation_stages.size() != plan.stage_commands.size()) {
    fail("stage_commands", ProblemKind::mismatch);
  }
  CanonicalValue::Array stages;
  stages.reserve(plan.stage_commands.size());
  for (std::size_t index = 0U; index < plan.stage_commands.size(); ++index) {
    const auto& stage = plan.stage_commands[index];
    CanonicalValue::Object fields{{"resolved_stage", base_wire.escalation_stages[index]}};
    if (stage.validated_contract_parameters.has_value()) {
      fields.emplace_back("validated_contract_parameters",
                          json_object(*stage.validated_contract_parameters));
      fields.emplace_back("parameter_source",
                          CanonicalValue(std::string(to_string(*stage.parameter_source))));
    }
    stages.emplace_back(std::move(fields));
  }
  CanonicalValue::Object fields{
      {"api_version", CanonicalValue(std::string(kPreparedParticipantStopPlanApiVersion))},
      {"resolved_stop_base_plan_id", CanonicalValue(plan.resolved_stop_base_plan_id.value())},
      {"operation_id", CanonicalValue(static_cast<double>(plan.operation_id.value()))},
      {"operation_revision", safe_unsigned(plan.operation_revision.value())},
      {"participant_id", OperationParticipantIdValue(plan.participant_id)},
      {"program_revision", CanonicalValue(plan.program_revision.value())},
      {"program_binding_id", CanonicalValue(plan.program_binding_id.value())},
      {"program_run_id", plan.program_run_id
                             ? CanonicalValue(static_cast<double>(plan.program_run_id->value()))
                             : CanonicalValue(nullptr)},
      {"participant_stop_profile_purpose",
       CanonicalValue(std::string(to_string(plan.participant_stop_profile_purpose)))},
      {"stage_commands", CanonicalValue(std::move(stages))}};
  if (plan.participant_stop_profile.has_value()) {
    fields.emplace_back("participant_stop_profile", profile_value(*plan.participant_stop_profile));
  }
  if (plan.motion_interrupt_scope_id.has_value()) {
    fields.emplace_back("motion_interrupt_scope_id",
                        CanonicalValue(*plan.motion_interrupt_scope_id));
  }
  if (include_digest) {
    fields.emplace_back("participant_stop_invocation_plan_digest",
                        CanonicalValue(plan.participant_stop_invocation_plan_digest.value()));
  }
  return detail::stop_fallback_wire_fields(CanonicalValue(std::move(fields)));
}

[[nodiscard]] ContentDigest computed_digest(const PreparedParticipantStopPlanDTO& plan,
                                            const BaseWireRows& base_wire) {
  return ContentDigest(content_identity::framed_sha256(kParticipantStopInvocationPlanIdentityDomain,
                                                       kPreparedParticipantStopPlanApiVersion,
                                                       plan_value(plan, base_wire, false)));
}

void validate_context(const PreparedParticipantStopPlanContextDTO& context) {
  if (!context.operation_id.nonzero() ||
      context.operation_id.value() > kMaximumSafeUnsignedInteger) {
    fail("operation_id", ProblemKind::invalid_identifier);
  }
  if (!context.operation_revision.nonzero() ||
      context.operation_revision.value() > kMaximumSafeUnsignedInteger) {
    fail("operation_revision", ProblemKind::invalid_identifier);
  }
  if (!context.participant_id.nonzero() ||
      context.participant_id.operation_id.value() > kMaximumSafeUnsignedInteger) {
    fail("participant_id", ProblemKind::invalid_identifier);
  }
  if (!content_identity::is_sha256_digest(context.program_revision.value())) {
    fail("program_revision", ProblemKind::invalid_identifier);
  }
  if (!content_identity::is_sha256_digest(context.program_binding_id.value())) {
    fail("program_binding_id", ProblemKind::invalid_identifier);
  }
  if (context.program_run_id && (!context.program_run_id->nonzero() ||
                                 context.program_run_id->value() > 9'007'199'254'740'991ULL)) {
    fail("program_run_id", ProblemKind::invalid_identifier);
  }
  if (to_string(context.participant_stop_profile_purpose).empty()) {
    fail("participant_stop_profile_purpose", ProblemKind::invalid_value);
  }
  const bool profile_present = context.participant_stop_profile.has_value();
  const bool ordinary =
      context.participant_stop_profile_purpose == ParticipantStopProfilePurposeDTO::kOrdinary;
  const bool scope = context.participant_stop_profile_purpose ==
                     ParticipantStopProfilePurposeDTO::kMotionInterruptScope;
  if (profile_present == ordinary || context.motion_interrupt_scope_id.has_value() != scope) {
    fail("participant_stop_profile_purpose", ProblemKind::mismatch);
  }
  if (scope) {
    require_identifier(*context.motion_interrupt_scope_id, "motion_interrupt_scope_id");
  }
}

}  // namespace

namespace detail {
struct VerifiedParticipantStopPlanMint final {
  struct Sealed final {
    PreparedParticipantStopPlanDTO plan;
    std::string canonical;
  };
  [[nodiscard]] static VerifiedParticipantStopPlan Mint(PreparedParticipantStopPlanDTO plan,
                                                        std::string canonical) {
    auto sealed = std::make_shared<const Sealed>(Sealed{std::move(plan), std::move(canonical)});
    const auto* bytes = &sealed->canonical;
    return VerifiedParticipantStopPlan(
        std::shared_ptr<const PreparedParticipantStopPlanDTO>(sealed, &sealed->plan), bytes);
  }
};
}  // namespace detail

Result<VerifiedParticipantStopPlan> MakePreparedParticipantStopPlan(
    const ResolvedStopBasePlanDTO& verified_base_plan,
    PreparedParticipantStopPlanContextDTO context,
    std::span<const RuntimeResourceBindingDTO> resources,
    std::span<const HardStopResourceLimitDTO> retained_default_limits) {
  try {
    // One verification and encoding of the base plan serves the whole Make.
    const auto base_wire = base_wire_rows(verified_base_plan);
    validate_context(context);

    std::optional<JsonObjectDTO> mapped_parameters;
    if (context.participant_stop_profile.has_value()) {
      auto frozen = resolve_motion_interrupt_stop_jerk_limits(*context.participant_stop_profile);
      if (!frozen.ok()) fail_with(std::move(frozen.error()));
      context.participant_stop_profile = std::move(frozen.value());
      const auto& nominal = verified_base_plan.escalation_stages.front();
      if (nominal.containment_command.command_kind !=
              StopContainmentCommandKind::kMotionControlledStop ||
          !nominal.containment_command.provider_contract_ref.has_value() ||
          nominal.containment_command.provider_contract_ref->contract_schema_id.value() !=
              kMotionControlledStopContractSchemaId ||
          nominal.containment_command.provider_contract_ref->contract_schema_revision.value() !=
              kMotionControlledStopContractSchemaRevision) {
        fail("participant_stop_profile", ProblemKind::mismatch);
      }
      if (!context.participant_stop_profile->fallback_stop_modes.empty()) {
        const auto& qualification = nominal.command_qualification.controlled_substitution_contract;
        if (!qualification)
          fail("participant_stop_profile.fallback_stop_modes", ProblemKind::unsupported);
        for (const auto mode : context.participant_stop_profile->fallback_stop_modes) {
          if (std::none_of(qualification->fallback_stop_modes.begin(),
                           qualification->fallback_stop_modes.end(), [&](const auto allowed) {
                             return interrupt_mode_string(mode) == to_string(allowed);
                           }))
            fail("participant_stop_profile.fallback_stop_modes", ProblemKind::unsupported);
        }
      }
      auto mapped = map_motion_interrupt_stop_profile_to_contract_parameters(
          *context.participant_stop_profile, context.node_category, resources,
          retained_default_limits);
      if (!mapped.ok()) {
        fail_with(std::move(mapped.error()));
      }
      mapped_parameters = contract_parameters_value(mapped.value());
    }

    PreparedParticipantStopPlanDTO plan{ContentDigest("pending"),
                                        verified_base_plan.resolved_stop_base_plan_id,
                                        std::move(context.operation_id),
                                        context.operation_revision,
                                        context.participant_id,
                                        std::move(context.program_revision),
                                        std::move(context.program_binding_id),
                                        std::move(context.program_run_id),
                                        std::move(context.participant_stop_profile),
                                        context.participant_stop_profile_purpose,
                                        std::move(context.motion_interrupt_scope_id),
                                        {}};
    plan.stage_commands.reserve(verified_base_plan.escalation_stages.size());
    for (std::size_t index = 0U; index < verified_base_plan.escalation_stages.size(); ++index) {
      const auto& resolved = verified_base_plan.escalation_stages[index];
      const bool provider_contract = resolved.containment_command.provider_contract_ref.has_value();
      PreparedStopStageCommandDTO prepared{resolved, std::nullopt, std::nullopt};
      if (provider_contract) {
        if (index == 0U && mapped_parameters.has_value()) {
          prepared.validated_contract_parameters = std::move(mapped_parameters);
          prepared.parameter_source = StopStageParameterSourceDTO::kParticipantProfileMapping;
        } else {
          if (!resolved.default_contract_parameters.has_value()) {
            fail(stage_path(index), ProblemKind::missing);
          }
          prepared.validated_contract_parameters = resolved.default_contract_parameters;
          prepared.parameter_source = StopStageParameterSourceDTO::kDeploymentDefault;
          if (resolved.containment_command.command_kind ==
              StopContainmentCommandKind::kMotionControlledStop) {
            const auto& contract = *resolved.containment_command.provider_contract_ref;
            if (contract.contract_schema_id.value() != kMotionControlledStopContractSchemaId ||
                contract.contract_schema_revision.value() !=
                    kMotionControlledStopContractSchemaRevision)
              fail(stage_path(index), ProblemKind::mismatch);
            const auto profile = map_motion_controlled_stop_contract_parameters_to_profile(
                *resolved.default_contract_parameters, resources, "deployment_default");
            if (!profile.ok()) fail_with(profile.error());
            const auto mapped = map_motion_interrupt_stop_profile_to_contract_parameters(
                profile.value(), context.node_category, resources, retained_default_limits);
            if (!mapped.ok()) fail_with(mapped.error());
            prepared.validated_contract_parameters = contract_parameters_value(mapped.value());
          }
        }
      }
      plan.stage_commands.push_back(std::move(prepared));
    }
    plan.participant_stop_invocation_plan_digest = computed_digest(plan, base_wire);
    auto bytes = content_identity::canonical_json(plan_value(plan, base_wire, true));
    if (bytes.size() > content_identity::kMaximumCanonicalJsonBytes) {
      fail("", ProblemKind::too_large);
    }
    static_cast<void>(content_identity::parse_canonical_json(bytes));
    return Result<VerifiedParticipantStopPlan>::Ok(
        detail::VerifiedParticipantStopPlanMint::Mint(std::move(plan), std::move(bytes)));
  } catch (const ProblemError& problem) {
    return Result<VerifiedParticipantStopPlan>::Err(problem.AsError(kPlanInvalid));
  } catch (const TypedError& refused) {
    return Result<VerifiedParticipantStopPlan>::Err(refused.error());
  } catch (const std::exception&) {
    return Result<VerifiedParticipantStopPlan>::Err(
        MakeError(kPlanInvalid, ErrorReason::canonicalization_failed,
                  link::ErrorDetailsValidationProblemT{}));
  }
}

}  // namespace manyforge::core
