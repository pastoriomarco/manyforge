#include "manager_liveness_rpc_internal.hpp"

#include <manyforge_core/types/request_key.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_core/types/link_error_encode.hpp>
#include <manyforge_link_schema/host_management_encode.generated.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_content_identity/content_identity.hpp>

#include <algorithm>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace manyforge::component_manager::detail {

ManagerLivenessRpcRejection::ManagerLivenessRpcRejection(
    const link::HostLivenessRejectionReason reason)
    : core::ProblemError("rejection", core::ProblemKind::not_allowed),
      reason_(reason) {}

namespace {

using namespace manyforge::core;
namespace link = manyforge::link;
namespace catalog = manyforge::link::catalog;

// A frame that breaks its wire shape, or a value that breaks its rules: the
// typed problem of the field at `path` (OD-516 (3.1)).
[[noreturn]] void Fail(const std::string_view path,
                       const core::ProblemKind kind) {
  throw core::ProblemError(std::string(path), kind);
}

// --- encoders: one per producing thread and side (OD-470 (ax)) -------------

enum class Side { kRequest, kAnswer };

template <Side side>
link::Encoder &ManagementEncoder() {
  thread_local link::Encoder encoder(
      side == Side::kRequest ? catalog::kHostManagementFrameRequestBytes
                             : catalog::kHostManagementFrameAnswerBytes,
      side == Side::kRequest ? catalog::kHostManagementFrameRequestOffsets
                             : catalog::kHostManagementFrameAnswerOffsets,
      catalog::kHostManagementFrameReservedUpFront);
  encoder.Begin();
  return encoder;
}

template <Side side>
link::Encoder &LivenessEncoder() {
  thread_local link::Encoder encoder(
      side == Side::kRequest ? catalog::kHostLivenessFrameRequestBytes
                             : catalog::kHostLivenessFrameAnswerBytes,
      side == Side::kRequest ? catalog::kHostLivenessFrameRequestOffsets
                             : catalog::kHostLivenessFrameAnswerOffsets,
      catalog::kHostLivenessFrameReservedUpFront);
  encoder.Begin();
  return encoder;
}

[[nodiscard]] std::string Bytes(link::Encoder &encoder,
                                const std::span<const std::uint8_t> bytes) {
  // An empty frame is the encoder's byte bound; any other failure is the
  // frame's own shape.
  if (bytes.empty()) Fail("frame", core::ProblemKind::too_large);
  if (encoder.failed()) Fail("frame", core::ProblemKind::invalid_value);
  return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
}

template <Side side>
[[nodiscard]] std::string
ManagementFrame(const link::UnionIn<link::HostManagementMessage> message) {
  auto &e = ManagementEncoder<side>();
  link::HostManagementFrameIn frame;
  frame.message = message;
  const auto root = link::Encode(e, frame);
  return Bytes(e, e.Finish(root, link::HostManagementFrameIdentifier()));
}

/// `prepare` writes the frame's child tables that are not views (the typed
/// error, packed into the same encoder first: FlatBuffers forbids nesting).
template <Side side, class Prepare>
[[nodiscard]] std::string
LivenessFramePrepared(const link::UnionIn<link::HostLivenessMessage> message,
                      Prepare &&prepare) {
  auto &e = LivenessEncoder<side>();
  prepare(e);
  link::HostLivenessFrameIn frame;
  frame.message = message;
  const auto root = link::Encode(e, frame);
  return Bytes(e, e.Finish(root, link::HostLivenessFrameIdentifier()));
}

template <Side side>
[[nodiscard]] std::string
LivenessFrame(const link::UnionIn<link::HostLivenessMessage> message) {
  return LivenessFramePrepared<side>(message, [](link::Encoder &) {});
}

[[nodiscard]] std::string
ManagementRequest(const link::HostManagementRequest kind, const void *value) {
  link::HostManagementRequestFrameIn request;
  request.body = {kind, value};
  return ManagementFrame<Side::kRequest>(
      {link::HostManagementMessage::request, &request});
}

template <Side side, class Prepare>
[[nodiscard]] std::string LivenessRequestPrepared(
    const link::HostLivenessRequest kind, const void *value, Prepare &&prepare) {
  link::HostLivenessRequestFrameIn request;
  request.body = {kind, value};
  return LivenessFramePrepared<side>({link::HostLivenessMessage::request, &request},
                                     std::forward<Prepare>(prepare));
}

[[nodiscard]] std::string
LivenessRequest(const link::HostLivenessRequest kind, const void *value) {
  return LivenessRequestPrepared<Side::kRequest>(kind, value,
                                                 [](link::Encoder &) {});
}

[[nodiscard]] std::string
LivenessReply(const link::HostLivenessResult kind, const void *value) {
  link::HostLivenessReplyFrameIn reply;
  reply.body = {kind, value};
  return LivenessFrame<Side::kAnswer>({link::HostLivenessMessage::reply, &reply});
}

// --- the liveness DTOs ------------------------------------------------------

void RequireCoherent(const ManagerLivenessTransportRequestDTO& request) {
  const auto& set = request.required_set;
  const auto& beat = request.heartbeat;
  const auto& policy = request.policy;
  const auto target_count =
      std::count_if(set.required_receivers.begin(),
                    set.required_receivers.end(), [&](const auto& row) {
                      return row.runtime_unit_id ==
                             request.receiver_runtime_unit_id;
                    });
  const bool target_policy_matches =
      std::any_of(set.required_receivers.begin(),
                  set.required_receivers.end(), [&](const auto& row) {
                    return row.runtime_unit_id ==
                               request.receiver_runtime_unit_id &&
                           row.runtime_policy_id ==
                               policy.runtime_policy_id &&
                           row.runtime_policy_revision ==
                               policy.runtime_policy_revision;
                  });
  const bool heartbeat_matches =
      beat.cell_id == set.cell_id &&
      beat.manager_runtime_unit_id == set.manager_runtime_unit_id &&
      beat.runtime_policy_id == policy.runtime_policy_id &&
      beat.runtime_policy_revision == policy.runtime_policy_revision;
  bool reconciliation_matches = true;
  if (request.reconciliation.has_value()) {
    const auto& ack = *request.reconciliation;
    reconciliation_matches =
        ack.cell_id == set.cell_id &&
        ack.manager_runtime_unit_id == set.manager_runtime_unit_id &&
        ack.active_bundle_id == set.active_bundle_id &&
        ack.required_runtime_set_digest == set.required_runtime_set_digest &&
        manyforge::content_identity::is_sha256_digest(
            ack.reconciliation_evidence_digest.value());
  }
  if (target_count != 1U || !target_policy_matches || !heartbeat_matches ||
      !reconciliation_matches) {
    Fail("request", core::ProblemKind::mismatch);
  }
}

void RequireValid(const ManagerLivenessTransportRequestDTO &request,
                  const core::ProblemKind kind) {
  if (!ValidateManagerLivenessRequiredSet(request.required_set).ok() ||
      !ValidateManagerLivenessPolicy(request.policy).ok() ||
      !ValidateManagerHeartbeat(request.heartbeat).ok() ||
      request.receiver_runtime_unit_id.empty() ||
      !request.active_publication.valid() ||
      !manyforge::content_identity::is_sha256_digest(
          request.active_publication.durable_public_pointer_content_digest.value())) {
    Fail("request", kind);
  }
  RequireCoherent(request);
}

/// The input view of an observation; its members point into `value`.
struct ObservationInput final {
  explicit ObservationInput(const ManagerLivenessObservationDTO &value) {
    const auto &s = value.status;
    status.cell_id = s.cell_id.value();
    status.receiver_runtime_unit_id = s.receiver_runtime_unit_id.value();
    status.receiver_runtime_epoch = s.receiver_runtime_epoch.value();
    status.manager_runtime_unit_id = s.manager_runtime_unit_id.value();
    status.runtime_policy_id = s.runtime_policy_id.value();
    status.runtime_policy_revision = s.runtime_policy_revision.value();
    status.last_accepted_heartbeat_sequence = s.last_accepted_heartbeat_sequence;
    status.receiver_status_sequence = s.receiver_status_sequence;
    status.state = s.state == ManagerLivenessStateDTO::kCurrent
                       ? link::HostLivenessState::current
                       : link::HostLivenessState::unreconciled;
    status.command_fenced = s.command_fenced;
    if (s.fault_or_effect_reference.has_value())
      status.fault_or_effect_reference = s.fault_or_effect_reference->value();
    in.status = &status;
    in.active_bundle_id = value.active_bundle_id.value();
    in.required_runtime_set_digest = value.required_runtime_set_digest.value();
  }
  ObservationInput(const ObservationInput &) = delete;
  ObservationInput &operator=(const ObservationInput &) = delete;

