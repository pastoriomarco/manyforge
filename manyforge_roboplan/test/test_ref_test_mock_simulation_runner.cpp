// S2.8: reference tests of manyforge_behavior/tests/test_mock_simulation_runner.py,
// the execution host's half (O4; contract §3.1 `io.*` and the interrupt
// motions on the Mock lane): a node request carrying its input script
// (`mock_simulation`, today's `start_mock_io_node_simulation` request) has the
// script started first, then the request served without it, and the script
// ended (`end_mock_io_node_simulation`, the start's occurrence with its own
// schema) once the request has its result. A refused start is the request's
// refusal `mock_simulation_refused` with the start's reason, and nothing is
// done. The reference's lost-reply resends drop (D10: one kept connection).
//
// The router, the fake host and the bench are copied from
// test_ref_test_pneumatic_gripper_route.cpp (anonymous there).
#include "execution_host_engine_elements.hpp"


#include <gtest/gtest.h>
#include <manyforge_core/execution_event_change_signal.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend::host_detail::engine_elements {
namespace {

namespace el = manyforge::engine_link;
namespace er = engine_routing;
using Object = CanonicalValue::Object;
using namespace std::chrono_literals;

constexpr auto kBound = 5000ms;
constexpr std::uint64_t kRun = 7U;

const CanonicalValue *Find(const Object &object, std::string_view name) {
  for (const auto &[key, value] : object)
    if (key == name) return &value;
  return nullptr;
}
std::string Text(const Object &object, std::string_view name) {
  const auto *value = Find(object, name);
  return value && value->is_string() ? value->as_string() : std::string{};
}

/// One frame the router sent on L1.
struct Frame {
  enum Kind { kAccepted, kResult, kRefusal } kind{kResult};
  std::uint64_t request_id{};
  Object value;
  std::string code;
};

/// The link side: frames in send order, taken with a bounded wait.
class Link {
 public:
  er::EngineRequestRouter::Sink Sink() {
    return er::EngineRequestRouter::Sink{
        [this](std::uint64_t id, Object value) {
          Push(Frame{Frame::kAccepted, id, std::move(value), {}});
          return true;
        },
        [this](std::uint64_t id, Object value) {
          Push(Frame{Frame::kResult, id, std::move(value), {}});
          return true;
        },
        [this](std::uint64_t id, LinkError error) {
          Push(Frame{Frame::kRefusal, id, std::move(error.details), error.code});
          return true;
        },
        [](const std::string &) {}, [](const std::string &) {}};
  }
  /// The next frame for `request_id` (frames of other requests stay).
  std::optional<Frame> Next(std::uint64_t request_id) {
    std::unique_lock lock(mutex_);
    std::optional<Frame> found;
    ready_.wait_for(lock, kBound, [&] {
      for (auto it = frames_.begin(); it != frames_.end(); ++it) {
        if (it->request_id != request_id) continue;
        found = std::move(*it);
        frames_.erase(it);
        return true;
      }
      return false;
    });
    return found;
  }
  /// Every request id in send order so far (for order checks).
  std::vector<std::uint64_t> Order() {
    const std::lock_guard lock(mutex_);
    std::vector<std::uint64_t> ids;
    for (const auto &frame : sent_) ids.push_back(frame);
    return ids;
  }
  bool Silent(std::uint64_t request_id) {
    const std::lock_guard lock(mutex_);
    return std::none_of(frames_.begin(), frames_.end(),
                        [&](const Frame &frame) { return frame.request_id == request_id; });
  }

 private:
  void Push(Frame frame) {
    {
      const std::lock_guard lock(mutex_);
      sent_.push_back(frame.request_id);
      frames_.push_back(std::move(frame));
    }
    ready_.notify_all();
  }
  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<Frame> frames_;
  std::vector<std::uint64_t> sent_;
};

/// A gate a fake call blocks on until the test opens it (bounded).
class Gate {
 public:
  void Wait() {
    std::unique_lock lock(mutex_);
    entered_ = true;
    changed_.notify_all();
    EXPECT_TRUE(changed_.wait_for(lock, kBound, [this] { return open_; }));
  }
  bool Entered() {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, kBound, [this] { return entered_; });
  }
  void Open() {
    {
      const std::lock_guard lock(mutex_);
      open_ = true;
    }
    changed_.notify_all();
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  bool entered_{};
  bool open_{};
};

/// Today's Kernel and surface, scripted. Records every call.
class FakeHost final : public EngineHost {
 public:
  struct Call {
    std::string command;
    Lane lane{};
    Object members;
  };

