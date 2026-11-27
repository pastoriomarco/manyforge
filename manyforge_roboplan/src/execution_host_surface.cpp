#include <manyforge_core/io_signal_descriptor.hpp>
#include <manyforge_content_identity/content_identity.hpp>
#include "execution_host_surface.hpp"
#include <manyforge_core/process_diagnostics.hpp>
#include "direct_control_manual_runs.hpp"
#if defined(MANYFORGE_ROS2_CONTROL_EXECUTION_HOST)
#include <manyforge_ros2_control_execution/volatile_motion_trace.hpp>
#include "io_provider_lifecycle_product.hpp"
#endif
#include "execution_host_responses.hpp"
#include "cell_admission_command_codec.hpp"
#include "sealed_program_execution_capture.hpp"
#include "host_io_signal_runtime.hpp"
#include "bound_io_changed_outside.hpp"
#include <manyforge_roboplan/io_output_writer.hpp>
#include <manyforge_core/tcp_selector_codec.hpp>
#include <manyforge_deployment/program_binding.hpp>
#include <manyforge_deployment/program_binding_compiler.hpp>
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
#include <thread>

namespace manyforge::roboplan_backend::host_detail {

namespace {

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
CanonicalValue
CarriedObjectLostResponse(const CarriedObjectLostSetRequest &request) {
  std::optional<HostCarriedObjectLostSignals::Loss> loss;
  if (request.level)
    loss = HostCarriedObjectLostSignals::Loss{
        request.controllable_component_id, request.command_target_id,
        *request.carried_object_attachment_id, *request.scene_resource_id,
        request.set_key, *request.loss_event_id};
  const auto refused = host_carried_object_lost_signals().Publish(
      request.controllable_component_id, request.command_target_id,
      std::move(loss));
  return CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
      {"command", CanonicalValue("set_carried_object_lost")},
      {"level", CanonicalValue(request.level)},
      {"ok", CanonicalValue(true)},
      // The level is recorded either way; a refused delivery is reported.
      {"publication_error",
       refused ? ErrorValue(*refused) : CanonicalValue(nullptr)},
  });
}

/// The last loss per gripper and key (coalescing).
CanonicalValue CarriedObjectLastLossesValue() {
  CanonicalValue::Array rows;
  for (const auto &last : host_carried_object_lost_signals().LastLosses())
    rows.emplace_back(CanonicalValue::Object{
        {"command_target_id", CanonicalValue(last.command_target_id.value())},
        {"controllable_component_id",
         CanonicalValue(last.controllable_component_id.value())},
        {"loss_event_id", CanonicalValue(last.loss_event_id)},
        {"set_key", CanonicalValue(last.set_key)},
    });
  return CanonicalValue(std::move(rows));
}

/// Every lost attachment of this host.
CanonicalValue CarriedObjectLostSignalsValue() {
  CanonicalValue::Array rows;
  for (const auto &loss : host_carried_object_lost_signals().Losses())
    rows.emplace_back(CanonicalValue::Object{
        {"carried_object_attachment_id",
         CanonicalValue(loss.carried_object_attachment_id)},
        {"command_target_id", CanonicalValue(loss.command_target_id.value())},
        {"controllable_component_id",
         CanonicalValue(loss.controllable_component_id.value())},
        {"lost", CanonicalValue(true)},
        {"loss_event_id", CanonicalValue(loss.loss_event_id)},
        {"scene_resource_id", CanonicalValue(loss.scene_resource_id)},
        {"set_key", loss.set_key ? CanonicalValue(*loss.set_key)
                                 : CanonicalValue(nullptr)},
        {"signal_name",
         CanonicalValue(deployment::CarriedObjectLostSignalName(
             loss.command_target_id.value()))},
    });
  return CanonicalValue(std::move(rows));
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
      core::ApplicationStartId selected_application_start_id)
      : run_root(std::move(selected_run_root)),
        composition_access(selected_composition_access),
        manager_liveness_admission(selected_manager_liveness_admission),
        application_start_id(selected_application_start_id) {}

ExecutionCommandSurface::ExecutionCommandSurface(
      std::filesystem::path run_root,
      ExecutionCompositionAccess &composition_access,
      component_manager::detail::ManagerLivenessCommandAdmission
          &manager_liveness_admission,
      core::ApplicationStartId application_start_id)
      : application_start_id_(application_start_id),
        start_id_text_(core::FormatApplicationStartId(application_start_id).data(), 16U),
        composition_access_(composition_access),
        manager_liveness_admission_(manager_liveness_admission),
        host_lock_(run_root), command_socket_(run_root, kSocketFileName),
        control_socket_(run_root, kControlSocketFileName),
        observation_socket_(run_root, kObservationSocketFileName),
        component_socket_(run_root, kComponentSocketFileName),
        event_stream_socket_(run_root, kEventStreamSocketFileName),
        engine_link_socket_(run_root, engine_link::kExecutionEngineSocketName),
        engine_link_(engine_link::kExecutionHostReceiver, start_id_text_,
                     [this](engine_link::Request request) {
                       RouteEngineRequest(std::move(request));
                     }),
        engine_facts_(
            EngineFactSource(),
            engine_facts::Sink{
                [this](const std::uint64_t id, CanonicalValue::Object value) {
                  return engine_link_.SendAccepted(id, std::move(value));
                },
                [this](const std::uint64_t id, CanonicalValue::Object value) {
                  return engine_link_.SendResult(id, std::move(value));
                },
                [this](const std::uint64_t id, engine_link::LinkError error) {
                  return engine_link_.SendRefusal(id, std::move(error));
                },
                [this](std::string fact, CanonicalValue::Object subject,
                       CanonicalValue::Object value) {
                  return engine_link_.SendFact(std::move(fact), std::move(subject),
                                               std::move(value));
                }},
            core::execution_event_change_signal()),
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
                [this](const std::uint64_t run) { engine_facts_.CloseRun(run); }},
            core::execution_event_change_signal()),
        engine_router_(
            engine_routing::EngineRequestRouter::Sink{
                // S1.6: every answer goes through the facts' one FIFO, so a
                // request's facts precede its result (ordering R1, R2).
                [this](const std::uint64_t id, CanonicalValue::Object value) {
                  engine_facts_.Accepted(id, std::move(value));
                  return true;
                },
                [this](const std::uint64_t id, CanonicalValue::Object value) {
                  engine_facts_.Result(id, std::move(value));
                  return true;
                },
                [this](const std::uint64_t id, engine_link::LinkError error) {
                  engine_facts_.Refusal(id, std::move(error));
                  return true;
                },
                // O10: the device's component fault, published by the host
                // tick (the reconciliation lane's Refresh).
                [this](const std::string &component_id) {
                  composition_access_.engine_line_stalls->Mark(component_id);
                },
                [this](const std::string &component_id) {
                  composition_access_.engine_line_stalls->Clear(component_id);
                }},
            engine_elements_.Handlers(),
            engine_routing::PlannerPoolWorkers()) {
    engine_elements_.Attach(engine_router_);
    if (!lane_wake_) {
      FailErrno("create execution lane wake");
    }
  }

int ExecutionCommandSurface::Run(const std::stop_token stop_token) {
    const std::stop_callback wake_on_stop(stop_token, [this] { WakeLanes(); });
    std::jthread control_thread([this](std::stop_token stop_token) {
      ::pthread_setname_np(::pthread_self(), "mf_control_lane");
      RunControlLane(stop_token);
    });
    // Speed changes from both sockets; never behind planning, Submit or disk.
    std::jthread runtime_scale_thread([this](std::stop_token stop_token) {
      ::pthread_setname_np(::pthread_self(), "mf_scale_lane");
      RunDeferredLane(runtime_scale_lane_, stop_token);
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
    // Subscriber writers never take a command lane or its locks while they
    // send; a slow subscriber only lags in the journal.
    std::jthread event_stream_thread([this](std::stop_token stop_token) {
      ::pthread_setname_np(::pthread_self(), "mf_ev_accept");
      event_stream_.Run(event_stream_socket_.get(), stop_token);
    });
    // The engine's link L1: its reader never executes a line's work; its
    // writer is the link's own thread.
    std::jthread engine_link_thread([this](std::stop_token stop_token) {
      ::pthread_setname_np(::pthread_self(), "mf_engine_link");
      engine_link_.Run(engine_link_socket_.get(), stop_token);
    });
    // L1's facts (S1.6): woken by the Kernel's change signal, no period.
    engine_facts_.Start();
    // The ends of the engine's opened requests (S1.7): same signal.
    engine_elements_.Start();
    LaneConnections connections;
    while (g_stop_requested == 0 && !stop_token.stop_requested() &&
           !reconciliation_lane_failed_.load(std::memory_order_acquire)) {
      int ready = -1;
      do {
        ready = WaitForLane(command_socket_.get(), connections);
      } while (ready < 0 && errno == EINTR && g_stop_requested == 0 &&
               !stop_token.stop_requested() &&
               !reconciliation_lane_failed_.load(std::memory_order_acquire));
      if (g_stop_requested != 0 || stop_token.stop_requested() ||
          reconciliation_lane_failed_.load(std::memory_order_acquire)) {
        break;
      }
      if (ready < 0) {
        FailErrno("poll execution command socket");
      }
      const short revents = connections.descriptors[0].revents;
      ServeLaneTurn(command_socket_, CommandLane::kOrdinary, connections,
                    stop_token);
      if ((revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
        Fail("execution command socket became unavailable");
      }
      if (control_socket_failed_.load(std::memory_order_acquire)) {
        Fail("execution Stop control socket became unavailable");
      }
      if (component_socket_failed_.load(std::memory_order_acquire)) {
        Fail("execution component socket became unavailable");
      }
    }
    reconciliation_thread.request_stop();
    control_thread.request_stop();
    observation_thread.request_stop();
    component_thread.request_stop();
    submission_ordered_thread.request_stop();
    scene_read_thread.request_stop();
    io_output_thread.request_stop();
    motion_trace_thread.request_stop();
    runtime_scale_thread.request_stop();
    event_stream_thread.request_stop();
    engine_link_thread.request_stop();
    engine_elements_.Stop();
    engine_facts_.Stop();
    engine_link_thread.join();
    event_stream_thread.join();
    submission_ordered_thread.join();
    scene_read_thread.join();
    io_output_thread.join();
    motion_trace_thread.join();
    runtime_scale_thread.join();
    reconciliation_thread.join();
    control_thread.join();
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
    Require(!control_socket_failed_.load(std::memory_order_acquire),
            "execution Stop control socket became unavailable");
    Require(!component_socket_failed_.load(std::memory_order_acquire),
            "execution component socket became unavailable");
    return 0;
  }

#if defined(MANYFORGE_ROS2_CONTROL_EXECUTION_HOST)
  [[nodiscard]] CanonicalValue
  ExecutionCommandSurface::Ros2ControlTransportDiagnosticValue(Composition &composition) const {
    Require(composition.ros2_control_runtime_handle != nullptr,
            "ROS transport diagnostics have no selected observer");
    const auto sampled = composition.ros2_control_runtime_handle
                             ->gripper_transport_readiness_snapshot();
    Require(sampled.has_value(),
            "ROS transport diagnostics have no bound gripper transport");
    const auto &snapshot = *sampled;
    constexpr std::uint64_t kMaximumSafeUnsignedInteger =
        9'007'199'254'740'991ULL;
    Require(snapshot.feedback_publisher_count <= kMaximumSafeUnsignedInteger &&
                snapshot.feedback_messages_received <=
                    kMaximumSafeUnsignedInteger &&
                snapshot.feedback_samples_matched <=
                    kMaximumSafeUnsignedInteger,
            "ROS transport diagnostic counter exceeds JSON safe integer");

    CanonicalValue::Array reason_codes;
    reason_codes.reserve(snapshot.reason_codes.size());
    for (const auto &reason : snapshot.reason_codes) {
      Require(!reason.empty() && reason.size() <= kMaximumIdentityBytes,
              "ROS transport diagnostic reason is not bounded");
      reason_codes.emplace_back(CanonicalValue(reason));
    }
    return CanonicalValue(CanonicalValue::Object{
        {"command_path_ready", CanonicalValue(snapshot.command_path_ready)},
        {"configured", CanonicalValue(snapshot.configured)},
        {"feedback_messages_received",
         CanonicalValue(
             static_cast<double>(snapshot.feedback_messages_received))},
        {"feedback_path_ready", CanonicalValue(snapshot.feedback_path_ready)},
        {"feedback_publisher_count", CanonicalValue(static_cast<double>(
                                         snapshot.feedback_publisher_count))},
        {"feedback_samples_matched", CanonicalValue(static_cast<double>(
                                         snapshot.feedback_samples_matched))},
        {"ready", CanonicalValue(snapshot.ready)},
        {"reason_codes", CanonicalValue(std::move(reason_codes))},
        {"schema_version",
         CanonicalValue("manyforge.ros2_control_transport_diagnostic.v1")},
        {"state_joint_name", CanonicalValue(snapshot.state_joint_name)},
        {"state_topic", CanonicalValue(snapshot.state_topic)},
        {"transport_kind", CanonicalValue(snapshot.transport_kind)},
    });
  }

#endif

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
                          std::map<std::string, std::string> *failures) const {
    std::optional<ResolvedObservationOwner> match;
    bool ambiguous = false;
    // OD-234: a read of the held run's Binding resolves from that run's capture.
    const auto *kernel = composition.active_addressed_kernel();
    const auto held_run = kernel != nullptr ? kernel->held_program_run_resolution_context()
                                            : core::ProgramRunResolutionContext{};
    const auto inspect = [&](Composition &candidate) {
      const auto refuse = [&](std::string phase, const core::ErrorDTO *error = nullptr) {
        if (failures == nullptr)
          return;
        // `<component>.` for an arm, `<component>.<target>.` for a gripper
        // view: each target of a tool with several has its own entries.
        const auto [component_id, target_id] = candidate.owner_key();
        const auto prefix =
            component_id.value() + "." + (target_id.empty() ? std::string() : target_id + ".");
        failures->emplace(prefix + "phase", std::move(phase));
        if (error != nullptr) {
          failures->emplace(prefix + "code", error->code);
          failures->emplace(prefix + "message", error->message);
          for (const auto &[key, value] : error->details)
            failures->emplace(prefix + key, value);
        }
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
        refuse("observation_channel_missing");
        return;
      }
      const auto physical = channel->binding();
      if (!physical.value().control_path.has_value()) {
        refuse("physical_control_path_missing");
        return;
      }
      std::vector<core::RuntimeParticipantBinding> representatives;
      if (candidate.runtime != nullptr) {
        const auto configuration =
            candidate.runtime->ReadCurrentPublishedRouteConfiguration(
                physical.value().control_path->control_domain_id);
        if (!configuration.ok()) {
          refuse("current_route_read_failed", &configuration.error());
          return;
        }
        if (!configuration.value()) {
          refuse("current_route_missing");
          return;
        }
        const auto selected = candidate.runtime->ReadCurrentPhysicalParticipants(
            *configuration.value());
        if (!selected.ok()) {
          refuse("physical_participants_read_failed", &selected.error());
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
          refuse("current_route_unqualified", route.ok() ? nullptr : &route.error());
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
        refuse("sealed_target_resolution_failed", &resolved.error());
        return;
      }
      if (match.has_value()) {
        ambiguous = true;
        if (failures != nullptr)
          failures->emplace("reason", "observation_owner_ambiguous");
        return;
      }
      match.emplace(ResolvedObservationOwner{&candidate, channel, physical,
                                             resolved.value()});
    };
    inspect(composition);
    for (const auto &participant : composition.participant_compositions)
      inspect(*participant);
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
      return core::Result<core::GripperCommandStatusDTO>::Err(core::ErrorDTO{
          "gripper_feedback_unavailable",
          "target has no exact retained gripper feedback owner", {}});
    }
    try {
      return core::Result<core::GripperCommandStatusDTO>::Ok(
          component.gripper_runtime->backend()->get_gripper_status(
              observation_binding.value().command_target_id.value()));
    } catch (const std::exception &exception) {
      return core::Result<core::GripperCommandStatusDTO>::Err(core::ErrorDTO{
          "gripper_feedback_unavailable", exception.what(), {}});
    }
  }

[[nodiscard]] CanonicalValue
  ExecutionCommandSurface::FrameTransformResponse(const TargetObservationQuery &query,
                         Composition &composition) const {
    const auto &transform = *query.frame_transform;
    if (composition.scene_frame_resolver == nullptr)
      return ErrorResponse("execution_frame_transform_unavailable",
                           "cell has no installed frame resolver");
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
      return ErrorResponse("execution_frame_transform_unavailable",
                           "cell has no current retained scene projection");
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
      return CanonicalValue(CanonicalValue::Object{
          {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
          {"error", ErrorValue(resolved.error())},
          {"ok", CanonicalValue(false)},
      });
    CanonicalValue::Array evidence;
    for (const auto &digest : resolved.value().resolution_evidence_digests)
      evidence.emplace_back(digest.value());
    return CanonicalValue(CanonicalValue::Object{
        {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
        {"command", CanonicalValue("query_target")},
        {"ok", CanonicalValue(true)},
        {"target_observation",
         CanonicalValue(CanonicalValue::Object{
             {"evaluated_at_ns",
              content_identity::nonnegative_int64_value(
                  resolved.value().evaluated_at_ns)},
             {"kind", CanonicalValue("frame_transform")},
             {"pose", transform.pose_value},
             {"program_binding_id",
              CanonicalValue(query.program_binding_id.value())},
             {"resolution_evidence_digests", CanonicalValue(std::move(evidence))},
             {"scene_revision",
              SceneRevisionValue(resolved.value()
                                     .projection_binding.projection_revision
                                     .scene_revision)},
             {"schema_version",
              CanonicalValue("manyforge.target_observation.v3")},
             {"source_frame", transform.source_frame_value},
             {"target_frame", transform.target_frame_value},
             {"value", PoseValue(resolved.value().pose_in_target_frame)},
         })},
    });
  }

CanonicalValue ExecutionCommandSurface::IoSignalQueryResponse(
    const TargetObservationQuery &query, Composition &composition) const {
  const auto observed = ReadBoundIoSignal(query, composition);
  if (!observed.ok())
    return ErrorResponse(observed.error().code, observed.error().message,
                         observed.error().details);
  return IoSignalResponse(query, observed.value(), "query_target");
}

core::Result<core::IoSignalObservationDTO> ExecutionCommandSurface::ReadBoundIoSignal(
    const TargetObservationQuery &query, Composition &composition) const {
  using Reply = core::Result<core::IoSignalObservationDTO>;
  if (!composition.io_signal_service)
    return Reply::Err({"io_signal_service_unavailable",
                      "current activation has no installed I/O service", {}});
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
    Require(peer != nullptr, "I/O query has a missing component view");
    find(*peer);
  }
  if (!binding || binding->value().retained_bundle_id !=
                      composition.bundle->retained_bundle_id())
    return Reply::Err({"io_signal_unbound", "I/O query has no exact current Program Binding", {}});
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
    return Reply::Err({"io_signal_unbound", "I/O query signal is not bound", {}});
  if (changed_outside) {
    if (signal->direction != core::IoSignalDirection::kOutput)
      return Reply::Err({"io_signal_direction_mismatch",
                        "changed_outside names an output signal", {}});
  } else if (signal->direction != core::IoSignalDirection::kInput)
    return Reply::Err({"io_signal_direction_mismatch",
                      "I/O query requires a separately bound input signal", {}});
  const auto observed = composition.io_signal_service->ReadSignal(
      {signal->reference.component_id, signal->reference.signal_name});
  if (!observed.ok())
    return Reply::Err(observed.error());
  if (observed.value().cursor.catalog_generation !=
          composition.publication_generation.value())
    return Reply::Err({"io_signal_catalog_stale", "I/O service differs from current activation", {}});
  const auto digest =
      core::ComputeIoSignalDescriptorDigest(observed.value().descriptor);
  if (!digest.ok())
    return Reply::Err(digest.error());
  if (digest.value() != signal->signal_descriptor_digest)
    return Reply::Err({"io_signal_catalog_stale", "I/O descriptor differs from sealed binding", {}});
  if (changed_outside) {
    return host_detail::ReadBoundChangedOutside(*composition.io_signal_service,
        observed.value(), composition.publication_generation.value());
  }
  return observed;
}

CanonicalValue ExecutionCommandSurface::MockIoInputResponse(
    const MockIoInputSetRequest &request, Composition &composition) const {
  const auto before = ReadBoundIoSignal(request.query, composition);
  if (!before.ok())
    return ErrorResponse(before.error().code, before.error().message,
                         before.error().details);
  std::shared_ptr<void> transport_admission;
  if (composition_access_.enter_transport_effect) {
    auto acquired = composition_access_.enter_transport_effect(
        before.value().descriptor.signal_id.controllable_component_id.value());
    if (!acquired.ok())
      return ErrorResponse(acquired.error().code, acquired.error().message,
                           acquired.error().details);
    transport_admission = std::move(acquired.value());
  }
  const auto changed =
      SetCompositionMockInput(composition, before.value().descriptor.signal_id,
                              request.expected_source_epoch, request.value);
  if (!changed.ok())
    return ErrorResponse(changed.error().code, changed.error().message,
                         changed.error().details);
  const auto &result = changed.value();
  auto response =
      IoSignalResponse(request.query, result.observation, "set_mock_io_input")
          .as_object();
  response.emplace_back("model_value", CanonicalValue(result.model_value));
  response.emplace_back("published_cursor",
                        result.published_cursor
                            ? IoSourceCursorValue(*result.published_cursor)
                            : CanonicalValue(nullptr));
  if (result.publication_error)
    response.emplace_back("publication_error",
                          ErrorValue(*result.publication_error));
  return CanonicalValue(std::move(response));
}

CanonicalValue ExecutionCommandSurface::IoSignalResponse(
    const TargetObservationQuery &query,
    const core::IoSignalObservationDTO &observation,
    std::string_view command) const {
  return CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
      {"command", CanonicalValue(std::string(command))},
      {"ok", CanonicalValue(true)},
      {"target_observation",
       CanonicalValue(CanonicalValue::Object{
           {"schema_version",
            CanonicalValue("manyforge.target_observation.v3")},
           {"program_binding_id",
            CanonicalValue(query.program_binding_id.value())},
           {"signal", CanonicalValue(CanonicalValue::Object{
               {"component_id", CanonicalValue(query.signal->component_id.value())},
               {"signal_name", CanonicalValue(query.signal->signal_name)}})},
           {"kind", CanonicalValue("io_signal")},
           {"evaluated_at_ns", content_identity::nonnegative_int64_value(
                                   observation.evaluated_at_ns)},
           {"value", IoSignalObservationValue(observation)}})}});
}

CanonicalValue ExecutionCommandSurface::ProgramBlackboardResponse(
    const core::IoProgramBlackboardPublicationDTO &publication,
    core::ResourceAddressedExecutionKernel &owner) const {
  if (composition_access_.prepare_program_blackboard_context) {
    const auto prepared = composition_access_.prepare_program_blackboard_context(publication.scope);
    if (!prepared.ok())
      return ErrorResponse(prepared.error().code, prepared.error().message,
                           prepared.error().details);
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
    return ErrorResponse("stale_generation", "The actual Applied Program source changed",
                         {{"reason", "program_bb_scope_stale"}});
  const auto admitted = owner.PublishProgramBlackboard(publication);
  if (!admitted.ok())
    return ErrorResponse(admitted.error().code, admitted.error().message,
                         admitted.error().details);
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
  return CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
      {"command", CanonicalValue("publish_program_bbkeys")},
      {"ok", CanonicalValue(true)},
      {"status", CanonicalValue(accepted ? "accepted" : "superseded")},
      {"program_binding_id", CanonicalValue(ack.program_binding_id.value())},
      {"active_publication_generation",
       CanonicalValue(
           static_cast<double>(ack.active_publication_generation.value()))},
      {"cycle_generation",
       CanonicalValue(static_cast<double>(ack.cycle_generation))},
      {"program_run_id", RunValue(ack.program_run_id)},
      {"source_epoch", CanonicalValue(ack.source_epoch.value())},
      {"accepted_sequence",
       ack.accepted_sequence
           ? CanonicalValue(std::to_string(*ack.accepted_sequence))
           : CanonicalValue(nullptr)}});
}

