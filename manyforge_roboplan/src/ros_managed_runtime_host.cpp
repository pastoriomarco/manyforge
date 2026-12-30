#include <manyforge_core/detail/qualification_timing.hpp>
#include <rclcpp/graph_listener.hpp>
#include "ros_managed_runtime_host.hpp"
#include "applied_global_io_rule_installation.hpp"
#include "applied_program_blackboard_installation.hpp"
#include "applied_program_owner_reader.hpp"
#include "selected_program_products.hpp"
#include "direct_control_target.hpp"
#include "host_io_provider_installation.hpp"
#include "host_component_runtime.hpp"
#include "host_io_signal_runtime.hpp"
#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/process_diagnostics.hpp>
#include <manyforge_roboplan/cell_static_frame_publisher.hpp>
#include <manyforge_roboplan/component_adapter_registry.hpp>
#include <manyforge_roboplan/data_exchange.hpp>
#include <manyforge_roboplan/passive_component_adapter.hpp>
#include <manyforge_roboplan/ros2_control_lane_family.hpp>
#include <manyforge_roboplan/ros2_control_component_adapter.hpp>
#include <ament_index_cpp/get_package_share_path.hpp>
#include <charconv>
#include "io_provider_lifecycle_product.hpp"
#include "program_reset_position_observation.hpp"
#include "simulated_plc_readiness.hpp"
#include <manyforge_deployment/cell_static_frames.hpp>
#include <manyforge_deployment/perception_component.hpp>
#include <manyforge_deployment/execution_runtime_contract.hpp>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <manyforge_core/admission_timing_diagnostic.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <future>
#include <iostream>
#include <sstream>
#include <iterator>
#include <limits>
#include <type_traits>
#include <variant>
#include <manyforge_collision/manyforge_collision_engine.hpp>
#include <manyforge_component_manager/site_settings.hpp>
#include <manyforge_component_manager/execution_host_exit.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_component_manager/manager_named_apply_coordinator.hpp>
#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/execution_interrupt_support.hpp>
#include <manyforge_core/execution_recovery_support.hpp>
#include <manyforge_core/io_signal_ingress.hpp>
#include <manyforge_core/types/component_lifecycle.hpp>
#include <manyforge_deployment/io_signal_catalog.hpp>
#include <manyforge_roboplan/mock_boolean_input_provider.hpp>
#include <manyforge_roboplan/ros_boolean_input_provider.hpp>
#include <manyforge_core/time/host_boot_identity.hpp>
#include <manyforge_core/logical_scene_identity.hpp>
#include <manyforge_core/manager_liveness_receiver.hpp>
#include <manyforge_core/types/application_identity.hpp>
#include <manyforge_core/types/request_key.hpp>
#include <manyforge_core/pick_place_planning_owner.hpp>
#include <manyforge_core/runtime_participant_binding.hpp>
#include <manyforge_core/tcp_selector_codec.hpp>
#include <manyforge_core/types/native_projection_capability.hpp>
#include <manyforge_deployment/artifact_codec.hpp>
#include <manyforge_deployment/apply_component_delta.hpp>
#include <manyforge_deployment/model_source.hpp>
#include <manyforge_deployment/prepared_activation_input.hpp>
#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>
#include <manyforge_deployment/program_binding.hpp>
#include <manyforge_deployment/program_io_condition_compiler.hpp>
#include <manyforge_deployment/program_io_stop_response_validation.hpp>
#include <manyforge_deployment/program_binding_compiler.hpp>
#include <manyforge_deployment/program_contract.hpp>
#include <manyforge_deployment/resolved_stop_base_plan_resolver.hpp>
#include <manyforge_deployment/runtime_contract_registry.hpp>
#include <manyforge_deployment/runtime_program_binding.hpp>
#include <manyforge_deployment/stop_evidence_policy_codec.hpp>
#include <manyforge_deployment/verified_controller_lifecycle_expected_domain.hpp>
#include <manyforge_deployment/verified_retained_bundle.hpp>
#include <manyforge_roboplan/process_contained_candidate_client.hpp>
#include <manyforge_roboplan/retained_collision_world_projector.hpp>
#include <manyforge_roboplan/retained_collision_world_publisher.hpp>
#include <manyforge_roboplan/retained_kinematic_state_projector.hpp>
#include <manyforge_roboplan/retained_measured_robot_geometry.hpp>
#include <manyforge_roboplan/retained_cell_runtime.hpp>
#include <manyforge_roboplan/retained_component_owner.hpp>
#include <manyforge_roboplan/retained_gripper_runtime.hpp>
#include <manyforge_roboplan/retained_gripper_route_publication_owner.hpp>
#include <manyforge_roboplan/retained_view_predecessor.hpp>
#include <manyforge_roboplan/retained_execution_host.hpp>
#include <manyforge_roboplan/controller_launch_artifacts.hpp>
#include <manyforge_roboplan/controller_launch_process.hpp>
#include <manyforge_roboplan/host_component_stream_health.hpp>
#include <manyforge_roboplan/simulated_plc_launch.hpp>
#include <manyforge_roboplan/pose_source_launch.hpp>
#include <manyforge_roboplan/component_stream_sample_bridge.hpp>
#include <manyforge_roboplan/retained_ros2_control_lane_config.hpp>
#include <manyforge_roboplan/retained_ros2_control_runtime_handle.hpp>
#include <manyforge_roboplan/retained_observed_state_channel.hpp>
#include <manyforge_roboplan/occupancy_mask_builder.hpp>
#include <manyforge_roboplan/retained_planner_scene_projection.hpp>
#include <manyforge_roboplan/retained_tool_context.hpp>
#include <manyforge_roboplan/retained_planning_model_stage.hpp>
#include <manyforge_roboplan/retained_scene_frame_resolver.hpp>
#include <manyforge_roboplan/roboplan_scene_factory.hpp>
#include <manyforge_scene/logical_scene_owner.hpp>
#include <manyforge_scene/logical_scene_value_codec.hpp>
#include <manyforge_scene/scene_transaction_codec.hpp>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <roboplan/core/scene.hpp>
#include <set>
#include <fstream>
#include <shared_mutex>
#include <span>
#include <sstream>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <pthread.h>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "execution_host_posix.hpp"
#include "execution_host_commands.hpp"
#include "execution_host_responses.hpp"
#include "execution_host_scene_bridge.hpp"
#include "execution_host_surface.hpp"
#include "execution_host_history_record.hpp"
#include "signal_recorder_lane.hpp"
#include "retired_composition_release.hpp"
#include "ros_host_composition.hpp"
#include <manyforge_roboplan/retained_gripper_route_publication_owner.hpp>

#include "cell_admission_command_codec.hpp"
#include "kernel_apply_fence_rpc_internal.hpp"
#include "execution_motion_target_limits_internal.hpp"
#include "managed_kernel_apply_fence_owner.hpp"
#include "managed_projection_registry.hpp"
#include "committed_tool_payload_follower.hpp"
#include "manager_liveness_rpc_internal.hpp"
#include <manyforge_link_schema/host_liveness_generated.h>
#include <manyforge_link_schema/host_management_encode.generated.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include "native_projection_rpc_internal.hpp"
#include "product_backed_runtime_participant_resolver.hpp"
#include "retained_execution_host_internal.hpp"
#include "selected_runtime_composition_rpc_internal.hpp"
#include <manyforge_component_manager/kernel_cell_admission_rpc_internal.hpp>
#include <manyforge_core/ports/ikernel_cell_admission_port.hpp>

#if defined(MANYFORGE_ENABLE_FOCUSED_PICK_PLACE_PLANNING_FIXTURE)
#include "focused_pick_place_planning_fixture.hpp"
#endif


namespace manyforge::roboplan_backend {
using namespace host_detail;
namespace {

using DiagnosticClock = std::chrono::steady_clock;
using DiagnosticTime = DiagnosticClock::time_point;

struct RpcTiming final {
  DiagnosticTime received{};
  DiagnosticTime dispatch{};
  DiagnosticTime handler_end{};
  std::chrono::nanoseconds composition_wait{};
  std::chrono::nanoseconds servicing_wait{};
  std::chrono::nanoseconds journal_read{};
  std::chrono::nanoseconds finalize_body{};
  std::chrono::nanoseconds candidate_load{};
  std::chrono::nanoseconds projection_select{};
};

struct TimingSpan final {
  std::chrono::nanoseconds &total;
  DiagnosticTime start{DiagnosticClock::now()};
  ~TimingSpan() { total += DiagnosticClock::now() - start; }
};

/// `error` as this host reports it: the execution host's producer when the
/// owner that built it named none.
[[nodiscard]] core::ErrorDTO HostProducer(core::ErrorDTO error) {
  if (error.producer.empty())
    error.producer = std::string(component_manager::kExecutionHostProducer);
  return error;
}

// --- fd 3, the management channel (host_management.fbs, OD-470 (aa)): the
// host's answers. One encoder for the main loop's thread (OD-470 (ax)), cold.

[[nodiscard]] std::string ManagementAnswer(const link::UnionIn<link::HostManagementMessage> message) {
  thread_local link::Encoder encoder(link::catalog::kHostManagementFrameAnswerBytes,
                                     link::catalog::kHostManagementFrameAnswerOffsets,
                                     link::catalog::kHostManagementFrameReservedUpFront);
  encoder.Begin();
  link::HostManagementFrameIn frame;
  frame.message = message;
  const auto root = link::Encode(encoder, frame);
  const auto bytes = encoder.Finish(root, link::HostManagementFrameIdentifier());
  Require(!encoder.failed() && !bytes.empty(), "management answer cannot be encoded");
  return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
}

/// The answer to the Manager's Hello: the host's Hello and its identities.
[[nodiscard]] std::string EncodeHostReady(const std::string_view application_start_id,
                                          const std::string_view runtime_unit_id,
                                          const std::string_view offer_digest,
                                          const std::string_view product_identity,
                                          const std::string_view configuration_identity) {
  link::HelloIn hello;
  hello.role = link::Role::execution_host;
  hello.application_start_id = application_start_id;
  hello.schema_version = link::catalog::kHostManagementFrameSchemaVersion;
  link::HostReadyIn ready;
  ready.hello = &hello;
  ready.runtime_unit_id = runtime_unit_id;
  ready.runtime_contract_offer_digest = offer_digest;
  ready.product_identity = product_identity;
  ready.configuration_identity = configuration_identity;
  return ManagementAnswer({link::HostManagementMessage::ready, &ready});
}

[[nodiscard]] std::string ManagementReply(const link::HostManagementResult kind, const void *value) {
  link::HostManagementReplyFrameIn reply;
  reply.body = {kind, value};
  return ManagementAnswer({link::HostManagementMessage::reply, &reply});
}

// One line per kind per second. The diagnostic never changes the RPC outcome.
void LogSlowRpc(const std::string_view kind, const RpcTiming &timing,
                const DiagnosticTime sent,
                const std::string_view apply_id = {},
                const std::string_view request_id = {}) noexcept {
  try {
    const auto end = DiagnosticClock::now();
    if (sent - timing.received <= std::chrono::milliseconds(200))
      return;
    constexpr std::array<std::string_view, 9> kinds = {
        "selected_finalize", "cell_admission_get",
        "cell_admission_acquire", "cell_admission_release",
        "cell_admission_recovery_receipt",
        "cell_admission_update_readiness", "cell_admission_publish_liveness",
        "cell_admission_validate_program_reset_scene", "other"};
    static std::array<std::atomic<std::int64_t>, kinds.size()> last{};
    std::size_t index = kinds.size() - 1;
    for (std::size_t i = 0; i + 1 < kinds.size(); ++i)
      if (kinds[i] == kind) { index = i; break; }
    const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        end.time_since_epoch()).count();
    auto previous = last[index].load(std::memory_order_relaxed);
    do {
      if (now_ns - previous < 1000000000LL) return;
    } while (!last[index].compare_exchange_weak(previous, now_ns,
                                                 std::memory_order_relaxed));
    const auto ns = [](const DiagnosticTime value) {
      return std::chrono::duration_cast<std::chrono::nanoseconds>(
          value.time_since_epoch()).count();
    };
    std::ostringstream line;
    line << "slow kernel rpc pid=" << ::getpid() << " kind=" << kinds[index]
         << " apply_id=" << apply_id << " request_key=" << request_id
         << " received_ns=" << ns(timing.received)
         << " dispatch_ns=" << ns(timing.dispatch)
         << " handler_end_ns=" << ns(timing.handler_end)
         << " reply_sent_ns=" << ns(sent)
         << " composition_wait_ns=" << timing.composition_wait.count()
         << " servicing_wait_ns=" << timing.servicing_wait.count()
         << " owner_wait_ns=unavailable"
         << " finalize_parent_journal_ns=" << timing.journal_read.count()
         << " finalize_body_ns=" << timing.finalize_body.count()
         << " finalize_candidate_load_ns=" << timing.candidate_load.count()
         << " finalize_projection_select_ns=" << timing.projection_select.count();
    core::LogLine(core::LogSeverity::kWarning, line.str());
  } catch (...) {}
}


// Emitted only after the admission dispatch scope has released its locks.
void LogAdmissionTiming(std::string_view command, std::string_view request_id,
                        const RpcTiming &rpc,
                        const core::detail::AdmissionTimingData &data, bool send_failed) noexcept {
  try {
    const bool release = command == "cell_admission_release";
    const bool finalize = command == "selected_finalize";
    if (!release && !finalize && command != "cell_admission_acquire") return;
    if (!send_failed && rpc.handler_end - rpc.received <= std::chrono::milliseconds(200) &&
        data.event_count == 0) return;
    static std::array<std::atomic<std::int64_t>, 3> last{};
    const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
        DiagnosticClock::now().time_since_epoch()).count();
    if (!send_failed) {
      auto &slot = last[finalize ? 2 : release ? 1 : 0];
      auto old = slot.load(std::memory_order_relaxed);
      do {
        if (now - old < 1000000000LL) return;
      } while (!slot.compare_exchange_weak(old, now, std::memory_order_relaxed));
    }
    const auto ns = [](DiagnosticTime value) {
      return std::chrono::duration_cast<std::chrono::nanoseconds>(value.time_since_epoch()).count();
    };
    std::ostringstream line;
    line << "slow host core timing pid=" << ::getpid() << " tid=" << ::syscall(SYS_gettid)
         << " command=" << command << (finalize ? " apply_id=" : " request_key=") << request_id
         << " send_failed=" << (send_failed ? 1 : 0)
         << " received_ns=" << ns(rpc.received) << " handler_end_ns=" << ns(rpc.handler_end)
         << " submission_wait_ns=" << data.submission_wait.count()
         << " admission_wait_ns=" << data.admission_wait.count()
         << " transition_wait_ns=" << data.transition_wait.count()
         << " owner_wait_ns=" << data.owner_wait.count()
         << " settlement_ns=" << data.settlement.count() << " journal_ns=" << data.journal.count()
         << " refresh_ns=" << data.refresh.count() << " journal_events_dropped=" << data.dropped;
    for (std::size_t i = 0; i < data.event_count; ++i) {
      const auto &event = data.events[i];
      line << " journal_stage=" << event.stage << ",elapsed_ns=" << event.elapsed_ns
           << (event.rows_kind == core::detail::AdmissionJournalRowsKind::kTableCardinality
                   ? ",table_cardinality=" : ",returned_rows=")
           << event.rows << ",direct_changes=" << event.changes;
      if (event.outcome) line << ",outcome=" << event.outcome;
    }
    core::LogLine(core::LogSeverity::kWarning, line.str());
  } catch (...) {}
}

namespace scene = manyforge::scene;

/// The 16-hex text of the application-start identity `A` (contract 1.1).
/// The host's runtime epoch and its Kernel owner epoch are plain copies of it.
[[nodiscard]] std::string
ApplicationStartIdText(const core::ApplicationStartId id) {
  const auto text = core::FormatApplicationStartId(id);
  return std::string(text.data(), text.size());
}

[[nodiscard]] const core::ProgramTargetBindingDTO &
DirectControlTarget(const deployment::ProgramBinding &binding,
                    const core::ProgramTargetReferenceDTO &expected,
                    std::string_view capability_id) {
  const auto selected = host_detail::SelectDirectControlTarget(
      binding.value().target_bindings, expected, capability_id);
  using Status = host_detail::DirectControlTargetStatus;
  if (selected.status == Status::kAmbiguous)
    throw core::TypedError(core::MakeError("direct_control_primary_target_ambiguous"));
  if (selected.status != Status::kFound)
    throw core::TypedError(core::MakeError("direct_control_primary_target_missing"));
  return *selected.target;
}

// Active TCP: the robot's TCP list, the `robot_tcps` of its
// direct-control binding's robot row.
[[nodiscard]] std::vector<RobotTcp>
DirectControlRobotTcps(const deployment::ProgramBinding &binding,
                       const core::ProgramTargetReferenceDTO &target) {
  return DirectControlTarget(binding, target, "execution.trajectory.execute").robot_tcps.value_or(std::vector<RobotTcp>{});
}

[[nodiscard]] const core::ProgramTargetReferenceDTO &
DirectControlInventoryTarget(const deployment::ProgramBinding &binding,
    const std::vector<deployment::DirectControlProgramBindingEntry> &entries) {
  const core::ProgramTargetReferenceDTO *target = nullptr;
  for (const auto &entry : entries) {
    if (entry.binding.get() != &binding) continue;
    if (target)
      throw core::TypedError(core::MakeError("direct_control_primary_target_ambiguous"));
    target = &entry.target;
  }
  if (!target)
    throw core::TypedError(core::MakeError("direct_control_primary_target_missing"));
  return *target;
}

[[nodiscard]] std::vector<TcpFrameAssociation>
DirectControlTcpAssociations(const std::vector<deployment::DirectControlTcp> &tcps) {
  std::vector<TcpFrameAssociation> result;
  for (const auto &tcp : tcps) {
    if (!tcp.mounted_here) continue;
    for (const auto &association : tcp.frame_associations)
      result.push_back({{association.target, association.frame}, association.contact_body_role_ids});
  }
  return result;
}

// One component's model lane row as the Deployment compiled
// it (`controller_profiles[].lane_row`, canonical JSON of the model's
// `lanes.<lane>` object), typed as 3b's ModelLaneRow. Scalar keys other than
// the typed ones are adapter keys (YAML scalar text); non-scalar keys (e.g.
// xArm's `io`) stay in `value`. A relative `controllers_file` resolves
// against the model folder (`<manyforge_example_models>/models/<family>`).
struct ComponentLane final {
  std::string lane;
  std::string model_family_id;
  ModelLaneRow row;
  CanonicalValue value;
};

[[nodiscard]] std::string LaneScalarText(const CanonicalValue &value) {
  if (value.is_string()) return value.as_string();
  if (value.is_bool()) return value.as_bool() ? "true" : "false";
  std::array<char, 64> text{};
  const auto [end, error] = std::to_chars(text.data(), text.data() + text.size(), value.as_number());
  Require(error == std::errc{}, "lane row number cannot be written");
  return std::string(text.data(), end);
}

/// One model `lanes.<lane>` row (canonical JSON) of `component_id`, typed.
[[nodiscard]] ComponentLane ParseComponentLane(const std::string &component_id,
                                               const std::string &lane_name,
                                               const std::string &model_family_id,
                                               const std::string &lane_row) {
  ComponentLane lane{lane_name, model_family_id, {},
                     content_identity::parse_canonical_json(lane_row)};
  Require(lane.value.is_object(), "component " + component_id + " lane row is not an object");
  for (const auto &[key, member] : lane.value.as_object()) {
    if (key == "adapter") {
      lane.row.adapter = member.as_string();
    } else if (key == "controller") {
      lane.row.controller = member.as_string();
    } else if (key == "arrival_tolerance_rad") {
      lane.row.arrival_tolerance_rad = member.as_number();
    } else if (key == "goal_time_s") {
      lane.row.goal_time_s = member.as_number();
    } else if (key == "runtime_scale") {
      lane.row.runtime_scale_supported = member.as_string() == "supported";
    } else if (key == "controllers_file") {
      std::filesystem::path file(member.as_string());
      lane.row.controllers_file =
          file.is_absolute()
              ? file
              : ament_index_cpp::get_package_share_path("manyforge_example_models") /
                    "models" / model_family_id / file;
    } else if (!member.is_object() && !member.is_array() && !member.is_null()) {
      lane.row.adapter_keys.emplace(key, LaneScalarText(member));
    }
  }
  Require(!lane.row.adapter.empty(), "component " + component_id + " lane row names no adapter");
  return lane;
}

[[nodiscard]] ComponentLane SelectedComponentLane(
    const deployment::ros2_control_execution_runtime_contract::Configuration::ControllerProfile
        &profile) {
  return ParseComponentLane(profile.controllable_component_id.value(), profile.lane,
                            profile.model_family_id, profile.lane_row);
}

/// The component's own streams as the host's stream registry reports them
/// (`streams[]`).
[[nodiscard]] Ros2ControlComponentAdapter::StreamsFn
ComponentStreams(const core::ControllableComponentId &component) {
  return [component](std::int64_t) {
    std::vector<core::ComponentStream> streams;
    for (const auto &row : host_component_stream_health()->Read(component))
      streams.push_back({row.stream_id,
                         row.state == core::StreamLivenessStateDTO::kLive    ? core::StreamFreshness::kFresh
                         : row.state == core::StreamLivenessStateDTO::kStale ? core::StreamFreshness::kStale
                                                                             : core::StreamFreshness::kNone,
                         row.age_ns});
    return streams;
  };
}

template <typename Resolver>
[[nodiscard]] RetainedRuntimeParticipantResolver
MakeRetainedRuntimeParticipantResolver(const Resolver &resolver) {
  return [resolver](const core::OperationIntentDTO &operation,
                    const std::size_t participant_index,
                    const core::ProgramRunResolutionContext &held_run) {
    return resolver->ResolveExecutionParticipant(operation, participant_index,
                                                 held_run);
  };
}

template <typename MakeResolver>
[[nodiscard]] RetainedRuntimeParticipantResolverFactory
MakeCandidateParticipantResolverFactory(MakeResolver make_resolver) {
  return [make_resolver = std::move(make_resolver)](
             std::vector<core::RuntimeParticipantBinding> bindings) {
    auto resolver = make_resolver(std::move(bindings));
    return MakeRetainedRuntimeParticipantResolver(resolver);
  };
}

[[nodiscard]] std::vector<RoboPlanJointLimitInput>
RoboPlanJointLimitsFromRetainedModel(
    const deployment::UrdfDocumentIr &urdf) {
  std::vector<RoboPlanJointLimitInput> result;
  result.reserve(urdf.joints.size());
  for (const auto &joint : urdf.joints) {
    if (joint.type == deployment::UrdfJointType::kFixed ||
        joint.type == deployment::UrdfJointType::kFloating ||
        joint.type == deployment::UrdfJointType::kPlanar ||
        joint.mimic.has_value()) {
      continue;
    }
    Require(joint.limit.has_value(),
            "retained movable joint '" + joint.name +
                "' has no explicit dynamics limits");
    const auto &limit = *joint.limit;
    Require(std::isfinite(limit.velocity) && limit.velocity > 0.0,
            "retained movable joint '" + joint.name +
                "' has no positive velocity limit");

    RoboPlanJointLimitInput row;
    row.joint_name = joint.name;
    row.maximum_velocity = {limit.velocity};
    if (joint.type == deployment::UrdfJointType::kRevolute ||
        joint.type == deployment::UrdfJointType::kPrismatic) {
      Require(limit.authored_lower.has_value() &&
                  limit.authored_upper.has_value(),
              "retained bounded joint '" + joint.name +
                  "' has incomplete position limits");
      row.minimum_position = std::vector<double>{limit.lower};
      row.maximum_position = std::vector<double>{limit.upper};
    }
    if (limit.acceleration.has_value()) {
      row.maximum_acceleration =
          std::vector<double>{*limit.acceleration};
    }
    result.push_back(std::move(row));
  }
  std::sort(result.begin(), result.end(), [](const auto &left,
                                              const auto &right) {
    return left.joint_name < right.joint_name;
  });
  Require(std::adjacent_find(
              result.begin(), result.end(), [](const auto &left,
                                                const auto &right) {
                return left.joint_name == right.joint_name;
              }) == result.end(),
          "retained model repeats a movable joint limit");
  return result;
}

// The RoboPlan worker reloads this base model by path whenever it restarts;
// the stage that owns those files must outlive every worker generation.
[[nodiscard]] RoboPlanWorkerModelDTO NativeWorkerBaseModel(
    const RetainedPlanningModelStage &stage,
    std::vector<RoboPlanJointLimitInput> joint_limits) {
  return RoboPlanWorkerModelDTO{"manyforge_execution_host_worker",
                                stage.loader_urdf_path(),
                                stage.srdf_path(),
                                stage.package_paths(),
                                std::move(joint_limits),
                                {},
                                {}};
}

// One candidate RoboPlan scene and its exact state projector for the given
// bindings, built from the staged candidate whole-cell planning model. The
// projector registers each target with its state channel's freshness budget
// (one per binding, same order).
struct CandidateRetainedModelScene final {
  std::shared_ptr<roboplan::Scene> scene;
  std::shared_ptr<std::mutex> scene_mutex;
  std::shared_ptr<RetainedKinematicStateProjector> state_projector;
};

template <typename RetainedBundle, typename ModelMap, typename PlanningModel>
[[nodiscard]] CandidateRetainedModelScene BuildCandidateRetainedModelScene(
    std::string_view scene_name, const RetainedPlanningModelStage &stage,
    const PlanningModel &planning_model, const RetainedBundle &bundle,
    const ModelMap &model_map,
    std::vector<core::RuntimeParticipantBinding> bindings,
    std::vector<std::int64_t> freshness_budgets_ns) {
  const auto srdf = planning_model.srdf_bytes();
  const auto documents = deployment::parse_model_documents_for_projection(
      planning_model.urdf_bytes(),
      srdf.empty() ? std::optional<std::string_view>{}
                   : std::optional<std::string_view>{srdf});
  CandidateRetainedModelScene result;
  result.scene = make_roboplan_scene(RoboPlanSceneInput{
      std::string(scene_name), std::string(stage.loader_urdf_bytes()),
      std::string(stage.srdf_bytes()), stage.package_paths(),
      RoboPlanJointLimitsFromRetainedModel(documents.urdf)});
  result.scene_mutex = std::make_shared<std::mutex>();
  result.state_projector = std::make_shared<RetainedKinematicStateProjector>(
      RetainedKinematicStateProjector::create_verified(
          result.scene, result.scene_mutex, bundle, model_map, planning_model,
          std::move(bindings), std::move(freshness_budgets_ns)));
  return result;
}

struct ManagedComponentProjectionSet final {
  core::ProjectionRevisionDTO projection_revision;
  std::map<core::ControllableComponentId,
           std::shared_ptr<RetainedPlannerSceneProjection>>
      by_component;
  // Representatives do not own every provider required by the published model.
  // Keep the complete exact selection alive through build and installation.
  std::vector<std::shared_ptr<RetainedPlannerSceneProjection>> required_projection_pins;
};

[[nodiscard]] std::optional<ManagedComponentProjectionSet>
SelectManagedComponentProjections(const ManagedRuntimeChildConfig &config,
                                  const deployment::RetainedBundle &bundle,
                                  const ManagedProjectionRegistry &projections,
                                  const core::ProjectionRevisionDTO &expected,
                                  const bool allow_current_scene_revision) {
  const auto unavailable = [](const std::string &detail) {
    static std::mutex mutex;
    static std::string last_detail;
    bool changed = false;
    {
      std::lock_guard lock(mutex);
      if (last_detail != detail) {
        last_detail = detail;
        changed = true;
      }
    }
    // Printed after the lock is released.
    if (changed)
      core::LogLine(core::LogSeverity::kWarning, "managed component projection selection: " + detail);
    return std::optional<ManagedComponentProjectionSet>{};
  };
  ManagedComponentProjectionSet selected;
  bool revision_selected = false;
  std::shared_ptr<RetainedPlannerSceneProjection> cell_projection;
  std::set<core::ControllableComponentId> motion_projection_components;
  const auto supported_component = [&](const core::ControllableComponentId &id) {
    return std::any_of(bundle.value().cell_graph.control_bindings.begin(),
                       bundle.value().cell_graph.control_bindings.end(),
                       [&](const auto &binding) {
                         return binding.controllable_component_id == id &&
                                binding.provider_runtime_unit_id ==
                                    core::RuntimeUnitId(config.runtime_unit_id) &&
                                (binding.capability_id.value() ==
                                     "execution.trajectory.execute" ||
                                 binding.capability_id.value() ==
                                     "tool.gripper.command");
                       });
  };
  for (const auto &provider : bundle.value().capability_provider_bindings) {
    if (!core::RequiresNativeSceneProjection(
            provider.capability_id, provider.capability_definition_revision)) {
      continue;
    }
    std::set<core::RuntimeUnitId> runtime_sources;
    for (const auto &endpoint : provider.endpoint_bindings) {
      if (endpoint.source_kind !=
          core::CapabilityEndpointSourceKind::kRuntimeUnit) {
        continue;
      }
      const auto *runtime =
          std::get_if<core::RuntimeUnitId>(&endpoint.source_id);
      Require(runtime != nullptr && !runtime->empty(),
              "managed joint planner has a malformed runtime endpoint");
      runtime_sources.insert(*runtime);
    }
    if (runtime_sources.size() != 1U ||
        runtime_sources.begin()->value() != config.runtime_unit_id) {
      continue;
    }
    const core::ProjectionExecutionHostBindingDTO binding{
        provider.capability_provider_binding_id,
        provider.capability_provider_binding_revision,
        core::RuntimeUnitId(config.runtime_unit_id),
        core::RuntimeEpoch(ApplicationStartIdText(config.application_start_id))};
    auto revision = expected;
    auto projection = projections.FindActiveProjection(revision, binding);
    if (projection == nullptr && allow_current_scene_revision) {
      const auto current =
          projections.FindCurrentProjectionRevision(expected, binding);
      if (!current.has_value())
        return unavailable("no current revision for " +
                           binding.provider_binding_id.value());
      revision = *current;
      projection = projections.FindActiveProjection(revision, binding);
    }
    if (projection == nullptr)
      return unavailable("no active projection for " +
                         binding.provider_binding_id.value());
    selected.required_projection_pins.push_back(projection);
    if (cell_projection == nullptr)
      cell_projection = projection;
    if (!revision_selected) {
      selected.projection_revision = revision;
      revision_selected = true;
    } else {
      if (selected.projection_revision != revision)
        return unavailable("component projections have different revisions");
    }
    if (const auto *target =
            std::get_if<core::TargetBindingCapabilityProviderTargetDTO>(
                &provider.target);
        target != nullptr &&
        supported_component(target->controllable_component_id)) {
      // A motion owner must use its own joint-goal projection. Other native
      // providers may share that component but cannot silently substitute
      // their projection for the planner's bound one.
      if (provider.capability_id.value() == "planning.motion.joint_goal") {
        Require(motion_projection_components
                    .insert(target->controllable_component_id)
                    .second,
                "managed motion component has multiple joint planners");
        selected.by_component[target->controllable_component_id] = projection;
      } else {
        selected.by_component.try_emplace(target->controllable_component_id,
                                          projection);
      }
    }
  }
  for (const auto &binding : bundle.value().cell_graph.control_bindings) {
    if (binding.provider_runtime_unit_id ==
            core::RuntimeUnitId(config.runtime_unit_id) &&
        binding.capability_id.value() == "execution.trajectory.execute" &&
        !motion_projection_components.contains(
            binding.controllable_component_id))
      return unavailable("motion component has no active native projection");
  }
  if (!revision_selected) {
    selected.projection_revision = expected;
    return selected;
  }
  // A gripper with an independent controller need not have a motion planner.
  // Its frame/Scene view is the same cell projection already selected for the
  // motion owners; this does not create a planner or a projection lease for
  // the gripper.
  Require(cell_projection != nullptr,
          "selected native projection has no cell model");
  for (const auto &binding : bundle.value().cell_graph.control_bindings) {
    if (binding.provider_runtime_unit_id !=
            core::RuntimeUnitId(config.runtime_unit_id) ||
        (binding.capability_id.value() != "execution.trajectory.execute" &&
         binding.capability_id.value() != "tool.gripper.command"))
      continue;
    selected.by_component.try_emplace(binding.controllable_component_id,
                                      cell_projection);
  }
  return selected;
}

[[nodiscard]] int
RunManagedRuntimeChild(const ManagedRuntimeChildConfig &config);
[[nodiscard]] RoboPlanCandidateBindingDTO
CandidateBinding(const core::RuntimeParticipantBinding &runtime,
                 const deployment::VerifiedRetainedModelMap &model_map) {
  const auto &value = runtime.value();
  Require(value.model_groups.size() == 1U,
          "motion binding has no sole retained model group");
  const auto &group = value.model_groups.front();
  const auto model = std::find_if(
      value.model_bindings.begin(), value.model_bindings.end(),
      [&](const auto &candidate) {
        return candidate.model_instance_id == group.model_instance_id;
      });
  Require(model != value.model_bindings.end(),
          "motion model group has no retained model revision");
  std::vector<core::ResourceId> resources;
  std::vector<std::string> compiled_joint_names;
  resources.reserve(value.resources.size());
  compiled_joint_names.reserve(value.resources.size());
  for (const auto &resource : value.resources) {
    resources.push_back(resource.resource_id);
    compiled_joint_names.push_back(resource.compiled_resource_name);
  }
  auto frames = retained_motion_planner_frames(runtime, &model_map);
  return RoboPlanCandidateBindingDTO{
      value.controllable_component_id, value.command_target_id,
      group.model_instance_id,         model->model_revision,
      group.compiled_group_name,       std::move(resources),
      std::move(compiled_joint_names), std::move(frames)};
}

[[nodiscard]] core::LogicalSceneSnapshotDTO
EmptyScene(const core::CellId &cell_id, const core::SceneRevision &revision) {
  core::CollisionPolicySnapshot policy;
  policy.revision = {1U,
                     std::string(core::kCanonicalEmptyCollisionPolicyDigest)};
  core::LogicalSceneSnapshotDTO snapshot{revision, cell_id,           0U, 0U,
                                         0U,       std::move(policy), {}, {}};
  Require(core::logical_scene_identity::ComputeLogicalSceneContentHash(
              snapshot) == revision.content_hash &&
              snapshot.locally_valid(),
          "active scene revision is not the exact canonical empty scene; "
          "live scene consumption is not available");
  return snapshot;
}

[[nodiscard]] deployment::ActiveRuntimeParticipantFactsDTO
ActiveFacts(const deployment::RuntimeProgramTargetBinding &primary,
            std::span<const deployment::RuntimeProgramTargetBinding> supporting,
            const core::RuntimeEpoch &runtime_epoch,
            core::ActiveControlConfigurationId active_configuration_id) {
  Require(primary.desired_route().has_value(),
          "runtime binding has no desired route");
  std::set<core::RuntimeUnitId> runtime_units(
      primary.component().runtime_unit_ids.begin(),
      primary.component().runtime_unit_ids.end());
  if (primary.control_domain().has_value()) {
    runtime_units.insert(primary.control_domain()->runtime_unit_ids.begin(),
                         primary.control_domain()->runtime_unit_ids.end());
  }
  std::map<core::ProviderInstanceId, core::RuntimeUnitId> providers;
  const auto insert_provider = [&](const core::ProviderInstanceId &provider,
                                   const core::RuntimeUnitId &runtime_unit) {
    const auto [found, inserted] = providers.emplace(provider, runtime_unit);
    Require(inserted || found->second == runtime_unit,
            "runtime provider is assigned to conflicting runtime units");
    runtime_units.insert(runtime_unit);
  };
  if (primary.control_binding().has_value()) {
    insert_provider(primary.control_binding()->provider_instance_id,
                    primary.control_binding()->provider_runtime_unit_id);
  }
  if (primary.capability_provider_binding().has_value()) {
    insert_provider(
        primary.capability_provider_binding()->provider_instance_id,
        retained_provider_runtime_unit(*primary.capability_provider_binding()));
  }
  for (const auto &support : supporting) {
    if (support.capability_provider_binding().has_value()) {
      insert_provider(
          support.capability_provider_binding()->provider_instance_id,
          retained_provider_runtime_unit(
              *support.capability_provider_binding()));
    }
  }
  std::vector<core::RuntimeUnitEpochBindingDTO> runtime_epochs;
  runtime_epochs.reserve(runtime_units.size());
  for (const auto &runtime_unit : runtime_units) {
    runtime_epochs.push_back({runtime_unit, runtime_epoch});
  }
  std::vector<deployment::RuntimeProviderEpochFactDTO> provider_epochs;
  provider_epochs.reserve(providers.size());
  for (const auto &[provider, runtime_unit] : providers) {
    provider_epochs.push_back({provider, runtime_unit, runtime_epoch});
  }
  return deployment::ActiveRuntimeParticipantFactsDTO{
      *primary.desired_route(), std::move(active_configuration_id),
      core::ActiveControlConfigurationGeneration(1U), std::move(runtime_epochs),
      std::move(provider_epochs)};
}

[[nodiscard]] std::vector<core::RuntimeParticipantBinding>
BuildControlBindingRepresentatives(
    const deployment::ProgramBinding &direct_control_binding,
    const core::RuntimeParticipantBinding &primary_binding,
    const deployment::RetainedBundle &bundle,
    const deployment::VerifiedRetainedModelMap &model_map,
    const core::RuntimeEpoch &runtime_epoch,
    const core::ActiveControlConfigurationId &active_configuration_id) {
  const auto &primary = primary_binding.value();
  Require(primary.control_path.has_value(),
          "direct-control primary has no exact control path");
  const auto &primary_path = *primary.control_path;
  const auto &targets = direct_control_binding.value().target_bindings;
  const auto target =
      std::find_if(targets.begin(), targets.end(), [&](const auto &candidate) {
        return candidate.target.component_id ==
                   primary.controllable_component_id &&
               candidate.target.command_target_id == primary.command_target_id;
      });
  Require(target != targets.end() &&
              std::find_if(std::next(target), targets.end(),
                           [&](const auto &candidate) {
                             return candidate.target.component_id ==
                                        primary.controllable_component_id &&
                                    candidate.target.command_target_id ==
                                        primary.command_target_id;
                           }) == targets.end(),
          "direct-control physical target is absent or ambiguous");

  std::vector<core::RuntimeParticipantBinding> representatives;
  for (const auto &capability : target->capability_bindings) {
    if (!capability.control_binding.has_value()) {
      continue;
    }
    if (capability.capability_id == primary.capability_id) {
      representatives.push_back(primary_binding);
      continue;
    }
    const auto resolved = deployment::resolve_runtime_program_target(
        direct_control_binding, target->target,
        capability.capability_id, bundle, model_map);
    auto sealed = core::verify_runtime_participant_binding(
        deployment::build_runtime_participant_binding_dto(
            resolved,
            ActiveFacts(resolved, {}, runtime_epoch, active_configuration_id)));
    if (!sealed.ok()) {
      Fail("direct-control control-binding representative failed "
           "verification: " +
           core::ErrorJson(sealed.error()));
    }
    representatives.push_back(std::move(sealed.value()));
  }
  std::sort(representatives.begin(), representatives.end(),
            [](const auto &left, const auto &right) {
              return left.value().control_path->control_binding_id <
                     right.value().control_path->control_binding_id;
            });

  const auto &desired = bundle.value().desired_control_configurations;
  const auto configuration =
      std::find_if(desired.begin(), desired.end(), [&](const auto &candidate) {
        return candidate.control_domain_id == primary_path.control_domain_id;
      });
  Require(configuration != desired.end() &&
              std::find_if(std::next(configuration), desired.end(),
                           [&](const auto &candidate) {
                             return candidate.control_domain_id ==
                                    primary_path.control_domain_id;
                           }) == desired.end() &&
              representatives.size() == configuration->binding_routes.size(),
          "direct-control target does not cover its exact desired domain");
  for (const auto &route : configuration->binding_routes) {
    const auto found = std::find_if(
        representatives.begin(), representatives.end(),
        [&](const auto &candidate) {
          const auto &path = *candidate.value().control_path;
          return path.control_binding_id == route.control_binding_id &&
                 path.control_binding_revision ==
                     route.control_binding_revision &&
                 path.control_route_id == route.control_route_id;
        });
    Require(found != representatives.end(),
            "direct-control target omits one desired control binding");
  }
  return representatives;
}

[[nodiscard]] CanonicalValue
ManualControlContractValue(const core::RuntimeParticipantBindingDTO &binding) {
  CanonicalValue::Array supporting_providers;
  supporting_providers.reserve(
      binding.supporting_capability_provider_paths.size());
  for (const auto &path : binding.supporting_capability_provider_paths) {
    supporting_providers.emplace_back(CanonicalValue::Object{
        {"capability_definition_revision",
         CanonicalValue(path.capability_definition_revision.value())},
        {"capability_id", CanonicalValue(path.capability_id.value())},
        {"capability_provider_binding_id",
         CanonicalValue(path.capability_provider_binding_id.value())},
        {"capability_provider_binding_revision",
         CanonicalValue(path.capability_provider_binding_revision.value())},
        {"provider_manifest_id",
         CanonicalValue(path.provider_manifest_id.value())},
        {"provider_manifest_revision",
         CanonicalValue(path.provider_manifest_revision.value())},
    });
  }
  CanonicalValue command_schema(nullptr);
  if (binding.command_schema.has_value()) {
    command_schema = CanonicalValue(CanonicalValue::Object{
        {"command_schema_id",
         CanonicalValue(binding.command_schema->command_schema_id.value())},
        {"command_schema_revision",
         CanonicalValue(
             binding.command_schema->command_schema_revision.value())},
    });
  }
  CanonicalValue control_path(nullptr);
  if (binding.control_path.has_value()) {
    const auto &path = *binding.control_path;
    control_path = CanonicalValue(CanonicalValue::Object{
        {"control_binding_id", CanonicalValue(path.control_binding_id.value())},
        {"control_binding_revision",
         CanonicalValue(path.control_binding_revision.value())},
        {"control_interface_contract_id",
         CanonicalValue(path.control_interface_contract_id.value())},
        {"control_interface_revision",
         CanonicalValue(path.control_interface_revision.value())},
        {"controller_topology_id",
         CanonicalValue(path.controller_topology_id.value())},
        {"stop_evidence_policy_id",
         CanonicalValue(path.stop_evidence_policy_id.value())},
        {"stop_evidence_policy_revision",
         CanonicalValue(path.stop_evidence_policy_revision.value())},
        {"topology_revision", CanonicalValue(path.topology_revision.value())},
    });
  }
  return CanonicalValue(CanonicalValue::Object{
      {"command_schema", std::move(command_schema)},
      {"control_path", std::move(control_path)},
      {"operation_capability_definition_revision",
       CanonicalValue(binding.capability_definition_revision.value())},
      {"operation_capability_id",
       CanonicalValue(binding.capability_id.value())},
      {"supporting_providers", CanonicalValue(std::move(supporting_providers))},
  });
}

[[nodiscard]] CanonicalValue
CanonicalNullableNumber(const std::optional<double> &value) {
  if (!value.has_value()) {
    return CanonicalValue(nullptr);
  }
  return CanonicalValue(value.value());
}

[[nodiscard]] CanonicalValue
CanonicalNullableText(const std::optional<std::string> &value) {
  if (!value.has_value()) {
    return CanonicalValue(nullptr);
  }
  return CanonicalValue(*value);
}

[[nodiscard]] CanonicalValue BuildManualControlGripperDescriptor(
    const core::RuntimeParticipantBinding &gripper_binding,
    const std::optional<RetainedGripperPositionLimits> &gripper_limits,
    const std::vector<deployment::ros2_control_execution_runtime_contract::
                          Configuration::GripperTargetConfiguration>
        &gripper_target_configurations,
    const deployment::VerifiedRetainedModelMap &model_map,
    const deployment::ParsedModelDocuments &documents) {
  const auto &gripper = gripper_binding.value();
  Require(gripper.resources.size() == 1U,
          "manual-control descriptor crosses its exact resource inventory");
  const auto &resource = gripper.resources.front();
  CanonicalValue::Array followers;
  if (gripper.control_path.has_value()) {
    const auto *coordinate_map = model_map.find_binding(
        gripper.controllable_component_id, gripper.command_target_id,
        gripper.control_path->control_binding_id);
    Require(coordinate_map != nullptr,
            "manual-control gripper descriptor has no retained coordinate map");
    const auto row = std::find_if(
        coordinate_map->resources.begin(), coordinate_map->resources.end(),
        [&](const auto &candidate) {
          return candidate.resource_id == resource.resource_id;
        });
    Require(row != coordinate_map->resources.end(),
            "manual-control gripper descriptor has no exact resource row");
    Require(resource.source_joint_name.has_value()
                ? !row->coordinates.empty() &&
                      !row->component_local_coordinate_kind.has_value()
                : row->coordinates.empty() &&
                      row->component_local_coordinate_kind ==
                          resource.coordinate_kind,
            "manual-control gripper descriptor crosses coordinate semantics");
    for (const auto &coordinate : row->coordinates) {
      if (!coordinate.derived_mimic) {
        continue;
      }
      followers.emplace_back(CanonicalValue::Object{
          {"compiled_coordinate_name",
           CanonicalValue(coordinate.compiled_joint_name)},
          {"multiplier", CanonicalValue(coordinate.multiplier)},
          {"offset", CanonicalValue(coordinate.offset)},
          {"source_coordinate_name",
           CanonicalValue(coordinate.source_joint_name)},
      });
    }
  }

  std::map<std::string, CanonicalValue> named_presets;
  std::optional<core::ModelInstanceId> gripper_model_instance_id;
  std::optional<std::string> source_group_name;
  if (documents.srdf.has_value() && resource.source_joint_name.has_value()) {
    const auto group = std::find_if(
        gripper.model_groups.begin(), gripper.model_groups.end(),
        [&](const auto &candidate) {
          return std::find(candidate.expanded_compiled_joint_names.begin(),
                           candidate.expanded_compiled_joint_names.end(),
                           resource.compiled_resource_name) !=
                 candidate.expanded_compiled_joint_names.end();
        });
    Require(
        group != gripper.model_groups.end() &&
            std::find_if(
                std::next(group), gripper.model_groups.end(),
                [&](const auto &candidate) {
                  return std::find(
                             candidate.expanded_compiled_joint_names.begin(),
                             candidate.expanded_compiled_joint_names.end(),
                             resource.compiled_resource_name) !=
                         candidate.expanded_compiled_joint_names.end();
                }) == gripper.model_groups.end(),
        "manual-control gripper resource has no unique retained group");
    const auto source_group = std::find_if(
        model_map.symbols().begin(), model_map.symbols().end(),
        [&](const auto &symbol) {
          return symbol.source.model_instance_id == group->model_instance_id &&
                 symbol.source.kind ==
                     deployment::OccurrenceSymbolKind::kSrdfGroup &&
                 symbol.compiled_name == group->compiled_group_name;
        });
    Require(source_group != model_map.symbols().end(),
            "manual-control gripper group has no retained source identity");
    gripper_model_instance_id = group->model_instance_id;
    source_group_name = source_group->source.source_name;
    std::map<std::string, std::string> source_state_names;
    for (const auto &symbol : model_map.symbols()) {
      if (symbol.source.model_instance_id != group->model_instance_id ||
          symbol.source.kind !=
              deployment::OccurrenceSymbolKind::kSrdfGroupState) {
        continue;
      }
      Require(source_state_names
                  .emplace(symbol.compiled_name, symbol.source.source_name)
                  .second,
              "manual-control preset has no unique retained source name");
    }
    std::map<std::string, std::string> source_coordinate_names;
    for (const auto &coordinate : model_map.coordinates()) {
      if (coordinate.model_instance_id != group->model_instance_id) {
        continue;
      }
      Require(source_coordinate_names
                  .emplace(coordinate.compiled_joint_name,
                           coordinate.source_joint_name)
                  .second,
              "manual-control preset coordinate is not unique");
    }
    for (const auto &state : documents.srdf->group_states) {
      if (state.group_name != group->compiled_group_name) {
        continue;
      }
      const auto master = std::find_if(
          state.joints.begin(), state.joints.end(), [&](const auto &joint) {
            return joint.joint_name == resource.compiled_resource_name;
          });
      if (master == state.joints.end()) {
        continue;
      }
      const auto symbol = source_state_names.find(state.name);
      Require(symbol != source_state_names.end(),
              "manual-control preset has no unique retained source name");
      CanonicalValue::Array coordinates;
      coordinates.reserve(state.joints.size());
      for (const auto &joint : state.joints) {
        const auto source = source_coordinate_names.find(joint.joint_name);
        Require(source != source_coordinate_names.end(),
                "manual-control preset names an unknown retained coordinate");
        coordinates.emplace_back(CanonicalValue::Object{
            {"position", CanonicalValue(joint.value)},
            {"source_coordinate_name", CanonicalValue(source->second)},
        });
      }
      Require(
          named_presets
              .emplace(
                  symbol->second,
                  CanonicalValue(CanonicalValue::Object{
                      {"coordinates", CanonicalValue(std::move(coordinates))},
                      {"master_position", CanonicalValue(master->value)},
                      {"name", CanonicalValue(symbol->second)},
                  }))
              .second,
          "manual-control preset source name is not unique");
    }
  }
  CanonicalValue::Array presets;
  presets.reserve(named_presets.size());
  for (auto &entry : named_presets) {
    presets.emplace_back(std::move(entry.second));
  }

  const auto authored_configuration = std::find_if(
      gripper_target_configurations.begin(),
      gripper_target_configurations.end(), [&](const auto &candidate) {
        return candidate.controllable_component_id ==
                   gripper.controllable_component_id &&
               candidate.command_target_id == gripper.command_target_id;
      });
  const auto has_authored_configuration =
      authored_configuration != gripper_target_configurations.end();
  if (has_authored_configuration) {
    Require(gripper_model_instance_id.has_value() &&
                source_group_name.has_value(),
            "authored gripper configuration has no exact retained model group");
    Require(
        named_presets.contains(authored_configuration->open_state_ref) &&
            named_presets.contains(authored_configuration->closed_state_ref),
        "authored gripper state reference is not a retained SRDF preset");
    // A link of the gripper's own model or, when it has
    // none of that name, of a tool mounted on the gripper's component.
    const auto require_source_link = [&](const std::string &source_name,
                                         const std::string_view field) {
      const auto links_on = [&](const auto &on_model) {
        return std::count_if(
            model_map.symbols().begin(), model_map.symbols().end(),
            [&](const auto &symbol) {
              return on_model(symbol.source.model_instance_id) &&
                     symbol.source.kind ==
                         deployment::OccurrenceSymbolKind::kLink &&
                     symbol.source.source_name == source_name;
            });
      };
      const auto own = links_on([&](const core::ModelInstanceId &instance) {
        return instance == *gripper_model_instance_id;
      });
      // The model's owner and the mounts come from the cell kinematic
      // index.
      const auto &index = model_map.kinematic_index();
      Require(own == 1 ||
                  (own == 0 &&
                   links_on([&](const core::ModelInstanceId &instance) {
                     const auto *owner = index.owner_of(instance);
                     return owner != nullptr &&
                            *owner != gripper.controllable_component_id &&
                            index.carries(gripper.controllable_component_id,
                                          *owner);
                   }) == 1),
              "authored gripper " + std::string(field) +
                  " is not one exact retained source link");
    };
    require_source_link(authored_configuration->mount_frame, "mount frame");
    require_source_link(authored_configuration->attach_frame, "attach frame");
    require_source_link(authored_configuration->tcp_frame, "TCP frame");
    for (const auto &link : authored_configuration->grip_body_links) {
      require_source_link(link, "grip body link");
    }
    for (const auto &frame : authored_configuration->auxiliary_frames) {
      require_source_link(frame, "auxiliary frame");
    }
  }
  CanonicalValue::Array grip_body_links;
  CanonicalValue::Array auxiliary_frames;
  std::optional<std::string> description;
  std::optional<std::string> actuation_kind;
  std::optional<std::string> output_mode;
  std::optional<std::string> open_state_ref;
  std::optional<std::string> closed_state_ref;
  std::optional<double> command_duration_s;
  std::optional<std::string> mount_frame;
  std::optional<std::string> attach_frame;
  std::optional<std::string> tcp_frame;
  if (has_authored_configuration) {
    description = authored_configuration->description;
    actuation_kind = authored_configuration->actuation_kind;
    output_mode = authored_configuration->output_mode == core::GripperOutputMode::kNone ? "none" : "commanded";
    open_state_ref = authored_configuration->open_state_ref;
    closed_state_ref = authored_configuration->closed_state_ref;
    command_duration_s = authored_configuration->command_duration_s;
    mount_frame = authored_configuration->mount_frame;
    attach_frame = authored_configuration->attach_frame;
    tcp_frame = authored_configuration->tcp_frame;
    grip_body_links.reserve(authored_configuration->grip_body_links.size());
    for (const auto &link : authored_configuration->grip_body_links) {
      grip_body_links.emplace_back(link);
    }
    auxiliary_frames.reserve(authored_configuration->auxiliary_frames.size());
    for (const auto &frame : authored_configuration->auxiliary_frames) {
      auxiliary_frames.emplace_back(frame);
    }
  }

  std::optional<std::string> state_authority_id;
  std::optional<std::string> state_authority_class;
  std::optional<std::string> control_interface_contract_id;
  if (gripper.control_path.has_value()) {
    state_authority_id = gripper.control_path->state_authority_id.value();
    state_authority_class = std::string(
        core::to_string(gripper.control_path->state_authority_class));
    control_interface_contract_id =
        gripper.control_path->control_interface_contract_id.value();
  }

  const auto coordinate_kind =
      resource.coordinate_kind == core::CoordinateKind::kAngular ? "angular_rad"
                                                                 : "linear_m";
  CanonicalValue::Object descriptor{
      {"actuation_kind", CanonicalNullableText(actuation_kind)},
      {"output_mode", CanonicalNullableText(output_mode)},
      {"attach_frame", CanonicalNullableText(attach_frame)},
      {"auxiliary_frames", CanonicalValue(std::move(auxiliary_frames))},
      {"closed_state_ref", CanonicalNullableText(closed_state_ref)},
      {"command_target_id", CanonicalValue(gripper.command_target_id.value())},
      {"command_duration_s", CanonicalNullableNumber(command_duration_s)},
      {"command_kind", CanonicalValue("gripper_position")},

      {"completion_policy", CanonicalValue(actuation_kind == "pneumatic"
          ? (output_mode == "none" || (has_authored_configuration && authored_configuration->pneumatic_io)
                 ? "no_output" : "output_delivery")
          : "goal_fenced_target_reached")},
      {"control_interface_contract_id",
       CanonicalNullableText(control_interface_contract_id)},
      {"contracts", ManualControlContractValue(gripper)},
      {"controllable_component_id",
       CanonicalValue(gripper.controllable_component_id.value())},
      {"coordinate_kind", CanonicalValue(coordinate_kind)},
      {"description", CanonicalNullableText(description)},
      {"grasp_confirmation_policy",
       CanonicalValue(actuation_kind == "pneumatic" ? "not_required" : "binding_feedback_required")},
      {"grip_body_links", CanonicalValue(std::move(grip_body_links))},
      {"mimic_followers", CanonicalValue(std::move(followers))},
      {"max_position", gripper_limits.has_value()
                           ? CanonicalValue(gripper_limits->upper_position)
                           : CanonicalValue(nullptr)},
      {"min_position", gripper_limits.has_value()
                           ? CanonicalValue(gripper_limits->lower_position)
                           : CanonicalValue(nullptr)},
      {"mount_frame", CanonicalNullableText(mount_frame)},
      {"named_presets", CanonicalValue(std::move(presets))},
      {"open_state_ref", CanonicalNullableText(open_state_ref)},
      {"schema_version",
       CanonicalValue("manyforge.manual_control_gripper_descriptor.v5")},
      {"source_coordinate_name",
       CanonicalValue(resource.source_joint_name.has_value()
                          ? *resource.source_joint_name
                          : resource.compiled_resource_name)},
      {"source_group_name", CanonicalNullableText(source_group_name)},
      {"source_kind", CanonicalValue(resource.source_joint_name.has_value()
                                         ? "model_role"
                                         : "component_local")},
      {"state_authority_class", CanonicalNullableText(state_authority_class)},
      {"state_authority_id", CanonicalNullableText(state_authority_id)},
      {"target", CanonicalValue(CanonicalValue::Object{
          {"component_id", CanonicalValue(gripper.controllable_component_id.value())},
          {"command_target_id", CanonicalValue(gripper.command_target_id.value())}})},
      {"tcp_frame", CanonicalNullableText(tcp_frame)},
      {"transport_kind", CanonicalValue("resolved_binding")},
      {"unit", CanonicalValue(coordinate_kind == std::string_view("angular_rad")
                                  ? "rad"
                                  : "m")},
  };
  // Opt-in typed grasp confirmation: present only when the authored row
  // requires it, so every other descriptor is unchanged.
  if (has_authored_configuration && authored_configuration->grasp_confirmation &&
      authored_configuration->grasp_confirmation->required)
    descriptor.emplace_back("grasp_confirmation", CanonicalValue("required"));
  return CanonicalValue(std::move(descriptor));
}

[[nodiscard]] CanonicalValue BuildManualControlMotionDescriptor(
    const core::RuntimeParticipantBinding &motion_binding,
    const core::JointLimitsDTO &motion_limits,
    const std::optional<core::RuntimeParticipantPolicySelection>
        &motion_participant_policy,
    const std::optional<double> &deployment_maximum_tcp_linear_speed_mps,
    const deployment::execution_runtime_contract::
        OrdinaryMotionJerkSettings *ordinary_jerk_settings,
    const std::vector<deployment::execution_runtime_contract::
                          Configuration::DirectControlJointLimit>
        &direct_control_joint_limits,
    const deployment::VerifiedRetainedModelMap &model_map,
    const std::vector<deployment::DirectControlTcp> &motion_tcps) {
  const auto &motion = motion_binding.value();
  // Keep the selected flange child even when it has no declared TCP entry.
  const auto *end_effector_component = model_map.kinematic_index().tool_on(
      motion.controllable_component_id, "flange");
  Require(
      motion.resources.size() == motion_limits.joint_names.size() &&
          motion.resources.size() == motion_limits.position_lower_rad.size() &&
          motion.resources.size() == motion_limits.position_upper_rad.size() &&
          motion.resources.size() == motion_limits.velocity_max_rad_s.size() &&
          (motion_limits.acceleration_max_rad_s2.empty() ||
           motion.resources.size() ==
               motion_limits.acceleration_max_rad_s2.size()),
      "manual-control descriptor crosses its exact resource inventory");

  CanonicalValue::Array frames;
  frames.reserve(motion.frame_bindings.size());
  for (const auto &frame : motion.frame_bindings) {
    frames.emplace_back(CanonicalValue::Object{
        {"compiled_frame_name", CanonicalValue(frame.compiled_frame_name)},
        {"reference", CanonicalValue(CanonicalValue::Object{
                          {"component_id", CanonicalValue(frame.reference.component_id.value())},
                          {"frame_id", CanonicalValue(frame.reference.frame_id.value())}})},
        {"model_instance_id", CanonicalValue(frame.model_instance_id.value())},
        {"model_revision", CanonicalValue(frame.model_revision.value())},
    });
  }
  // The TCPs Robot Control can move at (deployment computes the
  // default, owner names and one row per compiled frame).
  CanonicalValue::Array tcps;
  tcps.reserve(motion_tcps.size());
  for (const auto &tcp : motion_tcps) {
    const auto &frame = tcp.binding.frame;
    CanonicalValue::Array contact_body_roles;
    contact_body_roles.reserve(tcp.binding.contact_body_role_ids.size());
    for (const auto &role : tcp.binding.contact_body_role_ids)
      contact_body_roles.emplace_back(role.value());
    CanonicalValue::Object tcp_row{
        {"default", CanonicalValue(tcp.binding.end_effector)},
        {"display", CanonicalValue(tcp.display)},
        {"entry", core::EncodeTcpEntryReference(TcpReference(tcp.binding))},
        {"frame", CanonicalValue(CanonicalValue::Object{
                      {"compiled_frame_name", CanonicalValue(frame.compiled_frame_name)},
                      {"reference", CanonicalValue(CanonicalValue::Object{
                          {"component_id", CanonicalValue(frame.reference.component_id.value())},
                          {"frame_id", CanonicalValue(frame.reference.frame_id.value())}})},
                      {"model_instance_id", CanonicalValue(frame.model_instance_id.value())},
                      {"model_revision", CanonicalValue(frame.model_revision.value())},
                  })},
        {"contact_body_role_ids", CanonicalValue(std::move(contact_body_roles))},
        {"mounted_elsewhere", CanonicalValue(tcp.mounted_elsewhere)},
        {"mounted_here", CanonicalValue(tcp.mounted_here)},
    };
    tcps.emplace_back(CanonicalValue(std::move(tcp_row)));
  }
  CanonicalValue::Array joints;
  joints.reserve(motion.resources.size());
  for (std::size_t index = 0U; index < motion.resources.size(); ++index) {
    const auto &resource = motion.resources[index];
    Require(resource.source_joint_name.has_value(),
            "manual-control motion descriptor has a non-model coordinate");
    Require(motion_limits.joint_names[index] == resource.compiled_resource_name,
            "manual-control motion descriptor crosses its exact joint order");
    joints.emplace_back(CanonicalValue::Object{
        {"compiled_joint_name",
         CanonicalValue(resource.compiled_resource_name)},
        {"max_acceleration_rad_s2",
         motion_limits.acceleration_max_rad_s2.empty()
             ? CanonicalValue(nullptr)
             : CanonicalValue(motion_limits.acceleration_max_rad_s2[index])},
        {"max_position_rad",
         CanonicalValue(motion_limits.position_upper_rad[index])},
        {"max_velocity_rad_s",
         CanonicalValue(motion_limits.velocity_max_rad_s[index])},
        {"min_position_rad",
         CanonicalValue(motion_limits.position_lower_rad[index])},
        {"source_joint_name", CanonicalValue(*resource.source_joint_name)},
        {"unit", CanonicalValue("rad")},
    });
  }
  CanonicalValue operational_limit(nullptr);
  if (deployment_maximum_tcp_linear_speed_mps.has_value()) {
    operational_limit = CanonicalValue(CanonicalValue::Object{
        {"maximum_tcp_linear_speed_mps",
         CanonicalValue(*deployment_maximum_tcp_linear_speed_mps)},
    });
  }
  CanonicalValue::Array operational_joint_limits;
  CanonicalValue::Array ordinary_jerk_joints;
  operational_joint_limits.reserve(motion.resources.size());
  for (std::size_t index = 0U; index < motion.resources.size(); ++index) {
    const auto &resource = motion.resources[index];
    const auto authored = std::find_if(
        direct_control_joint_limits.begin(), direct_control_joint_limits.end(),
        [&](const auto &candidate) {
          return candidate.controllable_component_id ==
                     motion.controllable_component_id &&
                 candidate.command_target_id == motion.command_target_id &&
                 resource.source_joint_name.has_value() &&
                 candidate.source_joint_name == *resource.source_joint_name;
        });
    std::optional<double> authored_velocity;
    std::optional<double> authored_acceleration;
    std::optional<double> authored_jerk;
    if (authored != direct_control_joint_limits.end()) {
      authored_velocity = authored->max_velocity_rad_s;
      authored_acceleration = authored->max_acceleration_rad_s2;
      authored_jerk = authored->max_jerk_rad_s3;
    }
    const auto model_acceleration =
        motion_limits.acceleration_max_rad_s2.empty()
            ? std::optional<double>{}
            : std::optional<double>{
                  motion_limits.acceleration_max_rad_s2[index]};
    auto effective_acceleration = model_acceleration;
    if (authored_acceleration.has_value() &&
        (!effective_acceleration.has_value() ||
         authored_acceleration.value() < effective_acceleration.value())) {
      effective_acceleration = authored_acceleration;
    }
    auto effective_velocity = motion_limits.velocity_max_rad_s[index];
    if (authored_velocity.has_value()) {
      effective_velocity =
          std::min(effective_velocity, authored_velocity.value());
    }
    auto effective_jerk = CanonicalNullableNumber(authored_jerk);
    if (motion_participant_policy &&
        motion_participant_policy->value().ordinary_motion_jerk) {
      const auto &profile =
          *motion_participant_policy->value().ordinary_motion_jerk;
      if (!profile.enabled) {
        effective_jerk = CanonicalValue(nullptr);
      } else {
        const double ceiling =
            std::get<core::AngularJerkDTO>(
                profile.limits.at(*resource.source_joint_name))
                .value_rad_s3;
        effective_jerk = CanonicalValue(
            authored_jerk ? std::min(*authored_jerk, ceiling) : ceiling);
      }
    }
    if (ordinary_jerk_settings != nullptr) {
      const auto &settings = *ordinary_jerk_settings;
      const auto *profile =
          motion_participant_policy &&
                  motion_participant_policy->value().ordinary_motion_jerk
              ? &*motion_participant_policy->value().ordinary_motion_jerk
              : nullptr;
      if (settings.enabled) {
        Require(profile != nullptr && profile->enabled,
                "enabled ordinary jerk descriptor requires its resolved policy");
      } else {
        effective_jerk = CanonicalValue(nullptr);
      }
      const auto setting = std::find_if(
          settings.joint_limits.begin(), settings.joint_limits.end(),
          [&](const auto &row) {
            return row.source_joint_name == *resource.source_joint_name;
          });
      const char *source =
          !settings.enabled ? "off"
          : setting != settings.joint_limits.end() && setting->override_rad_s3
              ? "override"
              : "preset";
      ordinary_jerk_joints.emplace_back(CanonicalValue::Object{
          {"source_joint_name", CanonicalValue(*resource.source_joint_name)},
          {"source", CanonicalValue(source)},
          {"maximum_rad_s3",
           settings.enabled
               ? CanonicalValue(
                     std::get<core::AngularJerkDTO>(
                         profile->limits.at(*resource.source_joint_name))
                         .value_rad_s3)
               : CanonicalValue(nullptr)},
          {"preset_rad_s3",
           model_acceleration
               ? CanonicalValue(core::motion_jerk_preset_limit(
                     *model_acceleration, settings.preset_reference_time_s))
               : CanonicalValue(nullptr)},
      });
    }
    operational_joint_limits.emplace_back(CanonicalValue::Object{
        {"deployment_max_acceleration_rad_s2",
         CanonicalNullableNumber(authored_acceleration)},
        {"deployment_max_jerk_rad_s3", CanonicalNullableNumber(authored_jerk)},
        {"deployment_max_velocity_rad_s",
         CanonicalNullableNumber(authored_velocity)},
        {"effective_max_acceleration_rad_s2",
         CanonicalNullableNumber(effective_acceleration)},
        {"effective_max_jerk_rad_s3", std::move(effective_jerk)},
        {"effective_max_velocity_rad_s", CanonicalValue(effective_velocity)},
        {"model_max_acceleration_rad_s2",
         CanonicalNullableNumber(model_acceleration)},
        {"model_max_velocity_rad_s",
         CanonicalValue(motion_limits.velocity_max_rad_s[index])},
        {"source_joint_name", CanonicalValue(*resource.source_joint_name)},
    });
  }
  for (const auto &authored : direct_control_joint_limits) {
    if (authored.controllable_component_id !=
            motion.controllable_component_id ||
        authored.command_target_id != motion.command_target_id) {
      continue;
    }
    Require(std::any_of(motion.resources.begin(), motion.resources.end(),
                        [&](const auto &resource) {
                          return resource.source_joint_name.has_value() &&
                                 *resource.source_joint_name ==
                                     authored.source_joint_name;
                        }),
            "direct-control joint limit names an unknown source joint");
  }
  CanonicalValue motion_descriptor(CanonicalValue::Object{
      {"command_target_id", CanonicalValue(motion.command_target_id.value())},

      {"contracts", ManualControlContractValue(motion)},
      {"controllable_component_id",
       CanonicalValue(motion.controllable_component_id.value())},
      {"end_effector_component_id",
       end_effector_component == nullptr
           ? CanonicalValue(nullptr)
           : CanonicalValue(end_effector_component->value())},
      {"frames", CanonicalValue(std::move(frames))},
      {"joints", CanonicalValue(std::move(joints))},
      {"operational_joint_limits",
       CanonicalValue(std::move(operational_joint_limits))},
      {"operational_limit", std::move(operational_limit)},
      {"ordinary_jerk",
       ordinary_jerk_settings != nullptr
           ? CanonicalValue(CanonicalValue::Object{
                 {"enabled", CanonicalValue(ordinary_jerk_settings->enabled)},
                 {"preset_reference_time_s",
                  CanonicalValue(
                      ordinary_jerk_settings->preset_reference_time_s)},
                 {"joint_limits",
                  CanonicalValue(std::move(ordinary_jerk_joints))}})
           : CanonicalValue(nullptr)},
      {"schema_version",
       CanonicalValue("manyforge.manual_control_motion_descriptor.v8")},
      {"target", CanonicalValue(CanonicalValue::Object{
          {"component_id", CanonicalValue(motion.controllable_component_id.value())},
          {"command_target_id", CanonicalValue(motion.command_target_id.value())}})},
      {"tcps", CanonicalValue(std::move(tcps))},
  });

  return motion_descriptor;
}



/// A view whose component is only its adapter (e.g. a sensor
/// whose family runs its own process): no execution runtime, gripper or I/O
/// driver, so no Kernel registration, backend or collision resources.
[[nodiscard]] bool IsAdapterOnlyView(const Composition &view) {
  return view.component_adapter && !view.runtime && !view.gripper_runtime &&
         !(view.io_provider_drivers && !view.io_provider_drivers->empty());
}

// The cell's owner views by component: one per component, except a tool
// with several gripper targets, which has one view per target.
[[nodiscard]] std::multimap<core::ControllableComponentId, const Composition *>
IndexNativeComponentCompositions(const Composition &cell) {
  std::multimap<core::ControllableComponentId, const Composition *> result;
  const auto include = [&](const Composition &composition) {
    const bool io = composition.io_provider_drivers && !composition.io_provider_drivers->empty();
    Require(composition.component_runtime_identity() != nullptr &&
                (composition.runtime || composition.gripper_runtime || io ||
                 IsAdapterOnlyView(composition)) &&
                !(composition.runtime && composition.gripper_runtime),
            "native component composition has no exact runtime owner");
    if (io) {
      Require(composition.component_runtime_pins &&
                  composition.component_runtime_pins->matches(composition.runtime,
                      composition.gripper_runtime, composition.io_provider_drivers),
              "component lifetime pin omits or replaces an actual member");
      Require(composition.bundle != nullptr, "I/O owner has no retained product");
      std::vector<core::ControlDomainId> actual;
      for (const auto& driver : *composition.io_provider_drivers) {
        Require(driver && driver->domain().locally_valid() &&
                    driver->domain().provider()->provider.controllable_component_id ==
                        composition.controllable_component_id,
                "I/O driver group has another component or invalid actual occurrence");
        actual.push_back(driver->domain().control_domain_id);
        const auto expected = std::find_if(composition.bundle->value().cell_graph.control_domains.begin(),
            composition.bundle->value().cell_graph.control_domains.end(), [&](const auto& domain) {
              return domain.control_domain_id == driver->domain().control_domain_id;
            });
        Require(expected != composition.bundle->value().cell_graph.control_domains.end() &&
                    expected->provider() && expected->control_domain_revision == driver->domain().control_domain_revision &&
                    *expected->provider() == driver->domain().provider()->provider,
                "I/O driver group differs from its exact sealed domain membership");
      }
      std::vector<core::ControlDomainId> expected;
      for (const auto& domain : composition.bundle->value().cell_graph.control_domains)
        if (domain.provider() && domain.provider()->controllable_component_id == composition.controllable_component_id)
          expected.push_back(domain.control_domain_id);
      Require(actual == expected && std::adjacent_find(actual.begin(), actual.end()) == actual.end(),
              "I/O driver group omits or repeats an actual component domain");
    }
    const auto [first, last] = result.equal_range(composition.controllable_component_id);
    Require(std::all_of(first, last, [&](const auto &row) {
              return composition.gripper_runtime && row.second->gripper_runtime &&
                     row.second->gripper_runtime->binding().value().command_target_id !=
                         composition.gripper_runtime->binding().value().command_target_id;
            }),
            "native cell contains duplicate component runtime owners");
    result.emplace(composition.controllable_component_id, &composition);
  };
  include(cell);
  for (const auto &participant : cell.participant_compositions) {
    Require(participant != nullptr,
            "native cell contains a missing component runtime owner");
    include(*participant);
  }
  return result;
}

// Only the primary view carries the component process. Additional target
// views on the same handle participate in that exact launch.
[[nodiscard]] bool SharesToolLaunch(const Composition *owner, const Composition *primary) {
  return owner != primary && owner->gripper_runtime && !owner->controller_process &&
         primary->controller_process && primary->ros2_control_runtime_handle &&
         primary->ros2_control_runtime_handle == owner->ros2_control_runtime_handle;
}

// Exact existing scalar owner/configuration facts distinguish an intentionally
// absent physical launch from a lost Commanded/arm process. Never infer None
// from a null process, a target name, or unavailable feedback.
[[nodiscard]] bool IsLocalNoOutputGripperOwner(const Composition& owner) {
  if (owner.runtime || !owner.gripper_runtime || !owner.direct_control_gripper_binding)
    return false;
  const auto binding = owner.gripper_runtime->binding();
  const auto* backend = owner.gripper_runtime->backend();
  const auto& target = binding.value().command_target_id.value();
  return backend && binding.value().controllable_component_id ==
                        owner.direct_control_gripper_binding->value().controllable_component_id &&
         binding.value().command_target_id ==
             owner.direct_control_gripper_binding->value().command_target_id &&
         backend->gripper_actuation_kind(target) == core::GripperActuationKind::kPneumatic &&
         backend->gripper_output_mode(target) == core::GripperOutputMode::kNone;
}

struct VerifiedLocalNoneProcessOwner final {
  std::shared_ptr<RetainedGripperRuntime> runtime;
  std::shared_ptr<RetainedRos2ControlRuntimeHandle> handle;
  core::RuntimeParticipantBinding binding;
  component_manager::ManagerComponentProcessOccurrenceDTO occurrence;
};

[[nodiscard]] VerifiedLocalNoneProcessOwner ReadVerifiedLocalNoneProcessOwner(
    const Composition& owner, const deployment::SiteFacts& site_facts,
    const component_manager::ManagerComponentProcessInventoryRequestDTO& request) {
  Require(IsLocalNoOutputGripperOwner(owner) && !owner.controller_process &&
              owner.bundle && owner.cell_runtime && owner.ros2_control_runtime_handle &&
              owner.active_addressed_kernel() == &owner.cell_runtime->addressed_kernel(),
          "local None process occurrence has no exact installed logical owner");
  const auto registration = owner.gripper_runtime->registration();
  const auto& binding = registration.binding;
  const auto& value = binding.value();
  const auto* backend = owner.gripper_runtime->backend();
  const auto* actual_backend = dynamic_cast<const ros2_control_execution::Ros2GripperCommandBackend*>(backend);
  // Each crossing named in the refusal (which fact differs).
  std::string crossing;
  const auto check = [&crossing](const bool holds, const char *fact) {
    if (!holds) crossing += std::string(crossing.empty() ? "" : ",") + fact;
  };
  check(actual_backend != nullptr, "backend");
  check(value.control_path.has_value(), "control_path");
  check(registration.engine == owner.gripper_runtime->participant_engine(), "engine");
  check(registration.stop_execution_port == owner.gripper_runtime->participant_engine(),
        "stop_port");
  // Its Stop readiness is sealed when its route opens (Enable): a prepared,
  // not yet enabled gripper has none, and is still this installed owner (a
  // New or Load right after a Load must inventory it).
  check(!registration.stop_readiness.has_value() ||
            registration.stop_readiness->value().expected_controller_domain.physical_expectation ==
                core::ControllerLifecyclePhysicalExpectation::kNotApplicablePneumaticNone,
        "stop_readiness");
  check(owner.ros2_control_runtime_handle->OwnsGripper(backend, binding), "handle_owner");
  check(value.retained_bundle_id == request.predecessor_projection_revision.retained_bundle_id,
        "retained_bundle");
  check(value.graph_revision == request.predecessor_projection_revision.graph_revision,
        "graph_revision");
  check(value.runtime_unit_epochs == std::vector<core::RuntimeUnitEpochBindingDTO>{
                                         {request.runtime_unit_id, request.runtime_epoch}},
        "runtime_unit_epoch");
  Require(crossing.empty(),
          "local None process occurrence crosses its actual binding/engine/Stop owner (" +
              crossing + ")");
  const auto logical = actual_backend->gripper_transport_readiness(value.command_target_id.value());
  Require(logical.configured && logical.logical_owner_ready &&
              logical.output_mode == core::GripperOutputMode::kNone,
          "local None process occurrence has no current configured logical backend");
  const auto& path = *value.control_path;
  // Its route opens only after Enable; the occurrence is the
  // installed logical owner itself.
  component_manager::ManagerComponentProcessOccurrenceDTO occurrence{
      value.controllable_component_id, {}, 0, component_manager::ProcessPresenceState::kAbsent,
      core::ControllerLaunchCleanupState::kNotRequested, {},
      deployment::derive_component_runtime_identity(*owner.bundle, site_facts,
                                                    value.controllable_component_id),
      component_manager::ManagerComponentProcessOwnerKindDTO::kPneumaticNoneLocal,
      component_manager::ManagerPneumaticNoneProcessOwnerDTO{
          value.command_target_id, path.control_binding_id, path.control_binding_revision}};
  const auto verified = component_manager::ValidateManagerPneumaticNoneProcessOwner(
      *owner.bundle, site_facts, request, occurrence);
  Require(verified.ok(), verified.ok() ? std::string{} : core::ErrorJson(verified.error()));
  return {owner.gripper_runtime, owner.ros2_control_runtime_handle, binding,
          std::move(occurrence)};
}

[[maybe_unused]] void
AttachProductPickPlacePlanningOwner(Composition &composition) {
  if (composition.planner_scene_projection == nullptr) {
    return;
  }
  Require(composition.scene_authority_proxy != nullptr &&
              composition.runtime != nullptr &&
              composition.active_addressed_kernel() != nullptr &&
              composition.bundle != nullptr,
          "production pick/place join has no scene, addressed owner or retained product");
  if (composition.pick_place_planning_owner != nullptr) {
    return;
  }
  // Configuration time: each perception component's grasp set and symmetry
  // (OD-469 P2-6), read once from the retained product.
  composition.pick_place_planning_owner =
      std::make_unique<core::AddressedPickPlacePlanningOwner>(
          *composition.active_addressed_kernel(),
          *composition.scene_authority_proxy,
          *composition.scene_authority_proxy,
          *composition.planner_scene_projection,
          deployment::PerceptionGraspModels(*composition.bundle));
}

void InstallDirectSceneFrameResolver(ManagedProjectionRegistry &projections,
                                     Composition &composition) {
  if (composition.planner_scene_projection == nullptr) {
    return;
  }
  Require(composition.bundle != nullptr &&
              composition.scene_frame_resolver != nullptr,
          "command-capable native projection has no direct frame resolver");
  projections.InstallActiveFrameResolverSet(*composition.bundle,
                                            composition.projection_revision,
                                            composition.scene_frame_resolver);
}

/// The host owner thread's wake (OD-649): an eventfd its main loop polls
/// beside the Manager channel. The main loop makes it before any
/// composition exists; a collision source's last release (on any thread,
/// possibly a query's real-time one) writes it: one non-blocking write.
int HostOwnerWakeDescriptor() {
  static const int descriptor = ::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK);
  return descriptor;
}

void WakeHostOwner() noexcept {
  const std::uint64_t one = 1U;
  if (::write(HostOwnerWakeDescriptor(), &one, sizeof one) < 0) {
    // Only EAGAIN: the counter is saturated, so a wake is already pending.
  }
}

/// What a committed Load binds its projections to of the cell's map
/// (OD-649): the map's body, and the mask duty for the designated one.
ProjectionOccupancyMapBinding OccupancyMapBindingOf(const Composition &composition) {
  ProjectionOccupancyMapBinding binding;
  const auto &map = composition.cell_occupancy_map;
  if (!map) return binding;
  binding.map = core::OccupancyMapDeclaration{map->component_id, map->source->source()};
  binding.mask_authority = map->mask;
  binding.mask_builder = composition.cell_occupancy_mask_builder;
  return binding;
}

/// At the irrevocable install, under the commit locks, beside the frame
/// resolver: every projection the Load installs into takes the cell's map
/// (a Load without a map clears a kept projection's).
ManagedProjectionRegistry::OccupancyMapInstall InstallCellOccupancyMap(
    ManagedProjectionRegistry &projections, const Composition &composition) {
  if (composition.planner_scene_projection == nullptr) return {};
  return projections.InstallOccupancyMapSet(*composition.bundle, composition.projection_revision,
                                            OccupancyMapBindingOf(composition));
}



std::function<ControllerLaunchReadinessEvidence()>
CachedControllerLaunchReadinessSource(
    const std::shared_ptr<RetainedRos2ControlRuntimeHandle> &handle) {
  return [weak = std::weak_ptr<RetainedRos2ControlRuntimeHandle>(handle)] {
    ControllerLaunchReadinessEvidence facts;
    const auto handle = weak.lock();
    if (!handle)
      return facts;
    const auto activity = handle->arm_activity();
    facts.controller_manager_present = activity.controller_manager_present;
    facts.controller_observed = activity.observed;
    if (activity.observed) {
      facts.controller_loaded = activity.controller_loaded;
      facts.arm_controller_active = activity.controller_active;
      facts.hardware_ready = activity.hardware_active;
    }
    if (const auto port = handle->current_port()) {
      facts.known = true;
      const auto readiness = port->ReadReadiness();
      facts.controller_bound = readiness.controller_bound;
      facts.binding_epoch = readiness.binding_epoch.value();
      const auto sample = port->ReadSample();
      facts.joint_sample_available = sample.has_value();
      if (sample)
        facts.sample_age_ns = std::max<core::TimePoint>(
            0, WallClock{}.now() - sample->local_receipt_stamp_ns);
    }
    return facts;
  };
}


/// A retained component keeps its membership and, on an arm member, its
/// owner.
void CarryRetainedMembership(Composition &composition,
                             const RetainedComponentSnapshot &predecessor) {
  composition.owner_component = predecessor.owner_component;
  composition.owner_handle = predecessor.owner_handle;
  composition.owner_family = predecessor.owner_family;
  composition.owner_id = predecessor.owner_id;
  composition.member_role = predecessor.member_role;
  composition.adapter_transport_consumers = predecessor.adapter_transport_consumers;
}

// The host's stream registry follows the installed product's
// Deployment overrides and logs its edge-triggered transitions.
void ApplyComponentStreamOverrides(const deployment::RetainedBundle *bundle) {
  const auto health = host_component_stream_health();
  health->SetLog([](const std::string &line) {
    host_controller_launch_supervisor().enqueue_host_log(line);
  });
  const auto applied = health->SetOverrides(
      bundle == nullptr ? std::vector<core::StreamParameterOverrideDTO>{}
                        : deployment::ComponentStreamParameterOverrides(*bundle));
  if (!applied.ok())
    host_controller_launch_supervisor().enqueue_host_log(
        "WARN manyforge component stream overrides refused: " + core::ErrorJson(applied.error()) +
        "\n");
}

// One explicit native-host lifetime, shared only by resources given this
// provider. No ROS context/participant is initialized for an empty host. The
// provider captures only this small state, never a Composition or host pointer.
struct HostRosContextState final {
  std::mutex mutex;
  std::shared_ptr<rclcpp::Context> context;
};

// Ends the host's ROS context explicitly, as a transport ends its private
// one after joining its executor threads. Declared before every transport,
// node and composition and after the adapter registry: it runs once all of
// them are destroyed and before the registry unloads the families' code.
struct HostRosContextShutdown final {
  std::shared_ptr<HostRosContextState> state;
  ~HostRosContextShutdown() {
    std::shared_ptr<rclcpp::Context> context;
    {
      std::lock_guard lock(state->mutex);
      context = state->context;
    }
    // OD-644: ManyForge's graph watcher is the only consumer of the context's
    // graph guard; a started rclcpp GraphListener would have taken graph
    // changes from it during the run. Never silent: the fault line is read by
    // the process tests after every real host run.
    if (context && context->get_graph_listener() &&
        context->get_graph_listener()->is_started())
      (void)std::fprintf(stderr, "manyforge_fault code=ros_graph_listener_started\n");
    // As ~Context, which would otherwise shut it down here: no throw out of
    // this destructor.
    if (context && context->is_valid()) {
      try { (void)context->shutdown("manyforge execution host exit"); } catch (...) {}
    }
  }
};

[[nodiscard]] ros2_control_execution::Ros2TransportResources::ContextProvider
MakeHostRosContextProvider(std::shared_ptr<HostRosContextState> state) {
  return [state = std::move(state)] {
    std::lock_guard lock(state->mutex);
    if (!state->context) {
      auto context = std::make_shared<rclcpp::Context>();
      int argc = 3;
      const char *argv[] = {"manyforge_ros_managed_host", "--ros-args",
                            "--disable-external-lib-logs"};
      context->init(argc, argv);
      // Publish only a successfully initialized context. No reset, global
      // cache, domain merge or background retry exists here.
      state->context = std::move(context);
    }
    return state->context;
  };
}

/// One Manager `HostApplyRequest` with what the host derives
/// for it: the Apply fence it holds, the public predecessor and both
/// products' per-component delta.
struct HostApplySelection final {
  core::ApplyId apply_id;
  core::ApplyGeneration apply_generation;
  core::ProjectionRevisionDTO predecessor_projection_revision;
  core::ProjectionRevisionDTO candidate_projection_revision;
  core::ActiveBundlePublicationGeneration expected_predecessor_publication_generation;
  core::ContentDigest expected_predecessor_public_pointer_digest;
  core::ConfigurationFenceId configuration_fence_id;
  core::ConfigurationFenceGeneration configuration_fence_generation;
  core::ConfigurationFenceScopeDTO configuration_fence_scope;
  deployment::ApplyComponentDeltaDTO component_delta;
  std::vector<core::ControllableComponentId> removed_components;
  std::vector<core::ControlDomainId> removed_domains;
  // The request's bound Program; a later rebuild of this Apply's product uses it.
  std::optional<component_manager::HostApplyProgramSelection> program;

  [[nodiscard]] core::ConfigurationFenceStatusQueryDTO fence_query() const {
    return {{apply_id, apply_generation}, configuration_fence_id,
            configuration_fence_generation, configuration_fence_scope};
  }
  friend bool operator==(const HostApplySelection &, const HostApplySelection &) = default;
};

/// The participation path's input (planning model and scene, Program
/// bindings, runtime participant bindings, route open and re-seal): the
/// bundle, model map and package root live here only. A component build
/// function gets a ComponentBuildInput (ComponentBuildInputOf) instead.
struct CompositionBuildInput final {
  std::filesystem::path package_root;
  std::filesystem::path execution_run_root;
  std::filesystem::path candidate_worker;
  core::CellId cell_id;
  std::optional<core::RuntimeUnitId> runtime_unit_id;
  core::RuntimeEpoch runtime_epoch;
  std::shared_ptr<const deployment::RetainedBundle> bundle;
  deployment::VerifiedRetainedModelMap model_map;
  core::ProjectionRevisionDTO projection_revision;
  core::ActiveBundlePublicationGeneration publication_generation;
  std::shared_ptr<core::ICollisionWorldSnapshotPublisher> collision_publisher;
  collision::ManyForgeCollisionEngine::SharedModelPtr collision_shared_model;
  std::vector<core::RuntimeParticipantBinding> motion_program_aliases;
  std::shared_ptr<const deployment::ProgramBindingContract> status_program;
  std::shared_ptr<const deployment::ProgramBinding> status_program_binding;
  std::optional<core::ProgramTargetReferenceDTO> status_motion_target;
  std::optional<core::ProgramTargetReferenceDTO> status_gripper_target;
  std::shared_ptr<WallClock> shared_clock;
  std::shared_ptr<SimpleScheduler> shared_scheduler;
  std::filesystem::path manager_run_root;
  std::shared_ptr<RetainedPlannerSceneProjection> planner_scene_projection;
  std::optional<core::ControllableComponentId> selected_component_id{};
  std::shared_ptr<RetainedObservationWake> observation_wake{};
  std::map<core::ControllableComponentId,
           std::shared_ptr<RetainedPlannerSceneProjection>>
      component_planner_scene_projections{};
  // Immutable Programs generated by Program Apply may live outside the
  // retained Deployment package. This is a read-only point-lookup source.
  std::filesystem::path program_artifact_root{};
  // Present only for a Manager-selected Apply composition. The startup
  // (current) composition has no Apply delta.
  std::optional<deployment::ApplyComponentDeltaDTO> managed_component_delta{};
  // One per kept owner view: a tool with several gripper targets has one
  // per target (`RetainedComponentSnapshot::gripper_target`).
  std::multimap<core::ControllableComponentId, RetainedComponentSnapshot>
      retained_component_snapshots{};
  // The selected package root may be either retained descriptor in a managed
  // child. Candidate workers receive whichever exact root was selected as FD 6.
  std::optional<int> retained_package_root_fd{};
  // Manager-opened scene content (activation) root (managed FD 9), shared by
  // the collision model and the candidate worker. Absent: scene meshes fail
  // closed.
  std::optional<int> scene_content_root_fd{};
  std::string controller_request_context{};
  std::vector<std::shared_ptr<RetainedPlannerSceneProjection>> required_projection_pins{};
  std::optional<core::NamedApplyPublicationTransactionDTO> origin_named_apply{};
  // Root cell selection only. Physical component construction keeps its
  // existing direct-control inputs and component ownership unchanged.
  std::optional<detail::SelectedProgramProducts> selected_program_products{};
  std::weak_ptr<HostComponentRuntime> camera_runtime{};
  ros2_control_execution::Ros2TransportResources::ContextProvider ros_context_provider{};
  std::shared_ptr<ros2_control_execution::SignalRecorder> motion_trace{};
  std::vector<core::RuntimeRouteConfigurationReadbackDTO> retained_routes{};
  // The robot controller's site facts (`manyforge.site.v2`); a Real
  // component resolves its robot address here at activation.
  std::optional<component_manager::SiteSettings> site_settings{};
  // The installed adapter families, the host node their
  // adapters use, and the host entries a family's adapters call: the
  // driver restart of a component (its controller launch) and the I/O
  // ingress of the families' I/O updates.
  const ComponentAdapterRegistry *adapter_registry{};
  rclcpp::Node::SharedPtr adapter_node{};
  std::shared_ptr<ros2_control_execution::Ros2TransportResources> adapter_owner{};
  std::function<core::Result<void>(const std::string &component_id, std::stop_token)>
      restart_driver{};
  ComponentIoUpdateSink io_updates{};
  ComponentIoAnomalySink io_anomalies{};
  ComponentIoAnomalyChanged io_anomaly_changed{};
  std::function<core::Result<std::shared_ptr<void>>(const std::string &)>
      enter_transport_effect{};
  // The host's stable reference to the installed cell's observed-state
  // sources; every robot's Kernel and planner keep it.
  std::shared_ptr<core::CellModelStateHandle> cell_model_state{};
  // The host's stable slot of the cell's occupancy map feed; every planner
  // offers from it.
  std::shared_ptr<const PlannerOccupancyMapSlot> planner_occupancy_map{};
  // With `selected_component_id`: the gripper target this view owns. A
  // component may have several gripper targets (a generated tool has one
  // per jaw pair); each is a view of its own with its own gripper runtime.
  std::optional<core::CommandTargetId> selected_gripper_target{};
};

[[nodiscard]] core::CellAdmissionSettlementValidator BuildOwnerSettlementValidator() {
  // Program-cycle and Program-Reset releases never reach this validator: the
  // Kernel proves them in memory. For the owners below the Kernel's exact
  // claim/release identity and settlement-kind checks are the whole proof; the
  // host trusts the owner's release and reads none of its stores.
  return [](const core::CellAdmissionClaimDTO &claim,
            const core::CellAdmissionClaimReleaseDTO &) {
        switch (claim.intent.claim_kind) {
        case core::CellAdmissionClaimKindDTO::kAuthoringMutation:
        case core::CellAdmissionClaimKindDTO::kManagerApply:
        case core::CellAdmissionClaimKindDTO::kAuthoredScene:
          return core::Result<void>::Ok();
        default:
          return core::Result<void>::Err(core::MakeError(
              "invariant_violation",
              core::ErrorReason::settlement_owner_reader_unavailable));
        }
      };
}

struct NativePhysicalBindingSet final {
  // Each native component may provide either capability independently. The
  // managed cell aggregates these per-component records; this value must not
  // combine capabilities owned by two different components.
  std::shared_ptr<const deployment::ProgramBinding> motion_program;
  std::shared_ptr<const deployment::ProgramBinding> gripper_program;
  std::optional<core::RuntimeParticipantBinding> motion;
  std::optional<core::RuntimeParticipantBinding> gripper;
  std::vector<core::RuntimeParticipantBinding> representatives;
  std::optional<core::ProgramTargetReferenceDTO> status_motion_target;
  std::optional<core::ProgramTargetReferenceDTO> status_gripper_target;
};

template <typename PhysicalBindingInput>
[[nodiscard]] NativePhysicalBindingSet ResolveNativePhysicalBindings(
    const PhysicalBindingInput &input,
    const deployment::DirectControlProgramBindingInventory &inventory,
    std::span<const core::RuntimeRouteConfigurationReadbackDTO> retained_routes =
        {}) {
  const auto select_optional_binding =
      [&](const auto &bindings, const std::string_view capability_id) {
        std::shared_ptr<const deployment::ProgramBinding> selected;
        for (const auto &entry : bindings) {
          const auto &binding = entry.binding;
          const auto target = deployment::resolve_runtime_program_target(
              *binding,
              DirectControlTarget(*binding, entry.target, capability_id).target,
              core::CapabilityId(std::string(capability_id)), *input.bundle,
              input.model_map);
          if (input.selected_component_id.has_value() &&
              target.component().controllable_component_id !=
                  *input.selected_component_id)
            continue;
          if (capability_id == "tool.gripper.command" &&
              input.selected_gripper_target.has_value() &&
              entry.target.command_target_id != *input.selected_gripper_target)
            continue;
          Require(selected == nullptr,
                  "native composition selection has multiple matching targets");
          selected = binding;
        }
        return selected;
      };
  auto motion_program = select_optional_binding(
      inventory.motion, "execution.trajectory.execute");
  std::optional<deployment::RuntimeProgramTargetBinding> motion_target;
  if (motion_program != nullptr) {
    motion_target = deployment::resolve_runtime_program_target(
        *motion_program,
        DirectControlTarget(*motion_program, DirectControlInventoryTarget(*motion_program, inventory.motion), "execution.trajectory.execute").target,
        core::CapabilityId("execution.trajectory.execute"), *input.bundle,
        input.model_map);
  }
  auto gripper_program = select_optional_binding(inventory.gripper,
                                                 "tool.gripper.command");
  std::optional<deployment::RuntimeProgramTargetBinding> gripper_target;
  if (gripper_program != nullptr) {
    gripper_target = deployment::resolve_runtime_program_target(
        *gripper_program,
        DirectControlTarget(*gripper_program, DirectControlInventoryTarget(*gripper_program, inventory.gripper), "tool.gripper.command").target,
        core::CapabilityId("tool.gripper.command"), *input.bundle,
        input.model_map);
  }

  // A component is an arm or a tool, never both (a tool is its own
  // component): one component resolves its motion or its gripper target.
  Require(!(motion_target.has_value() && gripper_target.has_value()),
          "native component binding combines motion and gripper capabilities");
  Require(
      !input.selected_component_id.has_value() || motion_target.has_value() ||
          gripper_target.has_value() ||
          IsProviderOnlyNativeComponent(input.bundle->value().cell_graph,
                                        *input.selected_component_id),
      "selected native component has no supported direct-control capability");

  std::optional<core::ProgramTargetReferenceDTO> status_motion_target;
  std::optional<core::ProgramTargetReferenceDTO> status_gripper_target;
  if (input.status_program_binding != nullptr) {
    const auto selected_target_for =
        [&](const std::optional<core::ProgramTargetReferenceDTO> &role,
                                         const std::string_view capability_id)
        -> std::optional<deployment::RuntimeProgramTargetBinding> {
      if (!role.has_value()) return std::nullopt;
      const auto found = std::find_if(
          input.status_program_binding->value().target_bindings.begin(),
          input.status_program_binding->value().target_bindings.end(),
          [&](const auto &target) {
            return target.target == *role &&
                   std::any_of(target.capability_bindings.begin(),
                               target.capability_bindings.end(),
                               [&](const auto &capability) {
                                 return capability.capability_id.value() ==
                                        capability_id;
                               });
          });
      if (found ==
          input.status_program_binding->value().target_bindings.end()) {
        return std::nullopt;
      }
      return deployment::resolve_runtime_program_target(
          *input.status_program_binding, *role,
          core::CapabilityId(std::string(capability_id)), *input.bundle,
          input.model_map);
    };
    const auto status_target_for = [&](const auto &physical_target,
                                     const auto &selected_target,
                                     const std::optional<core::ProgramTargetReferenceDTO>
                                         &selected_reference,
                                     const std::string_view capability_name)
        -> std::optional<core::ProgramTargetReferenceDTO> {
      if (!physical_target.has_value())
        return std::nullopt;
      const auto &physical_owner =
          physical_target->component().controllable_component_id;
      const auto &physical_command_target =
          physical_target->target_binding().target.command_target_id;
      if (!selected_target.has_value())
        return core::ProgramTargetReferenceDTO{physical_owner, physical_command_target};
      const bool selection_addresses_this_component =
          selected_target->component().controllable_component_id ==
              (input.selected_component_id.has_value()
                   ? *input.selected_component_id
                   : physical_owner);
      if (!selection_addresses_this_component) {
        // The selected Program may legitimately use this capability on a
        // different independently owned component. Keep this component's
        // direct-control status address tied to its own verified target.
        return core::ProgramTargetReferenceDTO{physical_owner, physical_command_target};
      }
      Require(selected_target->component().controllable_component_id ==
                  physical_owner &&
                  selected_reference.has_value() &&
                  selected_target->target_binding().target.command_target_id ==
                      physical_command_target,
              "selected Program " + std::string(capability_name) +
                  " target does not match its native component capability");
      return *selected_reference;
    };
    const auto selected_motion_target = selected_target_for(
        input.status_motion_target, "execution.trajectory.execute");
    status_motion_target = status_target_for(
        motion_target, selected_motion_target,
        input.status_motion_target, "motion");
    const auto selected_gripper_target = selected_target_for(
        input.status_gripper_target, "tool.gripper.command");
    status_gripper_target = status_target_for(
        gripper_target, selected_gripper_target,
        input.status_gripper_target, "gripper");
  } else {
    if (motion_target.has_value()) {
      status_motion_target = motion_target->target_binding().target;
    }
    if (gripper_target.has_value()) {
      status_gripper_target = gripper_target->target_binding().target;
    }
  }

  std::optional<core::RuntimeParticipantBinding> motion;
  if (motion_target.has_value()) {
    std::vector<deployment::RuntimeProgramTargetBinding> motion_support;
    const auto &direct_target = DirectControlTarget(*motion_program, DirectControlInventoryTarget(*motion_program, inventory.motion), "execution.trajectory.execute");
    for (const std::string_view capability_id :
         {std::string_view("planning.motion.cartesian_path"),
          std::string_view("planning.motion.joint_goal"),
          std::string_view("planning.motion.pose_goal")}) {
      if (std::any_of(direct_target.capability_bindings.begin(),
                      direct_target.capability_bindings.end(),
                      [&](const auto &capability) {
                        return capability.capability_id.value() == capability_id;
                      })) {
        motion_support.push_back(deployment::resolve_runtime_program_target(
            *motion_program,
            direct_target.target,
            core::CapabilityId(std::string(capability_id)), *input.bundle,
            input.model_map));
      }
    }
    Require(std::any_of(motion_support.begin(), motion_support.end(),
                        [](const auto &support) {
                          return support.capability().capability_id.value() ==
                                 "planning.motion.joint_goal";
                        }),
            "direct-control motion binding has no joint planner");
    auto verified_motion = core::verify_runtime_participant_binding(
        deployment::build_runtime_participant_binding_dto(
            *motion_target,
            ActiveFacts(
                *motion_target,
                std::span<const deployment::RuntimeProgramTargetBinding>(
                    motion_support),
                input.runtime_epoch,
                core::ActiveControlConfigurationId("active.native.arm")),
            std::span<const deployment::RuntimeProgramTargetBinding>(
                motion_support)));
    if (!verified_motion.ok()) {
      Fail("direct-control motion participant binding failed verification: " +
           core::ErrorJson(verified_motion.error()));
    }
    motion = std::move(verified_motion.value());
  }

  std::optional<core::RuntimeParticipantBinding> gripper;
  if (gripper_target.has_value()) {
    auto verified_gripper = core::verify_runtime_participant_binding(
        deployment::build_runtime_participant_binding_dto(
            *gripper_target,
            ActiveFacts(
                *gripper_target,
                std::span<const deployment::RuntimeProgramTargetBinding>{},
                input.runtime_epoch,
                core::ActiveControlConfigurationId(
                    "active.native.gripper"))));
    if (!verified_gripper.ok()) {
      Fail("direct-control gripper participant binding failed verification: " +
           core::ErrorJson(verified_gripper.error()));
    }
    gripper = std::move(verified_gripper.value());
  }
  std::vector<core::RuntimeParticipantBinding> representatives;
  if (motion.has_value()) {
    auto motion_representatives = BuildControlBindingRepresentatives(
        *motion_program, *motion, *input.bundle, input.model_map,
        input.runtime_epoch,
        core::ActiveControlConfigurationId("active.native.arm"));
    representatives.insert(
        representatives.end(),
        std::make_move_iterator(motion_representatives.begin()),
        std::make_move_iterator(motion_representatives.end()));
  }
  if (gripper.has_value()) {
    auto gripper_representatives = BuildControlBindingRepresentatives(
        *gripper_program, *gripper, *input.bundle, input.model_map,
        input.runtime_epoch,
        core::ActiveControlConfigurationId("active.native.gripper"));
    representatives.insert(
        representatives.end(),
        std::make_move_iterator(gripper_representatives.begin()),
        std::make_move_iterator(gripper_representatives.end()));
  }
  const auto rebase_retained = [&](core::RuntimeParticipantBinding &binding) {
    if (!binding.value().control_path.has_value())
      return;
    const auto &path = *binding.value().control_path;
    const auto retained = std::find_if(
        retained_routes.begin(), retained_routes.end(), [&](const auto &row) {
          return row.active_configuration.control_domain_id ==
                 path.control_domain_id;
        });
    if (retained == retained_routes.end())
      return;
    Require(retained->active_configuration.source_runtime_epoch ==
                path.provider_runtime_epoch,
            "retained native candidate route crosses its provider epoch");
    auto rebound = detail::rebase_runtime_binding_to_predecessor(
        binding, retained->active_configuration);
    if (!rebound.ok())
      Fail("retained native candidate route cannot be rebased: " +
           core::ErrorJson(rebound.error()));
    binding = std::move(rebound.value());
  };
  if (motion.has_value())
    rebase_retained(*motion);
  if (gripper.has_value())
    rebase_retained(*gripper);
  for (auto &representative : representatives)
    rebase_retained(representative);
  std::sort(representatives.begin(), representatives.end(),
            [](const auto &left, const auto &right) {
      return left.value().control_path->control_binding_id <
             right.value().control_path->control_binding_id;
    });
  return {std::move(motion_program), std::move(gripper_program),
          std::move(motion), std::move(gripper),
          std::move(representatives), std::move(status_motion_target),
          std::move(status_gripper_target)};
}

/// OD-471 F1: the cell's static transforms of a candidate (the cell frame →
/// every root component's root at its root pose; a root without a process
/// of its own also its fixed links), then each lane's scene frame → the cell
/// frame at identity, once per frame its components' launch contributions
/// name (Isaac: `universe`). The planning model's source URDFs are read only
/// when a root without a process of its own exists.
[[nodiscard]] std::vector<deployment::CellStaticFrame>
CellStaticFramesOf(const CompositionBuildInput &input) {
  Require(input.runtime_unit_id.has_value() && input.adapter_registry != nullptr,
          "the candidate has no execution host");
  std::optional<deployment::VerifiedRetainedPlanningModel> model;
  auto frames = deployment::cell_static_frames(
      *input.bundle, *input.runtime_unit_id, input.model_map, [&] {
        const deployment::FilesystemVerifiedRetainedPlanningModelSource models(input.package_root);
        model = models.get_verified(deployment::RetainedPlanningModelQuery{
            input.bundle->retained_bundle_id(),
            input.bundle->value().compiled_products.planning_collision_model.product_id});
        Require(model.has_value(), "the candidate's planning model is unavailable");
        return std::span<const deployment::VerifiedRetainedModelSourceUrdf>(
            model->model_source_urdfs());
      });
  const auto &cell_frame = input.model_map.cell_frame().compiled_frame_name;
  const auto configuration = deployment::ros2_control_execution_runtime_contract::
      require_configuration(*input.bundle, *input.runtime_unit_id);
  std::set<std::string> scene_frames;
  for (const auto &profile : configuration.controller_profiles) {
    const auto lane = SelectedComponentLane(profile);
    const auto contribution =
        input.adapter_registry->LaunchContributionOf(lane.row, !profile.joint_names.empty());
    if (contribution.world_parent_frame && scene_frames.insert(*contribution.world_parent_frame).second)
      frames.push_back({*contribution.world_parent_frame, cell_frame, core::PlacementPoseDTO{}});
  }
  return frames;
}

struct StagedRetainedTcpRebind final {
  std::shared_ptr<RetainedRos2ControlRuntimeHandle> handle;
  std::vector<RobotTcp> rows;
  std::vector<TcpFrameAssociation> associations;
  core::ProgramBindingId direct_binding;
  std::shared_ptr<const RetainedToolContextSource> source;
  std::shared_ptr<RetainedPlannerSceneProjection> scene_projection;
};

[[nodiscard]] std::vector<StagedRetainedTcpRebind>
StageRetainedTcpRebinds(const CompositionBuildInput &input) {
  std::vector<StagedRetainedTcpRebind> result;
  if (std::none_of(input.retained_component_snapshots.begin(),
                   input.retained_component_snapshots.end(), [](const auto &row) {
        return row.second.runtime && row.second.ros2_control_runtime_handle;
      })) return result;
  const deployment::FilesystemVerifiedCatalogArtifactSource catalogs(
      input.program_artifact_root.empty() ? input.package_root : input.program_artifact_root);
  const auto inventory = deployment::compile_direct_control_program_binding_inventory(
      *input.bundle, input.model_map, catalogs);
  const deployment::FilesystemVerifiedRetainedPlanningModelSource models(input.package_root);
  const auto model = models.get_verified(deployment::RetainedPlanningModelQuery{
      input.bundle->retained_bundle_id(),
      input.bundle->value().compiled_products.planning_collision_model.product_id});
  Require(model.has_value(), "retained TCP candidate model is unavailable");
  const auto srdf = model->srdf_bytes();
  const auto documents = deployment::parse_model_documents_for_projection(
      model->urdf_bytes(), srdf.empty() ? std::optional<std::string_view>{}
                                      : std::optional<std::string_view>{srdf});
  Require(input.runtime_unit_id.has_value(), "retained TCP candidate has no runtime unit");
  const auto configuration = deployment::ros2_control_execution_runtime_contract::
      require_configuration(*input.bundle, *input.runtime_unit_id);
  for (const auto &[component, predecessor] : input.retained_component_snapshots) {
    if (!predecessor.runtime || !predecessor.ros2_control_runtime_handle) continue;
    auto selected = input;
    selected.selected_component_id = component;
    const auto physical = ResolveNativePhysicalBindings(selected, inventory, input.retained_routes);
    Require(physical.motion && physical.motion_program, "retained robot TCP binding is unavailable");
    const auto &motion = physical.motion->value();
    const auto *profile = deployment::ros2_control_execution_runtime_contract::
        find_controller_profile(configuration, component);
    Require(profile != nullptr, "retained robot controller profile is unavailable");
    std::shared_ptr<const RetainedToolContextSource> source;
    auto projection = input.planner_scene_projection;
    if (const auto found = input.component_planner_scene_projections.find(component);
        found != input.component_planner_scene_projections.end()) projection = found->second;
    if (predecessor.ros2_control_runtime_handle->HasToolContext()) {
      const std::weak_ptr<RetainedPlannerSceneProjection> weak = projection;
      source = std::make_shared<const RetainedToolContextSource>(
          documents.urdf,
          retained_tool_context_frames(input.bundle->value().cell_graph, input.model_map,
                                       model->model_source_urdfs(), component, motion.command_target_id),
          [weak] { const auto locked = weak.lock();
                   return locked ? locked->logical_snapshot() : nullptr; });
    }
    auto associations = DirectControlTcpAssociations(deployment::direct_control_motion_tcps(
        *physical.motion_program, inventory, *input.bundle, input.model_map));
    result.push_back({predecessor.ros2_control_runtime_handle,
                      DirectControlRobotTcps(*physical.motion_program,
                          DirectControlInventoryTarget(*physical.motion_program, inventory.motion)),
                      std::move(associations),
                      physical.motion_program->program_binding_id(), std::move(source),
                      std::move(projection)});
  }
  return result;
}

[[nodiscard]] std::unique_ptr<Composition>
BuildRetainedProductComposition(CompositionBuildInput input);

/// The planner worker's settings from the host's planner settings.
[[nodiscard]] RoboPlanCandidateComputerConfig
PlannerComputerConfig(const deployment::PlannerSettings &settings) {
  return RoboPlanCandidateComputerConfig{
      .rng_seed = settings.rng_seed,
      // The same step validates the executed curve (kernel config).
      .collision_check_step_rad = settings.collision_check_step_rad,
      .planner_search = settings.search,
      .planner_optimize = settings.optimize,
      .planner_n = settings.n,
      .planner_max_nodes = settings.max_nodes,
      .cartesian_timing = settings.cartesian_timing,
      .motion_timing = settings.motion_timing};
}


[[nodiscard]] std::vector<core::RuntimeParticipantExecutionRegistration>
ResealRetainedCandidateRegistrations(
    const std::vector<core::RuntimeParticipantExecutionRegistration>
        &predecessor_registrations,
    const deployment::RetainedBundle &candidate_bundle,
    const std::filesystem::path &package_root,
    const std::vector<core::RuntimeParticipantBinding> &representatives) {
  const deployment::FilesystemVerifiedRetainedProductArtifactSource artifacts(
      package_root);
  std::vector<core::RuntimeParticipantExecutionRegistration> result;
  result.reserve(representatives.size());
  for (const auto &binding : representatives) {
    const auto &value = binding.value();
    Require(value.control_path.has_value(),
            "retained native candidate binding has no control route");
    const auto old = std::find_if(
        predecessor_registrations.begin(),
        predecessor_registrations.end(),
        [&](const auto &registration) {
          const auto &before = registration.binding.value();
          return before.controllable_component_id ==
                     value.controllable_component_id &&
                 before.command_target_id == value.command_target_id &&
                 before.capability_id == value.capability_id &&
                 before.control_path.has_value() &&
                 before.control_path->control_binding_id ==
                     value.control_path->control_binding_id;
        });
    Require(old != predecessor_registrations.end(),
            "retained native candidate has no predecessor registration");
    auto registration = *old;
    registration.binding = binding;
    if (old->stop_readiness.has_value()) {
      const auto desired = std::find_if(
          candidate_bundle.value().desired_control_configurations.begin(),
          candidate_bundle.value().desired_control_configurations.end(),
          [&](const auto &row) {
            return row.control_domain_id ==
                   value.control_path->control_domain_id;
          });
      Require(desired !=
                  candidate_bundle.value().desired_control_configurations.end(),
              "retained native candidate has no desired controller domain");
      const auto expected =
          deployment::load_verified_controller_lifecycle_expected_domain(
              candidate_bundle, artifacts, *desired,
              value.control_path->provider_runtime_unit_id,
              value.control_path->provider_runtime_epoch);
      auto readiness =
          core::rebind_runtime_participant_stop_readiness_product(
              *old->stop_readiness, old->binding, binding,
              expected.sealed());
      if (!readiness.ok()) {
        Fail("retained native Stop readiness cannot be re-sealed: " +
             core::ErrorJson(readiness.error()));
      }
      registration.stop_readiness = std::move(readiness.value());
    }
    // The takeover budgets are cell context: a retained component takes the
    // candidate's (as NativeCellComponentRegistrations seals the cell's).
    const bool trajectory =
        value.capability_id.value() == "execution.trajectory.execute";
    registration.motion_takeover_preparation_budget_s =
        trajectory ? candidate_bundle.value().motion_takeover_preparation_budget_s
                   : std::nullopt;
    registration.motion_takeover_planning_budget_s =
        trajectory ? candidate_bundle.value().motion_takeover_planning_budget_s
                   : std::nullopt;
    result.push_back(std::move(registration));
  }
  Require(result.size() == representatives.size(),
          "retained native candidate registration set is incomplete");
  const auto predecessor_rows = std::count_if(
      predecessor_registrations.begin(),
      predecessor_registrations.end(),
      [&](const auto &registration) {
        return !representatives.empty() &&
               registration.binding.value().controllable_component_id ==
                   representatives.front().value().controllable_component_id;
      });
  Require(static_cast<std::size_t>(predecessor_rows) == result.size(),
          "retained native candidate cannot discard a predecessor registration");
  return result;
}

[[nodiscard]] RetainedSceneFrameCoordinateAuthority
SceneFrameCoordinateAuthority(
    const deployment::RetainedBundle &bundle,
    const core::RuntimeParticipantBinding &binding) {
  const auto required = RetainedSceneFrameCoordinateAuthority::kRequiredPublication;
  const auto &value = binding.value();
  if (value.capability_id.value() != "tool.gripper.command")
    return required;
  Require(value.control_path.has_value(),
          "scene-frame gripper has no exact retained control path");
  const auto &runtime_id = value.control_path->provider_runtime_unit_id;
  const auto &units = bundle.value().cell_graph.runtime_units;
  const auto runtime = std::find_if(units.begin(), units.end(), [&](const auto &row) {
    return row.runtime_unit_id == runtime_id;
  });
  Require(runtime != units.end(),
          "scene-frame gripper has no retained provider runtime");
  if (runtime->runtime_profile_id.value() !=
      deployment::ros2_control_execution_runtime_contract::kRuntimeProfileId)
    return required;
  const auto configuration =
      deployment::ros2_control_execution_runtime_contract::require_component_configuration(
          bundle, runtime_id, value.controllable_component_id);
  return retained_ros2_control_gripper_actuation_kind(configuration, binding) ==
                 core::GripperActuationKind::kPneumatic
             ? RetainedSceneFrameCoordinateAuthority::kUnavailablePneumatic
             : required;
}

[[nodiscard]] RetainedSceneFrameStateSourceInput
SceneFrameSource(const RetainedObservedStateChannel &channel,
                 std::shared_ptr<const core::IObservedStateProvider> provider,
                 const RetainedSceneFrameCoordinateAuthority authority) {
  return {channel.query_context(), channel.source_kind(),
          authority == RetainedSceneFrameCoordinateAuthority::kRequiredPublication
              ? std::move(provider) : nullptr,
          authority};
}

// The frame resolver and geometric-contact input share this exact qualified
// physical source inventory. The numeric alias pins the same channel even
// when its frame authority is deliberately unavailable (pneumatic).
[[nodiscard]] std::vector<host_detail::CellFrameStateSource>
CollectCellFrameStateSources(const Composition &root,
                             const deployment::RetainedBundle &bundle,
                             bool skip_provider_only = false) {
  std::vector<host_detail::CellFrameStateSource> sources;
  const auto include_channel = [&](const auto &channel) {
    if (channel == nullptr)
      return;
    const auto *retained_channel =
        dynamic_cast<const RetainedObservedStateChannel *>(channel.get());
    Require(retained_channel != nullptr,
            "native cell frame source is not route-aware");
    const auto channel_binding = retained_channel->binding();
    const auto &resources = channel_binding.value().resources;
    if (std::none_of(resources.begin(), resources.end(), [](const auto &resource) {
          return resource.source_joint_name.has_value();
        }))
      return;
    Require(std::all_of(resources.begin(), resources.end(), [](const auto &resource) {
              return resource.source_joint_name.has_value();
            }), "native cell frame source mixes local and model coordinates");
    const auto *publication = channel->addressed_publication();
    sources.push_back({SceneFrameSource(*retained_channel,
        std::shared_ptr<const core::IObservedStateProvider>(channel, publication),
        SceneFrameCoordinateAuthority(bundle, channel_binding)),
        std::shared_ptr<const core::ObservedRobotStatePublication>(
            channel, &publication->numeric_publication()),
        channel_binding.value().capability_id.value() == "tool.gripper.command"});
  };
  const auto include_owner = [&](const Composition &view) {
    if (IsAdapterOnlyView(view)) return;  // no observed state channel
    if (skip_provider_only && !view.runtime && !view.gripper_runtime &&
        view.io_provider_drivers)
      return;
    Require(view.component_runtime_identity() != nullptr,
            "native cell frame resolver has no component owner");
    if (view.runtime != nullptr) {
      include_channel(view.runtime->motion_state_channel);
    } else {
      include_channel(view.gripper_runtime->state_channel());
    }
  };
  include_owner(root);
  for (const auto &peer : root.participant_compositions)
    include_owner(*peer);
  return sources;
}


[[nodiscard]] std::unique_ptr<Composition>
BuildRetainedProductComposition(CompositionBuildInput input) {
  Require(input.selected_component_id.has_value() &&
              input.runtime_unit_id.has_value() &&
              input.status_program == nullptr &&
              input.status_program_binding == nullptr &&
              input.bundle != nullptr,
          "retained native component view is not a managed physical target");
  // The view's own snapshot: of a tool with several gripper targets, the
  // selected target's.
  const auto candidates =
      input.retained_component_snapshots.equal_range(*input.selected_component_id);
  auto predecessor = std::find_if(candidates.first, candidates.second, [&](const auto &row) {
    return !row.second.gripper_target.has_value() ||
           !input.selected_gripper_target.has_value() ||
           *row.second.gripper_target == *input.selected_gripper_target;
  });
  Require(predecessor != candidates.second &&
              (std::next(candidates.first) == candidates.second ||
               input.selected_gripper_target.has_value()) &&
              (predecessor->second.runtime != nullptr ||
               predecessor->second.gripper_runtime != nullptr) &&
              predecessor->second.stage != nullptr,
          "retained native component has no pinned predecessor owner");
  Require(input.planner_scene_projection != nullptr ||
              predecessor->second.runtime == nullptr,
          "retained motion controller has no candidate Scene projection");
  if (predecessor->second.gripper_runtime != nullptr) {
    Require(predecessor->second.runtime == nullptr,
            "retained native component has two controller owners");
    const deployment::FilesystemVerifiedCatalogArtifactSource catalog_store(
        input.program_artifact_root.empty() ? input.package_root : input.program_artifact_root);
    const auto inventory =
        deployment::compile_direct_control_program_binding_inventory(
            *input.bundle, input.model_map, catalog_store);
    auto physical = ResolveNativePhysicalBindings(
        input, inventory, input.retained_routes);
    // A Deployment Apply that retains the gripper re-seals its binding into
    // the candidate bundle (new bundle and graph revision); the physical
    // controller must stay the same, as for a retained arm.
    Require(!physical.motion.has_value() && physical.gripper.has_value() &&
                physical.gripper_program != nullptr &&
                retained_bindings_preserve_physical_owner_after_product_reseal(
                    predecessor->second.gripper_runtime->binding(),
                    *physical.gripper),
            "retained gripper changed its physical capability or controller");
    auto candidate_registrations =
        ResealRetainedCandidateRegistrations(
            predecessor->second.gripper_runtime->registrations(),
            *input.bundle, input.package_root, physical.representatives);
    const deployment::FilesystemVerifiedRetainedPlanningModelSource source(
        input.package_root);
    const auto retained_model = source.get_verified(
        deployment::RetainedPlanningModelQuery{
            input.bundle->retained_bundle_id(),
            input.bundle->value().compiled_products.planning_collision_model
                .product_id});
    Require(retained_model.has_value() && input.collision_shared_model != nullptr,
            "retained gripper has no verified candidate model");
    const auto old_channel = std::dynamic_pointer_cast<RetainedObservedStateChannel>(
        predecessor->second.gripper_runtime->state_channel());
    Require(old_channel != nullptr,
            "retained gripper has no observed-state channel");
    // A model-backed gripper projects its observations into a scene of the
    // whole-cell model. When that model changes, its candidate projector is
    // prepared here and replaces the predecessor's under the Apply fence.
    auto gripper_stage = predecessor->second.stage;
    std::shared_ptr<RetainedKinematicStateProjector> candidate_tool_projector;
    if (old_channel->kinematic_projector() != nullptr &&
        predecessor->second.planning_model_product !=
            input.bundle->value().compiled_products.planning_collision_model) {
      auto candidate_stage = std::make_shared<const RetainedPlanningModelStage>(
          RetainedPlanningModelStage::create_verified(
              *retained_model, input.execution_run_root));
      auto candidate_scene = BuildCandidateRetainedModelScene(
          "manyforge_native_gripper_host", *candidate_stage,
          *retained_model, *input.bundle, input.model_map,
          {*physical.gripper}, {old_channel->query_context().freshness_budget_ns});
      const auto limits =
          predecessor->second.gripper_runtime->position_limits();
      const auto &resource = physical.gripper->value().resources.front();
      const auto joint =
          candidate_scene.scene->getJointInfo(resource.compiled_resource_name);
      Require(limits.has_value() && joint.has_value() &&
                  joint->limits.min_position.size() == 1U &&
                  joint->limits.max_position.size() == 1U &&
                  limits->coordinate_kind == resource.coordinate_kind &&
                  limits->lower_position == joint->limits.min_position[0] &&
                  limits->upper_position == joint->limits.max_position[0],
              "candidate cell model changes the retained gripper limits");
      candidate_tool_projector = std::move(candidate_scene.state_projector);
      gripper_stage = std::move(candidate_stage);
    }
    std::vector<RetainedSceneFrameStateSourceInput> state_sources;
    const auto gripper_binding =
        predecessor->second.gripper_runtime->binding();
    const auto &resources = gripper_binding.value().resources;
    if (std::any_of(resources.begin(), resources.end(),
                    [](const auto &resource) {
                      return resource.source_joint_name.has_value();
                    })) {
      state_sources.push_back(SceneFrameSource(*old_channel,
          std::shared_ptr<const core::IObservedStateProvider>(
              old_channel, old_channel->addressed_publication()),
          SceneFrameCoordinateAuthority(*input.bundle, *physical.gripper)));
    }
    // As a freshly built target view: this view provides its own gripper
    // target's state only (a tool may have several gripper targets).
    auto frame_resolver = RetainedSceneFrameResolver::create_verified(
        input.collision_shared_model, *input.bundle, input.model_map,
        *retained_model, *input.runtime_unit_id, input.runtime_epoch,
        std::move(state_sources), input.selected_component_id,
        gripper_binding.value().command_target_id);
    Require(frame_resolver != nullptr,
            "retained gripper has no candidate frame resolver");
    const std::vector<core::ProgramBindingId> direct_binding_ids{
        physical.gripper_program->program_binding_id()};
    auto target_resolver =
        std::make_shared<ProductBackedRuntimeParticipantResolver>(
            input.package_root, input.bundle, input.model_map,
            std::vector<core::RuntimeParticipantBinding>{*physical.gripper},
            direct_binding_ids, input.program_artifact_root);
    RetainedRuntimeParticipantResolverFactory resolver_factory =
        MakeCandidateParticipantResolverFactory(
            [package_root = input.package_root, bundle = input.bundle,
             model_map = input.model_map,
             program_artifact_root = input.program_artifact_root,
             direct_binding_ids](
                std::vector<core::RuntimeParticipantBinding> bindings) {
              return std::make_shared<ProductBackedRuntimeParticipantResolver>(
                  package_root, bundle, model_map, std::move(bindings),
                  direct_binding_ids, program_artifact_root);
            });
    auto composition = std::make_unique<Composition>(
        *input.selected_component_id, std::move(input.bundle), nullptr, nullptr,
        nullptr, std::move(physical.gripper_program), std::nullopt,
        std::move(physical.gripper), std::nullopt,
        CanonicalValue(nullptr), predecessor->second.gripper_descriptor,
        std::move(gripper_stage), nullptr,
        std::move(input.projection_revision),
        input.publication_generation, std::nullopt,
        physical.status_gripper_target);
    composition->gripper_runtime = predecessor->second.gripper_runtime;
    composition->ros2_control_runtime_handle = predecessor->second.ros2_control_runtime_handle;
    composition->measured_joint_state_lane = predecessor->second.measured_joint_state_lane;
    composition->component_adapter = predecessor->second.component_adapter;
    CarryRetainedMembership(*composition, predecessor->second);
    // The retained gripper keeps its controller process, as a retained arm does.
    composition->controller_process = predecessor->second.controller_process;
    composition->controller_request_context = input.controller_request_context;
    composition->candidate_tool_state_projector =
        std::move(candidate_tool_projector);
    composition->target_resolver = std::move(target_resolver);
    composition->candidate_control_representatives =
        std::move(physical.representatives);
    composition->candidate_participant_resolver_factory =
        std::move(resolver_factory);
    composition->candidate_component_registrations =
        std::move(candidate_registrations);
    composition->scene_frame_resolver = std::move(frame_resolver);
    composition->planner_scene_projection =
        std::move(input.planner_scene_projection);
    composition->required_projection_pins = std::move(input.required_projection_pins);
    if (composition->planner_scene_projection != nullptr) {
      composition->scene_authority_proxy =
          std::make_shared<ManagerSceneAuthorityProxy>(
              std::move(input.manager_run_root), composition->planner_scene_projection,
              composition->bundle->value().attached_object_limits);
    }
    return composition;
  }
  const deployment::FilesystemVerifiedCatalogArtifactSource catalog_store(
      input.program_artifact_root.empty() ? input.package_root : input.program_artifact_root);
  const auto inventory =
      deployment::compile_direct_control_program_binding_inventory(
          *input.bundle, input.model_map, catalog_store);
  auto physical = ResolveNativePhysicalBindings(
      input, inventory, input.retained_routes);
  Require(physical.motion.has_value() &&
              physical.status_motion_target.has_value(),
          "retained native controller changed its physical capability set");
  auto candidate_registrations =
      ResealRetainedCandidateRegistrations(
          predecessor->second.runtime->participant_registrations,
          *input.bundle, input.package_root,
          physical.representatives);

  const deployment::FilesystemVerifiedRetainedPlanningModelSource
      planning_source(input.package_root);
  const auto retained_model = planning_source.get_verified(
      deployment::RetainedPlanningModelQuery{
          input.bundle->retained_bundle_id(),
          input.bundle->value().compiled_products.planning_collision_model
              .product_id});
  Require(retained_model.has_value() && input.collision_shared_model != nullptr,
          "retained native view has no verified candidate model");
  // Runtime identity excludes the shared cell planning model (other
  // components, passive models, root poses). The retained worker plans in
  // that whole-cell model, so a changed product stages the candidate model
  // here and replaces the worker's model under the Apply fence.
  // The same holds for every in-process model consumer (scene, state
  // projector, kinematics, validator, collision projector): all of them are
  // prepared here from the candidate model and the candidate bindings that
  // the re-seal installs, and replace the predecessor generation together.
  auto planning_stage = predecessor->second.stage;
  std::optional<RoboPlanWorkerModelDTO> candidate_planner_model;
  std::shared_ptr<const RetainedKinematicModelGeneration>
      candidate_model_generation;
  if (predecessor->second.planning_model_product !=
      input.bundle->value().compiled_products.planning_collision_model) {
    auto candidate_stage = std::make_shared<const RetainedPlanningModelStage>(
        RetainedPlanningModelStage::create_verified(*retained_model,
                                                    input.execution_run_root));
    const auto candidate_srdf = retained_model->srdf_bytes();
    const auto candidate_documents =
        deployment::parse_model_documents_for_projection(
            retained_model->urdf_bytes(),
            candidate_srdf.empty()
                ? std::optional<std::string_view>{}
                : std::optional<std::string_view>{candidate_srdf});
    candidate_planner_model = NativeWorkerBaseModel(
        *candidate_stage,
        RoboPlanJointLimitsFromRetainedModel(candidate_documents.urdf));
    std::vector<core::RuntimeParticipantBinding> projected_bindings{
        physical.motion.value()};
    std::vector<std::int64_t> projected_budgets{
        predecessor->second.runtime->motion_state_channel->query_context()
            .freshness_budget_ns};
    auto candidate_scene = BuildCandidateRetainedModelScene(
        "manyforge_execution_host", *candidate_stage,
        *retained_model, *input.bundle, input.model_map,
        std::move(projected_bindings), std::move(projected_budgets));
    auto mounted_frame_names = retained_motion_planner_frame_names(
        physical.motion.value(), &input.model_map);
    candidate_model_generation = make_retained_motion_model_generation(
        physical.motion.value(), std::move(candidate_scene.scene),
        std::move(candidate_scene.scene_mutex),
        std::move(candidate_scene.state_projector),
        std::move(mounted_frame_names));
    planning_stage = std::move(candidate_stage);
  }
  std::vector<RetainedSceneFrameStateSourceInput> state_sources;
  const auto add_state_source = [&](const auto &channel) {
    if (channel == nullptr)
      return;
    const auto channel_binding = channel->binding();
    const auto &resources = channel_binding.value().resources;
    if (std::none_of(resources.begin(), resources.end(),
                     [](const auto &resource) {
                       return resource.source_joint_name.has_value();
                     }))
      return;
    Require(std::all_of(resources.begin(), resources.end(),
                        [](const auto &resource) {
                          return resource.source_joint_name.has_value();
                        }),
            "retained native state channel mixes model and local resources");
    state_sources.push_back(SceneFrameSource(*channel,
        std::shared_ptr<const core::IObservedStateProvider>(
            channel, channel->addressed_publication()),
        SceneFrameCoordinateAuthority(*input.bundle, channel_binding)));
  };
  add_state_source(predecessor->second.runtime->motion_state_channel);
  auto frame_resolver = RetainedSceneFrameResolver::create_verified(
      input.collision_shared_model, *input.bundle, input.model_map,
      *retained_model, *input.runtime_unit_id, input.runtime_epoch,
      std::move(state_sources), input.selected_component_id);
  Require(frame_resolver != nullptr &&
              frame_resolver->matches_structural_revision(
                  input.bundle->retained_bundle_id(),
                  input.bundle->value().cell_graph.graph_revision),
          "retained native candidate frame resolver has another product");

  std::vector<core::ProgramBindingId> direct_binding_ids{
      physical.motion_program->program_binding_id()};
  std::vector<core::RuntimeParticipantBinding> physical_bindings{
      physical.motion.value()};
  auto target_resolver =
      std::make_shared<ProductBackedRuntimeParticipantResolver>(
          input.package_root, input.bundle, input.model_map,
          std::move(physical_bindings), direct_binding_ids,
          input.program_artifact_root);
  RetainedRuntimeParticipantResolverFactory resolver_factory =
      MakeCandidateParticipantResolverFactory(
          [package_root = input.package_root, bundle = input.bundle,
           model_map = input.model_map,
           program_artifact_root = input.program_artifact_root,
           direct_binding_ids = std::move(direct_binding_ids)](
              std::vector<core::RuntimeParticipantBinding> bindings) {
            return std::make_shared<ProductBackedRuntimeParticipantResolver>(
                package_root, bundle, model_map, std::move(bindings),
                direct_binding_ids, program_artifact_root);
          });
  auto composition = std::make_unique<Composition>(
      *input.selected_component_id, std::move(input.bundle), nullptr, nullptr,
      std::move(physical.motion_program), nullptr,
      std::move(physical.motion.value()), std::nullopt,
      predecessor->second.joint_limits, predecessor->second.motion_descriptor,
      CanonicalValue(nullptr), std::move(planning_stage),
      predecessor->second.runtime, std::move(input.projection_revision),
      input.publication_generation, std::move(*physical.status_motion_target),
      std::nullopt);
  Require(predecessor->second.ros2_control_runtime_handle != nullptr,
          "retained ROS component has no physical handle owner");
  composition->ros2_control_runtime_handle =
      predecessor->second.ros2_control_runtime_handle;
  DeriveResetPositionRuntimeIdentity(*composition);
  composition->measured_joint_state_lane = predecessor->second.measured_joint_state_lane;
  composition->component_adapter = predecessor->second.component_adapter;
  CarryRetainedMembership(*composition, predecessor->second);
  composition->StageRobotTcpReader();
  composition->controller_process = predecessor->second.controller_process;
  composition->controller_request_context = input.controller_request_context;
  composition->candidate_planner_model = std::move(candidate_planner_model);
  composition->candidate_model_generation =
      std::move(candidate_model_generation);
  composition->candidate_planner_settings = deployment::planner_settings(
      deployment::cell_context(*composition->bundle), *input.runtime_unit_id);
  composition->target_resolver = std::move(target_resolver);
  composition->candidate_control_representatives =
      std::move(physical.representatives);
  composition->candidate_component_registrations =
      std::move(candidate_registrations);
  composition->candidate_participant_resolver_factory =
      std::move(resolver_factory);
  composition->candidate_collision_publisher = input.collision_publisher;
  composition->candidate_collision_model = input.collision_shared_model;
  composition->candidate_geometric_contact_scene_cache =
      collision::ManyForgeCollisionEngine::make_shared_scene_cache(
          input.collision_shared_model);
  composition->candidate_runtime_collision_engine =
      std::make_shared<collision::ManyForgeCollisionEngine>(
          input.collision_shared_model,
          collision::ManyForgeCollisionEngine::make_shared_scene_cache(
              input.collision_shared_model));
  const auto validation_cache =
      collision::ManyForgeCollisionEngine::make_shared_scene_cache(
          input.collision_shared_model);
  for (std::size_t index = 0;
       index < predecessor->second.runtime->validation_collision_engines.size();
       ++index) {
    composition->candidate_validation_collision_engines.push_back(
        std::make_shared<collision::ManyForgeCollisionEngine>(
            input.collision_shared_model, validation_cache));
  }
  const auto lookahead_cache =
      collision::ManyForgeCollisionEngine::make_shared_scene_cache(
          input.collision_shared_model);
  for (std::size_t index = 0;
       index < predecessor->second.runtime->lookahead_collision_engines.size();
       ++index) {
    composition->candidate_lookahead_collision_engines.push_back(
        std::make_shared<collision::ManyForgeCollisionEngine>(
            input.collision_shared_model, lookahead_cache));
  }
  composition->scene_frame_resolver = std::move(frame_resolver);
  composition->planner_scene_projection =
      std::move(input.planner_scene_projection);
  composition->required_projection_pins = std::move(input.required_projection_pins);
  composition->scene_authority_proxy =
      std::make_shared<ManagerSceneAuthorityProxy>(
          std::move(input.manager_run_root), composition->planner_scene_projection,
              composition->bundle->value().attached_object_limits);
  return composition;
}


[[nodiscard]] core::ObservedStateSourceKind
RoutePublicationSource(const core::StateAuthorityClass authority) {
  switch (authority) {
  case core::StateAuthorityClass::kMeasured:
    return core::ObservedStateSourceKind::kJointState;
  case core::StateAuthorityClass::kCommanded:
    return core::ObservedStateSourceKind::kCommandedState;
  case core::StateAuthorityClass::kPredicted:
    return core::ObservedStateSourceKind::kPredictedState;
  }
  throw std::invalid_argument("unknown retained state-authority class");
}

/// `open_routes`: inside a component's `enable`, before its adapter runs,
/// publish the route of every control domain it owns, built from
/// the bundle's compiled routes (`desired_control_configurations`) and the
/// cell's installed registrations. No route-selection transaction. Each
/// selected binding gets its sealed Stop readiness here (installed
/// registrations carry none), and the route goes through the cell's one
/// publication path (the arm runtime, or in a cell without one the grippers'
/// route owner), which also rebinds its motion/measured sources.
template <typename RouteOwner>
[[nodiscard]] core::Result<void> OpenComponentRoutes(
    const deployment::RetainedBundle &bundle, const std::filesystem::path &package_root,
    const core::ActiveBundlePublicationGeneration publication,
    RouteOwner &route_owner, const RetainedCellRuntime &cell,
    const core::ControllableComponentId &component,
    const deployment::SiteFacts &site_facts) {
  using Result = core::Result<void>;
  const auto unavailable = [&] {
    link::ErrorDetailsComponentReferenceT details;
    details.component_id = component.value();
    return Result::Err(core::MakeError("component_route_unavailable", std::move(details)));
  };
  const auto &registrations = cell.participant_registrations();
  for (const auto &desired : bundle.value().desired_control_configurations) {
    std::vector<core::RuntimeParticipantBinding> representatives;
    for (const auto &route : desired.binding_routes) {
      const auto found = std::find_if(registrations.begin(), registrations.end(), [&](const auto &row) {
        const auto &path = row.binding.value().control_path;
        return path && path->control_domain_id == desired.control_domain_id &&
               path->control_binding_id == route.control_binding_id &&
               path->control_binding_revision == route.control_binding_revision;
      });
      if (found != registrations.end()) representatives.push_back(found->binding);
    }
    if (representatives.empty() ||
        representatives.front().value().controllable_component_id != component)
      continue;
    if (representatives.size() != desired.binding_routes.size())
      return unavailable();
    const auto &source = *representatives.front().value().control_path;
    std::vector<core::ActiveControlConfigurationBindingRouteDTO> routes;
    for (const auto &route : desired.binding_routes)
      routes.push_back({route.control_binding_id, route.control_binding_revision, route.control_route_id});
    std::sort(routes.begin(), routes.end(), core::CanonicalActiveControlConfigurationBindingRouteLess);
    std::map<core::ResourceId, core::KinematicResourceSourceProjectionDTO> projections;
    for (const auto &representative : representatives) {
      const auto &value = representative.value();
      const auto &path = *value.control_path;
      for (const auto &resource : value.resources) {
        auto [found, inserted] = projections.try_emplace(
            resource.resource_id,
            core::KinematicResourceSourceProjectionDTO{
                resource.resource_id, {}, path.provider_instance_id,
                path.provider_manifest_id, path.provider_manifest_revision,
                path.state_authority_id, path.state_authority_class,
                RoutePublicationSource(path.state_authority_class)});
        static_cast<void>(inserted);
        found->second.contributing_control_bindings.push_back(
            {path.control_binding_id, path.control_binding_revision});
      }
    }
    core::ActiveControlConfigurationDTO configuration{
        source.active_control_configuration_id, desired.control_domain_id,
        desired.control_domain_revision, std::move(routes), desired.activation_set_id,
        desired.controller_topology_id, desired.topology_revision,
        source.provider_runtime_unit_id, source.provider_runtime_epoch,
        publication.value(), {}, source.active_control_configuration_generation,
        core::ActiveControlConfigurationStateDTO::kReconciled};
    for (auto &[resource, projection] : projections) {
      static_cast<void>(resource);
      std::sort(projection.contributing_control_bindings.begin(),
                projection.contributing_control_bindings.end(), [](const auto &lhs, const auto &rhs) {
                  return std::tie(lhs.control_binding_id, lhs.control_binding_revision) <
                         std::tie(rhs.control_binding_id, rhs.control_binding_revision);
                });
      configuration.kinematic_resource_source_projections.push_back(std::move(projection));
    }
    // One resolved Stop base plan per selected binding, sealed
    // for the component's one lifecycle generation (1, as the host reports
    // in `component_lifecycles`).
    const auto physical = route_owner.ReadCurrentPhysicalParticipants(configuration);
    if (!physical.ok()) return Result::Err(physical.error());
    const core::ComponentLifecycleGeneration lifecycle_generation(1U);
    const deployment::FilesystemVerifiedRetainedProductArtifactSource artifacts(package_root);
    std::vector<RouteReadinessParticipant> participants;
    try {
      const auto expected = deployment::load_verified_controller_lifecycle_expected_domain(
          bundle, artifacts, desired, source.provider_runtime_unit_id,
          source.provider_runtime_epoch);
      for (const auto &binding : physical.value()) {
        auto plan = deployment::resolve_verified_stop_base_plan(bundle, artifacts, expected,
                                                                configuration, binding);
        const auto plan_id = plan.resolved_stop_base_plan_id;
        // The lane's hard-stop completion timeout, the same value the
        // participant's Stop configuration carries (F4).
        const auto &participant_component = binding.value().controllable_component_id;
        const auto spec = deployment::component_spec(bundle, site_facts, participant_component);
        const auto *profile = deployment::ros2_control_execution_runtime_contract::
            find_controller_profile(spec.host_configuration, participant_component);
        const core::Duration hard_stop_completion_timeout_ns =
            profile != nullptr
                ? retained_lane_hard_stop_completion_timeout_ns(SelectedComponentLane(*profile).row)
                : 0;
        auto readiness = deployment::seal_runtime_participant_stop_readiness(
            bundle, std::move(plan), lifecycle_generation, expected, binding,
            hard_stop_completion_timeout_ns);
        if (!readiness.ok()) return Result::Err(readiness.error());
        const auto &path = *binding.value().control_path;
        participants.push_back(
            {binding, std::move(readiness.value()),
             {binding.value().controllable_component_id, lifecycle_generation,
              path.control_binding_id, path.control_binding_revision, plan_id}});
      }
    } catch (const std::exception &exception) {
      link::ErrorDetailsComponentReferenceT details;
      details.component_id = component.value();
      auto refused = core::MakeError("component_route_unavailable", std::move(details));
      core::SetCause(refused, core::CauseOf(exception, refused.code, "execution_host"));
      return Result::Err(std::move(refused));
    }
    const auto published =
        route_owner.PublishAndReadBackRouteConfiguration(configuration, std::move(participants));
    if (!published.ok()) return Result::Err(published.error());
  }
  return Result::Ok();
}

struct MockResetPositionComponent final {
  std::shared_ptr<RetainedExecutionHost> runtime;
  std::shared_ptr<RetainedRos2ControlRuntimeHandle> handle;
  MockResetPositionTarget target;
};

core::ErrorDTO ResetPositionError(const core::ErrorReason reason,
                                 const bool effect_possible = false) {
  link::ErrorDetailsProgramRunT details;
  details.effect_disposition = effect_possible ? "unknown" : "known_no_effect";
  return core::MakeError("program_reset_position_unavailable", reason, std::move(details));
}

// The reset's own exception refusal (effect possible): a ManyForge failure is
// its typed cause, any other exception's text its external_text (C18, C19).
core::ErrorDTO ResetPositionEffectException(const std::exception& error) {
  auto refused = ResetPositionError(core::ErrorReason::reset_position_effect_exception, true);
  if (dynamic_cast<const core::TypedError*>(&error) != nullptr ||
      dynamic_cast<const core::ProblemError*>(&error) != nullptr)
    core::SetCause(refused, core::CauseOf(error, refused.code, "execution_host"));
  else
    core::SetExternalText(refused, error.what());
  return refused;
}

// The one raw source of the stock writer's acknowledgement: the arm's
// prepared measured source, in the target's joint order. It is never
// commanded-state authority and never feeds the frame/model channel.
core::Result<core::RequiredRobotMeasuredStateSource> CaptureMockResetMeasuredSource(
    const MockResetPositionComponent& component) {
  using Result = core::Result<core::RequiredRobotMeasuredStateSource>;
  const auto found = component.runtime->TryReadMotionMeasuredSource();
  const auto& binding = component.runtime->motion_binding.value();
  if (!found || !found->reader ||
      found->descriptor.publication.query_context.resources.size() != component.target.positions.size())
    return Result::Err(
        ResetPositionError(core::ErrorReason::reset_position_raw_source_missing));
  for (std::size_t i = 0; i < binding.resources.size(); ++i)
    if (found->descriptor.publication.query_context.resources[i] != binding.resources[i].resource_id)
      return Result::Err(
          ResetPositionError(core::ErrorReason::reset_position_raw_source_order));
  return Result::Ok(*found);
}

core::Result<core::ObservedStateSnapshotDTO> ReadMockResetMeasuredSource(
    const MockResetPositionComponent& component, const core::RequiredRobotMeasuredStateSource& source) {
  return source.reader->current_state(source.descriptor.publication.query_context,
                                      component.runtime->clock->now());
}

// One arm of `owner` whose reset_position writer is configured (Mock,
// Isaac), or why not.
core::Result<MockResetPositionComponent> CaptureMockResetPositionComponent(
    const Composition& owner) {
  using Result = core::Result<MockResetPositionComponent>;
  const auto unavailable = [](const core::ErrorReason reason) {
    return Result::Err(ResetPositionError(reason));
  };
  if (!owner.bundle || !owner.runtime || !owner.ros2_control_runtime_handle)
    return unavailable(core::ErrorReason::reset_position_arm_owner_missing);
  const auto& runtime = owner.runtime;
  const auto& handle = owner.ros2_control_runtime_handle;
  const auto target = handle->mock_reset_position_target();
  if (auto refused = ResetPositionTargetRefusal(owner, target, handle->controller_joint_names()))
    return Result::Err(std::move(*refused));
  const auto& binding = runtime->motion_binding.value();
  if (!binding.control_path || binding.resources.size() != target->positions.size() ||
      !owner.measured_joint_state_lane || !runtime->motion_state_channel ||
      runtime->motion_state_channel->source_kind() != core::ObservedStateSourceKind::kCommandedState)
    return unavailable(core::ErrorReason::reset_position_binding_unsupported);
  for (std::size_t index = 0; index < binding.resources.size(); ++index) {
    if (binding.resources[index].source_joint_name != std::optional(target->joint_names[index]))
      return unavailable(core::ErrorReason::reset_position_joint_order_mismatch);
  }
  return Result::Ok({runtime, handle, *target});
}

// The host's part of one `reset_position` (the write's acknowledgement and
// the commanded-state projection), for the component's action and the
// Program's Reset alike. The acknowledgement is one fresh exact sample of the
// hardware: Mock's loopback state (the measured joint states) or, with a
// `command_echo_topic`, its command output (Isaac). `effect_possible` turns
// true once the first switch may have been sent.
MockResetPositionPhaseCallback MockResetPhase(const MockResetPositionComponent& component,
                                              std::shared_ptr<bool> effect_possible,
                                              const std::stop_token stop_token) {
  using Result = core::Result<void>;
  auto baseline = std::make_shared<std::optional<core::ObservedStateSnapshotDTO>>();
  auto echo_baseline = std::make_shared<std::uint64_t>(0U);
  return [component, effect_possible, stop_token, baseline, echo_baseline](
             const MockResetPositionTransition& next,
             const MockResetPositionStepDeadline deadline) -> Result {
    if (next.phase == MockResetPositionPhase::kContaining) return Result::Ok();
    const auto wake = component.handle->mock_reset_observation_wake();
    if (!wake)
      return Result::Err(ResetPositionError(core::ErrorReason::reset_position_observation_missing,
                                            *effect_possible));
    if (next.phase == MockResetPositionPhase::kSwitchingToWriter && !next.switch_acknowledged)
      *effect_possible = true;  // The following switch may be sent.
    const auto in_scope = [] { return Result::Ok(); };
    const auto project = [&]() -> Result {
      const std::vector<double> zero(component.target.positions.size(), 0.0);
      const auto initialized = component.runtime->motion_state_channel->publish_commanded_initialization_and_project(
          component.target.positions, zero, component.runtime->clock->now());
      if (!initialized.applied())
        return Result::Err(ResetPositionError(
            core::ErrorReason::reset_position_command_publication_failed, true));
      return Result::Ok();
    };
    if (next.phase == MockResetPositionPhase::kSettingState && component.target.command_echo_topic) {
      if (!next.target_published) {
        const auto echo = component.handle->reset_command_echo();
        *echo_baseline = echo ? echo->sequence : 0U;
        return Result::Ok();
      }
      const auto published_at = component.runtime->clock->now();
      auto acknowledged = WaitForMockResetObservation(*wake, stop_token, deadline, [&]() -> core::Result<bool> {
        const auto echo = component.handle->reset_command_echo();
        return core::Result<bool>::Ok(echo && ExactResetCommandEcho(*echo, component.target.positions,
                                                                    *echo_baseline, published_at));
      }, in_scope);
      if (!acknowledged.ok()) return acknowledged;
      return project();
    }
    if (next.phase == MockResetPositionPhase::kSettingState) {
      const auto source = CaptureMockResetMeasuredSource(component);
      if (!source.ok()) return Result::Err(source.error());
      if (!next.target_published) {
        auto sample = ReadMockResetMeasuredSource(component, source.value());
        if (!sample.ok()) return Result::Err(sample.error());
        *baseline = std::move(sample.value());
        return Result::Ok();
      }
      if (!*baseline)
        return Result::Err(ResetPositionError(
            core::ErrorReason::reset_position_write_baseline_missing, true));
      const auto published_at = component.runtime->clock->now();
      auto acknowledged = WaitForMockResetObservation(*wake, stop_token, deadline, [&]() -> core::Result<bool> {
        auto sample = ReadMockResetMeasuredSource(component, source.value());
        if (!sample.ok()) return core::Result<bool>::Ok(false);
        return core::Result<bool>::Ok(sample.value().source_epoch == (*baseline)->source_epoch &&
            ExactMockResetMeasuredTarget(sample.value(), component.target.positions,
                (*baseline)->sequence, (*baseline)->source_timestamp_ns, published_at));
      }, in_scope);
      if (!acknowledged.ok()) return acknowledged;
      return project();
    }
    if (next.switch_acknowledged) {
      // A positive response permits association with ordinary CM/action
      // observation. Unknown responses never reach this readback barrier.
      return WaitForMockResetObservation(*wake, stop_token, deadline, [&]() -> core::Result<bool> {
        return core::Result<bool>::Ok(next.phase == MockResetPositionPhase::kSwitchingToWriter
            ? component.handle->mock_reset_writer_active()
            : component.handle->mock_reset_successor_ready());
      }, in_scope);
    }
    return Result::Ok();
  };
}

// Every motion arm of `composition`, each an enabled arm whose controller
// and writer are ready and whose simulation plays; refuses before the
// first effect. `read_sample`: the Reset itself also reads each arm's live
// measured sample; the published capability (F19) does not, since a
// sample's age is no change it is marked for (OD-456).
core::Result<std::vector<MockResetPositionComponent>>
CaptureMockResetPositionComponents(Composition& composition,
                                   const std::vector<core::ComponentState>& states,
                                   const bool read_sample) {
  using Result = core::Result<std::vector<MockResetPositionComponent>>;
  const auto unavailable = [](const core::ErrorReason reason) {
    return Result::Err(ResetPositionError(reason));
  };
  if (!composition.bundle)
    return unavailable(core::ErrorReason::reset_position_deployment_unavailable);
  std::set<core::ControllableComponentId> required;
  for (const auto& binding : composition.bundle->value().cell_graph.control_bindings) {
    if (binding.capability_id == core::CapabilityId("execution.trajectory.execute"))
      required.insert(binding.controllable_component_id);
  }
  if (required.empty())
    return unavailable(core::ErrorReason::reset_position_no_arm);
  const auto owners = IndexNativeComponentCompositions(composition);
  std::vector<MockResetPositionComponent> captured;
  for (const auto& component : required) {
    const auto owner = owners.find(component);
    if (owner == owners.end())
      return unavailable(core::ErrorReason::reset_position_arm_owner_missing);
    auto arm = CaptureMockResetPositionComponent(*owner->second);
    if (!arm.ok()) return Result::Err(arm.error());
    const auto state = std::find_if(states.begin(), states.end(), [&](const auto& row) {
      return row.component_id == component.value();
    });
    // An interrupted reset may have left the trajectory controller off; the
    // handle reruns it only while the arm's Enable stands.
    const bool rerun = arm.value().handle->mock_reset_position_pending();
    if (state == states.end() ||
        (state->lifecycle != core::ComponentLifecycle::kEnabled &&
         !(rerun && state->lifecycle == core::ComponentLifecycle::kPrepared)))
      return unavailable(core::ErrorReason::reset_position_arm_inactive);
    // The write can't take effect while the simulation isn't playing.
    if (state->reason && state->reason->code == "simulation_not_playing")
      return Result::Err(core::MakeError("simulation_not_playing",
                                         core::ErrorReason::simulation_not_playing));
    const auto port = arm.value().handle->current_port();
    if (!port)
      return unavailable(core::ErrorReason::reset_position_controller_unavailable);
    const auto readiness = port->ReadReadiness();
    if (!readiness.hardware_active ||
        (!rerun && (!readiness.controller_active || !readiness.controller_bound ||
                    !arm.value().handle->mock_reset_writer_inactive())))
      return unavailable(core::ErrorReason::reset_position_controller_not_active);
    auto source = CaptureMockResetMeasuredSource(arm.value());
    if (!source.ok()) {
      auto refused = ResetPositionError(core::ErrorReason::reset_position_raw_source_unavailable);
      core::SetCause(refused, source.error());
      return Result::Err(std::move(refused));
    }
    if (read_sample) {
      const auto sample = ReadMockResetMeasuredSource(arm.value(), source.value());
      if (!sample.ok()) {
        auto refused = ResetPositionError(core::ErrorReason::reset_position_raw_source_unavailable);
        core::SetCause(refused, sample.error());
        return Result::Err(std::move(refused));
      }
    }
    captured.push_back(std::move(arm.value()));
  }
  return Result::Ok(std::move(captured));
}

// The reset's admission, under the composition lock: the selected Deployment
// is the request's, the authorization holds, and every arm is ready; it
// captures what the reset moves (each arm's shared handle and runtime).
core::Result<std::vector<MockResetPositionComponent>> AdmitMockResetPosition(
    Composition& composition, const std::vector<core::ComponentState>& states,
    const ProgramResetPositionRequest& request, const core::ApplicationStartId application_start_id) {
  using Result = core::Result<std::vector<MockResetPositionComponent>>;
  if (!composition.bundle || request.application_start_id != application_start_id ||
      request.active_publication_generation != composition.publication_generation ||
      request.retained_bundle_id != composition.bundle->retained_bundle_id() ||
      request.graph_revision != composition.bundle->value().cell_graph.graph_revision ||
      !composition.active_addressed_kernel())
    return Result::Err(
        ResetPositionError(core::ErrorReason::reset_position_deployment_changed));
  auto authorized = composition.active_addressed_kernel()->ValidateProgramResetPositionAuthorization(request.authorization);
  if (!authorized.ok()) {
    auto error = authorized.error();
    // Refused before any effect: known_no_effect, on whichever arm carries it.
    if (auto *details = core::DetailsOf<link::ErrorDetailsProgramRunT>(error))
      details->effect_disposition = "known_no_effect";
    else if (auto *invalid = core::DetailsOf<link::ErrorDetailsInvalidRequestT>(error))
      invalid->effect_disposition = link::ErrorDetailsInvalidRequestEffectDisposition::known_no_effect;
    return Result::Err(std::move(error));
  }
  return CaptureMockResetPositionComponents(composition, states, true);
}

// The reset's effect, with the composition lock released: it uses only the
// captured components.
core::Result<void> RunMockResetPosition(const std::vector<MockResetPositionComponent>& captured,
                                        const std::stop_token stop_token) {
  using Result = core::Result<void>;
  const auto effect_possible = std::make_shared<bool>(false);
  for (const auto& component : captured) {
    const auto switched = component.handle->ResetMockPosition(
        stop_token, MockResetPhase(component, effect_possible, stop_token));
    if (switched.outcome != RetainedRos2ControlSwitchOutcome::kSucceeded) {
      auto error = switched.error.value_or(
          ResetPositionError(core::ErrorReason::reset_position_switch_failed, *effect_possible));
      if (auto *details = core::DetailsOf<link::ErrorDetailsProgramRunT>(error))
        details->effect_disposition = *effect_possible ? "unknown" : "known_no_effect";
      return Result::Err(std::move(error));
    }
  }
  return Result::Ok();
}

/// The arm's latest fresh measured joints in axis order (its prepared
/// measured source, fed by the joint state broadcaster), or none.
[[nodiscard]] std::function<std::optional<std::vector<double>>()>
MeasuredJointsOf(const std::shared_ptr<RetainedExecutionHost> &arm) {
  if (!arm) return {};
  return [weak = std::weak_ptr<RetainedExecutionHost>(arm)]() -> std::optional<std::vector<double>> {
    const auto runtime = weak.lock();
    if (!runtime) return std::nullopt;
    const auto source = runtime->TryReadMotionMeasuredSource();
    if (!source || !source->reader) return std::nullopt;
    const auto state = source->reader->current_state(source->descriptor.publication.query_context,
                                                     runtime->clock->now());
    if (!state.ok() || !state.value().complete) return std::nullopt;
    std::vector<double> joints;
    for (const auto &position : state.value().positions)
      joints.push_back(std::holds_alternative<core::AngularPositionDTO>(position)
                           ? std::get<core::AngularPositionDTO>(position).value_rad
                           : std::get<core::LinearPositionDTO>(position).value_m);
    return joints;
  };
}

/// The adapter family a component's model lane row names
/// (`adapter`), from the installed registry.
/// The adapter families installed in the ament resource index.
[[nodiscard]] ComponentAdapterRegistry LoadInstalledAdapterRegistry() {
  auto loaded = ComponentAdapterRegistry::LoadInstalled();
  Require(loaded.ok(), loaded.ok() ? std::string{} : core::ErrorJson(loaded.error()));
  return std::move(loaded.value());
}

[[nodiscard]] const ComponentAdapterFamily &ComponentFamily(
    const ComponentAdapterRegistry *registry, const ComponentLane &lane) {
  Require(registry != nullptr, "the host has no adapter registry");
  const auto *family = registry->Find(lane.row.adapter);
  if (family == nullptr) {
    link::ErrorDetailsComponentStreamT details;
    details.adapter_family = lane.row.adapter;
    throw core::TypedError(
        HostProducer(core::MakeError("component_adapter_unknown", std::move(details))));
  }
  return *family;
}

/// The adapters of one ros2_control component, made by its
/// family through the registry around the ros2_control lane adapter. A
/// family's tool-context hook goes on the component's ros2_control
/// connection with the robot's tool context sources (`tool_context_source`);
/// its display joint source drives the arm's display channel.
///
/// An arm member (`profile.owner_component_id`) runs its robot controller's process,
/// so its owner is built here first: with the robot controller's lane
/// row by that row's family (the owner's handle then goes to the arm and the
/// I/O members), or, on a lane where the robot controller model has no row, as the
/// host's passive adapter (the arm then is built owner-less).
/// A file-name-safe form of `text` (controller launch artifact folders).
[[nodiscard]] std::string LaunchPathToken(std::string text) {
  for (auto &character : text)
    if (!((character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
          (character >= '0' && character <= '9') || character == '-' || character == '_' ||
          character == '.'))
      character = '_';
  return text;
}

/// The host handles a component build function is given: the
/// installed adapter families and the host entries their adapters call, the
/// shared clock and ROS context, the run roots, the runtime identity and the
/// bring-up bound. No bundle, model map or package root.
struct ComponentBuildHost final {
  /// The installed adapter families, the host node their
  /// adapters use, and the host entries a family's adapters call: the driver
  /// restart of a component (its controller launch) and the I/O ingress of
  /// the families' I/O updates.
  const ComponentAdapterRegistry *adapter_registry{};
  rclcpp::Node::SharedPtr adapter_node;
  std::shared_ptr<ros2_control_execution::Ros2TransportResources> adapter_owner;
  std::function<core::Result<void>(const std::string &component_id, std::stop_token)>
      restart_driver;
  ComponentIoUpdateSink io_updates;
  ComponentIoAnomalySink io_anomalies;
  ComponentIoAnomalyChanged io_anomaly_changed;
  std::shared_ptr<WallClock> shared_clock;
  ros2_control_execution::Ros2TransportResources::ContextProvider ros_context_provider;
  std::shared_ptr<ros2_control_execution::SignalRecorder> motion_trace;
  std::filesystem::path execution_run_root;
  std::filesystem::path manager_run_root;
  /// Where this composition's arm and robot controller launches write their files (per
  /// bundle and runtime epoch).
  std::filesystem::path launch_artifacts_root;
  std::optional<core::RuntimeUnitId> runtime_unit_id;
  core::RuntimeEpoch runtime_epoch;
  std::string controller_request_context;
  /// LaunchSettleBound: how long a ros2_control launch may take to settle.
  std::chrono::nanoseconds launch_settle_bound{};
  /// A Manager-selected Apply composition starts its ROS backends at install.
  bool defer_ros_start{false};
  /// A generic I/O provider's lifecycle catalog record (its provider
  /// manifest), the installed record the spec's `providers` pin.
  std::function<std::optional<deployment::QualifiedProviderManifest>(
      const core::ProviderManifestId &, const core::ProviderManifestRevision &)>
      provider_manifest;
  std::function<core::Result<std::shared_ptr<void>>(const std::string &)>
      enter_transport_effect;
  std::shared_ptr<RetainedObservationWake> observation_wake;
  /// The host scheduler: the device tick lane of the families' I/O devices
  /// (OD-498 (h)).
  std::shared_ptr<SimpleScheduler> shared_scheduler;
};

/// Everything a component build function (launch, adapters,
/// backend configuration, owner process, I/O, sensors) reads: the component's
/// spec, an arm member's owner's spec (whose fingerprint is in the member's
/// spec) and the host handles. The bundle, model map and package root stay on
/// the participation path (CompositionBuildInput: planning model and scene,
/// Program bindings and TCPs, the runtime participant binding, route open and
/// re-seal), which hands a build function only what it resolved there (a
/// participant binding, a projected initial position, a tool-context source).
struct ComponentBuildInput final {
  deployment::ComponentSpec spec;
  std::optional<deployment::ComponentSpec> owner_spec;
  ComponentBuildHost host;
};

/// The bring-up bound: the sum of the
/// lifecycle command times of the components this composition installs or
/// removes (every component at start-up); one default when it changes none.
[[nodiscard]] std::chrono::nanoseconds LaunchSettleBound(const CompositionBuildInput &input) {
  const auto budgets = deployment::ros2_control_execution_runtime_contract::
      component_composition_budgets_ns(input.bundle->value().cell_graph);
  std::chrono::nanoseconds total{0};
  if (input.managed_component_delta) {
    for (const auto &row : input.managed_component_delta->components) {
      if (row.disposition == deployment::ApplyComponentDisposition::kRetain) continue;
      const auto found = budgets.find(row.controllable_component_id.value());
      total += std::chrono::nanoseconds(
          found == budgets.end() ? deployment::kDefaultLifecycleBudgetNs : found->second);
    }
  } else {
    for (const auto &[id, budget] : budgets) total += std::chrono::nanoseconds(budget);
  }
  return total > std::chrono::nanoseconds::zero()
             ? total
             : std::chrono::nanoseconds(deployment::kDefaultLifecycleBudgetNs);
}

[[nodiscard]] ComponentBuildHost ComponentBuildHostOf(const CompositionBuildInput &input) {
  ComponentBuildHost host{
      input.adapter_registry,
      input.adapter_node,
      input.adapter_owner,
      input.restart_driver,
      input.io_updates,
      input.io_anomalies,
      input.io_anomaly_changed,
      input.shared_clock,
      input.ros_context_provider,
      input.motion_trace,
      input.execution_run_root,
      input.manager_run_root,
      input.execution_run_root / "controller-launch-artifacts" /
          LaunchPathToken(input.bundle->retained_bundle_id().value()) /
          LaunchPathToken(input.runtime_epoch.value()),
      input.runtime_unit_id,
      input.runtime_epoch,
      input.controller_request_context,
      LaunchSettleBound(input),
      input.managed_component_delta.has_value(),
      {}, {}, input.observation_wake, input.shared_scheduler};
  host.provider_manifest = [manifests = std::make_shared<
                                const deployment::FilesystemVerifiedRetainedProviderManifestSource>(
                                input.package_root),
                            bundle = input.bundle->retained_bundle_id()](
                               const core::ProviderManifestId &id,
                               const core::ProviderManifestRevision &revision) {
    return manifests->get_verified({bundle, id, revision});
  };
  host.enter_transport_effect = input.enter_transport_effect;
  return host;
}

/// The build input of one component of `bundle`: the participation path's
/// one door to the component build functions.
[[nodiscard]] ComponentBuildInput ComponentBuildInputOf(
    const deployment::RetainedBundle &bundle, const deployment::SiteFacts &site_facts,
    ComponentBuildHost host, const core::ControllableComponentId &component) {
  ComponentBuildInput input{deployment::component_spec(bundle, site_facts, component),
                            std::nullopt, std::move(host)};
  if (const auto *profile = deployment::ros2_control_execution_runtime_contract::
          find_controller_profile(input.spec.host_configuration, component);
      profile != nullptr && profile->owner_component_id)
    input.owner_spec = deployment::component_spec(
        bundle, site_facts, core::ControllableComponentId(*profile->owner_component_id));
  return input;
}

[[nodiscard]] ComponentBuildInput ComponentBuildInputOf(
    const CompositionBuildInput &input, const core::ControllableComponentId &component) {
  return ComponentBuildInputOf(*input.bundle, component_manager::SiteFactsOf(input.site_settings),
                               ComponentBuildHostOf(input), component);
}

/// A ros2_control launch: its handle loads the launch's controllers from its
/// start, on the host scheduler's Lifecycle lane, and its exit ends that load
/// at once (OD-488, OD-620). A host built without a scheduler (tests) uses
/// one process-wide lane, never destroyed: a handle's last lease may end on
/// that lane's own thread.
void InstallControllerLaunch(RetainedRos2ControlRuntimeHandle &handle,
                             const std::shared_ptr<ControllerLaunchProcess> &process,
                             const std::chrono::nanoseconds bound,
                             std::shared_ptr<core::IScheduler> scheduler) {
  if (!scheduler) {
    static const auto *const fallback =
        new std::shared_ptr<core::IScheduler>(std::make_shared<SimpleScheduler>());
    scheduler = *fallback;
  }
  handle.InstallControllerLaunch(
      process->controller_load(), process->command().controllers, process->started_at(),
      std::chrono::duration_cast<std::chrono::steady_clock::duration>(bound),
      std::move(scheduler));
  process->watch_exit(handle.ControllerLaunchExitWatch());
}

/// A started (or kept) controller launch its composition has not adopted
/// yet: discarded if the build fails first.
struct DiscardUnadoptedLaunch final {
  void operator()(ControllerLaunchSupervisor::Ensured *launch) const {
    static_cast<void>(host_controller_launch_supervisor().discard_candidate(*launch));
    delete launch;
  }
};
using PendingLaunch = std::unique_ptr<ControllerLaunchSupervisor::Ensured, DiscardUnadoptedLaunch>;

/// The adapters of one ros2_control component and, on an arm member, its
/// owner, for its composition to adopt.
struct Ros2ControlComponentAdapters final {
  std::shared_ptr<core::IComponentAdapter> component_adapter;
  std::optional<std::string> owner_id;
  std::optional<std::string> member_role;
  std::optional<core::CoordinatedComponent> owner_component;
  std::shared_ptr<void> owner_handle;
  const ComponentAdapterFamily *owner_family{};
  std::vector<std::pair<std::string, std::shared_ptr<AdapterTransportConsumer>>>
      transport_consumers;
};

void AdoptRos2ControlComponentAdapters(Composition &composition,
                                       Ros2ControlComponentAdapters adapters) {
  composition.component_adapter = std::move(adapters.component_adapter);
  if (adapters.owner_id) composition.owner_id = std::move(adapters.owner_id);
  if (adapters.member_role) composition.member_role = std::move(adapters.member_role);
  if (adapters.owner_component) composition.owner_component = std::move(adapters.owner_component);
  if (adapters.owner_handle) composition.owner_handle = std::move(adapters.owner_handle);
  if (adapters.owner_family) composition.owner_family = adapters.owner_family;
  composition.adapter_transport_consumers = std::move(adapters.transport_consumers);
}

/// From the component's build input only, on its ros2_control
/// connection (`handle`) and, for an arm, its runtime (display joints,
/// measured joints); an arm member also from its owner's spec.
[[nodiscard]] Ros2ControlComponentAdapters MakeRos2ControlComponentAdapters(
    const ComponentBuildInput &build,
    const std::shared_ptr<RetainedRos2ControlRuntimeHandle> &handle,
    const std::shared_ptr<RetainedExecutionHost> &runtime, const ComponentLane &lane,
    const ComponentAdapterFamily &family, const std::string &address,
    MockResetPositionPhaseCallback reset_phase,
    const std::function<std::shared_ptr<const RetainedToolContextSource>()> &tool_context_source =
        {},
    const std::optional<std::chrono::nanoseconds> goal_result_bound = std::nullopt) {
  const auto &spec = build.spec;
  const auto *owner = build.owner_spec ? &*build.owner_spec : nullptr;
  const auto &input = build.host;
  const auto &component = spec.controllable_component_id;
  Require(input.adapter_node != nullptr,
          "component " + component.value() + " has no adapter node");
  // The compiled lifecycle command time: the deadline of its prepare, enable,
  // disable and recover (an owner's is its own).
  const std::chrono::nanoseconds lifecycle_timeout(spec.lifecycle_command_timeout_ns);
  auto lane_adapter = std::make_shared<Ros2ControlComponentAdapter>(
      handle, lifecycle_timeout, std::move(reset_phase), ComponentStreams(component),
      family.lane != nullptr && family.lane->simulated, goal_result_bound);
  std::function<core::Result<void>(std::stop_token)> restart_driver;
  if (input.restart_driver)
    restart_driver = [restart = input.restart_driver, id = component.value()](
                         const std::stop_token stop) { return restart(id, stop); };
  ComponentAdapterContext context{component,
                                  lane.lane,
                                  lane.row,
                                  lane.value,
                                  "",
                                  nullptr,
                                  controller_runtime_namespace(component.value()),
                                  address,
                                  input.adapter_node,
                                  input.shared_clock,
                                  handle,
                                  std::move(lane_adapter),
                                  MeasuredJointsOf(runtime),
                                  std::move(restart_driver),
                                  input.io_updates,
                                  false,
                                  lifecycle_timeout,
                                  spec.cell_id.value(),
                                  {}, input.adapter_owner, input.shared_scheduler, input.io_anomalies,
                                  input.io_anomaly_changed};
  Ros2ControlComponentAdapters result;
  const auto *profile = deployment::ros2_control_execution_runtime_contract::
      find_controller_profile(spec.host_configuration, component);
  if (owner != nullptr && profile != nullptr && profile->owner_component_id) {
    Require(profile->member_role.has_value() &&
                owner->controllable_component_id.value() == *profile->owner_component_id,
            "member " + component.value() + " has no robot controller row");
    const auto &robot_controllers = owner->host_configuration.robot_controllers;
    const auto robot_controller = std::find_if(robot_controllers.begin(), robot_controllers.end(), [&](const auto &row) {
      return row.controllable_component_id == owner->controllable_component_id;
    });
    Require(robot_controller != robot_controllers.end() && owner->execution_host == spec.execution_host,
            "member " + component.value() + " names an owner that isn't in its runtime unit");
    result.owner_id = *profile->owner_component_id;
    result.member_role = *profile->member_role;
    if (robot_controller->robot_controller_lane_row) {
      const auto owner_lane = ParseComponentLane(*profile->owner_component_id, robot_controller->lane, "",
                                                 *robot_controller->robot_controller_lane_row);
      auto owner_context = context;
      owner_context.component_id = owner->controllable_component_id;
      owner_context.row = owner_lane.row;
      owner_context.lane_row = owner_lane.value;
      owner_context.robot_controller_owner = true;
      owner_context.lifecycle_command_timeout =
          std::chrono::nanoseconds(owner->lifecycle_command_timeout_ns);
      auto made_owner = input.adapter_registry->Make(owner_context);
      if (!made_owner.ok()) throw core::TypedError(HostProducer(made_owner.error()));
      Require(made_owner.value().owner_handle != nullptr,
              "owner " + *profile->owner_component_id + " returned no handle for its members");
      result.owner_component =
          core::CoordinatedComponent{*profile->owner_component_id, made_owner.value().component};
      if (made_owner.value().ros_transport_consumer)
        result.transport_consumers.emplace_back(*profile->owner_component_id,
                                                made_owner.value().ros_transport_consumer);
      result.owner_handle = made_owner.value().owner_handle;
      result.owner_family = &ComponentFamily(input.adapter_registry, owner_lane);
      context.role = *profile->member_role;
      context.owner = result.owner_handle;
    } else {
      result.owner_component = core::CoordinatedComponent{
          *profile->owner_component_id, std::make_shared<PassiveComponentAdapter>()};
    }
  }
  auto made = input.adapter_registry->Make(context);
  if (!made.ok()) throw core::TypedError(HostProducer(made.error()));
  if (made.value().tool_context) {
    const auto source = tool_context_source ? tool_context_source() : nullptr;
    Require(source != nullptr, "component " + component.value() + " has no tool context to apply");
    handle->InstallToolContext(
        *made.value().tool_context,
        [source](const std::optional<std::string> &tcp_frame) { return source->Compose(tcp_frame); },
        [source](const std::optional<std::string> &, const core::LogicalSceneSnapshotDTO &scene) {
          return source->ComposePayload(scene);
        },
        [source](const std::optional<std::string> &frame,
                 const core::LogicalSceneSnapshotDTO &scene) {
          return source->Compose(frame, scene);
        });
  }
  if (made.value().display_joints)
    handle->InstallDisplayJointSource(*made.value().display_joints, runtime->motion_state_channel);
  result.component_adapter = std::move(made.value().component);
  if (made.value().ros_transport_consumer)
    result.transport_consumers.emplace_back(component.value(),
                                            std::move(made.value().ros_transport_consumer));
  return result;
}

/// The adapter of a real-lane model-form I/O device (its signals are
/// `component_adapter` rows): a robot controller's member is made by its owner's
/// family with the owner's handle from the composition that built the owner;
/// an owner-less device (OD-327) by the family its rows name (`adapter`).
/// Its row is the model's lane row as its signal rows carry it, plus its
/// declared signals: `{adapter, <lane keys>, inputs: [name], outputs: [name]}`,
/// `indexes: {name: index}` when the signals declare their index, and the
/// device settings of its Deployment row (`send_period_factor`,
/// `anomaly_reactions`; OD-494 (9)) when it has any. The
/// lane keys are the family's (the xArm's `bank`, the bank's `rate_hz`); the
/// host only checks that every signal carries the same ones.
/// From the device's build input only: its device row and its signal rows.
[[nodiscard]] ComponentAdapters MakeIoDeviceAdapter(
    const ComponentBuildInput &build, std::shared_ptr<void> owner_handle,
    const ComponentAdapterFamily *owner_family) {
  const auto &spec = build.spec;
  const auto &input = build.host;
  const auto &id = spec.controllable_component_id.value();
  Require(spec.io_device.has_value(), "I/O component " + id + " has adapter signals but no device row");
  const auto &device = *spec.io_device;
  const bool member = device.owner_component_id.has_value();
  Require(member == device.member_role.has_value() && member == (owner_family != nullptr),
          "I/O component " + id + " names an owner without its role or family");
  Require(!member || owner_handle != nullptr,
          "I/O member " + id + " has no owner built with a lane adapter");
  std::optional<std::map<std::string, CanonicalValue, std::less<>>> lane_keys;
  CanonicalValue::Array inputs;
  CanonicalValue::Array outputs;
  CanonicalValue::Object indexes;
  for (const auto &row : spec.io_signals) {
    if (row.provider.profile != deployment::kComponentAdapterIoProfile) continue;
    const auto &name = row.descriptor.signal_id.name;
    std::map<std::string, CanonicalValue, std::less<>> keys;
    for (const auto &[key, field] : row.provider.adapter_fields) {
      std::optional<CanonicalValue> scalar;
      if (const auto *text = std::get_if<std::string>(&field.value)) scalar = CanonicalValue(*text);
      else if (const auto *number = std::get_if<double>(&field.value)) scalar = CanonicalValue(*number);
      else if (const auto *flag = std::get_if<bool>(&field.value)) scalar = CanonicalValue(*flag);
      Require(scalar.has_value(), "I/O component " + id + " signal " + name +
                                      " has a non-scalar adapter field " + key);
      // The signal's own key; every other key is its lane row's.
      if (key == "index") indexes.emplace_back(name, std::move(*scalar));
      else keys.emplace(key, std::move(*scalar));
    }
    const auto same = [&](const auto &other) {
      return std::equal(keys.begin(), keys.end(), other.begin(), other.end(),
                        [](const auto &left, const auto &right) {
                          return left.first == right.first &&
                                 content_identity::canonical_json(left.second) ==
                                     content_identity::canonical_json(right.second);
                        });
    };
    Require(!lane_keys || same(*lane_keys),
            "I/O component " + id + " signals name no single lane row");
    lane_keys = std::move(keys);
    (row.descriptor.direction == core::IoSignalDirection::kInput ? inputs : outputs)
        .emplace_back(CanonicalValue(name));
  }
  Require(lane_keys.has_value(), "I/O component " + id + " has no signals");
  ComponentLane lane;
  lane.lane = "real";
  if (member) {
    lane.row.adapter = std::string(owner_family->family);
  } else {
    const auto found = lane_keys->find("adapter");
    Require(found != lane_keys->end() && found->second.is_string(),
            "I/O component " + id + " names no adapter family");
    lane.row.adapter = found->second.as_string();
  }
  CanonicalValue::Object value{{"adapter", CanonicalValue(lane.row.adapter)},
                               {"inputs", CanonicalValue(std::move(inputs))},
                               {"outputs", CanonicalValue(std::move(outputs))}};
  for (const auto &[key, field] : *lane_keys) {
    if (key == "adapter") continue;
    lane.row.adapter_keys.emplace(key, LaneScalarText(field));
    value.emplace_back(key, field);
  }
  if (!indexes.empty()) value.emplace_back("indexes", CanonicalValue(std::move(indexes)));
  // The device settings of its Deployment row (OD-494 (9)): its family's
  // keys, checked by the family.
  if (device.device_settings)
    for (const auto &[key, field] : device.device_settings->as_object()) {
      Require(!lane_keys->contains(key),
              "I/O component " + id + " setting " + key + " repeats a lane row key");
      value.emplace_back(key, field);
    }
  lane.value = CanonicalValue(std::move(value));
  ComponentAdapterContext context{device.controllable_component_id,
                                  lane.lane,
                                  lane.row,
                                  lane.value,
                                  member ? *device.member_role : std::string{},
                                  std::move(owner_handle),
                                  controller_runtime_namespace(id),
                                  {},
                                  input.adapter_node,
                                  input.shared_clock,
                                  nullptr,
                                  nullptr,
                                  {},
                                  {},
                                  input.io_updates,
                                  false,
                                  std::chrono::nanoseconds(device.lifecycle_command_timeout_ns),
                                  {},
                                  {}, input.adapter_owner, input.shared_scheduler, input.io_anomalies,
                                  input.io_anomaly_changed};
  Require(input.adapter_registry != nullptr, "the host has no adapter registry");
  auto made = input.adapter_registry->Make(context);
  if (!made.ok()) throw core::TypedError(HostProducer(made.error()));
  return std::move(made.value());
}

/// What a robot controller owner's process installation leaves for its view.
struct RobotControllerOwnerProcess final {
  std::shared_ptr<ControllerLaunchProcess> controller_process;
  ControllerLaunchSupervisor::Ensured prepared_controller_launch;
  std::shared_ptr<RetainedRos2ControlRuntimeHandle> handle;
  std::shared_ptr<core::IComponentAdapter> component_adapter;
  std::shared_ptr<void> owner_handle;
  const ComponentAdapterFamily *owner_family{};
  std::shared_ptr<AdapterTransportConsumer> transport_consumer;
};

/// The owner of a robot controller whose arm is deactivated runs the
/// robot controller's process itself, on the same ros2_control launch path as an arm:
/// the arm's description and the family's launch contribution without the
/// arm (no arm controllers, hardware left inactive, frames off the cell's
/// TF). Its ros2_control connection observes only the process; the owner is
/// made by its family as on an arm's composition (`robot_controller_owner`), with the
/// connection as its lane adapter, and its handle and family serve its I/O
/// members. The view keeps the process, so the owner's driver restart finds
/// it.
/// From the owner's build input only: its robot controller row, address and
/// lifecycle command time.
[[nodiscard]] RobotControllerOwnerProcess MakeRobotControllerOwnerProcess(const ComponentBuildInput &build) {
  const auto &spec = build.spec;
  const auto &input = build.host;
  const auto &id = spec.controllable_component_id.value();
  const auto &robot_controllers = spec.host_configuration.robot_controllers;
  const auto row = std::find_if(robot_controllers.begin(), robot_controllers.end(), [&](const auto &candidate) {
    return candidate.controllable_component_id == spec.controllable_component_id;
  });
  Require(input.adapter_registry != nullptr && input.adapter_node != nullptr &&
              input.shared_clock != nullptr &&
              row != robot_controllers.end() && row->robot_controller_lane_row && row->deactivated_arm,
          "robot controller " + id + " has no process to run");
  const auto &robot_controller = *row;
  const auto &arm = *robot_controller.deactivated_arm;
  const auto owner_lane = ParseComponentLane(id, robot_controller.lane, "", *robot_controller.robot_controller_lane_row);
  const auto arm_lane = ParseComponentLane(id, robot_controller.lane, arm.model_family_id, arm.lane_row);
  std::string address;
  if (robot_controller.device_address_ref) {
    const auto resolved =
        component_manager::ResolveSpecDeviceAddress(spec, *robot_controller.device_address_ref);
    if (!resolved.ok()) throw host_detail::SiteAddressRefusal(resolved.error(), id);
    address = resolved.value();
  }
  LaunchInstance instance;
  instance.artifacts_root = input.launch_artifacts_root;
  instance.controllable_component_id = id;
  instance.model_urdf = arm.description;
  instance.arm_joint_names = arm.joint_names;
  instance.arm_deactivated = true;
  instance.address = address;
  const auto written = write_launch_artifacts(
      arm_lane.row, input.adapter_registry->LaunchContributionOf(arm_lane.row, false), instance);
  const auto ensured = host_controller_launch_supervisor().ensure(
      ros2_control_launch_command(written), written.directory,
      input.controller_request_context.empty()
          ? "Bootstrap robot_controller=" + id + " epoch=" + input.runtime_epoch.value()
          : input.controller_request_context);
  RobotControllerOwnerProcess result;
  result.controller_process = ensured.process;
  result.prepared_controller_launch = ensured;
  core::LogLine(core::LogSeverity::kInfo,
                core::LogText("manyforge controller launch: component=", id,
                              " (arm deactivated) decision=",
                              ensured.decision == ControllerLaunchDecision::kKeep    ? "kept"
                              : ensured.decision == ControllerLaunchDecision::kStart ? "started"
                                                                                     : "restarted",
                              " pid=", ensured.process->pid(),
                              " controller_manager=", ensured.process->controller_manager()));

  auto handle = RetainedRos2ControlRuntimeHandle::Create();
  const auto owner_timeout = handle->SetOwnerShutdownTimeout(spec.lifecycle_command_timeout_ns);
  Require(owner_timeout.ok(), "ROS machine owner shutdown timeout is invalid");
  const auto bound = handle->BindProcessOnly(
      ros2_control_execution::Ros2TransportResources::create(
          "manyforge_ros2_control_execution_backend", written.runtime_namespace, 1U,
          input.ros_context_provider),
      *input.shared_clock,
      RetainedRos2ControlArmController{ensured.process->controller_manager(), "",
                                       written.hardware_component_name},
      input.shared_clock);
  Require(bound.ok(), bound.ok() ? std::string{} : core::ErrorJson(bound.error()));
  handle->InstallControllerProcessFaultSource(
      ControllerLaunchSupervisor::fault_source(ensured.process,
                                               CachedControllerLaunchReadinessSource(handle)),
      [process = ensured.process] {
        return core::Result<std::optional<Ros2ControlProcessExit>>::Ok(
            ControllerLaunchProcessExit(process->ReadCachedFaultState()));
      },
      [process = ensured.process] { return process->output_tail_detail(); });
  const std::chrono::nanoseconds timeout(spec.lifecycle_command_timeout_ns);
  // Its launch starts within the owner's lifecycle command time (the
  // bring-up bound for one component): until then its Prepare awaits the
  // driver's first report instead of restarting it.
  InstallControllerLaunch(*handle, ensured.process, timeout, input.shared_scheduler);
  result.handle = handle;

  std::function<core::Result<void>(std::stop_token)> restart_driver;
  if (input.restart_driver)
    restart_driver = [restart = input.restart_driver, id](const std::stop_token stop) {
      return restart(id, stop);
    };
  ComponentAdapterContext context{spec.controllable_component_id,
                                  owner_lane.lane,
                                  owner_lane.row,
                                  owner_lane.value,
                                  "",
                                  nullptr,
                                  written.runtime_namespace,
                                  address,
                                  input.adapter_node,
                                  input.shared_clock,
                                  handle,
                                  std::make_shared<Ros2ControlComponentAdapter>(handle, timeout),
                                  {},
                                  std::move(restart_driver),
                                  input.io_updates,
                                  true,
                                  timeout,
                                  spec.cell_id.value(),
                                  {}, input.adapter_owner, input.shared_scheduler, input.io_anomalies,
                                  input.io_anomaly_changed};
  auto owner = input.adapter_registry->Make(context);
  if (!owner.ok()) throw core::TypedError(HostProducer(owner.error()));
  Require(owner.value().owner_handle != nullptr,
          "owner " + id + " returned no handle for its members");
  result.component_adapter = owner.value().component;
  result.transport_consumer = std::move(owner.value().ros_transport_consumer);
  result.owner_handle = owner.value().owner_handle;
  result.owner_family = &ComponentFamily(input.adapter_registry, owner_lane);
  return result;
}

void AdoptRobotControllerOwnerProcess(Composition &view, RobotControllerOwnerProcess process,
                              const std::string &request_context) {
  view.controller_process = std::move(process.controller_process);
  view.controller_request_context = request_context;
  view.prepared_controller_launch = std::move(process.prepared_controller_launch);
  view.ros2_control_runtime_handle = std::move(process.handle);
  view.component_adapter = std::move(process.component_adapter);
  if (process.transport_consumer)
    view.adapter_transport_consumers.emplace_back(view.controllable_component_id.value(),
                                                  std::move(process.transport_consumer));
  view.owner_handle = std::move(process.owner_handle);
  view.owner_family = process.owner_family;
}

/// Component process: a component's own `ros2 launch` under the
/// host's supervisor (lane kComponent), started by its adapter family.
/// `stop()` retires it on the caller's thread, once; destroying it only
/// releases it then. Only an unadopted process that never had a stop
/// attempt needs the fallback. A failed stop requires explicit Recover.
class HostComponentProcess final : public IComponentProcess {
 public:
  explicit HostComponentProcess(std::shared_ptr<ControllerLaunchProcess> process)
      : process_(std::move(process)) {}
  ~HostComponentProcess() override {
    if (!stop_attempted_.load()) {
      try {
        static_cast<void>(host_controller_launch_supervisor().retire_exact(process_));
      } catch (const std::exception &error) {
        core::LogLine(core::LogSeverity::kError,
                      core::LogText("manyforge component process stop failed: component=",
                                    process_->command().controllable_component_id,
                                    " error=", error.what()));
      }
    }
  }
  core::Result<void> stop() override {
    if (stopped_.load()) return core::Result<void>::Ok();
    stop_attempted_.store(true);
    // Only the owner retires this occurrence. The supervisor may have
    // already retired it on Apply, so check the same receipt in either case.
    try {
      static_cast<void>(host_controller_launch_supervisor().retire_exact(process_));
      const auto cleanup = process_->cleanup_observation();
      if (cleanup.state == ControllerLaunchCleanupState::kDrained && cleanup.receipt) {
        stopped_.store(true);
        return core::Result<void>::Ok();
      }
    } catch (const std::exception &) {
      // No observed drain. The owner retains the process for explicit Recover.
    }
    return core::Result<void>::Err(core::MakeError("component_process_stop_failed"));
  }
  [[nodiscard]] std::optional<std::string> exited() override { return process_->exited(); }
  [[nodiscard]] std::optional<std::string> unexpected_exit() override {
    return process_->unexpected_exit();
  }
  [[nodiscard]] core::ExternalText output_tail() const override {
    return process_->output_tail_detail();
  }
  void watch_exit(std::weak_ptr<const std::function<void()>> on_exit) override {
    process_->watch_exit(std::move(on_exit));
  }

 private:
  std::shared_ptr<ControllerLaunchProcess> process_;
  std::atomic<bool> stop_attempted_{false};
  std::atomic<bool> stopped_{false};
};

/// The host's component process launcher of one component: its process
/// output and ROS logs go below `artifacts_root`. Throws
/// ControllerLaunchProcessError when the launch can't start.
[[nodiscard]] ComponentProcessLauncher HostComponentProcessLauncher(
    std::string component_id, std::filesystem::path artifacts_root) {
  return [component_id = std::move(component_id), artifacts_root = std::move(artifacts_root)](
             const ComponentProcessCommand &request) -> std::unique_ptr<IComponentProcess> {
    ControllerLaunchCommand command;
    command.controllable_component_id = component_id;
    command.lane = ControllerLaunchLane::kComponent;
    command.argv = {"ros2", "launch", request.package, request.launch_file};
    command.argv.insert(command.argv.end(), request.arguments.begin(), request.arguments.end());
    std::ostringstream identity;
    identity << "component\n" << component_id << '\n';
    for (const auto &argument : command.argv) identity << argument << '\n';
    command.identity = identity.str();
    std::filesystem::create_directories(artifacts_root);
    auto ensured = host_controller_launch_supervisor().ensure(command, artifacts_root,
                                                              "Prepare component=" + component_id);
    core::LogLine(core::LogSeverity::kInfo,
                  core::LogText("manyforge component process launch: component=",
                                component_id, " pid=", ensured.process->pid()));
    return std::make_unique<HostComponentProcess>(std::move(ensured.process));
  };
}

/// The adapter of one sensor (its `sensors` row), from its build input only:
/// made by the family its model's adapter row names, with the row's
/// Deployment settings set over the adapter row (the effective values). A
/// sensor has no lane (`context.lane` empty). The assistant and a simulator
/// (OD-427: its model's lane row, no settings) are made the same way.
[[nodiscard]] ComponentAdapters MakeSensorAdapter(
    const ComponentBuildInput &build, const std::string &cell_frame_id,
    const std::weak_ptr<HostComponentRuntime> &camera_runtime,
    const std::size_t occupancy_map_readers) {
  const auto &spec = build.spec;
  const auto &input = build.host;
  const auto *found = deployment::ros2_control_execution_runtime_contract::find_sensor(
      spec.host_configuration, spec.controllable_component_id);
  const auto &id = spec.controllable_component_id.value();
  Require(found != nullptr, "sensor " + id + " has no sensor row");
  const auto &sensor = *found;
  const auto row = content_identity::parse_canonical_json(sensor.adapter_row);
  const auto settings = content_identity::parse_canonical_json(sensor.settings);
  Require(row.is_object() && settings.is_object(),
          "sensor " + id + " has no object adapter row or settings");
  CanonicalValue::Object merged = row.as_object();
  for (const auto &[key, value] : settings.as_object()) {
    const auto found = std::find_if(merged.begin(), merged.end(),
                                    [&](const auto &member) { return member.first == key; });
    if (found != merged.end())
      found->second = value;
    else
      merged.emplace_back(key, value);
  }
  const auto lane = ParseComponentLane(
      id, "", "", content_identity::canonical_json(CanonicalValue(std::move(merged))));
  ComponentAdapterContext context{sensor.controllable_component_id,
                                  lane.lane,
                                  lane.row,
                                  lane.value,
                                  "",
                                  nullptr,
                                  controller_runtime_namespace(id),
                                  {},
                                  input.adapter_node,
                                  input.shared_clock,
                                  nullptr,
                                  nullptr,
                                  {},
                                  {},
                                  input.io_updates,
                                  false,
                                  std::chrono::nanoseconds(spec.lifecycle_command_timeout_ns),
                                  spec.cell_id.value(),
                                  HostComponentProcessLauncher(
                                      id, input.execution_run_root /
                                              "controller-launch-artifacts" / id),
                                  input.adapter_owner, input.shared_scheduler, input.io_anomalies,
                                  input.io_anomaly_changed, cell_frame_id,
                                  input.manager_run_root.string(),
                                  (input.execution_run_root / "controller-launch-artifacts" / id).string()};
  context.occupancy_map_readers = occupancy_map_readers;
  // A retained perception adapter can outlive a camera replacement. Pin
  // only the current adapter, releasing the membership lock before State.
  context.camera_streams = [camera_runtime, clock = input.shared_clock](const std::string &camera_id) {
    const auto runtime = camera_runtime.lock();
    const auto camera = runtime ? runtime->Adapter(camera_id) : nullptr;
    return camera ? camera->State(clock->now()).streams : std::vector<core::ComponentStream>{};
  };
  Require(input.adapter_registry != nullptr, "the host has no adapter registry");
  auto made = input.adapter_registry->Make(context);
  if (!made.ok()) throw core::TypedError(HostProducer(made.error()));
  return std::move(made.value());
}

/// The composition of one component in the installed cell (the root or a
/// participant), or null. Caller holds `access.mutex`.
[[nodiscard]] Composition *FindComponentComposition(const ExecutionCompositionAccess &access,
                                                    const std::string &component_id) {
  if (access.current == nullptr) return nullptr;
  if (access.current->controllable_component_id.value() == component_id) return access.current;
  for (const auto &peer : access.current->participant_compositions)
    if (peer->controllable_component_id.value() == component_id) return peer.get();
  return nullptr;
}

/// Driver-restart entry: stops the component's controller launch
/// (which runs its driver) and starts it again on the same command; the
/// component's ros2_control connection then reads the new process's exit.
/// An I/O device's own process (no ros2_control connection) is restarted the
/// same way, then awaited by its Apply's step (`restarted_process_ready`),
/// which `stop` interrupts. Runs on the component's action worker; the
/// composition lock only guards the pointer reads and the swap.
[[nodiscard]] core::Result<void> RestartComponentDriver(ExecutionCompositionAccess &access,
                                                        const std::string &component_id,
                                                        const std::stop_token stop) {
  const auto failed = [&](core::ErrorDTO error) {
    return core::Result<void>::Err(std::move(error));
  };
  const auto restart_refused = [&] {
    link::ErrorDetailsComponentActionT details;
    details.component_id = component_id;
    return core::MakeError("component_driver_restart_failed", std::move(details));
  };
  std::shared_ptr<ControllerLaunchProcess> process;
  std::shared_ptr<RetainedRos2ControlRuntimeHandle> handle;
  std::shared_ptr<const IoProviderDriverGroup> drivers;
  std::function<core::Result<void>(const std::shared_ptr<ControllerLaunchProcess> &,
                                   const IoProviderDriverGroup &, std::stop_token)>
      ready;
  {
    std::shared_lock lock(access.mutex);
    const auto *composition = FindComponentComposition(access, component_id);
    if (composition == nullptr || !composition->controller_process ||
        (!composition->ros2_control_runtime_handle &&
         !(composition->io_provider_drivers && composition->restarted_process_ready)))
      return failed(restart_refused());
    process = composition->controller_process;
    handle = composition->ros2_control_runtime_handle;
    drivers = composition->io_provider_drivers;
    ready = composition->restarted_process_ready;
  }
  ControllerLaunchSupervisor::Ensured restarted;
  try {
    restarted = host_controller_launch_supervisor().restart(
        process, "Driver restart component=" + component_id);
  } catch (const core::TypedError &error) {
    auto refused = restart_refused();
    core::SetCause(refused, error.error());
    return failed(std::move(refused));
  } catch (const core::ProblemError &error) {
    // A launch directory problem is the cause; the restart refusal keeps its
    // own code and arm (C18, C24).
    auto refused = restart_refused();
    core::SetCause(refused,
                   error.AsError<link::ErrorDetailsInvalidRequestT>("invalid_request"));
    return failed(std::move(refused));
  } catch (const std::exception &error) {
    auto refused = restart_refused();
    core::SetExternalText(refused, error.what());
    return failed(std::move(refused));
  }
  {
    std::unique_lock lock(access.mutex);
    if (auto *composition = FindComponentComposition(access, component_id);
        composition != nullptr && composition->controller_process == process)
      composition->controller_process = restarted.process;
  }
  // An I/O device: its exit fault stays until its step has awaited the new
  // process; a failed step leaves it (the operator can try again).
  // History names the restart: the Prepare or Recover that asked for it says
  // only its own result.
  const auto driver_restarted = [&] {
    link::ErrorDetailsHostEventT details;
    details.component_id = component_id;
    RecordHostCondition("component_driver:" + component_id,
                    core::MakeError("component_driver_restarted", std::move(details)),
                    core::LogSeverity::kWarning);
  };
  if (!handle) {
    auto made_ready = ready(restarted.process, *drivers, stop);
    if (made_ready.ok()) driver_restarted();
    return made_ready;
  }
  handle->ReplaceControllerProcessFaultSource(
      ControllerLaunchSupervisor::fault_source(restarted.process,
                                               CachedControllerLaunchReadinessSource(handle)),
      [next = restarted.process] {
        return core::Result<std::optional<Ros2ControlProcessExit>>::Ok(
            ControllerLaunchProcessExit(next->ReadCachedFaultState()));
      },
      [next = restarted.process] { return next->output_tail_detail(); });
  // The handle loads the restarted launch's controllers into the restarted
  // occurrence's own controller manager, not the stopped one.
  std::optional<core::ErrorDTO> rebind_refused;
  try {
    handle->ReplaceControllerLaunch(restarted.process->controller_load(),
                                    restarted.process->started_at(),
                                    restarted.process->controller_manager());
  } catch (const core::TypedError &error) {
    // No endpoint of the new manager: its ROS owner closed or faulted, or
    // ROS refused to create one (the cause carries ROS's text).
    rebind_refused.emplace(restart_refused());
    core::SetCause(*rebind_refused, error.error());
  }
  restarted.process->watch_exit(handle->ControllerLaunchExitWatch());
  if (rebind_refused) return failed(std::move(*rebind_refused));
  driver_restarted();
  return core::Result<void>::Ok();
}

/// The installed product's I/O runtime, mirrored for adapter owner callbacks
/// so they never take the composition lock, which Apply holds exclusively.
/// Weak: the runtime's lifetime stays with its product.
using InstalledIoSignalRuntimeSlot = std::atomic<std::weak_ptr<HostIoSignalRuntime>>;

/// Declared right after an exclusive `access.mutex` lock: on leaving that
/// critical section (normally or by a throw) it publishes the then-installed
/// product's I/O runtime, so callbacks see the old runtime until the new
/// product is committed, as under the shared lock before.
struct InstalledIoSignalRuntimePublication final {
  const ExecutionCompositionAccess &access;
  InstalledIoSignalRuntimeSlot &slot;
  ~InstalledIoSignalRuntimePublication() {
    // `access.product()` without its conflict check (a destructor must not
    // throw); the composition's own mutators enforce the exclusivity.
    const ExecutionProduct *product = access.current != nullptr
        ? static_cast<const ExecutionProduct *>(access.current)
        : access.logical_product.get();
    slot.store(product != nullptr ? std::weak_ptr(product->io_signal_runtime)
                                  : std::weak_ptr<HostIoSignalRuntime>());
  }
};

/// I/O update sink: an adapter family's I/O updates enter the
/// installed cell's I/O ingress. Runs on adapter owner threads: lock-free.
void PublishComponentIoUpdates(const InstalledIoSignalRuntimeSlot &slot,
                               const std::string &component_id,
                               const std::vector<core::IoSignalUpdateDTO> &updates,
                               const std::int64_t received_at_ns) {
  if (const auto runtime = slot.load(std::memory_order_acquire).lock())
    runtime->PublishAdapterUpdates(component_id, updates, received_at_ns);
}

/// One arm's launch instance, from its spec only and
/// its resolved address. Its controller profile row carries the compiled
/// description (with the static frames the model URDF lacks: offset frames,
/// custom TCPs, mounted tools, so robot_state_publisher publishes them on
/// /tf_static), the arm joints and the operator Stop decelerations.
[[nodiscard]] LaunchInstance ArmLaunchInstance(
    const deployment::ComponentSpec &spec, const ComponentAdapterFamily &family,
    const std::vector<double> &initial_joint_positions_rad, const std::string &address,
    std::filesystem::path artifacts_root) {
  const auto *profile = deployment::ros2_control_execution_runtime_contract::
      find_controller_profile(spec.host_configuration, spec.controllable_component_id);
  Require(profile != nullptr, "ROS component has no controller profile in its runtime unit");
  LaunchInstance instance;
  instance.artifacts_root = std::move(artifacts_root);
  instance.controllable_component_id = spec.controllable_component_id.value();
  // The instance views the description, which the caller's spec keeps.
  instance.model_urdf = profile->description;
  instance.arm_joint_names = profile->joint_names;
  // Mock and Isaac start at the Deployment's initial pose; a vendor's driver
  // reports its own state and gets no seed.
  if (family.lane != nullptr && family.lane->seeds_initial_pose)
    instance.initial_joint_positions_rad = initial_joint_positions_rad;
  // The Deployment's operator Stop deceleration per arm joint (every lane).
  instance.max_deceleration_on_cancel_rad_s2 = profile->max_deceleration_on_cancel_rad_s2;
  instance.address = address;
  instance.frame_prefix = profile->frame_prefix;
  instance.component_runtime_identity = deployment::component_spec_fingerprint(spec).value();
  return instance;
}

/// An arm's launch choices, from its build input only: its controller
/// profile, its lane row, the family that row names (a lane
/// family, Mock or Isaac, brings its own execution configuration; a vendor
/// driver on the generic Real configuration reports its own state) and its
/// resolved address.
struct ArmLaunchSelection final {
  const deployment::ros2_control_execution_runtime_contract::Configuration::ControllerProfile
      *profile{};
  ComponentLane lane;
  const ComponentAdapterFamily *family{};
  std::string address;
};

[[nodiscard]] ArmLaunchSelection SelectArmLaunch(const ComponentBuildInput &build) {
  const auto &component = build.spec.controllable_component_id;
  ArmLaunchSelection arm;
  arm.profile = deployment::ros2_control_execution_runtime_contract::find_controller_profile(
      build.spec.host_configuration, component);
  Require(arm.profile != nullptr, "ROS component has no controller profile in its runtime unit");
  arm.lane = SelectedComponentLane(*arm.profile);
  arm.family = &ComponentFamily(build.host.adapter_registry, arm.lane);
  if (arm.profile->device_address_ref.has_value()) {
    // The robot's address is a site fact, resolved in its spec.
    const auto address =
        component_manager::ResolveSpecDeviceAddress(build.spec, *arm.profile->device_address_ref);
    if (!address.ok()) throw host_detail::SiteAddressRefusal(address.error(), component.value());
    arm.address = address.value();
  }
  return arm;
}

/// An arm's launch, written per activation and component from
/// its model lane row (`components[].lane` selects the model's
/// `lanes.<lane>`), the lane or vendor adapter's contribution and the
/// instance values, with its evidence record.
[[nodiscard]] ControllerLaunchArtifacts WriteArmLaunch(
    const ComponentBuildInput &build, const ArmLaunchSelection &arm,
    const std::vector<double> &initial_joint_positions_rad) {
  const auto instance = ArmLaunchInstance(build.spec, *arm.family, initial_joint_positions_rad,
                                          arm.address, build.host.launch_artifacts_root);
  auto written = write_launch_artifacts(
      arm.lane.row, build.host.adapter_registry->LaunchContributionOf(arm.lane.row, true),
      instance);
  const auto evidence = controller_launch_artifacts_evidence(written);
  {
    std::ofstream record(written.directory / "controller_launch_artifacts.json",
                         std::ios::binary | std::ios::trunc);
    record << evidence << '\n';
    Require(static_cast<bool>(record), "ROS controller launch evidence could not be written");
  }
  core::LogLine(core::LogSeverity::kInfo, core::LogText("manyforge controller launch artifacts: ", evidence));
  return written;
}

/// An arm's written launch, started (or kept) before its backend binds.
[[nodiscard]] PendingLaunch EnsureArmLaunch(const ComponentBuildInput &build,
                                            const ControllerLaunchArtifacts &written) {
  const auto &host = build.host;
  const auto ensured = host_controller_launch_supervisor().ensure(
      ros2_control_launch_command(written), written.directory,
      host.controller_request_context.empty()
          ? "Bootstrap runtime=" +
                (host.runtime_unit_id ? host.runtime_unit_id->value() : std::string("unmanaged")) +
                " epoch=" + host.runtime_epoch.value()
          : host.controller_request_context);
  PendingLaunch launch(new ControllerLaunchSupervisor::Ensured(ensured));
  core::LogLine(core::LogSeverity::kInfo,
                core::LogText("manyforge controller launch: component=",
                              written.controllable_component_id, " decision=",
                              ensured.decision == ControllerLaunchDecision::kKeep    ? "kept"
                              : ensured.decision == ControllerLaunchDecision::kStart ? "started"
                                                                                     : "restarted",
                              " pid=", ensured.process->pid(),
                              " controller_manager=", ensured.process->controller_manager()));
  return launch;
}

/// An arm's ros2_control execution configuration, from its build input
/// and its participant binding: its lane family's, else the
/// generic Real one, with the operator Stop decelerations its JTC launches
/// with and its own `measured_joints` override (the spec's stream
/// overrides) as the in-motion staleness check.
[[nodiscard]] RetainedRos2ControlBackendConfig ArmBackendConfig(
    const ComponentBuildInput &build, const ArmLaunchSelection &arm,
    const ControllerLaunchArtifacts &written, const core::RuntimeParticipantBinding &motion,
    const ControllerLaunchProcess &launch) {
  const auto &configuration = build.spec.host_configuration;
  const auto &cancel_by_source_joint = arm.profile->max_deceleration_on_cancel_rad_s2;
  auto config =
      arm.family->lane != nullptr
          ? arm.family->lane->arm_backend_config(
                Ros2ControlArmLaneInput{configuration, motion, arm.lane.row, written,
                                        cancel_by_source_joint, build.spec.stream_overrides})
          : make_retained_real_ros2_control_backend_config(configuration, arm.lane.row, written,
                                                           motion, cancel_by_source_joint,
                                                           build.spec.stream_overrides);
  bind_started_controller_manager(config, launch.controller_manager());
  config.ros_context_provider = build.host.ros_context_provider;
  config.arm.adapter.lifecycle_command_timeout_ns = build.spec.lifecycle_command_timeout_ns;
  config.arm.adapter.motion_trace = build.host.motion_trace;
  if (config.gripper) config.gripper->signal_recorder = build.host.motion_trace;
  config.defer_ros_start = build.host.defer_ros_start;
  return config;
}

/// A tool's launch choices, from its build input only: whether it has
/// no output (lane-free: no lane row needed) and otherwise its controller
/// profile, lane row and the family whose tool hook runs its
/// launch, gripper transport and measured lane.
struct ToolLaunchSelection final {
  const deployment::ros2_control_execution_runtime_contract::Configuration::ControllerProfile
      *profile{};
  bool no_output{};
  std::optional<ComponentLane> lane;
  const ComponentAdapterFamily *family{};
};

[[nodiscard]] ToolLaunchSelection SelectToolLaunch(const ComponentBuildInput &build,
                                                   const core::RuntimeParticipantBinding &binding) {
  const auto &value = binding.value();
  const auto &configuration = build.spec.host_configuration;
  ToolLaunchSelection tool;
  tool.profile = deployment::ros2_control_execution_runtime_contract::find_controller_profile(
      configuration, value.controllable_component_id);
  const auto authored = std::find_if(configuration.gripper_target_configurations.begin(),
      configuration.gripper_target_configurations.end(), [&](const auto& row) {
        return row.controllable_component_id == value.controllable_component_id &&
               row.command_target_id == value.command_target_id;
      });
  Require(authored != configuration.gripper_target_configurations.end(),
          "ROS gripper-only component has no exact authored gripper configuration");
  tool.no_output = !deployment::ros2_control_execution_runtime_contract::gripper_target_has_process(
      authored->output_mode == core::GripperOutputMode::kNone, authored->pneumatic_io.has_value());
  Require(!tool.no_output || authored->actuation_kind == "pneumatic",
          "No output requires its strict pneumatic gripper target");
  // A no-output tool is lane-free: it needs no lane row.
  Require(tool.no_output || tool.profile != nullptr,
          "ROS gripper-only component has no lane row in its runtime unit");
  if (!tool.no_output) {
    tool.lane = SelectedComponentLane(*tool.profile);
    tool.family = &ComponentFamily(build.host.adapter_registry, *tool.lane);
    Require(tool.family->lane != nullptr && tool.family->lane->tool != nullptr,
            "ROS gripper-only component's lane runs no tools of its own");
  }
  return tool;
}

/// One gripper target of a tool, as its launch reads it: its participant
/// binding, its launch selection and its projected initial gripper position
/// (seeds simulated hardware).
struct ToolTargetLaunch final {
  const core::RuntimeParticipantBinding *binding{};
  ToolLaunchSelection tool;
  double initial{};
};

/// What a tool's launch leaves for its gripper targets: each target's
/// backend configuration (in target order), the component's started launch
/// (none when lane-free) and its one ros2_control connection.
struct ToolLaunch final {
  std::vector<RetainedRos2ControlBackendConfig> configs;
  PendingLaunch launch;
  std::shared_ptr<RetainedRos2ControlRuntimeHandle> handle;
};

/// From the tool's build input, its gripper targets and the runtime unit
/// that runs it (OD-467 b): one ROS node, one handle and at most one
/// controller launch per tool component, whatever its number of targets.
[[nodiscard]] ToolLaunch LaunchTool(const ComponentBuildInput &build,
                                    const std::vector<ToolTargetLaunch> &targets,
                                    const core::RuntimeUnitId &local) {
  const auto &configuration = build.spec.host_configuration;
  const auto &host = build.host;
  ToolLaunch result;
  result.configs.resize(targets.size());
  std::vector<Ros2ControlToolTarget> commanded;
  const ToolLaunchSelection *selection = nullptr;
  for (std::size_t index = 0; index < targets.size(); ++index) {
    const auto &target = targets[index];
    const auto &binding = *target.binding;
    const auto &value = binding.value();
    const auto &tool = target.tool;
    Require(value.controllable_component_id == build.spec.controllable_component_id &&
                (index == 0U || targets[index - 1U].binding->value().command_target_id <
                                    value.command_target_id),
            "ROS tool launch needs the component's distinct targets in order");
    auto &config = result.configs[index];
    // The component's node, in its namespace: every target is a channel of it.
    config.node_name = "manyforge_ros2_control_execution_backend";
    config.node_namespace = controller_runtime_namespace(value.controllable_component_id.value());
    config.executor_thread_count = 3U;
    if (tool.no_output) {
      ros2_control_execution::Ros2GripperActionConfig action;
      action.group_id = value.model_groups.front().compiled_group_name;
      action.joint_name = value.resources.front().compiled_resource_name;
      action.state_joint_name = *value.resources.front().source_joint_name;
      config.gripper = std::move(action);
      configure_retained_gripper_output_mode(config, configuration, binding);
    } else {
      if (!selection) selection = &tool;
      commanded.push_back({binding, target.initial, config});
    }
  }
  if (selection) {
    // Generate the component's files exactly once, before ensure computes
    // the launch identity. A later target must never overwrite those files.
    const auto &id = build.spec.controllable_component_id.value();
    const auto artifacts_root = host.execution_run_root / "controller-launch-artifacts" / id;
    const auto command = selection->family->lane->tool(
        Ros2ControlToolLaneInput{configuration, commanded, *selection->profile, selection->lane->row,
                                 artifacts_root, result.configs.front().node_namespace});
    result.launch.reset(new ControllerLaunchSupervisor::Ensured(
        host_controller_launch_supervisor().ensure(command, artifacts_root / id,
            host.controller_request_context.empty()
                ? "Bootstrap runtime=" + local.value() + " epoch=" + host.runtime_epoch.value()
                : host.controller_request_context)));
  }
  for (auto &config : result.configs) {
    // A tool's controllers run in its started launch's controller manager.
    if (result.launch) bind_started_controller_manager(config, result.launch->process->controller_manager());
    config.defer_ros_start = host.defer_ros_start;
    config.measured_receiver_clock = host.shared_clock;
    config.ros_context_provider = host.ros_context_provider;
    config.arm.adapter.motion_trace = host.motion_trace;
    if (config.gripper) config.gripper->signal_recorder = host.motion_trace;
  }
  const auto &launch = result.launch;
  auto handle = RetainedRos2ControlRuntimeHandle::Create();
  handle->InstallOwnerFaultWake([wake = host.observation_wake] {
    if (wake) wake->notify();
  });
  if (launch) handle->InstallControllerProcessFaultSource(
      ControllerLaunchSupervisor::fault_source(launch->process, CachedControllerLaunchReadinessSource(handle)),
      [process = launch->process] { return core::Result<std::optional<Ros2ControlProcessExit>>::Ok(
            ControllerLaunchProcessExit(process->ReadCachedFaultState())); },
      [process = launch->process] { return process->output_tail_detail(); });
  // An Isaac tool's launch is its bridge: no controllers to load.
  if (launch && launch->process->command().lane == ControllerLaunchLane::kRos2Control)
    InstallControllerLaunch(*handle, launch->process, host.launch_settle_bound,
                            host.shared_scheduler);
  result.handle = std::move(handle);
  return result;
}

/// A tool whose moving links nobody publishes (no process of its own, so no
/// feedback): those links on TF, by the cell model, at the position of its
/// gripper coordinate, under the names the cell's other consumers look up.
[[nodiscard]] RetainedAssumedToolFrames AssumedToolFrames(
    const CompositionBuildInput &input,
    const deployment::ros2_control_execution_runtime_contract::Configuration &configuration,
    const core::RuntimeParticipantBinding &binding) {
  return [model = input.collision_shared_model,
          joint = binding.value().resources.front().compiled_resource_name,
          published = deployment::published_link_frames(
              input.model_map, configuration.published_frame_prefixes)](const double position) {
    std::vector<RetainedToolLinkFrame> frames;
    for (auto &link :
         collision::ManyForgeCollisionEngine::retained_moved_link_poses(model, joint, position)) {
      const auto parent = published.find(link.parent_frame_name);
      const auto child = published.find(link.frame_name);
      if (parent != published.end() && child != published.end())
        frames.push_back({parent->second, child->second, link.parent_from_frame});
    }
    return frames;
  };
}

/// The views of one gripper-only component (OD-467 b): one view per gripper
/// target (`inputs` each select one; a tool has one per jaw pair), all
/// sharing the component's one ROS node, gripper backend, handle and
/// controller launch. The first view carries the component's lifecycle
/// adapter, launch and measured-source recovery; the further views none.
[[nodiscard]] std::vector<std::unique_ptr<Composition>> BuildGripperOnlyProductCompositions(
    std::vector<std::pair<CompositionBuildInput, NativePhysicalBindingSet>> inputs) {
  Require(!inputs.empty(), "ROS gripper-only component has no gripper target");
  // Each target's exact physical binding, model limits and observed state.
  struct Target final {
    CompositionBuildInput input;
    NativePhysicalBindingSet physical;
    core::RuntimeParticipantBinding binding;
    std::shared_ptr<const RetainedPlanningModelStage> stage;
    std::optional<deployment::VerifiedRetainedPlanningModel> model;
    RetainedGripperPositionLimits limits;
    std::shared_ptr<RetainedObservedStateChannel> channel;
    std::optional<RetainedMeasuredJointStateLane> measured_lane{};
  };
  std::vector<Target> targets;
  std::vector<ToolTargetLaunch> launches;
  targets.reserve(inputs.size());
  launches.reserve(inputs.size());
  for (auto &[input, physical] : inputs) {
    Require(!physical.motion && physical.gripper && physical.gripper_program &&
                physical.status_gripper_target && input.shared_clock && input.shared_scheduler,
            "ROS gripper-only component requires its exact physical target and stable cell time");
    const auto binding = *physical.gripper;
    const auto& value = binding.value();
    Require(value.resources.size() == 1U && value.model_groups.size() == 1U &&
                value.resources.front().source_joint_name && value.control_path,
            "ROS gripper-only component requires one genuine model-backed scalar joint");
    const deployment::FilesystemVerifiedRetainedPlanningModelSource model_source(input.package_root);
    auto model = model_source.get_verified({input.bundle->retained_bundle_id(),
        input.bundle->value().compiled_products.planning_collision_model.product_id});
    Require(model.has_value() && input.collision_shared_model,
            "ROS gripper-only component has no verified cell geometry");
    auto stage = std::make_shared<const RetainedPlanningModelStage>(
        RetainedPlanningModelStage::create_verified(*model, input.execution_run_root));
    auto state_config = retained_ros2_control_gripper_state_config(binding);
    auto projected = BuildCandidateRetainedModelScene("manyforge_ros_gripper_host", *stage,
        *model, *input.bundle, input.model_map, {binding}, {state_config.freshness_budget_ns});
    const auto joint = projected.scene->getJointInfo(value.resources.front().compiled_resource_name);
    Require(joint && joint->limits.min_position.size() == 1U && joint->limits.max_position.size() == 1U,
            "ROS gripper-only component has no exact scalar model limits");
    const RetainedGripperPositionLimits limits{value.resources.front().coordinate_kind,
        joint->limits.min_position[0], joint->limits.max_position[0]};
    auto channel = std::make_shared<RetainedObservedStateChannel>(binding, projected.state_projector,
        std::move(state_config), input.shared_clock, input.observation_wake);
    Require(channel->initialize_from_projection(input.shared_clock->now()).applied(),
            "ROS gripper-only component could not seed its genuine model projection");
    const auto observed = projected.state_projector->current_state(
        value.control_path->control_binding_id, value.control_path->control_binding_revision);
    Require(observed.ok() && observed.value().positions.size() == 1U,
            "ROS gripper-only component has no exact projected initial scalar");
    const auto& position = observed.value().positions.front();
    const double initial = std::holds_alternative<core::AngularPositionDTO>(position)
        ? std::get<core::AngularPositionDTO>(position).value_rad : std::get<core::LinearPositionDTO>(position).value_m;
    targets.push_back({std::move(input), std::move(physical), binding, std::move(stage),
                       std::move(model), limits, std::move(channel)});
    launches.push_back({&targets.back().binding, {}, initial});
  }
  auto &first = targets.front();
  const auto local = first.input.runtime_unit_id.value_or(
      first.binding.value().runtime_unit_epochs.front().runtime_unit_id);
  // The tool is built from its build input; its rows of the host's
  // configuration are its own only.
  const auto component = ComponentBuildInputOf(first.input, first.binding.value().controllable_component_id);
  const auto &configuration = component.spec.host_configuration;
  for (std::size_t index = 0; index < targets.size(); ++index)
    launches[index].tool = SelectToolLaunch(component, targets[index].binding);
  const auto commanded = std::find_if(launches.begin(), launches.end(),
                                      [](const auto &target) { return !target.tool.no_output; });
  auto launched = LaunchTool(component, launches, local);
  auto &handle = launched.handle;
  const auto shutdown_timeout = handle->SetOwnerShutdownTimeout(
      component.spec.lifecycle_command_timeout_ns);
  Require(shutdown_timeout.ok(), "ROS gripper shutdown timeout is invalid");
  std::vector<RetainedRos2ControlGripperTarget> backend_targets;
  backend_targets.reserve(targets.size());
  for (std::size_t index = 0; index < targets.size(); ++index) {
    auto &config = launched.configs[index];
    targets[index].measured_lane = config.arm.measured_joint_state_lane;
    config.gripper_lifecycle_timeout_ns = component.spec.lifecycle_command_timeout_ns;
    backend_targets.push_back(
        {std::move(config), targets[index].binding, targets[index].channel,
         launches[index].tool.no_output
             ? AssumedToolFrames(targets[index].input, configuration, targets[index].binding)
             : RetainedAssumedToolFrames{}});
  }
  auto backends = make_retained_ros2_control_gripper_backends(
      std::move(backend_targets), first.input.shared_clock, *first.input.shared_scheduler, handle);
  std::vector<std::unique_ptr<Composition>> compositions;
  compositions.reserve(targets.size());
  for (std::size_t index = 0; index < targets.size(); ++index) {
    auto &target = targets[index];
    auto &input = target.input;
    auto &physical = target.physical;
    const auto &binding = target.binding;
    const auto &value = binding.value();
    const auto &model = target.model;
    const auto &channel = target.channel;
    const auto &measured_lane = target.measured_lane;
    const bool carries_component = index == 0U;
    RetainedGripperRuntimeInput gripper_input{
        binding, std::move(backends[index]), input.shared_clock, channel, nullptr, {}, true,
        [handle](const auto& rebound, const auto& state, const auto&) {
          return handle->RebindGripperRoute(rebound, state);
        }, input.shared_scheduler, target.limits};
    // Each commanded target stages its own descriptor. A no-output target
    // has no hardware joint in the launch, even when a sibling has one.
    gripper_input.prepare_measured_sources = [handle, clock = input.shared_clock, measured_lane](
        const core::RuntimeParticipantBinding& current, const core::ActiveControlConfigurationDTO& configuration)
        -> core::Result<std::shared_ptr<const RetainedPreparedRobotMeasuredSources>> {
      using Result = core::Result<std::shared_ptr<const RetainedPreparedRobotMeasuredSources>>;
      if (!measured_lane)
        return Result::Ok(std::make_shared<const RetainedPreparedRobotMeasuredSources>(
            RetainedPreparedRobotMeasuredSources{{current.value().controllable_component_id, {}}, [] {}}));
      auto descriptor = make_retained_ros2_control_measured_state_descriptor(current, configuration, *measured_lane);
      if (!descriptor.ok()) return Result::Err(descriptor.error());
      auto staged = handle->StageMeasuredStateSources({descriptor.value()}, clock,
          std::optional<core::RuntimeParticipantBinding>{}, std::optional(current));
      if (!staged.ok()) return Result::Err(staged.error());
      if (!staged.value()) return Result::Ok(nullptr);
      auto publication = std::move(staged.value());
      core::RobotMeasuredStateSourceView sources{current.value().controllable_component_id, {}};
      for (std::size_t index = 0; index < publication->descriptors().size(); ++index)
        sources.sources.push_back({publication->descriptors()[index], publication->readers()[index]});
      const std::weak_ptr<RetainedRos2ControlRuntimeHandle> transport = handle;
      return Result::Ok(std::make_shared<const RetainedPreparedRobotMeasuredSources>(
          RetainedPreparedRobotMeasuredSources{std::move(sources), [publication] { publication->EnablePublication(); }, publication,
            [transport, publication] {
              const auto current = transport.lock();
              return current && current->OwnsPreparedMeasuredSource(publication);
            }, MakeOwnerRebuildBoundaryReader(publication)}));
    };
    gripper_input.control_binding_representatives = physical.representatives;
    auto owner = std::make_shared<RetainedGripperRuntime>(std::move(gripper_input));
    const std::weak_ptr<RetainedGripperRuntime> measured_owner = owner;
    owner->participant_engine()->InstallGripperOwnerRecoverySource(
        [measured_owner, measured_lane = bool(measured_lane)](
            const std::string &recovered, std::uint64_t, std::uint64_t,
            const std::shared_ptr<const void> &transport_owner)
            -> std::optional<core::GripperOwnerRecoveryEvidence> {
          const auto current = measured_owner.lock();
          return current ? current->GripperOwnerRecoveryEvidence(measured_lane, recovered, transport_owner)
                         : std::nullopt;
        });
    // Rebind every target's measured publication with the shared transport.
    handle->InstallMeasuredSourceRecoveryHooks(
        [measured_owner] {
          const auto current = measured_owner.lock();
          return current ? current->SnapshotPreparedMeasuredSources() : nullptr;
        },
        [measured_owner](const auto &expected) {
          const auto current = measured_owner.lock();
          return current && current->MatchesPreparedMeasuredSources(expected);
        });
    if (carries_component) {
      handle->InstallMeasuredSourceCommitHook(
          [measured_owner](const auto &expected, void (*commit)(void *) noexcept, void *context) {
            const auto current = measured_owner.lock();
            return current && current->WithExactPreparedMeasuredSources(expected, commit, context);
          });
    }
    const auto srdf = model->srdf_bytes();
    const auto documents = deployment::parse_model_documents_for_projection(model->urdf_bytes(),
        srdf.empty() ? std::optional<std::string_view>{} : std::optional<std::string_view>{srdf});
    auto descriptor = BuildManualControlGripperDescriptor(binding, target.limits,
        configuration.gripper_target_configurations, input.model_map, documents);
    const auto make_resolver = [package_root = input.package_root, bundle = input.bundle,
        model_map = input.model_map, program_artifact_root = input.program_artifact_root,
        program_id = physical.gripper_program->program_binding_id()](auto bindings) {
      return std::make_shared<ProductBackedRuntimeParticipantResolver>(package_root, bundle,
          model_map, std::move(bindings), std::vector<core::ProgramBindingId>{program_id}, program_artifact_root);
    };
    auto resolver = make_resolver(std::vector<core::RuntimeParticipantBinding>{binding});
    std::vector<RetainedSceneFrameStateSourceInput> frame_sources;
    frame_sources.push_back(SceneFrameSource(*channel,
        std::shared_ptr<const core::IObservedStateProvider>(channel, channel->addressed_publication()),
        SceneFrameCoordinateAuthority(*input.bundle, binding)));
    auto frames = RetainedSceneFrameResolver::create_verified(input.collision_shared_model, *input.bundle,
        input.model_map, *model, local, input.runtime_epoch, std::move(frame_sources),
        input.selected_component_id,
        // This view provides its own gripper target's state only.
        input.selected_component_id.has_value()
            ? std::optional<core::CommandTargetId>(value.command_target_id)
            : std::nullopt);
    auto composition = std::make_unique<Composition>(value.controllable_component_id, input.bundle,
        input.status_program, input.status_program_binding, nullptr, physical.gripper_program,
        std::nullopt, binding, std::nullopt, CanonicalValue(nullptr), std::move(descriptor),
        target.stage, nullptr, input.projection_revision, input.publication_generation, std::nullopt,
        physical.status_gripper_target);
    composition->gripper_runtime = std::move(owner);
    // Every target view shares the component's one transport handle.
    composition->ros2_control_runtime_handle = handle;
    composition->measured_joint_state_lane = measured_lane;
    composition->controller_request_context = input.controller_request_context;
    if (carries_component && launched.launch) {
      composition->controller_process = launched.launch->process;
      composition->prepared_controller_launch = *launched.launch;
      delete launched.launch.release();
    }
    composition->target_resolver = std::move(resolver);
    composition->candidate_participant_resolver_factory =
        MakeCandidateParticipantResolverFactory(make_resolver);
    composition->scene_frame_resolver = std::move(frames);
    // As the retained path: a mounted tool shares the cell's planner projection.
    composition->planner_scene_projection = std::move(input.planner_scene_projection);
    composition->candidate_control_representatives = std::move(physical.representatives);
    composition->required_projection_pins = std::move(input.required_projection_pins);
    // A component has one lifecycle adapter: its first view carries it. A
    // lane-free tool (no output) runs no process; the host's passive adapter
    // makes it a component that can be enabled.
    if (carries_component) {
      if (commanded != launches.end())
        AdoptRos2ControlComponentAdapters(
            *composition, MakeRos2ControlComponentAdapters(
                              component, composition->ros2_control_runtime_handle,
                              composition->runtime, *commanded->tool.lane,
                              *commanded->tool.family, {}, {}));
      else
        composition->component_adapter = std::make_shared<PassiveComponentAdapter>();
    }
    compositions.push_back(std::move(composition));
  }
  return compositions;
}

/// The inputs of one native physical view share one active product.
void RequireNativePhysicalInputs(const CompositionBuildInput &input) {
  if ((input.shared_clock == nullptr) != (input.shared_scheduler == nullptr)) {
    throw std::invalid_argument("execution host clock and scheduler "
                                "capabilities must be supplied together");
  }
  Require(input.bundle != nullptr &&
              input.bundle->value().cell_graph.cell_id == input.cell_id &&
              (!input.runtime_unit_id.has_value() ||
               !input.runtime_unit_id->empty()) &&
              !input.runtime_epoch.empty() &&
              input.model_map.query().retained_bundle_id ==
                  input.bundle->retained_bundle_id() &&
              input.projection_revision.retained_bundle_id ==
                  input.bundle->retained_bundle_id() &&
              input.projection_revision.graph_revision ==
                  input.bundle->value().cell_graph.graph_revision &&
              input.publication_generation.nonzero() &&
              (input.status_program == nullptr) ==
                  (input.status_program_binding == nullptr) &&
              (input.planner_scene_projection == nullptr ||
               !input.manager_run_root.empty()),
          "native physical composition inputs do not share one active "
          "product");
}

/// The views of one gripper-only component with several gripper targets
/// (`inputs` each select one target): one transport for all (OD-467 b).
[[nodiscard]] std::vector<std::unique_ptr<Composition>>
BuildGripperTargetCompositions(std::vector<CompositionBuildInput> inputs) {
  std::vector<std::pair<CompositionBuildInput, NativePhysicalBindingSet>> resolved;
  resolved.reserve(inputs.size());
  for (auto &input : inputs) {
    RequireNativePhysicalInputs(input);
    const deployment::FilesystemVerifiedCatalogArtifactSource catalog_store(
        input.program_artifact_root.empty() ? input.package_root : input.program_artifact_root);
    const auto inventory = deployment::compile_direct_control_program_binding_inventory(
        *input.bundle, input.model_map, catalog_store);
    auto physical = ResolveNativePhysicalBindings(input, inventory);
    resolved.emplace_back(std::move(input), std::move(physical));
  }
  return BuildGripperOnlyProductCompositions(std::move(resolved));
}

[[nodiscard]] std::unique_ptr<Composition>
BuildSingleProductComposition(CompositionBuildInput input) {
  if (input.selected_component_id.has_value() &&
      input.retained_component_snapshots.contains(*input.selected_component_id))
    return BuildRetainedProductComposition(std::move(input));
  RequireNativePhysicalInputs(input);
  const auto &products = input.bundle->value().compiled_products;
  const deployment::FilesystemVerifiedCatalogArtifactSource catalog_store(
      input.program_artifact_root.empty() ? input.package_root : input.program_artifact_root);
  auto direct_control_inventory =
      deployment::compile_direct_control_program_binding_inventory(
          *input.bundle, input.model_map, catalog_store);
  auto physical_bindings =
      ResolveNativePhysicalBindings(input, direct_control_inventory);
  if (!physical_bindings.motion && physical_bindings.gripper) {
    std::vector<std::pair<CompositionBuildInput, NativePhysicalBindingSet>> target;
    target.emplace_back(std::move(input), std::move(physical_bindings));
    return std::move(BuildGripperOnlyProductCompositions(std::move(target)).front());
  }
  Require(physical_bindings.motion.has_value() &&
              physical_bindings.status_motion_target.has_value(),
          "motion-backed native composition has no motion target");
  auto direct_control_binding = std::move(physical_bindings.motion_program);
  auto direct_control_motion_binding = std::move(physical_bindings.motion);
  auto control_binding_representatives =
      std::move(physical_bindings.representatives);
  input.status_motion_target =
      std::move(*physical_bindings.status_motion_target);
  Require(input.runtime_unit_id.has_value(),
          "native execution has no local runtime unit");
  const auto local_runtime_unit_id = input.runtime_unit_id;
  const auto contains_local_runtime = [&](const auto &binding) {
    const auto &runtime_units = binding.value().runtime_unit_epochs;
    return std::find_if(runtime_units.begin(), runtime_units.end(),
                        [&](const auto &runtime_unit) {
                          return runtime_unit.runtime_unit_id ==
                                     *local_runtime_unit_id &&
                                 runtime_unit.runtime_epoch ==
                                     input.runtime_epoch;
                        }) != runtime_units.end();
  };
  Require(contains_local_runtime(direct_control_motion_binding.value()),
          "native execution local runtime is absent from its exact "
          "participant bindings");
  // The component is built from its build input (its spec, and an arm
  // member also its owner's, whose fingerprint is in the member's spec); its
  // rows of the host's configuration are its own only.
  const auto component = ComponentBuildInputOf(
      input, direct_control_motion_binding.value().value().controllable_component_id);
  const auto &retained_runtime_configuration = component.spec.host_configuration;
  // Cell context: a retained component takes later ones at Apply
  // (RefreshRetainedPlannerSettings).
  const auto planner_settings = deployment::planner_settings(
      deployment::cell_context(*input.bundle), *local_runtime_unit_id);
  std::optional<double> deployment_motion_target_limit;
  std::vector<core::ControlBindingDTO> motion_limit_bindings;
  motion_limit_bindings.reserve(direct_control_inventory.motion.size());
  for (const auto &entry : direct_control_inventory.motion) {
    const auto &binding = entry.binding;
    const auto target = deployment::resolve_runtime_program_target(
        *binding,
        DirectControlTarget(*binding, entry.target, "execution.trajectory.execute").target,
        core::CapabilityId("execution.trajectory.execute"), *input.bundle,
        input.model_map);
    Require(target.control_binding().has_value(),
            "motion target has no exact control binding");
    motion_limit_bindings.push_back(*target.control_binding());
  }
  // The spec holds this component's limits only.
  constexpr bool whole_runtime_motion_limits = false;
  std::vector<std::pair<core::ControllableComponentId,
                        core::CommandTargetId>> configured_motion_limits;
  configured_motion_limits.reserve(
      retained_runtime_configuration.motion_target_limits.size());
  std::transform(
      retained_runtime_configuration.motion_target_limits.begin(),
      retained_runtime_configuration.motion_target_limits.end(),
      std::back_inserter(configured_motion_limits), [](const auto &limit) {
        return std::pair{limit.controllable_component_id,
                         limit.command_target_id};
      });
  Require(execution_motion_target_limit_keys_match(
              motion_limit_bindings, configured_motion_limits,
              *local_runtime_unit_id,
              direct_control_motion_binding.value().value().controllable_component_id,
              whole_runtime_motion_limits),
          "execution Deployment must contain exactly one TCP-speed maximum for "
          "every motion-capable target and no unknown target");
  const auto motion_limit =
      std::find_if(retained_runtime_configuration.motion_target_limits.begin(),
                   retained_runtime_configuration.motion_target_limits.end(),
                   [&](const auto &candidate) {
                     return candidate.controllable_component_id ==
                                direct_control_motion_binding.value()
                                    .value()
                                    .controllable_component_id &&
                            candidate.command_target_id ==
                                direct_control_motion_binding.value()
                                    .value()
                                    .command_target_id;
                   });
  Require(motion_limit !=
              retained_runtime_configuration.motion_target_limits.end(),
          "execution Deployment has no limit for the exact motion target");
  deployment_motion_target_limit = motion_limit->maximum_tcp_linear_speed_mps;
  // The spec's initial state is already this component's slice.
  auto selected_initial_joint_positions =
      retained_runtime_configuration.initial_joint_positions_rad;
  const auto selected_resource_count =
      direct_control_motion_binding.value().value().resources.size();
  const auto execution_tick_period_ns = static_cast<core::Duration>(
      std::llround(1'000'000'000.0 /
                   static_cast<double>(
                       retained_runtime_configuration.execution_tick_hz)));
  const auto collision_monitor_period_ns = static_cast<core::Duration>(
      std::llround(retained_runtime_configuration.collision_monitor_period_ms *
                   1'000'000.0));
  Require(execution_tick_period_ns > 0 && collision_monitor_period_ns > 0,
          "native execution retained runtime cadences are invalid");

  const deployment::FilesystemVerifiedRetainedPlanningModelSource
      planning_source(input.package_root);
  auto retained_model =
      planning_source.get_verified(deployment::RetainedPlanningModelQuery{
          input.bundle->retained_bundle_id(),
          products.planning_collision_model.product_id});
  Require(retained_model.has_value(),
          "active retained planning model is absent or invalid");
  const auto retained_srdf = retained_model->srdf_bytes();
  const auto retained_model_documents =
      deployment::parse_model_documents_for_projection(
          retained_model->urdf_bytes(),
          retained_srdf.empty()
              ? std::optional<std::string_view>{}
              : std::optional<std::string_view>{retained_srdf});
  const auto roboplan_joint_limits = RoboPlanJointLimitsFromRetainedModel(
      retained_model_documents.urdf);
  auto stage = RetainedPlanningModelStage::create_verified(
      *retained_model, input.execution_run_root);
  auto scene = make_roboplan_scene(RoboPlanSceneInput{
      "manyforge_execution_host",
      std::string(stage.loader_urdf_bytes()), std::string(stage.srdf_bytes()),
      stage.package_paths(), roboplan_joint_limits});
  auto scene_mutex = std::make_shared<std::mutex>();
  // Each target registers its own channel's budget: the motion channel's
  // (Real: measured_joints; Mock/Isaac: 0) and the commanded gripper's (0),
  // e.g. a Real measured arm beside its no-output pneumatic gripper.
  std::vector<core::RuntimeParticipantBinding> projected_state_bindings{
      direct_control_motion_binding.value()};
  std::vector<std::int64_t> projected_state_budgets{
      retained_ros2_control_motion_state_budget_ns(
          retained_runtime_configuration,
          direct_control_motion_binding.value())};
  auto state_projector = std::make_shared<RetainedKinematicStateProjector>(
      RetainedKinematicStateProjector::create_verified(
          scene, scene_mutex, *input.bundle, input.model_map, *retained_model,
          std::move(projected_state_bindings),
          std::move(projected_state_budgets)));

  auto publisher = std::move(input.collision_publisher);
  auto collision_model = std::move(input.collision_shared_model);
  if (publisher == nullptr) {
    const auto &group =
        direct_control_motion_binding.value().value().model_groups.front();
    // The retained package root is not a scene-mesh root: scene meshes are
    // read only from the separate scene content root by digest.
    collision_model = collision::ManyForgeCollisionEngine::load_shared_model(
        "manyforge_execution_host", stage.loader_urdf_path(),
        stage.srdf_path(), stage.package_paths(), group.compiled_group_name,
        input.scene_content_root_fd);
    auto collision_projector = RetainedCollisionWorldProjector::create_verified(
        collision_model, *input.bundle, input.model_map, *retained_model);
    const auto logical_scene =
        EmptyScene(input.bundle->value().cell_graph.cell_id,
                   input.projection_revision.scene_revision);
    auto publisher_result = RetainedCollisionWorldPublisher::create(
        std::move(collision_projector), "execution-host",
        logical_scene, WallClock{}.now(), [] { return WallClock{}.now(); });
    if (!publisher_result.ok()) {
      Fail("retained collision publication failed: " + core::ErrorJson(publisher_result.error()));
    }
    publisher = std::move(publisher_result.value());
  }
  Require(publisher != nullptr && collision_model != nullptr,
          "native composition has no authoritative collision projection");
  const auto inventory = publisher->current_scene_snapshot_lease_inventory();
  Require(inventory.has_value() &&
              core::SameProjectionIdentity(
                  inventory->projection_binding.projection_revision,
                  input.projection_revision),
          "native collision publisher does not expose the active product "
          "projection");

  auto candidate_binding =
      CandidateBinding(direct_control_motion_binding.value(), input.model_map);
  Require(input.planner_occupancy_map != nullptr, "planner has no occupancy map slot");
  auto candidate_client = std::make_unique<OccupancyMapOfferingClient>(
      std::make_unique<ProcessContainedRoboPlanCandidateClient>(
          NativeWorkerBaseModel(stage, roboplan_joint_limits),
          candidate_binding,
          PlannerComputerConfig(planner_settings),
          ProcessContainedCandidateClientConfig{
              .worker_executable = input.candidate_worker,
              .require_retained_projection = true,
              .scene_content_root_fd = input.scene_content_root_fd,
              .retained_package_root_fd = input.retained_package_root_fd,
              // The planner sees the other components of the cell where
              // they are observed when each request is made.
              .cell_model_state = input.cell_model_state,
              // maximum_occupancy_map_bytes stays at its default: every map
              // above it is refused at its configuration
              // (MakeOccupancyMapHost), so no offer is refused for its size.
              .clock = input.shared_clock}),
      input.planner_occupancy_map);
  Require(candidate_client->requires_retained_projection(),
          "production native planner must consume the exact retained scene "
          "projection");
  auto planner = std::make_unique<RoboPlanPlannerBackend>(
      inventory->projection_binding, candidate_binding,
      std::move(candidate_client));
  std::vector<core::ProgramBindingId> intrinsic_direct_bindings{
      direct_control_binding->program_binding_id()};
  const auto make_participant_resolver =
      [package_root = input.package_root, bundle = input.bundle,
       model_map = input.model_map,
       program_artifact_root = input.program_artifact_root,
       intrinsic_direct_bindings = std::move(intrinsic_direct_bindings)](
          std::vector<core::RuntimeParticipantBinding> physical_bindings) {
        return std::make_shared<ProductBackedRuntimeParticipantResolver>(
            package_root, bundle, model_map, std::move(physical_bindings),
            intrinsic_direct_bindings, program_artifact_root);
      };
  const RetainedRuntimeParticipantResolverFactory participant_resolver_factory =
      MakeCandidateParticipantResolverFactory(make_participant_resolver);
  auto target_resolver =
      make_participant_resolver({direct_control_motion_binding.value()});
  RetainedRuntimeParticipantResolver participant_resolver =
      MakeRetainedRuntimeParticipantResolver(target_resolver);
  const auto reference_collision_model = collision_model;
  const auto reference_runtime_unit_id = *local_runtime_unit_id;
  const auto reference_runtime_epoch = input.runtime_epoch;
  const auto reference_component_id = input.selected_component_id;
  RetainedExecutionHostInput runtime_input{
      direct_control_motion_binding.value(),
      {},
      std::move(input.motion_program_aliases),
      scene,
      scene_mutex,
      state_projector,
      publisher,
      collision_model,
      std::move(planner),
      [&, reference_collision_model, reference_runtime_unit_id,
       reference_runtime_epoch, reference_component_id](const auto &channels) {
        std::vector<RetainedSceneFrameStateSourceInput> state_sources;
        state_sources.reserve(channels.size());
        for (const auto &channel : channels) {
          const auto binding = channel->binding();
          const auto &resources = binding.value().resources;
          const bool has_model_resource = std::any_of(
              resources.begin(), resources.end(), [](const auto &resource) {
                return resource.source_joint_name.has_value();
              });
          if (!has_model_resource) {
            continue;
          }
          Require(std::all_of(resources.begin(), resources.end(),
                              [](const auto &resource) {
                                return resource.source_joint_name.has_value();
                              }),
                  "native scene-frame state channel mixes model and "
                  "component-local resources");
          state_sources.push_back(SceneFrameSource(*channel,
              std::shared_ptr<const core::IObservedStateProvider>(
                  channel, channel->addressed_publication()),
              SceneFrameCoordinateAuthority(*input.bundle, binding)));
        }
        return RetainedSceneFrameResolver::create_verified(
            reference_collision_model, *input.bundle, input.model_map,
            *retained_model, reference_runtime_unit_id, reference_runtime_epoch,
            std::move(state_sources), reference_component_id);
      },
      std::move(participant_resolver),
      participant_resolver_factory,
      {},
      {},
      {},
      {},
      {}};
  runtime_input.planner_model_map = input.model_map;
  runtime_input.control_binding_representatives =
      std::move(control_binding_representatives);
  runtime_input.cell_model_state = input.cell_model_state;
  // The arm's channels and its render-only measured source share one wake.
  runtime_input.observation_wake =
      input.observation_wake != nullptr
          ? std::move(input.observation_wake)
          : std::make_shared<RetainedObservationWake>();
  runtime_input.deployment_maximum_tcp_linear_speed_mps =
      deployment_motion_target_limit;
  // RoboPlan times ordinary moves within the authored jerk limits.
  runtime_input.ordinary_motion_jerk = motion_limit->ordinary_motion_jerk;
  // The Deployment-authored fault Stop profile is the motion
  // target's fault profile, read directly; absent means none.
  runtime_input.fault_stop_profile_from_deployment = true;
  for (const auto &authored :
       retained_runtime_configuration.default_fault_stop_profiles) {
    if (authored.controllable_component_id ==
            runtime_input.motion_binding.value().controllable_component_id &&
        authored.command_target_id ==
            runtime_input.motion_binding.value().command_target_id) {
      runtime_input.deployment_fault_stop_profile = authored.profile;
    }
  }
  if (input.planner_scene_projection != nullptr) {
    runtime_input.planning_scene_synchronizer =
        std::make_shared<ManagerPlanningSceneSynchronizer>(
            input.manager_run_root, input.bundle->retained_bundle_id(),
            input.bundle->value().cell_graph.graph_revision,
            input.publication_generation, publisher);
  }
  // This component's launch, then started (or kept)
  // before the backend binds.
  std::shared_ptr<const RetainedToolContextSource> tool_context_source;
  const auto &motion_value = direct_control_motion_binding.value().value();
  const auto arm = SelectArmLaunch(component);
  const auto &family = *arm.family;
  const auto expected_initial_count = family.lane == nullptr ? 0U : selected_resource_count;
  Require(selected_initial_joint_positions.size() == expected_initial_count,
          "initial-state selection differs from the arm lane and motion binding");
  const auto written = WriteArmLaunch(component, arm, selected_initial_joint_positions);
  if (family.lane == nullptr) {
    // The robot's TCP and payload, which its vendor family's
    // tool-context hook applies at Enable and before each new motion.
    const std::weak_ptr scene_projection{input.planner_scene_projection};
    tool_context_source = std::make_shared<const RetainedToolContextSource>(
        retained_model_documents.urdf,
        retained_tool_context_frames(
            input.bundle->value().cell_graph, input.model_map,
            retained_model->model_source_urdfs(),
            motion_value.controllable_component_id,
            motion_value.command_target_id),
        [scene_projection] {
          const auto projection = scene_projection.lock();
          return projection ? projection->logical_snapshot() : nullptr;
        });
  }
  auto prepared_launch = EnsureArmLaunch(component, written);
  auto controller_process = prepared_launch->process;
  auto ros2_control_runtime_handle =
      RetainedRos2ControlRuntimeHandle::Create();
  ros2_control_runtime_handle->InstallOwnerFaultWake([wake = runtime_input.observation_wake] {
    if (wake) wake->notify();
  });
  // Active TCP: the robot's TCP list and the checkbox (the
  // Deployment's "Send TCP offset to controller"), on every lane; unknown
  // at this start, so the End-effector TCP.
  ros2_control_runtime_handle->InstallActiveTcp(
      motion_value.controllable_component_id,
      DirectControlRobotTcps(*direct_control_binding,
          DirectControlInventoryTarget(*direct_control_binding, direct_control_inventory.motion)),
      DirectControlTcpAssociations(deployment::direct_control_motion_tcps(
          *direct_control_binding, direct_control_inventory, *input.bundle, input.model_map)),
      arm.profile->controller_tcp_offset_sync,
      direct_control_binding->program_binding_id());
  if (input.planner_scene_projection) {
    const std::weak_ptr scene_projection{input.planner_scene_projection};
    ros2_control_runtime_handle->InstallCommittedSceneSource(
        [scene_projection] {
          const auto projection = scene_projection.lock();
          return projection ? projection->logical_snapshot() : nullptr;
        });
  }
  ros2_control_runtime_handle->InstallControllerProcessFaultSource(
      ControllerLaunchSupervisor::fault_source(
          controller_process, CachedControllerLaunchReadinessSource(
                                  ros2_control_runtime_handle)),
      [controller_process] {
        return core::Result<std::optional<Ros2ControlProcessExit>>::Ok(
            ControllerLaunchProcessExit(
                controller_process->ReadCachedFaultState()));
      },
      [controller_process] { return controller_process->output_tail_detail(); });
  InstallControllerLaunch(*ros2_control_runtime_handle, controller_process,
                          component.host.launch_settle_bound, component.host.shared_scheduler);
  auto ros2_control_backend_config =
      ArmBackendConfig(component, arm, written, direct_control_motion_binding.value(),
                       *controller_process);
  // A subordinate runtime retains the exact supplied pair, or creates both.
  const auto measured_receiver_clock = input.shared_clock != nullptr
                                           ? input.shared_clock
                                           : std::make_shared<WallClock>();
  ros2_control_backend_config.measured_receiver_clock = measured_receiver_clock;
  const auto measured_lane =
      ros2_control_backend_config.arm.measured_joint_state_lane;
  // This runtime composes commanded arm state only, so its measured source is
  // also the viewer's render-only measured comparison and wakes that stream.
  runtime_input.prepare_measured_sources =
      [ros2_control_runtime_handle, measured_receiver_clock, measured_lane,
       render_wake = runtime_input.observation_wake](
          const core::RuntimeParticipantBinding &motion,
          const std::vector<core::ActiveControlConfigurationDTO> &configurations)
      -> core::Result<std::shared_ptr<const RetainedPreparedRobotMeasuredSources>> {
    using Result =
        core::Result<std::shared_ptr<const RetainedPreparedRobotMeasuredSources>>;
    if (!measured_lane) {
      // Build-owned absence is unavailable measurement, not an additional
      // commanded-route or configuration Apply admission condition.
      return Result::Ok(nullptr);
    }
    std::vector<core::MeasuredStateSourceDescriptor> descriptors;
    bool source_configuration_absent = false;
    const auto add_binding = [&](const core::RuntimeParticipantBinding &binding)
        -> core::Result<void> {
      const auto &value = binding.value();
      // Component-local resources do not represent model geometry. The
      // independently complete inventory still covers all model-backed rows.
      if (std::all_of(value.resources.begin(), value.resources.end(),
                      [](const auto &row) { return !row.source_joint_name; }))
        return core::Result<void>::Ok();
      if (!value.control_path)
        return core::Result<void>::Err(core::MakeError(
            "measured_source_unavailable", core::ErrorReason::measured_control_path_missing));
      const auto configuration = std::find_if(
          configurations.begin(), configurations.end(), [&](const auto &row) {
            return row.control_domain_id == value.control_path->control_domain_id;
          });
      if (configuration == configurations.end()) {
        // Actual absence is not a foreign/malformed association. The
        // otherwise valid selected route still publishes without qualifying
        // measurement while another required domain is not yet current.
        source_configuration_absent = true;
        return core::Result<void>::Ok();
      }
      auto descriptor = make_retained_ros2_control_measured_state_descriptor(
          binding, *configuration, *measured_lane);
      if (!descriptor.ok()) return core::Result<void>::Err(descriptor.error());
      descriptors.push_back(std::move(descriptor.value()));
      return core::Result<void>::Ok();
    };
    auto added = add_binding(motion);
    if (!added.ok()) return Result::Err(added.error());
    if (source_configuration_absent) return Result::Ok(nullptr);
    auto staged = ros2_control_runtime_handle->StageMeasuredStateSources(
        descriptors, measured_receiver_clock, motion, std::nullopt, render_wake);
    if (!staged.ok()) return Result::Err(staged.error());
    if (!staged.value()) return Result::Ok(nullptr);
    if (staged.value()->descriptors().size() != staged.value()->readers().size())
      return Result::Err(core::MakeError(
          "measured_source_unavailable", core::ErrorReason::measured_prepared_scope_mismatch));
    core::RobotMeasuredStateSourceView sources{motion.value().controllable_component_id, {}};
    for (std::size_t row = 0; row < staged.value()->descriptors().size(); ++row)
      sources.sources.push_back(
          {staged.value()->descriptors()[row], staged.value()->readers()[row]});
    auto publication = std::move(staged.value());
    const std::weak_ptr<RetainedRos2ControlRuntimeHandle> transport = ros2_control_runtime_handle;
    return Result::Ok(std::make_shared<const RetainedPreparedRobotMeasuredSources>(
        RetainedPreparedRobotMeasuredSources{
            std::move(sources),
            [publication] { publication->EnablePublication(); }, publication,
            [transport, publication] {
              const auto current = transport.lock();
              return current && current->OwnsPreparedMeasuredSource(publication);
            }, MakeOwnerRebuildBoundaryReader(publication)}));
  };
  // The lane's bound for a goal's result after its expected end
  // (`hard_stop_completion_timeout_s`): the arm's activity is `unknown` once
  // an open goal's result is that late.
  const std::chrono::nanoseconds goal_result_bound(
      ros2_control_backend_config.participant.stop.hard_stop_completion_timeout_ns);
  runtime_input.motion_state_channel_config =
      retained_ros2_control_motion_state_config(ros2_control_backend_config);
  runtime_input.backend_factory = make_retained_ros2_control_backend_factory(
      std::move(ros2_control_backend_config), ros2_control_runtime_handle);
  auto kernel_config = core::ExecutionKernelConfig{};
  kernel_config.collision_monitor_period_ns = collision_monitor_period_ns;
  const auto milliseconds_to_ns = [](const double value) {
    return static_cast<core::Duration>(std::llround(value * 1'000'000.0));
  };
  if (retained_runtime_configuration.runtime_collision_immediate_query_budget_ms
          .has_value()) {
    kernel_config.runtime_collision_immediate_query_budget_ns =
        milliseconds_to_ns(*retained_runtime_configuration
                                .runtime_collision_immediate_query_budget_ms);
  }
  if (retained_runtime_configuration.runtime_collision_lookahead_query_budget_ms
          .has_value()) {
    kernel_config.runtime_collision_lookahead_query_budget_ns =
        milliseconds_to_ns(*retained_runtime_configuration
                                .runtime_collision_lookahead_query_budget_ms);
  }
  if (retained_runtime_configuration.runtime_collision_lookahead_cycle_budget_ms
          .has_value()) {
    kernel_config.runtime_collision_lookahead_cycle_budget_ns =
        milliseconds_to_ns(*retained_runtime_configuration
                                .runtime_collision_lookahead_cycle_budget_ms);
  }
  if (retained_runtime_configuration.runtime_collision_lookahead_s
          .has_value()) {
    kernel_config.runtime_collision_lookahead_horizon_ns =
        static_cast<core::Duration>(std::llround(
            *retained_runtime_configuration.runtime_collision_lookahead_s *
            1'000'000'000.0));
  }
  if (retained_runtime_configuration.runtime_collision_lookahead_max_samples
          .has_value()) {
    kernel_config.runtime_collision_lookahead_max_samples =
        *retained_runtime_configuration.runtime_collision_lookahead_max_samples;
  }
  if (retained_runtime_configuration.runtime_collision_lookahead_workers
          .has_value()) {
    kernel_config.runtime_collision_lookahead_workers = static_cast<int>(
        *retained_runtime_configuration.runtime_collision_lookahead_workers);
    kernel_config.runtime_collision_lookahead_workers_declared = true;
  }
  if (retained_runtime_configuration.validation_collision_workers.has_value()) {
    kernel_config.validation_collision_workers = static_cast<int>(
        *retained_runtime_configuration.validation_collision_workers);
    kernel_config.validation_collision_workers_declared = true;
  }
  // The Deployment's collision rules, with each collision body resolved to
  // its bodies in this product's collision world.
  auto cell_collision_rules =
      target_resolver->ResolveCellCollisionRules(planner_settings.collision_rules);
  Require(cell_collision_rules.ok(),
          cell_collision_rules.ok() ? std::string{}
                                    : core::ErrorJson(cell_collision_rules.error()));
  kernel_config.collision_rules = std::move(cell_collision_rules.value());
  kernel_config.collision_check_fresh_plans = planner_settings.collision_check_fresh_plans;
  RetainedExecutionHostConfig runtime_config{
      core::CacheConfig{},
      std::move(kernel_config),
      std::move(selected_initial_joint_positions)};
  auto receiver_scheduler = input.shared_scheduler != nullptr
                                ? input.shared_scheduler
                                : std::make_shared<SimpleScheduler>();
  const auto runtime_collision_immediate_query_budget_ns =
      runtime_config.kernel.runtime_collision_immediate_query_budget_ns;
  auto runtime = create_retained_execution_host_participants(
      std::move(runtime_input), std::move(runtime_config),
      measured_receiver_clock, std::move(receiver_scheduler));
  const std::weak_ptr<RetainedExecutionHost> measured_owner = runtime;
  ros2_control_runtime_handle->InstallMeasuredSourceRecoveryHooks(
      [measured_owner] {
        const auto current = measured_owner.lock();
        return current ? current->SnapshotPreparedMeasuredSources() : nullptr;
      },
      [measured_owner](const auto &expected) {
        const auto current = measured_owner.lock();
        return current && current->MatchesPreparedMeasuredSources(expected);
      });
  ros2_control_runtime_handle->InstallMeasuredSourceCommitHook(
      [measured_owner](const auto &expected, void (*commit)(void *) noexcept, void *context) {
        const auto current = measured_owner.lock();
        return current && current->WithExactPreparedMeasuredSources(expected, commit, context);
      });
  Require(runtime->participant_engine != nullptr,
          "ROS motion component has no participant recovery owner");
  const std::weak_ptr<core::ExecutionKernel> recovery_engine = runtime->participant_engine;
  ros2_control_runtime_handle->InstallOwnerRecoveryHooks(
      [recovery_engine] {
        if (const auto engine = recovery_engine.lock()) engine->NotifyOwnerRebuilt();
      },
      [recovery_engine](const std::uint64_t execution_id,
                        const std::uint64_t baseline_sequence) {
        const auto engine = recovery_engine.lock();
        if (!engine) return false;
        const auto assessment = engine->get_recovery_assessment();
        return assessment.execution_id == execution_id &&
               assessment.observed_state_sequence >= baseline_sequence &&
               assessment.reason_code == core::kOwnerRebuildObservedAtRest;
      });
  if (component.host.enter_transport_effect) {
    ros2_control_runtime_handle->InstallTransportEffectClaim(
        [enter = component.host.enter_transport_effect,
         id = component.spec.controllable_component_id.value()] { return enter(id); });
  }
  runtime->collision_monitor_period_ns = collision_monitor_period_ns;
  runtime->runtime_collision_immediate_query_budget_ns =
      runtime_collision_immediate_query_budget_ns;
  auto direct_scene_frame_resolver =
      std::dynamic_pointer_cast<RetainedSceneFrameResolver>(
          runtime->reference_resolver);
  Require(direct_scene_frame_resolver != nullptr &&
              direct_scene_frame_resolver->matches_structural_revision(
                  input.bundle->retained_bundle_id(),
                  input.bundle->value().cell_graph.graph_revision),
          "native physical composition did not retain its exact direct frame "
          "resolver");
  auto direct_control_joint_limits = runtime->kinematic_model->joint_limits(
      direct_control_motion_binding.value()
          .value()
          .controllable_component_id.value(),
      direct_control_motion_binding.value().value().command_target_id.value());
  if (!direct_control_joint_limits.ok()) {
    Fail("direct-control joint limits are unavailable: " +
         core::ErrorJson(direct_control_joint_limits.error()));
  }
  auto manual_control_motion_descriptor = BuildManualControlMotionDescriptor(
      direct_control_motion_binding.value(),
      direct_control_joint_limits.value(),
      runtime->motion_participant_policy,
      runtime->deployment_maximum_tcp_linear_speed_mps,
      &motion_limit->ordinary_motion_jerk, {}, input.model_map,
      deployment::direct_control_motion_tcps(
          *direct_control_binding, direct_control_inventory, *input.bundle,
          input.model_map));
  const auto selected_component_id =
      input.selected_component_id.value_or(
          direct_control_motion_binding.value()
              .value()
              .controllable_component_id);
  auto composition = std::make_unique<Composition>(
      selected_component_id,
      std::move(input.bundle), std::move(input.status_program),
      std::move(input.status_program_binding),
      std::move(direct_control_binding), nullptr,
      std::move(direct_control_motion_binding.value()), std::nullopt,
      std::move(direct_control_joint_limits.value()),
      std::move(manual_control_motion_descriptor), CanonicalValue(nullptr),
      std::make_shared<const RetainedPlanningModelStage>(std::move(stage)),
      std::move(runtime), std::move(input.projection_revision),
      input.publication_generation,
      std::move(input.status_motion_target), std::nullopt);
  composition->ros2_control_runtime_handle =
      std::move(ros2_control_runtime_handle);
  DeriveResetPositionRuntimeIdentity(*composition);
  composition->StageRobotTcpReader();
  composition->measured_joint_state_lane = measured_lane;
  composition->controller_process = std::move(controller_process);
  composition->controller_request_context = input.controller_request_context;
  composition->prepared_controller_launch = *prepared_launch;
  delete prepared_launch.release();
  // A launch with a reset-position writer (Mock, Isaac) serves reset_position.
  MockResetPositionPhaseCallback reset_phase;
  if (written.mock_reset_position)
    reset_phase = MockResetPhase({composition->runtime, composition->ros2_control_runtime_handle,
                                  *written.mock_reset_position},
                                 std::make_shared<bool>(false), {});
  AdoptRos2ControlComponentAdapters(
      *composition,
      MakeRos2ControlComponentAdapters(
          component, composition->ros2_control_runtime_handle, composition->runtime,
          arm.lane, family, arm.address, std::move(reset_phase),
          [tool_context_source] { return tool_context_source; }, goal_result_bound));
  composition->planner_scene_projection =
      std::move(input.planner_scene_projection);
  composition->required_projection_pins = std::move(input.required_projection_pins);
  composition->scene_frame_resolver = std::move(direct_scene_frame_resolver);
  composition->target_resolver = std::move(target_resolver);
  composition->candidate_participant_resolver_factory =
      participant_resolver_factory;
  if (composition->planner_scene_projection != nullptr) {
    composition->scene_authority_proxy =
        std::make_shared<ManagerSceneAuthorityProxy>(
            std::move(input.manager_run_root), composition->planner_scene_projection,
              composition->bundle->value().attached_object_limits);
  }
#if defined(MANYFORGE_ENABLE_FOCUSED_PICK_PLACE_PLANNING_FIXTURE)
  auto fixture = process_fixture::MakeFocusedPickPlacePlanningFixture();
  composition->pick_place_planning_fixture_lifetime =
      std::move(fixture.lifetime);
  composition->pick_place_planning_owner = std::move(fixture.owner);
#endif
  return composition;
}

// The simulated PLC plan of a component, from its spec only: whether
// the host its I/O rows run on is simulated, and those rows (ROS-free
// selection in plan_simulated_plc).
[[nodiscard]] std::optional<SimulatedPlcPlan> SimulatedPlcPlanFor(
    const deployment::ComponentSpec &spec) {
  // A ROS unit is simulated
  // unless one of the components it hosts has measured (real) state authority.
  if (!spec.io_host_simulated) return std::nullopt;
  std::vector<SimulatedPlcRow> rows;
  for (const auto &row : spec.io_signals)
    rows.push_back({row.provider.profile, row.provider.topic, row.provider.service});
  return plan_simulated_plc(*spec.io_host_simulated, spec.controllable_component_id.value(),
                            rows, simulated_plc_config_dir_from_environment());
}

// The spec of `component` in `bundle`, or none when the bundle lacks it.
[[nodiscard]] std::optional<deployment::ComponentSpec> SpecIn(
    const deployment::RetainedBundle &bundle, const deployment::SiteFacts &site_facts,
    const core::ControllableComponentId &component) {
  const auto &components = bundle.value().cell_graph.controllable_components;
  if (std::none_of(components.begin(), components.end(), [&](const auto &row) {
        return row.controllable_component_id == component;
      }))
    return std::nullopt;
  return deployment::component_spec(bundle, site_facts, component);
}

// After the driver-restart entry started an I/O device's process again, as
// an xArm awaits its first report after its driver restart: every driver of
// the device reports its transport again (`TransportReported`) before
// `deadline` (its lifecycle command time); a Stop ends the wait.
[[nodiscard]] core::Result<void> AwaitRestartedIoDevice(
    const IoProviderDriverGroup &drivers,
    const std::chrono::steady_clock::time_point deadline, const std::stop_token stop) {
  const auto reported = [&] {
    return std::all_of(drivers.begin(), drivers.end(),
                       [](const auto &driver) { return driver->TransportReported(); });
  };
  while (!reported()) {
    if (stop.stop_requested())
      return core::Result<void>::Err(
          core::MakeError("component_action_interrupted_by_stop"));
    if (std::chrono::steady_clock::now() >= deadline)
      return core::Result<void>::Err(
          core::MakeError("component_driver_restart_failed"));
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return core::Result<void>::Ok();
}

// Every driver of an I/O device starts its exited process again through the
// host's driver-restart entry (Prepare, Recover).
void InstallIoDeviceRestart(const IoProviderDriverGroup &drivers,
                            const ComponentBuildHost &host, const std::string &component_id) {
  if (!host.restart_driver) return;
  for (const auto &driver : drivers)
    driver->SetSupervisedProcessRestart(
        [restart = host.restart_driver, component_id](const std::stop_token stop) {
          return restart(component_id, stop);
        });
}

// Kept like external hardware: a rebuilt device keeps its running PLC
// process when the candidate's launch identity is unchanged.
[[nodiscard]] bool SimulatedPlcSurvivesRebuild(
    const std::shared_ptr<ControllerLaunchProcess> &process,
    const std::optional<deployment::ComponentSpec> &candidate) {
  if (!process || process->command().lane != ControllerLaunchLane::kSimulatedPlc)
    return false;
  return simulated_plc_launch_survives(
      process.get(), candidate ? SimulatedPlcPlanFor(*candidate) : std::nullopt);
}

// A pure generic ROS I/O device in a
// simulated unit (no hosted real component) gets a Manager-owned PLC process, started
// before Prepare by the same supervisor as the mock robot. Equal launch
// identity keeps it (and its values); a changed one restarts it; its exit is
// the device's component fault; removal/Close retire it via controller_process.
// `installed_process` is set when the drivers are borrowed from the exact
// retained installed owner: that owner's PLC must be kept unchanged.
void EnsureSimulatedPlc(
    Composition &view, const ComponentBuildInput &build,
    const std::string &bootstrap_context, const bool borrowed_drivers,
    const std::shared_ptr<ControllerLaunchProcess> &installed_process) {
  const auto &spec = build.spec;
  const auto &ros_context = build.host.ros_context_provider;
  const auto &execution_run_root = build.host.execution_run_root;
  const auto &request_context = build.host.controller_request_context;
  if (view.runtime || view.gripper_runtime || !view.io_provider_drivers ||
      view.io_provider_drivers->empty())
    return;
  const auto plan = SimulatedPlcPlanFor(spec);
  if (!plan) return;
  Require(static_cast<bool>(ros_context),
          "simulated_plc_not_ready: device=" + plan->device_id +
              " has no host ROS context");
  const auto artifacts_root =
      execution_run_root / "controller-launch-artifacts" / plan->device_id;
  std::filesystem::create_directories(artifacts_root);
  const auto ensured = host_detail::StartSimulatedPlcCandidate(
      host_controller_launch_supervisor(), *plan, artifacts_root, build.host.manager_run_root,
      request_context.empty() ? bootstrap_context : request_context,
      *view.io_provider_drivers, borrowed_drivers, installed_process,
      [&](const std::shared_ptr<ControllerLaunchProcess> &process) {
        // The device's lifecycle budget, as every launched component's
        // settle: the PLC's own start (~2 s: rclpy, its duplicate check) and
        // the discovery of its endpoints on a busy graph exceeded a fixed
        // 5 s and refused Loads (`simulated_plc_not_ready`).
        return host_detail::WaitForSimulatedPlcEndpoints(
            ros_context(), *plan,
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::nanoseconds(spec.lifecycle_command_timeout_ns)),
            [process] { return process->exited().has_value(); });
      });
  // A later build failure's ~Composition discards a fresh start; a kept
  // (borrowed) process is never discarded by this candidate.
  view.controller_process = ensured.process;
  view.controller_request_context = request_context;
  view.prepared_controller_launch = ensured;
  // Prepare and Recover start an exited PLC again: awaited as above, then
  // its exit is the drivers' fault again.
  const auto timeout = std::chrono::nanoseconds(spec.lifecycle_command_timeout_ns);
  view.restarted_process_ready =
      [plan = *plan, ros_context, timeout](const std::shared_ptr<ControllerLaunchProcess> &process,
                                           const IoProviderDriverGroup &drivers,
                                           const std::stop_token stop) -> core::Result<void> {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    const auto readiness = host_detail::WaitForSimulatedPlcEndpoints(
        ros_context(), plan, std::chrono::duration_cast<std::chrono::milliseconds>(timeout),
        [&] { return process->exited().has_value() || stop.stop_requested(); });
    if (stop.stop_requested())
      return core::Result<void>::Err(
          core::MakeError("component_action_interrupted_by_stop"));
    if (const auto exited = process->exited())
      return core::Result<void>::Err(
          core::MakeError("component_driver_restart_failed"));
    if (!readiness.ready()) {
      std::string missing;
      for (const auto &service : readiness.missing_services) missing += " service=" + service;
      for (const auto &topic : readiness.missing_topic_samples) missing += " topic=" + topic;
      return core::Result<void>::Err(
          core::MakeError("component_driver_restart_failed"));
    }
    for (const auto &driver : drivers)
      driver->SetSupervisedProcessFaultSource(host_detail::SimulatedPlcFaultSource(process));
    return AwaitRestartedIoDevice(drivers, deadline, stop);
  };
  if (!borrowed_drivers)
    InstallIoDeviceRestart(*view.io_provider_drivers, build.host,
                           spec.controllable_component_id.value());
  core::LogLine(core::LogSeverity::kInfo,
                core::LogText("manyforge simulated PLC launch: component=",
                              plan->device_id, " decision=",
                              ensured.decision == ControllerLaunchDecision::kKeep
                                  ? "kept"
                                  : ensured.decision == ControllerLaunchDecision::kStart
                                        ? "started"
                                        : "restarted",
                              " pid=", ensured.process->pid(),
                              " config_dir=", plan->config_dir.string()));
}

// The observer plan of a `pose_source` or `ai_model` component, from its
// spec only, or none when the component has neither row.
[[nodiscard]] std::optional<PoseSourcePlan> PoseSourcePlanFor(
    const deployment::ComponentSpec &spec, const std::filesystem::path &execution_run_root,
    const std::filesystem::path &manager_run_root) {
  namespace contract = deployment::ros2_control_execution_runtime_contract;
  const auto &component = spec.controllable_component_id;
  const auto &cell = spec.cell_id.value();
  if (const auto *row = contract::find_pose_source(spec.host_configuration, component))
    return plan_pose_source(cell, component.value(), row->observer_configuration,
                            execution_run_root, manager_run_root);
  if (const auto *row = contract::find_ai_model(spec.host_configuration, component))
    return plan_ai_model(cell, component.value(), contract::kAiModelStreamId,
                         row->base_url, row->model, row->api_key_env,
                         execution_run_root);
  return std::nullopt;
}

// As the simulated PLC: a rebuilt pose source (AI model) keeps its running
// observer when the candidate's launch identity (document, Manager root) is
// unchanged.
[[nodiscard]] bool PoseSourceSurvivesRebuild(
    const std::shared_ptr<ControllerLaunchProcess> &process,
    const std::optional<deployment::ComponentSpec> &candidate,
    const std::filesystem::path &execution_run_root,
    const std::filesystem::path &manager_run_root) {
  if (!process || (process->command().lane != ControllerLaunchLane::kPoseSource &&
                   process->command().lane != ControllerLaunchLane::kAiModel))
    return false;
  return pose_source_launch_survives(
      process.get(), candidate ? PoseSourcePlanFor(*candidate, execution_run_root,
                                                   manager_run_root)
                               : std::nullopt);
}

// Pose source / AI model: a model-free component whose provider driver
// has no I/O members. A fresh driver is installed here with its declared
// streams (`warning` + `auto`; Deployment overrides apply): one per pose
// binding (budget = binding lifetime, message stamps), or the AI model's one
// `endpoint` stream (arrival). Its observer process is started or kept by the
// supervisor like the simulated PLC, and never awaited: the Manager may be
// waiting on this host. The process exit is the driver's fault (typed
// `pose_source_exited` / `pose_source_config_invalid`, `ai_model_exited` /
// `ai_model_config_invalid`); an unreachable model endpoint only stales the
// stream.
void EnsurePoseSource(
    Composition &view, const ComponentBuildInput &build,
    const std::string &bootstrap_context, const bool borrowed_drivers,
    const std::shared_ptr<ControllerLaunchProcess> &installed_process) {
  const auto &spec = build.spec;
  const auto &request_context = build.host.controller_request_context;
  if (view.runtime || view.gripper_runtime || !view.io_provider_drivers)
    return;
  std::shared_ptr<IoProviderDriverRecord> driver;
  for (const auto &record : *view.io_provider_drivers)
    if (record && record->stream_observer()) driver = record;
  if (!driver) return;
  Require(spec.execution_host.has_value(), "stream observer has no host runtime unit");
  namespace contract = deployment::ros2_control_execution_runtime_contract;
  const auto planned =
      PoseSourcePlanFor(spec, build.host.execution_run_root, build.host.manager_run_root);
  Require(planned.has_value(), "stream observer component has no Deployment row");
  const auto &plan = *planned;
  if (!borrowed_drivers) {
    std::vector<core::StreamDeclarationDTO> declarations;
    if (plan.lane == ControllerLaunchLane::kAiModel) {
      declarations.push_back({std::string(contract::kAiModelStreamId),
                              kAiModelStreamBudgetNs,
                              core::StreamSeverityDTO::kWarning,
                              core::StreamTimestampSourceDTO::kArrival});
    } else {
      const auto *row = contract::find_pose_source(spec.host_configuration,
                                                   spec.controllable_component_id);
      for (const auto &binding : row->bindings)
        declarations.push_back({contract::pose_source_stream_id(binding),
                                binding.lifetime_ns,
                                core::StreamSeverityDTO::kWarning,
                                core::StreamTimestampSourceDTO::kMessageStamp});
    }
    std::vector<std::unique_ptr<core::StreamRecorder>> streams;
    for (auto &declaration : declarations) {
      auto declared = host_component_stream_health()->Declare(
          view.controllable_component_id, std::move(declaration));
      Require(declared.ok(), "observer stream cannot be declared: " +
                                 (declared.ok() ? std::string{}
                                                : core::ErrorJson(declared.error())));
      streams.push_back(std::move(declared.value()));
    }
    auto delivery = driver->AcquireDelivery();
    const auto installed = driver->InstallObserverStreamsLocked(std::move(streams));
    Require(installed.ok(), "observer driver cannot be installed: " +
                                (installed.ok() ? std::string{}
                                                : core::ErrorJson(installed.error())));
  }
  write_pose_source_document(plan);
  auto &supervisor = host_controller_launch_supervisor();
  const auto ensured = supervisor.ensure(
      pose_source_launch_command(plan, RandomToken(plan.component_id + ".")),
      plan.artifacts_root,
      request_context.empty() ? bootstrap_context : request_context);
  if (borrowed_drivers) {
    // The retained driver observes exactly the installed process.
    if (ensured.decision != ControllerLaunchDecision::kKeep ||
        ensured.process != installed_process) {
      static_cast<void>(supervisor.discard_candidate(ensured));
      Fail(std::string(plan.lane == ControllerLaunchLane::kAiModel
                           ? "ai_model_not_ready"
                           : "pose_source_not_ready") +
           ": component=" + plan.component_id +
           " installed process is no longer running; the retained component "
           "cannot change its observer");
    }
  } else {
    driver->SetSupervisedProcessFaultSource(
        pose_source_fault_source(ensured.process));
  }
  // A later build failure's ~Composition discards a fresh start; a kept
  // (borrowed) process is never discarded by this candidate.
  view.controller_process = ensured.process;
  view.controller_request_context = request_context;
  view.prepared_controller_launch = ensured;
  // Prepare and Recover start an exited observer again: never awaited, as
  // above; its exit is the driver's fault again.
  const auto timeout = std::chrono::nanoseconds(spec.lifecycle_command_timeout_ns);
  view.restarted_process_ready =
      [timeout](const std::shared_ptr<ControllerLaunchProcess> &process,
                const IoProviderDriverGroup &drivers,
                const std::stop_token stop) -> core::Result<void> {
    for (const auto &record : drivers)
      if (record->stream_observer())
        record->SetSupervisedProcessFaultSource(pose_source_fault_source(process));
    return AwaitRestartedIoDevice(drivers, std::chrono::steady_clock::now() + timeout, stop);
  };
  if (!borrowed_drivers)
    InstallIoDeviceRestart(*view.io_provider_drivers, build.host,
                           spec.controllable_component_id.value());
  core::LogLine(core::LogSeverity::kInfo,
                core::LogText("manyforge pose source launch: component=",
                              plan.component_id, " decision=",
                              ensured.decision == ControllerLaunchDecision::kKeep
                                  ? "kept"
                                  : ensured.decision == ControllerLaunchDecision::kStart
                                        ? "started"
                                        : "restarted",
                              " pid=", ensured.process->pid(),
                              " site_config=", plan.site_config_path.string()));
}

// The generic I/O drivers of a component, from its build input only:
// one per control domain it provides, with that domain's output resources; a
// retained component (`previous`) keeps its exact installed ones.
[[nodiscard]] IoProviderDriverGroup MakeIoProviderDrivers(
    const ComponentBuildInput &build, const RetainedComponentSnapshot *previous) {
  const auto &spec = build.spec;
  const auto &host = build.host;
  IoProviderDriverGroup drivers;
  for (const auto& domain : spec.provider_domains) {
    const auto* provider = domain.provider();
    Require(host.shared_clock && host.runtime_unit_id &&
                provider->provider_runtime_unit_id == *host.runtime_unit_id,
            "generic I/O driver has no actual shared-host time/unit");
    std::vector<core::ResourceId> outputs;
    for (const auto& row : spec.io_signals)
      if (row.runtime_unit_id == provider->provider_runtime_unit_id &&
          row.descriptor.signal_id.controllable_component_id == provider->controllable_component_id &&
          std::binary_search(provider->signal_names.begin(), provider->signal_names.end(), row.descriptor.signal_id.name) &&
          row.descriptor.output_resource) outputs.push_back(*row.descriptor.output_resource);
    std::sort(outputs.begin(), outputs.end());
    outputs.erase(std::unique(outputs.begin(), outputs.end()), outputs.end());
    core::ResolvedLifecycleControlDomainScopeDTO scope{domain.control_domain_id, domain.control_domain_revision,
        core::ResolvedProviderDomainScopeDTO{*provider, host.runtime_epoch, std::move(outputs)}};
    core::ResolvedLifecycleProviderOccurrenceDTO occurrence{domain.control_domain_id, domain.control_domain_revision,
        provider->provider_instance_id, provider->provider_manifest_id, provider->provider_manifest_revision,
        provider->provider_runtime_unit_id, host.runtime_epoch, provider->lifecycle_plan_catalog_digest};
    if (previous != nullptr) {
      Require(previous->io_provider_drivers != nullptr,
              "retained component lost its complete I/O driver group");
      const auto retained = std::find_if(previous->io_provider_drivers->begin(),
          previous->io_provider_drivers->end(), [&](const auto& driver) {
            return driver && driver->domain() == scope && driver->occurrence() == occurrence;
          });
      Require(retained != previous->io_provider_drivers->end() && (*retained)->resources_installed(),
              "retained I/O driver differs from its exact domain/membership/epoch");
      drivers.push_back(*retained);
    } else {
      const auto manifest = host.provider_manifest(provider->provider_manifest_id,
                                                   provider->provider_manifest_revision);
      Require(manifest.has_value(), "generic I/O driver has no actual qualified manifest");
      auto driver = IoProviderDriverRecord::Create(std::move(scope), std::move(occurrence),
          manifest->value(), host.shared_clock);
      Require(driver.ok(), "generic I/O driver could not be constructed from its exact lifecycle catalog");
      drivers.push_back(std::move(driver.value()));
    }
  }
  return drivers;
}

[[nodiscard]] std::unique_ptr<Composition>
BuildProductComposition(CompositionBuildInput input) {
  if (input.managed_component_delta.has_value()) {
    Require(input.bundle != nullptr && input.managed_component_delta->valid(),
            "managed composition has an invalid component delta or bundle");
    std::vector<core::ControllableComponentId> selected_bundle_components;
    selected_bundle_components.reserve(
        input.bundle->value().cell_graph.controllable_components.size());
    for (const auto &component :
         input.bundle->value().cell_graph.controllable_components) {
      selected_bundle_components.push_back(
          component.controllable_component_id);
    }
    std::sort(selected_bundle_components.begin(),
              selected_bundle_components.end());

    std::vector<core::ControllableComponentId> delta_candidate_components;
    for (const auto &change : input.managed_component_delta->components) {
      if (change.disposition == deployment::ApplyComponentDisposition::kRemove)
        continue;
      delta_candidate_components.push_back(change.controllable_component_id);
    }
    Require(delta_candidate_components == selected_bundle_components,
            "managed component delta rows differ from the selected bundle");
  }

  const deployment::FilesystemVerifiedCatalogArtifactSource catalog_store(
      input.program_artifact_root.empty() ? input.package_root : input.program_artifact_root);
  const auto inventory =
      deployment::compile_direct_control_program_binding_inventory(
          *input.bundle, input.model_map, catalog_store);
  const auto make_io_view = [bundle = input.bundle,
                             projection = input.projection_revision,
                             generation = input.publication_generation](const auto& component) {
    return std::make_unique<Composition>(component, bundle, nullptr, nullptr,
        nullptr, nullptr, std::nullopt, std::nullopt, std::nullopt,
        CanonicalValue(nullptr), CanonicalValue(nullptr), nullptr, nullptr,
        projection, generation, std::nullopt, std::nullopt);
  };
  std::vector<core::ControllableComponentId> io_component_ids;
  for (const auto& domain : input.bundle->value().cell_graph.control_domains)
    if (domain.provider()) io_component_ids.push_back(domain.provider()->controllable_component_id);
  // A sensor (`sensors` row) is a standalone component like an I/O device:
  // its own view, whose adapter its family makes.
  std::vector<deployment::ros2_control_execution_runtime_contract::Configuration::Sensor> sensors;
  // A robot controller whose arm is deactivated has no arm composition
  // to build its owner; its owner is a view of its own, like a sensor.
  std::vector<deployment::ros2_control_execution_runtime_contract::Configuration::RobotController>
      armless_robot_controllers;
  // The occupancy mask's published frames (OD-649), joined only when the
  // cell has a map.
  std::vector<deployment::ros2_control_execution_runtime_contract::Configuration::RootFramePrefix>
      published_frame_prefixes;
  if (input.runtime_unit_id) {
    const auto configuration =
        deployment::ros2_control_execution_runtime_contract::require_configuration(
            *input.bundle, *input.runtime_unit_id);
    sensors = configuration.sensors;
    armless_robot_controllers = retained_ros2_control_armless_robot_controllers(configuration);
    published_frame_prefixes = configuration.published_frame_prefixes;
  }
  for (const auto& sensor : sensors) io_component_ids.push_back(sensor.controllable_component_id);
  for (const auto& robot_controller : armless_robot_controllers)
    io_component_ids.push_back(robot_controller.controllable_component_id);
  // A passive tool (OD-336: a tool component with no control binding, so no
  // target to drive and no lane) is a standalone component like a sensor:
  // its own view, with the host's passive adapter.
  std::vector<core::ControllableComponentId> passive_tools;
  {
    const auto& graph = input.bundle->value().cell_graph;
    for (const auto& component : graph.controllable_components) {
      const bool tool = std::any_of(component.model_role_bindings.begin(),
          component.model_role_bindings.end(), [](const auto& binding) {
            return binding.model_role_id.value() == "tool_model";
          });
      const bool bound = std::any_of(graph.control_bindings.begin(),
          graph.control_bindings.end(), [&](const auto& binding) {
            return binding.controllable_component_id == component.controllable_component_id;
          });
      if (tool && !bound) passive_tools.push_back(component.controllable_component_id);
    }
  }
  std::sort(passive_tools.begin(), passive_tools.end());
  for (const auto& tool : passive_tools) io_component_ids.push_back(tool);
  std::sort(io_component_ids.begin(), io_component_ids.end());
  io_component_ids.erase(std::unique(io_component_ids.begin(), io_component_ids.end()), io_component_ids.end());
  // Each view's component is built from its build input only.
  const auto site_facts = component_manager::SiteFactsOf(input.site_settings);
  const auto with_io_bindings = [bindings = inventory.io,
      sensors, armless_robot_controllers, published_frame_prefixes, passive_tools, site_facts,
      host = ComponentBuildHostOf(input),
      bundle = input.bundle, package_root = input.package_root,
      model_map = input.model_map, artifact_root = input.program_artifact_root,
      snapshots = input.retained_component_snapshots,
      io_component_ids, make_io_view,
      origin = input.origin_named_apply,
      camera_runtime = input.camera_runtime,
      selected_program = input.selected_program_products](std::unique_ptr<Composition> composition) {
    composition->origin_named_apply = origin;
    if (selected_program) {
      composition->program = selected_program->program;
      composition->program_binding = selected_program->binding;
    }
    composition->direct_control_io_program_bindings = bindings;
    if (!composition->target_resolver && !io_component_ids.empty())
      composition->target_resolver = std::make_shared<ProductBackedRuntimeParticipantResolver>(
          package_root, bundle, model_map, std::vector<core::RuntimeParticipantBinding>{},
          std::vector<core::ProgramBindingId>{}, artifact_root);
    std::vector<Composition*> views{composition.get()};
    for (const auto& peer : composition->participant_compositions) views.push_back(peer.get());
    for (const auto& component : io_component_ids) {
      if (std::none_of(views.begin(), views.end(), [&](const auto* view) {
            return view->controllable_component_id == component;
          })) {
        composition->participant_compositions.push_back(make_io_view(component));
        views.push_back(composition->participant_compositions.back().get());
      }
    }
    // The cell map's reader budget: this Load's execution kernels and its
    // geometric-contact I/O sources (OccupancyMapReaders).
    std::set<const RetainedExecutionHost *> kernels;
    for (const auto *view : views)
      if (view->runtime) kernels.insert(view->runtime.get());
    std::set<std::string> geometric_contact_sources;
    if (const auto catalog = deployment::ResolveCompiledIoSignalCatalog(bundle->value().cell_graph);
        catalog.ok())
      for (const auto &row : catalog.value())
        if (row.provider.profile == "geometric_contact" &&
            row.descriptor.direction == core::IoSignalDirection::kInput)
          geometric_contact_sources.insert(row.descriptor.source_id.value());
    const auto occupancy_map_readers =
        OccupancyMapReaders(kernels.size(), geometric_contact_sources.size());
    // Owners before their I/O members, which are made with the owner's handle.
    std::stable_partition(views.begin(), views.end(), [&](const auto* view) {
      return std::any_of(armless_robot_controllers.begin(), armless_robot_controllers.end(), [&](const auto& row) {
        return row.controllable_component_id == view->controllable_component_id;
      });
    });
    for (auto* view : views) {
      const auto previous = snapshots.find(view->controllable_component_id);
      const auto component =
          ComponentBuildInputOf(*bundle, site_facts, host, view->controllable_component_id);
      const auto &spec = component.spec;
      // A retained sensor keeps its adapter (and so its process). An
      // occupancy map's is made anew (a new map, with this Load's reader
      // budget): the map's fixed slots cover its own Load's readers only,
      // and its predecessor's may still hold revisions of it until the
      // retired composition is released. Building the candidate changes
      // nothing of the live map. So the host keeps no map owner on a full
      // rebuild (OD-653 (B)).
      if (const auto sensor = std::find_if(sensors.begin(), sensors.end(), [&](const auto& row) {
            return row.controllable_component_id == view->controllable_component_id;
          });
          sensor != sensors.end()) {
        const bool keep =
            previous != snapshots.end() && previous->second.occupancy_map == nullptr;
        if (keep) {
          view->component_adapter = previous->second.component_adapter;
          view->adapter_transport_consumers = previous->second.adapter_transport_consumers;
          view->simulation_requests = previous->second.simulation_requests;
          view->data_exchange = previous->second.data_exchange;
          view->perception = previous->second.perception;
        } else {
          auto made = MakeSensorAdapter(component, model_map.cell_frame().compiled_frame_name,
                                        camera_runtime, occupancy_map_readers);
          view->component_adapter = std::move(made.component);
          // A simulator's clients serve the simulator element (OD-427).
          view->simulation_requests = std::move(made.simulation_requests);
          view->data_exchange = std::move(made.data_exchange);
          // A perception component's requests serve its element, which
          // owns its part list (OD-459, OD-460).
          if (made.perception_requests)
            view->perception = std::make_shared<engine_elements::PerceptionElement>(
                std::move(made.perception_requests));
          // Its mask authority (registered once, here) and its collision
          // source owner go with it wherever it is kept (OD-649).
          if (made.occupancy_map) {
            // Refused, typed, before any effect when the map can serialize
            // more than a planner takes or its initial planner encoding
            // fails: the predecessor stays active.
            auto occupancy_map = MakeOccupancyMapHost(
                view->controllable_component_id, std::move(made.occupancy_map),
                {[node = host.adapter_node] { return node->now().nanoseconds(); },
                 [adapter = std::weak_ptr<core::IComponentAdapter>(view->component_adapter),
                  clock = host.shared_clock] {
                   const auto live = adapter.lock();
                   if (!live) return true;
                   const auto state = live->State(clock->now());
                   return state.fault &&
                          state.fault->code == core::FaultCode::kComponentOwnerFailed;
                 }},
                [] { WakeHostOwner(); });
            if (!occupancy_map.ok()) throw core::TypedError(occupancy_map.error());
            view->occupancy_map = std::move(occupancy_map.value());
          }
          if (made.ros_transport_consumer)
            view->adapter_transport_consumers.emplace_back(
                view->controllable_component_id.value(), std::move(made.ros_transport_consumer));
        }
        // The cell's one map, carried to the commit (no second index pass).
        if (view->occupancy_map) composition->cell_occupancy_map = view->occupancy_map;
        Require(view->component_adapter != nullptr, "retained sensor lost its adapter");
        continue;
      }
      // The owner of a robot controller with its arm deactivated: where the robot controller
      // has a process (a lane row), the owner runs it and its family serves
      // the I/O members; otherwise the host's passive adapter (its I/O
      // members are Mock I/O). A retained owner keeps its adapter, handle and
      // process.
      if (const auto robot_controller = std::find_if(armless_robot_controllers.begin(), armless_robot_controllers.end(),
              [&](const auto& row) {
                return row.controllable_component_id == view->controllable_component_id;
              });
          robot_controller != armless_robot_controllers.end()) {
        if (previous != snapshots.end()) {
          view->component_adapter = previous->second.component_adapter;
          view->ros2_control_runtime_handle = previous->second.ros2_control_runtime_handle;
          view->controller_process = previous->second.controller_process;
          CarryRetainedMembership(*view, previous->second);
        } else if (const auto &own = spec.host_configuration.robot_controllers;
                   std::any_of(own.begin(), own.end(), [](const auto& row) {
                     return row.robot_controller_lane_row.has_value();
                   })) {
          AdoptRobotControllerOwnerProcess(*view, MakeRobotControllerOwnerProcess(component),
                                   host.controller_request_context);
        } else {
          view->component_adapter = std::make_shared<PassiveComponentAdapter>();
        }
        Require(view->component_adapter != nullptr, "retained robot controller owner lost its adapter");
        view->owner_component =
            core::CoordinatedComponent{robot_controller->controllable_component_id.value(),
                                       view->component_adapter};
        continue;
      }
      // A passive tool keeps its adapter; it has no process or streams.
      if (std::binary_search(passive_tools.begin(), passive_tools.end(),
                             view->controllable_component_id)) {
        view->component_adapter = previous != snapshots.end()
                                      ? previous->second.component_adapter
                                      : std::make_shared<PassiveComponentAdapter>();
        Require(view->component_adapter != nullptr, "retained passive tool lost its adapter");
        continue;
      }
      // An I/O member carries its owner and role; on the real
      // lane (`component_adapter` signals) its owner's family serves it
      // through the owner's connection, an owner-less device's own family
      // serves it; no generic I/O driver.
      const auto& device = spec.io_device;
      if (device && device->owner_component_id) {
        view->owner_id = device->owner_component_id;
        view->member_role = device->member_role;
      }
      if (std::any_of(spec.io_signals.begin(), spec.io_signals.end(), [](const auto& row) {
            return row.provider.profile == deployment::kComponentAdapterIoProfile;
          })) {
        Require(device.has_value(), "I/O member has no device row");
        if (previous != snapshots.end()) {
          view->component_adapter = previous->second.component_adapter;
          view->adapter_transport_consumers = previous->second.adapter_transport_consumers;
        } else if (!device->owner_component_id) {
          // An owner-less device (OD-327): its own family, its own entities.
          auto made = MakeIoDeviceAdapter(component, nullptr, nullptr);
          view->component_adapter = std::move(made.component);
          if (made.ros_transport_consumer)
            view->adapter_transport_consumers.emplace_back(
                view->controllable_component_id.value(), std::move(made.ros_transport_consumer));
        } else {
          // Its owner's view, which built the owner with a lane adapter.
          const Composition* owner = nullptr;
          for (const auto* candidate : views)
            if (candidate->owner_component &&
                candidate->owner_component->component_id == *device->owner_component_id)
              owner = candidate;
          Require(owner != nullptr && owner->owner_handle != nullptr && owner->owner_family != nullptr,
                  "I/O member " + view->controllable_component_id.value() +
                      " has no owner built with a lane adapter");
          auto made = MakeIoDeviceAdapter(component, owner->owner_handle, owner->owner_family);
          view->component_adapter = std::move(made.component);
          if (made.ros_transport_consumer)
            view->adapter_transport_consumers.emplace_back(
                view->controllable_component_id.value(), std::move(made.ros_transport_consumer));
        }
        Require(view->component_adapter != nullptr, "retained I/O device lost its adapter");
        continue;
      }
      auto drivers = MakeIoProviderDrivers(
          component, previous != snapshots.end() ? &previous->second : nullptr);
      if (drivers.empty()) continue;
      if (previous != snapshots.end()) {
        Require(previous->second.io_provider_drivers && *previous->second.io_provider_drivers == drivers &&
                    previous->second.component_runtime_pins &&
                    previous->second.component_runtime_pins->matches(view->runtime, view->gripper_runtime,
                        previous->second.io_provider_drivers),
                "retained component replaced or omitted an actual runtime member");
        view->io_provider_drivers = previous->second.io_provider_drivers;
        view->component_runtime_pins = previous->second.component_runtime_pins;
      } else {
        view->io_provider_drivers = std::make_shared<const IoProviderDriverGroup>(std::move(drivers));
        view->component_runtime_pins = std::make_shared<const ComponentRuntimePins>(
            ComponentRuntimePins{view->runtime, view->gripper_runtime, view->io_provider_drivers});
      }
      const auto bootstrap_context = "Bootstrap runtime=" +
          (host.runtime_unit_id ? host.runtime_unit_id->value() : std::string("unmanaged")) +
          " epoch=" + host.runtime_epoch.value();
      EnsureSimulatedPlc(*view, component, bootstrap_context,
          previous != snapshots.end(),
          previous != snapshots.end() ? previous->second.controller_process : nullptr);
      EnsurePoseSource(*view, component, bootstrap_context,
          previous != snapshots.end(),
          previous != snapshots.end() ? previous->second.controller_process : nullptr);
    }
    // OD-649: the map's mask builder, here, outside every lock, from the
    // projection the commit designates (the first required one,
    // ManagedProjectionRegistry::InstallOccupancyMapSet; the pins keep the
    // same order). Its core::ProblemError (a compiled frame without a
    // published name, an unconvertible robot geometry) refuses the Load
    // before any effect.
    if (composition->cell_occupancy_map && !composition->required_projection_pins.empty()) {
      composition->cell_occupancy_mask_builder = std::make_shared<OccupancyMaskBuilder>(
          composition->required_projection_pins.front()->collision_world_projector(),
          deployment::published_link_frames(model_map, published_frame_prefixes),
          composition->cell_occupancy_map->control->MasksSceneObjects());
    }
    return composition;
  };
  const auto sorted_component_ids = [&](const auto &bindings,
                                        const std::string_view capability_id) {
    std::vector<core::ControllableComponentId> component_ids;
    component_ids.reserve(bindings.size());
    for (const auto &entry : bindings) {
      const auto &binding = entry.binding;
      const auto target = deployment::resolve_runtime_program_target(
          *binding,
          DirectControlTarget(*binding, entry.target, capability_id).target,
          core::CapabilityId(std::string(capability_id)), *input.bundle,
          input.model_map);
      component_ids.push_back(target.component().controllable_component_id);
    }
    std::sort(component_ids.begin(), component_ids.end());
    Require(std::adjacent_find(component_ids.begin(), component_ids.end()) ==
                component_ids.end(),
            "native direct-control inventory repeats a capability for one "
            "component");
    return component_ids;
  };
  const auto motion_component_ids = sorted_component_ids(
      inventory.motion, "execution.trajectory.execute");
  // One gripper owner per gripper target, by component and target: a
  // component may have several (a generated tool, one per jaw pair).
  std::vector<core::ProgramTargetReferenceDTO> gripper_targets;
  gripper_targets.reserve(inventory.gripper.size());
  for (const auto &entry : inventory.gripper)
    gripper_targets.push_back(entry.target);
  std::sort(gripper_targets.begin(), gripper_targets.end());
  Require(std::adjacent_find(gripper_targets.begin(), gripper_targets.end()) ==
              gripper_targets.end(),
          "native direct-control inventory repeats a gripper target");
  if (motion_component_ids.empty() && gripper_targets.empty()) {
    Require(!io_component_ids.empty() && input.runtime_unit_id &&
                input.shared_clock && input.shared_scheduler,
            "I/O-only composition requires its qualified domains and actual managed shared owner");
    auto composition = make_io_view(io_component_ids.front());
    // The selected root owns the actual status Program even without a motion
    // runtime. Peer component views do not become additional Program owners.
    composition->program = input.status_program;
    composition->program_binding = input.status_program_binding;
    // The Scene owner is Manager's in every cell: a robot-less cell's
    // perception reads and commits its observed set there too. There is no
    // planner projection (no motion), so the proxy carries none.
    if (!input.manager_run_root.empty())
      composition->scene_authority_proxy = std::make_shared<ManagerSceneAuthorityProxy>(
          input.manager_run_root, nullptr, input.bundle->value().attached_object_limits);
    return with_io_bindings(std::move(composition));
  }
  // A scalar-only cell has no motion Scene projection. Its frames still use
  // the complete immutable retained model, with the same source/asset checks.
  if (motion_component_ids.empty() && input.collision_shared_model == nullptr) {
    auto selected = input;
    selected.selected_component_id = gripper_targets.front().component_id;
    selected.selected_gripper_target = gripper_targets.front().command_target_id;
    const auto physical = ResolveNativePhysicalBindings(selected, inventory);
    Require(!physical.motion && physical.gripper &&
                physical.gripper->value().model_groups.size() == 1U &&
                physical.gripper->value().retained_bundle_id ==
                    input.bundle->retained_bundle_id() &&
                physical.gripper->value().graph_revision ==
                    input.bundle->value().cell_graph.graph_revision &&
                input.model_map.query().retained_bundle_id ==
                    input.bundle->retained_bundle_id(),
            "scalar cell geometry has no exact retained target and model group");
    const deployment::FilesystemVerifiedRetainedPlanningModelSource source(
        input.package_root);
    const auto model = source.get_verified(
        {input.bundle->retained_bundle_id(),
         input.bundle->value().compiled_products.planning_collision_model.product_id});
    Require(model.has_value(),
            "scalar cell geometry has no verified retained model");
    auto stage = std::make_shared<const RetainedPlanningModelStage>(
        RetainedPlanningModelStage::create_verified(*model, input.execution_run_root));
    auto collision_model = collision::ManyForgeCollisionEngine::load_shared_model(
        "manyforge_ros_scalar_cell", stage->loader_urdf_path(),
        stage->srdf_path(), stage->package_paths(),
        physical.gripper->value().model_groups.front().compiled_group_name,
        input.scene_content_root_fd);
    // Keep the loader's private asset tree alive with this existing shared
    // model. The pair retires the model before its stage; no projection or
    // state authority is created, and retained component scene stages stay put.
    const auto *model_pointer = collision_model.get();
    auto lifetime = std::make_shared<const std::pair<
        std::shared_ptr<const RetainedPlanningModelStage>,
        collision::ManyForgeCollisionEngine::SharedModelPtr>>(
            std::move(stage), std::move(collision_model));
    input.collision_shared_model =
        collision::ManyForgeCollisionEngine::SharedModelPtr(
            std::move(lifetime), model_pointer);
  }
  if (motion_component_ids.empty() && gripper_targets.size() == 1U) {
    input.selected_component_id = gripper_targets.front().component_id;
    if (input.retained_component_snapshots.contains(gripper_targets.front().component_id))
      return with_io_bindings(BuildRetainedProductComposition(std::move(input)));
    return with_io_bindings(BuildSingleProductComposition(std::move(input)));
  }
  if (motion_component_ids.size() == 1U && gripper_targets.empty()) {
    input.selected_component_id = motion_component_ids.front();
    if (input.retained_component_snapshots.contains(
            motion_component_ids.front()))
      return with_io_bindings(BuildRetainedProductComposition(std::move(input)));
    return with_io_bindings(BuildSingleProductComposition(std::move(input)));
  }
  Require(
      input.runtime_unit_id.has_value() &&
          (!input.component_planner_scene_projections.empty() ||
           motion_component_ids.empty()) &&
          input.shared_clock != nullptr && input.shared_scheduler != nullptr &&
          input.status_program == nullptr &&
          input.status_program_binding == nullptr,
      "multi-robot native composition requires the managed shared-owner path");

  // One view per owner: an arm (no gripper target), or one gripper target.
  // A component is an arm or a tool, so the two sets name different
  // components; a tool with several gripper targets has one view per target.
  std::vector<std::pair<core::ControllableComponentId,
                        std::optional<core::CommandTargetId>>> owners;
  for (const auto &component_id : motion_component_ids)
    owners.emplace_back(component_id, std::nullopt);
  for (const auto &target : gripper_targets)
    owners.emplace_back(target.component_id, target.command_target_id);
  std::sort(owners.begin(), owners.end());
  // Preserve the existing motion root when present; independent scalar
  // components add owners without changing any arm's local runtime.
  if (!motion_component_ids.empty()) {
    const auto first_motion = std::find_if(owners.begin(), owners.end(), [&](const auto &owner) {
      return owner.first == motion_component_ids.front();
    });
    std::rotate(owners.begin(), first_motion, std::next(first_motion));
  }

  std::vector<core::ControllableComponentId> component_ids;
  for (const auto &owner : owners) component_ids.push_back(owner.first);
  std::vector<std::unique_ptr<Composition>> compositions;
  compositions.reserve(owners.size());
  if (input.observation_wake == nullptr)
    input.observation_wake = std::make_shared<RetainedObservationWake>();
  // A tool with several gripper targets (not retained) is built once, all
  // its target views together over its one transport (OD-467 b).
  std::vector<CompositionBuildInput> tool_targets;
  for (std::size_t owner_index = 0; owner_index < owners.size(); ++owner_index) {
    const auto &[component_id, gripper_target] = owners[owner_index];
    auto selected = input;
    selected.selected_component_id = component_id;
    selected.selected_gripper_target = gripper_target;
    const auto projection =
        selected.component_planner_scene_projections.find(component_id);
    if (projection != selected.component_planner_scene_projections.end()) {
      Require(projection->second != nullptr,
              "native component has a null Scene projection");
      selected.collision_publisher = projection->second;
      selected.collision_shared_model =
          projection->second->collision_shared_model();
      selected.planner_scene_projection = projection->second;
    } else {
      Require(!std::binary_search(motion_component_ids.begin(),
                                  motion_component_ids.end(), component_id) &&
                  selected.collision_shared_model != nullptr,
              "native motion component has no Scene projection");
      selected.collision_publisher.reset();
      selected.planner_scene_projection.reset();
    }
    const auto retain_component = [&](auto &aliases) {
      std::erase_if(aliases, [&](const auto &binding) {
        return binding.value().controllable_component_id != component_id;
      });
    };
    retain_component(selected.motion_program_aliases);
    const bool retained = selected.retained_component_snapshots.contains(component_id);
    const bool further_target = owner_index + 1U < owners.size() &&
        owners[owner_index + 1U].first == component_id;
    if (!retained && gripper_target && (further_target || !tool_targets.empty())) {
      tool_targets.push_back(std::move(selected));
      if (further_target) continue;
      for (auto &view : BuildGripperTargetCompositions(std::move(tool_targets)))
        compositions.push_back(std::move(view));
      tool_targets.clear();
      continue;
    }
    if (retained)
      compositions.push_back(
          BuildRetainedProductComposition(std::move(selected)));
    else
      compositions.push_back(
          BuildSingleProductComposition(std::move(selected)));
    // A component has one lifecycle adapter: the view of its first gripper
    // target carries it, the views of its further (retained) targets none.
    if (compositions.size() > 1U &&
        compositions[compositions.size() - 2U]->controllable_component_id == component_id)
      compositions.back()->component_adapter.reset();
  }

  std::vector<core::ProgramBindingId> intrinsic_direct_bindings;
  intrinsic_direct_bindings.reserve(inventory.motion.size() +
                                    inventory.gripper.size());
  for (const auto &binding : inventory.motion)
    intrinsic_direct_bindings.push_back(binding.binding->program_binding_id());
  for (const auto &binding : inventory.gripper)
    intrinsic_direct_bindings.push_back(binding.binding->program_binding_id());
  std::sort(intrinsic_direct_bindings.begin(), intrinsic_direct_bindings.end());
  intrinsic_direct_bindings.erase(std::unique(intrinsic_direct_bindings.begin(),
                                              intrinsic_direct_bindings.end()),
                                  intrinsic_direct_bindings.end());
  const auto make_resolver =
      [package_root = input.package_root, bundle = input.bundle,
       model_map = input.model_map,
       program_artifact_root = input.program_artifact_root,
       intrinsic_direct_bindings = std::move(intrinsic_direct_bindings)](
          std::vector<core::RuntimeParticipantBinding> physical_bindings) {
        // The runtime (re)join composes only the robots' participants; a
        // tool's gripper-only owner joins at the cell install. Name only the
        // direct bindings this call composes (as NativeCellParticipantResolverFactory).
        auto intrinsic = intrinsic_direct_bindings;
        std::erase_if(intrinsic, [&](const auto &id) {
          return std::none_of(physical_bindings.begin(), physical_bindings.end(),
                              [&](const auto &binding) {
                                return binding.value().program_binding_id == id;
                              });
        });
        return std::make_shared<ProductBackedRuntimeParticipantResolver>(
            package_root, bundle, model_map, std::move(physical_bindings),
            std::move(intrinsic), program_artifact_root);
      };
  RetainedRuntimeParticipantResolverFactory resolver_factory =
      MakeCandidateParticipantResolverFactory(make_resolver);

  auto primary = std::move(compositions.front());
  compositions.erase(compositions.begin());
  const bool has_retained_owner =
      !input.retained_component_snapshots.empty();
  if (!primary->runtime)
    primary->candidate_participant_resolver_factory = resolver_factory;
  if (!has_retained_owner) {
    std::vector<std::shared_ptr<RetainedExecutionHost>> peers;
    peers.reserve(compositions.size());
    for (const auto &composition : compositions) {
      if (composition->runtime != nullptr)
        peers.push_back(composition->runtime);
    }
    if (primary->runtime != nullptr)
      join_retained_execution_host_participants(primary->runtime,
                                                std::move(peers),
                                                resolver_factory);
  } else {
    primary->candidate_participant_resolver_factory = resolver_factory;
  }
  std::vector<core::RuntimeParticipantBinding> physical_bindings;
  physical_bindings.reserve(component_ids.size());
  if (primary->direct_control_motion_binding.has_value())
    physical_bindings.push_back(*primary->direct_control_motion_binding);
  if (primary->direct_control_gripper_binding.has_value())
    physical_bindings.push_back(*primary->direct_control_gripper_binding);
  for (const auto &composition : compositions) {
    if (composition->direct_control_motion_binding.has_value())
      physical_bindings.push_back(*composition->direct_control_motion_binding);
    if (composition->direct_control_gripper_binding.has_value())
      physical_bindings.push_back(*composition->direct_control_gripper_binding);
  }
  primary->target_resolver = make_resolver(std::move(physical_bindings));
  primary->participant_compositions = std::move(compositions);
  // Scene is a cell authority. Its component-relative frames may refer to
  // any installed robot, not just the component selected as this cell's
  // addressed-Kernel root. Keep each engine's local resolver separate, but
  // install one verified cell resolver over every live state source.
  {
    const deployment::FilesystemVerifiedRetainedPlanningModelSource source(
        input.package_root);
    const auto retained_model = source.get_verified(
        deployment::RetainedPlanningModelQuery{
            input.bundle->retained_bundle_id(),
            input.bundle->value().compiled_products.planning_collision_model
                .product_id});
    Require(retained_model.has_value() && input.runtime_unit_id.has_value() &&
                input.collision_shared_model != nullptr,
            "native cell frame resolver has no candidate model or owner");
    auto collected = CollectCellFrameStateSources(*primary, *input.bundle);
    std::vector<RetainedSceneFrameStateSourceInput> state_sources;
    for (const auto &source : collected)
      state_sources.push_back(source.frame_source);
    // The same sources place every component of the cell in each robot's
    // collision checks and planning; a component's state is stale exactly
    // while the host's stream registry classifies it stream-stale.
    primary->cell_model_state_sources = host_detail::CellModelStateSourcesOf(
        collected, input.model_map.kinematic_index(), [health = host_component_stream_health()](
                       const core::ControllableComponentId &component) {
          return health->Watch(component);
        });
    auto cell_frame_resolver = RetainedSceneFrameResolver::create_verified(
        input.collision_shared_model, *input.bundle, input.model_map,
        *retained_model, *input.runtime_unit_id, input.runtime_epoch,
        std::move(state_sources));
    Require(cell_frame_resolver != nullptr,
            "native cell frame resolver could not be built");
    // A component's Program may name a frame on another installed component.
    // Candidate views all use the same verified cell source set. A retained
    // engine is re-sealed only at fenced installation; fresh engines are
    // private and may receive the resolver now.
    const auto install_candidate_resolver = [&](Composition &view) {
      view.scene_frame_resolver = cell_frame_resolver;
      if (input.retained_component_snapshots.contains(
              view.controllable_component_id))
        return;
      if (view.gripper_runtime != nullptr)
        return;
      Require(view.runtime != nullptr &&
                  view.runtime->reference_resolver_proxy != nullptr,
              "native candidate has no frame-resolution owner");
      view.runtime->reference_resolver = cell_frame_resolver;
      view.runtime->reference_resolver_proxy->ReplaceTarget(
          cell_frame_resolver);
    };
    install_candidate_resolver(*primary);
    for (auto &peer : primary->participant_compositions)
      install_candidate_resolver(*peer);
  }
  return with_io_bindings(std::move(primary));
}

// The retained components with a view of their own in `candidate`: an armed
// robot controller's owner rides on its arm member's view, which retains it. Only
// the ones this host keeps (`kept`, sorted): an unchanged component whose
// process is dead is not kept, and this Apply rebuilds it like a replaced one.
[[nodiscard]] std::vector<core::ControllableComponentId>
RetainedComponentIds(
    const HostApplySelection &request, const Composition &candidate,
    const std::vector<core::ControllableComponentId> &kept) {
  const auto carried = MemberCarriedOwnerIds(candidate);
  std::vector<core::ControllableComponentId> ids;
  for (const auto &change : request.component_delta.components) {
    if (change.disposition == deployment::ApplyComponentDisposition::kRetain &&
        !std::binary_search(carried.begin(), carried.end(), change.controllable_component_id) &&
        std::binary_search(kept.begin(), kept.end(), change.controllable_component_id))
      ids.push_back(change.controllable_component_id);
  }
  Require(std::is_sorted(ids.begin(), ids.end()) &&
              std::adjacent_find(ids.begin(), ids.end()) == ids.end(),
          "retained host Apply repeats a component identity");
  return ids;
}

// Read-only: every retained owner of `candidate` is its predecessor's. Runs
// before the Apply touches any installed owner.
void RequireRetainedCandidateOwners(
    const Composition &candidate, const Composition &predecessor,
    const std::vector<core::ControllableComponentId> &retained) {
  const auto old = IndexNativeComponentCompositions(predecessor);
  const auto next = IndexNativeComponentCompositions(candidate);
  // Each view of a retained component (one per gripper target of a tool
  // with several) is its predecessor's view of the same owner.
  for (const auto &component_id : retained) {
    const auto previous = old.equal_range(component_id);
    const auto selected = next.equal_range(component_id);
    Require(selected.first != selected.second &&
                std::distance(previous.first, previous.second) ==
                    std::distance(selected.first, selected.second),
            "retained native owner differs from the planned predecessor");
    for (auto view = selected.first; view != selected.second; ++view) {
      const auto *candidate_view = view->second;
      const auto prior = std::find_if(previous.first, previous.second, [&](const auto &row) {
        return row.second->owner_key() == candidate_view->owner_key();
      });
      Require(prior != previous.second &&
                  prior->second->component_runtime_identity() != nullptr &&
                  prior->second->component_runtime_identity() ==
                      candidate_view->component_runtime_identity() &&
                  (!(candidate_view->runtime || candidate_view->gripper_runtime) ||
                   (candidate_view->scene_frame_resolver != nullptr &&
                    !candidate_view->candidate_component_registrations.empty())),
              "retained native owner differs from the planned predecessor");
    }
  }
}

void ResealRetainedCandidateOwners(
    Composition &candidate, const Composition &predecessor,
    const HostApplySelection &request, const std::vector<core::ControllableComponentId> &retained,
    core::IResourceOperationAdmissionGate &admission_gate) {
  auto next = IndexNativeComponentCompositions(candidate);
  std::vector<const Composition *> views;
  for (const auto &component_id : retained) {
    const auto range = next.equal_range(component_id);
    Require(range.first != range.second, "retained native owner is absent");
    for (auto row = range.first; row != range.second; ++row) views.push_back(row->second);
  }
  for (const auto *selected_view : views) {
    auto &view = *selected_view;
    Require(admission_gate.exact_fence_is_held(
                request.configuration_fence_id,
                request.configuration_fence_scope),
            "retained native component lost the exact parent Apply fence");
    if (IsAdapterOnlyView(view)) continue;  // its adapter is retained as is
    if (!view.runtime && !view.gripper_runtime) {
      Require(view.io_provider_drivers && view.component_runtime_pins,
              "retained I/O component has no actual driver group");
      continue; // Actual leaf rebind belongs to the same installer's Apply barrier.
    }
    auto physical_registrations = view.candidate_component_registrations;
    if (view.gripper_runtime != nullptr) {
      Require(view.runtime == nullptr &&
                  !view.candidate_component_registrations.empty() &&
                  view.direct_control_gripper_binding.has_value(),
              "retained gripper candidate has no exact physical participant");
      std::vector<core::RuntimeParticipantBinding> representatives;
      std::vector<std::optional<core::RuntimeParticipantStopReadiness>> readiness;
      for (const auto& row : physical_registrations) {
        representatives.push_back(row.binding);
        readiness.push_back(row.stop_readiness);
      }
      auto staged = view.gripper_runtime->PrepareRegistrations(representatives, readiness);
      Require(staged.ok(), staged.ok() ? std::string{} : core::ErrorJson(staged.error()));
      const auto primary = std::find_if(staged.value().begin(), staged.value().end(), [&](const auto& row) {
        return row.binding.value() == view.direct_control_gripper_binding->value();
      });
      Require(primary != staged.value().end(), "retained gripper candidate omits its exact primary command");
      const auto channel =
          std::dynamic_pointer_cast<RetainedObservedStateChannel>(
              view.gripper_runtime->state_channel());
      Require(channel != nullptr,
              "retained gripper has no rebindable observed-state owner");
      Require(predecessor.cell_runtime != nullptr &&
                  predecessor.cell_runtime->clock() != nullptr,
              "retained gripper has no stable cell clock");
      const auto rebound = channel->RebindRoute(
          *view.direct_control_gripper_binding,
          predecessor.cell_runtime->clock()->now());
      if (!rebound.ok())
        Fail("retained gripper state route cannot be re-sealed: " +
             core::ErrorJson(rebound.error()));
      const auto installed = view.gripper_runtime->RebindRoute(
          *view.direct_control_gripper_binding, channel,
          primary->stop_readiness);
      if (!installed.ok())
        Fail("retained gripper controller cannot be re-sealed: " +
             core::ErrorJson(installed.error()));
      view.gripper_runtime->AdoptVerifiedRegistrations(std::move(staged.value()));
      continue;
    }
    Require(view.runtime != nullptr &&
                view.direct_control_motion_binding.has_value(),
            "retained motion candidate has no physical owner");
    RetainedExecutionHostResealInput reseal{
        *view.direct_control_motion_binding,
        {},
        view.candidate_control_representatives,
        std::move(physical_registrations),
        {},
        nullptr,
        view.scene_frame_resolver,
        request.configuration_fence_id,
        request.configuration_fence_scope,
        admission_gate};
    auto result = reseal_retained_execution_host_for_apply(*view.runtime,
                                                           std::move(reseal));
    if (!result.ok()) {
      Fail("retained native owner cannot be re-sealed under Apply: " +
           core::ErrorJson(result.error()));
    }
  }
}

void RefreshRetainedCandidateCollision(
    Composition &candidate,
    const HostApplySelection &request, const std::vector<core::ControllableComponentId> &retained,
    core::IResourceOperationAdmissionGate &admission_gate) {
  // The retained components' views: one per gripper target of a tool with
  // several.
  std::multimap<core::ControllableComponentId, Composition *> selected;
  std::set<std::pair<core::ControllableComponentId, std::string>> owners{candidate.owner_key()};
  selected.emplace(candidate.controllable_component_id, &candidate);
  for (auto &component : candidate.participant_compositions) {
    Require(component != nullptr && owners.insert(component->owner_key()).second,
            "retained native collision candidate repeats an owner");
    selected.emplace(component->controllable_component_id, component.get());
  }
  std::vector<std::multimap<core::ControllableComponentId, Composition *>::iterator> retained_views;
  for (const auto &component_id : retained) {
    const auto range = selected.equal_range(component_id);
    if (range.first == range.second) retained_views.push_back(selected.end());
    for (auto row = range.first; row != range.second; ++row) retained_views.push_back(row);
  }
  for (const auto found : retained_views) {
    Require(found != selected.end() &&
                found->second->component_runtime_identity() != nullptr,
            "retained native collision owner is absent");
    auto &view = *found->second;
    // A standalone gripper has no planner or collision-engine resources to
    // reconfigure. Its geometry changes through the Scene projection below.
    if (view.gripper_runtime != nullptr || (!view.runtime && view.io_provider_drivers) ||
        IsAdapterOnlyView(view))
      continue;
    auto &runtime = *view.runtime;
    Require(runtime.participant_engine != nullptr &&
                view.candidate_collision_publisher != nullptr &&
                view.candidate_collision_model != nullptr &&
                view.candidate_runtime_collision_engine != nullptr,
            "retained native candidate collision resources are incomplete");
    core::CollisionPipelineResourceOwners owners{
        view.candidate_collision_publisher,
        view.candidate_runtime_collision_engine,
        view.candidate_validation_collision_engines,
        view.candidate_lookahead_collision_engines};
    auto installed = runtime.participant_engine
                         ->replace_collision_resources_under_apply_fence(
                             request.configuration_fence_id,
                             request.configuration_fence_scope, admission_gate,
                             std::move(owners));
    if (!installed.ok())
      Fail("retained native collision refresh failed: " +
           core::ErrorJson(installed.error()));
    auto readback = runtime.participant_engine->collision_resource_set_readback();
    const auto candidate_policy =
        view.candidate_collision_publisher->collision_policy_snapshot();
    Require(readback.ok() && readback.value() == installed.value() &&
                readback.value().resources.snapshot_publisher ==
                    view.candidate_collision_publisher &&
                readback.value().resources.runtime_monitor_engine ==
                    view.candidate_runtime_collision_engine &&
                readback.value().resources.validation_engines ==
                    view.candidate_validation_collision_engines &&
                readback.value().resources.runtime_lookahead_engines ==
                    view.candidate_lookahead_collision_engines &&
                candidate_policy.has_value() &&
                readback.value().coordinator_policy_snapshot != nullptr &&
                *readback.value().coordinator_policy_snapshot ==
                    *candidate_policy,
            "retained native collision readback differs from the candidate");
    runtime.collision_publisher = view.candidate_collision_publisher;
    runtime.collision_shared_model = view.candidate_collision_model;
    runtime.geometric_contact_scene_cache =
        view.candidate_geometric_contact_scene_cache;
    runtime.runtime_collision_engine =
        view.candidate_runtime_collision_engine;
    runtime.validation_collision_engines =
        view.candidate_validation_collision_engines;
    runtime.lookahead_collision_engines =
        view.candidate_lookahead_collision_engines;
  }
}

// A retained controller keeps its identities (controller, Kernel, planner
// client, observed sources) but every model-dependent computation follows the
// candidate's whole-cell planning model: the worker's base model, the
// in-process scene with its kinematics, validator and collision projector,
// and each model-backed state projector; a motion controller's planner and
// Kernel also take the candidate's planner settings (seed, collision step,
// collision rules). The candidate composition owns the
// stage whose files the replacement worker loads. Collision resources were
// installed just before; this completes one coherent model generation and
// reads it back before admission can reopen. A failure is rethrown as the
// Apply failure; nothing is restored and the fence keeps admission closed.
void RefreshRetainedCandidateModels(
    Composition &candidate,
    const HostApplySelection &request, const std::vector<core::ControllableComponentId> &retained,
    core::IResourceOperationAdmissionGate &admission_gate,
    core::IClock &clock) {
  // The retained components' views: one per gripper target of a tool with
  // several.
  std::multimap<core::ControllableComponentId, Composition *> selected;
  std::set<std::pair<core::ControllableComponentId, std::string>> owners{candidate.owner_key()};
  selected.emplace(candidate.controllable_component_id, &candidate);
  for (auto &component : candidate.participant_compositions) {
    Require(component != nullptr && owners.insert(component->owner_key()).second,
            "retained native model candidate repeats an owner");
    selected.emplace(component->controllable_component_id, component.get());
  }
  std::vector<std::multimap<core::ControllableComponentId, Composition *>::iterator> retained_views;
  for (const auto &component_id : retained) {
    const auto range = selected.equal_range(component_id);
    if (range.first == range.second) retained_views.push_back(selected.end());
    for (auto row = range.first; row != range.second; ++row) retained_views.push_back(row);
  }
  for (const auto found : retained_views) {
    Require(found != selected.end(),
            "retained native model owner is absent");
    auto &view = *found->second;
    Require(admission_gate.exact_fence_is_held(
                request.configuration_fence_id,
                request.configuration_fence_scope),
            "retained native model refresh lost the exact parent Apply fence");
    if (view.gripper_runtime != nullptr) {
      if (view.candidate_tool_state_projector == nullptr)
        continue;
      const auto channel =
          std::dynamic_pointer_cast<RetainedObservedStateChannel>(
              view.gripper_runtime->state_channel());
      const auto *backend = view.gripper_runtime->backend();
      Require(channel != nullptr && backend != nullptr,
              "retained gripper has no model-backed observed-state owner");
      Require(backend
                      ->get_gripper_status(view.gripper_runtime->binding()
                                               .value()
                                               .command_target_id.value())
                      .state != core::GripperCommandState::kExecuting,
              "retained gripper has active command work during model refresh");
      const auto replaced = channel->ReplaceKinematicProjector(
          view.candidate_tool_state_projector, clock.now());
      if (!replaced.ok())
        Fail("retained gripper rejected the candidate cell model: " +
             core::ErrorJson(replaced.error()));
      Require(channel->kinematic_projector() ==
                  view.candidate_tool_state_projector,
              "retained gripper does not read back the candidate model");
      view.candidate_tool_state_projector.reset();
      continue;
    }
    Require(view.candidate_planner_model.has_value() ==
                (view.candidate_model_generation != nullptr),
            "retained native model candidate is incomplete");
    if (view.candidate_planner_settings.has_value()) {
      // Planner settings are cell context: the retained planner and Kernel
      // take the candidate's.
      Require(view.runtime != nullptr && view.runtime->planner != nullptr &&
                  view.runtime->participant_engine != nullptr,
              "retained native planner has no settings owner");
      const auto settings = view.runtime->planner->ReplaceRetainedSettings(
          PlannerComputerConfig(*view.candidate_planner_settings));
      if (!settings.ok())
        Fail("retained native planner rejected the candidate planner settings: " +
             core::ErrorJson(settings.error()));
      Require(view.target_resolver != nullptr,
              "retained native planner has no collision-rule resolver");
      auto cell_collision_rules = view.target_resolver->ResolveCellCollisionRules(
          view.candidate_planner_settings->collision_rules);
      if (!cell_collision_rules.ok())
        Fail("retained native Kernel rejected the candidate collision rules: " +
             core::ErrorJson(cell_collision_rules.error()));
      view.runtime->participant_engine->set_collision_rules(
          std::move(cell_collision_rules.value()));
      view.runtime->participant_engine->set_collision_check_fresh_plans(
          view.candidate_planner_settings->collision_check_fresh_plans);
      view.candidate_planner_settings.reset();
    }
    if (!view.candidate_planner_model.has_value())
      continue;
    Require(view.runtime != nullptr && view.runtime->planner != nullptr &&
                view.stage != nullptr &&
                view.candidate_planner_model->urdf_path ==
                    view.stage->loader_urdf_path(),
            "retained native planner has no staged candidate model");
    const auto replaced =
        view.runtime->planner->ReplaceRetainedModel(*view.candidate_planner_model);
    if (!replaced.ok())
      Fail("retained native planner rejected the candidate planning model: " +
           core::ErrorJson(replaced.error()));
    const auto refreshed = refresh_retained_execution_host_model_for_apply(
        *view.runtime,
        RetainedExecutionHostModelRefreshInput{
            view.candidate_model_generation, request.configuration_fence_id,
            request.configuration_fence_scope, admission_gate});
    if (!refreshed.ok())
      Fail("retained native model consumers rejected the candidate cell "
           "model: " +
           core::ErrorJson(refreshed.error()));
    view.candidate_planner_model.reset();
    view.candidate_model_generation.reset();
  }
}


[[nodiscard]] std::vector<core::RuntimeParticipantBinding>
PhysicalControlBindings(const Composition &composition) {
  std::vector<core::RuntimeParticipantBinding> physical_bindings;
  if (composition.runtime != nullptr) {
    physical_bindings =
        RetainedComponentOwner(composition.runtime).physical_bindings();
  } else if (composition.gripper_runtime != nullptr) {
    physical_bindings = RetainedComponentOwner(
                            composition.gripper_runtime)
                            .physical_bindings();
  }
  for (const auto &participant : composition.participant_compositions) {
    auto nested = PhysicalControlBindings(*participant);
    physical_bindings.insert(physical_bindings.end(),
                             std::make_move_iterator(nested.begin()),
                             std::make_move_iterator(nested.end()));
  }
  return physical_bindings;
}

[[nodiscard]] std::vector<core::RuntimeParticipantExecutionRegistration>
NativeCellComponentRegistrations(const Composition &cell) {
  std::vector<core::RuntimeParticipantExecutionRegistration> result;
  std::set<std::pair<core::ControllableComponentId, std::string>> owners;
  const auto append = [&](const Composition &view) {
    Require(owners.insert(view.owner_key()).second,
            "native cell repeats a component registration owner");
    auto rows = view.component_registrations();
    Require(!rows.empty() || (view.io_provider_drivers &&
                !view.io_provider_drivers->empty()) || IsAdapterOnlyView(view),
            "native cell component has no qualified execution/input owner");
    for (auto &row : rows) {
      row.motion_takeover_preparation_budget_s =
          row.binding.value().capability_id.value() ==
                  "execution.trajectory.execute"
              ? cell.bundle->value().motion_takeover_preparation_budget_s
              : std::nullopt;
      row.motion_takeover_planning_budget_s =
          row.binding.value().capability_id.value() ==
                  "execution.trajectory.execute"
              ? cell.bundle->value().motion_takeover_planning_budget_s
              : std::nullopt;
    }
    result.insert(result.end(), std::make_move_iterator(rows.begin()),
                  std::make_move_iterator(rows.end()));
  };
  append(cell);
  for (const auto &participant : cell.participant_compositions) {
    Require(participant != nullptr, "native cell has a missing component owner");
    append(*participant);
  }
  return result;
}

/// The Kernel's Stop listener (stop state model PD-2): every new Stop event
/// interrupts the component actions it names ("Reset position" can move a
/// robot). Called by the accepting thread after the Kernel's locks are
/// released. It lives longer than the Kernel it is installed in; `runtime` is
/// set once before installation.
struct ComponentActionStopListener final : core::IStopListener {
  std::weak_ptr<HostComponentRuntime> runtime;

  void OnStopAccepted(const core::StopComponentInterrupts &interrupts) noexcept override {
    if (const auto owner = runtime.lock()) owner->InterruptActions(interrupts);
  }
  /// OD-452: forward the components' next state reports even when unchanged.
  void OnStopUnconfirmed(const core::StopComponentInterrupts &components) noexcept override {
    if (const auto owner = runtime.lock()) owner->ForwardNextStates(components);
  }
};

struct ComponentStreamBridgeSlot final {
  std::weak_ptr<ros2_control_execution::Ros2TransportResources> owner;
  std::weak_ptr<void> bridge;
};

struct GenericIoRecoveryAttempt final {
  std::atomic<bool> started{false};
};

struct GenericIoFaultState final {
  std::atomic<std::shared_ptr<ros2_control_execution::Ros2TransportResources>> authoritative_owner;
  std::atomic<std::shared_ptr<const core::Fault>> fault;
  std::atomic<std::shared_ptr<GenericIoRecoveryAttempt>> attempt;
  std::atomic<std::shared_ptr<CompositionIoOwnerRecoverySnapshot>> rebuilt_snapshot;
  std::atomic<std::shared_ptr<ros2_control_execution::Ros2TransportResources>> rebuilt_owner;
};

/// A failed ROS transport owner's component fault (fault_ros_transport_failed,
/// Recover) from its fault snapshot (executor_fault(), read once): the typed
/// cause, outside text (already cut and marked) and reason as the owner
/// recorded them (C18); none of them without a snapshot.
[[nodiscard]] core::Fault TransportFault(std::optional<core::ErrorDTO> failure) {
  core::Fault fault;
  fault.code = core::FaultCode::kRosTransportFailed;
  fault.clearable = true;
  fault.operator_action = core::FaultOperatorAction::kRecover;
  if (failure) {
    if (failure->reason) fault.reason = *failure->reason;
    if (failure->external_text) fault.external_text = std::move(*failure->external_text);
    if (failure->cause) fault.cause = std::move(*failure->cause);
  }
  return fault;
}

void PublishGenericIoFault(
    const std::shared_ptr<ros2_control_execution::Ros2TransportResources> &owner,
    const std::shared_ptr<GenericIoFaultState> &state,
    const std::shared_ptr<RetainedObservationWake> &wake) noexcept {
  try {
    if (!owner || !state || state->authoritative_owner.load() != owner) return;
    auto failure = owner->executor_fault();
    if (!failure) return;
    auto fault = TransportFault(std::move(failure));
    fault.since_ns = WallClock{}.now();
    state->fault.store(std::make_shared<const core::Fault>(std::move(fault)));
    if (wake) wake->notify();
  } catch (...) {
    // The observer runs on the failed executor and cannot propagate.
  }
}

void InstallGenericIoFaultObserver(
    const std::shared_ptr<ros2_control_execution::Ros2TransportResources> &owner,
    const std::shared_ptr<GenericIoFaultState> &state,
    const std::shared_ptr<RetainedObservationWake> &wake) {
  const std::weak_ptr weak_owner = owner;
  const std::weak_ptr weak_state = state;
  owner->set_executor_fault_observer([weak_owner, weak_state, wake](std::string_view) noexcept {
    PublishGenericIoFault(weak_owner.lock(), weak_state.lock(), wake);
  });
}

// Paused resource construction precedes Kernel registration. The caller
// holds the same existing Apply/composition mutation pin as installation.
void PrepareCompositionIoResources(Composition &composition,
    RetainedCellRuntime &cell,
    std::shared_ptr<ros2_control_execution::Ros2TransportResources> &shared_transport,
    ComponentStreamBridgeSlot &bridge_slot,
    const std::shared_ptr<GenericIoFaultState> &fault_state,
    const std::shared_ptr<RetainedObservationWake> &observation_wake,
    const ros2_control_execution::Ros2TransportResources::ContextProvider &ros_context_provider,
    const ComponentAdapterRegistry &adapter_registry,
    const std::shared_ptr<ros2_control_execution::SignalRecorder> &signal_recorder,
    const IoAnomalyReporting &anomaly_reporting,
    std::span<const CompositionIoResourcePredecessor> existing = {}) {
  const auto rows = deployment::ResolveRetainedIoSignalCatalog(composition.bundle->value().cell_graph);
  Require(rows.ok(), "retained I/O source configuration is invalid");
  if (std::any_of(rows.value().begin(), rows.value().end(), [](const auto &row) {
        return row.provider.profile == "geometric_contact";
      }))
    composition.cell_frame_state_sources = CollectCellFrameStateSources(
        composition, *composition.bundle, true);
  const auto &domains = composition.bundle->value().cell_graph.control_domains;
  const bool stream_observer = std::any_of(domains.begin(), domains.end(), [](const auto &domain) {
    if (!domain.provider()) return false;
    const auto &manifest = domain.provider()->provider_manifest_id.value();
    return manifest == "manyforge.provider.pose_source" ||
           manifest == "manyforge.provider.ai_model";
  });
  const bool needs_ros = stream_observer ||
      std::any_of(rows.value().begin(), rows.value().end(), [](const auto &row) {
    return row.provider.profile == "ros_bool" ||
           row.provider.profile == "ros_set_bool" ||
           row.provider.profile == "ros2_control_gpio";
  });
  auto transport = shared_transport;
  const bool created_transport = needs_ros && !transport;
  if (created_transport) {
    transport = ros2_control_execution::Ros2TransportResources::create(
        "manyforge_generic_io", "/", 1U, ros_context_provider);
    // OD-66: interrupt inputs run on this owner's time-critical thread.
    transport->enable_time_critical_callbacks();
    InstallGenericIoFaultObserver(transport, fault_state, observation_wake);
  }
  composition.io_transport = transport;
  const auto prepared = PrepareCompositionIoProviderResources(composition, cell,
      transport ? transport->node() : nullptr, existing, transport, &adapter_registry,
      signal_recorder, anomaly_reporting);
  if (!prepared.ok())
    throw core::TypedError(prepared.error());
  if (stream_observer) {
    if (auto failure = transport->executor_fault())
      throw core::TypedError(HostProducer(std::move(*failure)));
    // The slot belongs to this host and is protected by the existing
    // composition mutation pin. A bridge can only be reused with the exact
    // transport whose node owns its subscription.
    auto bridge = bridge_slot.owner.lock() == transport ? bridge_slot.bridge.lock() : nullptr;
    if (!bridge) {
      bridge = InstallComponentStreamSampleBridge(
          transport->node(), host_component_stream_health(), transport);
      bridge_slot.owner = transport;
      bridge_slot.bridge = bridge;
    }
    composition.component_stream_sample_bridge = std::move(bridge);
  }
  if (created_transport) {
    transport->start();
    fault_state->authoritative_owner.store(transport);
    if (transport->executor_failure_started())
      PublishGenericIoFault(transport, fault_state, observation_wake);
    // Publish only a successfully prepared, running host transport. Later
    // compositions reuse its executor without starting it a second time.
    shared_transport = std::move(transport);
  }
}

// Candidate resources may acquire real samples before successful Apply, but
// the active Kernel service/catalog changes only at the terminal owner commit.
void InstallCompositionIoSignals(
    host_detail::ExecutionProduct &composition, RetainedCellRuntime &cell,
    const core::ConfigurationFenceStatusQueryDTO *held_fence = nullptr,
    const core::CellAdmissionClaimDTO *actual_parent = nullptr) {
  Require((held_fence == nullptr) == (actual_parent == nullptr),
          "global candidate installation lost its exact Apply parent");
  const auto candidate = composition.io_signal_runtime
      ? composition.io_signal_runtime->service() : nullptr;
  const core::IoRuleAppliedContextDTO context{
      composition.publication_generation,
      composition.bundle->retained_bundle_id(),
      composition.bundle->value().cell_graph.graph_revision};
  Require(!composition.compiled_global_io_rules ||
              !composition.compiled_waiting_global_io_rules,
          "global candidate has two compiled products");
  const bool same_catalog =
      candidate && composition.compiled_global_io_rules &&
      composition.io_signal_service == candidate &&
      composition.compiled_global_io_rules->context
              .active_publication_generation ==
          context.active_publication_generation &&
      composition.compiled_global_io_rules->context.retained_bundle_id ==
          context.retained_bundle_id &&
      composition.compiled_global_io_rules->context.graph_revision ==
          context.graph_revision;
  const bool same_waiting =
      !candidate && !composition.program && !composition.program_binding &&
      !composition.compiled_global_io_rules &&
      composition.compiled_waiting_global_io_rules &&
      composition.io_signal_service == candidate &&
      composition.compiled_waiting_global_io_rules->context == context;
  if (!same_catalog && !same_waiting) {
    const auto compiled = CompileGlobalIoRuleCatalog(
        context, *composition.bundle, composition.program.get(),
        composition.program_binding.get(), candidate);
    Require(compiled.ok(),
            "actual global rule compilation failed: " +
                (compiled.ok() ? std::string{} : core::ErrorJson(compiled.error())));
    composition.compiled_global_io_rules = compiled.value().catalog;
    composition.compiled_waiting_global_io_rules =
        compiled.value().waiting_for_program;
  } else if (same_catalog) {
    const auto actual = candidate->RuleServiceConfiguration();
    Require(
        actual.ok() &&
            actual.value().catalog_generation ==
                composition.compiled_global_io_rules->context
                    .catalog_generation,
        "retained global compiler product lost its actual service identity");
  }
  if (held_fence) {
    const auto staged = cell.addressed_kernel().StageGlobalIoRuleCatalog(
        context, composition.compiled_global_io_rules, candidate, *held_fence,
        *actual_parent, composition.compiled_waiting_global_io_rules);
    Require(staged.ok(),
            "stable Kernel rejected actual staged global rules: " +
                (staged.ok() ? std::string{} : core::ErrorJson(staged.error())));
  }
  if (composition.io_signal_runtime && composition.io_signal_service != candidate)
    composition.io_signal_runtime->Start();
  composition.io_signal_service = candidate;
}

// Capture the same immutable sealed product as normal participant resolution.
// The inventory is supplied by the actual stable-cell publication each time;
// authored direct I/O IDs grant nothing unless that actual output is composed.
[[nodiscard]] RetainedRuntimeParticipantResolverFactory
NativeCellParticipantResolverFactory(const Composition &cell) {
  Require(cell.target_resolver != nullptr,
          "native cell has no product-backed participant resolver");
  std::vector<core::ProgramBindingId> direct_io;
  for (const auto &binding : cell.direct_control_io_program_bindings)
    direct_io.push_back(binding->program_binding_id());
  return [resolver = cell.target_resolver, direct_io = std::move(direct_io)](
             std::vector<core::RuntimeParticipantBinding> current) {
    auto intrinsic = direct_io;
    std::erase_if(intrinsic, [&](const auto &id) {
      return std::none_of(current.begin(), current.end(), [&](const auto &row) {
        return row.value().program_binding_id == id;
      });
    });
    auto product = resolver->WithComposedParticipants(std::move(current),
                                                     std::move(intrinsic));
    return RetainedRuntimeParticipantResolver{
        [product](const core::OperationIntentDTO &operation, std::size_t index,
                  const core::ProgramRunResolutionContext &held_run) {
          return product->ResolveExecutionParticipant(operation, index, held_run);
        }};
  };
}

[[nodiscard]] core::RuntimeParticipantAdmissionResolver
NativeCellParticipantResolver(
    const Composition &cell,
    const std::vector<core::RuntimeParticipantExecutionRegistration>
        &registrations,
    RetainedRuntimeParticipantResolverFactory *staged_factory = nullptr) {
  auto factory = NativeCellParticipantResolverFactory(cell);
  std::vector<core::RuntimeParticipantBinding> current;
  for (const auto &row : registrations) current.push_back(row.binding);
  auto resolver = make_retained_cell_kernel_participant_resolver(
      factory(std::move(current)), registrations);
  if (staged_factory) staged_factory->swap(factory);
  return resolver;
}

// Caller retains the same composition/install exclusion from exact Kernel
// publication through adoption, before any command access.
// Core locks have returned; the native method takes only its existing route
// mutex. All factory allocation preceded publication; adoption swaps it.
void AdoptNativeCellParticipantResolverFactory(
    Composition &cell, RetainedRuntimeParticipantResolverFactory &&factory) {
  if (cell.runtime)
    cell.runtime->AdoptVerifiedParticipantResolverFactory(std::move(factory));
}

[[nodiscard]] std::vector<core::RuntimeParticipantBinding>
CellControlBindingRepresentatives(const Composition &composition) {
  auto representatives =
      composition.candidate_control_representatives.empty()
          ? (composition.runtime != nullptr
                 ? composition.runtime->control_binding_representatives
                 : composition.gripper_runtime
                     ? std::vector<core::RuntimeParticipantBinding>{composition.gripper_runtime->binding()}
                     : std::vector<core::RuntimeParticipantBinding>{})
          : composition.candidate_control_representatives;
  for (const auto &participant : composition.participant_compositions) {
    auto nested = CellControlBindingRepresentatives(*participant);
    representatives.insert(representatives.end(),
                           std::make_move_iterator(nested.begin()),
                           std::make_move_iterator(nested.end()));
  }
  return representatives;
}

/// The route publication owner of a cell without an arm runtime (the
/// gripper-only cell port): the first gripper is the root, the others its
/// peers by domain. A reconciled publication replaces the gripper's rows in
/// the cell's installed registration set and resolves participants with the
/// current product's resolver. None without a gripper.
[[nodiscard]] std::shared_ptr<RetainedGripperRoutePublicationOwner>
MakeGripperOnlyCellRouteOwner(std::vector<std::shared_ptr<RetainedGripperRuntime>> grippers,
                              RetainedCellRuntime &cell,
                              const ExecutionCompositionAccess &access) {
  if (grippers.empty()) return nullptr;
  auto candidate = [&cell, &access](const auto &, const auto &replacements) {
    using Result = core::Result<RetainedGripperRoutePublicationOwner::KernelCandidate>;
    auto rows = cell.participant_registrations();
    for (const auto &row : replacements) {
      const auto &next = row.binding.value();
      const auto found = std::find_if(rows.begin(), rows.end(), [&](const auto &before) {
        const auto &value = before.binding.value();
        return before.engine == row.engine && value.control_path && next.control_path &&
               value.controllable_component_id == next.controllable_component_id &&
               value.command_target_id == next.command_target_id &&
               value.capability_id == next.capability_id &&
               value.control_path->control_binding_id == next.control_path->control_binding_id;
      });
      if (found == rows.end())
        return Result::Err(core::MakeError(
            "missing_reference", core::ErrorReason::gripper_route_candidate_unregistered));
      *found = row;
    }
    // `open_routes` holds the composition lock, so `current` is installed.
    std::vector<core::RuntimeParticipantBinding> composed;
    for (const auto &row : rows) composed.push_back(row.binding);
    auto resolver = make_retained_cell_kernel_participant_resolver(
        NativeCellParticipantResolverFactory(*access.current)(std::move(composed)), rows);
    return Result::Ok({std::move(rows), std::move(resolver), {}});
  };
  std::map<core::ControlDomainId, std::shared_ptr<RetainedGripperRoutePublicationOwner>> peers;
  std::shared_ptr<RetainedGripperRoutePublicationOwner> root;
  for (auto &gripper : grippers) {
    const auto domain = gripper->binding().value().control_path->control_domain_id;
    auto owner = std::make_shared<RetainedGripperRoutePublicationOwner>(
        std::move(gripper), cell.clock(), cell.addressed_kernel(), candidate, &cell);
    if (!root) root = std::move(owner);
    else peers.emplace(domain, std::move(owner));
  }
  root->BindParticipantPeers(root, std::move(peers));
  return root;
}

void ConfigureProgramResetPositionAccess(ExecutionCompositionAccess& access,
                                        const core::ApplicationStartId application_start_id) {
  // Callers install callbacks before ingress. Component states come from the
  // cell's component runtime, never a second lifecycle owner.
  access.reset_robot_position_capability = [&access](Composition& composition) {
    using Result = core::Result<ProgramResetPositionCapability>;
    try {
      const auto components = CaptureMockResetPositionComponents(
          composition, access.component_runtime->Read().states, false);
      // The refusal's reason names why (program_reset_position_unavailable
      // carries it); a code without a reason names itself.
      if (!components.ok()) {
        const auto& refused = components.error();
        return Result::Ok({false, refused.reason ? std::string(link::EnumNameErrorReason(*refused.reason))
                                                 : refused.code});
      }
      // OD-219: the Kernel's own refusal of the move back, as its typed code.
      if (const auto* kernel = composition.active_addressed_kernel())
        if (auto refusal = kernel->program_reset_position_disk_refusal())
          return Result::Ok({false, std::move(refusal->code)});
      return Result::Ok({true, std::nullopt});
    } catch (const std::exception& error) {
      return Result::Ok({false, std::string("Position reset capability is unavailable: ") + error.what()});
    }
  };
  access.reset_robot_position = [application_start_id, &access](Composition& composition,
      const ProgramResetPositionRequest& request)
      -> core::Result<ExecutionCompositionAccess::ResetRobotPositionEffect> {
    using Result = core::Result<ExecutionCompositionAccess::ResetRobotPositionEffect>;
    // The reset writer's state changes while the effect runs; the command's
    // caller marks F19 once the composition lock is released (OD-456,
    // ResetCapabilityMarkAfterUnlock).
    try {
      auto captured = AdmitMockResetPosition(composition, access.component_runtime->Read().states,
                                             request, application_start_id);
      if (!captured.ok()) return Result::Err(captured.error());
      return Result::Ok([captured = std::move(captured.value())](const std::stop_token stop_token) {
        try {
          return RunMockResetPosition(captured, stop_token);
        } catch (const std::exception& error) {
          return core::Result<void>::Err(ResetPositionEffectException(error));
        }
      });
    } catch (const std::exception& error) {
      return Result::Err(ResetPositionEffectException(error));
    }
  };
}

/// History's record of a component running without its measured state.
void ReportMeasuredSourceUnavailable(const std::string &component, core::ErrorDTO cause) noexcept {
  link::ErrorDetailsComponentReferenceT details;
  details.component_id = component;
  RecordHostCondition("measured_source:" + component,
                  core::MakeError("configured_robot_measured_state_unavailable",
                                  core::ErrorReason::measured_source_missing, std::move(details)),
                  core::LogSeverity::kWarning, std::move(cause));
}

// A gripper-only component's measured source. Missing measurement is reported,
// never an Apply or Enable failure.
void PrepareGripperMeasuredSource(const core::ControllableComponentId &component,
                                  const Composition &view) {
  const auto prepared = view.gripper_runtime->PrepareCurrentMeasuredSources();
  if (!prepared.ok()) ReportMeasuredSourceUnavailable(component.value(), prepared.error());
}

/// Enable publishes a gripper-only component's route, and that route re-seal
/// drops its measured association (RetainedGripperRuntime::RebindRoute); stage
/// the producer for the new route, as an arm's route publication does.
void PrepareGripperMeasuredSourceAfterRouteOpen(
    const Composition &composition, const core::ControllableComponentId &component) noexcept {
  try {
    const auto views = IndexNativeComponentCompositions(composition);
    const auto [first, last] = views.equal_range(component);
    for (auto found = first; found != last; ++found)
      if (found->second && !found->second->runtime && found->second->gripper_runtime)
        PrepareGripperMeasuredSource(component, *found->second);
  } catch (...) {
    ReportMeasuredSourceUnavailable(component.value(), host_detail::CaughtCause());
  }
}

void PrepareInstalledMeasuredSourcesAfterContext(const Composition &composition) noexcept {
  try {
    for (const auto &[component, view] : IndexNativeComponentCompositions(composition)) {
      if (!view) continue;
      if (!view->runtime && view->gripper_runtime) {
        PrepareGripperMeasuredSource(component, *view);
        continue;
      }
      if (!view->runtime) continue;
      const auto bindings = RetainedComponentOwner(view->runtime).physical_bindings();
      const bool has_geometry = std::any_of(bindings.begin(), bindings.end(),
          [](const auto &binding) {
        return std::any_of(binding.value().resources.begin(), binding.value().resources.end(),
                           [](const auto &resource) { return resource.source_joint_name.has_value(); });
      });
      if (has_geometry) {
        // Stage only after the existing context factory qualified its closure.
        // Missing measurement does not add Apply/lifecycle admission rules.
        const auto prepared = view->runtime->PrepareCurrentMeasuredSources();
        if (!prepared.ok()) ReportMeasuredSourceUnavailable(component.value(), prepared.error());
      }
    }
  } catch (...) {
    // This new optional measurement preparation must not convert an already
    // qualified context into an Apply failure. Existing capture stays absent.
    ReportMeasuredSourceUnavailable({}, host_detail::CaughtCause());
  }
}

struct ManagedBundleAtPinnedRoot final {
  std::shared_ptr<const deployment::RetainedBundle> bundle;
  std::filesystem::path package_root;
};

/// Resolve an exact retained bundle from the two directory descriptors pinned
/// for this managed child. The selected package root has precedence; the
/// activation root is only the explicitly supplied fallback, never an
/// ambient filesystem search path.
[[nodiscard]] std::optional<ManagedBundleAtPinnedRoot>
LoadManagedBundleAtPinnedRoot(
    const ManagedRuntimeChildConfig &config,
    const core::RetainedBundleId &retained_bundle_id) {
  const std::array<std::filesystem::path, 2U> roots{
      config.package_root, config.program_artifact_root};
  for (std::size_t index = 0U; index < roots.size(); ++index) {
    const auto &root = roots[index];
    if (root.empty() || (index == 1U && root == roots.front())) continue;
    const deployment::FilesystemVerifiedRetainedBundleSource source(root);
    auto bundle = source.get_verified(retained_bundle_id);
    if (bundle != nullptr)
      return ManagedBundleAtPinnedRoot{std::move(bundle), root};
  }
  return std::nullopt;
}

[[nodiscard]] std::filesystem::path ManagedProgramArtifactRoot(
    const ManagedRuntimeChildConfig &config,
    const std::filesystem::path &selected_package_root) {
  return config.program_artifact_root == selected_package_root
             ? std::filesystem::path{}
             : config.program_artifact_root;
}

[[nodiscard]] int ManagedPackageRootDescriptor(
    const ManagedRuntimeChildConfig &config,
    const std::filesystem::path &selected_package_root) {
  if (selected_package_root == config.package_root) {
    return config.package_root_fd;
  }
  if (!config.program_artifact_root.empty() &&
      selected_package_root == config.program_artifact_root) {
    return config.program_artifact_root_fd;
  }
  Fail("managed candidate package root is not one of the pinned descriptors");
}

// The zero-component path uses the same actual sealed products and source
// service as a physical composition, without manufacturing a component owner.
[[nodiscard]] std::shared_ptr<host_detail::ExecutionProduct>
BuildManagedLogicalExecutionProduct(
    const ManagedRuntimeChildConfig &config,
    std::shared_ptr<const deployment::RetainedBundle> bundle,
    const std::filesystem::path &package_root,
    const core::ProjectionRevisionDTO &projection,
    core::ActiveBundlePublicationGeneration publication,
    const core::NamedApplyPublicationTransactionDTO &origin,
    const std::optional<component_manager::HostApplyProgramSelection> &program,
    const std::shared_ptr<core::IClock> &clock,
    const std::shared_ptr<core::IScheduler> &scheduler) {
  Require(bundle && bundle->value().cell_graph.controllable_components.empty() &&
              bundle->retained_bundle_id() == projection.retained_bundle_id &&
              bundle->value().cell_graph.graph_revision == projection.graph_revision,
          "logical cell product is not the exact zero-component selection");
  const auto &maps = bundle->value().compiled_products.symbol_role_maps;
  Require(maps.size() <= 1U,
          "logical cell product has ambiguous retained model maps");
  std::optional<deployment::VerifiedRetainedModelMap> map;
  if (!maps.empty()) {
    const deployment::FilesystemVerifiedRetainedModelMapSource source(package_root);
    map = source.get_verified({bundle->retained_bundle_id(), maps.front().product_id});
    Require(map.has_value(), "logical cell retained model map is absent or invalid");
  }
  const auto selected = detail::LoadSelectedProgramProducts(
      program, *bundle, map ? &*map : nullptr, package_root,
      ManagedProgramArtifactRoot(config, package_root));
  Require(selected.ok(), "logical cell Program products are unavailable: " +
                            (selected.ok() ? std::string{} : core::ErrorJson(selected.error())));
  auto product = std::make_shared<host_detail::ExecutionProduct>(
      std::move(bundle), selected.value().program, selected.value().binding,
      projection, publication);
  product->origin_named_apply = origin;
  const auto keys = CompiledProgramBlackboardKeyCapacity(*product);
  Require(keys.ok(), "logical cell blackboard union cannot be compiled");
  if (keys.value() > 0U)
    product->io_signal_runtime = HostIoSignalRuntime::Create(
        publication.value(), {}, clock, scheduler, keys.value());
  return product;
}

[[nodiscard]] std::optional<ManagedBundleAtPinnedRoot>
LoadExactManagedCandidateBundle(const ManagedRuntimeChildConfig &config,
                                const HostApplySelection &request) {
  auto selected = LoadManagedBundleAtPinnedRoot(
      config, request.candidate_projection_revision.retained_bundle_id);
  Require(selected.has_value() &&
              selected->bundle->value().cell_graph.cell_id == core::CellId(config.cell_id) &&
              selected->bundle->value().cell_graph.graph_revision ==
                  request.candidate_projection_revision.graph_revision,
          "managed selected retained bundle identity differs");
  return selected;
}

struct ManagedBootstrapStopProduct final {
  std::vector<core::ResourceId> resource_inventory;
  bool requires_physical_composition{};
};

[[nodiscard]] ManagedBootstrapStopProduct LoadManagedBootstrapStopProduct(
    const ManagedRuntimeChildConfig &config,
    const core::RetainedBundleId &retained_bundle_id,
    const core::GraphRevision &graph_revision) {
  const auto selected =
      LoadManagedBundleAtPinnedRoot(config, retained_bundle_id);
  Require(selected.has_value() && selected->bundle != nullptr &&
              selected->bundle->value().cell_graph.cell_id ==
                  core::CellId(config.cell_id) &&
              selected->bundle->retained_bundle_id() == retained_bundle_id &&
              selected->bundle->value().cell_graph.graph_revision ==
                  graph_revision,
          "managed bootstrap Stop policy differs from the retained product");

  std::set<core::ResourceId> resources;
  for (const auto &binding :
       selected->bundle->value().cell_graph.control_bindings) {
    if (binding.provider_runtime_unit_id.value() != config.runtime_unit_id)
      continue;
    for (const auto &resource : binding.resource_bindings)
      resources.insert(resource.resource_id);
  }
  Require(resources.size() <= core::kMaxKernelResourceSlots,
          "managed bootstrap resource inventory exceeds the Kernel bound");
  return {
      {resources.begin(), resources.end()},
      !selected->bundle->value().cell_graph.controllable_components.empty()};
}

/// The bundle's one verified model map (its cell frame among others).
[[nodiscard]] deployment::VerifiedRetainedModelMap LoadManagedModelMap(
    const deployment::RetainedBundle &bundle, const std::filesystem::path &package_root) {
  const auto &products = bundle.value().compiled_products;
  Require(products.symbol_role_maps.size() == 1U,
          "managed native composition requires one exact retained model map");
  const deployment::FilesystemVerifiedRetainedModelMapSource map_source(package_root);
  auto model_map = map_source.get_verified(deployment::RetainedModelMapQuery{
      bundle.retained_bundle_id(), products.symbol_role_maps.front().product_id});
  Require(model_map.has_value(), "managed active retained model map is absent or invalid");
  return std::move(*model_map);
}

[[nodiscard]] std::optional<CompositionBuildInput> BuildManagedCompositionInput(
    const ManagedRuntimeChildConfig &config,
    const ManagedProjectionRegistry &projections,
    const HostApplySelection &request,
    std::shared_ptr<WallClock> shared_clock,
    std::shared_ptr<SimpleScheduler> shared_scheduler) {
  auto selected_candidate = LoadExactManagedCandidateBundle(config, request);
  Require(selected_candidate.has_value(),
          "managed selected retained bundle is unavailable from pinned roots");
  auto bundle = std::move(selected_candidate->bundle);
  const auto &candidate_package_root = selected_candidate->package_root;
  const auto predecessor_location = LoadManagedBundleAtPinnedRoot(
      config, request.predecessor_projection_revision.retained_bundle_id);
  const auto predecessor = predecessor_location.has_value()
                               ? predecessor_location->bundle
                               : nullptr;
  Require(predecessor != nullptr &&
              predecessor->value().cell_graph.cell_id ==
                  core::CellId(config.cell_id) &&
              predecessor->value().cell_graph.graph_revision ==
                  request.predecessor_projection_revision.graph_revision &&
              deployment::derive_apply_component_delta(
                  *predecessor, *bundle,
                  component_manager::SiteFactsOf(config.site_settings)) ==
                  request.component_delta,
          "managed component delta differs from the verified predecessor and candidate");

  if (bundle->value().cell_graph.controllable_components.empty()) {
    return std::nullopt;
  }

  auto model_map = LoadManagedModelMap(*bundle, candidate_package_root);

  // Candidate projections hold the latest Scene, which may be newer than the
  // revision this Apply recorded at its request.
  auto component_projections = SelectManagedComponentProjections(
      config, *bundle, projections, request.candidate_projection_revision,
      true);
  Require(component_projections.has_value(),
          "managed selected robot projections are not active at the candidate "
          "revision");
  auto projection = component_projections->by_component.empty()
                        ? nullptr
                        : component_projections->by_component.begin()->second;
  auto collision_model = projection != nullptr
                             ? projection->collision_shared_model()
                             : collision::ManyForgeCollisionEngine::SharedModelPtr{};
  Require(projection == nullptr || collision_model != nullptr,
          "managed active projection has no collision model");

  const auto predecessor_generation =
      request.expected_predecessor_publication_generation.value();
  Require(predecessor_generation != std::numeric_limits<std::uint64_t>::max(),
          "managed composition publication generation is exhausted");
  auto planner_scene_projection = projection;
  auto input = CompositionBuildInput{
      candidate_package_root,
      config.execution_run_root,
      config.candidate_worker,
      core::CellId(config.cell_id),
      core::RuntimeUnitId(config.runtime_unit_id),
      core::RuntimeEpoch(ApplicationStartIdText(config.application_start_id)),
      std::move(bundle),
      std::move(model_map),
      request.candidate_projection_revision,
      core::ActiveBundlePublicationGeneration(predecessor_generation + 1U),
      std::move(projection),
      std::move(collision_model),
      {},
      {},
      {},
      std::nullopt,
      std::nullopt,
      std::move(shared_clock),
      std::move(shared_scheduler),
      config.manager_run_root,
      std::move(planner_scene_projection),
      {},
      {},
      std::move(component_projections->by_component),
      ManagedProgramArtifactRoot(config, candidate_package_root),
      request.component_delta,
      {},
      ManagedPackageRootDescriptor(config, candidate_package_root),
      config.scene_content_root_fd,
      "Apply=" + std::to_string(request.apply_id.value()) +
          " generation=" + std::to_string(request.apply_generation.value()),
  };
  input.required_projection_pins = std::move(component_projections->required_projection_pins);
  input.site_settings = config.site_settings;
  input.origin_named_apply = core::NamedApplyPublicationTransactionDTO{
      request.apply_id, request.apply_generation};
  const auto selected_program = detail::LoadSelectedProgramProducts(
      request.program, *input.bundle, input.model_map, input.package_root,
      input.program_artifact_root);
  if (!selected_program.ok())
    throw core::TypedError(HostProducer(selected_program.error()));
  input.selected_program_products = selected_program.value();
  return input;
}

/// A retained device can serve a different set of operations on a Program-only
/// Apply. Stage its coverage check outside publication locks like a new device.
using ExchangeBindings = std::map<std::string, std::shared_ptr<DataExchangeBinding>>;

ExchangeBindings ExchangeBindingsFor(const CompositionBuildInput &input,
                                    core::ResourceAddressedExecutionKernel &kernel) {
  ExchangeBindings bindings;
  if (!input.runtime_unit_id) return bindings;
  const auto configuration = deployment::ros2_control_execution_runtime_contract::require_configuration(
      *input.bundle, *input.runtime_unit_id);
  for (const auto &sensor : configuration.sensors) {
    const auto &id = sensor.controllable_component_id;
    const auto row = content_identity::parse_canonical_json(sensor.adapter_row);
    const auto *family = row.find_object_member("adapter");
    if (!family || !family->is_string() || family->as_string() != "data_exchange") continue;
    auto binding = std::make_shared<DataExchangeBinding>();
    binding->cell_frame = input.model_map.cell_frame().compiled_frame_name;
    for (const auto &path : input.model_map.kinematic_index().frame_paths()) {
      if (const auto *frame = std::get_if<core::ResolvedComponentModelFrameDTO>(&path.terminal_frame)) {
        // A Program target_frame has no model instance discriminator.
        // Only a unique component/role is reversible on the ROS edge.
        binding->frames.push_back({frame->controllable_component_id.value(), frame->frame_role_id.value(),
                                   frame->compiled_frame_name});
      }
    }
    std::map<std::pair<std::string, std::string>, std::set<std::string>> names;
    for (const auto &frame : binding->frames) names[{frame.component, frame.role}].insert(frame.compiled);
    std::erase_if(binding->frames, [&](const auto &frame) {
      auto &compiled = names.at({frame.component, frame.role});
      if (compiled.size() != 1U) return true;
      compiled.clear();
      return false;
    });
    binding->record = [&kernel](core::JournalDataExchangeCompleted row) {
      return kernel.post_data_exchange_completed(std::move(row));
    };
    bindings.emplace(id.value(), std::move(binding));
  }
  if (bindings.empty() || !input.selected_program_products || !input.selected_program_products->binding)
    return bindings;
  for (const auto &row : input.selected_program_products->binding->value().data_exchange_bindings) {
    auto &binding = *bindings.at(row.component_id);
    if (binding.indices.insert(row.operation_index).second) binding.operations.push_back(row.operation);
  }
  return bindings;
}

[[nodiscard]] bool IsExactRetainedViewApply(
    const HostApplySelection &request) {
  return !request.component_delta.components.empty() &&
         request.predecessor_projection_revision.retained_bundle_id ==
             request.candidate_projection_revision.retained_bundle_id &&
         request.predecessor_projection_revision.graph_revision ==
             request.candidate_projection_revision.graph_revision &&
         std::all_of(request.component_delta.components.begin(),
                     request.component_delta.components.end(),
                     [](const auto &row) {
                       return row.disposition ==
                              deployment::ApplyComponentDisposition::kRetain;
                     });
}

void RefreshRetainedPublicationView(
    Composition &cell,
    const std::map<core::ControllableComponentId,
                   std::shared_ptr<RetainedPlannerSceneProjection>>
        &projections,
    const std::vector<std::shared_ptr<RetainedPlannerSceneProjection>> &required_projection_pins,
    const core::ProjectionRevisionDTO &revision,
    const core::ActiveBundlePublicationGeneration generation,
    const std::filesystem::path &manager_run_root) {
  // Copy before any view mutation; allocation failure retains the old owners.
  auto replacement_pins = required_projection_pins;
  const auto replace_pins = [&] {
    for (auto &peer : cell.participant_compositions)
      peer->required_projection_pins.clear();
    cell.required_projection_pins = std::move(replacement_pins);
  };
  // By component: one view each, or a tool's views, one per gripper target.
  std::multimap<core::ControllableComponentId, Composition *> components;
  std::set<std::pair<core::ControllableComponentId, std::string>> owners{cell.owner_key()};
  components.emplace(cell.controllable_component_id, &cell);
  for (auto &peer : cell.participant_compositions) {
    Require(peer != nullptr && owners.insert(peer->owner_key()).second,
            "retained native publication has duplicate component owners");
    components.emplace(peer->controllable_component_id, peer.get());
  }
  if (projections.empty()) {
    // No component advertises a native planner projection. Scene revision is
    // still owned by the canonical Scene; there is no planner to re-anchor.
    for (const auto &[component_id, composition] : components) {
      static_cast<void>(component_id);
      Require((composition->gripper_runtime != nullptr || composition->io_provider_drivers ||
               IsAdapterOnlyView(*composition)) &&
                  composition->runtime == nullptr &&
                  composition->planner_scene_projection == nullptr,
              "unprojected retained view contains a motion controller");
      composition->projection_revision = revision;
      composition->publication_generation = generation;
    }
    replace_pins();
    return;
  }
  std::set<core::ControllableComponentId> projected_components;
  for (const auto &row : components)
    if (row.second->runtime || row.second->gripper_runtime)
      projected_components.insert(row.first);
  Require(projected_components.size() == projections.size(),
          "retained native publication projection set changed components");
  // First validate the entire candidate set. A failed validation does not
  // re-anchor even one planner; any later effect still runs under admission.
  for (const auto &[component_id, composition] : components) {
    if (!composition->runtime && !composition->gripper_runtime) {
      Require((composition->io_provider_drivers || IsAdapterOnlyView(*composition)) &&
                  !projections.contains(component_id),
              "model-free I/O component has an unexpected physical projection");
      continue;
    }
    const auto projection = projections.find(component_id);
    Require(projection != projections.end() && projection->second != nullptr &&
                composition->component_runtime_identity() != nullptr &&
                composition->planner_scene_projection == projection->second,
            "retained native controller has no stable Scene projection owner");
    if (composition->runtime != nullptr) {
      Require(composition->runtime->planner != nullptr &&
                  composition->runtime->planning_scene_synchronizer != nullptr,
              "retained motion controller has no stable planning owner");
    }
    const auto inventory =
        projection->second->current_scene_snapshot_lease_inventory();
    Require(inventory.has_value() &&
                core::SameProjectionIdentity(
                    inventory->projection_binding.projection_revision, revision),
            "retained native projection does not match the candidate Scene");
  }
  for (const auto &[component_id, composition] : components) {
    if (!composition->runtime && !composition->gripper_runtime) {
      composition->projection_revision = revision;
      composition->publication_generation = generation;
      continue;
    }
    const auto &projection = projections.at(component_id);
    const auto inventory =
        projection->current_scene_snapshot_lease_inventory();
    if (composition->runtime != nullptr) {
      auto &runtime = *composition->runtime;
      const auto rebound = runtime.planner->RebindProjection(
          runtime.planner->projection_binding(), inventory->projection_binding);
      if (!rebound.ok())
        Fail("retained native planner rejected the candidate Scene: " +
             core::ErrorJson(rebound.error()));
      runtime.planning_scene_synchronizer->ReplaceTarget(
          std::make_shared<ManagerPlanningSceneSynchronizer>(
              manager_run_root, revision.retained_bundle_id,
              revision.graph_revision, generation, projection));
    }
    composition->projection_revision = revision;
    composition->publication_generation = generation;
  }
  replace_pins();
}

/// OD-589: the seal's final export did not succeed; the process then exits
/// `kExecutionHostShutdownIncompleteExitStatus` (RunExecutionHostMain).
std::atomic<bool> g_history_final_export_incomplete{false};

/// History's record of a step of this host's end that did not finish; the
/// caller also writes its stderr line, as History may be gone by then.
void ReportShutdownIncomplete(const std::string_view stage, const std::string &component = {},
                              std::optional<core::ErrorDTO> cause = std::nullopt) noexcept {
  link::ErrorDetailsHostEventT details;
  details.component_id = component;
  details.stage = std::string(stage);
  RecordHostCondition(core::LogText("shutdown:", stage),
                  core::MakeError("execution_host_shutdown_step_incomplete", std::move(details)),
                  core::LogSeverity::kError, std::move(cause));
}

/// Keeps the failure under a refusal the Manager gets: the refusal carries it
/// only as a one-level cause without details (core::AsCause), so History has
/// it whole and the refusal's cause its reference. A refusal without a cause
/// carries everything itself and is logged. Once per Apply.
void KeepRefusalCause(core::ErrorDTO &refusal, const core::ErrorDTO &cause) {
  if (!refusal.cause) {
    core::LogLine(core::LogSeverity::kError,
                  "native composition refused: " + core::ErrorJson(refusal), refusal.code);
    return;
  }
  if (const auto reference = RecordWithReference(cause))
    refusal.cause->reference = std::make_unique<core::ErrorReference>(*reference);
}

[[nodiscard]] int
RunManagedRuntimeChild(const ManagedRuntimeChildConfig &config) {
  // Start-up steps are logged (OD-214): the Manager waits for this host's
  // readiness with no time limit (OD-290 (a)).
  core::LogLine(core::LogSeverity::kInfo, core::LogText("execution host start-up: pid=", ::getpid(),
                                 " runtime_unit=", config.runtime_unit_id));
  // This host's site facts (its site settings snapshot, fixed for the
  // process): every component spec it derives uses them, as the Manager does.
  const auto site_facts = component_manager::SiteFactsOf(config.site_settings);
  using ShutdownPhase = component_manager::detail::NativeShutdownPhase;
  using component_manager::detail::NativeShutdownOwnerPhase;
  component_manager::detail::NativeShutdownProjection shutdown_projection(
      ApplicationStartIdText(config.application_start_id));
  // The shutdown step a failed owner quiesce or detach names in its typed
  // line. The host's shutdown has no time limit of its own (OD-187 (1)): the
  // Manager follows its published phases and a second stop request ends it.
  std::atomic<const char *> shutdown_failure_phase{"surface_drain"};
  // The installed adapter families (ament resource index
  // `manyforge_component_adapters`). Declared before the host's ROS context
  // and every composition and the component runtime: their family adapters
  // are code of these loaded libraries, so the registry (which unloads them)
  // is destroyed last, after the context's explicit shutdown below.
  const auto adapter_registry = LoadInstalledAdapterRegistry();
  const auto host_ros_context_state = std::make_shared<HostRosContextState>();
  const HostRosContextShutdown host_ros_context_shutdown{host_ros_context_state};
  const auto host_ros_context_provider = MakeHostRosContextProvider(host_ros_context_state);
  const auto host_motion_trace =
      std::make_shared<ros2_control_execution::SignalRecorder>();
  // The recorder's lane (OD-550 (4)): without a Manager there is no History
  // and a recording is not kept.
  const auto host_signal_recorder_lane = std::make_shared<SignalRecorderLane>(
      host_motion_trace, std::make_shared<WallClock>(),
      config.manager_run_root.empty()
          ? SignalRecorderLane::Sink{}
          : SignalRecorderLane::Sink([root = config.manager_run_root](std::vector<SignalRecorderLane::Event> &&events) {
              HostHistoryStream stream(root);
              for (auto &event : events)
                if (!stream.Send(event.event_type, event.severity, std::move(event.payload),
                                 SignalRecorderLane::kSendDeadline))
                  return false;
              return true;
            }),
      HostHistoryRecord::References().writer_epoch(),
      content_identity::CanonicalValue(content_identity::CanonicalValue::Object{
          {"application_start_id", content_identity::CanonicalValue(ApplicationStartIdText(config.application_start_id))}}));
  host_signal_recorder_lane->Start();
  // History's writer of the failures this host's owners report. Declared
  // before every owner, so it outlives them and writes their last ones.
  struct HostErrorHistoryOwner final {
    explicit HostErrorHistoryOwner(const std::filesystem::path &manager_run_root) {
      if (!manager_run_root.empty())
        InstallHostErrorHistory(std::make_shared<HostErrorHistory>(manager_run_root));
    }
    ~HostErrorHistoryOwner() { CloseHostErrorHistory(); }
  } host_error_history_owner{config.manager_run_root};
  // These outlive every borrowed host owner and the SAME servicing lane.
  std::mutex manager_liveness_failure_mutex;
  std::exception_ptr manager_liveness_failure;
  std::mutex manager_liveness_servicing_mutex;
  bool teardown_only = false; // protected by servicing mutex
  std::atomic<bool> shutdown_status_servicing{false};
  std::jthread manager_liveness_lane;
  NativeShutdownOwnerPhase liveness_lane_destructor_phase{
      shutdown_projection, ShutdownPhase::kServicingLaneDrain,
      manager_liveness_lane};
  const auto offer_digest = SelectedExecutionOfferDigest();
  const std::string ready_packet =
      EncodeHostReady(ApplicationStartIdText(config.application_start_id), config.runtime_unit_id,
                      offer_digest, config.product_identity, config.configuration_identity);
  ManagedKernelAdmissionGate admission_gate;
  // Set once to the main-scope cell owner before managed requests are served.
  // Product installations retain this Kernel; the fence callback never looks
  // up a replaceable component composition or calls back into the fence owner.
  core::ResourceAddressedExecutionKernel *stable_kernel_owner{};
  // The current publication as the Manager last stated it, in a liveness
  // request or a fence request; the host reads no Manager store for it.
  std::atomic<std::shared_ptr<const core::ActiveBundlePublicationReceiptDTO>>
      current_publication;
  const auto read_current_publication = [&current_publication] {
    const auto publication = current_publication.load(std::memory_order_acquire);
    Require(publication != nullptr,
            "the Manager has not yet stated the active publication");
    return *publication;
  };
  ManagedKernelApplyFenceOwner fence_owner(
      ManagedKernelApplyFenceOwnerConfig{
          read_current_publication,
          core::CellId(config.cell_id),
          core::RuntimeUnitId(config.runtime_unit_id),
          core::RuntimeEpoch(ApplicationStartIdText(config.application_start_id)),
          [] {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
          },
      },
      admission_gate);
  NativeShutdownOwnerPhase fence_destructor_phase{
      shutdown_projection, ShutdownPhase::kFenceOwnerDestruction, fence_owner};
  const ManagedProjectionRegistryConfig projection_config{
      config.package_root,       config.program_artifact_root,
      config.execution_run_root, config.runtime_unit_id,
      ApplicationStartIdText(config.application_start_id),      config.scene_content_root_fd};
  // OD-649: the one retiring-map hold (TryReleaseRetiredComposition):
  // declared before the projection registry and every composition, so at
  // shutdown it goes after them, on this thread.
  std::optional<RetiringOccupancyMap> retiring_occupancy_map;
  // The registry outlives the follower; disconnect before follower teardown.
  struct ProjectionSnapshotWake final {
    std::mutex mutex;
    std::function<void()> notify;
  } projection_snapshot_wake;
  ManagedProjectionRegistry projections(
      projection_config,
      MakeFilesystemManagedProjectionAssetSource(projection_config),
      [] {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
      },
      [&] {
        std::lock_guard lock(projection_snapshot_wake.mutex);
        if (projection_snapshot_wake.notify) projection_snapshot_wake.notify();
      });
  NativeShutdownOwnerPhase projection_destructor_phase{
      shutdown_projection, ShutdownPhase::kProjectionDestruction, projections};
  // Counted in the thread's lock depth: a mark raised under it is posted
  // after its release (OD-470 (bg)).
  ManagedCompositionMutex managed_composition_mutex;
  // A failed fenced installation may already have re-rooted retained
  // participants toward the private candidate. Keep that candidate alive
  // until after the old active/retired views are destroyed; discarding it
  // would strand non-owning root and Stop-reader pointers while the Apply
  // remains command-closed.
  std::shared_ptr<ros2_control_execution::Ros2TransportResources> generic_io_transport;
  ComponentStreamBridgeSlot component_stream_bridge_slot;
  const auto generic_io_fault = std::make_shared<GenericIoFaultState>();
  const auto adapter_transport_fault = std::make_shared<GenericIoFaultState>();
  std::atomic<std::shared_ptr<const InstalledGenericIoMembership>>
      installed_generic_io_membership;
  std::atomic<std::shared_ptr<const InstalledAdapterTransportMembership>>
      installed_adapter_transport_membership;
  std::atomic<std::shared_ptr<const InstalledRetainedTransportMembership>>
      installed_retained_transport_membership;
  std::unique_ptr<Composition> failed_prepared_composition;
  NativeShutdownOwnerPhase failed_destructor_phase{
      shutdown_projection, ShutdownPhase::kFailedCompositionDestruction,
      failed_prepared_composition};
  std::unique_ptr<Composition> active_managed_composition;
  NativeShutdownOwnerPhase active_destructor_phase{
      shutdown_projection, ShutdownPhase::kActiveCompositionDestruction,
      active_managed_composition};
  std::unique_ptr<Composition> retired_managed_composition;
  NativeShutdownOwnerPhase retired_destructor_phase{
      shutdown_projection, ShutdownPhase::kRetiredCompositionDestruction,
      retired_managed_composition};
  // Snapshot engine identities separately: the runtime registration vector
  // remains authoritative and may be shared with a future active wrapper.
  std::set<core::IResolvedParticipantExecutionEngine *>
      retired_registration_engines;
  std::unique_ptr<Composition> prepared_managed_composition;
  NativeShutdownOwnerPhase prepared_destructor_phase{
      shutdown_projection, ShutdownPhase::kPreparedCompositionDestruction,
      prepared_managed_composition};
  std::shared_ptr<WallClock> detached_owner_clock;
  std::shared_ptr<SimpleScheduler> detached_owner_scheduler;
  NativeShutdownOwnerPhase scheduler_destructor_phase{
      shutdown_projection, ShutdownPhase::kSchedulerOwnerRelease,
      detached_owner_scheduler};
  // Declared before the cell owner so it outlives the Kernel that points at it.
  ComponentActionStopListener component_action_stop_listener;
  // OD-589: the event subscriptions outlive the command surface and serve
  // the stable journal until the seal below; declared before the cell owner
  // so the journal they read is destroyed after them.
  HostEventSessions event_sessions;
  std::unique_ptr<RetainedCellRuntime> stable_cell_runtime_owner;
  NativeShutdownOwnerPhase cell_kernel_destructor_phase{
      shutdown_projection, ShutdownPhase::kKernelDestruction,
      stable_cell_runtime_owner};
  // OD-589 (c), design steps 4 and 5: destroyed right before the cell owner,
  // after every other owner's teardown. The Kernel's Close drains ingress,
  // control, attempts, StopControl and the journal writer (no timer), so no
  // row follows; then the sessions seal at the journal's tail T, the
  // Headless session sends through T and the Manager observer gets
  // `sealed {T}`. A final export that did not succeed makes this host's exit
  // incomplete (the Manager then reports History delivery incomplete without
  // waiting for a watermark it cannot reach).
  // Q-9 (G slice 3): then the recorder lane ends and a recording still
  // waiting for its tail is saved at once, cut and marked `truncated_tail`,
  // while the Manager's History still takes writes connections (it drains
  // them through EOF after this host's reap).
  struct SealEventSessions final {
    std::unique_ptr<RetainedCellRuntime> &owner;
    HostEventSessions &sessions;
    SignalRecorderLane &recorder_lane;
    ~SealEventSessions() {
      if (owner == nullptr) {
        sessions.Stop();
        recorder_lane.Shutdown();
        return;
      }
      owner->addressed_kernel().Close();
      if (!sessions.SealAndFinish()) {
        std::fprintf(stderr, "{\"code\":\"execution_host_shutdown_incomplete\",\"phase\":\"history_final_export\"}\n");
        std::fflush(stderr);
        ReportShutdownIncomplete("history_final_export");
        g_history_final_export_incomplete.store(true, std::memory_order_release);
      }
      recorder_lane.Shutdown();
    }
  } seal_event_sessions{stable_cell_runtime_owner, event_sessions, *host_signal_recorder_lane};
  std::shared_ptr<RetainedObservationWake> stable_observation_wake;
  std::unique_ptr<core::SqliteOperationJournal> detached_operation_journal;
  std::unique_ptr<core::ResourceAddressedExecutionKernel>
      detached_addressed_kernel;
  NativeShutdownOwnerPhase detached_kernel_destructor_phase{
      shutdown_projection, ShutdownPhase::kKernelDestruction,
      detached_addressed_kernel};
  std::vector<PendingDiscard> pending_discards;
  // OD-649: a retired map whose collision source is still held (a
  // cancelled job's pass, a tick's bundle) waits in the retiring-map hold
  // (TryReleaseRetiredComposition), its composition already released; the
  // source's last holder wakes this thread (WakeHostOwner), which releases
  // the hold: the control's final release and its adapter's join happen on
  // the owner thread.
  Require(HostOwnerWakeDescriptor() >= 0, "the host owner's wake (eventfd) could not be made");
  // The stable Kernel owns the Stop latch across product reconfiguration.
  // Command dispatch already pins the active composition with its shared
  // lifetime lock, so this atomic selects only that same current product's
  // facts adapter; it is not a second recovery owner.
  core::SqliteOperationJournal *stable_operation_journal{};
  const auto bootstrap_retained_bundle_id = config.retained_bundle_id;
  const auto bootstrap_graph_revision = config.graph_revision;
  detached_owner_clock = std::make_shared<WallClock>();
  detached_owner_scheduler = std::make_shared<SimpleScheduler>();
  // Keep the existing stable scheduling substrate through product exchanges.
  // Its workers, Background included, started with its construction.
  // OD-470 (bh): a controller launch's unexpected exit is cleaned up at the
  // exit itself (its pidfd, on the supervisor's spawner thread), on this
  // scheduler's Background lane; reading status causes no effect. Cleared
  // before the scheduler goes.
  host_controller_launch_supervisor().install_exit_cleanup(detached_owner_scheduler,
      detached_owner_clock, [manager_run_root = config.manager_run_root](
          const ControllerLaunchExitEvidence &evidence, const ControllerLaunchOutputSnapshot &output) {
        if (manager_run_root.empty()) return;
        link::ErrorDetailsComponentFaultT details;
        details.component_id = evidence.controllable_component_id;
        details.pid = evidence.pid;
        details.core_dumped = evidence.core_dumped;
        if (evidence.exit_status) details.exit_status = *evidence.exit_status;
        if (evidence.signal) details.signal = *evidence.signal;
        details.robot_description_sha256 = evidence.robot_description_sha256;
        details.controllers_sha256 = evidence.controllers_sha256;
        auto error = core::MakeError("fault_process_exited", std::move(details));
        error.producer = "kernel";
        if (!output.tail.empty() || output.truncated) {
          error.external_text = std::make_unique<core::ExternalText>();
          error.external_text->text = content_identity::utf8_nfc_escaping_invalid(output.tail);
          error.external_text->cut = output.truncated;
        }
        HostHistoryRecord record(manager_run_root, "kernel", error);
        record.Write(std::chrono::milliseconds::zero());
      });
  struct ClearExitCleanup final {
    ~ClearExitCleanup() {
      host_controller_launch_supervisor().install_exit_cleanup(nullptr, nullptr);
    }
  } clear_exit_cleanup;
  struct GenericIoTransportQuiescence final {
    std::shared_ptr<ros2_control_execution::Ros2TransportResources> &resources;
    ~GenericIoTransportQuiescence() {
      if (resources) resources->quiesce();
    }
  } generic_io_quiescence{generic_io_transport};
  core::ResourceAddressedExecutionKernelConfig bootstrap_kernel_config{
      config.application_start_id,
      core::CellId(config.cell_id),
      kKernelRequestReplayCapacity,
      {},
      &admission_gate,
      std::nullopt};
  bootstrap_kernel_config.io_rule_evidence_processing_notification =
      [](const std::shared_ptr<core::IIoSignalService>& affected) {
        // Core invokes this only for the actual affected service, after its
        // health/state scopes unwind. Queue work; never re-enter the Kernel.
        if (auto runtime = std::dynamic_pointer_cast<HostIoSignalRuntime>(affected))
          runtime->RequestRuleEvidenceProcessing();
      };
  bootstrap_kernel_config.empty_runtime_retained_bundle_id =
      bootstrap_retained_bundle_id;
  bootstrap_kernel_config.empty_runtime_graph_revision =
      bootstrap_graph_revision;
  bootstrap_kernel_config.prequalified_max_live_stop_participants =
      kNativeMaximumLiveStopParticipants;
  auto bootstrap_stop = LoadManagedBootstrapStopProduct(
      config, bootstrap_retained_bundle_id, bootstrap_graph_revision);
  const auto bootstrap_cell = LoadManagedBundleAtPinnedRoot(config, bootstrap_retained_bundle_id);
  Require(bootstrap_cell && bootstrap_cell->bundle,
          "Isaac attach bootstrap has no verified retained bundle");
  const bool bootstrap_requires_physical_composition =
      bootstrap_stop.requires_physical_composition;
  bootstrap_kernel_config.empty_runtime_resource_inventory =
      std::move(bootstrap_stop.resource_inventory);
  bootstrap_kernel_config.cell_admission_claim_capacity = 1024U;
  // The managed cell hosts the Headless Alarm Lifecycle Owner: Run/Resume
  // and motion-producing recovery evaluate its published attention. The
  // control plane is single-host: only projections from this host boot are
  // accepted, so owner incarnations are comparable.
  bootstrap_kernel_config.operator_alarm_attention =
      core::OperatorAlarmAttentionPolicyDTO{
          core::kOperatorAlarmAttentionMaximumSnapshotAgeNs,
          core::ReadHostBootStamp().boot_id};
  bootstrap_kernel_config.cell_admission_settlement_validator =
      BuildOwnerSettlementValidator();
  RetainedCellRuntimeInput cell_input{
      .clock = detached_owner_clock,
      .scheduler = detached_owner_scheduler,
      .operation_journal_path =
          config.execution_state_root / std::string(core::kOperationJournalFilename),
      .participant_registrations = {},
      .kernel_config = std::move(bootstrap_kernel_config)};
  stable_cell_runtime_owner = std::make_unique<RetainedCellRuntime>(std::move(cell_input));
  stable_observation_wake = stable_cell_runtime_owner->observation_wake();
  stable_kernel_owner = &stable_cell_runtime_owner->addressed_kernel();
  stable_operation_journal = &stable_cell_runtime_owner->operation_journal();
  Require(stable_kernel_owner != nullptr && stable_operation_journal != nullptr,
          "managed native cell owner could not be created");
  event_sessions.SetJournal(*stable_operation_journal);

  if (bootstrap_requires_physical_composition) {
    Require(stable_kernel_owner->SetRouteRecoveryPending(true).ok(),
            "selected physical runtime could not close admission before "
            "composition initialization");
  }
  // Active TCP: each robot posts its confirmed changes to the
  // stable cell journal's queue (the `events` stream and History), stamped on
  // the Kernel's clock, after its own lock is released. A lost row is counted
  // and alarmed by the journal writer; results and reads still carry the
  // value and its sequence.
  const auto bind_active_tcp_events = [&](const Composition &view) {
    if (!view.ros2_control_runtime_handle) return;
    view.ros2_control_runtime_handle->BindActiveTcpEvents(
        [kernel = stable_kernel_owner,
         clock = detached_owner_clock](core::ActiveTcpChangeDTO change) {
          change.occurred_at_ns = clock->now();
          kernel->post_active_tcp_change(std::move(change));
        });
  };
  admission_gate.BindResourceTable(
      stable_kernel_owner->resource_admission_table());
  component_manager::detail::ManagerLivenessCommandAdmission
      manager_liveness_admission;
  component_manager::detail::ChildOwnedManagerLivenessReceiver
      manager_liveness_receiver;
  NativeShutdownOwnerPhase receiver_destructor_phase{
      shutdown_projection, ShutdownPhase::kLivenessReceiverDestruction,
      manager_liveness_receiver};
  std::atomic<bool> manager_liveness_installed{false};
  std::optional<core::ManagerLivenessReceiverConfig>
      manager_liveness_receiver_config;
  std::optional<core::ActiveBundlePublicationGeneration>
      manager_liveness_publication_generation;
  std::optional<core::ContentDigest> manager_liveness_public_pointer_digest;
  std::optional<core::ManagerLivenessRequiredSetDTO>
      manager_liveness_required_set;
  // Outlives `execution_composition_owner` and every adapter owner callback.
  InstalledIoSignalRuntimeSlot installed_io_signal_runtime;
  auto execution_composition_owner =
      std::make_shared<ExecutionCompositionAccess>();
  execution_composition_owner->motion_trace = host_motion_trace;
  execution_composition_owner->signal_recorder_lane = host_signal_recorder_lane;
  auto &execution_composition = *execution_composition_owner;
  const auto bind_cell_runtime_to_composition =
      [&](Composition &composition) {
        const auto bind_late_cancel = [&](Composition &view) {
          if (view.ros2_control_runtime_handle && view.gripper_runtime &&
              view.gripper_runtime->participant_engine()) {
            const std::weak_ptr<ExecutionCompositionAccess> access = execution_composition_owner;
            const std::weak_ptr<RetainedGripperRuntime> gripper = view.gripper_runtime;
            // Each gripper target of the handle has its own journal hook.
            auto result = view.ros2_control_runtime_handle->InstallGripperLateCancelJournalHook(
                view.gripper_runtime->binding().value().command_target_id.value(),
                view.gripper_runtime->participant_engine(),
                [access, gripper](const std::uint64_t preparation_id,
                                  const std::uint64_t command_id,
                                  const std::uint64_t generation,
                                  const core::CommandTargetId &target,
                                  const std::string &gripper_id) -> core::Result<void> {
                  const auto owner = access.lock();
                  if (!owner)
                    return core::Result<void>::Err(core::MakeError("late_cancel_owner_unavailable"));
                  // No composition lock: the stable Kernel outlives the shutdown scheduler
                  // drain; `pinned_gripper` keeps the gripper and its engine alive.
                  auto *kernel = owner->addressed_kernel.load(std::memory_order_acquire);
                  if (!kernel)
                    return core::Result<void>::Err(core::MakeError("late_cancel_kernel_unavailable"));
                  const auto pinned_gripper = gripper.lock();
                  if (!pinned_gripper || !pinned_gripper->participant_engine())
                    return core::Result<void>::Err(core::MakeError("late_cancel_owner_unavailable"));
                  const auto recorded = kernel->record_late_cancel_uncertain(
                      pinned_gripper->participant_engine(), preparation_id, command_id,
                      generation, target);
                  if (!recorded.ok()) return recorded;
                  if (!pinned_gripper->participant_engine()->notify_exact_gripper_owner_loss_recorded(
                          gripper_id, command_id, generation))
                    return core::Result<void>::Err(core::MakeError("late_cancel_session_unavailable"));
                  return core::Result<void>::Ok();
                });
            if (!result.ok()) throw core::TypedError(result.error());
          }
          if (!view.ros2_control_runtime_handle || !view.runtime ||
              !view.runtime->participant_engine) return;
          const std::weak_ptr<ExecutionCompositionAccess> access = execution_composition_owner;
          const std::weak_ptr<core::ExecutionKernel> engine = view.runtime->participant_engine;
          view.ros2_control_runtime_handle->InstallLateCancelJournalHook(
              view.runtime->participant_engine.get(),
              [access, engine](const std::uint64_t execution_id) -> core::Result<void> {
                const auto owner = access.lock();
                if (!owner)
                  return core::Result<void>::Err(core::MakeError("late_cancel_owner_unavailable"));
                std::shared_lock lock(owner->mutex);
                auto *kernel = owner->addressed_kernel.load(std::memory_order_acquire);
                if (!kernel)
                  return core::Result<void>::Err(core::MakeError("late_cancel_kernel_unavailable"));
                const auto pinned_engine = engine.lock();
                if (!pinned_engine)
                  return core::Result<void>::Err(core::MakeError("late_cancel_owner_unavailable"));
                return kernel->record_late_cancel_uncertain(pinned_engine.get(), execution_id);
              });
        };
        bind_late_cancel(composition);
        for (const auto &participant : composition.participant_compositions)
          if (participant != nullptr) bind_late_cancel(*participant);
        bind_active_tcp_events(composition);
        for (const auto &participant : composition.participant_compositions)
          if (participant != nullptr) bind_active_tcp_events(*participant);
        composition.cell_runtime = stable_cell_runtime_owner.get();
        std::vector<std::shared_ptr<RetainedGripperRuntime>>
            independent_grippers;
        if (composition.gripper_runtime != nullptr) {
          composition.gripper_runtime->BindCellKernel(*stable_kernel_owner);
          independent_grippers.push_back(composition.gripper_runtime);
        }
        for (const auto &participant : composition.participant_compositions) {
          Require(participant != nullptr,
                  "native cell has a missing component composition");
          participant->cell_runtime = stable_cell_runtime_owner.get();
          if (participant->gripper_runtime != nullptr) {
            participant->gripper_runtime->BindCellKernel(*stable_kernel_owner);
            independent_grippers.push_back(participant->gripper_runtime);
          }
          if (participant->runtime != nullptr)
            participant->runtime->cell_runtime_owner =
                stable_cell_runtime_owner.get();
        }
        if (composition.runtime != nullptr) {
          composition.runtime->cell_runtime_owner =
              stable_cell_runtime_owner.get();
          composition.runtime->BindIndependentGripperPeers(
              composition.runtime, std::move(independent_grippers));
        } else {
          composition.gripper_route_owner = MakeGripperOnlyCellRouteOwner(
              std::move(independent_grippers), *stable_cell_runtime_owner,
              execution_composition);
        }
      };
  // The host node the installed families' adapters use.
  std::atomic<std::shared_ptr<ros2_control_execution::Ros2TransportResources>> adapter_transport{
      ros2_control_execution::Ros2TransportResources::create(
          "manyforge_component_adapters", "/manyforge", 1U, host_ros_context_provider)};
  // OD-66: vendor I/O state used for interrupt inputs (xArm io_states) runs on
  // this owner's time-critical thread.
  adapter_transport.load()->enable_time_critical_callbacks();
  adapter_transport_fault->authoritative_owner.store(adapter_transport.load());
  InstallGenericIoFaultObserver(adapter_transport.load(), adapter_transport_fault, stable_observation_wake);
  // The host publishes the full installed TF set after Apply, outside the
  // composition lock (OD-471 F1).
  CellStaticFramePublisher cell_frame_publisher(host_ros_context_provider());
  execution_composition.publish_transport_membership =
      [&](const Composition *selected) {
        if (!selected) {
          installed_generic_io_membership.store(nullptr);
          installed_adapter_transport_membership.store(nullptr);
          installed_retained_transport_membership.store(nullptr);
          return;
        }
        if (generic_io_transport) {
          const std::array<const Composition *, 1> roots{selected};
          auto snapshot = CaptureCompositionIoOwnerRecovery(roots, generic_io_transport);
          ResolveCompositionIoOwnerRecoveryServed(*snapshot);
          auto membership = std::make_shared<InstalledGenericIoMembership>();
          membership->owner = generic_io_transport;
          membership->components = CompositionIoOwnerRecoveryServed(*snapshot);
          Require(selected->bundle || membership->components.empty(),
                  "generic I/O recovery membership requires its retained bundle");
          for (const auto &component : membership->components)
            membership->lifecycle_timeout_by_component.emplace(
                component.value(), deployment::component_spec(*selected->bundle, site_facts, component)
                                       .lifecycle_command_timeout_ns);
          installed_generic_io_membership.store(std::move(membership));
        } else {
          installed_generic_io_membership.store(nullptr);
        }
        auto adapters = std::make_shared<InstalledAdapterTransportMembership>();
        adapters->owner = adapter_transport.load();
        const auto include = [&](const Composition &view) {
          adapters->consumers.insert(adapters->consumers.end(),
                                     view.adapter_transport_consumers.begin(),
                                     view.adapter_transport_consumers.end());
        };
        include(*selected);
        for (const auto &participant : selected->participant_compositions)
          if (participant) include(*participant);
        Require(selected->bundle || adapters->consumers.empty(),
                "adapter recovery membership requires its retained bundle");
        for (const auto &[id, consumer] : adapters->consumers) {
          static_cast<void>(consumer);
          adapters->lifecycle_timeout_by_component.emplace(
              id, deployment::component_spec(*selected->bundle, site_facts,
                                              core::ControllableComponentId(id))
                      .lifecycle_command_timeout_ns);
        }
        installed_adapter_transport_membership.store(std::move(adapters));
        auto retained = RetainedTransportMembershipOf(*selected);
        installed_retained_transport_membership.store(std::move(retained));
      };
  execution_composition.enter_transport_effect =
      [&](const std::string &component_id) -> core::Result<std::shared_ptr<void>> {
        return EnterInstalledTransportEffect(
            execution_composition, component_id, installed_generic_io_membership.load(),
            installed_adapter_transport_membership.load(),
            installed_retained_transport_membership.load());
      };
  execution_composition.transport_output_fault =
      [generic_io_fault, &installed_generic_io_membership](const std::string &component_id,
          const std::shared_ptr<ros2_control_execution::Ros2TransportResources> &owner)
          -> std::optional<core::ErrorDTO> {
        const auto membership = installed_generic_io_membership.load();
        if (!membership || membership->owner != owner || !generic_io_fault->fault.load() ||
            std::none_of(membership->components.begin(), membership->components.end(),
                         [&](const auto &id) { return id.value() == component_id; }))
          return std::nullopt;
        link::ErrorDetailsComponentActionT details;
        details.component_id = component_id;
        details.effect = "none";
        return core::MakeError("component_not_ready", std::move(details));
      };
  execution_composition.adapter_output_fault =
      [&adapter_transport, adapter_transport_fault](const std::string &component_id) -> std::optional<core::ErrorDTO> {
        const auto owner = adapter_transport.load();
        if (!owner || (!owner->executor_failure_started() && !adapter_transport_fault->fault.load()))
          return std::nullopt;
        return owner->executor_failure_error(component_id);
      };
  // Spins for the host's lifetime: adapters add their subscriptions and
  // clients to this node as compositions install them.
  adapter_transport.load()->start();
  struct AdapterTransportQuiescence final {
    std::atomic<std::shared_ptr<ros2_control_execution::Ros2TransportResources>> *resources;
    ~AdapterTransportQuiescence() { if (auto current = resources->load()) current->quiesce(); }
  } adapter_transport_quiescence{&adapter_transport};
  // The host entries a family's adapters call.
  const auto restart_component_driver = [&execution_composition](
                                            const std::string &component_id,
                                            const std::stop_token stop) {
    return RestartComponentDriver(execution_composition, component_id, stop);
  };
  const auto enter_component_transport_effect =
      [weak = std::weak_ptr<ExecutionCompositionAccess>(execution_composition_owner)](
          const std::string &component_id) -> core::Result<std::shared_ptr<void>> {
        using Reply = core::Result<std::shared_ptr<void>>;
        const auto access = weak.lock();
        if (!access || !access->enter_transport_effect)
          return Reply::Err(core::MakeError("component_not_ready"));
        return access->enter_transport_effect(component_id);
      };
  const ComponentIoUpdateSink component_io_updates =
      [&installed_io_signal_runtime](const std::string &component_id,
                                     const std::vector<core::IoSignalUpdateDTO> &updates,
                                     const std::int64_t received_at_ns) {
        PublishComponentIoUpdates(installed_io_signal_runtime, component_id, updates,
                                  received_at_ns);
      };
  // The I/O devices' merged anomaly records (OD-579 (10)): each is posted whole,
  // once, as one non-operation journal row of the stable cell journal by the
  // device's background flush (never the device tick); Headless commits the row
  // to History and raises the alarm of a record with the reaction `alarm`. One
  // short Kernel state section, memory only; a row the queue cannot take or the
  // writer cannot write is counted and alarmed as every other row.
  const ComponentIoAnomalySink component_io_anomalies =
      [kernel = stable_kernel_owner, clock = detached_owner_clock](const IoAnomalyRecord &record) {
        auto error = IoAnomalyError(record);
        error.producer = "io_anomaly";
        core::JournalIoAnomalyRecorded row;
        row.component_id = std::string(record.device);
        row.anomaly = std::string(to_string(record.anomaly));
        row.alarm = record.alarm;
        row.error = std::move(error);
        row.occurred_at_ns = clock->now();
        kernel->post_io_anomaly_recorded(std::move(row));
      };
  execution_composition.addressed_kernel = stable_kernel_owner;
  execution_composition.operation_journal = stable_operation_journal;
  auto prepare_generic_recovery = std::make_shared<std::function<
      core::IComponentAdapter::PreparedRecovery(const std::string &)>>();
  auto prepare_adapter_recovery = std::make_shared<std::function<
      core::IComponentAdapter::PreparedRecovery(
          const std::string &, const std::shared_ptr<core::IComponentAdapter> &)>>();
  auto prepare_retained_recovery = std::make_shared<std::function<
      core::IComponentAdapter::PreparedRecovery(
          const std::string &, const std::shared_ptr<core::IComponentAdapter> &)>>();
  auto refresh_generic_recovery = std::make_shared<std::function<void()>>();
  // The cell's one component runtime, kept across Apply.
  // Every state change feeds the Kernel's cell latch and wakes the event
  // stream.
  // A successful `enable` opens the component's routes (`open_routes`)
  // before the action reports success.
  execution_composition.component_runtime = std::make_shared<HostComponentRuntime>(
      *detached_owner_clock,
      HostComponentRuntime::Hooks{
          [kernel = stable_kernel_owner](std::vector<core::ComponentState> states) {
            kernel->observe_component_states(std::move(states));
          },
          [&config, &execution_composition, &stable_cell_runtime_owner](
              const std::string &component_id) {
            std::shared_lock lock(execution_composition.mutex);
            const core::ControllableComponentId component(component_id);
            const auto *selected = execution_composition.product();
            // A component without compiled routes (sensor, I/O, passive,
            // simulator, owner) has nothing to open.
            if (selected == nullptr || !selected->bundle ||
                !HasCompiledComponentRoutes(
                    selected->bundle->value().desired_control_configurations,
                    selected->bundle->value().cell_graph.control_bindings, component))
              return core::Result<void>::Ok();
            const auto unavailable = [&] {
              link::ErrorDetailsComponentReferenceT details;
              details.component_id = component_id;
              return core::Result<void>::Err(
                  core::MakeError("component_route_unavailable", std::move(details)));
            };
            const auto *product = execution_composition.current;
            if (product == nullptr || !stable_cell_runtime_owner ||
                (!product->runtime && !product->gripper_route_owner))
              return unavailable();
            const auto package =
                LoadManagedBundleAtPinnedRoot(config, product->bundle->retained_bundle_id());
            if (!package) return unavailable();
            const auto opened = product->runtime
                ? OpenComponentRoutes(*product->bundle, package->package_root,
                                      product->publication_generation, *product->runtime,
                                      *stable_cell_runtime_owner, component,
                                      component_manager::SiteFactsOf(config.site_settings))
                : OpenComponentRoutes(*product->bundle, package->package_root,
                                      product->publication_generation,
                                      *product->gripper_route_owner,
                                      *stable_cell_runtime_owner, component,
                                      component_manager::SiteFactsOf(config.site_settings));
            if (opened.ok()) PrepareGripperMeasuredSourceAfterRouteOpen(*product, component);
            return opened;
          },
          // F8's component states and F19's lifecycle input (OD-456).
          [] {
            core::NotifyExecutionChange(core::kFactMarkCell | core::kFactMarkResetCapability);
          },
          [generic_io_fault, adapter_transport_fault, &installed_generic_io_membership,
           &installed_adapter_transport_membership, &installed_retained_transport_membership,
           line_stalls = execution_composition.engine_line_stalls,
           &execution_composition](const std::string &id)
              -> std::optional<core::Fault> {
            // V-H1a: an execution socket that can no longer accept is every
            // component's fault (the cell latches; the host keeps running).
            if (const auto accept = execution_composition.command_accept_fault.load(
                    std::memory_order_acquire))
              return *accept;
            // O10: a device whose engine-link line is full counts as stalled.
            if (auto fault = line_stalls->Fault(id)) return fault;
            // Stall snapshots are published independently of owner-held locks.
            // Check every owner of this exact component before asking its adapter.
            const auto stalled = [&](const auto &owner) -> std::optional<core::Fault> {
              if (!owner) return std::nullopt;
              const auto snapshot = owner->owner_stall();
              if (!snapshot) return std::nullopt;
              core::Fault stalled_owner;
              stalled_owner.code = core::FaultCode::kOwnerStalled;
              stalled_owner.operator_action = core::FaultOperatorAction::kNone;
              return stalled_owner;
            };
            const auto generic = installed_generic_io_membership.load();
            if (generic && std::any_of(generic->components.begin(), generic->components.end(),
                    [&](const auto &component) { return component.value() == id; }))
              if (auto fault = stalled(generic->owner)) return fault;
            const auto shared_adapter = installed_adapter_transport_membership.load();
            if (shared_adapter && std::any_of(shared_adapter->consumers.begin(), shared_adapter->consumers.end(),
                    [&](const auto &entry) { return entry.first == id; }))
              if (auto fault = stalled(shared_adapter->owner)) return fault;
            const auto retained_owners = installed_retained_transport_membership.load();
            if (retained_owners) {
              for (const auto &entry : retained_owners->entries) {
                if (entry.component != id) continue;
                const auto owners = entry.handle->PublishedTransportOwners();
                if (!owners) continue;
                if (auto fault = stalled(owners->machine)) return fault;
                if (auto fault = stalled(owners->epoch)) return fault;
              }
            }
            const auto membership = installed_generic_io_membership.load();
            auto owner = membership && std::any_of(membership->components.begin(), membership->components.end(),
                [&](const auto &component) { return component.value() == id; }) ? membership->owner : nullptr;
            auto fault = generic_io_fault->fault.load();
            if (owner && (fault || owner->executor_failure_started())) {
              if (fault) return *fault;
            } else {
              const auto adapters = installed_adapter_transport_membership.load();
              owner = adapters && std::any_of(adapters->consumers.begin(), adapters->consumers.end(),
                  [&](const auto &entry) { return entry.first == id; }) ? adapters->owner : nullptr;
              fault = adapter_transport_fault->fault.load();
              if (!owner || (!fault && !owner->executor_failure_started())) {
                const auto retained = installed_retained_transport_membership.load();
                if (!retained) return std::nullopt;
                const auto row = std::find_if(retained->entries.begin(), retained->entries.end(),
                    [&](const auto &entry) { return entry.component == id; });
                if (row == retained->entries.end()) return std::nullopt;
                const auto owners = row->handle->PublishedTransportOwners();
                if (!owners) return std::nullopt;
                owner = owners->machine && owners->machine->executor_failure_started()
                            ? owners->machine : owners->epoch;
                if (!owner || !owner->executor_failure_started()) return std::nullopt;
                fault.reset();
              }
              if (fault) return *fault;
            }
            return TransportFault(owner->executor_fault());
          },
          [prepare_generic_recovery](const std::string &id) {
            return *prepare_generic_recovery ? (*prepare_generic_recovery)(id)
                                             : core::IComponentAdapter::PreparedRecovery{};
          },
          [&execution_composition](const std::string &component_id, bool known_consumer)
              -> core::Result<std::shared_ptr<void>> {
            if (!known_consumer) return execution_composition.enter_transport_effect(component_id);
            auto permit = execution_composition.TryTransportEffect();
            if (!permit) {
              link::ErrorDetailsComponentActionT details;
              details.component_id = component_id;
              details.effect = "none";
              return core::Result<std::shared_ptr<void>>::Err(
                  core::MakeError("component_action_in_progress", std::move(details)));
            }
            return core::Result<std::shared_ptr<void>>::Ok(
                std::make_shared<ExecutionCompositionAccess::TransportAdmission>(std::move(*permit)));
          },
          [adapter_transport_fault, &installed_adapter_transport_membership,
           &installed_retained_transport_membership](const std::string &component_id, const core::IComponentAdapter *adapter)
              -> std::optional<core::ErrorDTO> {
            const auto *driver = dynamic_cast<const IoProviderDriverRecord *>(adapter);
            const auto owner = driver ? driver->RosOwner() : nullptr;
            // The failed owner the refusal names: its recorded fault travels
            // with it (C18).
            if (owner && owner->executor_failure_started())
              return owner->executor_failure_error(component_id);
            const auto adapters = installed_adapter_transport_membership.load();
            if (adapters &&
                (adapters->owner->executor_failure_started() || adapter_transport_fault->fault.load()) &&
                std::any_of(adapters->consumers.begin(), adapters->consumers.end(),
                            [&](const auto &entry) { return entry.first == component_id; }))
              return adapters->owner->executor_failure_error(component_id);
            const auto retained = installed_retained_transport_membership.load();
            if (!retained) return std::nullopt;
            for (const auto &entry : retained->entries) {
              if (entry.component != component_id) continue;
              const auto owners = entry.handle->PublishedTransportOwners();
              if (!owners) continue;
              for (const auto *failed : {owners->machine.get(), owners->epoch.get()})
                if (failed && failed->executor_failure_started())
                  return failed->executor_failure_error(component_id);
            }
            return std::nullopt;
          },
          [refresh_generic_recovery, &installed_retained_transport_membership,
           clock = detached_owner_clock]() -> std::optional<std::int64_t> {
            if (*refresh_generic_recovery) (*refresh_generic_recovery)();
            // OD-499 (57) F11: a pending gripper owner recovery's rest
            // evidence can only be sampled: the host reads again within its
            // period while one is pending, never otherwise.
            bool pending = false;
            const auto membership = installed_retained_transport_membership.load();
            if (membership)
              for (const auto &entry : membership->entries)
                for (const auto &gripper : entry.grippers)
                  if (gripper->participant_engine()) {
                    try { pending = gripper->participant_engine()->AdvanceGripperOwnerRecovery() || pending; }
                    catch (...) { pending = true; /* Sampled again at the period. */ }
                  }
            if (!pending) return std::nullopt;
            return clock->now() +
                   std::chrono::nanoseconds(core::kGripperOwnerRecoveryEvidencePeriod).count();
          },
          [&installed_generic_io_membership, &installed_adapter_transport_membership,
           &installed_retained_transport_membership](const std::string &id) {
            const auto generic = installed_generic_io_membership.load();
            const auto adapter = installed_adapter_transport_membership.load();
            const auto retained = installed_retained_transport_membership.load();
            return (generic && std::any_of(generic->components.begin(), generic->components.end(),
                                           [&](const auto &row) { return row.value() == id; })) ||
                   (adapter && std::any_of(adapter->consumers.begin(), adapter->consumers.end(),
                                           [&](const auto &row) { return row.first == id; })) ||
                   (retained && std::any_of(retained->entries.begin(), retained->entries.end(),
                                            [&](const auto &row) { return row.component == id; }));
          },
          [prepare_adapter_recovery, prepare_retained_recovery](const auto &id, const auto &adapter) {
            if (*prepare_adapter_recovery) {
              auto prepared = (*prepare_adapter_recovery)(id, adapter);
              if (prepared) return prepared;
            }
            return *prepare_retained_recovery ? (*prepare_retained_recovery)(id, adapter)
                                              : core::IComponentAdapter::PreparedRecovery{};
          },
          [&installed_adapter_transport_membership](const std::string &id) {
            const auto membership = installed_adapter_transport_membership.load();
            return membership && std::any_of(membership->consumers.begin(), membership->consumers.end(),
                                             [&](const auto &entry) { return entry.first == id; });
          },
          // OD-550 (4): a component entering an e-stop, protective stop or
          // fault starts a signal recording, its id as the trigger's reason.
          [recorder = host_motion_trace](HostComponentRuntime::StateIncident incident,
                                         const std::string &component_id, std::int64_t when_ns) {
            TriggerComponentIncident(*recorder, incident, component_id, when_ns);
          }});
  *prepare_adapter_recovery = [&, adapter_transport_fault](
      const std::string &id, const std::shared_ptr<core::IComponentAdapter> &addressed)
      -> core::IComponentAdapter::PreparedRecovery {
    const auto membership = installed_adapter_transport_membership.load();
    if (!membership || !addressed ||
        std::none_of(membership->consumers.begin(), membership->consumers.end(),
                     [&](const auto &entry) { return entry.first == id; }) ||
        (!adapter_transport_fault->fault.load() && !membership->owner->executor_failure_started()))
      return {};
    const auto accepted_at = std::chrono::steady_clock::now();
    const auto budget = membership->lifecycle_timeout_by_component.find(id);
    if (budget == membership->lifecycle_timeout_by_component.end() || budget->second <= 0)
      return [](std::stop_token) {
        core::ActionResult result;
        result.outcome = core::ActionOutcome::kFailed;
        result.error = core::ActionError{"component_not_ready", std::nullopt, std::nullopt,
                                          std::nullopt, {}};
        return result;
      };
    const auto recovery_deadline = accepted_at + std::chrono::nanoseconds(budget->second);
    auto admission = execution_composition.TryTransportRecovery();
    if (!admission) return [](std::stop_token) {
      core::ActionResult result;
      result.outcome = core::ActionOutcome::kFailed;
      result.error = core::ActionError{"component_action_in_progress", std::nullopt,
                                       std::nullopt, std::nullopt, {}};
      return result;
    };
    auto permit = std::make_shared<std::optional<ExecutionCompositionAccess::TransportAdmission>>(
        std::move(*admission));
    return [&, addressed, membership, permit = std::move(permit), adapter_transport_fault, recovery_deadline]
        (std::stop_token stop) mutable {
      const auto fail = [](std::string code) {
        core::ActionResult result;
        result.outcome = core::ActionOutcome::kFailed;
        result.error =
            core::ActionError{std::move(code), std::nullopt, std::nullopt, std::nullopt, {}};
        return result;
      };
      const auto fail_error = [](const core::ErrorDTO &error) {
        core::ActionResult result;
        result.outcome = core::ActionOutcome::kFailed;
        result.error = core::ActionError{
            error.code, error.reason, std::nullopt,
            error.external_text ? std::optional<core::ExternalText>(*error.external_text)
                                : std::nullopt,
            // The error's own inner cause when it has one (a refusal around
            // a validation problem), else the error itself (C18).
            error.cause ? std::optional<core::ErrorCause>(*error.cause)
                        : std::optional<core::ErrorCause>(core::AsCause(error))};
        return result;
      };
      if (stop.stop_requested())
        return fail("component_action_interrupted_by_stop");
      const auto continue_recover = [&](const auto &current_membership) {
        permit->reset();
        auto ordinary = execution_composition.TryTransportEffect();
        if (!ordinary) return fail("component_action_in_progress");
        if (installed_adapter_transport_membership.load() != current_membership)
          return fail("component_action_in_progress");
        if (current_membership->owner->executor_failure_started()) {
          // The owner's recorded fault: its reason, outside text and typed
          // cause (C18).
          const auto failure = current_membership->owner->executor_failure_error();
          core::ActionResult result;
          result.outcome = core::ActionOutcome::kFailed;
          result.error = core::ActionError{
              failure.code, failure.reason, std::nullopt,
              failure.external_text ? std::optional<core::ExternalText>(*failure.external_text)
                                    : std::nullopt,
              failure.cause ? std::optional<core::ErrorCause>(*failure.cause) : std::nullopt};
          return result;
        }
        return addressed->Run(core::ComponentAction::kRecover, stop);
      };
      std::shared_ptr<StagedAdapterTransportRecovery> staged;
      std::shared_ptr<ros2_control_execution::Ros2TransportResources> candidate;
      try {
        candidate = ros2_control_execution::Ros2TransportResources::rebuild_faulted(
            *membership->owner, recovery_deadline, [] {}, [&] {
              auto fresh = ros2_control_execution::Ros2TransportResources::create(
                  "manyforge_component_adapters", "/manyforge", 1U, host_ros_context_provider);
              fresh->enable_time_critical_callbacks();  // OD-66
              InstallGenericIoFaultObserver(fresh, adapter_transport_fault, stable_observation_wake);
              candidate = fresh;
              return fresh;
            }, [&](auto &fresh) {
              auto prepared = StageAdapterTransportRecovery(membership->consumers, membership->owner, candidate);
              if (!prepared.ok()) throw core::TypedError(prepared.error());
              staged = std::move(prepared.value());
              fresh.start();
            });
      } catch (const core::TypedError &error) {
        return fail_error(error.error());
      } catch (const core::ProblemError &error) {
        // A transport rebuild's validation problem is the cause; the recovery
        // keeps its own component refusal (C18, C24).
        auto refused = core::MakeError("component_not_ready");
        core::SetCause(refused,
                       error.AsError<link::ErrorDetailsInvalidRequestT>("invalid_request"));
        return fail_error(refused);
      } catch (const std::exception &error) {
        auto refused = core::MakeError("component_not_ready");
        core::SetExternalText(refused, error.what());
        return fail_error(refused);
      }
      if (stop.stop_requested()) return fail("component_action_interrupted_by_stop");
      auto replacement_membership = std::make_shared<InstalledAdapterTransportMembership>(*membership);
      replacement_membership->owner = candidate;
      const auto old_fault = adapter_transport_fault->fault.load();
      bool activation_failed = false;
      {
        std::lock_guard lock(managed_composition_mutex);
        std::unique_lock execution_lock(execution_composition.mutex);
        if (installed_adapter_transport_membership.load() != membership ||
            adapter_transport.load() != membership->owner || !active_managed_composition ||
            execution_composition.current != active_managed_composition.get() ||
            candidate->executor_failure_started())
          return fail("component_action_in_progress");
        const auto committed = CommitAdapterTransportRecovery(*staged);
        if (!committed.ok()) return fail_error(committed.error());
        adapter_transport.store(candidate);
        adapter_transport_fault->authoritative_owner.store(candidate);
        installed_adapter_transport_membership.store(replacement_membership);
        const auto activated = ActivateAdapterTransportRecovery(*staged, candidate);
        activation_failed = !activated.ok();
      }
      if (activation_failed || candidate->executor_failure_started()) {
        PublishGenericIoFault(candidate, adapter_transport_fault, stable_observation_wake);
        return fail("component_not_ready");
      }
      auto expected_fault = old_fault;
      (void)adapter_transport_fault->fault.compare_exchange_strong(expected_fault, nullptr);
      return continue_recover(replacement_membership);
    };
  };
  *prepare_retained_recovery = [&](const std::string &id,
      const std::shared_ptr<core::IComponentAdapter> &addressed)
      -> core::IComponentAdapter::PreparedRecovery {
    const auto membership = installed_retained_transport_membership.load();
    if (!membership || !addressed) return {};
    const auto found = std::find_if(membership->entries.begin(), membership->entries.end(),
        [&](const auto &entry) { return entry.component == id; });
    if (found == membership->entries.end() || !found->handle) return {};
    const auto handle = found->handle;
    const auto owners = handle->PublishedTransportOwners();
    if (!owners || !((owners->machine && owners->machine->executor_failure_started()) ||
                     (owners->epoch && owners->epoch->executor_failure_started()))) return {};
    auto admission = execution_composition.TryTransportRecovery();
    if (!admission) return [](std::stop_token) {
      core::ActionResult result;
      result.outcome = core::ActionOutcome::kFailed;
      result.error = core::ActionError{"component_action_in_progress", std::nullopt,
                                       std::nullopt, std::nullopt, {}};
      return result;
    };
    auto permit = std::make_shared<std::optional<ExecutionCompositionAccess::TransportAdmission>>(
        std::move(*admission));
    return [&, membership, handle, owners, addressed, permit = std::move(permit)]
        (std::stop_token stop) mutable {
      const auto fail = [] {
        core::ActionResult result;
        result.outcome = core::ActionOutcome::kFailed;
        result.error = core::ActionError{"component_action_in_progress", std::nullopt,
                                         std::nullopt, std::nullopt, {}};
        return result;
      };
      if (installed_retained_transport_membership.load() != membership)
        return fail();
      RetainedRos2ControlRuntimeHandle::TransportOwners replacement;
      auto result = handle->RecoverFaultedOwner(*owners, stop, replacement);
      if (result.outcome != core::ActionOutcome::kSucceeded) return result;
      if (!replacement.machine) return fail();
      permit->reset();
      auto ordinary = execution_composition.TryTransportEffect();
      if (!ordinary) return fail();
      if (installed_retained_transport_membership.load() != membership) return fail();
      return addressed->Run(core::ComponentAction::kRecover, stop);
    };
  };
  *refresh_generic_recovery = [&, generic_io_fault] {
    if (!generic_io_fault->fault.load() || !generic_io_fault->rebuilt_owner.load()) return;
    const auto fault = generic_io_fault->fault.load();
    const auto rebuilt = generic_io_fault->rebuilt_owner.load();
    const auto snapshot = generic_io_fault->rebuilt_snapshot.load();
    const auto membership = installed_generic_io_membership.load();
    if (!fault || !rebuilt || !snapshot || !membership || membership->owner != rebuilt)
      return;
    if (rebuilt->executor_failure_started()) return;
    if (installed_generic_io_membership.load() != membership ||
        generic_io_fault->rebuilt_owner.load() != rebuilt || rebuilt->executor_failure_started())
      return;
    auto expected = fault;
    if (generic_io_fault->fault.compare_exchange_strong(expected, nullptr)) {
      auto old_snapshot = snapshot;
      (void)generic_io_fault->rebuilt_snapshot.compare_exchange_strong(old_snapshot, nullptr);
      auto old_owner = rebuilt;
      (void)generic_io_fault->rebuilt_owner.compare_exchange_strong(old_owner, nullptr);
    }
  };

  *prepare_generic_recovery = [&, generic_io_fault, refresh_generic_recovery](const std::string &id)
      -> core::IComponentAdapter::PreparedRecovery {
    const auto membership = installed_generic_io_membership.load();
    if (!membership || (!generic_io_fault->fault.load() && !membership->owner->executor_failure_started()) ||
        std::none_of(membership->components.begin(), membership->components.end(),
                     [&](const auto &component) { return component.value() == id; }))
      return {};
    const auto accepted_at = std::chrono::steady_clock::now();
    const auto budget = membership->lifecycle_timeout_by_component.find(id);
    if (budget == membership->lifecycle_timeout_by_component.end() || budget->second <= 0)
      return [](std::stop_token) {
        core::ActionResult result;
        result.outcome = core::ActionOutcome::kFailed;
        result.error = core::ActionError{"component_not_ready", std::nullopt, std::nullopt,
                                          std::nullopt, {}};
        return result;
      };
    const auto recovery_deadline = accepted_at + std::chrono::nanoseconds(budget->second);
    auto accepted_permit = execution_composition.TryTransportRecovery();
    if (!accepted_permit) {
      return [](std::stop_token) {
        core::ActionResult result;
        result.outcome = core::ActionOutcome::kFailed;
        result.error = core::ActionError{"component_action_in_progress", std::nullopt,
                                         std::nullopt, std::nullopt, {}};
        return result;
      };
    }
    auto permit = std::make_shared<ExecutionCompositionAccess::TransportAdmission>(
        std::move(*accepted_permit));
    auto attempt = generic_io_fault->attempt.load();
    if (!attempt) {
      auto fresh = std::make_shared<GenericIoRecoveryAttempt>();
      if (generic_io_fault->attempt.compare_exchange_strong(attempt, fresh)) attempt = std::move(fresh);
    }
    return [&, membership, attempt, permit = std::move(permit), generic_io_fault,
            refresh_generic_recovery, recovery_deadline](std::stop_token stop) {
      static_cast<void>(permit);
      const auto fail = [](std::string code) {
        core::ActionResult result;
        result.outcome = core::ActionOutcome::kFailed;
        result.error =
            core::ActionError{std::move(code), std::nullopt, std::nullopt, std::nullopt, {}};
        return result;
      };
      const auto fail_error = [](const core::ErrorDTO &error) {
        core::ActionResult result;
        result.outcome = core::ActionOutcome::kFailed;
        result.error = core::ActionError{
            error.code, error.reason, std::nullopt,
            error.external_text ? std::optional<core::ExternalText>(*error.external_text)
                                : std::nullopt,
            // The error's own inner cause when it has one (a refusal around
            // a validation problem), else the error itself (C18).
            error.cause ? std::optional<core::ErrorCause>(*error.cause)
                        : std::optional<core::ErrorCause>(core::AsCause(error))};
        return result;
      };
      if (attempt->started.exchange(true))
        return fail("component_action_in_progress");
      struct FinishAttempt final {
        std::shared_ptr<GenericIoFaultState> state;
        std::shared_ptr<GenericIoRecoveryAttempt> attempt;
        ~FinishAttempt() { (void)state->attempt.compare_exchange_strong(attempt, nullptr); }
      } finish{generic_io_fault, attempt};
      if (stop.stop_requested()) return fail("component_action_interrupted_by_stop");
      if (generic_io_fault->rebuilt_owner.load() == membership->owner &&
          !membership->owner->executor_failure_started()) {
        (*refresh_generic_recovery)();
        if (generic_io_fault->fault.load())
          return fail("component_action_result_not_observed");
        core::ActionResult result;
        result.outcome = core::ActionOutcome::kSucceeded;
        return result;
      }
      Composition *selected = nullptr;
      std::optional<core::ActiveBundlePublicationGeneration> generation;
      std::shared_ptr<CompositionIoOwnerRecoverySnapshot> snapshot;
      std::shared_ptr<void> old_bridge;
      bool bridge_required = false;
      const auto previous_snapshot = generic_io_fault->rebuilt_snapshot.load();
      const auto previous_owner = generic_io_fault->rebuilt_owner.load();
      static_cast<void>(previous_snapshot);
      static_cast<void>(previous_owner);
      bool failed_after_commit = false;
      {
        std::lock_guard lock(managed_composition_mutex);
        std::shared_lock execution_lock(execution_composition.mutex);
        if (installed_generic_io_membership.load() != membership ||
            generic_io_transport != membership->owner || !active_managed_composition ||
            execution_composition.current != active_managed_composition.get())
          return fail("component_action_in_progress");
        selected = active_managed_composition.get();
        generation = selected->publication_generation;
        old_bridge = selected->component_stream_sample_bridge;
        bridge_required = bool(old_bridge);
        const std::array<const Composition *, 1> roots{selected};
        snapshot = CaptureCompositionIoOwnerRecovery(roots, membership->owner);
      }
      const auto closed = CloseCompositionIoOwnerRecovery(*snapshot);
      if (!closed.ok()) return fail_error(closed.error());
      if (stop.stop_requested())
        return fail("component_action_interrupted_by_stop");
      std::shared_ptr<CompositionIoOwnerRecoveryStage> staged;
      std::shared_ptr<ros2_control_execution::Ros2TransportResources> candidate;
      std::shared_ptr<void> bridge;
      auto bridge_active = std::make_shared<std::atomic<bool>>(false);
      try {
        candidate = ros2_control_execution::Ros2TransportResources::rebuild_faulted(
            *membership->owner, recovery_deadline, [] {},
            [&] {
              auto fresh = ros2_control_execution::Ros2TransportResources::create(
                  "manyforge_generic_io", "/", 1U, host_ros_context_provider);
              fresh->enable_time_critical_callbacks();  // OD-66
              InstallGenericIoFaultObserver(fresh, generic_io_fault, stable_observation_wake);
              candidate = fresh;
              return fresh;
            },
            [&](auto &fresh) {
              auto prepared = StageCompositionIoOwnerRecovery(snapshot, candidate);
              if (!prepared.ok()) throw core::TypedError(prepared.error());
              staged = std::move(prepared.value());
              if (bridge_required)
                bridge = InstallComponentStreamSampleBridge(
                    fresh.node(), host_component_stream_health(), candidate, bridge_active);
              fresh.start();
            });
      } catch (const core::TypedError &error) {
        return fail_error(error.error());
      } catch (const core::ProblemError &error) {
        auto refused = core::MakeError("component_not_ready");
        core::SetCause(refused,
                       error.AsError<link::ErrorDetailsInvalidRequestT>("invalid_request"));
        return fail_error(refused);
      } catch (const std::exception &error) {
        auto refused = core::MakeError("component_not_ready");
        core::SetExternalText(refused, error.what());
        return fail_error(refused);
      }
      if (stop.stop_requested()) return fail("component_action_interrupted_by_stop");
      auto replacement_membership = std::make_shared<InstalledGenericIoMembership>(*membership);
      replacement_membership->owner = candidate;
      {
        std::lock_guard lock(managed_composition_mutex);
        std::unique_lock execution_lock(execution_composition.mutex);
        if (installed_generic_io_membership.load() != membership ||
            active_managed_composition.get() != selected ||
            execution_composition.current != selected ||
            generic_io_transport != membership->owner ||
            selected->publication_generation != *generation || candidate->executor_failure_started())
          return fail("component_action_in_progress");
        const auto committed = CommitCompositionIoOwnerRecovery(*staged);
        if (!committed.ok()) return fail_error(committed.error());
        selected->io_transport = candidate;
        for (const auto &participant : selected->participant_compositions)
          if (participant && participant->io_transport == membership->owner)
            participant->io_transport = candidate;
        selected->component_stream_sample_bridge = bridge;
        component_stream_bridge_slot.owner = candidate;
        component_stream_bridge_slot.bridge = bridge;
        generic_io_transport = candidate;
        generic_io_fault->authoritative_owner.store(candidate);
        if (candidate->executor_failure_started()) {
          generic_io_fault->rebuilt_snapshot.store(nullptr);
          generic_io_fault->rebuilt_owner.store(nullptr);
          installed_generic_io_membership.store(replacement_membership);
          failed_after_commit = true;
        } else {
          generic_io_fault->rebuilt_snapshot.store(snapshot);
          generic_io_fault->rebuilt_owner.store(candidate);
          installed_generic_io_membership.store(replacement_membership);
          ActivateCompositionIoOwnerRecovery(*staged);
          bridge_active->store(true, std::memory_order_release);
        }
      }
      if (failed_after_commit) {
        PublishGenericIoFault(candidate, generic_io_fault, stable_observation_wake);
        return fail("component_not_ready");
      }
      (*refresh_generic_recovery)();
      if (generic_io_fault->fault.load())
        return fail("component_action_result_not_observed");
      core::ActionResult result;
      result.outcome = core::ActionOutcome::kSucceeded;
      return result;
    };
  };
  // Every Stop the Kernel accepts interrupts the component actions it names
  // (PD-2): its own components, the covered participants' components, a
  // group Stop's bound components; every action for the cell-wide Stops.
  component_action_stop_listener.runtime = execution_composition.component_runtime;
  stable_kernel_owner->set_stop_listener(&component_action_stop_listener);
  CommittedToolPayloadFollower payload_follower([&] {
    // The handles are copied under the composition lock; the payload sends
    // (vendor calls) run after it is released (OD-69 F1).
    std::vector<std::shared_ptr<RetainedRos2ControlRuntimeHandle>> handles;
    {
      std::shared_lock lock(execution_composition.mutex);
      if (!execution_composition.current) return;
      const auto collect = [&](const Composition &component) {
        if (component.direct_control_motion_binding &&
            component.ros2_control_runtime_handle && component.planner_scene_projection)
          handles.push_back(component.ros2_control_runtime_handle);
      };
      collect(*execution_composition.current);
      for (const auto &peer : execution_composition.current->participant_compositions)
        collect(*peer);
    }
    for (const auto &handle : handles)
      static_cast<void>(handle->FollowLatestCommittedToolPayload());
  });
  const auto wake_payload_follower = [&] { payload_follower.Notify(); };
  {
    std::lock_guard lock(projection_snapshot_wake.mutex);
    projection_snapshot_wake.notify = wake_payload_follower;
  }
  struct ClearProjectionSnapshotWake final {
    ProjectionSnapshotWake &wake;
    ~ClearProjectionSnapshotWake() {
      std::lock_guard lock(wake.mutex);
      wake.notify = {};
    }
  } clear_projection_snapshot_wake{projection_snapshot_wake};
  // The installed Apply's outcome as its claim release stated it; absent while
  // that Apply is pending. Lock-free, so the surface lane reads it too.
  std::atomic<std::shared_ptr<const core::ManagerApplyReleaseOutcomeDTO>>
      installed_apply_outcome;
  // Whether `apply` succeeded (true), failed (false) or is pending (nullopt).
  const auto apply_outcome =
      [&installed_apply_outcome](const core::NamedApplyPublicationTransactionDTO &apply)
      -> std::optional<bool> {
    const auto outcome = installed_apply_outcome.load(std::memory_order_acquire);
    if (!outcome || outcome->apply_id != apply.apply_id ||
        outcome->apply_generation != apply.apply_generation)
      return std::nullopt;
    return outcome->succeeded;
  };
  execution_composition.prepare_program_blackboard_context = [&](const auto &scope) {
    return EnsureAppliedProgramBlackboardContext(
        execution_composition, *stable_kernel_owner, apply_outcome, scope);
  };
  // O20 (S1.7 (b)): memory only, the composition by try_lock. True while the
  // installed product's NamedApply is still pending; nullopt while an Apply
  // holds the composition (not ready yet).
  execution_composition.program_blackboard_apply_pending =
      [&execution_composition, apply_outcome]() -> std::optional<bool> {
    std::shared_lock lock(execution_composition.mutex, std::try_to_lock);
    if (!lock.owns_lock()) return std::nullopt;
    const auto *product = execution_composition.product();
    if (product == nullptr || !product->origin_named_apply) return false;
    return !apply_outcome(*product->origin_named_apply).has_value();
  };

  // Program Reset of Mock arm positions reads the component runtime.
  ConfigureProgramResetPositionAccess(execution_composition,
      config.application_start_id);

  host_detail::RequestKeyMinter request_keys;
  ManagedExecutionSurfaceControl execution_surface_control(
      config.execution_run_root, &execution_composition,
      &manager_liveness_admission,
      config.application_start_id, &request_keys);
  // OD-506 (77) S1: the host keeps its own free text in the Manager's History.
  execution_surface_control.manager_run_root = config.manager_run_root;
  execution_surface_control.event_sessions = &event_sessions;
  // OD-541 (1): the urgent links' host ends; the surface owns them.
  execution_surface_control.urgent_links = {config.urgent_manager_fd, config.urgent_headless_fd,
                                            config.urgent_engine_fd};
  // An I/O device's counters changed (its own lane, after an anomaly batch):
  // the running surface hands them to the Program's keys and the rules' slots.
  // The components outlive `execution_surface_control` (their composition is
  // declared earlier), so the hook reaches the control only through this
  // gate; it is closed, with no push running, before the control is destroyed.
  struct IoAnomalyPushGate final {
    std::mutex mutex;
    std::condition_variable idle;
    std::size_t running{};
    ManagedExecutionSurfaceControl *control{};
  };
  const auto io_anomaly_gate = std::make_shared<IoAnomalyPushGate>();
  io_anomaly_gate->control = &execution_surface_control;
  struct IoAnomalyGateClose final {
    std::shared_ptr<IoAnomalyPushGate> gate;
    ~IoAnomalyGateClose() {
      std::unique_lock lock(gate->mutex);
      gate->control = nullptr;
      gate->idle.wait(lock, [&] { return gate->running == 0U; });
    }
  } const io_anomaly_gate_close{io_anomaly_gate};
  const ComponentIoAnomalyChanged component_io_anomaly_changed =
      [gate = io_anomaly_gate](const std::string &component_id) {
        ManagedExecutionSurfaceControl *control = nullptr;
        {
          std::lock_guard lock(gate->mutex);
          control = gate->control;
          if (control != nullptr) ++gate->running;
        }
        if (control == nullptr) return;
        PushManagedExecutionSurfaceIoAnomalyCounters(*control, component_id);
        {
          std::lock_guard lock(gate->mutex);
          --gate->running;
        }
        gate->idle.notify_all();
      };
  // The same two hand-offs for the I/O write models the host installs itself
  // (the Mock loop-back, the ROS boolean outputs): their anomalies reach
  // History, the alarms and the Program's keys as a model-form component's do.
  const IoAnomalyReporting host_io_anomaly_reporting{component_io_anomalies,
                                                     component_io_anomaly_changed};
  std::jthread execution_surface([&](const std::stop_token stop_token) {
    static_cast<void>(::pthread_setname_np(::pthread_self(), "mf_cmd_lane"));
    RunManagedExecutionCommandSurface(execution_surface_control, stop_token);
  });
  {
    std::unique_lock lock(execution_surface_control.state_mutex);
    const auto signaled = execution_surface_control.state_changed.wait_for(
        lock, std::chrono::seconds(5), [&] {
          return execution_surface_control.ready ||
                 execution_surface_control.failure != nullptr;
        });
    Require(signaled, "managed execution command surface startup timed out");
    if (execution_surface_control.failure != nullptr) {
      std::rethrow_exception(execution_surface_control.failure);
    }
    Require(execution_surface_control.ready,
            "managed execution command surface did not become ready");
  }
  core::LogLine(core::LogSeverity::kInfo, "execution host start-up: command surface ready");
  // The last Apply this host installed (the Manager then
  // publishes it); the liveness rebind to its successor checks it.
  std::optional<HostApplySelection> installed_apply;
  std::atomic<std::shared_ptr<const HostApplySelection>> installed_liveness_handoff;
  // The Manager's release of an Apply's claim carries that Apply's outcome.
  // Failed Apply keeps the ordinary release path and never activates the
  // candidate.
  std::function<core::Result<void>()> restore_current_logical_product;
  const auto activate_globals_before_claim_release =
      [&](const core::CellAdmissionClaimReleaseDTO &release,
          const core::ManagerApplyReleaseOutcomeDTO *outcome)
      -> core::Result<void> {
    using Reply = core::Result<void>;
    if (outcome == nullptr)
      return Reply::Ok();
    {
      std::lock_guard lock(managed_composition_mutex);
      if (installed_apply && installed_apply->apply_id == outcome->apply_id &&
          installed_apply->apply_generation == outcome->apply_generation)
        installed_apply_outcome.store(
            std::make_shared<const core::ManagerApplyReleaseOutcomeDTO>(*outcome),
            std::memory_order_release);
    }
    // O20 (S1.7 (b)): a NamedApply's outcome ends a value source's
    // `program_bb_named_apply_pending` wait; marked after the unlock.
    core::NotifyExecutionChange(core::kFactMarkValueSources | core::kFactMarkCell);
    // A Manager claim is found by its Apply id; an authoring parent, which
    // has no transaction id, by the release's claim generation.
    std::optional<core::CellAdmissionClaimDTO> claim;
    if (release.owner_transaction_id)
      claim = stable_kernel_owner->ReadHeldCellAdmissionClaim(
          core::CellAdmissionClaimKindDTO::kManagerApply,
          *release.owner_transaction_id);
    if (!claim)
      for (auto &held : stable_kernel_owner->ReadHeldCellAdmissionClaims(
               core::CellAdmissionClaimKindDTO::kAuthoringMutation))
        if (held.claim_generation == release.claim_generation)
          claim = std::move(held);
    if (!claim)
      return Reply::Ok();
    std::optional<core::NamedApplyPublicationTransactionDTO> origin;
    {
      std::lock_guard lock(managed_composition_mutex);
      std::shared_lock execution_lock(execution_composition.mutex);
      if (const auto *product = execution_composition.product())
        origin = product->origin_named_apply;
      else if (installed_apply)
        origin = core::NamedApplyPublicationTransactionDTO{
            installed_apply->apply_id, installed_apply->apply_generation};
    }
    // The released claim is the installed product's parent exactly when the
    // release settles the product's own Apply.
    if (!origin || origin->apply_id != outcome->apply_id ||
        origin->apply_generation != outcome->apply_generation)
      return Reply::Ok();
    if (release.owner_role != claim->intent.owner_role ||
        release.claim_generation != claim->claim_generation ||
        release.acquired_admission_generation !=
            claim->acquired_admission_generation)
      return Reply::Err(core::MakeError(
          "invalid_request", core::ErrorReason::io_global_rule_parent_mismatch));
    if (!outcome->succeeded)
      return Reply::Ok();
    bool has_product;
    {
      std::shared_lock lock(execution_composition.mutex);
      has_product = execution_composition.product() != nullptr;
    }
    if (!has_product && restore_current_logical_product) {
      const auto restored = restore_current_logical_product();
      if (!restored.ok()) return restored;
    }
    return EnsureAppliedGlobalIoRuleCatalog(execution_composition,
                                            *stable_kernel_owner);
  };
  const auto confirm_installed_projection_set = [&](const auto &request) {
    auto bundle = active_managed_composition != nullptr
                      ? active_managed_composition->bundle
                      : std::shared_ptr<const deployment::RetainedBundle>{};
    if (bundle == nullptr ||
        bundle->retained_bundle_id() !=
            request.candidate_projection_revision.retained_bundle_id) {
      const auto selected = LoadManagedBundleAtPinnedRoot(
          config, request.candidate_projection_revision.retained_bundle_id);
      Require(selected.has_value(),
              "installed projection provider set has no verified bundle");
      bundle = selected->bundle;
    }
    Require(bundle->value().cell_graph.graph_revision ==
                request.candidate_projection_revision.graph_revision,
            "installed projection provider set has a different graph");
    projections.ConfirmInstalledProjectionSet(*bundle);
  };
  const auto publish_installed_liveness_handoff = [&](const auto &request) {
    installed_liveness_handoff.store(
        std::make_shared<const HostApplySelection>(request),
        std::memory_order_release);
  };
  std::exception_ptr managed_composition_failure;

  const auto stable_addressed_kernel = [&]() -> core::ResourceAddressedExecutionKernel* {
    return stable_kernel_owner;
  };

  const auto snapshot_registration_engines = [](const Composition &composition) {
    std::set<core::IResolvedParticipantExecutionEngine *> engines;
    // Use the same complete inventory installed in the stable Kernel. Its
    // borrowed subscriptions include subordinate I/O output engines too.
    for (const auto &registration : NativeCellComponentRegistrations(composition)) {
      Require(registration.engine != nullptr,
              "composition registration has no execution engine");
      engines.insert(registration.engine);
    }
    // A qualified input-only component legitimately has no engine.
    return engines;
  };

  // Collect exact registration and process identities as well as the owner
  // pins used by the transitive handle/backend closure.
  const auto collect_pending_protection = [&](const PendingDiscard &pending,
                                              std::vector<ProtectedCompositionPins> &pins,
                                              std::set<core::IResolvedParticipantExecutionEngine *> &engines) {
    CollectRetainedPendingProtection(pending, pins, engines, snapshot_registration_engines);
  };

  // Runs on the Manager lane while the Kernel and all final-slot owners live.
  // Failed entries retain their full typed pins and are retried later.
  const auto retry_pending_discards = [&](std::chrono::steady_clock::time_point host_deadline =
                                               std::chrono::steady_clock::time_point::max()) noexcept {
    std::vector<PendingDiscard> batch = std::move(pending_discards);
    pending_discards.clear();
    SettleApplyPendingSnapshots(
        batch, pending_discards,
        {active_managed_composition.get(), prepared_managed_composition.get(),
         failed_prepared_composition.get(), retired_managed_composition.get()},
        stable_addressed_kernel, snapshot_registration_engines, collect_pending_protection,
        nullptr, host_deadline);
    return pending_discards.empty();
  };

  const Composition *retired_failure_reported_for = nullptr;
  const auto try_release_retired_composition = [&] {
    std::vector<ProtectedCompositionPins> pending_pins;
    std::set<core::IResolvedParticipantExecutionEngine *> pending_engines;
    for (const auto &pending : pending_discards)
      collect_pending_protection(pending, pending_pins, pending_engines);
    TryReleaseRetiredComposition(
        managed_composition_mutex, active_managed_composition,
        prepared_managed_composition, failed_prepared_composition,
        retired_managed_composition, retired_registration_engines,
        retired_failure_reported_for, retiring_occupancy_map, stable_addressed_kernel,
        snapshot_registration_engines, IndexNativeComponentCompositions,
        [](const auto &process) {
          return host_controller_launch_supervisor().retire_exact(process);
        }, [&] { projections.ReclaimRetiredProjections(); },
        [](bool condition, const char *message) { Require(condition, message); }, pending_pins, pending_engines);
  };

  // A Scenario composition refusal fails only its own Apply (through the
  // composition RPC); the main loop keeps the runtime running for it.
  const auto rethrow_composition_failure = [&](const bool keep_running_on_refusal = false) {
    std::exception_ptr failure;
    {
      std::lock_guard lock(managed_composition_mutex);
      failure = managed_composition_failure;
    }
    if (failure != nullptr &&
        !(keep_running_on_refusal && host_detail::IsScenarioCompositionRefusal(failure))) {
      std::rethrow_exception(failure);
    }
    {
      std::lock_guard lock(execution_surface_control.state_mutex);
      failure = execution_surface_control.failure;
    }
    if (failure != nullptr) {
      std::rethrow_exception(failure);
    }
  };

  // The one Apply call of the Manager, made while it holds
  // this Apply's Kernel configuration fence. A known refusal is a failed
  // result; anything else throws and the RPC reports it (effects unknown).
  RpcTiming composition_timing;
  std::chrono::steady_clock::time_point composition_request_received{};
  std::int64_t composition_request_received_unix_ms = 0;
  const auto apply_on_host = [&](const component_manager::HostApplyRequest &request)
      -> component_manager::HostApplyResult {
    using component_manager::HostApplyOutcome;
    // OD-414: while this Apply runs, a speed change is refused at once.
    struct ApplyInProgressMark final {
      std::atomic<bool> &mark;
      ~ApplyInProgressMark() { mark.store(false, std::memory_order_release); }
    } apply_in_progress{execution_composition.apply_in_progress};
    apply_in_progress.mark.store(true, std::memory_order_release);
    const auto failed = [](core::ErrorDTO error) {
      return component_manager::HostApplyResult{HostApplyOutcome::kFailed, std::move(error)};
    };
    const std::function<void(std::vector<PendingDiscard> &)> settle_snapshots = [&](auto &snapshots) {
      SettleApplyPendingSnapshots(
          snapshots, pending_discards,
          {active_managed_composition.get(), prepared_managed_composition.get(),
           failed_prepared_composition.get(), retired_managed_composition.get()},
          stable_addressed_kernel, snapshot_registration_engines, collect_pending_protection);
    };
    ApplyPendingSnapshotCleanup apply_cleanup{{}, settle_snapshots};
    Require(request.valid(), "host Apply request is invalid");
    auto transport_admission = execution_composition.TryTransportEffect();
    if (!transport_admission) {
      link::ErrorDetailsComponentActionT details;
      details.effect = "none";
      return failed(core::MakeError("component_action_in_progress", std::move(details)));
    }
    Require(manager_liveness_receiver_config.has_value(),
            "host Apply arrived before the Manager's liveness lease");
    const auto fence = fence_owner.HeldApplyFence(request.apply);
    Require(fence.has_value(), "host Apply has no held Apply fence");

    try_release_retired_composition();
    rethrow_composition_failure();

    const auto predecessor = read_current_publication();
    const auto predecessor_bundle = LoadManagedBundleAtPinnedRoot(
        config, predecessor.request.candidate_retained_bundle_id);
    const auto candidate_bundle =
        LoadManagedBundleAtPinnedRoot(config, request.candidate_retained_bundle_id);
    Require(predecessor_bundle && candidate_bundle &&
                candidate_bundle->bundle->value().cell_graph.graph_revision ==
                    request.candidate_graph_revision,
            "host Apply products are unavailable from the pinned roots");
    // The Scene revision here is the predecessor publication's; the Manager
    // publishes the one its Scene owner held when the Apply began, so the
    // publication is matched by projection identity, not Scene revision.
    const HostApplySelection selection{
        request.apply.apply_id,
        request.apply.apply_generation,
        predecessor.request.candidate_projection_revision,
        {request.candidate_retained_bundle_id, request.candidate_graph_revision,
         predecessor.request.candidate_projection_revision.scene_revision},
        predecessor.publication_generation,
        predecessor.durable_public_pointer_content_digest,
        fence->configuration_fence_id,
        fence->configuration_fence_generation,
        fence->expected_scope,
        deployment::derive_apply_component_delta(*predecessor_bundle->bundle,
                                                 *candidate_bundle->bundle, site_facts),
        request.removed_components,
        request.removed_domains,
        request.program};
    const auto fence_query = selection.fence_query();
    core::LogLine(core::LogSeverity::kInfo,
                  core::LogText("native composition install: start apply=",
                                selection.apply_id.value(), " received_unix_ms=",
                                composition_request_received_unix_ms));
    const auto install_started = std::chrono::steady_clock::now();
    const auto install_ms = [&install_started] {
      return std::chrono::duration_cast<std::chrono::milliseconds>(
                 std::chrono::steady_clock::now() - install_started)
          .count();
    };

    auto parent_claim = stable_kernel_owner->ReadHeldCellAdmissionClaim(
        core::CellAdmissionClaimKindDTO::kManagerApply,
        core::CellAdmissionOwnerTransactionId(selection.apply_id));
    if (!parent_claim)
      parent_claim = stable_kernel_owner->ReadHeldCellAdmissionClaim(
          core::CellAdmissionClaimKindDTO::kAuthoringMutation);
    Require(parent_claim.has_value(), "host Apply has no held parent claim");

    // The installed owners this Apply keeps (same runtime identity, live
    // process) and the processes of removed and replaced components.
    std::multimap<core::ControllableComponentId, RetainedComponentSnapshot> retained_snapshots;
    std::vector<core::ControllableComponentId> actual_retained_components;
    std::vector<std::shared_ptr<ControllerLaunchProcess>> processes_to_retire;
    // A Program/Scene-only Apply keeps every component owner and refreshes
    // only its publication view; any other Apply re-seals its kept owners.
    bool keeps_every_view = false;
    bool retention_plan_holds = true;
    {
      std::lock_guard lock(managed_composition_mutex);
      // A component's owner views (one per gripper target of a tool with
      // several) are kept together or not at all.
      std::multimap<core::ControllableComponentId, const Composition *> keepers;
      std::shared_lock execution_lock(execution_composition.mutex);
      const std::array<const Composition *, 3> roots{active_managed_composition.get(),
                                                     retired_managed_composition.get(),
                                                     failed_prepared_composition.get()};
      std::set<const Composition *> included_roots;
      std::set<const ControllerLaunchProcess *> included_processes;
      for (const auto *root : roots) {
        if (!root || !included_roots.insert(root).second) continue;
        const auto owners = IndexNativeComponentCompositions(*root);
        for (auto view = owners.begin(); view != owners.end();) {
          const auto &id = view->first;
          const auto views = owners.equal_range(id);
          view = views.second;
          if (keepers.contains(id)) continue;
          const auto wanted =
              deployment::derive_component_runtime_identity(*candidate_bundle->bundle, site_facts, id);
          // The first gripper view owns the component's one launch. Other
          // targets share its handle but have no process of their own.
          const auto *primary = views.first->second;
          const bool keep = std::all_of(views.first, views.second, [&](const auto &row) {
            const auto *owner = row.second;
            const bool owns_io = owner->io_provider_drivers && !owner->io_provider_drivers->empty();
            const bool owns_physical = owner->runtime || owner->gripper_runtime;
            const auto installed =
                deployment::derive_component_runtime_identity(*owner->bundle, site_facts, id);
            const bool owned_io_live = owns_io &&
                std::all_of(owner->io_provider_drivers->begin(), owner->io_provider_drivers->end(),
                            [](const auto &driver) { return driver && driver->resources_installed(); });
            // A dead simulated PLC (pure I/O owner) is not a keeper either:
            // its component is rebuilt and the PLC restarted by this Apply.
            const bool launch_live = SharesToolLaunch(owner, primary) ||
                owned_launch_live(owner->controller_process.get(), owns_physical,
                                  IsLocalNoOutputGripperOwner(*owner));
            return installed && wanted == installed && launch_live && (!owns_io || owned_io_live);
          });
          if (keep) keepers.insert(views.first, views.second);
        }
      }
      for (const auto &[id, owner] : keepers) {
        actual_retained_components.push_back(id);
        // An armed robot controller's owner rides on its kept arm member: the
        // arm's identity includes the owner's, so it is kept too.
        if (owner->owner_component && owner->owner_component->component_id != id.value() &&
            !keepers.contains(core::ControllableComponentId(owner->owner_component->component_id)))
          actual_retained_components.emplace_back(owner->owner_component->component_id);
      }
      std::sort(actual_retained_components.begin(), actual_retained_components.end());
      actual_retained_components.erase(
          std::unique(actual_retained_components.begin(), actual_retained_components.end()),
          actual_retained_components.end());
      // Exact-view eligibility on the provisional keepers; a full rebuild
      // keeps no occupancy map owner (OD-653 (B)).
      keeps_every_view = host_detail::PlanKeptOwners(
          IsExactRetainedViewApply(selection),
          candidate_bundle->bundle->value().cell_graph.controllable_components.size(),
          active_managed_composition != nullptr, keepers, actual_retained_components);
      if (!keeps_every_view) {
        // The plan, checked before any effect: each kept owner the candidate
        // re-seals is the installed one.
        std::vector<core::ControllableComponentId> resealed;
        for (const auto &change : selection.component_delta.components)
          if (change.disposition == deployment::ApplyComponentDisposition::kRetain &&
              keepers.contains(change.controllable_component_id))
            resealed.push_back(change.controllable_component_id);
        retention_plan_holds = host_detail::KeptOwnersAreInstalled(
            keepers,
            active_managed_composition
                ? IndexNativeComponentCompositions(*active_managed_composition)
                : std::multimap<core::ControllableComponentId, const Composition *>{},
            resealed);
      }
      for (const auto &[id, owner] : keepers) {
        RetainedComponentSnapshot snapshot{
            owner->runtime, owner->gripper_runtime, owner->stage,
            owner->bundle->value().compiled_products.planning_collision_model,
            owner->direct_control_joint_limits, owner->direct_control_motion_descriptor,
            owner->direct_control_gripper_descriptor, owner->ros2_control_runtime_handle,
            owner->controller_process, owner->io_provider_drivers,
            owner->component_runtime_pins, owner->component_adapter,
            owner->owner_component, owner->owner_handle, owner->owner_family,
            owner->owner_id, owner->member_role, owner->adapter_transport_consumers};
        if (owner->direct_control_gripper_binding.has_value())
          snapshot.gripper_target = owner->direct_control_gripper_binding->value().command_target_id;
        snapshot.measured_joint_state_lane = owner->measured_joint_state_lane;
        snapshot.simulation_requests = owner->simulation_requests;
        snapshot.data_exchange = owner->data_exchange;
        snapshot.perception = owner->perception;
        snapshot.occupancy_map = owner->occupancy_map;
        retained_snapshots.emplace(id, std::move(snapshot));
      }
      for (const auto *root : included_roots)
        for (const auto &[id, owner] : IndexNativeComponentCompositions(*root)) {
          const auto kept = keepers.equal_range(id);
          if (std::any_of(kept.first, kept.second, [&](const auto &row) {
                const auto *keeper = row.second;
                return (owner->component_runtime_pins &&
                        keeper->component_runtime_pins == owner->component_runtime_pins) ||
                       (owner->controller_process
                            ? keeper->controller_process == owner->controller_process
                            : IsLocalNoOutputGripperOwner(*owner) &&
                                  IsLocalNoOutputGripperOwner(*keeper) &&
                                  keeper->gripper_runtime == owner->gripper_runtime);
              }))
            continue;
          if (owner->controller_process &&
              included_processes.insert(owner->controller_process.get()).second &&
              !SimulatedPlcSurvivesRebuild(owner->controller_process,
                                           SpecIn(*candidate_bundle->bundle, site_facts, id)) &&
              !PoseSourceSurvivesRebuild(owner->controller_process,
                                         SpecIn(*candidate_bundle->bundle, site_facts, id),
                                         config.execution_run_root, config.manager_run_root))
            processes_to_retire.push_back(owner->controller_process);
        }
    }
    if (!retention_plan_holds)
      return failed(host_detail::HostApplyFailureBeforeEffect(std::make_exception_ptr(
          std::runtime_error("retained native owner differs from the planned predecessor"))));

    // Reserve the exact existing affected components before Apply effects:
    // the changed ones, and the ones the Manager retains that this host does
    // not keep (an unchanged component whose process is dead, or a rebuilt
    // occupancy map: this Apply rebuilds it). The coordinator's existing
    // action admission then refuses a later lifecycle action (a Recover's
    // restart among them) until this scope releases the reservation.
    const auto changed = host_detail::ApplyChangedComponents(
        request.removed_components, request.components, request.retained_components,
        actual_retained_components);
    std::vector<std::string> reserved_components;
    auto release_reservation = [&reserved_components](HostComponentRuntime *runtime) noexcept {
      runtime->ReleaseApplyReservation(reserved_components);
    };
    std::unique_ptr<HostComponentRuntime, decltype(release_reservation)> reservation(
        nullptr, release_reservation);
    if (const auto busy = execution_composition.component_runtime->ReserveForApply(
            changed, reserved_components)) {
      link::ErrorDetailsComponentActionT details;
      details.component_id = *busy;
      details.effect = "none";
      return failed(core::MakeError("component_action_in_progress", std::move(details)));
    }
    reservation.reset(execution_composition.component_runtime.get());

    // Refuse before any effect: an enabled component is never replaced or
    // removed (dead or faulted ones are accepted, and so is one whose Disable
    // failed: its process is stopped below like a dead one).
    {
      const auto states = execution_composition.component_runtime->Read().states;
      for (const auto &component : changed) {
        const auto state = std::find_if(states.begin(), states.end(), [&](const auto &row) {
          return row.component_id == component;
        });
        if (state != states.end() && host_detail::LeavingComponentRefusesApply(*state)) {
          link::ErrorDetailsApplyT details;
          details.component_id = component;
          return failed(core::MakeError("apply_requires_inactive_component",
                                        std::move(details)));
        }
      }
    }
    // OD-370 (B): a re-seal replaces each kept motion owner's collision
    // resources, which its Kernel accepts only Idle with no prepared operation
    // retained. Refuse now, before any replaced component is stopped.
    for (const auto &[id, snapshot] : retained_snapshots) {
      if (keeps_every_view || snapshot.gripper_runtime || !snapshot.runtime ||
          !snapshot.runtime->participant_engine)
        continue;
      if (const auto refusal =
              snapshot.runtime->participant_engine->collision_resource_replacement_refusal())
        return failed(host_detail::KeptOwnerNotIdleApplyRefusal(id.value(), *refusal));
    }

    // OD-649: the retiring-map hold is one slot. A full Load retires the
    // cell's map (only an exact view refresh keeps it), so while the
    // previous retired map is still read (a cancelled pass or a job not yet
    // returned) it is refused here, before any effect, typed; the operator
    // retries. Settled again first: a reader that let go since the Apply's
    // settlement above (its release only wakes the owner) is not waited for,
    // so the refusal fires only while a reader still holds the map.
    if (!keeps_every_view && retiring_occupancy_map) try_release_retired_composition();
    if (!keeps_every_view && retiring_occupancy_map) {
      const bool active_map = [&] {
        std::lock_guard lock(managed_composition_mutex);
        return active_managed_composition && active_managed_composition->cell_occupancy_map;
      }();
      if (active_map) return failed(core::MakeError("occupancy_map_previous_still_read"));
    }

    // Copy snapshot pins before any Apply effect. The exit guard owns them
    // across input moves and resolves them against the final slots.
    for (const auto &[id, snapshot] : retained_snapshots) {
      PendingDiscard entry;
      entry.component_id = id.value();
      entry.snapshots.push_back(snapshot);
      apply_cleanup.snapshots.push_back(std::move(entry));
    }

    // Pin the raw adapters, before the coordinator wraps them. No composition
    // lock is held across worker joins, process retirement or re-publication.
    const auto installed_components = [&] {
      std::shared_lock execution_lock(execution_composition.mutex);
      return CoordinatedComponentsOf(execution_composition.current);
    }();
    const auto coordinate = [&](std::vector<core::CoordinatedComponent> components) {
      static_cast<void>(execution_composition.component_runtime->SetComponents(std::move(components)));
    };
    // The leaving components whose process is stopped from here on: a
    // refusal names them (OD-653 (B)).
    std::vector<std::string> stopped_components;
    if (auto refusal =
            RetireLeavingProcesses(installed_components, changed, coordinate, stopped_components))
      return failed(std::move(*refusal));

    // Stop the processes of removed and replaced components (no clean
    // disable: the refusal above kept every enabled one whose Disable didn't
    // fail), before the candidate starts any: a robot controller's process moving
    // between its arm and its owner never runs twice on one controller.
    for (const auto &process : processes_to_retire) {
      if (process->cleanup_observation().state != ControllerLaunchCleanupState::kDrained)
        static_cast<void>(host_controller_launch_supervisor().retire_exact(process));
      const auto cleanup = process->cleanup_observation();
      Require(cleanup.state == ControllerLaunchCleanupState::kDrained && cleanup.receipt,
              "actual_installed_state_unknown: old component group has not drained; restart "
              "ManyForge");
    }

    // Build the candidate (no effect on the installed cell yet).
    auto input = BuildManagedCompositionInput(config, projections, selection,
                                              detached_owner_clock, detached_owner_scheduler);
    if (input) {
      input->ros_context_provider = host_ros_context_provider;
      input->motion_trace = host_motion_trace;
      input->retained_component_snapshots = std::move(retained_snapshots);
      input->observation_wake = stable_observation_wake;
      input->cell_model_state = execution_composition.cell_model_state;
      input->planner_occupancy_map = execution_composition.planner_occupancy_map;
      input->adapter_registry = &adapter_registry;
      input->camera_runtime = execution_composition.component_runtime;
      input->adapter_owner = adapter_transport.load();
      input->adapter_node = input->adapter_owner->retain_entity(input->adapter_owner->node());
      input->restart_driver = restart_component_driver;
      input->enter_transport_effect = enter_component_transport_effect;
      input->io_updates = component_io_updates;
      input->io_anomalies = component_io_anomalies;
      input->io_anomaly_changed = component_io_anomaly_changed;
    }
    const bool retain_view = input.has_value() && keeps_every_view;
    const auto staged_tcp = input ? StageRetainedTcpRebinds(*input)
                                  : std::vector<StagedRetainedTcpRebind>{};
    // Remove the slot from reuse now, but keep its owner pinned until the
    // exit guard resolves it against the final published roots.
    const auto discard_root = [&](std::unique_ptr<Composition> &slot) {
      if (!slot) return;
      auto component_id = slot->controllable_component_id.value();
      pending_discards.emplace_back();
      auto &entry = pending_discards.back();
      entry.component_id = std::move(component_id);
      entry.root = std::move(slot);
    };
    if (input && !retain_view && prepared_managed_composition) {
      discard_root(prepared_managed_composition);
    }
    std::shared_ptr<host_detail::ExecutionProduct> logical_product;
    std::vector<deployment::CellStaticFrame> staged_cell_frames;
    ExchangeBindings exchange_bindings;
    std::vector<std::pair<std::shared_ptr<IDataExchange>, std::shared_ptr<const DataExchangeBinding>>>
        staged_devices;
    try {
      if (input) exchange_bindings = ExchangeBindingsFor(*input, *stable_kernel_owner);
      if (input) staged_cell_frames = CellStaticFramesOf(*input);
      // Resolve once per zoned target while the candidate's verified model
      // map and package root are still present. A rebuilt owner has no live
      // Stop readiness, and a retained one's readiness is for its predecessor.
      std::map<core::ProgramTargetReferenceDTO, core::DesiredMotionStopDefaultsDTO> blend_defaults;
      if (input && input->selected_program_products && input->selected_program_products->program) {
        const auto &selected = *input->selected_program_products;
        for (const auto &node : selected.program->execution_table().nodes) {
          if (node.blend_zone == core::ProgramExecutionNodeDTO::BlendZone::kExact) continue;
          for (const auto &effect : node.target_effects) {
            if (!effect.effectful || effect.capability_id.value() != "execution.trajectory.execute" ||
                blend_defaults.contains(effect.target))
              continue;
            const deployment::FilesystemVerifiedRetainedProductArtifactSource artifacts(input->package_root);
            auto defaults = deployment::read_desired_motion_stop_defaults(
                *selected.binding, effect.target, *input->bundle, input->model_map, artifacts);
            if (!defaults.ok()) throw core::TypedError(defaults.error());
            blend_defaults.emplace(effect.target, std::move(defaults.value()));
          }
        }
      }
      if (input && !retain_view)
        prepared_managed_composition = BuildProductComposition(std::move(*input));
      // Validate before publishing either kind of candidate. A Program-only
      // Apply keeps the physical owners but selects a new Program and binding.
      // Throw through the composition refusal below so the Manager knows no
      // candidate was installed and the typed capability cause is retained.
      if (input) {
        const auto &owners = retain_view ? *active_managed_composition : *prepared_managed_composition;
        const auto &program = retain_view ? input->selected_program_products->program : owners.program;
        if (!blend_defaults.empty()) {
          const auto &binding = retain_view ? input->selected_program_products->binding : owners.program_binding;
          const auto &bundle = retain_view ? input->bundle : owners.bundle;
          const auto conditions = deployment::compile_program_io_conditions(*program, *binding, *bundle);
          if (!conditions.ok()) throw core::TypedError(conditions.error());
          const auto registrations = NativeCellComponentRegistrations(owners);
          const auto eligible = core::ResourceAddressedExecutionKernel::check_blend_eligibility(
              program->execution_table(), registrations, conditions.value(), blend_defaults);
          if (!eligible.ok()) throw core::TypedError(eligible.error());
        }
      }
      if (!exchange_bindings.empty()) {
        const auto stage = [&](const auto &id, const auto &device) {
          if (!device) return;
          auto binding = exchange_bindings.at(id.value());
          staged_devices.emplace_back(device, std::move(binding));
        };
        if (retain_view) {
          for (const auto &[id, snapshot] : input->retained_component_snapshots)
            stage(id, snapshot.data_exchange);
        } else {
          const auto &root = *prepared_managed_composition;
          stage(root.controllable_component_id, root.data_exchange);
          for (const auto &view : root.participant_compositions)
            stage(view->controllable_component_id, view->data_exchange);
        }
        if (staged_devices.size() != exchange_bindings.size())
          throw core::TypedError(core::MakeError("component_adapter_invalid"));
      }
      if (!input)
        logical_product = BuildManagedLogicalExecutionProduct(
            config, candidate_bundle->bundle, candidate_bundle->package_root,
            selection.candidate_projection_revision,
            core::ActiveBundlePublicationGeneration(
                selection.expected_predecessor_publication_generation.value() + 1U),
            {selection.apply_id, selection.apply_generation}, selection.program,
            detached_owner_clock, detached_owner_scheduler);
    } catch (const std::exception &error) {
      // A data/setup inconsistency found while composing refuses this
      // Apply only: typed, with its cause, recorded whole once here.
      discard_root(prepared_managed_composition);
      // The installed cell stays: its components (a stopped one shows its
      // own state) are coordinated again.
      coordinate(installed_components);
      auto refusal = host_detail::ScenarioCompositionRefusal(error).error();
      KeepRefusalCause(refusal, host_detail::CaughtCause());
      host_detail::ReportStoppedComponents(refusal, stopped_components);
      return failed(std::move(refusal));
    }

    // Removed components' action workers join after the locks are released:
    // their Enable/Reboot takes the composition lock.
    std::vector<std::jthread> retired_component_actions;
    // The installed occupancy map, woken after the locks are released (its
    // Install is in memory only, OD-649), and what the projections' install
    // changed and replaced.
    std::shared_ptr<IOccupancyMapControl> installed_occupancy_map;
    ManagedProjectionRegistry::OccupancyMapInstall occupancy_install;
    // After the locks, on success and failure alike: the installed map takes
    // its Load, the projections' builders publish the map's body and submit
    // the mask, what the install replaced is released here, and a retired
    // map's source issues nothing more and waits for its last holder.
    const auto after_occupancy_install = [&] {
      if (installed_occupancy_map) installed_occupancy_map->AfterCommit();
      // Every planner offers the installed cell's map from its next request.
      execution_composition.planner_occupancy_map->Bind(
          active_managed_composition && active_managed_composition->cell_occupancy_map
              ? active_managed_composition->cell_occupancy_map->planner
              : nullptr);
      for (const auto &projection : occupancy_install.installed)
        projection->AfterOccupancyMapInstall();
      occupancy_install = {};
      const auto &retired = retired_managed_composition;
      if (retired && retired->cell_occupancy_map &&
          (!active_managed_composition ||
           active_managed_composition->cell_occupancy_map != retired->cell_occupancy_map) &&
          retired->cell_occupancy_map->source->source()) {
        // The composition is released as usual; its map's source owner and
        // control wait in the retiring-map hold until nothing holds the
        // source (TryReleaseRetiredComposition).
        retired->cell_occupancy_map->source->StopIssuing();
      }
    };
    // A retired controller launch counts as an installed effect. Adapter
    // stops above preserve the installed owners (OD-610). A failure before
    // the first installed effect leaves the predecessor installed, and the
    // host says so (`effect: none`, or the components it stopped, OD-653
    // (B)), so the Manager releases the Apply.
    bool installed_effect = !processes_to_retire.empty();
    // Sampled under the locks below, printed after they are released.
    std::optional<decltype(install_ms())> reconfigured_elapsed_ms;
    std::optional<decltype(install_ms())> installed_elapsed_ms;
    try {
      fence_owner.RunWithExactHeldPredecessor(fence_query, [&] {
        std::lock_guard lock(managed_composition_mutex);
        std::unique_lock execution_lock(execution_composition.mutex);
        const InstalledIoSignalRuntimePublication io_runtime_publication{
            execution_composition, installed_io_signal_runtime};
        Require(retired_managed_composition == nullptr && retired_registration_engines.empty(),
                "a predecessor runtime engine remains lifetime-pinned");
        const std::array<const Composition *, 3> io_predecessors{
            active_managed_composition.get(), retired_managed_composition.get(),
            failed_prepared_composition.get()};
        const auto io_resources = CaptureCompositionIoResourcePredecessors(io_predecessors);
        if (retain_view) {
          // A Program/Scene-only Apply keeps every component owner and
          // refreshes only its publication view.
          auto &candidate = *active_managed_composition;
          Require(RetainedViewFollowsPredecessor(
                      candidate.bundle->retained_bundle_id(), candidate.projection_revision,
                      input->bundle->retained_bundle_id(),
                      selection.predecessor_projection_revision),
                  "retained native view crossed its verified predecessor");
          installed_effect = true;
          RefreshRetainedPublicationView(candidate, input->component_planner_scene_projections,
                                         input->required_projection_pins,
                                         selection.candidate_projection_revision,
                                         input->publication_generation, config.manager_run_root);
          candidate.bundle = std::move(input->bundle);
          candidate.origin_named_apply = input->origin_named_apply;
          if (input->selected_program_products) {
            const auto &selected = *input->selected_program_products;
            candidate.program = selected.program;
            candidate.program_binding = selected.binding;
          }
          PrepareCompositionIoResources(candidate, *stable_cell_runtime_owner, generic_io_transport,
                                        component_stream_bridge_slot, generic_io_fault,
                                        stable_observation_wake, host_ros_context_provider,
                                        adapter_registry, host_motion_trace, host_io_anomaly_reporting,
                                        io_resources);
          InstallDirectSceneFrameResolver(projections, candidate);
          std::vector<core::ControllableComponentId> retained_components;
          for (const auto &[component, view] : IndexNativeComponentCompositions(candidate)) {
            // An adapter-only component has no Kernel registration.
            if (!IsAdapterOnlyView(*view)) retained_components.push_back(component);
          }
          // A tool's views (one per gripper target) name one component.
          retained_components.erase(
              std::unique(retained_components.begin(), retained_components.end()),
              retained_components.end());
          auto registrations = NativeCellComponentRegistrations(candidate);
          RetainedRuntimeParticipantResolverFactory staged_factory;
          auto resolver = NativeCellParticipantResolver(candidate, registrations, &staged_factory);
          const auto reconfigured = stable_cell_runtime_owner->reconfigure_runtime_component_set(
              std::move(registrations), std::move(resolver), candidate.bundle->retained_bundle_id(),
              candidate.bundle->value().cell_graph.graph_revision, selection.configuration_fence_id,
              selection.configuration_fence_scope, retained_components);
          if (!reconfigured.ok())
            Fail("stable Kernel rejected retained product transition: " +
                 core::ErrorJson(reconfigured.error()));
          AdoptNativeCellParticipantResolverFactory(candidate, std::move(staged_factory));
        } else if (logical_product) {
          installed_effect = true;
          auto reconfigured = stable_cell_runtime_owner->reconfigure_runtime_component_set(
              {}, {}, selection.candidate_projection_revision.retained_bundle_id,
              selection.candidate_projection_revision.graph_revision,
              selection.configuration_fence_id, selection.configuration_fence_scope, {});
          if (!reconfigured.ok())
            Fail("stable Kernel rejected the empty selected runtime: " +
                 core::ErrorJson(reconfigured.error()));
          for (auto &worker : execution_composition.replace_logical_product(logical_product))
            retired_component_actions.push_back(std::move(worker));
          BindHostIoRuleEvidenceProcessor(*logical_product, execution_composition_owner);
          InstallCompositionIoSignals(*logical_product, *stable_cell_runtime_owner, &fence_query,
                                      &*parent_claim);
          if (active_managed_composition) {
            retired_registration_engines = snapshot_registration_engines(*active_managed_composition);
            retired_managed_composition = std::move(active_managed_composition);
            // Installed without a map: the predecessor's viewer stops.
            if (retired_managed_composition->cell_occupancy_map)
              retired_managed_composition->cell_occupancy_map->control->Retire();
          }
        } else {
          auto &prepared = prepared_managed_composition;
          Require(prepared && (!prepared->runtime ||
                               (prepared->runtime->clock == detached_owner_clock &&
                                prepared->runtime->scheduler == detached_owner_scheduler)),
                  "prepared runtime crossed the stable Kernel time capabilities");
          std::optional<std::set<core::IResolvedParticipantExecutionEngine *>> predecessor_engines;
          if (active_managed_composition)
            predecessor_engines = snapshot_registration_engines(*active_managed_composition);
          const auto retained_component_ids =
              RetainedComponentIds(selection, *prepared, actual_retained_components);
          if (!retained_component_ids.empty()) {
            Require(active_managed_composition != nullptr &&
                        (prepared->runtime == nullptr ||
                         prepared->candidate_participant_resolver_factory),
                    "retained host Apply has no predecessor or candidate participant resolver");
            RequireRetainedCandidateOwners(*prepared, *active_managed_composition,
                                           retained_component_ids);
            installed_effect = true;
            ResealRetainedCandidateOwners(*prepared, *active_managed_composition, selection,
                                          retained_component_ids, admission_gate);
            RefreshRetainedCandidateCollision(*prepared, selection, retained_component_ids,
                                              admission_gate);
            RefreshRetainedCandidateModels(*prepared, selection, retained_component_ids,
                                           admission_gate,
                                           prepared->runtime != nullptr
                                               ? *prepared->runtime->clock
                                               : *stable_cell_runtime_owner->clock());
            if (prepared->runtime != nullptr) {
              std::vector<std::shared_ptr<RetainedExecutionHost>> peers;
              for (const auto &component : prepared->participant_compositions)
                if (component->runtime != nullptr) peers.push_back(component->runtime);
              const auto rejoined = rejoin_retained_execution_host_participants(
                  prepared->runtime, std::move(peers),
                  prepared->candidate_participant_resolver_factory, admission_gate,
                  selection.configuration_fence_id, selection.configuration_fence_scope);
              if (!rejoined.ok())
                Fail("retained native cell participant rejoin failed: " +
                     core::ErrorJson(rejoined.error()));
            }
            std::map<core::ControllableComponentId, std::shared_ptr<RetainedPlannerSceneProjection>>
                selected_projections;
            const auto include_projection = [&](const Composition &view) {
              if (view.planner_scene_projection != nullptr)
                selected_projections.emplace(view.controllable_component_id,
                                             view.planner_scene_projection);
            };
            include_projection(*prepared);
            for (const auto &component : prepared->participant_compositions)
              include_projection(*component);
            RefreshRetainedPublicationView(*prepared, selected_projections,
                                           prepared->required_projection_pins,
                                           selection.candidate_projection_revision,
                                           prepared->publication_generation,
                                           config.manager_run_root);
          }
          installed_effect = true;
          PrepareCompositionIoResources(*prepared, *stable_cell_runtime_owner, generic_io_transport,
                                        component_stream_bridge_slot, generic_io_fault,
                                        stable_observation_wake, host_ros_context_provider,
                                        adapter_registry, host_motion_trace, host_io_anomaly_reporting,
                                        io_resources);
          auto registrations = NativeCellComponentRegistrations(*prepared);
          RetainedRuntimeParticipantResolverFactory staged_factory;
          auto resolver = NativeCellParticipantResolver(*prepared, registrations, &staged_factory);
          const auto reconfigured = stable_cell_runtime_owner->reconfigure_runtime_component_set(
              std::move(registrations), std::move(resolver),
              selection.candidate_projection_revision.retained_bundle_id,
              selection.candidate_projection_revision.graph_revision,
              selection.configuration_fence_id, selection.configuration_fence_scope,
              retained_component_ids);
          if (!reconfigured.ok())
            Fail("stable Kernel rejected the selected runtime participants: " +
                 core::ErrorJson(reconfigured.error()));
          reconfigured_elapsed_ms = install_ms();
          AdoptNativeCellParticipantResolverFactory(*prepared, std::move(staged_factory));
          prepared->controller_launch_adopted = true;
          for (auto &peer : prepared->participant_compositions)
            peer->controller_launch_adopted = true;
          if (active_managed_composition) {
            retired_registration_engines = std::move(*predecessor_engines);
            retired_managed_composition = std::move(active_managed_composition);
          }
          // The stable Kernel and its registered engines outlive every
          // fallible step below; the candidate is retained under the fence.
          active_managed_composition = std::move(prepared);
          auto &candidate = *active_managed_composition;
          // The installation point (OD-649 (3)): the candidate's occupancy
          // map is emptied (and its viewer may post) before the candidate is
          // exposed; a predecessor's other map is retired (its viewer stops)
          // first. The collision world's owner then sets the committed
          // world's mask for the new incarnation.
          if (retired_managed_composition && retired_managed_composition->cell_occupancy_map &&
              retired_managed_composition->cell_occupancy_map != candidate.cell_occupancy_map)
            retired_managed_composition->cell_occupancy_map->control->Retire();
          if (candidate.cell_occupancy_map) {
            candidate.cell_occupancy_map->control->Install();
            installed_occupancy_map = candidate.cell_occupancy_map->control;
          }
          ApplyComponentStreamOverrides(candidate.bundle.get());
          if (candidate.runtime != nullptr)
            candidate.runtime->BindCellRuntimeOwner(*stable_cell_runtime_owner,
                                                    ApplicationStartIdText(config.application_start_id), config.cell_id);
          bind_cell_runtime_to_composition(candidate);
          if (!selection.configuration_fence_scope.resources.empty()) {
            const auto staged =
                candidate.active_addressed_kernel()
                    ->stage_current_runtime_configuration_facts_under_apply_fence(
                        selection.configuration_fence_scope);
            if (!staged.ok())
              Fail("stable Kernel rejected candidate configuration staging: " +
                   core::ErrorJson(staged.error()));
          }
          // Executor start does not wait for a controller or issue a home goal.
          for (const auto &[component_id, view] : IndexNativeComponentCompositions(candidate)) {
            if (view->ros2_control_runtime_handle)
              view->ros2_control_runtime_handle->StartBackend();
            else if (!IsAdapterOnlyView(*view))
              Require(view->io_provider_drivers && !view->io_provider_drivers->empty() &&
                          std::all_of(view->io_provider_drivers->begin(),
                                      view->io_provider_drivers->end(), [](const auto &record) {
                                        return record && record->resources_installed();
                                      }),
                      "installed component " + component_id.value() +
                          " has no actual transport resources");
          }
          InstallDirectSceneFrameResolver(projections, candidate);
          // OD-649: the map's body into every installed projection, its mask
          // duty to the designated one; built and published by the builders
          // once the locks are released.
          occupancy_install = InstallCellOccupancyMap(projections, candidate);
#if !defined(MANYFORGE_ENABLE_FOCUSED_PICK_PLACE_PLANNING_FIXTURE)
          if (candidate.runtime != nullptr) AttachProductPickPlacePlanningOwner(candidate);
#endif
        }
        if (active_managed_composition) {
          for (const auto &[device, binding] : staged_devices) device->Install(binding);
          BindHostIoRuleEvidenceProcessor(*active_managed_composition, execution_composition_owner);
          InstallCompositionIoSignals(*active_managed_composition, *stable_cell_runtime_owner,
                                      &fence_query, &*parent_claim);
          // The selected cell's components are the coordinated ones
          // (SetComponents): retained ones keep their adapter, state and
          // `last_action`; added and replaced ones start not_prepared/offline.
          for (auto &worker : execution_composition.replace_current(active_managed_composition.get()))
            retired_component_actions.push_back(std::move(worker));
          wake_payload_follower();
          const auto context = "Apply=" + std::to_string(selection.apply_id.value()) +
                               " generation=" + std::to_string(selection.apply_generation.value());
          const auto update_context = [&](Composition &component) {
            component.controller_request_context = context;
            if (component.controller_process)
              component.controller_process->update_request_context(context);
            // Every Apply starts without stored trajectories.
            if (component.runtime) component.runtime->cache->invalidate_all();
          };
          update_context(*active_managed_composition);
          for (auto &peer : active_managed_composition->participant_compositions)
            update_context(*peer);
        }
        execution_composition.addressed_kernel = stable_addressed_kernel();
        // Retained robots take this Apply's TCP rows and tool context now,
        // while the parent fence still blocks their motion.
        for (const auto &item : staged_tcp) {
          RetainedToolContextSourceFn source;
          CommittedToolContextSourceFn committed;
          CommittedToolContextSourceFn enable_source;
          std::function<std::optional<core::Pose3DTO>(const std::string &)> pose;
          if (item.source) {
            source = [value = item.source](const auto &frame) { return value->Compose(frame); };
            committed = [value = item.source](const auto &, const auto &scene) {
              return value->ComposePayload(scene);
            };
            enable_source = [value = item.source](const auto &frame, const auto &scene) {
              return value->Compose(frame, scene);
            };
            pose = [value = item.source](const auto &frame) { return value->PoseInFlange(frame); };
          }
          const std::weak_ptr scene_projection{item.scene_projection};
          CommittedSceneSourceFn scene_source;
          if (item.scene_projection)
            scene_source = [scene_projection] {
              const auto projection = scene_projection.lock();
              return projection ? projection->logical_snapshot() : nullptr;
            };
          const auto rebound = item.handle->RebindRetainedToolContext(
              item.rows, item.associations, item.direct_binding, std::move(source), std::move(committed),
              std::move(pose), std::move(scene_source),
              std::move(enable_source));
          if (!rebound.ok())
            Fail("retained TCP rebind failed: " + core::ErrorJson(rebound.error()));
        }
        installed_elapsed_ms = install_ms();
      });
      if (reconfigured_elapsed_ms)
        core::LogLine(core::LogSeverity::kInfo, core::LogText("native composition install: Kernel "
                                        "reconfigured elapsed_ms=",
                                        *reconfigured_elapsed_ms));
      core::LogLine(core::LogSeverity::kInfo, core::LogText("native composition install: installed elapsed_ms=",
                                      *installed_elapsed_ms));
    } catch (...) {
      // A failure after a sample (inside or after the effect) still prints it.
      if (reconfigured_elapsed_ms)
        core::LogLine(core::LogSeverity::kInfo, core::LogText("native composition install: Kernel "
                                        "reconfigured elapsed_ms=",
                                        *reconfigured_elapsed_ms));
      if (installed_elapsed_ms)
        core::LogLine(core::LogSeverity::kInfo, core::LogText("native composition install: installed elapsed_ms=",
                                        *installed_elapsed_ms));
      if (prepared_managed_composition) {
        discard_root(failed_prepared_composition);
        prepared_managed_composition->discard_unadopted_controller_launches();
        failed_prepared_composition = std::move(prepared_managed_composition);
      }
      // A map installed before the failure still takes its Load.
      after_occupancy_install();
      if (installed_effect) throw;
      // No effect: the predecessor stays installed and coordinated.
      coordinate(installed_components);
      auto error =
          host_detail::HostApplyFailureBeforeEffect(std::current_exception(), stopped_components);
      KeepRefusalCause(error, host_detail::CaughtCause());
      return failed(std::move(error));
    }
    // Outside the install locks: the installed map's owner takes its Load.
    after_occupancy_install();
    // A root pose change is cell context, so publish even when every
    // component is retained. An empty cell publishes an empty set.
    // Publish outside the install lock. Observe (node_actions.cpp:6732) needs
    // the Program cycle claim (cycle_owner.cpp:1173–1191), excluded by the
    // Apply parent held above (:9245–9251, kernel_cell_admission_owner.cpp:212,809).
    // Prepare and Enable alone do not request the capture transform.
    cell_frame_publisher.Publish(staged_cell_frames);
    if (active_managed_composition) PrepareInstalledMeasuredSourcesAfterContext(*active_managed_composition);
    // Every rule returns to `active_at_start` at Load.
    const auto reset = stable_kernel_owner->reset_rule_activation();
    Require(reset.ok(), "host Apply could not reset rule activation");
    {
      std::lock_guard lock(managed_composition_mutex);
      installed_apply = selection;
    }
    confirm_installed_projection_set(selection);
    publish_installed_liveness_handoff(selection);
    try_release_retired_composition();
    // OD-456: a new composition: every engine fact kind is read again (the
    // F7 and F18 baselines of added robots and grippers included).
    core::NotifyExecutionChange(core::kFactMarkAll);
    return {HostApplyOutcome::kSucceeded, std::nullopt};
  };

  // A malformed or foreign Manager-liveness packet (OD-121 (6), contract
  // 1.13). Only this is refused with the host kept alive; every other failure
  // of the handler keeps its existing outcome.
  struct ForeignLivenessPacket final : std::runtime_error {
    using std::runtime_error::runtime_error;
  };
  const auto require_well_formed = [](const bool condition,
                                      const char *const detail) {
    if (!condition) throw ForeignLivenessPacket(detail);
  };
  const auto handle_manager_liveness =
      [&](const link::HostLivenessRenewalRequest &request) {
    auto decoded = [&] {
      try {
        return component_manager::detail::ReadManagerLivenessRenewal(request);
      } catch (const std::exception &error) {
        throw ForeignLivenessPacket(error.what());
      }
    }();
    // OD-499 (46), C8: a delta carries only this host's own row; the whole
    // set is the full one installed last, named by the equal digest. With
    // another digest the installed set stays and its digest is reported, so
    // the Manager sends the full set next.
    if (request.required_set()->required_rows() == link::HostLivenessRequiredRows::own_row) {
      require_well_formed(manager_liveness_required_set.has_value() &&
                              manager_liveness_receiver.get() != nullptr,
                          "Manager liveness delta before any full required set");
      if (decoded.required_set.required_runtime_set_digest !=
          manager_liveness_required_set->required_runtime_set_digest)
        return component_manager::detail::EncodeManagerLivenessRenewalReply(
            core::ManagerLivenessObservationDTO{
                manager_liveness_receiver.get()->status(),
                manager_liveness_required_set->active_bundle_id,
                manager_liveness_required_set->required_runtime_set_digest});
      decoded.required_set.required_receivers =
          manager_liveness_required_set->required_receivers;
    }
    const auto required = std::find_if(
        decoded.required_set.required_receivers.begin(),
        decoded.required_set.required_receivers.end(), [&](const auto &row) {
          return row.runtime_unit_id.value() == config.runtime_unit_id;
        });
    require_well_formed(required != decoded.required_set.required_receivers.end(),
            "Manager liveness request names a foreign receiver");

    // A packet naming a publication older than the one the host holds is
    // superseded; otherwise its publication becomes the host's current one.
    const auto require_durable_current_publication = [&]() {
      const auto known = current_publication.load(std::memory_order_acquire);
      if (known && decoded.active_publication.publication_generation.value() <
                       known->publication_generation.value())
        return std::optional<core::ActiveBundlePublicationReceiptDTO>{};
      current_publication.store(
          std::make_shared<const core::ActiveBundlePublicationReceiptDTO>(
              decoded.active_publication),
          std::memory_order_release);
      return std::optional<core::ActiveBundlePublicationReceiptDTO>(
          decoded.active_publication);
    };

    const core::ManagerLivenessReceiverConfig receiver_config{
        decoded.required_set.cell_id,
        required->runtime_unit_id,
        required->runtime_epoch,
        decoded.required_set.manager_runtime_unit_id,
        decoded.policy,
        decoded.required_set.active_bundle_id,
        decoded.required_set.required_runtime_set_digest};
    if (manager_liveness_receiver.get() == nullptr) {
      if (!require_durable_current_publication().has_value()) {
        return component_manager::detail::EncodeManagerLivenessRejection(
            link::HostLivenessRejectionReason::superseded_active_publication);
      }
      // Initial construction and exact claim settlement own attachment.
      // Their Kernel barrier remains closed through controller readback;
      // this independent lease handler never performs controller I/O.
      const auto installed =
          stable_kernel_owner->ReplaceManagerLivenessRequiredSet(
              decoded.required_set);
      Require(installed.ok(),
              "Kernel rejected the exact Manager-liveness required set");
      manager_liveness_receiver.Install(receiver_config, *stable_kernel_owner);
      manager_liveness_installed.store(true, std::memory_order_release);
      manager_liveness_receiver_config = receiver_config;
      manager_liveness_publication_generation =
          decoded.active_publication.publication_generation;
      manager_liveness_public_pointer_digest =
          decoded.active_publication.durable_public_pointer_content_digest;
      manager_liveness_required_set = decoded.required_set;
    } else {
      const bool publication_changed =
          *manager_liveness_publication_generation !=
              decoded.active_publication.publication_generation ||
          *manager_liveness_public_pointer_digest !=
              decoded.active_publication.durable_public_pointer_content_digest;
      if (publication_changed) {
        const auto successor = require_durable_current_publication();
        if (!successor.has_value()) {
          return component_manager::detail::EncodeManagerLivenessRejection(
              link::HostLivenessRejectionReason::superseded_active_publication);
        }
        const auto installed_request =
            installed_liveness_handoff.load(std::memory_order_acquire);
        const auto *const named =
            std::get_if<core::NamedApplyPublicationTransactionDTO>(
                &successor->request.transaction_ref);
        Require(
            named != nullptr && installed_request != nullptr &&
                installed_request->apply_id == named->apply_id &&
                installed_request->apply_generation ==
                    named->apply_generation &&
                // The Scene revision is Apply-time evidence (the Manager
                // records its Scene owner's), never a binding.
                core::SameProjectionIdentity(
                    installed_request->candidate_projection_revision,
                    successor->request.candidate_projection_revision) &&
                installed_request->expected_predecessor_publication_generation
                            .value() +
                        1U ==
                    successor->publication_generation.value(),
            "Manager liveness successor lacks exact installed composition "
            "evidence");
        manager_liveness_publication_generation =
            decoded.active_publication.publication_generation;
        manager_liveness_public_pointer_digest =
            decoded.active_publication.durable_public_pointer_content_digest;
      }
      // The exact installed handoff authorizes a successor's lease rebind;
      // within one publication a full set with a new digest (a receiver's
      // new epoch, for example the Runner's) is installed the same way
      // (OD-506 (80)). The subsequent Apply/authoring claim settlement or the
      // Manager's reconciliation owns attachment, with ordinary execution
      // closed by the Kernel's route-recovery barrier.
      if (publication_changed ||
          decoded.required_set.required_runtime_set_digest !=
              manager_liveness_required_set->required_runtime_set_digest) {
        manager_liveness_admission.CloseForRequiredSetRebind();
        const auto installed =
            stable_kernel_owner->ReplaceManagerLivenessRequiredSet(
                decoded.required_set);
        Require(installed.ok(),
                "Kernel rejected the successor Manager-liveness required set");
        const auto rebound = manager_liveness_receiver.get()->RebindRequiredSet(
            receiver_config.active_bundle_id,
            receiver_config.required_runtime_set_digest);
        Require(rebound.ok(),
                "Manager-liveness receiver rejected the successor required-set "
                "rebind");
        manager_liveness_required_set = decoded.required_set;
      }
    }
    const auto renewed =
        manager_liveness_receiver.get()->Renew(decoded.heartbeat);
    Require(renewed.ok(), "Manager heartbeat renewal was rejected");
    if (decoded.reconciliation.has_value() &&
        manager_liveness_receiver.get()->status().command_fenced) {
      const auto reconciled =
          manager_liveness_receiver.get()->CompleteReconciliation(
              *decoded.reconciliation);
      Require(reconciled.ok(), "Manager liveness reconciliation was rejected");
    }
    const auto status = manager_liveness_receiver.get()->status();
    if (status.state == core::ManagerLivenessStateDTO::kCurrent &&
        !status.command_fenced) {
      manager_liveness_admission.Open();
    }
    // The set installed into the Kernel guard (OD-499 (46)): its digest
    // decides the Manager's next renewal rows.
    return component_manager::detail::EncodeManagerLivenessRenewalReply(
        core::ManagerLivenessObservationDTO{
            status, manager_liveness_required_set->active_bundle_id,
            manager_liveness_required_set->required_runtime_set_digest});
  };

  const auto rethrow_manager_liveness_failure = [&] {
    std::lock_guard lock(manager_liveness_failure_mutex);
    if (manager_liveness_failure != nullptr) {
      std::rethrow_exception(manager_liveness_failure);
    }
  };
  manager_liveness_lane = std::jthread([&](const std::stop_token stop_token) {
    static_cast<void>(::pthread_setname_np(::pthread_self(), "mf_mgr_liveness"));
    try {
      bool ordinary_status_available = true;
      bool liveness_hello_received = false;
      while (!stop_token.stop_requested()) {
        std::array<pollfd, 2> descriptors{
            {{config.manager_liveness_channel_fd, POLLIN | POLLHUP, 0},
             {shutdown_status_servicing.load(std::memory_order_acquire) &&
                      ordinary_status_available
                  ? config.manager_channel_fd
                  : -1,
              POLLIN | POLLHUP, 0}}};
        int ready = -1;
        do {
          ready = ::poll(descriptors.data(), descriptors.size(), 100);
        } while (ready < 0 && errno == EINTR && !stop_token.stop_requested());
        Require(ready >= 0, "poll managed runtime liveness channel failed");
        if (ready == 0) {
          continue;
        }
        for (std::size_t index = 0; index < descriptors.size(); ++index) {
          const auto &descriptor = descriptors[index];
          if (descriptor.revents == 0)
            continue;
          if ((descriptor.revents & POLLHUP) != 0 &&
              (descriptor.revents & POLLIN) == 0) {
            if (index == 0U)
              return;
            ordinary_status_available = false;
            continue;
          }
          if (index == 1U) {
            // The sole ordinary reader has exited before this fd is enabled.
            // Reject all effects here. Diagnostic failure disables only status;
            // it cannot stop or block the independent heartbeat servicing path.
            try {
              Require((descriptor.revents & (POLLERR | POLLNVAL)) == 0,
                      "shutdown progress channel became invalid");
              const auto packet = ReceiveManagedRuntimePacket(descriptor.fd);
              if (!packet) {
                ordinary_status_available = false;
                continue;
              }
              const auto *frame =
                  component_manager::detail::VerifiedHostManagementFrame(*packet);
              const auto *request =
                  frame == nullptr ? nullptr : frame->message_as_request();
              const auto *query =
                  request == nullptr ? nullptr
                                     : request->body_as_shutdown_progress();
              Require(query != nullptr &&
                          query->runtime_epoch()->string_view() ==
                              ApplicationStartIdText(config.application_start_id),
                      "shutdown progress request names a foreign protocol or "
                      "epoch");
              const auto response =
                  component_manager::detail::EncodeShutdownProgressReply(
                      shutdown_projection.Read());
              // Status is optional observation. Never spend the ordinary 750ms
              // send wait on this same lane while heartbeat renewal is due.
              const auto sent =
                  ::send(descriptor.fd, response.data(), response.size(),
                         MSG_NOSIGNAL | MSG_DONTWAIT);
              if (sent != static_cast<ssize_t>(response.size()))
                ordinary_status_available = false;
            } catch (...) {
              ordinary_status_available = false;
            }
            continue;
          }
          Require((descriptor.revents & (POLLERR | POLLNVAL)) == 0,
                  "managed runtime liveness channel became invalid");
          const auto packet = ReceiveManagedRuntimePacket(descriptor.fd);
          const auto liveness_received = DiagnosticClock::now();
          if (!packet)
            return;
          RpcTiming timing{.received = liveness_received};
          DiagnosticTime reply_sent{};
          std::string_view timing_kind;
          // A malformed or foreign packet is refused and answered; the host
          // stays alive and the Kernel's internal fault is raised after the
          // servicing lock is released (OD-121 (6), contract 1.13).
          std::optional<core::ErrorDTO> refusal_cause;
          {
            const auto liveness_lock_start = DiagnosticClock::now();
            std::lock_guard servicing_lock(manager_liveness_servicing_mutex);
            timing.servicing_wait = DiagnosticClock::now() - liveness_lock_start;
            if (teardown_only) {
              // No borrowed Kernel/runtime access after the exclusion transition.
              SendManagedRuntimePacket(
                  config.manager_liveness_channel_fd,
                  component_manager::detail::EncodeManagerLivenessRejection(
                      link::HostLivenessRejectionReason::runtime_shutting_down));
              continue;
            }
            const auto refuse = [&](const std::exception &error) {
              refusal_cause = core::CauseOf(error, core::kErrorRequestInvalidCode,
                                            component_manager::kExecutionHostProducer);
              return component_manager::detail::EncodeManagerLivenessRejection(
                  link::HostLivenessRejectionReason::packet_refused);
            };
            // One typed frame per packet (host_liveness.fbs, OD-470 (j)):
            // the Manager's Hello first, answered with the host's; then its
            // requests. The version is checked once, at the Hello (OD-487).
            const auto *frame =
                component_manager::detail::VerifiedHostLivenessFrame(*packet);
            const auto *hello =
                frame == nullptr ? nullptr : frame->message_as_hello();
            const auto *request =
                frame == nullptr || !liveness_hello_received
                    ? nullptr
                    : frame->message_as_request();
            if (hello != nullptr && !liveness_hello_received) {
              const auto epoch = ApplicationStartIdText(config.application_start_id);
              if (component_manager::detail::HelloMatches(
                      *hello, link::Role::manager, epoch,
                      link::catalog::kHostLivenessFrameSchemaVersion)) {
                liveness_hello_received = true;
                SendManagedRuntimePacket(
                    config.manager_liveness_channel_fd,
                    component_manager::detail::EncodeHostLivenessHello(
                        link::Role::execution_host, epoch));
                continue;
              }
              SendManagedRuntimePacket(
                  config.manager_liveness_channel_fd,
                  refuse(std::invalid_argument(
                      "Manager liveness Hello names a foreign role, start or "
                      "schema version")));
            } else if (const auto *renewal =
                           request == nullptr
                               ? nullptr
                               : request->body_as_manager_liveness_renewal()) {
              std::string reply;
              try {
                reply = handle_manager_liveness(*renewal);
              } catch (const ForeignLivenessPacket &error) {
                reply = refuse(error);
              }
              // Any other handler failure propagates as before: it ends this
              // lane and the host (the outer catch), unchanged.
              SendManagedRuntimePacket(config.manager_liveness_channel_fd,
                                       reply);
              if (!refusal_cause.has_value())
                continue;
            } else {
              std::optional<
                  component_manager::detail::KernelCellAdmissionRpcPacket>
                  decoded;
              bool publish_liveness = false;
              try {
                // Only the ordered fail-closed stream belongs on this channel:
                // its two cell-admission commands. All user/authoring
                // admission commands remain on the ordinary channel.
                if (const auto *readiness =
                        request == nullptr
                            ? nullptr
                            : request->body_as_cell_admission_update_readiness()) {
                  decoded = component_manager::detail::KernelCellAdmissionRpcPacket{
                      "cell_admission_update_readiness",
                      component_manager::detail::ReadCellAdmissionReadiness(*readiness)};
                } else if (const auto *observation =
                               request == nullptr
                                   ? nullptr
                                   : request->body_as_cell_admission_publish_liveness()) {
                  publish_liveness = true;
                  decoded = component_manager::detail::KernelCellAdmissionRpcPacket{
                      "cell_admission_publish_liveness",
                      component_manager::detail::ReadManagerLivenessObservation(*observation)};
                } else {
                  throw std::invalid_argument(
                      "dedicated Manager-liveness channel received another "
                      "protocol or a request before its Hello");
                }
              } catch (const std::exception &error) {
                SendManagedRuntimePacket(config.manager_liveness_channel_fd,
                                         refuse(error));
              }
              if (!refusal_cause.has_value()) {
                timing.dispatch = DiagnosticClock::now();
                timing_kind = publish_liveness
                                  ? "cell_admission_publish_liveness"
                                  : "cell_admission_update_readiness";
                component_manager::detail::LivenessAdmissionReply response;
                std::shared_ptr<core::IIoSignalService> actual_retired_service;
                try {
                  response = std::visit(
                      [](auto &&result) -> component_manager::detail::LivenessAdmissionReply {
                        using T = std::decay_t<decltype(result)>;
                        if constexpr (std::is_same_v<T, std::monostate> ||
                                      std::is_same_v<T, core::AuthoringAdmissionDTO> ||
                                      std::is_same_v<T, core::ErrorDTO>)
                          return result;
                        else
                          throw std::logic_error(
                              "cell-admission liveness command answered another "
                              "command's result");
                      },
                      component_manager::detail::DispatchKernelCellAdmissionRpc(
                          *stable_kernel_owner, *decoded, &actual_retired_service));
                } catch (const std::exception &error) {
                  auto failure = core::MakeError("cell_admission_request_failed");
                  core::SetCause(failure, core::CauseOf(error, failure.code, "kernel"));
                  response = std::move(failure);
                } catch (...) {
                  response = core::MakeError("cell_admission_request_failed");
                }
                // No Access lookup on this independent liveness lane. The
                // actual affected runtime only queues its existing post-lock
                // processor.
                if (auto runtime =
                        std::dynamic_pointer_cast<HostIoSignalRuntime>(
                            actual_retired_service))
                  runtime->RequestRuleEvidenceProcessing();
                timing.handler_end = DiagnosticClock::now();
                SendManagedRuntimePacket(
                    config.manager_liveness_channel_fd,
                    component_manager::detail::EncodeLivenessAdmissionReply(
                        publish_liveness
                            ? link::HostLivenessAdmissionCommand::cell_admission_publish_liveness
                            : link::HostLivenessAdmissionCommand::cell_admission_update_readiness,
                        response));
                reply_sent = DiagnosticClock::now();
              }
            }
          }
          if (refusal_cause.has_value()) {
            auto fault = core::MakeError("manager_liveness_packet_refused");
            core::SetCause(fault, *std::move(refusal_cause));
            stable_kernel_owner->ContainInternalFault(fault);
            continue;
          }
          LogSlowRpc(timing_kind, timing, reply_sent);
        }
      }
    } catch (...) {
      {
        std::lock_guard lock(manager_liveness_failure_mutex);
        manager_liveness_failure = std::current_exception();
      }
      static_cast<void>(::shutdown(config.manager_channel_fd, SHUT_RDWR));
    }
  });

  // No host deadline (OD-187 (1)): each owner step waits for its own end;
  // the components' own lifecycle bounds stay theirs.
  constexpr auto shutdown_deadline = std::chrono::steady_clock::time_point::max();
  std::optional<core::ErrorDTO> shutdown_failure_cause;
  std::string shutdown_failure_component;
  std::vector<std::shared_ptr<core::ExecutionKernel>> shutdown_motion_engines;
  const std::function<bool()> quiesce_component_owners = [&]() {
    const auto deadline = shutdown_deadline;
    shutdown_failure_phase = "component_action_drain";
    std::shared_ptr<HostComponentRuntime> component_runtime;
    {
      std::shared_lock lock(execution_composition.mutex);
      component_runtime = execution_composition.component_runtime;
    }
    if (component_runtime && !component_runtime->CloseAndDrainActions(deadline)) return false;
    shutdown_failure_phase = "pending_discard";
    if (!retry_pending_discards(deadline)) return false;
    shutdown_failure_phase = "component_process_retirement";
    std::set<IComponentProcessOwner *> retired;
    for (const auto *root : {active_managed_composition.get(), prepared_managed_composition.get(),
                             retired_managed_composition.get(), failed_prepared_composition.get()}) {
      RetireShutdownProcesses(CoordinatedComponentsOf(root), retired,
          [&](const std::string &id, const core::ErrorDTO &error) {
            if (shutdown_failure_cause) return;
            shutdown_failure_cause = error;
            shutdown_failure_component = id.size() <= 256U ? id : "<too_long>";
          });
    }
    if (shutdown_failure_cause) return false;
    shutdown_failure_phase = "component_quiesce";
    std::set<RetainedRos2ControlRuntimeHandle *> seen;
    std::set<core::ExecutionKernel *> seen_engines;
    std::function<bool(Composition *)> quiesce = [&](Composition *composition) {
      if (!composition) return true;
      for (const auto &member : composition->participant_compositions)
        if (!quiesce(member.get())) return false;
      if (composition->io_signal_runtime) composition->io_signal_runtime->Shutdown();
      const auto handle = composition->ros2_control_runtime_handle;
      if (handle && seen.insert(handle.get()).second) {
        const auto result = handle->QuiesceForHostShutdown(deadline);
        if (result.outcome != RetainedRos2ControlRuntimeHandle::HostQuiesceOutcome::kSettled) {
          shutdown_failure_phase.store(result.stage, std::memory_order_release);
          shutdown_failure_cause = core::MakeError(result.code);
          const auto &component_id = composition->controllable_component_id.value();
          shutdown_failure_component = component_id.size() <= 256U ? component_id : "<too_long>";
          return false;
        }
      }
      if (composition->gripper_runtime && !handle) return false;
      if (composition->runtime && composition->runtime->participant_engine &&
          seen_engines.insert(composition->runtime->participant_engine.get()).second)
        shutdown_motion_engines.push_back(composition->runtime->participant_engine);
      return true;
    };
    if (!quiesce(active_managed_composition.get()) ||
        !quiesce(prepared_managed_composition.get()) ||
        !quiesce(retired_managed_composition.get()) ||
        !quiesce(failed_prepared_composition.get())) return false;
    shutdown_failure_phase = "io_owner_quiesce";
    if (generic_io_transport && !generic_io_transport->quiesce_until(deadline)) return false;
    shutdown_failure_phase = "adapter_owner_quiesce";
    if (const auto owner = adapter_transport.load(std::memory_order_acquire))
      if (!owner->quiesce_until(deadline)) return false;
    return true;
  };
  const std::function<bool()> detach_engines_and_scheduler = [&]() {
    const auto deadline = shutdown_deadline;
    shutdown_failure_phase = "motion_engine_detach";
    for (const auto &engine : shutdown_motion_engines)
      if (!engine->detach(deadline).ok()) return false;
    shutdown_failure_phase = "component_stream_health_detach";
    if (!host_component_stream_health()->DetachSchedulerUntil(deadline)) return false;
    if (detached_owner_scheduler) {
      shutdown_failure_phase = "scheduler_drain";
      detached_owner_scheduler->close_admission_and_discard();
      const auto now = std::chrono::steady_clock::now();
      const auto remaining = now < deadline
          ? std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now)
          : std::chrono::nanoseconds::zero();
      if (!detached_owner_scheduler->drain_all_for(remaining)) return false;
    }
    // OD-579 (10): every device's tick and background flush has ended (the
    // scheduler is drained) and the transports are quiesced, so the open
    // anomaly records are posted to the still-live Kernel from this one thread
    // and the sinks detach: no component destruction posts after it, and no
    // anomaly can follow. No composition mutex is held here.
    shutdown_failure_phase = "io_anomaly_records";
    for (const auto *root : {active_managed_composition.get(), prepared_managed_composition.get(),
                             retired_managed_composition.get(), failed_prepared_composition.get()})
      if (root) DetachIoAnomalyRecords(*root);
    return true;
  };

  // Planned application stop (OD-121 (7), (19); contract 1.13; stop state
  // model S17): the first step of every host shutdown, also when the Manager
  // ends the application after a component exit. One Halt, then a wait with
  // no time limit (OD-187 (1)) until its event is complete; an unreadable
  // Stop state ends the wait with one typed event and shutdown continues.
  // The Manager follows this step as the `planned-halt` phase.
  // No lock is held here; the Stop is made directly on this thread.
  // Its key (contract 1.4) is minted once here by the execution host's
  // minter (OD-468 (2)), so a repeat is recognised by the event ring.
  const core::RequestKey planned_stop_key = request_keys.Mint();
  const std::function<void()> planned_application_stop = [&]() noexcept {
    const char *outcome = "not_requested";
    std::optional<core::ErrorDTO> cause;
    try {
      if (stable_kernel_owner != nullptr) {
        const core::FullStopIntentDTO intent{
            core::PublicRequestContextDTO{planned_stop_key,
                                          "kernel.planned_application_stop"},
            core::RequestAttributionDTO{core::RequestTransportDTO::kInternal,
                                        core::RequestAssuranceDTO::kUnverified,
                                        std::nullopt}};
        // A repeat of this fixed key is recognised by the event ring.
        const auto accepted = stable_kernel_owner->halt(intent);
        outcome = "not_settled";
        while (true) {
          const auto status = stable_kernel_owner->read_stop(accepted.event_id);
          if (!status.ok()) {
            cause = status.error();
            break;
          }
          if (status.value().complete) {
            outcome = nullptr;
            break;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
      }
    } catch (...) {
      outcome = "exception";
      cause = host_detail::CaughtCause();
    }
    if (outcome != nullptr) {
      constexpr std::string_view kPlannedStopOverrunCode =
          "execution_host_planned_stop_overrun";
      std::fprintf(stderr, "{\"code\":\"%.*s\",\"outcome\":\"%s\"}\n",
                   static_cast<int>(kPlannedStopOverrunCode.size()),
                   kPlannedStopOverrunCode.data(), outcome);
      std::fflush(stderr);
      link::ErrorDetailsHostEventT details;
      details.stage = outcome;
      RecordHostCondition("planned_stop", core::MakeError(kPlannedStopOverrunCode, std::move(details)),
                      core::LogSeverity::kError, std::move(cause));
    }
  };

  // Keep renewal servicing and captured state alive until every composition
  // builder and execution lane has drained, including exception unwinding.
  // Otherwise reverse declaration order stops renewal before that drain while
  // the receiver's independent watchdog is still armed.
  struct DrainBeforeLivenessShutdown {
    std::array<std::jthread *, 1> workers;
    ManagedProjectionRegistry *projections;
    component_manager::detail::NativeShutdownProjection &progress;
    std::mutex &servicing_mutex;
    bool &teardown_only;
    std::atomic<bool> &status_servicing;
    ExecutionCompositionAccess *execution_access;
    const std::function<bool()> &quiesce_owners;
    const std::function<bool()> &detach_scheduler;
    std::atomic<const char *> &failure_phase;
    const std::optional<core::ErrorDTO> &failure_cause;
    const std::string &failure_component;
    const std::function<void()> &planned_stop;
    ~DrainBeforeLivenessShutdown() {
      // Keep existing renewals through group/worker/projection drain, as
      // before. Their original receiver can still be armed during those drains.
      // This destructor runs on the sole ordinary reader after that reader's
      // loop/receive has exited, including unwinding. Publish the handoff once,
      // before the Halt: the Manager follows every shutdown step, the Halt
      // included (OD-187 (3)).
      progress.Enter(ShutdownPhase::kPlannedHalt);
      status_servicing.store(true, std::memory_order_release);
      // Planned stop first: the arm is brought to rest while every worker,
      // renewal and component owner is still running.
      planned_stop();
      HandleStopSignal(0); // same existing stop/wake fact, including barriers
      for (auto *worker : workers)
        worker->request_stop();
      const std::array phases{ShutdownPhase::kExecutionDrain};
      for (std::size_t i = 0; i < workers.size(); ++i) {
        progress.Enter(phases[i]);
        if (workers[i]->joinable()) {
          workers[i]->join();
          progress.WorkerJoined(); // only an actual completed join
        }
      }
      progress.Enter(ShutdownPhase::kGroupRetirement);
      failure_phase.store("group_retirement", std::memory_order_release);
      auto snapshot = host_controller_launch_supervisor().BeginHostShutdown();
      auto &supervisor = host_controller_launch_supervisor();
      while (true) {
        const auto actual = supervisor.PollHostShutdown(snapshot);
        progress.Groups(actual.total, actual.pending, actual.signalled,
                        actual.escalated, actual.reaped, actual.drained,
                        actual.unknown, actual.pending_pid);
        if (actual.pending == 0U) {
          supervisor.enqueue_host_log(
              "native_shutdown_group_retirement completed total=" +
              std::to_string(actual.total) +
              " signalled=" + std::to_string(actual.signalled) +
              " escalated=" + std::to_string(actual.escalated) +
              " reaped=" + std::to_string(actual.reaped) +
              " drained=" + std::to_string(actual.drained) +
              " unknown=" + std::to_string(actual.unknown));
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
      progress.Enter(ShutdownPhase::kProjectionDrain);
      failure_phase.store("projection_drain", std::memory_order_release);
      projections->Drain();
      {
        // Finish the last ordinary private handler before any borrowed owner
        // destructor; all subsequent status uses only the outer projection.
        std::lock_guard lock(servicing_mutex);
        teardown_only = true;
      }
      if (!quiesce_owners()) {
        const auto cause = content_identity::canonical_json(
            CanonicalValue(failure_cause ? failure_cause->code : std::string()));
        const auto component = content_identity::canonical_json(CanonicalValue(failure_component));
        std::fprintf(stderr,
                     "{\"code\":\"execution_host_shutdown_incomplete\",\"phase\":\"%s\",\"cause_code\":%s,\"component\":%s}\n",
                     failure_phase.load(std::memory_order_acquire), cause.c_str(), component.c_str());
        std::fflush(stderr);
        ReportShutdownIncomplete(failure_phase.load(std::memory_order_acquire), failure_component,
                                 failure_cause);
        CloseHostErrorHistory();
        std::_Exit(component_manager::kExecutionHostShutdownIncompleteExitStatus);
      }
      // Wait for calls holding the shared lease, then make queued evidence
      // callbacks inert. Rule-evidence and gripper late-cancel tasks take no
      // lease; the scheduler drain below waits for any still running before
      // the Kernel is destroyed.
      failure_phase.store("internal_lease_drain", std::memory_order_release);
      execution_access->detach_addressed_owner();
      if (!detach_scheduler()) {
        std::fprintf(stderr,
                     "{\"code\":\"execution_host_shutdown_incomplete\",\"phase\":\"%s\"}\n",
                     failure_phase.load(std::memory_order_acquire));
        std::fflush(stderr);
        ReportShutdownIncomplete(failure_phase.load(std::memory_order_acquire));
        CloseHostErrorHistory();
        std::_Exit(component_manager::kExecutionHostShutdownIncompleteExitStatus);
      }
      failure_phase.store("kernel_destruction", std::memory_order_release);
    }
  } drain_before_liveness_shutdown{
      {&execution_surface},
      &projections,
      shutdown_projection,
      manager_liveness_servicing_mutex,
      teardown_only,
      shutdown_status_servicing,
      &execution_composition,
      quiesce_component_owners,
      detach_engines_and_scheduler,
      shutdown_failure_phase,
      shutdown_failure_cause,
      shutdown_failure_component,
      planned_application_stop
  };

  // Empty published startup has no physical builder/before-Start callback.
  // Reuse this existing owner cadence after real Manager health arrives, with
  // the same facade/publication and sealed bundle; no extra polling lane.
  const auto restore_empty_startup_globals_impl = [&]() -> core::Result<void> {
    using Reply = core::Result<void>;
    if (!manager_liveness_installed.load(std::memory_order_acquire))
      return Reply::Ok();
    const auto manager = manager_liveness_receiver.get()->status();
    if (manager.state != core::ManagerLivenessStateDTO::kCurrent ||
        manager.command_fenced)
      return Reply::Ok();
    // Private Apply installation can precede its publication. The
    // same exclusion is independently enforced by Core activation/restore.
    if (admission_gate.has_held_configuration_fences())
      return Reply::Ok();
    std::optional<core::ActiveBundlePublicationReceiptDTO> selected;
    std::optional<HostApplySelection> installed_request;
    {
      std::lock_guard lock(managed_composition_mutex);
      std::shared_lock execution_lock(execution_composition.mutex);
      if (active_managed_composition || execution_composition.current)
        return Reply::Ok();
      installed_request = installed_apply;
    }
    selected = read_current_publication();
    if (!LoadManagedBundleAtPinnedRoot(config, selected->request.candidate_retained_bundle_id)
             ->bundle->value().cell_graph.controllable_components.empty())
      return Reply::Ok();
    const auto *origin = std::get_if<core::NamedApplyPublicationTransactionDTO>(
        &selected->request.transaction_ref);
    if (!origin)
      return Reply::Ok(); // Ordinary Bootstrap remains unknown.
    {
      // Terminal publication can precede the existing successor heartbeat.
      // Join that actual lease handoff before activating its logical product.
      std::lock_guard liveness_lock(manager_liveness_servicing_mutex);
      if (!manager_liveness_required_set ||
          manager_liveness_required_set->active_bundle_id !=
              selected->request.candidate_retained_bundle_id ||
          manager_liveness_publication_generation !=
              selected->publication_generation ||
          manager_liveness_public_pointer_digest !=
              selected->durable_public_pointer_content_digest)
        return Reply::Ok();
      const auto current = manager_liveness_receiver.get()->status();
      if (current.state != core::ManagerLivenessStateDTO::kCurrent ||
          current.command_fenced)
        return Reply::Ok();
    }
    if (installed_request &&
        (installed_request->apply_id != origin->apply_id ||
         installed_request->apply_generation != origin->apply_generation ||
         !core::SameProjectionIdentity(installed_request->candidate_projection_revision,
                                       selected->request.candidate_projection_revision)))
      return Reply::Err(core::MakeError(
          "stale_generation", core::ErrorReason::logical_startup_request_mismatch));
    const core::IoRuleAppliedContextDTO context{
        selected->publication_generation,
        selected->request.candidate_retained_bundle_id,
        selected->request.candidate_graph_revision};
    const auto projected =
        stable_kernel_owner->ReadInterruptRuleStateBaseline();
    {
      // Installation metadata is factual even while a state baseline is
      // pending. An already committed exact tuple must not toggle recovery.
      std::lock_guard lock(managed_composition_mutex);
      std::shared_lock execution_lock(execution_composition.mutex);
      const auto *product = execution_composition.product();
      if (projected && product && !execution_composition.current &&
          installed_apply == installed_request &&
          product->publication_generation == selected->publication_generation &&
          product->origin_named_apply == *origin &&
          product->bundle->retained_bundle_id() == context.retained_bundle_id &&
          product->bundle->value().cell_graph.graph_revision == context.graph_revision) {
        if (!product->compiled_global_io_rules &&
            !product->compiled_waiting_global_io_rules &&
            !product->io_signal_service && !projected->catalog &&
            !projected->waiting_for_program &&
            projected->verified_empty == context)
          return Reply::Ok();
        if (product->compiled_waiting_global_io_rules &&
            !product->compiled_global_io_rules && !product->io_signal_service &&
            !projected->catalog && !projected->verified_empty &&
            projected->waiting_for_program ==
                product->compiled_waiting_global_io_rules &&
            product->compiled_waiting_global_io_rules->context == context)
          return Reply::Ok();
        if (product->compiled_global_io_rules && product->io_signal_service &&
            !product->compiled_waiting_global_io_rules &&
            projected->catalog == product->compiled_global_io_rules &&
            !projected->waiting_for_program && !projected->verified_empty) {
          const auto &catalog_context = product->compiled_global_io_rules->context;
          const auto service = product->io_signal_service->RuleServiceConfiguration();
          if (service.ok() &&
              service.value().catalog_generation == catalog_context.catalog_generation &&
              catalog_context.active_publication_generation == context.active_publication_generation &&
              catalog_context.retained_bundle_id == context.retained_bundle_id &&
              catalog_context.graph_revision == context.graph_revision)
            return Reply::Ok();
        }
      }
    }
    // The Apply's outcome arrives with its claim release.
    const auto succeeded = apply_outcome(*origin);
    if (!succeeded)
      return Reply::Ok(); // Exact current original NamedApply is still pending.
    if (!*succeeded)
      return Reply::Err(core::MakeError(
          "program_applied_selection_unavailable",
          core::ErrorReason::program_bb_applied_record_unavailable));
    const auto selected_bundle =
        LoadManagedBundleAtPinnedRoot(config, context.retained_bundle_id);
    if (!selected_bundle)
      return Reply::Err(core::MakeError(
          "stale_generation", core::ErrorReason::logical_startup_product_missing));
    std::shared_ptr<host_detail::ExecutionProduct> predecessor_logical;
    {
      std::shared_lock lock(execution_composition.mutex);
      predecessor_logical = execution_composition.logical_product;
    }
    const bool same_logical = predecessor_logical &&
        predecessor_logical->publication_generation == selected->publication_generation &&
        predecessor_logical->origin_named_apply == *origin &&
        predecessor_logical->bundle->retained_bundle_id() == context.retained_bundle_id &&
        predecessor_logical->bundle->value().cell_graph.graph_revision == context.graph_revision;
    const bool installed_logical = same_logical && installed_request.has_value();
    // A rebuilt product takes its Program from the installed Apply's request.
    if (!same_logical && !installed_request)
      return Reply::Err(core::MakeError("stale_generation",
                                        core::ErrorReason::logical_startup_request_missing));
    auto logical = same_logical ? predecessor_logical :
        BuildManagedLogicalExecutionProduct(
            config, selected_bundle->bundle, selected_bundle->package_root,
            selected->request.candidate_projection_revision,
            selected->publication_generation, *origin, installed_request->program,
            detached_owner_clock, detached_owner_scheduler);
    // Removed components' action workers join after the locks are released.
    std::vector<std::jthread> retired_component_actions;
    std::lock_guard lock(managed_composition_mutex);
    {
      std::unique_lock execution_lock(execution_composition.mutex);
      const InstalledIoSignalRuntimePublication io_runtime_publication{
          execution_composition, installed_io_signal_runtime};
      if (active_managed_composition || execution_composition.current ||
          installed_apply != installed_request ||
          execution_composition.logical_product != predecessor_logical ||
          logical->publication_generation != selected->publication_generation ||
          logical->origin_named_apply != *origin ||
          logical->bundle->retained_bundle_id() != context.retained_bundle_id ||
          logical->bundle->value().cell_graph.graph_revision != context.graph_revision)
        return Reply::Ok(); // Exact final pin proved supersession, no effects.
      if (!installed_logical) {
        const auto excluded = stable_kernel_owner->SetRouteRecoveryPending(true);
        if (!excluded.ok())
          return excluded;
        retired_component_actions = execution_composition.replace_logical_product(logical);
        BindHostIoRuleEvidenceProcessor(*logical, execution_composition_owner);
        InstallCompositionIoSignals(*logical, *stable_cell_runtime_owner);
      }
    }
    // The shared helper retains the final product pin through its bounded
    // commit. A warm Apply already staged this exact product under its parent
    // fence; consume that staged slot through the same idempotent activation.
    if (installed_logical)
      return EnsureAppliedGlobalIoRuleCatalog(execution_composition,
                                              *stable_kernel_owner);
    const auto installed = RestoreAppliedGlobalIoRuleCatalog(
        execution_composition, *stable_kernel_owner);
    if (!installed.ok())
      return installed;
    return stable_kernel_owner->SetRouteRecoveryPending(false);
  };
  const auto restore_empty_startup_globals = [&]() -> core::Result<void> {
    try {
      const auto restored = restore_empty_startup_globals_impl();
      if (!restored.ok()) {
        // Preserve the actual error response and the existing first failure;
        // a failed install/source is not an automatic cadence retry policy.
        const auto failure = std::make_exception_ptr(core::TypedError(restored.error()));
        std::lock_guard lock(managed_composition_mutex);
        if (!managed_composition_failure)
          managed_composition_failure = failure;
      }
      return restored;
    } catch (...) {
      std::lock_guard lock(managed_composition_mutex);
      if (!managed_composition_failure)
        managed_composition_failure = std::current_exception();
      throw;
    }
  };
  // Both ordinary startup and post-Succeeded Release use this SAME actual
  // facade/publication/product source. No additional recovery owner or poller.
  restore_current_logical_product = restore_empty_startup_globals;
  bool process_inventory_owner_changing_logged = false;
#if defined(MANYFORGE_ENABLE_NATIVE_PROJECTION_CONSTRUCTION_TEST_BOUNDARY)
  // Process-fixture synchronization, absent from ordinary hosts: when
  // `<run_root>/reply-late.mode` names `exchange`, the first reply of that
  // exchange after it appears is sent only once `reply-late.release` exists,
  // so the reply stays outstanding and arrives late. Called right before the
  // reply is sent; no lock is held. The fixed diagnostic deadline (or a stop
  // request) sends the reply anyway rather than leaving the fixture child
  // held when its test cannot publish the release.
  bool late_reply_held = false;
  const auto hold_late_reply = [&](const std::string_view exchange) {
    if (late_reply_held) return;
    std::ifstream mode(config.execution_run_root / "reply-late.mode");
    std::string selected;
    if (!mode || !std::getline(mode, selected) || selected != exchange) return;
    late_reply_held = true;
    std::ofstream(config.execution_run_root / "reply-late.entered") << "entered\n";
    const auto release = config.execution_run_root / "reply-late.release";
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!std::filesystem::exists(release) && g_stop_requested == 0 &&
           std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
  };
#endif
  core::LogLine(core::LogSeverity::kInfo, "execution host start-up: serving the Manager channel");
  while (g_stop_requested == 0) {
    rethrow_manager_liveness_failure();
    rethrow_composition_failure(true);
    static_cast<void>(retry_pending_discards());
    try_release_retired_composition();
    const auto global_startup = restore_empty_startup_globals();
    if (!global_startup.ok())
      rethrow_composition_failure();
    std::array<pollfd, 2> descriptors{
        pollfd{config.manager_channel_fd, POLLIN | POLLHUP, 0},
        pollfd{HostOwnerWakeDescriptor(), POLLIN, 0}};
    auto &descriptor = descriptors[0];
    int ready = -1;
    do {
      ready = ::poll(descriptors.data(), descriptors.size(), 1000);
    } while (ready < 0 && errno == EINTR && g_stop_requested == 0);
    if (ready > 0 && (descriptors[1].revents & POLLIN) != 0) {
      // A retired map's source was released (OD-649): settle at the top.
      std::uint64_t count = 0U;
      if (::read(descriptors[1].fd, &count, sizeof count) < 0) {
        // Only EAGAIN: nothing left to drain, the wake was already taken.
      }
    }
    if (g_stop_requested != 0) {
      break;
    }
    if (ready < 0) {
      FailErrno("poll managed runtime parent channel");
    }
    if ((descriptor.revents & POLLHUP) != 0 &&
        (descriptor.revents & POLLIN) == 0) {
      rethrow_manager_liveness_failure();
      return 0;
    }
    Require((descriptor.revents & (POLLERR | POLLNVAL)) == 0,
            "managed runtime parent channel became invalid");
    if ((descriptor.revents & POLLIN) == 0) {
      continue;
    }
    const auto packet = ReceiveManagedRuntimePacket(config.manager_channel_fd);
    const auto rpc_received = DiagnosticClock::now();
    if (!packet.has_value()) {
      rethrow_manager_liveness_failure();
      return 0;
    }
    const std::string_view request(*packet);
    // host_management.fbs: the Hello and `shutdown`; the Apply and
    // projection requests keep their own framing (below).
    const auto *management = component_manager::detail::VerifiedHostManagementFrame(request);
    const auto *management_request = management == nullptr ? nullptr : management->message_as_request();
    if (management != nullptr && management->message_as_hello() != nullptr) {
      // The Manager compares the answer's Hello and identities with its own.
      SendManagedRuntimePacket(config.manager_channel_fd, ready_packet);
      continue;
    }
    if (management_request != nullptr && management_request->body_as_shutdown() != nullptr) {
      const link::HostShutdownAcceptedIn accepted{};
      SendManagedRuntimePacket(config.manager_channel_fd,
                               ManagementReply(link::HostManagementResult::shutdown, &accepted));
      return 0;
    }
    if (component_manager::detail::VerifiedHostLivenessFrame(request) != nullptr) {
      Fail("Manager-liveness protocol is forbidden on the ordinary managed "
           "runtime channel");
    }
    if (component_manager::detail::IsSelectedRuntimeCompositionRpcPacket(
            request)) {
      composition_timing = RpcTiming{.received = rpc_received};
      core::detail::AdmissionTimingScope core_timing;
      bool timing_finalize = false;
      std::string timing_apply_id;
      composition_request_received = std::chrono::steady_clock::now();
      composition_request_received_unix_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::system_clock::now().time_since_epoch())
              .count();
      component_manager::detail::SelectedRuntimeCompositionRpcResponse
          response =
              component_manager::detail::SelectedRuntimeCompositionRpcFailure{
                  core::MakeError("selected_runtime_composition_request_failed")};
      try {
        const auto decoded = component_manager::detail::
            DecodeSelectedRuntimeCompositionRpcRequestVariant(request);
        composition_timing.dispatch = DiagnosticClock::now();
        response = std::visit(
            [&](const auto &value)
                -> component_manager::detail::SelectedRuntimeCompositionRpcResponse {
              using T = std::decay_t<decltype(value)>;
              if constexpr (std::is_same_v<T, component_manager::HostApplyRequest>) {
                timing_finalize = true;
                timing_apply_id = std::to_string(value.apply.apply_id.value());
                TimingSpan body{composition_timing.finalize_body};
                return apply_on_host(value);
              } else if constexpr (
                  std::is_same_v<
                      T, component_manager::
                             ManagerComponentProcessInventoryRequestDTO>) {
                using Result = component_manager::
                    ManagerComponentProcessInventoryResultDTO;
                const auto failure = [](const std::string &code) {
                  return component_manager::detail::
                      SelectedRuntimeCompositionRpcFailure{
                          core::MakeError(code)};
                };
                if (!value.valid() ||
                    value.runtime_unit_id.value() != config.runtime_unit_id ||
                    value.runtime_epoch.value() != ApplicationStartIdText(config.application_start_id))
                  return failure("installed_process_inspection_scope_stale");
                const auto current_manager = [&] {
                  if (!manager_liveness_installed.load(
                          std::memory_order_acquire))
                    return false;
                  const auto observed =
                      manager_liveness_receiver.get()->status();
                  return observed.state ==
                             core::ManagerLivenessStateDTO::kCurrent &&
                         !observed.command_fenced &&
                         observed.receiver_runtime_unit_id ==
                             value.runtime_unit_id &&
                         observed.receiver_runtime_epoch == value.runtime_epoch;
                };
                const auto same_publication = [&](const auto &publication) {
                  return publication.publication_generation ==
                             value
                                 .expected_predecessor_publication_generation &&
                         publication.durable_public_pointer_content_digest ==
                             value.expected_predecessor_public_pointer_digest &&
                         publication.request.candidate_projection_revision ==
                             value.predecessor_projection_revision;
                };
                if (!current_manager() ||
                    !same_publication(read_current_publication()))
                  return failure("installed_process_inspection_scope_stale");
                Result result{value, {}};
                bool changing = false;
                struct CapturedOccurrence final {
                  core::ControllableComponentId component_id;
                  std::shared_ptr<ControllerLaunchProcess> process;
                  std::shared_ptr<const deployment::RetainedBundle> bundle;
                };
                std::vector<CapturedOccurrence> captures;
                std::vector<VerifiedLocalNoneProcessOwner> local_owners;
                std::set<const RetainedGripperRuntime*> included_local_owners;
                // Same acquisition order as the existing candidate inspection:
                // managed composition mutex, then execution-composition read
                // lock.
                const auto roots = [&] {
                  return std::array<const Composition *, 5>{
                      active_managed_composition.get(),
                      retired_managed_composition.get(),
                      prepared_managed_composition.get(),
                      failed_prepared_composition.get(),
                      execution_composition.current};
                };
                const auto owners_changing = [&] {
                  return prepared_managed_composition ||
                         managed_composition_failure != nullptr;
                };
                std::array<const Composition *, 5> before{};
                {
                  std::lock_guard composition_lock(managed_composition_mutex);
                  std::shared_lock execution_lock(execution_composition.mutex);
                  before = roots();
                  changing = owners_changing();
                  std::set<const Composition *> included;
                  for (const auto *root : before) {
                    if (!root || !included.insert(root).second)
                      continue;
                    const auto views = IndexNativeComponentCompositions(*root);
                    for (const auto &[component, view] : views) {
                      if (!view->controller_process) {
                        // Mixed tools have one process occurrence. Only a
                        // wholly local tool inventories a row per target.
                        if (SharesToolLaunch(view, views.lower_bound(component)->second))
                          continue;
                        // A local owner has no child process to retain from an
                        // uninstalled/retired view. Only the current installed
                        // composition can supply its exact logical occurrence.
                        const bool installed_root = root == active_managed_composition.get() ||
                            (!active_managed_composition && root == execution_composition.current);
                        if (installed_root && IsLocalNoOutputGripperOwner(*view) &&
                            included_local_owners.insert(view->gripper_runtime.get()).second) {
                          if (local_owners.size() == component_manager::kMaximumComponentProcessInventoryEntries)
                            return failure("installed_process_inventory_exceeds_bound");
                          local_owners.push_back(ReadVerifiedLocalNoneProcessOwner(*view, site_facts, value));
                        }
                        continue;
                      }
                      // At most five owner views can refer to the same process.
                      // Bound captures, then enforce the distinct union below.
                      if (captures.size() ==
                          before.size() *
                              component_manager::
                                  kMaximumComponentProcessInventoryEntries)
                        return failure("installed_process_inventory_exceeds_bound");
                      captures.push_back(
                          {component, view->controller_process, view->bundle});
                    }
                  }
                }
                std::map<const ControllerLaunchProcess *, std::size_t>
                    included_processes;
                for (const auto &captured : captures) {
                  const auto &process = captured.process;
                  if (process->command().controllable_component_id !=
                      captured.component_id.value())
                    return failure("installed_process_inventory_invalid");
                  const auto identity =
                      captured.bundle
                          ? deployment::derive_component_runtime_identity(
                                *captured.bundle, site_facts, captured.component_id)
                          : std::nullopt;
                  const auto duplicate = included_processes.find(process.get());
                  if (duplicate != included_processes.end()) {
                    const auto &previous =
                        result.process_occurrences[duplicate->second];
                    if (previous.controllable_component_id !=
                            captured.component_id ||
                        previous.installed_runtime_identity != identity)
                      return failure("installed_process_inventory_invalid");
                    continue;
                  }
                  const auto cleanup = process->cleanup_observation();
                  // Observe the exact owned leader. These are this host's
                  // known launches, not an exhaustive external process census.
                  const auto presence =
                      process->exited()
                          ? component_manager::ProcessPresenceState::kAbsent
                          : component_manager::ProcessPresenceState::kPresent;
                  if (result.process_occurrences.size() ==
                      component_manager::
                          kMaximumComponentProcessInventoryEntries)
                    return failure("installed_process_inventory_exceeds_bound");
                  included_processes.emplace(process.get(),
                                             result.process_occurrences.size());
                  result.process_occurrences.push_back(
                      {captured.component_id, process->command().identity,
                       process->pid(), presence, cleanup.state, cleanup.receipt,
                       identity});
                }
                if (!changing && value.include_component_lifecycles) {
                  const auto previous = LoadManagedBundleAtPinnedRoot(
                      config,
                      value.predecessor_projection_revision.retained_bundle_id);
                  if (!previous || !previous->bundle)
                    return failure("installed_component_lifecycle_unavailable");
                  // Observation only, from the component runtime.
                  const auto states = execution_composition.component_runtime->Read().states;
                  for (const auto &component :
                       previous->bundle->value()
                           .cell_graph.controllable_components) {
                    const auto state = std::find_if(states.begin(), states.end(), [&](const auto &row) {
                      return row.component_id == component.controllable_component_id.value();
                    });
                    const auto lifecycle =
                        state == states.end() ? core::ComponentLifecycle::kNotPrepared : state->lifecycle;
                    result.component_lifecycles.push_back(
                        {component.controllable_component_id, core::ComponentLifecycleGeneration(1U),
                         lifecycle == core::ComponentLifecycle::kEnabled    ? core::ComponentLifecycleStateDTO::kActive
                         : lifecycle == core::ComponentLifecycle::kPrepared ? core::ComponentLifecycleStateDTO::kPrepared
                         : lifecycle == core::ComponentLifecycle::kFault    ? core::ComponentLifecycleStateDTO::kFaulted
                                                                            : core::ComponentLifecycleStateDTO::kDeclared});
                  }
                  std::sort(result.component_lifecycles.begin(),
                            result.component_lifecycles.end(),
                            [](const auto &a, const auto &b) {
                              return a.controllable_component_id <
                                     b.controllable_component_id;
                            });
                }
                {
                  std::lock_guard composition_lock(managed_composition_mutex);
                  std::shared_lock execution_lock(execution_composition.mutex);
                  changing = changing || owners_changing() || roots() != before;
                  for (const auto& local : local_owners) {
                    auto* const installed_kernel = stable_addressed_kernel();
                    if (!installed_kernel)
                      return failure("installed_process_inspection_scope_stale");
                    if (local.runtime->binding().value() != local.binding.value() ||
                        !local.handle->OwnsGripper(local.runtime->backend(), local.binding))
                      changing = true;
                    if (result.process_occurrences.size() == component_manager::kMaximumComponentProcessInventoryEntries)
                      return failure("installed_process_inventory_exceeds_bound");
                    result.process_occurrences.push_back(local.occurrence);
                  }
                }
                std::sort(result.process_occurrences.begin(),
                          result.process_occurrences.end(),
                          [](const auto &a, const auto &b) {
                            return component_manager::ComponentProcessOccurrenceKey(a) <
                                   component_manager::ComponentProcessOccurrenceKey(b);
                          });
                if (!current_manager() ||
                    !same_publication(read_current_publication()))
                  return failure("installed_process_inspection_scope_stale");
                // Close and Apply use this host's known launch union, also
                // after restart. Unobserved external processes are outside this
                // inventory; unsettled current owners still remain unavailable.
                if (changing) {
                  link::ErrorDetailsLinkVersionT details;
                  details.runtime_unit_id = value.runtime_unit_id.value();
                  details.runtime_epoch = value.runtime_epoch.value();
                  result.error = core::MakeError("process_inventory_owner_changing",
                                                 std::move(details));
                  if (!process_inventory_owner_changing_logged) {
                    core::LogLine(
                        core::LogSeverity::kWarning,
                        core::LogText("installed component process inventory unknown: "
                                      "reason=process_inventory_owner_changing",
                                      " runtime=", value.runtime_unit_id.value(),
                                      " epoch=", value.runtime_epoch.value()),
                        "process_inventory_owner_changing");
                    process_inventory_owner_changing_logged = true;
                  }
                }
                if (!result.valid())
                  return failure("installed_process_inventory_invalid");
                return result;
              }
            }, decoded);
      } catch (const std::exception &error) {
        auto failure = host_detail::SelectedRuntimeCompositionRpcError(error);
        // A composition refusal was recorded once where it was found.
        if (failure.code != component_manager::kScenarioCompositionRefusedCode)
          RecordHostCondition("selected_composition",
                              failure.cause ? host_detail::CaughtCause() : failure);
        response =
            component_manager::detail::SelectedRuntimeCompositionRpcFailure{
                std::move(failure)};
      } catch (...) {
        response =
            component_manager::detail::SelectedRuntimeCompositionRpcFailure{
                core::MakeError("selected_runtime_composition_request_failed")};
      }
      composition_timing.handler_end = DiagnosticClock::now();
      bool send_started = false;
      try {
        SendManagedRuntimePacket(
            config.manager_channel_fd,
            [&] {
              auto encoded = component_manager::detail::
                  EncodeSelectedRuntimeCompositionRpcResponse(response);
              send_started = true;
              return encoded;
            }());
      } catch (...) {
        if (timing_finalize && send_started)
          LogAdmissionTiming("selected_finalize", timing_apply_id, composition_timing,
                             core_timing.data, true);
        throw;
      }
      if (timing_finalize) {
        LogAdmissionTiming("selected_finalize", timing_apply_id, composition_timing,
                           core_timing.data, false);
        LogSlowRpc("selected_finalize", composition_timing, DiagnosticClock::now(), timing_apply_id);
      }
      continue;
    }
    if (component_manager::detail::IsKernelApplyFenceRpcPacket(request)) {
      bool observe_admission = false;
      component_manager::detail::KernelApplyFenceRpcResponse response =
          component_manager::detail::KernelApplyFenceRpcFailure{
              core::MakeError("kernel_apply_fence_request_failed")};
      try {
        const auto packet =
            component_manager::detail::DecodeKernelApplyFenceRpcPacket(request);
        // The Manager's Apply lane sends its current publication with every
        // fence request but Release; the host keeps it before acting.
        if (packet.active_publication)
          current_publication.store(
              std::make_shared<const core::ActiveBundlePublicationReceiptDTO>(
                  *packet.active_publication),
              std::memory_order_release);
        const auto &decoded = packet.request;
        observe_admission =
            std::holds_alternative<core::ConfigurationFenceAdmissionQueryDTO>(decoded);
        response = std::visit(
            [&](const auto &value)
                -> component_manager::detail::KernelApplyFenceRpcResponse {
              using T = std::decay_t<decltype(value)>;
              if constexpr (std::is_same_v<
                                T, core::ConfigurationFenceAdmissionQueryDTO>) {
                return fence_owner.ObserveAdmission(value);
              } else if constexpr (
                  std::is_same_v<T, core::ApplyConfigurationFenceIntentDTO>) {
                auto *const kernel = stable_addressed_kernel();
                const auto fresh = kernel->ReadHeldCellAdmissionClaim(
                    core::CellAdmissionClaimKindDTO::kManagerApply,
                    core::CellAdmissionOwnerTransactionId(
                        value.owner_transaction.apply_id));
                if (fresh) {
                  // The Manager states which Applies are live or terminal; the
                  // host requires only the old Apply's held claim in memory.
                  return fence_owner.Acquire(
                      value,
                      [&](const auto &old_intent, const auto &) -> core::Result<void> {
                        if (!kernel->ReadHeldCellAdmissionClaim(
                                core::CellAdmissionClaimKindDTO::kManagerApply,
                                core::CellAdmissionOwnerTransactionId(
                                    old_intent.owner_transaction.apply_id)))
                          return core::Result<void>::Err(core::MakeError(
                              "configuration_apply_original_claim_unavailable"));
                        return core::Result<void>::Ok();
                      });
                }
                return fence_owner.Acquire(value);
              } else if constexpr (
                  std::is_same_v<T, core::ApplyFenceAcquireAttemptQueryDTO>) {
                return fence_owner.ReconcileAcquireAttempt(value);
              } else if constexpr (
                  std::is_same_v<T, core::ConfigurationFenceStatusQueryDTO>) {
                return fence_owner.QueryStatus(value);
              } else {
                return fence_owner.Release(value);
              }
            },
            decoded);
      } catch (const std::exception &error) {
        auto refused = core::MakeError("kernel_apply_fence_request_failed");
        core::SetCause(refused, core::CauseOf(error, refused.code, "kernel"));
        response = component_manager::detail::KernelApplyFenceRpcFailure{
            std::move(refused)};
      } catch (...) {
        response = component_manager::detail::KernelApplyFenceRpcFailure{
            core::MakeError("kernel_apply_fence_request_failed")};
      }
#if defined(MANYFORGE_ENABLE_NATIVE_PROJECTION_CONSTRUCTION_TEST_BOUNDARY)
      if (observe_admission) hold_late_reply("fence_observe_admission");
#else
      static_cast<void>(observe_admission);
#endif
      SendManagedRuntimePacket(
          config.manager_channel_fd,
          component_manager::detail::EncodeKernelApplyFenceRpcResponse(
              response));
      continue;
    }
    if (component_manager::detail::IsKernelCellAdmissionRpcPacket(request)) {
      RpcTiming timing{.received = rpc_received};
      DiagnosticTime reply_sent{};
      std::string response_command = "cell_admission_get";
      std::string timing_request_id;
      core::detail::AdmissionTimingScope core_timing;
      bool send_started = false;
      try {
      {
        component_manager::detail::KernelCellAdmissionRpcResponse response =
            core::MakeError("cell_admission_request_failed");
        std::shared_ptr<core::IIoSignalService> actual_retired_service;
        try {
          const auto decoded =
              component_manager::detail::DecodeKernelCellAdmissionRpcRequest(
                  request);
          response_command = decoded.command;
          try {
            const core::RequestKey *id = nullptr;
            if (const auto *intent = std::get_if<core::CellAdmissionClaimIntentDTO>(&decoded.request))
              id = &intent->request_key;
            else if (const auto *release = std::get_if<core::CellAdmissionClaimReleaseDTO>(&decoded.request))
              id = &release->request_key;
            else if (const auto *apply = std::get_if<component_manager::detail::ManagerApplyClaimAcquireRequest>(&decoded.request))
              id = &apply->intent.request_key;
            else if (const auto *apply = std::get_if<component_manager::detail::ManagerApplyClaimReleaseRequest>(&decoded.request))
              id = &apply->release.request_key;
            else if (const auto *recovery = std::get_if<core::CellAdmissionRecoveryReceiptQueryDTO>(&decoded.request))
              id = &recovery->intent.request_key;
            if (id) timing_request_id = core::RequestKeyText(*id);
          } catch (...) {}
          timing.dispatch = DiagnosticClock::now();
          if (PreemptsPlanning(decoded)) {
            PreemptManagedExecutionSurfacePlanning(execution_surface_control, decoded);
          }
          core::ResourceAddressedExecutionKernel *owner = nullptr;
          {
            const auto lock_start = DiagnosticClock::now();
            std::lock_guard lock(managed_composition_mutex);
            timing.composition_wait += DiagnosticClock::now() - lock_start;
            owner = stable_addressed_kernel();
            Require(owner != nullptr, "stable Kernel is not installed");
          }
          // A Manager-Apply acquire carries its candidate bundle and the
          // Manager's release of an Apply's claim carries the Apply's outcome.
          const auto *const apply_acquire =
              std::get_if<component_manager::detail::ManagerApplyClaimAcquireRequest>(
                  &decoded.request);
          const auto *const apply_release =
              std::get_if<component_manager::detail::ManagerApplyClaimReleaseRequest>(
                  &decoded.request);
          const auto *const release =
              apply_release ? &apply_release->release
                            : std::get_if<core::CellAdmissionClaimReleaseDTO>(
                                  &decoded.request);
          const auto *const outcome =
              apply_release ? &apply_release->outcome : nullptr;
          const auto globals =
              decoded.command == "cell_admission_release" && release
                  ? activate_globals_before_claim_release(*release, outcome)
                  : core::Result<void>::Ok();
          if (!globals.ok()) {
            response = globals.error();
          } else if (decoded.command == "cell_admission_release" && release &&
                     release->owner_role ==
                         core::ApplicationRole::kManager) {
            // Ordinary fresh success settles only authenticated terminal Apply
            // predecessors. No lifecycle claim or linked activation uses this
            // path.
            const auto settle =
                [&]() -> core::Result<core::AuthoringAdmissionDTO> {
              const auto fresh =
                  release->owner_transaction_id
                      ? owner->ReadHeldCellAdmissionClaim(
                            core::CellAdmissionClaimKindDTO::kManagerApply,
                            *release->owner_transaction_id)
                      : std::nullopt;
              // The release's own outcome says whether this Apply succeeded;
              // the Manager states the older Applies are over.
              if (!fresh || !outcome || !outcome->succeeded)
                return owner->ReleaseCellAdmissionClaim(*release);
              auto old = owner->ReadHeldCellAdmissionClaims(
                  core::CellAdmissionClaimKindDTO::kManagerApply);
              std::erase(old, *fresh);
              if (old.empty())
                return owner->ReleaseCellAdmissionClaim(*release);
              const auto manager = manager_liveness_receiver.get()->status();
              if (manager.state != core::ManagerLivenessStateDTO::kCurrent ||
                  manager.command_fenced)
                return core::Result<core::AuthoringAdmissionDTO>::Err(
                    core::MakeError("actual_installed_state_unknown"));
              std::vector<core::ConfigurationFenceStatusDTO> fences;
              fences.reserve(old.size());
              // The old Applies' held fences, from this host's own fence
              // ledger; an old Apply without one owns no physical fence.
              for (const auto &query : fence_owner.HeldApplyFences()) {
                if (std::none_of(old.begin(), old.end(), [&](const auto &claim) {
                      return claim.intent.owner_transaction_id ==
                             std::optional(core::CellAdmissionOwnerTransactionId(
                                 query.owner_transaction.apply_id));
                    }))
                  continue;
                const bool gate_held = admission_gate.exact_fence_is_held(
                    query.configuration_fence_id, query.expected_scope);
                if (gate_held) {
                  const auto observed =
                      admission_gate.Observe(query.expected_scope);
                  for (const auto &domain : query.expected_scope.domains) {
                    if (domain.candidate_control_domain_revision &&
                        std::none_of(
                            observed.active_control_configurations.begin(),
                            observed.active_control_configurations.end(),
                            [&](const auto &configuration) {
                              return configuration.control_domain_id ==
                                     domain.control_domain_id;
                            }))
                      return core::Result<core::AuthoringAdmissionDTO>::Err(
                          core::MakeError("configuration_apply_old_domain_unavailable"));
                  }
                }
                const auto status = fence_owner.QueryStatus(query);
                if (!status.matches(query) ||
                    (status.state == core::ConfigurationFenceState::kHeld &&
                     !gate_held) ||
                    status.reconciliation_evidence
                            .affected_queued_operation_count != 0U ||
                    status.reconciliation_evidence
                            .affected_active_operation_count != 0U)
                  return core::Result<core::AuthoringAdmissionDTO>::Err(
                      core::MakeError("configuration_apply_old_fence_unsettled"));
                fences.push_back(status);
              }
              // Complete all reads/allocations and all-domain checks before the
              // first release. The fence owner takes its own mutex then admission
              // exclusion; never call it from the Kernel's claim validator.
              for (const auto &status : fences) {
                if (status.state == core::ConfigurationFenceState::kReleased)
                  continue;
                static_cast<void>(
                    fence_owner.Release({status.reconciliation_evidence}));
              }
              const auto settled = owner->ReleaseTerminalApplyClaimsAfterSuccess(
                  *fresh, *release,
                  [&](const auto &, const auto &,
                      const auto actual_old) -> core::Result<void> {
                    if (actual_old.size() != old.size() ||
                        !std::equal(actual_old.begin(), actual_old.end(),
                                    old.begin()))
                      return core::Result<void>::Err(
                          core::MakeError("configuration_apply_old_claims_changed"));
                    for (const auto &status : fences)
                      if (admission_gate.exact_fence_is_held(
                              status.echoed_query.configuration_fence_id,
                              status.echoed_query.expected_scope))
                        return core::Result<void>::Err(
                            core::MakeError("configuration_apply_old_fence_held"));
                    return core::Result<void>::Ok();
                  });
              if (!settled.ok())
                return settled;
              return owner->ReleaseCellAdmissionClaim(*release);
            };
            const auto result = settle();
            response =
                result.ok()
                    ? component_manager::detail::KernelCellAdmissionRpcResponse(
                          result.value())
                    : component_manager::detail::KernelCellAdmissionRpcResponse(
                          result.error());
          } else if (decoded.command == "cell_admission_acquire" &&
                     apply_acquire) {
            const auto *const acquire_intent = &apply_acquire->intent;
            {
              // A valid Manager Apply intent always carries its Apply id.
              const auto existing_claim = owner->ReadHeldCellAdmissionClaim(
                  core::CellAdmissionClaimKindDTO::kManagerApply,
                  *acquire_intent->owner_transaction_id);
              std::shared_ptr<const deployment::RetainedBundle>
                  actual_candidate_product;
              // The old Applies' held fences, read before any lock: the fence
              // owner is never called from the Kernel's claim validator.
              std::vector<core::ConfigurationFenceStatusQueryDTO> held_fences;
              // Exact retained acquisition is observation even after publication
              // or during uncertainty. Classify it before any fresh-product read.
              if (!existing_claim || existing_claim->intent != *acquire_intent) {
                const auto candidate = LoadManagedBundleAtPinnedRoot(
                    config, apply_acquire->candidate_retained_bundle_id);
                Require(candidate && candidate->bundle,
                        "configuration Apply lacks its exact candidate product");
                actual_candidate_product = candidate->bundle;
                held_fences = fence_owner.HeldApplyFences();
              }
              const auto lock_start = DiagnosticClock::now();
              std::lock_guard lock(managed_composition_mutex);
              timing.composition_wait += DiagnosticClock::now() - lock_start;
              const auto acquired =
                  owner->AcquireConfigurationApplyCellAdmissionClaim(
                      *acquire_intent,
                      [&](const auto &, const auto old_claims,
                          const auto &) -> core::Result<void> {
                        const auto manager =
                            manager_liveness_receiver.get()->status();
                        if (manager.state !=
                                core::ManagerLivenessStateDTO::kCurrent ||
                            manager.command_fenced ||
                            manager.receiver_runtime_unit_id !=
                                core::RuntimeUnitId(config.runtime_unit_id))
                          return core::Result<void>::Err(
                              core::MakeError("actual_installed_state_unknown"));
                        Require(actual_candidate_product != nullptr,
                                "configuration Apply has no exact fresh "
                                "candidate product");
                        for (const auto &held : held_fences) {
                          if (std::none_of(
                                  old_claims.begin(), old_claims.end(),
                                  [&](const auto &old_claim) {
                                    return old_claim.intent.owner_transaction_id ==
                                           std::optional(core::CellAdmissionOwnerTransactionId(
                                               held.owner_transaction.apply_id));
                                  }) ||
                              !admission_gate.exact_fence_is_held(
                                  held.configuration_fence_id,
                                  held.expected_scope))
                            continue;
                          for (const auto &domain :
                               held.expected_scope.domains)
                            if (domain.candidate_control_domain_revision &&
                                std::none_of(
                                    actual_candidate_product->value()
                                        .desired_control_configurations.begin(),
                                    actual_candidate_product->value()
                                        .desired_control_configurations.end(),
                                    [&](const auto &wanted) {
                                      return wanted.control_domain_id ==
                                             domain.control_domain_id;
                                    }))
                              return core::Result<void>::Err(
                                  core::MakeError("configuration_apply_old_domain_unavailable"));
                        }
                        return core::Result<void>::Ok();
                      });
              response =
                  acquired.ok()
                      ? component_manager::detail::KernelCellAdmissionRpcResponse(
                            acquired.value())
                      : component_manager::detail::KernelCellAdmissionRpcResponse(
                            acquired.error());
            }
          } else {
            const auto lock_start = DiagnosticClock::now();
            std::lock_guard lock(managed_composition_mutex);
            timing.composition_wait += DiagnosticClock::now() - lock_start;
            response = component_manager::detail::DispatchKernelCellAdmissionRpc(
                *owner, decoded, &actual_retired_service);
          }
        } catch (const std::exception &error) {
          auto failure = core::MakeError("cell_admission_request_failed");
          core::SetCause(failure, core::CauseOf(error, failure.code, "kernel"));
          response = std::move(failure);
        } catch (...) {
          response = core::MakeError("cell_admission_request_failed");
        }
        timing.handler_end = DiagnosticClock::now();
        // Includes an actual teardown followed by an error. All Core and
        // managed-composition locks are released before queueing this wake.
        if (auto runtime = std::dynamic_pointer_cast<HostIoSignalRuntime>(actual_retired_service))
          runtime->RequestRuleEvidenceProcessing();
        std::string encoded_response;
        try {
          encoded_response =
              component_manager::detail::EncodeKernelCellAdmissionRpcResponse(
                  response_command, response);
        } catch (...) {
          encoded_response =
              component_manager::detail::EncodeKernelCellAdmissionRpcResponse(
                  response_command,
                  core::MakeError("cell_admission_response_oversized"));
        }
        send_started = true;
        SendManagedRuntimePacket(config.manager_channel_fd, encoded_response);
        send_started = false;
        reply_sent = DiagnosticClock::now();
      }
      } catch (...) {
        if (send_started)
          LogAdmissionTiming(response_command, timing_request_id, timing, core_timing.data, true);
        throw;
      }
      LogAdmissionTiming(response_command, timing_request_id, timing, core_timing.data, false);
      LogSlowRpc(response_command, timing, reply_sent, {}, timing_request_id);
      continue;
    }
    component_manager::detail::NativeProjectionRpcResponse response;
    try {
      response = projections.Dispatch(
          component_manager::detail::DecodeNativeProjectionRpcRequest(request));
    } catch (const component_manager::detail::NativeProjectionRpcBoundExceeded
                 &error) {
      response = component_manager::detail::NativeProjectionRpcFailure{
          core::MakeError(core::error_codes::kNativeProjectionRpcBoundExceeded)};
    } catch (const std::exception &error) {
      auto refused = core::MakeError("native_projection_request_failed");
      auto cause = core::CauseOf(error, refused.code, "kernel");
      // The refusal carries this only as a one-level cause without details
      // (core::AsCause); History has its whole account, a repeated one once
      // with its count.
      RecordHostCondition("native_projection", cause, core::LogSeverity::kWarning);
      core::SetCause(refused, std::move(cause));
      response = component_manager::detail::NativeProjectionRpcFailure{
          std::move(refused)};
    } catch (...) {
      response = component_manager::detail::NativeProjectionRpcFailure{
          core::MakeError("native_projection_request_failed")};
    }
    SendManagedRuntimePacket(
        config.manager_channel_fd,
        component_manager::detail::EncodeNativeProjectionRpcResponseOrRefusal(
            response));
  }
  return 0;
}

} // namespace
} // namespace manyforge::roboplan_backend

namespace manyforge::roboplan_backend::host_detail {

namespace {

/// The exception being handled ends the host: its own record, written before
/// the process exits (the exit alone tells the Manager no cause). The log line
/// stays, as History may be gone.
void RecordHostEnd(const std::filesystem::path &manager_run_root) noexcept {
  if (manager_run_root.empty()) return;
  try {
    const std::array<std::optional<core::ErrorDTO>, 1U> cause{CaughtCause()};
    auto ended = core::MakeError("execution_host_internal_fault");
    core::SetCause(ended, *cause.front());
    HostHistoryRecord(manager_run_root, "kernel", ended, {}, cause)
        .Write(HostErrorHistory::kSendDeadline);
  } catch (...) {
    // The log line and the exit status are what is left.
  }
}

} // namespace

int RunExecutionHostMain(int argc, char **argv) {
  std::filesystem::path manager_run_root;
  // Failures reported after History's writer closed, or before it opened.
  struct NotTakenLog final {
    ~NotTakenLog() {
      if (const auto count = HostReportsNotTaken(); count != 0U)
        core::LogLine(core::LogSeverity::kError,
                      core::LogText("Execution host failures not recorded in History: ", count),
                      "history_records_lost");
    }
  } not_taken_log;
  try {
    manyforge::roboplan_backend::InstallSignalHandlers();
    // The execution host runs only as the Manager's managed child.
    const auto config = manyforge::roboplan_backend::ParseManagedRuntimeArguments(argc, argv);
    manager_run_root = config.manager_run_root;
    const int status = manyforge::roboplan_backend::RunManagedRuntimeChild(config);
#ifdef MANYFORGE_QUALIFICATION_TIMING
    if (!core::detail::timing::export_csv()) {
      core::LogLine(core::LogSeverity::kError, "Qualification CSV export failed");
      return status == 0 ? 70 : status;
    }
#endif
    if (status == 0 && manyforge::roboplan_backend::g_history_final_export_incomplete.load(
                           std::memory_order_acquire))
      return component_manager::kExecutionHostShutdownIncompleteExitStatus;
    return status;
  } catch (const std::exception &error) {
    core::LogLine(core::LogSeverity::kError, error.what());
    RecordHostEnd(manager_run_root);
    return 70;
  } catch (...) {
    core::LogLine(core::LogSeverity::kError,
                  "Execution host failed with an unknown error");
    RecordHostEnd(manager_run_root);
    return 71;
  }
}

void DeriveResetPositionRuntimeIdentity(Composition &arm) {
  arm.reset_position_runtime_identity = deployment::derive_component_runtime_identity(
      *arm.bundle, deployment::SiteFacts{}, arm.controllable_component_id);
}

std::optional<core::ErrorDTO> ResetPositionTargetRefusal(
    const Composition &arm, const std::optional<MockResetPositionTarget> &target,
    const std::vector<std::string> &controller_joint_names) {
  // A simulated arm has no device address (lane real only): its identity was
  // derived without a site fact when the composition was built.
  const auto &identity = arm.reset_position_runtime_identity;
  if (!target || !identity || target->component_runtime_identity != identity->value() ||
      target->joint_names != controller_joint_names || target->positions.empty() ||
      target->joint_names.size() != target->positions.size() ||
      !std::all_of(target->positions.begin(), target->positions.end(),
                   [](double value) { return std::isfinite(value); }))
  {
    link::ErrorDetailsProgramRunT details;
    details.effect_disposition = "known_no_effect";
    return core::MakeError("program_reset_position_unavailable",
                           core::ErrorReason::reset_position_simulator_unsupported,
                           std::move(details));
  }
  return std::nullopt;
}

} // namespace manyforge::roboplan_backend::host_detail
