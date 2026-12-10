// S2.8: reference tests of manyforge_behavior/tests/test_io_output_node.py
// ported to the engine's `io.set_output` action (S2.3; node_actions.cpp
// SetOutputAction). The others of the file are in test_node_actions.cpp and
// test_reference_ports.cpp. A fake link answers by hand; no sleep.

#include "node_action_test_support.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue OutputSignal() {
  return Obj({{"component_id", Text("plc")}, {"signal_name", Text("do1")}});
}

// KEEP-AS-REFERENCE test_io_output_node.py::test_adapter_settles_on_the_one_call
// (the three cases): the node ends on its one write: success; a failed
// result with its code; a lost connection is a failure
// (`owner_request_failed` in the reference). One request each.
TEST(SetOutputReference, AdapterSettlesOnTheOneCall) {
  {
    Rig rig;
    auto action = rig.Make("io.set_output", {{"signal", OutputSignal()}, {"value", Flag(true)}});
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    EXPECT_TRUE(JudgeAct(*action, context, ResultOf(context, context.LastRef(), {{"result", Obj({{"outcome", Text("succeeded")}})}}))
                    .succeeded());
    EXPECT_EQ(context.sent.size(), 1U);
  }
  {
    Rig rig;
    auto action = rig.Make("io.set_output", {{"signal", OutputSignal()}, {"value", Flag(true)}});
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const LeafStep failed = JudgeAct(*action,
        context, ResultOf(context, context.LastRef(),
                          {{"result", Obj({{"outcome", Text("failed")},
                                           {"error", Obj({{"code", Text("io_output_acceptance_unknown")},
                                                          {"message", Text("unknown")}})}})}}));
    ASSERT_TRUE(failed.failed());
    EXPECT_EQ(failed.failure()->code(), "io_output_acceptance_unknown");
    EXPECT_EQ(context.sent.size(), 1U);
  }
  {
    Rig rig;
    auto action = rig.Make("io.set_output", {{"signal", OutputSignal()}, {"value", Flag(true)}});
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const LeafStep failed = JudgeAct(*action, context, LinkLost{LinkId::kExecutionHost, nullptr});
    ASSERT_TRUE(failed.failed());
    EXPECT_EQ(failed.failure()->code(), "owner_request_failed");
    EXPECT_EQ(context.sent.size(), 1U);
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test
