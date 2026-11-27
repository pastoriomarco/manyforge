// L3's connect at run start (model_link.hpp; S2.6): the receiver starts after
// the baseline, so the engine connects at the first run start whose Program
// has a model node, once; unreachable is a typed refusal of that run start
// with no timer and no retry. Real SEQPACKET socket pair; no sleep.

#include "engine_test_support.hpp"

#include "manyforge_program_engine/model_link.hpp"

#include <sys/socket.h>
#include <unistd.h>

#include <stdexcept>
#include <variant>

namespace {

using namespace manyforge::program_engine;
using namespace manyforge::program_engine::test;
using Object = CanonicalValue::Object;

Object Applied(const std::string &node_id) {
  const CanonicalValue leaf(Object{{"node_id", CanonicalValue(node_id)}});
  const CanonicalValue tree(Object{{"node_id", CanonicalValue("sequence")},
                                   {"children", CanonicalValue(CanonicalValue::Array{leaf})}});
  return {{"program", CanonicalValue(Object{{"tree", tree}})}};
}

TEST(ModelLink, OnlyAProgramWithAModelNodeConnects) {
  EXPECT_TRUE(ProgramHasModelNodes(Applied("assistant.query_model")));
  EXPECT_FALSE(ProgramHasModelNodes(Applied("motion.move_to_pose")));
  FakeClock clock;
  CountingWaiter waiter;
  EngineInbox inbox(clock, waiter);
  int connects = 0;
  ModelLinkPort port([&connects]() -> int { ++connects; return -1; }, "00000000000000c3", inbox);
  EXPECT_FALSE(port.ConnectFor(Applied("motion.move_to_pose")).has_value());
  EXPECT_EQ(connects, 0);
  EXPECT_FALSE(port.connected());
}

TEST(ModelLink, AnUnreachableReceiverRefusesThatRunStartTypedWithoutRetrying) {
  FakeClock clock;
  CountingWaiter waiter;
  EngineInbox inbox(clock, waiter);
  int connects = 0;
  ModelLinkPort port(
      [&connects]() -> int {
        ++connects;
        throw std::runtime_error("no such socket");
      },
      "00000000000000c3", inbox);
  const auto refused = port.ConnectFor(Applied("assistant.query_model"));
  ASSERT_TRUE(refused.has_value());
  EXPECT_EQ(refused->code, "model_receiver_unavailable");
  EXPECT_EQ(connects, 1);
  // A request with no link is refused as a lost connection, nothing sent.
  const auto sent = port.Send(manyforge::engine_link::Request{});
  ASSERT_TRUE(std::holds_alternative<manyforge::engine_link::LinkError>(sent));
  EXPECT_EQ(std::get<manyforge::engine_link::LinkError>(sent).code, "model_receiver_connection_lost");
}

TEST(ModelLink, TheFirstModelRunStartConnectsOnceAndTheLinkIsKept) {
  FakeClock clock;
  CountingWaiter waiter;
  EngineInbox inbox(clock, waiter);
  int pair[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair), 0);
  int connects = 0;
  ModelLinkPort port([&]() -> int { ++connects; return pair[0]; }, "00000000000000c3", inbox);
  EXPECT_FALSE(port.ConnectFor(Applied("assistant.build_scene_selection")).has_value());
  EXPECT_FALSE(port.ConnectFor(Applied("assistant.query_model")).has_value());
  EXPECT_EQ(connects, 1);
  EXPECT_TRUE(port.connected());
  port.Close();
  ::close(pair[1]);
}

}  // namespace
