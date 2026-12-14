#include <gtest/gtest.h>
#include <manyforge_core/types/typed_error.hpp>

#include "cell_applicability_budget_internal.hpp"

#include <cstddef>
#include <limits>
#include <string_view>

namespace manyforge::deployment::detail {
namespace {

// Each bound names the input it caps: one binding's command or state
// expansion, the cell's control bindings, or the whole input ("$").
template <typename Call>
void ExpectTooLarge(Call call, std::string_view path) {
  try {
    call();
    ADD_FAILURE() << "accepted; expected too_large at " << path;
  } catch (const core::ProblemError &error) {
    EXPECT_EQ(error.problem().path, path);
    EXPECT_EQ(error.problem().problem, core::ProblemKind::too_large);
  }
}

TEST(CellApplicabilityBudget,
     IndependentlyAcceptsOneMillionCommandAndStateClaims) {
  ApplicabilityOutputBudget budget;
  for (std::size_t index = 0U; index < 15U; ++index) {
    budget.charge_binding_directions(
        kMaxExpandedControlInterfaceClaimsPerDirection,
        kMaxExpandedControlInterfaceClaimsPerDirection);
  }
  budget.charge_binding_directions(16960U, 16960U);

  EXPECT_EQ(
      budget.cardinality().command_claims,
      kMaxCellExpandedControlInterfaceClaimsPerDirection);
  EXPECT_EQ(
      budget.cardinality().state_claims,
      kMaxCellExpandedControlInterfaceClaimsPerDirection);
  EXPECT_EQ(budget.cardinality().logical_rows, 0U);
}

TEST(CellApplicabilityBudget,
     RejectsCellDirectionOneMillionAndOneWithoutMutatingTotals) {
  ApplicabilityOutputBudget command_budget;
  for (std::size_t index = 0U; index < 15U; ++index) {
    command_budget.charge_binding_directions(
        kMaxExpandedControlInterfaceClaimsPerDirection, 0U);
  }
  const auto command_before = command_budget.cardinality();
  ExpectTooLarge([&] { command_budget.charge_binding_directions(16961U, 0U); },
                 "control_bindings");
  EXPECT_EQ(command_budget.cardinality(), command_before);

  ApplicabilityOutputBudget state_budget;
  for (std::size_t index = 0U; index < 15U; ++index) {
    state_budget.charge_binding_directions(
        0U, kMaxExpandedControlInterfaceClaimsPerDirection);
  }
  const auto state_before = state_budget.cardinality();
  ExpectTooLarge([&] { state_budget.charge_binding_directions(0U, 16961U); },
                 "control_bindings");
  EXPECT_EQ(state_budget.cardinality(), state_before);
}

TEST(CellApplicabilityBudget,
     AcceptsExactLogicalBoundAndRejectsTheNextRowAtomically) {
  ApplicabilityOutputBudget budget;
  budget.charge_logical_rows(kMaxCellLogicalApplicabilityRows - 1U);
  budget.charge_logical_rows(1U);
  EXPECT_EQ(budget.cardinality().logical_rows,
            kMaxCellLogicalApplicabilityRows);

  const auto before = budget.cardinality();
  ExpectTooLarge([&] { budget.charge_logical_rows(1U); }, "$");
  EXPECT_EQ(budget.cardinality(), before);
}

TEST(CellApplicabilityBudget,
     RejectsPerBindingAndArithmeticOverflowWithoutPartialCharge) {
  ApplicabilityOutputBudget budget;
  const auto empty = budget.cardinality();

  ExpectTooLarge(
      [&] {
        budget.charge_binding_directions(
            kMaxExpandedControlInterfaceClaimsPerDirection + 1U, 0U);
      },
      "command_interfaces");
  EXPECT_EQ(budget.cardinality(), empty);

  ExpectTooLarge(
      [&] {
        budget.charge_binding_directions(
            0U, std::numeric_limits<std::size_t>::max());
      },
      "state_interfaces");
  EXPECT_EQ(budget.cardinality(), empty);

  ExpectTooLarge(
      [&] {
        budget.charge_logical_rows(std::numeric_limits<std::size_t>::max());
      },
      "$");
  EXPECT_EQ(budget.cardinality(), empty);
}

}  // namespace
}  // namespace manyforge::deployment::detail
