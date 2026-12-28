#pragma once

// The perception component (component kind `perception`, adapter family
// `perception`; spec 100 §6.8, spec 430 §3.2; OD-460, OD-465, OD-466).
// One adapter family serves every lane: the lane row names the provider
// process; every provider answers the same
// `manyforge_perception_interfaces/action/EstimateInstances` action. The
// family returns, next to the component adapter, the component's
// `perception_requests` (as a simulator family returns its
// `simulation_requests`), which the host's perception element sends its
// `observe` goals through. ROS-free here; the ROS side is
// RosPerceptionActionLink.

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/ports/icomponent_adapter_port.hpp>
#include <manyforge_core/types/component_state.hpp>
#include <manyforge_roboplan/component_process.hpp>
#include <manyforge_roboplan/container_starter_client.hpp>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::roboplan_backend {

/// The part list's order (spec 430 §3.2 `order_policy`).
enum class PerceptionOrderPolicy : std::uint8_t {
  /// Highest part in the cell frame (largest z) first.
  kHighestFirst = 0,
  /// Highest detection score first.
  kBestScore,
};

/// The provider's warm/refine cache use (OD-472 X1; the goal's
/// `reuse_policy`): `none` poses every part afresh (the default).
enum class PerceptionReusePolicy : std::uint8_t {
  kNone = 0,
  kRefine,
  kReuseAndRefine,
};

/// The component's settings: its lane row (`adapter`, `provider_launch`)
/// with its Deployment configuration (spec 430 §3.2) set over it, as the
/// host merges a sensor row, plus what the host adds: the cell, its frame
/// and the Manager run root (the Mock provider reads the scene there).
struct PerceptionSettings final {
  std::string component_id;
  std::string lane;
  /// `provider_launch {package, launch_file}`: the provider process the
  /// host's component process launcher starts (Mock lane); empty when the
  /// row names a `container` instead.
  std::string provider_package;
  std::string provider_launch_file;
  /// `container {template, image, launch}`: the provider container the
  /// OD-344 starter starts (Isaac and Real lanes, spec 100 §6.7). A row
  /// names exactly one of `provider_launch` and `container`.
  std::optional<ContainerSpec> container;
  std::string model_id;
  std::string model_revision;
  /// `Detection.class_id` is an index into this list.
  std::vector<std::string> class_names;
  /// OD-469 P2-5: `class_mesh[class_id]` is the index of the one
  /// `workpiece_model.meshes` entry that lists the class (C6).
  std::vector<std::uint32_t> class_mesh;
  PerceptionReusePolicy reuse_policy{PerceptionReusePolicy::kNone};
  PerceptionOrderPolicy order_policy{PerceptionOrderPolicy::kHighestFirst};
  /// 1 to 128: the goal's `max_instances`, the part list's and the observed
  /// set's capacity (C3).
  std::uint32_t max_instances{};
  /// OD-466 amendment: the provider poses only this many detections (the
  /// best scoring); absent = every detection. At most `max_instances`.
  std::optional<std::uint32_t> max_posed_per_observation;
  double failed_mark_match_tolerance_m{};
  /// OD-466 (2): from the provider request to its answer; only detects a
  /// provider that stopped answering (OD-214, OD-240).
  std::chrono::nanoseconds observe_time_limit{};
  /// The whole Deployment configuration as canonical JSON (the provider
  /// process's `configuration`: workpiece model, Mock bin contents, noise).
  std::string configuration_json;
  std::string cell_id;
  /// The compiled cell frame: the host converts every posed instance into
  /// it from the capture's frame at the capture stamp (OD-469 P2-1).
  std::string cell_frame_id;
  /// The camera's optical frame, including its compiled publisher prefix.
  std::string camera_optical_frame;
  std::string camera_component_id;
  std::string manager_run_root;
  /// The file the provider reads its configuration from (written at
  /// Prepare and Recover, the write being its purpose).
  std::string configuration_file;
};

/// Parses the merged row; throws std::invalid_argument for a missing or
/// out-of-range setting (the registry reports `component_adapter_invalid`).
/// The closed schema and the compiler checked the configuration already;
/// this reads it.
[[nodiscard]] PerceptionSettings perception_settings(
    const content_identity::CanonicalValue &merged_row, std::string component_id,
    std::string lane, std::string cell_id, std::string cell_frame_id,
    std::string manager_run_root, std::string configuration_file);

