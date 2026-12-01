// The two ends of one engine link; see engine_link_connection.hpp.

#include "manyforge_private_stream/engine_link_connection.hpp"

#include "manyforge_private_stream/packet_framing.hpp"
#include "manyforge_private_stream/private_stream_server.hpp"

#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

namespace manyforge::engine_link {
namespace {

using private_stream::Fd;
using private_stream::FramingClock;
using private_stream::MessageSent;
using private_stream::PacketRead;

void Signal(const int wake) noexcept {
  const std::uint64_t one = 1U;
  // Fails only when the counter is already non-zero: woken either way.
  [[maybe_unused]] const auto written = ::write(wake, &one, sizeof(one));
}

[[nodiscard]] Fd NewEventFd() {
  Fd wake(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK));
  if (wake.get() < 0)
    throw std::runtime_error(std::string("eventfd failed: ") +
                             std::strerror(errno));
  return wake;
}

/// The whole messages one serving step reads at most (a Serve call never
/// waits; the rest is read at the next poll).
constexpr std::size_t kMessagesPerServe = 64U;

/// One frame waiting for the writer: already encoded bytes (a hello, the
/// engine's requests), or a receiver frame the writer numbers with its `seq`.
using Outgoing = std::variant<std::string, Accepted, Result, Fact>;

/// The connection and the outgoing side of one link. `mutex` is the link's
/// one leaf lock: it guards `queue`, `open`, `ending` and `last` (and the
/// owner's sequence state), only for memory work.
struct LinkCore {
  explicit LinkCore(const std::size_t maximum) : stop(NewEventFd()), maximum_bytes(maximum) {}

  [[nodiscard]] int fd() const noexcept {
    return connection != nullptr ? connection->get() : -1;
  }

  /// Ends the link (lock held): nothing more is queued; the writer sends
  /// `final_frame` if any and shuts the connection down. The frames still
  /// queued are moved into `dropped`, destroyed by the caller after the lock.
  void EndLocked(std::optional<std::string> final_frame,
                 std::deque<Outgoing> &dropped) {
    open = false;
    ending = true;
    if (final_frame.has_value())
      last = std::move(final_frame);
    dropped.swap(queue);
  }

  /// Set before the writer starts; closed after it ended.
  std::unique_ptr<Fd> connection;
  /// Ends every wait of the link's threads once written; never drained.
  Fd stop;
  std::size_t maximum_bytes;
  std::mutex mutex;
  std::condition_variable_any ready;
  std::deque<Outgoing> queue;
  bool open{false};
  bool ending{false};
  std::optional<std::string> last;
};

[[nodiscard]] LinkError Defect(const std::string_view code,
                               const std::string &message,
                               const std::string_view producer) {
  return LinkError{std::string(code), message, {}, std::string(producer)};
}

/// The bytes of one queued frame. A receiver frame gets the next `seq`; a
/// result above the bound becomes the profile's too-large refusal (as the
/// one-shot sockets answer an oversized reply). Nullopt: the frame cannot be
/// sent (another frame over the bound, or one that does not encode), a
/// defect of the receiver; `defect` then holds the error frame that ends
/// the link.
[[nodiscard]] std::optional<std::string> Bytes(Outgoing &item, std::uint64_t &seq,
                                               const std::size_t maximum,
                                               const ReceiverProfile *receiver,
                                               std::string &defect) {
  if (auto *bytes = std::get_if<std::string>(&item))
    return std::move(*bytes);
  try {
    ++seq;
    std::string bytes = std::visit(
        [&](auto &frame) -> std::string {
          if constexpr (std::is_same_v<std::decay_t<decltype(frame)>, std::string>) {
            return frame;
          } else {
            frame.seq = seq;
            return EncodeFrame(frame);
          }
        },
        item);
    if (bytes.size() <= maximum)
      return bytes;
    if (auto *result = std::get_if<Result>(&item)) {
      result->outcome = Defect(receiver->frame_too_large_code,
                               "the result exceeds the link's frame bound",
                               receiver->producer);
      return EncodeFrame(*result);
    }
    defect = EncodeFrame(ErrorFrame{Defect(
        receiver->frame_too_large_code,
        "a frame exceeds the link's frame bound", receiver->producer)});
  } catch (const EnvelopeViolation &error) {
    defect = EncodeFrame(ErrorFrame{Defect(receiver->frame_invalid_code,
                                           error.what(), receiver->producer)});
  }
  return std::nullopt;
}

/// The writer of one link: sends the queued frames in order and waits only
/// for work or socket room. `receiver` is null on the engine's end.
void RunWriter(LinkCore &core, const ReceiverProfile *receiver,
               const std::stop_token stop) noexcept {
  std::uint64_t seq = 0U;
  const auto send = [&](const std::string_view bytes) {
    return private_stream::SendMessage(core.fd(), core.stop.get(), bytes,
                                       core.maximum_bytes, std::nullopt);
  };
  try {
    for (;;) {
      std::deque<Outgoing> batch;
      std::optional<std::string> last;
      bool ending = false;
      {
        std::unique_lock lock(core.mutex);
        core.ready.wait(lock, stop,
                        [&] { return !core.queue.empty() || core.ending; });
        if (stop.stop_requested())
          return;
        batch.swap(core.queue);
        ending = core.ending;
        last = std::move(core.last);
        core.last.reset();
      }
      for (auto &item : batch) {
        std::string defect;
        const auto bytes = Bytes(item, seq, core.maximum_bytes, receiver, defect);
        if (!bytes.has_value()) {
          std::deque<Outgoing> dropped;
          {
            const std::lock_guard lock(core.mutex);
            core.EndLocked(std::nullopt, dropped);
          }
          last = std::move(defect);
          ending = true;
          break;
        }
        const auto sent = send(*bytes);
        if (sent == MessageSent::kStopped)
          return;
        if (sent != MessageSent::kSent) {
          // On a Unix socket a send fails only when the peer is gone; the
          // reader sees the end at once and reports it.
          static_cast<void>(::shutdown(core.fd(), SHUT_RDWR));
          return;
        }
      }
      if (ending) {
        if (last.has_value() && send(*last) == MessageSent::kStopped)
          return;
        static_cast<void>(::shutdown(core.fd(), SHUT_RDWR));
        return;
      }
    }
  } catch (...) {
    // Composing a frame fails only on memory: the link ends.
    static_cast<void>(::shutdown(core.fd(), SHUT_RDWR));
  }
}

}  // namespace

