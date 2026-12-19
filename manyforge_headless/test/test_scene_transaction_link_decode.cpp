// The Manager's typed decoder of the L2 `scene_commit` transaction
// (scene_transaction_link_decode.cpp, OD-499 (47)): a request the scene's
// canonical codec writes, carried as the link's typed table, decodes to the
// same request; the shared request rules refuse in both decoders alike.

#include "scene_transaction_link_decode.hpp"

#include <gtest/gtest.h>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_link_schema/l2_generated.h>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_scene/scene_transaction_codec.hpp>

#include <flatbuffers/flatbuffers.h>

#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::headless {
namespace {

namespace core = manyforge::core;
namespace ci = manyforge::content_identity;
namespace sj = manyforge::link::schema_json;

const std::string kDigestA = "sha256:" + std::string(64U, 'a');
const std::string kDigestB = "sha256:" + std::string(64U, 'b');

core::SceneTransactionRequestDTO Request(core::SceneOperationRequestDTO operation) {
  core::SceneTransactionRequestDTO request{
      core::PublicRequestContextDTO{*core::ParseRequestKey(std::string(32U, '0')),
                                    "program_runner"},
      core::RequestAttributionDTO{core::RequestTransportDTO::kHttp,
                                  core::RequestAssuranceDTO::kExternallyAuthenticated,
                                  "operator-1"},
      core::ProjectionRevisionDTO{core::RetainedBundleId("bundle-1"),
                                  core::GraphRevision("graph-1"),
                                  core::SceneRevision{core::SceneId(kDigestA), 7U,
                                                      core::ContentDigest(kDigestB)}},
      std::move(operation),
      core::AdmissionGeneration(3U),
  };
  return request;
}

/// The canonical bytes as the link's typed table (the schema's reader), in
/// `builder`.
const link::SceneTransactionRequest &Typed(flatbuffers::FlatBufferBuilder &builder,
                                           const std::string &bytes) {
  const auto value = ci::parse_canonical_json(bytes);
  builder.Finish(flatbuffers::Offset<link::SceneTransactionRequest>(
      sj::FromCanonicalValue(builder, sj::TableIndex("SceneTransactionRequest"), value).o));
  return *flatbuffers::GetRoot<link::SceneTransactionRequest>(builder.GetBufferPointer());
}

void ExpectRoundTrip(const core::SceneTransactionRequestDTO &request) {
  const auto bytes = scene::EncodeCanonicalSceneTransactionRequest(request);
  flatbuffers::FlatBufferBuilder builder;
  const auto &typed = Typed(builder, bytes);
  const auto decoded = detail::DecodeSceneTransactionRequest(typed);
  EXPECT_EQ(scene::EncodeCanonicalSceneTransactionRequest(decoded), bytes);
  EXPECT_EQ(scene::EncodeCanonicalSceneTransactionRequest(
                scene::DecodeCanonicalSceneTransactionRequest(bytes)),
            bytes);
}

TEST(SceneTransactionLinkDecode, AnAddWithMassAndCallerRoundTrips) {
  auto request = Request(core::AddObjectRequestDTO{
      core::SceneResourceId("box_1"),
      core::BoxShapeDTO{{0.1, 0.2, 0.3}},
      {},
      core::CellSceneFrameRefDTO{core::CellId("cell-a")},
      1.5,
  });
  request.request_id = "req-1";
  request.request_transport = "http";
  ExpectRoundTrip(request);
}

// Q-10: a ws or mcp attribution round trips, without an address (3 members)
// and with one (4 members); a bad address is refused by both decoders.
TEST(SceneTransactionLinkDecode, WsAndMcpAttributionsRoundTripWithAndWithoutAClientAddress) {
  for (const auto transport : {core::RequestTransportDTO::kWs, core::RequestTransportDTO::kMcp})
    for (const char *address : {"", "192.168.1.7", "2001:db8::1"}) {
      auto request = Request(core::AddObjectRequestDTO{
          core::SceneResourceId("box_1"), core::BoxShapeDTO{{0.1, 0.2, 0.3}}, {},
          core::CellSceneFrameRefDTO{core::CellId("cell-a")}, 1.5});
      request.attribution.transport = transport;
      if (*address != '\0') request.attribution.client_address = *core::ParseClientAddress(address);
      const auto bytes = scene::EncodeCanonicalSceneTransactionRequest(request);
      const auto members = ci::parse_canonical_json(bytes)
                               .find_object_member("attribution")
                               ->as_object()
                               .size();
      EXPECT_EQ(members, *address == '\0' ? 3U : 4U) << address;
      ExpectRoundTrip(request);
    }
}

TEST(SceneTransactionLinkDecode, ABadClientAddressIsRefusedByTheCodec) {
  auto request = Request(core::AddObjectRequestDTO{
      core::SceneResourceId("box_1"), core::BoxShapeDTO{{0.1, 0.2, 0.3}}, {},
      core::CellSceneFrameRefDTO{core::CellId("cell-a")}, 1.5});
  request.attribution.client_address = *core::ParseClientAddress("192.168.1.7");
  auto bytes = scene::EncodeCanonicalSceneTransactionRequest(request);
  const auto at = bytes.find("192.168.1.7");
  ASSERT_NE(at, std::string::npos);
  bytes.replace(at, 11U, "testclient!");
  EXPECT_THROW(static_cast<void>(scene::DecodeCanonicalSceneTransactionRequest(bytes)),
               std::exception);
}

TEST(SceneTransactionLinkDecode, AnAttachWithItsGraspLostResponseRoundTrips) {
  core::AttachCarriedObjectRequestDTO attach{
      core::CarriedObjectAttachmentId("attach-1"),
      core::SceneResourceId("box_1"),
      core::ControllableComponentId("gripper"),
      core::CommandTargetId("arm"),
      core::FrameRoleId("tcp"),
      {core::CollisionBodyRoleId("finger_left")},
      {core::ComponentAttachmentRevision("rev-1")},
      core::CarriedObjectGraspLostBoundDTO{0.01, 0.1},
      core::GraspLostResponseDTO{false, true, std::string("lost"), false},
      core::ControllableComponentId("gripper"),
  };
  ExpectRoundTrip(Request(std::move(attach)));
}

TEST(SceneTransactionLinkDecode, ADetachAtCurrentPoseRoundTrips) {
  ExpectRoundTrip(Request(core::DetachCarriedObjectAtCurrentPoseRequestDTO{
      core::CarriedObjectAttachmentId("attach-1"),
      core::CarriedObjectAttachmentRevision("rev-2"),
      core::SceneResourceId("box_1"),
      core::ControllableComponentId("gripper"),
      core::CommandTargetId("arm"),
  }));
}

/// A zero mesh index is omitted from the canonical row, so the typed decoder
/// must accept its absence as zero (as for ObservedSetMembership).
TEST(SceneTransactionLinkDecode, AnObservedSetReplacementRoundTrips) {
  auto request = Request(core::ReplaceObservedSetRequestDTO{
      core::ControllableComponentId("camera"),
      2U,
      {{core::SceneResourceId("camera.part.2.0"),
        core::Pose3DTO{{0.1, 0.2, 0.3}, {0.0, 0.0, 0.0, 1.0}}, 1U},
       {core::SceneResourceId("camera.part.2.1"),
        core::Pose3DTO{{0.4, 0.5, 0.6}, {0.0, 0.0, 0.0, 1.0}}, 0U}},
  });
  request.expected_admission_generation.reset();
  ExpectRoundTrip(request);
}

/// A table that carries the zero mesh index explicitly decodes to the same
/// request as one that omits it.
TEST(SceneTransactionLinkDecode, AnExplicitZeroMeshIndexDecodesAsAnOmittedOne) {
  auto request = Request(core::ReplaceObservedSetRequestDTO{
      core::ControllableComponentId("camera"),
      2U,
      {{core::SceneResourceId("camera.part.2.0"),
        core::Pose3DTO{{0.1, 0.2, 0.3}, {0.0, 0.0, 0.0, 1.0}}, 0U}},
  });
  request.expected_admission_generation.reset();
  const auto bytes = scene::EncodeCanonicalSceneTransactionRequest(request);
  auto explicit_zero = bytes;
  const auto at = explicit_zero.find("{\"pose_in_cell\"");
  ASSERT_NE(at, std::string::npos);
  explicit_zero.insert(at + 1U, "\"mesh_index\":0,");
  const auto mesh_index = [](const link::SceneTransactionRequest &typed) {
    return typed.operation_as_replace_observed_set()->objects()->Get(0)->mesh_index();
  };
  flatbuffers::FlatBufferBuilder omitted_builder;
  const auto &omitted = Typed(omitted_builder, bytes);
  EXPECT_FALSE(mesh_index(omitted).has_value());
  flatbuffers::FlatBufferBuilder explicit_builder;
  const auto &typed = Typed(explicit_builder, explicit_zero);
  ASSERT_TRUE(mesh_index(typed).has_value());
  EXPECT_EQ(*mesh_index(typed), 0U);
  EXPECT_EQ(scene::EncodeCanonicalSceneTransactionRequest(detail::DecodeSceneTransactionRequest(typed)),
            bytes);
  EXPECT_EQ(scene::EncodeCanonicalSceneTransactionRequest(
                scene::DecodeCanonicalSceneTransactionRequest(explicit_zero)),
            bytes);
}

/// The shared rules (scene_transaction_rules.hpp) refuse what the schema's
/// kinds allow, in the typed decoder as in the canonical one.
TEST(SceneTransactionLinkDecode, TheSharedRulesRefuseInBothDecoders) {
  auto request = Request(core::AddObjectRequestDTO{
      core::SceneResourceId("box_1"),
      core::BoxShapeDTO{{0.1, 0.2, 0.3}},
      {},
      core::CellSceneFrameRefDTO{core::CellId("cell-a")},
      1.5,
  });
  auto bytes = scene::EncodeCanonicalSceneTransactionRequest(request);
  const auto at = bytes.find("\"mass_kg\":1.5");
  ASSERT_NE(at, std::string::npos);
  bytes.replace(at, 13U, "\"mass_kg\":-1");
  EXPECT_THROW(static_cast<void>(scene::DecodeCanonicalSceneTransactionRequest(bytes)),
               std::invalid_argument);
  flatbuffers::FlatBufferBuilder builder;
  const auto &typed = Typed(builder, bytes);
  EXPECT_THROW(static_cast<void>(detail::DecodeSceneTransactionRequest(typed)),
               std::invalid_argument);

  request.request_id = "not valid!";
  request.request_transport = "http";
  const auto caller = scene::EncodeCanonicalSceneTransactionRequest(request);
  EXPECT_THROW(static_cast<void>(scene::DecodeCanonicalSceneTransactionRequest(caller)),
               std::invalid_argument);
  flatbuffers::FlatBufferBuilder other;
  EXPECT_THROW(static_cast<void>(detail::DecodeSceneTransactionRequest(Typed(other, caller))),
               std::invalid_argument);
}

}  // namespace
}  // namespace manyforge::headless
