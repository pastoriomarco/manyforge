#include "manyforge_headless/owner_publication.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <manyforge_core/types/active_bundle_publication.hpp>
#include <manyforge_core/types/collision.hpp>
#include <manyforge_core/types/configuration_fence.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/logical_scene_snapshot.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/io_signal_catalog.hpp>
#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>
#include <manyforge_component_manager/manager_problem.hpp>

namespace manyforge::headless {
namespace {

namespace component_manager = manyforge::component_manager;
namespace content_identity = manyforge::content_identity;
namespace core = manyforge::core;

using content_identity::CanonicalValue;

constexpr std::uint64_t kMaximumSafeInteger = 9007199254740991ULL;
constexpr std::string_view kProducer = "headless_api";

/// One publication refusal: the document path that failed and the kind of
/// wrongness (the Headless API's boundary reports the code it always has).
[[noreturn]] void Fail(std::string path, const core::ProblemKind kind) {
  throw core::ProblemError(std::move(path), kind);
}

void Require(const bool condition, const std::string_view path,
             const core::ProblemKind kind) {
  if (!condition) {
    Fail(std::string(path), kind);
  }
}

CanonicalValue Text(const std::string_view value,
                    const std::string_view label) {
  Require(!value.empty(), label, core::ProblemKind::empty);
  return CanonicalValue(std::string(value));
}

CanonicalValue Unsigned(const std::uint64_t value, const std::string_view label,
                        const bool nonzero = false) {
  Require(value <= kMaximumSafeInteger, label, core::ProblemKind::out_of_range);
  Require(!nonzero || value != 0U, label, core::ProblemKind::invalid_value);
  return CanonicalValue(static_cast<double>(value));
}

CanonicalValue OptionalUnsigned(const std::optional<std::uint64_t> value,
                                const std::string_view label) {
  return value.has_value() ? Unsigned(*value, label) : CanonicalValue(nullptr);
}

template <typename StrongId>
CanonicalValue StrongIdArray(const std::vector<StrongId> &values) {
  CanonicalValue::Array result;
  result.reserve(values.size());
  for (const auto &value : values) {
    result.emplace_back(Text(value.value(), "strong identifier"));
  }
  return CanonicalValue(std::move(result));
}

CanonicalValue StringArray(const std::vector<std::string> &values) {
  CanonicalValue::Array result;
  result.reserve(values.size());
  for (const auto &value : values) {
    result.emplace_back(Text(value, "string array entry"));
  }
  return CanonicalValue(std::move(result));
}

CanonicalValue RuntimeContractOfferDigest(const std::string &value) {
  return value.empty() ? CanonicalValue(nullptr) : CanonicalValue(value);
}

CanonicalValue ProjectionRevision(const core::ProjectionRevisionDTO &value) {
  Require(value.valid(), "projection_revision",
          core::ProblemKind::invalid_value);
  return CanonicalValue(CanonicalValue::Object{
      {"graph_revision", CanonicalValue(value.graph_revision.value())},
      {"retained_bundle_id", CanonicalValue(value.retained_bundle_id.value())},
      {"scene_revision",
       CanonicalValue(CanonicalValue::Object{
           {"content_hash",
            CanonicalValue(value.scene_revision.content_hash.value())},
           {"revision_id", Unsigned(value.scene_revision.revision_id,
                                    "scene_revision.revision_id", true)},
           {"scene_id", CanonicalValue(value.scene_revision.scene_id.value())},
       })},
  });
}

CanonicalValue PublicationTransaction(
    const core::ActiveBundlePublicationTransactionRefDTO &value) {
  return std::visit(
      [](const auto &transaction) -> CanonicalValue {
        using T = std::decay_t<decltype(transaction)>;
        if constexpr (std::is_same_v<
                          T, core::NamedApplyPublicationTransactionDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"apply_generation",
               Unsigned(transaction.apply_generation.value(),
                        "apply_generation", true)},
              {"apply_id", Unsigned(transaction.apply_id.value(), "apply_id",
                                    true)},
              {"kind", CanonicalValue("named_apply")},
          });
        } else {
          return CanonicalValue(CanonicalValue::Object{
              {"bootstrap_generation",
               Unsigned(transaction.bootstrap_generation.value(),
                        "bootstrap_generation", true)},
              {"bootstrap_id",
               CanonicalValue(transaction.bootstrap_id.value())},
              {"kind", CanonicalValue("bootstrap")},
          });
        }
      },
      value);
}

CanonicalValue
ActivePublication(const core::ActiveBundlePublicationReceiptDTO &value) {
  Require(value.valid(), "active_publication",
          core::ProblemKind::invalid_value);
  return CanonicalValue(CanonicalValue::Object{
      {"durable_public_pointer_content_digest",
       CanonicalValue(value.durable_public_pointer_content_digest.value())},
      {"projection_revision",
       ProjectionRevision(value.request.candidate_projection_revision)},
      {"publication_generation", Unsigned(value.publication_generation.value(),
                                          "publication_generation", true)},
      {"transaction", PublicationTransaction(value.request.transaction_ref)},
  });
}

CanonicalValue RuntimePlanRow(
    const component_manager::RuntimeUnitConvergencePlanRowDTO &value) {
  Require(value.valid(), "runtime_unit_convergence_plan",
          core::ProblemKind::invalid_value);
  CanonicalValue::Array dependencies;
  dependencies.reserve(value.dependency_runtime_unit_ids.size());
  for (const auto &id : value.dependency_runtime_unit_ids) {
    dependencies.emplace_back(CanonicalValue(id.value()));
  }
  CanonicalValue::Array roles;
  roles.reserve(value.required_runtime_role_ids.size());
  for (const auto &id : value.required_runtime_role_ids) {
    roles.emplace_back(CanonicalValue(id.value()));
  }
  return CanonicalValue(CanonicalValue::Object{
      {"candidate_disposition",
       CanonicalValue(std::string(
           component_manager::ToString(value.candidate_disposition)))},
      {"configuration_identity",
       CanonicalValue(value.configuration_identity.value())},
      {"dependency_runtime_unit_ids", CanonicalValue(std::move(dependencies))},
      {"lifecycle_control",
       CanonicalValue(std::string(core::to_string(value.lifecycle_control)))},
      {"product_contract_id",
       CanonicalValue(value.product_contract_id.value())},
      {"product_contract_revision",
       CanonicalValue(value.product_contract_revision.value())},
      {"product_id", CanonicalValue(value.product_id.value())},
      {"product_identity", CanonicalValue(value.product_identity.value())},
      {"required_runtime_role_ids", CanonicalValue(std::move(roles))},
      {"runtime_profile_id", CanonicalValue(value.runtime_profile_id.value())},
      {"runtime_profile_revision",
       CanonicalValue(value.runtime_profile_revision.value())},
      {"selected_runtime_contract_offer_digest",
       CanonicalValue(value.runtime_contract_offer_digest.value())},
      {"runtime_unit_id", CanonicalValue(value.runtime_unit_id.value())},
      {"status_endpoint_contract_id",
       CanonicalValue(value.status_endpoint_contract_id)},
      {"status_endpoint_contract_revision",
       CanonicalValue(value.status_endpoint_contract_revision)},
      {"status_endpoint_role_id",
       CanonicalValue(value.status_endpoint_role_id.value())},
      {"status_transport", CanonicalValue(value.status_transport)},
  });
}

CanonicalValue
RuntimeObservation(const component_manager::RuntimeUnitObservation &value) {
  CanonicalValue::Object dependency_epochs;
  dependency_epochs.reserve(value.dependency_runtime_epochs().size());
  for (const auto &[runtime_unit_id, runtime_epoch] :
       value.dependency_runtime_epochs()) {
    dependency_epochs.emplace_back(runtime_unit_id,
                                   CanonicalValue(runtime_epoch));
  }
  const auto optional_phase =
      value.source_phase().has_value()
          ? CanonicalValue(
                std::string(component_manager::ToString(*value.source_phase())))
          : CanonicalValue(nullptr);
  const auto optional_health =
      value.source_health().has_value()
          ? CanonicalValue(std::string(
                component_manager::ToString(*value.source_health())))
          : CanonicalValue(nullptr);
  const auto optional_surface =
      value.command_surface_state().has_value()
          ? CanonicalValue(std::string(
                component_manager::ToString(*value.command_surface_state())))
          : CanonicalValue(nullptr);
  CanonicalValue::Object fields{
      {"command_surface_state", optional_surface},
      {"converged", CanonicalValue(value.converged())},
      {"critical_progress_sequence",
       OptionalUnsigned(value.critical_progress_sequence(),
                        "critical_progress_sequence")},
      {"dependency_runtime_epochs",
       CanonicalValue(std::move(dependency_epochs))},
      {"derived_state", CanonicalValue(std::string(component_manager::ToString(
                            value.derived_state())))},
      {"lifecycle_control",
       CanonicalValue(std::string(
           component_manager::ToString(value.lifecycle_control())))},
      {"observed_configuration_identity",
       CanonicalValue(value.observed_configuration_identity())},
      {"observed_product_identity",
       CanonicalValue(value.observed_product_identity())},
      {"process_observation_sequence",
       OptionalUnsigned(value.process_observation_sequence(),
                        "process_observation_sequence")},
      {"process_observer_instance_id",
       CanonicalValue(value.process_observer_instance_id())},
      {"process_presence",
       CanonicalValue(
           std::string(component_manager::ToString(value.process_presence())))},
      {"ready_runtime_role_ids", StringArray(value.ready_runtime_role_ids())},
      {"reason_codes", StringArray(value.reason_codes())},
      {"runtime_epoch", CanonicalValue(value.runtime_epoch())},
      {"runtime_unit_id", CanonicalValue(value.runtime_unit_id())},
      {"source_health", optional_health},
      {"source_phase", optional_phase},
      {"source_reason_codes", StringArray(value.source_reason_codes())},
      {"source_report_sequence",
       OptionalUnsigned(value.source_report_sequence(),
                        "source_report_sequence")},
      {"observed_runtime_contract_offer_digest",
       RuntimeContractOfferDigest(
           value.observed_runtime_contract_offer_digest())},
  };
  // OD-295 (1)(a): the age of the unit's newest report at this observation,
  // information only (no limit applies to it); absent before a first report.
  if (const auto age = value.report_age_ns())
    fields.emplace_back("report_age_ns",
                        Unsigned(std::min(*age, kMaximumSafeInteger),
                                 "report_age_ns"));
  if (value.dropped_host_notice_lines()) {
    const auto count_value = [](const std::uint64_t count) {
      return count <= kMaximumSafeInteger
                 ? Unsigned(count, "host notice drop counter")
                 : CanonicalValue(std::to_string(count));
    };
    fields.emplace_back("dropped_host_notice_lines",
                        count_value(*value.dropped_host_notice_lines()));
    fields.emplace_back("dropped_host_notice_bytes",
                        count_value(*value.dropped_host_notice_bytes()));
  }
  return CanonicalValue(std::move(fields));
}

