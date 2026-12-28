// L1 real-producer fixtures (C13): every frame is written by the host's own
// producers and printed as its canonical JSON (the test-only json_view over
// the production schema reader/writer), one line per fixture:
// `name \t producer \t json`. The engine's conformance tests and the link
// schema's fixture test read them (generate_l1_producer_fixtures.py).
//
// - Facts: the real EngineFactPublisher over scripted Kernel reads (DTOs),
//   its values written by the host's typed writers; an "ordered" fact gets
//   its edges as the link's writer fills them for a subject's first delivery
//   (engine_link_connection.cpp RecordEdges, one row: every deciding member,
//   the scope element as 0) with the real SetFactEdges.
// - Answers: the real EngineRequestRouter and EngineElements with a fixture
//   EngineHost. The host's command answers are the surface's own one-line
//   wrappings of the real typed writers (cited per command); the ends
//   (motion, Stop, Reset), open_run, planning and the simulator are written
//   by the elements. Stops use the L1 routes reserved and bound by urgent
//   ingress. The elements write typed command refusals as result frames.
//   Router refusals use engine_link::EncodeRefusal, as the link's receiver
//   writes them (EngineLinkReceiver::SendRefusal).
#include "cell_admission_command_codec.hpp"
#include "execution_host_engine_elements.hpp"
#include "execution_host_perception.hpp"
#include "execution_host_engine_facts.hpp"
#include "execution_host_engine_routing.hpp"
#include "execution_host_planning_jobs.hpp"
#include "execution_host_simulation_requests.hpp"
#include "execution_host_typed_values.hpp"
#include "json_view.hpp"

#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/types/request_key.hpp>
#include <manyforge_link_schema/l1_generated.h>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_private_stream/engine_link.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>
#include <manyforge_roboplan/simulator_component_adapter.hpp>

#include <flatbuffers/flatbuffers.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace manyforge::roboplan_backend::host_detail {
namespace {

namespace el = engine_link;
namespace ef = engine_facts;
namespace ee = engine_elements;
namespace er = engine_routing;
namespace tv = typed_values;
namespace cat = link::catalog;
using Fbb = flatbuffers::FlatBufferBuilder;
using flatbuffers::Offset;
using Row = link::L1Request;
using namespace std::chrono_literals;

constexpr std::uint64_t kRun = 7U;
constexpr std::uint64_t kOperation = 41U;
constexpr std::uint64_t kStopEvent = 2U;

// ---------------------------------------------------------------------------
// Output

/// The fixtures by name (each name once; a later frame of the same name is a
/// defect of this generator).
std::map<std::string, std::pair<std::string, std::string>> fixtures;

void Emit(const std::string &name, const std::string_view producer, const std::string_view frame) {
  flatbuffers::Verifier verifier(reinterpret_cast<const std::uint8_t *>(frame.data()), frame.size());
  if (!link::VerifyL1FrameBuffer(verifier)) throw std::logic_error(name + ": the producer's frame does not verify");
  auto json = link::json_view::MessageToJson("L1Frame", reinterpret_cast<const std::uint8_t *>(frame.data()));
  if (!fixtures.emplace(name, std::pair{std::string(producer), std::move(json)}).second)
    throw std::logic_error("duplicate L1 fixture: " + name);
}

/// The frame as the link's writer sends a subject's first delivery: an
/// "ordered" fact's placeholders filled with the deciding members of this
/// one change (row 0, the scope element 0).
std::string Delivered(std::string frame) {
  const auto fact = el::FactOf(el::Link::kL1, frame);
  if (el::FactFormOf(el::Link::kL1, fact) != cat::FactForm::kOrdered) return frame;
  std::vector<el::FactEdgeEntry> entries;
  el::ForEachFactEdge(el::Link::kL1, fact, [&](const std::uint8_t member, std::uint32_t element,
                                               const std::uint32_t value) {
    if (element == cat::kFactScopeElement) element = 0U;
    entries.push_back(el::FactEdgeEntry{0U, member, element, value});
  });
  if (!el::SetFactEdges(el::Link::kL1, frame, entries))
    throw std::logic_error("an ordered fact was not encoded for its edges");
  return frame;
}

// ---------------------------------------------------------------------------
// Facts

/// The name of a published fact: its kind, the arm where a kind has two
/// subjects, and the variant.
std::string FactName(const link::L1FactFrame &fact, const std::string_view variant) {
  std::string name = link::EnumNameL1Fact(fact.fact_type());
  if (const auto *system = fact.fact_as_system_value())
    name += std::string("_") + link::EnumNameSystemValueSubject(system->subject_type());
  if (const auto *watch = fact.fact_as_watch_matched())
    name += std::string("_") + link::EnumNameWatchMatch(watch->value_type());
  if (const auto *ready = fact.fact_as_value_source_ready())
    name += ready->subject()->program_run_id().has_value() ? "_run" : "_cell";
  return name + "_" + std::string(variant);
}

std::string_view FactProducer(const link::L1FactFrame &fact) {
  switch (fact.fact_type()) {
    case link::L1Fact::cell: return "ExecutionCommandSurface::EngineFactCell/EngineFactPublisher";
    case link::L1Fact::run_scope: return "WriteRunScopeValue/EngineFactPublisher";
    case link::L1Fact::stop_record: return "WriteStopStatus/EngineFactPublisher";
    case link::L1Fact::operation_assessment: return "EngineFactPublisher::PublishOperation";
    case link::L1Fact::rule_state: return "EngineFactPublisher::PublishRule";
    case link::L1Fact::system_value:
      if (fact.fact_as_system_value()->subject_type() == link::SystemValueSubject::io_anomaly)
        return "EngineFactPublisher::PublishIoAnomaly";
      return "EngineFactPublisher::PublishActiveTcp/PublishGraspLost";
    case link::L1Fact::gripper_status: return "EngineFactPublisher::PublishGripperStatus";
    case link::L1Fact::job: return "EngineFactPublisher::PublishJob";
    case link::L1Fact::watch_matched: return "EngineFactPublisher::PublishWatch";
    case link::L1Fact::value_source_ready: return "EngineFactPublisher::PublishReady";
    case link::L1Fact::reset_position_capability: return "EngineFactPublisher::PublishResetCapability";
    case link::L1Fact::blend_status: return "EngineFactPublisher::BlendStatus";
    case link::L1Fact::blend_not_possible: return "EngineFactPublisher::BlendNotPossible";
    case link::L1Fact::preparation_discarded: return "EngineFactPublisher::PreparationDiscarded";
    // No host producer writes these yet, so they have no
    // real-producer fixture; a frame of one here is a generator defect.
    case link::L1Fact::trigger_fired:
    case link::L1Fact::trigger_result:
    case link::L1Fact::late_failure:
      throw std::logic_error(std::string("no host producer for L1 fact ") +
                             link::EnumNameL1Fact(fact.fact_type()));
    case link::L1Fact::NONE: break;
  }
  return "EngineFactPublisher";
}

core::ProgramExecutionScopeStateDTO Scope() {
  core::ProgramExecutionScopeStateDTO scope;
  scope.claim_generation = core::CellAdmissionClaimGeneration(5U);
  scope.program_run_id = core::ProgramRunNumber(kRun);
  scope.hold_revision = 4U;
  scope.held_nodes = {{0U, core::ProgramNodeHoldStateDTO::kReady},
                      {1U, core::ProgramNodeHoldStateDTO::kHeld},
                      {2U, core::ProgramNodeHoldStateDTO::kStopping},
                      {3U, core::ProgramNodeHoldStateDTO::kFaulted}};
  scope.stopped_by_rule_id = "part_lost";
  scope.program_held_nodes = {{1U, 0U}};
  return scope;
}

core::StopStreamFactsDTO StopFacts(const core::ProgramExecutionScopeStateDTO &scope) {
  return core::StopStreamFactsDTO{core::ProgramRunHoldFactsDTO{core::ProgramRunNumber(kRun), scope.hold_revision},
                                  core::StopEventId(kStopEvent), 3U};
}

core::StopEventStatusDTO Stop() {
  core::StopEventStatusDTO stop;
  stop.event_id = core::StopEventId(kStopEvent);
  stop.request_key = core::ParseRequestKey("c0000000000000000000000000000b01").value();
  stop.requested = core::StopKind::kOperation;
  stop.applied = core::StopKind::kOperation;
  stop.accepted_at_ns = 100;
  stop.covered = {{core::OperationNumber(kOperation), 1U, true, false, core::StopPhase::kStopping, std::nullopt,
                   false, false, std::nullopt}};
  return stop;
}

core::OperationStateDTO Operation() {
  return core::OperationStateDTO{core::OperationNumber(kOperation),
                                 core::OperationRevision(4U),
                                 core::ProgramBindingId("binding.fixture"),
                                 core::ProgramRunNumber(kRun),
                                 core::OperationStateKind::kExecuting,
                                 {},
                                 105,
                                 std::nullopt,
                                 std::nullopt};
}

core::KernelRecoveryAssessmentDTO Assessment() {
  core::KernelRecoveryAssessmentDTO assessment;
  assessment.assessment_revision = 6U;
  assessment.control_command_epoch = 3U;
  assessment.execution_id = 19U;
  assessment.execution_state = core::ExecutionState::kStopped;
  assessment.recovery_class = core::RecoveryClass::kOrdinaryOperatorStop;
  assessment.status = core::RecoveryAssessmentStatus::kActionRequired;
  assessment.stop_event_id = kStopEvent;
  assessment.stop_phase = "stopped";
  assessment.containing_stage_id = "controlled";
  assessment.backend_stop_confirmed = true;
  assessment.observed_state_available = true;
  assessment.observed_state_fresh = true;
  assessment.observed_state_at_rest = true;
  assessment.observed_state_measured = true;
  assessment.observed_state_sequence = 12U;
  assessment.observed_state_source_id = "mock.fixture";
  assessment.observed_state_valid_until_ns = 500;
  assessment.eligible_close = true;
  assessment.allowed_actions = {core::RecoveryAction::kReplanFromStoppedState};
  assessment.evidence_refs = {"stop.fixture"};
  return assessment;
}

std::vector<core::OperationRecoveryParticipantDTO> Participants() {
  return {{{core::OperationNumber(kOperation), 1U}, core::ControllableComponentId("arm"), core::CommandTargetId("arm"),
           core::CapabilityId("execution.trajectory.execute"), core::ControlDomainId("arm_domain"),
           core::ControlBindingId("arm_binding"), std::nullopt, core::ControlRouteId("arm_route"),
           core::ActiveControlConfigurationId("arm_configuration"), core::ActiveControlConfigurationGeneration(11U),
           {core::ResourceId("arm_resource")}}};
}

const core::IoSignalId kSignal{core::ControllableComponentId("plc"), "sensor"};

core::IoSignalSampleDTO Sample() {
  const core::InterruptSourceId source_id("source.fixture");
  const core::IoSourceIncarnation incarnation("incarnation.fixture");
  return core::IoSignalSampleDTO{{kSignal, source_id, incarnation, 8U, core::IoSampleValidity::kValid, true, std::nullopt},
                                 100};
}

core::IoSignalObservationDTO Observation() {
  const core::InterruptSourceId source_id("source.fixture");
  const core::IoSourceIncarnation incarnation("incarnation.fixture");
  const core::IoSignalDescriptorDTO descriptor{kSignal,
                                               source_id,
                                               core::IoSignalValueType::kBoolean,
                                               core::IoSignalDirection::kInput,
                                               core::IoSignalUpdateMode::kSampled,
                                               core::IoTransitionCapability::kCaptured,
                                               {core::IoFreshnessMode::kSampleAge, 300},
                                               std::nullopt,
                                               core::IoSignalLivenessMode::kPeriodic};
  return core::IoSignalObservationDTO{
      descriptor, core::IoSignalAvailability::kFresh, Sample(), incarnation, {7U, source_id, 18U}, 0U, std::nullopt, 110};
}

const core::IoRuleStateFactDTO kRule{core::InterruptPolicyId("part_lost"), core::IoGlobalRuleState::kTripped, 12U, 109,
                                     {"machine.ready"}};

void GenerateFacts() {
  const ef::IoAnomalyRead zero_counters{"plc", 0, 0, 0};
  auto scope = Scope();
  const auto stream = StopFacts(scope);
  auto stop = Stop();
  auto operation = Operation();
  const auto assessment = Assessment();
  std::string variant = "pending";
  bool resident = true;
  bool available = true;

  ef::Source source{
      // ExecutionCommandSurface::EngineFactCell (execution_host_surface.cpp).
      [&](Fbb &fbb) -> std::optional<Offset<link::CellValue>> {
        tv::ComponentModelFacts model_facts;
        model_facts.cell_latch = available ? core::CellLatch{false, {}}
                                           : core::CellLatch{true, {{"arm", core::CellLatchCauseKind::kFault,
                                                                     std::nullopt}}};
        const core::AuthoringAdmissionDTO authoring{available, core::AdmissionGeneration(available ? 5U : 6U)};
        const auto runtime_faults = tv::WriteRuntimeFaults(fbb, tv::RuntimeFaultFacts{});
        const auto model = tv::WriteComponentModel(fbb, model_facts);
        // OD-510 (6): no physical composition: publication 0, every capacity 0.
        const auto capacities = link::CreateHostRuntimeCapacities(fbb);
        return link::CreateCellValue(fbb, authoring.admission_generation.value(), authoring.authoring_allowed,
                                     runtime_faults, model.cell_latch, model.component_states, model.rule_holds,
                                     model.execution_blocks, 0U, capacities);
      },
      [&] { return ef::RunScopeRead{kRun, scope, stream}; },
      [&](const std::uint64_t id) -> std::optional<core::StopEventStatusDTO> {
        if (id != kStopEvent) return std::nullopt;
        return stop;
      },
      [&](const std::vector<std::uint64_t> &ids) {
        std::vector<ef::OperationRead> rows;
        for (const auto id : ids) {
          if (id != kOperation) continue;
          ef::OperationRead row{id, operation, resident, std::nullopt};
          if (operation.stop_event_id)
            row.recovery = core::OperationRecoveryProjectionDTO{operation.operation_revision, operation.stop_event_id,
                                                                assessment, Participants()};
          rows.push_back(std::move(row));
        }
        return rows;
      },
      [&] {
        std::vector<core::IoRuleStateFactDTO> rules;
        if (available) rules.push_back(kRule);
        return rules;
      },
      [&]() -> std::optional<ef::SystemValuesRead> {
        const core::TcpEntryReferenceDTO tcp{{core::ControllableComponentId("arm"), core::CommandTargetId("arm")},
                                             {core::ControllableComponentId("gripper"), core::FrameRoleId("tcp")}};
        ef::SystemValuesRead read;
        read.active_tcp.push_back(ef::ActiveTcpRead{"arm", tcp, 7U, 1U});
        read.grasp_lost.push_back(ef::GraspLostRead{"arm", "gripper", "part", "loss.fixture"});
        read.io_anomaly.push_back(zero_counters);
        return read;
      },
      [&] {
        return std::vector<ef::JobRead>{
            {"pick.fixture", available ? link::PlanningJobState::planning : link::PlanningJobState::done}};
      },
      [&]() -> std::optional<std::vector<ef::GripperStatusRead>> {
        ef::GripperStatusRead status;
        status.component_id = "gripper";
        status.command_target_id = "jaw";
        status.active_control_configuration_generation = 8U;
        status.active_control_configuration_id = "fixture-configuration";
        status.command_id = 9U;
        status.generation = 6U;
        status.grasp_confirmed = available ? std::nullopt : std::optional(true);
        status.revision = available ? 4U : 5U;
        status.source_epoch = "fixture-epoch";
        status.source_id = "fixture-source";
        status.source_revision = "fixture-revision";
        status.state = available ? link::GripperCommandState::executing : link::GripperCommandState::completed;
        return std::vector<ef::GripperStatusRead>{status};
      },
      [&]() -> std::optional<ef::ResetCapabilityRead> {
        if (available)
          return ef::ResetCapabilityRead{
              true, std::nullopt, ef::DeploymentIdentityRead{8U, "fixture-start", "graph.fixture", "bundle.fixture"}};
        return ef::ResetCapabilityRead{false, std::string("The execution host has no active composition"),
                                       std::nullopt};
      }};
  ef::Sink sink{[](std::string) { return true; },
                [&](std::uint32_t, std::string frame) {
                  const auto &fact = *link::GetL1Frame(frame.data())->message_as_fact();
                  const auto name = FactName(fact, variant);
                  const auto producer = FactProducer(fact);
                  Emit(name, producer, Delivered(std::move(frame)));
                  return true;
                },
                [](std::uint32_t, std::uint32_t) {},
                [](std::uint32_t) { return false; },
                [](std::size_t) {},
                [](std::size_t) {}};
  ef::EngineFactPublisher publisher(std::move(source), std::move(sink), ef::Capacities{1U});

  publisher.OpenRun(kRun, 4U);
  publisher.BindOperation(1U, kOperation);
  publisher.BindWatch(9U, [] {
    return std::optional<ef::WatchMet>(core::IoWatchResultDTO{core::IoWatchState::kMatched, Observation(), Sample()});
  });
  publisher.BindWatch(10U, [] { return std::optional<ef::WatchMet>(kRule); });
  publisher.BindPlanningJob(11U, "pick.fixture");
  publisher.NoteValueSourcePending(0U, [] { return true; });
  publisher.NoteValueSourcePending(kRun, [] { return true; });
  publisher.RunOnce();

  variant = "settled";
  operation.state = core::OperationStateKind::kStopped;
  operation.stop_event_id = core::StopEventId(kStopEvent);
  stop.complete = true;
  stop.result = core::StopEventResult::kStopped;
  stop.covered.front().done = true;
  stop.covered.front().phase = core::StopPhase::kStopped;
  stop.completed_at_ns = 175;
  scope.held_nodes = {{0U, core::ProgramNodeHoldStateDTO::kReady}, {1U, core::ProgramNodeHoldStateDTO::kHeld}};
  publisher.PushIoAnomaly(ef::IoAnomalyRead{"plc", 2, 3, 5});
  core::execution_fact_marks().Post(core::kFactMarkAll);  // the sources changed (OD-456)
  publisher.RunOnce();

  variant = "retired";
  resident = false;
  available = false;
  publisher.PushActiveTcp(ef::ActiveTcpRead{"arm", std::nullopt, 7U, 2U});
  core::execution_fact_marks().Post(core::kFactMarkAll);
  publisher.RunOnce();

  variant = "reset";
  publisher.PushIoAnomaly(zero_counters);
  publisher.RunOnce();

  variant = "ready";
  publisher.BlendStatus(17U, link::P2BlendStatus::ready, std::nullopt);
  publisher.RunOnce();

  variant = "speed_changed";
  publisher.BlendNotPossible(17U, link::P2BlendReasonCode::speed_changed_before_commit, "m1");
  publisher.RunOnce();

  variant = "controller_rejected";
  publisher.BlendNotPossible(17U, link::P2BlendReasonCode::controller_rejected, "m1");
  publisher.RunOnce();
}

// ---------------------------------------------------------------------------
// Answers

/// One host answer of today's command, as a script.
using RunScript = std::function<ReplyOutcome(link::Command, Fbb &)>;

class FixtureSimulation final : public ISimulationRequests {
 public:
  SimulationRequestResult RequestReset() override { return {true, {}}; }
  SimulationRequestResult RequestState(const SimulationState state) override {
    return {state == SimulationState::kPaused, "expected paused"};
  }
  SimulationRequestResult RequestStep(const std::uint64_t steps) override {
    return {steps == 7U, "expected seven steps"};
  }
  SimulationRequestResult RequestEntityState(const SimulationEntityState &state) override {
    return {state.entity == "part" && state.frame_id == "world", "expected part in world"};
  }
};

// Contract §5.11: the perception element's answers, on a fake provider and
// a fake scene owner (their real peers are the Mock provider and the Manager).
class FixturePerception final : public IPerceptionRequests {
 public:
  FixturePerception() {
    settings_.component_id = "camera";
    settings_.model_id = "bracket";
    settings_.model_revision = "r1";
    settings_.class_names = {"bracket"};
    settings_.class_mesh = {0U};
    settings_.max_instances = 4U;
    settings_.failed_mark_match_tolerance_m = 0.01;
    settings_.cell_id = "cell";
    settings_.cell_frame_id = "world";
  }
  const PerceptionSettings &Settings() const noexcept override { return settings_; }
  PerceptionAvailability Availability() const noexcept override { return {enabled, false}; }
  std::uint64_t PreparedGeneration() const noexcept override { return 1U; }
  PerceptionAnswer Observe(const PerceptionGoal &, std::stop_token stop) override {
    if (answer.outcome == PerceptionOutcome::kCancelled) {
      std::condition_variable_any changed;
      std::mutex mutex;
      std::unique_lock lock(mutex);
      changed.wait_for(lock, stop, 10s, [] { return false; });
    }
    return answer;
  }
  bool enabled{true};
  PerceptionAnswer answer;

