// S2.4: B's Stop outcome classification, ported (plan §4: carries over
// unchanged). Reference: merge-s1-obs manyforge_behavior/tests/
// test_stop_outcome_owner.py L85-157 (the classification cases), with the
// D9 changes of B-CARRYOVER §3: L85's phases become "not sent / sent", L91
// (withdrawn start) is deleted. Plus the snapshot built from pushed facts
// (D17), which replaces base's production-port mapping.

#include "manyforge_program_engine/stop_outcome.hpp"

#include "manyforge_program_engine/program_values.hpp"

#include <gtest/gtest.h>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

[[nodiscard]] CanonicalValue Text(const std::string &text) { return CanonicalValue(text); }

constexpr const char *kNode = "move";

[[nodiscard]] StopScope Scope(const bool held = true, const std::uint64_t revision = 4U) {
  StopScope scope;
  scope.hold_revision = revision;
  if (held)
    scope.held_nodes.insert(kNode);
  return scope;
}

/// test_stop_outcome_owner.py `_interrupted`.
[[nodiscard]] OperationSnapshot Interrupted(const std::string &recovery_class = "ordinary_operator_stop",
                                            const std::string &status = "retry_ready",
                                            const std::string &reason = "",
                                            std::optional<std::int64_t> stop_event = 3,
                                            std::optional<bool> resident = std::nullopt,
                                            std::vector<std::string> effects = {}) {
  OperationSnapshot snapshot;
  snapshot.task_id = 11U;
  snapshot.state = OperationState::kInterrupted;
  snapshot.assessment = Object{{"recovery_class", Text(recovery_class)},
                               {"status", Text(status)},
                               {"reason_code", Text(reason)},
                               {"execution_state", Text("Stopped")}};
  snapshot.stop_event_id = stop_event;
  snapshot.resident = resident;
  if (!effects.empty()) {
    CanonicalValue::Array facts;
    for (const auto &effect : effects)
      facts.emplace_back(Object{{"kind", Text("stopped")}, {"effect", Text(effect)}});
    snapshot.operation_failure = Object{{"terminal_facts", CanonicalValue(std::move(facts))}};
  }
  snapshot.reason_code = "operation_stopped";
  snapshot.message = "native operation was interrupted";
  return snapshot;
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
  for (const auto phase : {RequestPhase::kNone, RequestPhase::kSent})
    EXPECT_EQ(ClassifyStopOutcome(Facts(Interrupted(), phase), nullptr, Scope()).kind,
              StopOutcomeKind::kNone);
}

// L91 test_withdrawn_start_holds_when_held_else_fails_with_nothing_to_close:
// DELETED (D9: no withdrawal). Not ported.

// L102 (KEEP).
TEST(StopOutcomeClassification, OrdinaryOperatorStopHoldsWithBaseRequireArguments) {
  const OperationSnapshot task = Interrupted();
  const StopOutcome outcome = ClassifyStopOutcome(Facts(task), &*task.assessment, Scope());
  EXPECT_EQ(outcome.kind, StopOutcomeKind::kHoldIntervention);
  EXPECT_EQ(outcome.reason_code, std::optional<std::string>("operation_stopped"));
  EXPECT_EQ(outcome.policy_parameter, std::optional<std::string>("operator_stop_policy"));
  EXPECT_FALSE(outcome.details.has_value());
  EXPECT_EQ(outcome.owner_task_id, std::optional<std::uint64_t>(11U));
  EXPECT_EQ(outcome.assessment, task.assessment);
  EXPECT_EQ(outcome.snapshot, std::optional<OperationSnapshot>(task));
}

// L115 (KEEP).
TEST(StopOutcomeClassification, OperatorStopWithoutItsStopEventFails) {
  const StopOutcome outcome =
      ClassifyStopOutcome(Facts(Interrupted("ordinary_operator_stop", "retry_ready", "", std::nullopt)),
                          nullptr, Scope());
  EXPECT_EQ(outcome.kind, StopOutcomeKind::kFail);
  EXPECT_EQ(outcome.reason_code, std::optional<std::string>("owner_stop_identity_missing"));
}

