// P1 on the engine's loop (OD-470 (aw) N8, (bd) 95; p1.fbs, p1_reply.fbs):
// the persistent connection over a real listening SEQPACKET socket in a temp
// directory, served by the loop's epoll set (as EventLoop::RunUntil serves
// it), no sleeps. Requests are built from today's real-producer JSON
// fixtures (fixtures/real_producers/p1) and must reach the cycle owner as the
// typed command with the members today's JSON intake gave
// (engine_surface.cpp:482-518; OD-470 (bj) 130).

#include "engine_test_support.hpp"
#include "p1_request_support.hpp"
#include "real_producer_fixtures.hpp"
#include "typed_command_support.hpp"

#include "manyforge_program_engine/program_command_port.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/p1_generated.h>
#include <manyforge_link_schema/p1_reply_generated.h>
#include <manyforge_private_stream/packet_framing.hpp>

#include <gtest/gtest.h>

#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <optional>
#include <stdexcept>
#include <limits>
#include <string>
#include <vector>

namespace manyforge::program_engine {
namespace {

namespace catalog = link::catalog;
namespace jv = link::json_view;
using link::P1Answer;
using link::P1Command;
using Object = CanonicalValue::Object;
using test::Engine;
using test::OperationJson;
using test::P1CommandOf;
using test::P1RequestBytes;

constexpr std::string_view kStart = "3f9a00000000002a";
constexpr std::uint64_t kStatusSequence = 41U;

CanonicalValue Num(const double value) { return CanonicalValue(value); }
CanonicalValue Str(std::string text) { return CanonicalValue(std::move(text)); }
CanonicalValue Null() { return CanonicalValue(); }
CanonicalValue List(CanonicalValue::Array items) { return CanonicalValue(std::move(items)); }

/// OD-470 (bj) 130: a typed answer read back as today's JSON with the
/// test-only view, compared member by member (canonical form: the same
/// members with the same values) with the JSON the engine built.
[[nodiscard]] std::string AnswerJson(const link::P1ReplyFrame *reply, const std::string_view table) {
  if (reply == nullptr || !reply->ok() || reply->value() == nullptr)
    return "no answer";
  return content_identity::canonical_json(
      jv::ToJson(static_cast<const flatbuffers::Table *>(reply->value()), jv::TableIndex(table)));
}
[[nodiscard]] std::string Json(const CanonicalValue &value) { return content_identity::canonical_json(value); }
/// Today's preview answer as the cycle owner hands it over (OD-470 (bl)
/// 137): its members, and its `operation` typed.
[[nodiscard]] NodePreviewReply PreviewReply(const CanonicalValue &preview,
                                            std::optional<intent::OperationIntent> operation) {
  NodePreviewReply reply{preview.as_object(), std::move(operation)};
  std::erase_if(reply.members, [](const auto &member) { return member.first == "operation"; });
  return reply;
}
[[nodiscard]] CanonicalValue Request(const std::string &name) {
  return *test_fixtures::LoadFixtureValue("p1", name).find_object_member("request");
}

/// A `node_availability` answer whose `environment_digest` is `bytes`
/// bytes long (an unbounded text of P1NodeExecutionAvailability).
[[nodiscard]] CanonicalValue LargeAvailability(const std::size_t bytes) {
  const CanonicalValue large(std::string(bytes, 'x'));
  return CanonicalValue(Object{
      {"schema_version", Str("manyforge.program_node_availability.v2")},
      {"source", CanonicalValue(Object{{"admission_generation", Num(4)},
                                       {"applied_record_digest", Str("sha256:applied")},
                                       {"cycle_generation", Num(2)},
                                       {"graph_revision", Str("sha256:graph")},
                                       {"node_environment_digest", Str("sha256:environment")},
                                       {"owner_id", Str("program-runner")},
                                       {"program_binding_id", Str("sha256:binding")},
                                       {"program_revision", Str("sha256:program")},
                                       {"retained_bundle_id", Str("sha256:bundle")},
                                       {"scenario_id", Str("demo_cell")},
                                       {"content_digest", Str("sha256:content")}})},
      {"availability",
       CanonicalValue(Object{{"schema_version", Str("manyforge.node_execution_availability.v2")},
                             {"environment_digest", large},
                             {"program_binding_id", Str("sha256:binding")},
                             {"required_node_ids", List({})},
                             {"portable_authoring_available", CanonicalValue(true)},
                             {"execution_available", CanonicalValue(true)},
                             {"reason_codes", List({})},
                             {"implementations", List({})}})}});
}

constexpr std::int64_t kAcceptedAt = 1'700'000'000'000'000'001;
constexpr std::int64_t kFinishedAt = 1'700'000'000'000'000'099;
const std::string kKey = "0123456789abcdef0123456789abcdef";

class FakeFence final : public CommandFence {
 public:
  std::optional<TypedError> Refusal() const override { return refusal; }
  std::optional<TypedError> refusal;
};

class FakeLatch final : public PublicationFaultLatch {
 public:
  std::optional<std::string> LatchPublicationFault(const TypedError &) override { return std::nullopt; }
  bool ClearPublicationFault(std::string_view) override { return false; }
  void LatchLinkFault(const LinkId link, const TypedError &) override {
    codes.emplace_back(LinkConnectionLostCode(link));
  }
  std::vector<std::string> codes;
};

class FakeSequence final : public StatusSequence {
 public:
  [[nodiscard]] std::uint64_t last_sent() const noexcept override { return kStatusSequence; }
};

/// The cycle owner's place: records each posted command and may answer it.
class Commands final : public LoopClient {
 public:
  void OnOperatorCommand(OperatorCommand command) override {
    taken.push_back(std::move(command));
    if (on_command)
      on_command(taken.back());
  }
  std::vector<OperatorCommand> taken;
  std::function<void(const OperatorCommand &)> on_command;
};

/// The gateway's bound socket in a private temp directory.
class Listener {
 public:
  Listener() {
    std::string pattern = (std::filesystem::temp_directory_path() / "mf-p1-XXXXXX").string();
    if (::mkdtemp(pattern.data()) == nullptr)
      throw std::runtime_error("mkdtemp failed");
    directory_ = pattern;
    path_ = directory_ + "/program-command.sock";
    fd_ = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    const sockaddr_un address = Address();
    if (fd_ < 0 || ::bind(fd_, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0 ||
        ::listen(fd_, 8) != 0)
      throw std::runtime_error(std::string("listen failed: ") + std::strerror(errno));
  }
  ~Listener() {
    static_cast<void>(::close(fd_));
    static_cast<void>(::unlink(path_.c_str()));
    static_cast<void>(::rmdir(directory_.c_str()));
  }
  Listener(const Listener &) = delete;
  Listener &operator=(const Listener &) = delete;

  [[nodiscard]] int fd() const noexcept { return fd_; }
  /// A blocking client connection (the Manager's side).
  [[nodiscard]] int Connect() const {
    const int client = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    const sockaddr_un address = Address();
    if (client < 0 || ::connect(client, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0)
      throw std::runtime_error(std::string("connect failed: ") + std::strerror(errno));
    return client;
  }

 private:
  [[nodiscard]] sockaddr_un Address() const {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path_.c_str(), path_.size() + 1U);
    return address;
  }
  std::string directory_;
  std::string path_;
  int fd_{-1};
};

/// The bytes of one finished request message.
std::vector<std::uint8_t> Finish(flatbuffers::FlatBufferBuilder &fbb, const flatbuffers::Offset<void> message,
                                 const link::P1RequestMessage type) {
  link::FinishP1RequestBuffer(fbb, link::CreateP1Request(fbb, type, message));
  return {fbb.GetBufferPointer(), fbb.GetBufferPointer() + fbb.GetSize()};
}

std::vector<std::uint8_t> HelloBytes(const std::uint32_t version = catalog::kP1RequestSchemaVersion) {
  flatbuffers::FlatBufferBuilder fbb;
  const auto start = fbb.CreateString(std::string(kStart));
  const auto hello = link::CreateHello(fbb, link::Role::manager, start, version);
  return Finish(fbb, hello.Union(), link::P1RequestMessage::hello);
}

/// A request whose command table is built from today's JSON `request`.
std::vector<std::uint8_t> RequestBytes(const P1Command command, const CanonicalValue &request,
                                       const std::uint8_t slot, const std::uint64_t generation) {
  return P1RequestBytes(command, request, slot, generation);
}

struct Rig {
  Rig()
      : port(listener.fd(), engine.loop, fence, latch, sequence,
             SurfaceFacts{std::string(kStart),
                          [] {
                            DeliveryHealth health;
                            health.sent_count = 3U;
                            health.capacity = 512U;
                            return health;
                          },
                          [] {
                            DeliveryHealth health;
                            health.lost_count = 2U;
                            health.delivery_failed = true;
                            health.capacity = 16U;
                            return health;
                          }},
             [this] { return values; }, engine.log) {
    engine.loop.SetClient(commands);
  }
  ~Rig() {
    for (const int client : clients)
      static_cast<void>(::close(client));
  }

  /// Serves every ready source of the loop's epoll set, as RunUntil does,
  /// until nothing is ready.
  void Pump() {
    std::array<epoll_event, 8> ready{};
    for (int round = 0; round < 10000; ++round) {
      const int count = ::epoll_wait(engine.loop.epoll_fd(), ready.data(), static_cast<int>(ready.size()), 0);
      if (count <= 0)
        return;
      for (int i = 0; i < count; ++i) {
        const epoll_event &event = ready[static_cast<std::size_t>(i)];
        auto *source = static_cast<LoopSource *>(event.data.ptr);
        if (source == nullptr)
          continue;
        if ((event.events & ~static_cast<std::uint32_t>(EPOLLOUT)) != 0U)
          source->OnReadable(engine.loop);
        if ((event.events & EPOLLOUT) != 0U)
          source->OnWritable(engine.loop);
      }
    }
    ADD_FAILURE() << "the loop's sources did not settle";
  }

