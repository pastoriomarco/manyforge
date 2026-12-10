// S2.8: reference tests of manyforge_program_runner/tests/test_gateway_calls.py
// (PHASE0-TEST-INVENTORY.md, area "Request sending"), the host's half. The
// runner's Kernel client crossed the core's gateway, which added the
// envelope and the internal attribution; now the engine's request reaches
// the host on its kept link (D10) as a typed L1 frame whose body is today's
// command table (l1.fbs; the row's `host_command`, link::catalog::kL1Rows),
// and the host hands that table to its typed decoder (DecodeCommand), as
// EngineHostPort::Run does. Each test builds the body the engine sends
// (manyforge_program_engine: run_owner.cpp `release_halt`, node_actions.cpp
// `cell_stop`). The engine's half is
// manyforge_program_engine/test/test_ref_test_gateway_calls.cpp.

#include "execution_host_commands.hpp"
#include "execution_host_engine_elements.hpp"
#include "execution_host_typed_values.hpp"

#include <flatbuffers/flatbuffers.h>
#include <gtest/gtest.h>
#include <manyforge_core/types/request_key.hpp>
#include <manyforge_link_schema/error_details_generated.h>
#include <manyforge_link_schema/execution_command_generated.h>
#include <manyforge_link_schema/l1_generated.h>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <functional>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::roboplan_backend::host_detail {
namespace {

using Fbb = flatbuffers::FlatBufferBuilder;
using flatbuffers::Offset;
using Row = link::L1Request;
using BodyOf = std::function<Offset<void>(Fbb &)>;

// The internal attribution the engine adds to every command today's table
// gives one (manyforge_program_engine event_loop.cpp `AddHostAttribution`).
[[nodiscard]] Offset<link::RequestAttribution> InternalAttribution(Fbb &b) {
  return link::CreateRequestAttribution(b, link::AttributionAssurance::unverified, 0,
                                        link::AttributionTransport::internal);
}

/// Today's command of an L1 row (the catalog's `host_command`).
[[nodiscard]] link::Command TodayCommandOf(const Row row) {
  const auto *catalog_row = link::catalog::L1RowOf(row);
  if (catalog_row == nullptr || catalog_row->host_command.empty())
    throw std::logic_error("the row runs no command of today");
  const auto *const *names = link::EnumNamesCommand();
  for (auto value = static_cast<int>(link::Command::MIN); value <= static_cast<int>(link::Command::MAX); ++value)
    if (catalog_row->host_command == names[value]) return static_cast<link::Command>(value);
  throw std::logic_error("the row's host_command names no command");
}

/// `type`'s body as built by `body`, through the host's typed decoder.
[[nodiscard]] Command Decode(const link::Command type, const BodyOf &body) {
  Fbb b;
  b.Finish(body(b));
  return DecodeCommand(type, flatbuffers::GetRoot<flatbuffers::Table>(b.GetBufferPointer()));
}

/// The engine's body of row `row`, decoded as the host runs it (today's
/// command of the row).
[[nodiscard]] Command DecodeRow(const Row row, const BodyOf &body) { return Decode(TodayCommandOf(row), body); }

// KEEP-AS-REFERENCE test_gateway_calls.py::test_release_halt_crosses_the_core_with_internal_attribution:
// the engine's Halt release reaches the Kernel as `release_halt` of its run
// and hold revision, with the internal attribution.
TEST(GatewayCallsReference, ReleaseHaltCrossesWithInternalAttribution) {
  EXPECT_EQ(TodayCommandOf(Row::run_release_halt), link::Command::release_halt);
  std::optional<Command> decoded;
  EXPECT_NO_THROW(decoded.emplace(DecodeRow(Row::run_release_halt, [](Fbb &b) {
    return link::CreateReleaseHaltCommand(b, InternalAttribution(b), 3U, 7U).Union();
  })));
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->kind, CommandKind::kReleaseHalt);
  EXPECT_EQ(decoded->expected_hold_revision, 7U);
  ASSERT_TRUE(decoded->program_run_id.has_value());
  EXPECT_EQ(decoded->program_run_id->value(), 3U);
}

