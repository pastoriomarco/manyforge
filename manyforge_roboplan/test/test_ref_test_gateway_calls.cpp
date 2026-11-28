// S2.8: reference tests of manyforge_program_runner/tests/test_gateway_calls.py
// (PHASE0-TEST-INVENTORY.md, area "Request sending"), the host's half. The
// runner's Kernel client crossed the core's gateway, which added the
// envelope and the internal attribution; now the engine's request reaches
// the host on its kept link (D10) and the host turns it into today's Kernel
// command (engine_elements::TodayCommandText) and decodes that
// (DecodeCommand), as EngineHostPort::Run does. Each test hands the decoder
// the members the engine sends (manyforge_program_engine: run_owner.cpp
// `release_halt`, node_actions.cpp `cell_stop`). The engine's half is
// manyforge_program_engine/test/test_ref_test_gateway_calls.cpp.

#include "execution_host_commands.hpp"
#include "execution_host_engine_elements.hpp"

#include <gtest/gtest.h>

#include <optional>
#include <stdexcept>
#include <string>

namespace manyforge::roboplan_backend::host_detail {
namespace {

using Object = CanonicalValue::Object;

[[nodiscard]] CanonicalValue Number(const double value) { return CanonicalValue(value); }

// The internal attribution the engine adds to every command today's table
// gives one (manyforge_program_engine event_loop.cpp `AddHostAttribution`).
[[nodiscard]] CanonicalValue InternalAttribution() {
  return CanonicalValue(Object{{"assurance", CanonicalValue("unverified")},
                               {"principal_id", CanonicalValue(nullptr)},
                               {"transport", CanonicalValue("internal")}});
}

// KEEP-AS-REFERENCE test_gateway_calls.py::test_release_halt_crosses_the_core_with_internal_attribution:
// the engine's Halt release reaches the Kernel as `release_halt` of its run
// and hold revision, with the internal attribution.
TEST(GatewayCallsReference, ReleaseHaltCrossesWithInternalAttribution) {
  const Object engine_members{{"program_run_id", Number(3.0)},
                              {"expected_hold_revision", Number(7.0)},
                              {"attribution", InternalAttribution()}};
  const auto text = engine_elements::TodayCommandText("release_halt", engine_members);
  ASSERT_TRUE(text.has_value());
  std::optional<Command> decoded;
  EXPECT_NO_THROW(decoded.emplace(DecodeCommand(*text))) << *text;
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->kind, CommandKind::kReleaseHalt);
  EXPECT_EQ(decoded->expected_hold_revision, 7U);
  EXPECT_TRUE(decoded->program_run_id.has_value());
}

// kernel_client.py `reset_rule_activation` (run end, Reset): the engine's
// request has no members and decodes as the Kernel's rule reset.
TEST(GatewayCallsReference, TheEnginesRuleResetDecodesWithNoMembers) {
  const auto text = engine_elements::TodayCommandText("reset_rule_activation", {});
  ASSERT_TRUE(text.has_value());
  std::optional<Command> decoded;
  EXPECT_NO_THROW(decoded.emplace(DecodeCommand(*text))) << *text;
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->kind, CommandKind::kResetRuleActivation);
}

// Contract §3.2 (`open_run` = runtime.py `register_program_run_capture`):
// the engine's open_run members, as the host wraps them, decode as the
// Kernel's capture registration of that run.
TEST(GatewayCallsReference, TheEnginesOpenRunDecodesAsTheCaptureRegistration) {
  const Object engine_members{
      {"program_revision", CanonicalValue("sha256:" + std::string(64U, 'a'))},
      {"program_binding_id", CanonicalValue("sha256:" + std::string(64U, 'b'))},
      {"retained_bundle_id", CanonicalValue("sha256:" + std::string(64U, 'c'))},
      {"graph_revision", CanonicalValue("sha256:" + std::string(64U, 'd'))},
      {"schema_version", CanonicalValue("manyforge.program_run_execution_capture.v2")},
      {"claim_generation", Number(16.0)},
      {"program_run_id", Number(1.0)}};
  const auto text = engine_elements::TodayCommandText("register_program_run_capture",
                                                      {{"capture", CanonicalValue(engine_members)}});
  ASSERT_TRUE(text.has_value());
  std::optional<Command> decoded;
  EXPECT_NO_THROW(decoded.emplace(DecodeCommand(*text))) << *text;
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->kind, CommandKind::kRegisterProgramCapture);
  ASSERT_TRUE(decoded->program_capture.has_value());
  EXPECT_EQ(decoded->program_capture->program_run_id.value(), 1U);
}

// kernel_client.py cancel_planning_job: the cancel carries the accepted
// job's identity on the host's existing planning-job command surface.
TEST(GatewayCallsReference, TheEnginesPlanningCancelDecodesWithTheAcceptedJobId) {
  const auto text = engine_elements::TodayCommandText(
      "cancel_planning_job", {{"job_id", CanonicalValue("pick-1")}});
  ASSERT_TRUE(text.has_value());
  std::optional<Command> decoded;
  EXPECT_NO_THROW(decoded.emplace(DecodeCommand(*text))) << *text;
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->kind, CommandKind::kCancelPlanningJob);
  EXPECT_EQ(decoded->planning_job_id, "pick-1");
}

