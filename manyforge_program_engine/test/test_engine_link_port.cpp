// The engine's end of a link on the loop (OD-470 (aw) N1, N2), over a real
// SEQPACKET socket pair; the loop's read step is driven by the test
// (EngineLinkPort::OnReadable).
//
// - N2: a message in marked packets (packet_framing.hpp) is reassembled in the link's one
//   buffer, exactly at its frame bound; one byte more is the link's typed
//   violation (`..._response_oversized`), and the link closes (OD-405).
// - A receiver that stops reading: the engine's non-blocking send finds the
//   socket buffer full; that request is refused with the connection-lost
//   code and the link closes with the typed cause `peer_stopped_reading`;
//   every request without a result is unknown (owner sinks told in order).
// - Replaces test_engine_inbox.cpp's port test (the reader thread and the
//   inbox are gone, N1).

#include "engine_test_support.hpp"

#include "manyforge_program_engine/engine_link_port.hpp"

#include <manyforge_private_stream/packet_framing.hpp>

#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <span>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace manyforge::program_engine;
using namespace manyforge::program_engine::test;
namespace el = manyforge::engine_link;

constexpr std::string_view kStart = "0123456789abcdef";

/// L1's codes with small bounds, so a test reaches them.
constexpr el::LinkProfile kSmallLink{el::Link::kL1,
                                     el::Role::execution_host,
                                     el::kExecutionEngineSocketName,
                                     4'096U,
                                     4'096U,
                                     "execution_owner_connection_lost",
                                     "execution_command_invalid",
                                     "execution_command_oversized",
                                     "execution_command_response_invalid",
                                     "execution_command_response_oversized",
                                     "program_runner"};

class GlobalFacts final : public LoopClient {
 public:
  void OnOperatorCommand(OperatorCommand) override {}
  void OnGlobalFact(const LinkFrame &fact) override { sizes.push_back(fact.message().size()); }
  std::vector<std::size_t> sizes;
};

class LostSink final : public OwnerAnswerSink {
 public:
  void OnAnswer(RequestRef, const LinkFrame &) override {}
  void OnLinkLost(RequestRef request, const LinkLost &lost) override {
    ids.push_back(request.request_id);
    causes.push_back(lost.closed->cause);
    code = lost.closed->code;
  }
  std::vector<std::uint64_t> ids;
  std::vector<el::CloseCause> causes;
  std::string code;
};

struct Pair {
  Pair() {
    int fds[2] = {-1, -1};
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds) != 0)
      std::abort();
    engine = fds[0];
    receiver = fds[1];
  }
  ~Pair() { ::close(receiver); }
  /// The receiver sends `bytes` as one message (marked packets).
  void Send(const std::string &bytes, const std::size_t packet) const {
    ASSERT_TRUE(manyforge::private_stream::ForEachPacket(
        bytes, packet, [this](const char marker, const std::string_view part) {
          return manyforge::private_stream::SendPacket(receiver, marker, part, MSG_NOSIGNAL) ==
                 static_cast<ssize_t>(part.size() + 1U);
        }));
  }
  int engine{-1};
  int receiver{-1};
};

/// The engine's hello answered: the execution host's.
[[nodiscard]] std::string Hello() {
  return el::EncodeHello(el::Link::kL1, el::Role::execution_host, kStart, 0U);
}

/// An owner request (an IO element's `clear_outside_change`).
[[nodiscard]] const OutgoingRequest &Probe() {
  static const manyforge::link::ClearOutsideChangeCommandIn body{"io", "test_signal", {}};
  static const OutgoingRequest probe = [] {
    OutgoingRequest request;
    request.frame = OutgoingRequest::L1{{}, {manyforge::link::L1Request::io_clear_outside_change, &body}};
    return request;
  }();
  return probe;
}

[[nodiscard]] std::string RuleFactBytes(const CanonicalValue::Array &read_keys) {
  const auto bytes = FrameBytesOf(
      LinkId::kExecutionHost,
      {{"type", Text("fact")}, {"edges", Arr({})}, {"edge_count", CanonicalValue(0.0)},
       {"fact", Text("rule_state")}, {"subject", Obj({{"rule_id", Text("pad")}})},
       {"value", Obj({{"installed", CanonicalValue(true)}, {"read_keys", Arr(read_keys)}})}});
  return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
}

