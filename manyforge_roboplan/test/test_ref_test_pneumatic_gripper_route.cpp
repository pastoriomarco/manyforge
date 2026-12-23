// S2.8: reference tests of manyforge_behavior/tests/test_pneumatic_gripper_route.py
// ported to the execution host's gripper element (S1.7; D22, O3, O17): the
// pneumatic command is one `gripper_command` request; the element writes its
// valves in order, waits for the required inputs, records the logical
// position, runs the dwell still owed and reads a Close's grasp evidence,
// then answers once. The reference's per-step owner calls, watch tokens and
// the run's sender drop (D22); each test keeps its result.
//
// Typed L1 request frames in (l1.fbs), encoded L1 answer frames out, through
// the real router; the router, the fake host and the bench follow
// test_execution_host_engine_elements.cpp (anonymous there), with these
// additions: every step is recorded in its order (valve writes, input
// waits, reads, the logical position, the dwell), the required-input wait
// and each read are scriptable, the grasp read can be gated, and a servo
// grasp read can find no evidence.
#include "execution_host_engine_elements.hpp"

#include <flatbuffers/flatbuffers.h>
#include <gtest/gtest.h>
#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/types/request_key.hpp>
#include <manyforge_link_schema/execution_command_generated.h>
#include <manyforge_link_schema/execution_reply_generated.h>
#include <manyforge_link_schema/l1_generated.h>
#include <manyforge_link_schema/l1_values_generated.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend::host_detail::engine_elements {
namespace {

namespace el = manyforge::engine_link;
namespace er = engine_routing;
using Fbb = flatbuffers::FlatBufferBuilder;
using flatbuffers::Offset;
using Row = link::L1Request;
using namespace std::chrono_literals;

constexpr auto kBound = 5000ms;
constexpr std::uint64_t kRun = 7U;

[[nodiscard]] std::string Str(const flatbuffers::String *text) { return text != nullptr ? text->str() : std::string{}; }

// ---------------------------------------------------------------------------
// Request frames (the engine's side)

using Body = std::function<Offset<void>(Fbb &)>;

struct Target {
  std::optional<std::string> component;
  std::optional<std::string> target;
};
Target Gripper() { return {"g1", "arm"}; }
Target Kind() { return {}; }

[[nodiscard]] Offset<void> Empty(Fbb &b) { return Offset<void>(b.EndTable(b.StartTable())); }

el::ReceivedRequest Req(const std::uint64_t id, const Row row, const Target &element, const Body &body = {},
                        const std::optional<std::string> &node = std::string("n1")) {
  Fbb b;
  const auto members = body ? body(b) : Empty(b);
  const auto component = element.component ? b.CreateString(*element.component) : Offset<flatbuffers::String>();
  const auto target = element.target ? b.CreateString(*element.target) : Offset<flatbuffers::String>();
  const auto named = link::CreateElement(b, component, target);
  Offset<link::NodeAddress> address;
  if (node) address = link::CreateNodeAddress(b, 1U, b.CreateString(*node));
  const auto frame = link::CreateL1RequestFrame(b, id, flatbuffers::Optional<std::uint64_t>(kRun), address, named,
                                                row, members);
  b.Finish(link::CreateL1Frame(b, link::L1Message::request, frame.Union()), link::L1FrameIdentifier());
  return el::ReceivedRequest(el::Link::kL1,
                             std::string(reinterpret_cast<const char *>(b.GetBufferPointer()), b.GetSize()));
}

/// A servo gripper's position command: the one capability-command participant
/// the host's grasp gate asks about (OD-596: the gate follows the payload type).
[[nodiscard]] Offset<link::OperationIntentParticipant> GripperPositionParticipant(Fbb &b) {
  const auto target = link::CreateTargetReference(b, b.CreateString("g1"), b.CreateString("arm"));
  const auto capability_id = b.CreateString("gripper");
  const auto position = link::CreateLinearPosition(b, 0.01);
  const auto value = link::CreateGripperPositionCommandValue(b, link::CoordinatePosition::linear_m, position.Union());
  const auto payload = link::CreateCapabilityCommandPayload(
      b, b.CreateString("schema"), b.CreateString("1"), link::CapabilityCommandValue::gripper_position, value.Union(),
      1.0, b.CreateVector(std::vector<Offset<link::CommandOption>>{}));
  return link::CreateOperationIntentParticipant(b, target, capability_id, 0, link::OperationPayload::capability_command,
                                                payload.Union());
}

[[nodiscard]] Offset<link::SubmitCommand> SubmitCommand(Fbb &b, const std::string_view key,
                                                        const bool gripper_position = false) {
  std::vector<Offset<link::OperationIntentParticipant>> parts;
  if (gripper_position) parts.push_back(GripperPositionParticipant(b));
  const auto context = link::CreateRequestContext(b, b.CreateString(key), b.CreateString("manyforge_behavior"));
  const auto revision = b.CreateString("program-revision");
  const auto binding = b.CreateString("binding");
  const auto graph = b.CreateString("graph");
  const auto bundle = b.CreateString("bundle");
  const auto participants = b.CreateVector(parts);
  const auto operation = link::CreateOperationIntent(b, context, revision, binding, kRun, graph, bundle, 0, participants);
  const auto attribution =
      link::CreateRequestAttribution(b, link::AttributionAssurance::unverified, 0, link::AttributionTransport::internal);
  return link::CreateSubmitCommand(b, attribution, operation);
}
/// A servo gripper's `submit` (a Close) with its request's own key.
Body Submit(const std::uint64_t id) {
  return [id](Fbb &b) {
    const auto key = core::RequestKeyText(core::RequestKey::Make(core::RequestKeyClass::kProgramDerived, 0U, kRun, id));
    return link::CreateSubmitMembers(b, SubmitCommand(b, key, true)).Union();
  };
}
Body Cancel(const std::uint64_t target) {
  return [target](Fbb &b) { return link::CreateCancelMembers(b, target).Union(); };
}
Body OpenRun() {
  return [](Fbb &b) {
    const auto revision = b.CreateString("program-revision");
    const auto binding = b.CreateString("binding");
    const auto bundle = b.CreateString("bundle");
    const auto graph = b.CreateString("graph");
    return link::CreateOpenRunMembers(b, link::ProgramRunExecutionCaptureSchema::v2, 3U, kRun, revision, binding,
                                      bundle, graph, 5U)
        .Union();
  };
}
/// The pneumatic command as the engine builds it: its logical command's
/// request key (class 4, internal part 0).
Body GripperCommand(const link::PneumaticPosition position, const double dwell, const char *component = "g1") {
  return [position, dwell, component](Fbb &b) {
    const auto target = link::CreateTargetReference(b, b.CreateString(component), b.CreateString("arm"));
    const auto inputs = b.CreateVector(std::vector<Offset<link::PneumaticRequiredInput>>{});
    const auto logical = SubmitCommand(b, "4000000000000004000000000000000a");
    return link::CreateGripperCommandMembers(b, target, position, dwell, inputs, logical).Union();
  };
}

// ---------------------------------------------------------------------------
// Answer frames (the link's side)

struct Frame {
  enum Kind { kAccepted, kResult, kRefusal } kind{kResult};
  std::uint64_t request_id{};
  std::string bytes;
  std::string code;

