#include "manyforge_deployment/program_binding_outcome.hpp"

#include <algorithm>
#include <set>
#include <tuple>
#include <utility>

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/canonical_value.hpp>
#include <string>

namespace manyforge::deployment {
namespace {

using Array = CanonicalValue::Array;
using Object = CanonicalValue::Object;

constexpr std::string_view kOutcomeApiVersion =
    "manyforge.program-binding-outcome.v2";
constexpr std::string_view kOutcomeIdentityDomain =
    "manyforge.program-binding-outcome";

/// The outcome document's typed problem at `path` (relative to the
/// outcome; the caller nests it with ProblemError::Within).
[[noreturn]] void Fail(std::string path, const core::ProblemKind kind) {
  throw core::ProblemError(std::move(path), kind);
}

[[nodiscard]] std::string Member(const std::string_view prefix,
                                 const std::string_view name) {
  return prefix.empty() ? std::string(name)
                        : std::string(prefix) + "." + std::string(name);
}

constexpr ProgramBindingUnresolvedReason kReasons[] = {
    ProgramBindingUnresolvedReason::kComponentMissing,
    ProgramBindingUnresolvedReason::kComponentIncompatible,
    ProgramBindingUnresolvedReason::kTargetMissing,
    ProgramBindingUnresolvedReason::kTargetIncompatible,
    ProgramBindingUnresolvedReason::kCapabilityUnavailable,
};

template <typename Value>
[[nodiscard]] bool SortedUnique(const std::vector<Value> &values) {
  return std::adjacent_find(values.begin(), values.end(),
                            [](const auto &lhs, const auto &rhs) {
                              return !(lhs < rhs);
                            }) == values.end();
}

[[nodiscard]] auto RowKey(const ProgramBindingUnresolvedTargetDTO &row) {
  return row.target;
}
[[nodiscard]] CanonicalValue
OutcomeValue(const ProgramNonExecutableOutcomeDTO &value) {
  Array rows;
  for (const auto &row : value.unresolved_targets)
    rows.emplace_back(Object{
        {"target",
         CanonicalValue(Object{
             {"component_id", CanonicalValue(row.target.component_id.value())},
             {"command_target_id",
              CanonicalValue(row.target.command_target_id.value())}})},
        {"detail", CanonicalValue(row.detail)},
        {"reason", CanonicalValue(std::string(to_string(row.reason)))}});
  Array nodes;
  for (const auto &node : value.affected_nodes)
    nodes.emplace_back(node.value());
  Array groups;
  for (const auto &group : value.affected_execution_groups)
    groups.emplace_back(group);
  return CanonicalValue(Object{
      {"affected_execution_groups", CanonicalValue(std::move(groups))},
      {"affected_nodes", CanonicalValue(std::move(nodes))},
      {"api_version", CanonicalValue(std::string(kOutcomeApiVersion))},
      {"graph_revision", CanonicalValue(value.graph_revision.value())},
      {"program_revision", CanonicalValue(value.program_revision.value())},
      {"retained_bundle_id", CanonicalValue(value.retained_bundle_id.value())},
      {"unresolved_targets", CanonicalValue(std::move(rows))}});
}

[[nodiscard]] const CanonicalValue &Required(const CanonicalValue &object,
                                             std::string_view name,
                                             const std::string_view prefix = {}) {
  const auto *member =
      object.is_object() ? object.find_object_member(name) : nullptr;
  if (member == nullptr) Fail(Member(prefix, name), core::ProblemKind::missing);
  return *member;
}

[[nodiscard]] std::string Text(const CanonicalValue &object, std::string_view name,
                               const std::string_view prefix = {}) {
  const auto &value = Required(object, name, prefix);
  if (!value.is_string()) Fail(Member(prefix, name), core::ProblemKind::wrong_type);
  return value.as_string();
}

[[nodiscard]] const CanonicalValue::Array &ArrayMember(const CanonicalValue &object,
                                                       std::string_view name) {
  const auto &value = Required(object, name);
  if (!value.is_array()) Fail(std::string(name), core::ProblemKind::wrong_type);
  return value.as_array();
}

[[nodiscard]] ProgramBindingUnresolvedReason DecodeReason(const std::string &text,
                                                          const std::string_view path) {
  for (const auto reason : kReasons) {
    if (to_string(reason) == text) return reason;
  }
  Fail(std::string(path), core::ProblemKind::invalid_value);
}

}  // namespace

std::string_view to_string(const ProgramBindingUnresolvedReason reason) noexcept {
  switch (reason) {
    case ProgramBindingUnresolvedReason::kComponentMissing:
      return "component_missing";
    case ProgramBindingUnresolvedReason::kComponentIncompatible:
      return "component_incompatible";
    case ProgramBindingUnresolvedReason::kTargetMissing:
      return "target_missing";
    case ProgramBindingUnresolvedReason::kTargetIncompatible:
      return "target_incompatible";
    case ProgramBindingUnresolvedReason::kCapabilityUnavailable:
      return "capability_unavailable";
  }
  return "";
}

bool ProgramBindingUnresolvedTargetDTO::valid() const noexcept {
  return !target.component_id.empty() && !target.command_target_id.empty() &&
         !to_string(reason).empty() &&
         detail.size() <= kMaximumProgramBindingUnresolvedDetailBytes &&
         detail.find('\0') == std::string::npos;
}

bool ProgramNonExecutableOutcomeDTO::valid() const noexcept {
  return !program_revision.empty() &&
         !retained_bundle_id.empty() && !graph_revision.empty() &&
         !unresolved_targets.empty() &&
         unresolved_targets.size() <= kMaximumProgramBindingUnresolvedRows &&
         std::all_of(unresolved_targets.begin(), unresolved_targets.end(),
                     [](const auto &row) { return row.valid(); }) &&
         std::adjacent_find(unresolved_targets.begin(),
                            unresolved_targets.end(),
                            [](const auto &lhs, const auto &rhs) {
                              return !(RowKey(lhs) < RowKey(rhs));
                            }) == unresolved_targets.end() &&
         affected_nodes.size() <= kMaximumProgramBindingAffectedNodes &&
         SortedUnique(affected_nodes) &&
         affected_execution_groups.size() <=
             kMaximumProgramBindingAffectedGroups &&
         SortedUnique(affected_execution_groups) &&
         std::none_of(
             affected_execution_groups.begin(), affected_execution_groups.end(),
             [](const auto &group) { return group.empty() || group == "all"; });
}

std::string EncodeProgramNonExecutableOutcome(const ProgramNonExecutableOutcomeDTO &value) {
  if (!value.valid()) Fail("", core::ProblemKind::invalid_value);
  return canonical_json(OutcomeValue(value));
}

ProgramNonExecutableOutcomeDTO
DecodeProgramNonExecutableOutcome(const std::string_view encoded) {
  try {
    const auto root = content_identity::parse_canonical_json(encoded);
    if (!root.is_object() || root.as_object().size() != 7U)
      Fail("", core::ProblemKind::unknown_member);
    if (Text(root, "api_version") != kOutcomeApiVersion)
      Fail("api_version", core::ProblemKind::version_unsupported);
    ProgramNonExecutableOutcomeDTO value{
        core::ProgramRevision(Text(root, "program_revision")),
        core::RetainedBundleId(Text(root, "retained_bundle_id")),
        core::GraphRevision(Text(root, "graph_revision")),
        {},
        {},
        {}};
    const auto &rows = ArrayMember(root, "unresolved_targets");
    for (std::size_t index = 0; index < rows.size(); ++index) {
      const auto &row = rows[index];
      const auto at = "unresolved_targets[" + std::to_string(index) + "]";
      if (!row.is_object() || row.as_object().size() != 3U)
        Fail(at, core::ProblemKind::unknown_member);
      const auto &target = Required(row, "target", at);
      const auto target_at = at + ".target";
      if (!target.is_object() || target.as_object().size() != 2U)
        Fail(target_at, core::ProblemKind::unknown_member);
      value.unresolved_targets.push_back(
          {{core::ControllableComponentId(Text(target, "component_id", target_at)),
            core::CommandTargetId(Text(target, "command_target_id", target_at))},
           DecodeReason(Text(row, "reason", at), at + ".reason"),
           Text(row, "detail", at)});
    }
    const auto &nodes = ArrayMember(root, "affected_nodes");
    for (std::size_t index = 0; index < nodes.size(); ++index) {
      if (!nodes[index].is_string())
        Fail("affected_nodes[" + std::to_string(index) + "]",
             core::ProblemKind::wrong_type);
      value.affected_nodes.emplace_back(nodes[index].as_string());
    }
    const auto &groups = ArrayMember(root, "affected_execution_groups");
    for (std::size_t index = 0; index < groups.size(); ++index) {
      if (!groups[index].is_string())
        Fail("affected_execution_groups[" + std::to_string(index) + "]",
             core::ProblemKind::wrong_type);
      value.affected_execution_groups.push_back(groups[index].as_string());
    }
    if (!value.valid()) Fail("", core::ProblemKind::invalid_value);
    if (canonical_json(OutcomeValue(value)) != encoded)
      Fail("", core::ProblemKind::not_canonical);
    return value;
  } catch (const CanonicalValueError &error) {
    // The canonical-JSON parser's refusal: parser text (C19).
    throw core::ProblemError("", core::ProblemKind::syntax, error.what());
  }
}

core::ContentDigest DigestProgramNonExecutableOutcome(
    const ProgramNonExecutableOutcomeDTO &value) {
  if (!value.valid()) Fail("", core::ProblemKind::invalid_value);
  return core::ContentDigest(content_identity::framed_sha256(
      kOutcomeIdentityDomain, kOutcomeApiVersion, OutcomeValue(value)));
}

ProgramBindingAffectedScope program_binding_affected_scope(
    const core::ProgramExecutionTableDTO &execution_table,
    const std::vector<core::ProgramTargetReferenceDTO> &targets) {
  const std::set<core::ProgramTargetReferenceDTO> wanted(targets.begin(), targets.end());
  std::set<std::uint32_t> indices;
  std::set<core::ProgramNodeInstanceId> nodes;
  for (std::uint32_t index = 0U; index < execution_table.nodes.size(); ++index) {
    const auto &node = execution_table.nodes[index];
    if (std::any_of(node.target_effects.begin(), node.target_effects.end(),
                    [&](const auto &effect) { return wanted.contains(effect.target); })) {
      indices.insert(index);
      nodes.insert(node.instance_id);
    }
  }
  std::set<std::string> groups;
  for (const auto &selection : execution_table.named_selections) {
    if (std::any_of(selection.node_indices.begin(), selection.node_indices.end(),
                    [&](const auto index) { return indices.contains(index); })) {
      groups.insert(selection.group_id);
    }
  }
  return {{nodes.begin(), nodes.end()}, {groups.begin(), groups.end()}};
}

}  // namespace manyforge::deployment
