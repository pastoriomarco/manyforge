#pragma once

#include <manyforge_core/process_diagnostics.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace manyforge::roboplan_backend {

/// One failure of the execution host that no command answer, fault or Kernel
/// record carries whole, for History (the host's records,
/// execution_host_history_record.hpp). Three kinds:
/// - an occurrence: happened once. The same one again (key, code, reason and
///   cause) soon after is counted, not recorded;
/// - a condition raised: holds until it is cleared under its `key`. The first
///   error is recorded whole, repeats are counted;
/// - the condition cleared: its end is recorded with count and duration once
///   it stayed away.
struct HostErrorReport final {
  enum class Kind { kOccurred, kRaised, kCleared };
  Kind kind{Kind::kOccurred};
  /// What the failure is about ("io_rules", "planner_worker"); one condition
  /// per key.
  std::string key;
  core::LogSeverity severity{core::LogSeverity::kError};
  core::ErrorDTO error;
  /// The failure underneath, kept whole in the record (`error.cause` has it
  /// without details).
  std::optional<core::ErrorDTO> source;
  /// How many occurrences this report stands for.
  std::uint64_t occurrences{1U};
};

/// The host's writer of these records.
class IHostErrorHistory {
public:
  virtual ~IHostErrorHistory() = default;
  /// Hands one failure to the writer's thread. Called on any thread, the Stop
  /// and I/O lanes included: one move into fixed storage under a leaf lock; no
  /// formatting, no log line, no socket. False once closed.
  [[nodiscard]] virtual bool Report(HostErrorReport report) noexcept = 0;
  /// Records `error` whole at once, on the calling thread and without waiting
  /// for History. Its reference only when the record was sent: cold paths that
  /// carry the error on.
  [[nodiscard]] virtual std::optional<core::ErrorReference>
  Record(const core::ErrorDTO &error, core::LogSeverity severity) noexcept = 0;
  /// Writes what waits and ends. Every caller returns only when that is done.
  virtual void Close() noexcept {}
};

/// Set once by the host after its start. Without one a report is only counted
/// (HostReportsNotTaken).
void InstallHostErrorHistory(std::shared_ptr<IHostErrorHistory> history) noexcept;
/// Closes the installed writer: at the host's end, and before an immediate
/// process exit, so what was reported is written. Waits for a close already
/// under way on another thread. Never with a lock held.
void CloseHostErrorHistory() noexcept;
/// Reports made without an open writer; the host logs the count at its end.
[[nodiscard]] std::uint64_t HostReportsNotTaken() noexcept;

/// Reports one occurrence. `source`, when given, becomes `error`'s cause and is
/// kept whole in the record.
void RecordHostCondition(std::string_view key, core::ErrorDTO error,
                         core::LogSeverity severity = core::LogSeverity::kError,
                         std::optional<core::ErrorDTO> source = std::nullopt,
                         std::uint64_t occurrences = 1U) noexcept;

/// IHostErrorHistory::Record of the installed writer; without one, one log
/// line and no reference.
[[nodiscard]] std::optional<core::ErrorReference>
RecordWithReference(const core::ErrorDTO &error,
                    core::LogSeverity severity = core::LogSeverity::kError) noexcept;

/// Reports the condition `key` raised, and cleared. A caller clears only what
/// it raised (it keeps that flag), so a healthy path reports nothing. Where
/// the key can outlive its owner or be shared by two owners: HostCondition.
void RaiseHostCondition(std::string_view key, core::ErrorDTO error,
                        std::optional<core::ErrorDTO> source = std::nullopt) noexcept;
void ClearHostCondition(std::string_view key) noexcept;

/// One condition of one owner, under a key no other instance has: a
/// predecessor never ends its successor's. It ends with its owner (End or the
/// destructor); a raise still under way then comes before the end or is
/// dropped. Raise and Clear are as cheap as a report.
class HostCondition final {
public:
  explicit HostCondition(std::string_view name);
  ~HostCondition() { End(); }
  HostCondition(const HostCondition &) = delete;
  HostCondition &operator=(const HostCondition &) = delete;

  void Raise(core::ErrorDTO error, std::optional<core::ErrorDTO> source = std::nullopt) noexcept;
  void Clear() noexcept { Lower(false); }
  /// Clears it for good.
  void End() noexcept { Lower(true); }

private:
  void Lower(bool end) noexcept;

  const std::string key_;
  /// Leaf: orders the raise and the clear with the report they make.
  std::mutex mutex_;
  std::atomic<bool> raised_{false};
  bool ended_{false};
};

} // namespace manyforge::roboplan_backend
