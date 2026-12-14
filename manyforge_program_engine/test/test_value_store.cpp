// S2.2: the run's value store (model §2.1 "Program values", E3, D8, D23,
// OD-406). Reference tests: test_value_store_current_values.py,
// test_node_outcome_keys.py, test_motion_group_state_keys.py,
// test_active_tcp_values.py, test_interrupt_state_mirror.py,
// test_orchestration_values (computed keys), v2_pure wait-for-value; gap 8.

#include "engine_test_support.hpp"
#include "value_test_support.hpp"

#include "manyforge_program_engine/value_store.hpp"

#include <array>
#include <map>
#include <span>

namespace manyforge::program_engine::test {
namespace {

// --- test_value_store_current_values.py (KEEP) ---

TEST(CurrentValues, EveryDeclaredKeyIsListedInKeyOrderWithItsTypeAndValue) {
  auto store = OpenStore(Program({Key("b_count", "int64", KeyAccess::kReadWrite, Int(2)),
                                  Key("a_flag", "bool"),
                                  Computed("c_double", "int64", "key.b_count * 2")}));
  const auto rows = store->CurrentValues();
  ASSERT_EQ(rows.size(), 3U);
  EXPECT_EQ(rows[0].key, "a_flag");
  EXPECT_EQ(rows[0].value_state, "no_value");
  EXPECT_EQ(rows[1].key, "b_count");
  EXPECT_EQ(rows[1].type, "int64");
  EXPECT_EQ(rows[1].value_state, "value");
  EXPECT_EQ(*rows[1].value, Int(2));
  EXPECT_EQ(rows[2].key, "c_double");
  EXPECT_EQ(*rows[2].value, Int(4));
}

TEST(CurrentValues, AValueBeyondTheDiagnosticBoundsIsOmittedNotClipped) {
  auto store = OpenStore(Program({Key("text", "string")}));
  auto written =
      store->WriteInput("text", Text(std::string(3000U, 'x')), OperatorOrigin());
  ASSERT_TRUE(std::holds_alternative<InputWrite>(written));
  const auto rows = store->CurrentValues();
  EXPECT_EQ(rows[0].value_state, "omitted");
  EXPECT_FALSE(rows[0].value.has_value());
}

// --- Computed keys: evaluated from one view, never stored. ---

TEST(ComputedKeys, AreEvaluatedFromOneViewAndNeverStored) {
  auto store = OpenStore(Program({Key("a", "int64", KeyAccess::kReadWrite, Int(1)),
                                  Computed("b", "int64", "key.a + 1"),
                                  Computed("c", "int64", "key.b * 10")}));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("c")), Int(20));
  EXPECT_EQ(store->Record("c"), nullptr);
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInput("a", Int(4), OperatorOrigin())));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("c")), Int(50));
}

TEST(ComputedKeys, AFormulaThatReadsAFailingComputedKeyNamesThatKeysFailure) {
  auto store = OpenStore(Program({Key("a", "int64"),
                                  Computed("b", "int64", "key.a + 1"),
                                  Computed("c", "int64", "key.b * 10")}));
  auto read = store->Read("c");
  ASSERT_TRUE(std::holds_alternative<ReadFailure>(read));
  const auto &failure = std::get<ReadFailure>(read);
  EXPECT_EQ(failure.problem, ReadProblem::kExpression);
  EXPECT_EQ(ReadFailureOf(failure).code(), codes::kExpressionEvaluationFailed);
  ASSERT_TRUE(failure.expression.has_value());
  ASSERT_TRUE(failure.expression->diagnostic.has_value());
  // The innermost diagnostic survives WithDependency and identifies the key
  // whose value is missing (a), not the read key (b): dropping it would leave
  // only the code and hide which dependency failed.
  EXPECT_EQ(failure.expression->diagnostic->code, "missing_value");
  EXPECT_EQ(failure.expression->diagnostic->name, "key.a");
}

