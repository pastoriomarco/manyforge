#pragma once

// The host's signal recorder lane (OD-550 (4)): a cold thread that, after a
// trigger's post window, takes the recorder's copy of the window, encodes it
// and writes it to History on its own writes connection: one
// `signal_recording_saved` header and its `signal_recording_segment` rows. It
// never runs on a Stop, goal, projection or output path and never waits for
// them; a trigger is one memory write on the trigger's own path.

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/time/iclock.hpp>
#include <manyforge_ros2_control_execution/signal_recorder.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace manyforge::roboplan_backend::host_detail {

/// The recording trigger of a component's state incident (OD-550 (4); the
/// host's component runtime hook, `Incident` being
/// `HostComponentRuntime::StateIncident`): its e-stop, protective stop or
/// controller fault, stamped when the runtime saw it, with the component id
/// as the trigger's reason. One fixed trigger write.
template <typename Incident>
void TriggerComponentIncident(ros2_control_execution::SignalRecorder &recorder, const Incident incident,
                              const std::string &component_id, const std::int64_t when_ns) noexcept {
  using ros2_control_execution::SignalTrigger;
  recorder.Trigger(incident == Incident::kEmergencyStop    ? SignalTrigger::kEmergencyStop
                   : incident == Incident::kProtectiveStop ? SignalTrigger::kProtectiveStop
                                                           : SignalTrigger::kControllerFault,
                   when_ns, 0U, 0U, 0U, component_id);
}

class SignalRecorderLane final {
public:
  struct Event {
    std::string event_type;
    std::string severity;
    content_identity::CanonicalValue payload;
  };
  /// Writes one recording's events in order; false when History did not take
  /// them all.
  using Sink = std::function<bool(std::vector<Event> &&)>;
  /// How long History may take to accept one record before a recording is
  /// given up (a lost peer, not a time limit on the work).
  static constexpr std::chrono::milliseconds kSendDeadline{5000};

  /// `host_epoch`: the host's writer epoch; `configuration`: the identity of
  /// the configuration the rows were recorded under (a canonical object).
  SignalRecorderLane(std::shared_ptr<ros2_control_execution::SignalRecorder> recorder,
                     std::shared_ptr<core::IClock> clock, Sink sink, std::uint64_t host_epoch,
                     content_identity::CanonicalValue configuration);
  ~SignalRecorderLane();
  SignalRecorderLane(const SignalRecorderLane &) = delete;
  SignalRecorderLane &operator=(const SignalRecorderLane &) = delete;

  /// Starts the lane's thread. It sleeps until a trigger wakes it or the
  /// open window ends; it never polls.
  void Start();
  /// One step: saves every recording whose window has closed.
  void Poll() noexcept;
  /// Clean shutdown (OD-589's drain calls this before the host exits): every
  /// recording still waiting for its tail is saved now, cut at the current
  /// time and marked `coverage.truncated_tail`. Returns once the events have
  /// been handed to History (or it did not take them).
  void SaveOpenRecordingsTruncated() noexcept;
  /// The host's clean shutdown (Q-9; ros_managed_runtime_host.cpp, after
  /// the event sessions' seal): ends the lane's thread (a save in progress
  /// completes), then SaveOpenRecordingsTruncated. Once; the destructor then
  /// has no thread to end.
  void Shutdown() noexcept;

  /// The events of one recording: the header, then the segments. Pure.
  [[nodiscard]] static std::vector<Event>
  EventsOf(const ros2_control_execution::SignalRecording &recording, std::uint64_t host_epoch,
           const content_identity::CanonicalValue &configuration);
  /// "<16 lowercase hex epoch>-<counter>", the recording's key in History.
  [[nodiscard]] static std::string RecordingId(std::uint64_t host_epoch, std::uint64_t counter);

private:
  void StopThread() noexcept;
  void Save(std::vector<ros2_control_execution::SignalRecording> &recordings) noexcept;

  std::shared_ptr<ros2_control_execution::SignalRecorder> recorder_;
  std::shared_ptr<core::IClock> clock_;
  Sink sink_;
  std::uint64_t host_epoch_;
  content_identity::CanonicalValue configuration_;
  int stop_fd_{-1};
  std::jthread thread_;
};

}  // namespace manyforge::roboplan_backend::host_detail