CanonicalValue ExecutionCommandSurface::MockRunPauseResponse(
    const core::ProgramRunMockSimulationPauseRequestDTO& request,
    core::ResourceAddressedExecutionKernel& owner) const {
  const auto accepted = owner.SetProgramRunMockSimulationPaused(request);
  if (!accepted.ok()) return ErrorResponse(accepted.error().code, accepted.error().message, accepted.error().details);
  const auto& scope = request.scope;
  CanonicalValue::Array held_nodes;
  held_nodes.reserve(request.held_node_instance_ids.size());
  for (const auto& id : request.held_node_instance_ids)
    held_nodes.emplace_back(id.value());
  return CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
      {"command", CanonicalValue("set_mock_io_run_paused")}, {"ok", CanonicalValue(true)},
      {"program_binding_id", CanonicalValue(scope.program_binding_id.value())},
      {"claim_generation", CanonicalValue(static_cast<double>(scope.claim_generation.value()))},
      {"program_run_id", CanonicalValue(static_cast<double>(scope.program_run_id.value()))},
      {"run_revision", CanonicalValue(std::to_string(request.run_revision))},
      {"paused", CanonicalValue(request.paused)},
      {"held_node_instance_ids", CanonicalValue(std::move(held_nodes))}});
}

CanonicalValue ExecutionCommandSurface::MockNodeSimulationResponse(
    const core::ProgramNodeMockSimulationScopeDTO& requested_scope,
    const std::vector<core::ProgramMockSimulationSignalDTO>* requested_signals,
    ExecutionProduct& product, core::ResourceAddressedExecutionKernel& owner) const {
  const core::ProgramNodeMockSimulationRequestDTO request{
      requested_scope, requested_signals ? *requested_signals : std::vector<core::ProgramMockSimulationSignalDTO>{}};
  const auto mismatch = [] {
    return ErrorResponse("invalid_request", "Mock simulation does not match its exact sealed Program node",
                         {{"reason", "mock_simulation_node_mismatch"}});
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
    if (!ended.ok()) return ErrorResponse(ended.error().code, ended.error().message, ended.error().details);
    const auto& scope = request.scope;
    return CanonicalValue(CanonicalValue::Object{
        {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
        {"command", CanonicalValue("end_mock_io_node_simulation")}, {"ok", CanonicalValue(true)},
        {"program_binding_id", CanonicalValue(scope.program_binding_id.value())},
        {"claim_generation", CanonicalValue(static_cast<double>(scope.claim_generation.value()))},
        {"program_run_id", CanonicalValue(static_cast<double>(scope.program_run_id.value()))},
        {"node_instance_id", CanonicalValue(scope.node.node_instance_id.value())},
        {"node_attempt_id", CanonicalValue(static_cast<double>(scope.node.node_attempt_id.value()))},
        {"node_start_index", CanonicalValue(std::to_string(scope.node_start_index))}});
  }
  const auto started = owner.StartProgramNodeMockSimulation(request);
  if (!started.ok()) return ErrorResponse(started.error().code, started.error().message, started.error().details);
  const auto& receipt = started.value();
  Require(receipt.scope == request.scope && receipt.started_at_ns >= 0 &&
              receipt.signals.size() == request.signals.size(),
          "Mock simulation acknowledgement differs from its captured request");
  CanonicalValue::Array signals;
  for (std::size_t index = 0; index < receipt.signals.size(); ++index) {
    const auto& row = receipt.signals[index];
    Require(row.signal == request.signals[index].signal &&
                (row.disposition == core::ProgramMockSimulationSignalDisposition::kApplied ||
                 row.disposition == core::ProgramMockSimulationSignalDisposition::kInactive),
            "Mock simulation acknowledgement has an invalid signal disposition");
    signals.emplace_back(CanonicalValue::Object{
        {"signal", CanonicalValue(CanonicalValue::Object{
            {"component_id", CanonicalValue(row.signal.component_id.value())},
            {"signal_name", CanonicalValue(row.signal.signal_name)}})},
        {"status", CanonicalValue(row.disposition == core::ProgramMockSimulationSignalDisposition::kApplied
                                      ? "applied" : "inactive")}});
  }
  const auto& scope = receipt.scope;
  return CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
      {"command", CanonicalValue("start_mock_io_node_simulation")},
      {"ok", CanonicalValue(true)}, {"status", CanonicalValue("accepted")},
      {"program_binding_id", CanonicalValue(scope.program_binding_id.value())},
      {"claim_generation", CanonicalValue(static_cast<double>(scope.claim_generation.value()))},
      {"program_run_id", CanonicalValue(static_cast<double>(scope.program_run_id.value()))},
      {"node_instance_id", CanonicalValue(scope.node.node_instance_id.value())},
      {"node_attempt_id", CanonicalValue(static_cast<double>(scope.node.node_attempt_id.value()))},
      {"node_start_index", CanonicalValue(std::to_string(scope.node_start_index))},
      {"started_at_ns", CanonicalValue(std::to_string(receipt.started_at_ns))},
      {"signals", CanonicalValue(std::move(signals))}});
}

CanonicalValue ExecutionCommandSurface::IoWatchResponse(
    const Command &command,
    core::ResourceAddressedExecutionKernel &owner) const {
  if (command.kind == CommandKind::kRegisterIoWatch) {
    if (command.io_watch_condition_unsupported)
      return ErrorResponse("io_watch_condition_unsupported",
                           "only boolean level watches are installed");
    const auto registered =
        owner.RegisterProgramIoWatch(*command.io_watch_request);
    if (!registered.ok())
      return ErrorResponse(registered.error().code, registered.error().message,
                           registered.error().details);
    const auto observed = owner.ReadProgramIoWatch(registered.value());
    if (!observed.ok())
      return ErrorResponse(observed.error().code, observed.error().message,
                           observed.error().details);
    return CanonicalValue(CanonicalValue::Object{
        {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
        {"command", CanonicalValue("register_io_watch")},
        {"ok", CanonicalValue(true)},
        {"registration", IoWatchRegistrationValue(registered.value())},
        {"result", IoWatchResultValue(observed.value())}});
  }
  if (command.kind == CommandKind::kReadIoWatch) {
    const auto observed =
        owner.ReadProgramIoWatch(*command.io_watch_registration);
    if (!observed.ok())
      return ErrorResponse(observed.error().code, observed.error().message,
                           observed.error().details);
    return CanonicalValue(CanonicalValue::Object{
        {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
        {"command", CanonicalValue("read_io_watch")},
        {"ok", CanonicalValue(true)},
        {"result", IoWatchResultValue(observed.value())}});
  }
  Require(command.kind == CommandKind::kReleaseIoWatch,
          "I/O watch dispatch is inconsistent");
  const auto released =
      command.io_watch_scope_release
          ? owner.ReleaseProgramIoWatchScope(*command.io_watch_scope_release)
          : owner.ReleaseProgramIoWatch(*command.io_watch_registration);
  if (!released.ok())
    return ErrorResponse(released.error().code, released.error().message,
                         released.error().details);
  return CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
      {"command", CanonicalValue("release_io_watch")},
      {"ok", CanonicalValue(true)}});
}
[[nodiscard]] CanonicalValue
  ExecutionCommandSurface::QueryTargetResponse(const TargetObservationQuery &query,
                      Composition &composition) const {
    if (query.signal.has_value())
      return IoSignalQueryResponse(query, composition);
    if (query.frame_transform.has_value())
      return FrameTransformResponse(query, composition);
    if (!query.target.has_value())
      return ErrorResponse("execution_target_observation_unavailable",
                           "target query has no target");
    const bool frame_query = query.frame.has_value();
    const auto capability_id = core::CapabilityId(
        frame_query ? "model.kinematics.fk" : "tool.gripper.feedback");
    std::map<std::string, std::string> failures;
    const auto owner =
        ResolveObservationOwner(query.program_binding_id, *query.target,
                                capability_id, frame_query, composition, &failures);
    if (!owner.has_value())
      return ErrorResponse("execution_target_observation_unavailable",
                           "target has no unique qualified observation owner",
                           std::move(failures));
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
                         core::GripperOutputMode::kNone)
      return ErrorResponse("gripper_status_unavailable",
          "The pneumatic gripper's owner has no command state");
    const auto observed = channel->current_state(
        selected.cell_runtime != nullptr ? selected.cell_runtime->clock()->now()
                                         : selected.runtime->clock->now());
    if (!observed.ok())
      return ErrorResponse(observed.error().code, observed.error().message);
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
      return ErrorResponse("execution_target_observation_unavailable",
                           "selected read source is no longer reconciled");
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
    CanonicalValue value;
    if (frame_query) {
      if (selected.runtime == nullptr ||
          selected.runtime->kinematic_model == nullptr)
        return ErrorResponse(
            "execution_target_frame_unavailable",
            "target has no native kinematics owner for frame observation");
      const auto frame = composition.target_resolver->ResolveObservationFrame(*query.frame);
      if (!frame.ok()) return ErrorResponse(frame.error().code, frame.error().message, frame.error().details);
      if (!composition.target_resolver->FrameObservationCovered(frame.value(), observed_binding))
        return ErrorResponse("execution_target_frame_state_unavailable",
                             "frame depends on coordinates outside the qualified observation");
      std::string base_frame;
      if (query.relative_to_frame.has_value()) {
        const auto base = composition.target_resolver->ResolveObservationFrame(*query.relative_to_frame);
        if (!base.ok()) return ErrorResponse(base.error().code, base.error().message, base.error().details);
        if (!composition.target_resolver->FrameObservationCovered(base.value(), observed_binding))
          return ErrorResponse("execution_target_frame_state_unavailable",
                               "relative frame depends on coordinates outside the qualified observation");
        base_frame = base.value().compiled_frame_name;
      }
      // Empty base retains the existing logical-cell-frame query semantics.
      const auto pose =
          selected.runtime->kinematic_model->forward_kinematics(core::FkRequestDTO{
              core::RobotStateDTO{state.joint_names, std::move(positions), {}},
              frame.value().compiled_frame_name, std::move(base_frame)});
      if (!pose.ok())
        return ErrorResponse(pose.error().code, pose.error().message);
      value = PoseValue(pose.value());
    } else {
      if (selected.gripper_runtime == nullptr)
        return ErrorResponse("gripper_feedback_unavailable",
                             "target has no qualified gripper feedback");
      if (binding.resources.size() != 1U)
        return ErrorResponse("gripper_feedback_unavailable",
                             "target has no qualified gripper feedback");
      const auto current = ReadCurrentGripperStatus(
          selected, observed_binding);
      if (!current.ok())
        return ErrorResponse(current.error().code, current.error().message);
      const auto &status = current.value();
      const auto &source = *observed_binding.value().control_path;
      value = CanonicalValue(CanonicalValue::Object{
          {"source_id", CanonicalValue(source.control_binding_id.value())},
          {"source_revision",
           CanonicalValue(source.control_binding_revision.value())},
          {"source_epoch",
           CanonicalValue(source.provider_runtime_epoch.value())},
          {"active_control_configuration_id",
           CanonicalValue(source.active_control_configuration_id.value())},
          {"active_control_configuration_generation",
           CanonicalValue(static_cast<double>(
               source.active_control_configuration_generation.value()))},
          {"command_id",
           CanonicalValue(static_cast<double>(status.command_id))},
          {"generation",
           CanonicalValue(static_cast<double>(status.generation))},
          // No command echo or unqualified evidence label proves a grasp;
          // only the opt-in stall-window evidence of this command does.
          {"grasp_confirmed",
           status.grasp_evidence
               ? CanonicalValue(status.grasp_evidence->observation.confirmed)
               : CanonicalValue(nullptr)},
          {"observed_position",
           pneumatic ? CanonicalValue(nullptr)
                     : CoordinatePositionValue(state.positions.front())},
          {"revision", CanonicalValue(static_cast<double>(status.revision))},
          {"state",
           CanonicalValue(core::gripper_command_state_name(status.state))},
      });
    }
    CanonicalValue::Object result{
        {"kind", CanonicalValue(frame_query ? "frame_pose" : "gripper_status")},
        {"program_binding_id",
         CanonicalValue(query.program_binding_id.value())},
        {"schema_version", CanonicalValue("manyforge.target_observation.v3")},
        {"source_epoch", CanonicalValue(state.source_epoch.value())},
        {"source_sequence",
         CanonicalValue(static_cast<double>(state.sequence))},
        {"target", CanonicalValue(CanonicalValue::Object{
            {"component_id", CanonicalValue(query.target->component_id.value())},
            {"command_target_id", CanonicalValue(query.target->command_target_id.value())}})},
        {"value", std::move(value)},
    };
    if (frame_query)
      result.emplace_back("frame", CanonicalValue(CanonicalValue::Object{
          {"component_id", CanonicalValue(query.frame->component_id.value())},
          {"frame_id", CanonicalValue(query.frame->frame_id.value())}}));
    if (query.relative_to_frame.has_value())
      result.emplace_back(
          "relative_to_frame", CanonicalValue(CanonicalValue::Object{
          {"component_id", CanonicalValue(query.relative_to_frame->component_id.value())},
          {"frame_id", CanonicalValue(query.relative_to_frame->frame_id.value())}}));
    return CanonicalValue(CanonicalValue::Object{
        {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
        {"command", CanonicalValue("query_target")},
        {"ok", CanonicalValue(true)},
        {"target_observation", CanonicalValue(std::move(result))},
    });
  }

