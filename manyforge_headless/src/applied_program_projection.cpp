// The applied Program's projections; see applied_program_projection.hpp.
// Moved unchanged from headless_api_core.cpp (industrial execution S1.10).

#include "manyforge_headless/applied_program_projection.hpp"

#include "manyforge_headless/operator_alarm_owner.hpp"
#include "manyforge_headless/runtime_snapshot.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_deployment/artifact_codec.hpp>
#include <manyforge_deployment/io_signal_catalog.hpp>
#include <manyforge_deployment/prepared_activation_input.hpp>
#include <manyforge_deployment/program_binding_outcome.hpp>
#include <manyforge_deployment/program_reference_facts.hpp>
#include <manyforge_deployment/retained_bundle.hpp>
#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <exception>
#include <functional>
#include <initializer_list>
#include <map>
#include <new>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <algorithm>
#include <vector>

namespace manyforge::headless {
namespace {

using content_identity::CanonicalValue;

constexpr std::uint64_t kMaximumSafeInteger = 9007199254740991ULL;
constexpr std::string_view kNodeEnvironmentProjectionIdentityDomain =
    "manyforge-node-environment-projection-semantic";

/// One projection refusal: the code it has always reported, the field path in
/// the value and what was wrong with it.
[[noreturn]] void ProblemFail(const std::string_view code, std::string path,
                              const core::ProblemKind kind) {
  throw OperatorAlarmError(
      core::ProblemError(core::ProblemError::Problem(std::move(path), kind))
          .AsError(code));
}
[[noreturn]] void ProblemFail(const std::string_view code,
                              core::ValidationProblem problem) {
  throw OperatorAlarmError(
      core::ProblemError(std::move(problem)).AsError(code));
}

void Require(const bool condition, const std::string_view code,
             const std::string_view path, const core::ProblemKind kind) {
  if (!condition) {
    ProblemFail(code, std::string(path), kind);
  }
}


const CanonicalValue &RequiredMember(const CanonicalValue &root,
                                     const std::string_view name) {
  const auto *value = root.find_object_member(name);
  Require(value != nullptr, "headless_source_invalid", name,
          core::ProblemKind::missing);
  return *value;
}

const CanonicalValue &RequiredSection(const CanonicalValue &runtime,
                                      const std::string_view name) {
  const auto &sections = RequiredMember(runtime, "sections");
  Require(sections.is_object(), "headless_source_invalid", "sections",
          core::ProblemKind::wrong_type);
  return RequiredMember(sections, name);
}

std::string RequiredString(const CanonicalValue &root,
                           const std::string_view name) {
  const auto *value =
      std::get_if<std::string>(&RequiredMember(root, name).storage());
  Require(value != nullptr, "headless_source_invalid", name,
          core::ProblemKind::wrong_type);
  Require(!value->empty(), "headless_source_invalid", name,
          core::ProblemKind::empty);
  return *value;
}

bool RequiredBool(const CanonicalValue &root, const std::string_view name) {
  const auto *value = std::get_if<bool>(&RequiredMember(root, name).storage());
  Require(value != nullptr, "headless_source_invalid", name,
          core::ProblemKind::wrong_type);
  return *value;
}

CanonicalValue Number(const std::uint64_t value, const std::string_view label) {
  Require(value <= kMaximumSafeInteger, "headless_value_invalid", label,
          core::ProblemKind::out_of_range);
  return CanonicalValue(static_cast<double>(value));
}

std::uint64_t RequiredCounter(const CanonicalValue &root,
                              const std::string_view name,
                              const std::uint64_t minimum) {
  const auto *value =
      std::get_if<double>(&RequiredMember(root, name).storage());
  Require(value != nullptr, "headless_operation_event_invalid", name,
          core::ProblemKind::wrong_type);
  Require(std::isfinite(*value) && *value >= static_cast<double>(minimum) &&
              std::floor(*value) == *value &&
              *value <= static_cast<double>(kMaximumSafeInteger),
          "headless_operation_event_invalid", name,
          core::ProblemKind::out_of_range);
  return static_cast<std::uint64_t>(*value);
}


const CanonicalValue::Array &RequiredArray(const CanonicalValue &root,
                                           const std::string_view name) {
  const auto *value =
      std::get_if<CanonicalValue::Array>(&RequiredMember(root, name).storage());
  Require(value != nullptr, "headless_operation_event_invalid", name,
          core::ProblemKind::wrong_type);
  return *value;
}

/// A value whose artifact members are replaced by their identity (text,
/// from `identity` members of the value or of `record`'s prepared
/// activation), or null when it carries none.
CanonicalValue WithoutArtifacts(
    const CanonicalValue &value,
    const std::vector<std::pair<std::string, std::string>> &artifacts,
    const CanonicalValue *record = nullptr) {
  CanonicalValue::Object members;
  for (const auto &[name, member] : value.as_object()) {
    const auto artifact = std::find_if(artifacts.begin(), artifacts.end(),
                                       [&](const auto &row) { return row.first == name; });
    if (artifact == artifacts.end() || member.is_null()) {
      members.emplace_back(name, member);
      continue;
    }
    const auto *identity = value.find_object_member(artifact->second);
    if ((identity == nullptr || identity->is_null()) && record != nullptr)
      identity = record->find_object_member("prepared_activation")
                     ->find_object_member(artifact->second);
    members.emplace_back(name, identity != nullptr ? *identity : CanonicalValue(nullptr));
  }
  return CanonicalValue(std::move(members));
}

/// `program_frame_facts` replaced by the identities it was captured for
/// (`{"identities": {record_digest, program_binding_id, program_revision,
/// retained_bundle_id, graph_revision}}`): a reader reads them with the
/// Manager's `program_frame_facts` read (the same capture), so the facts,
/// whose size follows the retained model map, never travel. Null stays null.
CanonicalValue WithoutFrameFacts(const CanonicalValue &value) {
  CanonicalValue::Object members;
  for (const auto &[name, member] : value.as_object()) {
    if (name != "program_frame_facts" || member.is_null()) {
      members.emplace_back(name, member);
      continue;
    }
    CanonicalValue::Object identities;
    for (const auto &[field, source] :
         {std::pair{"graph_revision", "graph_revision"},
          std::pair{"program_binding_id", "program_binding_id"},
          std::pair{"program_revision", "program_revision"},
          std::pair{"record_digest", "applied_record_digest"},
          std::pair{"retained_bundle_id", "retained_bundle_id"}}) {
      const auto *fact = member.find_object_member(source);
      identities.emplace_back(field, fact != nullptr ? *fact : CanonicalValue(nullptr));
    }
    members.emplace_back(name, CanonicalValue(CanonicalValue::Object{
                                   {"identities", CanonicalValue(std::move(identities))}}));
  }
  return CanonicalValue(std::move(members));
}

bool SectionFresh(const CanonicalValue &section) {
  return RequiredBool(section, "available") &&
         RequiredString(section, "freshness") == "fresh";
}

} // namespace

deployment::VerifiedRetainedModelMap LoadActiveProgramModelMap(
    const deployment::RetainedBundle &bundle,
    const deployment::FilesystemVerifiedRetainedModelMapSource &source) {
  Require(bundle.value().compiled_products.symbol_role_maps.size() == 1U,
          "program_applied_selection_invalid",
          "compiled_products.symbol_role_maps", core::ProblemKind::cardinality);
  auto model_map = source.get_verified(deployment::RetainedModelMapQuery{
      bundle.retained_bundle_id(),
      bundle.value().compiled_products.symbol_role_maps.front().product_id});
  Require(model_map.has_value(), "program_applied_selection_invalid",
          "compiled_products.symbol_role_maps", core::ProblemKind::missing);
  return std::move(*model_map);
}

AppliedProgramProjection::AppliedProgramProjection(
    AppliedProgramProjectionConfig config)
    : AppliedProgramProjection(std::move(config), own_run_start_) {}

AppliedProgramProjection::AppliedProgramProjection(
    AppliedProgramProjectionConfig config,
    std::atomic<std::shared_ptr<const AppliedRunStart>> &shared)
    : config_(std::move(config)),
      retained_bundle_source_(config_.package_root, config_.artifact_root),
      program_repository_(config_.artifact_root),
      binding_repository_(config_.artifact_root),
      retained_model_map_source_(config_.package_root, config_.artifact_root),
      // This reader validates the final path component with symlink_status;
      // "." keeps that component directory-valued.
      node_environment_projection_(config_.package_root / ".",
                                   config_.node_catalog_path,
                                   config_.node_environment_manifest_path),
      run_start_(shared) {}

/// The retained products one run-start build (or one read of identities its
/// object does not hold) verifies: each read once, its outcome (value or
/// refusal) shared by every answer that needs it (OD-640: verified once per
/// Manager publication). Reads only the projection's immutable sources; one
/// instance per build, on the building thread.
class RetainedReads final {
public:
  explicit RetainedReads(const AppliedProgramProjection &projection) noexcept
      : projection_(projection) {}

  [[nodiscard]] std::shared_ptr<const deployment::RetainedBundle>
  Bundle(const std::string &retained_bundle_id) {
    return Once(bundles_, retained_bundle_id, [&] {
      return projection_.retained_bundle_source_.get_verified(
          core::RetainedBundleId(retained_bundle_id));
    });
  }

  [[nodiscard]] std::shared_ptr<const deployment::ProgramBindingContract>
  Program(const core::ProgramRevision &program_revision,
          const deployment::RetainedBundle &bundle) {
    return Once(programs_,
                program_revision.value() + "\n" + bundle.retained_bundle_id().value(),
                [&] { return projection_.program_repository_.get_verified(program_revision, bundle); });
  }

  /// LoadActiveProgramModelMap of `bundle`.
  [[nodiscard]] const deployment::VerifiedRetainedModelMap &
  ModelMap(const deployment::RetainedBundle &bundle) {
    return *ModelMapShared(bundle);
  }
  [[nodiscard]] std::shared_ptr<const deployment::VerifiedRetainedModelMap>
  ModelMapShared(const deployment::RetainedBundle &bundle) {
    return Once(model_maps_, bundle.retained_bundle_id().value(), [&] {
      return std::make_shared<const deployment::VerifiedRetainedModelMap>(
          LoadActiveProgramModelMap(bundle, projection_.retained_model_map_source_));
    });
  }

