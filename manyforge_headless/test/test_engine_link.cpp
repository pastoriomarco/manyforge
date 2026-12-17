// A receiver's end of the engine link (engine_link_connection.hpp, OD-470
// (aw), (s), (v)) over real SEQPACKET sockets in a private temporary root:
// the engine's end is a raw connection (connected through the gateway's
// PinnedRunRoot, as the engine connects) that writes and reads typed frames
// with the generated encoders and the link layer's verifier. Waits are
// bounded poll waits on the link's own events, never sleeps.
//
// The engine's own end (closed-link report, refusals before sending, the
// receiver's request checks) is the event loop's EngineLinkPort
// (manyforge_program_engine/test/test_engine_link_port.cpp).
//
// OD-487 (model §8.1): a link is one ordered, lossless connection; frames
// carry no transport sequence number (the receiver's writer no longer numbers
// them) and the version is checked once, at the hello. Send order is the
// order the engine reads.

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
#include <utility>
#include <vector>

#include <flatbuffers/flatbuffers.h>

#include <manyforge_link_schema/l1_encode.generated.hpp>
#include <manyforge_link_schema/l1_values_encode.generated.hpp>
#include <manyforge_link_schema/l2_encode.generated.hpp>
#include <manyforge_link_schema/l2_link_encode.generated.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_private_stream/engine_link.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>
#include <manyforge_private_stream/packet_framing.hpp>

#include "engine_link_test_peer.hpp"
#include "manyforge_headless/gateway_core.hpp"

namespace {

namespace el = manyforge::engine_link;
namespace gw = manyforge::headless::gateway;
namespace ps = manyforge::private_stream;
namespace link = manyforge::link;
namespace catalog = manyforge::link::catalog;
using namespace std::chrono_literals;

using namespace engine_link_peer;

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

/// A non-blocking listening socket of mode 0600 at `root/leaf`.
class Listener {
 public:
  Listener(const std::filesystem::path &root, const std::string_view leaf)
      : fd_(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)) {
    const auto path = (root / std::string(leaf)).string();
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1U);
    EXPECT_EQ(::bind(fd_, reinterpret_cast<const sockaddr *>(&address), sizeof(address)), 0);
    EXPECT_EQ(::chmod(path.c_str(), 0600), 0);
    EXPECT_EQ(::listen(fd_, 4), 0);
  }
  ~Listener() { ::close(fd_); }
  Listener(const Listener &) = delete;
  Listener &operator=(const Listener &) = delete;
  [[nodiscard]] int get() const { return fd_; }

 private:
  int fd_;
};

/// A receiver served on its own thread, as the execution host serves it; its
/// handler hands each request to the test.
class ServedReceiver {
 public:
  ServedReceiver(const std::filesystem::path &root, const std::string_view leaf,
                 const el::ReceiverProfile profile)
      : listener_(root, leaf),
        receiver_(profile, std::string(kStart),
                  [this](el::ReceivedRequest request) { requests.Push(std::move(request)); }),
        thread_([this](const std::stop_token stop) { receiver_.Run(listener_.get(), stop); }) {}
  ~ServedReceiver() {
    thread_.request_stop();
    thread_.join();
  }
  el::EngineLinkReceiver &receiver() { return receiver_; }

  Inbox<el::ReceivedRequest> requests;

 private:
  Listener listener_;
  el::EngineLinkReceiver receiver_;
  std::jthread thread_;
};

// --- frames, encoded with the generated encoders ---------------------------

/// The engine's hello (or another one: role, start, schema version).
std::string L1Hello(const link::Role role = link::Role::program_runner,
                    const std::string_view start = kStart,
                    const std::uint32_t version = el::SchemaVersion(el::Link::kL1)) {
  const link::HelloIn hello{role, start, version, kOwnerRoutes};
  return Encoded<link::L1FrameIn>(catalog::kL1FrameRequestBytes, catalog::kL1FrameRequestOffsets,
                                  "MFL1", link::L1Message::hello, &hello);
}

