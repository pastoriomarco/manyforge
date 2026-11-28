#include "node_action_test_support.hpp"
#include "real_producer_fixtures.hpp"

#include "manyforge_program_engine/stop_outcome.hpp"

namespace manyforge::program_engine::test {
namespace {

namespace fx = test_fixtures;

TEST(RealProducerL1Conformance, EveryGeneratedFrameDecodesAndRoundTrips) {
  const auto manifest = fx::LoadFixtureObject("l1", "manifest");
  const auto fixtures = Member(manifest, "fixtures").as_array();
  ASSERT_FALSE(fixtures.empty());
  for (const auto &fixture : fixtures) {
    const auto name = Member(fixture.as_object(), "kind").as_string();
    SCOPED_TRACE(name);
    const auto frame = fx::LoadL1Frame(name);
    const auto encoded = std::visit([](const auto &message) { return el::EncodeFrame(message); }, frame);
    EXPECT_EQ(encoded + "\n", fx::ReadFixtureText("l1", name));
  }
}

TEST(RealProducerL1Conformance, RunScopeReadsEachMaskAtTheProducerPath) {
  const auto pending = std::get<el::Fact>(fx::LoadL1Frame("run_scope_pending"));
  EXPECT_EQ(pending.fact, el::kFactRunScope);
  EXPECT_EQ(Member(pending.subject, "program_run_id"), Int(7));
  const auto scope = StopScopeFromFact(pending.value, {"ready", "held", "stopping", "faulted"});
  ASSERT_TRUE(scope.has_value());
  EXPECT_EQ(scope->hold_revision, 4U);
  EXPECT_TRUE(scope->ready_nodes.contains("ready"));
  EXPECT_TRUE(scope->held_nodes.contains("held"));
  EXPECT_TRUE(scope->stopping_nodes.contains("stopping"));
  EXPECT_TRUE(scope->faulted_nodes.contains("faulted"));
}

TEST(RealProducerL1Conformance, InterruptedMotionRequiresCoherentStopAndRetirementEvidence) {
  const auto active = std::get<el::Fact>(fx::LoadL1Frame("operation_assessment_pending"));
  const auto stopped = std::get<el::Fact>(fx::LoadL1Frame("operation_assessment_settled"));
  const auto retired = std::get<el::Fact>(fx::LoadL1Frame("operation_assessment_retired"));
  const auto frame = std::get<el::Result>(fx::LoadL1Frame("motion_interrupted_resident"));
  const auto &result = std::get<CanonicalValue::Object>(frame.outcome);
  const auto predecessor = OperationSnapshotFromFacts(frame.request_id, &active.value, &result);
  ASSERT_TRUE(predecessor.has_value());
  EXPECT_FALSE(predecessor->assessment.has_value());
  const auto current = OperationSnapshotFromFacts(frame.request_id, &stopped.value, &result);
  ASSERT_TRUE(current.has_value());
  EXPECT_EQ(current->state, OperationState::kInterrupted);
  EXPECT_EQ(current->stop_event_id, 2);
  EXPECT_EQ(current->resident, true);
  ASSERT_TRUE(current->assessment.has_value());
  EXPECT_EQ(Member(*current->assessment, "eligible_close"), Flag(true));
  EXPECT_EQ(Member(*current->assessment, "assessment_revision"), Int(6));
  EXPECT_EQ(Member(*current->assessment, "control_command_epoch"), Int(3));
  EXPECT_EQ(Member(*current->assessment, "execution_id"), Int(19));
  const auto ended = OperationSnapshotFromFacts(frame.request_id, &retired.value, &result);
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
    auto answer = std::get<el::Result>(fx::LoadL1Frame(fixture));
    answer.request_id = context.LastRef().request_id;
    return action->Resume(context, LinkFrame{LinkId::kExecutionHost, std::move(answer)});
  };
  EXPECT_TRUE(judge("stop_result_contained").succeeded());
  const auto uncontained = judge("stop_result_uncontained");
  ASSERT_TRUE(uncontained.failed());
  EXPECT_EQ(uncontained.failure()->code, codes::kStopNotContained);
  const auto refused = judge("host_refusal");
  ASSERT_TRUE(refused.failed());
  EXPECT_EQ(refused.failure()->code, "operation_effect_in_flight");
  EXPECT_EQ(Member(refused.failure()->details, "effect_disposition"), Text("known_no_effect"));
}

TEST(RealProducerL1Conformance, GripperWaitConsumesStatusFromTheActualHostEncoder) {
  Rig rig;
  auto action = rig.Make("gripper.wait_for_status",
                         {{"target", Target("gripper", "jaw")}, {"expected_state", Text("reached")},
                          {"timeout_s", Num(5.0)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_TRUE(action->Resume(context, LinkFrame{LinkId::kExecutionHost,
                        std::get<el::Fact>(fx::LoadL1Frame("gripper_status_pending"))}).running());
  EXPECT_TRUE(action->Resume(context, LinkFrame{LinkId::kExecutionHost,
                        std::get<el::Fact>(fx::LoadL1Frame("gripper_status_retired"))}).succeeded());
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
    auto result = std::get<el::Result>(fx::LoadL1Frame(fixture));
    result.request_id = context.LastRef().request_id;
    return action->Resume(context, LinkFrame{LinkId::kExecutionHost, std::move(result)});
  };
  EXPECT_TRUE(judge("set_io_output_succeeded").succeeded());
  const auto unknown = judge("set_io_output_unknown");
  ASSERT_TRUE(unknown.failed());
  EXPECT_EQ(unknown.failure()->code, "io_device_stalled");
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
    auto result = std::get<el::Result>(fx::LoadL1Frame(fixture));
    result.request_id = context.LastRef().request_id;
    return action->Resume(context, LinkFrame{LinkId::kExecutionHost, std::move(result)});
  };
  EXPECT_TRUE(judge("set_io_output_succeeded").succeeded());
  const auto unknown = judge("set_io_output_unknown");
  ASSERT_TRUE(unknown.failed());
  EXPECT_EQ(unknown.failure()->code, "io_device_stalled");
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
      EXPECT_EQ(step.failure()->code, code);
    }
    EXPECT_TRUE(context.sent.empty());
  }
}

TEST(RealProducerL1Conformance, RuleCellAndPositionFactsKeepTheirUnavailableVariants) {
  const auto fact = [](std::string_view name) {
    return std::get<el::Fact>(fx::LoadL1Frame(name)).value;
  };
  const auto installed = fact("rule_state_pending");
  EXPECT_EQ(Member(installed, "installed"), Flag(true));
  EXPECT_EQ(Member(installed, "state"), Text("tripped"));
  EXPECT_EQ(Member(installed, "read_keys"), Arr({Text("machine.ready")}));
  EXPECT_EQ(Member(fact("rule_state_retired"), "installed"), Flag(false));
  const auto cell_ready = fact("cell_pending");
  EXPECT_EQ(Member(cell_ready, "authoring_allowed"), Flag(true));
  EXPECT_EQ(Member(cell_ready, "admission_generation"), Int(5));
  const auto cell_blocked = fact("cell_retired");
  EXPECT_EQ(Member(cell_blocked, "authoring_allowed"), Flag(false));
  const auto latch = Member(cell_blocked, "cell_latch").as_object();
  EXPECT_EQ(Member(latch, "latched"), Flag(true));
  const auto causes = Member(latch, "causes").as_array();
  ASSERT_EQ(causes.size(), 1U);
  EXPECT_EQ(Member(causes.front().as_object(), "component_id"), Text("arm"));
  const auto position_ready = fact("reset_position_capability_pending");
  EXPECT_EQ(Member(position_ready, "available"), Flag(true));
  const auto deployment = Member(position_ready, "expected_deployment_identity").as_object();
  EXPECT_EQ(Member(deployment, "active_publication_generation"), Int(8));
  EXPECT_EQ(Member(deployment, "application_start_id"), Text("fixture-start"));
  EXPECT_EQ(Member(deployment, "retained_bundle_id"), Text("bundle.fixture"));
  EXPECT_EQ(Member(deployment, "graph_revision"), Text("graph.fixture"));
  const auto position_blocked = fact("reset_position_capability_retired");
  EXPECT_EQ(Member(position_blocked, "available"), Flag(false));
  EXPECT_TRUE(Member(position_blocked, "expected_deployment_identity").is_null());
  EXPECT_TRUE(Member(position_blocked, "reason").is_string());
}

