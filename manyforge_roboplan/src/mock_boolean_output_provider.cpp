// Copyright 2026 Marco Pastorio
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <manyforge_roboplan/mock_boolean_output_provider.hpp>

#include <manyforge_core/process_diagnostics.hpp>

#include <algorithm>
#include <iostream>
#include <mutex>
#include <set>
#include <utility>

#include <manyforge_core/types/typed_error.hpp>

namespace manyforge::roboplan_backend {
namespace {

// The specific refusal code is the typed error code, as on the ROS lane.
template <class T>
core::Result<T> reject(std::string code, const core::ErrorReason reason) {
  return core::Result<T>::Err(core::MakeError(std::move(code), reason));
}

bool portable_channel(std::string_view value) {
  if (value.empty() || value.size() > 128U)
    return false;
  const auto alphanumeric = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9');
  };
  return alphanumeric(value.front()) &&
         std::all_of(value.begin(), value.end(), [&](char c) {
           return alphanumeric(c) || c == '.' || c == '_' || c == '-';
         });
}

} // namespace

struct MockBooleanOutputProvider::State final {
  struct Gate final {
    core::ResolvedLifecycleProviderOccurrenceDTO provider;
    std::uint64_t generation;
    std::weak_ptr<const void> actual_driver_owner;
    bool accepting = false;
    bool terminal = false;
  };
  struct Alias final {
    core::IoSignalId signal_id;
    std::size_t gate;
  };
  struct AliasTable final {
    std::vector<Gate> gates;
    std::vector<Alias> aliases;
  };
  static core::Result<AliasTable>
  PrepareAliases(const std::vector<MockBooleanOutputAlias> &configuration) {
    if (configuration.empty())
      return reject<AliasTable>("mock_output_alias_invalid",
                                core::ErrorReason::alias_table_empty);
    AliasTable table;
    std::set<core::IoSignalId> signals;
    for (const auto &alias : configuration) {
      if (alias.signal_id.controllable_component_id.empty() ||
          alias.signal_id.name.empty() || !alias.provider.locally_valid() ||
          !alias.prepared_driver_generation ||
          alias.actual_driver_owner.expired() ||
          !signals.insert(alias.signal_id).second)
        return reject<AliasTable>("mock_output_alias_invalid",
                                  core::ErrorReason::alias_invalid);
      const auto gate = std::find_if(
          table.gates.begin(), table.gates.end(),
          [&](const auto &row) { return row.provider == alias.provider; });
      const auto index = static_cast<std::size_t>(gate - table.gates.begin());
      if (gate == table.gates.end())
        table.gates.push_back({alias.provider, alias.prepared_driver_generation,
                               alias.actual_driver_owner, false, false});
      else if (gate->generation != alias.prepared_driver_generation ||
               !SameIoOutputDriverOwner(gate->actual_driver_owner,
                                        alias.actual_driver_owner))
        return reject<AliasTable>("mock_output_generation_mismatch",
                                  core::ErrorReason::alias_generation_mismatch);
      table.aliases.push_back({alias.signal_id, index});
    }
    std::sort(
        table.aliases.begin(), table.aliases.end(),
        [](const auto &a, const auto &b) { return a.signal_id < b.signal_id; });
    return core::Result<AliasTable>::Ok(std::move(table));
  }
  bool Matches(const std::vector<IoOutputAliasIdentity> &expected) const {
    if (aliases.size() != expected.size())
      return false;
    for (std::size_t i = 0; i < aliases.size(); ++i) {
      const auto &gate = gates[aliases[i].gate];
      if (aliases[i].signal_id != expected[i].signal_id ||
          gate.provider != expected[i].provider ||
          !SameIoOutputDriverOwner(gate.actual_driver_owner,
                                   expected[i].actual_driver_owner))
        return false;
    }
    return true;
  }
  bool Matches(const AliasTable &candidate) const {
    if (aliases.size() != candidate.aliases.size())
      return false;
    for (std::size_t i = 0; i < aliases.size(); ++i) {
      const auto &gate = gates[aliases[i].gate];
      const auto &other = candidate.gates[candidate.aliases[i].gate];
      if (aliases[i].signal_id != candidate.aliases[i].signal_id ||
          gate.provider != other.provider ||
          !SameIoOutputDriverOwner(gate.actual_driver_owner,
                                   other.actual_driver_owner))
        return false;
    }
    return true;
  }
  State(core::IClock &clock,
        core::ActiveBundlePublicationGeneration publication)
      : publication(publication), clock(clock) {}
  core::ActiveBundlePublicationGeneration publication;
  core::IClock &clock;
  mutable std::mutex mutex;
  std::vector<Gate> gates;
  std::vector<Alias> aliases;
  std::optional<bool> model;
  std::function<void(bool, core::TimePoint)> model_observer;
  bool retired = false;
};