  /// `model_map`: ModelMap(bundle).
  [[nodiscard]] std::shared_ptr<const deployment::ProgramBinding>
  Binding(const core::ProgramBindingId &program_binding_id,
          const deployment::RetainedBundle &bundle,
          const deployment::VerifiedRetainedModelMap &model_map) {
    return Once(bindings_,
                program_binding_id.value() + "\n" + bundle.retained_bundle_id().value(),
                [&] {
                  const deployment::FilesystemVerifiedCatalogArtifactSource catalog(
                      projection_.config_.artifact_root);
                  return projection_.binding_repository_.get_verified(
                      program_binding_id, bundle, model_map, catalog);
                });
  }

  /// The Applied Program's frame facts capture: one per build, shared by
  /// the selection and the committed activation (keyed by the record).
  std::optional<std::pair<std::string, CanonicalValue>> frame_facts;

private:
  template <class Value> struct Held final {
    Value value{};
    std::exception_ptr error;
  };

  template <class Value, class Read>
  static Value Once(std::map<std::string, Held<Value>> &held, const std::string &key,
                    Read &&read) {
    auto [entry, inserted] = held.try_emplace(key);
    if (inserted) {
      try {
        entry->second.value = read();
      } catch (...) {
        entry->second.error = std::current_exception();
      }
    }
    if (entry->second.error != nullptr) std::rethrow_exception(entry->second.error);
    return entry->second.value;
  }

