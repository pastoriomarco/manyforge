// S2.2: value publication to the host's values element (contract §5.5; D23,
// O20, OD-411 R15). Reference: test_bbkey_publication.py (KEEP and the one
// CHANGED-BY D23), RP-17a/b/c.

#include "value_test_support.hpp"

#include "manyforge_program_engine/value_publication.hpp"
#include "manyforge_program_engine/value_store.hpp"

namespace manyforge::program_engine::test {
namespace {

struct Source {
  explicit Source(std::vector<KeyDeclaration> keys,
                  std::set<std::string, std::less<>> published,
                  const std::optional<RunId> run = RunId{7}, PersistentValues *persistent = nullptr)
      : publisher(RunScope(run), 1U, &faults) {
    store = OpenStore(Program(std::move(keys)), &events, &frames, persistent, {}, run);
    EXPECT_FALSE(store->Subscribe(published, publisher).has_value());
  }
  /// Answers the baseline (the first owner frame) as accepted.
  void Install() {
    std::vector<PublicationFrame> next;
    EXPECT_EQ(publisher.OnResult(frames.frames.at(0), Accepted(), next),
              FrameOutcome::kAccepted);
    EXPECT_EQ(publisher.state(), PublisherState::kInstalled);
  }
  PreparedWrite Prepare(const std::string &key, CanonicalValue value,
                        const std::string &node = "set") {
    auto prepared = store->PrepareResultWrite({KeyWrite{key, std::move(value)}},
                                              NodeOrigin(node));
    EXPECT_TRUE(std::holds_alternative<PreparedWrite>(prepared));
    return std::get<PreparedWrite>(std::move(prepared));
  }
  RecordingFaults faults;
  RecordingEvents events;
  RecordingFrames frames;
  ValuePublisher publisher;
  std::unique_ptr<ValueStore> store;
};

std::vector<KeyDeclaration> CountKeys() {
  return {Key("count", "int64", KeyAccess::kReadWrite, Int(0)), Key("flag", "bool"),
          Key("local", "int64", KeyAccess::kReadWrite, Int(0))};
}

TEST(Publication, TheBaselineCarriesEveryKeyOfTheUnionNullWhenUnset) {
  Source source(CountKeys(), {"count", "flag"});
  ASSERT_EQ(source.frames.frames.size(), 1U);
  const auto &baseline = source.frames.frames[0];
  EXPECT_TRUE(baseline.baseline);
  EXPECT_EQ(Sequence(baseline), "1");
  EXPECT_EQ(baseline.kind, link::ProgramBlackboardPublicationBody::baseline);
  const auto rows = Rows(baseline);
  EXPECT_EQ(rows.at("count"), Text("0"));  // int64 travels as decimal text.
  EXPECT_TRUE(rows.at("flag").is_null());
  EXPECT_EQ(rows.count("local"), 0U);
}

// CHANGED-BY D23: `a_set_value_node_is_running_until_the_host_answered_its_value`
// asserted the key readable while the node waited; now it appears in the
// step of the result, after the answer.
TEST(Publication, APublishedWriteIsVisibleOnlyOnceTheHostAnsweredAndTheResultIsRecorded) {
  Source source(CountKeys(), {"count"});
  source.Install();
  PreparedWrite write = source.Prepare("count", Int(7));
  ASSERT_TRUE(write.frame.has_value());
  EXPECT_EQ(Sequence(*write.frame), "2");
  EXPECT_EQ(Rows(*write.frame).at("count"), Text("7"));
  EXPECT_EQ(std::get<CanonicalValue>(source.store->Read("count")), Int(0));
  std::vector<PublicationFrame> next;
  EXPECT_EQ(source.publisher.OnResult(*write.frame, Accepted(), next),
            FrameOutcome::kAccepted);
  EXPECT_EQ(std::get<CanonicalValue>(source.store->Read("count")), Int(0));
  ASSERT_FALSE(source.store->CommitAtResult(std::move(write)).has_value());
  EXPECT_EQ(std::get<CanonicalValue>(source.store->Read("count")), Int(7));
}

TEST(Publication, AResultClearsAndWritesItsKeysInOneFrameAndOneCommit) {
  MemoryPersistent register_rows;
  register_rows.stored.emplace("old", CanonicalValue(true));
  Source source({Persistent("old", "bool", CanonicalValue(true)),
                 Persistent("new", "int64", Int(0))}, {"old", "new"}, RunId{7}, &register_rows);
  source.Install();
  auto origin = NodeOrigin("exchange");
  origin.node_id = "data.exchange";
  auto prepared = source.store->PrepareResultWrite({KeyWrite{"old", std::nullopt}, KeyWrite{"new", Int(4)}}, std::move(origin));
  ASSERT_TRUE(std::holds_alternative<PreparedWrite>(prepared));
  auto write = std::get<PreparedWrite>(std::move(prepared));
  ASSERT_TRUE(write.frame.has_value());
  EXPECT_TRUE(Rows(*write.frame).at("old").is_null());
  EXPECT_EQ(Rows(*write.frame).at("new"), Text("4"));
  EXPECT_EQ(std::get<CanonicalValue>(source.store->Read("old")), CanonicalValue(true));
  EXPECT_EQ(std::get<CanonicalValue>(source.store->Read("new")), Int(0));
  EXPECT_TRUE(register_rows.stored.contains("old"));
  EXPECT_FALSE(register_rows.stored.contains("new"));
  std::vector<PublicationFrame> next;
  EXPECT_EQ(source.publisher.OnResult(*write.frame, Accepted(), next), FrameOutcome::kAccepted);
  EXPECT_FALSE(source.store->CommitAtResult(std::move(write)).has_value());
  EXPECT_EQ(std::get<ReadFailure>(source.store->Read("old")).problem, ReadProblem::kNoValue);
  EXPECT_EQ(std::get<CanonicalValue>(source.store->Read("new")), Int(4));
  EXPECT_FALSE(register_rows.stored.contains("old"));
  EXPECT_EQ(register_rows.stored.at("new"), Int(4));
}

TEST(Publication, ARefusedExchangeBatchInvalidatesAnAcceptedFrame) {
  MemoryPersistent register_rows;
  register_rows.stored.emplace("old", CanonicalValue(true));
  Source source({Persistent("old", "bool", CanonicalValue(true)),
                 Persistent("new", "int64", Int(0))}, {"old", "new"}, RunId{7}, &register_rows);
  source.Install();
  auto origin = NodeOrigin("exchange");
  origin.node_id = "data.exchange";
  auto prepared = source.store->PrepareResultWrite(
      {KeyWrite{"old", CanonicalValue(false)}, KeyWrite{"new", Int(4)}}, std::move(origin));
  ASSERT_TRUE(std::holds_alternative<PreparedWrite>(prepared));
  auto write = std::get<PreparedWrite>(std::move(prepared));
  ASSERT_TRUE(write.frame.has_value());
  EXPECT_EQ(Rows(*write.frame).at("old"), CanonicalValue(false));
  EXPECT_EQ(Rows(*write.frame).at("new"), Text("4"));

  // The register fills while the host is handling the frame.
  register_rows.refuse = TypedError::Encode(codes::kPersistentKeyStorageUnavailable,
                                             ErrorReason::register_full, link::ErrorDetailsSizeLimitIn{});
  std::vector<PublicationFrame> next;
  ASSERT_EQ(source.publisher.OnResult(*write.frame, Accepted(), next), FrameOutcome::kAccepted);
  const auto failure = source.store->CommitAtResult(std::move(write));

  ASSERT_TRUE(failure.has_value());
  EXPECT_EQ(failure->code(), codes::kPersistentKeyStorageUnavailable);
  EXPECT_TRUE(failure->has_reason(ErrorReason::register_full));
  EXPECT_EQ(source.store->revision(), 0U);
  EXPECT_EQ(std::get<CanonicalValue>(source.store->Read("old")), CanonicalValue(true));
  EXPECT_EQ(std::get<CanonicalValue>(source.store->Read("new")), Int(0));
  EXPECT_EQ(register_rows.stored.at("old"), CanonicalValue(true));
  EXPECT_FALSE(register_rows.stored.contains("new"));
  EXPECT_EQ(source.publisher.state(), PublisherState::kFaulted);
  ASSERT_EQ(source.faults.faults.size(), 1U);
  const auto &fault = source.faults.faults.front().second;
  EXPECT_EQ(fault.code(), codes::kProgramBbkeyPublicationFailed);
  ASSERT_NE(fault.cause(), nullptr);
  EXPECT_EQ(fault.cause()->code()->string_view(), codes::kPersistentKeyStorageUnavailable);
  ASSERT_TRUE(fault.cause()->reason().has_value());
  EXPECT_EQ(*fault.cause()->reason(), ErrorReason::register_full);
  ASSERT_EQ(source.frames.frames.size(), 2U);
  EXPECT_EQ(source.frames.frames.back().kind, link::ProgramBlackboardPublicationBody::lost);
  EXPECT_EQ(Sequence(source.frames.frames.back()), "3");
}

TEST(Publication, ARefusedSingleResultInvalidatesOnlyAnAcceptedFrame) {
  for (const bool published : {false, true}) {
    SCOPED_TRACE(published);
    MemoryPersistent register_rows;
    Source source({Key("run_flag", "bool"), Persistent("count", "int64", Int(0))},
                  {published ? "count" : "run_flag"}, RunId{7}, &register_rows);
    source.Install();
    auto origin = NodeOrigin("set");
    origin.node_id = "logic.set_value";
    auto prepared = source.store->PrepareResultWrite({KeyWrite{"count", Int(4)}}, std::move(origin));
    ASSERT_TRUE(std::holds_alternative<PreparedWrite>(prepared));
    auto write = std::get<PreparedWrite>(std::move(prepared));
    ASSERT_EQ(write.frame.has_value(), published);
    if (published) {
      EXPECT_EQ(Rows(*write.frame).at("count"), Text("4"));
      std::vector<PublicationFrame> next;
      ASSERT_EQ(source.publisher.OnResult(*write.frame, Accepted(), next), FrameOutcome::kAccepted);
    }

    register_rows.refuse = TypedError::Encode(codes::kPersistentKeyStorageUnavailable,
                                               ErrorReason::register_full, link::ErrorDetailsSizeLimitIn{});
    const auto failure = source.store->CommitAtResult(std::move(write));
    ASSERT_TRUE(failure.has_value());
    EXPECT_EQ(failure->code(), codes::kPersistentKeyStorageUnavailable);
    EXPECT_TRUE(failure->has_reason(ErrorReason::register_full));
    EXPECT_EQ(source.store->revision(), 0U);
    EXPECT_EQ(std::get<CanonicalValue>(source.store->Read("count")), Int(0));
    EXPECT_TRUE(register_rows.stored.empty());
    if (!published) {
      EXPECT_EQ(source.publisher.state(), PublisherState::kInstalled);
      EXPECT_TRUE(source.faults.faults.empty());
      EXPECT_EQ(source.frames.frames.size(), 1U);
      continue;
    }

    EXPECT_EQ(source.publisher.state(), PublisherState::kFaulted);
    ASSERT_EQ(source.faults.faults.size(), 1U);
    const auto &fault = source.faults.faults.front().second;
    EXPECT_EQ(fault.code(), codes::kProgramBbkeyPublicationFailed);
    ASSERT_NE(fault.cause(), nullptr);
    EXPECT_EQ(fault.cause()->code()->string_view(), codes::kPersistentKeyStorageUnavailable);
    ASSERT_TRUE(fault.cause()->reason().has_value());
    EXPECT_EQ(*fault.cause()->reason(), ErrorReason::register_full);
    ASSERT_EQ(source.frames.frames.size(), 2U);
    EXPECT_EQ(source.frames.frames.back().kind, link::ProgramBlackboardPublicationBody::lost);
    EXPECT_EQ(Sequence(source.frames.frames.back()), "3");
  }
}

TEST(Publication, BaselineThenEachWriteIsForwardedInCommitOrderOneFramePerWrite) {
  Source source(CountKeys(), {"count", "flag"});
  source.Install();
  PreparedWrite first = source.Prepare("count", Int(1), "a");
  PreparedWrite second = source.Prepare("flag", CanonicalValue(true), "b");
  EXPECT_EQ(Sequence(*first.frame), "2");
  EXPECT_EQ(Sequence(*second.frame), "3");
  EXPECT_EQ(Rows(*first.frame).size(), 1U);
}

TEST(Publication, AnOperatorWriteThenATreeWriteAreBothForwardedInOrder) {
  Source source(CountKeys(), {"count"});
  source.Install();
  auto input = source.store->WriteInput("count", Int(3), OperatorOrigin());
  ASSERT_TRUE(std::holds_alternative<InputWrite>(input));
  EXPECT_EQ(std::get<InputWrite>(input).sequences, (std::vector<std::uint64_t>{2U}));
  EXPECT_EQ(std::get<CanonicalValue>(source.store->Read("count")), Int(3));  // OD-406.
  PreparedWrite write = source.Prepare("count", Int(4));
  EXPECT_EQ(Sequence(*write.frame), "3");
}

// OD-494 (4): a stored-values Clear is one store write and one publication
// frame; a computed key reading the cleared keys is published in it once.
TEST(Publication, SeveralInputEditsAreOneWriteAndOneFrame) {
  MemoryPersistent persistent;
  RecordingEvents events;
  RecordingFrames frames;
  ValuePublisher publisher(RunScope(std::nullopt), 1U, nullptr);
  auto store = OpenStore(Program({Persistent("a", "int64", Int(0)), Persistent("b", "int64", Int(5)),
                                  Computed("sum", "int64", "key.a + key.b"), Key("count", "int64")}),
                         &events, &frames, &persistent, {{"a", Int(3)}, {"b", Int(4)}}, std::nullopt);
  ASSERT_FALSE(store->Subscribe({"a", "b", "sum"}, publisher).has_value());
  std::vector<PublicationFrame> next;
  ASSERT_EQ(publisher.OnResult(frames.frames.at(0), Accepted(), next), FrameOutcome::kAccepted);
  EXPECT_EQ(Rows(frames.frames.at(0)).at("sum"), Text("7"));
  persistent.stored = {{"a", Int(3)}, {"b", Int(4)}};
  auto written = store->WriteInputs({InputEdit{"a", std::nullopt}, InputEdit{"b", std::nullopt}}, OperatorOrigin());
  ASSERT_TRUE(std::holds_alternative<InputWrite>(written));
  EXPECT_EQ(std::get<InputWrite>(written).sequences, (std::vector<std::uint64_t>{2U}));
  ASSERT_EQ(frames.frames.size(), 2U);
  const auto rows = Rows(frames.frames[1]);
  EXPECT_EQ(rows.size(), 3U);
  EXPECT_EQ(rows.at("a"), Text("0"));
  EXPECT_EQ(rows.at("b"), Text("5"));
  EXPECT_EQ(rows.at("sum"), Text("5"));
  EXPECT_TRUE(persistent.stored.empty());
  EXPECT_EQ(store->Record("a")->origin.value_source, "initial");
  EXPECT_EQ(store->revision(), 1U);
}

TEST(Publication, ARefusedEditOfSeveralChangesNothing) {
  MemoryPersistent persistent;
  RecordingEvents events;
  RecordingFrames frames;
  ValuePublisher publisher(RunScope(std::nullopt), 1U, nullptr);
  auto store = OpenStore(Program({Persistent("a", "int64", Int(0)), Key("count", "int64")}), &events,
                         &frames, &persistent, {{"a", Int(3)}}, std::nullopt);
  ASSERT_FALSE(store->Subscribe({"a", "count"}, publisher).has_value());
  persistent.stored = {{"a", Int(3)}};
  // `count` is not persistent: a Reset of it is refused, so `a` keeps its value.
  auto written = store->WriteInputs({InputEdit{"a", std::nullopt}, InputEdit{"count", std::nullopt}}, OperatorOrigin());
  ASSERT_TRUE(std::holds_alternative<TypedError>(written));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("a")), Int(3));
  EXPECT_EQ(persistent.stored.at("a"), Int(3));
  EXPECT_EQ(frames.frames.size(), 1U);  // the baseline only
}

