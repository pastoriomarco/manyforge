// S2.8: reference tests of manyforge_behavior/tests/test_pneumatic_gripper_route.py
// ported to the execution host's gripper element (S1.7; D22, O3, O17): the
// pneumatic command is one `gripper_command` request; the element writes its
// valves in order, waits for the required inputs, records the logical
// position, runs the dwell still owed and reads a Close's grasp evidence,
// then answers once. The reference's per-step owner calls, watch tokens and
// the run's sender drop (D22); each test keeps its result.
//
// The router, the fake host and the bench are copied from
// test_execution_host_engine_elements.cpp (anonymous there), with three
// additions: the dwell and the grasp read are recorded in the step order,
// the required-input wait is scriptable, the grasp read can be gated, and a
// servo grasp read can answer no evidence (null).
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
          Push(Frame{Frame::kRefusal, id, {}, error.code});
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
  /// The level each read answers, scripted per read (index in read order);
  /// unset: `grasp_evidence_value`.
  std::function<bool(std::size_t)> read_input;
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
    std::size_t index = 0U;
    {
      const std::lock_guard lock(mutex_);
      index = read_++;
      valves_.push_back("read");
    }
    if (read_gate != nullptr) read_gate->Wait();
    return Object{{"value", CanonicalValue(read_input ? read_input(index) : grasp_evidence_value)}};
  }
  Answer RecordLogicalPosition(const Object &, std::stop_token) noexcept override {
    if (on_logical) on_logical();
    const std::lock_guard lock(mutex_);
    valves_.push_back("logical");
    // The completed logical operation (acknowledged by the element at its
    // revision).
    return Object{{"operation_id", CanonicalValue(100.0)},
                  {"outcome", CanonicalValue("succeeded")},
                  {"operation", CanonicalValue(Object{
                                    {"operation_id", CanonicalValue(100.0)},
                                    {"operation_revision", CanonicalValue(2.0)},
                                    {"participants", CanonicalValue(CanonicalValue::Array{
                                                         CanonicalValue(Object{{"state", CanonicalValue("completed")}})})},
                                    {"state", CanonicalValue("completed")}})}};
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
  std::size_t read_{0U};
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

Object Gripper() {
  return Object{{"command_target_id", CanonicalValue("arm")},
                {"component_id", CanonicalValue("g1")},
                {"kind", CanonicalValue("gripper")}};
}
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

Object Cancel(std::uint64_t target) {
  return Object{{"target_request_id", CanonicalValue(static_cast<double>(target))}};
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
    static_cast<void>(PumpUntilEnded());
  }
  /// End passes until one ends something, within the bench's bound: the
  /// host answers `accepted` before it keeps the request, and the Kernel's
  /// change signal after the keep wakes the next pass (as the ends thread).
  bool PumpUntilEnded() {
    const auto deadline = std::chrono::steady_clock::now() + kBound;
    while (true) {
      const auto seen = signal_.Generation();
      if (elements_.Pump()) return true;
      if (std::chrono::steady_clock::now() >= deadline) return false;
      static_cast<void>(signal_.WaitAfter(seen, deadline, {}));
    }
  }

  core::ExecutionEventChangeSignal signal_;
  FakeHost host;
  Facts facts;
  Link link;
  EngineElements elements_;
  er::EngineRequestRouter router;
};

Object GripperCommand(const char *position, double dwell) {
  // The logical command as the engine builds it: its operation's request key.
  return Object{{"logical_operation",
                 CanonicalValue(Object{
                     {"attribution", CanonicalValue(Object{})},
                     {"operation", CanonicalValue(Object{
                                       {"request_context",
                                        CanonicalValue(Object{
                                            {"request_key", CanonicalValue("4000000000000004000000000000000a")},
                                            {"source_label", CanonicalValue("manyforge_behavior")}})}})}})},
                {"position", CanonicalValue(position)},
                {"remaining_dwell_s", CanonicalValue(dwell)},
                {"target", CanonicalValue(Object{{"command_target_id", CanonicalValue("arm")},
                                                 {"component_id", CanonicalValue("g1")}})}};
}

