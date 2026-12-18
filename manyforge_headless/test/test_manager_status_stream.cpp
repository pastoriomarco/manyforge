// The Manager's status stream (OD-216), server side: the board and the
// writers. Real SEQPACKET socket pairs and a real listening socket; short
// real bounds; no forced deadlock, signal or resource exhaustion.

#include "../src/manager_status_stream.hpp"
#include "../src/scene_change_record_internal.hpp"

#include <gtest/gtest.h>

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

namespace manyforge::headless {
namespace {

using content_identity::CanonicalValue;
using content_identity::parse_canonical_json;
using private_stream::Fd;
using namespace std::chrono_literals;

constexpr std::string_view kStart = "0123456789abcdef";

struct Pair final {
  Fd server;
  Fd client;
};

Pair MakePair() {
  int ends[2]{-1, -1};
  EXPECT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ends), 0);
  return Pair{Fd(ends[0]), Fd(ends[1])};
}

/// The next frame, or nullopt on timeout or EOF.
std::optional<CanonicalValue> Receive(const int fd,
                                      const std::chrono::milliseconds timeout = 2000ms) {
  pollfd inbound{fd, POLLIN, 0};
  if (::poll(&inbound, 1, static_cast<int>(timeout.count())) <= 0)
    return std::nullopt;
  std::string buffer(1U << 20U, '\0');
  const auto count = ::recv(fd, buffer.data(), buffer.size(), 0);
  if (count <= 0)
    return std::nullopt;
  buffer.resize(static_cast<std::size_t>(count));
  return parse_canonical_json(buffer, content_identity::CanonicalJsonParseLimits{
                                          content_identity::kMaximumCanonicalJsonBytes,
                                          content_identity::kMaximumCanonicalJsonDepth,
                                          content_identity::kMaximumCanonicalJsonNodes});
}

std::string Type(const CanonicalValue &frame) {
  return frame.find_object_member("type")->as_string();
}

std::uint64_t Tick(const CanonicalValue &frame) {
  return static_cast<std::uint64_t>(frame.find_object_member("tick")->as_number());
}

std::string Name(const CanonicalValue &frame) {
  return frame.find_object_member("name")->as_string();
}

const CanonicalValue &Value(const CanonicalValue &frame) {
  return *frame.find_object_member("section");
}

std::uint64_t Generation(const CanonicalValue &frame) {
  return static_cast<std::uint64_t>(
      Value(frame).find_object_member("generation")->as_number());
}

CanonicalValue Payload(const std::string &text) {
  return CanonicalValue(CanonicalValue::Object{{"text", CanonicalValue(text)}});
}

/// One board, its stream and one writer per subscriber on socket pairs.
struct Fixture final {
  core::ExecutionEventChangeSignal signal;
  ManagerStatusBoard board{signal};
  ManagerStatusStream stream{board, std::string(kStart)};
  std::vector<std::jthread> writers;

  Fd Subscribe() {
    auto pair = MakePair();
    writers.emplace_back([this, server = std::make_shared<Fd>(std::move(pair.server))](
                             const std::stop_token stop) {
      stream.Serve(server->get(), stop);
    });
    return std::move(pair.client);
  }

  void Publish(const ManagerStatusSection section, const std::string &text,
               const std::int64_t observed_at_ns = 7) {
    static_cast<void>(board.Publish(section, observed_at_ns, Payload(text)));
    board.NotifyIfChanged();
  }

  void Tick() {
    board.AdvanceTick();
    board.NotifyIfChanged();
  }

  /// Adds scene change record `sequence` (the next one) as the Manager does.
  void AddSceneChange(const std::uint64_t sequence, const std::string &record,
                      const std::int64_t observed_at_ns = 3) {
    board.PublishSceneChange(observed_at_ns, sequence, record);
    board.NotifyIfChanged();
  }
};

/// A small record carrying its `sequence`.
std::string SmallRecord(const std::uint64_t sequence) {
  return R"({"sequence":)" + std::to_string(sequence) + "}";
}

std::uint64_t Sequence(const CanonicalValue &frame) {
  return static_cast<std::uint64_t>(frame.find_object_member("sequence")->as_number());
}

