// The Manager's run relay to the Program engine (S1.10, OD-416: M1, M2;
// OD-470 (w), (aw) N8, (bd) 95/96), over real sockets: a fake engine serves
// program-command.sock and program-status.sock with the P1/P2 frames
// (p1.fbs, p1_reply.fbs, p2.fbs), Headless's side is the ProgramRunnerLink
// aimed at the Manager's sockets. The I-142 busy row is the 0.4.1
// characterization, ported to the frames; the relay is one event loop
// (OD-497 (21), amending OD-470 (z) W11's fixed workers).

#include "manager_run_relay_internal.hpp"

#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/packet_framing.hpp>

#include <gtest/gtest.h>

#include <poll.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace manyforge::headless::detail {
namespace {

using namespace std::chrono_literals;
using flatbuffers::FlatBufferBuilder;
using flatbuffers::Offset;
namespace catalog = link::catalog;

constexpr std::string_view kEngineStart = "00112233445566aa";
constexpr std::string_view kManagerStart = "aa66554433221100";

class TemporaryRoot final {
 public:
  TemporaryRoot() {
    std::string pattern =
        (std::filesystem::temp_directory_path() / "mf-run-relay-XXXXXX").string();
    const char *made = ::mkdtemp(pattern.data());
    if (made == nullptr) throw std::runtime_error("mkdtemp failed");
    path_ = made;
    ::chmod(path_.c_str(), 0700);
  }
  ~TemporaryRoot() {
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
  }
  [[nodiscard]] const std::filesystem::path &path() const noexcept { return path_; }

 private:
  std::filesystem::path path_;
};

[[nodiscard]] std::string Bytes(const FlatBufferBuilder &fbb) {
  return std::string(reinterpret_cast<const char *>(fbb.GetBufferPointer()), fbb.GetSize());
}

[[nodiscard]] Offset<link::Hello> Hello(FlatBufferBuilder &fbb, const link::Role role,
                                        const std::string_view start, const std::uint32_t version) {
  const auto text = fbb.CreateString(start);
  link::HelloBuilder hello(fbb);
  hello.add_role(role);
  hello.add_application_start_id(text);
  hello.add_schema_version(version);
  return hello.Finish();
}

// --- Headless's frames ---------------------------------------------------------

[[nodiscard]] std::string HeadlessHello() {
  FlatBufferBuilder fbb;
  const auto hello = Hello(fbb, link::Role::headless, kManagerStart, catalog::kP1RequestSchemaVersion);
  fbb.Finish(link::CreateP1Request(fbb, link::P1RequestMessage::hello, hello.Union()),
             link::P1RequestIdentifier());
  return Bytes(fbb);
}

[[nodiscard]] std::string HeadlessStatusHello() {
  FlatBufferBuilder fbb;
  const auto hello = Hello(fbb, link::Role::headless, kManagerStart, catalog::kP2FrameSchemaVersion);
  fbb.Finish(link::CreateP2Frame(fbb, link::P2Message::hello, hello.Union()), link::P2FrameIdentifier());
  return Bytes(fbb);
}

/// An M1 request (no request_id).
[[nodiscard]] std::string Request(const link::P1Command command, const std::uint64_t run = 1U) {
  FlatBufferBuilder fbb;
  Offset<void> body;
  if (command == link::P1Command::read_run || command == link::P1Command::read_runtime_controls)
    body = link::CreateP1RunRead(fbb, run).Union();
  else if (command == link::P1Command::runs)
    body = link::CreateP1RunsRead(fbb).Union();
  else
    body = link::CreateP1NoMembers(fbb).Union();
  link::P1RequestFrameBuilder frame(fbb);
  frame.add_request_type(command);
  frame.add_request(body);
  const auto built = frame.Finish();
  fbb.Finish(link::CreateP1Request(fbb, link::P1RequestMessage::request, built.Union()),
             link::P1RequestIdentifier());
  return Bytes(fbb);
}

[[nodiscard]] const link::P1ReplyFrame &ReplyOf(const std::string &bytes) {
  const link::P1Reply *root = VerifiedP1Reply(bytes);
  EXPECT_NE(root, nullptr);
  EXPECT_NE(root->message_as_reply(), nullptr);
  return *root->message_as_reply();
}

/// The error's reason: the operation a `program_runner_unavailable` names.
[[nodiscard]] std::optional<link::ErrorReason>
ReasonOf(const link::LinkError &error) {
  return error.reason();
}

// --- The fake engine ---------------------------------------------------------------

[[nodiscard]] link::P2ProgramCycleT Cycle(const std::uint64_t generation) {
  link::P2ProgramCycleT cycle;
  cycle.cycle = std::make_unique<link::P2CycleScalarsT>();
  cycle.cycle->cycle_generation = generation;
  cycle.cycle->state = link::ProgramCycleState::idle_after_reset;
  cycle.cycle->runner_commands = std::make_unique<link::P2RunnerCommandsT>();
  cycle.cycle->reset_robot_position = std::make_unique<link::P2ResetPositionAvailabilityT>();
  auto resume = std::make_unique<link::P2AllowedCommandT>();
  resume->command_kind = link::P2AllowedCommandKind::program_resume_halt;
  resume->semantic_target = std::make_unique<link::P2CommandTargetT>();
  resume->allowed = true;
  cycle.cycle->allowed_commands.push_back(std::move(resume));
  return cycle;
}

/// Serves P1 and P2 as the engine does: one connection each, the Hellos,
/// the snapshot, deltas and replies sent by the test.
class FakeEngine final {
 public:
  explicit FakeEngine(const std::filesystem::path &root)
      : command_(root, gateway::kProgramCommandSocketName),
        status_(root, gateway::kProgramStatusSocketName) {}
  ~FakeEngine() {
    if (command_fd_ >= 0) ::close(command_fd_);
    if (status_fd_ >= 0) ::close(status_fd_);
  }
  FakeEngine(const FakeEngine &) = delete;
  FakeEngine &operator=(const FakeEngine &) = delete;