/// One L1 request (a robot cancel) on `element`.
std::string L1Request(const std::uint64_t request_id, const std::string_view component = "lite6_robot",
                      const std::optional<std::uint64_t> run = 7U) {
  const link::ElementIn element{component, std::string_view("arm")};
  const link::CancelMembersIn cancel{3U, nullptr, {}};
  link::L1RequestFrameIn frame{};
  frame.request_id = request_id;
  frame.program_run_id = run;
  frame.element = &element;
  frame.body = link::UnionIn<link::L1Request>{link::L1Request::target_cancel, &cancel};
  return Encoded<link::L1FrameIn>(catalog::kL1FrameRequestBytes, catalog::kL1FrameRequestOffsets, "MFL1",
                                  link::L1Message::request, &frame);
}

/// The receiver's result of an L1 robot cancel.
std::string L1CancelResult(const std::uint64_t request_id) {
  const link::CancelResultIn result{link::CancelOutcome::cancelling};
  link::L1ResultFrameIn frame{};
  frame.request_id = request_id;
  frame.value = link::UnionIn<link::L1Result>{link::L1Result::target_cancel, &result};
  return Encoded<link::L1FrameIn>(catalog::kL1FrameAnswerBytes, catalog::kL1FrameAnswerOffsets,
                                  "MFL1", link::L1Message::result, &frame);
}

/// A result over several packets: a current_facts result whose `values`
/// (no capacity, l1_values.fbs CurrentFactsResult) carry one rule-state row
/// per id of `rule_ids` (each id at most the identity capacity).
std::string L1LargeResult(const std::uint64_t request_id, const std::vector<std::string> &rule_ids) {
  std::vector<link::RuleStateSubjectIn> subjects(rule_ids.size());
  std::vector<link::RuleStateCurrentIn> currents(rule_ids.size());
  std::vector<link::CurrentFactValueRowIn> rows(rule_ids.size());
  for (std::size_t index = 0U; index < rule_ids.size(); ++index) {
    subjects[index].rule_id = rule_ids[index];
    currents[index].subject = &subjects[index];
    rows[index].current = link::UnionIn<link::CurrentFactValue>{link::CurrentFactValue::rule_state, &currents[index]};
  }
  link::CurrentFactsResultIn result{};
  result.values = link::Seq<link::CurrentFactValueRowIn>{rows.data(), rows.size()};
  link::L1ResultFrameIn frame{};
  frame.request_id = request_id;
  frame.value = link::UnionIn<link::L1Result>{link::L1Result::run_current_facts, &result};
  return Encoded<link::L1FrameIn>(catalog::kL1FrameAnswerBytes, catalog::kL1FrameAnswerOffsets,
                                  "MFL1", link::L1Message::result, &frame);
}

/// `count` rule ids of 120 bytes each (at most the identity capacity, OD-491
/// (160)): the rows the large frames carry.
std::vector<std::string> RuleIds(const std::size_t count) {
  std::vector<std::string> rule_ids;
  for (std::size_t index = 0U; index < count; ++index) {
    auto id = "rule." + std::to_string(index);
    id.resize(120U, 'v');
    rule_ids.push_back(std::move(id));
  }
  return rule_ids;
}

/// A request over several packets: a current_facts request whose `subjects`
/// (no capacity, l1_values.fbs CurrentFactsMembers) name one rule-state
/// subject per id of `rule_ids`, encoded within `bound`. CHANGED-BY OD-491
/// (160): the element's `component_id` has the identity capacity (128
/// bytes), so it no longer carries a large request.
std::string L1LargeRequest(const std::uint64_t request_id, const std::vector<std::string> &rule_ids,
                           const std::size_t bound = catalog::kL1FrameRequestBytes) {
  std::vector<link::RuleStateSubjectIn> subjects(rule_ids.size());
  std::vector<link::CurrentFactSubjectRowIn> rows(rule_ids.size());
  for (std::size_t index = 0U; index < rule_ids.size(); ++index) {
    subjects[index].rule_id = rule_ids[index];
    rows[index].subject = link::UnionIn<link::CurrentFactSubject>{link::CurrentFactSubject::rule_state, &subjects[index]};
  }
  const link::CurrentFactsMembersIn members{link::Seq<link::CurrentFactSubjectRowIn>{rows.data(), rows.size()}};
  const link::ElementIn element{};
  link::L1RequestFrameIn frame{};
  frame.request_id = request_id;
  frame.program_run_id = 7U;
  frame.element = &element;
  frame.body = link::UnionIn<link::L1Request>{link::L1Request::run_current_facts, &members};
  return Encoded<link::L1FrameIn>(bound, catalog::kL1FrameRequestOffsets, "MFL1", link::L1Message::request,
                                  &frame);
}