TEST(ManagerStatusBoard, RaisesTheGenerationOnlyWhenTheBytesChange) {
  core::ExecutionEventChangeSignal signal;
  ManagerStatusBoard board(signal);
  EXPECT_EQ(board.Publish(ManagerStatusSection::kManager, 5, Payload("a")), 1U);
  EXPECT_EQ(board.Publish(ManagerStatusSection::kManager, 9, Payload("a")), 1U);
  // An unchanged value keeps its time too.
  EXPECT_EQ(board.Load()->sections[0].observed_at_ns, 5);
  EXPECT_EQ(board.Publish(ManagerStatusSection::kManager, 11, Payload("b")), 2U);
  EXPECT_EQ(board.Load()->sections[0].observed_at_ns, 11);
  EXPECT_EQ(board.Load()->sections[1].generation, 0U);
  const auto before = signal.Generation();
  board.NotifyIfChanged();
  EXPECT_EQ(signal.Generation(), before + 1U);
  board.NotifyIfChanged();  // Nothing changed since.
  EXPECT_EQ(signal.Generation(), before + 1U);
}

// OD-302: a slower producer's older read never replaces a newer one.
TEST(ManagerStatusBoard, KeepsTheValueOfTheNewestOrderKey) {
  core::ExecutionEventChangeSignal signal;
  ManagerStatusBoard board(signal);
  constexpr auto kScene = ManagerStatusSection::kLogicalScene;
  constexpr auto kIndex = static_cast<std::size_t>(kScene);
  EXPECT_EQ(board.PublishOrdered(kScene, 2U, 5, Payload("newer")), 1U);
  board.NotifyIfChanged();
  const auto before = signal.Generation();
  // An older key with other bytes is refused: the newer value, its
  // generation and its time stay; the writers are not woken.
  EXPECT_EQ(board.PublishOrdered(kScene, 1U, 9, Payload("older")), 1U);
  // An equal key is refused too: one key is one read.
  EXPECT_EQ(board.PublishOrdered(kScene, 2U, 9, Payload("other")), 1U);
  const auto view = board.Load();
  EXPECT_EQ(*view->sections[kIndex].payload,
            content_identity::canonical_json(Payload("newer")));
  EXPECT_EQ(view->sections[kIndex].generation, 1U);
  EXPECT_EQ(view->sections[kIndex].observed_at_ns, 5);
  EXPECT_EQ(view->sections[kIndex].order, 2U);
  board.NotifyIfChanged();
  EXPECT_EQ(signal.Generation(), before);
  // A newer key with the same bytes keeps the generation and time and takes
  // the key, so a later-arriving read between the two is still refused.
  EXPECT_EQ(board.PublishOrdered(kScene, 4U, 11, Payload("newer")), 1U);
  EXPECT_EQ(board.Load()->sections[kIndex].order, 4U);
  EXPECT_EQ(board.Load()->sections[kIndex].observed_at_ns, 5);
  EXPECT_EQ(board.PublishOrdered(kScene, 3U, 12, Payload("between")), 1U);
  EXPECT_EQ(*board.Load()->sections[kIndex].payload,
            content_identity::canonical_json(Payload("newer")));
  board.NotifyIfChanged();
  EXPECT_EQ(signal.Generation(), before);
  // A newer key with other bytes raises the generation.
  EXPECT_EQ(board.PublishOrdered(kScene, 5U, 13, Payload("newest")), 2U);
  EXPECT_EQ(board.Load()->sections[kIndex].observed_at_ns, 13);
  // Sections keep their own keys.
  EXPECT_EQ(board.PublishOrdered(ManagerStatusSection::kSceneRuntime, 1U, 14,
                                 Payload("runtime")),
            1U);
}

// OD-302: producers racing on one section end with the value of the highest
// key, whatever order their swaps land in.
TEST(ManagerStatusBoard, ConcurrentOrderedProducersEndWithTheHighestKey) {
  core::ExecutionEventChangeSignal signal;
  ManagerStatusBoard board(signal);
  constexpr auto kRuntime = ManagerStatusSection::kSceneRuntime;
  constexpr std::uint64_t kPerThread = 500U;
  constexpr std::uint64_t kThreads = 4U;
  {
    std::vector<std::jthread> producers;
    for (std::uint64_t thread = 0U; thread < kThreads; ++thread) {
      producers.emplace_back([&board, thread] {
        // Interleaved keys: thread t publishes t+1, t+1+kThreads, ...
        for (std::uint64_t step = 0U; step < kPerThread; ++step) {
          const auto key = thread + 1U + step * kThreads;
          static_cast<void>(board.PublishOrdered(
              kRuntime, key, static_cast<std::int64_t>(key),
              Payload(std::to_string(key))));
        }
      });
    }
  }
  const auto view = board.Load();
  const auto &section = view->sections[static_cast<std::size_t>(kRuntime)];
  EXPECT_EQ(section.order, kThreads * kPerThread);
  EXPECT_EQ(*section.payload, content_identity::canonical_json(
                                  Payload(std::to_string(kThreads * kPerThread))));
}

