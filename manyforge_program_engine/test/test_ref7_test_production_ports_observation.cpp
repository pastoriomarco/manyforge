#include "owner_rig_support.hpp"
#include "typed_values_support.hpp"

#include "manyforge_program_engine/run_starter.hpp"
#include "manyforge_program_engine/stop_outcome.hpp"

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

/// The typed binding (l2.fbs ProgramBindingDocument) as JSON, every required
/// member spelled out: id `binding`, the given signal bindings, nothing else.
[[nodiscard]] CanonicalValue BindingDocument(CanonicalValue signal_bindings) {
  const std::string digest = "sha256:" + std::string(64U, '0');
  return Obj({{"api_version", Text("manyforge.program_binding.v4")},
              {"program_revision", Text(digest)},
              {"program_binding_id", Text("binding")},
              {"retained_bundle_id", Text(digest)},
              {"graph_revision", Text(digest)},
              {"node_environment", Obj({{"catalog_digest", Text(digest)}, {"catalog_id", Text("catalog")},
                                        {"content_version", Text("1")}, {"environment_digest", Text(digest)}})},
              {"node_policies", Arr({})},
              {"provenance", Obj({{"binding_compiler_contract_digest", Text(digest)},
                                  {"resolved_output_records", Arr({})}, {"source_records", Arr({})}})},
              {"component_bindings", Arr({})},
              {"frame_bindings", Arr({})},
              {"collision_body_bindings", Arr({})},
              {"collision_rule_bodies", Arr({})},
              {"signal_bindings", std::move(signal_bindings)},
              {"target_bindings", Arr({})}});
}

/// An F4 `operation_assessment` frame (its value as the host sends it).
[[nodiscard]] HeldEvent AssessmentFact(Object value) {
  return FactFrameOf(LinkId::kExecutionHost, "operation_assessment", {{"request_id", Int(1)}},
                     CompletedFactValue("operation_assessment", std::move(value)));
}
/// The host's `accepted` of the rig's request `request` (L1 link rule: a
/// request's F4 follows its accepted, EventLoop::Admit), its value completed.
void AcceptRequest(OwnerRig &rig, const std::uint64_t request) {
  const SentRequest *sent = rig.engine.host.Find(request);
  ASSERT_NE(sent, nullptr);
  const std::string arm = AnswerArm(sent->arm);
  Deliver(rig.engine.loop,
          AcceptedOf(RequestRef{LinkId::kExecutionHost, request}, arm,
                     completion::Completed(completion::ArmTable(LinkPrefix(LinkId::kExecutionHost) + "Accepted", arm),
                                           {})));
  rig.engine.Settle();
}
/// The result `value` of the rig's request `request`, completed to its arm's
/// schema shape.
[[nodiscard]] Object CompletedResultValue(OwnerRig &rig, const std::uint64_t request, Object value) {
  const SentRequest *sent = rig.engine.host.Find(request);
  if (sent == nullptr) {
    ADD_FAILURE() << "no host request " << request;
    return value;
  }
  return completion::Completed(
      completion::ArmTable(LinkPrefix(LinkId::kExecutionHost) + "Result", AnswerArm(sent->arm)), std::move(value));
}
/// The frame's verified F4 row as the request's facts.
[[nodiscard]] RequestFacts FactsOf(const HeldEvent &fact) {
  RequestFacts facts;
  facts.assessment = fact.frame().l1_fact()->fact_as_operation_assessment()->value();
  return facts;
}