std::string L2Hello() {
  const link::HelloIn hello{link::Role::program_runner, kStart, el::SchemaVersion(el::Link::kL2), kOwnerRoutes};
  return Encoded<link::L2FrameIn>(catalog::kL2FrameRequestBytes, catalog::kL2FrameRequestOffsets,
                                  "MFL2", link::L2Message::hello, &hello);
}

std::string L2Request(const std::uint64_t request_id) {
  const link::L2ElementIn element{};
  const link::ManagerCellLatchCommandIn latch{};
  link::L2RequestFrameIn frame{};
  frame.request_id = request_id;
  frame.element = &element;
  frame.body = link::UnionIn<link::L2Request>{link::L2Request::manager_cell_latch, &latch};
  return Encoded<link::L2FrameIn>(catalog::kL2FrameRequestBytes, catalog::kL2FrameRequestOffsets,
                                  "MFL2", link::L2Message::request, &frame);
}

// --- the raw engine end -----------------------------------------------------

/// A carried error's code and producer (what these tests check of it).
struct CarriedError {
  std::string code;
  std::string producer;
};
[[nodiscard]] CarriedError Carried(const link::LinkError &error) {
  return {error.code()->str(), error.producer()->str()};
}

/// The first error frame among the messages of `fd` (verified as `which`).
std::optional<CarriedError> ErrorFrameOn(const int fd, const el::Link which = el::Link::kL1) {
  for (;;) {
    const auto message = ReadRaw(fd);
    if (!message.has_value())
      return std::nullopt;
    if (!el::Verify(which, *message))
      continue;
    if (const auto *error = el::ErrorOf(which, *message))
      return Carried(*error);
  }
}

/// An engine end that sent its hello and read the receiver's.
int LinkedEngine(const int fd) {
  SendRaw(fd, L1Hello());
  const auto hello = ReadRaw(fd);
  EXPECT_TRUE(hello.has_value() && el::Verify(el::Link::kL1, *hello));
  if (hello.has_value()) {
    const auto *answer = el::HelloOf(el::Link::kL1, *hello);
    EXPECT_NE(answer, nullptr);
    if (answer != nullptr) {
      EXPECT_EQ(el::CheckHello(el::Link::kL1, *answer, link::Role::execution_host, kStart),
                el::HelloCheck::kAccepted);
    }
  }
  return fd;
}

const link::L1ResultFrame *ResultOf(const std::string &message) {
  EXPECT_TRUE(el::Verify(el::Link::kL1, message));
  return flatbuffers::GetRoot<link::L1Frame>(message.data())->message_as_result();
}

TEST_F(EngineLinkTest, AReceiverHandsEachRequestTypedAndSendsItsFramesInSendOrder) {
  ServedReceiver host(root_, el::kExecutionEngineSocketName, el::kExecutionHostReceiver);
  const int engine = LinkedEngine(Connect(el::kExecutionEngineSocketName));
  SendRaw(engine, L1Request(1U));
  SendRaw(engine, L1Request(2U, "ur5e_robot", std::nullopt));

  const auto first = host.requests.Pop();
  const auto second = host.requests.Pop();
  ASSERT_TRUE(first && second);
  EXPECT_EQ(first->link(), el::Link::kL1);
  EXPECT_EQ(first->request_id(), 1U);
  EXPECT_EQ(first->program_run_id(), std::optional<std::uint64_t>(7U));
  ASSERT_NE(first->l1(), nullptr);
  EXPECT_EQ(first->l1()->element()->component_id()->string_view(), "lite6_robot");
  EXPECT_EQ(first->l1()->body_type(), link::L1Request::target_cancel);
  EXPECT_EQ(first->l2(), nullptr);
  EXPECT_EQ(second->request_id(), 2U);
  EXPECT_EQ(second->program_run_id(), std::nullopt);

  // The writer sends the frames in the order they were handed in (CHANGED-BY
  // OD-487: the order is the transport's; no sequence number is written).
  ASSERT_TRUE(host.receiver().Send(L1CancelResult(1U)));
  const auto held = el::CodeError("rule_holds", link::ErrorReason::io_global_rule_condition_holds, "kernel");
  ASSERT_TRUE(host.receiver().SendRefusal(2U, held));
  const auto result = ReadRaw(engine);
  const auto refusal = ReadRaw(engine);
  ASSERT_TRUE(result && refusal);
  const auto *ok = ResultOf(*result);
  ASSERT_NE(ok, nullptr);
  EXPECT_EQ(ok->request_id(), 1U);
  EXPECT_EQ(ok->value_type(), link::L1Result::target_cancel);
  EXPECT_EQ(ok->error(), nullptr);
  const auto *refused = ResultOf(*refusal);
  ASSERT_NE(refused, nullptr);
  EXPECT_EQ(refused->request_id(), 2U);
  ASSERT_NE(refused->error(), nullptr);
  EXPECT_EQ(refused->error()->code()->string_view(), "rule_holds");
  EXPECT_EQ(refused->error()->producer()->string_view(), "kernel");
  EXPECT_EQ(refused->error()->details_type(), link::ErrorDetails::rule_hold);
  ::close(engine);
}