  /// Accepts the Manager's connections, takes its Hellos, sends the
  /// engine's and the snapshot (sequence 1).
  void Open(const std::uint64_t generation) {
    status_fd_ = AcceptOne(status_.fd());
    command_fd_ = AcceptOne(command_.fd());
    const auto p2_hello = Next(status_fd_);
    const auto *greeting = VerifiedP2Frame(p2_hello);
    ASSERT_NE(greeting, nullptr);
    ASSERT_NE(greeting->message_as_hello(), nullptr);
    EXPECT_EQ(greeting->message_as_hello()->role(), link::Role::manager);
    const auto p1_hello = Next(command_fd_);
    const auto *request = VerifiedP1Request(p1_hello);
    ASSERT_NE(request, nullptr);
    ASSERT_NE(request->message_as_hello(), nullptr);
    EXPECT_EQ(request->message_as_hello()->role(), link::Role::manager);
    {
      FlatBufferBuilder fbb;
      const auto hello = Hello(fbb, link::Role::program_runner, kEngineStart, catalog::kP2FrameSchemaVersion);
      fbb.Finish(link::CreateP2Frame(fbb, link::P2Message::hello, hello.Union()), link::P2FrameIdentifier());
      Send(status_fd_, Bytes(fbb));
    }
    {
      const link::P2ProgramCycleT cycle = Cycle(generation);
      FlatBufferBuilder fbb;
      const auto packed = link::P2ProgramCycle::Pack(fbb, &cycle);
      link::P2SnapshotBuilder snapshot(fbb);
      snapshot.add_sequence(1U);
      snapshot.add_schema_version(link::P2ControlStateSchema::v7);
      snapshot.add_program_cycle(packed);
      const auto built = snapshot.Finish();
      fbb.Finish(link::CreateP2Frame(fbb, link::P2Message::snapshot, built.Union()), link::P2FrameIdentifier());
      Send(status_fd_, Bytes(fbb));
    }
    FlatBufferBuilder fbb;
    const auto hello = Hello(fbb, link::Role::program_runner, kEngineStart, catalog::kP1ReplySchemaVersion);
    fbb.Finish(link::CreateP1Reply(fbb, link::P1ReplyMessage::hello, hello.Union()), link::P1ReplyIdentifier());
    Send(command_fd_, Bytes(fbb));
  }

  /// A cycle-only delta; returns its bytes.
  std::string SendDelta(const std::uint64_t sequence, const std::uint64_t generation,
                        const link::ProgramCycleState state = link::ProgramCycleState::idle_after_reset) {
    const link::P2ProgramCycleT cycle = Cycle(generation);
    cycle.cycle->state = state;
    FlatBufferBuilder fbb;
    const auto scalars = link::P2CycleScalars::Pack(fbb, cycle.cycle.get());
    link::P2DeltaBuilder delta(fbb);
    delta.add_sequence(sequence);
    delta.add_event_class(link::P2EventClass::critical);
    delta.add_cycle(scalars);
    const auto built = delta.Finish();
    fbb.Finish(link::CreateP2Frame(fbb, link::P2Message::delta, built.Union()), link::P2FrameIdentifier());
    Send(status_fd_, Bytes(fbb));
    return Bytes(fbb);
  }

  /// The next P1 request's bytes (bounded wait).
  std::string NextRequest() { return Next(command_fd_); }
  [[nodiscard]] bool RequestPending(const std::chrono::milliseconds bound) const {
    pollfd ready{command_fd_, POLLIN, 0};
    return ::poll(&ready, 1, static_cast<int>(bound.count())) > 0;
  }

  /// Refuses the request `id` names (ok false, its code, and the peer's own
  /// `external_text` when that is what makes the answer large).
  void Refuse(const link::P1RequestId &id, const std::string_view code,
              const std::uint64_t status_sequence,
              std::string external_text = {}) {
    FlatBufferBuilder fbb;
    auto refusal = ErrorOf(code, std::nullopt, "program_runner");
    if (!external_text.empty()) {
      refusal.external_text = std::make_unique<link::ExternalTextT>();
      refusal.external_text->text = std::move(external_text);
    }
    const auto error = link::CreateLinkError(fbb, &refusal);
    const auto request_id = link::CreateP1RequestId(fbb, id.slot(), id.generation());
    link::P1ReplyFrameBuilder frame(fbb);
    frame.add_request_id(request_id);
    frame.add_status_sequence(status_sequence);
    frame.add_ok(false);
    frame.add_error(error);
    const auto built = frame.Finish();
    fbb.Finish(link::CreateP1Reply(fbb, link::P1ReplyMessage::reply, built.Union()), link::P1ReplyIdentifier());
    Send(command_fd_, Bytes(fbb));
  }

  void CloseCommand() {
    ::close(command_fd_);
    command_fd_ = -1;
  }

 private:
  static int AcceptOne(const int listener) {
    pollfd ready{listener, POLLIN, 0};
    EXPECT_GT(::poll(&ready, 1, 10000), 0) << "the Manager did not connect";
    return ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
  }
  static std::string Next(const int fd) {
    std::string message;
    bool over = false;
    EXPECT_EQ(private_stream::ReadMessage(fd, -1, message, catalog::kP2FrameAnswerBytes, over,
                                          private_stream::FramingClock::now() + 10s),
              private_stream::PacketRead::kLast);
    return message;
  }
  static void Send(const int fd, const std::string &bytes) {
    EXPECT_EQ(private_stream::SendMessage(fd, -1, bytes, catalog::kP2FrameAnswerBytes,
                                          private_stream::FramingClock::now() + 10s),
              private_stream::MessageSent::kSent);
  }

