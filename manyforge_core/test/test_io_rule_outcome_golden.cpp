// F8 (OD-497 (23)): the I/O rule outcome rows are written and read through
// their schema (shared.fbs IoRuleOutcome). The golden bytes are those of the
// hand-written JSON codec this replaced (c7eb53c io_rule_outcome_codec.cpp),
// derived member for member by scratch f8-golden-io.py; this test uses only
// EncodeIoRuleOutcomes/DecodeIoRuleOutcomes, so it runs against both codecs.

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <manyforge_core/io_rule_outcome_codec.hpp>
#include <manyforge_core/types/typed_error.hpp>

namespace manyforge::core {
namespace {

constexpr std::uint64_t kG = UINT64_MAX;

const std::string kGolden =
    R"golden([{"arbitration_disposition":"active","error":{"code":"interrupt_fault","reason":"io_rule_fault_t)golden"
    R"golden(erminal"},"evidence":{"evaluation_error":null,"source_losses":[{"blackboard":{"last_accepted_mes)golden"
    R"golden(sage_sequence":"5","scope":{"active_publication_generation":12,"claim_generation":null,"cycle_ge)golden"
    R"golden(neration":8,"program_binding_id":"binding.1","program_run_id":null},"source_epoch":"loss.epoch",)golden"
    R"golden("source_id":"loss.source","unavailable_key":"missing.key"},"cursor":{"catalog_generation":"18446)golden"
    R"golden(744073709551615","record_sequence":"7","source_id":"loss.source"},"evaluated_at_ns":"3000","kind)golden"
    R"golden(":"continuity_loss","registration":{"catalog_generation":"18446744073709551615","policy_id":"pic)golden"
    R"golden(k.complete","registration_id":"1","scope":{"command_target_id":"arm","controllable_component_id")golden"
    R"golden(:"robot.1","controller_goal_id":{"generation":1,"operation_id":901,"ordinal":1},"kind":"operatio)golden"
    R"golden(n","motion_interrupt_scope_id":"scope.pick","operation_id":901,"operation_revision":1,"participa)golden"
    R"golden(nt_id":{"operation_id":901,"ordinal":1},"preparation_id":"77","prepared_contract_digest":"sha256)golden"
    R"golden(:prepared"}},"sample":null,"source_epoch":"loss.epoch","source_id":"loss.source","source_loss":{)golden"
    R"golden("error":{"code":"overflow"},"first_lost_source_sequence":"6","ingress_barrier":{"after_ingress_s)golden"
    R"golden(ource_sequence":"5","coalesced":false,"disconnected":true,"first_received_at_ns":"10","host_ingr)golden"
    R"golden(ess_rejected":true,"last_received_at_ns":"20","middleware_message_lost":true,"middleware_reporte)golden"
    R"golden(d_lost_messages":"18446744073709551615","sequence_exhausted":false,"source_epoch":"loss.epoch",")golden"
    R"golden(source_id":"loss.source"},"last_accepted_source_sequence":"5","last_lost_source_sequence":"9","r)golden"
    R"golden(eason":"ingress_overflow"}},{"cursor":{"catalog_generation":"18446744073709551615","record_seque)golden"
    R"golden(nce":"0","source_id":"stale.source"},"evaluated_at_ns":"4000","kind":"stale","registration":{"ca)golden"
    R"golden(talog_generation":"18446744073709551615","policy_id":"pick.complete","registration_id":"1","scop)golden"
    R"golden(e":{"command_target_id":"arm","controllable_component_id":"robot.1","controller_goal_id":{"gener)golden"
    R"golden(ation":1,"operation_id":901,"ordinal":1},"kind":"operation","motion_interrupt_scope_id":"scope.p)golden"
    R"golden(ick","operation_id":901,"operation_revision":1,"participant_id":{"operation_id":901,"ordinal":1})golden"
    R"golden(,"preparation_id":"77","prepared_contract_digest":"sha256:prepared"}},"sample":{"controllable_co)golden"
    R"golden(mponent_id":"robot.1","error":{"code":"io_sample_invalid","reason":"io_condition_input_unknown"})golden"
    R"golden(,"received_at_ns":"3500","signal_name":"light","source_epoch":"stale.epoch","source_id":"stale.s)golden"
    R"golden(ource","source_sequence":"8","validity":"invalid","value":null},"source_epoch":"stale.epoch","so)golden"
    R"golden(urce_id":"stale.source","source_loss":null}],"state":"armed","trip":{"blackboard":{"message_sequ)golden"
    R"golden(ence":"4","received_at_ns":"2000","scope":{"active_publication_generation":11,"claim_generation")golden"
    R"golden(:9,"cycle_generation":7,"program_binding_id":"binding.1","program_run_id":3},"source_epoch":"bb.)golden"
    R"golden(epoch","source_id":"bb.source","values":[{"name":"a_bool","value":true,"value_type":"bool"},{"na)golden"
    R"golden(me":"b_float","value":0.5,"value_type":"float64"},{"name":"c_int","value":"-9223372036854775808")golden"
    R"golden(,"value_type":"int64"},{"name":"d_text","value":"hello","value_type":"string"}]},"evaluated_at_n)golden"
    R"golden(s":"9223372036854775807","matched_samples":[{"controllable_component_id":"robot.1","error":null,)golden"
    R"golden("received_at_ns":"1000","signal_name":"door","source_epoch":"door.epoch","source_id":"door.sourc)golden"
    R"golden(e","source_sequence":"123","validity":"valid","value":true}],"registration":{"catalog_generation)golden"
    R"golden(":"18446744073709551615","policy_id":"pick.complete","registration_id":"1","scope":{"command_tar)golden"
    R"golden(get_id":"arm","controllable_component_id":"robot.1","controller_goal_id":{"generation":1,"operat)golden"
    R"golden(ion_id":901,"ordinal":1},"kind":"operation","motion_interrupt_scope_id":"scope.pick","operation_)golden"
    R"golden(id":901,"operation_revision":1,"participant_id":{"operation_id":901,"ordinal":1},"preparation_id)golden"
    R"golden(":"77","prepared_contract_digest":"sha256:prepared"}},"source_cursors":[{"catalog_generation":"1)golden"
    R"golden(8446744073709551615","record_sequence":"18446744073709551615","source_id":"door.source"},{"catal)golden"
    R"golden(og_generation":"18446744073709551615","record_sequence":"5","source_id":"bb.source"}],"triggerin)golden"
    R"golden(g_acquisition":{"source_cursor":{"catalog_generation":"18446744073709551615","record_sequence":")golden"
    R"golden(18446744073709551615","source_id":"door.source"},"source_epoch":"door.epoch","source_id":"door.s)golden"
    R"golden(ource","source_sequence":"123"}}},"registration":{"catalog_generation":"18446744073709551615","p)golden"
    R"golden(olicy_id":"pick.complete","registration_id":"1","scope":{"command_target_id":"arm","controllable)golden"
    R"golden(_component_id":"robot.1","controller_goal_id":{"generation":1,"operation_id":901,"ordinal":1},"k)golden"
    R"golden(ind":"operation","motion_interrupt_scope_id":"scope.pick","operation_id":901,"operation_revision)golden"
    R"golden(":1,"participant_id":{"operation_id":901,"ordinal":1},"preparation_id":"77","prepared_contract_d)golden"
    R"golden(igest":"sha256:prepared"}},"stop_event_id":42,"stop_result":"stopped_escalated","terminal_cause")golden"
    R"golden(:"signal_trip"},{"error":null,"evidence":{"evaluation_error":{"code":"invalid_request","reason":)golden"
    R"golden("io_condition_input_unknown"},"source_losses":[],"state":"retired","trip":null},"registration":{)golden"
    R"golden("catalog_generation":"18446744073709551615","policy_id":"pick.guard","registration_id":"2","scop)golden"
    R"golden(e":{"command_target_id":"arm","controllable_component_id":"robot.1","controller_goal_id":{"gener)golden"
    R"golden(ation":1,"operation_id":901,"ordinal":1},"kind":"operation","motion_interrupt_scope_id":"scope.p)golden"
    R"golden(ick","operation_id":901,"operation_revision":1,"participant_id":{"operation_id":901,"ordinal":1})golden"
    R"golden(,"preparation_id":"77","prepared_contract_digest":"sha256:prepared"}},"stop_event_id":null,"stop)golden"
    R"golden(_result":null,"terminal_cause":null}])golden";

