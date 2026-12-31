#pragma once

#include <manyforge_occupancy_map/occupancy_map.hpp>
#include <manyforge_occupancy_monitor/depth_deprojection.hpp>
#include <manyforge_occupancy_monitor/mask_bodies.hpp>
#include <manyforge_occupancy_monitor/occupancy_settings.hpp>
#include <manyforge_roboplan/occupancy_map_control.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

namespace manyforge::occupancy_monitor {

/// Why a depth image was not integrated (counted per camera; never a fault).
enum class FrameDrop : std::uint8_t {
  /// A newer image of the same camera arrived before the owner took it
  /// (latest wins).
  kReplaced = 0,
  /// Stamped before the last Clear (or Load), or queued when it applied.
  kCleared,
  /// Its input is gone: the subscription that delivered it was replaced
  /// (rebind, Prepare, Recover), integration was switched on after it was
  /// taken, or the cell changed after it was taken (a mask valid from a
  /// later stamp).
  kSuperseded,
  /// A Real camera without an accepted hand-eye record while its setting
  /// requires one (the compiler's `pose_trusted`).
  kPoseNotCalibrated,
  /// Zero, negative, malformed, more than 1 s ahead of the stamp clock or
  /// older than the transform buffer keeps (10 s): another stamp domain.
  /// Also every image while the stamp clock is more than 1 s behind the
  /// map's own clock (its last Clear or publication): a clock that ran
  /// back. The map is kept; Clear and Load stay with the operator.
  kInvalidStamp,
  /// No camera_info yet.
  kNoCameraInfo,
  /// camera_info names another frame, or a projection with a baseline.
  kCameraInfoMismatch,
  /// Unsupported encoding, a size different from camera_info's, or over
  /// kMaxDepthImageBytes.
  kInvalidImage,
  /// The device-to-host copy of a device buffer failed.
  kDeviceCopyFailed,
  /// The image's frame is not the camera's compiled optical frame.
  kFrameMismatch,
  /// No camera pose at the image stamp (or 50 ms before, for the motion
  /// gate): unresolvable, or still to come when a newer image replaced it.
  /// An image whose transforms are still to come waits in its slot without
  /// blocking the owner (retried every kTransformRetryNs); never the latest
  /// pose instead.
  kPoseUnavailable,
  /// A moving-mount camera moved faster than its limits at the stamp.
  kCameraMoving,
  /// No complete mask in force, or a mask body's frame has no pose at the
  /// stamp.
  kMaskUnavailable,
  /// The map refused the update (over the node ceiling between due
  /// publications, `at_capacity: refuse`, a full snapshot pool, invalid
  /// input).
  kMapRefused,
};
inline constexpr std::size_t kFrameDropCount = 14;
[[nodiscard]] std::string_view FrameDropName(FrameDrop reason) noexcept;

/// One depth image's data, kept as the subscription delivered it. Resolved
/// on the owner thread, only for the image it integrates: a CPU buffer is
/// aliased, a device buffer copied once there.
class IDepthPayload {
 public:
  virtual ~IDepthPayload() = default;
  /// Bytes of the image data (no copy).
  [[nodiscard]] virtual std::size_t Size() const noexcept = 0;
  /// The bytes in host memory; null when a device copy failed.
  [[nodiscard]] virtual std::shared_ptr<const std::vector<std::uint8_t>> Host() const = 0;
};

/// One depth image as a camera callback hands it on.
struct DepthFrame final {
  /// The header stamp; 0 when it was malformed.
  std::int64_t stamp_ns{};
  std::string frame_id;
  std::uint32_t width{};
  std::uint32_t height{};
  std::uint32_t step{};
  std::string encoding;
  bool big_endian{};
  /// When it arrived (the host clock): the camera stream's freshness.
  std::int64_t received_ns{};
  /// The binding that delivered it (set by the inbox).
  std::uint64_t binding{};
  std::shared_ptr<const IDepthPayload> payload;
  /// The transforms of the binding that delivered it: the camera pose, the
  /// motion gate and the mask of this image all come from this one buffer.
  std::shared_ptr<const IStampedTransforms> transforms;
  /// Taken once and put back: its camera pose's transforms were still to
  /// come (a newer image replacing it drops it as pose_unavailable).
  bool awaited{};
};

/// One camera_info as the callback hands it on: the rectified projection
/// (`p`) and the frame it describes.
struct CameraInfoFrame final {
  PinholeIntrinsics intrinsics;
  std::string frame_id;
  /// False for a projection with a baseline (`p[3]`, `p[7]` not zero): a
  /// stereo pair's right camera, not a depth stream.
  bool monocular{true};
};

struct CameraCounters final {
  /// Images of the current binding (a retired binding's late callbacks
  /// count as dropped `superseded` only).
  std::uint64_t received{};
  /// The host-clock arrival of the current binding's last image (none
  /// before its first: a rebind starts stale).
  std::optional<std::int64_t> last_received_ns;
  std::uint64_t integrated{};
  std::array<std::uint64_t, kFrameDropCount> dropped{};
  std::optional<FrameDrop> last_drop;
  /// The stamp of the last integrated image (a fresh stream whose images
  /// are all dropped keeps an old one).
  std::int64_t last_integrated_stamp_ns{};
  /// Owner time of the last and the longest integration (filter, poses,
  /// mask, copy, deprojection, Insert), steady clock.
  std::int64_t last_integrate_ns{};
  std::int64_t max_integrate_ns{};
  /// Stamp to admission (the owner took it) and stamp to integrated, of the
  /// last integrated image, and the longest stamp to integrated (stamp
  /// clock).
  std::int64_t last_admission_age_ns{};
  std::int64_t last_integrated_age_ns{};
  std::int64_t max_integrated_age_ns{};
  /// Transform lookups per stage, counted per image that reached the stage
  /// (attempts) and per image whose stage missed a transform at its stamp:
  /// the camera pose, the camera pose 50 ms earlier (motion gate), the
  /// mask bodies' frames.
  std::uint64_t pose_attempts{};
  std::uint64_t pose_misses{};
  std::uint64_t motion_attempts{};
  std::uint64_t motion_misses{};
  std::uint64_t mask_attempts{};
  std::uint64_t mask_misses{};
};

struct MonitorStatus final {
  bool integrating{};
  /// Whether a complete mask is in force (until then nothing is integrated)
  /// and its world revision.
  bool masked{};
  std::uint64_t mask_world_revision{};
  /// Masks refused by SetMask (or dropped by a Clear as from another stamp
  /// domain) and the last reason.
  std::uint64_t mask_refusals{};
  std::optional<roboplan_backend::OccupancyMaskRefusal> last_mask_refusal;
  /// The current published revision and the Load count.
  std::uint64_t revision{};
  std::uint64_t incarnation{};
  /// The last Clear accepted and the last applied; Clears the map refused
  /// for a full snapshot pool (each retried when a pin is released;
  /// nothing integrates meanwhile).
  std::uint64_t clear_requested{};
  std::uint64_t clear_applied{};
  std::uint64_t clear_refusals{};
  /// Publications (revision changes) and refused publication attempts, with
  /// the last refusal's core error.
  std::uint64_t publications{};
  std::uint64_t publish_refusals{};
  std::string last_publish_error;
  /// The map's own cumulative counters (reads that found their slot reused
  /// and read again; expired and evicted nodes).
  std::uint64_t read_retries{};
  std::uint64_t expired_nodes{};
  std::uint64_t evicted_nodes{};
  /// The last and the longest call that published (an Insert due for
  /// publication, or PublishDue): its tree copy and collision build.
  std::int64_t last_commit_ns{};
  std::int64_t max_commit_ns{};
  /// At each publication: the stamp clock minus the oldest image stamp it
  /// exposed first (stamp to exposure), last and longest.
  std::int64_t last_exposure_age_ns{};
  std::int64_t max_exposure_age_ns{};
  /// The CPUs the owner thread may run on (its inherited affinity).
  std::uint32_t allowed_cpus{};
  /// An unexpected error of the owner's futex wait (its errno; 0: none): a
  /// defect: the owner thread has ended, and the adapter reports the
  /// component's typed fault until RestartFailedOwner (Recover).
  int wake_error{};
  /// When it happened, on the component clock (MonitorPorts::component_now_ns).
  std::int64_t wake_failed_at_ns{};
  /// Owner threads started after a failed one (RestartFailedOwner): the
  /// owner's incarnation; each failure is its own fault.
  std::uint64_t owner_restarts{};
  std::vector<CameraCounters> cameras;
};

struct MonitorPorts final {
  /// The clock that stamps the images and the transforms: the ROS time of
  /// the node the camera link currently subscribes on (it follows a rebind;
  /// sim time where that node follows /clock). Clear, expiry, stamp checks
  /// and the publication period run on it.
  std::function<std::int64_t()> stamp_now_ns;
  /// The steady clock: durations and the owner's waits.
  std::function<std::int64_t()> steady_now_ns;
  /// The component clock (the coordinator's, which stamps State): the onset
  /// of an owner failure; the steady clock when empty.
  std::function<std::int64_t()> component_now_ns;
  /// A camera's drop reason changed, at most once per reason per camera
  /// per 10 s (alternating reasons stay bounded); may be empty. Called on
  /// the owner thread, outside every lock.
  std::function<void(std::size_t camera, FrameDrop reason, const std::string &detail)>
      drop_reason_changed;
  /// The map's observable state changed (an applied Clear or Load, a
  /// publication); may be empty. Owner thread, outside every lock.
  std::function<void()> state_changed;
  /// A mask was refused by SetMask for its content (each refusal once; it
  /// removes the mask in force) or dropped by a Clear because it belongs to
  /// another stamp domain (`stale`); a stale SetMask changes nothing and is
  /// not reported. May be empty. Owner thread, outside every lock (never on
  /// SetMask's caller, which may hold its own locks).
  std::function<void(roboplan_backend::OccupancyMaskRefusal refusal, std::uint64_t world_revision)>
      mask_refused;
};

/// The owner's one wake-up: images, commands, Stop, Load and the core's
/// pin releases all bump one futex word; the owner arms (reads the word)
/// before it checks anything and sleeps only while the word is unchanged,
/// so no event between its check and its sleep is lost. Notify never
/// locks or allocates (an atomic add and, only while the owner sleeps, one
/// futex wake), so the core may call it on a reader's real-time thread.
class OwnerWake final {
 public:
  [[nodiscard]] std::uint32_t Arm() const noexcept {
    return sequence_.load(std::memory_order_seq_cst);
  }
  void Notify() noexcept;
  /// A pin was released: wakes the owner only while it waits for snapshot
  /// capacity (a refused Clear or publication); other releases are ignored.
  void NotifyRelease() noexcept {
    if (capacity_wait_.load(std::memory_order_seq_cst)) Notify();
  }
  /// Set before the owner asks the core for a slot, cleared when it got one.
  void SetCapacityWait(bool waiting) noexcept {
    capacity_wait_.store(waiting, std::memory_order_seq_cst);
  }
  /// Sleeps while the word still equals `armed`, until the steady
  /// (CLOCK_MONOTONIC) time `deadline_ns` if given. Returns 0 (woken or
  /// the deadline passed; EINTR and EAGAIN are retried), or at once the
  /// errno of any other futex failure (a defect: never retried).
  int Wait(std::uint32_t armed, std::optional<std::int64_t> deadline_ns) noexcept;

 private:
  std::atomic<std::uint32_t> sequence_{0};
  std::atomic<bool> sleeping_{false};
  std::atomic<bool> capacity_wait_{false};
};

/// Puts the calling thread on SCHED_OTHER at nice 10, whatever it
/// inherited: the map's owner and the viewer publisher never compete with
/// the RT and command threads.
void UseBackgroundScheduling() noexcept;

/// The map's core configuration for these settings. `readers`: how many
/// published revisions readers may hold at once besides the current one and
/// the one being published (the core's `max_snapshots` is 2 + this): the
/// host's reader budget (ComponentAdapterContext::occupancy_map_readers)
/// plus the viewer's encoding where the adapter runs a viewer. Two pins of
/// one revision count once.
[[nodiscard]] occupancy_map::Config MapConfig(const OccupancyMapSettings &settings,
                                              std::size_t readers);

/// The Composer's point-cloud transport ceiling, in points:
/// POINTCLOUD_MAX_POINTS of manyforge_headless_api/pointcloud_observation.py
/// (line 22). The viewer never sends more voxels than that.
inline constexpr std::size_t kViewerTransportMaxPoints = 200'000;

/// The most voxels the viewer shows for these settings: the voxels of the
/// map's box (occupancy_map::CapacityOf), at most the transport ceiling.
/// 0 for bounds the map refuses.
[[nodiscard]] std::size_t ViewerMaxVoxels(const OccupancyMapSettings &settings);

/// The leaf-locked hand-off between the camera callbacks and the map's
/// owner: one latest-wins slot and one camera_info per camera, tagged with
/// the binding (set of subscriptions) that delivered them. Callbacks hold
/// only this object, never the monitor; nothing they call waits.
class OccupancyInbox final {
 public:
  OccupancyInbox(std::size_t cameras, std::shared_ptr<OwnerWake> wake);

