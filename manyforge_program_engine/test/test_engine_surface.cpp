// P2's engine side (engine_surface.hpp StatusPort; OD-470 (w), (bd)): the
// Manager's Hello first, the engine's Hello, then the snapshot (sequence 1)
// and each publication point's delta; a malformed frame is refused with an
// error frame; a lost connection latches manager_connection_lost; the
// socket buffer is the only buffer. Real SEQPACKET sockets, no sleep.

#include "cycle_rig_support.hpp"

#include "manyforge_program_engine/engine_surface.hpp"

#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/p2_generated.h>
#include <manyforge_private_stream/packet_framing.hpp>

#include <gtest/gtest.h>

#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

namespace catalog = link::catalog;
namespace ps = manyforge::private_stream;

constexpr std::string_view kStart = "00000000000000c3";

class FakeLatch final : public PublicationFaultLatch {
 public:
  std::optional<std::string> LatchPublicationFault(const TypedError &) override { return std::nullopt; }
  bool ClearPublicationFault(std::string_view) override { return false; }
  void LatchLinkFault(const LinkId link, const TypedError &) override {
    codes.emplace_back(LinkConnectionLostCode(link));
  }
  std::vector<std::string> codes;
};

/// The gateway's bound socket in a private temp directory.
class Listener {
 public:
  Listener() {
    std::string pattern = (std::filesystem::temp_directory_path() / "mf-p2-XXXXXX").string();
    if (::mkdtemp(pattern.data()) == nullptr)
      throw std::runtime_error("mkdtemp failed");
    directory_ = pattern;
    path_ = directory_ + "/program-status.sock";
    fd_ = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    const sockaddr_un address = Address();
    if (fd_ < 0 || ::bind(fd_, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0 ||
        ::listen(fd_, 8) != 0)
      throw std::runtime_error(std::string("listen failed: ") + std::strerror(errno));
  }
  ~Listener() {
    static_cast<void>(::close(fd_));
    static_cast<void>(::unlink(path_.c_str()));
    static_cast<void>(::rmdir(directory_.c_str()));
  }
  Listener(const Listener &) = delete;
  Listener &operator=(const Listener &) = delete;

  [[nodiscard]] int fd() const noexcept { return fd_; }
  [[nodiscard]] int Connect() const {
    const int client = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    const sockaddr_un address = Address();
    if (client < 0 || ::connect(client, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0)
      throw std::runtime_error(std::string("connect failed: ") + std::strerror(errno));
    return client;
  }

 private:
  [[nodiscard]] sockaddr_un Address() const {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path_.c_str(), path_.size() + 1U);
    return address;
  }
  std::string directory_;
  std::string path_;
  int fd_{-1};
};

std::vector<std::uint8_t> HelloBytes(const link::Role role = link::Role::manager,
                                     const std::uint32_t version = catalog::kP2FrameSchemaVersion) {
  flatbuffers::FlatBufferBuilder fbb;
  const auto start = fbb.CreateString(std::string(kStart));
  const auto hello = link::CreateHello(fbb, role, start, version);
  link::FinishP2FrameBuffer(fbb, link::CreateP2Frame(fbb, link::P2Message::hello, hello.Union()));
  return {fbb.GetBufferPointer(), fbb.GetBufferPointer() + fbb.GetSize()};
}

struct Rig {
  Rig() : status(listener.fd(), cycle.engine.loop, latch, std::string(kStart), cycle.engine.log) {
    status.Attach(cycle.owner);
  }
  ~Rig() {
    for (const int client : clients)
      static_cast<void>(::close(client));
  }

  /// Serves every ready source of the loop's epoll set until none is ready.
  void Pump() {
    std::array<epoll_event, 8> ready{};
    for (int round = 0; round < 10000; ++round) {
      const int count = ::epoll_wait(cycle.engine.loop.epoll_fd(), ready.data(), static_cast<int>(ready.size()), 0);
      if (count <= 0)
        return;
      for (int i = 0; i < count; ++i) {
        auto *source = static_cast<LoopSource *>(ready[static_cast<std::size_t>(i)].data.ptr);
        if (source != nullptr)
          source->OnReadable(cycle.engine.loop);
      }
    }
    ADD_FAILURE() << "the loop's sources did not settle";
  }