IoRuleRegistrationDTO Registration(const std::uint64_t id, const char* policy) {
  return {kG, id, InterruptPolicyId(policy),
          IoOperationRuleScopeDTO{OperationNumber(901U), OperationRevision(1U),
                                  OperationParticipantId{OperationNumber(901U), 1U},
                                  ControllableComponentId("robot.1"), CommandTargetId("arm"),
                                  ControllerGoalId{OperationNumber(901U), 1U, 1U}, 77U,
                                  ContentDigest("sha256:prepared"), MotionInterruptScopeId("scope.pick")}};
}

IoSignalSampleDTO Sample(const char* name, const char* source, const char* epoch, const std::uint64_t sequence,
                         const IoSampleValidity validity, const std::optional<bool> value,
                         std::optional<ErrorDTO> error, const TimePoint received) {
  return {{{ControllableComponentId("robot.1"), name},
           InterruptSourceId(source),
           IoSourceIncarnation(epoch),
           sequence,
           validity,
           value,
           std::move(error)},
          received};
}

std::shared_ptr<const IoBlackboardValueDTO> Value(const char* name, const IoConditionValueKind kind,
                                                  IoConditionValueDTO value) {
  return std::make_shared<const IoBlackboardValueDTO>(IoBlackboardValueDTO{name, kind, std::move(value)});
}