// The status record carries only the component scope its readers use
// (OD-281): the maintenance mapping in Headless and the component overview.
// The full scope (domains, bindings, resources) stays in the Manager's Apply
// journal; in the status it could make three records outgrow the frame.
CanonicalValue FenceScope(const core::ConfigurationFenceScopeDTO &scope) {
  Require(scope.valid(), "configuration_fence_scope",
          core::ProblemKind::invalid_value);
  return CanonicalValue(CanonicalValue::Object{
      {"controllable_component_ids",
       StrongIdArray(scope.controllable_component_ids)},
  });
}

// `settling`: a journaled success whose admission claim release is still
// pending; it is published as not yet terminal (OD-387).
std::string_view ApplyPhase(
    const component_manager::PersistedManagerApplyStatus &value,
    const bool settling) noexcept {
  if (value.terminal_outcome.has_value() && !settling) {
    return "terminal";
  }
  if (value.fence_released.has_value()) {
    return "fence_released";
  }
  if (value.fence_release_intent.has_value()) {
    return "fence_release_pending";
  }
  if (value.publication_receipt.has_value()) {
    return "active_bundle_published";
  }
  if (value.private_materialization.has_value()) {
    return "private_materialized";
  }
  if (value.latest_runtime_staged_ready.has_value()) {
    return "runtime_staged_ready";
  }
  if (value.runtime_convergence_intent.has_value()) {
    return "runtime_convergence_pending";
  }
  if (value.fence_acceptance.has_value()) {
    return "fence_held";
  }
  if (value.fence_attempt.has_value()) {
    return "fence_acquire_pending";
  }
  if (value.affected_scope.has_value()) {
    return "scope_persisted";
  }
  return "intent_persisted";
}

CanonicalValue
ApplyFence(const component_manager::PersistedManagerApplyStatus &value) {
  std::string_view state = "not_requested";
  if (value.fence_released.has_value()) {
    state = "released";
  } else if (value.fence_release_intent.has_value()) {
    state = "release_pending";
  } else if (value.fence_acceptance.has_value()) {
    state = "held";
  } else if (value.fence_attempt.has_value()) {
    state = "acquire_pending";
  } else if (value.affected_scope.has_value()) {
    state = "scope_persisted";
  }

  const auto scope =
      value.affected_scope.has_value()
          ? FenceScope(value.affected_scope->affected_scope.scope)
          : CanonicalValue(nullptr);
  const auto fence_id =
      value.fence_acceptance.has_value()
          ? CanonicalValue(value.fence_acceptance->accepted_fence
                               .configuration_fence_id.value())
          : CanonicalValue(nullptr);
  const auto fence_generation =
      value.fence_acceptance.has_value()
          ? Unsigned(value.fence_acceptance->accepted_fence
                         .configuration_fence_generation.value(),
                     "configuration_fence_generation", true)
          : CanonicalValue(nullptr);
  return CanonicalValue(CanonicalValue::Object{
      {"acceptance_digest",
       value.fence_acceptance.has_value()
           ? CanonicalValue(value.fence_acceptance->acceptance_digest.value())
           : CanonicalValue(nullptr)},
      {"configuration_fence_generation", fence_generation},
      {"configuration_fence_id", fence_id},
      {"fence_attempt_digest",
       value.fence_attempt.has_value()
           ? CanonicalValue(value.fence_attempt->fence_attempt_digest.value())
           : CanonicalValue(nullptr)},
      {"scope", scope},
      {"state", CanonicalValue(std::string(state))},
  });
}

