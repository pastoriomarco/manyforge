#include "manyforge_program_engine/model_link.hpp"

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

bool ProgramHasModelNodes(const CanonicalValue::Object &applied) {
  const CanonicalValue *program = nullptr;
  for (const auto &[name, value] : applied)
    if (name == "program")
      program = &value;
  if (program == nullptr || !program->is_object())
    return false;
  const CanonicalValue *tree = program->find_object_member("tree");
  if (tree == nullptr)
    return false;
  // Iterative walk; the tree's size is bounded by Program validation.
  std::vector<const CanonicalValue *> stack{tree};
  while (!stack.empty()) {
    const CanonicalValue *node = stack.back();
    stack.pop_back();
    if (!node->is_object())
      continue;
    if (const auto *id = node->find_object_member("node_id");
        id != nullptr && id->is_string() && id->as_string().starts_with("assistant."))
      return true;
    if (const auto *children = node->find_object_member("children");
        children != nullptr && children->is_array())
      for (const auto &child : children->as_array())
        stack.push_back(&child);
  }
  return false;
}

ModelLinkPort::ModelLinkPort(std::function<int()> connect, std::string application_start_id,
                             EngineInbox &inbox)
    : connect_(std::move(connect)),
      application_start_id_(std::move(application_start_id)),
      inbox_(inbox) {}

ModelLinkPort::~ModelLinkPort() { Close(); }

std::optional<TypedError> ModelLinkPort::ConnectFor(const CanonicalValue::Object &applied) {
  if (port_ != nullptr || !ProgramHasModelNodes(applied))
    return std::nullopt;
  int connected = -1;
  std::string reason;
  try {
    connected = connect_();
  } catch (const std::exception &error) {
    reason = error.what();
  }
  if (connected < 0) {
    TypedError refused;
    refused.code = std::string(kModelReceiverUnavailable);
    refused.message = "the AI model service is not reachable: " + reason;
    refused.details = {{"socket", CanonicalValue(std::string(el::kModelReceiverSocketName))}};
    return refused;
  }
  port_ = std::make_unique<EngineLinkPort>(LinkId::kModelReceiver, connected, el::kModelReceiverLink,
                                           application_start_id_, inbox_);
  return std::nullopt;
}

std::variant<std::uint64_t, el::LinkError> ModelLinkPort::Send(el::Request request) {
  if (port_ == nullptr)
    return el::LinkError{std::string(el::kModelReceiverLink.connection_lost_code),
                         "the model receiver link was not made by a run start", {}, "program_runner"};
  return port_->Send(std::move(request));
}

void ModelLinkPort::Close() noexcept {
  if (port_ != nullptr)
    port_->Close();
}

}  // namespace manyforge::program_engine
