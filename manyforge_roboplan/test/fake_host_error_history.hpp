#pragma once

#include <manyforge_roboplan/host_error_report.hpp>

#include <algorithm>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend::testing_support {

/// Takes the host's reports in place of its History writer for one test. The
/// writer keeps one record per episode of a key (test_execution_host_history_record);
/// here every report is kept, so a test sees which ones share an episode.
class FakeHostErrorHistory final : public IHostErrorHistory {
public:
  bool Report(HostErrorReport report) noexcept override {
    const std::lock_guard lock(mutex_);
    reports_.push_back(std::move(report));
    return true;
  }
  /// Kept as an occurrence without a key.
  std::optional<core::ErrorReference> Record(const core::ErrorDTO &error,
                                             core::LogSeverity severity) noexcept override {
    const std::lock_guard lock(mutex_);
    reports_.push_back({HostErrorReport::Kind::kOccurred, {}, severity, error, std::nullopt});
    core::ErrorReference reference;
    reference.writer_epoch = 7U;
    reference.sequence = reports_.size();
    return reference;
  }
  [[nodiscard]] std::vector<HostErrorReport> reports() const {
    const std::lock_guard lock(mutex_);
    return reports_;
  }
  /// The reports of `kind` for the code `code` (any code when empty).
  [[nodiscard]] std::size_t count(const HostErrorReport::Kind kind,
                                  const std::string_view code = {}) const {
    const std::lock_guard lock(mutex_);
    return static_cast<std::size_t>(
        std::count_if(reports_.begin(), reports_.end(), [&](const HostErrorReport &report) {
          return report.kind == kind && (code.empty() || report.error.code == code);
        }));
  }

private:
  mutable std::mutex mutex_;
  std::vector<HostErrorReport> reports_;
};

/// Installs a fake for the scope.
class ScopedHostErrorHistory final {
public:
  ScopedHostErrorHistory() { InstallHostErrorHistory(fake_); }
  ~ScopedHostErrorHistory() { InstallHostErrorHistory(nullptr); }
  ScopedHostErrorHistory(const ScopedHostErrorHistory &) = delete;
  ScopedHostErrorHistory &operator=(const ScopedHostErrorHistory &) = delete;
  FakeHostErrorHistory *operator->() const noexcept { return fake_.get(); }

private:
  std::shared_ptr<FakeHostErrorHistory> fake_ = std::make_shared<FakeHostErrorHistory>();
};

} // namespace manyforge::roboplan_backend::testing_support
