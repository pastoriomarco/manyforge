// RunReadiness, the one rule the Manager and Headless run (S1.10). Ported
// from manyforge_headless_api/tests/test_component_model.py (its readiness
// rows stay there as the reference, through the binding).

#include "manyforge_headless/operator_alarm_owner.hpp"
#include "manyforge_headless/run_readiness.hpp"

#include <gtest/gtest.h>

#include <set>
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
                               {"code", Text("fault_vendor")},
                               // The controller's own text (OD-518 D-C4).
                               {"external_text", CanonicalValue(Object{
                                                     {"cut", CanonicalValue(false)},
                                                     {"text", Text("Robot stopped itself")}})},
                               {"operator_action", Text("recover")},
                               {"since_ns", CanonicalValue(1.0)},
                               {"since_utc_ns", CanonicalValue(2.0)}});
}

/// The component state producer's Stop (execution_host_responses.cpp
/// ComponentStopValue): no text but the controller's own.
CanonicalValue Stop() {
  return CanonicalValue(Object{{"code", Text("estop")},
                               {"external_text", CanonicalValue(Object{
                                                     {"cut", CanonicalValue(false)},
                                                     {"text", Text("C2")}})},
                               {"since_ns", CanonicalValue(1.0)},
                               {"since_utc_ns", CanonicalValue(2.0)},
                               {"vendor_code", Text("2")}});
}

