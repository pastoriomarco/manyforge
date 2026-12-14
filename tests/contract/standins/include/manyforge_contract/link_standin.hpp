#pragma once

// Link stand-ins (C13, OD-470 (ab)): a test's stand-in for one side of any
// link between ManyForge processes: an engine link (L1, L2, L3), a
// one-request-per-connection socket (the execution command socket, P3, M3,
// M5), P1/M1 (a Hello each way, then requests and their replies) or a
// stream that opens with a Hello (P2, P4, the Manager
// status, the host's execution events and observations and its fd3/fd4
// links, the viewer streams). Every message shape, bound, file identifier,
// schema version and the answers a request may get come from the schema
// (link_standin_traits.generated.hpp, generated at build time by
// generate_standins.py); this file holds only the transport (one message per
// SEQPACKET datagram) and, for the engine links, the rules the real peers
// keep (no request-id order rule: the link keeps the order, OD-492 S4-B1,
// C22): a pushed fact that names a request only as its rule
// allows (engine_link::FactRequestRuleOf), at most one `accepted` and one
// result per request, and the Hello's role and schema version (OD-470 (j)).
// Frames carry no transport sequence number (model §8.1, OD-487): the
// connection keeps their order.
//
// A stand-in never repairs what it receives: a message that fails
// verification or breaks a rule is recorded in `violations()` (a test asserts
// it is empty), as a real peer would refuse it. Test-only code: it allocates.

#include "manyforge_contract/link_standin_traits.generated.hpp"

#include <manyforge_private_stream/engine_link.hpp>

#include <flatbuffers/flatbuffers.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace manyforge::contract {

namespace link = ::manyforge::link;

/// One connected SEQPACKET socket (owned).
class Socket {
 public:
  explicit Socket(int fd) noexcept : fd_(fd) {}
  Socket(Socket &&other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
  Socket &operator=(Socket &&other) noexcept {
    if (this != &other) {
      Close();
      fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
  }
  Socket(const Socket &) = delete;
  Socket &operator=(const Socket &) = delete;
  ~Socket() { Close(); }

  /// Two connected ends.
  static std::pair<Socket, Socket> Pair() {
    int fds[2] = {-1, -1};
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds) != 0) return {Socket(-1), Socket(-1)};
    return {Socket(fds[0]), Socket(fds[1])};
  }

  /// A connection to the real peer listening at `path`.
  static Socket Connect(const std::string &path) {
    const int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
    if (fd >= 0 && ::connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0) {
      ::close(fd);
      return Socket(-1);
    }
    return Socket(fd);
  }

  [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }
  [[nodiscard]] int fd() const noexcept { return fd_; }

  [[nodiscard]] bool Send(std::span<const std::uint8_t> bytes) const {
    return !bytes.empty() && ::send(fd_, bytes.data(), bytes.size(), MSG_NOSIGNAL) ==
                                 static_cast<ssize_t>(bytes.size());
  }

  /// One datagram into `buffer`; its real size (larger than the buffer when
  /// it was cut), 0 when the peer closed, nullopt on an error.
  [[nodiscard]] std::optional<std::size_t> Receive(std::vector<std::uint8_t> &buffer) const {
    const ssize_t got = ::recv(fd_, buffer.data(), buffer.size(), MSG_TRUNC);
    if (got < 0) return std::nullopt;
    return static_cast<std::size_t>(got);
  }

 private:
  void Close() noexcept {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
  }
  int fd_;
};

/// The messages one side receives of root `R` (a `links::<Root>Root` or an
/// engine link), verified against the root and its file identifier.
template <class R>
class FrameReader {
 public:
  explicit FrameReader(std::size_t maximum_bytes) : buffer_(maximum_bytes) {}

  /// The next message, or nullptr (closed, oversized or unverifiable: recorded).
  const typename R::Root *Next(const Socket &socket, std::vector<std::string> &violations) {
    const auto size = socket.Receive(buffer_);
    if (!size || *size == 0U) return nullptr;
    if (*size > buffer_.size()) {
      violations.push_back("a message of " + std::to_string(*size) + " bytes, over the schema's bound");
      return nullptr;
    }
    flatbuffers::Verifier verifier(buffer_.data(), *size);
    if (!verifier.VerifyBuffer<typename R::Root>(R::kIdentifier)) {
      violations.push_back("a message that does not verify as " + std::string(R::kIdentifier));
      return nullptr;
    }
    return flatbuffers::GetRoot<typename R::Root>(buffer_.data());
  }

