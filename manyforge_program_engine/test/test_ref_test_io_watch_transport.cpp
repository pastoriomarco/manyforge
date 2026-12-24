// S2.8: reference tests of manyforge_program_runner/tests/test_io_watch_transport.py
// (reference test area "Request sending"; every test CHANGED-BY
// D8/D10), the engine's half: what the I/O nodes send to the I/O device
// element and how they take its answer. The watch commands are kept; the
// match is pushed (F1) over the kept link, so there is no read. The host's
// half (how the request reaches today's Kernel command) is
// manyforge_roboplan/test/test_ref_test_io_watch_transport.cpp. A fake link
// answers by hand; no sleep.

#include "node_action_test_support.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue IoSignal() {
  return Obj({{"component_id", Text("cell_io")}, {"signal_name", Text("part_present")}});
}

[[nodiscard]] CanonicalValue::Object WaitParameters() {
  return {{"signal", IoSignal()}, {"expected_value", Flag(true)}, {"edge", Text("level")}};
}

// CHANGED-BY D8/D10 test_io_watch_transport.py::test_query_requires_a_signal_only_for_io_signal:
// an input read is an `io_signal` query naming its signal; a gripper status
// query names its target and no signal.
TEST(IoWatchTransportReference, QueryRequiresASignalOnlyForIoSignal) {
  Rig rig;
  auto read = rig.Make("io.get_input", {{"signal", IoSignal()}, {"output_key", Text("part")}});
  auto context = rig.Context();
  ASSERT_TRUE(read->Enter(context).running());
  const auto &query = Member(context.Last().members, "query").as_object();
  EXPECT_EQ(Member(query, "kind"), Text("io_signal"));
  EXPECT_EQ(Member(query, "signal"), IoSignal());
  Rig status_rig;
  auto status = status_rig.Make("gripper.check_status", {{"target", Target("gripper", "jaw")},
                                                         {"expected_state", Text("idle")}});
  auto status_context = status_rig.Context();
  ASSERT_TRUE(status->Enter(status_context).running());
  const auto &status_query = Member(status_context.Last().members, "query").as_object();
  EXPECT_EQ(Member(status_query, "kind"), Text("gripper_status"));
  for (const auto &[name, value] : status_query) {
    static_cast<void>(value);
    EXPECT_NE(name, "signal");
  }
}

// CHANGED-BY D8/D10 test_io_watch_transport.py::test_watch_commands_send_the_request_and_the_exact_token:
// the registration is one `register_io_watch` carrying only the attempt's
// request; the release after the match names the exact registration the
// element answered.
TEST(IoWatchTransportReference, WatchCommandsSendTheRequestAndTheExactToken) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input", WaitParameters(), "wait");
  auto context = rig.Context("wait");
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  const SentRequest &register_request = context.Last();
  EXPECT_EQ(register_request.command, "register_io_watch");
  // The command is `{attribution, request}` (RegisterIoWatchCommand,
  // execution_command.fbs:531-534): no Mock lane member.
  ASSERT_EQ(register_request.members.size(), 2U);
  EXPECT_NE(link::json_view::FindMember(register_request.members, "attribution"), nullptr);
  const auto &request = Member(register_request.members, "request").as_object();
  EXPECT_EQ(Member(request, "program_run_id"), Int(7));
  EXPECT_EQ(Member(request, "node_instance_id"), Text("wait"));
  EXPECT_EQ(Member(request, "signal"), IoSignal());
  EXPECT_EQ(Member(Member(request, "condition").as_object(), "expected_value"), Flag(true));
  const CanonicalValue registration =
      Obj({{"catalog_generation", Text("1")},
           {"registration_id", Text("7")},
           {"scope", Obj({{"program_run_id", Int(1)},
                          {"node", Obj({{"node_instance_id", Text("wait")}, {"node_attempt_id", Int(1)}})}})}});
  const RequestRef watch = context.LastRef();
  ASSERT_TRUE(JudgeAct(*action, context, AcceptedOf(context, watch, {{"registration", registration}, {"matched_when_armed", Flag(false)}})).running());
  EXPECT_TRUE(JudgeAct(*action, context, FactOf(watch, "watch_matched", {{"matched_sample", CanonicalValue()}, {"observation", CanonicalValue()}})).succeeded());
  ASSERT_EQ(rig.after.requests.size(), 1U);
  EXPECT_EQ(rig.after.requests[0].command, "release_io_watch");
  // `{attribution, registration}` (ReleaseIoWatchCommand,
  // execution_command.fbs:557-561).
  ASSERT_EQ(rig.after.requests[0].members.size(), 2U);
  EXPECT_NE(link::json_view::FindMember(rig.after.requests[0].members, "attribution"), nullptr);
  EXPECT_EQ(Member(rig.after.requests[0].members, "registration"), registration);
}

