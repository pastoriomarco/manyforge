// OD-550 (4): the recorder lane saves a closed window to History as a
// `signal_recording_saved` header and its `signal_recording_segment` rows; a
// recording still waiting for its tail at a clean shutdown is saved at once,
// cut and marked. The host's writes connection is checked against a
// stand-in for the Manager's History socket.

#include "execution_host_history_record.hpp"
#include "signal_recorder_lane.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/time/fake_clock.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/history_record.hpp>
#include <manyforge_private_stream/packet_framing.hpp>

#include <gtest/gtest.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include <filesystem>
#include <string>
#include <vector>

namespace {

using manyforge::content_identity::CanonicalValue;
using manyforge::roboplan_backend::host_detail::HostHistoryStream;
using manyforge::roboplan_backend::host_detail::SignalRecorderLane;
using manyforge::ros2_control_execution::SignalRecorder;
using manyforge::ros2_control_execution::SignalRecording;
using manyforge::ros2_control_execution::SignalTrigger;
namespace history = manyforge::private_stream::history;
namespace ps = manyforge::private_stream;
using namespace std::chrono_literals;

constexpr manyforge::core::TimePoint kSecond = 1000000000LL;

const CanonicalValue &Member(const CanonicalValue &value, std::string_view name) {
  const auto *member = value.find_object_member(name);
  if (member == nullptr) throw std::logic_error(std::string(name));
  return *member;
}

std::string Decode64(const std::string &text) {
  std::string out;
  std::uint32_t buffer = 0;
  int bits = -8;
  for (const char c : text) {
    if (c == '=') break;
    const auto at = std::string_view("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/").find(c);
    buffer = (buffer << 6U) | static_cast<std::uint32_t>(at);
    bits += 6;
    if (bits >= 0) {
      out.push_back(static_cast<char>((buffer >> bits) & 0xFFU));
      bits -= 8;
    }
  }
  return out;
}

struct Fixture {
  std::shared_ptr<SignalRecorder> recorder = std::make_shared<SignalRecorder>();
  std::shared_ptr<manyforge::core::FakeClock> clock = std::make_shared<manyforge::core::FakeClock>();
  std::vector<std::vector<SignalRecorderLane::Event>> saved;
  std::atomic<int> saves{0};
  bool sink_takes = true;
  SignalRecorderLane lane{recorder, clock,
                          [this](std::vector<SignalRecorderLane::Event> &&events) {
                            if (!sink_takes) return false;
                            saved.push_back(std::move(events));
                            saves.fetch_add(1);
                            return true;
                          },
                          0xABCDEF0123456789ULL,
                          CanonicalValue(CanonicalValue::Object{{"application_start_id", CanonicalValue("00ff")}})};
  manyforge::ros2_control_execution::SignalRecorder::SectionPtr arm;
  Fixture() {
    arm = recorder->ConfigureArm("/arm/fjt", std::vector<std::string>{"j1", "j2"}, 100.0);
    manyforge::core::ExecutionControllerSampleDTO sample;
    sample.binding_epoch = manyforge::core::ExecutionBindingEpoch(1U);
    sample.reference_positions_rad = {0.1, 0.2};
    sample.command_positions_rad = {0.1, 0.2};
    sample.measured_positions_rad = {0.1, 0.2};
    for (manyforge::core::TimePoint i = 0; i < 1200; ++i) {
      sample.local_receipt_stamp_ns = i * (kSecond / 100);
      recorder->Sample(*arm, sample);
    }
  }
};

TEST(SignalRecorderLane, ARecordingIsAHeaderAndSegmentsKeyedByOneId) {
  Fixture f;
  f.recorder->Trigger(SignalTrigger::kOperatorMark, 10 * kSecond, 0U, 0U, 0U, "inspect the gripper");
  f.recorder->Trigger(SignalTrigger::kProtectiveStop, 11 * kSecond, 0U, 0U, 0U, "cell/robot");
  f.clock->set(13 * kSecond);
  f.lane.Poll();
  ASSERT_EQ(f.saved.size(), 1U);
  const auto &events = f.saved.front();
  ASSERT_GE(events.size(), 2U);
  const auto &header = events.front();
  EXPECT_EQ(header.event_type, "signal_recording_saved");
  EXPECT_EQ(header.severity, "WARN");
  const auto id = Member(header.payload, "signal_recording_id").as_string();
  EXPECT_EQ(id, "abcdef0123456789-1");
  EXPECT_EQ(SignalRecorderLane::RecordingId(0xABCDEF0123456789ULL, 1U), id);
  const auto &triggers = Member(header.payload, "triggers").as_array();
  ASSERT_EQ(triggers.size(), 2U);
  EXPECT_EQ(Member(triggers[0], "kind").as_string(), "operator_mark");
  EXPECT_EQ(Member(triggers[0], "reason").as_string(), "inspect the gripper");
  EXPECT_EQ(Member(triggers[1], "kind").as_string(), "protective_stop");
  EXPECT_EQ(Member(triggers[1], "component_id").as_string(), "cell/robot");
  const auto &coverage = Member(header.payload, "coverage");
  EXPECT_FALSE(Member(coverage, "truncated_tail").as_bool());
  EXPECT_EQ(Member(coverage, "dropped_rows").as_number(), 0.0);
  EXPECT_EQ(Member(Member(header.payload, "configuration"), "application_start_id").as_string(), "00ff");
  EXPECT_EQ(Member(Member(header.payload, "layout"), "byte_order").as_string(), "little_endian");
  // The segments: in order, whole, each digest the header names, each record
  // within History's payload ceiling, and together the recording's bytes.
  const auto &digests = Member(header.payload, "segment_digests").as_array();
  ASSERT_EQ(digests.size(), events.size() - 1U);
  std::string joined;
  for (std::size_t i = 1U; i < events.size(); ++i) {
    EXPECT_EQ(events[i].event_type, "signal_recording_segment");
    EXPECT_EQ(Member(events[i].payload, "signal_recording_id").as_string(), id);
    EXPECT_EQ(Member(events[i].payload, "segment_index").as_number(), static_cast<double>(i - 1U));
    EXPECT_EQ(Member(events[i].payload, "segment_count").as_number(), static_cast<double>(events.size() - 1U));
    // A row of at most 192 KiB of base64 (the shared 144 KiB raw segment).
    const auto &base64 = Member(events[i].payload, "data_base64").as_string();
    EXPECT_LE(base64.size(), 192U * 1024U);
    const auto raw = Decode64(base64);
    EXPECT_LE(raw.size(), history::kHistoryContentSegmentRawBytes);
    if (i + 1U < events.size()) {
      EXPECT_EQ(raw.size(), history::kHistoryContentSegmentRawBytes);
    }
    EXPECT_EQ(manyforge::content_identity::sha256_digest(raw), digests[i - 1U].as_string());
    joined += raw;
    EXPECT_LT(manyforge::content_identity::canonical_json(events[i].payload).size(),
              history::kMaximumHistorianPayloadBytes);
  }
  EXPECT_LE(manyforge::content_identity::canonical_json(header.payload).size(),
            history::kMaximumHistorianPayloadBytes);
  EXPECT_EQ(Member(header.payload, "bytes").as_number(), static_cast<double>(joined.size()));
  // The window opens kPreSeconds (10 s) before the first trigger (10 s), at
  // 0 s (docs/operations/OBSERVABILITY.md, Signal recordings). The ring holds
  // all 1200 samples, so the first row of the arm block is the 0 s sample,
  // stamp as little-endian i64.
  const auto &sections = Member(Member(header.payload, "layout"), "sections").as_array();
  const auto &arm = sections[0];
  EXPECT_EQ(Member(arm, "name").as_string(), "/arm/fjt");
  const auto offset = static_cast<std::size_t>(Member(arm, "offset").as_number());
  std::uint64_t stamp = 0;
  for (unsigned i = 0; i < 8U; ++i)
    stamp |= static_cast<std::uint64_t>(static_cast<unsigned char>(joined[offset + i])) << (8U * i);
  EXPECT_EQ(stamp, static_cast<std::uint64_t>(10 * kSecond) -
                       static_cast<std::uint64_t>(SignalRecorder::kPreSeconds * 1e9));
}

TEST(SignalRecorderLane, NothingIsSavedBeforeTheTailHasElapsedAndEachRecordingIsSavedOnce) {
  Fixture f;
  f.recorder->Trigger(SignalTrigger::kStop, 10 * kSecond, 1U, 1U << 1U, 0U);
  f.clock->set(11 * kSecond);
  f.lane.Poll();
  EXPECT_TRUE(f.saved.empty());
  f.clock->set(12 * kSecond);
  f.lane.Poll();
  ASSERT_EQ(f.saved.size(), 1U);
  f.lane.Poll();
  EXPECT_EQ(f.saved.size(), 1U);
}

TEST(SignalRecorderLane, ARecordingStillWaitingForItsTailIsSavedAtOnceCutAndMarkedAtCleanShutdown) {
  Fixture f;
  f.recorder->Trigger(SignalTrigger::kOperatorMark, 10 * kSecond, 0U, 0U, 0U, "end of shift");
  f.clock->set(10 * kSecond + kSecond / 2);
  f.lane.Poll();
  EXPECT_TRUE(f.saved.empty());
  f.lane.SaveOpenRecordingsTruncated();
  ASSERT_EQ(f.saved.size(), 1U);
  const auto &header = f.saved.front().front().payload;
  EXPECT_TRUE(Member(Member(header, "coverage"), "truncated_tail").as_bool());
  EXPECT_EQ(Member(Member(header, "window"), "end_ns").as_number(),
            static_cast<double>(10 * kSecond + kSecond / 2));
  // Nothing remains to be saved by a second call or by the lane's own step.
  f.lane.SaveOpenRecordingsTruncated();
  f.clock->set(20 * kSecond);
  f.lane.Poll();
  EXPECT_EQ(f.saved.size(), 1U);
}

TEST(SignalRecorderLane, ARecordingHistoryDidNotTakeIsCountedIntoTheNextHeader) {
  Fixture f;
  f.sink_takes = false;
  f.recorder->Trigger(SignalTrigger::kOperatorMark, 3 * kSecond, 0U, 0U, 0U, "lost");
  f.clock->set(6 * kSecond);
  f.lane.Poll();
  EXPECT_TRUE(f.saved.empty());
  f.sink_takes = true;
  f.recorder->Trigger(SignalTrigger::kOperatorMark, 8 * kSecond, 0U, 0U, 0U, "kept");
  f.clock->set(11 * kSecond);
  f.lane.Poll();
  ASSERT_EQ(f.saved.size(), 1U);
  EXPECT_EQ(Member(f.saved.front().front().payload, "incidents_not_saved").as_number(), 1.0);
}

TEST(HostHistoryStream, SendsEachRecordOnOneWritesConnectionWithItsOwnIdentity) {
  char name[] = "/tmp/manyforge-signal-lane-XXXXXX";
  ASSERT_NE(::mkdtemp(name), nullptr);
  const std::filesystem::path root(name);
  const auto path = (root / std::string(history::kManagerHistorySocketName)).string();
  const int listener = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  ASSERT_GE(listener, 0);
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1U);
  ASSERT_EQ(::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);
  ASSERT_EQ(::listen(listener, 4), 0);
  {
    HostHistoryStream stream(root);
    EXPECT_TRUE(stream.Send("signal_recording_saved", "WARN",
                            CanonicalValue(CanonicalValue::Object{{"signal_recording_id", CanonicalValue("a-1")}}), 2s));
    EXPECT_TRUE(stream.Send("signal_recording_segment", "INFO",
                            CanonicalValue(CanonicalValue::Object{{"signal_recording_id", CanonicalValue("a-1")}}), 2s));
    pollfd ready{listener, POLLIN, 0};
    ASSERT_EQ(::poll(&ready, 1, 2000), 1);
    const int writer = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
    ASSERT_GE(writer, 0);
    const auto read = [&] {
      std::string bytes;
      bool over = false;
      EXPECT_EQ(ps::ReadMessage(writer, -1, bytes, history::kMaximumHistoryMessageBytes, over,
                                ps::FramingClock::now() + 2s),
                ps::PacketRead::kLast);
      return manyforge::content_identity::parse_canonical_json(bytes);
    };
    EXPECT_EQ(Member(read(), "command").as_string(), "writes");
    const auto first = read();
    const auto &event = Member(first, "event");
    EXPECT_EQ(Member(event, "event_type").as_string(), "signal_recording_saved");
    EXPECT_EQ(Member(event, "component").as_string(), "manyforge.execution_host");
    EXPECT_FALSE(Member(event, "event_id").as_string().empty());
    const auto second = read();
    EXPECT_EQ(Member(Member(second, "event"), "event_type").as_string(), "signal_recording_segment");
    ::close(writer);
  }
  // No listener, and a record past History's ceiling: refused, not sent.
  HostHistoryStream none(root / "absent");
  EXPECT_FALSE(none.Send("signal_recording_saved", "WARN", CanonicalValue(CanonicalValue::Object{}), 1s));
  HostHistoryStream big(root);
  EXPECT_FALSE(big.Send("signal_recording_segment", "INFO",
                        CanonicalValue(CanonicalValue::Object{
                            {"data", CanonicalValue(std::string(history::kMaximumHistorianPayloadBytes, 'x'))}}),
                        1s));
  ::close(listener);
  std::filesystem::remove_all(root);
}