  /// A new binding's id (its subscriptions capture it before they start).
  [[nodiscard]] std::uint64_t ReserveBinding() noexcept;
  /// Makes `binding` the only one accepted: queued images and camera_info
  /// of every other binding are retired. Retire() accepts none.
  void ActivateBinding(std::uint64_t binding);
  void Retire() { ActivateBinding(0); }

  /// What OfferDepth did: refused (a retired binding) or accepted, with the
  /// current binding's previous arrival (none: its first image).
  struct Offered final {
    bool accepted{};
    std::optional<std::int64_t> previous_received_ns;
  };
  /// The binding is checked first: a retired binding's image changes no
  /// freshness and no queue.
  Offered OfferDepth(std::uint64_t binding, std::size_t camera, DepthFrame frame);
  void OfferCameraInfo(std::uint64_t binding, std::size_t camera, CameraInfoFrame info);

 private:
  friend class OccupancyMonitor;
  struct Slot {
    std::optional<DepthFrame> frame;
    std::optional<CameraInfoFrame> info;
  };

  std::atomic<std::uint64_t> next_binding_{0};
  const std::shared_ptr<OwnerWake> wake_;
  mutable std::mutex mutex_;
  /// Set by every command: the owner stops servicing cameras and takes it.
  std::atomic<bool> commands_{};
  std::uint64_t binding_{};
  std::vector<Slot> slots_;
  std::vector<CameraCounters> counters_;
  /// What the owner releases or reports on its next pass, never the
  /// command's caller: the mask and queued images a Load dropped (the host
  /// installs under its publication locks), and SetMask's refusals.
  std::vector<std::shared_ptr<const void>> released_;
  std::vector<std::pair<roboplan_backend::OccupancyMaskRefusal, std::uint64_t>> refusals_;
  std::shared_ptr<const std::function<void()>> mask_request_;
  /// A restarted owner asks for the mask again once its Clear is applied.
  bool mask_reissue_{};
  // Commands.
  bool integrating_{};
  std::int64_t integrating_since_ns_{};
  std::shared_ptr<const roboplan_backend::OccupancyMask> mask_;
  /// The highest world revision offered in this incarnation, valid or not:
  /// an older one is stale even while no mask is in force. Cleared only by
  /// a Load (new incarnation).
  std::optional<std::uint64_t> mask_floor_;
  /// Changes with every mask set or removed: an image admitted under one
  /// mask is not inserted under another.
  std::uint64_t mask_generation_{};
  std::uint64_t mask_refusals_{};
  std::optional<roboplan_backend::OccupancyMaskRefusal> last_mask_refusal_;
  std::uint64_t requested_clear_{};
  std::uint64_t requested_incarnation_{};
  bool stop_{};
  // Owner results.
  std::uint64_t applied_clear_{};
  std::uint64_t applied_incarnation_{};
};

/// The occupancy map monitor (OD-649, MoveIt's OccupancyMapMonitor): one
/// map, one updater per camera, one non-RT owner thread sequencing every
/// Insert, Clear and publication. ROS-free.
///
/// The owner services the cameras in rotating order, taking each camera's
/// newest image just before servicing it, at most `max_rate_hz` per camera,
/// and checks for commands (Clear, Load, Disable, stop) between images. It
/// sleeps on its OwnerWake until the next absolute event: an image or
/// command, a camera's next admission, the pending publication's due time,
/// the next expiry check (retention on and something occupied), or, while
/// a Clear or publication waits for snapshot capacity, a pin release; with
/// nothing pending it sleeps until woken. A command takes effect at the
/// owner's next check: an image whose hand-off fence (just before its
/// Insert) passed belongs to the state before the command.
class OccupancyMonitor final {
 public:
  [[nodiscard]] static std::variant<std::unique_ptr<OccupancyMonitor>, occupancy_map::Error>
  Create(OccupancyMapSettings settings, MonitorPorts ports, std::size_t readers);
  /// Stops and joins the owner thread (Stop) if it still runs.
  ~OccupancyMonitor();
  OccupancyMonitor(const OccupancyMonitor &) = delete;
  OccupancyMonitor &operator=(const OccupancyMonitor &) = delete;

