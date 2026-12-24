// The execution host's request key minter (OD-468 (2); request ids build
// spec 2.4): class 1, minter 6, sequence from 1 per start, unique across
// threads.

#include "execution_host_request_key_minter.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <thread>
#include <vector>

namespace manyforge::roboplan_backend::host_detail {
namespace {

TEST(ExecutionHostRequestKeyMinter, KeysAreInternalExecutionHostKeysCountingFromOne) {
  RequestKeyMinter minter;
  const auto first = minter.Mint();
  const auto second = minter.Mint();
  EXPECT_EQ(first.key_class(), core::RequestKeyClass::kInternal);
  EXPECT_EQ(first.part(), 0U);
  EXPECT_EQ(first.origin(), static_cast<std::uint64_t>(core::RequestKeyMinter::kExecutionHost));
  EXPECT_EQ(first.sequence(), 1U);
  EXPECT_EQ(second.sequence(), 2U);
  EXPECT_NE(first, second);
}

// Each start has its own minter: a new one counts from 1 again (the key is
// unique per (start, minter), spec 2.4).
TEST(ExecutionHostRequestKeyMinter, EachMinterCountsOnItsOwn) {
  RequestKeyMinter a;
  RequestKeyMinter b;
  static_cast<void>(a.Mint());
  EXPECT_EQ(b.Mint().sequence(), 1U);
  EXPECT_EQ(a.Mint().sequence(), 2U);
}

TEST(ExecutionHostRequestKeyMinter, ConcurrentMintsNeverRepeat) {
  constexpr std::size_t kThreads = 4U;
  constexpr std::size_t kPerThread = 1000U;
  RequestKeyMinter minter;
  std::vector<std::vector<core::RequestKey>> minted(kThreads);
  {
    std::vector<std::jthread> threads;
    for (std::size_t index = 0U; index < kThreads; ++index)
      threads.emplace_back([&, index] {
        minted[index].reserve(kPerThread);
        for (std::size_t count = 0U; count < kPerThread; ++count)
          minted[index].push_back(minter.Mint());
      });
  }
  std::vector<core::RequestKey> all;
  for (const auto &keys : minted) all.insert(all.end(), keys.begin(), keys.end());
  std::sort(all.begin(), all.end());
  EXPECT_EQ(std::adjacent_find(all.begin(), all.end()), all.end());
  EXPECT_EQ(all.size(), kThreads * kPerThread);
  EXPECT_EQ(all.back().sequence(), kThreads * kPerThread);
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail
