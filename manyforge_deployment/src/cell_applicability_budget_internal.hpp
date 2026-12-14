#pragma once

#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/cell_applicability.hpp>

#include <cstddef>

namespace manyforge::deployment::detail {

struct ApplicabilityOutputCardinality final {
  std::size_t command_claims = 0U;
  std::size_t state_claims = 0U;
  std::size_t logical_rows = 0U;

  friend bool operator==(const ApplicabilityOutputCardinality&,
                         const ApplicabilityOutputCardinality&) = default;
};

/// Allocation-free production budget used before applicability output materialization.
///
/// Every rejected charge leaves the accumulator unchanged. Keeping this seam
/// private lets the exact million-row boundaries be qualified without
/// allocating the very output those boundaries exist to prevent.
class ApplicabilityOutputBudget final {
 public:
  void charge_binding_directions(std::size_t command_claims,
                                 std::size_t state_claims) {
    if (command_claims >
            kMaxExpandedControlInterfaceClaimsPerDirection ||
        state_claims > kMaxExpandedControlInterfaceClaimsPerDirection) {
      throw core::ProblemError(command_claims >
                                       kMaxExpandedControlInterfaceClaimsPerDirection
                                   ? "command_interfaces"
                                   : "state_interfaces",
                               core::ProblemKind::too_large);
    }
    if (command_claims >
            kMaxCellExpandedControlInterfaceClaimsPerDirection -
                cardinality_.command_claims ||
        state_claims >
            kMaxCellExpandedControlInterfaceClaimsPerDirection -
                cardinality_.state_claims) {
      throw core::ProblemError("control_bindings",
                               core::ProblemKind::too_large);
    }
    cardinality_.command_claims += command_claims;
    cardinality_.state_claims += state_claims;
  }

  void charge_logical_rows(std::size_t rows) {
    if (rows >
        kMaxCellLogicalApplicabilityRows - cardinality_.logical_rows) {
      throw core::ProblemError("$", core::ProblemKind::too_large);
    }
    cardinality_.logical_rows += rows;
  }

  [[nodiscard]] const ApplicabilityOutputCardinality& cardinality()
      const noexcept {
    return cardinality_;
  }

 private:
  ApplicabilityOutputCardinality cardinality_;
};

}  // namespace manyforge::deployment::detail
