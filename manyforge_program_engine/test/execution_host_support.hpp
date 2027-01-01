// The execution host's real engine side (router, element tables and facts
// publisher) joined to a test's engine: the engine's own encoded requests go
// in, the host's own encoded answers and facts come out, each checked by the
// engine's link rules. Only the Kernel behind the tables is scripted, and the
// socket between the two is left out.
#pragma once

#include "engine_test_support.hpp"
#include "link_frame_support.hpp"

#include "execution_host_engine_elements.hpp"
#include "execution_host_engine_facts.hpp"
#include "execution_host_engine_routing.hpp"
#include "execution_host_typed_values.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_private_stream/run_routes.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::roboplan_backend::host_detail::engine_elements {

/// The Kernel as the tables see it: operations numbered from 1 in their
/// submit and arm order, running until the test (or a Stop) ends them. A
/// completed one is retired at once; a stopped one keeps the robot until it
/// is closed, and a Start is refused as long as an operation has the robot.
class ScriptedKernel final : public EngineHost {
 public:
  explicit ScriptedKernel(core::ExecutionEventChangeSignal &signal) : signal_(signal) {}

  /// Every output write fails with this; set before the run's first request.
  std::optional<core::ErrorDTO> output_error;

  /// An operation's triggers as the Kernel got them; the test plays its
  /// calls: the path measured, a point reached, the motion ended.
  [[nodiscard]] std::shared_ptr<core::IExecutionMotionEffects> EffectsOf(const std::uint64_t operation) {
    const std::lock_guard lock(mutex_);
    const auto found = effects_.find(operation);
    return found != effects_.end() ? found->second : nullptr;
  }
  [[nodiscard]] std::vector<std::string> Writes() {
    const std::lock_guard lock(mutex_);
    return writes_;
  }
  /// The operations a Stop was sent for.
  [[nodiscard]] std::vector<std::uint64_t> Stops() {
    const std::lock_guard lock(mutex_);
    return stops_;
  }
  /// The operations closed.
  [[nodiscard]] std::vector<std::uint64_t> Closes() {
    const std::lock_guard lock(mutex_);
    return closes_;
  }
  void End(const std::uint64_t operation, const core::OperationStateKind state,
           const std::optional<core::StopEventId> stop = std::nullopt) {
    {
      const std::lock_guard lock(mutex_);
      resident_.at(operation) = state != core::OperationStateKind::kCompleted;
      auto &ended = operations_.at(operation);
      ended.state = state;
      ended.operation_revision = core::OperationRevision(ended.operation_revision.value() + 1U);
      ended.stop_event_id = stop;
    }
    core::execution_fact_marks().Post(core::kFactMarkOperations);
    signal_.Notify();
  }
  /// The controller's answer to the armed blend. Accepted, the motion `from`
  /// hands over (`applied`), the blend shows as committed and `from` is
  /// complete, in the Kernel's order.
  void AnswerBlend(const std::uint64_t from, const bool accepted, const std::function<void()> &applied = {}) {
    std::shared_ptr<core::ExecutionDispatchToken> dispatch;
    {
      const std::lock_guard lock(mutex_);
      dispatch = dispatch_;
    }
    ASSERT_NE(dispatch, nullptr);
    ASSERT_TRUE(dispatch->TryAdmit());
    static_cast<void>(dispatch->ObserveBlendResponse(accepted));
    if (accepted && applied) applied();
    {
      const std::lock_guard lock(mutex_);
      blend_ = accepted ? core::BlendDisposition::kCommitted : core::BlendDisposition::kRejected;
      if (!accepted) rejected_ = armed_;
    }
    if (accepted) End(from, core::OperationStateKind::kCompleted);
    signal_.Notify();
  }
  [[nodiscard]] std::vector<engine_facts::OperationRead> Operations(const std::vector<std::uint64_t> &ids) {
    const std::lock_guard lock(mutex_);
    std::vector<engine_facts::OperationRead> rows;
    for (const auto id : ids)
      if (const auto found = operations_.find(id); found != operations_.end())
        rows.push_back(engine_facts::OperationRead{id, found->second, resident_.at(id), RecoveryOf(found->second)});
    return rows;
  }

