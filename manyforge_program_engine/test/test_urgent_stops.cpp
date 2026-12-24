// OD-541 (the Engine cross-link; (2), (5)): the engine's Stops on its urgent
// link, each with its logical L1 route.
//
// - Both orderings: the acceptance before the L1 result (the result goes on
//   at once) and after it (L1's frame is held until the acceptance).
// - A refused acceptance is the route's result; the route ends.
// - The urgent link's end: a held L1 result is the Stop's outcome; every
//   other Stop without its acceptance, sent or queued, is `unknown` (never
//   re-sent), and L1's late answer of a sent one is dropped; the engine's
//   link fault is latched.
// - One Stop per producer awaits its acceptance; the next wait in its FIFO,
//   in order; a run's Stops are their own producer.
// - Sending a Stop (at once or queued) and taking its acceptance allocate
//   nothing (C2; the global operator new is replaced and counted here).

#include "engine_test_support.hpp"

#include "manyforge_program_engine/event_loop.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <gtest/gtest.h>

#include <sys/eventfd.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cstdlib>
#include <new>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

std::atomic<std::size_t> g_allocations{0U};
thread_local bool g_counting = false;

}  // namespace

[[gnu::noinline]] void *operator new(const std::size_t size) {
  if (g_counting)
    g_allocations.fetch_add(1U, std::memory_order_relaxed);
  if (void *block = std::malloc(size == 0U ? 1U : size))
    return block;
  throw std::bad_alloc();
}
void *operator new[](const std::size_t size) { return operator new(size); }
[[gnu::noinline]] void operator delete(void *block) noexcept { std::free(block); }
[[gnu::noinline]] void operator delete[](void *block) noexcept { std::free(block); }
[[gnu::noinline]] void operator delete(void *block, std::size_t) noexcept { std::free(block); }
[[gnu::noinline]] void operator delete[](void *block, std::size_t) noexcept { std::free(block); }
// The nothrow forms too: the library takes its temporary buffers with them, and a
// block must be freed by the allocator that gave it.
[[gnu::noinline]] void *operator new(const std::size_t size, const std::nothrow_t &) noexcept {
  try {
    return operator new(size);
  } catch (const std::bad_alloc &) {
    return nullptr;
  }
}
[[gnu::noinline]] void *operator new[](const std::size_t size, const std::nothrow_t &tag) noexcept {
  return operator new(size, tag);
}
[[gnu::noinline]] void operator delete(void *block, const std::nothrow_t &) noexcept { operator delete(block); }
[[gnu::noinline]] void operator delete[](void *block, const std::nothrow_t &) noexcept { operator delete(block); }

namespace manyforge::program_engine {
namespace {

namespace el = engine_link;
namespace codes = core::error_codes;

class Counting {
 public:
  Counting() : start_(g_allocations.load()) { g_counting = true; }
  ~Counting() { g_counting = false; }
  [[nodiscard]] std::size_t made() const { return g_allocations.load() - start_; }

 private:
  std::size_t start_;
};

/// L1: ids only (the Stops do not go here).
class IdSender final : public RequestSender {
 public:
  std::variant<std::uint64_t, TypedError> Send(const OutgoingRequest &, std::optional<RunId>,
                                               const link::NodeAddressIn *) override {
    ++l1_frames;
    return next++;
  }
  void SendRunCapacity(RunId, std::uint32_t, bool) override {}
  std::uint64_t next{1U};
  int l1_frames{0};
};

/// The urgent link: shares L1's ids, records each sent Stop in reserved
/// room, allocates nothing.
class FakeUrgent final : public UrgentSender {
 public:
  explicit FakeUrgent(IdSender &l1) : l1_(l1) { sent.reserve(256U); }
  std::variant<std::uint64_t, TypedError> ReserveL1RequestId() override { return l1_.next++; }
  std::variant<std::span<const std::uint8_t>, TypedError> EncodeStop(const OutgoingRequest &, const std::uint64_t,
                                                                     const std::optional<RunId>) override {
    return std::span<const std::uint8_t>(command_);
  }
  std::variant<std::uint64_t, TypedError> SendStop(const std::span<const std::uint8_t> command,
                                                   const std::uint64_t l1_request_id, const RunId run) override {
    if (refuse)
      return TypedError::Make(codes::kExecutionOwnerConnectionLost, ErrorReason::peer_stopped_reading);
    EXPECT_EQ(command.size(), command_.size());
    sent.push_back(Sent{l1_request_id, next_seq, run});
    return next_seq++;
  }
  struct Sent {
    std::uint64_t l1_request_id{};
    std::uint64_t seq{};
    RunId run{};
  };
  std::vector<Sent> sent;
  bool refuse{false};

 private:
  IdSender &l1_;
  std::uint64_t next_seq{1U};
  std::array<std::uint8_t, 24> command_{1, 2, 3};
};

/// The Stops' owner: every answer and loss, in reserved room.
class StopSink final : public OwnerAnswerSink {
 public:
  StopSink() {
    results.reserve(64U);
    lost.reserve(64U);
  }
  void OnAnswer(const RequestRef request, const LinkFrame &frame) override {
    if (!frame.is_result())
      return;
    const link::LinkError *refusal = frame.refusal();
    results.emplace_back(request.request_id, refusal == nullptr ? std::string() : refusal->code()->str());
  }
  void OnLinkLost(const RequestRef request, const LinkLost &) override { lost.push_back(request.request_id); }
  std::vector<std::pair<std::uint64_t, std::string>> results;
  std::vector<std::uint64_t> lost;
};

/// L1 as the loop sees it when it holds a frame: leaves the epoll set, then
/// hands the kept frame on at its release.
class HeldSource final : public LoopSource {
 public:
  HeldSource() : fd_(::eventfd(0U, EFD_CLOEXEC)) {}
  ~HeldSource() override { ::close(fd_); }
  [[nodiscard]] int fd() const noexcept override { return fd_; }
  void OnReadable(EventLoop &) override {}
  void OnHeldReleased(EventLoop &loop) override {
    ++released;
    loop.AddSource(*this);
    loop.Arrive(*LinkFrame::Of(LinkId::kExecutionHost, kept));
  }
  std::string kept;
  int released{0};

 private:
  int fd_;
};

class FaultClient final : public LoopClient {
 public:
  void OnOperatorCommand(OperatorCommand) override {}
  void OnLinkClosed(const LinkLost &lost) override { closed.push_back(lost.link); }
  std::vector<LinkId> closed;
};

/// The host's L1 result of `request_id` (a refusal of its own: any result).
[[nodiscard]] std::string L1Result(const std::uint64_t request_id) {
  return *el::EncodeRefusal(el::Link::kL1, request_id,
                            el::CodeError(codes::kExecutionCommandInvalid, std::nullopt, "execution_host"));
}

[[nodiscard]] OutgoingRequest StopRun() {
  // Today's members (cycle_owner.cpp, the Reset's Program Stop).
  static const link::RequestContextIn kContext{"reset-key", "manyforge_behavior"};
  static const link::ProgramRunEndIntentIn kIntent{&kContext, 7U};
  static const link::StopProgramRunCommandIn kBody{AttributionOf(link::L1Request::run_stop_program_run), &kIntent};
  OutgoingRequest request;
  request.frame = OutgoingRequest::L1{{}, {link::L1Request::run_stop_program_run, &kBody}};
  request.run_work = true;
  return request;
}

struct Rig {
  Rig() : loop(clock, log), urgent(l1) {
    loop.AttachLink(LinkId::kExecutionHost, l1);
    loop.AttachUrgent(urgent);
    loop.AddSource(source);
    loop.SetClient(client);
  }
  RequestRef Stop() {
    auto sent = loop.SendOwnerRequest(std::nullopt, StopRun(), sink);
    EXPECT_TRUE(std::holds_alternative<RequestRef>(sent));
    return std::get<RequestRef>(sent);
  }
  /// L1 delivers the host's result of `ref` as the port does (Admit, then
  /// held or handed on): true when it was held.
  bool L1Delivers(const RequestRef ref) {
    source.kept = L1Result(ref.request_id);
    const auto frame = LinkFrame::Of(LinkId::kExecutionHost, source.kept);
    EXPECT_EQ(loop.Admit(*frame), std::nullopt);
    if (loop.HoldForUrgent(*frame, source))
      return true;
    loop.Arrive(*frame);
    return false;
  }