  gateway::ProgramSocket command_;
  gateway::ProgramSocket status_;
  int command_fd_{-1};
  int status_fd_{-1};
};

gateway::ProgramRunnerLink HeadlessLink(const std::filesystem::path &root) {
  return gateway::ProgramRunnerLink(root, 2000ms);
}

// N8 / decision 95: a relayed request carries its slot and the slot's new
// generation; the engine's reply comes back without request_id, its bytes
// otherwise the engine's.
TEST(ManagerRunRelay, RelaysARequestWithItsSlotAndItsReplyWithout) {
  const TemporaryRoot root;
  FakeEngine engine(root.path());
  ManagerRunRelay relay(root.path(), 2000ms, std::string(kManagerStart));
  relay.Start();
  const auto link = HeadlessLink(root.path());
  gateway::ProgramRunnerLink::Exchange answer;
  std::thread caller([&] {
    answer = link.Call(HeadlessHello(), Request(link::P1Command::reconcile_persistent_values));
  });
  engine.Open(7U);
  const std::string relayed = engine.NextRequest();
  const auto *root_frame = VerifiedP1Request(relayed);
  ASSERT_NE(root_frame, nullptr);
  const auto *request = root_frame->message_as_request();
  ASSERT_NE(request, nullptr);
  ASSERT_NE(request->request_id(), nullptr);
  EXPECT_LT(request->request_id()->slot(), kMaximumRelayedRequests);
  EXPECT_EQ(request->request_id()->generation(), 1U);
  EXPECT_EQ(request->request_type(), link::P1Command::reconcile_persistent_values);
  engine.Refuse(*request->request_id(), "persistent_key_register_unavailable", 1U);
  caller.join();
  const auto *hello = VerifiedP1Reply(answer.hello);
  ASSERT_NE(hello, nullptr);
  ASSERT_NE(hello->message_as_hello(), nullptr);
  EXPECT_EQ(hello->message_as_hello()->role(), link::Role::manager);
  const auto &reply = ReplyOf(answer.reply);
  EXPECT_EQ(reply.request_id(), nullptr);
  EXPECT_FALSE(reply.ok());
  EXPECT_EQ(reply.status_sequence(), 1U);
  EXPECT_EQ(reply.error()->code()->str(), "persistent_key_register_unavailable");
  relay.Close();
}

// OD-470 (w): the four status reads are answered from the P2 state; nothing
// reaches P1.
TEST(ManagerRunRelay, TheStatusReadsAreAnsweredFromTheStatus) {
  const TemporaryRoot root;
  FakeEngine engine(root.path());
  ManagerRunRelay relay(root.path(), 2000ms, std::string(kManagerStart));
  relay.Start();
  const auto link = HeadlessLink(root.path());
  gateway::ProgramRunnerLink::Exchange cycle;
  std::thread caller([&] { cycle = link.Call(HeadlessHello(), Request(link::P1Command::cycle_status)); });
  engine.Open(7U);
  caller.join();
  const auto &status = ReplyOf(cycle.reply);
  ASSERT_TRUE(status.ok());
  EXPECT_EQ(status.status_sequence(), 1U);
  ASSERT_NE(status.value_as_program_cycle(), nullptr);
  EXPECT_EQ(status.value_as_program_cycle()->cycle()->cycle_generation(), 7U);

  const auto unknown = link.Call(HeadlessHello(), Request(link::P1Command::read_run, 3U));
  const auto &refused = ReplyOf(unknown.reply);
  EXPECT_FALSE(refused.ok());
  EXPECT_EQ(refused.error()->code()->str(), "program_run_not_found");
  ASSERT_TRUE(refused.error()->reason().has_value());
  EXPECT_EQ(*refused.error()->reason(), link::ErrorReason::run_unknown);
  ASSERT_NE(refused.error()->details_as_program_run(), nullptr);
  EXPECT_EQ(refused.error()->details_as_program_run()->program_run_id(), 3U);
  EXPECT_EQ(refused.error()->producer()->str(), "program_runner");

  const auto malformed = link.Call(HeadlessHello(), Request(link::P1Command::read_run, 0U));
  EXPECT_EQ(ReplyOf(malformed.reply).error()->code()->str(), "program_engine_request_invalid");

  const auto runs = link.Call(HeadlessHello(), Request(link::P1Command::runs));
  const auto &index = ReplyOf(runs.reply);
  ASSERT_NE(index.value_as_run_index(), nullptr);
  EXPECT_EQ(index.value_as_run_index()->application_start_id()->str(), kEngineStart);
  EXPECT_EQ(index.value_as_run_index()->runs()->size(), 0U);
  EXPECT_FALSE(index.value_as_run_index()->truncated());

  EXPECT_FALSE(engine.RequestPending(50ms));
  // The run-readiness and Kernel facts of the same state.
  const auto facts = relay.status().RunCycle();
  ASSERT_TRUE(std::holds_alternative<RunCycleFacts>(facts));
  EXPECT_EQ(std::get<RunCycleFacts>(facts).state, "idle_after_reset");
  EXPECT_TRUE(std::get<RunCycleFacts>(facts).resume_halt_allowed);
  const auto kernel = relay.status().KernelCycleStatus();
  ASSERT_TRUE(kernel.has_value());
  EXPECT_EQ(kernel->cycle_generation, 7U);
  EXPECT_EQ(kernel->state, core::ProgramCycleStateDTO::kIdleAfterReset);
  EXPECT_FALSE(kernel->program_run_id.has_value());
  relay.Close();
}

// OD-515 (A3), p2.fbs P2CycleScalars: the P1 `cycle_status` answer leaves out
// the Manager's own members; the held state (its M2 snapshot) keeps them.
TEST(ManagerRunRelay, TheCycleStatusReadLeavesOutTheManagersOwnMembers) {
  link::P2ProgramCycleT cycle = Cycle(7U);
  cycle.cycle->claimed_program_run_id = 5U;
  cycle.cycle->accepted_reset = std::make_unique<link::AcceptedProgramResetT>();
  cycle.cycle->accepted_reset->request_key = "bc804447d8bab347227e7dc8013e393a";
  cycle.cycle->accepted_reset->request_payload_digest = "sha256:" + std::string(64U, 'a');
  FlatBufferBuilder fbb;
  const auto packed = link::P2ProgramCycle::Pack(fbb, &cycle);
  link::P2SnapshotBuilder snapshot(fbb);
  snapshot.add_sequence(1U);
  snapshot.add_schema_version(link::P2ControlStateSchema::v7);
  snapshot.add_program_cycle(packed);
  const auto built = snapshot.Finish();
  fbb.Finish(link::CreateP2Frame(fbb, link::P2Message::snapshot, built.Union()), link::P2FrameIdentifier());
  const std::string p2 = Bytes(fbb);
  ProgramStatus status;
  status.Opened(std::string(kEngineStart));
  const link::P2Frame *frame = VerifiedP2Frame(p2);
  ASSERT_NE(frame, nullptr);
  ASSERT_TRUE(status.Apply(*frame));

  const std::string read = Request(link::P1Command::cycle_status);
  const std::string answer = status.Answer(*VerifiedP1Request(read)->message_as_request());
  const auto *answered = ReplyOf(answer).value_as_program_cycle();
  ASSERT_NE(answered, nullptr);
  EXPECT_EQ(answered->cycle()->cycle_generation(), 7U);
  EXPECT_EQ(answered->cycle()->accepted_reset(), nullptr);
  EXPECT_FALSE(answered->cycle()->claimed_program_run_id().has_value());

  const std::string held = status.Snapshot();
  const auto *kept = VerifiedP2Frame(held)->message_as_snapshot()->program_cycle()->cycle();
  EXPECT_EQ(kept->claimed_program_run_id(), std::optional<std::uint64_t>(5U));
  ASSERT_NE(kept->accepted_reset(), nullptr);
  EXPECT_EQ(kept->accepted_reset()->request_key()->str(), "bc804447d8bab347227e7dc8013e393a");
}

// The run a Runner loss is attributed to when no heartbeat has seen it yet:
// it outlives the run's end and the link, and ends with a Reset.
TEST(ManagerRunRelay, TheLastActiveCycleOutlivesTheRunsEndAndTheLink) {
  using State = link::ProgramCycleState;
  std::uint64_t sequence = 0U;
  const auto apply = [&](ProgramStatus &status, const State state,
                         const std::optional<std::uint64_t> run,
                         const std::optional<std::uint64_t> claim) {
    link::P2ProgramCycleT cycle = Cycle(7U);
    cycle.cycle->state = state;
    cycle.cycle->claimed_program_run_id = run;
    cycle.cycle->cycle_claim_generation = claim;
    FlatBufferBuilder fbb;
    if (++sequence == 1U) {
      const auto packed = link::P2ProgramCycle::Pack(fbb, &cycle);
      link::P2SnapshotBuilder snapshot(fbb);
      snapshot.add_sequence(sequence);
      snapshot.add_schema_version(link::P2ControlStateSchema::v7);
      snapshot.add_program_cycle(packed);
      const auto built = snapshot.Finish();
      fbb.Finish(link::CreateP2Frame(fbb, link::P2Message::snapshot, built.Union()),
                 link::P2FrameIdentifier());
    } else {
      const auto scalars = link::P2CycleScalars::Pack(fbb, cycle.cycle.get());
      link::P2DeltaBuilder delta(fbb);
      delta.add_sequence(sequence);
      delta.add_cycle(scalars);
      const auto built = delta.Finish();
      fbb.Finish(link::CreateP2Frame(fbb, link::P2Message::delta, built.Union()),
                 link::P2FrameIdentifier());
    }
    const std::string bytes = Bytes(fbb);
    return status.Apply(*link::GetP2Frame(bytes.data()));
  };
  ProgramStatus status;
  status.Opened(std::string(kEngineStart));
  ASSERT_TRUE(apply(status, State::idle_after_reset, std::nullopt, std::nullopt));
  EXPECT_FALSE(status.LastActiveCycle().has_value());
  // The start window names no run yet.
  ASSERT_TRUE(apply(status, State::starting, std::nullopt, std::nullopt));
  EXPECT_FALSE(status.LastActiveCycle().has_value());
  ASSERT_TRUE(apply(status, State::running, 5U, 9U));
  const auto active = status.LastActiveCycle();
  ASSERT_TRUE(active.has_value());
  EXPECT_EQ(active->state, core::ProgramCycleStateDTO::kRunning);
  EXPECT_EQ(active->cycle_generation, 7U);
  EXPECT_EQ(active->program_run_id, core::ProgramRunNumber(5U));
  EXPECT_EQ(active->cycle_claim_generation, core::CellAdmissionClaimGeneration(9U));
  // The run ended: still attributable until its Reset.
  ASSERT_TRUE(apply(status, State::terminal_awaiting_reset, 5U, 9U));
  EXPECT_EQ(status.LastActiveCycle(), active);
  ASSERT_TRUE(apply(status, State::resetting, 5U, 9U));
  EXPECT_FALSE(status.LastActiveCycle().has_value());
  ASSERT_TRUE(apply(status, State::running, 6U, 10U));
  const auto next = status.LastActiveCycle();
  ASSERT_TRUE(next.has_value());
  EXPECT_EQ(next->program_run_id, core::ProgramRunNumber(6U));
  // The Runner died: its link ends, the run stays known.
  status.Lose(LinkError{});
  EXPECT_FALSE(status.KernelCycleStatus().has_value());
  EXPECT_EQ(status.LastActiveCycle(), next);
}

TEST(ManagerRunRelay, AnAbsentEngineIsUnavailableWithItsCause) {
  const TemporaryRoot root;
  ManagerRunRelay relay(root.path(), 200ms, std::string(kManagerStart));
  relay.Start();
  const auto answer = HeadlessLink(root.path()).Call(HeadlessHello(), Request(link::P1Command::runs));
  const auto &reply = ReplyOf(answer.reply);
  EXPECT_FALSE(reply.ok());
  EXPECT_EQ(reply.error()->code()->str(), "program_runner_unavailable");
  EXPECT_EQ(reply.error()->producer()->str(), "program_runner");
  EXPECT_EQ(ReasonOf(*reply.error()), link::ErrorReason::connect_failed);
  // The whole typed error, JSON-canonical: code, its (empty) arm, producer and
  // reason, and no rendered text.
  EXPECT_EQ(link::schema_json::CanonicalJsonOf(reply.error(), "LinkError"),
            R"({"code":"program_runner_unavailable","details":{},)"
            R"("producer":"program_runner","reason":"connect_failed"})");
  const auto readiness = relay.status().RunCycle();
  ASSERT_TRUE(std::holds_alternative<RunCycleUnknown>(readiness));
  EXPECT_EQ(std::get<RunCycleUnknown>(readiness).code, "program_control_state_synchronizing");
  relay.Close();
}

// The engine's end answers every waiting request with the connection's loss
// (OD-405: never reopened).
TEST(ManagerRunRelay, TheEnginesEndAnswersTheWaitingRequest) {
  const TemporaryRoot root;
  FakeEngine engine(root.path());
  ManagerRunRelay relay(root.path(), 2000ms, std::string(kManagerStart));
  relay.Start();
  const auto link = HeadlessLink(root.path());
  gateway::ProgramRunnerLink::Exchange answer;
  std::thread caller([&] {
    answer = link.Call(HeadlessHello(), Request(link::P1Command::reconcile_persistent_values));
  });
  engine.Open(7U);
  static_cast<void>(engine.NextRequest());
  engine.CloseCommand();
  caller.join();
  const auto &reply = ReplyOf(answer.reply);
  EXPECT_FALSE(reply.ok());
  EXPECT_EQ(reply.error()->code()->str(), "program_runner_unavailable");
  EXPECT_EQ(ReasonOf(*reply.error()), link::ErrorReason::closed_without_reply);
  const auto later = link.Call(HeadlessHello(), Request(link::P1Command::cycle_status));
  EXPECT_EQ(ReplyOf(later.reply).error()->code()->str(), "program_runner_unavailable");
  const auto readiness = relay.status().RunCycle();
  ASSERT_TRUE(std::holds_alternative<RunCycleUnknown>(readiness));
  EXPECT_EQ(std::get<RunCycleUnknown>(readiness).code, "program_control_source_unavailable");
  relay.Close();
}

// M2: the Manager's Hello, a snapshot of its state (P2's sequence), then the
// engine's delta bytes unchanged.
TEST(ManagerRunRelay, AStatusSubscriberGetsTheSnapshotThenTheDeltasUnchanged) {
  const TemporaryRoot root;
  FakeEngine engine(root.path());
  ManagerRunRelay relay(root.path(), 2000ms, std::string(kManagerStart));
  relay.Start();
  const auto link = HeadlessLink(root.path());
  const auto subscription = link.SubscribeStatus(HeadlessStatusHello());
  engine.Open(7U);
  const auto hello = subscription->Next(10s);
  ASSERT_TRUE(hello.has_value());
  ASSERT_NE(VerifiedP2Frame(*hello), nullptr);
  EXPECT_EQ(VerifiedP2Frame(*hello)->message_as_hello()->role(), link::Role::manager);
  const auto snapshot = subscription->Next(10s);
  ASSERT_TRUE(snapshot.has_value());
  const auto *frame = VerifiedP2Frame(*snapshot);
  ASSERT_NE(frame, nullptr);
  ASSERT_NE(frame->message_as_snapshot(), nullptr);
  EXPECT_EQ(frame->message_as_snapshot()->sequence(), 1U);
  EXPECT_EQ(frame->message_as_snapshot()->program_cycle()->cycle()->cycle_generation(), 7U);
  const std::string delta = engine.SendDelta(2U, 8U);
  EXPECT_EQ(subscription->Next(10s), std::optional<std::string>(delta));
  const auto cycle = link.Call(HeadlessHello(), Request(link::P1Command::cycle_status));
  const auto &reply = ReplyOf(cycle.reply);
  EXPECT_EQ(reply.status_sequence(), 2U);
  EXPECT_EQ(reply.value_as_program_cycle()->cycle()->cycle_generation(), 8U);
  relay.Close();
}

// The Manager gives the Kernel an idle cycle at once: the relay reports each
// new idle cycle, once.
TEST(ManagerRunRelay, ReportsTheCycleEachTimeItBecomesIdle) {
  const TemporaryRoot root;
  FakeEngine engine(root.path());
  std::atomic<int> idle{0};
  ManagerRunRelay relay(root.path(), 2000ms, std::string(kManagerStart), nullptr, [&idle] { ++idle; });
  relay.Start();
  const auto subscription = HeadlessLink(root.path()).SubscribeStatus(HeadlessStatusHello());
  engine.Open(7U);
  ASSERT_TRUE(subscription->Next(10s).has_value());
  ASSERT_TRUE(subscription->Next(10s).has_value());
  // A delta is relayed after it was applied and reported.
  const auto after = [&](const std::uint64_t sequence, const link::ProgramCycleState state,
                         const std::uint64_t generation = 7U) {
    const std::string delta = engine.SendDelta(sequence, generation, state);
    EXPECT_EQ(subscription->Next(10s), std::optional<std::string>(delta));
    return idle.load();
  };
  EXPECT_EQ(idle.load(), 1);  // the snapshot
  EXPECT_EQ(after(2U, link::ProgramCycleState::idle_after_reset), 1);
  EXPECT_EQ(after(3U, link::ProgramCycleState::running), 1);
  EXPECT_EQ(after(4U, link::ProgramCycleState::resetting), 1);
  EXPECT_EQ(after(5U, link::ProgramCycleState::idle_after_reset, 8U), 2);
  // A Reset of the stored values alone never leaves idle.
  EXPECT_EQ(after(6U, link::ProgramCycleState::idle_after_reset, 9U), 3);
  relay.Close();
}

std::size_t ThreadCount() {
  std::size_t count = 0U;
  for ([[maybe_unused]] const auto &entry : std::filesystem::directory_iterator("/proc/self/task"))
    ++count;
  return count;
}

// I-142 (characterization, 0.4.1): with kMaximumRelayedRequests requests in
// their engine exchanges, one more is refused `execution_control_ingress_busy`
// (producer program_runner) at once, and a freed slot relays again.
TEST(ManagerRunRelay, OneRequestPastTheSlotsIsRefusedBusy) {
  const TemporaryRoot root;
  FakeEngine engine(root.path());
  ManagerRunRelay relay(root.path(), 2000ms, std::string(kManagerStart));
  relay.Start();
  const auto link = HeadlessLink(root.path());
  std::vector<std::thread> callers;
  for (std::size_t index = 0U; index < kMaximumRelayedRequests; ++index)
    callers.emplace_back([&] {
      static_cast<void>(link.Call(HeadlessHello(), Request(link::P1Command::reconcile_persistent_values)));
    });
  engine.Open(7U);
  std::vector<std::string> held;
  while (held.size() < kMaximumRelayedRequests) held.push_back(engine.NextRequest());
  const auto busy = link.Call(HeadlessHello(), Request(link::P1Command::reconcile_persistent_values));
  const auto &refused = ReplyOf(busy.reply);
  EXPECT_EQ(refused.error()->code()->str(), "execution_control_ingress_busy");
  EXPECT_EQ(refused.error()->producer()->str(), "program_runner");
  // The code's execution_control arm names the busy relay and its slots.
  EXPECT_EQ(refused.error()->details_type(), link::ErrorDetails::execution_control);
  EXPECT_EQ(link::schema_json::CanonicalJsonOf(refused.error(), "LinkError"),
            R"({"code":"execution_control_ingress_busy","details":{"busy":true,"maximum_admitted":64},)"
            R"("producer":"program_runner"})");
  EXPECT_FALSE(engine.RequestPending(50ms));
  for (const auto &bytes : held)
    engine.Refuse(*VerifiedP1Request(bytes)->message_as_request()->request_id(), "refused", 1U);
  for (auto &caller : callers) caller.join();
  gateway::ProgramRunnerLink::Exchange again;
  std::thread caller([&] {
    again = link.Call(HeadlessHello(), Request(link::P1Command::reconcile_persistent_values));
  });
  const std::string request = engine.NextRequest();
  const auto &id = *VerifiedP1Request(request)->message_as_request()->request_id();
  // The slot moves to its next generation.
  EXPECT_EQ(id.generation(), 2U);
  engine.Refuse(id, "refused", 1U);
  caller.join();
  EXPECT_EQ(ReplyOf(again.reply).error()->code()->str(), "refused");
  relay.Close();
}

// OD-497 (21): the relay is one thread (its event loop), started at Start;
// relaying requests starts no thread.
TEST(ManagerRunRelay, TheRelayIsOneThreadAndRelayingStartsNone) {
  const TemporaryRoot root;
  FakeEngine engine(root.path());
  ManagerRunRelay relay(root.path(), 2000ms, std::string(kManagerStart));
  const auto unstarted = ThreadCount();
  relay.Start();
  EXPECT_EQ(ThreadCount(), unstarted + 1U);
  const auto link = HeadlessLink(root.path());
  std::thread first([&] { static_cast<void>(link.Call(HeadlessHello(), Request(link::P1Command::cycle_status))); });
  engine.Open(7U);
  first.join();
  std::thread engine_side([&] {
    for (int index = 0; index < 100; ++index) {
      const std::string request = engine.NextRequest();
      engine.Refuse(*VerifiedP1Request(request)->message_as_request()->request_id(), "refused", 1U);
    }
  });
  for (int index = 0; index < 100; ++index)
    EXPECT_FALSE(
        ReplyOf(link.Call(HeadlessHello(), Request(link::P1Command::reconcile_persistent_values)).reply).ok());
  // Counted once the engine side's own thread ended (it may end before the
  // last reply is read).
  engine_side.join();
  // A joined thread leaves /proc a moment after its join returns.
  for (int wait = 0; wait < 500 && ThreadCount() != unstarted + 1U; ++wait) std::this_thread::sleep_for(10ms);
  EXPECT_EQ(ThreadCount(), unstarted + 1U);
  relay.Close();
}

/// An M1 client that sends its Hello and request and then reads nothing.
class SilentClient final {
 public:
  SilentClient(const std::filesystem::path &root, const std::string &request) {
    fd_ = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const auto path = (root / gateway::kManagerRunSocketName).string();
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1U);
    EXPECT_EQ(::connect(fd_, reinterpret_cast<const sockaddr *>(&address), sizeof(address)), 0);
    for (const auto &bytes : {HeadlessHello(), request})
      EXPECT_EQ(private_stream::SendMessage(fd_, -1, bytes, catalog::kP1RequestRequestBytes,
                                            private_stream::FramingClock::now() + 10s),
                private_stream::MessageSent::kSent);
  }
  ~SilentClient() { ::close(fd_); }
  SilentClient(const SilentClient &) = delete;
  SilentClient &operator=(const SilentClient &) = delete;
  /// Reads its whole answer now: the Hello, then the reply.
  std::string ReadAnswer() const {
    std::string hello;
    std::string reply;
    bool over = false;
    EXPECT_EQ(private_stream::ReadMessage(fd_, -1, hello, catalog::kP1ReplyAnswerBytes, over,
                                          private_stream::FramingClock::now() + 10s),
              private_stream::PacketRead::kLast);
    EXPECT_EQ(private_stream::ReadMessage(fd_, -1, reply, catalog::kP1ReplyAnswerBytes, over,
                                          private_stream::FramingClock::now() + 10s),
              private_stream::PacketRead::kLast);
    return reply;
  }