  ReplyOutcome Run(const link::Command type, const void *body, Lane, Builder &b, std::stop_token) noexcept override {
    if (type == link::Command::submit) {
      if (Busy()) return host_detail::Refuse(core::MakeError("participant_engine_busy"));
      return Open(*static_cast<const link::SubmitCommand *>(body), b);
    }
    if (type == link::Command::close_operation) return Close(*static_cast<const link::CloseOperationCommand *>(body), b);
    if (type != link::Command::set_io_output) return host_detail::Refuse(Unused());
    {
      const std::lock_guard lock(mutex_);
      writes_.push_back(static_cast<const link::SetIoOutputCommand *>(body)->request()->signal_id()->str());
    }
    if (output_error) return host_detail::Refuse(*output_error);
    const auto result = link::CreateIoOutputWriteResult(b, 0, link::ActionOutcome::succeeded);
    return Ok(link::Reply::set_io_output, link::CreateSetIoOutputReply(b, result));
  }
  ReplyOutcome SubmitTarget(std::uint64_t, const link::SubmitCommand &submit, std::optional<std::uint64_t>,
                            std::shared_ptr<core::IExecutionMotionEffects> effects, Lane, Builder &b,
                            std::stop_token) noexcept override {
    return Open(submit, b, std::move(effects));
  }
  std::variant<double, core::ErrorDTO> OutputLag(std::uint64_t, const SignalKey &) noexcept override { return 0.02; }
  std::variant<core::PreparedJoinResult, core::ErrorDTO> PrepareTarget(
      std::uint64_t, std::uint64_t, const link::PrepareMembers &, std::optional<std::uint64_t>,
      std::stop_token) noexcept override {
    return core::PreparedJoinResult{core::PreparedJoin::kReady, {}, {}};
  }
  std::optional<core::ErrorDTO> DiscardTargetPreparation(std::uint64_t, std::uint64_t, std::string_view,
                                                         std::string_view) noexcept override {
    return std::nullopt;
  }
  ReplyOutcome ArmTarget(std::uint64_t, std::uint64_t, std::uint64_t, const link::ArmMembers &members,
                         std::shared_ptr<core::ExecutionDispatchToken> dispatch, Builder &b,
                         std::stop_token) noexcept override {
    auto effects = dispatch->motion_effects();
    {
      const std::lock_guard lock(mutex_);
      dispatch_ = std::move(dispatch);
      blend_ = core::BlendDisposition::kWaiting;
    }
    auto opened = Open(*members.submit(), b, std::move(effects));
    const std::lock_guard lock(mutex_);
    armed_ = operations_.size();
    return opened;
  }
  core::BlendDisposition BlendState(
      std::uint64_t, const std::shared_ptr<core::ExecutionDispatchToken> &dispatch) noexcept override {
    if (dispatch->fence_reason() == core::ExecutionDispatchToken::FenceReason::kDisarmed)
      return core::BlendDisposition::kDisarmed;
    const std::lock_guard lock(mutex_);
    return blend_;
  }
  std::optional<MotionEndRead> MotionEnd(const std::uint64_t operation) noexcept override {
    const std::lock_guard lock(mutex_);
    const auto found = operations_.find(operation);
    if (found == operations_.end() || found->second.state == core::OperationStateKind::kExecuting) return std::nullopt;
    MotionEndRead end;
    end.state = found->second;
    end.resident = resident_.at(operation);
    return end;
  }
  /// The robot stops at once.
  std::optional<core::ErrorDTO> CancelMotion(const std::uint64_t operation, const core::RequestKey &,
                                             const link::RequestAttribution *) noexcept override {
    std::uint64_t event{};
    {
      const std::lock_guard lock(mutex_);
      stops_.push_back(operation);
      event = stops_.size();
    }
    End(operation, core::OperationStateKind::kStopped, core::StopEventId(event));
    return std::nullopt;
  }
  std::variant<OpenRunRead, core::ErrorDTO> OpenRun(std::uint64_t, const link::OpenRunMembers &,
                                                    engine_routing::RunCapacities &capacities) noexcept override {
    using engine_routing::ElementKey;
    using engine_routing::ElementKind;
    capacities.any_node = 64U;
    capacities.run_scope = 64U;
    capacities.addressed[ElementKey{ElementKind::kTarget, "arm", "tcp"}] = 64U;
    capacities.addressed[ElementKey{ElementKind::kIo, "plc", {}}] = 64U;
    OpenRunRead read;
    read.claim_generation = 3U;
    read.nodes = 8U;
    return read;
  }

