// F8 (OD-497 (23), C7): the Stop-event rows, the runtime-contract
// requirement and the collision-rule edges are written through their link
// schema tables. These are the bytes the hand-written encoders (HEAD c7eb53c)
// wrote for the same records; the tests use only the public API that exists
// before and after the change, so they run on either tree.

#include <gtest/gtest.h>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/collision_rule_codec.hpp>
#include <manyforge_core/runtime_contract_manifest_codec.hpp>
#include <manyforge_core/stop_event_codec.hpp>
#include <manyforge_core/stop_state.hpp>
#include <manyforge_core/tcp_selector_codec.hpp>
#include <manyforge_core/types/capability_definition.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/program_contract.hpp>
#include <manyforge_core/types/request_key.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::core {
namespace {

using content_identity::canonical_json;

template <std::size_t Capacity>
void SetText(BoundedStopText<Capacity>& text, const std::string_view value) {
  std::copy(value.begin(), value.end(), text.bytes.begin());
  text.length = static_cast<std::uint16_t>(value.size());
}

constexpr std::string_view kKey = "00112233445566778899aabbccddeeff";

/// Every member set: a Stop-failed halt (caused_by), an IPv4 client, no
/// principal, named groups and `all`, every hold-change bit but one, a stale
/// diagnostic, a fence refusal with an uncatalogued code, a time above 2^53.
[[nodiscard]] StopEventRecord RichStopEvent() {
  StopEventRecord record;
  record.covered.resize(3U);
  record.stale.resize(2U);
  record.event_id = StopEventId(7U);
  record.request_key = *ParseRequestKey(kKey);
  record.requested = StopKind::kStopFailedHalt;
  record.applied = StopKind::kStopAll;
  record.caused_by = StopCausedBy{StopEventId(3U), OperationNumber(41U), 2U};
  record.widen_reason = StopWidenReason::kStaleStart;
  record.transport = RequestTransportDTO::kWs;
  record.assurance = RequestAssuranceDTO::kUnverified;
  record.client_address.family = 4U;
  record.client_address.bytes[0] = 192U;
  record.client_address.bytes[1] = 168U;
  record.client_address.bytes[2] = 1U;
  record.client_address.bytes[3] = 20U;
  SetText(record.source_label, "composer");
  record.run_number = ProgramRunNumber(5U);
  auto table = std::make_shared<ProgramExecutionTableDTO>();
  table->named_selections = {{"g.a", {}}, {"g.b", {}}};
  record.capture = std::make_shared<const ProgramRunExecutionCaptureDTO>(ProgramRunExecutionCaptureDTO{
      CellAdmissionClaimGeneration(1U), ProgramRunNumber(5U), ProgramRevision("revision"),
      ProgramBindingId("binding"), RetainedBundleId("bundle"), GraphRevision("graph"), table, {}, {}, {}, {}});
  record.groups = {1U, 2U, 0U, 0U};
  record.group_count = 3U;
  record.hold_change = static_cast<std::uint8_t>(StopHoldChange::kNodes) |
                       static_cast<std::uint8_t>(StopHoldChange::kFrozen) |
                       static_cast<std::uint8_t>(StopHoldChange::kRule);
  record.hold_revision_after = 9007199254740991ULL;
  record.covered[0].operation_id = OperationNumber(10U);
  record.covered[0].participant_ordinal = 1U;
  record.covered[0].started = true;
  record.covered[1].operation_id = OperationNumber(11U);
  record.covered[1].participant_ordinal = 3U;
  record.covered_count = 2U;
  record.stale[0] = StopStaleEntry{OperationNumber(12U), OperationRevision(4U), OperationRevision(6U)};
  record.stale_count = 1U;
  record.stale_total = 3U;
  record.fence_degraded = true;
  record.fence_degraded_reason = kStopErrorCodeUncatalogued;
  record.accepted_at_ns = 9007199254740993LL;
  return record;
}

/// The fewest members: no cause, no client address, no run, no groups.
[[nodiscard]] StopEventRecord PlainStopEvent() {
  StopEventRecord record;
  record.event_id = StopEventId(7U);
  record.request_key = *ParseRequestKey(kKey);
  record.requested = StopKind::kOperation;
  record.applied = StopKind::kOperation;
  record.transport = RequestTransportDTO::kHttp;
  record.assurance = RequestAssuranceDTO::kExternallyAuthenticated;
  SetText(record.principal, "operator.1");
  SetText(record.reason, "operator Stop");
  record.accepted_at_ns = 100;
  return record;
}

TEST(JournalCodecGolden, StopEventAcceptedRows) {
  EXPECT_EQ(EncodeStopEventAccepted(RichStopEvent()),
            R"({"accepted_at_ns":"9007199254740993","applied":"stop_all","attribution":{"assurance":)"
            R"("unverified","client_address":"192.168.1.20","principal_id":null,"transport":"ws"},)"
            R"("caused_by":{"event_id":3,"operation_id":41,"participant_ordinal":2},"covered":[)"
            R"({"operation_id":10,"participant_ordinal":1,"started":true},{"operation_id":11,)"
            R"("participant_ordinal":3,"started":false}],"event_id":7,"fence_degraded":{"reason":)"
            R"("uncatalogued"},"group_count":3,"groups":["g.b","all","g.a"],"hold_change":["nodes",)"
            R"("frozen","rule"],"hold_revision_after":9007199254740991,"program_run_id":5,"reason":"",)"
            R"("request_key":"00112233445566778899aabbccddeeff","requested":"stop_failed_halt",)"
            R"("row":"accepted","schema_version":"manyforge.stop_event.v1","source_label":"composer",)"
            R"("stale_diagnostics":[{"current_operation_revision":6,"expected_operation_revision":4,)"
            R"("operation_id":12}],"stale_total":3,"widen_reason":"stale_start"})");
  auto plain = PlainStopEvent();
  EXPECT_EQ(EncodeStopEventAccepted(plain),
            R"({"accepted_at_ns":100,"applied":"operation","attribution":{"assurance":)"
            R"("externally_authenticated","principal_id":"operator.1","transport":"http"},)"
            R"("caused_by":null,"covered":[],"event_id":7,"fence_degraded":null,"group_count":0,)"
            R"("groups":[],"hold_change":[],"hold_revision_after":0,"program_run_id":null,)"
            R"("reason":"operator Stop","request_key":"00112233445566778899aabbccddeeff",)"
            R"("requested":"operation","row":"accepted","schema_version":"manyforge.stop_event.v1",)"
            R"("source_label":"","stale_diagnostics":[],"stale_total":0,"widen_reason":"none"})");
  plain.fence_degraded = true;  // a refusal with no code
  EXPECT_NE(EncodeStopEventAccepted(plain).find(R"("fence_degraded":{"reason":null})"), std::string::npos);
}

TEST(JournalCodecGolden, StopEventAcceptedIpv6Client) {
  auto record = PlainStopEvent();
  record.client_address.family = 6U;
  record.client_address.bytes = {};
  record.client_address.bytes[0] = 0x20U;
  record.client_address.bytes[1] = 0x01U;
  record.client_address.bytes[2] = 0x0dU;
  record.client_address.bytes[3] = 0xb8U;
  record.client_address.bytes[15] = 0x01U;
  EXPECT_EQ(EncodeStopEventAccepted(record),
            R"({"accepted_at_ns":100,"applied":"operation","attribution":{"assurance":)"
            R"("externally_authenticated","client_address":"2001:db8::1","principal_id":"operator.1",)"
            R"("transport":"http"},"caused_by":null,"covered":[],"event_id":7,"fence_degraded":null,)"
            R"("group_count":0,"groups":[],"hold_change":[],"hold_revision_after":0,"program_run_id":null,)"
            R"("reason":"operator Stop","request_key":"00112233445566778899aabbccddeeff",)"
            R"("requested":"operation","row":"accepted","schema_version":"manyforge.stop_event.v1",)"
            R"("source_label":"","stale_diagnostics":[],"stale_total":0,"widen_reason":"none"})");
}

TEST(JournalCodecGolden, StopEventCompletedRow) {
  auto record = RichStopEvent();
  record.result = StopEventResult::kStoppedEscalated;
  record.completed_at_ns = 9007199254741000LL;
  record.covered[0].phase = StopPhase::kStopped;
  record.covered[0].containing_stage = 2U;
  record.covered[0].containing_stage_kind = StopEscalationStageKind::kSoftwareHard;
  record.covered[0].escalated = true;
  record.covered[0].error_code = error_codes::error_catalog_code_index("interrupt_fault");
  record.covered[1].phase = StopPhase::kFailed;
  record.covered[1].stop_path_collision = true;
  EXPECT_EQ(EncodeStopEventCompleted(record),
            R"({"accepted_at_ns":"9007199254740993","applied":"stop_all","completed_at_ns":)"
            R"("9007199254741000","covered":[{"containing_stage_index":2,"containing_stage_kind":)"
            R"("software_hard","error_code":"interrupt_fault","escalated":true,"operation_id":10,)"
            R"("participant_ordinal":1,"phase":"stopped","started":true,"stop_path_collision":false},)"
            R"({"containing_stage_index":null,"containing_stage_kind":null,"error_code":null,)"
            R"("escalated":false,"operation_id":11,"participant_ordinal":3,"phase":"failed",)"
            R"("started":false,"stop_path_collision":true}],"event_id":7,"result":"stopped_escalated",)"
            R"("row":"completed","schema_version":"manyforge.stop_event.v1"})");
}

// Why a Stop ran differently than asked: the failed stage's error whole, as
// every other record writes an error, and the mode and brake that ran.
TEST(JournalCodecGolden, StopEventCompletedRowWithDeviation) {
  auto record = PlainStopEvent();
  record.covered.resize(1U);
  record.covered_count = 1U;
  record.covered[0].operation_id = OperationNumber(10U);
  record.covered[0].participant_ordinal = 1U;
  record.covered[0].phase = StopPhase::kStopped;
  record.covered[0].containing_stage = 1U;
  record.covered[0].containing_stage_kind = StopEscalationStageKind::kSoftwareHard;
  record.result = StopEventResult::kStopped;
  record.completed_at_ns = 200;
  auto error = MakeError("motion_interrupt_backend_stop_failed",
                         ErrorReason::controlled_stop_planner_failed);
  SetCause(error, MakeError("motion_interrupt_backend_stop_failed",
                            ErrorReason::soft_on_path_retimer_not_dispatchable));
  auto deviation = std::make_shared<StopDeviation>();
  deviation->failed_stages.push_back({0U, StopEscalationStageKind::kNominal, error});
  deviation->refused_modes.push_back(
      {MotionInterruptStopMode::kSoftOnPath, ErrorReason::soft_on_path_remaining_time_short});
  deviation->executed_mode = MotionInterruptStopMode::kSpringBackHold;
  deviation->brake_fallback = StopBrakeFallback{StopHardLevel::jtc_cancel_decelerate_on_cancel,
                                                "controlled_hard_stop_refused"};
  record.covered[0].deviation = deviation;
  const auto row = EncodeStopEventCompleted(record);
  EXPECT_NE(row.find(R"("deviation":{"executed_mode":"spring_back_hold","failed_stages":[{"error":)" +
                     ErrorJson(error) +
                     R"(,"stage_index":0,"stage_kind":"nominal"}],"hard_stop_fallback_reason":)"
                     R"("controlled_hard_stop_refused","hard_stop_level":"jtc_cancel_decelerate_on_cancel",)"
                     R"("refused_modes":[{"mode":"soft_on_path","reason":"soft_on_path_remaining_time_short"}]},)"),
            std::string::npos)
      << row;
  // Only when the runtime collision checks were lost during the Stop.
  EXPECT_EQ(row.find("monitoring_lost"), std::string::npos);
  deviation->monitoring_lost = error;
  EXPECT_NE(EncodeStopEventCompleted(record).find("\"monitoring_lost\":" + ErrorJson(error)),
            std::string::npos);
  // The unused parts are null, never left out.
  *deviation = StopDeviation{};
  EXPECT_NE(EncodeStopEventCompleted(record).find(
                R"("deviation":{"executed_mode":null,"failed_stages":[],"hard_stop_fallback_reason":null,)"
                R"("hard_stop_level":null,"refused_modes":[]},)"),
            std::string::npos);
}

TEST(JournalCodecGolden, StopEventRowsKeepTheirRefusals) {
  auto record = PlainStopEvent();
  record.event_id = StopEventId(0U);
  EXPECT_THROW((void)EncodeStopEventAccepted(record), ProblemError);
  record = PlainStopEvent();
  record.hold_revision_after = 9007199254740992ULL;  // past 2^53 - 1
  EXPECT_THROW((void)EncodeStopEventAccepted(record), ProblemError);
  record = PlainStopEvent();
  EXPECT_THROW((void)EncodeStopEventCompleted(record), ProblemError);  // still pending
}

// The requirement's stored bytes; its digest is the one pinned in
// test_runtime_contract_manifest_codec.cpp (computed over the same object
// without `requirement_digest`).
constexpr std::string_view kRequirementBytes =
    R"({"api_version":"manyforge.runtime_contract_requirement.v1","required_api_contract_ids":)"
    R"(["api.motion"],"required_capabilities":[{"capability_definition_revision":)"
    R"("sha256:0f6cb2fda7e1d05f20a5867203b84c0e0427440f4b11657941a907c2e2a23dce",)"
    R"("capability_id":"planning.motion.joint_goal"}],"requirement_digest":)"
    R"("sha256:23f6b72cdf22ecbe419dca3c1a40a2b1e2059a5ab5fdacde3945cb0cb7c7f623",)"
    R"("runtime_implementation_id":"native-family"})";

[[nodiscard]] RuntimeContractRequirementDTO Requirement() {
  const auto* definition = find_builtin_capability_definition("planning.motion.joint_goal");
  EXPECT_NE(definition, nullptr);
  const auto result = MakeRuntimeContractRequirement(
      RuntimeImplementationFamilyId("native-family"), {ApiContractId("api.motion")},
      {{CapabilityId("planning.motion.joint_goal"),
        CapabilityDefinitionRevision(std::string(definition->capability_definition_revision))}});
  EXPECT_TRUE(result.ok());
  return result.value();
}

TEST(JournalCodecGolden, RuntimeContractRequirementBytes) {
  const auto requirement = Requirement();
  const auto encoded = EncodeRuntimeContractRequirement(requirement);
  ASSERT_TRUE(encoded.ok());
  EXPECT_EQ(encoded.value(), kRequirementBytes);
  const auto decoded = DecodeRuntimeContractRequirement(kRequirementBytes);
  ASSERT_TRUE(decoded.ok());
  EXPECT_EQ(decoded.value().requirement_digest, requirement.requirement_digest);
  EXPECT_EQ(decoded.value().runtime_implementation_id, requirement.runtime_implementation_id);
  EXPECT_EQ(decoded.value().required_api_contract_ids, requirement.required_api_contract_ids);
  ASSERT_EQ(decoded.value().required_capabilities.size(), 1U);
  EXPECT_EQ(decoded.value().required_capabilities[0].capability_id,
            requirement.required_capabilities[0].capability_id);
  const auto again = EncodeRuntimeContractRequirement(decoded.value());
  ASSERT_TRUE(again.ok());
  EXPECT_EQ(again.value(), kRequirementBytes);
}

TEST(JournalCodecGolden, RuntimeContractRequirementRefusalReasons) {
  const auto reason_of = [](const std::string& bytes) {
    const auto decoded = DecodeRuntimeContractRequirement(bytes);
    EXPECT_FALSE(decoded.ok());
    EXPECT_EQ(decoded.error().code, "runtime_contract_requirement_decode_failed");
    EXPECT_TRUE(decoded.error().reason.has_value());
    return decoded.error().reason.value_or(ErrorReason::required_member_missing);
  };
  std::string bytes(kRequirementBytes);
  // An extra member.
  EXPECT_EQ(reason_of(bytes.substr(0U, bytes.size() - 1U) + R"(,"zz":1})"),
            ErrorReason::unknown_or_missing_member);
  // Another api_version.
  auto other = bytes;
  other.replace(other.find("requirement.v1"), 14U, "requirement.v9");
  EXPECT_EQ(reason_of(other), ErrorReason::api_version_mismatch);
  // Not an object; a list that is not an array.
  EXPECT_EQ(reason_of("[]"), ErrorReason::object_required);
  auto scalar = bytes;
  scalar.replace(scalar.find(R"(["api.motion"])"), 14U, R"("api.motion")");
  EXPECT_EQ(reason_of(scalar), ErrorReason::array_required);
  // More api contract ids than the bound.
  std::string ids = "[";
  for (std::size_t index = 0U; index <= kMaxRuntimeContractApiContractIds; ++index) {
    ids += (index == 0U ? "" : ",") + std::string(R"("api.)") + std::to_string(1000U + index) + "\"";
  }
  ids += "]";
  auto many = bytes;
  many.replace(many.find(R"(["api.motion"])"), 14U, ids);
  EXPECT_EQ(reason_of(many), ErrorReason::api_contract_limit_exceeded);
}

TEST(JournalCodecGolden, CollisionRuleEdges) {
  CollisionContactRule spring{0.5, 0.0, std::nullopt};
  spring.spring_group = CollisionSpringGroup{ControllableComponentId("tool"), "rod", {-0.0, 0.0, 1.0}};
  const std::vector<CollisionRuleDTO> authored{
      {"spring",
       {CollisionRuleAttachedObjectSelection{ControllableComponentId("gripper")}},
       {CollisionRuleSceneObjectsSelection{}},
       spring},
      {"half", {CollisionRuleActiveTcpContactBodiesSelection{}}, {}, CollisionClearanceRule{0.25}}};
  EXPECT_EQ(canonical_json(CollisionRulesValue(authored)),
            R"([{"a":[{"component_id":"gripper","kind":"attached_object"}],"b":[{"kind":)"
            R"("scene_objects"}],"contact":{"end_from_fraction":0,"max_penetration_m":0.5,)"
            R"("spring_group":{"axis":[0,0,1],"component_id":"tool","element_id":"rod"}},)"
            R"("rule_id":"spring"},{"a":[{"kind":"active_tcp_contact_bodies"}],"b":[],)"
            R"("clearance_m":0.25,"rule_id":"half"}])");

  CollisionReleaseRule release;
  release.release_evidence_mode = ContactReleaseEvidenceMode::kBinaryContact;
  release.enforce_max_start_penetration = false;
  release.max_start_penetration_m = 0.5;
  release.release_tolerance_m = 0.25;
  release.min_release_progress_m = 0.0;
  release.require_separation_by_end = false;
  release.require_strictly_decreasing_penetration = false;
  release.allow_recontact = true;
  const std::vector<CollisionRule> admitted{
      {"keep",
       {CollisionRuleComponentSelection{ControllableComponentId("robot")}},
       {CollisionRuleResolvedAttachedObjectSelection{{"p/1", "p/2"}}},
       CollisionClearanceRule{0.5}},
      {"free", {}, {}, release}};
  EXPECT_EQ(canonical_json(CollisionRulesValue(admitted)),
            R"([{"a":[{"component_id":"robot","kind":"component"}],"b":[{"kind":"attached_object",)"
            R"("parent_body_ids":["p/1","p/2"]}],"clearance_m":0.5,"rule_id":"keep"},{"release":)"
            R"({"allow_recontact":true,"enforce_max_start_penetration":false,)"
            R"("max_start_penetration_m":0.5,"min_release_progress_m":0,)"
            R"("release_evidence_mode":"binary_contact","release_tolerance_m":0.25,)"
            R"("require_separation_by_end":false,"require_strictly_decreasing_penetration":false},)"
            R"("rule_id":"free"}])");
}

// A text with an embedded NUL is written whole (CreateString of the
// std::string, never of its c_str()); the canonical writer escapes it.
TEST(JournalCodecGolden, TextsWithAnEmbeddedNul) {
  const std::string nul("a\0b", 3U);
  const std::vector<CollisionRuleDTO> authored{
      {"nul",
       {CollisionRuleLinkSelection{ControllableComponentId("robot"), nul}},
       {CollisionRuleSceneObjectSelection{SceneResourceId(nul)}},
       CollisionClearanceRule{0.25}}};
  EXPECT_EQ(canonical_json(CollisionRulesValue(authored)),
            R"([{"a":[{"component_id":"robot","kind":"link","link":"a\u0000b"}],"b":[{"kind":)"
            R"("scene_object","scene_resource_id":"a\u0000b"}],"clearance_m":0.25,"rule_id":"nul"}])");
  const std::vector<CollisionRule> admitted{
      {"nul",
       {CollisionRuleLinkSelection{ControllableComponentId("robot"), nul}},
       {CollisionRuleSceneObjectSelection{SceneResourceId(nul)}},
       CollisionClearanceRule{0.25}}};
  EXPECT_EQ(canonical_json(CollisionRulesValue(admitted)), canonical_json(CollisionRulesValue(authored)));

  const TcpEntryReferenceDTO entry{{ControllableComponentId(nul), CommandTargetId("arm")},
                                   {ControllableComponentId("robot"), FrameRoleId(nul)}};
  EXPECT_EQ(canonical_json(EncodeTcpEntryReference(entry)),
            R"({"frame":{"component_id":"robot","frame_id":"a\u0000b"},"target":{"command_target_id":)"
            R"("arm","component_id":"a\u0000b"}})");
}

}  // namespace
}  // namespace manyforge::core
