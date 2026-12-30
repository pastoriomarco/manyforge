#include <manyforge_roboplan/perception_component_adapter.hpp>

#include "component_process_stop_failure.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_link_schema/external_text.hpp>
#include <manyforge_roboplan/camera_component_adapter.hpp>
#include <manyforge_roboplan/controller_launch_artifacts.hpp>
#include <manyforge_roboplan/controller_launch_process.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <semaphore>
#include <stdexcept>
#include <utility>

namespace manyforge::roboplan_backend {
namespace {

/// The provider's configuration file: written whole, then renamed into
/// place (the provider only ever reads a complete file).
void WriteConfiguration(const PerceptionSettings &settings) {
  const std::filesystem::path path(settings.configuration_file);
  std::filesystem::create_directories(path.parent_path());
  const auto staged = path.string() + ".staged";
  {
    std::ofstream out(staged, std::ios::binary | std::ios::trunc);
    out << settings.configuration_json;
    if (!out.flush()) throw std::runtime_error("the perception configuration file couldn't be written");
  }
  std::filesystem::rename(staged, path);
}

using content_identity::CanonicalValue;

core::ExternalText BoundedExternalText(const std::string_view text) {
  const auto kept = link::CutToCeiling(text, link::kExternalTextBytes);
  core::ExternalText value;
  value.text = kept.text;
  value.cut = kept.cut;
  return value;
}

const CanonicalValue &setting(const CanonicalValue &row, const std::string_view name) {
  const auto *value = row.find_object_member(name);
  if (value == nullptr)
    throw std::invalid_argument("the perception component has no " + std::string(name));
  return *value;
}

std::string text(const CanonicalValue &value, const std::string_view name) {
  if (!value.is_string() || value.as_string().empty())
    throw std::invalid_argument("the perception component's " + std::string(name) +
                                " must be a non-empty string");
  return value.as_string();
}

std::uint32_t count(const CanonicalValue &value, const std::string_view name,
                    const double maximum) {
  if (!value.is_number() || std::floor(value.as_number()) != value.as_number() ||
      value.as_number() < 1.0 || value.as_number() > maximum)
    throw std::invalid_argument("the perception component's " + std::string(name) +
                                " is out of range");
  return static_cast<std::uint32_t>(value.as_number());
}

/// The referenced camera (OD-471 F5) with absolute topics: a relative topic
/// (the real lane's driver names) is in the camera component's namespace,
/// which only the host knows (one owner of the namespace rule); an absolute
/// one (Isaac) stays.
CanonicalValue camera_with_absolute_topics(const CanonicalValue &camera) {
  const auto *topics = camera.is_object() ? camera.find_object_member("topics") : nullptr;
  if (topics == nullptr) return camera;
  const auto *component = camera.find_object_member("component_id");
  if (component == nullptr || !topics->is_object())
    throw std::invalid_argument("the perception component's camera is malformed");
  const auto ros_namespace =
      controller_runtime_namespace(text(*component, "camera.component_id"));
  CanonicalValue::Object resolved;
  for (const auto &[name, topic] : topics->as_object()) {
    auto value = text(topic, "camera.topics." + name);
    resolved.emplace_back(name, CanonicalValue(value.front() == '/'
                                                   ? std::move(value)
                                                   : ros_namespace + "/" + value));
  }
  CanonicalValue::Object bound;
  for (const auto &[key, member] : camera.as_object())
    bound.emplace_back(key, key == "topics" ? CanonicalValue(std::move(resolved)) : member);
  return CanonicalValue(std::move(bound));
}

/// The provider's configuration: the merged row without the lane row's own
/// keys, its camera's topics absolute.
std::string configuration_json(const CanonicalValue &row) {
  CanonicalValue::Object configuration;
  for (const auto &[key, member] : row.as_object())
    if (key == "camera")
      configuration.emplace_back(key, camera_with_absolute_topics(member));
    else if (key != "adapter" && key != "provider_launch" && key != "container")
      configuration.emplace_back(key, member);
  return content_identity::canonical_json(CanonicalValue(std::move(configuration)));
}

/// One adapter action's wait for its provider (E6, E7): the provider's
/// report or a graph change (PerceptionRequests::WatchReport), its exit
/// (IComponentProcess::watch_exit) and a Stop each wake it, and `done`
/// re-reads the state only then, never periodically; it ends when `done`
/// does. The callbacks only count the event and notify (lock-free, never
/// waiting); the wait is the counter's atomic wait. The watches end when it
/// returns (it drops the one callback both hold).
template <class Done>
void WaitForProvider(PerceptionRequests &requests, IComponentProcess *process,
                     const std::stop_token &stop, const Done &done) {
  auto events = std::make_shared<std::atomic<std::uint32_t>>(0U);
  const auto wake = std::make_shared<const std::function<void()>>([events] {
    events->fetch_add(1U, std::memory_order_release);
    events->notify_one();
  });
  requests.WatchReport(wake);
  if (process != nullptr) process->watch_exit(wake);
  const std::stop_callback on_stop(stop, [&wake] { (*wake)(); });
  for (;;) {
    const auto seen = events->load(std::memory_order_acquire);
    if (done()) return;
    events->wait(seen, std::memory_order_acquire);
  }
}

}  // namespace

PerceptionSettings perception_settings(const CanonicalValue &row, std::string component_id,
                                       std::string lane, std::string cell_id,
                                       std::string cell_frame_id, std::string manager_run_root,
                                       std::string configuration_file) {
  if (!row.is_object())
    throw std::invalid_argument("the perception component's adapter row is not an object");
  PerceptionSettings settings;
  settings.component_id = std::move(component_id);
  settings.lane = std::move(lane);
  settings.cell_id = std::move(cell_id);
  settings.cell_frame_id = std::move(cell_frame_id);
  if (const auto *camera = row.find_object_member("camera"); camera && camera->is_object()) {
    const auto *id = camera->find_object_member("component_id");
    if (id && id->is_string()) settings.camera_component_id = id->as_string();
    const auto *frame = camera->find_object_member("optical_frame");
    if (frame && frame->is_string()) settings.camera_optical_frame = frame->as_string();
  }
  settings.manager_run_root = std::move(manager_run_root);
  settings.configuration_file = std::move(configuration_file);
  if (settings.component_id.empty() || settings.cell_id.empty() || settings.cell_frame_id.empty() ||
      settings.manager_run_root.empty() || settings.configuration_file.empty())
    throw std::invalid_argument(
        "the perception component needs its id, the cell, its frame, the Manager run root and "
        "its configuration file");
  // The provider: a process the host launches, or a container the starter
  // starts (spec 100 §6.7); exactly one.
  settings.container = container_spec(row);
  const auto *launch = row.find_object_member("provider_launch");
  if ((launch == nullptr) == !settings.container.has_value())
    throw std::invalid_argument(
        "the perception component's lane row names exactly one of provider_launch and container");
  if (launch != nullptr) {
    if (!launch->is_object())
      throw std::invalid_argument("the perception component's provider_launch is not an object");
    settings.provider_package = text(setting(*launch, "package"), "provider_launch.package");
    settings.provider_launch_file =
        text(setting(*launch, "launch_file"), "provider_launch.launch_file");
  }
  const auto &model = setting(row, "workpiece_model");
  if (!model.is_object())
    throw std::invalid_argument("the perception component's workpiece_model is not an object");
  settings.model_id = text(setting(model, "model_id"), "workpiece_model.model_id");
  settings.model_revision = text(setting(model, "model_revision"), "workpiece_model.model_revision");
  const auto &classes = setting(model, "class_names");
  if (!classes.is_array() || classes.as_array().empty())
    throw std::invalid_argument("the perception component's class_names must be a non-empty list");
  for (const auto &name : classes.as_array())
    settings.class_names.push_back(text(name, "workpiece_model.class_names[]"));
  // OD-469 P2-5: class → the one mesh that lists it (mesh index = position;
  // the compiler checked that every class is in exactly one mesh).
  const auto &meshes = setting(model, "meshes");
  if (!meshes.is_array() || meshes.as_array().empty())
    throw std::invalid_argument("the perception component's meshes must be a non-empty list");
  const auto no_mesh = static_cast<std::uint32_t>(meshes.as_array().size());
  settings.class_mesh.assign(settings.class_names.size(), no_mesh);
  for (std::size_t mesh = 0U; mesh < meshes.as_array().size(); ++mesh) {
    const auto &listed = setting(meshes.as_array()[mesh], "class_names");
    if (!listed.is_array())
      throw std::invalid_argument("the perception component's mesh class_names is not a list");
    for (const auto &name : listed.as_array()) {
      const auto found = std::find(settings.class_names.begin(), settings.class_names.end(),
                                   text(name, "workpiece_model.meshes[].class_names[]"));
      if (found == settings.class_names.end())
        throw std::invalid_argument("a mesh of the perception component lists an unknown class");
      settings.class_mesh[static_cast<std::size_t>(found - settings.class_names.begin())] =
          static_cast<std::uint32_t>(mesh);
    }
  }
  for (const auto mesh : settings.class_mesh)
    if (mesh == no_mesh)
      throw std::invalid_argument("a class of the perception component is in no mesh");
  // OD-472 X1: the provider's warm/refine cache, by the reuse policy sent in
  // every goal (the closed schema materializes its default `none`).
  const auto reuse = text(setting(row, "reuse_policy"), "reuse_policy");
  if (reuse == "none")
    settings.reuse_policy = PerceptionReusePolicy::kNone;
  else if (reuse == "refine")
    settings.reuse_policy = PerceptionReusePolicy::kRefine;
  else if (reuse == "reuse_and_refine")
    settings.reuse_policy = PerceptionReusePolicy::kReuseAndRefine;
  else
    throw std::invalid_argument("the perception component's reuse_policy is unknown: " + reuse);
  const auto policy = text(setting(row, "order_policy"), "order_policy");
  if (policy == "highest_first")
    settings.order_policy = PerceptionOrderPolicy::kHighestFirst;
  else if (policy == "best_score")
    settings.order_policy = PerceptionOrderPolicy::kBestScore;
  else
    throw std::invalid_argument("the perception component's order_policy is unknown: " + policy);
  settings.max_instances = count(setting(row, "max_instances"), "max_instances", 128.0);
  if (const auto *posed = row.find_object_member("max_posed_per_observation")) {
    settings.max_posed_per_observation =
        count(*posed, "max_posed_per_observation", settings.max_instances);
  }
  const auto &tolerance = setting(row, "failed_mark_match_tolerance_m");
  if (!tolerance.is_number() || !(tolerance.as_number() > 0.0) || tolerance.as_number() > 1.0)
    throw std::invalid_argument(
        "the perception component's failed_mark_match_tolerance_m is out of range");
  settings.failed_mark_match_tolerance_m = tolerance.as_number();
  // The closed schema materializes its default (spec 430 §3.2).
  const auto &limit = setting(row, "observe_time_limit_s");
  if (!limit.is_number() || limit.as_number() < 1.0 || limit.as_number() > 600.0)
    throw std::invalid_argument("the perception component's observe_time_limit_s is out of range");
  settings.observe_time_limit = std::chrono::nanoseconds(
      static_cast<std::int64_t>(std::llround(limit.as_number() * 1e9)));
  settings.configuration_json = configuration_json(row);
  return settings;
}

ComponentProcessCommand perception_provider_command(const PerceptionSettings &settings,
                                                    const std::string_view ros_namespace) {
  return {settings.provider_package,
          settings.provider_launch_file,
          {"namespace:=" + std::string(ros_namespace), "component_id:=" + settings.component_id,
           "cell_frame_id:=" + settings.cell_frame_id,
           "manager_run_root:=" + settings.manager_run_root,
           "configuration_file:=" + settings.configuration_file}};
}

void TransformInstances(const PerceptionTransform &transform,
                        std::vector<PerceivedInstance> &instances) noexcept {
  const auto &[qx, qy, qz, qw] = transform.rotation_xyzw;
  for (auto &instance : instances) {
    // p' = t + q p q*: v + 2w (u x v) + 2 u x (u x v), u = (qx, qy, qz).
    const auto &v = instance.position_m;
    const double cx = qy * v[2] - qz * v[1], cy = qz * v[0] - qx * v[2],
                 cz = qx * v[1] - qy * v[0];
    const double dx = qy * cz - qz * cy, dy = qz * cx - qx * cz, dz = qx * cy - qy * cx;
    instance.position_m = {transform.translation_m[0] + v[0] + 2.0 * (qw * cx + dx),
                           transform.translation_m[1] + v[1] + 2.0 * (qw * cy + dy),
                           transform.translation_m[2] + v[2] + 2.0 * (qw * cz + dz)};
    // q' = q * q_instance (Hamilton product, xyzw).
    const auto [bx, by, bz, bw] = instance.orientation_xyzw;
    instance.orientation_xyzw = {qw * bx + qx * bw + qy * bz - qz * by,
                                 qw * by - qx * bz + qy * bw + qz * bx,
                                 qw * bz + qx * by - qy * bx + qz * bw,
                                 qw * bw - qx * bx - qy * by - qz * bz};
  }
}

std::chrono::nanoseconds ObserveDeadline(const PerceptionSettings &settings,
                                         const PerceptionGoal &goal) noexcept {
  return settings.observe_time_limit + goal.work_budget.value_or(std::chrono::nanoseconds::zero());
}

// ---------------------------------------------------------------------------

PerceptionRequests::PerceptionRequests(PerceptionSettings settings,
                                       std::shared_ptr<IPerceptionActionLink> link,
                                       std::shared_ptr<IPerceptionTransforms> transforms,
                                       CameraStreams camera_streams)
    : settings_(std::move(settings)), link_(std::move(link)), transforms_(std::move(transforms)),
      camera_streams_(std::move(camera_streams)) {
  if (!link_ || !transforms_)
    throw std::invalid_argument(
        "the perception requests need the provider's action and the host's transforms");
}

PerceptionAvailability PerceptionRequests::Availability() const noexcept {
  Enable mode;
  {
    const std::lock_guard lock(mutex_);
    mode = enable_;
  }
  // Read the link outside the requests lock. Only an Enable acknowledged
  // during bootstrap can outlive its action before the server is ready.
  try {
    if (mode == Enable::kBeforeCamera) {
      if (link_->ConfigurationInvalid()) return {};
      return {true, !Reports(true)};
    }
    return {mode == Enable::kNormal && link_->Accepting(), link_->AwaitingCamera()};
  } catch (...) {
    return {};
  }
}

std::uint64_t PerceptionRequests::PreparedGeneration() const noexcept {
  const std::lock_guard lock(mutex_);
  return prepared_generation_;
}

bool PerceptionRequests::NotAnswering() const noexcept {
  const std::lock_guard lock(mutex_);
  return not_answering_;
}

void PerceptionRequests::Prepared() noexcept {
  // The old provider's latched report must not complete the next Enable
  // (outside this lock: the link has its own state).
  link_->ForgetReport();
  const std::lock_guard lock(mutex_);
  not_answering_ = false;
  ++prepared_generation_;
}

void PerceptionRequests::SetEnabled(const bool enabled) {
  // Published outside the lock (a ROS call).
  link_->SetEnabled(enabled);
  const std::lock_guard lock(mutex_);
  enable_ = enabled ? Enable::kNormal : Enable::kDisabled;
}

void PerceptionRequests::EnabledBeforeCamera() noexcept {
  {
    const std::lock_guard lock(mutex_);
    enable_ = Enable::kBeforeCamera;
  }
  core::NotifyComponentChange();
}

void PerceptionRequests::DisableForRetirement() noexcept {
  const std::lock_guard lock(mutex_);
  enable_ = Enable::kDisabled;
}

bool PerceptionRequests::Reports(const bool enabled) const {
  // The link's reads, without this lock (the link has its own).
  if (!enabled) return !link_->Accepting();
  return link_->Accepting() && link_->ServerReady();
}

std::optional<std::string> PerceptionRequests::ConfigurationInvalid() const {
  // The link's read, without this lock (the link has its own).
  return link_->ConfigurationInvalid();
}

bool PerceptionRequests::Reported() const {
  // The link's read, without this lock (the link has its own).
  return link_->Reported();
}

bool PerceptionRequests::AwaitingCamera() const {
  return link_->AwaitingCamera();
}

void PerceptionRequests::WatchReport(std::weak_ptr<const std::function<void()>> on_report) {
  // The link's watch, without this lock (the link holds it lock-free).
  link_->WatchReport(std::move(on_report));
}

void PerceptionRequests::SetProvider(std::shared_ptr<IComponentProcess> provider) {
  std::shared_ptr<IComponentProcess> previous;
  const std::lock_guard lock(mutex_);
  previous = std::exchange(provider_, std::move(provider));
  // `previous` is released after the lock (declared before the guard).
}

PerceptionAnswer PerceptionRequests::Observe(const PerceptionGoal &goal,
                                             const std::stop_token cancel) {
  // Single-shot, lock-free hand-offs from the ROS callbacks (no lock in a
  // ROS callback, OD-111): the first value is written, then published by its
  // `ready` (release), then the semaphore wakes the waiter. Each of the
  // capture, answer, transform, cancel and provider exit releases it at most once.
  struct Slot {
    std::counting_semaphore<5> wake{0};
    std::atomic<bool> capture_claimed{false};
    std::atomic<bool> capture_ready{false};
    PerceptionCapture capture;
    std::atomic<bool> answer_claimed{false};
    std::atomic<bool> answer_ready{false};
    PerceptionAnswer answer;
    std::atomic<bool> transform_claimed{false};
    std::atomic<bool> transform_ready{false};
    /// The transform, or none when it never can be had.
    std::optional<PerceptionTransform> transform;
    std::atomic<bool> cancelled{false};
    std::atomic<bool> exit_woken{false};
  };
  auto slot = std::make_shared<Slot>();
  std::shared_ptr<IComponentProcess> provider;
  {
    const std::lock_guard lock(mutex_);
    provider = provider_;
  }
  const auto deadline = std::chrono::steady_clock::now() + ObserveDeadline(settings_, goal);
  // Until `done` holds or the deadline passes (a wake for another event
  // only re-checks).
  const auto wait_until = [&slot, deadline](const auto &done) {
    while (!done())
      if (!slot->wake.try_acquire_until(deadline)) return done();
    return true;
  };
  // OD-611: only the Observe pool worker starts a TF lookup. The result
  // can outlive the buffer history. Keep one exact transform with this goal.
  std::unique_ptr<IPerceptionTransformWait> wait;
  bool lookup_started = false;
  const auto start_lookup = [&](const PerceptionCapture &capture) {
    lookup_started = true;
    wait = transforms_->AwaitTransform(
        settings_.cell_frame_id, capture.frame_id, capture.stamp_ns,
        [slot](std::optional<PerceptionTransform> transform) {
          if (slot->transform_claimed.exchange(true, std::memory_order_acq_rel)) return;
          slot->transform = transform;
          slot->transform_ready.store(true, std::memory_order_release);
          slot->wake.release();
        });
  };
  const auto cancel_lookup = [&] {
    if (wait && !slot->transform_ready.load(std::memory_order_acquire)) wait->Cancel();
  };
  // OD-478 (Q6): the answer wait also ends when the provider exits. Its
  // process monitor wakes the wait (IComponentProcess::watch_exit, E6); the
  // exit is read only then, with the process's own lock, never this one.
  bool provider_exited = false;
  const auto wait_for_answer = [&] {
    for (;;) {
      if (slot->answer_ready.load(std::memory_order_acquire)) return true;
      if (slot->exit_woken.load(std::memory_order_acquire) && provider->exited()) {
        provider_exited = true;
        return false;
      }
      if (!lookup_started && slot->capture_ready.load(std::memory_order_acquire) &&
          !slot->cancelled.load(std::memory_order_acquire) && !settings_.camera_optical_frame.empty() &&
          slot->capture.frame_id == settings_.camera_optical_frame)
        start_lookup(slot->capture);
      if (!slot->wake.try_acquire_until(deadline))
        return slot->answer_ready.load(std::memory_order_acquire);
    }
  };
  auto handle = link_->Send(goal, [slot](PerceptionAnswer answer) {
    if (slot->answer_claimed.exchange(true, std::memory_order_acq_rel)) return;
    slot->answer = std::move(answer);
    slot->answer_ready.store(true, std::memory_order_release);
    slot->wake.release();
  }, [slot](PerceptionCapture capture) {
    if (slot->capture_claimed.exchange(true, std::memory_order_acq_rel)) return;
    slot->capture = std::move(capture);
    slot->capture_ready.store(true, std::memory_order_release);
    slot->wake.release();
  });
  // Held for this Observe: dropping it ends the watch.
  std::shared_ptr<const std::function<void()>> exit_watch;
  if (provider) {
    exit_watch = std::make_shared<const std::function<void()>>([slot] {
      if (!slot->exit_woken.exchange(true, std::memory_order_acq_rel)) slot->wake.release();
    });
    provider->watch_exit(exit_watch);
  }
  // A cancel asks the provider (never waits) and ends a transform wait; the
  // wait for the provider's answer goes on (its answer follows).
  std::optional<std::stop_callback<std::function<void()>>> on_cancel;
  on_cancel.emplace(cancel, std::function<void()>([slot, raw = handle.get()] {
    if (raw != nullptr) raw->Cancel();
    if (!slot->cancelled.exchange(true, std::memory_order_acq_rel)) slot->wake.release();
  }));
  // Only the time limit (OD-466 (2)) or the provider's exit (OD-478 Q6)
  // ends this wait without an answer; the cancel does not.
  if (!wait_for_answer()) {
    // At expiry take one observation before cancellation can change the
    // stream. The camera owns the age calculation and its exact boundary.
    const bool stale = !provider_exited && camera_streams_ &&
        std::ranges::any_of(camera_streams_(settings_.camera_component_id), [](const auto &stream) {
          return (stream.stream_id == kCameraColorStreamId || stream.stream_id == kCameraDepthStreamId) &&
                 stream.freshness == core::StreamFreshness::kStale;
        });
    on_cancel.reset();
    if (handle) handle->Cancel();
    cancel_lookup();
    if (provider_exited) {
      PerceptionAnswer answer;
      answer.outcome = PerceptionOutcome::kProviderExited;
      return answer;
    }
    if (stale) {
      PerceptionAnswer answer;
      answer.outcome = PerceptionOutcome::kFailed;
      answer.reason = kNoFreshCapture;
      return answer;
    }
    {
      const std::lock_guard latch(mutex_);
      not_answering_ = true;
    }
    core::NotifyComponentChange();
    PerceptionAnswer answer;
    answer.outcome = PerceptionOutcome::kNotAnswering;
    return answer;
  }
  auto answer = std::move(slot->answer);
  const bool posed = !answer.posed.empty() && (answer.outcome == PerceptionOutcome::kComplete ||
                                               answer.outcome == PerceptionOutcome::kPartial);
  // A retained TF listener can still resolve a removed camera's frame.
  // Only the currently bound optical frame may supply poses.
  const bool cancelled_before_tf = slot->cancelled.load(std::memory_order_acquire);
  if (!posed || cancelled_before_tf || settings_.camera_optical_frame.empty() ||
      answer.capture.frame_id != settings_.camera_optical_frame ||
      (slot->capture_ready.load(std::memory_order_acquire) && slot->capture != answer.capture)) {
    on_cancel.reset();
    cancel_lookup();
    if (posed) {
      answer.outcome = cancelled_before_tf ? PerceptionOutcome::kCancelled
                                           : PerceptionOutcome::kPoseNotInCellFrame;
      answer.reason = 0U;
      answer.posed.clear();
    }
    return answer;
  }
  // OD-469 P2-1: `cell ← capture frame` at the capture stamp, awaited
  // within what is left of the same deadline (OD-466, C11); never the latest
  // transform.
  if (!lookup_started) start_lookup(answer.capture);
  static_cast<void>(wait_until([&slot] {
    return slot->transform_ready.load(std::memory_order_acquire) ||
           slot->cancelled.load(std::memory_order_acquire);
  }));
  const bool arrived = slot->transform_ready.load(std::memory_order_acquire);
  const bool cancelled = slot->cancelled.load(std::memory_order_acquire);
  std::optional<PerceptionTransform> transform;
  if (arrived) transform = slot->transform;
  on_cancel.reset();
  if (!arrived) cancel_lookup();
  if (cancelled) {
    answer.outcome = PerceptionOutcome::kCancelled;
    answer.reason = 0U;
    answer.posed.clear();
    return answer;
  }
  if (!transform) {
    answer.outcome = PerceptionOutcome::kPoseNotInCellFrame;
    answer.reason = 0U;
    answer.posed.clear();
    return answer;
  }
  TransformInstances(*transform, answer.posed);
  return answer;
}

// ---------------------------------------------------------------------------

core::ComponentState PerceptionComponentState(
    const bool process_started, const std::optional<std::string> &exit_reason,
    core::ExternalText output_tail, const bool not_answering,
    const std::optional<std::string> &configuration_invalid, const bool enabled,
    const std::int64_t now_ns) {
  core::ComponentState state;
  state.observed_at_ns = now_ns;
  state.activity = core::ComponentActivity::kIdle;
  if (!process_started) {
    state.lifecycle = core::ComponentLifecycle::kNotPrepared;
  } else if (exit_reason || not_answering || configuration_invalid) {
    state.lifecycle = core::ComponentLifecycle::kFault;
    core::Fault fault;
    fault.clearable = true;
    fault.operator_action = core::FaultOperatorAction::kRecover;
    fault.since_ns = now_ns;
    if (exit_reason) {
      fault.code = core::FaultCode::kProcessExited;
      if (output_tail.text.empty()) output_tail.text = *exit_reason;
      fault.external_text = CutOutputTail(output_tail);
    } else if (not_answering) {
      fault.code = core::FaultCode::kProviderNotAnswering;
    } else {
      fault.code = core::FaultCode::kConfigurationInvalid;
      fault.external_text = BoundedExternalText(*configuration_invalid);
    }
    state.fault = std::make_shared<const core::Fault>(std::move(fault));
  } else {
    state.lifecycle = enabled ? core::ComponentLifecycle::kEnabled : core::ComponentLifecycle::kPrepared;
  }
  return state;
}

PerceptionComponentAdapter::PerceptionComponentAdapter(std::string ros_namespace,
                                                       ComponentProcessLauncher start_process,
                                                       std::shared_ptr<PerceptionRequests> requests,
                                                       std::shared_ptr<IContainerStarter> starter)
    : ros_namespace_(std::move(ros_namespace)),
      start_process_(std::move(start_process)),
      requests_(std::move(requests)),
      starter_(std::move(starter)) {
  if (!start_process_ || !requests_ || ros_namespace_.empty())
    throw std::invalid_argument(
        "the perception component needs a process launcher, its requests and a namespace");
  if (requests_->Settings().container && !starter_)
    throw std::invalid_argument("a perception container needs the container starter");
}

core::ComponentState PerceptionComponentAdapter::State(const std::int64_t now_ns) const {
  std::shared_ptr<const core::ErrorDTO> stop_failure;
  std::shared_ptr<IComponentProcess> process;
  std::string engine_build;
  {
    const std::lock_guard lock(mutex_);
    process = process_;
    stop_failure = stop_failure_;
    engine_build = engine_build_;
  }
  if (stop_failure) {
    core::ComponentState state;
    state.observed_at_ns = now_ns;
    state.activity = core::ComponentActivity::kIdle;
    state.lifecycle = core::ComponentLifecycle::kFault;
    state.fault = ProcessStopFault(*stop_failure, now_ns);
    return state;
  }
  // The process is read without the adapter's lock (it takes its own).
  auto exit_reason = process ? process->unexpected_exit() : std::nullopt;
  if (exit_reason) {
    // Only the current process's exit counts: one that Prepare or Recover
    // replaced meanwhile reads as the current slot.
    const std::lock_guard lock(mutex_);
    if (process_ != process) {
      process = process_;
      exit_reason.reset();
    }
  }
  const auto availability = requests_->Availability();
  auto state = PerceptionComponentState(
      process != nullptr, exit_reason, exit_reason ? process->output_tail() : core::ExternalText{},
      requests_->NotAnswering(), process ? requests_->ConfigurationInvalid() : std::nullopt,
      availability.enabled, now_ns);
  if (exit_reason) WithExitVendorCode(state, *process);
  if (process && !state.fault && availability.camera_unavailable)
    state.reason = core::ComponentStateReason{"perception_camera_unavailable"};
  if (!engine_build.empty())
    state.details.push_back({std::string(kPerceptionEngineBuildDetail), std::move(engine_build)});
  return state;
}

std::unique_ptr<IComponentProcess> PerceptionComponentAdapter::StartProvider(
    const std::stop_token &stop, core::ActionResult &result) {
  const auto &settings = requests_->Settings();
  if (!settings.container) {
    WriteConfiguration(settings);
    return start_process_(perception_provider_command(settings, ros_namespace_));
  }
  // OD-344, plan §4.3: the starter builds the missing engines (the builder
  // skips cached ones), then starts the provider's container. Both calls
  // run on this (the action's) thread, outside the adapter lock; the
  // builder's lines come on the starter client's thread and only set the
  // detail.
  ContainerRequest request{settings.component_id,
                           *settings.container,
                           {{"configuration", CanonicalValue(settings.configuration_json)}}};
  const bool built = starter_->BuildEngines(
      request,
      [this](std::string line) {
        {
          const std::lock_guard lock(mutex_);
          engine_build_ = std::move(line);
        }
        core::NotifyComponentChange();
      },
      stop);
  {
    const std::lock_guard lock(mutex_);
    engine_build_.clear();
  }
  core::NotifyComponentChange();
  if (!built) {
    result.outcome = core::ActionOutcome::kFailed;
    result.error.emplace();
    result.error->code = "component_action_interrupted_by_stop";
    return nullptr;
  }
  request.values.emplace_back("ros_namespace", CanonicalValue(ros_namespace_));
  return starter_->Start(request);
}

core::Result<void> PerceptionComponentAdapter::RetireProcess() {
  return StopProcess(/*retiring=*/true);
}

core::Result<void> PerceptionComponentAdapter::StopProcess(const bool retiring) {
  {
    const std::lock_guard lock(mutex_);
    if (retiring && stop_failure_) return core::Result<void>::Err(*stop_failure_);
    if (retiring && !process_) return core::Result<void>::Ok();
  }
  if (retiring)
    requests_->DisableForRetirement();
  else
    requests_->SetEnabled(false);
  auto stopped = StopOwnedProcess(mutex_, process_, stop_failure_);
  if (stopped.ok()) requests_->SetProvider(nullptr);
  return stopped;
}

core::ActionResult PerceptionComponentAdapter::Run(const core::ComponentAction action,
                                                   const std::stop_token stop) {
  core::ActionResult result;
  result.action = action;
  result.outcome = core::ActionOutcome::kSucceeded;
  const auto fail = [&](std::string code, std::string_view text = {}) {
    result.outcome = core::ActionOutcome::kFailed;
    core::ActionError error;
    error.code = std::move(code);
    if (!text.empty()) {
      error.external_text = BoundedExternalText(text);
    }
    result.error = std::move(error);
  };
  const auto fail_stop = [&](const core::ErrorDTO &error) {
    result.outcome = core::ActionOutcome::kFailed;
    result.error = ProcessStopActionError(error);
  };
  if (action == core::ComponentAction::kPrepare || action == core::ComponentAction::kEnable) {
    std::shared_ptr<const core::ErrorDTO> failure;
    {
      const std::lock_guard lock(mutex_);
      failure = stop_failure_;
    }
    if (failure) {
      fail_stop(*failure);
      return result;
    }
  }
  switch (action) {
    case core::ComponentAction::kPrepare:
    case core::ComponentAction::kRecover: {
      // OD-466 (8): the provider starts at Prepare (its model loads once),
      // disabled; Recover restarts it, which also clears a not-answering
      // fault.
      auto stopped = StopProcess(/*retiring=*/false);
      if (!stopped.ok()) {
        fail_stop(stopped.error());
        break;
      }
      std::shared_ptr<IComponentProcess> started;
      try {
        // A Recover clears the not-answering fault; the element reads its
        // observation start from the scene again (OD-465 (7)).
        requests_->Prepared();
        started = StartProvider(stop, result);
        requests_->SetProvider(started);
        const std::lock_guard lock(mutex_);
        process_ = started;
      } catch (const ContainerStarterError &error) {
        {
          const std::lock_guard lock(mutex_);
          engine_build_.clear();
        }
        core::NotifyComponentChange();
        fail("component_process_start_failed");
        result.error->vendor_code = error.code();
        // ActionError has one bounded outside-text field. Preserve the
        // builder's exit status together with its retained diagnostic.
        const auto &tail = error.output_tail();
        if (!error.detail().empty() || !tail.text.empty() || tail.cut) {
          auto detail = error.detail();
          if (!detail.empty() && !tail.text.empty()) detail += '\n';
          auto text = BoundedExternalText(detail + tail.text);
          text.cut = text.cut || tail.cut;
          result.error->external_text = std::move(text);
        }
      } catch (const std::exception &error) {
        fail("component_process_start_failed", error.what());
      }
      if (!started) break;
      // A latched AWAITING_CAMERA may have preceded process adoption.
      core::NotifyComponentChange();
      // A live provider waiting for the camera is prepared. Its sequencer
      // reports readiness or a configuration fault on the same status link.
      WaitForProvider(*requests_, started.get(), stop, [&] {
        if (auto reason = requests_->ConfigurationInvalid()) {
          fail("perception_configuration_invalid", *reason);
          return true;
        }
        if (requests_->Reported()) return true;
        if (stop.stop_requested()) {
          fail("component_action_interrupted_by_stop");
          return true;
        }
        if (started->exited()) {
          fail("component_action_result_not_observed");
          return true;
        }
        return requests_->AwaitingCamera();
      });
      break;
    }
    case core::ComponentAction::kEnable:
    case core::ComponentAction::kDisable: {
      const bool enable = action == core::ComponentAction::kEnable;
      std::shared_ptr<IComponentProcess> process;
      {
        const std::lock_guard lock(mutex_);
        process = process_;
      }
      if (enable && (!process || process->exited())) {
        fail("component_not_prepared");
        break;
      }
      requests_->SetEnabled(enable);
      // Wait for the provider's report on this (the action's) thread, with
      // no time limit (OD-214, OD-240), as the assistant does: the action
      // stays visible as running and ends on the report, the provider's
      // exit or a Stop, each an event that wakes it.
      WaitForProvider(*requests_, process.get(), stop, [&] {
        if (requests_->Reports(enable)) return true;
        // OD-477: a provider that found its configuration invalid never
        // accepts; it keeps running until Prepare or Recover restarts it.
        if (enable) {
          if (auto reason = requests_->ConfigurationInvalid()) {
            fail("perception_configuration_invalid", *reason);
            return true;
          }
        }
        if (stop.stop_requested()) {
          fail("component_action_interrupted_by_stop");
          return true;
        }
        if (!process || process->exited()) {
          fail("component_action_result_not_observed");
          return true;
        }
        if (enable && requests_->AwaitingCamera()) {
          requests_->EnabledBeforeCamera();
          return true;
        }
        return false;
      });
      // An Enable that did not complete withdraws its flag.
      if (enable && result.outcome != core::ActionOutcome::kSucceeded) requests_->SetEnabled(false);
      break;
    }
    default:
      fail("component_action_unsupported");
      break;
  }
  return result;
}

std::vector<core::Capability> PerceptionComponentAdapter::capabilities() const { return {}; }

}  // namespace manyforge::roboplan_backend