// L122 (KEEP, OD-396): decided at once with the pending assessment.
TEST(StopOutcomeClassification, PendingCleanupDecidesAtOnceWithItsAssessment) {
  const OperationSnapshot task = Interrupted("ordinary_operator_stop", "waiting", "terminal_cleanup_pending");
  EXPECT_TRUE(AssessmentPending(&*task.assessment));
  const StopOutcome outcome = ClassifyStopOutcome(Facts(task), nullptr, Scope());
  EXPECT_EQ(outcome.kind, StopOutcomeKind::kHoldIntervention);
  EXPECT_EQ(outcome.policy_parameter, std::optional<std::string>("operator_stop_policy"));
  EXPECT_TRUE(AssessmentPending(outcome.assessment ? &*outcome.assessment : nullptr));
  for (const char *recovery_class : {"ordinary_program_stop", "runtime_collision", "unknown_fault"}) {
    const OperationSnapshot other = Interrupted(recovery_class, "waiting", "terminal_cleanup_pending");
    const StopOutcome failed = ClassifyStopOutcome(Facts(other), nullptr, Scope());
    EXPECT_EQ(failed.kind, StopOutcomeKind::kFail) << recovery_class;
    EXPECT_TRUE(AssessmentPending(failed.assessment ? &*failed.assessment : nullptr));
  }
}

// L139 (KEEP).
TEST(StopOutcomeClassification, ProgramStopAndCollisionFailWithTheirCause) {
  for (const char *recovery_class : {"ordinary_program_stop", "runtime_collision", "unknown_fault"}) {
    const OperationSnapshot task =
        Interrupted(recovery_class, "retry_ready", "", 3, std::nullopt, {"effect_uncertain"});
    const StopOutcome outcome = ClassifyStopOutcome(Facts(task), nullptr, Scope());
    EXPECT_EQ(outcome.kind, StopOutcomeKind::kFail) << recovery_class;
    EXPECT_EQ(outcome.failure, task.operation_failure);
    EXPECT_EQ(outcome.snapshot, std::optional<OperationSnapshot>(task));
  }
}

// L148 (KEEP).
TEST(StopOutcomeClassification, RetiredNewcomerWithoutEffectHoldsBeforeAdmissionOnlyWhenHeld) {
  const OperationSnapshot task =
      Interrupted("ordinary_program_stop", "retry_ready", "", 3, false, {"no_effect", "effect_settled"});
  const StopOutcome held = ClassifyStopOutcome(Facts(task), nullptr, Scope());
  EXPECT_EQ(held.kind, StopOutcomeKind::kHoldAdmission);
  EXPECT_EQ(held.hold_revision, std::optional<std::uint64_t>(4U));
  EXPECT_EQ(ClassifyStopOutcome(Facts(task), nullptr, Scope(false)).kind, StopOutcomeKind::kFail);
}

// L157 (KEEP).
TEST(StopOutcomeClassification, CompletedOrRunningTasksRecordNothing) {
  for (const auto state : {OperationState::kActive, OperationState::kSucceeded}) {
    OperationSnapshot task;
    task.task_id = 11U;
    task.state = state;
    EXPECT_EQ(ClassifyStopOutcome(Facts(task), nullptr, Scope()).kind, StopOutcomeKind::kNone);
  }
}

// --- D17: the snapshot from pushed facts (base production_ports.py 3180-3240). ---

