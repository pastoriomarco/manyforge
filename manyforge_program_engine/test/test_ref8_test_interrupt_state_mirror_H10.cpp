// S2.8 Round H, batch H10: ports of manyforge_program_runner/tests/test_interrupt_state_mirror.py
// (rows 103-114). The runner's mirror followed the events command and its
// stream, parsed the Kernel's waiting catalogs and unknown wire rows, and
// held a pending-source budget; the engine receives rule states as pushed F6
// facts (D17), has no waiting annotation, and runs one event loop, so those
// cases have no engine counterpart (see S2.8-PASS4-H10). The rule-state
// store behaviour the references assert ports here on the node rig.

#include "node_action_test_support.hpp"

namespace manyforge::program_engine::test {
namespace {

// KEEP-AS-REFERENCE test_interrupt_state_mirror.py::test_ready_catalog_waiting_rule_is_unavailable_never_clear (part):
// a rule state that is absent reads as unavailable, never as `clear`, and
// the key installs again once a state arrives. (The waiting annotation
// itself has no engine counterpart; see the report.)
TEST(InterruptStateMirrorReference, UnavailableRuleStateNeverReadsClearAndReturnsWhenItsStateArrives) {
  const std::string key = InterruptStateKey("zone");
  auto store = OpenStore(Program({Key(key, "string", KeyAccess::kRead)}));
  bool declared = false;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInterruptState("zone", std::nullopt, declared)));
  EXPECT_TRUE(declared);
  const auto absent = store->Read(key);
  ASSERT_TRUE(std::holds_alternative<ReadFailure>(absent));
  EXPECT_EQ(std::get<ReadFailure>(absent).problem, ReadProblem::kNoValue);
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInterruptState("zone", std::string("clear"), declared)));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(key)), Text("clear"));
}

// KEEP-AS-REFERENCE test_interrupt_state_mirror.py::test_notify_and_stop_keys_follow_the_baseline_through_unknown:
// an unknown state makes its key unavailable (not stale) while the other
// rule's key follows its own state; a later known state installs again; an
// operator write to either key is refused. (The unknown row's typed reason
// is a wire detail; the engine keeps only "unknown = unavailable".)
TEST(InterruptStateMirrorReference, UnknownRuleStateIsUnavailableWhileTheOtherRuleFollows) {
  const std::string door = InterruptStateKey("door");
  const std::string zone = InterruptStateKey("zone");
  auto store = OpenStore(Program({Key(door, "string", KeyAccess::kRead), Key(zone, "string", KeyAccess::kRead)}));
  bool declared = false;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInterruptState("door", std::string("tripped"), declared)));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInterruptState("zone", std::string("inactive"), declared)));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(door)), Text("tripped"));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(zone)), Text("inactive"));
  // The door's state is unknown; the zone's state moves to clear.
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInterruptState("door", std::nullopt, declared)));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInterruptState("zone", std::string("clear"), declared)));
  const auto unavailable = store->Read(door);
  ASSERT_TRUE(std::holds_alternative<ReadFailure>(unavailable));
  EXPECT_EQ(std::get<ReadFailure>(unavailable).problem, ReadProblem::kNoValue);
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(zone)), Text("clear"));
  EXPECT_TRUE(std::holds_alternative<TypedError>(store->WriteInput(zone, Text("tripped"), OperatorOrigin())));
  // The door's known state installs again; an operator write is still refused.
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInterruptState("door", std::string("tripped"), declared)));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(door)), Text("tripped"));
  EXPECT_TRUE(std::holds_alternative<TypedError>(store->WriteInput(door, Text("clear"), OperatorOrigin())));
}

// KEEP-AS-REFERENCE test_interrupt_state_mirror.py::test_waiting_catalog_keeps_no_states_and_declares_unavailable_keys (part):
// when the rule states are gone, every declared rule key is unavailable and
// keeps no earlier value, yet each rule stays declared for the same store.
// (The catalog's retained rule ids are the cycle owner's rule catalog, not
// asserted here.)
TEST(InterruptStateMirrorReference, DroppedStatesLeaveEveryDeclaredRuleUnavailableAndDeclared) {
  const std::string door = InterruptStateKey("door");
  const std::string zone = InterruptStateKey("zone");
  auto store = OpenStore(Program({Key(door, "string", KeyAccess::kRead), Key(zone, "string", KeyAccess::kRead)}));
  bool declared = false;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInterruptState("door", std::string("inactive"), declared)));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInterruptState("zone", std::string("clear"), declared)));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInterruptState("door", std::nullopt, declared)));
  EXPECT_TRUE(declared);
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInterruptState("zone", std::nullopt, declared)));
  EXPECT_TRUE(declared);
  for (const std::string *key : {&door, &zone}) {
    const auto read = store->Read(*key);
    ASSERT_TRUE(std::holds_alternative<ReadFailure>(read));
    EXPECT_EQ(std::get<ReadFailure>(read).problem, ReadProblem::kNoValue);
  }
  // A state for a rule the Program does not declare is not written.
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInterruptState("gate", std::string("clear"), declared)));
  EXPECT_FALSE(declared);
}

}  // namespace
}  // namespace manyforge::program_engine::test
