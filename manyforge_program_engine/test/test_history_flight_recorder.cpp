// OD-455: History records what debugging needs. The run owner counts the
// attempts of its instant leaves instead of writing their rows, writes the
// counts at the run's end, and saves the flight recorder at a run failure, a
// failure pause, and once per Stop event of a Stop or Halt that touches the
// run (F3 `last_stop_event_id`). The owner rig with its History sink.

#include "owner_rig_support.hpp"
#include "typed_values_support.hpp"

#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] const CanonicalValue &Field(const CanonicalValue &value, const char *name) {
  static const CanonicalValue kNull;
  const CanonicalValue *found = value.is_object() ? value.find_object_member(name) : nullptr;
  return found != nullptr ? *found : kNull;
}

/// A motion's result (SubmitResult, l1_values.fbs:377-394) with the members
/// the test leaves out at their neutral values (`ended_by` null).
[[nodiscard]] CanonicalValue::Object Motion(CanonicalValue::Object value) {
  return Completed("SubmitResult", std::move(value));
}

[[nodiscard]] OwnerRig HistoryRig(OwnerRigOptions options = {}) {
  options.history = true;
  return OwnerRig(RecoveryPolicy::kFail, false, {}, false, options);
}

/// The standalone records of one format, in order.
[[nodiscard]] std::vector<CanonicalValue> Records(const OwnerRig &rig, const std::string &schema) {
  std::vector<CanonicalValue> found;
  for (const auto &record : rig.records.records)
    if (Field(record, "schema_version") == Text(schema))
      found.push_back(record);
  return found;
}

[[nodiscard]] std::vector<CanonicalValue> Saves(const OwnerRig &rig) {
  return Records(rig, "manyforge.program_flight_recorder.v1");
}

// Test 4 and 5 on the owner: a counted leaf's success is counted, not a row
// (the other leaf keeps its row), and the run's end writes the counts.
TEST(HistoryFlightRecorder, ACountedLeafIsCountedAndTheRunEndWritesItsCounts) {
  OwnerRigOptions options;
  options.counted_nodes = {"arm_move"};
  OwnerRig rig = HistoryRig(options);
  rig.Result(rig.Submit("arm_move"), Motion({{"outcome", Text("succeeded")}}));
  rig.Result(rig.Submit("tool_move"), Motion({{"outcome", Text("succeeded")}}));
  ASSERT_EQ(rig.owner->state(), RunState::kSucceeded);
  ASSERT_EQ(rig.records.attempts.size(), 1U);
  EXPECT_EQ(Field(rig.records.attempts[0], "node_instance_id"), Text("tool_move"));
  const auto counts = Records(rig, "manyforge.program_node_counts.v1");
  ASSERT_EQ(counts.size(), 1U);
  EXPECT_EQ(Field(counts[0], "reason"), Text("run_end"));
  const CanonicalValue &node = Field(counts[0], "nodes").as_array().at(0);
  EXPECT_EQ(Field(node, "node_instance_id"), Text("arm_move"));
  EXPECT_EQ(Field(node, "succeeded"), CanonicalValue(1.0));
  EXPECT_TRUE(Saves(rig).empty());
  EXPECT_EQ(rig.history->refused(), 0U);
}

