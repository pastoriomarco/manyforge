// The gateway core's event follower (`ExecutionEvents`) against the REAL
// execution host stream (`ExecutionEventStream`, manyforge_roboplan/src/
// execution_event_stream.hpp, built here as manyforge_roboplan's
// test_execution_event_stream builds it) over a real SEQPACKET socket in a
// private run root, with an in-memory journal and state: the typed opening,
// snapshot then deltas, resume after the last delivered cursor, the host's
// typed error frames (the stream failure with its History record id, the
// "full" refusal) (C13, C14).

#include "execution_event_stream.hpp"

#include <gtest/gtest.h>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <manyforge_private_stream/history_record.hpp>
#include <manyforge_private_stream/packet_framing.hpp>

#include "gateway_event_frames.hpp"
#include "manyforge_headless/gateway_events.hpp"

namespace manyforge::headless::gateway {
namespace {

namespace cat = link::catalog;
namespace ps = private_stream;
namespace tf = test_frames;
using core::ExecutionEventChangeSignal;
using core::OperationJournalEventDTO;
using core::OperationJournalEventPageDTO;
using roboplan_backend::host_detail::ExecutionEventProgressRows;
using roboplan_backend::host_detail::ExecutionEventStream;
using roboplan_backend::host_detail::ExecutionEventStreamSource;
using namespace std::chrono_literals;

constexpr std::string_view kStartId = "00000000000003f9";
constexpr auto kLong = std::chrono::nanoseconds(30s);

/// The journal and the state facts the host stream reads.
struct FakeOwner final {
  std::mutex mutex;
  std::condition_variable reported;
  std::uint64_t committed{};

  bool WaitForCommit(std::uint64_t sequence) {
    std::unique_lock lock(mutex);
    return reported.wait_for(lock, kLong, [&] { return committed == sequence; });
  }

  std::vector<std::uint64_t> sequences;
  tf::StateFacts facts;
  std::optional<std::uint64_t> progress;  // One executing operation, or none.
  std::string page_failure;               // A page read throws this (empty: none).

  ExecutionEventStreamSource Source() {
    return {
        [this](tf::Builder &fbb) {
          std::lock_guard lock(mutex);
          return tf::WriteState(fbb, facts);
        },
        [this](const std::uint64_t after) {
          std::lock_guard lock(mutex);
          if (!page_failure.empty()) throw std::runtime_error(page_failure);
          OperationJournalEventPageDTO page{{}, after, false};
          for (const auto sequence : sequences) {
            if (sequence <= after) continue;
            if (page.events.size() == 16U) {
              page.has_more = true;
              break;
            }
            OperationJournalEventDTO event{};
            event.sequence = sequence;
            page.events.push_back(std::move(event));
            page.next_after_sequence = sequence;
          }
          return page;
        },
        [](tf::Builder &fbb, const OperationJournalEventDTO &event) {
          return tf::WriteEvent(fbb, event.sequence);
        },
        [this](tf::Builder &fbb) {
          std::lock_guard lock(mutex);
          std::vector<flatbuffers::Offset<link::OperationProgress>> rows;
          if (progress) rows.push_back(link::CreateOperationProgress(fbb, *progress, 1U, 0.5));
          return ExecutionEventProgressRows{fbb.CreateVector(rows), rows.size()};
        },
        [this](std::uint64_t cursor) {
          std::lock_guard lock(mutex);
          committed = cursor;
          reported.notify_all();
        }};
  }
};

std::string Type(const EventMessage &message) {
  EXPECT_NE(message, nullptr);
  if (message == nullptr) return "<none>";
  return message->find_object_member("type")->as_string();
}

double Sequence(const EventMessage &message) {
  if (Type(message) != "event") return -1.0;
  return message->find_object_member("event")->find_object_member("sequence")->as_number();
}

class RealHostFixture : public ::testing::Test {
 protected:
  void SetUp() override {
    char pattern[] = "/tmp/mf-gateway-host-XXXXXX";
    ASSERT_NE(::mkdtemp(pattern), nullptr);
    root_ = pattern;
    ::chmod(root_.c_str(), 0700);
    listener_ = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    ASSERT_GE(listener_, 0);
    const auto path = (root_ / std::string(kExecutionEventsSocketFile)).string();
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1U);
    ASSERT_EQ(::bind(listener_, reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);
    ASSERT_EQ(::chmod(path.c_str(), 0600), 0);
    ASSERT_EQ(::listen(listener_, 16), 0);
  }

  void TearDown() override {
    if (events_) events_->Close();
    runner_ = {};
    for (const int fd : {listener_, history_})
      if (fd >= 0) ::close(fd);
    std::filesystem::remove_all(root_);
  }

  /// The real host stream; its History run root is this run root.
  void StartHost() {
    runner_ = {};
    stream_.emplace(owner_.Source(), std::string(kStartId), root_, signal_);
    runner_ = std::jthread([this](std::stop_token stop) { stream_->Run(listener_, stop); });
  }

  std::shared_ptr<EventSubscription> Follow() {
    ExecutionEventsOptions options;
    options.backoff_initial = 1ms;
    options.backoff_maximum = 20ms;
    events_ = std::make_unique<ExecutionEvents>(root_, kStartId, options);
    auto subscription = events_->Subscribe();
    events_->Start();
    return subscription;
  }

  /// The next message other than a heartbeat.
  static EventMessage Next(EventSubscription &subscription) {
    for (;;) {
      auto message = subscription.Next(kLong);
      if (message == nullptr || Type(message) != "heartbeat") return message;
    }
  }

  void Append(const std::uint64_t sequence) {
    {
      std::lock_guard lock(owner_.mutex);
      owner_.sequences.push_back(sequence);
    }
    signal_.Notify();
  }

  ExecutionEventChangeSignal signal_;
  FakeOwner owner_;
  std::filesystem::path root_;
  int listener_{-1};
  int history_{-1};
  std::optional<ExecutionEventStream> stream_;
  std::jthread runner_;
  std::unique_ptr<ExecutionEvents> events_;
};

TEST_F(RealHostFixture, OnlyHistoryCommitsAdvanceDeliveryEvenOnADetachedFeed) {
  owner_.sequences = {4, 9};
  StartHost();
  const auto subscription = Follow();
  ASSERT_EQ(Type(Next(*subscription)), "snapshot");
  ASSERT_EQ(Sequence(Next(*subscription)), 4.0);
  ASSERT_EQ(Sequence(Next(*subscription)), 9.0);
  // Re-open this consumer's feed after the first row. Neither the shared
  // reader nor the new subscribe cursor counts as a History commit.
  subscription->Resync();
  ASSERT_EQ(Type(Next(*subscription)), "disconnected");
  ASSERT_EQ(Type(Next(*subscription)), "snapshot");
  ASSERT_EQ(Sequence(Next(*subscription)), 9.0);
  {
    std::lock_guard lock(owner_.mutex);
    EXPECT_EQ(owner_.committed, 0U);
  }
  subscription->HistoryCommitted(4);
  ASSERT_TRUE(owner_.WaitForCommit(4));
  subscription->HistoryCommitted(9);
  ASSERT_TRUE(owner_.WaitForCommit(9));
}

TEST_F(RealHostFixture, HistoryRoomWakesTheSubscriptionWithoutTakingAJournalRow) {
  owner_.sequences = {4, 9};
  StartHost();
  const auto subscription = Follow();
  ASSERT_EQ(Type(Next(*subscription)), "snapshot");

  subscription->HistoryRoom();
  std::vector<double> rows;
  std::size_t room_signals = 0;
  for (int index = 0; index < 3; ++index) {
    const auto message = Next(*subscription);
    if (Type(message) == "history_room") {
      ++room_signals;
    } else {
      ASSERT_EQ(Type(message), "event");
      rows.push_back(Sequence(message));
    }
  }
  EXPECT_EQ(room_signals, 1U);
  EXPECT_EQ(rows, (std::vector<double>{4.0, 9.0}));
}

TEST_F(RealHostFixture, TheFollowerGetsTheSnapshotThenTheDeltas) {
  owner_.sequences = {1, 2};
  owner_.facts.change = 3;
  owner_.facts.resident = {{4, 1}};
  StartHost();
  const auto subscription = Follow();
  const auto snapshot = Next(*subscription);
  ASSERT_EQ(Type(snapshot), "snapshot");
  EXPECT_EQ(snapshot->find_object_member("cursor")->as_number(), 0.0);
  EXPECT_EQ(snapshot->find_object_member("reason")->as_string(), "subscribed");
  // The members the event pump reads (execution.py _events_page), nullable
  // ones as null.
  const auto &state = *snapshot->find_object_member("state");
  for (const char *member : {"admission_generation", "execution_owner_ready", "runtime_faults",
                             "active_tcp_baseline", "operations", "stop_progress_sequence"})
    EXPECT_NE(state.find_object_member(member), nullptr) << member;
  for (const char *member :
       {"interrupt_rule_catalog", "interrupt_rule_state_baseline", "last_stop_event_id"}) {
    ASSERT_NE(state.find_object_member(member), nullptr) << member;
    EXPECT_TRUE(state.find_object_member(member)->is_null()) << member;
  }
  EXPECT_TRUE(events_->Connected());
  EXPECT_EQ(events_->RecoveryAssessmentRevision(4), std::optional<std::uint64_t>(1));
  // The retained rows, then each new row as it is journaled.
  EXPECT_EQ(Sequence(Next(*subscription)), 1.0);
  EXPECT_EQ(Sequence(Next(*subscription)), 2.0);
  Append(3);
  const auto row = Next(*subscription);
  EXPECT_EQ(Sequence(row), 3.0);
  EXPECT_EQ(row->find_object_member("event")->find_object_member("record_kind")->as_string(),
            "active_tcp_changed");
  // A changed state, then changed progress.
  {
    std::lock_guard lock(owner_.mutex);
    owner_.facts.change = 4;
    owner_.facts.resident = {{4, 2}};
    owner_.facts.jobs = {{"job-1", link::PlanningJobState::planning}};
  }
  signal_.Notify();
  EXPECT_EQ(Type(Next(*subscription)), "state");
  // The mirrors are updated before the message is handed out.
  EXPECT_EQ(events_->RecoveryAssessmentRevision(4), std::optional<std::uint64_t>(2));
  EXPECT_EQ(events_->PlanningJobState("job-1"), std::optional<std::string>("planning"));
  {
    std::lock_guard lock(owner_.mutex);
    owner_.progress = 4;
  }
  signal_.Notify();
  const auto progress = Next(*subscription);
  ASSERT_EQ(Type(progress), "progress");
  EXPECT_EQ(progress->find_object_member("operation_progress")
                ->as_array()
                .at(0)
                .find_object_member("operation_id")
                ->as_number(),
            4.0);
}

TEST_F(RealHostFixture, AStreamFailureEndsTheLinkWithItsHistoryRecordAndItResumes) {
  // History listening in the run root: the host keeps the cut text there and
  // its frame names the record.
  history_ = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  ASSERT_GE(history_, 0);
  const auto history_path =
      (root_ / std::string(ps::history::kManagerHistorySocketName)).string();
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  std::strncpy(address.sun_path, history_path.c_str(), sizeof(address.sun_path) - 1U);
  ASSERT_EQ(::bind(history_, reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);
  ASSERT_EQ(::listen(history_, 4), 0);
  owner_.sequences = {1};
  StartHost();
  const auto subscription = Follow();
  ASSERT_EQ(Type(Next(*subscription)), "snapshot");
  EXPECT_EQ(Sequence(Next(*subscription)), 1.0);
  subscription->HistoryCommitted(1);
  ASSERT_TRUE(owner_.WaitForCommit(1));
  {
    std::lock_guard lock(owner_.mutex);
    // Forget the report at the server to observe its replay on reconnect.
    owner_.committed = 0;
    owner_.page_failure = std::string(3000U, 'h');
    owner_.sequences.push_back(2);
  }
  signal_.Notify();
  const auto lost = Next(*subscription);
  ASSERT_EQ(Type(lost), "disconnected");
  EXPECT_EQ(lost->find_object_member("code")->as_string(), "execution_event_stream_failed");
  // The outside text cut at its 1 KiB ceiling, marked, and the History
  // record that keeps the error whole named (its reference, OD-547 (1)).
  const auto *text = lost->find_object_member("external_text");
  ASSERT_NE(text, nullptr);
  EXPECT_EQ(text->find_object_member("text")->as_string(), std::string(1024U, 'h'));
  ASSERT_NE(text->find_object_member("cut"), nullptr);
  EXPECT_TRUE(text->find_object_member("cut")->as_bool());
  const auto *reference = lost->find_object_member("reference");
  ASSERT_NE(reference, nullptr);
  ASSERT_NE(reference->find_object_member("sequence"), nullptr);
  EXPECT_GE(reference->find_object_member("sequence")->as_number(), 1.0);
  EXPECT_FALSE(events_->Connected());
  {
    std::lock_guard lock(owner_.mutex);
    owner_.page_failure.clear();
  }
  // A reconnect before the clear may fail again (a snapshot, then its
  // `disconnected`); then a fresh snapshot of the last delivered cursor (1)
  // and the row after it.
  for (;;) {
    const auto message = Next(*subscription);
    ASSERT_NE(message, nullptr);
    if (Type(message) != "snapshot") continue;
    EXPECT_EQ(message->find_object_member("cursor")->as_number(), 1.0);
    const auto after = Next(*subscription);
    ASSERT_NE(after, nullptr);
    if (Type(after) == "disconnected") continue;
    EXPECT_EQ(Sequence(after), 2.0);
    EXPECT_TRUE(owner_.WaitForCommit(1));
    break;
  }
}

TEST_F(RealHostFixture, TheFullRefusalReachesTheFollowerAndItSubscribesOnceThereIsRoom) {
  StartHost();
  // The host's bound of subscribers, each opened as the Manager opens it.
  std::vector<int> others;
  const auto hello = EncodeEventStreamHello(link::Role::manager, kStartId);
  const auto subscribe = EncodeEventStreamSubscribe(0);
  for (std::size_t index = 0; index < ExecutionEventStream::kMaximumSubscribers; ++index) {
    const int client = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    ASSERT_GE(client, 0);
    const auto path = (root_ / std::string(kExecutionEventsSocketFile)).string();
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1U);
    ASSERT_EQ(::connect(client, reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);
    for (const std::string_view request : {std::string_view(hello), std::string_view(subscribe)})
      ASSERT_EQ(ps::SendMessage(client, -1, request, cat::kExecutionEventFrameRequestBytes,
                                std::nullopt),
                ps::MessageSent::kSent);
    // Served: the host's hello arrives.
    std::string bytes;
    bool over = false;
    ASSERT_EQ(ps::ReadMessage(client, -1, bytes, cat::kExecutionEventFrameAnswerBytes, over,
                              ps::FramingClock::now() + 5s),
              ps::PacketRead::kLast);
    const auto *frame = VerifiedEventFrame(bytes);
    ASSERT_NE(frame, nullptr);
    ASSERT_EQ(frame->message_type(), link::ExecutionEventMessage::hello);
    others.push_back(client);
  }
  const auto subscription = Follow();
  const auto refused = Next(*subscription);
  ASSERT_EQ(Type(refused), "disconnected");
  EXPECT_EQ(refused->find_object_member("code")->as_string(), "execution_event_subscribers_full");
  EXPECT_FALSE(events_->Connected());
  // One subscriber leaves: the follower's next reconnect is served.
  ::close(others.back());
  others.pop_back();
  EventMessage message;
  do {
    message = Next(*subscription);
    ASSERT_NE(message, nullptr);
  } while (Type(message) == "disconnected");
  EXPECT_EQ(Type(message), "snapshot");
  EXPECT_TRUE(events_->Connected());
  for (const int client : others) ::close(client);
}

}  // namespace
}  // namespace manyforge::headless::gateway