// `installed_active`: this record's Apply installed the active configuration
// (the active publication's named-Apply number and generation). Only that
// record carries the preparation receipt, the one its readers use (OD-281);
// every other record carries null. The journal keeps every receipt.
CanonicalValue
ApplyStatus(const component_manager::PersistedManagerApplyStatus &value,
            const bool installed_active, const bool settling) {
  const auto &intent = value.intent.intent;
  CanonicalValue prepared_activation(nullptr);
  if (installed_active) {
    try {
      prepared_activation = content_identity::parse_canonical_json(
          intent.prepared_activation.canonical_receipt_json,
          {component_manager::kMaximumManagerApplyPreparedReceiptBytes, 16U,
           4096U});
    } catch (const std::exception &error) {
      throw component_manager::ManagerProblemError(
          "stored_apply_prepared_receipt", core::ProblemKind::integrity_failed,
          std::nullopt, {},
          core::CauseOf(error, "manager_source_invalid", kProducer));
    }
  }
  const auto terminal_state =
      value.terminal_outcome.has_value() && !settling
          ? CanonicalValue(std::string(component_manager::ToString(
                value.terminal_outcome->terminal_outcome.state)))
          : CanonicalValue(nullptr);
  return CanonicalValue(CanonicalValue::Object{
      {"apply_generation",
       Unsigned(intent.apply_generation.value(), "apply_generation", true)},
      {"apply_id", CanonicalValue(static_cast<double>(intent.apply_id.value()))},
      {"candidate_graph_revision",
       CanonicalValue(intent.candidate_graph_revision.value())},
      {"candidate_retained_bundle_id",
       CanonicalValue(intent.candidate_retained_bundle_id.value())},
      {"committed", CanonicalValue(value.publication_receipt.has_value())},
      {"expected_active_projection_revision",
       ProjectionRevision(intent.expected_active_projection_revision)},
      {"fence", ApplyFence(value)},
      {"incomplete", CanonicalValue(!value.terminal_outcome.has_value() || settling)},
      {"intent_digest", CanonicalValue(value.intent.intent_digest.value())},
      {"phase", CanonicalValue(std::string(ApplyPhase(value, settling)))},
      {"prepared_activation", std::move(prepared_activation)},
      {"scene_initialization",
       CanonicalValue(std::string(
           component_manager::ToString(intent.scene_initialization)))},
      {"request",
       CanonicalValue(CanonicalValue::Object{
           {"request_key",
            CanonicalValue(core::RequestKeyText(intent.request_context.request_key))},
           {"source_label",
            CanonicalValue(intent.request_context.source_label)},
       })},
      {"terminal_state", terminal_state},
  });
}

CanonicalValue Pair(const core::CollisionPairId &value) {
  return CanonicalValue(CanonicalValue::Object{
      {"body_a", Text(value.body_a, "collision pair body_a")},
      {"body_b", Text(value.body_b, "collision pair body_b")},
  });
}

CanonicalValue PairArray(const std::vector<core::CollisionPairId> &values) {
  CanonicalValue::Array result;
  result.reserve(values.size());
  for (const auto &value : values) {
    result.emplace_back(Pair(value));
  }
  return CanonicalValue(std::move(result));
}

// The Scene's policy holds no collision rules: those belong to one move.
CanonicalValue CollisionPolicy(const core::CollisionPolicySnapshot &value) {
  return CanonicalValue(CanonicalValue::Object{
      {"allowed_touch_link_pairs", PairArray(value.allowed_touch_link_pairs)},
      {"policy_id", Text(value.policy_id, "collision policy_id")},
      {"require_full_diagnostics",
       CanonicalValue(value.require_full_diagnostics)},
      {"revision",
       CanonicalValue(CanonicalValue::Object{
           {"content_hash",
            Text(value.revision.content_hash, "collision policy content_hash")},
           {"revision_id", Unsigned(value.revision.revision_id,
                                    "collision policy revision_id", true)},
       })},
      {"static_body_ids", StringArray(value.static_body_ids)},
  });
}

CanonicalValue Vector(const core::Vector3DTO &value) {
  return CanonicalValue(CanonicalValue::Object{
      {"x", CanonicalValue(value.x_m)},
      {"y", CanonicalValue(value.y_m)},
      {"z", CanonicalValue(value.z_m)},
  });
}

CanonicalValue Pose(const core::Pose3DTO &value) {
  return CanonicalValue(CanonicalValue::Object{
      {"orientation_xyzw", CanonicalValue(CanonicalValue::Array{
                               CanonicalValue(value.orientation.x),
                               CanonicalValue(value.orientation.y),
                               CanonicalValue(value.orientation.z),
                               CanonicalValue(value.orientation.w),
                           })},
      {"position_m", Vector(value.position_m)},
  });
}

