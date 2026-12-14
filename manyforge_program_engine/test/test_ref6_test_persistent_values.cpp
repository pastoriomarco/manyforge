// S2.8 pass 6: remaining reference tests of
// manyforge_program_runner/tests/test_persistent_values.py restored per DX-4278
// (#4 no register configured -> persistent_key_register_unavailable; #6
// stored_pose validated against committed program_frame_facts).

#include "cycle_rig_support.hpp"
#include "p1_request_support.hpp"

#include "manyforge_program_engine/program_command_port.hpp"
#include "manyforge_program_engine/run_starter.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/p1_generated.h>
#include <manyforge_link_schema/p1_reply_generated.h>
#include <manyforge_private_stream/packet_framing.hpp>

#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <map>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

namespace codes = core::error_codes;

/// P1 (program_command_port.hpp) over a real listening SEQPACKET socket in a
/// private temp directory, its values the given source (as the engine wires
/// CycleOwner::CurrentValues); no sleep. (Before S9b: ProgramCommandIntake
/// over SurfaceState, OD-470 (w).)
class P1Port {
 public:
  P1Port(EventLoop &loop, LogSink &log, ProgramCommandPort::CurrentValues values)
      : loop_(loop),
        port_(socket_.fd, loop, fence_, latch_, sequence_,
              SurfaceFacts{"3f9a00000000002a", [] { return DeliveryHealth{}; }, [] { return DeliveryHealth{}; }},
              std::move(values), log) {}
  ~P1Port() {
    if (client_ >= 0)
      static_cast<void>(::close(client_));
  }
  P1Port(const P1Port &) = delete;
  P1Port &operator=(const P1Port &) = delete;

  /// Connects and greets as the Manager (the engine's Hello taken).
  void Greet() {
    client_ = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    const sockaddr_un address = socket_.Address();
    ASSERT_EQ(::connect(client_, reinterpret_cast<const sockaddr *>(&address), sizeof(address)), 0);
    Pump();
    ASSERT_TRUE(Receive());
    ASSERT_NE(link::GetP1Reply(inbox_.data())->message_as_hello(), nullptr);
    flatbuffers::FlatBufferBuilder fbb;
    const auto start = fbb.CreateString("3f9a00000000002a");
    const auto hello = link::CreateHello(fbb, link::Role::manager, start, link::catalog::kP1RequestSchemaVersion);
    link::FinishP1RequestBuffer(fbb, link::CreateP1Request(fbb, link::P1RequestMessage::hello, hello.Union()));
    Send({fbb.GetBufferPointer(), fbb.GetBufferPointer() + fbb.GetSize()});
  }
  /// One request (today's JSON `request` of `command`) and its reply frame
  /// (null when none came).
  const link::P1ReplyFrame *Call(const std::string &command, const CanonicalValue &request) {
    Send(P1RequestBytes(P1CommandOf(command), request, 1U, ++generation_));
    if (!Receive())
      return nullptr;
    return link::GetP1Reply(inbox_.data())->message_as_reply();
  }

 private:
  class Fence final : public CommandFence {
   public:
    [[nodiscard]] std::optional<TypedError> Refusal() const override { return std::nullopt; }
  };
  class Latch final : public PublicationFaultLatch {
   public:
    std::optional<std::string> LatchPublicationFault(const TypedError &) override { return std::nullopt; }
    bool ClearPublicationFault(std::string_view) override { return false; }
    void LatchLinkFault(LinkId, const TypedError &) override {}
  };
  class Sequence final : public StatusSequence {
   public:
    [[nodiscard]] std::uint64_t last_sent() const noexcept override { return 0U; }
  };

