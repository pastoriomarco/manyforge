#include "cell_admission_command_codec.hpp"
#include "json_view.hpp"

#include <flatbuffers/flatbuffers.h>
#include <gtest/gtest.h>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <optional>
#include <cerrno>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace manyforge::roboplan_backend::detail {
namespace {
namespace cm = manyforge::component_manager::detail;
namespace ci = manyforge::content_identity;
namespace core = manyforge::core;
namespace fb = flatbuffers;
using Value = ci::CanonicalValue;
using link::json_view::ViewError;

constexpr std::string_view kCommandApiVersion = "manyforge.execution_command.v5";
constexpr std::string_view kDigest =
    "sha256:1111111111111111111111111111111111111111111111111111111111111111";

// The typed frame of a canonical JSON command (strict schema, OD-470 (s)):
// shape errors throw ViewError here, before any decoder. The root
// `schema_version` (OD-470 (j)) is added when the JSON has none.
std::vector<std::uint8_t> Frame(const Value &command) {
  auto members = command.as_object();
  if (command.find_object_member("schema_version") == nullptr)
    members.emplace_back("schema_version",
                         Value(static_cast<double>(link::catalog::kExecutionCommandSchemaVersion)));
  auto bytes = link::json_view::MessageFromJson(
      "ExecutionCommand", ci::canonical_json(Value(std::move(members))));
  fb::Verifier verifier(bytes.data(), bytes.size());
  EXPECT_TRUE(link::VerifyExecutionCommandBuffer(verifier));
  return bytes;
}
std::vector<std::uint8_t> FrameText(std::string_view json) {
  return Frame(ci::parse_canonical_json(json, {ci::kMaximumArtifactMessageBytes, 65U}));
}
// The cell-admission arm of a verified frame, decoded.
cm::KernelCellAdmissionRpcPacket Decode(const Value &command) {
  const auto bytes = Frame(command);
  const auto &root = *link::GetExecutionCommand(bytes.data());
  switch (root.command_type()) {
  case link::Command::cell_admission_get:
    return DecodeCellAdmissionBody(*root.command_as_cell_admission_get());
  case link::Command::cell_admission_acquire:
    return DecodeCellAdmissionBody(*root.command_as_cell_admission_acquire());
  case link::Command::cell_admission_update_readiness:
    return DecodeCellAdmissionBody(*root.command_as_cell_admission_update_readiness());
  case link::Command::cell_admission_release:
    return DecodeCellAdmissionBody(*root.command_as_cell_admission_release());
  case link::Command::cell_admission_recovery_receipt:
    return DecodeCellAdmissionBody(*root.command_as_cell_admission_recovery_receipt());
  case link::Command::cell_admission_publish_operator_alarm_attention:
    return DecodeCellAdmissionBody(
        *root.command_as_cell_admission_publish_operator_alarm_attention());
  default:
    throw std::logic_error("not a cell-admission command");
  }
}
// A claim as the response JSON spells it, through the strict schema.
core::CellAdmissionClaimDTO DecodeWireClaim(const Value &claim) {
  fb::FlatBufferBuilder builder;
  builder.Finish(link::json_view::FromJson(
      builder, link::json_view::TableIndex("CellAdmissionClaim"), claim));
  return DecodeCellAdmissionClaim(
      *fb::GetRoot<link::CellAdmissionClaim>(builder.GetBufferPointer()));
}

Value Envelope(std::string command, Value request) {
  return Value(Value::Object{
      {"api_version", Value(std::string(kCommandApiVersion))},
      {"command", Value(std::move(command))},
      {"request", std::move(request)}});
}
Value Readiness() {
  return Value(Value::Object{
      {"blocking_fault_count", Value(0.0)},
      {"deployment_converged", Value(true)},
      {"deployment_status_current", Value(true)},
      {"program_cycle_status", Value(nullptr)},
      {"program_cycle_status_current", Value(true)},
      {"required_component_current_compatible_ready_converged", Value(1.0)},
      {"required_component_status_current", Value(true)},
      {"required_component_total", Value(1.0)},
      {"unresolved_owner_count", Value(0.0)},
      {"unsettled_effect_count", Value(0.0)}});
}
Value Intent() {
  return Value(Value::Object{
      {"claim_kind", Value("authoring_mutation")},
      {"expected_admission_generation", Value(1.0)},
      {"intervention_evidence", Value(nullptr)},
      {"owner_role", Value("authoring_owner")},
      {"owner_transaction_id", Value(nullptr)},
      {"program_cycle_evidence", Value(nullptr)},
      {"request_key", Value("c0000000000000000000000000000a01")},
      {"scope", Value(Value::Object{{"configurations", Value(Value::Array{})},
                                     {"resources", Value(Value::Array{})}})}});
}

Value ResetReadiness(Value accepted) {
  auto fields = Readiness().as_object();
  for (auto& [name, value] : fields) {
    if (name != "program_cycle_status") continue;
    value = Value(Value::Object{
        {"cycle_generation", Value(3.0)}, {"state", Value("resetting")},
        {"program_run_id", Value(nullptr)}, {"cycle_claim_generation", Value(nullptr)},
        {"terminal_or_settlement_reference", Value(nullptr)},
        {"accepted_reset", std::move(accepted)}});
  }
  return Value(std::move(fields));
}
Value Release() {
  return Value(Value::Object{
      {"acquired_admission_generation", Value(1.0)},
      {"claim_generation", Value(1.0)},
      {"owner_role", Value("authoring_owner")},
      {"owner_transaction_id", Value(nullptr)},
      {"request_key", Value("c0000000000000000000000000000a02")},
      {"settlement",
       Value(Value::Object{{"evidence_digest", Value(std::string(kDigest))},
                           {"settlement_kind", Value("owner_commit")}})}});
}
Value RecoveryQuery() {
  return Value(Value::Object{
      {"expected_claim", Value(nullptr)},
      {"expected_release", Value(nullptr)},
      {"intent", Intent()}});
}

class RecordingKernel final : public core::IKernelCellAdmissionPort {
public:
  core::AuthoringAdmissionDTO GetAuthoringAdmission() const override {
    ++calls;
    return {true, core::AdmissionGeneration(7U)};
  }
  core::Result<core::AuthoringAdmissionDTO> UpdateCellAdmissionReadiness(
      const core::CellAdmissionReadinessSnapshotDTO &,
      std::shared_ptr<core::IIoSignalService>* actual_retired_service = nullptr) override {
    if (actual_retired_service) actual_retired_service->reset();
    ++calls;
    return core::Result<core::AuthoringAdmissionDTO>::Ok(
        {true, core::AdmissionGeneration(8U)});
  }
  core::Result<core::CellAdmissionClaimDTO> AcquireCellAdmissionClaim(
      const core::CellAdmissionClaimIntentDTO &intent) override {
    ++calls;
    ++acquire_calls;
    if (acquire_calls >= 3U) {
      link::ErrorDetailsStateMismatchT details;
      details.expected_generation = 8U;
      details.current_generation = 7U;
      return core::Result<core::CellAdmissionClaimDTO>::Err(
          core::MakeError("stale_generation", std::move(details)));
    }
    return core::Result<core::CellAdmissionClaimDTO>::Ok(
        {intent, core::CellAdmissionClaimGeneration(3U),
         core::AdmissionGeneration(8U), 42});
  }
  core::Result<core::AuthoringAdmissionDTO> ReleaseCellAdmissionClaim(
      const core::CellAdmissionClaimReleaseDTO &) override {
    ++calls;
    return core::Result<core::AuthoringAdmissionDTO>::Ok(
        {true, core::AdmissionGeneration(9U)});
  }
  core::Result<core::CellAdmissionRecoveryReceiptDTO>
  GetCellAdmissionRecoveryReceipt(
      const core::CellAdmissionRecoveryReceiptQueryDTO &query) const override {
    ++calls;
    core::CellAdmissionClaimDTO claim{
        query.intent, core::CellAdmissionClaimGeneration(3U),
        query.intent.expected_admission_generation, 42};
    return core::Result<core::CellAdmissionRecoveryReceiptDTO>::Ok(
        {core::CellAdmissionRecoveryReceiptStatusDTO::kHeldExact,
         core::AdmissionGeneration(8U), claim, std::nullopt, {claim}});
  }
  core::Result<core::OperatorAlarmAttentionAcceptedDTO>
  PublishOperatorAlarmAttention(
      const core::OperatorAlarmAttentionSnapshotDTO &snapshot) override {
    ++calls;
    attention = snapshot;
    return core::Result<core::OperatorAlarmAttentionAcceptedDTO>::Ok(
        {snapshot.generation});
  }
  mutable std::size_t calls{};
  std::size_t acquire_calls{};
  std::optional<core::OperatorAlarmAttentionSnapshotDTO> attention;
};

Value AttentionMember(Value::Array resources, std::string subject_kind,
                      std::string subject_id) {
  return Value(Value::Object{
      {"activation_id", Value("activation.1")},
      {"condition_id", Value("condition.1")},
      {"record_revision", Value(2.0)},
      {"subject",
       Value(Value::Object{{"resource_ids", Value(std::move(resources))},
                           {"subject_id", Value(std::move(subject_id))},
                           {"subject_kind", Value(std::move(subject_kind))}})}});
}

Value Attention(Value member,
               Value configuration = Value(Value::Object{
                   {"graph_revision", Value("graph.1")},
                   {"retained_bundle_id", Value("bundle.1")}})) {
  return Value(Value::Object{
      {"active_configuration", std::move(configuration)},
      {"cell_id", Value("cell.test")},
      {"disk_cannot_keep_records", Value(true)},
      {"generation", Value(5.0)},
      {"members", Value(Value::Array{std::move(member)})},
      {"owner_host_boot_id", Value("boot.test")},
      {"reconciled", Value(true)},
      {"schema_version",
       Value(std::string(core::kOperatorAlarmAttentionSchemaVersion))}});
}

TEST(CellAdmissionCommandCodec, DecodesAllFiveStrictCommands) {
  RecordingKernel kernel;
  const std::array<Value, 5> commands{
      Value(Value::Object{
          {"api_version", Value(std::string(kCommandApiVersion))},
          {"command", Value("cell_admission_get")}}),
      Envelope("cell_admission_update_readiness", Readiness()),
      Envelope("cell_admission_acquire", Intent()),
      Envelope("cell_admission_release", Release()),
      Envelope("cell_admission_recovery_receipt", RecoveryQuery())};
  for (const auto &command : commands) {
    const auto decoded = Decode(command);
    const auto response =
        cm::DispatchKernelCellAdmissionRpc(kernel, decoded);
    EXPECT_FALSE(std::holds_alternative<core::ErrorDTO>(response));
  }
  EXPECT_EQ(kernel.calls, 5U);
}

TEST(CellAdmissionCommandCodec,
     OperatorAlarmAttentionReachesTheKernelPortOnlyOverJson) {
  RecordingKernel kernel;
  const auto decoded = Decode(
      Envelope(std::string(cm::kPublishOperatorAlarmAttentionCommand),
               Attention(AttentionMember({Value("robot.joint_1")}, "operation",
                                         "operation.1"))));
  const auto response = cm::DispatchKernelCellAdmissionRpc(kernel, decoded);
  ASSERT_TRUE(kernel.attention.has_value());
  EXPECT_EQ(kernel.attention->owner_host_boot_id, "boot.test");
  EXPECT_EQ(kernel.attention->generation, 5U);
  EXPECT_TRUE(kernel.attention->disk_cannot_keep_records);  // OD-215
  ASSERT_EQ(kernel.attention->members.size(), 1U);
  EXPECT_EQ(kernel.attention->members.front().resource_ids,
            std::vector<core::ResourceId>{core::ResourceId("robot.joint_1")});
  ASSERT_TRUE(kernel.attention->active_configuration.has_value());
  EXPECT_EQ(kernel.attention->active_configuration->retained_bundle_id.value(),
            "bundle.1");
  EXPECT_EQ(kernel.attention->active_configuration->graph_revision.value(),
            "graph.1");
  // Before the owner observed a configuration it publishes null.
  const auto unobserved = Decode(
      Envelope(std::string(cm::kPublishOperatorAlarmAttentionCommand),
               Attention(AttentionMember({Value("robot.joint_1")}, "operation",
                                         "operation.1"),
                         Value(nullptr))));
  EXPECT_FALSE(std::get<core::OperatorAlarmAttentionSnapshotDTO>(
                   unobserved.request)
                   .active_configuration.has_value());
  EXPECT_EQ(ci::canonical_json(CellAdmissionResponseValue(decoded.command,
                                                          response)),
            "{\"api_version\":\"manyforge.execution_command_response.v5\","
            "\"command\":\"cell_admission_publish_operator_alarm_attention\","
            "\"ok\":true,\"operator_alarm_attention\":{\"generation\":5}}");
  // The Manager-child binary channel never forwards this publication.
  EXPECT_THROW(static_cast<void>(cm::EncodeKernelCellAdmissionRpcRequest(decoded)),
               std::exception);
  // Closed shape: an extra member field (e.g. the deleted `gate`) is rejected
  // before the Kernel sees it.
  auto extra = AttentionMember({Value("robot.joint_1")}, "operation", "operation.1");
  auto extra_fields = extra.as_object();
  extra_fields.emplace(extra_fields.begin() + 2, "gate", Value("acknowledgement"));
  EXPECT_THROW(
      static_cast<void>(Frame(
          Envelope(std::string(cm::kPublishOperatorAlarmAttentionCommand),
                   Attention(Value(std::move(extra_fields)))))),
      ViewError);
}

TEST(CellAdmissionCommandCodec, ProgramNodeEvidenceIsExactAcrossBothTransports) {
  auto fields = Intent().as_object();
  for (auto& [key, value] : fields) {
    if (key == "claim_kind") value = Value("authored_scene");
    if (key == "owner_role") value = Value("authored_scene_owner");
  }
  fields.emplace_back("program_node_evidence", Value(Value::Object{
      {"program_run_id", Value(1.0)},
      {"parent_program_cycle_claim_generation", Value(7.0)},
      {"node_instance_id", Value("attach")},
      {"node_attempt_id", Value(9007199254740991.0)},
      {"owner_api", Value("scene.carried_attachment")}}));
  const auto packet = Decode(Envelope("cell_admission_acquire", Value(fields)));
  const auto binary = cm::EncodeKernelCellAdmissionRpcRequest(packet);
  EXPECT_EQ(cm::DecodeKernelCellAdmissionRpcRequest(binary).request, packet.request);
  auto old_version = binary;
  old_version[4] = '1';
  EXPECT_THROW(cm::DecodeKernelCellAdmissionRpcRequest(old_version), std::invalid_argument);
  RecordingKernel kernel;
  const auto response = cm::DispatchKernelCellAdmissionRpc(kernel, packet);
  const auto json = CellAdmissionResponseValue(packet.command, response);
  EXPECT_EQ(DecodeWireClaim(*json.find_object_member("claim")),
            std::get<core::CellAdmissionClaimDTO>(response));
  fields.back().second = Value(nullptr);
  EXPECT_THROW(static_cast<void>(Frame(Envelope("cell_admission_acquire", Value(fields)))),
               ViewError);
}

TEST(CellAdmissionCommandCodec, RejectsUnknownExtraTypeRangeEnumAndOversize) {
  EXPECT_THROW(static_cast<void>(FrameText(
                   R"({"api_version":"manyforge.execution_command.v2","command":"cell_admission_get"})")),
               ViewError);
  // Another command is another arm of the union, not a cell-admission body.
  EXPECT_EQ(link::GetExecutionCommand(
                FrameText(R"({"api_version":"manyforge.execution_command.v5","command":"status"})")
                    .data())
                ->command_type(),
            link::Command::status);
  auto extra = Readiness().as_object();
  extra.emplace_back("unknown", Value(false));
  EXPECT_THROW(static_cast<void>(Frame(Envelope("cell_admission_update_readiness",
                                                Value(std::move(extra))))),
               ViewError);
  auto wrong_type = Readiness().as_object();
  for (auto &[key, value] : wrong_type)
    if (key == "program_cycle_status_current")
      value = Value("true");
  EXPECT_THROW(static_cast<void>(Frame(Envelope("cell_admission_update_readiness",
                                                Value(std::move(wrong_type))))),
               ViewError);
  for (const auto *old_field :
       {"manager_current", "manager_status_current"}) {
    auto old_shape = Readiness().as_object();
    old_shape.emplace_back(old_field, Value(true));
    EXPECT_THROW(static_cast<void>(Frame(Envelope("cell_admission_update_readiness",
                                                  Value(std::move(old_shape))))),
                 ViewError);
  }
  auto range = Readiness().as_object();
  for (auto &[key, value] : range)
    if (key == "required_component_total")
      value = Value(4294967296.0);
  EXPECT_THROW(Decode(Envelope("cell_admission_update_readiness",
                               Value(std::move(range)))),
               std::invalid_argument);
  auto bad_enum = Intent().as_object();
  for (auto &[key, value] : bad_enum)
    if (key == "owner_role")
      value = Value("AUTHORING_OWNER");
  EXPECT_THROW(static_cast<void>(Frame(Envelope("cell_admission_acquire",
                                                Value(std::move(bad_enum))))),
               ViewError);
  // A role of the schema that owns no claim is a value refusal.
  auto foreign_role = Intent().as_object();
  for (auto &[key, value] : foreign_role)
    if (key == "owner_role")
      value = Value("logical_scene");
  EXPECT_THROW(Decode(Envelope("cell_admission_acquire",
                               Value(std::move(foreign_role)))),
               std::invalid_argument);
  auto incomplete_query = RecoveryQuery().as_object();
  for (auto &[key, value] : incomplete_query)
    if (key == "expected_release")
      value = Release();
  EXPECT_THROW(Decode(Envelope("cell_admission_recovery_receipt",
                               Value(std::move(incomplete_query)))),
               std::invalid_argument);
}

// The verifier does not check enum ranges: a value outside the schema's enum
// is refused with the message an unknown name had.
template <class Body, class Build> std::string Refusal(Build build) {
  fb::FlatBufferBuilder builder;
  builder.Finish(build(builder));
  try {
    static_cast<void>(DecodeCellAdmissionBody(
        *fb::GetRoot<Body>(builder.GetBufferPointer())));
  } catch (const std::invalid_argument &error) {
    return error.what();
  }
  return "accepted";
}

TEST(CellAdmissionCommandCodec, RefusesEnumValuesOutsideTheSchema) {
  const auto intent = [](fb::FlatBufferBuilder &b, link::CellAdmissionClaimKind kind,
                         link::ApplicationRole role) {
    const auto key = b.CreateString("c0000000000000000000000000000a01");
    const auto scope = link::CreateCellAdmissionScope(
        b, b.CreateVector(std::vector<fb::Offset<link::ActiveConfigurationReference>>{}),
        b.CreateVector(std::vector<fb::Offset<fb::String>>{}));
    return link::CreateCellAdmissionAcquireCommand(
        b, link::CreateCellAdmissionClaimIntent(b, kind, 1U, 0, role, fb::nullopt, 0,
                                                key, scope));
  };
  EXPECT_EQ(Refusal<link::CellAdmissionAcquireCommand>([&](auto &b) {
              return intent(b, static_cast<link::CellAdmissionClaimKind>(7U),
                            link::ApplicationRole::authoring_owner);
            }),
            "unknown cell-admission claim_kind");
  EXPECT_EQ(Refusal<link::CellAdmissionAcquireCommand>([&](auto &b) {
              return intent(b, link::CellAdmissionClaimKind::authoring_mutation,
                            static_cast<link::ApplicationRole>(17U));
            }),
            "unknown cell-admission owner_role");
  EXPECT_EQ(Refusal<link::CellAdmissionReleaseCommand>([](auto &b) {
              const auto key = b.CreateString("c0000000000000000000000000000a02");
              const auto settlement = link::CreateCellAdmissionSettlement(
                  b, b.CreateString(std::string(kDigest)),
                  static_cast<link::CellAdmissionSettlementKind>(4U));
              return link::CreateCellAdmissionReleaseCommand(
                  b, link::CreateCellAdmissionClaimRelease(
                         b, link::ApplicationRole::authoring_owner, fb::nullopt, key, 1U,
                         1U, settlement));
            }),
            "unknown cell-admission settlement_kind");
  EXPECT_EQ(Refusal<link::CellAdmissionUpdateReadinessCommand>([](auto &b) {
              const auto status = link::CreateProgramCycleStatus(
                  b, 3U, static_cast<link::ProgramCycleState>(8U));
              return link::CreateCellAdmissionUpdateReadinessCommand(
                  b, link::CreateCellAdmissionReadinessSnapshot(b, true, status, 0, true,
                                                                1U, 1U, true, true));
            }),
            "unknown cell-admission program-cycle state");
  EXPECT_EQ(Refusal<link::CellAdmissionUpdateReadinessCommand>([](auto &b) {
              const auto cycle = link::CreateProgramCycleStatus(
                  b, 3U, link::ProgramCycleState::running, 1U, 7U);
              const auto details = link::CreateErrorDetailsNone(b).Union();
              const auto error = link::CreateLinkError(
                  b, b.CreateString("program_runner_contact_lost"), fb::nullopt,
                  link::ErrorDetails::none, details, b.CreateString(""), 0, 0);
              const auto loss = link::CreateProgramRunnerContactLoss(
                  b, cycle, static_cast<link::ProgramRunnerLossPredicate>(4U), error);
              return link::CreateCellAdmissionUpdateReadinessCommand(
                  b, link::CreateCellAdmissionReadinessSnapshot(b, true, 0, loss, true,
                                                                1U, 1U, true, true));
            }),
            core::ProblemError("cell_admission.readiness.program_runner_loss.failure_predicate",
                               core::ProblemKind::unsupported)
                .what());
  EXPECT_EQ(Refusal<link::CellAdmissionPublishOperatorAlarmAttentionCommand>([](auto &b) {
              const auto cell = b.CreateString("cell.test");
              const auto boot = b.CreateString("boot.test");
              const auto members =
                  b.CreateVector(std::vector<fb::Offset<link::OperatorAlarmAttentionMember>>{});
              return link::CreateCellAdmissionPublishOperatorAlarmAttentionCommand(
                  b, link::CreateOperatorAlarmAttentionSnapshot(
                         b, static_cast<link::OperatorAlarmAttentionSchema>(1U), 0, cell,
                         boot, 5U, true, false, members));
            }),
            "operator-alarm attention schema is unsupported");
}

TEST(CellAdmissionCommandCodec,
     PrivateAndJsonTransportsDispatchToOneOwnerAndPreserveIdentityAndError) {
  RecordingKernel kernel;
  const auto json_packet = Decode(Envelope("cell_admission_acquire", Intent()));
  const auto private_bytes = cm::EncodeKernelCellAdmissionRpcRequest(json_packet);
  const auto private_packet =
      cm::DecodeKernelCellAdmissionRpcRequest(private_bytes);
  EXPECT_EQ(private_packet.request, json_packet.request);

  const auto first = cm::DispatchKernelCellAdmissionRpc(kernel, json_packet);
  ASSERT_TRUE(std::holds_alternative<core::CellAdmissionClaimDTO>(first));
  const auto replay = cm::DispatchKernelCellAdmissionRpc(kernel, private_packet);
  ASSERT_TRUE(std::holds_alternative<core::CellAdmissionClaimDTO>(replay));
  EXPECT_EQ(replay, first);
  EXPECT_EQ(kernel.calls, 2U);

  const auto stale = cm::DispatchKernelCellAdmissionRpc(kernel, private_packet);
  const auto response =
      CellAdmissionResponseValue(private_packet.command, stale);
  EXPECT_EQ(*response.find_object_member("command"),
            Value("cell_admission_acquire"));
  const auto &error = *response.find_object_member("error");
  EXPECT_EQ(error.find_object_member("code")->as_string(),
            "stale_generation");
  EXPECT_EQ(error.find_object_member("details")
                ->find_object_member("expected_generation")
                ->as_number(),
            8.0);
}

TEST(CellAdmissionCommandCodec, PrivateDtoAndResponseRoundTripsAreLossless) {
  // Readiness travels on the typed liveness channel (host_liveness.fbs), not
  // on this private request channel.
  for (const auto &command :
       {Value(Value::Object{
            {"api_version", Value(std::string(kCommandApiVersion))},
            {"command", Value("cell_admission_get")}}),
        Envelope("cell_admission_acquire", Intent()),
        Envelope("cell_admission_release", Release()),
        Envelope("cell_admission_recovery_receipt", RecoveryQuery())}) {
    const auto packet = Decode(command);
    EXPECT_EQ(cm::DecodeKernelCellAdmissionRpcRequest(
                  cm::EncodeKernelCellAdmissionRpcRequest(packet))
                  .request,
              packet.request);
  }
  link::ErrorDetailsPlanningJobT job;
  job.job_id = "job";
  job.state = "planning";
  auto error = core::MakeError("planning_job_unfinished", std::move(job));
  error.producer = "kernel";
  const auto bytes = cm::EncodeKernelCellAdmissionRpcResponse(
      "cell_admission_release", error);
  const auto decoded = cm::DecodeKernelCellAdmissionRpcResponse(bytes);
  EXPECT_EQ(decoded.command, "cell_admission_release");
  EXPECT_EQ(std::get<core::ErrorDTO>(decoded.response), error);

  RecordingKernel kernel;
  const auto query = Decode(
      Envelope("cell_admission_recovery_receipt", RecoveryQuery()));
  const auto receipt =
      cm::DispatchKernelCellAdmissionRpc(kernel, query);
  const auto receipt_bytes = cm::EncodeKernelCellAdmissionRpcResponse(
      query.command, receipt);
  EXPECT_EQ(cm::DecodeKernelCellAdmissionRpcResponse(receipt_bytes).response,
            receipt);
  auto trailing_query = cm::EncodeKernelCellAdmissionRpcRequest(query);
  trailing_query.push_back('\0');
  EXPECT_THROW(cm::DecodeKernelCellAdmissionRpcRequest(trailing_query),
               std::invalid_argument);
  EXPECT_THROW(cm::EncodeKernelCellAdmissionRpcResponse(
                   "cell_admission_release", receipt),
               std::invalid_argument);
}

// Acquire and release end with a presence byte for the Manager-Apply facts;
// a packet without it (the previous shape) is refused.
TEST(CellAdmissionCommandCodec, ClaimFactsFollowAPresenceByteOnThePrivateChannel) {
  const auto acquire = Decode(Envelope("cell_admission_acquire", Intent()));
  auto acquire_bytes = cm::EncodeKernelCellAdmissionRpcRequest(acquire);
  EXPECT_EQ(cm::DecodeKernelCellAdmissionRpcRequest(acquire_bytes).request,
            acquire.request);
  acquire_bytes.pop_back();
  EXPECT_THROW(cm::DecodeKernelCellAdmissionRpcRequest(acquire_bytes),
               std::invalid_argument);

  // Only a Manager-Apply claim carries a candidate bundle.
  const cm::KernelCellAdmissionRpcPacket foreign_candidate{
      acquire.command,
      cm::ManagerApplyClaimAcquireRequest{
          std::get<core::CellAdmissionClaimIntentDTO>(acquire.request),
          core::RetainedBundleId("bundle.candidate")}};
  EXPECT_THROW(cm::DecodeKernelCellAdmissionRpcRequest(
                   cm::EncodeKernelCellAdmissionRpcRequest(foreign_candidate)),
               std::invalid_argument);

  const auto release = Decode(Envelope("cell_admission_release", Release()));
  auto release_bytes = cm::EncodeKernelCellAdmissionRpcRequest(release);
  EXPECT_EQ(cm::DecodeKernelCellAdmissionRpcRequest(release_bytes).request,
            release.request);
  release_bytes.pop_back();
  EXPECT_THROW(cm::DecodeKernelCellAdmissionRpcRequest(release_bytes),
               std::invalid_argument);

  const cm::KernelCellAdmissionRpcPacket settled{
      release.command,
      cm::ManagerApplyClaimReleaseRequest{
          std::get<core::CellAdmissionClaimReleaseDTO>(release.request),
          {core::ApplyId(4U), core::ApplyGeneration(2U), true}}};
  EXPECT_EQ(cm::DecodeKernelCellAdmissionRpcRequest(
                cm::EncodeKernelCellAdmissionRpcRequest(settled))
                .request,
            settled.request);
}

TEST(CellAdmissionCommandCodec, LongServiceClaimSurvivesJsonAndPrivateOwnerTransport) {
  const auto packet = Decode(Envelope("cell_admission_acquire", Intent()));
  RecordingKernel kernel;
  auto response = cm::DispatchKernelCellAdmissionRpc(kernel, packet);
  auto &claim = std::get<core::CellAdmissionClaimDTO>(response);
  claim.accepted_at_ns = 31LL * 366 * 86400 * 1000000000;
  const auto json = CellAdmissionResponseValue("cell_admission_acquire", response);
  const auto &wire_claim = *json.find_object_member("claim");
  EXPECT_EQ(wire_claim.find_object_member("accepted_at_ns")->as_string(),
            std::to_string(claim.accepted_at_ns));
  EXPECT_EQ(DecodeWireClaim(wire_claim), claim);
  const auto private_bytes = cm::EncodeKernelCellAdmissionRpcResponse(packet.command, response);
  EXPECT_EQ(cm::DecodeKernelCellAdmissionRpcResponse(private_bytes).response, response);
}

// W2c: the typed answer (ExecutionReply arm, api v5) of each command.
template <class T>
const T *FinishedValue(fb::FlatBufferBuilder &fbb, const host_detail::ReplyOutcome &outcome, link::Reply type) {
  const auto *value = std::get_if<host_detail::ReplyValue>(&outcome);
  EXPECT_NE(value, nullptr);
  EXPECT_EQ(value->type, type);
  fbb.Finish(fb::Offset<T>(value->value.o));
  return fb::GetRoot<T>(fbb.GetBufferPointer());
}

TEST(CellAdmissionCommandCodec, WritesTheTypedAnswerOfEachCommand) {
  fb::FlatBufferBuilder fbb;
  const auto *release = FinishedValue<link::CellAdmissionReleaseReply>(
      fbb,
      CellAdmissionReply(fbb, "cell_admission_release",
                         core::AuthoringAdmissionDTO{true, core::AdmissionGeneration(9U)}),
      link::Reply::cell_admission_release);
  EXPECT_EQ(release->authoring_admission()->admission_generation(), 9U);
  EXPECT_TRUE(release->authoring_admission()->authoring_allowed());

  const auto packet = Decode(Envelope("cell_admission_acquire", Intent()));
  RecordingKernel kernel;
  const auto response = cm::DispatchKernelCellAdmissionRpc(kernel, packet);
  const auto &dto = std::get<core::CellAdmissionClaimDTO>(response);
  fbb.Clear();
  const auto *acquire = FinishedValue<link::CellAdmissionAcquireReply>(
      fbb, CellAdmissionReply(fbb, "cell_admission_acquire", response), link::Reply::cell_admission_acquire);
  // The claim reads back as the Kernel's (the strict decoder of the reply).
  EXPECT_EQ(DecodeCellAdmissionClaim(*acquire->claim()), dto);

  fbb.Clear();
  const auto refused = CellAdmissionReply(
      fbb, "cell_admission_acquire", core::MakeError("stale_generation"));
  const auto *refusal = std::get_if<host_detail::ReplyRefusal>(&refused);
  ASSERT_NE(refusal, nullptr);
  EXPECT_EQ(refusal->error.code, "stale_generation");
  EXPECT_EQ(refusal->producer, "kernel");
  EXPECT_EQ(refusal->refused_command, std::optional(link::RefusedCommand::cell_admission_acquire));
  EXPECT_EQ(CellAdmissionRefusedCommand(cm::kPublishOperatorAlarmAttentionCommand),
            link::RefusedCommand::cell_admission_publish_operator_alarm_attention);
  EXPECT_THROW(static_cast<void>(CellAdmissionRefusedCommand("status")), std::invalid_argument);
  // The wrong value for its command is refused, never answered.
  EXPECT_THROW(static_cast<void>(CellAdmissionReply(fbb, "cell_admission_acquire",
                                                    core::AuthoringAdmissionDTO{true, core::AdmissionGeneration(9U)})),
               std::invalid_argument);
}

TEST(CellAdmissionCommandCodec, FreezesExactCommandSpecificJsonShapes) {
  const auto admission = ci::canonical_json(CellAdmissionResponseValue(
      "cell_admission_release",
      core::AuthoringAdmissionDTO{true, core::AdmissionGeneration(9U)}));
  EXPECT_EQ(
      admission,
      R"({"api_version":"manyforge.execution_command_response.v5","authoring_admission":{"admission_generation":9,"authoring_allowed":true},"command":"cell_admission_release","ok":true})");

  const auto packet = Decode(Envelope("cell_admission_acquire", Intent()));
  RecordingKernel kernel;
  const auto claim =
      cm::DispatchKernelCellAdmissionRpc(kernel, packet);
  const auto claim_json = ci::canonical_json(
      CellAdmissionResponseValue("cell_admission_acquire", claim));
  EXPECT_NE(claim_json.find(R"("claim":{)"), std::string::npos);
  EXPECT_EQ(claim_json.find(R"("result":)"), std::string::npos);
  EXPECT_EQ(claim_json.find(R"("authoring_admission":)"), std::string::npos);

  const auto error = core::MakeError("stale_generation");
  EXPECT_EQ(
      ci::canonical_json(CellAdmissionResponseValue(
          "cell_admission_acquire", error)),
      R"({"api_version":"manyforge.execution_command_response.v5","command":"cell_admission_acquire","error":{"code":"stale_generation","details":{},"producer":"kernel"},"ok":false})");

  auto payload = Envelope("cell_admission_release", Release()).as_object();
  for (auto &[key, value] : payload) {
    if (key == "request") {
      key = "payload";
    }
  }
  EXPECT_THROW(static_cast<void>(Frame(Value(std::move(payload)))), ViewError);
}

TEST(CellAdmissionCommandCodec,
     PrivateTransportAdmitsItsBoundAndRejectsMore) {
  const auto encode = [](const core::ErrorDTO &error) {
    return cm::EncodeKernelCellAdmissionRpcResponse("cell_admission_release", error);
  };
  const auto base = encode(core::MakeError("code"));
  ASSERT_LT(base.size(), cm::kMaximumManagedRuntimeRpcPacketBytes);
  const auto room = cm::kMaximumManagedRuntimeRpcPacketBytes - base.size();
  // The error is packed as a flat buffer, whose strings pad to 4 bytes: the
  // longest admitted code stays within a few bytes of the bound, and a padded
  // step more is refused.
  auto admitted = core::MakeError(std::string(room - 4U, 'm'));
  EXPECT_LE(encode(admitted).size(), cm::kMaximumManagedRuntimeRpcPacketBytes);
  admitted.code.append(12U, 'm');
  EXPECT_THROW(encode(admitted), std::invalid_argument);
  std::string malformed(cm::kMaximumManagedRuntimeRpcPacketBytes + 1U, 'x');
  EXPECT_THROW(cm::DecodeKernelCellAdmissionRpcResponse(malformed),
               std::invalid_argument);

  auto claim_packet = Decode(Envelope("cell_admission_acquire", Intent()));
  auto &intent =
      std::get<core::CellAdmissionClaimIntentDTO>(claim_packet.request);
  const auto empty_claim_size =
      cm::EncodeKernelCellAdmissionRpcRequest(claim_packet).size();
  const auto remaining =
      cm::kMaximumManagedRuntimeRpcPacketBytes - empty_claim_size;
  const auto resource_count = (remaining + 135U) / 136U;
  ASSERT_LE(resource_count, core::kMaximumCellAdmissionScopeEntries);
  auto string_bytes = remaining - resource_count * sizeof(std::uint64_t);
  ASSERT_GE(string_bytes, resource_count * 16U);
  std::vector<std::size_t> resource_lengths(resource_count, 16U);
  string_bytes -= resource_count * 16U;
  for (std::size_t index = 0; index < resource_count; ++index) {
    const auto additional = std::min<std::size_t>(112U, string_bytes);
    resource_lengths[index] += additional;
    string_bytes -= additional;
    const auto index_text = std::to_string(index);
    auto resource =
        std::string("r") + std::string(6U - index_text.size(), '0') + index_text;
    resource.append(resource_lengths[index] - resource.size(), 'x');
    intent.scope.resources.emplace_back(std::move(resource));
  }
  ASSERT_EQ(string_bytes, 0U);
  EXPECT_EQ(cm::EncodeKernelCellAdmissionRpcRequest(claim_packet).size(),
            cm::kMaximumManagedRuntimeRpcPacketBytes);
  intent.scope.resources.back() =
      core::ResourceId(intent.scope.resources.back().value() + "r");
  EXPECT_THROW(cm::EncodeKernelCellAdmissionRpcRequest(claim_packet),
               std::invalid_argument);
}

TEST(CellAdmissionCommandCodec,
     BothCodecsRejectEveryOversizedScopeIdentity) {
  auto packet = Decode(Envelope("cell_admission_acquire", Intent()));
  auto& intent =
      std::get<core::CellAdmissionClaimIntentDTO>(packet.request);
  const auto oversized =
      std::string(core::kMaximumCellAdmissionIdentityBytes + 1U, 'x');
  intent.scope.resources = {core::ResourceId(oversized)};
  const auto binary_resource = cm::EncodeKernelCellAdmissionRpcRequest(packet);
  EXPECT_THROW(cm::DecodeKernelCellAdmissionRpcRequest(binary_resource),
               std::invalid_argument);
  intent.scope.resources.clear();
  intent.scope.configurations = {core::CellAdmissionConfigurationScopeDTO{
      core::ControlDomainId(oversized),
      core::ActiveControlConfigurationId("configuration"),
      core::ActiveControlConfigurationGeneration(1U)}};
  const auto binary_domain = cm::EncodeKernelCellAdmissionRpcRequest(packet);
  EXPECT_THROW(cm::DecodeKernelCellAdmissionRpcRequest(binary_domain),
               std::invalid_argument);
  intent.scope.configurations.front().control_domain_id =
      core::ControlDomainId("domain");
  intent.scope.configurations.front().active_configuration_id =
      core::ActiveControlConfigurationId(oversized);
  const auto binary_configuration =
      cm::EncodeKernelCellAdmissionRpcRequest(packet);
  EXPECT_THROW(cm::DecodeKernelCellAdmissionRpcRequest(binary_configuration),
               std::invalid_argument);

  // Over JSON the strict schema refuses an identity over its capacity
  // ("identity", OD-491) while the frame is built, before the decoder.
  auto json_resource = Intent().as_object();
  for (auto& [key, value] : json_resource) {
    if (key == "scope") {
      value = Value(Value::Object{
          {"configurations", Value(Value::Array{})},
          {"resources", Value(Value::Array{Value(oversized)})}});
    }
  }
  EXPECT_THROW(static_cast<void>(Frame(Envelope("cell_admission_acquire",
                                                Value(std::move(json_resource))))),
               ViewError);
  auto json_configuration = Intent().as_object();
  for (auto& [key, value] : json_configuration) {
    if (key == "scope") {
      value = Value(Value::Object{
          {"configurations",
           Value(Value::Array{Value(Value::Object{
               {"active_configuration_generation", Value(1.0)},
               {"active_configuration_id", Value(oversized)},
               {"control_domain_id", Value("domain")}})})},
          {"resources", Value(Value::Array{})}});
    }
  }
  EXPECT_THROW(static_cast<void>(Frame(Envelope("cell_admission_acquire",
                                                Value(std::move(json_configuration))))),
               ViewError);
  auto json_domain = Intent().as_object();
  for (auto& [key, value] : json_domain) {
    if (key == "scope") {
      value = Value(Value::Object{
          {"configurations",
           Value(Value::Array{Value(Value::Object{
               {"active_configuration_generation", Value(1.0)},
               {"active_configuration_id", Value("configuration")},
               {"control_domain_id", Value(oversized)}})})},
          {"resources", Value(Value::Array{})}});
    }
  }
  EXPECT_THROW(static_cast<void>(Frame(Envelope("cell_admission_acquire",
                                                Value(std::move(json_domain))))),
               ViewError);
}

TEST(CellAdmissionCommandCodec,
     ConfiguredSeqpacketCarriesTheAdmittedAtomicCeiling) {
  int descriptors[2]{-1, -1};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0,
                         descriptors),
            0);
  const int packet_bytes =
      static_cast<int>(cm::kMaximumManagedRuntimeRpcPacketBytes);
  for (const auto descriptor : descriptors) {
    ASSERT_EQ(::setsockopt(descriptor, SOL_SOCKET, SO_SNDBUF, &packet_bytes,
                           sizeof(packet_bytes)),
              0);
    ASSERT_EQ(::setsockopt(descriptor, SOL_SOCKET, SO_RCVBUF, &packet_bytes,
                           sizeof(packet_bytes)),
              0);
    int configured = 0;
    socklen_t configured_size = sizeof(configured);
    ASSERT_EQ(::getsockopt(descriptor, SOL_SOCKET, SO_SNDBUF, &configured,
                           &configured_size),
              0);
    ASSERT_GE(configured, packet_bytes);
    configured = 0;
    configured_size = sizeof(configured);
    ASSERT_EQ(::getsockopt(descriptor, SOL_SOCKET, SO_RCVBUF, &configured,
                           &configured_size),
              0);
    ASSERT_GE(configured, packet_bytes);
  }
  const std::string outbound(cm::kMaximumManagedRuntimeRpcPacketBytes, 'p');
  ASSERT_EQ(::send(descriptors[0], outbound.data(), outbound.size(),
                   MSG_NOSIGNAL),
            static_cast<ssize_t>(outbound.size()));
  std::string inbound(outbound.size(), '\0');
  iovec vector{inbound.data(), inbound.size()};
  msghdr message{};
  message.msg_iov = &vector;
  message.msg_iovlen = 1U;
  ASSERT_EQ(::recvmsg(descriptors[1], &message, 0),
            static_cast<ssize_t>(outbound.size()));
  EXPECT_EQ(message.msg_flags & MSG_TRUNC, 0);
  EXPECT_EQ(inbound, outbound);
  ::close(descriptors[0]);
  ::close(descriptors[1]);
}

