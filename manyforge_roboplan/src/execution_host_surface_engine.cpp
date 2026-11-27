// The execution host's port for the engine's element tables (S1.7 (b)):
// today's commands run as their sockets run them, and the memory reads the
// tables need (execution_host_engine_elements.hpp).
//
// Rules (AGENTS.md): at once (the link thread) only stable-Kernel work or the
// composition by try_lock; a pool or line worker may wait for the
// composition's shared lock (the deferred lanes' way). No lock is held across
// a wait: the input waits and the logical-position wait take the Kernel's
// change signal with nothing held. Every failure is a typed refusal; nothing
// here throws to its caller.

#include "cell_admission_command_codec.hpp"
#include "execution_host_responses.hpp"
#include "execution_host_surface.hpp"
#include "execution_host_simulation_requests.hpp"
#include "host_io_signal_runtime.hpp"
#include "sealed_program_execution_capture.hpp"

#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/tcp_selector_codec.hpp>
#if defined(MANYFORGE_ROS2_CONTROL_EXECUTION_HOST)
#include <manyforge_ros2_control_execution/ros2_gripper_command_backend.hpp>
#endif

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <tuple>

namespace manyforge::roboplan_backend::host_detail {
namespace {

using engine_elements::Answer;
using engine_elements::Lane;
using engine_link::LinkError;

LinkError Refusal(const core::ErrorDTO &error) {
  CanonicalValue::Object details;
  for (const auto &[key, value] : error.details) details.emplace_back(key, CanonicalValue(value));
  return engine_elements::HostRefusal(error.code, error.message, std::move(details));
}

LinkError Busy() {
  return engine_elements::HostRefusal(
      "apply_in_progress", "an Apply holds the execution composition; send the request again",
      {});
}

CanonicalValue Attribution() {
  return CanonicalValue(CanonicalValue::Object{{"assurance", CanonicalValue("unverified")},
                                               {"principal_id", CanonicalValue(nullptr)},
                                               {"transport", CanonicalValue("internal")}});
}

bool Terminal(const core::OperationStateKind state) noexcept {
  switch (state) {
    case core::OperationStateKind::kCompleted:
    case core::OperationStateKind::kStopped:
    case core::OperationStateKind::kFailed:
    case core::OperationStateKind::kInterrupted:
    case core::OperationStateKind::kInterventionRequired:
    case core::OperationStateKind::kCancelledPreDispatch:
      return true;
    default:
      return false;
  }
}

std::string_view RuleStateName(const core::IoGlobalRuleState state) noexcept {
  switch (state) {
    case core::IoGlobalRuleState::kInactive: return "inactive";
    case core::IoGlobalRuleState::kClear: return "clear";
    case core::IoGlobalRuleState::kTripped: return "tripped";
    case core::IoGlobalRuleState::kUnknown: return "unknown";
  }
  return "unknown";
}

std::string SignalId(const CanonicalValue &signal) {
  const auto *component = signal.is_object() ? signal.find_object_member("component_id") : nullptr;
  const auto *name = signal.is_object() ? signal.find_object_member("signal_name") : nullptr;
  if (component == nullptr || name == nullptr || !component->is_string() || !name->is_string())
    return {};
  return component->as_string() + "/" + name->as_string();
}

CanonicalValue SignalValue(const core::ProgramSignalReferenceDTO &signal) {
  return CanonicalValue(CanonicalValue::Object{
      {"component_id", CanonicalValue(signal.component_id.value())},
      {"signal_name", CanonicalValue(signal.signal_name)}});
}

}  // namespace

// ---------------------------------------------------------------------------
// Today's commands for the engine

CanonicalValue ExecutionCommandSurface::RuleEffectResponse(const Command &command) {
  // Program node effects on core-held state; never a fault.
  auto &owner = StableKernel();
  const auto result =
      command.kind == CommandKind::kSetRuleActive
          ? owner.set_rule_active(*command.rule_id, command.rule_active)
      : command.kind == CommandKind::kResetRuleActivation
          ? owner.reset_rule_activation()
          : owner.clear_outside_change(*command.outside_change_output);
  return !result.ok()
             ? ErrorResponse(result.error().code, result.error().message, result.error().details)
             : CanonicalValue(CanonicalValue::Object{
                   {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
                   {"command", CanonicalValue(std::string(
                                   command.kind == CommandKind::kSetRuleActive
                                       ? "set_rule_active"
                                   : command.kind == CommandKind::kResetRuleActivation
                                       ? "reset_rule_activation"
                                       : "clear_outside_change"))},
                   {"ok", CanonicalValue(true)}});
}

CanonicalValue ExecutionCommandSurface::EngineResponse(const Command &command,
                                                       const engine_elements::Lane lane,
                                                       const std::stop_token stop) {
  // As the ordinary and control sockets: a Stop and a reset-position move
  // preempt advisory planning before they are dispatched.
  if (PreemptsPlanning(command.kind)) {
    PreemptPlanning();
    if (command.kind == CommandKind::kResetRobotPosition) planning_jobs_.Preempt(std::nullopt);
  }
  switch (command.kind) {
    case CommandKind::kStop:
    case CommandKind::kStopProgramRun:
    case CommandKind::kStopProgramSelection:
    case CommandKind::kCellStop:
      // The control lane's way: the stable Kernel, never the composition.
      return ExecuteStop(command, StableKernel());
    case CommandKind::kSetRuleActive:
    case CommandKind::kResetRuleActivation:
    case CommandKind::kClearOutsideChange:
      return RuleEffectResponse(command);
    case CommandKind::kSetIoOutput:
      return SetIoOutputResponse(command, StableKernel());
    case CommandKind::kPublishProgramBlackboard:
      return ProgramBlackboardResponse(*command.blackboard_publication, StableKernel());
    case CommandKind::kRegisterIoWatch:
    case CommandKind::kReadIoWatch:
    case CommandKind::kReleaseIoWatch:
      return IoWatchResponse(command, StableKernel());
    case CommandKind::kReadPlanningJob:
    case CommandKind::kCancelPlanningJob:
    case CommandKind::kReleasePlanningJob:
      return PlanningJobResponse(command);
    default:
      break;
  }
  CanonicalValue response;
  if (lane == engine_elements::Lane::kPlanning) {
    // A pool or line worker: the deferred lanes' way (the scene latch first,
    // outside the composition lock, OD-420 (A)).
    response = DeferredResponse(command, stop, stop);
  } else {
    // At once on the link thread: the composition only by try_lock.
    std::shared_lock composition_lock(composition_access_.mutex, std::try_to_lock);
    if (!composition_lock.owns_lock())
      return ErrorResponse("apply_in_progress",
                           "an Apply holds the execution composition; send the request again");
    if (composition_access_.product() == nullptr) return OwnerNotReadyResponse(command);
    if (composition_access_.current == nullptr)
      return ExecuteLogicalProduct(command, *composition_access_.product());
    response = Execute(command, *composition_access_.current,
                       composition_access_.current->projection_revision, std::stop_token{});
  }
  if (command.kind == CommandKind::kReset) {
    const auto *accepted = response.find_object_member("ok");
    if (accepted != nullptr && accepted->is_bool() && accepted->as_bool()) {
      PreemptPlanning();
      planning_jobs_.Preempt(std::nullopt);
    }
  }
  return response;
}

ExecutionCommandSurface::KernelActiveTcpObserverInstallation::KernelActiveTcpObserverInstallation(
    ExecutionCompositionAccess &selected_access, engine_facts::EngineFactPublisher &facts)
    : access(selected_access) {
  auto *kernel = access.addressed_kernel.load(std::memory_order_acquire);
  if (kernel == nullptr) return;
  kernel->SetActiveTcpChangeObserver(
      std::make_shared<const core::ResourceAddressedExecutionKernel::ActiveTcpChangeObserver>(
          [&facts](const core::ActiveTcpChangeDTO &change) {
            // The cut's F7 value for this robot, at this change (a memory
            // hand-off; never blocks).
            facts.PushChange(
                engine_facts::kSystemValue,
                {{"kind", CanonicalValue("active_tcp")},
                 {"target", CanonicalValue(CanonicalValue::Object{
                                {"component_id", CanonicalValue(change.component_id.value())}})}},
                {{"entry", change.entry ? core::EncodeTcpEntryReference(*change.entry)
                                        : CanonicalValue(nullptr)},
                 {"registration_generation",
                  CanonicalValue(static_cast<double>(change.registration_generation))},
                 {"sequence", CanonicalValue(static_cast<double>(change.sequence))}});
          }));
}

ExecutionCommandSurface::KernelActiveTcpObserverInstallation::~KernelActiveTcpObserverInstallation() {
  if (auto *kernel = access.addressed_kernel.load(std::memory_order_acquire))
    kernel->SetActiveTcpChangeObserver(nullptr);
}

#if defined(MANYFORGE_ROS2_CONTROL_EXECUTION_HOST)
namespace {
/// F18's subject and value for one gripper status (OD-422 (1)): the state,
/// its revision, and the command scope today's Wait for gripper status
/// compares (`gripper_wait_stale`, production_ports.py:4836-4847).
engine_facts::SubjectValue GripperStatusFact(
    const ros2_control_execution::Ros2GripperCommandBackend::GripperStatusChange &change) {
  const char *state = change.state == core::GripperCommandState::kExecuting ? "executing"
                      : change.state == core::GripperCommandState::kCompleted ? "completed"
                      : change.state == core::GripperCommandState::kFailed    ? "failed"
                                                                               : "idle";
  return engine_facts::SubjectValue{
      {{"command_target_id", CanonicalValue(change.gripper_id)},
       {"component_id", CanonicalValue(change.identity.component_id)}},
      {{"active_control_configuration_generation",
        CanonicalValue(static_cast<double>(change.identity.active_control_configuration_generation))},
       {"active_control_configuration_id",
        CanonicalValue(change.identity.active_control_configuration_id)},
       {"command_id", CanonicalValue(static_cast<double>(change.command_id))},
       {"generation", CanonicalValue(static_cast<double>(change.generation))},
       {"grasp_confirmed", change.grasp_confirmed ? CanonicalValue(*change.grasp_confirmed)
                                                  : CanonicalValue(nullptr)},
       {"revision", CanonicalValue(static_cast<double>(change.revision))},
       {"source_epoch", CanonicalValue(change.identity.source_epoch)},
       {"source_id", CanonicalValue(change.identity.source_id)},
       {"source_revision", CanonicalValue(change.identity.source_revision)},
       {"state", CanonicalValue(state)}}};
}
}  // namespace
#endif

std::optional<std::vector<engine_facts::SubjectValue>>
ExecutionCommandSurface::EngineFactGripperStatuses() const {
  std::vector<engine_facts::SubjectValue> rows;
#if defined(MANYFORGE_ROS2_CONTROL_EXECUTION_HOST)
  std::vector<std::shared_ptr<core::IGripperCommandBackend>> backends;
  {
    // Only to pin the backends; never behind an Apply.
    std::shared_lock composition_lock(composition_access_.mutex, std::try_to_lock);
    if (!composition_lock.owns_lock()) return std::nullopt;
    const auto pin = [&](const Composition &composition) {
      if (composition.gripper_runtime != nullptr)
        if (auto owner = composition.gripper_runtime->backend_owner()) backends.push_back(owner);
    };
    if (auto *current = composition_access_.current) {
      pin(*current);
      for (const auto &participant : current->participant_compositions) pin(*participant);
    }
  }
  for (const auto &backend : backends) {
    const auto *ros = dynamic_cast<const ros2_control_execution::Ros2GripperCommandBackend *>(backend.get());
    if (ros == nullptr) continue;
    for (const auto &status : ros->current_statuses()) rows.push_back(GripperStatusFact(status));
  }
#endif
  return rows;
}

ExecutionCommandSurface::GripperStatusObserverInstallation::GripperStatusObserverInstallation(
    [[maybe_unused]] engine_facts::EngineFactPublisher &facts) {
#if defined(MANYFORGE_ROS2_CONTROL_EXECUTION_HOST)
  using Backend = ros2_control_execution::Ros2GripperCommandBackend;
  Backend::set_status_observer(std::make_shared<const Backend::GripperStatusObserver>(
      [&facts](const std::vector<Backend::GripperStatusChange> &changes) {
        // Each change, in the order the backend recorded it (memory hand-offs).
        for (const auto &change : changes) {
          auto fact = GripperStatusFact(change);
          facts.PushChange(engine_facts::kGripperStatus, std::move(fact.subject),
                           std::move(fact.value));
        }
      }));
#endif
}

ExecutionCommandSurface::GripperStatusObserverInstallation::~GripperStatusObserverInstallation() {
#if defined(MANYFORGE_ROS2_CONTROL_EXECUTION_HOST)
  ros2_control_execution::Ros2GripperCommandBackend::set_status_observer(nullptr);
#endif
}

void ExecutionCommandSurface::PushCarriedObjectLost(const CarriedObjectLostSetRequest &request) {
  // OD-422 (2): each loss is pushed as F7 `grasp_lost`, the cut's value for
  // that carrier at this loss, for every occurrence.
  if (!request.level || !request.scene_resource_id || !request.loss_event_id) return;
  engine_facts_.PushChange(
      engine_facts::kSystemValue,
      {{"kind", CanonicalValue("grasp_lost")},
       {"target", CanonicalValue(CanonicalValue::Object{
                      {"command_target_id", CanonicalValue(request.command_target_id.value())},
                      {"component_id", CanonicalValue(request.controllable_component_id.value())}})}},
      {{"object", CanonicalValue(*request.scene_resource_id)},
       {"sequence", CanonicalValue(*request.loss_event_id)}});
}

// ---------------------------------------------------------------------------
// The port

Answer ExecutionCommandSurface::EngineHostPort::Run(const std::string_view command,
                                                     const CanonicalValue::Object &members,
                                                     const Lane lane,
                                                     const std::stop_token stop) noexcept {
  try {
    const auto text = engine_elements::TodayCommandText(command, members);
    if (!text)
      return engine_elements::HostRefusal("execution_command_invalid",
                                          "the engine request's members repeat the envelope");
    if (command == "cell_admission_acquire" || command == "cell_admission_release") {
      // The stable cell Kernel, as on the ordinary socket.
      const auto packet = detail::TryDecodeCellAdmissionCommand(*text);
      if (!packet)
        return engine_elements::HostRefusal("execution_command_invalid",
                                            "the cell admission request is malformed");
      if (PreemptsPlanning(*packet)) {
        surface_.PreemptPlanning();
        surface_.PreemptPlanningJobs(*packet);
      }
      std::shared_ptr<core::IIoSignalService> retired;
      const auto result = component_manager::detail::DispatchKernelCellAdmissionRpc(
          surface_.StableKernel(), *packet, &retired);
      if (auto runtime = std::dynamic_pointer_cast<HostIoSignalRuntime>(retired))
        runtime->RequestRuleEvidenceProcessing();
      return engine_elements::AnswerOf(
          detail::CellAdmissionResponseValue(packet->command, result));
    }
    return engine_elements::AnswerOf(surface_.EngineResponse(DecodeCommand(*text), lane, stop));
  } catch (const std::exception &error) {
    return Refusal(ExecutionCommandExceptionError(error));
  } catch (...) {
    return engine_elements::HostRefusal("internal_error", "the engine request failed");
  }
}

std::optional<CanonicalValue::Object> ExecutionCommandSurface::EngineHostPort::MotionEnd(
    const std::uint64_t operation_id) noexcept {
  try {
    const auto state = surface_.StableKernel().get_operation_state(core::OperationNumber(operation_id));
    if (!state.ok()) {
      // E4: an unknown outcome is shown, never re-sent.
      return CanonicalValue::Object{{"error", ErrorValue(state.error())},
                                    {"outcome", CanonicalValue("unknown")}};
    }
    if (!Terminal(state.value().state)) return std::nullopt;
    const auto operation = OperationStateValue(state.value());
    const auto preemption =
        state.value().preemption ? std::string(core::to_string(state.value().preemption->kind))
                                 : std::string{};
    const auto state_name = std::string(StateName(state.value().state));
    auto outcome = engine_elements::MotionOutcome(state_name, preemption);
    // `resident` (the operation table's name): false once the Kernel retired
    // the operation, e.g. a take-over newcomer a Stop ended (the run owner's
    // held-before-admission case, B `stopped_unstarted`).
    const auto projection =
        surface_.StableKernel().get_operation_projection(core::OperationNumber(operation_id));
    const bool resident = projection.ok() && projection.value().resident;
    // D14, D27: a Move until signal or Probe search (its motion carries the
    // captured rule) ended by its condition (`signal_trip`) or at the end of
    // its path (`no_signal_trip`), from the Kernel's own rule outcome; any
    // other motion that succeeded reached its target (`commit` is phase 4's).
    CanonicalValue ended_by =
        outcome == "succeeded" ? CanonicalValue("target") : CanonicalValue(nullptr);
    // D27: where such a motion ended (its subordinate's final snapshot),
    // turned into the stop pose on the robot's pool line.
    CanonicalValue stop_state(nullptr);
    // Contract §3.1: the result's own `terminal_error` (the Kernel's typed
    // code of the failed participant, or of its failed interrupt rule).
    CanonicalValue terminal_error(nullptr);
    for (const auto &participant : state.value().participants) {
      bool signal_motion = false;
      if (terminal_error.is_null() && participant.terminal_error)
        terminal_error = ErrorValue(*participant.terminal_error);
      for (const auto &rule : participant.io_rule_outcomes) {
        if (rule.terminal_cause == core::MotionExecutionTerminalCause::kSignalTrip) {
          ended_by = CanonicalValue("condition");
          signal_motion = true;
        } else if (rule.terminal_cause == core::MotionExecutionTerminalCause::kNoSignalTrip) {
          ended_by = CanonicalValue("end_reached");
          signal_motion = true;
        } else if (rule.terminal_cause == core::MotionExecutionTerminalCause::kFailed && rule.error) {
          // A trip the Kernel could not contain as authored (beyond its
          // success limit, an unproven stop, a lost source): the interrupt
          // rule's failure is the motion's (interrupt_outcome.py), with
          // its code; the operation's Stop state alone says `interrupted`.
          terminal_error = ErrorValue(*rule.error);
          outcome = "failed";
          ended_by = CanonicalValue("rule_failed");
        }
      }
      if (signal_motion && participant.final_state) {
        const auto &final_state = *participant.final_state;
        CanonicalValue::Array names;
        CanonicalValue::Array positions;
        for (const auto &name : final_state.joint_names) names.emplace_back(name);
        for (const auto position : final_state.positions_rad) positions.emplace_back(position);
        stop_state = CanonicalValue(CanonicalValue::Object{
            {"base_frame", CanonicalValue(final_state.base_frame)},
            {"captured_at_ns", content_identity::nonnegative_int64_value(
                                   std::max<std::int64_t>(final_state.captured_at_ns, 0))},
            {"joint_names", CanonicalValue(std::move(names))},
            {"positions_rad", CanonicalValue(std::move(positions))},
            {"tcp_frame", CanonicalValue(final_state.tcp_frame)}});
      }
    }
    CanonicalValue::Object result{
        {"ended_by", std::move(ended_by)},
        {"operation", operation},
        {"outcome", CanonicalValue(std::string(outcome))},
        {"prepared_used", CanonicalValue(false)},
        {"resident", CanonicalValue(resident)},
        {"state", CanonicalValue(state_name)},
        {"triggers", CanonicalValue(CanonicalValue::Array{})}};
    if (!terminal_error.is_null()) result.emplace_back("terminal_error", std::move(terminal_error));
    if (!stop_state.is_null()) result.emplace_back("stop_state", std::move(stop_state));
    return result;
  } catch (...) {
    return CanonicalValue::Object{{"outcome", CanonicalValue("unknown")}};
  }
}

Answer ExecutionCommandSurface::EngineHostPort::CancelMotion(
    const std::uint64_t operation_id, const CanonicalValue::Object &cancel_members) noexcept {
  try {
    const auto state =
        surface_.StableKernel().get_operation_state(core::OperationNumber(operation_id));
    if (!state.ok()) return Refusal(state.error());
    CanonicalValue::Object request;
    CanonicalValue attribution = Attribution();
    for (const auto &[name, value] : cancel_members) {
      if (name == "request_context" || name == "reason") request.emplace_back(name, value);
      if (name == "attribution") attribution = value;
    }
    request.emplace_back(
        "operations",
        CanonicalValue(CanonicalValue::Array{CanonicalValue(CanonicalValue::Object{
            {"expected_operation_revision",
             CanonicalValue(static_cast<double>(state.value().operation_revision.value()))},
            {"operation_id", CanonicalValue(static_cast<double>(operation_id))}})}));
    return Run("stop",
               {{"attribution", std::move(attribution)},
                {"request", CanonicalValue(std::move(request))}},
               Lane::kStableKernel, {});
  } catch (const std::exception &error) {
    return Refusal(ExecutionCommandExceptionError(error));
  } catch (...) {
    return engine_elements::HostRefusal("internal_error", "the motion cancel failed");
  }
}

Answer ExecutionCommandSurface::EngineHostPort::StopPose(const CanonicalValue &stop_state,
                                                         const std::string_view component_id) noexcept {
  try {
    core::RobotStateDTO robot;
    std::string tcp_frame, base_frame;
    if (const auto *names = stop_state.find_object_member("joint_names"); names && names->is_array())
      for (const auto &name : names->as_array())
        if (name.is_string()) robot.joint_names.push_back(name.as_string());
    if (const auto *positions = stop_state.find_object_member("positions_rad");
        positions && positions->is_array())
      for (const auto &position : positions->as_array())
        if (position.is_number()) robot.positions_rad.push_back(position.as_number());
    if (const auto *tcp = stop_state.find_object_member("tcp_frame"); tcp && tcp->is_string())
      tcp_frame = tcp->as_string();
    if (const auto *base = stop_state.find_object_member("base_frame"); base && base->is_string())
      base_frame = base->as_string();
    // The joint positions are exact; the TCP pose is forward kinematics of
    // them in the motion's base frame (the frame its poses are planned in),
    // the same computation Get frame pose makes.
    CanonicalValue tcp_pose(nullptr);
    {
      std::shared_lock composition_lock(surface_.composition_access_.mutex);
      std::vector<Composition *> candidates;
      if (auto *current = surface_.composition_access_.current) {
        candidates.push_back(current);
        for (const auto &participant : current->participant_compositions)
          candidates.push_back(participant.get());
      }
      for (auto *candidate : candidates) {
        if (candidate->controllable_component_id.value() != component_id ||
            candidate->runtime == nullptr || candidate->runtime->kinematic_model == nullptr)
          continue;
        const auto pose = candidate->runtime->kinematic_model->forward_kinematics(
            core::FkRequestDTO{robot, tcp_frame, base_frame});
        if (pose.ok()) tcp_pose = PoseValue(pose.value());
        break;
      }
    }
    CanonicalValue::Object joints;
    for (const auto &[name, member] : stop_state.as_object())
      if (name == "joint_names" || name == "positions_rad" || name == "captured_at_ns")
        joints.emplace_back(name, member);
    return CanonicalValue::Object{{"frame", CanonicalValue(base_frame)},
                                  {"joint_positions", CanonicalValue(std::move(joints))},
                                  {"tcp_pose", std::move(tcp_pose)}};
  } catch (const std::exception &error) {
    return Refusal(ExecutionCommandExceptionError(error));
  } catch (...) {
    return engine_elements::HostRefusal("internal_error", "the stop pose failed");
  }
}

std::optional<CanonicalValue::Object> ExecutionCommandSurface::EngineHostPort::StopEnd(
    const std::uint64_t event_id) noexcept {
  try {
    const auto status = surface_.StableKernel().read_stop(core::StopEventId(event_id));
    if (!status.ok()) {
      return CanonicalValue::Object{{"error", ErrorValue(status.error())},
                                    {"outcome", CanonicalValue("unknown")}};
    }
    if (!status.value().complete) return std::nullopt;
    const bool contained = status.value().result != core::StopEventResult::kSomeFailed;
    return CanonicalValue::Object{{"contained", CanonicalValue(contained)},
                                  {"stop_status", StopEventStatusValue(status.value())}};
  } catch (...) {
    return CanonicalValue::Object{{"outcome", CanonicalValue("unknown")}};
  }
}

Answer ExecutionCommandSurface::EngineHostPort::PlanJob(
    const std::string_view command, const CanonicalValue::Object &members,
    const std::function<void(CanonicalValue::Object)> &accepted,
    const std::stop_token stop) noexcept {
  try {
    const auto text = engine_elements::TodayCommandText(command, members);
    if (!text)
      return engine_elements::HostRefusal("execution_command_invalid",
                                          "the engine request's members repeat the envelope");
    auto decoded = DecodeCommand(*text);
    if (!IsPlanningJobCommand(decoded.kind))
      return engine_elements::HostRefusal("execution_command_invalid",
                                          "not a pick/place planning request");
    const bool pick = decoded.kind == CommandKind::kPlanPick;
    const auto &sequence_id =
        pick ? decoded.pick_planning->sequence_id : decoded.place_planning->sequence_id;
    const auto &approach = pick ? decoded.pick_planning->approach_operation
                                : decoded.place_planning->approach_operation;
    // Admitted as today's job (F9, cancel and release work on it), planned
    // here on the planner pool instead of the single submission lane: two
    // jobs never wait for each other (contract §2, "Pool").
    auto admitted = surface_.planning_jobs_.Accept(sequence_id, pick, approach.program_run_id);
    if (!admitted.ok()) return Refusal(admitted.error());
    accepted({{"planning_job", PlanningJobValue(admitted.value().job)}});
    decoded.planning_job_ticket = admitted.value().ticket;
    surface_.RunPlanningJob(decoded, stop);
    const auto job = surface_.planning_jobs_.Read(sequence_id);
    if (!job.ok()) return Refusal(job.error());
    return CanonicalValue::Object{{"planning_job", PlanningJobValue(job.value())}};
  } catch (const std::exception &error) {
    return Refusal(ExecutionCommandExceptionError(error));
  } catch (...) {
    return engine_elements::HostRefusal("internal_error", "the planning job failed");
  }
}

Answer ExecutionCommandSurface::EngineHostPort::OpenRun(
    const std::uint64_t program_run_id, const CanonicalValue::Object &members,
    engine_routing::RunCapacities &capacities) noexcept {
  try {
    const auto text = engine_elements::TodayCommandText("register_program_capture", members);
    if (!text)
      return engine_elements::HostRefusal("execution_command_invalid",
                                          "the engine request's members repeat the envelope");
    const auto decoded = DecodeCommand(*text);
    if (decoded.kind != CommandKind::kRegisterProgramCapture || !decoded.program_capture)
      return engine_elements::HostRefusal("execution_command_invalid",
                                          "open_run carries no Program run capture");
    // The capture resolves against the product: the composition by try_lock
    // (S1.5 item 6), never waiting for an Apply on the link thread.
    std::shared_lock composition_lock(surface_.composition_access_.mutex, std::try_to_lock);
    if (!composition_lock.owns_lock()) return Busy();
    auto *product = surface_.composition_access_.product();
    if (product == nullptr) return engine_elements::AnswerOf(surface_.OwnerNotReadyResponse(decoded));
    const auto capture =
        product->target_resolver
            ? product->target_resolver->ResolveProgramCapture(*decoded.program_capture)
            : detail::ResolveSealedProgramCapture(*decoded.program_capture, product->program,
                                                  product->program_binding, *product->bundle);
    if (!capture.ok()) return Refusal(capture.error());
    if (capture.value().program_run_id.value() != program_run_id || !capture.value().table)
      return engine_elements::HostRefusal(
          "execution_command_invalid", "open_run's capture names another run",
          {{"program_run_id", CanonicalValue(static_cast<double>(program_run_id))}});
    auto *owner = surface_.composition_access_.current != nullptr
                      ? surface_.composition_access_.current->active_addressed_kernel()
                      : &surface_.StableKernel();
    const auto registered = owner->register_program_run_capture(capture.value());
    if (!registered.ok()) return Refusal(registered.error());
    // TODO(S2.3): Program v5's look-ahead and triggers in the capture.
    capacities = engine_routing::SizeRunCapacities(*capture.value().table, {});
    {
      std::lock_guard lock(runs_mutex_);
      run_captures_[program_run_id] =
          RunCapture{capture.value().binding, capture.value().claim_generation.value(),
                     capture.value().program_binding_id.value()};
    }
    return CanonicalValue::Object{
        {"claim_generation",
         CanonicalValue(static_cast<double>(capture.value().claim_generation.value()))},
        {"program_run_id", CanonicalValue(static_cast<double>(program_run_id))}};
  } catch (const std::exception &error) {
    return Refusal(ExecutionCommandExceptionError(error));
  } catch (...) {
    return engine_elements::HostRefusal("internal_error", "open_run failed");
  }
}

std::optional<LinkError> ExecutionCommandSurface::EngineHostPort::CloseRunGate() noexcept {
  std::shared_lock composition_lock(surface_.composition_access_.mutex, std::try_to_lock);
  if (!composition_lock.owns_lock()) return Busy();
  return std::nullopt;
}

Answer ExecutionCommandSurface::EngineHostPort::RegisterRuleWatch(
    const std::uint64_t program_run_id, const std::string_view rule_id,
    const std::string_view expected_state, const bool not_equal, const bool edge) noexcept {
  try {
    core::IoRuleStateWatchRequestDTO request{core::ProgramRunNumber(program_run_id),
                                             core::InterruptPolicyId(std::string(rule_id))};
    // `unknown`: a value that is no rule state. No known state equals it,
    // so `==` never matches and `!=` matches every known state.
    request.expected = expected_state == "inactive" ? core::IoGlobalRuleState::kInactive
                       : expected_state == "clear"  ? core::IoGlobalRuleState::kClear
                       : expected_state == "tripped" ? core::IoGlobalRuleState::kTripped
                                                     : core::IoGlobalRuleState::kUnknown;
    request.trigger = edge ? core::IoWatchTrigger::kEdge : core::IoWatchTrigger::kLevel;
    request.not_equal = not_equal;
    const auto watch = surface_.StableKernel().register_rule_state_watch(request);
    if (!watch.ok()) return Refusal(watch.error());
    return CanonicalValue::Object{{"watch_id", CanonicalValue(static_cast<double>(watch.value()))}};
  } catch (const std::exception &error) {
    return Refusal(ExecutionCommandExceptionError(error));
  } catch (...) {
    return engine_elements::HostRefusal("internal_error", "the rule-state watch failed");
  }
}

void ExecutionCommandSurface::EngineHostPort::ReleaseRuleWatch(const std::uint64_t watch_id) noexcept {
  try {
    surface_.StableKernel().release_rule_state_watch(watch_id);
  } catch (...) {
  }
}

void ExecutionCommandSurface::EngineHostPort::ReleaseRunRuleWatches(
    const std::uint64_t program_run_id) noexcept {
  try {
    surface_.StableKernel().release_run_rule_state_watches(core::ProgramRunNumber(program_run_id));
  } catch (...) {
  }
  std::lock_guard lock(runs_mutex_);
  run_captures_.erase(program_run_id);
}

engine_facts::WatchRead ExecutionCommandSurface::EngineHostPort::RuleWatchReader(
    const std::uint64_t watch_id) {
  return [this, watch_id]() -> std::optional<CanonicalValue::Object> {
    const auto read = surface_.StableKernel().read_rule_state_watch(watch_id);
    if (read.state != core::IoWatchState::kMatched || !read.matched) return std::nullopt;
    return CanonicalValue::Object{
        {"matched", CanonicalValue(CanonicalValue::Object{
                        {"at_ns", content_identity::nonnegative_int64_value(read.matched->changed_at_ns)},
                        {"rule_id", CanonicalValue(read.matched->rule_id.value())},
                        {"sequence", CanonicalValue(static_cast<double>(read.matched->sequence))},
                        {"state", CanonicalValue(std::string(RuleStateName(read.matched->state)))}})}};
  };
}

engine_facts::WatchRead ExecutionCommandSurface::EngineHostPort::IoWatchReader(
    const CanonicalValue &registration) {
  return [this, registration]() -> std::optional<CanonicalValue::Object> {
    auto answer = Run("read_io_watch", {{"attribution", Attribution()}, {"registration", registration}},
                      Lane::kStableKernel, {});
    const auto *value = std::get_if<CanonicalValue::Object>(&answer);
    if (value == nullptr) return std::nullopt;
    for (const auto &[name, member] : *value) {
      if (name != "result" || !member.is_object()) continue;
      const auto *state = member.find_object_member("state");
      if (state == nullptr || !state->is_string() || state->as_string() != "matched")
        return std::nullopt;
      CanonicalValue::Object met;
      for (const auto &[key, field] : member.as_object())
        if (key == "matched_sample" || key == "observation") met.emplace_back(key, field);
      return met;
    }
    return std::nullopt;
  };
}

engine_facts::ReadyProbe ExecutionCommandSurface::EngineHostPort::ValueSourceProbe(
    const std::uint64_t program_run_id, const CanonicalValue::Object &members) {
  // O20: ready when every reason a baseline frame is refused
  // `bb_source_not_ready` has ended: the host's NamedApply is no longer
  // pending, cycle readiness is open and the frame's cycle is observed.
  // Memory only (the composition by try_lock, the cell admission owner's
  // short section); evaluated by the facts publisher at each cut, which the
  // change signal raised by each of these changes wakes.
  std::optional<std::uint64_t> cycle_generation;
  try {
    if (const auto text = engine_elements::TodayCommandText("publish_program_bbkeys", members)) {
      const auto decoded = DecodeCommand(*text);
      if (decoded.blackboard_publication)
        cycle_generation = decoded.blackboard_publication->scope.cycle_generation;
    }
  } catch (...) {
  }
  return [this, program_run_id, cycle_generation]() -> std::optional<CanonicalValue::Object> {
    if (!cycle_generation) return std::nullopt;
    const auto &pending = surface_.composition_access_.program_blackboard_apply_pending;
    if (pending) {
      const auto apply_pending = pending();
      if (!apply_pending.has_value() || *apply_pending) return std::nullopt;
    }
    if (!surface_.StableKernel().program_blackboard_source_ready(*cycle_generation))
      return std::nullopt;
    return CanonicalValue::Object{
        {"program_run_id", CanonicalValue(static_cast<double>(program_run_id))}};
  };
}

std::optional<ExecutionCommandSurface::EngineHostPort::RunCapture>
ExecutionCommandSurface::EngineHostPort::FindRun(const std::uint64_t run) {
  std::lock_guard lock(runs_mutex_);
  const auto found = run_captures_.find(run);
  if (found == run_captures_.end()) return std::nullopt;
  return found->second;
}

std::optional<CanonicalValue> ExecutionCommandSurface::EngineHostPort::GripperDescriptor(
    const CanonicalValue &component, const CanonicalValue &target) {
  // The target's descriptor in the `targets` reply the runner reads today
  // (production_ports.py:1713-1795).
  std::shared_lock composition_lock(surface_.composition_access_.mutex);
  auto *current = surface_.composition_access_.current;
  if (current == nullptr) return std::nullopt;
  const auto reply = surface_.TargetsResponse(*current, current->projection_revision);
  const auto *targets = reply.find_object_member("targets");
  const auto *components =
      targets && targets->is_object() ? targets->find_object_member("components") : nullptr;
  if (components == nullptr || !components->is_array()) return std::nullopt;
  for (const auto &row : components->as_array()) {
    const auto *id = row.is_object() ? row.find_object_member("controllable_component_id") : nullptr;
    if (id == nullptr || *id != component) continue;
    const auto *rows = row.find_object_member("targets");
    if (rows == nullptr || !rows->is_array()) continue;
    for (const auto &candidate : rows->as_array()) {
      const auto *command_target =
          candidate.is_object() ? candidate.find_object_member("command_target_id") : nullptr;
      const auto *capability =
          candidate.is_object() ? candidate.find_object_member("operation_capability_id") : nullptr;
      if (command_target == nullptr || *command_target != target || capability == nullptr ||
          !capability->is_string() || capability->as_string() != "tool.gripper.command")
        continue;
      const auto *command = candidate.find_object_member("command");
      const auto *descriptor =
          command && command->is_object() ? command->find_object_member("target_descriptor") : nullptr;
      if (descriptor == nullptr || !descriptor->is_object()) return std::nullopt;
      return *descriptor;
    }
  }
  return std::nullopt;
}

bool ExecutionCommandSurface::EngineHostPort::GraspRequired(const CanonicalValue &component,
                                                            const CanonicalValue &target) {
  const auto descriptor = GripperDescriptor(component, target);
  const auto *policy = descriptor ? descriptor->find_object_member("grasp_confirmation") : nullptr;
  return policy != nullptr && policy->is_string() && policy->as_string() == "required";
}

namespace {
/// A named preset's master position (`open` or `closed`) in a descriptor, as
/// production_ports.py's `_named_gripper_position`.
std::optional<double> NamedPreset(const CanonicalValue &descriptor, const char *name) {
  const auto *reference =
      descriptor.find_object_member(std::string(name) + "_state_ref");
  const auto *presets = descriptor.find_object_member("named_presets");
  if (reference == nullptr || !reference->is_string() || presets == nullptr ||
      !presets->is_array())
    return std::nullopt;
  for (const auto &row : presets->as_array()) {
    const auto *preset_name = row.is_object() ? row.find_object_member("name") : nullptr;
    const auto *position = row.is_object() ? row.find_object_member("master_position") : nullptr;
    if (preset_name != nullptr && *preset_name == *reference && position != nullptr &&
        position->is_number())
      return position->as_number();
  }
  return std::nullopt;
}

/// The first member `name` in `value` or its nested objects.
const CanonicalValue *FindNested(const CanonicalValue &value, std::string_view name) {
  if (!value.is_object()) return nullptr;
  for (const auto &[key, member] : value.as_object()) {
    if (key == name) return &member;
    if (const auto *found = FindNested(member, name)) return found;
  }
  return nullptr;
}
}  // namespace

std::optional<CanonicalValue::Object> ExecutionCommandSurface::EngineHostPort::ServoGraspCheck(
    const CanonicalValue::Object &submit_members) noexcept {
  try {
    const auto text = engine_elements::TodayCommandText("submit", submit_members);
    if (!text) return std::nullopt;
    const auto decoded = DecodeCommand(*text);
    if (!decoded.operation || decoded.operation->participants.size() != 1U) return std::nullopt;
    const auto &participant = decoded.operation->participants.front();
    const auto *command = std::get_if<core::CapabilityCommandIntentDTO>(&participant.payload);
    if (command == nullptr) return std::nullopt;
    const CanonicalValue component(participant.target.component_id.value());
    const CanonicalValue target(participant.target.command_target_id.value());
    const auto descriptor = GripperDescriptor(component, target);
    if (!descriptor) return std::nullopt;
    const auto *policy = descriptor->find_object_member("grasp_confirmation");
    const auto *actuation = descriptor->find_object_member("actuation_kind");
    if (policy == nullptr || !policy->is_string() || policy->as_string() != "required" ||
        (actuation != nullptr && actuation->is_string() && actuation->as_string() == "pneumatic"))
      return std::nullopt;
    // Today's Open/Close split: nearer to the open preset is an Open (no check).
    const auto opened = NamedPreset(*descriptor, "open");
    const auto closed = NamedPreset(*descriptor, "closed");
    if (!opened || !closed) return std::nullopt;
    const auto &position = command->command_value.position;
    const double wanted = std::holds_alternative<core::AngularPositionDTO>(position)
                              ? std::get<core::AngularPositionDTO>(position).value_rad
                              : std::get<core::LinearPositionDTO>(position).value_m;
    if (std::abs(wanted - *opened) < std::abs(wanted - *closed)) return std::nullopt;
    return CanonicalValue::Object{
        {"command_target_id", target},
        {"component_id", component},
        {"program_binding_id", CanonicalValue(decoded.operation->program_binding_id.value())}};
  } catch (...) {
    return std::nullopt;
  }
}

Answer ExecutionCommandSurface::EngineHostPort::ReadServoGrasp(
    const CanonicalValue::Object &check) noexcept {
  try {
    std::string binding, component, target;
    for (const auto &[name, value] : check) {
      if (!value.is_string()) continue;
      if (name == "program_binding_id") binding = value.as_string();
      if (name == "component_id") component = value.as_string();
      if (name == "command_target_id") target = value.as_string();
    }
    // Today's `gripper.check_status` read: the status's stall-window
    // evidence of this command (`grasp_confirmed`).
    const TargetObservationQuery query{
        core::ProgramBindingId(binding),
        core::ProgramTargetReferenceDTO{core::ControllableComponentId(component),
                                        core::CommandTargetId(target)},
        std::nullopt, std::nullopt};
    std::shared_lock composition_lock(surface_.composition_access_.mutex);
    auto *current = surface_.composition_access_.current;
    if (current == nullptr)
      return CanonicalValue::Object{{"confirmed", CanonicalValue(false)}};
    const auto response = surface_.QueryTargetResponse(query, *current);
    const auto *ok = response.find_object_member("ok");
    const auto *confirmed = FindNested(response, "grasp_confirmed");
    return CanonicalValue::Object{
        {"confirmed", CanonicalValue(ok != nullptr && ok->is_bool() && ok->as_bool() &&
                                     confirmed != nullptr && confirmed->is_bool() &&
                                     confirmed->as_bool())}};
  } catch (const std::exception &error) {
    return Refusal(ExecutionCommandExceptionError(error));
  } catch (...) {
    return engine_elements::HostRefusal("internal_error", "the grasp evidence read failed");
  }
}

std::variant<engine_elements::PneumaticPlan, LinkError>
ExecutionCommandSurface::EngineHostPort::ResolvePneumatic(
    const std::uint64_t program_run_id, const CanonicalValue::Object &members) noexcept {
  try {
    const auto refuse = [](std::string message) {
      return engine_elements::HostRefusal("pneumatic_route_unavailable", std::move(message));
    };
    const auto run = FindRun(program_run_id);
    if (!run || run->binding == nullptr) return refuse("the run has no registered capture on this host");
    const auto &binding = run->binding;
    const CanonicalValue *target = nullptr;
    const CanonicalValue *required = nullptr;
    std::string position;
    for (const auto &[name, value] : members) {
      if (name == "target") target = &value;
      if (name == "required_inputs") required = &value;
      if (name == "position" && value.is_string()) position = value.as_string();
    }
    const auto *component = target && target->is_object() ? target->find_object_member("component_id") : nullptr;
    const auto *command_target =
        target && target->is_object() ? target->find_object_member("command_target_id") : nullptr;
    if (component == nullptr || command_target == nullptr || !component->is_string() ||
        !command_target->is_string())
      return refuse("gripper_command names no target");
    const auto row = std::find_if(
        binding->target_bindings.begin(), binding->target_bindings.end(), [&](const auto &bound) {
          return bound.target.component_id.value() == component->as_string() &&
                 bound.target.command_target_id.value() == command_target->as_string();
        });
    if (row == binding->target_bindings.end() || !row->pneumatic_io)
      return refuse("the target has no captured pneumatic route");
    const bool open = position == "open";
    engine_elements::PneumaticPlan plan;
    // Today's order (production_ports.py:5444-5456): by value, then signal.
    std::vector<std::tuple<bool, std::string, std::string>> order;
    for (const auto &output : row->pneumatic_io->outputs) {
      const bool level = open ? output.open_value : output.close_value;
      order.emplace_back(level, output.signal.component_id.value(), output.signal.signal_name);
    }
    std::sort(order.begin(), order.end());
    for (const auto &[level, device, name] : order) {
      plan.valves.push_back(engine_elements::PneumaticValve{
          CanonicalValue(CanonicalValue::Object{{"component_id", CanonicalValue(device)},
                                                {"signal_name", CanonicalValue(name)}}),
          device, level});
    }
    const auto declared = [&](const std::string &input) -> const core::ProgramPneumaticInputBindingDTO * {
      for (const auto &row_input : row->pneumatic_io->inputs)
        if (row_input.input == input) return &row_input;
      return nullptr;
    };
    if (required != nullptr) {
      if (!required->is_array()) return refuse("required_inputs is not a list");
      for (const auto &item : required->as_array()) {
        const auto *input = item.is_object() ? item.find_object_member("input") : nullptr;
        const auto *value = item.is_object() ? item.find_object_member("value") : nullptr;
        const auto *row_input =
            input && input->is_string() ? declared(input->as_string()) : nullptr;
        if (row_input == nullptr || value == nullptr || !value->is_bool())
          return refuse("a required input is not declared in the pneumatic route");
        plan.inputs.push_back(
            engine_elements::PneumaticInput{SignalValue(row_input->signal), value->as_bool()});
      }
    }
    // A Close's grasp evidence (a `required` policy): its mapped
    // `workpiece_grasped` input (production_ports.py:1907-1916).
    if (!open) {
      if (const auto *grasped = declared("workpiece_grasped"); grasped && GraspRequired(*component, *command_target))
        plan.grasp_evidence = engine_elements::PneumaticInput{SignalValue(grasped->signal), true};
    }
    return plan;
  } catch (const std::exception &error) {
    return Refusal(ExecutionCommandExceptionError(error));
  } catch (...) {
    return engine_elements::HostRefusal("internal_error", "the pneumatic route failed");
  }
}

Answer ExecutionCommandSurface::EngineHostPort::WriteValve(
    const std::uint64_t, const engine_link::NodeAddress &,
    const engine_elements::PneumaticValve &valve) noexcept {
  // One Program write on the one write path (`set_io_output`, origin
  // program): admitted when it starts, completes with the device's result.
  auto answer = Run("set_io_output",
                    {{"request", CanonicalValue(CanonicalValue::Object{
                                     {"origin", CanonicalValue("program")},
                                     {"signal_id", CanonicalValue(SignalId(valve.signal))},
                                     {"value", CanonicalValue(valve.value)}})}},
                    Lane::kStableKernel, {});
  auto *value = std::get_if<CanonicalValue::Object>(&answer);
  if (value == nullptr) return answer;
  for (auto &[name, member] : *value)
    if (name == "result" && member.is_object()) return member.as_object();
  return engine_elements::HostRefusal("execution_command_invalid", "the write reply has no result");
}

void ExecutionCommandSurface::EngineHostPort::WaitForChange(std::uint64_t &seen,
                                                            const std::stop_token cancel) {
  seen = core::execution_event_change_signal().WaitAfter(seen, cancel);
}

Answer ExecutionCommandSurface::EngineHostPort::AwaitInput(
    const std::uint64_t program_run_id, const engine_link::NodeAddress &node,
    const engine_elements::PneumaticInput &input, const std::stop_token cancel) noexcept {
  try {
    const auto run = FindRun(program_run_id);
    if (!run)
      return engine_elements::HostRefusal("pneumatic_route_unavailable",
                                          "the run has no registered capture on this host");
    // A level watch at the source (the runner's way today); kept until met.
    auto registered = Run(
        "register_io_watch",
        {{"attribution", Attribution()},
         {"request",
          CanonicalValue(CanonicalValue::Object{
              {"claim_generation", CanonicalValue(static_cast<double>(run->claim_generation))},
              {"condition", CanonicalValue(CanonicalValue::Object{
                                {"expected_value", CanonicalValue(input.expected)},
                                {"kind", CanonicalValue("level")}})},
              {"node_attempt_id", CanonicalValue(static_cast<double>(node.node_attempt_id))},
              {"node_instance_id", CanonicalValue(node.node_instance_id)},
              {"program_binding_id", CanonicalValue(run->program_binding_id)},
              {"program_run_id", CanonicalValue(static_cast<double>(program_run_id))},
              {"schema_version", CanonicalValue("manyforge.io_watch_request.v4")},
              {"signal", input.signal},
              {"trigger", CanonicalValue("level")}})}},
        Lane::kStableKernel, {});
    auto *value = std::get_if<CanonicalValue::Object>(&registered);
    if (value == nullptr) return registered;
    CanonicalValue registration;
    for (const auto &[name, member] : *value)
      if (name == "registration") registration = member;
    const auto read = IoWatchReader(registration);
    std::uint64_t seen = core::execution_event_change_signal().Generation();
    bool met = false;
    while (true) {
      if (read()) {
        met = true;
        break;
      }
      if (cancel.stop_requested()) break;
      WaitForChange(seen, cancel);
    }
    static_cast<void>(Run("release_io_watch",
                          {{"attribution", Attribution()}, {"registration", registration}},
                          Lane::kStableKernel, {}));
    return CanonicalValue::Object{{"met", CanonicalValue(met)}};
  } catch (const std::exception &error) {
    return Refusal(ExecutionCommandExceptionError(error));
  } catch (...) {
    return engine_elements::HostRefusal("internal_error", "the input wait failed");
  }
}

Answer ExecutionCommandSurface::EngineHostPort::ReadInput(
    const std::uint64_t program_run_id, const engine_link::NodeAddress &node,
    const engine_elements::PneumaticInput &input) noexcept {
  // The evidence from the latest fresh sample: a level watch for the expected
  // value, read once and released (a not-fresh signal is no evidence).
  std::stop_source already;
  already.request_stop();
  auto answer = AwaitInput(program_run_id, node, input, already.get_token());
  auto *value = std::get_if<CanonicalValue::Object>(&answer);
  if (value == nullptr) return answer;
  bool met = false;
  for (const auto &[name, member] : *value)
    if (name == "met" && member.is_bool()) met = member.as_bool();
  return CanonicalValue::Object{{"value", CanonicalValue(met ? input.expected : !input.expected)}};
}

Answer ExecutionCommandSurface::EngineHostPort::RecordLogicalPosition(
    const CanonicalValue::Object &logical_operation, const std::stop_token cancel) noexcept {
  try {
    auto accepted = Run("submit", logical_operation, Lane::kPlanning, {});
    auto *value = std::get_if<CanonicalValue::Object>(&accepted);
    if (value == nullptr) return accepted;
    std::optional<std::uint64_t> operation_id;
    for (const auto &[name, member] : *value) {
      if (name != "accepted" || !member.is_object()) continue;
      if (const auto *id = member.find_object_member("operation_id"); id && id->is_number())
        operation_id = static_cast<std::uint64_t>(id->as_number());
    }
    if (!operation_id)
      return engine_elements::HostRefusal("execution_command_invalid",
                                          "the logical command names no operation");
    // It completes by itself (no motion): only the host's teardown (`stop`)
    // ends the wait, with an unknown outcome.
    std::uint64_t seen = core::execution_event_change_signal().Generation();
    while (true) {
      if (auto end = MotionEnd(*operation_id)) {
        CanonicalValue::Object result{{"operation_id", CanonicalValue(static_cast<double>(*operation_id))}};
        // The end's operation (state, exact revision, participants) and its
        // typed cause: the element decides the settlement from them.
        for (auto &[name, member] : *end)
          if (name == "outcome" || name == "operation" || name == "terminal_error")
            result.emplace_back(name, member);
        return result;
      }
      if (cancel.stop_requested())
        return CanonicalValue::Object{{"operation_id", CanonicalValue(static_cast<double>(*operation_id))},
                                      {"outcome", CanonicalValue("unknown")}};
      WaitForChange(seen, cancel);
    }
  } catch (const std::exception &error) {
    return Refusal(ExecutionCommandExceptionError(error));
  } catch (...) {
    return engine_elements::HostRefusal("internal_error", "the logical position failed");
  }
}

bool ExecutionCommandSurface::EngineHostPort::Dwell(const std::chrono::nanoseconds dwell,
                                                    const std::stop_token cancel) noexcept {
  // The Program's declared dwell (D22): a wait that only time or the cancel
  // ends; nothing is held.
  std::mutex mutex;
  std::condition_variable_any ended;
  std::unique_lock lock(mutex);
  static_cast<void>(ended.wait_for(lock, cancel, dwell, [] { return false; }));
  return !cancel.stop_requested();
}

Answer ExecutionCommandSurface::EngineHostPort::Simulate(const std::string_view command,
                                                         const CanonicalValue::Object &members,
                                                         const std::stop_token cancel) noexcept {
  // OD-427: the Scenario's simulator component's clients, made when the
  // Scenario was applied; the composition lock only to take them, never
  // across the call.
  std::shared_ptr<ISimulationRequests> requests;
  try {
    std::shared_lock composition_lock(surface_.composition_access_.mutex);
    if (const auto *current = surface_.composition_access_.current) {
      requests = current->simulation_requests;
      for (const auto &peer : current->participant_compositions)
        if (!requests) requests = peer->simulation_requests;
    }
  } catch (...) {
    return engine_elements::HostRefusal("internal_error", "the simulator element failed",
                                        {{"element", CanonicalValue("simulator")}});
  }
  return engine_elements::ServeSimulationRequest(requests.get(), command, members, cancel);
}

}  // namespace manyforge::roboplan_backend::host_detail
