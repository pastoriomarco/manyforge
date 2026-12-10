#include "node_action_test_support.hpp"
#include "typed_values_support.hpp"

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

/// The scene runtime's identity (l2.fbs SceneRuntimeIdentity: bundle, graph
/// and generations; it has no `scene_runtime_id`).
Object RuntimeIdentity() {
  return {{"retained_bundle_id", Text("")}, {"graph_revision", Text("")}};
}

Object RelativeMoveWithSceneReferences() {
  const auto reference = [](const std::string &resource) {
    return Obj({{"type", Text("scene_resource")}, {"scene_resource_id", Text(resource)}});
  };
  const auto target = Target("robot.1", "arm.command");
  return {{"target", target},
          {"base_frame", Obj({{"component_id", Text("robot.1")}, {"frame_id", Text("base")}})},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", target}})},
          {"goal", Obj({{"position_m", Arr({Num(0.1), Num(0.0), Num(0.2)})},
                        {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}})},
          {"target_mode", Text("relative")},
          {"target_reference", reference("zeta")},
          {"offset_reference", reference("alpha")},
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

struct SceneMotionRig {
  SceneMotionRig() : rig({Key(NodeOutcomeKey("n1"), "string", KeyAccess::kRead,
                            Text(std::string(kNodeOutcomeNone)))}) {
    simulation.scene_latch = true;
    rig.services.simulation = &simulation;
  }

  SimulationRunContext simulation;
  Rig rig;
};

// KEEP-AS-REFERENCE test_production_ports.py::test_between_nodes_latch_goes_to_the_manager_with_sorted_scope
// The selected resources are the uses of target and offset, ordered by ID.
// The Manager chooses the starting Scene at the latch boundary.
TEST(BetweenNodesPortReference, MotionLatchesItsSortedSceneResources) {
  // Maintainer decision 2026-11-27: the between-nodes latch is the host's
  // first preparation step (as OD-420(A) for before-planning); the host test
  // ExecutionKernelTest.SceneReferencedProgramPrepareLatchesItsScopeBeforePlanning
  // checks the sorted scope. At the engine boundary the motion goes straight to
  // the host: no Manager latch request precedes it.
  SceneMotionRig setup;
  auto action = setup.rig.Make("motion.move_to_pose", RelativeMoveWithSceneReferences());
  auto context = setup.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.LastRef().link, LinkId::kExecutionHost);
  EXPECT_NE(context.Last().command, "scene_runtime_latch_between_nodes");
}

// KEEP-AS-REFERENCE test_production_ports.py::test_between_nodes_capture_retains_deployment_and_scene_fences
// The existing simulation reset latch rejects a crossed bundle, changed
// Scene lineage, or revision moving backwards.
TEST(BetweenNodesPortReference, LatchRefusesCrossedDeploymentOrSceneLineage) {
  const auto projection = [](const std::string &bundle, const std::string &scene, const double revision) {
    return Obj({{"retained_bundle_id", Text(bundle)}, {"graph_revision", Text("")},
                {"scene_revision", Obj({{"scene_id", Text(scene)}, {"revision_id", Num(revision)}})}});
  };
  for (const Object &answer : {
           Object{{"initial_projection_revision", projection("other", "scene", 1)},
                  {"projection_revision", projection("", "scene", 2)}},
           Object{{"initial_projection_revision", projection("", "scene", 1)},
                  {"projection_revision", projection("", "other", 2)}},
           Object{{"initial_projection_revision", projection("", "scene", 3)},
                  {"projection_revision", projection("", "scene", 2)}}}) {
    SceneMotionRig setup;
    auto action = setup.rig.Make("simulation.reset", {});
    auto context = setup.rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("succeeded")}})).running());
    ASSERT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"robots", Arr({})}})).running());
    ASSERT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"runtime_identity", Obj(RuntimeIdentity())}}))
                    .running());
    ASSERT_EQ(context.Last().command, "scene_runtime_latch_between_nodes");
    Object response = answer;
    response.emplace_back("runtime_identity", Obj(RuntimeIdentity()));
    const auto step = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), std::move(response)));
    ASSERT_TRUE(step.failed());
    EXPECT_EQ(step.failure()->code(), "pose_source_apply_failed");
    EXPECT_EQ(Member(PresentedDetails(*step.failure()), "reason"), Text("scene_runtime_latch_failed"));
    EXPECT_EQ(context.sent.size(), 4U);
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_between_nodes_latch_malformed_or_refused_response_fails_before_motion_dispatch
// Both a malformed success and a typed refusal fail before any motion
// request is sent, with the exact latch reason in the failure.
TEST(BetweenNodesPortReference, MalformedOrRefusedLatchPreventsMotionDispatch) {
  // The host's failed latch is the motion's result after acceptance,
  // `pose_source_apply_failed` with the latch's reason (maintainer decision
  // 2026-11-27); the node fails with exactly that code and reason.
  SceneMotionRig setup;
  auto action = setup.rig.Make("motion.move_to_pose", RelativeMoveWithSceneReferences());
  auto context = setup.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  ASSERT_TRUE(JudgeAct(*action, context, CompleteAcceptedOf(context, context.LastRef(), {{"operation_id", Num(7.0)}})).running());
  const auto step = JudgeAct(*action,
      context, CompleteResultOf(context, context.LastRef(),
                        {{"outcome", Text("failed")},
                         {"terminal_error", Obj({{"code", Text("pose_source_apply_failed")},
                                                 {"message", Text("between-nodes latch failed")},
                                                 {"details", Obj({{"reason", Text("stale_scene_projection")}})}})}}));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "pose_source_apply_failed");
  EXPECT_EQ(Member(PresentedDetails(*step.failure()), "reason"), Text("stale_scene_projection"));
}

}  // namespace
}  // namespace manyforge::program_engine::test
