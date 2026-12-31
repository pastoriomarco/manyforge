#include "ros_host_composition.hpp"

#include "execution_host_posix.hpp"
#include "host_io_signal_runtime.hpp"
#include "io_provider_lifecycle_product.hpp"

#include <manyforge_roboplan/controller_launch_process.hpp>
#include <manyforge_roboplan/adapter_transport_consumer.hpp>
#include <manyforge_roboplan/retained_cell_runtime.hpp>
#include <manyforge_roboplan/retained_component_owner.hpp>
#include <manyforge_roboplan/retained_gripper_runtime.hpp>
#include <manyforge_roboplan/retained_execution_host.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <algorithm>
#include <iterator>
#include <set>
#include <tuple>
#include <utility>

namespace manyforge::roboplan_backend::host_detail {

std::shared_ptr<InstalledRetainedTransportMembership>
RetainedTransportMembershipOf(const Composition &cell) {
  auto retained = std::make_shared<InstalledRetainedTransportMembership>();
  const auto include = [&](const Composition &view) {
    if (!view.ros2_control_runtime_handle) return;
    auto existing = std::find_if(retained->entries.begin(), retained->entries.end(),
        [&](const auto &entry) { return entry.component == view.controllable_component_id.value(); });
    // The builder gives every view of one component the same handle
    // (OD-470 (h): no guard for a case it cannot produce).
    if (existing == retained->entries.end()) {
      retained->entries.push_back({view.controllable_component_id.value(),
          view.ros2_control_runtime_handle, {}});
      existing = std::prev(retained->entries.end());
    }
    if (view.gripper_runtime) existing->grippers.push_back(view.gripper_runtime);
  };
  include(cell);
  for (const auto &participant : cell.participant_compositions)
    if (participant) include(*participant);
  return retained;
}

core::Result<std::shared_ptr<void>> EnterInstalledTransportEffect(
    ExecutionCompositionAccess &access, const std::string &component_id,
    const std::shared_ptr<const InstalledGenericIoMembership> &generic,
    const std::shared_ptr<const InstalledAdapterTransportMembership> &adapter,
    const std::shared_ptr<const InstalledRetainedTransportMembership> &retained) {
  using Reply = core::Result<std::shared_ptr<void>>;
  const bool uses_generic = generic &&
      std::any_of(generic->components.begin(), generic->components.end(),
                  [&](const auto &id) { return id.value() == component_id; });
  const bool uses_adapter = adapter &&
      std::any_of(adapter->consumers.begin(), adapter->consumers.end(),
                  [&](const auto &entry) { return entry.first == component_id; });
  const bool uses_retained = retained &&
      std::any_of(retained->entries.begin(), retained->entries.end(),
                  [&](const auto &entry) { return entry.component == component_id; });
  if (!uses_generic && !uses_adapter && !uses_retained) return Reply::Ok(nullptr);
  auto permit = access.TryTransportEffect();
  if (!permit)
  {
    link::ErrorDetailsComponentActionT details;
    details.component_id = component_id;
    details.effect = "none";
    return Reply::Err(core::MakeError("component_action_in_progress", std::move(details)));
  }
  return Reply::Ok(std::make_shared<ExecutionCompositionAccess::TransportAdmission>(
      std::move(*permit)));
}

core::Result<AdmittedActiveTcpReset> AdmittedActiveTcpReset::Admit(
    const Composition &composition, ExecutionCompositionAccess &access) {
  using Reply = core::Result<AdmittedActiveTcpReset>;
  AdmittedActiveTcpReset reset;
  const auto admit = [&](const Composition &view) -> core::Result<void> {
    if (!view.ros2_control_runtime_handle) return core::Result<void>::Ok();
    std::shared_ptr<void> permit;
    if (access.enter_transport_effect) {
      auto acquired = access.enter_transport_effect(view.controllable_component_id.value());
      if (!acquired.ok()) return core::Result<void>::Err(acquired.error());
      permit = std::move(acquired.value());
    }
    reset.members_.push_back({view.ros2_control_runtime_handle, std::move(permit)});
    return core::Result<void>::Ok();
  };
  auto result = admit(composition);
  if (!result.ok()) return Reply::Err(result.error());
  for (const auto &participant : composition.participant_compositions) {
    result = admit(*participant);
    if (!result.ok()) return Reply::Err(result.error());
  }
  return Reply::Ok(std::move(reset));
}

core::Result<void> AdmittedActiveTcpReset::Run() const {
  for (const auto &member : members_) {
    auto result = member.permit ? member.handle->ResetActiveTcpAdmitted() : member.handle->ResetActiveTcp();
    if (!result.ok()) return result;
  }
  return core::Result<void>::Ok();
}

core::Result<std::shared_ptr<StagedAdapterTransportRecovery>>
StageAdapterTransportRecovery(
    std::span<const std::pair<std::string, std::shared_ptr<AdapterTransportConsumer>>> consumers,
    const std::shared_ptr<ros2_control_execution::Ros2TransportResources> &failed,
    const std::shared_ptr<ros2_control_execution::Ros2TransportResources> &replacement) {
  using Reply = core::Result<std::shared_ptr<StagedAdapterTransportRecovery>>;
  if (!failed || !replacement || failed == replacement)
    return Reply::Err(core::MakeError("component_not_ready"));
  if (!failed->joined())
    return Reply::Err(core::MakeError("component_not_ready"));
  auto result = std::make_shared<StagedAdapterTransportRecovery>();
  result->active = std::make_shared<std::atomic<bool>>(false);
  result->failed = failed;
  result->replacement = replacement;
  std::set<const AdapterTransportConsumer *> included;
  try {
    for (const auto &[component_id, consumer] : consumers) {
      static_cast<void>(component_id);
      if (!consumer || !included.insert(consumer.get()).second) continue;
      auto stage = consumer->Stage(failed, replacement, result->active);
      if (!stage)
        return Reply::Err(core::MakeError("component_not_ready"));
      result->entries.push_back({consumer, std::move(stage)});
    }
  } catch (const core::TypedError &error) {
    return Reply::Err(error.error());
  } catch (const std::exception &error) {
    auto refused = core::MakeError("component_not_ready");
    core::SetCause(refused, core::CauseOf(error, refused.code, "execution_host"));
    return Reply::Err(std::move(refused));
  }
  return Reply::Ok(std::move(result));
}

core::Result<void> CommitAdapterTransportRecovery(StagedAdapterTransportRecovery &stage) {
  using Reply = core::Result<void>;
  if (stage.committed || !stage.failed->joined() || !stage.replacement->started() ||
      stage.replacement->executor_fault())
    return Reply::Err(core::MakeError("component_not_ready"));
  try {
    for (const auto &entry : stage.entries)
      if (!entry.consumer->Validate(entry.stage))
        return Reply::Err(core::MakeError("component_not_ready"));
  } catch (const core::TypedError &error) {
    return Reply::Err(error.error());
  } catch (const std::exception &error) {
    auto refused = core::MakeError("component_not_ready");
    core::SetCause(refused, core::CauseOf(error, refused.code, "execution_host"));
    return Reply::Err(std::move(refused));
  }
  for (const auto &entry : stage.entries) entry.consumer->Commit(entry.stage);
  stage.committed = true;
  return Reply::Ok();
}

core::Result<void> ActivateAdapterTransportRecovery(
    StagedAdapterTransportRecovery &stage,
    const std::shared_ptr<ros2_control_execution::Ros2TransportResources> &published_owner) {
  if (!stage.committed || published_owner != stage.replacement ||
      !stage.replacement->started() || stage.replacement->executor_fault())
    return core::Result<void>::Err(core::MakeError("component_not_ready"));
  stage.active->store(true, std::memory_order_release);
  return core::Result<void>::Ok();
}

bool IsProviderOnlyNativeComponent(
    const core::CellGraphDTO &qualified_graph,
    const core::ControllableComponentId &component_id) {
  const auto &components = qualified_graph.controllable_components;
  const auto component =
      std::find_if(components.begin(), components.end(), [&](const auto &row) {
        return row.controllable_component_id == component_id;
      });
  if (component == components.end() ||
      std::count_if(components.begin(), components.end(),
                    [&](const auto &row) {
                      return row.controllable_component_id == component_id;
                    }) != 1 ||
      std::any_of(qualified_graph.control_bindings.begin(),
                  qualified_graph.control_bindings.end(), [&](const auto &row) {
                    return row.controllable_component_id == component_id;
                  }))
    return false;
  return std::any_of(
      qualified_graph.control_domains.begin(),
      qualified_graph.control_domains.end(), [&](const auto &domain) {
        const auto *provider = domain.provider();
        return provider &&
               provider->controllable_component_id == component_id &&
               provider->locally_valid() &&
               std::find(component->runtime_unit_ids.begin(),
                         component->runtime_unit_ids.end(),
                         provider->provider_runtime_unit_id) !=
                   component->runtime_unit_ids.end() &&
               std::find(domain.runtime_unit_ids.begin(),
                         domain.runtime_unit_ids.end(),
                         provider->provider_runtime_unit_id) !=
                   domain.runtime_unit_ids.end();
      });
}

std::vector<core::ControllableComponentId> MemberCarriedOwnerIds(const Composition &cell) {
  std::vector<const Composition *> views{&cell};
  for (const auto &peer : cell.participant_compositions) views.push_back(peer.get());
  std::vector<core::ControllableComponentId> owners;
  for (const auto *view : views)
    if (view->owner_component &&
        view->owner_component->component_id != view->controllable_component_id.value() &&
        std::none_of(views.begin(), views.end(), [&](const auto *other) {
          return other->controllable_component_id.value() == view->owner_component->component_id;
        }))
      owners.emplace_back(view->owner_component->component_id);
  std::sort(owners.begin(), owners.end());
  owners.erase(std::unique(owners.begin(), owners.end()), owners.end());
  return owners;
}

core::Result<MockIoInputSetResult> SetCompositionMockInput(
    Composition &composition, const core::IoSignalId &signal,
    const core::IoSourceIncarnation &expected_source_epoch, bool value) {
  if (!composition.io_signal_runtime ||
      composition.io_signal_runtime->service() != composition.io_signal_service)
    return core::Result<MockIoInputSetResult>::Err(
        core::MakeError("io_signal_service_unavailable"));
  return composition.io_signal_runtime->SetMockInput(signal, expected_source_epoch, value);
}

ExecutionProduct::ExecutionProduct(
    std::shared_ptr<const deployment::RetainedBundle> selected_bundle,
    std::shared_ptr<const deployment::ProgramBindingContract> selected_program,
    std::shared_ptr<const deployment::ProgramBinding> selected_binding,
    core::ProjectionRevisionDTO selected_projection,
    core::ActiveBundlePublicationGeneration selected_generation)
    : bundle(std::move(selected_bundle)), program(std::move(selected_program)),
      program_binding(std::move(selected_binding)),
      projection_revision(std::move(selected_projection)), publication_generation(selected_generation) {}

// A logical predecessor's active/staged service is also owned by the Kernel.
// Let that actual service lifetime retire its runtime after commit/discard.
// Physical Composition preserves its explicit shutdown ordering below.
ExecutionProduct::~ExecutionProduct() = default;

void Composition::StageRobotTcpReader() {
  staged_robot_tcp_reader =
      [owner = std::weak_ptr(ros2_control_runtime_handle)]() -> std::optional<ActiveTcp> {
        const auto handle = owner.lock();
        if (!handle) return std::nullopt;
        return handle->ReadRobotTcps();
      };
}

Composition::~Composition() {
    if (io_signal_runtime) io_signal_runtime->Shutdown();
    if (prepared_controller_launch && !controller_launch_adopted)
      static_cast<void>(host_controller_launch_supervisor().discard_candidate(
          *prepared_controller_launch));
  }

// A failed fence keeps engine/runtime pins, but its uninstalled process
  // has no active owner. Borrowed and already-adopted launches remain owned.
  void Composition::discard_unadopted_controller_launches() {
    if (prepared_controller_launch && !controller_launch_adopted)
      static_cast<void>(host_controller_launch_supervisor().discard_candidate(
          *prepared_controller_launch));
    for (auto &peer : participant_compositions)
      peer->discard_unadopted_controller_launches();
  }

[[nodiscard]] core::ResourceAddressedExecutionKernel *
  Composition::active_addressed_kernel() const noexcept {
    if (cell_runtime != nullptr) {
      return &cell_runtime->addressed_kernel();
    }
    return runtime != nullptr ? runtime->cell_addressed_kernel : nullptr;
  }

[[nodiscard]] std::pair<core::ControllableComponentId, std::string>
Composition::owner_key() const {
  return {controllable_component_id,
          direct_control_gripper_binding.has_value()
              ? direct_control_gripper_binding->value().command_target_id.value()
              : std::string()};
}

[[nodiscard]] const void *Composition::component_runtime_identity() const noexcept {
  if (component_runtime_pins)
    return component_runtime_pins.get();
  if (runtime)
    return runtime.get();
  if (gripper_runtime)
    return gripper_runtime.get();
  if (io_provider_drivers && !io_provider_drivers->empty())
    return io_provider_drivers.get();
  // An adapter-only component (e.g. a sensor) is its adapter.
  return component_adapter.get();
  }

[[nodiscard]] std::vector<core::RuntimeUnitEpochBindingDTO>
  Composition::host_runtime_unit_epochs() const {
  std::vector<core::RuntimeUnitEpochBindingDTO> epochs;
  if (runtime != nullptr)
    epochs = runtime->motion_binding.value().runtime_unit_epochs;
  else if (gripper_runtime != nullptr)
    // binding() returns a value; copy its epoch list so callers never retain
    // a reference into that temporary.
    epochs = gripper_runtime->binding().value().runtime_unit_epochs;
  if (io_provider_drivers && !io_provider_drivers->empty()) {
    for (const auto &driver : *io_provider_drivers) {
      Require(driver != nullptr, "I/O component lost its actual driver");
      epochs.push_back(driver->runtime_unit_epoch());
    }
    const auto less = [](const auto &a, const auto &b) {
      return std::tie(a.runtime_unit_id, a.runtime_epoch) <
             std::tie(b.runtime_unit_id, b.runtime_epoch);
    };
    std::sort(epochs.begin(), epochs.end(), less);
    epochs.erase(std::unique(epochs.begin(), epochs.end()), epochs.end());
  }
  Require(!epochs.empty(),
          "native component has no runtime-unit identity source");
  return epochs;
  }

[[nodiscard]] std::vector<core::RuntimeParticipantExecutionRegistration>
  Composition::component_registrations() const {
  std::vector<core::RuntimeParticipantExecutionRegistration> result;
  if (runtime != nullptr)
    result = RetainedComponentOwner(runtime).registrations();
  else if (gripper_runtime != nullptr)
    result = RetainedComponentOwner(gripper_runtime).registrations();
  else
    Require((io_provider_drivers && !io_provider_drivers->empty()) || component_adapter,
            "native component has no execution registration owner");
  return result;
  }

Composition::Composition(
      core::ControllableComponentId selected_component_id,
      std::shared_ptr<const deployment::RetainedBundle> selected_bundle,
      std::shared_ptr<const deployment::ProgramBindingContract>
          selected_program,
      std::shared_ptr<const deployment::ProgramBinding> selected_binding,
      std::shared_ptr<const deployment::ProgramBinding>
          selected_direct_control_binding,
      std::shared_ptr<const deployment::ProgramBinding>
          selected_direct_control_gripper_program_binding,
      std::optional<core::RuntimeParticipantBinding>
          selected_direct_control_motion_binding,
      std::optional<core::RuntimeParticipantBinding>
          selected_direct_control_gripper_binding,
      std::optional<core::JointLimitsDTO> selected_direct_control_joint_limits,
      CanonicalValue selected_direct_control_motion_descriptor,
      CanonicalValue selected_direct_control_gripper_descriptor,
      std::shared_ptr<const RetainedPlanningModelStage> selected_stage,
      std::shared_ptr<RetainedExecutionHost> selected_runtime,
      core::ProjectionRevisionDTO selected_projection,
      core::ActiveBundlePublicationGeneration selected_generation,
      std::optional<core::ProgramTargetReferenceDTO> selected_status_motion_target,
      std::optional<core::ProgramTargetReferenceDTO> selected_status_gripper_target)
      : ExecutionProduct(std::move(selected_bundle), std::move(selected_program),
                         std::move(selected_binding), std::move(selected_projection), selected_generation),
        controllable_component_id(std::move(selected_component_id)),
        direct_control_binding(std::move(selected_direct_control_binding)),
        direct_control_gripper_program_binding(
            std::move(selected_direct_control_gripper_program_binding)),
        direct_control_motion_binding(
            std::move(selected_direct_control_motion_binding)),
        direct_control_gripper_binding(
            std::move(selected_direct_control_gripper_binding)),
        direct_control_joint_limits(
            std::move(selected_direct_control_joint_limits)),
        direct_control_motion_descriptor(
            std::move(selected_direct_control_motion_descriptor)),
        direct_control_gripper_descriptor(
            std::move(selected_direct_control_gripper_descriptor)),
        stage(std::move(selected_stage)), runtime(std::move(selected_runtime)),
        status_motion_target(
            std::move(selected_status_motion_target)),
        status_gripper_target(
            std::move(selected_status_gripper_target)) {}

ExecutionProduct *ExecutionCompositionAccess::product() const {
  Require(!current || !logical_product, "cell product has conflicting physical/logical owners");
  return current ? static_cast<ExecutionProduct*>(current) : logical_product.get();
}

void BindHostIoRuleEvidenceProcessor(
    ExecutionProduct &product,
    const std::shared_ptr<ExecutionCompositionAccess> &actual_access) {
  if (!product.io_signal_runtime ||
      product.io_signal_runtime->has_rule_evidence_processor())
    return;
  Require(actual_access != nullptr, "I/O evidence has no actual cell access owner");
  product.io_signal_runtime->SetRuleEvidenceProcessor(
      [weak = std::weak_ptr(actual_access)]() -> core::Result<bool> {
        const auto access = weak.lock();
        if (!access)
          return core::Result<bool>::Ok(false);
        // No composition lock: the stable cell Kernel is destroyed only after
        // the scheduler drain that waits for this task; it owns its I/O services.
        auto *kernel = access->addressed_kernel.load(std::memory_order_acquire);
        if (!kernel)
          return core::Result<bool>::Ok(false);
        const auto processed = kernel->ProcessIoRuleEvidence();
        if (!processed.ok())
          return core::Result<bool>::Err(processed.error());
        return core::Result<bool>::Ok(true);
      },
      [weak = std::weak_ptr(actual_access)](
          const std::shared_ptr<core::IIoSignalService> &service,
          std::span<const core::InterruptSourceId> sources,
          bool disabled) -> core::Result<void> {
        const auto access = weak.lock();
        if (!access)
          return core::Result<void>::Err(core::MakeError("invalid_state_transition"));
        std::shared_lock lock(access->mutex);
        auto *kernel = access->addressed_kernel.load(std::memory_order_acquire);
        if (!kernel)
          return core::Result<void>::Err(core::MakeError("invalid_state_transition"));
        return kernel->SetGlobalIoSourcesPlannedDisabled(service, sources, disabled);
      });
}

void ExecutionCompositionAccess::detach_addressed_owner() {
  // Existing callbacks take this same shared lock through their Kernel call.
  // Acquiring it exclusively drains those calls before clearing the pointers.
  std::unique_lock lock(mutex);
  addressed_kernel.store(nullptr, std::memory_order_release);
  operation_journal.store(nullptr, std::memory_order_release);
  if (auto *selected = product(); selected && selected->io_signal_runtime)
    selected->io_signal_runtime->DetachRuleEvidenceProcessor();
}

std::vector<core::CoordinatedComponent> CoordinatedComponentsOf(const Composition *cell) {
  std::vector<core::CoordinatedComponent> components;
  if (cell == nullptr) return components;
  // An owner comes before its arm member (its composition
  // builds it), and every member carries its owner and role. The owner of a
  // robot controller with its arm deactivated is a view of its own (its adapter is
  // the view's).
  const auto add = [&](const Composition &view) {
    if (view.owner_component) {
      components.push_back(*view.owner_component);
      components.back().owner = true;
    }
    if (view.component_adapter &&
        !(view.owner_component &&
          view.owner_component->component_id == view.controllable_component_id.value()))
      components.push_back({view.controllable_component_id.value(), view.component_adapter,
                            view.owner_id, view.member_role});
    if (view.io_provider_drivers)
      for (const auto &driver : *view.io_provider_drivers)
        if (driver)
          components.push_back(
              {driver->domain().provider()->provider.controllable_component_id.value(), driver,
               view.owner_id, view.member_role});
  };
  add(*cell);
  for (const auto &participant : cell->participant_compositions)
    if (participant) add(*participant);
  return components;
}

std::shared_ptr<const core::CellModelStateSources> CellModelStateSourcesOf(
    const std::span<const CellFrameStateSource> sources,
    const deployment::CellKinematicIndex &index,
    const std::function<std::shared_ptr<const core::ComponentStreamStaleFlag>(
        const core::ControllableComponentId &)> &stream_stale) {
  auto result = std::make_shared<core::CellModelStateSources>();
  result->reserve(sources.size());
  for (const auto &source : sources) {
    if (source.frame_source.coordinate_authority !=
            RetainedSceneFrameCoordinateAuthority::kRequiredPublication ||
        source.numeric_publication == nullptr)
      continue;
    const auto &component = source.frame_source.context.controllable_component_id;
    auto &row = result->emplace_back(core::CellModelStateSource{
        component, source.numeric_publication, stream_stale ? stream_stale(component) : nullptr});
    if (source.gripper) {
      // The applied flange selection also resolves passive brackets. Only
      // associate a gripper that has an actual coordinate publication.
      for (const auto &candidate : sources) {
        if (candidate.gripper) continue;
        const auto &robot = candidate.frame_source.context.controllable_component_id;
        const auto *tool = index.tool_on(robot, "flange");
        if (tool && *tool == component) {
          row.gripper_of = robot;
          break;
        }
      }
    }
  }
  return result;
}

std::vector<std::jthread> ExecutionCompositionAccess::replace_current(
    Composition *replacement) {
    HostRobotTcpReaders readers;
    const auto stage = [&](const Composition &composition) {
      if (composition.staged_robot_tcp_reader)
        readers.emplace(composition.controllable_component_id,
                        composition.staged_robot_tcp_reader);
    };
    if (replacement != nullptr) {
      stage(*replacement);
      for (const auto &participant : replacement->participant_compositions)
        stage(*participant);
    }
    // Caller holds mutex exclusively and keeps the predecessor alive. A new
    // Program/Scene publication may still use the same physical controllers;
    // only a controller actually retired by the component delta loses its
    // observed-state source. Waking a retained channel would falsely report
    // a controller disconnect to readers waiting on that stable source.
    if (current != nullptr && current != replacement) {
      std::set<const RetainedExecutionHost *> retained_motion;
      std::set<const RetainedGripperRuntime *> retained_grippers;
      const auto include_retained = [&](const Composition &composition) {
        if (composition.runtime != nullptr)
          retained_motion.insert(composition.runtime.get());
        if (composition.gripper_runtime != nullptr)
          retained_grippers.insert(composition.gripper_runtime.get());
      };
      if (replacement != nullptr) {
        include_retained(*replacement);
        for (const auto &participant : replacement->participant_compositions)
          include_retained(*participant);
      }
      const auto wake_if_retired = [&](const Composition &composition) {
        if (composition.runtime != nullptr &&
            !retained_motion.contains(composition.runtime.get())) {
          if (composition.runtime->motion_state_channel != nullptr)
            composition.runtime->motion_state_channel
                ->notify_composition_replaced();
        }
        if (composition.gripper_runtime != nullptr &&
            !retained_grippers.contains(composition.gripper_runtime.get())) {
          if (const auto channel = composition.gripper_runtime->state_channel();
              channel != nullptr)
            channel->notify_composition_replaced();
        }
      };
      wake_if_retired(*current);
      for (const auto &participant : current->participant_compositions)
        wake_if_retired(*participant);
    }
    // The new cell's sources first: the composition is never selected while
    // its robots would still read the previous cell's components.
    cell_model_state->Replace(replacement != nullptr
                                  ? replacement->cell_model_state_sources
                                  : nullptr);
    SelectHostRobotTcps(std::move(readers), [&] { current = replacement; });
    direct_control_targets.Publish(replacement);
    physical_cell.store(replacement != nullptr, std::memory_order_release);
    logical_product.reset();
    if (publish_transport_membership) publish_transport_membership(replacement);
    // The selected cell's components are the ones the
    // component runtime coordinates; removed components no longer count.
    if (!component_runtime) return {};
    return component_runtime->SetComponents(CoordinatedComponentsOf(replacement));
  }

std::vector<std::jthread> ExecutionCompositionAccess::replace_logical_product(
    std::shared_ptr<ExecutionProduct> replacement) {
  // Caller holds mutex exclusively and retains any physical predecessor until
  // its existing retirement checks complete. Reuse those exact notifications.
  Require(!replacement || (replacement->bundle &&
              replacement->bundle->value().cell_graph.controllable_components.empty()),
          "logical cell product contains an actual physical component");
  auto removed = replace_current(nullptr);
  logical_product = std::move(replacement);
  return removed;
}
} // namespace manyforge::roboplan_backend::host_detail