  // What these tests never reach.
  std::optional<ServoGraspCheck> GraspCheckOf(const link::SubmitCommand &) noexcept override { return std::nullopt; }
  bool ReadServoGrasp(const ServoGraspCheck &) noexcept override { return false; }
  std::variant<std::optional<core::Pose3DTO>, core::ErrorDTO> StopTcpPose(const core::ParticipantFinalStateDTO &,
                                                                          std::string_view) noexcept override {
    return Unused();
  }
  std::optional<StopEndRead> StopEnd(std::uint64_t) noexcept override { return std::nullopt; }
  std::optional<ControlEndRead> ControlEnd(std::uint64_t, const core::RequestKey &, std::uint64_t) noexcept override {
    return std::nullopt;
  }
  std::variant<flatbuffers::Offset<link::PlanningJob>, core::ErrorDTO> PlanJob(
      link::Command, const void *, Builder &, const JobAccepted &, std::stop_token) noexcept override {
    return Unused();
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
                                                                core::IoGlobalRuleState, bool, bool) noexcept override {
    return Unused();
  }
  void ReleaseRuleWatch(std::uint64_t) noexcept override {}
  void ReleaseRunRuleWatches(std::uint64_t) noexcept override {}
  engine_facts::WatchRead RuleWatchReader(std::uint64_t) override {
    return [] { return std::optional<engine_facts::WatchMet>(); };
  }
  engine_facts::WatchRead IoWatchReader(const link::IoWatchRegistration &) override { return RuleWatchReader(0U); }
  engine_facts::ReadyProbe ValueSourceProbe(std::uint64_t, const link::PublishProgramBbkeysCommand &) override {
    return [] { return false; };
  }
  std::variant<PneumaticPlan, core::ErrorDTO> ResolvePneumatic(std::uint64_t,
                                                               const link::GripperCommandMembers &) noexcept override {
    return Unused();
  }
  std::optional<core::ErrorDTO> AdmitValves(const PneumaticPlan &) noexcept override { return std::nullopt; }
  bool NodeHeld(std::uint64_t, const NodeKey &) noexcept override { return false; }
  ValveWriteResult WriteValve(std::uint64_t, const NodeKey &, const PneumaticValve &valve,
                              const std::stop_token &) noexcept override {
    {
      const std::lock_guard lock(mutex_);
      writes_.push_back(valve.device + "/" + valve.signal.signal_name);
    }
    if (output_error) return *output_error;
    return link::ActionOutcome::succeeded;
  }
  std::variant<bool, core::ErrorDTO> AwaitInput(std::uint64_t, const NodeKey &, const PneumaticInput &,
                                                std::optional<std::chrono::steady_clock::time_point>,
                                                std::stop_token) noexcept override {
    return Unused();
  }
  std::variant<bool, core::ErrorDTO> ReadInput(std::uint64_t, const NodeKey &,
                                               const PneumaticInput &) noexcept override {
    return Unused();
  }
  std::variant<LogicalPositionEnd, core::ErrorDTO> RecordLogicalPosition(const link::SubmitCommand &,
                                                                         std::stop_token) noexcept override {
    return Unused();
  }
  bool Dwell(std::chrono::nanoseconds, std::stop_token) noexcept override { return true; }
  std::variant<SimulationEnd, core::ErrorDTO> Simulate(link::L1Request, const void *,
                                                       std::stop_token) noexcept override {
    return Unused();
  }

 private:
  static core::ErrorDTO Unused() { return core::MakeError(core::error_codes::kOperationFailed); }

  [[nodiscard]] bool Busy() {
    const std::lock_guard lock(mutex_);
    return std::any_of(resident_.begin(), resident_.end(),
                       [&](const auto &entry) { return entry.second && entry.first != rejected_; });
  }

  /// A stopped operation's settled assessment: the host's Stop of a motion is
  /// classed as an operator's, and the operation may be closed.
  [[nodiscard]] static std::optional<core::OperationRecoveryProjectionDTO> RecoveryOf(
      const core::OperationStateDTO &operation) {
    if (operation.state != core::OperationStateKind::kStopped || !operation.stop_event_id) return std::nullopt;
    core::OperationRecoveryProjectionDTO recovery;
    recovery.operation_revision = operation.operation_revision;
    recovery.stop_event_id = operation.stop_event_id;
    auto &assessment = recovery.assessment;
    assessment.assessment_revision = 1U;
    assessment.control_command_epoch = 1U;
    assessment.execution_id = operation.operation_id.value();
    assessment.execution_state = core::ExecutionState::kStopped;
    assessment.recovery_class = core::RecoveryClass::kOrdinaryOperatorStop;
    assessment.status = core::RecoveryAssessmentStatus::kActionRequired;
    assessment.backend_stop_confirmed = true;
    assessment.stop_event_id = operation.stop_event_id->value();
    assessment.stop_phase = "stopped";
    assessment.eligible_close = true;
    return recovery;
  }

