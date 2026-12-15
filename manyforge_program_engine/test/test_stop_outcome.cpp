// S2.4: B's Stop outcome classification, ported (plan §4: carries over
// unchanged). Reference: merge-s1-obs manyforge_behavior/tests/
// test_stop_outcome_owner.py L85-157 (the classification cases), with the
// D9 changes of B-CARRYOVER §3: L85's phases become "not sent / sent", L91
// (withdrawn start) is deleted. Plus the snapshot built from pushed facts
// (D17), which replaces base's production-port mapping.
//
// 0.5.0: the facts are typed (RequestFacts views over verified tables). A
// case writes the members it means as today's JSON; the schema's reader
// (schema_json::FromCanonicalValue) builds the table, the members the case
// does not name taken at their schema defaults (Complete).

#include "link_frame_support.hpp"

#include "manyforge_program_engine/stop_outcome.hpp"

#include "manyforge_program_engine/program_values.hpp"

#include <manyforge_link_schema/schema_json.hpp>

#include <gtest/gtest.h>

#include <memory>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;
using Array = CanonicalValue::Array;

constexpr const char *kNode = "move";

[[nodiscard]] StopScope Scope(const bool held = true, const std::uint64_t revision = 4U) {
  StopScope scope;
  scope.hold_revision = revision;
  if (held)
    scope.held_nodes.insert(kNode);
  return scope;
}

[[nodiscard]] CanonicalValue Assessment(const std::string &recovery_class, const std::string &status,
                                        const std::string &reason, const std::int64_t stop_event = 0) {
  return CanonicalValue(Object{{"recovery_class", Text(recovery_class)},
                               {"status", Text(status)},
                               {"reason_code", Text(reason)},
                               {"execution_state", Text("Stopped")},
                               {"stop_event_id", IntegerValue(stop_event)}});
}

/// test_stop_outcome_owner.py `_interrupted`: the snapshot and the typed
/// facts it views (kept alive with it).
struct Task {
  std::shared_ptr<OwnedTable> assessment;
  std::shared_ptr<OwnedTable> operation;
  OperationSnapshot snapshot;
};

[[nodiscard]] Task Interrupted(const std::string &recovery_class = "ordinary_operator_stop",
                               const std::string &status = "retry_ready", const std::string &reason = "",
                               std::optional<std::int64_t> stop_event = 3,
                               std::optional<bool> resident = std::nullopt,
                               const std::vector<std::string> &effects = {}) {
  Task task;
  task.assessment =
      std::make_shared<OwnedTable>(OwnedTable::Complete("RecoveryAssessment", Assessment(recovery_class, status, reason)));
  task.snapshot.task_id = 11U;
  task.snapshot.state = OperationState::kInterrupted;
  task.snapshot.assessment = task.assessment->as<link::RecoveryAssessment>();
  task.snapshot.stop_event_id = stop_event;
  task.snapshot.resident = resident;
  if (!effects.empty()) {
    Array participants;
    for (const auto &effect : effects)
      participants.emplace_back(Object{{"state", Text("stopped")},
                                       {"resources", CanonicalValue(Array{Text("arm")})},
                                       {"terminal_fact", CanonicalValue(Object{{"kind", Text("preempted_by_addressed_stop")},
                                                                               {"effect", Text(effect)}})}});
    task.operation = std::make_shared<OwnedTable>(OwnedTable::Complete(
        "OperationState", CanonicalValue(Object{{"state", Text("stopped")},
                                                {"operation_revision", IntegerValue(1)},
                                                {"participants", CanonicalValue(std::move(participants))}})));
    task.snapshot.operation = task.operation->as<link::OperationState>();
  }
  task.snapshot.reason_code = "operation_stopped";
  return task;
}

[[nodiscard]] NodeStopFacts Facts(std::optional<OperationSnapshot> snapshot,
                                  const RequestPhase phase = RequestPhase::kAnswered) {
  NodeStopFacts facts;
  facts.node_instance_id = kNode;
  facts.request_phase = phase;
  facts.snapshot = std::move(snapshot);
  return facts;
}

