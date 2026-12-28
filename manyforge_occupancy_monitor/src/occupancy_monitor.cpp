#include <manyforge_occupancy_monitor/occupancy_monitor.hpp>

#include <linux/futex.h>
#include <octomap/OcTree.h>
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <utility>

namespace manyforge::occupancy_monitor {
namespace {

constexpr std::array<std::string_view, kFrameDropCount> kDropNames{
    "replaced",          "cleared",          "superseded",     "pose_not_calibrated",
    "invalid_stamp",     "no_camera_info",   "camera_info_mismatch", "invalid_image",
    "device_copy_failed", "frame_mismatch",  "pose_unavailable", "camera_moving",
    "mask_unavailable",  "map_refused"};

/// An image stamped further ahead of the stamp clock is from another domain.
constexpr std::int64_t kMaxStampLeadNs = 1'000'000'000;
/// Older than the host's transform buffer keeps (tf2 cache 10 s).
constexpr std::int64_t kMaxStampAgeNs = 10'000'000'000;
/// The motion gate's window: the camera pose this long before the stamp.
constexpr std::int64_t kMotionWindowNs = 50'000'000;
/// How soon an image whose camera pose's transforms are still to come is
/// looked at again (a fraction of a /tf period).
constexpr std::int64_t kTransformRetryNs = 5'000'000;
/// The longest expiry wait while the stamp clock stands still.
constexpr std::int64_t kMaxIdleExpiryWaitNs = 1'000'000'000;
/// A drop reason is reported again after this.
constexpr std::int64_t kReportIntervalNs = 10'000'000'000;

/// Queued images taken out under a lock and destroyed after it (fixed
/// storage: nothing grows under the lock).
using QueuedFrames = std::array<std::optional<DepthFrame>, kMaxOccupancyCameras>;

std::string_view ErrorName(const occupancy_map::Error error) {
  switch (error) {
    case occupancy_map::Error::kNone: return "none";
    case occupancy_map::Error::kInvalidConfiguration: return "invalid_configuration";
    case occupancy_map::Error::kInvalidInput: return "invalid_input";
    case occupancy_map::Error::kCapacityExceeded: return "capacity_exceeded";
    case occupancy_map::Error::kInvalidSnapshot: return "invalid_snapshot";
  }
  return "unknown";
}

std::int64_t Nanoseconds(const double seconds) {
  return static_cast<std::int64_t>(std::llround(seconds * 1e9));
}

void Earliest(std::optional<std::int64_t> &deadline, const std::int64_t candidate) {
  if (!deadline || candidate < *deadline) deadline = candidate;
}

/// The rotation angle between two orientations (radians, 0..pi).
double AngleBetween(const core::QuaternionDTO &a, const core::QuaternionDTO &b) {
  const double dot = std::abs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
  return 2.0 * std::acos(std::min(1.0, dot));
}

double Distance(const core::Vector3DTO &a, const core::Vector3DTO &b) {
  return std::hypot(a.x_m - b.x_m, a.y_m - b.y_m, a.z_m - b.z_m);
}

}  // namespace

std::string_view FrameDropName(const FrameDrop reason) noexcept {
  return kDropNames[static_cast<std::size_t>(reason)];
}

occupancy_map::Config MapConfig(const OccupancyMapSettings &settings, const std::size_t readers) {
  occupancy_map::Config config;
  config.frame = settings.frame;
  config.resolution_m = settings.resolution_m;
  config.min_m = settings.min_m;
  config.max_m = settings.max_m;
  config.max_nodes = settings.max_nodes;
  config.max_snapshots = 2 + readers;
  config.publish_period_ns = Nanoseconds(settings.publish_period_s);
  config.expire_after_ns = settings.retention_s ? Nanoseconds(*settings.retention_s) : 0;
  config.capacity_policy = settings.evict_oldest_at_capacity
                               ? occupancy_map::CapacityPolicy::kEvictOldest
                               : occupancy_map::CapacityPolicy::kRefuse;
  config.prob_hit = settings.prob_hit;
  config.prob_miss = settings.prob_miss;
  config.clamp_min = settings.clamp_min;
  config.clamp_max = settings.clamp_max;
  config.occupancy_threshold = settings.occupancy_threshold;
  config.clear_robot_volume = settings.clear_robot_volume;
  return config;
}

std::size_t ViewerMaxVoxels(const OccupancyMapSettings &settings) {
  const auto capacity = occupancy_map::CapacityOf(MapConfig(settings, 0));
  return capacity ? std::min(capacity->voxels, kViewerTransportMaxPoints) : 0;
}

// --- OwnerWake -----------------------------------------------------------

void OwnerWake::Notify() noexcept {
  sequence_.fetch_add(1, std::memory_order_seq_cst);
  // Only while the owner sleeps (or is about to: it re-checks the word in
  // the kernel), one futex wake; otherwise nothing but the add.
  if (sleeping_.load(std::memory_order_seq_cst))
    static_cast<void>(::syscall(SYS_futex, reinterpret_cast<std::uint32_t *>(&sequence_),
                                FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0));
}

namespace {

timespec Monotonic(const std::int64_t ns) noexcept {
  timespec at{};
  at.tv_sec = static_cast<time_t>(ns / 1'000'000'000);
  at.tv_nsec = static_cast<long>(ns % 1'000'000'000);
  return at;
}

}  // namespace

int OwnerWake::Wait(const std::uint32_t armed,
                    const std::optional<std::int64_t> deadline_ns) noexcept {
  sleeping_.store(true, std::memory_order_seq_cst);
  const timespec at = deadline_ns ? Monotonic(*deadline_ns) : timespec{};
  int failure = 0;
  // Absolute CLOCK_MONOTONIC deadline (FUTEX_WAIT_BITSET); returns at once
  // when the word moved since Arm (EAGAIN) and retries a signal (EINTR).
  while (sequence_.load(std::memory_order_seq_cst) == armed) {
    const auto result = ::syscall(SYS_futex, reinterpret_cast<std::uint32_t *>(&sequence_),
                                  FUTEX_WAIT_BITSET_PRIVATE, armed,
                                  deadline_ns ? &at : nullptr, nullptr, FUTEX_BITSET_MATCH_ANY);
    if (result == 0) continue;
    const int error = errno;
    if (error == EINTR || error == EAGAIN) continue;
    if (error == ETIMEDOUT) break;
    // Anything else is a defect (a bad address or deadline): returned at
    // once, never retried (no spin); the owner ends on it.
    failure = error;
    break;
  }
  sleeping_.store(false, std::memory_order_seq_cst);
  return failure;
}

// --- OccupancyInbox -------------------------------------------------------

OccupancyInbox::OccupancyInbox(const std::size_t cameras, std::shared_ptr<OwnerWake> wake)
    : wake_(std::move(wake)), slots_(cameras), counters_(cameras) {}

std::uint64_t OccupancyInbox::ReserveBinding() noexcept {
  return next_binding_.fetch_add(1, std::memory_order_relaxed) + 1;
}

void OccupancyInbox::ActivateBinding(const std::uint64_t binding) {
  // Released after the lock, from fixed storage: a rebind's Commit
  // allocates nothing.
  std::array<Slot, kMaxOccupancyCameras> retired;
  const std::lock_guard lock(mutex_);
  binding_ = binding;
  for (std::size_t camera = 0; camera != slots_.size(); ++camera) {
    std::swap(retired[camera], slots_[camera]);
    // The new binding is stale until its own first image.
    counters_[camera].last_received_ns.reset();
  }
  // An image of the old binding the owner already took is dropped before
  // its Insert (the owner checks the binding again there).
}

OccupancyInbox::Offered OccupancyInbox::OfferDepth(const std::uint64_t binding,
                                                   const std::size_t camera, DepthFrame frame) {
  std::optional<DepthFrame> replaced;  // destroyed after the lock is released
  Offered offered;
  {
    const std::lock_guard lock(mutex_);
    auto &counters = counters_.at(camera);
    if (binding != binding_ || binding == 0) {
      // A callback of a retired subscription, past its gate: no freshness.
      ++counters.dropped[static_cast<std::size_t>(FrameDrop::kSuperseded)];
      return {};
    }
    offered = {true, counters.last_received_ns};
    ++counters.received;
    counters.last_received_ns = frame.received_ns;
    if (!integrating_) return offered;  // the map is off: not a drop
    auto &slot = slots_[camera].frame;
    if (slot) {
      // One awaiting its transforms still has no camera pose: that is why
      // it was not integrated.
      ++counters.dropped[static_cast<std::size_t>(slot->awaited ? FrameDrop::kPoseUnavailable
                                                                : FrameDrop::kReplaced)];
      replaced = std::move(slot);
    }
    frame.binding = binding;
    slot = std::move(frame);
  }
  wake_->Notify();  // after the lock: no syscall inside it
  return offered;
}

void OccupancyInbox::OfferCameraInfo(const std::uint64_t binding, const std::size_t camera,
                                     CameraInfoFrame info) {
  const std::lock_guard lock(mutex_);
  if (binding != binding_ || binding == 0) return;
  slots_.at(camera).info = std::move(info);
}

// --- OccupancyMonitor -----------------------------------------------------

std::variant<std::unique_ptr<OccupancyMonitor>, occupancy_map::Error> OccupancyMonitor::Create(
    OccupancyMapSettings settings, MonitorPorts ports, const std::size_t readers) {
  if (!ports.stamp_now_ns || !ports.steady_now_ns || settings.cameras.empty() ||
      settings.cameras.size() > kMaxOccupancyCameras)
    return occupancy_map::Error::kInvalidConfiguration;
  // The core's release notification owns the wake word: it may run after
  // the monitor is gone (a reader outliving the map).
  auto wake = std::make_shared<OwnerWake>();
  auto config = MapConfig(settings, readers);
  config.on_release = [wake] { wake->NotifyRelease(); };
  auto created = occupancy_map::Map::Create(std::move(config));
  if (auto *error = std::get_if<occupancy_map::Error>(&created)) return *error;
  return std::unique_ptr<OccupancyMonitor>(new OccupancyMonitor(
      std::move(settings), std::move(ports),
      std::move(std::get<std::unique_ptr<occupancy_map::Map>>(created)), std::move(wake)));
}

OccupancyMonitor::OccupancyMonitor(OccupancyMapSettings settings, MonitorPorts ports,
                                   std::unique_ptr<occupancy_map::Map> map,
                                   std::shared_ptr<OwnerWake> wake)
    : settings_(std::move(settings)),
      ports_(std::move(ports)),
      wake_(std::move(wake)),
      map_(std::move(map)),
      inbox_(std::make_shared<OccupancyInbox>(settings_.cameras.size(), wake_)) {
  updaters_.reserve(settings_.cameras.size());
  for (const auto &camera : settings_.cameras) {
    occupancy_map::SensorConfig sensor;
    sensor.max_range_m = camera.max_range_m;
    sensor.padding_m = camera.padding_m;
    sensor.scale = camera.scale;
    // 2-D decimation happens in image space (Deproject); the core's 1-D
    // stride stays at 1.
    updaters_.emplace_back(*map_, sensor);
  }
  next_admission_.assign(settings_.cameras.size(), 0);
  reported_.resize(settings_.cameras.size());
  revision_.store(map_->CurrentRevision(), std::memory_order_release);
  // Nothing before the map existed is integrated.
  cleared_stamp_ns_ = ports_.stamp_now_ns();
  last_publication_stamp_ = cleared_stamp_ns_;
}

OccupancyMonitor::~OccupancyMonitor() { Stop(); }

void UseBackgroundScheduling() noexcept {
  // Never on an RT class or priority, whatever the starting thread had;
  // nice so the RT and command threads win any contention.
  sched_param ordinary{};
  static_cast<void>(pthread_setschedparam(pthread_self(), SCHED_OTHER, &ordinary));
  static_cast<void>(setpriority(PRIO_PROCESS, static_cast<id_t>(::syscall(SYS_gettid)), 10));
}

void OccupancyMonitor::Start() {
  if (thread_.joinable()) return;
  thread_ = std::jthread([this](const std::stop_token stop) {
    UseBackgroundScheduling();
    cpu_set_t cpus;
    CPU_ZERO(&cpus);
    if (sched_getaffinity(0, sizeof(cpus), &cpus) == 0)
      allowed_cpus_.store(static_cast<std::uint32_t>(CPU_COUNT(&cpus)), std::memory_order_relaxed);
    auto &inbox = *inbox_;
    while (!stop.stop_requested()) {
      // Armed before Step checks anything (images, commands, capacity): an
      // event after the check moves the word and the wait returns at once.
      const auto armed = wake_->Arm();
      const auto deadline = Step();
      {
        const std::lock_guard lock(inbox.mutex_);
        if (inbox.stop_) break;
      }
      std::optional<std::int64_t> monotonic;
      if (deadline) {
        // Absolute: a wake that brings nothing does not push the event back.
        const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now().time_since_epoch())
                             .count();
        monotonic = now + std::max<std::int64_t>(0, *deadline - ports_.steady_now_ns());
      }
      // An unexpected wait failure ends this owner (DX-4830 (5)): the
      // adapter reports a typed fault (OccupancyMapState) until Recover
      // starts a new one (RestartFailedOwner, OD-649 D8).
      if (const int error = wake_->Wait(armed, monotonic); error != 0) {
        // The onset, once, on the component clock (the adapter's fault
        // keeps it on every State).
        wake_failed_at_ns_.store(ports_.component_now_ns ? ports_.component_now_ns()
                                                         : ports_.steady_now_ns(),
                                 std::memory_order_relaxed);
        wake_error_.store(error, std::memory_order_release);
        if (ports_.state_changed) ports_.state_changed();
        break;
      }
    }
    // Whatever commands left (masks, images, refusal reports) is released
    // and reported here, on the owner, before it ends.
    TakeOwnerWork();
  });
}

void OccupancyMonitor::Stop() {
  if (!thread_.joinable()) return;
  {
    const std::lock_guard lock(inbox_->mutex_);
    inbox_->stop_ = true;
    inbox_->commands_.store(true, std::memory_order_release);
  }
  thread_.request_stop();
  wake_->Notify();
  thread_.join();
}

bool OccupancyMonitor::RestartFailedOwner() {
  if (wake_error_.load(std::memory_order_acquire) == 0) return false;
  // The failed owner has left its loop: the join waits only for its last
  // releases (TakeOwnerWork).
  if (thread_.joinable()) thread_.join();
  {
    const std::lock_guard lock(inbox_->mutex_);
    ++inbox_->requested_clear_;
    // Fail closed until a mask of this incarnation at or above the floor is
    // set (its masks were not sent while no owner ran); the world's latest
    // is asked for again, with the usual builder lag.
    if (inbox_->mask_) inbox_->released_.push_back(std::move(inbox_->mask_));
    inbox_->mask_.reset();
    ++inbox_->mask_generation_;
    inbox_->mask_reissue_ = true;
    inbox_->commands_.store(true, std::memory_order_release);
  }
  wake_failed_at_ns_.store(0, std::memory_order_relaxed);
  wake_error_.store(0, std::memory_order_release);
  // After the error is cleared: a Status that sees the new count never
  // sees the old error with it (one fault per failure, OwnerFaultLatch).
  owner_restarts_.fetch_add(1, std::memory_order_release);
  Start();
  return true;
}

roboplan_backend::OccupancyMapView OccupancyMonitor::Read() const noexcept {
  const auto state = read_state_.load(std::memory_order_acquire);
  if ((state & 1U) != 0U) return {state >> 1U, map_->Empty()};
  auto snapshot = map_->Read();
  const auto after = read_state_.load(std::memory_order_acquire);
  if (after == state) return {state >> 1U, std::move(snapshot)};
  // A Load was installed (or its emptied revision published) meanwhile:
  // the empty map of the newer incarnation is a valid answer (no second
  // core Read, whatever the Load rate). The pin of `snapshot` is dropped
  // here: one atomic RMW, at most the core's release notification.
  return {after >> 1U, map_->Empty()};
}

roboplan_backend::CheckedOccupancyMask OccupancyMonitor::CheckMask(
    std::shared_ptr<const roboplan_backend::OccupancyMask> mask) {
  // The full scan, on the caller's thread, outside every lock; SetMask
  // takes this very object and its result (no cache, no rescan).
  const auto refusal = mask ? occupancy_monitor::CheckMask(*mask)
                            : roboplan_backend::OccupancyMaskRefusal::kInvalidGeometry;
  return {std::move(mask), refusal};
}

roboplan_backend::OccupancyMaskRefusal OccupancyMonitor::SetMask(
    const std::uint64_t incarnation, roboplan_backend::CheckedOccupancyMask checked) {
  using roboplan_backend::OccupancyMaskRefusal;
  // No revision: nothing to order, changes nothing (the documented
  // exception: the mask in force stays).
  if (!checked.mask) return OccupancyMaskRefusal::kInvalidGeometry;
  const auto revision = checked.mask->world_revision;
  // Constant time under the inbox lock, no syscall (the caller may hold
  // its publication locks): every mask this displaces or refuses, a stale
  // one included, and the refusal report go to the owner, which the caller
  // wakes after its locks (WakeOwner, IOccupancyMapControl::AfterCommit).
  const std::lock_guard lock(inbox_->mutex_);
  // Ordering first, whatever the mask's validity.
  if (incarnation != inbox_->requested_incarnation_ ||
      (inbox_->mask_floor_ && revision < *inbox_->mask_floor_)) {
    ++inbox_->mask_refusals_;
    inbox_->last_mask_refusal_ = OccupancyMaskRefusal::kStale;
    // Nothing changes and nothing is reported; the caller's mask may be the
    // last owner of its bodies: released by the owner too.
    inbox_->released_.push_back(std::move(checked.mask));
    return OccupancyMaskRefusal::kStale;
  }
  inbox_->mask_floor_ = revision;  // never lowered by a refusal
  ++inbox_->mask_generation_;
  const auto refusal = checked.refusal;
  if (inbox_->mask_) inbox_->released_.push_back(std::move(inbox_->mask_));
  inbox_->mask_.reset();
  if (refusal == OccupancyMaskRefusal::kNone) {
    inbox_->mask_ = std::move(checked.mask);
  } else {
    // Fail closed: the world changed to one whose mask is invalid.
    ++inbox_->mask_refusals_;
    inbox_->last_mask_refusal_ = refusal;
    inbox_->refusals_.emplace_back(refusal, revision);
    inbox_->released_.push_back(std::move(checked.mask));
  }
  inbox_->commands_.store(true, std::memory_order_release);
  return refusal;
}

void OccupancyMonitor::SetMaskRequest(std::function<void()> request) {
  auto shared = request ? std::make_shared<const std::function<void()>>(std::move(request))
                        : nullptr;
  const std::lock_guard lock(inbox_->mutex_);
  std::swap(shared, inbox_->mask_request_);
  // The old request is released here, after the lock (configuration time).
}

void OccupancyMonitor::SetIntegrating(const bool integrating) {
  const auto since = ports_.stamp_now_ns();
  QueuedFrames dropped;  // destroyed after the lock
  {
    const std::lock_guard lock(inbox_->mutex_);
    if (integrating && !inbox_->integrating_) inbox_->integrating_since_ns_ = since;
    inbox_->integrating_ = integrating;
    if (!integrating)
      for (std::size_t camera = 0; camera != inbox_->slots_.size(); ++camera)
        std::swap(dropped[camera], inbox_->slots_[camera].frame);
    inbox_->commands_.store(true, std::memory_order_release);
  }
  wake_->Notify();
}

std::uint64_t OccupancyMonitor::RequestClear() {
  std::uint64_t sequence;
  {
    const std::lock_guard lock(inbox_->mutex_);
    sequence = ++inbox_->requested_clear_;
    inbox_->commands_.store(true, std::memory_order_release);
  }
  wake_->Notify();
  return sequence;
}

std::uint64_t OccupancyMonitor::AppliedClear() const {
  const std::lock_guard lock(inbox_->mutex_);
  return inbox_->applied_clear_;
}

void OccupancyMonitor::ResetForLoad() {
  // Called under the host's publication locks: in memory only, no syscall.
  // The old mask and the queued images (their payloads) are released by
  // the owner on its next pass, never here; the host wakes the owner after
  // its locks (WakeOwner).
  const std::lock_guard lock(inbox_->mutex_);
  // Readers see the empty map with the new incarnation from here on,
  // without waiting for the owner.
  const auto incarnation = ++inbox_->requested_incarnation_;
  read_state_.store(incarnation << 1U | 1U, std::memory_order_release);
  if (inbox_->mask_) inbox_->released_.push_back(std::move(inbox_->mask_));
  inbox_->mask_.reset();  // the new world's mask must be set
  inbox_->mask_floor_.reset();  // a new incarnation orders its own worlds
  ++inbox_->mask_generation_;
  std::shared_ptr<QueuedFrames> dropped;
  for (std::size_t camera = 0; camera != inbox_->slots_.size(); ++camera) {
    if (!inbox_->slots_[camera].frame) continue;
    if (!dropped) dropped = std::make_shared<QueuedFrames>();
    std::swap((*dropped)[camera], inbox_->slots_[camera].frame);
  }
  if (dropped) inbox_->released_.push_back(std::move(dropped));
  inbox_->commands_.store(true, std::memory_order_release);
}

void OccupancyMonitor::TakeOwnerWork() {
  std::vector<std::shared_ptr<const void>> released;
  std::vector<std::pair<roboplan_backend::OccupancyMaskRefusal, std::uint64_t>> refusals;
  {
    const std::lock_guard lock(inbox_->mutex_);
    if (inbox_->released_.empty() && inbox_->refusals_.empty()) return;
    released.swap(inbox_->released_);
    refusals.swap(inbox_->refusals_);
  }
  released.clear();  // the final releases, on the owner, outside every lock
  if (!ports_.mask_refused) return;
  for (const auto &[refusal, revision] : refusals) ports_.mask_refused(refusal, revision);
}

MonitorStatus OccupancyMonitor::Status() const {
  MonitorStatus status;
  {
    const std::lock_guard lock(inbox_->mutex_);
    status.integrating = inbox_->integrating_;
    status.masked = inbox_->mask_ != nullptr;
    status.mask_world_revision = inbox_->mask_ ? inbox_->mask_->world_revision : 0;
    status.mask_refusals = inbox_->mask_refusals_;
    status.last_mask_refusal = inbox_->last_mask_refusal_;
    status.incarnation = inbox_->requested_incarnation_;
    status.clear_requested = inbox_->requested_clear_;
    status.clear_applied = inbox_->applied_clear_;
    status.clear_refusals = clear_refusals_;
    status.publications = publications_;
    status.publish_refusals = publish_refusals_;
    status.last_publish_error = last_publish_error_;
    status.last_commit_ns = last_commit_ns_;
    status.max_commit_ns = max_commit_ns_;
    status.last_exposure_age_ns = last_exposure_age_ns_;
    status.max_exposure_age_ns = max_exposure_age_ns_;
    status.cameras = inbox_->counters_;
  }
  // The owner's published revision: no pin (whose release would wake an
  // owner waiting for capacity).
  status.revision = revision_.load(std::memory_order_acquire);
  status.read_retries = map_->ReadRetries();
  // The count first (RestartFailedOwner clears the error before it counts).
  status.owner_restarts = owner_restarts_.load(std::memory_order_acquire);
  status.wake_error = wake_error_.load(std::memory_order_acquire);
  status.wake_failed_at_ns = wake_failed_at_ns_.load(std::memory_order_relaxed);
  status.expired_nodes = map_->ExpiredNodes();
  status.evicted_nodes = map_->EvictedNodes();
  status.allowed_cpus = allowed_cpus_.load(std::memory_order_relaxed);
  return status;
}

void OccupancyMonitor::Fold(CameraCounters &counters, const Attempts &attempts) {
  counters.pose_attempts += attempts.pose;
  counters.pose_misses += attempts.pose_miss;
  counters.motion_attempts += attempts.motion;
  counters.motion_misses += attempts.motion_miss;
  counters.mask_attempts += attempts.mask;
  counters.mask_misses += attempts.mask_miss;
}

void OccupancyMonitor::Drop(const std::size_t camera, const FrameDrop reason,
                            const std::string &detail) {
  bool changed;
  {
    const std::lock_guard lock(inbox_->mutex_);
    auto &counters = inbox_->counters_[camera];
    ++counters.dropped[static_cast<std::size_t>(reason)];
    Fold(counters, attempts_);
    changed = counters.last_drop != reason;
    counters.last_drop = reason;
  }
  if (!changed || !ports_.drop_reason_changed) return;
  // Logged when the reason changes, each reason at most once per 10 s per
  // camera (alternating reasons stay bounded).
  const auto now = ports_.steady_now_ns();
  auto &reported = reported_[camera][static_cast<std::size_t>(reason)];
  if (reported && now - *reported < kReportIntervalNs) return;
  reported = now;
  ports_.drop_reason_changed(camera, reason, detail);
}

bool OccupancyMonitor::ApplyClear() {
  // Until nothing is pending: a Load installed while an older Clear ran
  // gets its own Clear before any image of it is integrated.
  for (;;) {
    std::uint64_t clear;
    std::uint64_t incarnation;
    {
      const std::lock_guard lock(inbox_->mutex_);
      clear = inbox_->requested_clear_;
      incarnation = inbox_->requested_incarnation_;
      if (clear == inbox_->applied_clear_ && incarnation == inbox_->applied_incarnation_)
        return true;
    }
    // The stamp after the capture: the clock of the captured incarnation
    // or a newer one (whose own pass follows).
    const auto stamp_now = ports_.stamp_now_ns();
    // Armed before the core is asked: a pin released after its refusal
    // (and before the owner sleeps) still bumps the word the owner armed on.
    wake_->SetCapacityWait(true);
    if (const auto error = map_->Clear(stamp_now); error != occupancy_map::Error::kNone) {
      // A full snapshot pool (readers pin every retired revision): applied
      // on the next pin release (or command, Stop); no timer. Nothing is
      // integrated or published meanwhile, so the old pending input is
      // never flushed. Nothing of the inbox changes: the next pass
      // captures the newest request (a newer Load keeps its empty Read
      // until its own Clear).
      const std::lock_guard lock(inbox_->mutex_);
      ++clear_refusals_;
      return false;
    }
    cleared_stamp_ns_ = stamp_now;
    revision_.store(map_->CurrentRevision(), std::memory_order_release);
    unpublished_since_stamp_.reset();
    publish_blocked_ = false;
    wake_->SetCapacityWait(false);
    expiry_wait_stamp_.reset();
    // The core's cadence restarts: the next image publishes at once.
    last_publication_stamp_ = stamp_now;
    QueuedFrames queued;  // destroyed after the lock
    std::shared_ptr<const roboplan_backend::OccupancyMask> dropped_mask;  // after the lock
    std::uint64_t dropped_revision = 0;
    std::shared_ptr<const std::function<void()>> request;
    {
      const std::lock_guard lock(inbox_->mutex_);
      inbox_->applied_clear_ = clear;
      inbox_->applied_incarnation_ = incarnation;
      ++publications_;
      // The world effects belong to the captured incarnation only: a Load
      // installed meanwhile (its own mask, integration start and queued
      // images, perhaps another clock) is left to its own Clear.
      if (inbox_->requested_incarnation_ == incarnation) {
        // A new stamp epoch (the clock may have run back): integration that
        // is on restarts at the Clear's stamp, and a mask valid only from a
        // time beyond the new clock's reach belongs to the old domain:
        // dropped (a stale refusal), never silently re-dated; the world
        // owner is asked to issue it again for the current clock.
        if (inbox_->integrating_) inbox_->integrating_since_ns_ = stamp_now;
        if (inbox_->mask_ && inbox_->mask_->valid_from_ns > stamp_now + kMaxStampLeadNs) {
          dropped_revision = inbox_->mask_->world_revision;
          dropped_mask = std::move(inbox_->mask_);
          inbox_->mask_.reset();
          ++inbox_->mask_generation_;
          ++inbox_->mask_refusals_;
          inbox_->last_mask_refusal_ = roboplan_backend::OccupancyMaskRefusal::kStale;
          request = inbox_->mask_request_;
        }
        // A restarted owner's map is empty now: the committed world's mask
        // is asked for again (RestartFailedOwner).
        if (std::exchange(inbox_->mask_reissue_, false)) request = inbox_->mask_request_;
        // The emptied map is published: Read serves it.
        read_state_.store(incarnation << 1U, std::memory_order_release);
        for (std::size_t camera = 0; camera != inbox_->slots_.size(); ++camera)
          std::swap(queued[camera], inbox_->slots_[camera].frame);
      }
    }
    attempts_ = {};
    for (std::size_t camera = 0; camera != settings_.cameras.size(); ++camera)
      if (queued[camera]) Drop(camera, FrameDrop::kCleared);
    if (dropped_mask && ports_.mask_refused)
      ports_.mask_refused(roboplan_backend::OccupancyMaskRefusal::kStale, dropped_revision);
    if (request && *request) (*request)();
    if (ports_.state_changed) ports_.state_changed();
  }
}

bool OccupancyMonitor::ApplySceneMask() {
  if (!settings_.mask_scene_objects) return true;
  std::shared_ptr<const roboplan_backend::OccupancyMask> mask;
  std::uint64_t generation;
  {
    const std::lock_guard lock(inbox_->mutex_);
    generation = inbox_->mask_generation_;
    if (!inbox_->integrating_ || !inbox_->mask_ || generation == applied_mask_generation_ ||
        inbox_->requested_clear_ != inbox_->applied_clear_ ||
        inbox_->requested_incarnation_ != inbox_->applied_incarnation_)
      return true;
    mask = inbox_->mask_;
  }
  const auto started = ports_.steady_now_ns();
  FixedSceneBodies(*mask, settings_.frame, bodies_);
  const auto before = CurrentRevision();
  wake_->SetCapacityWait(true);
  const auto result = map_->ClearScene(bodies_);
  if (!result) return false;  // A pin release or superseding command wakes the owner.
  applied_mask_generation_ = generation;
  if (CurrentRevision() != before) {
    Published(started, ports_.stamp_now_ns());
    unpublished_since_stamp_.reset();
    publish_blocked_ = false;
  }
  wake_->SetCapacityWait(publish_blocked_);
  if (*result != occupancy_map::Error::kNone) {
    const std::lock_guard lock(inbox_->mutex_);
    ++publish_refusals_;
    last_publish_error_ = std::string(ErrorName(*result));
  }
  return true;
}

std::optional<std::int64_t> OccupancyMonitor::Step() {
  inbox_->commands_.store(false, std::memory_order_release);
  // What commands left for the owner: final releases and refusal reports.
  TakeOwnerWork();
  // A refused Clear waits for a pin release (or a command): no deadline.
  if (!ApplyClear() || !ApplySceneMask()) return std::nullopt;

  // Fair service: rotating first camera, the newest image taken just before
  // servicing, commands checked between images.
  std::optional<std::int64_t> deadline;
  const auto cameras = settings_.cameras.size();
  for (std::size_t step = 0; step != cameras; ++step) {
    if (inbox_->commands_.load(std::memory_order_acquire)) {
      Earliest(deadline, ports_.steady_now_ns());  // take the command at once
      break;
    }
    const auto camera = (rotation_ + step) % cameras;
    std::optional<DepthFrame> frame;
    Admission admission;
    const auto now = ports_.steady_now_ns();
    {
      const std::lock_guard lock(inbox_->mutex_);
      auto &slot = inbox_->slots_[camera];
      if (!slot.frame) continue;
      if (now < next_admission_[camera]) {
        Earliest(deadline, next_admission_[camera]);
        continue;
      }
      frame = std::move(slot.frame);
      slot.frame.reset();
      admission.info = slot.info;
      admission.mask = inbox_->mask_;
      admission.mask_generation = inbox_->mask_generation_;
      admission.incarnation = inbox_->requested_incarnation_;
      admission.integrating_since = inbox_->integrating_since_ns_;
    }
    const auto admitted_before = next_admission_[camera];
    next_admission_[camera] =
        now + Nanoseconds(1.0 / settings_.cameras[camera].max_rate_hz);
    admission.stamp_now = ports_.stamp_now_ns();
    attempts_ = {};
    Integrate(camera, *frame, admission);
    if (attempts_.awaiting) {
      // Its camera pose's transforms are still to come: back to its slot,
      // looked at again shortly, unless a newer image or a Clear, Load or
      // rebind came meanwhile.
      frame->awaited = true;
      bool kept = false;
      {
        const std::lock_guard lock(inbox_->mutex_);
        auto &slot = inbox_->slots_[camera];
        if (!slot.frame && inbox_->integrating_ && inbox_->binding_ == frame->binding &&
            inbox_->requested_incarnation_ == admission.incarnation) {
          slot.frame = std::move(frame);
          kept = true;
        }
      }
      if (kept) {
        next_admission_[camera] = admitted_before;
        Earliest(deadline, now + kTransformRetryNs);
      } else {
        attempts_.pose_miss = true;
        Drop(camera, FrameDrop::kPoseUnavailable, settings_.cameras[camera].optical_frame);
      }
    }
  }
  if (cameras != 0) rotation_ = (rotation_ + 1) % cameras;

  // Publication: the pending input when its period is due, or the expiry
  // check while retention is on and something is occupied. One stamp
  // sample decides both whether it is due and when to look again, so a
  // clock crossing the due time between two reads cannot lose the wake-up.
  // A refused publication (no free snapshot slot) waits for a pin release,
  // never for a timer.
  const auto period = Nanoseconds(settings_.publish_period_s);
  const auto stamp_now = ports_.stamp_now_ns();
  const auto steady = ports_.steady_now_ns();
  // The owner's own look at its map: no pin, so no release wakes it.
  const bool expiring = settings_.retention_s && map_->CurrentOccupied();
  const bool due = stamp_now - last_publication_stamp_ >= period;
  if ((unpublished_since_stamp_ || expiring) && due) {
    const auto before = CurrentRevision();
    wake_->SetCapacityWait(true);  // armed before the core is asked
    const auto error = map_->PublishDue(stamp_now);
    if (error != occupancy_map::Error::kNone) {
      publish_blocked_ = true;
      const std::lock_guard lock(inbox_->mutex_);
      ++publish_refusals_;
      last_publish_error_ = std::string(ErrorName(error));
    } else {
      publish_blocked_ = false;
      wake_->SetCapacityWait(false);
      if (CurrentRevision() != before) Published(steady, stamp_now);
      // An expiry pass that removed nothing publishes nothing: the period
      // restarts either way.
      last_publication_stamp_ = stamp_now;
      unpublished_since_stamp_.reset();
    }
  }
  if (!due && publish_blocked_) {
    // No longer due by the stamp clock (it stepped back): the refusal is
    // moot; the period's timer below takes over.
    publish_blocked_ = false;
    wake_->SetCapacityWait(false);
  }
  if (unpublished_since_stamp_ || expiring) {
    const auto now = stamp_now;
    const auto due_in = last_publication_stamp_ + period - now;
    // Due by this sample means it was just attempted: either published
    // (the period restarted) or refused, which waits for a pin release.
    if (due_in > 0) {
      // Not due by the stamp clock (also after a small step back of it): a
      // pending retry waits for the due time, never spins on its past one.
      auto wait = due_in;
      if (!unpublished_since_stamp_) {
        // Expiry only: a stamp clock that stands still expires nothing, so
        // the checks back off (up to 1 s) until it moves again.
        if (expiry_wait_stamp_ == now) {
          expiry_wait_ns_ = std::min(kMaxIdleExpiryWaitNs, std::max(due_in, 2 * expiry_wait_ns_));
        } else {
          expiry_wait_stamp_ = now;
          expiry_wait_ns_ = due_in;
        }
        wait = expiry_wait_ns_;
      }
      Earliest(deadline, steady + wait);
    }
  }
  return deadline;
}

void OccupancyMonitor::Published(const std::int64_t started_steady, const std::int64_t stamp_now) {
  const auto commit = ports_.steady_now_ns() - started_steady;
  const auto exposure = unpublished_since_stamp_ ? stamp_now - *unpublished_since_stamp_ : 0;
  revision_.store(map_->CurrentRevision(), std::memory_order_release);
  {
    const std::lock_guard lock(inbox_->mutex_);
    ++publications_;
    last_commit_ns_ = commit;
    max_commit_ns_ = std::max(max_commit_ns_, commit);
    last_exposure_age_ns_ = exposure;
    max_exposure_age_ns_ = std::max(max_exposure_age_ns_, exposure);
  }
  if (ports_.state_changed) ports_.state_changed();
}

void OccupancyMonitor::Integrate(const std::size_t camera, const DepthFrame &frame,
                                 const Admission &admission) {
  const auto &settings = settings_.cameras[camera];
  const auto started = ports_.steady_now_ns();
  const auto stamp_now = admission.stamp_now;
  if (!settings.pose_trusted) return Drop(camera, FrameDrop::kPoseNotCalibrated);
  const auto stamp = frame.stamp_ns;
  if (stamp <= 0 || stamp > stamp_now + kMaxStampLeadNs || stamp < stamp_now - kMaxStampAgeNs)
    return Drop(camera, FrameDrop::kInvalidStamp,
                "stamp " + std::to_string(stamp) + " ns, clock " + std::to_string(stamp_now) +
                    " ns");
  // The stamp clock behind the map's own (a clock that ran back): nothing
  // is integrated until it catches up, or a Clear or Load.
  const auto map_clock = std::max(cleared_stamp_ns_, last_publication_stamp_);
  if (stamp_now + kMaxStampLeadNs < map_clock)
    return Drop(camera, FrameDrop::kInvalidStamp,
                "clock " + std::to_string(stamp_now) + " ns behind the map's " +
                    std::to_string(map_clock) + " ns");
  if (stamp <= cleared_stamp_ns_) return Drop(camera, FrameDrop::kCleared);
  if (stamp < admission.integrating_since)
    return Drop(camera, FrameDrop::kSuperseded, "integration off");
  const auto &info = admission.info;
  if (!info) return Drop(camera, FrameDrop::kNoCameraInfo);
  if (info->frame_id != settings.optical_frame || !info->monocular)
    return Drop(camera, FrameDrop::kCameraInfoMismatch, info->frame_id);
  const auto encoding = DepthEncodingOf(frame.encoding);
  if (!encoding || !frame.payload || frame.payload->Size() > kMaxDepthImageBytes ||
      static_cast<std::uint64_t>(frame.step) * frame.height > frame.payload->Size())
    return Drop(camera, FrameDrop::kInvalidImage, frame.encoding);
  if (frame.frame_id != settings.optical_frame)
    return Drop(camera, FrameDrop::kFrameMismatch, frame.frame_id);
  const auto *mask = admission.mask.get();
  if (mask == nullptr) return Drop(camera, FrameDrop::kMaskUnavailable, "no mask");
  if (stamp < mask->valid_from_ns) return Drop(camera, FrameDrop::kSuperseded, "cell changed");
  if (!frame.transforms) return Drop(camera, FrameDrop::kPoseUnavailable, "no transforms");
  const auto &transforms = *frame.transforms;
  attempts_.pose = true;
  const auto pose = transforms.Lookup(settings_.frame, settings.optical_frame, stamp);
  if (!pose) {
    // Delivered before the transforms of its moment (the camera's latency
    // within one /tf period): it waits for them, the owner does not.
    if (transforms.Awaiting(settings_.frame, settings.optical_frame, stamp)) {
      attempts_.awaiting = true;
      return;
    }
    attempts_.pose_miss = true;
    return Drop(camera, FrameDrop::kPoseUnavailable, settings.optical_frame);
  }
  if (settings.moving_mount &&
      (settings.max_speed_m_s > 0.0 || settings.max_angular_speed_rad_s > 0.0)) {
    attempts_.motion = true;
    const auto before =
        transforms.Lookup(settings_.frame, settings.optical_frame, stamp - kMotionWindowNs);
    if (!before) {
      attempts_.motion_miss = true;
      return Drop(camera, FrameDrop::kPoseUnavailable, "motion gate");
    }
    constexpr double kWindowS = static_cast<double>(kMotionWindowNs) * 1e-9;
    const double speed = Distance(pose->position_m, before->position_m) / kWindowS;
    const double turn = AngleBetween(pose->orientation, before->orientation) / kWindowS;
    if ((settings.max_speed_m_s > 0.0 && speed > settings.max_speed_m_s) ||
        (settings.max_angular_speed_rad_s > 0.0 && turn > settings.max_angular_speed_rad_s))
      return Drop(camera, FrameDrop::kCameraMoving);
  }
  std::string missing;
  attempts_.mask = true;
  if (!AssembleMaskBodies(*mask, settings_.mask_scene_objects, transforms, settings_.frame, stamp,
                          frame_poses_, bodies_, &missing)) {
    attempts_.mask_miss = true;
    return Drop(camera, FrameDrop::kMaskUnavailable, missing);
  }
  // The one copy of a device buffer, for this selected image only.
  const auto bytes = frame.payload->Host();
  if (!bytes) return Drop(camera, FrameDrop::kDeviceCopyFailed);
  const DepthImageView view{frame.width, frame.height, frame.step, *encoding, frame.big_endian,
                            std::span<const std::uint8_t>(*bytes)};
  const DepthSampling sampling{settings.decimation, settings.min_range_m,
                               settings.edge_jump_ratio};
  if (Deproject(view, info->intrinsics, sampling, *pose, points_) != DeprojectionError::kNone)
    return Drop(camera, FrameDrop::kInvalidImage, "size or intrinsics");
  // The hand-off fence: an image taken before a rebind, a mask change or a
  // Load is not inserted after it.
  const char *fenced = nullptr;
  {
    const std::lock_guard lock(inbox_->mutex_);
    if (inbox_->requested_incarnation_ != admission.incarnation)
      fenced = "load";
    else if (!inbox_->integrating_ ||
             inbox_->integrating_since_ns_ != admission.integrating_since)
      fenced = "integration off";  // also off and on again since admission
    else if (inbox_->binding_ != frame.binding)
      fenced = "rebind";
    else if (inbox_->mask_generation_ != admission.mask_generation)
      fenced = "mask changed";
  }
  if (fenced != nullptr) return Drop(camera, FrameDrop::kSuperseded, fenced);
  const auto before = CurrentRevision();
  const auto insert_started = ports_.steady_now_ns();
  const auto error = updaters_[camera].Insert(pose->position_m, points_, bodies_, stamp);
  if (error != occupancy_map::Error::kNone)
    return Drop(camera, FrameDrop::kMapRefused, std::string(ErrorName(error)));
  const auto finished = ports_.steady_now_ns();
  const auto stamp_after = ports_.stamp_now_ns();
  if (!unpublished_since_stamp_ || stamp < *unpublished_since_stamp_)
    unpublished_since_stamp_ = stamp;
  if (CurrentRevision() != before) {
    // The Insert was due: it published (first image after Create or Clear,
    // or the period passed by its stamp), the tree copy included. An
    // earlier refused PublishDue is obsolete.
    Published(insert_started, stamp_after);
    last_publication_stamp_ = stamp;
    unpublished_since_stamp_.reset();
    publish_blocked_ = false;
    wake_->SetCapacityWait(false);
  }
  const std::lock_guard lock(inbox_->mutex_);
  auto &counters = inbox_->counters_[camera];
  ++counters.integrated;
  Fold(counters, attempts_);
  counters.last_integrated_stamp_ns = stamp;
  counters.last_integrate_ns = finished - started;
  counters.max_integrate_ns = std::max(counters.max_integrate_ns, finished - started);
  counters.last_admission_age_ns = stamp_now - stamp;
  counters.last_integrated_age_ns = stamp_after - stamp;
  counters.max_integrated_age_ns = std::max(counters.max_integrated_age_ns, stamp_after - stamp);
}

}  // namespace manyforge::occupancy_monitor
