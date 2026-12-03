#pragma once

// The node catalog's parameter rules (S2.3; S2.2's NodeParameterRules): each
// node kind's parameters with their required flags and defaults, and the
// check of each resolved parameter against its catalog schema.
//
// Runner map: manyforge_behavior/catalog_schema.py `validate_value` (types
// string, float, int, bool, enum, array, object, key_value; `constraints`,
// `length`, `min_items`, `max_items`, `properties`, `required`,
// `additional_properties`, `required_when`, `allowed_when`, `exactly_one`,
// `mutually_exclusive`, `nullable`, `schema_ref`) and the key-typed values
// of orchestration_values.py's snapshot (`value_type_from_key`).
//
// The catalog is read from its JSON form (the YAML file's content as a
// canonical value), format `manyforge.node_catalog.v4` only (spec 440 §4.6):
// `execution.awaits_result`, `execution.timing {accepted, default}` and
// `execution.later_motions_depend`; `runners.program_engine`.
//
// Not checked here, as in the runner's attempt resolver they are checked
// elsewhere: the interrupt condition's structure (the `*_interrupt_condition`
// types; the Kernel lowers it from the captured node, contract §3.1) and the
// identifier grammar of the reference semantic types (Program validation).
// TODO(S2.7): port catalog_schema's `_REFERENCE_SEMANTIC_FIELDS` identifier
// check if the captured Program can carry a sourced reference.
//
// Immutable after construction; used on the event loop; no lock.

#include "manyforge_program_engine/attempt_inputs.hpp"
#include "manyforge_program_engine/types.hpp"

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

/// The one node catalog format the engine reads.
inline constexpr std::string_view kNodeCatalogApiVersion = "manyforge.node_catalog.v4";

/// One node kind's execution fields (catalog v4 `execution`).
struct NodeKindExecution {
  /// Whether the leaf may remain running, waiting for its result.
  bool awaits_result{true};
  bool cancellable{false};
  std::string owner_api;
  /// `timing.accepted` / `timing.default`; empty for a kind that accepts none.
  std::vector<std::string> accepted_timings;
  std::optional<std::string> default_timing;
  /// `tool_or_scene`, `end_position`, or empty (model §2.4).
  std::string later_motions_depend;
};

/// OD-455: whether a node kind is instant, so that History counts its
/// successful attempts (and, Q1 B, its failed ones) instead of giving each
/// attempt a row. Instant: the attempt is engine-local and never waits on
/// anything outside the engine's own Program state, i.e. its catalog
/// `execution.owner_api` is `orchestration.clock`, or
/// `orchestration.blackboard` with `execution.awaits_result: false`.
[[nodiscard]] bool CountedInHistory(std::string_view owner_api, bool awaits_result) noexcept;

class CatalogParameterRules final : public NodeParameterRules {
 public:
  /// Reads `entries[*].parameters` and `schema_types`. A catalog the engine
  /// cannot read is refused with `program_capture_resolution_failed`.
  [[nodiscard]] static std::variant<std::shared_ptr<const CatalogParameterRules>,
                                    TypedError>
  FromCatalog(const CanonicalValue &catalog);

  [[nodiscard]] const std::vector<CatalogParameter> *Parameters(
      std::string_view node_id) const override;
  [[nodiscard]] std::optional<Problem> Check(
      std::string_view node_id, const CanonicalValue::Object &resolved,
      const ValueStore &store) const override;

  [[nodiscard]] const NodeKindExecution *Execution(std::string_view node_id) const;

  /// One value against one schema (`validate_value`); the first issue's
  /// path and message, or nullopt.
  [[nodiscard]] std::optional<Problem> CheckValue(const CanonicalValue &schema,
                                                  const CanonicalValue &value,
                                                  const std::string &path) const;

 private:
  struct Kind {
    std::vector<CatalogParameter> parameters;
    /// Parameter id → its schema (`schema`, or `{schema_ref}`).
    std::map<std::string, CanonicalValue, std::less<>> schemas;
    NodeKindExecution execution;
  };

  CatalogParameterRules() = default;
  [[nodiscard]] const CanonicalValue *Resolve(const CanonicalValue &schema) const;

  std::map<std::string, Kind, std::less<>> kinds_;
  std::map<std::string, CanonicalValue, std::less<>> schema_types_;
};

}  // namespace manyforge::program_engine