 private:
  PerceptionSettings settings_;
};

class FixtureScene final : public engine_elements::PerceptionScene {
 public:
  std::variant<std::uint64_t, core::ErrorDTO> HighestObservation(const std::string &) noexcept override {
    return std::uint64_t{2U};
  }
  std::variant<engine_elements::ObservedSetCommitted, core::ErrorDTO> ReplaceObservedSet(
      const engine_elements::ObservedSetCommit &) noexcept override {
    if (refuse) return core::MakeError("object_already_exists");
    return engine_elements::ObservedSetCommitted{17U};
  }
  bool refuse{};
};

class FixtureHost final : public ee::EngineHost {
 public:
  RunScript run;
  std::optional<ee::MotionEndRead> motion_end;
  std::optional<ee::StopEndRead> stop_end;
  std::optional<ee::ControlEndRead> control_end;
  std::function<std::variant<Offset<link::PlanningJob>, core::ErrorDTO>(Fbb &, const JobAccepted &)> plan;
  ee::OpenRunRead open_run{5U, {}, 4U};
  bool simulation_cancelled{};
  FixtureSimulation simulation;
  std::shared_ptr<ee::PerceptionElement> camera;
  FixtureScene scene;
  ee::PerceptionAccess Perception(const std::string &, bool) noexcept override { return camera; }
  ee::PerceptionScene &PerceptionSceneOwner() noexcept override { return scene; }

