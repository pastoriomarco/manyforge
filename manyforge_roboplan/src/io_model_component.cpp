// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0

#include <manyforge_roboplan/io_model_component.hpp>

#include <string>
#include <thread>
#include <utility>

namespace manyforge::roboplan_backend {

using core::ActionOutcome;
using core::ComponentAction;
using core::ComponentLifecycle;

namespace {

[[nodiscard]] SetOutputResult write_failed(const std::string_view code,
                                           const core::ErrorReason reason) {
  return {ActionOutcome::kFailed, core::MakeError(code, reason)};
}

[[nodiscard]] core::ActionResult action_result(const ComponentAction action,
                                               const ActionOutcome outcome,
                                               std::optional<core::ActionError> error = {}) {
  core::ActionResult made;
  made.action = action;
  made.outcome = outcome;
  made.error = std::move(error);
  return made;
}

} // namespace

IoModelComponent::IoModelComponent(IoModelComponentConfig config, core::IClock &clock)
    : config_(std::move(config)), clock_(clock),
      model_(config_.component_id, config_.signals, config_.capabilities,
             config_.anomaly_reactions, clock,
             [this](const std::span<const IoAnomalyEvent> events) {
               if (config_.anomalies) config_.anomalies(events);
               if (reporter_) reporter_->Add(events, weak_from_this());
               if (config_.anomaly_changed) config_.anomaly_changed(config_.component_id);
             }),
      tick_(model_, clock, config_.scheduler,
            [this](const std::vector<core::IoSignalUpdateDTO> &updates, const std::int64_t at_ns) {
              OnDrainedSample(updates, at_ns);
            }) {
  model_.Attach(*this);
  if (config_.anomaly_records && config_.scheduler)
    reporter_.emplace(
        config_.component_id, config_.signals,
        // The record whole, once, to the host's sink (a Kernel journal row)
        // until the sink is detached.
        [this](const IoAnomalyRecord &record) {
          if (!anomaly_detached_.load()) config_.anomaly_records(record);
        },
        config_.scheduler, clock);
}

IoModelComponent::~IoModelComponent() {
  // Open records end here through the sink, which is a no-op once detached
  // (the host detaches before the sink's target can go).
  if (reporter_) reporter_->FlushAll();
}

void IoModelComponent::DetachAnomalyRecords() {
  if (reporter_) reporter_->FlushAll();
  anomaly_detached_.store(true);
}

void IoModelComponent::PostSample(const IoObservation &sample) {
  if (model_.PostObservation(sample)) tick_.Wake(weak_from_this());
}

void IoModelComponent::PostAnswer(const std::uint16_t seq, const std::uint8_t index,
                                  const IoCallAnswer answer, const std::int32_t vendor_code) {
  if (model_.PostAnswer(seq, index, answer, vendor_code, clock_.now()))
    tick_.Wake(weak_from_this());
}

void IoModelComponent::OnDrainedSample(const std::vector<core::IoSignalUpdateDTO> &updates,
                                       const std::int64_t at_ns) {
  if (config_.updates && !updates.empty()) config_.updates(config_.component_id, updates, at_ns);
  // Sample pacing: one command per sample while writes wait. Only the
  // device tick clears the flag; `ArmTick` only sets it.
  if (sample_tick_.exchange(false, std::memory_order_acq_rel) &&
      (model_.Tick() || model_.Armed()))
    sample_tick_.store(true, std::memory_order_release);
}

void IoModelComponent::ArmTick() { sample_tick_.store(true, std::memory_order_release); }

void IoModelComponent::ArmPacedTick() { tick_.Arm(weak_from_this()); }

bool IoModelComponent::StaleIsFault(const std::int64_t) const { return true; }

std::optional<core::ErrorReason> IoModelComponent::StaleReason(const IoModelStatus &,
                                                                const std::int64_t) const {
  return std::nullopt;
}

std::optional<SetOutputResult> IoModelComponent::RefuseWrite(const std::size_t) const {
  return std::nullopt;
}

core::ComponentState IoModelComponent::State(const std::int64_t now_ns) const {
  core::ComponentState state;
  state.observed_at_ns = now_ns;
  const bool fault_possible = StaleIsFault(now_ns);
  const auto status = model_.Status(now_ns);
  const auto lifecycle = lifecycle_.load(std::memory_order_acquire);
  core::ComponentStream stream{config_.stream_id, core::StreamFreshness::kNone, std::nullopt};
  if (status.last_fresh_at_ns) {
    stream.freshness = status.fresh ? core::StreamFreshness::kFresh : core::StreamFreshness::kStale;
    stream.age_ns = now_ns - *status.last_fresh_at_ns;
  }
  state.streams.push_back(stream);
  state.lifecycle = lifecycle;
  state.activity = status.busy      ? core::ComponentActivity::kBusy
                   : status.unknown ? core::ComponentActivity::kUnknown
                                    : core::ComponentActivity::kIdle;
  const auto stale_reason = StaleReason(status, now_ns);
  const std::lock_guard lock(stale_mutex_);
  if (lifecycle == ComponentLifecycle::kNotPrepared || !model_.InboxOverflowed()) {
    overflow_since_.reset();
  } else {
    // A sample or answer was lost to a full inbox (C3, OD-499 (51) (a)): the device tick
    // stalled; Prepare or Recover restarts the model.
    if (!overflow_since_) overflow_since_ = now_ns;
    state.lifecycle = ComponentLifecycle::kFault;
    core::Fault overflow;
    overflow.code = core::FaultCode::kIoInboxFull;
    overflow.clearable = true;
    overflow.operator_action = core::FaultOperatorAction::kRecover;
    overflow.since_ns = *overflow_since_;
    link::ErrorDetailsComponentFaultT details;
    details.inbox_capacity = static_cast<std::int64_t>(model_.inbox_capacity());
    overflow.details.Set(std::move(details));
    state.fault = std::make_shared<const core::Fault>(std::move(overflow));
    return state;
  }
  if (lifecycle == ComponentLifecycle::kNotPrepared || !fault_possible || status.fresh) {
    stale_since_.reset();
    return state;
  }
  if (!stale_since_) stale_since_ = now_ns;
  state.lifecycle = ComponentLifecycle::kFault;
  core::Fault stale;
  stale.code = core::FaultCode::kStreamStale;
  stale.reason = stale_reason;
  stale.clearable = true;
  stale.operator_action = core::FaultOperatorAction::kRecover;
  stale.since_ns = *stale_since_;
  state.fault = std::make_shared<const core::Fault>(std::move(stale));
  return state;
}

std::optional<std::int64_t> IoModelComponent::NextStateChangeAt(const std::int64_t now_ns) const {
  const auto stale_after = model_.capabilities().stale_after_ns;
  if (stale_after <= 0) return std::nullopt;
  const auto status = model_.Status(now_ns);
  if (!status.fresh || !status.last_fresh_at_ns) return std::nullopt;
  return *status.last_fresh_at_ns + stale_after + 1;
}

std::vector<core::Capability> IoModelComponent::capabilities() const {
  return {core::Capability::kIoManualWrite, core::Capability::kIoOutputReadback};
}

core::ActionResult IoModelComponent::Run(const ComponentAction action, const std::stop_token stop) {
  if (action == ComponentAction::kPrepare || action == ComponentAction::kRecover) {
    // Numbering restarts from the next fresh sample (§11.4).
    model_.Restart();
  }
  if (action == ComponentAction::kPrepare || action == ComponentAction::kRecover ||
      action == ComponentAction::kEnable) {
    // OD-499 (51) (c): a stale stream (it reported, then stopped) is
    // refused at once, as the generic provider's. Only a stream that has not
    // reported yet (right after the owner's driver started, review
    // 2026-11-02) is waited for, within the lifecycle command time.
    const auto deadline = clock_.now() + config_.action_timeout.count();
    const auto unreported = [&] { return !model_.Status(clock_.now()).last_fresh_at_ns; };
    while (unreported() && !stop.stop_requested() && clock_.now() < deadline) {
      if (config_.pause)
        config_.pause();
      else
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  }
  switch (action) {
  case ComponentAction::kPrepare:
  case ComponentAction::kRecover:
  case ComponentAction::kEnable:
    if (!model_.Status(clock_.now()).fresh)
      return action_result(action, ActionOutcome::kFailed,
                           core::ActionError{"fault_stream_stale", config_.stream_missing_reason,
                                             std::nullopt, std::nullopt, {}});
    if (action == ComponentAction::kEnable) {
      lifecycle_.store(ComponentLifecycle::kEnabled, std::memory_order_release);
      model_.SetEnabled(true);
    } else {
      model_.SetEnabled(false);
      lifecycle_.store(ComponentLifecycle::kPrepared, std::memory_order_release);
    }
    return action_result(action, ActionOutcome::kSucceeded);
  case ComponentAction::kDisable:
    if (lifecycle_.load(std::memory_order_acquire) == ComponentLifecycle::kEnabled) {
      model_.SetEnabled(false);
      lifecycle_.store(ComponentLifecycle::kPrepared, std::memory_order_release);
    }
    return action_result(action, ActionOutcome::kSucceeded);
  case ComponentAction::kResetPosition:
  case ComponentAction::kPowerOff:
  case ComponentAction::kReboot:
  case ComponentAction::kSimReset:
  case ComponentAction::kStartHandEyeCalibration:
  case ComponentAction::kEndHandEyeCalibration:
    break;
  }
  return action_result(action, ActionOutcome::kFailed,
                       core::ActionError{"component_action_unsupported",
                                         config_.action_unsupported_reason, std::nullopt,
                                         std::nullopt, {}});
}

std::variant<std::size_t, SetOutputResult>
IoModelComponent::OutputIndex(const std::string_view name,
                              const std::variant<bool, double> &requested) const {
  const auto found = model_.Find(name);
  if (!found || config_.signals[*found].direction != core::IoSignalDirection::kOutput)
    return IoSignalFailed("io_signal_unknown", config_.signal_unknown_reason,
                               config_.component_id, name);
  if (!std::holds_alternative<bool>(requested))
    return IoSignalFailed("io_signal_type_mismatch",
                               core::ErrorReason::signal_value_type_mismatch,
                               config_.component_id, name);
  if (auto refused = RefuseWrite(*found)) return std::move(*refused);
  return *found;
}

SetOutputResult IoModelComponent::SetOutput(const std::string_view name,
                                            const std::variant<bool, double> requested,
                                            const std::stop_token stop,
                                            const IoWriteOptions &options) {
  auto index = OutputIndex(name, requested);
  if (auto *refusal = std::get_if<SetOutputResult>(&index)) return *refusal;
  IoWriteRequest request;
  request.automatic_retries = options.automatic_retries;
  request.reactions = options.reactions;
  request.Add(std::get<std::size_t>(index), std::get<bool>(requested));
  return model_.Write(request, stop);
}

SetOutputResult IoModelComponent::SetOutputs(const std::span<const OutputWrite> outputs,
                                             const std::stop_token stop,
                                             const IoWriteOptions &options) {
  if (!config_.multi_output) return IIoOutputWriter::SetOutputs(outputs, stop, options);
  if (outputs.empty())
    return write_failed("io_signal_unknown", core::ErrorReason::multi_output_write_empty);
  if (outputs.size() > kIoDeviceOutputs)
    return write_failed("io_signal_unknown", core::ErrorReason::multi_output_write_too_many);
  IoWriteRequest request;
  request.automatic_retries = options.automatic_retries;
  request.reactions = options.reactions;
  for (const auto &output : outputs) {
    auto index = OutputIndex(output.signal_name, output.value);
    if (auto *refusal = std::get_if<SetOutputResult>(&index)) return *refusal;
    request.Add(std::get<std::size_t>(index), std::get<bool>(output.value));
  }
  return model_.Write(request, stop);
}

} // namespace manyforge::roboplan_backend