TEST(Publication, APulseReachesTheHostAsTwoFrames) {
  Source source(CountKeys(), {"flag"});
  source.Install();
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      source.store->WriteInput("flag", CanonicalValue(true), OperatorOrigin())));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      source.store->WriteInput("flag", CanonicalValue(false), OperatorOrigin())));
  ASSERT_EQ(source.frames.frames.size(), 3U);
  EXPECT_EQ(Rows(source.frames.frames[1]).at("flag"), CanonicalValue(true));
  EXPECT_EQ(Rows(source.frames.frames[2]).at("flag"), CanonicalValue(false));
}

TEST(Publication, UnchangedAndUnsubscribedWritesSendNothing) {
  Source source(CountKeys(), {"count"});
  source.Install();
  EXPECT_FALSE(source.Prepare("count", Int(0)).frame.has_value());
  EXPECT_FALSE(source.Prepare("local", Int(5)).frame.has_value());
  EXPECT_EQ(source.frames.frames.size(), 1U);
}

TEST(Publication, AComputedKeyIsPublishedOnlyWhenItsValueChanges) {
  Source source({Key("a", "int64", KeyAccess::kReadWrite, Int(1)),
                 Computed("positive", "bool", "key.a > 0")},
                {"positive"});
  source.Install();
  EXPECT_FALSE(source.Prepare("a", Int(2)).frame.has_value());  // Still true.
  PreparedWrite flip = source.Prepare("a", Int(-1));
  ASSERT_TRUE(flip.frame.has_value());
  EXPECT_EQ(Rows(*flip.frame).at("positive"), CanonicalValue(false));
}

