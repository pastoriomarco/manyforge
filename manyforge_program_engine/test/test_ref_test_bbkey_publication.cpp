// S2.8: reference tests of manyforge_program_runner/tests/test_bbkey_publication.py
// (PHASE0-TEST-INVENTORY.md, area "Interrupts and host rules as seen by the
// run") ported to the engine's value publication (S2.2: ValuePublisher,
// ValueStore), the run owner's fault hand-over (S2.4: RunOwner as the
// PublicationFaultSink and OwnerFrameSender) and the liveness fence (S2.5:
// EngineLiveness). The 17 already ported live in test_value_publication.cpp.
//
// Each keeps its reference's expected result; the mechanism words drop
// (threads, the run sender's queue and drain, the tick pool: the engine
// sends each frame at capture on its one loop thread, D9, D23). The
// between-runs source's runtime wiring (`_follow_cell_bbkey_source`, its
// fence bookkeeping) is not built in the engine (stored_value_commands.hpp
// "NOT BUILT"); those references are listed in S2.8-COVERAGE.md, not here.
// No sleep; the loop is turned by hand.

#include "engine_test_support.hpp"
#include "node_action_test_support.hpp"
#include "typed_values_support.hpp"

#include "manyforge_program_engine/engine_liveness.hpp"
#include "manyforge_program_engine/run_owner.hpp"
#include "manyforge_program_engine/value_publication.hpp"
#include "manyforge_program_engine/value_store.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/p3_encode.generated.hpp>

#include <limits>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

constexpr std::string_view kPublicationArm = "publish_program_bbkeys";
constexpr std::string_view kStart = "3f9a00000000002a";

/// The reference's keys (`_program`): count, door_open, label, speed.
std::vector<KeyDeclaration> ReferenceKeys() {
  return {Key("count", "int64", KeyAccess::kReadWrite, Int(0)),
          Key("door_open", "bool", KeyAccess::kReadWrite, CanonicalValue(false)),
          Key("label", "string"),
          Key("speed", "float64", KeyAccess::kReadWrite, CanonicalValue(0.5))};
}

const std::set<std::string, std::less<>> kAllKeys{"count", "door_open", "label", "speed"};

/// The host's typed publication reply. `status` "accepted" or "superseded";
/// any other text is a result without a reply (the typed reply's status is
/// a closed enum: "queued" or a missing status cannot be written).
/// `accepted_sequence` text, or null; by default the frame's for accepted,
/// null for superseded.
ResultBytes AcceptedValue(const std::string &epoch = "source-1", const std::string &status = "accepted",
                          std::optional<CanonicalValue> accepted_sequence = std::nullopt) {
  if (!accepted_sequence.has_value())
    accepted_sequence = status == "accepted" ? Text("1") : CanonicalValue();
  link::PublishProgramBbkeysReplyIn reply;
  reply.status = status == "superseded" ? link::BlackboardAckStatus::superseded
                                        : link::BlackboardAckStatus::accepted;
  reply.program_binding_id = "binding-1";
  reply.source_epoch = epoch;
  std::string sequence;
  if (accepted_sequence->is_string()) {
    sequence = accepted_sequence->as_string();
    reply.accepted_sequence = std::string_view(sequence);
  }
  link::L1ResultFrameIn result;
  if (status == "accepted" || status == "superseded")
    result.value = {link::L1Result::values_publish_program_bbkeys, &reply};
  return ResultBytes(result);
}

/// The `request` members of a publication request sent.
[[nodiscard]] const Object &RequestMembers(const SentRequest &request) {
  return Member(request.members, "request").as_object();
}

/// The host's reply accepting the publication request `request` (its frame's
/// sequence named; ref6 `Accepted`).
[[nodiscard]] Object PublicationReply(const SentRequest &request) {
  const Object &frame = RequestMembers(request);
  return {{"status", Text("accepted")},
          {"program_binding_id", Member(frame, "program_binding_id")},
          {"active_publication_generation", Member(frame, "active_publication_generation")},
          {"cycle_generation", Member(frame, "cycle_generation")},
          {"program_run_id", Member(frame, "program_run_id")},
          {"source_epoch", Text("source-1")},
          {"accepted_sequence", Member(frame, "message_sequence")}};
}

/// The `publish_program_bbkeys` request a captured frame is sent as
/// (PublicationRequest::Build, encoded and read back).
[[nodiscard]] SentRequest RequestOf(const PublicationFrame &frame) {
  PublicationRequest request;
  request.Reserve(frame.rows.size());
  return Recorded(request.Build(frame), 1U);
}
[[nodiscard]] Object FrameMembers(const PublicationFrame &frame) { return RequestMembers(RequestOf(frame)); }

// --- A publisher and its store, frames recorded (no run owner). ---

struct Source {
  explicit Source(const std::optional<RunId> run = RunId{7},
                  std::vector<KeyDeclaration> keys = ReferenceKeys())
      : publisher(RunScope(run), 1U, &faults) {
    store = OpenStore(Program(std::move(keys)), &events, &frames, nullptr, {}, run);
  }
  void Subscribe(const std::set<std::string, std::less<>> &published) {
    EXPECT_FALSE(store->Subscribe(published, publisher).has_value());
  }
  /// The baseline (the first frame) answered accepted.
  void Install() {
    std::vector<PublicationFrame> next;
    EXPECT_EQ(publisher.OnResult(frames.frames.at(0), AcceptedValue(), next), FrameOutcome::kAccepted);
    EXPECT_EQ(publisher.state(), PublisherState::kInstalled);
  }
  void Write(const std::string &key, CanonicalValue value) {
    EXPECT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput(key, std::move(value), OperatorOrigin())));
  }
  RecordingFaults faults;
  RecordingEvents events;
  RecordingFrames frames;
  ValuePublisher publisher;
  std::unique_ptr<ValueStore> store;
};

