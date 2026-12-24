// The Program engine's records socket P4 and liveness socket P3
// (program_link.hpp, industrial execution S2.5): real sockets in a private
// temporary root. Waits are bounded blocking calls, never sleeps that decide
// an outcome. The liveness cases are the socket half of the runner's kept
// test_liveness.py (the protocol half is the engine's
// test_engine_liveness.cpp).

#include "manyforge_headless/program_link.hpp"

#include "manyforge_headless/gateway_core.hpp"

#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/p4_encode.generated.hpp>

#include <gtest/gtest.h>

#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>

namespace manyforge::headless::gateway {
namespace {

using namespace std::chrono_literals;

class ProgramEngineSocketsTest : public ::testing::Test {
 protected:
  void SetUp() override {
    std::string pattern =
        (std::filesystem::temp_directory_path() / "program-engine-sockets-XXXXXX").string();
    ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
    root_ = std::filesystem::canonical(pattern);
    ASSERT_EQ(::chmod(root_.c_str(), 0700), 0);
  }
  void TearDown() override { std::filesystem::remove_all(root_); }

  [[nodiscard]] ProgramRunnerLink RecordsReader() const {
    return ProgramRunnerLink(root_, 2000ms, kProgramCommandSocketName,
                             kProgramRecordsSocketName);
  }