TEST_F(EngineLinkTest, AHelloOfAnotherApplicationStartIsRefusedTyped) {
  ServedReceiver host(root_, el::kExecutionEngineSocketName, el::kExecutionHostReceiver);
  {
    const int stale = Connect(el::kExecutionEngineSocketName);
    SendRaw(stale, L1Hello(link::Role::program_runner, "00000000000000b2"));
    const auto error = ErrorFrameOn(stale);
    ASSERT_TRUE(error);
    EXPECT_EQ(error->code, "stale_application_start_id");
    EXPECT_EQ(error->producer, "kernel");
    ::close(stale);
  }
  // A refused hello takes no link: the engine of this start still links.
  const int engine = LinkedEngine(Connect(el::kExecutionEngineSocketName));
  SendRaw(engine, L1Request(1U));
  const auto served = host.requests.Pop();
  ASSERT_TRUE(served);
  EXPECT_EQ(served->request_id(), 1U);
  ::close(engine);
}

TEST_F(EngineLinkTest, AHelloOfAnotherSchemaVersionIsRefusedWithItsCode) {
  // OD-470 (j), (v): the version is checked first, whatever else the hello says.
  ServedReceiver host(root_, el::kExecutionEngineSocketName, el::kExecutionHostReceiver);
  const int engine = Connect(el::kExecutionEngineSocketName);
  SendRaw(engine, L1Hello(link::Role::program_runner, "00000000000000b2",
                          el::SchemaVersion(el::Link::kL1) + 1U));
  const auto error = ErrorFrameOn(engine);
  ASSERT_TRUE(error);
  EXPECT_EQ(error->code, el::kSchemaVersionMismatchCode);
  EXPECT_EQ(error->producer, "kernel");
  EXPECT_EQ(host.requests.size(), 0U);
  ::close(engine);
}

TEST_F(EngineLinkTest, TheReceiverRefusesAFirstFrameThatIsNotTheEnginesHello) {
  ServedReceiver host(root_, el::kExecutionEngineSocketName, el::kExecutionHostReceiver);
  for (const auto &first :
       {L1Request(1U), L1Hello(link::Role::manager), std::string("{\"not\":\"a frame\"}")}) {
    const int engine = Connect(el::kExecutionEngineSocketName);
    SendRaw(engine, first);
    const auto error = ErrorFrameOn(engine);
    ASSERT_TRUE(error);
    EXPECT_EQ(error->code, "execution_command_invalid");
    EXPECT_EQ(error->producer, "kernel");
    ::close(engine);
  }
  EXPECT_EQ(host.requests.size(), 0U);
}

TEST_F(EngineLinkTest, AFrameThatDoesNotVerifyAfterTheHelloEndsTheLinkTyped) {
  // OD-470 (s): strict; the old envelope-violation case.
  ServedReceiver host(root_, el::kExecutionEngineSocketName, el::kExecutionHostReceiver);
  const int engine = LinkedEngine(Connect(el::kExecutionEngineSocketName));
  SendRaw(engine, std::string("{\"api_version\":\"manyforge.engine_link.v2\",\"type\":\"request\"}"));
  const auto error = ErrorFrameOn(engine);
  ASSERT_TRUE(error);
  EXPECT_EQ(error->code, "execution_command_invalid");
  EXPECT_EQ(host.requests.size(), 0U);
  ::close(engine);
}