/// Two valves (valve_a false, valve_b true), `inputs` required inputs, and
/// a Close's grasp evidence when `grasp`.
PneumaticPlan Plan(std::size_t inputs, bool grasp) {
  PneumaticPlan plan;
  for (const auto &[signal, value] : std::vector<std::pair<const char *, bool>>{
           {"valve_a", false}, {"valve_b", true}}) {
    plan.valves.push_back(PneumaticValve{
        CanonicalValue(Object{{"component_id", CanonicalValue("io1")},
                              {"signal_name", CanonicalValue(signal)}}),
        "io1", value});
  }
  for (std::size_t i = 0U; i < inputs; ++i)
    plan.inputs.push_back(PneumaticInput{CanonicalValue(Object{}), true});
  if (grasp) plan.grasp_evidence = PneumaticInput{CanonicalValue(Object{}), true};
  return plan;
}

std::size_t Steps(const std::vector<std::string> &steps, const std::string &step) {
  return static_cast<std::size_t>(std::count(steps.begin(), steps.end(), step));
}

using Steps_t = std::vector<std::string>;

// CHANGED-BY D22 test_pneumatic_gripper_route.py::test_valves_are_written_before_waits_and_logical_completion:
// one request: the valves in order, then the required inputs watched, then
// read again in order (the reference's `read closed`, `read part`), then the
// logical position; one result.
TEST_F(Bench, ValvesAreWrittenBeforeWaitsAndLogicalCompletion) {
  host.plan = Plan(2U, false);
  router.Route(Req(300U, Gripper(), "gripper_command", GripperCommand("close", 0.0)));
  Expect(300U, Frame::kAccepted);
  const auto result = Expect(300U, Frame::kResult);
  EXPECT_EQ(Text(result.value, "outcome"), "succeeded");
  EXPECT_EQ(host.Valves(),
            (Steps_t{"io1/valve_a=0", "io1/valve_b=1", "input", "input", "read", "read", "logical"}));
}

// KEEP-AS-REFERENCE test_pneumatic_gripper_route.py::test_confirmation_rewatches_changed_input_without_rewriting_valves:
// an input the confirmation reads changed is watched again; the logical
// position is recorded only while every required input holds; the valves
// are written once.
TEST_F(Bench, ConfirmationRewatchesChangedInputWithoutRewritingValves) {
  host.plan = Plan(2U, false);
  // Both inputs are met when watched; the confirmation reads `closed`, then
  // `part`, which dropped meanwhile: `part` is watched again (it holds
  // again), then both are read again (`read closed` twice).
  std::atomic<bool> part{true};
  std::atomic<bool> part_at_logical{false};
  host.await_input = [&part](std::size_t index, std::stop_token) -> Answer {
    if (index == 2U) part = true;  // watched again: it holds again
    return Object{{"met", CanonicalValue(true)}};
  };
  host.read_input = [&part](std::size_t index) {
    if (index == 1U) part = false;  // `part` dropped after it was watched
    return index % 2U == 0U ? true : part.load();
  };
  host.on_logical = [&] { part_at_logical = part.load(); };
  router.Route(Req(310U, Gripper(), "gripper_command", GripperCommand("close", 0.0)));
  Expect(310U, Frame::kAccepted);
  const auto result = Expect(310U, Frame::kResult);
  EXPECT_EQ(Text(result.value, "outcome"), "succeeded");
  EXPECT_TRUE(part_at_logical.load());
  const auto steps = host.Valves();
  EXPECT_EQ(Steps(steps, "io1/valve_a=0") + Steps(steps, "io1/valve_b=1"), 2U);
  EXPECT_EQ(Steps(steps, "input"), 3U);
  EXPECT_EQ(Steps(steps, "read"), 4U);
}

// KEEP-AS-REFERENCE test_pneumatic_gripper_route.py::test_input_wait_zero_has_no_deadline_positive_expires
// (dwell 0): an unmet input with no dwell keeps the command running; no
// logical position.
TEST_F(Bench, InputWaitWithZeroDwellHasNoDeadline) {
  host.plan = Plan(1U, false);
  host.inputs_wait_for_cancel = true;
  router.Route(Req(320U, Gripper(), "gripper_command", GripperCommand("close", 0.0)));
  Expect(320U, Frame::kAccepted);
  EXPECT_TRUE(link.Silent(320U));
  EXPECT_EQ(Steps(host.Valves(), "logical"), 0U);
  router.Route(Req(321U, Gripper(), "cancel", Cancel(320U)));
  Expect(321U, Frame::kResult);
  EXPECT_EQ(Text(Expect(320U, Frame::kResult).value, "outcome"), "interrupted");
}

