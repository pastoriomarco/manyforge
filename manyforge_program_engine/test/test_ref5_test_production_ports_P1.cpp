// S2.8 pass 5, batch P1 (Round 2): reference tests of
// manyforge_behavior/tests/test_production_ports.py (the Stop, reset and
// recovery controls, the native queries, a lost admission reply), ported on
// the engine's control, query and motion nodes (node_actions.cpp) and on the
// cycle owner's Reset (cycle_rig_support.hpp). The Python port's own state
// (the observed operation, its task table, the Program-run scope fence) has
// no engine counterpart: the engine's node waits for its pushed reply, and
// the Reset is one cycle command. Where the runner's expectation is not the
// engine's behaviour, the test states the runner's expectation anyway and
// the report names the engine source (divergence).

#include "node_action_test_support.hpp"
#include <manyforge_link_schema/schema_json.hpp>

#include <algorithm>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

[[nodiscard]] CanonicalValue Str(const std::string &text) { return CanonicalValue(text); }

[[nodiscard]] const CanonicalValue &Field(const Object &object, const std::string_view name) {
  for (const auto &[member, value] : object)
    if (member == name)
      return value;
  static const CanonicalValue missing;
  return missing;
}

/// The node's outcome key, as the motion tests declare it.
[[nodiscard]] KeyDeclaration OutcomeKeyOf(const std::string &id = "n1") {
  return Key(NodeOutcomeKey(id), "string", KeyAccess::kRead, Str(std::string(kNodeOutcomeNone)));
}

/// A refusal of `ref` with its code and reason (the Kernel's refusal shape).
[[nodiscard]] HeldEvent RefusedWith(const RequestRef ref, std::string code, std::string reason) {
  return RefusalFrame(ref.link, ref.request_id, std::move(code), {{"reason", Str(std::move(reason))}});
}

[[nodiscard]] const CanonicalValue &M(const SentRequest &request, const std::string_view name) {
  return Field(request.members, name);
}

using manyforge::link::schema_json::FindMember;

/// production_ports.py `_move_pose` inputs (the motion's parameters as the
/// engine's node receives them).
[[nodiscard]] Object MovePoseParams() {
  return {{"target", Target("robot.1", "arm.command")},
          {"base_frame", Obj({{"component_id", Str("robot.1")}, {"frame_id", Str("base")}})},
          {"tcp_endpoint", Obj({{"kind", Str("default_of_target")}, {"target", Target("robot.1", "arm.command")}})},
          {"goal", Obj({{"position_m", Arr({Num(0.1), Num(0.0), Num(0.2)})},
                        {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}})},
          {"target_mode", Str("absolute")},
          {"velocity_scale", Num(1.0)},
          {"acceleration_scale", Num(1.0)},
          {"per_joint_dynamics_limits", Obj({})},
          {"joint_position_tol_rad", Num(0.05)},
          {"translation_tol_m", Num(0.005)},
          {"rotation_tol_rad", Num(0.05)},
          {"planning_timeout_s", Num(2.0)},
          {"execution_timeout_s", Num(10.0)},
          {"cache_mode", Str("default")},
          {"automatic_retries", Num(0.0)},
          {"automatic_retry_delay_s", Num(1.0)},
          {"preempted_result", Str("failure")}};
}

// --- Control requests (kernel.reset_operation, recovery.apply_offered_action). ---

