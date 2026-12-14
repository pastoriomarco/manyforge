#include <gtest/gtest.h>
#include <manyforge_core/types/typed_error.hpp>

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/io_rule_outcome_codec.hpp>

#include "io_rule_outcome_fixture.hpp"

namespace manyforge::core {
namespace {
TEST(IoRuleOutcomeCodecTest, PreservesFullWidthUsedValuesAndIndependentStopFacts) {
  auto state = rule_codec_test::State();
  const auto& outcomes = state.participants.front().io_rule_outcomes;
  const auto encoded = EncodeIoRuleOutcomes(outcomes);
  ASSERT_TRUE(encoded.ok()) << ErrorJson(encoded.error());
  EXPECT_NE(encoded.value().find("18446744073709551615"), std::string::npos);
  EXPECT_NE(encoded.value().find("-9223372036854775808"), std::string::npos);
  const auto decoded = DecodeIoRuleOutcomes(encoded.value());
  ASSERT_TRUE(decoded.ok()) << ErrorJson(decoded.error());
  EXPECT_EQ(decoded.value(), outcomes);
  const auto& actual = decoded.value().front();
  EXPECT_EQ(actual.stop_result, StopEventResult::kStoppedEscalated);
  EXPECT_EQ(actual.terminal_cause, MotionExecutionTerminalCause::kSignalTrip);
  EXPECT_EQ(actual.evidence.trip->blackboard->values.size(), 5U);
  EXPECT_EQ(std::get<std::string>(*actual.evidence.trip->blackboard->values.back()->value).size(),
            5000U);
  // Decoder owns only the compact used values, with deep equality and no alias
  // into the producer's full source snapshot or original entries.
  EXPECT_NE(actual.evidence.trip->blackboard->values.front().get(),
            outcomes.front().evidence.trip->blackboard->values.front().get());
  EXPECT_EQ(EncodeIoRuleOutcomes(decoded.value()).value(), encoded.value());
}
TEST(IoRuleOutcomeCodecTest, BaselineTripDoesNotFabricateCausalAcquisition) {
  auto state = rule_codec_test::State();
  auto& outcome = state.participants.front().io_rule_outcomes.front();
  outcome.evidence.trip->triggering_acquisition.reset();
  outcome.arbitration_disposition.reset();
  auto bytes = EncodeIoRuleOutcomes(state.participants.front().io_rule_outcomes);
  ASSERT_TRUE(bytes.ok());
  EXPECT_EQ(bytes.value().find("arbitration_disposition"), std::string::npos);
  auto decoded = DecodeIoRuleOutcomes(bytes.value());
  ASSERT_TRUE(decoded.ok());
  EXPECT_FALSE(decoded.value().front().evidence.trip->triggering_acquisition);
}
TEST(IoRuleOutcomeCodecTest, CausalSignalAndSupportingBlackboardRemainDistinctWithLossFacts) {
  auto state = rule_codec_test::State();
  auto& outcome = state.participants.front().io_rule_outcomes.front();
  auto& trip = *outcome.evidence.trip;
  const InterruptSourceId physical("door.source");
  const IoSourceIncarnation epoch("door.epoch");
  const IoSourceCursorDTO cursor{UINT64_MAX, physical,
                                 UINT64_MAX};
  trip.source_cursors.push_back(cursor);
  trip.matched_samples.push_back({{{ControllableComponentId("robot.1"), "door"},
                                   physical,
                                   epoch,
                                   123U,
                                   IoSampleValidity::kValid,
                                   false,
                                   std::nullopt},
                                  INT64_MAX});
  trip.triggering_acquisition = IoRuleAcquisitionKeyDTO{physical, epoch, 123U, cursor};
  IoIngressLossBarrierDTO barrier{physical, epoch, INT64_MAX - 1, INT64_MAX, 123U,      true,
                                  true,     false, true,          true,      UINT64_MAX};
  auto overflow = MakeError("overflow");
  SetExternalText(overflow, "actual ingress rejected");
  outcome.evidence.source_losses.push_back(
      {outcome.registration, physical, epoch, cursor, IoRuleSourceFailureKind::kContinuityLoss,
       IoSourceLossDTO{IoSourceLossReason::kIngressOverflow, 123U, 124U, 130U, overflow, barrier},
       std::nullopt, INT64_MAX});
  auto encoded = EncodeIoRuleOutcomes(state.participants.front().io_rule_outcomes);
  ASSERT_TRUE(encoded.ok()) << ErrorJson(encoded.error());
  EXPECT_NE(encoded.value().find("\"controllable_component_id\":\"robot.1\""),
            std::string::npos);
  EXPECT_EQ(encoded.value().find("\"component_id\""), std::string::npos);
  auto old_key = encoded.value();
  const auto key_at = old_key.find("\"controllable_component_id\":\"robot.1\"");
  ASSERT_NE(key_at, std::string::npos);
  old_key.replace(key_at, std::string("\"controllable_component_id\"").size(),
                  "\"component_id\"");
  const auto renamed = DecodeIoRuleOutcomes(old_key);
  ASSERT_FALSE(renamed.ok());
  EXPECT_EQ(renamed.error().code, "io_rule_outcome_invalid");
  const auto* renamed_problem = DetailsOf<manyforge::link::ErrorDetailsValidationProblemT>(renamed.error());
  ASSERT_NE(renamed_problem, nullptr);
  ASSERT_TRUE(renamed_problem->problem);
  EXPECT_EQ(renamed_problem->problem->problem, ProblemKind::missing);
  EXPECT_EQ(renamed_problem->problem->path.rfind("[0].", 0), 0U) << renamed_problem->problem->path;
  const auto decoded = DecodeIoRuleOutcomes(encoded.value());
  ASSERT_TRUE(decoded.ok());
  // OD-511 (a): the source loss's error keeps its code (it has no reason).
  auto expected = state.participants.front().io_rule_outcomes;
  expected.front().evidence.source_losses.back().source_loss->error = MakeError("overflow");
  EXPECT_EQ(decoded.value(), expected);
  EXPECT_EQ(decoded.value().front().evidence.trip->triggering_acquisition->source_id, physical);
  EXPECT_EQ(decoded.value().front().evidence.trip->blackboard->message_sequence, UINT64_MAX);
  EXPECT_EQ(decoded.value()
                .front()
                .evidence.source_losses.back()
                .source_loss->ingress_barrier->middleware_reported_lost_messages,
            UINT64_MAX);
}
TEST(IoRuleOutcomeCodecTest, RowEvaluationAndSampleErrorsAreCodeAndReasonOnly) {
  // OD-511 (a): an error leaves the Kernel as {code, reason}; the whole error
  // stays in the participant's terminal error.
  // CHANGED-BY: error-text slice (OD-516/518): the pre-OD-511 stored form
  // ({code, message, details}) is no longer read; it is refused.
  auto state = rule_codec_test::State();
  auto& outcome = state.participants.front().io_rule_outcomes.front();
  outcome.error = MakeError("interrupt_fault", ErrorReason::io_rule_fault_terminal);
  SetExternalText(*outcome.error, "controller text");
  outcome.evidence.evaluation_error =
      MakeError("invalid_request", ErrorReason::io_condition_input_unknown);
  const auto encoded = EncodeIoRuleOutcomes(state.participants.front().io_rule_outcomes);
  ASSERT_TRUE(encoded.ok()) << ErrorJson(encoded.error());
  EXPECT_NE(encoded.value().find(R"("error":{"code":"interrupt_fault","reason":"io_rule_fault_terminal"})"),
            std::string::npos);
  EXPECT_NE(encoded.value().find(
                R"("evaluation_error":{"code":"invalid_request","reason":"io_condition_input_unknown"})"),
            std::string::npos);
  EXPECT_EQ(encoded.value().find("controller text"), std::string::npos);
  EXPECT_EQ(encoded.value().find(R"("details")"), std::string::npos);
  EXPECT_EQ(encoded.value().find(R"("message")"), std::string::npos);
  const auto decoded = DecodeIoRuleOutcomes(encoded.value());
  ASSERT_TRUE(decoded.ok()) << ErrorJson(decoded.error());
  const auto narrow = MakeError("interrupt_fault", ErrorReason::io_rule_fault_terminal);
  EXPECT_EQ(decoded.value().front().error, narrow);
  auto stored = encoded.value();
  const std::string now_form = R"({"code":"interrupt_fault","reason":"io_rule_fault_terminal"})";
  stored.replace(stored.find(now_form), now_form.size(),
                 R"({"code":"interrupt_fault","details":{"policy_id":"pick.complete","reason":"io_rule_fault_terminal"},"message":"Configured operation fault rule matched"})");
  const auto old = DecodeIoRuleOutcomes(stored);
  ASSERT_FALSE(old.ok());
  EXPECT_EQ(old.error().code, "io_rule_outcome_invalid");
  auto unknown_reason = encoded.value();
  unknown_reason.replace(unknown_reason.find(now_form), now_form.size(),
                         R"({"code":"interrupt_fault","reason":"no_such_reason_token"})");
  EXPECT_FALSE(DecodeIoRuleOutcomes(unknown_reason).ok());
}
TEST(IoRuleOutcomeCodecTest, RejectsRelabelingNullEntriesAndContradictoryFrames) {
  const auto original = rule_codec_test::State();
  auto state = original;
  state.participants.front().command_id.generation = 2U;
  EXPECT_FALSE(ValidateIoRuleOutcomeParticipant(state.operation_id, state.operation_revision,
                                                state.participants.front())
                   .ok());
  state = original;
  state.participants.front()
      .io_rule_outcomes.front()
      .evidence.trip->blackboard->values.front()
      .reset();
  EXPECT_FALSE(EncodeIoRuleOutcomes(state.participants.front().io_rule_outcomes).ok());
  state = original;
  state.participants.front().io_rule_outcomes.front().evidence.trip->blackboard->message_sequence -=
      1U;
  EXPECT_FALSE(EncodeIoRuleOutcomes(state.participants.front().io_rule_outcomes).ok());
  state = original;
  state.participants.front()
      .io_rule_outcomes.front()
      .evidence.source_losses.front()
      .blackboard->source_id = InterruptSourceId("wrong");
  EXPECT_FALSE(EncodeIoRuleOutcomes(state.participants.front().io_rule_outcomes).ok());
  state = original;
  auto& values =
      state.participants.front().io_rule_outcomes.front().evidence.trip->blackboard->values;
  values.push_back(values.back());
  EXPECT_FALSE(EncodeIoRuleOutcomes(state.participants.front().io_rule_outcomes).ok());
}
TEST(IoRuleOutcomeCodecTest, HistoricalOriginPrecedesControlRevisionWithoutRelabeling) {
  for (const auto origin : {1U, 2U}) {
    auto state = rule_codec_test::State();
    state.operation_revision = OperationRevision(origin);
    state.participants.front().io_rule_outcomes = {rule_codec_test::Outcome(state)};
    const auto original = state.participants.front().io_rule_outcomes;
    const auto before = EncodeIoRuleOutcomes(original);
    ASSERT_TRUE(before.ok());
    EXPECT_TRUE(ValidateIoRuleOutcomeParticipant(
                    state.operation_id, state.operation_revision, state.participants.front()).ok());
    // ACK after the original execution, and ACK after an execution admitted at
    // revision 2, both retain their own positive immutable origin revision.
    state.operation_revision = OperationRevision(origin + 1U);
    EXPECT_TRUE(ValidateIoRuleOutcomeParticipant(
                    state.operation_id, state.operation_revision, state.participants.front()).ok());
    const auto& participant = state.participants.front();
    EXPECT_TRUE(ValidateIoRuleOutcomeParticipant(
                    state.operation_id, state.operation_revision, participant.participant_id,
                    participant.controllable_component_id, participant.command_target_id,
                    participant.command_id,
                    participant.io_rule_outcomes).ok());
    const auto after = EncodeIoRuleOutcomes(state.participants.front().io_rule_outcomes);
    ASSERT_TRUE(after.ok());
    EXPECT_EQ(after.value(), before.value());
    const auto decoded = DecodeIoRuleOutcomes(after.value());
    ASSERT_TRUE(decoded.ok());
    EXPECT_EQ(decoded.value(), original);
    const auto& scope = std::get<IoOperationRuleScopeDTO>(decoded.value().front().registration.scope);
    EXPECT_EQ(scope.operation_revision, OperationRevision(origin));
    EXPECT_EQ(scope.controller_goal_id, state.participants.front().command_id);
    EXPECT_EQ(scope.controller_goal_id.generation,
              state.participants.front().command_id.generation);
  }
}
TEST(IoRuleOutcomeCodecTest, HistoricalContainmentRejectsZeroFutureAndForeignIdentities) {
  const auto original = rule_codec_test::State();
  const auto valid = [&](const auto& state) {
    return ValidateIoRuleOutcomeParticipant(
        state.operation_id, state.operation_revision, state.participants.front()).ok();
  };
  auto state = original;
  state.operation_revision = OperationRevision(2U);
  ASSERT_TRUE(valid(state));
  const auto historical = state;
  for (const auto origin : {0U, 3U}) {
    state = historical;
    std::get<IoOperationRuleScopeDTO>(state.participants.front().io_rule_outcomes.front()
                                         .registration.scope).operation_revision =
        OperationRevision(origin);
    EXPECT_FALSE(valid(state));
  }
  state = historical;
  state.operation_id = OperationNumber(1001U);
  EXPECT_FALSE(valid(state));
  state = historical;
  state.participants.front().participant_id = OperationParticipantId{OperationNumber(902U), 1U};
  EXPECT_FALSE(valid(state));
  state = historical;
  state.participants.front().controllable_component_id = ControllableComponentId("foreign.robot");
  EXPECT_FALSE(valid(state));
  state = historical;
  state.participants.front().command_target_id = CommandTargetId("foreign.target");
  EXPECT_FALSE(valid(state));
  state = historical;
  state.participants.front().command_id = ControllerGoalId{OperationNumber(901U), 1U, 1U};
  EXPECT_FALSE(valid(state));
  state = historical;
  state.participants.front().command_id.generation = 2U;
  EXPECT_FALSE(valid(state));
}
TEST(IoRuleOutcomeCodecTest, ClosedDecoderRejectsCoercionOverflowAndExtraFields) {
  auto state = rule_codec_test::State();
  auto encoded = EncodeIoRuleOutcomes(state.participants.front().io_rule_outcomes);
  ASSERT_TRUE(encoded.ok());
  for (const auto& replacement :
       {std::string("9223372036854775808"), std::string("+1"), std::string("01")}) {
    auto bytes = encoded.value();
    const auto p = bytes.find("9223372036854775807", bytes.find("integer_high"));
    ASSERT_NE(p, std::string::npos);
    bytes.replace(p, 19U, replacement);
    EXPECT_FALSE(DecodeIoRuleOutcomes(bytes).ok());
  }
  auto bytes = encoded.value();
  bytes.insert(bytes.find('{') + 1U, "\"caller_validity\":true,");
  EXPECT_FALSE(DecodeIoRuleOutcomes(bytes).ok());
  bytes = encoded.value();
  const auto p = bytes.find("\"-9223372036854775808\"");
  ASSERT_NE(p, std::string::npos);
  bytes.replace(p, 22U, "-9223372036854775808");
  EXPECT_FALSE(DecodeIoRuleOutcomes(bytes).ok());
}
}  // namespace
}  // namespace manyforge::core
