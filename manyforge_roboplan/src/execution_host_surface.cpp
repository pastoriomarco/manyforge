#include <manyforge_core/io_signal_descriptor.hpp>
#include <manyforge_content_identity/content_identity.hpp>
#include "execution_host_surface.hpp"
#include <manyforge_core/process_diagnostics.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include "direct_control_manual_runs.hpp"
#include <manyforge_roboplan/controller_launch_process.hpp>
#if defined(MANYFORGE_ROS2_CONTROL_EXECUTION_HOST)
#include <manyforge_ros2_control_execution/signal_recorder.hpp>
#include "io_provider_lifecycle_product.hpp"
#endif
#include "execution_host_responses.hpp"
#include "cell_admission_command_codec.hpp"
#include "sealed_program_execution_capture.hpp"
#include "host_io_signal_runtime.hpp"
#include "host_rule_capacities.hpp"
#include <manyforge_roboplan/host_component_stream_health.hpp>
#include <manyforge_roboplan/execution_host_support.hpp>
#include <manyforge_core/io_condition_evaluator.hpp>
#include <manyforge_core/io_rule_outcome_codec.hpp>
#include <manyforge_scene/logical_scene_owner.hpp>
#include "bound_io_changed_outside.hpp"
#include <manyforge_roboplan/io_output_writer.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_core/tcp_selector_codec.hpp>
#include <manyforge_deployment/program_binding.hpp>
#include <manyforge_deployment/program_binding_compiler.hpp>
#include <manyforge_deployment/program_io_condition_compiler.hpp>
#include <manyforge_deployment/io_signal_catalog.hpp>
#include <manyforge_deployment/runtime_program_binding.hpp>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <climits>
#include <cstring>
#include <cstdlib>
#include <stdexcept>
#include <tuple>
#include <iostream>
#include <sstream>
#include <set>
#include <span>
#include <thread>

namespace manyforge::roboplan_backend::host_detail {

namespace {

/// `component_not_found` naming the component a component command addressed.
[[nodiscard]] core::ErrorDTO ComponentNotFound(const std::string_view component_id) {
  link::ErrorDetailsComponentReferenceT details;
  details.component_id = std::string(component_id);
  return core::MakeError("component_not_found", std::move(details));
}

/// `execution_command_invalid` for a read that failed while a command was
/// being served: the failed read's own error is the typed cause.
[[nodiscard]] core::ErrorDTO CommandReadFailed(const core::ErrorDTO &inner) {
  auto error = core::MakeError("execution_command_invalid");
  core::SetCause(error, inner);
  return error;
}

/// The Kernel's `immediate_step: admitted` marker on a refusal.
[[nodiscard]] bool ImmediateStepAdmitted(const core::ErrorDTO &error) {
  const auto *details = core::DetailsOf<link::ErrorDetailsKernelRefusalT>(error);
  return details != nullptr && details->immediate_step.has_value() &&
         *details->immediate_step == link::ErrorDetailsInvalidRequestImmediateStep::admitted;
}

/// `internal_error` of an execution host guard: an invariant the command lane
/// or its dispatch relies on did not hold.
[[nodiscard]] core::ErrorDTO HostGuardFailed() {
  link::ErrorDetailsExecutionTimingT details;
  details.element = "execution_host";
  return core::MakeError("internal_error", core::ErrorReason::command_guard_failed,
                         std::move(details));
}

/// OD-510 (6), C16: what CountHostCapacities counts of the host's
/// capacities (HostCapacities) from the composition the targets reply is
/// written from (frames, joints and planning capabilities of a motion
/// target, the retained descriptors' lists, the I/O and system signal rows,
/// the bindings); the rest comes from the cell graph (HostCapacitiesOf).
struct HostCapacityCounts final {
  std::size_t io_signals{};
  std::size_t system_signals{};
  std::size_t program_bindings{};
  std::size_t rules{};
  /// OD-511 (a): global and node rules (host_rule_capacities.hpp).
  HostRuleCapacities rule_capacities{};
  std::size_t stop_participants{};
  std::size_t component_streams{};
  std::size_t target_frames{};
  std::size_t target_joints{};
  std::size_t planning_capabilities{};
  /// The retained descriptors' lists (CountDescriptor).
  std::size_t target_tcps{};
  std::size_t tcp_contact_bodies{};
  std::size_t target_providers{};
  std::size_t gripper_frames{};
  std::size_t gripper_followers{};
  std::size_t gripper_presets{};
  std::size_t preset_coordinates{};
  std::size_t gripper_description_bytes{};
};

/// The list sizes of one retained target descriptor (the targets reply's
/// `target_descriptor`, fixed at composition) into `counts`.
void CountDescriptor(const CanonicalValue &descriptor, const link::TargetPresentation presentation,
                     HostCapacityCounts &counts) {
  const auto most = [](std::size_t &count, const CanonicalValue::Array &list) {
    count = std::max(count, list.size());
  };
  most(counts.target_providers, Array(Member(descriptor, "contracts"), "supporting_providers"));
  if (presentation == link::TargetPresentation::motion) {
    const auto &tcps = Array(descriptor, "tcps");
    most(counts.target_tcps, tcps);
    for (const auto &tcp : tcps)
      most(counts.tcp_contact_bodies, Array(tcp, "contact_body_role_ids"));
    return;
  }
  if (const auto &description = Member(descriptor, "description"); description.is_string())
    counts.gripper_description_bytes = std::max(counts.gripper_description_bytes, description.as_string().size());
  most(counts.gripper_frames, Array(descriptor, "grip_body_links"));
  most(counts.gripper_frames, Array(descriptor, "auxiliary_frames"));
  most(counts.gripper_followers, Array(descriptor, "mimic_followers"));
  const auto &presets = Array(descriptor, "named_presets");
  most(counts.gripper_presets, presets);
  for (const auto &preset : presets)
    most(counts.preset_coordinates, Array(preset, "coordinates"));
}

/// The carried-object attachments a Scene holds at most (`scene_resources`:
/// one SceneRevision attachment each, engine_link.cpp:354-404): the Scene's
/// byte ceiling (a Commit past it is refused `scene_too_large`) over the
/// smallest attachment its canonical encoding can write
/// (logical_scene_codec_internal.cpp `Attachment`): one-byte ids, a cell
/// carrier frame, a zero pose, no touch roles, and its separating comma:
/// 341 bytes. The attachment's carried object row is not counted, so the
/// bound is safe (393216 / 341 = 1153).
inline constexpr std::size_t kSmallestEncodedSceneAttachmentBytes = 341U;
inline constexpr std::size_t kMaximumSceneAttachments =
    scene::kMaximumLogicalSceneSnapshotBytes / kSmallestEncodedSceneAttachmentBytes;

/// The host's capacities of `graph` with the counts CountHostCapacities made.
[[nodiscard]] HostCapacities HostCapacitiesOf(const std::uint64_t publication_generation,
                                              const core::CellGraphDTO &graph, const HostCapacityCounts &counts) {
  std::size_t participant_resources = 0U;
  std::size_t component_targets = 0U;
  std::set<std::string> resources;
  for (const auto &component : graph.controllable_components) {
    std::set<std::string> own_resources;
    std::set<std::string> own_targets;
    for (const auto &binding : graph.control_bindings) {
      if (binding.controllable_component_id != component.controllable_component_id)
        continue;
      own_targets.insert(binding.command_target_id.value());
      for (const auto &resource : binding.resource_bindings) {
        own_resources.insert(resource.resource_id.value());
        resources.insert(resource.resource_id.value());
      }
    }
    participant_resources = std::max(participant_resources, own_resources.size());
    component_targets = std::max(component_targets, own_targets.size());
  }
  HostCapacities c;
  c.publication_generation = publication_generation;
  c.components = graph.controllable_components.size();
  c.participants = graph.controllable_components.size();
  c.participant_resources = participant_resources;
  c.resources = resources.size();
  c.io_signals = counts.io_signals;
  c.rules = counts.rules;
  c.rule_read_keys = counts.rule_capacities.rule_read_keys;
  c.rule_inputs = counts.rule_capacities.rule_inputs;
  c.stop_participants = counts.stop_participants;
  c.component_streams = counts.component_streams;
  c.scene_resources = kMaximumSceneAttachments;
  c.component_targets = component_targets;
  c.program_bindings = counts.program_bindings;
  c.system_signals = counts.system_signals;
  c.target_frames = counts.target_frames;
  c.target_joints = counts.target_joints;
  c.planning_capabilities = counts.planning_capabilities;
  c.control_domains = graph.control_domains.size();
  c.target_tcps = counts.target_tcps;
  c.tcp_contact_bodies = counts.tcp_contact_bodies;
  c.target_providers = counts.target_providers;
  c.gripper_frames = counts.gripper_frames;
  c.gripper_followers = counts.gripper_followers;
  c.gripper_presets = counts.gripper_presets;
  c.preset_coordinates = counts.preset_coordinates;
  c.gripper_description_bytes = counts.gripper_description_bytes;
  return c;
}

[[nodiscard]] flatbuffers::Offset<link::HostRuntimeCapacities> WriteHostRuntimeCapacities(
    flatbuffers::FlatBufferBuilder &fbb, const HostCapacities &c) {
  link::HostRuntimeCapacitiesBuilder capacities(fbb);
  capacities.add_components(c.components);
  capacities.add_participants(c.participants);
  capacities.add_participant_resources(c.participant_resources);
  capacities.add_resources(c.resources);
  capacities.add_io_signals(c.io_signals);
  capacities.add_rules(c.rules);
  capacities.add_rule_read_keys(c.rule_read_keys);
  capacities.add_rule_inputs(c.rule_inputs);
  capacities.add_stop_participants(c.stop_participants);
  capacities.add_component_streams(c.component_streams);
  capacities.add_scene_resources(c.scene_resources);
  capacities.add_component_targets(c.component_targets);
  capacities.add_program_bindings(c.program_bindings);
  capacities.add_system_signals(c.system_signals);
  capacities.add_target_frames(c.target_frames);
  capacities.add_target_joints(c.target_joints);
  capacities.add_planning_capabilities(c.planning_capabilities);
  capacities.add_control_domains(c.control_domains);
  capacities.add_target_tcps(c.target_tcps);
  capacities.add_tcp_contact_bodies(c.tcp_contact_bodies);
  capacities.add_target_providers(c.target_providers);
  capacities.add_gripper_frames(c.gripper_frames);
  capacities.add_gripper_followers(c.gripper_followers);
  capacities.add_gripper_presets(c.gripper_presets);
  capacities.add_preset_coordinates(c.preset_coordinates);
  capacities.add_gripper_description_bytes(c.gripper_description_bytes);
  capacities.add_rule_catalog_keys(c.rule_catalog_keys);
  return capacities.Finish();
}

/// OD-650 round 4: the rule catalog `product` installs (its compiled global
/// rules; none: an empty, complete catalog), with its Applied identities.
[[nodiscard]] HostRuleCatalog RuleCatalogOf(const ExecutionProduct &product) {
  HostRuleCatalog catalog;
  catalog.retained_bundle_id = product.bundle->retained_bundle_id().value();
  catalog.graph_revision = product.bundle->value().cell_graph.graph_revision.value();
  if (product.program_binding != nullptr)
    catalog.program_binding_id = product.program_binding->program_binding_id().value();
  if (product.compiled_global_io_rules != nullptr) {
    std::set<std::string> keys;
    for (const auto &rule : product.compiled_global_io_rules->rules) {
      catalog.rule_ids.push_back(rule.policy_id.value());  // sorted and unique (the Kernel's check)
      for (auto &key : core::GlobalRuleReadKeys(rule))
        keys.insert(std::move(key));
    }
    catalog.read_keys.assign(keys.begin(), keys.end());
  }
  return catalog;
}

[[nodiscard]] flatbuffers::Offset<link::RuleCatalogSnapshot> WriteRuleCatalog(flatbuffers::FlatBufferBuilder &fbb,
                                                                              const HostRuleCatalog &catalog) {
  const auto strings = [&fbb](const std::vector<std::string> &rows) {
    std::vector<flatbuffers::Offset<flatbuffers::String>> offsets;
    offsets.reserve(rows.size());
    for (const auto &row : rows)
      offsets.push_back(fbb.CreateString(row));
    return fbb.CreateVector(offsets);
  };
  const auto bundle = fbb.CreateString(catalog.retained_bundle_id);
  const auto graph = fbb.CreateString(catalog.graph_revision);
  const auto binding = catalog.program_binding_id ? fbb.CreateString(*catalog.program_binding_id)
                                                  : flatbuffers::Offset<flatbuffers::String>{};
  const auto rule_ids = strings(catalog.rule_ids);
  const auto read_keys = strings(catalog.read_keys);
  return link::CreateRuleCatalogSnapshot(fbb, bundle, graph, binding, rule_ids, read_keys);
}

/// OD-470 (ax): the answering thread's one reply encoder (a socket thread or
/// a deferred lane), cleared for each reply; its storage is kept between
/// replies. Each use finishes its reply before the next begins.
[[nodiscard]] flatbuffers::FlatBufferBuilder &ReplyBuilder() noexcept {
  thread_local flatbuffers::FlatBufferBuilder fbb;
  fbb.Clear();
  return fbb;
}

[[nodiscard]] bool IsQualifiedProviderOnlyView(const Composition &owner) {
  // An adapter-only component (e.g. a sensor) has no physical
  // observation either.
  if (!owner.runtime && !owner.gripper_runtime && owner.component_adapter &&
      !(owner.io_provider_drivers && !owner.io_provider_drivers->empty()))
    return true;
  return !owner.runtime && !owner.gripper_runtime &&
         !owner.direct_control_motion_binding &&
         !owner.direct_control_gripper_binding && owner.bundle &&
         owner.io_provider_drivers && !owner.io_provider_drivers->empty() &&
         owner.component_runtime_pins &&
         owner.component_runtime_pins->matches(
             owner.runtime, owner.gripper_runtime, owner.io_provider_drivers) &&
         IsProviderOnlyNativeComponent(owner.bundle->value().cell_graph,
                                       owner.controllable_component_id);
}

class CollisionLeaseRelease final {
public:
  CollisionLeaseRelease(core::ICollisionWorldSnapshotPublisher &publisher,
                        core::ProjectionLeaseId lease_id)
      : publisher_(publisher), lease_id_(std::move(lease_id)) {}
  ~CollisionLeaseRelease() {
    publisher_.release_scene_snapshot_lease_inventory(lease_id_);
  }
  CollisionLeaseRelease(const CollisionLeaseRelease &) = delete;
  CollisionLeaseRelease &operator=(const CollisionLeaseRelease &) = delete;

private:
  core::ICollisionWorldSnapshotPublisher &publisher_;
  core::ProjectionLeaseId lease_id_;
};

/// Manager publication of one gripper's grasp-lost level:
/// recorded in the host store, then delivered to the composed source.
ReplyOutcome
CarriedObjectLostResponse(const CarriedObjectLostSetRequest &request, flatbuffers::FlatBufferBuilder &fbb) {
  std::optional<HostCarriedObjectLostSignals::Loss> loss;
  if (request.level)
    loss = HostCarriedObjectLostSignals::Loss{
        request.controllable_component_id, request.command_target_id,
        *request.carried_object_attachment_id, *request.scene_resource_id,
        request.set_key, *request.loss_event_id};
  const auto refused = host_carried_object_lost_signals().Publish(
      request.controllable_component_id, request.command_target_id,
      std::move(loss));
  // The level is recorded either way; a refused delivery is reported.
  const auto publication_error = refused ? typed_values::WriteLinkError(fbb, *refused)
                                         : flatbuffers::Offset<link::LinkError>();
  return Ok(link::Reply::set_carried_object_lost,
            link::CreateSetCarriedObjectLostReply(fbb, request.level, publication_error));
}

/// The host's carried-object losses, read once (memory only).
struct CarriedObjectLossFacts {
  /// The last loss per gripper and key (coalescing).
  std::vector<HostCarriedObjectLostSignals::LastLoss> last_losses =
      host_carried_object_lost_signals().LastLosses();
  /// Every lost attachment of this host.
  std::vector<HostCarriedObjectLostSignals::Loss> losses = host_carried_object_lost_signals().Losses();
};

flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::CarriedObjectLastLoss>>>
WriteCarriedObjectLastLosses(flatbuffers::FlatBufferBuilder &fbb, const CarriedObjectLossFacts &facts) {
  std::vector<flatbuffers::Offset<link::CarriedObjectLastLoss>> rows;
  rows.reserve(facts.last_losses.size());
  for (const auto &last : facts.last_losses) {
    const auto target = fbb.CreateString(last.command_target_id.value());
    const auto component = fbb.CreateString(last.controllable_component_id.value());
    const auto event = fbb.CreateString(last.loss_event_id);
    rows.push_back(link::CreateCarriedObjectLastLoss(fbb, target, component, event, fbb.CreateString(last.set_key)));
  }
  return fbb.CreateVector(rows);
}

flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::CarriedObjectLostSignal>>>
WriteCarriedObjectLostSignals(flatbuffers::FlatBufferBuilder &fbb, const CarriedObjectLossFacts &facts) {
  std::vector<flatbuffers::Offset<link::CarriedObjectLostSignal>> rows;
  rows.reserve(facts.losses.size());
  for (const auto &loss : facts.losses) {
    const auto attachment = fbb.CreateString(loss.carried_object_attachment_id);
    const auto target = fbb.CreateString(loss.command_target_id.value());
    const auto component = fbb.CreateString(loss.controllable_component_id.value());
    const auto event = fbb.CreateString(loss.loss_event_id);
    const auto resource = fbb.CreateString(loss.scene_resource_id);
    const auto set_key = loss.set_key ? fbb.CreateString(*loss.set_key) : flatbuffers::Offset<flatbuffers::String>();
    const auto signal =
        fbb.CreateString(deployment::CarriedObjectLostSignalName(loss.command_target_id.value()));
    rows.push_back(link::CreateCarriedObjectLostSignal(fbb, attachment, target, component, true, event, resource,
                                                       set_key, signal));
  }
  return fbb.CreateVector(rows);
}

/// The descriptor row of the robot's End-effector TCP (its `default`);
/// null when the robot has none. Joint moves need no TCP.
const CanonicalValue *DefaultTcpRow(const CanonicalValue &descriptor) {
  const auto *tcps = descriptor.find_object_member("tcps");
  Require(tcps != nullptr && tcps->is_array(),
          "direct-control descriptor has no TCP list");
  for (const auto &tcp : tcps->as_array()) {
    if (tcp.find_object_member("default")->as_bool())
      return &tcp;
  }
  return nullptr;
}

} // namespace

ManagedExecutionSurfaceControl::ManagedExecutionSurfaceControl(
      std::filesystem::path selected_run_root,
      ExecutionCompositionAccess *selected_composition_access,
      component_manager::detail::ManagerLivenessCommandAdmission
          *selected_manager_liveness_admission,
      core::ApplicationStartId selected_application_start_id, RequestKeyMinter *selected_request_keys)
      : run_root(std::move(selected_run_root)),
        composition_access(selected_composition_access),
        manager_liveness_admission(selected_manager_liveness_admission),
        application_start_id(selected_application_start_id), request_keys(selected_request_keys) {}

ExecutionCommandSurface::ExecutionCommandSurface(
      std::filesystem::path run_root,
      ExecutionCompositionAccess &composition_access,
      component_manager::detail::ManagerLivenessCommandAdmission
          &manager_liveness_admission,
      core::ApplicationStartId application_start_id,
      std::filesystem::path manager_run_root, RequestKeyMinter &request_keys,
      const UrgentLinkFds urgent_links)
      : application_start_id_(application_start_id),
        start_id_text_(core::FormatApplicationStartId(application_start_id).data(), 16U),
        manager_run_root_(std::move(manager_run_root)),
        composition_access_(composition_access),
        manager_liveness_admission_(manager_liveness_admission),
        request_keys_(request_keys),
        host_lock_(run_root), command_socket_(run_root, kSocketFileName),
        observation_socket_(run_root, kObservationSocketFileName),
        component_socket_(run_root, kComponentSocketFileName),
        engine_link_socket_(run_root, engine_link::kExecutionEngineSocketName),
        engine_link_(engine_link::kExecutionHostReceiver, start_id_text_,
                     [this](engine_link::ReceivedRequest request) {
                       RouteEngineRequest(std::move(request));
                     },
                     // OD-456: the engine's baseline once the link is held.
                     [this] { engine_facts_.Resync(); }),
        engine_facts_(
            EngineFactSource(),
            engine_facts::Sink{
                [this](std::string frame) { return engine_link_.Send(std::move(frame)); },
                [this](const std::uint32_t subject, std::string frame) {
                  return engine_link_.Publish(subject, std::move(frame));
                },
                [this](const std::uint32_t subject, const std::uint32_t edge_capacity) {
                  engine_link_.DeclareSubject(subject, edge_capacity);
                },
                [this](const std::uint32_t subject) { return engine_link_.SubjectPending(subject); },
                [this](const std::size_t frames) { engine_link_.AddFrameSlots(frames); },
                [this](const std::size_t frames) { engine_link_.RemoveFrameSlots(frames); }},
            // F5's frames: the Kernel's Stop-ring records `R`, the stable
            // Kernel's `request_replay_capacity` (one source, C16).
            engine_facts::Capacities{kKernelRequestReplayCapacity}),
        engine_elements_(
            engine_host_,
            engine_elements::FactHooks{
                [this](const std::uint64_t request_id, const std::uint64_t operation_id) {
                  engine_facts_.BindOperation(request_id, operation_id);
                },
                [this](const std::uint64_t request_id, engine_facts::WatchRead read) {
                  engine_facts_.BindWatch(request_id, std::move(read));
                },
                [this](const std::uint64_t request_id, std::string job_id) {
                  engine_facts_.BindPlanningJob(request_id, std::move(job_id));
                },
                [this](const std::uint64_t run, engine_facts::ReadyProbe probe) {
                  engine_facts_.NoteValueSourcePending(run, std::move(probe));
                },
                [this](const std::uint64_t run, const std::uint32_t nodes) { engine_facts_.OpenRun(run, nodes); },
                [this](const std::uint64_t run) { engine_facts_.CloseRun(run); },
                // R4: an open run's routes' frame slots (the elements count them).
                [this](const std::size_t frames) { engine_link_.AddFrameSlots(frames); },
                // Released after `close_run`'s result, in the publisher's order.
                [this](const std::size_t frames) { engine_facts_.ReleaseFrameSlots(frames); },
                // OD-470 (bg) 111: answered on the publisher thread, after the
                // subjects' kinds' facts (R1).
                [this](engine_routing::RoutedRequest request, engine_routing::Reply reply) {
                  auto answer = std::make_shared<engine_routing::Reply>(std::move(reply));
                  engine_facts_.CurrentFacts(request.request.request_id(),
                                             *request.frame().body_as_run_current_facts(),
                                             [answer](std::string frame) { return answer->Result(std::move(frame)); });
                },
                [this](const std::uint64_t id, const link::PreparationDiscardReason reason) {
                  engine_facts_.PreparationDiscarded(id, reason);
                },
                [this](std::uint64_t id, link::P2BlendStatus status, std::optional<link::P2BlendReasonT> reason) {
                  engine_facts_.BlendStatus(id, status, std::move(reason));
                },
                [this](std::uint64_t id, link::P2BlendReasonCode reason, std::string node,
                       std::optional<link::ErrorReason> error_reason) {
                  engine_facts_.BlendNotPossible(id, reason, std::move(node), error_reason);
                }},
            core::execution_event_change_signal()),
        engine_router_(
            engine_routing::EngineRequestRouter::Sink{
                // `accepted` to the link at once; results and refusals are
                // sequenced with the facts by the publisher (R1, R3, R4).
                [this](std::string frame) { return engine_facts_.Answer(std::move(frame)); },
                [this](const std::uint64_t id, const engine_link::LinkErrorIn &error) {
                  return engine_facts_.Refuse(id, error);
                },
                // O10: the device's component fault, published by the host
                // tick (the reconciliation lane's Refresh).
                [this](const std::string &component_id) {
                  composition_access_.engine_line_stalls->Mark(component_id);
                },
                [this](const std::string &component_id) {
                  composition_access_.engine_line_stalls->Clear(component_id);
                },
                // Like every accepted frame, this goes straight to the link
                // in producer order. Only terminal results wait for facts.
                [this](const engine_link::SelectionAnswer &selection) {
                  return engine_link_.SendSelection(selection);
                }},
            engine_elements_.Handlers(),
            engine_routing::PlannerPoolWorkers()) {
    engine_elements_.Attach(engine_router_);
    if (!lane_wake_) {
      FailErrno("create execution lane wake");
    }
    if (!held_stop_reads_.wake) {
      FailErrno("create held Stop read wake");
    }
    held_stop_reads_.handed.reserve(kObservationLaneClientCapacity);
    // OD-541 (1): the surface owns the urgent links' host ends from here.
    // C16, C17: each link's socket buffers hold its structural frames known
    // at startup (the Manager's planned Halt; Headless's disk Halt and speed
    // slot; one engine Stop route); the counts derived at Apply and run open
    // are checked against the same measured capacity there.
    const std::array<std::pair<int, std::size_t>, 3> links{
        {{urgent_links.manager, 1U}, {urgent_links.headless, 2U}, {urgent_links.engine, 1U}}};
    for (std::size_t index = 0U; index < links.size(); ++index) {
      auto &link = urgent_links_[index];
      link.producer = static_cast<link::UrgentProducer>(index);
      if (links[index].first < 0) continue;
      link.fd = FileDescriptor(links[index].first);
      if (auto refusal = UrgentLinkCapacityRefusal(link.fd.get(), links[index].second, link.producer))
        throw core::TypedError(std::move(*refusal));
    }
  }

int ExecutionCommandSurface::Run(const std::stop_token stop_token) {
    static_cast<void>(ThreadStopReader());
    const std::stop_callback wake_on_stop(stop_token, [this] { WakeLanes(); });
    // OD-541 (6): Stop and speed from the Manager, Headless and the engine.
    std::jthread urgent_links_thread([this](std::stop_token stop_token) {
      ::pthread_setname_np(::pthread_self(), "mf_urgent_links");
      RunUrgentLinks(stop_token);
    });
    // Speed changes from the urgent links; never behind planning, Submit or disk.
    std::jthread runtime_scale_thread([this](std::stop_token stop_token) {
      ::pthread_setname_np(::pthread_self(), "mf_scale_lane");
      RunDeferredLane(runtime_scale_lane_, stop_token);
    });
    // Held Stop reads (OD-499 (48)): answered on the Kernel's change, off
    // the observation lane (W2-STOP-1).
    std::jthread held_stop_read_thread([this](std::stop_token stop_token) {
      ::pthread_setname_np(::pthread_self(), "mf_stop_reads");
      RunHeldStopReads(stop_token);
    });
    std::jthread stop_change_thread([this](std::stop_token stop_token) {
      ::pthread_setname_np(::pthread_self(), "mf_stop_change");
      RunStopChangeWaiter(stop_token);
    });
    std::jthread observation_thread([this](std::stop_token stop_token) {
      ::pthread_setname_np(::pthread_self(), "mf_observe_lane");
      RunObservationLane(stop_token);
    });
    std::jthread component_thread([this](std::stop_token stop_token) {
      ::pthread_setname_np(::pthread_self(), "mf_comp_lane");
      RunComponentLane(stop_token);
    });
    std::jthread reconciliation_thread([this](std::stop_token stop_token) {
      ::pthread_setname_np(::pthread_self(), "mf_recon_lane");
      RunReconciliationLane(stop_token);
    });
    std::jthread submission_ordered_thread(
        [this](std::stop_token stop_token) {
          ::pthread_setname_np(::pthread_self(), "mf_submit_lane");
          RunDeferredLane(submission_ordered_lane_, stop_token);
        });
    std::jthread scene_read_thread([this](std::stop_token stop_token) {
      ::pthread_setname_np(::pthread_self(), "mf_scene_lane");
      RunDeferredLane(scene_read_lane_, stop_token);
    });
    // Output writes wait for the device; never on the ordinary accept thread.
    std::jthread io_output_thread([this](std::stop_token stop_token) {
      ::pthread_setname_np(::pthread_self(), "mf_io_out_lane");
      RunDeferredLane(io_output_lane_, stop_token);
    });
    // Motion-trace snapshots: the ring is copied under its own lock, then
    // encoded and written to the trace store here, off every lane that serves
    // Stop, goals, projections or outputs.
    std::jthread motion_trace_thread([this](std::stop_token stop_token) {
      ::pthread_setname_np(::pthread_self(), "mf_trace_lane");
      RunDeferredLane(motion_trace_lane_, stop_token);
    });
    // The engine's link L1: its reader never executes a line's work; its
    // writer is the link's own thread.
    std::jthread engine_link_thread([this](std::stop_token stop_token) {
      ::pthread_setname_np(::pthread_self(), "mf_engine_link");
      static_cast<void>(ThreadStopReader());
      engine_link_.Run(engine_link_socket_.get(), stop_token);
    });
    // L1's facts (S1.6): woken by the Kernel's change signal, no period.
    engine_facts_.Start();
    // The ends of the engine's opened requests (S1.7): same signal.
    engine_elements_.Start();
    LaneConnections connections(CommandLane::kOrdinary);
    while (g_stop_requested == 0 && !stop_token.stop_requested() &&
           !reconciliation_lane_failed_.load(std::memory_order_acquire) &&
           !urgent_link_failed_.load(std::memory_order_acquire)) {
      int ready = -1;
      do {
        ready = WaitForLane(command_socket_.get(), CommandLane::kOrdinary, connections);
      } while (ready < 0 && errno == EINTR && g_stop_requested == 0 &&
               !stop_token.stop_requested() &&
               !reconciliation_lane_failed_.load(std::memory_order_acquire) &&
               !urgent_link_failed_.load(std::memory_order_acquire));
      if (g_stop_requested != 0 || stop_token.stop_requested() ||
          reconciliation_lane_failed_.load(std::memory_order_acquire) ||
          urgent_link_failed_.load(std::memory_order_acquire)) {
        break;
      }
      if (ready < 0) {
        FailErrno("poll execution command socket");
      }
      const short revents = connections.descriptors[0].revents;
      ServeLaneTurn(command_socket_, CommandLane::kOrdinary, connections,
                    stop_token);
      if ((revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
        throw core::TypedError(HostGuardFailed());
      }
      if (urgent_link_failed_.load(std::memory_order_acquire)) {
        break;
      }
      if (component_socket_failed_.load(std::memory_order_acquire)) {
        throw core::TypedError(HostGuardFailed());
      }
    }
    reconciliation_thread.request_stop();
    urgent_links_thread.request_stop();
    observation_thread.request_stop();
    component_thread.request_stop();
    submission_ordered_thread.request_stop();
    scene_read_thread.request_stop();
    io_output_thread.request_stop();
    motion_trace_thread.request_stop();
    runtime_scale_thread.request_stop();
    engine_link_thread.request_stop();
    engine_elements_.Stop();
    engine_facts_.Stop();
    engine_link_thread.join();
    submission_ordered_thread.join();
    scene_read_thread.join();
    io_output_thread.join();
    motion_trace_thread.join();
    runtime_scale_thread.join();
    reconciliation_thread.join();
    urgent_links_thread.join();
    observation_thread.join();
    component_thread.join();
    if (reconciliation_lane_failed_.load(std::memory_order_acquire)) {
      std::exception_ptr failure;
      {
        std::lock_guard lock(reconcile_error_mutex_);
        failure = reconciliation_lane_failure_;
      }
      Require(failure != nullptr,
              "execution reconciliation lane failed without an exception");
      std::rethrow_exception(failure);
    }
    // OD-541 (5): a lost urgent link is a component fault that ends the
    // host; the Manager records the application's end (`urgent_link_lost`).
    if (urgent_link_failed_.load(std::memory_order_acquire))
      throw core::TypedError(UrgentLinkLostError());
    Require(!component_socket_failed_.load(std::memory_order_acquire),
            "execution component socket became unavailable");
    return 0;
  }

  [[nodiscard]] CanonicalValue
  ExecutionCommandSurface::DirectControlTargetValue(Composition &composition) const {
    const auto &binding = composition.direct_control_motion_binding->value();
    const auto &limits = *composition.direct_control_joint_limits;
    Require(
        limits.joint_names.size() == binding.resources.size() &&
            limits.position_lower_rad.size() == binding.resources.size() &&
            limits.position_upper_rad.size() == binding.resources.size() &&
            limits.velocity_max_rad_s.size() == binding.resources.size() &&
            (limits.acceleration_max_rad_s2.empty() ||
             limits.acceleration_max_rad_s2.size() == binding.resources.size()),
        "direct-control joint limits cross their retained target");

    CanonicalValue::Array joints;
    joints.reserve(binding.resources.size());
    for (std::size_t index = 0U; index < binding.resources.size(); ++index) {
      const auto &resource = binding.resources[index];
      Require(resource.source_joint_name.has_value() &&
                  resource.coordinate_kind == core::CoordinateKind::kAngular &&
                  limits.joint_names[index] == resource.compiled_resource_name,
              "direct-control joint limits cross their source-local binding");
      joints.emplace_back(CanonicalValue::Object{
          {"max_acceleration_rad_s2",
           limits.acceleration_max_rad_s2.empty()
               ? CanonicalValue(nullptr)
               : CanonicalValue(limits.acceleration_max_rad_s2[index])},
          {"max_position_rad",
           CanonicalValue(limits.position_upper_rad[index])},
          {"max_velocity_rad_s",
           CanonicalValue(limits.velocity_max_rad_s[index])},
          {"min_position_rad",
           CanonicalValue(limits.position_lower_rad[index])},
          {"source_joint_name", CanonicalValue(*resource.source_joint_name)},
      });
    }
    CanonicalValue::Array frame_roles;
    frame_roles.reserve(binding.frame_bindings.size());
    for (const auto &frame : binding.frame_bindings) {
      frame_roles.emplace_back(CanonicalValue::Object{
          {"component_id", CanonicalValue(frame.reference.component_id.value())},
          {"frame_id", CanonicalValue(frame.reference.frame_id.value())}});
    }
    CanonicalValue::Array planning_capabilities;
    for (const auto &path : binding.supporting_capability_provider_paths) {
      planning_capabilities.emplace_back(path.capability_id.value());
    }
    const auto base_frame =
        std::find_if(binding.frame_bindings.begin(),
                     binding.frame_bindings.end(), [](const auto &frame) {
                       return frame.reference.frame_id.value() ==
                              deployment::kDirectControlBaseFrameRoleId;
                     });
    Require(base_frame != binding.frame_bindings.end(),
            "direct-control status has no exact base frame binding");
    // The starting TCP is the End-effector TCP, null without one.
    const auto *default_tcp =
        DefaultTcpRow(composition.direct_control_motion_descriptor);
    CanonicalValue default_tcp_frame(nullptr);
    if (default_tcp != nullptr) {
      const auto *entry = default_tcp->find_object_member("entry");
      Require(entry != nullptr && entry->is_object() &&
                  entry->find_object_member("frame") != nullptr,
              "direct-control default TCP has no exact entry");
      default_tcp_frame = *entry->find_object_member("frame");
    }
    return CanonicalValue(CanonicalValue::Object{
        {"command_target_id",
         CanonicalValue(binding.command_target_id.value())},
        {"base_frame", CanonicalValue(CanonicalValue::Object{
            {"component_id", CanonicalValue(base_frame->reference.component_id.value())},
            {"frame_id", CanonicalValue(base_frame->reference.frame_id.value())}})},
        {"controllable_component_id",
         CanonicalValue(binding.controllable_component_id.value())},
        {"frames", CanonicalValue(std::move(frame_roles))},
        {"joints", CanonicalValue(std::move(joints))},
        {"operation_capability_id",
         CanonicalValue(binding.capability_id.value())},
        {"planning_capability_ids",
         CanonicalValue(std::move(planning_capabilities))},
        {"program_binding_id",
         CanonicalValue(binding.program_binding_id.value())},
        {"program_revision", CanonicalValue(binding.program_revision.value())},
        {"target", CanonicalValue(CanonicalValue::Object{
            {"component_id", CanonicalValue(binding.controllable_component_id.value())},
            {"command_target_id", CanonicalValue(binding.command_target_id.value())}})},
        {"target_descriptor", composition.direct_control_motion_descriptor},
        {"tcp_frame", std::move(default_tcp_frame)},
    });
  }

[[nodiscard]] std::optional<ExecutionCommandSurface::ResolvedObservationOwner>
  ExecutionCommandSurface::ResolveObservationOwner(const core::ProgramBindingId &program_binding_id,
                          const core::ProgramTargetReferenceDTO &target_ref,
                          const core::CapabilityId &capability_id,
                          const bool motion, Composition &composition,
                          ObservationOwnerFailures *failures) const {
    std::optional<ResolvedObservationOwner> match;
    bool ambiguous = false;
    // OD-234: a read of the held run's Binding resolves from that run's capture.
    const auto *kernel = composition.active_addressed_kernel();
    const auto held_run = kernel != nullptr ? kernel->held_program_run_resolution_context()
                                            : core::ProgramRunResolutionContext{};
    const auto inspect = [&](Composition &candidate) {
      // H-6, OD-521 (1): one entry per candidate: its owner, the resolution
      // step that failed and, when that step had an error, the error's code
      // and reason (no nested cause).
      using Phase = link::ErrorDetailsProgramRunCandidatesItemPhase;
      const auto refuse = [&](const Phase phase, const core::ErrorDTO *error = nullptr) {
        if (failures == nullptr)
          return;
        const auto [component_id, target_id] = candidate.owner_key();
        auto item = std::make_unique<link::ErrorDetailsProgramRunCandidatesItemT>();
        item->component_id = component_id.value();
        item->command_target_id = target_id;
        item->phase = phase;
        if (error != nullptr) {
          item->code = error->code;
          item->reason = error->reason;
        }
        failures->run.candidates.push_back(std::move(item));
        failures->step_errors.push_back(error != nullptr ? std::optional(*error) : std::nullopt);
      };
      const auto channel =
          motion ? (candidate.runtime != nullptr
                        ? candidate.runtime->motion_state_channel
                        : nullptr)
                 : (candidate.gripper_runtime != nullptr
                        ? std::dynamic_pointer_cast<RetainedObservedStateChannel>(
                              candidate.gripper_runtime->state_channel())
                        : nullptr);
      if (!channel) {
        refuse(Phase::observation_channel_missing);
        return;
      }
      const auto physical = channel->binding();
      if (!physical.value().control_path.has_value()) {
        refuse(Phase::physical_control_path_missing);
        return;
      }
      std::vector<core::RuntimeParticipantBinding> representatives;
      if (candidate.runtime != nullptr) {
        const auto configuration =
            candidate.runtime->ReadCurrentPublishedRouteConfiguration(
                physical.value().control_path->control_domain_id);
        if (!configuration.ok()) {
          refuse(Phase::current_route_read_failed, &configuration.error());
          return;
        }
        if (!configuration.value()) {
          refuse(Phase::current_route_missing);
          return;
        }
        const auto selected = candidate.runtime->ReadCurrentPhysicalParticipants(
            *configuration.value());
        if (!selected.ok()) {
          refuse(Phase::physical_participants_read_failed, &selected.error());
          return;
        }
        representatives = selected.value();
      } else {
        const auto route = candidate.active_addressed_kernel()
                               ->current_runtime_route_configuration(
                                   physical.value().control_path->control_domain_id);
        if (!route.ok() || !route.value().has_value() ||
            !route.value()->operation_admission_open ||
            route.value()->active_configuration
                    .active_control_configuration_generation !=
                physical.value()
                    .control_path->active_control_configuration_generation ||
            route.value()->active_configuration
                    .active_control_configuration_id !=
                physical.value().control_path->active_control_configuration_id) {
          refuse(Phase::current_route_unqualified, route.ok() ? nullptr : &route.error());
          return;
        }
        // A gripper running as its own component: its current registrations
        // are the command binding and its feedback alias.
        for (const auto &registration : candidate.gripper_runtime->registrations())
          representatives.push_back(registration.binding);
      }
      const auto resolved =
          composition.target_resolver->ResolveObservationTarget(
              program_binding_id, target_ref, capability_id, physical,
              representatives, held_run);
      if (!resolved.ok()) {
        refuse(Phase::sealed_target_resolution_failed, &resolved.error());
        return;
      }
      if (match.has_value()) {
        ambiguous = true;
        return;
      }
      match.emplace(ResolvedObservationOwner{&candidate, channel, physical,
                                             resolved.value()});
    };
    inspect(composition);
    for (const auto &participant : composition.participant_compositions)
      inspect(*participant);
    if (failures != nullptr) failures->ambiguous = ambiguous;
    return ambiguous ? std::nullopt : match;
  }

[[nodiscard]] Composition *
  ExecutionCommandSurface::FindBindingComposition(const core::RuntimeParticipantBindingDTO &binding,
                         Composition &composition) const {
    Composition *match = nullptr;
    bool ambiguous = false;
    const auto inspect = [&](Composition &candidate) {
      const auto same_target = [&](const auto &owned) {
        return owned.value().controllable_component_id ==
                   binding.controllable_component_id &&
               owned.value().command_target_id == binding.command_target_id;
      };
      const bool owns_target =
          (candidate.direct_control_motion_binding.has_value() &&
           same_target(*candidate.direct_control_motion_binding)) ||
          (candidate.direct_control_gripper_binding.has_value() &&
           same_target(*candidate.direct_control_gripper_binding));
      if (!owns_target)
        return;
      if (match != nullptr) {
        ambiguous = true;
        return;
      }
      match = &candidate;
    };
    inspect(composition);
    for (const auto &participant : composition.participant_compositions)
      inspect(*participant);
    return ambiguous ? nullptr : match;
  }

[[nodiscard]] core::Result<core::GripperCommandStatusDTO>
  ExecutionCommandSurface::ReadCurrentGripperStatus(
      Composition &component,
      const core::RuntimeParticipantBinding &observation_binding) const {
    if (component.gripper_runtime == nullptr ||
        component.gripper_runtime->backend() == nullptr ||
        observation_binding.value().controllable_component_id !=
            component.controllable_component_id ||
        observation_binding.value().command_target_id !=
            component.gripper_runtime->binding().value().command_target_id) {
      return core::Result<core::GripperCommandStatusDTO>::Err(
          core::MakeError("gripper_feedback_unavailable",
                          core::ErrorReason::feedback_owner_missing));
    }
    try {
      return core::Result<core::GripperCommandStatusDTO>::Ok(
          component.gripper_runtime->backend()->get_gripper_status(
              observation_binding.value().command_target_id.value()));
    } catch (const std::exception &exception) {
      return core::Result<core::GripperCommandStatusDTO>::Err(
          core::CauseOf(exception, "gripper_feedback_unavailable", "kernel"));
    }
  }

[[nodiscard]] ReplyOutcome
  ExecutionCommandSurface::FrameTransformResponse(const TargetObservationQuery &query,
                         Composition &composition, flatbuffers::FlatBufferBuilder &fbb) const {
    const auto &transform = *query.frame_transform;
    if (composition.scene_frame_resolver == nullptr)
      return RefuseKernel(
          core::MakeError("execution_frame_transform_unavailable",
                          core::ErrorReason::frame_resolver_missing));
    std::optional<core::CollisionWorldLeaseInventory> inventory;
    if (composition.planner_scene_projection != nullptr) {
      inventory = composition.planner_scene_projection
                      ->current_scene_snapshot_lease_inventory();
    } else if (composition.runtime != nullptr &&
               composition.runtime->collision_publisher != nullptr) {
      inventory = composition.runtime->collision_publisher
                      ->current_scene_snapshot_lease_inventory();
    }
    if (!inventory.has_value() || !inventory->logical_scene)
      return RefuseKernel(
          core::MakeError("execution_frame_transform_unavailable",
                          core::ErrorReason::scene_projection_missing));
    const auto now_ns = composition.cell_runtime != nullptr
                            ? composition.cell_runtime->clock()->now()
                        : composition.runtime != nullptr
                            ? composition.runtime->clock->now()
                            : std::int64_t{-1};
    const auto resolved = composition.scene_frame_resolver->ResolveFrameTransform(
        RetainedSceneFrameTransformQuery{transform.pose, transform.source_frame,
                                         transform.target_frame,
                                         inventory->projection_binding},
        inventory->logical_scene, now_ns);
    if (!resolved.ok())
      return Refuse(resolved.error());
    const auto &frame = resolved.value();
    const auto pose = typed_values::WritePose(fbb, transform.pose);
    const auto binding = fbb.CreateString(query.program_binding_id.value());
    const auto evidence = fbb.CreateVector<flatbuffers::Offset<flatbuffers::String>>(
        frame.resolution_evidence_digests.size(), [&](const std::size_t i) {
          return fbb.CreateString(frame.resolution_evidence_digests[i].value());
        });
    const auto scene_revision = typed_values::WriteSceneRevision(
        fbb, frame.projection_binding.projection_revision.scene_revision);
    const auto schema = fbb.CreateString(std::string_view("manyforge.target_observation.v3"));
    const auto source = typed_values::WriteMotionReference(fbb, transform.source_frame);
    const auto target = typed_values::WriteMotionReference(fbb, transform.target_frame);
    const auto value = typed_values::WritePose(fbb, frame.pose_in_target_frame);
    const auto observation = link::CreateFrameTransformTargetObservation(
        fbb, static_cast<std::uint64_t>(frame.evaluated_at_ns), pose, binding, evidence, scene_revision, schema,
        source.type, source.value, target.type, target.value, value);
    return Ok(link::Reply::query_target,
              link::CreateQueryTargetReply(fbb, link::TargetObservation::frame_transform, observation.Union()));
  }

ReplyOutcome ExecutionCommandSurface::IoSignalQueryResponse(
    const TargetObservationQuery &query, Composition &composition,
    flatbuffers::FlatBufferBuilder &fbb) const {
  const auto observed = ReadBoundIoSignal(query, composition);
  if (!observed.ok())
    return RefuseKernel(observed.error());
  return IoSignalResponse(query, observed.value(), fbb);
}

core::Result<core::IoSignalObservationDTO> ExecutionCommandSurface::ReadBoundIoSignal(
    const TargetObservationQuery &query, Composition &composition) const {
  using Reply = core::Result<core::IoSignalObservationDTO>;
  if (!composition.io_signal_service)
    return Reply::Err(core::MakeError("io_signal_service_unavailable"));
  const deployment::ProgramBinding *binding = nullptr;
  const auto find = [&](const Composition &view) {
    for (const auto &candidate :
         {view.program_binding, view.direct_control_binding,
          view.direct_control_gripper_program_binding}) {
      if (candidate &&
          candidate->program_binding_id() == query.program_binding_id)
        binding = candidate.get();
    }
    for (const auto &candidate : view.direct_control_io_program_bindings)
      if (candidate &&
          candidate->program_binding_id() == query.program_binding_id)
        binding = candidate.get();
  };
  find(composition);
  for (const auto &peer : composition.participant_compositions) {
    if (peer == nullptr)
      throw core::ProblemError("io_composition.component_view", core::ProblemKind::missing);
    find(*peer);
  }
  if (!binding || binding->value().retained_bundle_id !=
                      composition.bundle->retained_bundle_id())
    return Reply::Err(core::MakeError("io_signal_unbound",
                                      core::ErrorReason::io_signal_program_binding_unbound));
  const auto &reference = *query.signal;
  const auto &name = reference.signal_name;
  const auto suffix = core::kChangedOutsideSignalSuffix;
  const bool changed_outside =
      name.size() > suffix.size() && name.ends_with(suffix);
  const auto base_name =
      changed_outside ? name.substr(0, name.size() - suffix.size()) : name;
  const auto &signals = binding->value().signal_bindings;
  const auto signal =
      std::find_if(signals.begin(), signals.end(), [&](const auto &row) {
        return row.reference.component_id == reference.component_id &&
               row.reference.signal_name == base_name;
      });
  if (signal == signals.end())
    return Reply::Err(core::MakeError("io_signal_unbound",
                                      core::ErrorReason::io_signal_not_bound));
  if (changed_outside) {
    if (signal->direction != core::IoSignalDirection::kOutput)
      return Reply::Err(core::MakeError("io_signal_direction_mismatch",
                                        core::ErrorReason::not_output));
  } else if (signal->direction != core::IoSignalDirection::kInput)
    return Reply::Err(core::MakeError("io_signal_direction_mismatch",
                                      core::ErrorReason::not_input));
  const auto observed = composition.io_signal_service->ReadSignal(
      {signal->reference.component_id, signal->reference.signal_name});
  if (!observed.ok())
    return Reply::Err(observed.error());
  if (observed.value().cursor.catalog_generation !=
          composition.publication_generation.value())
    return Reply::Err(core::MakeError(
        "io_signal_catalog_stale", core::ErrorReason::io_signal_service_generation_stale));
  const auto digest =
      core::ComputeIoSignalDescriptorDigest(observed.value().descriptor);
  if (!digest.ok())
    return Reply::Err(digest.error());
  if (digest.value() != signal->signal_descriptor_digest)
    return Reply::Err(core::MakeError(
        "io_signal_catalog_stale", core::ErrorReason::io_signal_descriptor_mismatch));
  if (changed_outside) {
    return host_detail::ReadBoundChangedOutside(*composition.io_signal_service,
        observed.value(), composition.publication_generation.value());
  }
  return observed;
}

ReplyOutcome ExecutionCommandSurface::MockIoInputResponse(
    const MockIoInputSetRequest &request, Composition &composition,
    flatbuffers::FlatBufferBuilder &fbb) const {
  const auto before = ReadBoundIoSignal(request.query, composition);
  if (!before.ok())
    return RefuseKernel(before.error());
  std::shared_ptr<void> transport_admission;
  if (composition_access_.enter_transport_effect) {
    auto acquired = composition_access_.enter_transport_effect(
        before.value().descriptor.signal_id.controllable_component_id.value());
    if (!acquired.ok())
      return RefuseKernel(acquired.error());
    transport_admission = std::move(acquired.value());
  }
  const auto changed =
      SetCompositionMockInput(composition, before.value().descriptor.signal_id,
                              request.expected_source_epoch, request.value);
  if (!changed.ok())
    return RefuseKernel(changed.error());
  const auto &result = changed.value();
  const auto &signal = *request.query.signal;
  const auto observation = typed_values::WriteIoSignalTargetObservation(
      fbb, request.query.program_binding_id.value(), signal.component_id.value(), signal.signal_name,
      result.observation);
  const auto cursor = result.published_cursor
                          ? core::WriteIoSourceCursor(fbb, *result.published_cursor)
                          : flatbuffers::Offset<link::IoSourceCursor>();
  const auto publication_error = result.publication_error
                                     ? typed_values::WriteLinkError(fbb, *result.publication_error)
                                     : flatbuffers::Offset<link::LinkError>();
  return Ok(link::Reply::set_mock_io_input,
            link::CreateSetMockIoInputReply(fbb, link::IoTargetObservation::io_signal, observation.Union(),
                                            result.model_value, cursor, publication_error));
}

ReplyOutcome ExecutionCommandSurface::IoSignalResponse(
    const TargetObservationQuery &query,
    const core::IoSignalObservationDTO &observation,
    flatbuffers::FlatBufferBuilder &fbb) const {
  const auto &signal = *query.signal;
  const auto value = typed_values::WriteIoSignalTargetObservation(
      fbb, query.program_binding_id.value(), signal.component_id.value(), signal.signal_name, observation);
  return Ok(link::Reply::query_target,
            link::CreateQueryTargetReply(fbb, link::TargetObservation::io_signal, value.Union()));
}

ReplyOutcome ExecutionCommandSurface::ProgramBlackboardResponse(
    const core::IoProgramBlackboardPublicationDTO &publication,
    core::ResourceAddressedExecutionKernel &owner, flatbuffers::FlatBufferBuilder &fbb) const {
  if (composition_access_.prepare_program_blackboard_context) {
    const auto prepared = composition_access_.prepare_program_blackboard_context(publication.scope);
    if (!prepared.ok())
      return RefuseKernel(prepared.error());
  }
  // Keep the actual publication/service selection pinned through every frame,
  // including cheap steady-state writes. The retained Kernel context alone
  // cannot observe an in-progress host composition replacement.
  std::shared_lock composition_lock(composition_access_.mutex);
  const auto context = owner.applied_program_blackboard_context();
  const auto *current = composition_access_.product();
  if (context && (!current || !current->bundle || !current->program_binding ||
      !current->io_signal_service ||
      current->publication_generation != context->active_publication_generation ||
      current->bundle->retained_bundle_id() != context->retained_bundle_id ||
      current->bundle->value().cell_graph.graph_revision != context->graph_revision ||
      current->program_binding->program_binding_id() != context->program_binding_id))
    return RefuseKernel(core::MakeError("stale_generation",
                                        core::ErrorReason::program_bb_scope_stale));
  const auto admitted = owner.PublishProgramBlackboard(publication);
  if (!admitted.ok())
    return RefuseKernel(admitted.error());
  if (current && current->io_signal_runtime)
    current->io_signal_runtime->RequestRuleEvidenceProcessing();
  const auto &ack = admitted.value();
  Require(ack.cycle_generation > 0U &&
              ack.cycle_generation <= 9007199254740991ULL &&
              ack.active_publication_generation.value() > 0U &&
              ack.active_publication_generation.value() <= 9007199254740991ULL,
          "Program BB ACK occurrence exceeds its existing journal bound");
  const bool accepted =
      ack.status == core::IoProgramBlackboardAcknowledgementStatus::kAccepted;
  Require((accepted ||
           ack.status ==
               core::IoProgramBlackboardAcknowledgementStatus::kSuperseded) &&
              accepted == ack.accepted_sequence.has_value() &&
              (!ack.accepted_sequence || *ack.accepted_sequence > 0U),
          "Program BB ACK status and admitted sequence are inconsistent");
  const auto binding = fbb.CreateString(ack.program_binding_id.value());
  const auto source_epoch = fbb.CreateString(ack.source_epoch.value());
  const auto sequence = ack.accepted_sequence ? fbb.CreateString(std::to_string(*ack.accepted_sequence))
                                              : flatbuffers::Offset<flatbuffers::String>();
  return Ok(link::Reply::publish_program_bbkeys,
            link::CreatePublishProgramBbkeysReply(
                fbb, accepted ? link::BlackboardAckStatus::accepted : link::BlackboardAckStatus::superseded,
                binding, ack.active_publication_generation.value(), ack.cycle_generation,
                ack.program_run_id ? flatbuffers::Optional<std::uint64_t>(ack.program_run_id->value())
                                   : flatbuffers::nullopt,
                source_epoch, sequence));
}

ReplyOutcome ExecutionCommandSurface::MockRunPauseResponse(
    const core::ProgramRunMockSimulationPauseRequestDTO& request,
    core::ResourceAddressedExecutionKernel& owner, flatbuffers::FlatBufferBuilder &fbb) const {
  const auto accepted = owner.SetProgramRunMockSimulationPaused(request);
  if (!accepted.ok()) return RefuseKernel(accepted.error());
  const auto& scope = request.scope;
  const auto binding = fbb.CreateString(scope.program_binding_id.value());
  const auto run_revision = fbb.CreateString(std::to_string(request.run_revision));
  const auto held_nodes = fbb.CreateVector<flatbuffers::Offset<flatbuffers::String>>(
      request.held_node_instance_ids.size(),
      [&](const std::size_t i) { return fbb.CreateString(request.held_node_instance_ids[i].value()); });
  return Ok(link::Reply::set_mock_io_run_paused,
            link::CreateSetMockIoRunPausedReply(fbb, binding, scope.claim_generation.value(),
                                                scope.program_run_id.value(), run_revision, request.paused,
                                                held_nodes));
}

ReplyOutcome ExecutionCommandSurface::MockNodeSimulationResponse(
    const core::ProgramNodeMockSimulationScopeDTO& requested_scope,
    const std::vector<core::ProgramMockSimulationSignalDTO>* requested_signals,
    ExecutionProduct& product, core::ResourceAddressedExecutionKernel& owner,
    flatbuffers::FlatBufferBuilder &fbb) const {
  const core::ProgramNodeMockSimulationRequestDTO request{
      requested_scope, requested_signals ? *requested_signals : std::vector<core::ProgramMockSimulationSignalDTO>{}};
  const auto mismatch = [] {
    return RefuseKernel(core::MakeError(
        "invalid_request", core::ErrorReason::mock_simulation_node_mismatch));
  };
  // This SAME shared product lease stays held through the Kernel's final
  // current capture/claim join. No public packet can supply this Program root.
  if (!product.bundle || !product.program || !product.program_binding ||
      product.program_binding->program_binding_id() != request.scope.program_binding_id)
    return mismatch();
  const auto& bound = product.program_binding->value();
  if (bound.program_revision != product.program->value().program_revision ||
      bound.retained_bundle_id != product.bundle->retained_bundle_id() ||
      bound.graph_revision != product.bundle->value().cell_graph.graph_revision)
    return mismatch();
  const auto& root = product.program->normalized_program_root();
  const auto* tree = root.find_object_member("tree");
  if (!tree) return mismatch();
  const CanonicalValue* selected = nullptr;
  std::vector<const CanonicalValue*> pending{tree};
  std::size_t visited = 0U;
  while (!pending.empty()) {
    const auto* node = pending.back();
    pending.pop_back();
    if (++visited > core::kMaxProgramTreeNodes || !node->is_object()) return mismatch();
    if (Text(*node, "instance_id") == request.scope.node.node_instance_id.value()) {
      if (selected) return mismatch();
      selected = node;
    }
    for (const auto& child : Member(*node, "children").as_array()) pending.push_back(&child);
  }
  if (!selected) return mismatch();
  const auto kind = Text(*selected, "node_id");
  const bool motion = kind == "motion.move_until_signal" || kind == "motion.probe_search";
  if (!motion && kind != "io.get_input" && kind != "io.check_input" && kind != "io.wait_for_input")
    return mismatch();
  const auto& parameters = Member(*selected, "parameters");
  const auto* rows = parameters.find_object_member("mock_simulation");
  if (!rows || !rows->is_array() || rows->as_array().empty()) return mismatch();
  // Normalize only authoring omission/order, then use the SAME closed row
  // decoder as the packet. Never duplicate the condition compiler/walker.
  auto normalized = rows->as_array();
  for (auto& row : normalized) {
    if (!row.find_object_member("change")) {
      auto fields = row.as_object();
      fields.emplace_back("change", CanonicalValue(nullptr));
      row = CanonicalValue(std::move(fields));
    }
  }
  std::sort(normalized.begin(), normalized.end(), [](const auto& left, const auto& right) {
    const auto& a = Member(left, "signal"); const auto& b = Member(right, "signal");
    return std::pair{Text(a, "component_id"), Text(a, "signal_name")} <
           std::pair{Text(b, "component_id"), Text(b, "signal_name")};
  });
  const auto actual = DecodeProgramMockSimulationSignals(CanonicalValue(std::move(normalized)));
  if (requested_signals && actual != request.signals) return mismatch();
  if (!motion) {
    for (const auto& row : actual)
      if (row.signal.component_id.value() != Text(Member(parameters, "signal"), "component_id") ||
          row.signal.signal_name != Text(Member(parameters, "signal"), "signal_name")) return mismatch();
  }
  if (!requested_signals) {
    const auto ended = owner.EndProgramNodeMockSimulation(request.scope);
    if (!ended.ok()) return RefuseKernel(ended.error());
    const auto& scope = request.scope;
    const auto binding = fbb.CreateString(scope.program_binding_id.value());
    const auto node = fbb.CreateString(scope.node.node_instance_id.value());
    const auto start_index = fbb.CreateString(std::to_string(scope.node_start_index));
    return Ok(link::Reply::end_mock_io_node_simulation,
              link::CreateEndMockIoNodeSimulationReply(
                  fbb, binding, scope.claim_generation.value(), scope.program_run_id.value(), node,
                  scope.node.node_attempt_id.value(), start_index));
  }
  const auto started = owner.StartProgramNodeMockSimulation(request);
  if (!started.ok()) return RefuseKernel(started.error());
  const auto& receipt = started.value();
  Require(receipt.scope == request.scope && receipt.signals.size() == request.signals.size(),
          "Mock simulation acknowledgement differs from its captured request");
  std::vector<flatbuffers::Offset<link::MockSimulationSignalAck>> signals;
  signals.reserve(receipt.signals.size());
  for (std::size_t index = 0; index < receipt.signals.size(); ++index) {
    const auto& row = receipt.signals[index];
    Require(row.signal == request.signals[index].signal &&
                (row.disposition == core::ProgramMockSimulationSignalDisposition::kApplied ||
                 row.disposition == core::ProgramMockSimulationSignalDisposition::kInactive),
            "Mock simulation acknowledgement has an invalid signal disposition");
    const auto signal = link::CreateSignalReferenceDirect(fbb, row.signal.component_id.value().c_str(),
                                                          row.signal.signal_name.c_str());
    signals.push_back(link::CreateMockSimulationSignalAck(
        fbb, signal,
        row.disposition == core::ProgramMockSimulationSignalDisposition::kApplied
            ? link::MockSimulationSignalStatus::applied
            : link::MockSimulationSignalStatus::inactive));
  }
  const auto signal_rows = fbb.CreateVector(signals);
  const auto& scope = receipt.scope;
  const auto binding = fbb.CreateString(scope.program_binding_id.value());
  const auto node = fbb.CreateString(scope.node.node_instance_id.value());
  const auto start_index = fbb.CreateString(std::to_string(scope.node_start_index));
  const auto started_at = fbb.CreateString(std::to_string(receipt.started_at_ns));
  return Ok(link::Reply::start_mock_io_node_simulation,
            link::CreateStartMockIoNodeSimulationReply(
                fbb, link::MockSimulationStartStatus::accepted, binding, scope.claim_generation.value(),
                scope.program_run_id.value(), node, scope.node.node_attempt_id.value(), start_index, started_at,
                signal_rows));
}

ReplyOutcome ExecutionCommandSurface::IoWatchResponse(
    const Command &command,
    core::ResourceAddressedExecutionKernel &owner, flatbuffers::FlatBufferBuilder &fbb) const {
  if (command.kind == CommandKind::kRegisterIoWatch) {
    if (command.io_watch_condition_unsupported)
      return RefuseKernel(core::MakeError("io_watch_condition_unsupported"));
    const auto registered =
        owner.RegisterProgramIoWatch(*command.io_watch_request);
    if (!registered.ok())
      return RefuseKernel(registered.error());
    const auto observed = owner.ReadProgramIoWatch(registered.value());
    if (!observed.ok())
      return RefuseKernel(observed.error());
    const auto registration = typed_values::WriteIoWatchRegistration(fbb, registered.value());
    const auto result = typed_values::WriteIoWatchResult(fbb, observed.value());
    // OD-673: the arm's own fact, kept by the watch at its registration (a
    // match by a sample after it is not it).
    return Ok(link::Reply::register_io_watch,
              link::CreateRegisterIoWatchReply(fbb, registration, result, observed.value().matched_when_armed));
  }
  if (command.kind == CommandKind::kReadIoWatch) {
    const auto observed =
        owner.ReadProgramIoWatch(*command.io_watch_registration);
    if (!observed.ok())
      return RefuseKernel(observed.error());
    const auto result = typed_values::WriteIoWatchResult(fbb, observed.value());
    return Ok(link::Reply::read_io_watch, link::CreateReadIoWatchReply(fbb, result));
  }
  Require(command.kind == CommandKind::kReleaseIoWatch,
          "I/O watch dispatch is inconsistent");
  const auto released =
      command.io_watch_scope_release
          ? owner.ReleaseProgramIoWatchScope(*command.io_watch_scope_release)
          : owner.ReleaseProgramIoWatch(*command.io_watch_registration);
  if (!released.ok())
    return RefuseKernel(released.error());
  return Ok(link::Reply::release_io_watch, link::CreateReleaseIoWatchReply(fbb));
}
[[nodiscard]] ReplyOutcome
  ExecutionCommandSurface::QueryTargetResponse(const TargetObservationQuery &query,
                      Composition &composition, flatbuffers::FlatBufferBuilder &fbb,
                      const bool keep_history) const {
    if (query.signal.has_value())
      return IoSignalQueryResponse(query, composition, fbb);
    if (query.frame_transform.has_value())
      return FrameTransformResponse(query, composition, fbb);
    if (!query.target.has_value())
      return RefuseKernel(
          core::MakeError("execution_target_observation_unavailable",
                          core::ErrorReason::target_query_without_target));
    const bool frame_query = query.frame.has_value();
    const auto capability_id = core::CapabilityId(
        frame_query ? "model.kinematics.fk" : "tool.gripper.feedback");
    ObservationOwnerFailures failures;
    const auto owner =
        ResolveObservationOwner(query.program_binding_id, *query.target,
                                capability_id, frame_query, composition, &failures);
    if (!owner.has_value()) {
      constexpr std::string_view kCode = "execution_target_observation_unavailable";
      auto error = core::MakeError(kCode,
                                   failures.ambiguous ? core::ErrorReason::observation_owner_ambiguous
                                                      : core::ErrorReason::observation_owner_missing,
                                   std::move(failures.run));
      error.producer = "kernel";
      // OD-547 (1), OD-491: the refusal is kept whole in one History record,
      // with every candidate step's whole error (record only); the refusal
      // carries its reference. The record is written after the refusal is
      // sent.
      std::vector<std::shared_ptr<HostHistoryRecord>> records;
      if (keep_history)
        records.push_back(std::make_shared<HostHistoryRecord>(manager_run_root_, "kernel", error, std::string_view{},
                                                       failures.step_errors));
      auto outcome = RefuseKernel(error);
      std::get<ReplyRefusal>(outcome).history = std::move(records);
      return outcome;
    }
    auto &selected = *owner->composition;
    const auto &channel = owner->channel;
    const auto &observed_binding = owner->physical;
    const auto &binding = observed_binding.value();
    const auto* gripper_backend =
        selected.gripper_runtime ? selected.gripper_runtime->backend() : nullptr;
    // A pneumatic gripper reports its command state, never a finger position:
    // its coordinates are display-only. A logical-only command (display-only,
    // or valves written as mapped I/O) has no command state to report.
    const bool pneumatic = gripper_backend &&
        gripper_backend->gripper_actuation_kind(binding.command_target_id.value()) ==
            core::GripperActuationKind::kPneumatic;
    if (pneumatic && gripper_backend->gripper_output_mode(binding.command_target_id.value()) ==
                         core::GripperOutputMode::kNone) {
      // The gripper and its command target, as the refusal names them (OD-549 (5)).
      link::ErrorDetailsComponentReferenceT details;
      details.component_id = binding.controllable_component_id.value();
      details.command_target_id = binding.command_target_id.value();
      return RefuseKernel(core::MakeError("gripper_status_unavailable",
                                          core::ErrorReason::no_command_state,
                                          std::move(details)));
    }
    const auto observed = channel->current_state(
        selected.cell_runtime != nullptr ? selected.cell_runtime->clock()->now()
                                         : selected.runtime->clock->now());
    if (!observed.ok())
      return RefuseKernel(observed.error());
    const auto &state = observed.value();
    std::optional<core::ActiveControlConfigurationDTO> current_configuration;
    if (selected.runtime != nullptr) {
      const auto read = selected.runtime->ReadCurrentPublishedRouteConfiguration(
          state.control_domain_id);
      if (read.ok())
        current_configuration = read.value();
    } else {
      const auto read = selected.active_addressed_kernel()
                            ->current_runtime_route_configuration(
                                state.control_domain_id);
      if (read.ok() && read.value().has_value() &&
          read.value()->operation_admission_open)
        current_configuration = read.value()->active_configuration;
    }
    if (!current_configuration.has_value() ||
        !target_observation_source_is_current(observed_binding,
                                              state,
                                              *current_configuration))
      return RefuseKernel(
          core::MakeError("execution_target_observation_unavailable",
                          core::ErrorReason::read_source_not_reconciled));
    Require(state.complete &&
                state.controllable_component_id ==
                    binding.controllable_component_id &&
                state.command_target_id == binding.command_target_id &&
                state.resources.size() == binding.resources.size() &&
                state.joint_names.size() == binding.resources.size() &&
                state.positions.size() == binding.resources.size(),
            "target query observation crosses its retained binding");
    std::vector<double> positions;
    positions.reserve(binding.resources.size());
    for (std::size_t index = 0; index < binding.resources.size(); ++index) {
      const auto &resource = binding.resources[index];
      Require(state.resources[index] == resource.resource_id &&
                  state.joint_names[index] == resource.compiled_resource_name &&
                  core::coordinate_kind(state.positions[index]) ==
                      resource.coordinate_kind,
              "target query observation has mismatched coordinates");
      const auto *angular =
          std::get_if<core::AngularPositionDTO>(&state.positions[index]);
      const auto *linear =
          std::get_if<core::LinearPositionDTO>(&state.positions[index]);
      Require(angular != nullptr || linear != nullptr,
              "target query observation has unsupported coordinate units");
      const double value = angular ? angular->value_rad : linear->value_m;
      Require(std::isfinite(value), "target query observation is not finite");
      positions.push_back(value);
    }
    const auto frame_reference = [&fbb](const core::ProgramFrameReferenceDTO &frame) {
      return link::CreateFrameReferenceDirect(fbb, frame.component_id.value().c_str(),
                                              frame.frame_id.value().c_str());
    };
    if (frame_query) {
      if (selected.runtime == nullptr ||
          selected.runtime->kinematic_model == nullptr)
        return RefuseKernel(core::MakeError("execution_target_frame_unavailable",
                                            core::ErrorReason::kinematics_owner_missing));
      const auto frame = composition.target_resolver->ResolveObservationFrame(*query.frame);
      if (!frame.ok()) return RefuseKernel(frame.error());
      if (!composition.target_resolver->FrameObservationCovered(frame.value(), observed_binding))
        return RefuseKernel(
            core::MakeError("execution_target_frame_state_unavailable",
                            core::ErrorReason::frame_observation_uncovered));
      std::string base_frame;
      if (query.relative_to_frame.has_value()) {
        const auto base = composition.target_resolver->ResolveObservationFrame(*query.relative_to_frame);
        if (!base.ok()) return RefuseKernel(base.error());
        if (!composition.target_resolver->FrameObservationCovered(base.value(), observed_binding))
          return RefuseKernel(
              core::MakeError("execution_target_frame_state_unavailable",
                              core::ErrorReason::relative_frame_observation_uncovered));
        base_frame = base.value().compiled_frame_name;
      }
      // Empty base retains the existing logical-cell-frame query semantics.
      const auto pose =
          selected.runtime->kinematic_model->forward_kinematics(core::FkRequestDTO{
              core::RobotStateDTO{state.joint_names, std::move(positions), {}},
              frame.value().compiled_frame_name, std::move(base_frame)});
      if (!pose.ok())
        return RefuseKernel(pose.error());
      const auto frame_value = frame_reference(*query.frame);
      const auto binding_id = fbb.CreateString(query.program_binding_id.value());
      const auto relative = query.relative_to_frame ? frame_reference(*query.relative_to_frame)
                                                    : flatbuffers::Offset<link::FrameReference>();
      const auto schema = fbb.CreateString(std::string_view("manyforge.target_observation.v3"));
      const auto source_epoch = fbb.CreateString(state.source_epoch.value());
      const auto target = link::CreateTargetReferenceDirect(fbb, query.target->component_id.value().c_str(),
                                                            query.target->command_target_id.value().c_str());
      const auto value = typed_values::WritePose(fbb, pose.value());
      const auto observation = link::CreateFramePoseTargetObservation(
          fbb, frame_value, binding_id, relative, schema, source_epoch, state.sequence, target, value);
      return Ok(link::Reply::query_target,
                link::CreateQueryTargetReply(fbb, link::TargetObservation::frame_pose, observation.Union()));
    }
    if (selected.gripper_runtime == nullptr)
      return RefuseKernel(core::MakeError("gripper_feedback_unavailable",
                                          core::ErrorReason::feedback_owner_missing));
    if (binding.resources.size() != 1U)
      return RefuseKernel(core::MakeError("gripper_feedback_unavailable",
                                          core::ErrorReason::feedback_owner_missing));
    const auto current = ReadCurrentGripperStatus(
        selected, observed_binding);
    if (!current.ok())
      return RefuseKernel(current.error());
    const auto &status = current.value();
    const auto &source = *observed_binding.value().control_path;
    const auto configuration_id = fbb.CreateString(source.active_control_configuration_id.value());
    link::CoordinatePosition position_type = link::CoordinatePosition::NONE;
    flatbuffers::Offset<void> position;
    if (!pneumatic) {
      const auto &coordinate = state.positions.front();
      if (const auto *angular = std::get_if<core::AngularPositionDTO>(&coordinate)) {
        position_type = link::CoordinatePosition::angular_rad;
        position = link::CreateAngularPosition(fbb, angular->value_rad).Union();
      } else {
        position_type = link::CoordinatePosition::linear_m;
        position = link::CreateLinearPosition(fbb, std::get<core::LinearPositionDTO>(coordinate).value_m).Union();
      }
    }
    const auto report_epoch = fbb.CreateString(source.provider_runtime_epoch.value());
    const auto report_source = fbb.CreateString(source.control_binding_id.value());
    const auto report_revision = fbb.CreateString(source.control_binding_revision.value());
    // No command echo or unqualified evidence label proves a grasp; only the
    // opt-in stall-window evidence of this command does.
    const auto report = link::CreateGripperStatusReport(
        fbb, source.active_control_configuration_generation.value(), configuration_id, status.command_id,
        status.generation,
        status.grasp_evidence ? flatbuffers::Optional<bool>(status.grasp_evidence->observation.confirmed)
                              : flatbuffers::nullopt,
        position_type, position, status.revision, report_epoch, report_source, report_revision,
        typed_values::EnumOf<link::GripperCommandState>("GripperCommandState",
                                                        core::gripper_command_state_name(status.state)));
    const auto binding_id = fbb.CreateString(query.program_binding_id.value());
    const auto schema = fbb.CreateString(std::string_view("manyforge.target_observation.v3"));
    const auto source_epoch = fbb.CreateString(state.source_epoch.value());
    const auto target = link::CreateTargetReferenceDirect(fbb, query.target->component_id.value().c_str(),
                                                          query.target->command_target_id.value().c_str());
    const auto observation = link::CreateGripperStatusTargetObservation(
        fbb, binding_id, schema, source_epoch, state.sequence, target, report);
    return Ok(link::Reply::query_target,
              link::CreateQueryTargetReply(fbb, link::TargetObservation::gripper_status, observation.Union()));
  }

ReplyOutcome ResidentOperationReply(const ProgramOperationQuery &query,
                                    const core::ResourceAddressedExecutionKernel &kernel,
                                    flatbuffers::FlatBufferBuilder &fbb) {
  const auto operations = kernel.get_resident_operations(query.program_run_id);
  const core::OperationStateDTO *selected = nullptr;
  for (const auto &operation : operations) {
    if (operation.program_binding_id != query.program_binding_id) continue;
    const bool matches = std::any_of(
        operation.participants.begin(), operation.participants.end(), [&](const auto &participant) {
          return participant.controllable_component_id == query.target.component_id &&
                 participant.command_target_id == query.target.command_target_id;
        });
    if (!matches) continue;
    if (selected != nullptr || operation.participants.size() != 1U)
      return RefuseKernel(core::MakeError("execution_operation_context_ambiguous",
                                          core::ErrorReason::operation_scope_ambiguous));
    selected = &operation;
  }
  if (selected == nullptr)
    return RefuseKernel(core::MakeError("execution_operation_context_unavailable",
                                        core::ErrorReason::no_resident_operation));
  flatbuffers::Offset<link::OperationRuntimeScale> scale_value;
  if (selected->runtime_scale_generation.has_value()) {
    const auto scale = kernel.get_runtime_scale(selected->operation_id);
    if (!scale.ok()) return RefuseKernel(scale.error());
    if (scale.value().operation_revision != selected->operation_revision ||
        scale.value().runtime_scale_generation != *selected->runtime_scale_generation)
      return RefuseKernel(
          core::MakeError("execution_operation_observation_changed",
                          core::ErrorReason::operation_changed_during_scale_observation));
    scale_value = link::CreateOperationRuntimeScale(
        fbb, scale.value().runtime_scale_generation.value(),
        typed_values::EnumOf<link::RuntimeScaleApplicationState>("RuntimeScaleApplicationState",
                                                                 core::to_string(scale.value().state)),
        scale.value().requested_scale, scale.value().effective_scale);
  }
  const auto operation = typed_values::WriteOperationState(fbb, *selected);
  const auto component = fbb.CreateString(query.target.component_id.value());
  const auto command_target = fbb.CreateString(query.target.command_target_id.value());
  const auto target = link::CreateTargetReference(fbb, component, command_target);
  return Ok(link::Reply::query_operation, link::CreateQueryOperationReply(fbb, operation, scale_value, target));
}

[[nodiscard]] ReplyOutcome
  ExecutionCommandSurface::QueryOperationResponse(const ProgramOperationQuery &query,
                         Composition &composition, flatbuffers::FlatBufferBuilder &fbb) const {
    // OD-234: a query of the held run resolves from that run's capture.
    const auto target = composition.target_resolver->ResolveOperationTarget(
        query.program_binding_id, query.target,
        composition.active_addressed_kernel()->program_run_resolution_context(
            query.program_run_id));
    if (!target.ok())
      return RefuseKernel(target.error());
    return ResidentOperationReply(query, *composition.active_addressed_kernel(), fbb);
  }

[[nodiscard]] CanonicalValue ExecutionCommandSurface::DirectControlObservedValue(
      Composition &composition,
      const core::ObservedStateSnapshotDTO &observed_state) const {
    const auto &binding = composition.direct_control_motion_binding->value();
    Require(observed_state.complete &&
                observed_state.resources.size() == binding.resources.size() &&
                observed_state.joint_names.size() == binding.resources.size() &&
                observed_state.positions.size() == binding.resources.size(),
            "direct-control observation crosses its retained target");
    CanonicalValue::Array source_joint_names;
    CanonicalValue::Array observed_positions;
    std::vector<double> observed_positions_rad;
    source_joint_names.reserve(binding.resources.size());
    observed_positions.reserve(binding.resources.size());
    observed_positions_rad.reserve(binding.resources.size());
    for (std::size_t index = 0U; index < binding.resources.size(); ++index) {
      const auto &resource = binding.resources[index];
      const auto *position = std::get_if<core::AngularPositionDTO>(
          &observed_state.positions[index]);
      Require(resource.source_joint_name.has_value() &&
                  resource.coordinate_kind == core::CoordinateKind::kAngular &&
                  observed_state.resources[index] == resource.resource_id &&
                  observed_state.joint_names[index] ==
                      resource.compiled_resource_name &&
                  position != nullptr && std::isfinite(position->value_rad),
              "direct-control observation crosses its source-local binding");
      source_joint_names.emplace_back(*resource.source_joint_name);
      observed_positions.emplace_back(position->value_rad);
      observed_positions_rad.push_back(position->value_rad);
    }
    const auto base_frame =
        std::find_if(binding.frame_bindings.begin(),
                     binding.frame_bindings.end(), [](const auto &frame) {
                       return frame.reference.frame_id.value() ==
                              deployment::kDirectControlBaseFrameRoleId;
                     });
    Require(base_frame != binding.frame_bindings.end(),
            "direct-control observation has no exact base frame binding");
    // FK in `base` only for TCPs this robot carries. The full list also
    // contains unmounted tools, whose pose is not available in this robot's
    // retained kinematic model. `current_tcp_pose` is the End-effector TCP's
    // pose, null when the robot has none.
    const core::RobotStateDTO robot_state{observed_state.joint_names,
                                          std::move(observed_positions_rad), {}};
    const auto *tcps =
        composition.direct_control_motion_descriptor.find_object_member("tcps");
    Require(tcps != nullptr && tcps->is_array(),
            "direct-control descriptor has no TCP list");
    CanonicalValue::Array tcp_poses;
    CanonicalValue current_tcp_pose(nullptr);
    for (const auto &tcp : tcps->as_array()) {
      const auto *entry = tcp.find_object_member("entry");
      const auto *frame = tcp.find_object_member("frame");
      const auto *display = tcp.find_object_member("display");
      const auto *mounted_here = tcp.find_object_member("mounted_here");
      Require(entry != nullptr && frame != nullptr && display != nullptr &&
                  mounted_here != nullptr && mounted_here->is_bool(),
              "direct-control TCP row has no exact entry/frame/display");
      if (!mounted_here->as_bool()) continue;
      const auto pose = composition.runtime->kinematic_model->forward_kinematics(
          core::FkRequestDTO{
              robot_state,
              frame->find_object_member("compiled_frame_name")->as_string(),
              base_frame->compiled_frame_name});
      if (!pose.ok()) throw core::TypedError(CommandReadFailed(pose.error()));
      if (tcp.find_object_member("default")->as_bool())
        current_tcp_pose = PoseValue(pose.value());
      tcp_poses.emplace_back(CanonicalValue::Object{
          {"entry", *entry}, {"pose", PoseValue(pose.value())}});
    }
    return CanonicalValue(CanonicalValue::Object{
        {"complete", CanonicalValue(true)},
        {"current_tcp_pose", std::move(current_tcp_pose)},
        {"positions_rad", CanonicalValue(std::move(observed_positions))},
        {"sequence",
         CanonicalValue(static_cast<double>(observed_state.sequence))},
        {"source_epoch", CanonicalValue(observed_state.source_epoch.value())},
        {"source_joint_names", CanonicalValue(std::move(source_joint_names))},
        {"tcp_poses", CanonicalValue(std::move(tcp_poses))},
    });
  }

[[nodiscard]] CanonicalValue ExecutionCommandSurface::DirectControlStatusValue(
      Composition &composition,
      const core::ObservedStateSnapshotDTO &observed_state) const {
    auto fields = DirectControlTargetValue(composition).as_object();
    fields.emplace_back("active_tcp", ActiveTcpStatusValue(composition));
    fields.emplace_back("observed_state", DirectControlObservedValue(
                                              composition, observed_state));
    return CanonicalValue(std::move(fields));
  }

[[nodiscard]] CanonicalValue
  ExecutionCommandSurface::DirectControlGripperTargetValue(Composition &composition) const {
    const auto &binding = composition.direct_control_gripper_binding->value();
    Require(binding.resources.size() == 1U,
            "direct-control gripper status has no exact scalar resource");
    const auto &resource = binding.resources.front();
    const bool model_backed = resource.source_joint_name.has_value();
    const auto limits = composition.gripper_runtime->position_limits();
    Require(binding.command_schema.has_value() &&
                model_backed == limits.has_value(),
            "direct-control gripper status crosses its retained binding");
    Require(!limits.has_value() ||
                (limits->coordinate_kind == resource.coordinate_kind &&
                 std::isfinite(limits->lower_position) &&
                 std::isfinite(limits->upper_position) &&
                 limits->lower_position <= limits->upper_position),
            "direct-control gripper status has inconsistent units or limits");
    const auto coordinate_kind =
        resource.coordinate_kind == core::CoordinateKind::kAngular
            ? "angular_rad"
            : "linear_m";
    const auto &source_coordinate_name = model_backed
                                             ? *resource.source_joint_name
                                             : resource.compiled_resource_name;
    auto descriptor = composition.direct_control_gripper_descriptor.as_object();
    if (composition.direct_control_gripper_program_binding) {
      const auto &product = composition.direct_control_gripper_program_binding->value();
      Require(product.program_binding_id == binding.program_binding_id,
              "manual gripper descriptor differs from its Program Binding");
      const auto target = std::find_if(product.target_bindings.begin(),
          product.target_bindings.end(), [&](const auto &row) {
            return row.target.component_id == binding.controllable_component_id &&
                   row.target.command_target_id == binding.command_target_id;
          });
      Require(target != product.target_bindings.end(),
              "manual gripper target is absent from its Program Binding");
      if (target->pneumatic_io) {
        CanonicalValue::Array outputs;
        for (const auto &output : target->pneumatic_io->outputs) {
          const auto signal = std::find_if(product.signal_bindings.begin(),
              product.signal_bindings.end(), [&](const auto &row) {
                return row.reference == output.signal;
              });
          Require(signal != product.signal_bindings.end() &&
                      signal->direction == core::IoSignalDirection::kOutput,
                  "manual pneumatic output has no bound output signal");
          outputs.emplace_back(CanonicalValue::Object{
              {"controllable_component_id", CanonicalValue(signal->reference.component_id.value())},
              {"signal_name", CanonicalValue(signal->reference.signal_name)},
              {"open_value", CanonicalValue(output.open_value)},
              {"close_value", CanonicalValue(output.close_value)}});
        }
        Require(!outputs.empty() && outputs.size() <= 2U,
                "manual pneumatic output count is invalid");
        descriptor.emplace_back("pneumatic_outputs", CanonicalValue(std::move(outputs)));
      }
    }
    return CanonicalValue(CanonicalValue::Object{
        {"command_schema_id",
         CanonicalValue(binding.command_schema->command_schema_id.value())},
        {"command_schema_revision",
         CanonicalValue(
             binding.command_schema->command_schema_revision.value())},
        {"command_target_id",
         CanonicalValue(binding.command_target_id.value())},
        {"controllable_component_id",
         CanonicalValue(binding.controllable_component_id.value())},
        {"operation_capability_id",
         CanonicalValue(binding.capability_id.value())},
        {"program_binding_id",
         CanonicalValue(binding.program_binding_id.value())},
        {"program_revision", CanonicalValue(binding.program_revision.value())},
        {"resource",
         CanonicalValue(CanonicalValue::Object{
             {"coordinate_kind", CanonicalValue(coordinate_kind)},
             {"max_position", limits.has_value()
                                  ? CanonicalValue(limits->upper_position)
                                  : CanonicalValue(nullptr)},
             {"min_position", limits.has_value()
                                  ? CanonicalValue(limits->lower_position)
                                  : CanonicalValue(nullptr)},
             {"source_coordinate_name", CanonicalValue(source_coordinate_name)},
             {"source_kind",
              CanonicalValue(model_backed ? "model_role" : "component_local")},
         })},
        {"target", CanonicalValue(CanonicalValue::Object{
            {"component_id", CanonicalValue(binding.controllable_component_id.value())},
            {"command_target_id", CanonicalValue(binding.command_target_id.value())}})},
        {"target_descriptor", CanonicalValue(std::move(descriptor))},
    });
  }

[[nodiscard]] CanonicalValue ExecutionCommandSurface::DirectControlGripperObservedValue(
      Composition &composition,
      const core::ObservedStateSnapshotDTO *observed_state) const {
    const auto &binding = composition.direct_control_gripper_binding->value();
    Require(binding.resources.size() == 1U,
            "direct-control gripper observation has no exact scalar resource");
    const auto &resource = binding.resources.front();
    const bool model_backed = resource.source_joint_name.has_value();
    if (observed_state == nullptr) {
      Require(!model_backed, "model-backed gripper observation is unavailable");
      return CanonicalValue(nullptr);
    }
    Require(observed_state->complete &&
                observed_state->resources.size() == 1U &&
                observed_state->joint_names.size() == 1U &&
                observed_state->positions.size() == 1U &&
                observed_state->resources.front() == resource.resource_id &&
                observed_state->joint_names.front() ==
                    resource.compiled_resource_name &&
                core::coordinate_kind(observed_state->positions.front()) ==
                    resource.coordinate_kind,
            "direct-control gripper observation crosses its retained target");
    const auto &source_coordinate_name = model_backed
                                             ? *resource.source_joint_name
                                             : resource.compiled_resource_name;
    return CanonicalValue(CanonicalValue::Object{
        {"complete", CanonicalValue(true)},
        {"position",
         CoordinatePositionValue(observed_state->positions.front())},
        {"sequence",
         CanonicalValue(static_cast<double>(observed_state->sequence))},
        {"source_coordinate_name", CanonicalValue(source_coordinate_name)},
        {"source_epoch", CanonicalValue(observed_state->source_epoch.value())},
    });
  }

[[nodiscard]] CanonicalValue ExecutionCommandSurface::DirectControlGripperStatusValue(
      Composition &composition,
      const core::ObservedStateSnapshotDTO *observed_state) const {
    auto fields = DirectControlGripperTargetValue(composition).as_object();
    fields.emplace_back("observed_state", DirectControlGripperObservedValue(
                                              composition, observed_state));
    return CanonicalValue(std::move(fields));
  }

[[nodiscard]] ExecutionCommandSurface::CurrentControlState
  ExecutionCommandSurface::ReadCurrentControlState(Composition &composition) const {
    if (IsQualifiedProviderOnlyView(composition))
      return CurrentControlState{std::nullopt, std::nullopt};
    Require(composition.runtime != nullptr ||
                composition.gripper_runtime != nullptr,
            "selected component has no observed-state owner");
    const auto now = composition.runtime != nullptr
                         ? composition.runtime->clock->now()
                         : composition.cell_runtime->clock()->now();
    std::optional<core::ObservedStateSnapshotDTO> motion_state;
    if (composition.runtime != nullptr) {
      // A Real arm's pose follows the live controller
      // stream while it counts as moved or re-arming, or its broadcaster is
      // stale (Robot Control's jog base pose). Otherwise the addressed state.
      const auto motion =
          composition.runtime->motion_state_channel->current_live_bound_state(now);
      if (!motion.ok()) throw core::TypedError(CommandReadFailed(motion.error()));
      motion_state = motion.value().state;
    }
    if (!composition.direct_control_gripper_binding.has_value())
      return CurrentControlState{std::move(motion_state), std::nullopt};
    const auto gripper_channel = composition.gripper_runtime->state_channel();
    Require(gripper_channel != nullptr,
            "selected gripper observed-state channel is absent");
    const auto* gripper_backend = composition.gripper_runtime->backend();
    Require(gripper_backend != nullptr, "selected gripper has no configured backend");
    if (gripper_backend->gripper_actuation_kind(
            composition.direct_control_gripper_binding->value().command_target_id.value()) ==
        core::GripperActuationKind::kPneumatic)
      return CurrentControlState{std::move(motion_state), std::nullopt};
    Require(
        composition.direct_control_gripper_binding->value().resources.size() ==
            1U,
        "selected gripper observation has no exact scalar binding");
    const auto gripper = gripper_channel->current_state(now);
    const auto &resource =
        composition.direct_control_gripper_binding->value().resources.front();
    const bool component_local =
        !resource.source_joint_name.has_value() &&
        !composition.gripper_runtime->position_limits().has_value();
    if (!gripper.ok() && (!component_local ||
                          !core::HasReason(gripper.error(),
                                           core::ErrorReason::observed_state_not_published))) {
      throw core::TypedError(CommandReadFailed(gripper.error()));
    }
    return CurrentControlState{
        std::move(motion_state),
        gripper.ok()
            ? std::optional<core::ObservedStateSnapshotDTO>{gripper.value()}
            : std::nullopt};
  }

[[nodiscard]] CanonicalValue::Object
  ExecutionCommandSurface::IdentityFields(ExecutionProduct &composition,
                 const core::ProjectionRevisionDTO &projection) const {
    const auto &bundle = *composition.bundle;
    Require(projection.retained_bundle_id ==
                    composition.projection_revision.retained_bundle_id &&
                projection.graph_revision ==
                    composition.projection_revision.graph_revision,
            "selected execution identity crosses its active product");
    return CanonicalValue::Object{
        {"active_publication_generation",
         CanonicalValue(
             static_cast<double>(composition.publication_generation.value()))},
        {"application_start_id", CanonicalValue(start_id_text_)},
        {"cell_id", CanonicalValue(bundle.value().cell_graph.cell_id.value())},
        {"control_management_mode", CanonicalValue("component_lifecycle")},
        {"graph_revision",
         CanonicalValue(projection.graph_revision.value())},
        {"retained_bundle_id",
         CanonicalValue(projection.retained_bundle_id.value())},
    };
  }

[[nodiscard]] CanonicalValue
  ExecutionCommandSurface::IdentityValue(ExecutionProduct &composition,
                const core::ProjectionRevisionDTO &projection) const {
    auto fields = IdentityFields(composition, projection);
    fields.emplace_back("schema_version",
                        CanonicalValue("manyforge.execution_identity.v3"));
    return CanonicalValue(std::move(fields));
  }

flatbuffers::Offset<link::ExecutionIdentity> ExecutionCommandSurface::WriteIdentity(
    ExecutionProduct &composition, const core::ProjectionRevisionDTO &projection,
    flatbuffers::FlatBufferBuilder &fbb) const {
  Require(projection.retained_bundle_id == composition.projection_revision.retained_bundle_id &&
              projection.graph_revision == composition.projection_revision.graph_revision,
          "selected execution identity crosses its active product");
  return typed_values::WriteExecutionIdentity(
      fbb, composition.publication_generation.value(), start_id_text_,
      composition.bundle->value().cell_graph.cell_id.value(), projection.graph_revision.value(),
      projection.retained_bundle_id.value());
}

[[nodiscard]] ReplyOutcome
  ExecutionCommandSurface::StatusResponse(Composition &composition,
                 const core::ProjectionRevisionDTO &projection,
                 flatbuffers::FlatBufferBuilder &fbb) const {
    // Diagnostics are a cold-path view of the same three owner projections,
    // not another status contract with primary motion/gripper aliases.
    const auto targets = WriteTargets(composition, projection, fbb);
    const auto control_state = WriteControlState(composition, fbb);
    // OD-217: one row per robot engine, ordered by component id. Each row
    // copies that engine's check-monitor atomics (relaxed loads): no lock,
    // nothing asked of a check thread or a motion worker. A late check is one
    // that ended one or more whole periods after its deadline; the periods it
    // overran are skipped, never caught up.
    std::map<std::string, flatbuffers::Offset<link::RuntimeCollisionCheckRow>> check_rows;
    const auto add_check_row = [&check_rows, &fbb](const Composition &view) {
      if (view.runtime == nullptr || view.runtime->participant_engine == nullptr)
        return;
      const auto &engine = *view.runtime->participant_engine;
      const auto &component_id = view.controllable_component_id.value();
      const auto timing = engine.runtime_collision_check_timing();
      const auto period = engine.runtime_collision_check_period_ns();
      const auto id = fbb.CreateString(component_id);
      check_rows.emplace(component_id,
                         link::CreateRuntimeCollisionCheckRow(
                             fbb, static_cast<std::uint64_t>(period), timing.late_periods,
                             timing.callbacks_started, id, timing.missed_periods));
    };
    add_check_row(composition);
    for (const auto &participant : composition.participant_compositions)
      add_check_row(*participant);
    std::vector<flatbuffers::Offset<link::RuntimeCollisionCheckRow>> rows;
    rows.reserve(check_rows.size());
    for (const auto &entry : check_rows) rows.push_back(entry.second);
    const auto checks = fbb.CreateVector(rows);
    const auto identity = WriteIdentity(composition, projection, fbb);
    const auto schema = fbb.CreateString(std::string_view("manyforge.execution_status.v4"));
    const auto status = link::CreateExecutionStatus(fbb, schema, identity, targets, control_state, checks);
    return Ok(link::Reply::status, link::CreateStatusReply(fbb, status));
  }

[[nodiscard]] ReplyOutcome
  ExecutionCommandSurface::IdentityResponse(ExecutionProduct &composition,
                   const core::ProjectionRevisionDTO &projection,
                   flatbuffers::FlatBufferBuilder &fbb) const {
    const auto identity = WriteIdentity(composition, projection, fbb);
    return Ok(link::Reply::identity, link::CreateIdentityReply(fbb, identity));
  }

[[nodiscard]] ReplyOutcome
  ExecutionCommandSurface::TargetsResponse(Composition &composition,
                  const core::ProjectionRevisionDTO &projection,
                  flatbuffers::FlatBufferBuilder &fbb) const {
    const auto targets = WriteTargets(composition, projection, fbb);
    const auto identity = WriteIdentity(composition, projection, fbb);
    return Ok(link::Reply::targets, link::CreateTargetsReply(fbb, identity, targets));
  }

flatbuffers::Offset<link::MotionTargetCommand> ExecutionCommandSurface::WriteMotionTargetCommand(
    Composition &composition, Composition &owner, flatbuffers::FlatBufferBuilder &fbb) const {
  const auto &binding = composition.direct_control_motion_binding->value();
  const auto &limits = *composition.direct_control_joint_limits;
  Require(limits.joint_names.size() == binding.resources.size() &&
              limits.position_lower_rad.size() == binding.resources.size() &&
              limits.position_upper_rad.size() == binding.resources.size() &&
              limits.velocity_max_rad_s.size() == binding.resources.size() &&
              (limits.acceleration_max_rad_s2.empty() ||
               limits.acceleration_max_rad_s2.size() == binding.resources.size()),
          "direct-control joint limits cross their retained target");
  const auto frame_reference = [&fbb](const core::ProgramFrameReferenceDTO &frame) {
    return link::CreateFrameReferenceDirect(fbb, frame.component_id.value().c_str(), frame.frame_id.value().c_str());
  };
  const auto base_frame = std::find_if(binding.frame_bindings.begin(), binding.frame_bindings.end(),
                                       [](const auto &frame) {
                                         return frame.reference.frame_id.value() ==
                                                deployment::kDirectControlBaseFrameRoleId;
                                       });
  Require(base_frame != binding.frame_bindings.end(), "direct-control status has no exact base frame binding");
  const auto base = frame_reference(base_frame->reference);
  std::vector<flatbuffers::Offset<link::FrameReference>> frame_rows;
  frame_rows.reserve(binding.frame_bindings.size());
  for (const auto &frame : binding.frame_bindings) frame_rows.push_back(frame_reference(frame.reference));
  const auto frames = fbb.CreateVector(frame_rows);
  std::vector<flatbuffers::Offset<link::JointLimitRow>> joint_rows;
  joint_rows.reserve(binding.resources.size());
  for (std::size_t index = 0U; index < binding.resources.size(); ++index) {
    const auto &resource = binding.resources[index];
    Require(resource.source_joint_name.has_value() && resource.coordinate_kind == core::CoordinateKind::kAngular &&
                limits.joint_names[index] == resource.compiled_resource_name,
            "direct-control joint limits cross their source-local binding");
    joint_rows.push_back(link::CreateJointLimitRowDirect(
        fbb,
        limits.acceleration_max_rad_s2.empty() ? flatbuffers::nullopt
                                               : flatbuffers::Optional<double>(limits.acceleration_max_rad_s2[index]),
        limits.position_upper_rad[index], limits.velocity_max_rad_s[index], limits.position_lower_rad[index],
        resource.source_joint_name->c_str()));
  }
  const auto joints = fbb.CreateVector(joint_rows);
  std::vector<flatbuffers::Offset<flatbuffers::String>> capability_rows;
  for (const auto &path : binding.supporting_capability_provider_paths)
    capability_rows.push_back(fbb.CreateString(path.capability_id.value()));
  const auto planning_capabilities = fbb.CreateVector(capability_rows);
  // The starting TCP is the End-effector TCP, null without one. The retained
  // descriptor artifact is its source.
  flatbuffers::Offset<link::FrameReference> tcp_frame;
  if (const auto *default_tcp = DefaultTcpRow(composition.direct_control_motion_descriptor);
      default_tcp != nullptr) {
    const auto &frame = Member(Member(*default_tcp, "entry"), "frame");
    tcp_frame = link::CreateFrameReferenceDirect(fbb, Text(frame, "component_id").c_str(),
                                                 Text(frame, "frame_id").c_str());
  }
  // Route rebinds change the control path (route, activation set, active
  // configuration generation) after composition, so the Stop source is the
  // runtime's current binding, never the composition's construction-time
  // copy. Motion targets require owner.runtime.
  const auto current_physical = owner.runtime != nullptr ? owner.runtime->CurrentPhysicalBindings()
                                                         : std::vector<core::RuntimeParticipantBinding>{};
  const auto *const current_motion = current_physical.empty() ? nullptr : &current_physical.front();
  const auto stop =
      owner.target_resolver && owner.direct_control_motion_binding && current_motion != nullptr &&
              current_motion->value().command_target_id == binding.command_target_id &&
              current_motion->value().capability_id == binding.capability_id
          ? owner.target_resolver->ReadQualifiedStopResponse(*current_motion, current_physical)
          : core::Result<CanonicalValue>::Err(core::MakeError("stop_metadata_unavailable"));
  const auto stop_response = stop.ok() ? typed_values::WriteStopResponse(fbb, stop.value())
                                       : flatbuffers::Offset<link::StopResponse>();
  const auto stop_error = stop.ok() ? flatbuffers::Offset<link::LinkError>()
                                    : typed_values::WriteLinkError(fbb, stop.error());
  const auto manual = link::CreateManualControlDirect(fbb, binding.program_binding_id.value().c_str(),
                                               binding.program_revision.value().c_str());
  const auto descriptor = typed_values::WriteMotionDescriptor(fbb, composition.direct_control_motion_descriptor);
  const auto target = link::CreateTargetReferenceDirect(fbb, binding.controllable_component_id.value().c_str(),
                                                        binding.command_target_id.value().c_str());
  link::MotionTargetCommandBuilder builder(fbb);
  builder.add_base_frame(base);
  builder.add_frames(frames);
  builder.add_joints(joints);
  builder.add_planning_capability_ids(planning_capabilities);
  if (!tcp_frame.IsNull()) builder.add_tcp_frame(tcp_frame);
  if (!stop_response.IsNull()) builder.add_stop_response(stop_response);
  if (!stop_error.IsNull()) builder.add_stop_response_error(stop_error);
  builder.add_manual_control(manual);
  builder.add_target_descriptor(descriptor);
  builder.add_target(target);
  return builder.Finish();
}

flatbuffers::Offset<link::GripperTargetCommand> ExecutionCommandSurface::WriteGripperTargetCommand(
    Composition &composition, flatbuffers::FlatBufferBuilder &fbb) const {
  const auto &binding = composition.direct_control_gripper_binding->value();
  Require(binding.resources.size() == 1U, "direct-control gripper status has no exact scalar resource");
  const auto &resource = binding.resources.front();
  const bool model_backed = resource.source_joint_name.has_value();
  const auto limits = composition.gripper_runtime->position_limits();
  Require(binding.command_schema.has_value() && model_backed == limits.has_value(),
          "direct-control gripper status crosses its retained binding");
  Require(!limits.has_value() ||
              (limits->coordinate_kind == resource.coordinate_kind && std::isfinite(limits->lower_position) &&
               std::isfinite(limits->upper_position) && limits->lower_position <= limits->upper_position),
          "direct-control gripper status has inconsistent units or limits");
  // The target descriptor: the retained gripper descriptor artifact plus the
  // pneumatic outputs of its Program Binding.
  auto descriptor = composition.direct_control_gripper_descriptor.as_object();
  if (composition.direct_control_gripper_program_binding) {
    const auto &product = composition.direct_control_gripper_program_binding->value();
    Require(product.program_binding_id == binding.program_binding_id,
            "manual gripper descriptor differs from its Program Binding");
    const auto target = std::find_if(product.target_bindings.begin(), product.target_bindings.end(),
                                     [&](const auto &row) {
                                       return row.target.component_id == binding.controllable_component_id &&
                                              row.target.command_target_id == binding.command_target_id;
                                     });
    Require(target != product.target_bindings.end(), "manual gripper target is absent from its Program Binding");
    if (target->pneumatic_io) {
      CanonicalValue::Array outputs;
      for (const auto &output : target->pneumatic_io->outputs) {
        const auto signal = std::find_if(product.signal_bindings.begin(), product.signal_bindings.end(),
                                         [&](const auto &row) { return row.reference == output.signal; });
        Require(signal != product.signal_bindings.end() && signal->direction == core::IoSignalDirection::kOutput,
                "manual pneumatic output has no bound output signal");
        outputs.emplace_back(CanonicalValue::Object{
            {"controllable_component_id", CanonicalValue(signal->reference.component_id.value())},
            {"signal_name", CanonicalValue(signal->reference.signal_name)},
            {"open_value", CanonicalValue(output.open_value)},
            {"close_value", CanonicalValue(output.close_value)}});
      }
      Require(!outputs.empty() && outputs.size() <= 2U, "manual pneumatic output count is invalid");
      descriptor.emplace_back("pneumatic_outputs", CanonicalValue(std::move(outputs)));
    }
  }
  const auto descriptor_value = typed_values::WriteGripperDescriptor(fbb, CanonicalValue(std::move(descriptor)));
  const auto schema_id = fbb.CreateString(binding.command_schema->command_schema_id.value());
  const auto schema_revision = fbb.CreateString(binding.command_schema->command_schema_revision.value());
  const auto source_name = fbb.CreateString(model_backed ? *resource.source_joint_name
                                                         : resource.compiled_resource_name);
  const auto gripper_resource = link::CreateGripperResource(
      fbb,
      resource.coordinate_kind == core::CoordinateKind::kAngular ? link::CoordinateUnitKind::angular_rad
                                                                 : link::CoordinateUnitKind::linear_m,
      limits ? flatbuffers::Optional<double>(limits->upper_position) : flatbuffers::nullopt,
      limits ? flatbuffers::Optional<double>(limits->lower_position) : flatbuffers::nullopt, source_name,
      model_backed ? link::GripperResourceSourceKind::model_role : link::GripperResourceSourceKind::component_local);
  const auto manual = link::CreateManualControlDirect(fbb, binding.program_binding_id.value().c_str(),
                                                      binding.program_revision.value().c_str());
  const auto target = link::CreateTargetReferenceDirect(fbb, binding.controllable_component_id.value().c_str(),
                                                        binding.command_target_id.value().c_str());
  link::GripperTargetCommandBuilder builder(fbb);
  builder.add_command_schema_id(schema_id);
  builder.add_command_schema_revision(schema_revision);
  builder.add_resource(gripper_resource);
  builder.add_manual_control(manual);
  builder.add_target_descriptor(descriptor_value);
  builder.add_target(target);
  return builder.Finish();
}

[[nodiscard]] flatbuffers::Offset<link::ExecutionTargets>
  ExecutionCommandSurface::WriteTargets(Composition &composition,
                  const core::ProjectionRevisionDTO &projection,
                  flatbuffers::FlatBufferBuilder &fbb) const {
    Require(composition.bundle != nullptr &&
                composition.bundle->retained_bundle_id() ==
                    projection.retained_bundle_id &&
                composition.bundle->value().cell_graph.graph_revision ==
                    projection.graph_revision,
            "execution targets do not match the verified active bundle");
    struct TargetProjection final {
      std::string command_target_id;
      std::string operation_capability_id;
      flatbuffers::Offset<link::ExecutionTarget> value;
    };
    struct ComponentProjection final {
      Composition *owner;
      std::vector<TargetProjection> targets;
    };
    using TargetKey = std::tuple<std::string, std::string, std::string>;
    std::map<core::ControllableComponentId, Composition *>
        runtime_component_owners;
    // One owner view per component, which stands for it here; a tool with
    // several gripper targets has one view per target, the first standing
    // for the component.
    std::set<std::pair<core::ControllableComponentId, std::string>> runtime_owner_keys;
    const auto register_runtime_component = [&](Composition &candidate) {
      Require(runtime_owner_keys.insert(candidate.owner_key()).second,
              "native execution component has multiple runtime owners");
      runtime_component_owners.emplace(candidate.controllable_component_id, &candidate);
    };
    register_runtime_component(composition);
    for (const auto &participant : composition.participant_compositions) {
      Require(participant != nullptr,
              "native execution component registry contains a missing owner");
      register_runtime_component(*participant);
    }

    std::map<core::ControllableComponentId, ComponentProjection>
        component_targets;
    std::set<core::ControllableComponentId> active_component_ids;
    for (const auto &component :
         composition.bundle->value().cell_graph.controllable_components) {
      Require(active_component_ids.insert(component.controllable_component_id)
                  .second,
              "verified active bundle contains a duplicate component identity");
      const auto runtime_owner =
          runtime_component_owners.find(component.controllable_component_id);
      auto [entry, inserted] = component_targets.try_emplace(
          component.controllable_component_id,
          ComponentProjection{runtime_owner == runtime_component_owners.end()
                                  ? nullptr
                                  : runtime_owner->second,
                              {}});
      static_cast<void>(entry);
      Require(inserted,
              "verified active bundle contains a duplicate target component row");
      Require(component_targets.size() <= 128U,
              "native execution target component list exceeds its bound");
    }
    for (const auto &[component_id, owner] : runtime_component_owners) {
      static_cast<void>(owner);
      Require(active_component_ids.contains(component_id),
              "execution host registry contains a component outside the active bundle");
    }

    std::set<TargetKey> supported_target_keys;

    // One supported target row of `candidate` (its motion or gripper binding).
    const auto append_target = [&](Composition &candidate, const core::RuntimeParticipantBindingDTO &binding,
                                   const CanonicalValue &target_descriptor,
                                   const link::TargetPresentation presentation) {
      const auto &component_id = binding.controllable_component_id;
      const auto runtime_owner = runtime_component_owners.find(component_id);
      Require(runtime_owner != runtime_component_owners.end(),
              "execution target has no component in the runtime registry");
      const auto component = component_targets.find(component_id);
      Require(component != component_targets.end() &&
                  component->second.owner == runtime_owner->second,
              "supported execution target has no matching active runtime owner");

      const auto &command_target_id = binding.command_target_id.value();
      const auto &operation_capability_id = binding.capability_id.value();
      Require(supported_target_keys
                  .insert({component_id.value(), command_target_id,
                           operation_capability_id})
                  .second,
              "native execution component has a duplicate supported target key");
      Require(Text(target_descriptor, "controllable_component_id") == component_id.value() &&
                  Text(target_descriptor, "command_target_id") == command_target_id,
              "execution target descriptor identity crosses its row key");
      const bool motion = presentation == link::TargetPresentation::motion;
      const auto command = motion ? WriteMotionTargetCommand(candidate, *runtime_owner->second, fbb).Union()
                                  : WriteGripperTargetCommand(candidate, fbb).Union();
      const auto target_id = fbb.CreateString(command_target_id);
      const auto capability_id = fbb.CreateString(operation_capability_id);
      component->second.targets.push_back(TargetProjection{
          command_target_id, operation_capability_id,
          link::CreateExecutionTarget(fbb, motion ? link::TargetCommand::motion : link::TargetCommand::gripper,
                                      command, target_id, capability_id, presentation)});
    };

    const auto append_component_targets = [&](Composition &candidate) {
      if (candidate.direct_control_motion_binding.has_value()) {
        Require(candidate.runtime != nullptr &&
                    candidate.direct_control_joint_limits.has_value(),
                "native motion target has no installed motion owner or limits");
        append_target(candidate, candidate.direct_control_motion_binding->value(),
                      candidate.direct_control_motion_descriptor, link::TargetPresentation::motion);
      }
      if (candidate.direct_control_gripper_binding.has_value()) {
        Require(candidate.gripper_runtime != nullptr,
                "native gripper target has no installed controller owner");
        append_target(candidate, candidate.direct_control_gripper_binding->value(),
                      candidate.direct_control_gripper_descriptor, link::TargetPresentation::gripper);
      }
    };
    append_component_targets(composition);
    for (const auto &participant : composition.participant_compositions) {
      append_component_targets(*participant);
    }

    std::set<TargetKey> active_binding_keys;
    for (const auto &binding :
         composition.bundle->value().cell_graph.control_bindings) {
      const auto &component_id = binding.controllable_component_id;
      Require(active_component_ids.contains(component_id),
              "verified active control binding names a missing component");
      const TargetKey key{component_id.value(), binding.command_target_id.value(),
                          binding.capability_id.value()};
      Require(active_binding_keys.insert(key).second,
              "verified active bundle contains an ambiguous target key");
      if (supported_target_keys.contains(key)) {
        continue;
      }
      const auto target_id = fbb.CreateString(binding.command_target_id.value());
      const auto capability_id = fbb.CreateString(binding.capability_id.value());
      component_targets.at(component_id).targets.push_back(TargetProjection{
          binding.command_target_id.value(), binding.capability_id.value(),
          link::CreateExecutionTarget(fbb, link::TargetCommand::NONE, 0, target_id, capability_id,
                                      link::TargetPresentation::unsupported)});
    }
    for (const auto &key : supported_target_keys) {
      Require(active_binding_keys.contains(key),
              "native manual target is absent from the verified active bundle");
    }

    std::vector<flatbuffers::Offset<link::TargetComponent>> components;
    components.reserve(component_targets.size());
    for (auto &[component_id, component] : component_targets) {
      std::sort(component.targets.begin(), component.targets.end(),
                [](const auto &left, const auto &right) {
                  return std::tie(left.command_target_id,
                                  left.operation_capability_id) <
                         std::tie(right.command_target_id,
                                  right.operation_capability_id);
                });
      Require(std::adjacent_find(
                  component.targets.begin(), component.targets.end(),
                  [](const auto &left, const auto &right) {
                    return left.command_target_id == right.command_target_id &&
                           left.operation_capability_id ==
                               right.operation_capability_id;
                  }) == component.targets.end(),
              "native execution component has a duplicate addressed target");

      // A component takes commands exactly while `enabled`.
      bool command_eligible = false;
      if (composition_access_.component_runtime) {
        for (const auto &state : composition_access_.component_runtime->Read().states)
          if (state.component_id == component_id.value() &&
              state.lifecycle == core::ComponentLifecycle::kEnabled)
            command_eligible = true;
      }

      Require(component.targets.size() <= 128U,
              "native execution component target list exceeds its bound");
      std::vector<flatbuffers::Offset<link::ExecutionTarget>> target_rows;
      target_rows.reserve(component.targets.size());
      for (const auto &target : component.targets) target_rows.push_back(target.value);
      const auto targets = fbb.CreateVector(target_rows);
      const auto availability = link::CreateTargetAvailability(
          fbb, command_eligible,
          command_eligible ? flatbuffers::nullopt
                           : flatbuffers::Optional<link::TargetUnavailableReason>(
                                 link::TargetUnavailableReason::component_not_enabled));
      const auto id = fbb.CreateString(component_id.value());
      components.push_back(link::CreateTargetComponent(fbb, availability, id, targets));
    }

    struct IoBindingRow final {
      std::tuple<std::string, std::string, std::string> key;
      flatbuffers::Offset<link::IoSignalBindingRow> value;
    };
    std::vector<IoBindingRow> io_bindings;
    std::vector<deployment::RetainedIoSignalConfiguration> io_catalog;
    if (!composition.direct_control_io_program_bindings.empty()) {
      auto catalog = deployment::ResolveCompiledIoSignalCatalog(
          composition.bundle->value().cell_graph);
      Require(catalog.ok(), "applied I/O source catalog is invalid");
      io_catalog = std::move(catalog.value());
    }
    for (const auto &binding : composition.direct_control_io_program_bindings) {
      Require(binding &&
                  binding->value().retained_bundle_id ==
                      projection.retained_bundle_id &&
                  binding->value().graph_revision == projection.graph_revision,
              "logical input binding differs from the active retained product");
      const auto &product = binding->value();
      const auto target_reference = [&fbb](const core::ProgramTargetReferenceDTO &target) {
        return link::CreateTargetReferenceDirect(fbb, target.component_id.value().c_str(),
                                                 target.command_target_id.value().c_str());
      };
      const auto signal_reference = [&fbb](const core::ProgramSignalReferenceDTO &signal) {
        return link::CreateSignalReferenceDirect(fbb, signal.component_id.value().c_str(),
                                                 signal.signal_name.c_str());
      };
      for (const auto &target : product.target_bindings) {
        const auto &target_ref = target.target;
        std::vector<flatbuffers::Offset<link::ProgramBindingSignal>> signals;
        std::vector<flatbuffers::Offset<link::IoSignalSource>> sources;
        for (const auto &signal : product.signal_bindings) {
          if (signal.target != target_ref) continue;
          const auto &ref = signal.reference;
          const auto source = std::find_if(io_catalog.begin(), io_catalog.end(), [&](const auto &row) {
            return row.descriptor.signal_id.controllable_component_id == ref.component_id &&
                   row.descriptor.signal_id.name == ref.signal_name &&
                   row.command_target_id == target_ref.command_target_id;
          });
          Require(source != io_catalog.end(), "input binding has no exact applied source profile");
          const auto reference = signal_reference(ref);
          const auto signal_target = target_reference(signal.target);
          const auto unit = fbb.CreateString(signal.runtime_unit_id.value());
          const auto digest = fbb.CreateString(signal.signal_descriptor_digest.value());
          const auto value_type = fbb.CreateString(std::string_view("bool"));
          signals.push_back(link::CreateProgramBindingSignal(
              fbb,
              signal.direction == core::IoSignalDirection::kInput ? link::IoSignalDirection::input
                                                                  : link::IoSignalDirection::output,
              reference, unit, digest, signal_target,
              signal.transition_capability == core::IoTransitionCapability::kSampledOnly
                  ? link::IoTransitionCapability::sampled_only
                  : link::IoTransitionCapability::captured,
              value_type));
          const auto source_signal = signal_reference(ref);
          const auto source_kind = fbb.CreateString(source->provider.profile);
          sources.push_back(link::CreateIoSignalSource(fbb, source_signal, source_kind));
        }
        if (signals.empty()) continue;
        const auto binding_id = fbb.CreateString(binding->program_binding_id().value());
        const auto source_rows = fbb.CreateVector(sources);
        const auto signal_rows = fbb.CreateVector(signals);
        const auto row_target = target_reference(target_ref);
        io_bindings.push_back(IoBindingRow{
            {target_ref.component_id.value(), target_ref.command_target_id.value(),
             binding->program_binding_id().value()},
            link::CreateIoSignalBindingRow(fbb, binding_id, source_rows, signal_rows, row_target)});
      }
    }
    std::sort(io_bindings.begin(), io_bindings.end(),
              [](const auto &left, const auto &right) { return left.key < right.key; });
    const auto component_rows = fbb.CreateVector(components);
    flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::IoSignalBindingRow>>> io_rows;
    if (!io_bindings.empty()) {
      std::vector<flatbuffers::Offset<link::IoSignalBindingRow>> rows;
      rows.reserve(io_bindings.size());
      for (const auto &row : io_bindings) rows.push_back(row.value);
      io_rows = fbb.CreateVector(rows);
    }
    // Read-only compiled system signals; present when any.
    std::vector<flatbuffers::Offset<link::SystemSignalRow>> system_signals;
    const auto compiled = deployment::ResolveCompiledIoSignalCatalog(
        composition.bundle->value().cell_graph);
    Require(compiled.ok(), "applied I/O signal catalog is invalid");
    for (const auto &row : compiled.value()) {
      if (row.provider.profile != deployment::kSystemCarriedObjectProfile)
        continue;
      system_signals.push_back(link::CreateSystemSignalRowDirect(
          fbb, row.command_target_id.value().c_str(),
          row.descriptor.signal_id.controllable_component_id.value().c_str(), link::IoSignalDirection::input,
          host_carried_object_lost_signals().Level(row.descriptor.signal_id),
          row.descriptor.signal_id.name.c_str(), row.provider.profile.c_str(), "bool"));
    }
    const auto system_rows = system_signals.empty()
                                 ? flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::SystemSignalRow>>>()
                                 : fbb.CreateVector(system_signals);
    const auto schema = fbb.CreateString(std::string_view("manyforge.execution_targets.v5"));
    return link::CreateExecutionTargets(fbb, component_rows, io_rows, schema, system_rows);
}

HostCapacities ExecutionCommandSurface::CountHostCapacities(Composition &composition) const {
  // The rows WriteTargets writes, counted from the composition they are
  // written from (no reply is built): memory-only, as the caller holds the
  // composition lock.
  Require(composition.bundle != nullptr, "execution targets do not match the verified active bundle");
  HostCapacityCounts counts;
  const auto &graph = composition.bundle->value().cell_graph;
  const auto count_owner = [&counts](const Composition &owner) {
    if (owner.direct_control_motion_binding.has_value()) {
      const auto &motion = owner.direct_control_motion_binding->value();
      counts.target_frames = std::max(counts.target_frames, motion.frame_bindings.size());
      counts.target_joints = std::max(counts.target_joints, motion.resources.size());
      counts.planning_capabilities =
          std::max(counts.planning_capabilities, motion.supporting_capability_provider_paths.size());
      CountDescriptor(owner.direct_control_motion_descriptor, link::TargetPresentation::motion, counts);
    }
    if (owner.direct_control_gripper_binding.has_value())
      CountDescriptor(owner.direct_control_gripper_descriptor, link::TargetPresentation::gripper, counts);
  };
  count_owner(composition);
  for (const auto &participant : composition.participant_compositions)
    count_owner(*participant);
  // The I/O binding rows: one per Program binding target with signals.
  for (const auto &binding : composition.direct_control_io_program_bindings)
    for (const auto &target : binding->value().target_bindings)
      if (std::any_of(binding->value().signal_bindings.begin(), binding->value().signal_bindings.end(),
                      [&target](const auto &signal) { return signal.target == target.target; }))
        ++counts.program_bindings;
  const auto compiled = deployment::ResolveCompiledIoSignalCatalog(graph);
  Require(compiled.ok(), "applied I/O signal catalog is invalid");
  counts.io_signals = compiled.value().size();
  counts.system_signals = static_cast<std::size_t>(
      std::count_if(compiled.value().begin(), compiled.value().end(), [](const auto &row) {
        return row.provider.profile == deployment::kSystemCarriedObjectProfile;
      }));
  if (composition.compiled_global_io_rules != nullptr) {
    counts.rules = composition.compiled_global_io_rules->rules.size();
    for (const auto &rule : composition.compiled_global_io_rules->rules)
      CountRule(rule.condition.get(), rule.waiting_for_program_keys, counts.rule_capacities);
  }
  // OD-511 (a): the applied Program's node interrupt rules arm the F4 rule
  // rows; their inputs and keys bound the rows' evidence as well.
  if (composition.program != nullptr && composition.program_binding != nullptr) {
    const auto conditions = deployment::compile_program_io_conditions(
        *composition.program, *composition.program_binding, *composition.bundle);
    if (conditions.ok())
      for (const auto &node : conditions.value().program_node_conditions)
        CountRule(node.condition.get(), {}, counts.rule_capacities);
  }
  if (const auto *kernel = composition.active_addressed_kernel(); kernel != nullptr)
    counts.stop_participants = kernel->max_live_stop_participants();
  for (const auto &component : graph.controllable_components)
    counts.component_streams = std::max(
        counts.component_streams, host_component_stream_health()->Read(component.controllable_component_id).size());
  return HostCapacitiesOf(composition.publication_generation.value(), graph, counts);
}

namespace {
/// A descriptor `tcps` row's `entry` (the retained artifact's form).
core::TcpEntryReferenceDTO TcpEntryOf(const CanonicalValue &entry) {
  const auto &target = Member(entry, "target");
  const auto &frame = Member(entry, "frame");
  return core::TcpEntryReferenceDTO{
      core::ProgramTargetReferenceDTO{core::ControllableComponentId(Text(target, "component_id")),
                                      core::CommandTargetId(Text(target, "command_target_id"))},
      core::ProgramFrameReferenceDTO{core::ControllableComponentId(Text(frame, "component_id")),
                                     core::FrameRoleId(Text(frame, "frame_id"))}};
}
} // namespace

flatbuffers::Offset<link::JointPositionsObserved> ExecutionCommandSurface::WriteMotionObserved(
    Composition &composition, const core::ObservedStateSnapshotDTO &observed_state,
    flatbuffers::FlatBufferBuilder &fbb) const {
  const auto &binding = composition.direct_control_motion_binding->value();
  Require(observed_state.complete && observed_state.resources.size() == binding.resources.size() &&
              observed_state.joint_names.size() == binding.resources.size() &&
              observed_state.positions.size() == binding.resources.size(),
          "direct-control observation crosses its retained target");
  std::vector<flatbuffers::Offset<flatbuffers::String>> source_joint_names;
  std::vector<double> positions_rad;
  source_joint_names.reserve(binding.resources.size());
  positions_rad.reserve(binding.resources.size());
  for (std::size_t index = 0U; index < binding.resources.size(); ++index) {
    const auto &resource = binding.resources[index];
    const auto *position = std::get_if<core::AngularPositionDTO>(&observed_state.positions[index]);
    Require(resource.source_joint_name.has_value() && resource.coordinate_kind == core::CoordinateKind::kAngular &&
                observed_state.resources[index] == resource.resource_id &&
                observed_state.joint_names[index] == resource.compiled_resource_name && position != nullptr &&
                std::isfinite(position->value_rad),
            "direct-control observation crosses its source-local binding");
    source_joint_names.push_back(fbb.CreateString(*resource.source_joint_name));
    positions_rad.push_back(position->value_rad);
  }
  const auto base_frame = std::find_if(binding.frame_bindings.begin(), binding.frame_bindings.end(),
                                       [](const auto &frame) {
                                         return frame.reference.frame_id.value() ==
                                                deployment::kDirectControlBaseFrameRoleId;
                                       });
  Require(base_frame != binding.frame_bindings.end(), "direct-control observation has no exact base frame binding");
  // FK in `base` only for TCPs this robot carries. The full list also
  // contains unmounted tools, whose pose is not available in this robot's
  // retained kinematic model. `current_tcp_pose` is the End-effector TCP's
  // pose, null when the robot has none.
  const core::RobotStateDTO robot_state{observed_state.joint_names, positions_rad, {}};
  const auto *tcps = composition.direct_control_motion_descriptor.find_object_member("tcps");
  Require(tcps != nullptr && tcps->is_array(), "direct-control descriptor has no TCP list");
  std::vector<flatbuffers::Offset<link::TcpPoseRow>> tcp_poses;
  flatbuffers::Offset<link::Pose> current_tcp_pose;
  for (const auto &tcp : tcps->as_array()) {
    const auto *entry = tcp.find_object_member("entry");
    const auto *frame = tcp.find_object_member("frame");
    const auto *display = tcp.find_object_member("display");
    const auto *mounted_here = tcp.find_object_member("mounted_here");
    Require(entry != nullptr && frame != nullptr && display != nullptr && mounted_here != nullptr &&
                mounted_here->is_bool(),
            "direct-control TCP row has no exact entry/frame/display");
    if (!mounted_here->as_bool()) continue;
    const auto pose = composition.runtime->kinematic_model->forward_kinematics(core::FkRequestDTO{
        robot_state, frame->find_object_member("compiled_frame_name")->as_string(),
        base_frame->compiled_frame_name});
    if (!pose.ok()) throw core::TypedError(CommandReadFailed(pose.error()));
    if (tcp.find_object_member("default")->as_bool())
      current_tcp_pose = typed_values::WritePose(fbb, pose.value());
    const auto entry_value = core::WriteTcpEntryReference(fbb, TcpEntryOf(*entry));
    const auto pose_value = typed_values::WritePose(fbb, pose.value());
    tcp_poses.push_back(link::CreateTcpPoseRow(fbb, entry_value, pose_value));
  }
  const auto positions = fbb.CreateVector(positions_rad);
  const auto epoch = fbb.CreateString(observed_state.source_epoch.value());
  const auto names = fbb.CreateVector(source_joint_names);
  const auto poses = fbb.CreateVector(tcp_poses);
  return link::CreateJointPositionsObserved(fbb, true, current_tcp_pose, positions, observed_state.sequence, epoch,
                                            names, poses);
}

flatbuffers::Offset<link::CoordinateObserved> ExecutionCommandSurface::WriteGripperObserved(
    Composition &composition, const core::ObservedStateSnapshotDTO *observed_state,
    flatbuffers::FlatBufferBuilder &fbb) const {
  const auto &binding = composition.direct_control_gripper_binding->value();
  Require(binding.resources.size() == 1U, "direct-control gripper observation has no exact scalar resource");
  const auto &resource = binding.resources.front();
  const bool model_backed = resource.source_joint_name.has_value();
  if (observed_state == nullptr) {
    Require(!model_backed, "model-backed gripper observation is unavailable");
    return {};
  }
  Require(observed_state->complete && observed_state->resources.size() == 1U &&
              observed_state->joint_names.size() == 1U && observed_state->positions.size() == 1U &&
              observed_state->resources.front() == resource.resource_id &&
              observed_state->joint_names.front() == resource.compiled_resource_name &&
              core::coordinate_kind(observed_state->positions.front()) == resource.coordinate_kind,
          "direct-control gripper observation crosses its retained target");
  const auto position = typed_values::WriteCoordinatePosition(fbb, observed_state->positions.front());
  const auto name = fbb.CreateString(model_backed ? *resource.source_joint_name : resource.compiled_resource_name);
  const auto epoch = fbb.CreateString(observed_state->source_epoch.value());
  return link::CreateCoordinateObserved(fbb, true, position.type, position.value, observed_state->sequence, name,
                                        epoch);
}

flatbuffers::Offset<link::ActiveTcpStatus> ExecutionCommandSurface::WriteActiveTcpStatus(
    Composition &composition, flatbuffers::FlatBufferBuilder &fbb) const {
  if (!composition.ros2_control_runtime_handle) return {};
  const auto reading = composition.ros2_control_runtime_handle->ReadActiveTcp();
  if (!reading.value)
    return link::CreateActiveTcpStatus(fbb, 0, 0, reading.registration_generation, reading.sequence);
  Require(reading.reference.has_value(), "Active TCP row has no direct reference");
  // Rebase point: the descriptor row's display name for this entry.
  const auto &tcp = reading.value->entry;
  std::string display = tcp.target.component_id.value() + " \xc2\xb7 " + tcp.target.command_target_id.value() +
                        " \xc2\xb7 " + tcp.frame.frame_id.value();
  if (const auto *rows = composition.direct_control_motion_descriptor.find_object_member("tcps");
      rows != nullptr && rows->is_array()) {
    for (const auto &row : rows->as_array()) {
      const auto *row_entry = row.find_object_member("entry");
      const auto *row_display = row.find_object_member("display");
      if (row_entry != nullptr && row_entry->is_object() && TcpEntryOf(*row_entry) == *reading.reference &&
          row_display != nullptr && row_display->is_string())
        display = row_display->as_string();
    }
  }
  const auto display_value = fbb.CreateString(display);
  const auto entry = core::WriteTcpEntryReference(fbb, *reading.reference);
  return link::CreateActiveTcpStatus(fbb, display_value, entry, reading.registration_generation, reading.sequence);
}

[[nodiscard]] ReplyOutcome ExecutionCommandSurface::ControlStateResponse(
    Composition &composition, const core::ProjectionRevisionDTO &projection,
    flatbuffers::FlatBufferBuilder &fbb) const {
  const auto control_state = WriteControlState(composition, fbb);
  const auto identity = WriteIdentity(composition, projection, fbb);
  return Ok(link::Reply::control_state, link::CreateControlStateReply(fbb, control_state, identity));
}

[[nodiscard]] flatbuffers::Offset<link::ExecutionControlState> ExecutionCommandSurface::WriteControlState(
    Composition &composition, flatbuffers::FlatBufferBuilder &fbb) const {
  const auto current = ReadCurrentControlState(composition);
  flatbuffers::Offset<link::RuntimeScaleControlStatus> runtime_scale_control_value;
  if (composition.direct_control_motion_binding.has_value()) {
    const auto &motion_binding = composition.direct_control_motion_binding->value();
    const core::RuntimeScaleControlSelectorDTO runtime_scale_selector{
        motion_binding.program_binding_id, motion_binding.controllable_component_id,
        motion_binding.command_target_id};
    // This generic control projection shares the intrinsic manual target table.
    // Captured Program/group scaling has its separate explicit selector query.
    const auto runtime_scale_control =
        composition.active_addressed_kernel()->present_runtime_scale_control(
            runtime_scale_selector);
    if (!runtime_scale_control.ok())
      throw core::TypedError(CommandReadFailed(runtime_scale_control.error()));
    runtime_scale_control_value =
        typed_values::WriteRuntimeScaleControlStatus(fbb, runtime_scale_control.value());
  }
  const auto manual_operations =
      CurrentDirectControlManualOperations<core::ProgramTargetReferenceDTO>(
          composition, *composition.active_addressed_kernel());
  std::vector<flatbuffers::Offset<link::ManualOperationRow>> manual_operation_rows;
  manual_operation_rows.reserve(manual_operations.size());
  for (const auto &manual : manual_operations) {
    const auto operation = typed_values::WriteOperationState(fbb, manual.operation);
    manual_operation_rows.push_back(link::CreateManualOperationRow(fbb, operation, manual.resident));
  }
  struct ObservedRow final {
    std::tuple<std::string, std::string, std::string> key;
    flatbuffers::Offset<link::ObservedTargetRow> value;
  };
  std::vector<ObservedRow> observed_rows;
  observed_rows.reserve(2U *
                        (1U + composition.participant_compositions.size()));
  const auto append_observed_target_state = [&](Composition &candidate,
                                                const CurrentControlState
                                                    &state) {
    // BATCH-050-ROWS-2 B2: a motion row always carries `active_tcp` (null
    // without a ROS runtime handle); a gripper row has none (its own arm).
    const auto row = [&fbb](const core::RuntimeParticipantBindingDTO &binding,
                            const link::ObservedTargetKind kind_type, const flatbuffers::Offset<void> kind,
                            const link::ObservedState observed_type, const flatbuffers::Offset<void> observed) {
      const auto component = fbb.CreateString(binding.controllable_component_id.value());
      const auto target = fbb.CreateString(binding.command_target_id.value());
      const auto capability = fbb.CreateString(binding.capability_id.value());
      return ObservedRow{{binding.controllable_component_id.value(), binding.command_target_id.value(),
                          binding.capability_id.value()},
                         link::CreateObservedTargetRow(fbb, component, target, capability, kind_type, kind,
                                                       observed_type, observed)};
    };
    if (candidate.direct_control_motion_binding.has_value()) {
      const auto &motion = candidate.direct_control_motion_binding->value();
      const auto observed = state.motion.has_value() ? WriteMotionObserved(candidate, *state.motion, fbb)
                                                     : flatbuffers::Offset<link::JointPositionsObserved>();
      const auto active_tcp = WriteActiveTcpStatus(candidate, fbb);
      const auto members = link::CreateMotionTargetRowMembers(fbb, active_tcp);
      observed_rows.push_back(row(motion, link::ObservedTargetKind::motion, members.Union(),
                                  observed.IsNull() ? link::ObservedState::NONE
                                                    : link::ObservedState::joint_positions,
                                  observed.Union()));
    }
    if (candidate.direct_control_gripper_binding.has_value()) {
      const auto &gripper = candidate.direct_control_gripper_binding->value();
      const auto observed = state.gripper.has_value() ? WriteGripperObserved(candidate, &*state.gripper, fbb)
                                                      : flatbuffers::Offset<link::CoordinateObserved>();
      const auto members = link::CreateGripperTargetRowMembers(fbb);
      observed_rows.push_back(row(gripper, link::ObservedTargetKind::gripper, members.Union(),
                                  observed.IsNull() ? link::ObservedState::NONE
                                                    : link::ObservedState::coordinate,
                                  observed.Union()));
    }
  };
  append_observed_target_state(composition, current);
  for (const auto &participant : composition.participant_compositions) {
    append_observed_target_state(*participant,
                                 ReadCurrentControlState(*participant));
  }
  std::sort(
      observed_rows.begin(), observed_rows.end(),
      [](const auto &left, const auto &right) { return left.key < right.key; });
  Require(std::adjacent_find(observed_rows.begin(), observed_rows.end(),
                             [](const auto &left, const auto &right) {
                               return left.key == right.key;
                             }) == observed_rows.end(),
          "control-state projection has duplicate observed target identities");
  std::vector<flatbuffers::Offset<link::ObservedTargetRow>> observed_target_rows;
  observed_target_rows.reserve(observed_rows.size());
  for (const auto &row : observed_rows) observed_target_rows.push_back(row.value);
  const auto cell_stop_action =
      typed_values::WriteCellStopAction(fbb, composition.active_addressed_kernel()->cell_stop_action_projection());
  const auto manual_rows = fbb.CreateVector(manual_operation_rows);
  const auto observed_targets = fbb.CreateVector(observed_target_rows);
  const auto schema = fbb.CreateString(std::string_view("manyforge.execution_control_state.v8"));
  return link::CreateExecutionControlState(fbb, cell_stop_action, manual_rows, observed_targets,
                                           runtime_scale_control_value, schema);
}

[[nodiscard]] ExecutionCommandSurface::ObservationProjection
  ExecutionCommandSurface::BuildObservationProjection(Composition &composition) const {
    std::shared_ptr<IRetainedObservedStateChannel> wake_channel;
    std::optional<std::uint64_t> wake_incarnation;
    const auto capture_wake_channel = [&](
        const std::shared_ptr<IRetainedObservedStateChannel> &channel) {
      Require(channel != nullptr,
              "active native component has no retained observation channel");
      const auto *render_channel =
          dynamic_cast<const RetainedObservedStateChannel *>(channel.get());
      Require(render_channel != nullptr,
              "native observation channel has no shared render wake identity");
      if (!wake_channel) {
        wake_channel = channel;
        wake_incarnation = render_channel->render_incarnation();
      } else {
        Require(wake_incarnation == render_channel->render_incarnation(),
                "native component observations do not share one cell render wake");
      }
    };

    using ObservationRow = ObservationRowValue;
    const auto kind_of = [](const bool angular) {
      return angular ? link::ObservedCoordinateKind::angular : link::ObservedCoordinateKind::linear;
    };
    // Apply publishes routes on the live product without the composition
    // fence. The channel is therefore the sole source of each target's route
    // binding: binding and sample are read together under its route fence,
    // never as an owner binding read followed by a later state read.
    struct ObservationSource final {
      std::shared_ptr<RetainedObservedStateChannel> channel;
      core::ControllableComponentId controllable_component_id;
      bool pneumatic_display{};
      // Render-only measured coordinates beside a commanded motion authority.
      std::optional<core::RequiredRobotMeasuredStateSource> measured{};
    };
    std::vector<ObservationSource> sources;
    sources.reserve(2U * (1U + composition.participant_compositions.size()));
    std::vector<ObservationRow> rows;
    rows.reserve(2U * (1U + composition.participant_compositions.size()));
    std::vector<ObservationRow> measured_rows;
    std::vector<core::SpringCompressionDTO> springs;
    constexpr std::size_t kMaximumObservedSpringCompressions = 64U;
    const auto append_target = [&](
        const std::shared_ptr<IRetainedObservedStateChannel> &selected_channel,
        const core::ControllableComponentId &owner_component_id,
        const bool pneumatic_display = false) {
      capture_wake_channel(selected_channel);
      sources.push_back(ObservationSource{
          std::static_pointer_cast<RetainedObservedStateChannel>(
              selected_channel),
          owner_component_id, pneumatic_display});
    };
    // A measured row is presentation only: a stale, incomplete or mismatched
    // sample omits the row and never fails the commanded observation.
    const auto project_measured =
        [&](const core::RequiredRobotMeasuredStateSource &measured,
            const core::RuntimeParticipantBinding &binding,
            const std::int64_t now) {
          const auto observed = measured.reader->current_state(
              measured.descriptor.publication.query_context, now);
          if (!observed.ok()) return;
          const auto &state = observed.value();
          const auto &resources = binding.value().resources;
          if (!state.complete || state.resources.size() != resources.size() ||
              state.joint_names.size() != resources.size() ||
              state.positions.size() != resources.size())
            return;
          const auto &value = binding.value();
          ObservationRow row{{value.controllable_component_id.value(), value.command_target_id.value(),
                              value.capability_id.value()},
                             {}, {}, {}, {}, state.source_epoch.value(), state.sequence};
          for (std::size_t index = 0U; index < resources.size(); ++index) {
            const auto &resource = resources[index];
            const auto *angular =
                std::get_if<core::AngularPositionDTO>(&state.positions[index]);
            const auto *linear =
                std::get_if<core::LinearPositionDTO>(&state.positions[index]);
            if (!resource.source_joint_name.has_value() ||
                state.resources[index] != resource.resource_id ||
                state.joint_names[index] != resource.compiled_resource_name ||
                !((angular && resource.coordinate_kind ==
                                  core::CoordinateKind::kAngular) ||
                  (linear && resource.coordinate_kind ==
                                 core::CoordinateKind::kLinear)))
              return;
            const double position = angular ? angular->value_rad : linear->value_m;
            if (!std::isfinite(position)) return;
            row.source_joint_names.push_back(*resource.source_joint_name);
            row.compiled_joint_names.push_back(resource.compiled_resource_name);
            row.coordinate_kinds.push_back(kind_of(angular != nullptr));
            row.positions_si.push_back(position);
          }
          measured_rows.push_back(std::move(row));
        };
    const auto project_target = [&](const ObservationSource &source) {
      if (source.pneumatic_display) {
        const auto render = source.channel->current_bound_render_state();
        if (!render.ok()) throw core::TypedError(CommandReadFailed(render.error()));
        const auto& binding = render.value().binding.value();
        Require(binding.controllable_component_id == source.controllable_component_id &&
                    binding.control_path && binding.resources.size() == render.value().positions_si.size() &&
                    binding.resources.size() == render.value().compiled_joint_names.size(),
                "pneumatic display crosses its exact retained binding");
        ObservationRow row{
            {binding.controllable_component_id.value(), binding.command_target_id.value(), binding.capability_id.value()},
            {}, {}, {}, {}, "render." + std::to_string(render.value().render_incarnation),
            render.value().render_generation};
        for (std::size_t i = 0; i < binding.resources.size(); ++i) {
          const auto& resource = binding.resources[i];
          Require(resource.source_joint_name && resource.compiled_resource_name ==
                      render.value().compiled_joint_names[i] && std::isfinite(render.value().positions_si[i]),
                  "pneumatic display has invalid retained coordinates");
          row.source_joint_names.push_back(*resource.source_joint_name);
          row.compiled_joint_names.push_back(resource.compiled_resource_name);
          row.coordinate_kinds.push_back(kind_of(resource.coordinate_kind == core::CoordinateKind::kAngular));
          row.positions_si.push_back(render.value().positions_si[i]);
        }
        rows.push_back(std::move(row));
        return;
      }
      const auto now = composition.cell_runtime != nullptr
                           ? composition.cell_runtime->clock()->now()
                       : composition.runtime != nullptr &&
                                 composition.runtime->clock != nullptr
                           ? composition.runtime->clock->now()
                           : WallClock{}.now();
      // The same live rule, so a stale broadcaster does not
      // hide a Real arm whose display follows its vendor joint topic.
      const auto observed = source.channel->current_live_bound_state(now);
      if (!observed.ok()) throw core::TypedError(CommandReadFailed(observed.error()));
      const auto &binding = observed.value().binding.value();
      Require(binding.controllable_component_id ==
                      source.controllable_component_id &&
                  binding.control_path.has_value() &&
                  !binding.resources.empty(),
              "native observation target has no sealed control path or resources");
      const bool any_model_resource = std::any_of(
          binding.resources.begin(), binding.resources.end(),
          [](const auto &resource) {
            return resource.source_joint_name.has_value();
          });
      if (!any_model_resource)
        return;
      Require(std::all_of(binding.resources.begin(), binding.resources.end(),
                          [](const auto &resource) {
                            return resource.source_joint_name.has_value();
                          }),
              "native observation target mixes model and component-local resources");
      const auto &state = observed.value().state;
      const auto &path = *binding.control_path;
      std::vector<std::string_view> identity_mismatches;
      const auto check_identity = [&](const std::string_view field,
                                      const bool matches) {
        if (!matches) identity_mismatches.push_back(field);
      };
      check_identity("complete", state.complete);
      check_identity("resources", state.resources.size() ==
                                      binding.resources.size());
      check_identity("joint_names", state.joint_names.size() ==
                                        binding.resources.size());
      check_identity("positions", state.positions.size() ==
                                     binding.resources.size());
      check_identity("component_id", state.controllable_component_id ==
                                         binding.controllable_component_id);
      check_identity("command_target_id", state.command_target_id ==
                                               binding.command_target_id);
      check_identity("control_domain_id", state.control_domain_id ==
                                             path.control_domain_id);
      check_identity("control_domain_revision",
                     state.control_domain_revision ==
                         path.control_domain_revision);
      check_identity("control_binding_id", state.control_binding_id ==
                                               path.control_binding_id);
      check_identity("control_binding_revision",
                     state.control_binding_revision ==
                         path.control_binding_revision);
      check_identity("provider_instance_id", state.provider_instance_id ==
                                                 path.provider_instance_id);
      check_identity("provider_manifest_id", state.provider_manifest_id ==
                                                 path.provider_manifest_id);
      check_identity("provider_manifest_revision",
                     state.provider_manifest_revision ==
                         path.provider_manifest_revision);
      check_identity("controller_topology_id",
                     state.controller_topology_id ==
                         path.controller_topology_id);
      check_identity("topology_revision", state.topology_revision ==
                                               path.topology_revision);
      check_identity("control_route_id", state.control_route_id ==
                                              path.control_route_id);
      check_identity("active_control_configuration_id",
                     state.active_control_configuration_id ==
                         path.active_control_configuration_id);
      check_identity("active_control_configuration_generation",
                     state.active_control_configuration_generation ==
                         path.active_control_configuration_generation);
      check_identity("state_authority_id", state.state_authority_id ==
                                                path.state_authority_id);
      check_identity("state_authority_class", state.state_authority_class ==
                                                   path.state_authority_class);
      check_identity("source_epoch",
                     state.source_epoch == path.provider_runtime_epoch);
      if (!identity_mismatches.empty()) throw core::TypedError(HostGuardFailed());
      ObservationRow row{{binding.controllable_component_id.value(), binding.command_target_id.value(),
                          binding.capability_id.value()},
                         {}, {}, {}, {}, state.source_epoch.value(), state.sequence};
      row.source_joint_names.reserve(binding.resources.size());
      row.compiled_joint_names.reserve(binding.resources.size());
      row.coordinate_kinds.reserve(binding.resources.size());
      row.positions_si.reserve(binding.resources.size());
      for (std::size_t index = 0U; index < binding.resources.size(); ++index) {
        const auto &resource = binding.resources[index];
        const auto *angular =
            std::get_if<core::AngularPositionDTO>(&state.positions[index]);
        const auto *linear =
            std::get_if<core::LinearPositionDTO>(&state.positions[index]);
        Require(resource.source_joint_name.has_value() &&
                    state.resources[index] == resource.resource_id &&
                    state.joint_names[index] ==
                        resource.compiled_resource_name &&
                    ((angular && resource.coordinate_kind ==
                                     core::CoordinateKind::kAngular) ||
                     (linear && resource.coordinate_kind ==
                                    core::CoordinateKind::kLinear)),
                "selected observation has invalid retained coordinates");
        const double value = angular ? angular->value_rad : linear->value_m;
        Require(std::isfinite(value),
                "selected observation position is not finite");
        row.source_joint_names.push_back(*resource.source_joint_name);
        row.compiled_joint_names.push_back(resource.compiled_resource_name);
        row.coordinate_kinds.push_back(kind_of(angular != nullptr));
        row.positions_si.push_back(value);
      }
      // A measured Real arm with a vendor joint topic shows its vendor
      // display coordinates (once one valid sample arrived). Presentation
      // only; the addressed state is unchanged.
      if (const auto render = source.channel->current_bound_render_state();
          render.ok() && render.value().display_only &&
          render.value().binding.value() == binding &&
          render.value().positions_si.size() == binding.resources.size() &&
          render.value().compiled_joint_names.size() == binding.resources.size()) {
        bool aligned = true;
        for (std::size_t index = 0U; aligned && index < binding.resources.size(); ++index)
          aligned = render.value().compiled_joint_names[index] ==
                        binding.resources[index].compiled_resource_name &&
                    std::isfinite(render.value().positions_si[index]);
        if (aligned) {
          row.positions_si = render.value().positions_si;
          row.source_epoch = "render." + std::to_string(render.value().render_incarnation);
          row.source_sequence = render.value().render_generation;
        }
      }
      rows.push_back(std::move(row));
      if (source.measured.has_value())
        project_measured(*source.measured, observed.value().binding, now);
    };

    const auto append_owner = [&](Composition &owner) {
      if (IsQualifiedProviderOnlyView(owner))
        return; // This qualified I/O view has no physical joint observation.
      Require((owner.runtime == nullptr) != (owner.gripper_runtime == nullptr),
              "native observation component has no unique runtime owner");
      if (owner.runtime != nullptr) {
        // OD-358: the compressed spring pairs this robot's monitor sees.
        if (owner.runtime->participant_engine != nullptr)
          for (auto &spring : owner.runtime->participant_engine->spring_compressions())
            springs.push_back(std::move(spring));
        if (owner.direct_control_motion_binding.has_value()) {
          append_target(owner.runtime->motion_state_channel,
                        owner.controllable_component_id);
          // Selected by data: a commanded authority with a prepared measured
          // source. A measured-primary channel already renders measurement.
          if (owner.runtime->motion_state_channel->source_kind() ==
              core::ObservedStateSourceKind::kCommandedState)
            sources.back().measured =
                owner.runtime->TryReadMotionMeasuredSource();
        }
        Require(owner.direct_control_motion_binding.has_value(),
                "native component has no supported observed target");
        return;
      }
      Require(!owner.direct_control_motion_binding.has_value() &&
                  owner.direct_control_gripper_binding.has_value(),
              "gripper-only native owner has a non-gripper target");
      append_target(owner.gripper_runtime->state_channel(),
                    owner.controllable_component_id,
                    owner.gripper_runtime->backend()->gripper_actuation_kind(
                        owner.direct_control_gripper_binding->value().command_target_id.value()) ==
                        core::GripperActuationKind::kPneumatic);
    };

    append_owner(composition);
    for (const auto &participant : composition.participant_compositions) {
      Require(participant != nullptr,
              "native observation composition has a missing component owner");
      append_owner(*participant);
    }
    Require(wake_channel != nullptr && wake_incarnation.has_value(),
            "native cell has no owner observation wake source");
    // Read the cell-wide wake generation before taking the immutable source
    // snapshots. A later publication is either visible below or makes the
    // waiter predicate immediately true.
    const auto change_generation = wake_channel->render_change_generation();
    for (const auto &source : sources)
      project_target(source);
    const auto stream_epoch =
        "render." + std::to_string(*wake_incarnation);
    std::sort(rows.begin(), rows.end(), [](const auto &left, const auto &right) {
      return left.key < right.key;
    });
    Require(std::adjacent_find(rows.begin(), rows.end(),
                               [](const auto &left, const auto &right) {
                                 return left.key == right.key;
                               }) == rows.end(),
            "native cell observation repeats a target identity");
    std::sort(measured_rows.begin(), measured_rows.end(),
              [](const auto &left, const auto &right) {
                return left.key < right.key;
              });
    // Absent when no spring pair is compressed. Bounded like the targets.
    std::sort(springs.begin(), springs.end(), [](const auto &left, const auto &right) {
      return std::tie(left.rule_id, left.a_component_id, left.a_link,
                      left.a_scene_resource_id) <
             std::tie(right.rule_id, right.a_component_id, right.a_link,
                      right.a_scene_resource_id);
    });
    if (springs.size() > kMaximumObservedSpringCompressions)
      springs.resize(kMaximumObservedSpringCompressions);
    const auto &bundle = *composition.bundle;
    ObservationValue observation{bundle.value().cell_graph.cell_id.value(),
                                 bundle.value().cell_graph.graph_revision.value(),
                                 bundle.retained_bundle_id().value(),
                                 std::move(rows),
                                 std::move(measured_rows),
                                 std::move(springs)};
    return ObservationProjection{std::move(observation), std::move(wake_channel),
                                 stream_epoch, change_generation,
                                 change_generation};
  }

ReplyOutcome ExecutionCommandSurface::WriteObservation(const ObservationProjection &projection,
                                                       flatbuffers::FlatBufferBuilder &fbb) const {
  const auto &value = projection.observation;
  const auto write_rows = [&fbb](const std::vector<ObservationRowValue> &rows) {
    std::vector<flatbuffers::Offset<link::ObservationTargetRow>> offsets;
    offsets.reserve(rows.size());
    for (const auto &row : rows) {
      const auto &[component_id, command_target_id, capability_id] = row.key;
      const auto target = fbb.CreateString(command_target_id);
      const auto compiled = fbb.CreateVectorOfStrings(row.compiled_joint_names);
      const auto component = fbb.CreateString(component_id);
      const auto capability = fbb.CreateString(capability_id);
      const auto kinds = fbb.CreateVector(reinterpret_cast<const std::uint8_t *>(row.coordinate_kinds.data()),
                                          row.coordinate_kinds.size());
      const auto positions = fbb.CreateVector(row.positions_si);
      const auto epoch = fbb.CreateString(row.source_epoch);
      const auto names = fbb.CreateVectorOfStrings(row.source_joint_names);
      offsets.push_back(link::CreateObservationTargetRow(
          fbb, target, compiled, component, capability,
          flatbuffers::Offset<flatbuffers::Vector<link::ObservedCoordinateKind>>(kinds.o), positions, epoch, names,
          row.source_sequence));
    }
    return fbb.CreateVector(offsets);
  };
  const auto targets = write_rows(value.targets);
  const auto measured = write_rows(value.measured_targets);
  flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::SpringCompression>>> springs;
  if (!value.spring_compressions.empty()) {
    std::vector<flatbuffers::Offset<link::SpringCompression>> rows;
    rows.reserve(value.spring_compressions.size());
    for (const auto &spring : value.spring_compressions) {
      link::SpringSide side_type;
      flatbuffers::Offset<void> side;
      if (spring.a_kind == core::SpringCompressionDTO::SideKind::kComponentLink) {
        side_type = link::SpringSide::component_link;
        side = link::CreateSpringComponentLinkSideDirect(fbb, spring.a_component_id.c_str(), spring.a_link.c_str())
                   .Union();
      } else {
        side_type = link::SpringSide::scene_object;
        side = link::CreateSpringSceneObjectSideDirect(fbb, spring.a_scene_resource_id.c_str()).Union();
      }
      const auto direction = fbb.CreateVector(spring.push_direction.data(), spring.push_direction.size());
      const auto rule_id = fbb.CreateString(spring.rule_id);
      rows.push_back(link::CreateSpringCompression(fbb, side_type, side, spring.depth_m, direction, rule_id));
    }
    springs = fbb.CreateVector(rows);
  }
  const auto start_id = fbb.CreateString(start_id_text_);
  const auto cell_id = fbb.CreateString(value.cell_id);
  const auto graph_revision = fbb.CreateString(value.graph_revision);
  const auto bundle_id = fbb.CreateString(value.retained_bundle_id);
  const auto schema = fbb.CreateString(std::string_view("manyforge.execution_observation.v5"));
  const auto epoch = fbb.CreateString(projection.source_epoch);
  const auto observation =
      link::CreateExecutionObservation(fbb, start_id, cell_id, graph_revision, measured, bundle_id, schema, epoch,
                                       projection.source_sequence, springs, targets);
  return Ok(link::Reply::observation, link::CreateObservationReply(fbb, observation));
}

[[nodiscard]] ReplyOutcome
  ExecutionCommandSurface::ObservationResponse(Composition &composition,
                                               flatbuffers::FlatBufferBuilder &fbb) const {
    return WriteObservation(BuildObservationProjection(composition), fbb);
  }

[[nodiscard]] ReplyOutcome
  ExecutionCommandSurface::ObservationResponseAfter(const Command &command, const int client_fd,
                           const std::stop_token stop_token,
                           flatbuffers::FlatBufferBuilder &fbb) const {
    while (!stop_token.stop_requested()) {
      std::optional<ObservationProjection> projection;
      {
        // Keep the composition alive only while taking one immutable current
        // projection. Waiting never holds the Manager reconfiguration fence.
        std::shared_lock composition_lock(composition_access_.mutex);
        if (composition_access_.current == nullptr) {
          link::ErrorDetailsKernelRefusalT details;
          details.application_start_id = start_id_text_;
          return RefuseKernel(core::MakeError("execution_owner_not_ready", std::move(details)));
        }
        projection.emplace(
            BuildObservationProjection(*composition_access_.current));
      }
      auto current = std::move(*projection);
      if (!command.observation_after_application_start_id.has_value() ||
          *command.observation_after_application_start_id != application_start_id_ ||
          *command.observation_after_source_epoch != current.source_epoch ||
          *command.observation_after_source_sequence <
              current.source_sequence) {
        return WriteObservation(current, fbb);
      }
      if (*command.observation_after_source_sequence >
          current.source_sequence) {
        return RefuseKernel(core::MakeError("execution_observation_cursor_invalid"));
      }

      while (!stop_token.stop_requested() &&
             !current.channel->wait_for_render_change(
                 current.change_generation, std::chrono::seconds(1))) {
        // The bounded wake is only a disconnect/shutdown check. A timeout
        // performs no owner read, projection, shaping, or encoding; only a
        // real source-generation change returns to the projection path.
        pollfd peer{client_fd, 0, 0};
        int peer_state = -1;
        do {
          peer_state = ::poll(&peer, 1, 0);
        } while (peer_state < 0 && errno == EINTR &&
                 !stop_token.stop_requested());
        if (peer_state < 0 ||
            (peer.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
          throw core::TypedError(HostGuardFailed());
        }
        if ((peer.revents & POLLIN) != 0) {
          char byte{};
          const auto count =
              ::recv(client_fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
          if (count == 0) {
            throw core::TypedError(HostGuardFailed());
          }
        }
      }
    }
    throw core::TypedError(HostGuardFailed());
  }

ExecutionCommandSurface::StopReader::StopReader() {
  decoder.prepare();
  storage.prepare(kMaximumIdentityBytes, core::UrgentProgramSelection::Reader::kOrdinary);
  typed_values::PrepareStopAccepted(storage.accepted.stop, kNativeMaximumLiveStopParticipants);
}

ExecutionCommandSurface::StopReader &ExecutionCommandSurface::ThreadStopReader() {
  // Warm on the ordinary and L1 readers before serving. Only the ordinary
  // socket can submit a selection here. Engine selections use the urgent link.
  thread_local StopReader reader;
  return reader;
}

void ExecutionCommandSurface::SubmitStop(const Command &command,
                                         core::ResourceAddressedExecutionKernel &addressed_kernel,
                                         core::UrgentProgramSelection &storage) {
    auto &accepted = storage.accepted;
    // A Stop is never refused (stop state model §3.1 G2): every form returns
    // its accepted event; an invalid request is widened and says so.
    switch (command.kind) {
    case CommandKind::kStopProgramSelection:
      Require(command.program_selection.has_value(),
              "execution Stop accepts one complete Stop command");
      return addressed_kernel.stop_program_selection_into(*command.program_selection, command.selection_groups,
                                                          storage);
    case CommandKind::kStop:
      if (command.stop_view) return addressed_kernel.stop_into(*command.stop_view, accepted.stop);
      Require(command.stop.has_value(), "execution Stop accepts one complete Stop command");
      return addressed_kernel.stop_into(*command.stop, accepted.stop);
    case CommandKind::kStopProgramRun:
      Require(command.program_run_end.has_value(), "execution Stop accepts one complete Stop command");
      return addressed_kernel.end_program_run_into(*command.program_run_end, accepted.stop);
    case CommandKind::kStopAll:
    case CommandKind::kHalt:
    case CommandKind::kCellStop:
      Require(command.cell_wide_stop.has_value(), "execution Stop accepts one complete Stop command");
      if (command.kind == CommandKind::kStopAll) return addressed_kernel.stop_all_into(*command.cell_wide_stop, accepted.stop);
      if (command.kind == CommandKind::kHalt) return addressed_kernel.halt_into(*command.cell_wide_stop, accepted.stop);
      return addressed_kernel.cell_stop_into(*command.cell_wide_stop, accepted.stop);
    case CommandKind::kRecognizedStop:
      Require(command.recognized_stop.has_value(), "execution Stop accepts one complete Stop command");
      return addressed_kernel.recognized_stop_into(*command.recognized_stop, accepted.stop);
    default:
      throw core::TypedError(HostGuardFailed());
    }
  }

[[nodiscard]] ReplyOutcome
  ExecutionCommandSurface::ExecuteStop(const Command &command,
              core::ResourceAddressedExecutionKernel &addressed_kernel, flatbuffers::FlatBufferBuilder &fbb) {
    auto &storage = ThreadStopReader().storage;
    SubmitStop(command, addressed_kernel, storage);
    const auto &accepted = storage.accepted;
    if (command.kind == CommandKind::kStopProgramSelection)
      return Ok(link::Reply::stop_program_selection,
                link::CreateStopProgramSelectionReply(
                    fbb, typed_values::WriteProgramSelectionAccepted(fbb, accepted,
                                                                     command.selection_groups)));
    const auto stop = typed_values::WriteStopAccepted(fbb, accepted.stop);
    switch (command.kind) {
    case CommandKind::kStop: return Ok(link::Reply::stop, link::CreateStopReply(fbb, stop));
    case CommandKind::kStopProgramRun:
      return Ok(link::Reply::stop_program_run, link::CreateStopProgramRunReply(fbb, stop));
    case CommandKind::kStopAll: return Ok(link::Reply::stop_all, link::CreateStopAllReply(fbb, stop));
    case CommandKind::kHalt: return Ok(link::Reply::halt, link::CreateHaltReply(fbb, stop));
    case CommandKind::kCellStop: return Ok(link::Reply::cell_stop, link::CreateCellStopReply(fbb, stop));
    default: return Ok(link::Reply::recognized_stop, link::CreateRecognizedStopReply(fbb, stop));
    }
  }

[[nodiscard]] ReplyOutcome
  ExecutionCommandSurface::ReadStop(const Command &command,
           core::ResourceAddressedExecutionKernel &addressed_kernel, flatbuffers::FlatBufferBuilder &fbb,
           bool &hold) const {
    const auto status = addressed_kernel.read_stop(*command.stop_event_id);
    if (!status.ok())
      return Refuse(status.error());
    // OD-499 (48): a held read whose Stop is still in the known state waits
    // for its change; any other is answered now.
    hold = command.stop_known_complete.has_value() && *command.stop_known_complete == status.value().complete;
    if (hold) return {};
    return Ok(link::Reply::read_stop,
              link::CreateReadStopReply(fbb, typed_values::WriteStopEventStatus(fbb, status.value())));
  }

bool ExecutionCommandSurface::HoldStopRead(FileDescriptor &client, const core::StopEventId event_id,
                                           const bool known_complete) {
    {
      std::lock_guard lock(held_stop_reads_.mutex);
      if (held_stop_reads_.count.load(std::memory_order_relaxed) >= kObservationLaneClientCapacity) return false;
      // Reserved to the capacity at construction: no growth (C3).
      held_stop_reads_.handed.push_back(HeldStopRead{std::move(client), event_id, known_complete});
      held_stop_reads_.count.fetch_add(1U, std::memory_order_relaxed);
    }
    WakeHeldStopReads();
    return true;
  }

void ExecutionCommandSurface::WakeHeldStopReads() noexcept {
    const std::uint64_t one = 1U;
    // A full counter (EAGAIN) is already a pending wake.
    [[maybe_unused]] const auto written = ::write(held_stop_reads_.wake.get(), &one, sizeof(one));
  }

void ExecutionCommandSurface::RunStopChangeWaiter(const std::stop_token stop_token) noexcept {
    try {
      auto &signal = core::execution_event_change_signal();
      auto seen = signal.Generation();
      while (!stop_token.stop_requested()) {
        seen = signal.WaitAfter(seen, stop_token);
        if (held_stop_reads_.count.load(std::memory_order_relaxed) != 0U) WakeHeldStopReads();
      }
    } catch (...) {
      // Only the signal's own mutex can throw (std::system_error); the held
      // reads' thread then still ends each read with its connection.
    }
  }

void ExecutionCommandSurface::RunHeldStopReads(const std::stop_token stop_token) noexcept {
    const std::stop_callback wake_on_stop(stop_token, [this] { WakeHeldStopReads(); });
    // Owned by this thread only; sized once (C3).
    std::vector<HeldStopRead> held;
    held.reserve(kObservationLaneClientCapacity);
    std::vector<pollfd> descriptors;
    descriptors.reserve(kObservationLaneClientCapacity + 1U);
    const auto drop = [&](const std::size_t index) {
      held[index] = std::move(held.back());
      held.pop_back();
      held_stop_reads_.count.fetch_sub(1U, std::memory_order_relaxed);
    };
    while (!stop_token.stop_requested()) {
      {
        std::lock_guard lock(held_stop_reads_.mutex);
        for (auto &read : held_stop_reads_.handed) held.push_back(std::move(read));
        held_stop_reads_.handed.clear();
      }
      // Each wake reads every held Stop again (at most the capacity's short
      // Kernel reads, memory only): a hand-over, a change or a closed client.
      for (std::size_t index = held.size(); index-- > 0U;) {
        auto &read = held[index];
        auto &fbb = ReplyBuilder();
        ReplyOutcome response;
        try {
          const auto status = StableKernel().read_stop(read.event_id);
          if (status.ok() && status.value().complete == read.known_complete) continue;
          response = status.ok()
                         ? Ok(link::Reply::read_stop,
                              link::CreateReadStopReply(fbb, typed_values::WriteStopEventStatus(fbb, status.value())))
                         : Refuse(status.error());
        } catch (const std::exception &error) {
          fbb.Clear();
          const auto failure = ExecutionCommandExceptionError(error);
          response = RefuseKernel(failure);
        }
        static_cast<void>(SendResponse(read.client.get(), fbb, response, std::nullopt));
        drop(index);
      }
      descriptors.clear();
      descriptors.push_back({held_stop_reads_.wake.get(), POLLIN, 0});
      for (const auto &read : held) descriptors.push_back({read.client.get(), POLLIN, 0});
      int ready = -1;
      do {
        ready = ::poll(descriptors.data(), static_cast<nfds_t>(descriptors.size()), -1);
      } while (ready < 0 && errno == EINTR && !stop_token.stop_requested());
      if (ready < 0) break;
      std::uint64_t ignored{};
      // Clears the wake counter; nothing pending (EAGAIN) is the same.
      [[maybe_unused]] const auto drained = ::read(held_stop_reads_.wake.get(), &ignored, sizeof(ignored));
      // A held connection carries one request: anything it sends after it,
      // or its close, ends the read unanswered.
      for (std::size_t index = held.size(); index-- > 0U;)
        if (descriptors[1U + index].revents != 0) drop(index);
    }
    // The host stops: every held read ends with its connection.
    std::lock_guard lock(held_stop_reads_.mutex);
    held_stop_reads_.handed.clear();
    held.clear();
    held_stop_reads_.count.store(0U, std::memory_order_relaxed);
  }

typed_values::ComponentModelFacts ExecutionCommandSurface::ReadComponentModel(
    core::ResourceAddressedExecutionKernel &addressed_kernel, const ComponentModelRead read) const {
  const bool control = read == ComponentModelRead::kControl;
  typed_values::ComponentModelFacts facts;
  facts.control = control;
  auto &components = facts.component_states;
  if (composition_access_.component_runtime) {
    // F2: a component whose last Stop ended uncontained is published with
    // activity unknown and the `stop_unconfirmed` reason until its controller
    // reports idle (the Kernel clears the mark; the latch already counts it).
    const auto unconfirmed = addressed_kernel.stop_unconfirmed_components();
    for (auto state : composition_access_.component_runtime->Read().states) {
      if (std::any_of(unconfirmed.begin(), unconfirmed.end(), [&](const auto &id) {
            return id.value() == state.component_id;
          })) {
        state.activity = core::ComponentActivity::kUnknown;
        state.reason = core::ComponentStateReason{std::string(core::kStopUnconfirmedReason)};
      }
      components.push_back(std::move(state));
    }
  }
  // Signals need the selected product. The control read is served on the
  // component socket, so it never waits for an Apply holding the
  // composition: while one does, no sample is reported (an Apply refuses a
  // running cell). The state read waits, as its callers already do.
  auto &samples = facts.signal_samples;
  auto &required = facts.required_signal_ids;
  // The Program's motion components: a rule hold blocks Execute/Resume only
  // when its scope meets them.
  auto &program_motion = facts.program_motion_component_ids;
  std::shared_lock composition_lock(composition_access_.mutex, std::defer_lock);
  if (control)
    static_cast<void>(composition_lock.try_lock());
  else
    composition_lock.lock();
  if (composition_lock.owns_lock()) {
    if (auto *product = composition_access_.product();
        product != nullptr && product->io_signal_service && product->bundle) {
      // System signals included: a Program may require one (carried_object_lost).
      const auto catalog =
          deployment::ResolveCompiledIoSignalCatalog(product->bundle->value().cell_graph);
      Require(catalog.ok(), "the Applied I/O signal catalog cannot be read");
      const auto add_sample = [&](const core::IoSignalId &signal_id) {
        const auto observed = product->io_signal_service->ReadSignal(signal_id);
        if (!observed.ok()) return;  // withdrawn: the sample is missing
        const auto &descriptor = observed.value().descriptor;
        samples.push_back(typed_values::SignalSampleRow{core::ToSignalSample(observed.value()),
                                                        descriptor.direction == core::IoSignalDirection::kOutput,
                                                        descriptor.controller_owned});
      };
      for (const auto &row : catalog.value()) {
        add_sample(row.descriptor.signal_id);
        // The core-held `<output>.changed_outside` signal.
        if (core::HoldsChangedOutside(row.descriptor))
          add_sample(core::ChangedOutsideSignalId(row.descriptor.signal_id));
      }
      if (product->program_binding) {
        const auto &binding = product->program_binding->value();
        for (const auto &target : binding.target_bindings)
          if (target.robot_tcps)
            program_motion.emplace_back(target.target.component_id.value());
        for (const auto &signal : binding.signal_bindings)
          if (signal.direction == core::IoSignalDirection::kInput)
            required.emplace_back(SignalIdText(
                core::IoSignalId{signal.reference.component_id, signal.reference.signal_name}));
      }
    }
  }
  facts.cell_latch = addressed_kernel.get_cell_latch();
  facts.rule_holds = addressed_kernel.ReadRuleHolds();
  // Kernel blocks of no component (internal fault, lost Manager).
  facts.execution_blocks = addressed_kernel.ReadExecutionBlocks();
  return facts;
}

typed_values::RuntimeFaultFacts ExecutionCommandSurface::ReadRuntimeFaults(
    const core::ResourceAddressedExecutionKernel &owner) {
  return {owner.get_operation_journal_write_fault(), owner.get_program_runner_loss(), owner.get_internal_fault(),
          owner.application_start_id()};
}

ReplyOutcome ExecutionCommandSurface::ReadComponentModelResponse(
    core::ResourceAddressedExecutionKernel &addressed_kernel, flatbuffers::FlatBufferBuilder &fbb) const {
  const auto facts = ReadComponentModel(addressed_kernel, ComponentModelRead::kControl);
  // Run readiness's manual-operation fact (as `control_state` derives its
  // rows' `resident`), so the run-start read needs no ordinary-lane read.
  // Only this reply reads it (audit R5): from the targets the installed
  // composition published and the stable Kernel. It is independent of the
  // composition mutex, so an Apply holding it neither delays nor changes the
  // fact; it is not lock-free (the published targets' atomic and the
  // Kernel's read take their own short locks).
  const bool manual_operation_resident =
      ManualOperationResident(composition_access_.direct_control_targets, addressed_kernel);
  const auto model = typed_values::WriteComponentModel(fbb, facts);
  return Ok(link::Reply::read_component_model,
            link::CreateReadComponentModelReply(fbb, model.cell_latch, model.component_states, model.rule_holds,
                                                model.execution_blocks, model.required_signal_ids,
                                                model.program_motion_component_ids, model.signal_samples,
                                                manual_operation_resident,
                                                addressed_kernel.GetAuthoringAdmission().authoring_allowed));
}

namespace {
std::string RecoverySnapshotId(const ExecutionProduct &product,
                               const std::string &start_id_text,
                               const std::string &component_id,
                               const Composition *composition) {
  CanonicalValue::Array processes;
  const auto add = [&](const Composition &view) {
    if (!view.controller_process) return;
    processes.emplace_back(CanonicalValue::Object{
        {"component_id", CanonicalValue(view.controllable_component_id.value())},
        {"pid", CanonicalValue(static_cast<double>(view.controller_process->pid()))},
        {"started", CanonicalValue(std::to_string(
            view.controller_process->started_at().time_since_epoch().count()))}});
  };
  if (composition) {
    add(*composition);
    for (const auto &peer : composition->participant_compositions)
      if (peer) add(*peer);
  }
  const CanonicalValue identity(CanonicalValue::Object{
      {"application_start_id", CanonicalValue(start_id_text)},
      {"component_id", CanonicalValue(component_id)},
      {"publication_generation", CanonicalValue(std::to_string(product.publication_generation.value()))},
      {"retained_bundle_id", CanonicalValue(product.bundle->retained_bundle_id().value())},
      {"controller_processes", CanonicalValue(std::move(processes))}});
  return content_identity::sha256_digest(content_identity::canonical_json(identity));
}
} // namespace

ReplyOutcome ExecutionCommandSurface::ComponentRecoveryPreflightResponse(
    const Command &command, flatbuffers::FlatBufferBuilder &fbb) const {
  Require(command.component_id.has_value(), "component recovery preflight has no component");
  if (!composition_access_.component_runtime)
    return RefuseKernel(ComponentNotFound(*command.component_id));
  std::shared_lock composition_lock(composition_access_.mutex, std::try_to_lock);
  if (!composition_lock.owns_lock())
    return RefuseKernel(core::MakeError("component_action_in_progress",
                                        core::ErrorReason::composition_changing));
  const auto *product = composition_access_.product();
  if (!product || !product->bundle)
    return RefuseKernel(core::MakeError("component_action_in_progress",
                                        core::ErrorReason::composition_unavailable));
  const auto raw = composition_access_.component_runtime->RecoveryPreflight(*command.component_id);
  if (!raw.ok()) return RefuseKernel(raw.error());
  using typed_values::EnumOf;
  const auto optional_text = [&fbb](const std::optional<std::string> &text) {
    return text ? fbb.CreateString(*text) : flatbuffers::Offset<flatbuffers::String>();
  };
  const auto component = [&](const core::ComponentState &state) {
    const auto component_id = fbb.CreateString(state.component_id);
    const auto owner_id = optional_text(state.owner_id);
    const auto stop = state.stop ? typed_values::WriteComponentStop(fbb, *state.stop)
                                 : flatbuffers::Offset<link::ComponentStop>();
    flatbuffers::Offset<link::RecoveryCause> cause;
    if (state.fault) {
      const auto &fault = *state.fault;
      const auto concerns = fbb.CreateVectorOfStrings(fault.concerns);
      const auto vendor_code = optional_text(fault.vendor_code);
      const auto external_text = fault.external_text
                                     ? link::ExternalText::Pack(fbb, &*fault.external_text)
                                     : flatbuffers::Offset<link::ExternalText>();
      cause = link::CreateRecoveryCause(
          fbb, EnumOf<link::RecoveryCauseCode>("RecoveryCauseCode", core::to_string(fault.code)),
          fault.clearable,
          EnumOf<link::FaultOperatorAction>("FaultOperatorAction", core::to_string(fault.operator_action)),
          concerns, vendor_code, external_text);
    } else if (state.stop) {
      const auto &stop_state = *state.stop;
      const auto concerns = fbb.CreateVectorOfStrings(std::vector<std::string>{});
      const auto vendor_code = optional_text(stop_state.vendor_code);
      const auto external_text = stop_state.external_text
                                     ? link::ExternalText::Pack(fbb, &*stop_state.external_text)
                                     : flatbuffers::Offset<link::ExternalText>();
      cause = link::CreateRecoveryCause(
          fbb, EnumOf<link::RecoveryCauseCode>("RecoveryCauseCode", core::to_string(stop_state.code)), true,
          link::FaultOperatorAction::recover, concerns, vendor_code, external_text);
    }
    return link::CreateRecoveryComponent(
        fbb, component_id, owner_id, stop,
        EnumOf<link::RecoveryEligibility>("RecoveryEligibility", core::RecoveryFact(state).eligibility), cause);
  };
  std::array<flatbuffers::Offset<link::RecoveryComponent>, 2U> rows{};
  std::size_t count = 0U;
  if (raw.value().owner) rows[count++] = component(*raw.value().owner);
  rows[count++] = component(raw.value().member);
  const auto components = fbb.CreateVector(rows.data(), count);
  const auto snapshot_id = fbb.CreateString(RecoverySnapshotId(*product, start_id_text_, *command.component_id,
                                                               composition_access_.current));
  const auto preflight = link::CreateRecoveryPreflight(fbb, snapshot_id, components);
  return Ok(link::Reply::component_recovery_preflight,
            link::CreateComponentRecoveryPreflightReply(fbb, preflight));
}

ReplyOutcome ExecutionCommandSurface::ComponentActionResponse(const Command &command,
                                                              flatbuffers::FlatBufferBuilder &fbb) const {
  Require(command.component_id.has_value() && command.component_action.has_value(),
          "component action command has no component or action");
  if (!composition_access_.component_runtime)
    return RefuseKernel(ComponentNotFound(*command.component_id));
  const auto accepted = [&]() -> core::Result<core::ComponentActionInProgress> {
    if (command.recovery_preflight) {
      const auto component_id = *command.component_id;
      const auto epoch = start_id_text_;
      auto *const access = &composition_access_;
      struct ConfirmedSnapshot {
        std::string expected;
        std::string publication;
        std::string bundle;
      };
      auto snapshot = std::make_shared<ConfirmedSnapshot>();
      snapshot->expected = command.recovery_preflight->snapshot_id;
      {
        std::shared_lock lock(access->mutex, std::try_to_lock);
        const auto *product = lock.owns_lock() ? access->product() : nullptr;
        if (!product || !product->bundle ||
            RecoverySnapshotId(*product, epoch, component_id, access->current) != snapshot->expected)
          return core::Result<core::ComponentActionInProgress>::Err(
              core::MakeError("stale_generation", core::ErrorReason::configuration_changed));
        snapshot->publication = std::to_string(product->publication_generation.value());
        snapshot->bundle = product->bundle->retained_bundle_id().value();
      }
      auto current = [access, snapshot, component_id, epoch] {
        std::shared_lock lock(access->mutex, std::try_to_lock);
        if (!lock.owns_lock()) return false;
        const auto *product = access->product();
        return product && product->bundle &&
               RecoverySnapshotId(*product, epoch, component_id, access->current) == snapshot->expected;
      };
      auto owner_recovered = [access, snapshot, component_id, epoch] {
        std::shared_lock lock(access->mutex, std::try_to_lock);
        if (!lock.owns_lock()) return false;
        const auto *product = access->product();
        if (!product || !product->bundle ||
            std::to_string(product->publication_generation.value()) != snapshot->publication ||
            product->bundle->retained_bundle_id().value() != snapshot->bundle)
          return false;
        snapshot->expected = RecoverySnapshotId(*product, epoch, component_id, access->current);
        return true;
      };
      return composition_access_.component_runtime->SubmitRecoveryEnable(
          component_id, command.recovery_preflight->confirmed, std::move(current),
          std::move(owner_recovered));
    }
    return composition_access_.component_runtime->Submit(*command.component_id, *command.component_action);
  }();
  if (!accepted.ok())
    return RefuseKernel(accepted.error());
  const auto component_id = fbb.CreateString(*command.component_id);
  const auto action = link::CreateComponentActionAccepted(
      fbb, typed_values::EnumOf<link::ComponentAction>("ComponentAction", core::to_string(accepted.value().action)),
      component_id, static_cast<std::uint64_t>(accepted.value().started_at_ns));
  return Ok(link::Reply::component_action, link::CreateComponentActionReply(fbb, action));
}

ReplyOutcome ExecutionCommandSurface::SetRuntimeScaleControlResponse(
    const Command &command, core::ResourceAddressedExecutionKernel &addressed_kernel,
    flatbuffers::FlatBufferBuilder &fbb) const {
  Require(command.runtime_scale_control.has_value(), "speed change command has no request");
  // OD-414: no motion runs during an Apply; the change is refused at once,
  // never queued behind the composition lock the Apply holds.
  if (composition_access_.apply_in_progress.load(std::memory_order_acquire))
    return RefuseKernel(core::MakeError("apply_in_progress"));
  if (!composition_access_.physical_cell.load(std::memory_order_acquire))
    return OwnerNotReadyResponse(command);
  if (!manager_liveness_admission_.Allows(
          component_manager::detail::ManagerLivenessCommandClass::kEffectful))
    return RefuseKernel(core::MakeError("manager_liveness_not_current"));
  // The Kernel records the setting (latest value wins, OD-72) and applies it
  // to the current participants; a motion started later is seeded with it.
  const auto result = addressed_kernel.set_runtime_scale_control(*command.runtime_scale_control);
  if (!result.ok())
    return Refuse(result.error());
  const auto accepted = typed_values::WriteRuntimeScaleControlAccepted(fbb, result.value());
  return Ok(link::Reply::set_runtime_scale_control, link::CreateSetRuntimeScaleControlReply(fbb, accepted));
}

ReplyOutcome ExecutionCommandSurface::WriteOutputs(
    const std::vector<core::IoSignalId> &signals, const bool manual,
    core::ResourceAddressedExecutionKernel &addressed_kernel,
    const std::function<SetOutputResult(IIoOutputWriter &, std::stop_token)> &write, const link::Reply type,
    flatbuffers::FlatBufferBuilder &fbb) const {
  const auto &component_id = signals.front().controllable_component_id.value();
  const auto target = composition_access_.component_runtime
                          ? composition_access_.component_runtime->AdapterForEffect(component_id)
                          : HostComponentRuntime::EffectAdapter{};
  const auto &adapter = target.adapter;
  if (!adapter) return RefuseKernel(ComponentNotFound(component_id));
  std::optional<ExecutionCompositionAccess::TransportAdmission> transport_admission;
  if (target.uses_shared_transport) {
    auto acquired = composition_access_.TryTransportEffect();
    if (!acquired) {
      link::ErrorDetailsComponentActionT details;
      details.component_id = component_id;
      details.effect = "none";
      return RefuseKernel(core::MakeError("component_action_in_progress",
                                          core::ErrorReason::transport_recovery_in_progress,
                                          std::move(details)));
    }
    transport_admission.emplace(std::move(*acquired));
  }
#if defined(MANYFORGE_ROS2_CONTROL_EXECUTION_HOST)
  if (target.uses_adapter_transport && composition_access_.adapter_output_fault) {
    if (const auto fault = composition_access_.adapter_output_fault(component_id))
      return RefuseKernel(*fault);
  }
  if (const auto *driver = dynamic_cast<const IoProviderDriverRecord *>(adapter.get())) {
    const auto owner = driver->RosOwner();
    if (owner && owner->executor_failure_started())
      return RefuseKernel(owner->executor_failure_error(component_id));
    if (composition_access_.transport_output_fault) {
      if (const auto fault = composition_access_.transport_output_fault(component_id, owner))
        return RefuseKernel(*fault);
    }
  }
#endif
  // Every output is admitted before anything is written (E4: all or nothing).
  for (const auto &signal : signals) {
    const auto admitted = addressed_kernel.admit_output_write(signal, manual);
    if (!admitted.ok())
      return RefuseKernel(admitted.error());
  }
  const auto capabilities = adapter->capabilities();
  auto *const writer = dynamic_cast<IIoOutputWriter *>(adapter.get());
  if (writer == nullptr ||
      std::find(capabilities.begin(), capabilities.end(), core::Capability::kIoManualWrite) ==
          capabilities.end()) {
    link::ErrorDetailsComponentActionT details;
    details.component_id = component_id;
    details.signal_name = signals.front().name;
    return RefuseKernel(core::MakeError("component_action_unsupported", std::move(details)));
  }
  // OD-330 (a): the write carries the token of the component's Stop epoch
  // taken with its adapter (`AdapterForEffect`); a write already sent
  // completes with its real result.
  const auto written = write(*writer, target.stop);
  // The write's anomalies are counted by now: the Program's key reads the
  // raised counter before this write's result (the engine publisher keeps
  // hand-offs in call order).
  PushIoAnomalyCounters(component_id);
  std::array<link::IoOutputWriteDetail, 2> details;
  std::size_t count = 0U;
  if (HasDetail(written.detail, IoWriteDetail::kSuperseded))
    details[count++] = link::IoOutputWriteDetail::superseded;
  if (HasDetail(written.detail, IoWriteDetail::kEffectNotObserved))
    details[count++] = link::IoOutputWriteDetail::effect_not_observed;
  const auto result = typed_values::WriteIoOutputWriteResult(fbb, written.outcome, written.error,
                                                            {details.data(), count});
  if (type == link::Reply::set_io_outputs)
    return Ok(type, link::CreateSetIoOutputsReply(fbb, result));
  return Ok(type, link::CreateSetIoOutputReply(fbb, result));
}

ReplyOutcome ExecutionCommandSurface::SetIoOutputResponse(
    const Command &command, core::ResourceAddressedExecutionKernel &addressed_kernel,
    flatbuffers::FlatBufferBuilder &fbb) const {
  Require(command.io_output_signal.has_value(), "set I/O output command has no signal");
  const auto &signal = *command.io_output_signal;
  return WriteOutputs({signal}, command.io_output_manual, addressed_kernel,
                      [&](IIoOutputWriter &writer, const std::stop_token stop) {
                        return writer.SetOutput(signal.name, command.io_output_value, stop,
                                                command.io_write_options);
                      },
                      link::Reply::set_io_output, fbb);
}

// OD-432: several outputs of one component in one device command.
ReplyOutcome ExecutionCommandSurface::SetIoOutputsResponse(
    const Command &command, core::ResourceAddressedExecutionKernel &addressed_kernel,
    flatbuffers::FlatBufferBuilder &fbb) const {
  Require(!command.io_outputs.empty(), "set I/O outputs command has no output");
  std::vector<core::IoSignalId> signals;
  std::vector<OutputWrite> writes;
  signals.reserve(command.io_outputs.size());
  writes.reserve(command.io_outputs.size());
  for (const auto &[signal, value] : command.io_outputs) {
    signals.push_back(signal);
    writes.push_back(OutputWrite{signal.name, value});
  }
  return WriteOutputs(signals, command.io_output_manual, addressed_kernel,
                      [&](IIoOutputWriter &writer, const std::stop_token stop) {
                        return writer.SetOutputs(writes, stop, command.io_write_options);
                      },
                      link::Reply::set_io_outputs, fbb);
}

[[nodiscard]] ReplyOutcome
ExecutionCommandSurface::ResetRobotPositionCapabilityResponse(
    Composition &composition, const core::ProjectionRevisionDTO &projection,
    flatbuffers::FlatBufferBuilder &fbb) const {
  auto capability = composition_access_.reset_robot_position_capability
      ? composition_access_.reset_robot_position_capability(composition)
      : core::Result<ProgramResetPositionCapability>::Ok(ProgramResetPositionCapability{
            false, "The active Deployment has no qualified simulator position-reset capability"});
  if (!capability.ok())
    return RefuseKernel(capability.error());
  const auto &value = capability.value();
  Require(value.available == !value.reason.has_value(),
          "Reset position capability has an inconsistent reason");
  const auto identity = WriteIdentity(composition, projection, fbb);
  const auto reason = value.reason ? fbb.CreateString(*value.reason) : flatbuffers::Offset<flatbuffers::String>();
  const auto reset = link::CreateResetRobotPositionCapability(fbb, value.available, reason);
  return Ok(link::Reply::reset_robot_position_capability,
            link::CreateResetRobotPositionCapabilityReply(fbb, identity, reset));
}

ReplyOutcome ExecutionCommandSurface::ResetEffectResponse(const Command &command,
                                                          std::shared_lock<CompositionMutex> &composition_lock,
                                                          const std::stop_token stop_token,
                                                          flatbuffers::FlatBufferBuilder &fbb) {
  auto &composition = *composition_access_.current;
  const auto generation = composition.publication_generation;
  const bool position = command.kind == CommandKind::kResetRobotPosition;
  std::function<core::Result<void>()> effect;
  if (position) {
    if (!composition_access_.reset_robot_position) {
      link::ErrorDetailsProgramRunT details;
      details.effect_disposition = "known_no_effect";
      return RefuseKernel(core::MakeError("program_cycle_reset_position_unavailable",
                                          core::ErrorReason::capability_unavailable, std::move(details)));
    }
    auto admitted = composition_access_.reset_robot_position(composition, *command.reset_robot_position);
    if (!admitted.ok())
      return RefuseKernel(admitted.error());
    effect = [&, run = std::move(admitted.value())] { return run(stop_token); };
  } else {
    if (!manager_liveness_admission_.Allows(component_manager::detail::ManagerLivenessCommandClass::kEffectful))
      return RefuseKernel(core::MakeError("manager_liveness_not_current"));
    auto admitted = AdmittedActiveTcpReset::Admit(composition, composition_access_);
    if (!admitted.ok())
      return RefuseKernel(admitted.error());
    effect = [reset = std::move(admitted.value())] { return reset.Run(); };
  }
  // The effect waits on ROS: an Apply never waits behind it (OD-523).
  composition_lock.unlock();
  const auto result = effect();
  composition_lock.lock();
  if (!result.ok()) return RefuseKernel(result.error());
  if (composition_access_.current == nullptr || composition_access_.current->publication_generation != generation) {
    link::ErrorDetailsProgramRunT details;
    details.effect_disposition = "unknown";
    if (position)
      return RefuseKernel(core::MakeError("program_reset_position_unavailable",
                                          core::ErrorReason::reset_position_deployment_changed,
                                          std::move(details)));
    return RefuseKernel(core::MakeError("active_bundle_publication_not_current", std::move(details)));
  }
  if (position) return Ok(link::Reply::reset_robot_position, link::CreateResetRobotPositionReply(fbb));
  return ActiveTcpResponse(composition_access_.current, link::Reply::reset_active_tcp, fbb);
}

ReplyOutcome ExecutionCommandSurface::EventsResponse(const Command &command,
                                                    flatbuffers::FlatBufferBuilder &fbb) const {
  bool execution_owner_ready;
  {
    // Reuse the existing composition-selection authority, only long enough
    // to copy readiness. Journal I/O and fault reads never hold this lock.
    std::shared_lock composition_lock(composition_access_.mutex);
    execution_owner_ready = composition_access_.product() != nullptr;
  }
  auto &owner = StableKernel();
  // Copy owner facts before any journal I/O. The stable owner and journal
  // outlive product composition; a failed page cannot erase these facts.
  const CarriedObjectLossFacts losses;
  const auto faults = ReadRuntimeFaults(owner);
  // Kernel memory Stop facts (K18), the same members as the stream state.
  const auto stop_facts = owner.get_stop_stream_facts();
  const auto model = ReadComponentModel(owner, ComponentModelRead::kState);
  // Read inside the page's try; a failure keeps what was read.
  std::optional<std::optional<core::IoRuleStateProjectionDTO>> rules;
  bool active_tcp_read = false;
  struct Facts {
    flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::CarriedObjectLastLoss>>> last_losses;
    flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::CarriedObjectLostSignal>>> lost_signals;
    flatbuffers::Offset<link::RuntimeFaults> runtime_faults;
    flatbuffers::Offset<link::ProgramRunHold> program_run_hold;
    typed_values::ComponentModelOffsets model;
  };
  const auto write_facts = [&] {
    Facts facts;
    facts.last_losses = WriteCarriedObjectLastLosses(fbb, losses);
    facts.lost_signals = WriteCarriedObjectLostSignals(fbb, losses);
    facts.runtime_faults = typed_values::WriteRuntimeFaults(fbb, faults);
    if (stop_facts.program_run_hold)
      facts.program_run_hold = typed_values::WriteProgramRunHold(fbb, *stop_facts.program_run_hold);
    facts.model = typed_values::WriteComponentModel(fbb, model);
    return facts;
  };
  const auto write_active_tcp = [&] {
    std::shared_lock composition_lock(composition_access_.mutex);
    return WriteActiveTcpRobots(composition_access_.current, fbb);
  };
  const auto failure = [&](core::ErrorDTO error) -> ReplyOutcome {
    // The facts read before the failure, written anew: a failed write may
    // have left the builder mid-table.
    fbb.Clear();
    const auto facts = write_facts();
    typed_values::InterruptRuleOffsets rule_offsets;
    if (rules)
      rule_offsets = typed_values::WriteInterruptRuleFields(fbb, *rules);
    const auto active_tcp = active_tcp_read ? write_active_tcp()
                                            : decltype(write_active_tcp())();
    link::EventsRefusalFactsBuilder builder(fbb);
    if (!active_tcp.IsNull())
      builder.add_active_tcp_baseline(active_tcp);
    builder.add_carried_object_last_losses(facts.last_losses);
    builder.add_carried_object_lost_signals(facts.lost_signals);
    builder.add_cell_latch(facts.model.cell_latch);
    builder.add_component_states(facts.model.component_states);
    builder.add_execution_blocks(facts.model.execution_blocks);
    builder.add_execution_owner_ready(execution_owner_ready);
    if (!rule_offsets.catalog.IsNull())
      builder.add_interrupt_rule_catalog(rule_offsets.catalog);
    if (!rule_offsets.baseline.IsNull())
      builder.add_interrupt_rule_state_baseline(rule_offsets.baseline);
    if (stop_facts.last_stop_event_id)
      builder.add_last_stop_event_id(stop_facts.last_stop_event_id->value());
    if (!facts.program_run_hold.IsNull())
      builder.add_program_run_hold(facts.program_run_hold);
    builder.add_rule_holds(facts.model.rule_holds);
    builder.add_runtime_faults(facts.runtime_faults);
    builder.add_signal_samples(facts.model.signal_samples);
    builder.add_stop_progress_sequence(stop_facts.stop_progress_sequence);
    ReplyRefusal refusal;
    refusal.error = std::move(error);
    refusal.events_facts = builder.Finish();
    return refusal;
  };
  try {
    // One same-lock owner read supplies catalog identity AND pending/ready
    // baseline. Keep both independent of page I/O and projection progress.
    // Its checks run before it writes: a refused projection is not kept.
    auto projection = owner.ReadInterruptRuleStateBaseline();
    const auto rule_offsets = typed_values::WriteInterruptRuleFields(fbb, projection);
    rules = std::move(projection);
    // Active TCP: read before the page, so no row of it is newer.
    const auto active_tcp = write_active_tcp();
    active_tcp_read = true;
    auto *const journal = composition_access_.operation_journal.load();
    Require(journal != nullptr,
            "operational events have no stable cell journal owner");
    const auto page =
        journal->ReadOperationalEvents(command.after_sequence, command.event_limit);
    if (!page.ok()) return failure(page.error());
    const auto admission = owner.GetAuthoringAdmission();
    const auto event_page = typed_values::WriteOperationEventPage(fbb, page.value());
    // Progress remains presentation-only on this same existing read.
    const auto progress_rows = OperationProgressRows(owner);
    const auto progress = typed_values::WriteOperationProgress(fbb, progress_rows);
    const auto facts = write_facts();
    link::EventsReplyBuilder builder(fbb);
    builder.add_active_tcp_baseline(active_tcp);
    builder.add_admission_generation(admission.admission_generation.value());
    builder.add_carried_object_last_losses(facts.last_losses);
    builder.add_carried_object_lost_signals(facts.lost_signals);
    builder.add_cell_latch(facts.model.cell_latch);
    builder.add_component_states(facts.model.component_states);
    builder.add_event_page(event_page);
    builder.add_execution_blocks(facts.model.execution_blocks);
    builder.add_execution_owner_ready(execution_owner_ready);
    if (!rule_offsets.catalog.IsNull())
      builder.add_interrupt_rule_catalog(rule_offsets.catalog);
    if (!rule_offsets.baseline.IsNull())
      builder.add_interrupt_rule_state_baseline(rule_offsets.baseline);
    if (stop_facts.last_stop_event_id)
      builder.add_last_stop_event_id(stop_facts.last_stop_event_id->value());
    builder.add_operation_progress(progress);
    if (!facts.program_run_hold.IsNull())
      builder.add_program_run_hold(facts.program_run_hold);
    builder.add_rule_holds(facts.model.rule_holds);
    builder.add_runtime_faults(facts.runtime_faults);
    builder.add_signal_samples(facts.model.signal_samples);
    builder.add_stop_progress_sequence(stop_facts.stop_progress_sequence);
    return Ok(link::Reply::events, builder.Finish());
  } catch (const std::exception &error) {
    // Match the ordinary command error without losing the independent facts.
    return failure(ExecutionCommandExceptionError(error));
  } catch (...) {
    return failure(core::MakeError("execution_command_invalid",
                                   core::ErrorReason::event_page_read_threw));
  }
}

CanonicalValue ExecutionCommandSurface::ActiveTcpBaselineValue(Composition &composition) {
  CanonicalValue::Array robots;
  const auto add = [&](const Composition &view) {
    if (!view.ros2_control_runtime_handle) return;
    const auto reading = view.ros2_control_runtime_handle->ReadActiveTcp();
    if (!reading.robot) return;
    robots.emplace_back(CanonicalValue::Object{
        {"component_id", CanonicalValue(reading.robot->value())},
        {"entry", reading.reference ? core::EncodeTcpEntryReference(*reading.reference)
                                : CanonicalValue(nullptr)},
        {"registration_generation",
         CanonicalValue(static_cast<double>(reading.registration_generation))},
        {"sequence", CanonicalValue(static_cast<double>(reading.sequence))}});
  };
  add(composition);
  for (const auto &participant : composition.participant_compositions)
    add(*participant);
  return CanonicalValue(std::move(robots));
}

CanonicalValue ExecutionCommandSurface::ActiveTcpBaselineValue() const {
  std::shared_lock composition_lock(composition_access_.mutex);
  if (composition_access_.current == nullptr)
    return CanonicalValue(CanonicalValue::Array{});
  return ActiveTcpBaselineValue(*composition_access_.current);
}

flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::ActiveTcpRobot>>>
ExecutionCommandSurface::WriteActiveTcpRobots(const Composition *composition,
                                              flatbuffers::FlatBufferBuilder &fbb) {
  std::vector<flatbuffers::Offset<link::ActiveTcpRobot>> robots;
  const auto add = [&](const Composition &view) {
    if (!view.ros2_control_runtime_handle) return;
    const auto reading = view.ros2_control_runtime_handle->ReadActiveTcp();
    if (!reading.robot) return;
    robots.push_back(typed_values::WriteActiveTcpRobot(fbb, reading.robot->value(), reading.reference,
                                                       reading.registration_generation, reading.sequence));
  };
  if (composition != nullptr) {
    robots.reserve(1U + composition->participant_compositions.size());
    add(*composition);
    for (const auto &participant : composition->participant_compositions)
      add(*participant);
  }
  return fbb.CreateVector(robots);
}

ReplyOutcome ExecutionCommandSurface::ActiveTcpResponse(const Composition *composition, const link::Reply type,
                                                        flatbuffers::FlatBufferBuilder &fbb) const {
  const auto robots = WriteActiveTcpRobots(composition, fbb);
  if (type == link::Reply::reset_active_tcp)
    return Ok(type, link::CreateResetActiveTcpReply(fbb, robots));
  return Ok(type, link::CreateReadActiveTcpReply(fbb, robots));
}

CanonicalValue ExecutionCommandSurface::ActiveTcpStatusValue(Composition &composition) const {
  if (!composition.ros2_control_runtime_handle) return CanonicalValue(nullptr);
  const auto reading = composition.ros2_control_runtime_handle->ReadActiveTcp();
  if (!reading.value) return CanonicalValue(CanonicalValue::Object{
      {"display", CanonicalValue(nullptr)}, {"entry", CanonicalValue(nullptr)},
      {"registration_generation", CanonicalValue(static_cast<double>(reading.registration_generation))},
      {"sequence", CanonicalValue(static_cast<double>(reading.sequence))}});
  Require(reading.reference.has_value(), "Active TCP row has no direct reference");
  auto entry = core::EncodeTcpEntryReference(*reading.reference);
  // Rebase point: the descriptor row's display name for this entry.
  const auto &tcp = reading.value->entry;
  std::string display = tcp.target.component_id.value() + " \xc2\xb7 " + tcp.target.command_target_id.value() +
                        " \xc2\xb7 " + tcp.frame.frame_id.value();
  if (const auto *rows =
          composition.direct_control_motion_descriptor.find_object_member("tcps");
      rows != nullptr && rows->is_array()) {
    for (const auto &row : rows->as_array()) {
      const auto *row_entry = row.find_object_member("entry");
      const auto *row_display = row.find_object_member("display");
      if (row_entry != nullptr && *row_entry == entry && row_display != nullptr &&
          row_display->is_string())
        display = row_display->as_string();
    }
  }
  return CanonicalValue(CanonicalValue::Object{{"display", CanonicalValue(std::move(display))},
                                               {"entry", std::move(entry)},
                                               {"registration_generation", CanonicalValue(static_cast<double>(reading.registration_generation))},
                                               {"sequence", CanonicalValue(static_cast<double>(reading.sequence))}});
}

void ExecutionCommandSurface::RouteEngineRequest(engine_link::ReceivedRequest request) {
  engine_router_.Route(std::move(request));
}

flatbuffers::Offset<link::ExecutionEventState>
ExecutionCommandSurface::WriteEventStreamState(flatbuffers::FlatBufferBuilder &fbb) const {
  bool execution_owner_ready;
  {
    std::shared_lock composition_lock(composition_access_.mutex);
    execution_owner_ready = composition_access_.product() != nullptr;
  }
  auto &owner = StableKernel();
  // OD-205 (b), OD-213: the operations alarms, panel wake-ups and the
  // runner's nodes read, from memory (one bounded Kernel section, encoded
  // after its unlock). Read before the Active TCP baseline, as a `read`
  // reply reads its operation before its `active_tcp`: a TCP a move commits
  // before its goal is sent is in the baseline once the table shows the move
  // running or ended.
  auto table = owner.get_operation_table();
  if (!table.recovery_assessment_refresh_owed.empty()) {
    // OD-396: a participant published a changed recovery assessment; the
    // operation's own is published here (memory only, no lock held across
    // the reads) and the table read again, so the pushed row carries it. A
    // read refused now (a Stop effect in flight) is made at a later round.
    for (const auto &operation_id : table.recovery_assessment_refresh_owed)
      static_cast<void>(owner.get_operation_recovery_assessment(operation_id));
    table = owner.get_operation_table();
  }
  const auto operations = typed_values::WriteOperationTable(fbb, table);
  // The same owner facts as the `events` reply, read the same way.
  const auto rules = typed_values::WriteInterruptRuleFields(fbb, owner.ReadInterruptRuleStateBaseline());
  flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::ActiveTcpRobot>>> active_tcp;
  {
    std::shared_lock composition_lock(composition_access_.mutex);
    active_tcp = WriteActiveTcpRobots(composition_access_.current, fbb);
  }
  const auto admission_generation = owner.GetAuthoringAdmission().admission_generation.value();
  const CarriedObjectLossFacts losses;
  const auto last_losses = WriteCarriedObjectLastLosses(fbb, losses);
  const auto lost_signals = WriteCarriedObjectLostSignals(fbb, losses);
  // Kernel memory only, raised on the change signal after every change of
  // these facts (K18); the runner reconciles its run from them (§6.3.2).
  const auto stop_facts = owner.get_stop_stream_facts();
  const auto program_run_hold = stop_facts.program_run_hold
                                    ? typed_values::WriteProgramRunHold(fbb, *stop_facts.program_run_hold)
                                    : flatbuffers::Offset<link::ProgramRunHold>();
  // OD-213 (1): the planning jobs' states (never their results), so a
  // RUNNING planning node reads its job from the stream, not every tick.
  const auto planning_jobs = typed_values::WritePlanningJobStreamRows(fbb, planning_jobs_.StreamRows());
  const auto runtime_faults = typed_values::WriteRuntimeFaults(fbb, ReadRuntimeFaults(owner));
  // OD-470 (bh): up by one at every change of a native projection
  // participant's health (raised on the change signal); the Manager reads
  // staging readiness on this change instead of asking `status`.
  const auto staging_projection = link::CreateStagingProjection(fbb, HostProjectionHealthRevision());
  const auto model = typed_values::WriteComponentModel(fbb, ReadComponentModel(owner, ComponentModelRead::kState));
  link::ExecutionEventStateBuilder state(fbb);
  state.add_active_tcp_baseline(active_tcp);
  state.add_admission_generation(admission_generation);
  state.add_carried_object_last_losses(last_losses);
  state.add_carried_object_lost_signals(lost_signals);
  state.add_cell_latch(model.cell_latch);
  state.add_component_states(model.component_states);
  state.add_execution_blocks(model.execution_blocks);
  state.add_execution_owner_ready(execution_owner_ready);
  if (!rules.catalog.IsNull())
    state.add_interrupt_rule_catalog(rules.catalog);
  if (!rules.baseline.IsNull())
    state.add_interrupt_rule_state_baseline(rules.baseline);
  if (stop_facts.last_stop_event_id)
    state.add_last_stop_event_id(stop_facts.last_stop_event_id->value());
  state.add_operations(operations);
  state.add_planning_jobs(planning_jobs);
  if (!program_run_hold.IsNull())
    state.add_program_run_hold(program_run_hold);
  state.add_rule_holds(model.rule_holds);
  state.add_runtime_faults(runtime_faults);
  state.add_signal_samples(model.signal_samples);
  state.add_staging_projection(staging_projection);
  state.add_stop_progress_sequence(stop_facts.stop_progress_sequence);
  // The host's status for the Manager (audit R2): its notice-drop counters.
  const auto drops = host_controller_launch_supervisor().host_output_counters();
  state.add_dropped_host_notice_lines(drops.dropped_forward_lines);
  state.add_dropped_host_notice_bytes(drops.dropped_forward_bytes);
  return state.Finish();
}

// --- The engine's pushed facts (contract §4, S1.6) --------------------------
// Each read is memory only, one short section of its owner, made on the facts
// publisher's thread with no lock of the surface held. None reads the journal
// (the event stream above still does, for observers; O1).

engine_facts::Source ExecutionCommandSurface::EngineFactSource() {
  return engine_facts::Source{
      [this](flatbuffers::FlatBufferBuilder &fbb) { return EngineFactCell(fbb); },
      [this] { return EngineFactRunScope(); },
      [this](const std::uint64_t event_id) { return EngineFactStop(event_id); },
      [this](const std::vector<std::uint64_t> &ids) { return EngineFactOperations(ids); },
      [this] { return EngineFactRuleStates(); },
      [this] { return EngineFactSystemValues(); },
      [this] { return EngineFactJobs(); },
      [this] { return EngineFactGripperStatuses(); },
      [this] { return EngineFactResetPositionCapability(); }};
}

std::optional<engine_facts::ResetCapabilityRead>
ExecutionCommandSurface::EngineFactResetPositionCapability() const {
  // F19 (OD-415 NM-6): what `reset_robot_position_capability` answers, as
  // the runner read it (runtime.py 1985-1990 for the status, 6768-6784 for
  // the Reset): the availability with its reason, and the deployment
  // identity the position reset must name. Memory reads under the
  // composition's shared lock, taken by try_lock only (never behind an
  // Apply): the capability reads the component states and the Kernel's
  // disk refusal from memory.
  std::shared_lock composition_lock(composition_access_.mutex, std::try_to_lock);
  if (!composition_lock.owns_lock()) return std::nullopt;
  auto *const current = composition_access_.current;
  const auto unavailable = [](std::string reason) {
    return engine_facts::ResetCapabilityRead{false, std::move(reason), std::nullopt};
  };
  if (current == nullptr) return unavailable("The execution host has no active composition");
  auto capability = composition_access_.reset_robot_position_capability
      ? composition_access_.reset_robot_position_capability(*current)
      : core::Result<ProgramResetPositionCapability>::Ok(ProgramResetPositionCapability{
            false, "The active Deployment has no qualified simulator position-reset capability"});
  if (!capability.ok())
    return unavailable("Position-reset capability is unavailable (" + capability.error().code + ")");
  // The identity IdentityFields names (its projection check included).
  const auto &projection = current->projection_revision;
  static_cast<void>(IdentityFields(*current, projection));
  const auto &value = capability.value();
  return engine_facts::ResetCapabilityRead{
      value.available, value.reason,
      engine_facts::DeploymentIdentityRead{current->publication_generation.value(), start_id_text_,
                                           projection.graph_revision.value(),
                                           projection.retained_bundle_id.value()}};
}

std::optional<flatbuffers::Offset<link::CellValue>>
ExecutionCommandSurface::EngineFactCell(flatbuffers::FlatBufferBuilder &fbb) const {
  auto *const owner = composition_access_.addressed_kernel.load();
  if (owner == nullptr) return std::nullopt;
  // F8: the latch with its causes, the component states and faults, the
  // Kernel's blocks, the runtime faults and the admission generation. The
  // control read takes the composition lock with try_lock only; its signal
  // samples are not part of the fact (they change at the sample rate, E6),
  // nor are the control read's two id lists.
  auto model_facts = ReadComponentModel(*owner, ComponentModelRead::kControl);
  model_facts.signal_samples.clear();
  model_facts.control = false;
  const auto authoring = owner->GetAuthoringAdmission();
  const auto runtime_faults = typed_values::WriteRuntimeFaults(fbb, ReadRuntimeFaults(*owner));
  const auto model = typed_values::WriteComponentModel(fbb, model_facts);
  {
    // OD-510 (6), C16: the active publication's capacities, derived once
    // per publication. While an Apply holds the composition, the previous
    // publication stays with its own capacities (never a mixed pair); the
    // hold's release marks every fact kind (CompositionMutex::unlock), so
    // the next cut carries the new publication.
    std::shared_lock composition_lock(composition_access_.mutex, std::try_to_lock);
    if (composition_lock.owns_lock()) {
      const auto *product = composition_access_.product();
      const std::uint64_t publication = product != nullptr ? product->publication_generation.value() : 0U;
      if (publication != published_capacities_.publication_generation) {
        published_capacities_ = HostCapacities{};
        if (auto *const current = composition_access_.current; current != nullptr) {
          published_capacities_ = CountHostCapacities(*current);
        }
        published_capacities_.publication_generation = publication;
        // OD-650 round 4: its rule catalog, from the same product under the
        // same lock (never a mixed pair).
        published_rule_catalog_.reset();
        if (product != nullptr)
          published_rule_catalog_ = RuleCatalogOf(*product);
        published_capacities_.rule_catalog_keys =
            published_rule_catalog_ ? published_rule_catalog_->read_keys.size() : 0U;
      }
    }
  }
  const auto capacities = WriteHostRuntimeCapacities(fbb, published_capacities_);
  const auto rule_catalog = published_rule_catalog_ ? WriteRuleCatalog(fbb, *published_rule_catalog_)
                                                    : flatbuffers::Offset<link::RuleCatalogSnapshot>{};
  return link::CreateCellValue(fbb, authoring.admission_generation.value(), authoring.authoring_allowed,
                               runtime_faults, model.cell_latch, model.component_states, model.rule_holds,
                               model.execution_blocks, published_capacities_.publication_generation, capacities,
                               rule_catalog);
}

engine_facts::RunScopeRead ExecutionCommandSurface::EngineFactRunScope() {
  auto read = ReadRunScope();
  // OD-429: a run's F3 follows its `open_run` answer, never precedes it.
  if (read.program_run_id && !engine_host_.RunFactsOpen(*read.program_run_id)) read.program_run_id.reset();
  return read;
}

engine_facts::RunScopeRead ExecutionCommandSurface::ReadRunScope() const {
  engine_facts::RunScopeRead read;
  auto *const owner = composition_access_.addressed_kernel.load();
  if (owner == nullptr) return read;
  read.stop_facts = owner->get_stop_stream_facts();
  if (!read.stop_facts.program_run_hold) return read;
  const auto run = read.stop_facts.program_run_hold->program_run_id;
  // F3: the scope (claim generation, hold revision, the ready, held,
  // stopping and faulted node indices, D17's node mask) and the hold facts.
  auto scope = owner->get_program_execution_scope(run);
  if (!scope.ok()) return read;  // The claim ended between the two reads.
  read.program_run_id = run.value();
  read.scope = std::move(scope.value());
  return read;
}

std::optional<core::StopEventStatusDTO>
ExecutionCommandSurface::EngineFactStop(const std::uint64_t event_id) const {
  auto *const owner = composition_access_.addressed_kernel.load();
  if (owner == nullptr || event_id == 0U) return std::nullopt;
  auto record = owner->read_stop(core::StopEventId(event_id));
  if (!record.ok()) return std::nullopt;  // Left the ring.
  return std::move(record.value());
}

std::vector<engine_facts::OperationRead>
ExecutionCommandSurface::EngineFactOperations(const std::vector<std::uint64_t> &operation_ids) {
  std::vector<engine_facts::OperationRead> rows;
  auto *const owner = composition_access_.addressed_kernel.load();
  if (owner == nullptr) return rows;
  const auto table = owner->get_operation_table();
  const auto &owed = table.recovery_assessment_refresh_owed;
  for (const auto id : operation_ids) {
    const core::OperationNumber operation_id(id);
    const auto projection = owner->get_operation_projection(operation_id);
    if (!projection.ok()) {
      engine_fact_recovery_.erase(id);
      continue;  // Gone: no longer pushed.
    }
    const auto &state = projection.value().operation;
    if (!projection.value().resident) {
      // The last F4 is the Kernel's retirement record. The host may have
      // missed every publication between a waiting assessment and Reset.
      engine_fact_recovery_.erase(id);
      engine_facts::OperationRead row{id, state, false, std::nullopt};
      if (const auto &recovery = projection.value().retirement_recovery)
        row.recovery = *recovery;
      rows.push_back(std::move(row));
      continue;
    }
    const std::optional<std::uint64_t> stop =
        state.stop_event_id ? std::optional<std::uint64_t>(state.stop_event_id->value())
                            : std::nullopt;
    auto cached = engine_fact_recovery_.find(id);
    const auto published = std::lower_bound(
        table.resident.begin(), table.resident.end(), operation_id,
        [](const auto &row, const auto &number) { return row.projection.operation.operation_id < number; });
    // The ordinary event stream can publish an assessment and consume OD-396's
    // refresh before this cut. F4 must also follow the already published revision.
    const bool newer_assessment =
        cached != engine_fact_recovery_.end() && published != table.resident.end() &&
        published->projection.operation.operation_id == operation_id &&
        published->recovery_assessment &&
        cached->second.recovery.assessment.assessment_revision <
            published->recovery_assessment->assessment_revision;
    const bool stale = cached == engine_fact_recovery_.end() ||
                       cached->second.operation_revision != state.operation_revision.value() ||
                       cached->second.stop_event_id != stop || newer_assessment ||
                       std::find(owed.begin(), owed.end(), operation_id) != owed.end();
    if (stale) {
      // The full assessment (D17), published by this read when it changed.
      // Refused while a Stop's effect is in flight: read again at a later
      // cut (the Stop's end raises the change signal).
      auto recovery = owner->get_operation_recovery_assessment(operation_id);
      if (recovery.ok()) {
        cached = engine_fact_recovery_
                     .insert_or_assign(id, EngineFactRecovery{state.operation_revision.value(), stop,
                                                              std::move(recovery.value())})
                     .first;
      } else if (cached != engine_fact_recovery_.end()) {
        engine_fact_recovery_.erase(cached);
        cached = engine_fact_recovery_.end();
      }
    }
    engine_facts::OperationRead row{id, state, true, std::nullopt};
    if (cached != engine_fact_recovery_.end()) row.recovery = cached->second.recovery;
    rows.push_back(std::move(row));
  }
  return rows;
}

std::vector<core::IoRuleStateFactDTO> ExecutionCommandSurface::EngineFactRuleStates() const {
  auto *const owner = composition_access_.addressed_kernel.load();
  if (owner == nullptr) return {};
  // F6: state, sequence (every change), at_ns; evaluated at the source, a
  // wait on the rule is kept there (D8). `read_keys`: the installed rule's
  // condition keys (contract F6 "the rule catalog at install").
  return owner->read_rule_state_facts();
}

std::optional<engine_facts::SystemValuesRead> ExecutionCommandSurface::EngineFactSystemValues() const {
  engine_facts::SystemValuesRead read;
  {
    // F7 `active_tcp`, per robot: try_lock, never behind an Apply.
    std::shared_lock composition_lock(composition_access_.mutex, std::try_to_lock);
    if (!composition_lock.owns_lock()) return std::nullopt;
    const auto add = [&](const Composition &view) {
      if (!view.ros2_control_runtime_handle) return;
      const auto reading = view.ros2_control_runtime_handle->ReadActiveTcp();
      if (!reading.robot) return;
      read.active_tcp.push_back(engine_facts::ActiveTcpRead{reading.robot->value(), reading.reference,
                                                            reading.registration_generation, reading.sequence});
    };
    if (auto *const current = composition_access_.current) {
      add(*current);
      for (const auto &participant : current->participant_compositions) add(*participant);
    }
  }
  // F7 `grasp_lost`, per carrier target: the newest loss.
  std::map<std::pair<std::string, std::string>, engine_facts::GraspLostRead> losses;
  for (const auto &loss : host_carried_object_lost_signals().Losses()) {
    auto component = loss.controllable_component_id.value();
    auto target = loss.command_target_id.value();
    losses.insert_or_assign({component, target},
                            engine_facts::GraspLostRead{component, target, loss.scene_resource_id,
                                                        loss.loss_event_id});
  }
  for (auto &[target, loss] : losses) {
    static_cast<void>(target);
    read.grasp_lost.push_back(std::move(loss));
  }
  // F7 `io_anomaly`, per I/O device: its counters now (memory only).
  if (composition_access_.component_runtime)
    for (const auto &[component_id, counters] : composition_access_.component_runtime->ReadAllIoAnomalyCounters())
      read.io_anomaly.push_back(engine_facts::IoAnomalyRead{component_id, counters.output_overwritten,
                                                            counters.wrong_io_seq_number,
                                                            counters.output_externally_set});
  return read;
}

std::vector<engine_facts::JobRead> ExecutionCommandSurface::EngineFactJobs() const {
  // F9 reads states from the job table, never the results.
  std::vector<engine_facts::JobRead> rows;
  for (auto &job : planning_jobs_.StreamRows()) {
    link::PlanningJobState state = link::PlanningJobState::accepted;
    switch (job.state) {
      case PlanningJobState::kAccepted: state = link::PlanningJobState::accepted; break;
      case PlanningJobState::kPlanning: state = link::PlanningJobState::planning; break;
      case PlanningJobState::kDone: state = link::PlanningJobState::done; break;
      case PlanningJobState::kFailed: state = link::PlanningJobState::failed; break;
      case PlanningJobState::kCancelled: state = link::PlanningJobState::cancelled; break;
    }
    rows.push_back(engine_facts::JobRead{std::move(job.job_id), state});
  }
  return rows;
}

std::vector<typed_values::OperationProgressRow> ExecutionCommandSurface::OperationProgressRows(
    core::ResourceAddressedExecutionKernel &owner) const {
  std::vector<typed_values::OperationProgressRow> rows;
  // Resident manual operations (no run).
  for (const auto &operation : owner.get_resident_operations(std::nullopt)) {
    if (operation.state != core::OperationStateKind::kExecuting ||
        operation.participants.size() != 1U)
      continue;
    rows.push_back({operation.operation_id.value(), operation.operation_revision.value(),
                    operation.participants.front().progress});
  }
  return rows;
}

ExecutionEventProgressRows
ExecutionCommandSurface::WriteEventStreamProgress(flatbuffers::FlatBufferBuilder &fbb) const {
  auto &owner = StableKernel();
  const auto rows = OperationProgressRows(owner);
  return {typed_values::WriteOperationProgress(fbb, rows), rows.size()};
}

// --- HostEventSessions (OD-589) --------------------------------------------

void HostEventSessions::Start(const std::filesystem::path &run_root,
                              const std::string_view start_id_text,
                              const std::filesystem::path &manager_run_root) {
  if (stream_ != nullptr) return;
  Require(journal_ != nullptr, "event sessions have no stable cell journal");
  socket_.emplace(run_root, kEventStreamSocketFileName);
  stream_ = std::make_unique<ExecutionEventStream>(
      ExecutionEventStreamSource{
          [this](flatbuffers::FlatBufferBuilder &fbb) { return WriteState(fbb); },
          [this](const std::uint64_t after) { return ReadPage(after); },
          [](flatbuffers::FlatBufferBuilder &fbb, const core::OperationJournalEventDTO &event) {
            return typed_values::WriteOperationEvent(fbb, event);
          },
          [this](flatbuffers::FlatBufferBuilder &fbb) { return WriteProgress(fbb); },
          // The stable journal, alive until the sessions end.
          [journal = journal_](const std::uint64_t cursor) { journal->HistoryDeliveredThrough(cursor); }},
      std::string(start_id_text), manager_run_root);
  // Subscriber writers never take a command lane or its locks while they
  // send; a slow subscriber only lags in the journal.
  acceptor_ = std::jthread([this, socket = socket_->get()](const std::stop_token stop_token) {
    ::pthread_setname_np(::pthread_self(), "mf_ev_accept");
    stream_->Run(socket, stop_token);
  });
}

void HostEventSessions::Attach(ExecutionCommandSurface &surface) {
  std::lock_guard lock(mutex_);
  surface_ = &surface;
  frozen_.reset();
}

void HostEventSessions::HandOff() noexcept {
  std::unique_lock lock(mutex_);
  if (surface_ == nullptr) return;
  // A read in progress is memory only; it ends without any socket call.
  reads_done_.wait(lock, [this] { return reads_ == 0U; });
  try {
    flatbuffers::FlatBufferBuilder fbb(64U * 1024U);
    fbb.Finish(surface_->WriteEventStreamState(fbb));
    frozen_.emplace();
    flatbuffers::GetRoot<link::ExecutionEventState>(fbb.GetBufferPointer())->UnPackTo(&*frozen_);
  } catch (...) {
    // The state cannot be read any more: a writer's next state read throws,
    // which ends its subscription with its typed error (as any read failure).
    frozen_.reset();
  }
  surface_ = nullptr;
}

flatbuffers::Offset<link::ExecutionEventState>
HostEventSessions::WriteState(flatbuffers::FlatBufferBuilder &fbb) {
  ExecutionCommandSurface *surface = nullptr;
  {
    std::lock_guard lock(mutex_);
    if (surface_ == nullptr) {
      Require(frozen_.has_value(), "event sessions have no state after the hand-off");
      return link::ExecutionEventState::Pack(fbb, &*frozen_);
    }
    surface = surface_;
    ++reads_;
  }
  struct Done final {
    HostEventSessions &sessions;
    ~Done() {
      {
        std::lock_guard lock(sessions.mutex_);
        --sessions.reads_;
      }
      sessions.reads_done_.notify_all();
    }
  } const done{*this};
  return surface->WriteEventStreamState(fbb);
}

ExecutionEventProgressRows HostEventSessions::WriteProgress(flatbuffers::FlatBufferBuilder &fbb) {
  ExecutionCommandSurface *surface = nullptr;
  {
    std::lock_guard lock(mutex_);
    if (surface_ == nullptr)
      // Progress sampling stopped with the hand-off: no operation executes
      // after the planned Halt.
      return {typed_values::WriteOperationProgress(fbb, {}), 0U};
    surface = surface_;
    ++reads_;
  }
  struct Done final {
    HostEventSessions &sessions;
    ~Done() {
      {
        std::lock_guard lock(sessions.mutex_);
        --sessions.reads_;
      }
      sessions.reads_done_.notify_all();
    }
  } const done{*this};
  return surface->WriteEventStreamProgress(fbb);
}

core::OperationJournalEventPageDTO HostEventSessions::ReadPage(const std::uint64_t after) const {
  auto page = journal_->ReadOperationalEvents(after, kMaximumEventPage);
  if (!page.ok())
    throw core::TypedError(page.error());
  return std::move(page.value());
}

bool HostEventSessions::SealAndFinish() noexcept {
  std::uint64_t tail = 0U;
  bool exported = false;
  try {
    if (journal_ != nullptr) {
      const auto read = journal_->ReadOperationalEventsTail();
      if (!read.ok()) {
        core::LogLine(core::LogSeverity::kError, core::ErrorJson(read.error()),
                      read.error().code);
        Stop();
        return false;
      }
      tail = read.value();
    }
  } catch (...) {
    Stop();
    return false;
  }
  if (stream_ == nullptr) {
    exported = tail == 0U;
  } else {
    stream_->Seal(tail);
    exported = stream_->AwaitFinalSends();
  }
  Stop();
  return exported;
}

void HostEventSessions::Stop() noexcept {
  if (acceptor_.joinable()) {
    acceptor_.request_stop();
    acceptor_.join();
  }
}

std::optional<ReplyOutcome> ExecutionCommandSurface::ExecuteProgramCommand(
    const Command &command, ExecutionProduct &product, const Composition *composition,
    core::ResourceAddressedExecutionKernel *owner, flatbuffers::FlatBufferBuilder &fbb) {
    if (command.kind == CommandKind::kSetMockIoRunPaused) {
      Require(owner != nullptr && command.mock_run_simulation_pause.has_value(),
              "Run Mock simulation clock has no stable Kernel or request");
      return MockRunPauseResponse(*command.mock_run_simulation_pause, *owner, fbb);
    }
    if (command.kind == CommandKind::kEndMockIoNodeSimulation) {
      Require(owner != nullptr && command.mock_node_simulation_end.has_value(), "Mock simulation end has no stable Kernel or scope");
      return MockNodeSimulationResponse(*command.mock_node_simulation_end, nullptr, product, *owner, fbb);
    }
    if (command.kind == CommandKind::kStartMockIoNodeSimulation) {
      Require(owner != nullptr, "Mock simulation has no stable Kernel owner");
      return MockNodeSimulationResponse(command.mock_node_simulation->scope,
                                        &command.mock_node_simulation->signals, product, *owner, fbb);
    }
    if (command.kind == CommandKind::kReadProgramExecutionScope) {
      const auto result =
          owner
              ->get_program_execution_scope(
              *command.program_run_id);
      if (!result.ok())
        return RefuseKernel(result.error());
      const auto scope = typed_values::WriteProgramExecutionScope(fbb, result.value());
      return Ok(link::Reply::read_program_execution_scope, link::CreateReadProgramExecutionScopeReply(fbb, scope));
    }
    if (command.kind == CommandKind::kRegisterProgramCapture) {
      const auto capture = product.target_resolver
          ? product.target_resolver->ResolveProgramCapture(*command.program_capture)
          : detail::ResolveSealedProgramCapture(*command.program_capture,
                product.program, product.program_binding, *product.bundle);
      if (!capture.ok()) return Refuse(capture.error());
      std::shared_ptr<const engine_elements::ExchangeDevices> devices;
      if (auto refusal = CaptureRunDevices(composition, *capture.value().binding, devices))
        return Refuse(*refusal);
      const auto result = owner->register_program_run_capture(capture.value());
      if (!result.ok())
        return Refuse(result.error());
      return Ok(link::Reply::register_program_run_capture,
                link::CreateRegisterProgramRunCaptureReply(fbb, capture.value().program_run_id.value(),
                                                           capture.value().claim_generation.value()));
    }
    if (command.kind == CommandKind::kStartProgramSelection ||
        command.kind == CommandKind::kReleaseProgramSelection) {
      const auto result =
          command.kind == CommandKind::kStartProgramSelection
              ? owner
                    ->start_program_selection(
                    *command.program_selection, command.expected_hold_revision)
              : owner
                    ->release_program_selection(
                    *command.program_selection, command.expected_hold_revision);
      if (!result.ok())
        return RefuseKernel(result.error());
      const auto scope = typed_values::WriteProgramExecutionScope(fbb, result.value());
      if (command.kind == CommandKind::kStartProgramSelection)
        return Ok(link::Reply::start_program_selection, link::CreateStartProgramSelectionReply(fbb, scope));
      return Ok(link::Reply::release_program_selection, link::CreateReleaseProgramSelectionReply(fbb, scope));
    }
    if (command.kind == CommandKind::kCheckProgramNodeMotionAttention) {
      const auto result =
          owner
              ->check_program_node_motion_attention(
                  *command.program_node_attention);
      if (!result.ok())
        return RefuseKernel(result.error());
      return Ok(link::Reply::check_program_node_motion_attention,
                link::CreateCheckProgramNodeMotionAttentionReply(fbb));
    }
    if (command.kind == CommandKind::kReleaseHalt) {
      const auto result =
          owner->release_halt(*command.program_run_id, command.expected_hold_revision);
      if (!result.ok())
        return Refuse(result.error());
      // null: the run is not the current claim (no effect).
      const auto scope = result.value() ? typed_values::WriteProgramExecutionScope(fbb, *result.value())
                                        : flatbuffers::Offset<link::ProgramExecutionScope>();
      return Ok(link::Reply::release_halt, link::CreateReleaseHaltReply(fbb, scope));
    }
    return std::nullopt;
}

ReplyOutcome ExecutionCommandSurface::ExecuteLogicalProduct(
    const Command &command, ExecutionProduct &product, flatbuffers::FlatBufferBuilder &fbb) {
  Require(product.bundle &&
              product.bundle->value().cell_graph.controllable_components.empty(),
          "logical command selected a physical component product");
  if (auto result = ExecuteProgramCommand(command, product, nullptr, &StableKernel(), fbb))
    return std::move(*result);
  const auto &projection = product.projection_revision;
  if (command.kind == CommandKind::kReadActiveTcp ||
      command.kind == CommandKind::kReadActiveTcpOrdered)
    return ActiveTcpResponse(nullptr, link::Reply::read_active_tcp, fbb);
  if (command.kind == CommandKind::kResetActiveTcp)
    return ActiveTcpResponse(nullptr, link::Reply::reset_active_tcp, fbb);
  if (command.kind == CommandKind::kIdentity)
    return IdentityResponse(product, projection, fbb);
  if (command.kind != CommandKind::kTargets && command.kind != CommandKind::kControlState &&
      command.kind != CommandKind::kStatus)
    // Effect dispatch continues to require an actual physical Composition.
    return OwnerNotReadyResponse(command);
  const auto identity = WriteIdentity(product, projection, fbb);
  const auto targets = [&] {
    const auto components = fbb.CreateVector(std::vector<flatbuffers::Offset<link::TargetComponent>>{});
    const auto schema = fbb.CreateString(std::string_view("manyforge.execution_targets.v5"));
    return link::CreateExecutionTargets(fbb, components, 0, schema);
  };
  // No direct-control target exists here, so no manual operation is this
  // cell's: a result retained from the previous physical cell is not published.
  const auto control = [&] {
    const auto cell_stop_action =
        typed_values::WriteCellStopAction(fbb, StableKernel().cell_stop_action_projection());
    const auto manual = fbb.CreateVector(std::vector<flatbuffers::Offset<link::ManualOperationRow>>{});
    const auto observed = fbb.CreateVector(std::vector<flatbuffers::Offset<link::ObservedTargetRow>>{});
    const auto schema = fbb.CreateString(std::string_view("manyforge.execution_control_state.v8"));
    return link::CreateExecutionControlState(fbb, cell_stop_action, manual, observed, 0, schema);
  };
  if (command.kind == CommandKind::kTargets)
    return Ok(link::Reply::targets, link::CreateTargetsReply(fbb, identity, targets()));
  if (command.kind == CommandKind::kControlState)
    return Ok(link::Reply::control_state, link::CreateControlStateReply(fbb, control(), identity));
  const auto schema = fbb.CreateString(std::string_view("manyforge.execution_status.v4"));
  const auto target_value = targets();
  const auto control_value = control();
  // No physical component, so no robot engine and no check rows.
  const auto checks = fbb.CreateVector(std::vector<flatbuffers::Offset<link::RuntimeCollisionCheckRow>>{});
  const auto status = link::CreateExecutionStatus(fbb, schema, identity, target_value, control_value, checks);
  return Ok(link::Reply::status, link::CreateStatusReply(fbb, status));
}

[[nodiscard]] ReplyOutcome
  ExecutionCommandSurface::Execute(const Command &command, Composition &composition,
          const core::ProjectionRevisionDTO &projection,
          const std::stop_token planning_stop_token, flatbuffers::FlatBufferBuilder &fbb,
          const std::optional<core::ProjectionRevisionDTO> &latched_scene) {
    if (auto result = ExecuteProgramCommand(command, composition, &composition,
                                             composition.active_addressed_kernel(), fbb))
      return std::move(*result);
    if (command.kind == CommandKind::kStatus) {
      return StatusResponse(composition, projection, fbb);
    }
    if (command.kind == CommandKind::kIdentity) {
      return IdentityResponse(composition, projection, fbb);
    }
    if (command.kind == CommandKind::kResetRobotPositionCapability) {
      return ResetRobotPositionCapabilityResponse(composition, projection, fbb);
    }
    if (command.kind == CommandKind::kTargets) {
      return TargetsResponse(composition, projection, fbb);
    }
    if (command.kind == CommandKind::kControlState) {
      return ControlStateResponse(composition, projection, fbb);
    }
    if (command.kind == CommandKind::kObservation) {
      return ObservationResponse(composition, fbb);
    }
    if (command.kind == CommandKind::kResolveAttachActiveTcp) {
      if (!composition.target_resolver)
        return RefuseKernel(core::MakeError("attach_holder_unavailable"));
      const auto read = [&](const core::ControllableComponentId &robot) -> std::optional<ActiveTcp> {
        if (composition.controllable_component_id == robot && composition.ros2_control_runtime_handle)
          return composition.ros2_control_runtime_handle->ReadRobotTcps();
        for (const auto &part : composition.participant_compositions)
          if (part && part->controllable_component_id == robot && part->ros2_control_runtime_handle)
            return part->ros2_control_runtime_handle->ReadRobotTcps();
        return std::nullopt;
      };
      // OD-234: a holder of the held run's Binding resolves from its capture.
      const auto *kernel = composition.active_addressed_kernel();
      const auto frame = composition.target_resolver->ResolveAttachActiveTcp(
          *command.attach_binding_id, *command.attach_holder, read,
          kernel != nullptr ? kernel->held_program_run_resolution_context()
                            : core::ProgramRunResolutionContext{});
      if (!frame.ok())
        return RefuseKernel(frame.error());
      const auto reference = link::CreateFrameReferenceDirect(fbb, frame.value().component_id.value().c_str(),
                                                              frame.value().frame_id.value().c_str());
      return Ok(link::Reply::resolve_attach_active_tcp, link::CreateResolveAttachActiveTcpReply(fbb, reference));
    }
    if (command.kind == CommandKind::kReadActiveTcp ||
        command.kind == CommandKind::kReadActiveTcpOrdered)
      return ActiveTcpResponse(&composition, link::Reply::read_active_tcp, fbb);
    if (command.kind == CommandKind::kStop ||
        command.kind == CommandKind::kStopProgramRun ||
        command.kind == CommandKind::kStopProgramSelection ||
        command.kind == CommandKind::kStopAll ||
        command.kind == CommandKind::kHalt ||
        command.kind == CommandKind::kCellStop ||
        command.kind == CommandKind::kRecognizedStop) {
      return ExecuteStop(command,
                         *composition.active_addressed_kernel(), fbb);
    }
    if (command.kind == CommandKind::kSetMockIoInput)
      return MockIoInputResponse(*command.mock_io_input_set, composition, fbb);
    const bool read_only = command.kind == CommandKind::kQueryTarget ||
                           command.kind == CommandKind::kQueryOperation ||
                           command.kind == CommandKind::kObservation ||
                           command.kind == CommandKind::kRead ||
                           command.kind == CommandKind::kGetOperationRecovery ||
                           command.kind == CommandKind::kGetRuntimeScaleControl ||
                           command.kind ==
                               CommandKind::kCheckProgramNodeMotionAttention;
    const auto liveness_command =
        read_only
            ? component_manager::detail::ManagerLivenessCommandClass::kReadOnly
            : component_manager::detail::ManagerLivenessCommandClass::
                  kEffectful;
    if (!manager_liveness_admission_.Allows(liveness_command)) {
      return RefuseKernel(core::MakeError("manager_liveness_not_current"));
    }
    if (command.kind == CommandKind::kQueryTarget) {
      return QueryTargetResponse(*command.target_query, composition, fbb);
    }
    if (command.kind == CommandKind::kQueryOperation) {
      return QueryOperationResponse(*command.operation_query, composition, fbb);
    }
    if (command.kind == CommandKind::kRead) {
      const auto projection =
          composition.active_addressed_kernel()
              ->get_operation_projection(
              *command.operation_id);
      if (!projection.ok())
        return Refuse(projection.error());
      // Active TCP: a move commits its TCP change before its goal is
      // sent, so once it runs or ends this carries it (a failed move included).
      const auto &read = projection.value();
      const auto active_tcp = WriteActiveTcpRobots(&composition, fbb);
      const auto operation = typed_values::WriteOperationState(fbb, read.operation);
      const auto last_control = read.last_control
                                    ? typed_values::WriteOperationControlAccepted(fbb, *read.last_control)
                                    : flatbuffers::Offset<link::OperationControlAccepted>();
      return Ok(link::Reply::read, link::CreateReadReply(fbb, active_tcp, operation, read.resident,
                                                         last_control, read.control_pending));
    }
    if (command.kind == CommandKind::kGetOperationRecovery) {
      const auto assessment =
          composition.active_addressed_kernel()
              ->get_operation_recovery_assessment(*command.operation_id);
      if (!assessment.ok())
        return Refuse(assessment.error());
      const auto &value = assessment.value();
      const auto participants = typed_values::WriteRecoveryParticipants(fbb, value.participants);
      const auto recovery = typed_values::WriteRecoveryAssessment(fbb, value.assessment);
      return Ok(link::Reply::get_operation_recovery,
                link::CreateGetOperationRecoveryReply(
                    fbb, value.operation_revision.value(),
                    value.stop_event_id ? flatbuffers::Optional<std::uint64_t>(value.stop_event_id->value())
                                        : flatbuffers::nullopt,
                    participants, recovery));
    }
    const auto reconcile_error = LastReconcileError();
    if (reconcile_error.has_value())
      return Refuse(*reconcile_error);
    if (command.kind == CommandKind::kPreviewCapabilityCommand) {
      auto preview =
          composition.active_addressed_kernel()
              ->preview_capability_command(
              *command.operation);
      if (!preview.ok())
        return Refuse(preview.error());
      auto *const target_composition =
          FindBindingComposition(preview.value().binding, composition);
      if (target_composition == nullptr) {
        return RefuseKernel(core::MakeError("execution_target_observation_unavailable"));
      }
      const auto limits = target_composition->gripper_runtime
                              ? target_composition->gripper_runtime->position_limits()
                              : std::optional<RetainedGripperPositionLimits>{};
      const auto receipt = typed_values::WriteCapabilityCommandPreviewReceipt(
          fbb, preview.value(), *command.operation, command.operation_digest->value(), limits);
      return Ok(link::Reply::preview_capability_command, link::CreatePreviewCapabilityCommandReply(fbb, receipt));
    }
    if (command.kind == CommandKind::kReadManualHandover) {
      const auto result =
          composition.active_addressed_kernel()
              ->get_manual_control_availability(*command.operation);
      if (!result.ok())
        return Refuse(result.error());
      return Ok(link::Reply::read_manual_handover,
                typed_values::WriteReadManualHandoverReply(fbb, result.value(), command.operation_digest->value(),
                                                           command.operation->request_context.request_key));
    }
    if (command.kind == CommandKind::kPreviewMotion) {
      if (composition.runtime == nullptr) {
        return RefuseKernel(core::MakeError("motion_target_unavailable"));
      }
      auto preview_intent = *command.operation;
      // Preview plans on the latest Scene; the caller names no revision.
      // OD-420 (A): the latch ran before the composition lock was taken
      // (DeferredResponse); its revision is the floor.
      const std::optional<core::ProjectionRevisionDTO> minimum = latched_scene;
      const auto preview_lease_id = core::ProjectionLeaseId{
          "motion-preview." +
          core::RequestKeyText(preview_intent.request_context.request_key)};
      auto inventory =
          composition.runtime->collision_publisher
              ->retain_scene_snapshot_lease_inventory(preview_lease_id);
      if (!inventory.has_value()) {
        return RefuseKernel(core::MakeError("motion_preview_projection_unavailable"));
      }
      CollisionLeaseRelease release(
          *composition.runtime->collision_publisher,
          inventory->projection_binding.projection_lease_id);
      const auto &selected = inventory->projection_binding.projection_revision;
      if (minimum.has_value() &&
          !core::ProjectionIsSameOrForwardInLineage(selected, *minimum)) {
        return RefuseKernel(core::MakeError("scene_changed_during_validation",
                                            core::ErrorReason::motion_preview_scene_revision_mismatch));
      }
      // The receipt, frame resolution and collision inputs all name this pin.
      preview_intent.expected_scene_revision = selected.scene_revision;
      auto session =
          composition.active_addressed_kernel()
              ->begin_motion_preview_session(
              preview_intent);
      if (!session.ok())
        return Refuse(session.error());
      auto preview_binding = session.value()->resolve_binding(preview_intent);
      if (!preview_binding.ok())
        return Refuse(preview_binding.error());
      auto start_state = session.value()->current_state();
      // Poses follow the live controller
      // stream. While a Real arm counts as moved or re-arming, or its
      // broadcaster is stale, the preview starts from its latest valid vendor
      // joint sample (as the display). Execute re-arms and checks its start
      // against the fresh measured state, unchanged.
      if (const auto live =
              composition.runtime->motion_state_channel->live_preview_start(
                  composition.runtime->clock->now()))
        start_state = core::Result<core::RobotStateDTO>::Ok(
            core::RobotStateDTO{live->compiled_joint_names, live->positions_si, {}});
      if (!start_state.ok())
        return Refuse(start_state.error());
      std::optional<core::MotionPathPreview> path_preview;
      auto preview = session.value()->preview_motion(
          preview_intent, std::move(*inventory),
          std::move(start_state.value()), 0U, planning_stop_token, &path_preview);
      // A refusal's diagnostic preview: the 48 KiB bound and the shape
      // checks of its canonical form (MotionPathPreviewValue).
      constexpr std::size_t kPreviewEnvelopeLimit = 48U * 1024U;
      if (!preview.ok()) {
        ReplyRefusal refusal;
        refusal.error = preview.error();
        if (path_preview.has_value()) {
          bool fits = false;
          try {
            CanonicalValue response(CanonicalValue::Object{
                {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
                {"error", ErrorValue(preview.error())},
                {"ok", CanonicalValue(false)},
                {"diagnostic_preview", MotionPathPreviewValue(*path_preview, preview_binding.value(),
                                                              &preview.error().code)},
            });
            fits = content_identity::canonical_json(response).size() <= kPreviewEnvelopeLimit;
          } catch (const std::exception &) {
            // A diagnostic is optional; preserve the original validation error.
          }
          if (fits)
            refusal.diagnostic_preview = typed_values::WriteMotionPathPreview(
                fbb, *path_preview, preview_binding.value(), &preview.error().code);
        }
        return refusal;
      }
      const auto unavailable = [] {
        return RefuseKernel(core::MakeError("motion_path_preview_unavailable"));
      };
      if (!path_preview.has_value()) return unavailable();
      try {
        CheckMotionPathPreview(*path_preview, preview_binding.value());
      } catch (const std::exception &) {
        return unavailable();
      }
      constexpr std::uint64_t kMaxExactJsonInteger = 9007199254740991ULL;
      if (!preview.value().resolved_tcp ||
          preview.value().resolved_tcp->registration_generation == 0U ||
          preview.value().resolved_tcp->registration_generation > kMaxExactJsonInteger ||
          preview.value().resolved_tcp->sequence > kMaxExactJsonInteger)
        return unavailable();
      // BATCH-050-ROWS-2 C3: the typed receipt, its digest read from it; the
      // reply's own bound (SendResponse) replaces the JSON envelope check.
      const auto path_value =
          typed_values::WriteMotionPathPreview(fbb, *path_preview, preview_binding.value(), nullptr);
      const auto receipt = typed_values::WriteMotionPreviewReceipt(
          fbb, preview.value(), *command.operation, command.operation_digest->value(), preview_binding.value(),
          path_value);
      return Ok(link::Reply::preview_motion, link::CreatePreviewMotionReply(fbb, receipt));
    }
    if (command.kind == CommandKind::kPlanPick ||
        command.kind == CommandKind::kPlanPlace) {
      auto planned = PlanPickPlace(command, composition, planning_stop_token, latched_scene);
      if (const auto *failure = std::get_if<PlanningJobFailure>(&planned))
        return Refuse(failure->error, failure->producer);
      // The job as planning finished it (its name is the sequence id).
      const bool pick = command.kind == CommandKind::kPlanPick;
      const PlanningJobSnapshot finished{
          pick ? command.pick_planning->sequence_id : command.place_planning->sequence_id, pick,
          PlanningJobState::kDone, std::make_shared<const PlanningJobOutcome>(std::move(planned))};
      const auto job = typed_values::WritePlanningJob(fbb, finished);
      if (pick)
        return Ok(link::Reply::plan_pick, link::CreatePlanPickReply(fbb, job));
      return Ok(link::Reply::plan_place, link::CreatePlanPlaceReply(fbb, job));
    }
    if (command.kind == CommandKind::kSubmit) {
      auto origin = composition.target_resolver->ValidateExecutionOrigin(
          *command.operation);
      if (!origin.ok())
        return Refuse(origin.error());
      auto *kernel = composition.active_addressed_kernel();
      const auto result = command.blend_predecessor
          ? kernel->arm_motion(*command.operation, *command.preparation_id,
                               *command.blend_predecessor, command.blend_token)
          : kernel->execute_with_preparation(*command.operation, command.preparation_id);
      if (!result.ok()) {
        ReplyRefusal refusal;
        refusal.error = result.error();
        // Active TCP: an immediate step that failed after admission
        // (`immediate_step: admitted`) carries the confirmed values too.
        if (ImmediateStepAdmitted(result.error()))
          refusal.active_tcp = WriteActiveTcpRobots(&composition, fbb);
        return refusal;
      }
      // Active TCP: the result carries every robot's confirmed Active
      // TCP and its sequence (a Set TCP's is committed when this returns).
      // `operations_change` (OD-213 P4): the operations table's counter read
      // after the acceptance; a pushed table with this counter or a later
      // one includes the accepted operation (or its retirement).
      const auto accepted = typed_values::WriteOperationAccepted(fbb, result.value());
      const auto active_tcp = WriteActiveTcpRobots(&composition, fbb);
      return Ok(link::Reply::submit,
                link::CreateSubmitReply(fbb, accepted, active_tcp,
                                        composition.active_addressed_kernel()->get_operation_change()));
    }
    if (command.kind == CommandKind::kGetRuntimeScaleControl) {
      const auto status =
          composition.active_addressed_kernel()
              ->get_runtime_scale_control(
              *command.runtime_scale_control_selector);
      if (!status.ok())
        return Refuse(status.error());
      return Ok(link::Reply::get_runtime_scale_control,
                link::CreateGetRuntimeScaleControlReply(
                    fbb, typed_values::WriteRuntimeScaleControlStatus(fbb, status.value())));
    }
    if (command.kind == CommandKind::kApplyOperationRecovery) {
      const auto result =
          composition.active_addressed_kernel()
              ->apply_operation_recovery_action(
                  *command.operation_id, *command.expected_operation_revision,
                  *command.operation_recovery);
      if (!result.ok())
        return Refuse(result.error());
      return Ok(link::Reply::apply_operation_recovery,
                link::CreateApplyOperationRecoveryReply(
                    fbb, typed_values::WriteRecoveryActionResult(fbb, result.value())));
    }
    const auto control_result =
        [&]() -> core::Result<core::OperationControlAcceptedDTO> {
      switch (command.kind) {
      case CommandKind::kReset:
        return composition.active_addressed_kernel()->reset(
            *command.control);
      case CommandKind::kStatus:
      case CommandKind::kIdentity:
      case CommandKind::kResetRobotPositionCapability:
      case CommandKind::kResetRobotPosition:
      case CommandKind::kTargets:
      case CommandKind::kQueryTarget:
      case CommandKind::kStartMockIoNodeSimulation:
      case CommandKind::kEndMockIoNodeSimulation:
      case CommandKind::kSetMockIoRunPaused:
      case CommandKind::kRegisterIoWatch:
      case CommandKind::kReadIoWatch:
      case CommandKind::kReleaseIoWatch:
      case CommandKind::kSetMockIoInput:
      case CommandKind::kSetCarriedObjectLost:
      case CommandKind::kPublishProgramBlackboard:
      case CommandKind::kQueryOperation:
      case CommandKind::kControlState:
      case CommandKind::kObservation:
      case CommandKind::kEvents:
      case CommandKind::kPreviewMotion:
      case CommandKind::kReadManualHandover:
      case CommandKind::kPreviewCapabilityCommand:
      case CommandKind::kRegisterProgramCapture:
      case CommandKind::kSubmit:
      case CommandKind::kRead:
      case CommandKind::kReadStop:
      case CommandKind::kGetOperationRecovery:
      case CommandKind::kApplyOperationRecovery:
      case CommandKind::kStop:
      case CommandKind::kStopProgramRun:
      case CommandKind::kStopProgramSelection:
      case CommandKind::kReadProgramExecutionScope:
      case CommandKind::kReadVolatileMotionTrace:
      case CommandKind::kMarkSignalRecording:
      case CommandKind::kStartProgramSelection:
      case CommandKind::kReleaseProgramSelection:
      case CommandKind::kCheckProgramNodeMotionAttention:
      case CommandKind::kReleaseHalt:
      case CommandKind::kStopAll:
      case CommandKind::kHalt:
      case CommandKind::kCellStop:
      case CommandKind::kRecognizedStop:
      case CommandKind::kReadComponentModel:
      case CommandKind::kComponentRecoveryPreflight:
      case CommandKind::kComponentAction:
      case CommandKind::kSetRuleActive:
      case CommandKind::kResetRuleActivation:
      case CommandKind::kClearOutsideChange:
      case CommandKind::kSetIoOutput:
      case CommandKind::kSetIoOutputs:
      case CommandKind::kSetRuntimeScaleControl:
      case CommandKind::kGetRuntimeScaleControl:
      case CommandKind::kPlanPick:
      case CommandKind::kPlanPlace:
      case CommandKind::kResolveAttachActiveTcp:
      case CommandKind::kReadActiveTcp:
      case CommandKind::kReadActiveTcpOrdered:
      case CommandKind::kResetActiveTcp:
      case CommandKind::kReadPlanningJob:
      case CommandKind::kCancelPlanningJob:
      case CommandKind::kReleasePlanningJob:
      case CommandKind::kCellAdmission:
        throw core::TypedError(HostGuardFailed());
      }
      throw core::TypedError(HostGuardFailed());
    }();
    if (!control_result.ok())
      return Refuse(control_result.error());
    // Only `reset` reaches here (the switch above). `operations_change`
    // (OD-213 P4): as the `submit` reply's.
    const auto accepted = typed_values::WriteOperationControlAccepted(fbb, control_result.value());
    return Ok(link::Reply::reset,
              link::CreateResetReply(fbb, accepted, composition.active_addressed_kernel()->get_operation_change()));
  }

[[nodiscard]] std::optional<core::ErrorDTO> ExecutionCommandSurface::LastReconcileError() const {
    std::lock_guard lock(reconcile_error_mutex_);
    return last_reconcile_error_;
  }

void ExecutionCommandSurface::RunReconciliationLane(std::stop_token stop_token) noexcept {
    // OD-499 (57) F11: no period. Each pass runs after a Kernel change
    // signal, a component report or the earliest time-based change it owns
    // (an adapter's `NextStateChangeAt`, a sampled recovery); the wake's
    // generation is read before the pass, so a change made during it runs
    // the next one (E6). A pass that changes nothing raises nothing, so the
    // lane then sleeps (E7).
    //
    // OD-507 P6: the pass holds no composition lock. What it uses is the
    // stable cell Kernel, which every composition shares (installed once,
    // `ExecutionCompositionAccess::addressed_kernel`) and which outlives this
    // lane: Run() joins the lane before the host detaches and destroys the
    // Kernel. Read lock-free, as the urgent links do; a composition retired
    // meanwhile keeps its engines until the Kernel reports them unused
    // (TryReleaseRetiredComposition). The result is recorded under the leaf
    // `reconcile_error_mutex_` alone.
    auto &wake = core::reconcile_wake();
    try {
      while (!stop_token.stop_requested()) {
        const auto seen = wake.Generation();
        auto *const kernel =
            composition_access_.physical_cell.load(std::memory_order_acquire)
                ? composition_access_.addressed_kernel.load(std::memory_order_acquire)
                : nullptr;
        if (kernel != nullptr) {
          auto error = [&]() -> std::optional<core::ErrorDTO> {
            const auto reconciled = kernel->reconcile_subordinate_state();
            if (!reconciled.ok()) return reconciled.error();
            // One exact Kernel claim identifies manual work, independent of
            // caller labels; browsers never trigger terminal release.
            const auto manual_settlement = kernel->reconcile_manual_operation_admission();
            if (!manual_settlement.ok()) return manual_settlement.error();
            return std::nullopt;
          }();
          std::lock_guard error_lock(reconcile_error_mutex_);
          last_reconcile_error_ = std::move(error);
        }
        // Every adapter is read and a change goes to the Kernel's cell latch
        // and the publication.
        std::optional<std::chrono::steady_clock::time_point> next_change;
        if (composition_access_.component_runtime)
          next_change = composition_access_.component_runtime->Refresh();
        wake.WaitAfter(seen, next_change, stop_token);
      }
    } catch (...) {
      const auto failure = std::current_exception();
      {
        std::lock_guard lock(reconcile_error_mutex_);
        reconciliation_lane_failure_ = failure;
      }
      reconciliation_lane_failed_.store(true, std::memory_order_release);
      WakeLanes();
    }
  }

/// Socket lanes only wait for clients; they need no periodic wakeup.
  /// Every reason to leave a lane (its stop request, a failed lane, a process
  /// stop signal) makes one of these descriptors readable.
  [[nodiscard]] int ExecutionCommandSurface::WaitForLane(const int socket,
                                                         const CommandLane command_lane,
                                                         LaneConnections &lane) const {
    lane.descriptors.clear();
    // A lane whose accept failed no longer polls its listening socket
    // (RecordAcceptFault); a negative descriptor is ignored by poll().
    const bool accepting =
        !accept_failed_[static_cast<std::size_t>(command_lane)].load(std::memory_order_acquire);
    lane.descriptors.push_back({accepting ? socket : -1, POLLIN, 0});
    lane.descriptors.push_back({lane_wake_.get(), POLLIN, 0});
    // A negative descriptor is ignored by poll().
    lane.descriptors.push_back(
        {g_stop_signal_wake_fd.load(std::memory_order_relaxed), POLLIN, 0});
    for (const auto &client : lane.waiting)
      lane.descriptors.push_back({client.get(), POLLIN, 0});
    return ::poll(lane.descriptors.data(),
                  static_cast<nfds_t>(lane.descriptors.size()), -1);
  }

/// Ends every socket-lane wait. The wake stays readable: it is raised only
  /// when this surface is stopping.
  void ExecutionCommandSurface::WakeLanes() noexcept {
    const std::uint64_t one = 1U;
    const ssize_t written = ::write(lane_wake_.get(), &one, sizeof(one));
    // The eventfd is nonblocking and stays readable after the first wake;
    // subsequent best-effort writes do not change the stopping decision.
    static_cast<void>(written);
  }

[[nodiscard]] bool ExecutionCommandSurface::LanesWoken() const noexcept {
    pollfd wake{lane_wake_.get(), POLLIN, 0};
    return ::poll(&wake, 1, 0) > 0 && (wake.revents & POLLIN) != 0;
  }

void ExecutionCommandSurface::RunObservationLane(std::stop_token stop_token) noexcept {
    const std::stop_callback wake_on_stop(stop_token,
                                          [this] { WakeLanes(); });
    LaneConnections connections(CommandLane::kObservation);
    while (!stop_token.stop_requested() && g_stop_requested == 0 &&
           !LanesWoken()) {
      int ready = -1;
      do {
        ready = WaitForLane(observation_socket_.get(), CommandLane::kObservation, connections);
      } while (ready < 0 && errno == EINTR && !stop_token.stop_requested());
      if (stop_token.stop_requested() || ready < 0 ||
          (connections.descriptors[0].revents &
           (POLLERR | POLLHUP | POLLNVAL)) != 0) {
        return;
      }
      ServeLaneTurn(observation_socket_, CommandLane::kObservation,
                    connections, stop_token);
    }
  }

// One request at a time, one request per connection; a failed socket
// retires the host.
void ExecutionCommandSurface::RunComponentLane(std::stop_token stop_token) noexcept {
    const std::stop_callback wake_on_stop(stop_token,
                                          [this] { WakeLanes(); });
    LaneConnections connections(CommandLane::kComponent);
    while (!stop_token.stop_requested() && g_stop_requested == 0 &&
           !LanesWoken()) {
      int ready = -1;
      do {
        ready = WaitForLane(component_socket_.get(), CommandLane::kComponent, connections);
      } while (ready < 0 && errno == EINTR && !stop_token.stop_requested());
      if (stop_token.stop_requested()) {
        return;
      }
      const short revents = ready < 0 ? 0 : connections.descriptors[0].revents;
      if (ready < 0 || (revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
        component_socket_failed_.store(true, std::memory_order_release);
        WakeLanes();
        return;
      }
      ServeLaneTurn(component_socket_, CommandLane::kComponent, connections,
                    stop_token);
    }
  }

// A connection waits for its request without a time limit and holds up no
// other: the lane serves whichever connection has a request, one at a time,
// the oldest first (accept order, which is connect order).
void ExecutionCommandSurface::ServeLaneTurn(const CommandSocket &socket,
                                            const CommandLane lane,
                                            LaneConnections &connections,
                                            const std::stop_token stop_token) noexcept {
    auto &waiting = connections.waiting;
    // descriptors[0..2]: listening socket and wakes; then one per waiting.
    const auto &descriptors = connections.descriptors;
    const short listening = descriptors[0].revents;
    std::optional<std::size_t> ready;
    std::size_t kept = 0U;
    for (std::size_t index = 0U; index < waiting.size(); ++index) {
      const short events = descriptors[3U + index].revents;
      if ((events & POLLIN) != 0) {
        if (!ready.has_value())
          ready = kept;
      } else if ((events & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
        // Closed or failed without a request: dropped.
        waiting[index] = FileDescriptor();
        continue;
      }
      if (kept != index)
        waiting[kept] = std::move(waiting[index]);
      ++kept;
    }
    waiting.erase(waiting.begin() + static_cast<std::ptrdiff_t>(kept),
                  waiting.end());
    if (ready.has_value()) {
      FileDescriptor client = std::move(waiting[*ready]);
      waiting.erase(waiting.begin() + static_cast<std::ptrdiff_t>(*ready));
      // An observation session waits for its next request behind the others.
      if (ServeRequest(client, lane, stop_token))
        waiting.push_back(std::move(client));
    }
    if ((listening & POLLIN) != 0)
      AcceptClient(socket, lane, waiting);
  }


void ExecutionCommandSurface::AcceptClient(const CommandSocket &socket,
                                           const CommandLane lane,
                                           std::vector<FileDescriptor> &waiting) noexcept {
    try {
      FileDescriptor client(::accept4(socket.get(), nullptr, nullptr,
                                      SOCK_CLOEXEC | SOCK_NONBLOCK));
      if (!client) {
        // No client now, or one that gave up before it was accepted.
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ||
            errno == ECONNABORTED) {
          return;
        }
        RecordAcceptFault(lane, errno);
        return;
      }
      ucred peer{};
      socklen_t peer_size = sizeof(peer);
      Require(::getsockopt(client.get(), SOL_SOCKET, SO_PEERCRED, &peer,
                           &peer_size) == 0 &&
                  peer_size == sizeof(peer) && peer.uid == ::geteuid(),
              "execution command client is not the same user");
      if (waiting.size() >= LaneClientCapacity(lane)) {
        // OD-470 (bf), C3: a full lane answers the client busy and closes it
        // (here, by `client` going out of scope); its table never grows.
        // A one-shot client sends one request packet: take it when it is
        // here, without waiting, so the close does not reset the connection
        // (one packet at most; a client's reset still leaves the answer
        // buffered).
        static_cast<void>(::recv(client.get(), nullptr, 0U, MSG_DONTWAIT | MSG_TRUNC));
        auto &fbb = ReplyBuilder();
        static_cast<void>(SendResponse(
            client.get(), fbb,
            RefuseKernel(core::MakeError("execution_command_lane_busy",
                                         core::ErrorReason::client_lane_full)),
            std::nullopt));
        return;
      }
      waiting.push_back(std::move(client));
    } catch (...) {
      // A foreign or disappearing private client cannot retire the sole owner.
    }
  }

// V-H1a (OD-470 (az)): a failed accept (anything but "no client now") is an
// unexplained internal failure. It never ends the host and never pauses or
// spins a lane: the lane stops polling its listening socket (it keeps serving
// the connections it holds) and every component of the cell reports the
// latched, typed fault through the component runtime's fault hook
// (ros_managed_runtime_host.cpp, the shared-transport fault hook), so the cell
// latches and execution is blocked. It is not recovered automatically; the
// host's restart restores the lane. Cold path: allocates once.
std::size_t ExecutionCommandSurface::LaneClientCapacity(const CommandLane lane) noexcept {
    switch (lane) {
      case CommandLane::kOrdinary: return kOrdinaryLaneClientCapacity;
      case CommandLane::kObservation: return kObservationLaneClientCapacity;
      case CommandLane::kComponent: return kComponentLaneClientCapacity;
    }
    return kOrdinaryLaneClientCapacity;
  }

ExecutionCommandSurface::LaneConnections::LaneConnections(const CommandLane lane) {
    // Fixed at the lane's start: no growth while it serves (C3).
    waiting.reserve(LaneClientCapacity(lane));
    descriptors.reserve(LaneClientCapacity(lane) + 3U);
  }

void ExecutionCommandSurface::RecordAcceptFault(const CommandLane lane,
                                                const int error) noexcept {
    const auto index = static_cast<std::size_t>(lane);
    if (accept_failed_[index].exchange(true, std::memory_order_acq_rel)) return;
    const char *name = ::strerrorname_np(error);
    const char *lane_name = lane == CommandLane::kOrdinary ? "ordinary" :
        lane == CommandLane::kComponent ? "component" : "observation";
    core::Fault fault;
    fault.code = core::FaultCode::kCommunication;
    fault.reason = core::ErrorReason::command_accept_failed;
    const auto kept = link::CutToCeiling(std::strerror(error), link::kExternalTextBytes);
    core::ExternalText text;
    text.text = std::string(kept.text);
    text.cut = kept.cut;
    fault.external_text = std::move(text);
    core::LogLine(core::LogSeverity::kError,
                  std::string("execution command accept failed on the ") + lane_name +
                      " lane (" + (name != nullptr ? name : "unknown") + ")",
                  "execution_command_accept_failed");
    std::shared_ptr<const core::Fault> none;
    if (composition_access_.command_accept_fault.compare_exchange_strong(
            none, std::make_shared<const core::Fault>(std::move(fault))))
      core::NotifyComponentChange();  // every component's fault (OD-499 (57) F11)
  }

bool ExecutionCommandSurface::ServeRequest(FileDescriptor &client,
                                           const CommandLane lane,
                                           const std::stop_token stop_token) noexcept {
    const bool ordinary = lane == CommandLane::kOrdinary;
    try {
      {
        // Not zeroed: only the `count` received bytes are ever read.
        std::array<char, kMaximumPacketBytes> buffer;
        iovec vector{buffer.data(), buffer.size()};
        msghdr message{};
        message.msg_iov = &vector;
        message.msg_iovlen = 1U;
        ssize_t count = -1;
        do {
          count = ::recvmsg(client.get(), &message, 0);
        } while (count < 0 && errno == EINTR);
        auto &fbb = ReplyBuilder();
        ReplyOutcome response;
        // A cell-admission command's name (a schema enum name, static).
        std::optional<std::string_view> cell_admission_command;
        std::shared_ptr<core::IIoSignalService> actual_retired_service;
        std::optional<std::pair<DeferredLane *, Command>> deferred;
        // OD-499 (48): a held `read_stop` goes to the held Stop reads.
        bool hold_stop_read = false;
        std::optional<std::pair<core::StopEventId, bool>> held_stop_read;
        if (count <= 0 || (message.msg_flags & MSG_TRUNC) != 0) {
          response =
              RefuseKernel(core::MakeError("execution_command_invalid",
                                           core::ErrorReason::frame_not_verified));
        } else {
          // OD-470 (b), (s): one typed decoder; a frame that does not
          // verify against the schema is refused before any decode.
          const auto *frame = VerifiedExecutionCommand(std::string_view(
              buffer.data(), static_cast<std::size_t>(count)));
          if (frame == nullptr) {
            response = RefuseKernel(core::MakeError("execution_command_invalid",
                                                    core::ErrorReason::frame_not_verified));
          } else try {
            const auto type = frame->command_type();
            if (type >= link::Command::cell_admission_get &&
                type <= link::Command::cell_admission_publish_operator_alarm_attention)
              cell_admission_command = std::string_view(link::EnumNameCommand(type));
            std::optional<Command> owned;
            auto &decoded = ordinary && StopCommandDecoder::handles(type)
                                ? ThreadStopReader().decoder.decode(*frame)
                                : owned.emplace(DecodeCommand(*frame));
            const auto &cell_admission = decoded.cell_admission;
            if (cell_admission.has_value()) {
              const bool attention =
                  cell_admission->command ==
                  component_manager::detail::
                      kPublishOperatorAlarmAttentionCommand;
              if (lane == CommandLane::kObservation) {
                response = detail::CellAdmissionReply(
                    fbb, cell_admission->command,
                    core::MakeError("execution_observation_command_unsupported"));
              } else if (lane == CommandLane::kComponent && !attention) {
                response = detail::CellAdmissionReply(
                    fbb, cell_admission->command,
                    core::MakeError("execution_component_command_unsupported"));
              } else if (lane == CommandLane::kOrdinary && attention) {
                response = detail::CellAdmissionReply(
                    fbb, cell_admission->command,
                    core::MakeError("execution_ordinary_command_unsupported"));
              } else {
                // Cell admission is owned by the stable cell Kernel and never
                // reads the composition, so an Apply holding the composition
                // exclusively does not delay it.
                if (PreemptsPlanning(*cell_admission)) {
                  PreemptPlanning();
                  PreemptPlanningJobs(*cell_admission);
                }
                auto result =
                    component_manager::detail::DispatchKernelCellAdmissionRpc(
                        StableKernel(), *cell_admission,
                        &actual_retired_service);
                response = detail::CellAdmissionReply(
                    fbb, cell_admission->command, result);
              }
            } else {
              const auto &command = decoded;
              if (lane == CommandLane::kOrdinary && PreemptsPlanning(command.kind)) {
                PreemptPlanning();
                // A Stop never reaches a planning job (OD-213 (1)).
                if (command.kind == CommandKind::kResetRobotPosition)
                  planning_jobs_.Preempt(std::nullopt);
              }
              if (lane == CommandLane::kObservation &&
                  (IsStopStatusRead(command.kind) || IsPlanningJobControl(command.kind))) {
                // OD-537: the Stop's progression and a planning job's state
                // are memory-only reads of the stable Kernel and the job
                // table, never behind the composition lock.
                response = IsStopStatusRead(command.kind)
                               ? ReadStop(command, StableKernel(), fbb, hold_stop_read)
                               : PlanningJobResponse(command, fbb);
                if (hold_stop_read)
                  held_stop_read.emplace(*command.stop_event_id, *command.stop_known_complete);
              } else if (lane == CommandLane::kComponent &&
                         !IsComponentLaneCommand(command.kind)) {
                response = RefuseKernel(core::MakeError("execution_component_command_unsupported"));
              } else if (lane == CommandLane::kComponent) {
                // Always available, during a latch and a run; never waits
                // for planning or an Apply (the composition only by try_lock).
                auto &owner = StableKernel();
                response =
                    command.kind == CommandKind::kReadComponentModel
                        ? ReadComponentModelResponse(owner, fbb)
                    : command.kind == CommandKind::kComponentRecoveryPreflight
                        ? ComponentRecoveryPreflightResponse(command, fbb)
                        : ComponentActionResponse(command, fbb);
              } else if (lane == CommandLane::kObservation &&
                         command.kind != CommandKind::kObservation &&
                         command.kind != CommandKind::kReadVolatileMotionTrace) {
                response = RefuseKernel(core::MakeError("execution_observation_command_unsupported"));
              } else if (command.kind == CommandKind::kSetCarriedObjectLost) {
                // OD-537: the carried-object-lost level, memory only (no
                // composition lock).
                response = CarriedObjectLostResponse(*command.carried_object_lost_set, fbb);
                PushCarriedObjectLost(*command.carried_object_lost_set);
              } else if (IsPlanningJobControl(command.kind)) {
                // The ordinary thread can wait for a whole plan behind a
                // value publication that takes the submission lock.
                response = RefuseKernel(core::MakeError("execution_ordinary_command_unsupported"));
              } else if (IsStopStatusRead(command.kind)) {
                response = RefuseKernel(core::MakeError("execution_ordinary_command_unsupported"));
              } else if (command.kind == CommandKind::kSetRuntimeScaleControl) {
                response = RefuseKernel(core::MakeError("execution_ordinary_command_unsupported"));
              } else if (IsComponentLaneCommand(command.kind)) {
                response = RefuseKernel(core::MakeError("execution_ordinary_command_unsupported"));
              } else if (command.kind == CommandKind::kMarkSignalRecording) {
                response = MarkSignalRecording(command, fbb);
              } else if (command.kind == CommandKind::kReadVolatileMotionTrace) {
                if (ordinary)
                  deferred.emplace(&motion_trace_lane_, command);
                else
                  response = ReadVolatileMotionTrace(
                      command, AtomicResponseCapacity(client.get()), fbb);
              } else if (command.kind == CommandKind::kEvents) {
                response = EventsResponse(command, fbb);
              } else if (command.kind == CommandKind::kSetRuleActive ||
                         command.kind == CommandKind::kResetRuleActivation ||
                         command.kind == CommandKind::kClearOutsideChange) {
                response = RuleEffectResponse(command, fbb);
              } else if (command.kind == CommandKind::kSetIoOutput ||
                         command.kind == CommandKind::kSetIoOutputs) {
                // Allowed when idle and during a pause; the Kernel refuses
                // it during a latch or a rule's hold. Admitted and written
                // on the output lane when it starts there, in arrival order.
                deferred.emplace(&io_output_lane_, command);
              } else if (command.kind ==
                         CommandKind::kPublishProgramBlackboard) {
                // ACK follows synchronous exact-Run source admission and the
                // rules' evaluation of the frame, never mere socket
                // receipt or an enqueue awaiting later work.
                response = ProgramBlackboardResponse(
                    *command.blackboard_publication, StableKernel(), fbb);
              } else if (command.kind == CommandKind::kRegisterIoWatch ||
                         command.kind == CommandKind::kReadIoWatch ||
                         command.kind == CommandKind::kReleaseIoWatch) {
                // Zero-claim watches use the stable captured authority, also
                // after Run teardown has removed the physical composition.
                response = IoWatchResponse(command, StableKernel(), fbb);
              } else {
                std::shared_lock composition_lock(composition_access_.mutex);
                if (composition_access_.product() == nullptr) {
                  response = OwnerNotReadyResponse(command);
                } else if (ordinary && IsPlanningJobCommand(command.kind)) {
                  // Answered now; planned on the submission-ordered lane.
                  response = composition_access_.current == nullptr
                                 ? OwnerNotReadyResponse(command)
                                 : AcceptPlanningJob(
                                       command, *composition_access_.current, fbb);
                } else if (composition_access_.current == nullptr) {
                  if (ordinary && IsSubmissionOrdered(command.kind))
                    deferred.emplace(&submission_ordered_lane_, command);
                  else if (ordinary && ReadsManagerScene(command.kind))
                    deferred.emplace(&scene_read_lane_, command);
                  else
                    response = ExecuteLogicalProduct(command, *composition_access_.product(), fbb);
                } else if (lane == CommandLane::kObservation &&
                           command.observation_cursor_supplied) {
                  composition_lock.unlock();
                  response = ObservationResponseAfter(command, client.get(),
                                                      stop_token, fbb);
                } else if (ordinary && IsSubmissionOrdered(command.kind)) {
                  deferred.emplace(&submission_ordered_lane_, command);
                } else if (ordinary && ReadsManagerScene(command.kind)) {
                  deferred.emplace(&scene_read_lane_, command);
                } else {
                  response = Execute(
                      command, *composition_access_.current,
                      composition_access_.current->projection_revision,
                      std::stop_token{}, fbb);
                  if (command.kind == CommandKind::kReset && Accepted(response)) {
                    PreemptPlanning();
                    planning_jobs_.Preempt(std::nullopt);
                  }
                }
              }
            }
          } catch (const std::exception &error) {
            // A handler may have thrown in the middle of a write.
            fbb.Clear();
            const auto failure = ExecutionCommandExceptionError(error);
            response = cell_admission_command.has_value()
                           ? detail::CellAdmissionReply(fbb, *cell_admission_command, failure, "kernel")
                           : RefuseKernel(failure);
          }
        }
        // Core and composition scopes have unwound. Only a real source
        // teardown requests work; unchanged readiness heartbeats stay inert.
        if (auto runtime = std::dynamic_pointer_cast<HostIoSignalRuntime>(actual_retired_service))
          runtime->RequestRuleEvidenceProcessing();
        if (held_stop_read.has_value()) {
          if (HoldStopRead(client, held_stop_read->first, held_stop_read->second)) return false;
          response = RefuseKernel(core::MakeError("execution_command_lane_busy",
                                                  core::ErrorReason::held_stop_read_lane_full));
        }
        if (deferred.has_value()) {
          // The composition lock is released: the deferred lane takes its own
          // while it executes.
          auto &[deferred_lane, deferred_command] = *deferred;
          if (EnqueueDeferred(*deferred_lane, client,
                              std::move(deferred_command))) {
            return false;
          }
          response = RefuseKernel(core::MakeError(deferred_lane->busy_code));
        }
        const auto refused_command =
            cell_admission_command.has_value()
                ? std::optional<link::RefusedCommand>(detail::CellAdmissionRefusedCommand(*cell_admission_command))
                : std::nullopt;
        return SendResponse(client.get(), fbb, response, refused_command) &&
               lane == CommandLane::kObservation;
      }
    } catch (...) {
      // A malformed/disappearing private client cannot retire the sole owner.
    }
    return false;
  }

bool ExecutionCommandSurface::SendResponse(
      const int client, flatbuffers::FlatBufferBuilder &fbb, const ReplyOutcome &response,
      const std::optional<link::RefusedCommand> cell_admission_command) const {
    auto bytes = typed_values::FinishExecutionReply(fbb, response);
    if (bytes.size() > AtomicResponseCapacity(client)) {
      fbb.Clear();
      ReplyRefusal oversized;
      oversized.error = core::MakeError("execution_command_response_oversized",
                                        core::ErrorReason::member_over_capacity);
      oversized.producer = "kernel";
      oversized.refused_command = cell_admission_command;
      bytes = typed_values::FinishExecutionReply(fbb, oversized);
    }
    // V-H1b (OD-470 (az)): never waits for the client. A reply that does not
    // fit (the client stopped reading its earlier replies) closes the client;
    // a client already gone is closed too.
    ssize_t sent = -1;
    do {
      sent = ::send(client, bytes.data(), bytes.size(),
                    MSG_NOSIGNAL | MSG_DONTWAIT);
    } while (sent < 0 && errno == EINTR);
    // OD-521 (1): the refusal's History records go after it, each with the
    // event stream's failure deadline (History unreachable or full behaves
    // the same everywhere).
    if (const auto *refusal = std::get_if<ReplyRefusal>(&response))
      for (const auto &record : refusal->history) record->Write(ExecutionEventStream::kSendDeadline);
    if (sent == static_cast<ssize_t>(bytes.size())) return true;
    if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
        !client_not_reading_logged_.exchange(true, std::memory_order_relaxed))
      core::LogLine(core::LogSeverity::kWarning,
                    "execution command client closed: its reply did not fit "
                    "(the client does not read its replies)",
                    "execution_command_client_not_reading");
    return false;
  }

/// Lane and ordering contract of the execution sockets.
  ///
  /// Every ordinary, control and component connection carries one request and
  /// its response, so a client that needs A before B already waits for A's
  /// response; requests on different connections or sockets are ordered by
  /// nothing but the owner fences below, never by arrival. Each socket's
  /// thread handles one request at a time, from whichever connection has
  /// sent one (oldest connection first); a connection that has not sent its
  /// request yet waits without a time limit and holds up no other.
  ///
  /// - Control socket: Stop, Program Stop, Program-selection Stop, full and
  ///   malformed Stop, plus Stop status, the carried-object-lost level, the
  ///   read, cancel and release of one planning job and the speed hand-off to
  ///   the runtime-scale lane. It never takes the
  ///   composition lock, so neither planning, an Apply nor a component
  ///   request delays it. Each request is a bounded in-memory step.
  /// - Component socket: component actions (plain and recover-enable), their
  ///   recovery preflight, the component model and the operator-alarm
  ///   attention heartbeat. Its own thread, one request at a time; it
  ///   takes the composition only by try_lock, so an Apply never delays it.
  /// - Ordinary socket: operation controls (Reset,
  ///   acknowledgement), events, reads, Program selection and capture, cell
  ///   admission and recovery. It never waits for planning, submission
  ///   ordering, a Manager round trip or an output write; those go to
  ///   deferred lanes.
  /// - Submission-ordered lane: requests whose Kernel entry takes submission
  ///   ordering (IsSubmissionOrdered), pick/place planning jobs among them:
  ///   their client is answered at accept, the outcome is read from the job
  ///   table (PlanningJobTable) on the observation socket. One worker,
  ///   FIFO in host enqueue order, one in flight. A completed client send is
  ///   not an enqueue receipt.
  /// - Scene-read lane: projections that first read the live Scene revision
  ///   from Manager (ReadsManagerScene). One worker, FIFO.
  /// - Output lane: `set_io_output`, manual and Program alike. One worker,
  ///   FIFO in host enqueue order, one in flight; the Kernel admits each
  ///   write when it starts, and a started write completes.
  /// - Motion-trace lane: `read_volatile_motion_trace` from the ordinary
  ///   socket. One worker, FIFO; it copies the volatile ring under the
  ///   trace's own lock (memory only), then encodes and writes the snapshot
  ///   file holding no lock that execution takes.
  ///
  /// Cross-lane fences: Reset and recovery name the exact operation
  /// revision, Stop id and generation they act on, and their
  /// clients issue them only after reading that state on the control or
  /// component socket. A stale name is refused (the Program owner also
  /// refuses a cycle Reset while its Stop is not terminal); a Kernel Reset of
  /// a participant still stopping hard-stops it first, so no ordering of the
  /// sockets lets Reset restart motion or release a newer Stop. Alarm
  /// attention is fenced by host boot and monotonic generation
  /// and evaluated at admission only by age, so admission on another lane
  /// observes either the previous or the new publication, both valid. Event
  /// pages are journal-sequence ordered.
  [[nodiscard]] core::ResourceAddressedExecutionKernel &ExecutionCommandSurface::StableKernel() const {
    auto *const owner = composition_access_.addressed_kernel.load();
    Require(owner != nullptr,
            "stable addressed execution Kernel is not installed");
    return *owner;
  }

[[nodiscard]] ReplyOutcome
  ExecutionCommandSurface::OwnerNotReadyResponse(const Command &command) const {
    link::ErrorDetailsKernelRefusalT details;
    if (command.kind == CommandKind::kResetRobotPosition)
      details.effect_disposition =
          link::ErrorDetailsInvalidRequestEffectDisposition::known_no_effect;
    auto outcome = RefuseKernel(
        core::MakeError("execution_owner_not_ready", std::move(details)));
    // An identity read names the admission generation beside the refusal.
    if (command.kind == CommandKind::kIdentity)
      std::get<ReplyRefusal>(outcome).admission_generation =
          StableKernel().GetAuthoringAdmission().admission_generation.value();
    return outcome;
  }

[[nodiscard]] bool ExecutionCommandSurface::EnqueueDeferred(DeferredLane &lane, FileDescriptor &client,
                                     Command command) {
    {
      std::lock_guard lock(lane.mutex);
      const auto pending =
          lane.queue.size() + (lane.in_flight.has_value() ? 1U : 0U);
      if (pending >= kMaximumPendingDeferredCommands) {
        return false;
      }
      lane.queue.push_back(PendingDeferredCommand{
          std::move(client), std::move(command), std::stop_source{}});
    }
    lane.ready.notify_one();
    return true;
  }

[[nodiscard]] bool ExecutionCommandSurface::EnqueueUrgentDeferred(DeferredLane &lane,
                                                                const UrgentReplyHandle handle,
                                                                Command command) {
    {
      std::lock_guard lock(lane.mutex);
      const auto pending =
          lane.queue.size() + (lane.in_flight.has_value() ? 1U : 0U);
      if (pending >= kMaximumPendingDeferredCommands) {
        return false;
      }
      lane.queue.push_back(PendingDeferredCommand{
          FileDescriptor(), std::move(command), std::stop_source{}, handle});
    }
    lane.ready.notify_one();
    return true;
  }

/// Cancels every advisory planning query already accepted, executing or
  /// queued; a queued one then reaches the Kernel already cancelled. Only
  /// planning consults the token: a queued submit or read is unaffected, and
  /// a pick/place planning job plans with its own source (PreemptPlanningJobs).
  /// Called before a Stop or a component-lifecycle cell-admission claim is
  /// dispatched and after a Reset is accepted; none waits for the cancelled
  /// planning to return. (The Kernel's own
  /// Reset of a participant additionally preempts that participant's preview
  /// before taking its lifecycle lock.)
  void ExecutionCommandSurface::PreemptPlanning() noexcept {
    std::lock_guard lock(submission_ordered_lane_.mutex);
    for (auto &pending : submission_ordered_lane_.queue) {
      pending.cancellation.request_stop();
    }
    if (submission_ordered_lane_.in_flight.has_value()) {
      submission_ordered_lane_.in_flight->request_stop();
    }
  }

void ExecutionCommandSurface::PreemptPlanningJobs(
    const component_manager::detail::KernelCellAdmissionRpcPacket
        &packet) noexcept {
  // A Program Reset claim ends its run: that run's jobs are released.
  const auto *reset = std::get_if<
      component_manager::detail::ProgramResetClaimAcquireRequest>(&packet.request);
  planning_jobs_.Preempt(reset != nullptr
                             ? reset->program_cycle_status.program_run_id
                             : std::optional<core::ProgramRunNumber>{});
}

ReplyOutcome ExecutionCommandSurface::AcceptPlanningJob(
    const Command &command, Composition &composition, flatbuffers::FlatBufferBuilder &fbb) {
  if (!composition.pick_place_planning_owner) {
    return RefuseKernel(core::MakeError("pick_place_planning_owner_unavailable"));
  }
  const bool pick = command.kind == CommandKind::kPlanPick;
  const auto &approach = pick ? command.pick_planning->approach_operation
                              : command.place_planning->approach_operation;
  auto accepted = planning_jobs_.Accept(
      pick ? command.pick_planning->sequence_id
           : command.place_planning->sequence_id,
      pick, approach.program_run_id);
  if (!accepted.ok())
    return RefuseKernel(accepted.error());
  auto queued = command;
  queued.planning_job_ticket = accepted.value().ticket;
  FileDescriptor no_client;
  if (!EnqueueDeferred(submission_ordered_lane_, no_client, std::move(queued))) {
    planning_jobs_.Withdraw(accepted.value().ticket);
    return RefuseKernel(core::MakeError(submission_ordered_lane_.busy_code));
  }
  const auto job = typed_values::WritePlanningJob(fbb, accepted.value().job);
  if (pick)
    return Ok(link::Reply::plan_pick, link::CreatePlanPickReply(fbb, job));
  return Ok(link::Reply::plan_place, link::CreatePlanPlaceReply(fbb, job));
}

ReplyOutcome ExecutionCommandSurface::PlanningJobResponse(const Command &command,
                                                          flatbuffers::FlatBufferBuilder &fbb) {
  const auto &job_id = *command.planning_job_id;
  if (command.kind == CommandKind::kReleasePlanningJob) {
    const auto released = planning_jobs_.Release(job_id);
    if (!released.ok())
    return RefuseKernel(released.error());
    return Ok(link::Reply::release_planning_job, link::CreateReleasePlanningJobReply(fbb));
  }
  const bool read = command.kind == CommandKind::kReadPlanningJob;
  const auto job = read ? planning_jobs_.Read(job_id) : planning_jobs_.Cancel(job_id);
  if (!job.ok())
    return RefuseKernel(job.error());
  const auto value = typed_values::WritePlanningJob(fbb, job.value());
  if (read)
    return Ok(link::Reply::read_planning_job, link::CreateReadPlanningJobReply(fbb, value));
  return Ok(link::Reply::cancel_planning_job, link::CreateCancelPlanningJobReply(fbb, value));
}

PlanningJobOutcome ExecutionCommandSurface::PlanPickPlace(
    const Command &command, Composition &composition, const std::stop_token planning_stop_token,
    const std::optional<core::ProjectionRevisionDTO> &latched_scene) {
  if (!composition.pick_place_planning_owner)
    return PlanningJobFailure{core::MakeError("pick_place_planning_owner_unavailable"), "kernel"};
  auto result = command.kind == CommandKind::kPlanPick
                    ? composition.pick_place_planning_owner->PlanPick(*command.pick_planning,
                                                                      planning_stop_token, latched_scene)
                    : composition.pick_place_planning_owner->PlanPlace(*command.place_planning,
                                                                       planning_stop_token, latched_scene);
  if (!result.ok()) return PlanningJobFailure{result.error(), {}};
  return std::move(result.value());
}

void ExecutionCommandSurface::RunPlanningJob(
    const Command &command, const std::stop_token lane_stop_token) noexcept {
  auto source = planning_jobs_.Begin(command.planning_job_ticket);
  if (!source.has_value()) return;  // cancelled or released while it waited
  // The job's own source alone stops its planning: its cancel, a
  // preemption, or the owner leaving. A Stop never reaches it.
  const std::stop_callback cancel_on_shutdown(
      lane_stop_token, [stop = *source]() mutable { stop.request_stop(); });
  // Only a refusal before planning (owner not ready) writes into it.
  auto &fbb = ReplyBuilder();
  std::optional<PlanningJobOutcome> planned;
  try {
    const auto outcome = WithDeferredComposition(
        command, lane_stop_token, fbb,
        [&](std::shared_lock<CompositionMutex> &, Composition &composition, const core::ProjectionRevisionDTO &,
            const std::optional<core::ProjectionRevisionDTO> &latched_scene) -> ReplyOutcome {
          planned = PlanPickPlace(command, composition, source->get_token(), latched_scene);
          return ReplyValue{};
        });
    if (!planned.has_value()) {
      const auto &refusal = std::get<ReplyRefusal>(outcome);
      planned = PlanningJobFailure{refusal.error, refusal.producer};
    }
  } catch (const std::exception &error) {
    planned = PlanningJobFailure{ExecutionCommandExceptionError(error), "kernel"};
  }
  planning_jobs_.Finish(command.planning_job_ticket, std::move(*planned));
}

ReplyOutcome ExecutionCommandSurface::MarkSignalRecording(
    const Command &command, flatbuffers::FlatBufferBuilder &fbb) const {
  const auto recorder = composition_access_.motion_trace;
  // A host without a recorder (no ROS execution lane) has no such command.
  if (!recorder)
    return RefuseKernel(core::MakeError("execution_ordinary_command_unsupported"));
  recorder->Trigger(ros2_control_execution::SignalTrigger::kOperatorMark, WallClock{}.now(), 0U, 0U, 0U,
                    command.signal_mark_reason);
  return Ok(link::Reply::mark_signal_recording, link::CreateMarkSignalRecordingReply(fbb));
}

ReplyOutcome ExecutionCommandSurface::ReadVolatileMotionTrace(
    const Command &command, const std::size_t response_capacity,
    flatbuffers::FlatBufferBuilder &fbb) const {
#if defined(MANYFORGE_ROS2_CONTROL_EXECUTION_HOST)
    // An inline trace travels in the one response packet: bound it by what
    // that client socket carries atomically, less room for the envelope.
    constexpr std::size_t kInlineTraceEnvelopeBytes = 256U;
    const auto trace = composition_access_.motion_trace;
    // The page the caller asked for (its cursor was checked at decode).
    const auto cursor = command.trace_cursor.empty()
        ? ros2_control_execution::MotionTraceCursor{}
        : ros2_control_execution::MotionTraceCursor::Parse(command.trace_cursor).value();
    auto snapshot = trace
        ? trace->Snapshot(application_start_id_,
                          std::min(command.trace_allowance_bytes,
                                   response_capacity - kInlineTraceEnvelopeBytes),
                          cursor)
        : core::Result<CanonicalValue>::Err(core::MakeError("volatile_motion_trace_unavailable"));
    if (!snapshot.ok())
      return RefuseKernel(snapshot.error());
    // The collector (manyforge_ros2_control_execution) hands its snapshot
    // over in canonical form; it is read into its schema table here, at the
    // edge. Its rows (`goals`, `controller_samples`, `scale_events`) travel as
    // their canonical JSON text (json_text), the size the recorder bounded,
    // so the reply stays within the envelope above; what does not fit is
    // read by the next page (`next_cursor`).
    namespace sj = link::schema_json;
    static const int table = sj::TableIndex("VolatileMotionTrace");
    const flatbuffers::Offset<link::VolatileMotionTrace> inline_trace(
        sj::FromCanonicalValue(fbb, table, snapshot.value()).o);
    return Ok(link::Reply::read_volatile_motion_trace,
              link::CreateReadVolatileMotionTraceReply(fbb, inline_trace));
#else
    (void)command;
    (void)response_capacity;
    (void)fbb;
    return RefuseKernel(core::MakeError("volatile_motion_trace_unavailable"));
#endif
  }

[[nodiscard]] ReplyOutcome
  ExecutionCommandSurface::DeferredResponse(const Command &command, const std::stop_token cancellation,
                   const std::stop_token lane_stop_token, flatbuffers::FlatBufferBuilder &fbb) {
    return WithDeferredComposition(
        command, lane_stop_token, fbb,
        [&](std::shared_lock<CompositionMutex> &composition_lock, Composition &composition,
            const core::ProjectionRevisionDTO &projection,
            const std::optional<core::ProjectionRevisionDTO> &latched_scene) {
          if (command.kind == CommandKind::kResetRobotPosition || command.kind == CommandKind::kResetActiveTcp)
            return ResetEffectResponse(command, composition_lock, cancellation, fbb);
          return Execute(command, composition, projection, cancellation, fbb, latched_scene);
        });
  }

template <class Body>
[[nodiscard]] ReplyOutcome
  ExecutionCommandSurface::WithDeferredComposition(const Command &command, const std::stop_token lane_stop_token,
                                                   flatbuffers::FlatBufferBuilder &fbb, Body &&run) {
    const ResetCapabilityMarkAfterUnlock reset_mark{command.kind == CommandKind::kResetRobotPosition};
    std::shared_lock composition_lock(composition_access_.mutex);
    if (composition_access_.product() == nullptr)
      return OwnerNotReadyResponse(command);
    if (composition_access_.current == nullptr)
      return ExecuteLogicalProduct(command, *composition_access_.product(), fbb);
    auto projection = composition_access_.current->projection_revision;
    const auto scene = composition_access_.current->scene_authority_proxy;
    if (ReadsManagerScene(command.kind) && scene != nullptr) {
      const auto generation =
          composition_access_.current->publication_generation;
      // Manager may be waiting to replace this composition. Never retain
      // its lock across a request back to Manager. The shared proxy
      // outlives the unlocked read; only the exact captured publication may
      // consume its result.
      composition_lock.unlock();
      projection = scene->CurrentProjectionRevision(lane_stop_token);
      composition_lock.lock();
      Require(composition_access_.current != nullptr &&
                  composition_access_.current->publication_generation ==
                      generation &&
                  composition_access_.current->scene_authority_proxy == scene,
              "execution identity changed during Scene read");
    }
    // OD-420 (A): a preview's or pick/place plan's before-planning scene
    // latch is a Manager round trip; it runs first, with the composition
    // lock released (as the Scene read above), and planning uses its
    // revision. The synchronizer is shared, so it outlives the unlocked call.
    std::optional<core::ProjectionRevisionDTO> latched_scene;
    if (LatchesSceneBeforePlanning(command.kind) &&
        composition_access_.current->runtime != nullptr &&
        composition_access_.current->runtime->planning_scene_synchronizer != nullptr) {
      const auto generation = composition_access_.current->publication_generation;
      const auto synchronizer =
          composition_access_.current->runtime->planning_scene_synchronizer;
      composition_lock.unlock();
      auto latched = synchronizer->SynchronizeBeforePlanning();
      composition_lock.lock();
      Require(composition_access_.current != nullptr &&
                  composition_access_.current->publication_generation == generation &&
                  composition_access_.current->runtime != nullptr &&
                  composition_access_.current->runtime->planning_scene_synchronizer ==
                      synchronizer,
              "execution identity changed during the before-planning scene latch");
      if (!latched.ok())
        return RefuseKernel(latched.error());
      latched_scene = std::move(latched.value());
    }
    return run(composition_lock, *composition_access_.current, projection, latched_scene);
  }

void ExecutionCommandSurface::RunDeferredLane(DeferredLane &lane,
                       const std::stop_token stop_token) noexcept {
    for (;;) {
      std::optional<PendingDeferredCommand> pending;
      {
        std::unique_lock lock(lane.mutex);
        // On a stop request the wait returns its predicate, so a non-empty
        // queue must be told apart from "work to do".
        if (!lane.ready.wait(lock, stop_token,
                             [&lane] { return !lane.queue.empty(); }) ||
            stop_token.stop_requested()) {
          // Closing the queued clients is their answer: the owner is leaving.
          lane.queue.clear();
          return;
        }
        pending.emplace(std::move(lane.queue.front()));
        lane.queue.pop_front();
        lane.in_flight = pending->cancellation;
      }
      if (IsPlanningJobCommand(pending->command.kind)) {
        // Its client was answered at accept; the outcome goes to the job.
        RunPlanningJob(pending->command, stop_token);
        std::lock_guard lock(lane.mutex);
        lane.in_flight.reset();
        continue;
      }
      const std::stop_callback cancel_on_shutdown(
          stop_token, [source = pending->cancellation]() mutable {
            source.request_stop();
          });
      try {
        auto &fbb = ReplyBuilder();
        ReplyOutcome response;
        try {
          // Diagnostic encoding and disk I/O never retain a composition or
          // command lock. An output write uses only the stable Kernel and
          // the cell's component runtime, which outlive every composition,
          // so an Apply never delays it; the Kernel admits it now, at its
          // start; a Stop before the send prevents the write, and a sent
          // write completes with its real result (the component's write
          // Stop epoch, `WriteOutputs`).
          // A speed change uses only the stable Kernel too (OD-414).
          response =
              pending->command.kind == CommandKind::kReadVolatileMotionTrace
                  ? ReadVolatileMotionTrace(
                        pending->command,
                        AtomicResponseCapacity(pending->client.get()), fbb)
              : pending->command.kind == CommandKind::kSetIoOutput
                  ? SetIoOutputResponse(pending->command, StableKernel(), fbb)
              : pending->command.kind == CommandKind::kSetIoOutputs
                  ? SetIoOutputsResponse(pending->command, StableKernel(), fbb)
              : pending->command.kind == CommandKind::kSetRuntimeScaleControl
                  ? SetRuntimeScaleControlResponse(pending->command, StableKernel(), fbb)
                  : DeferredResponse(pending->command,
                                     pending->cancellation.get_token(),
                                     stop_token, fbb);
        } catch (const std::exception &error) {
          // A handler may have thrown in the middle of a write.
          fbb.Clear();
          const auto failure = ExecutionCommandExceptionError(error);
          response = RefuseKernel(failure);
        }
        {
          std::lock_guard lock(lane.mutex);
          lane.in_flight.reset();
        }
        // OD-541 (3): an urgent link's speed change is answered there, once,
        // without waiting; the link's descriptor is never moved or closed.
        if (pending->urgent.has_value())
          SendUrgentReply(pending->urgent->link, pending->urgent->request_seq, fbb, response);
        else
          static_cast<void>(
              SendResponse(pending->client.get(), fbb, response, std::nullopt));
      } catch (...) {
        // A disappearing private client cannot retire the sole owner.
        std::lock_guard lock(lane.mutex);
        lane.in_flight.reset();
      }
    }
  }

void RunManagedExecutionCommandSurface(
    ManagedExecutionSurfaceControl &control,
    const std::stop_token stop_token) noexcept {
  try {
    Require(control.composition_access != nullptr &&
                control.manager_liveness_admission != nullptr && control.request_keys != nullptr &&
                control.application_start_id.value != 0U,
            "managed execution command surface configuration is incomplete");
    ExecutionCommandSurface surface(
        control.run_root, *control.composition_access,
        *control.manager_liveness_admission, control.application_start_id,
        control.manager_run_root, *control.request_keys, control.urgent_links);
    // OD-589: the event subscriptions outlive the surface; it lends its
    // reads while it runs.
    if (control.event_sessions != nullptr) {
      const auto start_id = core::FormatApplicationStartId(control.application_start_id);
      control.event_sessions->Start(control.run_root, std::string_view(start_id.data(), 16U),
                                    control.manager_run_root);
      control.event_sessions->Attach(surface);
    }
    // Unpublish the surface before it is destroyed, also when Run throws.
    struct Unpublish final {
      ManagedExecutionSurfaceControl &control;
      ~Unpublish() {
        std::unique_lock lock(control.state_mutex);
        control.surface = nullptr;
        // Pushes that took the surface before it went end without waiting on
        // anything; none starts after this point.
        control.state_changed.wait(lock, [&] { return control.io_anomaly_pushes_running == 0U; });
      }
    } const unpublish{control};
    // At the surface's end (also when Run throws), before it is destroyed.
    struct HandOff final {
      HostEventSessions *sessions;
      ~HandOff() {
        if (sessions != nullptr) sessions->HandOff();
      }
    } const hand_off{control.event_sessions};
    {
      std::lock_guard lock(control.state_mutex);
      control.surface = &surface;
      control.ready = true;
    }
    control.state_changed.notify_all();
    static_cast<void>(surface.Run(stop_token));
  } catch (...) {
    {
      std::lock_guard lock(control.state_mutex);
      control.failure = std::current_exception();
    }
    control.state_changed.notify_all();
  }
}

void PreemptManagedExecutionSurfacePlanning(
    ManagedExecutionSurfaceControl &control,
    const component_manager::detail::KernelCellAdmissionRpcPacket
        &packet) noexcept {
  std::lock_guard lock(control.state_mutex);
  if (control.surface != nullptr) {
    control.surface->PreemptPlanning();
    control.surface->PreemptPlanningJobs(packet);
  }
}

void PushManagedExecutionSurfaceIoAnomalyCounters(ManagedExecutionSurfaceControl &control,
                                                  const std::string &component_id) noexcept {
  // The control's lock only counts the push in (memory only); the push itself
  // takes the model, publisher and kernel locks with no other lock held. The
  // surface is not destroyed while the count is above zero.
  ExecutionCommandSurface *surface = nullptr;
  {
    std::lock_guard lock(control.state_mutex);
    surface = control.surface;
    if (surface != nullptr) ++control.io_anomaly_pushes_running;
  }
  if (surface == nullptr) return;
  surface->PushIoAnomalyCounters(component_id);
  {
    std::lock_guard lock(control.state_mutex);
    --control.io_anomaly_pushes_running;
  }
  control.state_changed.notify_all();
}

} // namespace manyforge::roboplan_backend::host_detail