TEST(ManagerStatusStream, HistoryMarkOnlyRisesCoalescesAndReturnsOnReconnect) {
  Fixture fixture;
  const auto publish = [&](const std::uint64_t sequence) {
    fixture.board.PublishHistory(std::string(kStart), sequence, 7);
  };
  const auto expect_mark = [](const int fd, const std::uint64_t generation, const double sequence) {
    const auto frame = Receive(fd);
    ASSERT_TRUE(frame.has_value());
    ASSERT_EQ(Type(*frame), "section");
    EXPECT_EQ(Name(*frame), "history");
    EXPECT_EQ(Generation(*frame), generation);
    const auto *payload = Value(*frame).find_object_member("payload");
    ASSERT_NE(payload, nullptr);
    EXPECT_EQ(payload->find_object_member("application_start_id")->as_string(), kStart);
    EXPECT_EQ(payload->find_object_member("last_sequence")->as_number(), sequence);
  };
  // Before any subscriber, a burst leaves one newest value in the snapshot.
  publish(2U);
  publish(8U);
  publish(5U);  // late callback
  fixture.board.NotifyIfChanged();
  {
    const auto client = fixture.Subscribe();
    const auto snapshot = Receive(client.get());
    ASSERT_TRUE(snapshot.has_value());
    EXPECT_EQ(snapshot->find_object_member("generations")->find_object_member("history")->as_number(), 2.0);
    expect_mark(client.get(), 2U, 8.0);
    EXPECT_FALSE(Receive(client.get(), 150ms).has_value());
    publish(12U);
    fixture.board.NotifyIfChanged();
    expect_mark(client.get(), 3U, 12.0);
  }
  const auto late = fixture.Subscribe();
  const auto snapshot = Receive(late.get());
  ASSERT_TRUE(snapshot.has_value());
  EXPECT_EQ(snapshot->find_object_member("generations")->find_object_member("history")->as_number(), 3.0);
  expect_mark(late.get(), 3U, 12.0);
}

TEST(ManagerStatusStream, SendsTheFullStateAtConnect) {
  Fixture fixture;
  fixture.Publish(ManagerStatusSection::kManager, "manager");
  fixture.Publish(ManagerStatusSection::kSceneRuntime, "runtime");
  fixture.Tick();
  const auto client = fixture.Subscribe();
  const auto snapshot = Receive(client.get());
  ASSERT_TRUE(snapshot.has_value());
  EXPECT_EQ(Type(*snapshot), "snapshot");
  EXPECT_EQ(snapshot->find_object_member("api_version")->as_string(),
            "manyforge.manager_status_stream.v5");
  EXPECT_EQ(snapshot->find_object_member("application_start_id")->as_string(), kStart);
  EXPECT_EQ(Tick(*snapshot), 1U);
  const auto *generations = snapshot->find_object_member("generations");
  EXPECT_EQ(generations->find_object_member("manager")->as_number(), 1.0);
  EXPECT_EQ(generations->find_object_member("logical_scene")->as_number(), 0.0);
  EXPECT_EQ(generations->find_object_member("scene_runtime")->as_number(), 1.0);
  EXPECT_EQ(generations->find_object_member("viewer_pose_sessions")->as_number(), 0.0);
  EXPECT_EQ(generations->find_object_member("history")->as_number(), 0.0);
  EXPECT_EQ(generations->as_object().size(), 5U);
  EXPECT_EQ(snapshot->find_object_member("scene_change_head")->as_number(), 0.0);
  EXPECT_EQ(snapshot->as_object().size(), 6U);
  const auto manager = Receive(client.get());
  ASSERT_TRUE(manager.has_value());
  EXPECT_EQ(Type(*manager), "section");
  EXPECT_EQ(Name(*manager), "manager");
  EXPECT_EQ(Generation(*manager), 1U);
  EXPECT_FALSE(Value(*manager).find_object_member("oversized")->as_bool());
  EXPECT_EQ(*Value(*manager).find_object_member("payload"), Payload("manager"));
  EXPECT_EQ(Value(*manager).find_object_member("observed_at_ns")->as_number(), 7.0);
  const auto runtime = Receive(client.get());
  ASSERT_TRUE(runtime.has_value());
  EXPECT_EQ(Name(*runtime), "scene_runtime");
  // Never published sections are not sent; nothing else follows.
  EXPECT_FALSE(Receive(client.get(), 150ms).has_value());
}

