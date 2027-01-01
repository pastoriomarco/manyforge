// The execution host's port for the engine's element tables (S1.7 (b)):
// today's commands run as their sockets run them, from their typed body
// tables (the exec sockets' one decoder, OD-470 (b)), and the memory reads
// the tables need (execution_host_engine_elements.hpp).
//
// Rules (AGENTS.md): at once (the link thread) only stable-Kernel work or the
// composition by try_lock; a pool or line worker may wait for the
// composition's shared lock (the deferred lanes' way). No lock is held across
// a wait: the input waits and the logical-position wait take the Kernel's
// change signal with nothing held. Every failure is a typed refusal (an
// ErrorDTO; a Kernel error passes through unchanged); nothing here throws to
// its caller.

#include "cell_admission_command_codec.hpp"
#include "execution_host_responses.hpp"
#include "execution_host_surface.hpp"
#include "execution_host_simulation_requests.hpp"
#include "execution_host_typed_values.hpp"
#include "host_component_runtime.hpp"
#include "host_io_signal_runtime.hpp"
#include "sealed_program_execution_capture.hpp"

#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/request_key.hpp>
#include <manyforge_core/types/observed_set.hpp>
#include <manyforge_deployment/io_signal_catalog.hpp>
#include <manyforge_link_schema/execution_command_generated.h>
#include <manyforge_link_schema/execution_reply_generated.h>
#if defined(MANYFORGE_ROS2_CONTROL_EXECUTION_HOST)
#include <manyforge_ros2_control_execution/ros2_gripper_command_backend.hpp>
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <span>
#include <tuple>

namespace manyforge::roboplan_backend::host_detail {
namespace {

using engine_elements::Lane;
using flatbuffers::FlatBufferBuilder;
using flatbuffers::Offset;

/// The refusal of a command sent while an Apply holds the execution
/// composition: the same condition the ordinary command lane reports.
[[nodiscard]] core::ErrorDTO Busy() {
  return core::MakeError("apply_in_progress");
}

/// The bodies of the commands the port builds itself (a motion's Stop, a
/// valve write, an input's watch and read, `open_run`'s capture): cold,
/// request sized, one per thread and reused.
[[nodiscard]] FlatBufferBuilder &CommandBuilder() {
  thread_local FlatBufferBuilder builder(1024U);
  builder.Clear();
  return builder;
}

/// The replies of those commands, read back here (one per thread, reused).
[[nodiscard]] FlatBufferBuilder &ReplyBuilder() {
  thread_local FlatBufferBuilder builder(1024U);
  builder.Clear();
  return builder;
}

/// The table `T` of a command body just written into `fbb`.
template <class T>
[[nodiscard]] const void *Body(FlatBufferBuilder &fbb, const Offset<T> offset) {
  return flatbuffers::GetTemporaryPointer<T>(fbb, offset);
}

/// The reply table `T` a handler wrote into `fbb`.
template <class T>
[[nodiscard]] const T *ReplyTable(FlatBufferBuilder &fbb, const ReplyValue &value) {
  return flatbuffers::GetTemporaryPointer<T>(fbb, Offset<T>(value.value.o));
}

/// The engine's internal attribution (contract §1).
[[nodiscard]] Offset<link::RequestAttribution> InternalAttribution(FlatBufferBuilder &fbb) {
  return link::CreateRequestAttribution(fbb, link::AttributionAssurance::unverified, 0,
                                        link::AttributionTransport::internal);
}

[[nodiscard]] Offset<link::SignalReference> WriteSignal(FlatBufferBuilder &fbb,
                                                        const engine_elements::SignalKey &signal) {
  const auto component = fbb.CreateString(signal.component_id);
  const auto name = fbb.CreateString(signal.signal_name);
  return link::CreateSignalReference(fbb, component, name);
}

[[nodiscard]] engine_elements::SignalKey SignalKeyOf(const core::ProgramSignalReferenceDTO &signal) {
  return engine_elements::SignalKey{signal.component_id.value(), signal.signal_name};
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

/// A registered I/O watch's match, read at its source in memory (no command
/// round trip): its result once matched, else nullopt. A met watch stays met
/// until it is released.
[[nodiscard]] std::optional<core::IoWatchResultDTO> IoWatchMatch(core::ResourceAddressedExecutionKernel &kernel,
                                                                 const core::IoWatchRegistrationDTO &registration) {
  auto observed = kernel.ReadProgramIoWatch(registration);
  if (!observed.ok() || observed.value().state != core::IoWatchState::kMatched) return std::nullopt;
  return std::move(observed.value());
}

/// A named preset's master position in a gripper descriptor (`reference`:
/// its `open_state_ref` or `closed_state_ref`), as production_ports.py's
/// `_named_gripper_position`.
[[nodiscard]] std::optional<double> NamedPreset(const link::ManualControlGripperDescriptor &descriptor,
                                                const flatbuffers::String *reference) {
  if (reference == nullptr) return std::nullopt;
  for (const auto *row : *descriptor.named_presets())
    if (row->name()->string_view() == reference->string_view()) return row->master_position();
  return std::nullopt;
}

/// OD-470 (t): the engine's operation-scoped Stop, Reset and recovery name
/// their operation by a query (`query_operation`), resolved here from the
/// Kernel's stable state, never behind the composition lock: the target is
/// one the run's capture (held by the Kernel since `open_run`) declares, and
/// the operation is that target's one resident operation of the run
/// (ResidentOperationReply). Codes as QueryOperationResponse's.
[[nodiscard]] ReplyOutcome StableQueryOperation(const ProgramOperationQuery &query,
                                                const core::ResourceAddressedExecutionKernel &kernel,
                                                FlatBufferBuilder &fbb) {
  const auto *sources =
      detail::SealedProgramRunSourcesOf(kernel.program_run_resolution_context(query.program_run_id));
  if (sources == nullptr || !sources->binding ||
      sources->binding->program_binding_id() != query.program_binding_id)
    return RefuseKernel(core::MakeError("execution_operation_target_unavailable",
                                        core::ErrorReason::program_binding_not_exact));
  const auto &targets = sources->binding->value().target_bindings;
  if (std::none_of(targets.begin(), targets.end(), [&](const auto &row) { return row.target == query.target; }))
    return RefuseKernel(core::MakeError("execution_operation_target_unavailable",
                                        core::ErrorReason::target_not_declared));
  return ResidentOperationReply(query, kernel, fbb);
}

}  // namespace

// ---------------------------------------------------------------------------
// Today's commands for the engine

ReplyOutcome ExecutionCommandSurface::RuleEffectResponse(const Command &command, FlatBufferBuilder &fbb) {
  // Program node effects on core-held state; never a fault.
  auto &owner = StableKernel();
  const auto result = command.kind == CommandKind::kSetRuleActive
                          ? owner.set_rule_active(*command.rule_id, command.rule_active)
                      : command.kind == CommandKind::kResetRuleActivation
                          ? owner.reset_rule_activation()
                          : owner.clear_outside_change(*command.outside_change_output);
  if (!result.ok()) return RefuseKernel(result.error());
  if (command.kind == CommandKind::kSetRuleActive)
    return Ok(link::Reply::set_rule_active, link::CreateSetRuleActiveReply(fbb));
  if (command.kind == CommandKind::kResetRuleActivation)
    return Ok(link::Reply::reset_rule_activation, link::CreateResetRuleActivationReply(fbb));
  return Ok(link::Reply::clear_outside_change, link::CreateClearOutsideChangeReply(fbb));
}

ReplyOutcome ExecutionCommandSurface::EngineResponse(const Command &command, const engine_elements::Lane lane,
                                                     const std::stop_token stop, FlatBufferBuilder &fbb) {
  // As the ordinary socket and the urgent links: a Stop and a reset-position move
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
      // The urgent links' way: the stable Kernel, never the composition.
      return ExecuteStop(command, StableKernel(), fbb);
    case CommandKind::kSetRuleActive:
    case CommandKind::kResetRuleActivation:
    case CommandKind::kClearOutsideChange:
      return RuleEffectResponse(command, fbb);
    case CommandKind::kSetIoOutput:
      return SetIoOutputResponse(command, StableKernel(), stop, fbb);
    case CommandKind::kSetIoOutputs:
      return SetIoOutputsResponse(command, StableKernel(), stop, fbb);
    case CommandKind::kPublishProgramBlackboard:
      return ProgramBlackboardResponse(*command.blackboard_publication, StableKernel(), fbb);
    case CommandKind::kRegisterIoWatch:
    case CommandKind::kReadIoWatch:
    case CommandKind::kReleaseIoWatch:
      return IoWatchResponse(command, StableKernel(), fbb);
    case CommandKind::kReadPlanningJob:
    case CommandKind::kCancelPlanningJob:
    case CommandKind::kReleasePlanningJob:
      return PlanningJobResponse(command, fbb);
    case CommandKind::kQueryOperation:
      return StableQueryOperation(*command.operation_query, StableKernel(), fbb);
    default:
      break;
  }
  std::optional<ReplyOutcome> response;
  if (lane == engine_elements::Lane::kPlanning) {
    // A pool or line worker: the deferred lanes' way (the scene latch first,
    // outside the composition lock, OD-420 (A)).
    response.emplace(DeferredResponse(command, stop, stop, fbb));
  } else {
    const ResetCapabilityMarkAfterUnlock reset_mark{command.kind == CommandKind::kResetRobotPosition};
    // At once on the link thread: the composition only by try_lock.
    std::shared_lock composition_lock(composition_access_.mutex, std::try_to_lock);
    if (!composition_lock.owns_lock())
      return RefuseKernel(Busy());
    if (composition_access_.product() == nullptr) return OwnerNotReadyResponse(command);
    if (composition_access_.current == nullptr)
      return ExecuteLogicalProduct(command, *composition_access_.product(), fbb);
    response.emplace(Execute(command, *composition_access_.current, composition_access_.current->projection_revision,
                             std::stop_token{}, fbb));
  }
  if (command.kind == CommandKind::kReset && Accepted(*response)) {
    PreemptPlanning();
    planning_jobs_.Preempt(std::nullopt);
  }
  return std::move(*response);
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
            facts.PushActiveTcp(engine_facts::ActiveTcpRead{change.component_id.value(), change.entry,
                                                            change.registration_generation, change.sequence});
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
engine_facts::GripperStatusRead GripperStatusReadOf(
    const ros2_control_execution::Ros2GripperCommandBackend::GripperStatusChange &change) {
  const auto state = change.state == core::GripperCommandState::kExecuting   ? link::GripperCommandState::executing
                     : change.state == core::GripperCommandState::kCompleted ? link::GripperCommandState::completed
                     : change.state == core::GripperCommandState::kFailed    ? link::GripperCommandState::failed
                                                                              : link::GripperCommandState::idle;
  return engine_facts::GripperStatusRead{change.identity.component_id,
                                         change.gripper_id,
                                         change.identity.active_control_configuration_generation,
                                         change.identity.active_control_configuration_id,
                                         change.command_id,
                                         change.generation,
                                         change.grasp_confirmed,
                                         change.revision,
                                         change.identity.source_epoch,
                                         change.identity.source_id,
                                         change.identity.source_revision,
                                         state};
}
}  // namespace
#endif

std::optional<std::vector<engine_facts::GripperStatusRead>>
ExecutionCommandSurface::EngineFactGripperStatuses() const {
  std::vector<engine_facts::GripperStatusRead> rows;
#if defined(MANYFORGE_ROS2_CONTROL_EXECUTION_HOST)
  std::vector<std::shared_ptr<core::IGripperCommandBackend>> backends;
  {
    // Only to pin the backends; never behind an Apply.
    std::shared_lock composition_lock(composition_access_.mutex, std::try_to_lock);
    if (!composition_lock.owns_lock()) return std::nullopt;
    // Once per backend: the target views of a tool share theirs, and its
    // statuses hold every target's (OD-467 b).
    const auto pin = [&](const Composition &composition) {
      if (composition.gripper_runtime != nullptr)
        if (auto owner = composition.gripper_runtime->backend_owner();
            owner && std::none_of(backends.begin(), backends.end(), [&](const auto &pinned) {
              return pinned.get() == owner.get();
            }))
          backends.push_back(std::move(owner));
    };
    if (auto *current = composition_access_.current) {
      pin(*current);
      for (const auto &participant : current->participant_compositions) pin(*participant);
    }
  }
  for (const auto &backend : backends) {
    const auto *ros = dynamic_cast<const ros2_control_execution::Ros2GripperCommandBackend *>(backend.get());
    if (ros == nullptr) continue;
    for (const auto &status : ros->current_statuses()) rows.push_back(GripperStatusReadOf(status));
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
        for (const auto &change : changes) facts.PushGripperStatus(GripperStatusReadOf(change));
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
  engine_facts_.PushGraspLost(engine_facts::GraspLostRead{request.controllable_component_id.value(),
                                                          request.command_target_id.value(),
                                                          *request.scene_resource_id, *request.loss_event_id});
}

namespace {
engine_facts::IoAnomalyRead IoAnomalyReadOf(const std::string &component_id, const IoAnomalyCountersRead &counters) {
  return engine_facts::IoAnomalyRead{component_id, counters.output_overwritten, counters.wrong_io_seq_number,
                                     counters.output_externally_set};
}

core::IoAnomalyRowDTO IoAnomalyRuleRowOf(const std::string &component_id, const IoAnomalyCountersRead &counters) {
  return core::IoAnomalyRowDTO{core::ControllableComponentId(component_id), counters.output_overwritten,
                               counters.wrong_io_seq_number, counters.output_externally_set};
}

// The same change point feeds the rules' slots (`io_anomaly.<component>.<name>`
// in a rule condition): the value a rule reads is the one the Program's key
// mirrors, with no engine round trip. The service ignores a device no rule can
// read; a real failure is returned (the Kernel also keeps it for the rule
// evidence owner, which handles it as any rule fault).
[[nodiscard]] bool HandToRules(const std::atomic<core::ResourceAddressedExecutionKernel *> &kernel,
                               const std::span<const core::IoAnomalyRowDTO> rows) {
  auto *stable = kernel.load(std::memory_order_acquire);
  return stable == nullptr || stable->update_io_anomalies(rows).ok();
}
}  // namespace

void ExecutionCommandSurface::PushIoAnomalyCounters(const std::string &component_id, const bool force) const {
  if (!composition_access_.component_runtime) return;
  const auto counters = composition_access_.component_runtime->ReadIoAnomalyCounters(component_id);
  if (!counters) return;
  {
    std::lock_guard lock(io_anomaly_mutex_);
    const auto pushed = io_anomaly_pushed_.find(component_id);
    if (pushed != io_anomaly_pushed_.end() && pushed->second == *counters && !force) return;
  }
  const auto row = IoAnomalyRuleRowOf(component_id, *counters);
  const bool accepted =
      HandToRules(composition_access_.addressed_kernel, std::span<const core::IoAnomalyRowDTO>(&row, 1U));
  engine_facts_.PushIoAnomaly(IoAnomalyReadOf(component_id, *counters));
  // Only an accepted update is cached: a refused one is offered again at the
  // next change point (the facts publisher drops an unchanged repeat itself).
  if (accepted) {
    std::lock_guard lock(io_anomaly_mutex_);
    io_anomaly_pushed_.insert_or_assign(component_id, *counters);
  }
}

void ExecutionCommandSurface::PushAllIoAnomalyCounters() const {
  if (!composition_access_.component_runtime) return;
  const auto all = composition_access_.component_runtime->ReadAllIoAnomalyCounters();
  std::vector<core::IoAnomalyRowDTO> rows;
  rows.reserve(all.size());
  for (const auto &[component_id, counters] : all) rows.push_back(IoAnomalyRuleRowOf(component_id, counters));
  // Cached only when the rules' slots accepted the batch.
  if (HandToRules(composition_access_.addressed_kernel, rows)) {
    std::lock_guard lock(io_anomaly_mutex_);
    for (const auto &[component_id, counters] : all) io_anomaly_pushed_.insert_or_assign(component_id, counters);
  }
  for (const auto &[component_id, counters] : all)
    engine_facts_.PushIoAnomaly(IoAnomalyReadOf(component_id, counters));
}

// ---------------------------------------------------------------------------
// The port

ReplyOutcome ExecutionCommandSurface::EngineHostPort::Run(const link::Command type, const void *body,
                                                          const Lane lane, FlatBufferBuilder &builder,
                                                          const std::stop_token stop) noexcept {
  try {
    if (StopCommandDecoder::handles(type))
      return surface_.EngineResponse(ThreadStopReader().decoder.decode(type, body), lane, stop, builder);
    const auto command = DecodeCommand(type, body);
    if (command.kind == CommandKind::kCellAdmission) {
      // The stable cell Kernel, as on the ordinary socket (OD-470 (ak)).
      const auto &packet = *command.cell_admission;
      if (PreemptsPlanning(packet)) {
        surface_.PreemptPlanning();
        surface_.PreemptPlanningJobs(packet);
      }
      std::shared_ptr<core::IIoSignalService> retired;
      const auto result =
          component_manager::detail::DispatchKernelCellAdmissionRpc(surface_.StableKernel(), packet, &retired);
      if (auto runtime = std::dynamic_pointer_cast<HostIoSignalRuntime>(retired))
        runtime->RequestRuleEvidenceProcessing();
      return detail::CellAdmissionReply(builder, packet.command, result);
    }
    return surface_.EngineResponse(command, lane, stop, builder);
  } catch (const std::exception &error) {
    return Refuse(ExecutionCommandExceptionError(error));
  } catch (...) {
    return Refuse(core::MakeError("internal_error", core::ErrorReason::engine_request_failed));
  }
}

std::variant<core::PreparedJoinResult, core::ErrorDTO> ExecutionCommandSurface::EngineHostPort::PrepareTarget(
    const std::uint64_t run, const std::uint64_t id, const link::PrepareMembers &members,
    const std::optional<std::uint64_t> predecessor, const std::stop_token stop) noexcept {
  try {
    auto intent = DecodeOperation(*members.motion(), DecodeRequestAttribution(*members.attribution()));
    if (!intent.program_run_id || intent.program_run_id->value() != run)
      throw core::ProblemError("prepare.program_run_id", core::ProblemKind::invalid_value);
    intent.expected_scene_revision = DecodePreparationScene(*members.scene_revision());
    const auto prepared = surface_.StableKernel().prepare_motion(
        intent, id, predecessor ? std::optional{core::OperationNumber(*predecessor)} : std::nullopt,
        core::ProgramNodeInstanceId(members.node_instance_id()->str()), stop,
        members.blend() ? members.blend()->blend_zone_m() : 0.0,
        members.blend() && members.blend()->blend_recheck_goal());
    if (!prepared.ok()) return prepared.error();
    return prepared.value();
  } catch (const std::exception &error) {
    return ExecutionCommandExceptionError(error);
  }
}

std::optional<core::ErrorDTO> ExecutionCommandSurface::EngineHostPort::DiscardTargetPreparation(
    std::uint64_t, const std::uint64_t id, const std::string_view component, const std::string_view target) noexcept {
  surface_.StableKernel().discard_motion(core::ControllableComponentId(std::string(component)),
                                         core::CommandTargetId(std::string(target)), id);
  return std::nullopt;
}

std::optional<link::PreparationDiscardReason> ExecutionCommandSurface::EngineHostPort::ReadPreparationDiscard(
    const std::uint64_t run, const std::uint64_t id, const std::string_view component,
    const std::string_view target) noexcept {
  // OD-670: a Scene change does not discard a preparation; the runtime
  // collision check follows the latest Scene.
  const auto invalidation = surface_.StableKernel().preparation_invalidation(component, target, id);
  if (!invalidation) return std::nullopt;
  static_cast<void>(DiscardTargetPreparation(run, id, component, target));
  return *invalidation == core::SpeculativePreparationInvalidation::kStopped
             ? link::PreparationDiscardReason::stopped
             : link::PreparationDiscardReason::executing_motion_failed;
}

ReplyOutcome ExecutionCommandSurface::EngineHostPort::SubmitTarget(
    std::uint64_t, const link::SubmitCommand &submit, const std::optional<std::uint64_t> id,
    std::shared_ptr<core::IExecutionMotionEffects> effects, const Lane lane, FlatBufferBuilder &builder,
    const std::stop_token stop) noexcept {
  try {
    auto command = DecodeCommand(link::Command::submit, &submit);
    command.preparation_id = id;
    command.motion_effects = std::move(effects);
    return surface_.EngineResponse(command, lane, stop, builder);
  } catch (const std::exception &error) {
    return Refuse(ExecutionCommandExceptionError(error));
  }
}

std::variant<double, core::ErrorDTO> ExecutionCommandSurface::EngineHostPort::OutputLag(
    const std::uint64_t run, const engine_elements::SignalKey &output) noexcept {
  try {
    const auto capture = FindRun(run);
    if (capture && capture->output_lags) {
      const auto row = capture->output_lags->find(
          core::IoSignalId{core::ControllableComponentId(output.component_id), output.signal_name});
      if (row != capture->output_lags->end()) return row->second;
    }
    return core::MakeError("io_signal_unknown", core::ErrorReason::signal_not_output);
  } catch (const std::exception &error) {
    return ExecutionCommandExceptionError(error);
  }
}

ReplyOutcome ExecutionCommandSurface::EngineHostPort::ArmTarget(
    std::uint64_t, std::uint64_t, const std::uint64_t predecessor, const link::ArmMembers &members,
    std::shared_ptr<core::ExecutionDispatchToken> dispatch, FlatBufferBuilder &builder,
    const std::stop_token stop) noexcept {
  try {
    auto command = DecodeCommand(link::Command::submit, members.submit());
    command.preparation_id = members.preparation_id();
    command.blend_predecessor.emplace(predecessor);
    command.blend_token = std::move(dispatch);
    // The reader registered the arm. Admission runs on this target’s planning worker.
    return surface_.EngineResponse(command, Lane::kPlanning, stop, builder);
  } catch (const std::exception &error) {
    return Refuse(ExecutionCommandExceptionError(error));
  }
}

core::BlendDisposition ExecutionCommandSurface::EngineHostPort::BlendState(
    const std::uint64_t id, const std::shared_ptr<core::ExecutionDispatchToken> &dispatch) noexcept {
  return surface_.StableKernel().blend_disposition(core::OperationNumber(id), dispatch);
}

std::variant<engine_elements::ConfirmBinding, core::ErrorDTO> ExecutionCommandSurface::EngineHostPort::BindConfirm(
    const std::uint64_t run, const std::span<const core::IoConfirmItemDTO> items) noexcept {
  // OD-651: bound against the run's captured signals, read at B's send.
  auto bound = surface_.StableKernel().BindBlendConfirm(core::ProgramRunNumber(run), items);
  if (!bound.ok()) return bound.error();
  return engine_elements::ConfirmBinding{std::move(bound.value().service), std::move(bound.value().binding)};
}

std::optional<engine_elements::MotionEndRead> ExecutionCommandSurface::EngineHostPort::MotionEnd(
    const std::uint64_t operation_id) noexcept {
  try {
    auto state = surface_.StableKernel().get_operation_state(core::OperationNumber(operation_id));
    // E4: an unknown outcome is shown, never re-sent.
    if (!state.ok()) return engine_elements::MotionEndRead{std::nullopt, false, state.error()};
    if (!Terminal(state.value().state)) return std::nullopt;
    // `resident` (the operation table's name): false once the Kernel retired
    // the operation, e.g. a take-over newcomer a Stop ended (the run owner's
    // held-before-admission case, B `stopped_unstarted`).
    const auto projection = surface_.StableKernel().get_operation_projection(core::OperationNumber(operation_id));
    const bool resident = projection.ok() && projection.value().resident;
    const auto &participants = state.value().participants;
    const bool used = participants.size() == 1U && participants.front().prepared_used;
    return engine_elements::MotionEndRead{std::move(state.value()), resident, std::nullopt, used};
  } catch (...) {
    return engine_elements::MotionEndRead{
        std::nullopt, false, core::MakeError("internal_error", core::ErrorReason::motion_end_read_failed)};
  }
}

std::optional<core::ErrorDTO> ExecutionCommandSurface::EngineHostPort::StopMotion(
    const core::OperationStateDTO &state, const std::string &request_key, const std::string_view reason_text,
    const link::RequestAttribution *attribution) {
  auto &fbb = CommandBuilder();
  const auto written_attribution =
      attribution == nullptr
          ? InternalAttribution(fbb)
          : link::CreateRequestAttribution(
                fbb, attribution->assurance(),
                attribution->principal_id() != nullptr ? fbb.CreateString(attribution->principal_id()) : 0,
                attribution->transport());
  const auto key = fbb.CreateString(request_key);
  const auto label = fbb.CreateString(engine_elements::kMotionCancelSourceLabel);
  const auto context = link::CreateRequestContext(fbb, key, label);
  const auto target =
      link::CreateStopOperationTarget(fbb, state.operation_id.value(), state.operation_revision.value());
  const auto operations = fbb.CreateVector(&target, 1U);
  const auto reason = fbb.CreateString(reason_text);
  const auto intent = link::CreateStopIntent(fbb, context, operations, 0, 0, reason);
  const auto stop = link::CreateStopCommand(fbb, written_attribution, intent);
  auto outcome = Run(link::Command::stop, Body(fbb, stop), Lane::kStableKernel, ReplyBuilder(), {});
  if (auto *refusal = std::get_if<ReplyRefusal>(&outcome)) return std::move(refusal->error);
  return std::nullopt;
}

std::optional<core::ErrorDTO> ExecutionCommandSurface::EngineHostPort::CancelMotion(
    const std::uint64_t operation_id, const core::RequestKey &submit_key,
    const link::RequestAttribution *attribution) noexcept {
  try {
    const auto state = surface_.StableKernel().get_operation_state(core::OperationNumber(operation_id));
    if (!state.ok()) return state.error();
    // Today's Stop of the operation at its current revision
    // (production_ports.py:3538-3555), with the submitted key's Stop context.
    return StopMotion(state.value(), engine_elements::MotionCancelStopKey(submit_key),
                      engine_elements::kMotionCancelReason, attribution);
  } catch (const std::exception &error) {
    return ExecutionCommandExceptionError(error);
  } catch (...) {
    return core::MakeError("internal_error", core::ErrorReason::motion_cancel_failed);
  }
}

bool ExecutionCommandSurface::EngineHostPort::StopForLateFailure(const std::uint64_t operation_id,
                                                                 const core::RequestKey &submit_key) noexcept {
  try {
    const auto state = surface_.StableKernel().get_operation_state(core::OperationNumber(operation_id));
    if (!state.ok() || Terminal(state.value().state) || state.value().stop_event_id) return false;
    return !StopMotion(state.value(), engine_elements::LateFailureStopKey(submit_key),
                       engine_elements::kLateFailureStopReason, nullptr);
  } catch (...) {
    return false;
  }
}

std::stop_token ExecutionCommandSurface::EngineHostPort::WriteStop(const std::string &device) noexcept {
  try {
    const auto &runtime = surface_.composition_access_.component_runtime;
    return runtime ? runtime->AdapterForEffect(device).stop : std::stop_token{};
  } catch (...) {
    return {};
  }
}

std::variant<std::optional<core::Pose3DTO>, core::ErrorDTO> ExecutionCommandSurface::EngineHostPort::StopTcpPose(
    const core::ParticipantFinalStateDTO &final_state, const std::string_view component_id) noexcept {
  try {
    core::RobotStateDTO robot;
    robot.joint_names = final_state.joint_names;
    robot.positions_rad = final_state.positions_rad;
    // The joint positions are exact; the TCP pose is forward kinematics of
    // them in the motion's base frame (the frame its poses are planned in),
    // the same computation Get frame pose makes.
    std::shared_lock composition_lock(surface_.composition_access_.mutex);
    std::vector<Composition *> candidates;
    if (auto *current = surface_.composition_access_.current) {
      candidates.push_back(current);
      for (const auto &participant : current->participant_compositions) candidates.push_back(participant.get());
    }
    for (auto *candidate : candidates) {
      if (candidate->controllable_component_id.value() != component_id || candidate->runtime == nullptr ||
          candidate->runtime->kinematic_model == nullptr)
        continue;
      auto pose = candidate->runtime->kinematic_model->forward_kinematics(
          core::FkRequestDTO{std::move(robot), final_state.tcp_frame, final_state.base_frame});
      if (pose.ok()) return std::optional<core::Pose3DTO>(std::move(pose.value()));
      break;
    }
    return std::optional<core::Pose3DTO>{};
  } catch (const std::exception &error) {
    return ExecutionCommandExceptionError(error);
  } catch (...) {
    return core::MakeError("internal_error", core::ErrorReason::stop_pose_failed);
  }
}

std::optional<engine_elements::StopEndRead> ExecutionCommandSurface::EngineHostPort::StopEnd(
    const std::uint64_t event_id) noexcept {
  try {
    auto status = surface_.StableKernel().read_stop(core::StopEventId(event_id));
    // B2: a failed read is no proof; the outcome is unknown, its typed error
    // carried.
    if (!status.ok()) return engine_elements::StopEndRead{std::nullopt, status.error()};
    if (!status.value().complete) return std::nullopt;
    return engine_elements::StopEndRead{std::move(status.value()), std::nullopt};
  } catch (...) {
    return engine_elements::StopEndRead{
        std::nullopt, core::MakeError("internal_error", core::ErrorReason::stop_end_read_failed)};
  }
}

std::optional<engine_elements::ControlEndRead> ExecutionCommandSurface::EngineHostPort::ControlEnd(
    const std::uint64_t operation_id, const core::RequestKey &request_key,
    const std::uint64_t revision_after_acceptance) noexcept {
  using engine_elements::ControlEndRead;
  try {
    // production_ports.py 4446-4473, decided where the operation's state is.
    const auto read = surface_.StableKernel().get_operation_projection(core::OperationNumber(operation_id));
    // E4: a failed read is no proof of retirement; the outcome is unknown.
    if (!read.ok()) return ControlEndRead{link::ControlOutcome::unknown, std::nullopt, read.error()};
    const auto &projection = read.value();
    const auto &last = projection.last_control;
    if (!last.has_value() || last->request_key != request_key ||
        last->operation_revision_after_acceptance.value() != revision_after_acceptance)
      return ControlEndRead{link::ControlOutcome::failed, std::nullopt,
                            core::MakeError("operation_control_superseded",
                                            core::ErrorReason::another_control_replaced_reset)};
    if (projection.control_pending) return std::nullopt;
    if (!projection.resident) return ControlEndRead{link::ControlOutcome::succeeded, false, std::nullopt};
    return ControlEndRead{link::ControlOutcome::failed, std::nullopt,
                          core::MakeError("operation_reset_failed", core::ErrorReason::operation_still_resident)};
  } catch (...) {
    return ControlEndRead{link::ControlOutcome::unknown, std::nullopt, std::nullopt};
  }
}

std::variant<Offset<link::PlanningJob>, core::ErrorDTO> ExecutionCommandSurface::EngineHostPort::PlanJob(
    const link::Command type, const void *body, FlatBufferBuilder &builder, const JobAccepted &accepted,
    const std::stop_token stop) noexcept {
  try {
    auto decoded = DecodeCommand(type, body);
    if (!IsPlanningJobCommand(decoded.kind))
      return core::MakeError("execution_command_invalid", core::ErrorReason::not_planning_job_request);
    const bool pick = decoded.kind == CommandKind::kPlanPick;
    const auto &sequence_id = pick ? decoded.pick_planning->sequence_id : decoded.place_planning->sequence_id;
    const auto &approach =
        pick ? decoded.pick_planning->approach_operation : decoded.place_planning->approach_operation;
    // Admitted as today's job (F9, cancel and release work on it), planned
    // here on the planner pool instead of the single submission lane: two
    // jobs never wait for each other (contract §2, "Pool").
    auto admitted = surface_.planning_jobs_.Accept(sequence_id, pick, approach.program_run_id);
    if (!admitted.ok()) return admitted.error();
    accepted(typed_values::WritePlanningJob(builder, admitted.value().job), admitted.value().job.job_id);
    decoded.planning_job_ticket = admitted.value().ticket;
    surface_.RunPlanningJob(decoded, stop);
    const auto job = surface_.planning_jobs_.Read(sequence_id);
    if (!job.ok()) return job.error();
    return typed_values::WritePlanningJob(builder, job.value());
  } catch (const std::exception &error) {
    return ExecutionCommandExceptionError(error);
  } catch (...) {
    return core::MakeError("internal_error", core::ErrorReason::planning_job_failed);
  }
}

std::optional<core::ErrorDTO> ExecutionCommandSurface::CaptureRunDevices(
    const Composition *composition, const core::ProgramBindingDTO &binding,
    std::shared_ptr<const engine_elements::ExchangeDevices> &devices) {
  if (binding.data_exchange_bindings.empty()) return std::nullopt;
  auto selected = std::make_shared<engine_elements::ExchangeDevices>();
  const auto capture_device = [&](const Composition &component) {
    if (component.data_exchange)
      selected->emplace(component.controllable_component_id.value(), component.data_exchange);
  };
  if (composition) {
    capture_device(*composition);
    for (const auto &participant : composition->participant_compositions) capture_device(*participant);
  }
  if (auto refusal = engine_elements::CheckExchangeReadiness(binding.data_exchange_bindings, *selected))
    return refusal;
  devices = std::move(selected);
  return std::nullopt;
}

std::variant<engine_elements::OpenRunRead, core::ErrorDTO> ExecutionCommandSurface::EngineHostPort::OpenRun(
    const std::uint64_t program_run_id, const link::OpenRunMembers &members,
    engine_routing::RunCapacities &capacities) noexcept {
  try {
    // Contract §3.2: `open_run` is the runner's `register_program_run_capture`,
    // whose capture is its members (route_capacity aside): the same typed
    // decode.
    // The run's `io_anomaly.<component_id>.*` counters start at zero once the
    // run is registered, after the composition lock is released (the cell's
    // component runtime outlives every composition).
    // The reset counters go to the engine as F7 `io_anomaly` rows before the
    // `open_run` result (the publisher sequences the hand-offs), so a run
    // starts from zero whatever the earlier run left on the link.
    struct ResetCounters final {
      ExecutionCommandSurface &surface;
      bool armed{false};
      ~ResetCounters() {
        auto *const runtime = surface.composition_access_.component_runtime.get();
        if (!armed || runtime == nullptr) return;
        runtime->ResetIoAnomalyCounters();
        surface.PushAllIoAnomalyCounters();
      }
    } reset_counters{surface_};
    auto &fbb = CommandBuilder();
    const auto revision = fbb.CreateString(members.program_revision());
    const auto binding = fbb.CreateString(members.program_binding_id());
    const auto bundle = fbb.CreateString(members.retained_bundle_id());
    const auto graph = fbb.CreateString(members.graph_revision());
    const auto written = link::CreateProgramRunExecutionCapture(fbb, members.schema_version(), members.claim_generation(),
                                                                members.program_run_id(), revision, binding, bundle,
                                                                graph);
    const auto registration = link::CreateRegisterProgramRunCaptureCommand(fbb, written);
    const auto decoded = DecodeCommand(link::Command::register_program_run_capture, Body(fbb, registration));
    // The capture resolves against the product: the composition by try_lock
    // (S1.5 item 6), never waiting for an Apply on the link thread.
    std::shared_lock composition_lock(surface_.composition_access_.mutex, std::try_to_lock);
    if (!composition_lock.owns_lock()) return Busy();
    auto *product = surface_.composition_access_.product();
    if (product == nullptr) return std::get<ReplyRefusal>(surface_.OwnerNotReadyResponse(decoded)).error;
    const auto capture = product->target_resolver
                             ? product->target_resolver->ResolveProgramCapture(*decoded.program_capture)
                             : detail::ResolveSealedProgramCapture(*decoded.program_capture, product->program,
                                                                   product->program_binding, *product->bundle);
    if (!capture.ok()) return capture.error();
    if (capture.value().program_run_id.value() != program_run_id || !capture.value().table) {
      link::ErrorDetailsProgramRunT details;
      details.program_run_id = program_run_id;
      return core::MakeError("execution_command_invalid", core::ErrorReason::capture_names_another_run,
                             std::move(details));
    }
    std::shared_ptr<const engine_elements::ExchangeDevices> devices;
    if (auto refusal = CaptureRunDevices(surface_.composition_access_.current, *capture.value().binding, devices))
      return *refusal;
    const auto signals = deployment::ResolveCompiledIoSignalCatalog(product->bundle->value().cell_graph);
    if (!signals.ok()) return signals.error();
    auto output_lags = std::make_shared<std::map<core::IoSignalId, double>>();
    for (const auto &row : signals.value())
      if (row.descriptor.direction == core::IoSignalDirection::kOutput)
        output_lags->emplace(row.descriptor.signal_id, row.lag_s);
    auto *owner = surface_.composition_access_.current != nullptr
                      ? surface_.composition_access_.current->active_addressed_kernel()
                      : &surface_.StableKernel();
    const auto registered = owner->register_program_run_capture(capture.value());
    if (!registered.ok()) return registered.error();
    reset_counters.armed = true;
    capacities = engine_routing::SizeRunCapacities(*capture.value().table, {});
    {
      std::lock_guard lock(runs_mutex_);
      run_captures_[program_run_id] =
          RunCapture{capture.value().binding, capture.value().table, capture.value().claim_generation.value(),
                     capture.value().program_binding_id.value(), std::move(devices), std::move(output_lags)};
    }
    // OD-429: the run's starting scope (F3's value), read after the
    // registration that created its node holds.
    return engine_elements::OpenRunRead{capture.value().claim_generation.value(), surface_.ReadRunScope(),
                                        static_cast<std::uint32_t>(capture.value().table->nodes.size()),
                                        (capture.value().table->named_selections.size() + 7U) / 8U};
  } catch (const std::exception &error) {
    return ExecutionCommandExceptionError(error);
  } catch (...) {
    return core::MakeError("internal_error", core::ErrorReason::open_run_failed);
  }
}

std::optional<core::ErrorDTO> ExecutionCommandSurface::EngineHostPort::CloseRunGate() noexcept {
  std::shared_lock composition_lock(surface_.composition_access_.mutex, std::try_to_lock);
  if (!composition_lock.owns_lock()) return Busy();
  return std::nullopt;
}

namespace {

// OD-450: the operations the Kernel retires itself: a completion, or a
// pneumatic final failure (each participant Completed or Failed with the
// Kernel's `pneumatic_transaction_final` fact).
[[nodiscard]] bool KernelRetires(const core::OperationStateDTO &operation) {
  if (operation.state == core::OperationStateKind::kCompleted) return true;
  if (operation.state != core::OperationStateKind::kFailed || operation.participants.empty()) return false;
  bool failed = false;
  for (const auto &row : operation.participants) {
    if (row.state == core::OperationStateKind::kCompleted) continue;
    if (row.state != core::OperationStateKind::kFailed || !row.terminal_error ||
        !row.pneumatic_transaction_final)
      return false;
    failed = true;
  }
  return failed;
}

}  // namespace

std::optional<core::ErrorDTO> ExecutionCommandSurface::EngineHostPort::RetireRunOperations(
    const std::uint64_t program_run_id, const std::stop_token stop) noexcept {
  try {
    auto &kernel = surface_.StableKernel();
    const auto retired = [](const core::ErrorDTO &error) {
      return error.code == core::kErrorMissingReference &&
             core::HasReason(error, core::ErrorReason::operation_not_resident);
    };
    const core::ProgramRunNumber run(program_run_id);
    for (const auto &operation : kernel.get_resident_operations(run)) {
      if (operation.program_run_id != run) continue;
      const auto operation_id = operation.operation_id;
      const auto submit_key = kernel.resident_operation_submit_key(operation_id);
      auto seen = core::execution_event_change_signal().Generation();
      bool reset_accepted = false;
      while (!stop.stop_requested()) {
        const auto observed = kernel.get_operation_projection(operation_id);
        if (!observed.ok()) {
          if (retired(observed.error())) break;
          return observed.error();
        }
        const auto &current = observed.value();
        if (!current.resident) break;
        if (!Terminal(current.operation.state)) {
          link::ErrorDetailsStateMismatchT details;
          details.operation_id = operation_id.value();
          return core::MakeError("invalid_state_transition", core::ErrorReason::active_native_operations,
                                 std::move(details));
        }
        if (KernelRetires(current.operation)) {
          // OD-450: the Kernel retires a completed operation (and consumes a
          // pneumatic final failure) itself; one still resident here waits
          // for a gate in flight. It is not Reset: wait for its retirement.
          WaitForChange(seen, stop);
          continue;
        }
        if (!submit_key) {
          link::ErrorDetailsExecutionTimingT details;
          details.operation_id = operation_id.value();
          return core::MakeError("internal_error", core::ErrorReason::submit_key_missing, std::move(details));
        }

        // production_ports.py _reset_scope: the operation's exact submit key
        // with Part.OPERATION_RESET, and its observed operation revision.
        constexpr std::uint8_t kOperationResetPart = 10U;
        const auto reset_key = submit_key->WithPart(kOperationResetPart);
        const auto &last = current.last_control;
        if (!reset_accepted &&
            !(last && last->control == core::OperationControlKind::kReset && last->request_key == reset_key)) {
          const auto reset = kernel.reset(core::OperationControlRequestDTO{
              {reset_key, "manyforge_behavior"}, operation_id, current.operation.operation_revision,
              "Program-cycle Reset released terminal work"});
          if (!reset.ok()) {
            if (retired(reset.error())) break;
            return reset.error();
          }
          reset_accepted = true;
          continue;
        }
        if (!current.control_pending) {
          link::ErrorDetailsOperationStopT details;
          details.operation_id = operation_id.value();
          return core::MakeError("operation_reset_failed", core::ErrorReason::operation_still_resident,
                                 std::move(details));
        }
        // The generation was captured before the read. Retirement that races
        // the read or immediate Reset acceptance cannot lose its wake-up.
        WaitForChange(seen, stop);
      }
      if (stop.stop_requested())
        return core::MakeError("execution_owner_connection_lost", core::ErrorReason::closed_here);
    }
    return std::nullopt;
  } catch (const std::exception &error) {
    return ExecutionCommandExceptionError(error);
  } catch (...) {
    return core::MakeError("internal_error", core::ErrorReason::close_run_failed);
  }
}

std::optional<core::ErrorDTO> ExecutionCommandSurface::EngineHostPort::ReleaseManualOperations(
    const core::PublicRequestContextDTO &context, const std::stop_token stop) noexcept {
  try {
    auto &kernel = surface_.StableKernel();
    const auto releasing = kernel.release_ended_manual_operations(context);
    if (!releasing.ok()) return releasing.error();
    for (const auto &operation_id : releasing.value()) {
      auto seen = core::execution_event_change_signal().Generation();
      while (!stop.stop_requested()) {
        const auto released = kernel.manual_operation_released(operation_id);
        if (!released.ok()) return released.error();
        if (released.value()) break;
        // The generation was captured before the read: an end that races the
        // read cannot lose its wake-up.
        WaitForChange(seen, stop);
      }
      if (stop.stop_requested())
        return core::MakeError("execution_owner_connection_lost", core::ErrorReason::closed_here);
    }
    return std::nullopt;
  } catch (const std::exception &error) {
    return ExecutionCommandExceptionError(error);
  } catch (...) {
    return core::MakeError("internal_error");
  }
}

std::variant<std::uint64_t, core::ErrorDTO> ExecutionCommandSurface::EngineHostPort::RegisterRuleWatch(
    const std::uint64_t program_run_id, const std::string_view rule_id, const core::IoGlobalRuleState expected,
    const bool not_equal, const bool edge) noexcept {
  try {
    core::IoRuleStateWatchRequestDTO request{core::ProgramRunNumber(program_run_id),
                                             core::InterruptPolicyId(std::string(rule_id))};
    // `unknown`: a value that is no rule state. No known state equals it,
    // so `==` never matches and `!=` matches every known state.
    request.expected = expected;
    request.trigger = edge ? core::IoWatchTrigger::kEdge : core::IoWatchTrigger::kLevel;
    request.not_equal = not_equal;
    const auto watch = surface_.StableKernel().register_rule_state_watch(request);
    if (!watch.ok()) return watch.error();
    return watch.value();
  } catch (const std::exception &error) {
    return ExecutionCommandExceptionError(error);
  } catch (...) {
    return core::MakeError("internal_error", core::ErrorReason::rule_state_watch_failed);
  }
}

void ExecutionCommandSurface::EngineHostPort::ReleaseRuleWatch(const std::uint64_t watch_id) noexcept {
  try {
    surface_.StableKernel().release_rule_state_watch(watch_id);
  } catch (...) {
  }
}

void ExecutionCommandSurface::EngineHostPort::ReleaseRunRuleWatches(const std::uint64_t program_run_id) noexcept {
  try {
    surface_.StableKernel().release_run_rule_state_watches(core::ProgramRunNumber(program_run_id));
  } catch (...) {
  }
  std::lock_guard lock(runs_mutex_);
  run_captures_.erase(program_run_id);
  answered_runs_.erase(program_run_id);
}

void ExecutionCommandSurface::EngineHostPort::RunAnswered(const std::uint64_t program_run_id) noexcept {
  try {
    std::lock_guard lock(runs_mutex_);
    answered_runs_.insert(program_run_id);
  } catch (...) {
  }
  // OD-456: the run's F3 and its value sources now have their baseline.
  core::PostExecutionFactMarks(core::kFactMarkRunScope | core::kFactMarkValueSources);
}

bool ExecutionCommandSurface::EngineHostPort::RunFactsOpen(const std::uint64_t program_run_id) {
  std::lock_guard lock(runs_mutex_);
  return answered_runs_.contains(program_run_id);
}

engine_facts::WatchRead ExecutionCommandSurface::EngineHostPort::RuleWatchReader(const std::uint64_t watch_id) {
  return [this, watch_id]() -> std::optional<engine_facts::WatchMet> {
    auto read = surface_.StableKernel().read_rule_state_watch(watch_id);
    if (read.state != core::IoWatchState::kMatched || !read.matched) return std::nullopt;
    return engine_facts::WatchMet{std::move(*read.matched)};
  };
}

engine_facts::WatchRead ExecutionCommandSurface::EngineHostPort::IoWatchReader(
    const link::IoWatchRegistration &registration) {
  // OD-456: the watch's stored match, read at its source in memory (no
  // command round trip); a met watch stays met until it is released. The
  // registration is the one this host's `register_io_watch` reply wrote, so
  // it decodes.
  return [this, decoded = DecodeIoWatchRegistration(registration)]() -> std::optional<engine_facts::WatchMet> {
    auto met = IoWatchMatch(surface_.StableKernel(), decoded);
    if (!met) return std::nullopt;
    return engine_facts::WatchMet{std::move(*met)};
  };
}

engine_facts::ReadyProbe ExecutionCommandSurface::EngineHostPort::ValueSourceProbe(
    const std::uint64_t /*program_run_id*/, const link::PublishProgramBbkeysCommand &frame) {
  // O20: ready when every reason a baseline frame is refused
  // `bb_source_not_ready` has ended: the host's NamedApply is no longer
  // pending, cycle readiness is open and the frame's cycle is observed.
  // Memory only (the composition by try_lock, the cell admission owner's
  // short section); evaluated by the facts publisher at each cut, which the
  // change signal raised by each of these changes wakes. The frame decoded
  // (its refusal was the source's), so its cycle generation is >= 1.
  const std::uint64_t cycle_generation = frame.request()->cycle_generation();
  return [this, cycle_generation]() -> bool {
    const auto &pending = surface_.composition_access_.program_blackboard_apply_pending;
    if (pending) {
      const auto apply_pending = pending();
      if (!apply_pending.has_value() || *apply_pending) return false;
    }
    return surface_.StableKernel().program_blackboard_source_ready(cycle_generation);
  };
}

std::optional<ExecutionCommandSurface::EngineHostPort::RunCapture>
ExecutionCommandSurface::EngineHostPort::FindRun(const std::uint64_t run) {
  std::lock_guard lock(runs_mutex_);
  const auto found = run_captures_.find(run);
  if (found == run_captures_.end()) return std::nullopt;
  return found->second;
}

std::optional<ExecutionCommandSurface::EngineHostPort::GripperPolicy>
ExecutionCommandSurface::EngineHostPort::GripperDescriptor(const std::string_view component,
                                                           const std::string_view target) {
  // The target's descriptor in the `targets` reply the runner reads today
  // (production_ports.py:1713-1795).
  auto &fbb = ReplyBuilder();
  std::shared_lock composition_lock(surface_.composition_access_.mutex);
  auto *current = surface_.composition_access_.current;
  if (current == nullptr) return std::nullopt;
  const auto reply = surface_.TargetsResponse(*current, current->projection_revision, fbb);
  composition_lock.unlock();
  const auto *value = std::get_if<ReplyValue>(&reply);
  if (value == nullptr) return std::nullopt;
  const auto *targets = ReplyTable<link::TargetsReply>(fbb, *value)->targets();
  for (const auto *row : *targets->components()) {
    if (row->controllable_component_id()->string_view() != component) continue;
    for (const auto *candidate : *row->targets()) {
      if (candidate->command_target_id()->string_view() != target ||
          candidate->operation_capability_id()->string_view() != "tool.gripper.command")
        continue;
      const auto *command = candidate->command_as_gripper();
      if (command == nullptr) return std::nullopt;
      const auto &descriptor = *command->target_descriptor();
      return GripperPolicy{descriptor.grasp_confirmation().has_value(),
                           descriptor.actuation_kind() == link::GripperActuationKind::pneumatic,
                           NamedPreset(descriptor, descriptor.open_state_ref()),
                           NamedPreset(descriptor, descriptor.closed_state_ref())};
    }
  }
  return std::nullopt;
}

bool ExecutionCommandSurface::EngineHostPort::GraspRequired(const std::string_view component,
                                                            const std::string_view target) {
  const auto policy = GripperDescriptor(component, target);
  return policy && policy->grasp_required;
}

std::optional<engine_elements::ServoGraspCheck> ExecutionCommandSurface::EngineHostPort::GraspCheckOf(
    const link::SubmitCommand &submit) noexcept {
  try {
    const auto decoded = DecodeCommand(link::Command::submit, &submit);
    if (!decoded.operation || decoded.operation->participants.size() != 1U) return std::nullopt;
    const auto &participant = decoded.operation->participants.front();
    const auto *command = std::get_if<core::CapabilityCommandIntentDTO>(&participant.payload);
    if (command == nullptr || command->command_value.part_held) return std::nullopt;
    const auto &component = participant.target.component_id.value();
    const auto &target = participant.target.command_target_id.value();
    const auto policy = GripperDescriptor(component, target);
    if (!policy || !policy->grasp_required || policy->pneumatic) return std::nullopt;
    // Today's Open/Close split: nearer to the open preset is an Open (no check).
    if (!policy->open_position || !policy->closed_position) return std::nullopt;
    const auto &position = command->command_value.position;
    const double wanted = std::holds_alternative<core::AngularPositionDTO>(position)
                              ? std::get<core::AngularPositionDTO>(position).value_rad
                              : std::get<core::LinearPositionDTO>(position).value_m;
    if (std::abs(wanted - *policy->open_position) < std::abs(wanted - *policy->closed_position)) return std::nullopt;
    return engine_elements::ServoGraspCheck{decoded.operation->program_binding_id.value(), component, target};
  } catch (...) {
    return std::nullopt;
  }
}

bool ExecutionCommandSurface::EngineHostPort::ReadServoGrasp(const engine_elements::ServoGraspCheck &check) noexcept {
  try {
    // Today's `gripper.check_status` read: the status's stall-window
    // evidence of this command (`grasp_confirmed`).
    const TargetObservationQuery query{
        core::ProgramBindingId(check.program_binding_id),
        core::ProgramTargetReferenceDTO{core::ControllableComponentId(check.component_id),
                                        core::CommandTargetId(check.command_target_id)},
        std::nullopt, std::nullopt};
    auto &fbb = ReplyBuilder();
    std::shared_lock composition_lock(surface_.composition_access_.mutex);
    auto *current = surface_.composition_access_.current;
    if (current == nullptr) return false;
    const auto response = surface_.QueryTargetResponse(query, *current, fbb, false);
    composition_lock.unlock();
    const auto *value = std::get_if<ReplyValue>(&response);
    if (value == nullptr) return false;
    const auto *observation =
        ReplyTable<link::QueryTargetReply>(fbb, *value)->target_observation_as_gripper_status();
    if (observation == nullptr) return false;
    const auto confirmed = observation->value()->grasp_confirmed();
    return confirmed.has_value() && *confirmed;
  } catch (...) {
    // A failed read is no evidence.
    return false;
  }
}

std::variant<engine_elements::PneumaticPlan, core::ErrorDTO> ExecutionCommandSurface::EngineHostPort::ResolvePneumatic(
    const std::uint64_t program_run_id, const link::GripperCommandMembers &members) noexcept {
  try {
    const auto refuse = [](const core::ErrorReason reason) {
      return core::MakeError("pneumatic_route_unavailable", reason);
    };
    const auto run = FindRun(program_run_id);
    if (!run || run->binding == nullptr) return refuse(core::ErrorReason::run_capture_missing);
    const auto &binding = run->binding;
    const auto component = members.target()->component_id()->string_view();
    const auto command_target = members.target()->command_target_id()->string_view();
    const auto row =
        std::find_if(binding->target_bindings.begin(), binding->target_bindings.end(), [&](const auto &bound) {
          return bound.target.component_id.value() == component &&
                 bound.target.command_target_id.value() == command_target;
        });
    if (row == binding->target_bindings.end() || !row->pneumatic_io)
      return refuse(core::ErrorReason::pneumatic_route_not_captured);
    const bool open = members.position() == link::PneumaticPosition::open;
    engine_elements::PneumaticPlan plan;
    // Today's order (production_ports.py:5444-5456): by value, then signal.
    std::vector<std::tuple<bool, std::string, std::string>> order;
    order.reserve(row->pneumatic_io->outputs.size());
    for (const auto &output : row->pneumatic_io->outputs) {
      const bool level = open ? output.open_value : output.close_value;
      order.emplace_back(level, output.signal.component_id.value(), output.signal.signal_name);
    }
    std::sort(order.begin(), order.end());
    plan.valves.reserve(order.size());
    for (auto &[level, device, name] : order)
      plan.valves.push_back(engine_elements::PneumaticValve{engine_elements::SignalKey{device, std::move(name)}, device,
                                                            level});
    const auto declared = [&](const std::string_view input) -> const core::ProgramPneumaticInputBindingDTO * {
      for (const auto &row_input : row->pneumatic_io->inputs)
        if (row_input.input == input) return &row_input;
      return nullptr;
    };
    plan.inputs.reserve(members.required_inputs()->size());
    for (const auto *item : *members.required_inputs()) {
      const auto *row_input = declared(item->input()->string_view());
      if (row_input == nullptr) return refuse(core::ErrorReason::required_input_not_declared);
      plan.inputs.push_back(engine_elements::PneumaticInput{SignalKeyOf(row_input->signal), item->value()});
    }
    // A Close's grasp evidence (a `required` policy): its mapped
    // `workpiece_grasped` input (production_ports.py:1907-1916).
    if (!open) {
      if (const auto *grasped = declared("workpiece_grasped"); grasped && GraspRequired(component, command_target))
        plan.grasp_evidence = engine_elements::PneumaticInput{SignalKeyOf(grasped->signal), true};
    }
    return plan;
  } catch (const std::exception &error) {
    return ExecutionCommandExceptionError(error);
  } catch (...) {
    return core::MakeError("internal_error", core::ErrorReason::pneumatic_route_failed);
  }
}

std::optional<core::ErrorDTO> ExecutionCommandSurface::EngineHostPort::AdmitValves(
    const engine_elements::PneumaticPlan &plan) noexcept {
  try {
    // `set_io_output`'s admission of a Program write (WriteOutputs), each
    // valve before anything is accepted.
    auto &kernel = surface_.StableKernel();
    for (const auto &valve : plan.valves) {
      const auto admitted = kernel.admit_output_write(
          core::IoSignalId{core::ControllableComponentId(valve.device), valve.signal.signal_name}, false);
      if (!admitted.ok()) return admitted.error();
    }
    return std::nullopt;
  } catch (const std::exception &error) {
    return ExecutionCommandExceptionError(error);
  } catch (...) {
    return core::MakeError("internal_error", core::ErrorReason::valve_admission_failed);
  }
}

std::shared_ptr<IDataExchange> ExecutionCommandSurface::EngineHostPort::ExchangeDevice(
    const std::uint64_t run, const std::string_view component) {
  const auto capture = FindRun(run);
  if (!capture || !capture->devices) return {};
  const auto device = capture->devices->find(component);
  return device == capture->devices->end() ? nullptr : device->second.lock();
}

bool ExecutionCommandSurface::EngineHostPort::NodeHeld(const std::uint64_t program_run_id,
                                                       const engine_elements::NodeKey &node) noexcept {
  try {
    const auto run = FindRun(program_run_id);
    auto *const owner = surface_.composition_access_.addressed_kernel.load();
    if (!run || run->table == nullptr || owner == nullptr) return false;
    // The captured table is ordered by instance id (the Kernel's
    // `captured_node_index`).
    const auto &nodes = run->table->nodes;
    const core::ProgramNodeInstanceId id(node.node_instance_id);
    const auto row = std::lower_bound(nodes.begin(), nodes.end(), id, [](const auto &candidate, const auto &wanted) {
      return candidate.instance_id < wanted;
    });
    if (row == nodes.end() || row->instance_id != id) return false;
    const auto index = static_cast<std::uint32_t>(row - nodes.begin());
    // The Kernel's scope read (F3's source): a node a Stop holds is no
    // longer running; Ready (never released) is not a Stop's.
    const auto scope = owner->get_program_execution_scope(core::ProgramRunNumber(program_run_id));
    if (!scope.ok()) return false;
    for (const auto &held : scope.value().held_nodes)
      if (held.node_index == index) return held.state != core::ProgramNodeHoldStateDTO::kReady;
    return false;
  } catch (...) {
    return false;
  }
}

engine_elements::ValveWriteResult ExecutionCommandSurface::EngineHostPort::WriteValve(
    const std::uint64_t, const engine_elements::NodeKey &, const engine_elements::PneumaticValve &valve, const std::stop_token &stop) noexcept {
  try {
    // One Program write on the one write path (`set_io_output`, origin
    // program): admitted when it starts, completes with the device's result.
    auto &fbb = CommandBuilder();
    std::string signal_id;
    signal_id.reserve(valve.signal.component_id.size() + 1U + valve.signal.signal_name.size());
    signal_id.append(valve.signal.component_id).append(1U, '/').append(valve.signal.signal_name);
    const auto signal = fbb.CreateString(signal_id);
    const auto value = link::CreateValue(fbb, link::ValueKind::Bool, valve.value);
    const auto request = link::CreateSetIoOutputRequest(fbb, signal, value, link::IoOutputOrigin::program);
    const auto command = link::CreateSetIoOutputCommand(fbb, request);
    auto &reply = ReplyBuilder();
    auto outcome = Run(link::Command::set_io_output, Body(fbb, command), Lane::kStableKernel, reply, stop);
    if (auto *refusal = std::get_if<ReplyRefusal>(&outcome)) return std::move(refusal->error);
    const auto &written = *ReplyTable<link::SetIoOutputReply>(reply, std::get<ReplyValue>(outcome))->result();
    engine_elements::ValveWriteResult result(written.outcome());
    if (written.error() != nullptr) written.error()->UnPackTo(&result.error.emplace());
    return result;
  } catch (const std::exception &error) {
    return ExecutionCommandExceptionError(error);
  } catch (...) {
    return core::MakeError("internal_error", core::ErrorReason::valve_write_failed);
  }
}

void ExecutionCommandSurface::EngineHostPort::WaitForChange(core::WakeGeneration &seen, const std::stop_token cancel) {
  seen = core::execution_event_change_signal().WaitAfter(seen, cancel);
}

void ExecutionCommandSurface::EngineHostPort::WaitForChange(core::WakeGeneration &seen,
                                                            const std::chrono::steady_clock::time_point deadline,
                                                            const std::stop_token cancel) {
  seen = core::execution_event_change_signal().WaitAfter(seen, deadline, cancel);
}

std::variant<bool, core::ErrorDTO> ExecutionCommandSurface::EngineHostPort::AwaitInput(
    const std::uint64_t program_run_id, const engine_elements::NodeKey &node,
    const engine_elements::PneumaticInput &input,
    const std::optional<std::chrono::steady_clock::time_point> deadline, const std::stop_token cancel) noexcept {
  try {
    const auto run = FindRun(program_run_id);
    if (!run)
      return core::MakeError("pneumatic_route_unavailable", core::ErrorReason::run_capture_missing);
    // A level watch at the source (the runner's way today); kept until met.
    std::optional<core::IoWatchRegistrationDTO> registration;
    {
      auto &fbb = CommandBuilder();
      const auto binding = fbb.CreateString(run->program_binding_id);
      const auto node_id = fbb.CreateString(node.node_instance_id);
      const auto signal = WriteSignal(fbb, input.signal);
      const auto condition = link::CreateIoWatchCondition(fbb, link::IoWatchConditionKind::level, input.expected);
      const auto request =
          link::CreateIoWatchRequest(fbb, link::IoWatchRequestSchema::v4, binding, run->claim_generation,
                                     program_run_id, node_id, node.node_attempt_id, signal, condition,
                                     link::WatchTrigger::level);
      const auto command = link::CreateRegisterIoWatchCommand(fbb, InternalAttribution(fbb), request);
      auto &reply = ReplyBuilder();
      auto registered = Run(link::Command::register_io_watch, Body(fbb, command), Lane::kStableKernel, reply, {});
      if (auto *refusal = std::get_if<ReplyRefusal>(&registered)) return std::move(refusal->error);
      registration.emplace(DecodeIoWatchRegistration(
          *ReplyTable<link::RegisterIoWatchReply>(reply, std::get<ReplyValue>(registered))->registration()));
    }
    auto &kernel = surface_.StableKernel();
    core::WakeGeneration seen = core::execution_event_change_signal().Generation();
    bool met = false;
    while (true) {
      if (IoWatchMatch(kernel, *registration)) {
        met = true;
        break;
      }
      if (cancel.stop_requested()) break;
      if (!deadline) {
        WaitForChange(seen, cancel);
        continue;
      }
      if (std::chrono::steady_clock::now() >= *deadline) break;
      WaitForChange(seen, *deadline, cancel);
    }
    {
      auto &fbb = CommandBuilder();
      const auto attribution = InternalAttribution(fbb);
      const auto written = typed_values::WriteIoWatchRegistration(fbb, *registration);
      const auto command = link::CreateReleaseIoWatchCommand(fbb, attribution, written);
      static_cast<void>(
          Run(link::Command::release_io_watch, Body(fbb, command), Lane::kStableKernel, ReplyBuilder(), {}));
    }
    return met;
  } catch (const std::exception &error) {
    return ExecutionCommandExceptionError(error);
  } catch (...) {
    return core::MakeError("internal_error", core::ErrorReason::input_wait_failed);
  }
}

std::variant<bool, core::ErrorDTO> ExecutionCommandSurface::EngineHostPort::ReadInput(
    const std::uint64_t program_run_id, const engine_elements::NodeKey &,
    const engine_elements::PneumaticInput &input) noexcept {
  try {
    const auto run = FindRun(program_run_id);
    if (!run)
      return core::MakeError("pneumatic_route_unavailable", core::ErrorReason::run_capture_missing);
    // The runner's io.check_input queries the bound sample once. The grasp
    // signal need not be a watch declared by the gripper node.
    auto &fbb = CommandBuilder();
    const auto binding = fbb.CreateString(run->program_binding_id);
    const auto signal = WriteSignal(fbb, input.signal);
    const auto query = link::CreateIoSignalQuery(fbb, link::TargetObservationQuerySchema::v3, binding, signal);
    const auto command = link::CreateQueryTargetCommand(fbb, link::TargetObservationQuery::io_signal, query.Union());
    auto &reply = ReplyBuilder();
    auto answer = Run(link::Command::query_target, Body(fbb, command), Lane::kPlanning, reply, {});
    if (auto *refusal = std::get_if<ReplyRefusal>(&answer)) return std::move(refusal->error);
    const auto *observation =
        ReplyTable<link::QueryTargetReply>(reply, std::get<ReplyValue>(answer))->target_observation_as_io_signal();
    if (observation != nullptr && observation->value()->quality() == link::IoSignalQuality::fresh)
      if (const auto level = observation->value()->value(); level.has_value()) return *level;
    return core::MakeError(core::error_codes::kIoInputUnavailable,
                           core::ErrorReason::fresh_boolean_input_missing);
  } catch (const std::exception &error) {
    return ExecutionCommandExceptionError(error);
  } catch (...) {
    return core::MakeError("internal_error", core::ErrorReason::input_read_failed);
  }
}

std::variant<engine_elements::LogicalPositionEnd, core::ErrorDTO>
ExecutionCommandSurface::EngineHostPort::RecordLogicalPosition(const link::SubmitCommand &logical_operation,
                                                               const std::stop_token cancel) noexcept {
  try {
    std::uint64_t operation_id{};
    {
      auto &reply = ReplyBuilder();
      auto accepted = Run(link::Command::submit, &logical_operation, Lane::kPlanning, reply, {});
      if (auto *refusal = std::get_if<ReplyRefusal>(&accepted)) return std::move(refusal->error);
      operation_id = ReplyTable<link::SubmitReply>(reply, std::get<ReplyValue>(accepted))->accepted()->operation_id();
    }
    // It completes by itself (no motion): only the host's teardown (`stop`)
    // ends the wait, with an unknown outcome.
    core::WakeGeneration seen = core::execution_event_change_signal().Generation();
    while (true) {
      if (const auto end = MotionEnd(operation_id)) {
        // The end's outcome and typed cause (the participant's, or its failed
        // interrupt rule's): the element decides the settlement from them.
        engine_elements::LogicalPositionEnd result;
        if (!end->state) return result;  // a failed read: unknown
        const auto &state = *end->state;
        result.outcome = engine_elements::MotionOutcomeOf(
            state.state, state.preemption ? std::optional(state.preemption->kind) : std::nullopt);
        for (const auto &participant : state.participants) {
          if (!result.terminal_error && participant.terminal_error) result.terminal_error = participant.terminal_error;
          for (const auto &rule : participant.io_rule_outcomes)
            if (rule.terminal_cause == core::MotionExecutionTerminalCause::kFailed && rule.error) {
              result.terminal_error = rule.error;
              result.outcome = link::MotionOutcome::failed;
            }
        }
        return result;
      }
      if (cancel.stop_requested()) return engine_elements::LogicalPositionEnd{};
      WaitForChange(seen, cancel);
    }
  } catch (const std::exception &error) {
    return ExecutionCommandExceptionError(error);
  } catch (...) {
    return core::MakeError("internal_error", core::ErrorReason::logical_position_failed);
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

std::variant<engine_elements::SimulationEnd, core::ErrorDTO> ExecutionCommandSurface::EngineHostPort::Simulate(
    const link::L1Request row, const void *body, const std::stop_token cancel) noexcept {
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
    link::ErrorDetailsExecutionTimingT details;
    details.element = "simulator";
    return core::MakeError("internal_error", core::ErrorReason::simulator_element_failed, std::move(details));
  }
  return engine_elements::ServeSimulationRequest(requests.get(), row, body, cancel);
}

// ---------------------------------------------------------------------------
// Perception (contract §5.11, OD-459): the element is the component's, made
// with its adapter and kept in its composition view; the composition lock
// only to take it, never across a call.

engine_elements::PerceptionAccess
ExecutionCommandSurface::EngineHostPort::Perception(const std::string &component_id, bool at_once) noexcept {
  try {
    std::shared_lock lock(surface_.composition_access_.mutex, std::defer_lock);
    if (at_once) {
      if (!lock.try_lock()) return Busy();
    } else {
      lock.lock();
    }
    const auto *current = surface_.composition_access_.current;
    if (current != nullptr) {
      if (current->controllable_component_id.value() == component_id) return current->perception;
      for (const auto &peer : current->participant_compositions)
        if (peer->controllable_component_id.value() == component_id) return peer->perception;
    }
    return std::shared_ptr<engine_elements::PerceptionElement>{};
  } catch (const std::exception &error) {
    return ExecutionCommandExceptionError(error);
  }
}

void ExecutionCommandSurface::EngineHostPort::ClosePerceptionRun(bool scene_reloaded) noexcept {
  std::vector<std::shared_ptr<engine_elements::PerceptionElement>> elements;
  try {
    std::shared_lock composition_lock(surface_.composition_access_.mutex);
    if (const auto *current = surface_.composition_access_.current) {
      if (current->perception) elements.push_back(current->perception);
      for (const auto &peer : current->participant_compositions)
        if (peer->perception) elements.push_back(peer->perception);
    }
  } catch (...) {
    return;
  }
  // Each list's own leaf mutex, outside the composition lock.
  for (const auto &element : elements) element->parts.CloseRun(scene_reloaded);
}

namespace {

/// The scene owner's proxy, taken under the composition's shared lock and
/// used after it (the shared proxy outlives the unlocked call).
std::shared_ptr<ManagerSceneAuthorityProxy> SceneProxy(ExecutionCompositionAccess &access) {
  std::shared_lock composition_lock(access.mutex);
  return access.current != nullptr ? access.current->scene_authority_proxy : nullptr;
}

core::ErrorDTO NoSceneOwner() {
  return core::MakeError(core::error_codes::kProgramRuntimeOwnerUnavailable);
}

}  // namespace

std::variant<std::uint64_t, core::ErrorDTO>
ExecutionCommandSurface::EngineHostPort::PerceptionSceneOwnerPort::HighestObservation(
    const std::string &component_id) noexcept {
  try {
    const auto scene = SceneProxy(surface_.composition_access_);
    if (scene == nullptr) return NoSceneOwner();
    // OD-465 (7): every id of the component's pattern, set member or not.
    return core::HighestObservationNumber(*scene->Read().logical_scene,
                                          core::ControllableComponentId(component_id));
  } catch (const std::exception &error) {
    return ExecutionCommandExceptionError(error);
  }
}

std::variant<engine_elements::ObservedSetCommitted, core::ErrorDTO>
ExecutionCommandSurface::EngineHostPort::PerceptionSceneOwnerPort::ReplaceObservedSet(
    const engine_elements::ObservedSetCommit &commit) noexcept {
  try {
    const auto scene = SceneProxy(surface_.composition_access_);
    if (scene == nullptr) return NoSceneOwner();
    std::vector<core::ObservedObjectDTO> objects;
    objects.reserve(commit.objects.size());
    for (const auto &part : commit.objects)
      objects.push_back(core::ObservedObjectDTO{
          core::SceneResourceId(part.object_id),
          core::Pose3DTO{{part.position_m[0], part.position_m[1], part.position_m[2]},
                         {part.orientation_xyzw[0], part.orientation_xyzw[1],
                          part.orientation_xyzw[2], part.orientation_xyzw[3]}},
          part.mesh_index});
    // The engine's observe carries no request context (perception codec):
    // a fresh key of the execution host's minter (OD-468 (2)), one per send.
    // Runtime-owned: no admission generation, no Reset authorization and no
    // node evidence (spec 210 §3.9.3); the projection revision is an identity
    // precondition only (its scene revision is not compared).
    const core::SceneTransactionRequestDTO request{
        core::PublicRequestContextDTO{surface_.request_keys_.Mint(),
                                      "manyforge.execution_host.perception"},
        core::RequestAttributionDTO{core::RequestTransportDTO::kInternal,
                                    core::RequestAssuranceDTO::kUnverified, std::nullopt},
        scene->Read().projection_revision,
        core::ReplaceObservedSetRequestDTO{core::ControllableComponentId(commit.component_id),
                                           commit.observation, std::move(objects)},
        std::nullopt,
    };
    const auto result = scene->Commit(request);
    if (!result.success || !result.committed_projection_revision) {
      if (result.error) return *result.error;
      return core::MakeError("scene_commit_failed");
    }
    return engine_elements::ObservedSetCommitted{
        result.committed_projection_revision->scene_revision.revision_id};
  } catch (const std::exception &error) {
    return ExecutionCommandExceptionError(error);
  }
}

}  // namespace manyforge::roboplan_backend::host_detail
