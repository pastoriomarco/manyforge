#pragma once

// OD-470 (bj) 130: the tests' commands, written as today's JSON members,
// into the typed members the P1 port gives the cycle owner and the run owner
// (operator_command.hpp). A member the test leaves out is absent as the
// engine's own commands leave it (an empty text, an unset optional, false),
// so each test keeps its meaning; the wire's decoding itself is the port's
// (test_program_command_port.cpp, test_real_producer_conformance.cpp).

#include "manyforge_program_engine/operator_command.hpp"
#include "manyforge_program_engine/run_event.hpp"

#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine::test {

namespace typed_command_detail {

using Object = CanonicalValue::Object;

[[nodiscard]] inline const CanonicalValue *Get(const Object &members, const std::string_view name) {
  for (const auto &[member, value] : members)
    if (member == name)
      return &value;
  return nullptr;
}
[[nodiscard]] inline std::string Text(const Object &members, const std::string_view name) {
  const CanonicalValue *value = Get(members, name);
  return value != nullptr && value->is_string() ? value->as_string() : std::string();
}
[[nodiscard]] inline std::optional<std::string> MaybeText(const Object &members, const std::string_view name) {
  const CanonicalValue *value = Get(members, name);
  return value != nullptr && value->is_string() ? std::optional<std::string>(value->as_string()) : std::nullopt;
}
[[nodiscard]] inline std::optional<std::uint64_t> MaybeCount(const Object &members, const std::string_view name) {
  const CanonicalValue *value = Get(members, name);
  if (value == nullptr || !value->is_number() || value->as_number() < 0.0 ||
      std::floor(value->as_number()) != value->as_number())
    return std::nullopt;
  return static_cast<std::uint64_t>(value->as_number());
}
[[nodiscard]] inline bool Flag(const Object &members, const std::string_view name) {
  const CanonicalValue *value = Get(members, name);
  return value != nullptr && value->is_bool() && value->as_bool();
}
[[nodiscard]] inline std::optional<CanonicalValue> MaybeValue(const Object &members, const std::string_view name) {
  const CanonicalValue *value = Get(members, name);
  return value != nullptr && !value->is_null() ? std::optional<CanonicalValue>(*value) : std::nullopt;
}
/// A manual result's `output` (bare JSON) as its typed Program value: a bool,
/// an integral number (int64) or another (float64), a text or a text list.
[[nodiscard]] inline std::optional<link::params::ProgramValue> MaybeProgramValue(const Object &members,
                                                                               const std::string_view name) {
  namespace params = link::params;
  const CanonicalValue *value = Get(members, name);
  if (value == nullptr || value->is_null())
    return std::nullopt;
  if (value->is_bool())
    return params::ProgramValue{params::BoolValue{value->as_bool()}};
  if (value->is_number()) {
    const double number = value->as_number();
    if (std::trunc(number) == number)
      return params::ProgramValue{params::Int64Value{static_cast<std::int64_t>(number)}};
    return params::ProgramValue{params::Float64Value{number}};
  }
  if (value->is_string())
    return params::ProgramValue{params::TextValue{value->as_string()}};
  if (value->is_array()) {
    params::TextListValue list;
    for (const auto &item : value->as_array())
      list.value.push_back(item.as_string());
    return params::ProgramValue{std::move(list)};
  }
  throw std::invalid_argument("a test manual result output is a scalar or a text list");
}
[[nodiscard]] inline std::vector<std::string> Texts(const CanonicalValue *value) {
  std::vector<std::string> out;
  if (value != nullptr && value->is_array())
    for (const auto &item : value->as_array())
      if (item.is_string())
        out.push_back(item.as_string());
  return out;
}
}  // namespace typed_command_detail

/// A run's motion groups (RunOwnerSetup::groups).
using TestGroups = std::map<std::string, std::vector<std::string>, std::less<>>;