 private:
  std::vector<std::uint8_t> buffer_;
};

/// Checks the peer's Hello (role and schema version).
template <class Link>
void CheckHello(const typename Link::Root &frame, link::Role role, std::vector<std::string> &violations) {
  const auto *hello = Link::AsHello(frame);
  if (hello == nullptr) {
    violations.push_back("the first frame is not a hello");
    return;
  }
  if (hello->role() != role) violations.push_back("a hello of another role");
  if (hello->schema_version() != Link::kSchemaVersion)
    violations.push_back("a hello of schema version " + std::to_string(hello->schema_version()));
}

template <class Link>
[[nodiscard]] const typename Link::Row *RowOf(typename Link::Request request) {
  for (const auto &row : Link::kRows)
    if (row.request == request) return &row;
  return nullptr;
}

/// One message of root `R`, finished with its file identifier (empty when
/// the encoder refused it).
template <class R>
std::span<const std::uint8_t> EncodeRoot(link::Encoder &encoder, const typename R::RootIn &in) {
  encoder.Begin();
  const auto root = link::Encode(encoder, in);
  if (encoder.failed()) return {};
  return encoder.Finish(root, R::kIdentifier);
}

/// One frame of a Hello-framed root: its message union value.
template <class R>
std::span<const std::uint8_t> EncodeFrame(link::Encoder &encoder, typename R::Kind type, const void *value) {
  return EncodeRoot<R>(encoder, typename R::RootIn{link::UnionIn<typename R::Kind>{type, value}});
}

/// One frame of a Hello-framed root whose `frame.error` is the typed refusal
/// `error` (engine_link::CodeError: its code's own arm, no members), encoded
/// first into the same message (engine_link::EncodeError).
template <class R, class Frame>
std::span<const std::uint8_t> EncodeRefusalFrame(link::Encoder &encoder, typename R::Kind type, Frame &frame,
                                                 const link::LinkErrorIn &error) {
  encoder.Begin();
  link::LinkErrorIn built{};
  built.built = engine_link::EncodeError(encoder, error);
  frame.error = &built;
  const auto root =
      link::Encode(encoder, typename R::RootIn{link::UnionIn<typename R::Kind>{type, &frame}});
  frame.error = nullptr;  // `built` ends here: the frame keeps no pointer to it
  if (encoder.failed()) return {};
  return encoder.Finish(root, R::kIdentifier);
}

/// Stands in for the receiver of an engine link (the execution host, the
/// Manager or the model receiver), facing the real engine or an EngineStandIn.
template <class Link>
class ReceiverStandIn {
 public:
  explicit ReceiverStandIn(Socket socket)
      : socket_(std::move(socket)),
        reader_(Link::kEngineBytes),
        encoder_(Link::kReceiverBytes, Link::kReceiverOffsets, Link::kReservedUpFront) {}

  /// Sends this side's Hello (the engine's is the first frame NextRequest reads).
  bool Hello(std::string_view application_start_id) {
    const link::HelloIn hello{Link::kReceiverRole, application_start_id, Link::kSchemaVersion};
    return socket_.Send(EncodeFrame<Link>(encoder_, Link::kHello, &hello));
  }

  /// The engine's next request (valid until the next call), or nullptr. The
  /// engine's first frame is its Hello, checked here.
  const typename Link::RequestFrame *NextRequest() {
    const auto *frame = reader_.Next(socket_, violations_);
    if (frame != nullptr && !peer_hello_) {
      peer_hello_ = true;
      CheckHello<Link>(*frame, link::Role::program_runner, violations_);
      frame = reader_.Next(socket_, violations_);
    }
    if (frame == nullptr) return nullptr;
    const auto *request = Link::AsRequest(*frame);
    if (request == nullptr) {
      violations_.push_back("an engine frame that is not a request");
      return nullptr;
    }
    if (RowOf<Link>(request->body_type()) == nullptr) violations_.push_back("a request of no catalog row");
    outstanding_[request->request_id()] = Open{request->body_type(), false};
    return request;
  }