/// Fault()'s typed cause: `component_fault` with the fault's text; the
/// fault's facts stay on the component's row (ErrorCause has no details).
CanonicalValue FaultCause() {
  return CanonicalValue(Object{
      {"code", Text("component_fault")},
      {"reason", Text("component_fault")},
      {"producer", Text("component_manager")},
      {"external_text", CanonicalValue(Object{{"cut", CanonicalValue(false)},
                                              {"text", Text("Robot stopped itself")}})}});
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
                     const CanonicalValue &status = CanonicalValue(nullptr),
                     const bool authoring_allowed = true) {
  return RunReadiness(model.Value(), RunCycleFacts{state, resume}, status, manual,
                      authoring_allowed);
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

/// One blocked reason whole: typed, no text (l2.fbs ReadinessReason).
const CanonicalValue &Row(const CanonicalValue &readiness, const std::size_t index = 0U) {
  return readiness.find_object_member("blocked_reasons")->as_array().at(index);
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
  EXPECT_EQ(Row(readiness), CanonicalValue(Object{{"component_id", Text("robot")},
                                                  {"cause", FaultCause()},
                                                  {"code", Text("cell_latched")}}));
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
  // The leading cause names the reason.
  EXPECT_EQ(Row(Ready(model)), CanonicalValue(Object{{"component_id", Text("robot")},
                                                     {"cause", FaultCause()},
                                                     {"code", Text("cell_latched")}}));
}

TEST(RunReadiness, UnexplainedLatchNamesNoCause) {
  Model model;
  model.latch = CanonicalValue(Object{{"causes", CanonicalValue(Array{})},
                                      {"latched", CanonicalValue(true)}});
  EXPECT_EQ(Row(Ready(model)), CanonicalValue(Object{{"code", Text("cell_latched")}}));
}

TEST(RunReadiness, PreparedComponentIsNotEnabledWithItsId) {
  Model model;
  model.states = {State("robot", "prepared"), State("gripper")};
  const auto readiness = Ready(model);
  EXPECT_FALSE(Flag(readiness, "can_execute"));
  ASSERT_EQ(Codes(readiness), std::vector<std::string>{"component_not_enabled"});
  EXPECT_EQ(Row(readiness), CanonicalValue(Object{{"component_id", Text("robot")},
                                                  {"code", Text("component_not_enabled")}}));
}

TEST(RunReadiness, SimulatorNeverBlocks) {
  Model model;
  model.states = {State("isaac_sim", "offline",
                        {{"capabilities", CanonicalValue(Array{Text("sim_reset")})},
                         {"reason", CanonicalValue(Object{
                                        {"code", Text("simulator_unreachable")}})}})};
  EXPECT_TRUE(Flag(Ready(model), "can_execute"));
}

TEST(RunReadiness, UnhealthyComponentNamesItself) {
  Model model;
  model.states = {State("robot", "fault", {{"fault", Fault()}})};
  const auto readiness = Ready(model);
  ASSERT_EQ(Codes(readiness), std::vector<std::string>{"component_unhealthy"});
  EXPECT_EQ(Row(readiness), CanonicalValue(Object{{"component_id", Text("robot")},
                                                  {"cause", FaultCause()},
                                                  {"code", Text("component_unhealthy")}}));
}

TEST(RunReadiness, StoppedComponentCarriesItsStopAsCause) {
  Model model;
  model.states = {State("robot", "prepared", {{"stop", Stop()}})};
  const auto readiness = Ready(model);
  const CanonicalValue cause(Object{
      {"code", Text("stopped_by_estop")},
      {"producer", Text("component_manager")},
      {"external_text", CanonicalValue(Object{{"cut", CanonicalValue(false)},
                                              {"text", Text("C2")}})}});
  EXPECT_EQ(Row(readiness), CanonicalValue(Object{{"component_id", Text("robot")},
                                                  {"cause", cause},
                                                  {"code", Text("component_unhealthy")}}));
}

TEST(RunReadiness, OfflineComponentWithoutFaultHasNoCause) {
  Model model;
  model.states = {State("robot", "offline",
                        {{"reason", CanonicalValue(Object{{"code", Text("owner_unavailable")}})}})};
  EXPECT_EQ(Row(Ready(model)), CanonicalValue(Object{{"component_id", Text("robot")},
                                                     {"code", Text("component_unhealthy")}}));
}

TEST(RunReadiness, OfflineExchangePublisherConflictHasATypedCause) {
  const CanonicalValue conflict(Object{{"code", Text("data_exchange_server_conflict")}});
  Model model;
  model.states = {State("exchange", "offline", {{"reason", conflict}})};
  const auto blocked = Ready(model);
  EXPECT_FALSE(Flag(blocked, "can_execute"));
  ASSERT_EQ(Codes(blocked), std::vector<std::string>{"component_unhealthy"});
  EXPECT_EQ(Row(blocked), CanonicalValue(Object{
      {"component_id", Text("exchange")},
      {"code", Text("component_unhealthy")},
      {"cause", CanonicalValue(Object{
           {"code", Text("data_exchange_server_conflict")},
           {"reason", Text("multiple_status_publishers")},
           {"producer", Text("component_manager")}})}}));

  model.states = {State("exchange", "offline", {{"reason", conflict}, {"fault", Fault()}})};
  const auto faulted = Ready(model);
  const auto *fault_cause = Row(faulted).find_object_member("cause");
  ASSERT_NE(fault_cause, nullptr);
  EXPECT_EQ(fault_cause->find_object_member("code")->as_string(), "component_fault");

  model.states = {State("exchange", "offline", {{"reason", conflict}, {"stop", Stop()}})};
  const auto stopped = Ready(model);
  const auto *stop_cause = Row(stopped).find_object_member("cause");
  ASSERT_NE(stop_cause, nullptr);
  EXPECT_EQ(stop_cause->find_object_member("code")->as_string(), "stopped_by_estop");

  model.states = {State("exchange")};
  EXPECT_TRUE(Flag(Ready(model), "can_execute"));
}

// The cause has exactly the members of l2.fbs ErrorCause (code, reason,
// producer, external_text, reference; no details), whatever facts the fault
// itself carries: a consumer that reads it strictly accepts it.
TEST(RunReadiness, CauseHasOnlyErrorCauseMembers) {
  Object exited = Fault().as_object();
  std::erase_if(exited, [](const auto &member) { return member.first == "code"; });
  exited.emplace_back("code", Text("fault_process_exited"));
  exited.emplace_back("reason", Text("component_fault"));
  exited.emplace_back("details", CanonicalValue(Object{{"core_dumped", CanonicalValue(true)},
                                                       {"pid", CanonicalValue(42.0)}}));
  Model faulted;
  faulted.states = {State("robot", "fault", {{"fault", CanonicalValue(std::move(exited))}})};
  Model stopped;
  stopped.states = {State("robot", "prepared", {{"stop", Stop()}})};
  const std::set<std::string> allowed{"code", "reason", "producer", "external_text", "reference"};
  for (const auto *model : {&faulted, &stopped}) {
    const CanonicalValue readiness = Ready(*model);
    const auto &cause = *Row(readiness).find_object_member("cause");
    for (const auto &[name, value] : cause.as_object())
      EXPECT_TRUE(allowed.contains(name)) << name;
  }
  EXPECT_EQ(Row(Ready(faulted)).find_object_member("cause")->find_object_member("code")->as_string(),
            "component_fault");
  EXPECT_EQ(Row(Ready(stopped)).find_object_member("cause")->find_object_member("code")->as_string(),
            "stopped_by_estop");
}

TEST(RunReadiness, RuleHoldBlocksOnlyWhenItsScopeMeetsTheProgram) {
  Model model;
  model.holds = {CanonicalValue(Object{
      {"code", Text("rule_holds")},
      {"details", CanonicalValue(Object{{"component_ids", CanonicalValue(CanonicalValue::Array{Text("other")})},
                                        {"rule_id", Text("door")},
                                        {"scope", Text("execution_groups")}})},
      {"producer", Text("kernel")},
      {"reason", CanonicalValue(nullptr)}})};
  model.motion = {Text("robot")};
  const auto readiness = Ready(model);
  EXPECT_TRUE(Flag(readiness, "can_execute"));
  ASSERT_EQ(Codes(readiness), std::vector<std::string>{"rule_holds"});
  EXPECT_EQ(Row(readiness),
            CanonicalValue(Object{{"rule_id", Text("door")},
                                  {"scope", Text("execution_groups")},
                                  {"component_ids", CanonicalValue(Array{Text("other")})},
                                  {"code", Text("rule_holds")}}));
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
  EXPECT_EQ(Row(readiness), CanonicalValue(Object{{"signal_id", Text("door")},
                                                  {"code", Text("input_not_fresh")}}));
}

TEST(RunReadiness, RunsAndResume) {
  EXPECT_EQ(Codes(Ready(Model{}, "starting")),
            std::vector<std::string>{"run_in_progress"});
  EXPECT_EQ(Codes(Ready(Model{}, "running")),
            (std::vector<std::string>{"run_in_progress", "program_motion_running"}));
  EXPECT_TRUE(Flag(Ready(Model{}, "running", true), "can_resume"));
  EXPECT_FALSE(Flag(Ready(Model{}, "running", true, true), "can_resume"));
}

// Execute was offered from the idle cycle alone, up to a heartbeat before the
// Kernel accepted a run after a Reset.
TEST(RunReadiness, ExecuteWaitsForTheCellAdmission) {
  const auto pending = [](const Model &model, const std::string &state = "idle_after_reset",
                          const bool resume = false) {
    return Ready(model, state, resume, false, CanonicalValue(nullptr), false);
  };
  const auto readiness = pending(Model{});
  EXPECT_FALSE(Flag(readiness, "can_execute"));
  EXPECT_EQ(Codes(readiness), std::vector<std::string>{"cell_admission_pending"});
  EXPECT_TRUE(Flag(readiness, "motion_clear"));
  // Another reason explains itself; a run's own claim closes the admission.
  Model blocked;
  blocked.states = {State("arm", "prepared")};
  EXPECT_EQ(Codes(pending(blocked)), std::vector<std::string>{"component_not_enabled"});
  EXPECT_EQ(Codes(pending(Model{}, "starting")), std::vector<std::string>{"run_in_progress"});
  EXPECT_TRUE(Flag(pending(Model{}, "running", true), "can_resume"));
}

TEST(RunReadiness, UnknownCycleBlocksWithItsReason) {
  const auto readiness =
      RunReadiness(Model{}.Value(), RunCycleUnknown{"program_control_source_unavailable"},
                   CanonicalValue(nullptr), false, true);
  EXPECT_EQ(Codes(readiness),
            std::vector<std::string>{"program_control_source_unavailable"});
  EXPECT_EQ(Row(readiness),
            CanonicalValue(Object{{"code", Text("program_control_source_unavailable")}}));
  // A reason this build does not know is refused.
  EXPECT_THROW(static_cast<void>(RunReadiness(Model{}.Value(), RunCycleUnknown{"other"},
                                              CanonicalValue(nullptr), false, true)),
               OperatorAlarmError);
}

TEST(RunReadiness, NonExecutableProgramBlocks) {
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
  EXPECT_EQ(Row(readiness), CanonicalValue(Object{{"code", Text("program_not_executable")}}));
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

// Audit R5: the Manager reads the fact from the component model reply.
TEST(RunReadiness, ManualOperationFromTheComponentModel) {
  const auto model = [](const CanonicalValue &resident) {
    return CanonicalValue(Object{{"manual_operation_resident", resident}});
  };
  EXPECT_TRUE(ComponentModelManualOperationResident(model(CanonicalValue(true))));
  EXPECT_FALSE(ComponentModelManualOperationResident(model(CanonicalValue(false))));
  EXPECT_FALSE(ComponentModelManualOperationResident(CanonicalValue(Object{})));
}

TEST(RunReadiness, AuthoringAllowedFromTheComponentModel) {
  const auto model = [](const CanonicalValue &allowed) {
    return CanonicalValue(Object{{"authoring_allowed", allowed}});
  };
  EXPECT_TRUE(ComponentModelAuthoringAllowed(model(CanonicalValue(true))));
  EXPECT_FALSE(ComponentModelAuthoringAllowed(model(CanonicalValue(false))));
  EXPECT_FALSE(ComponentModelAuthoringAllowed(CanonicalValue(Object{})));
}

TEST(RunReadiness, MalformedModelIsRefused) {
  EXPECT_THROW(static_cast<void>(RunReadiness(CanonicalValue(Object{}),
                                              RunCycleFacts{"idle_after_reset", false},
                                              CanonicalValue(nullptr), false, true)),
               OperatorAlarmError);
}

}  // namespace
}  // namespace manyforge::headless
