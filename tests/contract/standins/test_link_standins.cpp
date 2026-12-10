// The generated link stand-ins against each other (C13, OD-470 (ab)): each
// side keeps the link rules the real peers keep, and a message or answer the
// schema does not allow is recorded, never repaired.

#include "manyforge_contract/link_standin.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <thread>

namespace manyforge::contract {
namespace {

constexpr std::string_view kStart = "00000000000000a1";
/// The engine's owner-route bound in its Hello (manyforge_program_engine
/// event_loop.hpp kOwnerRoutes).
constexpr std::uint32_t kOwnerRoutes = 72U;

/// Both sides of one link over a socket pair, Hellos sent.
template <class Link>
struct Linked {
  Linked() : Linked(Socket::Pair()) {}
  explicit Linked(std::pair<Socket, Socket> ends)
      : engine(std::move(ends.first)), receiver(std::move(ends.second)) {
    EXPECT_TRUE(engine.Hello(kStart, kOwnerRoutes));
    EXPECT_TRUE(receiver.Hello(kStart));
  }
  EngineStandIn<Link> engine;
  ReceiverStandIn<Link> receiver;
};

TEST(LinkStandIns, EveryRequestRowNamesItsResultInTheSchema) {
  // The generated rows cover every request union value of each link.
  EXPECT_EQ(links::L1::kRows.size(), static_cast<std::size_t>(link::L1Request::MAX));
  EXPECT_EQ(links::L2::kRows.size(), static_cast<std::size_t>(link::L2Request::MAX));
  EXPECT_EQ(links::L3::kRows.size(), static_cast<std::size_t>(link::L3Request::MAX));
  EXPECT_EQ(links::ExecutionSocket::kRows.size(), static_cast<std::size_t>(link::Command::MAX));
}

TEST(LinkStandIns, AnL1RequestGetsItsResultInSequence) {
  Linked<links::L1> linked;
  auto &engine = linked.engine;
  auto &host = linked.receiver;
  const link::ElementIn robot{std::string_view("lite6_robot"), std::string_view("arm")};
  const link::CancelMembersIn cancel{7U, nullptr};
  const auto id = engine.Request(link::L1Request::robot_cancel, cancel, robot, 3U);
  ASSERT_TRUE(id.has_value());

  const auto *request = host.NextRequest();
  ASSERT_NE(request, nullptr);
  EXPECT_EQ(request->request_id(), *id);
  EXPECT_EQ(request->body_type(), link::L1Request::robot_cancel);
  ASSERT_NE(request->body_as_robot_cancel(), nullptr);
  EXPECT_EQ(request->body_as_robot_cancel()->target_request_id(), 7U);

  // A cancel completes: the schema gives it no `accepted`.
  const link::CancelResultIn result{link::CancelOutcome::cancelling};
  EXPECT_FALSE(host.Accept(*id, link::L1Accepted::robot_submit, result));
  // Only its own result value.
  EXPECT_FALSE(host.Result(*id, link::L1Result::robot_stop, result));
  EXPECT_TRUE(host.Result(*id, link::L1Result::robot_cancel, result));

  const auto *answer = engine.NextAnswer();
  ASSERT_NE(answer, nullptr);
  ASSERT_NE(answer->message_as_result(), nullptr);
  EXPECT_EQ(answer->message_as_result()->request_id(), *id);
  EXPECT_EQ(engine.outstanding(), 0U);
  EXPECT_TRUE(engine.violations().empty()) << engine.violations().front();
  EXPECT_TRUE(host.violations().empty()) << host.violations().front();
}

TEST(LinkStandIns, ARefusalEndsTheRequestWithATypedError) {
  Linked<links::L2> linked;
  auto &engine = linked.engine;
  auto &manager = linked.receiver;
  const link::L2ElementIn none{};
  const link::ManagerCellLatchCommandIn latch{};
  const auto id = engine.Request(link::L2Request::manager_cell_latch, latch, none);
  ASSERT_TRUE(id.has_value());
  ASSERT_NE(manager.NextRequest(), nullptr);
  EXPECT_TRUE(manager.Refuse(*id, "program_run_not_found", "no such run", "manager"));
  // One end per request.
  EXPECT_FALSE(manager.Result(*id, link::L2Result::manager_cell_latch, link::ManagerCellLatchResultIn{}));

  const auto *answer = engine.NextAnswer();
  ASSERT_NE(answer, nullptr);
  const auto *result = answer->message_as_result();
  ASSERT_NE(result, nullptr);
  ASSERT_NE(result->error(), nullptr);
  EXPECT_EQ(result->error()->code()->string_view(), "program_run_not_found");
  EXPECT_TRUE(engine.violations().empty()) << engine.violations().front();
}

TEST(LinkStandIns, EachRequestGetsOneEndInSendOrder) {
  // Two L3 requests, each ended once, in send order; a second end is refused.
  Linked<links::L3> linked;
  auto &engine = linked.engine;
  auto &receiver = linked.receiver;
  const link::L3ElementIn model{std::string_view("chat_model"), std::nullopt};
  const link::ModelCancelCommandIn cancel{1U};
  const auto first = engine.Request(link::L3Request::model_cancel, cancel, model, 4U);
  const auto second = engine.Request(link::L3Request::model_cancel, cancel, model, 4U);
  ASSERT_TRUE(first && second);
  ASSERT_NE(receiver.NextRequest(), nullptr);
  ASSERT_NE(receiver.NextRequest(), nullptr);
  EXPECT_TRUE(receiver.Result(*first, link::L3Result::model_cancel, link::ModelCancelResultIn{}));
  EXPECT_TRUE(receiver.Result(*second, link::L3Result::model_cancel, link::ModelCancelResultIn{}));
  ASSERT_NE(engine.NextAnswer(), nullptr);
  ASSERT_NE(engine.NextAnswer(), nullptr);
  EXPECT_TRUE(engine.violations().empty()) << engine.violations().front();
  EXPECT_FALSE(receiver.Result(*first, link::L3Result::model_cancel, link::ModelCancelResultIn{}));
}

TEST(LinkStandIns, AFrameThatDoesNotVerifyIsRecordedNotRead) {
  auto [engine, receiver] = Socket::Pair();
  ReceiverStandIn<links::L1> host(std::move(receiver));
  constexpr std::array<std::uint8_t, 12> kGarbage{8, 0, 0, 0, 'M', 'F', 'L', '1', 0xff, 0xff, 0xff, 0xff};
  ASSERT_TRUE(engine.Send(kGarbage));
  EXPECT_EQ(host.NextRequest(), nullptr);
  ASSERT_EQ(host.violations().size(), 1U);
}

TEST(LinkStandIns, AHelloOfAnotherSchemaVersionIsRecorded) {
  auto [engine_socket, receiver] = Socket::Pair();
  ReceiverStandIn<links::L1> host(std::move(receiver));
  link::Encoder encoder(links::L1::kEngineBytes, links::L1::kEngineOffsets, true);
  const link::HelloIn hello{link::Role::program_runner, kStart, links::L1::kSchemaVersion + 1U};
  ASSERT_TRUE(engine_socket.Send(EncodeFrame<links::L1>(encoder, links::L1::kHello, &hello)));
  engine_socket = Socket(-1);  // closes: NextRequest reads the hello, then the end
  EXPECT_EQ(host.NextRequest(), nullptr);
  ASSERT_EQ(host.violations().size(), 1U);
  EXPECT_NE(host.violations().front().find("schema version"), std::string::npos);
}

TEST(LinkStandIns, TheExecutionSocketAnswersACommandWithItsReply) {
  auto [client, server] = Socket::Pair();
  OneShotServer<links::ExecutionSocket> host(std::move(server));
  link::Encoder encoder(links::ExecutionCommandRoot::kBytes, links::ExecutionCommandRoot::kOffsets, true);
  const link::IdentityCommandIn identity{};
  link::ExecutionCommandIn command{};
  command.schema_version = links::ExecutionCommandRoot::kSchemaVersion;
  command.command = link::UnionIn<link::Command>{link::Command::identity, &identity};
  ASSERT_TRUE(client.Send(EncodeRoot<links::ExecutionCommandRoot>(encoder, command)));

  const auto *received = host.NextRequest();
  ASSERT_NE(received, nullptr);
  EXPECT_EQ(received->command_type(), link::Command::identity);
  const link::ExecutionIdentityIn facts{1U, kStart, std::string_view("cell"), {},
                                        std::string_view("graph"), std::string_view("bundle"),
                                        std::string_view("manyforge.execution_identity.v1")};
  const link::IdentityReplyIn reply{&facts};
  link::ExecutionReplyIn answer{};
  answer.schema_version = links::ExecutionReplyRoot::kSchemaVersion;
  answer.ok = true;
  answer.reply = {link::Reply::status, &reply};
  EXPECT_FALSE(host.Reply(answer));  // not the identity command's reply
  answer.reply = {link::Reply::identity, &reply};
  EXPECT_TRUE(host.Reply(answer));
  EXPECT_FALSE(host.Reply(answer));  // one reply per command
  EXPECT_TRUE(host.violations().empty());

  FrameReader<links::ExecutionReplyRoot> reader(links::ExecutionReplyRoot::kBytes);
  std::vector<std::string> violations;
  const auto *got = reader.Next(client, violations);
  ASSERT_NE(got, nullptr) << (violations.empty() ? std::string() : violations.front());
  EXPECT_TRUE(got->ok());
  EXPECT_EQ(got->reply_type(), link::Reply::identity);
}

// P1 (OD-470 (aw) N8, (bd) 95): a Hello each way on one persistent
// connection, then requests whose replies echo their request_id {slot,
// generation} beside status_sequence, in request order.
TEST(LinkStandIns, P1RepliesEchoTheirRequestIdInRequestOrder) {
  auto [manager_socket, engine_socket] = Socket::Pair();
  P1Client manager(std::move(manager_socket), P1Transport::kP1);
  P1Server engine(std::move(engine_socket), P1Transport::kP1);
  ASSERT_TRUE(manager.Hello(kStart));
  ASSERT_TRUE(engine.Hello(kStart));
  const link::P1NoMembersIn none{};
  const link::P1RequestIdIn first{3U, 7U};
  const link::P1RequestIdIn second{4U, 1U};
  ASSERT_TRUE(manager.Send(link::P1Command::health, none, &first));
  ASSERT_TRUE(manager.Send(link::P1Command::health, none, &second));

  for (const auto *sent : {&first, &second}) {
    const auto *request = engine.NextRequest();
    ASSERT_NE(request, nullptr);
    EXPECT_EQ(request->request_type(), link::P1Command::health);
    ASSERT_NE(request->request_id(), nullptr);
    EXPECT_EQ(request->request_id()->slot(), sent->slot);
    EXPECT_EQ(request->request_id()->generation(), sent->generation);
  }
  const link::P1HealthIn health{{}, {}, kStart, true, false};
  const link::P1DiagnosticHealthIn diagnostic{};
  EXPECT_FALSE(engine.Reply(link::P1Answer::diagnostic_health, diagnostic, 5U));  // health's reply is health
  EXPECT_TRUE(engine.Reply(link::P1Answer::health, health, 5U));
  EXPECT_TRUE(engine.Refuse("program_engine_busy", "busy", "program_runner", 6U));
  EXPECT_FALSE(engine.Reply(link::P1Answer::health, health, 6U));  // one reply per request

  const auto *reply = manager.NextReply();
  ASSERT_NE(reply, nullptr);
  ASSERT_NE(reply->request_id(), nullptr);
  EXPECT_EQ(reply->request_id()->slot(), first.slot);
  EXPECT_EQ(reply->status_sequence(), 5U);
  ASSERT_NE(reply->value_as_health(), nullptr);
  EXPECT_EQ(reply->value_as_health()->application_start_id()->string_view(), kStart);
  reply = manager.NextReply();
  ASSERT_NE(reply, nullptr);
  EXPECT_EQ(reply->request_id()->generation(), second.generation);
  EXPECT_FALSE(reply->ok());
  EXPECT_EQ(reply->status_sequence(), 6U);
  EXPECT_TRUE(manager.violations().empty()) << manager.violations().front();
  EXPECT_TRUE(engine.violations().empty()) << engine.violations().front();
}

TEST(LinkStandIns, AP1RequestWithoutItsRequestIdIsRecorded) {
  auto [manager_socket, engine_socket] = Socket::Pair();
  P1Client manager(std::move(manager_socket), P1Transport::kP1);
  P1Server engine(std::move(engine_socket), P1Transport::kP1);
  ASSERT_TRUE(manager.Hello(kStart));
  ASSERT_TRUE(manager.Send(link::P1Command::health, link::P1NoMembersIn{}));
  ASSERT_NE(engine.NextRequest(), nullptr);
  ASSERT_EQ(engine.violations().size(), 1U);
  EXPECT_EQ(engine.violations().front(), "a P1 request without its request_id");
}

// M1: one request per connection, the same frames, a Hello each way, no
// request_id.
TEST(LinkStandIns, AnM1RequestGetsItsReplyAfterAHelloEachWay) {
  auto ends = Socket::Pair();
  P1Server manager(std::move(ends.second), P1Transport::kM1);
  std::thread headless([&ends] {
    P1Client client(std::move(ends.first), P1Transport::kM1);
    ASSERT_TRUE(client.Hello(kStart));
    const auto *reply = client.Call(link::P1Command::health, link::P1NoMembersIn{});
    ASSERT_NE(reply, nullptr);
    EXPECT_EQ(reply->request_id(), nullptr);
    ASSERT_NE(reply->value_as_health(), nullptr);
    EXPECT_TRUE(client.violations().empty()) << client.violations().front();
  });
  ASSERT_TRUE(manager.Hello(kStart));
  const auto *request = manager.NextRequest();
  ASSERT_NE(request, nullptr);
  EXPECT_EQ(request->request_type(), link::P1Command::health);
  EXPECT_EQ(request->request_id(), nullptr);
  const link::P1HealthIn health{{}, {}, kStart, true, false};
  EXPECT_TRUE(manager.Reply(link::P1Answer::health, health, 2U));
  headless.join();
  EXPECT_TRUE(manager.violations().empty()) << manager.violations().front();
}

TEST(LinkStandIns, ARequestOfAnotherSchemaVersionIsRecorded) {
  auto [client, server] = Socket::Pair();
  OneShotServer<links::ManagerCommand> manager(std::move(server));
  link::Encoder encoder(links::ManagerCommandRequestRoot::kBytes, links::ManagerCommandRequestRoot::kOffsets,
                        false);
  const link::ApplyStatusCommandIn status{};
  link::ManagerCommandRequestIn request{};
  request.schema_version = links::ManagerCommandRequestRoot::kSchemaVersion + 1U;
  request.command = {link::ManagerCommandBody::apply_status, &status};
  ASSERT_TRUE(client.Send(EncodeRoot<links::ManagerCommandRequestRoot>(encoder, request)));
  ASSERT_NE(manager.NextRequest(), nullptr);
  ASSERT_EQ(manager.violations().size(), 1U);
  EXPECT_NE(manager.violations().front().find("schema version"), std::string::npos);
}

TEST(LinkStandIns, P3PairsEachProbeAndHeartbeatWithItsAck) {
  using P3 = links::P3;
  EXPECT_TRUE(ReplyFits<P3>(link::P3Message::probe, link::P3Message::probe_ack));
  EXPECT_TRUE(ReplyFits<P3>(link::P3Message::heartbeat, link::P3Message::heartbeat_ack));
  EXPECT_FALSE(ReplyFits<P3>(link::P3Message::probe, link::P3Message::heartbeat_ack));
  EXPECT_FALSE(ReplyFits<P3>(link::P3Message::heartbeat, link::P3Message::probe_ack));
  EXPECT_TRUE(ReplyFits<P3>(link::P3Message::probe, link::P3Message::error));  // the typed refusal
}

TEST(LinkStandIns, AStreamOpensWithOneHelloEachWay) {
  // P4: the engine's records stream to the Manager's historian.
  auto [engine_socket, manager_socket] = Socket::Pair();
  StreamStandIn<links::P4FrameRoot> engine(std::move(engine_socket), link::Role::program_runner,
                                           link::Role::manager);
  StreamStandIn<links::P4FrameRoot> manager(std::move(manager_socket), link::Role::manager,
                                            link::Role::program_runner);
  ASSERT_TRUE(engine.Hello(kStart));
  ASSERT_TRUE(manager.Hello(kStart));
  const engine_link::PlainError error("program_records_subscriber_exists", "one subscriber", "program_runner");
  ASSERT_TRUE(engine.Send(link::P4Message::error, link::ErrorFrameIn{&error.in()}));
  ASSERT_TRUE(engine.Hello(kStart));  // a second Hello: recorded by the reader
  const auto *frame = manager.Next();
  ASSERT_NE(frame, nullptr);
  ASSERT_NE(frame->message_as_error(), nullptr);
  EXPECT_EQ(frame->message_as_error()->error()->code()->string_view(), "program_records_subscriber_exists");
  EXPECT_TRUE(manager.violations().empty()) << manager.violations().front();
  ASSERT_NE(manager.Next(), nullptr);
  ASSERT_EQ(manager.violations().size(), 1U);
  EXPECT_EQ(manager.violations().front(), "a second hello");
}

TEST(LinkStandIns, AStreamHelloOfAnotherRoleOrVersionIsRecorded) {
  auto [engine_socket, manager_socket] = Socket::Pair();
  StreamStandIn<links::P2FrameRoot> manager(std::move(manager_socket), link::Role::manager,
                                            link::Role::program_runner);
  link::Encoder encoder(links::P2FrameRoot::kBytes, links::P2FrameRoot::kOffsets, false);
  const link::HelloIn hello{link::Role::headless, kStart, links::P2FrameRoot::kSchemaVersion + 1U};
  ASSERT_TRUE(engine_socket.Send(EncodeFrame<links::P2FrameRoot>(encoder, link::P2Message::hello, &hello)));
  engine_socket = Socket(-1);
  EXPECT_EQ(manager.Next(), nullptr);
  ASSERT_EQ(manager.violations().size(), 2U);
}

}  // namespace
}  // namespace manyforge::contract
