// S2.8 pass 4: reference tests of manyforge_behavior/tests/test_gripper_wait.py
// that test_ref_test_gripper_wait.cpp does not carry (the scope check of the
// command and source identity, one case per scope member). The engine's
// `gripper.wait_for_status` (node_actions.cpp GripperWaitAction) fixes the
// command scope from the first status and fails the wait `gripper_wait_stale`
// on a status whose scope differs, before its state is read.

#include "node_action_test_support.hpp"

#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

/// F18's value: the state and the command scope (contract F18), as the
/// existing gripper reference tests build it.
[[nodiscard]] CanonicalValue::Object StatusValue(const std::string &state) {
  return {{"active_control_configuration_generation", Int(1)},
          {"active_control_configuration_id", Text("config")},
          {"command_id", Int(1)},
          {"generation", Int(1)},
          {"grasp_confirmed", CanonicalValue(nullptr)},
          {"revision", Int(1)},
          {"source_epoch", Text("1")},
          {"source_id", Text("jaw_source")},
          {"source_revision", Text("1")},
          {"state", Text(state)}};
}

[[nodiscard]] HeldEvent Status(CanonicalValue::Object value) {
  return FactFrameOf(LinkId::kExecutionHost, "gripper_status",
                     {{"component_id", Text("gripper")}, {"command_target_id", Text("jaw")}}, std::move(value));
}

/// The status with one scope member replaced by another value of its type
/// (the reference replaces it by "replaced"; a number takes 2 here).
[[nodiscard]] CanonicalValue::Object WithReplacedMember(CanonicalValue::Object value, const std::string &member) {
  for (auto &[name, current] : value) {
    if (name != member)
      continue;
    current = current.is_number() ? Int(2) : Text("replaced");
  }
  return value;
}

[[nodiscard]] CanonicalValue::Object Waiting() {
  return {{"target", Target("gripper", "jaw")},
          {"expected_state", Text("reached")},
          {"timeout_s", Num(5.0)},
          {"timeout_while_held", Text("pause")}};
}

// KEEP-AS-REFERENCE test_gripper_wait.py::test_wait_never_follows_a_replacement_command_or_source
// (one case per field of the command and source identity): the wait fixes
// its scope at its first status; a later status that differs in any one of
// the seven members fails the wait `gripper_wait_stale`, even though its
// state is the expected one (`reached` is the wire state `completed`,
// GripperCommandState).
TEST(GripperWaitReference, AReplacedCommandOrSourceFailsTheWaitInEachScopeMember) {
  const std::vector<std::string> scope_members{
      "command_id",
      "generation",
      "source_id",
      "source_revision",
      "source_epoch",
      "active_control_configuration_id",
      "active_control_configuration_generation",
  };
  for (const std::string &member : scope_members) {
    Rig rig;
    auto action = rig.Make("gripper.wait_for_status", Waiting());
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running()) << member;
    ASSERT_TRUE(JudgeAct(*action, context, Status(StatusValue("executing"))).running()) << member;
    const LeafStep stale = JudgeAct(*action, context, Status(WithReplacedMember(StatusValue("completed"), member)));
    ASSERT_TRUE(stale.failed()) << member;
    EXPECT_EQ(stale.failure()->code(), "gripper_wait_stale") << member;
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test