// OD-400 amendment: each scene change record is one `scene_change` frame,
// sent once, after the sections sent in the same round.
TEST(ManagerStatusStream, SendsEachSceneChangeOnceAsOneFrameAfterTheSections) {
  Fixture fixture;
  fixture.Publish(ManagerStatusSection::kLogicalScene, "scene-1");
  const auto client = fixture.Subscribe();
  ASSERT_EQ(Type(*Receive(client.get())), "snapshot");
  ASSERT_EQ(Name(*Receive(client.get())), "logical_scene");
  // A scene change with the scene it names: the section frame comes first.
  static_cast<void>(fixture.board.PublishOrdered(ManagerStatusSection::kLogicalScene, 2U, 8,
                                                 Payload("scene-2")));
  fixture.AddSceneChange(1U, SmallRecord(1U), 9);
  const auto scene = Receive(client.get());
  ASSERT_TRUE(scene.has_value());
  EXPECT_EQ(Type(*scene), "section");
  EXPECT_EQ(Name(*scene), "logical_scene");
  const auto change = Receive(client.get());
  ASSERT_TRUE(change.has_value());
  EXPECT_EQ(Type(*change), "scene_change");
  EXPECT_EQ(Sequence(*change), 1U);
  EXPECT_EQ(change->find_object_member("observed_at_ns")->as_number(), 9.0);
  EXPECT_FALSE(change->find_object_member("oversized")->as_bool());
  EXPECT_EQ(*change->find_object_member("record"), parse_canonical_json(SmallRecord(1U)));
  EXPECT_EQ(change->find_object_member("application_start_id")->as_string(), kStart);
  EXPECT_EQ(change->as_object().size(), 8U);
  // Each next record once; nothing is sent again.
  fixture.AddSceneChange(2U, SmallRecord(2U));
  fixture.AddSceneChange(3U, SmallRecord(3U));
  std::vector<std::uint64_t> sequences;
  while (const auto next = Receive(client.get(), 150ms)) {
    EXPECT_EQ(Type(*next), "scene_change");
    sequences.push_back(Sequence(*next));
  }
  EXPECT_EQ(sequences, (std::vector<std::uint64_t>{2U, 3U}));
}

// A new subscription is sent every record the Manager still holds, one per
// frame, oldest first, each with the tick at send time; records that left
// the ring are skipped (the reader sees the gap).
TEST(ManagerStatusStream, AReconnectingReaderGetsTheHeldSceneChangesOldestFirst) {
  Fixture fixture;
  for (std::uint64_t sequence = 1U; sequence <= 40U; ++sequence)
    fixture.AddSceneChange(sequence, SmallRecord(sequence));
  fixture.Tick();
  fixture.Tick();
  const auto client = fixture.Subscribe();
  const auto snapshot = Receive(client.get());
  ASSERT_TRUE(snapshot.has_value());
  EXPECT_EQ(snapshot->find_object_member("scene_change_head")->as_number(), 40.0);
  for (std::uint64_t sequence = 40U - kSceneChangeRingCapacity + 1U; sequence <= 40U;
       ++sequence) {
    const auto change = Receive(client.get());
    ASSERT_TRUE(change.has_value());
    ASSERT_EQ(Type(*change), "scene_change");
    EXPECT_EQ(Sequence(*change), sequence);
    EXPECT_EQ(*change->find_object_member("record"),
              parse_canonical_json(SmallRecord(sequence)));
    EXPECT_EQ(Tick(*change), 2U);
  }
  EXPECT_FALSE(Receive(client.get(), 150ms).has_value());
}

// A record whose frame exceeds this connection's bound is sent as
// unavailable (record null), and the stream goes on.
TEST(ManagerStatusStream, AnOversizedSceneChangeIsSentAsUnavailableAndTheStreamGoesOn) {
  Fixture fixture;
  fixture.AddSceneChange(
      1U, R"({"text":")" + std::string(ManagerStatusStream::kMaximumFrameBytes, 'x') + R"("})", 5);
  fixture.AddSceneChange(2U, SmallRecord(2U));
  const auto client = fixture.Subscribe();
  ASSERT_EQ(Type(*Receive(client.get())), "snapshot");
  const auto oversized = Receive(client.get());
  ASSERT_TRUE(oversized.has_value());
  EXPECT_EQ(Type(*oversized), "scene_change");
  EXPECT_EQ(Sequence(*oversized), 1U);
  EXPECT_TRUE(oversized->find_object_member("oversized")->as_bool());
  EXPECT_TRUE(oversized->find_object_member("record")->is_null());
  EXPECT_EQ(oversized->find_object_member("observed_at_ns")->as_number(), 5.0);
  EXPECT_EQ(oversized->as_object().size(), 8U);
  const auto next = Receive(client.get());
  ASSERT_TRUE(next.has_value());
  EXPECT_EQ(Sequence(*next), 2U);
  EXPECT_FALSE(next->find_object_member("oversized")->as_bool());
}

TEST(ManagerStatusStream, SendsAPartWhenItChangesAndNotOtherwise) {
  Fixture fixture;
  fixture.Publish(ManagerStatusSection::kLogicalScene, "scene-1");
  const auto client = fixture.Subscribe();
  ASSERT_EQ(Type(*Receive(client.get())), "snapshot");
  ASSERT_EQ(Name(*Receive(client.get())), "logical_scene");
  // The same bytes again: no frame (only a tick would send a keepalive).
  fixture.Publish(ManagerStatusSection::kLogicalScene, "scene-1");
  EXPECT_FALSE(Receive(client.get(), 150ms).has_value());
  // A change arrives without waiting for a tick, with the same tick.
  const auto published = std::chrono::steady_clock::now();
  fixture.Publish(ManagerStatusSection::kLogicalScene, "scene-2");
  const auto changed = Receive(client.get());
  ASSERT_TRUE(changed.has_value());
  EXPECT_LT(std::chrono::steady_clock::now() - published, 500ms);
  EXPECT_EQ(Name(*changed), "logical_scene");
  EXPECT_EQ(Generation(*changed), 2U);
  EXPECT_EQ(Tick(*changed), 0U);
  // A tick alone sends one keepalive with the new tick.
  fixture.Tick();
  const auto keepalive = Receive(client.get());
  ASSERT_TRUE(keepalive.has_value());
  EXPECT_EQ(Type(*keepalive), "keepalive");
  EXPECT_EQ(Tick(*keepalive), 1U);
  EXPECT_EQ(keepalive->as_object().size(), 4U);
  EXPECT_FALSE(Receive(client.get(), 150ms).has_value());
}

TEST(ManagerStatusStream, ALateReaderGetsTheCurrentStateOnly) {
  Fixture fixture;
  for (int index = 0; index < 5; ++index)
    fixture.Publish(ManagerStatusSection::kViewerPoseSessions,
                    "sessions-" + std::to_string(index));
  fixture.Tick();
  fixture.Tick();
  const auto client = fixture.Subscribe();
  const auto snapshot = Receive(client.get());
  ASSERT_TRUE(snapshot.has_value());
  EXPECT_EQ(Tick(*snapshot), 2U);
  const auto sessions = Receive(client.get());
  ASSERT_TRUE(sessions.has_value());
  EXPECT_EQ(Generation(*sessions), 5U);
  EXPECT_EQ(*Value(*sessions).find_object_member("payload"), Payload("sessions-4"));
  EXPECT_FALSE(Receive(client.get(), 150ms).has_value());
}

TEST(ManagerStatusStream, AReconnectingReaderGetsTheNewState) {
  Fixture fixture;
  fixture.Publish(ManagerStatusSection::kManager, "before");
  {
    const auto first = fixture.Subscribe();
    ASSERT_EQ(Type(*Receive(first.get())), "snapshot");
    ASSERT_EQ(Generation(*Receive(first.get())), 1U);
  }  // The reader hangs up.
  fixture.Publish(ManagerStatusSection::kManager, "after");
  const auto second = fixture.Subscribe();
  ASSERT_EQ(Type(*Receive(second.get())), "snapshot");
  const auto manager = Receive(second.get());
  ASSERT_TRUE(manager.has_value());
  EXPECT_EQ(Generation(*manager), 2U);
  EXPECT_EQ(*Value(*manager).find_object_member("payload"), Payload("after"));
}

TEST(ManagerStatusStream, AnOversizedSectionIsSentAsUnavailableAndTheStreamGoesOn) {
  Fixture fixture;
  fixture.Publish(ManagerStatusSection::kLogicalScene,
                  std::string(ManagerStatusStream::kMaximumFrameBytes, 'x'));
  fixture.Publish(ManagerStatusSection::kSceneRuntime, "small");
  const auto client = fixture.Subscribe();
  ASSERT_EQ(Type(*Receive(client.get())), "snapshot");
  const auto scene = Receive(client.get());
  ASSERT_TRUE(scene.has_value());
  EXPECT_EQ(Name(*scene), "logical_scene");
  EXPECT_EQ(Generation(*scene), 1U);
  EXPECT_TRUE(Value(*scene).find_object_member("oversized")->as_bool());
  EXPECT_TRUE(Value(*scene).find_object_member("payload")->is_null());
  const auto runtime = Receive(client.get());
  ASSERT_TRUE(runtime.has_value());
  EXPECT_EQ(Name(*runtime), "scene_runtime");
  EXPECT_FALSE(Value(*runtime).find_object_member("oversized")->as_bool());
}

