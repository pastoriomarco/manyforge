// The applied Program's projections; see applied_program_projection.hpp.
// Moved unchanged from headless_api_core.cpp (industrial execution S1.10).

#include "manyforge_headless/applied_program_projection.hpp"

#include "manyforge_headless/operator_alarm_owner.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_deployment/artifact_codec.hpp>
#include <manyforge_deployment/io_signal_catalog.hpp>
#include <manyforge_deployment/prepared_activation_input.hpp>
#include <manyforge_deployment/program_binding_outcome.hpp>
#include <manyforge_deployment/program_reference_facts.hpp>
#include <manyforge_deployment/retained_bundle.hpp>
#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>

#include <cmath>
#include <cstdint>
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
/// retained_bundle_id, graph_revision}}`): a reader makes it again with
/// AppliedProgramProjection::FrameFacts (the same capture), so the facts,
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
    : config_(std::move(config)),
      retained_bundle_source_(config_.package_root, config_.artifact_root),
      program_repository_(config_.artifact_root),
      binding_repository_(config_.artifact_root),
      retained_model_map_source_(config_.package_root, config_.artifact_root),
      // This reader validates the final path component with symlink_status;
      // "." keeps that component directory-valued.
      node_environment_projection_(config_.package_root / ".",
                                   config_.node_catalog_path,
                                   config_.node_environment_manifest_path) {}