// KEEP-AS-REFERENCE test_production_ports.py::test_control_node_waits_for_provider_completion_not_just_observed_state
// Partial: the engine's reset node has no observed state to read; its
// completion is the host's pushed reply. The reply says whether the operation
// is still resident (`resident` true: FAILED, `resident` false: SUCCEEDED).
// The Python's pending window (control_pending, intervention_required) has no
// counterpart: the node stays RUNNING until its reply.
TEST(ControlRequestReference, ResetReplyDecidesTheNodeNotAnObservedState) {
  {
    Rig rig;
    auto action = rig.Make("kernel.reset_operation", {{"target", Target("robot.1", "arm.command")}}, "control");
    auto context = rig.Context("control");
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    const LeafStep done = JudgeAct(*action, context, ResultOf(context, context.LastRef(), {{"outcome", CanonicalValue("succeeded")}, {"resident", Flag(false)}}));
    EXPECT_TRUE(done.succeeded());
  }
  {
    Rig rig;
    auto action = rig.Make("kernel.reset_operation", {{"target", Target("robot.1", "arm.command")}}, "control");
    auto context = rig.Context("control");
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    const LeafStep failed = JudgeAct(*action, context, ResultOf(context, context.LastRef(), {{"outcome", CanonicalValue("failed")},
                                       {"error", CanonicalValue(Object{{"code", CanonicalValue("operation_reset_failed")},
                                                                       {"message", CanonicalValue("still resident")},
                                                                       {"details", CanonicalValue(Object{})}})}}));
    ASSERT_TRUE(failed.failed());
    EXPECT_EQ(failed.failure()->code(), "operation_reset_failed");
    EXPECT_EQ(context.sent.size(), 1U);  // the reset is sent once
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_control_task_retention_is_pending_only_and_cancel_never_reissues_effect
// Partial: the cancel half. A Reset or Stop node completes by itself (its
// class is "completes by itself", node_actions.cpp kernel.* rows): its End
// waits for its own reply and sends nothing again. The Python task table
// bounded by _MAX_TASKS has no engine counterpart (the attempt is the task).
TEST(ControlRequestReference, ControlEndWaitsForItsOwnReplyAndNeverReissues) {
  Rig rig;
  auto action = rig.Make("kernel.stop_operation", {{"target", Target("robot.1", "arm.command")}}, "control");
  auto context = rig.Context("control");
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  const EndResult ended = action->End(context);
  EXPECT_FALSE(ended.ended());
  EXPECT_TRUE(ended.wait().has_value());
  EXPECT_EQ(context.sent.size(), 1U);  // no second Stop, no cancel
}

// KEEP-AS-REFERENCE test_production_ports.py::test_control_query_cannot_cross_program_scope
// Partial: the node's part. The query names the attempt's program run and the
// captured binding, so the host can answer for this scope only. The Python
// port's check of the answered operation's run and binding (the "crossed"
// refusal) is not in the node: it is the host element's (see the report:
// execution_host_engine_elements.cpp TodayTargetControl).
TEST(ControlRequestReference, ResetQueryNamesItsRunAndBinding) {
  Rig rig;
  auto action = rig.Make("kernel.reset_operation", {{"target", Target("robot.1", "arm.command")}}, "control");
  auto context = rig.Context("control");
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  const Object &query = M(context.Last(), "query").as_object();
  EXPECT_EQ(Field(query, "program_run_id"), Int(7));  // the rig's program run (NodeAttempt 7)
  EXPECT_EQ(Field(query, "target"), Target("robot.1", "arm.command"));
  EXPECT_NE(FindMember(query, "program_binding_id"), nullptr);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_partial_stop_reset_keeps_intervention_task_and_fence_on_nonquiescent_refusal
// Partial: the refusal reaches the node with its code and its `reason` detail
// unchanged (node_actions.cpp ControlAction::OnResult, RefusalOf). The
// Python's residency and program-fence checks after the refusal (the operation
// stays resident, the Stop's fence is kept) belong to the run owner and the
// host, not to this node, and are not run here.
TEST(ControlRequestReference, ResetRefusedAsNotQuiescentKeepsItsReason) {
  Rig rig;
  auto action = rig.Make("kernel.reset_operation", {{"target", Target("robot.1", "arm.command")}}, "control");
  auto context = rig.Context("control");
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep step = JudgeAct(*action,
      context, RefusedWith(context.LastRef(), "execution_rejected", "prepared_execution_not_quiescent"));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "execution_rejected");
  EXPECT_EQ(PresentedDetails(*step.failure()), (Object{{"reason", Str("prepared_execution_not_quiescent")}}));
  EXPECT_EQ(context.sent.size(), 1U);
}

// --- Native queries (one captured read, no effects). ---

// KEEP-AS-REFERENCE test_production_ports.py::test_native_queries_use_one_captured_read_without_effects
// Partial: the gripper status rows (the Python's `gripper.check_status`
// table). The frame row is FrameRead.FrameReadForwardsItsFrameAndAnswersTheCellFramePose
// (test_ref2_test_production_ports_d.cpp). Omitted: the result metadata
// (source epoch, sequence, command scope): the engine's status node records no
// metadata (node_actions.cpp GripperStatusAction::OnResult), and the scope is
// the pushed status fact's, read by the wait node.
TEST(GripperStatusReference, StatusRowsMatchTheRunnersStates) {
  struct Row {
    std::string expected;
    std::string owner_state;
    bool succeeded;
  };
  const std::vector<Row> rows{{"moving", "executing", true},
                              {"reached", "completed", true},
                              {"failed", "failed", true},
                              {"idle", "idle", true},
                              {"reached", "executing", false}};
  for (const Row &row : rows) {
    Rig rig;
    auto action = rig.Make("gripper.check_status",
                           {{"target", Target("tool.1", "gripper.command")}, {"expected_state", Str(row.expected)}},
                           "query");
    auto context = rig.Context("query");
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);  // one read, no other request
    EXPECT_EQ(context.Last().command, "query_target");
    const Object &query = M(context.Last(), "query").as_object();
    EXPECT_EQ(Field(query, "kind"), Str("gripper_status"));
    EXPECT_EQ(Field(query, "target"), Target("tool.1", "gripper.command"));
    // The status observation in its full form (shared.fbs
    // GripperStatusTargetObservation, GripperStatusReport).
    const Object value{{"state", Str(row.owner_state)}, {"command_id", Int(1)}, {"generation", Int(2)},
                       {"grasp_confirmed", CanonicalValue()},
                       {"active_control_configuration_generation", Int(1)},
                       {"active_control_configuration_id", Str("config.1")},
                       {"observed_position", CanonicalValue()}, {"revision", Int(1)},
                       {"source_epoch", Str("epoch-1")}, {"source_id", Str("tool.1")},
                       {"source_revision", Str("1")}};
    const Object observation{{"kind", Str("gripper_status")},
                             {"program_binding_id", Str("sha256:" + std::string(64, 'a'))},
                             {"schema_version", Str("manyforge.target_observation.v3")},
                             {"source_epoch", Str("epoch-1")},
                             {"source_sequence", Int(1)},
                             {"target", Target("tool.1", "gripper.command")},
                             {"value", CanonicalValue(value)}};
    const LeafStep done =
        JudgeAct(*action, context, ResultOf(context, context.LastRef(), {{"target_observation", Obj(observation)}}));
    EXPECT_EQ(done.succeeded(), row.succeeded) << row.expected << " against " << row.owner_state;
    if (!row.succeeded) {
      ASSERT_TRUE(done.failed());
      EXPECT_EQ(done.failure()->code(), "gripper_status_not_matched");
    }
  }
}

// --- A lost admission reply. ---

// KEEP-AS-REFERENCE test_production_ports.py::test_independent_lost_acceptance_reply_is_reconciled_by_reset
// Partial: the node's part. A lost acceptance reply (the transport's
// `execution_owner_unavailable`) fails the motion with the unknown-admission
// code and the motion is sent once: the node never sends it again
// (node_actions.cpp, admission unknown; ref2 kernel client
// GatewayFailuresPropagateUnchanged checks the code). The Python's reset
// reconciliation (a replayed admission, then a settled Stop) is not run: the
// engine never resubmits an unknown outcome, so that half is a divergence
// from the runner (see the report) and needs the cycle rig with a lost admission.
TEST(MotionAdmissionReference, ALostAdmissionReplyFailsUnknownAndIsNeverResent) {
  Rig rig({OutcomeKeyOf()});
  auto action = rig.Make("motion.move_to_pose", MovePoseParams());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  // The details' reason is the schema's closed enum (error_details.fbs
  // HistErrorDetailsExecutionOwnerUnavailable: `limit_expired`, the
  // gateway's only one; 0.4.1's `lost` text cannot be carried).
  const LeafStep step =
      JudgeAct(*action, context, RefusedWith(context.LastRef(), "execution_owner_unavailable", "limit_expired"));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "operation_admission_outcome_unknown");
  EXPECT_EQ(context.sent.size(), 1U);
}

}  // namespace
}  // namespace manyforge::program_engine::test
