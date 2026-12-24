#include <manyforge_deployment/retained_io_policy_compiler.hpp>

#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>
#include <manyforge_core/types/typed_error.hpp>
#include <string>

#include "program_io_condition_compiler_internal.hpp"

namespace manyforge::deployment {
namespace {
const CanonicalValue &member(const CanonicalValue &value,
                             std::string_view name) {
  const auto *found = value.find_object_member(name);
  if (!found)
    throw core::TypedError(core::MakeError("invalid_request", core::ErrorReason::retained_global_rule_invalid));
  return *found;
}

// Follow the condition lowerer's existing local structured-error convention.
// These diagnostics do not change the selection/refusal predicates.
class GroupError final : public std::invalid_argument {
public:
  GroupError(core::ErrorReason reason, std::string rule_id, std::string group_id)
      : std::invalid_argument(
            "Global interrupt rule " + rule_id +
            (reason == core::ErrorReason::global_interrupt_program_binding_missing
                 ? " requires an Applied Program to resolve execution group "
                 : " names an undeclared execution group ") + group_id),
        reason(reason), rule_id(std::move(rule_id)),
        group_id(std::move(group_id)) {}
  core::ErrorReason reason;
  std::string rule_id;
  std::string group_id;
};

std::vector<core::IoActivationMotionSubjectDTO>
group_subjects(const std::vector<std::string> &groups,
               const ProgramBindingContract &program,
               const ProgramBinding &binding, const RetainedBundle &bundle,
               const std::string &rule_id) {
  const auto &table = program.execution_table();
  std::set<std::uint32_t> nodes;
  for (const auto &id : groups) {
    if (id == "all") {
      for (std::size_t index = 0; index < table.nodes.size(); ++index)
        nodes.insert(static_cast<std::uint32_t>(index));
    } else {
      const auto selected = std::find_if(
          table.named_selections.begin(), table.named_selections.end(),
          [&](const auto &row) { return row.group_id == id; });
      if (selected == table.named_selections.end())
        throw GroupError(core::ErrorReason::global_interrupt_group_unbound, rule_id, id);
      nodes.insert(selected->node_indices.begin(),
                   selected->node_indices.end());
    }
  }
  std::set<core::IoActivationMotionSubjectDTO> subjects;
  for (const auto index : nodes) {
    if (index >= table.nodes.size())
      throw core::TypedError(core::MakeError("invalid_request", core::ErrorReason::global_interrupt_group_invalid));
    for (const auto &effect : table.nodes[index].target_effects) {
      if (!effect.effectful ||
          effect.capability_id.value() != "execution.trajectory.execute")
        continue;
      const auto &targets = binding.value().target_bindings;
      const auto target =
          std::find_if(targets.begin(), targets.end(), [&](const auto &row) {
            return row.target == effect.target;
          });
      if (target == targets.end())
        throw core::TypedError(core::MakeError("invalid_request", core::ErrorReason::global_interrupt_group_unbound));
      const auto capability =
          std::find_if(target->capability_bindings.begin(),
                       target->capability_bindings.end(), [&](const auto &row) {
                         return row.capability_id == effect.capability_id;
                       });
      // An optional unavailable capability has no resolved motion participant.
      if (capability == target->capability_bindings.end())
        continue;
      if (!capability->control_binding)
        throw std::invalid_argument("global_interrupt_group_not_motion");
      const auto &ref = *capability->control_binding;
      const auto &controls = bundle.value().cell_graph.control_bindings;
      const auto control =
          std::find_if(controls.begin(), controls.end(), [&](const auto &row) {
            return row.control_binding_id == ref.control_binding_id &&
                   row.control_binding_revision == ref.control_binding_revision;
          });
      if (control == controls.end() ||
          control->controllable_component_id !=
              target->target.component_id ||
          control->command_target_id != target->target.command_target_id)
        throw core::TypedError(core::MakeError("invalid_request", core::ErrorReason::global_interrupt_group_unbound));
      subjects.insert({control->controllable_component_id,
                       control->command_target_id, control->control_domain_id,
                       control->control_binding_id,
                       control->control_binding_revision});
    }
  }
  return {subjects.begin(), subjects.end()};
}
} // namespace

core::Result<RetainedIoPolicyProjection>
compile_retained_io_policies(const ProgramBindingContract *program,
                             const ProgramBinding *binding,
                             const RetainedBundle &retained_bundle) {
  using Reply = core::Result<RetainedIoPolicyProjection>;
  try {
    if ((program == nullptr) != (binding == nullptr))
      throw core::TypedError(core::MakeError("invalid_request", core::ErrorReason::global_interrupt_program_binding_missing));
    if (program) {
      const auto &bound = binding->value();
      if (bound.program_revision != program->value().program_revision ||
          bound.node_environment != program->value().node_environment ||
          bound.retained_bundle_id != retained_bundle.retained_bundle_id() ||
          bound.graph_revision !=
              retained_bundle.value().cell_graph.graph_revision)
        throw core::TypedError(core::MakeError("invalid_request", core::ErrorReason::program_capture_product_mismatch));
    }
    RetainedIoPolicyProjection projection;
    const auto *configuration =
        retained_bundle.normalized_root().find_object_member(
            "interrupt_policy_configuration");
    if (!configuration)
      return Reply::Ok(std::move(projection));
    const auto &rules = member(*configuration, "interrupt_rules");
    const auto signals =
        ResolveCompiledIoSignalCatalog(retained_bundle.value().cell_graph);
    if (!signals.ok())
      return Reply::Err(signals.error());
    const std::span<const core::ProgramBlackboardKeyDeclarationDTO>
        declarations =
            program
                ? std::span<const core::ProgramBlackboardKeyDeclarationDTO>(
                      program->blackboard_key_declarations())
                : std::span<const core::ProgramBlackboardKeyDeclarationDTO>{};
    std::map<std::string, core::IoConditionValueKind> referenced;
    for (const auto &rule : rules.as_array()) {
      auto condition = detail::compile_authored_deployment_io_condition(
          member(rule, "condition"), declarations, signals.value(),
          program == nullptr);
      if (!condition.ok()) {
        auto failure = condition.error();
        const auto *blackboard =
            core::DetailsOf<link::ErrorDetailsBlackboardT>(failure);
        if (program && failure.code == "interrupt_condition_key_refused" &&
            blackboard != nullptr) {
          const auto &name = blackboard->key;
          const bool system =
              name == "node_outcome" || name.starts_with("node_outcome.") ||
              name == "interrupt_state" || name.starts_with("interrupt_state.") ||
              name == "motion_group_state" ||
              name.starts_with("motion_group_state.");
          if (!system) {
            const auto rule_id = member(rule, "rule_id").as_string();
            link::ErrorDetailsInvalidRequestT details;
            details.rule_id = rule_id;
            details.key = name;
            auto error = core::MakeError(
                "invalid_request", core::ErrorReason::global_rule_key_undeclared,
                std::move(details));
            core::SetCause(error, std::move(failure));
            return Reply::Err(std::move(error));
          }
        }
        return Reply::Err(std::move(failure));
      }
      if (condition.value().condition)
        for (const auto &input : condition.value().condition->inputs())
          if (const auto *key = std::get_if<core::IoConditionBlackboardKeyDTO>(
                  &input.source)) {
            const auto [known, inserted] =
                referenced.emplace(key->name, input.value_kind);
            if (!inserted && known->second != input.value_kind)
              throw core::TypedError(core::MakeError("invalid_request", core::ErrorReason::global_interrupt_key_type_conflict));
          }
      core::IoActivationRuleScopeSelectionDTO selection =
          core::IoActivationAllMotionScopeDTO{};
      const auto &scope = member(rule, "scope");
      if (scope.is_string()) {
        if (scope.as_string() == "everything")
          selection = core::IoActivationEverythingScopeDTO{};
        else if (scope.as_string() != "all_motion")
          throw core::TypedError(core::MakeError("invalid_request", core::ErrorReason::global_interrupt_scope_invalid));
      } else {
        std::vector<std::string> groups;
        for (const auto &name : member(scope, "execution_groups").as_array())
          groups.push_back(name.as_string());
        const auto &rule_id = member(rule, "rule_id").as_string();
        if (!program || !binding) {
          if (!groups.empty())
            throw GroupError(core::ErrorReason::global_interrupt_program_binding_missing,
                             rule_id, groups.front());
          throw core::TypedError(core::MakeError("invalid_request", core::ErrorReason::global_interrupt_program_binding_missing));
        }
        selection = core::IoActivationExecutionGroupsScopeDTO{
            binding->program_binding_id(), groups,
            group_subjects(groups, *program, *binding, retained_bundle, rule_id)};
      }
      // Sealed by the retained codec: on_trip and
      // active_at_start are always present, after_stop exactly with stop.
      const bool stop = member(rule, "on_trip").as_string() == "stop";
      const auto *after_stop = rule.find_object_member("after_stop");
      std::optional<core::StopEscalationStageId> entry;
      if (const auto *value = rule.find_object_member("stop_entry_stage_id"))
        entry.emplace(value->as_string());
      projection.activation_policies.push_back(
          {core::InterruptPolicyId(member(rule, "rule_id").as_string()),
           std::move(condition.value().condition),
           std::move(condition.value().required_signal_sources),
           std::move(selection),
           static_cast<int>(member(rule, "priority").as_number()), entry,
           std::move(condition.value().waiting_for_program_keys),
           stop ? core::IoRuleOnTripDTO::kStop : core::IoRuleOnTripDTO::kNotify,
           after_stop && after_stop->as_string() == "fail_node"
               ? core::IoRuleAfterStopDTO::kFailNode
               : core::IoRuleAfterStopDTO::kHold,
           member(rule, "active_at_start").as_bool()});
    }
    for (const auto &[name, kind] : referenced)
      projection.referenced_deployment_blackboard_keys.push_back({name, kind});
    return Reply::Ok(std::move(projection));
  } catch (const GroupError &failure) {
    link::ErrorDetailsInvalidRequestT details;
    details.rule_id = failure.rule_id;
    details.group_id = failure.group_id;
    return Reply::Err(
        core::MakeError("invalid_request", failure.reason, std::move(details)));
  } catch (const std::exception &failure) {
    return Reply::Err(core::CauseOf<link::ErrorDetailsInvalidRequestT>(failure, "invalid_request", ""));
  }
}

core::Result<RetainedIoPolicyProjection>
compile_retained_io_policies(const ProgramBindingContract &program,
                             const ProgramBinding &binding,
                             const RetainedBundle &retained_bundle) {
  return compile_retained_io_policies(&program, &binding, retained_bundle);
}
} // namespace manyforge::deployment