TEST(ManagerStatusStream, AReaderThatNeverReadsDelaysNeitherProducersNorOtherReaders) {
  Fixture fixture;
  const auto silent = fixture.Subscribe();  // Never reads.
  const auto reader = fixture.Subscribe();
  ASSERT_EQ(Type(*Receive(reader.get())), "snapshot");
  // Large changes fill the silent reader's buffer within a few frames.
  const std::string large(300U * 1024U, 'p');
  auto slowest = std::chrono::steady_clock::duration::zero();
  std::uint64_t last_tick = 0U;
  const auto started = std::chrono::steady_clock::now();
  for (int round = 0; round < 12; ++round) {
    const auto before = std::chrono::steady_clock::now();
    fixture.Publish(ManagerStatusSection::kLogicalScene, large + std::to_string(round));
    fixture.Tick();
    slowest = std::max(slowest, std::chrono::steady_clock::now() - before);
    // The reading subscriber sees every round's tick.
    for (;;) {
      const auto frame = Receive(reader.get());
      ASSERT_TRUE(frame.has_value());
      last_tick = std::max(last_tick, Tick(*frame));
      if (last_tick == static_cast<std::uint64_t>(round + 1))
        break;
    }
    std::this_thread::sleep_for(250ms);
  }
  // Producers do memory work only, whatever the readers do.
  EXPECT_LT(slowest, 50ms);
  // The silent reader was dropped after the 2 s send deadline: its socket
  // reports the hang-up once its buffer is drained.
  ASSERT_GE(std::chrono::steady_clock::now() - started, 2500ms);
  bool closed = false;
  for (int index = 0; index < 64 && !closed; ++index)
    closed = !Receive(silent.get(), 500ms).has_value();
  EXPECT_TRUE(closed);
}

/// A listening socket in a fresh directory, as the Manager's run root holds.
struct Listener final {
  std::filesystem::path directory;
  Fd socket;
};

Listener Listen() {
  char pattern[] = "/tmp/manyforge-manager-status-XXXXXX";
  const char *created = ::mkdtemp(pattern);
  EXPECT_NE(created, nullptr);
  Listener listener{created, Fd(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0))};
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  const auto path = (listener.directory / std::string(kManagerStatusSocketFileName)).string();
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1U);
  EXPECT_EQ(::bind(listener.socket.get(), reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);
  EXPECT_EQ(::listen(listener.socket.get(), 16), 0);
  return listener;
}