TEST(ComputedKeys, ACycleIsRefusedWhenTheProgramValuesAreBuilt) {
  ProgramValuesInput input;
  input.keys = {Computed("a", "int64", "key.b + 1"), Computed("b", "int64", "key.a + 1")};
  auto compiled = ProgramValues::Compile(std::move(input));
  ASSERT_TRUE(std::holds_alternative<TypedError>(compiled));
  EXPECT_EQ(std::get<TypedError>(compiled).code(), codes::kProgramCaptureResolutionFailed);
}

// --- Writes: refusals name the key. ---

TEST(Writes, UndeclaredComputedReadOnlyAndMistypedWritesAreRefusedByName) {
  auto store = OpenStore(Program({Key("ro", "int64", KeyAccess::kRead, Int(1)),
                                  Key("n", "int64"), Computed("c", "int64", "1")}));
  for (const auto &[key, value] :
       std::vector<std::pair<std::string, CanonicalValue>>{
           {"missing", Int(1)}, {"ro", Int(2)}, {"c", Int(2)}, {"n", Text("x")}}) {
    auto written = store->WriteInput(key, value, OperatorOrigin());
    ASSERT_TRUE(std::holds_alternative<TypedError>(written)) << key;
    const TypedError &refused = std::get<TypedError>(written);
    EXPECT_EQ(refused.code(), codes::kBlackboardWriteFailed);
    const auto *details = refused.error().details_as_blackboard();
    ASSERT_NE(details, nullptr) << key;
    ASSERT_NE(details->key(), nullptr) << key;
    EXPECT_EQ(details->key()->string_view(), key);
    if (key == "missing")
      EXPECT_TRUE(refused.has_reason(ErrorReason::key_undeclared)) << key;
    else if (key == "ro")
      EXPECT_TRUE(refused.has_reason(ErrorReason::key_not_writable)) << key;
    else if (key == "c")
      EXPECT_TRUE(refused.has_reason(ErrorReason::key_computed)) << key;
    else
      EXPECT_TRUE(refused.has_reason(ErrorReason::value_refused)) << key;
    if (key == "n") {
      ASSERT_NE(details->problem(), nullptr) << key;
      EXPECT_EQ(details->problem()->path()->string_view(), key);
      EXPECT_EQ(details->problem()->problem(), link::ProblemKind::wrong_type);
    } else {
      EXPECT_EQ(details->problem(), nullptr) << key;
    }
    auto prepared = store->PrepareResultWrite({KeyWrite{key, value}}, NodeOrigin("w"));
    ASSERT_TRUE(std::holds_alternative<NodeFailure>(prepared)) << key;
  }
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("ro")), Int(1));
}

TEST(Writes, AReadKeyStillGetsItsInitialValue) {
  auto store = OpenStore(Program({Key("ro", "string", KeyAccess::kRead, Text("start"))}));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("ro")), Text("start"));
}

// --- Gap 8, E3, D23: output keys only at the result record. ---

TEST(ResultWrites, AKeyChangesOnlyInTheStepThatRecordsTheResult) {
  RecordingEvents events;
  auto store = OpenStore(Program({Key("count", "int64", KeyAccess::kReadWrite, Int(0))}),
                         &events);
  auto prepared = store->PrepareResultWrite({KeyWrite{"count", Int(7)}},
                                            NodeOrigin("set"));
  ASSERT_TRUE(std::holds_alternative<PreparedWrite>(prepared));
  EXPECT_FALSE(std::get<PreparedWrite>(prepared).frame.has_value());
  // Prepared, not recorded: no read, snapshot or listing sees it.
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("count")), Int(0));
  auto snapshot = store->Snapshot({"count"}, {});
  EXPECT_EQ(std::get<ValueSnapshot>(snapshot).values.at("count"), Int(0));
  EXPECT_FALSE(store->CommitAtResult(std::get<PreparedWrite>(std::move(prepared)))
                   .has_value());
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("count")), Int(7));
  EXPECT_EQ(store->Record("count")->origin.node_instance_id, "set");
}