  link::HostLivenessStatusIn status;
  link::HostLivenessObservationIn in;
};

// --- the readiness snapshot ---------------------------------------------------

static_assert(static_cast<int>(ProgramCycleStateDTO::kIdleAfterReset) ==
              static_cast<int>(link::ProgramCycleState::idle_after_reset));
static_assert(static_cast<int>(ProgramCycleStateDTO::kRecoveryRequired) ==
              static_cast<int>(link::ProgramCycleState::recovery_required));

/// The input view of a Program cycle status; its members point into `value`
/// and into this object.
struct CycleInput final {
  explicit CycleInput(const ProgramCycleStatusDTO &value) {
    in.cycle_generation = value.cycle_generation;
    in.state = static_cast<link::ProgramCycleState>(value.state);
    if (value.program_run_id) in.program_run_id = value.program_run_id->value();
    if (value.cycle_claim_generation)
      in.cycle_claim_generation = value.cycle_claim_generation->value();
    if (value.terminal_or_settlement_reference)
      in.terminal_or_settlement_reference =
          value.terminal_or_settlement_reference->value();
    if (value.accepted_reset) {
      const auto &reset_value = *value.accepted_reset;
      request_key = RequestKeyText(reset_value.request_key);
      reset.request_key = request_key;
      reset.request_payload_digest = reset_value.request_payload_digest.value();
      reset.reload_initial_scene = reset_value.reload_initial_scene;
      reset.reset_robot_position = reset_value.reset_robot_position;
      if (reset_value.reset_claim_generation)
        reset.reset_claim_generation = reset_value.reset_claim_generation->value();
      in.accepted_reset = &reset;
    }
  }
  CycleInput(const CycleInput &) = delete;
  CycleInput &operator=(const CycleInput &) = delete;

