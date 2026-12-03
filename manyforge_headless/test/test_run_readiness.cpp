// RunReadiness, the one rule the Manager and Headless run (S1.10). Ported
// from manyforge_headless_api/tests/test_component_model.py (its readiness
// rows stay there as the reference, through the binding).

#include "manyforge_headless/operator_alarm_owner.hpp"
#include "manyforge_headless/run_readiness.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace manyforge::headless {
namespace {

using content_identity::CanonicalValue;
using Object = CanonicalValue::Object;
using Array = CanonicalValue::Array;

CanonicalValue Text(const char *text) { return CanonicalValue(text); }

CanonicalValue State(const std::string &id, const std::string &lifecycle = "enabled",
                     Object extra = {}) {
  Object state{{"activity", Text("idle")},
               {"capabilities", CanonicalValue(Array{})},
               {"component_id", CanonicalValue(id)},
               {"lifecycle", CanonicalValue(lifecycle)},
               {"observed_at_ns", CanonicalValue(1.0)},
               {"streams", CanonicalValue(Array{})}};
  for (auto &[name, value] : extra) {
    std::erase_if(state, [&](const auto &member) { return member.first == name; });
    state.emplace_back(name, std::move(value));
  }
  return CanonicalValue(std::move(state));
}

CanonicalValue Fault() {
  return CanonicalValue(Object{{"clearable", CanonicalValue(true)},
                               {"code", Text("robot_fault")},
                               {"message", Text("Robot stopped itself")},
                               {"operator_action", Text("recover")},
                               {"since_ns", CanonicalValue(1.0)}});
}

struct Model {
  Array states{State("robot"), State("gripper")};
  CanonicalValue latch{Object{{"causes", CanonicalValue(Array{})},
                              {"latched", CanonicalValue(false)}}};
  Array samples{};
  Array holds{};
  Array required{};
  Array motion{};
  Array blocks{};