  /// The stopped operation gives the robot back.
  ReplyOutcome Close(const link::CloseOperationCommand &command, Builder &b) {
    std::optional<core::OperationRecoveryProjectionDTO> recovery;
    {
      const std::lock_guard lock(mutex_);
      const auto found = operations_.find(command.operation_id());
      if (found != operations_.end()) recovery = RecoveryOf(found->second);
      if (!recovery) return host_detail::Refuse(Unused());
      resident_.at(found->first) = false;
      closes_.push_back(found->first);
    }
    core::execution_fact_marks().Post(core::kFactMarkOperations);
    signal_.Notify();
    const auto key = b.CreateString(command.request_key()->string_view());
    const auto assessment = typed_values::WriteRecoveryAssessment(b, recovery->assessment);
    return Ok(link::Reply::close_operation,
              link::CreateCloseOperationReply(b, link::CreateCloseOperationResult(b, true, 0, key, assessment)));
  }

  /// A running operation of `submit`, and its receipt.
  ReplyOutcome Open(const link::SubmitCommand &submit, Builder &b,
                    std::shared_ptr<core::IExecutionMotionEffects> effects = {}) {
    std::uint64_t operation{};
    {
      const std::lock_guard lock(mutex_);
      operation = operations_.size() + 1U;
      effects_[operation] = std::move(effects);
      operations_.emplace(operation,
                          core::OperationStateDTO{.operation_id = core::OperationNumber(operation),
                                                  .operation_revision = core::OperationRevision(1U),
                                                  .program_binding_id = core::ProgramBindingId("binding"),
                                                  .program_run_id = core::ProgramRunNumber(
                                                      submit.operation()->program_run_id().value_or(0U)),
                                                  .state = core::OperationStateKind::kExecuting,
                                                  .participants = {},
                                                  .updated_at_ns = 0,
                                                  .stop_event_id = std::nullopt,
                                                  .runtime_scale_generation = std::nullopt});
      resident_.emplace(operation, true);
    }
    const auto key = b.CreateString(submit.operation()->request_context()->request_key()->string_view());
    const auto assignments = b.CreateVector(std::vector<flatbuffers::Offset<link::ParticipantAssignment>>{});
    const auto accepted = link::CreateOperationAccepted(b, 11, operation, 1U, assignments,
                                                        link::RequestReplayStatus::accepted_new, key);
    const auto tcp = b.CreateVector(std::vector<flatbuffers::Offset<link::ActiveTcpRobot>>{});
    return Ok(link::Reply::submit, link::CreateSubmitReply(b, accepted, tcp, 3U));
  }

  core::ExecutionEventChangeSignal &signal_;
  std::mutex mutex_;
  std::map<std::uint64_t, core::OperationStateDTO> operations_;
  std::map<std::uint64_t, std::shared_ptr<core::IExecutionMotionEffects>> effects_;
  /// Which of them still have the robot.
  std::map<std::uint64_t, bool> resident_;
  std::uint64_t armed_{};
  std::uint64_t rejected_{};
  std::shared_ptr<core::ExecutionDispatchToken> dispatch_;
  core::BlendDisposition blend_{core::BlendDisposition::kWaiting};
  std::vector<std::string> writes_;
  std::vector<std::uint64_t> stops_;
  std::vector<std::uint64_t> closes_;
};

}  // namespace manyforge::roboplan_backend::host_detail::engine_elements

namespace manyforge::program_engine::test {

/// The host of `engine`'s run `run`, driven by the test's thread (`Until`)
/// beside the router's own workers.
class RealHost {
  using Kernel = roboplan_backend::host_detail::engine_elements::ScriptedKernel;
  using FactHooks = roboplan_backend::host_detail::engine_elements::FactHooks;
  using Elements = roboplan_backend::host_detail::engine_elements::EngineElements;
  using Publisher = roboplan_backend::host_detail::engine_facts::EngineFactPublisher;
  using Router = roboplan_backend::host_detail::engine_routing::EngineRequestRouter;