  std::string request_key;
  link::AcceptedProgramResetIn reset;
  link::ProgramCycleStatusIn in;
};

[[nodiscard]] ProgramCycleStatusDTO ReadCycle(const link::ProgramCycleStatus &x) {
  if (x.state() > link::ProgramCycleState::recovery_required)
    Fail("program_cycle_status.state", core::ProblemKind::unsupported);
  ProgramCycleStatusDTO value;
  value.cycle_generation = x.cycle_generation();
  value.state = static_cast<ProgramCycleStateDTO>(x.state());
  if (x.program_run_id().has_value())
    value.program_run_id = ProgramRunNumber(x.program_run_id().value());
  if (x.cycle_claim_generation().has_value())
    value.cycle_claim_generation =
        CellAdmissionClaimGeneration(x.cycle_claim_generation().value());
  if (x.terminal_or_settlement_reference() != nullptr)
    value.terminal_or_settlement_reference =
        ContentDigest(x.terminal_or_settlement_reference()->str());
  if (const auto *reset = x.accepted_reset()) {
    const auto key = ParseRequestKey(
        {reset->request_key()->c_str(), reset->request_key()->size()});
    if (!key)
      Fail("program_cycle_status.accepted_reset.request_key",
           core::ProblemKind::not_canonical);
    AcceptedProgramResetDTO accepted{
        *key, ContentDigest(reset->request_payload_digest()->str()),
        reset->reload_initial_scene(), reset->reset_robot_position(),
        std::nullopt};
    if (reset->reset_claim_generation().has_value())
      accepted.reset_claim_generation =
          CellAdmissionClaimGeneration(reset->reset_claim_generation().value());
    value.accepted_reset = std::move(accepted);
  }
  return value;
}

[[nodiscard]] std::optional<link::ProgramRunnerLossPredicate>
PredicateOf(const std::string_view name) {
  for (const auto value : link::EnumValuesProgramRunnerLossPredicate())
    if (name == link::EnumNameProgramRunnerLossPredicate(value)) return value;
  return std::nullopt;
}

[[nodiscard]] std::uint32_t Count(const std::uint64_t value) {
  if (value > std::numeric_limits<std::uint32_t>::max())
    Fail("readiness", core::ProblemKind::out_of_range);
  return static_cast<std::uint32_t>(value);
}

/// `error` written lean into `e`'s builder as its input view
/// (core::LinkErrorOffset, OD-547 (2)): a frame writes its child tables
/// first (FlatBuffers forbids nesting).
[[nodiscard]] link::LinkErrorIn PackLinkError(link::Encoder &e,
                                              const ErrorDTO &error) {
  link::LinkErrorIn in;
  in.built = core::LinkErrorOffset(e, error);
  return in;
}

}  // namespace

// --- frames -----------------------------------------------------------------

const link::HostManagementFrame *
VerifiedHostManagementFrame(const std::string_view bytes) noexcept {
  flatbuffers::Verifier::Options options;
  options.max_depth = catalog::kHostManagementFrameVerifierMaxDepth;
  options.max_tables = catalog::kHostManagementFrameVerifierMaxTables;
  flatbuffers::Verifier verifier(
      reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size(), options);
  if (!link::VerifyHostManagementFrameBuffer(verifier)) return nullptr;
  return link::GetHostManagementFrame(bytes.data());
}

const link::HostLivenessFrame *
VerifiedHostLivenessFrame(const std::string_view bytes) noexcept {
  flatbuffers::Verifier::Options options;
  options.max_depth = catalog::kHostLivenessFrameVerifierMaxDepth;
  options.max_tables = catalog::kHostLivenessFrameVerifierMaxTables;
  flatbuffers::Verifier verifier(
      reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size(), options);
  if (!link::VerifyHostLivenessFrameBuffer(verifier)) return nullptr;
  return link::GetHostLivenessFrame(bytes.data());
}

std::string EncodeHostManagementHello(const link::Role role,
                                      const std::string_view application_start_id) {
  link::HelloIn hello;
  hello.role = role;
  hello.application_start_id = application_start_id;
  hello.schema_version = catalog::kHostManagementFrameSchemaVersion;
  return role == link::Role::manager
             ? ManagementFrame<Side::kRequest>({link::HostManagementMessage::hello, &hello})
             : ManagementFrame<Side::kAnswer>({link::HostManagementMessage::hello, &hello});
}