/// A fact frame of exactly `size` bytes (a `rule_state` value padded with
/// read keys; FlatBuffers sizes move in steps of 4, so `size` is one).
[[nodiscard]] std::string FactOfSize(const std::size_t size) {
  CanonicalValue::Array keys;
  while (RuleFactBytes(keys).size() + 300U < size)
    keys.push_back(Text(std::string(200U, 'x')));
  keys.push_back(Text(std::string()));
  for (std::size_t length = 0U; length <= 268U; ++length) {
    keys.back() = Text(std::string(length, 'x'));
    std::string bytes = RuleFactBytes(keys);
    if (bytes.size() == size)
      return bytes;
  }
  ADD_FAILURE() << "no fact of " << size << " bytes";
  return {};
}

TEST(EngineLinkPort, AMessageAtItsFrameBoundIsReassembledAndOneByteMoreClosesTheLink_N2) {
  FakeClock clock;
  RecordingLog log;
  EventLoop loop(clock, log);
  GlobalFacts client;
  loop.SetClient(client);
  Pair pair;
  EngineLinkPort port(LinkId::kExecutionHost, pair.engine, kSmallLink, std::string(kStart), loop);
  loop.AttachLink(LinkId::kExecutionHost, port);
  LostSink sink;
  ASSERT_TRUE(std::holds_alternative<RequestRef>(loop.SendOwnerRequest(std::nullopt, Probe(), sink)));
  pair.Send(Hello(), 4'096U);
  port.OnReadable(loop);
  // Exactly the bound, in 64-byte packets: reassembled and handed on.
  const std::string at_bound = FactOfSize(kSmallLink.maximum_receiver_frame_bytes);
  ASSERT_EQ(at_bound.size(), kSmallLink.maximum_receiver_frame_bytes);
  pair.Send(at_bound, 64U);
  port.OnReadable(loop);
  ASSERT_EQ(client.sizes.size(), 1U);
  EXPECT_TRUE(sink.ids.empty());
  // One byte more (a trailing byte: FlatBuffers sizes move in steps of 4;
  // the bound is checked while reassembling, before any verification): the
  // link's typed violation; the link closes.
  pair.Send(at_bound + 'x', 64U);
  port.OnReadable(loop);
  EXPECT_EQ(client.sizes.size(), 1U);
  ASSERT_EQ(sink.ids, (std::vector<std::uint64_t>{1U}));
  EXPECT_EQ(sink.causes.front(), el::CloseCause::kViolation);
  EXPECT_EQ(sink.code, "execution_owner_connection_lost");
  // The receiver got the error frame naming the violation.
  std::string last(8'192U, '\0');
  std::string error;
  for (;;) {
    const auto got = ::recv(pair.receiver, last.data(), last.size(), MSG_DONTWAIT);
    if (got <= 0)
      break;
    error.assign(last.data(), static_cast<std::size_t>(got));
  }
  EXPECT_NE(error.find("execution_command_response_oversized"), std::string::npos);
}

TEST(EngineLinkPort, APacketWithoutAFramingMarkerIsAViolation) {
  // OD-470 (bl) 139: every packet starts with its marker; an unmarked
  // packet (e.g. a peer still on the NUL-continuation framing) closes the
  // link with the frame-invalid violation.
  FakeClock clock;
  RecordingLog log;
  EventLoop loop(clock, log);
  Pair pair;
  EngineLinkPort port(LinkId::kExecutionHost, pair.engine, kSmallLink, std::string(kStart), loop);
  loop.AttachLink(LinkId::kExecutionHost, port);
  LostSink sink;
  auto made = loop.SendOwnerRequest(std::nullopt, Probe(), sink);
  ASSERT_FALSE(std::holds_alternative<TypedError>(made));
  const std::string unmarked = Hello();
  ASSERT_EQ(::send(pair.receiver, unmarked.data(), unmarked.size(), MSG_NOSIGNAL),
            static_cast<ssize_t>(unmarked.size()));
  port.OnReadable(loop);
  ASSERT_EQ(sink.causes.size(), 1U);
  EXPECT_EQ(sink.causes.front(), el::CloseCause::kViolation);
}

TEST(EngineLinkPort, AReceiverThatStopsReadingIsALinkFault) {
  FakeClock clock;
  RecordingLog log;
  EventLoop loop(clock, log);
  Pair pair;
  EngineLinkPort port(LinkId::kExecutionHost, pair.engine, kSmallLink, std::string(kStart), loop);
  loop.AttachLink(LinkId::kExecutionHost, port);
  LostSink sink;
  std::optional<TypedError> refused;
  std::uint64_t sent = 0U;
  // The receiver never reads: the socket buffer fills.
  for (int n = 0; n < 1'000'000 && !refused.has_value(); ++n) {
    auto made = loop.SendOwnerRequest(std::nullopt, Probe(), sink);
    if (auto *error = std::get_if<TypedError>(&made))
      refused = std::move(*error);
    else
      ++sent;
  }
  ASSERT_TRUE(refused.has_value());
  EXPECT_EQ(refused->code(), "execution_owner_connection_lost");
  EXPECT_EQ(refused->reason(), std::optional<ErrorReason>(ErrorReason::peer_stopped_reading));
  ASSERT_GT(sent, 0U);
  // The loop's next read reports the fault, typed; every request is unknown.
  port.OnReadable(loop);
  ASSERT_EQ(sink.ids.size(), sent);
  EXPECT_TRUE(std::is_sorted(sink.ids.begin(), sink.ids.end()));
  EXPECT_EQ(sink.causes.front(), el::CloseCause::kPeerStoppedReading);
  // Closed: later requests are refused at once, nothing sent.
  auto after = loop.SendOwnerRequest(std::nullopt, Probe(), sink);
  ASSERT_TRUE(std::holds_alternative<TypedError>(after));
  EXPECT_EQ(std::get<TypedError>(after).code(), "execution_owner_connection_lost");
  EXPECT_EQ(std::get<TypedError>(after).reason(), std::optional<ErrorReason>(ErrorReason::link_closed));
}

TEST(EngineLinkPort, AnAnswerReadFromTheSocketIsActedOnInItsTurn_N1) {
  FakeClock clock;
  RecordingLog log;
  EventLoop loop(clock, log);
  Pair pair;
  EngineLinkPort port(LinkId::kExecutionHost, pair.engine, kSmallLink, std::string(kStart), loop);
  loop.AttachLink(LinkId::kExecutionHost, port);
  Journal journal;
  ScriptedLeaves leaves(journal, clock);
  leaves.scripts["a"] = Waits(LeafScript::Kind::kWaitRequest);
  leaves.scripts["b"] = Waits(LeafScript::Kind::kWaitRequest);
  RunSetup setup;
  setup.program_run_id = 1U;
  setup.root = Sequence("s", {Leaf("a"), Leaf("b")});
  setup.leaves = &leaves;
  auto opened = loop.OpenRun(std::move(setup));
  ASSERT_TRUE(std::holds_alternative<::manyforge::program_engine::Run *>(opened));
  loop.Turn();  // a sends request 1
  pair.Send(Hello(), 4'096U);
  port.OnReadable(loop);
  // An `accepted` is routed by its request id alone: clear_outside_change
  // has no accepted arm, so one is borrowed.
  pair.Send(std::string(AcceptedOf(RequestRef{LinkId::kExecutionHost, 1U}, "gripper_gripper_command",
                                   {{"valves", Int(0)}})
                            .message()),
            4'096U);
  pair.Send(std::string(ResultFrame(LinkId::kExecutionHost, 1U, "io_clear_outside_change").message()), 4'096U);
  port.OnReadable(loop);  // one message per round: the accepted
  EXPECT_EQ(std::count(journal.begin(), journal.end(), "enter:b"), 0);
  port.OnReadable(loop);  // the result: b's request leaves in this turn
  EXPECT_EQ(std::count(journal.begin(), journal.end(), "enter:b"), 1);
  // b's request is on the socket for the receiver.
  std::string bytes(4'096U, '\0');
  int requests = 0;
  while (::recv(pair.receiver, bytes.data(), bytes.size(), MSG_DONTWAIT) > 0)
    ++requests;
  EXPECT_EQ(requests, 3);  // the hello, a's and b's requests
}

// OD-541, the Engine cross-link: an engine Stop takes its request id from
// L1 without an L1 frame; the host's L1 result for it read before the Stop's
// urgent acceptance is held in the link's buffer, L1 unread behind it, and
// goes on, in order, at the acceptance.
class StopAnswers final : public OwnerAnswerSink {
 public:
  void OnAnswer(const RequestRef request, const LinkFrame &frame) override {
    if (frame.is_result())
      ids.push_back(request.request_id);
  }
  void OnLinkLost(RequestRef, const LinkLost &) override {}
  std::vector<std::uint64_t> ids;
};

class PortUrgent final : public UrgentSender {
 public:
  explicit PortUrgent(EngineLinkPort &l1) : l1_(l1) {}
  std::variant<std::uint64_t, TypedError> ReserveL1RequestId() override { return l1_.ReserveRequestId(); }
  std::variant<std::span<const std::uint8_t>, TypedError> EncodeStop(const OutgoingRequest &, std::uint64_t,
                                                                     std::optional<RunId>) override {
    return std::span<const std::uint8_t>(command_);
  }
  std::variant<std::uint64_t, TypedError> SendStop(std::span<const std::uint8_t>, std::uint64_t, RunId) override {
    return seq++;
  }
  std::uint64_t seq{1U};

 private:
  EngineLinkPort &l1_;
  std::array<std::uint8_t, 4> command_{};
};

TEST(EngineLinkPort, AnL1ResultBeforeItsStopsUrgentAcceptanceIsHeldThenGoesOnInOrder_OD541) {
  FakeClock clock;
  RecordingLog log;
  EventLoop loop(clock, log);
  Pair pair;
  EngineLinkPort port(LinkId::kExecutionHost, pair.engine, kSmallLink, std::string(kStart), loop);
  PortUrgent urgent(port);
  loop.AttachLink(LinkId::kExecutionHost, port);
  loop.AttachUrgent(urgent);
  StopAnswers sink;
  static const manyforge::link::CellStopCommandIn stop_body{};
  OutgoingRequest stop;
  stop.frame = OutgoingRequest::L1{{}, {manyforge::link::L1Request::cell_cell_stop, &stop_body}};
  const auto stopped = loop.SendOwnerRequest(std::nullopt, stop, sink);
  ASSERT_TRUE(std::holds_alternative<RequestRef>(stopped));
  const auto probed = loop.SendOwnerRequest(std::nullopt, Probe(), sink);
  ASSERT_TRUE(std::holds_alternative<RequestRef>(probed));
  const std::uint64_t stop_id = std::get<RequestRef>(stopped).request_id;
  const std::uint64_t probe_id = std::get<RequestRef>(probed).request_id;
  EXPECT_EQ(probe_id, stop_id + 1U);  // one numbering
  pair.Send(Hello(), 4'096U);
  port.OnReadable(loop);
  const auto refusal = el::CodeError("execution_command_invalid", std::nullopt, "execution_host");
  pair.Send(*el::EncodeRefusal(el::Link::kL1, stop_id, refusal), 4'096U);
  pair.Send(*el::EncodeRefusal(el::Link::kL1, probe_id, refusal), 4'096U);
  port.OnReadable(loop);  // the Stop's result: held
  port.OnReadable(loop);  // nothing read behind it
  EXPECT_TRUE(sink.ids.empty());
  ASSERT_TRUE(loop.UrgentAccepted(1U));
  EXPECT_EQ(sink.ids, (std::vector<std::uint64_t>{stop_id}));
  port.OnReadable(loop);  // reading resumed
  EXPECT_EQ(sink.ids, (std::vector<std::uint64_t>{stop_id, probe_id}));
}

}  // namespace