std::string_view CloseCauseName(const CloseCause cause) noexcept {
  switch (cause) {
    case CloseCause::kPeerClosed:
      return "closed_by_peer";
    case CloseCause::kPeerError:
      return "peer_error";
    case CloseCause::kViolation:
      return "protocol_violation";
    case CloseCause::kReceiveFailed:
      return "receive_failed";
    case CloseCause::kClosedHere:
      return "closed_here";
  }
  return "closed_by_peer";
}

// ---------------------------------------------------------------------------
// EngineLink
// ---------------------------------------------------------------------------

struct EngineLink::State {
  State(const int connected, const LinkProfile selected, std::string start,
        Handlers selected_handlers)
      : core(selected.maximum_request_bytes),
        profile(selected),
        application_start_id(std::move(start)),
        handlers(std::move(selected_handlers)) {
    core.connection = std::make_unique<Fd>(connected);
  }

  /// The reader: decodes, checks and hands on each frame; reports the close.
  void Read() noexcept {
    CloseCause cause = CloseCause::kPeerClosed;
    std::optional<LinkError> error;
    const auto violation = [&](const std::string_view code,
                               const std::string &message) {
      cause = CloseCause::kViolation;
      error = Defect(code, message, profile.producer);
    };
    try {
      bool greeted = false;
      for (;;) {
        std::string message;
        bool over = false;
        const auto read = private_stream::ReadMessage(
            core.fd(), core.stop.get(), message,
            profile.maximum_receiver_frame_bytes, over, std::nullopt);
        if (read == PacketRead::kStopped) {
          cause = CloseCause::kClosedHere;
          break;
        }
        // A peer that closed with frames of ours unread resets the
        // connection: it closed all the same.
        if (read == PacketRead::kEnd || read == PacketRead::kTruncated ||
            (read == PacketRead::kFailed && errno == ECONNRESET))
          break;
        if (read != PacketRead::kLast) {
          cause = CloseCause::kReceiveFailed;
          break;
        }
        if (over) {
          violation(profile.frame_oversized_code,
                    "a receiver frame exceeds its byte bound");
          break;
        }
        ReceiverFrame frame;
        try {
          frame = DecodeReceiverFrame(message,
                                      profile.maximum_receiver_frame_bytes);
        } catch (const EnvelopeViolation &invalid) {
          violation(profile.frame_invalid_code, invalid.what());
          break;
        }
        if (auto *peer = std::get_if<ErrorFrame>(&frame)) {
          cause = CloseCause::kPeerError;
          error = std::move(peer->error);
          break;
        }
        if (!greeted) {
          const auto *hello = std::get_if<Hello>(&frame);
          const auto check =
              hello == nullptr
                  ? HelloCheck::kWrongRole
                  : CheckHello(*hello, profile.peer_role, application_start_id);
          if (check == HelloCheck::kOtherApplicationStart) {
            violation(kStaleApplicationStartCode,
                      "the receiver serves another application start");
            break;
          }
          if (check != HelloCheck::kAccepted) {
            violation(profile.frame_invalid_code,
                      "the first frame is not the hello of the " +
                          std::string(RoleName(profile.peer_role)));
            break;
          }
          greeted = true;
          continue;
        }
        std::optional<std::string> broken;
        {
          const std::lock_guard lock(core.mutex);
          broken = sequence.Admit(frame);
        }
        if (broken.has_value()) {
          violation(profile.frame_invalid_code, *broken);
          break;
        }
        handlers.frame(std::move(frame));
      }
    } catch (...) {
      // A handler that threw or a memory failure: the link ends.
      cause = CloseCause::kReceiveFailed;
    }
    std::optional<std::string> final_frame;
    try {
      if (cause == CloseCause::kViolation)
        final_frame = EncodeFrame(ErrorFrame{*error});
    } catch (...) {
    }
    LinkClosed closed{std::string(profile.connection_lost_code), cause, error, {}};
    std::deque<Outgoing> dropped;
    {
      const std::lock_guard lock(core.mutex);
      closed.outstanding = sequence.TakeOutstanding();
      core.EndLocked(std::move(final_frame), dropped);
    }
    core.ready.notify_all();
    dropped.clear();
    try {
      handlers.closed(std::move(closed));
    } catch (...) {
    }
  }