// --- A run owner as the publisher's fault sink and frame sender, the
// engine's link faked, the liveness fence real (no run tree: the owner's
// publication path needs none). ---

class Progress final : public CommandProgress {
 public:
  void OnStep(const std::uint64_t row, const std::string_view step) override {
    steps[row].emplace_back(step);
  }
  void OnEnded(const std::uint64_t row, std::optional<TypedError> refusal) override {
    ended[row] = std::move(refusal);
  }
  std::map<std::uint64_t, std::vector<std::string>> steps;
  std::map<std::uint64_t, std::optional<TypedError>> ended;
};

class StateSink final : public RunStateSink {
 public:
  void OnRunChanged(RunId) override {}
  void OnRunEnded(RunId, RunState) override {}
};

struct OwnerSource {
  explicit OwnerSource(const std::set<std::string, std::less<>> &published = {"count"},
                       const bool subscribe = true)
      : requests(engine.loop),
        liveness(LivenessIdentity{"cell", "program-runner", std::string(kStart)}, loop_progress, liveness_log,
                 false) {
    RunOwnerSetup setup;
    setup.program_run_id = 7U;
    setup.fault_latch = &liveness;
    owner = std::make_unique<RunOwner>(std::move(setup), requests, keys, progress, sink);
    publisher = std::make_unique<ValuePublisher>(RunScope(), 1U, owner.get());
    auto opened = ValueStore::Open(Program(ReferenceKeys()), RunId{7}, nullptr, {}, nullptr, owner.get());
    EXPECT_TRUE(std::holds_alternative<std::unique_ptr<ValueStore>>(opened));
    store = std::get<std::unique_ptr<ValueStore>>(std::move(opened));
    owner->AttachStore(*store);
    if (subscribe) {
      EXPECT_FALSE(store->Subscribe(published, *publisher).has_value());
    }
    engine.Settle();
  }

  [[nodiscard]] std::vector<const SentRequest *> Sent(const std::string_view command) const {
    std::vector<const SentRequest *> found;
    for (const auto &request : engine.host.sent)
      if (request.command == command)
        found.push_back(&request);
    return found;
  }
  [[nodiscard]] std::vector<const SentRequest *> Frames() const { return Sent(kPublicationArm); }
  /// message_sequence of every frame sent, in send order.
  [[nodiscard]] std::vector<std::string> Sequences() const {
    std::vector<std::string> sequences;
    for (const auto *frame : Frames())
      sequences.push_back(Member(RequestMembers(*frame), "message_sequence").as_string());
    return sequences;
  }
  /// The host accepts publication request `request`.
  void Accept(const std::uint64_t request) {
    const SentRequest *sent = engine.host.Find(request);
    ASSERT_NE(sent, nullptr);
    Deliver(engine.loop, ResultFrame(LinkId::kExecutionHost, request, sent->arm, PublicationReply(*sent)));
    engine.Settle();
  }
  void Refuse(const std::uint64_t request, const std::string &code,
              const std::optional<ErrorReason> reason = std::nullopt) {
    Deliver(engine.loop, RefusalFrame(LinkId::kExecutionHost, request, code, {}, reason));
    engine.Settle();
  }
  void Install() {
    Accept(Frames().at(0)->request_id);
    EXPECT_EQ(publisher->state(), PublisherState::kInstalled);
  }
  /// An operator's runtime write, applied at its arrival (OD-470 (aw) B6).
  void Write(const std::uint64_t row, const std::string &key, CanonicalValue value) {
    owner->Post(RunCommand{row, RunCommandKind::kWriteRuntimeBlackboard,
                           BlackboardWriteRequest{"", "", std::nullopt, key, std::move(value)}});
    engine.Settle();
  }
  [[nodiscard]] LivenessStatus Status() const { return liveness.Status(); }

  Engine engine;
  LoopOwnerRequests requests;
  RunnerKeyMinter keys;
  Progress progress;
  StateSink sink;
  LoopProgress loop_progress;
  RecordingLog liveness_log;
  EngineLiveness liveness;
  std::unique_ptr<RunOwner> owner;
  std::unique_ptr<ValuePublisher> publisher;
  std::unique_ptr<ValueStore> store;
};

[[nodiscard]] std::map<std::string, CanonicalValue> RequestRows(const SentRequest &request) {
  std::map<std::string, CanonicalValue> rows;
  for (const auto &row : Member(RequestMembers(request), "values").as_array())
    rows[Member(row.as_object(), "name").as_string()] = Member(row.as_object(), "value");
  return rows;
}

/// The latched fault is the publication fault.
[[nodiscard]] bool IsPublicationFault(const std::optional<RunnerFault> &fault) {
  return fault.has_value() && link::EnumNameP3RunnerFaultCode(fault->code) == kPublicationFaultCode;
}

/// The fault's reference: sha256 of the canonical `{code, details}` and its
/// `reason` when it names one (engine_liveness.cpp Reference).
[[nodiscard]] std::string ExpectedReference(const RunnerFault &fault) {
  Object members{{"code", Text(link::EnumNameP3RunnerFaultCode(fault.code))},
                 {"details", CanonicalValue(PresentedDetails(fault.error))}};
  if (const auto reason = fault.error.reason(); reason.has_value())
    members.emplace_back("reason", Text(std::string(link::EnumNameErrorReason(*reason))));
  return content_identity::sha256_digest(content_identity::canonical_json(CanonicalValue(std::move(members))));
}

