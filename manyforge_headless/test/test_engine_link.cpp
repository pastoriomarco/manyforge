// The two ends of the engine link (engine_link_connection.hpp): real
// SEQPACKET sockets in a private temporary root, the engine's end connected
// through the gateway's PinnedRunRoot (whose connect alone is limited). Waits
// are bounded condition or poll waits on the link's own events, never sleeps;
// the link itself has no timer.

#include <gtest/gtest.h>

#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_private_stream/engine_link.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>
#include <manyforge_private_stream/packet_framing.hpp>

#include "manyforge_headless/gateway_core.hpp"

namespace {

namespace el = manyforge::engine_link;
namespace gw = manyforge::headless::gateway;
namespace ps = manyforge::private_stream;
using manyforge::content_identity::CanonicalValue;
using Object = CanonicalValue::Object;
using namespace std::chrono_literals;

constexpr auto kBound = 5000ms;
constexpr std::string_view kStart = "00000000000000a1";

/// What a handler hands over, taken by the test with a bounded wait.
template <typename T>
class Inbox {
 public:
  void Push(T value) {
    {
      const std::lock_guard lock(mutex_);
      items_.push_back(std::move(value));
    }
    ready_.notify_all();
  }
  std::optional<T> Pop() {
    std::unique_lock lock(mutex_);
    if (!ready_.wait_for(lock, kBound, [this] { return !items_.empty(); }))
      return std::nullopt;
    T value = std::move(items_.front());
    items_.pop_front();
    return value;
  }
  std::size_t size() {
    const std::lock_guard lock(mutex_);
    return items_.size();
  }

 private:
  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<T> items_;
};

class EngineLinkTest : public ::testing::Test {
 protected:
  void SetUp() override {
    std::string pattern =
        (std::filesystem::temp_directory_path() / "engine-link-XXXXXX").string();
    ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
    root_ = std::filesystem::canonical(pattern);
    ASSERT_EQ(::chmod(root_.c_str(), 0700), 0);
  }
  void TearDown() override { std::filesystem::remove_all(root_); }

  /// The engine's connect, as the engine makes it.
  [[nodiscard]] int Connect(const std::string_view leaf) const {
    return gw::PinnedRunRoot(root_).Connect(leaf, 2000ms);
  }

  std::filesystem::path root_;
};

/// A non-blocking listening socket of mode 0600 at `root/leaf`.
class Listener {
 public:
  Listener(const std::filesystem::path &root, const std::string_view leaf)
      : fd_(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)) {
    const auto path = (root / std::string(leaf)).string();
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1U);
    EXPECT_EQ(::bind(fd_, reinterpret_cast<const sockaddr *>(&address),
                     sizeof(address)),
              0);
    EXPECT_EQ(::chmod(path.c_str(), 0600), 0);
    EXPECT_EQ(::listen(fd_, 4), 0);
  }
  ~Listener() { ::close(fd_); }
  Listener(const Listener &) = delete;
  Listener &operator=(const Listener &) = delete;
  [[nodiscard]] int get() const { return fd_; }

  /// One accepted connection (blocking), or -1 after the bound.
  [[nodiscard]] int Accept() const {
    pollfd ready{fd_, POLLIN, 0};
    if (::poll(&ready, 1, static_cast<int>(kBound.count())) != 1)
      return -1;
    return ::accept4(fd_, nullptr, nullptr, SOCK_CLOEXEC);
  }

 private:
  int fd_;
};

/// A receiver served on its own thread, as the execution host serves it; its
/// handler hands each request to the test.
class ServedReceiver {
 public:
  ServedReceiver(const std::filesystem::path &root, const std::string_view leaf,
                 const el::ReceiverProfile profile,
                 const std::string_view start = kStart)
      : listener_(root, leaf),
        receiver_(profile, std::string(start),
                  [this](el::Request request) { requests.Push(std::move(request)); }),
        thread_([this](const std::stop_token stop) {
          receiver_.Run(listener_.get(), stop);
        }) {}
  ~ServedReceiver() {
    thread_.request_stop();
    thread_.join();
  }
  el::EngineLinkReceiver &receiver() { return receiver_; }

