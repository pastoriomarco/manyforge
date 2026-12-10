#include "node_action_test_support.hpp"
#include "real_producer_fixtures.hpp"

#include "manyforge_program_engine/stop_outcome.hpp"

#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace manyforge::program_engine::test {
namespace {

namespace fx = test_fixtures;
namespace jv = link::json_view;

/// The request row of each L1 accepted/result fixture (the engine knows it
/// from its outstanding request; the JSON does not name it).
const std::map<std::string, std::string, std::less<>> kL1Rows{
    {"apply_operation_recovery_accepted", "robot_apply_operation_recovery"},
    {"apply_operation_recovery_refused", "robot_apply_operation_recovery"},
    {"cell_admission_acquire_claim", "run_cell_admission_acquire"},
    {"cell_admission_release", "run_cell_admission_release"},
    {"motion_interrupted_resident", "robot_submit"},
    {"motion_interrupted_retired", "robot_submit"},
    {"motion_succeeded", "robot_submit"},
    {"open_run_waits_for_scope", "run_open_run"},
    {"open_run_with_scope", "run_open_run"},
    {"plan_pick_accepted", "planner_plan_pick"},
    {"plan_place_failed", "planner_plan_place"},
    {"query_target_io_fresh", "io_query_target"},
    {"query_target_io_stale", "io_query_target"},
    {"read_manual_handover_clear", "run_read_manual_handover"},
    {"read_manual_handover_held", "run_read_manual_handover"},
    {"robot_reset_accepted", "robot_reset"},
    {"robot_reset_retained", "robot_reset"},
    {"robot_reset_succeeded", "robot_reset"},
    {"robot_reset_superseded", "robot_reset"},
    {"robot_reset_unknown", "robot_reset"},
    {"set_io_output_succeeded", "io_set_io_output"},
    {"set_io_output_unknown", "io_set_io_output"},
    {"simulation_reset_interrupted", "simulator_simulation_reset"},
    {"simulation_reset_succeeded", "simulator_simulation_reset"},
    {"simulation_set_entity_pose_succeeded", "simulator_simulation_set_entity_pose"},
    {"simulation_set_state_succeeded", "simulator_simulation_set_state"},
    {"simulation_step_failed", "simulator_simulation_step"},
    {"simulation_step_succeeded", "simulator_simulation_step"},
    {"stop_program_selection_accepted", "run_stop_program_selection"},
    {"stop_result_contained", "robot_stop"},
    {"stop_result_uncontained", "robot_stop"},
};

/// The hints of fixture `name` whose accepted/result arm is `arm` (empty:
/// the row's own, kL1Rows).
jv::Hints HintsOf(const CanonicalValue::Object &frame, const std::string_view name, std::string_view arm) {
  if (arm.empty()) {
    const auto row = kL1Rows.find(name);
    if (row != kL1Rows.end())
      arm = row->second;
  }
  const auto &type = Member(frame, "type").as_string();
  if (arm.empty() || (type != "result" && type != "accepted"))
    return {};
  return {{type == "result" ? "L1Result" : "L1Accepted", std::string(arm)}};
}

/// L1 fixture `name` as the engine receives it: an answer to request
/// `request_id` (its own `request_id`, or the request its fact's subject
/// names) when given, its accepted/result value as union arm `arm`.
HeldEvent L1Fixture(const std::string_view name, const std::string_view arm = {},
                    const std::optional<std::uint64_t> request_id = std::nullopt) {
  CanonicalValue::Object frame = fx::LoadFixtureObject("l1", name);
  if (request_id.has_value()) {
    const auto id = IntegerValue(static_cast<std::int64_t>(*request_id));
    if (Member(frame, "type").as_string() == "fact")
      fx::ReplaceFixtureMember(frame, "subject", Obj({{"request_id", id}}));
    else
      fx::ReplaceFixtureMember(frame, "request_id", id);
  }
  const auto hints = HintsOf(frame, name, arm);
  return HeldEvent(LinkId::kExecutionHost,
                   jv::MessageFromJson("L1Frame", content_identity::canonical_json(Obj(std::move(frame))), hints));
}

/// The fallback details' text member `key` of `error` (empty when absent).
std::string_view RestMember(const TypedError &error, const std::string_view key) {
  const auto *fallback = error.error().details_as_fallback();
  if (fallback == nullptr || fallback->rest_members() == nullptr)
    return {};
  for (const auto *entry : *fallback->rest_members())
    if (entry->key()->string_view() == key)
      return entry->value()->string_view();
  return {};
}

TEST(RealProducerL1Conformance, EveryGeneratedFrameDecodesAndRoundTrips) {
  const auto manifest = fx::LoadFixtureObject("l1", "manifest");
  const auto fixtures = Member(manifest, "fixtures").as_array();
  ASSERT_FALSE(fixtures.empty());
  for (const auto &fixture : fixtures) {
    const auto name = Member(fixture.as_object(), "kind").as_string();
    SCOPED_TRACE(name);
    try {
      const auto frame = L1Fixture(name);  // verified and read as the engine reads it
      const auto *bytes = reinterpret_cast<const std::uint8_t *>(frame.message().data());
      EXPECT_EQ(jv::MessageToJson("L1Frame", bytes) + "\n", fx::ReadFixtureText("l1", name));
    } catch (const std::exception &error) {
      ADD_FAILURE() << name << " does not decode: " << error.what();
    }
  }
}

TEST(RealProducerL1Conformance, RunScopeReadsEachMaskAtTheProducerPath) {
  const auto pending = L1Fixture("run_scope_pending");
  const auto *fact = pending.frame().l1_fact();
  ASSERT_NE(fact, nullptr);
  ASSERT_EQ(fact->fact_type(), link::L1Fact::run_scope);
  EXPECT_EQ(fact->fact_as_run_scope()->subject()->program_run_id(), 7U);
  const auto scope = StopScopeFromFact(*fact->fact_as_run_scope()->value(), {"ready", "held", "stopping", "faulted"});
  EXPECT_EQ(scope.hold_revision, 4U);
  EXPECT_TRUE(scope.ready_nodes.contains("ready"));
  EXPECT_TRUE(scope.held_nodes.contains("held"));
  EXPECT_TRUE(scope.stopping_nodes.contains("stopping"));
  EXPECT_TRUE(scope.faulted_nodes.contains("faulted"));
}

TEST(RealProducerL1Conformance, InterruptedMotionRequiresCoherentStopAndRetirementEvidence) {
  const auto active = L1Fixture("operation_assessment_pending");
  const auto stopped = L1Fixture("operation_assessment_settled");
  const auto retired = L1Fixture("operation_assessment_retired");
  const auto frame = L1Fixture("motion_interrupted_resident");
  const auto assessment = [](const HeldEvent &held) {
    return held.frame().l1_fact()->fact_as_operation_assessment()->value();
  };
  const auto *result = frame.frame().l1_result()->value_as_robot_submit();
  ASSERT_NE(result, nullptr);
  const std::uint64_t request_id = frame.frame().l1_result()->request_id();
  const auto predecessor = OperationSnapshotFromFacts(request_id, RequestFacts{assessment(active), result});
  ASSERT_TRUE(predecessor.has_value());
  EXPECT_EQ(predecessor->assessment, nullptr);
  const auto current = OperationSnapshotFromFacts(request_id, RequestFacts{assessment(stopped), result});
  ASSERT_TRUE(current.has_value());
  EXPECT_EQ(current->state, OperationState::kInterrupted);
  EXPECT_EQ(current->stop_event_id, 2);
  EXPECT_EQ(current->resident, true);
  ASSERT_NE(current->assessment, nullptr);
  EXPECT_TRUE(current->assessment->eligible_close());
  EXPECT_EQ(current->assessment->assessment_revision(), 6U);
  EXPECT_EQ(current->assessment->control_command_epoch(), 3U);
  EXPECT_EQ(current->assessment->execution_id(), 19U);
  const auto ended = OperationSnapshotFromFacts(request_id, RequestFacts{assessment(retired), result});
  ASSERT_TRUE(ended.has_value());
  EXPECT_EQ(ended->resident, false);
}

TEST(RealProducerL1Conformance, CellStopUsesTheProductionContainedFlagAndTypedRefusal) {
  const auto judge = [](const std::string_view fixture) {
    Rig rig;
    auto action = rig.Make("kernel.cell_stop", {});
    auto context = rig.Context();
    const auto step = action->Enter(context);
    if (!step.running())
      return step;
    const auto ref = context.LastRef();
    return JudgeAct(*action, context, L1Fixture(fixture, context.ArmOf(ref), ref.request_id));
  };
  EXPECT_TRUE(judge("stop_result_contained").succeeded());
  const auto uncontained = judge("stop_result_uncontained");
  ASSERT_TRUE(uncontained.failed());
  EXPECT_EQ(uncontained.failure()->code(), codes::kStopNotContained);
  const auto refused = judge("host_refusal");
  ASSERT_TRUE(refused.failed());
  EXPECT_EQ(refused.failure()->code(), "operation_effect_in_flight");
  EXPECT_EQ(RestMember(*refused.failure(), "effect_disposition"), "known_no_effect");
}

TEST(RealProducerL1Conformance, GripperWaitConsumesStatusFromTheActualHostEncoder) {
  Rig rig;
  auto action = rig.Make("gripper.wait_for_status",
                         {{"target", Target("gripper", "jaw")}, {"expected_state", Text("reached")},
                          {"timeout_s", Num(5.0)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_TRUE(JudgeAct(*action, context, L1Fixture("gripper_status_pending")).running());
  EXPECT_TRUE(JudgeAct(*action, context, L1Fixture("gripper_status_retired")).succeeded());
  EXPECT_TRUE(context.sent.empty());
}

TEST(RealProducerL1Conformance, IoWriteReadsRealOutcomeAndErrorNesting) {
  const auto judge = [](const std::string_view fixture) {
    Rig rig;
    auto action = rig.Make("io.set_output",
                           {{"signal", Obj({{"component_id", Text("plc")}, {"signal_name", Text("do1")}})},
                            {"value", Flag(true)}});
    auto context = rig.Context();
    const auto sent = action->Enter(context);
    if (!sent.running())
      return sent;
    const auto ref = context.LastRef();
    return JudgeAct(*action, context, L1Fixture(fixture, context.ArmOf(ref), ref.request_id));
  };
  EXPECT_TRUE(judge("set_io_output_succeeded").succeeded());
  const auto unknown = judge("set_io_output_unknown");
  ASSERT_TRUE(unknown.failed());
  EXPECT_EQ(unknown.failure()->code(), "io_device_stalled");
}

// OD-432: `io.set_outputs` sends one `set_io_outputs` for one device and reads
// the host's write result (the same encoder as `set_io_output`).
TEST(RealProducerL1Conformance, SetOutputsSendsOneWriteForOneDeviceAndReadsItsResult) {
  const auto row = [](const char *component, const char *signal, const bool value) {
    return Obj({{"signal", Obj({{"component_id", Text(component)}, {"signal_name", Text(signal)}})},
                {"value", Flag(value)}});
  };
  const auto judge = [&](const std::string_view fixture) {
    Rig rig;
    auto action = rig.Make("io.set_outputs", {{"outputs", Arr({row("plc", "do1", true), row("plc", "do2", false)})}});
    auto context = rig.Context();
    const auto sent = action->Enter(context);
    EXPECT_TRUE(sent.running());
    EXPECT_EQ(context.Last().command, "set_io_outputs");
    const auto &request = Member(context.Last().members, "request").as_object();
    EXPECT_EQ(Member(request, "origin"), Text("program"));
    EXPECT_EQ(Member(request, "outputs"),
              Arr({Obj({{"signal_id", Text("plc/do1")}, {"value", Flag(true)}}),
                   Obj({{"signal_id", Text("plc/do2")}, {"value", Flag(false)}})}));
    const auto ref = context.LastRef();
    return JudgeAct(*action, context, L1Fixture(fixture, context.ArmOf(ref), ref.request_id));
  };
  EXPECT_TRUE(judge("set_io_output_succeeded").succeeded());
  const auto unknown = judge("set_io_output_unknown");
  ASSERT_TRUE(unknown.failed());
  EXPECT_EQ(unknown.failure()->code(), "io_device_stalled");
}

TEST(RealProducerL1Conformance, SetOutputsRefusesSeveralDevicesOrAnOutputTwiceBeforeSending) {
  const auto row = [](const char *component, const char *signal) {
    return Obj({{"signal", Obj({{"component_id", Text(component)}, {"signal_name", Text(signal)}})},
                {"value", Flag(true)}});
  };
  const std::vector<std::pair<CanonicalValue, std::string>> cases{
      {Arr({row("plc", "do1"), row("other", "do2")}), "io_outputs_several_devices"},
      {Arr({row("plc", "do1"), row("plc", "do1")}), "io_output_named_twice"},
      {Arr({}), ""}};
  for (const auto &[outputs, code] : cases) {
    Rig rig;
    auto action = rig.Make("io.set_outputs", {{"outputs", outputs}});
    auto context = rig.Context();
    const auto step = action->Enter(context);
    ASSERT_TRUE(step.failed());
    if (!code.empty()) {
      EXPECT_EQ(step.failure()->code(), code);
    }
    EXPECT_TRUE(context.sent.empty());
  }
}

TEST(RealProducerL1Conformance, RuleCellAndPositionFactsKeepTheirUnavailableVariants) {
  // Each fixture loads on its own: one that does not decode fails the test
  // and the others are still checked.
  const auto fact = [](const std::string_view name) -> std::optional<HeldEvent> {
    try {
      return L1Fixture(name);
    } catch (const std::exception &error) {
      ADD_FAILURE() << name << " does not decode: " << error.what();
      return std::nullopt;
    }
  };
  const auto installed = fact("rule_state_pending");
  ASSERT_TRUE(installed.has_value());
  const auto *rule = installed->frame().l1_fact()->fact_as_rule_state()->value();
  EXPECT_TRUE(rule->installed());
  EXPECT_EQ(rule->state(), link::RuleState::tripped);
  ASSERT_NE(rule->read_keys(), nullptr);
  ASSERT_EQ(rule->read_keys()->size(), 1U);
  EXPECT_EQ(rule->read_keys()->Get(0)->string_view(), "machine.ready");
  const auto retired_rule = fact("rule_state_retired");
  ASSERT_TRUE(retired_rule.has_value());
  EXPECT_FALSE(retired_rule->frame().l1_fact()->fact_as_rule_state()->value()->installed());
  if (const auto cell_ready = fact("cell_pending"); cell_ready.has_value()) {
    const auto *cell = cell_ready->frame().l1_fact()->fact_as_cell()->value();
    EXPECT_TRUE(cell->authoring_allowed());
    EXPECT_EQ(cell->admission_generation(), 5U);
  }
  if (const auto cell_blocked = fact("cell_retired"); cell_blocked.has_value()) {
    const auto *cell = cell_blocked->frame().l1_fact()->fact_as_cell()->value();
    EXPECT_FALSE(cell->authoring_allowed());
    const auto *latch = cell->cell_latch();
    EXPECT_TRUE(latch->latched());
    ASSERT_EQ(latch->causes()->size(), 1U);
    EXPECT_EQ(latch->causes()->Get(0)->component_id()->string_view(), "arm");
  }
  const auto position_ready = fact("reset_position_capability_pending");
  ASSERT_TRUE(position_ready.has_value());
  const auto *ready = position_ready->frame().l1_fact()->fact_as_reset_position_capability()->value();
  EXPECT_TRUE(ready->available());
  const auto *deployment = ready->expected_deployment_identity();
  ASSERT_NE(deployment, nullptr);
  EXPECT_EQ(deployment->active_publication_generation(), 8U);
  EXPECT_EQ(deployment->application_start_id()->string_view(), "fixture-start");
  EXPECT_EQ(deployment->retained_bundle_id()->string_view(), "bundle.fixture");
  EXPECT_EQ(deployment->graph_revision()->string_view(), "graph.fixture");
  const auto position_blocked = fact("reset_position_capability_retired");
  ASSERT_TRUE(position_blocked.has_value());
  const auto *blocked = position_blocked->frame().l1_fact()->fact_as_reset_position_capability()->value();
  EXPECT_FALSE(blocked->available());
  EXPECT_EQ(blocked->expected_deployment_identity(), nullptr);
  EXPECT_NE(blocked->reason(), nullptr);
}

TEST(RealProducerL1Conformance, IoWaitConsumesAHostWatchMatch) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input",
                         {{"signal", Obj({{"component_id", Text("plc")}, {"signal_name", Text("di1")}})},
                          {"expected_value", Flag(true)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const auto match = L1Fixture("watch_matched_io_pending", {}, context.LastRef().request_id);
  const auto *io = match.frame().l1_fact()->fact_as_watch_matched()->value_as_io();
  ASSERT_NE(io, nullptr);
  EXPECT_NE(io->matched_sample(), nullptr);
  EXPECT_NE(io->observation(), nullptr);
  EXPECT_TRUE(JudgeAct(*action, context, match).succeeded());
}

TEST(RealProducerL1Conformance, IoReadWritesTheRealObservationOnlyWhenFresh) {
  for (const bool fresh : {true, false}) {
    Rig rig({Key("seen", "bool")});
    auto action = rig.Make("io.get_input",
                           {{"signal", Obj({{"component_id", Text("plc")}, {"signal_name", Text("sensor")}})},
                            {"output_key", Text("seen")}});
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const auto ref = context.LastRef();
    const auto step = JudgeAct(
        *action, context,
        L1Fixture(fresh ? "query_target_io_fresh" : "query_target_io_stale", context.ArmOf(ref), ref.request_id));
    const auto seen = rig.store->Read("seen");
    if (fresh) {
      ASSERT_TRUE(step.succeeded());
      EXPECT_EQ(std::get<CanonicalValue>(seen), Flag(true));
    } else {
      ASSERT_TRUE(step.failed());
      EXPECT_EQ(step.failure()->code(), codes::kIoInputUnavailable);
      EXPECT_FALSE(std::holds_alternative<CanonicalValue>(seen));
    }
  }
}

TEST(RealProducerL1Conformance, SimulatorStepReadsTheRealTerminalResult) {
  const auto judge = [](std::string_view fixture) {
    Rig rig;
    auto action = rig.Make("simulation.step", {{"steps", Int(7)}});
    auto context = rig.Context();
    const auto sent = action->Enter(context);
    if (!sent.running())
      return sent;
    const auto ref = context.LastRef();
    return JudgeAct(*action, context, L1Fixture(fixture, context.ArmOf(ref), ref.request_id));
  };
  EXPECT_TRUE(judge("simulation_step_succeeded").succeeded());
  const auto rejected = judge("simulation_step_failed");
  ASSERT_TRUE(rejected.failed());
  EXPECT_EQ(rejected.failure()->code(), codes::kSimulationControlFailed);
}

TEST(RealProducerL1Conformance, RobotResetWaitsForTheHostEndAndKeepsItsTypedOutcome) {
  struct Case {
    std::string_view fixture;
    std::string_view error;
  };
  for (const auto &sample : {Case{"robot_reset_succeeded", ""},
                             Case{"robot_reset_retained", "operation_reset_failed"},
                             Case{"robot_reset_superseded", "operation_control_superseded"},
                             Case{"robot_reset_unknown", "missing_reference"}}) {
    SCOPED_TRACE(sample.fixture);
    Rig rig;
    auto action = rig.Make("kernel.reset_operation", {{"target", Target()}});
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(context.Last().command, "reset");
    const auto request = context.LastRef();

    // The host answers the `robot_reset_query` request (command `reset`)
    // on the `robot_reset` arm, the fixture's own row.
    const auto acceptance = L1Fixture("robot_reset_accepted", {}, request.request_id);
    const auto *reply = acceptance.frame().l1_accepted()->value_as_robot_reset();
    ASSERT_NE(reply, nullptr);
    const auto *receipt = reply->accepted();
    EXPECT_EQ(receipt->control(), link::OperationControlKind::reset);
    EXPECT_EQ(receipt->operation_id(), 41U);
    EXPECT_EQ(receipt->operation_revision_after_acceptance(), 5U);
    EXPECT_NE(receipt->request_key(), nullptr);
    EXPECT_EQ(reply->operations_change(), 21U);
    const auto pending = JudgeAct(*action, context, acceptance);
    ASSERT_TRUE(pending.running());
    EXPECT_EQ(pending.wait()->requests().size(), 1U);

    const auto end =
        JudgeAct(*action, context, L1Fixture(sample.fixture, {}, request.request_id));
    if (sample.error.empty()) {
      EXPECT_TRUE(end.succeeded());
    } else {
      ASSERT_TRUE(end.failed());
      EXPECT_EQ(end.failure()->code(), sample.error);
    }
    EXPECT_EQ(context.sent.size(), 1U);
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test