// ---------------------------------------------------------------------------
// The publisher and its store.
// ---------------------------------------------------------------------------

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_baseline_capture_is_atomic_with_concurrent_writes:
// the baseline carries the values written before it; every later change
// arrives once, in order, the last one last. (The engine's writes and the
// baseline are on its one loop: no thread to race.)
TEST(BbkeyPublicationReference, BaselineCaptureIsAtomicWithConcurrentWrites) {
  Source source;
  for (std::int64_t value = 1; value <= 50; ++value)
    source.Write("count", Int(value));
  source.Subscribe({"count"});
  for (std::int64_t value = 51; value <= 500; ++value)
    source.Write("count", Int(value));
  ASSERT_EQ(source.frames.frames.size(), 451U);
  EXPECT_TRUE(source.frames.frames[0].baseline);
  EXPECT_EQ(Member(FrameMembers(source.frames.frames[0]), "kind"), Text("baseline"));
  for (std::size_t i = 0U; i < source.frames.frames.size(); ++i)
    EXPECT_EQ(Rows(source.frames.frames[i]).at("count"), Text(std::to_string(50U + i)));
  EXPECT_FALSE(source.publisher.fault().has_value());
}

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_writes_before_the_source_exists_are_carried_by_its_baseline:
// while the host answers the baseline `bb_source_not_ready`, a write only
// commits; the next start's baseline is built from the store then; no fault.
TEST(BbkeyPublicationReference, WritesBeforeTheSourceExistsAreCarriedByItsBaseline) {
  Source source(std::nullopt);  // the between-runs source
  source.Subscribe({"count", "door_open"});
  std::vector<PublicationFrame> next;
  EXPECT_EQ(source.publisher.OnResult(source.frames.frames.at(0),
                                      Refused(std::string(codes::kBbSourceNotReady)), next),
            FrameOutcome::kRecorded);
  source.Write("count", Int(4));
  source.Write("door_open", CanonicalValue(true));
  EXPECT_EQ(source.frames.frames.size(), 1U);
  EXPECT_TRUE(source.faults.faults.empty());
  EXPECT_FALSE(source.publisher.fault().has_value());
  source.store->SourceReady();
  ASSERT_EQ(source.frames.frames.size(), 2U);
  const PublicationFrame baseline = source.frames.frames[1];
  EXPECT_EQ(Member(FrameMembers(baseline), "kind"), Text("baseline"));
  EXPECT_EQ(Sequence(baseline), "1");
  EXPECT_EQ(Rows(baseline), (std::map<std::string, CanonicalValue>{{"count", Text("4")},
                                                                    {"door_open", CanonicalValue(true)}}));
  EXPECT_EQ(source.publisher.OnResult(baseline, AcceptedValue(), next), FrameOutcome::kAccepted);
  source.Write("count", Int(5));
  ASSERT_EQ(source.frames.frames.size(), 3U);
  EXPECT_EQ(Sequence(source.frames.frames[2]), "2");
  EXPECT_EQ(Rows(source.frames.frames[2]), (std::map<std::string, CanonicalValue>{{"count", Text("5")}}));
  EXPECT_TRUE(source.faults.faults.empty());
  EXPECT_TRUE(source.publisher.baseline_accepted());
}

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_ack_echo_is_not_compared:
// the accepted sequence the host echoes is not compared.
TEST(BbkeyPublicationReference, AckEchoIsNotCompared) {
  Source source;
  source.Subscribe(kAllKeys);
  std::vector<PublicationFrame> next;
  EXPECT_EQ(source.publisher.OnResult(source.frames.frames.at(0),
                                      AcceptedValue("source-1", "accepted", Text("9")), next),
            FrameOutcome::kAccepted);
  source.Write("count", Int(1));
  ASSERT_EQ(source.frames.frames.size(), 2U);
  EXPECT_EQ(source.publisher.OnResult(source.frames.frames[1],
                                      AcceptedValue("source-1", "accepted", Text("9")), next),
            FrameOutcome::kAccepted);
  EXPECT_TRUE(source.faults.faults.empty());
  EXPECT_FALSE(source.publisher.fault().has_value());
}

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_reset_retires_the_run_source_locally_without_a_clearing_frame:
// the engine's own Reset retires the run's source: no clearing frame, no
// fault; the frames already sent stay as they were.
TEST(BbkeyPublicationReference, ResetRetiresTheRunSourceLocallyWithoutAClearingFrame) {
  Source source;
  source.Subscribe({"count", "label"});
  source.Install();
  source.Write("label", Text("held"));
  source.Write("count", Int(9));
  source.publisher.Retire();  // the engine's own Reset
  source.Write("count", Int(10));
  std::vector<std::string> sequences;
  for (const auto &frame : source.frames.frames)
    sequences.push_back(Sequence(frame));
  EXPECT_EQ(sequences, (std::vector<std::string>{"1", "2", "3"}));
  EXPECT_EQ(source.publisher.state(), PublisherState::kRetired);
  EXPECT_TRUE(source.faults.faults.empty());
}

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_unknown_or_stale_reply_for_the_current_source_still_latches:
// a stale refusal of the current source latches the fault (Program Stop and
// fault); the host's typed code and sub-reason stay visible in it.
TEST(BbkeyPublicationReference, UnknownOrStaleReplyForTheCurrentSourceStillLatches) {
  Source source;
  source.Subscribe({"count"});
  std::vector<PublicationFrame> next;
  EXPECT_EQ(source.publisher.OnResult(source.frames.frames.at(0),
                                      Refused("stale_generation", ErrorReason::program_bb_scope_stale), next),
            FrameOutcome::kLost);
  ASSERT_EQ(source.faults.faults.size(), 1U);
  EXPECT_EQ(source.faults.faults[0].second.code(), codes::kProgramBbkeyPublicationFailed);
  // The host's typed code and reason are the fault's one-level cause.
  ASSERT_NE(source.faults.faults[0].second.cause(), nullptr);
  EXPECT_EQ(source.faults.faults[0].second.cause()->code()->string_view(), "stale_generation");
  ASSERT_TRUE(source.faults.faults[0].second.cause()->reason().has_value());
  EXPECT_EQ(*source.faults.faults[0].second.cause()->reason(), ErrorReason::program_bb_scope_stale);
  // An unknown answer of the current source latches the same way.
  Source other;
  other.Subscribe({"count"});
  const TypedError lost = TypedError::Make("execution_engine_connection_lost");
  EXPECT_EQ(other.publisher.OnUnknown(other.frames.frames.at(0), lost.error(), next),
            FrameOutcome::kLost);
  EXPECT_EQ(other.faults.faults.size(), 1U);
}

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_next_run_or_shutdown_retires_the_sender:
// once retired (a next run, shutdown), a write sends nothing and is no fault.
TEST(BbkeyPublicationReference, NextRunOrShutdownRetiresTheSender) {
  Source source;
  source.Subscribe(kAllKeys);
  source.publisher.Retire();
  source.Write("count", Int(4));
  ASSERT_EQ(source.frames.frames.size(), 1U);
  EXPECT_EQ(Member(FrameMembers(source.frames.frames[0]), "kind"), Text("baseline"));
  EXPECT_TRUE(source.faults.faults.empty());
}

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_kernel_client_sends_the_frame_and_checks_the_ack_sequence
// (part 1 of 2): the frame goes to the host's values element as it was
// captured; an int64 travels as decimal text; the owner's refusal keeps its
// code; a reply without `accepted` status is no acknowledgement; superseded
// names the replacement and is no fault.
TEST(BbkeyPublicationReference, KernelClientSendsTheFrameAndChecksTheAckSequence) {
  Source source;
  source.Subscribe({"count"});
  source.Install();
  source.Write("count", Int(-4));
  ASSERT_EQ(source.frames.frames.size(), 2U);
  const SentRequest request = RequestOf(source.frames.frames[1]);
  EXPECT_EQ(request.element, (Object{{"kind", Text("values")}}));
  EXPECT_EQ(request.command, "publish_program_bbkeys");
  const Object &frame = RequestMembers(request);
  std::set<std::string> members;
  for (const auto &[name, value] : frame) {
    static_cast<void>(value);
    members.insert(name);
  }
  EXPECT_EQ(members, (std::set<std::string>{"schema_version", "claim_generation", "program_run_id",
                                            "program_binding_id", "active_publication_generation",
                                            "cycle_generation", "kind", "message_sequence",
                                            "values"}));
  EXPECT_EQ(Member(frame, "schema_version"), Text("manyforge.program_bbkey_publication.v2"));
  EXPECT_EQ(Member(frame, "kind"), Text("update"));
  EXPECT_EQ(Member(frame, "message_sequence"), Text("2"));
  const auto &row = Member(frame, "values").as_array().at(0).as_object();
  EXPECT_EQ(Member(row, "name"), Text("count"));
  EXPECT_EQ(Member(row, "value_type"), Text("int64"));
  EXPECT_EQ(Member(row, "value"), Text("-4"));

  // A reply that does not say `accepted` is no acknowledgement.
  // Typed: the reply's status is a closed enum {accepted, superseded}; a
  // reply without a status or saying "queued" cannot be written, so both
  // rows are a result without a reply.
  for (const std::string bad : {"", "queued"}) {
    Source each;
    each.Subscribe({"count"});
    std::vector<PublicationFrame> next;
    EXPECT_EQ(each.publisher.OnResult(each.frames.frames.at(0), AcceptedValue("source-1", bad), next), FrameOutcome::kLost);
  }
  // The owner's typed refusal keeps its code.
  {
    Source each;
    each.Subscribe({"count"});
    each.Install();
    each.Write("count", Int(1));
    std::vector<PublicationFrame> next;
    EXPECT_EQ(each.publisher.OnResult(each.frames.frames.at(1),
                                      Refused(std::string(codes::kBbSourceNotReady)), next),
              FrameOutcome::kLost);
    ASSERT_EQ(each.faults.faults.size(), 1U);
    ASSERT_NE(each.faults.faults[0].second.cause(), nullptr);
    EXPECT_EQ(each.faults.faults[0].second.cause()->code()->string_view(), codes::kBbSourceNotReady);
  }
  // Superseded with no sequence: the replacement is installed, no fault.
  {
    Source each;
    each.Subscribe({"count"});
    std::vector<PublicationFrame> next;
    EXPECT_EQ(each.publisher.OnResult(each.frames.frames.at(0),
                                      AcceptedValue("source-2", "superseded", CanonicalValue()), next),
              FrameOutcome::kSuperseded);
    EXPECT_TRUE(each.faults.faults.empty());
  }
}

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_kernel_client_sends_the_frame_and_checks_the_ack_sequence
// (part 2 of 2): only a sequence matching the status is an acknowledgement:
// an `accepted` reply without its accepted sequence, and a `superseded` one
// that names a sequence, are invalid replies (source loss).
// Fails by reading (S2.8-COVERAGE.md): ValuePublisher::OnResult never reads
// `accepted_sequence` (value_publication.cpp, OnResult after the LinkError branch).
TEST(BbkeyPublicationReference, KernelClientRefusesAnAckWhoseSequenceDoesNotMatchItsStatus) {
  {
    Source each;
    each.Subscribe({"count"});
    std::vector<PublicationFrame> next;
    EXPECT_EQ(each.publisher.OnResult(each.frames.frames.at(0),
                                      AcceptedValue("source-1", "accepted", CanonicalValue()), next),
              FrameOutcome::kLost);
  }
  {
    Source each;
    each.Subscribe({"count"});
    std::vector<PublicationFrame> next;
    EXPECT_EQ(each.publisher.OnResult(each.frames.frames.at(0),
                                      AcceptedValue("source-2", "superseded", Text("2")), next),
              FrameOutcome::kLost);
  }
}

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_concurrent_writers_reach_the_wire_in_strictly_increasing_sequence:
// writes of four keys, interleaved, reach the host with strictly increasing
// sequences, each naming its predecessor, and each key's values in order.
TEST(BbkeyPublicationReference, ConcurrentWritersReachTheWireInStrictlyIncreasingSequence) {
  Source source;
  source.Subscribe(kAllKeys);
  std::map<std::string, std::vector<CanonicalValue>> written;
  for (int value = 0; value < 100; ++value) {
    const std::vector<std::pair<std::string, CanonicalValue>> writes{
        {"count", Int(value + 1)},
        {"speed", CanonicalValue(static_cast<double>(value + 1))},
        {"label", Text("label-" + std::to_string(value))},
        {"door_open", CanonicalValue(value % 2 == 0)}};
    for (const auto &[key, wire] : writes) {
      source.Write(key, wire);
      written[key].push_back(key == "count" ? Text(std::to_string(value + 1)) : wire);
    }
  }
  ASSERT_EQ(source.frames.frames.size(), 401U);
  for (std::size_t i = 0U; i < source.frames.frames.size(); ++i)
    EXPECT_EQ(Sequence(source.frames.frames[i]), std::to_string(i + 1U));
  for (const auto &[key, values] : written) {
    std::vector<CanonicalValue> rows;
    for (std::size_t i = 1U; i < source.frames.frames.size(); ++i) {
      const auto frame_rows = Rows(source.frames.frames[i]);
      if (const auto found = frame_rows.find(key); found != frame_rows.end())
        rows.push_back(found->second);
    }
    EXPECT_EQ(rows, values) << key;
  }
  EXPECT_FALSE(source.publisher.fault().has_value());
}