  Inbox<el::Request> requests;

 private:
  Listener listener_;
  el::EngineLinkReceiver receiver_;
  std::jthread thread_;
};

/// The engine's end with its frames and its close report.
class Engine {
 public:
  Engine(const int connected, const el::LinkProfile profile,
         const std::string_view start = kStart)
      : link_(connected, profile, std::string(start),
              el::EngineLink::Handlers{
                  [this](el::ReceiverFrame frame) { frames.Push(std::move(frame)); },
                  [this](el::LinkClosed closed) { closes.Push(std::move(closed)); }}) {}
  el::EngineLink &link() { return link_; }

  Inbox<el::ReceiverFrame> frames;
  Inbox<el::LinkClosed> closes;

 private:
  el::EngineLink link_;
};

el::Request Request(const std::string_view kind, const std::uint64_t run = 7U) {
  return el::Request{0U,
                     run,
                     el::NodeAddress{"node_1", 1U},
                     Object{{"kind", CanonicalValue(std::string(kind))}},
                     "probe",
                     Object{}};
}

std::uint64_t IdOf(const std::variant<std::uint64_t, el::LinkError> &sent) {
  EXPECT_EQ(sent.index(), 0U);
  return sent.index() == 0U ? std::get<std::uint64_t>(sent) : 0U;
}

std::string CodeOf(const std::variant<std::uint64_t, el::LinkError> &sent) {
  return sent.index() == 1U ? std::get<el::LinkError>(sent).code : "sent";
}

/// The next message of a raw connection, within the bound.
std::optional<std::string> ReadRaw(const int fd) {
  std::string message;
  bool over = false;
  const auto read = ps::ReadMessage(fd, -1, message, el::kMaximumHostFrameBytes, over,
                                    ps::FramingClock::now() + kBound);
  if (read != ps::PacketRead::kLast)
    return std::nullopt;
  return message;
}

void SendRaw(const int fd, const std::string &bytes) {
  EXPECT_EQ(ps::SendMessage(fd, -1, bytes, el::kMaximumHostFrameBytes,
                            ps::FramingClock::now() + kBound),
            ps::MessageSent::kSent);
}

/// The raw peer's view of an error frame among the messages of `fd`.
std::optional<el::LinkError> ErrorFrameOn(const int fd) {
  for (;;) {
    const auto message = ReadRaw(fd);
    if (!message.has_value())
      return std::nullopt;
    try {
      const auto frame = el::DecodeEngineFrame(*message, el::kMaximumHostFrameBytes);
      if (const auto *error = std::get_if<el::ErrorFrame>(&frame))
        return error->error;
    } catch (const el::EnvelopeViolation &) {
      const auto frame = el::DecodeReceiverFrame(*message, el::kMaximumHostFrameBytes);
      if (const auto *error = std::get_if<el::ErrorFrame>(&frame))
        return error->error;
    }
  }
}

