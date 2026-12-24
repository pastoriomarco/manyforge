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

[[nodiscard]] const CanonicalValue &M(const SentRequest &request, const std::string_view name) {
  return Member(request.members, name);
}

/// The host's I/O observation for the query `request` sent: it echoes the
/// query (production_ports.py checks the echo) and carries the value
/// (IoSignalTargetObservation; the reading as the host reports it,
/// fixtures/real_producers/l1/query_target_io_fresh.json).
[[nodiscard]] CanonicalValue::Object Observed(const SentRequest &request, const CanonicalValue &value,
                                              const std::string &quality) {
  CanonicalValue::Object observation;
  for (const auto &[name, member] : Member(request.members, "query").as_object())
    observation.emplace_back(name, name == "schema_version" ? Text("manyforge.target_observation.v3") : member);
  observation.emplace_back("evaluated_at_ns", Int(110));
  observation.emplace_back(
      "value", Obj({{"continuity_loss_generation", Text("0")},
                    {"error", CanonicalValue()},
                    {"liveness", Obj({{"mode", Text("periodic")}, {"warning", CanonicalValue()}})},
                    {"quality", Text(quality)},
                    {"receipt_age_ns", Int(10)},
                    {"signal_name", Text("di1")},
                    {"source_epoch", Text("incarnation.fixture")},
                    {"source_id", Text("source.fixture")},
                    {"source_sequence", Text("8")},
                    {"value", value},
                    {"value_type", Text("bool")}}));
  return {{"target_observation", CanonicalValue(std::move(observation))}};
}

[[nodiscard]] CanonicalValue::Object WaitParameters(const std::optional<double> timeout_s = std::nullopt) {
  CanonicalValue::Object parameters{{"signal", Signal()}, {"expected_value", Flag(true)}};
  if (timeout_s.has_value())
    parameters.emplace_back("timeout_s", Num(*timeout_s));
  return parameters;
}

/// The `accepted` of a watch `context`'s attempt registered: the
/// registration `id` names (IoWatchRegistration).
[[nodiscard]] HeldEvent Registered(const FakeContext &context, const RequestRef watch, const std::string &id) {
  const NodeAttempt &attempt = context.attempt();
  return AcceptedOf(
      context, watch,
      {{"registration",
        Obj({{"catalog_generation", Text("1")},
             {"registration_id", Text(id)},
             {"scope", Obj({{"program_run_id", Int(static_cast<std::int64_t>(attempt.program_run_id))},
                            {"node", Obj({{"node_attempt_id", Int(static_cast<std::int64_t>(attempt.node_attempt_id))},
                                          {"node_instance_id", Text(attempt.node_instance_id)}})}})}})},
       {"matched_when_armed", Flag(false)}});
}

/// The watch's result when it was released, not matched
/// (RegisterIoWatchResult): by the engine's `release_io_watch`, or by the
/// host (`cancel`).
[[nodiscard]] CanonicalValue::Object Released(const std::string &by = "release_io_watch") {
  return {{"released_by", Text(by)}, {"outcome", Text("interrupted")}};
}

/// The pushed match of a watch (IoWatchMatch; the sample is the host's).
[[nodiscard]] HeldEvent Matched(const RequestRef watch) {
  return FactOf(watch, "watch_matched", {{"matched_sample", CanonicalValue()}, {"observation", CanonicalValue()}});
}

/// The registration a `release_io_watch` names.
[[nodiscard]] const CanonicalValue &ReleasedId(const SentRequest &release) {
  return Member(Member(release.members, "registration").as_object(), "registration_id");
}

/// The member the typed parameters of `node_id` refuse (OD-493: node
/// parameters are typed by the catalog), empty when they are accepted.
[[nodiscard]] std::string RefusedMember(const std::string &node_id, CanonicalValue::Object parameters) {
  params::Parameters typed;
  const auto problem = params::FromCanonicalValue(*params::KindOf(node_id), Obj(std::move(parameters)), typed);
  return problem.has_value() ? std::string(problem->member) : std::string();
}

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
      const LeafStep failed = JudgeAct(*action, context, ResultOf(context, context.LastRef(), Observed(context.Last(), value, quality)));
      ASSERT_TRUE(failed.failed()) << node_id << " " << quality;
      EXPECT_EQ(failed.failure()->code(), "io_input_unavailable");
      const auto *details = failed.failure()->error().details_as_io_signal();
      ASSERT_NE(details, nullptr);
      ASSERT_NE(details->quality(), nullptr);
      EXPECT_EQ(details->quality()->string_view(), quality);
      ASSERT_NE(details->reference(), nullptr);
      EXPECT_EQ(details->reference()->signal_name()->string_view(), "di1");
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
  const LeafStep failed = JudgeAct(*action, context, RefusalOf(context.LastRef(), "io_signal_service_unavailable"));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "io_signal_service_unavailable");
}

