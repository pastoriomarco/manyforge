#include <gtest/gtest.h>

#include "manager_liveness_rpc_internal.hpp"
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <array>
#include <stdexcept>
#include <string>

namespace manyforge::component_manager::detail {
namespace {

using namespace manyforge::core;

constexpr auto kFullSet = manyforge::link::HostLivenessRequiredRows::full_set;
constexpr auto kOwnRow = manyforge::link::HostLivenessRequiredRows::own_row;

constexpr std::string_view kDigest =
    "sha256:1111111111111111111111111111111111111111111111111111111111111111";
constexpr std::string_view kDigest2 =
    "sha256:2222222222222222222222222222222222222222222222222222222222222222";
// A Scene id is an exact sha256 digest (SceneRevision::valid).
constexpr std::string_view kSceneId =
    "sha256:3333333333333333333333333333333333333333333333333333333333333333";
constexpr std::string_view kEmptySceneId =
    "sha256:4444444444444444444444444444444444444444444444444444444444444444";

ActiveBundlePublicationReceiptDTO ApplyPublication() {
  const ProjectionRevisionDTO projection{
      RetainedBundleId("bundle.1"), GraphRevision("graph.1"),
      {SceneId(std::string(kSceneId)), 2U, ContentDigest(std::string(kDigest2))}};
  return {{NamedApplyPublicationTransactionDTO{ApplyId(5U), ApplyGeneration(1U)},
           projection, projection.retained_bundle_id, projection.graph_revision,
           ActiveBundlePublicationGeneration(3U), ContentDigest(std::string(kDigest2))},
          ActiveBundlePublicationGeneration(4U),
          ContentDigest(std::string(kDigest))};
}

ActiveBundlePublicationReceiptDTO BootstrapPublication() {
  const ProjectionRevisionDTO projection{
      RetainedBundleId("bundle.empty"), GraphRevision("graph.empty"),
      {SceneId(std::string(kEmptySceneId)), 1U, ContentDigest(std::string(kDigest2))}};
  return {{BootstrapPublicationTransactionDTO{BootstrapId("bootstrap.1"),
                                              BootstrapGeneration(1U)},
           projection, projection.retained_bundle_id, projection.graph_revision,
           std::nullopt, ContentDigest(std::string(kDigest2))},
          ActiveBundlePublicationGeneration(1U),
          ContentDigest(std::string(kDigest))};
}

ManagerLivenessTransportRequestDTO Request() {
  const ManagerLivenessPolicyDTO policy{
      RuntimePolicyId("policy.native"),
      RuntimePolicyRevision(std::string(kDigest)),
      250};
  std::vector<RequiredManagerLivenessReceiverDTO> receivers{
      {RuntimeUnitId("native.a"), RuntimeEpoch("epoch.a"),
       policy.runtime_policy_id, policy.runtime_policy_revision},
      {RuntimeUnitId("native.b"), RuntimeEpoch("epoch.b"),
       policy.runtime_policy_id, policy.runtime_policy_revision}};
  const auto set_digest = ComputeRequiredRuntimeSetDigest(receivers);
  ManagerLivenessRequiredSetDTO set{CellId("cell.1"),
                                    RetainedBundleId("bundle.1"),
                                    set_digest,
                                    RuntimeUnitId("manager.1"),
                                    std::move(receivers)};
  return {set.required_receivers.front().runtime_unit_id,
          ApplyPublication(),
          set,
          policy,
          ManagerHeartbeatDTO{
              set.cell_id, set.manager_runtime_unit_id, 7U,
              policy.runtime_policy_id, policy.runtime_policy_revision},
          ManagerLivenessReconciliationAck{
              set.cell_id, set.manager_runtime_unit_id,
              set.active_bundle_id, set.required_runtime_set_digest,
              ContentDigest(std::string(kDigest2))}};
}

class LivenessObservations final : public IManagerLivenessObservationPort {
public:
  Result<void>
  Publish(const ManagerLivenessObservationDTO &observation) override {
    values.push_back(observation);
    return Result<void>::Ok();
  }