// ---------------------------------------------------------------------------
// The run owner: a source fault stops the run and fences the engine.
// ---------------------------------------------------------------------------

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_a_failed_forward_is_source_loss_sent_next_on_the_same_drain:
// a refused forward after the source exists makes the host's source lost
// (the exact-sender gap) as the next frame; then the run's Program Stop and
// the fault that fences every command. Nothing is sent after the fault; no
// resend.
TEST(BbkeyPublicationReference, AFailedForwardIsSourceLossSentNextOnTheSameDrain) {
  OwnerSource source(kAllKeys);
  source.Install();
  source.Write(1U, "count", Int(1));
  ASSERT_EQ(source.Frames().size(), 2U);
  source.Refuse(source.Frames()[1]->request_id, "execution_owner_unavailable", ErrorReason::limit_expired);
  std::vector<std::pair<std::string, std::string>> frames;
  for (const auto *frame : source.Frames())
    frames.emplace_back(Member(RequestMembers(*frame), "kind").as_string(),
                        Member(RequestMembers(*frame), "message_sequence").as_string());
  EXPECT_EQ(frames, (std::vector<std::pair<std::string, std::string>>{
                        {"baseline", "1"}, {"update", "2"}, {"lost", "3"}}));
  ASSERT_TRUE(source.publisher->fault().has_value());
  EXPECT_FALSE(source.publisher->loss_confirmed());
  source.Write(2U, "count", Int(2));
  EXPECT_EQ(source.Frames().size(), 3U);  // nothing is sent after the fault
  // The run's Program Stop, once, and the fault fencing every command.
  const auto stops = source.Sent("stop_program_run");
  ASSERT_EQ(stops.size(), 1U);
  // Today's members {request_context, program_run_id}; the reason stays local.
  EXPECT_TRUE(Member(RequestMembers(*stops[0]), "request_context").is_object());
  const auto refusal = source.liveness.Refusal();
  ASSERT_TRUE(refusal.has_value());
  EXPECT_EQ(refusal->code(), codes::kProgramBbkeyPublicationFailed);
  const LivenessStatus status = source.Status();
  ASSERT_TRUE(IsPublicationFault(status.fault));
  // The details are always `{}` (P3FaultDetails): the reference names them.
  EXPECT_TRUE(status.command_fenced);
  EXPECT_EQ(status.fault->reference, ExpectedReference(*status.fault));
}