// KEEP-AS-REFERENCE test_io_signal_nodes.py::test_a_transport_failure_is_not_turned_into_an_input_value:
// a lost connection is the node's `unknown` failure (OD-405), never a value.
TEST(IoSignalReference, ATransportFailureIsNotTurnedIntoAnInputValue) {
  Rig rig({Key("part", "bool")});
  auto action = rig.Make("io.get_input", {{"signal", Signal()}, {"output_key", Text("part")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = JudgeAct(*action, context, LinkLost{LinkId::kExecutionHost, nullptr});
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->error().details_as_owner_state()->outcome()->string_view(), "unknown");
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
  ASSERT_TRUE(JudgeAct(*action, context, Registered(context, watch, "1")).running());
  const LeafStep failed = JudgeAct(*action, context, ResultOf(context, watch, Released("cancel")));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "io_watch_released");
}

// KEEP-AS-REFERENCE test_io_signal_nodes.py::test_a_host_refused_registration_sends_no_scope_release:
// the host's refusal keeps its code and details; nothing else is sent.
TEST(IoSignalReference, AHostRefusedRegistrationSendsNoScopeRelease) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input", WaitParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = JudgeAct(
      *action, context,
      RefusalOf(context.LastRef(), "stale_generation", {}, ErrorReason::io_watch_generation_stale));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "io_wait_refused");
  const auto *cause = failed.failure()->error().cause();
  ASSERT_NE(cause, nullptr);
  ASSERT_NE(cause->code(), nullptr);
  EXPECT_EQ(cause->code()->string_view(), "stale_generation");
  EXPECT_EQ(cause->reason(), std::optional<ErrorReason>(ErrorReason::io_watch_generation_stale));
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
  ASSERT_TRUE(JudgeAct(*action, context, Registered(context, watch, "1")).running());
  for (int i = 0; i < 5; ++i) {
    context.now += kSecond;
    ASSERT_TRUE(JudgeAct(*action, context, DeadlineReached{context.now}).running());
  }
  EXPECT_TRUE(JudgeAct(*action, context, Matched(watch)).succeeded());
  EXPECT_EQ(context.sent.size(), 1U);  // one registration
  ASSERT_EQ(rig.after.requests.size(), 1U);
  EXPECT_EQ(rig.after.requests[0].command, "release_io_watch");
  EXPECT_EQ(ReleasedId(rig.after.requests[0]), Text("1"));
}

