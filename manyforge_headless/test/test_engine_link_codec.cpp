// The engine link's typed envelope (engine_link.hpp, OD-470 (b), (j), (s),
// (v)): verification, hello, error frames and refusals, the received
// request's views, the request-id rule and the link profiles. Memory only:
// no socket, no thread, no clock.
//
// OD-487 (model §8.1): a link is one ordered, lossless connection; frames
// carry no transport sequence number and the version is checked once, at the
// hello. The receiver-frame numbering these tests once covered
// (NumberReceiverFrame, ReceiverSeqOf) is deleted with it.
//
// The JSON codec these tests once covered is deleted (WIRE-SWITCH-042 §1);
// each message's field-by-field form is the schema's (link_schema tests,
// test_link_schema_roundtrip.cpp / test_link_schema_fixtures.cpp).

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_link_schema/l1_encode.generated.hpp>
#include <manyforge_link_schema/l1_values_encode.generated.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include "manyforge_headless/gateway_core.hpp"

namespace {

namespace el = manyforge::engine_link;
namespace gw = manyforge::headless::gateway;
namespace ci = manyforge::content_identity;
namespace link = manyforge::link;
namespace catalog = manyforge::link::catalog;
using ci::CanonicalValue;

constexpr std::string_view kStart = "00000000000000a1";

/// The checkout root: this file is <root>/manyforge_headless/test/.
std::filesystem::path SourceRoot() {
  return std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
}

template <class Kind>
std::string L1(const std::size_t bytes, const std::size_t offsets, const Kind kind,
               const void *value) {
  link::Encoder encoder(bytes, offsets, false);
  encoder.Begin();
  const auto root = link::Encode(encoder, link::L1FrameIn{link::UnionIn<Kind>{kind, value}});
  EXPECT_FALSE(encoder.failed());
  const auto finished = encoder.Finish(root, "MFL1");
  return std::string(reinterpret_cast<const char *>(finished.data()), finished.size());
}

std::string Request(const std::uint64_t request_id, const std::optional<std::uint64_t> run) {
  const link::ElementIn element{std::string_view("lite6_robot"), std::string_view("arm")};
  const link::NodeAddressIn node{2U, std::string_view("move_1")};
  const link::CancelMembersIn cancel{3U, nullptr, {}};
  link::L1RequestFrameIn frame{};
  frame.request_id = request_id;
  frame.program_run_id = run;
  frame.node = run.has_value() ? &node : nullptr;
  frame.element = &element;
  frame.body = link::UnionIn<link::L1Request>{link::L1Request::target_cancel, &cancel};
  return L1(catalog::kL1FrameRequestBytes, catalog::kL1FrameRequestOffsets,
            link::L1Message::request, &frame);
}

/// The carried error is the one sent: its canonical JSON (code, reason,
/// details arm and members, producer, cause, external text) is `expected`.
void ExpectSameError(const link::LinkError &carried, const std::string_view expected) {
  EXPECT_EQ(link::schema_json::CanonicalJsonOf(&carried, "LinkError"), expected);
}

TEST(EngineLinkEnvelope, AHelloNamesTheRoleThisApplicationStartTheSchemaVersionAndTheOwnerRoutes) {
  for (const auto which : {el::Link::kL1, el::Link::kL2, el::Link::kL3}) {
    const auto bytes = el::EncodeHello(which, el::Role::program_runner, kStart, 12U);
    ASSERT_TRUE(el::Verify(which, bytes));
    const auto *hello = el::HelloOf(which, bytes);
    ASSERT_NE(hello, nullptr);
    EXPECT_EQ(hello->schema_version(), el::SchemaVersion(which));
    EXPECT_EQ(hello->owner_routes(), 12U);
    EXPECT_EQ(el::CheckHello(which, *hello, el::Role::program_runner, kStart),
              el::HelloCheck::kAccepted);
    EXPECT_EQ(el::CheckHello(which, *hello, el::Role::manager, kStart),
              el::HelloCheck::kWrongRole);
    EXPECT_EQ(el::CheckHello(which, *hello, el::Role::program_runner, "00000000000000a2"),
              el::HelloCheck::kOtherApplicationStart);
    EXPECT_EQ(el::ErrorOf(which, bytes), nullptr);
  }
  // Another schema version is refused first, whatever else the hello says.
  const link::HelloIn other{link::Role::manager, std::string_view("00000000000000b2"),
                            el::SchemaVersion(el::Link::kL1) + 1U, 0U};
  const auto bytes = L1(catalog::kL1FrameRequestBytes, catalog::kL1FrameRequestOffsets,
                        link::L1Message::hello, &other);
  ASSERT_TRUE(el::Verify(el::Link::kL1, bytes));
  EXPECT_EQ(el::CheckHello(el::Link::kL1, *el::HelloOf(el::Link::kL1, bytes),
                           el::Role::program_runner, kStart),
            el::HelloCheck::kSchemaVersionMismatch);
  EXPECT_EQ(el::kSchemaVersionMismatchCode, "link_schema_version_mismatch");
}

TEST(EngineLinkEnvelope, RolesHaveTheirWireNames) {
  EXPECT_EQ(el::RoleName(el::Role::program_runner), "program_runner");
  EXPECT_EQ(el::RoleName(el::Role::execution_host), "execution_host");
  EXPECT_EQ(el::RoleName(el::Role::manager), "manager");
  EXPECT_EQ(el::RoleName(el::Role::model_receiver), "model_receiver");
}

TEST(EngineLinkEnvelope, OnlyAMessageOfTheLinksRootVerifies) {
  // OD-470 (s): strict; the old envelope violations are frames that do not
  // verify.
  EXPECT_FALSE(el::Verify(el::Link::kL1, std::string_view()));
  EXPECT_FALSE(el::Verify(el::Link::kL1, std::string_view("[]")));
  EXPECT_FALSE(el::Verify(
      el::Link::kL1,
      std::string_view("{\"api_version\":\"manyforge.engine_link.v2\",\"type\":\"request\"}")));
  const auto request = Request(1U, 7U);
  EXPECT_TRUE(el::Verify(el::Link::kL1, request));
  // Another link's identifier.
  EXPECT_FALSE(el::Verify(el::Link::kL2, request));
  EXPECT_FALSE(el::Verify(el::Link::kL3, request));
  // A truncated message.
  EXPECT_FALSE(el::Verify(el::Link::kL1, std::string_view(request).substr(0U, request.size() / 2U)));
}

TEST(EngineLinkEnvelope, AnErrorFrameAndARefusalCarryTheirTypedError) {
  link::ErrorDetailsSizeLimitIn capacity;
  capacity.bound = 0;
  capacity.element = link::ErrorDetailsSizeLimitElement::target;
  // OD-596: the refused target's identity, two 128-byte identities and the
  // slash (the `key` bound of 257).
  const std::string key = std::string(128U, 'c') + "/" + std::string(128U, 't');
  capacity.key = key;
  auto error = el::CodeError("engine_link_capacity_exceeded", link::ErrorReason::run_routes_full, "kernel");
  error.details = {link::ErrorDetails::size_limit, &capacity};
  const std::string expected =
      R"({"code":"engine_link_capacity_exceeded","details":{"bound":0,"element":"target","key":")" + key +
      R"("},"producer":"kernel","reason":"run_routes_full"})";
  const auto frame = el::EncodeErrorFrame(el::Link::kL1, error);
  ASSERT_TRUE(frame.has_value());
  ASSERT_TRUE(el::Verify(el::Link::kL1, *frame));
  const auto *carried = el::ErrorOf(el::Link::kL1, *frame);
  ASSERT_NE(carried, nullptr);
  ExpectSameError(*carried, expected);

  auto refusal = el::EncodeRefusal(el::Link::kL1, 4U, error);
  ASSERT_TRUE(refusal.has_value());
  ASSERT_TRUE(el::Verify(el::Link::kL1, *refusal));
  EXPECT_EQ(el::ErrorOf(el::Link::kL1, *refusal), nullptr);  // a result, not an error frame
  const auto *result = flatbuffers::GetRoot<link::L1Frame>(refusal->data())->message_as_result();
  ASSERT_NE(result, nullptr);
  EXPECT_EQ(result->request_id(), 4U);
  EXPECT_EQ(result->value(), nullptr);
  ASSERT_NE(result->error(), nullptr);
  ExpectSameError(*result->error(), expected);

  // A key one byte past its bound is the producer's defect: nothing to send.
  const std::string over_key = key + "x";
  capacity.key = over_key;
  EXPECT_FALSE(el::EncodeErrorFrame(el::Link::kL1, error).has_value());
  EXPECT_FALSE(el::EncodeRefusal(el::Link::kL1, 1U, error).has_value());
  capacity.key = key;

  // External text past its capacity is the producer's defect: nothing to send.
  const std::string text(el::kMaximumHostFrameBytes, 'x');
  link::ExternalTextIn over{text, false};
  error.external_text = &over;
  EXPECT_FALSE(el::EncodeErrorFrame(el::Link::kL1, error).has_value());
  EXPECT_FALSE(el::EncodeRefusal(el::Link::kL1, 1U, error).has_value());
}

