#include <gtest/gtest.h>

#include "manager_liveness_rpc_internal.hpp"
#include <manyforge_component_manager/kernel_cell_admission_rpc_internal.hpp>
#include <manyforge_core/io_signal_subsystem.hpp>
#include <manyforge_core/time/fake_clock.hpp>
#include <manyforge_core/types/request_key.hpp>

#include <cstdint>

namespace {
namespace component_manager = manyforge::component_manager;
namespace core = manyforge::core;

core::ManagerLivenessObservationDTO Observation() {
  core::ManagerLivenessStatusDTO status{
      core::CellId("cell"),
      core::RuntimeUnitId("program-runner.cell"),
      core::RuntimeEpoch("runner-epoch"),
      core::RuntimeUnitId("component-manager.cell"),
      core::RuntimePolicyId("manyforge.program-runner.manager-presence.v1"),
      core::RuntimePolicyRevision("1"),
      7U,
      3U,
      core::ManagerLivenessStateDTO::kCurrent,
      false,
      std::nullopt};
  return {status, core::RetainedBundleId("bundle"),
          core::ContentDigest("sha256:" + std::string(64U, 'a'))};
}

class RecordingKernel final : public core::IKernelCellAdmissionPort {
 public:
  core::AuthoringAdmissionDTO GetAuthoringAdmission() const override {
    return {false, core::AdmissionGeneration(1U)};
  }
  core::Result<core::AuthoringAdmissionDTO> UpdateCellAdmissionReadiness(
      const core::CellAdmissionReadinessSnapshotDTO &readiness,
      std::shared_ptr<core::IIoSignalService>* actual_retired_service = nullptr) override {
    if (actual_retired_service) actual_retired_service->reset();
    updated_readiness = readiness;
    if (actual_retired_service) *actual_retired_service = retired_service;
    if (failure) return core::Result<core::AuthoringAdmissionDTO>::Err(*failure);
    return core::Result<core::AuthoringAdmissionDTO>::Ok(
        GetAuthoringAdmission());
  }
  core::Result<void> Publish(
      const core::ManagerLivenessObservationDTO& observation) override {
    published = observation;
    if (failure.has_value()) {
      return core::Result<void>::Err(*failure);
    }
    return core::Result<void>::Ok();
  }
  core::Result<core::CellAdmissionClaimDTO> AcquireCellAdmissionClaim(
      const core::CellAdmissionClaimIntentDTO&) override {
    return core::Result<core::CellAdmissionClaimDTO>::Err(
        core::MakeError("unused"));
  }
  core::Result<core::CellAdmissionClaimDTO> AcquireProgramResetClaim(
      const core::CellAdmissionClaimIntentDTO& intent,
      const core::ProgramCycleStatusDTO& status) override {
    reset_acquired = std::pair{intent, status};
    return core::Result<core::CellAdmissionClaimDTO>::Err(
        core::MakeError("seen"));
  }
  core::Result<core::CellAdmissionClaimDTO> AcquireManagerApplyClaim(
      const core::CellAdmissionClaimIntentDTO& intent,
      const core::RetainedBundleId& candidate) override {
    manager_apply_acquired = std::pair{intent, candidate};
    return core::Result<core::CellAdmissionClaimDTO>::Err(
        core::MakeError("seen"));
  }
  core::Result<core::AuthoringAdmissionDTO> ReleaseCellAdmissionClaim(
      const core::CellAdmissionClaimReleaseDTO&) override {
    return core::Result<core::AuthoringAdmissionDTO>::Err(
        core::MakeError("unused"));
  }
  core::Result<core::AuthoringAdmissionDTO> ReleaseManagerApplyClaim(
      const core::CellAdmissionClaimReleaseDTO& release,
      const core::ManagerApplyReleaseOutcomeDTO& outcome) override {
    manager_apply_released = std::pair{release, outcome};
    return core::Result<core::AuthoringAdmissionDTO>::Err(
        core::MakeError("seen"));
  }
  core::Result<core::CellAdmissionRecoveryReceiptDTO>
  GetCellAdmissionRecoveryReceipt(
      const core::CellAdmissionRecoveryReceiptQueryDTO&) const override {
    return core::Result<core::CellAdmissionRecoveryReceiptDTO>::Err(
        core::MakeError("unused"));
  }
  core::Result<void> ValidateProgramResetSceneAuthorization(
      const core::ProgramResetSceneAuthorizationDTO& authorization)
      const override {
    reset_scene_authorization = authorization;
    if (failure.has_value()) {
      return core::Result<void>::Err(*failure);
    }
    return core::Result<void>::Ok();
  }

