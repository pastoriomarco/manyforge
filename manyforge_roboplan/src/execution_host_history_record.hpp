#pragma once

// The execution host's own History record of a typed failure (OD-521 (1)): the host
// keeps no History; it appends its one record of that failure to the Manager's over
// `manager-history.sock` in the Manager run root (history_record.hpp, the `writes`
// command, written behind by the Manager's historian). The record holds the code, the
// producer and the failure whole, as its canonical value (no rendered text); its id,
// minted here by History's identity rule, is carried by the wire copy
// (ExternalText.history_event_id). This is the host's one place that fits a
// record to History's record ceiling (OD-491, OD-547 (1)).
//
// Never waits for History on the failing path: the connection is made
// without waiting (a local socket either takes it at once or not), the
// failure is sent with the id, and only then is the record sent (Write). When
// History cannot be reached the record is not kept and the copy carries no
// id. Cold path; allocates.

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/error_code.hpp>

#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>

namespace manyforge::roboplan_backend::host_detail {

class HostHistoryRecord final {
public:
  /// The records' component.
  static constexpr std::string_view kComponent = "manyforge.execution_host";

  /// Mints the record of the typed failure `error`, whole: payload {code,
  /// producer, error} (the error as its canonical value, no rendered text),
  /// and connects to History without waiting. Past History's record ceiling
  /// (kMaximumHistorianPayloadBytes) the error's external text is cut at a
  /// UTF-8 boundary and marked. `event_id()` is empty when `manager_run_root`
  /// is empty or History does not take the connection.
  HostHistoryRecord(const std::filesystem::path &manager_run_root, std::string_view code,
                    std::string_view producer, core::ErrorDTO error);
  /// The record's payload: {code, producer, error}.
  [[nodiscard]] static content_identity::CanonicalValue Payload(std::string_view code, std::string_view producer,
                                                                const core::ErrorDTO &error);
  ~HostHistoryRecord();
  HostHistoryRecord(const HostHistoryRecord &) = delete;
  HostHistoryRecord &operator=(const HostHistoryRecord &) = delete;

  /// The record's id; empty when it will not be kept.
  [[nodiscard]] std::string_view event_id() const noexcept { return event_id_; }

  /// Sends the record, waiting for room at most `deadline`; called once the
  /// failure it keeps went out. The connection ends here.
  void Write(std::chrono::milliseconds deadline) noexcept;

private:
  /// Mints the record of `payload` and connects; clears on failure.
  void Mint(const std::filesystem::path &manager_run_root, std::string_view code,
            content_identity::CanonicalValue payload) noexcept;

  int fd_{-1};
  std::string event_id_;
  /// The `writes` opening and the {"event"} message, canonical JSON.
  std::string request_;
  std::string event_;
};

}  // namespace manyforge::roboplan_backend::host_detail