  /// The request's `accepted` (only where the schema has one for it; L1).
  template <class Type, class Value>
  bool Accept(std::uint64_t request_id, Type type, const Value &value) {
    static_assert(requires { typename Link::Accepted; }, "this link has no accepted");
    const auto open = outstanding_.find(request_id);
    if (open == outstanding_.end() || open->second.accepted) return false;
    const auto *row = RowOf<Link>(open->second.request);
    if (row == nullptr || row->accepted != type) return false;
    open->second.accepted = true;
    typename Link::AcceptedFrameIn frame{};
    frame.request_id = request_id;
    frame.value = link::UnionIn<Type>{type, &value};
    return socket_.Send(EncodeFrame<Link>(encoder_, Link::kAccepted, &frame));
  }

  /// The request's one end: its result value (the schema's for it).
  template <class Value>
  bool Result(std::uint64_t request_id, typename Link::Result type, const Value &value) {
    const auto open = outstanding_.find(request_id);
    if (open == outstanding_.end()) return false;
    const auto *row = RowOf<Link>(open->second.request);
    if (row == nullptr || row->result != type) return false;
    outstanding_.erase(open);
    typename Link::ResultFrameIn frame{};
    frame.request_id = request_id;
    frame.value = link::UnionIn<typename Link::Result>{type, &value};
    return socket_.Send(EncodeFrame<Link>(encoder_, Link::kResult, &frame));
  }

  /// The request's one end: a typed refusal of `code` (its own arm, no
  /// members) with `reason` when given.
  bool Refuse(std::uint64_t request_id, std::string_view code, std::optional<link::ErrorReason> reason,
              std::string_view producer) {
    const auto open = outstanding_.find(request_id);
    if (open == outstanding_.end()) return false;
    outstanding_.erase(open);
    typename Link::ResultFrameIn frame{};
    frame.request_id = request_id;
    return socket_.Send(EncodeRefusalFrame<Link>(encoder_, Link::kResult, frame,
                                                 engine_link::CodeError(code, reason, producer)));
  }

  /// A pushed fact (L1, L2).
  template <class Type, class Value>
  bool Fact(Type type, const Value &value) {
    static_assert(requires { typename Link::Fact; }, "this link has no facts");
    typename Link::FactFrameIn frame{};
    frame.fact = link::UnionIn<Type>{type, &value};
    return socket_.Send(EncodeFrame<Link>(encoder_, Link::kFact, &frame));
  }

  [[nodiscard]] const std::vector<std::string> &violations() const noexcept { return violations_; }
  [[nodiscard]] std::size_t outstanding() const noexcept { return outstanding_.size(); }

 private:
  struct Open {
    typename Link::Request request;
    bool accepted;
  };
  Socket socket_;
  FrameReader<Link> reader_;
  link::Encoder encoder_;
  std::map<std::uint64_t, Open> outstanding_;
  bool peer_hello_{false};
  std::vector<std::string> violations_;
};

/// Stands in for the engine on an engine link, facing the real receiver (the
/// execution host, the Manager, the model receiver) or a ReceiverStandIn.
template <class Link>
class EngineStandIn {
 public:
  explicit EngineStandIn(Socket socket)
      : socket_(std::move(socket)),
        reader_(Link::kReceiverBytes),
        encoder_(Link::kEngineBytes, Link::kEngineOffsets, Link::kReservedUpFront) {}

  /// Sends the engine's Hello with its owner-route bound (the engine's
  /// kOwnerRoutes; the receiver sizes its frame slots from it). The
  /// receiver's Hello is the first frame NextAnswer reads.
  bool Hello(std::string_view application_start_id, std::uint32_t owner_routes) {
    const link::HelloIn hello{link::Role::program_runner, application_start_id, Link::kSchemaVersion,
                              owner_routes};
    return socket_.Send(EncodeFrame<Link>(encoder_, Link::kHello, &hello));
  }

  /// Sends one request; its id, or nullopt when it could not be sent.
  template <class Value>
  std::optional<std::uint64_t> Request(typename Link::Request type, const Value &value,
                                       const typename Link::ElementIn &element,
                                       std::optional<std::uint64_t> program_run_id = std::nullopt,
                                       const link::NodeAddressIn *node = nullptr) {
    typename Link::RequestFrameIn frame{};
    frame.request_id = next_request_id_;
    frame.program_run_id = program_run_id;
    frame.node = node;
    frame.element = &element;
    frame.body = link::UnionIn<typename Link::Request>{type, &value};
    if (!socket_.Send(EncodeFrame<Link>(encoder_, Link::kRequest, &frame))) return std::nullopt;
    outstanding_[next_request_id_] = Open{type, false};
    return next_request_id_++;
  }

  /// The receiver's next frame (valid until the next call), checked against
  /// the link rules; nullptr when the link closed or the frame was refused.
  /// The receiver's first frame is its Hello, checked here.
  const typename Link::Root *NextAnswer() {
    const auto *frame = reader_.Next(socket_, violations_);
    if (frame != nullptr && !peer_hello_) {
      peer_hello_ = true;
      CheckHello<Link>(*frame, Link::kReceiverRole, violations_);
      frame = reader_.Next(socket_, violations_);
    }
    if (frame == nullptr) return nullptr;
    if (Link::AsError(*frame) != nullptr) return frame;  // The link closes after it.
    if (const auto *result = Link::AsResult(*frame)) {
      const auto open = outstanding_.find(result->request_id());
      if (open == outstanding_.end()) {
        violations_.push_back("a result for request " + std::to_string(result->request_id()) +
                              " not outstanding");
      } else {
        const auto *row = RowOf<Link>(open->second.request);
        if (result->value() != nullptr && (row == nullptr || row->result != result->value_type()))
          violations_.push_back("a result value the schema does not give this request");
        if ((result->value() == nullptr) == (result->error() == nullptr))
          violations_.push_back("a result with neither or both of value and error");
        outstanding_.erase(open);
      }
    } else if (!TakeAccepted(*frame) && !TakeFact(*frame)) {
      violations_.push_back("a receiver frame that is no answer");
    }
    return frame;
  }

  [[nodiscard]] const std::vector<std::string> &violations() const noexcept { return violations_; }
  [[nodiscard]] std::size_t outstanding() const noexcept { return outstanding_.size(); }

 private:
  struct Open {
    typename Link::Request request;
    bool accepted;
  };
  /// An `accepted` (L1): checked against the schema's row.
  bool TakeAccepted(const typename Link::Root &frame) {
    if constexpr (requires { typename Link::Accepted; }) {
      const auto *accepted = Link::AsAccepted(frame);
      if (accepted == nullptr) return false;
      const auto open = outstanding_.find(accepted->request_id());
      const auto *row = open == outstanding_.end() ? nullptr : RowOf<Link>(open->second.request);
      if (row == nullptr || open->second.accepted || row->accepted != accepted->value_type())
        violations_.push_back("an accepted the schema does not give request " +
                              std::to_string(accepted->request_id()));
      else
        open->second.accepted = true;
      return true;
    } else {
      static_cast<void>(frame);
      return false;
    }
  }

  /// The request an L1 fact names (its subject's `request_id`), if any.
  static std::optional<std::uint64_t> NamedRequest(const link::L1FactFrame &fact) {
    switch (fact.fact_type()) {
      case link::L1Fact::watch_matched:
        return fact.fact_as_watch_matched()->subject()->request_id();
      case link::L1Fact::job:
        return fact.fact_as_job()->subject()->request_id();
      case link::L1Fact::operation_assessment:
        return fact.fact_as_operation_assessment()->subject()->request_id();
      default:
        return std::nullopt;
    }
  }

  /// A pushed fact (L1, L2): an L1 fact that names a request is checked
  /// against the rule of its kind (engine_link::FactRequestRuleOf).
  bool TakeFact(const typename Link::Root &frame) {
    if constexpr (requires { typename Link::Fact; }) {
      const auto *fact = Link::AsFact(frame);
      if (fact == nullptr) return false;
      if constexpr (std::is_same_v<typename Link::Fact, link::L1Fact>) {
        const auto named = NamedRequest(*fact);
        const auto rule = engine_link::FactRequestRuleOf(fact->fact_type());
        if (named.has_value() && rule == engine_link::FactRequestRule::kWhileOpen) {
          const auto open = outstanding_.find(*named);
          if (open == outstanding_.end() || !open->second.accepted)
            violations_.push_back("a fact naming request " + std::to_string(*named) +
                                  " while it is not open and accepted");
        } else if (named.has_value() && rule == engine_link::FactRequestRule::kAfterSent &&
                   (*named == 0U || *named >= next_request_id_)) {
          violations_.push_back("a fact naming request " + std::to_string(*named) + " never sent");
        }
      }
      return true;
    } else {
      static_cast<void>(frame);
      return false;
    }
  }

  Socket socket_;
  FrameReader<Link> reader_;
  link::Encoder encoder_;
  std::map<std::uint64_t, Open> outstanding_;
  std::uint64_t next_request_id_{1U};
  bool peer_hello_{false};
  std::vector<std::string> violations_;
};

/// Checks a versioned root's first field (OD-470 (j)): P3, M3, M5.
template <class R>
void CheckVersion(const typename R::Root &message, std::vector<std::string> &violations) {
  if constexpr (R::kVersionField) {
    if (R::VersionOf(message) != R::kSchemaVersion)
      violations.push_back("a " + std::string(R::kIdentifier) + " message of schema version " +
                           std::to_string(R::VersionOf(message)));
  } else {
    static_cast<void>(message);
    static_cast<void>(violations);
  }
}

/// Whether `reply` is a reply kind the schema gives a `request` kind: its
/// row's, any kind when it has no row, or none or the root's `error` arm (a
/// refusal, as P3's ErrorFrame).
template <class Pair>
[[nodiscard]] bool ReplyFits(typename Pair::Request::Kind request, typename Pair::Reply::Kind reply) {
  if (reply == Pair::Reply::Kind::NONE) return true;
  if constexpr (requires { Pair::Reply::Kind::error; })
    if (reply == Pair::Reply::Kind::error) return true;
  for (const auto &row : Pair::kRows)
    if (row.request == request) return row.reply == reply;
  return true;
}

/// Stands in for one side of a stream that opens with a Hello each way (P2,
/// P4, the Manager status, the host's execution events and observations, its
/// fd3 liveness and fd4 management links, the viewer streams), facing the
/// real peer or another StreamStandIn. It checks the peer's Hello (role and
/// schema version) and that no second Hello follows; the order a stream
/// keeps after its Hello (snapshot first, credits) is the peers' own.
template <class R>
class StreamStandIn {
  static_assert(R::kVersionInHello, "a root whose schema version travels in its Hello");

 public:
  StreamStandIn(Socket socket, link::Role role, link::Role peer_role)
      : socket_(std::move(socket)),
        reader_(R::kBytes),
        encoder_(R::kBytes, R::kOffsets, R::kReservedUpFront),
        role_(role),
        peer_role_(peer_role) {}

  bool Hello(std::string_view application_start_id) {
    const link::HelloIn hello{role_, application_start_id, R::kSchemaVersion};
    return Send(R::kHelloKind, hello);
  }

  /// One message: `value` is the input of the union value `type`'s table.
  template <class Value>
  bool Send(typename R::Kind type, const Value &value) {
    return socket_.Send(EncodeFrame<R>(encoder_, type, &value));
  }

  /// An error frame (`type`): `error` (engine_link::CodeError) whole.
  bool SendError(typename R::Kind type, const link::LinkErrorIn &error) {
    link::ErrorFrameIn frame{};
    return socket_.Send(EncodeRefusalFrame<R>(encoder_, type, frame, error));
  }

  /// The peer's next message after its Hello (valid until the next call), or
  /// nullptr (closed or refused: recorded).
  const typename R::Root *Next() {
    const auto *frame = reader_.Next(socket_, violations_);
    if (frame != nullptr && !peer_hello_) {
      peer_hello_ = true;
      CheckHello<R>(*frame, peer_role_, violations_);
      frame = reader_.Next(socket_, violations_);
    }
    if (frame != nullptr && R::KindOf(*frame) == R::kHelloKind) violations_.push_back("a second hello");
    return frame;
  }