  [[nodiscard]] const link::L1Frame *root() const { return flatbuffers::GetRoot<link::L1Frame>(bytes.data()); }
  template <class T>
  [[nodiscard]] const T *Result(const link::L1Result arm) const {
    const auto *result = bytes.empty() ? nullptr : root()->message_as_result();
    if (result == nullptr || result->value_type() != arm) {
      ADD_FAILURE() << "request " << request_id << ": no result arm " << link::EnumNameL1Result(arm) << " " << code;
      return nullptr;
    }
    return static_cast<const T *>(result->value());
  }
};

class Link {
 public:
  er::EngineRequestRouter::Sink Sink() {
    return er::EngineRequestRouter::Sink{
        [this](std::string bytes) {
          Frame frame;
          frame.bytes = std::move(bytes);
          if (const auto *accepted = frame.root()->message_as_accepted()) {
            frame.kind = Frame::kAccepted;
            frame.request_id = accepted->request_id();
          } else if (const auto *result = frame.root()->message_as_result()) {
            frame.request_id = result->request_id();
            if (result->error() != nullptr) {
              frame.kind = Frame::kRefusal;
              frame.code = Str(result->error()->code());
            }
          }
          Push(std::move(frame));
          return true;
        },
        [this](std::uint64_t id, const el::LinkErrorIn &error) {
          Push(Frame{Frame::kRefusal, id, {}, std::string(error.code)});
          return true;
        },
        [](const std::string &) {}, [](const std::string &) {}};
  }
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
  bool Silent(std::uint64_t request_id) {
    const std::lock_guard lock(mutex_);
    return std::none_of(frames_.begin(), frames_.end(),
                        [&](const Frame &frame) { return frame.request_id == request_id; });
  }

