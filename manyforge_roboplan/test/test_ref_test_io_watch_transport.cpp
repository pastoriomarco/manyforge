// S2.8: reference tests of manyforge_program_runner/tests/test_io_watch_transport.py
// (PHASE0-TEST-INVENTORY.md, area "Request sending"; every test CHANGED-BY
// D8/D10): the watch commands are kept, their matches are pushed over the
// kept link, and the registration exchange is re-expressed on the I/O device
// element. The host turns the engine's request into today's Kernel command
// (engine_elements::TodayCommandText) and decodes it (DecodeCommand), as
// EngineHostPort::Run does; each test hands it the members the engine sends
// (manyforge_program_engine node_actions.cpp, ReadInputAction and
// WaitForInputAction). The engine's half (what the node sends and how it
// takes the answer) is
// manyforge_program_engine/test/test_ref_test_io_watch_transport.cpp. The
// element's registration, its pushed match and the release ordering are
// test_execution_host_engine_elements.cpp `Bench` (requests 143, 144, 193).

#include "execution_host_commands.hpp"
#include "execution_host_engine_elements.hpp"

#include <gtest/gtest.h>

#include <optional>
#include <stdexcept>
#include <string>

namespace manyforge::roboplan_backend::host_detail {
namespace {

using Object = CanonicalValue::Object;
namespace el = ::manyforge::engine_link;

const std::string kBinding = "sha256:" + std::string(64U, 'a');

[[nodiscard]] CanonicalValue Signal() {
  return CanonicalValue(Object{{"component_id", CanonicalValue("cell_io")},
                               {"signal_name", CanonicalValue("part_present")}});
}

[[nodiscard]] Object EngineQuery(const bool with_signal, const std::string &kind = "io_signal") {
  Object query{{"schema_version", CanonicalValue("manyforge.target_observation_query.v3")},
               {"program_binding_id", CanonicalValue(kBinding)},
               {"kind", CanonicalValue(kind)}};
  if (with_signal)
    query.emplace_back("signal", Signal());
  else
    query.emplace_back("signal", CanonicalValue(nullptr));
  return {{"query", CanonicalValue(std::move(query))}};
}

/// The engine's `register_io_watch` members (WaitForInputAction::Begin).
[[nodiscard]] Object EngineWatch() {
  return {{"request",
           CanonicalValue(Object{{"schema_version", CanonicalValue("manyforge.io_watch_request.v4")},
                                 {"program_binding_id", CanonicalValue(kBinding)},
                                 {"claim_generation", CanonicalValue(5.0)},
                                 {"program_run_id", CanonicalValue(1.0)},
                                 {"node_instance_id", CanonicalValue("wait")},
                                 {"node_attempt_id", CanonicalValue(1.0)},
                                 {"signal", Signal()},
                                 {"condition", CanonicalValue(Object{{"kind", CanonicalValue("level")},
                                                                     {"expected_value", CanonicalValue(true)}})},
                                 {"trigger", CanonicalValue("level")}})},
          // Added by the engine's event loop (event_loop.cpp `AddHostAttribution`).
          {"attribution", CanonicalValue(Object{{"assurance", CanonicalValue("unverified")},
                                                {"principal_id", CanonicalValue(nullptr)},
                                                {"transport", CanonicalValue("internal")}})}};
}

[[nodiscard]] Command Decode(const std::string_view command, const Object &members) {
  const auto text = engine_elements::TodayCommandText(command, members);
  if (!text)
    throw std::runtime_error("the members repeat the envelope");
  return DecodeCommand(*text);
}

// CHANGED-BY D8/D10 test_io_watch_transport.py::test_query_requires_a_signal_only_for_io_signal:
// an I/O signal query needs its signal; a gripper status query is no signal
// query.
TEST(IoWatchTransportReference, QueryRequiresASignalOnlyForIoSignal) {
  std::optional<Command> decoded;
  EXPECT_NO_THROW(decoded.emplace(Decode("query_target", EngineQuery(true))));
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->kind, CommandKind::kQueryTarget);
  ASSERT_TRUE(decoded->target_query.has_value());
  EXPECT_TRUE(decoded->target_query->signal.has_value());
  EXPECT_ANY_THROW(static_cast<void>(Decode("query_target", EngineQuery(false))));
  EXPECT_ANY_THROW(static_cast<void>(Decode("query_target", EngineQuery(true, "gripper_status"))));
}

// CHANGED-BY D8/D10 test_io_watch_transport.py::test_watch_commands_send_the_request_and_the_exact_token:
// the engine's registration reaches the Kernel as `register_io_watch` with
// its request (the internal attribution added on the way, as the core did).
TEST(IoWatchTransportReference, WatchCommandsSendTheRequest) {
  std::optional<Command> decoded;
  EXPECT_NO_THROW(decoded.emplace(Decode("register_io_watch", EngineWatch())));
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->kind, CommandKind::kRegisterIoWatch);
  ASSERT_TRUE(decoded->io_watch_request.has_value());
  EXPECT_TRUE(decoded->io_watch_request->expected_value);
}

// CHANGED-BY D8/D10 test_io_watch_transport.py::test_host_error_envelopes_keep_their_code_and_reason
// (register, read and release alike): the host's ErrorResponse (no
// `command`) becomes the engine's refusal with its code, reason and the
// Kernel as producer.
TEST(IoWatchTransportReference, HostErrorEnvelopesKeepTheirCodeAndReason) {
  const auto refused = engine_elements::AnswerOf(CanonicalValue(Object{
      {"api_version", CanonicalValue("manyforge.execution_command_response.v6")},
      {"ok", CanonicalValue(false)},
      {"error", CanonicalValue(Object{{"code", CanonicalValue("stale_generation")},
                                      {"message", CanonicalValue("I/O signal identity is no longer current")},
                                      {"details", CanonicalValue(Object{{"reason", CanonicalValue(
                                                                                       "io_watch_generation_stale")}})}})}}));
  ASSERT_TRUE(std::holds_alternative<el::LinkError>(refused));
  const auto &error = std::get<el::LinkError>(refused);
  EXPECT_EQ(error.code, "stale_generation");
  EXPECT_EQ(error.details, (Object{{"reason", CanonicalValue("io_watch_generation_stale")}}));
  EXPECT_EQ(error.producer, "kernel");
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail
