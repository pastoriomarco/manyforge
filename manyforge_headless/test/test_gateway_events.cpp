// The gateway core's event follower, mirrors and subscriptions,
// against a stand-in execution host on a temporary run root that speaks the
// typed stream (execution_events.fbs, marked packets) as the real host does;
// test_gateway_events_host.cpp runs the follower against the real host
// stream. No sleeps: the tests synchronize on the host's accept/recv and on
// the subscription's messages.

#include <gtest/gtest.h>

#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <manyforge_private_stream/packet_framing.hpp>

#include "gateway_event_frames.hpp"
#include "manyforge_headless/gateway_events.hpp"

namespace manyforge::headless::gateway {
namespace {

using V = CanonicalValue;
using O = CanonicalValue::Object;
using A = CanonicalValue::Array;
using namespace std::chrono_literals;

V N(double number) { return V(number); }
V S(const char *text) { return V(text); }

/// A resident row's published recovery assessment (v5, OD-396).
V Assessment(double revision, const char *status = "waiting",
             const char *reason = "terminal_cleanup_pending") {
  return V(O{{"assessment_revision", N(revision)},
             {"reason_code", S(reason)},
             {"status", S(status)}});
}

V Entry(double operation_id, const char *state = "executing",
        V assessment = V(nullptr)) {
  return V(O{{"control_pending", V(false)},
             {"last_control", V(nullptr)},
             {"operation", V(O{{"operation_id", N(operation_id)},
                               {"operation_revision", N(1)},
                               {"state", S(state)}})},
             {"operation_id", N(operation_id)},
             {"recovery_assessment", std::move(assessment)}});
}

V Job(const char *job_id, const char *state, V run = N(3)) {
  return V(O{{"job_id", S(job_id)},
             {"kind", S("pick")},
             {"program_run_id", std::move(run)},
             {"state", S(state)}});
}

V State(double change, A entries = {}, A jobs = {},
        std::optional<double> total = std::nullopt) {
  const double resident_total =
      total ? *total : static_cast<double>(entries.size());
  return V(O{{"active_tcp_baseline", V(A{V(O{{"robot", S("arm")}})})},
             {"operations", V(O{{"change", N(change)},
                                {"faulted", V(A{})},
                                {"faulted_total", N(0)},
                                {"resident", V(std::move(entries))},
                                {"resident_total", N(resident_total)}})},
             {"planning_jobs", V(std::move(jobs))}});
}

std::string Type(const EventMessage &message) {
  EXPECT_NE(message, nullptr);
  if (message == nullptr) return "<none>";
  return message->find_object_member("type")->as_string();
}

std::string Code(const EventMessage &message) {
  if (Type(message) != "disconnected") return "<not disconnected>";
  return message->find_object_member("code")->as_string();
}

namespace cat = link::catalog;
namespace ps = private_stream;
namespace tf = test_frames;
constexpr std::string_view kStartId = "00000000000000ab";

/// One accepted subscriber connection of the stand-in host.
class Connection {
 public:
  explicit Connection(int fd) : fd_(fd) {}
  ~Connection() { Close(); }
  /// The client's opening (its hello of this start and schema version as
  /// Headless, then its subscribe), answered with the host's hello as the
  /// host does; returns the subscribe's `after_cursor`.
  std::uint64_t ReadSubscribe(const std::string &host_hello = tf::HelloFrame()) {
    {
      const auto &hello = ReadOpening();
      EXPECT_EQ(hello.message_type(), link::ExecutionEventMessage::hello);
      if (const auto *client = hello.message_as_hello()) {
        EXPECT_EQ(client->role(), link::Role::headless);
        EXPECT_EQ(client->application_start_id()->string_view(), kStartId);
        EXPECT_EQ(client->schema_version(), cat::kExecutionEventFrameSchemaVersion);
      }
    }
    const auto &subscribe = ReadOpening();
    EXPECT_EQ(subscribe.message_type(), link::ExecutionEventMessage::subscribe);
    const auto *frame = subscribe.message_as_subscribe();
    const std::uint64_t after = frame != nullptr ? frame->after_cursor() : ~0ULL;
    if (!host_hello.empty()) SendBytes(host_hello);
    return after;
  }
  /// One message as marked packets (a connection sized for `maximum`
  /// bytes: a small one sends a message as many packets).
  void SendBytes(const std::string &bytes,
                 const std::size_t maximum = cat::kExecutionEventFrameAnswerBytes) {
    EXPECT_EQ(ps::SendMessage(fd_, -1, bytes, maximum, std::nullopt), ps::MessageSent::kSent);
  }
  /// Waits until the follower closed this connection.
  void ExpectClosed() {
    char byte = 0;
    EXPECT_EQ(::recv(fd_, &byte, 1, 0), 0);
  }
  void Close() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
  }

 private:
  /// One verified client frame (kept in `opening_` until the next read).
  const link::ExecutionEventFrame &ReadOpening() {
    opening_.clear();
    bool over = false;
    EXPECT_EQ(ps::ReadMessage(fd_, -1, opening_, cat::kExecutionEventFrameRequestBytes, over,
                              ps::FramingClock::now() + std::chrono::seconds(30)),
              ps::PacketRead::kLast);
    EXPECT_FALSE(over);
    const auto *frame = VerifiedEventFrame(opening_);
    EXPECT_NE(frame, nullptr);
    if (frame == nullptr) {
      static const std::string empty = tf::HeartbeatFrame(0);
      return *VerifiedEventFrame(empty);
    }
    return *frame;
  }

  int fd_;
  std::string opening_;
};

/// A private run root with a listening `execution-events.sock`.
class FakeHost {
 public:
  explicit FakeHost(bool listen = true) {
    char pattern[] = "/tmp/mf-gateway-events-XXXXXX";
    root_ = ::mkdtemp(pattern);
    ::chmod(root_.c_str(), 0700);
    if (!listen) return;
    listener_ = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const auto path = (root_ / std::string(kExecutionEventsSocketFile)).string();
    std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
    EXPECT_EQ(::bind(listener_, reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);
    ::chmod(path.c_str(), 0600);
    EXPECT_EQ(::listen(listener_, 8), 0);
  }
  ~FakeHost() {
    if (listener_ >= 0) ::close(listener_);
    std::filesystem::remove_all(root_);
  }
  /// Waits for the follower's next connection.
  std::unique_ptr<Connection> Accept() {
    return std::make_unique<Connection>(::accept(listener_, nullptr, nullptr));
  }
  [[nodiscard]] const std::filesystem::path &root() const { return root_; }

 private:
  std::filesystem::path root_;
  int listener_{-1};
};

ExecutionEventsOptions FastOptions() {
  ExecutionEventsOptions options;
  options.backoff_initial = 1ms;
  options.backoff_maximum = 2ms;
  return options;
}

std::unique_ptr<ExecutionEvents> Follower(const FakeHost &host,
                                          ExecutionEventsOptions options = FastOptions()) {
  return std::make_unique<ExecutionEvents>(host.root(), kStartId, options);
}

constexpr auto kLong = std::chrono::nanoseconds(30s);

// ---------------------------------------------------------------------------
// The typed opening and frame check (shared with the Manager).
// ---------------------------------------------------------------------------

TEST(EventStreamFrames, TheOpeningIsAHelloThenASubscribe) {
  const auto hello = EncodeEventStreamHello(link::Role::manager, kStartId);
  const auto *frame = VerifiedEventFrame(hello);
  ASSERT_NE(frame, nullptr);
  ASSERT_EQ(frame->message_type(), link::ExecutionEventMessage::hello);
  EXPECT_EQ(frame->message_as_hello()->role(), link::Role::manager);
  EXPECT_EQ(frame->message_as_hello()->application_start_id()->string_view(), kStartId);
  EXPECT_EQ(frame->message_as_hello()->schema_version(), cat::kExecutionEventFrameSchemaVersion);
  const auto subscribe = EncodeEventStreamSubscribe(42);
  frame = VerifiedEventFrame(subscribe);
  ASSERT_NE(frame, nullptr);
  ASSERT_EQ(frame->message_type(), link::ExecutionEventMessage::subscribe);
  EXPECT_EQ(frame->message_as_subscribe()->after_cursor(), 42U);
  // A start id over the schema's capacity is refused, typed.
  try {
    static_cast<void>(EncodeEventStreamHello(link::Role::headless, std::string(17, 'a')));
    ADD_FAILURE();
  } catch (const GatewayError &error) {
    EXPECT_EQ(error.code(), "execution_event_stream_invalid");
  }
}

TEST(EventStreamFrames, OnlyAVerifiedFrameIsRead) {
  EXPECT_EQ(VerifiedEventFrame("{\"type\":\"event\"}"), nullptr);
  EXPECT_EQ(VerifiedEventFrame(""), nullptr);
  auto event = tf::EventFrame(1);
  EXPECT_NE(VerifiedEventFrame(event), nullptr);
  event.resize(event.size() / 2U);
  EXPECT_EQ(VerifiedEventFrame(event), nullptr);
}

// ---------------------------------------------------------------------------
// The pushed operations mirror (ports manyforge_behavior/tests/
// test_kernel_client.py, OD-213).
// ---------------------------------------------------------------------------

void ExpectCode(const std::function<void()> &call, std::string_view code) {
  try {
    call();
    ADD_FAILURE() << "expected " << code;
  } catch (const GatewayError &error) {
    EXPECT_EQ(error.code(), code);
  }
}

TEST(PushedOperationMirror, AnswersACurrentOperationAsAReadReply) {
  PushedOperationMirror mirror;
  mirror.ApplyState(State(7, A{Entry(4)}));
  const auto envelope = mirror.Envelope(4, 7);
  ASSERT_TRUE(envelope);
  EXPECT_EQ(*envelope,
            V(O{{"ok", V(true)},
                {"command", S("read")},
                {"operation", *Entry(4).find_object_member("operation")},
                {"resident", V(true)},
                {"last_control", V(nullptr)},
                {"control_pending", V(false)},
                {"active_tcp", V(A{V(O{{"robot", S("arm")}})})}}));
}

TEST(PushedOperationMirror, OlderThanTheAcceptanceIsBehind) {
  PushedOperationMirror mirror;
  mirror.ApplyState(State(6));
  ExpectCode([&] { static_cast<void>(mirror.Envelope(4, 7)); }, kEventMirrorBehind);
}

TEST(PushedOperationMirror, CannotShowRetiredUnlistedOrStatelessOperations) {
  PushedOperationMirror mirror;
  mirror.ApplyState(State(9, A{Entry(5)}));
  EXPECT_FALSE(mirror.Envelope(4, 7));  // Retired.
  mirror.ApplyState(State(9, {}, {}, 1));
  EXPECT_FALSE(mirror.Envelope(4, 7));  // Beyond the list's bound.
  O stateless = Entry(4).as_object();
  for (auto &[name, value] : stateless)
    if (name == "operation") value = V(nullptr);
  mirror.ApplyState(State(9, A{V(stateless)}));
  EXPECT_FALSE(mirror.Envelope(4, 7));  // Listed without its state.
}

TEST(PushedOperationMirror, UnavailableUntilTheFirstAndAfterALostStream) {
  PushedOperationMirror mirror;
  ExpectCode([&] { static_cast<void>(mirror.Envelope(4, 0)); }, kEventMirrorUnavailable);
  mirror.ApplyState(State(7, A{Entry(4)}));
  mirror.StreamLost();
  ExpectCode([&] { static_cast<void>(mirror.Envelope(4, 0)); }, kEventMirrorUnavailable);
  mirror.ApplyState(State(8, A{Entry(4, "completed")}));
  EXPECT_EQ(mirror.Envelope(4, 7)
                ->find_object_member("operation")
                ->find_object_member("state")
                ->as_string(),
            "completed");
}

V WithOperations(V operations) {
  O state = State(1).as_object();
  for (auto &[name, value] : state)
    if (name == "operations") value = std::move(operations);
  return V(std::move(state));
}

V Replace(const V &object, const char *member, V value) {
  O members = object.as_object();
  for (auto &[name, current] : members)
    if (name == member) current = value;
  return V(std::move(members));
}

V Without(const V &object, const char *member) {
  O members;
  for (const auto &[name, current] : object.as_object())
    if (name != member) members.emplace_back(name, current);
  return V(std::move(members));
}

TEST(PushedOperationMirror, MalformedTableThrowsAndMakesTheCopyUnavailable) {
  const auto table = [](V change, V resident, V total) {
    return V(O{{"change", std::move(change)},
               {"resident", std::move(resident)},
               {"resident_total", std::move(total)}});
  };
  const std::vector<V> bad{
      V(nullptr),
      table(N(1), V(A{}), N(-1)),
      table(N(-1), V(A{}), N(0)),
      table(N(1), V(nullptr), N(0)),
      table(N(1), V(A{Entry(4)}), N(0)),
      table(N(1), V(A{Entry(4), Entry(4)}), N(2)),
      table(N(1), V(A{Replace(Entry(4), "operation_id", N(5))}), N(1)),
      table(N(1), V(A{Replace(Entry(4), "control_pending", V(nullptr))}), N(1)),
      table(N(1), V(A{Replace(Entry(4), "last_control", N(3))}), N(1)),
      table(N(1), V(A{Replace(Entry(0), "operation", V(nullptr))}), N(1)),
      // v5: the recovery assessment is required, null or well formed.
      table(N(1), V(A{Without(Entry(4), "recovery_assessment")}), N(1)),
      table(N(1), V(A{Replace(Entry(4), "recovery_assessment", N(3))}), N(1)),
      table(N(1), V(A{Entry(4, "failed", Assessment(-1))}), N(1)),
      table(N(1), V(A{Entry(4, "failed", Replace(Assessment(2), "status", N(1)))}), N(1)),
      table(N(1), V(A{Entry(4, "failed", Without(Assessment(2), "reason_code"))}), N(1)),
      table(N(1.5), V(A{}), N(0)),
      V(O{{"change", N(1)}, {"resident", V(A{})}}),
  };
  for (const auto &operations : bad) {
    PushedOperationMirror mirror;
    mirror.ApplyState(State(7, A{Entry(4)}));
    ExpectCode([&] { mirror.ApplyState(WithOperations(operations)); },
               "execution_event_stream_invalid");
    ExpectCode([&] { static_cast<void>(mirror.Envelope(4, 7)); }, kEventMirrorUnavailable);
  }
}

// OD-396: the published recovery-assessment revision of a listed operation.
TEST(PushedOperationMirror, RecoveryAssessmentRevisionIsMemoryOnly) {
  PushedOperationMirror mirror;
  ExpectCode([&] { static_cast<void>(mirror.RecoveryAssessmentRevision(4)); },
             kEventMirrorUnavailable);
  mirror.ApplyState(State(1, A{Entry(4, "failed", Assessment(3)), Entry(5)}));
  EXPECT_EQ(mirror.RecoveryAssessmentRevision(4), std::optional<std::uint64_t>(3));
  EXPECT_EQ(mirror.RecoveryAssessmentRevision(5), std::nullopt);  // Not published.
  EXPECT_EQ(mirror.RecoveryAssessmentRevision(6), std::nullopt);  // Not listed.
  mirror.StreamLost();
  ExpectCode([&] { static_cast<void>(mirror.RecoveryAssessmentRevision(4)); },
             kEventMirrorUnavailable);
}

TEST(PushedOperationMirror, PlanningJobStateIsMemoryOnly) {
  PushedOperationMirror mirror;
  ExpectCode([&] { static_cast<void>(mirror.PlanningJobState("job-1")); },
             kEventMirrorUnavailable);
  mirror.ApplyState(State(1, {}, A{Job("job-1", "done")}));
  EXPECT_EQ(mirror.PlanningJobState("job-1"), std::optional<std::string>("done"));
  EXPECT_EQ(mirror.PlanningJobState("job-2"), std::nullopt);  // Not pushed yet.
  mirror.StreamLost();
  ExpectCode([&] { static_cast<void>(mirror.PlanningJobState("job-1")); },
             kEventMirrorUnavailable);
}

TEST(PushedOperationMirror, MalformedPlanningJobsMakeBothCopiesUnavailable) {
  A nine;
  for (int index = 0; index < 9; ++index)
    nine.push_back(Job(std::to_string(index).c_str(), "done", V(nullptr)));
  const std::vector<V> bad{
      V(nullptr),
      V(A{Job("", "done", V(nullptr))}),
      V(A{Replace(Job("a", "done", V(nullptr)), "kind", S("move"))}),
      V(A{Job("a", "waiting", V(nullptr))}),
      V(A{Job("a", "done", V(nullptr)), Job("a", "done", V(nullptr))}),
      V(std::move(nine)),
      V(A{Job("a", "done", N(0))}),
      V(A{S("row")}),
  };
  for (const auto &rows : bad) {
    PushedOperationMirror mirror;
    mirror.ApplyState(State(7, A{Entry(4)}));
    ExpectCode([&] { mirror.ApplyState(Replace(State(8, A{Entry(4)}), "planning_jobs", rows)); },
               "execution_event_stream_invalid");
    ExpectCode([&] { static_cast<void>(mirror.PlanningJobState("a")); },
               kEventMirrorUnavailable);
    ExpectCode([&] { static_cast<void>(mirror.Envelope(4, 7)); }, kEventMirrorUnavailable);
  }
}

// ---------------------------------------------------------------------------
// The follower against the stand-in host.
// ---------------------------------------------------------------------------

tf::StateFacts Facts(std::uint64_t change, std::vector<tf::Resident> resident = {},
                     std::vector<tf::Job> jobs = {}) {
  tf::StateFacts facts;
  facts.change = change;
  facts.resident = std::move(resident);
  facts.jobs = std::move(jobs);
  return facts;
}

TEST(ExecutionEvents, DeliversSnapshotEventStateAndProgressInOrder) {
  FakeHost host;
  const auto events = Follower(host);
  const auto subscription = events->Subscribe();
  events->Start();
  auto connection = host.Accept();
  EXPECT_EQ(connection->ReadSubscribe(), 0U);
  connection->SendBytes(tf::SnapshotFrame(0));
  connection->SendBytes(tf::EventFrame(1));
  connection->SendBytes(
      tf::StateFrame(Facts(5, {{4, 2}}, {{"job", link::PlanningJobState::planning}})));
  connection->SendBytes(tf::ProgressFrame(4));
  connection->SendBytes(tf::HeartbeatFrame(1));
  const auto snapshot = subscription->Next(kLong);
  EXPECT_EQ(Type(snapshot), "snapshot");
  // The JSON view of the typed frame (the consumers' shapes).
  EXPECT_EQ(snapshot->find_object_member("cursor")->as_number(), 0.0);
  EXPECT_EQ(snapshot->find_object_member("reason")->as_string(), "subscribed");
  EXPECT_TRUE(snapshot->find_object_member("state")
                  ->find_object_member("execution_owner_ready")
                  ->as_bool());
  EXPECT_TRUE(events->Connected());
  const auto event = subscription->Next(kLong);
  EXPECT_EQ(event->find_object_member("event")->find_object_member("sequence")->as_number(), 1.0);
  EXPECT_EQ(event->find_object_member("event")->find_object_member("record_kind")->as_string(),
            "active_tcp_changed");
  EXPECT_EQ(Type(subscription->Next(kLong)), "state");
  // The mirrors are updated before the message is handed out.
  EXPECT_EQ(events->RecoveryAssessmentRevision(4), std::optional<std::uint64_t>(2));
  EXPECT_EQ(events->PlanningJobState("job"), std::optional<std::string>("planning"));
  ExpectCode([&] { static_cast<void>(events->OperationEnvelope(4, 6)); }, kEventMirrorBehind);
  const auto progress = subscription->Next(kLong);
  EXPECT_EQ(Type(progress), "progress");
  EXPECT_EQ(progress->find_object_member("operation_progress")
                ->as_array()
                .at(0)
                .find_object_member("operation_id")
                ->as_number(),
            4.0);
  EXPECT_EQ(Type(subscription->Next(kLong)), "heartbeat");
  EXPECT_EQ(subscription->Next(0ns), nullptr);
  events->Close();
  EXPECT_EQ(subscription->Next(kLong), nullptr);  // Closed with the follower.
}

TEST(ExecutionEvents, AMessageOfManyPacketsIsGatheredWhole) {
  FakeHost host;
  const auto events = Follower(host);
  const auto subscription = events->Subscribe();
  events->Start();
  auto connection = host.Accept();
  connection->ReadSubscribe();
  // 64 resident rows over packets of at most 1 KiB (a 4 KiB send buffer).
  std::vector<tf::Resident> rows;
  for (std::uint64_t id = 1; id <= 64; ++id) rows.push_back({id, id});
  const auto snapshot = tf::SnapshotFrame(0, Facts(9, rows));
  ASSERT_GT(snapshot.size(), 4U * 1024U);
  connection->SendBytes(snapshot, 4096U);
  connection->SendBytes(tf::EventFrame(1));
  EXPECT_EQ(Type(subscription->Next(kLong)), "snapshot");
  EXPECT_EQ(events->RecoveryAssessmentRevision(64), std::optional<std::uint64_t>(64));
  EXPECT_EQ(Type(subscription->Next(kLong)), "event");
  events->Close();
}

TEST(ExecutionEvents, ResumesStrictlyAfterTheLastDeliveredCursor) {
  FakeHost host;
  const auto events = Follower(host);
  const auto subscription = events->Subscribe();
  events->Start();
  auto first = host.Accept();
  EXPECT_EQ(first->ReadSubscribe(), 0U);
  first->SendBytes(tf::SnapshotFrame(0, Facts(3, {{4, 1}})));
  first->SendBytes(tf::EventFrame(1));
  first->SendBytes(tf::EventFrame(2));
  first->Close();
  EXPECT_EQ(Type(subscription->Next(kLong)), "snapshot");
  EXPECT_EQ(Type(subscription->Next(kLong)), "event");
  EXPECT_EQ(Type(subscription->Next(kLong)), "event");
  const auto lost = subscription->Next(kLong);
  EXPECT_EQ(Type(lost), "disconnected");
  EXPECT_EQ(Code(lost), "execution_owner_unavailable");
  EXPECT_EQ(lost->find_object_member("reason")->as_string(), "closed_by_peer");
  // Unavailable, never stale, until the next snapshot.
  ExpectCode([&] { static_cast<void>(events->OperationEnvelope(4, 0)); },
             kEventMirrorUnavailable);
  auto second = host.Accept();
  EXPECT_EQ(second->ReadSubscribe(), 2U);
  second->SendBytes(tf::SnapshotFrame(2, Facts(4, {{4, 1}})));
  EXPECT_EQ(Type(subscription->Next(kLong)), "snapshot");
  EXPECT_EQ(events->RecoveryAssessmentRevision(4), std::optional<std::uint64_t>(1));
  events->Close();
}

TEST(ExecutionEvents, ASilentLinkIsDeadAndReconnects) {
  FakeHost host;
  auto options = FastOptions();
  options.dead_link = 50ms;
  const auto events = Follower(host, options);
  const auto subscription = events->Subscribe();
  events->Start();
  auto first = host.Accept();
  first->ReadSubscribe();
  first->SendBytes(tf::HeartbeatFrame(6));
  EXPECT_EQ(Type(subscription->Next(kLong)), "heartbeat");
  const auto lost = subscription->Next(kLong);
  EXPECT_EQ(Code(lost), "execution_event_stream_dead");
  EXPECT_FALSE(events->Connected());
  auto second = host.Accept();
  EXPECT_EQ(second->ReadSubscribe(), 6U);
  events->Close();
}

TEST(ExecutionEvents, AnErrorFrameEndsTheLinkWithItsTypedError) {
  FakeHost host;
  const auto events = Follower(host);
  const auto subscription = events->Subscribe();
  events->Start();
  auto first = host.Accept();
  first->ReadSubscribe();
  first->SendBytes(tf::SnapshotFrame(0));
  // A cut text: the frame names the History record keeping the error whole
  // (its reference, OD-547 (1)).
  first->SendBytes(tf::ErrorFrame("execution_event_stream_failed", "journal read failed", true, 1U));
  EXPECT_EQ(Type(subscription->Next(kLong)), "snapshot");
  const auto lost = subscription->Next(kLong);
  EXPECT_EQ(Code(lost), "execution_event_stream_failed");
  const auto *text = lost->find_object_member("external_text");
  ASSERT_NE(text, nullptr);
  EXPECT_EQ(text->find_object_member("text")->as_string(), "journal read failed");
  EXPECT_TRUE(text->find_object_member("cut")->as_bool());
  const auto *reference = lost->find_object_member("reference");
  ASSERT_NE(reference, nullptr);
  EXPECT_EQ(reference->find_object_member("writer_epoch")->as_number(), 7.0);
  EXPECT_EQ(reference->find_object_member("sequence")->as_number(), 1.0);
  EXPECT_FALSE(events->Connected());
  auto second = host.Accept();
  EXPECT_EQ(second->ReadSubscribe(), 0U);
  events->Close();
}

TEST(ExecutionEvents, TheFullRefusalEndsTheLinkAndItReconnects) {
  FakeHost host;
  const auto events = Follower(host);
  const auto subscription = events->Subscribe();
  events->Start();
  // The host reads the opening of a subscriber beyond its bound and answers
  // only its error frame (no hello).
  auto refused = host.Accept();
  refused->ReadSubscribe("");
  refused->SendBytes(tf::ErrorFrame("execution_event_subscribers_full", "full"));
  const auto lost = subscription->Next(kLong);
  EXPECT_EQ(Code(lost), "execution_event_subscribers_full");
  const auto *text = lost->find_object_member("external_text");
  ASSERT_NE(text, nullptr);
  EXPECT_EQ(text->find_object_member("text")->as_string(), "full");
  EXPECT_FALSE(text->find_object_member("cut")->as_bool());
  EXPECT_EQ(lost->find_object_member("reference"), nullptr);
  auto second = host.Accept();
  EXPECT_EQ(second->ReadSubscribe(), 0U);
  second->SendBytes(tf::SnapshotFrame(0));
  EXPECT_EQ(Type(subscription->Next(kLong)), "snapshot");
  events->Close();
}

TEST(ExecutionEvents, TheHostsHelloComesFirstOfThisSchemaVersion) {
  FakeHost host;
  const auto events = Follower(host);
  const auto subscription = events->Subscribe();
  events->Start();
  auto first = host.Accept();
  first->ReadSubscribe(tf::HelloFrame(cat::kExecutionEventFrameSchemaVersion + 1U));
  EXPECT_EQ(Code(subscription->Next(kLong)), "link_schema_version_mismatch");
  auto second = host.Accept();
  second->ReadSubscribe("");
  second->SendBytes(tf::SnapshotFrame(0));  // No hello first.
  EXPECT_EQ(Code(subscription->Next(kLong)), "execution_event_stream_invalid");
  events->Close();
}

TEST(ExecutionEvents, AnInvalidMessageOrTableIsNotDeliveredAndNotPassed) {
  FakeHost host;
  const auto events = Follower(host);
  const auto subscription = events->Subscribe();
  events->Start();
  auto first = host.Accept();
  first->ReadSubscribe();
  first->SendBytes(tf::SnapshotFrame(0, Facts(1, {{4, 1}})));
  first->SendBytes(tf::EventFrame(3));
  first->SendBytes("{\"type\":\"event\"}");
  EXPECT_EQ(Type(subscription->Next(kLong)), "snapshot");
  EXPECT_EQ(Type(subscription->Next(kLong)), "event");
  EXPECT_EQ(Code(subscription->Next(kLong)), "execution_event_stream_invalid");
  auto second = host.Accept();
  EXPECT_EQ(second->ReadSubscribe(), 3U);
  second->SendBytes(tf::SnapshotFrame(3, Facts(1, {{4, 1}})));
  second->SendBytes(tf::EventFrame(4));
  // A table listing more operations than it counts.
  auto invalid = Facts(6, {{4, 1}});
  invalid.resident_total = 0U;
  second->SendBytes(tf::StateFrame(invalid));
  EXPECT_EQ(Type(subscription->Next(kLong)), "snapshot");
  EXPECT_EQ(Type(subscription->Next(kLong)), "event");
  const auto lost = subscription->Next(kLong);
  EXPECT_EQ(Code(lost), "execution_event_stream_invalid");
  ExpectCode([&] { static_cast<void>(events->OperationEnvelope(4, 0)); },
             kEventMirrorUnavailable);
  auto third = host.Accept();
  EXPECT_EQ(third->ReadSubscribe(), 4U);
  events->Close();
}

double Sequence(const EventMessage &message) {
  if (Type(message) != "event") return -1.0;
  return message->find_object_member("event")->find_object_member("sequence")->as_number();
}

TEST(ExecutionEvents, AFullSubscriptionHoldsTheMessageAndLosesNothing) {
  FakeHost host;
  auto options = FastOptions();
  options.subscription_capacity = 2;
  const auto events = Follower(host, options);
  const auto lagging = events->Subscribe();
  const auto other = events->Subscribe();
  events->Start();
  auto shared = host.Accept();
  EXPECT_EQ(shared->ReadSubscribe(), 0U);
  shared->SendBytes(tf::SnapshotFrame(5));
  for (const std::uint64_t sequence : {6U, 7U, 8U, 9U, 10U}) shared->SendBytes(tf::EventFrame(sequence));
  // Both queues hold two; the third message waits for room in both, on the
  // one connection, and the others behind it stay unread.
  EXPECT_EQ(Type(lagging->Next(kLong)), "snapshot");
  EXPECT_EQ(Type(other->Next(kLong)), "snapshot");
  for (const double sequence : {6.0, 7.0, 8.0, 9.0, 10.0}) {
    EXPECT_EQ(Sequence(lagging->Next(kLong)), sequence);
    EXPECT_EQ(Sequence(other->Next(kLong)), sequence);
  }
  EXPECT_EQ(lagging->Next(0ns), nullptr);
  EXPECT_EQ(other->Next(0ns), nullptr);
  // The same connection goes on (no reconnect, no `disconnected`).
  shared->SendBytes(tf::EventFrame(11));
  EXPECT_EQ(Sequence(lagging->Next(kLong)), 11.0);
  EXPECT_EQ(Sequence(other->Next(kLong)), 11.0);
  EXPECT_TRUE(events->Connected());
  events->Close();
}

TEST(ExecutionEvents, TheDeadLinkClockWaitsWhileAMessageIsHeld) {
  FakeHost host;
  auto options = FastOptions();
  options.subscription_capacity = 1;
  options.dead_link = 100ms;
  const auto events = Follower(host, options);
  const auto subscription = events->Subscribe();
  events->Start();
  auto shared = host.Accept();
  shared->ReadSubscribe();
  shared->SendBytes(tf::SnapshotFrame(0));
  shared->SendBytes(tf::EventFrame(1));
  // Several dead-link periods with the second message held: no dead link.
  std::this_thread::sleep_for(500ms);
  EXPECT_EQ(Type(subscription->Next(kLong)), "snapshot");
  EXPECT_EQ(Sequence(subscription->Next(kLong)), 1.0);
  EXPECT_EQ(subscription->Next(0ns), nullptr);
  events->Close();
}

TEST(ExecutionEvents, QueuedPacketsAreDeliveredBeforeAHangUpIsActedOn) {
  FakeHost host;
  auto options = FastOptions();
  options.subscription_capacity = 2;
  const auto events = Follower(host, options);
  const auto subscription = events->Subscribe();
  events->Start();
  auto first = host.Accept();
  first->ReadSubscribe();
  first->SendBytes(tf::SnapshotFrame(0));
  for (const std::uint64_t sequence : {1U, 2U, 3U, 4U}) first->SendBytes(tf::EventFrame(sequence));
  first->Close();  // The socket holds packets and is hung up.
  EXPECT_EQ(Type(subscription->Next(kLong)), "snapshot");
  for (const double sequence : {1.0, 2.0, 3.0, 4.0})
    EXPECT_EQ(Sequence(subscription->Next(kLong)), sequence);
  const auto lost = subscription->Next(kLong);
  EXPECT_EQ(Code(lost), "execution_owner_unavailable");
  EXPECT_EQ(lost->find_object_member("reason")->as_string(), "closed_by_peer");
  auto second = host.Accept();
  EXPECT_EQ(second->ReadSubscribe(), 4U);
  events->Close();
}

TEST(ExecutionEvents, ALinkLossKeepsTheQueueOfAFullSubscription) {
  FakeHost host;
  auto options = FastOptions();
  options.subscription_capacity = 2;
  const auto events = Follower(host, options);
  const auto subscription = events->Subscribe();
  events->Start();
  auto first = host.Accept();
  first->ReadSubscribe();
  first->SendBytes(tf::SnapshotFrame(0));
  first->SendBytes(tf::EventFrame(1));
  first->Close();  // The queue is full when the loss comes.
  // The shared connection resumes after 1 (a second loss meanwhile adds no
  // second marker behind the full queue).
  auto second = host.Accept();
  EXPECT_EQ(second->ReadSubscribe(), 1U);
  second->Close();
  auto third = host.Accept();
  EXPECT_EQ(third->ReadSubscribe(), 1U);
  EXPECT_EQ(Type(subscription->Next(kLong)), "snapshot");
  EXPECT_EQ(Sequence(subscription->Next(kLong)), 1.0);
  EXPECT_EQ(Code(subscription->Next(kLong)), "execution_owner_unavailable");
  EXPECT_EQ(subscription->Next(0ns), nullptr);
  third->SendBytes(tf::SnapshotFrame(1));
  third->SendBytes(tf::EventFrame(2));
  EXPECT_EQ(Type(subscription->Next(kLong)), "snapshot");
  EXPECT_EQ(Sequence(subscription->Next(kLong)), 2.0);
  events->Close();
}

TEST(ExecutionEvents, StartSubscribesStrictlyAfterTheGivenCursor) {
  FakeHost host;
  const auto events = Follower(host);
  events->Start(7);
  const auto subscription = events->Subscribe();
  auto first = host.Accept();
  EXPECT_EQ(first->ReadSubscribe(), 7U);
  first->SendBytes(tf::SnapshotFrame(7));
  EXPECT_EQ(Type(subscription->Next(kLong)), "snapshot");
  // A subscription made from now on starts at the cursor too: its own feed
  // after a resync reads from there.
  const auto fresh = events->Subscribe();
  fresh->Resync();
  EXPECT_EQ(Type(fresh->Next(kLong)), "disconnected");
  auto own = host.Accept();
  EXPECT_EQ(own->ReadSubscribe(), 7U);
  events->Close();
}

TEST(ExecutionEvents, AResyncRereadsOneSubscriptionFromBeforeItsLastMessage) {
  FakeHost host;
  const auto events = Follower(host);
  const auto resyncing = events->Subscribe();
  const auto other = events->Subscribe();
  events->Start();
  auto shared = host.Accept();
  shared->ReadSubscribe();
  shared->SendBytes(tf::SnapshotFrame(0));
  shared->SendBytes(tf::EventFrame(1));
  shared->SendBytes(tf::EventFrame(2));
  EXPECT_EQ(Type(other->Next(kLong)), "snapshot");
  EXPECT_EQ(Sequence(other->Next(kLong)), 1.0);
  EXPECT_EQ(Sequence(other->Next(kLong)), 2.0);
  EXPECT_EQ(Type(resyncing->Next(kLong)), "snapshot");
  EXPECT_EQ(Sequence(resyncing->Next(kLong)), 1.0);
  // Row 1 could not be applied: a fresh snapshot after 0, then 1 again.
  resyncing->Resync();
  const auto lost = resyncing->Next(kLong);
  EXPECT_EQ(Type(lost), "disconnected");
  EXPECT_EQ(Code(lost), "execution_event_stream_invalid");
  auto own = host.Accept();
  EXPECT_EQ(own->ReadSubscribe(), 0U);
  own->SendBytes(tf::SnapshotFrame(0));
  own->SendBytes(tf::EventFrame(1));
  own->SendBytes(tf::EventFrame(2));
  EXPECT_EQ(Type(resyncing->Next(kLong)), "snapshot");
  EXPECT_EQ(Sequence(resyncing->Next(kLong)), 1.0);
  EXPECT_EQ(Sequence(resyncing->Next(kLong)), 2.0);
  // Again on its own connection: that one closes, a new one starts after 1.
  resyncing->Resync();
  EXPECT_EQ(Type(resyncing->Next(kLong)), "disconnected");
  auto again = host.Accept();
  EXPECT_EQ(again->ReadSubscribe(), 1U);
  own->ExpectClosed();
  again->SendBytes(tf::SnapshotFrame(1));
  again->SendBytes(tf::EventFrame(2));
  EXPECT_EQ(Type(resyncing->Next(kLong)), "snapshot");
  EXPECT_EQ(Sequence(resyncing->Next(kLong)), 2.0);
  // The other subscription saw none of it.
  shared->SendBytes(tf::EventFrame(3));
  EXPECT_EQ(Sequence(other->Next(kLong)), 3.0);
  EXPECT_EQ(other->Next(0ns), nullptr);
  events->Close();
}

TEST(ExecutionEvents, ConsecutiveResyncsBackOffUntilTheConsumerAppliesAMessage) {
  FakeHost host;
  auto options = FastOptions();
  options.backoff_initial = 100ms;
  options.backoff_maximum = 200ms;
  const auto events = Follower(host, options);
  const auto resyncing = events->Subscribe();
  events->Start();
  auto shared = host.Accept();
  shared->ReadSubscribe();
  shared->SendBytes(tf::SnapshotFrame(0));
  EXPECT_EQ(Type(resyncing->Next(kLong)), "snapshot");
  // Each resync's connection opens no earlier than its delay.
  const auto resync_after = [&](std::chrono::milliseconds delay,
                                std::uint32_t resyncs) {
    const auto started = std::chrono::steady_clock::now();
    resyncing->Resync();
    EXPECT_EQ(resyncing->CurrentFeed().resyncs, resyncs);
    EXPECT_EQ(Type(resyncing->Next(kLong)), "disconnected");
    auto own = host.Accept();
    EXPECT_GE(std::chrono::steady_clock::now() - started, delay);
    EXPECT_EQ(own->ReadSubscribe(), 0U);
    own->SendBytes(tf::SnapshotFrame(0));
    EXPECT_EQ(Type(resyncing->Next(kLong)), "snapshot");
    return own;
  };
  auto first = resync_after(100ms, 1);
  // The snapshot could not be applied either: the delay doubles to its bound.
  auto second = resync_after(200ms, 2);
  auto third = resync_after(200ms, 3);
  // Asking again after the snapshot: it was applied, the delay starts over.
  EXPECT_EQ(resyncing->Next(0ns), nullptr);
  auto fourth = resync_after(100ms, 1);
  events->Close();
}

TEST(ExecutionEvents, AResyncDelayLeavesTheOtherSubscriptionsServed) {
  FakeHost host;
  auto options = FastOptions();
  options.backoff_initial = 30s;
  options.backoff_maximum = 30s;
  const auto events = Follower(host, options);
  const auto resyncing = events->Subscribe();
  const auto other = events->Subscribe();
  events->Start();
  auto shared = host.Accept();
  shared->ReadSubscribe();
  shared->SendBytes(tf::SnapshotFrame(0));
  EXPECT_EQ(Type(resyncing->Next(kLong)), "snapshot");
  EXPECT_EQ(Type(other->Next(kLong)), "snapshot");
  resyncing->Resync();
  EXPECT_EQ(Type(resyncing->Next(kLong)), "disconnected");
  // The follower waits for the resync's connection in its poll, not asleep.
  shared->SendBytes(tf::EventFrame(1));
  shared->SendBytes(tf::EventFrame(2));
  EXPECT_EQ(Sequence(other->Next(std::chrono::nanoseconds(5s))), 1.0);
  EXPECT_EQ(Sequence(other->Next(std::chrono::nanoseconds(5s))), 2.0);
  EXPECT_EQ(resyncing->Next(0ns), nullptr);
  const auto closing = std::chrono::steady_clock::now();
  events->Close();
  EXPECT_LT(std::chrono::steady_clock::now() - closing, 5s);
}

TEST(ExecutionEvents, CloseEndsTheFollowerAtOnce) {
  {
    // Waiting on a quiet link (dead-link limit 3 s).
    FakeHost host;
    const auto events = Follower(host);
    const auto subscription = events->Subscribe();
    events->Start();
    auto connection = host.Accept();
    connection->ReadSubscribe();
    connection->SendBytes(tf::SnapshotFrame(0));
    EXPECT_EQ(Type(subscription->Next(kLong)), "snapshot");
    const auto started = std::chrono::steady_clock::now();
    events->Close();
    EXPECT_LT(std::chrono::steady_clock::now() - started, 1s);
  }
  {
    // Waiting out a reconnect delay (no listener).
    FakeHost host(false);
    auto options = FastOptions();
    options.backoff_initial = options.backoff_maximum = 60s;
    const auto events = Follower(host, options);
    const auto subscription = events->Subscribe();
    events->Start();
    EXPECT_EQ(Code(subscription->Next(kLong)), "execution_owner_unavailable");
    const auto started = std::chrono::steady_clock::now();
    events->Close();
    EXPECT_LT(std::chrono::steady_clock::now() - started, 1s);
  }
}

}  // namespace
}  // namespace manyforge::headless::gateway
