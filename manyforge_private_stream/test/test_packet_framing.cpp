// packet_framing.hpp (OD-470 (bl) 139): every packet carries one marker byte,
// more or last; the per-packet size (PacketSize, marker included) and the
// message bound are unchanged.

#include <manyforge_private_stream/packet_framing.hpp>

#include <gtest/gtest.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstddef>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace ps = manyforge::private_stream;

struct Pair {
  Pair() {
    int fds[2] = {-1, -1};
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds) != 0)
      std::abort();
    a = fds[0];
    b = fds[1];
  }
  ~Pair() {
    ::close(a);
    ::close(b);
  }
  int a{-1};
  int b{-1};
};

/// The raw packets `fd` holds now.
std::vector<std::string> Packets(const int fd) {
  std::vector<std::string> out;
  std::string buffer(1U << 16U, '\0');
  for (;;) {
    const auto size = ::recv(fd, buffer.data(), buffer.size(), MSG_DONTWAIT);
    if (size <= 0)
      return out;
    out.emplace_back(buffer.data(), static_cast<std::size_t>(size));
  }
}

TEST(PacketFraming, EveryPacketCarriesItsMarkerAndKeepsThePacketSize) {
  std::vector<std::pair<char, std::string>> sent;
  const std::string message(25U, 'x');
  ASSERT_TRUE(ps::ForEachPacket(message, 10U, [&](const char marker, const std::string_view part) {
    sent.emplace_back(marker, std::string(part));
    return true;
  }));
  // Each packet is the marker and at most 9 message bytes: 9 + 9 + 7.
  ASSERT_EQ(sent.size(), 3U);
  EXPECT_EQ(sent[0].first, ps::kMorePacket);
  EXPECT_EQ(sent[1].first, ps::kMorePacket);
  EXPECT_EQ(sent[2].first, ps::kLastPacket);
  EXPECT_EQ(sent[0].second.size() + 1U, 10U);
  EXPECT_EQ(sent[0].second + sent[1].second + sent[2].second, message);
}

TEST(PacketFraming, AOnePacketMessageIsMarkedLast) {
  std::vector<char> markers;
  ASSERT_TRUE(ps::ForEachPacket("{}", 10U, [&](const char marker, const std::string_view part) {
    markers.push_back(marker);
    EXPECT_EQ(part, "{}");
    return true;
  }));
  EXPECT_EQ(markers, (std::vector<char>{ps::kLastPacket}));
}

TEST(PacketFraming, SendAndReadAMessageOverTheSocket) {
  Pair pair;
  const std::string message(100'000U, 'm');
  ASSERT_EQ(ps::SendMessage(pair.a, -1, message, 1U << 20U, std::nullopt), ps::MessageSent::kSent);
  std::string out;
  bool over = false;
  ASSERT_EQ(ps::ReadMessage(pair.b, -1, out, 1U << 20U, over, std::nullopt), ps::PacketRead::kLast);
  EXPECT_FALSE(over);
  EXPECT_EQ(out, message);
}

TEST(PacketFraming, TheMessageBoundHoldsAndTheRestIsDropped) {
  Pair pair;
  const std::string message(1'000U, 'm');
  ASSERT_EQ(ps::SendMessage(pair.a, -1, message, 1U << 20U, std::nullopt), ps::MessageSent::kSent);
  std::string out;
  bool over = false;
  ASSERT_EQ(ps::ReadMessage(pair.b, -1, out, 999U, over, std::nullopt), ps::PacketRead::kLast);
  EXPECT_TRUE(over);
  EXPECT_TRUE(Packets(pair.b).empty());
}

TEST(PacketFraming, APacketWithoutAMarkerIsMalformed) {
  Pair pair;
  // Today's unmarked one-packet JSON (the former framing) is refused as a
  // malformed packet, not a socket error (OD-518 G-9).
  const std::string unmarked = "{\"ok\":true}";
  ASSERT_EQ(::send(pair.a, unmarked.data(), unmarked.size(), MSG_NOSIGNAL),
            static_cast<ssize_t>(unmarked.size()));
  std::string out;
  bool over = false;
  EXPECT_EQ(ps::ReadMessage(pair.b, -1, out, 1U << 20U, over, std::nullopt), ps::PacketRead::kMalformed);
  EXPECT_TRUE(out.empty());
  EXPECT_TRUE(Packets(pair.b).empty());  // dequeued
}

TEST(PacketFraming, SendPacketSendsTheMarkerAndThePartAsOneDatagram) {
  Pair pair;
  ASSERT_EQ(ps::SendPacket(pair.a, ps::kLastPacket, "abc", MSG_NOSIGNAL), 4);
  const auto packets = Packets(pair.b);
  ASSERT_EQ(packets.size(), 1U);
  EXPECT_EQ(packets.front(), std::string(1U, ps::kLastPacket) + "abc");
}

}  // namespace