core::Result<std::unique_ptr<MockBooleanOutputProvider>>
MockBooleanOutputProvider::Create(core::IClock &clock,
                                  MockBooleanOutputChannel channel) {
  using Reply = core::Result<std::unique_ptr<MockBooleanOutputProvider>>;
  if (channel.resource_id.empty() || !portable_channel(channel.channel) ||
      channel.aliases.empty() ||
      !channel.active_publication_generation.nonzero())
    return reject<std::unique_ptr<MockBooleanOutputProvider>>(
        "mock_output_configuration_invalid",
        core::ErrorReason::channel_configuration_invalid);
  auto aliases = State::PrepareAliases(channel.aliases);
  if (!aliases.ok())
    return Reply::Err(aliases.error());
  auto state =
      std::make_unique<State>(clock, channel.active_publication_generation);
  state->gates = std::move(aliases.value().gates);
  state->aliases = std::move(aliases.value().aliases);
  return Reply::Ok(std::unique_ptr<MockBooleanOutputProvider>(
      new MockBooleanOutputProvider(std::move(state))));
}

MockBooleanOutputProvider::MockBooleanOutputProvider(
    std::unique_ptr<State> state)
    : state_(std::move(state)) {}
MockBooleanOutputProvider::~MockBooleanOutputProvider() = default;

SetOutputResult MockBooleanOutputProvider::WriteOutput(const core::IoSignalId &signal,
                                                      const bool value) {
  const auto failed = [](const std::string_view code, const core::ErrorReason reason) {
    return SetOutputResult{core::ActionOutcome::kFailed, core::MakeError(code, reason)};
  };
  std::shared_ptr<const void> driver_pin;
  bool echo_not_scheduled = false;
  std::unique_lock lock(state_->mutex);
  const auto alias = std::find_if(state_->aliases.begin(), state_->aliases.end(),
                                  [&](const auto &row) { return row.signal_id == signal; });
  if (alias == state_->aliases.end()) {
    // The signal it was asked for, as the old refusal named it.
    link::ErrorDetailsIoSignalT arm;
    arm.signal_name = signal.name;
    return SetOutputResult{core::ActionOutcome::kFailed,
                           core::MakeError("io_signal_unknown",
                                           core::ErrorReason::signal_not_output, std::move(arm))};
  }
  const auto &gate = state_->gates[alias->gate];
  driver_pin = gate.actual_driver_owner.lock();
  if (state_->retired || !driver_pin || !gate.accepting)
    return failed("io_output_not_submitted",
                  core::ErrorReason::output_component_not_enabled);
  state_->model = value;
  if (state_->model_observer) {
    try {
      state_->model_observer(value, state_->clock.now());
    } catch (...) {
      // The write is accepted; a failed synthetic echo doesn't undo it.
      echo_not_scheduled = true;
    }
  }
  lock.unlock();
  if (echo_not_scheduled)
    core::LogLine(core::LogSeverity::kWarning,
                  "Mock I/O echo could not be scheduled");
  return {core::ActionOutcome::kSucceeded, std::nullopt};
}

core::Result<void> MockBooleanOutputProvider::Pause(
    const core::ResolvedLifecycleProviderOccurrenceDTO &provider,
    std::uint64_t generation,
    const std::weak_ptr<const void> &actual_driver_owner) {
  const auto driver_pin = actual_driver_owner.lock();
  std::lock_guard lock(state_->mutex);
  const auto gate = std::find_if(
      state_->gates.begin(), state_->gates.end(), [&](const auto &row) {
        return row.provider == provider &&
               SameIoOutputDriverOwner(row.actual_driver_owner,
                                       actual_driver_owner);
      });
  if (!driver_pin || state_->retired || gate == state_->gates.end() ||
      gate->terminal || generation == 0U || generation < gate->generation ||
      (generation == gate->generation && gate->accepting))
    return reject<void>("io_output_driver_generation_stale",
                        core::ErrorReason::disable_generation_stale);
  gate->generation = generation;
  gate->accepting = false;
  return core::Result<void>::Ok();
}

core::Result<void> MockBooleanOutputProvider::Resume(
    const core::ResolvedLifecycleProviderOccurrenceDTO &provider,
    std::uint64_t generation,
    const std::weak_ptr<const void> &actual_driver_owner) {
  const auto driver_pin = actual_driver_owner.lock();
  std::lock_guard lock(state_->mutex);
  const auto gate = std::find_if(
      state_->gates.begin(), state_->gates.end(), [&](const auto &row) {
        return row.provider == provider &&
               SameIoOutputDriverOwner(row.actual_driver_owner,
                                       actual_driver_owner);
      });
  if (!driver_pin || state_->retired || gate == state_->gates.end() ||
      gate->terminal || generation == 0U || generation < gate->generation ||
      (generation == gate->generation && !gate->accepting))
    return reject<void>("io_output_driver_generation_stale",
                        core::ErrorReason::enable_generation_stale);
  gate->generation = generation;
  gate->accepting = true;
  return core::Result<void>::Ok();
}