  /// Starts the owner thread (once): SCHED_OTHER, nice 10, its inherited
  /// CPU set. Until then Step() may be called by hand.
  void Start();
  /// Ends the owner thread and joins it. The teardown owner calls it while
  /// it still holds everything the owner uses; never from a callback.
  void Stop();
  /// Recover of a failed owner (OD-649 D8; false and nothing changes while
  /// the owner runs): joins the ended thread (it has left its loop), queues
  /// a Clear, drops the mask in force (fail closed: nothing is integrated
  /// until a mask of this incarnation at or above the revision floor is
  /// set; it may lag the newest world by the usual builder latency) and
  /// starts a new owner thread. The Clear is asynchronous: Read may still
  /// serve the old map when this returns (integration waits for it). The
  /// new owner applies the Clear first (the map restarts empty, with a newer
  /// revision; the incarnation stays the Load's, so the host's masks and
  /// planner feed keep their binding) and then asks for the mask again
  /// (IOccupancyMapControl::SetMaskRequest). Commands accepted while no
  /// owner ran wait in the inbox for the new one. On the component's action
  /// thread; never with Stop at once.
  bool RestartFailedOwner();

  /// The camera callbacks' side.
  [[nodiscard]] const std::shared_ptr<OccupancyInbox> &inbox() const noexcept { return inbox_; }

