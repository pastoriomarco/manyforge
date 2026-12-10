#include "manyforge_program_engine/model_link.hpp"
#include "manyforge_program_engine/applied_reads.hpp"

#include <manyforge_link_schema/node_parameters_native.generated.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <exception>
#include <utility>
#include <vector>

namespace manyforge::program_engine {
namespace {

namespace el = engine_link;

// Not yet in the generated catalog (S2.6 row; regenerate).
constexpr std::string_view kModelReceiverUnavailable = "model_receiver_unavailable";

}  // namespace

bool ProgramHasModelNodes(const link::ProgramDocument &program) {
  bool found = false;
  ForEachProgramNode(program, [&found](const link::ProgramNode &node) {
    found = found || link::params::NodeIdOf(node.parameters_type()).starts_with("assistant.");
  });
  return found;
}
ModelLinkPort::ModelLinkPort(std::function<int()> connect, std::string application_start_id,
                             EventLoop &loop)
    : connect_(std::move(connect)),
      application_start_id_(std::move(application_start_id)),
      loop_(loop) {}

ModelLinkPort::~ModelLinkPort() { Close(); }

std::optional<TypedError> ModelLinkPort::ConnectFor(const AppliedProgram &applied) {
  if (port_ != nullptr || applied.program() == nullptr || !ProgramHasModelNodes(*applied.program()))
    return std::nullopt;
  int connected = -1;
  std::string reason;
  try {
    connected = connect_();
  } catch (const std::exception &error) {
    reason = error.what();
  }
  if (connected < 0) {
    link::HistErrorDetailsModelReceiverUnavailableIn details;
    details.socket = el::kModelReceiverSocketName;
    return TypedError::Encode(kModelReceiverUnavailable, "the AI model service is not reachable: " + reason,
                              details);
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
    return TypedError::Plain(el::kModelReceiverLink.connection_lost_code,
                             "the model receiver link was not made by a run start", "program_runner");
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