CanonicalValue Shape(const core::CollisionShapeDTO &value) {
  return std::visit(
      [](const auto &shape) -> CanonicalValue {
        using T = std::decay_t<decltype(shape)>;
        if constexpr (std::is_same_v<T, core::BoxShapeDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"dimensions_m", Vector(shape.dimensions_m)},
              {"type", CanonicalValue("box")},
          });
        } else if constexpr (std::is_same_v<T, core::SphereShapeDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"radius_m", CanonicalValue(shape.radius_m)},
              {"type", CanonicalValue("sphere")},
          });
        } else if constexpr (std::is_same_v<T, core::CylinderShapeDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"height_m", CanonicalValue(shape.height_m)},
              {"radius_m", CanonicalValue(shape.radius_m)},
              {"type", CanonicalValue("cylinder")},
          });
        } else {
          return CanonicalValue(CanonicalValue::Object{
              {"resource_uri", Text(shape.resource_uri, "mesh resource_uri")},
              {"scale", Vector(shape.scale)},
              {"type", CanonicalValue("mesh")},
          });
        }
      },
      value);
}

CanonicalValue SceneFrame(const core::SceneFrameRefDTO &value) {
  return std::visit(
      [](const auto &frame) -> CanonicalValue {
        using T = std::decay_t<decltype(frame)>;
        if constexpr (std::is_same_v<T, core::CellSceneFrameRefDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"cell_id", CanonicalValue(frame.cell_id.value())},
              {"kind", CanonicalValue("cell")},
          });
        } else if constexpr (std::is_same_v<T,
                                            core::ComponentSceneFrameRefDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"controllable_component_id",
               CanonicalValue(frame.controllable_component_id.value())},
              {"frame_role_id", CanonicalValue(frame.frame_role_id.value())},
              {"kind", CanonicalValue("component")},
              {"model_instance_id",
               CanonicalValue(frame.model_instance_id.value())},
          });
        } else {
          return CanonicalValue(CanonicalValue::Object{
              {"frame_role_id", CanonicalValue(frame.frame_role_id.value())},
              {"kind", CanonicalValue("passive_model")},
              {"model_instance_id",
               CanonicalValue(frame.model_instance_id.value())},
          });
        }
      },
      value);
}

CanonicalValue
ProviderEvidence(const core::SceneObjectProviderEvidenceDTO &value) {
  return CanonicalValue(CanonicalValue::Object{
      {"provider_instance_id",
       CanonicalValue(value.provider_instance_id.value())},
      {"provider_manifest_id",
       CanonicalValue(value.provider_manifest_id.value())},
      {"provider_manifest_revision",
       CanonicalValue(value.provider_manifest_revision.value())},
      {"provider_source_epoch", CanonicalValue(value.provider_source_epoch)},
  });
}

CanonicalValue SceneObject(const core::SceneObjectSnapshotDTO &value) {
  CanonicalValue::Array shapes;
  shapes.reserve(value.collision_shapes.size());
  for (const auto &shape : value.collision_shapes) {
    shapes.emplace_back(Shape(shape));
  }
  const auto placement = std::visit(
      [](const auto &entry) -> CanonicalValue {
        using T = std::decay_t<decltype(entry)>;
        if constexpr (std::is_same_v<T,
                                     core::CellFixedSceneObjectPlacementDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"cell_id", CanonicalValue(entry.cell_id.value())},
              {"kind", CanonicalValue("cell_fixed")},
              {"pose_in_cell", Pose(entry.pose_in_cell)},
          });
        } else {
          return CanonicalValue(CanonicalValue::Object{
              {"carried_object_attachment_id",
               CanonicalValue(entry.carried_object_attachment_id.value())},
              {"carried_object_attachment_revision",
               CanonicalValue(
                   entry.carried_object_attachment_revision.value())},
              {"kind", CanonicalValue("carried")},
          });
        }
      },
      value.placement);
  CanonicalValue::Object object{
      {"collision_shapes", CanonicalValue(std::move(shapes))},
      {"placement", placement},
      {"provider_evidence", value.provider_evidence.has_value()
                                ? ProviderEvidence(*value.provider_evidence)
                                : CanonicalValue(nullptr)},
      {"scene_resource_id", CanonicalValue(value.scene_resource_id.value())},
  };
  // Absent at zero, like the logical scene codec.
  if (value.mass_kg > 0.0) {
    object.emplace_back("mass_kg", CanonicalValue(value.mass_kg));
  }
  // Present only for a member of an observed set (spec 210 §3.9.3).
  if (value.observed_set.has_value()) {
    CanonicalValue::Object membership{
        {"perception_component_id",
         CanonicalValue(value.observed_set->perception_component_id.value())}};
    if (const auto mesh = value.observed_set->mesh_index; mesh != 0U) {
      membership.emplace_back("mesh_index", CanonicalValue(static_cast<double>(mesh)));
    }
    object.emplace_back("observed_set", CanonicalValue(std::move(membership)));
  }
  return CanonicalValue(std::move(object));
}