/// The provider launch: `ros2 launch <package> <launch_file>` with
/// `namespace:=`, `component_id:=`, `cell_frame_id:=`, `manager_run_root:=`
/// and `configuration_file:=` (the canonical JSON configuration's file).
[[nodiscard]] ComponentProcessCommand perception_provider_command(
    const PerceptionSettings &settings, std::string_view ros_namespace);

/// One `EstimateInstances` goal as the host element sends it.
struct PerceptionGoal final {
  /// The component's observation number (OD-465 (7)); the Mock provider
  /// matches picked parts by it.
  std::uint64_t observation{};
  std::string model_id;
  std::string model_revision;
  std::uint32_t max_instances{};
  /// 0 = every detection (OD-466 amendment).
  std::uint32_t max_posed{};
  /// OD-466 (2): the opt-in best-effort budget; absent = a full
  /// observation (no work budget, E1).
  std::optional<std::chrono::nanoseconds> work_budget;
  /// OD-472 X1: the component's reuse policy.
  PerceptionReusePolicy reuse_policy{PerceptionReusePolicy::kNone};
};

/// The provider's answer, as the action reported it.
enum class PerceptionOutcome : std::uint8_t {
  kComplete = 0,
  kValidEmpty,
  kPartial,
  kCancelled,
  kFailed,
  /// The provider did not accept the goal.
  kRejected,
  /// OD-466 (2): no answer within the component's observe time limit and
  /// no stale camera stream. The goal was cancelled and the component faults.
  kNotAnswering,
  /// OD-469 P2-1: the posed instances could not be put in the cell frame
  /// (an instance outside the capture frame, the capture stamp outside the
  /// transform cache, or no transform by the observe deadline).
  kPoseNotInCellFrame,
  /// OD-478 (Q6): the provider process exited while the goal was out; the
  /// wait ended then, not at the observe time limit (the exit is the
  /// component's fault).
  kProviderExited,
};

/// One posed instance: in the capture frame as the provider answered it, in
/// the cell frame once `IPerceptionRequests::Observe` returns it.
struct PerceivedInstance final {
  /// The provider's instance index (`<i>` of the object id, OD-465 (7)).
  std::uint32_t index{};
  std::uint32_t class_id{};
  double score{};
  std::array<double, 3> position_m{};
  std::array<double, 4> orientation_xyzw{};
};

/// A rigid transform `target ← source`: a point p of the source frame is
/// `translation + rotation · p` in the target frame.
struct PerceptionTransform final {
  std::array<double, 3> translation_m{};
  std::array<double, 4> rotation_xyzw{0.0, 0.0, 0.0, 1.0};
};

/// Applies `transform` to every instance in place (no allocation, C2).
void TransformInstances(const PerceptionTransform &transform,
                        std::vector<PerceivedInstance> &instances) noexcept;

/// How long the host waits for one goal's answer (OD-466 (2)): the
/// component's observe time limit plus the goal's best-effort budget (zero
/// without best effort). The one place this rule lives (pending the
/// maintainer's decision on best effort and the time limit).
[[nodiscard]] std::chrono::nanoseconds ObserveDeadline(const PerceptionSettings &settings,
                                                       const PerceptionGoal &goal) noexcept;

/// The same capture identity is carried by early feedback and the result.
struct PerceptionCapture final {
  std::string request_id;
  std::uint32_t attempt{};
  std::string provider_session;
  std::string frame_id;
  std::int64_t stamp_ns{};
  std::uint32_t epoch{};
  std::string calibration_id;

  friend bool operator==(const PerceptionCapture &, const PerceptionCapture &) = default;
};

struct PerceptionAnswer final {
  PerceptionOutcome outcome{PerceptionOutcome::kFailed};
  std::uint8_t reason{};  // EstimateInstances result reason (zero means none).
  std::uint32_t detections_total{};
  /// The capture (`result.capture`): the frame the instances are posed in
  /// (the camera's optical frame) and its stamp on the host's system clock
  /// (OD-469 P2-1).
  PerceptionCapture capture;
  /// The posed instances only (status POSED), in the provider's order.
  std::vector<PerceivedInstance> posed;
};

