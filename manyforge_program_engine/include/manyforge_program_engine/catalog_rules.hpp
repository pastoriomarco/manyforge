#pragma once

// The node catalog as the engine reads it (OD-493): the build's own catalog
// (deployment::build_node_catalog, the embedded node_catalog.yaml), read once
// into one row per generated node kind (link::NodeParameters, C6: identity by
// index). It is no longer carried on L2; the node environment carries only its
// identity, which equals this build's (link::params::kCatalogId,
// kContentVersion, kCatalogDigest; a mismatch is a mixed build).
//
// The node parameters themselves are typed (link::params, generated from the
// same catalog): literals and catalog defaults are read from the L2 tables at
// load (FromTable) and never checked again at run time (OD-493: no runtime
// type checks for literals). What stays here is what typing cannot carry:
// - each kind's execution fields (catalog v4 `execution`);
// - the parameters' schemas, for the check of a SOURCED value against the
//   catalog's constraints (CheckValue: catalog_schema.py `validate_value`,
//   types string, float, int, bool, enum, array, object, key_value;
//   `constraints`, `length`, `min_items`, `max_items`, `properties`,
//   `required`, `additional_properties`, `required_when`, `allowed_when`,
//   `exactly_one`, `mutually_exclusive`, `nullable`, `schema_ref`) and the
//   key-typed narrowing (`value_type_from_key`);
// - the parameters a node reads or writes keys by (`blackboard.reads`,
//   `blackboard.writes`) and its required capabilities.
//
// Not checked here, as in the runner's attempt resolver: the interrupt
// condition's structure (the Kernel lowers it, contract §3.1) and the
// identifier grammar of the reference semantic types (Program validation).
//
// Immutable after construction; used on the event loop; no lock.

#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/types.hpp"

#include <manyforge_link_schema/node_parameters_native.generated.hpp>

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

class ValueStore;

namespace params = link::params;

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

/// One `required_capabilities` row (catalog.py:1127-1139); parameters by
/// their index in the kind (params::ParametersOf).
struct CapabilityRequirement {
  std::string capability_id;
  std::string scope;
  std::optional<std::size_t> target_parameter;
  /// OD-432: each item of the list parameter names its target by this field.
  std::string target_item_field;
  std::optional<std::size_t> component_parameter;
  /// `when {parameter, equals}`: the requirement applies when the
  /// parameter's value equals `equals`.
  std::optional<std::size_t> when_parameter;
  CanonicalValue when_equals;
  bool effectful{false};
};

/// One node kind of the catalog.
struct NodeKindRules {
  NodeKindExecution execution;
  /// Parameter i's schema (`schema`, or `{schema_ref}`); null when the
  /// catalog declares none.
  std::vector<CanonicalValue> schemas;
  /// Parameter i's value type comes from the key that parameter names
  /// (`value_type_from_key`).
  std::vector<std::optional<std::size_t>> type_from_key;
  /// `blackboard.reads[*].key_parameter` / `writes`, in order, each once.
  std::vector<std::size_t> read_parameters;
  std::vector<std::size_t> write_parameters;
  /// The read parameters whose rows say `missing_key: wait` (OD-499 (60)
  /// P3): a key they name may still be empty at entry; the node waits for
  /// it (logic.wait_for_value). Every other read row's key must have a value.
  std::vector<std::size_t> waiting_read_parameters;
  std::vector<CapabilityRequirement> capabilities;
};

/// OD-455: whether a node kind is instant, so that History counts its
/// successful attempts (and, Q1 B, its failed ones) instead of giving each
/// attempt a row. Instant: the attempt is engine-local and never waits on
/// anything outside the engine's own Program state, i.e. its catalog
/// `execution.owner_api` is `orchestration.clock`, or
/// `orchestration.blackboard` with `execution.awaits_result: false`.
[[nodiscard]] bool CountedInHistory(std::string_view owner_api, bool awaits_result) noexcept;

class CatalogParameterRules final {
 public:
  struct Problem {
    /// The parameter value path the problem is at.
    std::string path;
    /// The finding on the parameter value (OD-516 (3.1)).
    link::ProblemKind problem{link::ProblemKind::invalid_value};
    /// A captured-frame refusal (its own details in the node's failure).
    std::optional<FrameRefusal> frame;
  };

  /// The build's own catalog, read on first use (the engine's start reads it
  /// once: main). A build whose embedded catalog the engine cannot read is a
  /// defect of that build, caught by the engine's tests.
  [[nodiscard]] static const CatalogParameterRules &Build();

  /// Reads a catalog document (catalog v4 JSON form): every entry must be a
  /// kind of this build's generated parameters with the same parameter
  /// order. Refused `program_capture_resolution_failed`.
  [[nodiscard]] static std::variant<CatalogParameterRules, TypedError> FromCatalog(const CanonicalValue &catalog);

  /// Null for NONE.
  [[nodiscard]] const NodeKindRules *Kind(link::NodeParameters kind) const noexcept;
  [[nodiscard]] const NodeKindExecution *Execution(link::NodeParameters kind) const noexcept;

  /// A schema with its `schema_ref`s followed (`#/schema_types/<name>`), or
  /// null.
  [[nodiscard]] const CanonicalValue *Resolve(const CanonicalValue &schema) const;
  /// A named schema type, or null.
  [[nodiscard]] const CanonicalValue *Type(std::string_view name) const;

  /// One value against one schema (`validate_value`); the first issue's
  /// path and message, or nullopt.
  [[nodiscard]] std::optional<Problem> CheckValue(const CanonicalValue &schema, const CanonicalValue &value,
                                                  const std::string &path) const;

  /// A sourced parameter (OD-493: only sourced values are checked at run
  /// time): parameter `parameter` of `parameters` against its schema, then a
  /// key-typed value against the declared type of the key its
  /// `value_type_from_key` parameter names (orchestration_values.py, the end
  /// of `snapshot`), as a value of `provenance` (OD-650 (1)).
  [[nodiscard]] std::optional<Problem> CheckParameter(const params::Parameters &parameters, std::size_t parameter,
                                                      const ValueStore &store, ValueProvenance provenance) const;

 private:
  CatalogParameterRules() = default;

  /// Index: link::NodeParameters (0 = NONE, empty).
  std::vector<NodeKindRules> kinds_;
  std::map<std::string, CanonicalValue, std::less<>> schema_types_;
};

}  // namespace manyforge::program_engine
