// S2.8: reference tests of manyforge_behavior/tests/test_io_signal_nodes.py
// ported to the engine's I/O node actions (S2.3; node_actions.cpp
// ReadInputAction, WaitForInputAction). Each keeps its reference's expected
// result; the mechanism words drop (the watch port, its reads and tokens:
// the watch is one request matched at the source and pushed, D8). A fake
// link answers by hand; Program time is set by the test; no sleep.

#include "node_action_test_support.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue Signal() { return Obj({{"component_id", Text("plc")}, {"signal_name", Text("di1")}}); }

[[nodiscard]] const CanonicalValue &M(const OutgoingRequest &request, const std::string_view name) {
  return Member(request.members, name);
}

/// The host's I/O observation for the query `request` sent: it echoes the
/// query (production_ports.py checks the echo) and carries the value.
[[nodiscard]] CanonicalValue::Object Observed(const OutgoingRequest &request, const CanonicalValue &value,
                                              const std::string &quality) {
  CanonicalValue::Object observation;
  for (const auto &[name, member] : Member(request.members, "query").as_object())
    observation.emplace_back(name, name == "schema_version" ? Text("manyforge.target_observation.v3") : member);
  observation.emplace_back("value", Obj({{"value", value}, {"quality", Text(quality)}}));
  return {{"target_observation", CanonicalValue(std::move(observation))}};
}

/// A receiver's typed refusal with its details.
[[nodiscard]] RunEvent RefusalWith(const RequestRef ref, std::string code, CanonicalValue::Object details) {
  el::Result result;
  result.request_id = ref.request_id;
  result.outcome = el::LinkError{std::move(code), "refused", std::move(details), "kernel"};
  return LinkFrame{ref.link, result};
}

[[nodiscard]] CanonicalValue::Object WaitParameters(const std::optional<double> timeout_s = std::nullopt) {
  CanonicalValue::Object parameters{{"signal", Signal()}, {"expected_value", Flag(true)}};
  if (timeout_s.has_value())
    parameters.emplace_back("timeout_s", Num(*timeout_s));
  return parameters;
}

[[nodiscard]] CanonicalValue::Object Token(const std::string &id) { return {{"registration", Text(id)}}; }

[[nodiscard]] bool Written(const ValueStore &store, const std::string &key) {
  return std::holds_alternative<CanonicalValue>(store.Read(key));
}

// --- Catalog kinds ---

// KEEP-AS-REFERENCE test_io_signal_nodes.py::test_reads_waits_and_outputs_are_executable:
// the reads, the wait and the output are leaf kinds the engine runs, and a
// wait's `timeout_s` is optional: without it the wait has no deadline.
TEST(IoSignalReference, ReadsWaitsAndOutputsAreExecutable) {
  for (const std::string_view kind : {"io.get_input", "io.check_input", "io.wait_for_input", "io.set_output"})
    EXPECT_TRUE(NodeActionFactory::ClassOf(kind).has_value()) << kind;
  Rig rig;
  auto action = rig.Make("io.wait_for_input", WaitParameters());
  auto context = rig.Context();
  const LeafStep waiting = action->Enter(context);
  ASSERT_TRUE(waiting.running());
  EXPECT_FALSE(waiting.wait()->deadline().has_value());
}

// --- get_input / check_input ---

