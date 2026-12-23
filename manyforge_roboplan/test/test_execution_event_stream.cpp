// Event subscription stream: the typed MFEV opening (hello each way, then
// subscribe), delivery, resume, gap/snapshot, heartbeat, slow subscriber
// isolation, error frames and shutdown, on a real SEQPACKET socket with an
// in-memory journal. The client side reads as the Manager's RunHostEventStream
// does (marked packets, verified frames).

#include "execution_event_stream.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_private_stream/history_record.hpp>

#include <gtest/gtest.h>

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

namespace link = manyforge::link;
namespace cat = manyforge::link::catalog;
namespace ps = manyforge::private_stream;
using manyforge::core::ExecutionEventChangeSignal;
using manyforge::core::OperationJournalEventDTO;
using manyforge::core::OperationJournalEventPageDTO;
using manyforge::roboplan_backend::host_detail::ExecutionEventProgressRows;
using manyforge::roboplan_backend::host_detail::ExecutionEventStream;
using manyforge::roboplan_backend::host_detail::ExecutionEventStreamSource;
using Builder = flatbuffers::FlatBufferBuilder;
using namespace std::chrono_literals;

constexpr std::string_view kStartId = "00000000000003f9";

template <class T>
flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<T>>> Empty(Builder &fbb) {
  return fbb.CreateVector(static_cast<const flatbuffers::Offset<T> *>(nullptr), 0U);
}

/// A valid state whose one carried-object row's `set_key` is `carried`.
flatbuffers::Offset<link::ExecutionEventState> WriteState(Builder &fbb, const std::string &carried) {
  const auto target = fbb.CreateString("gripper");
  const auto component = fbb.CreateString("lite6_main");
  const auto event = fbb.CreateString("loss-1");
  const auto key = fbb.CreateString(carried);
  const flatbuffers::Offset<link::CarriedObjectLastLoss> row =
      link::CreateCarriedObjectLastLoss(fbb, target, component, event, key);
  const auto losses = fbb.CreateVector(&row, 1U);
  const auto tcp = Empty<link::ActiveTcpRobot>(fbb);
  const auto lost = Empty<link::CarriedObjectLostSignal>(fbb);
  const auto latch = link::CreateCellLatch(fbb, Empty<link::CellLatchCause>(fbb));
  const auto components = Empty<link::ComponentState>(fbb);
  const auto blocks = Empty<link::LinkError>(fbb);
  const auto operations = link::CreateOperationTable(fbb, 0U, Empty<link::OperationTableEntry>(fbb), 0U,
                                                     Empty<link::ResidentOperation>(fbb), 0U);
  const auto jobs = Empty<link::PlanningJobStreamRow>(fbb);
  const auto holds = Empty<link::LinkError>(fbb);
  const auto faults = link::CreateRuntimeFaults(fbb);
  const auto samples = Empty<link::SignalSample>(fbb);
  // health_revision 0; a typed zero, since a literal 0U is also a null
  // StagingProjectionT pointer for the object-API overload.
  const auto staging = link::CreateStagingProjection(fbb, std::uint64_t{0});
  link::ExecutionEventStateBuilder state(fbb);
  state.add_active_tcp_baseline(tcp);
  state.add_carried_object_last_losses(losses);
  state.add_carried_object_lost_signals(lost);
  state.add_cell_latch(latch);
  state.add_component_states(components);
  state.add_execution_blocks(blocks);
  state.add_operations(operations);
  state.add_planning_jobs(jobs);
  state.add_rule_holds(holds);
  state.add_runtime_faults(faults);
  state.add_signal_samples(samples);
  state.add_staging_projection(staging);
  return state.Finish();
}

/// The journal and owner facts the stream reads; `mutex` stands for the
/// owner/journal locks a Stop or control command also takes.
struct FakeOwner final {
  std::mutex mutex;
  std::vector<std::uint64_t> sequences;
  std::string carried = "none";
  std::optional<double> progress;  // One executing operation, or none.
  // The event with this sequence carries a row above the message bound.
  std::uint64_t oversized_sequence = 0;
  // A page read throws this cause (empty: none).
  std::string page_failure;
  // A scripted slow journal-file read: called before a page read that has
  // rows, outside the lock.
  std::function<void()> page_gate;
  std::atomic<int> page_reads{0};
  // The last cursor a Headless subscriber reported as committed.
  std::atomic<std::uint64_t> committed{0};