  /// The newest published map with its incarnation, consistent
  /// (IOccupancyMapControl::Read): Empty() with the new incarnation from
  /// ResetForLoad until the owner publishes the emptied map. Two loads of
  /// the state word and one core Read (lock-free, see Map::Read); a state
  /// change between them answers Empty() of the newer incarnation.
  [[nodiscard]] roboplan_backend::OccupancyMapView Read() const noexcept;
  [[nodiscard]] occupancy_map::SnapshotPin Empty() const noexcept { return map_->Empty(); }
  /// The incarnation Read answers with now (one atomic load).
  [[nodiscard]] std::uint64_t Incarnation() const noexcept {
    return read_state_.load(std::memory_order_acquire) >> 1U;
  }

  /// The full scan (mask_bodies' CheckMask), on the caller's thread.
  [[nodiscard]] static roboplan_backend::CheckedOccupancyMask CheckMask(
      std::shared_ptr<const roboplan_backend::OccupancyMask> mask);

  // Commands: any thread; they return at once and release nothing on the
  // caller's thread (the owner does).
  /// Ordering first, independent of validity: another incarnation, or a
  /// world revision below the highest offered in this incarnation, is
  /// stale and changes nothing. Otherwise the revision becomes the floor;
  /// a valid mask is set, an invalid one removes the mask in force (fail
  /// closed) and is reported once by the owner (MonitorPorts::mask_refused).
  /// A null mask is refused as invalid geometry and changes nothing.
  [[nodiscard]] roboplan_backend::OccupancyMaskRefusal SetMask(
      std::uint64_t incarnation, roboplan_backend::CheckedOccupancyMask mask);
  /// IOccupancyMapControl::SetMaskRequest.
  void SetMaskRequest(std::function<void()> request);
  /// Off: queued images are dropped. On: images stamped before now (stamp
  /// clock) are superseded, so nothing taken while off is replayed.
  void SetIntegrating(bool integrating);
  /// Accepts a Clear; returns its sequence.
  std::uint64_t RequestClear();
  [[nodiscard]] std::uint64_t AppliedClear() const;
  /// The installation of a Load (IOccupancyMapControl::Install's map part):
  /// in memory only, no syscall; WakeOwner follows after the host's locks.
  void ResetForLoad();
  /// Wakes the owner (one futex wake when it sleeps): after ResetForLoad or
  /// SetMask, once the caller holds no lock (IOccupancyMapControl::AfterCommit).
  void WakeOwner() noexcept { wake_->Notify(); }
  /// The owner's wake word (diagnostics and tests: it moves with every
  /// event the owner is woken for).
  [[nodiscard]] std::uint32_t WakeSequence() const noexcept { return wake_->Arm(); }

  [[nodiscard]] MonitorStatus Status() const;
  [[nodiscard]] const OccupancyMapSettings &settings() const noexcept { return settings_; }

  /// One owner pass; returns the steady time of the next event it waits
  /// for (none: until woken). The owner thread's body.
  std::optional<std::int64_t> Step();