// KEEP-AS-REFERENCE test_pneumatic_gripper_route.py::test_input_wait_zero_has_no_deadline_positive_expires
// (dwell 0.5): the input wait of a command with a positive dwell expires:
// the command fails without a logical position.
TEST_F(Bench, InputWaitWithPositiveDwellExpires) {
  host.plan = Plan(1U, false);
  host.await_input = [](std::size_t, std::stop_token cancel) -> Answer {
    std::mutex mutex;
    std::condition_variable_any changed;
    std::unique_lock lock(mutex);
    changed.wait_for(lock, cancel, 2 * kBound, [] { return false; });
    return Object{{"met", CanonicalValue(false)}};
  };
  router.Route(Req(330U, Gripper(), "gripper_command", GripperCommand("close", 0.5)));
  Expect(330U, Frame::kAccepted);
  const auto expired = link.Next(330U);  // bounded (kBound)
  ASSERT_TRUE(expired.has_value());
  EXPECT_EQ(expired->kind, Frame::kResult);
  EXPECT_EQ(Text(expired->value, "outcome"), "failed");
  EXPECT_EQ(Steps(host.Valves(), "logical"), 0U);
}

// KEEP-AS-REFERENCE test_pneumatic_gripper_route.py::test_failed_valve_write_fails_the_node_without_resend_or_later_writes
// (failed, unknown, refused by admission): the host's code; no resend and
// no later valve.
TEST_F(Bench, FailedValveWriteFailsTheCommandWithoutResendOrLaterWrites) {
  host.plan = Plan(1U, false);
  std::uint64_t id = 340U;
  std::size_t written = 0U;
  for (const char *code : {"io_output_write_failed", "io_output_acceptance_unknown", "cell_latched"}) {
    host.valve_refusal = HostRefusal(code, "refused");
    router.Route(Req(id, Gripper(), "gripper_command", GripperCommand("close", 0.0)));
    Expect(id, Frame::kAccepted);
    const auto result = Expect(id, Frame::kResult);
    EXPECT_EQ(Text(result.value, "outcome"), "failed") << code;
    ASSERT_TRUE(Find(result.value, "error")) << code;
    EXPECT_EQ(Text(Find(result.value, "error")->as_object(), "code"), code);
    const auto steps = host.Valves();
    EXPECT_EQ(steps.size(), written + 1U) << code;  // the first valve only
    EXPECT_EQ(steps.back(), "io1/valve_a=0");
    written = steps.size();
    ++id;
  }
}

// KEEP-AS-REFERENCE test_pneumatic_gripper_route.py::test_no_inputs_preserves_dwell_before_logical_completion:
// with no required input the dwell runs before the logical completion.
TEST_F(Bench, NoInputsPreservesDwellBeforeLogicalCompletion) {
  host.plan = Plan(0U, false);
  router.Route(Req(350U, Gripper(), "gripper_command", GripperCommand("close", 0.5)));
  Expect(350U, Frame::kAccepted);
  EXPECT_EQ(Text(Expect(350U, Frame::kResult).value, "outcome"), "succeeded");
  EXPECT_EQ(host.Valves(), (Steps_t{"io1/valve_a=0", "io1/valve_b=1", "dwell", "logical"}));
}

// KEEP-AS-REFERENCE test_pneumatic_gripper_route.py::test_without_required_policy_close_reads_no_grasp_evidence.
TEST_F(Bench, WithoutRequiredPolicyCloseReadsNoGraspEvidence) {
  host.plan = Plan(0U, false);
  host.grasp_evidence_value = false;
  router.Route(Req(360U, Gripper(), "gripper_command", GripperCommand("close", 0.0)));
  Expect(360U, Frame::kAccepted);
  const auto result = Expect(360U, Frame::kResult);
  EXPECT_EQ(Text(result.value, "outcome"), "succeeded");
  ASSERT_TRUE(Find(result.value, "grasp_confirmed"));
  EXPECT_TRUE(Find(result.value, "grasp_confirmed")->is_null());
  EXPECT_EQ(Steps(host.Valves(), "read"), 0U);
}