// kernel_client.py `reset_rule_activation` (run end, Reset): the engine's
// request has no members and decodes as the Kernel's rule reset.
TEST(GatewayCallsReference, TheEnginesRuleResetDecodesWithNoMembers) {
  EXPECT_EQ(TodayCommandOf(Row::rules_reset_rule_activation), link::Command::reset_rule_activation);
  std::optional<Command> decoded;
  EXPECT_NO_THROW(decoded.emplace(DecodeRow(Row::rules_reset_rule_activation, [](Fbb &b) {
    return link::CreateResetRuleActivationCommand(b).Union();
  })));
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->kind, CommandKind::kResetRuleActivation);
}

// Contract §3.2 (`open_run` = runtime.py `register_program_run_capture`):
// the engine's open_run members, as the host wraps them (its capture is
// its members, route_capacity aside: EngineHostPort::OpenRun), decode as the
// Kernel's capture registration of that run.
TEST(GatewayCallsReference, TheEnginesOpenRunDecodesAsTheCaptureRegistration) {
  EXPECT_EQ(link::catalog::L1RowOf(Row::run_open_run)->host_command, "register_program_run_capture");
  Fbb engine;
  {
    const auto revision = engine.CreateString("sha256:" + std::string(64U, 'a'));
    const auto binding = engine.CreateString("sha256:" + std::string(64U, 'b'));
    const auto bundle = engine.CreateString("sha256:" + std::string(64U, 'c'));
    const auto graph = engine.CreateString("sha256:" + std::string(64U, 'd'));
    engine.Finish(link::CreateOpenRunMembers(engine, link::ProgramRunExecutionCaptureSchema::v2, 16U, 1U, revision,
                                             binding, bundle, graph, 8U));
  }
  const auto &members = *flatbuffers::GetRoot<link::OpenRunMembers>(engine.GetBufferPointer());
  std::optional<Command> decoded;
  EXPECT_NO_THROW(decoded.emplace(Decode(link::Command::register_program_run_capture, [&members](Fbb &b) {
    const auto revision = b.CreateString(members.program_revision());
    const auto binding = b.CreateString(members.program_binding_id());
    const auto bundle = b.CreateString(members.retained_bundle_id());
    const auto graph = b.CreateString(members.graph_revision());
    const auto capture = link::CreateProgramRunExecutionCapture(b, members.schema_version(),
                                                                members.claim_generation(), members.program_run_id(),
                                                                revision, binding, bundle, graph);
    return link::CreateRegisterProgramRunCaptureCommand(b, capture).Union();
  })));
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->kind, CommandKind::kRegisterProgramCapture);
  ASSERT_TRUE(decoded->program_capture.has_value());
  EXPECT_EQ(decoded->program_capture->program_run_id.value(), 1U);
  EXPECT_EQ(decoded->program_capture->claim_generation.value(), 16U);
}

// kernel_client.py cancel_planning_job: the cancel carries the accepted
// job's identity on the host's existing planning-job command surface (the
// element's cancel of a kept job, EngineElements::Cancel).
TEST(GatewayCallsReference, TheEnginesPlanningCancelDecodesWithTheAcceptedJobId) {
  std::optional<Command> decoded;
  EXPECT_NO_THROW(decoded.emplace(Decode(link::Command::cancel_planning_job, [](Fbb &b) {
    return link::CreateCancelPlanningJobCommand(b, b.CreateString("pick-1")).Union();
  })));
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->kind, CommandKind::kCancelPlanningJob);
  EXPECT_EQ(decoded->planning_job_id, "pick-1");
}