TEST(GatewayCallsReference, MotionCancelStopDecodesWithTheSubmitKeysStopPart) {
  const auto submit_key = core::ParseRequestKey("80000000000000070000000000000028");
  ASSERT_TRUE(submit_key);
  auto request = engine_elements::MotionCancelStopMembers(*submit_key);
  // The port adds the operation and revision it reads from the Kernel.
  request.emplace_back("operations", CanonicalValue(CanonicalValue::Array{
      CanonicalValue(Object{{"operation_id", Number(100)}, {"expected_operation_revision", Number(3)}})}));
  const auto text = engine_elements::TodayCommandText(
      "stop", {{"attribution", InternalAttribution()}, {"request", CanonicalValue(std::move(request))}});
  ASSERT_TRUE(text);
  const auto decoded = DecodeCommand(*text);
  ASSERT_EQ(decoded.kind, CommandKind::kStop);
  ASSERT_TRUE(decoded.stop);
  EXPECT_EQ(core::RequestKeyText(decoded.stop->request_context.request_key),
            "88000000000000070000000000000028");
  EXPECT_EQ(decoded.stop->request_context.source_label, "manyforge_behavior");
  EXPECT_EQ(decoded.stop->reason, "Program node was invalidated");
  EXPECT_EQ(std::get<std::vector<core::StopOperationTargetDTO>>(decoded.stop->selector),
            (std::vector{core::StopOperationTargetDTO{core::OperationNumber(100), core::OperationRevision(3)}}));
}

// KEEP-AS-REFERENCE test_gateway_calls.py::test_core_refusals_and_selection_rejections_keep_their_codes
// (the cell Stop crossing): the Program's cell Stop reaches the Kernel as
// `cell_stop` with its request context and the internal attribution.
TEST(GatewayCallsReference, TheProgramsCellStopCrossesWithItsRequestContext) {
  const Object engine_members{
      {"request",
       CanonicalValue(Object{{"request_context",
                              CanonicalValue(Object{{"request_key", CanonicalValue(std::string(32U, 'c'))},
                                                    {"source_label", CanonicalValue("manyforge_behavior")}})}})},
      {"attribution", InternalAttribution()}};
  const auto text = engine_elements::TodayCommandText("cell_stop", engine_members);
  ASSERT_TRUE(text.has_value());
  std::optional<Command> decoded;
  EXPECT_NO_THROW(decoded.emplace(DecodeCommand(*text))) << *text;
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->kind, CommandKind::kCellStop);
  EXPECT_TRUE(decoded->cell_wide_stop.has_value());
}

// KEEP-AS-REFERENCE test_gateway_calls.py::test_core_refusals_and_selection_rejections_keep_their_codes
// (the refusals): today's refusal envelope keeps its code, details and the
// Kernel as producer when it becomes the engine's answer.
TEST(GatewayCallsReference, CoreRefusalsKeepTheirCodes) {
  const auto stale = engine_elements::AnswerOf(CanonicalValue(Object{
      {"api_version", CanonicalValue("manyforge.execution_command_response.v7")},
      {"command", CanonicalValue("release_halt")},
      {"ok", CanonicalValue(false)},
      {"error", CanonicalValue(Object{{"code", CanonicalValue("program_halt_release_stale")},
                                      {"message", CanonicalValue("stale")},
                                      {"details", CanonicalValue(Object{{"reason", CanonicalValue(
                                                                                       "program_halt_release_stale")}})}})}}));
  ASSERT_TRUE(std::holds_alternative<::manyforge::engine_link::LinkError>(stale));
  const auto &refusal = std::get<::manyforge::engine_link::LinkError>(stale);
  EXPECT_EQ(refusal.code, "program_halt_release_stale");
  EXPECT_EQ(refusal.details,
            (Object{{"reason", CanonicalValue("program_halt_release_stale")}}));
  const auto rejected = engine_elements::AnswerOf(CanonicalValue(Object{
      {"api_version", CanonicalValue("manyforge.execution_command_response.v7")},
      {"command", CanonicalValue("cell_stop")},
      {"ok", CanonicalValue(false)},
      {"error", CanonicalValue(Object{{"code", CanonicalValue("stop_rejected")},
                                      {"message", CanonicalValue("no")},
                                      {"details", CanonicalValue(Object{})},
                                      {"producer", CanonicalValue("kernel")}})}}));
  ASSERT_TRUE(std::holds_alternative<::manyforge::engine_link::LinkError>(rejected));
  EXPECT_EQ(std::get<::manyforge::engine_link::LinkError>(rejected).code, "stop_rejected");
  EXPECT_EQ(std::get<::manyforge::engine_link::LinkError>(rejected).producer, "kernel");
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail
