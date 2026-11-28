// The execution host's element tables as code (S1.7 (b); engine-receiver
// contract §3 and §5; model E4, E5). Gap 10 (element tables) and gap 11 (the
// pneumatic command as one request, no Stop between valves) of the phase-0
// test inventory. One table-driven test per element over its state and
// request pairs and its rapid successions, through the real router (S1.5):
// the fake host scripts today's Kernel answers, so a row marked "today"
// checks that its outcome and typed code pass through unchanged, and a row
// built here checks the element's own logic. No sleeps: waits are bounded
// condition waits; operation and Stop ends are pumped explicitly.
#include "execution_host_engine_elements.hpp"

#include <gtest/gtest.h>
#include <manyforge_core/execution_event_change_signal.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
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

/// The signal of a Close's grasp evidence in these plans.
CanonicalValue GraspEvidenceSignal() {
  return CanonicalValue(Object{{"component_id", CanonicalValue("io1")},
                               {"signal_name", CanonicalValue("workpiece_grasped")}});
}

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
  std::map<std::uint64_t, Object> controls_ended;    // operation -> control end
  Gate *submit_gate{};
  Gate *valve_gate{};
  std::optional<Gate> planning_gate;
  bool open_run_busy{};
  std::vector<std::uint64_t> answered_runs;
  bool close_run_busy{};
  Gate *retirement_gate{};
  std::optional<LinkError> retirement_refusal;
  std::optional<Object> io_watch_met;
  std::optional<Object> rule_watch_met;
  PneumaticPlan plan;
  std::optional<LinkError> valve_refusal;
  /// The valves' admission refusal (`admit_output_write`).
  std::optional<LinkError> admission_refusal;
  /// The Kernel's scope holds the command's node (a Stop covering it).
  std::atomic<bool> node_held{false};
  /// The dwell waits for its cancel (bounded) instead of ending at once.
  bool dwell_waits_for_cancel{};
  bool inputs_wait_for_cancel{};
  bool grasp_evidence_value{true};
  std::optional<Object> servo_grasp_check;
  bool servo_grasp_confirmed{true};
  // The logical position's end (production_ports.py's Kernel operation
  // after it settled): by default completed at revision 2.
  Object logical_end{{"operation_id", CanonicalValue(100.0)},
                     {"outcome", CanonicalValue("succeeded")},
                     {"operation", CanonicalValue(Object{
                                       {"operation_id", CanonicalValue(100.0)},
                                       {"operation_revision", CanonicalValue(2.0)},
                                       {"participants", CanonicalValue(CanonicalValue::Array{
                                                            CanonicalValue(Object{{"state", CanonicalValue("completed")}})})},
                                       {"state", CanonicalValue("completed")}})}};

  // Records (guarded: lines and the pool call from their workers).
  std::vector<Call> Calls() {
    const std::lock_guard lock(mutex_);
    return calls_;
  }
  std::vector<std::string> Valves() {
    const std::lock_guard lock(mutex_);
    return valves_;
  }
  /// Recorded under the fake's lock (the Start's pool worker may send it).
  std::vector<std::uint64_t> CancelledMotions() {
    const std::lock_guard lock(mutex_);
    return cancelled_motions;
  }
  std::vector<std::uint64_t> cancelled_motions;
  Object last_motion_cancel;
  std::vector<std::chrono::nanoseconds> dwells;
  std::vector<std::uint64_t> released_rule_watches;
  std::vector<std::uint64_t> released_run_rule_watches;

  /// While true, `acknowledge_completed` is refused as the Kernel refuses
  /// it before the admitted dispatch returned (`operation_effect_in_flight`).
  void SetAcknowledgeInFlight(bool in_flight) {
    const std::lock_guard lock(mutex_);
    acknowledge_in_flight_ = in_flight;
  }
  /// Waits (bounded) until `count` acknowledgements were sent.
  bool AcknowledgedAtLeast(std::size_t count) {
    std::unique_lock lock(mutex_);
    return acknowledged_.wait_for(lock, kBound, [&] { return AcknowledgeCallsLocked() >= count; });
  }
  std::vector<Object> AcknowledgeRequests() {
    const std::lock_guard lock(mutex_);
    std::vector<Object> requests;
    for (const auto &call : calls_)
      if (call.command == "acknowledge_completed")
        requests.push_back(Find(call.members, "request")->as_object());
    return requests;
  }

  Answer Run(std::string_view command, const Object &members, Lane lane,
             std::stop_token) noexcept override {
    {
      const std::lock_guard lock(mutex_);
      calls_.push_back(Call{std::string(command), lane, members});
      if (command == "acknowledge_completed") {
        acknowledged_.notify_all();
        if (acknowledge_in_flight_)
          return HostRefusal("invalid_state_transition",
                             "operation settlement cannot overtake an in-flight subordinate effect",
                             {{"reason", CanonicalValue("operation_effect_in_flight")}});
      }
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
  Answer CancelMotion(std::uint64_t operation_id, const Object &members) noexcept override {
    const std::lock_guard lock(mutex_);
    cancelled_motions.push_back(operation_id);
    last_motion_cancel = members;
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
    return Object{{"confirmed", CanonicalValue(servo_grasp_confirmed)}};
  }
  std::optional<Object> ControlEnd(std::uint64_t operation_id, const core::RequestKey &,
                                   std::uint64_t) noexcept override {
    const std::lock_guard lock(mutex_);
    const auto found = controls_ended.find(operation_id);
    if (found == controls_ended.end()) return std::nullopt;
    return found->second;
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
    if (planning_gate) planning_gate->Wait();
    return Object{{"planning_job", CanonicalValue(Object{{"job_id", CanonicalValue("pick-1")},
                                                          {"state", CanonicalValue("planned")}})}};
  }
  void RunAnswered(std::uint64_t program_run_id) noexcept override { answered_runs.push_back(program_run_id); }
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
  std::optional<LinkError> RetireRunOperations(std::uint64_t run,
                                               std::stop_token) noexcept override {
    {
      const std::lock_guard lock(mutex_);
      calls_.push_back(Call{"retire_run_operations", Lane::kStableKernel,
                            {{"program_run_id", CanonicalValue(static_cast<double>(run))}}});
    }
    if (retirement_gate != nullptr) retirement_gate->Wait();
    return retirement_refusal;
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
    if (!inputs_wait_for_cancel) return Object{{"met", CanonicalValue(true)}};
    std::mutex mutex;
    std::condition_variable_any changed;
    std::unique_lock lock(mutex);
    changed.wait_for(lock, cancel, kBound, [] { return false; });
    return Object{{"met", CanonicalValue(false)}};
  }
  /// A required input's confirmation read finds it held; the grasp
  /// evidence (its own signal) answers `grasp_evidence_value`.
  Answer ReadInput(std::uint64_t, const el::NodeAddress &, const PneumaticInput &input) noexcept override {
    const bool grasp = input.signal == GraspEvidenceSignal();
    return Object{{"value", CanonicalValue(grasp ? grasp_evidence_value : input.expected)}};
  }
  Answer RecordLogicalPosition(const Object &, std::stop_token) noexcept override {
    const std::lock_guard lock(mutex_);
    valves_.push_back("logical");
    return logical_end;
  }
  std::optional<LinkError> AdmitValves(const PneumaticPlan &) noexcept override {
    return admission_refusal;
  }
  bool NodeHeld(std::uint64_t, const el::NodeAddress &) noexcept override { return node_held; }
  bool Dwell(std::chrono::nanoseconds dwell, std::stop_token cancel) noexcept override {
    dwells.push_back(dwell);
    if (dwell_waits_for_cancel) {
      {
        const std::lock_guard lock(mutex_);
        dwelling_ = true;
      }
      dwell_changed_.notify_all();
      std::mutex mutex;
      std::condition_variable_any ended;
      std::unique_lock lock(mutex);
      ended.wait_for(lock, cancel, kBound, [] { return false; });
    }
    return !cancel.stop_requested();
  }
  /// The dwell has started (bounded wait).
  bool Dwelling() {
    std::unique_lock lock(mutex_);
    return dwell_changed_.wait_for(lock, kBound, [this] { return dwelling_; });
  }
  Answer Simulate(std::string_view, const Object &, std::stop_token) noexcept override {
    return HostRefusal("engine_request_not_available", "not wired");
  }

 private:
  std::size_t AcknowledgeCallsLocked() const {
    return static_cast<std::size_t>(std::count_if(calls_.begin(), calls_.end(), [](const Call &call) {
      return call.command == "acknowledge_completed";
    }));
  }
  std::mutex mutex_;
  std::condition_variable acknowledged_;
  std::condition_variable dwell_changed_;
  bool dwelling_{};
  bool acknowledge_in_flight_{};
  std::vector<Call> calls_;
  std::vector<std::string> valves_;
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

Object Robot(const char *component = "r1") {
  return Object{{"command_target_id", CanonicalValue("arm")},
                {"component_id", CanonicalValue(component)},
                {"kind", CanonicalValue("robot")}};
}
Object Gripper() {
  return Object{{"command_target_id", CanonicalValue("arm")},
                {"component_id", CanonicalValue("g1")},
                {"kind", CanonicalValue("gripper")}};
}
Object Io() {
  return Object{{"component_id", CanonicalValue("io1")}, {"kind", CanonicalValue("io")}};
}
Object Kind(const char *kind) { return Object{{"kind", CanonicalValue(kind)}}; }

el::Request Req(std::uint64_t id, Object element, std::string command, Object members = {},
                std::optional<std::string> node = std::string("n1")) {
  if (command == "submit" && members.empty()) {
    const auto key = core::RequestKey::Make(core::RequestKeyClass::kProgramDerived, 0U, kRun, id);
    members.emplace_back("operation", CanonicalValue(Object{
        {"request_context", CanonicalValue(Object{
            {"request_key", CanonicalValue(core::RequestKeyText(key))},
            {"source_label", CanonicalValue("manyforge_behavior")}})}}));
  }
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
    // OD-429: the run's F3 may follow once its answer is on the link.
    ASSERT_EQ(host.answered_runs.size(), 1U);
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
  /// Test-only, bounded by kBound: until `done()` holds, woken by the
  /// bench's change signal (the host raises it after it keeps a request,
  /// past the steps a test asserts on right after `accepted`).
  template <typename Done>
  bool WaitFor(Done done) {
    const auto deadline = std::chrono::steady_clock::now() + kBound;
    while (true) {
      const auto seen = signal_.Generation();
      if (done()) return true;
      if (std::chrono::steady_clock::now() >= deadline) return false;
      static_cast<void>(signal_.WaitAfter(seen, deadline, {}));
    }
  }
  /// Test-only, bounded by kBound: until the pool request's handler has
  /// returned (a refused Start answers before it leaves the in-flight set).
  bool PoolSettled(std::uint64_t request_id) {
    const auto deadline = std::chrono::steady_clock::now() + kBound;
    while (router.PoolRunningForTest(request_id)) {
      if (std::chrono::steady_clock::now() >= deadline) return false;
      std::this_thread::yield();
    }
    return true;
  }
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

// ---------------------------------------------------------------------------
// The request catalog and E4 (contract §3)

TEST(EngineElementsCatalog, EveryRoutedCommandHasOneRowWithItsE4Class) {
  // The contract's E4 class of every request the host serves.
  const std::map<std::pair<er::ElementKind, std::string>, E4> expected{
      {{er::ElementKind::kRobot, "submit"}, E4::kOpens},
      {{er::ElementKind::kRobot, "stop"}, E4::kCompletes},
      {{er::ElementKind::kRobot, "cancel"}, E4::kCompletes},
      {{er::ElementKind::kRobot, "reset"}, E4::kCompletes},
      {{er::ElementKind::kRobot, "apply_operation_recovery"}, E4::kCompletes},
      {{er::ElementKind::kRobot, "arm"}, E4::kOpens},
      {{er::ElementKind::kGripper, "submit"}, E4::kOpens},
      {{er::ElementKind::kGripper, "gripper_command"}, E4::kOpens},
      {{er::ElementKind::kGripper, "watch_gripper_status"}, E4::kOpens},
      {{er::ElementKind::kGripper, "query_target"}, E4::kCompletes},
      {{er::ElementKind::kIo, "set_io_output"}, E4::kCompletes},
      {{er::ElementKind::kIo, "query_target"}, E4::kCompletes},
      {{er::ElementKind::kIo, "register_io_watch"}, E4::kOpens},
      {{er::ElementKind::kIo, "clear_outside_change"}, E4::kCompletes},
      {{er::ElementKind::kRules, "set_rule_active"}, E4::kCompletes},
      {{er::ElementKind::kRules, "watch_value"}, E4::kOpens},
      {{er::ElementKind::kValues, "publish_program_bbkeys"}, E4::kCompletes},
      {{er::ElementKind::kFrames, "query_target"}, E4::kCompletes},
      {{er::ElementKind::kPlanner, "plan_pick"}, E4::kOpens},
      {{er::ElementKind::kPlanner, "plan_place"}, E4::kOpens},
      {{er::ElementKind::kSimulator, "simulation_reset"}, E4::kOpens},
      {{er::ElementKind::kSimulator, "simulation_step"}, E4::kOpens},
      {{er::ElementKind::kRun, "stop_program_selection"}, E4::kCompletes},
      {{er::ElementKind::kRun, "open_run"}, E4::kCompletes},
      {{er::ElementKind::kRun, "close_run"}, E4::kCompletes},
      {{er::ElementKind::kRun, "reset_active_tcp"}, E4::kCompletes},
      {{er::ElementKind::kCell, "cell_stop"}, E4::kCompletes},
  };
  std::set<std::pair<er::ElementKind, std::string>> seen;
  for (const auto &row : HostRequestCatalog()) {
    // Every row is routed, and once.
    EXPECT_TRUE(er::RouteOf(row.kind, row.command)) << row.command;
    EXPECT_TRUE(seen.emplace(row.kind, std::string(row.command)).second) << row.command;
    EXPECT_EQ(FindCatalogRow(row.kind, row.command), &row);
    if (const auto e4 = expected.find({row.kind, std::string(row.command)}); e4 != expected.end()) {
      EXPECT_EQ(row.e4, e4->second) << row.command;
    }
    // A Stop is never a line or pool request (OD-119) and never refused.
    if (row.command == "stop" || row.command == "cell_stop" ||
        row.command == "stop_program_selection" || row.command == "stop_program_run") {
      EXPECT_EQ(er::RouteOf(row.kind, row.command)->disposition, er::Disposition::kAtOnce);
      EXPECT_EQ(row.lane, Lane::kStableKernel);
    }
    // At-once rows never wait for the composition (try_lock only).
    if (er::RouteOf(row.kind, row.command)->disposition == er::Disposition::kAtOnce) {
      EXPECT_NE(row.lane, Lane::kPlanning) << row.command;
    }
  }
  for (const auto &[key, e4] : expected) EXPECT_TRUE(seen.contains(key)) << key.second;
  // Every command the router serves has a row (S1.5's table).
  for (const auto kind : {er::ElementKind::kRobot, er::ElementKind::kGripper, er::ElementKind::kIo,
                          er::ElementKind::kRules, er::ElementKind::kValues,
                          er::ElementKind::kFrames, er::ElementKind::kPlanner,
                          er::ElementKind::kSimulator, er::ElementKind::kRun,
                          er::ElementKind::kCell}) {
    for (const auto *command :
         {"submit", "prepare", "discard_preparation", "arm", "disarm", "cancel", "stop", "reset",
          "reset_robot_position", "apply_operation_recovery", "acknowledge_completed",
          "watch_value", "gripper_command", "query_target", "watch_gripper_status", "follow",
          "unfollow", "set_io_output", "register_io_watch", "release_io_watch",
          "clear_outside_change", "set_rule_active", "reset_rule_activation",
          "publish_program_bbkeys", "plan_pick", "plan_place", "release_planning_job",
          "simulation_reset", "simulation_set_state", "simulation_step",
          "simulation_set_entity_pose", "open_run", "close_run", "start_program_selection",
          "release_program_selection", "release_halt", "stop_program_run",
          "stop_program_selection", "set_mock_io_run_paused",
          "check_program_node_motion_attention", "cell_admission_acquire",
          "cell_admission_release", "reset_active_tcp", "targets", "cell_stop"}) {
      EXPECT_EQ(er::RouteOf(kind, command).has_value(), FindCatalogRow(kind, command) != nullptr)
          << er::ElementKindName(kind) << " " << command;
    }
  }
}

TEST(EngineElementsCatalog, TodaysRepliesBecomeAValueOrTheirTypedRefusal) {
  const auto ok = AnswerOf(CanonicalValue(Object{
      {"api_version", CanonicalValue("manyforge.execution_command_response.v7")},
      {"command", CanonicalValue("set_rule_active")},
      {"ok", CanonicalValue(true)},
      {"scope", CanonicalValue(1.0)}}));
  ASSERT_TRUE(std::holds_alternative<Object>(ok));
  EXPECT_EQ(std::get<Object>(ok).size(), 1U);
  const auto refused = AnswerOf(CanonicalValue(Object{
      {"api_version", CanonicalValue("manyforge.execution_command_response.v7")},
      {"error", CanonicalValue(Object{{"code", CanonicalValue("participant_engine_busy")},
                                      {"details", CanonicalValue(Object{})},
                                      {"message", CanonicalValue("busy")}})},
      {"ok", CanonicalValue(false)}}));
  ASSERT_TRUE(std::holds_alternative<LinkError>(refused));
  EXPECT_EQ(std::get<LinkError>(refused).code, "participant_engine_busy");
  const auto text = TodayCommandText("stop", {{"request", CanonicalValue(Object{})}});
  ASSERT_TRUE(text);
  EXPECT_NE(text->find("\"api_version\":\"manyforge.execution_command.v5\""), std::string::npos);
  EXPECT_FALSE(TodayCommandText("stop", {{"command", CanonicalValue("x")}}));
  // The motion outcomes of contract §3.1.
  EXPECT_EQ(MotionOutcome("completed", ""), "succeeded");
  EXPECT_EQ(MotionOutcome("stopped", ""), "interrupted");
  EXPECT_EQ(MotionOutcome("cancelled_pre_dispatch", ""), "interrupted");
  EXPECT_EQ(MotionOutcome("interrupted", ""), "interrupted");
  EXPECT_EQ(MotionOutcome("failed", ""), "failed");
  EXPECT_EQ(MotionOutcome("intervention_required", ""), "failed");
  EXPECT_EQ(MotionOutcome("stopped", "preempted"), "preempted");
  EXPECT_EQ(MotionOutcome("stopped", "superseded_unsent"), "superseded");
}

// ---------------------------------------------------------------------------
// §5.1 Robot

TEST_F(Bench, RobotStartIsAcceptedOnThePoolThenItsOneResult) {
  // Free | Start: admitted at once (the submission's planning lane), then
  // Moving; one result when the operation is terminal.
  router.Route(Req(10U, Robot(), "submit", {{"operation", CanonicalValue(Object{})}}));
  const auto accepted = Expect(10U, Frame::kAccepted);
  EXPECT_TRUE(Find(accepted.value, "operation_id"));
  EXPECT_TRUE(Find(accepted.value, "active_tcp"));
  EXPECT_FALSE(Find(accepted.value, "operations_change"));  // not on L1
  EXPECT_EQ(host.Calls().back().lane, Lane::kPlanning);
  EXPECT_TRUE(WaitFor([&] {
    const std::lock_guard lock(facts.mutex);
    return !facts.operations.empty();
  }));
  {
    const std::lock_guard lock(facts.mutex);
    ASSERT_EQ(facts.operations.size(), 1U);
    EXPECT_EQ(facts.operations.front(), (std::pair<std::uint64_t, std::uint64_t>{10U, 100U}));
  }
  EXPECT_FALSE(elements_.Pump());
  EXPECT_TRUE(link.Silent(10U));
  End(100U, "succeeded", "completed");
  const auto result = Expect(10U, Frame::kResult);
  EXPECT_EQ(Text(result.value, "outcome"), "succeeded");
}

TEST_F(Bench, RobotTodaysRefusalsPassThroughTyped) {
  // Free, the node's hold active | Start; Moving A | Start B; Held | Start;
  // Stopping after a Cancel | Start B: today's Kernel answers, unchanged.
  std::uint64_t id = 20U;
  for (const auto *code : {"program_node_stop_fence_active", "participant_engine_busy",
                           "resource_scope_busy", "refused_by_priority"}) {
    host.answers["submit"] = HostRefusal(code, "today");
    router.Route(Req(++id, Robot(), "submit"));
    EXPECT_EQ(Refused(id), code);
  }
}

TEST_F(Bench, RobotPrepareDiscardArmAndDisarmAreTypedStubs) {
  router.Route(Req(30U, Robot(), "prepare"));
  EXPECT_EQ(Refused(30U), "engine_request_not_available");
  router.Route(Req(31U, Robot(), "discard_preparation"));
  EXPECT_EQ(Refused(31U), "engine_request_not_available");
  router.Route(Req(32U, Robot(), "arm"));
  EXPECT_EQ(Refused(32U), "engine_request_not_available");
  router.Route(Req(33U, Robot(), "disarm"));
  EXPECT_EQ(Refused(33U), "engine_request_not_available");
}

TEST_F(Bench, RobotCancelIsTheStopOfItsOperationAndTheMotionEndsInterrupted) {
  // Preparing or Moving A | Cancel A: A Stopping, then stopped, `interrupted`.
  router.Route(Req(40U, Robot(), "submit"));
  Expect(40U, Frame::kAccepted);
  router.Route(Req(41U, Robot(), "cancel", Cancel(40U)));
  EXPECT_EQ(Text(Expect(41U, Frame::kResult).value, "outcome"), "cancelling");
  // A cancel that met the admission is sent by the Start once it is kept.
  EXPECT_TRUE(WaitFor([&] { return !host.CancelledMotions().empty(); }));
  ASSERT_EQ(host.CancelledMotions(), std::vector<std::uint64_t>{100U});
  const auto *context = Find(host.last_motion_cancel, "request_context");
  ASSERT_NE(context, nullptr);
  EXPECT_EQ(Text(context->as_object(), "request_key"), "88000000000000070000000000000028");
  EXPECT_EQ(Text(context->as_object(), "source_label"), "manyforge_behavior");
  EXPECT_EQ(Text(host.last_motion_cancel, "reason"), "Program node was invalidated");
  End(100U, "interrupted", "stopped");
  EXPECT_EQ(Text(Expect(40U, Frame::kResult).value, "outcome"), "interrupted");
  // An ended request: the cancel says so.
  router.Route(Req(42U, Robot(), "cancel", Cancel(40U)));
  EXPECT_EQ(Text(Expect(42U, Frame::kResult).value, "outcome"), "already_ended");
}

TEST_F(Bench, RobotStopIsAppliedAtOnceAndAnsweredWhenComplete) {
  // Any | Stop covering the robot: never queued, never refused; its result
  // when the Stop is complete.
  router.Route(Req(50U, Robot(), "stop", {{"request", CanonicalValue(Object{})}}));
  EXPECT_EQ(Expect(50U, Frame::kAccepted).kind, Frame::kAccepted);
  EXPECT_EQ(host.Calls().back().command, "stop");
  EXPECT_EQ(host.Calls().back().lane, Lane::kStableKernel);
  EXPECT_FALSE(elements_.Pump());
  host.stops_complete[9U] = Object{{"contained", CanonicalValue(true)}};
  EXPECT_TRUE(PumpUntilEnded());
  EXPECT_TRUE(Find(Expect(50U, Frame::kResult).value, "contained"));
}

TEST_F(Bench, TargetedResetIsAcceptedThenAnsweredWhenItsControlEnds) {
  // production_ports.py 4446-4473: the Reset's result is its control's end,
  // decided by the host from the operation; never the acceptance alone.
  host.answers["reset"] = Object{
      {"accepted", CanonicalValue(Object{{"operation_id", CanonicalValue(7.0)},
                                         {"operation_revision_after_acceptance", CanonicalValue(4.0)},
                                         {"request_key", CanonicalValue("88000000000000070000000000000031")}})},
      {"ok", CanonicalValue(true)}};
  router.Route(Req(70U, Robot(), "reset", {{"request", CanonicalValue(Object{})}}));
  EXPECT_EQ(Expect(70U, Frame::kAccepted).kind, Frame::kAccepted);
  EXPECT_FALSE(elements_.Pump());  // the control is still pending
  host.controls_ended[7U] = Object{{"outcome", CanonicalValue("succeeded")}, {"resident", CanonicalValue(false)}};
  EXPECT_TRUE(PumpUntilEnded());
  EXPECT_EQ(Text(Expect(70U, Frame::kResult).value, "outcome"), "succeeded");
  // An accepted control is never withdrawn (E4).
  router.Route(Req(71U, Robot(), "reset", {{"request", CanonicalValue(Object{})}}));
  Expect(71U, Frame::kAccepted);
  router.Route(Req(72U, Robot(), "cancel", Cancel(71U)));
  EXPECT_EQ(Text(Expect(72U, Frame::kResult).value, "outcome"), "cancelling");
}

TEST_F(Bench, AResetAcceptanceWithoutAnExactControlIsRefused) {
  host.answers["reset"] = Object{{"accepted", CanonicalValue(Object{{"operation_id", CanonicalValue(7.0)}})},
                                 {"ok", CanonicalValue(true)}};
  router.Route(Req(73U, Robot(), "reset", {{"request", CanonicalValue(Object{})}}));
  EXPECT_EQ(Refused(73U), "execution_command_invalid");
}

TEST_F(Bench, RobotRapidSuccessions) {
  // Start A, Stop, Cancel A: A cancelled before dispatch; the cancel closes
  // it `interrupted`.
  router.Route(Req(60U, Robot(), "submit"));
  Expect(60U, Frame::kAccepted);
  router.Route(Req(61U, Robot(), "stop", {{"request", CanonicalValue(Object{})}}));
  Expect(61U, Frame::kAccepted);
  router.Route(Req(62U, Robot(), "cancel", Cancel(60U)));
  EXPECT_EQ(Text(Expect(62U, Frame::kResult).value, "outcome"), "cancelling");
  End(100U, "interrupted", "cancelled_pre_dispatch");
  EXPECT_EQ(Text(Expect(60U, Frame::kResult).value, "outcome"), "interrupted");

  // Stop, Start A: held before admission (today's typed refusal).
  host.answers["submit"] = HostRefusal("program_node_stop_fence_active", "held");
  router.Route(Req(63U, Robot(), "submit"));
  EXPECT_EQ(Refused(63U), "program_node_stop_fence_active");
  ASSERT_TRUE(PoolSettled(63U));
  // Stop, Start A, Cancel A: A not started; the cancel finds nothing open.
  router.Route(Req(64U, Robot(), "cancel", Cancel(63U)));
  EXPECT_EQ(Text(Expect(64U, Frame::kResult).value, "outcome"), "already_ended");
  host.answers.erase("submit");

  // Cancel A, Start B (other branch), Stop: A Stopping; B refused busy;
  // the Stop joins; A `interrupted`.
  router.Route(Req(65U, Robot(), "submit"));
  Expect(65U, Frame::kAccepted);
  router.Route(Req(66U, Robot(), "cancel", Cancel(65U)));
  Expect(66U, Frame::kResult);
  host.answers["submit"] = HostRefusal("participant_engine_busy", "busy");
  router.Route(Req(67U, Robot(), "submit"));
  EXPECT_EQ(Refused(67U), "participant_engine_busy");
  host.answers.erase("submit");
  router.Route(Req(68U, Robot(), "stop", {{"request", CanonicalValue(Object{})}}));
  Expect(68U, Frame::kAccepted);
  End(101U, "interrupted", "stopped");
  EXPECT_EQ(Text(Expect(65U, Frame::kResult).value, "outcome"), "interrupted");

  // Start A, Cancel A, Start A′ (next attempt, sent after A's result): the
  // host answers in that order.
  router.Route(Req(69U, Robot(), "submit"));
  Expect(69U, Frame::kAccepted);
  router.Route(Req(70U, Robot(), "cancel", Cancel(69U)));
  Expect(70U, Frame::kResult);
  End(102U, "interrupted", "stopped");
  Expect(69U, Frame::kResult);
  router.Route(Req(71U, Robot(), "submit"));
  Expect(71U, Frame::kAccepted);
  const auto order = link.Order();
  const auto at = [&](std::uint64_t id) {
    return std::find(order.begin(), order.end(), id) - order.begin();
  };
  EXPECT_LT(at(69U), at(71U));
}

TEST_F(Bench, ACancelOfAStartNotYetSentWithdrawsIt) {
  // E4 row 1: a Start still queued behind its robot's running Start is
  // withdrawn: `not_started`, as if it never ran.
  Gate gate;
  host.submit_gate = &gate;
  router.Route(Req(80U, Robot(), "submit"));
  ASSERT_TRUE(gate.Entered());
  router.Route(Req(81U, Robot(), "submit"));
  router.Route(Req(82U, Robot(), "cancel", Cancel(81U)));
  EXPECT_EQ(Text(Expect(81U, Frame::kResult).value, "outcome"), "not_started");
  EXPECT_EQ(Text(Expect(82U, Frame::kResult).value, "outcome"), "cancelling");
  gate.Open();
  Expect(80U, Frame::kAccepted);
}

// ---------------------------------------------------------------------------
// §5.2 Gripper

TEST_F(Bench, ServoGripperIsARobotWithoutPrepareAndArm) {
  router.Route(Req(90U, Gripper(), "submit"));
  Expect(90U, Frame::kAccepted);
  End(100U, "succeeded", "completed");
  EXPECT_EQ(Text(Expect(90U, Frame::kResult).value, "outcome"), "succeeded");
  host.answers["submit"] = HostRefusal("participant_engine_busy", "moving");
  router.Route(Req(91U, Gripper(), "submit"));
  EXPECT_EQ(Refused(91U), "participant_engine_busy");
  router.Route(Req(92U, Gripper(), "watch_gripper_status"));
  EXPECT_EQ(Refused(92U), "engine_request_not_available");
  router.Route(Req(93U, Gripper(), "query_target", {{"query", CanonicalValue(Object{})}}));
  Expect(93U, Frame::kResult);
  EXPECT_EQ(host.Calls().back().lane, Lane::kComposition);
}

TEST_F(Bench, AMoveUntilSignalResultCarriesItsStopPose) {
  // D27: the host's result of a Move until signal says how it ended and
  // where: the stop pose is made on the robot's pool line from the state the
  // operation ended in, and replaces it.
  router.Route(Req(97U, Robot(), "submit"));
  Expect(97U, Frame::kAccepted);
  host.ended[100U] = Object{
      {"ended_by", CanonicalValue("condition")},
      {"outcome", CanonicalValue("succeeded")},
      {"stop_state", CanonicalValue(Object{{"joint_names", CanonicalValue(CanonicalValue::Array{})}})}};
  EXPECT_TRUE(PumpUntilEnded());
  const auto result = Expect(97U, Frame::kResult);
  EXPECT_EQ(Text(result.value, "ended_by"), "condition");
  EXPECT_FALSE(Find(result.value, "stop_state"));
  ASSERT_TRUE(Find(result.value, "stop_pose"));
  EXPECT_EQ(Text(Find(result.value, "stop_pose")->as_object(), "component"), "r1");
}

TEST_F(Bench, ServoGraspConfirmationIsPartOfItsOneRequest) {
  // O16 (option b): a Close of a servo gripper whose descriptor policy is
  // `required` reads the grasp evidence after it succeeded; its one result
  // says so, and no evidence fails it `grasp_not_confirmed`.
  host.servo_grasp_check = Object{{"component_id", CanonicalValue("g1")}};
  router.Route(Req(94U, Gripper(), "submit"));
  Expect(94U, Frame::kAccepted);
  End(100U, "succeeded", "completed");
  const auto confirmed = Expect(94U, Frame::kResult);
  EXPECT_EQ(Text(confirmed.value, "outcome"), "succeeded");
  ASSERT_TRUE(Find(confirmed.value, "grasp_confirmed"));
  EXPECT_TRUE(Find(confirmed.value, "grasp_confirmed")->as_bool());
  host.servo_grasp_confirmed = false;
  router.Route(Req(95U, Gripper(), "submit"));
  Expect(95U, Frame::kAccepted);
  End(101U, "succeeded", "completed");
  const auto unconfirmed = Expect(95U, Frame::kResult);
  EXPECT_EQ(Text(unconfirmed.value, "outcome"), "failed");
  ASSERT_TRUE(Find(unconfirmed.value, "error"));
  EXPECT_EQ(Text(Find(unconfirmed.value, "error")->as_object(), "code"), "grasp_not_confirmed");
  // A failed Close is its own result; no evidence is read.
  router.Route(Req(96U, Gripper(), "submit"));
  Expect(96U, Frame::kAccepted);
  End(102U, "failed", "failed");
  EXPECT_EQ(Text(Expect(96U, Frame::kResult).value, "outcome"), "failed");
}

/// The logical command's request key (class 1, part 0) and its
/// acknowledgement's (part 9, request_keys.py OPERATION_ACKNOWLEDGE_COMPLETED).
constexpr const char *kLogicalKey = "4000000000000004000000000000000a";
constexpr const char *kLogicalAcknowledgeKey = "4900000000000004000000000000000a";

Object GripperCommand(const char *position, double dwell) {
  return Object{{"logical_operation",
                 CanonicalValue(Object{
                     {"attribution", CanonicalValue(Object{})},
                     {"operation", CanonicalValue(Object{
                                       {"request_context",
                                        CanonicalValue(Object{{"request_key", CanonicalValue(kLogicalKey)},
                                                              {"source_label", CanonicalValue("manyforge_behavior")}})}})}})},
                {"position", CanonicalValue(position)},
                {"remaining_dwell_s", CanonicalValue(dwell)},
                {"target", CanonicalValue(Object{{"command_target_id", CanonicalValue("arm")},
                                                 {"component_id", CanonicalValue("g1")}})}};
}

PneumaticPlan TwoValvesOneInput(bool grasp) {
  PneumaticPlan plan;
  for (const auto &[signal, value] : std::vector<std::pair<const char *, bool>>{
           {"close_valve", false}, {"open_valve", true}}) {
    plan.valves.push_back(PneumaticValve{
        CanonicalValue(Object{{"component_id", CanonicalValue("io1")},
                              {"signal_name", CanonicalValue(signal)}}),
        "io1", value});
  }
  plan.inputs.push_back(PneumaticInput{CanonicalValue(Object{}), true});
  if (grasp) plan.grasp_evidence = PneumaticInput{GraspEvidenceSignal(), true};
  return plan;
}

TEST_F(Bench, PneumaticCommandIsOneRequestInItsOrder) {
  // Pneumatic, idle | gripper_command: valves in order on their device line,
  // required inputs, the logical position, the dwell still to run (O17), a
  // Close's grasp evidence; one result.
  host.plan = TwoValvesOneInput(true);
  router.Route(Req(100U, Gripper(), "gripper_command", GripperCommand("close", 0.25)));
  Expect(100U, Frame::kAccepted);
  const auto result = Expect(100U, Frame::kResult);
  EXPECT_EQ(Text(result.value, "outcome"), "succeeded");
  EXPECT_EQ(Find(result.value, "valves_written")->as_number(), 2.0);
  EXPECT_TRUE(Find(result.value, "inputs_confirmed")->as_bool());
  EXPECT_TRUE(Find(result.value, "grasp_confirmed")->as_bool());
  EXPECT_EQ(Text(result.value, "position"), "close");
  EXPECT_EQ(host.Valves(), (std::vector<std::string>{"io1/close_valve=0", "io1/open_valve=1",
                                                     "logical"}));
  ASSERT_EQ(host.dwells.size(), 1U);
  EXPECT_EQ(host.dwells.front(), std::chrono::milliseconds(250));
}

TEST_F(Bench, PneumaticCloseWithoutGraspEvidenceFailsTyped) {
  host.plan = TwoValvesOneInput(true);
  host.grasp_evidence_value = false;
  router.Route(Req(110U, Gripper(), "gripper_command", GripperCommand("close", 0.0)));
  Expect(110U, Frame::kAccepted);
  const auto result = Expect(110U, Frame::kResult);
  EXPECT_EQ(Text(result.value, "outcome"), "failed");
  EXPECT_EQ(Text(Find(result.value, "error")->as_object(), "code"), "grasp_not_confirmed");
}

TEST(PneumaticInputRead, QueriesTheCapturedFreshSampleWithoutAWatch) {
  FakeHost host;
  const CanonicalValue signal(Object{{"component_id", CanonicalValue("gripper_io")},
                                     {"signal_name", CanonicalValue("workpiece_grasped")}});
  const auto set_sample = [&](const char *quality, bool value) {
    host.answers["query_target"] = Object{
        {"target_observation", CanonicalValue(Object{
            {"value", CanonicalValue(Object{{"quality", CanonicalValue(quality)},
                                             {"value", CanonicalValue(value)}})}})}};
  };
  set_sample("fresh", true);
  const auto grasped = ReadPneumaticInput(host, "binding", signal);
  ASSERT_TRUE(std::holds_alternative<Object>(grasped));
  EXPECT_EQ(std::get<Object>(grasped), (Object{{"value", CanonicalValue(true)}}));
  const auto calls = host.Calls();
  ASSERT_EQ(calls.size(), 1U);
  EXPECT_EQ(calls.front().command, "query_target");
  EXPECT_EQ(calls.front().lane, Lane::kPlanning);
  EXPECT_EQ(calls.front().members, (Object{{"query", CanonicalValue(Object{
      {"schema_version", CanonicalValue("manyforge.target_observation_query.v3")},
      {"program_binding_id", CanonicalValue("binding")},
      {"kind", CanonicalValue("io_signal")}, {"signal", signal}})}}));

  set_sample("fresh", false);
  const auto released = ReadPneumaticInput(host, "binding", signal);
  ASSERT_TRUE(std::holds_alternative<Object>(released));
  EXPECT_EQ(std::get<Object>(released), (Object{{"value", CanonicalValue(false)}}));

  set_sample("stale", true);
  const auto stale = ReadPneumaticInput(host, "binding", signal);
  ASSERT_TRUE(std::holds_alternative<LinkError>(stale));
  EXPECT_EQ(std::get<LinkError>(stale).code, "io_input_unavailable");
}

TEST_F(Bench, ACancelDuringTheValvesLetsThemCompleteThenEndsTheInputWait) {
  // Pneumatic, command in progress | Stop (the engine's cancel): the valves
  // already being written complete (no Stop between two valves); the input
  // wait ends; the result follows the confirmed cancel.
  host.plan = TwoValvesOneInput(false);
  host.inputs_wait_for_cancel = true;
  Gate gate;
  host.valve_gate = &gate;
  router.Route(Req(120U, Gripper(), "gripper_command", GripperCommand("open", 0.0)));
  Expect(120U, Frame::kAccepted);
  ASSERT_TRUE(gate.Entered());
  router.Route(Req(121U, Gripper(), "cancel", Cancel(120U)));
  EXPECT_EQ(Text(Expect(121U, Frame::kResult).value, "outcome"), "cancelling");
  gate.Open();
  const auto result = Expect(120U, Frame::kResult);
  EXPECT_EQ(Text(result.value, "outcome"), "interrupted");
  EXPECT_EQ(Find(result.value, "valves_written")->as_number(), 2.0);
  // No logical position was recorded, no dwell ran.
  EXPECT_EQ(host.Valves().size(), 2U);
  EXPECT_TRUE(host.dwells.empty());
}

TEST_F(Bench, AStopHoldingTheNodeEndsTheDwellAsTheCancelDoes) {
  // Contract §5.2 row 3: a Stop covering the node (the Kernel's scope holds
  // it) cancels the command at the element on the Kernel's change, as the
  // engine's cancel does: the dwell ends, nothing more is written, the
  // result is `interrupted` (the engine resumes the remainder, O17).
  host.plan = TwoValvesOneInput(false);
  host.plan.inputs.clear();
  host.dwell_waits_for_cancel = true;
  router.Route(Req(125U, Gripper(), "gripper_command", GripperCommand("open", 5.0)));
  Expect(125U, Frame::kAccepted);
  ASSERT_TRUE(host.Dwelling());
  static_cast<void>(elements_.Pump());  // a change that holds nothing
  EXPECT_TRUE(link.Silent(125U));
  host.node_held = true;
  static_cast<void>(elements_.Pump());  // the Stop's hold
  const auto result = Expect(125U, Frame::kResult);
  EXPECT_EQ(Text(result.value, "outcome"), "interrupted");
  EXPECT_EQ(Find(result.value, "valves_written")->as_number(), 2.0);
  EXPECT_EQ(host.Valves().size(), 2U);  // no logical position
}

TEST_F(Bench, AStopBeforeTheFirstValvePreventsTheSend) {
  // Pneumatic, accepted, no valve sent | Stop (OD-434; the hold came before
  // the ends thread could see the command, so the line checks once after
  // keeping it): the Stop prevents the send, nothing is written, the result
  // is `interrupted` with `valves_written` 0 (the engine counts no dwell).
  host.plan = TwoValvesOneInput(false);
  host.inputs_wait_for_cancel = true;
  host.node_held = true;
  router.Route(Req(126U, Gripper(), "gripper_command", GripperCommand("open", 2.0)));
  Expect(126U, Frame::kAccepted);
  const auto result = Expect(126U, Frame::kResult);
  EXPECT_EQ(Text(result.value, "outcome"), "interrupted");
  EXPECT_EQ(Find(result.value, "valves_written")->as_number(), 0.0);
  EXPECT_TRUE(host.Valves().empty());
  EXPECT_TRUE(host.dwells.empty());
}

TEST_F(Bench, AStopAfterTheFirstValveLetsTheSequenceComplete) {
  // Pneumatic, first valve sent | Stop holding the node (OD-434): no Stop
  // between two valves, so both are written; then the input wait ends and
  // the result is `interrupted` (the engine resumes the dwell, O17).
  host.plan = TwoValvesOneInput(false);
  host.inputs_wait_for_cancel = true;
  Gate gate;
  host.valve_gate = &gate;
  router.Route(Req(127U, Gripper(), "gripper_command", GripperCommand("open", 0.0)));
  Expect(127U, Frame::kAccepted);
  ASSERT_TRUE(gate.Entered());
  host.node_held = true;
  static_cast<void>(elements_.Pump());  // the Stop's hold
  gate.Open();
  const auto result = Expect(127U, Frame::kResult);
  EXPECT_EQ(Text(result.value, "outcome"), "interrupted");
  EXPECT_EQ(Find(result.value, "valves_written")->as_number(), 2.0);
  EXPECT_FALSE(Find(result.value, "inputs_confirmed")->as_bool());
  EXPECT_EQ(host.Valves(), (std::vector<std::string>{"io1/close_valve=0", "io1/open_valve=1"}));
}

/// A failed logical position whose participants are `participants` (the
/// operation `state`, revision 7).
Object FailedLogical(CanonicalValue::Array participants, const char *state = "failed") {
  return Object{{"operation_id", CanonicalValue(100.0)},
                {"outcome", CanonicalValue("failed")},
                {"operation", CanonicalValue(Object{{"operation_id", CanonicalValue(100.0)},
                                                    {"operation_revision", CanonicalValue(7.0)},
                                                    {"participants", CanonicalValue(std::move(participants))},
                                                    {"state", CanonicalValue(state)}})},
                {"terminal_error", CanonicalValue(Object{{"code", CanonicalValue("command_failed")},
                                                         {"message", CanonicalValue("pneumatic output was not confirmed as sent")},
                                                         {"details", CanonicalValue(Object{{"reason", CanonicalValue("delivery_reply_lost")}})}})}};
}

/// production_ports.py `_final_pneumatic_failure`: a failed participant the
/// Kernel marked final for its pneumatic transaction (`marker` "true").
CanonicalValue FinalPneumaticFailure(CanonicalValue marker = CanonicalValue("true")) {
  Object details{{"reason", CanonicalValue("delivery_reply_lost")}};
  if (!marker.is_null()) details.emplace_back("pneumatic_transaction_final", std::move(marker));
  return CanonicalValue(Object{
      {"state", CanonicalValue("failed")},
      {"terminal_error", CanonicalValue(Object{{"code", CanonicalValue("command_failed")},
                                               {"message", CanonicalValue("pneumatic output was not confirmed as sent")},
                                               {"details", CanonicalValue(std::move(details))}})}});
}

CanonicalValue Participant(const char *state) {
  return CanonicalValue(Object{{"state", CanonicalValue(state)}});
}

TEST_F(Bench, PneumaticCompletedLogicalPositionIsAcknowledgedAtItsExactRevision) {
  // production_ports.py `_acknowledge_task`: the completed logical
  // operation is acknowledged once, at its revision, with the command's key
  // and part 9.
  host.plan = TwoValvesOneInput(false);
  router.Route(Req(160U, Gripper(), "gripper_command", GripperCommand("open", 0.0)));
  Expect(160U, Frame::kAccepted);
  EXPECT_EQ(Text(Expect(160U, Frame::kResult).value, "outcome"), "succeeded");
  const auto acknowledged = host.AcknowledgeRequests();
  ASSERT_EQ(acknowledged.size(), 1U);
  EXPECT_EQ(Find(acknowledged[0], "operation_id")->as_number(), 100.0);
  EXPECT_EQ(Find(acknowledged[0], "expected_operation_revision")->as_number(), 2.0);
  EXPECT_EQ(Text(Find(acknowledged[0], "request_context")->as_object(), "request_key"), kLogicalAcknowledgeKey);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_pneumatic_settlement_marker_does_not_settle_other_failures
// D22: the gripper element owns the logical operation. A failure is
// acknowledged only when the Kernel marked every failed participant final
// for its pneumatic transaction (`pneumatic_transaction_final` "true");
// every other failure keeps its typed result and nothing is sent for it (it
// stays retained for Reset).
TEST_F(Bench, PneumaticSettlementMarkerDoesNotSettleOtherFailures) {
  host.plan = TwoValvesOneInput(false);
  const std::vector<std::pair<std::string, Object>> cases{
      {"empty", FailedLogical({})},
      {"position_failure", FailedLogical({FinalPneumaticFailure(CanonicalValue(nullptr))})},
      {"active_sibling", FailedLogical({FinalPneumaticFailure(), Participant("executing")})},
      {"interrupted_sibling", FailedLogical({FinalPneumaticFailure(), Participant("stopped")})},
      {"unmarked_sibling", FailedLogical({FinalPneumaticFailure(), Participant("failed")})},
      {"boolean_marker", FailedLogical({FinalPneumaticFailure(CanonicalValue(true))})},
      {"intervention_required", FailedLogical({FinalPneumaticFailure()}, "intervention_required")},
      {"all_completed", FailedLogical({Participant("completed")})},
  };
  std::uint64_t id = 170U;
  for (const auto &[name, end] : cases) {
    SCOPED_TRACE(name);
    host.logical_end = end;
    router.Route(Req(id, Gripper(), "gripper_command", GripperCommand("open", 0.0)));
    Expect(id, Frame::kAccepted);
    const auto result = Expect(id, Frame::kResult);
    EXPECT_EQ(Text(result.value, "outcome"), "failed");
    EXPECT_EQ(Text(Find(result.value, "error")->as_object(), "code"), "command_failed");
    EXPECT_TRUE(host.AcknowledgeRequests().empty());
    ++id;
  }
  // The marked final failure is acknowledged at its exact revision.
  host.logical_end = FailedLogical({FinalPneumaticFailure(), Participant("completed")});
  router.Route(Req(id, Gripper(), "gripper_command", GripperCommand("open", 0.0)));
  Expect(id, Frame::kAccepted);
  const auto result = Expect(id, Frame::kResult);
  EXPECT_EQ(Text(result.value, "outcome"), "failed");
  const auto &error = Find(result.value, "error")->as_object();
  EXPECT_EQ(Text(error, "code"), "command_failed");
  EXPECT_EQ(Text(Find(error, "details")->as_object(), "reason"), "delivery_reply_lost");
  const auto acknowledged = host.AcknowledgeRequests();
  ASSERT_EQ(acknowledged.size(), 1U);
  EXPECT_EQ(Find(acknowledged[0], "expected_operation_revision")->as_number(), 7.0);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_final_pneumatic_failure_waits_for_owner_acknowledgement_without_resending
// While the Kernel refuses the acknowledgement because the admitted
// dispatch has not returned (`operation_effect_in_flight`), the element
// holds it with its result unsent and sends the same acknowledgement again
// on the change signal; the command is never sent again.
TEST_F(Bench, FinalPneumaticFailureWaitsForOwnerAcknowledgementWithoutResending) {
  host.plan = TwoValvesOneInput(false);
  host.logical_end = FailedLogical({FinalPneumaticFailure()});
  host.SetAcknowledgeInFlight(true);
  router.Route(Req(190U, Gripper(), "gripper_command", GripperCommand("open", 0.0)));
  Expect(190U, Frame::kAccepted);
  ASSERT_TRUE(host.AcknowledgedAtLeast(1U));
  EXPECT_TRUE(link.Silent(190U));
  host.SetAcknowledgeInFlight(false);
  signal_.Notify();         // the dispatch returned
  elements_.ResendHeld();   // the ends thread's pass after the change
  const auto result = Expect(190U, Frame::kResult);
  EXPECT_EQ(Text(result.value, "outcome"), "failed");
  EXPECT_EQ(Text(Find(result.value, "error")->as_object(), "code"), "command_failed");
  // The logical position was recorded once; each acknowledgement is the
  // same request at revision 7.
  const auto valves = host.Valves();
  EXPECT_EQ(std::count(valves.begin(), valves.end(), std::string("logical")), 1);
  const auto acknowledged = host.AcknowledgeRequests();
  ASSERT_GE(acknowledged.size(), 2U);
  for (const auto &request : acknowledged) {
    EXPECT_EQ(Find(request, "expected_operation_revision")->as_number(), 7.0);
    EXPECT_EQ(Text(Find(request, "request_context")->as_object(), "request_key"), kLogicalAcknowledgeKey);
  }
}

/// An engine `acknowledge_completed` of a completed operation at revision 7.
Object AcknowledgeMembers() {
  return Object{{"request", CanonicalValue(Object{
                                {"operation_id", CanonicalValue(100.0)},
                                {"expected_operation_revision", CanonicalValue(7.0)},
                                {"reason", CanonicalValue("Program node consumed completed evidence")}})}};
}

// The robot's and the servo gripper's `acknowledge_completed` (§3.2):
// refused `operation_effect_in_flight`, the host holds it with nothing sent
// to the engine, sends the same request again on the Kernel's change signal
// (the ends thread) and answers the engine once, with the final answer.
TEST_F(Bench, AnAcknowledgementRefusedInFlightIsHeldAndAnsweredOnceFinal) {
  elements_.Start();
  std::uint64_t id = 400U;
  for (const auto &element : {Robot(), Gripper()}) {
    SCOPED_TRACE(Text(element, "kind"));
    const auto before = host.AcknowledgeRequests().size();
    host.SetAcknowledgeInFlight(true);
    router.Route(Req(id, element, "acknowledge_completed", AcknowledgeMembers()));
    ASSERT_TRUE(host.AcknowledgedAtLeast(before + 1U));
    EXPECT_TRUE(link.Silent(id));  // the in-flight refusal never reaches the engine
    host.SetAcknowledgeInFlight(false);
    signal_.Notify();  // the dispatch returned
    Expect(id, Frame::kResult);
    const auto acknowledged = host.AcknowledgeRequests();
    ASSERT_GE(acknowledged.size(), before + 2U);
    for (auto it = acknowledged.begin() + static_cast<std::ptrdiff_t>(before); it != acknowledged.end(); ++it)
      EXPECT_EQ(*it, Find(AcknowledgeMembers(), "request")->as_object());
    // Final: never sent again, never answered again.
    const auto sent = acknowledged.size();
    signal_.Notify();
    elements_.ResendHeld();
    EXPECT_EQ(host.AcknowledgeRequests().size(), sent);
    EXPECT_TRUE(link.Silent(id));
    ++id;
  }
  elements_.Stop();  // before the router ends
}

// A held acknowledgement ends with its run: `close_run` answers it with the
// Kernel's last refusal, and it is not sent again.
TEST_F(Bench, AHeldAcknowledgementEndsWithItsRun) {
  host.SetAcknowledgeInFlight(true);
  router.Route(Req(410U, Robot(), "acknowledge_completed", AcknowledgeMembers()));
  ASSERT_TRUE(host.AcknowledgedAtLeast(1U));
  EXPECT_TRUE(link.Silent(410U));
  router.Route(Req(411U, Kind("run"), "close_run", {}, std::nullopt));
  Expect(411U, Frame::kAccepted);
  EXPECT_EQ(Refused(410U), "invalid_state_transition");
  Expect(411U, Frame::kResult);
  signal_.Notify();
  elements_.ResendHeld();
  EXPECT_EQ(host.AcknowledgeRequests().size(), 1U);
}

TEST_F(Bench, AnotherNodesCommandFollowsInSendOrderAndALatchedCellRefuses) {
  // Pneumatic, command in progress | gripper_command from another node:
  // applied after it. Cell latched | command: the write's typed refusal.
  host.plan = TwoValvesOneInput(false);
  router.Route(Req(130U, Gripper(), "gripper_command", GripperCommand("open", 0.0)));
  router.Route(Req(131U, Gripper(), "gripper_command", GripperCommand("close", 0.0), "n2"));
  Expect(130U, Frame::kAccepted);
  Expect(130U, Frame::kResult);
  Expect(131U, Frame::kAccepted);
  Expect(131U, Frame::kResult);
  const auto order = link.Order();
  EXPECT_LT(std::find(order.begin(), order.end(), 130U), std::find(order.begin(), order.end(), 131U));
  // A latch arriving mid-command: the next valve write's typed refusal is
  // the command's typed result.
  host.valve_refusal = HostRefusal("cell_latched", "latched");
  router.Route(Req(132U, Gripper(), "gripper_command", GripperCommand("open", 0.0)));
  Expect(132U, Frame::kAccepted);
  const auto result = Expect(132U, Frame::kResult);
  EXPECT_EQ(Text(result.value, "outcome"), "failed");
  EXPECT_EQ(Text(Find(result.value, "error")->as_object(), "code"), "cell_latched");
  // Latched before: refused at admission, as io.set_output, nothing written.
  const auto written = host.Valves().size();
  host.admission_refusal = HostRefusal("cell_latched", "latched");
  router.Route(Req(133U, Gripper(), "gripper_command", GripperCommand("open", 0.0)));
  EXPECT_EQ(Refused(133U), "cell_latched");
  EXPECT_EQ(host.Valves().size(), written);
}

// ---------------------------------------------------------------------------
// §5.3 I/O device

TEST_F(Bench, IoWritesOnTheDeviceLineReadsAtOnceWatchesKeptUntilReleased) {
  // Idle | Write: on its line, the device's real result (today's call).
  router.Route(Req(140U, Io(), "set_io_output", {{"request", CanonicalValue(Object{})}}));
  Expect(140U, Frame::kResult);
  EXPECT_EQ(host.Calls().back().command, "set_io_output");
  EXPECT_EQ(host.Calls().back().lane, Lane::kStableKernel);
  // Any | Read: at once, never behind a write.
  router.Route(Req(141U, Io(), "query_target", {{"query", CanonicalValue(Object{})}}));
  Expect(141U, Frame::kResult);
  // Cell latched | Write: today's typed refusal.
  host.answers["set_io_output"] = HostRefusal("cell_latched", "latched");
  router.Route(Req(142U, Io(), "set_io_output", {{"request", CanonicalValue(Object{})}}));
  EXPECT_EQ(Refused(142U), "cell_latched");
  host.answers.erase("set_io_output");
  // Any | Watch level or edge: registered (the trigger travels in today's
  // `io_watch_request.v4`), F1 bound; Release: a match already met is the
  // watch's result, before the release's.
  const Object watch{{"attribution", CanonicalValue(Object{})},
                     {"request", CanonicalValue(Object{{"trigger", CanonicalValue("edge")}})}};
  router.Route(Req(143U, Io(), "register_io_watch", watch));
  const auto accepted = Expect(143U, Frame::kAccepted);
  ASSERT_TRUE(Find(accepted.value, "registration"));
  EXPECT_EQ(host.Calls().back().members, watch);
  {
    const std::lock_guard lock(facts.mutex);
    EXPECT_EQ(facts.watches, std::vector<std::uint64_t>{143U});
  }
  host.io_watch_met = Object{{"matched_sample", CanonicalValue(Object{})}};
  router.Route(Req(144U, Io(), "release_io_watch",
                   {{"attribution", CanonicalValue(Object{})},
                    {"registration", *Find(accepted.value, "registration")}}));
  EXPECT_EQ(Text(Expect(143U, Frame::kResult).value, "outcome"), "matched");
  Expect(144U, Frame::kResult);
  const auto order = link.Order();
  EXPECT_LT(std::find(order.begin(), order.end(), 143U) - order.begin(),
            std::find(order.begin(), order.end(), 144U) - order.begin() + 1);
  // Follow / unfollow: phase 5.
  router.Route(Req(145U, Io(), "follow"));
  EXPECT_EQ(Refused(145U), "engine_request_not_available");
}

TEST_F(Bench, IoAThirdOutstandingWriteOfOneNodeStallsTheDevice) {
  // Two writes in flight | a third of the same writing node: refused
  // `io_device_stalled` (O10).
  Gate gate;
  host.valve_gate = &gate;
  host.plan = TwoValvesOneInput(false);
  // The pneumatic command's two valves are this node's two writes, held on
  // the device line; a third write of the node is refused.
  router.Route(Req(150U, Gripper(), "gripper_command", GripperCommand("open", 0.0)));
  Expect(150U, Frame::kAccepted);
  ASSERT_TRUE(gate.Entered());
  router.Route(Req(151U, Io(), "set_io_output", {{"request", CanonicalValue(Object{})}}));
  router.Route(Req(152U, Io(), "set_io_output", {{"request", CanonicalValue(Object{})}}));
  EXPECT_EQ(Refused(152U), "io_device_stalled");
  gate.Open();
  Expect(150U, Frame::kResult);
  Expect(151U, Frame::kResult);
}

// ---------------------------------------------------------------------------
// §5.4 Rules

TEST_F(Bench, RulesActivationTodayAndStateWatchesLevelOrEdge) {
  router.Route(Req(160U, Kind("rules"), "set_rule_active", {{"rule_id", CanonicalValue("door")}}));
  Expect(160U, Frame::kResult);
  router.Route(Req(161U, Kind("rules"), "reset_rule_activation"));
  Expect(161U, Frame::kResult);
  // watch_value on interrupt_state.<rule>: kept when met (F1); a short trip
  // is caught at the source.
  router.Route(Req(162U, Kind("rules"), "watch_value",
                   {{"key", CanonicalValue("interrupt_state.door")},
                    {"trigger", CanonicalValue("edge")},
                    {"value", CanonicalValue("tripped")}}));
  Expect(162U, Frame::kAccepted);
  const auto calls = host.Calls();
  EXPECT_EQ(calls.back().command, "register_rule_state_watch");
  EXPECT_TRUE(Find(calls.back().members, "edge")->as_bool());
  EXPECT_EQ(Text(calls.back().members, "rule"), "door");
  // Ended by its cancel: matched (met first) or interrupted.
  host.rule_watch_met = Object{{"matched", CanonicalValue(Object{})}};
  router.Route(Req(163U, Kind("rules"), "cancel", Cancel(162U)));
  EXPECT_EQ(Text(Expect(162U, Frame::kResult).value, "outcome"), "matched");
  Expect(163U, Frame::kResult);
  EXPECT_EQ(host.released_rule_watches, std::vector<std::uint64_t>{5U});
  // `!=` as Wait for value has it on a string key.
  router.Route(Req(164U, Kind("rules"), "watch_value",
                   {{"key", CanonicalValue("interrupt_state.door")},
                    {"operator", CanonicalValue("!=")},
                    {"value", CanonicalValue("tripped")}}));
  Expect(164U, Frame::kAccepted);
  EXPECT_TRUE(Find(host.Calls().back().members, "not_equal")->as_bool());
  // What Wait for value refuses on a string key: an ordering operator or a
  // tolerance.
  router.Route(Req(165U, Kind("rules"), "watch_value",
                   {{"key", CanonicalValue("interrupt_state.door")},
                    {"operator", CanonicalValue("<")},
                    {"value", CanonicalValue("tripped")}}));
  EXPECT_EQ(Refused(165U), "watch_value_condition_unsupported");
  router.Route(Req(166U, Kind("rules"), "watch_value",
                   {{"key", CanonicalValue("interrupt_state.door")},
                    {"tolerance", CanonicalValue(0.5)},
                    {"value", CanonicalValue("tripped")}}));
  EXPECT_EQ(Refused(166U), "watch_value_condition_unsupported");
  // A value that is no rule state is registered as today compares it.
  router.Route(Req(167U, Kind("rules"), "watch_value",
                   {{"key", CanonicalValue("interrupt_state.door")},
                    {"value", CanonicalValue("open")}}));
  Expect(167U, Frame::kAccepted);
  EXPECT_EQ(Text(host.Calls().back().members, "expected"), "unknown");
}

// ---------------------------------------------------------------------------
// §5.5 Program values

TEST_F(Bench, ValuesInSequenceOrderAndASourceNotReadyWaitsForItsFact) {
  router.Route(Req(170U, Kind("values"), "publish_program_bbkeys", {{"publication", CanonicalValue(1.0)}}));
  router.Route(Req(171U, Kind("values"), "publish_program_bbkeys", {{"publication", CanonicalValue(2.0)}}));
  Expect(170U, Frame::kResult);
  Expect(171U, Frame::kResult);
  const auto calls = host.Calls();
  ASSERT_GE(calls.size(), 2U);
  EXPECT_EQ(Find(calls[calls.size() - 2].members, "publication")->as_number(), 1.0);
  EXPECT_EQ(Find(calls.back().members, "publication")->as_number(), 2.0);
  // Source not ready | baseline frame: refused; the source stays pending
  // (O20), noted before the refusal.
  host.answers["publish_program_bbkeys"] = HostRefusal("bb_source_not_ready", "not yet");
  router.Route(Req(172U, Kind("values"), "publish_program_bbkeys"));
  EXPECT_EQ(Refused(172U), "bb_source_not_ready");
  const std::lock_guard lock(facts.mutex);
  EXPECT_EQ(facts.pending_sources, std::vector<std::uint64_t>{kRun});
}

// O20: the run-less source between runs (no run in the request) is noted
// pending too, as run 0.
TEST_F(Bench, ARunLessSourceNotReadyIsNotedAsRunZero) {
  host.answers["publish_program_bbkeys"] = HostRefusal("bb_source_not_ready", "not yet");
  el::Request request = Req(173U, Kind("values"), "publish_program_bbkeys", {}, std::nullopt);
  request.program_run_id.reset();
  router.Route(std::move(request));
  EXPECT_EQ(Refused(173U), "bb_source_not_ready");
  const std::lock_guard lock(facts.mutex);
  EXPECT_EQ(facts.pending_sources, std::vector<std::uint64_t>{0U});
}

// ---------------------------------------------------------------------------
// §5.7 Planner

TEST_F(Bench, PlanningJobsAreAcceptedThenTheirResultIsPushed) {
  router.Route(Req(180U, Kind("planner"), "plan_pick", {{"intent", CanonicalValue(Object{})}}));
  Expect(180U, Frame::kAccepted);
  const auto result = Expect(180U, Frame::kResult);
  EXPECT_TRUE(Find(result.value, "planning_job"));
  const std::lock_guard lock(facts.mutex);
  EXPECT_EQ(facts.jobs, std::vector<std::string>{"pick-1"});
}

TEST_F(Bench, PlanningCancelSendsTheAcceptedJobIdToTheStableKernel) {
  auto &gate = host.planning_gate.emplace();
  router.Route(Req(181U, Kind("planner"), "plan_pick", {{"intent", CanonicalValue(Object{})}}));
  Expect(181U, Frame::kAccepted);
  EXPECT_TRUE(gate.Entered());
  router.Route(Req(182U, Kind("planner"), "cancel", Cancel(181U)));
  EXPECT_EQ(Text(Expect(182U, Frame::kResult).value, "outcome"), "cancelling");
  gate.Open();
  Expect(181U, Frame::kResult);

  const auto calls = host.Calls();
  ASSERT_EQ(calls.size(), 1U);
  EXPECT_EQ(calls.front().command, "cancel_planning_job");
  EXPECT_EQ(calls.front().lane, Lane::kStableKernel);
  EXPECT_EQ(calls.front().members.size(), 1U);
  EXPECT_EQ(Text(calls.front().members, "job_id"), "pick-1");
}

// ---------------------------------------------------------------------------
// §5.8 Run scope

TEST_F(Bench, RunScopeOpenCloseAndTodaysRunCommands) {
  // Held | Run/Resume, Frozen | release_halt: today's commands, the
  // composition at once by try_lock.
  router.Route(Req(190U, Kind("run"), "release_program_selection", {}, std::nullopt));
  Expect(190U, Frame::kResult);
  EXPECT_EQ(host.Calls().back().lane, Lane::kComposition);
  host.answers["release_program_selection"] =
      HostRefusal("program_selection_revision_stale", "stale");  // revision moved
  router.Route(Req(191U, Kind("run"), "release_program_selection", {}, std::nullopt));
  EXPECT_EQ(Refused(191U), "program_selection_revision_stale");
  // Any | stop_program_run: applied on arrival, the Stop path.
  router.Route(Req(192U, Kind("run"), "stop_program_run", {}, std::nullopt));
  Expect(192U, Frame::kAccepted);
  EXPECT_EQ(host.Calls().back().lane, Lane::kStableKernel);
  // Any | close_run: everything of the run released, then its result; a
  // later request of the run is refused at its capacity.
  router.Route(Req(193U, Io(), "register_io_watch", {{"request", CanonicalValue(Object{})}}));
  Expect(193U, Frame::kAccepted);
  host.close_run_busy = true;
  router.Route(Req(194U, Kind("run"), "close_run", {}, std::nullopt));
  Expect(194U, Frame::kAccepted);
  EXPECT_EQ(Refused(194U), "apply_in_progress");
  host.close_run_busy = false;
  router.Route(Req(195U, Kind("run"), "close_run", {}, std::nullopt));
  Expect(195U, Frame::kAccepted);
  EXPECT_EQ(Text(Expect(193U, Frame::kResult).value, "outcome"), "interrupted");
  Expect(195U, Frame::kResult);
  EXPECT_EQ(host.released_run_rule_watches, std::vector<std::uint64_t>{kRun});
  {
    const std::lock_guard lock(facts.mutex);
    EXPECT_EQ(facts.closed_runs, std::vector<std::uint64_t>{kRun});
  }
  router.Route(Req(196U, Robot(), "submit"));
  EXPECT_EQ(Refused(196U), "engine_link_capacity_exceeded");
  // No run | open_run while an Apply holds the composition: typed refusal,
  // no capacities.
  host.open_run_busy = true;
  const auto answered = host.answered_runs.size();
  router.Route(Req(197U, Kind("run"), "open_run", {}, std::nullopt));
  EXPECT_EQ(Refused(197U), "apply_in_progress");
  // OD-429: a refused open_run opens no run for F3.
  EXPECT_EQ(host.answered_runs.size(), answered);
  router.Route(Req(198U, Robot(), "submit"));
  EXPECT_EQ(Refused(198U), "engine_link_capacity_exceeded");
}

// KEEP-AS-REFERENCE test_production_ports.py::test_program_scope_reset_releases_terminal_residency_once
// The run's close is accepted while its terminal work retires, and the
// element line cannot delay another element or finish the close early.
TEST_F(Bench, CloseRunWaitsForKernelRetirementOnItsOwnLine) {
  Gate retirement;
  host.retirement_gate = &retirement;
  router.Route(Req(400U, Io(), "register_io_watch", {{"request", CanonicalValue(Object{})}}));
  Expect(400U, Frame::kAccepted);
  router.Route(Req(401U, Kind("run"), "close_run", {}, std::nullopt));
  Expect(401U, Frame::kAccepted);
  const bool retirement_entered = retirement.Entered();
  EXPECT_TRUE(retirement_entered);
  EXPECT_TRUE(link.Silent(401U));
  EXPECT_TRUE(link.Silent(400U));
  // This request takes the at-once path even while the run's line waits.
  router.Route(Req(402U, Kind("rules"), "reset_rule_activation", {}, std::nullopt));
  Expect(402U, Frame::kResult);
  retirement.Open();
  EXPECT_EQ(Text(Expect(400U, Frame::kResult).value, "outcome"), "interrupted");
  Expect(401U, Frame::kResult);
  const auto calls = host.Calls();
  const auto retired = std::find_if(calls.begin(), calls.end(), [](const FakeHost::Call &call) {
    return call.command == "retire_run_operations";
  });
  ASSERT_NE(retired, calls.end());
  EXPECT_EQ(*Find(retired->members, "program_run_id"), CanonicalValue(static_cast<double>(kRun)));
  EXPECT_EQ(std::count_if(calls.begin(), calls.end(), [](const FakeHost::Call &call) {
              return call.command == "retire_run_operations";
            }), 1);
}

TEST_F(Bench, ARefusedRetirementLeavesTheRunOpenForReset) {
  host.retirement_refusal = HostRefusal("operation_reset_failed", "retirement refused");
  router.Route(Req(410U, Io(), "register_io_watch", {{"request", CanonicalValue(Object{})}}));
  Expect(410U, Frame::kAccepted);
  router.Route(Req(411U, Kind("run"), "close_run", {}, std::nullopt));
  Expect(411U, Frame::kAccepted);
  EXPECT_EQ(Refused(411U), "operation_reset_failed");
  EXPECT_TRUE(link.Silent(410U));
  EXPECT_TRUE(host.released_run_rule_watches.empty());

  host.retirement_refusal.reset();
  router.Route(Req(412U, Kind("run"), "close_run", {}, std::nullopt));
  Expect(412U, Frame::kAccepted);
  Expect(410U, Frame::kResult);
  Expect(412U, Frame::kResult);
}

// ---------------------------------------------------------------------------
// §5.9 Simulator and the cell

TEST_F(Bench, SimulatorRequestsAreRefusedTypedUntilWiredAndCellStopIsAStop) {
  router.Route(Req(200U, Kind("simulator"), "simulation_reset"));
  EXPECT_EQ(Refused(200U), "engine_request_not_available");
  router.Route(Req(201U, Kind("cell"), "cell_stop", {}, std::nullopt));
  Expect(201U, Frame::kAccepted);
  host.stops_complete[9U] = Object{{"contained", CanonicalValue(true)}};
  EXPECT_TRUE(PumpUntilEnded());
  Expect(201U, Frame::kResult);
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
