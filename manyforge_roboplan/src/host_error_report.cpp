#include <manyforge_roboplan/host_error_report.hpp>

#include <atomic>
#include <string>
#include <utility>

namespace manyforge::roboplan_backend {
namespace {

std::atomic<std::shared_ptr<IHostErrorHistory>> &Installed() {
  static std::atomic<std::shared_ptr<IHostErrorHistory>> installed;
  return installed;
}

std::atomic<std::uint64_t> not_taken{0U};

/// The report with its producers and cause filled in.
HostErrorReport Made(const HostErrorReport::Kind kind, const std::string_view key,
                     const core::LogSeverity severity, core::ErrorDTO error,
                     std::optional<core::ErrorDTO> source) {
  if (error.producer.empty()) error.producer = "kernel";
  if (source) {
    if (source->producer.empty()) source->producer = "kernel";
    core::SetCause(error, *source);
  }
  return {kind, std::string(key), severity, std::move(error), std::move(source), 1U};
}

void Report(HostErrorReport report) noexcept {
  const bool cleared = report.kind == HostErrorReport::Kind::kCleared;
  const auto history = Installed().load(std::memory_order_acquire);
  if (history && history->Report(std::move(report))) return;
  if (!cleared) not_taken.fetch_add(1U, std::memory_order_relaxed);
}

} // namespace

void InstallHostErrorHistory(std::shared_ptr<IHostErrorHistory> history) noexcept {
  Installed().store(std::move(history), std::memory_order_release);
}

void CloseHostErrorHistory() noexcept {
  // It stays installed: a second closer finds it and waits for the first.
  if (const auto history = Installed().load(std::memory_order_acquire)) history->Close();
}

std::uint64_t HostReportsNotTaken() noexcept { return not_taken.load(std::memory_order_relaxed); }

void RecordHostCondition(const std::string_view key, core::ErrorDTO error,
                         const core::LogSeverity severity,
                         std::optional<core::ErrorDTO> source,
                         const std::uint64_t occurrences) noexcept {
  auto report =
      Made(HostErrorReport::Kind::kOccurred, key, severity, std::move(error), std::move(source));
  report.occurrences = occurrences;
  Report(std::move(report));
}

std::optional<core::ErrorReference> RecordWithReference(const core::ErrorDTO &error,
                                                        const core::LogSeverity severity) noexcept {
  if (const auto history = Installed().load(std::memory_order_acquire))
    return history->Record(error, severity);
  core::LogLine(severity, core::ErrorJson(error), error.code);
  return std::nullopt;
}

void RaiseHostCondition(const std::string_view key, core::ErrorDTO error,
                        std::optional<core::ErrorDTO> source) noexcept {
  Report(Made(HostErrorReport::Kind::kRaised, key, core::LogSeverity::kError, std::move(error),
              std::move(source)));
}

void ClearHostCondition(const std::string_view key) noexcept {
  Report({HostErrorReport::Kind::kCleared, std::string(key), core::LogSeverity::kInfo, {},
          std::nullopt, 1U});
}

HostCondition::HostCondition(const std::string_view name)
    : key_([&] {
        static std::atomic<std::uint64_t> instances{0U};
        return std::string(name) + '#' +
               std::to_string(instances.fetch_add(1U, std::memory_order_relaxed) + 1U);
      }()) {}

void HostCondition::Raise(core::ErrorDTO error, std::optional<core::ErrorDTO> source) noexcept {
  auto report = Made(HostErrorReport::Kind::kRaised, key_, core::LogSeverity::kError,
                     std::move(error), std::move(source));
  const std::lock_guard lock(mutex_);
  if (ended_) return;
  raised_.store(true, std::memory_order_relaxed);
  Report(std::move(report));
}

void HostCondition::Lower(const bool end) noexcept {
  if (!end && !raised_.load(std::memory_order_relaxed)) return;
  HostErrorReport report{HostErrorReport::Kind::kCleared, key_, core::LogSeverity::kInfo, {},
                         std::nullopt, 1U};
  const std::lock_guard lock(mutex_);
  ended_ = ended_ || end;
  if (raised_.exchange(false, std::memory_order_relaxed)) Report(std::move(report));
}

} // namespace manyforge::roboplan_backend