std::string EncodeHostLivenessHello(const link::Role role,
                                    const std::string_view application_start_id) {
  link::HelloIn hello;
  hello.role = role;
  hello.application_start_id = application_start_id;
  hello.schema_version = catalog::kHostLivenessFrameSchemaVersion;
  return role == link::Role::manager
             ? LivenessFrame<Side::kRequest>({link::HostLivenessMessage::hello, &hello})
             : LivenessFrame<Side::kAnswer>({link::HostLivenessMessage::hello, &hello});
}

bool HelloMatches(const link::Hello &hello, const link::Role role,
                  const std::string_view application_start_id,
                  const std::uint32_t schema_version) noexcept {
  return hello.role() == role &&
         std::string_view(hello.application_start_id()->c_str(),
                          hello.application_start_id()->size()) ==
             application_start_id &&
         hello.schema_version() == schema_version;
}

// --- fd 3 -------------------------------------------------------------------

std::string EncodeHostStatusQuery() {
  const link::HostStatusQueryIn query{};
  return ManagementRequest(link::HostManagementRequest::status, &query);
}

std::string EncodeHostShutdownRequest() {
  const link::HostShutdownRequestIn request{};
  return ManagementRequest(link::HostManagementRequest::shutdown, &request);
}

const link::HostManagementReplyFrame *
HostManagementReplyOf(const std::string_view bytes) noexcept {
  const auto *frame = VerifiedHostManagementFrame(bytes);
  return frame == nullptr ? nullptr : frame->message_as_reply();
}

std::string EncodeShutdownProgressQuery(const std::string_view runtime_epoch) {
  if (runtime_epoch.empty() || runtime_epoch.size() > 1024U)
    Fail("runtime_epoch", core::ProblemKind::invalid_value);
  link::HostShutdownProgressQueryIn query;
  query.runtime_epoch = runtime_epoch;
  return ManagementRequest(link::HostManagementRequest::shutdown_progress, &query);
}

namespace {

void RequireConsistent(const NativeShutdownProgress &p) {
  if (p.runtime_epoch.empty() || p.runtime_epoch.size() > 1024U ||
      p.phase > NativeShutdownPhase::kPlannedHalt || p.completed_workers > 3U ||
      p.pending_groups > p.total_groups ||
      p.signalled_groups > p.total_groups ||
      p.escalated_groups > p.total_groups || p.reaped_groups > p.total_groups ||
      p.drained_groups > p.reaped_groups || p.unknown_groups > p.total_groups ||
      p.pending_pid < -1 || p.pending_pid == 0 ||
      (p.pending_groups == 0U && p.pending_pid != -1))
    Fail("shutdown_progress", core::ProblemKind::invalid_value);
}

static_assert(static_cast<unsigned>(NativeShutdownPhase::kPlannedHalt) ==
              static_cast<unsigned>(link::HostShutdownPhase::planned_halt));

}  // namespace

std::string EncodeShutdownProgressReply(const NativeShutdownProgress &p) {
  RequireConsistent(p);
  link::HostShutdownProgressIn progress;
  progress.runtime_epoch = p.runtime_epoch;
  progress.phase = static_cast<link::HostShutdownPhase>(p.phase);
  progress.completed_workers = p.completed_workers;
  progress.total_groups = p.total_groups;
  progress.pending_groups = p.pending_groups;
  progress.signalled_groups = p.signalled_groups;
  progress.escalated_groups = p.escalated_groups;
  progress.reaped_groups = p.reaped_groups;
  progress.drained_groups = p.drained_groups;
  progress.unknown_groups = p.unknown_groups;
  // `-1` (no pending process) is the absent value (host_management.fbs).
  if (p.pending_pid != -1) progress.pending_pid = p.pending_pid;
  link::HostManagementReplyFrameIn reply;
  reply.body = {link::HostManagementResult::shutdown_progress, &progress};
  return ManagementFrame<Side::kAnswer>({link::HostManagementMessage::reply, &reply});
}

NativeShutdownProgress ReadShutdownProgress(const link::HostShutdownProgress &x) {
  if (x.phase() > link::HostShutdownPhase::planned_halt)
    Fail("shutdown_progress.phase", core::ProblemKind::unsupported);
  const auto pid = x.pending_pid();
  NativeShutdownProgress p{x.runtime_epoch()->str(),
                           static_cast<NativeShutdownPhase>(x.phase()),
                           x.completed_workers(),
                           x.total_groups(),
                           x.pending_groups(),
                           x.signalled_groups(),
                           x.escalated_groups(),
                           x.reaped_groups(),
                           x.drained_groups(),
                           x.unknown_groups(),
                           pid.has_value() ? pid.value() : -1};
  RequireConsistent(p);
  return p;
}