// KEEP-AS-REFERENCE test_io_signal_nodes.py::test_wait_without_timeout_waits_indefinitely.
TEST(IoSignalReference, WaitWithoutTimeoutWaitsIndefinitely) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input", WaitParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  for (int i = 0; i < 50; ++i) {
    context.now += 3600 * kSecond;
    const LeafStep step = JudgeAct(*action, context, DeadlineReached{context.now});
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
  ASSERT_TRUE(JudgeAct(*action, context, Registered(context, context.LastRef(), "1")).running());
  // A Halt: 60 s pass while Program time stands still (context.now stays 0).
  ASSERT_TRUE(action->ResumeAfterHalt(context).running());
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "register_io_watch");
  const RequestRef second = context.LastRef();
  ASSERT_TRUE(JudgeAct(*action, context, Registered(context, second, "2")).running());
  context.now = 2 * kSecond;
  ASSERT_TRUE(JudgeAct(*action, context, DeadlineReached{2 * kSecond}).running());
  EXPECT_EQ(context.Last().command, "release_io_watch");
  EXPECT_EQ(ReleasedId(context.Last()), Text("2"));
  const LeafStep failed = JudgeAct(*action, context, ResultOf(context, second, Released()));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "io_wait_timeout");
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
    const LeafStep failed = JudgeAct(*action, context, RefusalOf(context.LastRef(), "io_signal_unbound"));
    ASSERT_TRUE(failed.failed());
    // OD-531 / OD-517 E-1: the wait's own code, the host's refusal its cause.
    EXPECT_EQ(failed.failure()->code(), "io_wait_refused");
    ASSERT_NE(failed.failure()->cause(), nullptr);
    EXPECT_EQ(failed.failure()->cause()->code()->string_view(), "io_signal_unbound");
    EXPECT_EQ(context.sent.size(), 1U);
    EXPECT_TRUE(rig.after.requests.empty());
  }
  {
    Rig rig;
    auto action = rig.Make("io.wait_for_input", WaitParameters());
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const RequestRef watch = context.LastRef();
    ASSERT_TRUE(JudgeAct(*action, context, Registered(context, watch, "1")).running());
    const LeafStep failed = JudgeAct(*action, context, ResultOf(context, watch, Released("cancel")));
    ASSERT_TRUE(failed.failed());
    EXPECT_EQ(failed.failure()->code(), "io_watch_released");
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
  ASSERT_TRUE(JudgeAct(*action, context, Registered(context, watch, "1")).running());
  ASSERT_FALSE(action->End(context).ended());
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "release_io_watch");
  EXPECT_EQ(ReleasedId(context.Last()), Text("1"));
  EXPECT_TRUE(JudgeAct(*action, context, ResultOf(context, watch, Released())).interrupted());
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
  ASSERT_TRUE(JudgeAct(*action, context, Registered(context, watch, "1")).running());
  context.now = kSecond + kSecond / 2;
  ASSERT_TRUE(JudgeAct(*action, context, DeadlineReached{kSecond}).running());
  EXPECT_EQ(context.Last().command, "release_io_watch");
  ASSERT_TRUE(JudgeAct(*action, context, Matched(watch)).running());
  const LeafStep failed = JudgeAct(*action, context, ResultOf(context, watch, Released()));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "io_wait_timeout");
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
  ASSERT_TRUE(JudgeAct(*action, context, Registered(context, watch, "1")).running());
  context.now = kSecond + kSecond / 2;
  const LeafStep late = JudgeAct(*action, context, Matched(watch));
  EXPECT_FALSE(late.succeeded());
  ASSERT_TRUE(late.failed());  // the reference's FAILURE on that tick
  EXPECT_EQ(late.failure()->code(), "io_wait_timeout");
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
  ASSERT_TRUE(JudgeAct(*action, context, Registered(context, context.LastRef(), "1")).running());
  // The Halt: 60 s pass while Program time stands still; the watch is
  // registered again at the resume (OD-423).
  ASSERT_TRUE(action->ResumeAfterHalt(context).running());
  const RequestRef second = context.LastRef();
  EXPECT_TRUE(JudgeAct(*action, context, Matched(second)).succeeded());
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
    ASSERT_TRUE(JudgeAct(*action, context, Registered(context, watch, "1")).running());
    rig.held.held = 5 * kSecond;  // held well past the 1 s timeout
    context.now = 5 * kSecond + kSecond / 2;
    const LeafStep still = JudgeAct(*action, context, DeadlineReached{kSecond});
    ASSERT_TRUE(still.running()) << authored;
    EXPECT_EQ(*still.wait()->deadline(), 6 * kSecond) << authored;
    EXPECT_EQ(context.sent.size(), 1U) << authored;  // the watch is kept
    context.now = 6 * kSecond;  // 1 s of unheld waiting
    ASSERT_TRUE(JudgeAct(*action, context, DeadlineReached{6 * kSecond}).running()) << authored;
    EXPECT_EQ(context.Last().command, "release_io_watch");
    const LeafStep failed = JudgeAct(*action, context, ResultOf(context, watch, Released()));
    ASSERT_TRUE(failed.failed()) << authored;
    EXPECT_EQ(failed.failure()->code(), "io_wait_timeout");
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
    ASSERT_TRUE(JudgeAct(*action, context, Registered(context, watch, "1")).running());
    rig.held.held = 5 * kSecond;
    context.now = 5 * kSecond;
    ASSERT_TRUE(JudgeAct(*action, context, DeadlineReached{kSecond}).running());
    EXPECT_EQ(context.Last().command, "release_io_watch");
    const LeafStep failed = JudgeAct(*action, context, ResultOf(context, watch, Released()));
    ASSERT_TRUE(failed.failed());
    EXPECT_EQ(failed.failure()->code(), "io_wait_timeout");
  }
  {
    Rig rig;
    CanonicalValue::Object parameters = WaitParameters(1.0);
    parameters.emplace_back("timeout_while_held", Text("count"));
    auto action = rig.Make("io.wait_for_input", std::move(parameters));
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const RequestRef watch = context.LastRef();
    ASSERT_TRUE(JudgeAct(*action, context, Registered(context, watch, "1")).running());
    rig.held.held = kSecond;
    context.now = kSecond + kSecond / 2;
    const LeafStep late = JudgeAct(*action, context, Matched(watch));
    ASSERT_TRUE(late.failed());
    EXPECT_EQ(late.failure()->code(), "io_wait_timeout");
  }
}