TEST(CellAdmissionCommandCodec, RunnerContactLossSharesTheClosedCycleCodec) {
  core::ProgramRunnerContactLossDTO loss{
      {3U, core::ProgramCycleStateDTO::kRunning,
       core::ProgramRunNumber(1U), core::CellAdmissionClaimGeneration(7U), std::nullopt,
       std::nullopt},
      "program_runner_liveness_probe", core::MakeError(core::kProgramRunnerContactLostCode)};
  const auto projection =
      ProgramRunnerLossValue(loss, core::ApplicationStartId{0x3f9aU});
  EXPECT_EQ(projection.find_object_member("application_start_id")->as_string(),
            "0000000000003f9a");
  auto loss_fields = projection.as_object();
  std::erase_if(loss_fields, [](const auto& member) {
    return member.first == "application_start_id";
  });
  const auto with_loss = [&](Value fault) {
    auto readiness = Readiness().as_object();
    readiness.emplace_back("program_runner_loss", std::move(fault));
    return Envelope("cell_admission_update_readiness", Value(std::move(readiness)));
  };
  const auto decoded = Decode(with_loss(Value(loss_fields)));
  EXPECT_EQ(std::get<core::CellAdmissionReadinessSnapshotDTO>(decoded.request)
                .program_runner_loss, loss);
  const auto legacy = Decode(Envelope("cell_admission_update_readiness", Readiness()));
  EXPECT_FALSE(std::get<core::CellAdmissionReadinessSnapshotDTO>(legacy.request)
                   .program_runner_loss);
  for (const auto& name :
       {"failure_predicate", "established_cycle", "error"}) {
    auto malformed = loss_fields;
    for (auto& [key, value] : malformed)
      if (key == name) value = Value(false);
    EXPECT_THROW(static_cast<void>(Frame(with_loss(Value(std::move(malformed))))),
                 ViewError);
  }
  auto unknown = loss_fields;
  unknown.emplace_back("future", Value(true));
  EXPECT_THROW(static_cast<void>(Frame(with_loss(Value(std::move(unknown))))), ViewError);
  // A predicate outside the schema's closed set is a shape error here; the
  // decoder's own refusal of it is RefusesEnumValuesOutsideTheSchema.
  auto ineligible = loss_fields;
  for (auto& [key, value] : ineligible)
    if (key == "failure_predicate") value = Value("readiness_closed");
  EXPECT_THROW(static_cast<void>(Frame(with_loss(Value(std::move(ineligible))))),
               ViewError);
  // A Runner fault carries its typed code as its own field.
  auto fault = loss;
  fault.failure_predicate = "program_runner_fault";
  fault.error = core::MakeError("program_bbkey_publication_failed");
  auto fault_fields =
      ProgramRunnerLossValue(fault, core::ApplicationStartId{0x3f9aU}).as_object();
  std::erase_if(fault_fields, [](const auto& member) {
    return member.first == "application_start_id";
  });
  const auto typed = Decode(with_loss(Value(fault_fields)));
  EXPECT_EQ(std::get<core::CellAdmissionReadinessSnapshotDTO>(typed.request)
                .program_runner_loss, fault);
  auto misattributed = loss_fields;
  for (auto& [key, value] : misattributed)
    if (key == "error")
      value = Value(core::ErrorCanonicalValue(
          core::MakeError("program_bbkey_publication_failed")));
  EXPECT_THROW(Decode(with_loss(Value(std::move(misattributed)))), std::invalid_argument);
}