  // Scripts.
  std::map<std::string, Answer> answers;              // by today's command
  std::uint64_t next_operation{100U};
  std::map<std::uint64_t, Object> ended;              // operation -> result
  std::map<std::uint64_t, Object> stops_complete;     // event -> result
  Gate *submit_gate{};
  Gate *valve_gate{};
  bool open_run_busy{};
  bool close_run_busy{};
  std::optional<Object> io_watch_met;
  std::optional<Object> rule_watch_met;
  PneumaticPlan plan;
  std::optional<LinkError> valve_refusal;
  bool inputs_wait_for_cancel{};
  bool grasp_evidence_value{true};
  std::optional<Object> servo_grasp_check;
  /// Null: the grasp read answers no evidence.
  std::optional<bool> servo_grasp_confirmed{true};
  /// The required-input wait, scripted per input (index in the plan's
  /// order); unset: met at once.
  std::function<Answer(std::size_t, std::stop_token)> await_input;
  Gate *read_gate{};
  /// Called when the logical position is recorded.
  std::function<void()> on_logical;

  // Records (guarded: lines and the pool call from their workers).
  std::vector<Call> Calls() {
    const std::lock_guard lock(mutex_);
    return calls_;
  }
  std::vector<std::string> Valves() {
    const std::lock_guard lock(mutex_);
    return valves_;
  }
  std::vector<std::uint64_t> cancelled_motions;
  std::vector<std::chrono::nanoseconds> dwells;
  std::vector<std::uint64_t> released_rule_watches;
  std::vector<std::uint64_t> released_run_rule_watches;

