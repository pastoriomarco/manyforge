// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0

#include <manyforge_roboplan/io_bank_component.hpp>

#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <algorithm>
#include <cmath>
#include <utility>

namespace manyforge::roboplan_backend {

namespace {

constexpr std::string_view kStreamId = "state";

} // namespace

std::int64_t io_bank_stale_after_ns(const double rate_hz) {
  if (!(rate_hz > 0.0))
    throw core::ProblemError("rate_hz", core::ProblemKind::out_of_range);
  return kIoBankStalePeriods * static_cast<std::int64_t>(std::llround(1e9 / rate_hz));
}

namespace {

/// The row check of `io_bank_config_from_row`; `with_signals`: the row
/// carries the device's declared signals (the real lane), not only its
/// model row and settings (the Mock lane's period).
IoBankComponentConfig parse_io_bank_row(const std::string &component_id,
                                        const content_identity::CanonicalValue &lane_row,
                                        const bool with_signals) {
  const auto fail = [&](std::string path, const core::ProblemKind kind) {
    throw core::ProblemError("io_bank[" + component_id + "]." + std::move(path), kind);
  };
  if (!lane_row.is_object()) fail("lane_row", core::ProblemKind::wrong_type);
  for (const auto &[key, unused] : lane_row.as_object()) {
    static_cast<void>(unused);
    if (key != "adapter" && key != "rate_hz" && key != "inputs" && key != "outputs" &&
        key != "indexes" && key != "send_period_factor" && key != "anomaly_reactions")
      fail("lane_row." + key, core::ProblemKind::unknown_member);
  }
  const auto *adapter = lane_row.find_object_member("adapter");
  if (adapter == nullptr || !adapter->is_string() ||
      adapter->as_string() != kIoBankAdapterFamily)
    fail("lane_row.adapter", core::ProblemKind::mismatch);
  const auto *rate = lane_row.find_object_member("rate_hz");
  if (rate == nullptr || !rate->is_number() || !(rate->as_number() > 0.0) ||
      rate->as_number() > 1000.0)
    fail("lane_row.rate_hz", core::ProblemKind::out_of_range);
  const auto *indexes = lane_row.find_object_member("indexes");
  if (indexes != nullptr && !indexes->is_object())
    fail("lane_row.indexes", core::ProblemKind::wrong_type);
  IoBankComponentConfig config;
  config.component_id = component_id;
  config.rate_hz = rate->as_number();
  // The device settings of its Deployment row (OD-494 (9)).
  if (const auto *factor = lane_row.find_object_member("send_period_factor")) {
    if (!factor->is_number() || factor->as_number() < 1.0 || factor->as_number() > 10.0 ||
        factor->as_number() != std::floor(factor->as_number()))
      fail("lane_row.send_period_factor", core::ProblemKind::out_of_range);
    config.send_period_factor = static_cast<int>(factor->as_number());
  }
  if (const auto *reactions = lane_row.find_object_member("anomaly_reactions")) {
    try {
      config.anomaly_reactions = io_anomaly_reactions_from_value(*reactions);
    } catch (const core::ProblemError &error) {
      throw error.Within("io_bank[" + component_id + "].lane_row");
    }
  }
  for (const auto direction : {core::IoSignalDirection::kInput, core::IoSignalDirection::kOutput}) {
    const bool output = direction == core::IoSignalDirection::kOutput;
    const auto *names = lane_row.find_object_member(output ? "outputs" : "inputs");
    if (names == nullptr) continue;
    if (!names->is_array())
      fail(output ? "lane_row.outputs" : "lane_row.inputs",
           core::ProblemKind::wrong_type);
    for (const auto &name : names->as_array()) {
      if (!name.is_string())
        fail(output ? "lane_row.outputs" : "lane_row.inputs",
             core::ProblemKind::wrong_type);
      const auto *index =
          indexes == nullptr ? nullptr : indexes->find_object_member(name.as_string());
      if (index == nullptr || !index->is_number())
        fail("lane_row.indexes." + name.as_string(), core::ProblemKind::missing);
      const double number = index->as_number();
      if (number < 0.0 || number > 63.0 || number != std::floor(number))
        fail("lane_row.indexes." + name.as_string(), core::ProblemKind::out_of_range);
      config.signals.push_back({name.as_string(), direction, static_cast<int>(number)});
    }
  }
  if (with_signals && config.signals.empty()) fail("lane_row.signals", core::ProblemKind::empty);
  return config;
}

} // namespace

IoBankComponentConfig io_bank_config_from_row(const std::string &component_id,
                                              const content_identity::CanonicalValue &lane_row) {
  return parse_io_bank_row(component_id, lane_row, true);
}

std::int64_t io_bank_send_period_ns(const content_identity::CanonicalValue &lane_row) {
  return io_bank_capabilities(parse_io_bank_row("(Mock)", lane_row, false)).send_period_ns;
}

IoDeviceCapabilities io_bank_capabilities(const IoBankComponentConfig &config) {
  if (config.send_period_factor < 1 || config.send_period_factor > 10)
    throw core::ProblemError("io_bank[" + config.component_id + "].send_period_factor",
                             core::ProblemKind::out_of_range);
  IoDeviceCapabilities capabilities;
  capabilities.send_period_ns = static_cast<std::int64_t>(
      std::llround(1e9 * static_cast<double>(config.send_period_factor) / config.rate_hz));
  capabilities.evidence = IoAppliedEvidence::kAppliedSequence;
  capabilities.command_numbering = true;
  capabilities.not_applied_cycles = kIoNotAppliedCycles;
  capabilities.stale_after_ns = io_bank_stale_after_ns(config.rate_hz);
  capabilities.stream_period_ns = static_cast<std::int64_t>(std::llround(1e9 / config.rate_hz));
  return capabilities;
}

namespace {

[[nodiscard]] IoModelComponentConfig bank_component_config(const IoBankComponentConfig &config) {
  for (std::size_t index = 0U; index < config.signals.size(); ++index)
    for (std::size_t other = 0U; other < index; ++other)
      if (config.signals[index].direction == config.signals[other].direction &&
          config.signals[index].index == config.signals[other].index)
        throw core::ProblemError("io_bank[" + config.component_id + "].indexes[" +
                                     config.signals[index].name + "]",
                                 core::ProblemKind::duplicate)
            .WithActual(static_cast<double>(config.signals[index].index));
  IoModelComponentConfig made;
  made.component_id = config.component_id;
  made.signals = config.signals;
  made.capabilities = io_bank_capabilities(config);
  made.anomaly_reactions = config.anomaly_reactions;
  made.anomalies = config.anomalies;
  made.action_timeout = config.action_timeout;
  made.pause = config.pause;
  made.stream_id = std::string(kStreamId);
  made.stream_missing_reason = core::ErrorReason::state_stream_not_arriving;
  made.action_unsupported_reason = core::ErrorReason::bank_action_unsupported;
  made.signal_unknown_reason = core::ErrorReason::signal_not_in_bank_model;
  made.multi_output = true;
  made.scheduler = config.scheduler;
  made.updates = config.updates;
  made.anomaly_records = config.anomaly_records;
  made.anomaly_changed = config.anomaly_changed;
  return made;
}

} // namespace

IoBankComponent::IoBankComponent(IoBankComponentConfig config, core::IClock &clock)
    : IoModelComponent(bank_component_config(config), clock), rate_hz_(config.rate_hz) {}

void IoBankComponent::Attach(std::shared_ptr<IIoBankLink> link) {
  const std::lock_guard lock(link_mutex_);
  link_ = std::move(link);
}

std::shared_ptr<IIoBankLink> IoBankComponent::Link() const {
  const std::lock_guard lock(link_mutex_);
  return link_;
}

// The device tick's send period paces the bank: never the samples.
void IoBankComponent::ArmTick() { ArmPacedTick(); }

bool IoBankComponent::Send(const IoCommand &command) {
  const auto link = Link();
  return link && link->Send(IoBankCommandMessage{command.seq, command.values, command.mask});
}

void IoBankComponent::Ended(const IoCommandRecord &record) {
  if (const auto link = Link()) link->Record(record);
}

void IoBankComponent::OnState(const IoBankStateSample &sample) {
  IoObservation observation;
  observation.received_at_ns = sample.received_at_ns;
  observation.inputs = sample.inputs;
  observation.outputs = sample.outputs;
  observation.cycle = sample.cycle;
  observation.applied_seq = sample.applied_seq;
  observation.seq_errors = sample.seq_errors;
  observation.seq_error_expected = sample.seq_error_expected;
  observation.seq_error_received = sample.seq_error_received;
  observation.refused = sample.refused;
  observation.device_code = sample.device_code;
  PostSample(observation);
}

std::optional<core::ErrorReason> IoBankComponent::StaleReason(const IoModelStatus &status,
                                                              const std::int64_t now_ns) const {
  // Samples still arriving with a frozen cycle: the device's program stopped.
  const bool repeats = status.last_any_at_ns &&
                       now_ns - *status.last_any_at_ns <= io_bank_stale_after_ns(rate_hz_);
  return repeats ? std::optional<core::ErrorReason>(core::ErrorReason::cycle_stopped)
                 : std::nullopt;
}

} // namespace manyforge::roboplan_backend
