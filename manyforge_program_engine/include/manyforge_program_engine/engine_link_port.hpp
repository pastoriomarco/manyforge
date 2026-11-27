#pragma once

// The engine's end of one kept link (contract §1), on S1.4's EngineLink: one
// reader thread and one writer thread per link. The reader decodes each
// receiver frame, checks the sequence rules (S1.4) and posts it to the
// engine's inbox, which wakes the loop; the writer sends the queued frames
// and waits only for socket room. A closed link is posted once, with every
// request that has no result (OD-405: a component fault; nothing is re-sent
// and nothing reconnects).

#include "manyforge_program_engine/engine_inbox.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/types.hpp"

#include <manyforge_private_stream/engine_link.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>

#include <cstdint>
#include <string>
#include <variant>

namespace manyforge::program_engine {

class EngineLinkPort final : public RequestSender {
 public:
  /// Takes the connected SEQPACKET socket `connected` (its first connect was
  /// made with gateway::PinnedRunRoot::Connect) and starts the link's reader
  /// and writer. `inbox` outlives the port.
  EngineLinkPort(LinkId link, int connected, engine_link::LinkProfile profile,
                 std::string application_start_id, EngineInbox &inbox);
  ~EngineLinkPort() override;
  EngineLinkPort(const EngineLinkPort &) = delete;
  EngineLinkPort &operator=(const EngineLinkPort &) = delete;

  /// Event loop only (EngineLink::Send's one sending thread).
  [[nodiscard]] std::variant<std::uint64_t, engine_link::LinkError> Send(
      engine_link::Request request) override;

  /// Ends the link and joins its threads. Not from the loop's handlers.
  void Close() noexcept;

 private:
  engine_link::EngineLink link_;
};

}  // namespace manyforge::program_engine
