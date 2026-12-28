// Gateway core: owner link, command tables, attribution and scene commit
// rules, against fake SEQPACKET owners in a private temp run root. No sleeps:
// each fake owner serves one connection on its own thread and the test joins
// it after the client call returned. The reply versions and the Manager reply
// bound are checked against the owners' sources in this checkout.
//
// The host path speaks the execution host's real codec (C13, OD-470 (b),
// (s), (br)): every host reply is written by the host's own writers
// (CellAdmissionReply, RefuseKernel, Ok, FinishExecutionReply of
// manyforge_roboplan, compiled in), and every request is read back through
// the host's verifier bounds and its cell-admission decoder.

#include <gtest/gtest.h>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <fcntl.h>
#include <unistd.h>

#include <chrono>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <string_view>
#include <vector>

#include <flatbuffers/flatbuffers.h>
#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/request_key.hpp>
#include <manyforge_link_schema/execution_command_generated.h>
#include <manyforge_link_schema/execution_reply_generated.h>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/packet_framing.hpp>

#include "cell_admission_command_codec.hpp"
#include "execution_host_typed_values.hpp"
#include "manyforge_headless/gateway_core.hpp"
#include "manyforge_headless/gateway_urgent_link.hpp"

#include <future>
#include <manyforge_link_schema/urgent_control_generated.h>

namespace {

namespace gw = manyforge::headless::gateway;
namespace ci = manyforge::content_identity;
using ci::CanonicalValue;

namespace link = manyforge::link;
namespace sj = manyforge::link::schema_json;
namespace hd = manyforge::roboplan_backend::host_detail;
namespace rd = manyforge::roboplan_backend::detail;
namespace cm = manyforge::component_manager::detail;
namespace mc = manyforge::core;

/// A private run root: a fresh 0700 directory removed at the end.
class RunRoot {
 public:
  RunRoot() {
    const char *base = std::getenv("TMPDIR");
    std::string pattern = std::string(base != nullptr ? base : "/tmp") +
                          "/gateway-core-XXXXXX";
    char *made = ::mkdtemp(pattern.data());
    EXPECT_NE(made, nullptr);
    char resolved[PATH_MAX];
    EXPECT_NE(::realpath(made, resolved), nullptr);
    path_ = resolved;
  }
  ~RunRoot() { std::filesystem::remove_all(path_); }
  [[nodiscard]] const std::filesystem::path &path() const { return path_; }

 private:
  std::filesystem::path path_;
};

/// One listening socket leaf; `Serve` answers one connection on a thread.
class FakeOwner {
 public:
  FakeOwner(const std::filesystem::path &root, const std::string &leaf,
            mode_t mode = 0600, int backlog = 4)
      : framed_(leaf.starts_with("manager-")) {
    listener_ = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const auto path = (root / leaf).string();
    std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
    EXPECT_EQ(::bind(listener_, reinterpret_cast<sockaddr *>(&address),
                     sizeof(address)),
              0);
    EXPECT_EQ(::chmod(path.c_str(), mode), 0);
    EXPECT_EQ(::listen(listener_, backlog), 0);
  }
  ~FakeOwner() {
    if (server_.joinable()) server_.join();
    ::close(listener_);
  }

  /// Accepts one connection, reads the request, then sends `reply` (or
  /// closes without one when nullopt). A Manager reply is a framed message
  /// (packet_framing.hpp: every packet marked, OD-470 (bl) 139), as the
  /// Manager sends it; the execution host's reply is one packet.
  void Serve(std::optional<std::string> reply) {
    server_ = std::thread([this, reply = std::move(reply)] {
      const int connection = ::accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC);
      if (connection < 0) return;
      std::string buffer(2U * 1024U * 1024U, '\0');
      const auto received = ::recv(connection, buffer.data(), buffer.size(), 0);
      if (received > 0) request_.assign(buffer.data(), static_cast<std::size_t>(received));
      if (reply.has_value()) {
        int size = static_cast<int>(reply->size() + 4096U);
        ::setsockopt(connection, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
        if (framed_)
          static_cast<void>(manyforge::private_stream::SendMessage(
              connection, -1, *reply, reply->size() + 1U, std::nullopt));
        else
          ::send(connection, reply->data(), reply->size(), MSG_NOSIGNAL);
      }
      ::close(connection);
    });
  }
  /// The request bytes, after the server thread ended.
  const std::string &Request() {
    if (server_.joinable()) server_.join();
    return request_;
  }

 private:
  bool framed_;
  int listener_{-1};
  std::thread server_;
  std::string request_;
};

gw::Gateway MakeGateway(const RunRoot &root, gw::AttributionTransport transport) {
  return gw::Gateway(gw::GatewayConfig{root.path(), root.path(), transport,
                                       std::chrono::milliseconds(2000)});
}

std::string CodeOf(const std::function<void()> &call) {
  try {
    call();
  } catch (const gw::GatewayError &error) {
    return error.code();
  }
  return "no error";
}

CanonicalValue Parse(const std::string &text) { return ci::parse_canonical_json(text); }

const CanonicalValue *Member(const CanonicalValue &value, std::string_view name) {
  return value.find_object_member(name);
}

// --- the execution host's codec ---------------------------------------------

/// A request frame through the host's verifier (the catalog's bounds and the
/// identifier, execution_host_commands.cpp VerifiedExecutionCommand), or null.
const link::ExecutionCommand *HostVerified(const std::string &frame) {
  flatbuffers::Verifier::Options options;
  options.max_depth = link::catalog::kExecutionCommandVerifierMaxDepth;
  options.max_tables = link::catalog::kExecutionCommandVerifierMaxTables;
  flatbuffers::Verifier verifier(reinterpret_cast<const std::uint8_t *>(frame.data()),
                                 frame.size(), options);
  return link::VerifyExecutionCommandBuffer(verifier) ? link::GetExecutionCommand(frame.data())
                                                      : nullptr;
}

/// A verified request's members as the schema writes them (the union inline).
CanonicalValue RequestView(const std::string &frame) {
  const auto *command = HostVerified(frame);
  EXPECT_NE(command, nullptr);
  if (command == nullptr) return CanonicalValue(CanonicalValue::Object{});
  return sj::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(command),
                              sj::TableIndex("ExecutionCommand"));
}

/// One reply packet as the host finishes it (FinishExecutionReply).
template <class Answer>
std::string HostReply(Answer &&answer) {
  flatbuffers::FlatBufferBuilder fbb;
  const hd::ReplyOutcome outcome = answer(fbb);
  const auto bytes = hd::typed_values::FinishExecutionReply(fbb, outcome);
  return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
}

/// The host's own refusal (producer "kernel").
std::string HostRefusal(std::string code) {
  return HostReply([&](flatbuffers::FlatBufferBuilder &) {
    return hd::RefuseKernel(mc::MakeError(std::move(code)));
  });
}

/// The host's ok:true answer of a member-less rule effect (`set_rule_active`).
std::string HostRuleEffect() {
  return HostReply([](flatbuffers::FlatBufferBuilder &fbb) {
    return hd::Ok(link::Reply::set_rule_active, link::CreateSetRuleActiveReply(fbb));
  });
}

/// The host's cell-admission codec's answer of `command`.
std::string CellAdmissionAnswer(const std::string &command,
                                const cm::KernelCellAdmissionRpcResponse &response) {
  return HostReply([&](flatbuffers::FlatBufferBuilder &fbb) {
    return rd::CellAdmissionReply(fbb, command, response);
  });
}

const CanonicalValue::Object kRuleMembers{{"rule_id", CanonicalValue("rule.1")},
                                          {"active", CanonicalValue(true)}};

TEST(GatewayTables, NamesAreUniqueAndSceneCommitIsSpecial) {
  std::set<std::string_view> names;
  for (const auto &spec : gw::HostCommands()) EXPECT_TRUE(names.insert(spec.name).second) << spec.name;
  for (const auto &spec : gw::ManagerCommands()) EXPECT_TRUE(names.insert(spec.name).second) << spec.name;
  EXPECT_EQ(gw::FindManagerCommand("scene_commit"), nullptr);
  EXPECT_EQ(gw::FindHostCommand("release_halt")->lane, gw::HostLane::kCommand);
  EXPECT_EQ(gw::FindHostCommand("read_stop")->lane, gw::HostLane::kComponent);
  EXPECT_EQ(gw::FindHostCommand("read_planning_job")->lane, gw::HostLane::kComponent);
  EXPECT_EQ(gw::FindHostCommand("cancel_planning_job")->lane, gw::HostLane::kComponent);
  EXPECT_EQ(gw::FindHostCommand("release_planning_job")->lane, gw::HostLane::kComponent);
  // OD-541: every Stop and the speed override go on the urgent link.
  for (const auto *urgent : {"stop", "stop_all", "halt", "cell_stop", "recognized_stop",
                             "stop_program_run", "stop_program_selection",
                             "set_runtime_scale_control"})
    EXPECT_EQ(gw::FindHostCommand(urgent)->lane, gw::HostLane::kUrgent) << urgent;
  EXPECT_TRUE(gw::HostLaneSocketFile(gw::HostLane::kUrgent).empty());
  EXPECT_EQ(gw::FindHostCommand("read_component_model")->lane, gw::HostLane::kComponent);
}

TEST(GatewayOwnerLink, HostCodecRoundTrip) {
  // The request is the host's typed frame of the command (link schema
  // version, no JSON api_version); the host's answer comes back as the JSON
  // the host's own JSON view of the same answer gives.
  RunRoot root;
  const auto gateway = MakeGateway(root, gw::AttributionTransport::kInternal);
  const cm::KernelCellAdmissionRpcResponse admission =
      mc::AuthoringAdmissionDTO{true, mc::AdmissionGeneration{7U}};
  const cm::KernelCellAdmissionRpcResponse refusal =
      mc::MakeError("cell_admission_owner_unavailable");
  for (const auto *response : {&admission, &refusal}) {
    std::filesystem::remove(root.path() / "execution-command.sock");
    FakeOwner owner(root.path(), "execution-command.sock");
    owner.Serve(CellAdmissionAnswer("cell_admission_get", *response));
    const auto reply = gateway.Host("cell_admission_get", {});
    EXPECT_EQ(ci::canonical_json(reply),
              ci::canonical_json(rd::CellAdmissionResponseValue("cell_admission_get", *response)));
    const auto *request = HostVerified(owner.Request());
    ASSERT_NE(request, nullptr);
    EXPECT_EQ(request->schema_version(), link::catalog::kExecutionCommandSchemaVersion);
    ASSERT_EQ(request->command_type(), link::Command::cell_admission_get);
    EXPECT_EQ(rd::DecodeCellAdmissionBody(*request->command_as_cell_admission_get()).command,
              "cell_admission_get");
  }
}

TEST(GatewayOwnerLink, OwnerRefusalIsAReply) {
  RunRoot root;
  FakeOwner owner(root.path(), "execution-command.sock");
  owner.Serve(HostRefusal("x"));
  const auto gateway = MakeGateway(root, gw::AttributionTransport::kInternal);
  EXPECT_EQ(ci::canonical_json(gateway.Host("identity", {})),
            R"({"api_version":"manyforge.execution_command_response.v8","error":{"code":"x","details":{},"producer":"kernel"},"ok":false})");
}

TEST(GatewayOwnerLink, AReplyThatIsNotTheHostsFrameIsRefused) {
  RunRoot root;
  const auto gateway = MakeGateway(root, gw::AttributionTransport::kInternal);
  // Today's JSON form is not a frame; neither is a frame cut short.
  const auto whole = HostRuleEffect();
  for (const auto &reply :
       {std::string(R"({"api_version":"manyforge.execution_command_response.v8","ok":true})"),
        whole.substr(0, whole.size() - 4U)}) {
    std::filesystem::remove(root.path() / "execution-command.sock");
    FakeOwner owner(root.path(), "execution-command.sock");
    owner.Serve(reply);
    EXPECT_EQ(CodeOf([&] { (void)gateway.Host("set_rule_active", kRuleMembers); }),
              "execution_command_response_invalid");
  }
}

TEST(GatewayOwnerLink, AnotherReplySchemaVersionIsRefused) {
  // C22: the version is checked at the link's first frame, here every reply.
  auto json = gw::DecodeExecutionReply(HostRefusal("x")).as_object();
  json.emplace_back("schema_version",
                    CanonicalValue(static_cast<double>(link::catalog::kExecutionReplySchemaVersion + 1U)));
  flatbuffers::FlatBufferBuilder builder;
  builder.Finish(sj::FromCanonicalValue(builder, sj::TableIndex("ExecutionReply"),
                                        CanonicalValue(std::move(json))),
                 link::ExecutionReplyIdentifier());
  const std::string frame(reinterpret_cast<const char *>(builder.GetBufferPointer()),
                          builder.GetSize());
  EXPECT_EQ(CodeOf([&] { (void)gw::DecodeExecutionReply(frame); }),
            "link_schema_version_mismatch");
}

TEST(GatewayOwnerLink, WrongReplyVersionIsRefused) {
  RunRoot root;
  const auto gateway = MakeGateway(root, gw::AttributionTransport::kInternal);
  {
    // v5 is the cell-admission reply version, not set_rule_active's.
    FakeOwner owner(root.path(), "execution-command.sock");
    owner.Serve(CellAdmissionAnswer("cell_admission_get",
                                    mc::AuthoringAdmissionDTO{true, mc::AdmissionGeneration{1U}}));
    EXPECT_EQ(CodeOf([&] { (void)gateway.Host("set_rule_active", kRuleMembers); }),
              "execution_command_response_invalid");
  }
  std::filesystem::remove(root.path() / "execution-command.sock");
  {
    // A v7 refusal is not the cell-admission codec's answer.
    FakeOwner owner(root.path(), "execution-command.sock");
    owner.Serve(HostRefusal("x"));
    EXPECT_EQ(CodeOf([&] { (void)gateway.Host("cell_admission_get", {}); }),
              "execution_command_response_invalid");
  }
  std::filesystem::remove(root.path() / "manager-command.sock");
  {
    FakeOwner owner(root.path(), "manager-command.sock");
    owner.Serve(R"({"api_version":"manyforge.manager_command_response.v2","ok":true})");
    EXPECT_EQ(CodeOf([&] { (void)gateway.Manager("apply_status", {}); }),
              "manager_command_response_invalid");
  }
}

/// A canonical Manager reply of exactly `size` bytes.
std::string ManagerReplyOfSize(std::size_t size) {
  const std::string head =
      R"({"api_version":"manyforge.manager_command_response.v3","ok":true,"pad":")";
  const std::string tail = R"("})";
  return head + std::string(size - head.size() - tail.size(), 'x') + tail;
}

TEST(GatewayOwnerLink, CellAdmissionRepliesAreV5) {
  // The host answers the cell-admission commands with its cell-admission
  // codec's v5 envelope, accepted or refused (naming the command).
  RunRoot root;
  const auto gateway = MakeGateway(root, gw::AttributionTransport::kInternal);
  for (const cm::KernelCellAdmissionRpcResponse &response :
       {cm::KernelCellAdmissionRpcResponse(mc::AuthoringAdmissionDTO{false, mc::AdmissionGeneration{3U}}),
        cm::KernelCellAdmissionRpcResponse(mc::MakeError("cell_admission_busy"))}) {
    std::filesystem::remove(root.path() / "execution-command.sock");
    FakeOwner owner(root.path(), "execution-command.sock");
    owner.Serve(CellAdmissionAnswer("cell_admission_get", response));
    const auto reply = gateway.Host("cell_admission_get", {});
    EXPECT_EQ(Member(reply, "api_version")->as_string(), gw::kCellAdmissionResponseApiVersion);
    EXPECT_EQ(Member(reply, "command")->as_string(), "cell_admission_get");
  }
}

TEST(GatewayOwnerLink, ManagerReplyUpToTheSceneSnapshotBound) {
  // The Manager's scene_owner_read reply carries a whole logical scene: up
  // to the snapshot bound plus envelope; every Manager command shares it.
  RunRoot root;
  const auto gateway = MakeGateway(root, gw::AttributionTransport::kInternal);
  for (const auto *command : {"scene_owner_read", "apply_status"}) {
    std::filesystem::remove(root.path() / "manager-command.sock");
    FakeOwner owner(root.path(), "manager-command.sock");
    const auto reply = ManagerReplyOfSize(gw::kMaximumManagerResponseBytes);
    owner.Serve(reply);
    EXPECT_EQ(ci::canonical_json(gateway.Manager(command, {})), reply) << command;
  }
  // S1.10: a reply over one packet's bound is read whole too (the run-start
  // reads' continuation packets, up to kMaximumManagerMessageBytes).
  std::filesystem::remove(root.path() / "manager-command.sock");
  FakeOwner owner(root.path(), "manager-command.sock");
  const auto larger = ManagerReplyOfSize(gw::kMaximumManagerResponseBytes + 1U);
  owner.Serve(larger);
  EXPECT_EQ(ci::canonical_json(gateway.Manager("scene_owner_read", {})), larger);
}

