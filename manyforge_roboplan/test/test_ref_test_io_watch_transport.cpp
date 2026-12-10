// S2.8: reference tests of manyforge_program_runner/tests/test_io_watch_transport.py
// (PHASE0-TEST-INVENTORY.md, area "Request sending"; every test CHANGED-BY
// D8/D10): the watch commands are kept, their matches are pushed over the
// kept link, and the registration exchange is re-expressed on the I/O device
// element. The engine's request is a typed L1 frame (l1.fbs) whose body
// carries today's command; the host hands that command table to its typed
// decoder (DecodeCommand), as EngineHostPort::Run does. Each test builds the
// body the engine sends (manyforge_program_engine node_actions.cpp,
// ReadInputAction and WaitForInputAction). The engine's half (what the node
// sends and how it takes the answer) is
// manyforge_program_engine/test/test_ref_test_io_watch_transport.cpp. The
// element's registration, its pushed match and the release ordering are
// test_execution_host_engine_elements.cpp `Bench`.

#include "execution_host_commands.hpp"
#include "execution_host_engine_elements.hpp"
#include "execution_host_typed_values.hpp"

#include <flatbuffers/flatbuffers.h>
#include <gtest/gtest.h>
#include <manyforge_link_schema/error_details_generated.h>
#include <manyforge_link_schema/execution_command_generated.h>
#include <manyforge_link_schema/l1_generated.h>
#include <manyforge_link_schema/l1_values_generated.h>
#include <manyforge_private_stream/engine_link.hpp>

#include <functional>
#include <map>
#include <optional>
#include <string>