  enum class Got { kMessage, kEnd, kNothing };
  /// The next message the engine sent on `client`, its packets' markers
  /// stripped (packet_framing.hpp, as Gather reads them; never waits).
  Got Receive(const int client) {
    if (packet.empty())
      packet.resize(catalog::kP1ReplyAnswerBytes / 4U + 1U);
    inbox.clear();
    for (;;) {
      const auto size = ::recv(client, packet.data(), packet.size(), MSG_DONTWAIT);
      if (size <= 0) {
        if (!inbox.empty())
          ADD_FAILURE() << "the message's last packet is missing";
        return size == 0 && inbox.empty() ? Got::kEnd : Got::kNothing;
      }
      const auto marker = static_cast<char>(packet[0]);
      EXPECT_TRUE(marker == manyforge::private_stream::kMorePacket ||
                  marker == manyforge::private_stream::kLastPacket);
      inbox.insert(inbox.end(), packet.begin() + 1, packet.begin() + size);
      if (marker != manyforge::private_stream::kMorePacket)
        break;
    }
    flatbuffers::Verifier verifier(inbox.data(), inbox.size());
    EXPECT_TRUE(link::VerifyP1ReplyBuffer(verifier));
    return Got::kMessage;
  }
  [[nodiscard]] const link::P1Reply &Message() const { return *link::GetP1Reply(inbox.data()); }

  /// Reads the packets `client` holds now into `message` (packet_framing.hpp:
  /// every packet starts with its marker, more or last); true once its last
  /// packet is in. Never waits.
  bool Gather(const int client, std::vector<std::uint8_t> &message) {
    // A packet is at most a quarter of the connection's atomic send size.
    if (packet.empty())
      packet.resize(catalog::kP1ReplyAnswerBytes / 4U + 1U);
    for (;;) {
      const auto size = ::recv(client, packet.data(), packet.size(), MSG_DONTWAIT);
      if (size <= 0)
        return false;
      const auto marker = static_cast<char>(packet[0]);
      EXPECT_TRUE(marker == manyforge::private_stream::kMorePacket ||
                  marker == manyforge::private_stream::kLastPacket);
      message.insert(message.end(), packet.begin() + 1, packet.begin() + size);
      if (marker != manyforge::private_stream::kMorePacket)
        return true;
    }
  }
  /// Reads everything `client` holds, whole messages or not; true when the
  /// connection's end follows it.
  bool Drain(const int client) {
    if (packet.empty())
      packet.resize(catalog::kP1ReplyAnswerBytes / 4U + 1U);
    for (;;) {
      const auto size = ::recv(client, packet.data(), packet.size(), MSG_DONTWAIT);
      if (size <= 0)
        return size == 0;
    }
  }
  /// The cycle owner answers each `node_availability` with an answer of
  /// more than `bytes` bytes: a reply larger than the connection's send
  /// buffer (the kernel caps SO_SNDBUF at twice net.core.wmem_max, 425984
  /// bytes by default). OD-491 (160): an error's typed members are bounded by
  /// their schema capacities, so a large reply is an answer, not a refusal.
  void AnswerLarge(const std::size_t bytes) {
    commands.on_command = [this, answer = LargeAvailability(bytes)](const OperatorCommand &command) {
      port.Answered(command.reply_id, answer);
    };
  }