TEST(CellAdmissionCommandCodec, SelectedIdleResetHasClosedAcceptedContext) {
  const Value accepted(Value::Object{
      {"request_key", Value("c0000000000000000000000000000a03")},
      {"request_payload_digest", Value(std::string(kDigest))},
      {"reload_initial_scene", Value(true)}, {"reset_robot_position", Value(false)},
      {"reset_claim_generation", Value(5.0)}});
  const auto decoded = Decode(
      Envelope("cell_admission_update_readiness", ResetReadiness(accepted)));
  const auto& readiness = std::get<core::CellAdmissionReadinessSnapshotDTO>(decoded.request);
  ASSERT_TRUE(readiness.program_cycle_status->accepted_reset);
  EXPECT_FALSE(readiness.program_cycle_status->program_run_id);
  EXPECT_EQ(readiness.program_cycle_status->accepted_reset->request_key,
            *core::ParseRequestKey("c0000000000000000000000000000a03"));
  const auto with = [&](std::string_view name) {
    auto fields = accepted.as_object();
    for (auto& [key, value] : fields) {
      if (key == name) value = Value(0.0);
    }
    return Envelope("cell_admission_update_readiness", ResetReadiness(Value(std::move(fields))));
  };
  // A number for the boolean is a shape error; generation 0 a value error.
  EXPECT_THROW(static_cast<void>(Frame(with("reload_initial_scene"))), ViewError);
  EXPECT_THROW(Decode(with("reset_claim_generation")), std::invalid_argument);
  EXPECT_THROW(Decode(
      Envelope("cell_admission_update_readiness", ResetReadiness(Value(nullptr)))),
      std::invalid_argument);
}