  ReplyOutcome Run(const link::Command type, const void *, const ee::Lane, ee::Builder &builder,
                   std::stop_token) noexcept override {
    if (!run) return RefuseKernel(core::MakeError("execution_command_invalid"));
    return run(type, builder);
  }
  std::optional<ee::MotionEndRead> MotionEnd(std::uint64_t) noexcept override { return motion_end; }
  std::optional<core::ErrorDTO> CancelMotion(std::uint64_t, const core::RequestKey &,
                                             const link::RequestAttribution *) noexcept override {
    return std::nullopt;
  }
  std::optional<ee::ServoGraspCheck> GraspCheckOf(const link::SubmitCommand &) noexcept override {
    return std::nullopt;
  }
  bool ReadServoGrasp(const ee::ServoGraspCheck &) noexcept override { return false; }
  std::variant<std::optional<core::Pose3DTO>, core::ErrorDTO> StopTcpPose(const core::ParticipantFinalStateDTO &,
                                                                         std::string_view) noexcept override {
    return std::optional<core::Pose3DTO>{};
  }
  std::optional<ee::StopEndRead> StopEnd(std::uint64_t) noexcept override { return stop_end; }
  std::optional<ee::ControlEndRead> ControlEnd(std::uint64_t, const core::RequestKey &,
                                               std::uint64_t) noexcept override {
    return control_end;
  }
  std::variant<Offset<link::PlanningJob>, core::ErrorDTO> PlanJob(link::Command, const void *, ee::Builder &builder,
                                                                  const JobAccepted &accepted,
                                                                  std::stop_token) noexcept override {
    return plan(builder, accepted);
  }
  std::variant<ee::OpenRunRead, core::ErrorDTO> OpenRun(std::uint64_t, const link::OpenRunMembers &,
                                                        er::RunCapacities &capacities) noexcept override {
    capacities.any_node = 16U;
    capacities.run_scope = 16U;
    capacities.addressed[er::ElementKey{er::ElementKind::kTarget, "arm", "arm"}] = 16U;
    capacities.addressed[er::ElementKey{er::ElementKind::kIo, "plc", {}}] = 16U;
    return open_run;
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
    return std::uint64_t{1U};
  }
  void ReleaseRuleWatch(std::uint64_t) noexcept override {}
  void ReleaseRunRuleWatches(std::uint64_t) noexcept override {}
  ef::WatchRead RuleWatchReader(std::uint64_t) override {
    return [] { return std::optional<ef::WatchMet>{}; };
  }
  ef::WatchRead IoWatchReader(const link::IoWatchRegistration &) override {
    return [] { return std::optional<ef::WatchMet>{}; };
  }
  ef::ReadyProbe ValueSourceProbe(std::uint64_t, const link::PublishProgramBbkeysCommand &) override {
    return [] { return false; };
  }
  std::variant<ee::PneumaticPlan, core::ErrorDTO> ResolvePneumatic(std::uint64_t,
                                                                   const link::GripperCommandMembers &) noexcept override {
    return ee::PneumaticPlan{};
  }
  std::optional<core::ErrorDTO> AdmitValves(const ee::PneumaticPlan &) noexcept override { return std::nullopt; }
  bool NodeHeld(std::uint64_t, const ee::NodeKey &) noexcept override { return false; }
  std::variant<link::ActionOutcome, core::ErrorDTO> WriteValve(std::uint64_t, const ee::NodeKey &,
                                                               const ee::PneumaticValve &) noexcept override {
    return link::ActionOutcome::succeeded;
  }
  std::variant<bool, core::ErrorDTO> AwaitInput(std::uint64_t, const ee::NodeKey &, const ee::PneumaticInput &,
                                                std::optional<std::chrono::steady_clock::time_point>,
                                                std::stop_token) noexcept override {
    return true;
  }
  std::variant<bool, core::ErrorDTO> ReadInput(std::uint64_t, const ee::NodeKey &,
                                               const ee::PneumaticInput &input) noexcept override {
    return input.expected;
  }
  std::variant<ee::LogicalPositionEnd, core::ErrorDTO> RecordLogicalPosition(const link::SubmitCommand &,
                                                                             std::stop_token) noexcept override {
    return ee::LogicalPositionEnd{link::MotionOutcome::succeeded, std::nullopt};
  }
  bool Dwell(std::chrono::nanoseconds, std::stop_token) noexcept override { return true; }
  // ExecutionCommandSurface::EngineHostPort::Simulate (surface_engine.cpp):
  // the simulator component's clients serve it.
  std::variant<ee::SimulationEnd, core::ErrorDTO> Simulate(const link::L1Request row, const void *body,
                                                           const std::stop_token cancel) noexcept override {
    if (!simulation_cancelled) return ee::ServeSimulationRequest(&simulation, row, body, cancel);
    std::stop_source cancelled;
    cancelled.request_stop();
    return ee::ServeSimulationRequest(&simulation, row, body, cancelled.get_token());
  }
};

using Body = std::function<Offset<void>(Fbb &)>;

Offset<void> Empty(Fbb &b) { return Offset<void>(b.EndTable(b.StartTable())); }

struct Element {
  std::optional<std::string> component;
  std::optional<std::string> target;
};
const Element kRobot{"arm", "arm"};
const Element kIo{"plc", std::nullopt};
const Element kKind{};

Offset<link::RequestAttribution> Attribution(Fbb &b) {
  return link::CreateRequestAttribution(b, link::AttributionAssurance::unverified, 0,
                                        link::AttributionTransport::internal);
}
Offset<link::RequestContext> Context(Fbb &b, const std::string_view key) {
  const auto request_key = b.CreateString(key);
  const auto label = b.CreateString("manyforge_behavior");
  return link::CreateRequestContext(b, request_key, label);
}

/// The engine's request frame of `row` (its side, as the router receives it).
el::ReceivedRequest Request(const std::uint64_t id, const Row row, const Element &element, const Body &body) {
  Fbb b;
  const auto members = body ? body(b) : Empty(b);
  const auto component = element.component ? b.CreateString(*element.component) : Offset<flatbuffers::String>();
  const auto target = element.target ? b.CreateString(*element.target) : Offset<flatbuffers::String>();
  const auto named = link::CreateElement(b, component, target);
  const auto address = link::CreateNodeAddress(b, 1U, b.CreateString("node_1"));
  const auto frame = link::CreateL1RequestFrame(b, id, flatbuffers::Optional<std::uint64_t>(kRun), address, named, row,
                                                members);
  b.Finish(link::CreateL1Frame(b, link::L1Message::request, frame.Union()), link::L1FrameIdentifier());
  return el::ReceivedRequest(el::Link::kL1,
                             std::string(reinterpret_cast<const char *>(b.GetBufferPointer()), b.GetSize()));
}

Body Submit() {
  return [](Fbb &b) {
    const auto key = core::RequestKey::Make(core::RequestKeyClass::kProgramDerived, 0U, kRun, 1U);
    const auto context = Context(b, core::RequestKeyText(key));
    const auto revision = b.CreateString("program-revision");
    const auto binding = b.CreateString("binding.fixture");
    const auto graph = b.CreateString("graph");
    const auto bundle = b.CreateString("bundle");
    const auto participants = b.CreateVector(std::vector<Offset<link::OperationIntentParticipant>>{});
    const auto operation =
        link::CreateOperationIntent(b, context, revision, binding, kRun, graph, bundle, 0, participants);
    const auto attribution = Attribution(b);
    return link::CreateSubmitMembers(b, link::CreateSubmitCommand(b, attribution, operation)).Union();
  };
}
/// The engine's `target_reset`: the operation query of the target; the host
/// resolves the operation and builds the Reset itself.
Body ResetBody() {
  return [](Fbb &b) {
    const auto binding = b.CreateString("binding.fixture");
    const auto target = link::CreateTargetReference(b, b.CreateString("arm"), b.CreateString("arm"));
    const auto query = link::CreateOperationQuery(b, link::ProgramOperationQuerySchema::v3, binding, kRun, target);
    const auto context = Context(b, "c0000000000000000000000000000b02");
    const auto reason = b.CreateString("kernel.reset_operation");
    const auto scope = link::CreateNodeAddress(b, 1U, b.CreateString("node_1"));
    return link::CreateTargetResetMembers(b, query, context, reason, scope).Union();
  };
}
Body OpenRunBody() {
  return [](Fbb &b) {
    const auto revision = b.CreateString("program-revision");
    const auto binding = b.CreateString("binding.fixture");
    const auto bundle = b.CreateString("bundle");
    const auto graph = b.CreateString("graph");
    return link::CreateOpenRunMembers(b, link::ProgramRunExecutionCaptureSchema::v2, 5U, kRun, revision, binding,
                                      bundle, graph, 4U)
        .Union();
  };
}
Body SimulationState() {
  return [](Fbb &b) { return link::CreateSimulationSetStateMembers(b, link::SimulationStateRequest::pause).Union(); };
}
Body SimulationStep(const std::uint64_t steps) {
  return [steps](Fbb &b) { return link::CreateSimulationStepMembers(b, steps).Union(); };
}
Body SimulationPose() {
  return [](Fbb &b) {
    const auto frame = b.CreateString("world");
    const auto position = b.CreateVector(std::vector<double>{0.0, 0.1, 0.2});
    const auto orientation = b.CreateVector(std::vector<double>{0.0, 0.0, 0.0, 1.0});
    const auto pose = link::CreateSimulatorPose(b, frame, position, orientation);
    const auto entity = b.CreateString("part");
    return link::CreateSimulationSetEntityPoseMembers(b, entity, pose).Union();
  };
}

/// The router and the elements over one fixture host, and the frames they
/// send on L1.
class Bench {
 public:
  explicit Bench(FixtureHost &host)
      : elements_(host, Hooks(), signal_), router_(Sink(), elements_.Handlers(), 2U) {
    elements_.Attach(router_);
  }

