#pragma once

// A node attempt's inputs, resolved once at its entry from one snapshot of
// the run's values (model §2.3 "Entry"; spec 400 §7; E3), and the
// composites' ParameterResolver (S2.1's interface).
//
// Runner map: manyforge_behavior/orchestration_values.py
// `NodeAttemptInputResolver.snapshot` (value sources, expressions, the
// collision-rule keys, the derived active TCP key, the motion ceilings) and
// nodes/control_flow.py `NodeAttemptParameters`, `_AttemptInputs`.
//
// OD-493: the parameters are typed (link::params). At load each node's
// literals over the build's catalog defaults are read once from its L2 table
// (CaptureAttemptInputs: FromTable) and each value source's destination is
// compiled once (CompilePath). Per attempt the captured parameters are copied
// and every sourced path is Set from the snapshot; only sourced values are
// checked against the catalog (CatalogParameterRules::CheckParameter).
// Every failure names the input: `node_input_unavailable` (missing or
// invalid, with its path, source kind and reference),
// `expression_evaluation_failed`, or `motion_value_above_program_limit` (a
// sourced speed scale above its Program parameter: refused, never clamped).
// Called on the event loop; memory only.

#include "manyforge_program_engine/catalog_rules.hpp"
#include "manyforge_program_engine/tree.hpp"
#include "manyforge_program_engine/value_store.hpp"

#include <manyforge_deployment/program_value_path.hpp>
#include <manyforge_link_schema/l2_generated.h>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

/// A value source's kind (l2.fbs ValueSource).
enum class SourceKind : std::uint8_t { kProgramParameter, kBlackboardKey, kBlackboardField, kExpression };
/// Its name as the failure details print it (`program_parameter`, ...).
[[nodiscard]] std::string_view SourceKindName(SourceKind kind) noexcept;

/// One authored `value_sources` entry (Program v5), its destination compiled
/// at capture.
struct SourcedParameter {
  /// The authored value path (`a.b[0]`): failure paths and origins.
  std::string path;
  /// The destination, compiled once (params::CompilePath).
  params::ParameterPath target;
  /// The parameter the path starts at (its index in the kind).
  std::size_t parameter{0U};
  SourceKind kind{SourceKind::kProgramParameter};
  /// The parameter id, key, or the expression text.
  std::string reference;
  /// `blackboard_field`'s field.
  std::string field;
  /// The source's declared Program value type (its Program parameter, key
  /// or field type); it picks a Program value's arm at Set. An expression's
  /// comes from its checked result kind at the attempt.
  std::optional<link::ProgramValueType> value_type;
};

/// What one node attempt resolves (from the captured node).
struct AttemptInputRequest {
  link::NodeParameters kind{link::NodeParameters::NONE};
  std::string node_instance_id;
  /// The catalog defaults, then the authored literals (FromTable at load).
  params::Parameters parameters;
  /// In authored order: they are applied in this order, as the runner does
  /// (`value_sources.items()`), so an overlapping later source replaces what
  /// an earlier one wrote.
  std::vector<SourcedParameter> value_sources;
  /// The active TCP key fixed by the bound target role.
  std::optional<std::string> derived_active_tcp_key;

  [[nodiscard]] std::string_view node_id() const noexcept { return params::NodeIdOf(kind); }
};

/// The implicit reader shared by the applied graph and the attempt snapshot.
[[nodiscard]] std::optional<std::string> DerivedActiveTcpKey(const params::Parameters &parameters);

/// One attempt's inputs (`NodeAttemptInputSnapshot`).
struct AttemptInputs {
  params::Parameters parameters;
  /// The keys the node reads, by its key parameter's id; the derived active
  /// TCP under its key and `active_tcp`.
  KeyValues blackboard;
  /// Where each sourced path's value came from (source kind, reference).
  std::map<std::string, std::pair<std::string, std::optional<std::string>>> origins;
};

/// The node's attempt request from its verified L2 node and Program: the
/// parameters (params::FromTable), the value sources (each path compiled;
/// a path that names no parameter member is refused
/// `program_capture_resolution_failed`, which Program validation already
/// excludes) and the derived Active TCP key
/// (executable_node_resolver.py `_derived_active_tcp_key`).
[[nodiscard]] std::variant<AttemptInputRequest, TypedError> CaptureAttemptInputs(
    const link::ProgramNode &node, const link::ProgramDocument &program);

/// `overlay` (OD-631): values that replace the store's for those keys (a
/// blend gap's writes computed at the arm, before they are written).
[[nodiscard]] std::variant<AttemptInputs, NodeFailure> ResolveAttemptInputs(
    const ValueStore &store, const CatalogParameterRules &rules, const AttemptInputRequest &request,
    const KeyValues *overlay = nullptr);

/// The index of the kind's parameter `id` (params::ParametersOf), or nullopt.
[[nodiscard]] std::optional<std::size_t> ParameterIndex(link::NodeParameters kind, std::string_view id);
/// A parsed value path compiled to the kind's members, or nullopt when it
/// names no parameter member.
[[nodiscard]] std::optional<params::ParameterPath> CompileValuePath(link::NodeParameters kind,
                                                                    const deployment::ValuePath &segments);

/// Why a value could not be set at a parameter path, with the runner's
/// message where the value has the wrong shape (B2: the parameter's schema
/// names its first issue).
struct SetProblem {
  params::ValueProblem code;
  std::optional<CatalogParameterRules::Problem> schema;
};
/// params::Set of `value` at `path` (parsed: `segments`; parameter
/// `parameter`); on a problem `parameters` is unchanged.
[[nodiscard]] std::optional<SetProblem> SetParameterValue(const CatalogParameterRules &rules,
                                                          params::Parameters &parameters,
                                                          const params::ParameterPath &path, std::size_t parameter,
                                                          const deployment::ValuePath &segments,
                                                          const CanonicalValue &value,
                                                          std::optional<link::ProgramValueType> value_type = std::nullopt);
/// A value problem's text ("has the wrong type", ...).
[[nodiscard]] std::string_view ValueProblemText(params::ValueProblem problem) noexcept;

/// The composites' parameters (Parallel `success_policy`, Repeat
/// `num_cycles`, Retry `num_attempts`), resolved at each of their attempts
/// with the same resolution as any node.
class StoreParameterResolver final : public ParameterResolver {
 public:
  /// `composites`: each composite whose parameter is resolved per attempt,
  /// by node instance id.
  StoreParameterResolver(const ValueStore &store, const CatalogParameterRules &rules,
                         std::map<std::string, AttemptInputRequest> composites);

  [[nodiscard]] std::variant<ResolvedParameter, NodeFailure> Resolve(
      const NodeSpec &node, std::string_view parameter) override;

 private:
  const ValueStore &store_;
  const CatalogParameterRules &rules_;
  std::map<std::string, AttemptInputRequest> composites_;
};

}  // namespace manyforge::program_engine
