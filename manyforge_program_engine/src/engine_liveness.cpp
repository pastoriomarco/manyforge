#include "manyforge_program_engine/engine_liveness.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/p3_encode.generated.hpp>

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;
namespace catalog = link::catalog;

constexpr std::uint64_t kMaximumSequence = 9'007'199'254'740'991ULL;

[[noreturn]] void Reject(const std::string &why) { throw std::invalid_argument(why); }

[[nodiscard]] bool Present(const flatbuffers::String *text) noexcept {
  return text != nullptr && text->size() != 0U;
}

[[nodiscard]] std::string_view CodeText(const link::P3RunnerFaultCode code) noexcept {
  return link::EnumNameP3RunnerFaultCode(code);
}

/// The fault's reference: sha256 of the canonical JSON of the typed fault's
/// {code, reason, details} (OD-517 E-2; the Manager acks a fault by this
/// value). `reason` is the reason's enum name, and is left out when the
/// fault names none.
[[nodiscard]] std::string Reference(const link::P3RunnerFaultCode code, const TypedError &fault) {
  CanonicalValue::Object members{{"code", CanonicalValue(std::string(CodeText(code)))},
                                 {"details", CanonicalValue(PresentedDetails(fault))}};
  if (const auto reason = fault.reason(); reason.has_value())
    members.emplace_back("reason", CanonicalValue(std::string(link::EnumNameErrorReason(*reason))));
  return content_identity::sha256_digest(content_identity::canonical_json(CanonicalValue(std::move(members))));
}

/// The fault's `cause`: `error` as its one-level cause (code, reason,
/// producer, external text and reference, OD-547 (3); its own cause dropped,
/// OD-511 (d)), written into `encoder`'s builder, begun before this call as
/// flatbuffers' nesting requires.
void FillCause(link::Encoder &encoder, const TypedError &error, link::ErrorCauseIn &cause,
               link::ExternalTextIn &text, link::ErrorReferenceIn &reference) {
  const link::LinkError &kept = error.error();
  cause.code = kept.code()->string_view();
  if (const auto reason = kept.reason(); reason.has_value())
    cause.reason = *reason;
  cause.producer = kept.producer()->string_view();
  if (const auto *outside = kept.external_text(); outside != nullptr) {
    text.built = link::Copy(encoder, *outside);
    cause.external_text = &text;
  }
  if (const auto *given = kept.reference(); given != nullptr) {
    reference.built = link::Copy(encoder, *given);
    cause.reference = &reference;
  }
}

/// The P3 code of a lost link (S2b D5: typed, nothing to refuse).
[[nodiscard]] link::P3RunnerFaultCode LinkFaultCode(const LinkId link) noexcept {
  switch (link) {
    case LinkId::kExecutionHost:
      return link::P3RunnerFaultCode::execution_owner_connection_lost;
    case LinkId::kManager:
      return link::P3RunnerFaultCode::manager_connection_lost;
    case LinkId::kModelReceiver:
      return link::P3RunnerFaultCode::model_receiver_connection_lost;
  }
  return link::P3RunnerFaultCode::execution_owner_connection_lost;
}

}  // namespace

// ---------------------------------------------------------------------------
// EngineLiveness
// ---------------------------------------------------------------------------

EngineLiveness::EngineLiveness(LivenessIdentity identity, const LoopProgress &progress, LogSink &log,
                               const bool manager_presence)
    : identity_(std::move(identity)),
      progress_(progress),
      log_(log),
      manager_presence_(manager_presence),
      encoder_(catalog::kP3FrameAnswerBytes, catalog::kP3FrameAnswerOffsets, true) {}