TEST_F(EngineLinkTest, AnEngineFrameAboveItsBoundEndsTheLinkTyped) {
  ServedReceiver host(root_, el::kExecutionEngineSocketName, el::kExecutionHostReceiver);
  const int engine = LinkedEngine(Connect(el::kExecutionEngineSocketName));
  // CHANGED-BY OD-491 (160): the carrier is current_facts' `subjects`
  // (L1LargeRequest), 8192 rows of about 150 bytes: above the 1 MiB bound.
  const auto request = L1LargeRequest(1U, RuleIds(8192U), 2U * el::kMaximumEngineFrameBytes);
  ASSERT_GT(request.size(), el::kMaximumEngineFrameBytes);
  SendRaw(engine, request);
  const auto error = ErrorFrameOn(engine);
  ASSERT_TRUE(error);
  EXPECT_EQ(error->code, el::kExecutionHostReceiver.frame_oversized_code);
  EXPECT_EQ(error->producer, "kernel");
  EXPECT_EQ(host.requests.size(), 0U);
  ::close(engine);
}

TEST_F(EngineLinkTest, ARefusalAboveTheManagersBoundBecomesItsTooLargeCode) {
  ServedReceiver manager(root_, el::kManagerEngineSocketName, el::kManagerReceiver);
  const int engine = Connect(el::kManagerEngineSocketName);
  SendRaw(engine, L2Hello());
  ASSERT_TRUE(ReadRaw(engine));
  SendRaw(engine, L2Request(1U));
  ASSERT_TRUE(manager.requests.Pop());
  const std::string text(el::kMaximumManagerFrameBytes, 'x');
  link::ExternalTextIn large_text{text, false};
  auto large = el::CodeError("scene_refused", std::nullopt, "component_manager");
  large.external_text = &large_text;
  ASSERT_TRUE(manager.receiver().SendRefusal(1U, large));
  const auto message = ReadRaw(engine);
  ASSERT_TRUE(message && el::Verify(el::Link::kL2, *message));
  const auto *result = flatbuffers::GetRoot<link::L2Frame>(message->data())->message_as_result();
  ASSERT_NE(result, nullptr);
  EXPECT_EQ(result->request_id(), 1U);
  ASSERT_NE(result->error(), nullptr);
  const auto error = Carried(*result->error());
  EXPECT_EQ(error.code, "manager_command_response_oversized");
  EXPECT_EQ(error.producer, "component_manager");
  ::close(engine);
}

TEST_F(EngineLinkTest, FramesAboveOnePacketArriveWholeBothWays) {
  ServedReceiver host(root_, el::kExecutionEngineSocketName, el::kExecutionHostReceiver);
  const int engine = LinkedEngine(Connect(el::kExecutionEngineSocketName));
  // CHANGED-BY OD-491 (160): the carrier is current_facts' `subjects`
  // (L1LargeRequest), 4096 rows of about 150 bytes: several packets (a
  // packet is at most a quarter of the bound, packet_framing.hpp PacketSize).
  const auto request_ids = RuleIds(4096U);
  const auto request = L1LargeRequest(1U, request_ids);
  ASSERT_GT(request.size(), el::kMaximumEngineFrameBytes / 4U);
  SendRaw(engine, request);
  const auto served = host.requests.Pop();
  ASSERT_TRUE(served);
  const auto *members = served->l1()->body_as_run_current_facts();
  ASSERT_NE(members, nullptr);
  ASSERT_EQ(members->subjects()->size(), request_ids.size());
  for (std::size_t index = 0U; index < request_ids.size(); ++index) {
    const auto *subject =
        members->subjects()->Get(static_cast<flatbuffers::uoffset_t>(index))->subject_as_rule_state();
    ASSERT_NE(subject, nullptr);
    ASSERT_EQ(subject->rule_id()->string_view(), request_ids[index]);
  }
  // CHANGED-BY OD-491 (C19): a LinkError's `message` is bounded (1 KiB), so
  // a large answer is no longer a refusal with a 3 MiB message; it is a
  // result whose member without a capacity carries it. CHANGED-BY OD-502
  // (67): SubmitResult `triggers` (the former carrier) is deleted; the
  // carrier is now current_facts' `values`: 16384 rule-state rows of
  // 120-byte ids, about 2.9 MiB. The receiver's writer does not read the
  // value's arm.
  const auto rule_ids = RuleIds(16384U);
  const auto large = L1LargeResult(1U, rule_ids);
  ASSERT_GT(large.size(), 2U * 1024U * 1024U);
  ASSERT_TRUE(host.receiver().Send(large));
  const auto frame = ReadRaw(engine);
  ASSERT_TRUE(frame);
  const auto *result = ResultOf(*frame);
  ASSERT_NE(result, nullptr);
  const auto *facts = result->value_as_run_current_facts();
  ASSERT_NE(facts, nullptr);
  ASSERT_EQ(facts->values()->size(), rule_ids.size());
  for (std::size_t index = 0U; index < rule_ids.size(); ++index) {
    const auto *current = facts->values()->Get(static_cast<flatbuffers::uoffset_t>(index))->current_as_rule_state();
    ASSERT_NE(current, nullptr);
    ASSERT_EQ(current->subject()->rule_id()->string_view(), rule_ids[index]);
  }
  ::close(engine);
}