 private:
  int fd_{-1};
};

// OD-497 (21): answers are sent without waiting. An answer larger than the
// client's socket buffer continues as the client reads; a client that does
// not read holds only its own slot, and every other request is served.
TEST(ManagerRunRelay, AClientThatDoesNotReadHoldsOnlyItsSlot) {
  const TemporaryRoot root;
  FakeEngine engine(root.path());
  ManagerRunRelay relay(root.path(), 2000ms, std::string(kManagerStart));
  relay.Start();
  const SilentClient silent(root.path(), Request(link::P1Command::reconcile_persistent_values));
  engine.Open(7U);
  const std::string relayed = engine.NextRequest();
  // Larger than the send buffer the kernel grants by default (2 x wmem_max).
  const std::string large(4U * 1024U * 1024U, 'x');
  engine.Refuse(*VerifiedP1Request(relayed)->message_as_request()->request_id(), "refused", 1U, large);
  const auto link = HeadlessLink(root.path());
  for (int index = 0; index < 3; ++index) {
    const auto cycle = link.Call(HeadlessHello(), Request(link::P1Command::cycle_status));
    EXPECT_TRUE(ReplyOf(cycle.reply).ok());
  }
  gateway::ProgramRunnerLink::Exchange relayed_answer;
  std::thread caller([&] {
    relayed_answer = link.Call(HeadlessHello(), Request(link::P1Command::reconcile_persistent_values));
  });
  const std::string second = engine.NextRequest();
  engine.Refuse(*VerifiedP1Request(second)->message_as_request()->request_id(), "second", 1U);
  caller.join();
  EXPECT_EQ(ReplyOf(relayed_answer.reply).error()->code()->str(), "second");
  // The silent client reads at last: its answer is whole.
  const std::string reply = silent.ReadAnswer();
  EXPECT_EQ(ReplyOf(reply).error()->external_text()->text()->str(), large);
  relay.Close();
}