std::optional<std::string> EngineLiveness::Handle(const std::string_view packet) {
  try {
    const auto *data = reinterpret_cast<const std::uint8_t *>(packet.data());
    flatbuffers::Verifier::Options options;
    options.max_depth = catalog::kP3FrameVerifierMaxDepth;
    options.max_tables = catalog::kP3FrameVerifierMaxTables;
    flatbuffers::Verifier verifier(data, packet.size(), options);
    if (packet.empty() || packet.size() > catalog::kP3FrameRequestBytes ||
        !link::VerifyP3FrameBuffer(verifier))
      Reject("packet is not a P3 frame");
    const link::P3Frame &request = *link::GetP3Frame(data);
    const auto reply = request.schema_version() != catalog::kP3FrameSchemaVersion
                           ? Mismatch(request.schema_version())
                           : Respond(request);
    if (reply.empty())
      throw std::logic_error("a P3 answer could not be encoded");
    last_rejection_.clear();
    return std::string(reinterpret_cast<const char *>(reply.data()), reply.size());
  } catch (const std::exception &error) {
    // Strict rejection is response-free; one line per distinct refusal in a
    // row (liveness.py `_last_rejection`).
    const std::string rejection = error.what();
    if (rejection != last_rejection_) {
      log_.Warning({}, "Program engine rejected Manager liveness: " + rejection);
      last_rejection_ = rejection;
    }
    return std::nullopt;
  }
}

std::span<const std::uint8_t> EngineLiveness::Mismatch(const std::uint32_t version) {
  // OD-470 (j), (v): the one refusal P3 answers, its versions typed.
  link::ErrorDetailsLinkVersionIn details;
  details.expected = static_cast<std::int64_t>(catalog::kP3FrameSchemaVersion);
  details.received = static_cast<std::int64_t>(version);
  link::LinkErrorIn error = TypedError::In(codes::kLinkSchemaVersionMismatch, std::nullopt, details);
  error.producer = kEngineProducer;
  link::ErrorFrameIn frame;
  frame.error = &error;
  link::P3FrameIn root;
  root.schema_version = catalog::kP3FrameSchemaVersion;
  root.message = {link::P3Message::error, &frame};
  encoder_.Begin();
  return encoder_.Finish(link::Encode(encoder_, root), link::P3FrameIdentifier());
}

std::span<const std::uint8_t> EngineLiveness::Respond(const link::P3Frame &request) {
  link::P3EngineProgressIn progress;
  progress.counter = std::min(progress_.turns.load(std::memory_order_acquire), kMaximumSequence);
  progress.work_pending = progress_.work_pending();
  link::P3FrameIn root;
  root.schema_version = catalog::kP3FrameSchemaVersion;
  if (request.message_type() == link::P3Message::probe) {
    link::P3ProbeAckIn ack;
    ack.cell_id = identity_.cell_id;
    ack.receiver_runtime_epoch = identity_.runtime_epoch;
    ack.receiver_runtime_unit_id = identity_.runtime_unit_id;
    ack.runtime_policy_id = link::P3PolicyId::manager_presence_v1;
    ack.runtime_policy_revision = link::P3PolicyRevision::r1;
    ack.engine_progress = &progress;
    root.message = {link::P3Message::probe_ack, &ack};
    encoder_.Begin();
    return encoder_.Finish(link::Encode(encoder_, root), link::P3FrameIdentifier());
  }
  const link::P3Heartbeat *heartbeat = request.message_as_heartbeat();
  if (heartbeat == nullptr)
    Reject("unsupported liveness packet kind");
  if (!Present(heartbeat->active_bundle_id()))
    Reject("invalid active_bundle_id");
  if (!Present(heartbeat->manager_runtime_unit_id()))
    Reject("invalid manager_runtime_unit_id");
  if (!Present(heartbeat->required_runtime_set_digest()))
    Reject("invalid required_runtime_set_digest");
  if (heartbeat->heartbeat_sequence() < 1U || heartbeat->heartbeat_sequence() > kMaximumSequence)
    Reject("foreign heartbeat identity");
  const flatbuffers::String *reconciliation = heartbeat->reconciliation_digest();
  if (reconciliation != nullptr && !content_identity::is_sha256_digest(reconciliation->string_view()))
    Reject("invalid reconciliation digest");
  LivenessStatus status;
  {
    // Memory only; heartbeats are served one at a time on the server's
    // thread.
    const std::lock_guard lock(mutex_);
    if (receiver_status_sequence_ >= kMaximumSequence)
      Reject("receiver status sequence is exhausted");
    ++receiver_status_sequence_;
    // Receipt proves the Manager's presence, not its readiness: only a
    // reconciled heartbeat makes it current; nothing ever expires it.
    if (reconciliation != nullptr)
      current_ = true;
    status = StatusLocked();
  }
  link::P3FaultDetailsIn details;
  link::P3RunnerFaultIn fault;
  link::P3HeartbeatAckIn ack;
  ack.schema_version = link::P3StatusSchema::v4;
  ack.receiver_status_sequence = status.receiver_status_sequence;
  ack.state = status.current ? link::P3PresenceState::current : link::P3PresenceState::unreconciled;
  ack.command_fenced = status.command_fenced;
  if (status.fault.has_value()) {
    fault.code = status.fault->code;
    fault.details = &details;
    fault.reason = status.fault->error.reason();
    ack.runner_fault = &fault;
    ack.fault_reference = status.fault->reference;
  }
  ack.engine_progress = &progress;
  root.message = {link::P3Message::heartbeat_ack, &ack};
  encoder_.Begin();
  // The fault's typed error is copied into this message between Begin and its
  // own table (flatbuffers: no nesting).
  link::ErrorCauseIn cause;
  link::ExternalTextIn cause_text;
  link::ErrorReferenceIn cause_reference;
  if (status.fault.has_value()) {
    FillCause(encoder_, status.fault->error, cause, cause_text, cause_reference);
    fault.cause = &cause;
  }
  return encoder_.Finish(link::Encode(encoder_, root), link::P3FrameIdentifier());
}