  void Route(const std::uint64_t id, const Row row, const Element &element, const Body &body = {}) {
    router_.Route(Request(id, row, element, body));
  }
  void BindAcceptedStop(const std::uint64_t id, const Row row, const std::uint64_t event_id,
                        const core::ProgramSelectionSnapshot *selection = nullptr) {
    if (!elements_.ReserveUrgentStop(id, kRun, row))
      throw std::logic_error("could not reserve L1 route for accepted Stop " + std::to_string(id));
    elements_.BindUrgentStop(id, event_id, selection);
  }
  /// The next frame of request `id` (frames of other requests stay), the
  /// elements' ends pumped meanwhile; bounded.
  std::string Next(const std::uint64_t id) {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (std::chrono::steady_clock::now() < deadline) {
      {
        const std::lock_guard lock(mutex_);
        for (auto it = frames_.begin(); it != frames_.end(); ++it) {
          if (it->first != id) continue;
          auto frame = std::move(it->second);
          frames_.erase(it);
          return frame;
        }
      }
      static_cast<void>(elements_.Pump());
      std::this_thread::sleep_for(1ms);
    }
    throw std::runtime_error("no frame for request " + std::to_string(id));
  }
  /// Opens run kRun (its open_run answer).
  std::string Open(const std::uint64_t id = 13U) {
    Route(id, Row::run_open_run, kKind, OpenRunBody());
    return Next(id);
  }

 private:
  ee::FactHooks Hooks() {
    return ee::FactHooks{[](std::uint64_t, std::uint64_t) {},
                         [](std::uint64_t, ef::WatchRead) {},
                         [](std::uint64_t, std::string) {},
                         [](std::uint64_t, ef::ReadyProbe) {},
                         [](std::uint64_t, std::uint32_t) {},
                         [](std::uint64_t) {},
                         [](std::size_t) {},
                         [](std::size_t) {},
                         [](ee::RoutedRequest, er::Reply) {},
                         // The answer bench publishes no facts; the elements
                         // skip these hooks when empty.
                         {},
                         {},
                         {}};
  }
  er::EngineRequestRouter::Sink Sink() {
    return er::EngineRequestRouter::Sink{
        [this](std::string bytes) {
          const auto *root = link::GetL1Frame(bytes.data());
          std::uint64_t id = 0U;
          if (const auto *accepted = root->message_as_accepted()) id = accepted->request_id();
          if (const auto *result = root->message_as_result()) id = result->request_id();
          Push(id, std::move(bytes));
          return true;
        },
        [this](const std::uint64_t id, const el::LinkErrorIn &error) {
          // EngineLinkReceiver::SendRefusal.
          auto frame = el::EncodeRefusal(el::Link::kL1, id, error);
          if (!frame) throw std::logic_error("a refusal over the link's bound");
          Push(id, std::move(*frame));
          return true;
        },
        [](const std::string &) {}, [](const std::string &) {},
        [this](const el::SelectionAnswer &answer) {
          Push(answer.request_id, std::string(answer.encode(answer)));
          return true;
        }};
  }
  void Push(const std::uint64_t id, std::string frame) {
    const std::lock_guard lock(mutex_);
    frames_.emplace_back(id, std::move(frame));
  }

