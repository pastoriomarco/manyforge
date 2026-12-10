#pragma once

// The execution host's own History record of a free text that enters the
// host and whose wire copy is cut (OD-501 (3), OD-506 (77) S1): the host
// keeps no History; it appends its one record of that text to the Manager's
// over `manager-history.sock` in the Manager run root (history_record.hpp,
// the `writes` command, written behind by the Manager's historian). The
// record holds the code, the producer and the whole text up to the History
// record ceiling; its id, minted here by History's identity rule, is carried
// by the cut wire copy (LinkError.history_event_id).
//
// Never waits for History on the failing path: the connection is made
// without waiting (a local socket either takes it at once or not), the
// failure is sent with the id, and only then is the record sent (Write). When
// History cannot be reached the record is not kept and the copy carries no
// id. Cold path; allocates.

#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>

namespace manyforge::roboplan_backend::host_detail {

class HostHistoryRecord final {
public:
  /// The records' component.
  static constexpr std::string_view kComponent = "manyforge.execution_host";

  /// Mints the record of `message` (event type `code`, severity ERROR,
  /// payload {code, message, producer}; a message past the record ceiling
  /// cut at a UTF-8 boundary and the payload marked `truncated`) and connects
  /// to History without waiting. `event_id()` is empty when
  /// `manager_run_root` is empty or History does not take the connection.
  HostHistoryRecord(const std::filesystem::path &manager_run_root, std::string_view code,
                    std::string_view producer, std::string_view message);
  ~HostHistoryRecord();
  HostHistoryRecord(const HostHistoryRecord &) = delete;
  HostHistoryRecord &operator=(const HostHistoryRecord &) = delete;

  /// The record's id; empty when it will not be kept.
  [[nodiscard]] std::string_view event_id() const noexcept { return event_id_; }

  /// Sends the record, waiting for room at most `deadline`; called once the
  /// failure it keeps went out. The connection ends here.
  void Write(std::chrono::milliseconds deadline) noexcept;

private:
  int fd_{-1};
  std::string event_id_;
  /// The `writes` opening and the {"event"} message, canonical JSON.
  std::string request_;
  std::string event_;
};

}  // namespace manyforge::roboplan_backend::host_detail