TEST(Publication, AFrameFollowsThePreparedWritesAlreadySent) {
  // Two branches write before either answer: each frame is computed on the
  // host's view, the earlier frame's value included.
  Source source({Key("a", "int64", KeyAccess::kReadWrite, Int(0)),
                 Key("b", "int64", KeyAccess::kReadWrite, Int(0)),
                 Computed("sum", "int64", "key.a + key.b")},
                {"sum"});
  source.Install();
  PreparedWrite first = source.Prepare("a", Int(1), "x");
  PreparedWrite second = source.Prepare("b", Int(2), "y");
  EXPECT_EQ(Rows(*first.frame).at("sum"), Text("1"));
  EXPECT_EQ(Rows(*second.frame).at("sum"), Text("3"));
}

TEST(Publication, ARefusedFrameIsSourceLossDeclaredNextByALostFrame) {
  Source source(CountKeys(), {"count"});
  source.Install();
  PreparedWrite write = source.Prepare("count", Int(1));
  std::vector<PublicationFrame> next;
  EXPECT_EQ(source.publisher.OnResult(*write.frame, Refused("bb_rejected"), next),
            FrameOutcome::kLost);
  ASSERT_EQ(next.size(), 1U);
  EXPECT_EQ(next[0].kind, link::ProgramBlackboardPublicationBody::lost);
  EXPECT_TRUE(next[0].rows.empty());
  EXPECT_EQ(Sequence(next[0]), "3");  // next in this sender's order, no gap (C22)
  ASSERT_EQ(source.faults.faults.size(), 1U);
  EXPECT_EQ(source.faults.faults[0].second.code(), codes::kProgramBbkeyPublicationFailed);
  EXPECT_EQ(source.faults.faults[0].first.program_run_id, RunId{7});
  // The host's typed loss proof confirms the loss.
  std::vector<PublicationFrame> none;
  EXPECT_EQ(source.publisher.OnResult(
                next[0], Refused("stale_generation", ErrorReason::program_bb_source_lost), none),
            FrameOutcome::kRecorded);
  EXPECT_TRUE(source.publisher.loss_confirmed());
  EXPECT_EQ(source.faults.settled, (std::vector<bool>{true}));
  // Publishing stopped: a later write sends nothing and the fault latched once.
  EXPECT_FALSE(source.Prepare("count", Int(2)).frame.has_value());
  EXPECT_EQ(source.faults.faults.size(), 1U);
  // The refused value still ends its node (a_refused_value_still_ends_the_node_as_base_did).
  ASSERT_FALSE(source.store->CommitAtResult(std::move(write)).has_value());
}

