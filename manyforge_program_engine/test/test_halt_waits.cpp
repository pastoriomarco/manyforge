// OD-423 (E4 as amended for waits): a hold does not cancel a wait; a Halt
// pauses it with the tree. Changes during the Halt are not recorded (what
// the watch reports while halted is disregarded), the timeout stays frozen
// with the Program clock, and at the resume the wait is evaluated on the
// current value: a level wait completes if its condition holds then, an edge
// wait needs an edge after the resume. The run's real wait actions (S2.3) in
// a real run on a fake link; no sleep, fake clock.

#include "engine_test_support.hpp"
#include "node_action_test_support.hpp"
#include "typed_values_support.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] NodeSpec WaitLeaf(const std::string &id, const std::string &node_id) {
  NodeSpec node;
  node.node_instance_id = id;
  node.node_id = node_id;
  node.kind = NodeKind::kLeaf;
  return node;
}

[[nodiscard]] CanonicalValue Input() {
  return Obj({{"component_id", Text("plc")}, {"signal_name", Text("di1")}});
}

struct HaltRig {
  HaltRig(std::vector<KeyDeclaration> keys, const std::string &node_id,
          CanonicalValue::Object parameters)
      : rig(std::move(keys)) {
    rig.Register(node_id, std::move(parameters), "w");
    RunSetup setup;
    setup.program_run_id = 7U;
    setup.root = WaitLeaf("w", node_id);
    setup.leaves = rig.factory.get();
    setup.observer = &observer;
    auto opened = engine.loop.OpenRun(std::move(setup));
    EXPECT_TRUE(std::holds_alternative<::manyforge::program_engine::Run *>(opened));
    run = std::get<::manyforge::program_engine::Run *>(opened);
    Settle();
  }

  /// The store's RunEventSink is `Run::DeliverLocal` (S2.2): what the
  /// recording sink caught is handed to the run, in order, then the loop
  /// settles.
  void Settle() {
    for (int round = 0; round < 8; ++round) {
      std::vector<RunEvent> events;
      events.swap(rig.events.events);
      for (auto &event : events)
        run->DeliverLocal(std::move(event));
      engine.Settle();
      if (rig.events.events.empty())
        return;
    }
  }

  void Write(const std::string &key, CanonicalValue value) {
    ASSERT_TRUE(std::holds_alternative<InputWrite>(
        rig.store->WriteInput(key, std::move(value), OperatorOrigin())));
    Settle();
  }

  void Accept(const std::uint64_t request_id) {
    const CanonicalValue registration =
        Obj({{"catalog_generation", Text("1")},
             {"registration_id", Text(std::to_string(request_id))},
             {"scope", Obj({{"program_run_id", Int(7)},
                            {"node", Obj({{"node_instance_id", Text("w")}, {"node_attempt_id", Int(1)}})}})}});
    Deliver(engine.loop, AcceptedOf(RequestRef{LinkId::kExecutionHost, request_id}, "io_register_io_watch",
                                    {{"registration", registration}}));
    Settle();
  }

  void Matched(const std::uint64_t request_id) {
    engine.PostFact("watch_matched",
                    {{"request_id", IntegerValue(static_cast<std::int64_t>(request_id))}}, NoSampleMatch());
    Settle();
  }

  // The rig (and its store) outlives the loop, whose runs' node actions
  // release their store watches when they are destroyed.
  Rig rig;
  Engine engine;
  RecordingObserver observer;
  ::manyforge::program_engine::Run *run{nullptr};
};

// A change during a Halt that is undone before the resume is not recorded;
// the timeout stays frozen with the Program clock meanwhile.
TEST(HaltPausesWaits, AChangeDuringAHaltUndoneBeforeTheResumeIsNotRecorded) {
  HaltRig halt({Key("count", "int64", KeyAccess::kReadWrite, Int(0))}, "logic.wait_for_value",
               {{"key", Text("count")}, {"operator", Text("==")}, {"value", Int(3)},
                {"timeout_s", Num(1.0)}});
  ASSERT_FALSE(halt.run->tree_end().has_value());
  halt.run->SetHalted(true);
  halt.Write("count", Int(3));  // met while halted ...
  halt.Write("count", Int(0));  // ... and undone before the resume
  halt.engine.AdvanceAndSettle(5 * kSecond);  // the timeout is frozen
  halt.run->SetHalted(false);
  halt.Settle();
  EXPECT_FALSE(halt.run->tree_end().has_value());
  EXPECT_TRUE(halt.observer.finished.empty());
  // The wait still watches the current value after the resume.
  halt.Write("count", Int(3));
  ASSERT_EQ(halt.run->tree_end(), TreeEnd::kSucceeded);
}

// A level wait whose condition holds at the resume completes (engine key).
TEST(HaltPausesWaits, ALevelValueWaitWhoseConditionHoldsAtTheResumeCompletes) {
  HaltRig halt({Key("count", "int64", KeyAccess::kReadWrite, Int(0))}, "logic.wait_for_value",
               {{"key", Text("count")}, {"operator", Text(">=")}, {"value", Int(3)}});
  halt.run->SetHalted(true);
  halt.Write("count", Int(4));
  EXPECT_FALSE(halt.run->tree_end().has_value());  // not while halted
  halt.run->SetHalted(false);
  halt.Settle();
  EXPECT_EQ(halt.run->tree_end(), TreeEnd::kSucceeded);
}

// A level watch at the host: the match reported during the Halt is
// disregarded; at the resume the watch is released and registered again, and
// the host matches it at once on the input as it is now (ordering R7).
TEST(HaltPausesWaits, ALevelInputWaitIsEvaluatedAgainAtTheHostAtTheResume) {
  HaltRig halt({}, "io.wait_for_input", {{"signal", Input()}, {"expected_value", Flag(true)}});
  ASSERT_EQ(halt.engine.host.sent.size(), 1U);
  EXPECT_EQ(halt.engine.host.sent[0].command, "register_io_watch");
  halt.Accept(1U);
  halt.run->SetHalted(true);
  halt.Matched(1U);  // reported during the Halt: disregarded
  halt.run->SetHalted(false);
  halt.Settle();
  EXPECT_FALSE(halt.run->tree_end().has_value());
  ASSERT_EQ(halt.rig.after.requests.size(), 1U);
  EXPECT_EQ(halt.rig.after.requests[0].command, "release_io_watch");
  ASSERT_EQ(halt.engine.host.sent.size(), 2U);
  EXPECT_EQ(halt.engine.host.sent[1].command, "register_io_watch");
  EXPECT_EQ(Member(Member(halt.engine.host.sent[1].members, "request").as_object(), "trigger"),
            Text("level"));
  halt.Accept(2U);
  halt.Matched(2U);  // the input holds now
  EXPECT_EQ(halt.run->tree_end(), TreeEnd::kSucceeded);
}

// OD-499 (62) B2: the authored `edge` is `level` (the catalog and the schema
// accept only `level`, node_parameters.fbs:57; before: an `edge: edge` wait,
// which the product never accepted). The match during the Halt is
// disregarded; the new watch is registered `level`, a late report of the
// paused watch changes nothing, and the new watch's match ends the node.
TEST(HaltPausesWaits, ALateReportOfThePausedWatchChangesNothingAfterTheResume) {
  HaltRig halt({}, "io.wait_for_input",
               {{"signal", Input()}, {"expected_value", Flag(true)}, {"edge", Text("level")}});
  halt.Accept(1U);
  halt.run->SetHalted(true);
  halt.Matched(1U);  // reported during the Halt: disregarded
  halt.run->SetHalted(false);
  halt.Settle();
  ASSERT_EQ(halt.engine.host.sent.size(), 2U);
  EXPECT_EQ(Member(Member(halt.engine.host.sent[1].members, "request").as_object(), "trigger"),
            Text("level"));
  halt.Accept(2U);
  EXPECT_FALSE(halt.run->tree_end().has_value());  // no match since the resume
  halt.Matched(1U);  // a late report of the paused watch changes nothing
  EXPECT_FALSE(halt.run->tree_end().has_value());
  halt.Matched(2U);  // the new watch's match
  EXPECT_EQ(halt.run->tree_end(), TreeEnd::kSucceeded);
}

// A hold is not a Halt: a held wait keeps watching (OD-423); only the Halt
// pauses it. Results of other requests during a Halt are kept.
TEST(HaltPausesWaits, OnlyAHaltPausesAWaitAndItsRequestResultsAreKept) {
  HaltRig halt({}, "io.wait_for_input", {{"signal", Input()}, {"expected_value", Flag(true)}});
  halt.Accept(1U);
  halt.Matched(1U);  // not halted: recorded at once
  EXPECT_EQ(halt.run->tree_end(), TreeEnd::kSucceeded);
}

}  // namespace
}  // namespace manyforge::program_engine::test