/// F4's value as the host sends it (S1.6 `EngineFactOperations`; the
/// operation as execution_host_responses.cpp `EncodeOperationState`).
[[nodiscard]] Object F4(const std::string &state, const std::string &recovery_class,
                        const std::string &status = "action_required",
                        const std::string &effect = "effect_settled") {
  Object participant{{"state", Text(state)},
                     {"resources", CanonicalValue(CanonicalValue::Array{Text("arm")})},
                     {"terminal_error",
                      CanonicalValue(Object{{"code", Text("program_motion_stopped")},
                                            {"message", Text("the Program stopped it")}})}};
  if (!effect.empty())
    participant.emplace_back("terminal_fact",
                             CanonicalValue(Object{{"kind", Text("stopped")}, {"effect", Text(effect)}}));
  return {{"operation", CanonicalValue(Object{{"state", Text(state)},
                                              {"stop_event_id", IntegerValue(5)},
                                              {"operation_id", IntegerValue(9)},
                                              {"operation_revision", IntegerValue(2)},
                                              {"participants", CanonicalValue(CanonicalValue::Array{
                                                                   CanonicalValue(std::move(participant))})}})},
          {"operation_id", IntegerValue(9)},
          {"recovery_assessment",
           CanonicalValue(Object{{"recovery_class", Text(recovery_class)}, {"status", Text(status)},
                                 {"reason_code", Text(status == "waiting" ? "terminal_cleanup_pending" : "")},
                                 {"execution_state", Text("Stopped")}, {"stop_event_id", IntegerValue(5)}})},
          {"recovery_participants", CanonicalValue(CanonicalValue::Array{})}};
}

TEST(StopOutcomeFacts, AnOperatorStopAssessmentMapsToTheOperatorStopPolicyHold) {
  const Object fact = F4("stopped", "ordinary_operator_stop");
  const auto snapshot = OperationSnapshotFromFacts(1U, &fact, nullptr);
  ASSERT_TRUE(snapshot.has_value());
  EXPECT_EQ(snapshot->state, OperationState::kInterrupted);
  EXPECT_EQ(snapshot->stop_event_id, std::optional<std::int64_t>(5));
  EXPECT_EQ(snapshot->authored_failure_policy_parameter, std::optional<std::string>("operator_stop_policy"));
  EXPECT_EQ(ClassifyStopOutcome(Facts(snapshot), nullptr, Scope()).kind, StopOutcomeKind::kHoldIntervention);
}

TEST(StopOutcomeFacts, AProgramStopTakesTheTerminalErrorAsItsCause) {
  const Object fact = F4("stopped", "ordinary_program_stop");
  const auto snapshot = OperationSnapshotFromFacts(1U, &fact, nullptr);
  ASSERT_TRUE(snapshot.has_value());
  const StopOutcome outcome = ClassifyStopOutcome(Facts(snapshot), nullptr, Scope());
  EXPECT_EQ(outcome.kind, StopOutcomeKind::kFail);
  EXPECT_EQ(outcome.reason_code, std::optional<std::string>("program_motion_stopped"));
  ASSERT_TRUE(outcome.failure.has_value());
}

TEST(StopOutcomeFacts, AnOperationStillStoppingDecidesNothing) {
  const Object fact = F4("stopping", "ordinary_operator_stop", "waiting", "");
  const auto snapshot = OperationSnapshotFromFacts(1U, &fact, nullptr);
  ASSERT_TRUE(snapshot.has_value());
  EXPECT_EQ(snapshot->state, OperationState::kActive);
  EXPECT_EQ(ClassifyStopOutcome(Facts(snapshot), nullptr, Scope()).kind, StopOutcomeKind::kNone);
}

TEST(StopOutcomeFacts, TheRunScopeNamesItsNodesByCaptureIndex) {
  const Object value{
      {"scope", CanonicalValue(Object{{"hold_revision", IntegerValue(7)},
                                      {"held_node_indices", CanonicalValue(CanonicalValue::Array{IntegerValue(1)})},
                                      {"stopping_node_indices", CanonicalValue(CanonicalValue::Array{IntegerValue(1)})},
                                      {"faulted_node_indices", CanonicalValue(CanonicalValue::Array{})},
                                      {"ready_node_indices", CanonicalValue(CanonicalValue::Array{IntegerValue(0)})}})},
      {"program_run_hold", CanonicalValue(Object{{"frozen", Text("none")}})}};
  const auto scope = StopScopeFromFact(value, {"a", "b"});
  ASSERT_TRUE(scope.has_value());
  EXPECT_EQ(scope->hold_revision, std::optional<std::uint64_t>(7U));
  EXPECT_TRUE(scope->held_nodes.contains("b"));
  EXPECT_TRUE(scope->stopping_nodes.contains("b"));
  EXPECT_TRUE(scope->ready_nodes.contains("a"));
}

}  // namespace
}  // namespace manyforge::program_engine::test