 private:
  OccupancyMonitor(OccupancyMapSettings settings, MonitorPorts ports,
                   std::unique_ptr<occupancy_map::Map> map, std::shared_ptr<OwnerWake> wake);
  /// What the owner took with an image: the state it is integrated under.
  struct Admission final {
    std::optional<CameraInfoFrame> info;
    std::shared_ptr<const roboplan_backend::OccupancyMask> mask;
    std::uint64_t mask_generation{};
    std::uint64_t incarnation{};
    std::int64_t integrating_since{};
    std::int64_t stamp_now{};
  };
  /// Releases and reports what commands left for the owner.
  void TakeOwnerWork();
  /// The transform lookups of the image in progress (folded into its
  /// camera's counters with its outcome).
  struct Attempts final {
    bool pose{}, pose_miss{}, motion{}, motion_miss{}, mask{}, mask_miss{};
    /// The camera pose's transforms are still to come: the image goes back
    /// to its slot (Step), not dropped.
    bool awaiting{};
  };
  /// Clear or Load: true when everything requested is applied; false when
  /// the core refused (a full snapshot pool). Each Clear applies its
  /// world effects only to the incarnation it captured.
  bool ApplyClear();
  bool ApplySceneMask();
  void Integrate(std::size_t camera, const DepthFrame &frame, const Admission &admission);
  void Published(std::int64_t started_steady, std::int64_t stamp_now);
  void Drop(std::size_t camera, FrameDrop reason, const std::string &detail = {});
  static void Fold(CameraCounters &counters, const Attempts &attempts);
  /// Owner only: no pin (a pin's release would wake the owner itself).
  [[nodiscard]] std::uint64_t CurrentRevision() const noexcept { return map_->CurrentRevision(); }

  const OccupancyMapSettings settings_;
  const MonitorPorts ports_;
  const std::shared_ptr<OwnerWake> wake_;
  const std::unique_ptr<occupancy_map::Map> map_;
  /// The incarnation shifted left by one, the low bit set while Read
  /// exposes Empty() (from ResetForLoad until its empty revision is
  /// published): one word, so a reader never pairs an old snapshot with a
  /// new incarnation.
  std::atomic<std::uint64_t> read_state_{0};
  const std::shared_ptr<OccupancyInbox> inbox_;
  std::vector<occupancy_map::Updater> updaters_;

  // Owner-published statistics (under the inbox's lock).
  std::uint64_t clear_refusals_{};
  std::uint64_t publications_{};
  std::uint64_t publish_refusals_{};
  std::string last_publish_error_;
  std::int64_t last_commit_ns_{};
  std::int64_t max_commit_ns_{};
  std::int64_t last_exposure_age_ns_{};
  std::int64_t max_exposure_age_ns_{};
  std::atomic<std::uint32_t> allowed_cpus_{0};
  std::atomic<int> wake_error_{0};
  std::atomic<std::int64_t> wake_failed_at_ns_{0};
  std::atomic<std::uint64_t> owner_restarts_{0};
  /// The current revision as the owner last published it (Status).
  std::atomic<std::uint64_t> revision_{0};

  // Owner thread only (reused buffers: no allocation once grown).
  std::size_t rotation_{};
  std::uint64_t applied_mask_generation_{};
  std::vector<std::int64_t> next_admission_;
  std::vector<core::Vector3DTO> points_;
  std::vector<occupancy_map::Body> bodies_;
  FramePoses frame_poses_;
  Attempts attempts_;
  /// Per camera and reason, the steady time it was last reported.
  std::vector<std::array<std::optional<std::int64_t>, kFrameDropCount>> reported_;
  std::int64_t cleared_stamp_ns_{};
  /// A publication the core refused for snapshot capacity: retried when a
  /// pin is released (or any other wake) while due, never on a timer.
  bool publish_blocked_{};
  /// The pending (inserted, unpublished) input: its oldest stamp; and the
  /// stamp-clock time of the last publication (the period's origin).
  std::optional<std::int64_t> unpublished_since_stamp_;
  std::int64_t last_publication_stamp_{};
  /// Expiry checks while the stamp clock stands still (a paused
  /// simulation) back off up to 1 s: the stamp at the last check's wait
  /// and that wait.
  std::optional<std::int64_t> expiry_wait_stamp_;
  std::int64_t expiry_wait_ns_{};

  std::jthread thread_;
  friend struct OccupancyMonitorTestAccess;
};

}  // namespace manyforge::occupancy_monitor