TEST(RealProducerL1Conformance, IoWaitConsumesAHostWatchMatch) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input",
                         {{"signal", Obj({{"component_id", Text("plc")}, {"signal_name", Text("di1")}})},
                          {"expected_value", Flag(true)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  auto match = std::get<el::Fact>(fx::LoadL1Frame("watch_matched_io_pending"));
  EXPECT_TRUE(Member(match.value, "matched_sample").is_object());
  EXPECT_TRUE(Member(match.value, "observation").is_object());
  match.subject = {{"request_id", Int(static_cast<std::int64_t>(context.LastRef().request_id))}};
  EXPECT_TRUE(action->Resume(context, LinkFrame{LinkId::kExecutionHost, std::move(match)}).succeeded());
}

TEST(RealProducerL1Conformance, IoReadWritesTheRealObservationOnlyWhenFresh) {
  for (const bool fresh : {true, false}) {
    Rig rig({Key("seen", "bool")});
    auto action = rig.Make("io.get_input",
                           {{"signal", Obj({{"component_id", Text("plc")}, {"signal_name", Text("sensor")}})},
                            {"output_key", Text("seen")}});
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    auto result = std::get<el::Result>(
        fx::LoadL1Frame(fresh ? "query_target_io_fresh" : "query_target_io_stale"));
    result.request_id = context.LastRef().request_id;
    const auto step = action->Resume(context, LinkFrame{LinkId::kExecutionHost, std::move(result)});
    const auto seen = rig.store->Read("seen");
    if (fresh) {
      ASSERT_TRUE(step.succeeded());
      EXPECT_EQ(std::get<CanonicalValue>(seen), Flag(true));
    } else {
      ASSERT_TRUE(step.failed());
      EXPECT_EQ(step.failure()->code, codes::kIoInputUnavailable);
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
    auto result = std::get<el::Result>(fx::LoadL1Frame(fixture));
    result.request_id = context.LastRef().request_id;
    return action->Resume(context, LinkFrame{LinkId::kExecutionHost, std::move(result)});
  };
  EXPECT_TRUE(judge("simulation_step_succeeded").succeeded());
  const auto rejected = judge("simulation_step_failed");
  ASSERT_TRUE(rejected.failed());
  EXPECT_EQ(rejected.failure()->code, codes::kSimulationControlFailed);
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

    auto acceptance = std::get<el::Accepted>(fx::LoadL1Frame("robot_reset_accepted"));
    const auto receipt = Member(acceptance.value, "accepted").as_object();
    EXPECT_EQ(Member(receipt, "control"), Text("reset"));
    EXPECT_EQ(Member(receipt, "operation_id"), Int(41));
    EXPECT_EQ(Member(receipt, "operation_revision_after_acceptance"), Int(5));
    EXPECT_TRUE(Member(receipt, "request_key").is_string());
    EXPECT_EQ(Member(acceptance.value, "operations_change"), Int(21));
    acceptance.request_id = request.request_id;
    const auto pending = action->Resume(context, LinkFrame{LinkId::kExecutionHost, std::move(acceptance)});
    ASSERT_TRUE(pending.running());
    EXPECT_EQ(pending.wait()->requests().size(), 1U);

    auto result = std::get<el::Result>(fx::LoadL1Frame(sample.fixture));
    result.request_id = request.request_id;
    const auto end = action->Resume(context, LinkFrame{LinkId::kExecutionHost, std::move(result)});
    if (sample.error.empty()) {
      EXPECT_TRUE(end.succeeded());
    } else {
      ASSERT_TRUE(end.failed());
      EXPECT_EQ(end.failure()->code, sample.error);
    }
    EXPECT_EQ(context.sent.size(), 1U);
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test