 private:
  void Push(Frame frame) {
    {
      const std::lock_guard lock(mutex_);
      frames_.push_back(std::move(frame));
    }
    ready_.notify_all();
  }
  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<Frame> frames_;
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
// Today's Kernel and surface, scripted

[[nodiscard]] core::OperationStateDTO Completed(const std::uint64_t operation) {
  const core::OperationNumber id(operation);
  return core::OperationStateDTO{.operation_id = id,
                                 .operation_revision = core::OperationRevision(2U),
                                 .program_binding_id = core::ProgramBindingId("binding"),
                                 .program_run_id = core::ProgramRunNumber(kRun),
                                 .state = core::OperationStateKind::kCompleted,
                                 .participants = {},
                                 .updated_at_ns = 0,
                                 .stop_event_id = std::nullopt,
                                 .runtime_scale_generation = std::nullopt,
                                 .journal_capture_order = 0U,
                                 .preemption = std::nullopt,
                                 .motion_takeover = std::nullopt};
}

class FakeHost final : public EngineHost {
 public:
  // Scripts.
  PneumaticPlan plan;
  std::optional<core::ErrorDTO> valve_refusal;
  bool inputs_wait_for_cancel{};
  bool grasp_evidence_value{true};
  /// The required-input wait, scripted per wait (index in wait order);
  /// unset: met at once (or at the cancel with `inputs_wait_for_cancel`).
  // An input wait: the awaited input's index, the command's deadline (none: no
  // time limit) and the cancel, as the host port's AwaitInput receives them.
  std::function<bool(std::size_t, std::optional<std::chrono::steady_clock::time_point>,
                     std::stop_token)>
      await_input;
  /// The level each read answers, scripted per read (index in read order);
  /// unset: `grasp_evidence_value`.
  std::function<bool(std::size_t)> read_input;
  Gate *read_gate{};
  /// Called when the logical position is recorded.
  std::function<void()> on_logical;
  std::optional<ServoGraspCheck> servo_grasp_check;
  /// The servo grasp read: confirmed, not confirmed, or no evidence (null;
  /// the port answers it as not confirmed: "a failed read is no evidence").
  std::optional<bool> servo_grasp_confirmed{true};
  std::uint64_t next_operation{100U};
  std::map<std::uint64_t, MotionEndRead> ended;

  /// Every step of a pneumatic command in its order: `<device>/<signal>=<0|1>`
  /// per valve, `input` per required-input wait, `read` per read,
  /// `logical`, `dwell`.
  std::vector<std::string> Steps() {
    const std::lock_guard lock(mutex_);
    return steps_;
  }