// C7: each record is its History payload table, member for member (strict
// reader: an unknown, missing or mistyped member is refused).
TEST(SignalRecorderLane, EveryRecordIsItsHistoryPayloadTable) {
  Fixture f;
  f.recorder->RecordStop(*f.arm, manyforge::ros2_control_execution::SignalStopKind::kCancel,
                         manyforge::core::ControllerGoalId{manyforge::core::OperationNumber(5U), 2U, 3U},
                         10 * kSecond);
  f.recorder->Trigger(SignalTrigger::kOperatorMark, 10 * kSecond, 0U, 0U, 0U, "why");
  f.recorder->Trigger(SignalTrigger::kEmergencyStop, 11 * kSecond, 0U, 0U, 0U, "cell/robot");
  f.clock->set(13 * kSecond);
  f.lane.Poll();
  ASSERT_EQ(f.saved.size(), 1U);
  namespace sj = manyforge::link::schema_json;
  for (const auto &event : f.saved.front()) {
    const int table = sj::TableIndex(event.event_type == "signal_recording_saved"
                                         ? "ManagerHistorySignalRecordingSavedPayload"
                                         : "ManagerHistorySignalRecordingSegmentPayload");
    flatbuffers::FlatBufferBuilder builder;
    builder.Finish(sj::FromCanonicalValue(builder, table, event.payload));
    EXPECT_EQ(manyforge::content_identity::canonical_json(sj::ToCanonicalValue(
                  flatbuffers::GetRoot<flatbuffers::Table>(builder.GetBufferPointer()), table)),
              manyforge::content_identity::canonical_json(event.payload))
        << event.event_type;
  }
}

