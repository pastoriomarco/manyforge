// S2.8 Round H, batch H11: ports of manyforge_program_runner/tests/test_interrupt_state_mirror.py
// (rows 115-120). The runner's mirror polled the events command, parsed the
// wire baseline and the hold member, and fed a Python callback; the engine
// receives rule states and run-scope facts as pushed frames (D17), so the
// poll, the wire parsers and the core follower have no engine counterpart
// (see S2.8-PASS4-H11 for the classes). The rule-state and run-hold behaviour
// the references assert ports here.

#include "owner_rig_support.hpp"

#include <string>
#include <variant>

namespace manyforge::program_engine::test {
namespace {

// KEEP-AS-REFERENCE test_interrupt_state_mirror.py::test_notify_state_stream_recovers_from_unknown:
// a rule whose state arrives unknown reads unavailable (never its last
// value) while the other rule keeps its state, and the next known state
// installs it again. (The pushed F6 state carries `unknown` as no state:
// cycle_owner.cpp:1786-1792 maps it to nullopt, and value_store.cpp:769
// makes the key unavailable.)
TEST(Ref8H11InterruptStateMirror, AnUnknownStateReadsUnavailableWhileTheOtherRuleKeepsItsState) {
  const std::string door = InterruptStateKey("door");
  const std::string zone = InterruptStateKey("zone");
  auto store = OpenStore(Program({Key(door, "string", KeyAccess::kRead), Key(zone, "string", KeyAccess::kRead)}));
  bool declared = false;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInterruptState("door", std::string("tripped"), declared)));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInterruptState("zone", std::string("inactive"), declared)));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(door)), Text("tripped"));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(zone)), Text("inactive"));
  // The door's state arrives unknown; the zone's state is unchanged.
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInterruptState("door", std::nullopt, declared)));
  EXPECT_TRUE(declared);
  const auto unavailable = store->Read(door);
  ASSERT_TRUE(std::holds_alternative<ReadFailure>(unavailable));
  EXPECT_EQ(std::get<ReadFailure>(unavailable).problem, ReadProblem::kNoValue);
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(zone)), Text("inactive"));
  // The next state is authoritative: the door reads clear again.
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInterruptState("door", std::string("clear"), declared)));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(door)), Text("clear"));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(zone)), Text("inactive"));
}

// KEEP-AS-REFERENCE test_interrupt_state_mirror.py::test_hold_facts_are_parsed_with_the_markers_and_handed_out_once_per_change (part):
// the run's hold facts move its owner once per change: the same freeze again
// changes nothing (state and revision stay), a release at a higher hold
// revision resumes the run, and the release is sent once. (Omitted: the
// stop-progress marker and last_stop_event_id have no engine field; the
// engine reads the Stop observations it is pushed (run_owner.cpp, OnRunScope);
// the null claim end is the cycle's Reset, HoldFactsReachTheRunAndLeaveWithItsReset.
// The halt cause is RunStatus.AHaltedRunShowsItsHaltAndHoldsEverySelection.)
TEST(Ref8H11InterruptStateMirror, AHoldFactAgainChangesNothingAndTheReleaseResumesTheRunOnce) {
  OwnerRig rig;
  rig.Scope({}, {}, 9U, "halt");
  ASSERT_EQ(rig.owner->state(), RunState::kHalted);
  const std::uint64_t halted = rig.owner->revision();
  rig.Scope({}, {}, 9U, "halt");
  EXPECT_EQ(rig.owner->state(), RunState::kHalted);
  EXPECT_EQ(rig.owner->revision(), halted);
  rig.Command(1U, "resume_halt", {{"expected_hold_revision", IntegerValue(9)}});
  ASSERT_EQ(rig.Sent("release_halt").size(), 1U);
  rig.Scope({}, {}, 10U, "none");
  EXPECT_EQ(rig.owner->state(), RunState::kRunning);
  EXPECT_EQ(rig.Sent("release_halt").size(), 1U);
}

}  // namespace
}  // namespace manyforge::program_engine::test