// OD-139: a Program Reset claim carries the runner's current cycle status as
// a sibling of its intent; no other claim kind may carry one.
TEST(CellAdmissionCommandCodec, ProgramResetAcquireCarriesTheRunnerStatusBesideItsIntent) {
  const Value accepted(Value::Object{
      {"request_key", Value("c0000000000000000000000000000a03")},
      {"request_payload_digest", Value(std::string(kDigest))},
      {"reload_initial_scene", Value(true)}, {"reset_robot_position", Value(false)},
      {"reset_claim_generation", Value(nullptr)}});
  Value status(nullptr);
  const auto readiness = ResetReadiness(accepted);
  for (const auto& [name, value] : readiness.as_object()) {
    if (name == "program_cycle_status") status = value;
  }
  auto intent_fields = Intent().as_object();
  for (auto& [name, value] : intent_fields) {
    if (name == "claim_kind") value = Value("program_reset");
    if (name == "owner_role") value = Value("program_runner");
  }
  const Value reset_intent(std::move(intent_fields));
  auto with_status = Envelope("cell_admission_acquire", reset_intent).as_object();
  with_status.emplace_back("program_cycle_status", status);
  const auto decoded = Decode(Value(with_status));
  const auto& request =
      std::get<component_manager::detail::ProgramResetClaimAcquireRequest>(decoded.request);
  EXPECT_EQ(request.intent.claim_kind, core::CellAdmissionClaimKindDTO::kProgramReset);
  EXPECT_EQ(request.program_cycle_status.state, core::ProgramCycleStateDTO::kResetting);
  EXPECT_EQ(request.program_cycle_status.cycle_generation, 3U);
  ASSERT_TRUE(request.program_cycle_status.accepted_reset);
  EXPECT_TRUE(request.program_cycle_status.accepted_reset->reload_initial_scene);
  // The status is required for a Reset claim and refused for any other.
  EXPECT_THROW(Decode(Envelope("cell_admission_acquire", reset_intent)),
               std::invalid_argument);
  auto foreign = Envelope("cell_admission_acquire", Intent()).as_object();
  foreign.emplace_back("program_cycle_status", status);
  EXPECT_THROW(Decode(Value(std::move(foreign))), std::invalid_argument);
}

