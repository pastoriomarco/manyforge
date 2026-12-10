// OD-498 (a) A6/D3/G1-2/B-2: the bounded failure details P2 carries are
// filled from the failure's typed details shape: the signal reference typed
// beside `reference_type` "signal", `retryable` a bool, the text keys as text
// (failure_details.py `bounded_failure_details` 79-133).

#include "manyforge_program_engine/run_owner.hpp"
#include "manyforge_program_engine/types.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <gtest/gtest.h>

#include <array>
#include <string>

namespace manyforge::program_engine::test {
namespace {

namespace codes = core::error_codes;
using Details = BoundedFailureDetails;

[[nodiscard]] Details Filled(const TypedError &error) {
  Details details;
  details.Reserve();
  details.Fill(error);
  return details;
}

TEST(BoundedFailureDetails, AnInputUnavailableCarriesItsSignalTyped) {
  link::SignalReferenceIn signal;
  signal.component_id = "io_bank";
  signal.signal_name = "part_present";
  link::HistErrorDetailsIoInputUnavailableIn shape;
  shape.reason = codes::kIoInputUnavailable;
  shape.reference_type = "signal";
  shape.reference = &signal;
  const Details details =
      Filled(TypedError::Encode(codes::kIoInputUnavailable, "input is 'stale'; only a fresh value can be read", shape));

  ASSERT_NE(details.Text(0U), nullptr);
  EXPECT_EQ(*details.Text(0U), codes::kIoInputUnavailable);
  ASSERT_NE(details.Text(1U), nullptr);
  EXPECT_EQ(*details.Text(1U), "signal");
  const auto reference = details.Reference();
  ASSERT_TRUE(reference.has_value());
  EXPECT_EQ(reference->component_id, "io_bank");
  EXPECT_EQ(reference->signal_name, "part_present");
  EXPECT_EQ(details.Text(Details::kReference), nullptr);
  EXPECT_FALSE(details.Retryable().has_value());
}

TEST(BoundedFailureDetails, AnIoSignalRefusalCarriesItsSignalTyped) {
  link::SignalReferenceIn signal;
  signal.component_id = "io_bank";
  signal.signal_name = "door_closed";
  link::HistErrorDetailsIoSignalDirectionMismatchIn shape;
  shape.reason = codes::kIoSignalDirectionMismatch;
  shape.reference_type = "signal";
  shape.reference = &signal;
  const Details details = Filled(TypedError::Encode(
      codes::kIoSignalDirectionMismatch, "io_signal_direction_mismatch: signal is not an input", shape));

  const auto reference = details.Reference();
  ASSERT_TRUE(reference.has_value());
  EXPECT_EQ(reference->component_id, "io_bank");
  EXPECT_EQ(reference->signal_name, "door_closed");
}

TEST(BoundedFailureDetails, AReferenceWithoutItsSignalTypeIsLeftOut) {
  // failure_details.py 113-122: the reference is carried only beside a
  // qualified `reference_type`.
  link::SignalReferenceIn signal;
  signal.component_id = "io_bank";
  signal.signal_name = "door_closed";
  link::HistErrorDetailsIoSignalUnboundIn shape;
  shape.reference = &signal;
  const Details details = Filled(TypedError::Encode(codes::kIoSignalUnbound, "signal is not bound", shape));

  EXPECT_FALSE(details.Reference().has_value());
  EXPECT_TRUE(details.empty());
}

TEST(BoundedFailureDetails, RetryableIsABoolFromTheOwnersText) {
  const std::array<link::ExecutionErrorDetailEntryIn, 2U> retry{
      link::ExecutionErrorDetailEntryIn{"retryable", "true"},
      link::ExecutionErrorDetailEntryIn{"required_action", "complete_stack_stop_start"}};
  const Details yes = Filled(
      TypedError::Plain("owner_refused_for_test", "refused", "kernel", {retry.data(), retry.size()}));
  ASSERT_TRUE(yes.Retryable().has_value());
  EXPECT_TRUE(*yes.Retryable());
  EXPECT_EQ(yes.Text(Details::kRetryable), nullptr);
  ASSERT_NE(yes.Text(11U), nullptr);
  EXPECT_EQ(*yes.Text(11U), "complete_stack_stop_start");

  const std::array<link::ExecutionErrorDetailEntryIn, 1U> no{link::ExecutionErrorDetailEntryIn{"retryable", "false"}};
  const Details refused = Filled(TypedError::Plain("owner_refused_for_test", "refused", "kernel", {no.data(), 1U}));
  ASSERT_TRUE(refused.Retryable().has_value());
  EXPECT_FALSE(*refused.Retryable());
}

}  // namespace
}  // namespace manyforge::program_engine::test
