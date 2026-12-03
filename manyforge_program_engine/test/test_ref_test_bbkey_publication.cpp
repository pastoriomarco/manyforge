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

#include "manyforge_program_engine/engine_liveness.hpp"
#include "manyforge_program_engine/json_text.hpp"
#include "manyforge_program_engine/run_owner.hpp"
#include "manyforge_program_engine/value_publication.hpp"
#include "manyforge_program_engine/value_store.hpp"

#include <manyforge_content_identity/content_identity.hpp>

#include <limits>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

const std::string kLossSequence = std::to_string(std::numeric_limits<std::uint64_t>::max());
const std::string kBeforeLossSequence =
    std::to_string(std::numeric_limits<std::uint64_t>::max() - 1U);

/// The reference's keys (`_program`): count, door_open, label, speed.
std::vector<KeyDeclaration> ReferenceKeys() {
  return {Key("count", "int64", KeyAccess::kReadWrite, Int(0)),
          Key("door_open", "bool", KeyAccess::kReadWrite, CanonicalValue(false)),
          Key("label", "string"),
          Key("speed", "float64", KeyAccess::kReadWrite, CanonicalValue(0.5))};
}

const std::set<std::string, std::less<>> kAllKeys{"count", "door_open", "label", "speed"};

Object AcceptedValue(const std::string &epoch = "source-1", const std::string &status = "accepted",
                     std::optional<CanonicalValue> accepted_sequence = std::nullopt) {
  Object value{{"source_epoch", Text(epoch)}, {"status", Text(status)}};
  // The host names an accepted frame's sequence and none for a superseded one.
  if (!accepted_sequence.has_value())
    accepted_sequence = status == "accepted" ? Text("1") : CanonicalValue();
  value.emplace_back("accepted_sequence", std::move(*accepted_sequence));
  return value;
}

el::Result ResultWith(Object value) {
  el::Result result;
  result.outcome = std::move(value);
  return result;
}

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
    EXPECT_EQ(publisher.OnResult(frames.frames.at(0), ResultWith(AcceptedValue()), next),
              FrameOutcome::kAccepted);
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
        liveness(LivenessIdentity{"cell", "program-runner", "3f9a00000000002a"}, surface, loop_progress,
                 liveness_log, false) {
    RunOwnerSetup setup;
    setup.program_run_id = 7U;
    setup.fault_latch = &liveness;
    owner = std::make_unique<RunOwner>(std::move(setup), requests, progress, sink);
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

  [[nodiscard]] std::vector<const el::Request *> Sent(const std::string &command) const {
    std::vector<const el::Request *> found;
    for (const auto &request : engine.host.sent)
      if (request.command == command)
        found.push_back(&request);
    return found;
  }
  [[nodiscard]] std::vector<const el::Request *> Frames() const {
    return Sent(std::string(kPublicationCommand));
  }
  /// message_sequence of every frame sent, in send order.
  [[nodiscard]] std::vector<std::string> Sequences() const {
    std::vector<std::string> sequences;
    for (const auto *frame : Frames())
      sequences.push_back(Member(Member(frame->members, "request").as_object(), "message_sequence").as_string());
    return sequences;
  }
  void Answer(const std::uint64_t request, Object value) {
    el::Result result;
    result.seq = ++engine.seq;
    result.request_id = request;
    result.outcome = std::move(value);
    engine.inbox.PostFrame(LinkId::kExecutionHost, result);
    engine.Settle();
  }
  void Refuse(const std::uint64_t request, const std::string &code, const std::string &reason = {}) {
    el::Result result;
    result.seq = ++engine.seq;
    result.request_id = request;
    el::LinkError error{code, "refused", {}, "kernel"};
    if (!reason.empty())
      error.details = {{"reason", Text(reason)}};
    result.outcome = std::move(error);
    engine.inbox.PostFrame(LinkId::kExecutionHost, result);
    engine.Settle();
  }
  void Install() {
    Answer(Frames().at(0)->request_id, AcceptedValue());
    EXPECT_EQ(publisher->state(), PublisherState::kInstalled);
  }
  /// An operator's runtime write, applied as at the run's next tick.
  void Write(const std::uint64_t row, const std::string &key, CanonicalValue value) {
    owner->Post(RunCommand{row, "write_runtime_blackboard", {{"key", Text(key)}, {"value", std::move(value)}}});
    owner->OnTickStart();
    engine.Settle();
  }
  [[nodiscard]] CanonicalValue LivenessStatus() const { return CanonicalValue(liveness.Status()); }

  Engine engine;
  LoopOwnerRequests requests;
  Progress progress;
  StateSink sink;
  SurfaceState surface;
  LoopProgress loop_progress;
  RecordingLog liveness_log;
  EngineLiveness liveness;
  std::unique_ptr<RunOwner> owner;
  std::unique_ptr<ValuePublisher> publisher;
  std::unique_ptr<ValueStore> store;
};