  [[nodiscard]] CanonicalValue Value() const {
    return CanonicalValue(Object{
        {"cell_latch", latch},
        {"component_states", CanonicalValue(states)},
        {"execution_blocks", CanonicalValue(blocks)},
        {"program_motion_component_ids", CanonicalValue(motion)},
        {"required_signal_ids", CanonicalValue(required)},
        {"rule_holds", CanonicalValue(holds)},
        {"signal_samples", CanonicalValue(samples)},
    });
  }
};

CanonicalValue Ready(const Model &model, const std::string &state = "idle_after_reset",
                     const bool resume = false, const bool manual = false,
                     const CanonicalValue &status = CanonicalValue(nullptr)) {
  return RunReadiness(model.Value(), RunCycleFacts{state, resume}, status, manual);
}

std::vector<std::string> Codes(const CanonicalValue &readiness) {
  std::vector<std::string> codes;
  for (const auto &reason : readiness.find_object_member("blocked_reasons")->as_array())
    codes.push_back(reason.find_object_member("code")->as_string());
  return codes;
}

bool Flag(const CanonicalValue &readiness, const char *name) {
  return readiness.find_object_member(name)->as_bool();
}

std::string Message(const CanonicalValue &readiness, const std::size_t index = 0U) {
  return readiness.find_object_member("blocked_reasons")
      ->as_array()
      .at(index)
      .find_object_member("message")
      ->as_string();
}

TEST(RunReadiness, AllEnabledAndIdleCanExecute) {
  const auto readiness = Ready(Model{});
  EXPECT_TRUE(Flag(readiness, "can_execute"));
  EXPECT_FALSE(Flag(readiness, "can_resume"));
  EXPECT_TRUE(Flag(readiness, "motion_clear"));
  EXPECT_TRUE(Codes(readiness).empty());
}

TEST(RunReadiness, LatchedCellBlocksWithItsSummary) {
  Model model;
  model.latch = CanonicalValue(Object{
      {"causes", CanonicalValue(Array{CanonicalValue(Object{
                     {"component_id", Text("robot")},
                     {"fault", Fault()},
                     {"kind", Text("fault")}})})},
      {"latched", CanonicalValue(true)}});
  const auto readiness = Ready(model);
  EXPECT_EQ(Codes(readiness), std::vector<std::string>{"cell_latched"});
  EXPECT_EQ(Message(readiness), "robot: Robot stopped itself");
}

TEST(RunReadiness, LatchSummaryCountsEveryCause) {
  Model model;
  model.latch = CanonicalValue(Object{
      {"causes",
       CanonicalValue(Array{
           CanonicalValue(Object{{"component_id", Text("robot")},
                                 {"fault", Fault()},
                                 {"kind", Text("fault")}}),
           CanonicalValue(Object{{"component_id", Text("io")},
                                 {"kind", Text("offline")}})})},
      {"latched", CanonicalValue(true)}});
  EXPECT_EQ(Message(Ready(model)),
            "2 errors require attention \xC2\xB7 robot: Robot stopped itself");
}

TEST(RunReadiness, PreparedComponentIsNotEnabledWithItsId) {
  Model model;
  model.states = {State("robot", "prepared"), State("gripper")};
  const auto readiness = Ready(model);
  EXPECT_FALSE(Flag(readiness, "can_execute"));
  ASSERT_EQ(Codes(readiness), std::vector<std::string>{"component_not_enabled"});
  EXPECT_EQ(Message(readiness), "robot is not enabled");
}

TEST(RunReadiness, SimulatorNeverBlocks) {
  Model model;
  model.states = {State("isaac_sim", "offline",
                        {{"capabilities", CanonicalValue(Array{Text("sim_reset")})},
                         {"reason", CanonicalValue(Object{
                                        {"code", Text("simulator_unreachable")},
                                        {"message", Text("down")}})}})};
  EXPECT_TRUE(Flag(Ready(model), "can_execute"));
}

TEST(RunReadiness, UnhealthyComponentNamesItself) {
  Model model;
  model.states = {State("robot", "fault", {{"fault", Fault()}})};
  const auto readiness = Ready(model);
  ASSERT_EQ(Codes(readiness), std::vector<std::string>{"component_unhealthy"});
  EXPECT_EQ(Message(readiness), "robot is fault: Robot stopped itself");
}

TEST(RunReadiness, RuleHoldBlocksOnlyWhenItsScopeMeetsTheProgram) {
  Model model;
  model.holds = {CanonicalValue(Object{
      {"code", Text("rule_holds")},
      {"details", CanonicalValue(Object{{"component_ids", Text("other")},
                                        {"rule_id", Text("door")},
                                        {"scope", Text("execution_groups")}})},
      {"message", Text("held")}})};
  model.motion = {Text("robot")};
  const auto readiness = Ready(model);
  EXPECT_TRUE(Flag(readiness, "can_execute"));
  ASSERT_EQ(Codes(readiness), std::vector<std::string>{"rule_holds"});
  model.motion = {Text("other")};
  EXPECT_FALSE(Flag(Ready(model), "can_execute"));
  // A hold gates only its own scope: motion stays clear.
  EXPECT_TRUE(Flag(Ready(model, "running", true), "motion_clear"));
}

TEST(RunReadiness, StaleRequiredInputNamesItsSignal) {
  Model model;
  model.required = {Text("door")};
  const auto readiness = Ready(model);
  ASSERT_EQ(Codes(readiness), std::vector<std::string>{"input_not_fresh"});
  EXPECT_EQ(Message(readiness), "door has no fresh value");
}

TEST(RunReadiness, RunsAndResume) {
  EXPECT_EQ(Codes(Ready(Model{}, "starting")),
            std::vector<std::string>{"run_in_progress"});
  EXPECT_EQ(Codes(Ready(Model{}, "running")),
            (std::vector<std::string>{"run_in_progress", "program_motion_running"}));
  EXPECT_TRUE(Flag(Ready(Model{}, "running", true), "can_resume"));
  EXPECT_FALSE(Flag(Ready(Model{}, "running", true, true), "can_resume"));
}

TEST(RunReadiness, UnknownCycleBlocksWithItsReason) {
  const auto readiness =
      RunReadiness(Model{}.Value(), RunCycleUnknown{"program_control_source_unavailable"},
                   CanonicalValue(nullptr), false);
  EXPECT_EQ(Codes(readiness),
            std::vector<std::string>{"program_control_source_unavailable"});
  EXPECT_EQ(Message(readiness), "The Program state is unavailable");
}

TEST(RunReadiness, NonExecutableProgramNamesItsTargets) {
  const CanonicalValue status(Object{
      {"executable", CanonicalValue(false)},
      {"message", Text("The Program can't run in this Deployment")},
      {"non_executable",
       CanonicalValue(Object{{"unresolved_targets",
                              CanonicalValue(Array{CanonicalValue(Object{
                                  {"target", CanonicalValue(Object{
                                                 {"command_target_id", Text("arm")},
                                                 {"component_id", Text("ur5e_robot")}})}})})}})},
      {"program_revision", Text("sha256:aa")}});
  const auto readiness = Ready(Model{}, "idle_after_reset", false, false, status);
  ASSERT_EQ(Codes(readiness), std::vector<std::string>{"program_not_executable"});
  EXPECT_EQ(Message(readiness),
            "The Program can't run in this Deployment (ur5e_robot / arm)");
}

TEST(RunReadiness, CycleFactsAndManualOperationFromTheirReplies) {
  const auto facts = RunCycleFactsOf(CanonicalValue(Object{
      {"allowed_commands",
       CanonicalValue(Array{CanonicalValue(Object{
           {"allowed", CanonicalValue(true)},
           {"command_kind", Text("program_resume_halt")}})})},
      {"state", Text("running")}}));
  EXPECT_EQ(facts.state, "running");
  EXPECT_TRUE(facts.resume_halt_allowed);
  const auto control = [](const bool resident) {
    return CanonicalValue(Object{{"control_state",
                                  CanonicalValue(Object{{"manual_operations",
                                                         CanonicalValue(Array{CanonicalValue(Object{
                                                             {"resident", CanonicalValue(resident)}})})}})}});
  };
  EXPECT_TRUE(ManualOperationResident(control(true)));
  EXPECT_FALSE(ManualOperationResident(control(false)));
  EXPECT_FALSE(ManualOperationResident(CanonicalValue(nullptr)));
}

TEST(RunReadiness, MalformedModelIsRefused) {
  EXPECT_THROW(static_cast<void>(RunReadiness(CanonicalValue(Object{}),
                                              RunCycleFacts{"idle_after_reset", false},
                                              CanonicalValue(nullptr), false)),
               OperatorAlarmError);
}

}  // namespace
}  // namespace manyforge::headless