/// A selection command's members: `group_ids` [..], or the run owner's own
/// one `group_id` (`all` names every group when the run has no `all` group).
[[nodiscard]] inline SelectionReleaseRequest TypedSelection(const CanonicalValue::Object &members,
                                                            const TestGroups *groups = nullptr) {
  namespace d = typed_command_detail;
  SelectionReleaseRequest out;
  out.request_key = d::Text(members, "request_key");
  out.source_label = d::Text(members, "source_label");
  out.reason = d::MaybeText(members, "reason");
  if (const CanonicalValue *ids = d::Get(members, "group_ids"); ids != nullptr && ids->is_array()) {
    out.group_ids = d::Texts(ids);
  } else if (const std::string one = d::Text(members, "group_id"); !one.empty()) {
    if (one == "all" && groups != nullptr && !groups->contains("all"))
      for (const auto &[group, nodes] : *groups) {
        static_cast<void>(nodes);
        out.group_ids.push_back(group);
      }
    else
      out.group_ids.push_back(one);
  }
  out.expected_hold_revision = d::MaybeCount(members, "expected_hold_revision");
  return out;
}

/// The run owner's command `kind` (RunCommand::kind) with these members.
[[nodiscard]] inline RunRequest TypedRunRequest(const std::string_view kind, const CanonicalValue::Object &members,
                                                const TestGroups *groups = nullptr) {
  namespace d = typed_command_detail;
  const std::string key = d::Text(members, "request_key");
  const std::string label = d::Text(members, "source_label");
  const auto revision = d::MaybeCount(members, "expected_run_revision");
  if (kind == "resume_halt")
    return ResumeHaltRequest{key, label, revision, d::MaybeText(members, "reason")};
  if (kind == "apply_recovery_action")
    return RecoveryActionRequest{key,
                                 label,
                                 d::Text(members, "offer_id"),
                                 d::MaybeCount(members, "offer_revision"),
                                 d::Text(members, "action_id"),
                                 d::MaybeText(members, "reason")};
  if (kind == "manual_result" || kind == "stage_manual_result")
    return ManualResultRequest{key,
                               label,
                               revision,
                               d::Text(members, "node_instance_id"),
                               d::MaybeCount(members, "node_attempt_id").value_or(0U),
                               d::Text(members, "outcome") == "failed" ? ManualOutcome::kFailed
                                                                       : ManualOutcome::kSucceeded,
                               d::MaybeProgramValue(members, "output")};
  if (kind == "write_runtime_blackboard")
    return BlackboardWriteRequest{key, label, revision, d::Text(members, "key"),
                                  d::MaybeValue(members, "value").value_or(CanonicalValue())};
  if (kind == "reset_runtime_blackboard")
    return ValueResetRequest{key, label, d::Text(members, "key")};
  return TypedSelection(members, groups);  // resume_motion, start_motion (and any other kind)
}

