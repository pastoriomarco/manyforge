// S2.8 step 2 (reference-test port, area "Request sending, transport to
// receivers"): the engine's half of manyforge_behavior/tests/test_kernel_client.py.
// The Python KernelClient is a transport client (HTTP, the pushed event
// mirror, the legacy mock): those tests have no engine equivalent and are
// listed in the report, not invented here. What a node can express is the
// command it sends, what it accepts as an answer, and that a refusal keeps
// its code. A fake link answers by hand; no sleep.

#include "node_action_test_support.hpp"
#include "typed_values_support.hpp"

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

[[nodiscard]] KeyDeclaration OutcomeKeyOf(const std::string &id = "n1") {
  return Key(NodeOutcomeKey(id), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)));
}

[[nodiscard]] Object MoveTo(const std::string &robot = "robot.1") {
  return {{"target", Target(robot, "arm.command")},
          {"base_frame", Obj({{"component_id", Text(robot)}, {"frame_id", Text("base")}})},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target(robot, "arm.command")}})},
          {"goal", Obj({{"position_m", Arr({Num(0.1), Num(0.0), Num(0.2)})},
                        {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}})},
          {"target_mode", Text("absolute")},
          {"velocity_scale", Num(1.0)},
          {"acceleration_scale", Num(1.0)},
          {"per_joint_dynamics_limits", Obj({})},
          {"joint_position_tol_rad", Num(0.05)},
          {"translation_tol_m", Num(0.005)},
          {"rotation_tol_rad", Num(0.05)},
          {"planning_timeout_s", Num(2.0)},
          {"execution_timeout_s", Num(10.0)},
          {"cache_mode", Text("default")},
          {"automatic_retries", Num(0.0)},
          {"automatic_retry_delay_s", Num(1.0)},
          {"preempted_result", Text("failure")}};
}

[[nodiscard]] const CanonicalValue &M(const SentRequest &request, const std::string_view name) {
  return Member(request.members, name);
}

/// A refusal of `ref` carrying its typed `reason`.
[[nodiscard]] HeldEvent RefusedWith(const RequestRef ref, std::string code,
                                    const std::optional<link::ErrorReason> reason) {
  return RefusalFrame(ref.link, ref.request_id, std::move(code), {}, reason);
}

// KEEP-AS-REFERENCE test_kernel_client.py::test_recovery_result_must_have_its_shape
// Partial: the Python client raises on a malformed result. Under the typed
// L1 link (OD-470, C7) the shape is the schema's: RecoveryActionResult has a
// boolean `accepted` and a required `resulting_assessment` (shared.fbs
// RecoveryActionResult), so none of the three rows can be carried; the
// reader refuses each before the node (S9 R4: pending the maintainer's
// acceptance; the 0.4.1 check was ControlAction::OnResult). The offered
// action is one the catalog's closed enum carries (node_parameters.fbs
// OfferedRecoveryAction: close_operation is not offered).
TEST(RecoveryResult, ResultMustHaveItsShape) {
  const std::vector<std::pair<std::string, CanonicalValue>> rows{
      {"accepted", Num(1.0)},
      {"accepted", Text("true")},
      {"resulting_assessment", CanonicalValue()},
  };
  for (const auto &[field, value] : rows) {
    SCOPED_TRACE(field);
    Rig rig;
    auto action = rig.Make("recovery.apply_offered_action",
                           {{"target", Target("robot.1", "arm.command")}, {"recovery_action", Text("acknowledge_and_continue")}},
                           "recovery");
    auto context = rig.Context("recovery");
    ASSERT_TRUE(action->Enter(context).running());
    Object result{{"request_key", Text("k")}, {"action", Text("acknowledge_and_continue")}, {"accepted", Flag(true)},
                  {"resulting_assessment", Obj({})}};
    for (auto &[name, slot] : result)
      if (name == field)
        slot = value;
    EXPECT_ANY_THROW(static_cast<void>(
        CompleteResultOf(context, context.LastRef(), {{"result", CanonicalValue(result)}})));
  }
}

// KEEP-AS-REFERENCE test_kernel_client.py::test_recovery_result_echo_is_not_compared
// Each exchange is its own answer: the echoed identity is not compared with
// the request (the node reads `accepted` only).
TEST(RecoveryResult, EchoIsNotCompared) {
  Rig rig;
  auto action = rig.Make("recovery.apply_offered_action",
                         {{"target", Target("robot.1", "arm.command")}, {"recovery_action", Text("acknowledge_and_continue")}},
                         "recovery");
  auto context = rig.Context("recovery");
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep done = JudgeAct(*action,
      context, CompleteResultOf(context, context.LastRef(),
                        {{"result", Obj({{"request_key", Text("another-key")},
                                         {"action", Text("reset_cycle")},
                                         {"accepted", Flag(true)},
                                         {"resulting_assessment", Obj({})}})}}));
  EXPECT_TRUE(done.succeeded());
}

// KEEP-AS-REFERENCE test_kernel_client.py::test_program_action_span_requires_exact_attempt_identity
// Partial: the top-level span of a node's operation carries its attempt
// identity as text (P-21 (a)). The refusal of a span whose ids differ is
// not reachable from the engine: the attempt's ids are typed.
TEST(ActionSpanRequest, ProgramActionSpanRequiresExactAttemptIdentity) {
  Rig rig({OutcomeKeyOf()});
  auto action = rig.Make("motion.move_to_pose", MoveTo());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const Object &span = Member(Member(Member(context.Last().members, "operation").as_object(), "participants")
                                  .as_array()
                                  .at(0)
                                  .as_object(),
                              "action_span")
                           .as_object();
  EXPECT_EQ(Member(span, "action_source"), Text("program_node"));
  EXPECT_EQ(Member(span, "action_span_id"), Text("1"));
  EXPECT_EQ(Member(span, "node_attempt_id"), Text("1"));
  EXPECT_EQ(Member(span, "parent_node_attempt_id"), CanonicalValue());
}

// KEEP-AS-REFERENCE test_kernel_client.py::test_execute_preserves_explicit_rejection_and_unknown_transport_failure
// Partial: the explicit rejection is the node's cause whole, its code and
// its reason. The lost acceptance reply raises in the
// Python client; the engine has no exception there, the node keeps RUNNING
// until its answer, so that half has no equivalent and is not run.
TEST(ExecuteRequest, AnExplicitRejectionKeepsItsCode) {
  Rig rig({OutcomeKeyOf()});
  auto action = rig.Make("motion.move_to_pose", MoveTo());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep step = JudgeAct(*action, context,
      RefusedWith(context.LastRef(), "invalid_state_transition", ErrorReason::program_execution_capture_stale));
  ASSERT_TRUE(step.failed());
  // The rejection reaches the node as the runner records it: kernel_client.py
  // 652 raises it with its code and details, production_ports.py 2663-2675
  // re-raises it, v2_owner.py 1729-1730 records `owner_request_failed` caused
  // by the rejection whole (299-306, failure_details.py 144).
  EXPECT_EQ(step.failure()->code(), "owner_request_failed");
  EXPECT_EQ(step.failure()->reason(), std::optional<ErrorReason>(ErrorReason::owner_refused));
  // The rejection travels whole as the cause: its code and its reason.
  ASSERT_NE(step.failure()->cause(), nullptr);
  EXPECT_EQ(step.failure()->cause()->code()->string_view(), "invalid_state_transition");
  EXPECT_EQ(step.failure()->cause()->reason(),
            std::optional<ErrorReason>(ErrorReason::program_execution_capture_stale));
}

// OD-448: a Stop fence's refusal of the operation carries the fence's typed
// code, the Kernel's hold revision in its details (typed: a long,
// error_details.fbs ErrorDetailsPreemption): the node is not started, its
// cause the fence with the hold revision as a number; never
// `owner_request_failed`.
TEST(ExecuteRequest, AStopFenceRefusalLeavesTheNodeNotStarted) {
  for (const std::string code : {"program_run_stop_fence_active", "program_node_stop_fence_active"}) {
    Rig rig({OutcomeKeyOf()});
    auto action = rig.Make("motion.move_to_pose", MoveTo());
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const LeafStep step = JudgeAct(*action, context,
                                   RefusalFrame(context.LastRef().link, context.LastRef().request_id, code,
                                                {{"hold_revision", IntegerValue(4)}}, std::nullopt));
    ASSERT_TRUE(step.not_started()) << code;
    ASSERT_TRUE(step.failure().has_value()) << code;
    EXPECT_EQ(step.failure()->code(), code);
    const auto *details = step.failure()->error().details_as_preemption();
    ASSERT_NE(details, nullptr) << code;
    EXPECT_EQ(details->hold_revision(), std::optional<std::int64_t>(4)) << code;
  }
}

// KEEP-AS-REFERENCE test_kernel_client.py::test_gateway_failures_propagate_unchanged
// Partial: the failure of the answer reaches the node with its code (the
// Python client raises the exception; the node's failure carries the code).
TEST(ExecuteRequest, GatewayFailuresPropagateUnchanged) {
  {
    Rig rig({OutcomeKeyOf()});
    auto action = rig.Make("motion.move_to_pose", MoveTo());
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const LeafStep step = JudgeAct(
        *action, context, RefusedWith(context.LastRef(), "execution_owner_unavailable", ErrorReason::limit_expired));
    ASSERT_TRUE(step.failed());
    // A transport failure is raised as is (kernel_client.py `execute`,
    // EXECUTION_TRANSPORT_FAILURE_CODES) and the port records the start as a
    // failed task `operation_admission_outcome_unknown` (production_ports.py
    // 2675-2710), the node's failure (v2_owner.py 1058).
    EXPECT_EQ(step.failure()->code(), "operation_admission_outcome_unknown");
  }
  {
    Rig rig;
    auto action = rig.Make("rules.set_active", {{"rule_id", Text("door")}, {"active", Flag(true)}});
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const LeafStep step = JudgeAct(
        *action, context, RefusedWith(context.LastRef(), "execution_owner_unavailable", ErrorReason::limit_expired));
    ASSERT_TRUE(step.failed());
    EXPECT_EQ(step.failure()->code(), "execution_owner_unavailable");
  }
}

