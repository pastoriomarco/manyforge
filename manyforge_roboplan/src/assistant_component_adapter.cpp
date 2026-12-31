#include <manyforge_roboplan/assistant_component_adapter.hpp>
#include <manyforge_roboplan/controller_launch_process.hpp>

#include "component_process_stop_failure.hpp"

#include <cmath>
#include <exception>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>

#include <manyforge_link_schema/external_text.hpp>
#include <manyforge_core/types/typed_error.hpp>

namespace manyforge::roboplan_backend {
namespace {

using content_identity::CanonicalValue;

const CanonicalValue &setting(const CanonicalValue &row, const std::string_view name) {
  const auto *value = row.find_object_member(name);
  if (value == nullptr) throw std::invalid_argument("the assistant has no " + std::string(name));
  return *value;
}

double number_setting(const CanonicalValue &row, const std::string_view name, const double minimum,
                      const double maximum) {
  const auto &value = setting(row, name);
  if (!value.is_number() || !std::isfinite(value.as_number()) || value.as_number() < minimum ||
      value.as_number() > maximum) {
    std::ostringstream message;
    message << "the assistant's " << name << " must be in [" << minimum << ", " << maximum
            << "]";
    throw std::invalid_argument(message.str());
  }
  return value.as_number();
}

}  // namespace

AssistantSettings assistant_settings(const CanonicalValue &row) {
  if (!row.is_object())
    throw std::invalid_argument("the assistant's adapter row is not an object");
  AssistantSettings settings;
  const auto &backend = setting(row, "backend");
  if (!backend.is_string() || backend.as_string().empty() ||
      backend.as_string().find_first_of(" \t\r\n") != std::string::npos)
    throw std::invalid_argument("the assistant's backend must be a name without spaces");
  settings.backend = backend.as_string();
  settings.health_period_s = number_setting(row, "health_period_s", 0.05, 60.0);
  settings.stream_budget_s = number_setting(row, "stream_budget_s", 0.001, 60.0);
  return settings;
}

ComponentProcessCommand assistant_host_command(const AssistantSettings &settings,
                                               const std::string_view ros_namespace) {
  std::ostringstream health_period;
  health_period << settings.health_period_s;
  return {"manyforge_ros_bringup",
          "assistant.launch.py",
          {"namespace:=" + std::string(ros_namespace), "backend:=" + settings.backend,
           "health_period_s:=" + health_period.str()}};
}

core::ComponentState AssistantComponentState(const bool process_started,
                                             const std::optional<std::string> &exit_reason,
                                             const core::ExternalText &output_tail,
                                             const bool serving,
                                             const AssistantHostObservation &observed,
                                             const std::int64_t stream_budget_ns,
                                             const std::int64_t now_ns) {
  core::ComponentState state;
  state.observed_at_ns = now_ns;
  state.activity = core::ComponentActivity::kIdle;
  core::ComponentStream stream{std::string(kAssistantStreamId), core::StreamFreshness::kNone,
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
    // The fault's one bounded outside text (C19): the exited host's last
    // output lines, or why it exited (status or signal) when it printed
    // nothing.
    // `cut` also marks output the tail left out.
    core::ExternalText tail = output_tail;
    if (tail.text.empty()) tail.text = *exit_reason;
    fault.external_text = CutOutputTail(tail);
    state.fault = std::make_shared<const core::Fault>(std::move(fault));
  } else if (serving && !observed.endpoint.empty()) {
    state.lifecycle = core::ComponentLifecycle::kEnabled;
    if (observed.busy) state.activity = core::ComponentActivity::kBusy;
    if (observed.last_health_ns) stream.age_ns = now_ns - *observed.last_health_ns;
    stream.freshness = stream.age_ns && *stream.age_ns <= stream_budget_ns
                           ? core::StreamFreshness::kFresh
                           : core::StreamFreshness::kStale;
    state.endpoints.push_back({std::string(kAssistantRequestRole), observed.endpoint});
  } else {
    state.lifecycle = core::ComponentLifecycle::kPrepared;
  }
  state.streams.push_back(std::move(stream));
  return state;
}

AssistantComponentAdapter::AssistantComponentAdapter(
    AssistantSettings settings, std::string ros_namespace, ComponentProcessLauncher start_process,
    std::shared_ptr<IAssistantHostLink> link, std::shared_ptr<core::IClock> clock,
    std::function<void()> pause)
    : settings_(std::move(settings)),
      ros_namespace_(std::move(ros_namespace)),
      start_process_(std::move(start_process)),
      link_(std::move(link)),
      clock_(std::move(clock)),
      pause_(std::move(pause)) {
  if (!start_process_ || !link_ || !clock_ || ros_namespace_.empty())
    throw std::invalid_argument(
        "the assistant needs a process launcher, its host, a clock and a namespace");
  if (!pause_) pause_ = [] { std::this_thread::sleep_for(kAssistantPollPeriod); };
}

core::ComponentState AssistantComponentAdapter::State(const std::int64_t now_ns) const {
  const auto observed = link_->Observed();
  std::shared_ptr<IComponentProcess> process;
  std::shared_ptr<const core::ErrorDTO> stop_failure;
  bool serving{};
  {
    const std::lock_guard lock(mutex_);
    process = process_;
    stop_failure = stop_failure_;
    serving = serving_;
  }
  auto exit_reason = process && !stop_failure ? process->unexpected_exit() : std::nullopt;
  if (!stop_failure) {
    // An exit is reported only for the current process: one that Prepare or
    // Recover replaced (and stopped) meanwhile reads as the current slot.
    const std::lock_guard lock(mutex_);
    if (process_ != process) {
      process = process_;
      serving = serving_;
      exit_reason.reset();
    }
    stop_failure = stop_failure_;
    if (stop_failure) exit_reason.reset();
  }
  auto state = AssistantComponentState(
      process != nullptr, exit_reason, exit_reason ? process->output_tail() : core::ExternalText(),
      serving, observed, static_cast<std::int64_t>(settings_.stream_budget_s * 1e9), now_ns);
  if (stop_failure) {
    state.lifecycle = core::ComponentLifecycle::kFault;
    state.fault = ProcessStopFault(*stop_failure, now_ns);
  }
  return state;
}

std::optional<std::int64_t> AssistantComponentAdapter::NextStateChangeAt(
    const std::int64_t now_ns) const {
  const auto observed = link_->Observed();
  const auto budget = static_cast<std::int64_t>(settings_.stream_budget_s * 1e9);
  if (observed.endpoint.empty() || !observed.last_health_ns ||
      now_ns - *observed.last_health_ns > budget)
    return std::nullopt;
  return *observed.last_health_ns + budget + 1;
}

core::Result<void> AssistantComponentAdapter::RetireProcess() {
  return StopProcess(/*retiring=*/true);
}

core::Result<void> AssistantComponentAdapter::StopProcess(const bool retiring) {
  {
    const std::lock_guard lock(mutex_);
    if (retiring && stop_failure_) return core::Result<void>::Err(*stop_failure_);
    if (retiring && !process_) return core::Result<void>::Ok();
    serving_ = false;
  }
  if (!retiring) link_->SetServing(false);
  return StopOwnedProcess(mutex_, process_, stop_failure_);
}

core::ActionResult AssistantComponentAdapter::Run(const core::ComponentAction action,
                                                  std::stop_token stop) {
  const auto started_at_ns = clock_->now();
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
        auto started = start_process_(assistant_host_command(settings_, ros_namespace_));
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
      const bool serving = action == core::ComponentAction::kEnable;
      std::shared_ptr<IComponentProcess> process;
      {
        const std::lock_guard lock(mutex_);
        process = process_;
      }
      if (serving && (!process || process->exited())) {
        fail("component_not_prepared");
        break;
      }
      link_->SetServing(serving);
      // Wait for the host's report on this (the action's) thread, with no
      // time limit (OD-214, OD-240): the action stays visible as running and
      // ends on the report, the host's exit or a Stop. State keeps the last
      // completed Enable or Disable meanwhile. Serving is reported by
      // an endpoint together with a `/health` answer that arrived during this
      // action: a latched endpoint of a host that Recover replaced has none.
      const auto reported = [&] {
        const auto observed = link_->Observed();
        if (!serving) return observed.endpoint.empty();
        return !observed.endpoint.empty() && observed.last_health_ns &&
               *observed.last_health_ns >= started_at_ns;
      };
      for (;;) {
        if (reported()) break;
        if (stop.stop_requested()) {
          fail("component_action_interrupted_by_stop");
          break;
        }
        if (!process || process->exited()) {
          fail("component_action_result_not_observed");
          break;
        }
        pause_();
      }
      if (result.outcome != core::ActionOutcome::kSucceeded) {
        // An Enable that did not complete withdraws its serving request: the
        // host serves only while a completed Enable stands.
        if (serving) link_->SetServing(false);
        break;
      }
      const std::lock_guard lock(mutex_);
      if (process_ != process) {
        result.outcome = core::ActionOutcome::kUnknown;
        result.error = core::ActionError{"component_action_outcome_unknown", std::nullopt,
                                         std::nullopt, std::nullopt, {}};
      } else {
        serving_ = serving;
      }
      break;
    }
    default:
      fail("component_action_unsupported");
      break;
  }
  return result;
}

std::vector<core::Capability> AssistantComponentAdapter::capabilities() const { return {}; }

}  // namespace manyforge::roboplan_backend