[[nodiscard]] std::map<std::string, CanonicalValue> RequestRows(const el::Request &request) {
  std::map<std::string, CanonicalValue> rows;
  for (const auto &row : Member(Member(request.members, "request").as_object(), "values").as_array())
    rows[Member(row.as_object(), "name").as_string()] = Member(row.as_object(), "value");
  return rows;
}

const CanonicalValue &At(const CanonicalValue &value, const std::string_view name) {
  const CanonicalValue *member = value.find_object_member(name);
  if (member == nullptr)
    throw std::out_of_range(std::string(name));
  return *member;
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
  EXPECT_EQ(Member(source.frames.frames[0].request.members, "kind"), Text("baseline"));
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
  EXPECT_EQ(Member(baseline.request.members, "kind"), Text("baseline"));
  EXPECT_EQ(Sequence(baseline), "1");
  EXPECT_EQ(Rows(baseline), (std::map<std::string, CanonicalValue>{{"count", Text("4")},
                                                                    {"door_open", CanonicalValue(true)}}));
  EXPECT_EQ(source.publisher.OnResult(baseline, ResultWith(AcceptedValue()), next), FrameOutcome::kAccepted);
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
                                      ResultWith(AcceptedValue("source-1", "accepted", Text("9"))), next),
            FrameOutcome::kAccepted);
  source.Write("count", Int(1));
  ASSERT_EQ(source.frames.frames.size(), 2U);
  EXPECT_EQ(source.publisher.OnResult(source.frames.frames[1],
                                      ResultWith(AcceptedValue("source-1", "accepted", Text("9"))), next),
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
                                      Refused("stale_generation", "program_bb_scope_stale"), next),
            FrameOutcome::kLost);
  ASSERT_EQ(source.faults.faults.size(), 1U);
  EXPECT_EQ(source.faults.faults[0].second.code, codes::kProgramBbkeyPublicationFailed);
  EXPECT_NE(source.faults.faults[0].second.message.find("code=stale_generation reason=program_bb_scope_stale"),
            std::string::npos);
  // An unknown answer of the current source latches the same way.
  Source other;
  other.Subscribe({"count"});
  EXPECT_EQ(other.publisher.OnUnknown(other.frames.frames.at(0), "execution_engine_connection_lost", next),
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
  EXPECT_EQ(Member(source.frames.frames[0].request.members, "kind"), Text("baseline"));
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
  const PublicationFrame &frame = source.frames.frames[1];
  EXPECT_EQ(frame.request.element, (Object{{"kind", Text("values")}}));
  EXPECT_EQ(frame.request.command, "publish_program_bbkeys");
  std::set<std::string> members;
  for (const auto &[name, value] : frame.request.members) {
    static_cast<void>(value);
    members.insert(name);
  }
  EXPECT_EQ(members, (std::set<std::string>{"schema_version", "claim_generation", "program_run_id",
                                            "program_binding_id", "active_publication_generation",
                                            "cycle_generation", "kind", "message_sequence",
                                            "previous_sequence", "values"}));
  EXPECT_EQ(Member(frame.request.members, "schema_version"), Text("manyforge.program_bbkey_publication.v2"));
  EXPECT_EQ(Member(frame.request.members, "kind"), Text("update"));
  EXPECT_EQ(Member(frame.request.members, "message_sequence"), Text("2"));
  EXPECT_EQ(Member(frame.request.members, "previous_sequence"), Text("1"));
  const auto &row = Member(frame.request.members, "values").as_array().at(0).as_object();
  EXPECT_EQ(Member(row, "name"), Text("count"));
  EXPECT_EQ(Member(row, "value_type"), Text("int64"));
  EXPECT_EQ(Member(row, "value"), Text("-4"));

  // A reply that does not say `accepted` is no acknowledgement.
  for (const Object &bad : {Object{{"source_epoch", Text("source-1")}},
                            AcceptedValue("source-1", "queued")}) {
    Source each;
    each.Subscribe({"count"});
    std::vector<PublicationFrame> next;
    EXPECT_EQ(each.publisher.OnResult(each.frames.frames.at(0), ResultWith(bad), next), FrameOutcome::kLost);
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
    EXPECT_NE(each.faults.faults[0].second.message.find("code=bb_source_not_ready"), std::string::npos);
  }
  // Superseded with no sequence: the replacement is installed, no fault.
  {
    Source each;
    each.Subscribe({"count"});
    std::vector<PublicationFrame> next;
    EXPECT_EQ(each.publisher.OnResult(each.frames.frames.at(0),
                                      ResultWith(AcceptedValue("source-2", "superseded", CanonicalValue())), next),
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
                                      ResultWith(AcceptedValue("source-1", "accepted", CanonicalValue())), next),
              FrameOutcome::kLost);
  }
  {
    Source each;
    each.Subscribe({"count"});
    std::vector<PublicationFrame> next;
    EXPECT_EQ(each.publisher.OnResult(each.frames.frames.at(0),
                                      ResultWith(AcceptedValue("source-2", "superseded", Text("2"))), next),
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
  for (std::size_t i = 0U; i < source.frames.frames.size(); ++i) {
    EXPECT_EQ(Sequence(source.frames.frames[i]), std::to_string(i + 1U));
    EXPECT_EQ(Member(source.frames.frames[i].request.members, "previous_sequence"), Text(std::to_string(i)));
  }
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
  source.Refuse(source.Frames()[1]->request_id, "execution_owner_unavailable");
  std::vector<std::pair<std::string, std::string>> sequences;
  for (const auto *frame : source.Frames())
    sequences.emplace_back(Member(Member(frame->members, "request").as_object(), "message_sequence").as_string(),
                           Member(Member(frame->members, "request").as_object(), "previous_sequence").as_string());
  EXPECT_EQ(sequences, (std::vector<std::pair<std::string, std::string>>{
                           {"1", "0"}, {"2", "1"}, {kLossSequence, kBeforeLossSequence}}));
  ASSERT_TRUE(source.publisher->fault().has_value());
  EXPECT_FALSE(source.publisher->loss_confirmed());
  source.Write(2U, "count", Int(2));
  EXPECT_EQ(source.Frames().size(), 3U);  // nothing is sent after the fault
  // The run's Program Stop, once, and the fault fencing every command.
  const auto stops = source.Sent("stop_program_run");
  ASSERT_EQ(stops.size(), 1U);
  // Today's members {request_context, program_run_id}; the reason stays local.
  EXPECT_TRUE(Member(Member(stops[0]->members, "request").as_object(), "request_context").is_object());
  const auto refusal = source.liveness.Refusal();
  ASSERT_TRUE(refusal.has_value());
  EXPECT_EQ(refusal->code, codes::kProgramBbkeyPublicationFailed);
  const CanonicalValue status = source.LivenessStatus();
  EXPECT_EQ(At(At(status, "runner_fault"), "code"), Text(std::string(codes::kProgramBbkeyPublicationFailed)));
  EXPECT_EQ(At(At(status, "runner_fault"), "details"), CanonicalValue(Object{}));
  EXPECT_EQ(At(status, "command_fenced"), CanonicalValue(true));
  EXPECT_EQ(At(status, "fault_reference"),
            Text(content_identity::sha256_digest(content_identity::canonical_json(At(status, "runner_fault")))));
}

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_refused_run_publication_still_stops_the_run_and_fences:
// a refused baseline of a run's source stops the run and fences the engine
// with the publication fault, naming the host's reason.
TEST(BbkeyPublicationReference, RefusedRunPublicationStillStopsTheRunAndFences) {
  OwnerSource source;
  source.Refuse(source.Frames().at(0)->request_id, "stale_generation", "program_bb_sequence_stale");
  EXPECT_EQ(source.Sent("stop_program_run").size(), 1U);
  EXPECT_TRUE(source.publisher->fault().has_value());
  const CanonicalValue status = source.LivenessStatus();
  EXPECT_EQ(At(At(status, "runner_fault"), "code"), Text(std::string(codes::kProgramBbkeyPublicationFailed)));
  EXPECT_NE(At(At(status, "runner_fault"), "message").as_string().find("program_bb_sequence_stale"),
            std::string::npos);
  EXPECT_EQ(At(status, "command_fenced"), CanonicalValue(true));
  ASSERT_TRUE(source.liveness.Refusal().has_value());
  EXPECT_EQ(source.liveness.Refusal()->code, codes::kProgramBbkeyPublicationFailed);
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
  source.Refuse(source.Frames().at(1)->request_id, "stale_generation", std::string(kSequenceGapReason));
  ASSERT_EQ(source.Frames().size(), 3U);
  EXPECT_EQ(Member(Member(source.Frames()[1]->members, "request").as_object(), "kind"), Text("update"));
  EXPECT_EQ(source.Sequences(), (std::vector<std::string>{"1", "2", kLossSequence}));
  EXPECT_EQ(source.Sent("stop_program_run").size(), 1U);
  EXPECT_TRUE(source.liveness.Refusal().has_value());  // fenced until the loss is confirmed
  source.Refuse(source.Frames()[2]->request_id, "stale_generation", std::string(kSequenceGapReason));
  EXPECT_TRUE(source.publisher->fault().has_value());
  EXPECT_TRUE(source.publisher->loss_confirmed());
  const CanonicalValue status = source.LivenessStatus();
  EXPECT_TRUE(At(status, "runner_fault").is_null());
  EXPECT_FALSE(source.liveness.Refusal().has_value());
  EXPECT_EQ(source.Sent("stop_program_run").size(), 1U);
}

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_a_contact_loss_without_a_refused_value_leaves_the_run_publishing:
// with no refused value nothing is fenced or stopped and the run keeps
// publishing.
TEST(BbkeyPublicationReference, AContactLossWithoutARefusedValueLeavesTheRunPublishing) {
  OwnerSource source;
  source.Install();
  EXPECT_TRUE(At(source.LivenessStatus(), "runner_fault").is_null());
  EXPECT_FALSE(source.liveness.Refusal().has_value());
  source.Write(1U, "count", Int(4));
  std::vector<std::pair<std::string, std::string>> frames;
  for (const auto *frame : source.Frames())
    frames.emplace_back(Member(Member(frame->members, "request").as_object(), "kind").as_string(),
                        Member(Member(frame->members, "request").as_object(), "message_sequence").as_string());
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
  static_cast<void>(source.requests.Send(7U, LinkId::kExecutionHost,
                                         OutgoingRequest{{{"kind", Text("motion")}}, "submit", {}, false},
                                         *source.owner));
  std::vector<std::string> wire;
  for (const auto &request : source.engine.host.sent)
    wire.push_back(request.command == kPublicationCommand
                       ? Member(Member(request.members, "request").as_object(), "message_sequence").as_string()
                       : request.command);
  EXPECT_EQ(wire, (std::vector<std::string>{"1", "2", "submit"}));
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
  source.Answer(source.Frames()[1]->request_id, AcceptedValue());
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
  source.Refuse(source.Frames()[1]->request_id, "stale_generation", "program_bb_scope_stale");
  // The loss and the containment went out with the refused write's answer.
  EXPECT_EQ(source.Sequences().back(), kLossSequence);
  EXPECT_EQ(source.Sent("stop_program_run").size(), 1U);
  EXPECT_TRUE(source.publisher->fault().has_value());
  source.Answer(later, AcceptedValue());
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
    source.Answer(source.Frames().at(1)->request_id, AcceptedValue());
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

/// An idle publication (test_engine_liveness.cpp `Frame({})`): the Kernel
/// cycle facts and the flat frame of the same facts.
std::shared_ptr<const CycleFrame> CycleFrameValue() {
  Object base{{"cycle_generation", Num(7)},
              {"state", Text("idle_after_reset")},
              {"program_run_id", CanonicalValue()},
              {"cycle_claim_generation", CanonicalValue()},
              {"terminal_or_settlement_reference", CanonicalValue()},
              {"accepted_reset", CanonicalValue()}};
  Object frame;
  for (const auto &[name, value] : base)
    if (name != "accepted_reset")
      frame.emplace_back(name, value);
  frame.emplace_back("run", CanonicalValue());
  return std::make_shared<const CycleFrame>(CycleFrame{CanonicalValue(std::move(frame)), std::move(base)});
}

struct Receiver {
  Receiver()
      : liveness(LivenessIdentity{"cell", "program-runner", "3f9a00000000002a"}, state, progress, log, true) {
    state.SetFrame(CycleFrameValue());
  }
  CanonicalValue Send(const CanonicalValue &packet) {
    const auto reply = liveness.Handle(content_identity::canonical_json(packet));
    if (!reply.has_value())
      return CanonicalValue();
    auto parsed = json_text::Parse(*reply, 16U * 1024U);
    return std::get<CanonicalValue>(parsed);
  }
  SurfaceState state;
  LoopProgress progress;
  RecordingLog log;
  EngineLiveness liveness;
};

CanonicalValue Heartbeat(const double sequence) {
  return CanonicalValue(Object{
      {"active_bundle_id", Text("sha256:" + std::string(64U, 'a'))},
      {"api_version", Text(std::string(kLivenessApiVersion))},
      {"cell_id", Text("cell")},
      {"heartbeat_sequence", Num(sequence)},
      {"kind", Text("heartbeat")},
      {"manager_runtime_unit_id", Text("component-manager.cell")},
      {"receiver_runtime_epoch", Text("3f9a00000000002a")},
      {"receiver_runtime_unit_id", Text("program-runner")},
      {"reconciliation_digest", Text("sha256:" + std::string(64U, 'b'))},
      {"required_runtime_set_digest", Text("sha256:" + std::string(64U, 'c'))},
      {"runtime_policy_id", Text(std::string(kLivenessPolicyId))},
      {"runtime_policy_revision", Text(std::string(kLivenessPolicyRevision))},
  });
}

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_reconciliation_and_later_heartbeats_never_clear_the_latch:
// once a publication fault is latched, neither a probe nor later
// heartbeats clear it: each answer carries the same fault and reference and
// commands stay fenced; a second fault is not latched over it.
TEST(BbkeyPublicationReference, ReconciliationAndLaterHeartbeatsNeverClearTheLatch) {
  Receiver receiver;
  ASSERT_FALSE(receiver.Send(Heartbeat(1)).is_null());
  const CanonicalValue probe = receiver.Send(CanonicalValue(Object{
      {"api_version", Text(std::string(kLivenessApiVersion))}, {"cell_id", Text("cell")}, {"kind", Text("probe")}}));
  EXPECT_FALSE(probe.is_null());
  const CanonicalValue healthy = receiver.Send(Heartbeat(2));
  EXPECT_TRUE(At(healthy, "runner_fault").is_null());
  const auto reference = receiver.liveness.LatchPublicationFault("lost");
  ASSERT_TRUE(reference.has_value());
  for (int sequence = 3; sequence < 6; ++sequence) {
    const CanonicalValue ack = receiver.Send(Heartbeat(sequence));
    const CanonicalValue &fault = At(ack, "runner_fault");
    EXPECT_EQ(At(fault, "code"), Text(std::string(codes::kProgramBbkeyPublicationFailed)));
    EXPECT_EQ(At(fault, "message"), Text("lost"));
    EXPECT_EQ(At(fault, "details"), CanonicalValue(Object{}));
    EXPECT_EQ(At(ack, "command_fenced"), CanonicalValue(true));
    EXPECT_EQ(At(ack, "fault_reference"), Text(*reference));
  }
  EXPECT_TRUE(receiver.liveness.Refusal().has_value());
  EXPECT_FALSE(receiver.liveness.LatchPublicationFault("other").has_value());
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
    EXPECT_EQ(publisher.OnResult(rig.frames.frames.at(0), ResultWith(AcceptedValue()), next),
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
  const auto &rows = Member(Member(context.Last().members, "request").as_object(), "values").as_array();
  ASSERT_EQ(rows.size(), 1U);
  EXPECT_EQ(Member(rows[0].as_object(), "value"), Text("7"));
  EXPECT_TRUE(action->Resume(context, ResultOf(context.LastRef(), AcceptedValue())).succeeded());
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
      action->Resume(context, ResultOf(read, {{"target_observation", CanonicalValue(std::move(observation))}}));
  ASSERT_TRUE(answered.running());  // its output is on its way to the host
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "publish_program_bbkeys");
  const auto &rows = Member(Member(context.Last().members, "request").as_object(), "values").as_array();
  ASSERT_EQ(rows.size(), 1U);
  EXPECT_EQ(Member(rows[0].as_object(), "value"), Flag(true));
  EXPECT_TRUE(action->Resume(context, ResultOf(context.LastRef(), AcceptedValue())).succeeded());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("seen")), Flag(true));
}

}  // namespace
}  // namespace manyforge::program_engine::test