std::string_view NativeShutdownPhaseName(const NativeShutdownPhase phase) {
  switch (phase) {
  case NativeShutdownPhase::kRunning:
    return "running";
  case NativeShutdownPhase::kGroupRetirement:
    return "group-retirement";
  case NativeShutdownPhase::kExecutionDrain:
    return "execution-drain";
  case NativeShutdownPhase::kProjectionDrain:
    return "projection-drain";
  case NativeShutdownPhase::kKernelDestruction:
    return "kernel-destruction";
  case NativeShutdownPhase::kPreparedCompositionDestruction:
    return "prepared-composition-destruction";
  case NativeShutdownPhase::kRetiredCompositionDestruction:
    return "retired-composition-destruction";
  case NativeShutdownPhase::kActiveCompositionDestruction:
    return "active-composition-destruction";
  case NativeShutdownPhase::kFailedCompositionDestruction:
    return "failed-composition-destruction";
  case NativeShutdownPhase::kProjectionDestruction:
    return "projection-destruction";
  case NativeShutdownPhase::kLivenessReceiverDestruction:
    return "liveness-receiver-destruction";
  case NativeShutdownPhase::kSchedulerOwnerRelease:
    return "scheduler-owner-release";
  case NativeShutdownPhase::kFenceOwnerDestruction:
    return "fence-owner-destruction";
  case NativeShutdownPhase::kServicingLaneDrain:
    return "servicing-lane-drain";
  case NativeShutdownPhase::kPlannedHalt:
    return "planned-halt";
  }
  Fail("shutdown_progress.phase", core::ProblemKind::unsupported);
}

// --- fd 4: the renewal ------------------------------------------------------

std::string EncodeManagerLivenessRenewal(const ManagerLivenessTransportRequestDTO& request,
                                        const link::HostLivenessRequiredRows rows) {
  RequireValid(request, core::ProblemKind::invalid_value);
  const auto& set = request.required_set;
  const auto& policy = request.policy;
  const auto& publication = request.active_publication;
  const auto& projection = publication.request.candidate_projection_revision;

  link::NamedApplyTransactionIn apply;
  link::BootstrapTransactionIn bootstrap;
  link::ActivePublicationIn active;
  if (const auto* named = std::get_if<NamedApplyPublicationTransactionDTO>(
          &publication.request.transaction_ref)) {
    apply.apply_id = named->apply_id.value();
    apply.apply_generation = named->apply_generation.value();
    active.transaction = {link::PublicationTransaction::named_apply, &apply};
  } else {
    const auto& value =
        std::get<BootstrapPublicationTransactionDTO>(publication.request.transaction_ref);
    bootstrap.bootstrap_id = value.bootstrap_id.value();
    bootstrap.bootstrap_generation = value.bootstrap_generation.value();
    active.transaction = {link::PublicationTransaction::bootstrap, &bootstrap};
  }
  // The candidate bundle and graph are the projection's own.
  link::SceneRevisionIn scene;
  scene.scene_id = projection.scene_revision.scene_id.value();
  scene.revision_id = projection.scene_revision.revision_id;
  scene.content_hash = projection.scene_revision.content_hash.value();
  link::ProjectionRevisionIn revision;
  revision.retained_bundle_id = projection.retained_bundle_id.value();
  revision.graph_revision = projection.graph_revision.value();
  revision.scene_revision = &scene;
  active.projection_revision = &revision;
  active.publication_generation = publication.publication_generation.value();
  active.durable_public_pointer_content_digest =
      publication.durable_public_pointer_content_digest.value();
  link::HostActivePublicationReceiptIn receipt;
  receipt.publication = &active;
  if (publication.request.expected_previous_publication_generation)
    receipt.expected_previous_publication_generation =
        publication.request.expected_previous_publication_generation->value();
  receipt.private_materialization_content_digest =
      publication.request.private_materialization_content_digest.value();

  // OD-499 (46): every row (a snapshot), or only the receiver's own row (a
  // delta, the whole set named by its digest).
  const bool own_row = rows == link::HostLivenessRequiredRows::own_row;
  std::vector<link::HostLivenessReceiverIn> receivers;
  receivers.reserve(own_row ? 1U : set.required_receivers.size());
  for (const auto& row : set.required_receivers) {
    if (own_row && row.runtime_unit_id != request.receiver_runtime_unit_id) continue;
    link::HostLivenessReceiverIn receiver;
    receiver.runtime_unit_id = row.runtime_unit_id.value();
    receiver.runtime_epoch = row.runtime_epoch.value();
    receiver.runtime_policy_id = row.runtime_policy_id.value();
    receiver.runtime_policy_revision = row.runtime_policy_revision.value();
    receivers.push_back(receiver);
  }
  link::HostLivenessRequiredSetIn required;
  required.cell_id = set.cell_id.value();
  required.active_bundle_id = set.active_bundle_id.value();
  required.required_runtime_set_digest = set.required_runtime_set_digest.value();
  required.manager_runtime_unit_id = set.manager_runtime_unit_id.value();
  required.required_receivers = {receivers.data(), receivers.size()};
  required.required_rows = rows;
  link::HostLivenessPolicyIn policy_in;
  policy_in.runtime_policy_id = policy.runtime_policy_id.value();
  policy_in.runtime_policy_revision = policy.runtime_policy_revision.value();
  policy_in.heartbeat_period_ns = policy.heartbeat_period_ns;

  link::HostLivenessRenewalRequestIn renewal;
  renewal.receiver_runtime_unit_id = request.receiver_runtime_unit_id.value();
  renewal.active_publication = &receipt;
  renewal.required_set = &required;
  renewal.policy = &policy_in;
  renewal.heartbeat_sequence = request.heartbeat.heartbeat_sequence;
  if (request.reconciliation.has_value())
    renewal.reconciliation_evidence_digest =
        request.reconciliation->reconciliation_evidence_digest.value();
  return LivenessRequest(link::HostLivenessRequest::manager_liveness_renewal, &renewal);
}

