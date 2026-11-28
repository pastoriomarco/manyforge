#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

#include <manyforge_core/detail/execution_progress_publication_timing.hpp>
#include <manyforge_core/execution_progress_publication.hpp>

namespace manyforge::core {
namespace {

// Drives the interleaving behind the rare backwards read seen in
// ReaderCompletesEveryReadAgainstAWriterThatNeverPauses, deterministically:
// a reader loads the latest publication (1, slot 1) and pauses; a writer then
// publishes 2 (slot 0, named) and 3 (slot 1 complete, not yet named). A read
// that accepted slot 1 by its stable epoch alone returned 3, and the next read,
// directed to the named publication 2, went backwards.
ExecutionProgressPublication* g_publication = nullptr;
std::thread g_writer;
std::atomic<int> g_stores{0};
std::atomic<bool> g_writer_held{false};
std::atomic<bool> g_writer_release{false};

bool WaitFor(const std::atomic<bool>& flag) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!flag.load(std::memory_order_acquire)) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::yield();
  }
  return true;
}

void HoldSecondStore() {
  if (g_stores.fetch_add(1, std::memory_order_acq_rel) != 1) return;
  g_writer_held.store(true, std::memory_order_release);
  (void)WaitFor(g_writer_release);
}

void PublishTwiceWhileReaderPaused() {
  detail::progress_acquire_hook.store(nullptr, std::memory_order_release);
  detail::progress_store_hook.store(&HoldSecondStore, std::memory_order_release);
  g_writer = std::thread([] {
    (void)g_publication->publish(4, 2, 2, 2);
    (void)g_publication->publish(4, 3, 3, 3);
  });
  (void)WaitFor(g_writer_held);
}

TEST(ExecutionProgressPublicationTimingTest, ReadNeverReturnsNewerThanThePublicationItsLoadNamed) {
  ExecutionProgressPublication publication(ExecutionProgressSourceKind::kBackendCommanded,
                                           ExecutionProgressAuthorityProfile::kCommandedSimulation,
                                           "mock_command_authority", 0);
  ASSERT_TRUE(publication.publish(4, 1, 1, 1).published);
  g_publication = &publication;
  g_stores.store(0, std::memory_order_relaxed);
  g_writer_held.store(false, std::memory_order_relaxed);
  g_writer_release.store(false, std::memory_order_relaxed);
  detail::progress_acquire_hook.store(&PublishTwiceWhileReaderPaused, std::memory_order_release);

  const auto first = publication.acquire();
  ASSERT_TRUE(g_writer_held.load(std::memory_order_acquire));
  const auto second = publication.acquire();
  g_writer_release.store(true, std::memory_order_release);
  g_writer.join();
  detail::progress_store_hook.store(nullptr, std::memory_order_release);
  const auto third = publication.acquire();

  EXPECT_EQ(first.trajectory_time_ns, 2);
  EXPECT_GE(second.trajectory_time_ns, first.trajectory_time_ns);
  EXPECT_GE(second.sequence, first.sequence);
  EXPECT_EQ(third.trajectory_time_ns, 3);
}

}  // namespace
}  // namespace manyforge::core
