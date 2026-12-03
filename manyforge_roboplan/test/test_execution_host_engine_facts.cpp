// The execution host's pushed facts on L1 (S1.6; engine-receiver contract §4,
// D17, D8; model E6, E11, E12, §2.8). Gaps 7 (edge waits and short pulses,
// receiver side: the watch is kept at its source, pushed once) and 12 (facts
// for Stop recording: the full assessment, the node mask, the Stop record).
// Ordering R1, R3, R4, R5, R7 on one connection. Memory only: a fake source
// stands in for the Kernel's reads and a recording sink for the link;
// iterations run on the test thread (RunOnce), so no wait, sleep or clock.
// OD-456: facts are read only where a source marked its kind; the test marks
// what it changed (`Changed`), as the Kernel's sections and the host's
// sources do.
#include "execution_host_engine_facts.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend::host_detail::engine_facts {
namespace {

namespace el = manyforge::engine_link;
using Object = CanonicalValue::Object;

CanonicalValue N(const double value) { return CanonicalValue(value); }
CanonicalValue S(const char *text) { return CanonicalValue(text); }

/// One frame the publisher handed to the link.
struct Sent {
  std::string type;  // accepted | result | refusal | fact
  std::string fact;
  std::uint64_t request_id{};
  Object subject;
  Object value;
};

/// The fake Kernel: memory the test changes between iterations.
struct FakeKernel {
  Object cell{{"latched", CanonicalValue(false)}};
  std::optional<std::uint64_t> run{3U};
  Object scope{{"hold_revision", N(1)}};
  std::optional<std::uint64_t> last_stop;
  std::map<std::uint64_t, Object> stops;
  std::vector<std::uint64_t> stop_reads;
  std::map<std::uint64_t, Object> operations;
  std::map<std::string, Object> rules;
  std::vector<SubjectValue> system_values;
  std::map<std::string, Object> jobs;
  /// F18's baseline: every gripper's current status.
  std::vector<SubjectValue> gripper_statuses;
  /// F19's value.
  std::optional<Object> reset_position;
  /// Called inside the cut's first read (a hand-off racing the cut).
  std::function<void()> during_cut;
  /// Called inside the cut's rule read, after its F3 read (a Kernel change
  /// and a hand-off racing the rest of the cut).
  std::function<void()> after_scope;
  /// Reads per source (OD-456: only marked kinds are read).
  std::map<std::string, int> reads;
};

class FactsTest : public ::testing::Test {
 protected:
  FactsTest()
      : publisher_(
            Source{
                [this]() -> std::optional<Object> {
                  ++kernel_.reads["cell"];
                  if (kernel_.during_cut) std::exchange(kernel_.during_cut, nullptr)();
                  return kernel_.cell;
                },
                [this] {
                  ++kernel_.reads["run_scope"];
                  RunScopeRead read;
                  read.program_run_id = kernel_.run;
                  read.value = kernel_.scope;
                  read.last_stop_event_id = kernel_.last_stop;
                  return read;
                },
                [this](const std::uint64_t id) -> std::optional<Object> {
                  ++kernel_.reads["stop"];
                  kernel_.stop_reads.push_back(id);
                  const auto found = kernel_.stops.find(id);
                  if (found == kernel_.stops.end()) return std::nullopt;
                  return found->second;
                },
                [this](const std::vector<std::uint64_t> &ids) {
                  ++kernel_.reads["operations"];
                  std::vector<std::pair<std::uint64_t, Object>> rows;
                  for (const auto id : ids)
                    if (const auto found = kernel_.operations.find(id);
                        found != kernel_.operations.end())
                      rows.emplace_back(id, found->second);
                  return rows;
                },
                [this] {
                  ++kernel_.reads["rules"];
                  if (kernel_.after_scope) std::exchange(kernel_.after_scope, nullptr)();
                  return std::vector<std::pair<std::string, Object>>(kernel_.rules.begin(),
                                                                     kernel_.rules.end());
                },
                [this]() -> std::optional<std::vector<SubjectValue>> {
                  ++kernel_.reads["system_values"];
                  return kernel_.system_values;
                },
                [this] {
                  ++kernel_.reads["jobs"];
                  return std::vector<std::pair<std::string, Object>>(kernel_.jobs.begin(),
                                                                     kernel_.jobs.end());
                },
                [this]() -> std::optional<std::vector<SubjectValue>> {
                  ++kernel_.reads["gripper_statuses"];
                  return kernel_.gripper_statuses;
                },
                [this]() -> std::optional<Object> {
                  ++kernel_.reads["reset_position"];
                  return kernel_.reset_position;
                }},
            Sink{[this](const std::uint64_t id, Object value) {
                   sent_.push_back({"accepted", "", id, {}, std::move(value)});
                   return true;
                 },
                 [this](const std::uint64_t id, Object value) {
                   sent_.push_back({"result", "", id, {}, std::move(value)});
                   return true;
                 },
                 [this](const std::uint64_t id, el::LinkError error) {
                   sent_.push_back({"refusal", error.code, id, {}, {}});
                   return true;
                 },
                 [this](std::string fact, Object subject, Object value) {
                   sent_.push_back({"fact", std::move(fact), 0U, std::move(subject),
                                    std::move(value)});
                   return true;
                 }}) {
    // Marks a previous test left in the process's queue are not this one's.
    std::vector<core::ExecutionFactMarks::Mark> stale;
    static_cast<void>(core::execution_fact_marks().Take(stale));
  }

  /// A source changed `kinds` (OD-456): what the Kernel's section unlock or
  /// the host's source posts.
  static void Changed(const std::uint32_t kinds = core::kFactMarkAll) {
    core::execution_fact_marks().Post(kinds);
  }

  /// Two iterations (the second takes what was handed over during the
  /// first's reads); returns what was sent.
  std::vector<Sent> Drain() {
    publisher_.RunOnce();
    publisher_.RunOnce();
    return std::exchange(sent_, {});
  }

  /// "fact:<name>" or "<type>:<request>" per frame, for order checks.
  static std::vector<std::string> Names(const std::vector<Sent> &frames) {
    std::vector<std::string> names;
    for (const auto &frame : frames)
      names.push_back(frame.type == "fact" ? "fact:" + frame.fact
                                           : frame.type + ":" + std::to_string(frame.request_id));
    return names;
  }

  static std::size_t Count(const std::vector<Sent> &frames, const std::string_view fact) {
    std::size_t count = 0U;
    for (const auto &frame : frames) count += frame.type == "fact" && frame.fact == fact;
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
  EngineFactPublisher publisher_;
};

TEST_F(FactsTest, EverySubjectIsPushedOncePerChangeFromMemory) {
  kernel_.rules["door"] = Object{{"sequence", N(1)}, {"state", S("clear")}};
  kernel_.system_values.push_back(
      {Object{{"kind", S("active_tcp")},
              {"target", CanonicalValue(Object{{"component_id", S("arm")}})}},
       Object{{"entry", S("tool0")}, {"sequence", N(4)}}});
  auto first = Drain();
  EXPECT_EQ(Count(first, kCell), 1U);
  EXPECT_EQ(Count(first, kRunScope), 1U);
  EXPECT_EQ(Count(first, kRuleState), 1U);
  EXPECT_EQ(Count(first, kSystemValue), 1U);
  // Nothing changed: nothing is sent (latest per subject).
  EXPECT_TRUE(Drain().empty());
  kernel_.rules["door"] = Object{{"sequence", N(3)}, {"state", S("clear")}};
  Changed(core::kFactMarkRuleStates);
  const auto second = Drain();
  ASSERT_EQ(second.size(), 1U);
  EXPECT_EQ(second.front().fact, kRuleState);
  EXPECT_EQ(second.front().subject, (Object{{"rule_id", S("door")}}));
}

// OD-422 (2): F7 is sent for every change, in order, never coalesced to the
// latest value: two quick Active TCP changes between two cuts both arrive;
// the cut sends a subject only as its baseline, and never repeats a change.
TEST_F(FactsTest, TwoQuickActiveTcpChangesBothArriveInOrder) {
  const Object subject{{"kind", S("active_tcp")},
                       {"target", CanonicalValue(Object{{"component_id", S("arm")}})}};
  kernel_.system_values.push_back({subject, Object{{"entry", S("tool0")}, {"sequence", N(4)}}});
  auto baseline = Drain();
  EXPECT_EQ(Count(baseline, kSystemValue), 1U);
  // Two changes before the next cut; the cut already shows the second.
  publisher_.PushChange(kSystemValue, subject, Object{{"entry", S("tool1")}, {"sequence", N(5)}});
  publisher_.PushChange(kSystemValue, subject, Object{{"entry", S("tool2")}, {"sequence", N(6)}});
  kernel_.system_values.front().value = Object{{"entry", S("tool2")}, {"sequence", N(6)}};
  const auto frames = Drain();
  ASSERT_EQ(Count(frames, kSystemValue), 2U);
  std::vector<double> sequences;
  for (const auto &frame : frames)
    if (frame.fact == kSystemValue) sequences.push_back(frame.value.back().second.as_number());
  EXPECT_EQ(sequences, (std::vector<double>{5.0, 6.0}));
  EXPECT_TRUE(Drain().empty());
  // A grasp loss is pushed for every occurrence too.
  const Object carrier{{"kind", S("grasp_lost")},
                       {"target", CanonicalValue(Object{{"command_target_id", S("g")},
                                                         {"component_id", S("arm")}})}};
  publisher_.PushChange(kSystemValue, carrier, Object{{"object", S("box")}, {"sequence", S("l1")}});
  publisher_.PushChange(kSystemValue, carrier, Object{{"object", S("box")}, {"sequence", S("l2")}});
  EXPECT_EQ(Count(Drain(), kSystemValue), 2U);
}

// OD-422 (1): F18's starting value comes from the cut, so a Wait for
// gripper status on a state reached before the engine connected answers at
// once; a change racing the cut arrives in revision order (an older one is
// never sent after a newer value), and later changes are pushed one by one.
TEST_F(FactsTest, AGripperStatusReachedBeforeConnectingIsTheCutsBaseline) {
  const Object gripper{{"command_target_id", S("hand")}, {"component_id", S("arm")}};
  const auto status = [](double revision, const char *state) {
    return Object{{"active_control_configuration_generation", N(2)},
                  {"active_control_configuration_id", S("config")},
                  {"command_id", N(9)},
                  {"generation", N(1)},
                  {"grasp_confirmed", CanonicalValue(nullptr)},
                  {"revision", N(revision)},
                  {"source_epoch", S("epoch")},
                  {"source_id", S("binding")},
                  {"source_revision", S("rev")},
                  {"state", S(state)}};
  };
  const auto revisions = [&](const std::vector<Sent> &frames) {
    std::vector<double> sent;
    for (const auto &frame : frames)
      if (frame.fact == kGripperStatus)
        for (const auto &[name, value] : frame.value)
          if (name == "revision") sent.push_back(value.as_number());
    return sent;
  };
  // Reached before the engine connected: the baseline sends it, with its
  // scope.
  kernel_.gripper_statuses.push_back({gripper, status(5, "completed")});
  // A change recorded before the baseline's read, handed over while it
  // runs: it goes first (it precedes the read's facts), then the newer
  // baseline: revision order.
  kernel_.during_cut = [&] { publisher_.PushChange(kGripperStatus, gripper, status(4, "executing")); };
  auto frames = Drain();
  EXPECT_EQ(revisions(frames), (std::vector<double>{4.0, 5.0}));
  const Sent *last = nullptr;
  for (const auto &frame : frames)
    if (frame.fact == kGripperStatus) {
      EXPECT_EQ(frame.subject, gripper);
      last = &frame;
    }
  // The cut's value, with its scope, is the one the subject ends on.
  ASSERT_NE(last, nullptr);
  EXPECT_EQ(last->value, status(5, "completed"));
  // Later changes, each pushed; a baseline read never resends or replaces
  // them.
  publisher_.PushChange(kGripperStatus, gripper, status(6, "executing"));
  publisher_.PushChange(kGripperStatus, gripper, status(7, "completed"));
  kernel_.gripper_statuses.front().value = status(7, "completed");
  Changed();
  EXPECT_EQ(revisions(Drain()), (std::vector<double>{6.0, 7.0}));
  // A change queued before a baseline read that is already newer: the
  // change goes first, then the read's newer value; the newer change
  // itself, pushed later, is not sent twice.
  publisher_.PushChange(kGripperStatus, gripper, status(8, "idle"));
  kernel_.gripper_statuses.front().value = status(9, "executing");
  Changed();
  EXPECT_EQ(revisions(Drain()), (std::vector<double>{8.0, 9.0}));
  publisher_.PushChange(kGripperStatus, gripper, status(9, "executing"));
  EXPECT_TRUE(revisions(Drain()).empty());
}

// R1: accepted < every fact naming the request < its one result; the
// request's own facts are read again just before its result.
TEST_F(FactsTest, AResultFollowsTheFactsOfItsOwnRequest) {
  static_cast<void>(Drain());
  kernel_.operations[41U] = Object{{"state", S("executing")}};
  publisher_.Accepted(5U, Object{{"operation_id", N(41)}});
  publisher_.BindOperation(5U, 41U);
  auto frames = Drain();
  EXPECT_EQ(Names(frames),
            (std::vector<std::string>{"accepted:5", "fact:operation_assessment"}));
  kernel_.operations[41U] = Object{{"state", S("completed")}};
  publisher_.Result(5U, Object{{"outcome", S("succeeded")}});
  frames = Drain();
  // The completed assessment precedes the result, though no cut ran first.
  ASSERT_GE(frames.size(), 2U);
  EXPECT_EQ(Names(frames).front(), "fact:operation_assessment");
  EXPECT_EQ(frames.front().value, (Object{{"state", S("completed")}}));
  EXPECT_EQ(Names(frames)[1], "result:5");
}

// R7 and D8: a watch met at its source is pushed once, right after it is
// bound; a release crossing a match still pushes the match before the
// result; nothing of the watch follows its result.
TEST_F(FactsTest, AMetWatchIsPushedOnceAndBeforeItsResult) {
  static_cast<void>(Drain());
  bool met = true;
  publisher_.Accepted(8U, Object{{"registration", N(1)}});
  publisher_.BindWatch(8U, [&]() -> std::optional<Object> {
    if (!met) return std::nullopt;
    return Object{{"trigger", S("edge")}, {"matched_sample", N(2)}};
  });
  auto frames = Drain();
  EXPECT_EQ(Names(frames), (std::vector<std::string>{"accepted:8", "fact:watch_matched"}));
  EXPECT_EQ(frames.back().subject, RequestSubject(8U));
  EXPECT_TRUE(Drain().empty());  // Kept, not pushed again.
  publisher_.Result(8U, Object{{"state", S("matched")}});
  EXPECT_EQ(Names(Drain()), (std::vector<std::string>{"result:8"}));

  // A release that crosses the match: met just before the release's result.
  met = false;
  publisher_.Accepted(9U, Object{{"registration", N(2)}});
  publisher_.BindWatch(9U, [&]() -> std::optional<Object> {
    if (!met) return std::nullopt;
    return Object{{"trigger", S("level")}, {"matched_sample", N(3)}};
  });
  EXPECT_EQ(Names(Drain()), (std::vector<std::string>{"accepted:9"}));
  met = true;
  publisher_.Result(9U, Object{{"state", S("matched")}});
  EXPECT_EQ(Names(Drain()), (std::vector<std::string>{"fact:watch_matched", "result:9"}));
}

// R4, E12: on one robot the commit decided before a Stop precedes the Stop's
// facts; the B node is the stopped one.
TEST_F(FactsTest, ACommitBeforeAStopPrecedesTheStopsFacts) {
  static_cast<void>(Drain());
  publisher_.PushElementFact(kCommit, Object{{"robot", S("arm")}},
                             Object{{"a_request_id", N(10)}, {"b_request_id", N(11)}});
  // The Stop lands in the Kernel after the commit was handed over.
  kernel_.last_stop = 1U;
  kernel_.stops[1U] = Object{{"state", S("pending")}};
  kernel_.scope = Object{{"hold_revision", N(2)}};
  Changed(core::kKernelFactMarks);
  const auto names = Names(Drain());
  EXPECT_LT(Index(names, "fact:commit"), Index(names, "fact:stop_record"));
  EXPECT_LT(Index(names, "fact:commit"), Index(names, "fact:run_scope"));
}

// R4, E12: the Stop decided first; the arm's `not_started` follows the Stop's
// facts (A is the stopped node); there is no commit.
TEST_F(FactsTest, AStopBeforeTheCommitPointPrecedesTheArmsNotStarted) {
  static_cast<void>(Drain());
  kernel_.last_stop = 1U;
  kernel_.stops[1U] = Object{{"state", S("pending")}};
  kernel_.scope = Object{{"hold_revision", N(2)}};
  Changed(core::kKernelFactMarks);
  publisher_.Result(11U, Object{{"outcome", S("not_started")}});
  const auto names = Names(Drain());
  EXPECT_EQ(Count(sent_, kCommit), 0U);
  EXPECT_LT(Index(names, "fact:stop_record"), Index(names, "result:11"));
  EXPECT_LT(Index(names, "fact:run_scope"), Index(names, "result:11"));
}

// R4 in the narrow window: the element hands over while the cut is being
// read. A commit (decided before the Stop the cut shows) goes before the
// cut's facts; a `not_started` (decided after it) after them.
TEST_F(FactsTest, HandOffsRacingTheCutKeepTheCommitStopOrder) {
  static_cast<void>(Drain());
  kernel_.last_stop = 1U;
  kernel_.stops[1U] = Object{{"state", S("complete")}};
  Changed(core::kKernelFactMarks);
  kernel_.during_cut = [&] {
    publisher_.PushElementFact(kCommit, Object{{"robot", S("arm")}}, Object{{"b", N(21)}});
    publisher_.Result(30U, Object{{"outcome", S("not_started")}});
  };
  const auto names = Names(Drain());
  EXPECT_LT(Index(names, "fact:commit"), Index(names, "fact:stop_record"));
  EXPECT_LT(Index(names, "fact:stop_record"), Index(names, "result:30"));
}

// R1, R3 (live Orin stop matrix r4 stop_all@pneumatic_gripper): the cut has
// read F3, then a Stop all holds the node and the pneumatic element, seeing
// that hold, ends its command `interrupted` and hands the result over while
// the cut is still being read. The result waits for the next cut: the F3
// showing the hold precedes it (before, it was sent after the stale cut and
// the engine took the interruption as the node's failure).
TEST_F(FactsTest, AResultDecidedAfterAChangeTheCutMissedFollowsTheNextCut) {
  static_cast<void>(Drain());
  kernel_.after_scope = [&] {
    kernel_.scope = Object{{"hold_revision", N(2)}};
    Changed(core::kKernelFactMarks);  // the hold's section unlock
    publisher_.Result(50U, Object{{"outcome", S("interrupted")}});
  };
  Changed(core::kKernelFactMarks);
  const auto frames = Drain();
  std::size_t scope_at = frames.size();
  std::size_t result_at = frames.size();
  for (std::size_t i = 0U; i < frames.size(); ++i) {
    const auto &frame = frames[i];
    if (frame.type == "fact" && frame.fact == "run_scope" && frame.value == Object{{"hold_revision", N(2)}})
      scope_at = std::min(scope_at, i);
    if (frame.type == "result" && frame.request_id == 50U) result_at = i;
  }
  ASSERT_LT(result_at, frames.size());
  ASSERT_LT(scope_at, frames.size());
  EXPECT_LT(scope_at, result_at);
}

// R5: an effect's failed result, then F16, then the stopped motion's
// `stopped_by_earlier_failure`, also when all three race the cut.
TEST_F(FactsTest, ALateFailureKeepsItsOrder) {
  static_cast<void>(Drain());
  Changed(core::kKernelFactMarks);
  kernel_.during_cut = [&] {
    publisher_.Result(40U, Object{{"outcome", S("failed")}});
    publisher_.PushElementFact(kLateFailure, RequestSubject(40U),
                               Object{{"stopped_request_id", N(39)}});
    publisher_.Result(39U, Object{{"outcome", S("stopped_by_earlier_failure")}});
  };
  const auto names = Names(Drain());
  EXPECT_LT(Index(names, "result:40"), Index(names, "fact:late_failure"));
  EXPECT_LT(Index(names, "fact:late_failure"), Index(names, "result:39"));
}

// Gap 12, E12: two Stops between two cuts each get their record, in event
// order; an open record is pushed again on each change and no more once
// complete.
TEST_F(FactsTest, EveryStopGetsItsRecordInEventOrder) {
  kernel_.last_stop = 1U;
  kernel_.stops[1U] = Object{{"state", S("pending")}, {"n", N(1)}};
  EXPECT_EQ(Count(Drain(), kStopRecord), 1U);
  kernel_.stops[1U] = Object{{"state", S("complete")}, {"n", N(1)}};
  kernel_.stops[2U] = Object{{"state", S("pending")}, {"n", N(2)}};
  kernel_.stops[3U] = Object{{"state", S("pending")}, {"n", N(3)}};
  kernel_.last_stop = 3U;
  Changed(core::kFactMarkStopRecords);
  const auto frames = Drain();
  std::vector<double> order;
  for (const auto &frame : frames)
    if (frame.fact == kStopRecord) order.push_back(frame.subject.front().second.as_number());
  EXPECT_EQ(order, (std::vector<double>{1, 2, 3}));
  // Event 1 is complete: not read again; 2 changes and is pushed again.
  kernel_.stop_reads.clear();
  kernel_.stops[2U] = Object{{"state", S("complete")}, {"n", N(2)}};
  Changed(core::kFactMarkStopRecords);
  const auto later = Drain();
  ASSERT_EQ(Count(later, kStopRecord), 1U);
  EXPECT_EQ(kernel_.stop_reads, (std::vector<std::uint64_t>{2, 3}));
}

// F9 only for jobs a request of the engine opened; never after its result.
TEST_F(FactsTest, JobStatesFollowTheirPlanRequest) {
  kernel_.jobs["job-other"] = Object{{"state", S("planning")}};
  static_cast<void>(Drain());
  kernel_.jobs["job-1"] = Object{{"state", S("planning")}};
  publisher_.Accepted(12U, Object{{"job_id", S("job-1")}});
  publisher_.BindPlanningJob(12U, "job-1");
  auto frames = Drain();
  EXPECT_EQ(Names(frames), (std::vector<std::string>{"accepted:12", "fact:job"}));
  EXPECT_EQ(frames.back().subject, RequestSubject(12U));
  kernel_.jobs["job-1"] = Object{{"state", S("done")}};
  publisher_.Result(12U, Object{{"planning_job", N(1)}});
  frames = Drain();
  EXPECT_EQ(Names(frames), (std::vector<std::string>{"fact:job", "result:12"}));
  kernel_.jobs["job-1"] = Object{{"state", S("cancelled")}};
  Changed(core::kFactMarkJobs);
  EXPECT_TRUE(Drain().empty());
}

// O20: the value source's ready fact, pushed once, when the probe says so.
TEST_F(FactsTest, AValueSourceReadyFactIsPushedOnceWhenTheSourceIsReady) {
  static_cast<void>(Drain());
  bool ready = false;
  publisher_.NoteValueSourcePending(3U, [&]() -> std::optional<Object> {
    if (!ready) return std::nullopt;
    return Object{{"reason", S("program_bb_cycle_not_observed")}};
  });
  EXPECT_TRUE(Drain().empty());
  ready = true;
  Changed(core::kFactMarkValueSources);
  const auto frames = Drain();
  ASSERT_EQ(frames.size(), 1U);
  EXPECT_EQ(frames.front().fact, kValueSourceReady);
  EXPECT_EQ(frames.front().subject, (Object{{"program_run_id", N(3)}}));
  EXPECT_TRUE(Drain().empty());
}

// O20: the run-less source between runs (run 0) gets its ready fact too,
// named by a null run so the engine tells it from a run's
// (runtime.py `_retry_pending_bbkey_sources` retried both kinds).
TEST_F(FactsTest, TheRunLessSourcesReadyFactNamesANullRun) {
  static_cast<void>(Drain());
  bool ready = false;
  publisher_.NoteValueSourcePending(0U, [&]() -> std::optional<Object> {
    if (!ready) return std::nullopt;
    return Object{};
  });
  EXPECT_TRUE(Drain().empty());
  ready = true;
  Changed(core::kFactMarkValueSources);
  const auto frames = Drain();
  ASSERT_EQ(frames.size(), 1U);
  EXPECT_EQ(frames.front().fact, kValueSourceReady);
  EXPECT_EQ(frames.front().subject, (Object{{"program_run_id", CanonicalValue()}}));
  EXPECT_TRUE(Drain().empty());
}

TEST_F(FactsTest, AnOperationBoundDuringAReadCutGetsItsRunningAndStoppedAssessments) {
  Drain();
  kernel_.operations[52U] = Object{{"state", S("executing")},
                                    {"resident", CanonicalValue(true)},
                                    {"recovery_assessment", CanonicalValue(nullptr)}};
  kernel_.during_cut = [this] {
    publisher_.Accepted(15U, Object{});
    publisher_.BindOperation(15U, 52U);
  };
  Changed(core::kKernelFactMarks);

  const auto running = Drain();
  const auto names = Names(running);
  EXPECT_LT(Index(names, "accepted:15"), Index(names, "fact:operation_assessment"));
  EXPECT_EQ(Count(running, kOperationAssessment), 1U);

  // The operation remains resident and now has a completed Stop assessment.
  kernel_.operations[52U] = Object{{"state", S("stopped")},
                                    {"resident", CanonicalValue(true)},
                                    {"recovery_assessment", CanonicalValue(Object{{"revision", N(2)}})}};
  publisher_.Result(15U, Object{});
  const auto stopped = Drain();
  EXPECT_EQ(Count(stopped, kOperationAssessment), 1U);
  const auto stopped_names = Names(stopped);
  EXPECT_LT(Index(stopped_names, "fact:operation_assessment"), Index(stopped_names, "result:15"));
}

// A retired operation is no longer pushed, and a run no longer claimed has
// no scope fact.
TEST_F(FactsTest, RetiredSubjectsAreDropped) {
  kernel_.operations[50U] = Object{{"state", S("failed")}};
  publisher_.Accepted(13U, Object{});
  publisher_.BindOperation(13U, 50U);
  EXPECT_EQ(Count(Drain(), kOperationAssessment), 1U);
  kernel_.operations.erase(50U);
  kernel_.run.reset();
  Changed(core::kKernelFactMarks);
  EXPECT_TRUE(Drain().empty());
  kernel_.operations[50U] = Object{{"state", S("executing")}};
  Changed(core::kKernelFactMarks);
  EXPECT_TRUE(Drain().empty());  // Unbound.
}

// D17 (the run owner's held-before-admission case, B `stopped_unstarted`):
// an operation the Kernel retired gets one last F4 with `resident: false`,
// then it is no longer pushed.
TEST_F(FactsTest, ARetiredOperationGetsOneLastAssessmentWithResidentFalse) {
  kernel_.operations[51U] = Object{{"state", S("stopping")}, {"resident", CanonicalValue(true)}};
  publisher_.Accepted(14U, Object{});
  publisher_.BindOperation(14U, 51U);
  EXPECT_EQ(Count(Drain(), kOperationAssessment), 1U);
  kernel_.operations[51U] = Object{{"state", S("stopped")}, {"resident", CanonicalValue(false)}};
  Changed(core::kFactMarkOperations);
  const auto last = Drain();
  ASSERT_EQ(Count(last, kOperationAssessment), 1U);
  for (const auto &frame : last)
    if (frame.fact == kOperationAssessment) {
      bool retired = false;
      for (const auto &[name, member] : frame.value)
        retired = retired || (name == "resident" && member.is_bool() && !member.as_bool());
      EXPECT_TRUE(retired);
    }
  kernel_.operations[51U] = Object{{"state", S("stopped")}, {"resident", CanonicalValue(false)},
                                   {"changed", CanonicalValue(true)}};
  Changed(core::kFactMarkOperations);
  EXPECT_EQ(Count(Drain(), kOperationAssessment), 0U);  // unbound after its last F4
}

// F6: a rule an Apply dropped gets one last row, `installed: false` (the F4
// `resident: false` pattern), and is not pushed again; a rule installed again
// is pushed anew.
TEST_F(FactsTest, ADroppedRuleGetsOneLastRowWithInstalledFalse) {
  kernel_.rules["door"] = Object{{"installed", CanonicalValue(true)}, {"sequence", N(1)}, {"state", S("clear")}};
  EXPECT_EQ(Count(Drain(), kRuleState), 1U);
  kernel_.rules.erase("door");
  Changed(core::kFactMarkRuleStates);
  const auto last = Drain();
  ASSERT_EQ(Count(last, kRuleState), 1U);
  for (const auto &frame : last)
    if (frame.fact == kRuleState) {
      EXPECT_EQ(frame.subject, (Object{{"rule_id", S("door")}}));
      EXPECT_EQ(frame.value, (Object{{"installed", CanonicalValue(false)}}));
    }
  Changed(core::kFactMarkRuleStates);
  EXPECT_EQ(Count(Drain(), kRuleState), 0U);
  kernel_.rules["door"] = Object{{"installed", CanonicalValue(true)}, {"sequence", N(1)}, {"state", S("clear")}};
  Changed(core::kFactMarkRuleStates);
  EXPECT_EQ(Count(Drain(), kRuleState), 1U);
}

// F19 (OD-415 NM-6): the Reset-position capability is the cut's baseline,
// then pushed on every change, subject `{}`; a busy composition sends nothing.
TEST_F(FactsTest, TheResetPositionCapabilityIsABaselineThenEachChange) {
  const Object identity{{"application_start_id", S("0123456789abcdef")},
                        {"active_publication_generation", N(3)},
                        {"retained_bundle_id", S("bundle")},
                        {"graph_revision", S("graph")}};
  kernel_.reset_position = Object{{"available", CanonicalValue(true)},
                                  {"expected_deployment_identity", CanonicalValue(identity)},
                                  {"reason", CanonicalValue(nullptr)}};
  const auto first = Drain();
  ASSERT_EQ(Count(first, kResetPositionCapability), 1U);
  for (const auto &frame : first) {
    if (frame.fact == kResetPositionCapability) {
      EXPECT_TRUE(frame.subject.empty());
    }
  }
  Changed(core::kFactMarkResetCapability);
  EXPECT_EQ(Count(Drain(), kResetPositionCapability), 0U);  // unchanged
  kernel_.reset_position = Object{{"available", CanonicalValue(false)},
                                  {"expected_deployment_identity", CanonicalValue(identity)},
                                  {"reason", S("program_reset_position_disk_full")}};
  Changed(core::kFactMarkResetCapability);
  EXPECT_EQ(Count(Drain(), kResetPositionCapability), 1U);
  kernel_.reset_position.reset();  // composition busy: nothing
  Changed(core::kFactMarkResetCapability);
  EXPECT_EQ(Count(Drain(), kResetPositionCapability), 0U);
}

// OD-456: a mark reads only its kind. A met watch is read and sent; no
// other source is read (before: every wake read every source, and one of
// them cost 5-15 ms, C4).
TEST_F(FactsTest, AMarkReadsOnlyItsKind) {
  static_cast<void>(Drain());
  bool met = false;
  publisher_.Accepted(8U, Object{{"registration", N(1)}});
  publisher_.BindWatch(8U, [&]() -> std::optional<Object> {
    ++kernel_.reads["watch"];
    if (!met) return std::nullopt;
    return Object{{"trigger", S("level")}, {"matched_sample", N(2)}};
  });
  static_cast<void>(Drain());
  kernel_.reads.clear();
  met = true;
  Changed(core::kFactMarkWatches);
  const auto frames = Drain();
  EXPECT_EQ(Names(frames), (std::vector<std::string>{"fact:watch_matched"}));
  EXPECT_EQ(kernel_.reads, (std::map<std::string, int>{{"watch", 1}}));
}

// OD-456: the process change signal alone (a sample's age, an event-stream
// row) reads nothing and sends nothing.
TEST_F(FactsTest, AnUnmarkedChangeReadsNothing) {
  static_cast<void>(Drain());
  kernel_.reads.clear();
  kernel_.cell = Object{{"latched", CanonicalValue(true)}};
  core::execution_event_change_signal().Notify();
  EXPECT_TRUE(Drain().empty());
  EXPECT_TRUE(kernel_.reads.empty());
}

// OD-456, R3: the latest mark of a kind wins its position. F3 marked, a
// result handed over, then F3 marked again (a hold): the result goes first,
// then one F3 showing the hold (before: the read ran ahead of the result).
TEST_F(FactsTest, TheLatestMarkOfAKindWinsItsPosition) {
  static_cast<void>(Drain());
  Changed(core::kFactMarkRunScope);
  publisher_.Result(60U, Object{{"outcome", S("succeeded")}});
  kernel_.scope = Object{{"hold_revision", N(2)}};
  Changed(core::kFactMarkRunScope);
  const auto frames = Drain();
  EXPECT_EQ(Names(frames), (std::vector<std::string>{"result:60", "fact:run_scope"}));
  EXPECT_EQ(frames.back().value, (Object{{"hold_revision", N(2)}}));
}

// OD-456: within one Kernel section's mark the kinds go F8, F5, F3, F4 (the
// Stop record before the scope that names it). Kept from the cut's order.
TEST_F(FactsTest, OneSectionsKindsGoInTheFixedOrder) {
  kernel_.operations[70U] = Object{{"state", S("executing")}};
  publisher_.Accepted(17U, Object{});
  publisher_.BindOperation(17U, 70U);
  static_cast<void>(Drain());
  kernel_.cell = Object{{"latched", CanonicalValue(true)}};
  kernel_.last_stop = 4U;
  kernel_.stops[4U] = Object{{"state", S("pending")}};
  kernel_.scope = Object{{"hold_revision", N(5)}};
  kernel_.operations[70U] = Object{{"state", S("stopping")}};
  Changed(core::kKernelFactMarks);
  EXPECT_EQ(Names(Drain()),
            (std::vector<std::string>{"fact:cell", "fact:stop_record", "fact:run_scope",
                                      "fact:operation_assessment"}));
}

// OD-456: when marks were dropped (the queue's bound), every kind is read
// once and every changed subject sent; nothing is lost (facts are state).
TEST_F(FactsTest, DroppedMarksReadEveryKindOnce) {
  static_cast<void>(Drain());
  kernel_.cell = Object{{"latched", CanonicalValue(true)}};
  kernel_.rules["door"] = Object{{"sequence", N(2)}, {"state", S("tripped")}};
  for (std::size_t i = 0U; i <= core::ExecutionFactMarks::kCapacity; ++i)
    Changed(core::kFactMarkJobs);  // the overflow drops a later mark
  kernel_.reads.clear();
  const auto frames = Drain();
  EXPECT_EQ(Count(frames, kCell), 1U);
  EXPECT_EQ(Count(frames, kRuleState), 1U);
  EXPECT_EQ(kernel_.reads["cell"], 1);
  EXPECT_EQ(kernel_.reads["rules"], 1);
}

// OD-456: once the engine link is held, every subject is sent anew (frames
// sent before the link was held were dropped by the link).
TEST_F(FactsTest, AResyncSendsEverySubjectAnew) {
  kernel_.rules["door"] = Object{{"sequence", N(1)}, {"state", S("clear")}};
  const auto baseline = Drain();
  ASSERT_EQ(Count(baseline, kCell), 1U);
  EXPECT_TRUE(Drain().empty());
  publisher_.Resync();
  const auto again = Drain();
  EXPECT_EQ(Count(again, kCell), 1U);
  EXPECT_EQ(Count(again, kRunScope), 1U);
  EXPECT_EQ(Count(again, kRuleState), 1U);
}

// E6, OD-456: a hand-off wakes the publisher's thread; no period.
TEST_F(FactsTest, AHandOffWakesThePublisherThread) {
  std::atomic_bool accepted{false};
  EngineFactPublisher threaded(
      Source{[] { return std::optional<Object>(); }, [] { return RunScopeRead{}; },
             [](std::uint64_t) { return std::optional<Object>(); },
             [](const std::vector<std::uint64_t> &) {
               return std::vector<std::pair<std::uint64_t, Object>>();
             },
             [] { return std::vector<std::pair<std::string, Object>>(); },
             [] { return std::optional<std::vector<SubjectValue>>(); },
             [] { return std::vector<std::pair<std::string, Object>>(); }, {}, {}},
      Sink{[&](std::uint64_t, Object) {
             accepted = true;
             return true;
           },
           [](std::uint64_t, Object) { return true; },
           [](std::uint64_t, el::LinkError) { return true; },
           [](std::string, Object, Object) { return true; }});
  threaded.Start();
  threaded.Accepted(1U, Object{});
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!accepted && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
  threaded.Stop();
  EXPECT_TRUE(accepted.load());
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail::engine_facts