  Answer Run(std::string_view command, const Object &members, Lane lane,
             std::stop_token) noexcept override {
    {
      const std::lock_guard lock(mutex_);
      calls_.push_back(Call{std::string(command), lane, members});
    }
    if (command == "submit" && submit_gate != nullptr) submit_gate->Wait();
    const auto scripted = answers.find(std::string(command));
    if (scripted != answers.end()) return scripted->second;
    if (command == "submit") {
      const std::lock_guard lock(mutex_);
      return Object{{"accepted", CanonicalValue(Object{
                                     {"operation_id",
                                      CanonicalValue(static_cast<double>(next_operation++))},
                                     {"operation_revision", CanonicalValue(1.0)}})},
                    {"active_tcp", CanonicalValue(CanonicalValue::Array{})},
                    {"operations_change", CanonicalValue(3.0)}};
    }
    if (command == "stop" || command == "cell_stop" || command == "stop_program_run")
      return Object{{"accepted", CanonicalValue(Object{{"event_id", CanonicalValue(9.0)}})}};
    if (command == "register_io_watch")
      return Object{{"registration", CanonicalValue(Object{{"registration_id", CanonicalValue("1")}})},
                    {"result", CanonicalValue(Object{{"state", CanonicalValue("pending")}})}};
    if (command == "set_io_output")
      return Object{{"result", CanonicalValue(Object{{"outcome", CanonicalValue("succeeded")}})}};
    return Object{};
  }
  std::optional<Object> MotionEnd(std::uint64_t operation_id) noexcept override {
    const std::lock_guard lock(mutex_);
    const auto found = ended.find(operation_id);
    if (found == ended.end()) return std::nullopt;
    return found->second;
  }
  Answer CancelMotion(std::uint64_t operation_id, const Object &) noexcept override {
    const std::lock_guard lock(mutex_);
    cancelled_motions.push_back(operation_id);
    return Object{};
  }
  Answer StopPose(const CanonicalValue &, std::string_view component) noexcept override {
    return Object{{"component", CanonicalValue(std::string(component))},
                  {"tcp_pose", CanonicalValue(Object{{"z", CanonicalValue(0.25)}})}};
  }
  std::optional<Object> ServoGraspCheck(const Object &) noexcept override {
    return servo_grasp_check;
  }
  Answer ReadServoGrasp(const Object &) noexcept override {
    if (!servo_grasp_confirmed) return Object{{"confirmed", CanonicalValue(nullptr)}};
    return Object{{"confirmed", CanonicalValue(*servo_grasp_confirmed)}};
  }
  std::optional<Object> ControlEnd(std::uint64_t, const core::RequestKey &, std::uint64_t) noexcept override {
    return std::nullopt;
  }
  std::optional<Object> StopEnd(std::uint64_t event_id) noexcept override {
    const std::lock_guard lock(mutex_);
    const auto found = stops_complete.find(event_id);
    if (found == stops_complete.end()) return std::nullopt;
    return found->second;
  }
  Answer PlanJob(std::string_view, const Object &,
                 const std::function<void(Object)> &accepted, std::stop_token) noexcept override {
    accepted({{"planning_job", CanonicalValue(Object{{"job_id", CanonicalValue("pick-1")},
                                                      {"state", CanonicalValue("accepted")}})}});
    return Object{{"planning_job", CanonicalValue(Object{{"job_id", CanonicalValue("pick-1")},
                                                          {"state", CanonicalValue("planned")}})}};
  }
  Answer OpenRun(std::uint64_t, const Object &, er::RunCapacities &capacities) noexcept override {
    if (open_run_busy) return HostRefusal("apply_in_progress", "busy");
    capacities.any_node = 64U;
    capacities.run_scope = 64U;
    for (const auto *robot : {"r1", "g1"})
      capacities.addressed[er::ElementKey{er::ElementKind::kRobot, robot, "arm"}] = 64U;
    capacities.addressed[er::ElementKey{er::ElementKind::kIo, "io1", {}}] = 64U;
    return Object{{"program_run_id", CanonicalValue(static_cast<double>(kRun))}};
  }
  std::optional<LinkError> CloseRunGate() noexcept override {
    if (close_run_busy) return HostRefusal("apply_in_progress", "busy");
    return std::nullopt;
  }
  std::optional<LinkError> RetireRunOperations(std::uint64_t, std::stop_token) noexcept override {
    return std::nullopt;
  }
  Answer RegisterRuleWatch(std::uint64_t, std::string_view rule, std::string_view expected,
                           bool not_equal, bool edge) noexcept override {
    const std::lock_guard lock(mutex_);
    calls_.push_back(Call{"register_rule_state_watch", Lane::kStableKernel,
                          {{"edge", CanonicalValue(edge)},
                           {"not_equal", CanonicalValue(not_equal)},
                           {"expected", CanonicalValue(std::string(expected))},
                           {"rule", CanonicalValue(std::string(rule))}}});
    return Object{{"watch_id", CanonicalValue(5.0)}};
  }
  void ReleaseRuleWatch(std::uint64_t watch_id) noexcept override {
    released_rule_watches.push_back(watch_id);
  }
  void ReleaseRunRuleWatches(std::uint64_t run) noexcept override {
    released_run_rule_watches.push_back(run);
  }
  engine_facts::WatchRead RuleWatchReader(std::uint64_t) override {
    return [this] { return rule_watch_met; };
  }
  engine_facts::WatchRead IoWatchReader(const CanonicalValue &) override {
    return [this] { return io_watch_met; };
  }
  engine_facts::ReadyProbe ValueSourceProbe(std::uint64_t, const Object &) override {
    return [] { return std::optional<Object>{}; };
  }
  std::variant<PneumaticPlan, LinkError> ResolvePneumatic(std::uint64_t,
                                                          const Object &) noexcept override {
    return plan;
  }
  std::optional<LinkError> AdmitValves(const PneumaticPlan &) noexcept override {
    return std::nullopt;
  }
  bool NodeHeld(std::uint64_t, const el::NodeAddress &) noexcept override { return false; }
  Answer WriteValve(std::uint64_t, const el::NodeAddress &,
                    const PneumaticValve &valve) noexcept override {
    {
      const std::lock_guard lock(mutex_);
      valves_.push_back(valve.device + "/" + valve.signal.find_object_member("signal_name")->as_string() +
                        "=" + (valve.value ? "1" : "0"));
    }
    if (valve_gate != nullptr) valve_gate->Wait();
    if (valve_refusal) return *valve_refusal;
    return Object{{"outcome", CanonicalValue("succeeded")}};
  }
  Answer AwaitInput(std::uint64_t, const el::NodeAddress &, const PneumaticInput &,
                    std::stop_token cancel) noexcept override {
    std::size_t index = 0U;
    {
      const std::lock_guard lock(mutex_);
      index = awaited_++;
      valves_.push_back("input");
    }
    if (await_input) return await_input(index, cancel);
    if (!inputs_wait_for_cancel) return Object{{"met", CanonicalValue(true)}};
    std::mutex mutex;
    std::condition_variable_any changed;
    std::unique_lock lock(mutex);
    changed.wait_for(lock, cancel, kBound, [] { return false; });
    return Object{{"met", CanonicalValue(false)}};
  }
  Answer ReadInput(std::uint64_t, const el::NodeAddress &, const PneumaticInput &) noexcept override {
    {
      const std::lock_guard lock(mutex_);
      valves_.push_back("read");
    }
    if (read_gate != nullptr) read_gate->Wait();
    return Object{{"value", CanonicalValue(grasp_evidence_value)}};
  }
  Answer RecordLogicalPosition(const Object &, std::stop_token) noexcept override {
    if (on_logical) on_logical();
    const std::lock_guard lock(mutex_);
    valves_.push_back("logical");
    return Object{{"outcome", CanonicalValue("succeeded")}};
  }
  bool Dwell(std::chrono::nanoseconds dwell, std::stop_token cancel) noexcept override {
    {
      const std::lock_guard lock(mutex_);
      valves_.push_back("dwell");
    }
    dwells.push_back(dwell);
    return !cancel.stop_requested();
  }
  Answer Simulate(std::string_view, const Object &, std::stop_token) noexcept override {
    return HostRefusal("engine_request_not_available", "not wired");
  }

