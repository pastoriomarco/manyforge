// OD-427: the `simulation.*` nodes at the engine. Reference tests of
// manyforge_behavior/tests/test_production_ports.py (the six
// SimulationResetPoseSourceTaskPort cases, KEEP-AS-REFERENCE) and of
// manyforge_ros/test/test_program_simulation_port.py's `_prepare` and
// `_pose_for_simulator` (the members the port handed its client, now the
// host simulator element's request). A fake link answers by hand.

#include "node_action_test_support.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] const CanonicalValue &M(const OutgoingRequest &request, const std::string_view name) {
  return Member(request.members, name);
}

[[nodiscard]] RunEvent Succeeded(const RequestRef ref) {
  return ResultOf(ref, {{"outcome", Text("succeeded")}});
}

[[nodiscard]] RunEvent Refused(const RequestRef ref, std::string code, std::string message) {
  el::Result result;
  result.request_id = ref.request_id;
  result.outcome = el::LinkError{std::move(code), std::move(message), {}, "execution_host"};
  return LinkFrame{ref.link, result};
}

[[nodiscard]] CanonicalValue::Object Identity() {
  return {{"graph_revision", Text("")}, {"retained_bundle_id", Text("")}, {"scene_runtime_id", Text("s1")}};
}

[[nodiscard]] CanonicalValue::Object LatchAnswer() {
  const auto projection = [](const double revision) {
    return Obj({{"graph_revision", Text("")},
                {"retained_bundle_id", Text("")},
                {"scene_revision", Obj({{"revision_id", Num(revision)}, {"scene_id", Text("scene")}})}});
  };
  return {{"initial_projection_revision", projection(3)},
          {"projection_revision", projection(4)},
          {"runtime_identity", Obj(Identity())}};
}

/// A rig whose run has the simulator context.
struct SimulationRig {
  explicit SimulationRig(const bool scene_latch = true) {
    context.scene_latch = scene_latch;
    context.cell_frame_id = "World";
    context.declared_scene_resources = {"box", "cup"};
    context.scene_entities = {{"box", "/World/Box"}};
    context.target_frames = {{{"arm", "tcp"}, "arm/link_tcp"}};
    rig.services.simulation = &context;
  }
  SimulationRunContext context;
  Rig rig;
};

// Sends the reset, answers it, and returns the request that followed.
const OutgoingRequest &ResetSucceeded(FakeContext &context, LeafAction &action, LeafStep &step) {
  EXPECT_TRUE(action.Enter(context).running());
  EXPECT_EQ(context.Last().command, "simulation_reset");
  EXPECT_TRUE(context.Last().members.empty());
  step = action.Resume(context, Succeeded(context.LastRef()));
  return context.Last();
}

// KEEP-AS-REFERENCE test_production_ports.py::test_simulation_reset_latches_once_after_successful_terminal_observation
// KEEP-AS-REFERENCE test_production_ports.py::test_simulation_reset_calls_tcp_hook_before_latch_and_success
// The reset's success comes after the Active TCP reset, then the scene latch
// (its identity read, then the latch it fences), each sent once.
TEST(SimulationReset, TheTcpResetThenTheLatchPrecedeTheSuccessOnce) {
  SimulationRig sim;
  auto action = sim.rig.Make("simulation.reset", {});
  auto context = sim.rig.Context();
  LeafStep step = LeafStep::Succeeded();
  const auto &tcp = ResetSucceeded(context, *action, step);
  ASSERT_TRUE(step.running());
  EXPECT_EQ(tcp.command, "reset_active_tcp");
  EXPECT_EQ(Member(tcp.element, "kind"), Text("run"));
  EXPECT_EQ(context.LastRef().link, LinkId::kExecutionHost);
  step = action->Resume(context, ResultOf(context.LastRef(), {{"robots", Arr({})}}));
  ASSERT_TRUE(step.running());
  EXPECT_EQ(context.LastRef().link, LinkId::kManager);
  EXPECT_EQ(context.Last().command, "scene_runtime_owner_read");
  EXPECT_EQ(Member(context.Last().element, "kind"), Text("scene"));
  step = action->Resume(context, ResultOf(context.LastRef(), {{"runtime_identity", Obj(Identity())}}));
  ASSERT_TRUE(step.running());
  EXPECT_EQ(context.Last().command, "scene_runtime_latch_between_nodes");
  EXPECT_EQ(M(context.Last(), "expected_runtime_identity"), Obj(Identity()));
  EXPECT_EQ(context.Last().members.size(), 1U);  // no resource selection: the whole Scene
  step = action->Resume(context, ResultOf(context.LastRef(), LatchAnswer()));
  EXPECT_TRUE(step.succeeded());
  EXPECT_EQ(context.sent.size(), 4U);
}