TEST_F(EngineLinkTest, AnEngineHoldsBothLinksAndExchangesFramesInOrder) {
  ServedReceiver host(root_, el::kExecutionEngineSocketName, el::kExecutionHostReceiver);
  ServedReceiver manager(root_, el::kManagerEngineSocketName, el::kManagerReceiver);
  Engine to_host(Connect(el::kExecutionEngineSocketName), el::kExecutionHostLink);
  Engine to_manager(Connect(el::kManagerEngineSocketName), el::kManagerLink);

  // Request ids start at 1 on each link.
  EXPECT_EQ(IdOf(to_host.link().Send(Request("robot"))), 1U);
  EXPECT_EQ(IdOf(to_host.link().Send(Request("io"))), 2U);
  EXPECT_EQ(IdOf(to_manager.link().Send(Request("scene"))), 1U);

  const auto motion = host.requests.Pop();
  const auto write = host.requests.Pop();
  const auto scene = manager.requests.Pop();
  ASSERT_TRUE(motion && write && scene);
  EXPECT_EQ(motion->request_id, 1U);
  EXPECT_EQ(motion->element, (Object{{"kind", CanonicalValue("robot")}}));
  EXPECT_EQ(motion->program_run_id, 7U);
  EXPECT_EQ(write->request_id, 2U);
  EXPECT_EQ(scene->command, "probe");

  // R1: accepted < a fact < the result; the second request answered last.
  auto &receiver = host.receiver();
  ASSERT_TRUE(receiver.SendAccepted(1U, Object{{"operation_id", CanonicalValue(3.0)}}));
  ASSERT_TRUE(receiver.SendFact("operation_assessment",
                                Object{{"request_id", CanonicalValue(1.0)}},
                                Object{{"state", CanonicalValue("moving")}}));
  ASSERT_TRUE(receiver.SendResult(1U, Object{{"outcome", CanonicalValue("success")}}));
  ASSERT_TRUE(receiver.SendRefusal(
      2U, el::LinkError{"rule_holds", "held", {}, "kernel"}));
  ASSERT_TRUE(manager.receiver().SendResult(1U, Object{}));

  const auto accepted = to_host.frames.Pop();
  const auto fact = to_host.frames.Pop();
  const auto result = to_host.frames.Pop();
  const auto refusal = to_host.frames.Pop();
  ASSERT_TRUE(accepted && fact && result && refusal);
  EXPECT_EQ(std::get<el::Accepted>(*accepted).seq, 1U);
  EXPECT_EQ(std::get<el::Fact>(*fact).seq, 2U);
  EXPECT_EQ(std::get<el::Fact>(*fact).fact, "operation_assessment");
  const auto &first = std::get<el::Result>(*result);
  EXPECT_EQ(first.seq, 3U);
  EXPECT_EQ(first.request_id, 1U);
  EXPECT_TRUE(first.ok());
  const auto &second = std::get<el::Result>(*refusal);
  EXPECT_EQ(second.seq, 4U);
  EXPECT_FALSE(second.ok());
  EXPECT_EQ(std::get<el::LinkError>(second.outcome).code, "rule_holds");
  const auto scene_result = to_manager.frames.Pop();
  ASSERT_TRUE(scene_result);
  EXPECT_EQ(std::get<el::Result>(*scene_result).seq, 1U);

  // Both links stay open: nothing closed them.
  EXPECT_EQ(to_host.closes.size(), 0U);
  EXPECT_EQ(to_manager.closes.size(), 0U);
}

TEST_F(EngineLinkTest, AClosedReceiverIsAComponentFaultAndNothingIsResent) {
  for (const auto &[profile, receiver_profile, leaf] :
       {std::tuple{el::kExecutionHostLink, el::kExecutionHostReceiver,
                   el::kExecutionEngineSocketName},
        std::tuple{el::kManagerLink, el::kManagerReceiver,
                   el::kManagerEngineSocketName}}) {
    std::optional<ServedReceiver> receiver;
    receiver.emplace(root_, leaf, receiver_profile);
    Engine engine(Connect(leaf), profile);
    ASSERT_EQ(IdOf(engine.link().Send(Request("robot"))), 1U);
    ASSERT_EQ(IdOf(engine.link().Send(Request("robot", 8U))), 2U);
    ASSERT_TRUE(receiver->requests.Pop() && receiver->requests.Pop());
    ASSERT_TRUE(receiver->receiver().SendAccepted(2U, Object{}));
    ASSERT_TRUE(engine.frames.Pop());
    // The receiver process ends: its link closes.
    receiver.reset();
    std::filesystem::remove(root_ / std::string(leaf));

    const auto closed = engine.closes.Pop();
    ASSERT_TRUE(closed);
    EXPECT_EQ(closed->code, profile.connection_lost_code);
    EXPECT_EQ(closed->cause, el::CloseCause::kPeerClosed);
    EXPECT_EQ(el::CloseCauseName(closed->cause), "closed_by_peer");
    EXPECT_FALSE(closed->error.has_value());
    ASSERT_EQ(closed->outstanding.size(), 2U);
    EXPECT_EQ(closed->outstanding[0],
              (el::OutstandingRequest{1U, 7U, el::NodeAddress{"node_1", 1U}, false}));
    EXPECT_EQ(closed->outstanding[1].request_id, 2U);
    EXPECT_EQ(closed->outstanding[1].program_run_id, 8U);
    EXPECT_TRUE(closed->outstanding[1].accepted);
    // Never re-sent, no reconnect: every later request is refused typed.
    EXPECT_EQ(CodeOf(engine.link().Send(Request("robot"))), profile.connection_lost_code);
    EXPECT_EQ(engine.closes.size(), 0U);
  }
}

