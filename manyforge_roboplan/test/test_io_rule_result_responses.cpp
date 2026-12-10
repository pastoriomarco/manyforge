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
       core::ActionError{"recovery_unknown", "answer missing", std::nullopt, std::nullopt}}};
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

TEST(TypedErrorResponseTest, ProducerIsOnTopLevelRpcErrorOnly) {
  const core::ErrorDTO error{"stale_generation", "stale",
                             {{"reason", "expected_generation_stale"}}};
  const auto nested = ErrorValue(error);
  EXPECT_EQ(nested.find_object_member("producer"), nullptr);

  const auto response = ErrorResponse(error.code, error.message, error.details);
  const auto *wire_error = response.find_object_member("error");
  ASSERT_NE(wire_error, nullptr);
  const auto *producer = wire_error->find_object_member("producer");
  ASSERT_NE(producer, nullptr);
  EXPECT_EQ(producer->as_string(), "kernel");
  EXPECT_EQ(wire_error->find_object_member("code")->as_string(), error.code);
  EXPECT_EQ(wire_error->find_object_member("details")->as_object().size(), 1U);

  const core::TypedError typed("stale_generation", "stale",
                               {{"reason", "expected_generation_stale"}},
                               "component_manager");
  const auto refused = ExecutionCommandExceptionError(typed);
  EXPECT_EQ(refused.code, "execution_command_invalid");
  EXPECT_EQ(refused.message, "stale");
  EXPECT_EQ(refused.details.at("cause_code"), "stale_generation");
  EXPECT_EQ(refused.details.at("cause_producer"), "component_manager");
  const auto typed_response = ErrorResponse(
      refused.code, refused.message, refused.details);
  const auto *typed_error = typed_response.find_object_member("error");
  ASSERT_NE(typed_error, nullptr);
  const auto *typed_producer = typed_error->find_object_member("producer");
  ASSERT_NE(typed_producer, nullptr);
  EXPECT_EQ(typed_producer->as_string(), "kernel");
  EXPECT_EQ(typed_error->find_object_member("code")->as_string(),
            "execution_command_invalid");
}
} // namespace
} // namespace manyforge::roboplan_backend::host_detail