/// One sent goal: `Cancel` asks the provider to cancel it and returns at
/// once (never waits); its answer still comes through `done`.
class IPerceptionGoalHandle {
 public:
  virtual ~IPerceptionGoalHandle() = default;
  virtual void Cancel() noexcept = 0;
};

/// The provider's action and the component's enable flag, ROS-free.
class IPerceptionActionLink {
 public:
  virtual ~IPerceptionActionLink() = default;
  using OnCapture = std::function<void(PerceptionCapture)>;
  /// Sends one goal; `done` is called exactly once, from a ROS callback
  /// (never under a caller's lock), with the provider's answer: rejected,
  /// or its result. Never blocks.
  [[nodiscard]] virtual std::unique_ptr<IPerceptionGoalHandle> Send(
      const PerceptionGoal &goal, std::function<void(PerceptionAnswer)> done, OnCapture capture) = 0;
  /// Publishes the component's `enabled` flag (latched) to its provider:
  /// OD-466 (8), Enable starts streaming and accepting, Disable stops
  /// streaming and keeps the process loaded.
  virtual void SetEnabled(bool enabled) = 0;
  /// The provider's echo of the applied flag (latched `status`, ACCEPTING);
  /// false until it echoes.
  [[nodiscard]] virtual bool Accepting() const = 0;
  /// OD-477: the reason the provider reports its configuration invalid
  /// (latched `status`, CONFIGURATION_INVALID); none while it does not.
  /// Never waits.
  [[nodiscard]] virtual std::optional<std::string> ConfigurationInvalid() const = 0;
  /// Normal and camera-waiting reports both end Prepare. Only a normal
  /// report means the provider has finished constructing its graph.
  [[nodiscard]] virtual bool Reported() const = 0;
  [[nodiscard]] virtual bool AwaitingCamera() const = 0;
  /// Whether the provider's EstimateInstances server is discovered by the
  /// host's action client (a graph read, never waits). A normal Enable
  /// waits for this. An early Enable leaves Observe unavailable until then.
  [[nodiscard]] virtual bool ServerReady() const = 0;
  /// Retires the provider's report the link holds (its latched `status`
  /// echo): Accepting() reads false, ConfigurationInvalid() none, and later
  /// echoes from the provider
  /// that sent it (a late latched sample of a stopped provider) never count.
  /// Called at Prepare and Recover after the old provider stopped, so that
  /// Enable completes only on the new provider's report. Never waits.
  virtual void ForgetReport() noexcept = 0;
  /// E6: calls `on_report` at each status echo of the provider and at each
  /// change of the host's ROS graph (the provider's server discovered,
  /// ServerReady), from a ROS callback with no lock held, while the caller
  /// holds `on_report`. One watch: a new one replaces the last (the
  /// component's one running action). `on_report` never blocks and takes no
  /// lock; it only says "read the report again". Never waits.
  virtual void WatchReport(std::weak_ptr<const std::function<void()>> on_report) = 0;
};

/// One transform wait: `Cancel` ends it (never waits); a `done` already
/// under way may still finish.
class IPerceptionTransformWait {
 public:
  virtual ~IPerceptionTransformWait() = default;
  virtual void Cancel() noexcept = 0;
};

/// The host's transform buffer (OD-469 P2-1), ROS-free: tf2 with a 10 s
/// cache, fed by the host's TF.
class IPerceptionTransforms {
 public:
  virtual ~IPerceptionTransforms() = default;
  /// Asks for `target ← source` at `stamp_ns` (system clock), never the
  /// latest transform. `done` is called at most once: with the transform
  /// once the buffer has it (at once, on the caller's thread, when it
  /// already does), or with none when it never can (the stamp is outside the
  /// cache). A frame not yet known is waited for. Never blocks; the caller
  /// bounds the wait and cancels it (null: nothing left to cancel).
  [[nodiscard]] virtual std::unique_ptr<IPerceptionTransformWait> AwaitTransform(
      const std::string &target_frame, const std::string &source_frame, std::int64_t stamp_ns,
      std::function<void(std::optional<PerceptionTransform>)> done) = 0;
};

/// An Enable during camera bootstrap persists while the provider starts.
/// Observe still needs both acceptance and a matched action server.
struct PerceptionAvailability {
  bool enabled{};
  bool camera_unavailable{};
};