Fd Connect(const Listener &listener) {
  Fd client(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  const auto path = (listener.directory / std::string(kManagerStatusSocketFileName)).string();
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1U);
  EXPECT_EQ(::connect(client.get(), reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);
  return client;
}

TEST(ManagerStatusStream, AFifthSubscriberIsRefusedAndStopEndsEverySubscription) {
  Fixture fixture;
  auto listener = Listen();
  std::vector<Fd> clients;
  {
    std::jthread acceptor([&](const std::stop_token stop) {
      fixture.stream.Run(listener.socket.get(), stop);
    });
    for (std::size_t index = 0; index < ManagerStatusStream::kMaximumSubscribers; ++index) {
      clients.push_back(Connect(listener));
      const auto snapshot = Receive(clients.back().get());
      ASSERT_TRUE(snapshot.has_value());
      EXPECT_EQ(Type(*snapshot), "snapshot");
    }
    const auto refused = Connect(listener);
    const auto error = Receive(refused.get());
    ASSERT_TRUE(error.has_value());
    EXPECT_EQ(Type(*error), "error");
    EXPECT_EQ(error->find_object_member("error")->find_object_member("code")->as_string(),
              "manager_status_subscribers_full");
    // The four keep their streams.
    fixture.Tick();
    for (const auto &client : clients)
      EXPECT_EQ(Type(*Receive(client.get())), "keepalive");
  }  // Stop: the acceptor ends every writer before it returns.
  for (const auto &client : clients)
    EXPECT_FALSE(Receive(client.get(), 300ms).has_value());
  std::filesystem::remove_all(listener.directory);
}


// ---------------------------------------------------------------------------
// The `scene_change` records (OD-400).
// ---------------------------------------------------------------------------

core::SceneTransactionRequestDTO SceneRequest(core::SceneOperationRequestDTO operation) {
  core::SceneTransactionRequestDTO request{
      core::PublicRequestContextDTO{core::RequestKey{}, "composer_ui"},
      {},
      {},
      std::move(operation),
      std::nullopt,
  };
  return request;
}

core::SceneTransactionRequestDTO AddObjectRequest() {
  return SceneRequest(core::AddObjectRequestDTO{
      core::SceneResourceId("box_1"),
      core::BoxShapeDTO{{0.1, 0.2, 0.3}},
      {},
      core::CellSceneFrameRefDTO{core::CellId("cell-a")},
  });
}

TEST(SceneChangeRecord, ASucceededAddCarriesItsRevisionAndCaller) {
  auto request = AddObjectRequest();
  request.request_id = "req-1";
  request.request_transport = "http";
  EXPECT_EQ(detail::SceneChangeRecord(7U, request, "succeeded", nullptr, 4U, 2.5),
            R"({"client_address":null,"duration_ms":2.5,"error":null,"operation_kind":"add_object",)"
            R"("outcome":"succeeded","principal_id":null,"request_id":"req-1",)"
            R"("scene_resource_id":"box_1","scene_revision_id":4,"sequence":7,)"
            R"("source_label":"composer_ui","transport":"http"})");
}

TEST(SceneChangeRecord, ARefusedDetachNamesNoObjectAndCarriesItsTypedError) {
  auto request = SceneRequest(core::DetachCarriedObjectRequestDTO{
      core::CarriedObjectAttachmentId("attachment.1"),
      core::CarriedObjectAttachmentRevision("revision.1"),
      {},
      core::CellSceneFrameRefDTO{core::CellId("cell-a")},
  });
  request.attribution.principal_id = "operator.7";
  auto error = core::MakeError("carried_object_not_found");
  error.producer = "component_manager";
  EXPECT_EQ(detail::SceneChangeRecord(1U, request, "refused", &error,
                                      std::nullopt, 0.0),
            std::string(R"({"client_address":null,"duration_ms":0,"error":)") +
                content_identity::canonical_json(
                    core::ErrorLeanCanonicalValue(error)) +
                R"(,"operation_kind":"detach_carried_object","outcome":"refused",)"
                R"("principal_id":"operator.7","request_id":null,)"
                R"("scene_resource_id":null,"scene_revision_id":null,"sequence":1,)"
                R"("source_label":"composer_ui","transport":null})");
}

TEST(SceneChangeRecord, AnObservedSetReplacementNamesNoSingleObject) {
  auto request = SceneRequest(core::ReplaceObservedSetRequestDTO{
      core::ControllableComponentId("camera"), 2U, {}, std::nullopt});
  const auto record = parse_canonical_json(
      detail::SceneChangeRecord(3U, request, "succeeded", nullptr, 9U, 1.0));
  EXPECT_EQ(record.find_object_member("operation_kind")->as_string(),
            "replace_observed_set");
  EXPECT_TRUE(record.find_object_member("scene_resource_id")->is_null());
}

TEST(SceneChangeRecord, KeepsTheWholeTypedErrorIncludingItsCutOutsideText) {
  // The record carries the typed error whole (OD-520 (1)); its outside text
  // was cut once where it entered ManyForge and is marked (OD-515 C14).
  auto error = core::MakeError("scene_commit_failed");
  error.producer = "component_manager";
  core::SetExternalText(error, std::string(5000U, 'a'));
  const auto record = parse_canonical_json(detail::SceneChangeRecord(
      2U, AddObjectRequest(), "unknown", &error, std::nullopt, 1.0));
  const auto *encoded = record.find_object_member("error");
  ASSERT_NE(encoded, nullptr);
  const auto *external = encoded->find_object_member("external_text");
  ASSERT_NE(external, nullptr);
  EXPECT_EQ(external->find_object_member("text")->as_string().size(),
            link::kExternalTextBytes);
  EXPECT_TRUE(external->find_object_member("cut")->as_bool());
  EXPECT_EQ(record.find_object_member("outcome")->as_string(), "unknown");
}

TEST(SceneChangeRecord, OneLargestRecordAlwaysFitsOneFrame) {
  // Every text at its bound in its most expensive encoding (control bytes
  // are 6 bytes each, quotes and backslashes 2), the error's outside text
  // at its bound and the longest numbers: the record stays within its JSON
  // bound, and one record with its frame envelope fits one frame
  // (OD-400 amendment, C16), so it is never oversized.
  static_assert(SceneChangeFrameMaximumBytes(detail::kSceneChangeRecordMaximumBytes,
                                             kStart.size()) <=
                ManagerStatusStream::kMaximumFrameBytes);
  auto request = AddObjectRequest();
  request.request_context.source_label = std::string(400U, '\x01');
  request.attribution.principal_id = std::string(400U, '"');
  request.request_id = std::string(80U, 'r');
  request.request_transport = "http";
  std::get<core::AddObjectRequestDTO>(request.operation).scene_resource_id =
      core::SceneResourceId(std::string(400U, '\\'));
  auto error = core::MakeError("scene_commit_failed");
  error.producer = "component_manager";
  core::SetExternalText(error, std::string(4000U, '\x02'));
  constexpr std::uint64_t kLargest = 9007199254740991ULL;
  const auto record = detail::SceneChangeRecord(kLargest, request, "succeeded", &error,
                                                kLargest, -1.7976931348623157e308);
  EXPECT_LE(record.size(), detail::kSceneChangeRecordMaximumBytes);
  Fixture fixture;
  fixture.board.PublishSceneChange(std::numeric_limits<std::int64_t>::max(), 1U, record);
  fixture.Tick();
  const auto client = fixture.Subscribe();
  ASSERT_EQ(Type(*Receive(client.get())), "snapshot");
  const auto frame = Receive(client.get());
  ASSERT_TRUE(frame.has_value());
  EXPECT_FALSE(frame->find_object_member("oversized")->as_bool());
  const auto &sent = *frame->find_object_member("record");
  // The error's outside text is kept whole in the record.
  EXPECT_NE(sent.find_object_member("error")->find_object_member("external_text"), nullptr);
  EXPECT_EQ(sent.find_object_member("request_id")->as_string().size(), 64U);
  EXPECT_EQ(sent.find_object_member("source_label")->as_string().size(),
            detail::kSceneChangeNameBytes / 6U);
  EXPECT_EQ(sent.find_object_member("principal_id")->as_string().size(),
            detail::kSceneChangeNameBytes / 2U);
}

// OD-400 amendment with OD-547 (2): a refusal whose details lists exceed
// the lean cut is carried lean (the first item and `<list>_total`), so its
// frame is never oversized. The frame is the fixture the Headless API's
// recorder test reads (test_scene_change_history.py), so the bytes this
// encoder sends are the ones History records.
TEST(SceneChangeRecord, AListBearingRefusalIsCarriedLeanAndFitsOneFrame) {
  auto error = core::MakeError("execution_rejected");
  error.producer = "component_manager";
  auto *details = core::DetailsOf<link::ErrorDetailsKernelRefusalT>(error);
  ASSERT_NE(details, nullptr);
  for (std::uint64_t index = 1U; index <= 5U; ++index) {
    details->busy_resource_ids.push_back("resource." + std::to_string(index));
    details->active_operation_ids.push_back(index);
  }
  details->busy_resource_ids_total = 5U;
  Fixture fixture;
  fixture.Tick();
  fixture.AddSceneChange(
      1U, detail::SceneChangeRecord(1U, AddObjectRequest(), "refused", &error, std::nullopt, 2.5),
      11);
  const auto client = fixture.Subscribe();
  ASSERT_EQ(Type(*Receive(client.get())), "snapshot");
  pollfd inbound{client.get(), POLLIN, 0};
  ASSERT_EQ(::poll(&inbound, 1, 2000), 1);
  std::string bytes(1U << 20U, '\0');
  const auto count = ::recv(client.get(), bytes.data(), bytes.size(), 0);
  ASSERT_GT(count, 0);
  bytes.resize(static_cast<std::size_t>(count));
  const auto frame = parse_canonical_json(bytes);
  EXPECT_EQ(Type(frame), "scene_change");
  EXPECT_FALSE(frame.find_object_member("oversized")->as_bool());
  const auto &lean = *frame.find_object_member("record")
                          ->find_object_member("error")
                          ->find_object_member("details");
  EXPECT_EQ(lean.find_object_member("busy_resource_ids")->as_array(),
            (CanonicalValue::Array{CanonicalValue("resource.1")}));
  EXPECT_EQ(lean.find_object_member("busy_resource_ids_total")->as_number(), 5.0);
  EXPECT_EQ(lean.find_object_member("active_operation_ids")->as_array().size(), 1U);
  EXPECT_EQ(lean.find_object_member("active_operation_ids_total")->as_number(), 5.0);
  // The fixture the recorder test reads holds these bytes.
  std::ifstream fixture_file(MANYFORGE_HEADLESS_API_TESTS_DIR
                             "/fixtures/scene_change_lean_refusal_frame.json");
  ASSERT_TRUE(fixture_file.is_open());
  std::string expected((std::istreambuf_iterator<char>(fixture_file)),
                       std::istreambuf_iterator<char>());
  while (!expected.empty() && expected.back() == '\n')
    expected.pop_back();
  EXPECT_EQ(bytes, expected);
}

} // namespace
} // namespace manyforge::headless
