#include <manyforge_roboplan/camera_component_adapter.hpp>

#include "component_process_stop_failure.hpp"

#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_link_schema/external_text.hpp>
#include <manyforge_roboplan/controller_launch_process.hpp>

#include <cmath>
#include <exception>
#include <stdexcept>
#include <utility>

namespace manyforge::roboplan_backend {
namespace {

using content_identity::CanonicalValue;

const CanonicalValue &setting(const CanonicalValue &row, const std::string_view name) {
  const auto *value = row.find_object_member(name);
  if (value == nullptr) throw std::invalid_argument("the camera has no " + std::string(name));
  return *value;
}

std::string text_setting(const CanonicalValue &row, const std::string_view name) {
  const auto &value = setting(row, name);
  if (!value.is_string())
    throw std::invalid_argument("the camera's " + std::string(name) + " must be text");
  return value.as_string();
}

// A lane row's topic is relative to the component's namespace; a Deployment
// topic (Isaac) is absolute already.
std::string absolute_topic(const CanonicalValue &topics, const std::string_view name,
                           const std::string_view ros_namespace) {
  auto topic = text_setting(topics, name);
  if (topic.empty()) throw std::invalid_argument("the camera's " + std::string(name) + " is empty");
  return topic.front() == '/' ? topic : std::string(ros_namespace) + "/" + topic;
}

core::ComponentStream Stream(const std::string_view id, const core::ComponentLifecycle lifecycle,
                             const std::optional<std::int64_t> &received_ns,
                             const std::int64_t budget_ns, const std::int64_t now_ns) {
  core::ComponentStream stream{std::string(id), core::StreamFreshness::kNone, std::nullopt};
  if (lifecycle != core::ComponentLifecycle::kPrepared &&
      lifecycle != core::ComponentLifecycle::kEnabled)
    return stream;
  if (received_ns) stream.age_ns = now_ns - *received_ns;
  stream.freshness = stream.age_ns && *stream.age_ns <= budget_ns ? core::StreamFreshness::kFresh
                                                                  : core::StreamFreshness::kStale;
  return stream;
}

}  // namespace

void CameraInfoArrival::Record(const std::int64_t now_ns, const std::int64_t budget_ns) noexcept {
  const auto previous = received_ns_.exchange(now_ns, std::memory_order_release);
  if (previous == INT64_MIN || now_ns - previous > budget_ns) core::NotifyComponentChange();
}

std::optional<std::int64_t> CameraInfoArrival::Last() const noexcept {
  const auto value = received_ns_.load(std::memory_order_acquire);
  return value == INT64_MIN ? std::nullopt : std::optional<std::int64_t>(value);
}

CameraSettings camera_settings(const CanonicalValue &row, const std::string_view ros_namespace) {
  if (!row.is_object()) throw std::invalid_argument("the camera's adapter row is not an object");
  if (ros_namespace.empty() || ros_namespace.front() != '/')
    throw std::invalid_argument("the camera needs an absolute namespace");
  CameraSettings settings;
  settings.lane = text_setting(row, "lane");
  settings.optical_frame = text_setting(row, "optical_frame");
  if (settings.lane != "real" && settings.lane != "isaac" && settings.lane != "mock")
    throw std::invalid_argument("the camera has no lane " + settings.lane);
  if (settings.lane == "mock") return settings;
  const auto &topics = setting(row, "topics");
  settings.topics = {absolute_topic(topics, "color_image", ros_namespace),
                     absolute_topic(topics, "color_camera_info", ros_namespace),
                     absolute_topic(topics, "depth_image", ros_namespace),
                     absolute_topic(topics, "depth_camera_info", ros_namespace)};
  const auto &budget = setting(row, "stream_budget_s");
  if (!budget.is_number() || !std::isfinite(budget.as_number()) || budget.as_number() <= 0.0)
    throw std::invalid_argument("the camera's stream_budget_s must be positive");
  settings.stream_budget_s = budget.as_number();
  if (settings.lane == "real") {
    std::optional<std::string> serial;
    if (row.find_object_member("serial") != nullptr) serial = text_setting(row, "serial");
    settings.driver = CameraDriverStart{setting(row, "container"), text_setting(row, "camera_model"),
                                        std::move(serial), std::string(ros_namespace),
                                        text_setting(row, "frame_prefix")};
  }
  return settings;
}

core::ComponentState CameraComponentState(const CameraSettings &settings,
                                          const core::ComponentLifecycle lifecycle,
                                          const std::optional<std::string> &exit_reason,
                                          core::ExternalText output_tail,
                                          const CameraStreamObservation &observed,
                                          const std::int64_t now_ns) {
  core::ComponentState state;
  state.observed_at_ns = now_ns;
  state.activity = core::ComponentActivity::kIdle;
  state.lifecycle = lifecycle;
  if (exit_reason) {
    state.lifecycle = core::ComponentLifecycle::kFault;
    core::Fault fault;
    fault.code = core::FaultCode::kProcessExited;
    fault.clearable = true;
    fault.operator_action = core::FaultOperatorAction::kRecover;
    fault.since_ns = now_ns;
    if (output_tail.text.empty()) output_tail.text = *exit_reason;
    fault.external_text = CutOutputTail(output_tail);
    state.fault = std::make_shared<const core::Fault>(std::move(fault));
  }
  if (settings.lane == "mock") return state;
  const auto budget_ns = settings.StreamBudgetNs();
  state.streams.push_back(
      Stream(kCameraColorStreamId, state.lifecycle, observed.color_received_ns, budget_ns, now_ns));
  state.streams.push_back(
      Stream(kCameraDepthStreamId, state.lifecycle, observed.depth_received_ns, budget_ns, now_ns));
  return state;
}

ContainerRequest handeye_container_request(std::string component_id, const CameraTopics &topics) {
  return {std::move(component_id),
          ContainerSpec{CanonicalValue(CanonicalValue::Object{
              {"image", CanonicalValue("manyforge-handeye:" MANYFORGE_RELEASE_VERSION)},
              {"template", CanonicalValue("handeye")}})},
          {{"camera_info_topic", CanonicalValue(topics.color_camera_info)},
           {"image_topic", CanonicalValue(topics.color_image)}}};
}

CameraComponentAdapter::CameraComponentAdapter(CameraSettings settings,
                                               CameraDriverLauncher start_driver,
                                               std::shared_ptr<ICameraStreamLink> link,
                                               HandEyeLauncher start_handeye)
    : settings_(std::move(settings)), start_driver_(std::move(start_driver)), link_(std::move(link)),
      start_handeye_(std::move(start_handeye)) {
  if ((settings_.lane == "real") != (start_driver_ != nullptr && settings_.driver.has_value()))
    throw std::invalid_argument("a camera starts a driver on the real lane only");
  if ((settings_.lane == "mock") != (link_ == nullptr))
    throw std::invalid_argument("a camera watches its topics on the real and isaac lanes only");
}

core::ComponentState CameraComponentAdapter::State(const std::int64_t now_ns) const {
  const auto observed = link_ ? link_->Observed() : CameraStreamObservation{};
  std::shared_ptr<const core::ErrorDTO> stop_failure;
  std::shared_ptr<IComponentProcess> driver;
  std::shared_ptr<IComponentProcess> session;
  core::ComponentLifecycle lifecycle{};
  {
    const std::lock_guard lock(mutex_);
    driver = driver_;
    session = handeye_;
    stop_failure = handeye_stop_failure_ ? handeye_stop_failure_ : stop_failure_;
    lifecycle = lifecycle_;
  }
  if (stop_failure) {
    auto state = CameraComponentState(settings_, core::ComponentLifecycle::kFault, std::nullopt,
                                      {}, observed, now_ns);
    state.fault = ProcessStopFault(*stop_failure, now_ns);
    return state;
  }
  // The driver is asked without the adapter's lock (it takes its own).
  auto exit_reason = driver ? driver->unexpected_exit() : std::nullopt;
  if (exit_reason) {
    // Only the current driver's exit counts: one that Prepare or Recover
    // replaced (and stopped) meanwhile reads as the current slot.
    const std::lock_guard lock(mutex_);
    if (driver_ != driver) {
      driver = driver_;
      lifecycle = lifecycle_;
      exit_reason.reset();
    }
  }
  auto state = CameraComponentState(settings_, lifecycle, exit_reason,
                                    exit_reason ? driver->output_tail() : core::ExternalText{}, observed, now_ns);
  if (exit_reason) WithExitVendorCode(state, *driver);
  if (const auto *service = dynamic_cast<const IHandEyeProcess *>(session.get())) {
    const auto progress = service->Progress();
    const auto exited = session->exited();
    {
      const std::lock_guard lock(mutex_);
      if (session != handeye_ || handeye_stop_failure_) return state;
    }
    if (exited) {
      state.details.push_back({"handeye_session", "exited"});
    } else if (!progress.port) {
      state.details.push_back({"handeye_session", "starting"});
    } else {
      state.details.push_back({"handeye_session", "running"});
      state.details.push_back({"handeye_status", progress.status});
      state.details.push_back({"handeye_revision", std::to_string(progress.revision)});
      if (state.lifecycle == core::ComponentLifecycle::kEnabled)
        state.endpoints.push_back({"handeye", "http://127.0.0.1:" + std::to_string(progress.port)});
    }
  }
  return state;
}

std::optional<std::int64_t> CameraComponentAdapter::NextStateChangeAt(
    const std::int64_t now_ns) const {
  if (!link_) return std::nullopt;
  std::shared_ptr<IComponentProcess> driver;
  {
    const std::lock_guard lock(mutex_);
    if (handeye_stop_failure_ || stop_failure_ ||
        (lifecycle_ != core::ComponentLifecycle::kPrepared &&
         lifecycle_ != core::ComponentLifecycle::kEnabled))
      return std::nullopt;
    driver = driver_;
  }
  if (driver && driver->exited()) return std::nullopt;
  // Stream() includes the last nanosecond of the budget. At an earlier
  // deadline a continuing stream simply supplies its latest arrival.
  const auto observed = link_->Observed();
  const auto budget = settings_.StreamBudgetNs();
  std::optional<std::int64_t> next;
  for (const auto received : {observed.color_received_ns, observed.depth_received_ns}) {
    if (!received || now_ns - *received > budget) continue;
    const auto expires = *received + budget + 1;
    if (!next || expires < *next) next = expires;
  }
  return next;
}

core::Result<void> CameraComponentAdapter::RetireProcess() {
  return StopProcess(/*retiring=*/true);
}

core::Result<void> CameraComponentAdapter::StopProcess(const bool retiring) {
  {
    const std::lock_guard lock(mutex_);
    if (retiring && handeye_stop_failure_) return core::Result<void>::Err(*handeye_stop_failure_);
    if (retiring && stop_failure_) return core::Result<void>::Err(*stop_failure_);
    if (retiring && !driver_ && !handeye_) return core::Result<void>::Ok();
    lifecycle_ = core::ComponentLifecycle::kNotPrepared;
  }
  // The session consumes the driver stream. Retire it first, including on
  // Isaac where the camera has no driver process of its own.
  if (retiring) {
    auto ended = StopOwnedProcess(mutex_, handeye_, handeye_stop_failure_);
    if (!ended.ok()) return ended;
  }
  return StopOwnedProcess(mutex_, driver_, stop_failure_);
}

core::ActionResult CameraComponentAdapter::Run(const core::ComponentAction action, std::stop_token stop) {
  core::ActionResult result;
  result.action = action;
  result.outcome = core::ActionOutcome::kSucceeded;
  const auto fail = [&](std::string code, std::string_view text = {}) {
    result.outcome = core::ActionOutcome::kFailed;
    core::ActionError error;
    error.code = std::move(code);
    if (!text.empty()) {
      const auto kept = link::CutToCeiling(text, link::kExternalTextBytes);
      error.external_text.emplace();
      error.external_text->text = kept.text;
      error.external_text->cut = kept.cut;
    }
    result.error = std::move(error);
  };
  const auto fail_stop = [&](const core::ErrorDTO &error) {
    result.outcome = core::ActionOutcome::kFailed;
    result.error = ProcessStopActionError(error);
  };
  const auto fail_start = [&](const ContainerStarterError &error) {
    fail("component_process_start_failed", error.detail());
    result.error->vendor_code = error.code();
    if (action == core::ComponentAction::kStartHandEyeCalibration &&
        (!error.output_tail().text.empty() || error.output_tail().cut))
      result.error->external_text = error.output_tail();
  };
  const auto start = [&](const auto &launch) -> std::shared_ptr<IComponentProcess> {
    try {
      return launch();
    } catch (const ContainerStarterError &error) {
      fail_start(error);
    } catch (const std::exception &error) {
      fail("component_process_start_failed", error.what());
    }
    return {};
  };
  const auto end_handeye = [&] {
    auto ended = StopOwnedProcess(mutex_, handeye_, handeye_stop_failure_);
    if (!ended.ok()) fail_stop(ended.error());
    return ended.ok();
  };
  std::shared_ptr<const core::ErrorDTO> session_failure;
  std::shared_ptr<const core::ErrorDTO> driver_failure;
  {
    const std::lock_guard lock(mutex_);
    session_failure = handeye_stop_failure_;
    driver_failure = stop_failure_;
  }
  if ((action == core::ComponentAction::kPrepare || action == core::ComponentAction::kEnable ||
       action == core::ComponentAction::kStartHandEyeCalibration ||
       action == core::ComponentAction::kEndHandEyeCalibration) && (session_failure || driver_failure)) {
    fail_stop(session_failure ? *session_failure : *driver_failure);
    return result;
  }
  switch (action) {
    case core::ComponentAction::kPrepare:
    case core::ComponentAction::kRecover: {
      // Only a failed session stop needs retrying. Ordinary driver recovery
      // preserves a healthy calibration session.
      if (session_failure && !end_handeye()) break;
      if (!settings_.driver) {
        const std::lock_guard lock(mutex_);
        lifecycle_ = core::ComponentLifecycle::kPrepared;
        break;
      }
      auto stopped = StopProcess(/*retiring=*/false);
      if (!stopped.ok()) {
        fail_stop(stopped.error());
        break;
      }
      if (auto started = start([&] { return start_driver_(*settings_.driver); })) {
        const std::lock_guard lock(mutex_);
        driver_ = std::move(started);
        lifecycle_ = core::ComponentLifecycle::kPrepared;
      }
      break;
    }
    case core::ComponentAction::kEndHandEyeCalibration:
      if (start_handeye_)
        end_handeye();
      else
        fail("component_action_unsupported");
      break;
    case core::ComponentAction::kStartHandEyeCalibration:
    case core::ComponentAction::kEnable:
    case core::ComponentAction::kDisable: {
      const bool calibrate = action == core::ComponentAction::kStartHandEyeCalibration;
      if (calibrate && !start_handeye_) {
        fail("component_action_unsupported");
        break;
      }
      const bool enable = action == core::ComponentAction::kEnable;
      std::shared_ptr<IComponentProcess> driver;
      std::shared_ptr<IComponentProcess> session;
      core::ComponentLifecycle lifecycle{};
      {
        const std::lock_guard lock(mutex_);
        driver = driver_;
        session = handeye_;
        lifecycle = lifecycle_;
      }
      // The driver is asked outside the adapter lock (it takes its own).
      const bool prepared = lifecycle != core::ComponentLifecycle::kNotPrepared &&
                            (!settings_.driver || (driver && !driver->exited()));
      if ((enable || calibrate) && !prepared) {
        fail("component_not_prepared");
        break;
      }
      if (calibrate) {
        if (lifecycle != core::ComponentLifecycle::kEnabled) {
          fail("component_not_enabled");
          break;
        }
        if (session && !session->exited()) break;
        // An exited container still owns its starter name until removed.
        if (session && !end_handeye()) break;
        session.reset();
        if (stop.stop_requested()) {
          fail("component_action_interrupted_by_stop");
          break;
        }
        if (auto started = start(start_handeye_)) {
          {
            const std::lock_guard lock(mutex_);
            handeye_ = started;
          }
          core::NotifyComponentChange();
          auto *service = dynamic_cast<IHandEyeProcess *>(started.get());
          try {
            if (!service)
              fail("component_process_start_failed", "missing hand-eye readiness channel");
            else if (!service->WaitReady(stop) || stop.stop_requested())
              fail("component_action_interrupted_by_stop");
            else
              break;
          } catch (const ContainerStarterError &error) {
            fail_start(error);
          } catch (const std::exception &error) {
            fail("component_process_start_failed", error.what());
          }
          // A handle exists even when readiness fails. Retain the exact
          // occurrence for Recover if its stop cannot be confirmed.
          end_handeye();
        }
        break;
      }
      const std::lock_guard lock(mutex_);
      if (driver_ != driver) {
        result.outcome = core::ActionOutcome::kUnknown;
        result.error.emplace();
        result.error->code = "component_action_outcome_unknown";
      } else if (lifecycle_ != core::ComponentLifecycle::kNotPrepared) {
        lifecycle_ = enable ? core::ComponentLifecycle::kEnabled : core::ComponentLifecycle::kPrepared;
      }
      break;
    }
    default:
      fail("component_action_unsupported");
      break;
  }
  return result;
}

std::vector<core::Capability> CameraComponentAdapter::capabilities() const {
  if (!start_handeye_) return {};
  return {core::Capability::kStartHandEyeCalibration, core::Capability::kEndHandEyeCalibration};
}

}  // namespace manyforge::roboplan_backend