CanonicalValue SceneSnapshot(const core::LogicalSceneSnapshotDTO &value) {
  Require(value.locally_valid(), "logical_scene_snapshot",
          core::ProblemKind::invalid_value);
  CanonicalValue::Array objects;
  objects.reserve(value.objects.size());
  for (const auto &object : value.objects) {
    objects.emplace_back(SceneObject(object));
  }
  CanonicalValue::Array attachments;
  attachments.reserve(value.carried_object_attachments.size());
  for (const auto &attachment : value.carried_object_attachments) {
    attachments.emplace_back(CanonicalValue(CanonicalValue::Object{
        {"carried_object_attachment_id",
         CanonicalValue(attachment.carried_object_attachment_id.value())},
        {"carried_object_attachment_revision",
         CanonicalValue(attachment.carried_object_attachment_revision.value())},
        {"carrier_frame_ref", SceneFrame(attachment.carrier_frame_ref)},
        {"command_target_id",
         CanonicalValue(attachment.command_target_id.value())},
        {"controllable_component_id",
         CanonicalValue(attachment.controllable_component_id.value())},
        {"pose_in_carrier_frame", Pose(attachment.pose_in_carrier_frame)},
        {"scene_resource_id",
         CanonicalValue(attachment.scene_resource_id.value())},
        {"touch_body_roles", StrongIdArray(attachment.touch_body_roles)},
    }));
  }
  return CanonicalValue(CanonicalValue::Object{
      {"carried_object_attachments", CanonicalValue(std::move(attachments))},
      {"cell_id", CanonicalValue(value.cell_id.value())},
      {"configured_collision_policy",
       CollisionPolicy(value.configured_collision_policy)},
      {"objects", CanonicalValue(std::move(objects))},
      {"policy_epoch", Unsigned(value.policy_epoch, "policy_epoch")},
      {"revision",
       CanonicalValue(CanonicalValue::Object{
           {"content_hash",
            CanonicalValue(value.revision.content_hash.value())},
           {"revision_id",
            Unsigned(value.revision.revision_id, "scene revision_id", true)},
           {"scene_id", CanonicalValue(value.revision.scene_id.value())},
       })},
      {"topology_epoch", Unsigned(value.topology_epoch, "topology_epoch")},
      {"transaction_sequence",
       Unsigned(value.transaction_sequence, "transaction_sequence")},
  });
}

} // namespace

std::string_view
ToString(const ManagerApplyMutationAvailability availability) noexcept {
  switch (availability) {
  case ManagerApplyMutationAvailability::kAvailable:
    return "available";
  case ManagerApplyMutationAvailability::kKernelOwnerUnavailable:
    return "unavailable";
  }
  return {};
}

bool ManagerRuntimeAccountsForCommittedApplies(
    const component_manager::ManagerActiveRuntimeConvergenceResult &runtime,
    const std::vector<component_manager::PersistedManagerApplyStatus>
        &apply_inventory) noexcept {
  const auto &active = runtime.plan.active_publication;
  return std::all_of(
      apply_inventory.begin(), apply_inventory.end(),
      [&active](const auto &status) {
        if (!status.publication_receipt.has_value()) {
          return true;
        }
        const auto &receipt =
            status.publication_receipt->publication.publication_receipt;
        return receipt.publication_generation.value() <
                   active.publication_generation.value() ||
               receipt == active;
      });
}

CanonicalValue BuildAlarmResourceInventory(
    const manyforge::deployment::RetainedBundle &active_bundle) {
  constexpr std::string_view kManagerProducer = "component_manager";
  try {
    const auto &graph = active_bundle.value().cell_graph;
    std::set<std::string> resources;
    for (const auto &binding : graph.control_bindings) {
      for (const auto &resource : binding.resource_bindings) {
        resources.insert(resource.resource_id.value());
      }
    }
    // Logical output identities are sealed by the same qualified catalog as
    // command binding. Input-only devices contribute no invented resource.
    const auto signals = manyforge::deployment::ResolveRetainedIoSignalCatalog(graph);
    if (!signals.ok()) throw core::TypedError(signals.error());
    for (const auto &signal : signals.value()) {
      if (signal.descriptor.output_resource) {
        resources.insert(signal.descriptor.output_resource->value());
      }
    }
    Require(resources.size() <= kMaximumAlarmResourceRegistry, "resource_ids",
            core::ProblemKind::too_large);
    CanonicalValue::Array ids;
    ids.reserve(resources.size());
    for (const auto &resource : resources) ids.emplace_back(resource);
    return CanonicalValue(CanonicalValue::Object{
        {"resource_ids", CanonicalValue(std::move(ids))}});
  } catch (const std::exception &error) {
    // An active configuration whose inventory cannot be computed is
    // published as such (typed); Headless then names its alarm resource
    // registry unavailable (OD-641).
    constexpr std::string_view code = core::error_codes::kOperatorAlarmResourceRegistryUnavailable;
    auto failure = core::CauseOf(error, code, kManagerProducer);
    if (failure.code != code) {
      auto cause = std::move(failure);
      failure = core::MakeError(code);
      failure.producer = std::string(kManagerProducer);
      core::SetCause(failure, std::move(cause));
    }
    return CanonicalValue(CanonicalValue::Object{
        {"error", core::ErrorCanonicalValue(failure)}});
  }
}

