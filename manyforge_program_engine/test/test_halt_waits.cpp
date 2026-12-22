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

/// The rig's leaves, with a Halt raised once, right after the leaf first
/// judged an event: between the step that judged what its wait met at once
/// and the round that acts on it.
class HaltAfterJudging final : public LeafFactory {
 public:
  HaltAfterJudging(LeafFactory &inner, ::manyforge::program_engine::Run *&run) : inner_(inner), run_(run) {}
  std::variant<std::unique_ptr<LeafAction>, NodeFailure> NewAttempt(const NodeSpec &leaf,
                                                                    const NodeAttempt &attempt) override {
    auto made = inner_.NewAttempt(leaf, attempt);
    if (auto *action = std::get_if<std::unique_ptr<LeafAction>>(&made))
      *action = std::make_unique<Action>(std::move(*action), run_);
    return made;
  }

 private:
  class Action final : public LeafAction {
   public:
    Action(std::unique_ptr<LeafAction> inner, ::manyforge::program_engine::Run *&run)
        : inner_(std::move(inner)), run_(run) {}
    AttemptInputs *FinishedInputs() noexcept override { return inner_->FinishedInputs(); }
    LeafHistoryFacts HistoryFacts() const noexcept override { return inner_->HistoryFacts(); }
    LeafStep Enter(LeafContext &context) override { return inner_->Enter(context); }
    bool Judge(LeafContext &context, const RunEvent &event) override {
      const bool judged = inner_->Judge(context, event);
      HaltOnce(judged);
      return judged;
    }
    bool JudgeOwned(LeafContext &context, RunEvent &&event) override {
      const bool judged = inner_->JudgeOwned(context, std::move(event));
      HaltOnce(judged);
      return judged;
    }
    LeafStep Act(LeafContext &context) override { return inner_->Act(context); }
    EndResult End(LeafContext &context) override { return inner_->End(context); }
    bool PausesWithHalt() const override { return inner_->PausesWithHalt(); }
    std::optional<PendingEffect> Pending() const override { return inner_->Pending(); }
    LeafStep ResumeAfterHalt(LeafContext &context) override { return inner_->ResumeAfterHalt(context); }

   private:
    void HaltOnce(const bool judged) {
      if (judged && !std::exchange(raised_, true))
        run_->SetHalted(true);
    }
    std::unique_ptr<LeafAction> inner_;
    ::manyforge::program_engine::Run *&run_;
    bool raised_{false};
  };
  LeafFactory &inner_;
  ::manyforge::program_engine::Run *&run_;
};

struct HaltRig {
  HaltRig(std::vector<KeyDeclaration> keys, const std::string &node_id,
          CanonicalValue::Object parameters, const bool halt_after_judging = false)
      : rig(std::move(keys)) {
    rig.Register(node_id, std::move(parameters), "w");
    halting.emplace(*rig.factory, run);
    RunSetup setup;
    setup.program_run_id = 7U;
    setup.root = WaitLeaf("w", node_id);
    setup.leaves = halt_after_judging ? static_cast<LeafFactory *>(&*halting) : rig.factory.get();
    setup.observer = &observer;
    auto opened = engine.loop.OpenRun(std::move(setup));
    EXPECT_TRUE(std::holds_alternative<::manyforge::program_engine::Run *>(opened));
    run = std::get<::manyforge::program_engine::Run *>(opened);
    // The store's RunEventSink is `Run::DeliverLocal` (S2.2): a watch met at
    // its arm reaches the run within the step that armed it.
    rig.events.deliver = [this](RunEvent event) { run->DeliverLocal(std::move(event)); };
    Settle();
  }

  void Settle() { engine.Settle(); }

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
                                    {{"registration", registration}, {"matched_when_armed", Flag(false)}}));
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
  ::manyforge::program_engine::Run *run{nullptr};
  std::optional<HaltAfterJudging> halting;
  Engine engine;
  RecordingObserver observer;
};

