// OD-498 (d), (f) and (a) C-2: the resume_halt reason's one bound, refused
// at P1 intake; P1's slot count from the schema's one constant; the
// connection buffer of kept messages (PendingSends, P1 and P2).

#include "manyforge_program_engine/engine_surface.hpp"
#include "manyforge_program_engine/program_command_port.hpp"

#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/p1_generated.h>
#include <manyforge_private_stream/packet_framing.hpp>

#include <gtest/gtest.h>

#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

/// A resume_halt request as a peer writes it (flatc's builder: no encoder
/// capacity check on this side).
struct HaltRequest {
  explicit HaltRequest(const std::string &reason) {
    const auto body = link::CreateP1ResumeHaltBodyDirect(builder, "k-halt", "operator", 7U, 3U, reason.c_str());
    builder.Finish(link::CreateP1ResumeHaltRequest(builder, 7U, body));
  }
  [[nodiscard]] const void *table() const {
    return flatbuffers::GetRoot<link::P1ResumeHaltRequest>(builder.GetBufferPointer());
  }
  flatbuffers::FlatBufferBuilder builder;
};

TEST(ResumeHaltReason, AReasonWithinTheSchemaBoundIsTaken) {
  const HaltRequest request(std::string(link::catalog::kTextBytes, 'r'));
  const auto decoded = DecodeOperatorCommand(link::P1Command::resume_halt, request.table());
  ASSERT_TRUE(std::holds_alternative<OperatorCommand>(decoded));
  const auto &halt = std::get<ResumeHaltRequest>(std::get<OperatorCommand>(decoded).request);
  EXPECT_EQ(halt.reason->size(), link::catalog::kTextBytes);
}

TEST(ResumeHaltReason, ALongerReasonIsRefusedAtIntakeTyped) {
  const HaltRequest request(std::string(link::catalog::kTextBytes + 1U, 'r'));
  const auto decoded = DecodeOperatorCommand(link::P1Command::resume_halt, request.table());
  ASSERT_TRUE(std::holds_alternative<TypedError>(decoded));
  EXPECT_EQ(std::get<TypedError>(decoded).code(), "program_selection_invalid");
}

TEST(P1Slots, TheEngineKeepsOneRecordPerManagerSlotOfTheSchema) {
  static_assert(kP1Slots == static_cast<std::size_t>(link::P1Bound::slots));
  EXPECT_EQ(kP1Slots, 64U);
}

// C16: the owner routes are derived from the schema's P1 bound and the
// producers' structural maxima, not a separate literal (OD-497 (29)).
TEST(OwnerRoutes, DerivedFromTheSchemaP1BoundAndTheProducersMaxima) {
  static_assert(kOwnerRoutesP1 == static_cast<std::uint32_t>(link::P1Bound::slots));
  EXPECT_EQ(kOwnerRoutes, kOwnerRoutesP1 + 8U);
  EXPECT_EQ(kOwnerRoutes, 72U);  // unchanged for the current schema
}

/// A SEQPACKET pair whose sender has a small send buffer.
struct Pair {
  Pair() {
    EXPECT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, fds.data()), 0);
    const int small = 4096;
    EXPECT_EQ(::setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)), 0);
  }
  ~Pair() {
    ::close(fds[0]);
    ::close(fds[1]);
  }
  /// Every packet the receiver can read now, each message reassembled.
  std::vector<std::string> Drain() {
    std::vector<std::string> messages;
    std::array<char, 1U << 16U> packet{};
    for (;;) {
      const ssize_t got = ::recv(fds[1], packet.data(), packet.size(), MSG_DONTWAIT);
      if (got <= 0)
        return messages;
      partial.append(packet.data() + 1, static_cast<std::size_t>(got) - 1U);
      if (packet[0] == private_stream::kLastPacket) {
        messages.push_back(partial);
        partial.clear();
      }
    }
  }
  std::array<int, 2> fds{-1, -1};
  std::string partial;
};

[[nodiscard]] std::vector<std::uint8_t> Message(const std::size_t size, const std::uint8_t fill) {
  return std::vector<std::uint8_t>(size, fill);
}

TEST(PendingSends, WhatTheSocketCannotTakeIsKeptAndSentInOrderWhenWritable) {
  Pair pair;
  PendingSends pending;
  pending.Open(64U * 1024U);
  constexpr std::size_t kPacket = 1024U;
  // Larger than the socket's free buffer: the rest is kept, not a fault.
  const auto first = Message(40U * 1024U, 1U);
  const auto second = Message(3000U, 2U);
  EXPECT_EQ(pending.Send(pair.fds[0], kPacket, first), PendingSends::Outcome::kKept);
  EXPECT_EQ(pending.Send(pair.fds[0], kPacket, second), PendingSends::Outcome::kKept);
  EXPECT_FALSE(pending.empty());
  std::vector<std::string> received;
  for (int round = 0; round < 1000 && !pending.empty(); ++round) {
    for (auto &message : pair.Drain())
      received.push_back(std::move(message));
    const auto outcome = pending.Flush(pair.fds[0], kPacket);
    ASSERT_NE(outcome, PendingSends::Outcome::kFailed);
  }
  EXPECT_TRUE(pending.empty());
  for (auto &message : pair.Drain())
    received.push_back(std::move(message));
  ASSERT_EQ(received.size(), 2U);
  EXPECT_EQ(received[0], std::string(first.begin(), first.end()));
  EXPECT_EQ(received[1], std::string(second.begin(), second.end()));
}

TEST(PendingSends, AMessageTheKeptOnesLeaveNoRoomForMeansThePeerStoppedReading) {
  Pair pair;
  PendingSends pending;
  pending.Open(16U * 1024U);
  constexpr std::size_t kPacket = 1024U;
  // Nothing is read: the socket fills, then the buffer.
  PendingSends::Outcome outcome = PendingSends::Outcome::kSent;
  for (int i = 0; i < 64 && outcome != PendingSends::Outcome::kNoRoom; ++i)
    outcome = pending.Send(pair.fds[0], kPacket, Message(4000U, static_cast<std::uint8_t>(i)));
  EXPECT_EQ(outcome, PendingSends::Outcome::kNoRoom);
}

TEST(PendingSends, AClosedPeerIsAFailedSend) {
  Pair pair;
  PendingSends pending;
  pending.Open(1024U);
  ::shutdown(pair.fds[1], SHUT_RDWR);
  EXPECT_EQ(pending.Send(pair.fds[0], 512U, Message(100U, 1U)), PendingSends::Outcome::kFailed);
}

}  // namespace
}  // namespace manyforge::program_engine::test