// W13, OD-470 (ao): the run status carries the run's values revision; an
// operator's write moves it by one.
TEST(BbkeyPublicationReference, AnOperatorWriteMovesTheRunStatusValuesRevision) {
  OwnerSource source(kAllKeys);
  source.Install();
  const double before = Member(source.owner->StatusObject(), "values_revision").as_number();
  source.Write(1U, "count", Int(1));
  ASSERT_EQ(source.Frames().size(), 2U);
  source.Accept(source.Frames()[1]->request_id);
  EXPECT_EQ(Member(source.owner->StatusObject(), "values_revision").as_number(), before + 1.0);
}

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_refused_run_publication_still_stops_the_run_and_fences:
// a refused baseline of a run's source stops the run and fences the engine
// with the publication fault, naming the host's reason.
TEST(BbkeyPublicationReference, RefusedRunPublicationStillStopsTheRunAndFences) {
  OwnerSource source;
  source.Refuse(source.Frames().at(0)->request_id, "stale_generation", ErrorReason::program_bb_scope_stale);
  EXPECT_EQ(source.Sent("stop_program_run").size(), 1U);
  EXPECT_TRUE(source.publisher->fault().has_value());
  const LivenessStatus status = source.Status();
  ASSERT_TRUE(IsPublicationFault(status.fault));
  ASSERT_NE(status.fault->error.cause(), nullptr);
  ASSERT_TRUE(status.fault->error.cause()->reason().has_value());
  EXPECT_EQ(*status.fault->error.cause()->reason(), ErrorReason::program_bb_scope_stale);
  EXPECT_TRUE(status.command_fenced);
  ASSERT_TRUE(source.liveness.Refusal().has_value());
  EXPECT_EQ(source.liveness.Refusal()->code(), codes::kProgramBbkeyPublicationFailed);
}

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_a_run_source_fault_ends_once_the_kernel_confirms_its_loss:
// the run is stopped, and once the host confirms the loss (its typed
// sequence gap) the fault and its fence end. (The reference's second half,
// the next between-runs source, is that source's wiring: not built.)
TEST(BbkeyPublicationReference, ARunSourceFaultEndsOnceTheKernelConfirmsItsLoss) {
  OwnerSource source;
  source.Install();
  EXPECT_TRUE(source.publisher->baseline_accepted());
  source.Write(1U, "count", Int(3));
  source.Refuse(source.Frames().at(1)->request_id, "stale_generation", ErrorReason::program_bb_source_lost);
  ASSERT_EQ(source.Frames().size(), 3U);
  EXPECT_EQ(Member(RequestMembers(*source.Frames()[1]), "kind"), Text("update"));
  EXPECT_EQ(source.Sequences(), (std::vector<std::string>{"1", "2", "3"}));
  EXPECT_EQ(Member(RequestMembers(*source.Frames()[2]), "kind"), Text("lost"));
  EXPECT_EQ(source.Sent("stop_program_run").size(), 1U);
  EXPECT_TRUE(source.liveness.Refusal().has_value());  // fenced until the loss is confirmed
  source.Refuse(source.Frames()[2]->request_id, "stale_generation", ErrorReason::program_bb_source_lost);
  EXPECT_TRUE(source.publisher->fault().has_value());
  EXPECT_TRUE(source.publisher->loss_confirmed());
  EXPECT_FALSE(source.Status().fault.has_value());
  EXPECT_FALSE(source.liveness.Refusal().has_value());
  EXPECT_EQ(source.Sent("stop_program_run").size(), 1U);
}

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_a_contact_loss_without_a_refused_value_leaves_the_run_publishing:
// with no refused value nothing is fenced or stopped and the run keeps
// publishing.
TEST(BbkeyPublicationReference, AContactLossWithoutARefusedValueLeavesTheRunPublishing) {
  OwnerSource source;
  source.Install();
  EXPECT_FALSE(source.Status().fault.has_value());
  EXPECT_FALSE(source.liveness.Refusal().has_value());
  source.Write(1U, "count", Int(4));
  std::vector<std::pair<std::string, std::string>> frames;
  for (const auto *frame : source.Frames())
    frames.emplace_back(Member(RequestMembers(*frame), "kind").as_string(),
                        Member(RequestMembers(*frame), "message_sequence").as_string());
  EXPECT_EQ(frames, (std::vector<std::pair<std::string, std::string>>{{"baseline", "1"}, {"update", "2"}}));
  EXPECT_FALSE(source.publisher->fault().has_value());
  EXPECT_TRUE(source.Sent("stop_program_run").empty());
}

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_a_run_source_frame_reaches_the_host_before_the_next_run_request:
// a write's frame reaches the host before the run's next request.
TEST(BbkeyPublicationReference, ARunSourceFrameReachesTheHostBeforeTheNextRunRequest) {
  OwnerSource source;
  source.Install();
  source.Write(1U, "count", Int(1));
  // The run's next request (typed; the reference's motion `submit` is any
  // run request here: only its place on the wire is read).
  static const link::ClearOutsideChangeCommandIn kNext{"io", "test_signal", {}};
  OutgoingRequest next;
  next.frame = OutgoingRequest::L1{{}, {link::L1Request::io_clear_outside_change, &kNext}};
  const std::string next_command = Recorded(next, 0U).command;
  static_cast<void>(source.requests.Send(7U, next, *source.owner));
  std::vector<std::string> wire;
  for (const auto &request : source.engine.host.sent)
    wire.push_back(request.command == kPublicationArm ? Member(RequestMembers(request), "message_sequence").as_string()
                                                      : request.command);
  EXPECT_EQ(wire, (std::vector<std::string>{"1", "2", next_command}));
}

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_a_write_is_answered_once_the_host_answered_its_frame:
// an operator write commits at once (OD-406); its reply waits for the host's
// answer to its frame; an unpublished or unchanged write is answered at once.
TEST(BbkeyPublicationReference, AWriteIsAnsweredOnceTheHostAnsweredItsFrame) {
  OwnerSource source;
  source.Install();
  source.Write(1U, "count", Int(1));
  EXPECT_FALSE(source.progress.ended.contains(1U));
  EXPECT_EQ(std::get<CanonicalValue>(source.store->Read("count")), Int(1));
  ASSERT_EQ(source.Frames().size(), 2U);
  EXPECT_EQ(RequestRows(*source.Frames()[1]), (std::map<std::string, CanonicalValue>{{"count", Text("1")}}));
  source.Accept(source.Frames()[1]->request_id);
  ASSERT_TRUE(source.progress.ended.contains(1U));
  EXPECT_FALSE(source.progress.ended.at(1U).has_value());
  source.Write(2U, "speed", CanonicalValue(2.0));  // not published
  ASSERT_TRUE(source.progress.ended.contains(2U));
  EXPECT_FALSE(source.progress.ended.at(2U).has_value());
  source.Write(3U, "count", Int(1));  // unchanged
  ASSERT_TRUE(source.progress.ended.contains(3U));
  EXPECT_EQ(source.Frames().size(), 2U);
}

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_a_refused_write_is_answered_after_the_loss_and_its_containment:
// a refused write and the write after it are both answered once the loss
// is declared and the run is stopped; after the fault a write only commits.
TEST(BbkeyPublicationReference, ARefusedWriteIsAnsweredAfterTheLossAndItsContainment) {
  OwnerSource source({"count", "label"});
  source.Install();
  source.Write(1U, "count", Int(1));
  source.Write(2U, "label", Text("later"));
  ASSERT_EQ(source.Frames().size(), 3U);
  EXPECT_TRUE(source.progress.ended.empty());
  const std::uint64_t later = source.Frames()[2]->request_id;
  source.Refuse(source.Frames()[1]->request_id, "stale_generation", ErrorReason::program_bb_scope_stale);
  // The loss and the containment went out with the refused write's answer.
  EXPECT_EQ(source.Sequences().back(), "4");
  EXPECT_EQ(source.Sent("stop_program_run").size(), 1U);
  EXPECT_TRUE(source.publisher->fault().has_value());
  source.Accept(later);
  ASSERT_TRUE(source.progress.ended.contains(1U));
  ASSERT_TRUE(source.progress.ended.contains(2U));
  EXPECT_FALSE(source.progress.ended.at(1U).has_value());
  EXPECT_FALSE(source.progress.ended.at(2U).has_value());
  const std::size_t frames = source.Frames().size();
  source.Write(3U, "count", Int(3));  // after the fault a write only commits
  EXPECT_EQ(source.Frames().size(), frames);
  ASSERT_TRUE(source.progress.ended.contains(3U));
  EXPECT_EQ(std::get<CanonicalValue>(source.store->Read("count")), Int(3));
}

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_dropped_frames_are_answered_without_a_send:
// a write whose frame the source can no longer take (behind a baseline
// answered not ready; of a retired source) is answered, and no fault and
// nothing more is sent for it. (The engine sends a frame at capture, behind
// the baseline in flight; the host's answer to it is recorded only.)
TEST(BbkeyPublicationReference, DroppedFramesAreAnsweredWithoutASend) {
  {
    OwnerSource source;
    source.Write(1U, "count", Int(4));  // behind the baseline in flight
    EXPECT_FALSE(source.progress.ended.contains(1U));
    const auto frames = source.Frames();
    ASSERT_EQ(frames.size(), 2U);
    const std::uint64_t behind = frames[1]->request_id;
    source.Refuse(frames[0]->request_id, std::string(codes::kBbSourceNotReady));
    source.Refuse(behind, "bb_sequence_gap");
    ASSERT_TRUE(source.progress.ended.contains(1U));
    EXPECT_FALSE(source.progress.ended.at(1U).has_value());
    EXPECT_EQ(source.Frames().size(), 2U);
    EXPECT_FALSE(source.publisher->fault().has_value());
    EXPECT_TRUE(source.Sent("stop_program_run").empty());
  }
  {
    OwnerSource source;
    source.Install();
    source.Write(1U, "count", Int(5));
    source.publisher->Retire();
    source.Accept(source.Frames().at(1)->request_id);
    ASSERT_TRUE(source.progress.ended.contains(1U));
    source.Write(2U, "count", Int(6));  // the retired source sends nothing
    ASSERT_TRUE(source.progress.ended.contains(2U));
    EXPECT_FALSE(source.progress.ended.at(2U).has_value());
    EXPECT_EQ(source.Frames().size(), 2U);
  }
}