  const AppliedProgramProjection &projection_;
  std::map<std::string, Held<std::shared_ptr<const deployment::RetainedBundle>>> bundles_;
  std::map<std::string, Held<std::shared_ptr<const deployment::ProgramBindingContract>>>
      programs_;
  std::map<std::string, Held<std::shared_ptr<const deployment::VerifiedRetainedModelMap>>>
      model_maps_;
  std::map<std::string, Held<std::shared_ptr<const deployment::ProgramBinding>>> bindings_;
};

namespace {

/// The runtime half of the active Apply's check (a fact that changes after
/// Apply): the Manager is ready and its runtime converged.
void RequireActiveRuntime(const CanonicalValue &manager_payload) {
  Require(manager_payload.is_object(), "program_applied_selection_unavailable",
          "sections.manager.payload", core::ProblemKind::missing);
  static_cast<void>(RequiredMember(manager_payload, "active"));
  Require(RequiredBool(manager_payload, "manager_ready") &&
              RequiredBool(RequiredMember(manager_payload, "runtime"),
                           "converged"),
          "program_applied_selection_not_active",
          "sections.manager.payload.runtime.converged",
          core::ProblemKind::mismatch);
}

/// The Apply half: the record of the active publication's Apply (succeeded,
/// with its preparation receipt); a reference into `manager_payload`.
const CanonicalValue &AppliedRecordIn(const CanonicalValue &manager_payload) {
  const auto &active = RequiredMember(manager_payload, "active");
  const auto &transaction = RequiredMember(
      RequiredMember(active, "publication"), "transaction");
  Require(RequiredString(transaction, "kind") == "named_apply",
          "program_applied_selection_not_found",
          "publication.transaction.kind", core::ProblemKind::mismatch);
  // The Manager's Apply number (contract 1.16.1).
  const auto apply_id = RequiredCounter(transaction, "apply_id", 1U);
  const auto apply_generation =
      RequiredCounter(transaction, "apply_generation", 1U);
  const auto &records = RequiredArray(RequiredMember(manager_payload, "apply"),
                                      "records");
  const CanonicalValue *record = nullptr;
  for (const auto &candidate : records) {
    if (RequiredCounter(candidate, "apply_id", 1U) == apply_id &&
        RequiredCounter(candidate, "apply_generation", 1U) ==
            apply_generation) {
      Require(record == nullptr, "program_applied_selection_invalid",
              "apply.records", core::ProblemKind::duplicate);
      record = &candidate;
    }
  }
  Require(record != nullptr && RequiredString(*record, "terminal_state") ==
                                   "succeeded",
          "program_applied_selection_not_active",
          "apply.records.terminal_state", core::ProblemKind::mismatch);
  // Only the active configuration's record carries its preparation receipt
  // (OD-281); the other records carry null.
  const auto &prepared = RequiredMember(*record, "prepared_activation");
  Require(prepared.is_object(), "program_applied_selection_invalid",
          "prepared_activation", core::ProblemKind::missing);
  // Development cutover: an active Apply recorded before the removal of
  // launch-time parameter overrides is refused, never reinterpreted.
  Require(RequiredString(prepared, "schema_version") ==
              deployment::kPreparedActivationInputSchemaVersion,
          "program_applied_selection_invalid",
          "prepared_activation.schema_version",
          core::ProblemKind::version_unsupported);
  Require(RequiredString(prepared, "retained_bundle_id") ==
                  RequiredString(active, "retained_bundle_id") &&
              RequiredString(prepared, "graph_revision") ==
                  RequiredString(active, "graph_revision"),
          "program_applied_selection_invalid", "prepared_activation",
          core::ProblemKind::mismatch);
  return *record;
}

} // namespace

const CanonicalValue &AppliedProgramProjection::ActiveAppliedRecord(
    const CanonicalValue &runtime_root) {
  const auto &manager_section = RequiredSection(runtime_root, "manager");
  Require(SectionFresh(manager_section), "program_applied_selection_unavailable",
          "sections.manager", core::ProblemKind::stale);
  const auto &manager_payload = RequiredMember(manager_section, "payload");
  RequireActiveRuntime(manager_payload);
  return AppliedRecordIn(manager_payload);
}

namespace {

/// The typed Program outcome of the active prepared activation: the
/// binding id when bound, or the decoded non-executable result.
using AppliedProgramOutcome = deployment::PreparedActivationProgramOutcomeDTO;

AppliedProgramOutcome
ReadAppliedProgramOutcome(const CanonicalValue &prepared) {
  auto outcome =
      deployment::parse_prepared_activation_program_outcome(prepared);
  if (!outcome.ok())
    throw OperatorAlarmError(outcome.error());
  return std::move(outcome.value());
}

/// The exact prepared origin is retained on every committed Apply, the empty
/// cell (Close, New) included.
const CanonicalValue &ReadPreparedOrigin(const CanonicalValue &prepared) {
  const auto &origin = RequiredMember(prepared, "origin");
  try {
    static_cast<void>(deployment::parse_prepared_activation_origin(origin));
  } catch (const core::ProblemError &error) {
    ProblemFail("program_applied_selection_invalid",
                error.Within("prepared_activation.origin").problem());
  }
  return origin;
}

/// One operator-readable sentence naming every unresolved reference.
std::string NonExecutableMessage(
    const deployment::ProgramNonExecutableOutcomeDTO &outcome) {
  std::string message =
      "Applied Program is not executable in the active Deployment:";
  for (const auto &row : outcome.unresolved_targets) {
    message += " target '" + row.target.command_target_id.value() +
               "' (component '" + row.target.component_id.value() + "')";
    message += " is " + std::string(deployment::to_string(row.reason)) + ";";
  }
  message.pop_back();
  return message;
}

// Simulator entity mapping of the active bundle: its eligible
// simulation-entity object links (expanded pose-source rows) and their one
// cell frame; null when the bundle has none.
CanonicalValue SimulationScene(const deployment::RetainedBundle &bundle) {
  using Object = core::JsonValueDTO::Object;
  using Array = core::JsonValueDTO::Array;
  const auto sources =
      deployment::ResolveRetainedPoseSources(bundle.value().cell_graph);
  if (!sources.ok()) {
    auto error = core::ProblemError(core::ProblemError::Problem(
                                        "cell_graph", core::ProblemKind::invalid_value))
                     .AsError("program_applied_selection_invalid");
    core::SetCause(error, sources.error());
    throw OperatorAlarmError(std::move(error));
  }
  std::optional<std::string> cell_frame_id;
  std::map<std::string, std::string> entities;  // scene_resource_id -> entity
  const auto text = [](const Object &row, const char *key) {
    return std::get<std::string>(row.at(key).value);
  };
  for (const auto &source : sources.value()) {
    const auto &row = std::get<Object>(source.row.value);
    for (const auto &item :
         std::get<Array>(row.at("simulation_entities").value)) {
      const auto &binding = std::get<Object>(item.value);
      if (!std::get<bool>(binding.at("eligible").value))
        continue;
      const auto frame = text(binding, "source_coordinate_frame_id");
      if (cell_frame_id && *cell_frame_id != frame)
        ProblemFail("simulation_cell_frame_ambiguous",
                    "cell_graph.simulation_entities.source_coordinate_frame_id",
                    core::ProblemKind::ambiguous_reference);
      cell_frame_id = frame;
      entities.emplace(text(binding, "object_id"), text(binding, "entity"));
    }
  }
  if (!cell_frame_id)
    return CanonicalValue(nullptr);
  CanonicalValue::Array scene_entities;
  for (const auto &[scene_resource_id, entity] : entities)
    scene_entities.emplace_back(CanonicalValue::Object{
        {"entity", CanonicalValue(entity)},
        {"scene_resource_id", CanonicalValue(scene_resource_id)},
    });
  return CanonicalValue(CanonicalValue::Object{
      {"cell_frame_id", CanonicalValue(*cell_frame_id)},
      {"scene_entities", CanonicalValue(std::move(scene_entities))},
  });
}



} // namespace

// Each assistant model alias names its component through
// `external_resource_alias`.
CanonicalValue AssistantAiModels(const core::CellGraphDTO &graph) {
  const auto models = deployment::ResolveRetainedAiModels(graph);
  if (!models.ok()) {
    auto error = core::ProblemError(core::ProblemError::Problem(
                                        "cell_graph", core::ProblemKind::invalid_value))
                     .AsError("program_applied_selection_invalid");
    core::SetCause(error, models.error());
    throw OperatorAlarmError(std::move(error));
  }
  CanonicalValue::Array rows;
  for (const auto &model : models.value())
    rows.emplace_back(CanonicalValue::Object{
        {"api_key_env", model.api_key_env.has_value()
                            ? CanonicalValue(*model.api_key_env)
                            : CanonicalValue(nullptr)},
        {"base_url", CanonicalValue(model.base_url)},
        {"controllable_component_id",
         CanonicalValue(model.controllable_component_id.value())},
        {"model", CanonicalValue(model.model)},
    });
  return CanonicalValue(std::move(rows));
}

CanonicalValue AppliedProgramProjection::SelectionOf(
    RetainedReads &reads, const CanonicalValue &manager_section, const CanonicalValue &record,
    const std::function<CanonicalValue()> &environment_of,
    const CanonicalValue *const runtime_root) const {
  const auto &manager_payload = RequiredMember(manager_section, "payload");
  const auto &active = RequiredMember(manager_payload, "active");
  const auto apply_generation = RequiredCounter(record, "apply_generation", 1U);
  const auto &prepared = RequiredMember(record, "prepared_activation");
  // A Program that no longer binds in the active Deployment is preserved as
  // authored and refused by name for every consumer (Execute, runner, API);
  // it is never replaced by another binding.
  const auto outcome = ReadAppliedProgramOutcome(prepared);
  if (outcome.non_executable.has_value()) {
    ProblemFail("program_applied_non_executable",
                "prepared_activation.program_outcome",
                core::ProblemKind::not_allowed);
  }
  if (!outcome.program_binding_id.has_value()) {
    ProblemFail("program_not_selected",
                "prepared_activation.program_binding_id",
                core::ProblemKind::missing);
  }
  const auto &origin = ReadPreparedOrigin(prepared);
  Require(RequiredString(origin, "kind") == "scenario",
          "program_applied_selection_invalid",
          "prepared_activation.origin.kind", core::ProblemKind::mismatch);
  const auto active_bundle_id = RequiredString(active, "retained_bundle_id");
  const auto active_graph_revision = RequiredString(active, "graph_revision");
  const auto bundle = reads.Bundle(active_bundle_id);
  Require(bundle != nullptr, "program_applied_selection_invalid",
          "retained_bundle_id", core::ProblemKind::missing);
  const auto &model_map = reads.ModelMap(*bundle);
  const auto program_revision =
      core::ProgramRevision(RequiredString(prepared, "program_revision"));
  const auto binding_id = *outcome.program_binding_id;
  const auto program = reads.Program(program_revision, *bundle);
  std::shared_ptr<const deployment::ProgramBinding> binding;
  try {
    binding = reads.Binding(binding_id, *bundle, model_map);
  } catch (const core::TypedError &) {
    // The Binding reload's refusals (program_binding.cpp
    // reload_verified_program_binding: TypedError or ProblemError), as the
    // former ProgramBindingError was.
    ProblemFail("program_applied_selection_invalid", "program_binding",
                core::ProblemKind::integrity_failed);
  } catch (const core::ProblemError &) {
    ProblemFail("program_applied_selection_invalid", "program_binding",
                core::ProblemKind::integrity_failed);
  }
  Require(program != nullptr, "program_applied_selection_invalid",
          "program_revision", core::ProblemKind::missing);
  Require(binding != nullptr, "program_applied_selection_invalid",
          "program_binding_id", core::ProblemKind::missing);
  Require(binding->value().program_revision == program_revision,
          "program_applied_selection_invalid",
          "program_binding.program_revision", core::ProblemKind::mismatch);

  // Keep one facts capture for the active Apply (this publication's).
  const auto record_digest = RequiredString(record, "intent_digest");
  auto &facts = reads.frame_facts;
  const bool same_facts = facts &&
      facts->first == record_digest &&
      RequiredString(facts->second, "program_binding_id") == binding_id.value() &&
      RequiredString(facts->second, "program_revision") == program_revision.value() &&
      RequiredString(facts->second, "retained_bundle_id") == active_bundle_id &&
      RequiredString(facts->second, "graph_revision") == active_graph_revision;
  if (!same_facts) {
    facts = std::make_pair(
        record_digest, deployment::CaptureProgramFrameFacts(
            program->value(), model_map, record_digest, binding_id.value(),
            program_revision.value(), active_bundle_id, active_graph_revision));
  }
  const auto &program_frame_facts = facts->second;

  // The retained assistant member plus `ai_models`: the AI model components
  // its Program model calls use.
  CanonicalValue assistant_projection(nullptr);
  if (bundle->value().assistant.has_value()) {
    auto ai_models = AssistantAiModels(bundle->value().cell_graph);
    CanonicalValue::Object members;
    try {
      members = deployment::parse_strict_json_model_yaml(
                    bundle->value().assistant->canonical_json)
                    .root()
                    .as_object();
    } catch (const core::ProblemError &error) {
      ProblemFail("program_applied_selection_invalid",
                  error.Within("assistant").problem());
    } catch (const std::exception &) {
      ProblemFail("program_applied_selection_invalid", "assistant",
                  core::ProblemKind::syntax);
    }
    members.emplace_back("ai_models", std::move(ai_models));
    assistant_projection = CanonicalValue(std::move(members));
  }

  const auto environment = environment_of();
  const auto &package_environment =
      RequiredMember(environment, "package_environment");
  Require(RequiredString(package_environment, "environment_digest") ==
              RequiredString(prepared, "node_environment_digest") &&
              RequiredString(environment, "retained_bundle_id") ==
                  active_bundle_id &&
              RequiredString(environment, "graph_revision") ==
                  active_graph_revision,
          "program_applied_selection_invalid", "node_environment",
          core::ProblemKind::mismatch);

  if (runtime_root != nullptr) {
    static_cast<void>(RequiredSection(*runtime_root, "logical_scene"));
    static_cast<void>(RequiredSection(*runtime_root, "scene_runtime"));
  }
  // An identity is the pair (role, A); nothing is composed (contract 1.2).
  const auto owner_identity = [this](const std::string_view role) {
    return CanonicalValue(CanonicalValue::Object{
        {"application_start_id", CanonicalValue(config_.application_start_id)},
        {"role", CanonicalValue(std::string(role))},
    });
  };

  return CanonicalValue(CanonicalValue::Object{
      {"assistant_mode", RequiredMember(prepared, "assistant_mode")},
      {"assistant_projection", std::move(assistant_projection)},
      {"baseline_program_binding_id", CanonicalValue(binding_id.value())},
      {"deployment_revision", RequiredMember(prepared, "deployment_revision")},
      {"graph_revision", CanonicalValue(active_graph_revision)},
      {"node_environment_digest",
       RequiredMember(prepared, "node_environment_digest")},
      {"owner_identities",
       CanonicalValue(CanonicalValue::Array{
           owner_identity("headless_projection"),
           owner_identity("logical_scene"),
           owner_identity("manager"),
           owner_identity("scene_runtime"),
       })},
      {"preparation_digest",
       RequiredMember(prepared, "prepared_activation_id")},
      {"program", program->normalized_program_root()},
      {"program_binding", binding->normalized_root()},
      {"program_frame_facts", program_frame_facts},
      {"program_binding_id", CanonicalValue(binding_id.value())},
      {"program_revision", CanonicalValue(program_revision.value())},
      {"retained_bundle_id", CanonicalValue(active_bundle_id)},
      {"source_document_digest",
       RequiredMember(origin, "source_document_digest")},
      {"scenario_id", RequiredMember(origin, "scenario_id")},
      {"project_path", RequiredMember(origin, "project_path")},
      {"schema_version",
       CanonicalValue(std::string(kAppliedProgramSelectionSchemaVersion))},
      {"simulation_scene", SimulationScene(*bundle)},
      {"source", CanonicalValue(CanonicalValue::Object{
                     {"record_digest", RequiredMember(record, "intent_digest")},
                     {"semantic_content_digest",
                      RequiredMember(prepared, "prepared_activation_id")},
                     {"source_generation",
                      CanonicalValue(static_cast<double>(apply_generation))},
                     {"source_owner_id",
                      RequiredMember(manager_section, "source_owner_id")},
                 })},
  });
}

CanonicalValue AppliedProgramProjection::StatusOf(RetainedReads &reads,
                                                  const CanonicalValue &record) const {
  const auto &prepared = RequiredMember(record, "prepared_activation");
  const auto outcome = ReadAppliedProgramOutcome(prepared);
  const auto &origin = ReadPreparedOrigin(prepared);
  // Derived from the durable active Apply on every read; nothing here is a
  // stored warning that could outlive the facts it describes.
  CanonicalValue program(nullptr);
  CanonicalValue non_executable(nullptr);
  if (outcome.non_executable.has_value()) {
    const auto bundle = reads.Bundle(RequiredString(prepared, "retained_bundle_id"));
    Require(bundle != nullptr, "program_applied_selection_invalid",
            "retained_bundle_id", core::ProblemKind::missing);
    const auto authored = reads.Program(
        core::ProgramRevision(RequiredString(prepared, "program_revision")), *bundle);
    Require(authored != nullptr, "program_applied_selection_invalid",
            "program_revision", core::ProblemKind::missing);
    program = authored->normalized_program_root();
    non_executable = content_identity::parse_canonical_json(
        deployment::EncodeProgramNonExecutableOutcome(*outcome.non_executable));
  }
  return CanonicalValue(CanonicalValue::Object{
      {"deployment_revision", RequiredMember(prepared, "deployment_revision")},
      {"executable", CanonicalValue(outcome.program_binding_id.has_value())},
      {"graph_revision", RequiredMember(prepared, "graph_revision")},
      {"message", outcome.non_executable.has_value()
                      ? CanonicalValue(NonExecutableMessage(*outcome.non_executable))
                      : (!outcome.program_binding_id.has_value()
                             ? CanonicalValue("No Program is selected")
                             : CanonicalValue(nullptr))},
      {"non_executable", std::move(non_executable)},
      {"program", std::move(program)},
      {"program_binding_id",
       outcome.program_binding_id.has_value()
           ? CanonicalValue(outcome.program_binding_id->value())
           : CanonicalValue(nullptr)},
      {"program_revision", RequiredMember(prepared, "program_revision")},
      {"record_digest", RequiredMember(record, "intent_digest")},
      {"retained_bundle_id", RequiredMember(prepared, "retained_bundle_id")},
      {"origin", origin},
      {"schema_version",
       CanonicalValue(std::string(kAppliedProgramStatusSchemaVersion))},
  });
}

CanonicalValue AppliedProgramProjection::CommittedActivationOf(
    RetainedReads &reads, const CanonicalValue &manager_payload,
    const CanonicalValue &record) const {
  const auto publication_generation = RequiredCounter(
      RequiredMember(RequiredMember(manager_payload, "active"), "publication"),
      "publication_generation", 2U);
  const auto initialization = RequiredString(record, "scene_initialization");
  Require(initialization == "preserve" || initialization == "initialize",
          "program_activation_invalid", "scene_initialization",
          core::ProblemKind::unsupported);
  const auto &prepared = RequiredMember(record, "prepared_activation");
  const auto &origin = ReadPreparedOrigin(prepared);
  const auto record_digest = RequiredString(record, "intent_digest");
  const auto outcome = ReadAppliedProgramOutcome(prepared);
  CanonicalValue program(nullptr);
  std::shared_ptr<const deployment::RetainedBundle> bundle;
  std::shared_ptr<const deployment::ProgramBindingContract> authored;
  if (outcome.program_binding_id.has_value() || outcome.non_executable.has_value()) {
    // Bound or not, the committed declarations are the authored Program's.
    bundle = reads.Bundle(RequiredString(prepared, "retained_bundle_id"));
    Require(bundle != nullptr, "program_applied_selection_invalid",
            "retained_bundle_id", core::ProblemKind::missing);
    authored = reads.Program(
        core::ProgramRevision(RequiredString(prepared, "program_revision")), *bundle);
    Require(authored != nullptr, "program_applied_selection_invalid",
            "program_revision", core::ProblemKind::missing);
    program = authored->normalized_program_root();
  }
  CanonicalValue program_frame_facts(nullptr);
  if (outcome.program_binding_id.has_value() && !outcome.non_executable.has_value()) {
    const auto revision = RequiredString(prepared, "program_revision");
    const auto bundle_id = RequiredString(prepared, "retained_bundle_id");
    const auto graph_revision = RequiredString(prepared, "graph_revision");
    auto &facts = reads.frame_facts;
    const bool same_facts = facts &&
        facts->first == record_digest &&
        RequiredString(facts->second, "program_binding_id") == outcome.program_binding_id->value() &&
        RequiredString(facts->second, "program_revision") == revision &&
        RequiredString(facts->second, "retained_bundle_id") == bundle_id &&
        RequiredString(facts->second, "graph_revision") == graph_revision;
    if (!same_facts) {
      // Missing frame evidence must not make unrelated persistent reads fail.
      // Null facts cannot authorize a component frame at runtime.
      try {
        const auto &model_map = reads.ModelMap(*bundle);
        const auto binding = reads.Binding(*outcome.program_binding_id, *bundle, model_map);
        if (binding != nullptr &&
            binding->value().program_revision == core::ProgramRevision(revision) &&
            binding->value().retained_bundle_id == core::RetainedBundleId(bundle_id) &&
            binding->value().graph_revision == core::GraphRevision(graph_revision)) {
          facts = std::make_pair(
              record_digest, deployment::CaptureProgramFrameFacts(
                  authored->value(), model_map, record_digest,
                  outcome.program_binding_id->value(), revision, bundle_id, graph_revision));
        }
      } catch (const std::bad_alloc &) {
        throw;
      } catch (const std::exception &) {
        // Preserve the committed Program; only frame-dependent writes refuse.
      }
    }
    if (facts && facts->first == record_digest &&
        RequiredString(facts->second, "program_binding_id") == outcome.program_binding_id->value() &&
        RequiredString(facts->second, "program_revision") == revision &&
        RequiredString(facts->second, "retained_bundle_id") == bundle_id &&
        RequiredString(facts->second, "graph_revision") == graph_revision)
      program_frame_facts = facts->second;
  }
  return CanonicalValue(CanonicalValue::Object{
      {"apply_generation",
       Number(RequiredCounter(record, "apply_generation", 1U),
              "apply_generation")},
      {"apply_id", Number(RequiredCounter(record, "apply_id", 1U), "apply_id")},
      {"program", std::move(program)},
      {"program_frame_facts", std::move(program_frame_facts)},
      {"program_binding_id", outcome.program_binding_id.has_value()
          ? CanonicalValue(outcome.program_binding_id->value()) : CanonicalValue(nullptr)},
      {"retained_bundle_id", RequiredMember(prepared, "retained_bundle_id")},
      {"graph_revision", RequiredMember(prepared, "graph_revision")},
      {"publication_generation",
       Number(publication_generation, "publication_generation")},
      {"record_digest", CanonicalValue(record_digest)},
      {"origin", origin},
      {"scene_initialization", CanonicalValue(initialization)},
      {"schema_version",
       CanonicalValue(std::string(kCommittedScenarioActivationSchemaVersion))},
  });
}

std::shared_ptr<const manyforge::deployment::RetainedBundle>
AppliedProgramProjection::VerifiedActiveBundle(
    RetainedReads &reads, const std::string_view retained_bundle_id,
    const std::string_view graph_revision, const std::string_view invalid_code,
    const std::string_view unavailable_code) const {
  // The publication's bundle (OD-640: verified once per publication, never
  // carried to the next one).
  std::shared_ptr<const manyforge::deployment::RetainedBundle> selected;
  try {
    selected = reads.Bundle(std::string(retained_bundle_id));
  } catch (const core::ProblemError &error) {
    ProblemFail(invalid_code, error.Within("retained_bundle").problem());
  } catch (const std::exception &) {
    ProblemFail(invalid_code, "retained_bundle",
                core::ProblemKind::integrity_failed);
  }
  if (selected == nullptr) {
    ProblemFail(unavailable_code, "retained_bundle_id",
                core::ProblemKind::missing);
  }
  Require(selected->value().cell_graph.cell_id.value() == config_.cell_id &&
              selected->value().cell_graph.graph_revision.value() ==
                  graph_revision &&
              selected->retained_bundle_id().value() == retained_bundle_id,
          invalid_code, "retained_bundle", core::ProblemKind::mismatch);
  return selected;
}

CanonicalValue AppliedProgramProjection::ProjectNodeEnvironment(
    const deployment::RetainedBundle &active_bundle,
    const bool manager_converged) const {
  try {
    return node_environment_projection_.Project(active_bundle, manager_converged);
  } catch (const NodeEnvironmentProjectionError &error) {
    auto failure =
        core::ProblemError(error.problem())
            .Within("node_environment")
            .AsError("node_environment_projection_invalid");
    if (!error.external_text().empty())
      core::SetExternalText(failure, error.external_text());
    throw OperatorAlarmError(std::move(failure));
  }
}

CanonicalValue AppliedProgramProjection::ProgramOf(RetainedReads &reads,
                                                   const CanonicalValue &record,
                                                   const std::string &program_revision) const {
  const auto &prepared = RequiredMember(record, "prepared_activation");
  const auto bundle = reads.Bundle(RequiredString(prepared, "retained_bundle_id"));
  Require(bundle != nullptr, "program_applied_selection_invalid",
          "retained_bundle_id", core::ProblemKind::missing);
  std::shared_ptr<const deployment::ProgramBindingContract> program;
  try {
    program = reads.Program(core::ProgramRevision(program_revision), *bundle);
  } catch (const std::exception &) {
    program = nullptr;
  }
  Require(program != nullptr, "program_applied_selection_unavailable",
          "program_revision", core::ProblemKind::missing);
  return CanonicalValue(CanonicalValue::Object{
      {"program", program->normalized_program_root()},
      {"program_revision", CanonicalValue(program_revision)}});
}

CanonicalValue AppliedProgramProjection::BindingOf(RetainedReads &reads,
                                                   const CanonicalValue &record,
                                                   const std::string &program_binding_id) const {
  const auto &prepared = RequiredMember(record, "prepared_activation");
  const auto bundle = reads.Bundle(RequiredString(prepared, "retained_bundle_id"));
  Require(bundle != nullptr, "program_applied_selection_invalid",
          "retained_bundle_id", core::ProblemKind::missing);
  std::shared_ptr<const deployment::ProgramBinding> binding;
  try {
    binding = reads.Binding(core::ProgramBindingId(program_binding_id), *bundle,
                            reads.ModelMap(*bundle));
  } catch (const std::exception &) {
    binding = nullptr;
  }
  Require(binding != nullptr, "program_applied_selection_unavailable",
          "program_binding_id", core::ProblemKind::missing);
  return CanonicalValue(CanonicalValue::Object{
      {"program_binding", binding->normalized_root()},
      {"program_binding_id", CanonicalValue(program_binding_id)}});
}

namespace {

/// A `manyforge.component_frame_lookup.v1` request, checked.
struct FrameLookupRequest final {
  std::string bundle_id;
  std::string graph_revision;
  std::string component_id;
  std::string frame_id;
  CanonicalValue frame;
};

FrameLookupRequest ValidFrameLookupRequest(const CanonicalValue &request) {
  constexpr auto invalid = "component_frame_lookup_invalid";
  Require(request.is_object() && request.as_object().size() == 4U, invalid,
          "request", core::ProblemKind::cardinality);
  for (const auto field : {"schema_version", "retained_bundle_id", "graph_revision", "frame"})
    Require(request.find_object_member(field) != nullptr, invalid, field,
            core::ProblemKind::missing);
  const auto string_field = [&](const CanonicalValue &object, std::string_view field) {
    const auto *value = object.find_object_member(field);
    const auto *text = value == nullptr ? nullptr : std::get_if<std::string>(&value->storage());
    Require(text != nullptr && !text->empty(), invalid, field,
            core::ProblemKind::wrong_type);
    return *text;
  };
  Require(string_field(request, "schema_version") == "manyforge.component_frame_lookup.v1", invalid,
          "request.schema_version", core::ProblemKind::version_unsupported);
  auto bundle_id = string_field(request, "retained_bundle_id");
  auto graph_revision = string_field(request, "graph_revision");
  const auto &frame = *request.find_object_member("frame");
  Require(frame.is_object() && frame.as_object().size() == 2U &&
              frame.find_object_member("component_id") != nullptr && frame.find_object_member("frame_id") != nullptr,
          invalid, "request.frame", core::ProblemKind::cardinality);
  auto component_id = string_field(frame, "component_id");
  auto frame_id = string_field(frame, "frame_id");
  const auto valid_id = [](const std::string &id, bool component) {
    if (id.empty() || id.size() > 128U) return false;
    const auto lower = [](char c) { return c >= 'a' && c <= 'z'; };
    const auto upper = [](char c) { return c >= 'A' && c <= 'Z'; };
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    return (lower(id.front()) || (!component && (upper(id.front()) || digit(id.front())))) &&
           std::all_of(id.begin() + 1, id.end(), [&](char c) {
             return lower(c) || digit(c) || (!component && upper(c)) || c == '.' || c == '_' || c == '-';
           });
  };
  Require(valid_id(component_id, true) && valid_id(frame_id, false), invalid,
          "request.frame", core::ProblemKind::invalid_identifier);
  return FrameLookupRequest{std::move(bundle_id), std::move(graph_revision),
                            std::move(component_id), std::move(frame_id), frame};
}

/// The lookup names the active Apply's bundle and graph revision.
void RequireCurrentFrameLookup(const CanonicalValue &record,
                               const FrameLookupRequest &lookup) {
  const auto &prepared = RequiredMember(record, "prepared_activation");
  Require(RequiredString(prepared, "retained_bundle_id") == lookup.bundle_id &&
              RequiredString(prepared, "graph_revision") == lookup.graph_revision,
          "component_frame_lookup_stale", "retained_bundle_id",
          core::ProblemKind::stale);
}

/// The lookup's answer from the active bundle (null: not retained) and its
/// model map, read only once the component exists.
CanonicalValue FrameLookupIn(
    const deployment::RetainedBundle *const bundle,
    const std::function<std::shared_ptr<const deployment::VerifiedRetainedModelMap>()>
        &model_map_of,
    const FrameLookupRequest &lookup) {
  Require(bundle != nullptr, "program_applied_selection_invalid",
          "retained_bundle_id", core::ProblemKind::missing);
  const auto &components = bundle->value().cell_graph.controllable_components;
  const bool component_exists =
      std::any_of(components.begin(), components.end(), [&](const auto &component) {
        return component.controllable_component_id.value() == lookup.component_id;
      });
  if (!component_exists) {
    link::ErrorDetailsComponentReferenceT details;
    details.component_id = lookup.component_id;
    details.problem =
        std::make_unique<core::ValidationProblem>(core::ProblemError::Problem(
            "request.frame.component_id", core::ProblemKind::missing));
    throw OperatorAlarmError(
        core::MakeError("component_reference_missing", std::move(details)));
  }
  const auto model_map = model_map_of();
  const deployment::CompositionComponentModelFrame *selected = nullptr;
  for (const auto &path : model_map->frame_paths()) {
    const auto *candidate = std::get_if<deployment::CompositionComponentModelFrame>(&path.terminal_frame);
    if (candidate == nullptr || candidate->controllable_component_id.value() != lookup.component_id ||
        candidate->frame_role_id.value() != lookup.frame_id) continue;
    Require(selected == nullptr || *selected == *candidate, "frame_missing",
            "request.frame", core::ProblemKind::ambiguous_reference);
    selected = candidate;
  }
  Require(selected != nullptr, "frame_missing", "request.frame",
          core::ProblemKind::missing);
  return CanonicalValue(CanonicalValue::Object{
      {"schema_version", CanonicalValue("manyforge.component_frame_lookup_result.v1")},
      {"retained_bundle_id", CanonicalValue(lookup.bundle_id)},
      {"graph_revision", CanonicalValue(lookup.graph_revision)},
      {"frame", lookup.frame}, {"exists", CanonicalValue(true)}});
}

} // namespace

CanonicalValue AppliedProgramProjection::FrameFactsFromStore(
    RetainedReads &reads, const CanonicalValue &identities) const {
  // The same capture the selection carries (CaptureProgramFrameFacts),
  // made again from the identities it names.
  const auto bundle_id = RequiredString(identities, "retained_bundle_id");
  const auto bundle = reads.Bundle(bundle_id);
  Require(bundle != nullptr, "program_applied_selection_unavailable",
          "retained_bundle_id", core::ProblemKind::missing);
  const auto revision = RequiredString(identities, "program_revision");
  const auto program = reads.Program(core::ProgramRevision(revision), *bundle);
  Require(program != nullptr, "program_applied_selection_unavailable",
          "program_revision", core::ProblemKind::missing);
  const auto &model_map = reads.ModelMap(*bundle);
  return deployment::CaptureProgramFrameFacts(
      program->value(), model_map, RequiredString(identities, "record_digest"),
      RequiredString(identities, "program_binding_id"), revision, bundle_id,
      RequiredString(identities, "graph_revision"));
}

CanonicalValue ManagerStatusProjection(const CanonicalValue &runtime_root) {
  const auto &section = RequiredSection(runtime_root, "manager");
  const auto *payload = section.find_object_member("payload");
  if (payload == nullptr || !payload->is_object())
    ProblemFail("manager_source_unavailable", "sections.manager.payload",
                core::ProblemKind::missing);
  const auto *version = payload->find_object_member("api_version");
  if (version == nullptr || !version->is_string() ||
      version->as_string() != "manyforge.manager_source.v3")
    ProblemFail("manager_source_invalid", "payload.api_version",
                core::ProblemKind::version_unsupported);
  const auto *active = payload->find_object_member("active");
  const auto *empty =
      active != nullptr ? active->find_object_member("canonical_empty") : nullptr;
  if (empty == nullptr || !empty->is_bool())
    ProblemFail("manager_source_invalid", "payload.active.canonical_empty",
                core::ProblemKind::wrong_type);
  const auto member = [&](const std::string_view name) {
    const auto *value = section.find_object_member(name);
    return value != nullptr ? *value : CanonicalValue(nullptr);
  };
  return CanonicalValue(CanonicalValue::Object{
      {"schema_version", CanonicalValue("manyforge.manager_status_projection.v2")},
      {"source", CanonicalValue(CanonicalValue::Object{
                     {"available", member("available")},
                     {"freshness", member("freshness")},
                     {"known_gaps", member("known_gaps")},
                     {"projection_generation", member("projection_generation")},
                     {"receiver_age_ns", member("receiver_age_ns")},
                     {"source_content_digest", member("source_content_digest")},
                     {"source_generation", member("source_generation")},
                     {"source_owner_id", member("source_owner_id")},
                 })},
      {"status", *payload},
  });
}

CanonicalValue ManagerGraphProjection(const CanonicalValue &runtime_root) {
  const auto status = ManagerStatusProjection(runtime_root);
  const auto &active =
      *status.find_object_member("status")->find_object_member("active");
  const auto *graph = active.find_object_member("cell_graph");
  if (graph == nullptr || !graph->is_object())
    ProblemFail("manager_source_invalid", "payload.active.cell_graph",
                core::ProblemKind::missing);
  const auto member = [&](const std::string_view name) {
    const auto *value = active.find_object_member(name);
    return value != nullptr ? *value : CanonicalValue(nullptr);
  };
  CanonicalValue::Object projection{
      {"cell_graph", *graph},
      {"graph_revision", member("graph_revision")},
      {"retained_bundle_id", member("retained_bundle_id")},
      {"schema_version", CanonicalValue("manyforge.manager_graph_projection.v2")},
      {"source", *status.find_object_member("source")},
  };
  // The Manager-derived simulator per ROS-hosted component.
  if (const auto *dependencies =
          active.find_object_member("component_simulator_dependencies"))
    projection.emplace_back("component_simulator_dependencies", *dependencies);
  return CanonicalValue(std::move(projection));
}

namespace {

/// `object` without the members `names`.
CanonicalValue Without(const CanonicalValue &object,
                       std::initializer_list<std::string_view> names) {
  CanonicalValue::Object kept;
  for (const auto &[name, member] : object.as_object())
    if (std::find(names.begin(), names.end(), name) == names.end())
      kept.emplace_back(name, member);
  return CanonicalValue(std::move(kept));
}

/// A Program tree node and its children without `metadata`.
CanonicalValue NodeWithoutMetadata(const CanonicalValue &node) {
  if (!node.is_object()) return node;
  CanonicalValue::Object kept;
  for (const auto &[name, member] : node.as_object()) {
    if (name == "metadata") continue;
    if (name == "children" && member.is_array()) {
      CanonicalValue::Array children;
      children.reserve(member.as_array().size());
      for (const auto &child : member.as_array())
        children.push_back(NodeWithoutMetadata(child));
      kept.emplace_back(name, CanonicalValue(std::move(children)));
      continue;
    }
    kept.emplace_back(name, member);
  }
  return CanonicalValue(std::move(kept));
}

/// `applied_program`'s Program without node and scene metadata.
CanonicalValue L2Program(const CanonicalValue &value) {
  CanonicalValue::Object result;
  for (const auto &[name, member] : value.as_object()) {
    if (name != "program" || !member.is_object()) {
      result.emplace_back(name, member);
      continue;
    }
    CanonicalValue::Object program;
    for (const auto &[field, content] : member.as_object()) {
      if (field == "tree") {
        program.emplace_back(field, NodeWithoutMetadata(content));
      } else if (field == "scene" && content.is_array()) {
        CanonicalValue::Array rows;
        rows.reserve(content.as_array().size());
        for (const auto &row : content.as_array())
          rows.push_back(row.is_object() ? Without(row, {"metadata"}) : row);
        program.emplace_back(field, CanonicalValue(std::move(rows)));
      } else {
        program.emplace_back(field, content);
      }
    }
    result.emplace_back(name, CanonicalValue(std::move(program)));
  }
  return CanonicalValue(std::move(result));
}

/// L2RuntimeConfiguration (l2.fbs) of a ros2_control unit's configuration:
/// each controller profile's component.
CanonicalValue L2RuntimeConfiguration(const CanonicalValue &configuration) {
  const auto rows = [&](const std::string_view name) -> const CanonicalValue::Array * {
    const auto *member = configuration.find_object_member(name);
    return member != nullptr && member->is_array() ? &member->as_array() : nullptr;
  };
  const auto component = [](const CanonicalValue &row) {
    const auto *id = row.find_object_member("controllable_component_id");
    return id != nullptr ? *id : CanonicalValue(nullptr);
  };
  CanonicalValue::Array profiles;
  if (const auto *source = rows("controller_profiles"))
    for (const auto &row : *source)
      profiles.emplace_back(CanonicalValue::Object{{"controllable_component_id", component(row)}});
  CanonicalValue::Object result{{"controller_profiles", CanonicalValue(std::move(profiles))}};
  return CanonicalValue(std::move(result));
}

/// `manager_graph` with L2CellGraph's runtime units.
CanonicalValue L2Graph(const CanonicalValue &value) {
  CanonicalValue::Object result;
  for (const auto &[name, member] : value.as_object()) {
    if (name != "cell_graph" || !member.is_object()) {
      result.emplace_back(name, member);
      continue;
    }
    CanonicalValue::Object graph;
    for (const auto &[field, content] : member.as_object()) {
      if (field != "runtime_units" || !content.is_array()) {
        graph.emplace_back(field, content);
        continue;
      }
      CanonicalValue::Array units;
      units.reserve(content.as_array().size());
      for (const auto &unit : content.as_array()) {
        if (!unit.is_object()) {
          units.push_back(unit);
          continue;
        }
        const auto *profile = unit.find_object_member("runtime_profile_id");
        const bool ros = profile != nullptr && profile->is_string() &&
                         profile->as_string() ==
                             deployment::ros2_control_execution_runtime_contract::kRuntimeProfileId;
        const auto *configuration = unit.find_object_member("configuration");
        CanonicalValue::Object reduced;
        for (const auto &[unit_field, unit_value] : unit.as_object()) {
          if (unit_field != "configuration") {
            reduced.emplace_back(unit_field, unit_value);
          } else if (ros && configuration->is_object()) {
            reduced.emplace_back(unit_field, L2RuntimeConfiguration(*configuration));
          }
        }
        units.emplace_back(std::move(reduced));
      }
      graph.emplace_back(field, CanonicalValue(std::move(units)));
    }
    result.emplace_back(name, CanonicalValue(std::move(graph)));
  }
  return CanonicalValue(std::move(result));
}

/// `manager_status` with L2ManagerStatus: `active`'s four members.
CanonicalValue L2Status(const CanonicalValue &value) {
  CanonicalValue::Object result;
  for (const auto &[name, member] : value.as_object()) {
    if (name != "status" || !member.is_object()) {
      result.emplace_back(name, member);
      continue;
    }
    const auto *active = member.find_object_member("active");
    CanonicalValue::Object reduced;
    if (active != nullptr && active->is_object())
      for (const auto &[field, content] : active->as_object())
        if (field == "canonical_empty" || field == "publication" ||
            field == "retained_bundle_id" || field == "graph_revision")
          reduced.emplace_back(field, content);
    result.emplace_back(name, CanonicalValue(CanonicalValue::Object{
                                  {"active", CanonicalValue(std::move(reduced))}}));
  }
  return CanonicalValue(std::move(result));
}

}  // namespace

CanonicalValue L2RunStartValue(const std::string_view read, CanonicalValue value,
                               const std::string_view installed_environment_digest) {
  if (!value.is_object()) return value;
  if (read == "applied_program") return L2Program(value);
  if (read == "manager_graph") return L2Graph(value);
  if (read == "manager_status") return L2Status(value);
  // l2.fbs AppliedStatus has no `message` (OD-516 (3.7)): the reader renders
  // `non_executable`, or the catalog's `program_not_selected`. The one-shot
  // socket's answer keeps it for its REST readers.
  if (read == "applied_status") return Without(value, {"message"});
  if (read == "node_environment") {
    // The engine's palette check (OD-470 (ay), l2.fbs NodeEnvironmentProjection)
    // reads the installed environment beside the active one.
    CanonicalValue::Object members = Without(value, {"catalog", "manifest"}).as_object();
    members.emplace_back("installed_environment_digest",
                         CanonicalValue(std::string(installed_environment_digest)));
    std::sort(members.begin(), members.end(),
              [](const auto &left, const auto &right) { return left.first < right.first; });
    return CanonicalValue(std::move(members));
  }
  return value;
}

// ---- The run-start object (OD-497 (20) M1) ----

namespace {

/// One answer the run-start object holds: its value, or the refusal its read
/// gives (thrown again on each read).
struct HeldRead final {
  CanonicalValue value;
  std::exception_ptr error;

