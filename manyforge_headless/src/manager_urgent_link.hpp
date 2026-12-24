#pragma once

#include <manyforge_core/types/carried_object_limits.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/execution_reply_generated.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace manyforge::headless {

/// OD-541: the Manager's end of its urgent-control link to the execution host
/// (urgent_control.fbs "MFUC"): one anonymous SOCK_SEQPACKET socketpair end,
/// created before any child starts; the host's end is the only other copy.
///
/// Producers (OD-541 (2)): sender 0 is the planned or shutdown Halt; senders
/// 1..N are the carrier-loss senders, N = sum(max_attached_objects) of the
/// applied cell, set at Apply (C16). Each sender has at most one request
/// awaiting the host's acceptance; its next request waits in that sender's
/// FIFO (`kSenderQueueDepth`, C3; full = typed refusal). A carrier-loss sender
/// serves one attachment while it has requests (the per-attachment FIFO); a
/// free one takes the next attachment.
///
/// One reply reader thread (`mf_mgr_urgent`, transport only) correlates the
/// host's replies by `request_seq` (monotonic on this link). Sends never wait
/// (MSG_DONTWAIT): the link's capacity, 1 + N frames, is held within the
/// measured socket buffer, so a full socket is a host that stopped reading.
/// EOF, a frame that breaks the link's rules, the host's UrgentClose or a
/// full socket loses the link (OD-541 (5)): every request without its
/// acceptance settles once as unknown (`urgent_link_lost`, OD-214), never
/// resent, and `lost` is called once. No reattach (OD-122 (1)).
class ManagerUrgentLink final {
public:
  static constexpr std::size_t kHaltSender = 0U;
  /// Requests that may wait behind a sender's awaiting one. Each attachment
  /// asks for its carrier Stop once, so one is the structural bound.
  static constexpr std::size_t kSenderQueueDepth = 1U;

  /// One request's single settlement: the host's verified reply (a view, valid
  /// for the call only), or, when `reply` is null, `unknown`: the link was
  /// lost before the acceptance came. Called with no lock of the link held,
  /// on the reply reader, or on the thread whose send found the link lost.
  struct Settlement final {
    std::size_t sender{};
    std::uint64_t token{};
    const link::ExecutionReply *reply{};
    const core::ErrorDTO *unknown{};
  };
  using Settled = std::function<void(const Settlement &)>;
  using Lost = std::function<void(const core::ErrorDTO &)>;

  /// Takes ownership of `fd` (the Manager's end, close-on-exec).
  ManagerUrgentLink(int fd, Settled settled, Lost lost);
  ~ManagerUrgentLink();
  ManagerUrgentLink(const ManagerUrgentLink &) = delete;
  ManagerUrgentLink &operator=(const ManagerUrgentLink &) = delete;

  /// Startup: measures the socket buffers (SO_SNDBUF, SO_RCVBUF) in frames of
  /// the link's bound; refuses (throws typed `urgent_link_lost`) when not even
  /// the Halt's frame fits. Sends the Manager's Hello and starts the reader.
  void Start();
  /// Ends the reader (joined). Requests still awaiting are not followed
  /// further (the planned stop's Halt has settled before). Idempotent.
  void Stop() noexcept;

  /// C16: the most carrier-loss senders the measured socket capacity takes
  /// beside the Halt's (the ceiling `sum(max_attached_objects)` is checked
  /// against at Apply).
  [[nodiscard]] std::uint64_t CarrierLossSenderCeiling() const noexcept;
  /// At Apply: `total` carrier-loss senders. Above the ceiling: the typed
  /// problem `max_attached_objects` too_large (as
  /// core::RequireAttachedObjectLimits), nothing changed. Senders are added,
  /// never taken from a request in flight; fewer only lowers which free ones
  /// are used.
  void ConfigureCarrierLossSenders(std::uint64_t total);
  /// The Apply-time check (C16): whether the sum of `limits` fits the
  /// ceiling. Memory only; changes nothing.
  [[nodiscard]] bool AttachedObjectLimitsFit(
      const std::vector<core::CarriedObjectTargetLimitDTO> &limits) const noexcept;

  /// Sends `command` (one encoded ExecutionCommand) on the Halt's sender, or
  /// queues it behind the awaiting one. Throws a typed error when it cannot be
  /// sent (the link is lost, the sender's FIFO is full).
  void SubmitHalt(std::uint64_t token, std::string command);
  /// The same on the carrier-loss sender of `attachment` (the one already
  /// serving it, else a free one).
  void SubmitCarrierStop(std::string_view attachment, std::uint64_t token,
                         std::string command);

private:
  struct Request final {
    std::uint64_t token{};
    std::string command;
  };
  struct Sender final {
    /// A carrier-loss sender's attachment while it has requests; empty when free.
    std::string attachment;
    std::optional<std::uint64_t> awaiting_seq;
    std::uint64_t awaiting_token{};
    /// The FIFO (kSenderQueueDepth == 1).
    std::optional<Request> queued;
  };
  struct Orphan final {
    std::size_t sender;
    std::uint64_t token;
  };

  void Submit(std::size_t sender, std::uint64_t token, std::string command,
              std::unique_lock<std::mutex> &lock);
  /// Under `mutex_`: sends `command` as request `request_seq`; false when the
  /// socket did not take it.
  [[nodiscard]] bool TransmitLocked(Sender &sender, std::uint64_t token,
                                    std::string_view command);
  /// Under `mutex_`: marks the link lost (once) and takes every request
  /// without its acceptance; empty when it was lost already.
  [[nodiscard]] std::vector<Orphan> LoseLocked();
  /// No lock held: the loss's typed C21 close frame (peer defects only), the
  /// unknown settlements, then `lost_`.
  void Lose(core::ErrorDTO error, bool peer_defect, std::vector<Orphan> orphans);
  void Read() noexcept;
  /// One received frame; returns the loss's error when it breaks the link.
  [[nodiscard]] std::optional<std::pair<core::ErrorDTO, bool>> Dispatch(std::size_t bytes);

  const int fd_;
  const int stop_fd_;
  const Settled settled_;
  const Lost lost_;
  std::size_t frame_capacity_{};
  std::thread reader_;
  /// The reader's receive buffer (one frame).
  std::vector<std::uint8_t> received_;
  bool hello_seen_{};

  /// Leaf lock: memory work and one non-blocking send only.
  mutable std::mutex mutex_;
  link::Encoder encoder_;
  std::vector<Sender> senders_;
  /// Carrier-loss senders in use: 1..carrier_senders_.
  std::size_t carrier_senders_{};
  std::uint64_t last_seq_{};
  bool link_lost_{};
};

}  // namespace manyforge::headless