core::Result<void> MockBooleanOutputProvider::ShutdownOccurrence(
    const core::ResolvedLifecycleProviderOccurrenceDTO &provider,
    const std::weak_ptr<const void> &actual_driver_owner) {
  std::lock_guard lock(state_->mutex);
  const auto gate = std::find_if(
      state_->gates.begin(), state_->gates.end(), [&](const auto &row) {
        return row.provider == provider &&
               SameIoOutputDriverOwner(row.actual_driver_owner,
                                       actual_driver_owner);
      });
  if (gate == state_->gates.end())
    return reject<void>("io_output_provider_mismatch",
                        core::ErrorReason::terminal_fence_occurrence_mismatch);
  gate->accepting = false;
  gate->terminal = true;
  return core::Result<void>::Ok();
}

IoOutputAliasState MockBooleanOutputProvider::ReadAliasState() const {
  std::lock_guard lock(state_->mutex);
  std::vector<IoOutputAliasIdentity> aliases;
  aliases.reserve(state_->aliases.size());
  for (const auto &alias : state_->aliases) {
    const auto &gate = state_->gates[alias.gate];
    aliases.push_back(
        {alias.signal_id, gate.provider, gate.actual_driver_owner});
  }
  return {state_->publication, std::move(aliases)};
}

core::Result<void> MockBooleanOutputProvider::RebindAliases(
    const std::vector<IoOutputAliasIdentity> &expected_current_aliases,
    const std::vector<MockBooleanOutputAlias> &candidate_aliases,
    core::ActiveBundlePublicationGeneration publication) {
  if (!publication.nonzero())
    return reject<void>("io_output_publication_invalid",
                        core::ErrorReason::publication_missing);
  auto prepared = State::PrepareAliases(candidate_aliases);
  if (!prepared.ok())
    return core::Result<void>::Err(prepared.error());
  auto &table = prepared.value();
  // Release any final actual owner only after the channel mutex is unlocked;
  // its destructor may perform its exact occurrence fence on this channel.
  std::vector<std::shared_ptr<const void>> driver_pins;
  driver_pins.reserve(table.gates.size());
  for (const auto &gate : table.gates) {
    auto owner = gate.actual_driver_owner.lock();
    if (!owner)
      return reject<void>("io_output_driver_retired",
                          core::ErrorReason::candidate_driver_retired);
    driver_pins.push_back(std::move(owner));
  }
  std::lock_guard lock(state_->mutex);
  if (state_->retired || publication < state_->publication)
    return reject<void>("io_output_alias_rebind_stale",
                        core::ErrorReason::channel_or_publication_retired);
  if (publication == state_->publication) {
    if (state_->Matches(table))
      return core::Result<void>::Ok();
    return reject<void>("io_output_publication_conflict",
                        core::ErrorReason::publication_alias_replacement_conflict);
  }
  if (!state_->Matches(expected_current_aliases))
    return reject<void>("io_output_alias_predecessor_mismatch",
                        core::ErrorReason::alias_predecessor_changed);
  for (auto &gate : table.gates) {
    const auto retained = std::find_if(
        state_->gates.begin(), state_->gates.end(), [&](const auto &old) {
          return old.provider == gate.provider &&
                 SameIoOutputDriverOwner(old.actual_driver_owner,
                                         gate.actual_driver_owner);
        });
    if (retained != state_->gates.end())
      gate = *retained;
  }
  state_->gates.swap(table.gates);
  state_->aliases.swap(table.aliases);
  state_->publication = publication;
  state_->model.reset();
  return core::Result<void>::Ok();
}

void MockBooleanOutputProvider::Shutdown() {
  std::lock_guard lock(state_->mutex);
  state_->retired = true;
  for (auto &gate : state_->gates)
    gate.accepting = false;
}

void MockBooleanOutputProvider::SetModelObserver(
    std::function<void(bool, core::TimePoint)> observer) {
  std::lock_guard lock(state_->mutex);
  state_->model_observer = std::move(observer);
}

std::unique_lock<std::mutex>
MockBooleanOutputProvider::AcquireModelDelivery() const {
  return std::unique_lock<std::mutex>(state_->mutex);
}

std::optional<bool> MockBooleanOutputProvider::model_value() const {
  std::lock_guard lock(state_->mutex);
  return state_->model;
}

} // namespace manyforge::roboplan_backend
