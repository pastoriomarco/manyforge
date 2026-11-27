// The engine's inbox and the link's reader side (contract §1, "Threads and
// rules"): the readers post from their own threads and never wait for the
// loop; the first post after a drain wakes the loop; each item carries its
// post time. The EngineLinkPort test uses a real SEQPACKET socket pair and
// waits on the inbox's own wake with a bounded condition wait, never a sleep.

#include "engine_test_support.hpp"

#include "manyforge_program_engine/engine_link_port.hpp"

#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace manyforge::program_engine;
using namespace manyforge::program_engine::test;

TEST(EngineInbox, PostsFromSeveralThreadsKeepEachThreadsOrder) {
  FakeClock clock;
  CountingWaiter waiter;
  EngineInbox inbox(clock, waiter);
  constexpr int kThreads = 4;
  constexpr int kPosts = 1000;
  std::vector<std::thread> posters;
  for (int t = 0; t < kThreads; ++t)
    posters.emplace_back([&inbox, t] {
      for (int n = 0; n < kPosts; ++n)
        inbox.PostCommand(Command{static_cast<RunId>(t + 1), std::nullopt,
                                  std::to_string(n), {}});
    });
  for (auto &poster : posters)
    poster.join();
  const auto items = inbox.Drain();
  ASSERT_EQ(items.size(), static_cast<std::size_t>(kThreads * kPosts));
  std::vector<int> next(kThreads, 0);
  for (const auto &item : items) {
    const auto &command = std::get<Command>(item.item);
    const auto t = static_cast<int>(command.program_run_id) - 1;
    EXPECT_EQ(command.name, std::to_string(next[t]));
    ++next[t];
  }
  EXPECT_TRUE(inbox.Drain().empty());
}

TEST(EngineInbox, TheFirstPostAfterADrainWakesTheLoop) {
  FakeClock clock;
  CountingWaiter waiter;
  EngineInbox inbox(clock, waiter);
  inbox.PostCommand(Command{1, std::nullopt, "a", {}});
  inbox.PostCommand(Command{1, std::nullopt, "b", {}});
  inbox.PostCommand(Command{1, std::nullopt, "c", {}});
  EXPECT_EQ(waiter.signals.load(), 1U);
  EXPECT_EQ(inbox.Drain().size(), 3U);
  inbox.PostCommand(Command{1, std::nullopt, "d", {}});
  EXPECT_EQ(waiter.signals.load(), 2U);
}

TEST(EngineInbox, EachItemCarriesItsPostTime) {
  FakeClock clock;
  CountingWaiter waiter;
  EngineInbox inbox(clock, waiter);
  const Nanoseconds first = clock.Now();
  inbox.PostCommand(Command{1, std::nullopt, "a", {}});
  clock.Advance(3 * kMs);
  inbox.PostCommand(Command{1, std::nullopt, "b", {}});
  const auto items = inbox.Drain();
  ASSERT_EQ(items.size(), 2U);
  EXPECT_EQ(items[0].posted_ns, first);
  EXPECT_EQ(items[1].posted_ns, first + 3 * kMs);
}

TEST(EngineInbox, HelloAndErrorFramesAreTheLinksOwn) {
  FakeClock clock;
  CountingWaiter waiter;
  EngineInbox inbox(clock, waiter);
  inbox.PostFrame(LinkId::kExecutionHost,
                  el::Hello{el::Role::kExecutionHost, "0000000000000001"});
  inbox.PostFrame(LinkId::kExecutionHost,
                  el::ErrorFrame{el::LinkError{"x", "y", {}, "kernel"}});
  EXPECT_TRUE(inbox.Drain().empty());
  EXPECT_EQ(waiter.signals.load(), 0U);
}

/// Wakes a bounded condition wait at each Signal.
class ConditionWaiter final : public LoopWaiter {
 public:
  void Signal() noexcept override {
    {
      const std::lock_guard lock(mutex_);
      ++signals_;
    }
    changed_.notify_all();
  }
  void Wait(std::optional<Nanoseconds>) override {}
  bool WaitForSignals(const std::uint64_t count) {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, std::chrono::seconds(5),
                             [&] { return signals_ >= count; });
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  std::uint64_t signals_{0U};
};

TEST(EngineLinkPort, TheReaderPostsFramesAndTheCloseToTheInbox) {
  int fds[2] = {-1, -1};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds), 0);
  const std::string start = "00000000000000a1";
  FakeClock clock;
  ConditionWaiter waiter;
  EngineInbox inbox(clock, waiter);
  EngineLinkPort port(LinkId::kExecutionHost, fds[0], el::kExecutionHostLink,
                      start, inbox);
  // The host's side: its hello, then one engine-wide fact.
  const std::string hello =
      el::EncodeFrame(el::Hello{el::Role::kExecutionHost, start});
  ASSERT_EQ(::send(fds[1], hello.data(), hello.size(), MSG_NOSIGNAL),
            static_cast<ssize_t>(hello.size()));
  el::Fact fact;
  fact.seq = 1U;
  fact.fact = "rule_state";
  fact.subject = {{"rule_id", CanonicalValue("r1")}};
  fact.value = {{"state", CanonicalValue("clear")}};
  const std::string bytes = el::EncodeFrame(fact);
  ASSERT_EQ(::send(fds[1], bytes.data(), bytes.size(), MSG_NOSIGNAL),
            static_cast<ssize_t>(bytes.size()));
  ASSERT_TRUE(waiter.WaitForSignals(1U));
  auto items = inbox.Drain();
  ASSERT_EQ(items.size(), 1U);
  const auto &frame = std::get<LinkFrame>(items[0].item);
  EXPECT_EQ(frame.link, LinkId::kExecutionHost);
  EXPECT_EQ(std::get<el::Fact>(frame.frame).fact, "rule_state");

  // The host exits: the close is posted once, with its code.
  ::close(fds[1]);
  ASSERT_TRUE(waiter.WaitForSignals(2U));
  items = inbox.Drain();
  ASSERT_EQ(items.size(), 1U);
  const auto &lost = std::get<LinkLost>(items[0].item);
  EXPECT_EQ(lost.closed->code, "execution_owner_connection_lost");
  port.Close();
}

}  // namespace