/// Every branch: a trip with a causal acquisition and a blackboard of the four
/// value types, a continuity loss with its ingress barrier and blackboard, a
/// stale loss with an invalid sample and its error, every nullable member set
/// (row 0) and null (row 1), the arbitration present and absent, and texts
/// above 2^53 (catalog generation, record sequence, lost messages, times).
std::vector<IoMotionRuleOutcomeDTO> Fixture() {
  const auto reg_a = Registration(1U, "pick.complete");
  const IoSourceCursorDTO c1{kG, InterruptSourceId("door.source"), UINT64_MAX};
  const IoSourceCursorDTO c2{kG, InterruptSourceId("bb.source"), 5U};
  IoRuleTripEvidenceDTO trip{
      reg_a,
      {Sample("door", "door.source", "door.epoch", 123U, IoSampleValidity::kValid, true, std::nullopt, 1000)},
      {c1, c2},
      INT64_MAX,
      IoRuleAcquisitionKeyDTO{InterruptSourceId("door.source"), IoSourceIncarnation("door.epoch"), 123U, c1},
      IoBlackboardTripEvidenceDTO{
          IoProgramBlackboardScopeDTO{7U, CellAdmissionClaimGeneration(9U), ProgramRunNumber(3U),
                                      ProgramBindingId("binding.1"), ActiveBundlePublicationGeneration(11U)},
          InterruptSourceId("bb.source"),
          IoSourceIncarnation("bb.epoch"),
          4U,
          2000,
          {Value("a_bool", IoConditionValueKind::kBoolean, true),
           Value("b_float", IoConditionValueKind::kFloat64, 0.5),
           Value("c_int", IoConditionValueKind::kInt64, std::int64_t{INT64_MIN}),
           Value("d_text", IoConditionValueKind::kString, std::string("hello"))}}};
  IoRuleSourceLossEvidenceDTO loss_1{
      reg_a,
      InterruptSourceId("loss.source"),
      IoSourceIncarnation("loss.epoch"),
      {kG, InterruptSourceId("loss.source"), 7U},
      IoRuleSourceFailureKind::kContinuityLoss,
      IoSourceLossDTO{IoSourceLossReason::kIngressOverflow, 5U, 6U, 9U, MakeError("overflow"),
                      IoIngressLossBarrierDTO{InterruptSourceId("loss.source"), IoSourceIncarnation("loss.epoch"),
                                              10, 20, 5U, true, true, false, true, false, UINT64_MAX}},
      std::nullopt,
      3000,
      IoBlackboardSourceLossEvidenceDTO{
          IoProgramBlackboardScopeDTO{8U, std::nullopt, std::nullopt, ProgramBindingId("binding.1"),
                                      ActiveBundlePublicationGeneration(12U)},
          InterruptSourceId("loss.source"), IoSourceIncarnation("loss.epoch"), 5U, std::string("missing.key")}};
  IoRuleSourceLossEvidenceDTO loss_2{
      reg_a,
      InterruptSourceId("stale.source"),
      IoSourceIncarnation("stale.epoch"),
      {kG, InterruptSourceId("stale.source"), 0U},
      IoRuleSourceFailureKind::kStale,
      std::nullopt,
      Sample("light", "stale.source", "stale.epoch", 8U, IoSampleValidity::kInvalid, std::nullopt,
             MakeError("io_sample_invalid", ErrorReason::io_condition_input_unknown), 3500),
      4000};
  IoMotionRuleOutcomeDTO a{reg_a,
                           {IoRuleRegistrationState::kArmed, trip, {loss_1, loss_2}, std::nullopt},
                           StopEventId(42U),
                           StopEventResult::kStoppedEscalated,
                           MotionExecutionTerminalCause::kSignalTrip,
                           MakeError("interrupt_fault", ErrorReason::io_rule_fault_terminal),
                           IoRuleArbitrationDispositionDTO::kActive};
  IoMotionRuleOutcomeDTO b{Registration(2U, "pick.guard"),
                           {IoRuleRegistrationState::kRetired, std::nullopt, {},
                            MakeError("invalid_request", ErrorReason::io_condition_input_unknown)}};
  return {a, b};
}