// runtime.py `scene_latch`: without the Manager's liveness socket, the TCP
// reset alone follows.
TEST(SimulationReset, WithoutTheSceneLatchTheTcpResetAloneFollows) {
  SimulationRig sim(false);
  auto action = sim.rig.Make("simulation.reset", {});
  auto context = sim.rig.Context();
  LeafStep step = LeafStep::Succeeded();
  ResetSucceeded(context, *action, step);
  step = action->Resume(context, ResultOf(context.LastRef(), {{"robots", Arr({})}}));
  EXPECT_TRUE(step.succeeded());
  EXPECT_EQ(context.sent.size(), 2U);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_simulation_reset_does_not_replay_unknown_tcp_completion
TEST(SimulationReset, AnUnknownTcpResetIsNotReplayed) {
  SimulationRig sim;
  auto action = sim.rig.Make("simulation.reset", {});
  auto context = sim.rig.Context();
  LeafStep step = LeafStep::Succeeded();
  ResetSucceeded(context, *action, step);
  step = action->Resume(context, LinkLost{LinkId::kExecutionHost, nullptr});
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code, "active_tcp_reset_failed");
  EXPECT_EQ(context.sent.size(), 2U);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_simulation_reset_reports_failed_tcp_reset_without_replaying
TEST(SimulationReset, AFailedTcpResetFailsTheNodeWithoutTheLatch) {
  SimulationRig sim;
  auto action = sim.rig.Make("simulation.reset", {});
  auto context = sim.rig.Context();
  LeafStep step = LeafStep::Succeeded();
  ResetSucceeded(context, *action, step);
  step = action->Resume(context, Refused(context.LastRef(), "execution_owner_unavailable", "reset reply lost"));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code, "active_tcp_reset_failed");
  EXPECT_NE(step.failure()->message.find("reset reply lost"), std::string::npos);
  EXPECT_EQ(context.sent.size(), 2U);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_simulation_reset_hook_only_runs_for_known_success
TEST(SimulationReset, OnlyAKnownResetSuccessHasFollowUps) {
  SimulationRig sim;
  auto failed = sim.rig.Make("simulation.reset", {});
  auto context = sim.rig.Context();
  ASSERT_TRUE(failed->Enter(context).running());
  const LeafStep step = failed->Resume(
      context, ResultOf(context.LastRef(),
                        {{"outcome", Text("failed")},
                         {"terminal_error", Obj({{"code", Text("simulation_control_failed")},
                                                 {"message", Text("ResetSimulation service not available")}})}}));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code, "simulation_control_failed");
  EXPECT_EQ(step.failure()->message, "ResetSimulation service not available");
  EXPECT_EQ(context.sent.size(), 1U);
  // Another simulator node never resets the TCP.
  auto stepped = sim.rig.Make("simulation.step", {{"steps", Int(2)}}, "n2");
  auto other = sim.rig.Context("n2");
  ASSERT_TRUE(stepped->Enter(other).running());
  EXPECT_TRUE(stepped->Resume(other, Succeeded(other.LastRef())).succeeded());
  EXPECT_EQ(other.sent.size(), 1U);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_cancelled_simulation_reset_does_not_call_tcp_hook
TEST(SimulationReset, ACancelledResetHasNoFollowUps) {
  SimulationRig sim;
  auto action = sim.rig.Make("simulation.reset", {});
  auto context = sim.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef reset = context.LastRef();
  EXPECT_FALSE(action->End(context).ended());
  EXPECT_EQ(context.Last().command, "cancel");
  const LeafStep step = action->Resume(
      context, ResultOf(reset, {{"outcome", Text("interrupted")},
                                {"terminal_error",
                                 Obj({{"code", Text("simulation_request_cancelled")},
                                      {"message", Text("request result was fenced after Program cancellation")}})}}));
  ASSERT_TRUE(step.interrupted());
  EXPECT_EQ(step.failure()->code, "simulation_request_cancelled");
  EXPECT_EQ(context.sent.size(), 2U);  // the reset and its cancel
}

// A started follow-up completes by itself (the port ran them in one step).
TEST(SimulationReset, AnEndDuringTheFollowUpsWaitsForThem) {
  SimulationRig sim;
  auto action = sim.rig.Make("simulation.reset", {});
  auto context = sim.rig.Context();
  LeafStep step = LeafStep::Succeeded();
  ResetSucceeded(context, *action, step);
  const auto ended = action->End(context);
  EXPECT_FALSE(ended.ended());
  EXPECT_EQ(context.Last().command, "reset_active_tcp");  // no cancel sent
}

// production_ports.py `latch_between_nodes`: the Manager's refusal is
// `pose_source_apply_failed` with its code as the reason.
TEST(SimulationReset, ARefusedLatchIsAPoseSourceApplyFailure) {
  SimulationRig sim;
  auto action = sim.rig.Make("simulation.reset", {});
  auto context = sim.rig.Context();
  LeafStep step = LeafStep::Succeeded();
  ResetSucceeded(context, *action, step);
  step = action->Resume(context, ResultOf(context.LastRef(), {{"robots", Arr({})}}));
  step = action->Resume(context, ResultOf(context.LastRef(), {{"runtime_identity", Obj(Identity())}}));
  step = action->Resume(context, Refused(context.LastRef(), "scene_runtime_identity_stale", "stale"));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code, "pose_source_apply_failed");
  EXPECT_EQ(step.failure()->message, "between-nodes latch was refused (scene_runtime_identity_stale): stale");
  EXPECT_EQ(Member(step.failure()->details, "reason"), Text("scene_runtime_identity_stale"));
}

