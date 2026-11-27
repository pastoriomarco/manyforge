// The engine link's envelope (manyforge.engine_link.v1): frames, codec,
// bounds, sequence rules and link profiles (engine_link.hpp). Memory only: no
// socket, no thread, no clock.

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <variant>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include "manyforge_headless/gateway_core.hpp"

namespace {

namespace el = manyforge::engine_link;
namespace gw = manyforge::headless::gateway;
namespace ci = manyforge::content_identity;
using ci::CanonicalValue;
using Object = CanonicalValue::Object;

el::Request MotionRequest(const std::uint64_t id) {
  return el::Request{
      id,
      7U,
      el::NodeAddress{"move_1", 2U},
      Object{{"command_target_id", CanonicalValue("arm")},
             {"component_id", CanonicalValue("lite6")},
             {"kind", CanonicalValue("robot")}},
      "submit",
      Object{{"operation", CanonicalValue(Object{})}}};
}

/// The member names of a frame's JSON root.
std::set<std::string> Names(const std::string &bytes) {
  std::set<std::string> names;
  const auto root = ci::parse_canonical_json(bytes);
  for (const auto &[name, value] : root.as_object())
    names.insert(name);
  return names;
}

std::string Frame(const std::string &members) {
  return "{\"api_version\":\"manyforge.engine_link.v1\"," + members + "}";
}

/// The checkout root: this file is <root>/manyforge_headless/test/.
std::filesystem::path SourceRoot() {
  return std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
}

TEST(EngineLinkCodec, EveryFrameRoundTripsAsCanonicalJson) {
  const el::Hello hello{el::Role::kExecutionHost, "00000000000000a1"};
  const auto request = MotionRequest(1U);
  const el::Accepted accepted{1U, 1U, Object{{"operation_id", CanonicalValue(4.0)}}};
  const el::Result ok{2U, 1U, Object{{"outcome", CanonicalValue("success")}}};
  const el::Result refused{3U, 1U,
                           el::LinkError{"participant_engine_busy", "busy",
                                         Object{{"reason", CanonicalValue("x")}},
                                         "kernel"}};
  const el::Fact fact{4U, "run_scope", Object{{"program_run_id", CanonicalValue(7.0)}},
                      Object{{"frozen", CanonicalValue(false)}}};
  const el::ErrorFrame error{el::LinkError{"execution_command_invalid", "bad", {}, "kernel"}};

  for (const auto &bytes : {el::EncodeFrame(hello), el::EncodeFrame(request),
                            el::EncodeFrame(accepted), el::EncodeFrame(ok),
                            el::EncodeFrame(refused), el::EncodeFrame(fact),
                            el::EncodeFrame(error)})
    EXPECT_EQ(ci::canonical_json(ci::parse_canonical_json(bytes)), bytes);

  EXPECT_EQ(std::get<el::Request>(el::DecodeEngineFrame(el::EncodeFrame(request))),
            request);
  EXPECT_EQ(std::get<el::Hello>(el::DecodeEngineFrame(el::EncodeFrame(hello))), hello);
  EXPECT_EQ(std::get<el::ErrorFrame>(el::DecodeEngineFrame(el::EncodeFrame(error))),
            error);
  const auto bound = el::kMaximumHostFrameBytes;
  EXPECT_EQ(std::get<el::Accepted>(el::DecodeReceiverFrame(el::EncodeFrame(accepted), bound)),
            accepted);
  EXPECT_EQ(std::get<el::Result>(el::DecodeReceiverFrame(el::EncodeFrame(ok), bound)), ok);
  EXPECT_EQ(std::get<el::Result>(el::DecodeReceiverFrame(el::EncodeFrame(refused), bound)),
            refused);
  EXPECT_FALSE(refused.ok());
  EXPECT_EQ(std::get<el::Fact>(el::DecodeReceiverFrame(el::EncodeFrame(fact), bound)), fact);
  EXPECT_EQ(std::get<el::Hello>(el::DecodeReceiverFrame(el::EncodeFrame(hello), bound)),
            hello);
}

TEST(EngineLinkCodec, FramesCarryExactlyTheContractsMembers) {
  using Set = std::set<std::string>;
  EXPECT_EQ(Names(el::EncodeFrame(MotionRequest(1U))),
            (Set{"api_version", "command", "element", "members", "node",
                 "program_run_id", "request_id", "type"}));
  EXPECT_EQ(Names(el::EncodeFrame(el::Accepted{1U, 1U, {}})),
            (Set{"api_version", "request_id", "seq", "type", "value"}));
  EXPECT_EQ(Names(el::EncodeFrame(el::Result{1U, 1U, Object{}})),
            (Set{"api_version", "ok", "request_id", "seq", "type", "value"}));
  EXPECT_EQ(Names(el::EncodeFrame(el::Result{1U, 1U, el::LinkError{"c", "", {}, "p"}})),
            (Set{"api_version", "error", "ok", "request_id", "seq", "type"}));
  EXPECT_EQ(Names(el::EncodeFrame(el::Fact{1U, "cell", {}, {}})),
            (Set{"api_version", "fact", "seq", "subject", "type", "value"}));
  EXPECT_EQ(Names(el::EncodeFrame(el::Hello{el::Role::kProgramRunner, "a"})),
            (Set{"api_version", "application_start_id", "role", "type"}));

  // Work outside a run, and a request that is no node's action: both null.
  auto manual = MotionRequest(3U);
  manual.program_run_id.reset();
  manual.node.reset();
  const auto root = ci::parse_canonical_json(el::EncodeFrame(manual));
  EXPECT_TRUE(root.find_object_member("program_run_id")->is_null());
  EXPECT_TRUE(root.find_object_member("node")->is_null());
  EXPECT_EQ(root.find_object_member("api_version")->as_string(),
            "manyforge.engine_link.v1");
  EXPECT_EQ(std::get<el::Request>(el::DecodeEngineFrame(el::EncodeFrame(manual))), manual);
}

TEST(EngineLinkCodec, RolesHaveTheirWireNames) {
  EXPECT_EQ(el::RoleName(el::Role::kProgramRunner), "program_runner");
  EXPECT_EQ(el::RoleName(el::Role::kExecutionHost), "execution_host");
  EXPECT_EQ(el::RoleName(el::Role::kManager), "manager");
  EXPECT_EQ(el::RoleName(el::Role::kModelReceiver), "model_receiver");
}

TEST(EngineLinkCodec, EnvelopeViolationsAreRefused) {
  const std::string request_members =
      "\"command\":\"submit\",\"element\":{\"kind\":\"robot\"},\"members\":{},"
      "\"node\":null,\"program_run_id\":null,";
  const auto engine = [](const std::string &bytes) {
    return el::DecodeEngineFrame(bytes);
  };
  // The well-formed frame, then each violation.
  EXPECT_NO_THROW(static_cast<void>(
      engine(Frame(request_members + "\"request_id\":1,\"type\":\"request\""))));
  for (const auto &bytes : {
           std::string("{\"api_version\":\"manyforge.engine_link.v0\",\"type\":\"request\"}"),
           std::string("[]"),
           std::string("{\"type\":\"request\" }"),
           Frame(request_members + "\"request_id\":0,\"type\":\"request\""),
           Frame(request_members + "\"request_id\":1.5,\"type\":\"request\""),
           Frame(request_members + "\"request_id\":9007199254740992,\"type\":\"request\""),
           Frame(request_members + "\"request_id\":\"1\",\"type\":\"request\""),
           Frame("\"command\":\"submit\",\"element\":{\"kind\":\"robot\"},\"extra\":1,"
                 "\"members\":{},\"node\":null,\"program_run_id\":null,"
                 "\"request_id\":1,\"type\":\"request\""),
           Frame("\"command\":\"submit\",\"element\":{},\"members\":{},\"node\":null,"
                 "\"program_run_id\":null,\"request_id\":1,\"type\":\"request\""),
           Frame("\"command\":\"\",\"element\":{\"kind\":\"robot\"},\"members\":{},"
                 "\"node\":null,\"program_run_id\":null,\"request_id\":1,\"type\":\"request\""),
           Frame("\"command\":\"submit\",\"element\":{\"kind\":\"robot\"},\"members\":{},"
                 "\"node\":{\"node_attempt_id\":0,\"node_instance_id\":\"n\"},"
                 "\"program_run_id\":null,\"request_id\":1,\"type\":\"request\""),
           Frame("\"request_id\":1,\"seq\":1,\"type\":\"accepted\",\"value\":{}"),
           Frame("\"application_start_id\":\"a\",\"role\":\"robot\",\"type\":\"hello\""),
       })
    EXPECT_THROW(static_cast<void>(engine(bytes)), el::EnvelopeViolation) << bytes;

  const auto receiver = [](const std::string &bytes) {
    return el::DecodeReceiverFrame(bytes, el::kMaximumHostFrameBytes);
  };
  EXPECT_NO_THROW(static_cast<void>(
      receiver(Frame("\"ok\":true,\"request_id\":1,\"seq\":1,\"type\":\"result\",\"value\":{}"))));
  for (const auto &bytes : {
           // ok and its member disagree.
           Frame("\"error\":{\"code\":\"c\",\"details\":{},\"message\":\"\",\"producer\":\"p\"},"
                 "\"ok\":true,\"request_id\":1,\"seq\":1,\"type\":\"result\""),
           Frame("\"ok\":false,\"request_id\":1,\"seq\":1,\"type\":\"result\",\"value\":{}"),
           Frame("\"ok\":1,\"request_id\":1,\"seq\":1,\"type\":\"result\",\"value\":{}"),
           // An error object without its producer.
           Frame("\"error\":{\"code\":\"c\",\"details\":{},\"message\":\"\"},"
                 "\"ok\":false,\"request_id\":1,\"seq\":1,\"type\":\"result\""),
           Frame("\"ok\":true,\"request_id\":1,\"seq\":0,\"type\":\"result\",\"value\":{}"),
           Frame("\"request_id\":1,\"seq\":1,\"type\":\"accepted\",\"value\":[]"),
           Frame("\"fact\":\"\",\"seq\":1,\"subject\":{},\"type\":\"fact\",\"value\":{}"),
           Frame("\"fact\":\"cell\",\"seq\":1,\"type\":\"fact\",\"value\":{}"),
           // An engine frame on the receiver's side.
           Frame("\"command\":\"submit\",\"element\":{\"kind\":\"robot\"},\"members\":{},"
                 "\"node\":null,\"program_run_id\":null,\"request_id\":1,\"type\":\"request\""),
       })
    EXPECT_THROW(static_cast<void>(receiver(bytes)), el::EnvelopeViolation) << bytes;
}

TEST(EngineLinkCodec, EncodingRefusesWhatItCannotWrite) {
  auto request = MotionRequest(0U);
  EXPECT_THROW(static_cast<void>(el::EncodeFrame(request)), el::EnvelopeViolation);
  request = MotionRequest(el::kMaximumSafeInteger + 1U);
  EXPECT_THROW(static_cast<void>(el::EncodeFrame(request)), el::EnvelopeViolation);
  request = MotionRequest(1U);
  request.element = Object{{"component_id", CanonicalValue("lite6")}};
  EXPECT_THROW(static_cast<void>(el::EncodeFrame(request)), el::EnvelopeViolation);
  request = MotionRequest(1U);
  request.command.clear();
  EXPECT_THROW(static_cast<void>(el::EncodeFrame(request)), el::EnvelopeViolation);
  EXPECT_THROW(static_cast<void>(el::EncodeFrame(el::Accepted{0U, 1U, {}})),
               el::EnvelopeViolation);
  EXPECT_THROW(static_cast<void>(el::EncodeFrame(el::Fact{1U, "", {}, {}})),
               el::EnvelopeViolation);
}

TEST(EngineLinkCodec, TheThreeBoundsAreTheContractsAndTheGatewaysOwn) {
  // Contract §1, "Framing": engine frames 1 MiB, host frames 4 MiB, Manager
  // frames the largest artifact plus the envelope, the one-shot sockets' bounds.
  EXPECT_EQ(el::kMaximumEngineFrameBytes, gw::kMaximumExecutionPacketBytes);
  EXPECT_EQ(el::kMaximumHostFrameBytes, gw::kMaximumExecutionResponseBytes);
  // S1.10: a Manager answer on L2 is bounded as its one-shot reply message
  // (continuation packets), at the canonical JSON ceiling: the largest
  // stored artifact (16 MiB) plus a 64 KiB envelope.
  EXPECT_EQ(el::kMaximumManagerFrameBytes, gw::kMaximumManagerMessageBytes);
  EXPECT_EQ(el::kMaximumManagerFrameBytes, ci::kMaximumArtifactMessageBytes);
  EXPECT_EQ(el::kMaximumManagerFrameBytes, 16U * 1024U * 1024U + 64U * 1024U);

  auto request = MotionRequest(1U);
  request.members = Object{
      {"blob", CanonicalValue(std::string(el::kMaximumEngineFrameBytes, 'x'))}};
  const auto bytes = el::EncodeFrame(request);
  EXPECT_GT(bytes.size(), el::kMaximumEngineFrameBytes);
  EXPECT_THROW(static_cast<void>(el::DecodeEngineFrame(bytes)), el::EnvelopeViolation);
  EXPECT_NO_THROW(static_cast<void>(el::DecodeEngineFrame(bytes, bytes.size())));

  const auto result = el::EncodeFrame(el::Result{
      1U, 1U, Object{{"blob", CanonicalValue(std::string(el::kMaximumManagerFrameBytes, 'x'))}}});
  EXPECT_THROW(static_cast<void>(el::DecodeReceiverFrame(result, el::kMaximumManagerFrameBytes)),
               el::EnvelopeViolation);
}

TEST(EngineLinkSequence, ReceiverFramesKeepSeqAndNameOutstandingRequests) {
  el::ReceiverSequence sequence;
  sequence.Sent(MotionRequest(1U));
  sequence.Sent(MotionRequest(2U));
  EXPECT_EQ(sequence.outstanding(), 2U);
  EXPECT_FALSE(sequence.Admit(el::Accepted{1U, 1U, {}}).has_value());
  EXPECT_FALSE(sequence.Admit(el::Fact{2U, "run_scope", {}, {}}).has_value());
  EXPECT_FALSE(sequence.Admit(el::Result{3U, 1U, Object{}}).has_value());
  EXPECT_EQ(sequence.outstanding(), 1U);

  // A gap, a duplicate, an unknown request, a second accepted, a second
  // result, a second hello: each is a violation and changes nothing.
  EXPECT_TRUE(sequence.Admit(el::Fact{5U, "cell", {}, {}}).has_value());
  EXPECT_TRUE(sequence.Admit(el::Fact{3U, "cell", {}, {}}).has_value());
  EXPECT_TRUE(sequence.Admit(el::Result{4U, 9U, Object{}}).has_value());
  EXPECT_TRUE(sequence.Admit(el::Result{4U, 1U, Object{}}).has_value());
  EXPECT_TRUE(sequence.Admit(el::Accepted{4U, 9U, {}}).has_value());
  EXPECT_TRUE(sequence.Admit(el::Hello{el::Role::kExecutionHost, "a"}).has_value());
  EXPECT_FALSE(sequence.Admit(el::Accepted{4U, 2U, {}}).has_value());
  EXPECT_TRUE(sequence.Admit(el::Accepted{5U, 2U, {}}).has_value());
  // An error frame has no seq: the link closes on it.
  EXPECT_FALSE(sequence.Admit(el::ErrorFrame{}).has_value());

  sequence.Sent(MotionRequest(3U));
  const auto outstanding = sequence.TakeOutstanding();
  ASSERT_EQ(outstanding.size(), 2U);
  EXPECT_EQ(outstanding[0],
            (el::OutstandingRequest{2U, 7U, el::NodeAddress{"move_1", 2U}, true}));
  EXPECT_EQ(outstanding[1].request_id, 3U);
  EXPECT_FALSE(outstanding[1].accepted);
  EXPECT_EQ(sequence.outstanding(), 0U);
}

// S1.6, ordering R1 for facts that name a request: F1, F2, F9, F11, F13 and
// F14 only between the request's accepted and its result; F4, F10, F15 and
// F16 also after the result (contract §3.2, R5, R6), never for a request
// not sent; a fact naming no request is not checked.
TEST(EngineLinkSequence, FactsNamingARequestKeepOrderingR1) {
  const auto named = [](const double id) { return Object{{"request_id", CanonicalValue(id)}}; };
  el::ReceiverSequence sequence;
  sequence.Sent(MotionRequest(1U));
  sequence.Sent(MotionRequest(2U));
  std::uint64_t seq = 0U;
  const auto admit = [&](std::string fact, Object subject) {
    auto violation = sequence.Admit(el::Fact{seq + 1U, std::move(fact), std::move(subject), {}});
    if (!violation) ++seq;
    return violation;
  };
  // Before the accepted: refused, F4 included.
  EXPECT_TRUE(admit(std::string(el::kFactWatchMatched), named(1)).has_value());
  EXPECT_TRUE(admit(std::string(el::kFactOperationAssessment), named(1)).has_value());
  ASSERT_FALSE(sequence.Admit(el::Accepted{++seq, 1U, {}}).has_value());
  EXPECT_FALSE(admit(std::string(el::kFactWatchMatched), named(1)).has_value());
  EXPECT_FALSE(admit(std::string(el::kFactOperationAssessment), named(1)).has_value());
  // A subject without a request id, or one never sent.
  EXPECT_TRUE(admit(std::string(el::kFactJob), {}).has_value());
  EXPECT_TRUE(admit(std::string(el::kFactJob), named(9)).has_value());
  EXPECT_TRUE(admit(std::string(el::kFactLateFailure), named(9)).has_value());
  ASSERT_FALSE(sequence.Admit(el::Result{++seq, 1U, Object{}}).has_value());
  // After the result.
  EXPECT_TRUE(admit(std::string(el::kFactWatchMatched), named(1)).has_value());
  EXPECT_TRUE(admit(std::string(el::kFactTriggerFired), named(1)).has_value());
  EXPECT_FALSE(admit(std::string(el::kFactOperationAssessment), named(1)).has_value());
  EXPECT_FALSE(admit(std::string(el::kFactTriggerResult), named(1)).has_value());
  EXPECT_FALSE(admit(std::string(el::kFactLateFailure), named(1)).has_value());
  // A `prepare` has no accepted: its F10 comes after its result.
  EXPECT_FALSE(admit(std::string(el::kFactPreparationDiscarded), named(2)).has_value());
  // Facts naming no request.
  EXPECT_FALSE(admit(std::string(el::kFactCell), {}).has_value());
  EXPECT_FALSE(admit(std::string(el::kFactCommit), Object{{"robot", CanonicalValue("arm")}})
                   .has_value());
  EXPECT_EQ(el::FactRequestRuleOf(el::kFactRunScope), el::FactRequestRule::kNone);
  EXPECT_EQ(el::FactRequestRuleOf(el::kFactBlendNotPossible), el::FactRequestRule::kWhileOpen);
}

TEST(EngineLinkSequence, RequestIdsStrictlyIncrease) {
  el::EngineSequence sequence;
  EXPECT_FALSE(sequence.Admit(MotionRequest(1U)).has_value());
  // Strictly increasing; a gap is allowed (a request refused before sending
  // took no id, but the rule does not need +1).
  EXPECT_FALSE(sequence.Admit(MotionRequest(3U)).has_value());
  EXPECT_TRUE(sequence.Admit(MotionRequest(3U)).has_value());
  EXPECT_TRUE(sequence.Admit(MotionRequest(2U)).has_value());
  EXPECT_FALSE(sequence.Admit(MotionRequest(4U)).has_value());
}

TEST(EngineLinkSequence, HelloNamesTheRoleAndThisApplicationStart) {
  const el::Hello hello{el::Role::kProgramRunner, "00000000000000a1"};
  EXPECT_EQ(el::CheckHello(hello, el::Role::kProgramRunner, "00000000000000a1"),
            el::HelloCheck::kAccepted);
  EXPECT_EQ(el::CheckHello(hello, el::Role::kManager, "00000000000000a1"),
            el::HelloCheck::kWrongRole);
  EXPECT_EQ(el::CheckHello(hello, el::Role::kProgramRunner, "00000000000000a2"),
            el::HelloCheck::kOtherApplicationStart);
}

TEST(EngineLinkProfiles, CodesAreTheContractsAndEveryOneIsCatalogued) {
  EXPECT_EQ(el::kExecutionHostLink.connection_lost_code, "execution_owner_connection_lost");
  EXPECT_EQ(el::kManagerLink.connection_lost_code, "manager_connection_lost");
  EXPECT_EQ(el::kExecutionHostLink.socket_name, "execution-engine.sock");
  EXPECT_EQ(el::kManagerLink.socket_name, "manager-engine.sock");
  EXPECT_EQ(el::kExecutionHostLink.maximum_receiver_frame_bytes, el::kMaximumHostFrameBytes);
  EXPECT_EQ(el::kManagerLink.maximum_receiver_frame_bytes, el::kMaximumManagerFrameBytes);
  EXPECT_EQ(el::kExecutionHostReceiver.maximum_frame_bytes, el::kMaximumHostFrameBytes);
  EXPECT_EQ(el::kManagerReceiver.maximum_frame_bytes, el::kMaximumManagerFrameBytes);

  std::ifstream file(SourceRoot() / "manyforge_core/resources/error_catalog.tsv");
  ASSERT_TRUE(file.good());
  std::set<std::string> catalogued;
  for (std::string line; std::getline(file, line);)
    if (!line.empty() && line.front() != '#')
      catalogued.insert(line.substr(0U, line.find('\t')));
  std::set<std::string> codes{std::string(el::kStaleApplicationStartCode),
                              "model_receiver_connection_lost"};
  for (const auto &link : {el::kExecutionHostLink, el::kManagerLink})
    for (const auto code : {link.connection_lost_code, link.request_invalid_code,
                            link.request_oversized_code, link.frame_invalid_code,
                            link.frame_oversized_code})
      codes.emplace(code);
  for (const auto &receiver : {el::kExecutionHostReceiver, el::kManagerReceiver})
    for (const auto code : {receiver.frame_invalid_code, receiver.frame_oversized_code,
                            receiver.frame_too_large_code})
      codes.emplace(code);
  for (const auto &code : codes)
    EXPECT_TRUE(catalogued.contains(code)) << code;
}

}  // namespace