// OD-673: the run's fact "completed in the step it started". A check decided
// in its entry step is never left waiting; a wait whose condition does not
// hold yet is, and so is a wait a Halt pauses.
TEST(LeafWaitingFact, ACheckDecidedInItsEntryStepNeverWaits) {
  HaltRig check({Key("count", "float64", KeyAccess::kReadWrite, CanonicalValue(0.5))}, "logic.check_value",
                {{"key", Text("count")}, {"operator", Text("==")}, {"value", Num(0.5)}});
  ASSERT_EQ(check.run->tree_end(), TreeEnd::kSucceeded);
  ASSERT_EQ(check.observer.finished.size(), 1U);
  EXPECT_EQ(check.observer.finished[0].end, LeafEnd::kSucceeded);
  EXPECT_TRUE(check.observer.waiting.empty());
}

TEST(LeafWaitingFact, AWaitWhoseConditionDoesNotHoldYetWaits) {
  HaltRig halt({Key("count", "int64", KeyAccess::kReadWrite, Int(0))}, "logic.wait_for_value",
               {{"key", Text("count")}, {"operator", Text("==")}, {"value", Int(3)}});
  ASSERT_FALSE(halt.run->tree_end().has_value());
  ASSERT_FALSE(halt.observer.waiting.empty());
  EXPECT_EQ(halt.observer.waiting.front().node_instance_id, "w");
  EXPECT_EQ(halt.observer.waiting.front().node_attempt_id, 1U);
  const std::size_t before = halt.observer.waiting.size();
  halt.run->SetHalted(true);
  halt.run->SetHalted(false);
  halt.Settle();
  EXPECT_GT(halt.observer.waiting.size(), before);  // a Halt paused it
  halt.Write("count", Int(3));
  ASSERT_EQ(halt.run->tree_end(), TreeEnd::kSucceeded);
}

// OD-673: a value write that changed the stored value is reported (the
// commit's fact); one that left it as it was is not, and neither waits.
TEST(LeafWaitingFact, AWriteThatChangedTheStoredValueIsReportedAndAnEqualOneIsNot) {
  for (const std::int64_t value : {1, 0}) {
    SCOPED_TRACE(value);
    HaltRig set({Key("count", "int64", KeyAccess::kReadWrite, Int(0))}, "logic.set_value",
                {{"key", Text("count")}, {"value", Int(value)}});
    ASSERT_EQ(set.run->tree_end(), TreeEnd::kSucceeded);
    EXPECT_TRUE(set.observer.waiting.empty());
    EXPECT_EQ(set.observer.changed_values.size(), value == 1 ? 1U : 0U);
  }
}

// OD-673 across a Halt: a local value watch met at its arm is judged in its
// entry step and acted on in the next round (run.cpp Waiting queues its
// resume without calling it waiting): it completed in the step it started.
// A Halt raised between that step and the round keeps it queued; at Execute
// it is evaluated again (ResumeWaitsAfterHalt): a Halt held it, so it
// waited, and History records it in full.
TEST(LeafWaitingFact, AWatchMetAtItsArmIsInstantUnlessAHaltHeldItBeforeItActed) {
  const auto keys = [] { return std::vector<KeyDeclaration>{Key("count", "int64", KeyAccess::kReadWrite, Int(3))}; };
  const CanonicalValue::Object met{{"key", Text("count")}, {"operator", Text("==")}, {"value", Int(3)}};
  HaltRig instant(keys(), "logic.wait_for_value", met);
  ASSERT_EQ(instant.run->tree_end(), TreeEnd::kSucceeded);
  EXPECT_TRUE(instant.observer.waiting.empty());

  HaltRig held(keys(), "logic.wait_for_value", met, true);
  ASSERT_TRUE(held.run->halted());
  EXPECT_FALSE(held.run->tree_end().has_value());  // judged, queued: not acted on while halted
  EXPECT_TRUE(held.observer.finished.empty());
  EXPECT_TRUE(held.observer.waiting.empty());
  held.run->SetHalted(false);
  held.Settle();
  ASSERT_EQ(held.run->tree_end(), TreeEnd::kSucceeded);
  ASSERT_EQ(held.observer.finished.size(), 1U);
  EXPECT_EQ(held.observer.finished[0].end, LeafEnd::kSucceeded);
  ASSERT_EQ(held.observer.waiting.size(), 1U);  // a Halt held it
  EXPECT_EQ(held.observer.waiting[0].node_attempt_id, held.observer.finished[0].attempt.node_attempt_id);
}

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