TEST(SimulationReset, AnOwnerOfAnotherDeploymentIsAPoseSourceApplyFailure) {
  SimulationRig sim;
  auto action = sim.rig.Make("simulation.reset", {});
  auto context = sim.rig.Context();
  LeafStep step = LeafStep::Succeeded();
  ResetSucceeded(context, *action, step);
  step = action->Resume(context, ResultOf(context.LastRef(), {{"robots", Arr({})}}));
  auto other = Identity();
  other[1].second = Text("bundle-other");
  step = action->Resume(context, ResultOf(context.LastRef(), {{"runtime_identity", Obj(other)}}));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code, "pose_source_apply_failed");
  EXPECT_EQ(step.failure()->message,
            "between-nodes pose-source apply failed: scene-runtime owner and captured Program deployment "
            "disagree (scene_runtime_latch_failed)");
  EXPECT_EQ(Member(step.failure()->details, "reason"), Text("scene_runtime_latch_failed"));
}

// --- The port's `_prepare` (test_program_simulation_port.py). ---

TEST(SimulationNodes, SetStateAndStepCarryThePortsMembers) {
  SimulationRig sim;
  auto play = sim.rig.Make("simulation.set_state", {{"state", Text("play")}});
  auto context = sim.rig.Context();
  ASSERT_TRUE(play->Enter(context).running());
  EXPECT_EQ(context.Last().command, "simulation_set_state");
  EXPECT_EQ(M(context.Last(), "state"), Text("play"));
  auto stop = sim.rig.Make("simulation.set_state", {{"state", Text("stop")}}, "n2");
  auto refused = sim.rig.Context("n2");
  const LeafStep step = stop->Enter(refused);
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code, "owner_request_failed");
  EXPECT_EQ(step.failure()->message, "simulation.set_state requires play or pause");
  EXPECT_TRUE(refused.sent.empty());
  auto fractional = sim.rig.Make("simulation.step", {{"steps", Num(1.5)}}, "n3");
  auto steps = sim.rig.Context("n3");
  EXPECT_EQ(fractional->Enter(steps).failure()->message, "simulation.step requires one exact integer");
}

