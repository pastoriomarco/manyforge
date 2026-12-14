// L3's connect at run start (model_link.hpp; S2.6): the receiver starts after
// the baseline, so the engine connects at the first run start whose Program
// has a model node, once; unreachable is a typed refusal of that run start
// with no timer and no retry. Real SEQPACKET socket pair; no sleep.

#include "engine_test_support.hpp"

#include "manyforge_program_engine/applied_reads.hpp"
#include "manyforge_program_engine/model_link.hpp"

#include <sys/socket.h>
#include <unistd.h>

#include <manyforge_private_stream/engine_link.hpp>

#include <optional>
#include <variant>

namespace {

using namespace manyforge::program_engine;
using namespace manyforge::program_engine::test;
using Object = CanonicalValue::Object;

/// The Applied Program's Program part as the engine reads it on L2 (its
/// AppliedProgramArtifact): a Sequence over one `node_id` leaf.
class Applied {
 public:
  explicit Applied(const std::string &node_id) {
    const auto node = [](const std::string &id, const std::string &kind, CanonicalValue::Array children) {
      return CanonicalValue(Object{{"children", CanonicalValue(std::move(children))},
                                   {"instance_id", CanonicalValue(id)},
                                   {"node_id", CanonicalValue(kind)},
                                   {"parameters", CanonicalValue(Object{})}});
    };
    const std::string revision = "sha256:" + std::string(64U, 'd');
    const CanonicalValue program(Object{
        {"api_version", CanonicalValue("manyforge.program.v5")},
        {"catalog", CanonicalValue(Object{{"api_version", CanonicalValue("manyforge.node_catalog.v4")},
                                          {"content_version", CanonicalValue("5.2.0")}})},
        {"program_profile", CanonicalValue("manyforge-cell-v1")},
        {"program_revision", CanonicalValue(revision)},
        {"tree", node("root", "sequence", {node("leaf", node_id, {})})}});
    namespace jv = manyforge::link::json_view;
    builder_.Finish(jv::FromJson(builder_, jv::TableIndex("AppliedProgramArtifact"),
                                 CanonicalValue(Object{{"program", program},
                                                       {"program_revision", CanonicalValue(revision)}})));
    applied_.Keep(AppliedProgram::Part::kProgram,
                  {reinterpret_cast<const char *>(builder_.GetBufferPointer()), builder_.GetSize()},
                  flatbuffers::GetRoot<manyforge::link::AppliedProgramArtifact>(builder_.GetBufferPointer()));
  }
  operator const AppliedProgram &() const { return applied_; }  // NOLINT(google-explicit-constructor)
  [[nodiscard]] const manyforge::link::ProgramDocument &program() const { return *applied_.program(); }

 private:
  flatbuffers::FlatBufferBuilder builder_;
  AppliedProgram applied_;
};

TEST(ModelLink, OnlyAProgramWithAModelNodeConnects) {
  EXPECT_TRUE(ProgramHasModelNodes(Applied("assistant.query_model").program()));
  EXPECT_FALSE(ProgramHasModelNodes(Applied("motion.move_to_pose").program()));
  FakeClock clock;
  RecordingLog log;
  EventLoop loop(clock, log);
  int connects = 0;
  ModelLinkPort port(
      [&connects]() -> std::variant<int, TypedError> {
        ++connects;
        return -1;
      },
      "00000000000000c3", loop);
  EXPECT_FALSE(port.ConnectFor(Applied("motion.move_to_pose")).has_value());
  EXPECT_EQ(connects, 0);
  EXPECT_FALSE(port.connected());
}

TEST(ModelLink, AnUnreachableReceiverRefusesThatRunStartTypedWithoutRetrying) {
  FakeClock clock;
  RecordingLog log;
  EventLoop loop(clock, log);
  int connects = 0;
  ModelLinkPort port(
      [&connects]() -> std::variant<int, TypedError> {
        ++connects;
        ErrorParts parts;
        parts.producer = "program_runner";
        return TypedError::Make("model_receiver_connection_lost", ErrorReason::link_not_made, parts);
      },
      "00000000000000c3", loop);
  const auto refused = port.ConnectFor(Applied("assistant.query_model"));
  ASSERT_TRUE(refused.has_value());
  EXPECT_EQ(refused->code(), "model_receiver_unavailable");
  // Its own details shape names the socket (error_details.fbs), and the
  // gateway's refusal is its cause (C18).
  ASSERT_EQ(refused->details_type(), manyforge::link::ErrorDetails::peer_transport);
  EXPECT_EQ(refused->error().details_as_peer_transport()->socket()->string_view(),
            manyforge::engine_link::kModelReceiverSocketName);
  ASSERT_NE(refused->cause(), nullptr);
  EXPECT_EQ(refused->cause()->code()->string_view(), "model_receiver_connection_lost");
  EXPECT_EQ(connects, 1);
  // A request with no link is refused as a lost connection, nothing sent.
  const auto sent = port.Send(OutgoingRequest{}, std::nullopt, nullptr);
  ASSERT_TRUE(std::holds_alternative<TypedError>(sent));
  EXPECT_EQ(std::get<TypedError>(sent).code(), "model_receiver_connection_lost");
  EXPECT_EQ(std::get<TypedError>(sent).producer(), "program_runner");
}

TEST(ModelLink, TheFirstModelRunStartConnectsOnceAndTheLinkIsKept) {
  FakeClock clock;
  RecordingLog log;
  EventLoop loop(clock, log);
  int pair[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair), 0);
  int connects = 0;
  ModelLinkPort port(
      [&]() -> std::variant<int, TypedError> {
        ++connects;
        return pair[0];
      },
      "00000000000000c3", loop);
  EXPECT_FALSE(port.ConnectFor(Applied("assistant.build_scene_selection")).has_value());
  EXPECT_FALSE(port.ConnectFor(Applied("assistant.query_model")).has_value());
  EXPECT_EQ(connects, 1);
  EXPECT_TRUE(port.connected());
  port.Close();
  ::close(pair[1]);
}

}  // namespace