// KEEP-AS-REFERENCE test_kernel_client.py::test_each_call_sends_its_command_and_members
// Partial: one row per host command a node sends whose members the Python
// expectation also states. Where the engine's members differ from the
// Python client's wire (the request keys are the engine's, the scope and
// query are the engine's), only the command is compared.
TEST(KernelCommands, EachCallSendsItsCommandAndMembers) {
  {
    Rig rig;
    auto action = rig.Make("rules.set_active", {{"rule_id", Text("door")}, {"active", Flag(true)}});
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(context.Last().command, "set_rule_active");
    // Members in canonical (sorted) order, as the typed request reads back.
    EXPECT_EQ(context.Last().members,
              (Object{{"active", Flag(true)}, {"rule_id", Text("door")}}));
  }
  {
    Rig rig;
    auto action = rig.Make("io.clear_outside_change",
                           {{"signal", Obj({{"component_id", Text("io")}, {"signal_name", Text("di_0")}})}});
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(context.Last().command, "clear_outside_change");
    EXPECT_EQ(context.Last().members,
              (Object{{"controllable_component_id", Text("io")}, {"signal_name", Text("di_0")}}));
  }
  {
    Rig rig({OutcomeKeyOf()});
    auto action = rig.Make("motion.move_to_pose", MoveTo());
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(context.Last().command, "submit");
    // The typed submit carries the engine's request attribution beside the
    // operation (shared.fbs SubmitCommand: `attribution` required, the
    // engine's internal attribution, event_loop.cpp; OD-470 typed link).
    ASSERT_EQ(context.Last().members.size(), 2U);
    EXPECT_EQ(context.Last().members[0].first, "attribution");
    EXPECT_EQ(context.Last().members[1].first, "operation");
  }
  {
    Rig rig;
    auto action = rig.Make("kernel.cell_stop", {}, "control");
    auto context = rig.Context("control");
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(context.Last().command, "cell_stop");
  }
  {
    Rig rig;
    auto action = rig.Make("kernel.reset_operation", {{"target", Target("robot.1", "arm.command")}}, "control");
    auto context = rig.Context("control");
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(context.Last().command, "reset");
  }
  {
    Rig rig;
    auto action = rig.Make("kernel.stop_operation", {{"target", Target("robot.1", "arm.command")}}, "control");
    auto context = rig.Context("control");
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(context.Last().command, "stop");
  }
  {
    Rig rig;
    auto action = rig.Make("gripper.check_status", {{"target", Target("tool.1", "gripper.command")}});
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(context.Last().command, "query_target");
  }
}

// KEEP-AS-REFERENCE test_kernel_client.py::test_planning_job_commands_forward_and_raise_typed_refusals
// Partial: the plan request is forwarded with its intent, and a refusal of
// the plan keeps its code. The release of a job and its typed refusal are
// bookkeeping after the node's result (not a node failure) and are not run.
TEST(PlanningRequest, PlanPickIsForwardedWithItsIntentAndItsRefusalKeepsTheCode) {
  Rig rig({Key("plan", "pick_planning_result")});
  rig.binding.gripper.named_positions = LinearAliases(0.08, 0.0);
  const CanonicalValue zero = Arr({Num(0.0), Num(0.0), Num(0.0)});
  const CanonicalValue envelope = Obj({{"position_min_m", zero},
                                       {"position_max_m", zero},
                                       {"orientation_rpy_min_deg", zero},
                                       {"orientation_rpy_max_deg", zero}});
  Object parameters{
      {"target", Target()},
      {"tool_target", Target("gripper", "jaw")},
      {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
      {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
      {"carrier_frame_ref", Obj({{"component_id", Text("gripper")}, {"frame_id", Text("tool0")}})},
      {"selected_object_id", Text("box")},
      {"synthesis", Obj({{"pick_offset_envelope", envelope}, {"approach_offset_envelope", envelope}})},
      {"tool_position", Named("closed")},
      {"output_key", Text("plan")}};
  auto action = rig.Make("planning.plan_pick_sequence", parameters);
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "plan_pick");
  EXPECT_FALSE(Member(M(context.Last(), "intent").as_object(), "sequence_id").as_string().empty());
  const LeafStep step =
      JudgeAct(*action, context, RefusedWith(context.LastRef(), "planning_job_exists", std::nullopt));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "planning_job_exists");
}

}  // namespace
}  // namespace manyforge::program_engine::test