// L85 (CHANGED by D9: none / queued / in_flight become not entered / sent).
TEST(StopOutcomeClassification, RequestsNotAnsweredRecordNothing) {
  const Task task = Interrupted();
  for (const auto phase : {RequestPhase::kNone, RequestPhase::kSent})
    EXPECT_EQ(ClassifyStopOutcome(Facts(task.snapshot, phase), Scope()).kind, StopOutcomeKind::kNone);
}

// L91 test_withdrawn_start_holds_when_held_else_fails_with_nothing_to_close:
// DELETED (D9: no withdrawal). Not ported.

// L102 (KEEP). The deciding row's assessment is the recorder's copy
// (OD-491 157 option iii): the outcome says it carries one.
TEST(StopOutcomeClassification, OrdinaryOperatorStopHoldsWithBaseRequireArguments) {
  const Task task = Interrupted();
  const StopOutcome outcome = ClassifyStopOutcome(Facts(task.snapshot), Scope());
  EXPECT_EQ(outcome.kind, StopOutcomeKind::kHoldIntervention);
  EXPECT_EQ(outcome.reason_code, std::optional<std::string>("operation_stopped"));
  EXPECT_TRUE(outcome.cause.empty());  // the reason is the state's own
  EXPECT_EQ(outcome.policy_parameter, std::optional<std::string>("operator_stop_policy"));
  EXPECT_EQ(outcome.owner_task_id, std::optional<std::uint64_t>(11U));
  EXPECT_TRUE(outcome.has_assessment);
  EXPECT_EQ(outcome.stop_event_id, std::optional<std::int64_t>(3));
}

// L115 (KEEP).
TEST(StopOutcomeClassification, OperatorStopWithoutItsStopEventFails) {
  const Task task = Interrupted("ordinary_operator_stop", "retry_ready", "", std::nullopt);
  const StopOutcome outcome = ClassifyStopOutcome(Facts(task.snapshot), Scope());
  EXPECT_EQ(outcome.kind, StopOutcomeKind::kFail);
  EXPECT_EQ(outcome.reason_code, std::optional<std::string>("owner_stop_identity_missing"));
}

TEST(StopOutcomeClassification, OnlyTheDecidedAssessmentSuppliesAStopOutcome) {
  for (const char *early : {"ordinary_operator_stop", "ordinary_program_stop", "runtime_collision", "unknown_fault"}) {
    const Task pending = Interrupted(early, "waiting", "terminal_cleanup_pending");
    EXPECT_TRUE(AssessmentPending(pending.snapshot.assessment));
    EXPECT_EQ(ClassifyStopOutcome(Facts(pending.snapshot), Scope()).kind, StopOutcomeKind::kNone) << early;
  }
  const Task decided = Interrupted("ordinary_operator_stop", "retry_ready", "");
  const StopOutcome outcome = ClassifyStopOutcome(Facts(decided.snapshot), Scope());
  EXPECT_EQ(outcome.kind, StopOutcomeKind::kHoldIntervention);
  EXPECT_TRUE(outcome.has_assessment);
  EXPECT_FALSE(AssessmentPending(nullptr));
}

// L139 (KEEP). The failure's terminal facts are the snapshot's operation's
// (the recorder reads them from it: ForEachTerminalFact).
TEST(StopOutcomeClassification, ProgramStopAndCollisionFailWithTheirCause) {
  for (const char *recovery_class : {"ordinary_program_stop", "runtime_collision", "unknown_fault"}) {
    const Task task = Interrupted(recovery_class, "retry_ready", "", 3, std::nullopt, {"effect_uncertain"});
    const StopOutcome outcome = ClassifyStopOutcome(Facts(task.snapshot), Scope());
    EXPECT_EQ(outcome.kind, StopOutcomeKind::kFail) << recovery_class;
    EXPECT_EQ(outcome.reason_code, std::optional<std::string>("operation_stopped")) << recovery_class;
    EXPECT_EQ(outcome.owner_task_id, std::optional<std::uint64_t>(11U)) << recovery_class;
    EXPECT_EQ(outcome.stop_event_id, std::optional<std::int64_t>(3)) << recovery_class;
    std::vector<TerminalFact> facts;
    ForEachTerminalFact(*task.snapshot.operation, [&](const TerminalFact &fact) { facts.push_back(fact); });
    EXPECT_EQ(facts, (std::vector<TerminalFact>{{link::ParticipantExecutionFactKind::preempted_by_addressed_stop,
                                                 link::ParticipantEffectKnowledge::effect_uncertain}}));
  }
}