// CHANGED-BY D8/D10 test_io_watch_transport.py::test_registration_echo_is_not_compared:
// the registration the element echoes is taken as it is (its scope naming
// another attempt is not compared) and named by the release.
TEST(IoWatchTransportReference, RegistrationEchoIsNotCompared) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input", WaitParameters(), "wait");
  auto context = rig.Context("wait");
  ASSERT_TRUE(action->Enter(context).running());
  const CanonicalValue echoed =
      Obj({{"catalog_generation", Text("1")},
           {"registration_id", Text("7")},
           {"scope", Obj({{"program_run_id", Int(1)},
                          {"node", Obj({{"node_instance_id", Text("wait")}, {"node_attempt_id", Int(2)}})}})}});
  const RequestRef watch = context.LastRef();
  ASSERT_TRUE(JudgeAct(*action, context, AcceptedOf(context, watch, {{"registration", echoed}, {"matched_when_armed", Flag(false)}})).running());
  EXPECT_TRUE(JudgeAct(*action, context, FactOf(watch, "watch_matched", {{"matched_sample", CanonicalValue()}, {"observation", CanonicalValue()}})).succeeded());
  ASSERT_EQ(rig.after.requests.size(), 1U);
  EXPECT_EQ(Member(rig.after.requests[0].members, "registration"), echoed);
}

// CHANGED-BY D8/D10 test_io_watch_transport.py::test_host_error_envelopes_keep_their_code_and_reason
// (the registration; a release is bookkeeping after the result and the read
// is gone): the element's refusal fails the node with its code, reason and
// producer.
TEST(IoWatchTransportReference, HostErrorEnvelopesKeepTheirCodeAndReason) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input", WaitParameters(), "wait");
  auto context = rig.Context("wait");
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep refused = JudgeAct(
      *action, context,
      FrameOf(context.LastRef().link,
              {{"type", Text("result")},
               {"request_id", Int(static_cast<std::int64_t>(context.LastRef().request_id))},
               {"ok", Flag(false)},
               {"error", Obj({{"code", Text("stale_generation")},
                              {"reason", Text("io_watch_generation_stale")},
                              {"details", Obj({})},
                              {"producer", Text("kernel")}})}}));
  ASSERT_TRUE(refused.failed());
  // OD-531 / OD-517 E-1: the wait's own code (the engine's);
  // the host's envelope as its cause: its code, its reason and its producer
  // (a cause carries no details, OD-547 (3)).
  EXPECT_EQ(refused.failure()->code(), "io_wait_refused");
  EXPECT_EQ(refused.failure()->producer(), kEngineProducer);
  const auto *cause = refused.failure()->cause();
  ASSERT_NE(cause, nullptr);
  EXPECT_EQ(cause->code()->string_view(), "stale_generation");
  EXPECT_EQ(cause->reason(), std::optional<ErrorReason>(ErrorReason::io_watch_generation_stale));
  EXPECT_EQ(cause->producer()->string_view(), "kernel");
}

}  // namespace
}  // namespace manyforge::program_engine::test
