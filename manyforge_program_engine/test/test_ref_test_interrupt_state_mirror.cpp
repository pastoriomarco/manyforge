// S2.8: reference tests of manyforge_program_runner/tests/test_interrupt_state_mirror.py
// (PHASE0-TEST-INVENTORY.md, area "Interrupts and host rules as seen by the
// run"). The runner's mirror parsed the Kernel's events reply (baselines,
// rule catalogs, stream messages); the engine receives rule states as pushed
// F6 facts and watches `interrupt_state.<rule>` at the rules element (D8,
// D17). Ported here: what the engine's store and Wait for value own. Each
// keeps its reference's expected result; the mechanism words drop. No sleep.

#include "node_action_test_support.hpp"

#include "manyforge_program_engine/value_publication.hpp"

namespace manyforge::program_engine::test {
namespace {

// KEEP-AS-REFERENCE test_interrupt_state_mirror.py::test_reserved_interrupt_state_keys_are_system_written_and_survive_reset:
// only the rule-state writer sets the key (an undeclared rule is not
// written, an operator write and an unknown state are refused), a Reset
// never clears it, and a null state makes it unavailable, not clear.
TEST(InterruptStateMirrorReference, ReservedInterruptStateKeysAreSystemWrittenAndSurviveReset) {
  const std::string key = InterruptStateKey("door");
  auto store = OpenStore(Program({Key(key, "string", KeyAccess::kRead)}));
  bool declared = true;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInterruptState("zone", std::string("clear"), declared)));
  EXPECT_FALSE(declared);  // Not an Applied rule.
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInterruptState("door", std::string("tripped"), declared)));
  EXPECT_TRUE(declared);
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(key)), Text("tripped"));
  ASSERT_NE(store->Record(key), nullptr);
  EXPECT_EQ(store->Record(key)->origin.value_source, "interrupt_state_mirror");
  EXPECT_TRUE(std::holds_alternative<TypedError>(store->WriteInput(key, Text("clear"), OperatorOrigin())));
  EXPECT_TRUE(std::holds_alternative<TypedError>(
      store->WriteInterruptState("door", std::string("open"), declared)));
  // Always current: a Reset never clears it.
  EXPECT_TRUE(std::holds_alternative<TypedError>(store->ResetToInitial(key, OperatorOrigin())));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(key)), Text("tripped"));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInterruptState("door", std::nullopt, declared)));
  const auto unavailable = store->Read(key);
  ASSERT_TRUE(std::holds_alternative<ReadFailure>(unavailable));
  EXPECT_EQ(std::get<ReadFailure>(unavailable).problem, ReadProblem::kNoValue);
}

// CHANGED-BY OD-510 (9) test_interrupt_state_mirror.py::test_mirror_changes_reach_the_published_key_stream:
// the rule state's own row is never published (the host reads its own rule
// state); a published key computed from it shows the state absent in the
// baseline (its formula has no value), a change is published once (an
// unchanged state sends nothing), and a null state is published as absent.
TEST(InterruptStateMirrorReference, MirrorChangesReachAPublishedKeyComputedFromThem) {
  const std::string key = InterruptStateKey("door");
  RecordingFaults faults;
  RecordingEvents events;
  RecordingFrames frames;
  ValuePublisher publisher(RunScope(), 1U, &faults);
  auto store = OpenStore(Program({Key(key, "string", KeyAccess::kRead),
                                  Computed("door_inactive", "bool", "key.interrupt_state.door == \"inactive\"")}),
                         &events, &frames);
  ASSERT_FALSE(store->Subscribe({"door_inactive"}, publisher).has_value());
  ASSERT_EQ(frames.frames.size(), 1U);
  EXPECT_TRUE(frames.frames[0].baseline);
  EXPECT_EQ(Rows(frames.frames[0]).count(key), 0U);
  EXPECT_TRUE(Rows(frames.frames[0]).at("door_inactive").is_null());
  std::vector<PublicationFrame> next;
  ASSERT_EQ(publisher.OnResult(frames.frames[0], Accepted(), next), FrameOutcome::kAccepted);
  bool declared = false;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInterruptState("door", std::string("inactive"), declared)));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInterruptState("door", std::string("inactive"), declared)));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInterruptState("door", std::nullopt, declared)));
  ASSERT_EQ(frames.frames.size(), 3U);
  EXPECT_EQ(Rows(frames.frames[1]), (std::map<std::string, CanonicalValue>{{"door_inactive", CanonicalValue(true)}}));
  EXPECT_TRUE(Rows(frames.frames[2]).at("door_inactive").is_null());
  EXPECT_EQ(Rows(frames.frames[2]).size(), 1U);
  EXPECT_TRUE(faults.faults.empty());
}

// CHANGED-BY D8 (2.7 brief trips) test_interrupt_state_mirror.py::test_a_trip_inside_one_state_interval_leaves_the_key_unchanged:
// a trip and its clear between two rule states never reach the key, but a
// run waiting on the rule state is woken by the short trip: the wait is
// evaluated at the rules element, which keeps the met condition and pushes
// it; the key still shows `clear`.
TEST(InterruptStateMirrorReference, ATripInsideOneStateIntervalWakesTheWaitAndLeavesTheKeyUnchanged) {
  const std::string key = InterruptStateKey("door");
  Rig rig({Key(key, "string", KeyAccess::kRead, Text("clear"))});
  auto action = rig.Make("logic.wait_for_value",
                         {{"key", Text(key)}, {"operator", Text("==")}, {"value", Text("tripped")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "watch_value");
  EXPECT_EQ(Member(context.Last().element, "kind"), Text("rules"));
  EXPECT_EQ(Member(context.Last().members, "key"), Text(key));
  // The trip was met and kept at the element; its match is pushed (the
  // rule arm of WatchMatch, fixtures/real_producers/l1/watch_matched_rule_pending.json).
  EXPECT_TRUE(JudgeAct(*action, context, FactOf(context.LastRef(), "watch_matched",
                                         {{"matched", Obj({{"at_ns", Int(109)},
                                                           {"rule_id", Text("door")},
                                                           {"sequence", Int(12)},
                                                           {"state", Text("tripped")}})}})).succeeded());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read(key)), Text("clear"));
  EXPECT_EQ(context.sent.size(), 1U);
}

}  // namespace
}  // namespace manyforge::program_engine::test