  /// Sends `bytes` as one message in one last-marked packet (packet_framing.hpp).
  void Send(const int client, const std::vector<std::uint8_t> &bytes) {
    const std::string_view part(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    ASSERT_EQ(manyforge::private_stream::SendPacket(client, manyforge::private_stream::kLastPacket, part,
                                                    MSG_NOSIGNAL),
              static_cast<ssize_t>(bytes.size() + 1U));
  }

  /// Connects and takes the engine's Hello.
  int Connect() {
    const int client = listener.Connect();
    clients.push_back(client);
    Pump();
    EXPECT_EQ(Receive(client), Got::kMessage);
    EXPECT_NE(Message().message_as_hello(), nullptr);
    return client;
  }
  /// Connects and greets as the Manager.
  int Greet() {
    const int client = Connect();
    Send(client, HelloBytes());
    Pump();
    return client;
  }

  /// One request and its reply frame.
  const link::P1ReplyFrame *Call(const int client, const std::string &command, const CanonicalValue &request,
                                 const std::uint8_t slot = 1U, const std::uint64_t generation = 1U) {
    Send(client, RequestBytes(P1CommandOf(command), request, slot, generation));
    Pump();
    if (Receive(client) != Got::kMessage)
      return nullptr;
    return Message().message_as_reply();
  }
  std::string ErrorCode(const int client, const std::string &command, const CanonicalValue &request) {
    const auto *reply = Call(client, command, request);
    return reply != nullptr && !reply->ok() && reply->error() != nullptr ? reply->error()->code()->str()
                                                                        : std::string();
  }
  /// `command` answered by the cycle owner with `value` (Answered).
  const link::P1ReplyFrame *Answer(const int client, const std::string &command, const CanonicalValue &request,
                                   const CanonicalValue &value) {
    commands.on_command = [this, value](const OperatorCommand &taken) { port.Answered(taken.reply_id, value); };
    return Call(client, command, request);
  }
  /// `preview_node_correction` answered by the cycle owner with `reply`
  /// (Previewed).
  const link::P1ReplyFrame *Preview(const int client, const CanonicalValue &request, const NodePreviewReply &reply) {
    commands.on_command = [this, reply](const OperatorCommand &taken) { port.Previewed(taken.reply_id, reply); };
    return Call(client, "preview_node_correction", request);
  }
  /// `command` accepted by the cycle owner with `row` (Accepted).
  const link::P1ReplyFrame *Accept(const int client, const std::string &command, const CanonicalValue &request,
                                   const CycleOwner::Row &row) {
    commands.on_command = [this, row](const OperatorCommand &taken) { port.Accepted(taken.reply_id, row); };
    return Call(client, command, request);
  }
  [[nodiscard]] bool Logged(const std::string_view code) const {
    for (const auto &[logged, text] : engine.log.lines)
      if (logged == code)
        return true;
    return false;
  }

  Engine engine;
  Listener listener;
  FakeFence fence;
  FakeLatch latch;
  FakeSequence sequence;
  Commands commands;
  Object values{{"persistent_register_configured", CanonicalValue(false)},
                {"runtime_blackboard", CanonicalValue()},
                {"persistent_values", CanonicalValue()}};
  ProgramCommandPort port;
  std::vector<int> clients;
  std::vector<std::uint8_t> inbox;
  std::vector<std::uint8_t> packet;
};

/// OD-470 (bj) 132: well over any send buffer the kernel grants by default;
/// three do not fit the pending buffer (the reply bound, 32 MiB).
constexpr std::size_t kLargeReplyBytes = 12U << 20U;
static_assert(3U * kLargeReplyBytes > catalog::kP1ReplyAnswerBytes);

// ---------------------------------------------------------------------------
// Hello, ids, status sequence.
// ---------------------------------------------------------------------------

TEST(ProgramCommandPort, HelloFirstEachWayThenEachReplyEchoesItsRequestAndTheStatusSequence) {
  Rig rig;
  const int client = rig.listener.Connect();
  rig.clients.push_back(client);
  rig.Pump();
  ASSERT_EQ(rig.Receive(client), Rig::Got::kMessage);
  const link::Hello *hello = rig.Message().message_as_hello();
  ASSERT_NE(hello, nullptr);
  EXPECT_EQ(hello->role(), link::Role::program_runner);
  EXPECT_EQ(hello->schema_version(), catalog::kP1ReplySchemaVersion);
  EXPECT_EQ(hello->application_start_id()->str(), kStart);

  rig.Send(client, HelloBytes());
  rig.Pump();
  EXPECT_EQ(rig.Receive(client), Rig::Got::kNothing);  // a Hello is not answered

  const auto *reply = rig.Call(client, "health", CanonicalValue(Object{}), 5U, 77U);
  ASSERT_NE(reply, nullptr);
  ASSERT_NE(reply->request_id(), nullptr);
  EXPECT_EQ(static_cast<unsigned>(reply->request_id()->slot()), 5U);
  EXPECT_EQ(reply->request_id()->generation(), 77U);
  EXPECT_EQ(reply->status_sequence(), kStatusSequence);
  EXPECT_TRUE(reply->ok());
  const link::P1Health *health = reply->value_as_health();
  ASSERT_NE(health, nullptr);
  EXPECT_EQ(health->application_start_id()->str(), kStart);
  EXPECT_TRUE(health->started());
  EXPECT_FALSE(health->closed());
  EXPECT_TRUE(rig.commands.taken.empty());
}

TEST(ProgramCommandPort, AnotherSchemaVersionIsAnErrorFrameAndTheClose) {
  Rig rig;
  const int client = rig.Connect();
  rig.Send(client, HelloBytes(catalog::kP1RequestSchemaVersion + 1U));
  rig.Pump();
  ASSERT_EQ(rig.Receive(client), Rig::Got::kMessage);
  const link::ErrorFrame *error = rig.Message().message_as_error();
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->error()->code()->str(), "link_schema_version_mismatch");
  EXPECT_EQ(error->error()->producer()->str(), "program_runner");
  EXPECT_EQ(rig.Receive(client), Rig::Got::kEnd);
  EXPECT_TRUE(rig.Logged("manager_connection_lost"));
}

TEST(ProgramCommandPort, ARequestBeforeTheHelloIsAnErrorFrameAndTheClose) {
  Rig rig;
  const int client = rig.Connect();
  rig.Send(client, RequestBytes(P1Command::health, CanonicalValue(Object{}), 1U, 1U));
  rig.Pump();
  ASSERT_EQ(rig.Receive(client), Rig::Got::kMessage);
  ASSERT_NE(rig.Message().message_as_error(), nullptr);
  EXPECT_EQ(rig.Message().message_as_error()->error()->code()->str(), "program_engine_request_invalid");
  EXPECT_EQ(rig.Receive(client), Rig::Got::kEnd);
}

TEST(ProgramCommandPort, TheFull64BitGenerationIsEchoed) {
  Rig rig;
  const int client = rig.Greet();
  rig.Send(client, RequestBytes(P1Command::health, CanonicalValue(Object{}), 63U,
                                std::numeric_limits<std::uint64_t>::max()));
  rig.Pump();
  ASSERT_EQ(rig.Receive(client), Rig::Got::kMessage);
  const auto *reply = rig.Message().message_as_reply();
  ASSERT_NE(reply, nullptr);
  EXPECT_EQ(reply->request_id()->slot(), 63U);
  EXPECT_EQ(reply->request_id()->generation(), std::numeric_limits<std::uint64_t>::max());
}

// ---------------------------------------------------------------------------
// Decoding: the typed OperatorCommand (OD-470 (bj) 130).
// ---------------------------------------------------------------------------

TEST(ProgramCommandPort, EachCommandReachesTheCycleOwnerWithTodaysMembersTyped) {
  Rig rig;
  const int client = rig.Greet();
  const std::vector<std::string> names{
      "start_run",          "reset_cycle",          "apply_recovery_action",   "set_persistent_value",
      "reset_persistent_value", "clear_persistent_values", "resume_motion",    "start_motion",
      "resume_halt",        "write_runtime_blackboard", "stage_manual_result", "preview_node_correction",
      "prepare_applied_scene", "node_availability",  "reconcile_persistent_values"};
  std::uint64_t generation = 0U;
  for (const auto &name : names) {
    SCOPED_TRACE(name);
    const CanonicalValue envelope = test_fixtures::LoadFixtureValue("p1", name);
    const CanonicalValue &request = *envelope.find_object_member("request");
    rig.Send(client, RequestBytes(P1CommandOf(name), request, 3U, ++generation));
    rig.Pump();
    ASSERT_EQ(rig.commands.taken.size(), generation);
    const OperatorCommand &command = rig.commands.taken.back();
    // Today's intake: kind, members (the JSON body), key, run; the members
    // now typed.
    EXPECT_EQ(command.kind, P1CommandOf(name));
    const CanonicalValue expected(test_fixtures::LoadP1Members(name));
    EXPECT_TRUE(command.request == test::TypedRequest(name, expected.as_object()));
    const CanonicalValue *key = expected.find_object_member("request_key");
    if (key != nullptr && key->is_string() && !key->as_string().empty())
      EXPECT_EQ(command.request_key, key->as_string());
    else
      EXPECT_FALSE(command.request_key.has_value());
    if (request.find_object_member("body") != nullptr)
      EXPECT_EQ(command.program_run_id,
                static_cast<RunId>(request.find_object_member("program_run_id")->as_number()));
    else
      EXPECT_FALSE(command.program_run_id.has_value());
    EXPECT_EQ(command.reply_id, 3U);  // the relay slot
    EXPECT_EQ(rig.Receive(client), Rig::Got::kNothing);  // the cycle owner replies
  }
}

TEST(ProgramCommandPort, ARunCommandsPathAndBodyMustMatchAndTheConnectionStays) {
  Rig rig;
  const int client = rig.Greet();
  CanonicalValue request = test_fixtures::LoadFixtureValue("p1", "resume_halt");
  Object scoped = request.find_object_member("request")->as_object();
  test_fixtures::ReplaceFixtureMember(scoped, "program_run_id", Num(8));
  EXPECT_EQ(rig.ErrorCode(client, "resume_halt", CanonicalValue(scoped)), "program_run_path_invalid");
  test_fixtures::ReplaceFixtureMember(scoped, "program_run_id", Num(0));
  EXPECT_EQ(rig.ErrorCode(client, "resume_halt", CanonicalValue(scoped)), "program_engine_request_invalid");
  // RP-11 (test_node_correction_preview.py `test_path_mismatch_is_refused`;
  // was the intake's test, OD-470 (bj) 130).
  Object preview =
      test_fixtures::LoadFixtureValue("p1", "preview_node_correction").find_object_member("request")->as_object();
  test_fixtures::ReplaceFixtureMember(preview, "program_run_id", Num(8));
  EXPECT_EQ(rig.ErrorCode(client, "preview_node_correction", CanonicalValue(preview)), "program_run_path_invalid");
  EXPECT_TRUE(rig.commands.taken.empty());
  EXPECT_NE(rig.Call(client, "health", CanonicalValue(Object{})), nullptr);
}

TEST(ProgramCommandPort, AFencedEngineAndAMissingKeyRefuseBeforeTheLoop) {
  Rig rig;
  const int client = rig.Greet();
  CanonicalValue envelope = test_fixtures::LoadFixtureValue("p1", "start_run");
  Object request = envelope.find_object_member("request")->as_object();
  rig.fence.refusal = TypedError::Make("program_engine_silent", std::nullopt, {.producer = "program_runner"});
  EXPECT_EQ(rig.ErrorCode(client, "start_run", CanonicalValue(request)), "program_engine_silent");
  rig.fence.refusal.reset();
  test_fixtures::ReplaceFixtureMember(request, "request_key", Str(""));
  EXPECT_EQ(rig.ErrorCode(client, "start_run", CanonicalValue(request)), "request_key_required");
  EXPECT_TRUE(rig.commands.taken.empty());
}

// ---------------------------------------------------------------------------
// Replies through CommandReplies.
// ---------------------------------------------------------------------------

TEST(ProgramCommandPort, TheCycleOwnersRefusalAndRowAreRepliesNamingTheRequest) {
  Rig rig;
  const int client = rig.Greet();
  const CanonicalValue request =
      *test_fixtures::LoadFixtureValue("p1", "start_run").find_object_member("request");
  link::ErrorDetailsExecutionControlIn busy;
  busy.maximum_admitted = 1;
  const auto refusal = TypedError::Encode("execution_control_ingress_busy", busy);
  const auto *reference = refusal.error().reference();
  ASSERT_NE(reference, nullptr);
  EXPECT_EQ(reference->writer_epoch(), EngineErrorReferences().writer_epoch());
  EXPECT_GT(reference->sequence(), 0U);
  rig.commands.on_command = [&rig, &refusal](const OperatorCommand &command) {
    rig.port.Refused(command.reply_id, refusal);
  };
  const auto *refused = rig.Call(client, "start_run", request, 9U, 1000U);
  ASSERT_NE(refused, nullptr);
  EXPECT_EQ(static_cast<unsigned>(refused->request_id()->slot()), 9U);
  EXPECT_EQ(refused->request_id()->generation(), 1000U);
  EXPECT_EQ(refused->status_sequence(), kStatusSequence);
  EXPECT_FALSE(refused->ok());
  ASSERT_NE(refused->error(), nullptr);
  EXPECT_EQ(refused->error()->code()->str(), "execution_control_ingress_busy");
  EXPECT_EQ(refused->error()->producer()->str(), "program_runner");
  ASSERT_EQ(refused->error()->details_type(), link::ErrorDetails::execution_control);
  EXPECT_EQ(refused->error()->details_as_execution_control()->maximum_admitted(), std::optional<std::int64_t>{1});
  // The typed refusal preserves the owner's full error, including its
  // original reference (OD-547).
  const auto refusal_json = ErrorValue(refusal);
  const auto *reference_json = refusal_json.find_object_member("reference");
  ASSERT_NE(reference_json, nullptr);
  EXPECT_EQ(Json(jv::ToJson(reinterpret_cast<const flatbuffers::Table *>(refused->error()),
                            jv::TableIndex("LinkError"))),
            Json(CanonicalValue(Object{{"code", Str("execution_control_ingress_busy")},
                                       {"details", CanonicalValue(Object{{"maximum_admitted", Num(1)}})},
                                       {"producer", Str("program_runner")},
                                       {"reference", *reference_json}})));

  CycleOwner::Row row;
  row.kind = "start_run";
  row.request_key = kKey;
  row.accepted_at = kAcceptedAt;
  row.step = "admitting";
  rig.commands.on_command = [&rig, &row](const OperatorCommand &command) { rig.port.Accepted(command.reply_id, row); };
  const auto *accepted = rig.Call(client, "start_run", request, 9U, 1001U);
  ASSERT_NE(accepted, nullptr);
  EXPECT_EQ(accepted->request_id()->generation(), 1001U);
  EXPECT_TRUE(accepted->ok());
  ASSERT_EQ(accepted->value_type(), P1Answer::command_reply);
  EXPECT_EQ(accepted->value_as_command_reply()->command()->kind(), link::P2RunnerCommandKind::start);
  EXPECT_EQ(accepted->value_as_command_reply()->command()->request_key()->str(), kKey);
}

// ---------------------------------------------------------------------------
// The typed answers (OD-470 (bj) 130): each read back with the view equals
// the JSON the engine builds for it (today's answer), member by member.
// ---------------------------------------------------------------------------

[[nodiscard]] CanonicalValue CommandReply(const CycleOwner::Row &row) {
  return CanonicalValue(Object{{"schema_version", Str("manyforge.program_command_reply.v1")},
                               {"command", CanonicalValue(CycleOwner::View(row))}});
}

TEST(ProgramCommandPort, ACommandsRowIsP2sRowAsTodaysReplyShowedIt) {
  Rig rig;
  const int client = rig.Greet();
  CycleOwner::Row row;
  row.kind = "start_run";
  row.request_key = kKey;
  row.accepted_at = kAcceptedAt;
  row.step = "admitting";
  EXPECT_EQ(AnswerJson(rig.Accept(client, "start_run", Request("start_run"), row), "P1CommandReply"),
            Json(CommandReply(row)));
  // An ended row with its refusal's code and details.
  row.kind = "reset_cycle";
  row.step = "stopping";
  row.finished_at = kFinishedAt;
  row.refusal = TypedError::Make("program_reset_failed");
  EXPECT_EQ(AnswerJson(rig.Accept(client, "reset_cycle", Request("reset_cycle"), row), "P1CommandReply"),
            Json(CommandReply(row)));
  // A succeeded one: no code, no details.
  row.kind = "write_runtime_blackboard";
  row.step = "publishing";
  row.refusal.reset();
  EXPECT_EQ(AnswerJson(rig.Accept(client, "write_runtime_blackboard", Request("write_runtime_blackboard"), row),
                       "P1CommandReply"),
            Json(CommandReply(row)));
}

[[nodiscard]] Object ProgramScene() {
  return {{"schema_version", Str("manyforge.program_scene_preparation.v1")},
          {"status", Str("prepared")},
          {"applied_record_digest", Str("sha256:applied")},
          {"program_revision", Str("sha256:program")},
          {"admission_generation", Num(4)},
          {"prepared_scene",
           CanonicalValue(Object{{"schema_version", Str("manyforge.prepared_program_scene.v1")},
                                 {"applied_record_digest", Str("sha256:applied")},
                                 {"program_revision", Str("sha256:program")},
                                 {"program_binding_id", Str("sha256:binding")},
                                 {"retained_bundle_id", Str("sha256:bundle")},
                                 {"graph_revision", Str("sha256:graph")},
                                 {"desired_scene_digest", Str("sha256:desired")},
                                 {"scene_identity", CanonicalValue(Object{{"graph_revision", Str("sha256:graph")},
                                                                          {"retained_bundle_id", Str("sha256:bundle")},
                                                                          {"scene_id", Str("scene-1")}})}})}};
}

[[nodiscard]] Object SceneClear(Object outcome) {
  Object prepared{{"schema_version", Str("manyforge.empty_scene_clear.v1")}};
  for (auto &member : outcome)
    prepared.push_back(std::move(member));
  return {{"schema_version", Str("manyforge.program_scene_preparation.v1")},
          {"status", Str("prepared")},
          {"applied_record_digest", Null()},
          {"program_revision", Null()},
          {"admission_generation", Null()},
          {"prepared_scene", CanonicalValue(std::move(prepared))}};
}

TEST(ProgramCommandPort, AScenePreparationsAnswerAndItsReplayAreTodaysResultAndRow) {
  Rig rig;
  const int client = rig.Greet();
  const CanonicalValue request = Request("prepare_applied_scene");
  // The first answer: the result without `scene_revision`.
  EXPECT_EQ(AnswerJson(rig.Answer(client, "prepare_applied_scene", request, CanonicalValue(ProgramScene())),
                       "P1ScenePreparation"),
            Json(CanonicalValue(ProgramScene())));
  const Object refusal{{"resource_id", Str("cup")},
                       {"error", CanonicalValue(Object{{"code", Str("scene_resource_busy")},
                                                       {"details", CanonicalValue(Object{})},
                                                       {"producer", Str("manager")}})}};
  const std::vector<Object> clears{
      {{"state", Str("succeeded")}, {"last_observed_remaining", List({})}, {"refused", List({})}},
      {{"state", Str("partial")},
       {"last_observed_remaining", List({Str("box")})},
       {"refused", List({CanonicalValue(refusal)})}},
      {{"state", Str("failed")},
       {"reason", Str("apply_status_unavailable")},
       {"last_observed_remaining", List({Str("box")})},
       {"refused", List({})}},
      {{"state", Str("failed")},
       {"resource_id", Str("box")},
       {"reason", Str("owner_refused")},
       {"owner_refused", CanonicalValue(true)},
       {"last_observed_remaining", List({Str("box")})},
       {"refused", List({CanonicalValue(refusal)})},
       {"cause", CanonicalValue(Object{{"code", Str("scene_resource_busy")},
                                       {"producer", Str("manager")}})}},
      {{"state", Str("failed")},
       {"reason", Str("scene_changed")},
       {"last_observed_remaining", List({Str("box")})}},
      {{"state", Str("unknown")},
       {"resource_id", Str("box")},
       {"reason", Str("scene_outcome_unknown")},
       {"cause", CanonicalValue(Object{{"code", Str("manager_connection_lost")},
                                       {"producer", Str("manager")}})},
       {"last_observed_remaining", List({Str("box")})},
       {"refused", List({})}},
      {{"state", Str("superseded")}, {"last_observed_remaining", List({})}},
  };
  for (const Object &clear : clears) {
    SCOPED_TRACE(Json(CanonicalValue(clear)));
    const CanonicalValue answer(SceneClear(clear));
    EXPECT_EQ(AnswerJson(rig.Answer(client, "prepare_applied_scene", Request("prepare_applied_scene_clear"), answer),
                         "P1ScenePreparation"),
              Json(answer));
  }
  // A replay: the scene preparation's own row, its result whole.
  CycleOwner::Row row;
  row.kind = "prepare_applied_scene";
  row.accepted_at = kAcceptedAt;
  row.step = "preparing_scene";
  row.finished_at = kFinishedAt;
  row.result = ProgramScene();
  row.result->emplace_back("scene_revision",
                           CanonicalValue(Object{{"content_hash", Str("sha256:scene")},
                                                 {"revision_id", Num(7)},
                                                 {"scene_id", Str("scene-1")}}));
  const auto replay = [&row] {
    return Json(CanonicalValue(Object{{"schema_version", Str("manyforge.program_command_reply.v1")},
                                      {"command", CanonicalValue(CycleOwner::View(row))}}));
  };
  EXPECT_EQ(AnswerJson(rig.Accept(client, "prepare_applied_scene", request, row), "P1ScenePreparationReplay"),
            replay());
  row.request_key = kKey;
  row.result.reset();
  row.refusal = TypedError::Make("program_scene_preparation_failed");
  EXPECT_EQ(AnswerJson(rig.Accept(client, "prepare_applied_scene", request, row), "P1ScenePreparationReplay"),
            replay());
  // A row of the other form is not this reply's: today's refusal.
  CycleOwner::Row start;
  start.kind = "start_run";
  start.request_key = kKey;
  rig.commands.on_command = [&rig, &start](const OperatorCommand &command) {
    rig.port.Accepted(command.reply_id, start);
  };
  EXPECT_EQ(rig.ErrorCode(client, "prepare_applied_scene", request), "program_runner_response_invalid");
  rig.commands.on_command = [&rig, &row](const OperatorCommand &command) { rig.port.Accepted(command.reply_id, row); };
  EXPECT_EQ(rig.ErrorCode(client, "start_run", Request("start_run")), "program_runner_response_invalid");
}

TEST(ProgramCommandPort, NodeAvailabilityIsTodaysAnswer) {
  Rig rig;
  const int client = rig.Greet();
  const auto implementation = [](const CanonicalValue &port, const bool available) {
    return CanonicalValue(Object{
        {"node_id", Str("move")},
        {"engine_id", Str("manyforge.motion")},
        {"implementation_id", Str("move_l")},
        {"executable_package_id", Str("manyforge_nodes")},
        {"authoring_available", CanonicalValue(true)},
        {"adapter_build_qualified", CanonicalValue(true)},
        {"binding_available", CanonicalValue(true)},
        {"owner_port_name", port},
        {"owner_health_available", CanonicalValue(available)},
        {"execution_available", CanonicalValue(available)},
        {"implementation_identity_resolved", CanonicalValue(true)},
        {"reason_codes", available ? List({}) : List({Str("program_runtime_owner_unavailable")})}});
  };
  const CanonicalValue answer(Object{
      {"schema_version", Str("manyforge.program_node_availability.v2")},
      {"source", CanonicalValue(Object{{"admission_generation", Num(4)},
                                       {"applied_record_digest", Str("sha256:applied")},
                                       {"cycle_generation", Num(2)},
                                       {"graph_revision", Str("sha256:graph")},
                                       {"node_environment_digest", Str("sha256:environment")},
                                       {"owner_id", Str("program-runner")},
                                       {"program_binding_id", Str("sha256:binding")},
                                       {"program_revision", Str("sha256:program")},
                                       {"retained_bundle_id", Str("sha256:bundle")},
                                       {"scenario_id", Str("demo_cell")},
                                       {"content_digest", Str("sha256:content")}})},
      {"availability",
       CanonicalValue(Object{{"schema_version", Str("manyforge.node_execution_availability.v2")},
                             {"environment_digest", Str("sha256:environment")},
                             {"program_binding_id", Str("sha256:binding")},
                             {"required_node_ids", List({Str("move")})},
                             {"portable_authoring_available", CanonicalValue(true)},
                             {"execution_available", CanonicalValue(false)},
                             {"reason_codes", List({Str("program_runtime_owner_unavailable")})},
                             {"implementations", List({implementation(Str("kernel_operations"), false),
                                                       implementation(Null(), true)})}})}});
  EXPECT_EQ(AnswerJson(rig.Answer(client, "node_availability", Request("node_availability"), answer),
                       "P1NodeAvailability"),
            Json(answer));
  // An answer the schema has no form for (a source without its members).
  Object unknown = answer.as_object();
  test_fixtures::ReplaceFixtureMember(unknown, "source", CanonicalValue(Object{}));
  rig.commands.on_command = [&rig, &unknown](const OperatorCommand &command) {
    rig.port.Answered(command.reply_id, CanonicalValue(unknown));
  };
  EXPECT_EQ(rig.ErrorCode(client, "node_availability", Request("node_availability")),
            "program_runner_response_invalid");
}

TEST(ProgramCommandPort, ANodeCorrectionPreviewIsTodaysAnswer) {
  Rig rig;
  const int client = rig.Greet();
  Object preview{{"schema_version", Str("manyforge.program_node_correction_preview_intent.v3")},
                 {"request_key", Str(kKey)},
                 {"program_run_id", Num(7)},
                 {"run_revision", Num(3)},
                 {"program_revision", Str("sha256:program")},
                 {"program_binding_id", Str("sha256:binding")},
                 {"retained_bundle_id", Str("sha256:bundle")},
                 {"graph_revision", Str("sha256:graph")},
                 {"node_instance_id", Str("move_a")},
                 {"node_attempt_id", Num(2)},
                 {"node_id", Str("motion.move_l")},
                 {"proposed_paths", List({Str("speed_scale")})},
                 {"parameters_digest", Str("sha256:parameters")},
                 {"target", CanonicalValue(Object{{"component_id", Str("arm")}, {"command_target_id", Str("main")}})},
                 {"unavailable_reason", Null()},
                 {"operation", Null()}};
  const CanonicalValue request = Request("preview_node_correction");
  EXPECT_EQ(AnswerJson(rig.Preview(client, request, PreviewReply(CanonicalValue(preview), std::nullopt)),
                       "P1NodeCorrectionPreview"),
            Json(CanonicalValue(preview)));
  // No preview now: no target, the reason.
  test_fixtures::ReplaceFixtureMember(preview, "node_id", Null());
  test_fixtures::ReplaceFixtureMember(preview, "parameters_digest", Null());
  test_fixtures::ReplaceFixtureMember(preview, "target", Null());
  test_fixtures::ReplaceFixtureMember(
      preview, "unavailable_reason",
      CanonicalValue(Object{{"error", CanonicalValue(Object{{"code", Str("execution_owner_unavailable")},
                                                            {"details", CanonicalValue(Object{})},
                                                            {"producer", Str("program_runner")}})}}));
  EXPECT_EQ(AnswerJson(rig.Preview(client, request, PreviewReply(CanonicalValue(preview), std::nullopt)),
                       "P1NodeCorrectionPreview"),
            Json(CanonicalValue(preview)));
}

// OD-470 (bl) 137: the typed OperationIntent. Today's JSON of each payload and
// union arm (the view's form) goes through P1's `prepare_manual_handover`
// into the typed intent, and comes back out unchanged as the L1
// `read_manual_handover` member and in the node correction preview's answer.
namespace operation_intents {
CanonicalValue Obj(Object members) { return CanonicalValue(std::move(members)); }
CanonicalValue Flag(const bool value) { return CanonicalValue(value); }
CanonicalValue Target() { return Obj({{"component_id", Str("arm")}, {"command_target_id", Str("main")}}); }
CanonicalValue Frame(std::string frame) { return Obj({{"component_id", Str("arm")}, {"frame_id", Str(std::move(frame))}}); }
CanonicalValue Pose(const double x) {
  return Obj({{"orientation", Obj({{"w", Num(1)}, {"x", Num(0)}, {"y", Num(0)}, {"z", Num(0)}})},
              {"position_m", Obj({{"x_m", Num(x)}, {"y_m", Num(-0.1)}, {"z_m", Num(0.2)}})}});
}
/// `base` with `changes` replacing or adding members.
CanonicalValue With(Object base, const Object &changes) {
  for (const auto &[name, value] : changes) {
    bool replaced = false;
    for (auto &[member, kept] : base)
      if (member == name) {
        kept = value;
        replaced = true;
      }
    if (!replaced)
      base.emplace_back(name, value);
  }
  return Obj(std::move(base));
}
/// A motion payload with `changes` replacing or adding members.
CanonicalValue Motion(const Object &changes) {
  return With({{"kind", Str("motion")},
               {"move_id", Str(kKey)},
               {"base_frame", Frame("base")},
               {"tcp_endpoint", Obj({{"kind", Str("current")}})},
               {"tolerances", Obj({{"joint_position_tol_rad", Num(0.01)},
                                   {"translation_tol_m", Num(0.001)},
                                   {"rotation_tol_rad", Num(0.02)}})},
               {"speed_profile", Obj({{"velocity_scale", Num(0.5)},
                                      {"acceleration_scale", Num(0.25)},
                                      {"max_tcp_linear_speed_mps", Null()}})},
               {"timeouts", Obj({{"planning_timeout_s", Num(5)}, {"execution_timeout_s", Num(30)}})},
               {"cache_mode", Str("disable")},
               {"target_mode", Str("absolute")},
               {"target_reference", Null()},
               {"offset_reference", Null()},
               {"motion_interrupt_scopes", List({})},
               {"motion", Obj({{"kind", Str("joint_goal")},
                               {"joint_names", List({Str("j1"), Str("j2")})},
                               {"positions_rad", List({Num(0.1), Num(-0.2)})}})},
               {"collision_rules", List({})},
               {"per_joint_dynamics_limits", Obj({})},
               {"runtime_object_bindings", List({})}},
              changes);
}
/// One intent of one participant, with `changes`.
CanonicalValue Intent(CanonicalValue participant, const Object &changes) {
  return With({{"request_context", Obj({{"request_key", Str(kKey)}, {"source_label", Str("manyforge_behavior")}})},
               {"program_revision", Str("sha256:program")},
               {"program_binding_id", Str("sha256:binding")},
               {"program_run_id", Null()},
               {"expected_graph_revision", Str("sha256:graph")},
               {"expected_retained_bundle_id", Str("sha256:bundle")},
               {"expected_scene_revision", Null()},
               {"participants", List({std::move(participant)})}},
              changes);
}
CanonicalValue Participant(CanonicalValue payload, const Object &changes = {}) {
  return With({{"target", Target()},
               {"required_capability_id", Str("execution.trajectory.execute")},
               {"action_span", Null()},
               {"payload", std::move(payload)}},
              changes);
}
/// Every payload kind and union arm, each in today's JSON form.
std::vector<CanonicalValue> All() {
  const CanonicalValue rich = Motion(
      {{"tcp_endpoint", Obj({{"kind", Str("entry")}, {"target", Target()}, {"frame", Frame("tcp")}})},
       {"speed_profile", Obj({{"velocity_scale", Num(0.5)},
                              {"acceleration_scale", Num(0.25)},
                              {"max_tcp_linear_speed_mps", Num(0.2)}})},
       {"cache_mode", Str("default")},
       {"planner", Obj({{"search", Str("rrt_connect")},
                        {"optimize", Str("best_of_n")},
                        {"n", Num(4)},
                        {"collision_check_step_rad", Num(0.05)},
                        {"max_nodes", Str("9007199254740993")}})},
       {"target_reference", Obj({{"type", Str("pose")}, {"pose", Pose(0.3)}})},
       {"offset_reference", Obj({{"type", Str("component_frame")}, {"frame", Frame("tool")}})},
       {"goal_frame_reference", Obj({{"type", Str("scene_resource")}, {"scene_resource_id", Str("table")}})},
       {"motion", Obj({{"kind", Str("pose_goal")},
                       {"goal", Pose(0.4)},
                       {"max_translation_step_m", Num(0.005)},
                       {"motion_type", Str("linear")},
                       {"speed_mode", Str("time_optimal")}})},
       {"collision_rules",
        List({Obj({{"rule_id", Str("r1")},
                   {"a", List({Obj({{"kind", Str("component")}, {"component_id", Str("arm")}}),
                               Obj({{"kind", Str("link")}, {"component_id", Str("arm")}, {"link", Str("link6")}})})},
                   {"b", List({Obj({{"kind", Str("scene_objects")}}),
                               Obj({{"kind", Str("attached_object")},
                                    {"component_id", Str("gripper")},
                                    {"collision_body_role_id", Str("finger")}})})},
                   {"clearance_m", Num(0.01)}}),
              Obj({{"rule_id", Str("r2")},
                   {"a", List({Obj({{"kind", Str("collision_body")},
                                    {"component_id", Str("arm")},
                                    {"collision_body_id", Str("b")}})})},
                   {"b", List({Obj({{"kind", Str("model_group")}, {"component_id", Str("arm")}, {"group", Str("g")}}),
                               Obj({{"kind", Str("scene_object")}, {"scene_resource_id", Str("box")}}),
                               Obj({{"kind", Str("active_tcp_contact_bodies")}})})},
                   {"contact", Obj({{"max_penetration_m", Num(0.002)},
                                    {"spring_group", Obj({{"component_id", Str("arm")},
                                                          {"element_id", Str("spring")},
                                                          {"axis", List({Num(0), Num(0), Num(1)})}})}})}}),
              Obj({{"rule_id", Str("r3")},
                   {"release", Obj({{"release_evidence_mode", Str("binary_contact")},
                                    {"enforce_max_start_penetration", Flag(true)},
                                    {"max_start_penetration_m", Num(0.003)},
                                    {"release_tolerance_m", Num(0.001)},
                                    {"min_release_progress_m", Num(0.004)},
                                    {"require_separation_by_end", Flag(false)},
                                    {"require_strictly_decreasing_penetration", Flag(true)},
                                    {"allow_recontact", Flag(false)}})}})})},
       {"per_joint_dynamics_limits", Obj({{"joint1", Obj({{"max_velocity_rad_s", Num(1.5)},
                                                          {"max_acceleration_rad_s2", Null()},
                                                          {"max_jerk_rad_s3", Num(30)}})}})},
       {"runtime_object_bindings",
        List({Obj({{"runtime_object_id", Str("part")}, {"scene_resource_id", Str("box")}})})}});
  const CanonicalValue path = Motion(
      {{"target_mode", Str("relative")},
       {"target_reference", Obj({{"type", Str("cell_frame")}})},
       {"motion", Obj({{"kind", Str("cartesian_path")},
                       {"waypoints", List({Pose(0.3), Pose(0.35)})},
                       {"max_translation_step_m", Num(0.005)},
                       {"max_rotation_step_rad", Num(0.05)},
                       {"max_angular_speed_rad_s", Num(1)},
                       {"max_linear_acceleration_mps2", Num(2)},
                       {"max_angular_acceleration_rad_s2", Num(3)},
                       {"fallback_policy", Str("allow_joint_space_fallback")},
                       {"blend_radii_m", List({Num(0), Num(0.01)})}})}});
  const CanonicalValue joint = Motion(
      {{"target_reference",
        Obj({{"type", Str("component_body")},
             {"body", Obj({{"component_id", Str("arm")}, {"collision_body_id", Str("link6")}})}})},
       {"offset_reference", Obj({{"type", Str("runtime_object")}, {"runtime_object_id", Str("part")}})}});
  const auto gripper = [](CanonicalValue position, CanonicalValue effort, CanonicalValue::Array options) {
    return Obj({{"kind", Str("capability_command")},
                {"command_schema_id", Str("gripper.position")},
                {"command_schema_revision", Str("1")},
                {"command_value", Obj({{"kind", Str("gripper_position")},
                                       {"position", std::move(position)},
                                       {"max_effort", std::move(effort)}})},
                {"completion_timeout_s", Num(3)},
                {"caller_options", List(std::move(options))}});
  };
  const CanonicalValue span = Obj({{"action_source", Str("program_node")},
                                   {"action_span_id", Str("span-1")},
                                   {"program_run_id", Num(7)},
                                   {"node_instance_id", Str("move_a")},
                                   {"node_attempt_id", Str("2")},
                                   {"parent_node_attempt_id", Null()}});
  return {
      Intent(Participant(rich, {{"action_span", span},
                                {"execution_scope", Obj({{"node_attempt_id", Num(2)},
                                                         {"node_instance_id", Str("move_a")}})}}),
             {{"program_run_id", Num(7)},
              {"expected_scene_revision",
               Obj({{"content_hash", Str("sha256:scene")}, {"revision_id", Num(3)}, {"scene_id", Str("cell")}})},
              {"manual_handover", Obj({{"program_run_id", Num(7)},
                                       {"claim_generation", Num(5)},
                                       {"hold_revision", Num(4)}})}}),
      Intent(Participant(path), {}),
      Intent(Participant(joint), {}),
      Intent(Participant(gripper(Obj({{"kind", Str("linear_m")}, {"value_m", Num(0.04)}}),
                                 Obj({{"kind", Str("angular_newton_meter")}, {"value_nm", Num(2.5)}}),
                                 {Obj({{"option_id", Str("wait")}, {"value_bool", Flag(true)}}),
                                  Obj({{"option_id", Str("speed")}, {"value_s", Num(0.5)}})})),
             {}),
      Intent(Participant(gripper(Obj({{"kind", Str("angular_rad")}, {"value_rad", Num(1.2)}}),
                                 Obj({{"kind", Str("linear_newton")}, {"value_n", Num(20)}}), {})),
             {}),
      Intent(Participant(gripper(Obj({{"kind", Str("linear_m")}, {"value_m", Num(0)}}), Null(), {})), {}),
      Intent(Participant(Obj({{"kind", Str("set_tcp")},
                              {"tcp", Obj({{"kind", Str("default_of_target")}, {"target", Target()}})}})),
             {}),
  };
}
/// The node correction preview naming `operation`.
CanonicalValue Preview(CanonicalValue operation) {
  return Obj({{"schema_version", Str("manyforge.program_node_correction_preview_intent.v3")},
              {"request_key", Str(kKey)},
              {"program_run_id", Num(7)},
              {"run_revision", Num(3)},
              {"program_revision", Str("sha256:program")},
              {"program_binding_id", Str("sha256:binding")},
              {"retained_bundle_id", Str("sha256:bundle")},
              {"graph_revision", Str("sha256:graph")},
              {"node_instance_id", Str("move_a")},
              {"node_attempt_id", Num(2)},
              {"node_id", Str("motion.move_to_pose")},
              {"proposed_paths", List({Str("velocity_scale")})},
              {"parameters_digest", Str("sha256:parameters")},
              {"target", Target()},
              {"unavailable_reason", Null()},
              {"operation", std::move(operation)}});
}
}  // namespace operation_intents

TEST(ProgramCommandPort, AnOperationIntentIsTypedFromP1AndLeavesAsTodaysJson) {
  namespace oi = operation_intents;
  Rig rig;
  const int client = rig.Greet();
  const std::vector<CanonicalValue> intents = oi::All();
  for (std::size_t i = 0U; i < intents.size(); ++i) {
    SCOPED_TRACE(i);
    const CanonicalValue &json = intents[i];
    const CanonicalValue request(Object{{"program_run_id", Num(7)},
                                        {"body", oi::Obj({{"request_key", Str(kKey)},
                                                          {"source_label", Str("operator")},
                                                          {"program_run_id", Num(7)},
                                                          {"reason", Str("operator takes the tool")},
                                                          {"expected_run_revision", Num(3)},
                                                          {"operation", json}})}});
    const std::vector<std::uint8_t> bytes =
        P1RequestBytes(P1CommandOf("prepare_manual_handover"), request, 1U, 1U);
    flatbuffers::Verifier verifier(bytes.data(), bytes.size());
    ASSERT_TRUE(link::VerifyP1RequestBuffer(verifier));
    const link::P1RequestFrame *frame = link::GetP1Request(bytes.data())->message_as_request();
    // Today's JSON of the operation, as the view read it from P1.
    const auto *table = static_cast<const link::P1ManualHandoverRequest *>(frame->request());
    const CanonicalValue today = jv::ToJson(reinterpret_cast<const flatbuffers::Table *>(table->body()->operation()),
                                            jv::TableIndex("OperationIntent"));
    EXPECT_EQ(Json(today), Json(json));
    // The production writer (OD-470 (bj) 130, L2 D6): the typed operation's
    // canonical JSON bytes are today's, byte for byte (the bytes the host's
    // intent_digest = sha256(canonical_json(operation)) is computed over).
    EXPECT_EQ(link::schema_json::CanonicalJsonOf(table->body()->operation(), "OperationIntent"),
              content_identity::canonical_json(json));
    auto decoded = DecodeOperatorCommand(frame->request_type(), frame->request());
    ASSERT_TRUE(std::holds_alternative<OperatorCommand>(decoded));
    const auto &handover = std::get<ManualHandoverRequest>(std::get<OperatorCommand>(decoded).request);
    // L1 `read_manual_handover`'s `operation` member.
    EXPECT_EQ(Json(OperationJson(handover.operation)), Json(today));
    // The node correction preview's answer, its typed operation's views
    // filled from the typed intent: today's JSON, and the production
    // writer's bytes of the encoded operation are the typed intent's.
    const CanonicalValue preview = oi::Preview(json);
    const link::P1ReplyFrame *answer =
        rig.Preview(client, Request("preview_node_correction"), PreviewReply(preview, handover.operation));
    EXPECT_EQ(AnswerJson(answer, "P1NodeCorrectionPreview"), Json(preview));
    ASSERT_NE(answer, nullptr);
    const auto *previewed = static_cast<const link::P1NodeCorrectionPreview *>(answer->value());
    ASSERT_NE(previewed, nullptr);
    EXPECT_EQ(link::schema_json::CanonicalJsonOf(previewed->operation(), "OperationIntent"),
              content_identity::canonical_json(OperationJson(handover.operation)));
  }

  // The typed members, field by field (the first intent).
  const CanonicalValue request(Object{{"program_run_id", Num(7)},
                                      {"body", oi::Obj({{"request_key", Str(kKey)},
                                                        {"source_label", Str("operator")},
                                                        {"program_run_id", Num(7)},
                                                        {"reason", Null()},
                                                        {"expected_run_revision", Num(3)},
                                                        {"operation", intents.front()}})}});
  auto decoded = test::DecodeP1("prepare_manual_handover", request);
  ASSERT_TRUE(std::holds_alternative<OperatorCommand>(decoded));
  const auto &op = std::get<ManualHandoverRequest>(std::get<OperatorCommand>(decoded).request).operation;
  EXPECT_EQ(op.request_context.request_key, kKey);
  EXPECT_EQ(op.request_context.source_label, "manyforge_behavior");
  EXPECT_EQ(op.program_run_id, std::optional<std::uint64_t>(7U));
  ASSERT_TRUE(op.expected_scene_revision.has_value());
  EXPECT_EQ(op.expected_scene_revision->revision_id, 3U);
  ASSERT_TRUE(op.manual_handover.has_value());
  EXPECT_TRUE(*op.manual_handover == (intent::ManualProgramHandoverContext{7U, 5U, 4U}));
  ASSERT_EQ(op.participants.size(), 1U);
  const intent::OperationIntentParticipant &participant = op.participants.front();
  ASSERT_TRUE(participant.action_span.has_value());
  EXPECT_EQ(participant.action_span->action_source, link::ActionSource::program_node);
  EXPECT_EQ(participant.action_span->node_attempt_id, std::optional<std::string>("2"));
  EXPECT_FALSE(participant.action_span->parent_node_attempt_id.has_value());
  EXPECT_TRUE(participant.execution_scope == (intent::NodeAddress{2U, "move_a"}));
  const auto &motion = std::get<intent::MotionPayload>(participant.payload);
  EXPECT_EQ(motion.cache_mode, link::MotionCacheMode::default_);
  EXPECT_TRUE(std::get<intent::TcpEntrySelector>(motion.tcp_endpoint).frame == (intent::FrameReference{"arm", "tcp"}));
  ASSERT_TRUE(motion.planner.has_value());
  EXPECT_EQ(motion.planner->max_nodes, std::optional<std::uint64_t>(9007199254740993U));
  EXPECT_EQ(motion.planner->search, std::optional<link::PlannerSearch>(link::PlannerSearch::rrt_connect));
  EXPECT_TRUE(std::holds_alternative<intent::PoseReference>(*motion.target_reference));
  EXPECT_TRUE(std::holds_alternative<intent::SceneResourceReference>(*motion.goal_frame_reference));
  const auto &goal = std::get<intent::PoseGoal>(motion.motion);
  EXPECT_EQ(goal.goal.position_m.x_m, 0.4);
  EXPECT_EQ(goal.motion_type, std::optional<link::PoseMotionType>(link::PoseMotionType::linear));
  EXPECT_FALSE(goal.max_angular_speed_rad_s.has_value());
  ASSERT_EQ(motion.collision_rules.size(), 3U);
  EXPECT_EQ(motion.collision_rules[0].clearance_m, std::optional<double>(0.01));
  EXPECT_TRUE(motion.collision_rules[0].b->at(1) ==
              intent::CollisionRuleSelection(intent::CollisionRuleAttachedObjectSelection{"gripper", "finger"}));
  EXPECT_EQ(motion.collision_rules[1].contact->spring_group->axis, (std::vector<double>{0.0, 0.0, 1.0}));
  EXPECT_EQ(motion.collision_rules[2].release->release_evidence_mode, link::ContactReleaseEvidenceMode::binary_contact);
  ASSERT_EQ(motion.per_joint_dynamics_limits.size(), 1U);
  EXPECT_EQ(motion.per_joint_dynamics_limits[0].joint_name, "joint1");
  EXPECT_FALSE(motion.per_joint_dynamics_limits[0].limit.max_acceleration_rad_s2.has_value());  // OD-470 (bm) 141 (B)
  EXPECT_TRUE(motion.runtime_object_bindings.at(0) == (intent::RuntimeObjectBinding{"part", "box"}));
}

TEST(ProgramCommandPort, CandidateValueCapacityIsTodaysAnswer) {
  Rig rig;
  const int client = rig.Greet();
  const CanonicalValue request(Object{{"persistent_keys", List({Str("label")})}});
  const CanonicalValue none(Object{{"excess", Null()}});
  EXPECT_EQ(AnswerJson(rig.Answer(client, "candidate_value_capacity", request, none), "P1CandidateCapacity"),
            Json(none));
  const CanonicalValue excess(Object{
      {"excess", CanonicalValue(Object{{"code", Str("program_value_capacity_exceeded")},
                                       {"problem", Str("stored_value_exceeds_capacity")},
                                       {"values", List({CanonicalValue(Object{{"capacity", Num(64)},
                                                                              {"key", Str("label")},
                                                                              {"limit", Str("text_bytes")},
                                                                              {"size", Num(70)}})})}})}});
  EXPECT_EQ(AnswerJson(rig.Answer(client, "candidate_value_capacity", request, excess), "P1CandidateCapacity"),
            Json(excess));
}

TEST(ProgramCommandPort, TheValueReadsAreTheCycleOwnersValues) {
  Rig rig;
  const int client = rig.Greet();
  const auto key = [](const std::string &name, const std::string &type, const CanonicalValue &value) {
    return CanonicalValue(
        Object{{"key", Str(name)}, {"type", Str(type)}, {"value_state", Str("value")}, {"value", value}});
  };
  const CanonicalValue frame(Object{{"component_id", Str("arm")}, {"frame_id", Str("tool0")}});
  const CanonicalValue blackboard(Object{
      {"schema_version", Str("manyforge.program_runtime_blackboard_values.v1")},
      {"owner_id", Str("program-runner")},
      {"program_run_id", Num(3)},
      {"run_revision", Num(2)},
      {"node_status_revision", Num(2)},
      {"keys",
       List({key("flag", "bool", CanonicalValue(true)), key("count", "int64", Num(3)),
             key("ratio", "float64", Num(0.5)), key("label", "string", Str("box")),
             key("names", "string_list", List({Str("a"), Str("b")})),
             key("pose", "stored_pose",
                 CanonicalValue(Object{
                     {"frame_ref", CanonicalValue(Object{{"kind", Str("target_frame")}, {"frame", frame}})},
                     {"position_m", List({Num(0.1), Num(0.2), Num(0.3)})},
                     {"orientation", CanonicalValue(Object{{"rpy_deg", List({Num(0), Num(0), Num(90)})}})}})),
             key("place", "stored_pose",
                 CanonicalValue(Object{{"frame_ref", CanonicalValue(Object{{"kind", Str("cell_frame")}})},
                                       {"position_m", List({Num(0.5), Num(0.0), Num(0.25)})},
                                       {"orientation", CanonicalValue(Object{{"xyzw", List({Num(0), Num(0),
                                                                                             Num(0), Num(1)})}})}})),
             key("tcp", "tcp_entry",
                 CanonicalValue(Object{{"target", CanonicalValue(Object{{"component_id", Str("arm")},
                                                                         {"command_target_id", Str("main")}})},
                                       {"frame", frame}})),
             CanonicalValue(Object{{"key", Str("unset")}, {"type", Str("string")}, {"value_state", Str("no_value")}})})}});
  const auto edit = [](const std::string &action, const CanonicalValue &reason, const CanonicalValue &error) {
    return CanonicalValue(Object{{"action", Str(action)},
                                 {"application_start_id", Str(std::string(kStart))},
                                 {"error", error},
                                 {"key", Str("count")},
                                 {"node_attempt_id", Null()},
                                 {"node_instance_id", Null()},
                                 {"program_run_id", Num(3)},
                                 {"project_path", Str("/projects/demo")},
                                 {"reason", reason},
                                 {"request_key", Str(kKey)},
                                 {"sequence", Num(5)},
                                 {"source_label", Str("composer")}});
  };
  const CanonicalValue persistent(Object{
      {"schema_version", Str("manyforge.persistent_key_values.v3")},
      {"scenario_id", Str("demo_cell")},
      {"project_path", Str("/projects/demo")},
      {"program_revision", Str("sha256:program")},
      {"program_run_id", Null()},
      {"sequence", Num(5)},
      {"keys", List({CanonicalValue(Object{{"key", Str("count")},
                                           {"type", Str("int64")},
                                           {"access", Str("read_write")},
                                           {"has_initial", CanonicalValue(true)},
                                           {"initial", Num(1)},
                                           {"stored", CanonicalValue(true)},
                                           {"value", Num(4)},
                                           {"sequence", Num(5)}}),
                     CanonicalValue(Object{{"key", Str("label")},
                                           {"type", Str("string")},
                                           {"access", Str("write")},
                                           {"has_initial", CanonicalValue(false)},
                                           {"initial", Null()},
                                           {"stored", CanonicalValue(false)},
                                           {"value", Null()},
                                           {"sequence", Null()}})})},
      {"edits", List({edit("set", Null(), Null()),
                      edit("dropped", Str("value_invalid"),
                           CanonicalValue(Object{{"code", Str("persistent_key_value_invalid")},
                                                 {"reason", Str("restored_not_persistent")},
                                                 {"details", CanonicalValue(Object{})},
                                                 {"producer", Str("")}}))})}});
  rig.values = Object{{"persistent_register_configured", CanonicalValue(true)},
                      {"runtime_blackboard", blackboard},
                      {"persistent_values", persistent}};
  EXPECT_EQ(AnswerJson(rig.Call(client, "read_runtime_blackboard", CanonicalValue(Object{{"program_run_id", Num(3)}})),
                       "P1RuntimeBlackboardValues"),
            Json(blackboard));
  EXPECT_EQ(AnswerJson(rig.Call(client, "read_persistent_values", CanonicalValue(Object{})), "P1PersistentValues"),
            Json(persistent));
  // A value state the schema has no value for: today's refusal.
  Object unknown = blackboard.as_object();
  test_fixtures::ReplaceFixtureMember(
      unknown, "keys",
      List({CanonicalValue(Object{{"key", Str("k")}, {"type", Str("string")}, {"value_state", Str("stale")}})}));
  rig.values = Object{{"persistent_register_configured", CanonicalValue(true)},
                      {"runtime_blackboard", CanonicalValue(unknown)},
                      {"persistent_values", Null()}};
  EXPECT_EQ(rig.ErrorCode(client, "read_runtime_blackboard", CanonicalValue(Object{{"program_run_id", Num(3)}})),
            "program_runner_response_invalid");
}

TEST(ProgramCommandPort, HealthAndDiagnosticHealthKeepTheRunnersMembers) {
  Rig rig;
  const int client = rig.Greet();
  const auto *reply = rig.Call(client, "diagnostic_health", CanonicalValue(Object{}));
  ASSERT_NE(reply, nullptr);
  ASSERT_EQ(reply->value_type(), P1Answer::diagnostic_health);
  const link::P1DiagnosticHealth *diagnostic = reply->value_as_diagnostic_health();
  EXPECT_EQ(diagnostic->records()->lost_count()->str(), "2");
  EXPECT_TRUE(diagnostic->records()->delivery_failed());
  EXPECT_EQ(diagnostic->records()->capacity(), 16U);
  EXPECT_EQ(diagnostic->node_attempts()->delivery()->sent_count()->str(), "3");
  EXPECT_EQ(diagnostic->node_attempts()->delivery()->capacity(), 512U);
}

TEST(ProgramCommandPort, TheManagersStatusReadsAreRefusedAndTheConnectionStays) {
  Rig rig;
  const int client = rig.Greet();
  EXPECT_EQ(rig.ErrorCode(client, "cycle_status", CanonicalValue(Object{})), "program_engine_request_invalid");
  EXPECT_EQ(rig.ErrorCode(client, "read_run", CanonicalValue(Object{{"program_run_id", Num(3)}})),
            "program_engine_request_invalid");
  EXPECT_TRUE(rig.commands.taken.empty());
  const auto *health = rig.Call(client, "health", CanonicalValue(Object{}));
  ASSERT_NE(health, nullptr);
  EXPECT_TRUE(health->ok());
}

TEST(ProgramCommandPort, ValueReadsAnswerFreshFromTheCycleOwnersValues) {
  Rig rig;
  const int client = rig.Greet();
  EXPECT_EQ(rig.ErrorCode(client, "read_persistent_values", CanonicalValue(Object{})),
            "persistent_key_register_unavailable");
  EXPECT_EQ(rig.ErrorCode(client, "read_runtime_blackboard", CanonicalValue(Object{{"program_run_id", Num(3)}})),
            "program_run_not_found");
  rig.values = Object{{"persistent_register_configured", CanonicalValue(true)},
                      {"runtime_blackboard",
                       CanonicalValue(Object{{"schema_version", Str("manyforge.program_runtime_blackboard_values.v1")},
                                             {"owner_id", Str("program-runner")},
                                             {"program_run_id", Num(3)},
                                             {"run_revision", Num(2)},
                                             {"node_status_revision", Num(2)},
                                             {"keys", CanonicalValue(CanonicalValue::Array{})}})},
                      {"persistent_values", CanonicalValue()}};
  EXPECT_EQ(rig.ErrorCode(client, "read_persistent_values", CanonicalValue(Object{})),
            "persistent_key_activation_unavailable");
  const auto *reply = rig.Call(client, "read_runtime_blackboard", CanonicalValue(Object{{"program_run_id", Num(3)}}));
  ASSERT_NE(reply, nullptr);
  ASSERT_EQ(reply->value_type(), P1Answer::runtime_blackboard_values);
  EXPECT_EQ(reply->value_as_runtime_blackboard_values()->program_run_id(), 3U);
  EXPECT_EQ(reply->value_as_runtime_blackboard_values()->run_revision(), 2U);
  EXPECT_EQ(rig.ErrorCode(client, "read_runtime_blackboard", CanonicalValue(Object{{"program_run_id", Num(4)}})),
            "program_run_not_found");
  EXPECT_TRUE(rig.commands.taken.empty());
}

// ---------------------------------------------------------------------------
// Strict decoding and link faults.
// ---------------------------------------------------------------------------

TEST(ProgramCommandPort, AFrameThatDoesNotVerifyIsAnErrorFrameAndTheClose) {
  Rig rig;
  const int client = rig.Greet();
  const std::string garbage = "MFP1 is not a FlatBuffers message";
  ASSERT_EQ(manyforge::private_stream::SendPacket(client, manyforge::private_stream::kLastPacket, garbage,
                                                  MSG_NOSIGNAL),
            static_cast<ssize_t>(garbage.size() + 1U));
  rig.Pump();
  ASSERT_EQ(rig.Receive(client), Rig::Got::kMessage);
  ASSERT_NE(rig.Message().message_as_error(), nullptr);
  EXPECT_EQ(rig.Message().message_as_error()->error()->code()->str(), "program_engine_request_invalid");
  EXPECT_EQ(rig.Receive(client), Rig::Got::kEnd);
  EXPECT_TRUE(rig.commands.taken.empty());
}

TEST(ProgramCommandPort, ARequestWithoutItsIdIsAnErrorFrameAndTheClose) {
  Rig rig;
  const int client = rig.Greet();
  flatbuffers::FlatBufferBuilder fbb;
  const auto members = link::CreateP1NoMembers(fbb);
  const auto frame = link::CreateP1RequestFrame(fbb, 0, P1Command::health, members.Union());
  rig.Send(client, Finish(fbb, frame.Union(), link::P1RequestMessage::request));
  rig.Pump();
  ASSERT_EQ(rig.Receive(client), Rig::Got::kMessage);
  ASSERT_NE(rig.Message().message_as_error(), nullptr);
  EXPECT_EQ(rig.Message().message_as_error()->error()->code()->str(), "program_engine_request_invalid");
  EXPECT_EQ(rig.Receive(client), Rig::Got::kEnd);
}

TEST(ProgramCommandPort, AReplyLargerThanTheSendBufferIsKeptAndSentInOrderAsTheManagerReads) {
  // OD-470 (bj) 132.
  Rig rig;
  const int client = rig.Greet();
  rig.AnswerLarge(kLargeReplyBytes);
  const CanonicalValue request = Request("node_availability");
  rig.Send(client, RequestBytes(P1Command::node_availability, request, 9U, 1U));
  rig.Pump();
  // A later reply queues behind it (E5).
  rig.Send(client, RequestBytes(P1Command::health, CanonicalValue(Object{}), 5U, 2U));
  rig.Pump();
  EXPECT_FALSE(rig.Logged("manager_connection_lost"));
  std::vector<std::uint8_t> large;
  ASSERT_FALSE(rig.Gather(client, large));  // the socket took only a part
  bool whole = false;
  for (int round = 0; round < 100000 && !whole; ++round) {
    rig.Pump();  // the engine sends more as the connection is writable
    whole = rig.Gather(client, large);
  }
  ASSERT_TRUE(whole);
  flatbuffers::Verifier verifier(large.data(), large.size());
  ASSERT_TRUE(link::VerifyP1ReplyBuffer(verifier));
  const link::P1ReplyFrame *answered = link::GetP1Reply(large.data())->message_as_reply();
  ASSERT_NE(answered, nullptr);
  EXPECT_EQ(answered->request_id()->generation(), 1U);
  ASSERT_TRUE(answered->ok());
  const auto *availability = answered->value_as_node_availability();
  ASSERT_NE(availability, nullptr);
  EXPECT_EQ(availability->availability()->environment_digest()->size(), kLargeReplyBytes);
  std::vector<std::uint8_t> later;
  whole = false;
  for (int round = 0; round < 100000 && !whole; ++round) {
    rig.Pump();
    whole = rig.Gather(client, later);
  }
  ASSERT_TRUE(whole);
  const link::P1ReplyFrame *health = link::GetP1Reply(later.data())->message_as_reply();
  ASSERT_NE(health, nullptr);
  EXPECT_EQ(health->request_id()->generation(), 2U);
  EXPECT_TRUE(health->ok());
  EXPECT_TRUE(rig.latch.codes.empty());
  // Nothing is kept now: the next reply goes out at once.
  EXPECT_NE(rig.Call(client, "health", CanonicalValue(Object{})), nullptr);
}

TEST(ProgramCommandPort, AManagerThatStopsReadingOverflowsTheKeptRepliesAndIsALinkFault) {
  // OD-470 (bj) 132: kept replies that no longer fit mean the Manager stopped
  // reading.
  Rig rig;
  const int client = rig.Greet();
  rig.AnswerLarge(kLargeReplyBytes);
  const CanonicalValue request = Request("node_availability");
  // The client sends and never reads.
  rig.Send(client, RequestBytes(P1Command::node_availability, request, 9U, 1U));
  rig.Pump();
  EXPECT_FALSE(rig.Logged("manager_connection_lost"));  // kept, not a fault
  for (std::uint64_t generation = 2U; generation < 16U && !rig.Logged("manager_connection_lost"); ++generation) {
    rig.Send(client, RequestBytes(P1Command::node_availability, request, 9U, generation));
    rig.Pump();
  }
  ASSERT_TRUE(rig.Logged("manager_connection_lost"));
  // The Manager link's fault (OD-470 (bd), as decision 99).
  EXPECT_EQ(rig.latch.codes, (std::vector<std::string>{"manager_connection_lost"}));
  // What the socket took stays readable; then the end.
  EXPECT_TRUE(rig.Drain(client));
}

TEST(ProgramCommandPort, ASecondConnectionIsClosedAtOnceAndTheFirstStays) {
  Rig rig;
  const int first = rig.Greet();
  const int second = rig.listener.Connect();
  rig.clients.push_back(second);
  rig.Pump();
  EXPECT_EQ(rig.Receive(second), Rig::Got::kEnd);  // no Hello: closed
  const auto *reply = rig.Call(first, "health", CanonicalValue(Object{}));
  ASSERT_NE(reply, nullptr);
  EXPECT_TRUE(reply->ok());
}

TEST(ProgramCommandPort, AfterTheConnectionEndsTheManagerMayConnectAgain) {
  Rig rig;
  const int first = rig.Greet();
  static_cast<void>(::shutdown(first, SHUT_RDWR));
  rig.Pump();
  EXPECT_TRUE(rig.Logged("manager_connection_lost"));
  const int again = rig.Greet();
  const auto *reply = rig.Call(again, "health", CanonicalValue(Object{}));
  ASSERT_NE(reply, nullptr);
  EXPECT_TRUE(reply->ok());
}

}  // namespace
}  // namespace manyforge::program_engine