 public:
  RealHost(Engine &engine, const RunId run)
      : kernel(signal_),
        engine_(engine),
        publisher_(MakeSource(), MakeSink(), {4U}),
        elements_(kernel, Hooks(), signal_),
        router_(RouterSink(), elements_.Handlers(), 1U) {
    elements_.Attach(router_);
    // The run's open, which the rig's engine does not send: its answer stays
    // here.
    router_.Route(OpenRunRequest(run));
    std::vector<std::string> answer;
    EXPECT_TRUE(Bounded([&] {
      publisher_.RunOnce();
      answer = Take();
      return !answer.empty();
    }));
    if (!answer.empty()) {
      const auto *result = link::GetL1Frame(answer.front().data())->message_as_result();
      EXPECT_TRUE(result && result->value_as_run_open_run() && result->value_as_run_open_run()->program_run_id() == run);
    }
  }

  /// Only these commands reach the host, the test answers the others by hand;
  /// empty: all do.
  std::set<std::string> carried;

  /// Carries what each side sent to the other until `done()`; bounded, for a
  /// failing test only.
  template <typename Done>
  [[nodiscard]] bool Until(Done done) {
    return Bounded([&] {
      Exchange();
      return done();
    });
  }

  /// The position among the delivered frames of `what`: "accepted <request>",
  /// "result <request>" (a refusal too) or a fact's name; -1 when not there.
  [[nodiscard]] std::ptrdiff_t Position(const std::string &what) const {
    const auto found = std::find(delivered_.begin(), delivered_.end(), what);
    return found == delivered_.end() ? -1 : found - delivered_.begin();
  }

 private:
  core::ExecutionEventChangeSignal signal_;

 public:
  Kernel kernel;

 private:
  template <typename Done>
  static bool Bounded(Done done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!done()) {
      if (std::chrono::steady_clock::now() >= deadline) return false;
      std::this_thread::yield();
    }
    return true;
  }

  void Exchange() {
    for (; routed_ < engine_.host.sent.size(); ++routed_) {
      const SentRequest &request = engine_.host.sent[routed_];
      if (request.link != LinkId::kExecutionHost || request.urgent_seq) continue;
      if (!carried.empty() && !carried.contains(request.command)) continue;
      router_.Route(engine_link::ReceivedRequest(
          engine_link::Link::kL1,
          std::string(reinterpret_cast<const char *>(request.bytes.data()), request.bytes.size())));
    }
    static_cast<void>(elements_.Pump());
    publisher_.RunOnce();
    for (const auto &frame : Take()) {
      delivered_.push_back(NameOf(frame));
      const HeldEvent event(LinkId::kExecutionHost, std::vector<std::uint8_t>(frame.begin(), frame.end()));
      Deliver(engine_.loop, event);
      engine_.Settle();
    }
  }

  static std::string NameOf(const std::string &bytes) {
    const auto *frame = link::GetL1Frame(bytes.data());
    if (const auto *accepted = frame->message_as_accepted()) return "accepted " + std::to_string(accepted->request_id());
    if (const auto *result = frame->message_as_result()) return "result " + std::to_string(result->request_id());
    const auto *fact = frame->message_as_fact();
    return fact != nullptr ? link::EnumNameL1Fact(fact->fact_type()) : "";
  }

  bool Send(std::string frame) {
    const std::lock_guard lock(mutex_);
    frames_.push_back(std::move(frame));
    return true;
  }
  std::vector<std::string> Take() {
    const std::lock_guard lock(mutex_);
    return std::exchange(frames_, {});
  }

  static engine_link::ReceivedRequest OpenRunRequest(const RunId run) {
    flatbuffers::FlatBufferBuilder b;
    const auto revision = b.CreateString("program-revision");
    const auto binding = b.CreateString("binding");
    const auto bundle = b.CreateString("bundle");
    const auto graph = b.CreateString("graph");
    const auto members = link::CreateOpenRunMembers(b, link::ProgramRunExecutionCaptureSchema::v2, 3U, run, revision,
                                                    binding, bundle, graph,
                                                    static_cast<std::uint32_t>(engine_link::RunRoutes(4U)));
    const auto element = link::CreateElement(b);
    constexpr std::uint64_t kNotTheEngines = 1'000'000U;
    const auto frame = link::CreateL1RequestFrame(b, kNotTheEngines, run, 0, element,
                                                  link::L1Request::run_open_run, members.Union());
    b.Finish(link::CreateL1Frame(b, link::L1Message::request, frame.Union()), link::L1FrameIdentifier());
    return engine_link::ReceivedRequest(
        engine_link::Link::kL1, std::string(reinterpret_cast<const char *>(b.GetBufferPointer()), b.GetSize()));
  }