  /// The gateway's bound socket (outlives the port).
  struct Socket {
    Socket() {
      std::string pattern = (std::filesystem::temp_directory_path() / "mf-p1-XXXXXX").string();
      if (::mkdtemp(pattern.data()) == nullptr)
        throw std::runtime_error("mkdtemp failed");
      directory = pattern;
      path = directory + "/program-command.sock";
      fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
      const sockaddr_un address = Address();
      if (fd < 0 || ::bind(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0 ||
          ::listen(fd, 8) != 0)
        throw std::runtime_error(std::string("listen failed: ") + std::strerror(errno));
    }
    ~Socket() {
      static_cast<void>(::close(fd));
      static_cast<void>(::unlink(path.c_str()));
      static_cast<void>(::rmdir(directory.c_str()));
    }
    Socket(const Socket &) = delete;
    Socket &operator=(const Socket &) = delete;
    [[nodiscard]] sockaddr_un Address() const {
      sockaddr_un address{};
      address.sun_family = AF_UNIX;
      std::memcpy(address.sun_path, path.c_str(), path.size() + 1U);
      return address;
    }
    std::string directory;
    std::string path;
    int fd{-1};
  };
  /// Serves every ready source of the loop's epoll set until none is ready.
  void Pump() {
    std::array<epoll_event, 8> ready{};
    for (int round = 0; round < 10000; ++round) {
      const int count = ::epoll_wait(loop_.epoll_fd(), ready.data(), static_cast<int>(ready.size()), 0);
      if (count <= 0)
        return;
      for (int i = 0; i < count; ++i) {
        const epoll_event &event = ready[static_cast<std::size_t>(i)];
        auto *source = static_cast<LoopSource *>(event.data.ptr);
        if (source == nullptr)
          continue;
        if ((event.events & ~static_cast<std::uint32_t>(EPOLLOUT)) != 0U)
          source->OnReadable(loop_);
        if ((event.events & EPOLLOUT) != 0U)
          source->OnWritable(loop_);
      }
    }
    ADD_FAILURE() << "the loop's sources did not settle";
  }
  /// `bytes` as one message in one last-marked packet, then served.
  void Send(const std::vector<std::uint8_t> &bytes) {
    std::vector<std::uint8_t> packet{static_cast<std::uint8_t>(private_stream::kLastPacket)};
    packet.insert(packet.end(), bytes.begin(), bytes.end());
    ASSERT_EQ(::send(client_, packet.data(), packet.size(), MSG_NOSIGNAL), static_cast<ssize_t>(packet.size()));
    Pump();
  }
  /// The next whole message (never waits); false when none.
  bool Receive() {
    inbox_.clear();
    std::vector<std::uint8_t> packet(link::catalog::kP1ReplyAnswerBytes / 4U + 1U);
    for (;;) {
      const auto size = ::recv(client_, packet.data(), packet.size(), MSG_DONTWAIT);
      if (size <= 0)
        return false;
      inbox_.insert(inbox_.end(), packet.begin() + 1, packet.begin() + size);
      if (static_cast<char>(packet[0]) != private_stream::kMorePacket)
        break;
    }
    flatbuffers::Verifier verifier(inbox_.data(), inbox_.size());
    EXPECT_TRUE(link::VerifyP1ReplyBuffer(verifier));
    return true;
  }