/// The cycle owner's command `kind` (OperatorCommand::kind) with these
/// members (a scoped command's body).
[[nodiscard]] inline OperatorRequest TypedRequest(const std::string_view kind, const CanonicalValue::Object &members) {
  namespace d = typed_command_detail;
  const std::string key = d::Text(members, "request_key");
  const std::string label = d::Text(members, "source_label");
  if (kind == "start_run")
    return StartRunRequest{key,
                           label,
                           d::Text(members, "scenario_id"),
                           d::Text(members, "source_document_digest"),
                           d::Text(members, "expected_applied_record_digest"),
                           d::Text(members, "draft_program_revision")};
  if (kind == "reset_cycle")
    return ResetCycleRequest{key,
                             label,
                             d::Flag(members, "reload_initial_scene"),
                             d::Flag(members, "reset_robot_position"),
                             d::Flag(members, "reset_stored_values"),
                             d::MaybeCount(members, "program_run_id"),
                             d::MaybeCount(members, "expected_cycle_generation"),
                             d::MaybeCount(members, "expected_claim_generation"),
                             d::MaybeText(members, "terminal_reference"),
                             d::MaybeText(members, "settlement_evidence_digest")};
  if (kind == "prepare_applied_scene")
    return ScenePreparationRequest{d::MaybeText(members, "request_key"),
                                   label,
                                   d::Flag(members, "clear_empty_scene"),
                                   d::MaybeText(members, "expected_applied_record_digest"),
                                   d::MaybeCount(members, "expected_admission_generation"),
                                   d::MaybeCount(members, "expected_publication_generation")};
  if (kind == "set_persistent_value" || kind == "reset_persistent_value" || kind == "clear_persistent_values")
    return PersistentEditRequest{key,
                                 label,
                                 d::Text(members, "project_path"),
                                 d::Text(members, "key"),
                                 d::Text(members, "expected_program_revision"),
                                 d::MaybeCount(members, "program_run_id"),
                                 d::MaybeCount(members, "expected_run_revision"),
                                 kind == "set_persistent_value" && d::Get(members, "value") != nullptr
                                     ? std::optional<CanonicalValue>(*d::Get(members, "value"))
                                     : std::nullopt};
  if (kind == "preview_node_correction") {
    NodePreviewRequest preview{key,
                               d::MaybeCount(members, "program_run_id").value_or(0U),
                               d::Text(members, "program_revision"),
                               d::Text(members, "program_binding_id"),
                               d::Text(members, "node_instance_id"),
                               d::MaybeCount(members, "node_attempt_id").value_or(0U),
                               {}};
    if (const CanonicalValue *inputs = d::Get(members, "proposed_inputs"); inputs != nullptr && inputs->is_array())
      for (const auto &input : inputs->as_array())
        if (input.is_object()) {
          const CanonicalValue *value = input.find_object_member("value");
          preview.proposed.push_back(ProposedInput{d::Text(input.as_object(), "path"),
                                                   value != nullptr ? *value : CanonicalValue()});
        }
    return preview;
  }
  if (kind == "node_availability") {
    const CanonicalValue *applied = d::Get(members, "applied");
    const CanonicalValue::Object none;
    const CanonicalValue::Object &identities = applied != nullptr && applied->is_object() ? applied->as_object() : none;
    const CanonicalValue *source = d::Get(identities, "source");
    return NodeAvailabilityRequest{d::Text(identities, "graph_revision"),
                                   d::Text(identities, "node_environment_digest"),
                                   d::Text(identities, "program_binding_id"),
                                   d::Text(identities, "program_revision"),
                                   d::Text(identities, "retained_bundle_id"),
                                   d::Text(identities, "scenario_id"),
                                   source != nullptr && source->is_object()
                                       ? d::Text(source->as_object(), "record_digest")
                                       : std::string()};
  }
  if (kind == "candidate_value_capacity") {
    CandidateCapacityRequest capacity;
    if (const CanonicalValue *setting = d::Get(members, "value_capacity"); setting != nullptr && setting->is_object()) {
      capacity.text_bytes = d::MaybeCount(setting->as_object(), "text_bytes");
      capacity.list_items = d::MaybeCount(setting->as_object(), "list_items");
    }
    capacity.persistent_keys = d::Texts(d::Get(members, "persistent_keys"));
    return capacity;
  }
  if (kind == "reconcile_persistent_values")
    return std::monostate{};
  if (kind == "resume_motion" || kind == "start_motion" || kind == "resume_halt" || kind == "apply_recovery_action" ||
      kind == "stage_manual_result" || kind == "write_runtime_blackboard")
    return std::visit(
        [](auto &&request) -> OperatorRequest {
          using T = std::decay_t<decltype(request)>;
          if constexpr (std::is_same_v<T, ValueResetRequest>)
            return std::monostate{};  // no P1 command
          else
            return OperatorRequest(std::forward<decltype(request)>(request));
        },
        TypedRunRequest(kind, members));
  return std::monostate{};  // an unknown command: the cycle owner refuses it
}

/// A start_run command's members (RunStarter::Describe's request).
[[nodiscard]] inline StartRunRequest TypedStart(const CanonicalValue::Object &members) {
  return std::get<StartRunRequest>(TypedRequest("start_run", members));
}

/// A stored-value edit's members (StoredValueCommand's request; `value`
/// kept whenever the test gives one).
[[nodiscard]] inline PersistentEditRequest TypedEdit(const CanonicalValue::Object &members) {
  return std::get<PersistentEditRequest>(TypedRequest("set_persistent_value", members));
}

/// An operator command as the P1 port posts it.
[[nodiscard]] inline OperatorCommand TypedCommand(const std::uint64_t reply, const std::string &kind,
                                                  const CanonicalValue::Object &members,
                                                  std::optional<std::string> key = std::nullopt,
                                                  std::optional<RunId> program_run_id = std::nullopt) {
  OperatorCommand command;
  command.reply_id = reply;
  for (const link::P1Command value : link::EnumValuesP1Command())
    if (kind == link::EnumNameP1Command(value))
      command.kind = value;
  command.request_key = std::move(key);
  command.program_run_id = program_run_id;
  command.request = TypedRequest(kind, members);
  return command;
}

}  // namespace manyforge::program_engine::test
