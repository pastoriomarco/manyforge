// OD-427: the `simulation.*` nodes at the engine. Reference tests of
// manyforge_behavior/tests/test_production_ports.py (the six
// SimulationResetPoseSourceTaskPort cases, KEEP-AS-REFERENCE) and of
// manyforge_ros/test/test_program_simulation_port.py's `_prepare` and
// `_pose_for_simulator` (the members the port handed its client, now the
// host simulator element's request). A fake link answers by hand.

#include "node_action_test_support.hpp"
#include "typed_values_support.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] const CanonicalValue &M(const SentRequest &request, const std::string_view name) {
  return Member(request.members, name);
}

[[nodiscard]] HeldEvent Succeeded(const FakeContext &context, const RequestRef ref) {
  return CompleteResultOf(context, ref, {{"outcome", Text("succeeded")}});
}

[[nodiscard]] HeldEvent Refused(const RequestRef ref, std::string code,
                                const std::optional<ErrorReason> reason = std::nullopt) {
  return RefusalFrame(ref.link, ref.request_id, std::move(code), {}, reason, "execution_host");
}

[[nodiscard]] CanonicalValue::Object Identity() {
  // Typed SceneRuntimeIdentity (l2.fbs:34-40): no scene_runtime_id; the three
  // generations are required members.
  return {{"deployment_generation", Int(0)}, {"graph_revision", Text("")}, {"program_generation", Int(0)},
          {"retained_bundle_id", Text("")}, {"runtime_generation", Int(0)}};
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
const SentRequest &ResetSucceeded(FakeContext &context, LeafAction &action, LeafStep &step) {
  EXPECT_TRUE(action.Enter(context).running());
  EXPECT_EQ(context.Last().command, "simulation_reset");
  EXPECT_TRUE(context.Last().members.empty());
  step = JudgeAct(action, context,Succeeded(context, context.LastRef()));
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
  EXPECT_EQ(link::schema_json::FindMember(tcp.members, "scene_reloaded"), nullptr);
  EXPECT_EQ(Member(tcp.element, "kind"), Text("run"));
  EXPECT_EQ(context.LastRef().link, LinkId::kExecutionHost);
  step = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"robots", Arr({})}}));
  ASSERT_TRUE(step.running());
  EXPECT_EQ(context.LastRef().link, LinkId::kManager);
  EXPECT_EQ(context.Last().command, "scene_runtime_owner_read");
  EXPECT_EQ(Member(context.Last().element, "kind"), Text("scene"));
  step = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"runtime_identity", Obj(Identity())}}));
  ASSERT_TRUE(step.running());
  EXPECT_EQ(context.Last().command, "scene_runtime_latch_between_nodes");
  EXPECT_EQ(M(context.Last(), "expected_runtime_identity"), Obj(Identity()));
  EXPECT_EQ(context.Last().members.size(), 1U);  // no resource selection: the whole Scene
  step = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), LatchAnswer()));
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
  step = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"robots", Arr({})}}));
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
  step = JudgeAct(*action, context, LinkLost{LinkId::kExecutionHost, nullptr});
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "active_tcp_reset_failed");
  EXPECT_EQ(context.sent.size(), 2U);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_simulation_reset_reports_failed_tcp_reset_without_replaying
TEST(SimulationReset, AFailedTcpResetFailsTheNodeWithoutTheLatch) {
  SimulationRig sim;
  auto action = sim.rig.Make("simulation.reset", {});
  auto context = sim.rig.Context();
  LeafStep step = LeafStep::Succeeded();
  ResetSucceeded(context, *action, step);
  // The host's refusal of the Active TCP reset: `limit_expired` is the
  // error's typed reason; `active_tcp_reset_failed` carries the refusal whole
  // as its cause (node_actions.cpp OnResult).
  step = JudgeAct(*action, context,
                  RefusalOf(context.LastRef(), "execution_owner_unavailable", {}, ErrorReason::limit_expired));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "active_tcp_reset_failed");
  EXPECT_FALSE(step.failure()->reason().has_value());
  ASSERT_NE(step.failure()->cause(), nullptr);
  EXPECT_EQ(step.failure()->cause()->code()->string_view(), "execution_owner_unavailable");
  EXPECT_EQ(step.failure()->cause()->reason(),
            std::optional<ErrorReason>(ErrorReason::limit_expired));
  EXPECT_EQ(context.sent.size(), 2U);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_simulation_reset_hook_only_runs_for_known_success
