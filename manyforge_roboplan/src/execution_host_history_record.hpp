#pragma once

// The execution host's own History record of a typed failure (OD-521 (1), OD-547 (1)):
// the host keeps no History; it appends its record of that failure to the Manager's over
// `manager-history.sock` in the Manager run root (history_record.hpp, the `writes`
// command, written behind by the Manager's historian). The record holds the code, the
// producer and the failure whole (uncut, as its canonical value, no rendered text) and
// the top-level `error_reference` (core::ErrorReferenceText). The reference is drawn
// from the host's one core::ErrorReferenceSource (References(): writer epoch drawn
// once at host start, sequence counted from 1) and set on the carried error: carriers pass code, reason,
// lean details, cause and that reference; History resolves it. This is the host's one
// place that fits a record to History's record ceiling (OD-491, OD-547 (1)).
//
// Never waits for History on the failing path: the connection is made
// without waiting (a local socket either takes it at once or not), the
// failure is sent with the reference, and only then is the record sent (Write). When
// History cannot be reached the record is not kept and the carried error gets no
// reference. A record not kept or not sent is counted (NoteLost): the first of
// an episode is written whole to the diagnostic log, and the count goes to
// the Manager's History with the next connection, as this writer's loss:
// `{"loss": <cumulative>, "writer": kComponent, "writer_epoch": <References()'s
// epoch, as in an error reference>}`. A restarted host counts from 0 in a new epoch. Cold path; allocates.

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_roboplan/host_error_report.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend::host_detail {

class HostHistoryRecord final {
public:
  /// The records' component.
  static constexpr std::string_view kComponent = "manyforge.execution_host";

  /// The host's error references (OD-547 (1)): one writer epoch for the
  /// process, drawn at first use (the host's start), sequence from 1.
  [[nodiscard]] static core::ErrorReferenceSource &References();

  /// Mints the record of the typed failure `error`, whole: payload {code,
  /// producer, error, error_reference}, with the next reference of References(),
  /// and connects to History without waiting. When History takes the
  /// connection the reference is set on `error` (the carried error); otherwise
  /// `kept()` is false and `error` is unchanged. `whole_text`, when not
  /// empty, replaces the error's external text in the record (the carried error
  /// has it cut); the record's external text is then not marked cut. Past
  /// History's record ceiling (kMaximumHistorianPayloadBytes) the record's
  /// external text is cut at a UTF-8 boundary and marked.
  /// `step_errors`, when given, are kept in the record only (record form, not
  /// on the carried error): each present entry whole, keyed by its index.
  HostHistoryRecord(const std::filesystem::path &manager_run_root, std::string_view producer, core::ErrorDTO &error,
                    std::string_view whole_text = {},
                    std::span<const std::optional<core::ErrorDTO>> step_errors = {});
  /// The record of a failure whose reference was taken when it happened
  /// (HostErrorHistory), with that time and severity; `source`, when given, is
  /// the failure underneath, whole as step 0 of `step_errors`.
  struct Taken final {
    core::ErrorReference reference;
    std::int64_t occurred_at_ns{0};
    std::int64_t occurred_at_utc_ns{0};
    core::LogSeverity severity{core::LogSeverity::kError};
  };
  HostHistoryRecord(const std::filesystem::path &manager_run_root, std::string_view producer,
                    const core::ErrorDTO &error, const Taken &taken,
                    const std::optional<core::ErrorDTO> &source);

  /// Records of this process History did not take (cumulative).
  [[nodiscard]] static std::uint64_t Lost() noexcept;
  /// Counts one lost record, nothing else (any thread, the Stop lanes too).
  static void CountLost() noexcept;
  /// CountLost, and its log line (cold paths); `what` (its code or whole JSON) is logged for the
  /// first of an episode, which ends when History was told the count.
  static void NoteLost(std::string_view what) noexcept;
  /// The log line of a lost record already counted.
  static void LogLost(std::string_view what) noexcept;
  /// Tells the Manager's History the count when it changed since it was last
  /// told; true when nothing is left to tell. Never waits for the connection.
  static bool TellLosses(const std::filesystem::path &manager_run_root) noexcept;

  /// The record's payload: {code, producer, error, error_reference} and, with
  /// `step_errors`, `step_errors`: [{index, error}] of the present entries.
  [[nodiscard]] static content_identity::CanonicalValue Payload(
      std::string_view producer, const core::ErrorDTO &error, const core::ErrorReference &reference,
      std::span<const std::optional<core::ErrorDTO>> step_errors = {});
  ~HostHistoryRecord();
  HostHistoryRecord(const HostHistoryRecord &) = delete;
  HostHistoryRecord &operator=(const HostHistoryRecord &) = delete;

  /// True when History took the connection: the record will be kept and the
  /// carried error has its reference.
  [[nodiscard]] bool kept() const noexcept { return kept_; }

  /// Sends the record, waiting for room at most `deadline`; called once the
  /// failure it keeps went out. The connection ends here. True when sent.
  bool Write(std::chrono::milliseconds deadline) noexcept;

private:
  /// The payload of `whole` within History's record ceiling (its external
  /// text cut to fit).
  [[nodiscard]] static content_identity::CanonicalValue Fitted(
      std::string_view producer, core::ErrorDTO whole, const core::ErrorReference &reference,
      std::span<const std::optional<core::ErrorDTO>> step_errors);
  /// Mints the record of `payload` and connects; clears on failure.
  void Mint(const std::filesystem::path &manager_run_root, std::string_view code,
            std::string_view severity, std::int64_t occurred_at_ns, std::int64_t utc_ns,
            content_identity::CanonicalValue payload) noexcept;

  int fd_{-1};
  bool kept_{false};
  /// The `writes` opening and the {"event"} message, canonical JSON.
  std::string request_;
  std::string event_;
};

/// The host's writer of the failures its owners report (host_error_report.hpp).
/// Report moves the failure into fixed storage under one leaf lock and wakes
/// the writer's own thread; that thread makes the references and records,
/// formats, logs and uses the socket. Bounded: kCapacity open failures; one
/// that finds no room is a lost record (counted; the first is kept whole for
/// the writer's log line).
///
/// No flood: the first report of an occurrence or condition is a record,
/// repeats are counted. It ends once it stayed away for the quiet time (a
/// flapping condition stays one episode); its end is one record,
/// `execution_host_condition_ended`, with the count, the duration and the first
/// record's reference as the cause (none when that record was not sent). An
/// occurrence that never repeated gets no end record.
class HostErrorHistory final : public IHostErrorHistory {
public:
  static constexpr std::size_t kCapacity = 64U;
  static constexpr std::chrono::seconds kQuiet{60};
  /// How often an untold loss count is offered again.
  static constexpr std::chrono::seconds kLossRetry{5};
  /// How long the writer waits for room for one record.
  static constexpr std::chrono::milliseconds kSendDeadline{3000};

  explicit HostErrorHistory(std::filesystem::path manager_run_root,
                            std::chrono::nanoseconds quiet = kQuiet);
  ~HostErrorHistory() override;
  HostErrorHistory(const HostErrorHistory &) = delete;
  HostErrorHistory &operator=(const HostErrorHistory &) = delete;

  [[nodiscard]] bool Report(HostErrorReport report) noexcept override;
  [[nodiscard]] std::optional<core::ErrorReference>
  Record(const core::ErrorDTO &error, core::LogSeverity severity) noexcept override;
  /// Writes what waits and the ends due or cleared, tells the losses and ends
  /// the thread, waiting for room at most kSendDeadline in all (beyond a send
  /// already under way). A condition still raised gets no end record. A second
  /// caller waits for the first.
  void Close() noexcept override;

private:
  using Clock = std::chrono::steady_clock;
  /// One open failure; its index is its identity for the writer.
  struct Open final {
    bool used{false};
    std::string id;
    bool condition{false};
    std::uint64_t count{0U};
    /// The worst `late_by_ns` its reports named, if any.
    std::optional<std::uint64_t> late_by_ns;
    Clock::time_point first_at;
    /// A condition's clear, an occurrence's last time; the end is due the quiet
    /// time after it. None while a condition is raised.
    std::optional<Clock::time_point> gone_at;
  };
  struct Waiting final {
    HostErrorReport report;
    std::int64_t occurred_at_ns{0};
    std::int64_t occurred_at_utc_ns{0};
    std::size_t open{0U};
  };
  struct Ended final {
    std::size_t open{0U};
    std::string id;  // Freed after the lock.
    bool recorded{false};
    std::uint64_t count{0U};
    std::optional<std::uint64_t> late_by_ns;
    Clock::duration lasted{};
  };

  void Run(const std::stop_token &stop) noexcept;
  /// Frees the entries whose end is due at `now` (all gone ones with `final`)
  /// into `ended`, which has room for all. Called with `mutex_` held.
  void TakeEndedLocked(Clock::time_point now, bool final, std::vector<Ended> &ended) noexcept;
  void Write(Waiting &waiting, std::chrono::milliseconds deadline) noexcept;
  void WriteEnd(const Ended &ended, std::chrono::milliseconds deadline) noexcept;

  const std::filesystem::path root_;
  const std::chrono::nanoseconds quiet_;
  std::mutex mutex_;
  std::condition_variable_any changed_;
  std::array<Open, kCapacity> open_;
  /// At most one per open failure; its room is reserved.
  std::vector<Waiting> waiting_;
  /// The first report without room since the writer last looked.
  std::optional<HostErrorReport> overflow_;
  bool closed_{false};
  std::once_flag close_once_;
  /// The writer thread's own: each open failure's first record, for its end.
  std::array<core::ErrorCause, kCapacity> first_;
  std::jthread thread_;
};

/// The host's own writes connection to the Manager's History, for records
/// that are no failure (the signal recorder's saved recordings, OD-550 (4)):
/// one connection made without waiting, each record minted and sent in order.
/// Cold path (the recorder lane); allocates.
class HostHistoryStream final {
public:
  explicit HostHistoryStream(std::filesystem::path manager_run_root) noexcept
      : root_(std::move(manager_run_root)) {}
  ~HostHistoryStream();
  HostHistoryStream(const HostHistoryStream &) = delete;
  HostHistoryStream &operator=(const HostHistoryStream &) = delete;

  /// Sends one record of component kComponent: its identity minted here, the
  /// payload at most kMaximumHistorianPayloadBytes. False when History cannot
  /// be reached, the record does not fit or History does not take it within
  /// `deadline`; the connection is then closed and nothing more is sent.
  [[nodiscard]] bool Send(std::string_view event_type, std::string_view severity,
                          content_identity::CanonicalValue payload,
                          std::chrono::milliseconds deadline) noexcept;

private:
  std::filesystem::path root_;
  int fd_{-1};
};

}  // namespace manyforge::roboplan_backend::host_detail