  std::vector<ManagerLivenessObservationDTO> values;
};

// The renewal as the host reads it from the liveness frame.
ManagerLivenessTransportRequestDTO RenewalRoundTrip(
    const ManagerLivenessTransportRequestDTO &request) {
  const auto bytes = EncodeManagerLivenessRenewal(request, kFullSet);
  const auto *frame = VerifiedHostLivenessFrame(bytes);
  const auto *body = frame == nullptr || frame->message_as_request() == nullptr
                         ? nullptr
                         : frame->message_as_request()->body_as_manager_liveness_renewal();
  if (body == nullptr) throw std::logic_error("not a renewal frame");
  return ReadManagerLivenessRenewal(*body);
}

ManagerLivenessReceiverConfig ReceiverConfig() {
  const auto request = Request();
  const auto &receiver = request.required_set.required_receivers.front();
  return {request.required_set.cell_id,
          receiver.runtime_unit_id,
          receiver.runtime_epoch,
          request.required_set.manager_runtime_unit_id,
          request.policy,
          request.required_set.active_bundle_id,
          request.required_set.required_runtime_set_digest};
}

TEST(ManagerLivenessCommandAdmission, IsInitiallyClosedAndOpens) {
  ManagerLivenessCommandAdmission admission;
  EXPECT_FALSE(admission.open());
  EXPECT_FALSE(admission.Allows(ManagerLivenessCommandClass::kEffectful));
  EXPECT_TRUE(admission.Allows(ManagerLivenessCommandClass::kStop));
  EXPECT_TRUE(admission.Allows(ManagerLivenessCommandClass::kReadOnly));
  admission.Open();
  ASSERT_TRUE(admission.open());
  EXPECT_TRUE(admission.Allows(ManagerLivenessCommandClass::kEffectful));
}

TEST(ManagerLivenessCommandAdmission, RequiredSetRebindCloses) {
  ManagerLivenessCommandAdmission admission;
  admission.Open();
  ASSERT_TRUE(admission.open());

  admission.CloseForRequiredSetRebind();
  EXPECT_FALSE(admission.open());
}

TEST(ManagerLivenessCommandAdmission,
     ExactReportOpensAndAQuietManagerNeverClosesOrContains) {
  LivenessObservations observations;
  ManagerLivenessCommandAdmission admission;
  ChildOwnedManagerLivenessReceiver child_lifetime;
  child_lifetime.Install(ReceiverConfig(), observations);
  auto *const receiver = child_lifetime.get();
  ASSERT_NE(receiver, nullptr);

  const auto request = Request();
  ASSERT_TRUE(receiver->Renew(request.heartbeat).ok());
  ASSERT_TRUE(receiver->CompleteReconciliation(*request.reconciliation).ok());
  admission.Open();
  ASSERT_TRUE(admission.Allows(ManagerLivenessCommandClass::kEffectful));
  auto next = request.heartbeat;
  ++next.heartbeat_sequence;
  ASSERT_TRUE(receiver->Renew(next).ok());
  EXPECT_TRUE(admission.Allows(ManagerLivenessCommandClass::kEffectful));
}

TEST(ManagerLivenessBatchPolicy,
     NativeSubsetCarriesFullCrossTransportSetAndOneBatchDeadline) {
  std::array requests{Request(), Request()};
  const auto &native_policy = requests[0].policy;
  for (auto &request : requests) {
    request.required_set.required_receivers.push_back(
        {RuntimeUnitId("program-runner.external"),
         RuntimeEpoch("program-runner.epoch"),
         RuntimePolicyId("policy.program-runner"), RuntimePolicyRevision("1")});
    request.required_set.required_runtime_set_digest =
        ComputeRequiredRuntimeSetDigest(
            request.required_set.required_receivers);
    request.reconciliation->required_runtime_set_digest =
        request.required_set.required_runtime_set_digest;
  }
  requests[1].receiver_runtime_unit_id =
      requests[1].required_set.required_receivers[1].runtime_unit_id;
  EXPECT_NO_THROW(static_cast<void>(EncodeManagerLivenessRenewal(requests[0], kFullSet)));
  EXPECT_NO_THROW(static_cast<void>(EncodeManagerLivenessRenewal(requests[1], kFullSet)));
  EXPECT_EQ(requests[0].required_set, requests[1].required_set);
  ASSERT_EQ(requests[0].required_set.required_receivers.size(), 3U);
  for (const auto &request : requests) {
    EXPECT_EQ(request.policy, native_policy);
    EXPECT_EQ(request.required_set.required_runtime_set_digest,
              ComputeRequiredRuntimeSetDigest(
                  request.required_set.required_receivers));
    EXPECT_EQ(request.required_set.required_receivers.back().runtime_unit_id,
              RuntimeUnitId("program-runner.external"));
  }

}

TEST(ManagerLivenessRpcInternal,
     RoundTripsExactPolicyRequiredSetHeartbeatAndReconciliation) {
  const auto request = Request();
  const auto decoded = RenewalRoundTrip(request);
  EXPECT_EQ(decoded.receiver_runtime_unit_id, request.receiver_runtime_unit_id);
  EXPECT_EQ(decoded.required_set, request.required_set);
  EXPECT_EQ(decoded.policy, request.policy);
  EXPECT_EQ(decoded.heartbeat, request.heartbeat);
  ASSERT_EQ(decoded.reconciliation.has_value(),
            request.reconciliation.has_value());
  ASSERT_TRUE(decoded.reconciliation.has_value());
  const auto &decoded_ack = *decoded.reconciliation;
  const auto &request_ack = *request.reconciliation;
  EXPECT_EQ(decoded_ack.cell_id, request_ack.cell_id);
  EXPECT_EQ(decoded_ack.manager_runtime_unit_id,
            request_ack.manager_runtime_unit_id);
  EXPECT_EQ(decoded_ack.active_bundle_id, request_ack.active_bundle_id);
  EXPECT_EQ(decoded_ack.required_runtime_set_digest,
            request_ack.required_runtime_set_digest);
  EXPECT_EQ(decoded_ack.reconciliation_evidence_digest,
            request_ack.reconciliation_evidence_digest);

  const auto &receiver = request.required_set.required_receivers.front();
  ManagerLivenessStatusDTO status{request.required_set.cell_id,
                                  receiver.runtime_unit_id,
                                  receiver.runtime_epoch,
                                  request.required_set.manager_runtime_unit_id,
                                  request.policy.runtime_policy_id,
                                  request.policy.runtime_policy_revision,
                                  request.heartbeat.heartbeat_sequence,
                                  3U,
                                  ManagerLivenessStateDTO::kCurrent,
                                  false,
                                  std::nullopt};
  ManagerLivenessObservationDTO observation{
      status, request.required_set.active_bundle_id,
      request.required_set.required_runtime_set_digest};
  EXPECT_EQ(DecodeManagerLivenessRenewalReply(
                EncodeManagerLivenessRenewalReply(observation)),
            observation);
}

TEST(ManagerLivenessRpcInternal,
     HeterogeneousRequiredSetUsesOnlyNamedReceiverPolicy) {
  auto request = Request();
  auto &other_receiver = request.required_set.required_receivers.back();
  other_receiver.runtime_policy_id = RuntimePolicyId("policy.program-runner");
  other_receiver.runtime_policy_revision = RuntimePolicyRevision("1");
  request.required_set.required_runtime_set_digest =
      ComputeRequiredRuntimeSetDigest(request.required_set.required_receivers);
  request.reconciliation->required_runtime_set_digest =
      request.required_set.required_runtime_set_digest;

  const auto decoded = RenewalRoundTrip(request);
  EXPECT_EQ(decoded, request);
  EXPECT_EQ(EncodeManagerLivenessRenewal(decoded, kFullSet),
            EncodeManagerLivenessRenewal(request, kFullSet));

  request.policy.runtime_policy_id = other_receiver.runtime_policy_id;
  request.policy.runtime_policy_revision =
      other_receiver.runtime_policy_revision;
  request.heartbeat.runtime_policy_id = request.policy.runtime_policy_id;
  request.heartbeat.runtime_policy_revision =
      request.policy.runtime_policy_revision;
  EXPECT_THROW(static_cast<void>(EncodeManagerLivenessRenewal(request, kFullSet)),
               std::invalid_argument);
}

TEST(ManagerLivenessRpcInternal,
     RejectsMissingDuplicateForeignDigestAndNonCanonicalSequence) {
  auto request = Request();
  auto malformed = EncodeManagerLivenessRenewal(request, kFullSet);
  malformed.resize(malformed.size() / 2U);
  EXPECT_EQ(VerifiedHostLivenessFrame(malformed), nullptr);

  request.required_set.required_receivers.push_back(
      request.required_set.required_receivers.front());
  EXPECT_THROW(static_cast<void>(EncodeManagerLivenessRenewal(request, kFullSet)),
               std::invalid_argument);

  request = Request();
  request.receiver_runtime_unit_id = RuntimeUnitId("foreign.receiver");
  EXPECT_THROW(static_cast<void>(EncodeManagerLivenessRenewal(request, kFullSet)),
               std::invalid_argument);
  request = Request();
  request.active_publication.publication_generation = ActiveBundlePublicationGeneration(0U);
  EXPECT_THROW(static_cast<void>(EncodeManagerLivenessRenewal(request, kFullSet)),
               std::invalid_argument);
  request = Request();
  request.active_publication.durable_public_pointer_content_digest = ContentDigest("foreign");
  EXPECT_THROW(static_cast<void>(EncodeManagerLivenessRenewal(request, kFullSet)),
               std::invalid_argument);

  // A frame of the other channel, or a renewal request, is no renewal reply.
  EXPECT_EQ(VerifiedHostLivenessFrame(EncodeHostShutdownRequest()), nullptr);
  EXPECT_THROW(static_cast<void>(DecodeManagerLivenessRenewalReply(
                   EncodeHostShutdownRequest())),
               std::invalid_argument);
  EXPECT_THROW(static_cast<void>(DecodeManagerLivenessRenewalReply(
                   EncodeManagerLivenessRenewal(Request(), kFullSet))),
               std::invalid_argument);
  try {
    static_cast<void>(DecodeManagerLivenessRenewalReply(EncodeManagerLivenessRejection(
        manyforge::link::HostLivenessRejectionReason::superseded_active_publication)));
    FAIL() << "expected typed Manager-liveness rejection";
  } catch (const ManagerLivenessRpcRejection &rejection) {
    EXPECT_EQ(rejection.reason(),
              manyforge::link::HostLivenessRejectionReason::superseded_active_publication);
  }
}

// The request carries the Manager's whole publication receipt, for a named
// Apply and for a bootstrap.
TEST(ManagerLivenessRpcInternal, RoundTripsNamedApplyAndBootstrapPublication) {
  for (const auto &publication : {ApplyPublication(), BootstrapPublication()}) {
    ASSERT_TRUE(publication.valid());
    auto request = Request();
    request.active_publication = publication;
    const auto bytes = EncodeManagerLivenessRenewal(request, kFullSet);
    const auto decoded = RenewalRoundTrip(request);
    EXPECT_EQ(decoded, request);
    EXPECT_EQ(EncodeManagerLivenessRenewal(decoded, kFullSet), bytes);
  }
}

// OD-499 (46), C8: a delta renewal carries only the receiver's own row and
// says so; the digest still names the whole set, every other member is the
// snapshot's.
TEST(ManagerLivenessRpcInternal, ADeltaRenewalCarriesOnlyTheOwnRow) {
  const auto request = Request();
  const auto bytes = EncodeManagerLivenessRenewal(request, kOwnRow);
  const auto *frame = VerifiedHostLivenessFrame(bytes);
  ASSERT_NE(frame, nullptr);
  const auto *body = frame->message_as_request()->body_as_manager_liveness_renewal();
  ASSERT_NE(body, nullptr);
  EXPECT_EQ(body->required_set()->required_rows(), kOwnRow);
  const auto decoded = ReadManagerLivenessRenewal(*body);
  ASSERT_EQ(decoded.required_set.required_receivers.size(), 1U);
  EXPECT_EQ(decoded.required_set.required_receivers.front(),
            request.required_set.required_receivers.front());
  EXPECT_EQ(decoded.required_set.required_runtime_set_digest,
            request.required_set.required_runtime_set_digest);
  EXPECT_EQ(decoded.active_publication, request.active_publication);
  EXPECT_EQ(decoded.heartbeat, request.heartbeat);
  EXPECT_EQ(decoded.reconciliation, request.reconciliation);
  // The snapshot says it carries the whole set.
  const auto full = EncodeManagerLivenessRenewal(request, kFullSet);
  EXPECT_EQ(VerifiedHostLivenessFrame(full)
                ->message_as_request()
                ->body_as_manager_liveness_renewal()
                ->required_set()
                ->required_rows(),
            kFullSet);
  EXPECT_LT(bytes.size(), full.size());
}

// OD-470 (j): each channel's first frame is a Hello with the schema version.
TEST(HostChannelHello, CarriesRoleStartAndSchemaVersion) {
  const auto bytes = EncodeHostLivenessHello(manyforge::link::Role::manager, "0123456789abcdef");
  const auto *frame = VerifiedHostLivenessFrame(bytes);
  ASSERT_NE(frame, nullptr);
  const auto *hello = frame->message_as_hello();
  ASSERT_NE(hello, nullptr);
  const auto version = manyforge::link::catalog::kHostLivenessFrameSchemaVersion;
  EXPECT_TRUE(HelloMatches(*hello, manyforge::link::Role::manager, "0123456789abcdef", version));
  EXPECT_FALSE(HelloMatches(*hello, manyforge::link::Role::execution_host, "0123456789abcdef", version));
  EXPECT_FALSE(HelloMatches(*hello, manyforge::link::Role::manager, "fedcba9876543210", version));
  EXPECT_FALSE(HelloMatches(*hello, manyforge::link::Role::manager, "0123456789abcdef", version + 1U));
  const auto management =
      EncodeHostManagementHello(manyforge::link::Role::manager, "0123456789abcdef");
  ASSERT_NE(VerifiedHostManagementFrame(management), nullptr);
  EXPECT_EQ(VerifiedHostLivenessFrame(management), nullptr);
}

} // namespace
TEST(NativeShutdownRpc, ExactEpochClosedGrammarAndActualMilestonesRoundTrip) {
  NativeShutdownProgress actual{"host.epoch",
                                NativeShutdownPhase::kGroupRetirement,
                                0U,
                                4U,
                                2U,
                                4U,
                                1U,
                                2U,
                                1U,
                                1U,
                                42};
  const auto progress_of = [](const std::string &bytes) {
    const auto *reply = HostManagementReplyOf(bytes);
    const auto *body = reply == nullptr ? nullptr : reply->body_as_shutdown_progress();
    if (body == nullptr) throw std::logic_error("not a shutdown progress reply");
    return ReadShutdownProgress(*body);
  };
  const auto query = EncodeShutdownProgressQuery(actual.runtime_epoch);
  const auto *frame = VerifiedHostManagementFrame(query);
  ASSERT_NE(frame, nullptr);
  ASSERT_NE(frame->message_as_request(), nullptr);
  const auto *asked = frame->message_as_request()->body_as_shutdown_progress();
  ASSERT_NE(asked, nullptr);
  EXPECT_EQ(asked->runtime_epoch()->str(), actual.runtime_epoch);
  EXPECT_THROW(static_cast<void>(EncodeShutdownProgressQuery(std::string(1025U, 'e'))),
               std::invalid_argument);
  EXPECT_EQ(progress_of(EncodeShutdownProgressReply(actual)), actual);
  // A shutdown request is not a shutdown progress reply.
  EXPECT_EQ(HostManagementReplyOf(EncodeHostShutdownRequest()), nullptr);
  // OD-187 (3): the planned Halt is a phase of its own.
  NativeShutdownProgress halt{"host.epoch", NativeShutdownPhase::kPlannedHalt};
  EXPECT_EQ(progress_of(EncodeShutdownProgressReply(halt)), halt);
  EXPECT_EQ(NativeShutdownPhaseName(NativeShutdownPhase::kPlannedHalt),
            "planned-halt");
  actual.drained_groups = 3U;
  EXPECT_THROW(static_cast<void>(EncodeShutdownProgressReply(actual)),
               std::invalid_argument);
}

TEST(NativeShutdownRpc,
     PollingIsNotProgressAndAbsentOwnersHaveNoDestructorMilestone) {
  NativeShutdownProjection projection("host.epoch");
  projection.Enter(NativeShutdownPhase::kExecutionDrain);
  const auto waiting = projection.Read();
  EXPECT_EQ(projection.Read(), waiting);
  std::unique_ptr<int> absent;
  {
    NativeShutdownOwnerPhase guard{
        projection, NativeShutdownPhase::kKernelDestruction, absent};
  }
  EXPECT_EQ(projection.Read(), waiting);
  projection.WorkerJoined();
  EXPECT_EQ(projection.Read().completed_workers, 1U);
  NativeShutdownPhase seen_by_destructor = NativeShutdownPhase::kRunning;
  struct ActualOwner {
    NativeShutdownProjection &projection;
    NativeShutdownPhase &seen;
    ~ActualOwner() { seen = projection.Read().phase; }
  };
  {
    ActualOwner actual{projection, seen_by_destructor};
    NativeShutdownOwnerPhase guard{
        projection, NativeShutdownPhase::kKernelDestruction, actual};
  }
  EXPECT_EQ(seen_by_destructor, NativeShutdownPhase::kKernelDestruction);
}

} // namespace manyforge::component_manager::detail
