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
                  const std::optional<RunId> run = RunId{7})
      : publisher(RunScope(run), 1U, &faults) {
    store = OpenStore(Program(std::move(keys)), &events, &frames, nullptr, {}, run);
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
  EXPECT_EQ(Member(baseline.request.members, "kind"), Text("baseline"));
  EXPECT_EQ(baseline.request.command, kPublicationCommand);
  EXPECT_EQ(Member(baseline.request.members, "schema_version"),
            Text(std::string(kPublicationSchema)));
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

TEST(Publication, BaselineThenEachWriteIsForwardedInCommitOrderOneFramePerWrite) {
  Source source(CountKeys(), {"count", "flag"});
  source.Install();
  PreparedWrite first = source.Prepare("count", Int(1), "a");
  PreparedWrite second = source.Prepare("flag", CanonicalValue(true), "b");
  EXPECT_EQ(Sequence(*first.frame), "2");
  EXPECT_EQ(Sequence(*second.frame), "3");
  EXPECT_EQ(Rows(*first.frame).size(), 1U);
  EXPECT_EQ(Member(second.frame->request.members, "previous_sequence"), Text("2"));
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

TEST(Publication, ARefusedFrameIsSourceLossDeclaredNextWithASequenceGap) {
  Source source(CountKeys(), {"count"});
  source.Install();
  PreparedWrite write = source.Prepare("count", Int(1));
  std::vector<PublicationFrame> next;
  EXPECT_EQ(source.publisher.OnResult(*write.frame, Refused("bb_rejected"), next),
            FrameOutcome::kLost);
  ASSERT_EQ(next.size(), 1U);
  EXPECT_TRUE(next[0].loss_declaration);
  EXPECT_EQ(Sequence(next[0]), "18446744073709551615");
  ASSERT_EQ(source.faults.faults.size(), 1U);
  EXPECT_EQ(source.faults.faults[0].second.code, codes::kProgramBbkeyPublicationFailed);
  EXPECT_EQ(source.faults.faults[0].first.program_run_id, RunId{7});
  // A sequence-gap answer confirms the loss.
  std::vector<PublicationFrame> none;
  EXPECT_EQ(source.publisher.OnResult(
                next[0], Refused("bb_sequence_gap", std::string(kSequenceGapReason)), none),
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

TEST(Publication, TheReadyFactIsValueSourceReadyNamingTheRun) {
  const FactKey key = ValueSourceReadyKey(RunId{7});
  EXPECT_EQ(key.fact, "value_source_ready");
  EXPECT_EQ(key, MakeFactKey("value_source_ready", {{"program_run_id", Int(7)}}));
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
  EXPECT_EQ(source.publisher.OnUnknown(*write.frame, "execution_engine_connection_lost", next),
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
  EXPECT_TRUE(Member(baseline.request.members, "program_run_id").is_null());
  EXPECT_TRUE(Member(baseline.request.members, "claim_generation").is_null());
  std::vector<PublicationFrame> next;
  EXPECT_EQ(source.publisher.OnResult(baseline, Refused("bb_rejected"), next),
            FrameOutcome::kLost);
  ASSERT_EQ(source.faults.faults.size(), 1U);
  EXPECT_FALSE(source.faults.faults[0].first.program_run_id.has_value());
}

TEST(Publication, AFrameThatWasNeverSentIsSourceLoss) {
  Source source(CountKeys(), {"count"});
  source.Install();
  PreparedWrite write = source.Prepare("count", Int(1));
  source.store->Abandon(write);  // The link refused the send.
  EXPECT_EQ(source.faults.faults.size(), 1U);
  EXPECT_TRUE(source.frames.frames.back().loss_declaration);
}

}  // namespace
}  // namespace manyforge::program_engine::test
