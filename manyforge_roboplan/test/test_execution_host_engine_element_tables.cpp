// E5 element tables, one table-driven test per element (industrial
// execution model §1 E5, Test line: "one table-driven test per element covers
// every state and request pair, including quick successions (cancel, start,
// Stop); a slow request on one element adds no measurable delay to another").
//
// Every cell is one (state, request) pair of the engine-receiver contract §5
// (ENGINE-RECEIVER-CONTRACT.md, "5. Element tables (E5)") or one of its rapid
// successions, driven through the real router (S1.5) and the real element
// tables (S1.7). The state is set by the fake Kernel below; its replies are
// made by the host's own encoders (execution_host_responses.hpp: AcceptedValue,
// StopAcceptedValue, ErrorResponse, IoOutputWriteResponseValue,
// EngineMotionEndValue, EngineStopResultValue), so a cell reads what the
// engine would read on L1 (AGENTS.md "Test stand-ins match real peers", C13).
// A cell's expected outcome cites its contract row; a row the contract leaves
// open is a TODO naming the question.
//
// Outcomes are written as the engine sees them:
//   "accepted"                 the request's `accepted` frame
//   "result:<outcome>"         its `result` (the `outcome` member, or "ok")
//   "refused:<code>"           its typed refusal
// and a cell joins the frames of the requests it names with " | ".
//
// No sleeps: waits are bounded condition waits; ends are pumped explicitly.
#include "execution_host_engine_elements.hpp"
#include "execution_host_responses.hpp"

#include <gtest/gtest.h>
#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <chrono>
#include <thread>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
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
namespace codes = core::error_codes;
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
  std::optional<Frame> Next(std::uint64_t request_id, std::chrono::milliseconds bound = kBound) {
    std::unique_lock lock(mutex_);
    std::optional<Frame> found;
    ready_.wait_for(lock, bound, [&] {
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
  std::vector<std::uint64_t> Order() {
    const std::lock_guard lock(mutex_);
    return sent_;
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

// ---------------------------------------------------------------------------
// The Kernel's replies, by the host's own encoders.

/// Today's typed refusal, as the surface sends it (`ErrorResponse`), read as
/// the element reads every reply of today's command (`AnswerOf`).
Answer Refusal(std::string_view code) {
  return AnswerOf(ErrorResponse(std::string(code), "fake kernel"));
}

/// Today's `submit` reply (execution_host_surface.cpp, the submit response):
/// the acceptance by `AcceptedValue`. `active_tcp` is the composition's
/// baseline (`ActiveTcpBaselineValue`), empty here.
Answer SubmitAccepted(std::uint64_t operation_id) {
  core::OperationAcceptedDTO accepted{
      core::RequestKey::Make(core::RequestKeyClass::kProgramDerived, 0U, kRun, operation_id),
      core::RequestReplayStatusDTO::kAcceptedNew,
      core::OperationNumber(operation_id),
      core::OperationRevision(1U),
      {},
      100};
  return AnswerOf(CanonicalValue(Object{
      {"accepted", AcceptedValue(accepted)},
      {"active_tcp", CanonicalValue(CanonicalValue::Array{})},
      {"api_version", CanonicalValue("manyforge.execution_command_response.v7")},
      {"command", CanonicalValue("submit")},
      {"ok", CanonicalValue(true)},
      {"operations_change", CanonicalValue(3.0)}}));
}

/// Today's Stop acceptance (the surface's `accepted_response` with
/// `StopAcceptedValue`), event 9.
Answer StopAccepted(std::string_view command) {
  core::StopAcceptedDTO accepted;
  accepted.request_key = core::RequestKey::Make(core::RequestKeyClass::kProgramDerived, 0U, kRun, 900U);
  accepted.event_id = core::StopEventId(9U);
  return AnswerOf(CanonicalValue(Object{
      {"accepted", StopAcceptedValue(accepted)},
      {"api_version", CanonicalValue("manyforge.execution_command_response.v7")},
      {"command", CanonicalValue(std::string(command))},
      {"ok", CanonicalValue(true)}}));
}

/// Today's `publish_program_bbkeys` acknowledgement
/// (execution_host_surface.cpp `ProgramBlackboardResponse`, 916-930).
// TODO(C13): the acknowledgement is built inline in the surface; there is
// no standalone encoder to call, so its members are copied from there.
Answer ValuesAcknowledged(bool accepted) {
  return AnswerOf(CanonicalValue(Object{
      {"api_version", CanonicalValue("manyforge.execution_command_response.v7")},
      {"command", CanonicalValue("publish_program_bbkeys")},
      {"ok", CanonicalValue(true)},
      {"status", CanonicalValue(accepted ? "accepted" : "superseded")}}));
}

/// A motion's end as the host port makes it (`EngineHostPort::MotionEnd`).
Object MotionEndOf(std::uint64_t operation_id, core::OperationStateKind state,
                   bool preempted = false) {
  core::OperationStateDTO operation{core::OperationNumber(operation_id),
                                    core::OperationRevision(4U),
                                    core::ProgramBindingId("binding.fixture"),
                                    core::ProgramRunNumber(kRun),
                                    state,
                                    {},
                                    105,
                                    std::nullopt,
                                    std::nullopt};
  if (preempted)
    operation.preemption = core::OperationPreemptionDTO{
        core::OperationPreemptionKind::kPreempted,
        {core::OperationNumber(operation_id + 1U), core::ProgramNodeInstanceId("n2"),
         core::NodeAttemptNumber(1U)}};
  const auto name = std::string(StateName(state));
  const auto preemption =
      operation.preemption ? std::string(core::to_string(operation.preemption->kind)) : std::string{};
  return EngineMotionEndValue(operation, OperationStateValue(operation), MotionOutcome(name, preemption),
                              name, false);
}

/// A completed Stop's result as the host port makes it (`EngineStopResultValue`).
Object StopEndOf() {
  core::StopEventStatusDTO stop;
  stop.event_id = core::StopEventId(9U);
  stop.request_key = core::RequestKey::Make(core::RequestKeyClass::kProgramDerived, 0U, kRun, 900U);
  stop.complete = true;
  stop.result = core::StopEventResult::kStopped;
  stop.accepted_at_ns = 100;
  stop.completed_at_ns = 175;
  return EngineStopResultValue(stop);
}

/// Today's Kernel and surface, scripted per cell; thread-safe (lines and
/// the pool call from their workers).
class FakeKernel final : public EngineHost {
 public:
  /// A refusal or reply by today's command, set by the cell.
  void Script(std::string command, Answer answer) {
    const std::lock_guard lock(mutex_);
    scripted_[std::move(command)] = std::move(answer);
  }
  void Unscript(const std::string &command) {
    const std::lock_guard lock(mutex_);
    scripted_.erase(command);
  }
  /// Called at the entry of every today's command (gates).
  std::function<void(std::string_view command, const Object &members)> on_run;
  /// Called at the entry of every valve write (gates).
  std::function<void(const PneumaticValve &)> on_valve;

  void End(std::uint64_t operation_id, core::OperationStateKind state, bool preempted = false) {
    const std::lock_guard lock(mutex_);
    ended_[operation_id] = MotionEndOf(operation_id, state, preempted);
  }
  void CompleteStop() {
    const std::lock_guard lock(mutex_);
    stop_complete_ = true;
  }
  std::vector<std::string> Commands() {
    const std::lock_guard lock(mutex_);
    return commands_;
  }
  std::vector<std::uint64_t> Cancelled() {
    const std::lock_guard lock(mutex_);
    return cancelled_;
  }
  std::vector<std::string> Valves() {
    const std::lock_guard lock(mutex_);
    return valves_;
  }
  PneumaticPlan plan;
  bool inputs_wait_for_cancel{};
  std::optional<LinkError> valve_refusal;
  /// The valves' admission refusal (`admit_output_write`, e.g. a latch).
  std::optional<LinkError> admission_refusal;

  Answer Run(std::string_view command, const Object &members, Lane,
             std::stop_token) noexcept override {
    {
      const std::lock_guard lock(mutex_);
      commands_.emplace_back(command);
    }
    if (on_run) on_run(command, members);
    {
      const std::lock_guard lock(mutex_);
      const auto scripted = scripted_.find(std::string(command));
      if (scripted != scripted_.end()) return scripted->second;
    }
    if (command == "submit") {
      std::uint64_t operation = 0U;
      {
        const std::lock_guard lock(mutex_);
        operation = next_operation_++;
      }
      return SubmitAccepted(operation);
    }
    if (command == "stop" || command == "cell_stop" || command == "stop_program_run" ||
        command == "stop_program_selection") {
      // The Kernel's hold: a group Stop, Stop all or Program Stop holds the
      // nodes it covers (every node here); an operation's Stop holds none.
      const std::lock_guard lock(mutex_);
      if (command != "stop") node_held_ = true;
      return StopAccepted(command);
    }
    if (command == "set_io_output")
      return AnswerOf(IoOutputWriteResponseValue({core::ActionOutcome::kSucceeded, std::nullopt}));
    if (command == "publish_program_bbkeys") return ValuesAcknowledged(true);
    if (command == "register_io_watch")
      return Object{{"registration", CanonicalValue(Object{{"registration_id", CanonicalValue("1")}})},
                    {"result", CanonicalValue(Object{{"state", CanonicalValue("pending")}})}};
    return Object{};
  }
  std::optional<Object> MotionEnd(std::uint64_t operation_id) noexcept override {
    const std::lock_guard lock(mutex_);
    const auto found = ended_.find(operation_id);
    if (found == ended_.end()) return std::nullopt;
    return found->second;
  }
  Answer CancelMotion(std::uint64_t operation_id, const Object &) noexcept override {
    const std::lock_guard lock(mutex_);
    cancelled_.push_back(operation_id);
    return Object{};
  }
  std::optional<Object> ServoGraspCheck(const Object &) noexcept override { return std::nullopt; }
  Answer ReadServoGrasp(const Object &) noexcept override {
    return Object{{"confirmed", CanonicalValue(true)}};
  }
  Answer StopPose(const CanonicalValue &, std::string_view) noexcept override { return Object{}; }
  std::optional<Object> StopEnd(std::uint64_t event_id) noexcept override {
    const std::lock_guard lock(mutex_);
    if (event_id != 9U || !stop_complete_) return std::nullopt;
    return StopEndOf();
  }
  std::optional<Object> ControlEnd(std::uint64_t, const core::RequestKey &,
                                   std::uint64_t) noexcept override {
    return std::nullopt;
  }
  Answer PlanJob(std::string_view, const Object &, const std::function<void(Object)> &,
                 std::stop_token) noexcept override {
    return Refusal(codes::kEngineRequestNotAvailable);
  }
  Answer OpenRun(std::uint64_t, const Object &, er::RunCapacities &capacities) noexcept override {
    if (open_run_busy) return HostRefusal(std::string(codes::kApplyInProgress), "busy");
    // Sized as `SizeRunCapacities` would for a Program naming these
    // elements; the capacity rows themselves are E5's third test.
    capacities.any_node = 64U;
    capacities.run_scope = 64U;
    for (const auto *robot : {"r1", "r2", "g1", "p1"})
      capacities.addressed[er::ElementKey{er::ElementKind::kRobot, robot, "arm"}] = 64U;
    for (const auto *device : {"io1", "io2", "slow", "fast"})
      capacities.addressed[er::ElementKey{er::ElementKind::kIo, device, {}}] = 64U;
    return Object{{"program_run_id", CanonicalValue(static_cast<double>(kRun))}};
  }
  bool open_run_busy{};
  std::optional<LinkError> CloseRunGate() noexcept override { return std::nullopt; }
  std::optional<LinkError> RetireRunOperations(std::uint64_t, std::stop_token) noexcept override {
    return std::nullopt;
  }
  Answer RegisterRuleWatch(std::uint64_t, std::string_view, std::string_view, bool,
                           bool) noexcept override {
    return Object{{"watch_id", CanonicalValue(5.0)}};
  }
  void ReleaseRuleWatch(std::uint64_t) noexcept override {}
  void ReleaseRunRuleWatches(std::uint64_t) noexcept override {}
  engine_facts::WatchRead RuleWatchReader(std::uint64_t) override {
    return [] { return std::optional<Object>{}; };
  }
  engine_facts::WatchRead IoWatchReader(const CanonicalValue &) override {
    return [this] {
      const std::lock_guard lock(mutex_);
      return io_watch_met_;
    };
  }
  void MeetIoWatch() {
    const std::lock_guard lock(mutex_);
    io_watch_met_ = Object{{"matched_sample", CanonicalValue(Object{})}};
  }
  engine_facts::ReadyProbe ValueSourceProbe(std::uint64_t, const Object &) override {
    return [] { return std::optional<Object>{}; };
  }
  std::variant<PneumaticPlan, LinkError> ResolvePneumatic(std::uint64_t, const Object &) noexcept override {
    return plan;
  }
  std::optional<LinkError> AdmitValves(const PneumaticPlan &) noexcept override {
    return admission_refusal;
  }
  bool NodeHeld(std::uint64_t, const el::NodeAddress &) noexcept override {
    const std::lock_guard lock(mutex_);
    return node_held_;
  }
  Answer WriteValve(std::uint64_t, const el::NodeAddress &, const PneumaticValve &valve) noexcept override {
    {
      const std::lock_guard lock(mutex_);
      valves_.push_back(valve.signal.find_object_member("signal_name")->as_string());
    }
    if (on_valve) on_valve(valve);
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
  Answer ReadInput(std::uint64_t, const el::NodeAddress &, const PneumaticInput &input) noexcept override {
    return Object{{"value", CanonicalValue(input.expected)}};
  }
  Answer RecordLogicalPosition(const Object &, std::stop_token) noexcept override {
    {
      const std::lock_guard lock(mutex_);
      valves_.emplace_back("logical");
    }
    // A completed logical operation at revision 2 (the shape the
    // acknowledgement reads; production_ports.py's Kernel operation).
    return Object{{"operation_id", CanonicalValue(100.0)},
                  {"outcome", CanonicalValue("succeeded")},
                  {"operation", CanonicalValue(Object{
                                    {"operation_id", CanonicalValue(100.0)},
                                    {"operation_revision", CanonicalValue(2.0)},
                                    {"participants", CanonicalValue(CanonicalValue::Array{CanonicalValue(
                                                         Object{{"state", CanonicalValue("completed")}})})},
                                    {"state", CanonicalValue("completed")}})}};
  }
  bool Dwell(std::chrono::nanoseconds, std::stop_token cancel) noexcept override {
    return !cancel.stop_requested();
  }
  Answer Simulate(std::string_view, const Object &, std::stop_token) noexcept override {
    return Refusal(codes::kEngineRequestNotAvailable);
  }

 private:
  std::mutex mutex_;
  std::map<std::string, Answer> scripted_;
  std::map<std::uint64_t, Object> ended_;
  bool stop_complete_{};
  bool node_held_{};
  std::uint64_t next_operation_{100U};
  std::vector<std::string> commands_;
  std::vector<std::uint64_t> cancelled_;
  std::vector<std::string> valves_;
  std::optional<Object> io_watch_met_;
};

FactHooks NoFacts() {
  return FactHooks{[](std::uint64_t, std::uint64_t) {}, [](std::uint64_t, engine_facts::WatchRead) {},
                   [](std::uint64_t, std::string) {}, [](std::uint64_t, engine_facts::ReadyProbe) {},
                   [](std::uint64_t) {}};
}

// ---------------------------------------------------------------------------
// Requests

Object Robot(const char *component = "r1") {
  return Object{{"command_target_id", CanonicalValue("arm")},
                {"component_id", CanonicalValue(component)},
                {"kind", CanonicalValue("robot")}};
}
Object Gripper(const char *component = "g1") {
  return Object{{"command_target_id", CanonicalValue("arm")},
                {"component_id", CanonicalValue(component)},
                {"kind", CanonicalValue("gripper")}};
}
Object Io(const char *component = "io1") {
  return Object{{"component_id", CanonicalValue(component)}, {"kind", CanonicalValue("io")}};
}
Object Kind(const char *kind) { return Object{{"kind", CanonicalValue(kind)}}; }

el::Request Req(std::uint64_t id, Object element, std::string command, Object members = {},
                std::optional<std::string> node = std::string("n1"), std::uint64_t attempt = 1U) {
  if (command == "submit" && members.empty()) {
    const auto key = core::RequestKey::Make(core::RequestKeyClass::kProgramDerived, 0U, kRun, id);
    members.emplace_back("operation", CanonicalValue(Object{
        {"request_context", CanonicalValue(Object{
            {"request_key", CanonicalValue(core::RequestKeyText(key))},
            {"source_label", CanonicalValue("manyforge_behavior")}})}}));
  }
  if ((command == "stop" || command == "set_io_output" || command == "register_io_watch") &&
      members.empty())
    members.emplace_back("request", CanonicalValue(Object{}));
  el::Request request;
  request.request_id = id;
  request.program_run_id = kRun;
  if (node) request.node = el::NodeAddress{*node, attempt};
  request.element = std::move(element);
  request.command = std::move(command);
  request.members = std::move(members);
  return request;
}
el::Request RunReq(std::uint64_t id, std::string command) {
  return Req(id, Kind("run"), std::move(command), {}, std::nullopt);
}
Object Cancel(std::uint64_t target) {
  return Object{{"target_request_id", CanonicalValue(static_cast<double>(target))}};
}
/// A `set_io_output` naming its signal (the fake's gates read it).
Object Write(const char *signal) {
  return Object{{"request", CanonicalValue(Object{{"signal_id", CanonicalValue(signal)}})}};
}
bool Names(const Object &members, std::string_view signal) {
  const auto *request = Find(members, "request");
  if (request == nullptr || !request->is_object()) return false;
  const auto *id = request->find_object_member("signal_id");
  return id != nullptr && id->is_string() && id->as_string() == signal;
}

Object GripperCommand(const char *position) {
  return Object{
      {"logical_operation",
       CanonicalValue(Object{
           {"attribution", CanonicalValue(Object{})},
           {"operation", CanonicalValue(Object{
                             {"request_context",
                              CanonicalValue(Object{{"request_key", CanonicalValue("4000000000000004000000000000000a")},
                                                    {"source_label", CanonicalValue("manyforge_behavior")}})}})}})},
      {"position", CanonicalValue(position)},
      {"remaining_dwell_s", CanonicalValue(0.0)},
      {"target", CanonicalValue(Object{{"command_target_id", CanonicalValue("arm")},
                                       {"component_id", CanonicalValue("p1")}})}};
}
PneumaticPlan TwoValves(bool with_input) {
  PneumaticPlan plan;
  for (const auto &[signal, value] :
       std::vector<std::pair<const char *, bool>>{{"close_valve", false}, {"open_valve", true}})
    plan.valves.push_back(PneumaticValve{CanonicalValue(Object{{"component_id", CanonicalValue("io1")},
                                                               {"signal_name", CanonicalValue(signal)}}),
                                         "io1", value});
  if (with_input) plan.inputs.push_back(PneumaticInput{CanonicalValue(Object{}), true});
  return plan;
}

// ---------------------------------------------------------------------------
// The bench: the router, the tables and the fake Kernel; the run is opened
// first (contract §5.8 "No run | open_run").

class Bench {
 public:
  explicit Bench(std::size_t pool_workers = 3U)
      : elements_(kernel, NoFacts(), signal_), router(link.Sink(), elements_.Handlers(), pool_workers) {
    elements_.Attach(router);
  }
  bool Open() {
    router.Route(RunReq(1U, "open_run"));
    const auto opened = link.Next(1U);
    return opened && opened->kind == Frame::kResult;
  }
  /// The next frame of `id` as the cell's outcome text.
  std::string Seen(std::uint64_t id, std::chrono::milliseconds bound = kBound) {
    const auto frame = link.Next(id, bound);
    if (!frame) return "silent";
    switch (frame->kind) {
      case Frame::kAccepted:
        return "accepted";
      case Frame::kRefusal:
        return "refused:" + frame->code;
      case Frame::kResult: {
        // Today's I/O write nests its outcome in `result`
        // (IoOutputWriteResponseValue).
        const auto *nested = Find(frame->value, "result");
        const auto &value = nested && nested->is_object() ? nested->as_object() : frame->value;
        auto outcome = Text(value, "outcome");
        if (outcome.empty()) outcome = Text(value, "status");
        if (outcome.empty()) outcome = "ok";
        if (const auto *error = Find(value, "error"); error && error->is_object())
          outcome += ":" + Text(error->as_object(), "code");
        return "result:" + outcome;
      }
    }
    return "silent";
  }
  /// Every frame of `id` until its end (accepted frames and the end).
  std::string Ends(std::uint64_t id) {
    std::string seen = Seen(id);
    while (seen == "accepted") {
      const auto next = Seen(id);
      seen += " " + next;
      if (next != "accepted") break;
    }
    return seen;
  }
  void End(std::uint64_t operation, core::OperationStateKind state, bool preempted = false) {
    kernel.End(operation, state, preempted);
    static_cast<void>(PumpUntilEnded());
  }
  void CompleteStop() {
    kernel.CompleteStop();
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
  /// One ends pass (the Kernel's change signal after a Stop's hold).
  void Pump() { static_cast<void>(elements_.Pump()); }

  core::ExecutionEventChangeSignal signal_;
  FakeKernel kernel;
  Link link;
  EngineElements elements_;
  er::EngineRequestRouter router;
};

/// One cell: a contract row (state, request), its expected outcome and the
/// steps that reach it from a fresh, opened run.
struct Cell {
  const char *state;
  const char *request;
  /// Contract §5 (or the model) line the expectation comes from.
  const char *cite;
  std::string expected;
  std::function<std::string(Bench &)> drive;
};

void RunTable(const char *element, const std::vector<Cell> &cells) {
  for (const auto &cell : cells) {
    SCOPED_TRACE(std::string(element) + " | " + cell.state + " | " + cell.request + " (" + cell.cite + ")");
    Bench bench;
    ASSERT_TRUE(bench.Open());
    EXPECT_EQ(cell.drive(bench), cell.expected);
  }
}

using State = core::OperationStateKind;

// ---------------------------------------------------------------------------
// §5.1 Robot

TEST(ElementTable, Robot) {
  const std::vector<Cell> cells{
      {"Free", "Start", "§5.1 row 1: admitted at once; Preparing, then Moving",
       "accepted | result:succeeded",
       [](Bench &b) {
         b.router.Route(Req(10U, Robot(), "submit"));
         const auto accepted = b.Seen(10U);
         b.End(100U, State::kCompleted);
         return accepted + " | " + b.Seen(10U);
       }},
      {"Free, the node's hold active", "Start",
       "§5.1 row 2: `held_before_admission` (not started); today program_node_stop_fence_active",
       "refused:program_node_stop_fence_active",
       [](Bench &b) {
         b.kernel.Script("submit", Refusal(codes::kProgramNodeStopFenceActive));
         b.router.Route(Req(10U, Robot(), "submit"));
         return b.Seen(10U);
       }},
      {"Moving A", "Start from node B", "§5.1 row 3: refused `participant_engine_busy`",
       "accepted | refused:participant_engine_busy",
       [](Bench &b) {
         b.router.Route(Req(10U, Robot(), "submit"));
         const auto a = b.Seen(10U);
         b.kernel.Script("submit", Refusal(codes::kParticipantEngineBusy));
         b.router.Route(Req(11U, Robot(), "submit", {}, "n2"));
         return a + " | " + b.Seen(11U);
       }},
      {"Moving A", "Start from node B (priority takeover)", "§5.1 row 3: a priority takeover with A `preempted`",
       "accepted | result:preempted",
       [](Bench &b) {
         b.router.Route(Req(10U, Robot(), "submit"));
         const auto a = b.Seen(10U);
         b.router.Route(Req(11U, Robot(), "submit", {}, "n2"));
         static_cast<void>(b.Seen(11U));
         b.End(100U, State::kStopped, true);
         return a + " | " + b.Seen(10U);
       }},
      {"Free, or Moving A", "Prepare B",
       "§5.1 row 4 (new, phase 4 S4.1): not built yet, typed refusal naming the slice",
       "refused:engine_request_not_available",
       [](Bench &b) {
         b.router.Route(Req(10U, Robot(), "prepare"));
         return b.Seen(10U);
       }},
      {"Any", "Discard", "§5.1 row 5 (completed, phase 4 S4.1): typed refusal until built",
       "refused:engine_request_not_available",
       [](Bench &b) {
         b.router.Route(Req(10U, Robot(), "discard_preparation"));
         return b.Seen(10U);
       }},
      {"Stopping or Held", "Prepare", "§5.1 row 6 (phase 4 S4.1): typed refusal until built",
       "accepted | refused:engine_request_not_available",
       [](Bench &b) {
         b.router.Route(Req(10U, Robot(), "stop"));
         const auto stop = b.Seen(10U);
         b.router.Route(Req(11U, Robot(), "prepare"));
         return stop + " | " + b.Seen(11U);
       }},
      {"Moving A with a zone, B prepared", "Arm B", "§5.1 row 7 (new, phase 4 S4.3): typed refusal until built",
       "refused:engine_request_not_available",
       [](Bench &b) {
         b.router.Route(Req(10U, Robot(), "arm"));
         return b.Seen(10U);
       }},
      {"Moving A, B armed", "Disarm", "§5.1 row 8 (phase 4 S4.3): typed refusal until built",
       "refused:engine_request_not_available",
       [](Bench &b) {
         b.router.Route(Req(10U, Robot(), "disarm"));
         return b.Seen(10U);
       }},
      {"Preparing or Moving A", "Cancel A",
       "§5.1 row 14: Stopping, then stopped; A `interrupted` (cancel = Stop of the operation)",
       "cancelling | result:interrupted | 1",
       [](Bench &b) {
         b.router.Route(Req(10U, Robot(), "submit"));
         static_cast<void>(b.Seen(10U));
         b.router.Route(Req(11U, Robot(), "cancel", Cancel(10U)));
         const auto cancel = b.Seen(11U);
         b.End(100U, State::kStopped);
         return cancel.substr(cancel.find(':') + 1) + " | " + b.Seen(10U) + " | " +
                std::to_string(b.kernel.Cancelled().size());
       }},
      {"Stopping after a Cancel", "Start B (other branch)",
       "§5.1 row 15: from another branch refused `participant_engine_busy`",
       "refused:participant_engine_busy",
       [](Bench &b) {
         b.router.Route(Req(10U, Robot(), "submit"));
         static_cast<void>(b.Seen(10U));
         b.router.Route(Req(11U, Robot(), "cancel", Cancel(10U)));
         static_cast<void>(b.Seen(11U));
         b.kernel.Script("submit", Refusal(codes::kParticipantEngineBusy));
         b.router.Route(Req(12U, Robot(), "submit", {}, "n2"));
         return b.Seen(12U);
       }},
      {"Free", "Stop covering the robot", "§5.1 row 16: applied on arrival (Free -> Held); E5 Stop on arrival",
       "accepted | result:ok",
       [](Bench &b) {
         b.router.Route(Req(10U, Robot(), "stop"));
         const auto accepted = b.Seen(10U);
         b.CompleteStop();
         return accepted + " | " + b.Seen(10U);
       }},
      {"Moving A", "Stop covering the robot", "§5.1 row 16: Moving -> Stopping -> Held; A `interrupted`",
       "accepted | result:ok | result:interrupted",
       [](Bench &b) {
         b.router.Route(Req(10U, Robot(), "submit"));
         static_cast<void>(b.Seen(10U));
         b.router.Route(Req(11U, Robot(), "stop"));
         const auto accepted = b.Seen(11U);
         b.CompleteStop();
         const auto stop = b.Seen(11U);
         b.End(100U, State::kStopped);
         return accepted + " | " + stop + " | " + b.Seen(10U);
       }},
      {"Preparing (admission in flight)", "Stop covering the robot",
       "§5.1 row 16 + E5: a Stop is applied on arrival, never behind the robot's Start",
       "accepted | silent",
       [](Bench &b) {
         Gate admission;
         b.kernel.on_run = [&](std::string_view command, const Object &) {
           if (command == "submit") admission.Wait();
         };
         b.router.Route(Req(10U, Robot(), "submit"));
         static_cast<void>(admission.Entered());
         b.router.Route(Req(11U, Robot(), "stop"));
         const auto stop = b.Seen(11U);
         const auto start = b.Seen(10U, 0ms);
         admission.Open();
         static_cast<void>(b.Seen(10U));
         return stop + " | " + start;
       }},
      {"Preparing", "Stop sent after the Start",
       "§5.1 row 17: `operation_cancelled_pre_dispatch`; contract §3.1 outcome `interrupted`",
       "result:interrupted",
       [](Bench &b) {
         b.router.Route(Req(10U, Robot(), "submit"));
         static_cast<void>(b.Seen(10U));
         b.router.Route(Req(11U, Robot(), "stop"));
         static_cast<void>(b.Seen(11U));
         b.End(100U, State::kCancelledPreDispatch);
         return b.Seen(10U);
       }},
      {"Held", "Start (the Stop does not cover the node)", "§5.1 row 18: `resource_scope_busy`",
       "refused:resource_scope_busy",
       [](Bench &b) {
         b.router.Route(Req(10U, Robot(), "stop"));
         static_cast<void>(b.Seen(10U));
         b.kernel.Script("submit", Refusal(codes::kResourceScopeBusy));
         b.router.Route(Req(11U, Robot(), "submit"));
         return b.Seen(11U);
       }},
      {"Moving A", "The executing motion fails", "§5.1 row 26 / contract §3.1: A `failed`",
       "result:failed",
       [](Bench &b) {
         b.router.Route(Req(10U, Robot(), "submit"));
         static_cast<void>(b.Seen(10U));
         b.End(100U, State::kFailed);
         return b.Seen(10U);
       }},
      {"Start A queued behind Start A0", "Cancel A", "model E4 row 1: not yet sent -> `not_started`",
       "result:not_started | result:cancelling",
       [](Bench &b) {
         Gate admission;
         b.kernel.on_run = [&](std::string_view command, const Object &) {
           if (command == "submit") admission.Wait();
         };
         b.router.Route(Req(10U, Robot(), "submit"));
         static_cast<void>(admission.Entered());
         b.router.Route(Req(11U, Robot(), "submit", {}, "n2"));
         b.router.Route(Req(12U, Robot(), "cancel", Cancel(11U)));
         const auto seen = b.Seen(11U) + " | " + b.Seen(12U);
         admission.Open();
         static_cast<void>(b.Seen(10U));
         return seen;
       }},
      // TODO(E5 table, phase 4/5): §5.1 rows "A's commit point" (2),
      // "Scene revision changes", "Speed scale changes" (armed),
      // "The run enters a failure pause", "Moving B on the joined path |
      // Stop", "Moving | Speed scale" (the runtime scale is no L1 robot
      // request in the host catalog yet: which request carries it?), the
      // trigger rows and "L1 closes" are events, not L1 requests; their host
      // side is built with the blending slices (S4.x) or the link (S1.4).
  };
  RunTable("robot", cells);
}

TEST(ElementTable, RobotRapidSuccessions) {
  const std::vector<Cell> cells{
      {"Free", "Start A, Stop, Cancel A",
       "§5.1 successions row 1: A cancelled before dispatch; the cancel closes it `interrupted`",
       "result:cancelling | result:interrupted",
       [](Bench &b) {
         b.router.Route(Req(10U, Robot(), "submit"));
         static_cast<void>(b.Seen(10U));
         b.router.Route(Req(11U, Robot(), "stop"));
         static_cast<void>(b.Seen(11U));
         b.router.Route(Req(12U, Robot(), "cancel", Cancel(10U)));
         const auto cancel = b.Seen(12U);
         b.End(100U, State::kCancelledPreDispatch);
         return cancel + " | " + b.Seen(10U);
       }},
      {"Free", "Stop, Start A", "§5.1 successions row 2: held before admission; A not started",
       "accepted | refused:program_node_stop_fence_active",
       [](Bench &b) {
         b.router.Route(Req(10U, Robot(), "stop"));
         const auto stop = b.Seen(10U);
         b.kernel.Script("submit", Refusal(codes::kProgramNodeStopFenceActive));
         b.router.Route(Req(11U, Robot(), "submit"));
         return stop + " | " + b.Seen(11U);
       }},
      {"Free", "Stop, Start A, Cancel A",
       "§5.1 successions row 3: Start held; cancel -> A not started, as if it never ran",
       "refused:program_node_stop_fence_active | result:already_ended",
       [](Bench &b) {
         b.router.Route(Req(10U, Robot(), "stop"));
         static_cast<void>(b.Seen(10U));
         b.kernel.Script("submit", Refusal(codes::kProgramNodeStopFenceActive));
         b.router.Route(Req(11U, Robot(), "submit"));
         const auto start = b.Seen(11U);
         if (!b.PoolSettled(11U)) return start + " | still in flight";
         b.router.Route(Req(12U, Robot(), "cancel", Cancel(11U)));
         return start + " | " + b.Seen(12U);
       }},
      {"Moving A", "Cancel A, Start B (other branch), Stop",
       "§5.1 successions row 4: A Stopping; B refused busy; Stop joins; A `interrupted`",
       "result:cancelling | refused:participant_engine_busy | accepted | result:interrupted",
       [](Bench &b) {
         b.router.Route(Req(10U, Robot(), "submit"));
         static_cast<void>(b.Seen(10U));
         b.router.Route(Req(11U, Robot(), "cancel", Cancel(10U)));
         const auto cancel = b.Seen(11U);
         b.kernel.Script("submit", Refusal(codes::kParticipantEngineBusy));
         b.router.Route(Req(12U, Robot(), "submit", {}, "n2"));
         const auto busy = b.Seen(12U);
         b.router.Route(Req(13U, Robot(), "stop"));
         const auto stop = b.Seen(13U);
         b.End(100U, State::kStopped);
         return cancel + " | " + busy + " | " + stop + " | " + b.Seen(10U);
       }},
      {"Moving A", "Start A, Cancel A, Start A' (same node, next attempt)",
       "§5.1 successions row 5: A' is sent only after A's result (D4 b); the host answers in that order",
       "result:interrupted | accepted | before",
       [](Bench &b) {
         b.router.Route(Req(10U, Robot(), "submit"));
         static_cast<void>(b.Seen(10U));
         b.router.Route(Req(11U, Robot(), "cancel", Cancel(10U)));
         static_cast<void>(b.Seen(11U));
         b.End(100U, State::kStopped);
         const auto a = b.Seen(10U);
         b.router.Route(Req(12U, Robot(), "submit", {}, "n1", 2U));
         const auto again = b.Seen(12U);
         const auto order = b.link.Order();
         const auto at = [&](std::uint64_t id) { return std::find(order.begin(), order.end(), id) - order.begin(); };
         return a + " | " + again + " | " + (at(10U) < at(12U) ? "before" : "after");
       }},
      {"Preparing (admission in flight)", "Start A, Cancel A",
       "§5.1 row 14 + E4 (an opened request is cancelled): Stopping, then stopped; A `interrupted`",
       "result:cancelling | accepted | cancel sent",
       [](Bench &b) {
         // The cancel arrives while A's admission runs on the robot's pool
         // worker (the Kernel's submit does not watch the pool's stop): the
         // host answers `cancelling`, so the admitted operation must be
         // stopped once it is known.
         Gate admission;
         b.kernel.on_run = [&](std::string_view command, const Object &) {
           if (command == "submit") admission.Wait();
         };
         b.router.Route(Req(10U, Robot(), "submit"));
         static_cast<void>(admission.Entered());
         b.router.Route(Req(11U, Robot(), "cancel", Cancel(10U)));
         const auto cancel = b.Seen(11U);
         admission.Open();
         const auto accepted = b.Seen(10U);
         // The Stop follows the acceptance on the admitting worker.
         const auto until = std::chrono::steady_clock::now() + kBound;
         while (b.kernel.Cancelled().empty() && std::chrono::steady_clock::now() < until)
           std::this_thread::sleep_for(1ms);
         const bool stopped = !b.kernel.Cancelled().empty();
         return cancel + " | " + accepted + " | " + (stopped ? "cancel sent" : "no cancel sent");
       }},
      // TODO(E5 table, phase 4 S4.3): successions rows 6 to 10 (Arm B, Stop
      // before/after the commit point, Arm B then Cancel A, Arm B then a speed
      // scale change, Prepare B then a scene commit) need prepare/arm.
  };
  RunTable("robot", cells);
}

// ---------------------------------------------------------------------------
// §5.2 Gripper, servo ("as the robot, without Prepare, Arm and zones")

TEST(ElementTable, ServoGripper) {
  const std::vector<Cell> cells{
      {"Free", "Start", "§5.2 row 1: as the robot", "accepted | result:succeeded",
       [](Bench &b) {
         b.router.Route(Req(10U, Gripper(), "submit"));
         const auto accepted = b.Seen(10U);
         b.End(100U, State::kCompleted);
         return accepted + " | " + b.Seen(10U);
       }},
      {"Moving", "Start", "§5.2 row 1: a Start while it moves `participant_engine_busy`",
       "refused:participant_engine_busy",
       [](Bench &b) {
         b.router.Route(Req(10U, Gripper(), "submit"));
         static_cast<void>(b.Seen(10U));
         b.kernel.Script("submit", Refusal(codes::kParticipantEngineBusy));
         b.router.Route(Req(11U, Gripper(), "submit", {}, "n2"));
         return b.Seen(11U);
       }},
      {"Moving", "Cancel", "§5.2 row 1 (as §5.1 row 14): `interrupted`", "result:cancelling | result:interrupted",
       [](Bench &b) {
         b.router.Route(Req(10U, Gripper(), "submit"));
         static_cast<void>(b.Seen(10U));
         b.router.Route(Req(11U, Gripper(), "cancel", Cancel(10U)));
         const auto cancel = b.Seen(11U);
         b.End(100U, State::kStopped);
         return cancel + " | " + b.Seen(10U);
       }},
      {"Moving", "Stop", "§5.2 row 1 (as §5.1 row 16): applied on arrival",
       "accepted | result:ok | result:interrupted",
       [](Bench &b) {
         b.router.Route(Req(10U, Gripper(), "submit"));
         static_cast<void>(b.Seen(10U));
         b.router.Route(Req(11U, Gripper(), "stop"));
         const auto accepted = b.Seen(11U);
         b.CompleteStop();
         const auto stop = b.Seen(11U);
         b.End(100U, State::kStopped);
         return accepted + " | " + stop + " | " + b.Seen(10U);
       }},
      {"Any", "Prepare", "§5.2 row 1: without Prepare (the element serves no such command)",
       "refused:execution_command_invalid",
       [](Bench &b) {
         b.router.Route(Req(10U, Gripper(), "prepare"));
         return b.Seen(10U);
       }},
      {"Any", "Arm", "§5.2 row 1: without Arm (the element serves no such command)",
       "refused:execution_command_invalid",
       [](Bench &b) {
         b.router.Route(Req(10U, Gripper(), "arm"));
         return b.Seen(10U);
       }},
      {"Any", "Status read", "§5.2 row 5: answered from the latest state", "result:ok",
       [](Bench &b) {
         b.router.Route(Req(10U, Gripper(), "query_target", {{"query", CanonicalValue(Object{})}}));
         return b.Seen(10U);
       }},
      {"Any", "watch_gripper_status",
       "§5.2 row 5 (watch new, D8) as decided by OD-422 (1): the engine evaluates it on the status fact",
       "refused:engine_request_not_available",
       [](Bench &b) {
         b.router.Route(Req(10U, Gripper(), "watch_gripper_status"));
         return b.Seen(10U);
       }},
      {"Cell latched", "Command", "§5.2 row 6: typed refusal", "refused:cell_latched",
       [](Bench &b) {
         b.kernel.Script("submit", Refusal(codes::kCellLatched));
         b.router.Route(Req(10U, Gripper(), "submit"));
         return b.Seen(10U);
       }},
      {"Free", "Start, Stop, Cancel", "§5.2 row 1 (as §5.1 successions row 1): `interrupted`",
       "result:cancelling | result:interrupted",
       [](Bench &b) {
         b.router.Route(Req(10U, Gripper(), "submit"));
         static_cast<void>(b.Seen(10U));
         b.router.Route(Req(11U, Gripper(), "stop"));
         static_cast<void>(b.Seen(11U));
         b.router.Route(Req(12U, Gripper(), "cancel", Cancel(10U)));
         const auto cancel = b.Seen(12U);
         b.End(100U, State::kCancelledPreDispatch);
         return cancel + " | " + b.Seen(10U);
       }},
  };
  RunTable("servo gripper", cells);
}

// ---------------------------------------------------------------------------
// §5.2 Gripper, pneumatic

TEST(ElementTable, PneumaticGripper) {
  const std::vector<Cell> cells{
      {"Pneumatic, idle", "gripper_command",
       "§5.2 row 2: valves in order on their device lines, inputs waited for, logical position, one result",
       "accepted result:succeeded | close_valve,open_valve,logical",
       [](Bench &b) {
         b.kernel.plan = TwoValves(true);
         b.router.Route(Req(10U, Gripper("p1"), "gripper_command", GripperCommand("close")));
         const auto seen = b.Ends(10U);
         std::string valves;
         for (const auto &valve : b.kernel.Valves()) valves += (valves.empty() ? "" : ",") + valve;
         return seen + " | " + valves;
       }},
      {"Pneumatic, command in progress", "Stop covering the node (the engine's cancel)",
       "§5.2 row 3: valves being written complete (no Stop between two valves), the input wait ends",
       "result:cancelling | result:interrupted | close_valve,open_valve",
       [](Bench &b) {
         b.kernel.plan = TwoValves(true);
         b.kernel.inputs_wait_for_cancel = true;
         Gate valve;
         b.kernel.on_valve = [&](const PneumaticValve &) { valve.Wait(); };
         b.router.Route(Req(10U, Gripper("p1"), "gripper_command", GripperCommand("open")));
         static_cast<void>(b.Seen(10U));
         static_cast<void>(valve.Entered());
         b.router.Route(Req(11U, Gripper("p1"), "cancel", Cancel(10U)));
         const auto cancel = b.Seen(11U);
         valve.Open();
         const auto end = b.Seen(10U);
         std::string valves;
         for (const auto &written : b.kernel.Valves()) valves += (valves.empty() ? "" : ",") + written;
         return cancel + " | " + end + " | " + valves;
       }},
      {"Pneumatic, command in progress", "Stop covering the node (a group Stop the Kernel holds it by)",
       "§5.2 row 3: cancelled at the element: valves being written complete, the input wait ends",
       "accepted | result:interrupted | close_valve,open_valve | result:ok",
       [](Bench &b) {
         b.kernel.plan = TwoValves(true);
         b.kernel.inputs_wait_for_cancel = true;
         Gate valve;
         b.kernel.on_valve = [&](const PneumaticValve &) { valve.Wait(); };
         b.router.Route(Req(10U, Gripper("p1"), "gripper_command", GripperCommand("open")));
         static_cast<void>(b.Seen(10U));
         static_cast<void>(valve.Entered());
         b.router.Route(RunReq(11U, "stop_program_selection"));
         const auto accepted = b.Seen(11U);
         b.Pump();  // the hold's change signal
         valve.Open();
         const auto end = b.Seen(10U);
         std::string valves;
         for (const auto &written : b.kernel.Valves()) valves += (valves.empty() ? "" : ",") + written;
         b.CompleteStop();
         return accepted + " | " + end + " | " + valves + " | " + b.Seen(11U);
       }},
      {"Pneumatic, command in progress", "gripper_command from another node",
       "§5.2 row 4 (completed, E5): applied after it, in send order", "10 before 11",
       [](Bench &b) {
         b.kernel.plan = TwoValves(false);
         b.router.Route(Req(10U, Gripper("p1"), "gripper_command", GripperCommand("open")));
         b.router.Route(Req(11U, Gripper("p1"), "gripper_command", GripperCommand("close"), "n2"));
         static_cast<void>(b.Ends(10U));
         static_cast<void>(b.Ends(11U));
         const auto order = b.link.Order();
         const auto last10 = std::find(order.rbegin(), order.rend(), 10U);
         const auto first11 = std::find(order.begin(), order.end(), 11U);
         return std::string((order.rend() - last10) <= (first11 - order.begin()) ? "10 before 11" : "interleaved");
       }},
      {"Any", "Status read", "§5.2 row 5: answered from the latest state", "result:ok",
       [](Bench &b) {
         b.router.Route(Req(10U, Gripper("p1"), "query_target", {{"query", CanonicalValue(Object{})}}));
         return b.Seen(10U);
       }},
      {"Cell latched", "Command", "§5.2 row 6: typed refusal (admitted as io.set_output)",
       "refused:cell_latched | no valve",
       [](Bench &b) {
         b.kernel.plan = TwoValves(false);
         b.kernel.admission_refusal = std::get<LinkError>(Refusal(codes::kCellLatched));
         b.router.Route(Req(10U, Gripper("p1"), "gripper_command", GripperCommand("open")));
         return b.Seen(10U) + (b.kernel.Valves().empty() ? " | no valve" : " | a valve");
       }},
      {"Pneumatic, command in progress", "the cell latches (at its next valve write)",
       "§5.2 row 6 + §5.3 row 9: the write's typed refusal is the command's typed result",
       "accepted result:failed:cell_latched",
       [](Bench &b) {
         b.kernel.plan = TwoValves(false);
         b.kernel.valve_refusal = std::get<LinkError>(Refusal(codes::kCellLatched));
         b.router.Route(Req(10U, Gripper("p1"), "gripper_command", GripperCommand("open")));
         return b.Ends(10U);
       }},
      {"Pneumatic, idle", "Command, cancel, command (next attempt)",
       "§5.2 rows 3, 4 + D4 b: the first ends `interrupted`, the next attempt then runs",
       "result:interrupted | accepted result:succeeded",
       [](Bench &b) {
         b.kernel.plan = TwoValves(true);
         b.kernel.inputs_wait_for_cancel = true;
         b.router.Route(Req(10U, Gripper("p1"), "gripper_command", GripperCommand("open")));
         static_cast<void>(b.Seen(10U));
         b.router.Route(Req(11U, Gripper("p1"), "cancel", Cancel(10U)));
         static_cast<void>(b.Seen(11U));
         const auto first = b.Seen(10U);
         b.kernel.inputs_wait_for_cancel = false;
         b.router.Route(Req(12U, Gripper("p1"), "gripper_command", GripperCommand("open"), "n1", 2U));
         return first + " | " + b.Ends(12U);
       }},
  };
  RunTable("pneumatic gripper", cells);
}

// ---------------------------------------------------------------------------
// §5.3 I/O device

TEST(ElementTable, IoDevice) {
  const std::vector<Cell> cells{
      {"Idle", "Write", "§5.3 row 1: completes with the device's real result", "result:succeeded",
       [](Bench &b) {
         b.router.Route(Req(10U, Io(), "set_io_output", Write("io1/out0")));
         return b.Seen(10U);
       }},
      {"Write in flight", "Write", "§5.3 row 2: in this device's line, send order",
       "silent | result:succeeded | result:succeeded | 10 before 11",
       [](Bench &b) {
         Gate device;
         b.kernel.on_run = [&](std::string_view command, const Object &members) {
           if (command == "set_io_output" && Names(members, "io1/out0")) device.Wait();
         };
         b.router.Route(Req(10U, Io(), "set_io_output", Write("io1/out0")));
         static_cast<void>(device.Entered());
         b.router.Route(Req(11U, Io(), "set_io_output", Write("io1/out1"), "n2"));
         const auto behind = b.Seen(11U, 0ms);
         device.Open();
         const auto first = b.Seen(10U);
         const auto second = b.Seen(11U);
         const auto order = b.link.Order();
         return behind + " | " + first + " | " + second + " | " +
                (std::find(order.begin(), order.end(), 10U) < std::find(order.begin(), order.end(), 11U)
                     ? "10 before 11"
                     : "11 first");
       }},
      {"Write in flight", "Read", "§5.3 row 3: from the latest sample; never behind a write", "result:ok | silent",
       [](Bench &b) {
         Gate device;
         b.kernel.on_run = [&](std::string_view command, const Object &) {
           if (command == "set_io_output") device.Wait();
         };
         b.router.Route(Req(10U, Io(), "set_io_output", Write("io1/out0")));
         static_cast<void>(device.Entered());
         b.router.Route(Req(11U, Io(), "query_target", {{"query", CanonicalValue(Object{})}}, "n2"));
         const auto read = b.Seen(11U);
         const auto write = b.Seen(10U, 0ms);
         device.Open();
         static_cast<void>(b.Seen(10U));
         return read + " | " + write;
       }},
      {"Write in flight", "Watch level", "§5.3 rows 4, 3: registered, never behind a write", "accepted",
       [](Bench &b) {
         Gate device;
         b.kernel.on_run = [&](std::string_view command, const Object &) {
           if (command == "set_io_output") device.Wait();
         };
         b.router.Route(Req(10U, Io(), "set_io_output", Write("io1/out0")));
         static_cast<void>(device.Entered());
         b.router.Route(Req(11U, Io(), "register_io_watch",
                            {{"request", CanonicalValue(Object{{"trigger", CanonicalValue("level")}})}}, "n2"));
         const auto watch = b.Seen(11U);
         device.Open();
         static_cast<void>(b.Seen(10U));
         return watch;
       }},
      {"Any", "Watch edge", "§5.3 row 5: registered; F1 at the first matching transition", "accepted",
       [](Bench &b) {
         b.router.Route(Req(10U, Io(), "register_io_watch",
                            {{"request", CanonicalValue(Object{{"trigger", CanonicalValue("edge")}})}}));
         return b.Seen(10U);
       }},
      {"Watch registered", "Release", "§5.3 row 6: released; the watch's result, then the release's",
       "result:interrupted | result:ok",
       [](Bench &b) {
         b.router.Route(Req(10U, Io(), "register_io_watch"));
         static_cast<void>(b.Seen(10U));
         b.router.Route(Req(11U, Io(), "release_io_watch",
                            {{"registration", CanonicalValue(Object{{"registration_id", CanonicalValue("1")}})}}));
         return b.Seen(10U) + " | " + b.Seen(11U);
       }},
      {"Watch matched", "Release", "§5.3 row 6: a match already pushed is the result (ordering R7)",
       "result:matched | result:ok",
       [](Bench &b) {
         b.router.Route(Req(10U, Io(), "register_io_watch"));
         static_cast<void>(b.Seen(10U));
         b.kernel.MeetIoWatch();
         b.router.Route(Req(11U, Io(), "release_io_watch",
                            {{"registration", CanonicalValue(Object{{"registration_id", CanonicalValue("1")}})}}));
         return b.Seen(10U) + " | " + b.Seen(11U);
       }},
      {"Any", "Follow", "§5.3 row 7 (new, phase 5 S5.2): typed refusal until built",
       "refused:engine_request_not_available",
       [](Bench &b) {
         b.router.Route(Req(10U, Io(), "follow"));
         return b.Seen(10U);
       }},
      {"Any", "Unfollow", "§5.3 row 7 (new, phase 5 S5.2): typed refusal until built",
       "refused:engine_request_not_available",
       [](Bench &b) {
         b.router.Route(Req(10U, Io(), "unfollow"));
         return b.Seen(10U);
       }},
      {"Write in flight", "Program Stop", "§5.3 row 8: a write already sent completes",
       "accepted | result:succeeded",
       [](Bench &b) {
         Gate device;
         b.kernel.on_run = [&](std::string_view command, const Object &) {
           if (command == "set_io_output") device.Wait();
         };
         b.router.Route(Req(10U, Io(), "set_io_output", Write("io1/out0")));
         static_cast<void>(device.Entered());
         b.router.Route(RunReq(11U, "stop_program_run"));
         const auto stop = b.Seen(11U);
         device.Open();
         return stop + " | " + b.Seen(10U);
       }},
      {"Cell latched", "Write", "§5.3 row 9: typed refusal `cell_latched`", "refused:cell_latched",
       [](Bench &b) {
         b.kernel.Script("set_io_output", Refusal(codes::kCellLatched));
         b.router.Route(Req(10U, Io(), "set_io_output", Write("io1/out0")));
         return b.Seen(10U);
       }},
      {"A rule's hold", "Write", "§5.3 row 9: a rule's hold `rule_holds`", "refused:rule_holds",
       [](Bench &b) {
         b.kernel.Script("set_io_output", Refusal(codes::kRuleHolds));
         b.router.Route(Req(10U, Io(), "set_io_output", Write("io1/out0")));
         return b.Seen(10U);
       }},
      {"Two writes in flight", "A third write of the same writing node",
       "§5.3 row 11 (O10): the line is full, the device stalls; the write gets a typed refusal",
       "refused:io_device_stalled",
       [](Bench &b) {
         Gate device;
         b.kernel.on_run = [&](std::string_view command, const Object &) {
           if (command == "set_io_output") device.Wait();
         };
         b.router.Route(Req(10U, Io(), "set_io_output", Write("io1/out0")));
         static_cast<void>(device.Entered());
         b.router.Route(Req(11U, Io(), "set_io_output", Write("io1/out0")));
         b.router.Route(Req(12U, Io(), "set_io_output", Write("io1/out0")));
         const auto third = b.Seen(12U);
         device.Open();
         static_cast<void>(b.Seen(10U));
         static_cast<void>(b.Seen(11U));
         return third;
       }},
      {"Watch registered", "Cancel, Watch (next attempt)",
       "§5.3 rows 4, 6 + E4: the cancelled watch ends `interrupted`; the next one registers",
       "result:interrupted | result:cancelling | accepted",
       [](Bench &b) {
         b.router.Route(Req(10U, Io(), "register_io_watch"));
         static_cast<void>(b.Seen(10U));
         b.router.Route(Req(11U, Io(), "cancel", Cancel(10U)));
         const auto watch = b.Seen(10U);
         const auto cancel = b.Seen(11U);
         b.router.Route(Req(12U, Io(), "register_io_watch", {}, "n1", 2U));
         return watch + " | " + cancel + " | " + b.Seen(12U);
       }},
      {"Idle", "Write, Program Stop, Write", "§5.3 rows 1, 8: a sent write completes; a later one is today's",
       "result:succeeded | accepted | result:succeeded",
       [](Bench &b) {
         b.router.Route(Req(10U, Io(), "set_io_output", Write("io1/out0")));
         b.router.Route(RunReq(11U, "stop_program_run"));
         b.router.Route(Req(12U, Io(), "set_io_output", Write("io1/out0"), "n2"));
         return b.Seen(10U) + " | " + b.Seen(11U) + " | " + b.Seen(12U);
       }},
      // TODO(E5 table, phase 4 S4.3): §5.3 row 10 (an armed output or a
      // trigger entering the line at its instant) needs arm and triggers.
      // §5.3 row 12 (the Mock lane's input script with its request) is
      // covered by test_execution_host_engine_elements.cpp.
  };
  RunTable("I/O device", cells);
}

// ---------------------------------------------------------------------------
// §5.5 Program values (published keys) and §5.6 the logical scene

TEST(ElementTable, ValuesAndScene) {
  const std::vector<Cell> cells{
      {"Any", "publish_program_bbkeys update, sequence n", "§5.5 row 1: applied in sequence order",
       "result:accepted",
       [](Bench &b) {
         b.router.Route(Req(10U, Kind("values"), "publish_program_bbkeys", {{"publication", CanonicalValue(1.0)}}));
         return b.Seen(10U);
       }},
      {"Frame n unanswered", "Frame n+1", "§5.5 row 2: applied after n", "silent | result:accepted | result:accepted",
       [](Bench &b) {
         Gate frame;
         b.kernel.on_run = [&](std::string_view command, const Object &members) {
           const auto *publication = Find(members, "publication");
           if (command == "publish_program_bbkeys" && publication && publication->as_number() == 1.0)
             frame.Wait();
         };
         b.router.Route(Req(10U, Kind("values"), "publish_program_bbkeys", {{"publication", CanonicalValue(1.0)}}));
         static_cast<void>(frame.Entered());
         b.router.Route(Req(11U, Kind("values"), "publish_program_bbkeys", {{"publication", CanonicalValue(2.0)}}));
         const auto behind = b.Seen(11U, 0ms);
         frame.Open();
         return behind + " | " + b.Seen(10U) + " | " + b.Seen(11U);
       }},
      {"Run retired (Reset, new run, Apply)", "Frame", "§5.5 row 3: `superseded`", "result:superseded",
       [](Bench &b) {
         b.kernel.Script("publish_program_bbkeys", ValuesAcknowledged(false));
         b.router.Route(Req(10U, Kind("values"), "publish_program_bbkeys"));
         return b.Seen(10U);
       }},
      {"Source not ready", "Baseline frame", "§5.5 row 4: refused `bb_source_not_ready`",
       "refused:bb_source_not_ready",
       [](Bench &b) {
         b.kernel.Script("publish_program_bbkeys", Refusal(codes::kBbSourceNotReady));
         b.router.Route(Req(10U, Kind("values"), "publish_program_bbkeys"));
         return b.Seen(10U);
       }},
      {"Any", "Any other refusal", "§5.5 row 5: passed on typed (the engine's source loss)",
       "refused:invalid_state_transition",
       [](Bench &b) {
         b.kernel.Script("publish_program_bbkeys", Refusal(codes::kInvalidStateTransition));
         b.router.Route(Req(10U, Kind("values"), "publish_program_bbkeys"));
         return b.Seen(10U);
       }},
      {"Frame n in flight", "Stop", "§5.5 row 6: no effect on a sent frame", "accepted | result:accepted",
       [](Bench &b) {
         Gate frame;
         b.kernel.on_run = [&](std::string_view command, const Object &) {
           if (command == "publish_program_bbkeys") frame.Wait();
         };
         b.router.Route(Req(10U, Kind("values"), "publish_program_bbkeys"));
         static_cast<void>(frame.Entered());
         b.router.Route(RunReq(11U, "stop_program_run"));
         const auto stop = b.Seen(11U);
         frame.Open();
         return stop + " | " + b.Seen(10U);
       }},
      {"Between runs", "Frames of the global rules' keys", "§5.5 row 7: the between-runs source is served",
       "result:accepted",
       [](Bench &b) {
         auto request = Req(10U, Kind("values"), "publish_program_bbkeys", {}, std::nullopt);
         request.program_run_id.reset();
         b.router.Route(std::move(request));
         return b.Seen(10U);
       }},
      {"Any", "watch_value on a Program key", "contract §2: Program keys are engine-local (no host request)",
       "refused:engine_request_not_available",
       [](Bench &b) {
         b.router.Route(Req(10U, Kind("values"), "watch_value", {{"key", CanonicalValue("count")}}));
         return b.Seen(10U);
       }},
      // The logical scene is the Manager's element (contract §2, L2): the
      // host refuses a request naming it as a command it does not serve.
      // TODO(E5 table, §5.6): the scene's own table (commit order,
      // compare-and-commit, projection gate, Stop never cancels a sent commit)
      // is the Manager's (manyforge_headless gateway_core / manager_daemon);
      // no table-driven test of it is written here. Where should it live?
      {"Any", "scene_commit sent to the host", "contract §2: the scene is the Manager's (L2)",
       "refused:execution_command_invalid",
       [](Bench &b) {
         b.router.Route(Req(10U, Kind("scene"), "scene_commit"));
         return b.Seen(10U);
       }},
  };
  RunTable("values and scene", cells);
}

// ---------------------------------------------------------------------------
// §5.8 Run scope

TEST(ElementTable, RunScope) {
  const std::vector<Cell> cells{
      {"No run", "open_run", "§5.8 row 1: capture registered, lines sized (a node's request is admitted)",
       "accepted",
       [](Bench &b) {
         b.router.Route(Req(10U, Robot(), "submit"));
         return b.Seen(10U);
       }},
      {"No run, an Apply in progress", "open_run", "§5.8 row 1 + contract §1: typed refusal, no capacities",
       "refused:apply_in_progress | refused:engine_link_capacity_exceeded",
       [](Bench &b) {
         b.router.Route(RunReq(10U, "close_run"));
         static_cast<void>(b.Ends(10U));
         b.kernel.open_run_busy = true;
         b.router.Route(RunReq(11U, "open_run"));
         const auto open = b.Seen(11U);
         b.router.Route(Req(12U, Robot(), "submit"));
         return open + " | " + b.Seen(12U);
       }},
      {"Held", "Run / Resume with the expected hold revision", "§5.8 row 2: released", "result:ok",
       [](Bench &b) {
         b.router.Route(RunReq(10U, "release_program_selection"));
         return b.Seen(10U);
       }},
      // The Kernel refuses a moved hold revision with its typed code
      // (program_release_refusal_locked, C1 Revision); the host relays it.
      {"Hold revision moved", "Run / Resume",
       "§5.8 row 3: refused program_selection_revision_stale",
       "refused:program_selection_revision_stale",
       [](Bench &b) {
         b.kernel.Script("release_program_selection", Refusal(codes::kProgramSelectionRevisionStale));
         b.router.Route(RunReq(10U, "release_program_selection"));
         return b.Seen(10U);
       }},
      {"Any", "stop_program_run", "§5.8 row 4: applied on arrival", "accepted",
       [](Bench &b) {
         b.router.Route(RunReq(10U, "stop_program_run"));
         return b.Seen(10U);
       }},
      {"Any", "stop_program_selection", "§5.8 row 4: applied on arrival", "accepted",
       [](Bench &b) {
         b.router.Route(RunReq(10U, "stop_program_selection"));
         return b.Seen(10U);
       }},
      {"Frozen (Halt)", "release_halt at the revision", "§5.8 row 5: released", "result:ok",
       [](Bench &b) {
         b.router.Route(RunReq(10U, "release_halt"));
         return b.Seen(10U);
       }},
      {"Any", "close_run", "§5.8 row 6: everything of the run released; `result`",
       "result:interrupted | accepted result:ok",
       [](Bench &b) {
         b.router.Route(Req(10U, Io(), "register_io_watch"));
         static_cast<void>(b.Seen(10U));
         b.router.Route(RunReq(11U, "close_run"));
         const auto close = b.Ends(11U);
         return b.Seen(10U) + " | " + close;
       }},
      {"Any", "stop_program_run, then a Start", "§5.8 row 4: later Starts held before admission",
       "accepted | refused:program_node_stop_fence_active",
       [](Bench &b) {
         b.router.Route(RunReq(10U, "stop_program_run"));
         const auto stop = b.Seen(10U);
         b.kernel.Script("submit", Refusal(codes::kProgramNodeStopFenceActive));
         b.router.Route(Req(11U, Robot(), "submit"));
         return stop + " | " + b.Seen(11U);
       }},
      {"Run open, a Start admission in flight", "stop_program_run",
       "§5.8 row 4 + E5: applied on arrival, never behind the run's other work", "accepted | silent",
       [](Bench &b) {
         Gate admission;
         b.kernel.on_run = [&](std::string_view command, const Object &) {
           if (command == "submit") admission.Wait();
         };
         b.router.Route(Req(10U, Robot(), "submit"));
         static_cast<void>(admission.Entered());
         b.router.Route(RunReq(11U, "stop_program_run"));
         const auto stop = b.Seen(11U);
         const auto start = b.Seen(10U, 0ms);
         admission.Open();
         static_cast<void>(b.Seen(10U));
         return stop + " | " + start;
       }},
      {"Closed run", "A Start of it", "§5.8 row 6 + contract §1 Capacities: the run's rows dropped",
       "refused:engine_link_capacity_exceeded",
       [](Bench &b) {
         b.router.Route(RunReq(10U, "close_run"));
         static_cast<void>(b.Ends(10U));
         b.router.Route(Req(11U, Robot(), "submit"));
         return b.Seen(11U);
       }},
      {"Closed run", "open_run again, then a Start", "§5.8 row 1: a new run's lines sized again",
       "result:ok | accepted",
       [](Bench &b) {
         b.router.Route(RunReq(10U, "close_run"));
         static_cast<void>(b.Ends(10U));
         b.router.Route(RunReq(11U, "open_run"));
         const auto open = b.Seen(11U);
         b.router.Route(Req(12U, Robot(), "submit"));
         return open + " | " + b.Seen(12U);
       }},
  };
  RunTable("run scope", cells);
}

// ---------------------------------------------------------------------------
// E5: "a slow request on one element adds no measurable delay to another"

TEST(ElementIndependence, ASlowRequestOnOneElementDelaysNoOther) {
  // One robot's Start held in its admission (the pool), one device's write
  // held on its line, one pneumatic gripper's valve held on its device: every
  // other element's request is answered while all three stay held.
  Bench bench(4U);
  ASSERT_TRUE(bench.Open());
  Gate robot;
  Gate device;
  Gate valve;
  bench.kernel.on_run = [&](std::string_view command, const Object &members) {
    if (command == "set_io_output" && Names(members, "slow/out0")) device.Wait();
    const auto *operation = Find(members, "operation");
    if (command == "submit" && operation && operation->is_object() &&
        operation->find_object_member("slow") != nullptr)
      robot.Wait();
  };
  bench.kernel.on_valve = [&](const PneumaticValve &) { valve.Wait(); };
  bench.kernel.plan = TwoValves(false);
  bench.kernel.plan.valves.resize(1U);
  bench.kernel.plan.valves.front().device = "io2";

  auto slow_submit = Req(10U, Robot("r1"), "submit");
  {
    Object operation = slow_submit.members.front().second.as_object();
    operation.emplace_back("slow", CanonicalValue(true));
    slow_submit.members.front().second = CanonicalValue(std::move(operation));
  }
  bench.router.Route(std::move(slow_submit));
  ASSERT_TRUE(robot.Entered());
  bench.router.Route(Req(11U, Io("slow"), "set_io_output", Write("slow/out0")));
  ASSERT_TRUE(device.Entered());
  bench.router.Route(Req(12U, Gripper("p1"), "gripper_command", GripperCommand("open")));
  ASSERT_EQ(bench.Seen(12U), "accepted");
  ASSERT_TRUE(valve.Entered());

  // The other elements, each of a kind: another robot, another device, a
  // read of the slow device, the values, the rules, the run, the cell, and
  // Stops of the held robot and the run.
  const auto sent = std::chrono::steady_clock::now();
  bench.router.Route(Req(20U, Robot("r2"), "submit"));
  bench.router.Route(Req(21U, Io("fast"), "set_io_output", Write("fast/out0")));
  bench.router.Route(Req(22U, Io("slow"), "query_target", {{"query", CanonicalValue(Object{})}}, "n2"));
  bench.router.Route(Req(23U, Kind("values"), "publish_program_bbkeys"));
  bench.router.Route(Req(24U, Kind("rules"), "set_rule_active", {{"rule_id", CanonicalValue("door")}}));
  bench.router.Route(RunReq(25U, "release_halt"));
  bench.router.Route(Req(26U, Robot("r1"), "stop"));
  bench.router.Route(RunReq(27U, "stop_program_run"));
  bench.router.Route(Req(28U, Kind("cell"), "cell_stop", {}, std::nullopt));
  for (const auto &[id, expected] : std::vector<std::pair<std::uint64_t, std::string>>{
           {20U, "accepted"}, {21U, "result:succeeded"}, {22U, "result:ok"}, {23U, "result:accepted"},
           {24U, "result:ok"}, {25U, "result:ok"}, {26U, "accepted"}, {27U, "accepted"}, {28U, "accepted"}})
    EXPECT_EQ(bench.Seen(id), expected) << "request " << id;
  const auto elapsed = std::chrono::steady_clock::now() - sent;
  // The held requests are still held: nothing above waited for them.
  EXPECT_TRUE(bench.link.Silent(10U));
  EXPECT_TRUE(bench.link.Silent(11U));
  EXPECT_TRUE(bench.link.Silent(12U));
  ::testing::Test::RecordProperty(
      "other_elements_while_three_held_us",
      std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()));

  robot.Open();
  device.Open();
  valve.Open();
  EXPECT_EQ(bench.Seen(10U), "accepted");
  EXPECT_EQ(bench.Seen(11U), "result:succeeded");
  EXPECT_EQ(bench.Ends(12U), "result:succeeded");
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