LivenessStatus EngineLiveness::StatusLocked() const {
  return LivenessStatus{receiver_status_sequence_, current_, !current_ || fault_.has_value(), fault_};
}

LivenessStatus EngineLiveness::Status() const {
  const std::lock_guard lock(mutex_);
  return StatusLocked();
}

std::optional<TypedError> EngineLiveness::Refusal() const {
  // Both codes carry no members (error_details.fbs: the none arm).
  const std::lock_guard lock(mutex_);
  if (fault_.has_value())
    return TypedError::Make(CodeText(fault_->code), ErrorReason::engine_fenced, {.producer = kEngineProducer});
  if (manager_presence_ && !current_)
    return TypedError::Make(codes::kProgramRunnerManagerLivenessUnavailable, std::nullopt,
                            {.producer = kEngineProducer});
  return std::nullopt;
}

void EngineLiveness::Bump() {
  if (receiver_status_sequence_ < kMaximumSequence)
    ++receiver_status_sequence_;
}

template <class Keep>
std::optional<std::string> EngineLiveness::Latch(const link::P3RunnerFaultCode code, const TypedError &fault,
                                                 Keep keep) {
  RunnerFault held{code, fault, Reference(code, fault)};
  const std::lock_guard lock(mutex_);
  if (fault_.has_value() && keep(*fault_))
    return std::nullopt;
  std::string reference = held.reference;
  fault_ = std::move(held);
  Bump();
  return reference;
}

void EngineLiveness::LatchInternalError(const TypedError &fault) {
  // Latched once; never cleared.
  static_cast<void>(Latch(link::P3RunnerFaultCode::program_engine_internal_error, fault,
                          [](const RunnerFault &held) {
                            return held.code == link::P3RunnerFaultCode::program_engine_internal_error;
                          }));
}

void EngineLiveness::LatchLinkFault(const LinkId link, const TypedError &fault) {
  // The first fault that is never cleared stays.
  static_cast<void>(Latch(LinkFaultCode(link), fault, [](const RunnerFault &held) {
    return held.code != link::P3RunnerFaultCode::program_bbkey_publication_failed;
  }));
}

std::optional<std::string> EngineLiveness::LatchPublicationFault(const TypedError &fault) {
  return Latch(link::P3RunnerFaultCode::program_bbkey_publication_failed, fault,
               [](const RunnerFault &) { return true; });
}

bool EngineLiveness::ClearPublicationFault(const std::string_view reference) {
  const std::lock_guard lock(mutex_);
  if (!fault_.has_value() || fault_->code != link::P3RunnerFaultCode::program_bbkey_publication_failed ||
      fault_->reference != reference)
    return false;
  fault_.reset();
  Bump();
  return true;
}

}  // namespace manyforge::program_engine