// L148 (KEEP).
TEST(StopOutcomeClassification, RetiredNewcomerWithoutEffectHoldsBeforeAdmissionOnlyWhenHeld) {
  const Task task = Interrupted("ordinary_program_stop", "retry_ready", "", 3, false, {"no_effect", "effect_settled"});
  EXPECT_TRUE(StoppedUnstarted(task.snapshot));
  const StopOutcome held = ClassifyStopOutcome(Facts(task.snapshot), Scope());
  EXPECT_EQ(held.kind, StopOutcomeKind::kHoldAdmission);
  EXPECT_EQ(held.hold_revision, std::optional<std::uint64_t>(4U));
  EXPECT_EQ(ClassifyStopOutcome(Facts(task.snapshot), Scope(false)).kind, StopOutcomeKind::kFail);
}

// L157 (KEEP).
TEST(StopOutcomeClassification, CompletedOrRunningTasksRecordNothing) {
  for (const auto state : {OperationState::kActive, OperationState::kSucceeded}) {
    OperationSnapshot task;
    task.task_id = 11U;
    task.state = state;
    EXPECT_EQ(ClassifyStopOutcome(Facts(task), Scope()).kind, StopOutcomeKind::kNone);
  }
}

// --- D17: the snapshot from pushed facts (base production_ports.py 3180-3240). ---

/// F4's value as the host sends it (S1.6 `EngineFactOperations`; the
/// operation as execution_host_responses.cpp `EncodeOperationState`).
[[nodiscard]] CanonicalValue F4(const std::string &state, const std::string &recovery_class,
                                const std::string &status = "action_required",
                                const std::string &effect = "effect_settled") {
  Object participant{{"state", Text(state)},
                     {"resources", CanonicalValue(Array{Text("arm")})},
                     {"terminal_error",
                      CanonicalValue(Object{{"code", Text("program_motion_stopped")},
                                            {"details", CanonicalValue(Object{})}})}};
  if (!effect.empty())
    participant.emplace_back("terminal_fact",
                             CanonicalValue(Object{{"kind", Text("preempted_by_addressed_stop")}, {"effect", Text(effect)}}));
  return CanonicalValue(Object{
      {"operation", CanonicalValue(Object{{"state", Text(state)},
                                          {"stop_event_id", IntegerValue(5)},
                                          {"operation_id", IntegerValue(9)},
                                          {"operation_revision", IntegerValue(2)},
                                          {"participants", CanonicalValue(Array{CanonicalValue(std::move(participant))})}})},
      {"operation_id", IntegerValue(9)},
      {"recovery_assessment", Assessment(recovery_class, status, status == "waiting" ? "terminal_cleanup_pending" : "", 5)},
      {"recovery_participants", CanonicalValue(Array{})},
      // The row's `resident` is always on the wire (a bool): still resident.
      {"resident", CanonicalValue(true)}});
}

/// One F4 row (OperationAssessmentValue), completed.
using Row = OwnedTable;
[[nodiscard]] Row RowOf(const CanonicalValue &f4) { return OwnedTable::Complete("OperationAssessmentValue", f4); }

[[nodiscard]] RequestFacts FactsOf(const Row &row) {
  RequestFacts facts;
  facts.assessment = row.as<link::OperationAssessmentValue>();
  return facts;
}