// ---------------------------------------------------------------------------
// The liveness latch.
// ---------------------------------------------------------------------------

/// A P3 frame (`message`) handed to `liveness`; the verified reply frame (its
/// bytes kept in `reply`), or null when none.
[[nodiscard]] const link::P3Frame *SendP3(EngineLiveness &liveness, const link::P3Message type, const void *message,
                                          std::string &reply) {
  namespace catalog = link::catalog;
  link::Encoder encoder(catalog::kP3FrameRequestBytes, catalog::kP3FrameRequestOffsets, false);
  link::P3FrameIn root;
  root.schema_version = catalog::kP3FrameSchemaVersion;
  root.message = {type, message};
  encoder.Begin();
  const auto bytes = encoder.Finish(link::Encode(encoder, root), link::P3FrameIdentifier());
  auto answered = liveness.Handle(std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size()));
  if (!answered.has_value())
    return nullptr;
  reply = std::move(*answered);
  const auto *data = reinterpret_cast<const std::uint8_t *>(reply.data());
  flatbuffers::Verifier::Options options;
  options.max_depth = catalog::kP3FrameVerifierMaxDepth;
  options.max_tables = catalog::kP3FrameVerifierMaxTables;
  flatbuffers::Verifier verifier(data, reply.size(), options);
  EXPECT_TRUE(link::VerifyP3FrameBuffer(verifier));
  return link::GetP3Frame(data);
}

/// The Manager's heartbeat `sequence` (manager_daemon.cpp EncodeP3); its
/// acknowledgement, or null.
[[nodiscard]] const link::P3HeartbeatAck *Heartbeat(EngineLiveness &liveness, const std::uint64_t sequence,
                                                     std::string &reply) {
  const std::string active = "sha256:" + std::string(64U, 'a');
  const std::string digest = "sha256:" + std::string(64U, 'b');
  const std::string required = "sha256:" + std::string(64U, 'c');
  link::P3HeartbeatIn heartbeat;
  heartbeat.active_bundle_id = active;
  heartbeat.cell_id = "cell";
  heartbeat.heartbeat_sequence = sequence;
  heartbeat.manager_runtime_unit_id = "component-manager.cell";
  heartbeat.receiver_runtime_epoch = kStart;
  heartbeat.receiver_runtime_unit_id = "program-runner";
  heartbeat.reconciliation_digest = digest;
  heartbeat.required_runtime_set_digest = required;
  heartbeat.runtime_policy_id = link::P3PolicyId::manager_presence_v1;
  heartbeat.runtime_policy_revision = link::P3PolicyRevision::r1;
  const link::P3Frame *frame = SendP3(liveness, link::P3Message::heartbeat, &heartbeat, reply);
  return frame == nullptr ? nullptr : frame->message_as_heartbeat_ack();
}