// KEEP-AS-REFERENCE test_pneumatic_gripper_route.py::test_required_pneumatic_close_reads_workpiece_input_at_completion
// (grasped, not grasped): read once, after the logical position; without
// evidence the command fails grasp_not_confirmed.
TEST_F(Bench, RequiredPneumaticCloseReadsWorkpieceInputAtCompletion) {
  std::uint64_t id = 370U;
  for (const bool grasped : {true, false}) {
    host.plan = Plan(0U, true);
    host.grasp_evidence_value = grasped;
    const std::size_t before = host.Valves().size();
    router.Route(Req(id, Gripper(), "gripper_command", GripperCommand("close", 0.0)));
    Expect(id, Frame::kAccepted);
    const auto result = Expect(id, Frame::kResult);
    const auto all = host.Valves();
    const Steps_t steps(all.begin() + static_cast<std::ptrdiff_t>(before), all.end());
    ASSERT_FALSE(steps.empty());
    EXPECT_EQ(steps.back(), "read");
    EXPECT_EQ(Steps(steps, "read"), 1U);
    EXPECT_EQ(Steps(steps, "logical"), 1U);
    if (grasped) {
      EXPECT_EQ(Text(result.value, "outcome"), "succeeded");
    } else {
      EXPECT_EQ(Text(result.value, "outcome"), "failed");
      EXPECT_EQ(Text(Find(result.value, "error")->as_object(), "code"), "grasp_not_confirmed");
    }
    ++id;
  }
}

// KEEP-AS-REFERENCE test_pneumatic_gripper_route.py::test_required_position_close_needs_stall_window_evidence
// (confirmed, not confirmed, no evidence): a servo Close with a `required`
// policy succeeds only with its grasp evidence.
TEST_F(Bench, RequiredPositionCloseNeedsStallWindowEvidence) {
  host.servo_grasp_check = Object{{"component_id", CanonicalValue("g1")}};
  std::uint64_t id = 380U;
  std::uint64_t operation = 100U;
  for (const std::optional<bool> confirmed : {std::optional<bool>(true), std::optional<bool>(false),
                                              std::optional<bool>()}) {
    host.servo_grasp_confirmed = confirmed;
    router.Route(Req(id, Gripper(), "submit"));
    Expect(id, Frame::kAccepted);
    End(operation, "succeeded", "completed");
    const auto result = Expect(id, Frame::kResult);
    if (confirmed == std::optional<bool>(true)) {
      EXPECT_EQ(Text(result.value, "outcome"), "succeeded");
    } else {
      EXPECT_EQ(Text(result.value, "outcome"), "failed");
      ASSERT_TRUE(Find(result.value, "error"));
      EXPECT_EQ(Text(Find(result.value, "error")->as_object(), "code"), "grasp_not_confirmed");
    }
    ++id;
    ++operation;
  }
}

// KEEP-AS-REFERENCE test_pneumatic_gripper_route.py::test_a_stop_while_the_grasp_read_is_sent_ends_with_its_result
// (grasped, not grasped): a Stop (the engine's cancel) while the grasp
// evidence is read lets the read complete; the command ends with its
// result, never interrupted; the evidence is read once.
TEST_F(Bench, AStopWhileTheGraspReadIsSentEndsWithItsResult) {
  Gate first;
  Gate second;
  std::uint64_t id = 390U;
  for (const bool grasped : {true, false}) {
    Gate &gate = grasped ? first : second;
    host.plan = Plan(0U, true);
    host.grasp_evidence_value = grasped;
    host.read_gate = &gate;
    const std::size_t reads = Steps(host.Valves(), "read");
    router.Route(Req(id, Gripper(), "gripper_command", GripperCommand("close", 0.0)));
    Expect(id, Frame::kAccepted);
    ASSERT_TRUE(gate.Entered());
    router.Route(Req(id + 1U, Gripper(), "cancel", Cancel(id)));
    Expect(id + 1U, Frame::kResult);
    gate.Open();
    const auto result = Expect(id, Frame::kResult);
    EXPECT_EQ(Text(result.value, "outcome"), grasped ? "succeeded" : "failed");
    if (!grasped) {
      EXPECT_EQ(Text(Find(result.value, "error")->as_object(), "code"), "grasp_not_confirmed");
    }
    EXPECT_EQ(Steps(host.Valves(), "read"), reads + 1U);
    id += 2U;
  }
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