/// The component's request path, shared by its adapter (lifecycle) and the
/// host's perception element (observe).
class IPerceptionRequests {
 public:
  virtual ~IPerceptionRequests() = default;
  [[nodiscard]] virtual const PerceptionSettings &Settings() const noexcept = 0;
  [[nodiscard]] virtual PerceptionAvailability Availability() const noexcept = 0;
  /// Counts the component's Prepare and Recover: the element reads its
  /// observation start from the scene once per value (OD-465 (7)).
  [[nodiscard]] virtual std::uint64_t PreparedGeneration() const noexcept = 0;
  /// One goal and its answer. `cancel` cancels the goal (the answer then is
  /// the provider's, normally `kCancelled`); without an answer by
  /// `ObserveDeadline` the goal is cancelled. A stale camera stream gives
  /// the provider's no-fresh-capture failure, otherwise the component faults
  /// with `kNotAnswering` (OD-466 (2)). The posed instances of an
  /// answer come back in the cell frame: converted with `cell ← capture
  /// frame` at the capture stamp, awaited within the same deadline; none by
  /// then, or never available, answers `kPoseNotInCellFrame` (OD-469 P2-1);
  /// a cancel during that wait answers `kCancelled`. A provider process that
  /// exits while the goal is out ends the wait at once with
  /// `kProviderExited` (OD-478 Q6; the process's exit event,
  /// IComponentProcess::watch_exit, wakes the wait). Waits on its own condition only;
  /// the caller holds no lock.
  [[nodiscard]] virtual PerceptionAnswer Observe(const PerceptionGoal &goal,
                                                 std::stop_token cancel) = 0;
};

/// IPerceptionRequests over an action link and the host's transforms, with
/// the component's enable flag and the provider-not-answering latch its
/// adapter reports.
class PerceptionRequests final : public IPerceptionRequests {
 public:
  using CameraStreams = std::function<std::vector<core::ComponentStream>(const std::string &)>;
  static constexpr std::uint8_t kNoFreshCapture = 5U;
  PerceptionRequests(PerceptionSettings settings, std::shared_ptr<IPerceptionActionLink> link,
                     std::shared_ptr<IPerceptionTransforms> transforms,
                     CameraStreams camera_streams = {});

  [[nodiscard]] const PerceptionSettings &Settings() const noexcept override { return settings_; }
  [[nodiscard]] PerceptionAvailability Availability() const noexcept override;
  [[nodiscard]] std::uint64_t PreparedGeneration() const noexcept override;
  [[nodiscard]] PerceptionAnswer Observe(const PerceptionGoal &goal,
                                         std::stop_token cancel) override;

  /// The adapter's side: the enable flag (published to the provider), the
  /// not-answering latch (read by State), and a Prepare or Recover, which
  /// clears the latch, retires the old provider's report (ForgetReport) and
  /// counts the prepared generation.
  void SetEnabled(bool enabled);
  /// The published flag remains latched. Admit no goals until startup finishes.
  void EnabledBeforeCamera() noexcept;
  /// Local admission only. Retirement must also work after ROS shutdown.
  void DisableForRetirement() noexcept;
  /// The provider process an Observe watches for its exit (OD-478 Q6); null
  /// while none runs. Set by the adapter at Prepare and Recover.
  void SetProvider(std::shared_ptr<IComponentProcess> provider);
  [[nodiscard]] bool NotAnswering() const noexcept;
  void Prepared() noexcept;
  /// Whether the provider reports the flag `enabled`: accepting with its
  /// server discovered (true), or no longer accepting (false). Never waits.
  [[nodiscard]] bool Reports(bool enabled) const;
  /// OD-477: the reason the provider reports its configuration invalid, or
  /// none. Never waits.
  [[nodiscard]] std::optional<std::string> ConfigurationInvalid() const;
  /// OD-478 (Q2): whether the current provider has reported its status.
  /// Never waits.
  [[nodiscard]] bool Reported() const;
  [[nodiscard]] bool AwaitingCamera() const;
  /// The link's report watch (IPerceptionActionLink::WatchReport). Never
  /// waits.
  void WatchReport(std::weak_ptr<const std::function<void()>> on_report);

