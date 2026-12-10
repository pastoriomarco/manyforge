// S2.8 pass 5, batch P2 (node part): reference tests of
// manyforge_behavior/tests/test_production_ports.py for the native operation's
// failure reasons, ported to the engine's motion node (S2.3) on a fake host
// link. The Python port's observation reads are the pushed facts here; the
// owner's failure reason is the result's terminal error. A fake link answers
// by hand; no sleep. The Program-scope Stop cases use the cycle owner's rig
// and are in test_ref5_test_production_ports_P2b.cpp (the two rigs cannot share
// one translation unit).

#include "node_action_test_support.hpp"
#include "operation_oracle_support.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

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

/// The operation's pushed recovery assessment (F4) of `status`, as the host
/// sends it for a failed operation that the owner holds for intervention.
/// In its full form (operation_oracle_support.hpp): the closed enums have no
/// `planning_failed` class and no `intervention_required` status, so the held
/// operation is `intervention_required` (OperationStateName), its assessment
/// `failed_validation` (a local failure's class, as H12), `action_required`,
/// execution state InterventionRequired.
[[nodiscard]] Object HeldAssessment(const std::string &state) {
  return FullAssessmentValue(FullOperation(4, 2, state),
                             FullRecoveryAssessment({{"recovery_class", Text("failed_validation")},
                                                     {"status", Text("action_required")},
                                                     {"execution_state", Text("InterventionRequired")},
                                                     {"assessment_revision", Int(2)}}));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_failed_native_operation_is_observed_as_a_failure_with_its_owner_reason
// Each state (`failed`, `intervention_required`) with its participant's
// terminal error ends the motion failed with that error's code
// (`planning_failed`). The held state arrives as the pushed assessment first.
TEST(NativeOperationFailureReference, FailedNativeOperationIsObservedAsAFailureWithItsOwnerReason) {
  const CanonicalValue error =
      Obj({{"code", Text("planning_failed")}, {"message", Text("goal is unreachable")}, {"details", Obj({})}});
  for (const std::string state : {"failed", "intervention_required"}) {
    SCOPED_TRACE(state);
    Rig rig({OutcomeKeyOf()});
    auto action = rig.Make("motion.move_to_pose", MoveTo());
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    if (state == "intervention_required") {
      ASSERT_TRUE(JudgeAct(*action, context, FactOf(context.LastRef(), "operation_assessment",
                                                 HeldAssessment(state)))
                      .running());
    }
    const LeafStep step = JudgeAct(*action,
        context, ResultOf(context, context.LastRef(),
                          SubmitResultOf({{"outcome", Text("failed")},
                                          {"operation", FullOperation(4, 3, state,
                                                                      {FullParticipant(4, state, {{"terminal_error", error}})})},
                                          {"terminal_error", error}})));
    ASSERT_TRUE(step.failed());
    EXPECT_EQ(step.failure()->code(), "planning_failed");
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_failed_native_operation_is_observed_as_a_failure_with_its_owner_reason
// The same Python test's other reason: a failed operation that names no
// participant error ends as `operation_failed` (the engine's fallback code,
// node_actions.cpp TerminalFailure).
TEST(NativeOperationFailureReference, FailedNativeOperationWithoutAnOwnerErrorIsOperationFailed) {
  Rig rig({OutcomeKeyOf()});
  auto action = rig.Make("motion.move_to_pose", MoveTo());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep step = JudgeAct(*action, context, ResultOf(context, context.LastRef(), SubmitResultOf({{"outcome", Text("failed")}})));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "operation_failed");
}

// KEEP-AS-REFERENCE test_production_ports.py::test_owner_failures_name_the_reference_that_failed
// The owner's missing-reference failure keeps its code and its details (the
// reference's reason, type, id and component). DIVERGENCE: the Python port
// appends the reference to the message text (`(reason; reference
// component_frame 'tcp' of component 'gripper')`); the engine keeps the
// owner's message verbatim and carries the reference in `details`
// (node_action_base.cpp TerminalFailureOf), text only at presentation
// (OD-495 (2), C19; OD-499 (62) B6): the catalog text of the code is rendered
// where it is presented (error_catalog.tsv `missing_reference`, generated
// for Python and TypeScript; the C++ catalog carries the codes only).
TEST(NativeOperationFailureReference, OwnerFailuresNameTheReferenceThatFailed) {
  const Object details{{"reason", Text("program_reference_robot_frame_missing")},
                       {"reference_type", Text("component_frame")},
                       {"reference_id", Text("tcp")},
                       {"component_id", Text("gripper")}};
  Rig rig({OutcomeKeyOf()});
  auto action = rig.Make("motion.move_to_pose", MoveTo());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep step = JudgeAct(*action,
      context,
      ResultOf(context, context.LastRef(),
               SubmitResultOf({{"outcome", Text("failed")},
                               {"terminal_error", Obj({{"code", Text("missing_reference")},
                                                       {"message", Text("robot frame role is absent from the retained target map")},
                                                       {"details", Obj(details)}})}})));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "missing_reference");
  ASSERT_EQ(PresentedDetails(*step.failure()).size(), details.size());
  for (const auto &[name, value] : details)  // the same members (in canonical order)
    EXPECT_EQ(Member(PresentedDetails(*step.failure()), name), value) << name;
  EXPECT_EQ(step.failure()->code(), core::error_codes::kMissingReference);  // a catalogued code
  EXPECT_EQ(step.failure()->message(), "robot frame role is absent from the retained target map");
}

}  // namespace
}  // namespace manyforge::program_engine::test