Value WithMember(Value object, std::string_view name, Value replacement) {
  auto fields = object.as_object();
  for (auto& [key, value] : fields)
    if (key == name) value = replacement;
  return Value(std::move(fields));
}

Value TypedIntent(core::CellAdmissionClaimKindDTO kind, core::ApplicationRole role, Value id) {
  auto intent = WithMember(Intent(), "claim_kind", Value(std::string(core::to_string(kind))));
  intent = WithMember(std::move(intent), "owner_role",
                      Value(std::string(core::ApplicationRoleText(role))));
  intent = WithMember(std::move(intent), "owner_transaction_id", std::move(id));
  if (kind == core::CellAdmissionClaimKindDTO::kProgramCycle)
    intent = WithMember(std::move(intent), "program_cycle_evidence",
                        Value(Value::Object{{"applied_program_revision", Value("program.1")},
                                            {"draft_program_revision", Value("program.1")}}));
  return intent;
}

Value TypedRelease(core::ApplicationRole role, Value id) {
  auto release = WithMember(Release(), "owner_role",
                            Value(std::string(core::ApplicationRoleText(role))));
  return WithMember(std::move(release), "owner_transaction_id", std::move(id));
}

Value WithExtraDigest(Value object) {
  auto fields = object.as_object();
  fields.emplace_back("request_payload_digest", Value(std::string(kDigest)));
  return Value(std::move(fields));
}