ManagerLivenessTransportRequestDTO ReadManagerLivenessRenewal(
    const link::HostLivenessRenewalRequest& x) {
  const auto& receipt = *x.active_publication();
  const auto& active = *receipt.publication();
  const auto& revision = *active.projection_revision();
  const ProjectionRevisionDTO projection{
      RetainedBundleId(revision.retained_bundle_id()->str()),
      GraphRevision(revision.graph_revision()->str()),
      {SceneId(revision.scene_revision()->scene_id()->str()),
       revision.scene_revision()->revision_id(),
       ContentDigest(revision.scene_revision()->content_hash()->str())}};
  auto transaction = [&]() -> ActiveBundlePublicationTransactionRefDTO {
    if (const auto* apply = active.transaction_as_named_apply()) {
      return NamedApplyPublicationTransactionDTO{
          ApplyId(apply->apply_id()), ApplyGeneration(apply->apply_generation())};
    }
    if (const auto* bootstrap = active.transaction_as_bootstrap()) {
      return BootstrapPublicationTransactionDTO{
          BootstrapId(bootstrap->bootstrap_id()->str()),
          BootstrapGeneration(bootstrap->bootstrap_generation())};
    }
    Fail("active_publication.transaction", core::ProblemKind::unsupported);
  }();
  const auto previous = receipt.expected_previous_publication_generation();
  ActiveBundlePublicationReceiptDTO publication{
      {std::move(transaction), projection, projection.retained_bundle_id,
       projection.graph_revision,
       previous.has_value()
           ? std::optional(ActiveBundlePublicationGeneration(previous.value()))
           : std::nullopt,
       ContentDigest(receipt.private_materialization_content_digest()->str())},
      ActiveBundlePublicationGeneration(active.publication_generation()),
      ContentDigest(active.durable_public_pointer_content_digest()->str())};

  const auto& required = *x.required_set();
  std::vector<RequiredManagerLivenessReceiverDTO> receivers;
  receivers.reserve(required.required_receivers()->size());
  for (const auto* row : *required.required_receivers()) {
    receivers.push_back(
        {RuntimeUnitId(row->runtime_unit_id()->str()),
         RuntimeEpoch(row->runtime_epoch()->str()),
         RuntimePolicyId(row->runtime_policy_id()->str()),
         RuntimePolicyRevision(row->runtime_policy_revision()->str())});
  }
  ManagerLivenessRequiredSetDTO set{
      CellId(required.cell_id()->str()),
      RetainedBundleId(required.active_bundle_id()->str()),
      ContentDigest(required.required_runtime_set_digest()->str()),
      RuntimeUnitId(required.manager_runtime_unit_id()->str()),
      std::move(receivers)};
  const auto& policy_view = *x.policy();
  ManagerLivenessPolicyDTO policy{
      RuntimePolicyId(policy_view.runtime_policy_id()->str()),
      RuntimePolicyRevision(policy_view.runtime_policy_revision()->str()),
      policy_view.heartbeat_period_ns()};
  // The heartbeat and the reconciliation acknowledgement are rebuilt from
  // the required set and the policy (host_liveness.fbs).
  ManagerHeartbeatDTO heartbeat{set.cell_id, set.manager_runtime_unit_id,
                                x.heartbeat_sequence(), policy.runtime_policy_id,
                                policy.runtime_policy_revision};
  ManagerLivenessTransportRequestDTO result{
      RuntimeUnitId(x.receiver_runtime_unit_id()->str()), std::move(publication),
      set, policy, heartbeat, std::nullopt};
  if (x.reconciliation_evidence_digest() != nullptr) {
    result.reconciliation = ManagerLivenessReconciliationAck{
        set.cell_id, set.manager_runtime_unit_id, set.active_bundle_id,
        set.required_runtime_set_digest,
        ContentDigest(x.reconciliation_evidence_digest()->str())};
  }
  RequireValid(result, core::ProblemKind::invalid_value);
  return result;
}

std::string EncodeManagerLivenessRenewalReply(
    const ManagerLivenessObservationDTO& value) {
  if (!ValidateManagerLivenessObservation(value).ok()) {
    Fail("response", core::ProblemKind::invalid_value);
  }
  const ObservationInput observation(value);
  return LivenessReply(link::HostLivenessResult::manager_liveness_renewal,
                       &observation.in);
}