TEST_F(EngineLinkTest, ClosingHereReportsEveryOutstandingRequestOnce) {
  ServedReceiver host(root_, el::kExecutionEngineSocketName, el::kExecutionHostReceiver);
  Engine engine(Connect(el::kExecutionEngineSocketName), el::kExecutionHostLink);
  ASSERT_EQ(IdOf(engine.link().Send(Request("robot"))), 1U);
  ASSERT_TRUE(host.requests.Pop());
  engine.link().Close();
  engine.link().Close();
  const auto closed = engine.closes.Pop();
  ASSERT_TRUE(closed);
  EXPECT_EQ(closed->cause, el::CloseCause::kClosedHere);
  EXPECT_EQ(closed->code, "execution_owner_connection_lost");
  ASSERT_EQ(closed->outstanding.size(), 1U);
  EXPECT_EQ(closed->outstanding[0].request_id, 1U);
  EXPECT_EQ(engine.closes.size(), 0U);
  EXPECT_EQ(CodeOf(engine.link().Send(Request("robot"))),
            "execution_owner_connection_lost");
}

TEST_F(EngineLinkTest, AHelloOfAnotherApplicationStartIsRefusedTyped) {
  ServedReceiver host(root_, el::kExecutionEngineSocketName, el::kExecutionHostReceiver);
  {
    Engine stale(Connect(el::kExecutionEngineSocketName), el::kExecutionHostLink,
                 "00000000000000b2");
    const auto closed = stale.closes.Pop();
    ASSERT_TRUE(closed);
    EXPECT_EQ(closed->cause, el::CloseCause::kPeerError);
    ASSERT_TRUE(closed->error.has_value());
    EXPECT_EQ(closed->error->code, "stale_application_start_id");
    EXPECT_EQ(closed->error->producer, "kernel");
  }
  // A refused hello takes no link: the engine of this start still links.
  Engine engine(Connect(el::kExecutionEngineSocketName), el::kExecutionHostLink);
  ASSERT_EQ(IdOf(engine.link().Send(Request("robot"))), 1U);
  EXPECT_TRUE(host.requests.Pop());
}

TEST_F(EngineLinkTest, TheEngineRefusesAReceiverOfAnotherStartOrRole) {
  for (const auto &[hello, code] :
       {std::pair{el::Hello{el::Role::kExecutionHost, "00000000000000b2"},
                  "stale_application_start_id"},
        std::pair{el::Hello{el::Role::kManager, std::string(kStart)},
                  "execution_command_response_invalid"}}) {
    std::filesystem::remove(root_ / "execution-engine.sock");
    const Listener listener(root_, el::kExecutionEngineSocketName);
    Engine engine(Connect(el::kExecutionEngineSocketName), el::kExecutionHostLink);
    const int peer = listener.Accept();
    ASSERT_GE(peer, 0);
    ASSERT_TRUE(ReadRaw(peer));  // The engine's hello.
    SendRaw(peer, el::EncodeFrame(hello));
    const auto closed = engine.closes.Pop();
    ASSERT_TRUE(closed);
    EXPECT_EQ(closed->cause, el::CloseCause::kViolation);
    ASSERT_TRUE(closed->error.has_value());
    EXPECT_EQ(closed->error->code, code);
    const auto error = ErrorFrameOn(peer);
    ASSERT_TRUE(error);
    EXPECT_EQ(error->code, code);
    EXPECT_EQ(error->producer, "program_runner");
    ::close(peer);
  }
}