// OD-596: the request's element ids are identities (128 bytes): the 129th
// byte is refused at encoding, so a refusal key never exceeds 128 + 1 + 128.
TEST(EngineLinkEnvelope, AnElementIdentityOverItsCapacityIsRefusedAtEncoding) {
  const auto encode = [](const std::size_t component_bytes, const std::size_t target_bytes) {
    const std::string component(component_bytes, 'c');
    const std::string target(target_bytes, 't');
    const link::ElementIn element{component, target};
    const link::CancelMembersIn cancel{3U, nullptr, {}};
    link::L1RequestFrameIn frame{};
    frame.request_id = 1U;
    frame.element = &element;
    frame.body = link::UnionIn<link::L1Request>{link::L1Request::target_cancel, &cancel};
    link::Encoder encoder(catalog::kL1FrameRequestBytes, catalog::kL1FrameRequestOffsets, false);
    encoder.Begin();
    static_cast<void>(link::Encode(encoder, link::L1FrameIn{link::UnionIn<link::L1Message>{link::L1Message::request, &frame}}));
    return encoder.error();
  };
  EXPECT_EQ(encode(128U, 128U), link::EncodeError::kNone);
  EXPECT_EQ(encode(129U, 1U), link::EncodeError::kCapacityExceeded);
  EXPECT_EQ(encode(1U, 129U), link::EncodeError::kCapacityExceeded);
}

TEST(EngineLinkEnvelope, AReceivedRequestGivesItsTypedViews) {
  const el::ReceivedRequest run(el::Link::kL1, Request(3U, 7U));
  EXPECT_EQ(run.link(), el::Link::kL1);
  EXPECT_EQ(run.request_id(), 3U);
  EXPECT_EQ(run.program_run_id(), std::optional<std::uint64_t>(7U));
  ASSERT_NE(run.l1(), nullptr);
  EXPECT_EQ(run.l2(), nullptr);
  EXPECT_EQ(run.l3(), nullptr);
  ASSERT_NE(run.l1()->node(), nullptr);
  EXPECT_EQ(run.l1()->node()->node_instance_id()->string_view(), "move_1");
  EXPECT_EQ(run.l1()->body_type(), link::L1Request::target_cancel);
  // Work outside a run, and a request that is no node's action: both absent.
  const el::ReceivedRequest manual(el::Link::kL1, Request(4U, std::nullopt));
  EXPECT_EQ(manual.program_run_id(), std::nullopt);
  EXPECT_EQ(manual.l1()->node(), nullptr);
  EXPECT_NE(el::L1RequestOf(Request(1U, 7U)), nullptr);
  // OD-499 (62) B13: no cross-link assertion (L2RequestOf on an L1 frame):
  // the caller verifies the link first (engine_link.cpp reads a verified
  // message without its file identifier).
}

TEST(EngineLinkEnvelope, TheThreeBoundsAreTheContractsAndTheGatewaysOwn) {
  // Contract §1, "Framing": engine frames 1 MiB, host frames 4 MiB, Manager
  // frames the largest artifact plus the envelope, the one-shot sockets'
  // bounds; the generated catalog's bounds are the same numbers.
  EXPECT_EQ(el::kMaximumEngineFrameBytes, gw::kMaximumExecutionPacketBytes);
  EXPECT_EQ(el::kMaximumHostFrameBytes, gw::kMaximumExecutionResponseBytes);
  EXPECT_EQ(el::kMaximumManagerFrameBytes, gw::kMaximumManagerMessageBytes);
  EXPECT_EQ(el::kMaximumManagerFrameBytes, ci::kMaximumArtifactMessageBytes);
  EXPECT_EQ(el::kMaximumManagerFrameBytes, 16U * 1024U * 1024U + 64U * 1024U);
  EXPECT_EQ(el::kMaximumEngineFrameBytes, catalog::kL1FrameRequestBytes);
  EXPECT_EQ(el::kMaximumHostFrameBytes, catalog::kL1FrameAnswerBytes);
  EXPECT_EQ(el::kMaximumManagerFrameBytes, catalog::kL2FrameAnswerBytes);
  EXPECT_EQ(el::kMaximumModelReceiverFrameBytes, catalog::kL3FrameAnswerBytes);
}