std::string EncodeManagerLivenessRejection(
    const link::HostLivenessRejectionReason reason) {
  link::HostLivenessRejectionIn rejection;
  rejection.reason = reason;
  return LivenessFrame<Side::kAnswer>(
      {link::HostLivenessMessage::rejected, &rejection});
}

ManagerLivenessObservationDTO ReadManagerLivenessObservation(
    const link::HostLivenessObservation& x) {
  const auto& s = *x.status();
  if (s.state() > link::HostLivenessState::unreconciled)
    Fail("response.state", core::ProblemKind::unsupported);
  ManagerLivenessStatusDTO status{
      CellId(s.cell_id()->str()),
      RuntimeUnitId(s.receiver_runtime_unit_id()->str()),
      RuntimeEpoch(s.receiver_runtime_epoch()->str()),
      RuntimeUnitId(s.manager_runtime_unit_id()->str()),
      RuntimePolicyId(s.runtime_policy_id()->str()),
      RuntimePolicyRevision(s.runtime_policy_revision()->str()),
      s.last_accepted_heartbeat_sequence(),
      s.receiver_status_sequence(),
      s.state() == link::HostLivenessState::current
          ? ManagerLivenessStateDTO::kCurrent
          : ManagerLivenessStateDTO::kUnreconciled,
      s.command_fenced(),
      s.fault_or_effect_reference() == nullptr
          ? std::nullopt
          : std::optional<ContentDigest>(
                ContentDigest(s.fault_or_effect_reference()->str()))};
  ManagerLivenessObservationDTO result{
      status, RetainedBundleId(x.active_bundle_id()->str()),
      ContentDigest(x.required_runtime_set_digest()->str())};
  if (!ValidateManagerLivenessObservation(result).ok()) {
    Fail("response", core::ProblemKind::invalid_value);
  }
  return result;
}

ManagerLivenessObservationDTO DecodeManagerLivenessRenewalReply(
    const std::string_view bytes) {
  const auto* frame = VerifiedHostLivenessFrame(bytes);
  if (frame == nullptr) Fail("response", core::ProblemKind::mismatch);
  if (const auto* rejected = frame->message_as_rejected()) {
    if (rejected->reason() >
        link::HostLivenessRejectionReason::superseded_active_publication)
      Fail("rejection.reason", core::ProblemKind::unsupported);
    throw ManagerLivenessRpcRejection(rejected->reason());
  }
  const auto* reply = frame->message_as_reply();
  const auto* observation =
      reply == nullptr ? nullptr : reply->body_as_manager_liveness_renewal();
  if (observation == nullptr) Fail("response", core::ProblemKind::mismatch);
  return ReadManagerLivenessObservation(*observation);
}

// --- fd 4: the cell-admission commands --------------------------------------

std::string EncodeCellAdmissionReadinessUpdate(
    const CellAdmissionReadinessSnapshotDTO& x) {
  std::optional<CycleInput> cycle;
  link::CellAdmissionReadinessSnapshotIn in;
  in.program_cycle_status_current = x.program_cycle_status_current;
  if (x.program_cycle_status) {
    cycle.emplace(*x.program_cycle_status);
    in.program_cycle_status = &cycle->in;
  }
  std::optional<CycleInput> established;
  link::ProgramRunnerContactLossIn loss;
  link::LinkErrorIn loss_error;
  const ProgramRunnerContactLossDTO *missing_runner = nullptr;
  if (x.program_runner_loss) {
    const auto& value = *x.program_runner_loss;
    const auto predicate = PredicateOf(value.failure_predicate);
    if (!ValidateProgramRunnerContactLoss(value).ok() || !predicate)
      Fail("request.program_runner_loss", core::ProblemKind::invalid_value);
    established.emplace(value.established_cycle);
    loss.established_cycle = &established->in;
    loss.failure_predicate = *predicate;
    loss.error = &loss_error;
    missing_runner = &value;
    in.program_runner_loss = &loss;
  }
  in.required_component_status_current = x.required_component_status_current;
  in.required_component_total = x.required_component_total;
  in.required_component_current_compatible_ready_converged =
      x.required_component_current_compatible_ready_converged;
  in.deployment_status_current = x.deployment_status_current;
  in.deployment_converged = x.deployment_converged;
  in.blocking_fault_count = x.blocking_fault_count;
  in.unresolved_owner_count = x.unresolved_owner_count;
  in.unsettled_effect_count = x.unsettled_effect_count;
  return LivenessRequestPrepared<Side::kRequest>(
      link::HostLivenessRequest::cell_admission_update_readiness, &in,
      [&loss_error, missing_runner](link::Encoder &e) {
        if (missing_runner != nullptr)
          loss_error = PackLinkError(e, missing_runner->error);
      });
}

