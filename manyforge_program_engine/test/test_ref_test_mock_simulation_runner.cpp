// S2.8: reference tests of manyforge_behavior/tests/test_mock_simulation_runner.py,
// the engine's half (O4): on the Mock lane an I/O node's (and an interrupt
// motion's) input script rides with its one request as today's
// `start_mock_io_node_simulation` request, a new start index per attempt; a
// refused start fails the node `mock_simulation_refused` with the start's
// reason. The host's half (start, END, refusal) is
// manyforge_roboplan/test/test_ref_test_mock_simulation_runner.cpp; the run's
// pause state is the run owner's (test_ref_test_program_run_owner.cpp
// `MockRunPauseFollowsHaltAndResumeButNotTeardown`). The reference's
// lost-acknowledgement resends drop (D10: one kept connection).

#include "node_action_test_support.hpp"
#include "owner_rig_support.hpp"
#include "typed_values_support.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue Signal(const std::string &name = "ready") {
  return Obj({{"component_id", Text("io.1")}, {"signal_name", Text(name)}});
}

/// The reference's `_ROWS`: `ready` changes after 100 ms, `door` has no
/// change (authored order: ready first).
[[nodiscard]] CanonicalValue Rows() {
  return Arr({Obj({{"signal", Signal("ready")},
                   {"start_value", Flag(false)},
                   {"change", Obj({{"after_ms", Int(100)}, {"value", Flag(true)}})}}),
              Obj({{"signal", Signal("door")}, {"start_value", Flag(true)}})});
}

[[nodiscard]] KeyDeclaration OutcomeKey() {
  return Key(NodeOutcomeKey("n1"), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)));
}

[[nodiscard]] CanonicalValue::Object MotionParameters() {
  // test_ref_test_motion_automatic_retry.cpp `InterruptParameters`, with rows.
  // Move until signal has no automatic retry and no preempted_result
  // (node_parameters.fbs MotionMoveUntilSignalParameters).
  return {{"target", Target()},
          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
          {"goal", Pose()},
          {"velocity_scale", Num(1.0)},
          {"acceleration_scale", Num(1.0)},
          {"joint_position_tol_rad", Num(0.05)},
          {"translation_tol_m", Num(0.005)},
          {"rotation_tol_rad", Num(0.05)},
          {"planning_timeout_s", Num(2.0)},
          {"execution_timeout_s", Num(10.0)},
          {"cache_mode", Text("default")},
          {"stop_mode", Text("soft_on_path")},
          {"mock_simulation", Rows()}};
}

/// The node kinds that carry a script (the reference's `_ADAPTERS`).
struct Kind {
  std::string node_id;
  CanonicalValue::Object parameters;
  std::string command;
};

[[nodiscard]] std::vector<Kind> Kinds(const CanonicalValue &rows = Rows()) {
  // An absent script (null rows) omits the member: `mock_simulation` is
  // omittable, not nullable (node_parameters.fbs, C20).
  std::vector<Kind> kinds{Kind{"io.get_input", {{"signal", Signal()}, {"mock_simulation", rows}}, "query_target"},
          Kind{"io.wait_for_input",
               {{"signal", Signal()}, {"expected_value", Flag(true)}, {"mock_simulation", rows}},
               "register_io_watch"},
          Kind{"motion.move_until_signal",
               [&] {
                 auto parameters = MotionParameters();
                 for (auto &[name, value] : parameters)
                   if (name == "mock_simulation")
                     value = rows;
                 return parameters;
               }(),
               "submit"}};
  if (rows.is_null())
    for (Kind &kind : kinds)
      std::erase_if(kind.parameters, [](const auto &member) { return member.first == "mock_simulation"; });
  return kinds;
}

[[nodiscard]] const CanonicalValue *ScriptOf(const SentRequest &request) {
  for (const auto &[name, value] : request.members)
    if (name == "mock_simulation")
      return &value;
  return nullptr;
}

/// The host's refusal of a script's START: `code`, the start's own error as
/// its typed cause (execution_host_engine_elements.cpp `StartMock`).
[[nodiscard]] HeldEvent RefusedWith(const RequestRef ref, std::string code, std::string cause_code) {
  return FrameOf(ref.link, {{"type", Text("result")},
                            {"request_id", IntegerValue(static_cast<std::int64_t>(ref.request_id))},
                            {"ok", CanonicalValue(false)},
                            {"error", Obj({{"code", Text(std::move(code))},
                                           {"details", Obj({})},
                                           {"producer", Text("kernel")},
                                           {"cause", Obj({{"code", Text(std::move(cause_code))},
                                                          {"producer", Text("kernel")}})}})}});
}