  int Connect() {
    clients.push_back(listener.Connect());
    Pump();
    return clients.back();
  }
  /// Sends `bytes` as one message in one last-marked packet.
  void Send(const int client, const std::vector<std::uint8_t> &bytes) {
    std::vector<std::uint8_t> packet{static_cast<std::uint8_t>(ps::kLastPacket)};
    packet.insert(packet.end(), bytes.begin(), bytes.end());
    ASSERT_EQ(::send(client, packet.data(), packet.size(), MSG_NOSIGNAL), static_cast<ssize_t>(packet.size()));
    Pump();
  }
  int Greet() {
    const int client = Connect();
    Send(client, HelloBytes());
    return client;
  }

  /// The next whole message on `client` (never waits); nullptr when none.
  const link::P2Frame *Next(const int client) {
    message.clear();
    std::vector<std::uint8_t> packet(1U << 20U);
    for (;;) {
      const auto size = ::recv(client, packet.data(), packet.size(), MSG_DONTWAIT);
      if (size <= 0)
        return nullptr;
      const auto marker = static_cast<char>(packet[0]);
      EXPECT_TRUE(marker == ps::kMorePacket || marker == ps::kLastPacket);
      message.insert(message.end(), packet.begin() + 1, packet.begin() + size);
      if (marker != ps::kMorePacket)
        break;
    }
    flatbuffers::Verifier verifier(message.data(), message.size());
    EXPECT_TRUE(link::VerifyP2FrameBuffer(verifier));
    return link::GetP2Frame(message.data());
  }
  /// True when `client`'s connection has ended (after what it holds).
  static bool Ended(const int client) {
    std::array<std::uint8_t, 64> byte{};
    return ::recv(client, byte.data(), byte.size(), MSG_DONTWAIT) == 0;
  }
  /// The code of the error frame `client` holds next.
  std::string ErrorCode(const int client) {
    const link::P2Frame *frame = Next(client);
    if (frame == nullptr || frame->message_as_error() == nullptr)
      return "no error frame";
    return frame->message_as_error()->error()->code()->str();
  }