CanonicalValue BuildManagerSourcePayload(
    const manyforge::deployment::RetainedBundle &active_bundle,
    const CanonicalValue &alarm_resources,
    const manyforge::deployment::CanonicalEmptyRetainedBundleAdmission
        &canonical_empty_admission,
    const component_manager::ManagerActiveRuntimeConvergenceResult &runtime,
    const component_manager::SqliteManagerApplyJournal &apply_journal,
    const ManagerApplyMutationAvailability apply_availability) {
  return BuildManagerSourcePayload(active_bundle, alarm_resources,
                                   canonical_empty_admission,
                                   runtime, apply_journal,
                                   apply_journal.ReadStatusInventory(),
                                   apply_availability);
}

namespace {
// The Apply's journaled success awaits its admission claim release: it is
// published exactly as before its terminal record (OD-387).
bool Settling(const component_manager::PersistedManagerApplyStatus &apply,
              const std::optional<core::ApplyId> &success_settlement_pending) noexcept {
  return success_settlement_pending.has_value() && apply.terminal_outcome.has_value() &&
         apply.terminal_outcome->terminal_outcome.succeeded() &&
         apply.intent.intent.apply_id == *success_settlement_pending;
}
} // namespace

CanonicalValue BuildManagerSourcePayload(
    const manyforge::deployment::RetainedBundle &active_bundle,
    const CanonicalValue &alarm_resources,
    const manyforge::deployment::CanonicalEmptyRetainedBundleAdmission
        &canonical_empty_admission,
    const component_manager::ManagerActiveRuntimeConvergenceResult &runtime,
    const component_manager::SqliteManagerApplyJournal &apply_journal,
    const std::vector<component_manager::PersistedManagerApplyStatus>
        &apply_inventory,
    const ManagerApplyMutationAvailability apply_availability,
    const std::optional<core::ApplyId> &success_settlement_pending) {
  Require(manyforge::deployment::verify_retained_bundle_identity(active_bundle),
          "active_bundle", core::ProblemKind::integrity_failed);
  Require(runtime.plan.valid(), "runtime_plan",
          core::ProblemKind::invalid_value);
  const auto &publication = runtime.plan.active_publication;
  const auto &active_revision =
      publication.request.candidate_projection_revision;
  Require(active_bundle.retained_bundle_id() ==
                  active_revision.retained_bundle_id &&
              active_bundle.value().cell_graph.graph_revision ==
                  active_revision.graph_revision,
          "active_runtime_plan.candidate_projection_revision",
          core::ProblemKind::mismatch);
  Require(apply_journal.cell_id() == active_bundle.value().cell_graph.cell_id,
          "apply_journal.cell_id", core::ProblemKind::mismatch);
  // The verified active bundle and publication are already joined above.
  // Identity, not transaction kind or component inventory, proves empty.
  const bool canonical_empty =
      active_bundle.value().cell_graph.cell_id ==
          canonical_empty_admission.cell_id() &&
      active_bundle.retained_bundle_id() ==
          canonical_empty_admission.retained_bundle_id() &&
      active_bundle.value().cell_graph.graph_revision ==
          canonical_empty_admission.graph_revision();
  const auto *graph =
      active_bundle.normalized_root().find_object_member("cell_graph");
  Require(graph != nullptr && graph->is_object(), "active_bundle.cell_graph",
          core::ProblemKind::missing);

  CanonicalValue::Array desired;
  desired.reserve(runtime.plan.runtime_units.size());
  for (const auto &row : runtime.plan.runtime_units) {
    desired.emplace_back(RuntimePlanRow(row));
  }
  CanonicalValue::Array observed;
  observed.reserve(runtime.observations.observations().size());
  for (const auto &row : runtime.observations.observations()) {
    observed.emplace_back(RuntimeObservation(row));
  }
  // The active publication and the Apply history are published together, so
  // they must be one generation: a runtime result observed before a
  // committed Apply published cannot be paired with that Apply's record.
  Require(ManagerRuntimeAccountsForCommittedApplies(runtime, apply_inventory),
          "active_runtime_plan.active_publication",
          core::ProblemKind::stale);
  // At most three Apply records (OD-256): the running one, the one that
  // installed the active configuration and the newest finished one (they may
  // coincide). The journal keeps the rest, readable one at a time through
  // `apply_status`; the inventory is in Apply-number order.
  const auto *installer =
      std::get_if<core::NamedApplyPublicationTransactionDTO>(
          &publication.request.transaction_ref);
  const component_manager::PersistedManagerApplyStatus *newest_terminal =
      nullptr;
  const auto terminal = [&](const auto &apply) {
    return apply.terminal_outcome.has_value() &&
           !Settling(apply, success_settlement_pending);
  };
  for (const auto &apply : apply_inventory) {
    if (terminal(apply)) {
      newest_terminal = &apply;
    }
  }
  CanonicalValue::Array applies;
  for (const auto &apply : apply_inventory) {
    const auto &intent = apply.intent.intent;
    const bool installed_active =
        installer != nullptr && installer->apply_id == intent.apply_id &&
        installer->apply_generation == intent.apply_generation;
    if (terminal(apply) && !installed_active && &apply != newest_terminal) {
      continue;
    }
    Require(intent.cell_id == apply_journal.cell_id(), "apply_status.cell_id",
            core::ProblemKind::mismatch);
    applies.emplace_back(ApplyStatus(apply, installed_active,
                                     Settling(apply, success_settlement_pending)));
  }
  const bool apply_in_progress = std::any_of(
      apply_inventory.begin(), apply_inventory.end(),
      [&](const auto &status) { return !terminal(status); });

  const bool apply_available =
      apply_availability == ManagerApplyMutationAvailability::kAvailable;
  const auto reason = apply_available
                          ? CanonicalValue(nullptr)
                          : CanonicalValue(std::string(
                                kKernelOwnerUnavailableReasonCode));
  const bool runtime_converged =
      runtime.state ==
          component_manager::ManagerActiveRuntimeConvergenceState::kConverged &&
      !apply_in_progress;
  return CanonicalValue(CanonicalValue::Object{
      {"active",
       CanonicalValue(CanonicalValue::Object{
           // OD-641: the inventory of this exact configuration, in the same
           // value as its identity (computed once per applied configuration).
           {"alarm_resources", alarm_resources},
           {"canonical_empty", CanonicalValue(canonical_empty)},
           {"cell_graph", *graph},
           // The simulator each ROS-hosted component depends on,
           // derived from the verified bundle (never part of its identity).
           {"component_simulator_dependencies",
            manyforge::deployment::ros2_control_execution_runtime_contract::
                component_simulator_dependencies(active_bundle)},
           {"graph_revision",
            CanonicalValue(active_revision.graph_revision.value())},
           {"publication", ActivePublication(publication)},
           {"retained_bundle_id",
            CanonicalValue(active_revision.retained_bundle_id.value())},
       })},
      {"api_version",
       CanonicalValue(std::string(kManagerSourcePayloadApiVersion))},
      {"apply", CanonicalValue(CanonicalValue::Object{
                    {"mutation_available", CanonicalValue(apply_available)},
                    {"records", CanonicalValue(std::move(applies))},
                    {"unavailable_reason_code", reason},
                })},
      {"cell_id",
       CanonicalValue(active_bundle.value().cell_graph.cell_id.value())},
      {"manager_ready", CanonicalValue(runtime_converged)},
      {"runtime", CanonicalValue(CanonicalValue::Object{
                      {"converged", CanonicalValue(runtime_converged)},
                      {"desired_units", CanonicalValue(std::move(desired))},
                      {"observed_units", CanonicalValue(std::move(observed))},
                  })},
  });
}