// KEEP-AS-REFERENCE test_io_signal_nodes.py::test_non_fresh_quality_fails_and_is_never_false
// (both kinds, the four qualities): io_input_unavailable naming the signal
// and the quality; no value is written.
TEST(IoSignalReference, NonFreshQualityFailsAndIsNeverFalse) {
  for (const std::string &node_id : std::vector<std::string>{"io.get_input", "io.check_input"}) {
    for (const std::string &quality : std::vector<std::string>{"missing", "stale", "invalid", "unavailable"}) {
      Rig rig({Key("part", "bool")});
      CanonicalValue::Object parameters{{"signal", Signal()}};
      if (node_id == "io.get_input")
        parameters.emplace_back("output_key", Text("part"));
      else
        parameters.emplace_back("expected_value", Flag(false));
      auto action = rig.Make(node_id, std::move(parameters));
      auto context = rig.Context();
      ASSERT_TRUE(action->Enter(context).running());
      // A stale reading keeps its last value for diagnosis; it is never a read.
      const CanonicalValue value = quality == "stale" ? Flag(false) : CanonicalValue();
      const LeafStep failed = action->Resume(context, ResultOf(context.LastRef(), Observed(context.Last(), value, quality)));
      ASSERT_TRUE(failed.failed()) << node_id << " " << quality;
      EXPECT_EQ(failed.failure()->code, "io_input_unavailable");
      EXPECT_EQ(Member(failed.failure()->details, "reason"), Text("io_input_unavailable"));
      EXPECT_EQ(Member(Member(failed.failure()->details, "reference").as_object(), "signal_name"), Text("di1"));
      EXPECT_NE(failed.failure()->message.find(quality), std::string::npos);
      EXPECT_FALSE(Written(*rig.store, "part"));
    }
  }
}

