#include "manyforge_program_engine/model_link.hpp"
#include "manyforge_program_engine/applied_reads.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/node_parameters_native.generated.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <utility>
#include <vector>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;
namespace el = engine_link;

/// `model_receiver_unavailable` with a ManyForge failure the connect
/// callback threw as its typed cause (C18).
[[nodiscard]] TypedError ModelReceiverUnavailable(const core::ErrorDTO &cause) {
  flatbuffers::FlatBufferBuilder builder;
  builder.Finish(link::LinkError::Pack(builder, &cause));
  link::ErrorDetailsPeerTransportIn details;
  details.socket = el::kModelReceiverSocketName;
  return TypedError::Encode(
      codes::kModelReceiverUnavailable, details,
      {.cause = flatbuffers::GetRoot<link::LinkError>(builder.GetBufferPointer())});
}

}  // namespace

bool ProgramHasModelNodes(const link::ProgramDocument &program) {
  bool found = false;
  ForEachProgramNode(program, [&found](const link::ProgramNode &node) {
    found = found || link::params::NodeIdOf(node.parameters_type()).starts_with("assistant.");
  });
  return found;
}

ModelLinkPort::ModelLinkPort(std::function<std::variant<int, TypedError>()> connect,
                             std::string application_start_id, EventLoop &loop)
    : connect_(std::move(connect)),
      application_start_id_(std::move(application_start_id)),
      loop_(loop) {}

ModelLinkPort::~ModelLinkPort() { Close(); }

std::optional<TypedError> ModelLinkPort::ConnectFor(const AppliedProgram &applied) {
  if (port_ != nullptr || applied.program() == nullptr || !ProgramHasModelNodes(*applied.program()))
    return std::nullopt;
  int connected = -1;
  ErrorParts parts;
  // Outlives the try: a refused variant's error is the cause the refusal
  // encodes below.
  std::variant<int, TypedError> result;
  try {
    result = connect_();
    if (const auto *refused = std::get_if<TypedError>(&result)) {
      // The gateway's typed error (the Manager's, its OS text in its own
      // external_text) is the cause (C18); main converts it.
      parts.cause = &refused->error();
    } else {
      connected = std::get<int>(result);
    }
  } catch (const core::TypedError &error) {
    // A typed failure thrown by the callback is the cause (C18), never
    // serialized into outside text.
    return ModelReceiverUnavailable(error.error());
  } catch (const core::ProblemError &error) {
    // ManyForge's own typed problem: invariant_violation with it is the
    // cause (validation_problem arm), never outside text.
    return ModelReceiverUnavailable(error.AsError(codes::kInvariantViolation));
  } catch (const std::exception &error) {
    // The connect callback's thrown failure is outside text (an OS or
    // library message, C19); the run start still settles as the refusal.
    link::ErrorDetailsPeerTransportIn details;
    details.socket = el::kModelReceiverSocketName;
    return TypedError::Encode(codes::kModelReceiverUnavailable, details,
                              {.external_text = error.what()});
  }
  if (connected < 0) {
    link::ErrorDetailsPeerTransportIn details;
    details.socket = el::kModelReceiverSocketName;
    return TypedError::Encode(codes::kModelReceiverUnavailable, details, parts);
  }
  port_ = std::make_unique<EngineLinkPort>(LinkId::kModelReceiver, connected, el::kModelReceiverLink,
                                           application_start_id_, loop_);
  // OD-470 (bo): a link made while runs are open learns their room before
  // any of their L3 requests.
  loop_.AttachLink(LinkId::kModelReceiver, *this);
  return std::nullopt;
}

std::variant<std::uint64_t, TypedError> ModelLinkPort::Send(const OutgoingRequest &request,
                                                             const std::optional<RunId> run,
                                                             const link::NodeAddressIn *node) {
  if (port_ == nullptr)
    return TypedError::Make(el::kModelReceiverLink.connection_lost_code, ErrorReason::link_not_made,
                            {.producer = "program_runner"});
  return port_->Send(request, run, node);
}

void ModelLinkPort::SendRunCapacity(const RunId run, const std::uint32_t routes, const bool closed) {
  if (port_ != nullptr)
    port_->SendRunCapacity(run, routes, closed);
}

void ModelLinkPort::Close() noexcept {
  if (port_ != nullptr)
    port_->Close();
}

}  // namespace manyforge::program_engine