// KEEP-AS-REFERENCE test_production_ports.py::test_manual_recovery_request_sends_no_fresh_attempt_flag
// An operator's addressed replan sends the existing action, with no
// flag asking the native owner to start another motion attempt.
TEST(ProductionObservationReference, ManualReplanCarriesNoFreshAttemptFlag) {
  OwnerRig rig;
  const auto submit = rig.Submit("arm_move");
  const auto id = Int(static_cast<std::int64_t>(submit));
  AcceptRequest(rig, submit);
  const auto participant = Obj({{"state", Text("stopped")}, {"resources", Arr({Text("arm")})},
                                {"terminal_fact", Obj({{"kind", Text("preempted_by_addressed_stop")},
                                                       {"effect", Text("effect_settled")}})}});
  PostFact(rig.engine,
      "operation_assessment", {{"request_id", id}},
      {{"operation", Obj({{"state", Text("stopped")}, {"stop_event_id", Int(3)}, {"operation_id", id},
                          {"operation_revision", Int(2)}, {"participants", Arr({participant})}})},
       {"operation_id", id},
       {"recovery_assessment", Obj({{"recovery_class", Text("ordinary_operator_stop")},
                                    {"status", Text("retry_ready")}, {"assessment_revision", Int(2)},
                                    {"execution_state", Text("Stopped")}, {"stop_event_id", Int(3)},
                                    {"allowed_actions", Arr({Text("replan_from_stopped_state")})}})},
       {"recovery_participants", Arr({})}});
  rig.engine.Settle();
  rig.Result(submit, CompletedResultValue(rig, submit, {{"outcome", Text("interrupted")}}));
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
  rig.Result(sent.front()->request_id,
             CompletedResultValue(rig, sent.front()->request_id, {{"result", Obj({{"accepted", Flag(true)}})}}));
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
                         {"transition_capability", Text("sampled_only")},
                         {"runtime_unit_id", Text("unit")},
                         {"signal_descriptor_digest", Text("digest")},
                         {"target", Obj({{"component_id", Text("io.2")}, {"command_target_id", Text("io")}})}});
  for (const std::string scenario : {"available", "unavailable", "unbound"}) {
    SCOPED_TRACE(scenario);
    flatbuffers::FlatBufferBuilder document;
    document.Finish(flatbuffers::Offset<link::ProgramBindingDocument>(
        link::json_view::FromJson(document, link::json_view::TableIndex("ProgramBindingDocument"),
                                  BindingDocument(scenario == "unbound" ? Arr({}) : Arr({base})))
            .o));
    auto captured = ProgramBindingView::Read(
        *flatbuffers::GetRoot<link::ProgramBindingDocument>(document.GetBufferPointer()), nullptr, 3U);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<ProgramBindingView>>(captured));
    Rig rig({Key("output", "bool")});
    rig.services.binding = std::get<std::unique_ptr<ProgramBindingView>>(captured).get();
    auto action = rig.Make("io.get_input", {{"signal", signal}, {"output_key", Text("output")}});
    auto context = rig.Context();
    const auto enter = action->Enter(context);
    if (scenario == "unbound") {
      ASSERT_TRUE(enter.failed());
      EXPECT_EQ(enter.failure()->code(), "io_signal_unbound");
      EXPECT_TRUE(context.sent.empty());
      continue;
    }
    ASSERT_TRUE(enter.running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(context.Last().command, "query_target");
    EXPECT_EQ(Member(Member(context.Last().members, "query").as_object(), "signal"), signal);
    if (scenario == "unavailable") {
      const auto denied = JudgeAct(*action, context, RefusalOf(context.LastRef(), "io_signal_changed_outside_unavailable"));
      ASSERT_TRUE(denied.failed());
      EXPECT_EQ(denied.failure()->code(), "io_signal_changed_outside_unavailable");
    } else {
      const auto observation = Obj({{"schema_version", Text("manyforge.target_observation.v3")},
                                    {"program_binding_id", Text("binding")},
                                    {"kind", Text("io_signal")},
                                    {"signal", signal},
                                    {"value", Obj({{"quality", Text("fresh")}, {"value", Flag(true)}})}});
      EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"target_observation", observation}}))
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
  const auto error =
      Obj({{"code", Text("planning_failed")}, {"details", Obj({})}, {"producer", Text("kernel")}});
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
  const HeldEvent assessment = AssessmentFact(
      {{"operation", Obj(operation)}, {"recovery_assessment", Obj({{"recovery_class", Text("none")}})}});

  const RequestFacts facts = FactsOf(assessment);
  const auto snapshot = OperationSnapshotFromFacts(1U, facts);
  ASSERT_TRUE(snapshot.has_value());
  EXPECT_EQ(snapshot->state, OperationState::kFailed);
  // 0.5.0 (OD-470, typed facts): the snapshot views the operation and its
  // cause; the operation failure's members are read from them.
  ASSERT_TRUE(OperationFailureComplete(*snapshot));
  ASSERT_NE(snapshot->operation, nullptr);
  EXPECT_EQ(snapshot->operation->operation_id(), 101U);
  EXPECT_EQ(snapshot->operation->operation_revision(), 2U);
  CanonicalValue::Array resource_ids;
  for (const auto *participant : *snapshot->operation->participants())
    for (const auto *resource : *participant->resources())
      resource_ids.push_back(Text(resource->str()));
  EXPECT_EQ(CanonicalValue(resource_ids), resources);
  ASSERT_NE(snapshot->cause, nullptr);
  EXPECT_EQ(snapshot->cause->code()->string_view(), "planning_failed");
  EXPECT_EQ(snapshot->cause->details_type(), link::ErrorDetails::planning_failure);
  CanonicalValue::Array terminal_facts;
  ForEachTerminalFact(*snapshot->operation, [&](const TerminalFact terminal) {
    terminal_facts.push_back(Obj({{"kind", Text(link::EnumNameParticipantExecutionFactKind(terminal.kind))},
                                  {"effect", Text(link::EnumNameParticipantEffectKnowledge(terminal.effect))}}));
  });
  EXPECT_EQ(CanonicalValue(terminal_facts), Arr({fact}));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_an_observed_operation_carries_its_exact_state_and_residency
