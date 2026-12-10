// S2.8: reference tests of manyforge_behavior/tests/test_tcp_immediate_receipts.py
// ported to the engine's `motion.set_tcp` and motion actions (S2.3;
// node_actions.cpp SetTcpAction, MotionAction). The reference parsed
// today's Kernel receipt in the Python client; the engine gets the robot
// element's typed answer (contract §1), so what stays is the outcome: a
// refusal is the node's failure with the element's code and details
// unchanged, and it is never re-sent. A fake link answers by hand.

#include "node_action_test_support.hpp"

#include <algorithm>

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue::Object SetTcp() {
  return {{"target", Target()}, {"tcp", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})}};
}

/// Set TCP refused with `details`: the node's failure.
[[nodiscard]] NodeFailure RefusedSetTcp(const CanonicalValue::Object &details) {
  Rig rig;
  auto action = rig.Make("motion.set_tcp", SetTcp());
  auto context = rig.Context();
  EXPECT_TRUE(action->Enter(context).running());
  const LeafStep failed = JudgeAct(*action, context, RefusalOf(context.LastRef(), "execution_rejected", details));
  EXPECT_TRUE(failed.failed());
  EXPECT_EQ(context.sent.size(), 1U);  // never re-sent
  return failed.failure().value_or(NodeFailure{});
}

const std::string kKey = "c0" + std::string(28U, '0') + "01";

// KEEP-AS-REFERENCE test_tcp_immediate_receipts.py::test_no_receipt_remains_a_pre_admission_refusal.
TEST(TcpImmediateReceiptsReference, NoReceiptRemainsAPreAdmissionRefusal) {
  const NodeFailure failure = RefusedSetTcp({{"reason", Text("set_tcp_unavailable")}});
  EXPECT_EQ(failure.code(), "execution_rejected");
  EXPECT_EQ(Member(PresentedDetails(failure), "reason"), Text("set_tcp_unavailable"));
}

// KEEP-AS-REFERENCE test_tcp_immediate_receipts.py::test_non_admitted_receipt_remains_pre_admission_refusal
// (the three receipts): the details reach the node unchanged.
TEST(TcpImmediateReceiptsReference, NonAdmittedReceiptRemainsPreAdmissionRefusal) {
  const std::vector<CanonicalValue::Object> receipts{
      // OD-491 (157): a code without a details shape of its own carries its
      // other members as text (the fallback arm's rest_members).
      // Written in the canonical member order the details are presented in.
      {{"immediate_step", Text("unexpected")}, {"operation_id", Text("1")}, {"request_key", Text(kKey)}},
      {{"operation_id", Text("1")}, {"request_key", Text(kKey)}},
      {{"immediate_step", Text("refused")}, {"request_key", Text(kKey)}},
  };
  for (const auto &details : receipts) {
    const NodeFailure failure = RefusedSetTcp(details);
    EXPECT_EQ(failure.code(), "execution_rejected");
    EXPECT_EQ(PresentedDetails(failure), details);
  }
}

// KEEP-AS-REFERENCE test_tcp_immediate_receipts.py::test_other_operations_keep_existing_refusal_handling:
// a motion's refusal is the motion node's failure with its code.
TEST(TcpImmediateReceiptsReference, OtherOperationsKeepExistingRefusalHandling) {
  // A motion node declares its `node_outcome` key (the captured Program's).
  Rig rig({Key(NodeOutcomeKey("n1"), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)))});
  auto action = rig.Make("motion.move_to_pose",
                         {{"target", Target()},
                          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
                          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
                          {"goal", Pose()},
                          {"preempted_result", Text("failure")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed =
      JudgeAct(*action, context, RefusalOf(context.LastRef(), "execution_rejected", {{"reason", Text("rejected")}}));
  ASSERT_TRUE(failed.failed());
  // The motion's existing handling: an admission refusal is the runner's
  // `owner_request_failed` with the host's details unchanged
  // (v2_owner.py 1729-1730, 299-306; failure_details.py 144).
  EXPECT_EQ(failed.failure()->code(), "owner_request_failed");
  EXPECT_EQ(PresentedDetails(*failed.failure()), (CanonicalValue::Object{{"reason", Text("rejected")}}));
  EXPECT_EQ(context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE test_tcp_immediate_receipts.py::test_exception_transport_preserves_typed_set_tcp_code_and_reason.
TEST(TcpImmediateReceiptsReference, ExceptionTransportPreservesTypedSetTcpCodeAndReason) {
  const NodeFailure failure = RefusedSetTcp({{"reason", Text("tcp_tool_not_mounted")}});
  EXPECT_EQ(failure.code(), "execution_rejected");
  EXPECT_EQ(Member(PresentedDetails(failure), "reason"), Text("tcp_tool_not_mounted"));
  EXPECT_EQ(failure.producer(), "kernel");
}

}  // namespace
}  // namespace manyforge::program_engine::test