[[nodiscard]] CanonicalValue
  ExecutionCommandSurface::QueryOperationResponse(const ProgramOperationQuery &query,
                         Composition &composition) const {
    // OD-234: a query of the held run resolves from that run's capture.
    const auto target = composition.target_resolver->ResolveOperationTarget(
        query.program_binding_id, query.target,
        composition.active_addressed_kernel()->program_run_resolution_context(
            query.program_run_id));
    if (!target.ok())
      return ErrorResponse(target.error().code, target.error().message);
    // This is one bounded immutable owner capture, not a new operation index.
    const auto operations =
        composition.active_addressed_kernel()->get_resident_operations(
            query.program_run_id);
    const core::OperationStateDTO *selected = nullptr;
    for (const auto &operation : operations) {
      if (operation.program_binding_id != query.program_binding_id)
        continue;
      const auto matches = std::count_if(
          operation.participants.begin(), operation.participants.end(),
          [&](const auto &participant) {
            return participant.controllable_component_id ==
                       target.value().target.component_id &&
                   participant.command_target_id ==
                       target.value().target.command_target_id;
          });
      if (matches == 0)
        continue;
      if (selected || operation.participants.size() != 1U)
        return ErrorResponse(
            "execution_operation_context_ambiguous",
            "target does not select one exact operation scope");
      selected = &operation;
    }
    if (!selected)
      return ErrorResponse(
          "execution_operation_context_unavailable",
          "target has no resident operation in the exact Program run");
    CanonicalValue scale_value;
    if (selected->runtime_scale_generation.has_value()) {
      const auto scale =
          composition.active_addressed_kernel()->get_runtime_scale(
              selected->operation_id);
      if (!scale.ok())
        return ErrorResponse(scale.error().code, scale.error().message);
      if (scale.value().operation_revision != selected->operation_revision ||
          scale.value().runtime_scale_generation !=
              *selected->runtime_scale_generation)
        return ErrorResponse("execution_operation_observation_changed",
                             "operation changed during scale observation");
      scale_value = CanonicalValue(CanonicalValue::Object{
          {"generation", CanonicalValue(static_cast<double>(
                             scale.value().runtime_scale_generation.value()))},
          {"state",
           CanonicalValue(std::string(core::to_string(scale.value().state)))},
          {"requested_scale", CanonicalValue(scale.value().requested_scale)},
          {"effective_scale", CanonicalValue(scale.value().effective_scale)},
      });
    }
    return CanonicalValue(CanonicalValue::Object{
        {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
        {"command", CanonicalValue("query_operation")},
        {"ok", CanonicalValue(true)},
        {"operation", OperationStateValue(*selected)},
        {"runtime_scale", std::move(scale_value)},
        {"target", CanonicalValue(CanonicalValue::Object{
            {"component_id", CanonicalValue(query.target.component_id.value())},
            {"command_target_id", CanonicalValue(query.target.command_target_id.value())}})},
    });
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
      if (!pose.ok()) {
        Fail("direct-control TCP pose of " + display->as_string() +
             " is unavailable: " +
             pose.error().message);
      }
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
      if (!motion.ok())
        Fail("selected motion observed state is unavailable: " +
             motion.error().message);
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
    const auto missing_reason =
        gripper.ok() ? std::string{}
                     : (gripper.error().details.contains("reason")
                            ? gripper.error().details.at("reason")
                            : std::string{});
    if (!gripper.ok() && (!component_local ||
                          missing_reason != "observed_state_not_published")) {
      Fail("selected gripper observed state is unavailable: " +
           gripper.error().message);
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

[[nodiscard]] CanonicalValue
  ExecutionCommandSurface::StatusResponse(Composition &composition,
                 const core::ProjectionRevisionDTO &projection) const {
    // Diagnostics are a cold-path view of the same three owner projections,
    // not another status contract with primary motion/gripper aliases.
    const auto targets = TargetsResponse(composition, projection);
    const auto control_state = ControlStateResponse(composition, projection);
    // OD-217: one row per robot engine, ordered by component id. Each row
    // copies that engine's check-monitor atomics (relaxed loads): no lock,
    // nothing asked of a check thread or a motion worker.
    std::map<std::string, CanonicalValue> check_rows;
    const auto add_check_row = [&check_rows](const Composition &view) {
      if (view.runtime == nullptr || view.runtime->participant_engine == nullptr)
        return;
      const auto &engine = *view.runtime->participant_engine;
      const auto &component_id = view.controllable_component_id.value();
      check_rows.emplace(component_id,
                         RuntimeCollisionChecksRowValue(
                             component_id, engine.runtime_collision_check_timing(),
                             engine.runtime_collision_check_period_ns()));
    };
    add_check_row(composition);
    for (const auto &participant : composition.participant_compositions)
      add_check_row(*participant);
    CanonicalValue::Array runtime_collision_checks;
    runtime_collision_checks.reserve(check_rows.size());
    for (auto &entry : check_rows)
      runtime_collision_checks.push_back(std::move(entry.second));
    return CanonicalValue(CanonicalValue::Object{
        {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
        {"command", CanonicalValue("status")},
        {"ok", CanonicalValue(true)},
        {"status", CanonicalValue(CanonicalValue::Object{
                       {"schema_version",
                        CanonicalValue("manyforge.execution_status.v4")},
                       {"identity", IdentityValue(composition, projection)},
                       {"targets", Member(targets, "targets")},
                       {"control_state", Member(control_state, "control_state")},
                       {"runtime_collision_checks",
                        CanonicalValue(std::move(runtime_collision_checks))},
                   })},
    });
  }

[[nodiscard]] CanonicalValue
  ExecutionCommandSurface::IdentityResponse(ExecutionProduct &composition,
                   const core::ProjectionRevisionDTO &projection) const {
    return CanonicalValue(CanonicalValue::Object{
        {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
        {"command", CanonicalValue("identity")},
        {"identity", IdentityValue(composition, projection)},
        {"ok", CanonicalValue(true)},
    });
  }

[[nodiscard]] CanonicalValue
  ExecutionCommandSurface::TargetsResponse(Composition &composition,
                  const core::ProjectionRevisionDTO &projection) const {
    Require(composition.bundle != nullptr &&
                composition.bundle->retained_bundle_id() ==
                    projection.retained_bundle_id &&
                composition.bundle->value().cell_graph.graph_revision ==
                    projection.graph_revision,
            "execution targets do not match the verified active bundle");
    struct TargetProjection final {
      std::string command_target_id;
      std::string operation_capability_id;
      CanonicalValue value;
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

    const auto append_target = [&](const CanonicalValue &source,
                                   const std::string_view presentation) {
      const auto component_id = core::ControllableComponentId(
          Text(source, "controllable_component_id"));
      const auto runtime_owner = runtime_component_owners.find(component_id);
      Require(runtime_owner != runtime_component_owners.end(),
              "execution target has no component in the runtime registry");
      const auto component = component_targets.find(component_id);
      Require(component != component_targets.end() &&
                  component->second.owner == runtime_owner->second,
              "supported execution target has no matching active runtime owner");

      const auto command_target_id = Text(source, "command_target_id");
      const auto operation_capability_id =
          Text(source, "operation_capability_id");
      Require(supported_target_keys
                  .insert({component_id.value(), command_target_id,
                           operation_capability_id})
                  .second,
              "native execution component has a duplicate supported target key");
      const auto field = [&](const std::string_view name) {
        return Member(source, name);
      };
      CanonicalValue::Object manual_control{
          {"program_binding_id", field("program_binding_id")},
          {"program_revision", field("program_revision")},
      };
      CanonicalValue::Object command;
      if (presentation == "motion") {
        command = {
            {"base_frame", field("base_frame")},
            {"frames", field("frames")},
            {"joints", field("joints")},
            {"manual_control", CanonicalValue(std::move(manual_control))},
            {"planning_capability_ids", field("planning_capability_ids")},
            {"target_descriptor", field("target_descriptor")},
            {"target", field("target")},
            {"tcp_frame", field("tcp_frame")},
        };
        const auto *owner = runtime_owner->second;
        // Route rebinds change the control path (route, activation set,
        // active configuration generation) after composition, so the Stop
        // source is the runtime's current binding, never the composition's
        // construction-time copy. Motion targets require owner->runtime.
        const auto current_physical =
            owner->runtime != nullptr
                ? owner->runtime->CurrentPhysicalBindings()
                : std::vector<core::RuntimeParticipantBinding>{};
        const auto *const current_motion =
            current_physical.empty() ? nullptr : &current_physical.front();
        const auto stop =
            owner->target_resolver && owner->direct_control_motion_binding &&
                    current_motion != nullptr &&
                    current_motion->value().command_target_id.value() ==
                        command_target_id &&
                    current_motion->value().capability_id.value() ==
                        operation_capability_id
                ? owner->target_resolver->ReadQualifiedStopResponse(
                      *current_motion, current_physical)
                : core::Result<CanonicalValue>::Err(
                      {"stop_metadata_unavailable",
                       "The target has no exact product-backed Stop metadata "
                       "source",
                       {}});
        command.emplace_back("stop_response", stop.ok()
                                                  ? stop.value()
                                                  : CanonicalValue(nullptr));
        if (!stop.ok())
          command.emplace_back("stop_response_error", ErrorValue(stop.error()));
      } else {
        Require(presentation == "gripper",
                "native execution target has an unsupported presentation");
        command = {
            {"command_schema_id", field("command_schema_id")},
            {"command_schema_revision", field("command_schema_revision")},
            {"manual_control", CanonicalValue(std::move(manual_control))},
            {"resource", field("resource")},
            {"target_descriptor", field("target_descriptor")},
            {"target", field("target")},
        };
      }
      CanonicalValue target(CanonicalValue::Object{
          {"command", CanonicalValue(std::move(command))},
          {"command_target_id", CanonicalValue(command_target_id)},
          {"operation_capability_id",
           CanonicalValue(operation_capability_id)},
          {"presentation", CanonicalValue(std::string(presentation))},
      });
      const auto *descriptor = target.find_object_member("command");
      Require(descriptor != nullptr,
              "native execution target has no command projection");
      const auto *target_descriptor =
          descriptor->find_object_member("target_descriptor");
      Require(target_descriptor != nullptr &&
                  Text(*target_descriptor, "controllable_component_id") ==
                      component_id.value() &&
                  Text(*target_descriptor, "command_target_id") ==
                      command_target_id,
              "execution target descriptor identity crosses its row key");
      component->second.targets.push_back(TargetProjection{
          command_target_id, operation_capability_id, std::move(target)});
    };

    const auto append_component_targets = [&](Composition &candidate) {
      if (candidate.direct_control_motion_binding.has_value()) {
        Require(candidate.runtime != nullptr &&
                    candidate.direct_control_joint_limits.has_value(),
                "native motion target has no installed motion owner or limits");
        append_target(DirectControlTargetValue(candidate), "motion");
      }
      if (candidate.direct_control_gripper_binding.has_value()) {
        Require(candidate.gripper_runtime != nullptr,
                "native gripper target has no installed controller owner");
        append_target(DirectControlGripperTargetValue(candidate), "gripper");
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
      component_targets.at(component_id).targets.push_back(TargetProjection{
          binding.command_target_id.value(), binding.capability_id.value(),
          CanonicalValue(CanonicalValue::Object{
              {"command", CanonicalValue(nullptr)},
              {"command_target_id",
               CanonicalValue(binding.command_target_id.value())},
              {"operation_capability_id",
               CanonicalValue(binding.capability_id.value())},
              {"presentation", CanonicalValue("unsupported")},
          })});
    }
    for (const auto &key : supported_target_keys) {
      Require(active_binding_keys.contains(key),
              "native manual target is absent from the verified active bundle");
    }

    CanonicalValue::Array components;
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
      CanonicalValue reason("component_not_enabled");
      if (composition_access_.component_runtime) {
        for (const auto &state : composition_access_.component_runtime->Read().states)
          if (state.component_id == component_id.value() &&
              state.lifecycle == core::ComponentLifecycle::kEnabled) {
            command_eligible = true;
            reason = CanonicalValue(nullptr);
          }
      }

      CanonicalValue::Array targets;
      Require(component.targets.size() <= 128U,
              "native execution component target list exceeds its bound");
      targets.reserve(component.targets.size());
      for (auto &target : component.targets) {
        targets.emplace_back(std::move(target.value));
      }
      components.emplace_back(CanonicalValue::Object{
          {"availability",
           CanonicalValue(CanonicalValue::Object{
               {"command_eligible", CanonicalValue(command_eligible)},
               {"reason", std::move(reason)},
           })},
          {"controllable_component_id", CanonicalValue(component_id.value())},
          {"targets", CanonicalValue(std::move(targets))},
      });
    }

    CanonicalValue::Array io_bindings;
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
      for (const auto &target : Array(binding->normalized_root(), "target_bindings")) {
        const auto &target_ref = Member(target, "target");
        CanonicalValue::Array signals;
        CanonicalValue::Array sources;
        for (const auto &signal : Array(binding->normalized_root(), "signal_bindings")) {
          if (Member(signal, "target") != target_ref) continue;
          const auto &ref = Member(signal, "reference");
          const auto source = std::find_if(io_catalog.begin(), io_catalog.end(), [&](const auto &row) {
            return row.descriptor.signal_id.controllable_component_id.value() == Text(ref, "component_id") &&
                   row.descriptor.signal_id.name == Text(ref, "signal_name") &&
                   row.command_target_id.value() == Text(target_ref, "command_target_id");
          });
          Require(source != io_catalog.end(), "input binding has no exact applied source profile");
          signals.push_back(signal);
          sources.emplace_back(CanonicalValue::Object{
              {"signal", ref}, {"source_kind", CanonicalValue(source->provider.profile)}});
        }
        if (signals.empty()) continue;
        io_bindings.emplace_back(CanonicalValue::Object{
            {"program_binding_id", CanonicalValue(binding->program_binding_id().value())},
            {"target", target_ref}, {"signals", CanonicalValue(std::move(signals))},
            {"signal_sources", CanonicalValue(std::move(sources))}});
      }
    }
    std::sort(io_bindings.begin(), io_bindings.end(), [](const auto &left, const auto &right) {
      const auto key = [](const auto &row) {
        const auto &target = Member(row, "target");
        return std::tuple{Text(target, "component_id"), Text(target, "command_target_id"),
                          Text(row, "program_binding_id")};
      };
      return key(left) < key(right);
    });
    CanonicalValue::Object target_fields{
        {"components", CanonicalValue(std::move(components))},
        {"schema_version", CanonicalValue("manyforge.execution_targets.v5")}};
    if (!io_bindings.empty())
      target_fields.emplace_back("io_signal_bindings",
                                 CanonicalValue(std::move(io_bindings)));
    // Read-only compiled system signals; present when any.
    CanonicalValue::Array system_signals;
    const auto compiled = deployment::ResolveCompiledIoSignalCatalog(
        composition.bundle->value().cell_graph);
    Require(compiled.ok(), "applied I/O signal catalog is invalid");
    for (const auto &row : compiled.value()) {
      if (row.provider.profile != deployment::kSystemCarriedObjectProfile)
        continue;
      system_signals.emplace_back(CanonicalValue::Object{
          {"command_target_id", CanonicalValue(row.command_target_id.value())},
          {"controllable_component_id",
           CanonicalValue(
               row.descriptor.signal_id.controllable_component_id.value())},
          {"direction", CanonicalValue("input")},
          {"level", CanonicalValue(host_carried_object_lost_signals().Level(
                        row.descriptor.signal_id))},
          {"signal_name", CanonicalValue(row.descriptor.signal_id.name)},
          {"source_kind", CanonicalValue(row.provider.profile)},
          {"value_type", CanonicalValue("bool")},
      });
    }
    if (!system_signals.empty())
      target_fields.emplace_back("system_signals",
                                 CanonicalValue(std::move(system_signals)));
    return CanonicalValue(CanonicalValue::Object{
        {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
        {"command", CanonicalValue("targets")},
        {"identity", IdentityValue(composition, projection)},
        {"ok", CanonicalValue(true)},
        {"targets", CanonicalValue(std::move(target_fields))},
    });
}

[[nodiscard]] CanonicalValue ExecutionCommandSurface::ControlStateResponse(
    Composition &composition,
    const core::ProjectionRevisionDTO &projection) const {
  const auto current = ReadCurrentControlState(composition);
  CanonicalValue runtime_scale_control_value(nullptr);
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
    if (!runtime_scale_control.ok()) {
      Fail("runtime-scale control projection failed: " +
           runtime_scale_control.error().message);
    }
    runtime_scale_control_value =
        RuntimeScaleControlStatusValue(runtime_scale_control.value());
  }
  const auto manual_operations =
      CurrentDirectControlManualOperations<core::ProgramTargetReferenceDTO>(
          composition, *composition.active_addressed_kernel());
  CanonicalValue::Array manual_operation_values;
  manual_operation_values.reserve(manual_operations.size());
  for (const auto &projection : manual_operations) {
    manual_operation_values.emplace_back(CanonicalValue::Object{
        {"operation", OperationStateValue(projection.operation)},
        {"resident", CanonicalValue(projection.resident)}});
  }
  struct ObservedTargetRow final {
    std::tuple<std::string, std::string, std::string> key;
    CanonicalValue value;
  };
  std::vector<ObservedTargetRow> observed_rows;
  observed_rows.reserve(2U *
                        (1U + composition.participant_compositions.size()));
  const auto append_observed_target_state = [&](Composition &candidate,
                                                const CurrentControlState
                                                    &state) {
    if (candidate.direct_control_motion_binding.has_value()) {
      const auto &motion = candidate.direct_control_motion_binding->value();
      CanonicalValue motion_observed(nullptr);
      if (state.motion.has_value()) {
        auto observed =
            DirectControlObservedValue(candidate, *state.motion).as_object();
        observed.emplace_back("kind", CanonicalValue("joint_positions"));
        motion_observed = CanonicalValue(std::move(observed));
      }
      observed_rows.push_back(ObservedTargetRow{
          {motion.controllable_component_id.value(),
           motion.command_target_id.value(), motion.capability_id.value()},
          CanonicalValue(CanonicalValue::Object{
              {"controllable_component_id",
               CanonicalValue(motion.controllable_component_id.value())},
              {"command_target_id",
               CanonicalValue(motion.command_target_id.value())},
              {"operation_capability_id",
               CanonicalValue(motion.capability_id.value())},
              {"active_tcp", ActiveTcpStatusValue(candidate)},
              {"observed", std::move(motion_observed)},
          })});
    }
    if (candidate.direct_control_gripper_binding.has_value()) {
      const auto &gripper = candidate.direct_control_gripper_binding->value();
      CanonicalValue observed(nullptr);
      if (state.gripper.has_value()) {
        auto gripper_observed =
            DirectControlGripperObservedValue(candidate, &*state.gripper)
                .as_object();
        gripper_observed.emplace_back("kind", CanonicalValue("coordinate"));
        observed = CanonicalValue(std::move(gripper_observed));
      }
      observed_rows.push_back(ObservedTargetRow{
          {gripper.controllable_component_id.value(),
           gripper.command_target_id.value(), gripper.capability_id.value()},
          CanonicalValue(CanonicalValue::Object{
              {"controllable_component_id",
               CanonicalValue(gripper.controllable_component_id.value())},
              {"command_target_id",
               CanonicalValue(gripper.command_target_id.value())},
              {"operation_capability_id",
               CanonicalValue(gripper.capability_id.value())},
              {"observed", std::move(observed)},
          })});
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
  CanonicalValue::Array observed_target_states;
  observed_target_states.reserve(observed_rows.size());
  for (auto &row : observed_rows)
    observed_target_states.emplace_back(std::move(row.value));
  return CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
      {"command", CanonicalValue("control_state")},
      {"control_state",
       CanonicalValue(CanonicalValue::Object{
           {"cell_stop_action",
            CellStopActionValue(composition.active_addressed_kernel()
                                    ->cell_stop_action_projection())},
           {"manual_operations",
            CanonicalValue(std::move(manual_operation_values))},
           {"observed_targets",
            CanonicalValue(std::move(observed_target_states))},
           {"runtime_scale_control", std::move(runtime_scale_control_value)},
           {"schema_version",
            CanonicalValue("manyforge.execution_control_state.v8")},
       })},
      {"identity", IdentityValue(composition, projection)},
      {"ok", CanonicalValue(true)},
  });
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

    struct ObservationRow final {
      std::tuple<std::string, std::string, std::string> key;
      CanonicalValue value;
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
          CanonicalValue::Array source_names, compiled_names, kinds, positions;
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
            const double value = angular ? angular->value_rad : linear->value_m;
            if (!std::isfinite(value)) return;
            source_names.emplace_back(*resource.source_joint_name);
            compiled_names.emplace_back(resource.compiled_resource_name);
            kinds.emplace_back(angular ? "angular" : "linear");
            positions.emplace_back(value);
          }
          const auto &value = binding.value();
          measured_rows.push_back(ObservationRow{
              {value.controllable_component_id.value(),
               value.command_target_id.value(), value.capability_id.value()},
              CanonicalValue(CanonicalValue::Object{
                  {"command_target_id",
                   CanonicalValue(value.command_target_id.value())},
                  {"compiled_joint_names",
                   CanonicalValue(std::move(compiled_names))},
                  {"controllable_component_id",
                   CanonicalValue(value.controllable_component_id.value())},
                  {"operation_capability_id",
                   CanonicalValue(value.capability_id.value())},
                  {"coordinate_kinds", CanonicalValue(std::move(kinds))},
                  {"positions_si", CanonicalValue(std::move(positions))},
                  {"source_epoch", CanonicalValue(state.source_epoch.value())},
                  {"source_joint_names", CanonicalValue(std::move(source_names))},
                  {"source_sequence",
                   CanonicalValue(static_cast<double>(state.sequence))},
              })});
        };
    const auto project_target = [&](const ObservationSource &source) {
      if (source.pneumatic_display) {
        const auto render = source.channel->current_bound_render_state();
        if (!render.ok()) Fail("selected pneumatic display is unavailable: " + render.error().message);
        const auto& binding = render.value().binding.value();
        Require(binding.controllable_component_id == source.controllable_component_id &&
                    binding.control_path && binding.resources.size() == render.value().positions_si.size() &&
                    binding.resources.size() == render.value().compiled_joint_names.size(),
                "pneumatic display crosses its exact retained binding");
        CanonicalValue::Array names, compiled, kinds, positions;
        for (std::size_t i = 0; i < binding.resources.size(); ++i) {
          const auto& resource = binding.resources[i];
          Require(resource.source_joint_name && resource.compiled_resource_name ==
                      render.value().compiled_joint_names[i] && std::isfinite(render.value().positions_si[i]),
                  "pneumatic display has invalid retained coordinates");
          names.emplace_back(*resource.source_joint_name);
          compiled.emplace_back(resource.compiled_resource_name);
          kinds.emplace_back(resource.coordinate_kind == core::CoordinateKind::kAngular ? "angular" : "linear");
          positions.emplace_back(render.value().positions_si[i]);
        }
        rows.push_back(ObservationRow{
            {binding.controllable_component_id.value(), binding.command_target_id.value(), binding.capability_id.value()},
            CanonicalValue(CanonicalValue::Object{
                {"command_target_id", CanonicalValue(binding.command_target_id.value())},
                {"compiled_joint_names", CanonicalValue(std::move(compiled))},
                {"controllable_component_id", CanonicalValue(binding.controllable_component_id.value())},
                {"operation_capability_id", CanonicalValue(binding.capability_id.value())},
                {"coordinate_kinds", CanonicalValue(std::move(kinds))},
                {"positions_si", CanonicalValue(std::move(positions))},
                {"source_epoch", CanonicalValue("render." + std::to_string(render.value().render_incarnation))},
                {"source_joint_names", CanonicalValue(std::move(names))},
                {"source_sequence", CanonicalValue(static_cast<double>(render.value().render_generation))},
            })});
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
      if (!observed.ok())
        Fail("selected observation is unavailable: " +
             observed.error().message);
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
      if (!identity_mismatches.empty()) {
        std::string message =
            "selected observation crosses its retained target identity: ";
        for (const auto field : identity_mismatches) {
          if (message.back() != ' ') message.push_back(',');
          message.append(field);
        }
        message.append("; route configuration observed=");
        message.append(state.active_control_configuration_id.value());
        message.append(" expected=");
        message.append(path.active_control_configuration_id.value());
        message.append(" observed_generation=");
        message.append(std::to_string(
            state.active_control_configuration_generation.value()));
        message.append(" expected_generation=");
        message.append(std::to_string(
            path.active_control_configuration_generation.value()));
        Fail(std::move(message));
      }
      CanonicalValue::Array source_names, compiled_names, kinds, positions;
      source_names.reserve(binding.resources.size());
      compiled_names.reserve(binding.resources.size());
      kinds.reserve(binding.resources.size());
      positions.reserve(binding.resources.size());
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
        source_names.emplace_back(*resource.source_joint_name);
        compiled_names.emplace_back(resource.compiled_resource_name);
        kinds.emplace_back(angular ? "angular" : "linear");
        positions.emplace_back(value);
      }
      // A measured Real arm with a vendor joint topic shows its vendor
      // display coordinates (once one valid sample arrived). Presentation
      // only; the addressed state is unchanged.
      std::string row_epoch = state.source_epoch.value();
      double row_sequence = static_cast<double>(state.sequence);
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
          positions.clear();
          for (const double value : render.value().positions_si) positions.emplace_back(value);
          row_epoch = "render." + std::to_string(render.value().render_incarnation);
          row_sequence = static_cast<double>(render.value().render_generation);
        }
      }
      rows.push_back(ObservationRow{
          {binding.controllable_component_id.value(),
           binding.command_target_id.value(), binding.capability_id.value()},
          CanonicalValue(CanonicalValue::Object{
              {"command_target_id",
               CanonicalValue(binding.command_target_id.value())},
              {"compiled_joint_names",
               CanonicalValue(std::move(compiled_names))},
              {"controllable_component_id",
               CanonicalValue(binding.controllable_component_id.value())},
              {"operation_capability_id",
               CanonicalValue(binding.capability_id.value())},
              {"coordinate_kinds", CanonicalValue(std::move(kinds))},
              {"positions_si", CanonicalValue(std::move(positions))},
              {"source_epoch", CanonicalValue(std::move(row_epoch))},
              {"source_joint_names", CanonicalValue(std::move(source_names))},
              {"source_sequence", CanonicalValue(row_sequence)},
          })});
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
    CanonicalValue::Array targets;
    targets.reserve(rows.size());
    for (auto &row : rows)
      targets.emplace_back(std::move(row.value));
    std::sort(measured_rows.begin(), measured_rows.end(),
              [](const auto &left, const auto &right) {
                return left.key < right.key;
              });
    CanonicalValue::Array measured_targets;
    measured_targets.reserve(measured_rows.size());
    for (auto &row : measured_rows)
      measured_targets.emplace_back(std::move(row.value));
    // Absent when no spring pair is compressed. Bounded like the targets.
    std::sort(springs.begin(), springs.end(), [](const auto &left, const auto &right) {
      return std::tie(left.rule_id, left.a_component_id, left.a_link,
                      left.a_scene_resource_id) <
             std::tie(right.rule_id, right.a_component_id, right.a_link,
                      right.a_scene_resource_id);
    });
    if (springs.size() > kMaximumObservedSpringCompressions)
      springs.resize(kMaximumObservedSpringCompressions);
    CanonicalValue::Array spring_compressions;
    spring_compressions.reserve(springs.size());
    for (auto &spring : springs) {
      CanonicalValue::Object side =
          spring.a_kind == core::SpringCompressionDTO::SideKind::kComponentLink
              ? CanonicalValue::Object{
                    {"component_id", CanonicalValue(std::move(spring.a_component_id))},
                    {"kind", CanonicalValue("component_link")},
                    {"link", CanonicalValue(std::move(spring.a_link))}}
              : CanonicalValue::Object{
                    {"kind", CanonicalValue("scene_object")},
                    {"scene_resource_id",
                     CanonicalValue(std::move(spring.a_scene_resource_id))}};
      CanonicalValue::Array direction;
      for (const double value : spring.push_direction) direction.emplace_back(value);
      spring_compressions.emplace_back(CanonicalValue(CanonicalValue::Object{
          {"a", CanonicalValue(std::move(side))},
          {"depth_m", CanonicalValue(spring.depth_m)},
          {"push_direction", CanonicalValue(std::move(direction))},
          {"rule_id", CanonicalValue(std::move(spring.rule_id))},
      }));
    }
    const auto &bundle = *composition.bundle;
    CanonicalValue::Object observation{
        {"application_start_id", CanonicalValue(start_id_text_)},
        {"cell_id", CanonicalValue(bundle.value().cell_graph.cell_id.value())},
        {"graph_revision",
         CanonicalValue(bundle.value().cell_graph.graph_revision.value())},
        {"measured_targets", CanonicalValue(std::move(measured_targets))},
        {"retained_bundle_id",
         CanonicalValue(bundle.retained_bundle_id().value())},
        {"schema_version", CanonicalValue("manyforge.execution_observation.v5")},
        {"source_epoch", CanonicalValue(stream_epoch)},
        {"source_sequence",
         CanonicalValue(static_cast<double>(change_generation))},
        {"targets", CanonicalValue(std::move(targets))},
    };
    if (!spring_compressions.empty()) // keys stay sorted: before "targets"
      observation.insert(observation.end() - 1,
                         std::pair<std::string, CanonicalValue>(
                             "spring_compressions",
                             CanonicalValue(std::move(spring_compressions))));
    auto response = CanonicalValue(CanonicalValue::Object{
        {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
        {"command", CanonicalValue("observation")},
        {"observation", CanonicalValue(std::move(observation))},
        {"ok", CanonicalValue(true)},
    });
    return ObservationProjection{std::move(response), std::move(wake_channel),
                                 stream_epoch, change_generation,
                                 change_generation};
  }

[[nodiscard]] CanonicalValue
  ExecutionCommandSurface::ObservationResponse(Composition &composition) const {
    return BuildObservationProjection(composition).response;
  }

[[nodiscard]] CanonicalValue
  ExecutionCommandSurface::ObservationResponseAfter(const Command &command, const int client_fd,
                           const std::stop_token stop_token) const {
    while (!stop_token.stop_requested()) {
      std::optional<ObservationProjection> projection;
      {
        // Keep the composition alive only while taking one immutable current
        // projection. Waiting never holds the Manager reconfiguration fence.
        std::shared_lock composition_lock(composition_access_.mutex);
        if (composition_access_.current == nullptr) {
          return ErrorResponse(
              "execution_owner_not_ready",
              "the managed execution owner has no active physical product",
              {{"application_start_id", start_id_text_}});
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
        return std::move(current.response);
      }
      if (*command.observation_after_source_sequence >
          current.source_sequence) {
        return ErrorResponse(
            "execution_observation_cursor_invalid",
            "the observation cursor is ahead of the current owner source");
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
          Fail("execution observation client disconnected");
        }
        if ((peer.revents & POLLIN) != 0) {
          char byte{};
          const auto count =
              ::recv(client_fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
          if (count == 0) {
            Fail("execution observation client disconnected");
          }
        }
      }
    }
    Fail("execution observation source stopped");
  }

[[nodiscard]] CanonicalValue
  ExecutionCommandSurface::ExecuteStop(const Command &command,
              core::ResourceAddressedExecutionKernel &addressed_kernel) {
    // A Stop is never refused (stop state model §3.1 G2): every form returns
    // its accepted event; an invalid request is widened and says so.
    if (command.kind == CommandKind::kStopProgramSelection) {
      Require(command.program_selection.has_value(),
              "execution Stop control lane accepts one complete Stop command");
      const auto accepted =
          addressed_kernel.stop_program_selection(*command.program_selection);
      return CanonicalValue(CanonicalValue::Object{
          {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
          {"command", CanonicalValue("stop_program_selection")},
          {"ok", CanonicalValue(true)},
          {"accepted",
           ProgramSelectionAcceptedValue(
               accepted, command.program_selection->group_ids)}});
    }
    const auto accepted_response = [](const std::string_view name,
                                      const core::StopAcceptedDTO &accepted) {
      return CanonicalValue(CanonicalValue::Object{
          {"accepted", StopAcceptedValue(accepted)},
          {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
          {"command", CanonicalValue(std::string(name))},
          {"ok", CanonicalValue(true)},
      });
    };
    switch (command.kind) {
    case CommandKind::kStop:
      Require(command.stop.has_value(),
              "execution Stop control lane accepts one complete Stop command");
      return accepted_response("stop", addressed_kernel.stop(*command.stop));
    case CommandKind::kStopProgramRun:
      Require(command.program_run_end.has_value(),
              "execution Stop control lane accepts one complete Stop command");
      return accepted_response("stop_program_run",
                               addressed_kernel.end_program_run(*command.program_run_end));
    case CommandKind::kStopAll:
    case CommandKind::kHalt:
    case CommandKind::kCellStop: {
      Require(command.cell_wide_stop.has_value(),
              "execution Stop control lane accepts one complete Stop command");
      if (command.kind == CommandKind::kStopAll)
        return accepted_response("stop_all", addressed_kernel.stop_all(*command.cell_wide_stop));
      if (command.kind == CommandKind::kHalt)
        return accepted_response("halt", addressed_kernel.halt(*command.cell_wide_stop));
      return accepted_response("cell_stop", addressed_kernel.cell_stop(*command.cell_wide_stop));
    }
    case CommandKind::kRecognizedStop:
      Require(command.recognized_stop.has_value(),
              "execution Stop control lane accepts one complete Stop command");
      return accepted_response(
          "recognized_stop",
          addressed_kernel.recognized_stop(core::RecognizedStopIngressDTO{
              command.recognized_stop->request_key, command.recognized_stop->attribution,
              command.recognized_stop->recognized_route, command.recognized_stop->reason,
              command.recognized_stop->source_label}));
    default:
      Fail("execution Stop control lane accepts one complete Stop command");
    }
  }

[[nodiscard]] CanonicalValue
  ExecutionCommandSurface::ReadStop(const Command &command,
           core::ResourceAddressedExecutionKernel &addressed_kernel) const {
    const auto status = addressed_kernel.read_stop(*command.stop_event_id);
    if (!status.ok()) {
      return CanonicalValue(CanonicalValue::Object{
          {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
          {"error", ErrorValue(status.error())},
          {"ok", CanonicalValue(false)},
      });
    }
    return CanonicalValue(CanonicalValue::Object{
        {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
        {"command", CanonicalValue("read_stop")},
        {"ok", CanonicalValue(true)},
        {"stop_status", StopEventStatusValue(status.value())},
    });
  }

CanonicalValue::Object ExecutionCommandSurface::ComponentModelFields(
    core::ResourceAddressedExecutionKernel &addressed_kernel, const ComponentModelRead read) const {
  const bool control = read == ComponentModelRead::kControl;
  CanonicalValue::Array components;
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
        state.reason = core::ComponentStateReason{
            std::string(core::kStopUnconfirmedReason),
            "Its last Stop ended uncontained; activity is unknown until its "
            "controller reports idle."};
      }
      components.emplace_back(ComponentStateValue(state));
    }
  }
  // Signals need the selected product. The control read is served on the
  // component socket, so it never waits for an Apply holding the
  // composition: while one does, no sample is reported (an Apply refuses a
  // running cell). The state read waits, as its callers already do.
  CanonicalValue::Array samples;
  CanonicalValue::Array required;
  // The Program's motion components: a rule hold blocks Execute/Resume only
  // when its scope meets them.
  CanonicalValue::Array program_motion;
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
        samples.emplace_back(SignalSampleValue(core::ToSignalSample(observed.value()),
                                               observed.value().descriptor, control));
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
  CanonicalValue::Object fields{
      {"cell_latch", CellLatchValue(addressed_kernel.get_cell_latch())},
      {"component_states", CanonicalValue(std::move(components))},
      {"rule_holds", RuleHoldsValue(addressed_kernel.ReadRuleHolds())},
      // Kernel blocks of no component (internal fault, lost Manager).
      {"execution_blocks", RuleHoldsValue(addressed_kernel.ReadExecutionBlocks())}};
  if (control) {
    fields.emplace_back("required_signal_ids", CanonicalValue(std::move(required)));
    fields.emplace_back("program_motion_component_ids",
                        CanonicalValue(std::move(program_motion)));
  }
  fields.emplace_back("signal_samples", CanonicalValue(std::move(samples)));
  return fields;
}

CanonicalValue ExecutionCommandSurface::ReadComponentModelResponse(
    core::ResourceAddressedExecutionKernel &addressed_kernel) const {
  auto fields = ComponentModelFields(addressed_kernel, ComponentModelRead::kControl);
  fields.emplace_back("api_version", CanonicalValue(std::string(kResponseApiVersion)));
  fields.emplace_back("command", CanonicalValue("read_component_model"));
  fields.emplace_back("ok", CanonicalValue(true));
  return CanonicalValue(std::move(fields));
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

CanonicalValue ExecutionCommandSurface::ComponentRecoveryPreflightResponse(const Command &command) const {
  Require(command.component_id.has_value(), "component recovery preflight has no component");
  if (!composition_access_.component_runtime)
    return ErrorResponse("component_not_found", "The component is not in the cell");
  std::shared_lock composition_lock(composition_access_.mutex, std::try_to_lock);
  if (!composition_lock.owns_lock())
    return ErrorResponse("component_action_in_progress", "The active composition is changing");
  const auto *product = composition_access_.product();
  if (!product || !product->bundle)
    return ErrorResponse("component_action_in_progress", "The active composition is unavailable");
  const auto raw = composition_access_.component_runtime->RecoveryPreflight(*command.component_id);
  if (!raw.ok()) return ErrorResponse(raw.error().code, raw.error().message, raw.error().details);
  const auto component = [](const core::ComponentState &state) {
    CanonicalValue::Object row{{"component_id", CanonicalValue(state.component_id)}};
    if (state.owner_id) row.emplace_back("owner_id", CanonicalValue(*state.owner_id));
    if (state.stop) row.emplace_back("stop", ComponentStopValue(*state.stop));
    row.emplace_back("eligibility", CanonicalValue(core::RecoveryFact(state).eligibility));
    if (state.fault) {
      const auto &fault = *state.fault;
      CanonicalValue::Array concerns;
      for (const auto &id : fault.concerns) concerns.emplace_back(id);
      CanonicalValue::Object cause{{"code", CanonicalValue(std::string(core::to_string(fault.code)))},
          {"message", CanonicalValue(fault.message)}, {"clearable", CanonicalValue(fault.clearable)},
          {"operator_action", CanonicalValue(std::string(core::to_string(fault.operator_action)))},
          {"concerns", CanonicalValue(std::move(concerns))}};
      if (fault.vendor_code) cause.emplace_back("vendor_code", CanonicalValue(*fault.vendor_code));
      if (fault.vendor_text) cause.emplace_back("vendor_text", CanonicalValue(*fault.vendor_text));
      row.emplace_back("cause", CanonicalValue(std::move(cause)));
    } else if (state.stop) {
      const auto &stop = *state.stop;
      CanonicalValue::Object cause{{"code", CanonicalValue(std::string(core::to_string(stop.code)))},
          {"message", CanonicalValue(stop.message)}, {"clearable", CanonicalValue(true)},
          {"operator_action", CanonicalValue("recover")}, {"concerns", CanonicalValue(CanonicalValue::Array{})}};
      if (stop.vendor_code) cause.emplace_back("vendor_code", CanonicalValue(*stop.vendor_code));
      if (stop.vendor_text) cause.emplace_back("vendor_text", CanonicalValue(*stop.vendor_text));
      row.emplace_back("cause", CanonicalValue(std::move(cause)));
    } else row.emplace_back("cause", CanonicalValue(nullptr));
    return CanonicalValue(std::move(row));
  };
  CanonicalValue::Array components;
  if (raw.value().owner) components.push_back(component(*raw.value().owner));
  components.push_back(component(raw.value().member));
  const auto snapshot_id = RecoverySnapshotId(*product, start_id_text_, *command.component_id,
                                               composition_access_.current);
  return CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
      {"command", CanonicalValue("component_recovery_preflight")}, {"ok", CanonicalValue(true)},
      {"preflight", CanonicalValue(CanonicalValue::Object{
          {"snapshot_id", CanonicalValue(snapshot_id)},
          {"components", CanonicalValue(std::move(components))}})}});
}

CanonicalValue ExecutionCommandSurface::ComponentActionResponse(const Command &command) const {
  Require(command.component_id.has_value() && command.component_action.has_value(),
          "component action command has no component or action");
  if (!composition_access_.component_runtime)
    return ErrorResponse("component_not_found", "The component is not in the cell",
                         {{"component_id", *command.component_id}});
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
              {"stale_generation", "Configuration changed; confirm again", {}});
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
    return ErrorResponse(accepted.error().code, accepted.error().message,
                         accepted.error().details);
  return CanonicalValue(CanonicalValue::Object{
      {"accepted", CanonicalValue(CanonicalValue::Object{
                       {"action", CanonicalValue(std::string(
                                      core::to_string(accepted.value().action)))},
                       {"component_id", CanonicalValue(*command.component_id)},
                       {"started_at_ns", content_identity::nonnegative_int64_value(
                                             accepted.value().started_at_ns)}})},
      {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
      {"command", CanonicalValue("component_action")},
      {"ok", CanonicalValue(true)}});
}

CanonicalValue ExecutionCommandSurface::SetRuntimeScaleControlResponse(
    const Command &command, core::ResourceAddressedExecutionKernel &addressed_kernel) const {
  Require(command.runtime_scale_control.has_value(), "speed change command has no request");
  // OD-414: no motion runs during an Apply; the change is refused at once,
  // never queued behind the composition lock the Apply holds.
  if (composition_access_.apply_in_progress.load(std::memory_order_acquire))
    return ErrorResponse("apply_in_progress",
                         "a speed change is not accepted while an Apply is in progress");
  if (!composition_access_.physical_cell.load(std::memory_order_acquire))
    return OwnerNotReadyResponse(command);
  if (!manager_liveness_admission_.Allows(
          component_manager::detail::ManagerLivenessCommandClass::kEffectful))
    return ErrorResponse("manager_liveness_not_current",
                         "ordinary execution command requires an exact current unfenced "
                         "Manager lease");
  // The Kernel records the setting (latest value wins, OD-72) and applies it
  // to the current participants; a motion started later is seeded with it.
  const auto result = addressed_kernel.set_runtime_scale_control(*command.runtime_scale_control);
  if (!result.ok())
    return CanonicalValue(CanonicalValue::Object{
        {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
        {"error", ErrorValue(result.error())},
        {"ok", CanonicalValue(false)},
    });
  return CanonicalValue(CanonicalValue::Object{
      {"accepted", RuntimeScaleControlAcceptedValue(result.value())},
      {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
      {"command", CanonicalValue("set_runtime_scale_control")},
      {"ok", CanonicalValue(true)},
  });
}

CanonicalValue ExecutionCommandSurface::SetIoOutputResponse(
    const Command &command, core::ResourceAddressedExecutionKernel &addressed_kernel) const {
  Require(command.io_output_signal.has_value(), "set I/O output command has no signal");
  const auto &signal = *command.io_output_signal;
  const auto &component_id = signal.controllable_component_id.value();
  const auto target = composition_access_.component_runtime
                          ? composition_access_.component_runtime->AdapterForEffect(component_id)
                          : HostComponentRuntime::EffectAdapter{};
  const auto &adapter = target.adapter;
  if (!adapter)
    return ErrorResponse("component_not_found", "The component is not in the cell",
                         {{"component_id", component_id}});
  std::optional<ExecutionCompositionAccess::TransportAdmission> transport_admission;
  if (target.uses_shared_transport) {
    auto acquired = composition_access_.TryTransportEffect();
    if (!acquired)
      return ErrorResponse("component_action_in_progress", "A shared transport recovery is in progress",
                           {{"component_id", component_id}, {"effect", "none"}});
    transport_admission.emplace(std::move(*acquired));
  }
#if defined(MANYFORGE_ROS2_CONTROL_EXECUTION_HOST)
  if (target.uses_adapter_transport && composition_access_.adapter_output_fault) {
    if (const auto fault = composition_access_.adapter_output_fault(component_id))
      return ErrorResponse(fault->code, fault->message, fault->details);
  }
  if (const auto *driver = dynamic_cast<const IoProviderDriverRecord *>(adapter.get())) {
    const auto owner = driver->RosOwner();
    if (owner && owner->executor_failure_started())
      return ErrorResponse("ros_transport_executor_failed", "The I/O transport executor has failed",
                           {{"component_id", component_id}, {"effect", "none"}});
    if (composition_access_.transport_output_fault) {
      if (const auto fault = composition_access_.transport_output_fault(component_id, owner))
        return ErrorResponse(fault->code, fault->message, fault->details);
    }
  }
#endif
  const auto admitted = addressed_kernel.admit_output_write(signal, command.io_output_manual);
  if (!admitted.ok())
    return ErrorResponse(admitted.error().code, admitted.error().message,
                         admitted.error().details);
  const auto capabilities = adapter->capabilities();
  auto *const writer = dynamic_cast<IIoOutputWriter *>(adapter.get());
  if (writer == nullptr ||
      std::find(capabilities.begin(), capabilities.end(), core::Capability::kIoManualWrite) ==
          capabilities.end())
    return ErrorResponse("component_action_unsupported",
                         "This component doesn't support writing its outputs",
                         {{"component_id", component_id}, {"signal_name", signal.name}});
  const auto written = writer->SetOutput(signal.name, command.io_output_value, {});
  // Canonical objects list their keys in order.
  CanonicalValue::Object result;
  if (written.error)
    result.emplace_back("error", CanonicalValue(CanonicalValue::Object{
                                     {"code", CanonicalValue(written.error->code)},
                                     {"message", CanonicalValue(written.error->message)}}));
  result.emplace_back("outcome",
                      CanonicalValue(std::string(core::to_string(written.outcome))));
  return CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
      {"command", CanonicalValue("set_io_output")},
      {"ok", CanonicalValue(true)},
      {"result", CanonicalValue(std::move(result))}});
}

[[nodiscard]] CanonicalValue
ExecutionCommandSurface::ResetRobotPositionCapabilityResponse(
    Composition &composition, const core::ProjectionRevisionDTO &projection) const {
  auto capability = composition_access_.reset_robot_position_capability
      ? composition_access_.reset_robot_position_capability(composition)
      : core::Result<ProgramResetPositionCapability>::Ok(ProgramResetPositionCapability{
            false, "The active Deployment has no qualified simulator position-reset capability"});
  if (!capability.ok())
    return ErrorResponse(capability.error().code, capability.error().message,
                         capability.error().details);
  const auto &value = capability.value();
  Require(value.available == !value.reason.has_value(),
          "Reset position capability has an inconsistent reason");
  return CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
      {"command", CanonicalValue("reset_robot_position_capability")},
      {"ok", CanonicalValue(true)},
      {"identity", IdentityValue(composition, projection)},
      {"reset_robot_position", CanonicalValue(CanonicalValue::Object{
          {"available", CanonicalValue(value.available)},
          {"reason", value.reason ? CanonicalValue(*value.reason) : CanonicalValue(nullptr)}})}});
}

[[nodiscard]] CanonicalValue
ExecutionCommandSurface::ResetRobotPositionResponse(
    Composition &composition, const ProgramResetPositionRequest &request,
    const std::stop_token stop_token) const {
  if (!composition_access_.reset_robot_position)
    return ErrorResponse("program_cycle_reset_position_unavailable",
                         "The active Deployment has no qualified simulator position-reset capability",
                         {{"effect_disposition", "known_no_effect"}});
  const auto result = composition_access_.reset_robot_position(composition, request, stop_token);
  if (!result.ok())
    return ErrorResponse(result.error().code, result.error().message, result.error().details);
  return CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
      {"command", CanonicalValue("reset_robot_position")}, {"ok", CanonicalValue(true)}});
}

[[nodiscard]] CanonicalValue
ExecutionCommandSurface::EventsResponse(const Command &command) const {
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
  CanonicalValue::Object metadata{
      {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
      {"command", CanonicalValue("events")},
      {"execution_owner_ready", CanonicalValue(execution_owner_ready)},
      {"carried_object_last_losses", CarriedObjectLastLossesValue()},
      {"carried_object_lost_signals", CarriedObjectLostSignalsValue()},
      {"runtime_faults", RuntimeFaultsValue(owner)},
  };
  // Kernel memory Stop facts (K18), the same members as the stream state.
  AppendStopStreamFacts(metadata, owner.get_stop_stream_facts());
  for (auto &field : ComponentModelFields(owner, ComponentModelRead::kState))
    metadata.push_back(std::move(field));
  const auto failure = [&](const core::ErrorDTO &error) {
    // Page diagnostics can contain arbitrary backend/exception text. Use the
    // same bounded canonical projection as the retained Kernel write fault.
    core::ErrorDTO diagnostic{
        core::bounded_operation_journal_diagnostic_text(error.code, 256U),
        core::bounded_operation_journal_diagnostic_text(error.message, 1024U), {}};
    for (const auto &[key, value] : error.details) {
      if (diagnostic.details.size() >= 8U) break;
      // Encoding can make distinct source keys identical. Keep the first
      // diagnostic rather than creating invalid duplicate JSON members.
      diagnostic.details.emplace(
          core::bounded_operation_journal_diagnostic_text(key, 64U),
          core::bounded_operation_journal_diagnostic_text(value, 256U));
    }
    auto response = metadata;
    response.emplace_back("error", ErrorValue(diagnostic));
    response.emplace_back("ok", CanonicalValue(false));
    return CanonicalValue(std::move(response));
  };
  try {
    // One same-lock owner read supplies catalog identity AND pending/ready
    // baseline. Keep both independent of page I/O and projection progress.
    auto global_fields =
        InterruptRuleEventMetadataFields(owner.ReadInterruptRuleStateBaseline());
    for (auto &field : global_fields) metadata.push_back(std::move(field));
    // Active TCP: read before the page, so no row of it is newer.
    metadata.emplace_back("active_tcp_baseline", ActiveTcpBaselineValue());
    auto *const journal = composition_access_.operation_journal.load();
    Require(journal != nullptr,
            "operational events have no stable cell journal owner");
    const auto page =
        journal->ReadOperationalEvents(command.after_sequence, command.event_limit);
    if (!page.ok()) return failure(page.error());
    const auto admission = owner.GetAuthoringAdmission();
    // Progress remains presentation-only on this same existing read.
    metadata.emplace_back("admission_generation", CanonicalValue(
        static_cast<double>(admission.admission_generation.value())));
    metadata.emplace_back("event_page", OperationEventPageValue(page.value()));
    metadata.emplace_back("operation_progress",
                          OperationProgressValue(owner));
    metadata.emplace_back("ok", CanonicalValue(true));
    return CanonicalValue(std::move(metadata));
  } catch (const std::exception &error) {
    // Match the ordinary command error without losing the independent facts.
    return failure(core::ErrorDTO{"execution_command_invalid", error.what(), {}});
  } catch (...) {
    return failure(core::ErrorDTO{"execution_command_invalid",
                                 "operational event page read threw", {}});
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

CanonicalValue ExecutionCommandSurface::ActiveTcpResponse(Composition *composition,
                                                          const bool reset) const {
  if (composition != nullptr && reset) {
    const auto result = ResetCompositionActiveTcps(*composition, composition_access_);
    if (!result.ok())
      return ErrorResponse(result.error().code, result.error().message, result.error().details);
  }
  return CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
      {"command", CanonicalValue(reset ? "reset_active_tcp" : "read_active_tcp")},
      {"ok", CanonicalValue(true)},
      {"robots", composition == nullptr
                     ? CanonicalValue(CanonicalValue::Array{})
                     : ActiveTcpBaselineValue(*composition)}});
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

void ExecutionCommandSurface::RouteEngineRequest(engine_link::Request request) {
  engine_router_.Route(std::move(request));
}

CanonicalValue ExecutionCommandSurface::EventStreamState() const {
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
  auto operations = OperationTableValue(table);
  // The same owner facts as the `events` reply, read the same way.
  auto state = InterruptRuleEventMetadataFields(owner.ReadInterruptRuleStateBaseline());
  state.emplace_back("active_tcp_baseline", ActiveTcpBaselineValue());
  state.emplace_back("admission_generation",
                     CanonicalValue(static_cast<double>(
                         owner.GetAuthoringAdmission()
                             .admission_generation.value())));
  state.emplace_back("carried_object_last_losses",
                     CarriedObjectLastLossesValue());
  state.emplace_back("carried_object_lost_signals",
                     CarriedObjectLostSignalsValue());
  state.emplace_back("execution_owner_ready",
                     CanonicalValue(execution_owner_ready));
  // Kernel memory only, raised on the change signal after every change of
  // these facts (K18); the runner reconciles its run from them (§6.3.2).
  AppendStopStreamFacts(state, owner.get_stop_stream_facts());
  state.emplace_back("operations", std::move(operations));
  // OD-213 (1): the planning jobs' states (never their results), so a
  // RUNNING planning node reads its job from the stream, not every tick.
  state.emplace_back("planning_jobs",
                     PlanningJobsStreamValue(planning_jobs_.StreamRows()));
  state.emplace_back("runtime_faults", RuntimeFaultsValue(owner));
  for (auto &field : ComponentModelFields(owner, ComponentModelRead::kState))
    state.push_back(std::move(field));
  return CanonicalValue(std::move(state));
}

// --- The engine's pushed facts (contract §4, S1.6) --------------------------
// Each read is memory only, one short section of its owner, made on the facts
// publisher's thread with no lock of the surface held. None reads the journal
// (the event stream above still does, for observers; O1).

engine_facts::Source ExecutionCommandSurface::EngineFactSource() {
  return engine_facts::Source{
      [this] { return EngineFactCell(); },
      [this] { return EngineFactRunScope(); },
      [this](const std::uint64_t event_id) { return EngineFactStop(event_id); },
      [this](const std::vector<std::uint64_t> &ids) { return EngineFactOperations(ids); },
      [this] { return EngineFactRuleStates(); },
      [this] { return EngineFactSystemValues(); },
      [this] { return EngineFactJobs(); },
      [this] { return EngineFactGripperStatuses(); },
      [this] { return EngineFactResetPositionCapability(); }};
}

std::optional<CanonicalValue::Object> ExecutionCommandSurface::EngineFactResetPositionCapability() const {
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
    return CanonicalValue::Object{{"available", CanonicalValue(false)},
                                  {"expected_deployment_identity", CanonicalValue(nullptr)},
                                  {"reason", CanonicalValue(std::move(reason))}};
  };
  if (current == nullptr) return unavailable("The execution host has no active composition");
  auto capability = composition_access_.reset_robot_position_capability
      ? composition_access_.reset_robot_position_capability(*current)
      : core::Result<ProgramResetPositionCapability>::Ok(ProgramResetPositionCapability{
            false, "The active Deployment has no qualified simulator position-reset capability"});
  if (!capability.ok())
    return unavailable("Position-reset capability is unavailable (" + capability.error().code + ")");
  const auto fields = IdentityFields(*current, current->projection_revision);
  CanonicalValue::Object identity;
  for (const auto &[name, value] : fields)
    if (name == "application_start_id" || name == "active_publication_generation" ||
        name == "retained_bundle_id" || name == "graph_revision")
      identity.emplace_back(name, value);
  const auto &value = capability.value();
  return CanonicalValue::Object{
      {"available", CanonicalValue(value.available)},
      {"expected_deployment_identity", CanonicalValue(std::move(identity))},
      {"reason", value.reason ? CanonicalValue(*value.reason) : CanonicalValue(nullptr)}};
}

std::optional<CanonicalValue::Object> ExecutionCommandSurface::EngineFactCell() const {
  auto *const owner = composition_access_.addressed_kernel.load();
  if (owner == nullptr) return std::nullopt;
  // F8: the latch with its causes, the component states and faults, the
  // Kernel's blocks, the runtime faults and the admission generation. The
  // control read takes the composition lock with try_lock only; its signal
  // samples are not part of the fact (they change at the sample rate, E6).
  const auto authoring = owner->GetAuthoringAdmission();
  CanonicalValue::Object cell{
      {"admission_generation",
       CanonicalValue(static_cast<double>(authoring.admission_generation.value()))},
      // The cell admission's `authoring_allowed` (cell_admission_command_codec
      // `authoring_admission`): the engine's check before a scene preparation.
      {"authoring_allowed", CanonicalValue(authoring.authoring_allowed)},
      {"runtime_faults", RuntimeFaultsValue(*owner)}};
  for (auto &[name, value] : ComponentModelFields(*owner, ComponentModelRead::kControl))
    if (name == "cell_latch" || name == "component_states" || name == "rule_holds" ||
        name == "execution_blocks")
      cell.emplace_back(std::move(name), std::move(value));
  return cell;
}

engine_facts::RunScopeRead ExecutionCommandSurface::EngineFactRunScope() const {
  engine_facts::RunScopeRead read;
  auto *const owner = composition_access_.addressed_kernel.load();
  if (owner == nullptr) return read;
  const auto facts = owner->get_stop_stream_facts();
  if (facts.last_stop_event_id) read.last_stop_event_id = facts.last_stop_event_id->value();
  if (!facts.program_run_hold) return read;
  const auto run = facts.program_run_hold->program_run_id;
  // F3: the scope (claim generation, hold revision, the ready, held,
  // stopping and faulted node indices, D17's node mask) and the hold facts.
  const auto scope = owner->get_program_execution_scope(run);
  if (!scope.ok()) return read;  // The claim ended between the two reads.
  read.program_run_id = run.value();
  read.value.emplace_back("scope", ProgramExecutionScopeValue(scope.value()));
  AppendStopStreamFacts(read.value, facts);
  return read;
}

std::optional<CanonicalValue::Object>
ExecutionCommandSurface::EngineFactStop(const std::uint64_t event_id) const {
  auto *const owner = composition_access_.addressed_kernel.load();
  if (owner == nullptr || event_id == 0U) return std::nullopt;
  const auto record = owner->read_stop(core::StopEventId(event_id));
  if (!record.ok()) return std::nullopt;  // Left the ring.
  auto value = StopEventStatusValue(record.value());
  if (!value.is_object()) return std::nullopt;
  return value.as_object();
}

std::vector<std::pair<std::uint64_t, CanonicalValue::Object>>
ExecutionCommandSurface::EngineFactOperations(const std::vector<std::uint64_t> &operation_ids) {
  std::vector<std::pair<std::uint64_t, CanonicalValue::Object>> rows;
  auto *const owner = composition_access_.addressed_kernel.load();
  if (owner == nullptr) return rows;
  // OD-396: which operations' participants published a newer assessment.
  const auto owed = owner->get_operation_table().recovery_assessment_refresh_owed;
  for (const auto id : operation_ids) {
    const core::OperationNumber operation_id(id);
    const auto projection = owner->get_operation_projection(operation_id);
    if (!projection.ok()) {
      engine_fact_recovery_.erase(id);
      continue;  // Gone: no longer pushed.
    }
    const bool resident = projection.value().resident;
    const auto &state = projection.value().operation;
    const std::optional<std::uint64_t> stop =
        state.stop_event_id ? std::optional<std::uint64_t>(state.stop_event_id->value())
                            : std::nullopt;
    auto cached = engine_fact_recovery_.find(id);
    const bool stale = cached == engine_fact_recovery_.end() ||
                       cached->second.operation_revision != state.operation_revision.value() ||
                       cached->second.stop_event_id != stop ||
                       std::find(owed.begin(), owed.end(), operation_id) != owed.end();
    if (stale && resident) {
      // The full assessment (D17), published by this read when it changed.
      // Refused while a Stop's effect is in flight: read again at a later
      // cut (the Stop's end raises the change signal).
      const auto recovery = owner->get_operation_recovery_assessment(operation_id);
      if (recovery.ok()) {
        cached = engine_fact_recovery_
                     .insert_or_assign(
                         id, EngineFactRecovery{
                                 state.operation_revision.value(), stop,
                                 RecoveryAssessmentValue(recovery.value().assessment),
                                 RecoveryParticipantsValue(recovery.value().participants)})
                     .first;
      } else if (cached != engine_fact_recovery_.end()) {
        engine_fact_recovery_.erase(cached);
        cached = engine_fact_recovery_.end();
      }
    }
    CanonicalValue::Object value{
        {"operation", OperationTableStateValue(state)},
        {"operation_id", CanonicalValue(static_cast<double>(id))},
        {"recovery_assessment", cached != engine_fact_recovery_.end()
                                    ? cached->second.recovery_assessment
                                    : CanonicalValue(nullptr)},
        {"recovery_participants", cached != engine_fact_recovery_.end()
                                      ? cached->second.participants
                                      : CanonicalValue(CanonicalValue::Array{})},
        // The operation table's `resident`: false in the operation's last F4,
        // once the Kernel retired it (the publisher then stops pushing it).
        {"resident", CanonicalValue(resident)}};
    rows.emplace_back(id, std::move(value));
    if (!resident)
      engine_fact_recovery_.erase(id);
  }
  return rows;
}

std::vector<std::pair<std::string, CanonicalValue::Object>>
ExecutionCommandSurface::EngineFactRuleStates() const {
  std::vector<std::pair<std::string, CanonicalValue::Object>> rows;
  auto *const owner = composition_access_.addressed_kernel.load();
  if (owner == nullptr) return rows;
  // F6: state, sequence (every change), at_ns; evaluated at the source, a
  // wait on the rule is kept there (D8). `read_keys`: the installed rule's
  // condition keys (contract F6 "the rule catalog at install").
  for (const auto &fact : owner->read_rule_state_facts()) {
    CanonicalValue::Array keys;
    for (const auto &key : fact.read_keys) keys.emplace_back(key);
    rows.emplace_back(
        fact.rule_id.value(),
        CanonicalValue::Object{
            {"at_ns", CanonicalValue(static_cast<double>(fact.changed_at_ns))},
            {"installed", CanonicalValue(true)},
            {"read_keys", CanonicalValue(std::move(keys))},
            {"sequence", CanonicalValue(static_cast<double>(fact.sequence))},
            {"state", CanonicalValue(std::string(core::io_global_rule_state_token(fact.state)))}});
  }
  return rows;
}

std::optional<std::vector<engine_facts::SubjectValue>>
ExecutionCommandSurface::EngineFactSystemValues() const {
  std::vector<engine_facts::SubjectValue> rows;
  {
    // F7 `active_tcp`, per robot: try_lock, never behind an Apply.
    std::shared_lock composition_lock(composition_access_.mutex, std::try_to_lock);
    if (!composition_lock.owns_lock()) return std::nullopt;
    const auto robots = composition_access_.current != nullptr
                            ? ActiveTcpBaselineValue(*composition_access_.current)
                            : CanonicalValue(CanonicalValue::Array{});
    for (const auto &robot : robots.as_array()) {
      const auto *component = robot.find_object_member("component_id");
      const auto *entry = robot.find_object_member("entry");
      const auto *sequence = robot.find_object_member("sequence");
      const auto *generation = robot.find_object_member("registration_generation");
      if (component == nullptr || entry == nullptr || sequence == nullptr ||
          generation == nullptr)
        continue;
      rows.push_back(
          {{{"kind", CanonicalValue("active_tcp")},
            {"target", CanonicalValue(CanonicalValue::Object{{"component_id", *component}})}},
           {{"entry", *entry},
            {"registration_generation", *generation},
            {"sequence", *sequence}}});
    }
  }
  // F7 `grasp_lost`, per carrier target: the newest loss.
  std::map<std::pair<std::string, std::string>, CanonicalValue::Object> losses;
  const auto lost = CarriedObjectLostSignalsValue();
  for (const auto &row : lost.as_array()) {
    const auto *component = row.find_object_member("controllable_component_id");
    const auto *target = row.find_object_member("command_target_id");
    const auto *object = row.find_object_member("scene_resource_id");
    const auto *sequence = row.find_object_member("loss_event_id");
    if (component == nullptr || target == nullptr || object == nullptr || sequence == nullptr ||
        !component->is_string() || !target->is_string())
      continue;
    losses.insert_or_assign({component->as_string(), target->as_string()},
                            CanonicalValue::Object{{"object", *object}, {"sequence", *sequence}});
  }
  for (auto &[target, value] : losses)
    rows.push_back({{{"kind", CanonicalValue("grasp_lost")},
                     {"target", CanonicalValue(CanonicalValue::Object{
                                    {"command_target_id", CanonicalValue(target.second)},
                                    {"component_id", CanonicalValue(target.first)}})}},
                    std::move(value)});
  return rows;
}

std::vector<std::pair<std::string, CanonicalValue::Object>>
ExecutionCommandSurface::EngineFactJobs() const {
  std::vector<std::pair<std::string, CanonicalValue::Object>> rows;
  // F9: the job table's states (its own leaf lock), never the results.
  const auto jobs = PlanningJobsStreamValue(planning_jobs_.StreamRows());
  for (const auto &row : jobs.as_array()) {
    const auto *job_id = row.find_object_member("job_id");
    const auto *state = row.find_object_member("state");
    if (job_id == nullptr || state == nullptr || !job_id->is_string()) continue;
    rows.emplace_back(job_id->as_string(), CanonicalValue::Object{{"state", *state}});
  }
  return rows;
}

CanonicalValue ExecutionCommandSurface::OperationProgressValue(
    core::ResourceAddressedExecutionKernel &owner) const {
  CanonicalValue::Array operation_progress;
  // Resident manual operations (no run).
  for (const auto &operation : owner.get_resident_operations(std::nullopt)) {
    if (operation.state != core::OperationStateKind::kExecuting ||
        operation.participants.size() != 1U)
      continue;
    operation_progress.emplace_back(CanonicalValue::Object{
        {"operation_id", CanonicalValue(static_cast<double>(operation.operation_id.value()))},
        {"operation_revision", CanonicalValue(static_cast<double>(
                                   operation.operation_revision.value()))},
        {"progress", CanonicalValue(operation.participants.front().progress)},
    });
  }
  return CanonicalValue(std::move(operation_progress));
}

CanonicalValue ExecutionCommandSurface::EventStreamProgress() const {
  auto &owner = StableKernel();
  return OperationProgressValue(owner);
}

CanonicalValue
ExecutionCommandSurface::EventStreamPage(const std::uint64_t after) const {
  auto *const journal = composition_access_.operation_journal.load();
  Require(journal != nullptr,
          "operational events have no stable cell journal owner");
  const auto page = journal->ReadOperationalEvents(after, kMaximumEventPage);
  if (!page.ok())
    Fail(page.error().code + ": " + page.error().message);
  return OperationEventPageValue(page.value());
}

std::optional<CanonicalValue> ExecutionCommandSurface::ExecuteProgramCommand(
    const Command &command, ExecutionProduct &product,
    core::ResourceAddressedExecutionKernel *owner) {
    if (command.kind == CommandKind::kSetMockIoRunPaused) {
      Require(owner != nullptr && command.mock_run_simulation_pause.has_value(),
              "Run Mock simulation clock has no stable Kernel or request");
      return MockRunPauseResponse(*command.mock_run_simulation_pause, *owner);
    }
    if (command.kind == CommandKind::kEndMockIoNodeSimulation) {
      Require(owner != nullptr && command.mock_node_simulation_end.has_value(), "Mock simulation end has no stable Kernel or scope");
      return MockNodeSimulationResponse(*command.mock_node_simulation_end, nullptr, product, *owner);
    }
    if (command.kind == CommandKind::kStartMockIoNodeSimulation) {
      Require(owner != nullptr, "Mock simulation has no stable Kernel owner");
      return MockNodeSimulationResponse(command.mock_node_simulation->scope,
                                        &command.mock_node_simulation->signals, product, *owner);
    }
    if (command.kind == CommandKind::kReadProgramExecutionScope) {
      const auto result =
          owner
              ->get_program_execution_scope(
              *command.program_run_id);
      if (!result.ok())
        return ErrorResponse(result.error().code, result.error().message,
                             result.error().details);
      return CanonicalValue(CanonicalValue::Object{
          {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
          {"command", CanonicalValue("read_program_execution_scope")},
          {"ok", CanonicalValue(true)},
          {"scope", ProgramExecutionScopeValue(result.value())}});
    }
    if (command.kind == CommandKind::kRegisterProgramCapture) {
      const auto capture = product.target_resolver
          ? product.target_resolver->ResolveProgramCapture(*command.program_capture)
          : detail::ResolveSealedProgramCapture(*command.program_capture,
                product.program, product.program_binding, *product.bundle);
      const auto result =
          capture.ok() ? owner
                             ->register_program_run_capture(capture.value())
                       : core::Result<void>::Err(capture.error());
      if (!result.ok()) {
        return CanonicalValue(CanonicalValue::Object{
            {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
            {"error", ErrorValue(result.error())},
            {"ok", CanonicalValue(false)},
        });
      }
      return CanonicalValue(CanonicalValue::Object{
          {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
          {"command", CanonicalValue("register_program_run_capture")},
          {"ok", CanonicalValue(true)},
          {"program_run_id",
           CanonicalValue(static_cast<double>(capture.value().program_run_id.value()))},
          {"claim_generation", CanonicalValue(static_cast<double>(
                                   capture.value().claim_generation.value()))},
      });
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
        return ErrorResponse(result.error().code, result.error().message,
                             result.error().details);
      return CanonicalValue(CanonicalValue::Object{
          {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
          {"command", CanonicalValue(
                          command.kind == CommandKind::kStartProgramSelection
                              ? "start_program_selection"
                              : "release_program_selection")},
          {"ok", CanonicalValue(true)},
          {"scope", ProgramExecutionScopeValue(result.value())}});
    }
    if (command.kind == CommandKind::kCheckProgramNodeMotionAttention) {
      const auto result =
          owner
              ->check_program_node_motion_attention(
                  *command.program_node_attention);
      if (!result.ok())
        return ErrorResponse(result.error().code, result.error().message,
                             result.error().details);
      return CanonicalValue(CanonicalValue::Object{
          {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
          {"command",
           CanonicalValue("check_program_node_motion_attention")},
          {"ok", CanonicalValue(true)}});
    }
    if (command.kind == CommandKind::kReleaseHalt) {
      const auto result =
          owner->release_halt(*command.program_run_id, command.expected_hold_revision);
      if (!result.ok()) {
        return CanonicalValue(CanonicalValue::Object{
            {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
            {"error", ErrorValue(result.error())},
            {"ok", CanonicalValue(false)},
        });
      }
      return CanonicalValue(CanonicalValue::Object{
          {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
          {"command", CanonicalValue("release_halt")},
          {"ok", CanonicalValue(true)},
          // null: the run is not the current claim (no effect).
          {"scope", result.value() ? ProgramExecutionScopeValue(*result.value())
                                   : CanonicalValue(nullptr)},
      });
    }
    return std::nullopt;
}

CanonicalValue ExecutionCommandSurface::ExecuteLogicalProduct(
    const Command &command, ExecutionProduct &product) {
  Require(product.bundle &&
              product.bundle->value().cell_graph.controllable_components.empty(),
          "logical command selected a physical component product");
  if (auto result = ExecuteProgramCommand(command, product, &StableKernel()))
    return std::move(*result);
  const auto &projection = product.projection_revision;
  if (command.kind == CommandKind::kReadActiveTcp ||
      command.kind == CommandKind::kReadActiveTcpOrdered ||
      command.kind == CommandKind::kResetActiveTcp)
    return ActiveTcpResponse(nullptr, command.kind == CommandKind::kResetActiveTcp);
  if (command.kind == CommandKind::kIdentity)
    return IdentityResponse(product, projection);
  const auto identity = IdentityValue(product, projection);
  const auto targets = CanonicalValue(CanonicalValue::Object{
      {"components", CanonicalValue(CanonicalValue::Array{})},
      {"schema_version", CanonicalValue("manyforge.execution_targets.v5")}});
  // No direct-control target exists here, so no manual operation is this
  // cell's: a result retained from the previous physical cell is not published.
  const auto control = CanonicalValue(CanonicalValue::Object{
      {"cell_stop_action", CellStopActionValue(StableKernel().cell_stop_action_projection())},
      {"manual_operations", CanonicalValue(CanonicalValue::Array{})},
      {"observed_targets", CanonicalValue(CanonicalValue::Array{})},
      {"runtime_scale_control", CanonicalValue(nullptr)},
      {"schema_version", CanonicalValue("manyforge.execution_control_state.v8")}});
  if (command.kind == CommandKind::kTargets)
    return CanonicalValue(CanonicalValue::Object{
        {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
        {"command", CanonicalValue("targets")}, {"identity", identity},
        {"ok", CanonicalValue(true)}, {"targets", targets}});
  if (command.kind == CommandKind::kControlState)
    return CanonicalValue(CanonicalValue::Object{
        {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
        {"command", CanonicalValue("control_state")}, {"identity", identity},
        {"ok", CanonicalValue(true)}, {"control_state", control}});
  if (command.kind == CommandKind::kStatus)
    return CanonicalValue(CanonicalValue::Object{
        {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
        {"command", CanonicalValue("status")}, {"ok", CanonicalValue(true)},
        {"status", CanonicalValue(CanonicalValue::Object{
            {"schema_version", CanonicalValue("manyforge.execution_status.v4")},
            {"identity", identity}, {"targets", targets}, {"control_state", control},
            // No physical component, so no robot engine and no check rows.
            {"runtime_collision_checks", CanonicalValue(CanonicalValue::Array{})}})}});
  // Effect dispatch continues to require an actual physical Composition.
  return OwnerNotReadyResponse(command);
}

[[nodiscard]] CanonicalValue
  ExecutionCommandSurface::Execute(const Command &command, Composition &composition,
          const core::ProjectionRevisionDTO &projection,
          const std::stop_token planning_stop_token,
          const std::optional<core::ProjectionRevisionDTO> &latched_scene) {
    if (auto result = ExecuteProgramCommand(command, composition,
                                             composition.active_addressed_kernel()))
      return std::move(*result);
    if (command.kind == CommandKind::kStatus) {
      return StatusResponse(composition, projection);
    }
    if (command.kind == CommandKind::kIdentity) {
      return IdentityResponse(composition, projection);
    }
    if (command.kind == CommandKind::kResetRobotPositionCapability) {
      return ResetRobotPositionCapabilityResponse(composition, projection);
    }
    if (command.kind == CommandKind::kResetRobotPosition) {
      return ResetRobotPositionResponse(composition, *command.reset_robot_position, planning_stop_token);
    }
    if (command.kind == CommandKind::kTargets) {
      return TargetsResponse(composition, projection);
    }
    if (command.kind == CommandKind::kControlState) {
      return ControlStateResponse(composition, projection);
    }
    if (command.kind == CommandKind::kObservation) {
      return ObservationResponse(composition);
    }
    if (command.kind == CommandKind::kResolveAttachActiveTcp) {
      if (!composition.target_resolver)
        return ErrorResponse("attach_holder_unavailable", "Applied holder resolver is unavailable");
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
        return ErrorResponse(frame.error().code, frame.error().message, frame.error().details);
      return CanonicalValue(CanonicalValue::Object{
          {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
          {"command", CanonicalValue("resolve_attach_active_tcp")},
          {"ok", CanonicalValue(true)}, {"frame", CanonicalValue(CanonicalValue::Object{
              {"component_id", CanonicalValue(frame.value().component_id.value())},
              {"frame_id", CanonicalValue(frame.value().frame_id.value())}})}});
    }
    if (command.kind == CommandKind::kReadActiveTcp ||
        command.kind == CommandKind::kReadActiveTcpOrdered)
      return ActiveTcpResponse(&composition, false);
    if (command.kind == CommandKind::kStop ||
        command.kind == CommandKind::kStopProgramRun ||
        command.kind == CommandKind::kStopProgramSelection ||
        command.kind == CommandKind::kStopAll ||
        command.kind == CommandKind::kHalt ||
        command.kind == CommandKind::kCellStop ||
        command.kind == CommandKind::kRecognizedStop) {
      return ExecuteStop(command,
                         *composition.active_addressed_kernel());
    }
    if (command.kind == CommandKind::kSetMockIoInput)
      return MockIoInputResponse(*command.mock_io_input_set, composition);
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
      return ErrorResponse(
          "manager_liveness_not_current",
          "ordinary execution command requires an exact current unfenced "
          "Manager lease");
    }
    if (command.kind == CommandKind::kResetActiveTcp)
      return ActiveTcpResponse(&composition, true);
    if (command.kind == CommandKind::kQueryTarget) {
      return QueryTargetResponse(*command.target_query, composition);
    }
    if (command.kind == CommandKind::kQueryOperation) {
      return QueryOperationResponse(*command.operation_query, composition);
    }
    if (command.kind == CommandKind::kRead) {
      const auto projection =
          composition.active_addressed_kernel()
              ->get_operation_projection(
              *command.operation_id);
      if (!projection.ok()) {
        return CanonicalValue(CanonicalValue::Object{
            {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
            {"error", ErrorValue(projection.error())},
            {"ok", CanonicalValue(false)},
        });
      }
      // Active TCP: a move commits its TCP change before its goal is
      // sent, so once it runs or ends this carries it (a failed move included).
      return CanonicalValue(CanonicalValue::Object{
          {"active_tcp",
           ActiveTcpBaselineValue(composition)},
          {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
          {"command", CanonicalValue("read")},
          {"ok", CanonicalValue(true)},
          {"operation", OperationStateValue(projection.value().operation)},
          {"resident", CanonicalValue(projection.value().resident)},
          {"last_control",
           projection.value().last_control.has_value()
               ? ControlAcceptedValue(*projection.value().last_control)
               : CanonicalValue(nullptr)},
          {"control_pending",
           CanonicalValue(projection.value().control_pending)},
      });
    }
    if (command.kind == CommandKind::kGetOperationRecovery) {
      const auto assessment =
          composition.active_addressed_kernel()
              ->get_operation_recovery_assessment(*command.operation_id);
      if (!assessment.ok()) {
        return CanonicalValue(CanonicalValue::Object{
            {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
            {"error", ErrorValue(assessment.error())},
            {"ok", CanonicalValue(false)},
        });
      }
      return CanonicalValue(CanonicalValue::Object{
          {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
          {"command", CanonicalValue("get_operation_recovery")},
          {"ok", CanonicalValue(true)},
          {"operation_revision",
           CanonicalValue(static_cast<double>(
               assessment.value().operation_revision.value()))},
          {"stop_event_id", StopEventIdValue(assessment.value().stop_event_id)},
          {"participants",
           RecoveryParticipantsValue(assessment.value().participants)},
          {"recovery_assessment",
           RecoveryAssessmentValue(assessment.value().assessment)},
      });
    }
    const auto reconcile_error = LastReconcileError();
    if (reconcile_error.has_value()) {
      return CanonicalValue(CanonicalValue::Object{
          {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
          {"error", ErrorValue(*reconcile_error)},
          {"ok", CanonicalValue(false)},
      });
    }
    if (command.kind == CommandKind::kPreviewCapabilityCommand) {
      auto preview =
          composition.active_addressed_kernel()
              ->preview_capability_command(
              *command.operation);
      if (!preview.ok()) {
        return CanonicalValue(CanonicalValue::Object{
            {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
            {"error", ErrorValue(preview.error())},
            {"ok", CanonicalValue(false)},
        });
      }
      auto *const target_composition =
          FindBindingComposition(preview.value().binding, composition);
      if (target_composition == nullptr) {
        return ErrorResponse(
            "execution_target_observation_unavailable",
            "capability preview has no unique qualified target owner");
      }
      return CanonicalValue(CanonicalValue::Object{
          {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
          {"command", CanonicalValue("preview_capability_command")},
          {"ok", CanonicalValue(true)},
          {"preview_receipt",
           CapabilityCommandPreviewReceiptValue(
               preview.value(), *command.operation, *command.operation_digest,
               target_composition->gripper_runtime
                   ? target_composition->gripper_runtime->position_limits()
                   : std::optional<RetainedGripperPositionLimits>{})},
      });
    }
    if (command.kind == CommandKind::kReadManualHandover) {
      const auto result =
          composition.active_addressed_kernel()
              ->get_manual_control_availability(*command.operation);
      if (!result.ok()) {
        return CanonicalValue(CanonicalValue::Object{
            {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
            {"error", ErrorValue(result.error())},
            {"ok", CanonicalValue(false)}});
      }
      CanonicalValue handover(nullptr);
      if (result.value().handover) {
        const auto &held = *result.value().handover;
        const auto &capture = held.capture;
        CanonicalValue::Array indices;
        indices.reserve(held.producer_node_indices.size());
        for (const auto index : held.producer_node_indices)
          indices.emplace_back(static_cast<double>(index));
        handover = CanonicalValue(CanonicalValue::Object{
            {"context",
             CanonicalValue(CanonicalValue::Object{
                 {"claim_generation", CanonicalValue(static_cast<double>(
                                          capture.claim_generation.value()))},
                 {"program_run_id",
                  CanonicalValue(static_cast<double>(capture.program_run_id.value()))},
                 {"hold_revision", CanonicalValue(static_cast<double>(
                                       held.hold_revision))}})},
            {"producer_node_indices", CanonicalValue(std::move(indices))}});
      }
      return CanonicalValue(CanonicalValue::Object{
          {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
          {"command", CanonicalValue("read_manual_handover")},
          {"availability",
           CanonicalValue(CanonicalValue::Object{
               {"available", CanonicalValue(result.value().available)},
               {"cleanup_required",
                CanonicalValue(result.value().cleanup_required)},
               {"unavailable_reason",
                result.value().unavailable_reason
                    ? CanonicalValue(*result.value().unavailable_reason)
                    : CanonicalValue(nullptr)}})},
          {"handover", std::move(handover)},
          {"intent_digest", CanonicalValue(command.operation_digest->value())},
          {"ok", CanonicalValue(true)},
          {"request_key",
           CanonicalValue(
               core::RequestKeyText(command.operation->request_context.request_key))}});
    }
    if (command.kind == CommandKind::kPreviewMotion) {
      if (composition.runtime == nullptr) {
        return ErrorResponse(
            "motion_target_unavailable",
            "motion preview requires an installed motion-capable component");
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
        return ErrorResponse(
            "motion_preview_projection_unavailable",
            "the native owner could not retain an exact collision projection");
      }
      CollisionLeaseRelease release(
          *composition.runtime->collision_publisher,
          inventory->projection_binding.projection_lease_id);
      const auto &selected = inventory->projection_binding.projection_revision;
      if (minimum.has_value() &&
          !core::ProjectionIsSameOrForwardInLineage(selected, *minimum)) {
        return ErrorResponse("scene_changed_during_validation",
                             "motion preview snapshot does not include the capture");
      }
      // The receipt, frame resolution and collision inputs all name this pin.
      preview_intent.expected_scene_revision = selected.scene_revision;
      auto session =
          composition.active_addressed_kernel()
              ->begin_motion_preview_session(
              preview_intent);
      if (!session.ok()) {
        return CanonicalValue(CanonicalValue::Object{
            {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
            {"error", ErrorValue(session.error())},
            {"ok", CanonicalValue(false)},
        });
      }
      auto preview_binding = session.value()->resolve_binding(preview_intent);
      if (!preview_binding.ok()) {
        return CanonicalValue(CanonicalValue::Object{
            {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
            {"error", ErrorValue(preview_binding.error())},
            {"ok", CanonicalValue(false)},
        });
      }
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
      if (!start_state.ok()) {
        return CanonicalValue(CanonicalValue::Object{
            {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
            {"error", ErrorValue(start_state.error())},
            {"ok", CanonicalValue(false)},
        });
      }
      std::optional<core::MotionPathPreview> path_preview;
      auto preview = session.value()->preview_motion(
          preview_intent, std::move(*inventory),
          std::move(start_state.value()), 0U, planning_stop_token, &path_preview);
      constexpr std::size_t kPreviewEnvelopeLimit = 48U * 1024U;
      if (!preview.ok()) {
        CanonicalValue::Object failure{
            {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
            {"error", ErrorValue(preview.error())},
            {"ok", CanonicalValue(false)},
        };
        if (path_preview.has_value()) {
          try {
            auto diagnostic = MotionPathPreviewValue(*path_preview, preview_binding.value(),
                                                     &preview.error().code);
            auto with_diagnostic = failure;
            with_diagnostic.emplace_back("diagnostic_preview", std::move(diagnostic));
            CanonicalValue response(std::move(with_diagnostic));
            if (content_identity::canonical_json(response).size() <= kPreviewEnvelopeLimit)
              return response;
          } catch (const std::exception &) {
            // A diagnostic is optional; preserve the original validation error.
          }
        }
        return CanonicalValue(std::move(failure));
      }
      const auto unavailable = [] {
        return ErrorResponse("motion_path_preview_unavailable",
            "The motion path preview could not be prepared within its size or evidence limits. No motion was sent.");
      };
      if (!path_preview.has_value()) return unavailable();
      std::optional<CanonicalValue> path;
      try {
        path = MotionPathPreviewValue(*path_preview, preview_binding.value());
      } catch (const std::exception &) {
        return unavailable();
      }
      constexpr std::uint64_t kMaxExactJsonInteger = 9007199254740991ULL;
      if (!preview.value().resolved_tcp ||
          preview.value().resolved_tcp->registration_generation == 0U ||
          preview.value().resolved_tcp->registration_generation > kMaxExactJsonInteger ||
          preview.value().resolved_tcp->sequence > kMaxExactJsonInteger)
        return unavailable();
      CanonicalValue response(CanonicalValue::Object{
          {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
          {"command", CanonicalValue("preview_motion")},
          {"ok", CanonicalValue(true)},
          {"preview_receipt",
           MotionPreviewReceiptValue(preview.value(), *command.operation,
                                     *command.operation_digest,
                                     preview_binding.value(), *path)},
      });
      if (content_identity::canonical_json(response).size() <= kPreviewEnvelopeLimit)
        return response;
      return unavailable();
    }
    if (command.kind == CommandKind::kPlanPick ||
        command.kind == CommandKind::kPlanPlace) {
      if (!composition.pick_place_planning_owner) {
        return ErrorResponse(
            "pick_place_planning_owner_unavailable",
            "the selected native process has no joined logical-scene "
            "planning owner");
      }
      const auto sequence_id = command.kind == CommandKind::kPlanPick
                                   ? command.pick_planning->sequence_id
                                   : command.place_planning->sequence_id;
      const auto result =
          command.kind == CommandKind::kPlanPick
              ? composition.pick_place_planning_owner->PlanPick(
                    *command.pick_planning, planning_stop_token, latched_scene)
              : composition.pick_place_planning_owner->PlanPlace(
                    *command.place_planning, planning_stop_token, latched_scene);
      if (!result.ok()) {
        return CanonicalValue(CanonicalValue::Object{
            {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
            {"error", ErrorValue(result.error())},
            {"ok", CanonicalValue(false)},
        });
      }
      const auto command_name =
          command.kind == CommandKind::kPlanPick ? "plan_pick" : "plan_place";
      const auto kind = command.kind == CommandKind::kPlanPick
                            ? core::PickPlaceExecutionKindDTO::kPick
                            : core::PickPlaceExecutionKindDTO::kPlace;
      return CanonicalValue(CanonicalValue::Object{
          {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
          {"command", CanonicalValue(command_name)},
          {"ok", CanonicalValue(true)},
          {"planning_result",
           PickPlacePlanningResultValue(sequence_id, kind, result.value())},
      });
    }
    if (command.kind == CommandKind::kSubmit) {
      auto origin = composition.target_resolver->ValidateExecutionOrigin(
          *command.operation);
      if (!origin.ok()) {
        return CanonicalValue(CanonicalValue::Object{
            {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
            {"error", ErrorValue(origin.error())},
            {"ok", CanonicalValue(false)},
        });
      }
      const auto result =
          composition.active_addressed_kernel()->execute(
              *command.operation);
      if (!result.ok()) {
        CanonicalValue::Object failed{
            {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
            {"error", ErrorValue(result.error())},
            {"ok", CanonicalValue(false)},
        };
        // Active TCP: an immediate step that failed after admission
        // (`immediate_step: admitted`) carries the confirmed values too.
        if (const auto step = result.error().details.find("immediate_step");
            step != result.error().details.end() && step->second == "admitted")
          failed.emplace_back(
              "active_tcp",
              ActiveTcpBaselineValue(composition));
        return CanonicalValue(std::move(failed));
      }
      // Active TCP: the result carries every robot's confirmed Active
      // TCP and its sequence (a Set TCP's is committed when this returns).
      // `operations_change` (OD-213 P4): the operations table's counter read
      // after the acceptance; a pushed table with this counter or a later
      // one includes the accepted operation (or its retirement).
      return CanonicalValue(CanonicalValue::Object{
          {"accepted", AcceptedValue(result.value())},
          {"active_tcp",
           ActiveTcpBaselineValue(composition)},
          {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
          {"command", CanonicalValue("submit")},
          {"ok", CanonicalValue(true)},
          {"operations_change",
           CanonicalValue(static_cast<double>(
               composition.active_addressed_kernel()->get_operation_change()))},
      });
    }
    if (command.kind == CommandKind::kGetRuntimeScaleControl) {
      const auto status =
          composition.active_addressed_kernel()
              ->get_runtime_scale_control(
              *command.runtime_scale_control_selector);
      if (!status.ok()) {
        return CanonicalValue(CanonicalValue::Object{
            {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
            {"error", ErrorValue(status.error())},
            {"ok", CanonicalValue(false)},
        });
      }
      return CanonicalValue(CanonicalValue::Object{
          {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
          {"command", CanonicalValue("get_runtime_scale_control")},
          {"ok", CanonicalValue(true)},
          {"runtime_scale_control",
           RuntimeScaleControlStatusValue(status.value())},
      });
    }
    if (command.kind == CommandKind::kApplyOperationRecovery) {
      const auto result =
          composition.active_addressed_kernel()
              ->apply_operation_recovery_action(
                  *command.operation_id, *command.expected_operation_revision,
                  *command.operation_recovery);
      if (!result.ok()) {
        return CanonicalValue(CanonicalValue::Object{
            {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
            {"error", ErrorValue(result.error())},
            {"ok", CanonicalValue(false)},
        });
      }
      return CanonicalValue(CanonicalValue::Object{
          {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
          {"command", CanonicalValue("apply_operation_recovery")},
          {"ok", CanonicalValue(true)},
          {"result", RecoveryActionResultValue(result.value())},
      });
    }
    const auto control_result =
        [&]() -> core::Result<core::OperationControlAcceptedDTO> {
      switch (command.kind) {
      case CommandKind::kReset:
        return composition.active_addressed_kernel()->reset(
            *command.control);
      case CommandKind::kAcknowledgeCompleted:
        return composition.active_addressed_kernel()
            ->acknowledge_completed(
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
        Fail("execution command dispatch is inconsistent");
      }
      Fail("execution command dispatch is unreachable");
    }();
    if (!control_result.ok()) {
      return CanonicalValue(CanonicalValue::Object{
          {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
          {"error", ErrorValue(control_result.error())},
          {"ok", CanonicalValue(false)},
      });
    }
    return CanonicalValue(CanonicalValue::Object{
        {"accepted", ControlAcceptedValue(control_result.value())},
        {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
        {"command", CanonicalValue(std::string(
                        ControlName(control_result.value().control)))},
        {"ok", CanonicalValue(true)},
        // OD-213 P4: as the `submit` reply's.
        {"operations_change",
         CanonicalValue(static_cast<double>(
             composition.active_addressed_kernel()->get_operation_change()))},
    });
  }

[[nodiscard]] std::optional<core::ErrorDTO> ExecutionCommandSurface::LastReconcileError() const {
    std::lock_guard lock(reconcile_error_mutex_);
    return last_reconcile_error_;
  }

[[nodiscard]] core::Result<void>
  ExecutionCommandSurface::ReconcileDirectControlOperations(Composition &composition) const {
    // One exact Kernel claim identifies manual work, independent of caller
    // labels. Reuse this owner lane; browsers never trigger terminal release.
    return composition.active_addressed_kernel()
        ->reconcile_manual_operation_admission();
  }

void ExecutionCommandSurface::RunReconciliationLane(std::stop_token stop_token) noexcept {
    try {
      while (!stop_token.stop_requested()) {
        {
          // This shared lifetime lock prevents Manager reconfiguration from
          // retiring a composition while its subordinate owners are in use.
          std::shared_lock lock(composition_access_.mutex);
          if (composition_access_.current != nullptr) {
            auto &composition = *composition_access_.current;
            auto error = [&]() -> std::optional<core::ErrorDTO> {
              const auto reconciled = composition.active_addressed_kernel()
                                          ->reconcile_subordinate_state();
              if (!reconciled.ok()) {
                return reconciled.error();
              }
              const auto manual_settlement =
                  ReconcileDirectControlOperations(composition);
              if (!manual_settlement.ok())
                return manual_settlement.error();
              return std::nullopt;
            }();
            std::lock_guard error_lock(reconcile_error_mutex_);
            last_reconcile_error_ = std::move(error);
          }
        }
        // The host tick of the component runtime: every adapter is read and a
        // change goes to the Kernel's cell latch and the publication.
        if (composition_access_.component_runtime)
          composition_access_.component_runtime->Refresh();
        pollfd interruptible_wait{-1, 0, 0};
        int waited = -1;
        do {
          waited = ::poll(&interruptible_wait, 0, kReconcilePeriodMilliseconds);
        } while (waited < 0 && errno == EINTR && !stop_token.stop_requested());
        if (waited < 0 && !stop_token.stop_requested()) {
          return;
        }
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

// Up to a full backlog of waiting connections is kept without allocating.
ExecutionCommandSurface::LaneConnections::LaneConnections() {
  waiting.reserve(static_cast<std::size_t>(kSocketBacklog));
  descriptors.reserve(static_cast<std::size_t>(kSocketBacklog) + 3U);
}

/// Socket lanes only wait for clients; they need no periodic wakeup.
  /// Every reason to leave a lane (its stop request, a failed lane, a process
  /// stop signal) makes one of these descriptors readable.
  [[nodiscard]] int ExecutionCommandSurface::WaitForLane(const int socket,
                                                         LaneConnections &lane) const {
    lane.descriptors.clear();
    lane.descriptors.push_back({socket, POLLIN, 0});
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

void ExecutionCommandSurface::RunControlLane(std::stop_token stop_token) noexcept {
    const std::stop_callback wake_on_stop(stop_token,
                                          [this] { WakeLanes(); });
    LaneConnections connections;
    while (!stop_token.stop_requested() && g_stop_requested == 0 &&
           !LanesWoken()) {
      int ready = -1;
      do {
        ready = WaitForLane(control_socket_.get(), connections);
      } while (ready < 0 && errno == EINTR && !stop_token.stop_requested());
      if (stop_token.stop_requested()) {
        return;
      }
      const short revents = ready < 0 ? 0 : connections.descriptors[0].revents;
      if (ready < 0 || (revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
        control_socket_failed_.store(true, std::memory_order_release);
        WakeLanes();
        return;
      }
      ServeLaneTurn(control_socket_, CommandLane::kStop, connections);
    }
  }

void ExecutionCommandSurface::RunObservationLane(std::stop_token stop_token) noexcept {
    const std::stop_callback wake_on_stop(stop_token,
                                          [this] { WakeLanes(); });
    LaneConnections connections;
    while (!stop_token.stop_requested() && g_stop_requested == 0 &&
           !LanesWoken()) {
      int ready = -1;
      do {
        ready = WaitForLane(observation_socket_.get(), connections);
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
// retires the host as the control socket's does.
void ExecutionCommandSurface::RunComponentLane(std::stop_token stop_token) noexcept {
    const std::stop_callback wake_on_stop(stop_token,
                                          [this] { WakeLanes(); });
    LaneConnections connections;
    while (!stop_token.stop_requested() && g_stop_requested == 0 &&
           !LanesWoken()) {
      int ready = -1;
      do {
        ready = WaitForLane(component_socket_.get(), connections);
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
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
          return;
        }
        const int error = errno;
        const auto index = static_cast<std::size_t>(lane);
        if (!accept_failure_logged_[index]) {
          accept_failure_logged_[index] = true;
          const char *name = ::strerrorname_np(error);
          const char *lane_name = lane == CommandLane::kOrdinary ? "ordinary" :
              lane == CommandLane::kStop ? "stop" :
              lane == CommandLane::kComponent ? "component" : "observation";
          core::LogLine(core::LogSeverity::kError,
                        core::LogText("accept execution command client lane=",
                                      lane_name, " errno=", error, " name=",
                                      name ? name : "unknown", ": ",
                                      std::strerror(error)));
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
        return;
      }
      ucred peer{};
      socklen_t peer_size = sizeof(peer);
      Require(::getsockopt(client.get(), SOL_SOCKET, SO_PEERCRED, &peer,
                           &peer_size) == 0 &&
                  peer_size == sizeof(peer) && peer.uid == ::geteuid(),
              "execution command client is not the same user");
      waiting.push_back(std::move(client));
    } catch (...) {
      // A foreign or disappearing private client cannot retire the sole owner.
    }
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
        CanonicalValue response;
        std::optional<std::string> cell_admission_command;
        std::shared_ptr<core::IIoSignalService> actual_retired_service;
        std::optional<std::pair<DeferredLane *, Command>> deferred;
        if (count <= 0 || (message.msg_flags & MSG_TRUNC) != 0) {
          response =
              ErrorResponse("execution_command_invalid",
                            "execution command packet is empty or oversized");
        } else {
          try {
            const auto bytes = std::string_view(
                buffer.data(), static_cast<std::size_t>(count));
            for (const auto candidate :
                 {"cell_admission_get", "cell_admission_update_readiness",
                  "cell_admission_acquire", "cell_admission_release",
                  "cell_admission_recovery_receipt",
                  "cell_admission_publish_operator_alarm_attention"}) {
              if (bytes.find(std::string("\"command\":\"") + candidate +
                             "\"") != std::string_view::npos) {
                cell_admission_command = candidate;
                break;
              }
            }
            const auto cell_admission =
                detail::TryDecodeCellAdmissionCommand(bytes);
            if (cell_admission.has_value()) {
              const bool attention =
                  cell_admission->command ==
                  component_manager::detail::
                      kPublishOperatorAlarmAttentionCommand;
              if (lane == CommandLane::kObservation) {
                response = detail::CellAdmissionResponseValue(
                    cell_admission->command,
                    core::ErrorDTO{
                        "execution_observation_command_unsupported",
                        "the independent observation socket accepts only "
                        "observation",
                        {}});
              } else if (lane == CommandLane::kStop) {
                response = detail::CellAdmissionResponseValue(
                    cell_admission->command,
                    core::ErrorDTO{
                        "execution_control_command_unsupported",
                        "the independent Stop control socket accepts only "
                        "Stop, Stop status, carried-object-lost and speed "
                        "changes; component actions, the component model and "
                        "operator-alarm attention go to the independent "
                        "component socket",
                        {}});
              } else if (lane == CommandLane::kComponent && !attention) {
                response = detail::CellAdmissionResponseValue(
                    cell_admission->command,
                    core::ErrorDTO{
                        "execution_component_command_unsupported",
                        "the independent component socket accepts only "
                        "component actions, the component model and "
                        "operator-alarm attention",
                        {}});
              } else if (lane == CommandLane::kOrdinary && attention) {
                response = detail::CellAdmissionResponseValue(
                    cell_admission->command,
                    core::ErrorDTO{
                        "execution_ordinary_command_unsupported",
                        "operator-alarm attention is published on the "
                        "independent component socket",
                        {}});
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
                response = detail::CellAdmissionResponseValue(
                    cell_admission->command, result);
              }
            } else {
              const auto command = DecodeCommand(bytes);
              if ((lane == CommandLane::kOrdinary ||
                   lane == CommandLane::kStop) &&
                  PreemptsPlanning(command.kind)) {
                PreemptPlanning();
                // A Stop never reaches a planning job (OD-213 (1)).
                if (command.kind == CommandKind::kResetRobotPosition)
                  planning_jobs_.Preempt(std::nullopt);
              }
              if (lane == CommandLane::kStop &&
                  command.kind == CommandKind::kSetRuntimeScaleControl) {
                deferred.emplace(&runtime_scale_lane_, command);
              } else if (lane == CommandLane::kStop &&
                         IsComponentLaneCommand(command.kind)) {
                response = ErrorResponse(
                    "execution_control_command_unsupported",
                    "the independent Stop control socket accepts only "
                    "Stop, Stop status, carried-object-lost and speed "
                    "changes; component actions, the component model and "
                    "operator-alarm attention go to the independent "
                    "component socket");
              } else if (lane == CommandLane::kStop) {
                // Stop and its in-memory progression reads reach the stable
                // Kernel without the composition lock. It owns exact scope
                // resolution, journal fences and unavailable evidence, also
                // while no physical product is composed; the host cannot
                // infer rest from the absence of one.
                auto &owner = StableKernel();
                response =
                    command.kind == CommandKind::kSetCarriedObjectLost
                        ? CarriedObjectLostResponse(
                              *command.carried_object_lost_set)
                    : command.kind == CommandKind::kReadStop
                        ? ReadStop(command, owner)
                    : IsPlanningJobControl(command.kind)
                        ? PlanningJobResponse(command)
                        : ExecuteStop(command, owner);
                if (command.kind == CommandKind::kSetCarriedObjectLost)
                  PushCarriedObjectLost(*command.carried_object_lost_set);
              } else if (lane == CommandLane::kComponent &&
                         !IsComponentLaneCommand(command.kind)) {
                response = ErrorResponse(
                    "execution_component_command_unsupported",
                    "the independent component socket accepts only "
                    "component actions, the component model and "
                    "operator-alarm attention");
              } else if (lane == CommandLane::kComponent) {
                // Always available, during a latch and a run; never waits
                // for planning or an Apply (the composition only by try_lock).
                auto &owner = StableKernel();
                response =
                    command.kind == CommandKind::kReadComponentModel
                        ? ReadComponentModelResponse(owner)
                    : command.kind == CommandKind::kComponentRecoveryPreflight
                        ? ComponentRecoveryPreflightResponse(command)
                        : ComponentActionResponse(command);
              } else if (lane == CommandLane::kObservation &&
                         command.kind != CommandKind::kObservation &&
                         command.kind != CommandKind::kReadVolatileMotionTrace) {
                response = ErrorResponse(
                    "execution_observation_command_unsupported",
                    "the independent observation socket accepts only "
                    "observation");
              } else if (command.kind == CommandKind::kSetCarriedObjectLost) {
                response = ErrorResponse(
                    "execution_ordinary_command_unsupported",
                    "carried-object-lost signals are published on the "
                    "independent Stop control socket");
              } else if (IsPlanningJobControl(command.kind)) {
                // The ordinary thread can wait for a whole plan behind a
                // value publication that takes the submission lock.
                response = ErrorResponse(
                    "execution_ordinary_command_unsupported",
                    "a planning job is read, cancelled and released on the "
                    "independent Stop control socket");
              } else if (IsStopLaneRead(command.kind)) {
                response = ErrorResponse(
                    "execution_ordinary_command_unsupported",
                    "Stop status is served by the independent Stop control "
                    "socket");
              } else if (command.kind == CommandKind::kSetRuntimeScaleControl) {
                response = ErrorResponse(
                    "execution_ordinary_command_unsupported",
                    "speed changes are served by the independent Stop control "
                    "socket");
              } else if (IsComponentLaneCommand(command.kind)) {
                response = ErrorResponse(
                    "execution_ordinary_command_unsupported",
                    "the component model and component actions are served "
                    "by the independent component socket");
              } else if (command.kind == CommandKind::kReadVolatileMotionTrace) {
                if (ordinary)
                  deferred.emplace(&motion_trace_lane_, command);
                else
                  response = ReadVolatileMotionTrace(
                      command, AtomicResponseCapacity(client.get()));
              } else if (command.kind == CommandKind::kEvents) {
                response = EventsResponse(command);
              } else if (command.kind == CommandKind::kSetRuleActive ||
                         command.kind == CommandKind::kResetRuleActivation ||
                         command.kind == CommandKind::kClearOutsideChange) {
                response = RuleEffectResponse(command);
              } else if (command.kind == CommandKind::kSetIoOutput) {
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
                    *command.blackboard_publication, StableKernel());
              } else if (command.kind == CommandKind::kRegisterIoWatch ||
                         command.kind == CommandKind::kReadIoWatch ||
                         command.kind == CommandKind::kReleaseIoWatch) {
                // Zero-claim watches use the stable captured authority, also
                // after Run teardown has removed the physical composition.
                response = IoWatchResponse(command, StableKernel());
              } else {
                std::shared_lock composition_lock(composition_access_.mutex);
                if (composition_access_.product() == nullptr) {
                  response = OwnerNotReadyResponse(command);
                } else if (ordinary && IsPlanningJobCommand(command.kind)) {
                  // Answered now; planned on the submission-ordered lane.
                  response = composition_access_.current == nullptr
                                 ? OwnerNotReadyResponse(command)
                                 : AcceptPlanningJob(
                                       command, *composition_access_.current);
                } else if (composition_access_.current == nullptr) {
                  if (ordinary && IsSubmissionOrdered(command.kind))
                    deferred.emplace(&submission_ordered_lane_, command);
                  else if (ordinary && ReadsManagerScene(command.kind))
                    deferred.emplace(&scene_read_lane_, command);
                  else
                    response = ExecuteLogicalProduct(command, *composition_access_.product());
                } else if (lane == CommandLane::kObservation &&
                           command.observation_cursor_supplied) {
                  composition_lock.unlock();
                  response = ObservationResponseAfter(command, client.get(),
                                                      stop_token);
                } else if (ordinary && IsSubmissionOrdered(command.kind)) {
                  deferred.emplace(&submission_ordered_lane_, command);
                } else if (ordinary && ReadsManagerScene(command.kind)) {
                  deferred.emplace(&scene_read_lane_, command);
                } else {
                  response = Execute(
                      command, *composition_access_.current,
                      composition_access_.current->projection_revision,
                      std::stop_token{});
                  if (command.kind == CommandKind::kReset) {
                    const auto *accepted = response.find_object_member("ok");
                    if (accepted != nullptr && accepted->is_bool() &&
                        accepted->as_bool()) {
                      PreemptPlanning();
                      planning_jobs_.Preempt(std::nullopt);
                    }
                  }
                }
              }
            }
          } catch (const std::exception &error) {
            const auto failure = ExecutionCommandExceptionError(error);
            response = cell_admission_command.has_value()
                           ? detail::CellAdmissionResponseValue(
                                 *cell_admission_command, failure, "kernel")
                           : ErrorResponse(failure.code, failure.message,
                                           failure.details);
          }
        }
        // Core and composition scopes have unwound. Only a real source
        // teardown requests work; unchanged readiness heartbeats stay inert.
        if (auto runtime = std::dynamic_pointer_cast<HostIoSignalRuntime>(actual_retired_service))
          runtime->RequestRuleEvidenceProcessing();
        if (deferred.has_value()) {
          // The composition lock is released: the deferred lane takes its own
          // while it executes.
          auto &[deferred_lane, deferred_command] = *deferred;
          if (EnqueueDeferred(*deferred_lane, client,
                              std::move(deferred_command))) {
            return false;
          }
          response = ErrorResponse(
              std::string(deferred_lane->busy_code),
              "the execution owner already holds its bounded number of "
              "pending requests on this lane");
        }
        SendResponse(client.get(), response, cell_admission_command);
        return lane == CommandLane::kObservation;
      }
    } catch (...) {
      // A malformed/disappearing private client cannot retire the sole owner.
    }
    return false;
  }

void ExecutionCommandSurface::SendResponse(
      const int client, const CanonicalValue &response,
      const std::optional<std::string> &cell_admission_command) const {
    auto bytes = content_identity::canonical_json(response);
    if (bytes.empty() || bytes.size() > AtomicResponseCapacity(client)) {
      const core::ErrorDTO error{
          "execution_command_response_oversized",
          "execution owner result exceeds the bounded private transport",
          {}};
      bytes = content_identity::canonical_json(
          cell_admission_command.has_value()
              ? detail::CellAdmissionResponseValue(*cell_admission_command,
                                                   error)
              : ErrorResponse(error.code, error.message));
    }
    pollfd outbound{client, POLLOUT, 0};
    int response_ready = -1;
    do {
      response_ready = ::poll(&outbound, 1, kResponseSendDeadlineMilliseconds);
    } while (response_ready < 0 && errno == EINTR);
    Require(response_ready > 0 && (outbound.revents & POLLOUT) != 0,
            "execution command client did not accept a response in time");
    ssize_t sent = -1;
    do {
      sent = ::send(client, bytes.data(), bytes.size(), MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    Require(sent == static_cast<ssize_t>(bytes.size()),
            "execution command response was not sent atomically");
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
  ///   table (PlanningJobTable) on the control socket. One worker,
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

[[nodiscard]] CanonicalValue
  ExecutionCommandSurface::OwnerNotReadyResponse(const Command &command) const {
    if (command.kind == CommandKind::kIdentity) {
      return ExecutionOwnerNotReadyIdentityResponse(StableKernel());
    }
    if (command.kind == CommandKind::kResetRobotPosition) {
      return ErrorResponse("execution_owner_not_ready",
                           "the managed execution owner has no active physical product",
                           {{"effect_disposition", "known_no_effect"}});
    }
    return ErrorResponse("execution_owner_not_ready",
                         "the managed execution owner has no active physical "
                         "product");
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

CanonicalValue ExecutionCommandSurface::AcceptPlanningJob(
    const Command &command, Composition &composition) {
  if (!composition.pick_place_planning_owner) {
    return ErrorResponse(
        "pick_place_planning_owner_unavailable",
        "the selected native process has no joined logical-scene "
        "planning owner");
  }
  const bool pick = command.kind == CommandKind::kPlanPick;
  const auto &approach = pick ? command.pick_planning->approach_operation
                              : command.place_planning->approach_operation;
  auto accepted = planning_jobs_.Accept(
      pick ? command.pick_planning->sequence_id
           : command.place_planning->sequence_id,
      pick, approach.program_run_id);
  if (!accepted.ok()) {
    return ErrorResponse(accepted.error().code, accepted.error().message,
                         accepted.error().details);
  }
  auto queued = command;
  queued.planning_job_ticket = accepted.value().ticket;
  FileDescriptor no_client;
  if (!EnqueueDeferred(submission_ordered_lane_, no_client, std::move(queued))) {
    planning_jobs_.Withdraw(accepted.value().ticket);
    return ErrorResponse(
        std::string(submission_ordered_lane_.busy_code),
        "the execution owner already holds its bounded number of "
        "pending requests on this lane");
  }
  return CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
      {"command", CanonicalValue(pick ? "plan_pick" : "plan_place")},
      {"ok", CanonicalValue(true)},
      {"planning_job", PlanningJobValue(accepted.value().job)},
  });
}

CanonicalValue
ExecutionCommandSurface::PlanningJobResponse(const Command &command) {
  const auto &job_id = *command.planning_job_id;
  const auto name = command.kind == CommandKind::kReadPlanningJob
                        ? "read_planning_job"
                    : command.kind == CommandKind::kCancelPlanningJob
                        ? "cancel_planning_job"
                        : "release_planning_job";
  if (command.kind == CommandKind::kReleasePlanningJob) {
    const auto released = planning_jobs_.Release(job_id);
    if (!released.ok()) {
      return ErrorResponse(released.error().code, released.error().message,
                           released.error().details);
    }
    return CanonicalValue(CanonicalValue::Object{
        {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
        {"command", CanonicalValue(name)},
        {"ok", CanonicalValue(true)},
    });
  }
  const auto job = command.kind == CommandKind::kReadPlanningJob
                       ? planning_jobs_.Read(job_id)
                       : planning_jobs_.Cancel(job_id);
  if (!job.ok()) {
    return ErrorResponse(job.error().code, job.error().message,
                         job.error().details);
  }
  return CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
      {"command", CanonicalValue(name)},
      {"ok", CanonicalValue(true)},
      {"planning_job", PlanningJobValue(job.value())},
  });
}

void ExecutionCommandSurface::RunPlanningJob(
    const Command &command, const std::stop_token lane_stop_token) noexcept {
  auto source = planning_jobs_.Begin(command.planning_job_ticket);
  if (!source.has_value()) return;  // cancelled or released while it waited
  // The job's own source alone stops its planning: its cancel, a
  // preemption, or the owner leaving. A Stop never reaches it.
  const std::stop_callback cancel_on_shutdown(
      lane_stop_token, [stop = *source]() mutable { stop.request_stop(); });
  CanonicalValue response;
  try {
    response = DeferredResponse(command, source->get_token(), lane_stop_token);
  } catch (const std::exception &error) {
    const auto failure = ExecutionCommandExceptionError(error);
    response = ErrorResponse(failure.code, failure.message, failure.details);
  }
  const auto *ok = response.find_object_member("ok");
  const bool succeeded = ok != nullptr && ok->is_bool() && ok->as_bool();
  const auto *outcome =
      response.find_object_member(succeeded ? "planning_result" : "error");
  planning_jobs_.Finish(command.planning_job_ticket, succeeded,
                        outcome != nullptr ? *outcome : CanonicalValue(nullptr));
}

CanonicalValue ExecutionCommandSurface::ReadVolatileMotionTrace(
    const Command &command, const std::size_t response_capacity) const {
#if defined(MANYFORGE_ROS2_CONTROL_EXECUTION_HOST)
    // An inline trace travels in the one response packet: bound it by what
    // that client socket carries atomically, less room for the envelope.
    constexpr std::size_t kInlineTraceEnvelopeBytes = 256U;
    const auto trace = composition_access_.motion_trace;
    const auto *directory = std::getenv("MANYFORGE_MOTION_TRACE_DIR");
    const bool disk = directory && *directory;
    auto snapshot = trace
        ? disk ? trace->SnapshotFile(application_start_id_, command.trace_allowance_bytes, directory)
               : trace->Snapshot(application_start_id_,
                     std::min(command.trace_allowance_bytes,
                              response_capacity - kInlineTraceEnvelopeBytes))
        : core::Result<CanonicalValue>::Err({"volatile_motion_trace_unavailable",
            "this execution host has no volatile trace collector", {}});
    return snapshot.ok()
        ? CanonicalValue(CanonicalValue::Object{
            {"api_version", CanonicalValue(std::string(kResponseApiVersion))},
            {"command", CanonicalValue("read_volatile_motion_trace")},
            {"ok", CanonicalValue(true)},
            {disk ? "trace_file" : "trace", std::move(snapshot.value())}})
        : ErrorResponse(snapshot.error().code, snapshot.error().message,
                        snapshot.error().details);
#else
    (void)command;
    (void)response_capacity;
    return ErrorResponse("volatile_motion_trace_unavailable",
        "this execution host has no ROS trajectory collector");
#endif
  }

[[nodiscard]] CanonicalValue
  ExecutionCommandSurface::DeferredResponse(const Command &command, const std::stop_token cancellation,
                   const std::stop_token lane_stop_token) {
    std::shared_lock composition_lock(composition_access_.mutex);
    if (composition_access_.product() == nullptr)
      return OwnerNotReadyResponse(command);
    if (composition_access_.current == nullptr)
      return ExecuteLogicalProduct(command, *composition_access_.product());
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
        return ErrorResponse(latched.error().code, latched.error().message,
                             latched.error().details);
      latched_scene = std::move(latched.value());
    }
    return Execute(command, *composition_access_.current, projection,
                   cancellation, latched_scene);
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
        CanonicalValue response;
        try {
          // Diagnostic encoding and disk I/O never retain a composition or
          // command lock. An output write uses only the stable Kernel and
          // the cell's component runtime, which outlive every composition,
          // so an Apply never delays it; the Kernel admits it now, at its
          // start, and a started write always completes (no stop token).
          // A speed change uses only the stable Kernel too (OD-414).
          response =
              pending->command.kind == CommandKind::kReadVolatileMotionTrace
                  ? ReadVolatileMotionTrace(
                        pending->command,
                        AtomicResponseCapacity(pending->client.get()))
              : pending->command.kind == CommandKind::kSetIoOutput
                  ? SetIoOutputResponse(pending->command, StableKernel())
              : pending->command.kind == CommandKind::kSetRuntimeScaleControl
                  ? SetRuntimeScaleControlResponse(pending->command, StableKernel())
                  : DeferredResponse(pending->command,
                                     pending->cancellation.get_token(),
                                     stop_token);
        } catch (const std::exception &error) {
          const auto failure = ExecutionCommandExceptionError(error);
          response = ErrorResponse(failure.code, failure.message,
                                   failure.details);
        }
        {
          std::lock_guard lock(lane.mutex);
          lane.in_flight.reset();
        }
        SendResponse(pending->client.get(), response, std::nullopt);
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
                control.manager_liveness_admission != nullptr &&
                control.application_start_id.value != 0U,
            "managed execution command surface configuration is incomplete");
    ExecutionCommandSurface surface(
        control.run_root, *control.composition_access,
        *control.manager_liveness_admission, control.application_start_id);
    // Unpublish the surface before it is destroyed, also when Run throws.
    struct Unpublish final {
      ManagedExecutionSurfaceControl &control;
      ~Unpublish() {
        std::lock_guard lock(control.state_mutex);
        control.surface = nullptr;
      }
    } const unpublish{control};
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


} // namespace manyforge::roboplan_backend::host_detail