 private:
  std::mutex mutex_;
  std::vector<Call> calls_;
  /// Every step of a pneumatic command in its order: `<device>/<signal>=<0|1>`
  /// per valve, `input` per required input, `logical`, `dwell`, `read`.
  std::vector<std::string> valves_;
  std::size_t awaited_{0U};
};

/// The facts publisher's bindings, recorded.
struct Facts {
  std::mutex mutex;
  std::vector<std::pair<std::uint64_t, std::uint64_t>> operations;
  std::vector<std::uint64_t> watches;
  std::vector<std::string> jobs;
  std::vector<std::uint64_t> pending_sources;
  std::vector<std::uint64_t> closed_runs;
  FactHooks Hooks() {
    return FactHooks{
        [this](std::uint64_t request, std::uint64_t operation) {
          const std::lock_guard lock(mutex);
          operations.emplace_back(request, operation);
        },
        [this](std::uint64_t request, engine_facts::WatchRead) {
          const std::lock_guard lock(mutex);
          watches.push_back(request);
        },
        [this](std::uint64_t, std::string job) {
          const std::lock_guard lock(mutex);
          jobs.push_back(std::move(job));
        },
        [this](std::uint64_t run, engine_facts::ReadyProbe) {
          const std::lock_guard lock(mutex);
          pending_sources.push_back(run);
        },
        [this](std::uint64_t run) {
          const std::lock_guard lock(mutex);
          closed_runs.push_back(run);
        }};
  }
};

Object Kind(const char *kind) { return Object{{"kind", CanonicalValue(kind)}}; }

el::Request Req(std::uint64_t id, Object element, std::string command, Object members = {},
                std::optional<std::string> node = std::string("n1")) {
  el::Request request;
  request.request_id = id;
  request.program_run_id = kRun;
  if (node) request.node = el::NodeAddress{*node, 1U};
  request.element = std::move(element);
  request.command = std::move(command);
  request.members = std::move(members);
  return request;
}


/// The router, the tables and the fakes; the run is opened first.
class Bench : public ::testing::Test {
 protected:
  Bench()
      : elements_(host, facts.Hooks(), signal_),
        router(link.Sink(), elements_.Handlers(), 2U) {
    elements_.Attach(router);
  }
  void SetUp() override {
    router.Route(Req(1U, Kind("run"), "open_run", {}, std::nullopt));
    const auto opened = link.Next(1U);
    ASSERT_TRUE(opened);
    ASSERT_EQ(opened->kind, Frame::kResult);
  }
  Frame Expect(std::uint64_t id, Frame::Kind kind) {
    auto frame = link.Next(id);
    EXPECT_TRUE(frame) << "request " << id;
    if (!frame) return Frame{};
    EXPECT_EQ(frame->kind, kind) << "request " << id << " " << frame->code;
    return *frame;
  }
  std::string Refused(std::uint64_t id) { return Expect(id, Frame::kRefusal).code; }
  void End(std::uint64_t operation, const char *outcome, const char *state) {
    host.ended[operation] = Object{{"outcome", CanonicalValue(outcome)},
                                   {"state", CanonicalValue(state)}};
    static_cast<void>(elements_.Pump());
  }