// S1.6, ordering R1 for facts that name a request, by typed fact: F1 and F9
// only while the request is open (after its accepted, before its result); F4
// also after the result, never for a request not sent; the others name no
// request. The engine applies the rule to its routes (EventLoop::Admit).
TEST(EngineLinkSequence, EachFactKindHasItsRequestRule) {
  EXPECT_EQ(el::FactRequestRuleOf(link::L1Fact::watch_matched), el::FactRequestRule::kWhileOpen);
  EXPECT_EQ(el::FactRequestRuleOf(link::L1Fact::job), el::FactRequestRule::kWhileOpen);
  EXPECT_EQ(el::FactRequestRuleOf(link::L1Fact::operation_assessment),
            el::FactRequestRule::kAfterSent);
  for (const auto fact :
       {link::L1Fact::run_scope, link::L1Fact::rule_state, link::L1Fact::system_value,
        link::L1Fact::cell, link::L1Fact::gripper_status, link::L1Fact::reset_position_capability,
        link::L1Fact::value_source_ready, link::L1Fact::stop_record})
    EXPECT_EQ(el::FactRequestRuleOf(fact), el::FactRequestRule::kNone);
}

TEST(EngineLinkProfiles, CodesAreTheContractsAndEveryOneIsCatalogued) {
  EXPECT_EQ(el::kExecutionHostLink.connection_lost_code, "execution_owner_connection_lost");
  EXPECT_EQ(el::kManagerLink.connection_lost_code, "manager_connection_lost");
  EXPECT_EQ(el::kModelReceiverLink.connection_lost_code, "model_receiver_connection_lost");
  EXPECT_EQ(el::kExecutionHostLink.socket_name, "execution-engine.sock");
  EXPECT_EQ(el::kManagerLink.socket_name, "manager-engine.sock");
  EXPECT_EQ(el::kExecutionHostLink.maximum_receiver_frame_bytes, el::kMaximumHostFrameBytes);
  EXPECT_EQ(el::kManagerLink.maximum_receiver_frame_bytes, el::kMaximumManagerFrameBytes);
  EXPECT_EQ(el::kExecutionHostReceiver.maximum_frame_bytes, el::kMaximumHostFrameBytes);
  EXPECT_EQ(el::kManagerReceiver.maximum_frame_bytes, el::kMaximumManagerFrameBytes);
  EXPECT_EQ(el::kExecutionHostLink.link, el::Link::kL1);
  EXPECT_EQ(el::kManagerLink.link, el::Link::kL2);
  EXPECT_EQ(el::kModelReceiverLink.link, el::Link::kL3);

  std::ifstream file(SourceRoot() / "manyforge_core/resources/error_catalog.tsv");
  ASSERT_TRUE(file.good());
  std::set<std::string> catalogued;
  for (std::string line; std::getline(file, line);)
    if (!line.empty() && line.front() != '#')
      catalogued.insert(line.substr(0U, line.find('\t')));
  std::set<std::string> codes{std::string(el::kStaleApplicationStartCode),
                              std::string(el::kSchemaVersionMismatchCode)};
  for (const auto &link_profile : {el::kExecutionHostLink, el::kManagerLink, el::kModelReceiverLink})
    for (const auto code : {link_profile.connection_lost_code, link_profile.request_invalid_code,
                            link_profile.request_oversized_code, link_profile.frame_invalid_code,
                            link_profile.frame_oversized_code})
      codes.emplace(code);
  for (const auto &receiver :
       {el::kExecutionHostReceiver, el::kManagerReceiver, el::kModelReceiverReceiver})
    for (const auto code : {receiver.frame_invalid_code, receiver.frame_oversized_code,
                            receiver.frame_too_large_code, receiver.own_frame_invalid_code})
      codes.emplace(code);
  for (const auto &code : codes)
    EXPECT_TRUE(catalogued.contains(code)) << code;
}

}  // namespace