TEST_F(EngineLinkTest, AReceiverHoldsOneLinkPerLifetime) {
  ServedReceiver host(root_, el::kExecutionEngineSocketName, el::kExecutionHostReceiver);
  const int first = LinkedEngine(Connect(el::kExecutionEngineSocketName));
  SendRaw(first, L1Request(1U));
  ASSERT_TRUE(host.requests.Pop());  // held
  {
    // Another connection while the link is held is closed at once.
    // The receiver may close it before the hello is written: the send's
    // outcome is not what is checked here, the close is.
    const int second = Connect(el::kExecutionEngineSocketName);
    static_cast<void>(ps::SendMessage(second, -1, L1Hello(), el::kMaximumEngineFrameBytes,
                                      ps::FramingClock::now() + kBound));
    EXPECT_FALSE(ReadRaw(second).has_value());
    ::close(second);
  }
  ::close(first);
  // After the held link closed, no other is opened in this lifetime.
  const int third = Connect(el::kExecutionEngineSocketName);
  static_cast<void>(ps::SendMessage(third, -1, L1Hello(), el::kMaximumEngineFrameBytes,
                                    ps::FramingClock::now() + kBound));
  EXPECT_FALSE(ReadRaw(third).has_value());
  ::close(third);
  EXPECT_EQ(host.requests.size(), 0U);
}

TEST_F(EngineLinkTest, AReceiverServedByPollDropsItsFramesOnceTheLinkClosed) {
  // The Manager's link thread serves the link this way: Serve after its own
  // poll, never waiting.
  const Listener listener(root_, el::kManagerEngineSocketName);
  Inbox<el::ReceivedRequest> requests;
  el::EngineLinkReceiver receiver(
      el::kManagerReceiver, std::string(kStart),
      [&requests](el::ReceivedRequest request) { requests.Push(std::move(request)); });
  const auto serve_until = [&](const std::function<bool()> &done) {
    for (int turn = 0; turn < 64 && !done(); ++turn) {
      pollfd ready[2]{{listener.get(), POLLIN, 0}, {receiver.connection(), POLLIN, 0}};
      if (::poll(ready, 2, static_cast<int>(kBound.count())) <= 0)
        return false;
      receiver.Serve(listener.get(), ready[0].revents, ready[1].revents);
    }
    return done();
  };
  const auto refused = el::CodeError("c", std::nullopt, "component_manager");
  EXPECT_FALSE(receiver.SendRefusal(1U, refused));
  EXPECT_EQ(receiver.connection(), -1);
  int engine = Connect(el::kManagerEngineSocketName);
  SendRaw(engine, L2Hello());
  SendRaw(engine, L2Request(1U));
  ASSERT_TRUE(serve_until([&] { return requests.size() == 1U; }));
  ASSERT_TRUE(ReadRaw(engine));  // the Manager's hello
  ASSERT_TRUE(receiver.SendRefusal(1U, refused));
  ASSERT_TRUE(ReadRaw(engine));
  ::close(engine);
  ASSERT_TRUE(serve_until([&] { return receiver.connection() == -1; }));
  EXPECT_FALSE(receiver.SendRefusal(1U, refused));
}

}  // namespace
