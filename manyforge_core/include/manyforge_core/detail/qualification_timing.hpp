#pragma once

#ifndef MANYFORGE_QUALIFICATION_TIMING
#define MF_TIMING(...) ((void)0)
#else
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace manyforge::core::detail {
inline thread_local std::uint64_t planning_trace_id{};
inline thread_local std::uintptr_t acquired_slot{};

namespace timing {
using Word = std::uint64_t;
struct Row {
  Word ns, a, b, c, d;
};

static_assert(std::atomic<Word>::is_always_lock_free);
template <unsigned Capacity> struct Samples {
  std::atomic<Word> next{};
  Row rows[Capacity]{};

  void record(Word a, Word b, Word c, Word d) noexcept {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const auto i = next.fetch_add(1, std::memory_order_relaxed);
    if (i < Capacity)
      rows[i] = {static_cast<Word>(std::chrono::duration_cast<
                       std::chrono::nanoseconds>(now).count()), a, b, c, d};
  }

  // Only after the managed child has joined all producers.
  void write(std::FILE *out, const char *name) const {
    const auto count = next.load(std::memory_order_relaxed);
    for (Word i = 0; i < count && i < Capacity; ++i) {
      const auto &r = rows[i];
      std::fprintf(out, "%s,%llu,%llu,%llu,%llu,%llu\n", name,
                   static_cast<unsigned long long>(r.ns),
                   static_cast<unsigned long long>(r.a),
                   static_cast<unsigned long long>(r.b),
                   static_cast<unsigned long long>(r.c),
                   static_cast<unsigned long long>(r.d));
    }
    if (count > Capacity)
      std::fprintf(out, "Overflow,0,%llu,0,0,0\n",
                   static_cast<unsigned long long>(count - Capacity));
  }
};

inline Samples<512> StopT0, StopT3, StopHandover, StopWithdraw, StopFence, StopPlanEnter,
    StopPlanLeave, StopClientStart, StopClientWorker, StopClientCancel,
    StopClientReply, StopClientEnd, StopSpec;
inline Samples<6144> SceneLockWait, SceneLockAcquired, SceneCommit,
    SceneBuildStart, SceneBuildEnd;
inline Samples<12288> SlotResolveStart, SlotPublish;
inline Samples<8192> CheckStart, CheckEnd;

inline bool export_csv() {
  const char *path = std::getenv("MANYFORGE_TIMING_CSV");
  if (!path || *path != '/')
    return false;
  auto *out = std::fopen(path, "wx");
  if (!out)
    return false;
  std::fputs("event,ns,a,b,c,d\n", out);
#define MF_WRITE(name) name.write(out, #name)
  MF_WRITE(CheckEnd);
  MF_WRITE(CheckStart);
  MF_WRITE(SceneBuildEnd);
  MF_WRITE(SceneBuildStart);
  MF_WRITE(SceneCommit);
  MF_WRITE(SceneLockAcquired);
  MF_WRITE(SceneLockWait);
  MF_WRITE(SlotPublish);
  MF_WRITE(SlotResolveStart);
  MF_WRITE(StopClientCancel);
  MF_WRITE(StopClientEnd);
  MF_WRITE(StopClientReply);
  MF_WRITE(StopClientStart);
  MF_WRITE(StopClientWorker);
  MF_WRITE(StopFence);
  MF_WRITE(StopHandover);
  MF_WRITE(StopPlanEnter);
  MF_WRITE(StopPlanLeave);
  MF_WRITE(StopSpec);
  MF_WRITE(StopT0);
  MF_WRITE(StopT3);
  MF_WRITE(StopWithdraw);
#undef MF_WRITE
  const auto error = std::ferror(out);
  return std::fclose(out) == 0 && !error;
}
} // namespace timing
} // namespace manyforge::core::detail

#define MF_TIMING_ID(ptr) reinterpret_cast<std::uintptr_t>(ptr)
#define MF_TIMING(event, a, b, c, d)                                         \
  ::manyforge::core::detail::timing::event.record(                           \
      static_cast<std::uint64_t>(a), static_cast<std::uint64_t>(b),         \
      static_cast<std::uint64_t>(c), static_cast<std::uint64_t>(d))
#endif