  test::FakeClock clock;
  test::RecordingLog log;
  EventLoop loop;
  IdSender l1;
  FakeUrgent urgent;
  HeldSource source;
  FaultClient client;
  StopSink sink;
};

TEST(UrgentStops, AStopTakesItsL1RouteAndLeavesOnTheUrgentLink) {
  Rig rig;
  const RequestRef stop = rig.Stop();
  EXPECT_EQ(stop.link, LinkId::kExecutionHost);
  EXPECT_EQ(rig.l1.l1_frames, 0);  // nothing on L1
  ASSERT_EQ(rig.urgent.sent.size(), 1U);
  EXPECT_EQ(rig.urgent.sent[0].l1_request_id, stop.request_id);
}

TEST(UrgentStops, AcceptanceBeforeTheL1ResultLetsTheResultOnAtOnce) {
  Rig rig;
  const RequestRef stop = rig.Stop();
  ASSERT_TRUE(rig.loop.UrgentAccepted(rig.urgent.sent[0].seq));
  EXPECT_FALSE(rig.L1Delivers(stop));
  ASSERT_EQ(rig.sink.results.size(), 1U);
  EXPECT_EQ(rig.sink.results[0].first, stop.request_id);
  EXPECT_EQ(rig.source.released, 0);
}

TEST(UrgentStops, AnL1ResultBeforeTheAcceptanceIsHeldUntilIt) {
  Rig rig;
  const RequestRef stop = rig.Stop();
  EXPECT_TRUE(rig.L1Delivers(stop));
  EXPECT_TRUE(rig.sink.results.empty());
  ASSERT_TRUE(rig.loop.UrgentAccepted(rig.urgent.sent[0].seq));
  EXPECT_EQ(rig.source.released, 1);
  ASSERT_EQ(rig.sink.results.size(), 1U);
  EXPECT_EQ(rig.sink.results[0].first, stop.request_id);
}

TEST(UrgentStops, ARefusedAcceptanceIsTheRoutesResultAndEndsIt) {
  Rig rig;
  const RequestRef stop = rig.Stop();
  const TypedError refusal = TypedError::Make(codes::kEngineLinkCapacityExceeded);
  ASSERT_TRUE(rig.loop.UrgentRefused(rig.urgent.sent[0].seq, refusal.error()));
  ASSERT_EQ(rig.sink.results.size(), 1U);
  EXPECT_EQ(rig.sink.results[0], std::make_pair(stop.request_id, std::string(codes::kEngineLinkCapacityExceeded)));
  // The route is released: an L1 answer for it would break the link rules.
  const std::string late = L1Result(stop.request_id);
  EXPECT_NE(rig.loop.Admit(*LinkFrame::Of(LinkId::kExecutionHost, late)), std::nullopt);
  // The producer is free: the next Stop leaves at once.
  rig.Stop();
  EXPECT_EQ(rig.urgent.sent.size(), 2U);
}

TEST(UrgentStops, AnAcceptanceNoStopAwaitsIsRefused) {
  Rig rig;
  EXPECT_FALSE(rig.loop.UrgentAccepted(1U));
  rig.Stop();
  EXPECT_FALSE(rig.loop.UrgentAccepted(rig.urgent.sent[0].seq + 1U));
  EXPECT_TRUE(rig.loop.UrgentAccepted(rig.urgent.sent[0].seq));
  EXPECT_FALSE(rig.loop.UrgentAccepted(rig.urgent.sent[0].seq));  // once
}

TEST(UrgentStops, OneStopPerProducerAwaitsItsAcceptanceTheNextWaitInOrder) {
  Rig rig;
  const RequestRef a = rig.Stop();
  const RequestRef b = rig.Stop();
  const RequestRef c = rig.Stop();
  ASSERT_EQ(rig.urgent.sent.size(), 1U);
  EXPECT_EQ(rig.urgent.sent[0].l1_request_id, a.request_id);
  ASSERT_TRUE(rig.loop.UrgentAccepted(rig.urgent.sent[0].seq));
  ASSERT_EQ(rig.urgent.sent.size(), 2U);
  EXPECT_EQ(rig.urgent.sent[1].l1_request_id, b.request_id);
  // A queued Stop's answers cannot come before its send; the awaiting one's
  // result frees the slot as well (L1 held it until its acceptance).
  EXPECT_TRUE(rig.L1Delivers(b));
  ASSERT_TRUE(rig.loop.UrgentAccepted(rig.urgent.sent[1].seq));
  ASSERT_EQ(rig.urgent.sent.size(), 3U);
  EXPECT_EQ(rig.urgent.sent[2].l1_request_id, c.request_id);
  EXPECT_EQ(rig.sink.results.size(), 1U);
}

TEST(UrgentStops, ARunsStopsAreTheirOwnProducer) {
  test::Engine engine;
  StopSink sink;
  engine.Open(7U, test::Leaf("a"));
  auto in_run = engine.loop.SendOwnerRequest(RunId{7U}, StopRun(), sink);
  auto outside = engine.loop.SendOwnerRequest(std::nullopt, StopRun(), sink);
  ASSERT_TRUE(std::holds_alternative<RequestRef>(in_run));
  ASSERT_TRUE(std::holds_alternative<RequestRef>(outside));
  // Neither waits for the other's acceptance.
  std::size_t urgent = 0U;
  for (const auto &sent : engine.host.sent)
    urgent += sent.urgent_seq.has_value() ? 1U : 0U;
  EXPECT_EQ(urgent, 2U);
  // A second Stop of the run waits for the first's acceptance.
  auto second = engine.loop.SendOwnerRequest(RunId{7U}, StopRun(), sink);
  ASSERT_TRUE(std::holds_alternative<RequestRef>(second));
  EXPECT_EQ(engine.host.sent.size(), 2U);
  const std::uint64_t first_seq = *engine.host.sent.front().urgent_seq;
  ASSERT_TRUE(engine.loop.UrgentAccepted(first_seq));
  ASSERT_EQ(engine.host.sent.size(), 3U);
  EXPECT_EQ(engine.host.sent.back().request_id, std::get<RequestRef>(second).request_id);
}

TEST(UrgentStops, TheUrgentLinksEndKeepsAHeldL1ResultAsTheOutcome) {
  Rig rig;
  const RequestRef stop = rig.Stop();
  EXPECT_TRUE(rig.L1Delivers(stop));
  rig.loop.UrgentLinkClosed(el::LinkClosed{"execution_owner_connection_lost", el::CloseCause::kPeerClosed, {}});
  EXPECT_EQ(rig.source.released, 1);
  ASSERT_EQ(rig.sink.results.size(), 1U);
  EXPECT_EQ(rig.sink.results[0].first, stop.request_id);
  EXPECT_TRUE(rig.sink.lost.empty());
  // A component fault (OD-541 (5)): latched as the execution owner's link.
  EXPECT_EQ(rig.client.closed, std::vector<LinkId>{LinkId::kExecutionHost});
}

TEST(UrgentStops, TheUrgentLinksEndAfterAHeldAcceptedNoticeLetsTheResultThrough) {
  Rig rig;
  const RequestRef stop = rig.Stop();
  // L1's `accepted` notice came before the urgent acceptance: it is held.
  const test::HeldEvent accepted = test::CompleteAcceptedFrame(stop, "run_stop_program_run");
  rig.source.kept = std::string(accepted.message());
  ASSERT_EQ(rig.loop.Admit(accepted.frame()), std::nullopt);
  ASSERT_TRUE(rig.loop.HoldForUrgent(accepted.frame(), rig.source));
  rig.loop.UrgentLinkClosed(el::LinkClosed{"execution_owner_connection_lost", el::CloseCause::kPeerClosed, {}});
  EXPECT_EQ(rig.source.released, 1);
  EXPECT_TRUE(rig.sink.lost.empty());
  // The later result is not held again: no urgent acceptance can release it.
  EXPECT_FALSE(rig.L1Delivers(stop));
  ASSERT_EQ(rig.sink.results.size(), 1U);
  EXPECT_EQ(rig.sink.results[0].first, stop.request_id);
}

TEST(UrgentStops, TheUrgentLinksEndMakesEveryUnacceptedStopUnknownNeverResent) {
  Rig rig;
  const RequestRef sent = rig.Stop();
  const RequestRef queued = rig.Stop();
  rig.loop.UrgentLinkClosed(el::LinkClosed{"execution_owner_connection_lost", el::CloseCause::kPeerClosed, {}});
  EXPECT_EQ(rig.sink.lost, (std::vector<std::uint64_t>{sent.request_id, queued.request_id}));
  EXPECT_EQ(rig.urgent.sent.size(), 1U);  // the queued one never left
  // The sent one's late L1 answer is admitted and dropped.
  EXPECT_FALSE(rig.L1Delivers(sent));
  EXPECT_TRUE(rig.sink.results.empty());
  // The queued one's route ended.
  const std::string late = L1Result(queued.request_id);
  EXPECT_NE(rig.loop.Admit(*LinkFrame::Of(LinkId::kExecutionHost, late)), std::nullopt);
  EXPECT_EQ(rig.client.closed, std::vector<LinkId>{LinkId::kExecutionHost});
}

TEST(UrgentStops, ARefusedSendAddsNoRouteAndKeepsTheProducerFree) {
  Rig rig;
  rig.urgent.refuse = true;
  auto refused = rig.loop.SendOwnerRequest(std::nullopt, StopRun(), rig.sink);
  ASSERT_TRUE(std::holds_alternative<TypedError>(refused));
  EXPECT_EQ(std::get<TypedError>(refused).code(), codes::kExecutionOwnerConnectionLost);
  rig.urgent.refuse = false;
  rig.Stop();
  EXPECT_EQ(rig.urgent.sent.size(), 1U);
}

TEST(UrgentStops, WithoutTheUrgentLinkAStopIsRefused) {
  test::FakeClock clock;
  test::RecordingLog log;
  EventLoop loop(clock, log);
  IdSender l1;
  StopSink sink;
  loop.AttachLink(LinkId::kExecutionHost, l1);
  auto refused = loop.SendOwnerRequest(std::nullopt, StopRun(), sink);
  ASSERT_TRUE(std::holds_alternative<TypedError>(refused));
  EXPECT_EQ(std::get<TypedError>(refused).code(), codes::kExecutionOwnerConnectionLost);
  EXPECT_EQ(l1.l1_frames, 0);
}

TEST(UrgentStops, QueriesAndCancelsStayOnL1) {
  Rig rig;
  static const link::TargetStopMembersIn kQuery{};
  OutgoingRequest query;
  query.frame = OutgoingRequest::L1{{}, {link::L1Request::target_stop, &kQuery}};
  EXPECT_FALSE(IsUrgentStop(query));
  static const link::CancelMembersIn kCancel{};
  OutgoingRequest cancel;
  cancel.frame = OutgoingRequest::L1{{}, {link::L1Request::target_cancel, &kCancel}};
  EXPECT_FALSE(IsUrgentStop(cancel));
  EXPECT_TRUE(IsUrgentStop(StopRun()));
}

TEST(UrgentStops, SendingStopsAndTakingTheirAcceptanceAllocatesNothing_C2) {
  Rig rig;
  // Warm: every path once.
  rig.Stop();
  rig.Stop();
  ASSERT_TRUE(rig.loop.UrgentAccepted(rig.urgent.sent[0].seq));
  ASSERT_TRUE(rig.loop.UrgentAccepted(rig.urgent.sent[1].seq));
  std::size_t made = 0U;
  {
    const Counting counting;
    for (int i = 0; i < 8; ++i) {
      // The sent frame count below checks both the immediate and queued send.
      static_cast<void>(rig.loop.SendOwnerRequest(std::nullopt, StopRun(), rig.sink));
      static_cast<void>(rig.loop.SendOwnerRequest(std::nullopt, StopRun(), rig.sink));
      static_cast<void>(rig.loop.UrgentAccepted(rig.urgent.sent[rig.urgent.sent.size() - 1U].seq));
      static_cast<void>(rig.loop.UrgentAccepted(rig.urgent.sent[rig.urgent.sent.size() - 1U].seq));
    }
    made = counting.made();
  }
  EXPECT_EQ(made, 0U);
  EXPECT_EQ(rig.urgent.sent.size(), 18U);
}

}  // namespace
}  // namespace manyforge::program_engine