TEST(GatewayOwnerLink, ConnectLimitEndsAWaitForAFullBacklog) {
  // A listener that never accepts, its backlog full: the connect waits for
  // the connect limit only and the owner is unavailable.
  RunRoot root;
  FakeOwner owner(root.path(), "execution-command.sock", 0600, 0);
  // Backlog 0 holds one pending connection; this one fills it.
  const int pending = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  const auto path = (root.path() / "execution-command.sock").string();
  std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
  ASSERT_EQ(::connect(pending, reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);
  const gw::Gateway gateway(gw::GatewayConfig{root.path(), std::nullopt,
                                              gw::AttributionTransport::kInternal,
                                              std::chrono::milliseconds(50)});
  const auto started = std::chrono::steady_clock::now();
  try {
    (void)gateway.Host("identity", {});
    ADD_FAILURE() << "the connect to a full backlog succeeded";
  } catch (const gw::GatewayError &error) {
    EXPECT_EQ(error.code(), "execution_owner_unavailable");
    EXPECT_NE(std::string(error.what()).find("connect"), std::string::npos) << error.what();
  }
  EXPECT_GE(std::chrono::steady_clock::now() - started, std::chrono::milliseconds(50));
  ::close(pending);
}

TEST(GatewayOwnerLink, ManagerCallLimitEndsAWaitForASilentManager) {
  // A Manager that never answers (the connection waits in its backlog): a
  // call with a limit ends after it, as the pose sources' former socket
  // timeout; the Manager is unavailable.
  RunRoot root;
  const auto gateway = MakeGateway(root, gw::AttributionTransport::kInternal);
  FakeOwner manager(root.path(), "manager-command.sock");
  const auto limit = std::chrono::milliseconds(100);
  const auto started = std::chrono::steady_clock::now();
  try {
    (void)gateway.Manager("scene_runtime_owner_read", {}, limit);
    ADD_FAILURE() << "a call to a silent Manager returned";
  } catch (const gw::GatewayError &error) {
    EXPECT_EQ(error.code(), "manager_command_unavailable");
    // The expiry names itself; the caller maps it to its own outcome.
    ASSERT_TRUE(error.error().reason.has_value());
    EXPECT_EQ(*error.error().reason, link::ErrorReason::limit_expired);
  }
  const auto elapsed = std::chrono::steady_clock::now() - started;
  EXPECT_GE(elapsed, limit);
  EXPECT_LT(elapsed, std::chrono::milliseconds(2000));
}

TEST(GatewayOwnerLink, HostLimitEndsTheWaitBesideAStopPipe) {
  // A host that never answers, a caller's stop pipe never written and a
  // limit: the limit ends the wait (C11), named as for the receive.
  RunRoot root;
  FakeOwner host(root.path(), "execution-command.sock");
  int stop[2];
  ASSERT_EQ(::pipe2(stop, O_CLOEXEC | O_NONBLOCK), 0);
  const gw::PinnedRunRoot run_root(root.path(), "execution_owner_unavailable");
  const auto limit = std::chrono::milliseconds(100);
  const auto started = std::chrono::steady_clock::now();
  try {
    (void)gw::Exchange(run_root, "execution-command.sock", gw::OwnerProtocol::kExecutionHost,
                       gw::kExecutionResponseApiVersion,
                       CanonicalValue(CanonicalValue::Object{
                           {"api_version", CanonicalValue(std::string(gw::kExecutionCommandApiVersion))},
                           {"command", CanonicalValue("identity")}}),
                       std::chrono::milliseconds(1000), limit, stop[0]);
    ADD_FAILURE() << "a call to a silent host returned";
  } catch (const gw::GatewayError &error) {
    EXPECT_EQ(error.code(), "execution_owner_unavailable");
    ASSERT_TRUE(error.error().reason.has_value());
    EXPECT_EQ(*error.error().reason, link::ErrorReason::limit_expired);
  }
  const auto elapsed = std::chrono::steady_clock::now() - started;
  EXPECT_GE(elapsed, limit);
  EXPECT_LT(elapsed, std::chrono::milliseconds(2000));
  ::close(stop[0]);
  ::close(stop[1]);
}

TEST(GatewayOwnerLink, PeerCloseWithoutReply) {
  RunRoot root;
  const auto gateway = MakeGateway(root, gw::AttributionTransport::kInternal);
  FakeOwner host(root.path(), "execution-command.sock");
  host.Serve(std::nullopt);
  // As `execution._decode_execution_response`: an empty read.
  EXPECT_EQ(CodeOf([&] { (void)gateway.Host("identity", {}); }),
            "execution_command_response_invalid");
  FakeOwner manager(root.path(), "manager-command.sock");
  manager.Serve(std::nullopt);
  EXPECT_EQ(CodeOf([&] { (void)gateway.Manager("apply_status", {}); }),
            "manager_command_unavailable");
}

TEST(GatewayOwnerLink, MissingOrUnsafeEndpoints) {
  RunRoot root;
  const auto gateway = MakeGateway(root, gw::AttributionTransport::kInternal);
  EXPECT_EQ(CodeOf([&] { (void)gateway.Host("identity", {}); }),
            "execution_owner_unavailable");
  EXPECT_EQ(CodeOf([&] { (void)gateway.Manager("apply_status", {}); }),
            "manager_command_unavailable");
  FakeOwner loose(root.path(), "execution-component.sock", 0666);
  EXPECT_EQ(CodeOf([&] {
              (void)gateway.Host("read_planning_job", {{"job_id", CanonicalValue("j")}});
            }),
            "execution_owner_unavailable");
  EXPECT_EQ(CodeOf([&] {
              gw::Gateway missing(gw::GatewayConfig{root.path() / "absent",
                                                    std::nullopt});
            }),
            "execution_owner_unavailable");
  EXPECT_EQ(CodeOf([&] {
              gw::Gateway missing(gw::GatewayConfig{std::nullopt,
                                                    root.path() / "absent"});
            }),
            "manager_command_unavailable");
  ASSERT_EQ(::chmod(root.path().c_str(), 0770), 0);
  EXPECT_EQ(CodeOf([&] { (void)gateway.Host("identity", {}); }),
            "execution_owner_unavailable");
  ASSERT_EQ(::chmod(root.path().c_str(), 0700), 0);
}

TEST(GatewayOwnerLink, UnknownCommandsAndEnvelopeMembersAreRefused) {
  RunRoot root;
  const auto gateway = MakeGateway(root, gw::AttributionTransport::kInternal);
  EXPECT_EQ(CodeOf([&] { (void)gateway.Host("no_such", {}); }),
            "execution_command_invalid");
  EXPECT_EQ(CodeOf([&] { (void)gateway.Manager("scene_commit", {}); }),
            "manager_command_invalid");
  // The unknown command is the problem's offending value (OD-549 (2)).
  try {
    (void)gateway.Manager("no_such", {});
    FAIL() << "expected a GatewayError";
  } catch (const gw::GatewayError &error) {
    const auto *details =
        mc::DetailsOf<link::ErrorDetailsValidationProblemT>(error.error());
    ASSERT_NE(details, nullptr);
    EXPECT_EQ(details->problem->path, "command");
    ASSERT_EQ(details->problem->actual.type, link::ProblemActualForm::text);
    EXPECT_EQ(details->problem->actual.Astext()->value, "no_such");
  }
  EXPECT_EQ(CodeOf([&] {
              (void)gateway.Host("identity", {{"command", CanonicalValue("x")}});
            }),
            "execution_command_invalid");
  // The schema refuses a shape before anything is sent (OD-470 (s)).
  EXPECT_EQ(CodeOf([&] {
              (void)gateway.Host("set_io_output",
                                 {{"request", CanonicalValue(std::string("a"))}});
            }),
            "execution_command_invalid");
  EXPECT_EQ(CodeOf([&] {
              (void)gateway.Host("set_rule_active",
                                 {{"rule_id", CanonicalValue("rule.1")},
                                  {"active", CanonicalValue(true)},
                                  {"unexpected", CanonicalValue(true)}});
            }),
            "execution_command_invalid");
  EXPECT_EQ(CodeOf([&] {
              (void)gateway.Host(
                  "read_planning_job",
                  {{"job_id", CanonicalValue(std::string(
                                  gw::kMaximumExecutionPacketBytes, 'a'))}});
            }),
            "execution_command_oversized");
}

TEST(GatewayCommandKind, SuccessMustNameTheCommand) {
  RunRoot root;
  const auto gateway = MakeGateway(root, gw::AttributionTransport::kInternal);
  {
    // identity answered with another command's value.
    FakeOwner owner(root.path(), "execution-command.sock");
    owner.Serve(HostRuleEffect());
    EXPECT_EQ(CodeOf([&] { (void)gateway.Host("identity", {}); }),
              "execution_command_response_invalid");
  }
  std::filesystem::remove(root.path() / "execution-command.sock");
  {
    // A refusal need not name it.
    FakeOwner owner(root.path(), "execution-command.sock");
    owner.Serve(HostRefusal("x"));
    EXPECT_FALSE(Member(gateway.Host("identity", {}), "ok")->as_bool());
  }
  std::filesystem::remove(root.path() / "execution-command.sock");
  {
    // A command the Python never checked.
    FakeOwner owner(root.path(), "execution-command.sock");
    owner.Serve(HostRuleEffect());
    EXPECT_TRUE(Member(gateway.Host("set_rule_active", kRuleMembers), "ok")->as_bool());
  }
}

TEST(GatewayManager, SceneOwnerReadIsTheBareCommand) {
  // The runner's narrow scene read at the owner: no members, the reply
  // returned unchanged.
  RunRoot root;
  FakeOwner owner(root.path(), "manager-command.sock");
  const std::string reply =
      R"({"api_version":"manyforge.manager_command_response.v3","logical_scene":{},"ok":true,"projection_revision":{}})";
  owner.Serve(reply);
  const auto gateway = MakeGateway(root, gw::AttributionTransport::kInternal);
  EXPECT_NE(gw::FindManagerCommand("scene_owner_read"), nullptr);
  EXPECT_EQ(ci::canonical_json(gateway.Manager("scene_owner_read", {})), reply);
  EXPECT_EQ(owner.Request(),
            R"({"api_version":"manyforge.manager_command.v6","command":"scene_owner_read"})");
}

std::string AttributionSent(gw::AttributionTransport transport,
                            const std::string &command,
                            std::optional<std::string> principal,
                            CanonicalValue::Object members = {},
                            const std::string &leaf = "execution-command.sock") {
  RunRoot root;
  FakeOwner owner(root.path(), leaf);
  owner.Serve(HostRefusal("x"));
  const auto gateway = MakeGateway(root, transport);
  (void)gateway.Host(command, std::move(members), std::move(principal));
  const auto request = RequestView(owner.Request());
  const auto *attribution = Member(request, "attribution");
  return attribution == nullptr ? "none" : ci::canonical_json(*attribution);
}

/// A Mock input request the schema carries (set_mock_io_input).
CanonicalValue::Object MockInputMembers() {
  return {{"request",
           CanonicalValue(CanonicalValue::Object{
               {"schema_version", CanonicalValue("manyforge.mock_io_input_request.v3")},
               {"program_binding_id", CanonicalValue("binding.1")},
               {"signal", CanonicalValue(CanonicalValue::Object{
                              {"component_id", CanonicalValue("io.1")},
                              {"signal_name", CanonicalValue("di_0")}})},
               {"expected_source_epoch", CanonicalValue("epoch.1")},
               {"value", CanonicalValue(true)}})}};
}

TEST(GatewayAttribution, PerPolicy) {
  using T = gw::AttributionTransport;
  // reset_active_tcp: a caller-attributed command whose only member is it.
  EXPECT_EQ(AttributionSent(T::kInternal, "reset_active_tcp", std::nullopt),
            R"({"assurance":"unverified","principal_id":null,"transport":"internal"})");
  EXPECT_EQ(AttributionSent(T::kHttp, "reset_active_tcp", std::nullopt),
            R"({"assurance":"unverified","principal_id":null,"transport":"http"})");
  EXPECT_EQ(AttributionSent(T::kHttp, "reset_active_tcp", "operator.7"),
            R"({"assurance":"externally_authenticated","principal_id":"operator.7","transport":"http"})");
  EXPECT_EQ(AttributionSent(T::kHttp, "set_mock_io_input", std::nullopt, MockInputMembers()),
            R"({"assurance":"unverified","principal_id":null,"transport":"internal"})");
  EXPECT_EQ(AttributionSent(T::kHttp, "identity", std::nullopt), "none");
  EXPECT_EQ(AttributionSent(T::kInternal, "read_stop", std::nullopt,
                            {{"event_id", CanonicalValue(1.0)}}, "execution-component.sock"),
            R"({"assurance":"unverified","principal_id":null,"transport":"internal"})");
}

TEST(GatewayAttribution, Refusals) {
  RunRoot root;
  const auto http = MakeGateway(root, gw::AttributionTransport::kHttp);
  const auto internal = MakeGateway(root, gw::AttributionTransport::kInternal);
  for (const auto *command : {"stop_program_run", "release_halt", "read_stop", "cell_stop"})
    EXPECT_EQ(CodeOf([&] { (void)http.Host(command, {}); }),
              "execution_request_attribution_invalid")
        << command;
  EXPECT_EQ(CodeOf([&] { (void)internal.Host("submit", {}, "operator.7"); }),
            "execution_request_attribution_invalid");
  EXPECT_EQ(CodeOf([&] { (void)http.Host("submit", {}, ""); }),
            "execution_request_attribution_invalid");
  EXPECT_EQ(CodeOf([&] { (void)http.Host("submit", {}, std::string(257, 'a')); }),
            "execution_request_attribution_invalid");
  // "e" + combining acute: valid UTF-8, not NFC.
  EXPECT_EQ(CodeOf([&] { (void)http.Host("submit", {}, "e\xCC\x81"); }),
            "execution_request_attribution_invalid");
  EXPECT_EQ(CodeOf([&] { (void)http.Host("identity", {}, "operator.7"); }),
            "execution_request_attribution_invalid");
}

std::string AttributionSentFrom(const std::string &command, std::optional<std::string> principal,
                                std::optional<std::string> request_transport,
                                std::optional<std::string> client_address) {
  RunRoot root;
  FakeOwner owner(root.path(), "execution-command.sock");
  owner.Serve(HostRefusal("x"));
  const auto gateway = MakeGateway(root, gw::AttributionTransport::kHttp);
  (void)gateway.Host(command, {}, std::move(principal), std::move(request_transport),
                     std::move(client_address));
  const auto request = RequestView(owner.Request());
  return ci::canonical_json(*Member(request, "attribution"));
}

// Q-10: the request's transport and client address go out as the edge stamped
// them, the address parsed and reformatted to its canonical text.
TEST(GatewayAttribution, WsAndMcpCarryTheCanonicalClientAddress) {
  EXPECT_EQ(AttributionSentFrom("reset_active_tcp", std::nullopt, "ws", "192.168.1.7"),
            R"({"assurance":"unverified","client_address":"192.168.1.7","principal_id":null,"transport":"ws"})");
  EXPECT_EQ(AttributionSentFrom("reset_active_tcp", "operator.7", "mcp", "2001:DB8:0:0:0:0:0:1"),
            R"({"assurance":"externally_authenticated","client_address":"2001:db8::1",)"
            R"("principal_id":"operator.7","transport":"mcp"})");
  EXPECT_EQ(AttributionSentFrom("reset_active_tcp", std::nullopt, std::nullopt, std::nullopt),
            R"({"assurance":"unverified","principal_id":null,"transport":"http"})");
}

// A malformed address refuses an ordinary command (the host would refuse it
// anyway); the internal gateway has no client and refuses any.
TEST(GatewayAttribution, MalformedClientAddressRefusesAnOrdinaryCommand) {
  RunRoot root;
  const auto http = MakeGateway(root, gw::AttributionTransport::kHttp);
  const auto internal = MakeGateway(root, gw::AttributionTransport::kInternal);
  for (const char *bad : {"", "testclient", "300.1.1.1", "fe80::1%eth0"})
    EXPECT_EQ(CodeOf([&] { (void)http.Host("submit", {}, std::nullopt, "ws", bad); }),
              "execution_request_attribution_invalid")
        << bad;
  EXPECT_EQ(CodeOf([&] { (void)internal.Host("submit", {}, std::nullopt, std::nullopt, "10.0.0.1"); }),
            "execution_request_attribution_invalid");
}

CanonicalValue::Object Transaction(std::string kind, bool evidence, bool admission,
                                   bool reset) {
  CanonicalValue::Object transaction{
      {"request_context", CanonicalValue(CanonicalValue::Object{})},
      {"operation", CanonicalValue(CanonicalValue::Object{
                        {"kind", CanonicalValue(std::move(kind))},
                        {"mass_kg", CanonicalValue()},
                        {"carrier_component_id", CanonicalValue("c")}})},
      {"program_node_evidence", evidence ? CanonicalValue(CanonicalValue::Object{})
                                         : CanonicalValue()},
  };
  if (admission) transaction.emplace_back("expected_admission_generation", CanonicalValue(3.0));
  transaction.emplace_back("program_reset_scene_authorization",
                           reset ? CanonicalValue(CanonicalValue::Object{}) : CanonicalValue());
  return transaction;
}

TEST(GatewaySceneCommit, CrossFieldRules) {
  RunRoot root;
  const auto gateway = MakeGateway(root, gw::AttributionTransport::kHttp);
  const auto code = [&](std::string kind, bool evidence, bool admission, bool reset) {
    return CodeOf([&] {
      (void)gateway.SceneCommit(Transaction(std::move(kind), evidence, admission, reset));
    });
  };
  EXPECT_EQ(code("attach_object", true, false, false), "invalid_request");
  EXPECT_EQ(code("attach_object", true, true, true), "invalid_request");
  EXPECT_EQ(code("add_object", false, false, false), "authoring_not_ready");
  EXPECT_EQ(code("update_object_pose", false, true, true), "authoring_not_ready");
  EXPECT_EQ(code("attach_object", false, false, true), "invalid_request");
  EXPECT_EQ(CodeOf([&] {
              (void)gateway.SceneCommit(Transaction("add_object", false, true, false), "");
            }),
            "scene_request_attribution_invalid");
  const auto internal = MakeGateway(root, gw::AttributionTransport::kInternal);
  EXPECT_EQ(CodeOf([&] {
              (void)internal.SceneCommit(Transaction("add_object", false, true, false),
                                         "operator.7");
            }),
            "scene_request_attribution_invalid");
}

TEST(GatewaySceneCommit, WireBody) {
  RunRoot root;
  FakeOwner owner(root.path(), "manager-command.sock");
  const std::string reply =
      R"({"api_version":"manyforge.manager_command_response.v3","ok":true})";
  owner.Serve(reply);
  const auto gateway = MakeGateway(root, gw::AttributionTransport::kHttp);
  auto transaction = Transaction("add_object", false, false, true);
  EXPECT_EQ(ci::canonical_json(gateway.SceneCommit(std::move(transaction), "operator.7")),
            reply);
  EXPECT_EQ(
      owner.Request(),
      R"({"api_version":"manyforge.manager_command.v6","command":"scene_commit","transaction":{)"
      R"("attribution":{"assurance":"externally_authenticated","principal_id":"operator.7","transport":"http"},)"
      R"("expected_admission_generation":null,)"
      R"("operation":{"carrier_component_id":"c","kind":"add_object"},)"
      R"("program_reset_scene_authorization":{},"request_context":{}}})");
}

// OD-400: the HTTP caller goes into the request context, replacing any the
// body names.
TEST(GatewaySceneCommit, RequestContextCarriesTheHttpCaller) {
  RunRoot root;
  FakeOwner owner(root.path(), "manager-command.sock");
  owner.Serve(R"({"api_version":"manyforge.manager_command_response.v3","ok":true})");
  const auto gateway = MakeGateway(root, gw::AttributionTransport::kHttp);
  auto transaction = Transaction("add_object", false, false, true);
  for (auto &[name, value] : transaction)
    if (name == "request_context")
      value = CanonicalValue(CanonicalValue::Object{
          {"request_id", CanonicalValue("stale")},
          {"request_key", CanonicalValue("k")},
          {"source_label", CanonicalValue("composer_ui")},
          {"transport", CanonicalValue("ws")}});
  (void)gateway.SceneCommit(std::move(transaction), std::nullopt, "req-1.a_b",
                            "mcp");
  const auto request = Parse(owner.Request());
  EXPECT_EQ(ci::canonical_json(*Member(*Member(request, "transaction"),
                                       "request_context")),
            R"({"request_id":"req-1.a_b","request_key":"k",)"
            R"("source_label":"composer_ui","transport":"mcp"})");
}

TEST(GatewaySceneCommit, WsAndMcpCarryTheCanonicalClientAddressAndABadOneIsRefused) {
  RunRoot root;
  FakeOwner owner(root.path(), "manager-command.sock");
  owner.Serve(R"({"api_version":"manyforge.manager_command_response.v3","ok":true})");
  const auto gateway = MakeGateway(root, gw::AttributionTransport::kHttp);
  (void)gateway.SceneCommit(Transaction("add_object", false, false, true), std::nullopt, std::nullopt,
                            "mcp", "FE80:0:0:0:0:0:0:1");
  const auto request = Parse(owner.Request());
  EXPECT_EQ(ci::canonical_json(*Member(*Member(request, "transaction"), "attribution")),
            R"({"assurance":"unverified","client_address":"fe80::1","principal_id":null,"transport":"mcp"})");
  EXPECT_EQ(CodeOf([&] {
              (void)gateway.SceneCommit(Transaction("add_object", false, false, true), std::nullopt,
                                        std::nullopt, "ws", "testclient");
            }),
            "scene_request_attribution_invalid");
}

TEST(GatewaySceneCommit, InternalGatewaySendsTheHttpAttribution) {
  // The Program runner's commits are recorded as when they went through
  // Headless's scene route: http, unverified, no principal.
  RunRoot root;
  FakeOwner owner(root.path(), "manager-command.sock");
  owner.Serve(R"({"api_version":"manyforge.manager_command_response.v3","ok":false})");
  const auto gateway = MakeGateway(root, gw::AttributionTransport::kInternal);
  (void)gateway.SceneCommit(Transaction("attach_object", true, true, false));
  const auto request = Parse(owner.Request());
  const auto &transaction = *Member(request, "transaction");
  EXPECT_EQ(ci::canonical_json(*Member(transaction, "attribution")),
            R"({"assurance":"unverified","principal_id":null,"transport":"http"})");
  EXPECT_NE(Member(transaction, "program_node_evidence"), nullptr);
}

// ---------------------------------------------------------------------------
// The tables against the owners' sources in this checkout.
// ---------------------------------------------------------------------------

/// The checkout root: this file is <root>/manyforge_headless/test/.
std::filesystem::path SourceRoot() {
  return std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
}

std::string ReadSource(const std::filesystem::path &relative) {
  std::ifstream file(SourceRoot() / relative);
  EXPECT_TRUE(file.good()) << (SourceRoot() / relative);
  std::ostringstream text;
  text << file.rdbuf();
  return text.str();
}

/// The string literal assigned to `name` (`name = "..."`).
std::string ConstantText(const std::string &text, const std::string &name) {
  std::smatch match;
  EXPECT_TRUE(std::regex_search(text, match,
                                std::regex(name + R"(\s*=\s*"([^"]+)\")")))
      << name;
  return match.size() > 1 ? match[1].str() : std::string();
}

TEST(GatewayTables, HostReplyVersionsMatchTheHost) {
  // manyforge_roboplan/src/execution_host_config.hpp:28 (every reply but cell
  // admission) and cell_admission_command_codec.hpp:14 (cell admission).
  const auto host_version = ConstantText(
      ReadSource("manyforge_roboplan/src/execution_host_config.hpp"),
      "kResponseApiVersion");
  const auto admission_version = ConstantText(
      ReadSource("manyforge_roboplan/src/cell_admission_command_codec.hpp"),
      "kCellAdmissionResponseApiVersion");
  EXPECT_EQ(host_version, gw::kExecutionResponseApiVersion);
  EXPECT_EQ(admission_version, gw::kCellAdmissionResponseApiVersion);

  // No third reply version anywhere in the host's sources.
  std::set<std::string> versions;
  const std::string prefix = "\"manyforge.execution_command_response.v";
  for (const auto &entry : std::filesystem::recursive_directory_iterator(
           SourceRoot() / "manyforge_roboplan/src")) {
    if (!entry.is_regular_file()) continue;
    const auto extension = entry.path().extension();
    if (extension != ".cpp" && extension != ".hpp") continue;
    const auto text = ReadSource(std::filesystem::relative(entry.path(), SourceRoot()));
    for (auto at = text.find(prefix); at != std::string::npos;
         at = text.find(prefix, at + 1U)) {
      const auto end = text.find('"', at + 1U);
      versions.insert(text.substr(at + 1U, end - at - 1U));
    }
  }
  EXPECT_EQ(versions, (std::set<std::string>{host_version, admission_version}));

  // The commands the host answers with the cell-admission codec occupy a
  // bounded range of typed ExecutionCommand arms. Ordinary arms may follow.
  const auto surface =
      ReadSource("manyforge_roboplan/src/execution_host_surface.cpp");
  ASSERT_TRUE(std::regex_search(
      surface,
      std::regex(R"(type >= link::Command::cell_admission_get\s*&&\s*type <= link::Command::cell_admission_publish_operator_alarm_attention\b)")));
  const auto schema =
      ReadSource("manyforge_link_schema/schema/execution_command.fbs");
  const auto union_start = schema.find("union Command {");
  ASSERT_NE(union_start, std::string::npos);
  const auto union_end = schema.find('}', union_start);
  ASSERT_NE(union_end, std::string::npos);
  const auto commands = schema.substr(union_start, union_end - union_start);
  const auto first = commands.find("  cell_admission_get:");
  ASSERT_NE(first, std::string::npos);
  const auto last = commands.find("  cell_admission_publish_operator_alarm_attention:", first);
  ASSERT_NE(last, std::string::npos);
  const auto list = commands.substr(first, commands.find('\n', last) - first);
  std::set<std::string> cell_admission;
  const std::regex arm(R"re(([a-z_]+):[A-Za-z]+)re");
  for (std::sregex_iterator it(list.begin(), list.end(), arm), end; it != end; ++it)
    cell_admission.insert((*it)[1].str());
  std::set<std::string> named_cell_admission;
  for (std::sregex_iterator it(commands.begin(), commands.end(), arm), end; it != end; ++it) {
    auto name = (*it)[1].str();
    if (name.starts_with("cell_admission_")) named_cell_admission.insert(std::move(name));
  }
  ASSERT_EQ(cell_admission, named_cell_admission);
  ASSERT_NE(gw::FindHostCommand("mark_signal_recording"), nullptr);

  for (const auto &spec : gw::HostCommands()) {
    const bool admission = cell_admission.contains(std::string(spec.name));
    EXPECT_EQ(spec.response_version, admission ? admission_version : host_version)
        << spec.name;
  }
}

TEST(GatewayTables, ManagerReplyBoundIsTheManagers) {
  // manager_daemon.cpp:136-137: every reply is bounded by the snapshot bound
  // plus 16 KiB (TrySendResponse, the one send of a command reply).
  const auto daemon = ReadSource("manyforge_headless/src/manager_daemon.cpp");
  EXPECT_TRUE(std::regex_search(
      daemon, std::regex(R"(kMaximumResponseBytes\s*=\s*scene::kMaximumLogicalSceneSnapshotBytes\s*\+\s*16U\s*\*\s*1024U;)")));
  EXPECT_TRUE(std::regex_search(
      daemon, std::regex(R"(AtomicResponseCapacity\(client,\s*kMaximumResponseBytes\))")));
  // manyforge_scene/include/manyforge_scene/logical_scene_owner.hpp:36.
  EXPECT_TRUE(std::regex_search(
      ReadSource("manyforge_scene/include/manyforge_scene/logical_scene_owner.hpp"),
      std::regex(R"(kMaximumLogicalSceneSnapshotBytes\s*=\s*384U\s*\*\s*1024U;)")));
  EXPECT_EQ(gw::kMaximumManagerResponseBytes, 384U * 1024U + 16U * 1024U);
}

// --- the urgent-control link (OD-541, OD-540) ---------------------------------
//
// The host end of a socketpair stands in for `mf_urgent_links`: it reads the
// producer's frames and answers with the host's own reply writers.

/// One frame read from the host end, or empty at the end of the link.
std::string HostRead(const int fd) {
  std::string buffer(link::catalog::kUrgentFrameRequestBytes, '\0');
  const auto received = ::recv(fd, buffer.data(), buffer.size(), 0);
  return received > 0 ? buffer.substr(0, static_cast<std::size_t>(received)) : std::string();
}

const link::UrgentFrame *Verified(const std::string &frame) {
  flatbuffers::Verifier verifier(reinterpret_cast<const std::uint8_t *>(frame.data()),
                                 frame.size());
  return link::VerifyUrgentFrameBuffer(verifier) ? link::GetUrgentFrame(frame.data()) : nullptr;
}

void HostSend(const int fd, flatbuffers::FlatBufferBuilder &fbb,
              const flatbuffers::Offset<void> body, const link::UrgentBody type) {
  fbb.Finish(link::CreateUrgentFrame(fbb, type, body), link::UrgentFrameIdentifier());
  ASSERT_EQ(::send(fd, fbb.GetBufferPointer(), fbb.GetSize(), MSG_NOSIGNAL),
            static_cast<ssize_t>(fbb.GetSize()));
}

void HostHello(const int fd, const std::uint32_t version = link::catalog::kUrgentFrameSchemaVersion) {
  flatbuffers::FlatBufferBuilder fbb;
  const auto hello = link::CreateUrgentHello(fbb, version, link::UrgentProducer::headless);
  HostSend(fd, fbb, hello.Union(), link::UrgentBody::hello);
}

void HostAnswer(const int fd, const std::uint64_t seq, const std::string &reply) {
  flatbuffers::FlatBufferBuilder fbb;
  const auto bytes = fbb.CreateVector(reinterpret_cast<const std::uint8_t *>(reply.data()),
                                      reply.size());
  const auto answer = link::CreateUrgentReply(fbb, seq, bytes);
  HostSend(fd, fbb, answer.Union(), link::UrgentBody::reply);
}

/// The request frame's seq and its nested command, as the host reads them.
std::pair<std::uint64_t, CanonicalValue> HostRequest(const int fd) {
  const auto frame = HostRead(fd);
  const auto *read = Verified(frame);
  EXPECT_NE(read, nullptr);
  if (read == nullptr || read->body_type() != link::UrgentBody::request) return {0U, CanonicalValue()};
  const auto *request = read->body_as_request();
  const std::string command(reinterpret_cast<const char *>(request->command()->data()),
                            request->command()->size());
  return {request->request_seq(), RequestView(command)};
}

/// A producer end and a host end; the gateway holds the producer's link.
struct UrgentPair {
  UrgentPair() {
    int fds[2];
    EXPECT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds), 0);
    host = fds[1];
    urgent = std::make_shared<gw::UrgentLink>(
        fds[0], static_cast<std::uint8_t>(link::UrgentProducer::headless));
  }
  ~UrgentPair() {
    if (host >= 0) ::close(host);
  }
  [[nodiscard]] gw::Gateway Gateway(gw::AttributionTransport transport =
                                        gw::AttributionTransport::kInternal) const {
    gw::GatewayConfig config;
    config.attribution = transport;
    config.urgent = urgent;
    return gw::Gateway(std::move(config));
  }
  void CloseHost() {
    ::close(host);
    host = -1;
  }
  int host{-1};
  std::shared_ptr<gw::UrgentLink> urgent;
};

CanonicalValue::Object HaltMembers(const std::string &key = "key.1") {
  return {{"request", CanonicalValue(CanonicalValue::Object{
                          {"request_context", CanonicalValue(CanonicalValue::Object{
                                                  {"request_key", CanonicalValue(key)},
                                                  {"source_label", CanonicalValue("test")}})}})}};
}

CanonicalValue::Object SpeedMembers(const std::string &target, const double scale) {
  return {{"request",
           CanonicalValue(CanonicalValue::Object{
               {"request_context", CanonicalValue(CanonicalValue::Object{
                                       {"request_key", CanonicalValue("key.s")},
                                       {"source_label", CanonicalValue("test")}})},
               {"selector", CanonicalValue(CanonicalValue::Object{
                                {"program_binding_id", CanonicalValue("binding.1")},
                                {"component_id", CanonicalValue("robot.1")},
                                {"command_target_id", CanonicalValue(target)}})},
               {"expected_control_generation", CanonicalValue(1.0)},
               {"scale", CanonicalValue(scale)}})}};
}

std::string CodeOfFuture(std::future<CanonicalValue> &call) {
  try {
    static_cast<void>(call.get());
  } catch (const gw::GatewayError &error) {
    return error.code();
  }
  return "no error";
}

TEST(GatewayUrgentLink, HelloFirstThenOneRequestAndItsAcceptance) {
  UrgentPair pair;
  // The producer's Hello is the link's first frame, sent at once (C22).
  const auto hello = HostRead(pair.host);
  const auto *frame = Verified(hello);
  ASSERT_NE(frame, nullptr);
  ASSERT_EQ(frame->body_type(), link::UrgentBody::hello);
  EXPECT_EQ(frame->body_as_hello()->schema_version(), link::catalog::kUrgentFrameSchemaVersion);
  EXPECT_EQ(frame->body_as_hello()->producer(), link::UrgentProducer::headless);
  // A request sent before the host's Hello is read after it, in order.
  const auto gateway = pair.Gateway();
  auto halt = std::async(std::launch::async, [&] { return gateway.Host("halt", HaltMembers()); });
  const auto [seq, command] = HostRequest(pair.host);
  EXPECT_EQ(seq, 1U);
  EXPECT_EQ(Member(command, "command")->as_string(), "halt");
  EXPECT_EQ(ci::canonical_json(*Member(command, "attribution")),
            R"({"assurance":"unverified","principal_id":null,"transport":"internal"})");
  HostHello(pair.host);
  HostAnswer(pair.host, seq, HostRefusal("x"));
  EXPECT_EQ(ci::canonical_json(halt.get()),
            R"({"api_version":"manyforge.execution_command_response.v8","error":{"code":"x","details":{},"producer":"kernel"},"ok":false})");
}

// A Stop is never refused for its provenance: a malformed client address is
// dropped, a good one is sent in its canonical text.
TEST(GatewayUrgentLink, AStopDropsAMalformedClientAddressAndFormatsAGoodOne) {
  for (const auto &[address, expected] : std::vector<std::pair<std::string, std::string>>{
           {"testclient",
            R"({"assurance":"unverified","principal_id":null,"transport":"mcp"})"},
           {"2001:DB8:0:0:0:0:0:1",
            R"({"assurance":"unverified","client_address":"2001:db8::1","principal_id":null,"transport":"mcp"})"}}) {
    UrgentPair pair;
    static_cast<void>(HostRead(pair.host));
    const auto gateway = pair.Gateway(gw::AttributionTransport::kHttp);
    auto halt = std::async(std::launch::async, [&] {
      return gateway.Host("halt", HaltMembers(), std::nullopt, "mcp", address);
    });
    const auto [seq, command] = HostRequest(pair.host);
    EXPECT_EQ(ci::canonical_json(*Member(command, "attribution")), expected) << address;
    HostHello(pair.host);
    HostAnswer(pair.host, seq, HostRefusal("x"));
    static_cast<void>(halt.get());
  }
}

TEST(GatewayUrgentLink, EndOfLinkSettlesTheSentStopUnknownOnce) {
  UrgentPair pair;
  static_cast<void>(HostRead(pair.host));
  HostHello(pair.host);
  const auto gateway = pair.Gateway();
  auto halt = std::async(std::launch::async, [&] { return gateway.Host("halt", HaltMembers()); });
  static_cast<void>(HostRequest(pair.host));
  pair.CloseHost();
  // OD-214, OD-541 (5): sent and not accepted: unknown, never resent.
  EXPECT_EQ(CodeOfFuture(halt), "execution_control_delivery_uncertain");
  // Not sent at all after the loss: a known refusal.
  EXPECT_EQ(CodeOf([&] { (void)gateway.Host("halt", HaltMembers("key.2")); }),
            "execution_owner_unavailable");
}

TEST(GatewayUrgentLink, TheHostsCloseFrameIsTheLossCause) {
  UrgentPair pair;
  static_cast<void>(HostRead(pair.host));
  HostHello(pair.host);
  const auto gateway = pair.Gateway();
  auto halt = std::async(std::launch::async, [&] { return gateway.Host("halt", HaltMembers()); });
  static_cast<void>(HostRequest(pair.host));
  {
    flatbuffers::FlatBufferBuilder fbb;
    auto error = mc::MakeError("execution_command_invalid");
    const auto close = link::CreateUrgentClose(fbb, link::LinkError::Pack(fbb, &error));
    HostSend(pair.host, fbb, close.Union(), link::UrgentBody::close);
  }
  try {
    static_cast<void>(halt.get());
    ADD_FAILURE() << "the Stop settled without the loss";
  } catch (const gw::GatewayError &error) {
    EXPECT_EQ(error.code(), "execution_control_delivery_uncertain");
    ASSERT_NE(error.error().cause, nullptr);
    EXPECT_EQ(error.error().cause->code, "execution_command_invalid");
  }
}

TEST(GatewayUrgentLink, AReplyNobodyAskedForOrAnotherHelloVersionIsALoss) {
  {
    UrgentPair pair;
    static_cast<void>(HostRead(pair.host));
    HostHello(pair.host);
    const auto gateway = pair.Gateway();
    auto halt = std::async(std::launch::async, [&] { return gateway.Host("halt", HaltMembers()); });
    const auto [seq, _] = HostRequest(pair.host);
    HostAnswer(pair.host, seq + 7U, HostRefusal("x"));
    EXPECT_EQ(CodeOfFuture(halt), "execution_control_delivery_uncertain");
  }
  {
    UrgentPair pair;
    static_cast<void>(HostRead(pair.host));
    const auto gateway = pair.Gateway();
    auto halt = std::async(std::launch::async, [&] { return gateway.Host("halt", HaltMembers()); });
    static_cast<void>(HostRequest(pair.host));
    HostHello(pair.host, link::catalog::kUrgentFrameSchemaVersion + 1U);
    try {
      static_cast<void>(halt.get());
      ADD_FAILURE() << "accepted over another schema version";
    } catch (const gw::GatewayError &error) {
      EXPECT_EQ(error.code(), "execution_control_delivery_uncertain");
      ASSERT_NE(error.error().cause, nullptr);
      EXPECT_EQ(error.error().cause->code, "link_schema_version_mismatch");
    }
  }
}

TEST(GatewayUrgentLink, SpeedNewestValueReplacesThePendingOneOfItsSelector) {
  UrgentPair pair;
  static_cast<void>(HostRead(pair.host));
  HostHello(pair.host);
  const auto gateway = pair.Gateway();
  // One speed request awaits its acceptance; two more for the same exact
  // selector wait unsent. Whichever came second replaces the first (OD-540).
  auto first = std::async(std::launch::async, [&] {
    return gateway.Host("set_runtime_scale_control", SpeedMembers("tool0", 0.5));
  });
  const auto [first_seq, first_command] = HostRequest(pair.host);
  EXPECT_EQ(Member(first_command, "command")->as_string(), "set_runtime_scale_control");
  auto second = std::async(std::launch::async, [&] {
    return gateway.Host("set_runtime_scale_control", SpeedMembers("tool1", 0.4));
  });
  auto third = std::async(std::launch::async, [&] {
    return gateway.Host("set_runtime_scale_control", SpeedMembers("tool1", 0.3));
  });
  // A Stop never waits for the speed slot.
  auto halt = std::async(std::launch::async, [&] { return gateway.Host("halt", HaltMembers()); });
  const auto [halt_seq, halt_command] = HostRequest(pair.host);
  EXPECT_EQ(Member(halt_command, "command")->as_string(), "halt");
  HostAnswer(pair.host, halt_seq, HostRefusal("halt_answer"));
  EXPECT_FALSE(Member(halt.get(), "ok")->as_bool());
  // Whichever of the two came first is answered superseded at once, while
  // the first still awaits its acceptance.
  const auto ready = [](std::future<CanonicalValue> &call) {
    return call.wait_for(std::chrono::milliseconds(1)) == std::future_status::ready;
  };
  while (!ready(second) && !ready(third)) {
  }
  auto &superseded = ready(second) ? second : third;
  auto &survivor = ready(second) ? third : second;
  EXPECT_EQ(CodeOfFuture(superseded), "runtime_scale_control_superseded");
  // The first is answered; then the survivor is sent.
  HostAnswer(pair.host, first_seq, HostRefusal("first"));
  EXPECT_FALSE(Member(first.get(), "ok")->as_bool());
  const auto [next_seq, next_command] = HostRequest(pair.host);
  EXPECT_EQ(Member(next_command, "command")->as_string(), "set_runtime_scale_control");
  HostAnswer(pair.host, next_seq, HostRefusal("next"));
  EXPECT_EQ(CodeOfFuture(survivor), "no error");
}

TEST(GatewayUrgentLink, InvalidSpeedIsRefusedBeforeItIsMerged) {
  UrgentPair pair;
  static_cast<void>(HostRead(pair.host));
  HostHello(pair.host);
  const auto gateway = pair.Gateway();
  auto members = SpeedMembers("tool0", 0.5);
  members.emplace_back("unknown_member", CanonicalValue(true));
  // OD-540 (4): refused by the encoder; nothing reaches the link.
  EXPECT_EQ(CodeOf([&] { (void)gateway.Host("set_runtime_scale_control", members); }),
            "execution_command_invalid");
  auto halt = std::async(std::launch::async, [&] { return gateway.Host("halt", HaltMembers()); });
  const auto [seq, command] = HostRequest(pair.host);
  EXPECT_EQ(seq, 1U);
  EXPECT_EQ(Member(command, "command")->as_string(), "halt");
  HostAnswer(pair.host, seq, HostRefusal("x"));
  static_cast<void>(halt.get());
}

// W2.2: the host answers `stop_program_selection` on the urgent link with the
// `stop` arm (the StopAccepted, execution_host_urgent_links.cpp), never the
// command's own arm. The caller still gets the full ProgramSelectionAccepted,
// read on the ordinary lane after the acceptance.
std::string HostUrgentStopAcceptance(const mc::StopAcceptedDTO &stop) {
  return HostReply([&](flatbuffers::FlatBufferBuilder &fbb) {
    return hd::Ok(link::Reply::stop,
                  link::CreateStopReply(fbb, hd::typed_values::WriteStopAccepted(fbb, stop)));
  });
}

std::string HostSelectionResult(const mc::ProgramExecutionSelectionAcceptedDTO &selection,
                                const std::vector<std::string> &groups) {
  // The writer takes views; `groups` outlives the reply it builds.
  const std::vector<std::string_view> group_views(groups.begin(), groups.end());
  return HostReply([&](flatbuffers::FlatBufferBuilder &fbb) {
    return hd::Ok(link::Reply::stop_program_selection,
                  link::CreateStopProgramSelectionReply(
                      fbb, hd::typed_values::WriteProgramSelectionAccepted(fbb, selection, group_views)));
  });
}

constexpr auto kSelectionStopKey = mc::RequestKey::Make(
    mc::RequestKeyClass::kInternal, 0U, static_cast<std::uint64_t>(mc::RequestKeyMinter::kHeadless), 1U);

CanonicalValue::Object SelectionStopMembers() {
  // The v4 selection acceptance changed independently of the v3 request.
  return {{"request",
           CanonicalValue(CanonicalValue::Object{
               {"schema_version", CanonicalValue("manyforge.program_execution_selection.v3")},
               {"request_context", CanonicalValue(CanonicalValue::Object{
                                       {"request_key", CanonicalValue(mc::RequestKeyText(kSelectionStopKey))},
                                       {"source_label", CanonicalValue("test")}})},
               {"program_run_id", CanonicalValue(7.0)},
               {"group_ids", CanonicalValue(CanonicalValue::Array{CanonicalValue("left"),
                                                                  CanonicalValue("right")})}})}};
}

/// One selection Stop: the urgent acceptance `urgent_stop` and the ordinary
/// lane's full result carrying `ordinary_stop`; returns the caller's result
/// (or the gateway error code) and the request the ordinary lane saw.
struct SelectionStopRun {
  std::string code{"no error"};
  CanonicalValue result;
  CanonicalValue ordinary_request;
  CanonicalValue urgent_request;
};

SelectionStopRun RunSelectionStop(const mc::StopAcceptedDTO &urgent_stop,
                                  const mc::StopAcceptedDTO &ordinary_stop) {
  RunRoot root;
  UrgentPair pair;
  static_cast<void>(HostRead(pair.host));  // the producer's Hello
  gw::GatewayConfig config{root.path(), root.path(), gw::AttributionTransport::kInternal,
                           std::chrono::milliseconds(2000)};
  config.urgent = pair.urgent;
  const gw::Gateway gateway(std::move(config));
  FakeOwner ordinary(root.path(), "execution-command.sock");
  mc::ProgramExecutionSelectionAcceptedDTO selection;
  selection.selected_node_indices = {1U, 3U, 5U};
  selection.stop = ordinary_stop;
  ordinary.Serve(HostSelectionResult(selection, {"left", "right"}));
  auto call = std::async(std::launch::async,
                         [&] { return gateway.Host("stop_program_selection", SelectionStopMembers()); });
  SelectionStopRun run;
  const auto [seq, command] = HostRequest(pair.host);
  run.urgent_request = command;
  HostHello(pair.host);
  // The real host's reply arm for this command: `stop`.
  HostAnswer(pair.host, seq, HostUrgentStopAcceptance(urgent_stop));
  try {
    run.result = call.get();
  } catch (const gw::GatewayError &error) {
    run.code = error.code();
  }
  run.ordinary_request = RequestView(ordinary.Request());
  return run;
}

mc::StopAcceptedDTO SelectionStopFixture(const std::uint64_t event_id, const mc::RequestReplayStatusDTO status) {
  mc::StopAcceptedDTO stop;
  stop.request_key = kSelectionStopKey;
  stop.event_id = mc::StopEventId(event_id);
  stop.requested = mc::StopKind::kGroups;
  stop.applied = mc::StopKind::kGroups;
  stop.replay_status = status;
  return stop;
}

const CanonicalValue &StopOf(const CanonicalValue &result) {
  return *Member(*Member(result, "accepted"), "stop");
}

TEST(GatewayUrgentLink, SelectionStopReturnsTheFullResultNotTheUrgentAcceptance) {
  // A new key: the urgent acceptance is accepted_new; the internal ordinary
  // call answers it as a replay, which the caller never sees.
  const auto run = RunSelectionStop(SelectionStopFixture(12U, mc::RequestReplayStatusDTO::kAcceptedNew),
                                    SelectionStopFixture(12U, mc::RequestReplayStatusDTO::kReplayedExact));
  ASSERT_EQ(run.code, "no error");
  EXPECT_TRUE(Member(run.result, "ok")->as_bool());
  EXPECT_EQ(Member(run.result, "command")->as_string(), "stop_program_selection");
  EXPECT_EQ(Member(run.ordinary_request, "command")->as_string(), "stop_program_selection");
  EXPECT_EQ(*Member(run.ordinary_request, "request"), *Member(run.urgent_request, "request"));
  // The full result: groups and selected indices, not the acceptance alone.
  const auto &accepted = *Member(run.result, "accepted");
  EXPECT_EQ(Member(accepted, "schema_version")->as_string(), "manyforge.program_execution_selection.v4");
  EXPECT_EQ(Member(accepted, "group_ids")->as_array().size(), 2U);
  EXPECT_EQ(Member(accepted, "selected_node_indices")->as_array().size(), 3U);
  EXPECT_EQ(Member(StopOf(run.result), "request_key")->as_string(), mc::RequestKeyText(kSelectionStopKey));
  EXPECT_EQ(Member(StopOf(run.result), "replay_status")->as_string(),
            mc::to_string(mc::RequestReplayStatusDTO::kAcceptedNew));
}

TEST(GatewayUrgentLink, SelectionStopRetryKeepsTheUrgentReplayStatus) {
  // The caller's own retry: the urgent acceptance says replayed_exact, whatever
  // the ordinary call says.
  const auto run = RunSelectionStop(SelectionStopFixture(12U, mc::RequestReplayStatusDTO::kReplayedExact),
                                    SelectionStopFixture(12U, mc::RequestReplayStatusDTO::kAcceptedNew));
  ASSERT_EQ(run.code, "no error");
  EXPECT_EQ(Member(StopOf(run.result), "replay_status")->as_string(),
            mc::to_string(mc::RequestReplayStatusDTO::kReplayedExact));
  EXPECT_EQ(Member(StopOf(run.result), "event_id")->as_number(), 12.0);
}

TEST(GatewayUrgentLink, SelectionStopOfAnotherEventIsATypedErrorNotAMerge) {
  const auto run = RunSelectionStop(SelectionStopFixture(12U, mc::RequestReplayStatusDTO::kAcceptedNew),
                                    SelectionStopFixture(13U, mc::RequestReplayStatusDTO::kReplayedExact));
  EXPECT_EQ(run.code, "execution_command_response_invalid");
}

TEST(GatewayUrgentLink, SelectionStopRefusedOnTheUrgentLinkIsThatRefusal) {
  RunRoot root;
  UrgentPair pair;
  static_cast<void>(HostRead(pair.host));
  gw::GatewayConfig config{root.path(), root.path(), gw::AttributionTransport::kInternal,
                           std::chrono::milliseconds(2000)};
  config.urgent = pair.urgent;
  const gw::Gateway gateway(std::move(config));
  auto call = std::async(std::launch::async,
                         [&] { return gateway.Host("stop_program_selection", SelectionStopMembers()); });
  const auto [seq, command] = HostRequest(pair.host);
  HostHello(pair.host);
  HostAnswer(pair.host, seq, HostRefusal("x"));
  // No ordinary read follows a refusal: the answer is the refusal.
  EXPECT_FALSE(Member(call.get(), "ok")->as_bool());
}

TEST(GatewayUrgentLink, WithoutALinkAnUrgentCommandIsRefused) {
  RunRoot root;
  const auto gateway = MakeGateway(root, gw::AttributionTransport::kInternal);
  EXPECT_EQ(CodeOf([&] { (void)gateway.Host("halt", HaltMembers()); }),
            "execution_owner_unavailable");
}

}  // namespace