TEST_F(EngineLinkTest, TheReceiverRefusesAFirstFrameThatIsNotTheEnginesHello) {
  ServedReceiver host(root_, el::kExecutionEngineSocketName, el::kExecutionHostReceiver);
  auto request = Request("robot");
  request.request_id = 1U;
  for (const auto &first :
       {el::EncodeFrame(request),
        el::EncodeFrame(el::Hello{el::Role::kManager, std::string(kStart)}),
        std::string("{\"not\":\"a frame\"}")}) {
    const int engine = Connect(el::kExecutionEngineSocketName);
    SendRaw(engine, first);
    const auto error = ErrorFrameOn(engine);
    ASSERT_TRUE(error) << first;
    EXPECT_EQ(error->code, "execution_command_invalid");
    EXPECT_EQ(error->producer, "kernel");
    ::close(engine);
  }
  EXPECT_EQ(host.requests.size(), 0U);
}

TEST_F(EngineLinkTest, AReceiverSeqGapDuplicateOrUnknownRequestClosesTheLink) {
  const el::Hello hello{el::Role::kExecutionHost, std::string(kStart)};
  const std::vector<std::vector<std::string>> cases{
      // A gap: the first frame after the hello has seq 2.
      {el::EncodeFrame(el::Result{2U, 1U, Object{}})},
      // A duplicate seq.
      {el::EncodeFrame(el::Accepted{1U, 1U, Object{}}),
       el::EncodeFrame(el::Result{1U, 1U, Object{}})},
      // An unknown request id.
      {el::EncodeFrame(el::Result{1U, 9U, Object{}})},
      // A second result for one request.
      {el::EncodeFrame(el::Result{1U, 1U, Object{}}),
       el::EncodeFrame(el::Result{2U, 1U, Object{}})},
      // An envelope violation.
      {std::string("{\"api_version\":\"manyforge.engine_link.v1\",\"type\":\"result\"}")},
  };
  for (const auto &frames : cases) {
    std::filesystem::remove(root_ / "execution-engine.sock");
    const Listener listener(root_, el::kExecutionEngineSocketName);
    Engine engine(Connect(el::kExecutionEngineSocketName), el::kExecutionHostLink);
    ASSERT_EQ(IdOf(engine.link().Send(Request("robot"))), 1U);
    const int peer = listener.Accept();
    ASSERT_GE(peer, 0);
    ASSERT_TRUE(ReadRaw(peer));  // hello
    ASSERT_TRUE(ReadRaw(peer));  // request 1
    SendRaw(peer, el::EncodeFrame(hello));
    for (const auto &frame : frames)
      SendRaw(peer, frame);
    const auto closed = engine.closes.Pop();
    ASSERT_TRUE(closed) << frames.back();
    EXPECT_EQ(closed->code, "execution_owner_connection_lost");
    EXPECT_EQ(closed->cause, el::CloseCause::kViolation);
    ASSERT_TRUE(closed->error.has_value());
    EXPECT_EQ(closed->error->code, "execution_command_response_invalid");
    const auto error = ErrorFrameOn(peer);
    ASSERT_TRUE(error);
    EXPECT_EQ(error->code, "execution_command_response_invalid");
    ::close(peer);
  }
}

TEST_F(EngineLinkTest, ARequestIdThatDoesNotIncreaseClosesTheLink) {
  ServedReceiver host(root_, el::kExecutionEngineSocketName, el::kExecutionHostReceiver);
  const int engine = Connect(el::kExecutionEngineSocketName);
  SendRaw(engine, el::EncodeFrame(el::Hello{el::Role::kProgramRunner, std::string(kStart)}));
  const auto hello = ReadRaw(engine);
  ASSERT_TRUE(hello);
  EXPECT_EQ(std::get<el::Hello>(el::DecodeReceiverFrame(*hello, el::kMaximumHostFrameBytes)),
            (el::Hello{el::Role::kExecutionHost, std::string(kStart)}));
  auto request = Request("robot");
  request.request_id = 2U;
  SendRaw(engine, el::EncodeFrame(request));
  SendRaw(engine, el::EncodeFrame(request));
  const auto error = ErrorFrameOn(engine);
  ASSERT_TRUE(error);
  EXPECT_EQ(error->code, "execution_command_invalid");
  const auto served = host.requests.Pop();
  ASSERT_TRUE(served);
  EXPECT_EQ(served->request_id, 2U);
  EXPECT_EQ(host.requests.size(), 0U);
  // The link closed: answers are dropped, never sent.
  EXPECT_FALSE(ReadRaw(engine).has_value());
  EXPECT_FALSE(host.receiver().SendResult(2U, Object{}));
  ::close(engine);
}