/// The refusal of request `request_id` after its element's START: the START
/// (`StartAnswer`'s member) rides once on the result frame beside the error,
/// whatever the code (BATCH-050-ROWS-2 B1, OD-499 (59); l1.fbs L1ResultFrame).
[[nodiscard]] HeldEvent RefusalAfterStart(const LinkId link, const std::uint64_t request_id, std::string code,
                                          const CanonicalValue &start) {
  CanonicalValue::Object error{{"code", Text(std::move(code))}, {"details", Obj({})}, {"producer", Text("kernel")}};
  return FrameOf(link, {{"type", Text("result")},
                        {"request_id", IntegerValue(static_cast<std::int64_t>(request_id))},
                        {"ok", CanonicalValue(false)},
                        {"error", Obj(std::move(error))},
                        {"mock_simulation", start}});
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_one_send_per_attempt_before_the_action
// (the three kinds): one script per attempt, with its request, index "1".
TEST(MockSimulationReference, OneScriptPerAttemptRidesWithTheRequest) {
  for (const Kind &kind : Kinds()) {
    Rig rig({OutcomeKey()});
    rig.services.mock_lane = true;
    auto action = rig.Make(kind.node_id, kind.parameters);
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running()) << kind.node_id;
    ASSERT_EQ(context.sent.size(), 1U) << kind.node_id;
    EXPECT_EQ(context.Last().command, kind.command);
    const CanonicalValue *script = ScriptOf(context.Last());
    ASSERT_NE(script, nullptr) << kind.node_id;
    EXPECT_EQ(Member(script->as_object(), "node_start_index"), Text("1"));
    EXPECT_EQ(Member(script->as_object(), "node_attempt_id"), Int(1));
  }
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_native_port_builds_the_canonical_request_with_a_decimal_index
// and ::test_start_wire_round_trips_the_frozen_examples (the request's
// shape): today's eight members; rows in canonical selector order, an
// omitted change an explicit null.
TEST(MockSimulationReference, TheScriptIsTodaysStartRequestWithADecimalIndex) {
  Rig rig;
  rig.services.mock_lane = true;
  auto action = rig.Make("io.get_input", {{"signal", Signal()}, {"mock_simulation", Rows()}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const CanonicalValue *script = ScriptOf(context.Last());
  ASSERT_NE(script, nullptr);
  const CanonicalValue expected = Obj(
      {{"schema_version", Text("manyforge.mock_io_node_start.v3")},
       {"program_binding_id", Text("binding-1")},
       {"claim_generation", Int(3)},
       {"program_run_id", Int(7)},
       {"node_instance_id", Text("n1")},
       {"node_attempt_id", Int(1)},
       {"node_start_index", Text("1")},
       {"signals", Arr({Obj({{"signal", Signal("door")}, {"start_value", Flag(true)}, {"change", CanonicalValue()}}),
                        Obj({{"signal", Signal("ready")},
                             {"start_value", Flag(false)},
                             {"change", Obj({{"after_ms", Int(100)}, {"value", Flag(true)}})}})})}});
  EXPECT_EQ(*script, expected);
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_an_empty_or_absent_mock_simulation_sends_nothing
// (the three kinds).
TEST(MockSimulationReference, AnEmptyOrAbsentScriptSendsNothing) {
  for (const CanonicalValue &rows : {CanonicalValue(), Arr({})}) {
    for (const Kind &kind : Kinds(rows)) {
      Rig rig({OutcomeKey()});
      rig.services.mock_lane = true;
      auto action = rig.Make(kind.node_id, kind.parameters);
      auto context = rig.Context();
      ASSERT_TRUE(action->Enter(context).running());
      EXPECT_EQ(ScriptOf(context.Last()), nullptr) << kind.node_id;
    }
  }
}

// test_mock_simulation_runner.py::test_a_missing_port_fails_a_node_with_authored_rows
// has no production counterpart (the runner's Mock port was wired for every
// run; only the test fixture lacked it). Off the Mock lane today's host
// acknowledges a start with every row `inactive` (host_io_signal_runtime.hpp
// `profile != "mock"`): the rows change nothing, and the engine sends none.
TEST(MockSimulationReference, AuthoredRowsOffTheMockLaneAreIgnoredAndTheNodeRunsNormally) {
  Rig rig;  // not the Mock lane
  auto action = rig.Make("io.get_input", {{"signal", Signal()}, {"mock_simulation", Rows()}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "query_target");
  EXPECT_EQ(ScriptOf(context.Last()), nullptr);
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_re_entry_takes_a_new_index
// (the three kinds), with ::test_operator_retry_takes_a_new_index and
// ::test_hold_before_admission_release_takes_a_new_index (each a new attempt).
TEST(MockSimulationReference, ReEntryTakesANewIndex) {
  for (const Kind &kind : Kinds()) {
    Rig rig({OutcomeKey()});
    rig.services.mock_lane = true;
    auto first = rig.Make(kind.node_id, kind.parameters);
    auto context = rig.Context();
    ASSERT_TRUE(first->Enter(context).running());
    static_cast<void>(first->End(context));
    auto again = rig.Again();
    auto next = rig.Context();
    ASSERT_TRUE(again->Enter(next).running());
    const CanonicalValue *script = ScriptOf(next.Last());
    ASSERT_NE(script, nullptr) << kind.node_id;
    EXPECT_EQ(Member(script->as_object(), "node_start_index"), Text("2")) << kind.node_id;
  }
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_a_closed_refusal_fails_the_node_without_acting
// (the three kinds): the element's `mock_simulation_refused` is the node's
// failure, the start's own code as its typed cause; nothing else is sent.
TEST(MockSimulationReference, AClosedRefusalFailsTheNodeWithoutActing) {
  for (const Kind &kind : Kinds()) {
    Rig rig({OutcomeKey()});
    rig.services.mock_lane = true;
    auto action = rig.Make(kind.node_id, kind.parameters);
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const LeafStep failed = JudgeAct(
        *action, context, RefusedWith(context.LastRef(), "mock_simulation_refused", "mock_simulation_stale"));
    ASSERT_TRUE(failed.failed()) << kind.node_id;
    EXPECT_EQ(failed.failure()->code(), "mock_simulation_refused") << kind.node_id;
    ASSERT_NE(failed.failure()->cause(), nullptr) << kind.node_id;
    EXPECT_EQ(failed.failure()->cause()->code()->string_view(), "mock_simulation_stale") << kind.node_id;
    EXPECT_EQ(context.sent.size(), 1U) << kind.node_id;
  }
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_interrupt_motion_has_no_automatic_retry_and_no_double_send
TEST(MockSimulationReference, AnInterruptMotionHasNoAutomaticRetryAndNoDoubleSend) {
  Rig rig({OutcomeKey()});
  rig.services.mock_lane = true;
  auto action = rig.Make("motion.move_until_signal", MotionParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_TRUE(JudgeAct(*action, context, CompleteFactOf(context.LastRef(), "operation_assessment",
                                           {{"recovery_assessment",
                                             Obj({{"eligible_close", Flag(true)},
                                                  {"retry_eligibility", Obj({{"eligible", Flag(true)},
                                                                             {"cause", Text("planning_no_effect")}})}})}}))
                  .running());
  const LeafStep failed = JudgeAct(*action,
      context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("failed")},
                                            {"terminal_error", Obj({{"code", Text("planning_failed")},
                                                                    {"details", Obj({})}})}}));
  EXPECT_TRUE(failed.failed());
  ASSERT_EQ(context.sent.size(), 1U);  // one Start, one script
  EXPECT_NE(ScriptOf(context.Last()), nullptr);
}

// OD-423 with O4: the wait's watch registered again after a Halt carries no
// new script; its release asks the element to keep the attempt's running
// script (the Halt paused it).
TEST(MockSimulationReference, AWatchRegisteredAgainAfterAHaltKeepsItsScript) {
  Rig rig;
  rig.services.mock_lane = true;
  auto action = rig.Make("io.wait_for_input",
                         {{"signal", Signal()}, {"expected_value", Flag(true)}, {"mock_simulation", Rows()}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_TRUE(JudgeAct(*action, context, CompleteAcceptedOf(context, context.LastRef(),
                                                            {{"registration", Obj({{"registration_id", Text("1")}})}})).running());
  ASSERT_TRUE(action->ResumeAfterHalt(context).running());
  ASSERT_FALSE(rig.after.requests.empty());
  const SentRequest &release = rig.after.requests.back();
  EXPECT_EQ(release.command, "release_io_watch");
  EXPECT_EQ(Member(release.members, "keep_mock_simulation"), Flag(true));
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "register_io_watch");
  EXPECT_EQ(ScriptOf(context.Last()), nullptr);
}


// --- The run's pause state (run_owner.cpp `SendMockPause`). ---

struct Pause {
  std::string run_revision;
  bool paused{false};
  std::vector<std::string> held;
  bool operator==(const Pause &) const = default;
};

[[nodiscard]] std::vector<Pause> Pauses(const OwnerRig &rig) {
  std::vector<Pause> pauses;
  for (const auto *request : rig.Sent("set_mock_io_run_paused")) {
    const auto &body = Member(request->members, "request").as_object();
    Pause pause{Member(body, "run_revision").as_string(), Member(body, "paused").as_bool(), {}};
    for (const auto &id : Member(body, "held_node_instance_ids").as_array())
      pause.held.push_back(id.as_string());
    pauses.push_back(std::move(pause));
  }
  return pauses;
}

[[nodiscard]] OwnerRig MockRig() {
  OwnerRigOptions options;
  options.mock_lane = true;
  options.claim_generation = 5U;
  return OwnerRig(RecoveryPolicy::kFail, false, {}, false, options);
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_the_initial_pause_state_precedes_the_first_start
// and ::test_run_pause_wire_round_trips_the_frozen_examples (the request):
// the run's first Mock START is preceded by today's pause request, once.
TEST(MockSimulationReference, TheInitialPauseStatePrecedesTheFirstStart) {
  OwnerRig rig = MockRig();
  const auto sent = rig.engine.host.sent;
  ASSERT_FALSE(sent.empty());
  EXPECT_EQ(sent.front().command, "set_mock_io_run_paused");  // before the first START
  const auto &body = Member(sent.front().members, "request").as_object();
  std::set<std::string> members;
  for (const auto &[name, value] : body)
    members.insert(name);
  EXPECT_EQ(members, (std::set<std::string>{"schema_version", "program_binding_id", "claim_generation",
                                            "program_run_id", "run_revision", "paused",
                                            "held_node_instance_ids"}));
  EXPECT_EQ(Member(body, "schema_version"), Text("manyforge.mock_io_run_pause.v2"));
  EXPECT_EQ(Member(body, "claim_generation"), Int(5));
  EXPECT_EQ(Member(body, "program_run_id"), Int(7));
  EXPECT_EQ(Pauses(rig), (std::vector<Pause>{{"1", false, {}}}));
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_the_held_mask_is_every_node_under_a_wholly_held_hold_scope:
// the mask is every script node the run holds, sorted; it follows the holds.
TEST(MockSimulationReference, TheHeldMaskIsEveryScriptNodeTheRunHolds) {
  OwnerRig rig = MockRig();
  // OD-497 (29c): each pause answered before the next change.
  rig.AnswerMockPauses();
  rig.Scope({"tool_move"}, {}, 2U);
  rig.AnswerMockPauses();
  rig.Scope({"arm_move", "tool_move"}, {}, 3U);
  rig.AnswerMockPauses();
  rig.Scope({}, {}, 4U);
  EXPECT_EQ(Pauses(rig), (std::vector<Pause>{{"1", false, {}},
                                             {"2", false, {"tool_move"}},
                                             {"3", false, {"arm_move", "tool_move"}},
                                             {"4", false, {}}}));
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_the_snapshot_carries_the_held_mask_and_halt_together:
// one snapshot carries both causes; a Resume while still held keeps the mask.
TEST(MockSimulationReference, TheSnapshotCarriesTheHeldMaskAndHaltTogether) {
  OwnerRig rig = MockRig();
  // OD-497 (29c): each pause answered before the next change.
  rig.AnswerMockPauses();
  rig.Scope({"arm_move"}, {}, 2U);
  rig.AnswerMockPauses();
  rig.Scope({"arm_move"}, {}, 3U, "halt");
  rig.AnswerMockPauses();
  rig.Command(1U, "resume_halt", {{"expected_hold_revision", IntegerValue(3)}});
  rig.Scope({"arm_move"}, {}, 4U, "none");
  rig.AnswerMockPauses();
  rig.Scope({}, {}, 5U, "none");
  EXPECT_EQ(Pauses(rig), (std::vector<Pause>{{"1", false, {}},
                                             {"2", false, {"arm_move"}},
                                             {"3", true, {"arm_move"}},
                                             {"4", false, {"arm_move"}},
                                             {"5", false, {}}}));
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_a_lower_pause_revision_is_never_sent:
// the run revisions only grow, and an unchanged snapshot is never sent again.
TEST(MockSimulationReference, PauseRevisionsOnlyGrowAndAnUnchangedSnapshotIsNotResent) {
  OwnerRig rig = MockRig();
  rig.AnswerMockPauses();  // OD-497 (29c): one in flight
  rig.Scope({}, {}, 2U, "halt");
  rig.AnswerMockPauses();
  rig.Scope({}, {}, 3U, "halt");  // the same snapshot: nothing sent
  rig.Command(1U, "resume_halt", {{"expected_hold_revision", IntegerValue(3)}});
  rig.Scope({}, {}, 4U, "none");
  const auto pauses = Pauses(rig);
  ASSERT_EQ(pauses.size(), 3U);
  for (std::size_t i = 1U; i < pauses.size(); ++i)
    EXPECT_LT(std::stoull(pauses[i - 1].run_revision), std::stoull(pauses[i].run_revision));
  EXPECT_EQ(pauses[1].paused, true);
  EXPECT_EQ(pauses[2].paused, false);
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_a_run_that_never_starts_a_mock_script_makes_no_mock_call:
// a run whose nodes author no Mock rows halts and resumes with no Mock call.
TEST(MockSimulationReference, ARunThatNeverStartsAMockScriptMakesNoMockCall) {
  OwnerRigOptions options;
  options.mock_lane = true;
  options.mock_rows = false;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  rig.Scope({}, {}, 2U, "halt");
  rig.Command(1U, "resume_halt", {{"expected_hold_revision", IntegerValue(2)}});
  rig.Scope({}, {}, 3U, "none");
  rig.Scope({}, {}, 4U, "program_end");
  EXPECT_TRUE(rig.Sent("set_mock_io_run_paused").empty());
  EXPECT_TRUE(rig.Sent("start_mock_io_node_simulation").empty());
}

/// The host's answer to a START (execution_host_engine_elements.cpp
/// `StartMock`) as the scripted request's first answer carries it, with the
/// START's identity the reply echoes (StartMockIoNodeSimulationReply; the
/// run owner reads only the index, time and rows, run_owner.cpp
/// RecordMockStart).
[[nodiscard]] CanonicalValue::Object StartAnswer() {
  return {{"mock_simulation",
           Obj({{"status", Text("accepted")},
                {"program_binding_id", Text("binding-1")},
                {"claim_generation", Int(5)},
                {"program_run_id", Int(7)},
                {"node_instance_id", Text("tool_move")},
                {"node_attempt_id", Int(1)},
                {"node_start_index", Text("1")},
                {"started_at_ns", Text("1000000")},
                {"signals", Arr({Obj({{"signal", Signal("door")}, {"status", Text("inactive")}}),
                                 Obj({{"signal", Signal("ready")}, {"status", Text("applied")}})})}})}};
}

/// The run's `program_node_mock_simulation` audit rows.
[[nodiscard]] std::vector<CanonicalValue::Object> MockStartRecords(const OwnerRig &rig) {
  const auto controls = Member(rig.owner->RuntimeControlsObject(), "runtime_controls").as_object();
  std::vector<CanonicalValue::Object> records;
  for (const auto &row : Member(controls, "audit").as_array())
    if (Member(row.as_object(), "kind") == Text("program_node_mock_simulation"))
      records.push_back(row.as_object());
  return records;
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_one_send_per_attempt_before_the_action
// (its audit event; spec 260): each acknowledged START is recorded once,
// `program_node_mock_simulation` with the runner's fields and the rows split
// by the host's status.
TEST(MockSimulationReference, AnAcknowledgedStartIsRecordedOnceWithItsRows) {
  OwnerRig rig = MockRig();
  const std::uint64_t id = rig.Submit("tool_move");
  ASSERT_NE(id, 0U);
  const SentRequest *submit = rig.engine.host.Find(id);
  ASSERT_NE(submit, nullptr);
  CanonicalValue::Object answer{{"operation_id", Int(1)}};  // the request's own acceptance
  for (auto &member : StartAnswer())
    answer.push_back(std::move(member));
  Deliver(rig.engine.loop,
          AcceptedOf(RequestRef{LinkId::kExecutionHost, id}, submit->arm,
                     completion::Completed(completion::ArmTable("L1Accepted", submit->arm), std::move(answer))));
  rig.engine.Settle();
  const auto records = MockStartRecords(rig);
  ASSERT_EQ(records.size(), 1U);
  const auto &record = records[0];
  // A canonical object keeps its members sorted: the field set is checked.
  std::set<std::string> names;
  for (const auto &[name, value] : record)
    names.insert(name);
  EXPECT_EQ(names, (std::set<std::string>{"event_revision", "kind", "node_instance_id", "node_attempt_id",
                                          "node_start_index", "started_at_ns", "applied", "inactive"}));
  EXPECT_EQ(Member(record, "node_instance_id"), Text("tool_move"));
  EXPECT_TRUE(Member(record, "node_attempt_id").is_number());
  EXPECT_EQ(Member(record, "node_start_index"), Text("1"));
  EXPECT_EQ(Member(record, "started_at_ns"), Text("1000000"));
  EXPECT_EQ(Member(record, "applied"), Arr({Signal("ready")}));
  EXPECT_EQ(Member(record, "inactive"), Arr({Signal("door")}));
}

// A refused START (the request's `mock_simulation_refused`, no member)
// records nothing; a request refused after its START was acknowledged
// carries the START on its result frame (B1): recorded once, and the node's
// failure does not carry it.
TEST(MockSimulationReference, ARefusedStartRecordsNothingARefusedRequestAfterItsStartRecordsOnce) {
  {
    OwnerRig rig = MockRig();
    const std::uint64_t id = rig.Submit("tool_move");
    ASSERT_NE(id, 0U);
    rig.Refuse(id, "mock_simulation_refused");
    EXPECT_TRUE(MockStartRecords(rig).empty());
  }
  OwnerRig rig = MockRig();
  const std::uint64_t id = rig.Submit("tool_move");
  ASSERT_NE(id, 0U);
  const SentRequest *submit = rig.engine.host.Find(id);
  ASSERT_NE(submit, nullptr);
  Deliver(rig.engine.loop,
          RefusalAfterStart(LinkId::kExecutionHost, id, "engine_request_not_available",
                            Member(StartAnswer(), "mock_simulation")));
  rig.engine.Settle();
  const auto records = MockStartRecords(rig);
  ASSERT_EQ(records.size(), 1U);
  EXPECT_EQ(Member(records[0], "applied"), Arr({Signal("ready")}));
  EXPECT_EQ(Member(records[0], "inactive"), Arr({Signal("door")}));
}

// The node's failure of such a refusal keeps the element's details without
// the START (it is the run's History record).
TEST(MockSimulationReference, ARefusalsStartIsNotTheNodesFailureDetail) {
  Rig rig({OutcomeKey()});
  rig.services.mock_lane = true;
  auto action = rig.Make("io.get_input", {{"signal", Signal()}, {"mock_simulation", Rows()}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef ref = context.LastRef();
  const LeafStep failed = JudgeAct(*action, context,
      RefusalAfterStart(ref.link, ref.request_id, "engine_request_not_available",
                        Member(StartAnswer(), "mock_simulation")));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "engine_request_not_available");
  // The START's answer is no detail of the node's failure.
  for (const auto &[name, value] : PresentedDetails(*failed.failure())) {
    static_cast<void>(value);
    EXPECT_NE(name, "mock_simulation");
  }
}

/// One Mock-lane run of a single `io.get_input` leaf `tool_move` with its
/// script, under the run owner (test_ref_test_node_attempt_history.cpp
/// KindRig, without History).
struct ReadRig {
  ReadRig() : rig({}), requests(engine.loop) {
    RunOwnerSetup setup;
    setup.program_run_id = 7U;
    setup.node_ids = {"tool_move"};
    setup.mock_lane = true;
    setup.claim_generation = 5U;
    OwnedLeaf leaf;
    leaf.node_id = "io.get_input";
    leaf.groups = {"io"};
    leaf.hold_scope = "tool_move";
    leaf.mock_script = true;
    setup.leaves = {{"tool_move", leaf}};
    setup.groups = {{"io", {"tool_move"}}};
    setup.store = rig.store.get();
    setup.clock = &engine.clock;
    owner = std::make_unique<RunOwner>(std::move(setup), requests, rig.keys, progress, sink);
    owner->ReserveRows(rig.services.capacities);  // as a run start (OD-511)
    rig.services.mock_lane = true;
    rig.services.held = owner.get();
    rig.services.rows = owner.get();  // OD-513 (14)
    rig.services.after_result = owner.get();
    rig.services.questions = owner.get();
    rig.services.waits = owner.get();
    rig.services.evidence = owner.get();
    rig.Register("io.get_input", {{"signal", Signal()}, {"mock_simulation", Rows()}}, "tool_move");
    NodeSpec root;
    root.node_instance_id = "tool_move";
    root.node_id = "io.get_input";
    root.kind = NodeKind::kLeaf;
    RunSetup run_setup;
    run_setup.program_run_id = 7U;
    run_setup.root = std::move(root);
    run_setup.leaves = rig.factory.get();
    run_setup.observer = owner.get();
    run_setup.holds = owner.get();
    auto opened = engine.loop.OpenRun(std::move(run_setup));
    EXPECT_TRUE(std::holds_alternative<EngineRun *>(opened));
    if (auto *const *run = std::get_if<EngineRun *>(&opened))
      owner->Attach(**run);
    engine.Settle();
  }
  ~ReadRig() { engine.loop.CloseRun(owner->id()); }
  ReadRig(const ReadRig &) = delete;
  ReadRig &operator=(const ReadRig &) = delete;

  [[nodiscard]] const SentRequest *Last(const std::string &command) const {
    const SentRequest *found = nullptr;
    for (const auto &request : engine.host.sent)
      if (request.command == command)
        found = &request;
    return found;
  }
  [[nodiscard]] std::vector<CanonicalValue::Object> MockStartRecords() const {
    const auto controls = Member(owner->RuntimeControlsObject(), "runtime_controls").as_object();
    std::vector<CanonicalValue::Object> records;
    for (const auto &row : Member(controls, "audit").as_array())
      if (Member(row.as_object(), "kind") == Text("program_node_mock_simulation"))
        records.push_back(row.as_object());
    return records;
  }

  Rig rig;
  Engine engine;
  LoopOwnerRequests requests;
  Progress progress;
  StateSink sink;
  std::unique_ptr<RunOwner> owner;
};

// A request answered without an acceptance carries the START's answer on
// its result: recorded the same, once. The typed L1 wire carries a START on
// a result only for an I/O read (`query_target`, IoQueryTargetResult,
// l1_values.fbs:519-528; run_owner.cpp MockStartOf); a motion `submit` is
// always accepted first (SubmitAccepted carries its START), so the request
// here is an `io.get_input`'s read (test-input correction to the schema).
TEST(MockSimulationReference, AStartAnswerOnTheResultIsRecordedOnce) {
  ReadRig read;
  const SentRequest *query = read.Last("query_target");
  ASSERT_NE(query, nullptr);
  ASSERT_NE(ScriptOf(*query), nullptr);
  // The host's observation echoes the query (test_node_actions.cpp Observed),
  // with the START's answer beside it.
  CanonicalValue::Object observation;
  for (const auto &[name, member] : Member(query->members, "query").as_object())
    observation.emplace_back(name, name == "schema_version" ? Text("manyforge.target_observation.v3") : member);
  observation.emplace_back("value", Obj({{"value", Flag(true)}, {"quality", Text("fresh")}}));
  CanonicalValue::Object result{{"target_observation", CanonicalValue(std::move(observation))}};
  for (auto &member : StartAnswer())
    result.push_back(std::move(member));
  Deliver(read.engine.loop,
          CompleteResultFrame(LinkId::kExecutionHost, query->request_id, query->arm, std::move(result)));
  read.engine.Settle();
  const auto records = read.MockStartRecords();
  ASSERT_EQ(records.size(), 1U);
  EXPECT_EQ(Member(records[0], "applied"), Arr({Signal("ready")}));
  EXPECT_EQ(Member(records[0], "inactive"), Arr({Signal("door")}));
}

}  // namespace
}  // namespace manyforge::program_engine::test