  ReplyOutcome Run(const link::Command type, const void *body, const Lane, Builder &b,
                   std::stop_token) noexcept override {
    if (type != link::Command::submit) return ReplyValue{link::Reply::NONE, Empty(b)};
    std::uint64_t operation{};
    {
      const std::lock_guard lock(mutex_);
      operation = next_operation++;
    }
    const auto *submit = static_cast<const link::SubmitCommand *>(body);
    const auto key = b.CreateString(Str(submit->operation()->request_context()->request_key()));
    const auto assignments = b.CreateVector(std::vector<Offset<link::ParticipantAssignment>>{});
    const auto accepted = link::CreateOperationAccepted(b, 11, operation, 1U, assignments,
                                                        link::RequestReplayStatus::accepted_new, key);
    const auto tcp = b.CreateVector(std::vector<Offset<link::ActiveTcpRobot>>{});
    return ReplyValue{link::Reply::NONE, link::CreateSubmitReply(b, accepted, tcp, 3U).Union()};
  }
  std::optional<MotionEndRead> MotionEnd(std::uint64_t operation_id) noexcept override {
    const std::lock_guard lock(mutex_);
    const auto found = ended.find(operation_id);
    if (found == ended.end()) return std::nullopt;
    return found->second;
  }
  std::optional<core::ErrorDTO> CancelMotion(std::uint64_t, const core::RequestKey &,
                                             const link::RequestAttribution *) noexcept override {
    return std::nullopt;
  }
  std::optional<ServoGraspCheck> GraspCheckOf(const link::SubmitCommand &) noexcept override {
    return servo_grasp_check;
  }
  bool ReadServoGrasp(const ServoGraspCheck &) noexcept override { return servo_grasp_confirmed.value_or(false); }
  std::variant<std::optional<core::Pose3DTO>, core::ErrorDTO> StopTcpPose(const core::ParticipantFinalStateDTO &,
                                                                          std::string_view) noexcept override {
    return std::optional<core::Pose3DTO>{};
  }
  std::optional<StopEndRead> StopEnd(std::uint64_t) noexcept override { return std::nullopt; }
  std::optional<ControlEndRead> ControlEnd(std::uint64_t, const core::RequestKey &, std::uint64_t) noexcept override {
    return std::nullopt;
  }
  std::variant<Offset<link::PlanningJob>, core::ErrorDTO> PlanJob(link::Command, const void *, Builder &,
                                                                  const JobAccepted &,
                                                                  std::stop_token) noexcept override {
    return core::MakeError("engine_request_not_available");
  }
  std::variant<OpenRunRead, core::ErrorDTO> OpenRun(std::uint64_t, const link::OpenRunMembers &,
                                                    er::RunCapacities &capacities) noexcept override {
    capacities.any_node = 64U;
    capacities.run_scope = 64U;
    capacities.addressed[er::ElementKey{er::ElementKind::kTarget, "g1", "arm"}] = 64U;
    capacities.addressed[er::ElementKey{er::ElementKind::kTarget, "r1", "arm"}] = 64U;
    capacities.addressed[er::ElementKey{er::ElementKind::kIo, "io1", {}}] = 64U;
    OpenRunRead read;
    read.claim_generation = 3U;
    read.nodes = 4U;
    return read;
  }
  std::optional<core::ErrorDTO> CloseRunGate() noexcept override { return std::nullopt; }
  std::optional<core::ErrorDTO> RetireRunOperations(std::uint64_t, std::stop_token) noexcept override {
    return std::nullopt;
  }
  std::optional<core::ErrorDTO> ReleaseManualOperations(const core::PublicRequestContextDTO &,
                                                        std::stop_token) noexcept override {
    return std::nullopt;
  }
  std::variant<std::uint64_t, core::ErrorDTO> RegisterRuleWatch(std::uint64_t, std::string_view,
                                                                core::IoGlobalRuleState, bool,
                                                                bool) noexcept override {
    return std::uint64_t{5U};
  }
  void ReleaseRuleWatch(std::uint64_t) noexcept override {}
  void ReleaseRunRuleWatches(std::uint64_t) noexcept override {}
  engine_facts::WatchRead RuleWatchReader(std::uint64_t) override {
    return [] { return std::optional<engine_facts::WatchMet>{}; };
  }
  engine_facts::WatchRead IoWatchReader(const link::IoWatchRegistration &) override {
    return [] { return std::optional<engine_facts::WatchMet>{}; };
  }
  engine_facts::ReadyProbe ValueSourceProbe(std::uint64_t, const link::PublishProgramBbkeysCommand &) override {
    return [] { return false; };
  }
  std::variant<PneumaticPlan, core::ErrorDTO> ResolvePneumatic(std::uint64_t,
                                                               const link::GripperCommandMembers &members) noexcept override {
    // The host's capability check, per target (the captured pneumatic route):
    // only `g1` has one.
    if (members.target()->component_id()->string_view() != "g1")
      return core::MakeError("pneumatic_route_unavailable", core::ErrorReason::pneumatic_route_not_captured);
    return plan;
  }
  std::optional<core::ErrorDTO> AdmitValves(const PneumaticPlan &) noexcept override { return std::nullopt; }
  bool NodeHeld(std::uint64_t, const NodeKey &) noexcept override { return false; }
  std::variant<link::ActionOutcome, core::ErrorDTO> WriteValve(std::uint64_t, const NodeKey &,
                                                               const PneumaticValve &valve) noexcept override {
    Step(valve.device + "/" + valve.signal.signal_name + "=" + (valve.value ? "1" : "0"));
    if (valve_refusal) return *valve_refusal;
    return link::ActionOutcome::succeeded;
  }
  std::variant<bool, core::ErrorDTO> AwaitInput(std::uint64_t, const NodeKey &, const PneumaticInput &,
                                                std::optional<std::chrono::steady_clock::time_point> deadline,
                                                std::stop_token cancel) noexcept override {
    std::size_t index = 0U;
    {
      const std::lock_guard lock(mutex_);
      index = awaited_++;
      steps_.emplace_back("input");
    }
    if (await_input) return await_input(index, deadline, cancel);
    if (!inputs_wait_for_cancel) return true;
    std::mutex mutex;
    std::condition_variable_any changed;
    std::unique_lock lock(mutex);
    changed.wait_for(lock, cancel, kBound, [] { return false; });
    return false;
  }
  std::variant<bool, core::ErrorDTO> ReadInput(std::uint64_t, const NodeKey &,
                                               const PneumaticInput &) noexcept override {
    std::size_t index = 0U;
    {
      const std::lock_guard lock(mutex_);
      index = read_++;
      steps_.emplace_back("read");
    }
    if (read_gate != nullptr) read_gate->Wait();
    return read_input ? read_input(index) : grasp_evidence_value;
  }
  std::variant<LogicalPositionEnd, core::ErrorDTO> RecordLogicalPosition(const link::SubmitCommand &,
                                                                         std::stop_token) noexcept override {
    if (on_logical) on_logical();
    Step("logical");
    return LogicalPositionEnd{link::MotionOutcome::succeeded, std::nullopt};
  }
  bool Dwell(std::chrono::nanoseconds, std::stop_token cancel) noexcept override {
    Step("dwell");
    return !cancel.stop_requested();
  }
  std::variant<SimulationEnd, core::ErrorDTO> Simulate(link::L1Request, const void *,
                                                       std::stop_token) noexcept override {
    return core::MakeError("engine_request_not_available");
  }

 private:
  void Step(std::string step) {
    const std::lock_guard lock(mutex_);
    steps_.push_back(std::move(step));
  }
  std::mutex mutex_;
  std::vector<std::string> steps_;
  std::size_t awaited_{0U};
  std::size_t read_{0U};
};

FactHooks Hooks() {
  FactHooks hooks;
  hooks.bind_operation = [](std::uint64_t, std::uint64_t) {};
  hooks.bind_watch = [](std::uint64_t, engine_facts::WatchRead) {};
  hooks.bind_planning_job = [](std::uint64_t, std::string) {};
  hooks.note_value_source_pending = [](std::uint64_t, engine_facts::ReadyProbe) {};
  hooks.open_run = [](std::uint64_t, std::uint32_t) {};
  hooks.close_run = [](std::uint64_t) {};
  hooks.add_frame_slots = [](std::size_t) {};
  hooks.remove_frame_slots = [](std::size_t) {};
  hooks.current_facts = [](RoutedRequest, Reply) {};
  return hooks;
}

/// The router, the tables and the fakes; the run is opened first.
class Bench : public ::testing::Test {
 protected:
  Bench() : elements_(host, Hooks(), signal_), router(link.Sink(), elements_.Handlers(), 2U) {
    elements_.Attach(router);
  }
  void SetUp() override {
    Route(1U, Row::run_open_run, Kind(), OpenRun(), std::nullopt);
    const auto opened = link.Next(1U);
    ASSERT_TRUE(opened);
    ASSERT_EQ(opened->kind, Frame::kResult);
  }
  void Route(const std::uint64_t id, const Row row, const Target &element, const Body &body = {},
             const std::optional<std::string> &node = std::string("n1")) {
    router.Route(Req(id, row, element, body, node));
  }
  Frame Expect(std::uint64_t id, Frame::Kind kind) {
    auto frame = link.Next(id);
    EXPECT_TRUE(frame) << "request " << id;
    if (!frame) return Frame{};
    EXPECT_EQ(frame->kind, kind) << "request " << id << " " << frame->code;
    return *frame;
  }
  /// The pneumatic command `id`'s one result.
  const link::GripperCommandResult *CommandResult(const Frame &frame) {
    return frame.Result<link::GripperCommandResult>(link::L1Result::target_gripper_command);
  }
  /// The cancel `id`'s own result.
  void ExpectCancelled(std::uint64_t id) {
    const auto frame = Expect(id, Frame::kResult);
    const auto *value = frame.Result<link::CancelResult>(link::L1Result::target_cancel);
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(value->outcome(), link::CancelOutcome::cancelling);
  }
  /// Ends operation `operation` completed and pumps until it ended.
  void End(std::uint64_t operation) {
    {
      MotionEndRead end;
      end.state = Completed(operation);
      host.ended[operation] = std::move(end);
    }
    const auto deadline = std::chrono::steady_clock::now() + kBound;
    while (true) {
      const auto seen = signal_.Generation();
      if (elements_.Pump()) return;
      if (std::chrono::steady_clock::now() >= deadline) {
        ADD_FAILURE() << "operation " << operation << " never ended";
        return;
      }
      static_cast<void>(signal_.WaitAfter(seen, deadline, {}));
    }
  }

  core::ExecutionEventChangeSignal signal_;
  FakeHost host;
  Link link;
  EngineElements elements_;
  er::EngineRequestRouter router;
};

/// Two valves (valve_a false, valve_b true), `inputs` required inputs, and
/// a Close's grasp evidence when `grasp`.
PneumaticPlan Plan(const std::size_t inputs, const bool grasp) {
  PneumaticPlan plan;
  for (const auto &[signal, value] : std::vector<std::pair<const char *, bool>>{{"valve_a", false}, {"valve_b", true}})
    plan.valves.push_back(PneumaticValve{SignalKey{"io1", signal}, "io1", value});
  for (std::size_t i = 0U; i < inputs; ++i)
    plan.inputs.push_back(PneumaticInput{SignalKey{"io1", "input_" + std::to_string(i)}, true});
  if (grasp) plan.grasp_evidence = PneumaticInput{SignalKey{"io1", "workpiece_grasped"}, true};
  return plan;
}

std::size_t Count(const std::vector<std::string> &steps, const std::string &step) {
  return static_cast<std::size_t>(std::count(steps.begin(), steps.end(), step));
}

using Steps_t = std::vector<std::string>;
using Outcome = link::GripperCommandOutcome;
constexpr auto kClose = link::PneumaticPosition::close;

// CHANGED-BY D22 test_pneumatic_gripper_route.py::test_valves_are_written_before_waits_and_logical_completion:
// one request: the valves in order, then the required inputs watched, then
// read again in order (the reference's `read closed`, `read part`), then the
// logical position; one result.
TEST_F(Bench, ValvesAreWrittenBeforeWaitsAndLogicalCompletion) {
  host.plan = Plan(2U, false);
  Route(300U, Row::target_gripper_command, Gripper(), GripperCommand(kClose, 0.0));
  Expect(300U, Frame::kAccepted);
  const auto result = Expect(300U, Frame::kResult);
  const auto *value = CommandResult(result);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), Outcome::succeeded);
  EXPECT_EQ(host.Steps(), (Steps_t{"io1/valve_a=0", "io1/valve_b=1", "input", "input", "read", "read", "logical"}));
}

// OD-596: `target_gripper_command` is one row for every target; the host
// refuses it typed on a target without a captured pneumatic route (a robot),
// before anything is accepted or written.
TEST_F(Bench, AGripperCommandOnARobotTargetIsRefusedTyped) {
  host.plan = Plan(2U, false);
  Route(305U, Row::target_gripper_command, Target{"r1", "arm"}, GripperCommand(kClose, 0.0, "r1"));
  const auto refused = Expect(305U, Frame::kRefusal);
  EXPECT_EQ(refused.code, "pneumatic_route_unavailable");
  const auto *refusal = refused.root()->message_as_result();
  ASSERT_NE(refusal, nullptr);
  ASSERT_NE(refusal->error(), nullptr);
  EXPECT_EQ(refusal->error()->reason(), core::ErrorReason::pneumatic_route_not_captured);
  EXPECT_TRUE(host.Steps().empty());
  EXPECT_TRUE(link.Silent(305U));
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
  host.await_input = [&part](std::size_t index,
                             std::optional<std::chrono::steady_clock::time_point>,
                             std::stop_token) {
    if (index == 2U) part = true;  // watched again: it holds again
    return true;
  };
  host.read_input = [&part](std::size_t index) {
    if (index == 1U) part = false;  // `part` dropped after it was watched
    return index % 2U == 0U ? true : part.load();
  };
  host.on_logical = [&] { part_at_logical = part.load(); };
  Route(310U, Row::target_gripper_command, Gripper(), GripperCommand(kClose, 0.0));
  Expect(310U, Frame::kAccepted);
  const auto result = Expect(310U, Frame::kResult);
  const auto *value = CommandResult(result);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), Outcome::succeeded);
  EXPECT_TRUE(part_at_logical.load());
  const auto steps = host.Steps();
  EXPECT_EQ(Count(steps, "io1/valve_a=0") + Count(steps, "io1/valve_b=1"), 2U);
  EXPECT_EQ(Count(steps, "input"), 3U);
  EXPECT_EQ(Count(steps, "read"), 4U);
}

// KEEP-AS-REFERENCE test_pneumatic_gripper_route.py::test_input_wait_zero_has_no_deadline_positive_expires
// (dwell 0): an unmet input with no dwell keeps the command running; no
// logical position.
TEST_F(Bench, InputWaitWithZeroDwellHasNoDeadline) {
  host.plan = Plan(1U, false);
  host.inputs_wait_for_cancel = true;
  Route(320U, Row::target_gripper_command, Gripper(), GripperCommand(kClose, 0.0));
  Expect(320U, Frame::kAccepted);
  EXPECT_TRUE(link.Silent(320U));
  EXPECT_EQ(Count(host.Steps(), "logical"), 0U);
  Route(321U, Row::target_cancel, Gripper(), Cancel(320U));
  ExpectCancelled(321U);
  const auto result = Expect(320U, Frame::kResult);
  const auto *value = CommandResult(result);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), Outcome::interrupted);
}

// KEEP-AS-REFERENCE test_pneumatic_gripper_route.py::test_input_wait_zero_has_no_deadline_positive_expires
// (dwell 0.5): the input wait of a command with a positive dwell expires:
// the command fails without a logical position.
TEST_F(Bench, InputWaitWithPositiveDwellExpires) {
  host.plan = Plan(1U, false);
  // The input never reads its expected value: like the host port, the wait
  // ends at the command's deadline (or its cancel), unmet.
  host.await_input = [](std::size_t,
                        const std::optional<std::chrono::steady_clock::time_point> deadline,
                        std::stop_token cancel) {
    EXPECT_TRUE(deadline.has_value());
    std::mutex mutex;
    std::condition_variable_any changed;
    std::unique_lock lock(mutex);
    changed.wait_until(lock, cancel,
                       deadline.value_or(std::chrono::steady_clock::now() + 2 * kBound),
                       [] { return false; });
    return false;
  };
  Route(330U, Row::target_gripper_command, Gripper(), GripperCommand(kClose, 0.5));
  Expect(330U, Frame::kAccepted);
  const auto expired = link.Next(330U);  // bounded (kBound)
  ASSERT_TRUE(expired.has_value());
  EXPECT_EQ(expired->kind, Frame::kResult);
  const auto *value = CommandResult(*expired);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), Outcome::failed);
  EXPECT_EQ(Count(host.Steps(), "logical"), 0U);
}

// KEEP-AS-REFERENCE test_pneumatic_gripper_route.py::test_failed_valve_write_fails_the_node_without_resend_or_later_writes
// (failed, unknown, refused by admission): the host's code; no resend and
// no later valve.
TEST_F(Bench, FailedValveWriteFailsTheCommandWithoutResendOrLaterWrites) {
  host.plan = Plan(1U, false);
  std::uint64_t id = 340U;
  std::size_t written = 0U;
  for (const char *code : {"io_output_write_failed", "io_output_acceptance_unknown", "cell_latched"}) {
    host.valve_refusal = core::MakeError(code);
    Route(id, Row::target_gripper_command, Gripper(), GripperCommand(kClose, 0.0));
    Expect(id, Frame::kAccepted);
    const auto result = Expect(id, Frame::kResult);
    const auto *value = CommandResult(result);
    ASSERT_NE(value, nullptr) << code;
    EXPECT_EQ(value->outcome(), Outcome::failed) << code;
    ASSERT_NE(value->error(), nullptr) << code;
    EXPECT_EQ(Str(value->error()->code()), code);
    const auto steps = host.Steps();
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
  Route(350U, Row::target_gripper_command, Gripper(), GripperCommand(kClose, 0.5));
  Expect(350U, Frame::kAccepted);
  const auto result = Expect(350U, Frame::kResult);
  const auto *value = CommandResult(result);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), Outcome::succeeded);
  EXPECT_EQ(host.Steps(), (Steps_t{"io1/valve_a=0", "io1/valve_b=1", "dwell", "logical"}));
}