// A trigger wakes the lane (an eventfd), which then saves the closed window;
// nothing polls on a period.
TEST(SignalRecorderLane, ATriggerWakesTheRunningLane) {
  Fixture f;
  f.clock->set(13 * kSecond);
  f.lane.Start();
  f.recorder->Trigger(SignalTrigger::kOperatorMark, 10 * kSecond, 0U, 0U, 0U, "wake");
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (f.saves.load() == 0 && std::chrono::steady_clock::now() < until)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  EXPECT_EQ(f.saves.load(), 1);
}

// The host's component runtime hook: an e-stop, a protective stop and a
// controller fault each become their trigger, the component id its reason.
TEST(SignalRecorderLane, ComponentStateIncidentsBecomeTheirTriggers) {
  // The host's `HostComponentRuntime::StateIncident` members.
  enum class Incident : std::uint8_t { kEmergencyStop = 1U, kProtectiveStop = 2U, kControllerFault = 4U };
  using manyforge::roboplan_backend::host_detail::TriggerComponentIncident;
  Fixture f;
  TriggerComponentIncident(*f.recorder, Incident::kEmergencyStop, "cell/robot", 10 * kSecond);
  TriggerComponentIncident(*f.recorder, Incident::kProtectiveStop, "cell/robot", 10 * kSecond + 1);
  TriggerComponentIncident(*f.recorder, Incident::kControllerFault, "cell/io", 10 * kSecond + 2);
  f.clock->set(13 * kSecond);
  f.lane.Poll();
  ASSERT_EQ(f.saved.size(), 1U);
  const auto &triggers = Member(f.saved.front().front().payload, "triggers").as_array();
  ASSERT_EQ(triggers.size(), 3U);
  EXPECT_EQ(Member(triggers[0], "kind").as_string(), "emergency_stop");
  EXPECT_EQ(Member(triggers[0], "component_id").as_string(), "cell/robot");
  EXPECT_EQ(Member(triggers[0], "stamp_ns").as_number(), static_cast<double>(10 * kSecond));
  EXPECT_EQ(Member(triggers[1], "kind").as_string(), "protective_stop");
  EXPECT_EQ(Member(triggers[2], "kind").as_string(), "controller_fault");
  EXPECT_EQ(Member(triggers[2], "component_id").as_string(), "cell/io");
}

// Q-9: the host's clean shutdown ends the running lane, then saves the
// recording still waiting for its tail, cut and marked.
TEST(SignalRecorderLane, ShutdownEndsTheLaneAndSavesTheOpenRecordingTruncated) {
  Fixture f;
  f.clock->set(10 * kSecond + kSecond / 2);
  f.lane.Start();
  f.recorder->Trigger(SignalTrigger::kOperatorMark, 10 * kSecond, 0U, 0U, 0U, "end of shift");
  f.lane.Shutdown();
  ASSERT_EQ(f.saves.load(), 1);
  EXPECT_TRUE(Member(Member(f.saved.front().front().payload, "coverage"), "truncated_tail").as_bool());
}

}  // namespace