const CanonicalValue &AppliedProgramProjection::ActiveAppliedRecord(
    const CanonicalValue &runtime_root) {
  const auto &manager_section = RequiredSection(runtime_root, "manager");
  Require(SectionFresh(manager_section), "program_applied_selection_unavailable",
          "sections.manager", core::ProblemKind::stale);
  const auto &manager_payload = RequiredMember(manager_section, "payload");
  Require(manager_payload.is_object(), "program_applied_selection_unavailable",
          "sections.manager.payload", core::ProblemKind::missing);
  const auto &active = RequiredMember(manager_payload, "active");
  Require(RequiredBool(manager_payload, "manager_ready") &&
              RequiredBool(RequiredMember(manager_payload, "runtime"),
                           "converged"),
          "program_applied_selection_not_active",
          "sections.manager.payload.runtime.converged",
          core::ProblemKind::mismatch);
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

CanonicalValue AppliedProgramProjection::Selection(
    const CanonicalValue &runtime_root, const bool include_artifacts) {
  if (!include_artifacts)
    return WithoutFrameFacts(
        WithoutArtifacts(Selection(runtime_root, true),
                         {{"program", "program_revision"},
                          {"program_binding", "program_binding_id"}}));
  // Freshness, convergence and the successful Apply are verified first.
  const auto &record = ActiveAppliedRecord(runtime_root);
  const auto &manager_section = RequiredSection(runtime_root, "manager");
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
  const auto bundle = retained_bundle_source_.get_verified(
      core::RetainedBundleId(active_bundle_id));
  Require(bundle != nullptr, "program_applied_selection_invalid",
          "retained_bundle_id", core::ProblemKind::missing);
  auto model_map = LoadActiveProgramModelMap(*bundle, retained_model_map_source_);
  const auto program_revision =
      core::ProgramRevision(RequiredString(prepared, "program_revision"));
  const auto binding_id = *outcome.program_binding_id;
  const auto program =
      program_repository_.get_verified(program_revision, *bundle);
  std::shared_ptr<const deployment::ProgramBinding> binding;
  try {
    const deployment::FilesystemVerifiedCatalogArtifactSource catalog(config_.artifact_root);
    binding = binding_repository_.get_verified(binding_id, *bundle, model_map, catalog);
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

  // Keep one facts capture for the active Apply.
  const auto record_digest = RequiredString(record, "intent_digest");
  const bool same_facts = applied_program_frame_facts_ &&
      applied_program_frame_facts_->first == record_digest &&
      RequiredString(applied_program_frame_facts_->second, "program_binding_id") == binding_id.value() &&
      RequiredString(applied_program_frame_facts_->second, "program_revision") == program_revision.value() &&
      RequiredString(applied_program_frame_facts_->second, "retained_bundle_id") == active_bundle_id &&
      RequiredString(applied_program_frame_facts_->second, "graph_revision") == active_graph_revision;
  if (!same_facts) {
    applied_program_frame_facts_ = std::make_pair(
        record_digest, deployment::CaptureProgramFrameFacts(
            program->value(), model_map, record_digest, binding_id.value(),
            program_revision.value(), active_bundle_id, active_graph_revision));
  }
  const auto &program_frame_facts = applied_program_frame_facts_->second;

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

  const auto environment = NodeEnvironment(runtime_root);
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

  static_cast<void>(RequiredSection(runtime_root, "logical_scene"));
  static_cast<void>(RequiredSection(runtime_root, "scene_runtime"));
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

CanonicalValue AppliedProgramProjection::Status(
    const CanonicalValue &runtime_root, const bool include_artifacts) {
  if (!include_artifacts)
    return WithoutArtifacts(Status(runtime_root, true),
                            {{"program", "program_revision"}});
  const auto &record = ActiveAppliedRecord(runtime_root);
  const auto &prepared = RequiredMember(record, "prepared_activation");
  const auto outcome = ReadAppliedProgramOutcome(prepared);
  const auto &origin = ReadPreparedOrigin(prepared);
  // Derived from the durable active Apply on every read; nothing here is a
  // stored warning that could outlive the facts it describes.
  CanonicalValue program(nullptr);
  CanonicalValue non_executable(nullptr);
  if (outcome.non_executable.has_value()) {
    const auto bundle = retained_bundle_source_.get_verified(
        core::RetainedBundleId(RequiredString(prepared, "retained_bundle_id")));
    Require(bundle != nullptr, "program_applied_selection_invalid",
            "retained_bundle_id", core::ProblemKind::missing);
    const auto authored = program_repository_.get_verified(
        core::ProgramRevision(RequiredString(prepared, "program_revision")),
        *bundle);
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

CanonicalValue AppliedProgramProjection::CommittedActivation(
    const CanonicalValue &runtime_root, const bool include_artifacts) {
  if (!include_artifacts)
    return WithoutFrameFacts(
        WithoutArtifacts(CommittedActivation(runtime_root, true),
                         {{"program", "program_revision"}},
                         &ActiveAppliedRecord(runtime_root)));
  // One Manager source snapshot answers which committed activation is current.
  const auto &record = ActiveAppliedRecord(runtime_root);
  const auto &manager_payload =
      RequiredMember(RequiredSection(runtime_root, "manager"), "payload");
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
    bundle = retained_bundle_source_.get_verified(
        core::RetainedBundleId(RequiredString(prepared, "retained_bundle_id")));
    Require(bundle != nullptr, "program_applied_selection_invalid",
            "retained_bundle_id", core::ProblemKind::missing);
    authored = program_repository_.get_verified(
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
    const bool same_facts = applied_program_frame_facts_ &&
        applied_program_frame_facts_->first == record_digest &&
        RequiredString(applied_program_frame_facts_->second, "program_binding_id") == outcome.program_binding_id->value() &&
        RequiredString(applied_program_frame_facts_->second, "program_revision") == revision &&
        RequiredString(applied_program_frame_facts_->second, "retained_bundle_id") == bundle_id &&
        RequiredString(applied_program_frame_facts_->second, "graph_revision") == graph_revision;
    if (!same_facts) {
      // Missing frame evidence must not make unrelated persistent reads fail.
      // Null facts cannot authorize a component frame at runtime.
      try {
        const auto model_map = LoadActiveProgramModelMap(*bundle, retained_model_map_source_);
        const deployment::FilesystemVerifiedCatalogArtifactSource catalog(config_.artifact_root);
        const auto binding = binding_repository_.get_verified(*outcome.program_binding_id, *bundle, model_map, catalog);
        if (binding != nullptr &&
            binding->value().program_revision == core::ProgramRevision(revision) &&
            binding->value().retained_bundle_id == core::RetainedBundleId(bundle_id) &&
            binding->value().graph_revision == core::GraphRevision(graph_revision)) {
          applied_program_frame_facts_ = std::make_pair(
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
    if (applied_program_frame_facts_ && applied_program_frame_facts_->first == record_digest &&
        RequiredString(applied_program_frame_facts_->second, "program_binding_id") == outcome.program_binding_id->value() &&
        RequiredString(applied_program_frame_facts_->second, "program_revision") == revision &&
        RequiredString(applied_program_frame_facts_->second, "retained_bundle_id") == bundle_id &&
        RequiredString(applied_program_frame_facts_->second, "graph_revision") == graph_revision)
      program_frame_facts = applied_program_frame_facts_->second;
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
    const std::string_view retained_bundle_id,
    const std::string_view graph_revision, const std::string_view invalid_code,
    const std::string_view unavailable_code) {
  if (verified_active_bundle_ == nullptr ||
      verified_active_bundle_->retained_bundle_id().value() !=
          retained_bundle_id) {
    std::shared_ptr<const manyforge::deployment::RetainedBundle> selected;
    try {
      selected = retained_bundle_source_.get_verified(
          manyforge::core::RetainedBundleId(std::string(retained_bundle_id)));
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

    // Retained bundles are immutable content-addressed products. Verify once
    // for each Manager-selected identity in this process, then reuse the
    // closed object for read projections instead of reparsing the same files
    // on every authoring callback.
    verified_active_bundle_ = std::move(selected);
  }
  Require(
      verified_active_bundle_->value().cell_graph.cell_id.value() ==
              config_.cell_id &&
          verified_active_bundle_->value().cell_graph.graph_revision.value() ==
              graph_revision &&
          verified_active_bundle_->retained_bundle_id().value() ==
              retained_bundle_id,
      invalid_code, "retained_bundle", core::ProblemKind::mismatch);
  return verified_active_bundle_;
}

CanonicalValue AppliedProgramProjection::NodeEnvironment(
    const CanonicalValue &runtime_root) {
  const auto &manager_section = RequiredSection(runtime_root, "manager");
  const auto &manager_payload = RequiredMember(manager_section, "payload");
  if (std::holds_alternative<std::nullptr_t>(manager_payload.storage())) {
    ProblemFail("node_environment_projection_unavailable",
                "sections.manager.payload", core::ProblemKind::missing);
  }
  Require(manager_payload.is_object(), "node_environment_projection_invalid",
          "sections.manager.payload", core::ProblemKind::wrong_type);
  const auto &active = RequiredMember(manager_payload, "active");
  const auto retained_bundle_id = RequiredString(active, "retained_bundle_id");
  const auto graph_revision = RequiredString(active, "graph_revision");
  const auto manager_ready = RequiredBool(manager_payload, "manager_ready");
  const auto &manager_runtime = RequiredMember(manager_payload, "runtime");
  const auto manager_converged = RequiredBool(manager_runtime, "converged");
  Require(manager_ready == manager_converged,
          "node_environment_projection_invalid",
          "sections.manager.payload.runtime.converged",
          core::ProblemKind::mismatch);

  const auto active_bundle = VerifiedActiveBundle(
      retained_bundle_id, graph_revision, "node_environment_projection_invalid",
      "node_environment_projection_unavailable");

  CanonicalValue projection;
  try {
    projection =
        node_environment_projection_.Project(*active_bundle, manager_converged);
  } catch (const NodeEnvironmentProjectionError &error) {
    auto failure =
        core::ProblemError(error.problem())
            .Within("node_environment")
            .AsError("node_environment_projection_invalid");
    if (!error.external_text().empty())
      core::SetExternalText(failure, error.external_text());
    throw OperatorAlarmError(std::move(failure));
  }
  const auto semantic_digest = content_identity::framed_sha256(
      kNodeEnvironmentProjectionIdentityDomain,
      kNodeEnvironmentProjectionApiVersion, projection);
  if (node_environment_generation_ == 0U) {
    node_environment_generation_ = 1U;
  } else if (semantic_digest != previous_node_environment_digest_) {
    Require(node_environment_generation_ < kMaximumSafeInteger,
            "node_environment_projection_invalid", "source_generation",
            core::ProblemKind::out_of_range);
    ++node_environment_generation_;
  }
  previous_node_environment_digest_ = semantic_digest;

  CanonicalValue::Object result = projection.as_object();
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
          {"source_content_digest", CanonicalValue(semantic_digest)},
          {"source_generation",
           Number(node_environment_generation_, "source_generation")},
          {"source_owner_id",
           CanonicalValue(config_.owner_id + ".node-environment")},
          {"source_owner_kind", CanonicalValue("node_environment_projection")},
      }));
  return CanonicalValue(std::move(result));
}

CanonicalValue AppliedProgramProjection::Program(const CanonicalValue &runtime_root,
                                                 const std::string &program_revision) {
  // The revision the first read named, from the content-addressed store,
  // verified against the active bundle; unavailable only when it is no
  // longer retained there.
  const auto &record = ActiveAppliedRecord(runtime_root);
  const auto &prepared = RequiredMember(record, "prepared_activation");
  const auto bundle = retained_bundle_source_.get_verified(
      core::RetainedBundleId(RequiredString(prepared, "retained_bundle_id")));
  Require(bundle != nullptr, "program_applied_selection_invalid",
          "retained_bundle_id", core::ProblemKind::missing);
  std::shared_ptr<const deployment::ProgramBindingContract> program;
  try {
    program = program_repository_.get_verified(core::ProgramRevision(program_revision),
                                               *bundle);
  } catch (const std::exception &) {
    program = nullptr;
  }
  Require(program != nullptr, "program_applied_selection_unavailable",
          "program_revision", core::ProblemKind::missing);
  return CanonicalValue(CanonicalValue::Object{
      {"program", program->normalized_program_root()},
      {"program_revision", CanonicalValue(program_revision)}});
}

CanonicalValue AppliedProgramProjection::Binding(const CanonicalValue &runtime_root,
                                                 const std::string &program_binding_id) {
  const auto &record = ActiveAppliedRecord(runtime_root);
  const auto &prepared = RequiredMember(record, "prepared_activation");
  const auto bundle = retained_bundle_source_.get_verified(
      core::RetainedBundleId(RequiredString(prepared, "retained_bundle_id")));
  Require(bundle != nullptr, "program_applied_selection_invalid",
          "retained_bundle_id", core::ProblemKind::missing);
  std::shared_ptr<const deployment::ProgramBinding> binding;
  try {
    const auto model_map = LoadActiveProgramModelMap(*bundle, retained_model_map_source_);
    const deployment::FilesystemVerifiedCatalogArtifactSource catalog(config_.artifact_root);
    binding = binding_repository_.get_verified(core::ProgramBindingId(program_binding_id),
                                               *bundle, model_map, catalog);
  } catch (const std::exception &) {
    binding = nullptr;
  }
  Require(binding != nullptr, "program_applied_selection_unavailable",
          "program_binding_id", core::ProblemKind::missing);
  return CanonicalValue(CanonicalValue::Object{
      {"program_binding", binding->normalized_root()},
      {"program_binding_id", CanonicalValue(program_binding_id)}});
}

CanonicalValue AppliedProgramProjection::ComponentFrameLookup(const CanonicalValue &runtime_root,
                                                              const CanonicalValue &request) {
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
  const auto bundle_id = string_field(request, "retained_bundle_id");
  const auto graph_revision = string_field(request, "graph_revision");
  const auto &frame = *request.find_object_member("frame");
  Require(frame.is_object() && frame.as_object().size() == 2U &&
              frame.find_object_member("component_id") != nullptr && frame.find_object_member("frame_id") != nullptr,
          invalid, "request.frame", core::ProblemKind::cardinality);
  const auto component_id = string_field(frame, "component_id");
  const auto frame_id = string_field(frame, "frame_id");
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
  const auto &record = ActiveAppliedRecord(runtime_root);
  const auto &prepared = RequiredMember(record, "prepared_activation");
  Require(RequiredString(prepared, "retained_bundle_id") == bundle_id &&
              RequiredString(prepared, "graph_revision") == graph_revision,
          "component_frame_lookup_stale", "retained_bundle_id",
          core::ProblemKind::stale);
  const auto bundle = retained_bundle_source_.get_verified(core::RetainedBundleId(bundle_id));
  Require(bundle != nullptr, "program_applied_selection_invalid",
          "retained_bundle_id", core::ProblemKind::missing);
  const auto &components = bundle->value().cell_graph.controllable_components;
  const bool component_exists =
      std::any_of(components.begin(), components.end(), [&](const auto &component) {
        return component.controllable_component_id.value() == component_id;
      });
  if (!component_exists) {
    link::ErrorDetailsComponentReferenceT details;
    details.component_id = component_id;
    details.problem =
        std::make_unique<core::ValidationProblem>(core::ProblemError::Problem(
            "request.frame.component_id", core::ProblemKind::missing));
    throw OperatorAlarmError(
        core::MakeError("component_reference_missing", std::move(details)));
  }
  const auto model_map = LoadActiveProgramModelMap(*bundle, retained_model_map_source_);
  const deployment::CompositionComponentModelFrame *selected = nullptr;
  for (const auto &path : model_map.frame_paths()) {
    const auto *candidate = std::get_if<deployment::CompositionComponentModelFrame>(&path.terminal_frame);
    if (candidate == nullptr || candidate->controllable_component_id.value() != component_id ||
        candidate->frame_role_id.value() != frame_id) continue;
    Require(selected == nullptr || *selected == *candidate, "frame_missing",
            "request.frame", core::ProblemKind::ambiguous_reference);
    selected = candidate;
  }
  Require(selected != nullptr, "frame_missing", "request.frame",
          core::ProblemKind::missing);
  return CanonicalValue(CanonicalValue::Object{
      {"schema_version", CanonicalValue("manyforge.component_frame_lookup_result.v1")},
      {"retained_bundle_id", CanonicalValue(bundle_id)},
      {"graph_revision", CanonicalValue(graph_revision)},
      {"frame", frame}, {"exists", CanonicalValue(true)}});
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
  return FrameFacts(identities);
}

CanonicalValue AppliedProgramProjection::FrameFacts(const CanonicalValue &identities) {
  // The same capture the selection carries (CaptureProgramFrameFacts),
  // made again from the identities it names.
  const auto bundle_id = RequiredString(identities, "retained_bundle_id");
  const auto bundle =
      retained_bundle_source_.get_verified(core::RetainedBundleId(bundle_id));
  Require(bundle != nullptr, "program_applied_selection_unavailable",
          "retained_bundle_id", core::ProblemKind::missing);
  const auto revision = RequiredString(identities, "program_revision");
  const auto program =
      program_repository_.get_verified(core::ProgramRevision(revision), *bundle);
  Require(program != nullptr, "program_applied_selection_unavailable",
          "program_revision", core::ProblemKind::missing);
  const auto model_map = LoadActiveProgramModelMap(*bundle, retained_model_map_source_);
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
      version->as_string() != "manyforge.manager_source.v2")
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
/// each controller profile's component; each gripper target's component,
/// actuation kind, output mode and whether `pneumatic_io` is set (the
/// engine's lane-free tool check, run_starter.cpp).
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
  if (const auto *source = rows("gripper_target_configurations")) {
    CanonicalValue::Array grippers;
    for (const auto &row : *source) {
      const auto member = [&](const std::string_view name) {
        const auto *value = row.find_object_member(name);
        return value != nullptr ? *value : CanonicalValue(nullptr);
      };
      const auto *pneumatic = row.find_object_member("pneumatic_io");
      grippers.emplace_back(CanonicalValue::Object{
          {"actuation_kind", member("actuation_kind")},
          {"controllable_component_id", component(row)},
          {"output_mode", member("output_mode")},
          {"pneumatic_io_present", CanonicalValue(pneumatic != nullptr && !pneumatic->is_null())},
      });
    }
    result.emplace_back("gripper_target_configurations", CanonicalValue(std::move(grippers)));
  }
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

} // namespace manyforge::headless
