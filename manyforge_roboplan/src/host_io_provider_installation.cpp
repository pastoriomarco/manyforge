#include <manyforge_ros2_control_execution/ros2_transport_resources.hpp>
#include "host_io_provider_installation.hpp"
#include "applied_program_blackboard_installation.hpp"
#include "host_io_signal_runtime.hpp"
#include "io_provider_lifecycle_product.hpp"

#include <algorithm>
#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_roboplan/retained_gripper_runtime.hpp>
#include <manyforge_roboplan/retained_ros2_control_runtime_handle.hpp>
#include <manyforge_ros2_control_execution/ros2_gripper_command_backend.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <map>
#include <manyforge_roboplan/host_component_stream_health.hpp>
#include <manyforge_roboplan/io_loop_back_device.hpp>
#include <manyforge_roboplan/io_model_component.hpp>
#include <manyforge_roboplan/ros_boolean_io_device.hpp>
#include <manyforge_deployment/runtime_program_binding.hpp>
#include <manyforge_deployment/verified_retained_bundle.hpp>
#include <set>
#include <stdexcept>
#include <type_traits>

namespace manyforge::roboplan_backend::host_detail {
namespace {
/// A ManyForge precondition of the installation: it throws its typed problem
/// (the boundary reports it as `io_provider_installation_failed`).
void require(const bool value, const std::string_view path,
             const core::ProblemKind kind) {
  if (!value)
    throw core::ProblemError(std::string(path), kind);
}
std::vector<Composition *> views(Composition &root) {
  std::vector<Composition *> result{&root};
  for (const auto &part : root.participant_compositions) {
    require(part != nullptr, "io_composition.component_view", core::ProblemKind::missing);
    result.push_back(part.get());
  }
  std::set<std::pair<core::ControllableComponentId, std::string>> owners;
  for (const auto *view : result)
    require(owners.insert(view->owner_key()).second,
            "io_composition.component_view", core::ProblemKind::duplicate);
  return result;
}
std::shared_ptr<IoProviderDriverRecord>
driver_for(const Composition &root,
           const deployment::RetainedIoSignalConfiguration &row) {
  std::shared_ptr<IoProviderDriverRecord> result;
  const auto include = [&](const Composition &view) {
    if (view.controllable_component_id !=
            row.descriptor.signal_id.controllable_component_id ||
        !view.io_provider_drivers)
      return;
    for (const auto &driver : *view.io_provider_drivers) {
      require(driver && driver->domain().provider(),
              "io_composition.signal_driver", core::ProblemKind::missing);
      const auto &domain = driver->domain().provider()->provider;
      if (domain.controllable_component_id ==
              row.descriptor.signal_id.controllable_component_id &&
          domain.provider_runtime_unit_id == row.runtime_unit_id &&
          std::binary_search(domain.signal_names.begin(),
                             domain.signal_names.end(),
                             row.descriptor.signal_id.name)) {
        require(!result, "io_composition.signal_driver", core::ProblemKind::ambiguous_reference);
        result = driver;
      }
    }
  };
  include(root);
  for (const auto &part : root.participant_compositions)
    include(*part);
  require(result != nullptr,
          "io_composition.signal_driver", core::ProblemKind::missing);
  return result;
}

GeometricContactInputBinding geometric_contact_binding(
    Composition &root,
    const deployment::RetainedIoSignalConfiguration &row,
    const std::shared_ptr<core::IScheduler> &scheduler) {
  require(row.provider.robot_component_id &&
              (row.provider.target_scene_resource_id ||
               (!row.provider.contact_a.empty() && !row.provider.contact_b.empty())),
          "io_signal.geometric_contact_selector", core::ProblemKind::incomplete);
  const auto &robot = *row.provider.robot_component_id;
  Composition *view = nullptr;
  const auto all_views = views(root);
  for (auto *part : all_views)
    if (part->controllable_component_id == robot)
      view = part;
  require(view && view->runtime && view->direct_control_motion_binding &&
              view->ros2_control_runtime_handle && view->target_resolver &&
              view->runtime->motion_state_channel && scheduler,
          "io_signal.geometric_contact_robot.motion_observation", core::ProblemKind::missing);
  const auto collision_model = view->candidate_collision_model
                                   ? view->candidate_collision_model
                                   : view->runtime->collision_shared_model;
  require(collision_model != nullptr, "io_signal.geometric_contact_robot.collision_model", core::ProblemKind::missing);
  auto publisher = view->candidate_collision_publisher
                       ? view->candidate_collision_publisher
                       : view->runtime->collision_publisher;
  auto scene_cache = view->candidate_geometric_contact_scene_cache
                         ? view->candidate_geometric_contact_scene_cache
                         : view->runtime->geometric_contact_scene_cache;
  require(publisher && scene_cache,
          "io_signal.geometric_contact_robot.collision_scene", core::ProblemKind::missing);
  std::vector<std::shared_ptr<const core::ObservedRobotStatePublication>> observed_states;
  bool unavailable_coordinate = false;
  for (const auto &source : root.cell_frame_state_sources) {
    observed_states.push_back(source.numeric_publication);
    unavailable_coordinate |= source.frame_source.coordinate_authority !=
        RetainedSceneFrameCoordinateAuthority::kRequiredPublication;
  }
  auto engine = std::make_shared<collision::ManyForgeCollisionEngine>(
      collision_model, std::move(scene_cache));
  std::vector<std::string> query_joint_names;
  std::set<std::string, std::less<>> unique_joint_names;
  for (const auto &publication : observed_states)
    for (const auto &name : publication->canonical_joint_names()) {
      require(unique_joint_names.insert(name).second,
              "io_signal.geometric_contact_robot.observed_coordinate", core::ProblemKind::duplicate);
      query_joint_names.push_back(name);
    }
  if (query_joint_names.empty())
    require(false, "geometric_contact." + robot.value() + ".observed_state_source",
            core::ProblemKind::missing);
  require(engine->prepare_runtime_query(query_joint_names) ==
                  core::RuntimeCollisionQueryPrepareStatus::kReady,
          "io_signal.geometric_contact_robot.articulated_coordinates", core::ProblemKind::stale);
  if (!engine->runtime_query_covers_full_configuration())
    require(false, "geometric_contact." + robot.value() + ".observed_state_source",
            core::ProblemKind::incomplete);
  auto read_contact_bodies = [handle = view->ros2_control_runtime_handle,
                              resolver = view->target_resolver,
                              binding = *view->direct_control_motion_binding]() {
    return resolver->ActiveTcpContactBodies(binding, handle->ReadRobotTcps());
  };
  return {row.descriptor.source_id,
          core::IoSourceIncarnation("installation-owned"),
          std::vector<core::IoSignalDescriptorDTO>{},
          std::move(read_contact_bodies),
          row.provider.target_scene_resource_id.value_or(core::SceneResourceId(std::string{})),
          std::move(observed_states), std::move(publisher), engine,
          scheduler, view->runtime->collision_monitor_period_ns,
          view->runtime->runtime_collision_immediate_query_budget_ns,
          [engine](const core::CollisionWorldSnapshot &world,
                   const core::CollisionBodyId &body) {
            return engine->IsBodyStaticWrtGroup(world, body);
          }, unavailable_coordinate, row.provider.contact_a, row.provider.contact_b,
          row.provider.trip_depth_m, row.provider.release_depth_m};
}
bool same_aliases(const std::vector<IoOutputAliasIdentity> &left,
                  const std::vector<IoOutputAliasIdentity> &right) {
  if (left.size() != right.size())
    return false;
  for (std::size_t i = 0; i < left.size(); ++i)
    if (left[i].signal_id != right[i].signal_id ||
        left[i].provider != right[i].provider ||
        !SameIoOutputDriverOwner(left[i].actual_driver_owner,
                                 right[i].actual_driver_owner))
      return false;
  return true;
}
struct ExistingChannel final {
  std::shared_ptr<HostIoOutputChannelEntry> entry;
  IoOutputAliasState actual;
  std::optional<std::string> gpio_topic;
};
std::map<core::ResourceId, ExistingChannel>
existing_channels(std::span<const CompositionIoResourcePredecessor> roots) {
  std::map<core::ResourceId, ExistingChannel> result;
  for (const auto &root : roots) {
    if (root.channels.empty())
      continue;
    require(root.bundle != nullptr, "io_output.catalog", core::ProblemKind::missing);
    const auto catalog = deployment::ResolveRetainedIoSignalCatalog(
        root.bundle->value().cell_graph);
    require(catalog.ok(), "io_output.catalog", core::ProblemKind::invalid_value);
    for (const auto &entry : root.channels) {
      require(entry != nullptr, "io_output.channel", core::ProblemKind::missing);
      const auto actual = std::visit(
          [](const auto &p) { return p->ReadAliasState(); }, entry->provider);
      if (actual.active_publication_generation != root.publication_generation)
        continue;
      std::vector<IoOutputAliasIdentity> expected;
      std::optional<std::string> gpio_topic;
      for (const auto &row : catalog.value()) {
        if (row.descriptor.direction != core::IoSignalDirection::kOutput ||
            row.descriptor.output_resource != entry->resource_id)
          continue;
        if (row.provider.profile == "ros2_control_gpio") {
          require(row.provider.topic &&
                      (!gpio_topic || gpio_topic == row.provider.topic),
                  "io_output.gpio_command_topic", core::ProblemKind::mismatch);
          gpio_topic = row.provider.topic;
        }
        std::shared_ptr<IoProviderDriverRecord> driver;
        for (const auto &group : root.driver_groups) {
          require(group != nullptr, "io_output.driver_group", core::ProblemKind::missing);
          for (const auto &record : *group) {
            require(record && record->domain().provider(),
                    "io_output.driver", core::ProblemKind::missing);
            const auto &domain = record->domain().provider()->provider;
            if (domain.controllable_component_id ==
                    row.descriptor.signal_id.controllable_component_id &&
                domain.provider_runtime_unit_id == row.runtime_unit_id &&
                std::binary_search(domain.signal_names.begin(),
                                   domain.signal_names.end(),
                                   row.descriptor.signal_id.name)) {
              require(!driver, "io_output.alias.driver", core::ProblemKind::duplicate);
              driver = record;
            }
          }
        }
        require(driver != nullptr, "io_output.alias.driver", core::ProblemKind::missing);
        expected.push_back(
            {row.descriptor.signal_id, driver->occurrence(), driver});
      }
      std::sort(expected.begin(), expected.end(),
                [](const auto &a, const auto &b) {
                  return a.signal_id < b.signal_id;
                });
      require(
          !expected.empty() && same_aliases(expected, actual.aliases),
          "io_output.channel", core::ProblemKind::mismatch);
      const auto [found, inserted] =
          result.emplace(entry->resource_id, ExistingChannel{entry, actual, gpio_topic});
      require(inserted || found->second.entry == entry,
              "io_output.channel", core::ProblemKind::duplicate);
    }
  }
  for (const auto &root : roots)
    for (const auto &entry : root.channels)
      require(
          entry && result.contains(entry->resource_id) &&
              result.at(entry->resource_id).entry == entry,
          "io_output.channel.predecessor", core::ProblemKind::missing);
  return result;
}
// The I/O write models in front of one device's outputs (OD-490), one per
// declared evidence: its Mock outputs on the loop-back, paced at the send
// period its real device's adapter family declares for the device row's
// real lane row plus its device settings (OD-494 (9)), or at the loop-back's
// own period (OD-496 (16)); its SetBool outputs (answer only, the device's
// lost-peer bound); its GPIO outputs without a state interface (sent, effect
// not observed); its GPIO outputs read back, one per command topic
// (OD-495 (7)), each handing its read-back to this Apply's I/O signal runtime
// and recording its state stream (OD-497 (32) B7, B8). Each reports its
// anomalies through the host's `reporting`, as a model-form component does
// (History records, alarms and the Program's keys alike on every lane).
core::Result<std::vector<std::shared_ptr<IoScheduledDevice>>> model_devices(
    const deployment::RetainedIoProviderDeviceConfiguration *device,
    const core::ControllableComponentId &component,
    const std::vector<IoProviderOutputChannelInstallation> &outputs,
    const std::int64_t loop_back_period_ns, RetainedCellRuntime &cell,
    const std::shared_ptr<HostIoSignalRuntime> &runtime, const IoAnomalyReporting &reporting) {
  using Reply = core::Result<std::vector<std::shared_ptr<IoScheduledDevice>>>;
  IoAnomalyReactions reactions;
  if (device != nullptr && device->device_settings)
    if (const auto *value = device->device_settings->find_object_member("anomaly_reactions"))
      reactions = io_anomaly_reactions_from_value(*value);
  std::vector<IoLoopBackOutput> loop_back;
  std::vector<RosBooleanIoOutput> services;
  std::vector<RosBooleanIoOutput> gpio;
  std::map<std::string, std::pair<double, std::vector<RosBooleanIoOutput>>> read_back;
  for (const auto &output : outputs) {
    for (const auto &signal : output.rows) {
      const auto id = signal.descriptor.signal_id;
      if (const auto *mock = std::get_if<std::shared_ptr<MockBooleanOutputProvider>>(&output.provider)) {
        loop_back.push_back(
            {id.name,
             [provider = *mock, id](const bool value) {
               return provider->WriteOutput(id, value).outcome == core::ActionOutcome::kSucceeded;
             },
             [provider = *mock] { return provider->model_value(); }});
        continue;
      }
      const auto &ros = std::get<std::shared_ptr<RosBooleanOutputProvider>>(output.provider);
      require(device == nullptr || !device->real_lane_row, "io_output.mock_output",
              core::ProblemKind::not_allowed);
      const auto *address = std::get_if<RosGpioOutputAddress>(&ros->address());
      if (address == nullptr)
        services.push_back({id, ros});
      else if (!address->state)
        gpio.push_back({id, ros});
      else {
        auto &group = read_back[address->topic];
        group.first = address->state->rate_hz;
        group.second.push_back({id, ros});
      }
    }
  }
  const auto by_name = [](const auto &a, const auto &b) { return a.signal.name < b.signal.name; };
  std::vector<std::shared_ptr<IoScheduledDevice>> made;
  const auto &name = component.value();
  if (!loop_back.empty()) {
    std::sort(loop_back.begin(), loop_back.end(),
              [](const auto &a, const auto &b) { return a.name < b.name; });
    made.push_back(IoLoopBackDevice::Create(name, std::move(loop_back), loop_back_period_ns,
                                            reactions, *cell.clock(), cell.scheduler(), {},
                                            reporting));
  }
  if (!services.empty()) {
    require(device != nullptr && device->output_service_lost_after_ns,
            "io_output.output_service_lost_after_s", core::ProblemKind::missing);
    std::sort(services.begin(), services.end(), by_name);
    made.push_back(RosBooleanIoDevice::Create(
        name, std::move(services), ros_service_io_capabilities(*device->output_service_lost_after_ns),
        reactions, *cell.clock(), cell.scheduler(), {}, {}, reporting));
  }
  if (!gpio.empty()) {
    std::sort(gpio.begin(), gpio.end(), by_name);
    made.push_back(RosBooleanIoDevice::Create(name, std::move(gpio), ros_gpio_io_capabilities(),
                                              reactions, *cell.clock(), cell.scheduler(), {}, {},
                                              reporting));
  }
  std::size_t stream = 0U;
  for (auto &[topic, group] : read_back) {
    static_cast<void>(topic);
    std::sort(group.second.begin(), group.second.end(), by_name);
    auto caps = ros_gpio_read_back_capabilities(group.first);
    // Its stale stream faults the component, as the bank's (B8).
    auto stream_id = std::string(kIoGpioStateStreamId);
    if (stream > 0U) stream_id += "." + std::to_string(stream);
    ++stream;
    auto declared = host_component_stream_health()->Declare(
        component, {std::move(stream_id), caps.stale_after_ns, core::StreamSeverityDTO::kFault,
                    core::StreamTimestampSourceDTO::kArrival});
    if (!declared.ok()) return Reply::Err(declared.error());
    RosGpioReadBackHost host{
        [weak = std::weak_ptr<HostIoSignalRuntime>(runtime)](
            const std::string &id, const std::vector<core::IoSignalUpdateDTO> &updates,
            const std::int64_t received_at_ns) {
          if (const auto held = weak.lock())
            held->PublishAdapterUpdates(id, updates, received_at_ns);
        },
        std::move(declared.value())};
    made.push_back(RosBooleanIoDevice::Create(name, std::move(group.second), std::move(caps),
                                              reactions, *cell.clock(), cell.scheduler(), {},
                                              std::move(host), reporting));
  }
  return Reply::Ok(std::move(made));
}

core::ErrorDTO failure(const std::exception &error) {
  return core::CauseOf(error, "io_provider_installation_failed", "kernel");
}
} // namespace

ClosingDirection GripperClosingDirection(const content_identity::CanonicalValue &descriptor) {
  // Resolve the master joint sense once from the same presets as manual control.
  // Never guess a direction from a command, or detach without known endpoints.
  const auto *presets = descriptor.find_object_member("named_presets");
  if (!presets || !presets->is_array()) return ClosingDirection::unknown;
  const auto position = [&](std::string_view key) -> std::optional<double> {
    const auto *ref = descriptor.find_object_member(key);
    if (!ref || !ref->is_string()) return std::nullopt;
    for (const auto &row : presets->as_array()) {
      const auto *name = row.find_object_member("name");
      if (name && name->is_string() && name->as_string() == ref->as_string()) {
        const auto *master = row.find_object_member("master_position");
        if (master && master->is_number()) return master->as_number();
      }
    }
    return std::nullopt;
  };
  const auto open = position("open_state_ref");
  const auto closed = position("closed_state_ref");
  if (!open || !closed || *open == *closed) return ClosingDirection::unknown;
  return *closed > *open ? ClosingDirection::increasing : ClosingDirection::decreasing;
}

void HostIoSignalRuntime::BindGripSignals(const std::shared_ptr<RetainedGripperRuntime> &owner,
                                         const std::string &bundle,
                                         const content_identity::CanonicalValue &descriptor) {
  if (!owner || grasp_signals_.empty()) return;
  grip_bundle_ = bundle;
  const auto binding = owner->binding();
  const auto &target = binding.value().command_target_id.value();
  const core::IoSignalId id{binding.value().controllable_component_id,
                           std::string(deployment::kWorkpieceGraspedResourceRole) + "." + target};
  if (std::find(grasp_signals_.begin(), grasp_signals_.end(), id) == grasp_signals_.end()) return;
  auto &input = grip_inputs_.emplace_back(GripInput{id, target, owner, std::nullopt});
  input.direction = GripperClosingDirection(descriptor);
}

std::optional<core::ErrorDTO> HostIoSignalRuntime::RefreshGripSignals(
    std::optional<std::chrono::steady_clock::time_point> &next_change) {
  std::optional<core::ErrorDTO> error;
  for (auto &input : grip_inputs_) {
    // A transient read cannot withdraw a measured loss. Only a new
    // command, invalidation or retirement of this owner clears the row.
    auto lost = input.reported;
    std::optional<LostGrip> departure;
    const auto level = [&]() -> std::optional<bool> {
      auto owner = input.owner.lock();
      if (!owner) {
        lost = 0;
        return std::nullopt;
      }
      auto *backend = dynamic_cast<ros2_control_execution::Ros2GripperCommandBackend *>(
          owner->backend());
      if (!backend) return std::nullopt;
      const auto command = backend->held_command(input.target);
      if (!command || *command != lost) lost = 0;
      if (!command) return std::nullopt;
      const auto sources = owner->SnapshotPreparedMeasuredSources();
      if (!sources || !sources->ros_sources) return std::nullopt;
      const auto now = std::chrono::steady_clock::now();
      const auto opening = sources->ros_sources->ReadOpening(*command);
      if (opening.until_expiry) {
        const auto expires = now + *opening.until_expiry;
        if (!next_change || expires < *next_change) next_change = expires;
      }
      if (!owner->MatchesPreparedMeasuredSources(sources) ||
          command != backend->held_command(input.target)) return std::nullopt;
      if (!*command) return opening.position ? std::optional<bool>{false} : std::nullopt;
      const auto band = backend->opening_band(input.target);
      if (!band) return std::nullopt;
      const auto bounds = band->Bounds(*command);
      if (!bounds) return std::nullopt;
      const bool current = opening.position && band->ForSample(opening.received) == *command;
      // Only a valid departure can set the latch. A later feedback gap
      // temporarily invalidates the live level but cannot retract the fact.
      auto outside = opening.first_outside;
      if (!outside && current && (*opening.position < bounds->first ||
                                  *opening.position > bounds->second))
        outside = opening.position;
      if (outside) {
        lost = *command;
        if (input.reported != lost)
          departure = LostGrip{grip_bundle_, input.signal.controllable_component_id.value(),
                               input.target, lost, *outside, bounds->first, bounds->second,
                               Overclosed(input.direction, *outside, bounds->first, bounds->second)};
      }
      if (!current) return std::nullopt;
      return lost == 0;
    }();
    if (lost != input.reported) {
      {
        std::lock_guard lock(lost_grips_mutex_);
        std::erase_if(lost_grips_, [&](const auto &row) {
          return row.component == input.signal.controllable_component_id.value() &&
                 row.target == input.target;
        });
        if (departure) lost_grips_.push_back(std::move(*departure));
        input.reported = lost;
      }
      core::NotifyExecutionEventChange();
    }
    if (level == input.published) continue;
    if (auto failure = PublishSystemSignal(input.signal, level)) {
      if (!error) error = std::move(failure);
    } else {
      input.published = level;
    }
  }
  return error;
}

std::vector<CompositionIoResourcePredecessor>
CaptureCompositionIoResourcePredecessors(
    std::span<const Composition *const> roots) {
  std::vector<CompositionIoResourcePredecessor> result;
  for (const auto *root : roots) {
    if (!root)
      continue;
    CompositionIoResourcePredecessor receipt{root->bundle,
                                             root->publication_generation,
                                             {},
                                             root->io_output_channels,
                                             root->io_signal_runtime};
    if (root->io_provider_drivers)
      receipt.driver_groups.push_back(root->io_provider_drivers);
    for (const auto &view : root->participant_compositions) {
      require(view != nullptr, "io_composition.component_view", core::ProblemKind::missing);
      if (view->io_provider_drivers)
        receipt.driver_groups.push_back(view->io_provider_drivers);
    }
    result.push_back(std::move(receipt));
  }
  return result;
}

struct CompositionIoOwnerRecoverySnapshot final {
  struct Candidate {
    std::shared_ptr<IoProviderDriverRecord> driver;
    bool observer{};
  };
  struct Driver {
    std::shared_ptr<IoProviderDriverRecord> driver;
    std::shared_ptr<IoProviderDriverRecord::RosOwnerRecoverySnapshot> snapshot;
  };
  struct Output {
    std::shared_ptr<RosBooleanOutputProvider> provider;
    std::shared_ptr<const RosBooleanOutputProvider::TransportRecoverySnapshot>
        snapshot;
  };
  std::shared_ptr<ros2_control_execution::Ros2TransportResources> failed;
  std::vector<Candidate> candidates;
  std::vector<std::shared_ptr<HostIoOutputChannelEntry>> channels;
  std::vector<Driver> drivers;
  std::vector<Output> outputs;
  std::vector<core::ControllableComponentId> served;
  bool closed{};
};
struct CompositionIoOwnerRecoveryStage final {
  struct Driver {
    std::shared_ptr<IoProviderDriverRecord> driver;
    std::shared_ptr<IoProviderDriverRecord::RosOwnerRecoveryStage> stage;
  };
  struct Output {
    std::shared_ptr<RosBooleanOutputProvider> provider;
    std::shared_ptr<RosBooleanOutputProvider::TransportRecoveryStage> stage;
  };
  std::shared_ptr<CompositionIoOwnerRecoverySnapshot> snapshot;
  std::vector<Driver> drivers;
  std::vector<Output> outputs;
  std::vector<
      std::shared_ptr<RosBooleanOutputProvider::GpioTransportRecoveryStage>>
      topics;
};
std::shared_ptr<CompositionIoOwnerRecoverySnapshot>
CaptureCompositionIoOwnerRecovery(
    std::span<const Composition *const> roots,
    std::shared_ptr<ros2_control_execution::Ros2TransportResources> failed) {
  auto result = std::make_shared<CompositionIoOwnerRecoverySnapshot>();
  result->failed = std::move(failed);
  std::map<IoProviderDriverRecord *,
           CompositionIoOwnerRecoverySnapshot::Candidate>
      drivers;
  std::map<HostIoOutputChannelEntry *,
           std::shared_ptr<HostIoOutputChannelEntry>>
      channels;
  const auto include = [&](const Composition &view, bool bridge) {
    if (view.io_provider_drivers)
      for (const auto &driver : *view.io_provider_drivers) {
        if (!driver)
          continue;
        auto [it, inserted] = drivers.try_emplace(
            driver.get(),
            CompositionIoOwnerRecoverySnapshot::Candidate{driver, false});
        static_cast<void>(inserted);
        it->second.observer |= bridge && driver->InstalledStreamObserver();
      }
    for (const auto &channel : view.io_output_channels)
      if (channel)
        channels.emplace(channel.get(), channel);
  };
  for (const auto *root : roots)
    if (root) {
      const bool bridge = root->io_transport == result->failed &&
                          bool(root->component_stream_sample_bridge);
      include(*root, bridge);
      for (const auto &part : root->participant_compositions)
        if (part)
          include(*part, bridge);
    }
  for (auto &[key, row] : drivers) {
    static_cast<void>(key);
    result->candidates.push_back(std::move(row));
  }
  // Stage and snapshot preserve this common delivery-lock order by position.
  std::sort(result->candidates.begin(), result->candidates.end(),
            [](const auto &left, const auto &right) {
              return DeliveryLockOrder(left.driver, right.driver);
            });
  for (auto &[key, row] : channels) {
    static_cast<void>(key);
    result->channels.push_back(std::move(row));
  }
  return result;
}
void ResolveCompositionIoOwnerRecoveryServed(
    CompositionIoOwnerRecoverySnapshot &snapshot) {
  snapshot.served.clear();
  if (!snapshot.failed)
    return;
  for (const auto &candidate : snapshot.candidates) {
    if (candidate.driver->RosOwner() == snapshot.failed ||
        candidate.observer)
      snapshot.served.push_back(candidate.driver->domain()
                                    .provider()
                                    ->provider.controllable_component_id);
  }
  std::sort(snapshot.served.begin(), snapshot.served.end());
  snapshot.served.erase(
      std::unique(snapshot.served.begin(), snapshot.served.end()),
      snapshot.served.end());
}
core::Result<void>
CloseCompositionIoOwnerRecovery(CompositionIoOwnerRecoverySnapshot &snapshot) {
  using Reply = core::Result<void>;
  if (!snapshot.failed || snapshot.closed)
    return Reply::Err(core::MakeError("io_owner_recovery_invalid"));
  std::optional<core::ErrorDTO> failure;
  for (const auto &candidate : snapshot.candidates) {
    bool affected;
    {
      auto lock = candidate.driver->AcquireDelivery();
      affected = candidate.driver->UsesRosOwnerLocked(snapshot.failed) ||
                 candidate.observer;
    }
    if (!affected)
      continue;
    auto closed = candidate.driver->CloseAndCaptureRosOwnerRecovery(
        snapshot.failed, candidate.observer);
    if (!closed.ok()) {
      if (!failure)
        failure = closed.error();
      continue;
    }
    snapshot.drivers.push_back({candidate.driver, std::move(closed.value())});
  }
  if (failure)
    return Reply::Err(*failure);
  std::set<RosBooleanOutputProvider *> captured_outputs;
  for (const auto &channel : snapshot.channels) {
    const auto *provider =
        std::get_if<std::shared_ptr<RosBooleanOutputProvider>>(
            &channel->provider);
    if (provider && *provider &&
        (*provider)->BelongsToTransport(snapshot.failed) &&
        captured_outputs.insert(provider->get()).second)
      snapshot.outputs.push_back(
          {*provider, (*provider)->CaptureTransportRecovery()});
  }
  snapshot.closed = true;
  return Reply::Ok();
}
const std::vector<core::ControllableComponentId> &
CompositionIoOwnerRecoveryServed(
    const CompositionIoOwnerRecoverySnapshot &snapshot) {
  return snapshot.served;
}
core::Result<std::shared_ptr<CompositionIoOwnerRecoveryStage>>
StageCompositionIoOwnerRecovery(
    std::shared_ptr<CompositionIoOwnerRecoverySnapshot> snapshot,
    std::shared_ptr<ros2_control_execution::Ros2TransportResources>
        replacement) {
  using Reply = core::Result<std::shared_ptr<CompositionIoOwnerRecoveryStage>>;
  if (!snapshot || !snapshot->closed || !replacement ||
      replacement == snapshot->failed)
    return Reply::Err(core::MakeError("io_owner_recovery_invalid"));
  auto result = std::make_shared<CompositionIoOwnerRecoveryStage>();
  result->snapshot = std::move(snapshot);
  for (const auto &row : result->snapshot->drivers) {
    auto prepared = IoProviderDriverRecord::StageRosOwnerRecovery(row.snapshot,
                                                                  replacement);
    if (!prepared.ok())
      return Reply::Err(prepared.error());
    result->drivers.push_back({row.driver, std::move(prepared.value())});
  }
  std::map<
      RosBooleanOutputProvider::GpioTopic *,
      std::shared_ptr<RosBooleanOutputProvider::GpioTransportRecoveryStage>>
      topics;
  for (const auto &row : result->snapshot->outputs) {
    auto pin = row.provider->gpio_topic();
    std::shared_ptr<RosBooleanOutputProvider::GpioTransportRecoveryStage> topic;
    if (pin) {
      const auto found = topics.find(pin.get());
      if (found == topics.end()) {
        auto prepared = RosBooleanOutputProvider::StageGpioTransportRecovery(
            pin, replacement);
        if (!prepared.ok())
          return Reply::Err(prepared.error());
        topic = std::move(prepared.value());
        topics.emplace(pin.get(), topic);
        result->topics.push_back(topic);
      } else
        topic = found->second;
    }
    auto prepared = RosBooleanOutputProvider::StageTransportRecovery(
        row.snapshot, replacement, topic);
    if (!prepared.ok())
      return Reply::Err(prepared.error());
    result->outputs.push_back({row.provider, std::move(prepared.value())});
  }
  return Reply::Ok(std::move(result));
}
core::Result<void>
CommitCompositionIoOwnerRecovery(CompositionIoOwnerRecoveryStage &stage) {
  using Reply = core::Result<void>;
  std::vector<std::unique_lock<std::mutex>> locks;
  locks.reserve(stage.drivers.size());
  for (const auto &row : stage.drivers)
    locks.push_back(row.driver->AcquireDelivery());
  for (std::size_t i = 0; i < stage.drivers.size(); ++i)
    if (!stage.drivers[i].driver->MatchesRosOwnerRecoveryLocked(
            *stage.snapshot->drivers[i].snapshot))
      return Reply::Err(core::MakeError("io_owner_recovery_stale"));
  for (const auto &row : stage.snapshot->outputs)
    if (!row.provider->MatchesTransportRecovery(*row.snapshot))
      return Reply::Err(core::MakeError("io_owner_recovery_stale"));
  for (auto &topic : stage.topics)
    RosBooleanOutputProvider::CommitGpioTransportRecovery(*topic);
  for (auto &row : stage.outputs)
    row.provider->CommitTransportRecovery(*row.stage);
  for (auto &row : stage.drivers)
    row.driver->CommitRosOwnerRecoveryLocked(*row.stage);
  return Reply::Ok();
}
void ActivateCompositionIoOwnerRecovery(
    CompositionIoOwnerRecoveryStage &stage) noexcept {
  for (auto &row : stage.drivers)
    IoProviderDriverRecord::ActivateRosOwnerRecovery(*row.stage);
}

core::Result<void> PrepareCompositionIoProviderResources(
    Composition &candidate, RetainedCellRuntime &cell,
    rclcpp::Node::SharedPtr generic_node,
    std::span<const CompositionIoResourcePredecessor> actual_existing,
    std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner,
    const ComponentAdapterRegistry *adapter_registry,
    std::shared_ptr<ros2_control_execution::SignalRecorder> signal_recorder,
    const IoAnomalyReporting &anomaly_reporting) {
  using Reply = core::Result<void>;
  try {
    // Runtime and driver installation records retain copies of this node.
    // Share the owner-retired borrow through all of those records.
    if (owner) generic_node = owner->retain_entity(std::move(generic_node));
    if (candidate.io_resource_preparation &&
        candidate.io_resource_preparation->publication_generation ==
            candidate.publication_generation) {
      if (candidate.io_resource_preparation->complete)
        return Reply::Ok();
      return Reply::Err(core::MakeError("io_resource_preparation_incomplete"));
    }
    const auto catalog = deployment::ResolveCompiledIoSignalCatalog(
        candidate.bundle->value().cell_graph);
    if (!catalog.ok())
      return Reply::Err(catalog.error());
    const auto devices = deployment::ResolveRetainedIoProviderDevices(
        candidate.bundle->value().cell_graph);
    if (!devices.ok())
      return Reply::Err(devices.error());
    // The authored answer bound of each device's acknowledged outputs.
    const auto lost_after_ns = [&](const deployment::RetainedIoSignalConfiguration &row) {
      for (const auto &device : devices.value())
        if (device.runtime_unit_id == row.runtime_unit_id &&
            device.controllable_component_id == row.descriptor.signal_id.controllable_component_id)
          return device.output_service_lost_after_ns.value_or(0);
      return core::Duration{0};
    };
    const auto key_capacity = CompiledProgramBlackboardKeyCapacity(candidate);
    if (!key_capacity.ok())
      return Reply::Err(key_capacity.error());
    auto existing = existing_channels(actual_existing);
    std::map<core::InterruptSourceId, HostIoSignalRuntime::SourceInput> sources;
    std::map<core::ResourceId, std::vector<HostIoOutputAliasInstallation>>
        aliases;
    std::map<core::ControlDomainId, std::shared_ptr<IoProviderDriverRecord>>
        drivers;
    // Compiled system signals have no I/O driver or lifecycle: the runtime
    // owns their one in-process source.
    std::vector<deployment::RetainedIoSignalConfiguration> system_rows;
    // A robot controller's I/O member signals on the real lane: no
    // I/O driver either; their family's I/O update sink feeds them.
    std::vector<deployment::RetainedIoSignalConfiguration> adapter_rows;
    for (const auto &row : catalog.value()) {
      if (row.provider.profile == deployment::kSystemCarriedObjectProfile) {
        system_rows.push_back(row);
        continue;
      }
      if (row.provider.profile == deployment::kComponentAdapterIoProfile) {
        adapter_rows.push_back(row);
        continue;
      }
      const auto driver = driver_for(candidate, row);
      if (row.descriptor.direction == core::IoSignalDirection::kOutput &&
          driver->resources_installed())
        require(row.descriptor.output_resource &&
                    existing.contains(*row.descriptor.output_resource),
                "io_output.alias_output_channel", core::ProblemKind::missing);
      if (owner &&
          row.descriptor.direction == core::IoSignalDirection::kOutput &&
          driver->resources_installed() &&
          (row.provider.profile == "ros_set_bool" ||
           row.provider.profile == "ros2_control_gpio")) {
        const auto &channel =
            existing.at(*row.descriptor.output_resource).entry;
        const auto *leaf =
            std::get_if<std::shared_ptr<RosBooleanOutputProvider>>(
                &channel->provider);
        if (!leaf || !*leaf || driver->RosOwner() != owner ||
            !(*leaf)->BelongsToTransport(owner))
          return Reply::Err(core::MakeError("io_ros_owner_mismatch"));
      }
      const auto [known, inserted] =
          drivers.emplace(driver->domain().control_domain_id, driver);
      require(inserted || known->second == driver,
              "io_provider.control_domain", core::ProblemKind::ambiguous_reference);
      if (row.descriptor.direction == core::IoSignalDirection::kInput) {
        auto &source = sources[row.descriptor.source_id];
        require(source.rows.empty() || source.driver == driver,
                "io_signal.source_driver", core::ProblemKind::mismatch);
        source.driver = driver;
        source.installation_occurrence = driver->runtime_unit_epoch();
        source.node = generic_node;
        source.rows.push_back(row);
        if (row.provider.profile == "geometric_contact") {
          if (!source.geometric_contact)
            source.geometric_contact =
                geometric_contact_binding(candidate, row, cell.scheduler());
          else
            require(source.rows.front().provider.robot_component_id ==
                            row.provider.robot_component_id &&
                        source.rows.front().provider.target_scene_resource_id ==
                            row.provider.target_scene_resource_id &&
                        source.rows.front().provider.contact_a == row.provider.contact_a &&
                        source.rows.front().provider.contact_b == row.provider.contact_b &&
                        source.rows.front().provider.trip_depth_m ==
                            row.provider.trip_depth_m &&
                        source.rows.front().provider.release_depth_m ==
                            row.provider.release_depth_m,
                    "io_signal.geometric_contact_selector", core::ProblemKind::mismatch);
          source.geometric_contact->signals.push_back(row.descriptor);
        }
      } else {
        require(row.descriptor.output_resource.has_value(),
                "io_output.resource", core::ProblemKind::missing);
        auto delivery = driver->AcquireDelivery();
        aliases[*row.descriptor.output_resource].push_back(
            {row, driver->occurrence(),
             driver->driver_observation_generation_locked(), driver,
             candidate.publication_generation, lost_after_ns(row)});
        // A Mock output reports its written value back; a GPIO output
        // linked to its state interface reads it there (B7).
        if (row.provider.profile == "mock_output" ||
            (row.provider.profile == "ros2_control_gpio" && row.provider.state))
          adapter_rows.push_back(row);
      }
    }
    // These labels come from the same sealed catalog/actual alias proof above.
    // The helper only borrows the leaf's actual opaque whole-topic pin; the
    // leaf independently rechecks ROS context/address on construction.
    std::vector<HostIoGpioTopicPin> captured_topics;
    for (const auto &[resource, channel] : existing) {
      static_cast<void>(resource);
      if (!channel.gpio_topic) continue;
      const auto *provider =
          std::get_if<std::shared_ptr<RosBooleanOutputProvider>>(&channel.entry->provider);
      require(provider && *provider && (*provider)->gpio_topic(),
              "io_output.gpio_topic", core::ProblemKind::missing);
      captured_topics.push_back({*channel.gpio_topic, (*provider)->gpio_topic()});
    }
    std::vector<HostIoOutputAliasInstallation> fresh_aliases;
    for (const auto &[resource, rows] : aliases)
      if (!existing.contains(resource))
        fresh_aliases.insert(fresh_aliases.end(), rows.begin(), rows.end());
    auto created = CreateHostIoOutputChannels(std::move(fresh_aliases),
                                              generic_node, *cell.clock(),
                                              captured_topics, owner);
    if (!created.ok())
      return Reply::Err(created.error());
    std::map<core::ResourceId, std::shared_ptr<HostIoOutputChannelEntry>>
        channels;
    for (auto &entry : created.value()) {
      const auto id = entry.resource_id;
      channels.emplace(
          id, std::make_shared<HostIoOutputChannelEntry>(std::move(entry)));
    }
    // Resolve each device period once for both the loop-back and the recorder.
    std::map<core::ControlDomainId, std::int64_t> periods;
    std::map<core::IoSignalId, double> rates;
    for (const auto &[id, driver] : drivers) {
      const auto &member = driver->domain().provider()->provider;
      auto &period = periods[id];
      period = kIoLoopBackSendPeriodNs;
      for (const auto &device : devices.value()) {
        if (device.runtime_unit_id != member.provider_runtime_unit_id ||
            device.controllable_component_id != member.controllable_component_id ||
            !device.real_lane_row) continue;
        auto row = device.real_lane_row->as_object();
        const auto &adapter = device.real_lane_row->find_object_member("adapter")->as_string();
        if (device.device_settings)
          for (const auto &[key, field] : device.device_settings->as_object())
            row.emplace_back(key, field);
        const auto *family = adapter_registry ? adapter_registry->Find(adapter) : nullptr;
        if (!family || !family->io_send_period_ns) {
          link::ErrorDetailsComponentStreamT arm;
          arm.adapter_family = adapter;
          return Reply::Err(core::MakeError("component_adapter_unknown", std::move(arm)));
        }
        period = family->io_send_period_ns(content_identity::CanonicalValue(std::move(row)));
      }
    }
    if (signal_recorder) {
      std::map<std::string, double> stream_rates;
      for (const auto *view : views(candidate)) {
        const auto *io = dynamic_cast<const IoModelComponent *>(view->component_adapter.get());
        if (io) stream_rates[view->controllable_component_id.value()] =
            1e9 / static_cast<double>(io->model().capabilities().stream_period_ns);
      }
      for (const auto &row : catalog.value()) {
        const auto &component = row.descriptor.signal_id.controllable_component_id.value();
        const auto &profile = row.provider.profile;
        double hz{};
        if (profile == deployment::kComponentAdapterIoProfile)
          hz = stream_rates.at(component);
        else if (profile == "mock_output" || (profile == "mock" && row.provider.echo_output_signal_name))
          hz = 1e9 / static_cast<double>(periods.at(
              driver_for(candidate, row)->domain().control_domain_id));
        else if (row.provider.state)
          hz = row.provider.state->rate_hz;
        else if (profile == "geometric_contact")
          hz = 1e9 / static_cast<double>(
              sources.at(row.descriptor.source_id).geometric_contact->sample_period_ns);
        if (hz > 0) rates.emplace(row.descriptor.signal_id, hz);
      }
    }
    auto runtime =
        sources.empty() && system_rows.empty() && adapter_rows.empty() &&
                key_capacity.value() == 0U
            ? std::shared_ptr<HostIoSignalRuntime>{}
            : HostIoSignalRuntime::Create(
                  candidate.publication_generation.value(), std::move(sources),
                  cell.clock(), cell.scheduler(), key_capacity.value(),
                  std::move(system_rows), std::move(adapter_rows),
                  std::move(signal_recorder), rates);
    if (runtime)
      for (const auto *view : views(candidate))
        runtime->BindGripSignals(view->gripper_runtime, candidate.bundle->retained_bundle_id().value(),
                                 view->direct_control_gripper_descriptor);
    for (const auto &[resource, rows] : aliases) {
      static_cast<void>(rows);
      const auto old = existing.find(resource);
      if (old != existing.end())
        channels.emplace(resource, old->second.entry);
    }
    for (const auto &row : catalog.value()) {
      if (row.provider.profile != "mock_output" ||
          row.descriptor.direction != core::IoSignalDirection::kOutput)
        continue;
      const auto *provider = std::get_if<std::shared_ptr<MockBooleanOutputProvider>>(
          &channels.at(*row.descriptor.output_resource)->provider);
      require(runtime && provider && *provider, "io_output.mock_channel", core::ProblemKind::wrong_type);
      runtime->AddMockOutput(*provider, row.descriptor.signal_id);
    }
    for (const auto &row : catalog.value()) {
      if (!row.provider.echo_output_signal_name)
        continue;
      const core::IoSignalId output{
          row.descriptor.signal_id.controllable_component_id,
          *row.provider.echo_output_signal_name};
      const auto match = std::find_if(catalog.value().begin(), catalog.value().end(),
          [&](const auto &candidate_row) {
            return candidate_row.descriptor.signal_id == output &&
                   candidate_row.descriptor.direction == core::IoSignalDirection::kOutput;
          });
      require(runtime && match != catalog.value().end() &&
                  match->descriptor.output_resource && row.provider.echo_delay_ns,
              "io_output.echo", core::ProblemKind::missing);
      const auto channel = channels.find(*match->descriptor.output_resource);
      require(channel != channels.end(), "io_output.echo_channel", core::ProblemKind::missing);
      const auto *provider = std::get_if<std::shared_ptr<MockBooleanOutputProvider>>(
          &channel->second->provider);
      require(provider && *provider, "io_output.echo_channel", core::ProblemKind::wrong_type);
      runtime->AddMockEcho(*provider, row.descriptor.signal_id,
                           *row.provider.echo_delay_ns);
    }
    std::vector<std::shared_ptr<HostIoOutputChannelEntry>> candidate_channels;
    candidate_channels.reserve(channels.size());
    for (const auto &[resource, entry] : channels) {
      static_cast<void>(resource);
      candidate_channels.push_back(entry);
    }
    candidate.io_resource_preparation = CompositionIoResourcePreparation{
        candidate.publication_generation, false};
    candidate.io_output_channels = std::move(candidate_channels);
    candidate.io_signal_runtime = runtime;
    for (const auto &[resource, rows] : aliases) {
      const auto old = existing.find(resource);
      if (old == existing.end())
        continue;
      const auto replaced = std::visit(
          [&](const auto &provider) {
            using Provider =
                typename std::decay_t<decltype(provider)>::element_type;
            using Alias = std::conditional_t<
                std::is_same_v<Provider, MockBooleanOutputProvider>,
                MockBooleanOutputAlias, RosBooleanOutputAlias>;
            const bool mock =
                std::is_same_v<Provider, MockBooleanOutputProvider>;
            std::vector<Alias> installed;
            for (const auto &row : rows) {
              const auto &profile = row.row.provider.profile;
              // The sealed canonical resource includes the complete profile
              // and typed address. Matching that same actual channel above
              // preserves its immutable SetBool/GPIO selector tuple.
              require(mock ? profile == "mock_output"
                           : (profile == "ros_set_bool" ||
                              profile == "ros2_control_gpio"),
                      "io_output.channel.profile", core::ProblemKind::mismatch);
              installed.push_back({row.row.descriptor.signal_id, row.provider,
                                   row.prepared_driver_generation,
                                   row.actual_driver_owner});
            }
            return provider->RebindAliases(old->second.actual.aliases,
                                           std::move(installed),
                                           candidate.publication_generation);
          },
          old->second.entry->provider);
      if (!replaced.ok())
        return Reply::Err(replaced.error());
    }
    for (const auto &[resource, old] : existing) {
      if (aliases.contains(resource))
        continue;
      for (const auto &alias : old.actual.aliases)
        std::visit(
            [&](const auto &provider) {
              provider->ShutdownOccurrence(alias.provider,
                                           alias.actual_driver_owner);
            },
            old.entry->provider);
    }
    // After allocating/validating the candidate, retire old timers before any
    // source handoff. Actual borrowed leaf/driver lifetimes remain retained.
    std::set<HostIoSignalRuntime *> retired;
    for (const auto &root : actual_existing)
      if (root.runtime && root.runtime != runtime &&
          retired.insert(root.runtime.get()).second)
        root.runtime->Shutdown();
    // IO-1: the Deployment rows of the devices' optional `inputs` streams.
    const auto stream_rows =
        deployment::ComponentStreamParameterOverrides(*candidate.bundle);
    // The I/O write models this Apply replaces end after every delivery
    // barrier is released (their waiting writes end not submitted).
    std::vector<std::shared_ptr<IoScheduledDevice>> replaced_devices;
    struct EndReplaced final {
      std::vector<std::shared_ptr<IoScheduledDevice>> &devices;
      ~EndReplaced() {
        for (const auto &device : devices)
          if (device) device->Shutdown();
      }
    } end_replaced{replaced_devices};
    for (const auto &[id, driver] : drivers) {
      std::vector<IoProviderInputSourceInstallation> inputs;
      if (runtime) {
        const auto found = runtime->driver_input_installations().find(driver);
        if (found != runtime->driver_input_installations().end())
          inputs = found->second;
      }
      std::vector<IoProviderOutputChannelInstallation> outputs;
      for (const auto &[resource, rows] : aliases) {
        std::vector<deployment::RetainedIoSignalConfiguration> own;
        for (const auto &row : rows)
          if (row.provider.control_domain_id == id)
            own.push_back(row.row);
        if (!own.empty())
          outputs.push_back(
              {resource, std::move(own), channels.at(resource)->provider});
      }
      {
        const auto &membership = driver->domain().provider()->provider;
        const deployment::RetainedIoProviderDeviceConfiguration *row = nullptr;
        for (const auto &device : devices.value())
          if (device.runtime_unit_id == membership.provider_runtime_unit_id &&
              device.controllable_component_id == membership.controllable_component_id)
            row = &device;
        auto made = model_devices(row, membership.controllable_component_id, outputs,
                                  periods.at(id), cell, runtime, anomaly_reporting);
        if (!made.ok()) return Reply::Err(made.error());
        auto delivery = driver->AcquireDelivery();
        auto replaced = driver->ReplaceModelDevicesLocked(std::move(made.value()));
        replaced_devices.insert(replaced_devices.end(), replaced.begin(), replaced.end());
      }
      const bool installed = driver->resources_installed();
      if (installed && inputs.empty()) {
        // An output-only retained record has no source incarnation or timer
        // owner to hand off. Its actual channel/publication rebind above is
        // the Apply effect; do not invent an input merely to reset its model.
        const auto &membership = driver->domain().provider()->provider;
        const bool has_input = std::any_of(
            catalog.value().begin(), catalog.value().end(),
            [&](const auto &row) {
              return row.descriptor.direction ==
                         core::IoSignalDirection::kInput &&
                     row.descriptor.signal_id.controllable_component_id ==
                         membership.controllable_component_id &&
                     row.runtime_unit_id ==
                         membership.provider_runtime_unit_id &&
                     std::binary_search(membership.signal_names.begin(),
                                        membership.signal_names.end(),
                                        row.descriptor.signal_id.name);
            });
        require(!has_input,
                "io_input.ingress", core::ProblemKind::missing);
        continue;
      }
      auto delivery = driver->AcquireDelivery();
      auto cancel = runtime ? runtime->cancellation_hook(driver)
                            : std::function<void()>{[] {}};
      auto lifecycle = runtime ? runtime->input_lifecycle_hook(driver)
                               : IoProviderDriverRecord::InputLifecycleHook{};
      auto acquisition =
          runtime ? runtime->input_acquisition_hook(driver)
                  : IoProviderDriverRecord::InputAcquisitionHook{};
      const auto prepared =
          installed
              ? driver->RebindInputsLocked(delivery, std::move(inputs), std::move(cancel),
                                           std::move(lifecycle),
                                           std::move(acquisition), owner)
              : driver->InstallResourcesLocked(
                    delivery, std::move(inputs), std::move(outputs), std::move(cancel),
                    std::move(lifecycle), std::move(acquisition), owner);
      if (!prepared.ok())
        return Reply::Err(prepared.error());
      std::optional<std::int64_t> inputs_budget_ns;
      for (const auto &row : stream_rows)
        if (row.controllable_component_id ==
                driver->domain().provider()->provider.controllable_component_id &&
            row.stream_id == kIoDeviceInputsStreamId)
          inputs_budget_ns = row.budget_ns;
      const auto stream = driver->SetInputsStreamLocked(inputs_budget_ns);
      if (!stream.ok())
        return Reply::Err(stream.error());
    }
    for (const auto &root : actual_existing)
      if (root.runtime && !root.runtime->driver_input_installations().empty()) {
        const auto drained = root.runtime->DrainPending();
        if (!drained.ok())
          return Reply::Err(drained.error());
      }
    candidate.io_resource_preparation->complete = true;
    return Reply::Ok();
  } catch (const std::exception &error) {
    return Reply::Err(failure(error));
  }
}

} // namespace manyforge::roboplan_backend::host_detail
