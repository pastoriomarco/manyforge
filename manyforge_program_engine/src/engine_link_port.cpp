#include "manyforge_program_engine/engine_link_port.hpp"

#include <utility>

namespace manyforge::program_engine {
namespace {

[[nodiscard]] engine_link::EngineLink::Handlers InboxHandlers(
    const LinkId link, EngineInbox &inbox) {
  engine_link::EngineLink::Handlers handlers;
  // On the link's reader thread: a memory hand-off, never a wait.
  handlers.frame = [link, &inbox](engine_link::ReceiverFrame frame) {
    inbox.PostFrame(link, std::move(frame));
  };
  handlers.closed = [link, &inbox](engine_link::LinkClosed closed) {
    inbox.PostLinkClosed(link, std::move(closed));
  };
  return handlers;
}

}  // namespace

EngineLinkPort::EngineLinkPort(const LinkId link, const int connected,
                               const engine_link::LinkProfile profile,
                               std::string application_start_id,
                               EngineInbox &inbox)
    : link_(connected, profile, std::move(application_start_id),
            InboxHandlers(link, inbox)) {}

EngineLinkPort::~EngineLinkPort() { Close(); }

std::variant<std::uint64_t, engine_link::LinkError> EngineLinkPort::Send(
    engine_link::Request request) {
  return link_.Send(std::move(request));
}

void EngineLinkPort::Close() noexcept { link_.Close(); }

}  // namespace manyforge::program_engine
