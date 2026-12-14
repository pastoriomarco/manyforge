#include "../src/manager_local_exchange_internal.hpp"

#include <gtest/gtest.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdint>
#include <string>
#include <thread>
#include <utility>

namespace manyforge::headless::detail {
namespace {

// The Manager's Kernel Stop control and Program Runner exchanges have no time
// limit (OD-296 (a), OD-306 (a)): a wait ends on the reply, on the peer
// closing the connection or on the caller's application stop, never because
// time passed.

struct Pair final {
  Pair() {
    int fds[2]{-1, -1};
    EXPECT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds), 0);
    manager = fds[0];
    peer = fds[1];
  }
  ~Pair() {
    if (manager >= 0) ::close(manager);
    if (peer >= 0) ::close(peer);
  }
  int manager{-1};
  int peer{-1};
};

struct Event final {
  Event() : fd(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK)) {}
  ~Event() {
    if (fd >= 0) ::close(fd);
  }
  void Write() const {
    const std::uint64_t one = 1U;
    EXPECT_EQ(::write(fd, &one, sizeof(one)),
              static_cast<ssize_t>(sizeof(one)));
  }
  int fd;
};

TEST(ManagerLocalExchange, EndsOnTheReplyAfterASlowPeer) {
  Pair pair;
  Event stop;
  // The peer answers from another thread whenever it gets to it; the wait
  // has no limit and returns on the reply.
  std::thread peer([&] {
    char request = 0;
    ASSERT_EQ(::recv(pair.peer, &request, 1U, 0), 1);
    ASSERT_EQ(::send(pair.peer, "r", 1U, MSG_NOSIGNAL), 1);
  });
  ASSERT_EQ(::send(pair.manager, "q", 1U, MSG_NOSIGNAL), 1);
  EXPECT_EQ(WaitForLocalPeer(pair.manager, POLLIN, stop.fd),
            LocalPeerWaitEnd::kReady);
  peer.join();
}

TEST(ManagerLocalExchange, EndsWhenThePeerClosesTheConnection) {
  Pair pair;
  Event stop;
  std::thread peer([&] {
    ::close(pair.peer);
    pair.peer = -1;
  });
  // A closed SEQPACKET peer is readable (end of stream) as well as hung up:
  // the wait ends as ready so a reply sent just before the close is still
  // read; the read that follows returns 0, which the exchange reports as the
  // peer having closed. It never waits for the stop.
  const auto ended = WaitForLocalPeer(pair.manager, POLLIN, stop.fd);
  EXPECT_TRUE(ended == LocalPeerWaitEnd::kReady ||
              ended == LocalPeerWaitEnd::kPeerClosed);
  peer.join();
  char byte = 0;
  EXPECT_EQ(::recv(pair.manager, &byte, 1U, MSG_DONTWAIT), 0);
}

TEST(ManagerLocalExchange, EndsOnTheApplicationStopSignal) {
  Pair pair;
  Event stop;
  // The peer stays and never answers; the abandon eventfd ends the wait.
  std::thread stopper([&] { stop.Write(); });
  EXPECT_EQ(WaitForLocalPeer(pair.manager, POLLIN, stop.fd),
            LocalPeerWaitEnd::kStopped);
  stopper.join();
}

TEST(ManagerLocalExchange, TheHaltWaitEndsOnTheReplyOrOnTheForcedStop) {
  Pair pair;
  // The application-stop Halt: the abandon signal is already written, so its
  // wait's stop is the forced-stop eventfd (OD-497 (20) M15), with no poll
  // slices. Unwritten, the wait ends on the reply.
  Event forced;
  std::thread peer([&] {
    char request = 0;
    ASSERT_EQ(::recv(pair.peer, &request, 1U, 0), 1);
    ASSERT_EQ(::send(pair.peer, "r", 1U, MSG_NOSIGNAL), 1);
  });
  ASSERT_EQ(::send(pair.manager, "q", 1U, MSG_NOSIGNAL), 1);
  EXPECT_EQ(WaitForLocalPeer(pair.manager, POLLIN, forced.fd),
            LocalPeerWaitEnd::kReady);
  peer.join();
  char reply = 0;
  ASSERT_EQ(::recv(pair.manager, &reply, 1U, 0), 1);  // The reply is consumed.

  // A second stop request forces the stop: the wait on a silent peer ends.
  std::thread forcer([&] { forced.Write(); });
  EXPECT_EQ(WaitForLocalPeer(pair.manager, POLLIN, forced.fd),
            LocalPeerWaitEnd::kStopped);
  forcer.join();
}

// The Manager's P3, execution-socket and carrier-Stop exchanges are one raw
// packet each way (their peers' framing): the request leaves exactly as
// given, with no packet_framing.hpp marker, and the reply is read as the
// peer sent it.
TEST(ManagerLocalExchange, SendsAndReadsOneRawPacket) {
  Pair pair;
  const std::string request = "\x02request";
  ASSERT_TRUE(SendLocalRequest(pair.manager, request, "test", 64U, [] { return false; }));
  std::string seen(65U, '\0');
  ASSERT_EQ(::recv(pair.peer, seen.data(), seen.size(), 0),
            static_cast<ssize_t>(request.size()));
  seen.resize(request.size());
  EXPECT_EQ(seen, request);

  std::string reply;
  EXPECT_EQ(ReadLocalReply(pair.manager, 64U, reply), LocalReplyRead::kNotYet);
  ASSERT_EQ(::send(pair.peer, "answer", 6U, MSG_NOSIGNAL), 6);
  EXPECT_EQ(ReadLocalReply(pair.manager, 64U, reply), LocalReplyRead::kReply);
  EXPECT_EQ(reply, "answer");

  ASSERT_EQ(::send(pair.peer, "too long", 8U, MSG_NOSIGNAL), 8);
  EXPECT_EQ(ReadLocalReply(pair.manager, 4U, reply), LocalReplyRead::kOversized);
  ::close(pair.peer);
  pair.peer = -1;
  EXPECT_EQ(ReadLocalReply(pair.manager, 64U, reply), LocalReplyRead::kClosed);
  // A request to a closed peer is not sent, and is no failure: its answer,
  // if any, is already queued.
  EXPECT_FALSE(SendLocalRequest(pair.manager, request, "test", 64U, [] { return false; }));
}

TEST(ManagerLocalExchange, RefusesARequestLargerThanOnePacket) {
  Pair pair;
  try {
    static_cast<void>(SendLocalRequest(pair.manager, std::string(65U, 'x'), "test", 64U,
                                       [] { return false; }));
    FAIL() << "a request larger than one packet was sent";
  } catch (const core::ProblemError &error) {
    EXPECT_EQ(error.problem().path, "test");
    EXPECT_EQ(error.problem().problem, core::ProblemKind::too_large);
  }
}

// C21: a host lane at its capacity answers busy and closes with the request
// unread, which resets the connection; the reset is reported before that
// answer, and the answer is read.
TEST(ManagerLocalExchange, ReadsTheAnswerSentBeforeTheReset) {
  Pair pair;
  ASSERT_EQ(::send(pair.manager, "q", 1U, MSG_NOSIGNAL), 1);
  ASSERT_EQ(::send(pair.peer, "busy", 4U, MSG_NOSIGNAL), 4);
  ::close(std::exchange(pair.peer, -1));
  std::string reply;
  EXPECT_EQ(ReadLocalReply(pair.manager, 16U, reply), LocalReplyRead::kReply);
  EXPECT_EQ(reply, "busy");
}

}  // namespace
}  // namespace manyforge::headless::detail