CanonicalValue BuildLogicalSceneSourcePayload(
    const manyforge::scene::CanonicalEmptySceneAccessStatus &access,
    const std::optional<core::LogicalSceneSnapshotRoot> &snapshot) {
  Require(access.valid(), "logical_scene_access",
          core::ProblemKind::invalid_value);
  Require(access.active_projection.has_value() == snapshot.has_value(),
          "logical_scene_access.active_projection",
          core::ProblemKind::mismatch);
  if (snapshot.has_value()) {
    const auto &value = *snapshot->shared();
    Require(access.active_projection->scene_revision == value.revision,
            "logical_scene_access.active_projection.scene_revision",
            core::ProblemKind::mismatch);
  }
  return CanonicalValue(CanonicalValue::Object{
      {"access",
       CanonicalValue(CanonicalValue::Object{
           {"active_projection",
            access.active_projection.has_value()
                ? ProjectionRevision(*access.active_projection)
                : CanonicalValue(nullptr)},
           {"phase", CanonicalValue(std::string(
                         manyforge::scene::ToString(access.phase)))},
           {"projection_leases_open",
            CanonicalValue(access.projection_leases_open)},
           {"scene_writes_open", CanonicalValue(access.scene_writes_open)},
       })},
      {"api_version",
       CanonicalValue(std::string(kLogicalSceneSourcePayloadApiVersion))},
      {"snapshot", snapshot.has_value() ? SceneSnapshot(*snapshot->shared())
                                        : CanonicalValue(nullptr)},
  });
}

CanonicalValue
BuildSceneRuntimeSourcePayload(const std::string_view cell_id,
                               const SceneRuntimeStateSnapshot &snapshot) {
  Require(!cell_id.empty(), "cell_id", core::ProblemKind::empty);
  Require(cell_id.size() <= 256U, "cell_id", core::ProblemKind::too_large);
  return CanonicalValue(CanonicalValue::Object{
      {"api_version",
       CanonicalValue(std::string(kSceneRuntimeSourcePayloadApiVersion))},
      {"cell_id", CanonicalValue(std::string(cell_id))},
      {"state", SceneRuntimeStateValue(snapshot)},
  });
}

} // namespace manyforge::headless
