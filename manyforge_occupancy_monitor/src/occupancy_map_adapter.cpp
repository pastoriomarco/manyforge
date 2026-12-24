#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/external_text.hpp>
#include <manyforge_occupancy_monitor/mask_bodies.hpp>
#include <manyforge_occupancy_monitor/occupancy_map_adapter.hpp>

#include <cstring>
#include <exception>
#include <stdexcept>
#include <variant>
#include <utility>

namespace manyforge::occupancy_monitor {
namespace {

std::string Milliseconds(const std::int64_t nanoseconds) {
  return std::to_string(static_cast<double>(nanoseconds) * 1e-6);
}

std::string Percent(const std::uint64_t part, const std::uint64_t whole) {
  return std::to_string(100.0 * static_cast<double>(part) / static_cast<double>(whole));
}

/// The core's refusal of the map configuration as a typed problem.
core::ProblemError ConfigurationProblem(const occupancy_map::Error error) {
  switch (error) {
    case occupancy_map::Error::kCapacityExceeded:
      return core::ProblemError("map.max_nodes", core::ProblemKind::out_of_range);
    case occupancy_map::Error::kInvalidConfiguration:
      return core::ProblemError("map", core::ProblemKind::invalid_value);
    default:
      return core::ProblemError("map", core::ProblemKind::unsupported);
  }
}

}  // namespace

std::string_view ViewerBridgeStatusName(const ViewerBridgeStatus status) noexcept {
  switch (status) {
    case ViewerBridgeStatus::kRunning:
      return "running";
    case ViewerBridgeStatus::kExited:
      return "exited";
    case ViewerBridgeStatus::kStartFailed:
      return "start_failed";
    case ViewerBridgeStatus::kStopFailed:
      return "stop_failed";
    case ViewerBridgeStatus::kNone:
      break;
  }
  return {};
}

std::shared_ptr<const core::Fault> OwnerWaitFault(const int error, const std::int64_t since_ns) {
  core::Fault fault;
  fault.code = core::FaultCode::kComponentOwnerFailed;
  fault.reason = core::ErrorReason::occupancy_owner_wait_failed;
  // OD-649 D8: Recover starts a new owner with an empty map.
  fault.clearable = true;
  fault.operator_action = core::FaultOperatorAction::kRecover;
  fault.since_ns = since_ns;
  // The OS's text (C19): outside text, bounded by its source.
  core::ExternalText text;
  text.text = "futex wait: " + std::string(std::strerror(error)) + " (errno " +
              std::to_string(error) + ")";
  fault.external_text = std::move(text);
  return std::make_shared<const core::Fault>(std::move(fault));
}

std::shared_ptr<const core::Fault> ViewerBridgeFault(const ViewerBridgeStatus status,
                                                     core::ExternalText tail,
                                                     const std::int64_t now_ns) {
  if (status != ViewerBridgeStatus::kExited && status != ViewerBridgeStatus::kStopFailed)
    return nullptr;
  core::Fault fault;
  fault.code = status == ViewerBridgeStatus::kExited ? core::FaultCode::kProcessExited
                                                     : core::FaultCode::kProcessStopFailed;
  fault.clearable = true;
  fault.operator_action = core::FaultOperatorAction::kRecover;
  fault.since_ns = now_ns;
  if (status == ViewerBridgeStatus::kExited) {
    // The bridge's own output (C19), its last bytes, marked when cut.
    const auto kept = link::CutToSuffixCeiling(tail.text, link::kExternalTextBytes);
    core::ExternalText text;
    text.text = std::string(kept.text);
    text.cut = kept.cut || tail.cut;
    fault.external_text = std::move(text);
  }
  return std::make_shared<const core::Fault>(std::move(fault));
}

std::shared_ptr<const core::Fault> OwnerFaultLatch::Get(const MonitorStatus &status) {
  if (status.wake_error == 0) return nullptr;
  const std::lock_guard lock(mutex_);
  if (!fault_ || owner_restarts_ != status.owner_restarts) {
    fault_ = OwnerWaitFault(status.wake_error, status.wake_failed_at_ns);
    owner_restarts_ = status.owner_restarts;
  }
  return fault_;
}

core::ComponentState OccupancyMapState(const OccupancyMapSettings &settings, const bool prepared,
                                       const MonitorStatus &status,
                                       const std::optional<ViewerStatus> &viewer,
                                       const ViewerBridgeStatus bridge,
                                       std::shared_ptr<const core::Fault> fault,
                                       const std::int64_t now_ns) {
  core::ComponentState state;
  state.observed_at_ns = now_ns;
  state.activity = core::ComponentActivity::kIdle;
  state.lifecycle = !prepared              ? core::ComponentLifecycle::kNotPrepared
                    : status.integrating ? core::ComponentLifecycle::kEnabled
                                         : core::ComponentLifecycle::kPrepared;
  // DX-4830 (5b): the owner ended on an unexpected wait error (its latched
  // fault, one onset); or (OD-649 D6) the viewer's bridge failed.
  if (fault) {
    state.lifecycle = core::ComponentLifecycle::kFault;
    state.fault = std::move(fault);
  }
  const auto budget = static_cast<std::int64_t>(settings.stream_budget_s * 1e9);
  for (std::size_t index = 0; index != settings.cameras.size(); ++index) {
    const auto &camera = settings.cameras[index];
    core::ComponentStream stream{camera.component_id, core::StreamFreshness::kNone, std::nullopt};
    if (prepared && status.integrating && !camera.depth_topic.empty()) {
      const auto &received = status.cameras[index].last_received_ns;
      if (received) stream.age_ns = now_ns - *received;
      stream.freshness = stream.age_ns && *stream.age_ns <= budget ? core::StreamFreshness::kFresh
                                                                   : core::StreamFreshness::kStale;
    }
    state.streams.push_back(std::move(stream));
  }
  if (!prepared) return state;
  const auto detail = [&](std::string name, std::string value) {
    state.details.push_back({std::move(name), std::move(value)});
  };
  const auto count = [&](std::string name, const std::uint64_t value) {
    detail(std::move(name), std::to_string(value));
  };
  count("revision", status.revision);
  count("incarnation", status.incarnation);
  if (status.owner_restarts != 0U) count("owner_restarts", status.owner_restarts);
  count("publications", status.publications);
  count("clear_requested", status.clear_requested);
  count("clear_applied", status.clear_applied);
  if (status.clear_refusals != 0U) count("clear_refusals", status.clear_refusals);
  detail("masked", status.masked ? "true" : "false");
  count("mask_world_revision", status.mask_world_revision);
  if (status.mask_refusals != 0U) count("mask_refusals", status.mask_refusals);
  if (status.last_mask_refusal)
    detail("last_mask_refusal", std::string(MaskRefusalName(*status.last_mask_refusal)));
  if (status.publish_refusals != 0U) {
    count("publish_refusals", status.publish_refusals);
    detail("last_publish_error", status.last_publish_error);
  }
  count("read_retries", status.read_retries);
  count("expired_nodes", status.expired_nodes);
  count("evicted_nodes", status.evicted_nodes);
  count("allowed_cpus", status.allowed_cpus);
  detail("commit_ms", Milliseconds(status.last_commit_ns));
  detail("commit_max_ms", Milliseconds(status.max_commit_ns));
  detail("exposure_age_ms", Milliseconds(status.last_exposure_age_ns));
  detail("exposure_age_max_ms", Milliseconds(status.max_exposure_age_ns));
  if (viewer) {
    detail("viewer_subscribed", viewer->subscribed ? "true" : "false");
    count("viewer_publications", viewer->publications);
    if (viewer->oversize != 0U) {
      count("viewer_oversize", viewer->oversize);
      count("viewer_oversize_voxels", viewer->oversize_voxels);
    }
    count("viewer_leaves", viewer->last_leaves);
  }
  if (bridge != ViewerBridgeStatus::kNone)
    detail("viewer_bridge", std::string(ViewerBridgeStatusName(bridge)));
  for (std::size_t index = 0; index != settings.cameras.size(); ++index) {
    const auto &counters = status.cameras[index];
    const auto &id = settings.cameras[index].component_id;
    count(id + ".received", counters.received);
    count(id + ".integrated", counters.integrated);
    for (std::size_t reason = 0; reason != kFrameDropCount; ++reason)
      if (counters.dropped[reason] != 0U)
        count(id + ".dropped." + std::string(FrameDropName(static_cast<FrameDrop>(reason))),
              counters.dropped[reason]);
    if (counters.last_drop)
      detail(id + ".last_drop", std::string(FrameDropName(*counters.last_drop)));
    // The transform-miss fraction of each lookup stage, among the images
    // that reached it.
    if (counters.pose_attempts != 0U)
      detail(id + ".pose_miss_percent", Percent(counters.pose_misses, counters.pose_attempts));
    if (counters.motion_attempts != 0U)
      detail(id + ".motion_pose_miss_percent",
             Percent(counters.motion_misses, counters.motion_attempts));
    if (counters.mask_attempts != 0U)
      detail(id + ".mask_miss_percent", Percent(counters.mask_misses, counters.mask_attempts));
    detail(id + ".last_integrated_stamp_ns", std::to_string(counters.last_integrated_stamp_ns));
    detail(id + ".integrate_ms", Milliseconds(counters.last_integrate_ns));
    detail(id + ".integrate_max_ms", Milliseconds(counters.max_integrate_ns));
    detail(id + ".admission_age_ms", Milliseconds(counters.last_admission_age_ns));
    detail(id + ".integrated_age_ms", Milliseconds(counters.last_integrated_age_ns));
    detail(id + ".integrated_age_max_ms", Milliseconds(counters.max_integrated_age_ns));
  }
  return state;
}

OccupancyMapAdapter::OccupancyMapAdapter(OccupancyMapSettings settings,
                                         std::shared_ptr<IDepthCameraLink> link,
                                         MonitorPorts ports, const std::size_t readers,
                                         std::shared_ptr<IViewerTopic> viewer_topic,
                                         ViewerBridge bridge)
    : settings_(std::move(settings)), link_(std::move(link)), bridge_(std::move(bridge)) {
  if (!link_) throw core::ProblemError("link", core::ProblemKind::missing);
  auto created =
      OccupancyMonitor::Create(settings_, std::move(ports), readers + (viewer_topic ? 1U : 0U));
  if (const auto *error = std::get_if<occupancy_map::Error>(&created))
    throw ConfigurationProblem(*error);
  monitor_ = std::move(std::get<std::unique_ptr<OccupancyMonitor>>(created));
  // The settings Create accepted have a capacity.
  max_serialized_bytes_ = occupancy_map::CapacityOf(MapConfig(settings_, readers))->serialized_bytes;
  if (viewer_topic)
    viewer_ = std::make_unique<OccupancyViewer>(
        [monitor = monitor_.get()] { return monitor->Read(); },
        [monitor = monitor_.get()] {
          return OccupancyViewer::Epoch{monitor->Incarnation(), monitor->AppliedClear()};
        },
        std::move(viewer_topic), ViewerMaxVoxels(settings_));
  monitor_->Start();
  if (viewer_) viewer_->Start();
}

OccupancyMapAdapter::~OccupancyMapAdapter() {
  // The teardown owner, outside every lock, while it holds all three: no
  // image reaches the inbox any more; then the viewer and the owner thread
  // end. A callback still past its gate holds only the inbox. A bridge the
  // host did not retire is stopped with its process handle.
  link_->Unsubscribe();
  if (viewer_) viewer_->Stop();
  monitor_->Stop();
}

OccupancyMapAdapter::BridgeSample OccupancyMapAdapter::BridgeState(
    core::ExternalText *const tail) const {
  BridgeSample sample;
  {
    const std::lock_guard lock(bridge_mutex_);
    sample.process = bridge_process_;
    if (bridge_stop_failed_) sample.status = ViewerBridgeStatus::kStopFailed;
    else if (bridge_start_failed_) sample.status = ViewerBridgeStatus::kStartFailed;
  }
  if (sample.status != ViewerBridgeStatus::kNone || !sample.process) return sample;
  // Asked outside the adapter's lock (the process takes its own).
  const auto exit_reason = sample.process->exited();
  if (!exit_reason) {
    sample.status = ViewerBridgeStatus::kRunning;
    return sample;
  }
  if (tail) {
    *tail = sample.process->output_tail();
    if (tail->text.empty()) tail->text = *exit_reason;
  }
  sample.status = ViewerBridgeStatus::kExited;
  return sample;
}

core::Result<void> OccupancyMapAdapter::StopBridge() {
  std::shared_ptr<roboplan_backend::IComponentProcess> process;
  {
    const std::lock_guard lock(bridge_mutex_);
    process = bridge_process_;
  }
  if (!process) return core::Result<void>::Ok();
  auto stopped = [&] {
    try {
      return process->stop();
    } catch (...) {
      return core::Result<void>::Err(core::MakeError("component_process_stop_failed"));
    }
  }();
  const std::lock_guard lock(bridge_mutex_);
  bridge_stop_failed_ = !stopped.ok();
  if (stopped.ok() && bridge_process_ == process) bridge_process_.reset();
  return stopped;
}

core::Result<void> OccupancyMapAdapter::StartBridge() {
  if (!bridge_.start_process) return core::Result<void>::Ok();
  // A failed stop keeps the old process: no second bridge beside it.
  if (auto stopped = StopBridge(); !stopped.ok()) return stopped;
  std::shared_ptr<roboplan_backend::IComponentProcess> started;
  auto result = core::Result<void>::Ok();
  try {
    started = bridge_.start_process(bridge_.command);
  } catch (const std::exception &error) {
    // The spawn's own text (OS, C19), bounded.
    auto failed = core::MakeError("component_process_start_failed");
    core::SetExternalText(failed, error.what());
    result = core::Result<void>::Err(std::move(failed));
  }
  const std::lock_guard lock(bridge_mutex_);
  bridge_start_failed_ = !started;
  bridge_process_ = std::move(started);
  bridge_fault_.reset();  // a new bridge's failure has its own onset
  return result;
}

core::Result<void> OccupancyMapAdapter::RetireProcess() { return StopBridge(); }

core::ComponentState OccupancyMapAdapter::State(const std::int64_t now_ns) const {
  auto status = monitor_->Status();
  auto fault = owner_fault_.Get(status);
  const bool bridge_faults = settings_.viewer_failure == ViewerFailure::kComponentFault;
  core::ExternalText tail;
  const auto sample = BridgeState(bridge_faults ? &tail : nullptr);
  const auto bridge = sample.status;
  if (!fault && bridge_faults) {
    // Latched at its first observation (one onset per failure, as the
    // owner's): the same fault until the status changes or a new bridge
    // starts. Only a fault sample of the installed process that matches
    // its current stop-failure flag writes the latch; any other sample (a
    // process Recover replaced meanwhile, an exit sampled before the stop
    // failed, a late Running) answers for itself and leaves the latch as it
    // is (a non-fault sample answers no fault).
    const bool faulted =
        bridge == ViewerBridgeStatus::kExited || bridge == ViewerBridgeStatus::kStopFailed;
    const std::lock_guard lock(bridge_mutex_);
    if (faulted && sample.process == bridge_process_ &&
        (bridge == ViewerBridgeStatus::kStopFailed) == bridge_stop_failed_) {
      if (!bridge_fault_ || bridge_fault_status_ != bridge) {
        bridge_fault_ = ViewerBridgeFault(bridge, std::move(tail), now_ns);
        bridge_fault_status_ = bridge;
      }
      fault = bridge_fault_;
    } else if (faulted) {
      fault = ViewerBridgeFault(bridge, std::move(tail), now_ns);
    }
  }
  return OccupancyMapState(settings_, prepared_.load(std::memory_order_acquire), status,
                           viewer_ ? std::optional(viewer_->Status()) : std::nullopt, bridge,
                           std::move(fault), now_ns);
}

std::optional<std::int64_t> OccupancyMapAdapter::NextStateChangeAt(
    const std::int64_t now_ns) const {
  // OD-499 (57) F11: the earliest fresh camera stream turns stale one
  // nanosecond after its budget.
  if (!prepared_.load(std::memory_order_acquire)) return std::nullopt;
  const auto status = monitor_->Status();
  if (!status.integrating) return std::nullopt;
  const auto budget = static_cast<std::int64_t>(settings_.stream_budget_s * 1e9);
  std::optional<std::int64_t> next;
  for (const auto &camera : status.cameras)
    if (camera.last_received_ns && now_ns - *camera.last_received_ns <= budget) {
      const auto at = *camera.last_received_ns + budget + 1;
      if (!next || at < *next) next = at;
    }
  return next;
}

roboplan_backend::OccupancyMapView OccupancyMapAdapter::Read() const noexcept {
  return monitor_->Read();
}

std::uint64_t OccupancyMapAdapter::Incarnation() const noexcept {
  return monitor_->Incarnation();
}

occupancy_map::SnapshotPin OccupancyMapAdapter::Empty() const noexcept {
  return monitor_->Empty();
}

roboplan_backend::CheckedOccupancyMask OccupancyMapAdapter::CheckMask(
    std::shared_ptr<const roboplan_backend::OccupancyMask> mask) const {
  return OccupancyMonitor::CheckMask(std::move(mask));
}

roboplan_backend::OccupancyMaskRefusal OccupancyMapAdapter::SetMask(
    const std::uint64_t incarnation, roboplan_backend::CheckedOccupancyMask mask) {
  return monitor_->SetMask(incarnation, std::move(mask));
}

void OccupancyMapAdapter::SetMaskRequest(std::function<void()> request) {
  monitor_->SetMaskRequest(std::move(request));
}

std::uint64_t OccupancyMapAdapter::Clear() { return monitor_->RequestClear(); }

std::uint64_t OccupancyMapAdapter::AppliedClear() const { return monitor_->AppliedClear(); }

void OccupancyMapAdapter::Install() {
  // In memory only, no syscall (the host holds its publication locks): the
  // monitor leaves every release to its owner, AfterCommit wakes it; the
  // viewer flag is one store.
  monitor_->ResetForLoad();
  if (viewer_) viewer_->Install();
}

void OccupancyMapAdapter::AfterCommit() noexcept { monitor_->WakeOwner(); }

void OccupancyMapAdapter::Retire() {
  // One atomic store; called before the successor's Install.
  if (viewer_) viewer_->Retire();
}

core::ActionResult OccupancyMapAdapter::Run(const core::ComponentAction action, std::stop_token) {
  core::ActionResult result;
  result.action = action;
  result.outcome = core::ActionOutcome::kSucceeded;
  switch (action) {
    case core::ComponentAction::kPrepare:
    case core::ComponentAction::kRecover: {
      // The map is kept (OD-649 (3): emptied by Clear and Load), except
      // that Recover of a failed owner starts a new one with an empty map
      // (D8); the old subscriptions' queued images go with them.
      // Integration off first: a failed enabled owner left it on, and the
      // new owner must not integrate an old subscription's image before
      // Recover has resubscribed (Enable turns it on again).
      monitor_->SetIntegrating(false);
      if (action == core::ComponentAction::kRecover)
        static_cast<void>(monitor_->RestartFailedOwner());
      link_->Subscribe(monitor_->inbox());
      // The viewer's bridge (D6): under `report_only` a refused start or an
      // exit is a detail, never this action's failure or a fault.
      auto bridge = StartBridge();
      if (!bridge.ok() && settings_.viewer_failure == ViewerFailure::kComponentFault) {
        prepared_.store(false, std::memory_order_release);
        auto &error = bridge.error();
        result.outcome = core::ActionOutcome::kFailed;
        result.error = core::ActionError{
            error.code, error.reason, std::nullopt,
            error.external_text ? std::optional(*error.external_text) : std::nullopt, {}};
        break;
      }
      prepared_.store(true, std::memory_order_release);
      break;
    }
    case core::ComponentAction::kEnable:
      if (!prepared_.load(std::memory_order_acquire)) {
        result.outcome = core::ActionOutcome::kFailed;
        result.error = core::ActionError{"component_not_prepared", std::nullopt, std::nullopt,
                                         std::nullopt, {}};
        break;
      }
      monitor_->SetIntegrating(true);
      break;
    case core::ComponentAction::kDisable:
      monitor_->SetIntegrating(false);
      break;
    default:
      result.outcome = core::ActionOutcome::kFailed;
      result.error = core::ActionError{"component_action_unsupported", std::nullopt, std::nullopt,
                                       std::nullopt, {}};
      break;
  }
  return result;
}

std::vector<core::Capability> OccupancyMapAdapter::capabilities() const { return {}; }

}  // namespace manyforge::occupancy_monitor