TEST(ProgramStatus, MotionMarksSurviveSnapshotAndReplaceOnEachPresentDelta) {
  ProgramStatus status;
  status.Opened(std::string(kEngineStart));
  auto cycle = Cycle(1U);
  cycle.run = std::make_unique<link::P2RunStatusT>();
  auto &run = *cycle.run;
  run.capture = std::make_unique<link::P2RunCaptureT>();
  run.capture->applied_record_digest = "sha256:applied";
  run.capture->scenario_id = "cell";
  run.capture->source_document_digest = "sha256:source";
  run.capture->program_revision = "sha256:program";
  run.capture->program_binding_id = "binding";
  run.capture->retained_bundle_id = "bundle";
  run.capture->graph_revision = "graph";
  run.capture->node_environment_digest = "sha256:environment";
  run.capture->node_policy_digest = "sha256:policies";
  run.scalars = std::make_unique<link::P2RunScalarsT>();
  run.outcome = std::make_unique<link::P2RunOutcomeT>();
  cycle.runtime_controls = std::make_unique<link::P2RuntimeControlsProjectionT>();
  auto &projection = *cycle.runtime_controls;
  projection.runtime_controls = std::make_unique<link::P2RuntimeControlsT>();
  projection.runtime_controls->recovery_fences = std::make_unique<link::P2RecoveryFencesT>();
  projection.offers = std::make_unique<link::P2OffersT>();
  projection.execution_selections = std::make_unique<link::P2ExecutionSelectionsT>();

  auto mark = std::make_unique<link::P2MotionMarkEntryT>();
  mark->node_instance_id = "a";
  mark->value = std::make_unique<link::P2MotionMarkT>();
  mark->value->blend = std::make_unique<link::P2BlendT>();
  mark->value->blend->status = link::P2BlendStatus::ready;
  run.motion_marks.push_back(std::move(mark));

  FlatBufferBuilder fbb;
  const auto packed = link::P2ProgramCycle::Pack(fbb, &cycle);
  link::P2SnapshotBuilder snapshot(fbb);
  snapshot.add_sequence(1U);
  snapshot.add_schema_version(link::P2ControlStateSchema::v7);
  snapshot.add_program_cycle(packed);
  const auto initial = snapshot.Finish();
  fbb.Finish(link::CreateP2Frame(fbb, link::P2Message::snapshot, initial.Union()), link::P2FrameIdentifier());
  ASSERT_TRUE(status.Apply(*link::GetP2Frame(fbb.GetBufferPointer())));

  const auto check = [&](const std::string &bytes, const std::string_view node,
                         const std::optional<link::P2BlendReasonCode> reason) {
    const auto *frame = VerifiedP2Frame(bytes);
    ASSERT_NE(frame, nullptr);
    const auto *marks = frame->message_as_snapshot()->program_cycle()->run()->motion_marks();
    ASSERT_NE(marks, nullptr);
    if (node.empty()) {
      EXPECT_EQ(marks->size(), 0U);
      return;
    }
    ASSERT_EQ(marks->size(), 1U);
    EXPECT_EQ(marks->Get(0)->node_instance_id()->string_view(), node);
    const auto *blend = marks->Get(0)->value()->blend();
    ASSERT_NE(blend, nullptr);
    if (reason) {
      EXPECT_EQ(blend->status(), link::P2BlendStatus::will_stop_exactly);
      ASSERT_NE(blend->reason(), nullptr);
      EXPECT_EQ(blend->reason()->code(), *reason);
    } else {
      EXPECT_EQ(blend->status(), link::P2BlendStatus::ready);
      EXPECT_EQ(blend->reason(), nullptr);
    }
  };
  check(status.Snapshot(), "a", std::nullopt);
  const auto delta = [&](const std::uint64_t sequence, const bool write_marks,
                         const std::string_view node,
                         const std::optional<link::P2BlendReasonCode> reason, const bool last_only = false) {
    fbb.Clear();
    std::vector<Offset<link::P2MotionMarkEntry>> rows;
    if (!node.empty()) {
      const auto why = reason ? link::CreateP2BlendReason(fbb, *reason) : Offset<link::P2BlendReason>{};
      const auto blend = link::CreateP2Blend(fbb, link::P2BlendStatus::will_stop_exactly, why);
      // OD-652: a last result not joined carries its reason after a miss.
      const auto last = link::CreateP2BlendResult(fbb, false, why, true, 1U);
      const auto value = last_only ? link::CreateP2MotionMark(fbb, false, {}, last)
                                   : link::CreateP2MotionMark(fbb, false, blend);
      rows.push_back(link::CreateP2MotionMarkEntry(fbb, fbb.CreateString(node.data(), node.size()), value));
    }
    const auto marks = write_marks ? fbb.CreateVector(rows)
        : Offset<flatbuffers::Vector<Offset<link::P2MotionMarkEntry>>>{};
    link::P2RunChangesBuilder changes(fbb);
    if (write_marks) changes.add_motion_marks(marks);
    const auto changed = changes.Finish();
    link::P2DeltaBuilder frame(fbb);
    frame.add_sequence(sequence);
    frame.add_run_type(link::P2RunChange::changed);
    frame.add_run(changed.Union());
    const auto built = frame.Finish();
    fbb.Finish(link::CreateP2Frame(fbb, link::P2Message::delta, built.Union()), link::P2FrameIdentifier());
    return status.Apply(*link::GetP2Frame(fbb.GetBufferPointer()));
  };
  ASSERT_TRUE(delta(2U, false, {}, std::nullopt));
  check(status.Snapshot(), "a", std::nullopt);
  constexpr auto cause = link::P2BlendReasonCode::speed_changed_before_commit;
  ASSERT_TRUE(delta(3U, true, "b", cause));
  check(status.Snapshot(), "b", cause);
  EXPECT_FALSE(delta(4U, true, "b", std::nullopt));
  EXPECT_EQ(status.sequence(), 3U);
  EXPECT_FALSE(delta(4U, true, "b", std::nullopt, true));
  ASSERT_TRUE(delta(4U, true, "b", cause, true));
  // OD-652: a joined last result carries no reason and no refusal.
  const auto joined = [&](const std::uint64_t sequence, const bool with_reason, const bool with_refusal = false) {
    fbb.Clear();
    const auto why = with_reason ? link::CreateP2BlendReason(fbb, cause) : Offset<link::P2BlendReason>{};
    const auto last = link::CreateP2BlendResult(
        fbb, true, why, true, 0U,
        with_refusal ? flatbuffers::Optional<link::ErrorReason>(link::ErrorReason::confirm_value_changed)
                     : flatbuffers::nullopt);
    const auto value = link::CreateP2MotionMark(fbb, false, {}, last);
    const std::vector rows{link::CreateP2MotionMarkEntry(fbb, fbb.CreateString("b"), value)};
    const auto marks = fbb.CreateVector(rows);
    link::P2RunChangesBuilder changes(fbb);
    changes.add_motion_marks(marks);
    const auto changed = changes.Finish();
    link::P2DeltaBuilder frame(fbb);
    frame.add_sequence(sequence);
    frame.add_run_type(link::P2RunChange::changed);
    frame.add_run(changed.Union());
    const auto built = frame.Finish();
    fbb.Finish(link::CreateP2Frame(fbb, link::P2Message::delta, built.Union()), link::P2FrameIdentifier());
    return status.Apply(*link::GetP2Frame(fbb.GetBufferPointer()));
  };
  EXPECT_FALSE(joined(5U, true));
  EXPECT_FALSE(joined(5U, false, true));
  ASSERT_TRUE(joined(5U, false));
  ASSERT_TRUE(delta(6U, true, {}, std::nullopt));
  check(status.Snapshot(), {}, std::nullopt);
}

}  // namespace
}  // namespace manyforge::headless::detail
