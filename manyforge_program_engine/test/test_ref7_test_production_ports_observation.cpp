#include "owner_rig_support.hpp"

#include "manyforge_program_engine/run_starter.hpp"
#include "manyforge_program_engine/stop_outcome.hpp"

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

// KEEP-AS-REFERENCE test_production_ports.py::test_manual_recovery_request_sends_no_fresh_attempt_flag
// An operator's addressed replan sends the existing action, with no
// flag asking the native owner to start another motion attempt.
TEST(ProductionObservationReference, ManualReplanCarriesNoFreshAttemptFlag) {
  OwnerRig rig;
  const auto submit = rig.Submit("arm_move");
  const auto id = Int(static_cast<std::int64_t>(submit));
  const auto participant = Obj({{"state", Text("stopped")}, {"resources", Arr({Text("arm")})},
                                {"terminal_fact", Obj({{"kind", Text("stopped")},
                                                       {"effect", Text("effect_settled")}})}});
  rig.engine.PostFact(
      std::string(el::kFactOperationAssessment), {{"request_id", id}},
      {{"operation", Obj({{"state", Text("stopped")}, {"stop_event_id", Int(3)}, {"operation_id", id},
                          {"operation_revision", Int(2)}, {"participants", Arr({participant})}})},
       {"operation_id", id},
       {"recovery_assessment", Obj({{"recovery_class", Text("ordinary_operator_stop")},
                                    {"status", Text("retry_ready")}, {"assessment_revision", Int(2)},
                                    {"execution_state", Text("Stopped")}, {"stop_event_id", Int(3)},
                                    {"allowed_actions", Arr({Text("replan_from_stopped_state")})}})},
       {"recovery_participants", Arr({})}});
  rig.engine.Settle();
  rig.Result(submit, {{"outcome", Text("interrupted")}});
  const auto offers = rig.owner->Offers();
  ASSERT_EQ(offers.size(), 1U);
  rig.Command(1U, "apply_recovery_action",
              {{"request_key", Text("0123456789abcdef0123456789abcdef")},
               {"source_label", Text("operator_ui")},
               {"offer_id", Text(offers[0].offer_id)},
               {"offer_revision", Int(static_cast<std::int64_t>(offers[0].offer_revision))},
               {"action_id", Text("replan_from_stopped_state")},
               {"reason", Text("operator Retry")}});
  const auto sent = rig.Sent("apply_operation_recovery");
  ASSERT_EQ(sent.size(), 1U);
  const auto &request = Member(sent.front()->members, "request");
  EXPECT_EQ(*request.find_object_member("action"), Text("replan_from_stopped_state"));
  EXPECT_EQ(request.find_object_member("fresh_motion_attempt"), nullptr);
  rig.Result(sent.front()->request_id, {{"result", Obj({{"accepted", Flag(true)}})}});
  ASSERT_TRUE(rig.progress.ended.contains(1U));
  EXPECT_FALSE(rig.progress.ended.at(1U).has_value());
  EXPECT_EQ(rig.Sent("apply_operation_recovery").size(), 1U);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_dynamic_direct_changed_outside_uses_sealed_base_and_runtime_refusal
// The derived signal needs the captured base output but queries the derived
// input itself. The owner can refuse unavailable readback at run time.
TEST(ProductionObservationReference, ChangedOutsideReadsTheCapturedOutputWithRuntimeEligibility) {
  const auto signal = Obj({{"component_id", Text("io.2")},
                            {"signal_name", Text("valve.changed_outside")}});
  const auto base = Obj({{"reference", Obj({{"component_id", Text("io.2")}, {"signal_name", Text("valve")}})},
                         {"value_type", Text("bool")},
                         {"direction", Text("output")},
                         {"transition_capability", Text("sampled_only")}});
  for (const std::string scenario : {"available", "unavailable", "unbound"}) {
    SCOPED_TRACE(scenario);
    auto captured = ProgramBindingView::Read(
        Obj({{"program_binding_id", Text("binding")}, {"target_bindings", Arr({})},
             {"signal_bindings", scenario == "unbound" ? Arr({}) : Arr({base})}}),
        {}, 3U);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<ProgramBindingView>>(captured));
    Rig rig({Key("output", "bool")});
    rig.services.binding = std::get<std::unique_ptr<ProgramBindingView>>(captured).get();
    auto action = rig.Make("io.get_input", {{"signal", signal}, {"output_key", Text("output")}});
    auto context = rig.Context();
    const auto enter = action->Enter(context);
    if (scenario == "unbound") {
      ASSERT_TRUE(enter.failed());
      EXPECT_EQ(enter.failure()->code, "io_signal_unbound");
      EXPECT_TRUE(context.sent.empty());
      continue;
    }
    ASSERT_TRUE(enter.running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(context.Last().command, "query_target");
    EXPECT_EQ(Member(Member(context.Last().members, "query").as_object(), "signal"), signal);
    if (scenario == "unavailable") {
      const auto denied = action->Resume(context, RefusalOf(context.LastRef(), "io_signal_changed_outside_unavailable"));
      ASSERT_TRUE(denied.failed());
      EXPECT_EQ(denied.failure()->code, "io_signal_changed_outside_unavailable");
    } else {
      const auto observation = Obj({{"schema_version", Text("manyforge.target_observation.v3")},
                                    {"program_binding_id", Text("binding")},
                                    {"kind", Text("io_signal")},
                                    {"signal", signal},
                                    {"value", Obj({{"quality", Text("fresh")}, {"value", Flag(true)}})}});
      EXPECT_TRUE(action->Resume(context, ResultOf(context.LastRef(), {{"target_observation", observation}}))
                      .succeeded());
      EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("output")), Flag(true));
    }
    EXPECT_EQ(context.sent.size(), 1U);
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_a_failed_operation_carries_its_own_failure_facts
// The held failure uses the operation's own terminal cause and evidence.
TEST(ProductionObservationReference, FailedOperationCarriesItsExactFailureFacts) {
  const Object identity{{"operation_id", Int(101)}, {"operation_revision", Int(2)}};
  const auto error = Obj({{"code", Text("planning_failed")}, {"message", Text("no path")}});
  const auto resources = Arr({Text("robot.arm"), Text("robot.arm.joints")});
  const auto fact = Obj({{"kind", Text("local_failure")}, {"effect", Text("no_effect")}});
  const auto participant = Obj({{"state", Text("failed")}, {"resources", resources},
                                {"terminal_error", error},
                                {"terminal_fact", Obj({{"kind", Text("local_failure")},
                                                       {"effect", Text("no_effect")},
                                                       {"error", CanonicalValue()}})}});
  Object operation = identity;
  operation.emplace_back("state", Text("failed"));
  operation.emplace_back("participants", Arr({participant}));
  const Object assessment{{"operation", Obj(operation)},
                           {"recovery_assessment", Obj({{"recovery_class", Text("planning_failed")}})}};

  const auto snapshot = OperationSnapshotFromFacts(1U, &assessment, nullptr);
  ASSERT_TRUE(snapshot.has_value());
  EXPECT_EQ(snapshot->state, OperationState::kFailed);
  ASSERT_TRUE(snapshot->operation_failure.has_value());
  const auto &failure = *snapshot->operation_failure;
  EXPECT_EQ(Member(failure, "operation"), Obj(identity));
  EXPECT_EQ(Member(failure, "resource_ids"), resources);
  EXPECT_EQ(Member(failure, "failure"), error);
  EXPECT_EQ(Member(failure, "terminal_facts"), Arr({fact}));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_an_observed_operation_carries_its_exact_state_and_residency
// A stopped operation stays interrupted as its pushed residency goes false.
TEST(ProductionObservationReference, StoppedOperationReportsBothResidencyValues) {
  const auto operation = Obj({{"operation_id", Int(101)}, {"operation_revision", Int(2)},
                              {"state", Text("stopped")}});
  for (const bool resident : {true, false}) {
    const Object assessment{{"operation", operation}, {"resident", Flag(resident)}};
    const auto snapshot = OperationSnapshotFromFacts(1U, &assessment, nullptr);
    ASSERT_TRUE(snapshot.has_value());
    EXPECT_EQ(snapshot->state, OperationState::kInterrupted);
    EXPECT_EQ(snapshot->resident, resident);
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_running_motion_observes_the_pushed_table_without_reads
// Before any operation facts, then through repeated running facts, the
// motion stays in flight. The terminal frame carries the exact revision
// for its one acknowledgement, with no query along the way.
TEST(ProductionObservationReference, MotionWaitsForItsPushedResultWithoutReads) {
  Rig rig({Outcome("n1")});
  auto action = rig.Make("motion.move_to_pose", Move());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const auto motion = context.LastRef();
  ASSERT_TRUE(action->Resume(context, AcceptedOf(motion, {{"operation_id", Int(101)}})).running());
  const auto executing = Obj({{"operation_id", Int(101)}, {"operation_revision", Int(1)},
                              {"state", Text("executing")}});
  for (int update = 0; update < 3; ++update) {
    EXPECT_TRUE(action->Resume(context, FactOf(motion, std::string(el::kFactOperationAssessment),
                                                {{"operation", executing}, {"resident", Flag(true)}}))
                    .running());
    EXPECT_EQ(context.sent.size(), 1U);
    EXPECT_TRUE(rig.after.requests.empty());
  }
  const auto completed = Obj({{"operation_id", Int(101)}, {"operation_revision", Int(2)},
                              {"state", Text("completed")}});
  EXPECT_TRUE(action->Resume(context, ResultOf(motion, {{"outcome", Text("succeeded")},
                                                       {"operation", completed}})).succeeded());
  EXPECT_EQ(context.sent.size(), 1U);
  ASSERT_EQ(rig.after.requests.size(), 1U);
  const auto &acknowledge = rig.after.requests.front();
  EXPECT_EQ(acknowledge.command, "acknowledge_completed");
  EXPECT_EQ(Member(Member(acknowledge.members, "request").as_object(), "expected_operation_revision"), Int(2));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_a_pushed_terminal_operation_is_not_stopped_by_a_halt
// A Halt after a pushed completion does not issue a Stop for that operation;
// its own result still closes the request and keeps success.
TEST(ProductionObservationReference, HaltDoesNotCancelAnAlreadyCompletedMotion) {
  Rig rig({Key(NodeOutcomeKey("n1"), "string", KeyAccess::kRead,
               Text(std::string(kNodeOutcomeNone)))});
  auto action = rig.Make("motion.move_to_pose", Move());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const auto motion = context.LastRef();
  ASSERT_TRUE(action->Resume(context, AcceptedOf(motion, {{"operation_id", Int(101)}})).running());
  const auto operation = Obj({{"operation_id", Int(101)}, {"operation_revision", Int(2)},
                              {"state", Text("completed")}});
  ASSERT_TRUE(action->Resume(context, FactOf(motion, std::string(el::kFactOperationAssessment),
                                              {{"operation", operation}, {"resident", Flag(true)}}))
                  .running());
  EXPECT_FALSE(action->End(context).ended());  // wait for its result
  EXPECT_EQ(context.sent.size(), 1U);
  EXPECT_TRUE(action->Resume(context, ResultOf(motion, {{"outcome", Text("succeeded")}, {"operation", operation}}))
                  .succeeded());
}

}  // namespace
}  // namespace manyforge::program_engine::test