  core::ExecutionEventChangeSignal signal_;
  FakeHost host;
  Facts facts;
  Link link;
  EngineElements elements_;
  er::EngineRequestRouter router;
};

Object Io() {
  return Object{{"component_id", CanonicalValue("io1")}, {"kind", CanonicalValue("io")}};
}

Object Signal(const char *name) {
  return Object{{"component_id", CanonicalValue("io1")}, {"signal_name", CanonicalValue(name)}};
}

/// The engine's script (node_actions.cpp `MockScript`).
Object Script(const char *index = "1") {
  return Object{
      {"schema_version", CanonicalValue("manyforge.mock_io_node_start.v3")},
      {"program_binding_id", CanonicalValue("binding-1")},
      {"claim_generation", CanonicalValue(3.0)},
      {"program_run_id", CanonicalValue(static_cast<double>(kRun))},
      {"node_instance_id", CanonicalValue("n1")},
      {"node_attempt_id", CanonicalValue(1.0)},
      {"node_start_index", CanonicalValue(index)},
      {"signals", CanonicalValue(CanonicalValue::Array{CanonicalValue(Object{
                      {"signal", CanonicalValue(Signal("ready"))},
                      {"start_value", CanonicalValue(false)},
                      {"change", CanonicalValue(nullptr)}})})}};
}

Object Accepted() {
  return Object{{"status", CanonicalValue("accepted")},
                {"node_start_index", CanonicalValue("1")},
                {"started_at_ns", CanonicalValue("1000000")},
                {"signals", CanonicalValue(CanonicalValue::Array{})}};
}

Object Read(bool scripted) {
  Object members{{"query", CanonicalValue(Object{{"kind", CanonicalValue("io_signal")},
                                                 {"signal", CanonicalValue(Signal("ready"))}})}};
  if (scripted) members.emplace_back("mock_simulation", CanonicalValue(Script()));
  return members;
}

std::vector<std::string> Commands(FakeHost &host) {
  std::vector<std::string> commands;
  for (const auto &call : host.Calls())
    if (call.command != "register_rule_state_watch") commands.push_back(call.command);
  return commands;
}

const FakeHost::Call *Last(FakeHost &host, const std::string &command, std::vector<FakeHost::Call> &calls) {
  calls = host.Calls();
  const FakeHost::Call *found = nullptr;
  for (const auto &call : calls)
    if (call.command == command) found = &call;
  return found;
}

using MockBench = Bench;


// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_one_send_per_attempt_before_the_action
// and ::test_an_instant_read_invokes_on_the_same_tick_after_the_ack (io_read):
// the script is started once, before the read; the read carries no script;
// the script ends after the read's result.
TEST_F(MockBench, OneStartBeforeTheReadThenItsEnd) {
  host.answers["start_mock_io_node_simulation"] = Accepted();
  router.Route(Req(2U, Io(), "query_target", Read(true)));
  EXPECT_NE(Find(Expect(2U, Frame::kResult).value, "mock_simulation"), nullptr);  // the START's answer
  EXPECT_EQ(Commands(host),
            (std::vector<std::string>{"start_mock_io_node_simulation", "query_target",
                                      "end_mock_io_node_simulation"}));
  std::vector<FakeHost::Call> calls;
  const auto *start = Last(host, "start_mock_io_node_simulation", calls);
  ASSERT_NE(start, nullptr);
  EXPECT_EQ(*Find(start->members, "request"), CanonicalValue(Script()));
  const auto &attribution = Find(start->members, "attribution")->as_object();
  EXPECT_EQ(Text(attribution, "transport"), "internal");
  const auto *read = Last(host, "query_target", calls);
  EXPECT_EQ(Find(read->members, "mock_simulation"), nullptr);
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_end_wire_is_the_start_occurrence_with_its_schema:
// the END is the START's occurrence (binding, claim, run, node, attempt,
// index) with `manyforge.mock_io_node_end.v2`, without the rows.
TEST_F(MockBench, TheEndIsTheStartsOccurrenceWithItsSchema) {
  host.answers["start_mock_io_node_simulation"] = Accepted();
  router.Route(Req(2U, Io(), "query_target", Read(true)));
  EXPECT_NE(Find(Expect(2U, Frame::kResult).value, "mock_simulation"), nullptr);  // the START's answer
  std::vector<FakeHost::Call> calls;
  const auto *end = Last(host, "end_mock_io_node_simulation", calls);
  ASSERT_NE(end, nullptr);
  Object expected{{"schema_version", CanonicalValue("manyforge.mock_io_node_end.v2")}};
  for (const auto &[name, value] : Script())
    if (name != "schema_version" && name != "signals") expected.emplace_back(name, value);
  EXPECT_EQ(*Find(end->members, "request"), CanonicalValue(expected));
  EXPECT_EQ(expected.size(), 7U);
}

// Spec 260: the acknowledged START's answer (its applied and inactive rows,
// `started_at_ns`) rides as `mock_simulation` on the request's first answer
// frame (a read's result, a watch's acceptance) and on no later one; a
// refused START is the request's refusal.
TEST_F(MockBench, TheAcknowledgedStartsAnswerRidesOnTheRequestsFirstAnswer) {
  Object answer = Accepted();
  for (auto &[name, value] : answer)
    if (name == "signals")
      value = CanonicalValue(CanonicalValue::Array{
          CanonicalValue(Object{{"signal", CanonicalValue(Signal("ready"))}, {"status", CanonicalValue("applied")}}),
          CanonicalValue(Object{{"signal", CanonicalValue(Signal("door"))}, {"status", CanonicalValue("inactive")}})});
  host.answers["start_mock_io_node_simulation"] = answer;
  router.Route(Req(2U, Io(), "query_target", Read(true)));
  const Frame read = Expect(2U, Frame::kResult);
  ASSERT_NE(Find(read.value, "mock_simulation"), nullptr);
  EXPECT_EQ(*Find(read.value, "mock_simulation"), CanonicalValue(answer));
  EXPECT_TRUE(link.Silent(2U));

  Object watch{{"request", CanonicalValue(Object{{"node_instance_id", CanonicalValue("n1")}})},
               {"mock_simulation", CanonicalValue(Script("2"))}};
  router.Route(Req(3U, Io(), "register_io_watch", watch));
  const Frame accepted = Expect(3U, Frame::kAccepted);
  ASSERT_NE(Find(accepted.value, "mock_simulation"), nullptr);
  EXPECT_NE(Find(accepted.value, "registration"), nullptr);  // its own value kept
  router.Route(Req(4U, Io(), "release_io_watch",
                   {{"registration", CanonicalValue(Object{{"registration_id", CanonicalValue("1")}})}}));
  EXPECT_EQ(Find(Expect(3U, Frame::kResult).value, "mock_simulation"), nullptr);
  Expect(4U, Frame::kResult);

  host.answers["start_mock_io_node_simulation"] =
      HostRefusal("mock_simulation_stale", "stale", {{"reason", CanonicalValue("mock_simulation_stale")}});
  router.Route(Req(5U, Io(), "query_target", Read(true)));
  const Frame start_refused = Expect(5U, Frame::kRefusal);
  EXPECT_EQ(start_refused.code, "mock_simulation_refused");
  EXPECT_EQ(Find(start_refused.value, "mock_simulation"), nullptr);  // no START acknowledged
  EXPECT_TRUE(link.Silent(5U));

  // A request refused after its START was acknowledged names the START in
  // its refusal's details.
  host.answers["start_mock_io_node_simulation"] = answer;
  host.answers["query_target"] = HostRefusal("io_source_unavailable", "no reading", {});
  router.Route(Req(6U, Io(), "query_target", Read(true)));
  const Frame refused = Expect(6U, Frame::kRefusal);
  EXPECT_EQ(refused.code, "io_source_unavailable");
  ASSERT_NE(Find(refused.value, "mock_simulation"), nullptr);
  EXPECT_EQ(*Find(refused.value, "mock_simulation"), CanonicalValue(answer));
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_an_empty_or_absent_mock_simulation_sends_nothing
TEST_F(MockBench, ARequestWithoutAScriptMakesNoMockCall) {
  router.Route(Req(2U, Io(), "query_target", Read(false)));
  Expect(2U, Frame::kResult);
  EXPECT_EQ(Commands(host), (std::vector<std::string>{"query_target"}));
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_a_closed_refusal_fails_the_node_without_acting
// and ::test_native_port_maps_a_closed_refusal, ::test_wire_error_keeps_its_code_and_details:
// a refused start is the request's `mock_simulation_refused`, nothing is
// done and nothing ended.
TEST_F(MockBench, AClosedRefusalFailsTheRequestWithoutActing) {
  host.answers["start_mock_io_node_simulation"] =
      HostRefusal("mock_simulation_stale", "Node Mock simulation start conflicts with its current attempt",
                  {{"reason", CanonicalValue("mock_simulation_stale")}});
  router.Route(Req(2U, Io(), "query_target", Read(true)));
  EXPECT_EQ(Refused(2U), "mock_simulation_refused");
  EXPECT_EQ(Commands(host), (std::vector<std::string>{"start_mock_io_node_simulation"}));
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_a_refused_end_stays_pending_and_is_resent_until_acked
// (its `unsupported_capability` parameter, for the START): an I/O service
// without node Mock simulation (iio_signal_service.hpp's default) refuses
// the start; the request is `mock_simulation_refused` and nothing is read.
TEST_F(MockBench, AServiceWithoutMockSimulationRefusesTheScriptAndReadsNothing) {
  host.answers["start_mock_io_node_simulation"] =
      HostRefusal("unsupported_capability", "this run's I/O has no Mock simulation",
                  {{"reason", CanonicalValue("io_signal_service_unavailable")}});
  router.Route(Req(2U, Io(), "query_target", Read(true)));
  EXPECT_EQ(Refused(2U), "mock_simulation_refused");
  EXPECT_EQ(Commands(host), (std::vector<std::string>{"start_mock_io_node_simulation"}));
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_wire_refuses_a_start_ack_that_accepts_nothing:
// an acknowledgement that accepts nothing is no start.
TEST_F(MockBench, AStartAcknowledgementThatAcceptsNothingIsRefused) {
  Object superseded = Accepted();
  for (auto &[name, value] : superseded)
    if (name == "status") value = CanonicalValue("superseded");
  host.answers["start_mock_io_node_simulation"] = superseded;
  router.Route(Req(2U, Io(), "query_target", Read(true)));
  EXPECT_EQ(Refused(2U), "mock_simulation_refused");
  EXPECT_EQ(Commands(host), (std::vector<std::string>{"start_mock_io_node_simulation"}));
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_end_is_sent_once_when_the_attempt_ends
// (io_wait): a watch's script ends at the watch's release, once; running is
// no end.
TEST_F(MockBench, AWatchsScriptEndsOnceAtItsRelease) {
  host.answers["start_mock_io_node_simulation"] = Accepted();
  Object watch{{"request", CanonicalValue(Object{{"node_instance_id", CanonicalValue("n1")}})},
               {"mock_simulation", CanonicalValue(Script())}};
  router.Route(Req(2U, Io(), "register_io_watch", watch));
  EXPECT_NE(Find(Expect(2U, Frame::kAccepted).value, "mock_simulation"), nullptr);  // the START's answer
  EXPECT_EQ(Commands(host), (std::vector<std::string>{"start_mock_io_node_simulation", "register_io_watch"}));
  router.Route(Req(3U, Io(), "release_io_watch",
                   {{"registration", CanonicalValue(Object{{"registration_id", CanonicalValue("1")}})}}));
  Expect(2U, Frame::kResult);
  Expect(3U, Frame::kResult);
  const auto commands = Commands(host);
  EXPECT_EQ(std::count(commands.begin(), commands.end(), "end_mock_io_node_simulation"), 1);
}

// OD-423 with O4 (engine node_actions.cpp WaitForInputAction::ResumeAfterHalt):
// a watch registered again after a Halt keeps its attempt's running script
// (the Halt paused it): no END at the release that says so, the next
// registration of the same attempt starts nothing and ends it at its own
// release. The releases are the run owner's requests (AfterResult,
// EventLoop::SendOwnerRequest): as on the wire, they name the run but no
// node; the script is kept by the released watch's own attempt.
TEST_F(MockBench, AScriptIsKeptAcrossAWatchRegisteredAgainAfterAHalt) {
  host.answers["start_mock_io_node_simulation"] = Accepted();
  Object watch{{"request", CanonicalValue(Object{{"node_instance_id", CanonicalValue("n1")}})},
               {"mock_simulation", CanonicalValue(Script())}};
  router.Route(Req(2U, Io(), "register_io_watch", watch));
  EXPECT_NE(Find(Expect(2U, Frame::kAccepted).value, "mock_simulation"), nullptr);  // the START's answer
  router.Route(Req(3U, Io(), "release_io_watch",
                   {{"registration", CanonicalValue(Object{{"registration_id", CanonicalValue("1")}})},
                    {"keep_mock_simulation", CanonicalValue(true)}},
                   std::nullopt));
  Expect(2U, Frame::kResult);
  Expect(3U, Frame::kResult);
  auto commands = Commands(host);
  EXPECT_EQ(std::count(commands.begin(), commands.end(), "end_mock_io_node_simulation"), 0);
  router.Route(Req(4U, Io(), "register_io_watch",
                   {{"request", CanonicalValue(Object{{"node_instance_id", CanonicalValue("n1")}})}}));
  Expect(4U, Frame::kAccepted);
  router.Route(Req(5U, Io(), "release_io_watch",
                   {{"registration", CanonicalValue(Object{{"registration_id", CanonicalValue("1")}})}},
                   std::nullopt));
  Expect(4U, Frame::kResult);
  Expect(5U, Frame::kResult);
  commands = Commands(host);
  EXPECT_EQ(std::count(commands.begin(), commands.end(), "start_mock_io_node_simulation"), 1);
  EXPECT_EQ(std::count(commands.begin(), commands.end(), "end_mock_io_node_simulation"), 1);
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_end_is_sent_once_when_the_attempt_ends
// (interrupt_motion): an interrupt motion's script starts before its Start
// and ends with the operation.
TEST_F(MockBench, AnInterruptMotionsScriptEndsWithItsOperation) {
  host.answers["start_mock_io_node_simulation"] = Accepted();
  Object robot{{"command_target_id", CanonicalValue("arm")},
               {"component_id", CanonicalValue("r1")},
               {"kind", CanonicalValue("robot")}};
  router.Route(Req(2U, robot, "submit",
                   {{"operation", CanonicalValue(Object{})}, {"mock_simulation", CanonicalValue(Script())}}));
  EXPECT_NE(Find(Expect(2U, Frame::kAccepted).value, "mock_simulation"), nullptr);  // the START's answer
  auto commands = Commands(host);
  ASSERT_EQ(commands.size(), 2U);
  EXPECT_EQ(commands[0], "start_mock_io_node_simulation");
  EXPECT_EQ(commands[1], "submit");
  std::vector<FakeHost::Call> calls;
  EXPECT_EQ(Find(Last(host, "submit", calls)->members, "mock_simulation"), nullptr);
  End(100U, "succeeded", "completed");
  Expect(2U, Frame::kResult);
  commands = Commands(host);
  EXPECT_EQ(std::count(commands.begin(), commands.end(), "end_mock_io_node_simulation"), 1);
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_a_run_ends_once_its_pending_end_was_sent
// (the run's teardown): a script still running when the run closes is ended.
TEST_F(MockBench, CloseRunEndsAScriptStillRunning) {
  host.answers["start_mock_io_node_simulation"] = Accepted();
  Object watch{{"request", CanonicalValue(Object{{"node_instance_id", CanonicalValue("n1")}})},
               {"mock_simulation", CanonicalValue(Script())}};
  router.Route(Req(2U, Io(), "register_io_watch", watch));
  EXPECT_NE(Find(Expect(2U, Frame::kAccepted).value, "mock_simulation"), nullptr);  // the START's answer
  router.Route(Req(3U, Kind("run"), "close_run", {}, std::nullopt));
  Expect(3U, Frame::kAccepted);
  Expect(3U, Frame::kResult);
  const auto commands = Commands(host);
  EXPECT_EQ(std::count(commands.begin(), commands.end(), "end_mock_io_node_simulation"), 1);
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
