#pragma once

// The engine's one inbox (contract §1, "Threads and rules"): the link
// readers, the Program command socket's server (S2.5) and the run owner's
// intake (S2.4) post here from their own threads; the event loop drains it.
//
// Rules (AGENTS.md, "Concurrency and real-time rules"):
// - One lock, held only to append one item or to swap the item list: bounded
//   memory work, no second lock, no I/O, no wait. A poster never waits for
//   the loop.
// - The loop's wake (an eventfd write) is made after the lock is released.
// - Each item is stamped with the monotonic time it was posted: the start of
//   its run's wake-to-quiescence span (model §2.9).
//
// The frames are routed to their runs by the loop, which owns every routing
// table, so a result can never arrive before its request's route exists (the
// request id is assigned in EngineLink::Send on the loop).

#include "manyforge_program_engine/clock.hpp"
#include "manyforge_program_engine/run_event.hpp"
#include "manyforge_program_engine/types.hpp"

#include <manyforge_private_stream/engine_link_connection.hpp>

#include <mutex>
#include <optional>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

/// How the event loop sleeps when no run is ready, and how it is woken.
class LoopWaiter {
 public:
  virtual ~LoopWaiter() = default;
  /// Any thread (also a signal handler for the production waiter).
  virtual void Signal() noexcept = 0;
  /// Until Signal (also one made before this call) or the monotonic
  /// `deadline`; without a deadline, until Signal only.
  virtual void Wait(std::optional<Nanoseconds> deadline) = 0;
};

struct InboxItem {
  Nanoseconds posted_ns{};
  std::variant<LinkFrame, LinkLost, Command, OperatorCommand> item;
};

class EngineInbox {
 public:
  EngineInbox(const MonotonicClock &clock, LoopWaiter &waiter);

  /// A link reader's frame after the hello (EngineLink's frame handler).
  /// Hello and error frames never reach it and are ignored.
  void PostFrame(LinkId link, engine_link::ReceiverFrame frame);
  /// A link reader's close report (EngineLink's closed handler).
  void PostLinkClosed(LinkId link, engine_link::LinkClosed closed);
  void PostCommand(Command command);
  /// The P1 server's operator command (S2.5), for the cycle owner (S2.4).
  void PostOperatorCommand(OperatorCommand command);

  /// Event loop only: every item posted since the last drain, in post order.
  [[nodiscard]] std::vector<InboxItem> Drain();

 private:
  void Post(std::variant<LinkFrame, LinkLost, Command, OperatorCommand> item);

  const MonotonicClock &clock_;
  LoopWaiter &waiter_;
  std::mutex mutex_;
  std::vector<InboxItem> items_;
};

}  // namespace manyforge::program_engine
