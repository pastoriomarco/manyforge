// S2.8: reference tests ported after their slices (PHASE0-TEST-INVENTORY.md,
// area "Node semantics"; S2.3's node actions). Each keeps its reference's
// expected result; the mechanism words drop. A fake link answers by hand;
// no sleep.

#include "node_action_test_support.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue OutputSignal() {
  return Obj({{"component_id", Text("plc")}, {"signal_name", Text("do1")}});
}

// KEEP-AS-REFERENCE test_io_output_node.py::test_non_boolean_value_is_refused_before_any_write
// (both parameters: 1 and "true"): refused, and nothing is written.
// OD-493: node parameters are typed (the generated `IoSetOutputParameters`
// has `value` as a bool), so the engine makes no runtime type check of a
// literal: a non-boolean `value` is refused when the authored parameters
// are read into the typed table, before any node (and any write) exists.
TEST(SetOutputReference, ANonBooleanValueIsRefusedBeforeAnyWrite) {
  const auto kind = params::KindOf("io.set_output");
  ASSERT_TRUE(kind.has_value());
  for (const CanonicalValue &value : {Num(1.0), Text("true")}) {
    params::Parameters typed;
    const params::Result refused =
        params::FromCanonicalValue(*kind, Obj({{"signal", OutputSignal()}, {"value", value}}), typed);
    ASSERT_TRUE(refused.has_value());
    EXPECT_EQ(refused->code, params::ValueProblem::kWrongType);
    EXPECT_EQ(refused->member, "value");
  }
}

// KEEP-AS-REFERENCE test_io_output_node.py::test_unknown_result_without_a_typed_error_is_an_invalid_reply:
// an `unknown` result without its typed error is no success, and the one
// write is never sent again.
TEST(SetOutputReference, AnUnknownResultWithoutATypedErrorIsNoSuccessAndIsNeverResent) {
  Rig rig;
  auto action = rig.Make("io.set_output", {{"signal", OutputSignal()}, {"value", Flag(true)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep ended = JudgeAct(*action, context, ResultOf(context, context.LastRef(), {{"result", Obj({{"outcome", Text("unknown")}})}}));
  EXPECT_TRUE(ended.failed());
  EXPECT_EQ(context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE test_operator_nodes.py::test_held_groups_are_requested_once_and_the_answer_waits_for_the_stop:
// the held groups' Stop is requested once; an answer before the Stop's
// result keeps the node running; the Stop's result then decides.
TEST(OperatorChoiceReference, HeldGroupsAreRequestedOnceAndTheAnswerWaitsForTheStop) {
  Rig rig;
  const CanonicalValue options =
      Arr({Obj({{"option_id", Text("continue")}, {"label", Text("Continue")}, {"result", Text("success")}})});
  auto action = rig.Make("operator.request_choice", {{"message", Text("Continue?")},
                                                      {"options", options},
                                                      {"hold_motion", Arr({Text("arm")})}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "stop_program_selection");
  EXPECT_EQ(Member(Member(context.Last().members, "request").as_object(), "group_ids"), Arr({Text("arm")}));
  const RequestRef stop = context.LastRef();
  const LeafStep answered = JudgeAct(*action,
      context, Command{7U, NodeAddress{"n1", 1U}, "answer_operator_question", {{"option_id", Text("continue")}}});
  EXPECT_TRUE(answered.running());  // the Stop has not completed yet
  EXPECT_EQ(context.sent.size(), 1U);  // requested once
  EXPECT_TRUE(JudgeAct(*action, context, ResultOf(context, stop)).succeeded());
  EXPECT_EQ(context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE test_gripper_wait.py::test_stopping_a_running_wait_reports_interrupted_never_failure:
// a running wait ended early ends in place (shown interrupted), never as a
// failure, and sends nothing.
TEST(GripperWaitReference, EndingARunningWaitEndsItWithoutAFailure) {
  Rig rig;
  auto action = rig.Make("gripper.wait_for_status",
                         {{"target", Target("gripper", "jaw")}, {"expected_state", Text("reached")}, {"timeout_s", Num(5.0)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_TRUE(action->End(context).ended());
  EXPECT_TRUE(context.sent.empty());
}

}  // namespace
}  // namespace manyforge::program_engine::test