TEST(IoRuleOutcomeGoldenTest, EncodesTheStoredBytes) {
  const auto rows = Fixture();
  const auto encoded = EncodeIoRuleOutcomes(rows);
  ASSERT_TRUE(encoded.ok()) << ErrorJson(encoded.error());
  EXPECT_EQ(encoded.value(), kGolden);
}

TEST(IoRuleOutcomeGoldenTest, RoundTripsBothWays) {
  const auto rows = Fixture();
  const auto encoded = EncodeIoRuleOutcomes(rows);
  ASSERT_TRUE(encoded.ok()) << ErrorJson(encoded.error());
  const auto decoded = DecodeIoRuleOutcomes(encoded.value());
  ASSERT_TRUE(decoded.ok()) << ErrorJson(decoded.error());
  EXPECT_EQ(decoded.value(), rows);
  const auto stored = DecodeIoRuleOutcomes(kGolden);
  ASSERT_TRUE(stored.ok()) << ErrorJson(stored.error());
  const auto reencoded = EncodeIoRuleOutcomes(stored.value());
  ASSERT_TRUE(reencoded.ok()) << ErrorJson(reencoded.error());
  EXPECT_EQ(reencoded.value(), kGolden);
}

/// A continuity loss without its ingress barrier, lost range or error, and a
/// blackboard loss without an unavailable key (`null` each).
const std::string kLossGolden =
    R"golden([{"error":null,"evidence":{"evaluation_error":null,"source_losses":[{"blackboard":{"last_accepted_me)golden"
    R"golden(ssage_sequence":"5","scope":{"active_publication_generation":12,"claim_generation":null,"cycle_gener)golden"
    R"golden(ation":8,"program_binding_id":"binding.1","program_run_id":null},"source_epoch":"loss.epoch","source)golden"
    R"golden(_id":"loss.source","unavailable_key":null},"cursor":{"catalog_generation":"18446744073709551615","re)golden"
    R"golden(cord_sequence":"7","source_id":"loss.source"},"evaluated_at_ns":"3000","kind":"continuity_loss","reg)golden"
    R"golden(istration":{"catalog_generation":"18446744073709551615","policy_id":"pick.loss","registration_id":"3)golden"
    R"golden(","scope":{"command_target_id":"arm","controllable_component_id":"robot.1","controller_goal_id":{"ge)golden"
    R"golden(neration":1,"operation_id":901,"ordinal":1},"kind":"operation","motion_interrupt_scope_id":"scope.pi)golden"
    R"golden(ck","operation_id":901,"operation_revision":1,"participant_id":{"operation_id":901,"ordinal":1},"pre)golden"
    R"golden(paration_id":"77","prepared_contract_digest":"sha256:prepared"}},"sample":null,"source_epoch":"loss.)golden"
    R"golden(epoch","source_id":"loss.source","source_loss":{"error":null,"first_lost_source_sequence":null,"ingr)golden"
    R"golden(ess_barrier":null,"last_accepted_source_sequence":"5","last_lost_source_sequence":null,"reason":"dis)golden"
    R"golden(connected"}}],"state":"retired","trip":null},"registration":{"catalog_generation":"18446744073709551)golden"
    R"golden(615","policy_id":"pick.loss","registration_id":"3","scope":{"command_target_id":"arm","controllable_)golden"
    R"golden(component_id":"robot.1","controller_goal_id":{"generation":1,"operation_id":901,"ordinal":1},"kind":)golden"
    R"golden("operation","motion_interrupt_scope_id":"scope.pick","operation_id":901,"operation_revision":1,"part)golden"
    R"golden(icipant_id":{"operation_id":901,"ordinal":1},"preparation_id":"77","prepared_contract_digest":"sha25)golden"
    R"golden(6:prepared"}},"stop_event_id":null,"stop_result":null,"terminal_cause":null}])golden";