// A motion's cancel is the Stop of its operation at its current revision
// with the submitted key's Stop context (EngineHostPort::CancelMotion builds
// it from MotionCancelStopKey, kMotionCancelSourceLabel and
// kMotionCancelReason).
TEST(GatewayCallsReference, MotionCancelStopDecodesWithTheSubmitKeysStopPart) {
  const auto submit_key = core::ParseRequestKey("80000000000000070000000000000028");
  ASSERT_TRUE(submit_key);
  const auto decoded = Decode(link::Command::stop, [&submit_key](Fbb &b) {
    const auto attribution = InternalAttribution(b);
    const auto key = b.CreateString(engine_elements::MotionCancelStopKey(*submit_key));
    const auto label = b.CreateString(engine_elements::kMotionCancelSourceLabel);
    const auto context = link::CreateRequestContext(b, key, label);
    // The port adds the operation and revision it reads from the Kernel.
    const auto target = link::CreateStopOperationTarget(b, 100U, 3U);
    const auto operations = b.CreateVector(&target, 1U);
    const auto reason = b.CreateString(engine_elements::kMotionCancelReason);
    const auto intent = link::CreateStopIntent(b, context, operations, 0, 0, reason);
    return link::CreateStopCommand(b, attribution, intent).Union();
  });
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
  EXPECT_EQ(TodayCommandOf(Row::cell_cell_stop), link::Command::cell_stop);
  std::optional<Command> decoded;
  EXPECT_NO_THROW(decoded.emplace(DecodeRow(Row::cell_cell_stop, [](Fbb &b) {
    const auto key = b.CreateString(std::string(32U, 'c'));
    const auto label = b.CreateString("manyforge_behavior");
    const auto request = link::CreateFullStopIntent(b, link::CreateRequestContext(b, key, label));
    const auto attribution = InternalAttribution(b);
    return link::CreateCellStopCommand(b, attribution, request).Union();
  })));
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->kind, CommandKind::kCellStop);
  ASSERT_TRUE(decoded->cell_wide_stop.has_value());
  EXPECT_EQ(core::RequestKeyText(decoded->cell_wide_stop->request_context.request_key), std::string(32U, 'c'));
}

/// A refusal of today's command as the element answers it on L1: the
/// result frame's typed LinkError, written by the host's own writer with the
/// host receiver's producer (EngineElements' ErrorFrame).
[[nodiscard]] const link::LinkError *LinkErrorOf(Fbb &b, const core::ErrorDTO &error) {
  b.Finish(typed_values::WriteLinkError(b, error, engine_link::kExecutionHostReceiver.producer));
  return flatbuffers::GetRoot<link::LinkError>(b.GetBufferPointer());
}

/// The text details a LinkError carries (its fallback arm).
[[nodiscard]] std::map<std::string, std::string> TextDetails(const link::LinkError &error) {
  std::map<std::string, std::string> details;
  const auto *fallback = error.details_as_fallback();
  if (fallback == nullptr || fallback->rest_members() == nullptr) return details;
  for (const auto *entry : *fallback->rest_members()) details[entry->key()->str()] = entry->value()->str();
  return details;
}

// KEEP-AS-REFERENCE test_gateway_calls.py::test_core_refusals_and_selection_rejections_keep_their_codes
// (the refusals): today's refusal keeps its code, details and the Kernel as
// producer when it becomes the engine's answer.
TEST(GatewayCallsReference, CoreRefusalsKeepTheirCodes) {
  Fbb stale_builder;
  const auto *stale = LinkErrorOf(
      stale_builder,
      core::ErrorDTO{"program_halt_release_stale", "stale", {{"reason", "program_halt_release_stale"}}});
  EXPECT_EQ(stale->code()->str(), "program_halt_release_stale");
  EXPECT_EQ(stale->message()->str(), "stale");
  EXPECT_EQ(TextDetails(*stale), (std::map<std::string, std::string>{{"reason", "program_halt_release_stale"}}));
  EXPECT_EQ(stale->producer()->str(), "kernel");
  Fbb rejected_builder;
  const auto *rejected = LinkErrorOf(rejected_builder, core::ErrorDTO{"stop_rejected", "no", {}});
  EXPECT_EQ(rejected->code()->str(), "stop_rejected");
  EXPECT_EQ(rejected->producer()->str(), "kernel");
  EXPECT_TRUE(TextDetails(*rejected).empty());
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail
