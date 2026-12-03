#include "manyforge_program_engine/late_series.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <string>

namespace manyforge::program_engine {

LateSeries::LateSeries(const RunId run, const Nanoseconds budget,
                       const LateSeriesLimits limits)
    : run_(run), budget_(budget), limits_(limits) {}

std::optional<std::string> LateSeries::Record(const Nanoseconds span) {
  if (span <= budget_) {
    if (series_late_ == 0U)
      return std::nullopt;
    auto line = Line(true);
    series_late_ = 0U;
    series_longest_ = 0;
    return line;
  }
  if (series_late_ == 0U)
    ++counts_.series;
  ++counts_.late_spans;
  counts_.longest_ns = std::max(counts_.longest_ns, span);
  ++series_late_;
  series_longest_ = std::max(series_longest_, span);
  if (limits_.line_every != 0U && series_late_ % limits_.line_every == 0U)
    return Line(false);
  return std::nullopt;
}

std::optional<std::string> LateSeries::End() {
  if (series_late_ == 0U)
    return std::nullopt;
  auto line = Line(true);
  series_late_ = 0U;
  series_longest_ = 0;
  return line;
}

std::optional<std::string> LateSeries::Line(const bool series_ended) {
  if (lines_written_ >= limits_.maximum_lines_per_run)
    return std::nullopt;
  ++lines_written_;
  // The runner's `manyforge_fault code=program_ticks_late` line
  // (program_scheduling.py `_write_late_tick_line`), with the budget in
  // place of the tick period (D5).
  std::string line = "manyforge_fault code=";
  line += core::error_codes::kProgramTicksLate;
  line += " program_run_id=" + std::to_string(run_);
  line += " budget_ns=" + std::to_string(budget_);
  line += " late_ticks=" + std::to_string(series_late_);
  line += " longest_tick_ns=" + std::to_string(series_longest_);
  line += " episode_ended=" + std::to_string(series_ended ? 1 : 0);
  line += " late_ticks_total=" + std::to_string(counts_.late_spans);
  line += " longest_tick_ns_total=" + std::to_string(counts_.longest_ns);
  line += " episodes_total=" + std::to_string(counts_.series);
  line += " line=" + std::to_string(lines_written_);
  line += " max_lines=" + std::to_string(limits_.maximum_lines_per_run);
  return line;
}

}  // namespace manyforge::program_engine