TEST_F(EngineLinkTest, AnOversizedRequestIsRefusedBeforeItIsSent) {
  ServedReceiver host(root_, el::kExecutionEngineSocketName, el::kExecutionHostReceiver);
  Engine engine(Connect(el::kExecutionEngineSocketName), el::kExecutionHostLink);
  auto large = Request("robot");
  large.members = Object{
      {"blob", CanonicalValue(std::string(el::kMaximumEngineFrameBytes, 'x'))}};
  EXPECT_EQ(CodeOf(engine.link().Send(large)), "execution_command_oversized");
  auto invalid = Request("robot");
  invalid.element.clear();
  EXPECT_EQ(CodeOf(engine.link().Send(invalid)), "execution_command_invalid");
  // Neither took an id; the link stays.
  EXPECT_EQ(IdOf(engine.link().Send(Request("robot"))), 1U);
  const auto served = host.requests.Pop();
  ASSERT_TRUE(served);
  EXPECT_EQ(served->request_id, 1U);
  EXPECT_EQ(engine.closes.size(), 0U);
}

TEST_F(EngineLinkTest, AResultAboveTheManagersBoundBecomesItsTypedRefusal) {
  ServedReceiver manager(root_, el::kManagerEngineSocketName, el::kManagerReceiver);
  Engine engine(Connect(el::kManagerEngineSocketName), el::kManagerLink);
  ASSERT_EQ(IdOf(engine.link().Send(Request("scene"))), 1U);
  ASSERT_TRUE(manager.requests.Pop());
  ASSERT_TRUE(manager.receiver().SendResult(
      1U, Object{{"snapshot", CanonicalValue(std::string(el::kMaximumManagerFrameBytes, 'x'))}}));
  const auto frame = engine.frames.Pop();
  ASSERT_TRUE(frame);
  const auto &result = std::get<el::Result>(*frame);
  EXPECT_EQ(result.seq, 1U);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(std::get<el::LinkError>(result.outcome).code,
            "manager_command_response_oversized");
  EXPECT_EQ(std::get<el::LinkError>(result.outcome).producer, "component_manager");
  EXPECT_EQ(engine.closes.size(), 0U);
}

TEST_F(EngineLinkTest, FramesAboveOnePacketArriveWholeBothWays) {
  ServedReceiver host(root_, el::kExecutionEngineSocketName, el::kExecutionHostReceiver);
  Engine engine(Connect(el::kExecutionEngineSocketName), el::kExecutionHostLink);
  auto request = Request("robot");
  const std::string members(900U * 1024U, 'm');
  request.members = Object{{"blob", CanonicalValue(members)}};
  ASSERT_EQ(IdOf(engine.link().Send(request)), 1U);
  const auto served = host.requests.Pop();
  ASSERT_TRUE(served);
  EXPECT_EQ(served->members, request.members);
  const std::string value(3U * 1024U * 1024U, 'v');
  ASSERT_TRUE(host.receiver().SendResult(1U, Object{{"blob", CanonicalValue(value)}}));
  const auto frame = engine.frames.Pop();
  ASSERT_TRUE(frame);
  EXPECT_EQ(std::get<Object>(std::get<el::Result>(*frame).outcome),
            (Object{{"blob", CanonicalValue(value)}}));
}