  LinkCore core;
  LinkProfile profile;
  std::string application_start_id;
  Handlers handlers;
  /// Guarded by core.mutex.
  ReceiverSequence sequence;
  /// Send's thread only.
  std::uint64_t next_request_id{1U};
};

EngineLink::EngineLink(const int connected, const LinkProfile profile,
                       std::string application_start_id, Handlers handlers)
    : state_(std::make_shared<State>(connected, profile,
                                     std::move(application_start_id),
                                     std::move(handlers))) {
  state_->core.queue.emplace_back(EncodeFrame(
      Hello{Role::kProgramRunner, state_->application_start_id}));
  state_->core.open = true;
  writer_ = std::jthread([state = state_](const std::stop_token stop) {
    RunWriter(state->core, nullptr, stop);
  });
  reader_ = std::jthread([state = state_] { state->Read(); });
}

EngineLink::~EngineLink() { Close(); }

void EngineLink::Close() noexcept {
  Signal(state_->core.stop.get());
  if (reader_.joinable())
    reader_.join();
  writer_.request_stop();
  if (writer_.joinable())
    writer_.join();
}

std::variant<std::uint64_t, LinkError> EngineLink::Send(Request request) {
  auto &state = *state_;
  const auto refuse = [&](const std::string_view code, std::string message) {
    return std::variant<std::uint64_t, LinkError>(
        Defect(code, message, state.profile.producer));
  };
  request.request_id = state.next_request_id;
  std::string bytes;
  try {
    bytes = EncodeFrame(request);
  } catch (const EnvelopeViolation &invalid) {
    return refuse(state.profile.request_invalid_code, invalid.what());
  }
  if (bytes.size() > state.profile.maximum_request_bytes)
    return refuse(state.profile.request_oversized_code,
                  "the request exceeds the link's frame bound");
  bool queued = false;
  {
    const std::lock_guard lock(state.core.mutex);
    if (state.core.open) {
      state.sequence.Sent(request);
      state.core.queue.emplace_back(std::move(bytes));
      queued = true;
    }
  }
  if (!queued)
    return refuse(state.profile.connection_lost_code,
                  "the link to the " +
                      std::string(RoleName(state.profile.peer_role)) +
                      " is closed");
  state.core.ready.notify_one();
  return state.next_request_id++;
}

// ---------------------------------------------------------------------------
// EngineLinkReceiver
// ---------------------------------------------------------------------------

struct EngineLinkReceiver::State {
  explicit State(const ReceiverProfile selected)
      : core(selected.maximum_frame_bytes), profile(selected) {}

