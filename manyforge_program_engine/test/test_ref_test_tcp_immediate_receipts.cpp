// S2.8: reference tests of manyforge_behavior/tests/test_tcp_immediate_receipts.py
// ported to the engine's `motion.set_tcp` and motion actions (S2.3;
// node_actions.cpp SetTcpAction, MotionAction). The reference parsed the
// Kernel's receipt in the Python client; the engine gets the robot element's
// typed answer (contract §1), so what stays is the outcome: a refusal is the
// node's failure with the element's code, reason and details unchanged, and it
// is never re-sent. A fake link answers by hand.

#include "node_action_test_support.hpp"

#include <optional>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue::Object SetTcp() {
  return {{"target", Target()}, {"tcp", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})}};
}

/// Set TCP refused with `code`, `details` and `reason`: the node's failure.
[[nodiscard]] NodeFailure RefusedSetTcp(const std::string &code, const CanonicalValue::Object &details = {},
                                        const std::optional<ErrorReason> reason = std::nullopt) {
  Rig rig;
  auto action = rig.Make("motion.set_tcp", SetTcp());
  auto context = rig.Context();
  EXPECT_TRUE(action->Enter(context).running());
  const LeafStep failed = JudgeAct(*action, context, RefusalOf(context.LastRef(), code, details, reason));
  EXPECT_TRUE(failed.failed());
  EXPECT_EQ(context.sent.size(), 1U);  // never re-sent
  return failed.failure().value_or(NodeFailure{});
}

const std::string kKey = "c0" + std::string(28U, '0') + "01";

// KEEP-AS-REFERENCE test_tcp_immediate_receipts.py::test_no_receipt_remains_a_pre_admission_refusal.
TEST(TcpImmediateReceiptsReference, NoReceiptRemainsAPreAdmissionRefusal) {
  // Set TCP not available: the Kernel's typed refusal of a robot without a
  // Set TCP step (resource_addressed_kernel_immediate_step.cpp:151), no
  // receipt (no details members).
  const NodeFailure failure = RefusedSetTcp("unsupported_capability", {}, ErrorReason::set_tcp_unavailable);
  EXPECT_EQ(failure.code(), "unsupported_capability");
  EXPECT_EQ(failure.reason(), std::optional<ErrorReason>(ErrorReason::set_tcp_unavailable));
  EXPECT_TRUE(PresentedDetails(failure).empty());
}

// KEEP-AS-REFERENCE test_tcp_immediate_receipts.py::test_non_admitted_receipt_remains_pre_admission_refusal
// (the three receipts): the details reach the node unchanged.
TEST(TcpImmediateReceiptsReference, NonAdmittedReceiptRemainsPreAdmissionRefusal) {
  const std::vector<CanonicalValue::Object> receipts{
      // A receipt is the kernel_refusal arm's own members (OD-491 (157)): no
      // free-form `request_key`/`operation_id`, and no `immediate_step` (its
      // only value is `admitted`, so a non-admitted receipt names none).
      // Written in the canonical member order the details are presented in.
      {{"component_id", Text("arm")}, {"reference_id", Text(kKey)}, {"reference_type", Text("operation")}},
      {{"component_id", Text("arm")}, {"reference_id", Text(kKey)}},
      {{"reference_id", Text(kKey)}, {"reference_type", Text("operation")}},
  };
  for (const auto &details : receipts) {
    const NodeFailure failure = RefusedSetTcp("execution_rejected", details);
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
      JudgeAct(*action, context,
               RefusalOf(context.LastRef(), "execution_rejected", {{"component_id", Text("arm")}},
                         ErrorReason::backend_prepare_rejected));
  ASSERT_TRUE(failed.failed());
  // The motion's existing handling: an admission refusal is the runner's
  // `owner_request_failed` with the host's error as its typed cause (v2_owner.py
  // 1729-1730, 299-306; failure_details.py 144); a cause carries no details
  // (OD-547 (3)).
  EXPECT_EQ(failed.failure()->code(), "owner_request_failed");
  EXPECT_EQ(failed.failure()->reason(), std::optional<ErrorReason>(ErrorReason::owner_refused));
  EXPECT_TRUE(PresentedDetails(*failed.failure()).empty());
  const link::ErrorCause *cause = failed.failure()->cause();
  ASSERT_NE(cause, nullptr);
  EXPECT_EQ(cause->code()->string_view(), "execution_rejected");
  EXPECT_EQ(cause->reason(), std::optional<ErrorReason>(ErrorReason::backend_prepare_rejected));
  EXPECT_EQ(context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE test_tcp_immediate_receipts.py::test_exception_transport_preserves_typed_set_tcp_code_and_reason.
TEST(TcpImmediateReceiptsReference, ExceptionTransportPreservesTypedSetTcpCodeAndReason) {
  const NodeFailure failure = RefusedSetTcp("execution_rejected", {}, ErrorReason::tcp_tool_not_mounted);
  EXPECT_EQ(failure.code(), "execution_rejected");
  EXPECT_EQ(failure.reason(), std::optional<ErrorReason>(ErrorReason::tcp_tool_not_mounted));
  EXPECT_EQ(failure.producer(), "kernel");
}

}  // namespace
}  // namespace manyforge::program_engine::test