TEST(SimulationNodes, AnEntityPoseIsResolvedToTheSimulatorsEntityAndFrame) {
  SimulationRig sim;
  CanonicalValue::Object pose{{"frame_ref", Obj({{"kind", Text("scene_resource")}, {"scene_resource_id", Text("box")}})},
                              {"position_m", Arr({Num(0.1), Num(0.2), Num(0.3)})},
                              {"orientation", Obj({{"rpy_deg", Arr({Num(0.0), Num(0.0), Num(90.0)})}})}};
  auto action = sim.rig.Make("simulation.set_entity_pose",
                             {{"pose", Obj(pose)}, {"scene_resource_id", Text("box")}});
  auto context = sim.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_EQ(context.Last().command, "simulation_set_entity_pose");
  EXPECT_EQ(M(context.Last(), "entity"), Text("/World/Box"));
  const auto &sent = M(context.Last(), "pose").as_object();
  EXPECT_EQ(Member(sent, "frame_id"), Text("/World/Box"));
  EXPECT_EQ(Member(sent, "position_m"), Arr({Num(0.1), Num(0.2), Num(0.3)}));
  EXPECT_EQ(Member(sent, "orientation_rpy_deg"), Arr({Num(0.0), Num(0.0), Num(90.0)}));

  // A target frame: the Program Binding's compiled frame; a cell frame: the
  // Deployment's.
  CanonicalValue::Object target = pose;
  target[0].second = Obj({{"kind", Text("target_frame")},
                          {"frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("tcp")}})}});
  auto framed = sim.rig.Make("simulation.set_entity_pose", {{"pose", Obj(target)}, {"scene_resource_id", Text("box")}},
                             "n2");
  auto framed_context = sim.rig.Context("n2");
  ASSERT_TRUE(framed->Enter(framed_context).running());
  EXPECT_EQ(Member(M(framed_context.Last(), "pose").as_object(), "frame_id"), Text("arm/link_tcp"));
}

TEST(SimulationNodes, AnEntityPoseRefusesWhatThePortRefused) {
  SimulationRig sim;
  const auto refused = [&](CanonicalValue::Object parameters, const std::string &id) {
    auto action = sim.rig.Make("simulation.set_entity_pose", std::move(parameters), id);
    auto context = sim.rig.Context(id);
    const LeafStep step = action->Enter(context);
    EXPECT_TRUE(context.sent.empty());
    return step.failure().value_or(NodeFailure{});
  };
  // An object the Deployment links no entity for.
  auto unmapped = refused({{"pose", Pose()}, {"scene_resource_id", Text("cup")}}, "n1");
  EXPECT_EQ(unmapped.code, "owner_request_failed");
  EXPECT_EQ(unmapped.message, "scene resource 'cup' has no simulator entity mapping");
  // An undeclared object.
  EXPECT_EQ(refused({{"pose", Pose()}, {"scene_resource_id", Text("bin")}}, "n2").message,
            "scene_resource_id is not declared by the Program");
  // A cell frame without the Deployment's object links.
  sim.context.cell_frame_id.reset();
  auto cell = refused({{"pose", Pose()}, {"scene_resource_id", Text("box")}}, "n3");
  EXPECT_EQ(cell.code, "simulation_cell_frame_unavailable");
  EXPECT_EQ(cell.message,
            "the active Deployment links no simulation entity, so the simulator cell frame is unknown");
}

}  // namespace
}  // namespace manyforge::program_engine::test