// A stopped operation stays interrupted as its pushed residency goes false.
TEST(ProductionObservationReference, StoppedOperationReportsBothResidencyValues) {
  const auto operation = Obj({{"operation_id", Int(101)}, {"operation_revision", Int(2)},
                              {"state", Text("stopped")}});
  for (const bool resident : {true, false}) {
    const HeldEvent assessment = AssessmentFact({{"operation", operation}, {"resident", Flag(resident)}});
    const RequestFacts facts = FactsOf(assessment);
    const auto snapshot = OperationSnapshotFromFacts(1U, facts);
    ASSERT_TRUE(snapshot.has_value());
    EXPECT_EQ(snapshot->state, OperationState::kInterrupted);
    EXPECT_EQ(snapshot->resident, resident);
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_running_motion_observes_the_pushed_table_without_reads
// Before any operation facts, then through repeated running facts, the
// motion stays in flight. The terminal frame ends it, with no query along
// the way and nothing sent after it (the Kernel retires it, OD-450).
TEST(ProductionObservationReference, MotionWaitsForItsPushedResultWithoutReads) {
  Rig rig({Outcome("n1")});
  auto action = rig.Make("motion.move_to_pose", Move());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const auto motion = context.LastRef();
  ASSERT_TRUE(JudgeAct(*action, context, CompleteAcceptedOf(context, motion, {{"operation_id", Int(101)}})).running());
  const auto executing = Obj({{"operation_id", Int(101)}, {"operation_revision", Int(1)},
                              {"state", Text("executing")}});
  for (int update = 0; update < 3; ++update) {
    EXPECT_TRUE(JudgeAct(*action, context, CompleteFactOf(motion, "operation_assessment",
                                                {{"operation", executing}, {"resident", Flag(true)}}))
                    .running());
    EXPECT_EQ(context.sent.size(), 1U);
    EXPECT_TRUE(rig.after.requests.empty());
  }
  const auto completed = Obj({{"operation_id", Int(101)}, {"operation_revision", Int(2)},
                              {"state", Text("completed")}});
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, motion, {{"outcome", Text("succeeded")},
                                                       {"operation", completed}})).succeeded());
  EXPECT_EQ(context.sent.size(), 1U);
  EXPECT_TRUE(rig.after.requests.empty());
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
  ASSERT_TRUE(JudgeAct(*action, context, CompleteAcceptedOf(context, motion, {{"operation_id", Int(101)}})).running());
  const auto operation = Obj({{"operation_id", Int(101)}, {"operation_revision", Int(2)},
                              {"state", Text("completed")}});
  ASSERT_TRUE(JudgeAct(*action, context, CompleteFactOf(motion, "operation_assessment",
                                              {{"operation", operation}, {"resident", Flag(true)}}))
                  .running());
  EXPECT_FALSE(action->End(context).ended());  // wait for its result
  EXPECT_EQ(context.sent.size(), 1U);
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, motion, {{"outcome", Text("succeeded")}, {"operation", operation}}))
                  .succeeded());
}

}  // namespace
}  // namespace manyforge::program_engine::test
