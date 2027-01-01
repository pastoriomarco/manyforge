// The execution host's pushed facts on L1, typed (S1.6; engine-receiver
// contract §4, D17, D8; model E6, E11, E12, §2.8; OD-470 (ax), (bp) 145).
// Ordering R1, R3, R4, R7 on one connection; subjects declared before their
// first Publish; "ordered" facts encoded with their placeholders.
//
// Two rigs:
// - FactsTest: a fake source (DTOs the test changes) and a recording sink
//   standing in for the link; iterations run on the test thread (RunOnce),
//   so no wait, sleep or clock. OD-456: facts are read only where a source
//   marked its kind; the test marks what it changed (`Changed`).
// - RingTest: the same publisher against a real EngineLinkReceiver and a
//   SEQPACKET engine end (as test_engine_link_receiver.cpp): the engine end
//   holds the writer inside one large frame, so what is published meanwhile
//   waits in the link's queue and is delivered in one pass.
#include "execution_host_engine_facts.hpp"
#include "execution_host_typed_values.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/l1_encode.generated.hpp>
#include <manyforge_link_schema/l1_values_encode.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/engine_link.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>
#include <manyforge_private_stream/packet_framing.hpp>
#include <manyforge_private_stream/private_stream_server.hpp>

#include <gtest/gtest.h>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend::host_detail::engine_facts {
namespace {

namespace el = manyforge::engine_link;
namespace ps = manyforge::private_stream;
namespace cat = manyforge::link::catalog;

TEST(ComponentModelFacts, EndedLoadIsIndependentOfLifecycleAndAbsentOnFreshLaunch) {
  typed_values::ComponentModelFacts facts;
  auto &arm = facts.component_states.emplace_back();
  arm.component_id = "arm";
  arm.lifecycle = core::ComponentLifecycle::kOffline;
  const auto fresh = arm;
  arm.launch_restart_required = true;
  EXPECT_NE(fresh, arm);
  facts.component_states.push_back(fresh);
  flatbuffers::FlatBufferBuilder builder;
  const auto offsets = typed_values::WriteComponentModel(builder, facts);
  const auto *states = flatbuffers::GetTemporaryPointer(builder, offsets.component_states);
  ASSERT_EQ(states->size(), 2U);
  EXPECT_TRUE(states->Get(0)->launch_restart_required().value_or(false));
  EXPECT_FALSE(states->Get(1)->launch_restart_required().has_value());
}

// --- frames -------------------------------------------------------------------

std::string Bytes(const flatbuffers::FlatBufferBuilder &fbb) {
  return {reinterpret_cast<const char *>(fbb.GetBufferPointer()), fbb.GetSize()};
}

/// An element's encoded `accepted` (no value: the publisher reads only the
/// message type).
std::string AcceptedFrame(const std::uint64_t request_id) {
  flatbuffers::FlatBufferBuilder fbb;
  const auto accepted = link::CreateL1AcceptedFrame(fbb, request_id);
  fbb.Finish(link::CreateL1Frame(fbb, link::L1Message::accepted, accepted.Union()), link::L1FrameIdentifier());
  return Bytes(fbb);
}

/// A plan request's F9 `job` fact in `state` ("queued": a frame slot each).
std::string JobFactFrame(const std::uint64_t request_id, const link::PlanningJobState state) {
  const link::RequestSubjectIn subject{request_id};
  link::JobValueIn value;
  value.state = state;
  const link::JobFactIn fact{&subject, &value};
  link::L1FactFrameIn frame;
  frame.fact = {L1Fact::job, &fact};
  link::L1FrameIn root;
  root.message = {link::L1Message::fact, &frame};
  link::Encoder encoder(64U * 1024U, 1024U, false);
  encoder.Begin();
  const auto bytes = encoder.Finish(link::Encode(encoder, root), link::L1FrameIdentifier());
  EXPECT_FALSE(bytes.empty());
  return std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

/// An element's encoded `result` (the publisher reads its request id).
std::string ResultFrame(const std::uint64_t request_id) {
  flatbuffers::FlatBufferBuilder fbb;
  const auto result = link::CreateL1ResultFrame(fbb, request_id);
  fbb.Finish(link::CreateL1Frame(fbb, link::L1Message::result, result.Union()), link::L1FrameIdentifier());
  return Bytes(fbb);
}

std::string MotionResultFrame(const std::uint64_t request_id, const link::L1Result type,
                              const link::MotionOutcome outcome,
                              const std::optional<link::MotionEndedBy> ended_by = std::nullopt) {
  flatbuffers::FlatBufferBuilder fbb;
  link::SubmitResultBuilder value(fbb);
  value.add_outcome(outcome);
  if (ended_by) value.add_ended_by(*ended_by);
  const auto result = link::CreateL1ResultFrame(fbb, request_id, type, value.Finish().Union());
  fbb.Finish(link::CreateL1Frame(fbb, link::L1Message::result, result.Union()), link::L1FrameIdentifier());
  return Bytes(fbb);
}

/// `run_current_facts` members naming `subjects`: rules by id, grippers by
/// (component, target), active TCPs by component.
struct Subjects {
  std::vector<std::string> rules;
  std::vector<std::pair<std::string, std::string>> grippers;
  std::vector<std::string> active_tcp;
};

std::string MembersOf(const Subjects &subjects) {
  flatbuffers::FlatBufferBuilder fbb;
  std::vector<flatbuffers::Offset<link::CurrentFactSubjectRow>> rows;
  for (const auto &rule : subjects.rules)
    rows.push_back(link::CreateCurrentFactSubjectRow(fbb, link::CurrentFactSubject::rule_state,
                                                     link::CreateRuleStateSubjectDirect(fbb, rule.c_str()).Union()));
  for (const auto &[component, target] : subjects.grippers)
    rows.push_back(link::CreateCurrentFactSubjectRow(
        fbb, link::CurrentFactSubject::gripper_status,
        link::CreateGripperStatusSubjectDirect(fbb, target.c_str(), component.c_str()).Union()));
  for (const auto &component : subjects.active_tcp) {
    const auto tcp = link::CreateActiveTcpSubject(fbb, link::CreateComponentReferenceDirect(fbb, component.c_str()));
    rows.push_back(link::CreateCurrentFactSubjectRow(
        fbb, link::CurrentFactSubject::system_value,
        link::CreateSystemValueSubjectRow(fbb, link::SystemValueSubject::active_tcp, tcp.Union()).Union()));
  }
  fbb.Finish(link::CreateCurrentFactsMembers(fbb, fbb.CreateVector(rows)));
  return Bytes(fbb);
}

const link::CurrentFactsMembers &Members(const std::string &bytes) {
  return *flatbuffers::GetRoot<link::CurrentFactsMembers>(bytes.data());
}

const link::L1FactFrame *FactOf(const std::string &frame) {
  return link::GetL1Frame(frame.data())->message_as_fact();
}

// --- the recording sink ---------------------------------------------------------

/// One call the publisher made on the link.
struct Sent {
  enum class Kind { kSend, kPublish } kind{Kind::kSend};
  std::uint32_t subject{};
  std::string frame;
};

/// "accepted:<id>", "result:<id>", "refusal:<id>" or "fact:<name>".
std::string NameOf(const Sent &sent) {
  const auto *root = link::GetL1Frame(sent.frame.data());
  switch (root->message_type()) {
    case link::L1Message::accepted:
      return "accepted:" + std::to_string(root->message_as_accepted()->request_id());
    case link::L1Message::result: {
      const auto *result = root->message_as_result();
      return std::string(result->error() != nullptr ? "refusal:" : "result:") +
             std::to_string(result->request_id());
    }
    case link::L1Message::fact:
      return std::string("fact:") + link::EnumNameL1Fact(root->message_as_fact()->fact_type());
    default:
      break;
  }
  return "other";
}

/// The fake Kernel: memory the test changes between iterations.
struct FakeKernel {
  std::optional<std::uint64_t> run{3U};
  std::uint64_t hold_revision{1U};
  std::optional<std::uint64_t> last_stop;
  std::map<std::uint64_t, bool> stops;  // event id -> complete
  std::map<std::uint64_t, std::pair<core::OperationStateKind, bool>> operations;  // id -> state, resident
  std::vector<core::IoRuleStateFactDTO> rules;
  std::vector<ActiveTcpRead> active_tcp;
  std::vector<IoAnomalyRead> io_anomaly;
  std::vector<JobRead> jobs;
  std::vector<GripperStatusRead> gripper_statuses;
  std::optional<ResetCapabilityRead> reset_position;
  /// F8's admission generation; none: the source writes no cell.
  std::optional<std::uint64_t> cell;
  /// Called inside the cut's run-scope read (a hand-off racing the cut).
  std::function<void()> during_cut;
  /// Called inside the cut's rule read, after its F3 read.
  std::function<void()> after_scope;
  std::map<std::string, int> reads;
  bool composition_busy{};
};

core::IoRuleStateFactDTO Rule(const std::string &id, const core::IoGlobalRuleState state,
                              const std::uint64_t sequence) {
  core::IoRuleStateFactDTO rule{core::InterruptPolicyId(id), state, sequence, 100, {"interrupt_state." + id}};
  return rule;
}

class FactsTest : public ::testing::Test {
 protected:
  FactsTest() : publisher_(MakeSource(), MakeSink(), Capacities{4U}) {
    // Marks a previous test left in the process's queue are not this one's.
    std::vector<core::ExecutionFactMarks::Mark> stale;
    static_cast<void>(core::execution_fact_marks().Take(stale));
    publisher_.OpenRun(3U, 4U);
  }

  Source MakeSource() {
    return Source{
        [this](flatbuffers::FlatBufferBuilder &fbb) -> std::optional<flatbuffers::Offset<link::CellValue>> {
          ++kernel_.reads["cell"];
          if (!kernel_.cell) return std::nullopt;
          return link::CreateCellValue(fbb, *kernel_.cell, true);
        },
        [this] {
          ++kernel_.reads["run_scope"];
          if (kernel_.during_cut) std::exchange(kernel_.during_cut, nullptr)();
          RunScopeRead read;
          if (kernel_.last_stop) read.stop_facts.last_stop_event_id = core::StopEventId(*kernel_.last_stop);
          if (kernel_.run) {
            read.program_run_id = kernel_.run;
            read.scope.program_run_id = core::ProgramRunNumber(*kernel_.run);
            read.scope.hold_revision = kernel_.hold_revision;
          }
          return read;
        },
        [this](const std::uint64_t id) -> std::optional<core::StopEventStatusDTO> {
          ++kernel_.reads["stop"];
          const auto found = kernel_.stops.find(id);
          if (found == kernel_.stops.end()) return std::nullopt;
          core::StopEventStatusDTO status;
          status.event_id = core::StopEventId(id);
          status.complete = found->second;
          return status;
        },
        [this](const std::vector<std::uint64_t> &ids) {
          ++kernel_.reads["operations"];
          std::vector<OperationRead> rows;
          for (const auto id : ids)
            if (const auto found = kernel_.operations.find(id); found != kernel_.operations.end()) {
              core::OperationStateDTO state{.operation_id = core::OperationNumber(id),
                                            .operation_revision = core::OperationRevision(1U),
                                            .program_binding_id = core::ProgramBindingId("binding"),
                                            .program_run_id = core::ProgramRunNumber(3U),
                                            .state = found->second.first,
                                            .participants = {},
                                            .updated_at_ns = 0,
                                            .stop_event_id = std::nullopt,
                                            .runtime_scale_generation = std::nullopt};
              rows.push_back(OperationRead{id, std::move(state), found->second.second, std::nullopt});
            }
          return rows;
        },
        [this] {
          ++kernel_.reads["rules"];
          if (kernel_.after_scope) std::exchange(kernel_.after_scope, nullptr)();
          return kernel_.rules;
        },
        [this]() -> std::optional<SystemValuesRead> {
          ++kernel_.reads["system_values"];
          if (kernel_.composition_busy) return std::nullopt;  // try_lock failed
          return SystemValuesRead{kernel_.active_tcp, {}, kernel_.io_anomaly};
        },
        [this] {
          ++kernel_.reads["jobs"];
          return kernel_.jobs;
        },
        [this]() -> std::optional<std::vector<GripperStatusRead>> {
          ++kernel_.reads["gripper_statuses"];
          return kernel_.gripper_statuses;
        },
        [this]() -> std::optional<ResetCapabilityRead> {
          ++kernel_.reads["reset_position"];
          return kernel_.reset_position;
        }};
  }

  Sink MakeSink() {
    return Sink{[this](std::string frame) {
                  sent_.push_back({Sent::Kind::kSend, 0U, std::move(frame)});
                  return true;
                },
                [this](const std::uint32_t subject, std::string frame) {
                  // A subject of a "latest"/"ordered" fact is declared first.
                  const auto type = FactOf(frame)->fact_type();
                  const auto form = cat::FactFormOf(type);
                  if (form == cat::FactForm::kLatest || form == cat::FactForm::kOrdered) {
                    EXPECT_TRUE(declared_.contains(subject)) << link::EnumNameL1Fact(type);
                    // An "ordered" fact carries its declared placeholders.
                    if (form == cat::FactForm::kOrdered) {
                      EXPECT_EQ(FactOf(frame)->edges()->size(), declared_[subject]);
                      EXPECT_EQ(FactOf(frame)->edge_count(), ~std::uint32_t{0U});
                    }
                  } else {
                    EXPECT_EQ(FactOf(frame)->edges()->size(), 0U);
                    EXPECT_EQ(FactOf(frame)->edge_count(), 0U);
                  }
                  sent_.push_back({Sent::Kind::kPublish, subject, std::move(frame)});
                  return true;
                },
                [this](const std::uint32_t subject, const std::uint32_t capacity) {
                  declared_[subject] = std::max(declared_[subject], capacity);
                },
                [](std::uint32_t) { return false; },
                [this](const std::size_t frames) { frame_slots_ += frames; },
                [this](const std::size_t frames) { frame_slots_ -= frames; }};
  }

  /// A source changed `kinds` (OD-456).
  static void Changed(const std::uint32_t kinds = core::kFactMarkAll) { core::execution_fact_marks().Post(kinds); }

  /// Two iterations (the second takes what was handed over during the
  /// first's reads); returns what was sent.
  std::vector<Sent> Drain() {
    publisher_.RunOnce();
    publisher_.RunOnce();
    return std::exchange(sent_, {});
  }

  static std::vector<std::string> Names(const std::vector<Sent> &frames) {
    std::vector<std::string> names;
    for (const auto &frame : frames) names.push_back(NameOf(frame));
    return names;
  }

  static std::size_t Count(const std::vector<Sent> &frames, const L1Fact fact) {
    std::size_t count = 0U;
    for (const auto &frame : frames) count += NameOf(frame) == std::string("fact:") + link::EnumNameL1Fact(fact);
    return count;
  }

  static std::size_t Index(const std::vector<std::string> &names, const std::string &name) {
    for (std::size_t i = 0U; i < names.size(); ++i)
      if (names[i] == name) return i;
    ADD_FAILURE() << "no frame " << name;
    return names.size();
  }

  FakeKernel kernel_;
  std::vector<Sent> sent_;
  std::map<std::uint32_t, std::uint32_t> declared_;
  std::size_t frame_slots_{};
  EngineFactPublisher publisher_;
};

TEST_F(FactsTest, SubjectsAreDeclaredAtConfigurationAndF5FramesCounted) {
  // The cell, F19 and the run-less value source at construction; the run's
  // F3 (ordered, 4 + 3 x nodes entries) and its value source at OpenRun.
  EXPECT_EQ(frame_slots_, cat::FactEdgeCapacity(L1Fact::stop_record, 0U) * 4U);
  static_cast<void>(Drain());
  EXPECT_EQ(declared_.size(), 5U);
  EXPECT_TRUE(std::any_of(declared_.begin(), declared_.end(), [](const auto &row) {
    return row.second == cat::FactEdgeCapacity(L1Fact::run_scope, 4U);
  }));
}

// F8: written by its source into the publisher's builder; published at
// each change only.
TEST_F(FactsTest, TheCellIsPublishedAtEachChange) {
  kernel_.cell = 1U;
  auto frames = Drain();
  ASSERT_EQ(Count(frames, L1Fact::cell), 1U);
  Changed(core::kFactMarkCell);
  EXPECT_EQ(Count(Drain(), L1Fact::cell), 0U);
  kernel_.cell = 2U;
  Changed(core::kFactMarkCell);
  frames = Drain();
  ASSERT_EQ(frames.size(), 1U);
  EXPECT_EQ(FactOf(frames.front().frame)->fact_as_cell()->value()->admission_generation(), 2U);
}

TEST_F(FactsTest, EverySubjectIsPublishedOncePerChangeFromMemory) {
  kernel_.rules.push_back(Rule("door", core::IoGlobalRuleState::kClear, 1U));
  kernel_.active_tcp.push_back(ActiveTcpRead{"arm", std::nullopt, 1U, 0U});
  kernel_.reset_position = ResetCapabilityRead{true, std::nullopt, std::nullopt};
  const auto first = Drain();
  EXPECT_EQ(Count(first, L1Fact::run_scope), 1U);
  EXPECT_EQ(Count(first, L1Fact::rule_state), 1U);
  EXPECT_EQ(Count(first, L1Fact::system_value), 1U);
  EXPECT_EQ(Count(first, L1Fact::reset_position_capability), 1U);
  // Nothing changed: nothing published, though every kind is marked.
  Changed();
  EXPECT_TRUE(Drain().empty());
  // One change: only its subject.
  kernel_.hold_revision = 2U;
  Changed(core::kFactMarkRunScope);
  const auto second = Drain();
  ASSERT_EQ(second.size(), 1U);
  EXPECT_EQ(FactOf(second.front().frame)->fact_as_run_scope()->value()->stop_progress_sequence(), 0U);
}

// R1: accepted < every fact naming the request < its one result; the
// request's own facts are read again just before its result.
TEST_F(FactsTest, AResultFollowsTheFactsOfItsOwnRequest) {
  static_cast<void>(Drain());
  kernel_.operations[41U] = {core::OperationStateKind::kExecuting, true};
  EXPECT_TRUE(publisher_.Answer(AcceptedFrame(5U)));
  publisher_.BindOperation(5U, 41U);
  auto frames = Drain();
  EXPECT_EQ(Names(frames), (std::vector<std::string>{"accepted:5", "fact:operation_assessment"}));
  kernel_.operations[41U] = {core::OperationStateKind::kCompleted, true};
  EXPECT_TRUE(publisher_.Answer(ResultFrame(5U)));
  frames = Drain();
  // The completed assessment precedes the result, though no cut ran first.
  ASSERT_EQ(Names(frames), (std::vector<std::string>{"fact:operation_assessment", "result:5"}));
  EXPECT_EQ(FactOf(frames.front().frame)->fact_as_operation_assessment()->subject()->request_id(), 5U);
}

TEST_F(FactsTest, PreparationDiscardIsSequencedWithResultsWithoutHoldingAReplayValue) {
  static_cast<void>(Drain());
  EXPECT_TRUE(publisher_.Answer(ResultFrame(12U)));
  publisher_.PreparationDiscarded(12U, link::PreparationDiscardReason::scene_changed);
  publisher_.PreparationDiscarded(13U, link::PreparationDiscardReason::stopped);
  EXPECT_TRUE(publisher_.Answer(ResultFrame(13U)));

  const auto frames = Drain();
  ASSERT_EQ(Names(frames), (std::vector<std::string>{
      "result:12", "fact:preparation_discarded", "fact:preparation_discarded", "result:13"}));
  const auto *ready = FactOf(frames[1].frame)->fact_as_preparation_discarded();
  const auto *pending = FactOf(frames[2].frame)->fact_as_preparation_discarded();
  ASSERT_NE(ready, nullptr);
  ASSERT_NE(pending, nullptr);
  EXPECT_EQ(ready->subject()->request_id(), 12U);
  EXPECT_EQ(ready->value()->reason(), link::PreparationDiscardReason::scene_changed);
  EXPECT_EQ(pending->subject()->request_id(), 13U);
  EXPECT_EQ(pending->value()->reason(), link::PreparationDiscardReason::stopped);
  EXPECT_TRUE(Drain().empty());
  publisher_.Resync();
  const auto baseline = Names(Drain());
  EXPECT_EQ(std::count(baseline.begin(), baseline.end(), "fact:preparation_discarded"), 0);
}

// R1 for a refusal: encoded at once (its view lives for the call) and
// sequenced as a result.
TEST_F(FactsTest, ARefusalIsSequencedLikeAResult) {
  static_cast<void>(Drain());
  bool met = false;
  EXPECT_TRUE(publisher_.Answer(AcceptedFrame(7U)));
  publisher_.BindWatch(7U, [&]() -> std::optional<WatchMet> {
    if (!met) return std::nullopt;
    return WatchMet{Rule("door", core::IoGlobalRuleState::kTripped, 2U)};
  });
  EXPECT_EQ(Names(Drain()), (std::vector<std::string>{"accepted:7"}));
  met = true;
  {
    EXPECT_TRUE(publisher_.Refuse(7U, el::CodeError("execution_command_invalid", std::nullopt, "execution_host")));
  }
  EXPECT_EQ(Names(Drain()), (std::vector<std::string>{"fact:watch_matched", "refusal:7"}));
}

// OD-506 (83) L3: a refusal whose member passes its schema capacity (its
// producer's defect) is answered by the receivers' one fallback, the
// profile's frame-too-large code, sequenced as a result.
TEST_F(FactsTest, ARefusalOverItsSchemaCapacityIsAnsweredWithTheSharedFallback) {
  static_cast<void>(Drain());
  EXPECT_TRUE(publisher_.Answer(AcceptedFrame(8U)));
  const std::string code(static_cast<std::size_t>(link::TextCapacity::identity) + 1U, 'x');
  {
    EXPECT_TRUE(publisher_.Refuse(8U, el::CodeError(code, std::nullopt, "execution_host")));
  }
  const auto frames = Drain();
  ASSERT_EQ(Names(frames), (std::vector<std::string>{"accepted:8", "refusal:8"}));
  const auto *error = link::GetL1Frame(frames.back().frame.data())->message_as_result()->error();
  EXPECT_EQ(error->code()->str(), el::kExecutionHostReceiver.frame_too_large_code);
  EXPECT_EQ(error->producer()->str(), el::kExecutionHostReceiver.producer);
}

// R7 and D8: a watch met at its source is published once; nothing of the
// watch follows its result.
TEST_F(FactsTest, AMetWatchIsPublishedOnceAndBeforeItsResult) {
  static_cast<void>(Drain());
  EXPECT_TRUE(publisher_.Answer(AcceptedFrame(8U)));
  publisher_.BindWatch(8U, [] { return std::optional<WatchMet>(Rule("door", core::IoGlobalRuleState::kTripped, 2U)); });
  auto frames = Drain();
  EXPECT_EQ(Names(frames), (std::vector<std::string>{"accepted:8", "fact:watch_matched"}));
  const auto *watch = FactOf(frames.back().frame)->fact_as_watch_matched();
  ASSERT_NE(watch, nullptr);
  EXPECT_EQ(watch->subject()->request_id(), 8U);
  ASSERT_NE(watch->value_as_rule(), nullptr);
  EXPECT_EQ(watch->value_as_rule()->matched()->state(), link::RuleState::tripped);
  Changed(core::kFactMarkWatches);
  EXPECT_TRUE(Drain().empty());  // Kept, not published again.
  EXPECT_TRUE(publisher_.Answer(ResultFrame(8U)));
  EXPECT_EQ(Names(Drain()), (std::vector<std::string>{"result:8"}));
}

// R4: a result handed over before a Stop's change precedes the Stop's facts.
TEST_F(FactsTest, AResultBeforeAStopPrecedesTheStopsFacts) {
  static_cast<void>(Drain());
  EXPECT_TRUE(publisher_.Answer(ResultFrame(10U)));
  kernel_.last_stop = 1U;
  kernel_.stops[1U] = false;
  kernel_.hold_revision = 2U;
  Changed(core::kKernelFactMarks);
  const auto names = Names(Drain());
  EXPECT_LT(Index(names, "result:10"), Index(names, "fact:stop_record"));
  EXPECT_LT(Index(names, "result:10"), Index(names, "fact:run_scope"));
}

// R3: the Stop decided first; a result handed over after it follows its facts.
TEST_F(FactsTest, AStopBeforeAResultPrecedesIt) {
  static_cast<void>(Drain());
  kernel_.last_stop = 1U;
  kernel_.stops[1U] = false;
  kernel_.hold_revision = 2U;
  Changed(core::kKernelFactMarks);
  EXPECT_TRUE(publisher_.Answer(ResultFrame(11U)));
  const auto names = Names(Drain());
  EXPECT_LT(Index(names, "fact:stop_record"), Index(names, "result:11"));
  EXPECT_LT(Index(names, "fact:run_scope"), Index(names, "result:11"));
}

// R1, R3 (live Orin stop matrix r4 stop_all@pneumatic_gripper): the cut has
// read F3, then a Stop holds the node and the element hands its result over
// while the cut is still being read: the result waits for the next cut.
TEST_F(FactsTest, AResultDecidedAfterAChangeTheCutMissedFollowsTheNextCut) {
  static_cast<void>(Drain());
  kernel_.after_scope = [&] {
    kernel_.hold_revision = 2U;
    Changed(core::kKernelFactMarks);  // the hold's section unlock
    EXPECT_TRUE(publisher_.Answer(ResultFrame(50U)));
  };
  Changed(core::kKernelFactMarks);
  const auto frames = Drain();
  std::size_t scope_at = frames.size();
  std::size_t result_at = frames.size();
  for (std::size_t i = 0U; i < frames.size(); ++i) {
    if (NameOf(frames[i]) == "fact:run_scope" &&
        FactOf(frames[i].frame)->fact_as_run_scope()->value()->scope()->hold_revision() == 2U)
      scope_at = std::min(scope_at, i);
    if (NameOf(frames[i]) == "result:50") result_at = i;
  }
  ASSERT_LT(result_at, frames.size());
  ASSERT_LT(scope_at, frames.size());
  EXPECT_LT(scope_at, result_at);
}

// Gap 12, E12: Stops between two cuts each get their record, in event order;
// an open record is published again on each change and no more once complete.
TEST_F(FactsTest, EveryStopGetsItsRecordInEventOrder) {
  kernel_.last_stop = 1U;
  kernel_.stops[1U] = false;
  EXPECT_EQ(Count(Drain(), L1Fact::stop_record), 1U);
  kernel_.stops[1U] = true;
  kernel_.stops[2U] = false;
  kernel_.stops[3U] = false;
  kernel_.last_stop = 3U;
  Changed(core::kFactMarkStopRecords);
  const auto frames = Drain();
  std::vector<std::uint64_t> events;
  for (const auto &frame : frames)
    if (NameOf(frame) == "fact:stop_record")
      events.push_back(FactOf(frame.frame)->fact_as_stop_record()->subject()->event_id());
  EXPECT_EQ(events, (std::vector<std::uint64_t>{1U, 2U, 3U}));
  // 1 is complete: not read again.
  kernel_.reads.clear();
  Changed(core::kFactMarkStopRecords);
  static_cast<void>(Drain());
  EXPECT_EQ(kernel_.reads["stop"], 2);
}

TEST_F(FactsTest, ARetiredOperationGetsOneLastAssessmentWithResidentFalse) {
  static_cast<void>(Drain());
  kernel_.operations[41U] = {core::OperationStateKind::kExecuting, true};
  publisher_.BindOperation(5U, 41U);
  EXPECT_EQ(Count(Drain(), L1Fact::operation_assessment), 1U);
  kernel_.operations[41U] = {core::OperationStateKind::kCompleted, false};
  Changed(core::kFactMarkOperations);
  const auto frames = Drain();
  ASSERT_EQ(Count(frames, L1Fact::operation_assessment), 1U);
  EXPECT_FALSE(FactOf(frames.front().frame)->fact_as_operation_assessment()->value()->resident());
  kernel_.reads.clear();
  Changed(core::kFactMarkOperations);
  EXPECT_TRUE(Drain().empty());
  EXPECT_EQ(kernel_.reads["operations"], 0);
}

TEST_F(FactsTest, ADroppedRuleGetsOneLastRowWithInstalledFalse) {
  kernel_.rules.push_back(Rule("door", core::IoGlobalRuleState::kClear, 1U));
  EXPECT_EQ(Count(Drain(), L1Fact::rule_state), 1U);
  kernel_.rules.clear();
  Changed(core::kFactMarkRuleStates);
  const auto frames = Drain();
  ASSERT_EQ(frames.size(), 1U);
  const auto *rule = FactOf(frames.front().frame)->fact_as_rule_state();
  EXPECT_EQ(rule->subject()->rule_id()->string_view(), "door");
  EXPECT_FALSE(rule->value()->installed());
  EXPECT_FALSE(rule->value()->state().has_value());
  Changed(core::kFactMarkRuleStates);
  EXPECT_TRUE(Drain().empty());
}

// OD-422 (1): a status older than the one published never replaces it.
TEST_F(FactsTest, AGripperStatusIsPublishedOnlyWhenNewer) {
  GripperStatusRead status{"gripper", "gripper_cmd", 1U, "config", 7U, 1U, std::nullopt, 5U,
                           "epoch", "source", "r1", link::GripperCommandState::executing};
  publisher_.PushGripperStatus(status);
  auto frames = Drain();
  EXPECT_EQ(Count(frames, L1Fact::gripper_status), 1U);
  // The cut's baseline, older: not published.
  status.revision = 4U;
  status.state = link::GripperCommandState::idle;
  kernel_.gripper_statuses = {status};
  Changed(core::kFactMarkBaselines);
  EXPECT_EQ(Count(Drain(), L1Fact::gripper_status), 0U);
  status.revision = 6U;
  status.state = link::GripperCommandState::completed;
  publisher_.PushGripperStatus(status);
  frames = Drain();
  ASSERT_EQ(Count(frames, L1Fact::gripper_status), 1U);
  EXPECT_EQ(FactOf(frames.front().frame)->fact_as_gripper_status()->value()->state(),
            link::GripperCommandState::completed);
}

// A robot replaced by a Load starts at the new cell's End-effector TCP without
// a change event: its baseline replaces the previous robot's TCP, and a read
// older than the published one never does.
TEST_F(FactsTest, AReplacedRobotsActiveTcpReplacesThePreviousCells) {
  const auto tcp = [](const char *tool) {
    return core::TcpEntryReferenceDTO{
        {core::ControllableComponentId("arm"), core::CommandTargetId("arm")},
        {core::ControllableComponentId(tool), core::FrameRoleId("tcp")}};
  };
  const auto tool_of = [](const auto &frames) {
    return FactOf(frames.front().frame)->fact_as_system_value()->value_as_active_tcp()->entry()
        ->frame()->component_id()->str();
  };
  kernel_.active_tcp = {ActiveTcpRead{"arm", tcp("first_tool"), 1U, 0U}};
  static_cast<void>(Drain());
  publisher_.PushActiveTcp(ActiveTcpRead{"arm", tcp("first_tool"), 1U, 1U});
  static_cast<void>(Drain());
  // An older read of the same robot.
  Changed(core::kFactMarkBaselines);
  EXPECT_EQ(Count(Drain(), L1Fact::system_value), 0U);
  // The replaced robot, read for the next cell's declared subjects.
  kernel_.active_tcp = {ActiveTcpRead{"arm", tcp("second_tool"), 2U, 0U}};
  const auto members = MembersOf({{}, {}, {"arm"}});
  publisher_.CurrentFacts(42U, Members(members),
                          [&](std::string frame) { return publisher_.Answer(std::move(frame)); });
  const auto frames = Drain();
  ASSERT_EQ(Names(frames), (std::vector<std::string>{"fact:system_value", "result:42"}));
  EXPECT_EQ(tool_of(frames), "second_tool");
  // The previous robot's late change.
  publisher_.PushActiveTcp(ActiveTcpRead{"arm", tcp("first_tool"), 1U, 2U});
  EXPECT_EQ(Count(Drain(), L1Fact::system_value), 0U);
}

// F7 `io_anomaly`: a device's counters are handed over before the result of
// the write they belong to, so a Check right after a failed write sees the
// raised counter (the hand-offs keep call order); an unchanged counter is not
// published again; the cut's baseline never replaces a change.
TEST_F(FactsTest, AnIoAnomalyCounterReachesTheLinkBeforeTheWritesResult) {
  static_cast<void>(Drain());
  ASSERT_TRUE(publisher_.Answer(AcceptedFrame(60U)));
  static_cast<void>(Drain());
  publisher_.PushIoAnomaly(IoAnomalyRead{"plc_io", 0, 1, 0});
  ASSERT_TRUE(publisher_.Answer(ResultFrame(60U)));
  auto frames = Drain();
  ASSERT_EQ(Names(frames), (std::vector<std::string>{"fact:system_value", "result:60"}));
  const auto *system = FactOf(frames.front().frame)->fact_as_system_value();
  ASSERT_NE(system->subject_as_io_anomaly(), nullptr);
  EXPECT_EQ(system->subject_as_io_anomaly()->target()->component_id()->string_view(), "plc_io");
  EXPECT_EQ(system->value_as_io_anomaly()->wrong_io_seq_number(), 1);
  // The same counters again: nothing is published.
  publisher_.PushIoAnomaly(IoAnomalyRead{"plc_io", 0, 1, 0});
  EXPECT_EQ(Count(Drain(), L1Fact::system_value), 0U);
  // A later change is published.
  publisher_.PushIoAnomaly(IoAnomalyRead{"plc_io", 1, 1, 0});
  frames = Drain();
  ASSERT_EQ(Count(frames, L1Fact::system_value), 1U);
  EXPECT_EQ(FactOf(frames.front().frame)->fact_as_system_value()->value_as_io_anomaly()->output_overwritten(), 1);
  kernel_.io_anomaly = {IoAnomalyRead{"plc_io", 0, 0, 0}};
  Changed(core::kFactMarkBaselines);
  EXPECT_EQ(Count(Drain(), L1Fact::system_value), 0U);
}

TEST_F(FactsTest, TheRunLessSourcesReadyFactNamesANullRun) {
  static_cast<void>(Drain());
  bool ready = false;
  publisher_.NoteValueSourcePending(0U, [&] { return ready; });
  EXPECT_EQ(Count(Drain(), L1Fact::value_source_ready), 0U);
  ready = true;
  Changed(core::kFactMarkValueSources);
  const auto frames = Drain();
  ASSERT_EQ(Count(frames, L1Fact::value_source_ready), 1U);
  EXPECT_FALSE(FactOf(frames.front().frame)->fact_as_value_source_ready()->subject()->program_run_id().has_value());
  Changed(core::kFactMarkValueSources);
  EXPECT_TRUE(Drain().empty());  // Once per pending source.
}

// OD-470 (bg) 111: the answer holds each declared subject's value as
// published (null for one the host holds none of), after its kinds' facts.
TEST_F(FactsTest, CurrentFactsAnswerEachDeclaredSubjectAtTheReadsPosition) {
  kernel_.rules.push_back(Rule("door", core::IoGlobalRuleState::kClear, 1U));
  static_cast<void>(Drain());
  kernel_.rules.front() = Rule("door", core::IoGlobalRuleState::kTripped, 2U);
  const auto members = MembersOf({{"door", "window"}, {{"gripper", "gripper_cmd"}}, {}});
  publisher_.CurrentFacts(40U, Members(members), [&](std::string frame) {
    // Answered on the publisher's own thread: sent at once, in order.
    return publisher_.Answer(std::move(frame));
  });
  const auto frames = Drain();
  ASSERT_EQ(Names(frames), (std::vector<std::string>{"fact:rule_state", "result:40"}));
  const auto *result = link::GetL1Frame(frames.back().frame.data())->message_as_result();
  const auto *values = result->value_as_run_current_facts();
  ASSERT_NE(values, nullptr);
  ASSERT_EQ(values->values()->size(), 3U);
  const auto *door = values->values()->Get(0)->current_as_rule_state();
  ASSERT_NE(door, nullptr);
  EXPECT_EQ(door->subject()->rule_id()->string_view(), "door");
  ASSERT_NE(door->value(), nullptr);
  EXPECT_EQ(door->value()->state(), link::RuleState::tripped);
  EXPECT_EQ(values->values()->Get(1)->current_as_rule_state()->value(), nullptr);
  EXPECT_EQ(values->values()->Get(2)->current_as_gripper_status()->value(), nullptr);
}

TEST_F(FactsTest, ACurrentFactsReadDuringABusyCompositionWaitsForTheValue) {
  static_cast<void>(Drain());
  kernel_.composition_busy = true;
  bool answered = false;
  const auto members = MembersOf({{}, {}, {"arm"}});
  publisher_.CurrentFacts(41U, Members(members), [&](std::string) {
                            answered = true;
                            return true;
                          });
  static_cast<void>(Drain());
  EXPECT_FALSE(answered);
  kernel_.composition_busy = false;
  Changed();
  static_cast<void>(Drain());
  EXPECT_TRUE(answered);
}

TEST_F(FactsTest, AResyncPublishesEverySubjectAnew) {
  kernel_.rules.push_back(Rule("door", core::IoGlobalRuleState::kClear, 1U));
  static_cast<void>(Drain());
  publisher_.Resync();
  const auto again = Drain();
  EXPECT_EQ(Count(again, L1Fact::run_scope), 1U);
  EXPECT_EQ(Count(again, L1Fact::rule_state), 1U);
}

TEST_F(FactsTest, AMarkReadsOnlyItsKind) {
  static_cast<void>(Drain());
  kernel_.reads.clear();
  Changed(core::kFactMarkRuleStates);
  static_cast<void>(Drain());
  EXPECT_EQ(kernel_.reads["rules"], 1);
  EXPECT_EQ(kernel_.reads["run_scope"], 0);
  EXPECT_EQ(kernel_.reads["system_values"], 0);
}

// E6, OD-456: a hand-off wakes the publisher's thread; no period.
TEST(EngineFactPublisherThread, AHandOffWakesThePublisherThread) {
  std::atomic_bool sent{false};
  EngineFactPublisher threaded(
      Source{{}, [] { return RunScopeRead{}; }, [](std::uint64_t) { return std::optional<core::StopEventStatusDTO>(); },
             [](const std::vector<std::uint64_t> &) { return std::vector<OperationRead>(); },
             [] { return std::vector<core::IoRuleStateFactDTO>(); },
             [] { return std::optional<SystemValuesRead>(SystemValuesRead{}); },
             [] { return std::vector<JobRead>(); }, {}, {}},
      Sink{[&](std::string) {
             sent = true;
             return true;
           },
           [](std::uint32_t, std::string) { return true; }, [](std::uint32_t, std::uint32_t) {},
           [](std::uint32_t) { return false; }, [](std::size_t) {}, [](std::size_t) {}},
      Capacities{1U});
  threaded.Start();
  EXPECT_TRUE(threaded.Answer(ResultFrame(1U)));
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!sent && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
  threaded.Stop();
  EXPECT_TRUE(sent.load());
}

// --- the link's queue (a real receiver) -------------------------------------------

constexpr std::string_view kStart = "00000000000000f1";
constexpr std::size_t kHoldBytes = 4U * el::kMaximumHostFrameBytes;
constexpr std::size_t kReadLimit = kHoldBytes + el::kMaximumHostFrameBytes;
constexpr auto kPatience = std::chrono::seconds(30);

/// A receiver (the execution host's profile) served on its own thread, and
/// the engine's end of its link.
class Wire {
 public:
  Wire()
      : listening_(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)),
        receiver_(el::kExecutionHostReceiver, std::string(kStart), [](el::ReceivedRequest) {},
                  [this] { held_.store(true); }) {
    static std::atomic<int> count{0};
    const std::string name = "mf-s5b-facts-" + std::to_string(::getpid()) + "-" + std::to_string(count.fetch_add(1));
    address_.sun_family = AF_UNIX;
    std::memcpy(address_.sun_path + 1, name.data(), name.size());  // abstract name
    length_ = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1U + name.size());
    EXPECT_EQ(::bind(listening_.get(), reinterpret_cast<const sockaddr *>(&address_), length_), 0);
    EXPECT_EQ(::listen(listening_.get(), 4), 0);
    buffer_.reserve(kReadLimit);
    serving_ = std::jthread([this](const std::stop_token stop) { receiver_.Run(listening_.get(), stop); });
  }
  ~Wire() {
    serving_.request_stop();
    if (serving_.joinable()) serving_.join();
  }