  std::filesystem::path root_;
};

/// A connected SEQPACKET client of `path` (-1 when the connect failed).
int Connect(const std::filesystem::path &path) {
  const int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, path.c_str(), path.string().size() + 1U);
  if (::connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

/// The next packet within `bound`; nullopt on its end or the bound.
std::optional<std::string> Receive(const int fd, const std::chrono::milliseconds bound) {
  pollfd ready{fd, POLLIN, 0};
  if (::poll(&ready, 1, static_cast<int>(bound.count())) <= 0)
    return std::nullopt;
  std::string packet(64U * 1024U, '\0');
  const auto size = ::recv(fd, packet.data(), packet.size(), 0);
  if (size <= 0)
    return std::nullopt;
  packet.resize(static_cast<std::size_t>(size));
  return packet;
}

/// The engine's Hello as the publisher is given it (its bytes are the
/// engine's; the publisher forwards them unchanged).
const std::string kEngineHello = "the engine's hello";

/// The Manager's P4 Hello (manager_records_reader_internal.hpp Follow).
std::string ManagerHello(const std::uint32_t version = link::catalog::kP4FrameSchemaVersion) {
  link::HelloIn hello;
  hello.role = link::Role::manager;
  hello.application_start_id = "0123456789abcdef";
  hello.schema_version = version;
  link::P4FrameIn root;
  root.message = {link::P4Message::hello, &hello};
  link::Encoder encoder(link::catalog::kP4FrameRequestBytes, link::catalog::kP4FrameRequestOffsets, false);
  encoder.Begin();
  const auto bytes = encoder.Finish(link::Encode(encoder, root), link::P4FrameIdentifier());
  return std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

/// Sends `message` on a raw connection as one last packet (its marker first).
bool SendPacket(const int fd, const std::string &message) {
  const std::string packet = std::string(1U, '\x02') + message;
  return ::send(fd, packet.data(), packet.size(), MSG_NOSIGNAL) ==
         static_cast<ssize_t>(packet.size());
}

/// The error code of a P4 error frame packet (its marker first), else empty.
std::string ErrorCode(const std::optional<std::string> &packet) {
  if (!packet.has_value() || packet->size() < 2U)
    return {};
  const std::string message = packet->substr(1U);
  flatbuffers::Verifier verifier(reinterpret_cast<const std::uint8_t *>(message.data()), message.size());
  if (!link::VerifyP4FrameBuffer(verifier))
    return {};
  const auto *error = link::GetP4Frame(message.data())->message_as_error();
  return error != nullptr ? error->error()->code()->str() : std::string();
}

/// Sends until `publisher` has a subscriber (the acceptor admits it on its
/// own thread); bounded.
bool AwaitSubscribed(const ProgramRecordsPublisher &publisher) {
  for (int i = 0; i < 500; ++i) {
    if (publisher.subscribed())
      return true;
    std::this_thread::sleep_for(10ms);
  }
  return false;
}

// ---------------------------------------------------------------------------
// P4
// ---------------------------------------------------------------------------

TEST_F(ProgramEngineSocketsTest, RecordsReachTheOneSubscriberInOrderAndWhole) {
  ProgramRecordsPublisher publisher(root_, kEngineHello);
  publisher.Start();
  const auto link = RecordsReader();
  const auto subscription = link.SubscribeStatus(ManagerHello());
  ASSERT_TRUE(AwaitSubscribed(publisher));
  // OD-470 (j): the engine's Hello answers the Manager's, before any record.
  EXPECT_EQ(subscription->Next(5000ms), std::optional<std::string>(kEngineHello));
  // Above one packet on every kernel: it goes as continuation packets.
  const std::string large = "{\"record\":\"" + std::string(3U * 1024U * 1024U, 'x') + "\"}";
  std::thread sender([&] {
    EXPECT_TRUE(publisher.Send("{\"record\":1}"));
    EXPECT_TRUE(publisher.Send(large));
    EXPECT_TRUE(publisher.Send("{\"record\":3}"));
  });
  EXPECT_EQ(subscription->Next(5000ms), std::optional<std::string>("{\"record\":1}"));
  EXPECT_EQ(subscription->Next(5000ms), std::optional<std::string>(large));
  EXPECT_EQ(subscription->Next(5000ms), std::optional<std::string>("{\"record\":3}"));
  sender.join();
  struct stat status {};
  ASSERT_EQ(::stat((root_ / "program-records.sock").c_str(), &status), 0);
  EXPECT_EQ(status.st_mode & 0777, 0600U);
}

TEST_F(ProgramEngineSocketsTest, WithoutASubscriberARecordIsNotDelivered) {
  ProgramRecordsPublisher publisher(root_, kEngineHello);
  publisher.Start();
  // The records writer counts it lost (OD-215).
  EXPECT_FALSE(publisher.Send("{\"record\":1}"));
  EXPECT_FALSE(publisher.Send(""));
  EXPECT_FALSE(publisher.Send(std::string(kMaximumProgramRecordMessageBytes + 1U, 'x')));
}

TEST_F(ProgramEngineSocketsTest, ASecondSubscriberIsRefusedAndAGoneOneFreesItsPlace) {
  ProgramRecordsPublisher publisher(root_, kEngineHello);
  publisher.Start();
  {
    const auto link = RecordsReader();
    const auto first = link.SubscribeStatus(ManagerHello());
    ASSERT_TRUE(AwaitSubscribed(publisher));
    EXPECT_EQ(first->Next(5000ms), std::optional<std::string>(kEngineHello));
    const int second = Connect(root_ / "program-records.sock");
    ASSERT_GE(second, 0);
    EXPECT_EQ(ErrorCode(Receive(second, 5000ms)), "program_runner_unavailable");
    ::close(second);
  }  // The first subscriber leaves: its place is freed without a send.
  for (int i = 0; i < 500 && publisher.subscribed(); ++i)
    std::this_thread::sleep_for(10ms);
  EXPECT_FALSE(publisher.subscribed());
  const auto link = RecordsReader();
  const auto next = link.SubscribeStatus(ManagerHello());
  ASSERT_TRUE(AwaitSubscribed(publisher));
  EXPECT_EQ(next->Next(5000ms), std::optional<std::string>(kEngineHello));
  EXPECT_TRUE(publisher.Send("{\"record\":2}"));
  EXPECT_EQ(next->Next(5000ms), std::optional<std::string>("{\"record\":2}"));
}

TEST_F(ProgramEngineSocketsTest, AFirstMessageThatIsNotTheManagersHelloEndsTheConnectionWithP4sErrorFrame) {
  ProgramRecordsPublisher publisher(root_, kEngineHello);
  publisher.Start();
  // Another schema version (OD-470 (j), (v)).
  const int other_version = Connect(root_ / "program-records.sock");
  ASSERT_GE(other_version, 0);
  ASSERT_TRUE(SendPacket(other_version, ManagerHello(link::catalog::kP4FrameSchemaVersion + 1U)));
  EXPECT_EQ(ErrorCode(Receive(other_version, 5000ms)), "link_schema_version_mismatch");
  ::close(other_version);
  // Not a Hello.
  const int not_hello = Connect(root_ / "program-records.sock");
  ASSERT_GE(not_hello, 0);
  ASSERT_TRUE(SendPacket(not_hello, "{\"record\":1}"));
  EXPECT_EQ(ErrorCode(Receive(not_hello, 5000ms)), "program_records_frame_invalid");
  ::close(not_hello);
  EXPECT_FALSE(publisher.subscribed());
  // The Manager's Hello still opens the subscription.
  const auto link = RecordsReader();
  const auto subscription = link.SubscribeStatus(ManagerHello());
  ASSERT_TRUE(AwaitSubscribed(publisher));
  EXPECT_EQ(subscription->Next(5000ms), std::optional<std::string>(kEngineHello));
}

TEST_F(ProgramEngineSocketsTest, CloseEndsASendWaitingForRoom) {
  ProgramRecordsPublisher publisher(root_, kEngineHello);
  publisher.Start();
  const int reader = Connect(root_ / "program-records.sock");
  ASSERT_GE(reader, 0);
  ASSERT_TRUE(SendPacket(reader, ManagerHello()));
  ASSERT_TRUE(AwaitSubscribed(publisher));
  // The subscriber reads nothing: the sends fill its socket, then one waits
  // for room without a time limit until Close.
  std::atomic<bool> ended{false};
  std::thread sender([&] {
    const std::string record = "{\"record\":\"" + std::string(256U * 1024U, 'y') + "\"}";
    while (publisher.Send(record)) {
    }
    ended = true;
  });
  std::this_thread::sleep_for(200ms);
  EXPECT_FALSE(ended.load());
  publisher.Close();
  sender.join();
  EXPECT_TRUE(ended.load());
  ::close(reader);
}

// The engine's shutdown: what fits is still delivered, nothing waits for room.
TEST_F(ProgramEngineSocketsTest, AfterEndWaitsASendTakesOnlyTheRoomThereIs) {
  ProgramRecordsPublisher publisher(root_, kEngineHello);
  publisher.Start();
  const auto link = RecordsReader();
  const auto subscription = link.SubscribeStatus(ManagerHello());
  ASSERT_TRUE(AwaitSubscribed(publisher));
  publisher.EndWaits();
  EXPECT_TRUE(publisher.Send("{\"record\":1}"));
  // The subscriber reads nothing: the send that finds no room ends at once.
  const std::string record = "{\"record\":\"" + std::string(256U * 1024U, 'y') + "\"}";
  int sent = 0;
  while (sent < 10000 && publisher.Send(record))
    ++sent;
  EXPECT_LT(sent, 10000);
  publisher.Close();
  EXPECT_EQ(subscription->Next(5000ms), std::optional<std::string>(kEngineHello));
  EXPECT_EQ(subscription->Next(5000ms), std::optional<std::string>("{\"record\":1}"));
}

TEST_F(ProgramEngineSocketsTest, ASecondEngineOnTheSameSocketsIsRefusedByCode) {
  ProgramRecordsPublisher first(root_, kEngineHello);
  first.Start();
  ProgramRecordsPublisher second(root_, kEngineHello);
  try {
    second.Start();
    FAIL() << "a second server of the records socket was started";
  } catch (const GatewayError &error) {
    EXPECT_EQ(error.code(), "program_runner_socket_unavailable");
  }
}

// ---------------------------------------------------------------------------
// P3
// ---------------------------------------------------------------------------

ProgramLivenessServer::Handler Echo(std::atomic<int> *calls = nullptr) {
  return [calls](const std::string_view packet) -> std::optional<std::string> {
    if (calls != nullptr)
      ++*calls;
    if (packet == "{}")
      return std::nullopt;  // Refused by the protocol: no reply.
    return "ack:" + std::string(packet);
  };
}

TEST_F(ProgramEngineSocketsTest, TheLivenessListenerIsMode0600AndRemovesOnlyItsOwnSocket) {
  const auto path = root_ / "runner.sock";
  {
    ProgramLivenessServer server(path, Echo());
    server.Start();
    struct stat status {};
    ASSERT_EQ(::stat(path.c_str(), &status), 0);
    EXPECT_EQ(status.st_mode & 0777, 0600U);
    server.Close();
  }
  EXPECT_FALSE(std::filesystem::exists(path));
}

TEST_F(ProgramEngineSocketsTest, TheLivenessListenerAnswersARequest) {
  ProgramLivenessServer server(root_ / "runner.sock", Echo());
  server.Start();
  const int client = Connect(root_ / "runner.sock");
  ASSERT_GE(client, 0);
  const std::string probe = "{\"kind\":\"probe\"}";
  ASSERT_EQ(::send(client, probe.data(), probe.size(), MSG_NOSIGNAL),
            static_cast<ssize_t>(probe.size()));
  EXPECT_EQ(Receive(client, 5000ms), std::optional<std::string>("ack:" + probe));
  ::close(client);
}

TEST_F(ProgramEngineSocketsTest, TheLivenessListenerWaitsForARequestWithoutATimeLimit) {
  // OD-296 (a): a request that comes later than the former 0.2 s limit is
  // still answered, and Close ends a wait for a request that never comes.
  ProgramLivenessServer server(root_ / "runner.sock", Echo());
  server.Start();
  const int late = Connect(root_ / "runner.sock");
  ASSERT_GE(late, 0);
  std::this_thread::sleep_for(400ms);
  const std::string probe = "{\"kind\":\"probe\"}";
  ASSERT_EQ(::send(late, probe.data(), probe.size(), MSG_NOSIGNAL),
            static_cast<ssize_t>(probe.size()));
  EXPECT_EQ(Receive(late, 5000ms), std::optional<std::string>("ack:" + probe));
  ::close(late);
  const int idle = Connect(root_ / "runner.sock");
  ASSERT_GE(idle, 0);
  std::this_thread::sleep_for(100ms);
  server.Close();  // Ends the wait for the idle connection's request.
  ::close(idle);
}

TEST_F(ProgramEngineSocketsTest, TheLivenessListenerPinsItsRootAndCleansItsOriginalSocket) {
  const auto run_root = root_ / "run";
  ASSERT_TRUE(std::filesystem::create_directory(run_root));
  ASSERT_EQ(::chmod(run_root.c_str(), 0700), 0);
  ProgramLivenessServer server(run_root / "runner.sock", Echo());
  server.Start();
  const auto retained = root_ / "retained-run";
  std::filesystem::rename(run_root, retained);
  ASSERT_TRUE(std::filesystem::create_directory(run_root));
  ASSERT_EQ(::chmod(run_root.c_str(), 0700), 0);
  server.Close();
  EXPECT_FALSE(std::filesystem::exists(retained / "runner.sock"));
  EXPECT_FALSE(std::filesystem::exists(run_root / "runner.sock"));
}

TEST_F(ProgramEngineSocketsTest, TheLivenessListenerRefusesAnUnsafeOrNoncanonicalRoot) {
  const auto unsafe = root_ / "unsafe";
  ASSERT_TRUE(std::filesystem::create_directory(unsafe));
  ASSERT_EQ(::chmod(unsafe.c_str(), 0720), 0);
  ProgramLivenessServer group_writable(unsafe / "runner.sock", Echo());
  EXPECT_THROW(group_writable.Start(), GatewayError);

  const auto real = root_ / "real";
  ASSERT_TRUE(std::filesystem::create_directory(real));
  ASSERT_EQ(::chmod(real.c_str(), 0700), 0);
  const auto alias = root_ / "alias";
  std::filesystem::create_directory_symlink(real, alias);
  ProgramLivenessServer aliased(alias / "runner.sock", Echo());
  EXPECT_THROW(aliased.Start(), GatewayError);

  ProgramLivenessServer relative("runner.sock", Echo());
  EXPECT_THROW(relative.Start(), GatewayError);
}

TEST_F(ProgramEngineSocketsTest, TheLivenessListenerDropsRefusedAndOversizedPackets) {
  std::atomic<int> calls{0};
  ProgramLivenessServer server(root_ / "runner.sock", Echo(&calls));
  server.Start();
  for (const std::string &packet :
       {std::string("{}"), std::string(kMaximumProgramLivenessPacketBytes + 1U, 'x')}) {
    const int client = Connect(root_ / "runner.sock");
    ASSERT_GE(client, 0);
    // An oversized packet may need a larger send buffer.
    const int buffer = 64 * 1024;
    ASSERT_EQ(::setsockopt(client, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer)), 0);
    ASSERT_EQ(::send(client, packet.data(), packet.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(packet.size()));
    // No reply: the connection ends without one.
    EXPECT_EQ(Receive(client, 2000ms), std::nullopt);
    ::close(client);
  }
  // The oversized packet never reached the handler.
  EXPECT_EQ(calls.load(), 1);
}

}  // namespace
}  // namespace manyforge::headless::gateway