  /// Queues one frame on the held link.
  bool Push(Outgoing item) {
    {
      const std::lock_guard lock(core.mutex);
      if (!core.open)
        return false;
      core.queue.push_back(std::move(item));
    }
    core.ready.notify_one();
    return true;
  }

  LinkCore core;
  ReceiverProfile profile;
};

/// The serving thread's own state.
struct EngineLinkReceiver::Serving {
  enum class Phase {
    kListening,  ///< no connection
    kHello,      ///< a connection whose hello has not arrived
    kHeld,       ///< the link
    kEnded,      ///< the link closed; every later connection is closed
  };

  Phase phase{Phase::kListening};
  std::optional<Fd> pending;
  std::string partial;
  bool over{false};
  EngineSequence sequence;
  std::string application_start_id;
  RequestHandler handler;
  HeldHandler held;
  std::jthread writer;
};

EngineLinkReceiver::EngineLinkReceiver(const ReceiverProfile profile,
                                       std::string application_start_id,
                                       RequestHandler handler, HeldHandler held)
    : state_(std::make_shared<State>(profile)),
      serving_(std::make_unique<Serving>()) {
  serving_->application_start_id = std::move(application_start_id);
  serving_->handler = std::move(handler);
  serving_->held = std::move(held);
}

EngineLinkReceiver::~EngineLinkReceiver() {
  Signal(state_->core.stop.get());
  serving_->writer.request_stop();
  if (serving_->writer.joinable())
    serving_->writer.join();
}

int EngineLinkReceiver::connection() const noexcept {
  switch (serving_->phase) {
    case Serving::Phase::kHello:
      return serving_->pending->get();
    case Serving::Phase::kHeld:
      return state_->core.fd();
    case Serving::Phase::kListening:
    case Serving::Phase::kEnded:
      break;
  }
  return -1;
}