  el::EngineLinkReceiver &receiver() { return receiver_; }

  void Connect(const std::uint32_t owner_routes) {
    engine_ = std::make_unique<ps::Fd>(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
    ASSERT_EQ(::connect(engine_->get(), reinterpret_cast<const sockaddr *>(&address_), length_), 0);
    const auto hello = el::EncodeHello(el::Link::kL1, el::Role::program_runner, kStart, owner_routes);
    ASSERT_EQ(ps::SendMessage(engine_->get(), -1, hello, el::kMaximumEngineFrameBytes, std::nullopt),
              ps::MessageSent::kSent);
    ASSERT_TRUE(Next().has_value());  // the receiver's hello
    const auto until = std::chrono::steady_clock::now() + kPatience;
    while (!held_.load() && std::chrono::steady_clock::now() < until)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    ASSERT_TRUE(held_.load());
  }

  /// Queues a frame larger than the writer's send buffer and reads its first
  /// packet: the writer stays inside it until the engine end reads on.
  void HoldWriter() {
    ASSERT_TRUE(receiver_.Send(std::string(kHoldBytes, 'h')));
    buffer_.clear();
    complete_ = false;
    ASSERT_EQ(ps::ReadPacket(engine_->get(), -1, buffer_, kReadLimit, over_, std::chrono::steady_clock::now() + kPatience),
              ps::PacketRead::kMore);
  }

  std::optional<std::string> Next() {
    if (complete_) buffer_.clear();
    complete_ = false;
    for (;;) {
      const auto read =
          ps::ReadPacket(engine_->get(), -1, buffer_, kReadLimit, over_, std::chrono::steady_clock::now() + kPatience);
      if (read == ps::PacketRead::kMore) continue;
      if (read != ps::PacketRead::kLast) return std::nullopt;
      complete_ = true;
      return buffer_;
    }
  }

 private:
  ps::Fd listening_;
  sockaddr_un address_{};
  socklen_t length_{0};
  std::atomic<bool> held_{false};
  el::EngineLinkReceiver receiver_;
  std::unique_ptr<ps::Fd> engine_;
  std::string buffer_;
  bool over_{false};
  bool complete_{true};
  std::jthread serving_;
};

class RingTest : public ::testing::Test {
 protected:
  RingTest()
      : publisher_(Source{{}, [] { return RunScopeRead{}; },
                          [](std::uint64_t) { return std::optional<core::StopEventStatusDTO>(); },
                          [this](const std::vector<std::uint64_t> &ids) {
                            if (!operation_ || std::find(ids.begin(), ids.end(), operation_->operation_id) == ids.end())
                              return std::vector<OperationRead>{};
                            return std::vector<OperationRead>{*operation_};
                          },
                          [this] { return rules_; }, [] { return std::optional<SystemValuesRead>(SystemValuesRead{}); },
                          [] { return std::vector<JobRead>(); }, {}, [this] { return std::optional(capability_); }},
                   Sink{[this](std::string frame) { return wire_.receiver().Send(std::move(frame)); },
                        [this](const std::uint32_t subject, std::string frame) {
                          return wire_.receiver().Publish(subject, std::move(frame));
                        },
                        [this](const std::uint32_t subject, const std::uint32_t capacity) {
                          wire_.receiver().DeclareSubject(subject, capacity);
                        },
                        [this](const std::uint32_t subject) { return wire_.receiver().SubjectPending(subject); },
                        [this](const std::size_t frames) { wire_.receiver().AddFrameSlots(frames); },
                        [this](const std::size_t frames) { wire_.receiver().RemoveFrameSlots(frames); }},
                   Capacities{1U}) {
    std::vector<core::ExecutionFactMarks::Mark> stale;
    static_cast<void>(core::execution_fact_marks().Take(stale));
  }

