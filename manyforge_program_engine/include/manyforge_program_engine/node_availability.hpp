#pragma once

// Per-node execution availability (slice S2.7; the runner's
// manyforge_behavior/node_availability.py `project_node_execution_availability`
// and executable_node_resolver.py's dispositions).
//
// Each registry row of the node environment (the Manager's `node_environment`
// read: `availability.implementations`) is joined to three facts: whether the
// engine builds its adapter (the projection's `adapter_build_qualified`, with
// the deferred reason), whether the binding serves it (the admitted Program's
// binding serves every row, as the runner's admission), and the health of the
// owner port its owner API uses (executable_node_resolver.py
// `_TASK_OWNER_PORTS`, `_INVOCATION_OWNER_PORTS` and the
// `kernel.command_target` split). Nodes the run serves itself and the
// owner-neutral kinds use no port.
//
// Pure functions; no lock, no I/O.

#include "manyforge_program_engine/catalog_rules.hpp"
#include "manyforge_program_engine/types.hpp"

#include <manyforge_link_schema/l2_generated.h>

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

inline constexpr std::string_view kNodeExecutionAvailabilityApi = "manyforge.node_execution_availability.v2";

/// One availability dimension: available, or the sorted unique reasons why not.
struct AvailabilityFact {
  bool available{true};
  std::vector<std::string> reason_codes;
};

/// The owner port of a node kind, or nullopt for one the run serves itself
/// (operator question, motion-group Stop) or an owner-neutral kind.
[[nodiscard]] std::optional<std::string> NodeOwnerPort(std::string_view node_id, std::string_view owner_api);

/// The ports the node environment's rows use (the facts `owner_by_port` must
/// name, exactly).
[[nodiscard]] std::vector<std::string> NodeOwnerPorts(const link::NodeEnvironmentProjection &node_environment,
                                                      const CatalogParameterRules &catalog);

/// `manyforge.node_execution_availability.v2`. `required_node_ids`: the
/// Program's node kinds, sorted unique and a subset of the registry.
/// `owner_by_port` must name exactly the rows' ports. Refused
/// `program_node_availability_incompatible` when the facts are not exact.
[[nodiscard]] std::variant<CanonicalValue, TypedError> ProjectNodeAvailability(
    const link::NodeEnvironmentProjection &node_environment, const CatalogParameterRules &catalog,
    const std::string &program_binding_id, const std::map<std::string, AvailabilityFact, std::less<>> &owner_by_port,
    const std::vector<std::string> &required_node_ids);

}  // namespace manyforge::program_engine