  EventLoop &loop_;
  Socket socket_;
  Fence fence_;
  Latch latch_;
  Sequence sequence_;
  ProgramCommandPort port_;
  int client_{-1};
  std::uint64_t generation_{0U};
  std::vector<std::uint8_t> inbox_;
};

/// One part of the Applied Program as the engine reads it on L2 (the
/// verified table of `json`, completed to the schema).
void KeepPart(AppliedProgram &applied, const AppliedProgram::Part part, const std::string_view table,
              const CanonicalValue &json) {
  namespace sj = link::schema_json;
  flatbuffers::FlatBufferBuilder builder;
  const int index = sj::TableIndex(table);
  builder.Finish(flatbuffers::Offset<flatbuffers::Table>(
      sj::FromCanonicalValue(builder, index, cycle_rig::Complete(index, json)).o));
  const std::string_view bytes(reinterpret_cast<const char *>(builder.GetBufferPointer()), builder.GetSize());
  applied.Keep(part, bytes, flatbuffers::GetRoot<flatbuffers::Table>(builder.GetBufferPointer()));
}

// KEEP-AS-REFERENCE test_a_runner_without_a_register_refuses_by_name:
// read_persistent_values when no persistent register is configured refuses
// with persistent_key_register_unavailable.
TEST(PersistentValuesRef6, ARunnerWithoutARegisterRefusesByName) {
  CycleRig rig;  // no stored-value register configured
  // P1 answers read_persistent_values from the cycle owner's values, read
  // fresh (OD-470 (w); before: ProgramCommandIntake over SurfaceState).
  P1Port port(rig.engine.loop, rig.engine.log, [&rig] { return rig.owner.CurrentValues(); });
  port.Greet();
  const link::P1ReplyFrame *reply = port.Call("read_persistent_values", CanonicalValue(Object{}));
  ASSERT_NE(reply, nullptr);
  EXPECT_FALSE(reply->ok());
  ASSERT_NE(reply->error(), nullptr);
  EXPECT_EQ(reply->error()->code()->str(), std::string(codes::kPersistentKeyRegisterUnavailable));
}

// KEEP-AS-REFERENCE test_persistent_pose_uses_exact_committed_frame_snapshot:
// set_persistent_value on a stored_pose key checks target_frame against the
// committed program_frame_facts snapshot: unique match succeeds, ambiguous
// refuses with reference_ambiguous, missing refuses with frame_missing,
// mismatched digest refuses with persistent_key_activation_unavailable, and
// null program_frame_facts refuses with persistent_key_program_unavailable.
TEST(PersistentValuesRef6, PersistentPoseUsesExactCommittedFrameSnapshot) {
  const std::string kRecord = "sha256:" + std::string(64U, '1');
  const std::string kRevision = "sha256:" + std::string(64U, 'd');
  const CanonicalValue program = CanonicalValue(Object{
      {"api_version", Text("manyforge.program.v5")},
      {"blackboard",
       CanonicalValue(Object{{"keys",
                              CanonicalValue(CanonicalValue::Array{CanonicalValue(Object{
                                  {"access", Text("read_write")},
                                  {"key", Text("pose")},
                                  {"persistence", Text("persistent")},
                                  {"type", Text("stored_pose")}})})},
                             {"namespaces", CanonicalValue(CanonicalValue::Array{})}})},
      {"catalog", CanonicalValue(Object{{"api_version", Text("manyforge.node_catalog.v4")},
                                        {"content_version", Text("5.2.0")}})},
      {"program_revision", Text(kRevision)},
      {"tree", CanonicalValue(Object{{"children", CanonicalValue(CanonicalValue::Array{})},
                                     {"instance_id", Text("root")},
                                     {"node_id", Text("sequence")},
                                     {"parameters", CanonicalValue(Object{})}})}});

  const std::string kBinding = "sha256:" + std::string(64U, 'b');
  const std::string kBundle = "sha256:" + std::string(64U, 'c');
  const std::string kGraph = "sha256:" + std::string(64U, 'e');
  // The Applied Program as read on L2 (S1.10b: the selection names its
  // artifacts by identity; before S9b one `applied` dict).
  auto make_applied = [&](const std::optional<CanonicalValue> &frame_facts) {
    AppliedProgram applied;
    KeepPart(applied, AppliedProgram::Part::kSelection, "AppliedSelection",
             CanonicalValue(Object{{"program_revision", Text(kRevision)},
                                   {"program_binding_id", Text(kBinding)},
                                   {"retained_bundle_id", Text(kBundle)},
                                   {"graph_revision", Text(kGraph)},
                                   {"project_path", Text("/projects/cell")},
                                   {"scenario_id", Text("cell")},
                                   {"source", CanonicalValue(Object{{"record_digest", Text(kRecord)},
                                                                    {"source_generation", IntegerValue(4)}})}}));
    KeepPart(applied, AppliedProgram::Part::kProgram, "AppliedProgramArtifact",
             CanonicalValue(Object{{"program", program}, {"program_revision", Text(kRevision)}}));
    if (frame_facts.has_value())
      KeepPart(applied, AppliedProgram::Part::kFrameFacts, "ProgramFrameFacts", *frame_facts);
    return applied;
  };
  auto pose = [](const std::string &frame_id) -> CanonicalValue {
    return CanonicalValue(Object{
        {"frame_ref",
         CanonicalValue(Object{{"kind", Text("target_frame")},
                               {"frame", CanonicalValue(Object{{"component_id", Text("arm")},
                                                               {"frame_id", Text(frame_id)}})}})},
        {"position_m", CanonicalValue(CanonicalValue::Array{CanonicalValue(0.0), CanonicalValue(0.0),
                                                            CanonicalValue(0.0)})},
        {"orientation", CanonicalValue(Object{{"xyzw", CanonicalValue(CanonicalValue::Array{
                                                           CanonicalValue(0.0), CanonicalValue(0.0),
                                                           CanonicalValue(0.0), CanonicalValue(1.0)})}})}});
  };

  const CanonicalValue wire_facts = CanonicalValue(Object{
      {"applied_record_digest", Text(kRecord)},
      {"program_binding_id", Text(kBinding)},
      {"program_revision", Text(kRevision)},
      {"retained_bundle_id", Text(kBundle)},
      {"graph_revision", Text(kGraph)},
      {"components", CanonicalValue(CanonicalValue::Array{Text("arm")})},
      {"frames", CanonicalValue(CanonicalValue::Array{
                     CanonicalValue(Object{
                         {"reference", CanonicalValue(Object{{"component_id", Text("arm")},
                                                             {"frame_id", Text("ambiguous")}})},
                         {"match_count", IntegerValue(2)}}),
                     CanonicalValue(Object{
                         {"reference", CanonicalValue(Object{{"component_id", Text("arm")},
                                                             {"frame_id", Text("base")}})},
                         {"match_count", IntegerValue(1)}})})}});

  AppliedProgramValues source;
  const AppliedProgram committed = make_applied(wire_facts);
  auto loaded = source.FromApplied(committed);
  ASSERT_TRUE(std::holds_alternative<AppliedValues>(loaded));
  const AppliedValues &values = std::get<AppliedValues>(loaded);
  const KeyDeclaration *decl = values.activation.program->Find("pose");
  ASSERT_NE(decl, nullptr);

  EXPECT_FALSE(values.check(*decl, pose("base")).has_value());

  const auto ambiguous = values.check(*decl, pose("ambiguous"));
  ASSERT_TRUE(ambiguous.has_value());
  EXPECT_EQ(ambiguous->code(), codes::kPersistentKeyValueInvalid);
  EXPECT_EQ(ambiguous->reason(), std::optional<ErrorReason>(ErrorReason::reference_ambiguous));

  const auto missing = values.check(*decl, pose("missing"));
  ASSERT_TRUE(missing.has_value());
  EXPECT_EQ(missing->code(), codes::kPersistentKeyValueInvalid);
  EXPECT_EQ(missing->reason(), std::optional<ErrorReason>(ErrorReason::frame_missing));

  const CanonicalValue stale_facts = CanonicalValue(Object{
      {"applied_record_digest", Text("sha256:" + std::string(64U, 'f'))},
      {"frames", CanonicalValue(CanonicalValue::Array{})}});
  const AppliedProgram stale_applied = make_applied(stale_facts);
  auto stale = source.FromApplied(stale_applied);
  ASSERT_TRUE(std::holds_alternative<TypedError>(stale));
  EXPECT_EQ(std::get<TypedError>(stale).code(), codes::kPersistentKeyActivationUnavailable);

  const AppliedProgram absent_applied = make_applied(std::nullopt);
  auto absent = source.FromApplied(absent_applied);
  ASSERT_TRUE(std::holds_alternative<TypedError>(absent));
  EXPECT_EQ(std::get<TypedError>(absent).code(), codes::kPersistentKeyProgramUnavailable);
}

}  // namespace
}  // namespace manyforge::program_engine::test