// Each role's transaction number travels as a JSON integer (or null for a role
// without one) and survives JSON, the binary channel and the claim response.
TEST(CellAdmissionCommandCodec, TypedTransactionIdRoundTripsPerRole) {
  struct Case {
    core::CellAdmissionClaimKindDTO kind;
    core::ApplicationRole role;
    std::optional<core::CellAdmissionOwnerTransactionId> id;
  };
  const std::array<Case, 5> cases{{
      {core::CellAdmissionClaimKindDTO::kProgramCycle, core::ApplicationRole::kProgramRunner,
       core::CellAdmissionOwnerTransactionId(core::ProgramRunNumber(7U))},
      {core::CellAdmissionClaimKindDTO::kManagerApply, core::ApplicationRole::kManager,
       core::CellAdmissionOwnerTransactionId(core::ApplyId(7U))},
      {core::CellAdmissionClaimKindDTO::kManualOperation,
       core::ApplicationRole::kManualOperationOwner,
       core::CellAdmissionOwnerTransactionId(core::OperationNumber(7U))},
      {core::CellAdmissionClaimKindDTO::kAuthoringMutation,
       core::ApplicationRole::kAuthoringOwner, std::nullopt},
      {core::CellAdmissionClaimKindDTO::kAuthoredScene,
       core::ApplicationRole::kAuthoredSceneOwner, std::nullopt}}};
  for (const auto& test : cases) {
    const auto label = std::string(core::to_string(test.kind));
    const Value wire_id = test.id ? Value(7.0) : Value(nullptr);
    const auto packet = Decode(
        Envelope("cell_admission_acquire", TypedIntent(test.kind, test.role, wire_id)));
    const auto& intent = std::get<core::CellAdmissionClaimIntentDTO>(packet.request);
    EXPECT_EQ(intent.owner_transaction_id, test.id) << label;
    EXPECT_EQ(cm::DecodeKernelCellAdmissionRpcRequest(
                  cm::EncodeKernelCellAdmissionRpcRequest(packet))
                  .request,
              packet.request)
        << label;
    RecordingKernel kernel;
    const auto response = cm::DispatchKernelCellAdmissionRpc(kernel, packet);
    ASSERT_TRUE(std::holds_alternative<core::CellAdmissionClaimDTO>(response)) << label;
    const auto json = CellAdmissionResponseValue(packet.command, response);
    const auto& wire_claim = *json.find_object_member("claim");
    EXPECT_EQ(*wire_claim.find_object_member("intent")->find_object_member(
                  "owner_transaction_id"),
              wire_id)
        << label;
    EXPECT_EQ(wire_claim.find_object_member("intent")->find_object_member(
                  "request_payload_digest"),
              nullptr)
        << label;
    EXPECT_EQ(DecodeWireClaim(wire_claim),
              std::get<core::CellAdmissionClaimDTO>(response))
        << label;

    const auto release = Decode(
        Envelope("cell_admission_release", TypedRelease(test.role, wire_id)));
    EXPECT_EQ(std::get<core::CellAdmissionClaimReleaseDTO>(release.request).owner_transaction_id,
              test.id)
        << label;
    EXPECT_EQ(cm::DecodeKernelCellAdmissionRpcRequest(
                  cm::EncodeKernelCellAdmissionRpcRequest(release))
                  .request,
              release.request)
        << label;
  }
}

