#include "execution_host_responses.hpp"
#include <gtest/gtest.h>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/typed_error.hpp>

namespace manyforge::roboplan_backend::host_detail {
namespace {
TEST(ComponentActionResponseTest, CompositePhasesPreserveOrderAndUnknownCause) {
  core::ActionResult result;
  result.action = core::ComponentAction::kEnable;
  result.outcome = core::ActionOutcome::kUnknown;
  result.phases = {
      {"robot_controller", core::ComponentAction::kRecover, core::ActionOutcome::kSucceeded, std::nullopt},
      {"arm", core::ComponentAction::kRecover, core::ActionOutcome::kUnknown,
       core::ActionError{"recovery_unknown", std::nullopt, std::nullopt, std::nullopt, std::nullopt}}};
  const auto value = ActionResultValue(result);
  const auto *phases = value.find_object_member("phases");
  ASSERT_NE(phases, nullptr);
  ASSERT_TRUE(phases->is_array());
  ASSERT_EQ(phases->as_array().size(), 2U);
  EXPECT_EQ(phases->as_array()[0].find_object_member("component_id")->as_string(), "robot_controller");
  EXPECT_EQ(phases->as_array()[0].find_object_member("action")->as_string(), "recover");
  EXPECT_EQ(phases->as_array()[1].find_object_member("outcome")->as_string(), "unknown");
  ASSERT_NE(phases->as_array()[1].find_object_member("error"), nullptr);
  EXPECT_EQ(phases->as_array()[1].find_object_member("error")->find_object_member("code")->as_string(),
            "recovery_unknown");
  result.phases.clear();
  EXPECT_EQ(ActionResultValue(result).find_object_member("phases"), nullptr);
}

TEST(TypedErrorResponseTest, TheTopLevelRpcErrorNamesTheProducerAndKeepsTheReason) {
  // An admitted (code, reason) pair of the catalog.
  constexpr auto kReason = core::ErrorReason::io_rule_generation_stale;
  const auto error = core::MakeError("stale_generation", kReason);
  const auto nested = ErrorValue(error);
  EXPECT_EQ(nested.find_object_member("producer")->as_string(), "");
  // The typed reason survives serialization as its catalog token.
  ASSERT_NE(nested.find_object_member("reason"), nullptr);
  EXPECT_EQ(nested.find_object_member("reason")->as_string(),
            "io_rule_generation_stale");

  const auto response = ErrorResponse(error);
  const auto *wire_error = response.find_object_member("error");
  ASSERT_NE(wire_error, nullptr);
  const auto *producer = wire_error->find_object_member("producer");
  ASSERT_NE(producer, nullptr);
  EXPECT_EQ(producer->as_string(), "kernel");
  EXPECT_EQ(wire_error->find_object_member("code")->as_string(), error.code);
  EXPECT_EQ(wire_error->find_object_member("reason")->as_string(),
            "io_rule_generation_stale");
  EXPECT_TRUE(wire_error->find_object_member("details")->as_object().empty());

  auto typed = core::MakeError("stale_generation", kReason);
  typed.producer = "component_manager";
  const auto refused = ExecutionCommandExceptionError(core::TypedError(std::move(typed)));
  EXPECT_EQ(refused.code, "execution_command_invalid");
  ASSERT_NE(refused.cause, nullptr);
  EXPECT_EQ(refused.cause->code, "stale_generation");
  EXPECT_EQ(refused.cause->reason, kReason);
  EXPECT_EQ(refused.cause->producer, "component_manager");
  const auto typed_response = ErrorResponse(refused);
  const auto *typed_error = typed_response.find_object_member("error");
  ASSERT_NE(typed_error, nullptr);
  const auto *typed_producer = typed_error->find_object_member("producer");
  ASSERT_NE(typed_producer, nullptr);
  EXPECT_EQ(typed_producer->as_string(), "kernel");
  EXPECT_EQ(typed_error->find_object_member("code")->as_string(),
            "execution_command_invalid");
  // The nested fault keeps its cause reason through serialization too.
  const auto *cause = typed_error->find_object_member("cause");
  ASSERT_NE(cause, nullptr);
  EXPECT_EQ(cause->find_object_member("code")->as_string(), "stale_generation");
  EXPECT_EQ(cause->find_object_member("reason")->as_string(),
            "io_rule_generation_stale");
  EXPECT_EQ(cause->find_object_member("producer")->as_string(),
            "component_manager");
}
} // namespace
} // namespace manyforge::roboplan_backend::host_detail