// KEEP-AS-REFERENCE test_io_signal_nodes.py::test_uninstalled_signal_service_fails_with_its_reason:
// the I/O element's typed refusal is the node's code.
TEST(IoSignalReference, UninstalledSignalServiceFailsWithItsReason) {
  Rig rig({Key("part", "bool")});
  auto action = rig.Make("io.get_input", {{"signal", Signal()}, {"output_key", Text("part")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = action->Resume(context, RefusalOf(context.LastRef(), "io_signal_service_unavailable"));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "io_signal_service_unavailable");
}

// KEEP-AS-REFERENCE test_io_signal_nodes.py::test_a_transport_failure_is_not_turned_into_an_input_value:
// a lost connection is the node's `unknown` failure (OD-405), never a value.
TEST(IoSignalReference, ATransportFailureIsNotTurnedIntoAnInputValue) {
  Rig rig({Key("part", "bool")});
  auto action = rig.Make("io.get_input", {{"signal", Signal()}, {"output_key", Text("part")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = action->Resume(context, LinkLost{LinkId::kExecutionHost, nullptr});
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(Member(failed.failure()->details, "outcome"), Text("unknown"));
  EXPECT_FALSE(Written(*rig.store, "part"));
  EXPECT_EQ(context.sent.size(), 1U);
}

// --- The watch (io.wait_for_input) ---

// KEEP-AS-REFERENCE test_io_signal_nodes.py::test_host_released_watch_fails_the_attempt;
// KEEP-AS-REFERENCE test_io_signal_nodes.py::test_actual_released_reply_fails_the_wait_with_io_watch_released
// (the host's `released` result: the watch is gone at the host, nothing
// more to release).
TEST(IoSignalReference, HostReleasedWatchFailsTheAttempt) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input", WaitParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef watch = context.LastRef();
  ASSERT_TRUE(action->Resume(context, AcceptedOf(watch, Token("1"))).running());
  const LeafStep failed = action->Resume(context, ResultOf(watch, {{"state", Text("released")}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "io_watch_released");
}

// KEEP-AS-REFERENCE test_io_signal_nodes.py::test_a_host_refused_registration_sends_no_scope_release:
// the host's refusal keeps its code and details; nothing else is sent.
TEST(IoSignalReference, AHostRefusedRegistrationSendsNoScopeRelease) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input", WaitParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = action->Resume(
      context, RefusalWith(context.LastRef(), "stale_generation", {{"reason", Text("io_watch_generation_stale")}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "stale_generation");
  EXPECT_EQ(failed.failure()->details,
            (CanonicalValue::Object{{"reason", Text("io_watch_generation_stale")}}));
  EXPECT_EQ(context.sent.size(), 1U);
  EXPECT_TRUE(rig.after.requests.empty());
}

// KEEP-AS-REFERENCE test_io_signal_nodes.py::test_wait_pending_then_matched_succeeds_and_releases_once:
// one watch, pending until its pushed match, released once after the result.
TEST(IoSignalReference, WaitPendingThenMatchedSucceedsAndReleasesOnce) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input", WaitParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef watch = context.LastRef();
  ASSERT_TRUE(action->Resume(context, AcceptedOf(watch, Token("1"))).running());
  for (int i = 0; i < 5; ++i) {
    context.now += kSecond;
    ASSERT_TRUE(action->Resume(context, DeadlineReached{context.now}).running());
  }
  EXPECT_TRUE(action->Resume(context, FactOf(watch, std::string(el::kFactWatchMatched))).succeeded());
  EXPECT_EQ(context.sent.size(), 1U);  // one registration
  ASSERT_EQ(rig.after.requests.size(), 1U);
  EXPECT_EQ(rig.after.requests[0].command, "release_io_watch");
  EXPECT_EQ(Member(rig.after.requests[0].members, "registration"), Text("1"));
}

// KEEP-AS-REFERENCE test_io_signal_nodes.py::test_wait_without_timeout_waits_indefinitely.
TEST(IoSignalReference, WaitWithoutTimeoutWaitsIndefinitely) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input", WaitParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  for (int i = 0; i < 50; ++i) {
    context.now += 3600 * kSecond;
    const LeafStep step = action->Resume(context, DeadlineReached{context.now});
    ASSERT_TRUE(step.running());
    EXPECT_FALSE(step.wait()->deadline().has_value());
  }
  EXPECT_EQ(context.sent.size(), 1U);
  EXPECT_TRUE(rig.after.requests.empty());
}

// KEEP-AS-REFERENCE test_io_signal_nodes.py::test_authored_timeout_fails_and_releases_the_exact_watch:
// a Halt leaves Program time standing (OD-423: the watch is registered again
// at the resume); after `timeout_s` of Program time the exact watch is
// released and the node fails io_wait_timeout.
TEST(IoSignalReference, AuthoredTimeoutFailsAndReleasesTheExactWatch) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input", WaitParameters(2.0));
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_TRUE(action->Resume(context, AcceptedOf(context.LastRef(), Token("1"))).running());
  // A Halt: 60 s pass while Program time stands still (context.now stays 0).
  ASSERT_TRUE(action->ResumeAfterHalt(context).running());
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "register_io_watch");
  const RequestRef second = context.LastRef();
  ASSERT_TRUE(action->Resume(context, AcceptedOf(second, Token("2"))).running());
  context.now = 2 * kSecond;
  ASSERT_TRUE(action->Resume(context, DeadlineReached{2 * kSecond}).running());
  EXPECT_EQ(context.Last().command, "release_io_watch");
  EXPECT_EQ(Member(context.Last().members, "registration"), Text("2"));
  const LeafStep failed = action->Resume(context, ResultOf(second, {{"state", Text("released")}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "io_wait_timeout");
}

// KEEP-AS-REFERENCE test_io_signal_nodes.py::test_owner_failures_fail_the_node_and_release
// (both cases): a refused registration fails with its code and releases
// nothing; a watch the host released fails io_watch_released.
TEST(IoSignalReference, OwnerFailuresFailTheNodeAndRelease) {
  {
    Rig rig;
    auto action = rig.Make("io.wait_for_input", WaitParameters());
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const LeafStep failed = action->Resume(context, RefusalOf(context.LastRef(), "io_signal_unbound"));
    ASSERT_TRUE(failed.failed());
    EXPECT_EQ(failed.failure()->code, "io_signal_unbound");
    EXPECT_EQ(context.sent.size(), 1U);
    EXPECT_TRUE(rig.after.requests.empty());
  }
  {
    Rig rig;
    auto action = rig.Make("io.wait_for_input", WaitParameters());
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const RequestRef watch = context.LastRef();
    ASSERT_TRUE(action->Resume(context, AcceptedOf(watch, Token("1"))).running());
    const LeafStep failed = action->Resume(context, ResultOf(watch, {{"state", Text("released")}}));
    ASSERT_TRUE(failed.failed());
    EXPECT_EQ(failed.failure()->code, "io_watch_released");
  }
}

// KEEP-AS-REFERENCE test_io_signal_nodes.py::test_stop_reset_or_preemption_releases_and_reports_interrupted:
// ended early, the exact watch is released and the node is interrupted;
// the next attempt registers a new watch.
TEST(IoSignalReference, StopResetOrPreemptionReleasesAndReportsInterrupted) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input", WaitParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef watch = context.LastRef();
  ASSERT_TRUE(action->Resume(context, AcceptedOf(watch, Token("1"))).running());
  ASSERT_FALSE(action->End(context).ended());
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "release_io_watch");
  EXPECT_EQ(Member(context.Last().members, "registration"), Text("1"));
  EXPECT_TRUE(action->Resume(context, ResultOf(watch, {{"state", Text("released")}})).interrupted());
  auto again = rig.Again();
  auto next = rig.Context();
  ASSERT_TRUE(again->Enter(next).running());
  ASSERT_EQ(next.sent.size(), 1U);
  EXPECT_EQ(next.Last().command, "register_io_watch");
  EXPECT_EQ(Member(M(next.Last(), "request").as_object(), "node_attempt_id"), Int(2));
}

// KEEP-AS-REFERENCE test_io_signal_nodes.py::test_a_match_returned_after_the_deadline_times_out_and_releases
// (the deadline taken first): a match crossing the timeout's release does
// not make a late success.
TEST(IoSignalReference, AMatchReturnedAfterTheDeadlineTimesOutAndReleases) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input", WaitParameters(1.0));
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef watch = context.LastRef();
  ASSERT_TRUE(action->Resume(context, AcceptedOf(watch, Token("1"))).running());
  context.now = kSecond + kSecond / 2;
  ASSERT_TRUE(action->Resume(context, DeadlineReached{kSecond}).running());
  EXPECT_EQ(context.Last().command, "release_io_watch");
  ASSERT_TRUE(action->Resume(context, FactOf(watch, std::string(el::kFactWatchMatched))).running());
  const LeafStep failed = action->Resume(context, ResultOf(watch, {{"state", Text("released")}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "io_wait_timeout");
  EXPECT_EQ(context.sent.size(), 2U);  // one release
  EXPECT_TRUE(rig.after.requests.empty());
}

// KEEP-AS-REFERENCE test_io_signal_nodes.py::test_a_match_returned_after_the_deadline_times_out_and_releases
// (the match taken first): a match the leaf sees when Program time is past
// `timeout_s`, before its deadline event (the run dispatches frames before
// due deadlines in one tick), still times out and releases.
TEST(IoSignalReference, AMatchSeenPastTheDeadlineBeforeItsDeadlineEventTimesOut) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input", WaitParameters(1.0));
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef watch = context.LastRef();
  ASSERT_TRUE(action->Resume(context, AcceptedOf(watch, Token("1"))).running());
  context.now = kSecond + kSecond / 2;
  const LeafStep late = action->Resume(context, FactOf(watch, std::string(el::kFactWatchMatched)));
  EXPECT_FALSE(late.succeeded());
  ASSERT_TRUE(late.failed());  // the reference's FAILURE on that tick
  EXPECT_EQ(late.failure()->code, "io_wait_timeout");
  // Released once, after the result (bookkeeping).
  std::size_t releases = 0U;
  for (const auto &[ref, request] : context.sent)
    releases += request.command == "release_io_watch";
  for (const auto &request : rig.after.requests)
    releases += request.command == "release_io_watch";
  EXPECT_EQ(releases, 1U);
}

// KEEP-AS-REFERENCE test_io_signal_nodes.py::test_a_halt_during_the_call_does_not_count_toward_the_deadline:
// a match after a Halt (Program time stood still) succeeds.
TEST(IoSignalReference, AHaltDuringTheCallDoesNotCountTowardTheDeadline) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input", WaitParameters(1.0));
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_TRUE(action->Resume(context, AcceptedOf(context.LastRef(), Token("1"))).running());
  // The Halt: 60 s pass while Program time stands still; the watch is
  // registered again at the resume (OD-423).
  ASSERT_TRUE(action->ResumeAfterHalt(context).running());
  const RequestRef second = context.LastRef();
  EXPECT_TRUE(action->Resume(context, FactOf(second, std::string(el::kFactWatchMatched))).succeeded());
}