  /// The engine end's next fact frame.
  const link::L1FactFrame *NextFact() {
    last_ = wire_.Next();
    if (!last_ || !el::Verify(el::Link::kL1, *last_)) return nullptr;
    return link::GetL1Frame(last_->data())->message_as_fact();
  }

  Wire wire_;
  std::vector<core::IoRuleStateFactDTO> rules_;
  std::optional<OperationRead> operation_;
  ResetCapabilityRead capability_{true, std::nullopt, std::nullopt};
  EngineFactPublisher publisher_;
  std::optional<std::string> last_;
};

// A "latest" subject declared, then published three times while the writer
// is busy: the engine gets only the latest.
TEST_F(RingTest, ADeclaredSubjectPublishedAgainCoalescesToTheLatest) {
  wire_.Connect(4U);
  publisher_.RunOnce();  // the baseline: F19 available
  const auto *baseline = NextFact();
  ASSERT_NE(baseline, nullptr);
  ASSERT_NE(baseline->fact_as_reset_position_capability(), nullptr);
  EXPECT_TRUE(baseline->fact_as_reset_position_capability()->value()->available());
  wire_.HoldWriter();
  capability_ = ResetCapabilityRead{false, "busy", std::nullopt};
  core::execution_fact_marks().Post(core::kFactMarkResetCapability);
  publisher_.RunOnce();
  capability_ = ResetCapabilityRead{false, "later", std::nullopt};
  core::execution_fact_marks().Post(core::kFactMarkResetCapability);
  publisher_.RunOnce();
  ASSERT_TRUE(wire_.Next().has_value());  // the held frame, to its end
  const auto *latest = NextFact();
  ASSERT_NE(latest, nullptr);
  const auto *value = latest->fact_as_reset_position_capability()->value();
  EXPECT_FALSE(value->available());
  EXPECT_EQ(value->reason()->string_view(), "later");
  // Nothing else was queued for that subject.
  EXPECT_FALSE(wire_.receiver().SubjectPending(1U));
}

// An "ordered" fact (F6) changed twice while the writer is busy: the
// delivery is the latest value with the transient `tripped` in its edges.
TEST_F(RingTest, AnOrderedFactsEdgesSurviveCoalescing) {
  rules_.push_back(Rule("door", core::IoGlobalRuleState::kClear, 1U));
  wire_.Connect(4U);
  publisher_.RunOnce();
  bool saw_rule = false;
  for (int i = 0; i < 2 && !saw_rule; ++i) {
    const auto *fact = NextFact();
    ASSERT_NE(fact, nullptr);
    saw_rule = fact->fact_as_rule_state() != nullptr;
  }
  ASSERT_TRUE(saw_rule);
  wire_.HoldWriter();
  rules_.front() = Rule("door", core::IoGlobalRuleState::kTripped, 2U);
  core::execution_fact_marks().Post(core::kFactMarkRuleStates);
  publisher_.RunOnce();
  rules_.front() = Rule("door", core::IoGlobalRuleState::kClear, 3U);
  core::execution_fact_marks().Post(core::kFactMarkRuleStates);
  publisher_.RunOnce();
  ASSERT_TRUE(wire_.Next().has_value());  // the held frame
  const auto *fact = NextFact();
  ASSERT_NE(fact, nullptr);
  const auto *rule = fact->fact_as_rule_state();
  ASSERT_NE(rule, nullptr);
  EXPECT_EQ(rule->value()->state(), link::RuleState::clear);
  EXPECT_EQ(rule->value()->sequence(), 3U);
  std::vector<std::pair<std::uint32_t, std::uint32_t>> states;  // (row, value) of member 0
  for (std::uint32_t i = 0U; i < fact->edge_count(); ++i) {
    const auto *edge = fact->edges()->Get(i);
    if (edge->member() == 0U) states.emplace_back(edge->row(), edge->value());
  }
  EXPECT_EQ(states, (std::vector<std::pair<std::uint32_t, std::uint32_t>>{
                        {0U, static_cast<std::uint32_t>(link::RuleState::tripped)},
                        {1U, static_cast<std::uint32_t>(link::RuleState::clear)}}));
}

// R1 through the link: the request's fact precedes its result on the wire.
TEST_F(RingTest, ARequestsFactPrecedesItsResultOnTheWire) {
  wire_.Connect(4U);
  publisher_.RunOnce();
  ASSERT_NE(NextFact(), nullptr);  // the F19 baseline
  ASSERT_TRUE(publisher_.Answer(AcceptedFrame(9U)));
  publisher_.BindWatch(9U, [] { return std::optional<WatchMet>(Rule("door", core::IoGlobalRuleState::kTripped, 2U)); });
  publisher_.Answer(ResultFrame(9U));
  publisher_.RunOnce();
  std::vector<std::string> order;
  for (int i = 0; i < 3; ++i) {
    const auto frame = wire_.Next();
    ASSERT_TRUE(frame.has_value());
    order.push_back(NameOf(Sent{Sent::Kind::kSend, 0U, *frame}));
  }
  EXPECT_EQ(order, (std::vector<std::string>{"accepted:9", "fact:watch_matched", "result:9"}));
}

TEST_F(RingTest, CommitResultPrecedesSuccessorProgressWithTheWriterHeld) {
  wire_.Connect(4U);
  publisher_.RunOnce();
  ASSERT_NE(NextFact(), nullptr);  // the F19 baseline
  wire_.HoldWriter();

  // B's admission may arrive first. Only the result of A establishes commit.
  ASSERT_TRUE(publisher_.Answer(AcceptedFrame(13U)));
  ASSERT_TRUE(publisher_.Answer(MotionResultFrame(
      12U, link::L1Result::target_submit, link::MotionOutcome::succeeded, link::MotionEndedBy::commit)));
  operation_.emplace(OperationRead{
      41U, core::OperationStateDTO{.operation_id = core::OperationNumber(41U),
                                  .operation_revision = core::OperationRevision(1U),
                                  .program_binding_id = core::ProgramBindingId("binding"),
                                  .program_run_id = std::nullopt,
                                  .state = core::OperationStateKind::kExecuting,
                                  .participants = {},
                                  .updated_at_ns = 0,
                                  .stop_event_id = std::nullopt,
                                  .runtime_scale_generation = std::nullopt},
      true, std::nullopt});
  publisher_.BindOperation(13U, 41U);
  publisher_.RunOnce();

  ASSERT_TRUE(wire_.Next().has_value());  // held writer frame
  const auto admission = wire_.Next();
  ASSERT_TRUE(admission);
  EXPECT_EQ(NameOf(Sent{Sent::Kind::kSend, 0U, *admission}), "accepted:13");
  const auto commit_frame = wire_.Next();
  ASSERT_TRUE(commit_frame);
  const auto *commit = link::GetL1Frame(commit_frame->data())->message_as_result();
  ASSERT_NE(commit, nullptr);
  EXPECT_EQ(commit->request_id(), 12U);
  ASSERT_NE(commit->value_as_target_submit(), nullptr);
  const auto ended_by = commit->value_as_target_submit()->ended_by();
  ASSERT_TRUE(ended_by);
  EXPECT_EQ(*ended_by, link::MotionEndedBy::commit);
  const auto *progress = NextFact();
  ASSERT_NE(progress, nullptr);
  ASSERT_NE(progress->fact_as_operation_assessment(), nullptr);
  EXPECT_EQ(progress->fact_as_operation_assessment()->subject()->request_id(), 13U);
}

TEST_F(RingTest, BlendMissPrecedesTheArmNotStartedResultWithTheWriterHeld) {
  wire_.Connect(4U);
  publisher_.RunOnce();
  ASSERT_NE(NextFact(), nullptr);
  wire_.HoldWriter();
  publisher_.BlendStatus(17U, link::P2BlendStatus::ready, std::nullopt);
  BlendReason reason;
  reason.code = link::P2BlendReasonCode::speed_changed_before_commit;
  publisher_.BlendStatus(17U, link::P2BlendStatus::will_stop_exactly, reason);
  publisher_.BlendNotPossible(17U, reason.code, "next",
                              link::ErrorReason::motion_replacement_scale_unqualified);
  ASSERT_TRUE(publisher_.Answer(MotionResultFrame(
      17U, link::L1Result::target_arm, link::MotionOutcome::not_started)));
  publisher_.RunOnce();

  ASSERT_TRUE(wire_.Next().has_value());  // held writer frame
  for (const auto status : {link::P2BlendStatus::ready, link::P2BlendStatus::will_stop_exactly}) {
    const auto *frame = NextFact();
    ASSERT_NE(frame, nullptr);
    const auto *fact = frame->fact_as_blend_status();
    ASSERT_NE(fact, nullptr);
    EXPECT_EQ(fact->subject()->request_id(), 17U);
    EXPECT_EQ(fact->value()->status(), status);
  }
  const auto *frame = NextFact();
  ASSERT_NE(frame, nullptr);
  const auto *miss = frame->fact_as_blend_not_possible();
  ASSERT_NE(miss, nullptr);
  EXPECT_EQ(miss->subject()->request_id(), 17U);
  EXPECT_EQ(miss->value()->reason(), reason.code);
  EXPECT_EQ(miss->value()->node_instance_id()->string_view(), "next");
  // OD-652: the original typed refusal travels beside the class.
  ASSERT_TRUE(miss->value()->error_reason().has_value());
  EXPECT_EQ(*miss->value()->error_reason(), link::ErrorReason::motion_replacement_scale_unqualified);
  const auto terminal_frame = wire_.Next();
  ASSERT_TRUE(terminal_frame);
  const auto *terminal = link::GetL1Frame(terminal_frame->data())->message_as_result();
  ASSERT_NE(terminal, nullptr);
  EXPECT_EQ(terminal->request_id(), 17U);
  ASSERT_NE(terminal->value_as_target_arm(), nullptr);
  EXPECT_EQ(terminal->value_as_target_arm()->outcome(), link::MotionOutcome::not_started);
}

TEST_F(RingTest, ATriggersFactsKeepTheirPlacesAroundTheMotionsResult) {
  wire_.Connect(8U);
  publisher_.RunOnce();
  ASSERT_NE(NextFact(), nullptr);
  wire_.HoldWriter();
  publisher_.TriggerFired(17U, {3U, core::ExecutionTriggerPointUsed::kIfBlendingOut, 900, true}, 0.02);
  ASSERT_TRUE(publisher_.Answer(MotionResultFrame(17U, link::L1Result::target_submit, link::MotionOutcome::succeeded)));
  publisher_.TriggerResult(17U, 3U, link::TriggerOutcome::failed,
                           core::MakeError("motion_trigger_write_failed"));
  publisher_.RunOnce();

  ASSERT_TRUE(wire_.Next().has_value());  // held writer frame
  const auto *frame = NextFact();
  ASSERT_NE(frame, nullptr);
  const auto *fired = frame->fact_as_trigger_fired();
  ASSERT_NE(fired, nullptr);
  EXPECT_EQ(fired->subject()->request_id(), 17U);
  EXPECT_EQ(fired->subject()->index(), 3U);
  EXPECT_EQ(fired->value()->fired_at_ns(), 900U);
  EXPECT_EQ(fired->value()->point_used(), link::TriggerPointUsed::point_if_blending_out);
  EXPECT_DOUBLE_EQ(fired->value()->lag_s(), 0.02);
  EXPECT_TRUE(fired->value()->fired_at_start_by_lag());
  const auto result = wire_.Next();
  ASSERT_TRUE(result);
  EXPECT_EQ(NameOf(Sent{Sent::Kind::kSend, 0U, *result}), "result:17");
  frame = NextFact();
  ASSERT_NE(frame, nullptr);
  const auto *answered = frame->fact_as_trigger_result();
  ASSERT_NE(answered, nullptr);
  EXPECT_EQ(answered->subject()->index(), 3U);
  EXPECT_EQ(answered->value()->outcome(), link::TriggerOutcome::failed);
  ASSERT_NE(answered->value()->error(), nullptr);
  EXPECT_EQ(answered->value()->error()->code()->str(), "motion_trigger_write_failed");
}

TEST_F(RingTest, ALateFailureStandsBetweenItsAnswerAndTheStoppedMotionsResult) {
  wire_.Connect(4U);
  publisher_.RunOnce();
  ASSERT_NE(NextFact(), nullptr);
  ASSERT_TRUE(publisher_.Answer(ResultFrame(20U)));
  publisher_.LateFailure(20U, std::nullopt, core::MakeError("io_device_write_failed"), 17U);
  ASSERT_TRUE(publisher_.Answer(MotionResultFrame(
      17U, link::L1Result::target_arm, link::MotionOutcome::stopped_by_earlier_failure)));
  publisher_.LateFailure(18U, std::uint8_t{1U}, core::MakeError("io_device_write_failed"), 0U);
  publisher_.RunOnce();

  const auto answer = wire_.Next();
  ASSERT_TRUE(answer);
  EXPECT_EQ(NameOf(Sent{Sent::Kind::kSend, 0U, *answer}), "result:20");
  const auto *frame = NextFact();
  ASSERT_NE(frame, nullptr);
  const auto *late = frame->fact_as_late_failure();
  ASSERT_NE(late, nullptr);
  EXPECT_EQ(late->subject()->request_id(), 20U);
  EXPECT_FALSE(late->subject()->index().has_value());
  EXPECT_EQ(late->value()->stopped_request_id(), 17U);
  EXPECT_EQ(late->value()->error()->code()->string_view(), "io_device_write_failed");
  const auto stopped = wire_.Next();
  ASSERT_TRUE(stopped);
  EXPECT_EQ(NameOf(Sent{Sent::Kind::kSend, 0U, *stopped}), "result:17");
  // A trigger's: its motion's request and its index; no motion stopped.
  frame = NextFact();
  ASSERT_NE(frame, nullptr);
  late = frame->fact_as_late_failure();
  ASSERT_NE(late, nullptr);
  EXPECT_EQ(late->subject()->request_id(), 18U);
  ASSERT_TRUE(late->subject()->index().has_value());
  EXPECT_EQ(*late->subject()->index(), 1U);
  EXPECT_EQ(late->value()->stopped_request_id(), 0U);
}

// C3, C17 (R4): a closed run's route slots leave the link only after its
// `close_run` result, handed over before them, is on the link: the other
// scopes (owner routes, Stop records) keep their whole room meanwhile.
TEST_F(RingTest, AClosedRunsSlotsLeaveTheLinkAfterItsLastResult) {
  wire_.Connect(1U);  // owner route: 2 frames
  publisher_.RunOnce();
  ASSERT_NE(NextFact(), nullptr);  // the F19 baseline
  wire_.receiver().AddFrameSlots(2U);  // the run's route, at its open
  wire_.HoldWriter();
  ASSERT_TRUE(publisher_.Answer(ResultFrame(9U)));  // `close_run`'s result
  publisher_.ReleaseFrameSlots(2U);
  // Every other scope fills its own room: the Stop records' and the owner's.
  const std::size_t others = cat::FactEdgeCapacity(L1Fact::stop_record, 0U) * 1U + 2U;
  for (std::size_t i = 0U; i < others; ++i)
    ASSERT_TRUE(wire_.receiver().Send(AcceptedFrame(100U + i)));
  publisher_.RunOnce();
  ASSERT_TRUE(wire_.Next().has_value());  // the held frame
  for (std::size_t i = 0U; i < others; ++i) {
    const auto frame = wire_.Next();
    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(NameOf(Sent{Sent::Kind::kSend, 0U, *frame}), "accepted:" + std::to_string(100U + i));
  }
  const auto result = wire_.Next();
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(NameOf(Sent{Sent::Kind::kSend, 0U, *result}), "result:9");
}

// C3, C17 (R4): a run at its structural maximum fits the frame slots its
// open adds: every leaf route its `accepted`, its request's queued facts
// and its `result`, and a Stop on the run's own route its
// `accepted` and `result`, while the Stop's records fill the Stop-ring room.
TEST_F(RingTest, ARunAtItsStructuralMaximumWithAStopFitsTheSlotsOfItsOpen) {
  constexpr std::size_t kRoutes = 3U;  // two leaf routes and a Stop's
  wire_.Connect(0U);
  publisher_.RunOnce();
  ASSERT_NE(NextFact(), nullptr);  // the F19 baseline
  wire_.receiver().AddFrameSlots(RunFrameSlots(kRoutes));  // as OpenRun
  wire_.HoldWriter();
  std::vector<std::string> expected;
  const auto send = [&](std::string frame) {
    expected.push_back(NameOf(Sent{Sent::Kind::kSend, 0U, frame}));
    return wire_.receiver().Send(std::move(frame));
  };
  using S = link::PlanningJobState;
  for (std::uint64_t leaf = 1U; leaf < kRoutes; ++leaf) {
    ASSERT_TRUE(send(AcceptedFrame(leaf)));
    // As many queued facts as a request can have (an armed motion's with its
    // triggers); stand-ins of the same frame count.
    for (std::size_t fact = 0U; fact < kQueuedFactFramesPerRoute; ++fact)
      ASSERT_TRUE(send(JobFactFrame(leaf, S::planning)));
    ASSERT_TRUE(send(ResultFrame(leaf)));
  }
  ASSERT_EQ(expected.size(), (kRoutes - 1U) * (2U + kQueuedFactFramesPerRoute));
  ASSERT_TRUE(send(AcceptedFrame(kRoutes)));  // the Stop
  // The Stop's records take the Stop-ring room (Capacities{1U}); stand-ins
  // of the same frame count, the queue counts frames, not kinds.
  for (std::uint32_t i = 0U; i < cat::FactEdgeCapacity(L1Fact::stop_record, 0U); ++i)
    ASSERT_TRUE(send(JobFactFrame(100U + i, S::accepted)));
  ASSERT_TRUE(send(ResultFrame(kRoutes)));
  ASSERT_TRUE(wire_.Next().has_value());  // the held frame
  for (const auto &name : expected) {
    const auto frame = wire_.Next();
    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(NameOf(Sent{Sent::Kind::kSend, 0U, *frame}), name);
  }
}

// One operation_prepared row as the journal stores it: `@ERROR@` is the error
// of a path that failed its collision check, in the two places a row holds one.
constexpr std::string_view kPreparedRow = R"json({"api_version":"manyforge.operation_journal_record.v11",
"intent":{"prepared_motion_diagnostics":[{"admitted_tcp_linear_speed_mps":0.15,
"deployment_maximum_tcp_linear_speed_mps":0.15,"joint_names":["joint1"],
"move_id":"80000000000000040000000000060002","participant_id":{"operation_id":11,"ordinal":1},
"planning_attempt_index":1,"prepared_contract_digest":"@DIGEST@","replan_error":"@ERROR@",
"requested_tcp_linear_speed_mps":null,"speed_check_frame_role_ids":["tcp"],
"trajectory_metrics":{"peak_abs_joint_acceleration_rad_s2":[0.5],
"peak_abs_joint_velocity_rad_s":[0.25],"peak_tcp_linear_speed_frame":"tcp",
"peak_tcp_linear_speed_mps":0.058799891236782545,"trajectory_duration_s":19.541048683864563}}],
"transition_reason":"subordinate_motion_prepared"},"operation_state":{"journal_capture_order":"6",
"operation_id":11,"operation_revision":1,
"participants":[{"capability_id":"execution.trajectory.execute",
"capability_provider_binding_id":null,"capability_provider_binding_revision":null,
"command_id":{"generation":1,"operation_id":11,"ordinal":1},"command_target_id":"arm",
"control_binding_id":"isaac_lite6_robot.arm.execution-trajectory-execute",
"control_binding_revision":"@DIGEST@","control_domain_id":"isaac_lite6_robot.arm.control",
"control_domain_revision":"@DIGEST@","controllable_component_id":"isaac_lite6_robot",
"execution_scope":{"node_attempt_id":6,"node_instance_id":"move_to_pick_approach"},
"participant_id":{"operation_id":11,"ordinal":1},"payload_kind":"motion","progress":0,
"resources":["isaac_lite6_robot.arm.coordinate.000000"],"state":"prepared","stop":null,
"terminal_error":"@ERROR@"}],"program_binding_id":"@DIGEST@","program_run_id":4,
"runtime_scale_generation":0,"state":"prepared","stop_event_id":null,
"updated_at_ns":694993611679270},"record_kind":"operation_prepared","result":null,
"runtime_scale_status":null})json";