  ExecutionEventStreamSource Source() {
    return {
        [this](Builder &fbb) {
          std::lock_guard lock(mutex);
          return WriteState(fbb, carried);
        },
        [this](const std::uint64_t after) {
          ++page_reads;
          if (page_gate) {
            bool rows = false;
            {
              std::lock_guard lock(mutex);
              rows = std::any_of(sequences.begin(), sequences.end(),
                                 [&](const auto sequence) { return sequence > after; });
            }
            if (rows) page_gate();
          }
          std::lock_guard lock(mutex);
          if (!page_failure.empty()) throw std::runtime_error(page_failure);
          OperationJournalEventPageDTO page{{}, after, false};
          for (const auto sequence : sequences) {
            if (sequence <= after) continue;
            if (page.events.size() == 16U) {
              page.has_more = true;
              break;
            }
            OperationJournalEventDTO event{};
            event.sequence = sequence;
            event.record_kind = "active_tcp_changed";
            event.occurred_at_utc_ns = 1'786'096'800'000'000'000LL;
            event.payload_digest =
                sequence == oversized_sequence ? std::string(4U * 1024U * 1024U + 1U, 'x') : "digest";
            page.events.push_back(std::move(event));
            page.next_after_sequence = sequence;
          }
          return page;
        },
        [](Builder &fbb, const OperationJournalEventDTO &event) {
          const auto component = fbb.CreateString("lite6_main");
          const auto payload = link::CreateHistActiveTcpChangeV3(fbb, {}, component);
          const auto digest = fbb.CreateString(event.payload_digest);
          const auto kind = fbb.CreateString(event.record_kind);
          link::OperationEventBuilder row(fbb);
          row.add_occurred_at_utc_ns(event.occurred_at_utc_ns);
          row.add_payload_type(link::HistJournalPayload::active_tcp_changed);
          row.add_payload(payload.Union());
          row.add_payload_digest(digest);
          row.add_record_kind(kind);
          row.add_sequence(event.sequence);
          return row.Finish();
        },
        [this](Builder &fbb) {
          std::lock_guard lock(mutex);
          std::vector<flatbuffers::Offset<link::OperationProgress>> rows;
          if (progress) rows.push_back(link::CreateOperationProgress(fbb, 1U, 1U, *progress));
          return ExecutionEventProgressRows{fbb.CreateVector(rows), rows.size()};
        },
        [this](const std::uint64_t cursor) { committed = cursor; }};
  }

  void Append(ExecutionEventChangeSignal &signal, const std::uint64_t sequence) {
    {
      std::lock_guard lock(mutex);
      sequences.push_back(sequence);
    }
    signal.Notify();
  }
};

/// One verified host frame.
struct Message final {
  std::string bytes;
  [[nodiscard]] const link::ExecutionEventFrame &frame() const {
    return *link::GetExecutionEventFrame(bytes.data());
  }
  [[nodiscard]] link::ExecutionEventMessage type() const { return frame().message_type(); }
};