  CycleRig cycle;
  Listener listener;
  FakeLatch latch;
  StatusPort status;
  std::vector<int> clients;
  std::vector<std::uint8_t> message;
};

TEST(StatusPort, TheManagersHelloFirstThenTheEnginesHelloAndTheSnapshotAtSequenceOne) {
  Rig rig;
  // Nothing to publish before a greeted Manager.
  EXPECT_FALSE(rig.status.Prepare().has_value());
  const int client = rig.Connect();
  EXPECT_EQ(rig.Next(client), nullptr) << "the engine spoke before the Manager's hello";
  rig.Send(client, HelloBytes());
  const link::P2Frame *hello = rig.Next(client);
  ASSERT_NE(hello, nullptr);
  ASSERT_NE(hello->message_as_hello(), nullptr);
  EXPECT_EQ(hello->message_as_hello()->role(), link::Role::program_runner);
  EXPECT_EQ(hello->message_as_hello()->application_start_id()->str(), kStart);
  EXPECT_EQ(hello->message_as_hello()->schema_version(), catalog::kP2FrameSchemaVersion);
  const link::P2Frame *snapshot = rig.Next(client);
  ASSERT_NE(snapshot, nullptr);
  ASSERT_NE(snapshot->message_as_snapshot(), nullptr);
  EXPECT_EQ(snapshot->message_as_snapshot()->sequence(), 1U);
  EXPECT_EQ(rig.status.last_sent(), 1U);
  EXPECT_TRUE(rig.latch.codes.empty());
}

TEST(StatusPort, APublicationPointsDeltaContinuesTheSequence) {
  Rig rig;
  const int client = rig.Greet();
  ASSERT_NE(rig.Next(client), nullptr);  // hello
  ASSERT_NE(rig.Next(client), nullptr);  // snapshot
  EXPECT_FALSE(rig.status.Prepare().has_value()) << "no change, no delta";
  // F19 changes the cycle section (its reset position availability). The
  // rig's cycle owner publishes to its own audit, so this port is called here
  // as the cycle owner calls its StatusPublisher.
  rig.cycle.Capability(true);
  const auto change = rig.status.Prepare();
  ASSERT_TRUE(change.has_value());
  rig.status.Publish();
  const link::P2Frame *delta = rig.Next(client);
  ASSERT_NE(delta, nullptr);
  ASSERT_NE(delta->message_as_delta(), nullptr);
  EXPECT_EQ(delta->message_as_delta()->sequence(), 2U);
  // A cycle change: sent at once, critical (OD-467 (f)).
  EXPECT_EQ(*change, StatusChange::kTransition);
  EXPECT_EQ(delta->message_as_delta()->event_class(), link::P2EventClass::critical);
  EXPECT_EQ(rig.status.last_sent(), 2U);
  EXPECT_FALSE(rig.status.Prepare().has_value()) << "a delta left a difference behind";
}

TEST(StatusPort, AFirstFrameThatIsNotTheManagersHelloIsRefusedAndEndsTheLink) {
  Rig rig;
  const int client = rig.Connect();
  rig.Send(client, HelloBytes(link::Role::program_runner));
  EXPECT_EQ(rig.ErrorCode(client), "program_engine_request_invalid");
  EXPECT_TRUE(Rig::Ended(client));
  EXPECT_EQ(rig.latch.codes, (std::vector<std::string>{"manager_connection_lost"}));
}

TEST(StatusPort, AnotherSchemaVersionIsRefusedTyped) {
  Rig rig;
  const int client = rig.Connect();
  rig.Send(client, HelloBytes(link::Role::manager, catalog::kP2FrameSchemaVersion + 1U));
  EXPECT_EQ(rig.ErrorCode(client), "link_schema_version_mismatch");
  EXPECT_TRUE(Rig::Ended(client));
}

TEST(StatusPort, BytesThatDoNotVerifyAndAFrameAfterTheHelloAreRefused) {
  Rig rig;
  const int bad = rig.Connect();
  rig.Send(bad, std::vector<std::uint8_t>{1U, 2U, 3U});
  EXPECT_EQ(rig.ErrorCode(bad), "program_engine_request_invalid");
  EXPECT_TRUE(Rig::Ended(bad));

  const int client = rig.Greet();
  ASSERT_NE(rig.Next(client), nullptr);
  ASSERT_NE(rig.Next(client), nullptr);
  rig.Send(client, HelloBytes());
  EXPECT_EQ(rig.ErrorCode(client), "program_engine_request_invalid");
  EXPECT_TRUE(Rig::Ended(client));
}

TEST(StatusPort, ASecondConnectionIsClosedAndTheFirstKept) {
  Rig rig;
  const int first = rig.Greet();
  ASSERT_NE(rig.Next(first), nullptr);
  ASSERT_NE(rig.Next(first), nullptr);
  const int second = rig.Connect();
  EXPECT_TRUE(Rig::Ended(second));
  EXPECT_FALSE(Rig::Ended(first));
  EXPECT_TRUE(rig.latch.codes.empty());
}

TEST(StatusPort, TheManagersCloseLatchesTheLinkFaultAndCloseHereDoesNot) {
  {
    Rig rig;
    const int client = rig.Greet();
    ASSERT_NE(rig.Next(client), nullptr);
    ASSERT_NE(rig.Next(client), nullptr);
    static_cast<void>(::close(client));
    rig.clients.clear();
    rig.Pump();
    EXPECT_EQ(rig.latch.codes, (std::vector<std::string>{"manager_connection_lost"}));
  }
  {
    Rig rig;
    const int client = rig.Greet();
    ASSERT_NE(rig.Next(client), nullptr);
    ASSERT_NE(rig.Next(client), nullptr);
    rig.status.Close();
    EXPECT_TRUE(rig.latch.codes.empty());
    static_cast<void>(rig.Next(client));
    EXPECT_TRUE(Rig::Ended(client));
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test