// OD-423 (E4): an operator Stop holds the wait without ending it; with
// `timeout_while_held` pause (the default) the held time is left out of
// `timeout_s`, which still bounds the unheld wait.
TEST(IoSignalReference, OperatorStopHoldDoesNotTurnIntoATimeoutFailure) {
  for (const bool authored : {false, true}) {
    Rig rig;
    CanonicalValue::Object parameters = WaitParameters(1.0);
    if (authored)
      parameters.emplace_back("timeout_while_held", Text("pause"));
    auto action = rig.Make("io.wait_for_input", std::move(parameters));
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const RequestRef watch = context.LastRef();
    ASSERT_TRUE(action->Resume(context, AcceptedOf(watch, Token("1"))).running());
    rig.held.held = 5 * kSecond;  // held well past the 1 s timeout
    context.now = 5 * kSecond + kSecond / 2;
    const LeafStep still = action->Resume(context, DeadlineReached{kSecond});
    ASSERT_TRUE(still.running()) << authored;
    EXPECT_EQ(*still.wait()->deadline(), 6 * kSecond) << authored;
    EXPECT_EQ(context.sent.size(), 1U) << authored;  // the watch is kept
    context.now = 6 * kSecond;  // 1 s of unheld waiting
    ASSERT_TRUE(action->Resume(context, DeadlineReached{6 * kSecond}).running()) << authored;
    EXPECT_EQ(context.Last().command, "release_io_watch");
    const LeafStep failed = action->Resume(context, ResultOf(watch, {{"state", Text("released")}}));
    ASSERT_TRUE(failed.failed()) << authored;
    EXPECT_EQ(failed.failure()->code, "io_wait_timeout");
  }
}