  [[nodiscard]] const std::vector<std::string> &violations() const noexcept { return violations_; }

 private:
  Socket socket_;
  FrameReader<R> reader_;
  link::Encoder encoder_;
  link::Role role_;
  link::Role peer_role_;
  bool peer_hello_{false};
  std::vector<std::string> violations_;
};

/// Stands in for the client of a one-request-per-connection socket (the
/// execution command socket, P3, the Manager command socket M3, the
/// History socket M5): one request, then its one reply, checked against the
/// schema (verification, schema version, the reply kind for the request).
template <class Pair>
class OneShotClient {
  using Q = typename Pair::Request;
  using P = typename Pair::Reply;

 public:
  explicit OneShotClient(Socket socket)
      : socket_(std::move(socket)), reader_(P::kBytes), encoder_(Q::kBytes, Q::kOffsets, Q::kReservedUpFront) {}

  /// Sends `request` (its schema version set) and reads the reply (valid
  /// while this stand-in lives), or nullptr (recorded).
  const typename P::Root *Call(typename Q::RootIn request) {
    if constexpr (Q::kVersionField) request.schema_version = Q::kSchemaVersion;
    if (!socket_.Send(EncodeRoot<Q>(encoder_, request))) {
      violations_.push_back("the request could not be sent");
      return nullptr;
    }
    const auto *reply = reader_.Next(socket_, violations_);
    if (reply == nullptr) return nullptr;
    CheckVersion<P>(*reply, violations_);
    if (!ReplyFits<Pair>(Q::KindOf(request), P::KindOf(*reply)))
      violations_.push_back("a reply kind the schema does not give this request");
    return reply;
  }

  [[nodiscard]] const std::vector<std::string> &violations() const noexcept { return violations_; }

 private:
  Socket socket_;
  FrameReader<P> reader_;
  link::Encoder encoder_;
  std::vector<std::string> violations_;
};

/// Stands in for the server of a one-request-per-connection socket (the
/// execution host, the engine on P3, the Manager on M3/M5): reads the
/// request and answers it once, with a reply kind the schema gives it or a
/// refusal (a reply with no union value).
template <class Pair>
class OneShotServer {
  using Q = typename Pair::Request;
  using P = typename Pair::Reply;

 public:
  explicit OneShotServer(Socket socket)
      : socket_(std::move(socket)), reader_(Q::kBytes), encoder_(P::kBytes, P::kOffsets, P::kReservedUpFront) {}

  /// The request (valid until the next call), or nullptr (recorded).
  const typename Q::Root *NextRequest() {
    const auto *request = reader_.Next(socket_, violations_);
    if (request == nullptr) return nullptr;
    CheckVersion<Q>(*request, violations_);
    pending_ = Q::KindOf(*request);
    return request;
  }

  /// The pending request's one reply (its schema version set); false, and
  /// nothing sent, when no request is pending or the kind is not its own.
  bool Reply(typename P::RootIn reply) {
    if (!pending_ || !ReplyFits<Pair>(*pending_, P::KindOf(reply))) return false;
    pending_.reset();
    if constexpr (P::kVersionField) reply.schema_version = P::kSchemaVersion;
    return socket_.Send(EncodeRoot<P>(encoder_, reply));
  }

  [[nodiscard]] const std::vector<std::string> &violations() const noexcept { return violations_; }

 private:
  Socket socket_;
  FrameReader<Q> reader_;
  link::Encoder encoder_;
  std::optional<typename Q::Kind> pending_;
  std::vector<std::string> violations_;
};

/// P1 and M1 (p1.fbs, p1_reply.fbs): a Hello each way, then requests and
/// their replies in request order. P1 is one persistent connection from the
/// Manager (OD-470 (aw) N8): every request carries its request_id {slot,
/// generation} (OD-470 (bd) 95), which its reply echoes beside
/// status_sequence. M1 keeps one request per connection with the same frames
/// and no request_id.
enum class P1Transport { kP1, kM1 };

namespace p1_detail {
/// Whether the schema gives `command` the reply value `answer` (a refusal
/// has none).
[[nodiscard]] inline bool AnswerFits(link::P1Command command, link::P1Answer answer) {
  if (answer == link::P1Answer::NONE) return true;
  for (const auto &row : links::P1::kRows)
    if (row.command == command && row.answer == answer) return true;
  return false;
}
struct Open {
  link::P1Command command;
  bool has_id;
  std::uint8_t slot;
  std::uint64_t generation;
};
}  // namespace p1_detail

/// Stands in for the client: the Manager on P1, Headless on M1.
class P1Client {
  using Q = links::P1RequestRoot;
  using P = links::P1ReplyRoot;

 public:
  P1Client(Socket socket, P1Transport transport)
      : socket_(std::move(socket)), transport_(transport), reader_(P::kBytes),
        encoder_(Q::kBytes, Q::kOffsets, Q::kReservedUpFront) {}

  bool Hello(std::string_view application_start_id) {
    const link::HelloIn hello{transport_ == P1Transport::kP1 ? link::Role::manager : link::Role::headless,
                              application_start_id, Q::kSchemaVersion};
    return socket_.Send(EncodeFrame<Q>(encoder_, Q::kHelloKind, &hello));
  }

  /// Sends one request: on P1 with `id` (its relay slot and generation), on
  /// M1 without one.
  template <class Value>
  bool Send(link::P1Command command, const Value &value, const link::P1RequestIdIn *id = nullptr) {
    if (transport_ == P1Transport::kM1 && sent_any_) violations_.push_back("a second request on one M1 connection");
    sent_any_ = true;
    link::P1RequestFrameIn frame{};
    frame.request_id = id;
    frame.request = link::UnionIn<link::P1Command>{command, &value};
    if (!socket_.Send(EncodeFrame<Q>(encoder_, link::P1RequestMessage::request, &frame))) {
      violations_.push_back("the request could not be sent");
      return false;
    }
    open_.push_back({command, id != nullptr, id != nullptr ? id->slot : std::uint8_t{0},
                     id != nullptr ? id->generation : 0U});
    return true;
  }

  /// The reply to the oldest unanswered request (valid until the next call),
  /// or nullptr (recorded). The server's first frame is its Hello, checked here.
  const link::P1ReplyFrame *NextReply() {
    const auto *frame = reader_.Next(socket_, violations_);
    if (frame != nullptr && !peer_hello_) {
      peer_hello_ = true;
      CheckHello<P>(*frame, transport_ == P1Transport::kP1 ? link::Role::program_runner : link::Role::manager,
                    violations_);
      frame = reader_.Next(socket_, violations_);
    }
    if (frame == nullptr) return nullptr;
    const auto *reply = frame->message_as_reply();
    if (reply == nullptr) {
      violations_.push_back("a frame that is no reply");
      return nullptr;
    }
    if (open_.empty()) {
      violations_.push_back("a reply to no request");
      return reply;
    }
    const p1_detail::Open request = open_.front();
    open_.pop_front();
    const auto *id = reply->request_id();
    if (request.has_id && (id == nullptr || id->slot() != request.slot || id->generation() != request.generation))
      violations_.push_back("a reply that does not echo its request's request_id");
    if (!request.has_id && id != nullptr) violations_.push_back("a reply with a request_id its request had not");
    if (!p1_detail::AnswerFits(request.command, reply->value_type()))
      violations_.push_back("a reply value the schema does not give this request");
    if (reply->ok() ? reply->error() != nullptr : (reply->error() == nullptr || reply->value() != nullptr))
      violations_.push_back("a reply whose ok does not match its value and error");
    return reply;
  }

  /// Sends the request and reads its reply.
  template <class Value>
  const link::P1ReplyFrame *Call(link::P1Command command, const Value &value,
                                 const link::P1RequestIdIn *id = nullptr) {
    return Send(command, value, id) ? NextReply() : nullptr;
  }

  [[nodiscard]] const std::vector<std::string> &violations() const noexcept { return violations_; }

 private:
  Socket socket_;
  P1Transport transport_;
  FrameReader<P> reader_;
  link::Encoder encoder_;
  std::deque<p1_detail::Open> open_;
  bool sent_any_{false};
  bool peer_hello_{false};
  std::vector<std::string> violations_;
};

/// Stands in for the server: the engine on P1, the Manager on M1. Answers
/// each request once, in request order, with an answer the schema gives it
/// or a refusal, echoing its request_id beside `status_sequence`.
class P1Server {
  using Q = links::P1RequestRoot;
  using P = links::P1ReplyRoot;

 public:
  P1Server(Socket socket, P1Transport transport)
      : socket_(std::move(socket)), transport_(transport), reader_(Q::kBytes),
        encoder_(P::kBytes, P::kOffsets, P::kReservedUpFront) {}

  bool Hello(std::string_view application_start_id) {
    const link::HelloIn hello{transport_ == P1Transport::kP1 ? link::Role::program_runner : link::Role::manager,
                              application_start_id, P::kSchemaVersion};
    return socket_.Send(EncodeFrame<P>(encoder_, P::kHelloKind, &hello));
  }

  /// The next request (valid until the next call), or nullptr (recorded).
  /// The client's first frame is its Hello, checked here.
  const link::P1RequestFrame *NextRequest() {
    const auto *frame = reader_.Next(socket_, violations_);
    if (frame != nullptr && !peer_hello_) {
      peer_hello_ = true;
      CheckHello<Q>(*frame, transport_ == P1Transport::kP1 ? link::Role::manager : link::Role::headless,
                    violations_);
      frame = reader_.Next(socket_, violations_);
    }
    if (frame == nullptr) return nullptr;
    const auto *request = frame->message_as_request();
    if (request == nullptr) {
      violations_.push_back("a frame that is no request");
      return nullptr;
    }
    const auto *id = request->request_id();
    if (transport_ == P1Transport::kP1 && id == nullptr) violations_.push_back("a P1 request without its request_id");
    if (transport_ == P1Transport::kM1) {
      if (id != nullptr) violations_.push_back("an M1 request with a request_id");
      if (received_any_) violations_.push_back("a second request on one M1 connection");
    }
    received_any_ = true;
    open_.push_back({request->request_type(), id != nullptr, id != nullptr ? id->slot() : std::uint8_t{0},
                     id != nullptr ? id->generation() : 0U});
    return request;
  }

  /// The oldest open request's reply: `answer` (one the schema gives it);
  /// false, and nothing sent, otherwise.
  template <class Value>
  bool Reply(link::P1Answer answer, const Value &value, std::uint64_t status_sequence) {
    if (open_.empty() || answer == link::P1Answer::NONE || !p1_detail::AnswerFits(open_.front().command, answer))
      return false;
    link::P1ReplyFrameIn frame{};
    frame.ok = true;
    frame.value = link::UnionIn<link::P1Answer>{answer, &value};
    return Send(frame, status_sequence);
  }

  /// The oldest open request's reply: a typed refusal of `code` (its own
  /// arm, no members) with `reason` when given.
  bool Refuse(std::string_view code, std::optional<link::ErrorReason> reason, std::string_view producer,
              std::uint64_t status_sequence) {
    if (open_.empty()) return false;
    link::P1ReplyFrameIn frame{};
    frame.ok = false;
    const auto error = engine_link::CodeError(code, reason, producer);
    return Send(frame, status_sequence, &error);
  }

  [[nodiscard]] const std::vector<std::string> &violations() const noexcept { return violations_; }

 private:
  bool Send(link::P1ReplyFrameIn &frame, std::uint64_t status_sequence,
            const link::LinkErrorIn *error = nullptr) {
    const p1_detail::Open request = open_.front();
    open_.pop_front();
    const link::P1RequestIdIn id{request.slot, request.generation};
    frame.request_id = request.has_id ? &id : nullptr;
    frame.status_sequence = status_sequence;
    if (error != nullptr)
      return socket_.Send(EncodeRefusalFrame<P>(encoder_, link::P1ReplyMessage::reply, frame, *error));
    return socket_.Send(EncodeFrame<P>(encoder_, link::P1ReplyMessage::reply, &frame));
  }

  Socket socket_;
  P1Transport transport_;
  FrameReader<Q> reader_;
  link::Encoder encoder_;
  std::deque<p1_detail::Open> open_;
  bool received_any_{false};
  bool peer_hello_{false};
  std::vector<std::string> violations_;
};

}  // namespace manyforge::contract