namespace manyforge::roboplan_backend::host_detail {
namespace {

using Fbb = flatbuffers::FlatBufferBuilder;
using flatbuffers::Offset;

const std::string kBinding = "sha256:" + std::string(64U, 'a');

[[nodiscard]] Offset<link::SignalReference> Signal(Fbb &b) {
  const auto component = b.CreateString("cell_io");
  const auto name = b.CreateString("part_present");
  return link::CreateSignalReference(b, component, name);
}

[[nodiscard]] Offset<link::RequestAttribution> InternalAttribution(Fbb &b) {
  return link::CreateRequestAttribution(b, link::AttributionAssurance::unverified, 0,
                                        link::AttributionTransport::internal);
}

/// The engine's `io_signal` read of its signal (ReadInputAction).
[[nodiscard]] Offset<link::QueryTargetCommand> SignalRead(Fbb &b) {
  const auto binding = b.CreateString(kBinding);
  const auto signal = Signal(b);
  const auto query = link::CreateIoSignalQuery(b, link::TargetObservationQuerySchema::v3, binding, signal);
  return link::CreateQueryTargetCommand(b, link::TargetObservationQuery::io_signal, query.Union());
}

/// The engine's `register_io_watch` body (WaitForInputAction::Begin), the
/// internal attribution added by its event loop (event_loop.cpp
/// `AddHostAttribution`).
[[nodiscard]] Offset<link::RegisterIoWatchMembers> EngineWatch(Fbb &b) {
  const auto binding = b.CreateString(kBinding);
  const auto node = b.CreateString("wait");
  const auto signal = Signal(b);
  const auto condition = link::CreateIoWatchCondition(b, link::IoWatchConditionKind::level, true);
  const auto request = link::CreateIoWatchRequest(b, link::IoWatchRequestSchema::v4, binding, 5U, 1U, node, 1U,
                                                  signal, condition, link::WatchTrigger::level);
  const auto attribution = InternalAttribution(b);
  return link::CreateRegisterIoWatchMembers(b, attribution, request);
}

/// `type`'s body as built by `body`, through the host's typed decoder.
[[nodiscard]] Command Decode(const link::Command type, const std::function<Offset<void>(Fbb &)> &body) {
  Fbb b;
  b.Finish(body(b));
  return DecodeCommand(type, flatbuffers::GetRoot<flatbuffers::Table>(b.GetBufferPointer()));
}

/// Whether an `io_query_target` request frame carrying `read` verifies as
/// L1 (the router refuses one that does not, before any element).
[[nodiscard]] bool ReadFrameVerifies(const std::function<Offset<link::QueryTargetCommand>(Fbb &)> &read) {
  Fbb b;
  const auto members = link::CreateIoQueryTargetMembers(b, read(b));
  const auto element = link::CreateElement(b, b.CreateString("cell_io"));
  const auto node = link::CreateNodeAddress(b, 1U, b.CreateString("read"));
  const auto frame = link::CreateL1RequestFrame(b, 10U, 1U, node, element, link::L1Request::io_query_target,
                                                members.Union());
  b.Finish(link::CreateL1Frame(b, link::L1Message::request, frame.Union()), link::L1FrameIdentifier());
  flatbuffers::Verifier verifier(b.GetBufferPointer(), b.GetSize());
  return link::VerifyL1FrameBuffer(verifier);
}

// CHANGED-BY D8/D10 test_io_watch_transport.py::test_query_requires_a_signal_only_for_io_signal:
// an I/O signal query needs its signal (the schema's required member: a
// frame without it is no L1 frame); a gripper status query is no signal
// query (its typed table has no signal, it names its target).
TEST(IoWatchTransportReference, QueryRequiresASignalOnlyForIoSignal) {
  // The engine's read reaches today's `query_target` as its signal query.
  EXPECT_TRUE(ReadFrameVerifies(SignalRead));
  std::optional<Command> decoded;
  EXPECT_NO_THROW(decoded.emplace(
      Decode(link::Command::query_target, [](Fbb &b) { return SignalRead(b).Union(); })));
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->kind, CommandKind::kQueryTarget);
  ASSERT_TRUE(decoded->target_query.has_value());
  ASSERT_TRUE(decoded->target_query->signal.has_value());
  EXPECT_EQ(decoded->target_query->signal->signal_name, "part_present");
  // The same read without its signal.
  EXPECT_FALSE(ReadFrameVerifies([](Fbb &b) {
    const auto binding = b.CreateString(kBinding);
    const auto start = b.StartTable();
    b.AddOffset(link::IoSignalQuery::VT_PROGRAM_BINDING_ID, binding);
    const Offset<link::IoSignalQuery> query(b.EndTable(start));
    return link::CreateQueryTargetCommand(b, link::TargetObservationQuery::io_signal, query.Union());
  }));
  // A gripper status query decodes without a signal.
  std::optional<Command> status;
  EXPECT_NO_THROW(status.emplace(Decode(link::Command::query_target, [](Fbb &b) {
    const auto binding = b.CreateString(kBinding);
    const auto target = link::CreateTargetReference(b, b.CreateString("gripper"), b.CreateString("fingers"));
    const auto query = link::CreateGripperStatusQuery(b, link::TargetObservationQuerySchema::v3, binding, target);
    return link::CreateQueryTargetCommand(b, link::TargetObservationQuery::gripper_status, query.Union()).Union();
  })));
  ASSERT_TRUE(status.has_value());
  ASSERT_TRUE(status->target_query.has_value());
  EXPECT_FALSE(status->target_query->signal.has_value());
}

// CHANGED-BY D8/D10 test_io_watch_transport.py::test_watch_commands_send_the_request_and_the_exact_token:
// the engine's registration reaches the Kernel as `register_io_watch` with
// its request and attribution (the element copies both into today's
// command, EngineElements::RegisterIoWatch).
TEST(IoWatchTransportReference, WatchCommandsSendTheRequest) {
  Fbb engine;
  engine.Finish(EngineWatch(engine));
  const auto &members = *flatbuffers::GetRoot<link::RegisterIoWatchMembers>(engine.GetBufferPointer());
  std::optional<Command> decoded;
  EXPECT_NO_THROW(decoded.emplace(Decode(link::Command::register_io_watch, [&members](Fbb &b) {
    const auto attribution = InternalAttribution(b);
    const auto *request = members.request();
    const auto binding = b.CreateString(request->program_binding_id());
    const auto node = b.CreateString(request->node_instance_id());
    const auto signal = link::CreateSignalReference(b, b.CreateString(request->signal()->component_id()),
                                                    b.CreateString(request->signal()->signal_name()));
    const auto condition =
        link::CreateIoWatchCondition(b, request->condition()->kind(), request->condition()->expected_value());
    const auto copied = link::CreateIoWatchRequest(b, request->schema_version(), binding, request->claim_generation(),
                                                   request->program_run_id(), node, request->node_attempt_id(),
                                                   signal, condition, request->trigger());
    return link::CreateRegisterIoWatchCommand(b, attribution, copied).Union();
  })));
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->kind, CommandKind::kRegisterIoWatch);
  ASSERT_TRUE(decoded->io_watch_request.has_value());
  EXPECT_TRUE(decoded->io_watch_request->expected_value);
}

// CHANGED-BY D8/D10 test_io_watch_transport.py::test_host_error_envelopes_keep_their_code_and_reason
// (register, read and release alike): the host's refusal becomes the
// engine's typed LinkError with its code, reason and the Kernel as producer
// (the host's writer with the host receiver's producer, as the element
// answers a refusal).
TEST(IoWatchTransportReference, HostErrorEnvelopesKeepTheirCodeAndReason) {
  Fbb b;
  b.Finish(typed_values::WriteLinkError(
      b,
      core::ErrorDTO{"stale_generation", "I/O signal identity is no longer current",
                     {{"reason", "io_watch_generation_stale"}}},
      engine_link::kExecutionHostReceiver.producer));
  const auto *error = flatbuffers::GetRoot<link::LinkError>(b.GetBufferPointer());
  EXPECT_EQ(error->code()->str(), "stale_generation");
  EXPECT_EQ(error->message()->str(), "I/O signal identity is no longer current");
  std::map<std::string, std::string> details;
  if (const auto *fallback = error->details_as_fallback(); fallback != nullptr && fallback->rest_members() != nullptr)
    for (const auto *entry : *fallback->rest_members()) details[entry->key()->str()] = entry->value()->str();
  EXPECT_EQ(details, (std::map<std::string, std::string>{{"reason", "io_watch_generation_stale"}}));
  EXPECT_EQ(error->producer()->str(), "kernel");
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail
