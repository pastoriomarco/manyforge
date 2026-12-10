// The owner link of the gateway core: the pinned run root, the execution
// host's frame codec (ExecutionCommand / ExecutionReply through the schema's
// generated reader and writer, OD-470 (b), (s), (br)) and the one
// request/reply exchange over same-user Unix SEQPACKET, one request per
// connection (the host: one typed packet each way; the Manager: canonical
// JSON in marked packets). The transport behaviour is the one of the Python
// clients it replaced (`private_transport.PinnedRunRoot`,
// `execution._exchange_on`, `manager._exchange`,
// `manager_scene_runtime._exchange` for the peer check).

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "manyforge_headless/gateway_core.hpp"

#include <manyforge_link_schema/execution_command_generated.h>
#include <manyforge_link_schema/execution_reply_generated.h>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/packet_framing.hpp>

#include <flatbuffers/flatbuffers.h>

namespace manyforge::headless::gateway {

namespace ci = manyforge::content_identity;

GatewayError::GatewayError(std::string code, std::string message,
                           CanonicalValue::Object details,
                           std::string producer)
    : std::runtime_error(std::move(message)),
      code_(std::move(code)),
      details_(std::move(details)),
      producer_(std::move(producer)) {}

namespace {

/// Closes one descriptor at scope end.
class UniqueFd {
 public:
  explicit UniqueFd(int fd = -1) noexcept : fd_(fd) {}
  ~UniqueFd() {
    if (fd_ >= 0) ::close(fd_);
  }
  UniqueFd(UniqueFd &&other) noexcept : fd_(other.release()) {}
  UniqueFd(const UniqueFd &) = delete;
  UniqueFd &operator=(const UniqueFd &) = delete;
  UniqueFd &operator=(UniqueFd &&) = delete;
  [[nodiscard]] int get() const noexcept { return fd_; }
  [[nodiscard]] int release() noexcept { return std::exchange(fd_, -1); }

 private:
  int fd_;
};

std::string ErrnoText(std::string_view operation, int error) {
  return std::string(operation) + ": [Errno " + std::to_string(error) + "] " +
         std::strerror(error);
}

bool SafeDirectory(const struct stat &metadata) {
  constexpr mode_t kRequired = S_IRUSR | S_IWUSR | S_IXUSR;
  return S_ISDIR(metadata.st_mode) && metadata.st_uid == ::geteuid() &&
         (metadata.st_mode & (S_IWGRP | S_IWOTH)) == 0 &&
         (metadata.st_mode & kRequired) == kRequired;
}

bool SameIdentity(const struct stat &metadata, std::uint64_t device,
                  std::uint64_t inode) {
  return static_cast<std::uint64_t>(metadata.st_dev) == device &&
         static_cast<std::uint64_t>(metadata.st_ino) == inode;
}

/// `Path(path)` of the Python client: no trailing separator.
std::string PlainPath(const std::filesystem::path &path) {
  std::string text = path.lexically_normal().string();
  while (text.size() > 1U && text.back() == '/') text.pop_back();
  return text;
}

struct OpenedRoot {
  UniqueFd descriptor;
  std::uint64_t device{0};
  std::uint64_t inode{0};
};

/// One checked open of the run root (`PinnedRunRoot._open`). `expected`
/// (device, inode) is the pinned identity, or null at pinning.
OpenedRoot OpenRoot(const std::string &path, const std::string &code,
                    const std::pair<std::uint64_t, std::uint64_t> *expected) {
  struct stat before {};
  if (::lstat(path.c_str(), &before) != 0)
    throw GatewayError(code, "private run root is unavailable: " +
                                 ErrnoText("lstat", errno));
  std::unique_ptr<char, decltype(&std::free)> canonical(
      ::realpath(path.c_str(), nullptr), &std::free);
  if (!canonical)
    throw GatewayError(code, "private run root is unavailable: " +
                                 ErrnoText("realpath", errno));
  OpenedRoot opened{UniqueFd(::open(
      path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW))};
  if (opened.descriptor.get() < 0)
    throw GatewayError(code, "private run root is unavailable: " +
                                 ErrnoText("open", errno));
  struct stat descriptor_metadata {};
  struct stat after {};
  if (::fstat(opened.descriptor.get(), &descriptor_metadata) != 0 ||
      ::lstat(path.c_str(), &after) != 0)
    throw GatewayError(code, "private run root changed while opening: " +
                                 ErrnoText("stat", errno));
  opened.device = static_cast<std::uint64_t>(before.st_dev);
  opened.inode = static_cast<std::uint64_t>(before.st_ino);
  const bool safe =
      !path.empty() && path.front() == '/' && path == canonical.get() &&
      SafeDirectory(before) && SafeDirectory(descriptor_metadata) &&
      SafeDirectory(after) &&
      SameIdentity(descriptor_metadata, opened.device, opened.inode) &&
      SameIdentity(after, opened.device, opened.inode) &&
      (expected == nullptr ||
       (expected->first == opened.device && expected->second == opened.inode));
  if (!safe)
    throw GatewayError(code, "private run root is unsafe or was replaced");
  return opened;
}

timeval ToTimeval(std::chrono::nanoseconds remaining) {
  if (remaining < std::chrono::microseconds(1))
    remaining = std::chrono::microseconds(1);
  const auto seconds =
      std::chrono::duration_cast<std::chrono::seconds>(remaining);
  const auto micros =
      std::chrono::duration_cast<std::chrono::microseconds>(remaining - seconds);
  return timeval{static_cast<time_t>(seconds.count()),
                 static_cast<suseconds_t>(micros.count())};
}

struct ProtocolFacts {
  std::size_t maximum_response;
  int receive_buffer;
  const char *invalid;
  const char *oversized;
  const char *transport_failure;
  const char *unavailable;
  const char *response_invalid;
};

const ProtocolFacts &Facts(OwnerProtocol protocol) {
  static const ProtocolFacts host{
      kMaximumExecutionResponseBytes,
      static_cast<int>(kMaximumExecutionResponseBytes),
      "execution_command_invalid",
      "execution_command_oversized",
      "execution_command_transport_failure",
      "execution_owner_unavailable",
      "execution_command_response_invalid"};
  static const ProtocolFacts manager{
      kMaximumManagerResponseBytes,
      static_cast<int>(kMaximumManagerResponseBytes),
      "manager_command_invalid",
      "manager_command_oversized",
      "manager_command_transport_failure",
      "manager_command_unavailable",
      "manager_command_response_invalid"};
  return protocol == OwnerProtocol::kExecutionHost ? host : manager;
}

}  // namespace

std::string EncodeExecutionCommand(CanonicalValue command) {
  namespace sj = link::schema_json;
  const auto *version =
      command.is_object() ? command.find_object_member("api_version") : nullptr;
  if (version == nullptr || !version->is_string() ||
      version->as_string() != kExecutionCommandApiVersion)
    throw GatewayError("execution_command_invalid",
                       "execution command version is unsupported");
  // The JSON form names the version as `api_version`; the frame carries the
  // link's schema version instead (OD-470 (j)): that one member is rewritten
  // in place, the others are moved, never copied (C2: Stop takes this path).
  auto members = std::move(command).take_object();
  for (auto &member : members)
    if (member.first == "api_version") {
      member.first = "schema_version";
      member.second = CanonicalValue(
          static_cast<double>(link::catalog::kExecutionCommandSchemaVersion));
      break;
    }
  static const int table = sj::TableIndex("ExecutionCommand");
  flatbuffers::FlatBufferBuilder builder;
  try {
    const auto root =
        sj::FromCanonicalValue(builder, table, CanonicalValue(std::move(members)));
    builder.Finish(root, link::ExecutionCommandIdentifier());
  } catch (const sj::SchemaJsonError &error) {
    throw GatewayError("execution_command_invalid",
                       std::string("execution command does not match its schema: ") +
                           error.what());
  }
  if (builder.GetSize() > kMaximumExecutionPacketBytes)
    throw GatewayError("execution_command_oversized",
                       "execution command exceeds its byte bound");
  return {reinterpret_cast<const char *>(builder.GetBufferPointer()),
          builder.GetSize()};
}

CanonicalValue DecodeExecutionReply(const std::string_view frame) {
  namespace sj = link::schema_json;
  const auto *bytes = reinterpret_cast<const std::uint8_t *>(frame.data());
  flatbuffers::Verifier::Options options;
  options.max_depth = link::catalog::kExecutionReplyVerifierMaxDepth;
  options.max_tables = link::catalog::kExecutionReplyVerifierMaxTables;
  flatbuffers::Verifier verifier(bytes, frame.size(), options);
  if (!link::VerifyExecutionReplyBuffer(verifier))
    throw GatewayError("execution_command_response_invalid",
                       "execution response does not match its schema");
  const auto *reply = link::GetExecutionReply(bytes);
  // One reply per connection: every reply is the link's first frame (C22).
  if (reply->schema_version() != link::catalog::kExecutionReplySchemaVersion)
    throw GatewayError("link_schema_version_mismatch",
                       "execution response schema version " +
                           std::to_string(reply->schema_version()) +
                           " is not " +
                           std::to_string(link::catalog::kExecutionReplySchemaVersion));
  static const int table = sj::TableIndex("ExecutionReply");
  CanonicalValue json;
  try {
    json = sj::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(reply), table);
  } catch (const sj::SchemaJsonError &error) {
    throw GatewayError("execution_command_response_invalid",
                       std::string("execution response does not match its schema: ") +
                           error.what());
  }
  // Today's JSON form has no schema version (OD-470 (j): the frame's only);
  // the other members are moved, never copied.
  auto members = std::move(json).take_object();
  std::erase_if(members, [](const auto &member) { return member.first == "schema_version"; });
  return CanonicalValue(std::move(members));
}

PinnedRunRoot::PinnedRunRoot(std::filesystem::path path,
                             std::string unavailable_code)
    : path_(std::move(path)), unavailable_code_(std::move(unavailable_code)) {
  const auto opened = OpenRoot(PlainPath(path_), unavailable_code_, nullptr);
  device_ = opened.device;
  inode_ = opened.inode;
}

int PinnedRunRoot::Connect(std::string_view leaf,
                           std::chrono::milliseconds connect_limit,
                           int receive_buffer_bytes) const {
  if (leaf.empty() || leaf == "." || leaf == ".." ||
      leaf.find('/') != std::string_view::npos ||
      leaf.find('\\') != std::string_view::npos ||
      leaf.find('\0') != std::string_view::npos)
    throw GatewayError(unavailable_code_, "private socket filename is invalid");
  const std::string leaf_text(leaf);
  const std::pair<std::uint64_t, std::uint64_t> identity{device_, inode_};
  const std::string root_path = PlainPath(path_);
  const auto root = OpenRoot(root_path, unavailable_code_, &identity);

  struct stat metadata {};
  if (::fstatat(root.descriptor.get(), leaf_text.c_str(), &metadata,
                AT_SYMLINK_NOFOLLOW) != 0)
    throw GatewayError(unavailable_code_, "private socket is unavailable: " +
                                              ErrnoText("stat", errno));
  if (!S_ISSOCK(metadata.st_mode) || metadata.st_uid != ::geteuid() ||
      metadata.st_nlink != 1 || (metadata.st_mode & 07777) != 0600)
    throw GatewayError(unavailable_code_,
                       "private endpoint is not the exact same-user socket");

  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  const std::string target = "/proc/self/fd/" +
                             std::to_string(root.descriptor.get()) + "/" +
                             leaf_text;
  if (target.size() >= sizeof(address.sun_path))
    throw GatewayError(unavailable_code_, "private socket filename is invalid");
  std::memcpy(address.sun_path, target.c_str(), target.size() + 1U);

  const auto failed = [this](std::string_view operation, int error) {
    return GatewayError(unavailable_code_,
                        "native transport failed: " + ErrnoText(operation, error));
  };
  UniqueFd client(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
  if (client.get() < 0) throw failed("socket", errno);
  if (receive_buffer_bytes > 0 &&
      ::setsockopt(client.get(), SOL_SOCKET, SO_RCVBUF, &receive_buffer_bytes,
                   sizeof(receive_buffer_bytes)) != 0)
    throw failed("setsockopt", errno);

  // Only the connect is limited: a blocking Unix connect waits for room in
  // the listener's backlog for at most SO_SNDTIMEO. Send and receive then
  // have no limit (OD-214).
  const auto deadline = std::chrono::steady_clock::now() + connect_limit;
  for (;;) {
    const timeval limit = ToTimeval(deadline - std::chrono::steady_clock::now());
    if (::setsockopt(client.get(), SOL_SOCKET, SO_SNDTIMEO, &limit,
                     sizeof(limit)) != 0)
      throw failed("setsockopt", errno);
    if (::connect(client.get(), reinterpret_cast<const sockaddr *>(&address),
                  sizeof(address)) == 0 ||
        errno == EISCONN)
      break;
    if (errno == EINTR && std::chrono::steady_clock::now() < deadline) continue;
    throw failed("connect", errno == EINTR ? ETIMEDOUT : errno);
  }
  const timeval unlimited{0, 0};
  if (::setsockopt(client.get(), SOL_SOCKET, SO_SNDTIMEO, &unlimited,
                   sizeof(unlimited)) != 0)
    throw failed("setsockopt", errno);

  // The directory was used for the connect only; it must still be the
  // pinned one (`PinnedRunRoot._open` after use).
  struct stat final_metadata {};
  if (::lstat(root_path.c_str(), &final_metadata) != 0 ||
      !SafeDirectory(final_metadata) ||
      !SameIdentity(final_metadata, device_, inode_))
    throw GatewayError(unavailable_code_, "private run root changed during use");

  ucred credentials{};
  socklen_t length = sizeof(credentials);
  if (::getsockopt(client.get(), SOL_SOCKET, SO_PEERCRED, &credentials,
                   &length) != 0)
    throw failed("getsockopt(SO_PEERCRED)", errno);
  if (credentials.uid != ::geteuid())
    throw GatewayError(unavailable_code_,
                       "native transport failed: peer is not owned by the "
                       "current user");
  return client.release();
}

namespace {

/// One Manager reply (S1.10): one or more marked packets up to
/// kMaximumManagerMessageBytes; then the envelope checks.
template <typename Ended>
CanonicalValue ReceiveManagerReply(const int client, const ProtocolFacts &facts,
                                   const std::string_view response_version,
                                   const std::optional<std::chrono::milliseconds> limit,
                                   const Ended &ended) {
  std::string reply;
  bool over = false;
  const private_stream::Deadline deadline =
      limit.has_value()
          ? private_stream::Deadline(private_stream::FramingClock::now() + *limit)
          : std::nullopt;
  // C21: an owner that closes with this request unread resets the
  // connection, and that reset is reported before the packets it sent
  // first (its typed answer, e.g. `manager_command_lane_busy`). After the
  // reset only those buffered packets are read, without waiting, through
  // the last one or the end; none leaves the reset as the failure.
  auto read = private_stream::PacketRead::kFailed;
  int failure = 0;
  bool reset = false;
  for (bool started = false;;) {
    read = private_stream::ReadPacket(
        client, -1, reply, kMaximumManagerMessageBytes, over,
        reset ? private_stream::Deadline(private_stream::FramingClock::now()) : deadline,
        &failure);
    if (read == private_stream::PacketRead::kFailed && failure == ECONNRESET && !reset) {
      reset = true;
      continue;
    }
    if (read == private_stream::PacketRead::kEnd && started)
      read = private_stream::PacketRead::kTruncated;
    if (read != private_stream::PacketRead::kMore) break;
    started = true;
  }
  if (reset && read == private_stream::PacketRead::kEnd) {
    read = private_stream::PacketRead::kFailed;
    failure = ECONNRESET;
  }
  switch (read) {
    case private_stream::PacketRead::kLast:
      break;
    case private_stream::PacketRead::kEnd:
      // The Manager closed the connection before answering (it exited or is
      // stopping); the command's outcome is unknown.
      throw GatewayError(facts.unavailable,
                         "Manager closed the connection before answering");
    case private_stream::PacketRead::kTimedOut:
      throw ended("recvmsg", reset ? ECONNRESET : EAGAIN);
    case private_stream::PacketRead::kTruncated:
    case private_stream::PacketRead::kMore:
    case private_stream::PacketRead::kStopped:
    case private_stream::PacketRead::kFailed:
      throw ended("recvmsg", failure != 0 ? failure : EPIPE);
  }
  if (over)
    throw GatewayError(facts.response_invalid,
                       "Manager command response is oversized");
  const std::string label("Manager command response");
  CanonicalValue response;
  try {
    ci::CanonicalJsonParseLimits limits;
    limits.maximum_bytes = kMaximumManagerMessageBytes;
    limits.maximum_depth = ci::kMaximumCanonicalJsonDepth;
    response = ci::parse_canonical_json(reply, limits);
  } catch (const ci::CanonicalValueError &error) {
    throw GatewayError(facts.response_invalid,
                       label + " is not canonical JSON: " + error.what());
  }
  if (!response.is_object())
    throw GatewayError(facts.response_invalid, label + " root must be an object");
  const auto *version = response.find_object_member("api_version");
  if (version == nullptr || !version->is_string() ||
      version->as_string() != response_version)
    throw GatewayError(facts.response_invalid, label + " version is unsupported");
  const auto *ok = response.find_object_member("ok");
  if (ok == nullptr || !ok->is_bool())
    throw GatewayError(facts.response_invalid, label + " has no boolean result");
  return response;
}

}  // namespace

CanonicalValue Exchange(const PinnedRunRoot &root, std::string_view leaf,
                        OwnerProtocol protocol,
                        std::string_view response_version,
                        CanonicalValue command,
                        std::chrono::milliseconds connect_limit,
                        const std::optional<std::chrono::milliseconds> limit,
                        const int stop_fd) {
  const auto &facts = Facts(protocol);
  const bool host = protocol == OwnerProtocol::kExecutionHost;
  const std::string encoded =
      host ? EncodeExecutionCommand(std::move(command)) : ci::canonical_json(command);
  // The host's request bound is checked by its encoder.
  if (!host && encoded.size() > kMaximumManagerPacketBytes)
    throw GatewayError(facts.oversized, "Manager command exceeds its byte bound");

  UniqueFd client(root.Connect(
      leaf, limit.has_value() ? std::min(connect_limit, *limit) : connect_limit,
      facts.receive_buffer));
  const auto failed = [&](std::string_view operation, int error) {
    return GatewayError(
        facts.unavailable,
        std::string(host ? "native execution transport failed: "
                         : "Manager command transport failed: ") +
            ErrnoText(operation, error));
  };
  // A send or receive ended by `limit` (EAGAIN) names it in its details
  // (`reason` `limit_expired`), for a caller whose expiry has its own
  // outcome.
  const auto ended = [&](std::string_view operation, int error) {
    auto cause = failed(operation, error);
    if (!limit.has_value() || (error != EAGAIN && error != EWOULDBLOCK))
      return cause;
    return GatewayError(
        cause.code(), cause.what(),
        {{"reason", CanonicalValue(std::string("limit_expired"))}});
  };
  if (limit.has_value()) {
    // The send and the receive each end within `limit` (EAGAIN).
    const timeval each = ToTimeval(*limit);
    if (::setsockopt(client.get(), SOL_SOCKET, SO_SNDTIMEO, &each,
                     sizeof(each)) != 0 ||
        ::setsockopt(client.get(), SOL_SOCKET, SO_RCVTIMEO, &each,
                     sizeof(each)) != 0)
      throw failed("setsockopt", errno);
  }

  ssize_t sent = -1;
  do {
    sent = ::send(client.get(), encoded.data(), encoded.size(), MSG_NOSIGNAL);
  } while (sent < 0 && errno == EINTR);
  // OD-470 (bf) 110, C21: an owner at its client capacity (a host lane:
  // `execution_command_lane_busy`; the Manager: `manager_command_lane_busy`)
  // answers before reading the request and closes, so the send can fail with
  // EPIPE/ECONNRESET while that typed answer waits in this socket: it is read
  // before a transport failure is reported.
  bool send_refused = false;
  if (sent < 0) {
    if (errno != EPIPE && errno != ECONNRESET) throw ended("send", errno);
    send_refused = true;
  }
  const int send_errno = errno;
  if (!send_refused && static_cast<std::size_t>(sent) != encoded.size())
    throw GatewayError(facts.transport_failure,
                       host ? "execution command packet was truncated"
                            : "Manager command packet was truncated");

  // No time limit unless `limit`: the reply, or the owner closing the
  // connection, ends it.
  if (!host) {
    if (!send_refused)
      return ReceiveManagerReply(client.get(), facts, response_version, limit, ended);
    // The Manager closed: only an answer it already sent is read (the read
    // never waits on a closed peer); none is the send's own failure.
    try {
      return ReceiveManagerReply(client.get(), facts, response_version, limit, ended);
    } catch (const GatewayError &error) {
      // No answer there (the end, or the reset that discarded it).
      if (error.code() == facts.unavailable) throw ended("send", send_errno);
      throw;
    }
  }
  if (stop_fd >= 0) {
    // V-M2: the reply, the host's close, or the caller's stop, whichever
    // comes first; and `limit`, when the caller gives one, as for the
    // receive below (C11).
    std::array<pollfd, 2U> waits{{{client.get(), POLLIN, 0}, {stop_fd, POLLIN, 0}}};
    const auto deadline =
        limit.has_value()
            ? std::optional(std::chrono::steady_clock::now() + *limit)
            : std::nullopt;
    int ready = -1;
    do {
      int timeout = -1;
      if (deadline.has_value())
        timeout = static_cast<int>(std::max<std::chrono::milliseconds::rep>(
            0, std::chrono::ceil<std::chrono::milliseconds>(
                   *deadline - std::chrono::steady_clock::now())
                   .count()));
      ready = ::poll(waits.data(), waits.size(), timeout);
    } while (ready < 0 && errno == EINTR);
    if (ready < 0) throw failed("poll", errno);
    if (ready == 0) throw ended("recvmsg", EAGAIN);
    // The stop end signalled or closed (the stopping owner gone).
    if (waits[0].revents == 0 && (waits[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0)
      throw GatewayError("application_stopping",
                         "the application is stopping; ManyForge stopped waiting "
                         "for the execution host's answer, whose outcome is unknown");
  }
  const auto buffer =
      std::make_unique_for_overwrite<char[]>(facts.maximum_response);
  iovec part{buffer.get(), facts.maximum_response};
  msghdr message{};
  message.msg_iov = &part;
  message.msg_iovlen = 1;
  ssize_t received = -1;
  int receive_errno = 0;
  const auto receive = [&](const int flags) {
    do {
      message.msg_flags = 0;
      received = ::recvmsg(client.get(), &message, flags);
    } while (received < 0 && errno == EINTR);
    receive_errno = received < 0 ? errno : 0;
  };
  receive(0);
  // C21: a reset is reported before an answer the host sent first (as for
  // the Manager above); only that buffered answer is read, without
  // waiting. None (the end, or nothing there) leaves the reset.
  if (receive_errno == ECONNRESET) {
    receive(MSG_DONTWAIT);
    if (received == 0 || receive_errno == EAGAIN || receive_errno == EWOULDBLOCK) {
      received = -1;
      receive_errno = ECONNRESET;
    }
  }
  // A refused send with no answer waiting is the send's own failure.
  if (send_refused && received <= 0) throw ended("send", send_errno);
  if (received < 0) throw ended("recvmsg", receive_errno);
  if ((message.msg_flags & MSG_TRUNC) != 0 || received == 0)
    throw GatewayError(facts.response_invalid,
                       "execution response is empty or oversized");
  auto response = DecodeExecutionReply(
      std::string_view(buffer.get(), static_cast<std::size_t>(received)));
  if (response.find_object_member("api_version")->as_string() != response_version)
    throw GatewayError(facts.response_invalid,
                       "execution response version is unsupported");
  return response;
}

}  // namespace manyforge::headless::gateway
