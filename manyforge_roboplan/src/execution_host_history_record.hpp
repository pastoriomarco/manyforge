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
// reference. Cold path; allocates.

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <chrono>
#include <optional>
#include <span>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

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
  /// failure it keeps went out. The connection ends here.
  void Write(std::chrono::milliseconds deadline) noexcept;

private:
  /// Mints the record of `payload` and connects; clears on failure.
  void Mint(const std::filesystem::path &manager_run_root, std::string_view code,
            content_identity::CanonicalValue payload) noexcept;

  int fd_{-1};
  bool kept_{false};
  /// The `writes` opening and the {"event"} message, canonical JSON.
  std::string request_;
  std::string event_;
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