std::string Replaced(std::string text, const std::string_view from, const std::string_view to) {
  for (auto at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size()))
    text.replace(at, from.size(), to);
  return text;
}

// History keeps the journal's row whole and checks it against the journal's
// digest: the typed row must give back exactly the stored bytes, whatever the
// length of its errors' lists.
TEST(OperationEventRow, KeepsItsErrorListsWhole) {
  namespace sj = link::schema_json;
  constexpr std::string_view first = R"json({"key":"snapshot_sync_duration_ns","value":"194"})json";
  constexpr std::string_view second = R"json({"key":"total_call_duration_ns","value":"203537"})json";
  const std::vector<std::pair<std::string, std::string>> lists{
      {"", ""},
      {R"json(,"raw_diagnostics":[])json", R"json("first_failure_joint_names":[],)json"},
      {R"json(,"raw_diagnostics":[)json" + std::string(first) + "]",
       R"json("first_failure_joint_names":["joint1"],)json"},
      {R"json(,"raw_diagnostics":[)json" + std::string(first) + "," + std::string(second) + "]",
       R"json("first_failure_joint_names":["joint1","joint2","joint3","joint4","joint5","joint6"],)json"},
  };
  for (const auto &[raw_diagnostics, joint_names] : lists) {
    SCOPED_TRACE(raw_diagnostics);
    const auto error = R"json({"code":"validation_collision","details":{"collision_result":{"in_collision":true)json" +
                       raw_diagnostics + R"json(,"waypoint_index":282},"first_failing_waypoint":282,)json" + joint_names +
                       R"json("workers_used":4},"producer":"kernel"})json";
    core::OperationJournalEventDTO event{};
    event.sequence = 110U;
    event.record_kind = "operation_prepared";
    event.operation_id.emplace(11U);
    event.operation_revision.emplace(1U);
    auto stored = Replaced(std::string(kPreparedRow), "\n", "");
    stored = Replaced(std::move(stored), "@DIGEST@", "sha256:" + std::string(64U, 'a'));
    stored = Replaced(std::move(stored), "\"@ERROR@\"", error);
    event.payload_json = content_identity::canonical_json(content_identity::parse_canonical_json(stored));
    event.payload_digest = content_identity::sha256_digest(event.payload_json);

    flatbuffers::FlatBufferBuilder fbb;
    fbb.Finish(typed_values::WriteOperationEvent(fbb, event));
    const auto row = sj::ToCanonicalValue(flatbuffers::GetRoot<flatbuffers::Table>(fbb.GetBufferPointer()),
                                          sj::TableIndex("OperationEvent"));
    const auto payload = content_identity::canonical_json(*row.find_object_member("payload"));
    EXPECT_EQ(payload, event.payload_json);
    EXPECT_EQ(content_identity::sha256_digest(payload), event.payload_digest);
  }
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail::engine_facts