CellAdmissionReadinessSnapshotDTO ReadCellAdmissionReadiness(
    const link::CellAdmissionReadinessSnapshot& x) {
  CellAdmissionReadinessSnapshotDTO value;
  value.program_cycle_status_current = x.program_cycle_status_current();
  if (const auto* cycle = x.program_cycle_status())
    value.program_cycle_status = ReadCycle(*cycle);
  value.required_component_status_current = x.required_component_status_current();
  value.required_component_total = Count(x.required_component_total());
  value.required_component_current_compatible_ready_converged =
      Count(x.required_component_current_compatible_ready_converged());
  value.deployment_status_current = x.deployment_status_current();
  value.deployment_converged = x.deployment_converged();
  value.blocking_fault_count = Count(x.blocking_fault_count());
  value.unresolved_owner_count = Count(x.unresolved_owner_count());
  value.unsettled_effect_count = Count(x.unsettled_effect_count());
  if (const auto* loss = x.program_runner_loss()) {
    if (loss->failure_predicate() >
            link::ProgramRunnerLossPredicate::program_runner_fault ||
        loss->error() == nullptr)
      Fail("response.program_runner_loss", core::ProblemKind::invalid_value);
    ProgramRunnerContactLossDTO value_loss{
        ReadCycle(*loss->established_cycle()),
        link::EnumNameProgramRunnerLossPredicate(loss->failure_predicate()),
        ReadExecutionError(*loss->error())};
    if (!ValidateProgramRunnerContactLoss(value_loss).ok())
      Fail("response.program_runner_loss", core::ProblemKind::invalid_value);
    value.program_runner_loss = std::move(value_loss);
  }
  if (value.required_component_current_compatible_ready_converged >
      value.required_component_total) {
    Fail("response", core::ProblemKind::out_of_range);
  }
  if (value.program_cycle_status.has_value() &&
      !ValidateProgramCycleStatus(*value.program_cycle_status).ok()) {
    Fail("response.program_cycle_status", core::ProblemKind::invalid_value);
  }
  return value;
}

std::string EncodeCellAdmissionLivenessPublication(
    const ManagerLivenessObservationDTO& value) {
  if (!ValidateManagerLivenessObservation(value).ok()) {
    Fail("request", core::ProblemKind::invalid_value);
  }
  const ObservationInput observation(value);
  return LivenessRequest(link::HostLivenessRequest::cell_admission_publish_liveness,
                         &observation.in);
}

std::string EncodeLivenessAdmissionReply(
    const link::HostLivenessAdmissionCommand command,
    const LivenessAdmissionReply& reply) {
  if (const auto* error = std::get_if<ErrorDTO>(&reply)) {
    link::HostLivenessAdmissionRefusalIn refusal;
    link::LinkErrorIn refusal_error;
    refusal.command = command;
    refusal.error = &refusal_error;
    return LivenessFramePrepared<Side::kAnswer>(
        {link::HostLivenessMessage::refusal, &refusal},
        [&refusal_error, error](link::Encoder &e) {
          refusal_error = PackLinkError(e, *error);
        });
  }
  if (command == link::HostLivenessAdmissionCommand::cell_admission_update_readiness) {
    const auto* admission = std::get_if<AuthoringAdmissionDTO>(&reply);
    if (admission == nullptr) Fail("response", core::ProblemKind::mismatch);
    link::AuthoringAdmissionIn in;
    in.admission_generation = admission->admission_generation.value();
    in.authoring_allowed = admission->authoring_allowed;
    return LivenessReply(link::HostLivenessResult::cell_admission_update_readiness, &in);
  }
  if (!std::holds_alternative<std::monostate>(reply))
    Fail("response", core::ProblemKind::mismatch);
  const link::HostLivenessPublishedIn published{};
  return LivenessReply(link::HostLivenessResult::cell_admission_publish_liveness,
                       &published);
}

LivenessAdmissionReply DecodeLivenessAdmissionReply(
    const std::string_view bytes, const link::HostLivenessAdmissionCommand command) {
  const auto* frame = VerifiedHostLivenessFrame(bytes);
  if (frame == nullptr) Fail("response", core::ProblemKind::mismatch);
  if (const auto* refusal = frame->message_as_refusal()) {
    if (refusal->command() != command)
      Fail("response.command", core::ProblemKind::mismatch);
    return ReadExecutionError(*refusal->error());
  }
  const auto* reply = frame->message_as_reply();
  if (reply == nullptr) Fail("response", core::ProblemKind::mismatch);
  if (command == link::HostLivenessAdmissionCommand::cell_admission_update_readiness) {
    const auto* admission = reply->body_as_cell_admission_update_readiness();
    if (admission == nullptr)
      Fail("response.command", core::ProblemKind::mismatch);
    return AuthoringAdmissionDTO{admission->authoring_allowed(),
                                 AdmissionGeneration(admission->admission_generation())};
  }
  if (reply->body_as_cell_admission_publish_liveness() == nullptr)
    Fail("response.command", core::ProblemKind::mismatch);
  return std::monostate{};
}

ErrorDTO ReadExecutionError(const link::LinkError& x) {
  // The one typed error whole: the schema's reader of its canonical form.
  namespace sj = link::schema_json;
  static const int link_error = sj::TableIndex("LinkError");
  return core::ErrorFromCanonicalValue(
      sj::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table*>(&x),
                           link_error));
}

}  // namespace manyforge::component_manager::detail