TEST(Publication, WrongReplyKindAndAChangedSourceEpochAreFaults) {
  Source source(CountKeys(), {"count"});
  source.Install();
  PreparedWrite write = source.Prepare("count", Int(1));
  std::vector<PublicationFrame> next;
  EXPECT_EQ(source.publisher.OnResult(*write.frame, Accepted("epoch-2"), next),
            FrameOutcome::kLost);
  Source other(CountKeys(), {"count"});
  other.Install();
  PreparedWrite again = other.Prepare("count", Int(1));
  EXPECT_EQ(other.publisher.OnResult(*again.frame, Accepted("epoch-1", "maybe"), next),
            FrameOutcome::kLost);
}

TEST(Publication, SupersededRetiresTheSourceWithoutAFault) {
  Source source(CountKeys(), {"count"});
  source.Install();
  PreparedWrite write = source.Prepare("count", Int(1));
  std::vector<PublicationFrame> next;
  EXPECT_EQ(source.publisher.OnResult(*write.frame, Accepted("epoch-1", "superseded"), next),
            FrameOutcome::kSuperseded);
  EXPECT_EQ(source.publisher.state(), PublisherState::kRetired);
  EXPECT_TRUE(source.faults.faults.empty());
}

TEST(Publication, ALateReplyForASourceTheEngineRetiredIsRecordedOnly) {
  Source source(CountKeys(), {"count"});
  source.Install();
  PreparedWrite write = source.Prepare("count", Int(1));
  source.publisher.Retire();
  std::vector<PublicationFrame> next;
  EXPECT_EQ(source.publisher.OnResult(*write.frame, Refused("bb_rejected"), next),
            FrameOutcome::kRecorded);
  EXPECT_TRUE(next.empty());
  EXPECT_TRUE(source.faults.faults.empty());
}