  [[nodiscard]] const CanonicalValue &Get() const {
    if (error != nullptr) std::rethrow_exception(error);
    return value;
  }
};

template <class Read> HeldRead Hold(Read &&read) {
  try {
    return HeldRead{read(), nullptr};
  } catch (...) {
    return HeldRead{CanonicalValue(nullptr), std::current_exception()};
  }
}

/// `derive` of `held`'s value, or its refusal.
template <class Derive> HeldRead HoldFrom(const HeldRead &held, Derive &&derive) {
  if (held.error != nullptr) return held;
  return Hold([&] { return derive(held.value); });
}

const CanonicalValue *MemberOrNull(const CanonicalValue *const object,
                                   const std::string_view name) noexcept {
  return object != nullptr && object->is_object() ? object->find_object_member(name)
                                                  : nullptr;
}

/// The record `manager_payload` lists for its active publication's Apply
/// (the first with that number), unchecked; null when there is none.
const CanonicalValue *KeyRecord(const CanonicalValue &manager_payload) {
  const auto *active = MemberOrNull(&manager_payload, "active");
  const auto *transaction =
      MemberOrNull(MemberOrNull(active, "publication"), "transaction");
  const auto *apply_id = MemberOrNull(transaction, "apply_id");
  const auto *apply_generation = MemberOrNull(transaction, "apply_generation");
  const auto *records =
      MemberOrNull(MemberOrNull(&manager_payload, "apply"), "records");
  if (apply_id == nullptr || apply_generation == nullptr || records == nullptr ||
      !records->is_array())
    return nullptr;
  for (const auto &candidate : records->as_array()) {
    const auto *id = MemberOrNull(&candidate, "apply_id");
    const auto *generation = MemberOrNull(&candidate, "apply_generation");
    if (id != nullptr && generation != nullptr && *id == *apply_id &&
        *generation == *apply_generation)
      return &candidate;
  }
  return nullptr;
}

CanonicalValue CopyOrNull(const CanonicalValue *const value) {
  return value != nullptr ? *value : CanonicalValue(nullptr);
}

bool SameOrNull(const CanonicalValue *const value, const CanonicalValue &held) {
  return value != nullptr ? *value == held : held.is_null();
}

/// The stored-or-fallback choice of a read naming one identity.
bool Names(const std::optional<std::string> &held, const std::string &named) {
  return held.has_value() && *held == named;
}

/// The Manager's own section names itself so (OwnerManagerSectionSource).
const CanonicalValue &ManagerOwner() {
  static const CanonicalValue owner("manager");
  return owner;
}

} // namespace

/// Everything the run-start reads answer that only an Apply changes, for one
/// active publication (OD-494 (8): Apply completes what a run reads at
/// start). Immutable once built; shared by the reading threads. Its key is
/// the publication, its bundle and graph revision, the publication's Apply
/// record as the Manager lists it and the manager section's owner: a reader
/// whose value names another builds a new one. Each answer is the value or
/// the refusal the projection's read gives once the live facts passed.
class AppliedRunStart final {
public:
  /// The object of `input`'s publication: each retained product it reads
  /// verified once (RetainedReads), with the projection's immutable sources.
  [[nodiscard]] static std::shared_ptr<const AppliedRunStart>
  Build(const AppliedProgramProjection &projection, const RunStartMissing &input);