 private:
  PerceptionSettings settings_;
  std::shared_ptr<IPerceptionActionLink> link_;
  std::shared_ptr<IPerceptionTransforms> transforms_;
  CameraStreams camera_streams_;
  mutable std::mutex mutex_;  // guards the four members below only
  enum class Enable { kDisabled, kNormal, kBeforeCamera };
  Enable enable_{Enable::kDisabled};
  bool not_answering_{};
  std::uint64_t prepared_generation_{};
  std::shared_ptr<IComponentProcess> provider_;
};

/// The component's state: no process → `not_prepared`; an exited provider
/// → `fault_process_exited` (Recover restarts it, detail `output_tail`); a
/// provider that did not answer within the observe time limit →
/// `fault_provider_not_answering` (Recover restarts it); a provider that
/// reports its configuration invalid → `perception_configuration_invalid`
/// with its reason (OD-478 Q3; Recover restarts it); else `enabled` while
/// the provider echoes acceptance or was enabled before camera startup,
/// `prepared` otherwise. Activity idle;
/// no streams on the Mock lane.
[[nodiscard]] core::ComponentState PerceptionComponentState(
    bool process_started, const std::optional<std::string> &exit_reason, core::ExternalText output_tail,
    bool not_answering, const std::optional<std::string> &configuration_invalid, bool enabled,
    std::int64_t now_ns);

/// The component's detail while Prepare or Recover builds its engines: the
/// builder's last line (display only).
inline constexpr std::string_view kPerceptionEngineBuildDetail = "engine_build";

/// The adapter: `prepare`/`recover` (re)start the provider (model load once)
/// disabled: a `container` row first has the starter build the missing
/// engines (each builder line shown as the detail `engine_build`), then
/// start the container; a `provider_launch` row starts the process. Prepare
/// and Recover then wait for the provider's first status report (OD-478 Q2:
/// normal status or waiting for the camera), exit or Stop, with no time limit;
/// a report of an invalid configuration fails them
/// `perception_configuration_invalid` (the provider keeps running and the
/// component faults, Q3).
/// `enable`/`disable` switch the enable flag and wait, on the action's
/// thread, until the provider reports it (accepting with its server
/// discovered, or no longer accepting). Enable also succeeds during camera
/// bootstrap without admitting observations. A provider exit or a Stop
/// interrupts the wait (no time limit, OD-214); an Enable that does not complete
/// withdraws its flag. An Enable while the provider reports its
/// configuration invalid fails `perception_configuration_invalid` with the
/// provider's reason (OD-477; the provider keeps running, Prepare or Recover
/// restarts it). Nothing retries. Every wait is woken by its events only
/// (E6, E7): the provider's report or a graph change (WatchReport), its exit
/// (IComponentProcess::watch_exit) and the Stop; it reads them only then.
class PerceptionComponentAdapter final : public core::IComponentAdapter, public IComponentProcessOwner {
 public:
  /// `starter`: required when the settings name a `container`.
  PerceptionComponentAdapter(std::string ros_namespace, ComponentProcessLauncher start_process,
                             std::shared_ptr<PerceptionRequests> requests,
                             std::shared_ptr<IContainerStarter> starter = {});

  [[nodiscard]] core::ComponentState State(std::int64_t now_ns) const override;
  [[nodiscard]] core::ActionResult Run(core::ComponentAction action,
                                       std::stop_token stop) override;
  [[nodiscard]] std::vector<core::Capability> capabilities() const override;
  [[nodiscard]] core::Result<void> RetireProcess() override;

 private:
  [[nodiscard]] core::Result<void> StopProcess(bool retiring);
  [[nodiscard]] std::unique_ptr<IComponentProcess> StartProvider(const std::stop_token &stop,
                                                                 core::ActionResult &result);

  std::string ros_namespace_;
  ComponentProcessLauncher start_process_;
  std::shared_ptr<PerceptionRequests> requests_;
  std::shared_ptr<IContainerStarter> starter_;
  mutable std::mutex mutex_;  // guards the members below only
  std::shared_ptr<IComponentProcess> process_;
  std::shared_ptr<const core::ErrorDTO> stop_failure_;  // cleared only after a successful Recover stop
  /// The engine builder's last line while a build runs; empty otherwise.
  std::string engine_build_;
};

}  // namespace manyforge::roboplan_backend