// OD-423 (E4): with `timeout_while_held` count the held time counts toward
// `timeout_s`; a match seen after it ran out is late.
TEST(IoSignalReference, CountModeCountsOperatorStopHeldTime) {
  {
    Rig rig;
    CanonicalValue::Object parameters = WaitParameters(1.0);
    parameters.emplace_back("timeout_while_held", Text("count"));
    auto action = rig.Make("io.wait_for_input", std::move(parameters));
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const RequestRef watch = context.LastRef();
    ASSERT_TRUE(action->Resume(context, AcceptedOf(watch, Token("1"))).running());
    rig.held.held = 5 * kSecond;
    context.now = 5 * kSecond;
    ASSERT_TRUE(action->Resume(context, DeadlineReached{kSecond}).running());
    EXPECT_EQ(context.Last().command, "release_io_watch");
    const LeafStep failed = action->Resume(context, ResultOf(watch, {{"state", Text("released")}}));
    ASSERT_TRUE(failed.failed());
    EXPECT_EQ(failed.failure()->code, "io_wait_timeout");
  }
  {
    Rig rig;
    CanonicalValue::Object parameters = WaitParameters(1.0);
    parameters.emplace_back("timeout_while_held", Text("count"));
    auto action = rig.Make("io.wait_for_input", std::move(parameters));
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const RequestRef watch = context.LastRef();
    ASSERT_TRUE(action->Resume(context, AcceptedOf(watch, Token("1"))).running());
    rig.held.held = kSecond;
    context.now = kSecond + kSecond / 2;
    const LeafStep late = action->Resume(context, FactOf(watch, std::string(el::kFactWatchMatched)));
    ASSERT_TRUE(late.failed());
    EXPECT_EQ(late.failure()->code, "io_wait_timeout");
  }
}