std::vector<IoMotionRuleOutcomeDTO> LossFixture() {
  const auto reg = Registration(3U, "pick.loss");
  IoRuleSourceLossEvidenceDTO loss{
      reg,
      InterruptSourceId("loss.source"),
      IoSourceIncarnation("loss.epoch"),
      {kG, InterruptSourceId("loss.source"), 7U},
      IoRuleSourceFailureKind::kContinuityLoss,
      IoSourceLossDTO{IoSourceLossReason::kDisconnected, 5U, std::nullopt, std::nullopt, std::nullopt, std::nullopt},
      std::nullopt,
      3000,
      IoBlackboardSourceLossEvidenceDTO{
          IoProgramBlackboardScopeDTO{8U, std::nullopt, std::nullopt, ProgramBindingId("binding.1"),
                                      ActiveBundlePublicationGeneration(12U)},
          InterruptSourceId("loss.source"), IoSourceIncarnation("loss.epoch"), 5U, std::nullopt}};
  return {IoMotionRuleOutcomeDTO{reg, {IoRuleRegistrationState::kRetired, std::nullopt, {loss}, std::nullopt}}};
}

TEST(IoRuleOutcomeGoldenTest, LossWithoutBarrierOrUnavailableKey) {
  const auto rows = LossFixture();
  const auto encoded = EncodeIoRuleOutcomes(rows);
  ASSERT_TRUE(encoded.ok()) << ErrorJson(encoded.error());
  EXPECT_EQ(encoded.value(), kLossGolden);
  const auto decoded = DecodeIoRuleOutcomes(kLossGolden);
  ASSERT_TRUE(decoded.ok()) << ErrorJson(decoded.error());
  EXPECT_EQ(decoded.value(), rows);
}

/// A core-held `<output>.changed_outside` source id at its longest:
/// `core.changed_outside.<component>.<name>`, 21 + 128 + 1 + 128 bytes.
InterruptSourceId DerivedSourceId(const char component, const char name) {
  return InterruptSourceId("core.changed_outside." + std::string(128U, component) + "." + std::string(128U, name));
}

