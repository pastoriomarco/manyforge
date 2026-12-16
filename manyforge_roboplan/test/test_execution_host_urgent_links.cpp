// The execution host's urgent-control links (OD-541): one reader thread
// (`mf_urgent_links`) over three socketpairs (Manager, Headless, Program
// engine), here driven over test socketpairs against a claimed Kernel.
// The runtime-scale change's deferred reply on Headless's link is covered by
// test_execution_host_io_output_lane.cpp (it needs the deferred lanes).
#include "execution_host_surface.hpp"
#include "resource_addressed_kernel_test_fixture.hpp"
#include "urgent_link_client.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend::host_detail {

struct ExecutionHostUrgentLinksTestAccess {
  static void Run(ExecutionCommandSurface &surface, std::stop_token stop) { surface.RunUrgentLinks(stop); }
  /// One frame of `link`, as the reader serves it (on the calling thread).
  static void Serve(ExecutionCommandSurface &surface, const std::size_t link) {
    alignas(8) static thread_local std::array<std::uint8_t, kMaxUrgentFrameBytes> buffer;
    surface.ServeUrgentFrame(link, POLLIN, buffer.data());
  }
  static bool Failed(const ExecutionCommandSurface &surface) {
    return surface.urgent_link_failed_.load(std::memory_order_acquire);
  }
  static core::ErrorDTO LostError(const ExecutionCommandSurface &surface) { return surface.UrgentLinkLostError(); }
};

namespace {

using Access = ExecutionHostUrgentLinksTestAccess;
using Value = content_identity::CanonicalValue;
constexpr std::size_t kHeadless = 1U;
// Only the test's own bound; the product has none.
constexpr auto kTestBound = std::chrono::seconds(10);

class RunDirectory {
 public:
  RunDirectory() {
    char pattern[] = "/tmp/mf-urgent-XXXXXX";
    const char *directory = ::mkdtemp(pattern);
    if (directory == nullptr) throw std::runtime_error("could not make host test socket directory");
    path = directory;
  }
  ~RunDirectory() {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
  std::filesystem::path path;
};

/// A Stop of every operation (`stop_all`) under request key `key`.
std::string StopAll(const std::uint64_t key) {
  std::array<char, 33> text{};
  std::snprintf(text.data(), text.size(), "%032llx", static_cast<unsigned long long>(key));
  return content_identity::canonical_json(Value(Value::Object{
      {"api_version", Value("manyforge.execution_command.v5")},
      {"attribution", Value(Value::Object{{"assurance", Value("unverified")},
                                          {"principal_id", Value(nullptr)},
                                          {"transport", Value("internal")}})},
      {"command", Value("stop_all")},
      {"request", Value(Value::Object{{"request_context",
                                       Value(Value::Object{{"request_key", Value(std::string(text.data()))},
                                                           {"source_label", Value("test")}})}})}}));
}

/// The accepted Stop's event id; nullopt for a refusal.
std::optional<std::uint64_t> AcceptedEvent(const std::string &reply_json) {
  if (reply_json.empty()) return std::nullopt;
  const auto reply = content_identity::parse_canonical_json(reply_json);
  const auto *accepted = reply.find_object_member("accepted");
  if (accepted == nullptr) return std::nullopt;
  const auto *event = accepted->find_object_member("event_id");
  if (event == nullptr || !event->is_number()) return std::nullopt;
  return static_cast<std::uint64_t>(event->as_number());
}

std::string RefusalCode(const std::string &reply_json) {
  if (reply_json.empty()) return {};
  const auto reply = content_identity::parse_canonical_json(reply_json);
  const auto *error = reply.find_object_member("error");
  const auto *code = error == nullptr ? nullptr : error->find_object_member("code");
  return code == nullptr || !code->is_string() ? std::string() : code->as_string();
}

/// The host's close frame's error code; empty when the next frame is not one.
std::string CloseCode(const UrgentClient &client) {
  while (auto received = client.Receive()) {
    const auto &frame = received->frame();
    if (frame.body_type() == link::UrgentBody::hello) continue;
    const auto *close = frame.body_as_close();
    return close == nullptr ? std::string() : close->error()->code()->str();
  }
  return {};
}

/// An idle claimed Kernel's surface with the Manager's and Headless's urgent
/// links (the test keeps the producers' ends); `kernel_ready` false: no
/// Kernel is installed yet.
struct UrgentSurface {
  core::FakeClock clock;
  core::ManualScheduler scheduler;
  FakeParticipantEngine participant;
  FakeOperationJournal journal;
  std::unique_ptr<core::ResourceAddressedExecutionKernel> kernel = make_claimed_kernel(
      {registration(make_binding("arm", "execution.trajectory.execute", core::CoordinateKind::kAngular),
                    participant)},
      clock, scheduler, journal, {core::kTestApplicationStartId, core::CellId("cell.test"), 8U});
  RunDirectory run;
  ExecutionCompositionAccess access;
  component_manager::detail::ManagerLivenessCommandAdmission admission;
  FileDescriptor manager;
  FileDescriptor headless;
  std::optional<ExecutionCommandSurface> surface;