  core::ExecutionEventChangeSignal signal_;
  std::mutex mutex_;
  std::deque<std::pair<std::uint64_t, std::string>> frames_;
  ee::EngineElements elements_;
  er::EngineRequestRouter router_;
};

/// A Submit's acceptance of kOperation (the element reads its id; this
/// frame is no fixture).
ReplyOutcome SubmitAccepted(Fbb &b) {
  const auto key = b.CreateString(core::RequestKeyText(
      core::RequestKey::Make(core::RequestKeyClass::kProgramDerived, 0U, kRun, 1U)));
  const auto assignments = b.CreateVector(std::vector<Offset<link::ParticipantAssignment>>{});
  const auto accepted = link::CreateOperationAccepted(b, 101, kOperation, 4U, assignments,
                                                      link::RequestReplayStatus::accepted_new, key);
  const auto tcp = b.CreateVector(std::vector<Offset<link::ActiveTcpRobot>>{});
  return Ok(link::Reply::submit, link::CreateSubmitReply(b, accepted, tcp, 21U));
}

void EmitMotions() {
  // EngineElements' SubmitResult over the host's MotionEnd read
  // (surface_engine.cpp EngineHostPort::MotionEnd: the terminal state and
  // whether the operation is still resident).
  const auto motion = [](const char *name, const core::OperationStateKind state, const bool stopped,
                         const bool resident) {
    FixtureHost host;
    host.run = [](link::Command, Fbb &b) { return SubmitAccepted(b); };
    auto operation = Operation();
    operation.state = state;
    if (stopped) operation.stop_event_id = core::StopEventId(kStopEvent);
    host.motion_end = ee::MotionEndRead{operation, resident, std::nullopt};
    Bench bench(host);
    static_cast<void>(bench.Open());
    bench.Route(1U, Row::target_submit, kRobot, Submit());
    static_cast<void>(bench.Next(1U));  // accepted
    Emit(name, "EngineElements/WriteSubmitResult", bench.Next(1U));
  };
  motion("motion_interrupted_resident", core::OperationStateKind::kStopped, true, true);
  motion("motion_interrupted_retired", core::OperationStateKind::kStopped, true, false);
  motion("motion_succeeded", core::OperationStateKind::kCompleted, false, false);
}

void EmitStops() {
  // EngineElements' StopResult over the host's StopEnd read, on the L1
  // route bound by urgent ingress once the Stop was accepted.
  const auto stop_result = [](const char *name, const core::StopEventResult result) {
    FixtureHost host;
    auto stop = Stop();
    stop.complete = true;
    stop.result = result;
    stop.covered.front().done = true;
    stop.covered.front().phase = core::StopPhase::kStopped;
    stop.completed_at_ns = 175;
    host.stop_end = ee::StopEndRead{stop, std::nullopt};
    Bench bench(host);
    static_cast<void>(bench.Open());
    bench.BindAcceptedStop(2U, Row::run_stop_program_run, kStopEvent);
    Emit(name, "EngineElements/WriteStopResult", bench.Next(2U));
  };
  stop_result("stop_result_contained", core::StopEventResult::kStopped);
  stop_result("stop_result_uncontained", core::StopEventResult::kSomeFailed);

  // A Kernel submit refusal (ExecutionCommandSurface::EngineHostPort::Run:
  // RefuseKernel), encoded by the element as a typed result frame.
  FixtureHost refusing;
  refusing.run = [](link::Command, Fbb &) {
    // The Kernel's own refusal (resource_addressed_kernel_operations.cpp
    // reject: execution_rejected with the reason).
    return RefuseKernel(core::MakeError("execution_rejected",
                                        core::ErrorReason::operation_effect_in_flight));
  };
  Bench bench(refusing);
  static_cast<void>(bench.Open());
  bench.Route(2U, Row::target_submit, kRobot, Submit());
  Emit("host_refusal", "RefuseKernel/EngineElements::Submit/WriteLinkError", bench.Next(2U));

  // The L1 writer expands the selection's saved group mask from its capture.
  FixtureHost selecting;
  auto table = std::make_shared<core::ProgramExecutionTableDTO>();
  for (std::uint32_t index = 0U; index < selecting.open_run.nodes; ++index) {
    table->nodes.push_back({core::ProgramNodeInstanceId("node_" + std::to_string(index)), {}, {}});
  }
  table->named_selections = {{"arm", {2U, 3U}}};
  constexpr std::array<std::uint8_t, 1U> group_mask{1U};
  selecting.open_run.selection_mask_bytes = group_mask.size();
  const auto capture = std::make_shared<const core::ProgramRunExecutionCaptureDTO>(
      core::ProgramRunExecutionCaptureDTO{core::CellAdmissionClaimGeneration(5U), core::ProgramRunNumber(kRun),
                                          core::ProgramRevision("program-revision"),
                                          core::ProgramBindingId("binding.fixture"),
                                          core::RetainedBundleId("bundle"), core::GraphRevision("graph"),
                                          std::move(table)});
  const core::ProgramSelectionSnapshot accepted{capture, 4U, false, group_mask};
  auto stop = Stop();
  stop.complete = true;
  stop.result = core::StopEventResult::kStopped;
  selecting.stop_end = ee::StopEndRead{stop, std::nullopt};
  Bench selection(selecting);
  static_cast<void>(selection.Open());
  selection.BindAcceptedStop(2U, Row::run_stop_program_selection, kStopEvent, &accepted);
  Emit("stop_program_selection_accepted", "EncodeSelectionAnswer/BindUrgentStop", selection.Next(2U));
}

void EmitResets() {
  // reset (execution_host_surface.cpp: ResetReply of
  // WriteOperationControlAccepted), then EngineElements' ResetResult over
  // the host's ControlEnd read (surface_engine.cpp EngineHostPort::ControlEnd).
  const auto key = core::ParseRequestKey("c0000000000000000000000000000b02").value();
  const core::OperationControlAcceptedDTO accepted{
      key, core::RequestReplayStatusDTO::kAcceptedNew, core::OperationNumber(kOperation), core::OperationRevision(4U),
      core::OperationControlKind::kReset, core::OperationRevision(5U), 180};
  const auto reset = [&](const char *name, std::optional<ee::ControlEndRead> end) {
    FixtureHost host;
    host.run = [&](link::Command command, Fbb &b) {
      if (command == link::Command::query_operation) {
        const auto participants = b.CreateVector(std::vector<Offset<link::OperationParticipant>>{});
        const auto binding = b.CreateString("binding.fixture");
        const auto operation =
            link::CreateOperationState(b, flatbuffers::nullopt, kOperation, 4U, participants, binding);
        const auto target = link::CreateTargetReference(b, b.CreateString("arm"), b.CreateString("arm"));
        return Ok(link::Reply::query_operation, link::CreateQueryOperationReply(b, operation, 0, target));
      }
      return Ok(link::Reply::reset, link::CreateResetReply(b, tv::WriteOperationControlAccepted(b, accepted), 21U));
    };
    host.control_end = std::move(end);
    Bench bench(host);
    static_cast<void>(bench.Open());
    bench.Route(14U, Row::target_reset, kRobot, ResetBody());
    auto first = bench.Next(14U);
    if (name == nullptr) {
      Emit("target_reset_accepted", "WriteOperationControlAccepted/EngineElements", first);
      return;
    }
    Emit(name, "EngineElements/WriteResetResult", bench.Next(14U));
  };
  using ee::ControlEndRead;
  // Each the surface's ControlEnd decision for its Kernel read.
  reset(nullptr, ControlEndRead{link::ControlOutcome::succeeded, false, std::nullopt});
  reset("target_reset_retained",
        ControlEndRead{link::ControlOutcome::failed, std::nullopt,
                       core::MakeError("operation_reset_failed")});
  reset("target_reset_succeeded", ControlEndRead{link::ControlOutcome::succeeded, false, std::nullopt});
  reset("target_reset_superseded",
        ControlEndRead{link::ControlOutcome::failed, std::nullopt,
                       core::MakeError("operation_control_superseded")});
  reset("target_reset_unknown",
        ControlEndRead{link::ControlOutcome::unknown, std::nullopt,
                       core::MakeError("missing_reference",
                                       core::ErrorReason::operation_not_resident)});
}

void EmitOpenRuns() {
  // EngineElements::OpenRun over the host's read (surface_engine.cpp
  // EngineHostPort::OpenRun: the run's starting scope when it is the claim).
  {
    FixtureHost host;
    auto scope = Scope();
    host.open_run = ee::OpenRunRead{5U, ef::RunScopeRead{kRun, scope, StopFacts(scope)}, 4U};
    Bench bench(host);
    Emit("open_run_with_scope", "EngineElements::OpenRun/WriteRunScopeValue", bench.Open());
  }
  FixtureHost host;
  Bench bench(host);
  Emit("open_run_waits_for_scope", "EngineElements::OpenRun", bench.Open());
}

/// One answer of a "today" command over host script `run`.
void EmitAnswer(const char *name, const char *producer, const Row row, const Element &element, RunScript run,
                const Body &body = {}, const std::uint64_t id = 1U) {
  FixtureHost host;
  host.run = std::move(run);
  Bench bench(host);
  static_cast<void>(bench.Open());
  bench.Route(id, row, element, body);
  Emit(name, producer, bench.Next(id));
}

void EmitCommands() {
  // set_io_output (execution_host_surface.cpp WriteOutputs: SetIoOutputReply
  // of WriteIoOutputWriteResult).
  const auto output = [](const core::ActionOutcome outcome, std::optional<core::ErrorDTO> error) {
    return [=](link::Command, Fbb &b) {
      return Ok(link::Reply::set_io_output,
                link::CreateSetIoOutputReply(b, tv::WriteIoOutputWriteResult(b, outcome, error)));
    };
  };
  EmitAnswer("set_io_output_succeeded", "WriteIoOutputWriteResult", Row::io_set_io_output, kIo,
             output(core::ActionOutcome::kSucceeded, std::nullopt));
  EmitAnswer("set_io_output_unknown", "WriteIoOutputWriteResult", Row::io_set_io_output, kIo,
             output(core::ActionOutcome::kUnknown,
                    core::MakeError("io_device_stalled")));
  EmitAnswer("set_io_outputs_mixed", "WriteIoOutputWriteResult", Row::io_set_io_outputs, kIo,
             [](link::Command, Fbb &b) {
               constexpr std::array details{link::IoOutputWriteDetail::superseded,
                                            link::IoOutputWriteDetail::effect_not_observed};
               return Ok(link::Reply::set_io_outputs,
                         link::CreateSetIoOutputsReply(
                             b, tv::WriteIoOutputWriteResult(b, core::ActionOutcome::kSucceeded, std::nullopt, details)));
             });

  // query_target, an I/O signal (execution_host_surface.cpp
  // IoSignalResponse: QueryTargetReply of WriteIoSignalTargetObservation).
  const auto query = [](const core::IoSignalAvailability availability) {
    return [=](link::Command, Fbb &b) {
      auto observation = Observation();
      observation.availability = availability;
      const auto value = tv::WriteIoSignalTargetObservation(b, "binding-1", kSignal.controllable_component_id.value(),
                                                            kSignal.name, observation);
      return Ok(link::Reply::query_target,
                link::CreateQueryTargetReply(b, link::TargetObservation::io_signal, value.Union()));
    };
  };
  EmitAnswer("query_target_io_fresh", "WriteIoSignalTargetObservation", Row::io_query_target, kIo,
             query(core::IoSignalAvailability::kFresh));
  EmitAnswer("query_target_io_stale", "WriteIoSignalTargetObservation", Row::io_query_target, kIo,
             query(core::IoSignalAvailability::kStale));

  // apply_operation_recovery (execution_host_surface.cpp:
  // ApplyOperationRecoveryReply of WriteRecoveryActionResult).
  const auto recovery = [](const bool accepted) {
    return [=](link::Command, Fbb &b) {
      core::KernelRecoveryActionResultDTO action{Stop().request_key, core::RecoveryAction::kReplanFromStoppedState,
                                                 accepted, Assessment(), {}};
      if (!accepted) action.error = core::MakeError("recovery_rejected");
      return Ok(link::Reply::apply_operation_recovery,
                link::CreateApplyOperationRecoveryReply(b, tv::WriteRecoveryActionResult(b, action)));
    };
  };
  EmitAnswer("apply_operation_recovery_accepted", "WriteRecoveryActionResult", Row::target_apply_operation_recovery,
             kRobot, recovery(true));
  EmitAnswer("apply_operation_recovery_refused", "WriteRecoveryActionResult", Row::target_apply_operation_recovery,
             kRobot, recovery(false));

  // close_operation (execution_host_surface.cpp: CloseOperationReply of
  // WriteCloseOperationResult).
  const auto close = [](const bool accepted) {
    return [=](link::Command, Fbb &b) {
      core::KernelCloseResultDTO result{Stop().request_key, accepted, Assessment(), {}};
      if (!accepted) result.error = core::MakeError("recovery_rejected");
      return Ok(link::Reply::close_operation,
                link::CreateCloseOperationReply(b, tv::WriteCloseOperationResult(b, result)));
    };
  };
  EmitAnswer("close_operation_accepted", "WriteCloseOperationResult", Row::target_close_operation, kRobot, close(true));
  EmitAnswer("close_operation_refused", "WriteCloseOperationResult", Row::target_close_operation, kRobot, close(false));

  // Cell admission (surface_engine.cpp EngineHostPort::Run:
  // detail::CellAdmissionReply of the Kernel's answer).
  EmitAnswer("cell_admission_acquire_claim", "detail::CellAdmissionReply", Row::run_cell_admission_acquire, kKind,
             [](link::Command, Fbb &b) {
               core::CellAdmissionClaimIntentDTO claim;
               claim.claim_kind = core::CellAdmissionClaimKindDTO::kProgramCycle;
               claim.owner_role = core::ApplicationRole::kProgramRunner;
               claim.owner_transaction_id = core::ProgramRunNumber(kRun);
               claim.request_key = Stop().request_key;
               claim.expected_admission_generation = core::AdmissionGeneration(5U);
               claim.program_cycle_evidence = core::ProgramCycleAdmissionEvidenceDTO{
                   core::ProgramRevision("draft.fixture"), core::ProgramRevision("applied.fixture")};
               return detail::CellAdmissionReply(
                   b, "cell_admission_acquire",
                   core::CellAdmissionClaimDTO{claim, core::CellAdmissionClaimGeneration(5U),
                                               core::AdmissionGeneration(5U), 120});
             });
  EmitAnswer("cell_admission_release", "detail::CellAdmissionReply", Row::run_cell_admission_release, kKind,
             [](link::Command, Fbb &b) {
               return detail::CellAdmissionReply(b, "cell_admission_release",
                                                 core::AuthoringAdmissionDTO{true, core::AdmissionGeneration(6U)});
             });

  // read_manual_handover (execution_host_surface.cpp:
  // WriteReadManualHandoverReply), BC-4: with and without a held Program.
  const auto handover = [](const bool held) {
    return [=](link::Command, Fbb &b) {
      const auto key = core::ParseRequestKey("c0000000000000000000000000000b03").value();
      core::ResolvedManualControlAvailability availability;
      availability.available = !held;
      availability.cleanup_required = held;
      if (held) availability.unavailable_reason = "program_hold_cleanup_required";
      availability.handover = core::ResolvedManualProgramHandover{
          core::ProgramRunExecutionCaptureDTO{core::CellAdmissionClaimGeneration(5U), core::ProgramRunNumber(kRun),
                                              core::ProgramRevision("sha256:" + std::string(64U, 'b')),
                                              core::ProgramBindingId("sha256:" + std::string(64U, 'c')),
                                              core::RetainedBundleId("sha256:" + std::string(64U, 'd')),
                                              core::GraphRevision("sha256:" + std::string(64U, 'e')),
                                              {}},
          4U,
          held ? std::vector<std::uint32_t>{1U} : std::vector<std::uint32_t>{}};
      return Ok(link::Reply::read_manual_handover,
                tv::WriteReadManualHandoverReply(b, availability, "sha256:" + std::string(64U, 'a'), key));
    };
  };
  EmitAnswer("read_manual_handover_held", "WriteReadManualHandoverReply", Row::run_read_manual_handover, kKind,
             handover(true), {}, 15U);
  EmitAnswer("read_manual_handover_clear", "WriteReadManualHandoverReply", Row::run_read_manual_handover, kKind,
             handover(false), {}, 15U);
}

void EmitPlanning() {
  // EngineElements::PlanJob over the host's job (surface_engine.cpp
  // EngineHostPort::PlanJob: WritePlanningJob of the accepted and the read job).
  {
    FixtureHost host;
    host.plan = [](Fbb &b, const ee::EngineHost::JobAccepted &accepted)
        -> std::variant<Offset<link::PlanningJob>, core::ErrorDTO> {
      accepted(tv::WritePlanningJob(b, PlanningJobSnapshot{"pick.fixture", true, PlanningJobState::kAccepted, {}}),
               "pick.fixture");
      return tv::WritePlanningJob(b, PlanningJobSnapshot{"pick.fixture", true, PlanningJobState::kCancelled, {}});
    };
    Bench bench(host);
    static_cast<void>(bench.Open());
    bench.Route(11U, Row::planner_plan_pick, kKind);
    Emit("plan_pick_accepted", "WritePlanningJob/EngineElements::PlanJob", bench.Next(11U));
    static_cast<void>(bench.Next(11U));
  }
  FixtureHost host;
  host.plan = [](Fbb &b, const ee::EngineHost::JobAccepted &accepted)
      -> std::variant<Offset<link::PlanningJob>, core::ErrorDTO> {
    accepted(tv::WritePlanningJob(b, PlanningJobSnapshot{"place.fixture", false, PlanningJobState::kAccepted, {}}),
             "place.fixture");
    return tv::WritePlanningJob(
        b, PlanningJobSnapshot{"place.fixture", false, PlanningJobState::kFailed,
                               std::make_shared<const PlanningJobOutcome>(PlanningJobFailure{
                                   core::MakeError("no_feasible_candidate"), {}})});
  };
  Bench bench(host);
  static_cast<void>(bench.Open());
  bench.Route(11U, Row::planner_plan_place, kKind);
  static_cast<void>(bench.Next(11U));  // accepted
  Emit("plan_place_failed", "WritePlanningJob/EngineElements::PlanJob", bench.Next(11U));
}

void EmitSimulator() {
  const auto simulate = [](const char *name, const Row row, const Body &body, const bool cancelled = false) {
    FixtureHost host;
    host.simulation_cancelled = cancelled;
    Bench bench(host);
    static_cast<void>(bench.Open());
    bench.Route(12U, row, kKind, body);
    Emit(name, "ServeSimulationRequest/EngineElements::Simulate", bench.Next(12U));
  };
  simulate("simulation_reset_succeeded", Row::simulator_simulation_reset, {});
  simulate("simulation_set_state_succeeded", Row::simulator_simulation_set_state, SimulationState());
  simulate("simulation_step_succeeded", Row::simulator_simulation_step, SimulationStep(7U));
  simulate("simulation_step_failed", Row::simulator_simulation_step, SimulationStep(8U));
  simulate("simulation_set_entity_pose_succeeded", Row::simulator_simulation_set_entity_pose, SimulationPose());
  simulate("simulation_reset_interrupted", Row::simulator_simulation_reset, {}, true);
}

void EmitPerceptionFixtures() {
  FixtureHost host;
  auto requests = std::make_shared<FixturePerception>();
  host.camera = std::make_shared<ee::PerceptionElement>(requests);
  Bench bench(host);
  static_cast<void>(bench.Open());
  const Element camera{"camera", std::nullopt};
  std::uint64_t id = 16U;
  const auto emit = [&](const char *name, const Row row, const Body &body = {}) {
    const auto request = id++;
    bench.Route(request, row, camera, body);
    if (row == Row::perception_observe && requests->enabled) {
      static_cast<void>(bench.Next(request));  // accepted
      if (requests->answer.outcome == PerceptionOutcome::kCancelled) {
        const auto cancel = id++;
        bench.Route(cancel, Row::perception_cancel, camera, [request](Fbb &b) {
          return link::CreateCancelMembers(b, request).Union();
        });
        static_cast<void>(bench.Next(cancel));
      }
    }
    Emit(name, "EngineElements::Perceive", bench.Next(request));
  };
  emit("perception_select_not_observed", Row::perception_select_part);
  PerceivedInstance part;
  part.class_id = 0U;
  part.score = 0.9;
  part.position_m = {0.4, 0.0, 0.1};
  part.orientation_xyzw = {0.0, 0.0, 0.0, 1.0};
  requests->answer.outcome = PerceptionOutcome::kComplete;
  requests->answer.detections_total = 1U;
  requests->answer.posed = {part};
  emit("perception_observe_observed", Row::perception_observe);
  emit("perception_select_part", Row::perception_select_part);
  emit("perception_mark_part", Row::perception_mark_part, [](Fbb &b) {
    return link::CreateMarkPartMembers(b, b.CreateString("camera.part.3.0")).Union();
  });
  emit("perception_select_all_parts_tried", Row::perception_select_part);
  emit("perception_mark_part_not_listed", Row::perception_mark_part, [](Fbb &b) {
    return link::CreateMarkPartMembers(b, b.CreateString("camera.part.1.0")).Union();
  });
  requests->answer.posed.clear();
  requests->answer.outcome = PerceptionOutcome::kValidEmpty;
  requests->answer.detections_total = 0U;
  emit("perception_observe_empty", Row::perception_observe);
  requests->answer.outcome = PerceptionOutcome::kPartial;
  emit("perception_observe_partial_failed", Row::perception_observe);
  requests->answer.outcome = PerceptionOutcome::kNotAnswering;
  emit("perception_observe_provider_not_answering", Row::perception_observe);
  requests->answer.outcome = PerceptionOutcome::kComplete;
  requests->answer.posed = {part};
  host.scene.refuse = true;
  emit("perception_observe_commit_refused", Row::perception_observe);
  requests->answer.outcome = PerceptionOutcome::kCancelled;
  emit("perception_observe_interrupted", Row::perception_observe);
  requests->enabled = false;
  emit("perception_observe_not_enabled", Row::perception_observe);
}

void Generate() {
  GenerateFacts();
  EmitMotions();
  EmitStops();
  EmitResets();
  EmitOpenRuns();
  EmitCommands();
  EmitPlanning();
  EmitSimulator();
  EmitPerceptionFixtures();
  for (const auto &[name, row] : fixtures) std::cout << name << '\t' << row.first << '\t' << row.second << '\n';
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail

int main() {
  try {
    manyforge::roboplan_backend::host_detail::Generate();
    return std::cout ? 0 : 1;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
