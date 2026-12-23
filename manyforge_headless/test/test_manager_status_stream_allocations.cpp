// The Manager's status stream (OD-216, OD-400 amendment): allocations of a
// subscriber's writer and of a scene change's publication, counted. The
// global operator new is replaced in this binary and counted only on the
// threads that set `g_counting` (the writer this test starts, and the test's
// own thread around a publication). Counting covers a subscription's
// opening, idle status ticks (keepalives), section changes and scene
// changes; the numbers are printed (ALLOCATIONS ...) for the record. A
// `scene_change` frame is sent from bytes encoded once at the record's
// creation: its send allocates nothing (C2 spirit; not a hot path).

// The replaced global operator new and delete pair malloc with free; GCC's
// pairing check, inlined into the standard allocators of this translation
// unit, takes the replaced pair for a mismatch (-Wmismatched-new-delete).
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"

#include "../src/manager_status_stream.hpp"
#include "../src/scene_change_record_internal.hpp"

#include <gtest/gtest.h>

#include <poll.h>
#include <sys/socket.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>

namespace {

std::atomic<std::size_t> g_allocations{0U};
thread_local bool g_counting = false;

}  // namespace

void *operator new(const std::size_t size) {
  if (g_counting)
    g_allocations.fetch_add(1U, std::memory_order_relaxed);
  if (void *block = std::malloc(size == 0U ? 1U : size))
    return block;
  throw std::bad_alloc();
}
void *operator new[](const std::size_t size) { return operator new(size); }
// Out of line (as test_status_stream_allocations.cpp): inlined into a
// caller, GCC pairs the free with the caller's new (-Wmismatched-new-delete).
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

namespace manyforge::headless {
namespace {

using content_identity::CanonicalValue;
using namespace std::chrono_literals;

constexpr std::size_t kRounds = 40U;

/// The next frame's type, or empty on timeout or EOF (the frame is parsed
/// on this thread, which does not count).
std::string ReceiveType(const int fd) {
  pollfd inbound{fd, POLLIN, 0};
  if (::poll(&inbound, 1, 2000) <= 0)
    return {};
  std::string buffer(1U << 20U, '\0');
  const auto count = ::recv(fd, buffer.data(), buffer.size(), 0);
  if (count <= 0)
    return {};
  buffer.resize(static_cast<std::size_t>(count));
  return content_identity::parse_canonical_json(buffer)
      .find_object_member("type")
      ->as_string();
}

/// A scene change record as the Manager encodes it (a refused add with its
/// typed error), built before counting.
std::string Record(const std::uint64_t sequence) {
  core::SceneTransactionRequestDTO request{
      core::PublicRequestContextDTO{core::RequestKey{}, "composer_ui"},
      {},
      {},
      core::AddObjectRequestDTO{
          core::SceneResourceId("box_1"),
          core::BoxShapeDTO{{0.1, 0.2, 0.3}},
          {},
          core::CellSceneFrameRefDTO{core::CellId("cell-a")},
      },
      std::nullopt,
  };
  request.request_id = "req-1";
  request.request_transport = "http";
  auto error = core::MakeError("scene_commit_failed");
  error.producer = "component_manager";
  return detail::SceneChangeRecord(sequence, request, "refused", &error, std::nullopt, 2.5);
}

struct Fixture final {
  core::ExecutionEventChangeSignal signal;
  ManagerStatusBoard board{signal};
  ManagerStatusStream stream{board, "0123456789abcdef"};
  std::uint64_t scene_changes{};

  void Section(const ManagerStatusSection section, const std::string &text) {
    static_cast<void>(board.Publish(
        section, 7, CanonicalValue(CanonicalValue::Object{{"text", CanonicalValue(text)}})));
    board.NotifyIfChanged();
  }

  /// One scene change's publication as the Manager makes it; returns the
  /// allocations it made (the record is encoded before, not counted).
  std::size_t SceneChange() {
    const auto record = Record(scene_changes + 1U);
    const auto before = g_allocations.load();
    g_counting = true;
    board.PublishSceneChange(9, ++scene_changes, record);
    g_counting = false;
    const auto made = g_allocations.load() - before;
    board.NotifyIfChanged();
    return made;
  }
};

/// The writer's allocations from `before` on, once it has had time to return
/// to its wait after the frame just received.
std::size_t Since(const std::size_t before) {
  std::this_thread::sleep_for(20ms);
  return g_allocations.load() - before;
}

TEST(ManagerStatusStreamAllocations, WriterAndPublicationCounts) {
  Fixture fixture;
  fixture.Section(ManagerStatusSection::kManager, "manager-0");
  fixture.Section(ManagerStatusSection::kLogicalScene, "scene");
  fixture.Section(ManagerStatusSection::kSceneRuntime, "runtime");
  fixture.Section(ManagerStatusSection::kViewerPoseSessions, "sessions");
  for (std::size_t index = 0U; index < kSceneChangeRingCapacity; ++index)
    static_cast<void>(fixture.SceneChange());
  fixture.board.AdvanceTick();
  fixture.board.NotifyIfChanged();

  int ends[2]{-1, -1};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ends), 0);
  const private_stream::Fd server(ends[0]);
  const private_stream::Fd client(ends[1]);
  const auto opened = g_allocations.load();
  std::jthread writer([&](const std::stop_token stop) {
    g_counting = true;
    fixture.stream.Serve(server.get(), stop);
  });

  // The opening: the snapshot, four sections and the held records.
  ASSERT_EQ(ReceiveType(client.get()), "snapshot");
  for (std::size_t index = 0U; index < 4U; ++index)
    ASSERT_EQ(ReceiveType(client.get()), "section");
  for (std::size_t index = 0U; index < kSceneChangeRingCapacity; ++index)
    ASSERT_EQ(ReceiveType(client.get()), "scene_change");
  const auto opening = Since(opened);

  // Idle: one keepalive per status tick.
  auto mark = g_allocations.load();
  for (std::size_t round = 0U; round < kRounds; ++round) {
    fixture.board.AdvanceTick();
    fixture.board.NotifyIfChanged();
    ASSERT_EQ(ReceiveType(client.get()), "keepalive");
  }
  const auto idle = Since(mark);

  // Steady state: one section change per round.
  mark = g_allocations.load();
  for (std::size_t round = 0U; round < kRounds; ++round) {
    fixture.Section(ManagerStatusSection::kManager, "manager-" + std::to_string(round + 1U));
    ASSERT_EQ(ReceiveType(client.get()), "section");
  }
  const auto sections = Since(mark);

  // Steady state: one scene change per round.
  std::size_t published = 0U;
  mark = g_allocations.load();
  for (std::size_t round = 0U; round < kRounds; ++round) {
    const auto before = g_allocations.load();
    published += fixture.SceneChange();
    mark += g_allocations.load() - before;  // the publication is not the writer's
    ASSERT_EQ(ReceiveType(client.get()), "scene_change");
  }
  const auto scene_changes = Since(mark);

  std::printf("ALLOCATIONS opening=%zu idle_per_keepalive=%.2f per_section_frame=%.2f "
              "per_scene_change_frame=%.2f per_scene_change_publication=%.2f\n",
              opening, static_cast<double>(idle) / kRounds,
              static_cast<double>(sections) / kRounds,
              static_cast<double>(scene_changes) / kRounds,
              static_cast<double>(published) / kRounds);
  // A scene change frame is sent from bytes encoded at the record's
  // creation: no allocation per send.
  EXPECT_EQ(scene_changes, 0U);
  writer.request_stop();
  fixture.signal.Notify();
}

}  // namespace
}  // namespace manyforge::headless