TEST_F(EngineLinkTest, ASilentLiveReceiverEndsNoRequest) {
  // D10: no per-request limit, no heartbeat, no dead-link timer. A silent
  // live peer is a stalled component for component supervision.
  ServedReceiver host(root_, el::kExecutionEngineSocketName, el::kExecutionHostReceiver);
  Engine engine(Connect(el::kExecutionEngineSocketName), el::kExecutionHostLink);
  ASSERT_EQ(IdOf(engine.link().Send(Request("robot"))), 1U);
  ASSERT_TRUE(host.requests.Pop());
  // The receiver holds the request without answering; the engine's link
  // ends nothing and keeps sending.
  EXPECT_EQ(engine.frames.size(), 0U);
  EXPECT_EQ(engine.closes.size(), 0U);
  ASSERT_EQ(IdOf(engine.link().Send(Request("robot"))), 2U);
  ASSERT_TRUE(host.requests.Pop());
  ASSERT_TRUE(host.receiver().SendResult(1U, Object{}));
  ASSERT_TRUE(engine.frames.Pop());
  EXPECT_EQ(engine.closes.size(), 0U);
}

TEST_F(EngineLinkTest, AReceiverHoldsOneLinkPerLifetime) {
  ServedReceiver host(root_, el::kExecutionEngineSocketName, el::kExecutionHostReceiver);
  std::optional<Engine> first;
  first.emplace(Connect(el::kExecutionEngineSocketName), el::kExecutionHostLink);
  ASSERT_EQ(IdOf(first->link().Send(Request("robot"))), 1U);
  ASSERT_TRUE(host.requests.Pop());  // held
  {
    // Another connection while the link is held is closed at once.
    Engine second(Connect(el::kExecutionEngineSocketName), el::kExecutionHostLink);
    const auto closed = second.closes.Pop();
    ASSERT_TRUE(closed);
    EXPECT_EQ(closed->cause, el::CloseCause::kPeerClosed);
  }
  first.reset();
  // After the held link closed, no other is opened in this lifetime.
  Engine third(Connect(el::kExecutionEngineSocketName), el::kExecutionHostLink);
  const auto closed = third.closes.Pop();
  ASSERT_TRUE(closed);
  EXPECT_EQ(closed->cause, el::CloseCause::kPeerClosed);
  EXPECT_EQ(host.requests.size(), 0U);
}

TEST_F(EngineLinkTest, AReceiverServedByPollDropsItsFramesOnceTheLinkClosed) {
  // The Manager's command lane serves the link this way: Serve after its own
  // poll, never waiting.
  const Listener listener(root_, el::kManagerEngineSocketName);
  Inbox<el::Request> requests;
  el::EngineLinkReceiver receiver(
      el::kManagerReceiver, std::string(kStart),
      [&requests](el::Request request) { requests.Push(std::move(request)); });
  const auto serve_until = [&](const std::function<bool()> &done) {
    for (int turn = 0; turn < 64 && !done(); ++turn) {
      pollfd ready[2]{{listener.get(), POLLIN, 0}, {receiver.connection(), POLLIN, 0}};
      if (::poll(ready, 2, static_cast<int>(kBound.count())) <= 0)
        return false;
      receiver.Serve(listener.get(), ready[0].revents, ready[1].revents);
    }
    return done();
  };
  EXPECT_FALSE(receiver.SendFact("scene_revision", {}, {}));  // no link yet
  EXPECT_EQ(receiver.connection(), -1);
  std::optional<Engine> engine;
  engine.emplace(Connect(el::kManagerEngineSocketName), el::kManagerLink);
  ASSERT_TRUE(serve_until([&] {
    return receiver.SendFact("scene_revision", {},
                             Object{{"scene_revision_id", CanonicalValue(4.0)}});
  }));
  const auto fact = engine->frames.Pop();
  ASSERT_TRUE(fact);
  EXPECT_EQ(std::get<el::Fact>(*fact).seq, 1U);
  ASSERT_EQ(IdOf(engine->link().Send(Request("scene"))), 1U);
  ASSERT_TRUE(serve_until([&] { return requests.size() == 1U; }));
  engine.reset();
  ASSERT_TRUE(serve_until([&] { return receiver.connection() == -1; }));
  EXPECT_FALSE(receiver.SendResult(1U, Object{}));
  EXPECT_FALSE(receiver.SendFact("scene_revision", {}, {}));
}

}  // namespace