// KEEP-AS-REFERENCE test_pneumatic_gripper_route.py::test_without_required_policy_close_reads_no_grasp_evidence.
TEST_F(Bench, WithoutRequiredPolicyCloseReadsNoGraspEvidence) {
  host.plan = Plan(0U, false);
  host.grasp_evidence_value = false;
  Route(360U, Row::target_gripper_command, Gripper(), GripperCommand(kClose, 0.0));
  Expect(360U, Frame::kAccepted);
  const auto result = Expect(360U, Frame::kResult);
  const auto *value = CommandResult(result);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), Outcome::succeeded);
  EXPECT_FALSE(value->grasp_confirmed().has_value());  // null: not read
  EXPECT_EQ(Count(host.Steps(), "read"), 0U);
}

// KEEP-AS-REFERENCE test_pneumatic_gripper_route.py::test_required_pneumatic_close_reads_workpiece_input_at_completion
// (grasped, not grasped): read once, after the logical position; without
// evidence the command fails grasp_not_confirmed.
TEST_F(Bench, RequiredPneumaticCloseReadsWorkpieceInputAtCompletion) {
  std::uint64_t id = 370U;
  for (const bool grasped : {true, false}) {
    host.plan = Plan(0U, true);
    host.grasp_evidence_value = grasped;
    const std::size_t before = host.Steps().size();
    Route(id, Row::target_gripper_command, Gripper(), GripperCommand(kClose, 0.0));
    Expect(id, Frame::kAccepted);
    const auto result = Expect(id, Frame::kResult);
    const auto all = host.Steps();
    const Steps_t steps(all.begin() + static_cast<std::ptrdiff_t>(before), all.end());
    ASSERT_FALSE(steps.empty());
    EXPECT_EQ(steps.back(), "read");
    EXPECT_EQ(Count(steps, "read"), 1U);
    EXPECT_EQ(Count(steps, "logical"), 1U);
    const auto *value = CommandResult(result);
    ASSERT_NE(value, nullptr);
    if (grasped) {
      EXPECT_EQ(value->outcome(), Outcome::succeeded);
    } else {
      EXPECT_EQ(value->outcome(), Outcome::failed);
      ASSERT_NE(value->error(), nullptr);
      EXPECT_EQ(Str(value->error()->code()), "grasp_not_confirmed");
    }
    ++id;
  }
}

// KEEP-AS-REFERENCE test_pneumatic_gripper_route.py::test_required_position_close_needs_stall_window_evidence
// (confirmed, not confirmed, no evidence): a servo Close with a `required`
// policy succeeds only with its grasp evidence.
TEST_F(Bench, RequiredPositionCloseNeedsStallWindowEvidence) {
  host.servo_grasp_check = ServoGraspCheck{"binding", "g1", "arm"};
  std::uint64_t id = 380U;
  std::uint64_t operation = 100U;
  for (const std::optional<bool> confirmed :
       {std::optional<bool>(true), std::optional<bool>(false), std::optional<bool>()}) {
    host.servo_grasp_confirmed = confirmed;
    Route(id, Row::target_submit, Gripper(), Submit(id));
    Expect(id, Frame::kAccepted);
    End(operation);
    const auto result = Expect(id, Frame::kResult);
    const auto *value = result.Result<link::SubmitResult>(link::L1Result::target_submit);
    ASSERT_NE(value, nullptr);
    if (confirmed == std::optional<bool>(true)) {
      EXPECT_EQ(value->outcome(), link::MotionOutcome::succeeded);
    } else {
      EXPECT_EQ(value->outcome(), link::MotionOutcome::failed);
      ASSERT_NE(value->error(), nullptr);
      EXPECT_EQ(Str(value->error()->code()), "grasp_not_confirmed");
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
    const std::size_t reads = Count(host.Steps(), "read");
    Route(id, Row::target_gripper_command, Gripper(), GripperCommand(kClose, 0.0));
    Expect(id, Frame::kAccepted);
    ASSERT_TRUE(gate.Entered());
    Route(id + 1U, Row::target_cancel, Gripper(), Cancel(id));
    ExpectCancelled(id + 1U);
    gate.Open();
    const auto result = Expect(id, Frame::kResult);
    const auto *value = CommandResult(result);
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(value->outcome(), grasped ? Outcome::succeeded : Outcome::failed);
    if (!grasped) {
      ASSERT_NE(value->error(), nullptr);
      EXPECT_EQ(Str(value->error()->code()), "grasp_not_confirmed");
    }
    EXPECT_EQ(Count(host.Steps(), "read"), reads + 1U);
    id += 2U;
  }
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