  [[nodiscard]] bool Serves(const CanonicalValue *const source_owner_id,
                            const CanonicalValue &manager_payload) const {
    const auto *active = MemberOrNull(&manager_payload, "active");
    return SameOrNull(source_owner_id, source_owner_id_) &&
           SameOrNull(MemberOrNull(active, "retained_bundle_id"), retained_bundle_id_) &&
           SameOrNull(MemberOrNull(active, "graph_revision"), graph_revision_) &&
           SameOrNull(MemberOrNull(active, "publication"), publication_) &&
           SameOrNull(KeyRecord(manager_payload), record_);
  }

  /// Of the same publication as `other`.
  [[nodiscard]] bool SameKey(const AppliedRunStart &other) const {
    return source_owner_id_ == other.source_owner_id_ &&
           retained_bundle_id_ == other.retained_bundle_id_ &&
           graph_revision_ == other.graph_revision_ && publication_ == other.publication_ &&
           record_ == other.record_;
  }

  struct Environment final {
    CanonicalValue projection;
    std::string digest;
    /// The refusal of its bundle or projection.
    std::exception_ptr error;
  };

  /// The Manager value's generation it was built from (Headless: 0).
  std::uint64_t generation_{};
  CanonicalValue source_owner_id_;
  CanonicalValue retained_bundle_id_;
  CanonicalValue graph_revision_;
  CanonicalValue publication_;
  CanonicalValue record_;
  /// The active node environment, [0] with the runtime not converged, [1]
  /// converged.
  std::array<Environment, 2> environments_;
  /// The publication's bundle as its one verification read it (with the
  /// store's own refusal), for the Headless products read from it.
  std::shared_ptr<const deployment::RetainedBundle> active_bundle_;
  std::exception_ptr active_bundle_error_;
  /// The reads after the active Apply's check, built when the publication
  /// names a checked Apply record. `_full_`: with their artifacts.
  bool records_built_{false};
  HeldRead selection_full_;
  HeldRead selection_;
  /// The selection read answered its node environment (counted per read).
  bool selection_counts_environment_{false};
  HeldRead status_full_;
  HeldRead status_;
  HeldRead committed_full_;
  HeldRead committed_;
  std::optional<std::string> program_revision_;
  HeldRead program_;
  HeldRead program_l2_;
  std::optional<std::string> program_binding_id_;
  HeldRead binding_;
  CanonicalValue frame_fact_identities_;
  HeldRead frame_facts_;
  std::shared_ptr<const deployment::RetainedBundle> bundle_;
  std::exception_ptr bundle_error_;
  std::shared_ptr<const deployment::VerifiedRetainedModelMap> model_map_;
  std::exception_ptr model_map_error_;
};

std::shared_ptr<const AppliedRunStart>
AppliedRunStart::Build(const AppliedProgramProjection &projection,
                       const RunStartMissing &input) {
  auto run = std::make_shared<AppliedRunStart>();
  const auto &payload = *input.manager_payload;
  const auto *source_owner_id =
      input.source_owner_id.is_null() ? nullptr : &input.source_owner_id;
  // This publication's retained products, each verified once (OD-640).
  RetainedReads reads(projection);
  const auto *active = MemberOrNull(&payload, "active");
  run->generation_ = input.generation;
  run->source_owner_id_ = input.source_owner_id;
  run->retained_bundle_id_ = CopyOrNull(MemberOrNull(active, "retained_bundle_id"));
  run->graph_revision_ = CopyOrNull(MemberOrNull(active, "graph_revision"));
  run->publication_ = CopyOrNull(MemberOrNull(active, "publication"));
  run->record_ = CopyOrNull(KeyRecord(payload));

  // The node environment read refuses before it when these are not text.
  if (run->retained_bundle_id_.is_string() && run->graph_revision_.is_string()) {
    try {
      run->active_bundle_ = reads.Bundle(run->retained_bundle_id_.as_string());
    } catch (...) {
      run->active_bundle_error_ = std::current_exception();
    }
    std::shared_ptr<const deployment::RetainedBundle> bundle;
    std::exception_ptr bundle_error;
    try {
      bundle = projection.VerifiedActiveBundle(
          reads, run->retained_bundle_id_.as_string(), run->graph_revision_.as_string(),
          "node_environment_projection_invalid",
          "node_environment_projection_unavailable");
    } catch (...) {
      bundle_error = std::current_exception();
    }
    for (const bool converged : {false, true}) {
      auto &environment = run->environments_[converged ? 1U : 0U];
      if (bundle_error != nullptr) {
        environment.error = bundle_error;
        continue;
      }
      try {
        environment.projection = projection.ProjectNodeEnvironment(*bundle, converged);
        environment.digest = content_identity::framed_sha256(
            kNodeEnvironmentProjectionIdentityDomain,
            kNodeEnvironmentProjectionApiVersion, environment.projection);
      } catch (...) {
        environment.error = std::current_exception();
      }
    }
  }

  // The reads after the Apply's check; a value without a checked record has
  // none (those reads refuse before they use them).
  const CanonicalValue *record = nullptr;
  try {
    record = &AppliedRecordIn(payload);
  } catch (...) {
    return run;
  }
  run->records_built_ = true;
  const auto &prepared = RequiredMember(*record, "prepared_activation");
  // The manager section as the selection names it.
  CanonicalValue::Object section_members{{"payload", payload}};
  if (source_owner_id != nullptr)
    section_members.emplace_back("source_owner_id", *source_owner_id);
  const CanonicalValue manager_section(std::move(section_members));
  const auto environment_of = [&run]() -> CanonicalValue {
    const auto &environment = run->environments_[1];
    if (environment.error != nullptr) std::rethrow_exception(environment.error);
    run->selection_counts_environment_ = true;
    return environment.projection;
  };
  run->selection_full_ = Hold([&] {
    return projection.SelectionOf(reads, manager_section, *record, environment_of, nullptr);
  });
  run->selection_ = HoldFrom(run->selection_full_, [](const CanonicalValue &full) {
    return WithoutFrameFacts(WithoutArtifacts(
        full, {{"program", "program_revision"}, {"program_binding", "program_binding_id"}}));
  });
  run->status_full_ = Hold([&] { return projection.StatusOf(reads, *record); });
  run->status_ = HoldFrom(run->status_full_, [](const CanonicalValue &full) {
    return WithoutArtifacts(full, {{"program", "program_revision"}});
  });
  run->committed_full_ =
      Hold([&] { return projection.CommittedActivationOf(reads, payload, *record); });
  run->committed_ = HoldFrom(run->committed_full_, [&](const CanonicalValue &full) {
    return WithoutFrameFacts(
        WithoutArtifacts(full, {{"program", "program_revision"}}, record));
  });
  if (const auto *revision = MemberOrNull(&prepared, "program_revision");
      revision != nullptr && revision->is_string()) {
    run->program_revision_ = revision->as_string();
    run->program_ =
        Hold([&] { return projection.ProgramOf(reads, *record, *run->program_revision_); });
    run->program_l2_ = HoldFrom(run->program_, [](const CanonicalValue &program) {
      return L2RunStartValue("applied_program", program, "");
    });
  }
  try {
    const auto outcome = ReadAppliedProgramOutcome(prepared);
    if (outcome.program_binding_id.has_value())
      run->program_binding_id_ = outcome.program_binding_id->value();
  } catch (...) {
    // No binding is held; a binding read reads the store.
  }
  if (run->program_binding_id_.has_value())
    run->binding_ =
        Hold([&] { return projection.BindingOf(reads, *record, *run->program_binding_id_); });
  // The identities the selection and the committed activation name for their
  // frame facts (the same capture).
  for (const auto *source : {&run->committed_full_, &run->selection_full_}) {
    const auto *facts = source->error == nullptr
                            ? MemberOrNull(&source->value, "program_frame_facts")
                            : nullptr;
    const auto *identities = MemberOrNull(facts, "identities");
    if (identities == nullptr) continue;
    run->frame_fact_identities_ = *identities;
    run->frame_facts_ =
        Hold([&] { return projection.FrameFactsFromStore(reads, *identities); });
    break;
  }
  // The component frame lookup's bundle and model map.
  try {
    run->bundle_ = reads.Bundle(RequiredString(prepared, "retained_bundle_id"));
  } catch (...) {
    run->bundle_error_ = std::current_exception();
  }
  if (run->bundle_ != nullptr) {
    try {
      run->model_map_ = reads.ModelMapShared(*run->bundle_);
    } catch (...) {
      run->model_map_error_ = std::current_exception();
    }
  }
  return run;
}

namespace {

/// ComponentFrameLookup's answer from the run-start object's bundle and model
/// map (the request named them: RequireCurrentFrameLookup).
CanonicalValue FrameLookupHeld(const AppliedRunStart &run, const FrameLookupRequest &lookup) {
  if (run.bundle_error_ != nullptr) std::rethrow_exception(run.bundle_error_);
  return FrameLookupIn(
      run.bundle_.get(),
      [&run] {
        if (run.model_map_error_ != nullptr) std::rethrow_exception(run.model_map_error_);
        return run.model_map_;
      },
      lookup);
}

} // namespace

std::shared_ptr<const AppliedRunStart> AppliedProgramProjection::RunStartFor(
    const CanonicalValue *const source_owner_id, const CanonicalValue &manager_payload,
    const std::uint64_t generation, const bool records, const bool build) {
  if (auto run = run_start_.load();
      run != nullptr && run->Serves(source_owner_id, manager_payload) &&
      (!records || run->records_built_))
    return run;
  // Never answered from another publication's object.
  RunStartMissing missing{std::make_shared<const CanonicalValue>(manager_payload),
                          CopyOrNull(source_owner_id), generation};
  if (!build) throw missing;
  return Install(BuildRunStart(missing));
}

std::shared_ptr<const AppliedRunStart>
AppliedProgramProjection::BuildRunStart(const RunStartMissing &input) const {
  return AppliedRunStart::Build(*this, input);
}

std::shared_ptr<const AppliedRunStart>
AppliedProgramProjection::Install(std::shared_ptr<const AppliedRunStart> built) {
  auto run = run_start_.load();
  for (;;) {
    // One object per publication: the installed one stands (its answers
    // are the ones already given).
    if (run != nullptr && run->SameKey(*built) &&
        (run->records_built_ || !built->records_built_))
      return run;
    // The object of the newest Manager value stands: a build of an older
    // value answers its own read only.
    if (run != nullptr && run->generation_ > built->generation_) return built;
    if (run_start_.compare_exchange_weak(run, built)) return built;
  }
}

std::shared_ptr<const AppliedRunStart>
AppliedProgramProjection::PublicationOf(const CanonicalValue &runtime_root) {
  const auto &section = RequiredSection(runtime_root, "manager");
  return RunStartFor(section.find_object_member("source_owner_id"),
                     RequiredMember(section, "payload"), 0U, false, false);
}

std::shared_ptr<const deployment::RetainedBundle>
AppliedProgramProjection::PublicationBundle(const AppliedRunStart &run) {
  if (run.active_bundle_error_ != nullptr) std::rethrow_exception(run.active_bundle_error_);
  return run.active_bundle_;
}

bool AppliedProgramProjection::SamePublication(const AppliedRunStart &left,
                                               const AppliedRunStart &right) {
  return left.SameKey(right);
}

bool AppliedProgramProjection::InstallRunStart(
    const std::shared_ptr<const AppliedRunStart> &built, const RunStartMissing &current) {
  const auto *owner =
      current.source_owner_id.is_null() ? nullptr : &current.source_owner_id;
  if (!built->Serves(owner, *current.manager_payload)) return false;
  static_cast<void>(Install(built));
  return true;
}

void AppliedProgramProjection::CountNodeEnvironment(const std::string &digest) {
  if (node_environment_generation_ == 0U) {
    node_environment_generation_ = 1U;
  } else if (digest != previous_node_environment_digest_) {
    Require(node_environment_generation_ < kMaximumSafeInteger,
            "node_environment_projection_invalid", "source_generation",
            core::ProblemKind::out_of_range);
    ++node_environment_generation_;
  }
  previous_node_environment_digest_ = digest;
}

CanonicalValue AppliedProgramProjection::SelectionFrom(
    const AppliedRunStart &run, const bool include_artifacts,
    const CanonicalValue *const runtime_root) {
  // The selection read its node environment (counted) where it did.
  if (run.selection_counts_environment_) {
    if (runtime_root != nullptr)
      static_cast<void>(NodeEnvironment(*runtime_root));
    else
      CountNodeEnvironment(run.environments_[1].digest);
  }
  const auto &full = run.selection_full_.Get();
  if (runtime_root != nullptr) {
    static_cast<void>(RequiredSection(*runtime_root, "logical_scene"));
    static_cast<void>(RequiredSection(*runtime_root, "scene_runtime"));
  }
  return include_artifacts ? full : run.selection_.Get();
}

CanonicalValue AppliedProgramProjection::ProgramFrom(const AppliedRunStart &run,
                                                     const CanonicalValue &record,
                                                     const std::string &program_revision,
                                                     const bool l2) {
  if (Names(run.program_revision_, program_revision))
    return (l2 ? run.program_l2_ : run.program_).Get();
  // Another revision than the active Apply's: read from the store.
  RetainedReads reads(*this);
  auto program = ProgramOf(reads, record, program_revision);
  return l2 ? L2RunStartValue("applied_program", std::move(program), "")
            : program;
}

CanonicalValue AppliedProgramProjection::BindingFrom(const AppliedRunStart &run,
                                                     const CanonicalValue &record,
                                                     const std::string &program_binding_id) {
  if (Names(run.program_binding_id_, program_binding_id)) return run.binding_.Get();
  RetainedReads reads(*this);
  return BindingOf(reads, record, program_binding_id);
}

// ---- The projection's reads of a runtime root, from the run-start object ----

CanonicalValue AppliedProgramProjection::Selection(const CanonicalValue &runtime_root,
                                                   const bool include_artifacts) {
  // Freshness, convergence and the successful Apply are verified first.
  static_cast<void>(ActiveAppliedRecord(runtime_root));
  const auto &section = RequiredSection(runtime_root, "manager");
  const auto run = RunStartFor(section.find_object_member("source_owner_id"),
                               RequiredMember(section, "payload"), 0U, true, false);
  return SelectionFrom(*run, include_artifacts, &runtime_root);
}

CanonicalValue AppliedProgramProjection::Status(const CanonicalValue &runtime_root,
                                                const bool include_artifacts) {
  static_cast<void>(ActiveAppliedRecord(runtime_root));
  const auto &section = RequiredSection(runtime_root, "manager");
  const auto run = RunStartFor(section.find_object_member("source_owner_id"),
                               RequiredMember(section, "payload"), 0U, true, false);
  return (include_artifacts ? run->status_full_ : run->status_).Get();
}

CanonicalValue AppliedProgramProjection::CommittedActivation(
    const CanonicalValue &runtime_root, const bool include_artifacts) {
  // One Manager source snapshot answers which committed activation is current.
  static_cast<void>(ActiveAppliedRecord(runtime_root));
  const auto &section = RequiredSection(runtime_root, "manager");
  const auto run = RunStartFor(section.find_object_member("source_owner_id"),
                               RequiredMember(section, "payload"), 0U, true, false);
  return (include_artifacts ? run->committed_full_ : run->committed_).Get();
}

CanonicalValue AppliedProgramProjection::Program(const CanonicalValue &runtime_root,
                                                 const std::string &program_revision) {
  // The revision the first read named, from the content-addressed store,
  // verified against the active bundle; unavailable only when it is no
  // longer retained.
  const auto &record = ActiveAppliedRecord(runtime_root);
  const auto &section = RequiredSection(runtime_root, "manager");
  const auto run = RunStartFor(section.find_object_member("source_owner_id"),
                               RequiredMember(section, "payload"), 0U, true, false);
  return ProgramFrom(*run, record, program_revision, false);
}

CanonicalValue AppliedProgramProjection::Binding(const CanonicalValue &runtime_root,
                                                 const std::string &program_binding_id) {
  const auto &record = ActiveAppliedRecord(runtime_root);
  const auto &section = RequiredSection(runtime_root, "manager");
  const auto run = RunStartFor(section.find_object_member("source_owner_id"),
                               RequiredMember(section, "payload"), 0U, true, false);
  return BindingFrom(*run, record, program_binding_id);
}

CanonicalValue AppliedProgramProjection::ComponentFrameLookup(const CanonicalValue &runtime_root,
                                                              const CanonicalValue &request) {
  const auto lookup = ValidFrameLookupRequest(request);
  const auto &record = ActiveAppliedRecord(runtime_root);
  RequireCurrentFrameLookup(record, lookup);
  const auto &section = RequiredSection(runtime_root, "manager");
  const auto run = RunStartFor(section.find_object_member("source_owner_id"),
                               RequiredMember(section, "payload"), 0U, true, false);
  return FrameLookupHeld(*run, lookup);
}

CanonicalValue AppliedProgramProjection::ActiveFrameFacts(const CanonicalValue &runtime_root,
                                                          const CanonicalValue &identities) {
  // The engine's run-start read (OD-470 (x)): only for the active bundle,
  // with the refusal the retained_model_map read it replaces gave.
  const auto &record = ActiveAppliedRecord(runtime_root);
  const auto &prepared = RequiredMember(record, "prepared_activation");
  Require(RequiredString(prepared, "retained_bundle_id") ==
              RequiredString(identities, "retained_bundle_id"),
          "program_applied_selection_unavailable", "retained_bundle_id",
          core::ProblemKind::mismatch);
  const auto &section = RequiredSection(runtime_root, "manager");
  const auto run = RunStartFor(section.find_object_member("source_owner_id"),
                               RequiredMember(section, "payload"), 0U, true, false);
  return FrameFactsFrom(run.get(), identities);
}

CanonicalValue AppliedProgramProjection::FrameFactsFrom(const AppliedRunStart *const run,
                                                        const CanonicalValue &identities) const {
  // The publication's capture when the identities are its own; others are
  // made again from the store.
  if (run != nullptr && !run->frame_fact_identities_.is_null() &&
      identities == run->frame_fact_identities_)
    return run->frame_facts_.Get();
  RetainedReads reads(*this);
  return FrameFactsFromStore(reads, identities);
}

CanonicalValue AppliedProgramProjection::NodeEnvironment(const CanonicalValue &runtime_root) {
  const auto &manager_section = RequiredSection(runtime_root, "manager");
  return NodeEnvironmentOf(
      manager_section.find_object_member("source_owner_id"),
      RequiredMember(manager_section, "payload"), 0U, false,
      [&manager_section]() -> const CanonicalValue & { return manager_section; });
}

CanonicalValue AppliedProgramProjection::NodeEnvironmentOf(
    const CanonicalValue *const source_owner_id, const CanonicalValue &manager_payload,
    const std::uint64_t generation, const bool build,
    const std::function<const CanonicalValue &()> &manager_section_of) {
  if (std::holds_alternative<std::nullptr_t>(manager_payload.storage())) {
    ProblemFail("node_environment_projection_unavailable",
                "sections.manager.payload", core::ProblemKind::missing);
  }
  Require(manager_payload.is_object(), "node_environment_projection_invalid",
          "sections.manager.payload", core::ProblemKind::wrong_type);
  const auto &active = RequiredMember(manager_payload, "active");
  static_cast<void>(RequiredString(active, "retained_bundle_id"));
  static_cast<void>(RequiredString(active, "graph_revision"));
  const auto manager_ready = RequiredBool(manager_payload, "manager_ready");
  const auto &manager_runtime = RequiredMember(manager_payload, "runtime");
  const auto manager_converged = RequiredBool(manager_runtime, "converged");
  Require(manager_ready == manager_converged,
          "node_environment_projection_invalid",
          "sections.manager.payload.runtime.converged",
          core::ProblemKind::mismatch);

  const auto run = RunStartFor(source_owner_id, manager_payload, generation, false, build);
  const auto &environment = run->environments_[manager_converged ? 1U : 0U];
  if (environment.error != nullptr) std::rethrow_exception(environment.error);
  CountNodeEnvironment(environment.digest);

  const auto &manager_section = manager_section_of();
  CanonicalValue::Object result = environment.projection.as_object();
  result.emplace_back(
      "source",
      CanonicalValue(CanonicalValue::Object{
          {"available", RequiredMember(manager_section, "available")},
          {"freshness", RequiredMember(manager_section, "freshness")},
          {"known_gaps", RequiredMember(manager_section, "known_gaps")},
          {"projection_generation",
           Number(node_environment_generation_, "projection_generation")},
          {"receiver_age_ns",
           RequiredMember(manager_section, "receiver_age_ns")},
          {"selection_projection_generation",
           RequiredMember(manager_section, "projection_generation")},
          {"selection_source_content_digest",
           RequiredMember(manager_section, "source_content_digest")},
          {"selection_source_generation",
           RequiredMember(manager_section, "source_generation")},
          {"selection_source_owner_id",
           RequiredMember(manager_section, "source_owner_id")},
          {"source_content_digest", CanonicalValue(environment.digest)},
          {"source_generation",
           Number(node_environment_generation_, "source_generation")},
          {"source_owner_id",
           CanonicalValue(config_.owner_id + ".node-environment")},
          {"source_owner_kind", CanonicalValue("node_environment_projection")},
      }));
  return CanonicalValue(std::move(result));
}

// ---- The Manager's readers ----

AppliedRunStartReader::AppliedRunStartReader(
    AppliedProgramProjectionConfig config,
    std::atomic<std::shared_ptr<const AppliedRunStart>> &current)
    : projection_(std::move(config), current) {}

AppliedRunStartReader::~AppliedRunStartReader() = default;

void AppliedRunStartReader::Refresh(const OwnManagerSection &section) {
  static_cast<void>(projection_.RunStartFor(&ManagerOwner(), *section.payload,
                                            section.generation, false, true));
}

CanonicalValue AppliedRunStartReader::Read(
    const std::string_view kind, const std::optional<CanonicalValue> &members,
    const std::shared_ptr<const OwnManagerSection> &section, const bool l2,
    const bool build) {
  const auto l2_value = [&](CanonicalValue value) {
    return l2 ? L2RunStartValue(kind, std::move(value), InstalledEnvironmentDigest())
              : std::move(value);
  };
  const bool record_read =
      kind == "applied_selection" || kind == "applied_status" ||
      kind == "committed_activation" || kind == "applied_program" ||
      kind == "applied_binding" || kind == "component_frame_lookup" ||
      kind == "program_frame_facts";
  if (!record_read) {
    // node_environment, as AppliedProgramProjection::NodeEnvironment of the
    // Manager's own root.
    if (section == nullptr)
      ProblemFail("node_environment_projection_unavailable",
                  "sections.manager.payload", core::ProblemKind::missing);
    std::optional<CanonicalValue> manager_section;
    return l2_value(projection_.NodeEnvironmentOf(
        &ManagerOwner(), *section->payload, section->generation, build,
        [&]() -> const CanonicalValue & {
          manager_section = OwnerManagerSectionSource(
              section->generation, section->observed_at_ns, *section->payload);
          return *manager_section;
        }));
  }
  // The lookup's request is checked before the active Apply.
  std::optional<FrameLookupRequest> lookup;
  if (kind == "component_frame_lookup") lookup = ValidFrameLookupRequest(*members);
  // What changes after Apply: the value is there (the owner's own value is
  // fresh), the runtime converged and the Manager is ready, the record.
  Require(section != nullptr, "program_applied_selection_unavailable",
          "sections.manager", core::ProblemKind::stale);
  const auto &manager_payload = *section->payload;
  RequireActiveRuntime(manager_payload);
  const auto &record = AppliedRecordIn(manager_payload);
  if (lookup.has_value()) RequireCurrentFrameLookup(record, *lookup);
  const auto run = projection_.RunStartFor(&ManagerOwner(), manager_payload,
                                           section->generation, true, build);
  if (kind == "applied_selection")
    return l2_value(projection_.SelectionFrom(*run, false, nullptr));
  if (kind == "applied_status") return l2_value(run->status_.Get());
  if (kind == "committed_activation") return l2_value(run->committed_.Get());
  if (kind == "applied_program")
    return projection_.ProgramFrom(
        *run, record, members->find_object_member("program_revision")->as_string(), l2);
  if (kind == "applied_binding")
    return l2_value(projection_.BindingFrom(
        *run, record, members->find_object_member("program_binding_id")->as_string()));
  if (kind == "component_frame_lookup") return l2_value(FrameLookupHeld(*run, *lookup));
  // program_frame_facts (AppliedProgramProjection::ActiveFrameFacts).
  const auto &identities = *members;
  const auto &prepared = RequiredMember(record, "prepared_activation");
  Require(RequiredString(prepared, "retained_bundle_id") ==
              RequiredString(identities, "retained_bundle_id"),
          "program_applied_selection_unavailable", "retained_bundle_id",
          core::ProblemKind::mismatch);
  return l2_value(projection_.FrameFactsFrom(run.get(), identities));
}

} // namespace manyforge::headless