  roboplan_backend::host_detail::engine_facts::Source MakeSource() {
    namespace facts = roboplan_backend::host_detail::engine_facts;
    return facts::Source{
        [](flatbuffers::FlatBufferBuilder &) { return std::optional<flatbuffers::Offset<link::CellValue>>(); },
        [] { return facts::RunScopeRead{}; },
        [](std::uint64_t) { return std::optional<core::StopEventStatusDTO>(); },
        [this](const std::vector<std::uint64_t> &ids) { return kernel.Operations(ids); },
        [] { return std::vector<core::IoRuleStateFactDTO>{}; },
        [] { return std::optional<facts::SystemValuesRead>(std::in_place); },
        [] { return std::vector<facts::JobRead>{}; },
        {},
        {}};
  }
  roboplan_backend::host_detail::engine_facts::Sink MakeSink() {
    return {[this](std::string frame) { return Send(std::move(frame)); },
            [this](std::uint32_t, std::string frame) { return Send(std::move(frame)); },
            [](std::uint32_t, std::uint32_t) {},
            [](std::uint32_t) { return false; },
            [](std::size_t) {},
            [](std::size_t) {}};
  }
  /// As the host's surface binds them.
  FactHooks Hooks() {
    namespace elements = roboplan_backend::host_detail::engine_elements;
    namespace facts = roboplan_backend::host_detail::engine_facts;
    FactHooks hooks;
    hooks.bind_operation = [this](std::uint64_t request, std::uint64_t operation) {
      publisher_.BindOperation(request, operation);
    };
    hooks.bind_watch = [this](std::uint64_t request, facts::WatchRead read) {
      publisher_.BindWatch(request, std::move(read));
    };
    hooks.bind_planning_job = [this](std::uint64_t request, std::string job) {
      publisher_.BindPlanningJob(request, std::move(job));
    };
    hooks.note_value_source_pending = [this](std::uint64_t run, facts::ReadyProbe probe) {
      publisher_.NoteValueSourcePending(run, std::move(probe));
    };
    hooks.open_run = [this](std::uint64_t run, std::uint32_t nodes) { publisher_.OpenRun(run, nodes); };
    hooks.close_run = [this](std::uint64_t run) { publisher_.CloseRun(run); };
    hooks.add_frame_slots = [](std::size_t) {};
    hooks.remove_frame_slots = [](std::size_t) {};
    hooks.current_facts = [](auto, auto) {};
    hooks.preparation_discarded = [this](std::uint64_t request, link::PreparationDiscardReason reason) {
      publisher_.PreparationDiscarded(request, reason);
    };
    hooks.blend_status = [this](std::uint64_t request, link::P2BlendStatus status,
                                std::optional<facts::BlendReason> reason) {
      publisher_.BlendStatus(request, status, std::move(reason));
    };
    hooks.blend_not_possible = [this](std::uint64_t request, link::P2BlendReasonCode reason, std::string node,
                                      std::optional<link::ErrorReason> error_reason) {
      publisher_.BlendNotPossible(request, reason, std::move(node), error_reason);
    };
    hooks.trigger_fired = [this](std::uint64_t request, const core::ExecutionTriggerDue &due, double lag_s) {
      publisher_.TriggerFired(request, due, lag_s);
    };
    hooks.trigger_result = [this](std::uint64_t request, std::uint8_t index, link::TriggerOutcome outcome,
                                  std::optional<core::ErrorDTO> error) {
      publisher_.TriggerResult(request, index, outcome, std::move(error));
    };
    hooks.late_failure = [this](elements::LateFailure failure, std::uint64_t stopped) {
      publisher_.LateFailure(failure.request_id, failure.index, std::move(failure.error), stopped);
    };
    return hooks;
  }
  Router::Sink RouterSink() {
    Router::Sink sink;
    sink.frame = [this](std::string frame) { return publisher_.Answer(std::move(frame)); };
    sink.refusal = [this](std::uint64_t request, const engine_link::LinkErrorIn &error) {
      return publisher_.Refuse(request, error);
    };
    sink.device_stalled = [](const std::string &) {};
    sink.device_settled = [](const std::string &) {};
    return sink;
  }

  Engine &engine_;
  std::mutex mutex_;
  std::vector<std::string> frames_;
  std::size_t routed_{};
  std::vector<std::string> delivered_;
  Publisher publisher_;
  Elements elements_;
  Router router_;
};

}  // namespace manyforge::program_engine::test