// The decoders refuse a request digest, a text transaction id, an id for a
// role without one, and a missing id for a kind that needs one.
TEST(CellAdmissionCommandCodec, RefusesTheRetiredClaimIdentityShapes) {
  // A value the decoder refuses, in a well-formed frame.
  const auto refused = [](std::string command, Value request) {
    EXPECT_THROW(static_cast<void>(Decode(Envelope(std::move(command), std::move(request)))),
                 std::invalid_argument);
  };
  // A shape the strict schema refuses (OD-470 (s)).
  const auto malformed = [](std::string command, Value request) {
    EXPECT_THROW(static_cast<void>(Frame(Envelope(std::move(command), std::move(request)))),
                 ViewError);
  };
  const auto apply = core::CellAdmissionClaimKindDTO::kManagerApply;
  const auto manager = core::ApplicationRole::kManager;
  // The baselines decode.
  ASSERT_NO_THROW(static_cast<void>(
      Decode(Envelope("cell_admission_acquire", TypedIntent(apply, manager, Value(3.0))))));
  ASSERT_NO_THROW(static_cast<void>(
      Decode(Envelope("cell_admission_release", TypedRelease(manager, Value(3.0))))));

  malformed("cell_admission_acquire", WithExtraDigest(Intent()));
  malformed("cell_admission_acquire",
            WithExtraDigest(TypedIntent(apply, manager, Value(3.0))));
  malformed("cell_admission_release", WithExtraDigest(Release()));
  malformed("cell_admission_release", WithExtraDigest(TypedRelease(manager, Value(3.0))));

  malformed("cell_admission_acquire", TypedIntent(apply, manager, Value("3")));
  malformed("cell_admission_acquire", TypedIntent(apply, manager, Value("apply.3")));
  malformed("cell_admission_release", TypedRelease(manager, Value("3")));

  refused("cell_admission_acquire", WithMember(Intent(), "owner_transaction_id", Value(1.0)));
  refused("cell_admission_release", WithMember(Release(), "owner_transaction_id", Value(1.0)));
  refused("cell_admission_acquire",
          TypedIntent(core::CellAdmissionClaimKindDTO::kAuthoredScene,
                      core::ApplicationRole::kAuthoredSceneOwner, Value(1.0)));

  refused("cell_admission_acquire", TypedIntent(apply, manager, Value(nullptr)));
  refused("cell_admission_acquire", TypedIntent(apply, manager, Value(0.0)));
  auto missing = Intent().as_object();
  std::erase_if(missing, [](const auto& member) { return member.first == "owner_transaction_id"; });
  malformed("cell_admission_acquire", Value(std::move(missing)));

  // The offer id is typed by the offering role in the same way.
  const auto intervention = [](Value offer_id) {
    auto intent = TypedIntent(core::CellAdmissionClaimKindDTO::kInterventionOrRecovery,
                              core::ApplicationRole::kInterventionOrRecoveryOwner, Value(nullptr));
    return WithMember(
        std::move(intent), "intervention_evidence",
        Value(Value::Object{{"offer_digest", Value(std::string(kDigest))},
                            {"offer_transaction_id", std::move(offer_id)},
                            {"offering_owner_role",
                             Value(std::string(core::ApplicationRoleText(
                                 core::ApplicationRole::kProgramRunner)))},
                            {"parent_program_cycle_claim_generation", Value(nullptr)}}));
  };
  const auto offered =
      Decode(Envelope("cell_admission_acquire", intervention(Value(4.0))));
  EXPECT_EQ(std::get<core::CellAdmissionClaimIntentDTO>(offered.request)
                .intervention_evidence->offer_transaction_id,
            core::CellAdmissionOwnerTransactionId(core::ProgramRunNumber(4U)));
  malformed("cell_admission_acquire", intervention(Value("4")));
}

} // namespace
} // namespace manyforge::roboplan_backend::detail