TEST(SimulationReset, OnlyAKnownResetSuccessHasFollowUps) {
  SimulationRig sim;
  auto failed = sim.rig.Make("simulation.reset", {});
  auto context = sim.rig.Context();
  ASSERT_TRUE(failed->Enter(context).running());
  const LeafStep step = JudgeAct(*failed,
      context, CompleteResultOf(context, context.LastRef(),
                        {{"outcome", Text("failed")},
                         {"terminal_error",
                          Obj({{"code", Text("simulation_control_failed")},
                               {"details", Obj({})},
                               {"producer", Text("execution_host")},
                               {"external_text", Obj({{"text", Text("ResetSimulation service not available")},
                                                      {"cut", Flag(false)}})}})}}));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "simulation_control_failed");
  // The host's own words are the error's outside text (C19, OD-516 (3.2)).
  ASSERT_NE(step.failure()->external_text(), nullptr);
  EXPECT_EQ(step.failure()->external_text()->text()->string_view(), "ResetSimulation service not available");
  EXPECT_FALSE(step.failure()->external_text()->cut());
  EXPECT_EQ(context.sent.size(), 1U);
  // Another simulator node never resets the TCP.
  auto stepped = sim.rig.Make("simulation.step", {{"steps", Int(2)}}, "n2");
  auto other = sim.rig.Context("n2");
  ASSERT_TRUE(stepped->Enter(other).running());
  EXPECT_TRUE(JudgeAct(*stepped, other, Succeeded(other, other.LastRef())).succeeded());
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
  const LeafStep step = JudgeAct(*action,
      context, CompleteResultOf(context, reset, {{"outcome", Text("interrupted")},
                                {"terminal_error",
                                 Obj({{"code", Text("simulation_request_cancelled")},
                                      {"details", Obj({})},
                                      {"producer", Text("execution_host")}})}}));
  ASSERT_TRUE(step.interrupted());
  EXPECT_EQ(step.failure()->code(), "simulation_request_cancelled");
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

// production_ports.py `latch_between_nodes`: the Manager's refusal becomes
// `pose_source_apply_failed`, its error whole as the cause (E-1).
TEST(SimulationReset, ARefusedLatchIsAPoseSourceApplyFailure) {
  SimulationRig sim;
  auto action = sim.rig.Make("simulation.reset", {});
  auto context = sim.rig.Context();
  LeafStep step = LeafStep::Succeeded();
  ResetSucceeded(context, *action, step);
  step = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"robots", Arr({})}}));
  step = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"runtime_identity", Obj(Identity())}}));
  step = JudgeAct(*action, context, Refused(context.LastRef(), "scene_runtime_identity_stale"));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "pose_source_apply_failed");
  EXPECT_EQ(step.failure()->reason(), std::optional<ErrorReason>(ErrorReason::latch_refused));
  const auto *details = step.failure()->error().details_as_apply();
  ASSERT_NE(details, nullptr);
  ASSERT_TRUE(details->phase().has_value());
  EXPECT_EQ(*details->phase(), link::ErrorDetailsApplyPhase::latch);
  // The Manager's refusal whole as the cause (C18), named by its code.
  ASSERT_NE(step.failure()->cause(), nullptr);
  EXPECT_EQ(step.failure()->cause()->code()->string_view(), "scene_runtime_identity_stale");
}

TEST(SimulationReset, AnOwnerOfAnotherDeploymentIsAPoseSourceApplyFailure) {
  SimulationRig sim;
  auto action = sim.rig.Make("simulation.reset", {});
  auto context = sim.rig.Context();
  LeafStep step = LeafStep::Succeeded();
  ResetSucceeded(context, *action, step);
  step = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"robots", Arr({})}}));
  auto other = Identity();
  other[3].second = Text("bundle-other");  // retained_bundle_id
  step = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"runtime_identity", Obj(other)}}));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "pose_source_apply_failed");
  EXPECT_EQ(step.failure()->reason(), std::optional<ErrorReason>(ErrorReason::scene_runtime_latch_failed));
  const auto *details = step.failure()->error().details_as_apply();
  ASSERT_NE(details, nullptr);
  ASSERT_TRUE(details->phase().has_value());
  EXPECT_EQ(*details->phase(), link::ErrorDetailsApplyPhase::latch);
  ASSERT_NE(details->problem(), nullptr);
  EXPECT_EQ(details->problem()->path()->string_view(), "deployment");
  EXPECT_EQ(details->problem()->problem(), link::ProblemKind::mismatch);
}

// --- The port's `_prepare` (test_program_simulation_port.py). ---