// KEEP-AS-REFERENCE test_io_signal_nodes.py::test_actual_stale_generation_refusal_fails_the_wait_with_its_reason:
// the host refuses a watch whose signal identity is no longer current
// (code `stale_generation`, reason `io_watch_generation_stale`,
// io_signal_subsystem.cpp `stale`); the wait fails with the reason.
TEST(IoSignalReference, ActualStaleGenerationRefusalFailsTheWaitWithItsReason) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input", WaitParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef watch = context.LastRef();
  ASSERT_TRUE(action->Resume(context, AcceptedOf(watch, Token("1"))).running());
  const LeafStep failed = action->Resume(
      context, RefusalWith(watch, "stale_generation", {{"reason", Text("io_watch_generation_stale")}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "io_watch_generation_stale");
}

// CHANGED-BY D8 test_io_signal_nodes.py::test_watch_port_refuses_an_edge_condition:
// an edge condition is accepted and registered; a trigger that is neither
// level nor edge is refused before any request.
TEST(IoSignalReference, WatchPortAcceptsAnEdgeCondition) {
  {
    Rig rig;
    CanonicalValue::Object parameters = WaitParameters();
    parameters.emplace_back("edge", Text("edge"));
    auto action = rig.Make("io.wait_for_input", std::move(parameters));
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(Member(M(context.Last(), "request").as_object(), "trigger"), Text("edge"));
  }
  {
    Rig rig;
    CanonicalValue::Object parameters = WaitParameters();
    parameters.emplace_back("edge", Text("falling"));
    auto action = rig.Make("io.wait_for_input", std::move(parameters));
    auto context = rig.Context();
    const LeafStep refused = action->Enter(context);
    ASSERT_TRUE(refused.failed());
    EXPECT_EQ(refused.failure()->code, "io_watch_condition_unsupported");
    EXPECT_TRUE(context.sent.empty());
  }
}

// CHANGED-BY D8/E6 test_io_signal_nodes.py::test_watch_registers_exact_attempt_reads_and_releases_the_exact_token:
// the registration names the exact attempt; the match is pushed (no read);
// the exact token is released once.
TEST(IoSignalReference, WatchRegistersTheExactAttemptAndReleasesTheExactToken) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input", WaitParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "register_io_watch");
  const auto &request = M(context.Last(), "request").as_object();
  EXPECT_EQ(Member(request, "schema_version"), Text("manyforge.io_watch_request.v4"));
  EXPECT_EQ(Member(request, "program_binding_id"), Text("binding-1"));
  EXPECT_EQ(Member(request, "claim_generation"), Int(3));
  EXPECT_EQ(Member(request, "program_run_id"), Int(7));
  EXPECT_EQ(Member(request, "node_instance_id"), Text("n1"));
  EXPECT_EQ(Member(request, "node_attempt_id"), Int(1));
  EXPECT_EQ(Member(request, "signal"), Signal());
  EXPECT_EQ(Member(request, "condition"), Obj({{"kind", Text("level")}, {"expected_value", Flag(true)}}));
  EXPECT_EQ(Member(request, "trigger"), Text("level"));
  const RequestRef watch = context.LastRef();
  ASSERT_TRUE(action->Resume(context, AcceptedOf(watch, Token("1"))).running());
  EXPECT_TRUE(action->Resume(context, FactOf(watch, std::string(el::kFactWatchMatched))).succeeded());
  ASSERT_EQ(rig.after.requests.size(), 1U);
  EXPECT_EQ(Member(rig.after.requests[0].members, "registration"), Text("1"));
}

}  // namespace
}  // namespace manyforge::program_engine::test