TEST(ResultWrites, AnAbandonedPreparedWriteChangesNothing) {
  auto store = OpenStore(Program({Key("count", "int64", KeyAccess::kReadWrite, Int(0))}));
  auto prepared = store->PrepareResultWrite({KeyWrite{"count", Int(7)}},
                                            NodeOrigin("set"));
  store->Abandon(std::get<PreparedWrite>(prepared));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("count")), Int(0));
}

// --- W13, OD-470 (ao): the values revision. ---

TEST(ValuesRevision, EachCommittedWriteBumpsItAndAPreparedOrAbandonedWriteDoesNot) {
  auto store = OpenStore(Program({Key("count", "int64", KeyAccess::kReadWrite, Int(0)), Key("speed", "float64")}));
  EXPECT_EQ(store->revision(), 0U);  // The initial values are no change.
  auto prepared = store->PrepareResultWrite({KeyWrite{"count", Int(7)}}, NodeOrigin("set"));
  EXPECT_EQ(store->revision(), 0U);
  ASSERT_FALSE(store->CommitAtResult(std::get<PreparedWrite>(std::move(prepared))).has_value());
  EXPECT_EQ(store->revision(), 1U);
  auto abandoned = store->PrepareResultWrite({KeyWrite{"count", Int(8)}}, NodeOrigin("set"));
  store->Abandon(std::get<PreparedWrite>(abandoned));
  EXPECT_EQ(store->revision(), 1U);
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput("speed", CanonicalValue(0.5), OperatorOrigin())));
  EXPECT_EQ(store->revision(), 2U);
  // A refused write changes nothing.
  EXPECT_TRUE(std::holds_alternative<TypedError>(store->WriteInput("speed", Text("fast"), OperatorOrigin())));
  EXPECT_EQ(store->revision(), 2U);
}

// --- OD-406: operator edits and system writes are inputs. ---

TEST(Inputs, AnOperatorEditCommitsAtOnceAndNamesItsRequest) {
  auto store = OpenStore(Program({Key("speed", "float64")}));
  auto written = store->WriteInput("speed", CanonicalValue(0.5), OperatorOrigin());
  ASSERT_TRUE(std::holds_alternative<InputWrite>(written));
  EXPECT_TRUE(std::get<InputWrite>(written).sequences.empty());  // Nothing published.
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("speed")), CanonicalValue(0.5));
  EXPECT_EQ(store->Record("speed")->origin.request_key, std::string(32U, 'a'));
}

// --- test_node_outcome_keys.py (KEEP) ---

TEST(NodeOutcome, StartsNoneAndHoldsTheOutcomeFromTheResultUntilTheNextAttempt) {
  const std::string key = NodeOutcomeKey("move");
  auto store = OpenStore(Program(
      {Key(key, "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)))}));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(key)), Text("none"));
  auto prepared = store->PrepareResultWrite({KeyWrite{key, Text("completed")}},
                                            NodeOrigin("move"));
  ASSERT_TRUE(std::holds_alternative<PreparedWrite>(prepared));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(key)), Text("none"));
  ASSERT_FALSE(store->CommitAtResult(std::get<PreparedWrite>(std::move(prepared))));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(key)), Text("completed"));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->ResetNodeOutcome("move")));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(key)), Text("none"));
}

// Coordinator, S2.2 point 11 d: the runner raised for an undeclared outcome
// key; the engine refuses it typed instead of ignoring the defect.
TEST(NodeOutcome, AResetOfAnUndeclaredOutcomeKeyIsATypedInternalError) {
  auto store = OpenStore(Program({Key("count", "int64")}));
  auto reset = store->ResetNodeOutcome("not_a_motion");
  ASSERT_TRUE(std::holds_alternative<TypedError>(reset));
  const TypedError &refused = std::get<TypedError>(reset);
  EXPECT_EQ(refused.code(), codes::kBlackboardWriteFailed);
  EXPECT_TRUE(refused.has_reason(ErrorReason::key_undeclared));
  const auto *details = refused.error().details_as_blackboard();
  ASSERT_NE(details, nullptr);
  ASSERT_NE(details->key(), nullptr);
  EXPECT_EQ(details->key()->string_view(), NodeOutcomeKey("not_a_motion"));
}