TEST(SimulationNodes, SetStateAndStepCarryThePortsMembers) {
  SimulationRig sim;
  auto play = sim.rig.Make("simulation.set_state", {{"state", Text("play")}});
  auto context = sim.rig.Context();
  ASSERT_TRUE(play->Enter(context).running());
  EXPECT_EQ(context.Last().command, "simulation_set_state");
  EXPECT_EQ(M(context.Last(), "state"), Text("play"));
  // OD-493: literals are typed when the Program is read; `stop` is not a
  // SimulationStateRequest (shared.fbs:2425) and a fractional step is not a
  // ulong, so the reader refuses them. The engine's own refusal remains for
  // a node whose state or steps is unbound (node_actions.cpp
  // SimulationAction::Begin).
  {
    params::Parameters typed;
    const auto stop_literal = params::FromCanonicalValue(*params::KindOf("simulation.set_state"),
                                                         Obj({{"state", Text("stop")}}), typed);
    ASSERT_TRUE(stop_literal.has_value());
    EXPECT_EQ(stop_literal->member, "state");
    const auto fractional_literal =
        params::FromCanonicalValue(*params::KindOf("simulation.step"), Obj({{"steps", Num(1.5)}}), typed);
    ASSERT_TRUE(fractional_literal.has_value());
    EXPECT_EQ(fractional_literal->member, "steps");
  }
  auto stop = sim.rig.Make("simulation.set_state", {}, "n2");
  auto refused = sim.rig.Context("n2");
  const LeafStep step = stop->Enter(refused);
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "owner_request_failed");
  EXPECT_EQ(step.failure()->reason(), std::optional<ErrorReason>(ErrorReason::binding_invalid));
  const auto *details = step.failure()->error().details_as_owner_state();
  ASSERT_NE(details, nullptr);
  ASSERT_NE(details->problem(), nullptr);
  EXPECT_EQ(details->problem()->path()->string_view(), "state");
  EXPECT_EQ(details->problem()->problem(), link::ProblemKind::missing);
  EXPECT_TRUE(refused.sent.empty());
  auto fractional = sim.rig.Make("simulation.step", {}, "n3");
  auto steps = sim.rig.Context("n3");
  const LeafStep fractional_step = fractional->Enter(steps);
  ASSERT_TRUE(fractional_step.failed());
  EXPECT_EQ(fractional_step.failure()->code(), "owner_request_failed");
  EXPECT_EQ(fractional_step.failure()->reason(), std::optional<ErrorReason>(ErrorReason::binding_invalid));
  const auto *fractional_details = fractional_step.failure()->error().details_as_owner_state();
  ASSERT_NE(fractional_details, nullptr);
  ASSERT_NE(fractional_details->problem(), nullptr);
  EXPECT_EQ(fractional_details->problem()->path()->string_view(), "steps");
  EXPECT_EQ(fractional_details->problem()->problem(), link::ProblemKind::missing);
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

  CanonicalValue::Object cell = pose;
  cell[0].second = Obj({{"kind", Text("cell_frame")}});
  auto celled = sim.rig.Make("simulation.set_entity_pose", {{"pose", Obj(cell)}, {"scene_resource_id", Text("box")}},
                             "n3");
  auto cell_context = sim.rig.Context("n3");
  ASSERT_TRUE(celled->Enter(cell_context).running());
  EXPECT_EQ(Member(M(cell_context.Last(), "pose").as_object(), "frame_id"), Text("World"));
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
  EXPECT_EQ(unmapped.code(), "owner_request_failed");
  EXPECT_EQ(unmapped.reason(), std::optional<ErrorReason>(ErrorReason::simulator_entity_unmapped));
  // An undeclared object.
  const auto undeclared = refused({{"pose", Pose()}, {"scene_resource_id", Text("bin")}}, "n2");
  EXPECT_EQ(undeclared.code(), "owner_request_failed");
  EXPECT_EQ(undeclared.reason(), std::optional<ErrorReason>(ErrorReason::binding_invalid));
  const auto *undeclared_details = undeclared.error().details_as_owner_state();
  ASSERT_NE(undeclared_details, nullptr);
  ASSERT_NE(undeclared_details->problem(), nullptr);
  EXPECT_EQ(undeclared_details->problem()->path()->string_view(), "scene_resource_id");
  EXPECT_EQ(undeclared_details->problem()->problem(), link::ProblemKind::unknown_reference);
  // A cell frame without the Deployment's object links.
  sim.context.cell_frame_id.reset();
  auto cell = refused({{"pose", Pose()}, {"scene_resource_id", Text("box")}}, "n3");
  EXPECT_EQ(cell.code(), "simulation_cell_frame_unavailable");
  EXPECT_FALSE(cell.reason().has_value());
  EXPECT_EQ(cell.details_type(), link::ErrorDetails::none);
}

}  // namespace
}  // namespace manyforge::program_engine::test