// Test 7: each trigger saves once.
TEST(HistoryFlightRecorder, AFailedRunSavesItsFlightRecorder) {
  OwnerRig rig = HistoryRig();
  rig.Result(rig.Submit("arm_move"), Motion({{"outcome", Text("succeeded")}}));
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
  ASSERT_EQ(rig.owner->state(), RunState::kFailed);
  const auto saves = Saves(rig);
  ASSERT_EQ(saves.size(), 1U);
  const CanonicalValue &trigger = Field(saves[0], "trigger");
  EXPECT_EQ(Field(trigger, "kind"), Text("run_failed"));
  // The cause the run's end names: its error's code and node.
  const Object status = rig.owner->StatusObject();
  const Object &details = Member(Member(status, "run_end").as_object(), "details").as_object();
  EXPECT_EQ(Field(trigger, "code"), Member(Member(details, "error").as_object(), "code"));
  EXPECT_EQ(Field(trigger, "node_instance_id"), Text("tool_move"));
  EXPECT_EQ(Member(details, "node_instance_id"), Text("tool_move"));
  const auto &attempts = Field(saves[0], "attempts").as_array();
  ASSERT_EQ(attempts.size(), 2U);
  EXPECT_EQ(Field(attempts[1], "node_instance_id"), Text("tool_move"));
  EXPECT_EQ(Field(attempts[1], "outcome"), Text("failed"));
  for (const auto &attempt : attempts)
    EXPECT_EQ(attempt.find_object_member("resolved_inputs"), nullptr);
  for (const auto &attempt : rig.records.attempts)
    EXPECT_NE(attempt.find_object_member("resolved_inputs"), nullptr);
}

TEST(HistoryFlightRecorder, AFailurePauseSavesItsFlightRecorder) {
  OwnerRigOptions options;
  options.arm_policy = RecoveryPolicy::kPauseForOperator;
  OwnerRig rig = HistoryRig(options);
  rig.Result(rig.Submit("arm_move"), Motion({{"outcome", Text("failed")},
              {"terminal_error", Obj({{"code", Text("planning_no_feasible_plan")},
                                      {"details", Obj({})},
                                      {"external_text", Obj({{"text", Text("no path")}, {"cut", Flag(false)}})}})}}));
  ASSERT_EQ(rig.owner->state(), RunState::kInterventionRequired);
  const auto saves = Saves(rig);
  ASSERT_EQ(saves.size(), 1U);
  const CanonicalValue &trigger = Field(saves[0], "trigger");
  EXPECT_EQ(Field(trigger, "kind"), Text("failure_pause"));
  EXPECT_EQ(Field(trigger, "node_instance_id"), Text("arm_move"));
  EXPECT_EQ(Field(trigger, "node_attempt_id"), Field(rig.records.attempts.at(0), "node_attempt_id"));
  EXPECT_EQ(Field(trigger, "code"), Text("planning_no_feasible_plan"));
}

TEST(HistoryFlightRecorder, AStopOrHaltSavesOncePerStopEvent) {
  OwnerRig rig = HistoryRig();
  // F3 without a Stop event (the run's own starting scope) saves nothing.
  rig.Scope({}, {}, 1U, "none");
  EXPECT_TRUE(Saves(rig).empty());
  // A new Stop event holding a node of the run.
  rig.Scope({"arm_move"}, {"arm_move"}, 2U, "none", {}, {}, {}, 5);
  ASSERT_EQ(Saves(rig).size(), 1U);
  EXPECT_EQ(Field(Field(Saves(rig)[0], "trigger"), "kind"), Text("stop"));
  EXPECT_EQ(Field(Field(Saves(rig)[0], "trigger"), "stop_event_id"), CanonicalValue(5.0));
  // The same Stop event again (its stop settled) saves nothing.
  rig.Scope({"arm_move"}, {}, 3U, "none", {}, {}, {}, 5);
  EXPECT_EQ(Saves(rig).size(), 1U);
  // A Halt is a new Stop event.
  rig.Scope({"arm_move", "tool_move"}, {}, 4U, "halt", {}, {}, {}, 6);
  ASSERT_EQ(Saves(rig).size(), 2U);
  EXPECT_EQ(Field(Field(Saves(rig)[1], "trigger"), "kind"), Text("halt"));
  EXPECT_EQ(Field(Field(Saves(rig)[1], "trigger"), "stop_event_id"), CanonicalValue(6.0));
  rig.Scope({"arm_move", "tool_move"}, {}, 4U, "halt", {}, {}, {}, 6);
  EXPECT_EQ(Saves(rig).size(), 2U);
  EXPECT_EQ(rig.history->refused(), 0U);
}

}  // namespace
}  // namespace manyforge::program_engine::test
