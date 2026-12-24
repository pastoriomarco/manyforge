// S2.8 Round H, batch H09: ports of manyforge_program_runner/tests/test_interrupt_state_mirror.py
// (rows 91-102). The runner's Kernel stream, its resync, its disconnect and its
// lost-row mirror are replaced by the pushed F6 rule-state facts and the typed F7
// grasp_lost facts (D17); most rows have no engine counterpart (see the report
// S2.8-PASS4-H09). Two rows are ported here: the rule states apply in order and
// reach the store before the next read (row 91), and a malformed rule state
// leaves the key unknown (row 100).

#include "owner_rig_support.hpp"

#include "manyforge_program_engine/value_publication.hpp"

#include <map>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

// CHANGED-BY OD-510 (9) test_interrupt_state_mirror.py::test_shared_stream_callback_sees_each_message_after_interrupt_state:
// each rule state is applied to the store before the next state is read: a
// read after each state shows that state, a repeated state publishes nothing,
// and an operator write to the reserved key is refused, count untouched.
// (The runner's shared callback is the engine's in-order fact dispatch.)
// The rule state itself is no longer published (the host reads its own);
// a published key computed from it carries the changes.
TEST(Ref8H09InterruptStateMirror, EachRuleStateIsAppliedBeforeTheNextReadAndOnlyChangesPublish) {
  const std::string key = InterruptStateKey("door");
  RecordingFaults faults;
  RecordingFrames frames;
  ValuePublisher publisher(RunScope(), 1U, &faults);
  auto store = OpenStore(Program({Key(key, "string", KeyAccess::kRead),
                                  Computed("door_tripped", "bool", "key.interrupt_state.door == \"tripped\""),
                                  Key("count", "int64", KeyAccess::kReadWrite, Int(0))}),
                         nullptr, &frames);
  bool declared = false;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInterruptState("door", std::string("clear"), declared)));
  EXPECT_TRUE(declared);
  ASSERT_FALSE(store->Subscribe({"door_tripped"}, publisher).has_value());
  ASSERT_EQ(frames.frames.size(), 1U);
  EXPECT_TRUE(frames.frames[0].baseline);
  std::vector<PublicationFrame> next;
  ASSERT_EQ(publisher.OnResult(frames.frames[0], Accepted(), next), FrameOutcome::kAccepted);
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(key)), Text("clear"));

  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInterruptState("door", std::string("tripped"), declared)));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(key)), Text("tripped"));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInterruptState("door", std::string("tripped"), declared)));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(key)), Text("tripped"));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInterruptState("door", std::string("clear"), declared)));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(key)), Text("clear"));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInterruptState("door", std::string("clear"), declared)));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(key)), Text("clear"));

  // Only the two changes reach the published key stream, never the rule
  // state's own row.
  ASSERT_EQ(frames.frames.size(), 3U);
  EXPECT_EQ(Rows(frames.frames[0]), (std::map<std::string, CanonicalValue>{{"door_tripped", CanonicalValue(false)}}));
  EXPECT_EQ(Rows(frames.frames[1]), (std::map<std::string, CanonicalValue>{{"door_tripped", CanonicalValue(true)}}));
  EXPECT_EQ(Rows(frames.frames[2]), (std::map<std::string, CanonicalValue>{{"door_tripped", CanonicalValue(false)}}));
  EXPECT_TRUE(faults.faults.empty());

  EXPECT_EQ(std::get<CanonicalValue>(store->Read("count")), Int(0));
  EXPECT_TRUE(std::holds_alternative<TypedError>(store->WriteInput(key, Text("clear"), OperatorOrigin())));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("count")), Int(0));
}

// KEEP-AS-REFERENCE test_interrupt_state_mirror.py::test_malformed_stream_state_recaptures_and_raises:
// a rule state outside the state vocabulary is not applied: the run's key
// becomes unknown (never the previous `inactive`), and the earlier
// valid state is replaced. The runner's wire error and its raise belong to
// the Kernel stream parser, which the engine does not have: the F6 fact is
// already typed, and RunOwner::OnRuleState maps an unknown text to an
// absent state (run_owner.cpp:258-269).
TEST(Ref8H09InterruptStateMirror, AMalformedRuleStateMakesTheKeyUnknown) {
  const std::string key = InterruptStateKey("door");
  auto store = OpenStore(Program({Key(key, "string", KeyAccess::kRead)}), nullptr, nullptr, nullptr, {}, RunId{1});

  Engine engine;
  LoopOwnerRequests requests(engine.loop);
  Progress progress;
  StateSink sink;
  RunnerKeyMinter keys;
  engine.leaves.scripts["a"] = Waits(LeafScript::Kind::kWaitCommand);

  OwnedLeaf leaf;
  leaf.node_id = "test.wait";

  RunOwnerSetup setup;
  setup.program_run_id = 1U;
  setup.node_ids = {"a"};
  setup.leaves = {{"a", leaf}};
  setup.store = store.get();
  setup.clock = &engine.clock;
  auto owner = std::make_unique<RunOwner>(std::move(setup), requests, keys, progress, sink);
  RunSetup run_setup;
  run_setup.program_run_id = 1U;
  run_setup.root = Leaf("a");
  run_setup.leaves = &engine.leaves;
  run_setup.observer = owner.get();
  run_setup.holds = owner.get();
  // F6 is engine-wide: the rule's subject is declared at Apply, before the
  // run opens (CycleOwner::DeclareSubjects), so the run's watch sees it.
  engine.Declare({SubjectDeclaration{link::L1Fact::rule_state, link::SystemValueSubject::NONE, "door", {}, {}}});
  auto opened = engine.loop.OpenRun(std::move(run_setup));
  ASSERT_TRUE(std::holds_alternative<EngineRun *>(opened));
  owner->Attach(*std::get<EngineRun *>(opened));
  engine.Settle();

  PostFact(engine, "rule_state", {{"rule_id", Text("door")}},
                  {{"installed", Flag(true)}, {"state", Text("inactive")}});
  engine.Settle();
  const auto inactive = store->Read(key);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(inactive));
  EXPECT_EQ(std::get<CanonicalValue>(inactive), Text("inactive"));

  // The F6 state is a closed enum (l1_values.fbs RuleState): a text outside
  // it cannot cross the link (the codec refuses it), so the state the
  // mirror does not know is the enum's `unknown`.
  PostFact(engine, "rule_state", {{"rule_id", Text("door")}},
                  {{"installed", Flag(true)}, {"state", Text("unknown")}});
  engine.Settle();
  const auto unknown = store->Read(key);
  ASSERT_TRUE(std::holds_alternative<ReadFailure>(unknown));
  EXPECT_EQ(std::get<ReadFailure>(unknown).problem, ReadProblem::kNoValue);

  owner->EndRun(std::nullopt);
  engine.Settle();
  engine.loop.CloseRun(1U);
  engine.loop.ForgetOwnerSink(*owner);
  owner.reset();
}

}  // namespace
}  // namespace manyforge::program_engine::test