class StreamFixture : public ::testing::Test {
protected:
  void SetUp() override {
    char pattern[] = "/tmp/mf-event-stream-XXXXXX";
    ASSERT_NE(::mkdtemp(pattern), nullptr);
    directory_ = pattern;
    path_ = directory_ + "/execution-events.sock";
    listener_ = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    ASSERT_GE(listener_, 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, path_.c_str(), sizeof(address.sun_path) - 1U);
    ASSERT_EQ(::bind(listener_, reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);
    ASSERT_EQ(::listen(listener_, 16), 0);
    stream_.emplace(owner_.Source(), std::string(kStartId), std::filesystem::path{}, signal_);
    runner_ = std::jthread([this](std::stop_token stop) { stream_->Run(listener_, stop); });
  }

  void TearDown() override {
    runner_ = {};
    ::close(listener_);
    std::filesystem::remove_all(directory_);
  }

  [[nodiscard]] int Connect(const int receive_buffer = 0) const {
    const int client = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (receive_buffer > 0)
      ::setsockopt(client, SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof(receive_buffer));
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, path_.c_str(), sizeof(address.sun_path) - 1U);
    EXPECT_EQ(::connect(client, reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);
    return client;
  }

  /// One client frame as marked packets, as the Manager sends it.
  static void SendFrame(const int client, const link::ExecutionEventMessage type,
                        const std::function<flatbuffers::Offset<void>(Builder &)> &write) {
    Builder fbb(256U);
    const auto message = write(fbb);
    link::FinishExecutionEventFrameBuffer(fbb, link::CreateExecutionEventFrame(fbb, type, message));
    const std::string_view bytes(reinterpret_cast<const char *>(fbb.GetBufferPointer()), fbb.GetSize());
    EXPECT_EQ(ps::SendMessage(client, -1, bytes, cat::kExecutionEventFrameRequestBytes, std::nullopt),
              ps::MessageSent::kSent);
  }

  static void SendHello(const int client, const std::uint32_t schema_version = cat::kExecutionEventFrameSchemaVersion,
                        const link::Role role = link::Role::manager,
                        const std::string_view start_id = "00000000000000aa") {
    SendFrame(client, link::ExecutionEventMessage::hello, [&](Builder &fbb) {
      const auto start = fbb.CreateString(start_id);
      return link::CreateHello(fbb, role, start, schema_version).Union();
    });
  }

  static void SendSubscribe(const int client, const std::uint64_t after) {
    SendFrame(client, link::ExecutionEventMessage::subscribe,
              [&](Builder &fbb) { return link::CreateExecutionEventSubscribe(fbb, after).Union(); });
  }

  /// Hello and subscribe at once (as the Manager), then the host's hello.
  [[nodiscard]] int Subscribe(const std::uint64_t after, const int receive_buffer = 0) const {
    const int client = Connect(receive_buffer);
    SendHello(client);
    SendSubscribe(client, after);
    const auto hello = Receive(client);
    EXPECT_TRUE(hello.has_value());
    if (hello) {
      EXPECT_EQ(hello->type(), link::ExecutionEventMessage::hello);
    }
    return client;
  }

  /// A role session of this application start (its hello names the host's
  /// start id), subscribed after `after`.
  [[nodiscard]] int SubscribeRole(const link::Role role, const std::uint64_t after, const int receive_buffer = 0) const {
    const int client = Connect(receive_buffer);
    SendHello(client, cat::kExecutionEventFrameSchemaVersion, role, kStartId);
    SendSubscribe(client, after);
    const auto hello = Receive(client);
    EXPECT_TRUE(hello.has_value());
    return client;
  }

  /// More rows than one connection's send buffer holds on this host: the
  /// framing asks for a size that net.core.wmem_max caps, and the kernel
  /// charges over 512 bytes a packet.
  void FillPastTheSendBuffer() {
    const int probe = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    int size = 0;
    socklen_t length = sizeof(size);
    static_cast<void>(ps::AtomicResponseCapacity(probe, cat::kExecutionEventFrameAnswerBytes));
    ASSERT_EQ(::getsockopt(probe, SOL_SOCKET, SO_SNDBUF, &size, &length), 0);
    ::close(probe);
    rows_ = std::max<std::uint64_t>(4000U, static_cast<std::uint64_t>(size) / 512U);
    for (std::uint64_t sequence = 1; sequence <= rows_; ++sequence) owner_.sequences.push_back(sequence);
  }

  /// A blocked reader: a full send buffer, a small receive buffer, nothing read yet.
  [[nodiscard]] int BlockedRole(const link::Role role) {
    FillPastTheSendBuffer();
    const int client = SubscribeRole(role, 0, 4096);
    std::this_thread::sleep_for(200ms);  // Its writer is now stuck sending.
    return client;
  }

  /// Every row 1..`last` in order after the snapshot (heartbeats skipped).
  static void ExpectRowsThrough(const int client, const std::uint64_t last) {
    ASSERT_EQ(Next(client, 5000ms).type(), link::ExecutionEventMessage::snapshot);
    for (std::uint64_t sequence = 1; sequence <= last; ++sequence)
      ASSERT_EQ(Sequence(Next(client, 5000ms)), sequence);
  }

  /// The next verified message, or nullopt on timeout or EOF.
  [[nodiscard]] static std::optional<Message> Receive(const int client,
                                                     const std::chrono::milliseconds timeout = 2000ms) {
    Message message;
    bool over = false;
    const auto read = ps::ReadMessage(client, -1, message.bytes, cat::kExecutionEventFrameAnswerBytes, over,
                                      ps::FramingClock::now() + timeout);
    if (read != ps::PacketRead::kLast || over) return std::nullopt;
    flatbuffers::Verifier::Options options;
    options.max_depth = cat::kExecutionEventFrameVerifierMaxDepth;
    options.max_tables = cat::kExecutionEventFrameVerifierMaxTables;
    flatbuffers::Verifier verifier(reinterpret_cast<const std::uint8_t *>(message.bytes.data()),
                                   message.bytes.size(), options);
    EXPECT_TRUE(link::VerifyExecutionEventFrameBuffer(verifier));
    return message;
  }

  [[nodiscard]] static std::uint64_t Sequence(const Message &message) {
    EXPECT_EQ(message.type(), link::ExecutionEventMessage::event);
    if (message.type() != link::ExecutionEventMessage::event) return 0U;
    return message.frame().message_as_event()->event()->sequence();
  }

  [[nodiscard]] static std::string Carried(const link::ExecutionEventState &state) {
    return state.carried_object_last_losses()->Get(0)->set_key()->str();
  }

  [[nodiscard]] static std::string StateCarried(const Message &message) {
    EXPECT_EQ(message.type(), link::ExecutionEventMessage::state);
    if (message.type() != link::ExecutionEventMessage::state) return {};
    return Carried(*message.frame().message_as_state()->state());
  }

  [[nodiscard]] static std::string ErrorCode(const Message &message) {
    EXPECT_EQ(message.type(), link::ExecutionEventMessage::error);
    if (message.type() != link::ExecutionEventMessage::error) return {};
    return message.frame().message_as_error()->error()->code()->str();
  }

  /// Skips heartbeats.
  [[nodiscard]] static Message Next(const int client, const std::chrono::milliseconds timeout = 2000ms) {
    for (;;) {
      auto message = Receive(client, timeout);
      EXPECT_TRUE(message.has_value());
      if (!message) return {};
      if (message->type() != link::ExecutionEventMessage::heartbeat) return std::move(*message);
    }
  }

  ExecutionEventChangeSignal signal_;
  FakeOwner owner_;
  std::string directory_;
  std::string path_;
  int listener_ = -1;
  std::optional<ExecutionEventStream> stream_;
  std::jthread runner_;
  std::uint64_t rows_{};
};

TEST_F(StreamFixture, TheHostAnswersTheHelloWithItsOwnOfThisSchemaVersion) {
  const int client = Connect();
  SendHello(client);
  const auto hello = Receive(client);
  ASSERT_TRUE(hello.has_value());
  ASSERT_EQ(hello->type(), link::ExecutionEventMessage::hello);
  const auto &host = *hello->frame().message_as_hello();
  EXPECT_EQ(host.role(), link::Role::execution_host);
  EXPECT_EQ(host.application_start_id()->string_view(), kStartId);
  EXPECT_EQ(host.schema_version(), cat::kExecutionEventFrameSchemaVersion);
  SendSubscribe(client, 0);
  EXPECT_EQ(Next(client).type(), link::ExecutionEventMessage::snapshot);
  ::close(client);
}

TEST_F(StreamFixture, AHelloOfAnotherSchemaVersionIsRefused) {
  const int client = Connect();
  SendHello(client, cat::kExecutionEventFrameSchemaVersion + 1U);
  const auto error = Receive(client);
  ASSERT_TRUE(error.has_value());
  EXPECT_EQ(ErrorCode(*error), "link_schema_version_mismatch");
  EXPECT_FALSE(Receive(client, 500ms).has_value());  // Closed after the error.
  ::close(client);
}

TEST_F(StreamFixture, DeliversSnapshotThenEveryEventInOrderThenLiveAppends) {
  for (std::uint64_t sequence = 1; sequence <= 40; ++sequence) owner_.sequences.push_back(sequence);
  const int client = Subscribe(0);
  const auto snapshot = Next(client);
  ASSERT_EQ(snapshot.type(), link::ExecutionEventMessage::snapshot);
  const auto &frame = *snapshot.frame().message_as_snapshot();
  EXPECT_EQ(frame.cursor(), 0U);
  EXPECT_EQ(frame.reason(), link::ExecutionEventSnapshotReason::subscribed);
  EXPECT_EQ(Carried(*frame.state()), "none");
  for (std::uint64_t expected = 1; expected <= 40; ++expected) EXPECT_EQ(Sequence(Next(client)), expected);
  const auto started = std::chrono::steady_clock::now();
  owner_.Append(signal_, 41);
  EXPECT_EQ(Sequence(Next(client)), 41U);
  EXPECT_LT(std::chrono::steady_clock::now() - started, 200ms);  // Event-to-message.
  ::close(client);
}

TEST_F(StreamFixture, ResumesStrictlyAfterItsCursor) {
  owner_.sequences = {3, 5, 8};
  const int client = Subscribe(5);
  const auto snapshot = Next(client);
  ASSERT_EQ(snapshot.type(), link::ExecutionEventMessage::snapshot);
  EXPECT_EQ(snapshot.frame().message_as_snapshot()->cursor(), 5U);
  EXPECT_EQ(Sequence(Next(client)), 8U);
  ::close(client);
}

TEST_F(StreamFixture, StateChangeIsOneTypedMessage) {
  const int client = Subscribe(0);
  ASSERT_EQ(Next(client).type(), link::ExecutionEventMessage::snapshot);
  {
    std::lock_guard lock(owner_.mutex);
    owner_.carried = "lost";
  }
  signal_.Notify();
  EXPECT_EQ(StateCarried(Next(client)), "lost");
  // The same facts write the same bytes: no further state.
  signal_.Notify();
  const auto quiet = Receive(client, 1500ms);
  ASSERT_TRUE(quiet.has_value());
  EXPECT_EQ(quiet->type(), link::ExecutionEventMessage::heartbeat);
  ::close(client);
}

// OD-205 (b): each round sends a changed state before the rows, so a stalled
// journal-file read never delays the Kernel's memory facts.
TEST_F(StreamFixture, StateIsSentBeforeTheRowsOfItsRoundAndNotBehindASlowPageRead) {
  std::promise<void> release;
  const auto released = release.get_future().share();
  owner_.page_gate = [released] { released.wait(); };
  bool open = false;
  const auto open_gate = [&] {
    if (!std::exchange(open, true)) release.set_value();
  };
  struct OpenAtExit final {
    std::function<void()> open;
    ~OpenAtExit() { open(); }
  } open_at_exit{open_gate};
  const int client = Subscribe(0);
  ASSERT_EQ(Next(client).type(), link::ExecutionEventMessage::snapshot);
  // The first round has read its (empty) page: the writer is idle or waiting.
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (owner_.page_reads.load() < 1 && std::chrono::steady_clock::now() < deadline)
    std::this_thread::yield();
  ASSERT_GE(owner_.page_reads.load(), 1);
  {
    std::lock_guard lock(owner_.mutex);
    owner_.carried = "lost";
    owner_.sequences.push_back(1);
  }
  signal_.Notify();
  // The page read of this round is held; the state arrives anyway.
  EXPECT_EQ(StateCarried(Next(client)), "lost");
  EXPECT_FALSE(Receive(client, 200ms).has_value());  // The row waits on the page read.
  open_gate();
  EXPECT_EQ(Sequence(Next(client)), 1U);
  ::close(client);
}

TEST_F(StreamFixture, ProgressIsStreamedWhenItChangesAndSampledWhileExecuting) {
  const int client = Subscribe(0);
  ASSERT_EQ(Next(client).type(), link::ExecutionEventMessage::snapshot);
  const auto progress = [](const Message &message) -> std::vector<double> {
    EXPECT_EQ(message.type(), link::ExecutionEventMessage::progress);
    std::vector<double> rows;
    if (message.type() != link::ExecutionEventMessage::progress) return rows;
    for (const auto *row : *message.frame().message_as_progress()->operation_progress())
      rows.push_back(row->progress());
    return rows;
  };
  {
    std::lock_guard lock(owner_.mutex);
    owner_.progress = 0.1;
  }
  signal_.Notify();  // The operation started (a journal commit).
  auto rows = progress(Next(client));
  ASSERT_EQ(rows.size(), 1U);
  EXPECT_EQ(rows[0], 0.1);
  {
    std::lock_guard lock(owner_.mutex);
    owner_.progress = 0.5;  // A control-rate sample: no signal.
  }
  const auto started = std::chrono::steady_clock::now();
  rows = progress(Next(client));
  EXPECT_LT(std::chrono::steady_clock::now() - started, 300ms);
  ASSERT_EQ(rows.size(), 1U);
  EXPECT_EQ(rows[0], 0.5);
  {
    std::lock_guard lock(owner_.mutex);
    owner_.progress.reset();
  }
  signal_.Notify();  // The operation ended.
  EXPECT_TRUE(progress(Next(client)).empty());
  // Unchanged progress sends nothing more: only heartbeats follow.
  const auto quiet = Receive(client, 1500ms);
  ASSERT_TRUE(quiet.has_value());
  EXPECT_EQ(quiet->type(), link::ExecutionEventMessage::heartbeat);
  ::close(client);
}

TEST_F(StreamFixture, HeartbeatCarriesTheCursorEverySecond) {
  owner_.sequences = {4};
  const int client = Subscribe(0);
  ASSERT_EQ(Next(client).type(), link::ExecutionEventMessage::snapshot);
  EXPECT_EQ(Sequence(Next(client)), 4U);
  const auto heartbeat = Receive(client, 1500ms);
  ASSERT_TRUE(heartbeat.has_value());
  ASSERT_EQ(heartbeat->type(), link::ExecutionEventMessage::heartbeat);
  EXPECT_EQ(heartbeat->frame().message_as_heartbeat()->cursor(), 4U);
  ::close(client);
}

TEST_F(StreamFixture, SlowSubscriberBlocksNeitherOtherSubscribersNorTheOwnerLocks) {
  // A subscriber that never reads fills its socket; its writer waits in its
  // own send. A concurrent "Stop/control" (the owner lock) and another
  // subscriber are unaffected.
  FillPastTheSendBuffer();
  const int slow = Subscribe(0, 4096);
  std::this_thread::sleep_for(200ms);  // Its writer is now stuck sending.
  const auto locked_at = std::chrono::steady_clock::now();
  {
    std::unique_lock lock(owner_.mutex, std::defer_lock);
    ASSERT_TRUE(lock.try_lock());  // No lock is held across a send.
    owner_.sequences.push_back(rows_ + 1U);
  }
  signal_.Notify();
  EXPECT_LT(std::chrono::steady_clock::now() - locked_at, 50ms);
  const int fast = Subscribe(rows_);
  ASSERT_EQ(Next(fast).type(), link::ExecutionEventMessage::snapshot);
  EXPECT_EQ(Sequence(Next(fast)), rows_ + 1U);
  ::close(fast);
  ::close(slow);
}

// OD-470 (bh), C3/E7: `state` is latest-value per subscriber. The writer reads
// the current state at each round; it never queues intermediate states and the
// producer only raises the change signal. A burst of changes made while a slow
// subscriber's writer is stuck sending reaches it as the newest state only.
TEST_F(StreamFixture, ABurstOfStateChangesReachesASlowSubscriberAsTheLatestStateOnly) {
  FillPastTheSendBuffer();
  const int slow = Subscribe(0, 4096);
  std::this_thread::sleep_for(200ms);  // Its writer is stuck sending rows.
  constexpr int kBurst = 50;
  const auto burst_started = std::chrono::steady_clock::now();
  for (int change = 1; change <= kBurst; ++change) {
    {
      std::lock_guard lock(owner_.mutex);
      owner_.carried = "change-" + std::to_string(change);
    }
    signal_.Notify();  // Never waits for the writer.
  }
  EXPECT_LT(std::chrono::steady_clock::now() - burst_started, 50ms);
  std::vector<std::string> states;
  const std::string latest = "change-" + std::to_string(kBurst);
  while (states.empty() || states.back() != latest) {
    const auto message = Receive(slow);
    ASSERT_TRUE(message.has_value()) << "the latest state never arrived";
    if (message->type() != link::ExecutionEventMessage::state) continue;
    states.push_back(StateCarried(*message));
  }
  EXPECT_EQ(states, std::vector<std::string>{latest});
  ::close(slow);
}

TEST_F(StreamFixture, ShutdownClosesEverySubscription) {
  const int first = Subscribe(0);
  const int second = Subscribe(0);
  ASSERT_EQ(Next(first).type(), link::ExecutionEventMessage::snapshot);
  ASSERT_EQ(Next(second).type(), link::ExecutionEventMessage::snapshot);
  const auto started = std::chrono::steady_clock::now();
  runner_ = {};  // Stop and join: every writer is joined, its socket closed.
  EXPECT_LT(std::chrono::steady_clock::now() - started, 1s);
  for (const int client : {first, second}) {
    std::optional<Message> message;
    do {
      message = Receive(client, 500ms);
    } while (message && message->type() == link::ExecutionEventMessage::heartbeat);
    EXPECT_FALSE(message.has_value());  // EOF.
    ::close(client);
  }
}

TEST_F(StreamFixture, AnOpeningWithoutAHelloIsRefused) {
  const int client = Connect();
  SendSubscribe(client, 0);
  const auto error = Receive(client);
  ASSERT_TRUE(error.has_value());
  EXPECT_EQ(ErrorCode(*error), "execution_event_subscription_invalid");
  ::close(client);
}

TEST_F(StreamFixture, ManagerSubscriptionCannotAcknowledgeHistory) {
  const int client = Subscribe(0);
  ASSERT_EQ(Next(client).type(), link::ExecutionEventMessage::snapshot);
  SendFrame(client, link::ExecutionEventMessage::history_committed,
            [](Builder &fbb) { return link::CreateExecutionEventHistoryCommitted(fbb, 1U).Union(); });
  signal_.Notify();
  EXPECT_EQ(ErrorCode(Next(client)), "execution_event_subscription_invalid");
  ::close(client);
}

TEST_F(StreamFixture, MalformedSubscribeIsRefused) {
  const int client = Connect();
  SendHello(client);
  const std::string garbage = "\x02not a frame";
  ASSERT_GT(::send(client, garbage.data(), garbage.size(), MSG_NOSIGNAL), 0);
  const auto hello = Receive(client);
  ASSERT_TRUE(hello.has_value());
  EXPECT_EQ(hello->type(), link::ExecutionEventMessage::hello);
  const auto error = Receive(client);
  ASSERT_TRUE(error.has_value());
  EXPECT_EQ(ErrorCode(*error), "execution_event_subscription_invalid");
  ::close(client);
}

// BATCH-050-ROWS-2 C4 (OD-499 (59); C19, OD-491): the error frame carries the
// library's text as external_text, cut at its 1 KiB bound and marked `cut`
// (C19, OD-516); without History the whole text goes to the diagnostic log.
TEST_F(StreamFixture, AStreamFailureSendsItsCauseCutAndLogsItWhole) {
  const std::string cause = std::string(1023U, 'c') + "\xc3\xa9" + std::string(2000U, 'd');
  {
    std::lock_guard lock(owner_.mutex);
    owner_.page_failure = cause;
  }
  ::testing::internal::CaptureStderr();
  const int client = Subscribe(0);
  ASSERT_EQ(Next(client).type(), link::ExecutionEventMessage::snapshot);
  const auto error = Next(client);
  ASSERT_EQ(ErrorCode(error), "execution_event_stream_failed");
  const auto &link_error = *error.frame().message_as_error()->error();
  // Cut before the two-byte character that would cross the capacity.
  EXPECT_EQ(link_error.reason(), link::ErrorReason::read_failed);
  ASSERT_NE(link_error.external_text(), nullptr);
  EXPECT_EQ(link_error.external_text()->text()->str(), std::string(1023U, 'c'));
  EXPECT_TRUE(link_error.external_text()->cut());
  EXPECT_EQ(link_error.producer()->str(), "kernel");
  // OD-501 (3): no History (no Manager run root): no reference; the whole
  // text goes to the log.
  EXPECT_EQ(link_error.reference(), nullptr);
  EXPECT_FALSE(Receive(client, 500ms).has_value());  // Closed after the error.
  const auto logged = ::testing::internal::GetCapturedStderr();
  EXPECT_NE(logged.find(cause), std::string::npos);
  ::close(client);
}

// OD-506 (77) S1 (OD-501 (3)): with the Manager's History reachable, the cut
// text is kept whole in the host's one History record (the `writes`
// command), sent after the frame; the frame carries the reference the record
// names at its top level (`error_reference`). A History run root without a
// listener: no reference, the failure still sent.
TEST_F(StreamFixture, AStreamFailureKeepsItsWholeTextInHistoryAndTheFrameCarriesItsReference) {
  namespace history = ps::history;
  using manyforge::content_identity::CanonicalValue;
  const std::string cause = std::string(3000U, 'h') + "\xc3\xa9" + std::string(500U, 'k');
  {
    std::lock_guard lock(owner_.mutex);
    owner_.page_failure = cause;
  }
  const auto restart = [&] {
    runner_ = {};
    stream_.emplace(owner_.Source(), std::string(kStartId), std::filesystem::path(directory_), signal_);
    runner_ = std::jthread([this](std::stop_token stop) { stream_->Run(listener_, stop); });
  };
  // No listener at the History socket yet: unreachable.
  restart();
  {
    const int client = Subscribe(0);
    ASSERT_EQ(Next(client).type(), link::ExecutionEventMessage::snapshot);
    const auto error = Next(client);
    ASSERT_EQ(ErrorCode(error), "execution_event_stream_failed");
    const auto *outside = error.frame().message_as_error()->error()->external_text();
    ASSERT_NE(outside, nullptr);
    EXPECT_TRUE(outside->cut());
    EXPECT_EQ(error.frame().message_as_error()->error()->reference(), nullptr);
    ::close(client);
  }
  // History listening (a stand-in reading the `writes` connection as the
  // Manager's HistoryServer does).
  const auto history_path = directory_ + "/" + std::string(history::kManagerHistorySocketName);
  const int listener = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  ASSERT_GE(listener, 0);
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  std::strncpy(address.sun_path, history_path.c_str(), sizeof(address.sun_path) - 1U);
  ASSERT_EQ(::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);
  ASSERT_EQ(::listen(listener, 4), 0);
  restart();
  const int client = Subscribe(0);
  ASSERT_EQ(Next(client).type(), link::ExecutionEventMessage::snapshot);
  const auto error = Next(client);
  ASSERT_EQ(ErrorCode(error), "execution_event_stream_failed");
  const auto &link_error = *error.frame().message_as_error()->error();
  ASSERT_NE(link_error.external_text(), nullptr);
  EXPECT_EQ(link_error.external_text()->text()->str(), std::string(1024U, 'h'));
  EXPECT_TRUE(link_error.external_text()->cut());
  ASSERT_NE(link_error.reference(), nullptr);
  manyforge::core::ErrorReference carried;
  carried.writer_epoch = link_error.reference()->writer_epoch();
  carried.sequence = link_error.reference()->sequence();
  const auto reference_text = manyforge::core::ErrorReferenceText(carried);

  pollfd ready{listener, POLLIN, 0};
  ASSERT_EQ(::poll(&ready, 1, 2000), 1);
  const int writer = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
  ASSERT_GE(writer, 0);
  const auto read = [&] {
    std::string bytes;
    bool over = false;
    EXPECT_EQ(ps::ReadMessage(writer, -1, bytes, history::kMaximumHistoryMessageBytes, over,
                              ps::FramingClock::now() + 2s),
              ps::PacketRead::kLast);
    return manyforge::content_identity::parse_canonical_json(bytes);
  };
  const auto request = read();
  EXPECT_EQ(request.find_object_member("command")->as_string(), "writes");
  EXPECT_EQ(request.find_object_member("api_version")->as_string(), history::kHistoryCommandApiVersion);
  // The first failure found no listener: its loss is told before the record.
  const auto loss = read();
  ASSERT_NE(loss.find_object_member("loss"), nullptr);
  const auto message = read();
  ASSERT_NE(message.find_object_member("event"), nullptr);
  const auto &event = *message.find_object_member("event");
  const auto event_id = event.find_object_member("event_id")->as_string();
  EXPECT_EQ(event.find_object_member("component")->as_string(), "manyforge.execution_host");
  EXPECT_EQ(event.find_object_member("event_type")->as_string(), "execution_event_stream_failed");
  EXPECT_EQ(event.find_object_member("severity")->as_string(), "ERROR");
  const auto &payload = *event.find_object_member("payload");
  // The record holds the error as its canonical value, its outside text whole.
  const auto *kept = payload.find_object_member("error");
  ASSERT_NE(kept, nullptr);
  ASSERT_NE(kept->find_object_member("code"), nullptr);
  EXPECT_EQ(kept->find_object_member("code")->as_string(), "execution_event_stream_failed");
  ASSERT_NE(kept->find_object_member("producer"), nullptr);
  EXPECT_EQ(kept->find_object_member("producer")->as_string(), "kernel");
  const auto *kept_text = kept->find_object_member("external_text");
  ASSERT_NE(kept_text, nullptr);
  ASSERT_NE(kept_text->find_object_member("text"), nullptr);
  EXPECT_EQ(kept_text->find_object_member("text")->as_string(), cause);  // Whole.
  ASSERT_NE(kept_text->find_object_member("cut"), nullptr);
  EXPECT_FALSE(kept_text->find_object_member("cut")->as_bool());
  // The record names the reference the frame carries, at its top level and
  // on the error it holds.
  ASSERT_NE(payload.find_object_member("error_reference"), nullptr);
  EXPECT_EQ(payload.find_object_member("error_reference")->as_string(), reference_text);
  EXPECT_NE(kept->find_object_member("reference"), nullptr);
  // The id is History's own rule over the record as sent.
  EXPECT_EQ(history::HistoryEventId(event.find_object_member("component")->as_string(),
                                    event.find_object_member("event_type")->as_string(),
                                    event.find_object_member("severity")->as_string(),
                                    std::stoll(event.find_object_member("occurred_at_ns")->as_string()),
                                    std::stoll(event.find_object_member("occurred_at_utc_ns")->as_string()),
                                    manyforge::content_identity::canonical_json(payload)),
            event_id);
  ::close(writer);
  ::close(listener);
  ::close(client);
}

// Characterisation of the host stream's bounds (pinned before the move onto
// the shared private stream library; must hold before and after it).

TEST_F(StreamFixture, NinthSubscriberIsRefusedAsFullAndTheEightKeepTheirStreams) {
  std::vector<int> clients;
  for (int index = 0; index < 8; ++index) {
    clients.push_back(Subscribe(0));
    ASSERT_EQ(Next(clients.back()).type(), link::ExecutionEventMessage::snapshot);
  }
  // As the Manager: hello and subscribe at once.
  const int ninth = Connect();
  SendHello(ninth);
  SendSubscribe(ninth, 0);
  const auto error = Receive(ninth);
  ASSERT_TRUE(error.has_value());
  EXPECT_EQ(ErrorCode(*error), "execution_event_subscribers_full");
  EXPECT_FALSE(Receive(ninth, 500ms).has_value());  // Closed after the error.
  ::close(ninth);
  owner_.Append(signal_, 1);
  for (const int client : clients) {
    EXPECT_EQ(Sequence(Next(client)), 1U);
    ::close(client);
  }
}

TEST_F(StreamFixture, MessageAboveFourMebibytesEndsOnlyThatSubscription) {
  owner_.sequences = {1, 2};
  owner_.oversized_sequence = 1;
  const int other = Subscribe(1);
  ASSERT_EQ(Next(other).type(), link::ExecutionEventMessage::snapshot);
  EXPECT_EQ(Sequence(Next(other)), 2U);
  const int oversized = Subscribe(0);
  ASSERT_EQ(Next(oversized).type(), link::ExecutionEventMessage::snapshot);
  // The oversized event is never sent, nor an error: the connection closes.
  std::optional<Message> message;
  do {
    message = Receive(oversized, 1000ms);
  } while (message && message->type() == link::ExecutionEventMessage::heartbeat);
  EXPECT_FALSE(message.has_value());
  ::close(oversized);
  owner_.Append(signal_, 3);
  EXPECT_EQ(Sequence(Next(other)), 3U);
  ::close(other);
}

TEST_F(StreamFixture, SubscriberThatStopsReadingIsDroppedAfterTheSendDeadline) {
  // Real time: the 3 s send deadline is a fixed host bound (no clock seam).
  FillPastTheSendBuffer();
  const auto started = std::chrono::steady_clock::now();
  const int slow = Subscribe(0, 4096);
  // Its buffer fills at once; the writer then waits in one send until the
  // deadline and closes the connection (POLLHUP with data still unread).
  pollfd hangup{slow, 0, 0};
  ASSERT_EQ(::poll(&hangup, 1, 5000), 1);
  const auto dropped_after = std::chrono::steady_clock::now() - started;
  EXPECT_NE(hangup.revents & POLLHUP, 0);
  EXPECT_GE(dropped_after, 3000ms);
  EXPECT_LT(dropped_after, 3000ms + 100ms + 300ms);  // One poll slice + slack.
  ::close(slow);
}

// OD-589 (b): a role session (the application's Headless or the Manager) is
// never dropped for being slow.
class RoleSessions : public StreamFixture, public ::testing::WithParamInterface<link::Role> {};

TEST_P(RoleSessions, ABlockedRoleSessionIsNotDroppedPastTheSendDeadline) {
  const int client = BlockedRole(GetParam());
  // Past the 3 s deadline a plain subscriber is dropped (test below); a role
  // session still holds its packet.
  std::this_thread::sleep_for(ExecutionEventStream::kSendDeadline + 500ms);
  pollfd alive{client, 0, 0};
  ASSERT_EQ(::poll(&alive, 1, 0), 0);
  EXPECT_EQ(alive.revents & POLLHUP, 0);
  ExpectRowsThrough(client, rows_);
  ::close(client);
}

TEST_P(RoleSessions, TheStopTokenEndsABlockedRoleSendPromptly) {
  const int client = BlockedRole(GetParam());
  const auto started = std::chrono::steady_clock::now();
  runner_.request_stop();
  runner_.join();
  EXPECT_LT(std::chrono::steady_clock::now() - started, 1000ms);
  ::close(client);
}

INSTANTIATE_TEST_SUITE_P(Roles, RoleSessions, ::testing::Values(link::Role::headless, link::Role::manager));

TEST_F(StreamFixture, TheClosingPeerEndsABlockedRoleSendAndIsNotAFinalExport) {
  const int client = BlockedRole(link::Role::headless);
  stream_->Seal(rows_);
  auto final_sends = std::async(std::launch::async, [&] { return stream_->AwaitFinalSends(); });
  EXPECT_EQ(final_sends.wait_for(200ms), std::future_status::timeout);
  ::close(client);
  ASSERT_EQ(final_sends.wait_for(2000ms), std::future_status::ready);
  EXPECT_FALSE(final_sends.get());
}

TEST_F(StreamFixture, ASealRacingPageExhaustionDeliversEveryRowThroughTheTailToHeadless) {
  const int client = BlockedRole(link::Role::headless);  // Mid catch-up.
  stream_->Seal(rows_);
  auto final_sends = std::async(std::launch::async, [&] { return stream_->AwaitFinalSends(); });
  EXPECT_EQ(final_sends.wait_for(100ms), std::future_status::timeout);
  ExpectRowsThrough(client, rows_);
  ASSERT_EQ(final_sends.wait_for(2000ms), std::future_status::ready);
  EXPECT_TRUE(final_sends.get());
  // The session stays connected: it keeps heartbeating.
  EXPECT_EQ(Receive(client)->type(), link::ExecutionEventMessage::heartbeat);
  ::close(client);
}

TEST_F(StreamFixture, AnEmptyTailIsAFinalExportAtOnce) {
  EXPECT_TRUE(stream_->AwaitFinalSends());  // Before any seal, no session: tail 0.
  const int client = SubscribeRole(link::Role::headless, 0);
  stream_->Seal(0U);
  auto final_sends = std::async(std::launch::async, [&] { return stream_->AwaitFinalSends(); });
  ASSERT_EQ(final_sends.wait_for(2000ms), std::future_status::ready);
  EXPECT_TRUE(final_sends.get());
  ::close(client);
}

TEST_F(StreamFixture, TheManagerSessionGetsSealedOnceAfterItsFinalPage) {
  const int client = SubscribeRole(link::Role::manager, 9007199254740991ULL);
  ASSERT_EQ(Next(client).type(), link::ExecutionEventMessage::snapshot);
  stream_->Seal(7U);
  const auto sealed = Next(client);
  ASSERT_EQ(sealed.type(), link::ExecutionEventMessage::sealed);
  EXPECT_EQ(sealed.frame().message_as_sealed()->tail(), 7U);
  auto final_sends = std::async(std::launch::async, [&] { return stream_->AwaitFinalSends(); });
  ASSERT_EQ(final_sends.wait_for(2000ms), std::future_status::ready);
  EXPECT_FALSE(final_sends.get());  // The Manager is not the final export.
  // Nothing but heartbeats follows.
  const auto until = std::chrono::steady_clock::now() + 1500ms;
  while (std::chrono::steady_clock::now() < until) {
    const auto message = Receive(client, 500ms);
    if (message) {
      EXPECT_EQ(message->type(), link::ExecutionEventMessage::heartbeat);
    }
  }
  ::close(client);
}

TEST_F(StreamFixture, ASealWithoutAHeadlessSessionIsNotAFinalExportAndDoesNotWait) {
  const int other = Subscribe(0);  // Not a role session.
  stream_->Seal(5U);
  auto final_sends = std::async(std::launch::async, [&] { return stream_->AwaitFinalSends(); });
  ASSERT_EQ(final_sends.wait_for(500ms), std::future_status::ready);
  EXPECT_FALSE(final_sends.get());
  ::close(other);
}

TEST_F(StreamFixture, AHistoryCommittedReportAtTheTailIsAFinalExportEvenIfTheSessionEndsFirst) {
  owner_.sequences = {1, 2, 3};
  const int client = SubscribeRole(link::Role::headless, 0);
  ExpectRowsThrough(client, 3U);
  SendFrame(client, link::ExecutionEventMessage::history_committed,
            [](Builder &fbb) { return link::CreateExecutionEventHistoryCommitted(fbb, 3U).Union(); });
  signal_.Notify();
  const auto until = std::chrono::steady_clock::now() + 2000ms;
  while (owner_.committed.load() != 3U && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(5ms);
  ASSERT_EQ(owner_.committed.load(), 3U);
  ::close(client);
  signal_.Notify();
  stream_->Seal(3U);
  auto final_sends = std::async(std::launch::async, [&] { return stream_->AwaitFinalSends(); });
  ASSERT_EQ(final_sends.wait_for(2000ms), std::future_status::ready);
  EXPECT_TRUE(final_sends.get());
}

} // namespace
