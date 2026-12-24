#include <manyforge_roboplan/ros2_control_component_state.hpp>

#include <gtest/gtest.h>

namespace manyforge::roboplan_backend {
namespace {

using Lifecycle = core::ComponentLifecycle;
using Activity = core::ComponentActivity;

[[nodiscard]] Ros2ControlObservation Prepared() {
  Ros2ControlObservation observation;
  observation.controller_manager_present = true;
  observation.observed = true;
  observation.controller_loaded = true;
  observation.hardware_active = true;
  return observation;
}

TEST(Ros2ControlComponentState, LifecycleIsWhatTheControllerManagerReports) {
  EXPECT_EQ(ros2_control_component_state({}, 7).lifecycle, Lifecycle::kOffline);
  EXPECT_EQ(ros2_control_component_state({}, 7).reason->code, "controller_manager_unavailable");
  auto observation = Prepared();
  const auto prepared = ros2_control_component_state(observation, 7);
  EXPECT_EQ(prepared.lifecycle, Lifecycle::kPrepared);
  EXPECT_EQ(prepared.observed_at_ns, 7);
  EXPECT_FALSE(prepared.fault != nullptr);
  observation.controller_active = true;
  EXPECT_EQ(ros2_control_component_state(observation, 7).lifecycle, Lifecycle::kEnabled);
  observation.hardware_active = false;
  EXPECT_EQ(ros2_control_component_state(observation, 7).lifecycle, Lifecycle::kNotPrepared);
}

TEST(Ros2ControlComponentState, EndedLoadIsIndependentOfTheControllerLifecycle) {
  auto observation = Prepared();
  observation.controller_load_ended = true;
  const auto prepared = ros2_control_component_state(observation, 7);
  EXPECT_TRUE(prepared.launch_restart_required);
  EXPECT_EQ(prepared.lifecycle, Lifecycle::kPrepared);
  observation.controller_active = true;
  EXPECT_EQ(ros2_control_component_state(observation, 7).lifecycle, Lifecycle::kEnabled);
  observation.observed = false;
  EXPECT_EQ(ros2_control_component_state(observation, 7).lifecycle, Lifecycle::kOffline);
  observation.process_fault = Ros2ControlFault{};
  const auto state = ros2_control_component_state(observation, 7);
  EXPECT_EQ(state.lifecycle, Lifecycle::kFault);
  EXPECT_TRUE(state.launch_restart_required);
}

TEST(Ros2ControlComponentState, OnlyAConfirmedProcessExitRequiresRestartAfterAHealthFault) {
  auto observation = Prepared();
  observation.process_fault = Ros2ControlFault{};
  EXPECT_FALSE(ros2_control_component_state(observation, 7).launch_restart_required);
  observation.process_fault->process_exit = Ros2ControlProcessExit{};
  EXPECT_TRUE(ros2_control_component_state(observation, 7).launch_restart_required);
}

TEST(Ros2ControlComponentState, AnExitedLaunchsFaultSaysHowItEnded) {
  auto observation = Prepared();
  observation.process_fault = Ros2ControlFault{};
  observation.process_fault->process_exit =
      Ros2ControlProcessExit{4242, true, "description.sha", "controllers.sha", std::nullopt, 11};
  const auto state = ros2_control_component_state(observation, 7);
  ASSERT_NE(state.fault, nullptr);
  const auto *details = state.fault->details.Ascomponent_fault();
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(details->pid, 4242);
  EXPECT_EQ(details->signal, 11);
  EXPECT_FALSE(details->exit_status.has_value());
}

TEST(Ros2ControlComponentState, AnExitedLaunchIsAFaultWithRecover) {
  auto observation = Prepared();
  observation.process_fault = Ros2ControlFault{};
  const auto state = ros2_control_component_state(observation, 3);
  EXPECT_EQ(state.lifecycle, Lifecycle::kFault);
  ASSERT_TRUE(state.fault != nullptr);
  EXPECT_EQ(state.fault->code, core::FaultCode::kProcessExited);
  EXPECT_EQ(state.fault->operator_action, core::FaultOperatorAction::kRecover);
  EXPECT_EQ(state.fault->since_ns, 3);
  EXPECT_FALSE(state.fault->external_text.has_value());

  // The launch's last output lines are the fault's outside text (H-5).
  core::ExternalText tail;
  tail.text = "[ros2_control_node-2]: driver failed";
  observation.process_fault = Ros2ControlFault{std::nullopt, tail, std::nullopt};
  const auto with_tail = ros2_control_component_state(observation, 3);
  ASSERT_TRUE(with_tail.fault->external_text.has_value());
  EXPECT_EQ(with_tail.fault->external_text->text, "[ros2_control_node-2]: driver failed");
  EXPECT_FALSE(with_tail.fault->external_text->cut);
}

// A failed ROS transport inside ManyForge is its own fault, not an exited
// process: Recover rebuilds the transport.
TEST(Ros2ControlComponentState, AFailedRosTransportIsItsOwnFaultWithRecover) {
  auto observation = Prepared();
  observation.transport_fault = Ros2ControlFault{};
  observation.process_fault = Ros2ControlFault{};
  const auto state = ros2_control_component_state(observation, 3);
  EXPECT_EQ(state.lifecycle, Lifecycle::kFault);
  ASSERT_TRUE(state.fault != nullptr);
  EXPECT_EQ(state.fault->code, core::FaultCode::kRosTransportFailed);
  EXPECT_EQ(state.fault->operator_action, core::FaultOperatorAction::kRecover);
  EXPECT_TRUE(state.fault->clearable);
}

// The typed error an executor callback threw stays the transport fault's
// typed cause (C18), not text.
TEST(Ros2ControlComponentState, AFailedRosTransportKeepsItsTypedCause) {
  auto observation = Prepared();
  Ros2ControlFault failed;
  core::ErrorCause cause;
  cause.code = "ros_graph_watch_failed";
  cause.producer = "kernel";
  failed.cause = cause;
  observation.transport_fault = failed;
  const auto state = ros2_control_component_state(observation, 3);
  ASSERT_TRUE(state.fault != nullptr);
  EXPECT_EQ(state.fault->code, core::FaultCode::kRosTransportFailed);
  ASSERT_TRUE(state.fault->cause.has_value());
  EXPECT_EQ(state.fault->cause->code, "ros_graph_watch_failed");
  EXPECT_FALSE(state.fault->external_text.has_value());
}

// OD-245: an owner stall offers no action while it lasts and is gone once the
// observation no longer carries it.
TEST(Ros2ControlComponentState, AnOwnerStallOffersNoActionAndEndsWithTheStall) {
  auto observation = Prepared();
  observation.owner_stalled = true;
  const auto stalled = ros2_control_component_state(observation, 3);
  EXPECT_EQ(stalled.lifecycle, Lifecycle::kFault);
  EXPECT_EQ(stalled.activity, Activity::kUnknown);
  ASSERT_TRUE(stalled.fault != nullptr);
  EXPECT_EQ(stalled.fault->code, core::FaultCode::kOwnerStalled);
  EXPECT_EQ(stalled.fault->operator_action, core::FaultOperatorAction::kNone);
  EXPECT_FALSE(stalled.fault->clearable);
  observation.owner_stalled = false;
  const auto ended = ros2_control_component_state(observation, 4);
  EXPECT_FALSE(ended.fault != nullptr);
  EXPECT_EQ(ended.lifecycle, Lifecycle::kPrepared);
}

TEST(Ros2ControlComponentState, StaleLiveFeedbackKeepsTheFaultAndPartialToolReason) {
  auto observation = Prepared();
  observation.partially_active = true;
  observation.streams = {{"gripper_feedback", core::StreamFreshness::kStale, 500}};
  const auto tool = ros2_control_component_state(observation, 1);
  EXPECT_EQ(tool.lifecycle, Lifecycle::kFault);
  ASSERT_TRUE(tool.fault);
  EXPECT_EQ(tool.fault->code, core::FaultCode::kStreamStale);
  ASSERT_TRUE(tool.reason);
  EXPECT_EQ(tool.reason->code, "ros2_control_partial_activation");
  observation.controller_manager_present = false;
  const auto offline = ros2_control_component_state(observation, 2);
  EXPECT_EQ(offline.lifecycle, Lifecycle::kOffline);
  ASSERT_TRUE(offline.reason);
  EXPECT_EQ(offline.reason->code, "controller_manager_unavailable");
}

TEST(Ros2ControlComponentState, PausedSimulationKeepsThePartialToolReason) {
  auto observation = Prepared();
  observation.partially_active = true;
  observation.simulated = true;
  observation.streams = {{"gripper_feedback", core::StreamFreshness::kStale, 500}};
  const auto tool = ros2_control_component_state(observation, 1);
  EXPECT_EQ(tool.lifecycle, Lifecycle::kNotPrepared);
  ASSERT_TRUE(tool.reason);
  EXPECT_EQ(tool.reason->code, "ros2_control_partial_activation");
}

TEST(Ros2ControlComponentState, AStaleOwnStreamIsAFaultExceptInASimulator) {
  auto observation = Prepared();
  observation.controller_active = true;
  observation.streams = {{"measured_joints", core::StreamFreshness::kStale, 500}};
  const auto robot = ros2_control_component_state(observation, 1);
  EXPECT_EQ(robot.lifecycle, Lifecycle::kFault);
  EXPECT_EQ(robot.fault->code, core::FaultCode::kStreamStale);
  observation.simulated = true;
  const auto simulated = ros2_control_component_state(observation, 1);
  EXPECT_FALSE(simulated.fault != nullptr);
  EXPECT_EQ(simulated.streams.front().freshness, core::StreamFreshness::kStale);
  EXPECT_EQ(simulated.reason->code, "simulation_not_playing");
}

// A simulation that isn't playing keeps the lifecycle the controller
// reports (an enabled robot stays enabled) with the reason; playing again
// drops the reason.
TEST(Ros2ControlComponentState, ASimulatorNotPlayingKeepsTheControllersLifecycleWithTheReason) {
  auto observation = Prepared();
  observation.simulated = true;
  observation.streams = {{"measured_joints", core::StreamFreshness::kStale, 500}};
  const auto prepared = ros2_control_component_state(observation, 1);
  EXPECT_EQ(prepared.lifecycle, Lifecycle::kPrepared);
  EXPECT_EQ(prepared.reason->code, "simulation_not_playing");
  observation.controller_active = true;
  const auto enabled = ros2_control_component_state(observation, 1);
  EXPECT_EQ(enabled.lifecycle, Lifecycle::kEnabled);
  EXPECT_EQ(enabled.reason->code, "simulation_not_playing");
  Ros2ControlObservation gripper;
  gripper.simulated = true;
  gripper.local_owner_ready = true;
  gripper.local_owner_enabled = true;
  gripper.streams = {{"gripper_feedback", core::StreamFreshness::kStale, 500}};
  const auto tool = ros2_control_component_state(gripper, 1);
  EXPECT_EQ(tool.lifecycle, Lifecycle::kEnabled);
  EXPECT_EQ(tool.reason->code, "simulation_not_playing");
  observation.streams.front().freshness = core::StreamFreshness::kFresh;
  const auto playing = ros2_control_component_state(observation, 1);
  EXPECT_EQ(playing.lifecycle, Lifecycle::kEnabled);
  EXPECT_FALSE(playing.reason.has_value());
}

TEST(Ros2ControlComponentState, ActivityTrustsTheControllersOwnReport) {
  auto observation = Prepared();
  observation.controller_active = true;
  EXPECT_EQ(ros2_control_component_state(observation, 1).activity, Activity::kIdle);
  observation.goal_running = true;
  EXPECT_EQ(ros2_control_component_state(observation, 1).activity, Activity::kBusy);
  observation.goal_running = false;
  observation.decelerating = true;  // a cancelled goal whose reference still moves
  EXPECT_EQ(ros2_control_component_state(observation, 1).activity, Activity::kBusy);
  observation.decelerating = false;
  observation.reset_in_progress = true;
  EXPECT_EQ(ros2_control_component_state(observation, 1).activity, Activity::kBusy);
  // A goal whose result cannot come back.
  Ros2ControlObservation lost;
  lost.goal_running = true;
  EXPECT_EQ(ros2_control_component_state(lost, 1).activity, Activity::kUnknown);
}

TEST(Ros2ControlComponentState, UnissuedLateCancelIsFaultAndUnknown) {
  auto observation = Prepared();
  observation.controller_active = true;
  observation.guard_fault =
      Ros2ControlFault{core::ErrorReason::late_goal_cancel_unscheduled, std::nullopt, std::nullopt};
  observation.goal_outcome_unknown = true;
  const auto state = ros2_control_component_state(observation, 1);
  ASSERT_TRUE(state.fault);
  EXPECT_EQ(state.fault->code, core::FaultCode::kCommunication);
  EXPECT_EQ(state.fault->reason, core::ErrorReason::late_goal_cancel_unscheduled);
  EXPECT_EQ(state.activity, Activity::kUnknown);
}

// An open goal (the Stop's braking goal included) whose result hasn't come
// back by its expected end plus the lane's existing bound
// (`hard_stop_completion_timeout_s`) is `unknown`, never `busy` forever.
TEST(Ros2ControlComponentState, AGoalWithoutItsResultPastItsEndAndTheLaneBoundIsUnknown) {
  auto observation = Prepared();
  observation.controller_active = true;
  observation.goal_running = true;
  observation.goal_result_bound_ns = 2'000'000'000;
  observation.goal_past_end_ns = -500'000'000;  // still before its end
  EXPECT_EQ(ros2_control_component_state(observation, 1).activity, Activity::kBusy);
  observation.goal_past_end_ns = 2'000'000'000;
  EXPECT_EQ(ros2_control_component_state(observation, 1).activity, Activity::kBusy);
  observation.goal_past_end_ns = 2'000'000'001;
  EXPECT_EQ(ros2_control_component_state(observation, 1).activity, Activity::kUnknown);
  // Its result came back: the controller's report decides again.
  observation.goal_running = false;
  EXPECT_EQ(ros2_control_component_state(observation, 1).activity, Activity::kIdle);
  // Without a bound (a tool), an open goal stays the controller's report.
  observation.goal_running = true;
  observation.goal_result_bound_ns.reset();
  EXPECT_EQ(ros2_control_component_state(observation, 1).activity, Activity::kBusy);
}

TEST(Ros2ControlComponentState, ALocalGripperOwnerReportsItsReadiness) {
  Ros2ControlObservation observation;
  observation.local_owner_ready = false;
  EXPECT_EQ(ros2_control_component_state(observation, 1).lifecycle, Lifecycle::kNotPrepared);
  observation.local_owner_ready = true;
  EXPECT_EQ(ros2_control_component_state(observation, 1).lifecycle, Lifecycle::kPrepared);
  observation.local_owner_enabled = true;
  EXPECT_EQ(ros2_control_component_state(observation, 1).lifecycle, Lifecycle::kEnabled);
}

} // namespace
} // namespace manyforge::roboplan_backend
