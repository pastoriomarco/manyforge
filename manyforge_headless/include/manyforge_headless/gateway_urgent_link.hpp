#pragma once

// The producer end of one urgent-control link (OD-541 (1), (2), (5); OD-540).
//
// The Manager hands each producer process one end of an anonymous
// SOCK_SEQPACKET socketpair whose other end the execution host reads
// (`mf_urgent_links`). Headless holds exactly one: its Stops (REST, MCP over
// HTTP, the control WebSocket), its disk Halt (OD-215) and its speed override
// go on it, never on a named socket and never behind ordinary work.
//
// - One persistent descriptor, close-on-exec again at once (the child end of
//   the hand-off). Hello once, as the link's first frame (link contract §8.1,
//   C22); the host's Hello is the first frame read back, its schema version
//   checked once. Nothing else carries a sequence check.
// - One reply reader thread: it correlates each UrgentReply to its request by
//   `request_seq` (monotonic per descriptor) and hands the nested
//   ExecutionReply bytes to the waiting caller. It never allocates (each
//   caller reserves its reply's bytes before it sends) and takes one leaf lock
//   for a memory copy.
// - Acceptance only (OD-541 amendment (a)): a reply is the host's acceptance
//   (StopAccepted, a speed result) or its typed refusal.
// - The speed slot (OD-541 (3), OD-540): at most one speed request awaits its
//   acceptance; later ones wait unsent, in order. A new value for the same
//   exact selector removes the older unsent one, which is answered
//   `runtime_scale_control_superseded`, and is appended at the tail. A
//   request is validated (encoded) before it is merged.
// - Link loss (OD-541 (5), OD-214): the host's close frame (C21), end of
//   file, a failed send (EAGAIN included: the host does not read) or a frame
//   that is not the schema's. Every request sent and not yet answered settles
//   once as `execution_control_delivery_uncertain` (reason `link_lost`, the
//   loss as cause), never resent; a request not yet sent is refused
//   `execution_owner_unavailable` (reason `link_lost`). The Manager ends the
//   application (no reattach, OD-122 (1)); the link stays lost.
// - No lock is held across a send, a receive or a wait on another thread
//   (AGENTS.md concurrency rules); the one condition variable is waited on
//   with the leaf lock released by the wait.

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace manyforge::link {
struct ErrorCauseT;
}  // namespace manyforge::link

namespace manyforge::headless::gateway {

class UrgentLink {
 public:
  /// Takes ownership of `fd` (the hand-off's end), sets close-on-exec on it,
  /// sends the Hello of `producer` (the schema's UrgentProducer value) and
  /// starts the reply reader. Throws GatewayError execution_owner_unavailable
  /// when the Hello cannot be sent (the descriptor is not a live link).
  UrgentLink(int fd, std::uint8_t producer);
  /// Stops and joins the reader, then closes the descriptor.
  ~UrgentLink();
  UrgentLink(const UrgentLink &) = delete;
  UrgentLink &operator=(const UrgentLink &) = delete;

  /// One Stop (or Halt): `command` is one encoded ExecutionCommand frame
  /// (EncodeExecutionCommand). Sends it at once and waits for its acceptance;
  /// returns the host's ExecutionReply frame (acceptance or typed refusal).
  [[nodiscard]] std::string Request(std::string_view command);

  /// One speed override for the exact selector `selector` (its canonical
  /// form): through the speed slot (OD-540). Throws GatewayError
  /// runtime_scale_control_superseded when a newer value for the same
  /// selector replaced it before it was sent.
  [[nodiscard]] std::string RequestSpeed(std::string_view command,
                                         std::string selector);

  /// The descriptor's send capacity (SO_SNDBUF), for the startup check of
  /// the link capacity (C16, C17).
  [[nodiscard]] std::size_t SendCapacityBytes() const;

 private:
  enum class State : std::uint8_t { kWaiting, kSent, kReplied, kLost, kSuperseded };
  struct Waiter;

  [[nodiscard]] std::string SendAndWait(Waiter &waiter, std::string_view command);
  void Unlink(Waiter **head, const Waiter *waiter) noexcept;
  void ReadReplies() noexcept;
  void Lose(std::unique_ptr<link::ErrorCauseT> cause) noexcept;

  int fd_{-1};
  std::uint8_t producer_{0};
  int wake_fd_{-1};
  std::unique_ptr<char[]> frame_;  // the reader's one receive buffer
  std::mutex mutex_;  // leaf: memory-only work under it
  std::condition_variable changed_;
  std::uint64_t next_seq_{1};
  Waiter *sent_{nullptr};           // requests sent, awaiting acceptance
  Waiter *speed_waiting_{nullptr};  // speed requests not yet sent, in order
  bool speed_in_flight_{false};
  std::unique_ptr<link::ErrorCauseT> lost_;  // set once, at the loss
  std::thread reader_;
};

}  // namespace manyforge::headless::gateway