/// The fixture with every widened text at its real bound (shared.fbs): a
/// derived `<output>.changed_outside` signal name (144 bytes), derived source
/// ids (278 bytes) in the trip and in the stale loss (its source_id, cursor
/// and sample, kept equal as the loss checks require), and Program keys of
/// 256 bytes (a blackboard value's name, an unavailable key).
std::vector<IoMotionRuleOutcomeDTO> LongestFixture() {
  auto rows = Fixture();
  auto& trip = *rows[0].evidence.trip;
  const auto source = DerivedSourceId('c', 'o');
  auto& sample = trip.matched_samples[0].publication;
  sample.signal_id.name = std::string(128U, 'o') + ".changed_outside";
  sample.source_id = source;
  trip.source_cursors[0].source_id = source;
  trip.triggering_acquisition->source_id = source;
  trip.triggering_acquisition->source_cursor.source_id = source;
  const std::string key = "node_outcome." + std::string(243U, 'k');
  trip.blackboard->values.back() = Value(("d" + key).substr(0U, 256U).c_str(), IoConditionValueKind::kString,
                                         std::string("hello"));
  rows[0].evidence.source_losses[0].blackboard->unavailable_key = key;
  auto& stale = rows[0].evidence.source_losses[1];
  const auto stale_source = DerivedSourceId('d', 'p');
  stale.source_id = stale_source;
  stale.cursor.source_id = stale_source;
  stale.sample->publication.source_id = stale_source;
  return rows;
}

TEST(IoRuleOutcomeGoldenTest, LongestTextsRoundTrip) {
  const auto rows = LongestFixture();
  const auto& trip = *rows[0].evidence.trip;
  const auto& stale = rows[0].evidence.source_losses[1];
  ASSERT_EQ(trip.matched_samples[0].publication.signal_id.name.size(), 144U);
  ASSERT_EQ(trip.matched_samples[0].publication.source_id.value().size(), 278U);
  ASSERT_EQ(stale.source_id.value().size(), 278U);
  ASSERT_EQ(rows[0].evidence.source_losses[0].blackboard->unavailable_key->size(), 256U);
  ASSERT_EQ(trip.blackboard->values.back()->name.size(), 256U);
  const auto encoded = EncodeIoRuleOutcomes(rows);
  ASSERT_TRUE(encoded.ok()) << ErrorJson(encoded.error());
  const auto decoded = DecodeIoRuleOutcomes(encoded.value());
  ASSERT_TRUE(decoded.ok()) << ErrorJson(decoded.error());
  EXPECT_EQ(decoded.value(), rows);
}

/// The capacities are applied where History reads a row (the schema reader,
/// schema_json_reader.cpp RequireCapacity): one byte past each bound is
/// refused as `too_large` at that member, never cut.
TEST(IoRuleOutcomeGoldenTest, OneBytePastEachCapacityIsRefused) {
  const auto refused = [](const std::vector<IoMotionRuleOutcomeDTO>& rows, const std::string& member) {
    SCOPED_TRACE(member);
    const auto encoded = EncodeIoRuleOutcomes(rows);
    ASSERT_TRUE(encoded.ok()) << ErrorJson(encoded.error());
    const auto decoded = DecodeIoRuleOutcomes(encoded.value());
    ASSERT_FALSE(decoded.ok());
    EXPECT_EQ(decoded.error().code, "io_rule_outcome_invalid");
    const auto* details = DetailsOf<manyforge::link::ErrorDetailsValidationProblemT>(decoded.error());
    ASSERT_NE(details, nullptr);
    ASSERT_TRUE(details->problem);
    EXPECT_EQ(details->problem->problem, ProblemKind::too_large);
    EXPECT_NE(details->problem->path.find(member), std::string::npos) << details->problem->path;
  };
  {  // the stale loss's source id (its cursor and sample alike): 279 bytes
    auto rows = LongestFixture();
    auto& stale = rows[0].evidence.source_losses[1];
    const InterruptSourceId longer(stale.source_id.value() + "x");
    stale.source_id = longer;
    stale.cursor.source_id = longer;
    stale.sample->publication.source_id = longer;
    refused(rows, "source_id");
  }
  {  // a signal name: 145 bytes
    auto rows = LongestFixture();
    rows[0].evidence.trip->matched_samples[0].publication.signal_id.name += "x";
    refused(rows, "signal_name");
  }
  {  // an unavailable key: 257 bytes
    auto rows = LongestFixture();
    *rows[0].evidence.source_losses[0].blackboard->unavailable_key += "x";
    refused(rows, "unavailable_key");
  }
}

}  // namespace
}  // namespace manyforge::core
