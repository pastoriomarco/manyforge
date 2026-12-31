#include <manyforge_roboplan/pointcloud_source_adapter.hpp>
#include <manyforge_roboplan/controller_launch_process.hpp>

#include "component_process_stop_failure.hpp"

#include <cmath>
#include <exception>
#include <sstream>
#include <stdexcept>
#include <utility>

#include <manyforge_link_schema/external_text.hpp>
#include <manyforge_core/types/typed_error.hpp>

namespace manyforge::roboplan_backend {
namespace {

using content_identity::CanonicalValue;

const CanonicalValue &setting(const CanonicalValue &row, const std::string_view name) {
  const auto *value = row.find_object_member(name);
  if (value == nullptr)
    throw std::invalid_argument("the point-cloud source has no " + std::string(name));
  return *value;
}

std::string text_setting(const CanonicalValue &row, const std::string_view name) {
  const auto &value = setting(row, name);
  if (!value.is_string() || value.as_string().empty() ||
      value.as_string().find_first_of(" \t\r\n") != std::string::npos)
    throw std::invalid_argument("the point-cloud source's " + std::string(name) +
                                " must be a name without spaces");
  return value.as_string();
}

double number_setting(const CanonicalValue &row, const std::string_view name, const double minimum,
                      const double maximum) {
  const auto &value = setting(row, name);
  if (!value.is_number() || !std::isfinite(value.as_number()) || value.as_number() < minimum ||
      value.as_number() > maximum) {
    std::ostringstream message;
    message << "the point-cloud source's " << name << " must be in [" << minimum << ", "
            << maximum << "]";
    throw std::invalid_argument(message.str());
  }
  return value.as_number();
}

}  // namespace

PointCloudSourceSettings pointcloud_source_settings(const CanonicalValue &row) {
  if (!row.is_object())
    throw std::invalid_argument("the point-cloud source's adapter row is not an object");
  PointCloudSourceSettings settings;
  settings.topic = text_setting(row, "topic");
  if (settings.topic.front() != '/')
    throw std::invalid_argument("the point-cloud source's topic must be absolute");
  settings.source_frame_id = text_setting(row, "source_frame_id");
  // The bridge's own bounds (pointcloud_observer_bridge.py).
  const auto max_points = number_setting(row, "max_points", 1.0, 200'000.0);
  if (max_points != std::floor(max_points))
    throw std::invalid_argument("the point-cloud source's max_points must be an integer");
  settings.max_points = static_cast<std::int64_t>(max_points);
  settings.minimum_period_s = number_setting(row, "minimum_period_s", 0.0, 10.0);
  settings.stream_budget_s = number_setting(row, "stream_budget_s", 0.001, 60.0);
  const bool switched = row.find_object_member("switch_node") != nullptr;
  if (switched != (row.find_object_member("switch_parameter") != nullptr))
    throw std::invalid_argument(
        "the point-cloud source's switch_node and switch_parameter are set together");
  if (switched) {
    settings.switch_node = text_setting(row, "switch_node");
    if (settings.switch_node.front() != '/')
      throw std::invalid_argument("the point-cloud source's switch_node must be absolute");
    settings.switch_parameter = text_setting(row, "switch_parameter");
  }
  return settings;
}

ComponentProcessCommand pointcloud_bridge_command(const PointCloudSourceSettings &settings,
                                                  const std::string_view ros_namespace,
                                                  const std::string_view cell_id) {
  std::ostringstream minimum_period;
  minimum_period << settings.minimum_period_s;
  ComponentProcessCommand command{
      "manyforge_ros_bringup",
      "pointcloud_source.launch.py",
      {"namespace:=" + std::string(ros_namespace), "topic:=" + settings.topic,
       "source_frame_id:=" + settings.source_frame_id, "cell_id:=" + std::string(cell_id),
       "max_points:=" + std::to_string(settings.max_points),
       "minimum_period_s:=" + minimum_period.str()}};
  if (!settings.switch_node.empty()) {
    command.arguments.push_back("switch_node:=" + settings.switch_node);
    command.arguments.push_back("switch_parameter:=" + settings.switch_parameter);
  }
  return command;
}

core::ComponentState PointCloudSourceState(const bool process_started,
                                           const std::optional<std::string> &exit_reason,
                                           const core::ExternalText &output_tail,
                                           const bool forwarding,
                                           const PointCloudBridgeObservation &observed,
                                           const std::int64_t stream_budget_ns,
                                           const std::int64_t now_ns) {
  core::ComponentState state;
  state.observed_at_ns = now_ns;
  state.activity = core::ComponentActivity::kIdle;
  core::ComponentStream stream{std::string(kPointCloudStreamId), core::StreamFreshness::kNone,
                               std::nullopt};
  if (!process_started) {
    state.lifecycle = core::ComponentLifecycle::kNotPrepared;
  } else if (exit_reason) {
    state.lifecycle = core::ComponentLifecycle::kFault;
    core::Fault fault;
    fault.code = core::FaultCode::kProcessExited;
    fault.clearable = true;
    fault.operator_action = core::FaultOperatorAction::kRecover;
    fault.since_ns = now_ns;
    // The fault's one bounded outside text (C19): the exited bridge's last
    // output lines, or why it exited (status or signal) when it printed
    // nothing.
    // `cut` also marks output the tail left out.
    core::ExternalText tail = output_tail;
    if (tail.text.empty()) tail.text = *exit_reason;
    fault.external_text = CutOutputTail(tail);
    state.fault = std::make_shared<const core::Fault>(std::move(fault));
  } else {
    state.lifecycle =
        forwarding ? core::ComponentLifecycle::kEnabled : core::ComponentLifecycle::kPrepared;
    if (observed.watching) {
      if (observed.last_received_ns) stream.age_ns = now_ns - *observed.last_received_ns;
      stream.freshness = stream.age_ns && *stream.age_ns <= stream_budget_ns
                             ? core::StreamFreshness::kFresh
                             : core::StreamFreshness::kStale;
    }
  }
  state.streams.push_back(std::move(stream));
  return state;
}

PointCloudSourceAdapter::PointCloudSourceAdapter(PointCloudSourceSettings settings,
                                                 std::string ros_namespace, std::string cell_id,
                                                 ComponentProcessLauncher start_process,
                                                 std::shared_ptr<IPointCloudBridgeLink> link)
    : settings_(std::move(settings)),
      ros_namespace_(std::move(ros_namespace)),
      cell_id_(std::move(cell_id)),
      start_process_(std::move(start_process)),
      link_(std::move(link)) {
  if (!start_process_ || !link_ || ros_namespace_.empty() || cell_id_.empty())
    throw std::invalid_argument(
        "the point-cloud source needs a process launcher, its bridge, a namespace and a cell");
}

core::ComponentState PointCloudSourceAdapter::State(const std::int64_t now_ns) const {
  const auto observed = link_->Observed();
  std::shared_ptr<IComponentProcess> process;
  std::shared_ptr<const core::ErrorDTO> stop_failure;
  bool forwarding{};
  {
    const std::lock_guard lock(mutex_);
    process = process_;
    stop_failure = stop_failure_;
    forwarding = forwarding_;
  }
  // The process is read without the adapter's lock (it takes its own).
  auto exit_reason = process && !stop_failure ? process->unexpected_exit() : std::nullopt;
  if (!stop_failure) {
    // An exit is reported only for the current process: one that Prepare or
    // Recover replaced (and stopped) meanwhile reads as the current slot.
    const std::lock_guard lock(mutex_);
    if (process_ != process) {
      process = process_;
      forwarding = forwarding_;
      exit_reason.reset();
    }
    stop_failure = stop_failure_;
    if (stop_failure) exit_reason.reset();
  }
  auto state = PointCloudSourceState(
      process != nullptr, exit_reason, exit_reason ? process->output_tail() : core::ExternalText(),
      forwarding, observed, static_cast<std::int64_t>(settings_.stream_budget_s * 1e9), now_ns);
  if (stop_failure) {
    state.lifecycle = core::ComponentLifecycle::kFault;
    state.fault = ProcessStopFault(*stop_failure, now_ns);
  }
  return state;
}

std::optional<std::int64_t> PointCloudSourceAdapter::NextStateChangeAt(
    const std::int64_t now_ns) const {
  const auto observed = link_->Observed();
  const auto budget = static_cast<std::int64_t>(settings_.stream_budget_s * 1e9);
  if (!observed.watching || !observed.last_received_ns ||
      now_ns - *observed.last_received_ns > budget)
    return std::nullopt;
  return *observed.last_received_ns + budget + 1;
}

core::Result<void> PointCloudSourceAdapter::RetireProcess() {
  return StopProcess(/*retiring=*/true);
}

core::Result<void> PointCloudSourceAdapter::StopProcess(const bool retiring) {
  {
    const std::lock_guard lock(mutex_);
    if (retiring && stop_failure_) return core::Result<void>::Err(*stop_failure_);
    if (retiring && !process_) return core::Result<void>::Ok();
    forwarding_ = false;
  }
  if (!retiring) link_->SetForwarding(false);
  return StopOwnedProcess(mutex_, process_, stop_failure_);
}

core::ActionResult PointCloudSourceAdapter::Run(const core::ComponentAction action,
                                                std::stop_token) {
  core::ActionResult result;
  result.action = action;
  result.outcome = core::ActionOutcome::kSucceeded;
  const auto fail = [&](std::string code) {
    result.outcome = core::ActionOutcome::kFailed;
    result.error =
        core::ActionError{std::move(code), std::nullopt, std::nullopt, std::nullopt, {}};
  };
  const auto fail_on_outside_text = [&](std::string code, const std::string_view text) {
    const auto kept = link::CutToCeiling(text, link::kExternalTextBytes);
    core::ExternalText outside;
    outside.text = std::string(kept.text);
    outside.cut = kept.cut;
    result.outcome = core::ActionOutcome::kFailed;
    result.error = core::ActionError{std::move(code), std::nullopt, std::nullopt,
                                     std::move(outside), {}};
  };
  const auto fail_with_cause = [&](std::string code, core::ErrorDTO error) {
    result.outcome = core::ActionOutcome::kFailed;
    result.error = core::ActionError{std::move(code), std::nullopt, std::nullopt,
                                     std::nullopt, core::AsCause(std::move(error))};
  };
  if (action == core::ComponentAction::kPrepare || action == core::ComponentAction::kEnable) {
    const std::lock_guard lock(mutex_);
    if (stop_failure_) {
      result.outcome = core::ActionOutcome::kFailed;
      result.error = ProcessStopActionError(*stop_failure_);
      return result;
    }
  }
  switch (action) {
    case core::ComponentAction::kPrepare:
    case core::ComponentAction::kRecover: {
      auto stopped = StopProcess(/*retiring=*/false);
      if (!stopped.ok()) {
        result.outcome = core::ActionOutcome::kFailed;
        result.error = ProcessStopActionError(stopped.error());
        break;
      }
      try {
        auto started = start_process_(pointcloud_bridge_command(settings_, ros_namespace_, cell_id_));
        const std::lock_guard lock(mutex_);
        process_ = std::move(started);
      } catch (const core::TypedError &error) {
        // A ManyForge typed refusal is the cause, never outside text (C18).
        fail_with_cause("component_process_start_failed", error.error());
      } catch (const core::ProblemError &error) {
        fail_with_cause(
            "component_process_start_failed",
            error.AsError<link::ErrorDetailsInvalidRequestT>("invalid_request"));
      } catch (const std::exception &error) {
        // The spawn's own text (OS, C19).
        fail_on_outside_text("component_process_start_failed", error.what());
      }
      break;
    }
    case core::ComponentAction::kEnable:
    case core::ComponentAction::kDisable: {
      const bool forwarding = action == core::ComponentAction::kEnable;
      std::shared_ptr<IComponentProcess> process;
      {
        const std::lock_guard lock(mutex_);
        process = process_;
      }
      // The process is asked outside the adapter lock (it takes its own).
      if (forwarding && (!process || process->exited())) {
        fail("component_not_prepared");
        break;
      }
      // State keeps the last completed forwarding value while middleware runs.
      // A replaced bridge is stopped by its Prepare/Recover; this copy only
      // releases it.
      link_->SetForwarding(forwarding);
      {
        const std::lock_guard lock(mutex_);
        if (process_ != process) {
          result.outcome = core::ActionOutcome::kUnknown;
          result.error = core::ActionError{"component_action_outcome_unknown", std::nullopt,
                                           std::nullopt, std::nullopt, {}};
        } else {
          forwarding_ = forwarding;
        }
      }
      break;
    }
    default:
      fail("component_action_unsupported");
      break;
  }
  return result;
}

std::vector<core::Capability> PointCloudSourceAdapter::capabilities() const { return {}; }

}  // namespace manyforge::roboplan_backend