TEST(StopOutcomeFacts, AnOperatorStopAssessmentMapsToTheOperatorStopPolicyHold) {
  const Row row = RowOf(F4("stopped", "ordinary_operator_stop"));
  const auto snapshot = OperationSnapshotFromFacts(1U, FactsOf(row));
  ASSERT_TRUE(snapshot.has_value());
  EXPECT_EQ(snapshot->state, OperationState::kInterrupted);
  EXPECT_EQ(snapshot->stop_event_id, std::optional<std::int64_t>(5));
  EXPECT_TRUE(snapshot->pause_for_operator_stop);
  EXPECT_EQ(ClassifyStopOutcome(Facts(snapshot), Scope()).kind, StopOutcomeKind::kHoldIntervention);
}

TEST(StopOutcomeFacts, AProgramStopTakesTheTerminalErrorAsItsCause) {
  const Row row = RowOf(F4("stopped", "ordinary_program_stop"));
  const auto snapshot = OperationSnapshotFromFacts(1U, FactsOf(row));
  ASSERT_TRUE(snapshot.has_value());
  ASSERT_NE(snapshot->cause, nullptr);
  const StopOutcome outcome = ClassifyStopOutcome(Facts(snapshot), Scope());
  EXPECT_EQ(outcome.kind, StopOutcomeKind::kFail);
  EXPECT_EQ(outcome.reason_code, std::optional<std::string>("program_motion_stopped"));
  // The cause is the terminal error itself, typed (C18), not its text.
  EXPECT_EQ(outcome.cause.code(), "program_motion_stopped");
  EXPECT_EQ(outcome.cause.error().details_type(), snapshot->cause->details_type());
  EXPECT_TRUE(OperationFailureComplete(*snapshot));
}

TEST(StopOutcomeFacts, AnOperationStillStoppingDecidesNothing) {
  const Row row = RowOf(F4("stopping", "ordinary_operator_stop", "waiting", ""));
  const auto snapshot = OperationSnapshotFromFacts(1U, FactsOf(row));
  ASSERT_TRUE(snapshot.has_value());
  EXPECT_EQ(snapshot->state, OperationState::kActive);
  EXPECT_EQ(ClassifyStopOutcome(Facts(snapshot), Scope()).kind, StopOutcomeKind::kNone);
}

TEST(StopOutcomeFacts, ANewerRowSupersedesTheResultOnlyForTheSameOperationAndStop) {
  const Row row = RowOf(F4("stopped", "ordinary_operator_stop", "retry_ready"));
  for (const std::int64_t operation_id : {9, 10}) {
    for (const std::optional<std::int64_t> stop_event_id :
         {std::optional<std::int64_t>{}, std::optional<std::int64_t>{5}, std::optional<std::int64_t>{6}}) {
      const auto stop_event = stop_event_id ? IntegerValue(*stop_event_id) : CanonicalValue();
      for (const std::int64_t revision : {1, 2, 3}) {
        SCOPED_TRACE(::testing::Message() << operation_id << '/' << stop_event_id.value_or(0) << '/' << revision);
        const OwnedTable result = OwnedTable::Complete(
            "SubmitResult",
            CanonicalValue(Object{
                {"outcome", Text("succeeded")},
                {"operation", CanonicalValue(Object{{"state", Text("completed")},
                                                     {"operation_id", IntegerValue(operation_id)},
                                                     {"operation_revision", IntegerValue(revision)},
                                                     {"stop_event_id", stop_event}})}}));
        RequestFacts facts = FactsOf(row);
        facts.result = result.as<link::SubmitResult>();
        const bool superseded = operation_id == 9 && stop_event_id == 5 && revision == 1;
        const auto snapshot = OperationSnapshotFromFacts(1U, facts);
        ASSERT_TRUE(snapshot.has_value());
        EXPECT_EQ(snapshot->operation, superseded ? facts.assessment->operation() : facts.result->operation());
        EXPECT_EQ(snapshot->stop_event_id, stop_event_id);
        EXPECT_EQ(snapshot->assessment, superseded ? facts.assessment->recovery_assessment() : nullptr);
        EXPECT_EQ(OperationStateOf(facts), superseded ? OperationState::kInterrupted : OperationState::kSucceeded);
      }
    }
  }
}

TEST(StopOutcomeFacts, OperationStateOfIsTheSnapshotsStateForTheSameFacts) {
  // C2 (RunOwner::CountOperation): the state without the snapshot. The F4
  // cases above, a failed state, a result over its F4, and no result
  // operation over no row. (An unmapped state is not writable: the schema's
  // enum names the host's states only.)
  const OwnedTable result = OwnedTable::Complete(
      "SubmitResult", CanonicalValue(Object{{"outcome", Text("succeeded")},
                                            {"operation", CanonicalValue(Object{{"state", Text("completed")}})}}));
  const std::vector<std::shared_ptr<Row>> rows{
      std::make_shared<Row>(RowOf(F4("stopped", "ordinary_operator_stop"))),
      std::make_shared<Row>(RowOf(F4("stopped", "ordinary_program_stop"))),
      std::make_shared<Row>(RowOf(F4("stopping", "ordinary_operator_stop", "waiting", ""))),
      std::make_shared<Row>(RowOf(F4("failed", "ordinary_program_stop"))),
      std::make_shared<Row>(RowOf(F4("intervention_required", "runtime_collision"))),
      std::make_shared<Row>(RowOf(F4("executing", "ordinary_operator_stop"))),
      std::make_shared<Row>(RowOf(F4("unknown", "ordinary_operator_stop"))),
  };
  for (const auto &row : rows) {
    for (const bool carried : {false, true}) {
      RequestFacts facts = FactsOf(*row);
      if (carried)
        facts.result = result.as<link::SubmitResult>();
      const auto snapshot = OperationSnapshotFromFacts(1U, facts);
      const auto state = OperationStateOf(facts);
      ASSERT_EQ(state.has_value(), snapshot.has_value());
      if (snapshot.has_value()) {
        EXPECT_EQ(*state, snapshot->state);
      }
    }
  }
  EXPECT_FALSE(OperationStateOf(RequestFacts{}).has_value());
  RequestFacts only_result;
  only_result.result = result.as<link::SubmitResult>();
  EXPECT_EQ(OperationStateOf(only_result), std::optional<OperationState>(OperationState::kSucceeded));
  EXPECT_EQ(OperationSnapshotFromFacts(1U, only_result)->state, OperationState::kSucceeded);
}

TEST(StopOutcomeFacts, TheRunScopeNamesItsNodesByCaptureIndex) {
  const OwnedTable value = OwnedTable::Complete(
      "RunScopeValue",
      CanonicalValue(Object{
          {"scope", CanonicalValue(Object{{"hold_revision", IntegerValue(7)},
                                          {"held_node_indices", CanonicalValue(Array{IntegerValue(1)})},
                                          {"stopping_node_indices", CanonicalValue(Array{IntegerValue(1)})},
                                          {"faulted_node_indices", CanonicalValue(Array{})},
                                          {"ready_node_indices", CanonicalValue(Array{IntegerValue(0)})}})},
          {"program_run_hold", CanonicalValue(Object{{"frozen", Text("none")}})}}));
  const StopScope scope = StopScopeFromFact(*value.as<link::RunScopeValue>(), {"a", "b"});
  EXPECT_EQ(scope.hold_revision, std::optional<std::uint64_t>(7U));
  EXPECT_TRUE(scope.held_nodes.contains("b"));
  EXPECT_TRUE(scope.stopping_nodes.contains("b"));
  EXPECT_TRUE(scope.ready_nodes.contains("a"));
  // program_runtime.py 1376-1410: ready nodes are held too.
  EXPECT_TRUE(scope.held_nodes.contains("a"));
}

}  // namespace
}  // namespace manyforge::program_engine::test
