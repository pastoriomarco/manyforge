// The Program sockets' binder and Headless's client of M1/M2
// (program_link.hpp): real sockets in a private temporary root; waits are the
// link's own blocking calls with bounds, never sleeps. The frames are bytes
// here (their schemas are tested with their encoders and the relay).

#include "manyforge_headless/program_link.hpp"

#include "manyforge_headless/gateway_core.hpp"

#include <manyforge_private_stream/packet_framing.hpp>

#include <gtest/gtest.h>

#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace manyforge::headless::gateway {
namespace {

using namespace std::chrono_literals;

class ProgramLinkTest : public ::testing::Test {
 protected:
  void SetUp() override {
    std::string pattern =
        (std::filesystem::temp_directory_path() / "program-link-XXXXXX").string();
    ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
    root_ = std::filesystem::canonical(pattern);
    ASSERT_EQ(::chmod(root_.c_str(), 0700), 0);
  }
  void TearDown() override { std::filesystem::remove_all(root_); }

  std::filesystem::path root_;
};

/// The reason the link failure names (the transport failure, typed).
std::optional<link::ErrorReason> TransportError(const GatewayError &error) {
  return error.error().reason;
}

/// One accepted connection of `socket` (bounded wait), blocking.
int AcceptOne(const ProgramSocket &socket) {
  pollfd ready{socket.fd(), POLLIN, 0};
  EXPECT_GT(::poll(&ready, 1, 5000), 0);
  return ::accept4(socket.fd(), nullptr, nullptr, SOCK_CLOEXEC);
}

std::string NextMessage(const int fd) {
  std::string message;
  bool over = false;
  EXPECT_EQ(private_stream::ReadMessage(fd, -1, message, kMaximumProgramCommandReplyBytes, over,
                                        private_stream::FramingClock::now() + 5s),
            private_stream::PacketRead::kLast);
  return message;
}

void SendWhole(const int fd, const std::string &bytes) {
  EXPECT_EQ(private_stream::SendMessage(fd, -1, bytes, kMaximumProgramCommandReplyBytes,
                                        private_stream::FramingClock::now() + 5s),
            private_stream::MessageSent::kSent);
}

TEST_F(ProgramLinkTest, AnExchangeKeepsBytesBothWays) {
  ProgramSocket server(root_, kManagerRunSocketName);
  const ProgramRunnerLink link(root_, 2000ms);
  // Above one packet on every kernel: it goes as continuation packets.
  const std::string large(3U * 1024U * 1024U, 'x');
  std::thread serve([&] {
    const int client = AcceptOne(server);
    EXPECT_EQ(NextMessage(client), "hello-request");
    EXPECT_EQ(NextMessage(client), std::string("\0request\xff", 9U));
    SendWhole(client, "hello-reply");
    SendWhole(client, large);
    ::close(client);
  });
  const auto answer = link.Call("hello-request", std::string("\0request\xff", 9U));
  serve.join();
  EXPECT_EQ(answer.hello, "hello-reply");
  EXPECT_EQ(answer.reply, large);
  struct stat status {};
  ASSERT_EQ(::stat((root_ / kManagerRunSocketName).c_str(), &status), 0);
  EXPECT_EQ(status.st_mode & 0777, 0600U);
}

TEST_F(ProgramLinkTest, AServerThatEndsWithoutAReplyIsUnavailable) {
  ProgramSocket server(root_, kManagerRunSocketName);
  const ProgramRunnerLink link(root_, 2000ms);
  std::thread serve([&] {
    const int client = AcceptOne(server);
    static_cast<void>(NextMessage(client));
    static_cast<void>(NextMessage(client));
    SendWhole(client, "hello-reply");
    ::close(client);
  });
  try {
    static_cast<void>(link.Call("hello", "request"));
    FAIL() << "a reply was returned";
  } catch (const GatewayError &error) {
    EXPECT_EQ(error.code(), "program_runner_unavailable");
    EXPECT_EQ(TransportError(error), link::ErrorReason::closed_without_reply);
  }
  serve.join();
}

TEST_F(ProgramLinkTest, AReplyCutShortByTheServersEndIsUnavailable) {
  ProgramSocket server(root_, kManagerRunSocketName);
  const ProgramRunnerLink link(root_, 2000ms);
  std::thread serve([&] {
    const int client = AcceptOne(server);
    static_cast<void>(NextMessage(client));
    static_cast<void>(NextMessage(client));
    SendWhole(client, "hello-reply");
    // A first packet that says more follows, then the end.
    const std::string part = std::string(1U, private_stream::kMorePacket) + "{\"partial";
    EXPECT_EQ(::send(client, part.data(), part.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(part.size()));
    ::close(client);
  });
  try {
    static_cast<void>(link.Call("hello", "request"));
    FAIL() << "a cut reply was returned";
  } catch (const GatewayError &error) {
    EXPECT_EQ(error.code(), "program_runner_unavailable");
    EXPECT_EQ(TransportError(error), link::ErrorReason::closed_mid_reply);
  }
  serve.join();
}

TEST_F(ProgramLinkTest, ALimitedCallEndsAtItsLimitAsReadTimeout) {
  ProgramSocket server(root_, kManagerRunSocketName);
  const ProgramRunnerLink link(root_, 2000ms);
  try {
    // Accepted by the backlog and never answered.
    static_cast<void>(link.Call("hello", "request", 50ms));
    FAIL() << "the call returned without a reply";
  } catch (const GatewayError &error) {
    EXPECT_EQ(error.code(), "program_runner_unavailable");
    EXPECT_EQ(TransportError(error), link::ErrorReason::read_timeout);
  }
}

TEST_F(ProgramLinkTest, NoServerIsUnavailable) {
  const ProgramRunnerLink link(root_, 100ms);
  try {
    static_cast<void>(link.Call("hello", "request"));
    FAIL() << "the call succeeded without a server";
  } catch (const GatewayError &error) {
    EXPECT_EQ(error.code(), "program_runner_unavailable");
    EXPECT_EQ(error.producer(), "program_runner");
    EXPECT_EQ(TransportError(error), link::ErrorReason::connect_failed);
    // The socket root's own typed failure is the cause (C18), not text.
    ASSERT_NE(error.error().cause, nullptr);
    EXPECT_EQ(error.error().cause->code, "program_runner_unavailable");
    EXPECT_EQ(error.error().cause->reason, link::ErrorReason::stat);
    EXPECT_EQ(error.error().external_text, nullptr);
  }
}

TEST_F(ProgramLinkTest, ASecondServerOfASocketIsRefusedByCode) {
  auto first = std::make_unique<ProgramSocket>(root_, kProgramCommandSocketName);
  try {
    ProgramSocket second(root_, kProgramCommandSocketName);
    FAIL() << "a second server took the socket";
  } catch (const GatewayError &error) {
    EXPECT_EQ(error.code(), "program_runner_socket_unavailable");
    EXPECT_EQ(error.producer(), "program_runner");
  }
  // Once the first has ended, a new server takes the socket.
  first.reset();
  EXPECT_FALSE(std::filesystem::exists(root_ / kProgramCommandSocketName));
  EXPECT_NO_THROW(ProgramSocket next(root_, kProgramCommandSocketName));
}

TEST_F(ProgramLinkTest, ASubscriptionSendsItsHelloAndReadsWholeMessages) {
  ProgramSocket server(root_, kManagerRunStatusSocketName);
  const ProgramRunnerLink link(root_, 2000ms);
  const auto subscription = link.SubscribeStatus("status-hello");
  const int client = AcceptOne(server);
  EXPECT_EQ(NextMessage(client), "status-hello");
  const std::string large(2U * 1024U * 1024U, 'y');
  // Sent while the subscription reads: the message is above one socket buffer.
  std::thread serve([&] {
    SendWhole(client, "snapshot");
    SendWhole(client, large);
  });
  EXPECT_EQ(subscription->Next(5000ms), std::optional<std::string>("snapshot"));
  EXPECT_EQ(subscription->Next(5000ms), std::optional<std::string>(large));
  serve.join();
  EXPECT_FALSE(subscription->Next(20ms).has_value());
  ::close(client);
  try {
    static_cast<void>(subscription->Next(5000ms));
    FAIL() << "the ended subscription read a message";
  } catch (const GatewayError &error) {
    EXPECT_EQ(TransportError(error), link::ErrorReason::closed_by_runner);
  }
}

TEST_F(ProgramLinkTest, LocalCloseEndsAWaitingNext) {
  ProgramSocket server(root_, kManagerRunStatusSocketName);
  const ProgramRunnerLink link(root_, 2000ms);
  auto subscription = link.SubscribeStatus("status-hello");
  std::optional<std::string> code;
  std::thread reader([&] {
    try {
      static_cast<void>(subscription->Next(60000ms));
    } catch (const GatewayError &error) {
      code = error.code();
    }
  });
  subscription->Close();
  reader.join();
  EXPECT_EQ(code, "program_runner_unavailable");
}

}  // namespace
}  // namespace manyforge::headless::gateway