TEST(NodeOutcome, OnlyTheNodeItselfWritesItsOutcomeAndOnlyAnEndedOutcome) {
  const std::string key = NodeOutcomeKey("move");
  auto store = OpenStore(Program(
      {Key(key, "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)))}));
  EXPECT_TRUE(std::holds_alternative<NodeFailure>(
      store->PrepareResultWrite({KeyWrite{key, Text("completed")}}, NodeOrigin("other"))));
  EXPECT_TRUE(std::holds_alternative<NodeFailure>(
      store->PrepareResultWrite({KeyWrite{key, Text("none")}}, NodeOrigin("move"))));
  EXPECT_TRUE(std::holds_alternative<TypedError>(
      store->WriteInput(key, Text("completed"), OperatorOrigin())));
}

// --- test_interrupt_state_mirror.py, test_motion_group_state_keys.py,
//     test_active_tcp_values.py (KEEP) ---

TEST(SystemKeys, TheRuleStateMirrorIgnoresUndeclaredRulesAndNullMakesItUnavailable) {
  const std::string key = InterruptStateKey("door");
  auto store = OpenStore(Program({Key(key, "string", KeyAccess::kRead)}));
  bool declared = true;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInterruptState("other", std::string("clear"), declared)));
  EXPECT_FALSE(declared);
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInterruptState("door", std::string("tripped"), declared)));
  EXPECT_TRUE(declared);
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(key)), Text("tripped"));
  EXPECT_TRUE(std::holds_alternative<TypedError>(
      store->WriteInterruptState("door", std::string("bogus"), declared)));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInterruptState("door", std::nullopt, declared)));
  EXPECT_EQ(std::get<ReadFailure>(store->Read(key)).problem, ReadProblem::kNoValue);
}

TEST(SystemKeys, AMotionGroupStateIsWrittenOnlyWhenItChanges) {
  RecordingEvents events;
  const std::string key = MotionGroupStateKey("left");
  auto store = OpenStore(Program({Key(key, "string", KeyAccess::kRead,
                                      Text("unavailable"))}),
                         &events);
  int seen = 0;
  ASSERT_TRUE(std::holds_alternative<ValueWatchId>(store->Watch(
      key, [&seen](const ValueObservation &) -> std::variant<bool, NodeFailure> {
        ++seen;
        return false;
      })));
  const auto write = [&store](const std::string_view group, const std::string_view state) {
    const MotionGroupWrite row{group, state};
    return store->WriteMotionGroupStates(std::span<const MotionGroupWrite>(&row, 1U));
  };
  ASSERT_TRUE(std::holds_alternative<InputWrite>(write("left", "running")));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(write("left", "running")));
  EXPECT_EQ(seen, 2);  // At the watch, then once for the one change.
  EXPECT_TRUE(std::holds_alternative<TypedError>(write("left", "dancing")));
  EXPECT_TRUE(std::holds_alternative<TypedError>(write("right", "ready")));
  // A refused state in a step's write changes nothing (every state is
  // checked first).
  const std::array<MotionGroupWrite, 2U> step{MotionGroupWrite{"left", "ready"}, MotionGroupWrite{"right", "ready"}};
  EXPECT_TRUE(std::holds_alternative<TypedError>(store->WriteMotionGroupStates(step)));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(key)), Text("running"));
}

// OD-510 (9): `motion_group_state.<group>` is a level: one frame per step
// carries every changed group key; at most one is in flight; at its answer
// the latest values that differ from the last published ones go.
TEST(SystemKeys, MotionGroupStatesArePublishedAsALevelWithOneFrameInFlight_OD510_9) {
  RecordingFrames frames;
  RecordingFaults faults;
  const std::string left = MotionGroupStateKey("left");
  const std::string right = MotionGroupStateKey("right");
  auto store = OpenStore(Program({Key(left, "string", KeyAccess::kRead, Text("unavailable")),
                                  Key(right, "string", KeyAccess::kRead, Text("unavailable"))}),
                         nullptr, &frames);
  ValuePublisher publisher(RunScope(), 1U, &faults);
  ASSERT_FALSE(store->Subscribe({left, right}, publisher).has_value());
  ASSERT_EQ(frames.frames.size(), 1U);  // the baseline
  std::vector<PublicationFrame> next;
  ASSERT_EQ(publisher.OnResult(frames.frames[0], Accepted(), next), FrameOutcome::kAccepted);
  const auto step = [&store](const std::string_view l, const std::string_view r) {
    const std::array<MotionGroupWrite, 2U> rows{MotionGroupWrite{"left", l}, MotionGroupWrite{"right", r}};
    return std::holds_alternative<InputWrite>(store->WriteMotionGroupStates(rows));
  };
  // One frame for the step's two changed keys.
  ASSERT_TRUE(step("running", "running"));
  ASSERT_EQ(frames.frames.size(), 2U);
  EXPECT_TRUE(frames.frames[1].level);
  EXPECT_EQ(Rows(frames.frames[1]),
            (std::map<std::string, CanonicalValue>{{left, Text("running")}, {right, Text("running")}}));
  // In flight: later steps commit at once (the Program reads them) and send
  // nothing.
  ASSERT_TRUE(step("stopping", "running"));
  ASSERT_TRUE(step("held", "running"));
  EXPECT_EQ(frames.frames.size(), 2U);
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(left)), Text("held"));
  // Its answer: one frame of the latest values that differ.
  ASSERT_EQ(publisher.OnResult(frames.frames[1], Accepted(), next), FrameOutcome::kAccepted);
  store->LevelAnswered();
  ASSERT_EQ(frames.frames.size(), 3U);
  EXPECT_TRUE(frames.frames[2].level);
  EXPECT_EQ(frames.frames[2].sequence, frames.frames[1].sequence + 1U);
  EXPECT_EQ(Rows(frames.frames[2]), (std::map<std::string, CanonicalValue>{{left, Text("held")}}));
  // A change and its return while one is in flight: nothing differs at the
  // answer, so nothing is sent (the level skips it).
  ASSERT_TRUE(step("ready", "running"));
  ASSERT_TRUE(step("held", "running"));
  ASSERT_EQ(publisher.OnResult(frames.frames[2], Accepted(), next), FrameOutcome::kAccepted);
  store->LevelAnswered();
  EXPECT_EQ(frames.frames.size(), 3U);
  // Nothing in flight: the next change goes at once.
  ASSERT_TRUE(step("held", "ready"));
  ASSERT_EQ(frames.frames.size(), 4U);
  EXPECT_EQ(Rows(frames.frames[3]), (std::map<std::string, CanonicalValue>{{right, Text("ready")}}));
  EXPECT_TRUE(faults.faults.empty());
}

TEST(SystemKeys, TheActiveTcpIgnoresAnUndeclaredTargetAndNullMakesItUnavailable) {
  const std::string key = ActiveTcpKey("arm", "tool0");
  auto store = OpenStore(Program({Key(key, "tcp_entry", KeyAccess::kRead)}));
  bool declared = true;
  // A tcp_entry in its direct form {target, frame} (OD-470 (ae)).
  const CanonicalValue entry(CanonicalValue::Object{
      {"target", CanonicalValue(CanonicalValue::Object{{"component_id", Text("tool")},
                                                       {"command_target_id", Text("gripper")}})},
      {"frame", CanonicalValue(CanonicalValue::Object{{"component_id", Text("tool")}, {"frame_id", Text("tcp")}})}});
  const OwnedTable typed("TcpEntryReference", entry);
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteActiveTcp("arm", "flange", typed.as<link::TcpEntryReference>(), declared)));
  EXPECT_FALSE(declared);
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteActiveTcp("arm", "tool0", typed.as<link::TcpEntryReference>(), declared)));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(key)), entry);
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteActiveTcp("arm", "tool0", nullptr, declared)));
  EXPECT_EQ(std::get<ReadFailure>(store->Read(key)).problem, ReadProblem::kNoValue);
}

// --- D8: a wait on a value is evaluated where the value is written. ---

ValueCondition Equals(CanonicalValue expected) {
  return [expected](const ValueObservation &seen) -> std::variant<bool, NodeFailure> {
    return seen.value.has_value() && *seen.value == expected;
  };
}

TEST(ValueWait, AMetWaitIsKeptAndPushedOnceAtTheWriteThatMetIt) {
  RecordingEvents events;
  auto store = OpenStore(Program({Key("count", "int64", KeyAccess::kReadWrite, Int(0))}),
                         &events);
  const auto watch = std::get<ValueWatchId>(store->Watch("count", Equals(Int(3))));
  EXPECT_TRUE(events.Met().empty());
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput("count", Int(3), OperatorOrigin())));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput("count", Int(4), OperatorOrigin())));
  const auto met = events.Met();
  ASSERT_EQ(met.size(), 1U);
  EXPECT_EQ(met[0].watch_id, watch);
  EXPECT_EQ(*met[0].value, Int(3));  // Kept when met: the later change is not lost.
}

TEST(ValueWait, AShortRuleTripIsKeptForTheNodeWaitingOnTheRuleState) {
  RecordingEvents events;
  auto store = OpenStore(Program({Key(InterruptStateKey("door"), "string", KeyAccess::kRead,
                                      Text("clear"))}),
                         &events);
  [[maybe_unused]] const auto watch =
      std::get<ValueWatchId>(store->Watch(InterruptStateKey("door"), Equals(Text("tripped"))));
  bool declared = false;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInterruptState("door", std::string("tripped"), declared)));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInterruptState("door", std::string("clear"), declared)));
  ASSERT_EQ(events.Met().size(), 1U);
  EXPECT_EQ(*events.Met()[0].value, Text("tripped"));
}

TEST(ValueWait, AWatchedComputedKeyIsEvaluatedWhenAStoredInputChanges) {
  RecordingEvents events;
  auto store = OpenStore(Program({Key("a", "int64", KeyAccess::kReadWrite, Int(1)),
                                  Computed("twice", "int64", "key.a * 2")}),
                         &events);
  [[maybe_unused]] const auto watch =
      std::get<ValueWatchId>(store->Watch("twice", Equals(Int(10))));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput("a", Int(5), OperatorOrigin())));
  ASSERT_EQ(events.Met().size(), 1U);
}

TEST(ValueWait, AWaitingWatchKeepsShowingTheLastValueItSaw) {
  RecordingEvents events;
  auto store = OpenStore(Program({Key("count", "int64")}), &events);
  const auto watch = std::get<ValueWatchId>(store->Watch("count", Equals(Int(9))));
  EXPECT_FALSE(store->LastObserved(watch)->has_value());  // Still empty.
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput("count", Int(2), OperatorOrigin())));
  EXPECT_EQ(**store->LastObserved(watch), Int(2));
  store->Unwatch(watch);
  EXPECT_EQ(store->LastObserved(watch), nullptr);
}

TEST(ValueWait, AKeyThatIsNotReadableIsRefusedAndAFailingFormulaIsTheNodesFailure) {
  RecordingEvents events;
  auto store = OpenStore(Program({Key("w", "int64", KeyAccess::kWrite), Key("a", "int64"),
                                  Computed("c", "int64", "key.a + 1")}),
                         &events);
  EXPECT_TRUE(std::holds_alternative<ReadFailure>(store->Watch("w", Equals(Int(1)))));
  [[maybe_unused]] const auto watch =
      std::get<ValueWatchId>(store->Watch("c", Equals(Int(1))));
  ASSERT_EQ(events.Met().size(), 1U);
  ASSERT_TRUE(events.Met()[0].failure.has_value());
  EXPECT_EQ(events.Met()[0].failure->code(), codes::kExpressionEvaluationFailed);
}

// --- The store with the tree (S2.3's contract, exercised by test leaves). ---

/// Waits on a value through the store (S2.3's Wait for value, reduced).
class WaitForValueLeaf final : public LeafAction {
 public:
  WaitForValueLeaf(ValueStore &store, std::string key, CanonicalValue expected)
      : store_(store), key_(std::move(key)), expected_(std::move(expected)) {}
  LeafStep Enter(LeafContext &) override {
    auto watch = store_.Watch(key_, Equals(expected_));
    if (auto *failure = std::get_if<ReadFailure>(&watch))
      return LeafStep::Failed(ReadFailureOf(*failure));
    watch_ = std::get<ValueWatchId>(watch);
    return LeafStep::Running(Wait::ForValue(watch_));
  }
  bool Judge(LeafContext &, const RunEvent &event) override {
    met_ = std::get<ValueMet>(event);
    return true;
  }
  LeafStep Act(LeafContext &) override {
    store_.Unwatch(watch_);
    if (met_->failure.has_value())
      return LeafStep::Failed(*met_->failure);
    return LeafStep::Succeeded();
  }
  EndResult End(LeafContext &) override {
    store_.Unwatch(watch_);
    return EndResult::Ended();
  }

 private:
  ValueStore &store_;
  std::string key_;
  CanonicalValue expected_;
  ValueWatchId watch_{};
  std::optional<ValueMet> met_;
};

/// Writes a key at its result (S2.3's Set value, reduced): published keys
/// first go to the host, then the write and the result are one step.
class SetValueLeaf final : public LeafAction {
 public:
  SetValueLeaf(ValueStore &store, std::string key, CanonicalValue value,
               std::vector<std::string> &journal)
      : store_(store), key_(std::move(key)), value_(std::move(value)),
        journal_(journal) {}
  LeafStep Enter(LeafContext &context) override {
    auto prepared = store_.PrepareResultWrite({KeyWrite{key_, value_}},
                                              NodeOrigin(context.attempt().node_instance_id));
    if (auto *failure = std::get_if<NodeFailure>(&prepared))
      return LeafStep::Failed(*failure);
    prepared_ = std::get<PreparedWrite>(std::move(prepared));
    if (!prepared_->frame.has_value())
      return Commit();
    auto sent = context.Send(publication_.Build(*prepared_->frame));
    if (auto *failure = std::get_if<NodeFailure>(&sent)) {
      store_.Abandon(*prepared_);
      return LeafStep::Failed(*failure);
    }
    journal_.push_back("published:" + key_);
    request_ = std::get<RequestRef>(sent);
    return LeafStep::Running(Wait::ForRequest(request_));
  }
  bool Judge(LeafContext &, const RunEvent &event) override {
    const auto &frame = std::get<LinkFrame>(event);
    if (!frame.is_result())
      return false;  // only its result decides
    result_ = std::string(frame.message());  // the frame's views live for its turn only
    return true;
  }
  LeafStep Act(LeafContext &) override {
    if (!result_.has_value())
      return LeafStep::Running(Wait::ForRequest(request_));
    std::vector<PublicationFrame> next;
    const auto result = LinkFrame::Of(LinkId::kExecutionHost, *result_);
    [[maybe_unused]] const auto outcome =
        store_.publisher()->OnResult(*prepared_->frame, *result->l1_result(), next);
    return Commit();
  }
  EndResult End(LeafContext &) override { return EndResult::Ended(); }

 private:
  LeafStep Commit() {
    if (auto failure = store_.CommitAtResult(std::move(*prepared_)))
      return LeafStep::Failed(*failure);
    journal_.push_back("committed:" + key_);
    return LeafStep::Succeeded();
  }
  ValueStore &store_;
  std::string key_;
  CanonicalValue value_;
  std::vector<std::string> &journal_;
  std::optional<PreparedWrite> prepared_;
  RequestRef request_{};
  PublicationRequest publication_;
  /// The result frame's verified message, copied at Judge.
  std::optional<std::string> result_;
};

class ValueLeaves final : public LeafFactory {
 public:
  explicit ValueLeaves(ValueStore &store) : store_(store) {}
  std::variant<std::unique_ptr<LeafAction>, NodeFailure> NewAttempt(
      const NodeSpec &leaf, const NodeAttempt &) override {
    if (leaf.node_id == "logic.wait_for_value")
      return std::unique_ptr<LeafAction>(
          std::make_unique<WaitForValueLeaf>(store_, "count", Int(5)));
    return std::unique_ptr<LeafAction>(
        std::make_unique<SetValueLeaf>(store_, "count", Int(5), journal));
  }
  std::vector<std::string> journal;

 private:
  ValueStore &store_;
};

/// Binds the store's pushes to the run (S2.4's wiring).
class RunSink final : public RunEventSink {
 public:
  void Post(RunEvent event) override { run->DeliverLocal(std::move(event)); }
  ::manyforge::program_engine::Run *run{nullptr};
};

NodeSpec ValueLeaf(std::string id, std::string node_id) {
  NodeSpec node = Leaf(std::move(id));
  node.node_id = std::move(node_id);
  return node;
}

TEST(ValueWaitInTheTree, ANodeWaitingOnAValueMakesNoTickUntilItsWriterRecordsItsResult) {
  Engine engine;
  RunSink sink;
  // The store is opened before its run; its pushes reach the run once bound.
  auto opened = ValueStore::Open(
      Program({Key("count", "int64", KeyAccess::kReadWrite, Int(0))}), RunId{1},
      nullptr, {}, &sink, nullptr);
  auto store = std::get<std::unique_ptr<ValueStore>>(std::move(opened));
  ValueLeaves leaves(*store);
  RunSetup setup;
  setup.program_run_id = 1U;
  std::vector<NodeSpec> branches;
  branches.push_back(ValueLeaf("wait", "logic.wait_for_value"));
  branches.push_back(Sequence("writer", {Leaf("pause"), ValueLeaf("set", "logic.set_value")}));
  setup.root = Parallel("both", "all", std::move(branches));
  setup.leaves = &leaves;
  RecordingObserver observer;
  setup.observer = &observer;
  // The pause leaf waits for a command, so the writer runs only when poked.
  struct Wrapped final : LeafFactory {
    Wrapped(ValueLeaves &values, ScriptedLeaves &scripted)
        : values_(values), scripted_(scripted) {}
    std::variant<std::unique_ptr<LeafAction>, NodeFailure> NewAttempt(
        const NodeSpec &leaf, const NodeAttempt &attempt) override {
      if (leaf.node_id == "test.leaf")
        return scripted_.NewAttempt(leaf, attempt);
      return values_.NewAttempt(leaf, attempt);
    }
    ValueLeaves &values_;
    ScriptedLeaves &scripted_;
  } wrapped(leaves, engine.leaves);
  engine.leaves.scripts["pause"] = Waits(LeafScript::Kind::kWaitCommand);
  setup.leaves = &wrapped;
  auto run = engine.loop.OpenRun(std::move(setup));
  sink.run = std::get<::manyforge::program_engine::Run *>(run);
  engine.Settle();
  const std::uint64_t ticks = sink.run->ticks();
  engine.Settle();
  EXPECT_EQ(sink.run->ticks(), ticks);  // Quiescent: nothing polls the key.
  std::uint64_t pause_attempt = 0U;
  for (const auto &attempt : observer.entered)
    if (attempt.node_instance_id == "pause")
      pause_attempt = attempt.node_attempt_id;
  ASSERT_NE(pause_attempt, 0U);
  EXPECT_FALSE(sink.run->tree_end().has_value());
  engine.Poke(1U, "pause", pause_attempt);
  engine.Settle();
  ASSERT_TRUE(sink.run->tree_end().has_value());
  EXPECT_EQ(*sink.run->tree_end(), TreeEnd::kSucceeded);
  EXPECT_EQ(leaves.journal, (std::vector<std::string>{"committed:count"}));
}

}  // namespace
}  // namespace manyforge::program_engine::test