// KEEP-AS-REFERENCE test_io_signal_nodes.py::test_actual_stale_generation_refusal_fails_the_wait_with_its_reason:
// the host refuses a watch whose signal identity is no longer current
// (code `stale_generation`, reason `io_watch_generation_stale`,
// io_signal_subsystem.cpp `stale`); the wait fails with that refusal whole.
// CHANGED-BY: OD-517 E-1 — the node reported the host's reason as its code
// (`io_watch_generation_stale`); now code `stale_generation` with reason
// `io_watch_generation_stale` beside it.
TEST(IoSignalReference, ActualStaleGenerationRefusalFailsTheWaitWithItsReason) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input", WaitParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef watch = context.LastRef();
  ASSERT_TRUE(JudgeAct(*action, context, Registered(context, watch, "1")).running());
  const LeafStep failed = JudgeAct(
      *action, context, RefusalOf(watch, "stale_generation", {}, ErrorReason::io_watch_generation_stale));
  ASSERT_TRUE(failed.failed());
  // OD-531 / OD-517 E-1: the wait's own code, the host's refusal its cause.
  EXPECT_EQ(failed.failure()->code(), "io_wait_refused");
  const auto *cause = failed.failure()->cause();
  ASSERT_NE(cause, nullptr);
  EXPECT_EQ(cause->code()->string_view(), "stale_generation");
  EXPECT_EQ(cause->reason(), std::optional<ErrorReason>(ErrorReason::io_watch_generation_stale));
}

// CHANGED-BY D8 test_io_signal_nodes.py::test_watch_port_refuses_an_edge_condition:
// the authored `level` is registered with `trigger: level`; any other
// trigger, `edge` included, is refused before any request (OD-499 (62) B2:
// the product never accepted `edge`).
TEST(IoSignalReference, WatchPortAcceptsOnlyALevelCondition) {
  {
    Rig rig;
    CanonicalValue::Object parameters = WaitParameters();
    parameters.emplace_back("edge", Text("level"));
    auto action = rig.Make("io.wait_for_input", std::move(parameters));
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(Member(M(context.Last(), "request").as_object(), "trigger"), Text("level"));
  }
  // OD-493: `edge` is typed by the catalog (its enum offers only `level`),
  // so any other trigger is refused where the Program's parameters are read,
  // before any attempt and any request (0.4.1 refused it at the attempt's
  // start, io_watch_condition_unsupported).
  for (const char *trigger : {"edge", "falling"}) {
    SCOPED_TRACE(trigger);
    CanonicalValue::Object parameters = WaitParameters();
    parameters.emplace_back("edge", Text(trigger));
    EXPECT_EQ(RefusedMember("io.wait_for_input", std::move(parameters)), "edge");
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
  ASSERT_TRUE(JudgeAct(*action, context, Registered(context, watch, "1")).running());
  EXPECT_TRUE(JudgeAct(*action, context, Matched(watch)).succeeded());
  ASSERT_EQ(rig.after.requests.size(), 1U);
  EXPECT_EQ(ReleasedId(rig.after.requests[0]), Text("1"));
}

}  // namespace
}  // namespace manyforge::program_engine::test