  std::optional<core::ManagerLivenessObservationDTO> published;
  std::optional<core::CellAdmissionReadinessSnapshotDTO> updated_readiness;
  mutable std::optional<core::ProgramResetSceneAuthorizationDTO>
      reset_scene_authorization;
  std::optional<core::ErrorDTO> failure;
  std::shared_ptr<core::IIoSignalService> retired_service;
  std::optional<std::pair<core::CellAdmissionClaimIntentDTO, core::ProgramCycleStatusDTO>>
      reset_acquired;
  std::optional<std::pair<core::CellAdmissionClaimIntentDTO, core::RetainedBundleId>>
      manager_apply_acquired;
  std::optional<std::pair<core::CellAdmissionClaimReleaseDTO, core::ManagerApplyReleaseOutcomeDTO>>
      manager_apply_released;
};

// The two liveness-lane commands travel typed on the liveness channel
// (host_liveness.fbs); the request read back is what Dispatch receives.
const manyforge::link::HostLivenessRequestFrame &LivenessRequestOf(const std::string &bytes) {
  const auto *frame = component_manager::detail::VerifiedHostLivenessFrame(bytes);
  EXPECT_NE(frame, nullptr);
  const auto *request = frame->message_as_request();
  EXPECT_NE(request, nullptr);
  return *request;
}

core::CellAdmissionReadinessSnapshotDTO ReadinessRoundTrip(
    const core::CellAdmissionReadinessSnapshotDTO &readiness) {
  const auto bytes =
      component_manager::detail::EncodeCellAdmissionReadinessUpdate(readiness);
  const auto *snapshot =
      LivenessRequestOf(bytes).body_as_cell_admission_update_readiness();
  EXPECT_NE(snapshot, nullptr);
  return component_manager::detail::ReadCellAdmissionReadiness(*snapshot);
}

TEST(KernelCellAdmissionRpcInternal,
     LivenessObservationRoundTripsExactlyAndDispatchesTypedPublish) {
  const auto bytes =
      component_manager::detail::EncodeCellAdmissionLivenessPublication(Observation());
  const auto *observation =
      LivenessRequestOf(bytes).body_as_cell_admission_publish_liveness();
  ASSERT_NE(observation, nullptr);
  const component_manager::detail::KernelCellAdmissionRpcPacket decoded{
      "cell_admission_publish_liveness",
      component_manager::detail::ReadManagerLivenessObservation(*observation)};
  ASSERT_EQ(std::get<core::ManagerLivenessObservationDTO>(decoded.request),
            Observation());

  RecordingKernel kernel;
  const auto response =
      component_manager::detail::DispatchKernelCellAdmissionRpc(kernel, decoded);
  ASSERT_TRUE(kernel.published.has_value());
  EXPECT_EQ(*kernel.published, Observation());
  EXPECT_TRUE(std::holds_alternative<std::monostate>(response));
  constexpr auto kPublish =
      manyforge::link::HostLivenessAdmissionCommand::cell_admission_publish_liveness;
  EXPECT_TRUE(std::holds_alternative<std::monostate>(
      component_manager::detail::DecodeLivenessAdmissionReply(
          component_manager::detail::EncodeLivenessAdmissionReply(
              kPublish, std::monostate{}),
          kPublish)));
}

TEST(KernelCellAdmissionRpcInternal,
     LivenessObservationRequestRejectsMalformedDigestAndWrongDto) {
  auto malformed = Observation();
  // A non-hex last character (same length) is not a sha256 digest.
  auto digest = malformed.required_runtime_set_digest.value();
  ASSERT_EQ(digest.back(), 'a');
  digest.back() = 'G';
  malformed.required_runtime_set_digest = core::ContentDigest(digest);
  EXPECT_THROW(
      static_cast<void>(
          component_manager::detail::EncodeCellAdmissionLivenessPublication(malformed)),
      std::invalid_argument);
  // The binary channel no longer carries the liveness-lane commands.
  EXPECT_THROW(
      component_manager::detail::EncodeKernelCellAdmissionRpcRequest(
          {"cell_admission_publish_liveness", Observation()}),
      std::invalid_argument);
}

TEST(KernelCellAdmissionRpcInternal, LivenessPublicationFailureIsPreserved) {
  RecordingKernel kernel;
  kernel.failure =
      core::MakeError("stale_liveness");
  const auto response = component_manager::detail::DispatchKernelCellAdmissionRpc(
      kernel, {"cell_admission_publish_liveness", Observation()});
  ASSERT_TRUE(std::holds_alternative<core::ErrorDTO>(response));
  EXPECT_EQ(std::get<core::ErrorDTO>(response), *kernel.failure);
}

TEST(KernelCellAdmissionRpcInternal,
     ProgramResetSceneAuthorizationRoundTripsAndDispatches) {
  const auto digest = core::ContentDigest("sha256:" + std::string(64U, 'b'));
  // MFCA4 carries the runner's current cycle status last (OD-139).
  const core::ProgramResetSceneAuthorizationDTO authorization{
      core::ProgramRunNumber(2U),
      core::CellAdmissionClaimGeneration(9U),
      digest, std::nullopt,
      core::ProgramCycleStatusDTO{
          4U, core::ProgramCycleStateDTO::kResetting, core::ProgramRunNumber(2U),
          core::CellAdmissionClaimGeneration(9U), digest,
          core::AcceptedProgramResetDTO{
              core::RequestKey::Make(
                  core::RequestKeyClass::kInternal, 0U,
                  static_cast<std::uint64_t>(core::RequestKeyMinter::kManager), 2U),
              digest, true, false, std::nullopt}}};
  const component_manager::detail::KernelCellAdmissionRpcPacket request{
      "cell_admission_validate_program_reset_scene", authorization};
  const auto decoded =
      component_manager::detail::DecodeKernelCellAdmissionRpcRequest(
          component_manager::detail::EncodeKernelCellAdmissionRpcRequest(
              request));
  ASSERT_EQ(decoded.command, request.command);
  EXPECT_EQ(std::get<core::ProgramResetSceneAuthorizationDTO>(decoded.request),
            authorization);

  RecordingKernel kernel;
  const auto response =
      component_manager::detail::DispatchKernelCellAdmissionRpc(kernel,
                                                                 decoded);
  EXPECT_EQ(kernel.reset_scene_authorization, authorization);
  EXPECT_TRUE(std::holds_alternative<std::monostate>(response));
  const auto response_packet =
      component_manager::detail::DecodeKernelCellAdmissionRpcResponse(
          component_manager::detail::EncodeKernelCellAdmissionRpcResponse(
              decoded.command, response));
  EXPECT_TRUE(
      std::holds_alternative<std::monostate>(response_packet.response));
}

TEST(KernelCellAdmissionRpcInternal, SelectedIdleResetStatusAndAuthorizationRoundTrip) {
  const auto digest = core::ContentDigest("sha256:" + std::string(64U, 'b'));
  const core::AcceptedProgramResetDTO accepted{
      core::RequestKey::Make(
          core::RequestKeyClass::kInternal, 0U,
          static_cast<std::uint64_t>(core::RequestKeyMinter::kManager), 1U),
      digest, true, true, core::CellAdmissionClaimGeneration(9U)};
  core::CellAdmissionReadinessSnapshotDTO readiness;
  readiness.program_cycle_status_current = true;
  readiness.program_cycle_status = core::ProgramCycleStatusDTO{
      3U, core::ProgramCycleStateDTO::kResetting,
      std::nullopt, std::nullopt, std::nullopt, accepted};
  EXPECT_EQ(ReadinessRoundTrip(readiness), readiness);

  const core::ProgramResetSceneAuthorizationDTO authorization{
      core::ProgramRunNumber(0U),
      core::CellAdmissionClaimGeneration(0U), core::ContentDigest(""),
      core::ProgramResetClaimSceneAuthorizationDTO{
          3U, accepted.request_key, accepted.request_payload_digest, *accepted.reset_claim_generation},
      *readiness.program_cycle_status};
  const auto auth_decoded = component_manager::detail::DecodeKernelCellAdmissionRpcRequest(
      component_manager::detail::EncodeKernelCellAdmissionRpcRequest(
          {"cell_admission_validate_program_reset_scene", authorization}));
  EXPECT_EQ(std::get<core::ProgramResetSceneAuthorizationDTO>(auth_decoded.request), authorization);
}

// OD-139: a Program Reset claim acquisition carries the runner's status beside
// its intent; dispatch hands both to the Kernel. The Manager-child binary
// channel never carries it.
TEST(KernelCellAdmissionRpcInternal, ProgramResetAcquireDispatchesTheCarriedStatus) {
  const auto digest = core::ContentDigest("sha256:" + std::string(64U, 'c'));
  const auto key = core::RequestKey::Make(
      core::RequestKeyClass::kInternal, 0U,
      static_cast<std::uint64_t>(core::RequestKeyMinter::kManager), 3U);
  const core::CellAdmissionClaimIntentDTO intent{
      core::CellAdmissionClaimKindDTO::kProgramReset, core::ApplicationRole::kProgramRunner,
      std::nullopt, key.WithPart(2U), core::AdmissionGeneration(1U), {}, std::nullopt,
      std::nullopt};
  const core::ProgramCycleStatusDTO status{
      5U, core::ProgramCycleStateDTO::kResetting, std::nullopt, std::nullopt, std::nullopt,
      core::AcceptedProgramResetDTO{key, digest, true, false, std::nullopt}};
  const component_manager::detail::KernelCellAdmissionRpcPacket packet{
      "cell_admission_acquire",
      component_manager::detail::ProgramResetClaimAcquireRequest{intent, status}};
  RecordingKernel kernel;
  const auto response = component_manager::detail::DispatchKernelCellAdmissionRpc(kernel, packet);
  ASSERT_TRUE(kernel.reset_acquired.has_value());
  EXPECT_EQ(kernel.reset_acquired->first, intent);
  EXPECT_EQ(kernel.reset_acquired->second, status);
  EXPECT_EQ(std::get<core::ErrorDTO>(response).code, "seen");
  EXPECT_THROW(component_manager::detail::EncodeKernelCellAdmissionRpcRequest(packet),
               std::invalid_argument);
}

core::RequestKey ClaimKey(const std::uint64_t sequence) {
  return core::RequestKey::Make(
      core::RequestKeyClass::kInternal, 0U,
      static_cast<std::uint64_t>(core::RequestKeyMinter::kManager), sequence);
}

core::CellAdmissionClaimIntentDTO ClaimIntent(
    const core::CellAdmissionClaimKindDTO kind, const core::ApplicationRole role,
    std::optional<core::CellAdmissionOwnerTransactionId> id) {
  core::CellAdmissionClaimIntentDTO intent{
      kind, role, std::move(id), ClaimKey(11U), core::AdmissionGeneration(4U),
      core::CellAdmissionScopeDTO{{core::ResourceId("robot.arm")}, {}},
      std::nullopt, std::nullopt};
  if (kind == core::CellAdmissionClaimKindDTO::kProgramCycle)
    intent.program_cycle_evidence = core::ProgramCycleAdmissionEvidenceDTO{
        core::ProgramRevision("revision-1"), core::ProgramRevision("revision-1")};
  return intent;
}

core::CellAdmissionClaimReleaseDTO ClaimRelease(
    const core::ApplicationRole role,
    std::optional<core::CellAdmissionOwnerTransactionId> id) {
  return {role, std::move(id), ClaimKey(11U), core::AdmissionGeneration(4U),
          core::CellAdmissionClaimGeneration(6U),
          {core::CellAdmissionSettlementKindDTO::kOwnerCommit,
           core::ContentDigest("sha256:" + std::string(64U, 'd'))}};
}

// Intents with and without an owner transaction id decode to the same typed
// DTO and re-encode to the same bytes.
TEST(KernelCellAdmissionRpcInternal, ClaimIntentRoundTripsWithAndWithoutTransactionId) {
  for (const auto &intent :
       {ClaimIntent(core::CellAdmissionClaimKindDTO::kManagerApply,
                    core::ApplicationRole::kManager, core::ApplyId(3U)),
        ClaimIntent(core::CellAdmissionClaimKindDTO::kProgramCycle,
                    core::ApplicationRole::kProgramRunner, core::ProgramRunNumber(4U)),
        ClaimIntent(core::CellAdmissionClaimKindDTO::kManualOperation,
                    core::ApplicationRole::kManualOperationOwner, core::OperationNumber(5U)),
        ClaimIntent(core::CellAdmissionClaimKindDTO::kAuthoringMutation,
                    core::ApplicationRole::kAuthoringOwner, std::nullopt)}) {
    const component_manager::detail::KernelCellAdmissionRpcPacket packet{
        "cell_admission_acquire", intent};
    const auto encoded =
        component_manager::detail::EncodeKernelCellAdmissionRpcRequest(packet);
    const auto decoded =
        component_manager::detail::DecodeKernelCellAdmissionRpcRequest(encoded);
    ASSERT_EQ(decoded.command, packet.command);
    const auto &round_trip = std::get<core::CellAdmissionClaimIntentDTO>(decoded.request);
    EXPECT_EQ(round_trip, intent);
    EXPECT_EQ(round_trip.owner_transaction_id.has_value(),
              intent.owner_transaction_id.has_value());
    if (intent.owner_transaction_id) {
      EXPECT_EQ(round_trip.owner_transaction_id->index(),
                intent.owner_transaction_id->index());
    }
    EXPECT_EQ(component_manager::detail::EncodeKernelCellAdmissionRpcRequest(decoded),
              encoded);
  }
}

// Releases with and without an owner transaction id round-trip exactly.
TEST(KernelCellAdmissionRpcInternal, ClaimReleaseRoundTripsWithAndWithoutTransactionId) {
  for (const auto &release :
       {ClaimRelease(core::ApplicationRole::kManager, core::ApplyId(3U)),
        ClaimRelease(core::ApplicationRole::kProgramRunner, core::ProgramRunNumber(4U)),
        ClaimRelease(core::ApplicationRole::kManualOperationOwner, core::OperationNumber(5U)),
        ClaimRelease(core::ApplicationRole::kAuthoringOwner, std::nullopt)}) {
    const component_manager::detail::KernelCellAdmissionRpcPacket packet{
        "cell_admission_release", release};
    const auto encoded =
        component_manager::detail::EncodeKernelCellAdmissionRpcRequest(packet);
    const auto decoded =
        component_manager::detail::DecodeKernelCellAdmissionRpcRequest(encoded);
    ASSERT_EQ(decoded.command, packet.command);
    EXPECT_EQ(std::get<core::CellAdmissionClaimReleaseDTO>(decoded.request), release);
    EXPECT_EQ(component_manager::detail::EncodeKernelCellAdmissionRpcRequest(decoded),
              encoded);
  }
}

// A plain acquire and a plain release end with a zero presence byte.
TEST(KernelCellAdmissionRpcInternal, PlainAcquireAndReleaseEndWithAbsentManagerApplyFacts) {
  const auto acquire = component_manager::detail::EncodeKernelCellAdmissionRpcRequest(
      {"cell_admission_acquire",
       ClaimIntent(core::CellAdmissionClaimKindDTO::kManagerApply,
                   core::ApplicationRole::kManager, core::ApplyId(3U))});
  const auto release = component_manager::detail::EncodeKernelCellAdmissionRpcRequest(
      {"cell_admission_release", ClaimRelease(core::ApplicationRole::kManager, core::ApplyId(3U))});
  EXPECT_EQ(acquire.back(), '\0');
  EXPECT_EQ(release.back(), '\0');
  EXPECT_TRUE(std::holds_alternative<core::CellAdmissionClaimIntentDTO>(
      component_manager::detail::DecodeKernelCellAdmissionRpcRequest(acquire).request));
  EXPECT_TRUE(std::holds_alternative<core::CellAdmissionClaimReleaseDTO>(
      component_manager::detail::DecodeKernelCellAdmissionRpcRequest(release).request));
}

// A Manager-Apply acquire carries its candidate bundle and dispatches to the
// Manager-Apply port method.
TEST(KernelCellAdmissionRpcInternal, ManagerApplyClaimAcquireRoundTripsAndDispatches) {
  const component_manager::detail::ManagerApplyClaimAcquireRequest request{
      ClaimIntent(core::CellAdmissionClaimKindDTO::kManagerApply,
                  core::ApplicationRole::kManager, core::ApplyId(3U)),
      core::RetainedBundleId("candidate-bundle")};
  const component_manager::detail::KernelCellAdmissionRpcPacket packet{
      "cell_admission_acquire", request};
  const auto encoded = component_manager::detail::EncodeKernelCellAdmissionRpcRequest(packet);
  const auto decoded = component_manager::detail::DecodeKernelCellAdmissionRpcRequest(encoded);
  ASSERT_EQ(decoded.command, packet.command);
  EXPECT_EQ(std::get<component_manager::detail::ManagerApplyClaimAcquireRequest>(decoded.request),
            request);
  EXPECT_EQ(component_manager::detail::EncodeKernelCellAdmissionRpcRequest(decoded), encoded);

  RecordingKernel kernel;
  static_cast<void>(component_manager::detail::DispatchKernelCellAdmissionRpc(kernel, decoded));
  ASSERT_TRUE(kernel.manager_apply_acquired.has_value());
  EXPECT_EQ(kernel.manager_apply_acquired->first, request.intent);
  EXPECT_EQ(kernel.manager_apply_acquired->second, request.candidate_retained_bundle_id);
}

// A Manager-Apply release carries the Apply's outcome and dispatches to the
// Manager-Apply port method.
TEST(KernelCellAdmissionRpcInternal, ManagerApplyClaimReleaseRoundTripsAndDispatches) {
  for (const bool succeeded : {false, true}) {
    const component_manager::detail::ManagerApplyClaimReleaseRequest request{
        ClaimRelease(core::ApplicationRole::kManager, core::ApplyId(3U)),
        core::ManagerApplyReleaseOutcomeDTO{core::ApplyId(3U), core::ApplyGeneration(2U),
                                            succeeded}};
    const component_manager::detail::KernelCellAdmissionRpcPacket packet{
        "cell_admission_release", request};
    const auto encoded = component_manager::detail::EncodeKernelCellAdmissionRpcRequest(packet);
    const auto decoded = component_manager::detail::DecodeKernelCellAdmissionRpcRequest(encoded);
    ASSERT_EQ(decoded.command, packet.command);
    EXPECT_EQ(std::get<component_manager::detail::ManagerApplyClaimReleaseRequest>(decoded.request),
              request);
    EXPECT_EQ(component_manager::detail::EncodeKernelCellAdmissionRpcRequest(decoded), encoded);

    RecordingKernel kernel;
    static_cast<void>(component_manager::detail::DispatchKernelCellAdmissionRpc(kernel, decoded));
    ASSERT_TRUE(kernel.manager_apply_released.has_value());
    EXPECT_EQ(kernel.manager_apply_released->first, request.release);
    EXPECT_EQ(kernel.manager_apply_released->second, request.outcome);
  }
}

// Only a Manager-Apply intent may carry a candidate bundle.
TEST(KernelCellAdmissionRpcInternal, CandidateBundleOnOtherClaimKindIsRefused) {
  const auto encoded = component_manager::detail::EncodeKernelCellAdmissionRpcRequest(
      {"cell_admission_acquire",
       component_manager::detail::ManagerApplyClaimAcquireRequest{
           ClaimIntent(core::CellAdmissionClaimKindDTO::kAuthoringMutation,
                       core::ApplicationRole::kAuthoringOwner, std::nullopt),
           core::RetainedBundleId("candidate-bundle")}});
  EXPECT_THROW(component_manager::detail::DecodeKernelCellAdmissionRpcRequest(encoded),
               std::invalid_argument);
}

// The layout without the trailing presence byte is refused.
TEST(KernelCellAdmissionRpcInternal, AcquireAndReleaseWithoutPresenceByteAreRefused) {
  auto acquire = component_manager::detail::EncodeKernelCellAdmissionRpcRequest(
      {"cell_admission_acquire",
       ClaimIntent(core::CellAdmissionClaimKindDTO::kManagerApply,
                   core::ApplicationRole::kManager, core::ApplyId(3U))});
  auto release = component_manager::detail::EncodeKernelCellAdmissionRpcRequest(
      {"cell_admission_release", ClaimRelease(core::ApplicationRole::kManager, core::ApplyId(3U))});
  acquire.pop_back();
  release.pop_back();
  EXPECT_THROW(component_manager::detail::DecodeKernelCellAdmissionRpcRequest(acquire),
               std::invalid_argument);
  EXPECT_THROW(component_manager::detail::DecodeKernelCellAdmissionRpcRequest(release),
               std::invalid_argument);
}

// A transaction id on a role that has no transaction number is refused on
// decode, for an intent and for a release.
TEST(KernelCellAdmissionRpcInternal, TransactionIdOnRoleWithoutNumberIsRefused) {
  // Layout: magic, command string (u64 length + bytes), then the DTO; an
  // intent starts with kind and role (u64 each), a release with role.
  const auto id_offset = [](const std::string &command, const std::size_t leading_u64s) {
    return std::string_view("MFCA4").size() + sizeof(std::uint64_t) + command.size() +
           leading_u64s * sizeof(std::uint64_t);
  };
  // Splices the present id (presence byte + u64) of `with_id` into `without_id`.
  const auto splice = [](const std::string &without_id, const std::string &with_id,
                         const std::size_t offset) {
    EXPECT_EQ(without_id.at(offset), '\0');
    EXPECT_EQ(with_id.at(offset), '\1');
    EXPECT_EQ(with_id.size(), without_id.size() + sizeof(std::uint64_t));
    return without_id.substr(0U, offset) +
           with_id.substr(offset, 1U + sizeof(std::uint64_t)) +
           without_id.substr(offset + 1U);
  };

  const std::string acquire = "cell_admission_acquire";
  const auto authoring = component_manager::detail::EncodeKernelCellAdmissionRpcRequest(
      {acquire, ClaimIntent(core::CellAdmissionClaimKindDTO::kAuthoringMutation,
                            core::ApplicationRole::kAuthoringOwner, std::nullopt)});
  const auto manager = component_manager::detail::EncodeKernelCellAdmissionRpcRequest(
      {acquire, ClaimIntent(core::CellAdmissionClaimKindDTO::kManagerApply,
                            core::ApplicationRole::kManager, core::ApplyId(3U))});
  const auto intent_offset = id_offset(acquire, 2U);
  ASSERT_LT(intent_offset, authoring.size());
  EXPECT_NO_THROW(component_manager::detail::DecodeKernelCellAdmissionRpcRequest(authoring));
  EXPECT_THROW(component_manager::detail::DecodeKernelCellAdmissionRpcRequest(
                   splice(authoring, manager, intent_offset)),
               std::invalid_argument);

  const std::string release_command = "cell_admission_release";
  const auto authoring_release = component_manager::detail::EncodeKernelCellAdmissionRpcRequest(
      {release_command, ClaimRelease(core::ApplicationRole::kAuthoringOwner, std::nullopt)});
  const auto manager_release = component_manager::detail::EncodeKernelCellAdmissionRpcRequest(
      {release_command, ClaimRelease(core::ApplicationRole::kManager, core::ApplyId(3U))});
  const auto release_offset = id_offset(release_command, 1U);
  ASSERT_LT(release_offset, authoring_release.size());
  EXPECT_NO_THROW(
      component_manager::detail::DecodeKernelCellAdmissionRpcRequest(authoring_release));
  EXPECT_THROW(component_manager::detail::DecodeKernelCellAdmissionRpcRequest(
                   splice(authoring_release, manager_release, release_offset)),
               std::invalid_argument);
}

core::CellAdmissionReadinessSnapshotDTO ReadinessWithRunnerLoss() {
  core::CellAdmissionReadinessSnapshotDTO readiness;
  readiness.program_runner_loss = core::ProgramRunnerContactLossDTO{
      core::ProgramCycleStatusDTO{
          7U, core::ProgramCycleStateDTO::kRunning, core::ProgramRunNumber(1U),
          core::CellAdmissionClaimGeneration(3U), std::nullopt, std::nullopt},
      "program_runner_liveness_probe",
      core::MakeError("program_runner_contact_lost")};
  return readiness;
}

TEST(KernelCellAdmissionRpcInternal, ReadinessWithoutRunnerLossRoundTrips) {
  const core::CellAdmissionReadinessSnapshotDTO readiness;
  EXPECT_EQ(ReadinessRoundTrip(readiness), readiness);
  const auto bytes =
      component_manager::detail::EncodeCellAdmissionReadinessUpdate(readiness);
  const auto *snapshot =
      LivenessRequestOf(bytes).body_as_cell_admission_update_readiness();
  ASSERT_NE(snapshot, nullptr);
  EXPECT_EQ(snapshot->program_runner_loss(), nullptr);
  EXPECT_EQ(snapshot->program_cycle_status(), nullptr);
}

TEST(KernelCellAdmissionRpcInternal,
     RunnerContactLossReadinessRoundTripsAndDispatches) {
  for (const auto *predicate :
       {"program_runner_liveness_probe", "program_runner_liveness_renewal",
        "program_runner_reconciliation_renewal", "program_runner_fault"}) {
    auto readiness = ReadinessWithRunnerLoss();
    readiness.program_runner_loss->failure_predicate = predicate;
    if (std::string_view(predicate) == "program_runner_fault")
      readiness.program_runner_loss->error = core::MakeError("program_runner_fault");
    const component_manager::detail::KernelCellAdmissionRpcPacket decoded{
        "cell_admission_update_readiness", ReadinessRoundTrip(readiness)};
    EXPECT_EQ(
        std::get<core::CellAdmissionReadinessSnapshotDTO>(decoded.request),
        readiness);
    RecordingKernel kernel;
    const auto response =
        component_manager::detail::DispatchKernelCellAdmissionRpc(kernel,
                                                                  decoded);
    EXPECT_EQ(kernel.updated_readiness, readiness);
    EXPECT_TRUE(std::holds_alternative<core::AuthoringAdmissionDTO>(response));
  }
}

TEST(KernelCellAdmissionRpcInternal,
     RunnerContactLossReadinessRejectsInvalidDtoAndExtension) {
  // CHANGED-BY: error-text slice (OD-516/518): ProgramRunnerContactLoss carries
  // one typed error instead of `message`/`fault_code`, so the message-text
  // malformations (3, 6) no longer exist; 8 is now a mismatched typed error.
  for (const int malformed : {2, 4, 5, 7, 8}) {
    auto readiness = ReadinessWithRunnerLoss();
    auto &loss = *readiness.program_runner_loss;
    if (malformed == 2)
      loss.failure_predicate = "unknown_contact_failure";
    if (malformed == 4)
      loss.established_cycle.program_run_id.reset();
    if (malformed == 5)
      loss.established_cycle.cycle_claim_generation.reset();
    if (malformed == 7)
      loss.established_cycle.state =
          core::ProgramCycleStateDTO::kTerminalAwaitingReset;
    if (malformed == 8) {
      loss.failure_predicate = "program_runner_fault";
      loss.error = core::ErrorDTO{};
    }
    EXPECT_THROW(static_cast<void>(
                     component_manager::detail::EncodeCellAdmissionReadinessUpdate(
                         readiness)),
                 std::invalid_argument);
  }
  // A truncated frame does not verify.
  const auto encoded = component_manager::detail::EncodeCellAdmissionReadinessUpdate(
      ReadinessWithRunnerLoss());
  for (const std::size_t size : {std::size_t{0U}, encoded.size() / 4U, encoded.size() / 2U})
    EXPECT_EQ(component_manager::detail::VerifiedHostLivenessFrame(
                  std::string_view(encoded).substr(0U, size)),
              nullptr)
        << size;
}

TEST(KernelCellAdmissionRpcInternal,
     AffectedServicePinSurvivesUpdateErrorAndIsNeverPartOfTheWire) {
  core::FakeClock clock;
  core::IoSignalLimitsDTO limits{};
  limits.maximum_sources = 1U;
  limits.maximum_signals = 1U;
  limits.records_per_source = 4U;
  limits.maximum_watches = 4U;
  limits.maximum_identity_bytes = 256U;
  auto created = core::IoSignalSubsystem::Create({1U, {}}, limits, clock);
  ASSERT_TRUE(created.ok());
  std::shared_ptr<core::IIoSignalService> service(std::move(created.value()));
  RecordingKernel kernel;
  kernel.retired_service = service;
  const component_manager::detail::KernelCellAdmissionRpcPacket request{
      "cell_admission_update_readiness", ReadinessWithRunnerLoss()};
  const auto wire = component_manager::detail::EncodeCellAdmissionReadinessUpdate(
      std::get<core::CellAdmissionReadinessSnapshotDTO>(request.request));
  for (const bool fails_after_mutation : {false, true}) {
    if (fails_after_mutation)
      kernel.failure = core::MakeError("journal_failed");
    std::shared_ptr<core::IIoSignalService> affected;
    const auto response = component_manager::detail::DispatchKernelCellAdmissionRpc(
        kernel, request, &affected);
    EXPECT_EQ(affected, service);
    EXPECT_EQ(std::holds_alternative<core::ErrorDTO>(response), fails_after_mutation);
    EXPECT_EQ(component_manager::detail::EncodeCellAdmissionReadinessUpdate(
                  std::get<core::CellAdmissionReadinessSnapshotDTO>(request.request)),
              wire);
  }
  // A later unchanged heartbeat must not reuse an earlier notification.
  kernel.retired_service.reset();
  kernel.failure.reset();
  auto affected = service;
  const component_manager::detail::KernelCellAdmissionRpcPacket heartbeat{
      "cell_admission_update_readiness", core::CellAdmissionReadinessSnapshotDTO{}};
  const auto response = component_manager::detail::DispatchKernelCellAdmissionRpc(
      kernel, heartbeat, &affected);
  EXPECT_FALSE(affected);
  EXPECT_TRUE(std::holds_alternative<core::AuthoringAdmissionDTO>(response));
}

TEST(KernelCellAdmissionRpcInternal,
     TypedFailureCarriesItsExternalTextByteForByte) {
  auto failure_error = core::MakeError("cell_admission_request_failed");
  failure_error.producer = "kernel";
  // A controller's text is not NFC: the blob carries the exact bytes together
  // with its cut flag, and the error its reference (C19, OD-547 (1)).
  // Set directly: SetExternalText would NFC-normalize it at entry (OD-552);
  // the wire itself keeps whatever bytes it is given.
  failure_error.external_text = std::make_unique<core::ExternalText>();
  failure_error.external_text->text = "e\xCC\x81";
  ASSERT_NE(failure_error.external_text, nullptr);
  failure_error.external_text->cut = true;
  {
    manyforge::core::ErrorReference reference;
    reference.writer_epoch = 0x90ULL;
    reference.sequence = 9U;
    manyforge::core::SetReference(failure_error, reference);
  }
  const auto encoded =
      component_manager::detail::EncodeKernelCellAdmissionRpcResponse(
          "cell_admission_get", failure_error);
  const auto decoded =
      component_manager::detail::DecodeKernelCellAdmissionRpcResponse(encoded);
  EXPECT_EQ(decoded.command, "cell_admission_get");
  const auto *decoded_error = std::get_if<core::ErrorDTO>(&decoded.response);
  ASSERT_NE(decoded_error, nullptr);
  ASSERT_NE(decoded_error->external_text, nullptr);
  EXPECT_EQ(decoded_error->external_text->text, "e\xCC\x81");
  EXPECT_TRUE(decoded_error->external_text->cut);
  ASSERT_NE(decoded_error->reference, nullptr);
  EXPECT_EQ(decoded_error->reference->sequence, 9U);
  EXPECT_EQ(*decoded_error, failure_error);
}

} // namespace