struct Receiver {
  Receiver() : liveness(LivenessIdentity{"cell", "program-runner", std::string(kStart)}, progress, log, true) {}
  LoopProgress progress;
  RecordingLog log;
  EngineLiveness liveness;
};

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_reconciliation_and_later_heartbeats_never_clear_the_latch:
// once a publication fault is latched, neither a probe nor later
// heartbeats clear it: each answer carries the same fault and reference and
// commands stay fenced; a second fault is not latched over it.
TEST(BbkeyPublicationReference, ReconciliationAndLaterHeartbeatsNeverClearTheLatch) {
  Receiver receiver;
  std::string reply;
  ASSERT_NE(Heartbeat(receiver.liveness, 1U, reply), nullptr);
  link::P3ProbeIn probe;
  probe.cell_id = "cell";
  const link::P3Frame *probed = SendP3(receiver.liveness, link::P3Message::probe, &probe, reply);
  ASSERT_NE(probed, nullptr);
  EXPECT_NE(probed->message_as_probe_ack(), nullptr);
  const link::P3HeartbeatAck *healthy = Heartbeat(receiver.liveness, 2U, reply);
  ASSERT_NE(healthy, nullptr);
  EXPECT_EQ(healthy->runner_fault(), nullptr);
  const TypedError latched =
      TypedError::Make(codes::kProgramBbkeyPublicationFailed, std::nullopt, {.producer = "program_engine"});
  const auto reference = receiver.liveness.LatchPublicationFault(latched);
  ASSERT_TRUE(reference.has_value());
  for (std::uint64_t sequence = 3U; sequence < 6U; ++sequence) {
    const link::P3HeartbeatAck *ack = Heartbeat(receiver.liveness, sequence, reply);
    ASSERT_NE(ack, nullptr);
    const link::P3RunnerFault *fault = ack->runner_fault();
    ASSERT_NE(fault, nullptr);
    EXPECT_EQ(link::EnumNameP3RunnerFaultCode(fault->code()), kPublicationFaultCode);
    ASSERT_NE(fault->cause(), nullptr);
    EXPECT_EQ(fault->cause()->code()->string_view(), codes::kProgramBbkeyPublicationFailed);
    EXPECT_NE(fault->details(), nullptr);  // always `{}` (P3FaultDetails has no members)
    EXPECT_TRUE(ack->command_fenced());
    ASSERT_NE(ack->fault_reference(), nullptr);
    EXPECT_EQ(ack->fault_reference()->str(), *reference);
  }
  EXPECT_TRUE(receiver.liveness.Refusal().has_value());
  EXPECT_FALSE(receiver.liveness.LatchPublicationFault(latched).has_value());
  EXPECT_TRUE(receiver.liveness.Refusal().has_value());
}

// ---------------------------------------------------------------------------
// A node's own write and a node ended after its send.
// ---------------------------------------------------------------------------

/// A Rig whose store publishes `published`, its baseline accepted.
struct PublishingRig {
  explicit PublishingRig(std::vector<KeyDeclaration> keys, const std::set<std::string, std::less<>> &published)
      : rig(std::move(keys)), publisher(RunScope(), 1U, &faults) {
    EXPECT_FALSE(rig.store->Subscribe(published, publisher).has_value());
    std::vector<PublicationFrame> next;
    EXPECT_EQ(publisher.OnResult(rig.frames.frames.at(0), AcceptedValue(), next),
              FrameOutcome::kAccepted);
  }
  Rig rig;
  RecordingFaults faults;
  ValuePublisher publisher;
};

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_a_stop_after_the_write_ends_the_node_with_its_real_result:
// a Set value ended (Forced Program End) after its frame was sent waits for
// the host's answer and ends with its real result: the value is published
// and written.
TEST(BbkeyPublicationReference, AStopAfterTheWriteEndsTheNodeWithItsRealResult) {
  PublishingRig publishing({Key("count", "int64", KeyAccess::kReadWrite, Int(0))}, {"count"});
  Rig &rig = publishing.rig;
  auto action = rig.Make("logic.set_value", {{"key", Text("count")}, {"value", Int(7)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "publish_program_bbkeys");
  const EndResult ended = action->End(context);
  EXPECT_FALSE(ended.ended());  // the sent frame completes by itself
  const auto &rows = Member(RequestMembers(context.Last()), "values").as_array();
  ASSERT_EQ(rows.size(), 1U);
  EXPECT_EQ(Member(rows[0].as_object(), "value"), Text("7"));
  EXPECT_TRUE(JudgeAct(*action, context, ResultOf(context, context.LastRef(), PublicationReply(context.Last()))).succeeded());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("count")), Int(7));
  EXPECT_EQ(context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_an_invocation_stopped_after_its_send_writes_its_output:
// a read ended after its request was sent completes: its answer's output is
// published and written, and the node ends with success. (The reference
// also read the key before its frame was answered; D23 writes it only once
// the host answered the frame, so that check sits after the answer.)
TEST(BbkeyPublicationReference, AnInvocationStoppedAfterItsSendWritesItsOutput) {
  PublishingRig publishing({Key("seen", "bool")}, {"seen"});
  Rig &rig = publishing.rig;
  const CanonicalValue signal = Obj({{"component_id", Text("plc")}, {"signal_name", Text("di1")}});
  auto action = rig.Make("io.get_input", {{"signal", signal}, {"output_key", Text("seen")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  const RequestRef read = context.LastRef();
  // The host's observation echoes the query (production_ports.py checks the
  // echo) and carries the value.
  Object observation;
  for (const auto &[name, member] : Member(context.Last().members, "query").as_object())
    observation.emplace_back(name, name == "schema_version" ? Text("manyforge.target_observation.v3") : member);
  observation.emplace_back("value", Obj({{"value", Flag(true)}, {"quality", Text("fresh")}}));
  EXPECT_FALSE(action->End(context).ended());  // the read is sent: it completes
  const LeafStep answered =
      JudgeAct(*action, context, CompleteResultOf(context, read, {{"target_observation", CanonicalValue(std::move(observation))}}));
  ASSERT_TRUE(answered.running());  // its output is on its way to the host
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "publish_program_bbkeys");
  const auto &rows = Member(RequestMembers(context.Last()), "values").as_array();
  ASSERT_EQ(rows.size(), 1U);
  EXPECT_EQ(Member(rows[0].as_object(), "value"), Flag(true));
  EXPECT_TRUE(JudgeAct(*action, context, ResultOf(context, context.LastRef(), PublicationReply(context.Last()))).succeeded());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("seen")), Flag(true));
}

}  // namespace
}  // namespace manyforge::program_engine::test