  explicit UrgentSurface(const bool kernel_ready = true) {
    if (kernel_ready) access.addressed_kernel.store(kernel.get());
    UrgentLinkFds host;
    for (auto [producer, host_end] : {std::pair{&manager, &host.manager}, std::pair{&headless, &host.headless}}) {
      int pair[2] = {-1, -1};
      if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) != 0)
        throw std::runtime_error("urgent test socketpair");
      *producer = FileDescriptor(pair[0]);
      *host_end = pair[1];
    }
    surface.emplace(run.path, access, admission, core::kTestApplicationStartId, std::filesystem::path{}, host);
  }

  /// Starts the reader thread (the surface's Run does the same).
  [[nodiscard]] std::jthread StartReader() {
    return std::jthread([this](std::stop_token stop) { Access::Run(*surface, stop); });
  }

  /// Waits (test bound) until a link loss ended the reader.
  [[nodiscard]] bool WaitFailed() const {
    const auto deadline = std::chrono::steady_clock::now() + kTestBound;
    while (!Access::Failed(*surface)) {
      if (std::chrono::steady_clock::now() >= deadline) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
  }
};

// C22: the host greets each attached link once; a producer's Hello opens its
// link, after which a Stop is accepted and answered on the same link with
// its request_seq.
TEST(ExecutionHostUrgentLinks, HelloThenStopIsAcceptedAndAnsweredWithItsSequence) {
  UrgentSurface host;
  auto reader = host.StartReader();
  const UrgentClient client(host.headless.get(), link::UrgentProducer::headless, false);
  const auto hello = client.Receive();
  ASSERT_TRUE(hello.has_value());
  ASSERT_EQ(hello->frame().body_type(), link::UrgentBody::hello);
  EXPECT_EQ(hello->frame().body_as_hello()->producer(), link::UrgentProducer::headless);
  EXPECT_EQ(hello->frame().body_as_hello()->schema_version(), link::catalog::kUrgentFrameSchemaVersion);
  client.SendHello(link::UrgentProducer::headless);
  EXPECT_TRUE(AcceptedEvent(client.Exchange(41U, StopAll(1U))).has_value());
  EXPECT_FALSE(Access::Failed(*host.surface));
}

// Before the cell Kernel is installed a Stop is refused, not queued.
TEST(ExecutionHostUrgentLinks, AStopBeforeTheKernelIsReadyIsRefused) {
  UrgentSurface host(false);
  auto reader = host.StartReader();
  const UrgentClient client(host.headless.get());
  EXPECT_EQ(RefusalCode(client.Exchange(1U, StopAll(1U))), "execution_owner_not_ready");
  EXPECT_FALSE(Access::Failed(*host.surface));
}

// OD-541 amendment 2026-12-10: one frame per ready source per turn. With the
// Manager's link flooded before the reader starts, Headless's Stop is served
// within the first turns: at most two Manager Stops take an earlier event.
TEST(ExecutionHostUrgentLinks, AFloodingSourceDoesNotHoldUpAnother) {
  constexpr std::uint64_t kFlood = 32U;
  UrgentSurface host;
  const UrgentClient manager(host.manager.get(), link::UrgentProducer::manager);
  for (std::uint64_t seq = 1U; seq <= kFlood; ++seq) manager.Send(seq, StopAll(1000U + seq));
  const UrgentClient headless(host.headless.get());
  headless.Send(7U, StopAll(1U));
  auto reader = host.StartReader();
  const auto own = headless.NextReply();
  ASSERT_TRUE(own.has_value());
  EXPECT_EQ(own->first, 7U);
  const auto headless_event = AcceptedEvent(own->second);
  ASSERT_TRUE(headless_event.has_value()) << own->second;
  std::size_t earlier = 0U;
  for (std::uint64_t seq = 1U; seq <= kFlood; ++seq) {
    const auto reply = manager.NextReply();
    ASSERT_TRUE(reply.has_value());
    EXPECT_EQ(reply->first, seq);
    const auto event = AcceptedEvent(reply->second);
    ASSERT_TRUE(event.has_value()) << reply->second;
    if (*event < *headless_event) ++earlier;
  }
  EXPECT_LE(earlier, 2U);
  EXPECT_FALSE(Access::Failed(*host.surface));
}

// C21: a frame that does not verify, an oversized one, a first frame that is
// not the link's Hello and a second Hello: the host sends its close frame
// and the link's loss ends the host (a component fault).
TEST(ExecutionHostUrgentLinks, ADefectiveFrameClosesTheLinkAndEndsTheHost) {
  struct Case {
    const char *name;
    std::vector<std::uint8_t> frame;
    bool hello_first;
    const char *code;
    core::ErrorReason reason;
  };
  std::vector<Case> cases;
  cases.push_back({"not verified", std::vector<std::uint8_t>(24U, 0xA5U), true, "execution_command_invalid",
                   core::ErrorReason::frame_not_verified});
  cases.push_back({"oversized", std::vector<std::uint8_t>(kMaxUrgentFrameBytes + 1U, 0U), true,
                   "execution_command_oversized", core::ErrorReason::frame_not_verified});
  cases.push_back({"request before hello", UrgentClient::RequestFrame(1U, StopAll(1U)), false,
                   "execution_command_invalid", core::ErrorReason::frame_not_verified});
  {
    flatbuffers::FlatBufferBuilder fbb;
    const auto body = link::CreateUrgentHello(fbb, link::catalog::kUrgentFrameSchemaVersion,
                                              link::UrgentProducer::headless);
    link::FinishUrgentFrameBuffer(fbb, link::CreateUrgentFrame(fbb, link::UrgentBody::hello, body.Union()));
    cases.push_back({"second hello", {fbb.GetBufferPointer(), fbb.GetBufferPointer() + fbb.GetSize()}, true,
                     "execution_command_invalid", core::ErrorReason::frame_not_verified});
  }
  for (const auto &test : cases) {
    SCOPED_TRACE(test.name);
    UrgentSurface host;
    auto reader = host.StartReader();
    const UrgentClient client(host.headless.get(), link::UrgentProducer::headless, test.hello_first);
    client.SendRaw(test.frame);
    EXPECT_EQ(CloseCode(client), test.code);
    ASSERT_TRUE(host.WaitFailed());
    const auto lost = Access::LostError(*host.surface);
    EXPECT_EQ(lost.code, "urgent_link_lost");
    EXPECT_EQ(lost.reason, test.reason);
    // The host shut the link down after its close frame.
    EXPECT_FALSE(client.Receive().has_value());
  }
}

// A producer that closes its end (it exited) ends the host.
TEST(ExecutionHostUrgentLinks, APeerClosedLinkEndsTheHost) {
  UrgentSurface host;
  auto reader = host.StartReader();
  {
    const UrgentClient client(host.headless.get());
    // Close after the host sends its Hello so the reader observes EOF.
    const auto hello = client.Receive();
    ASSERT_TRUE(hello.has_value());
    ASSERT_EQ(hello->frame().body_type(), link::UrgentBody::hello);
  }
  host.headless = FileDescriptor();
  ASSERT_TRUE(host.WaitFailed());
  const auto lost = Access::LostError(*host.surface);
  EXPECT_EQ(lost.code, "urgent_link_lost");
  EXPECT_EQ(lost.reason, core::ErrorReason::closed_by_peer);
}

// Rule 4 (OD-541 (3)): the Stop's acceptance path, from the frame's receipt
// to its reply, allocates nothing once warm, idle or covering live work.
TEST(ExecutionHostUrgentLinks, TheStopAcceptancePathDoesNotAllocate) {
  UrgentSurface host;
  const UrgentClient client(host.headless.get());
  Access::Serve(*host.surface, kHeadless);  // the Hello
  client.Send(1U, StopAll(1U));
  Access::Serve(*host.surface, kHeadless);  // warm-up
  const auto warm = client.NextReply();
  ASSERT_TRUE(warm.has_value());
  ASSERT_TRUE(AcceptedEvent(warm->second).has_value()) << warm->second;
  client.Send(2U, StopAll(2U));
  const auto allocations = AllocationsDuring([&] { Access::Serve(*host.surface, kHeadless); });
  const auto reply = client.NextReply();
  ASSERT_TRUE(reply.has_value());
  EXPECT_TRUE(AcceptedEvent(reply->second).has_value()) << reply->second;
  EXPECT_EQ(allocations, 0U);
  EXPECT_FALSE(Access::Failed(*host.surface));
}

TEST(ExecutionHostUrgentLinks, CoveringALiveOperationAndReplayingItsStopDoNotAllocate) {
  // Warm the reader's encoders without covering a participant or putting
  // the measured operation's Program on hold.
  {
    UrgentSurface idle;
    const UrgentClient client(idle.headless.get());
    Access::Serve(*idle.surface, kHeadless);
    client.Send(1U, StopAll(1U));
    Access::Serve(*idle.surface, kHeadless);
    const auto warm = client.NextReply();
    ASSERT_TRUE(warm.has_value());
    ASSERT_TRUE(AcceptedEvent(warm->second).has_value()) << warm->second;
  }

  UrgentSurface host;
  const UrgentClient client(host.headless.get());
  Access::Serve(*host.surface, kHeadless);
  const auto operation = host.kernel->execute(motion_operation("request.urgent.live"));
  ASSERT_TRUE(operation.ok()) << core::ErrorJson(operation.error());
  // A Stop before dispatch can retire the operation without covering it.
  ASSERT_TRUE(wait_until([&] {
    core::StopControlExecutorTestAccess::WakeAfterClockAdvance(*host.kernel);
    return host.participant.execute_calls.load() >= 1;
  }));

  // A new transport sequence with the same request key replays the
  // original participant and started flag without fencing a second time.
  const auto command = StopAll(2U);
  std::uint64_t event_id = 0U;
  for (const auto seq : {1U, 2U}) {
    SCOPED_TRACE(seq);
    client.Send(seq, command);
    const auto allocations = AllocationsDuring([&] { Access::Serve(*host.surface, kHeadless); });
    EXPECT_EQ(allocations, 0U);
    ASSERT_FALSE(Access::Failed(*host.surface));
    const auto frame = client.Receive();
    ASSERT_TRUE(frame.has_value());
    const auto *reply = frame->frame().body_as_reply();
    ASSERT_NE(reply, nullptr);
    EXPECT_EQ(reply->request_seq(), seq);
    const auto *bytes = reply->reply();
    flatbuffers::Verifier verifier(bytes->data(), bytes->size());
    ASSERT_TRUE(link::VerifyExecutionReplyBuffer(verifier));
    const auto *answer = link::GetExecutionReply(bytes->data());
    ASSERT_TRUE(answer->ok());
    ASSERT_NE(answer->reply_as_stop_all(), nullptr);
    const auto *accepted = answer->reply_as_stop_all()->accepted();
    ASSERT_EQ(accepted->covered()->size(), 1U);
    const auto *covered = accepted->covered()->Get(0);
    EXPECT_EQ(covered->operation_id(), operation.value().operation_id.value());
    EXPECT_EQ(covered->participant_ordinal(), 1U);
    EXPECT_TRUE(covered->started());
    EXPECT_EQ(host.participant.addressed_stop_fence_calls.load(), 1);
    if (seq == 1U) {
      EXPECT_EQ(accepted->replay_status(), link::RequestReplayStatus::accepted_new);
      event_id = accepted->event_id();
      EXPECT_NE(event_id, 0U);
    } else {
      EXPECT_EQ(accepted->replay_status(), link::RequestReplayStatus::replayed_exact);
      EXPECT_EQ(accepted->event_id(), event_id);
    }
  }
}

template <typename Work>
void ReportTiming(const char *label, Work &&work) {
  constexpr std::size_t kWarmup = 100U;
  constexpr std::size_t kSamples = 1000U;
  for (std::size_t index = 0U; index < kWarmup; ++index) work(index);
  std::vector<std::int64_t> samples;
  samples.reserve(kSamples);
  for (std::size_t index = 0U; index < kSamples; ++index) {
    const auto start = std::chrono::steady_clock::now();
    work(kWarmup + index);
    samples.push_back(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
  }
  std::sort(samples.begin(), samples.end());
  std::printf("[urgent-ingress-timing] %-40s median %8.1f us  p99 %8.1f us  max %8.1f us\n", label,
              static_cast<double>(samples[kSamples / 2U]) / 1000.0,
              static_cast<double>(samples[kSamples * 99U / 100U]) / 1000.0,
              static_cast<double>(samples.back()) / 1000.0);
}

// Measurement, not a check: a Stop's round trip on Headless's link (send,
// reader, Kernel acceptance, reply), idle and with the Manager's link
// flooded by Stops at the same time.
TEST(ExecutionHostUrgentLinks, DISABLED_UrgentIngressLatency) {
  UrgentSurface host;
  auto reader = host.StartReader();
  const UrgentClient headless(host.headless.get());
  const UrgentClient manager(host.manager.get(), link::UrgentProducer::manager);
  ReportTiming("headless stop_all, idle", [&](const std::size_t index) {
    ASSERT_TRUE(AcceptedEvent(headless.Exchange(index + 1U, StopAll(index + 1U))).has_value());
  });
  std::atomic<bool> flooding{true};
  std::jthread flood([&] {
    std::uint64_t seq = 0U;
    while (flooding.load(std::memory_order_relaxed)) {
      ++seq;
      if (!AcceptedEvent(manager.Exchange(seq, StopAll(1'000'000U + seq))).has_value()) return;
    }
  });
  ReportTiming("headless stop_all, manager link flooded", [&](const std::size_t index) {
    ASSERT_TRUE(AcceptedEvent(headless.Exchange(10'000U + index, StopAll(10'000U + index))).has_value());
  });
  flooding.store(false, std::memory_order_relaxed);
  flood.join();
  EXPECT_FALSE(Access::Failed(*host.surface));
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail
