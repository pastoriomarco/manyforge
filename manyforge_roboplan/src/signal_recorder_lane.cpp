#include "signal_recorder_lane.hpp"

#include <manyforge_content_identity/content_identity.hpp>

#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_private_stream/history_record.hpp>

#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <limits>
#include <utility>

namespace manyforge::roboplan_backend::host_detail {
namespace {

// One segment row's raw bytes: the shared History content segment (its
// base64 is a 192 KiB row).
constexpr std::size_t kSegmentBytes = private_stream::history::kHistoryContentSegmentRawBytes;
using content_identity::CanonicalValue;
using ros2_control_execution::SignalRecording;
using ros2_control_execution::SignalSectionKind;
using ros2_control_execution::SignalTrigger;
using Object = CanonicalValue::Object;
using Array = CanonicalValue::Array;

CanonicalValue Count(const std::uint64_t value) {
  return value <= 9007199254740991ULL ? CanonicalValue(static_cast<double>(value))
                                      : CanonicalValue(std::to_string(value));
}
// A stamp or a nanosecond count: a number up to 2^53, decimal text above.
CanonicalValue Nanoseconds(const std::int64_t value) {
  return value >= 0 ? content_identity::nonnegative_int64_value(value) : CanonicalValue(std::to_string(value));
}
std::string Base64(const std::byte *data, const std::size_t size) {
  constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((size + 2U) / 3U * 4U);
  for (std::size_t i = 0; i < size; i += 3U) {
    std::uint32_t chunk = static_cast<std::uint32_t>(data[i]) << 16U;
    if (i + 1U < size) chunk |= static_cast<std::uint32_t>(data[i + 1U]) << 8U;
    if (i + 2U < size) chunk |= static_cast<std::uint32_t>(data[i + 2U]);
    out += alphabet[(chunk >> 18U) & 63U];
    out += alphabet[(chunk >> 12U) & 63U];
    out += i + 1U < size ? alphabet[(chunk >> 6U) & 63U] : '=';
    out += i + 2U < size ? alphabet[chunk & 63U] : '=';
  }
  return out;
}
CanonicalValue TriggerValue(const SignalRecording::Trigger &t) {
  Object out{{"kind", CanonicalValue(std::string(to_string(t.kind)))},
             {"stamp_ns", Nanoseconds(t.stamp_ns)}};
  switch (t.kind) {
    case SignalTrigger::kStop:
    case SignalTrigger::kGoalAborted:
    case SignalTrigger::kGoalRejected:
      // The goal's key: operation, participant ordinal, generation.
      out.emplace_back("operation_id", Count(t.a));
      out.emplace_back("ordinal", Count(t.b >> 32U));
      out.emplace_back("generation", Count(t.b & 0xFFFFFFFFULL));
      break;
    case SignalTrigger::kEmergencyStop:
    case SignalTrigger::kProtectiveStop:
    case SignalTrigger::kControllerFault:
      out.emplace_back("component_id", CanonicalValue(t.reason));
      break;
    case SignalTrigger::kOperatorMark:
      out.emplace_back("reason", CanonicalValue(t.reason));
      break;
  }
  return CanonicalValue(std::move(out));
}

}  // namespace

std::string SignalRecorderLane::RecordingId(const std::uint64_t host_epoch, const std::uint64_t counter) {
  std::array<char, 40> text{};
  const auto size = std::snprintf(text.data(), text.size(), "%016llx-%llu",
                                  static_cast<unsigned long long>(host_epoch),
                                  static_cast<unsigned long long>(counter));
  return std::string(text.data(), static_cast<std::size_t>(size));
}

std::vector<SignalRecorderLane::Event>
SignalRecorderLane::EventsOf(const SignalRecording &recording, const std::uint64_t host_epoch,
                             const CanonicalValue &configuration) {
  const auto id = RecordingId(host_epoch, recording.counter);
  const auto &bytes = recording.bytes;
  const auto segments = (bytes.size() + kSegmentBytes - 1U) / kSegmentBytes;
  Array digests;
  for (std::size_t i = 0; i < segments; ++i) {
    const auto size = std::min(kSegmentBytes, bytes.size() - i * kSegmentBytes);
    digests.emplace_back(content_identity::sha256_digest(std::string_view(
        reinterpret_cast<const char *>(bytes.data() + i * kSegmentBytes), size)));
  }
  Array triggers;
  for (const auto &trigger : recording.triggers) triggers.push_back(TriggerValue(trigger));
  Array sections;
  for (const auto &block : recording.blocks) {
    Array fields, joints;
    for (const auto &field : block.fields)
      fields.emplace_back(Object{{"name", CanonicalValue(field.name)}, {"type", CanonicalValue(field.type)}});
    for (const auto &joint : block.joint_names) joints.emplace_back(joint);
    Object section{{"name", CanonicalValue(block.name)},
                                 {"kind", CanonicalValue(std::string(to_string(block.kind)))},
                                 {"joint_names", CanonicalValue(std::move(joints))},
                                 {"fields", CanonicalValue(std::move(fields))},
                                 {"stride_bytes", Count(block.stride_bytes)},
                                 {"rows", Count(block.rows)},
                                 {"dropped_rows", Count(block.dropped_rows)},
                                 {"ring_wrapped", CanonicalValue(block.ring_wrapped)},
                                 {"offset", Count(block.offset)},
                                 {"length", Count(block.length)}};
    if (block.section_id) section.emplace_back("section_id", Count(*block.section_id));
    sections.emplace_back(std::move(section));
  }
  Object header{
      {"schema_version", CanonicalValue("manyforge.signal_recording.v1")},
      {"signal_recording_id", CanonicalValue(id)},
      {"window", CanonicalValue(Object{
                     {"begin_ns", Nanoseconds(recording.window_begin_ns)},
                     {"end_ns", Nanoseconds(recording.window_end_ns)},
                     {"pre_seconds", CanonicalValue(ros2_control_execution::SignalRecorder::kPreSeconds)},
                     {"post_seconds", CanonicalValue(ros2_control_execution::SignalRecorder::kPostSeconds)}})},
      {"triggers", CanonicalValue(std::move(triggers))},
      {"triggers_not_listed", Count(recording.triggers_not_listed)},
      {"incidents_not_saved", Count(recording.incidents_not_saved)},
      {"layout", CanonicalValue(Object{{"byte_order", CanonicalValue("little_endian")},
                                       {"sections", CanonicalValue(std::move(sections))}})},
      {"coverage", CanonicalValue(Object{{"dropped_rows", Count(recording.dropped_rows)},
                                         {"ring_wrapped", CanonicalValue(recording.ring_wrapped)},
                                         {"rows_omitted_for_size", Count(recording.rows_omitted_for_size)},
                                         {"truncated_tail", CanonicalValue(recording.truncated_tail)}})},
      {"bytes", Count(bytes.size())},
      {"segment_bytes", Count(kSegmentBytes)},
      {"segment_digests", CanonicalValue(std::move(digests))},
      {"configuration", configuration}};
  std::vector<Event> events;
  events.push_back({"signal_recording_saved", "WARN", CanonicalValue(std::move(header))});
  for (std::size_t i = 0; i < segments; ++i) {
    const auto size = std::min(kSegmentBytes, bytes.size() - i * kSegmentBytes);
    events.push_back({"signal_recording_segment", "INFO",
                      CanonicalValue(Object{{"schema_version", CanonicalValue("manyforge.signal_recording_segment.v1")},
                                            {"signal_recording_id", CanonicalValue(id)},
                                            {"segment_index", Count(i)},
                                            {"segment_count", Count(segments)},
                                            {"data_base64", CanonicalValue(Base64(bytes.data() + i * kSegmentBytes, size))}})});
  }
  return events;
}

SignalRecorderLane::SignalRecorderLane(std::shared_ptr<ros2_control_execution::SignalRecorder> recorder,
                                       std::shared_ptr<core::IClock> clock, Sink sink,
                                       const std::uint64_t host_epoch, CanonicalValue configuration)
    : recorder_(std::move(recorder)),
      clock_(std::move(clock)),
      sink_(std::move(sink)),
      host_epoch_(host_epoch),
      configuration_(std::move(configuration)),
      stop_fd_(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK)) {
  if (stop_fd_ < 0)
    throw core::ProblemError("signal_recorder_lane.stop", core::ProblemKind::unavailable);
}

SignalRecorderLane::~SignalRecorderLane() {
  StopThread();
  ::close(stop_fd_);
}

void SignalRecorderLane::StopThread() noexcept {
  if (!thread_.joinable()) return;
  thread_.request_stop();
  const std::uint64_t one = 1U;
  const auto written = ::write(stop_fd_, &one, sizeof(one));
  static_cast<void>(written);
  thread_.join();
}

void SignalRecorderLane::Shutdown() noexcept {
  StopThread();
  SaveOpenRecordingsTruncated();
}

void SignalRecorderLane::Start() {
  thread_ = std::jthread([this](std::stop_token stop) {
    ::pthread_setname_np(::pthread_self(), "mf_signal_rec");
    while (!stop.stop_requested()) {
      recorder_->ClearWake();
      Poll();
      // Sleep until a trigger, the open window's end or the stop.
      int timeout_ms = -1;
      if (const auto due = recorder_->NextDue()) {
        const auto left = *due - clock_->now();
        timeout_ms = left <= 0 ? 0
                               : static_cast<int>(std::min<std::int64_t>(
                                     (left + 999'999) / 1'000'000, std::numeric_limits<int>::max()));
      }
      std::array<pollfd, 2> fds{{{recorder_->WakeDescriptor(), POLLIN, 0}, {stop_fd_, POLLIN, 0}}};
      static_cast<void>(::poll(fds.data(), fds.size(), timeout_ms));
    }
  });
}

void SignalRecorderLane::Poll() noexcept {
  try {
    std::vector<SignalRecording> recordings;
    recorder_->Collect(clock_->now(), false, recordings);
    Save(recordings);
  } catch (...) {
    recorder_->NoteNotSaved();
  }
}

void SignalRecorderLane::SaveOpenRecordingsTruncated() noexcept {
  try {
    std::vector<SignalRecording> recordings;
    recorder_->Collect(clock_->now(), true, recordings);
    Save(recordings);
  } catch (...) {
    recorder_->NoteNotSaved();
  }
}

void SignalRecorderLane::Save(std::vector<SignalRecording> &recordings) noexcept {
  for (const auto &recording : recordings) {
    try {
      if (!sink_ || !sink_(EventsOf(recording, host_epoch_, configuration_))) recorder_->NoteNotSaved();
    } catch (...) {
      recorder_->NoteNotSaved();
    }
  }
}

}  // namespace manyforge::roboplan_backend::host_detail
