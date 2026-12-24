#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <string>
#include <limits>
#include <optional>
#include <string_view>

namespace manyforge::core {

/// UTC nanoseconds (>= 0) as the ISO text REST publishes for a time:
/// `YYYY-MM-DDTHH:MM:SS.nnnnnnnnnZ`. Presentation only.
[[nodiscard]] inline std::string UtcIsoTextFromNs(const std::int64_t utc_ns) {
  const std::time_t seconds = static_cast<std::time_t>(utc_ns / 1000000000LL);
  std::tm value{};
  static_cast<void>(::gmtime_r(&seconds, &value));
  char output[40];
  const auto count = std::snprintf(output, sizeof output, "%04d-%02d-%02dT%02d:%02d:%02d.%09lldZ",
                                   value.tm_year + 1900, value.tm_mon + 1, value.tm_mday, value.tm_hour,
                                   value.tm_min, value.tm_sec, static_cast<long long>(utc_ns % 1000000000LL));
  return std::string(output, static_cast<std::size_t>(count));
}

/// Strict ISO-8601 UTC text (`YYYY-MM-DDTHH:MM:SS[.fraction](Z|+hh:mm|-hh:mm)`,
/// at most 9 fraction digits) as UTC nanoseconds since the epoch. Only where
/// text times of an earlier version enter (an older journal or History file,
/// a launcher's marker file). Unknown, leap-second or out-of-int64 times have
/// no value.
[[nodiscard]] inline std::optional<std::int64_t> UtcNsFromIsoText(const std::string_view wall) noexcept {
  if (wall.size() < 20U || wall.size() > 35U || wall[4] != '-' || wall[7] != '-' ||
      (wall[10] != 'T' && wall[10] != 't' && wall[10] != ' ') ||
      wall[13] != ':' || wall[16] != ':') {
    return std::nullopt;
  }
  const auto digits = [wall](std::size_t start, std::size_t count) {
    int result = 0;
    for (std::size_t i = start; i < start + count; ++i) {
      if (i >= wall.size() || wall[i] < '0' || wall[i] > '9') return -1;
      result = result * 10 + wall[i] - '0';
    }
    return result;
  };
  const int year = digits(0U, 4U), month = digits(5U, 2U), day = digits(8U, 2U);
  const int hour = digits(11U, 2U), minute = digits(14U, 2U), second = digits(17U, 2U);
  if (year < 0 || month < 1 || day < 1 || hour < 0 || hour > 23 ||
      minute < 0 || minute > 59 || second < 0 || second > 59) return std::nullopt;
  const std::chrono::year_month_day date{std::chrono::year{year},
      std::chrono::month{static_cast<unsigned>(month)}, std::chrono::day{static_cast<unsigned>(day)}};
  if (!date.ok()) return std::nullopt;
  std::size_t offset = 19U;
  std::int64_t fraction = 0;
  if (wall[offset] == '.') {
    const auto start = ++offset;
    while (offset < wall.size() && wall[offset] >= '0' && wall[offset] <= '9') {
      if (offset - start >= 9U) return std::nullopt;
      fraction = fraction * 10 + wall[offset++] - '0';
    }
    if (offset == start) return std::nullopt;
    for (auto count = offset - start; count < 9U; ++count) fraction *= 10;
  }
  int zone_seconds = 0;
  if (offset + 1U == wall.size() && (wall[offset] == 'Z' || wall[offset] == 'z')) {
    // Explicit UTC.
  } else if (offset + 6U == wall.size() && (wall[offset] == '+' || wall[offset] == '-') &&
             wall[offset + 3U] == ':') {
    const auto h = digits(offset + 1U, 2U), m = digits(offset + 4U, 2U);
    if (h < 0 || h > 23 || m < 0 || m > 59) return std::nullopt;
    zone_seconds = (h * 3600 + m * 60) * (wall[offset] == '-' ? -1 : 1);
  } else {
    return std::nullopt;
  }
  const auto seconds = std::chrono::sys_days(date).time_since_epoch().count() * 86400LL +
                       hour * 3600 + minute * 60 + second - zone_seconds;
  constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
  if (seconds < 0 || seconds > (maximum - fraction) / 1000000000LL) return std::nullopt;
  return seconds * 1000000000LL + fraction;
}

}  // namespace manyforge::core