// CHANGED by OD-411 R15 / O20: no 30 s deadline; the pending source is a
// visible wait that ends on the host's ready fact, from the values then.
TEST(Publication, ANotReadyBaselineLeavesTheSourcePendingUntilItsReadyFactWithNoDeadline) {
  Source source(CountKeys(), {"count"});
  std::vector<PublicationFrame> next;
  EXPECT_EQ(source.publisher.OnResult(source.frames.frames.at(0),
                                      Refused(std::string(codes::kBbSourceNotReady)), next),
            FrameOutcome::kRecorded);
  EXPECT_TRUE(source.publisher.pending());
  EXPECT_TRUE(source.faults.faults.empty());
  // Writes only commit while it is pending.
  PreparedWrite write = source.Prepare("count", Int(5));
  EXPECT_FALSE(write.frame.has_value());
  ASSERT_FALSE(source.store->CommitAtResult(std::move(write)).has_value());
  source.store->SourceReady();
  ASSERT_EQ(source.frames.frames.size(), 2U);
  const auto &baseline = source.frames.frames[1];
  EXPECT_TRUE(baseline.baseline);
  EXPECT_EQ(Sequence(baseline), "1");
  EXPECT_EQ(Rows(baseline).at("count"), Text("5"));  // The values committed meanwhile.
  EXPECT_EQ(source.publisher.OnResult(baseline, Accepted(), next), FrameOutcome::kAccepted);
}