void EngineLinkReceiver::Serve(const int listening, const short listening_revents,
                               const short connection_revents) {
  auto &serving = *serving_;
  auto &profile = state_->profile;
  // Ends the held link; `final_frame` is the error frame of a defect found
  // here. The receiver does nothing more (OD-122, OD-116).
  const auto end = [&](std::optional<std::string> final_frame) {
    std::deque<Outgoing> dropped;
    {
      const std::lock_guard lock(state_->core.mutex);
      state_->core.EndLocked(std::move(final_frame), dropped);
    }
    state_->core.ready.notify_all();
    serving.phase = Serving::Phase::kEnded;
  };
  const auto fail = [&](const std::string_view code, const std::string &message) {
    end(EncodeFrame(ErrorFrame{Defect(code, message, profile.producer)}));
  };
  // A connection whose hello fails gets its error frame if the socket has
  // room now, and is closed; the receiver goes on listening.
  const auto refuse = [&](const std::string_view code, const std::string &message) {
    static_cast<void>(private_stream::SendMessage(
        serving.pending->get(), -1,
        EncodeFrame(ErrorFrame{Defect(code, message, profile.producer)}),
        profile.maximum_frame_bytes, FramingClock::now()));
    serving.pending.reset();
    serving.phase = Serving::Phase::kListening;
  };
  // One whole message of the connection; false once it ended.
  const auto handle = [&](const std::string &message, const bool over) {
    if (serving.phase == Serving::Phase::kHello) {
      EngineFrame frame;
      try {
        if (over)
          throw EnvelopeViolation("an engine frame exceeds its byte bound");
        frame = DecodeEngineFrame(message, profile.maximum_engine_frame_bytes);
      } catch (const EnvelopeViolation &invalid) {
        refuse(over ? profile.frame_oversized_code : profile.frame_invalid_code,
               invalid.what());
        return false;
      }
      const auto *hello = std::get_if<Hello>(&frame);
      const auto check =
          hello == nullptr ? HelloCheck::kWrongRole
                           : CheckHello(*hello, Role::kProgramRunner,
                                        serving.application_start_id);
      if (check == HelloCheck::kOtherApplicationStart) {
        refuse(kStaleApplicationStartCode,
               "the engine belongs to another application start");
        return false;
      }
      if (check != HelloCheck::kAccepted) {
        refuse(profile.frame_invalid_code,
               "the first frame is not the hello of the program_runner");
        return false;
      }
      auto hello_bytes =
          EncodeFrame(Hello{profile.role, serving.application_start_id});
      {
        const std::lock_guard lock(state_->core.mutex);
        state_->core.connection = std::make_unique<Fd>(std::move(*serving.pending));
        state_->core.queue.emplace_back(std::move(hello_bytes));
        state_->core.open = true;
      }
      serving.pending.reset();
      serving.phase = Serving::Phase::kHeld;
      serving.writer = std::jthread([state = state_](const std::stop_token stop) {
        RunWriter(state->core, &state->profile, stop);
      });
      if (serving.held) serving.held();
      return true;
    }
    if (over) {
      fail(profile.frame_oversized_code, "an engine frame exceeds its byte bound");
      return false;
    }
    EngineFrame frame;
    try {
      frame = DecodeEngineFrame(message, profile.maximum_engine_frame_bytes);
    } catch (const EnvelopeViolation &invalid) {
      fail(profile.frame_invalid_code, invalid.what());
      return false;
    }
    if (std::holds_alternative<ErrorFrame>(frame)) {
      end(std::nullopt);
      return false;
    }
    auto *request = std::get_if<Request>(&frame);
    if (request == nullptr) {
      fail(profile.frame_invalid_code, "a second hello");
      return false;
    }
    if (const auto broken = serving.sequence.Admit(*request)) {
      fail(profile.frame_invalid_code, *broken);
      return false;
    }
    serving.handler(std::move(*request));
    return true;
  };

  if (connection_revents != 0 && connection() >= 0) {
    // Bounded per step: at most kMessagesPerServe whole messages; what is
    // left keeps the connection readable for the next poll.
    for (std::size_t messages = 0U; messages < kMessagesPerServe;) {
      const auto read = private_stream::ReadPacket(
          connection(), -1, serving.partial, profile.maximum_engine_frame_bytes,
          serving.over, FramingClock::now());
      if (read == PacketRead::kMore)
        continue;
      if (read == PacketRead::kTimedOut)
        break;
      if (read == PacketRead::kLast) {
        std::string message;
        message.swap(serving.partial);
        const bool over = std::exchange(serving.over, false);
        ++messages;
        if (handle(message, over))
          continue;
        break;
      }
      // The engine closed (or the read failed).
      serving.partial.clear();
      serving.over = false;
      if (serving.phase == Serving::Phase::kHello) {
        serving.pending.reset();
        serving.phase = Serving::Phase::kListening;
      } else {
        end(std::nullopt);
      }
      break;
    }
  }
  if ((listening_revents & POLLIN) == 0)
    return;
  for (;;) {
    Fd client(::accept4(listening, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK));
    if (client.get() < 0) {
      if (errno == EINTR || errno == ECONNABORTED)
        continue;
      return;  // EAGAIN: none left (or a transient accept failure).
    }
    // One connection at a time, one link per lifetime: any other closes.
    if (serving.phase != Serving::Phase::kListening ||
        !private_stream::PeerIsSameUser(client.get()))
      continue;
    serving.pending.emplace(std::move(client));
    serving.phase = Serving::Phase::kHello;
  }
}

void EngineLinkReceiver::Run(const int listening, const std::stop_token stop) {
  const Fd wake = NewEventFd();
  const std::stop_callback wake_on_stop(stop, [&wake] { Signal(wake.get()); });
  while (!stop.stop_requested()) {
    pollfd ready[3]{{listening, POLLIN, 0},
                    {wake.get(), POLLIN, 0},
                    {connection(), POLLIN, 0}};
    const int count = ::poll(ready, 3, -1);
    if (count < 0 && errno == EINTR)
      continue;
    if (count < 0 || (ready[1].revents & POLLIN) != 0 ||
        (ready[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
      return;
    Serve(listening, ready[0].revents, ready[2].revents);
  }
}

bool EngineLinkReceiver::SendAccepted(const std::uint64_t request_id,
                                      CanonicalValue::Object value) {
  return state_->Push(Accepted{0U, request_id, std::move(value)});
}

bool EngineLinkReceiver::SendResult(const std::uint64_t request_id,
                                    CanonicalValue::Object value) {
  return state_->Push(Result{0U, request_id, std::move(value)});
}

bool EngineLinkReceiver::SendRefusal(const std::uint64_t request_id,
                                     LinkError error) {
  return state_->Push(Result{0U, request_id, std::move(error)});
}

bool EngineLinkReceiver::SendFact(std::string fact, CanonicalValue::Object subject,
                                  CanonicalValue::Object value) {
  return state_->Push(
      Fact{0U, std::move(fact), std::move(subject), std::move(value)});
}

}  // namespace manyforge::engine_link
