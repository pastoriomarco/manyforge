#pragma once

// Test-only interleaving points of ExecutionProgressPublication. Only the
// separately compiled test_execution_progress_publication_timing enables them
// (MANYFORGE_CORE_PROGRESS_TIMING); everywhere else they compile to nothing.
// acquire: after an attempt's load of the latest sequence, before its slot read.
// store: after a slot is complete, before the latest sequence names it.
#ifdef MANYFORGE_CORE_PROGRESS_TIMING
#include <atomic>
namespace manyforge::core::detail {
inline std::atomic<void (*)()> progress_acquire_hook{nullptr};
inline std::atomic<void (*)()> progress_store_hook{nullptr};
inline void RunProgressHookForTest(const std::atomic<void (*)()>& hook) {
  if (auto* const run = hook.load(std::memory_order_acquire)) run();
}
}  // namespace manyforge::core::detail
#define MANYFORGE_PROGRESS_ACQUIRE_TEST_POINT() \
  (::manyforge::core::detail::RunProgressHookForTest(::manyforge::core::detail::progress_acquire_hook))
#define MANYFORGE_PROGRESS_STORE_TEST_POINT() \
  (::manyforge::core::detail::RunProgressHookForTest(::manyforge::core::detail::progress_store_hook))
#else
#define MANYFORGE_PROGRESS_ACQUIRE_TEST_POINT() ((void)0)
#define MANYFORGE_PROGRESS_STORE_TEST_POINT() ((void)0)
#endif