TEST(Publication, AnAnswerOfAnEarlierBaselinesFrameIsRecordedOnly) {
  Source source(CountKeys(), {"count"});
  // A write behind the baseline in flight is sent at once (E3) ...
  PreparedWrite behind = source.Prepare("count", Int(2));
  ASSERT_TRUE(behind.frame.has_value());
  std::vector<PublicationFrame> next;
  // ... and the baseline is answered not ready: the frame belongs to a
  // source that does not exist.
  EXPECT_EQ(source.publisher.OnResult(source.frames.frames.at(0),
                                      Refused(std::string(codes::kBbSourceNotReady)), next),
            FrameOutcome::kRecorded);
  EXPECT_EQ(source.publisher.OnResult(*behind.frame, Refused("bb_sequence_gap"), next),
            FrameOutcome::kRecorded);
  EXPECT_TRUE(source.faults.faults.empty());
  ASSERT_FALSE(source.store->CommitAtResult(std::move(behind)).has_value());
}

TEST(Publication, SourceNotReadyAfterTheBaselineIsSourceLoss) {
  Source source(CountKeys(), {"count"});
  source.Install();
  PreparedWrite write = source.Prepare("count", Int(1));
  std::vector<PublicationFrame> next;
  EXPECT_EQ(source.publisher.OnResult(*write.frame,
                                      Refused(std::string(codes::kBbSourceNotReady)), next),
            FrameOutcome::kLost);
}

TEST(Publication, AnUnknownAnswerIsSourceLoss) {
  Source source(CountKeys(), {"count"});
  source.Install();
  PreparedWrite write = source.Prepare("count", Int(1));
  std::vector<PublicationFrame> next;
  const TypedError lost = TypedError::Make("execution_engine_connection_lost");
  EXPECT_EQ(source.publisher.OnUnknown(*write.frame, lost.error(), next),
            FrameOutcome::kLost);
  EXPECT_EQ(next.size(), 1U);
}

TEST(Publication, TheSubscriptionIsFixedOnceAndScalarOnly) {
  RecordingFaults faults;
  RecordingFrames frames;
  ValuePublisher publisher(RunScope(), 1U, &faults);
  auto store = OpenStore(Program({Key("pose", "stored_pose"), Key("n", "int64")}), nullptr,
                         &frames);
  EXPECT_TRUE(store->Subscribe({"pose"}, publisher).has_value());
  EXPECT_FALSE(store->Subscribe({"n"}, publisher).has_value());
  EXPECT_TRUE(store->Subscribe({"n"}, publisher).has_value());
}

TEST(Publication, TheCellSourceBetweenRunsHasNoRunAndItsFaultStopsNone) {
  Source source(CountKeys(), {"count"}, std::nullopt);
  const auto &baseline = source.frames.frames.at(0);
  EXPECT_FALSE(baseline.scope.program_run_id.has_value());
  EXPECT_FALSE(baseline.scope.claim_generation.has_value());
  std::vector<PublicationFrame> next;
  EXPECT_EQ(source.publisher.OnResult(baseline, Refused("bb_rejected"), next),
            FrameOutcome::kLost);
  ASSERT_EQ(source.faults.faults.size(), 1U);
  EXPECT_FALSE(source.faults.faults[0].first.program_run_id.has_value());
}

TEST(Publication, TheRequestCarriesTheFrameTypedWithDecimalSequences) {
  Source source(CountKeys(), {"count", "flag"});
  const auto &baseline = source.frames.frames.at(0);
  PublicationRequest request;
  request.Reserve(2U);
  const OutgoingRequest &built = request.Build(baseline);
  const auto *l1 = std::get_if<OutgoingRequest::L1>(&built.frame);
  ASSERT_NE(l1, nullptr);
  EXPECT_EQ(l1->body.type, link::L1Request::values_publish_program_bbkeys);
  const auto *command = static_cast<const link::PublishProgramBbkeysCommandIn *>(l1->body.value);
  ASSERT_NE(command->request, nullptr);
  EXPECT_EQ(command->request->schema_version, link::ProgramBlackboardPublicationSchema::v2);
  // OD-499 (52): the frame's kind is its arm.
  ASSERT_EQ(command->request->body.type, link::ProgramBlackboardPublicationBody::baseline);
  EXPECT_EQ(command->request->message_sequence, "1");
  const auto &values = static_cast<const link::ProgramBlackboardBaselineIn *>(command->request->body.value)->values;
  ASSERT_EQ(values.size, 2U);
  EXPECT_EQ(values.data[0].name, "count");
  EXPECT_EQ(values.data[0].value->kind, link::ValueKind::Text);
  EXPECT_EQ(values.data[0].value->text, "0");  // int64 travels as decimal text.
  EXPECT_EQ(values.data[1].value->kind, link::ValueKind::Null);
}

TEST(Publication, AFrameThatWasNeverSentIsSourceLoss) {
  Source source(CountKeys(), {"count"});
  source.Install();
  PreparedWrite write = source.Prepare("count", Int(1));
  source.store->Abandon(write);  // The link refused the send.
  EXPECT_EQ(source.faults.faults.size(), 1U);
  EXPECT_EQ(source.frames.frames.back().kind, link::ProgramBlackboardPublicationBody::lost);
}

}  // namespace
}  // namespace manyforge::program_engine::test
