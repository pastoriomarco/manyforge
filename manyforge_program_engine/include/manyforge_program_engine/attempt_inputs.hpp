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
// The catalog half (each parameter's schema, required and default values,
// key-typed values, Set TCP's `tcp_entry`) is the node catalog's: S2.3
// supplies it through NodeParameterRules from catalog v4. Everything else is
// here. Every failure names the input: `node_input_unavailable` (missing or
// invalid, with its path, source kind and reference),
// `expression_evaluation_failed`, or `motion_value_above_program_limit`
// (a sourced speed scale above its Program parameter: refused, never
// clamped). Called on the event loop; memory only.

#include "manyforge_program_engine/tree.hpp"
#include "manyforge_program_engine/value_store.hpp"

#include <manyforge_deployment/program_value_path.hpp>

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

/// One authored `value_sources` entry (Program v5): kind
/// `program_parameter`, `blackboard_key` or `blackboard_field` with its
/// `reference` (and `field`), or `expression` with its text.
struct ValueSourceSpec {
  std::string kind;
  std::optional<std::string> reference;
  std::optional<std::string> field;
  std::optional<std::string> expression;
};

/// One catalog parameter of a node kind.
struct CatalogParameter {
  std::string id;
  bool required{false};
  std::optional<CanonicalValue> default_value;
};

/// S2.3: the catalog's parameters of each node kind and their checks.
class NodeParameterRules {
 public:
  struct Problem {
    /// The parameter value path the problem is at.
    std::string path;
    std::string message;
    /// Extra details (a frame reference's own details).
    CanonicalValue::Object details;
  };
  virtual ~NodeParameterRules() = default;
  /// Null for a node kind the catalog does not know.
  [[nodiscard]] virtual const std::vector<CatalogParameter> *Parameters(
      std::string_view node_id) const = 0;
  /// The schema of each resolved parameter, the key-typed values against
  /// their named key, Set TCP's `tcp_entry` (orchestration_values.py, the
  /// end of `snapshot`); the first problem, or nullopt.
  [[nodiscard]] virtual std::optional<Problem> Check(
      std::string_view node_id, const CanonicalValue::Object &resolved,
      const ValueStore &store) const = 0;
};

/// What one node attempt resolves (from the captured node).
struct AttemptInputRequest {
  std::string node_id;
  std::string node_instance_id;
  /// The authored parameters.
  CanonicalValue::Object parameters;
  /// By value path, in authored order: they are applied in this order, as
  /// the runner does (`value_sources.items()`), so an overlapping later
  /// source replaces what an earlier one wrote.
  std::vector<std::pair<std::string, ValueSourceSpec>> value_sources;
  /// Parameters that name a key the node reads (`blackboard_read_parameters`).
  std::vector<std::string> blackboard_read_parameters;
  /// The active TCP key fixed by the bound target role.
  std::optional<std::string> derived_active_tcp_key;
};

/// One attempt's inputs (`NodeAttemptInputSnapshot`).
struct AttemptInputs {
  CanonicalValue::Object parameters;
  /// The keys the node reads, by parameter id; the derived active TCP under
  /// its key and `active_tcp`.
  KeyValues blackboard;
  /// Where each parameter path's value came from.
  std::map<std::string, std::pair<std::string, std::optional<std::string>>> origins;
};

/// replace_at_path: the value at `segments[at:]` of `value` replaced; a
/// final name may add an absent entry to an object. Nullopt when the path
/// names no value.
[[nodiscard]] std::optional<CanonicalValue> Replaced(const CanonicalValue &value,
                                                     const deployment::ValuePath &segments,
                                                     std::size_t at, const CanonicalValue &replacement);

[[nodiscard]] std::variant<AttemptInputs, NodeFailure> ResolveAttemptInputs(
    const ValueStore &store, const NodeParameterRules &rules,
    const AttemptInputRequest &request);

/// The composites' parameters (Parallel `success_policy`, Repeat
/// `num_cycles`, Retry `num_attempts`), resolved at each of their attempts
/// with the same resolution as any node.
class StoreParameterResolver final : public ParameterResolver {
 public:
  /// `composites`: each composite whose parameter is resolved per attempt,
  /// by node instance id.
  StoreParameterResolver(const ValueStore &store, const NodeParameterRules &rules,
                         std::map<std::string, AttemptInputRequest> composites);

  [[nodiscard]] std::variant<ResolvedParameter, NodeFailure> Resolve(
      const NodeSpec &node, std::string_view parameter) override;

 private:
  const ValueStore &store_;
  const NodeParameterRules &rules_;
  std::map<std::string, AttemptInputRequest> composites_;
};

}  // namespace manyforge::program_engine
