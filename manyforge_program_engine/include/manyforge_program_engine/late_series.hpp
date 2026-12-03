#pragma once

// The wake-to-quiescence measure (model §2.9; plan step "Late-tick measure";
// OD-213 without a period; inventory gap 27). The time from a run's wake (the
// first event or deadline that woke it) to its quiescence has a budget; a
// span beyond it is late. Late spans are counted, and each series of
// consecutive late spans of one run writes one `program_ticks_late` line
// when it ends (at the first span within the budget, or when the run
// closes) and one more every `line_every` late spans while it lasts; a run
// writes at most `maximum_lines_per_run` lines, after which its late spans
// are only counted. Nothing is stopped or failed for a late span
// (program_scheduling.py `_TickOverrunCounter`, `_count_tick`).

#include "manyforge_program_engine/types.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace manyforge::program_engine {

/// The wake-to-quiescence budget.
// OPEN (S2.1 report, question 1): no decision gives its value. 10 ms is the
// runner's late-tick threshold today (its tick period, D5); confirm or set it.
inline constexpr Nanoseconds kDefaultWakeToQuiescenceBudget = 10 * kMillisecond;

struct LateSeriesLimits {
  std::uint64_t line_every{1000U};
  std::uint64_t maximum_lines_per_run{64U};
};

struct LateCounts {
  std::uint64_t late_spans{};
  Nanoseconds longest_ns{};
  std::uint64_t series{};
  friend bool operator==(const LateCounts &, const LateCounts &) = default;
};

/// One run's late spans. Event loop only.
class LateSeries {
 public:
  LateSeries(RunId run, Nanoseconds budget, LateSeriesLimits limits);

  /// One span from a wake to quiescence; the line to write, if any.
  [[nodiscard]] std::optional<std::string> Record(Nanoseconds span);
  /// The run closed: its open series ends; the line to write, if any.
  [[nodiscard]] std::optional<std::string> End();

  [[nodiscard]] const LateCounts &counts() const noexcept { return counts_; }

 private:
  [[nodiscard]] std::optional<std::string> Line(bool series_ended);

  RunId run_;
  Nanoseconds budget_;
  LateSeriesLimits limits_;
  LateCounts counts_;
  std::uint64_t lines_written_{0U};
  std::uint64_t series_late_{0U};
  Nanoseconds series_longest_{0};
};

}  // namespace manyforge::program_engine
